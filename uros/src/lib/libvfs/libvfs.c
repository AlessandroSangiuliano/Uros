/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.
 */

/*
 * libvfs.c — client-side VFS dispatcher (#220 v0.1).
 *
 * libvfs runs in every task that does file I/O.  It maintains:
 *   - a per-task fd table (handle / offset / type / fs_port)
 *   - an in-process mount cache (path-prefix -> fs_server send right)
 *
 * Path resolution: vfs_open() picks the best mount via
 * netname_look_up_mount() (longest segment-aligned prefix), caches the
 * (prefix, port) pair, then delegates the actual open to the chosen
 * fs_server through the MIG fs_open RPC.
 *
 * Threading: protected by a single global mutex.  Hot-path sharding
 * (per-fd or rwlock) is deferred — fd table operations are well below
 * filesystem RPC cost so contention is negligible.
 *
 * v0.2.0 (#230): dead-name resilience.  When an fs_server dies its
 * cached send right becomes a dead name; the next fs RPC fails with
 * MACH_SEND_INVALID_DEST / MIG_SERVER_DIED.  libvfs catches that,
 * evicts the stale mount cache entry and marks every fd routed to that
 * server broken (subsequent ops return EIO-class -1 until closed).
 * vfs_open() / vfs_stat() retry once through a fresh name_server resolve
 * so a respawned server is picked up transparently.
 */

#include "libvfs.h"
#include <mach.h>
#include <mach/message.h>
#include <mach/mig_errors.h>      /* MIG_SERVER_DIED */
#include <servers/netname.h>
#include <servers/netname_defs.h>
#include <servers/netname_wait.h>       /* vfs_wait_root() (#1153) */
#include <pthread.h>
#include <string.h>
#include <stdlib.h>

/* MIG-generated user stubs (vfs.defs).  vfs.h is emitted in the build
 * directory; consumers of libvfs see only the public API in
 * vfs_types.h, so the include path stays an internal detail. */
#include "vfs.h"

/* fd-table internals + the FLIPC fast-path seam (#234).  The FLIPC code
 * itself lives in vfs_flipc.c (static path) / vfs_flipc_stub.c (umbrella
 * libc.so); libvfs.c only ever calls the seam. */
#include "libvfs_internal.h"

/* ------------------------------------------------------------------ */
/*  Internal state                                                     */
/* ------------------------------------------------------------------ */

/* VFS_MAX_FDS and struct vfs_fd_entry live in libvfs_internal.h (shared
 * with vfs_flipc.c). */
#define VFS_MAX_CACHED_MOUNTS    16

struct vfs_mount_cache_entry {
    int             in_use;
    /* ⚠️ Was `prefix[80]' with a comment saying it matched netname_name_t.
     * A comment is the one kind of check that cannot fail, and it was
     * wrong: the wire carried 128.  Now it is the same macro. */
    char            prefix[NETNAME_NAME_MAX];
    mach_port_t     fs_port;
};

/* fd table is shared with vfs_flipc.c → not static (see libvfs_internal.h). */
struct vfs_fd_entry                 vfs_fds[VFS_MAX_FDS];
pthread_mutex_t                     vfs_lock = PTHREAD_MUTEX_INITIALIZER;

#ifdef _PTHREAD_MUTEX_SIG_init
/*
 * 🔴 BUILT AGAINST libpthreads, SO FOR A PROGRAM THAT LINKS IT (#733).
 *
 * The header gave vfs_lock its first word and the link chooses who locks it,
 * and a program of musl has a pthread_mutex_lock() too, so the link did not
 * mind.  Asking for a name only libpthreads has makes it mind.  A program of
 * musl gets libvfs-musl, through uros_libc.
 */
extern const char		__uros_libpthreads_abi;
#define	VFS_ABI_GUARD()	__asm__ volatile("" : : "r"(&__uros_libpthreads_abi))
#else
#define	VFS_ABI_GUARD()	((void)0)
#endif
static struct vfs_mount_cache_entry vfs_mounts[VFS_MAX_CACHED_MOUNTS];
static int                          vfs_initialised;

/* ------------------------------------------------------------------ */
/*  Mount resolution                                                   */
/* ------------------------------------------------------------------ */

/* Look up the mount that owns 'path'.  We always query name_server
 * because the in-process cache cannot know whether a more-specific
 * mount has appeared since the last lookup — e.g. the cached "/" entry
 * would beat a later-registered "/proc" if we trusted the cache without
 * re-checking.  This always-query design is also what gives cross-task
 * mount coherence for free (a mount/umount in one task is visible to
 * every other within one RPC), so v0.2.0 (#230) did not need a
 * name_server change-notification channel.  Cost is one ~1.4 µs RPC per
 * vfs_open / vfs_stat — acceptable, since those are rare.  The cache is
 * maintained for diagnostics and as the unit dead-name eviction targets
 * (vfs_evict_port_locked).
 *
 * 🔴 *relp IS WHAT GOES ON THE WIRE, NOT path (#572).  The mount's server
 * answers for its own tree, from its own root: /mnt/disk2/x is "/x" to the
 * filesystem mounted at /mnt/disk2.  Sending the whole path asked that
 * filesystem for a /mnt/disk2 directory it does not have, and so every mount
 * but "/" was unreachable -- on both targets, for as long as there had been a
 * second mount.
 *
 * 🔑 Stripped HERE because the mount point belongs to the client's namespace
 * and not to the filesystem.  The server cannot know where a given client put
 * it; this function is the one place that knows which prefix it matched.
 *
 * *relp points into path, so it lives as long as the caller's string. */
static mach_port_t
vfs_resolve_mount(const char *path, const char **relp)
{
    int i;
    netname_name_t matched;
    mach_port_t port = MACH_PORT_NULL;
    kern_return_t kr;
    size_t len;

    matched[0] = '\0';
    kr = netname_look_up_mount(name_server_port, (char *)path,
                               &port, matched);
    if (kr != NETNAME_SUCCESS || port == MACH_PORT_NULL)
        return MACH_PORT_NULL;

    /* The name server matches a literal, segment-aligned prefix, with "/"
     * matching every absolute path.  A match that is not a prefix of what
     * was asked would be a disagreement between the two about what a path
     * is, and guessing the remainder would send some other file's name --
     * refused instead, with the reference given back. */
    len = strlen(matched);
    if (len == 0 || strncmp(path, matched, len) != 0) {
        (void)mach_port_deallocate(mach_task_self(), port);
        return MACH_PORT_NULL;
    }
    if (strcmp(matched, "/") == 0)
        *relp = path;
    else if (path[len] == '\0')
        *relp = "/";
    else
        *relp = path + len;

    /* Refresh-or-insert cache entry for matched prefix.
     *
     * netname_look_up_mount() hands us a fresh send-right reference on
     * every call.  When we already cache this mount, that new reference
     * is a duplicate of the one the cache holds (same port name, bumped
     * uref) — drop it, or every vfs_open() of an already-mounted path
     * leaks a send right and the IPC space grows without bound until the
     * task faults.  Found via the fd-lifecycle stress (#272): ~13 back-
     * to-back opens of one file were enough to corrupt the task. */
    for (i = 0; i < VFS_MAX_CACHED_MOUNTS; i++) {
        if (vfs_mounts[i].in_use
            && strcmp(vfs_mounts[i].prefix, matched) == 0) {
            if (port != vfs_mounts[i].fs_port)
                (void)mach_port_deallocate(mach_task_self(),
                                           vfs_mounts[i].fs_port);
            else
                (void)mach_port_deallocate(mach_task_self(), port);
            vfs_mounts[i].fs_port = port;
            return port;
        }
    }

    /* Insert into the first free slot.  v0.1: no eviction; if we run
     * out of slots, future lookups bypass the cache and pay the
     * name_server RPC every time — correct, just slower. */
    for (i = 0; i < VFS_MAX_CACHED_MOUNTS; i++) {
        if (!vfs_mounts[i].in_use) {
            vfs_mounts[i].in_use = 1;
            vfs_mounts[i].fs_port = port;
            (void)strncpy(vfs_mounts[i].prefix, matched,
                          sizeof(vfs_mounts[i].prefix) - 1);
            vfs_mounts[i].prefix[sizeof(vfs_mounts[i].prefix) - 1] = '\0';
            break;
        }
    }
    return port;
}

/* ------------------------------------------------------------------ */
/*  Dead-name handling (#230 v0.2.0)                                    */
/* ------------------------------------------------------------------ */

/*
 * True when a MIG fs RPC failed because the fs_server is gone: either
 * the send right is already a dead name (MACH_SEND_INVALID_DEST), or
 * the server died after we sent and the kernel turned our reply into a
 * send-once dead notification (MIG_SERVER_DIED).  In both cases the
 * mount this port came from is no longer serviceable.
 */
static int
vfs_send_died(kern_return_t kr)
{
    return kr == MACH_SEND_INVALID_DEST || kr == MIG_SERVER_DIED;
}

/*
 * The fs_server behind 'port' has died.  Drop every cache entry that
 * routed to it so the next vfs_open()/vfs_stat() re-queries name_server
 * (which, once the server respawns and re-checks-in its mount, hands
 * back the fresh send right).  We deliberately do NOT mach_port_deallocate
 * the dead name here: the same name integer may still sit in live fd
 * entries, and the netname move-send refcounting means one over-deallocate
 * would invalidate it for an unrelated holder.  A dead name is a bounded
 * leak (one per crashed server) — correctness beats reclaiming it.
 * Caller must hold vfs_lock.
 */
static void
vfs_evict_port_locked(mach_port_t port)
{
    int i;
    if (port == MACH_PORT_NULL)
        return;
    for (i = 0; i < VFS_MAX_CACHED_MOUNTS; i++)
        if (vfs_mounts[i].in_use && vfs_mounts[i].fs_port == port)
            vfs_mounts[i].in_use = 0;
}

/*
 * Mark every open fd bound to the dead 'port' broken and evict its mount
 * cache entries.  Subsequent ops on those fds short-circuit to EIO until
 * the client closes them; a fresh vfs_open() then routes through a
 * respawned server.  Caller must hold vfs_lock.
 */
static void
vfs_mark_port_dead_locked(mach_port_t port)
{
    int i;
    for (i = 0; i < VFS_MAX_FDS; i++)
        if (vfs_fds[i].in_use && vfs_fds[i].fs_port == port)
            vfs_fds[i].dead = 1;
    vfs_evict_port_locked(port);
}

/* ------------------------------------------------------------------ */
/*  fd table helpers                                                   */
/* ------------------------------------------------------------------ */

static vfs_fd_t
vfs_fd_alloc(void)
{
    int i;
    for (i = 0; i < VFS_MAX_FDS; i++)
        if (!vfs_fds[i].in_use)
            return (vfs_fd_t)i;
    return VFS_FD_INVALID;
}

struct vfs_fd_entry *
vfs_fd_get(vfs_fd_t fd)
{
    if (fd < 0 || fd >= VFS_MAX_FDS)
        return (struct vfs_fd_entry *)0;
    if (!vfs_fds[fd].in_use)
        return (struct vfs_fd_entry *)0;
    return &vfs_fds[fd];
}

/* ------------------------------------------------------------------ */
/*  Public API                                                         */
/* ------------------------------------------------------------------ */

int
vfs_init(void)
{
    VFS_ABI_GUARD();	/* a reference from code, kept while vfs_init is */
    pthread_mutex_lock(&vfs_lock);
    if (!vfs_initialised) {
        memset(vfs_fds, 0, sizeof(vfs_fds));
        memset(vfs_mounts, 0, sizeof(vfs_mounts));
        vfs_initialised = 1;
    }
    pthread_mutex_unlock(&vfs_lock);
    return 0;
}

kern_return_t
vfs_open_rc(const char *path, int flags, int mode, vfs_fd_t *fd_out)
{
    mach_port_t fs_port;
    mach_port_t token;
    const char *rel = path;
    vfs_u64_t   handle = 0;
    vfs_u32_t   type   = VFS_FT_UNKNOWN;
    vfs_fd_t    fd;
    kern_return_t kr;

    *fd_out = VFS_FD_INVALID;
    if (!path || path[0] != '/')
        return VFS_ERR_INVAL;

    vfs_init();

    /* #385, #911: what the fs_server learns our death by.  Not our task
     * port, which it was: that turns into a dead name on our death too, and
     * is also all of this task, to every server we open a file through. */
    kr = urmach_lifetime_port(&token);
    if (kr != KERN_SUCCESS)
        return kr;

    /*
     * Resolve + open, retrying once if the chosen fs_server turns out to
     * be dead.  vfs_resolve_mount always queries name_server, so the
     * retry picks up a respawned server's fresh send right after we evict
     * the stale cache entry.  One retry is enough: a second death means
     * the mount is genuinely gone.
     */
    int attempt;
    for (attempt = 0; attempt < 2; attempt++) {
        pthread_mutex_lock(&vfs_lock);
        fs_port = vfs_resolve_mount(path, &rel);
        if (fs_port == MACH_PORT_NULL) {
            pthread_mutex_unlock(&vfs_lock);
            return VFS_ERR_NOENT;       /* no filesystem serves it */
        }
        /* Drop the lock across the RPC: the fs_server can be slow and
         * holding the libvfs mutex through a kernel transition would
         * serialise every client thread.  fs_port is a Mach send right
         * with its own refcount, safe to use without the lock. */
        pthread_mutex_unlock(&vfs_lock);

        /* #385: hand the fs_server a send right made from our lifetime
         * port so it can reclaim this open's server-side fid if we die
         * without close() (e.g. SIGKILL) — the right turns into a dead
         * name on our death. */
        kr = fs_open(fs_port, token, (char *)rel, flags, mode,
                     &handle, &type);
        if (!vfs_send_died(kr))
            break;
        /* Server died — evict the stale route and try a fresh resolve. */
        pthread_mutex_lock(&vfs_lock);
        vfs_mark_port_dead_locked(fs_port);
        pthread_mutex_unlock(&vfs_lock);
    }
    if (kr != KERN_SUCCESS)
        return kr;
    if (handle == 0)
        return VFS_ERR_IO;              /* a success with no handle */

    pthread_mutex_lock(&vfs_lock);
    fd = vfs_fd_alloc();
    if (fd == VFS_FD_INVALID) {
        pthread_mutex_unlock(&vfs_lock);
        /* Out of fd slots — close the just-opened handle so the
         * fs_server doesn't leak its per-open state. */
        (void)fs_close(fs_port, handle);
        return KERN_RESOURCE_SHORTAGE;
    }
    vfs_fds[fd].in_use  = 1;
    vfs_fds[fd].dead    = 0;
    vfs_fds[fd].fs_port = fs_port;
    vfs_fds[fd].handle  = handle;
    vfs_fds[fd].offset  = 0;
    vfs_fds[fd].flags   = flags;
    vfs_fds[fd].type    = (uint8_t)type;
    vfs_fds[fd].pf_buf  = 0;
    vfs_fds[fd].pf_start = 0;
    vfs_fds[fd].pf_len  = 0;
    vfs_fds[fd].wb_buf  = 0;
    vfs_fds[fd].wb_start = 0;
    vfs_fds[fd].wb_len  = 0;
    vfs_fds[fd].wb_error = KERN_SUCCESS;
    pthread_mutex_unlock(&vfs_lock);
    *fd_out = fd;
    return KERN_SUCCESS;
}

vfs_fd_t
vfs_open(const char *path, int flags, int mode)
{
    vfs_fd_t fd;

    return vfs_open_rc(path, flags, mode, &fd) == KERN_SUCCESS
        ? fd : VFS_FD_INVALID;
}

/* What a buffered write of this fd met, once: the caller holds vfs_lock (#728). */
static kern_return_t
vfs_late_error(struct vfs_fd_entry *e)
{
    kern_return_t kr = e->wb_error;

    e->wb_error = KERN_SUCCESS;
    return kr;
}

int
vfs_close(vfs_fd_t fd)
{
    struct vfs_fd_entry *e;
    mach_port_t fs_port;
    vfs_u64_t handle;
    kern_return_t late;
    int dead;

    /* Flush any buffered writes before tearing the fd down (#232). */
    vfs_flipc_wb_flush(fd);

    pthread_mutex_lock(&vfs_lock);
    e = vfs_fd_get(fd);
    if (!e) {
        pthread_mutex_unlock(&vfs_lock);
        return -1;
    }
    fs_port = e->fs_port;
    handle  = e->handle;
    dead    = e->dead;
    late    = vfs_late_error(e);
    e->in_use = 0;
    e->dead   = 0;
    {
        /* Release the prefetch + write-behind windows (#232). */
        vm_offset_t pf = e->pf_buf;
        vm_offset_t wb = e->wb_buf;
        e->pf_buf = 0;
        e->pf_len = 0;
        e->wb_buf = 0;
        e->wb_len = 0;
        if (pf)
            (void)vm_deallocate(mach_task_self(), pf, VFS_PREFETCH_SIZE);
        if (wb)
            (void)vm_deallocate(mach_task_self(), wb, VFS_PREFETCH_SIZE);
    }
    pthread_mutex_unlock(&vfs_lock);

    /* A dead fd has no live server to tell; freeing the slot is the whole
     * job.  The fd is closed whatever is answered, and that is said of a write
     * that was buffered and failed, which nobody has been told of (#728). */
    if (!dead)
        (void)fs_close(fs_port, handle);
    return late == KERN_SUCCESS ? 0 : -1;
}

/*
 * #1165: drop this task's fd 'fd' and tell its server nothing.  The file is
 * another task's as well -- a posix_spawn()'s child holds what its parent lent
 * it, and the parent goes on holding it -- and a server counts no holders of
 * a handle (#932): a close here would close it for the other task too.  Its
 * buffered writes go to the server first, as a close's do.
 */
int
vfs_forget(vfs_fd_t fd)
{
    struct vfs_fd_entry *e;
    vm_offset_t pf, wb;
    kern_return_t late;

    vfs_flipc_wb_flush(fd);

    pthread_mutex_lock(&vfs_lock);
    e = vfs_fd_get(fd);
    if (!e) {
        pthread_mutex_unlock(&vfs_lock);
        return -1;
    }
    late = vfs_late_error(e);
    e->in_use = 0;
    e->dead   = 0;
    pf = e->pf_buf;
    wb = e->wb_buf;
    e->pf_buf = 0;
    e->pf_len = 0;
    e->wb_buf = 0;
    e->wb_len = 0;
    pthread_mutex_unlock(&vfs_lock);
    if (pf)
        (void)vm_deallocate(mach_task_self(), pf, VFS_PREFETCH_SIZE);
    if (wb)
        (void)vm_deallocate(mach_task_self(), wb, VFS_PREFETCH_SIZE);
    return late == KERN_SUCCESS ? 0 : -1;
}

/*
 * Flush every fd's write-behind buffer.  libposix-uros calls this before
 * execve hands the fd table to a new image (the buffer lives in this
 * task's heap and would otherwise be lost across exec).
 */
void
vfs_flush_all(void)
{
    int i;
    for (i = 0; i < VFS_MAX_FDS; i++) {
        int pending;
        pthread_mutex_lock(&vfs_lock);
        pending = vfs_fds[i].in_use && vfs_fds[i].wb_len > 0;
        pthread_mutex_unlock(&vfs_lock);
        if (pending)
            vfs_flipc_wb_flush((vfs_fd_t)i);
    }
}

ssize_t
vfs_read(vfs_fd_t fd, void *buf, size_t count)
{
    struct vfs_fd_entry *e;
    mach_port_t fs_port;
    vfs_u64_t handle;
    vfs_u64_t offset;
    pointer_t data = 0;
    mach_msg_type_number_t data_count = 0;
    kern_return_t kr;

    if (count > VFS_RW_MAX)
        count = VFS_RW_MAX;             /* #716: a short read, said */

    pthread_mutex_lock(&vfs_lock);
    e = vfs_fd_get(fd);
    if (!e || e->dead) {
        pthread_mutex_unlock(&vfs_lock);
        return -1;
    }
    fs_port = e->fs_port;
    handle  = e->handle;
    offset  = e->offset;
    pthread_mutex_unlock(&vfs_lock);

    /* #232: a read must see prior buffered writes — flush write-behind. */
    vfs_flipc_wb_flush(fd);

    /* #232/#234: serve reads from the FLIPC pipelined read-ahead window
     * when the fast-path is present (vfs_flipc.c) and the server offers
     * it.  Returns >= 0 (and owns the offset update) on success; -1 means
     * fall through to the Mach fs_read path below.  In the umbrella
     * libc.so the no-op stub always returns -1 → Mach path. */
    {
        ssize_t fr = vfs_flipc_read_fastpath(fd, fs_port, handle, buf, count);
        if (fr >= 0)
            return fr;
    }

    kr = fs_read(fs_port, handle, offset, (vfs_u32_t)count,
                 &data, &data_count);
    if (vfs_send_died(kr)) {
        pthread_mutex_lock(&vfs_lock);
        vfs_mark_port_dead_locked(fs_port);
        pthread_mutex_unlock(&vfs_lock);
        return -1;
    }
    if (kr != KERN_SUCCESS)
        return -1;
    /*
     * 🔴 NEVER MORE THAN WAS ASKED FOR (#716).  How much came back is the
     * server's to say, and it was copied as said, into a buffer the caller
     * sized for `count': whichever task held the mount wrote past the end of
     * every reader's buffer.  The mount registry decides who answers, not
     * what an answer may hold, so this holds whoever the server is.  The
     * region is given back, and the read fails as one the server refused.
     */
    if (data_count > count) {
        (void)vm_deallocate(mach_task_self(), (vm_address_t)data,
                            (vm_size_t)data_count);
        return -1;
    }
    if (data_count > 0 && data) {
        memcpy(buf, (void *)data, data_count);
        vm_deallocate(mach_task_self(), (vm_address_t)data,
                      (vm_size_t)data_count);
    }

    pthread_mutex_lock(&vfs_lock);
    e = vfs_fd_get(fd);
    if (e)
        e->offset += data_count;
    pthread_mutex_unlock(&vfs_lock);
    return (ssize_t)data_count;
}

ssize_t
vfs_write(vfs_fd_t fd, const void *buf, size_t count)
{
    struct vfs_fd_entry *e;
    mach_port_t fs_port;
    vfs_u64_t handle;
    vfs_u64_t offset;
    vfs_u32_t written = 0;
    kern_return_t kr;

    if (count > VFS_RW_MAX)
        count = VFS_RW_MAX;             /* #716: a short write, said */

    pthread_mutex_lock(&vfs_lock);
    e = vfs_fd_get(fd);
    if (!e || e->dead) {
        pthread_mutex_unlock(&vfs_lock);
        return -1;
    }
    if (vfs_late_error(e) != KERN_SUCCESS) {
        pthread_mutex_unlock(&vfs_lock);
        return -1;                      /* #728: of a write before this one */
    }
    fs_port = e->fs_port;
    handle  = e->handle;
    offset  = e->offset;
    pthread_mutex_unlock(&vfs_lock);

    /* #232/#234: coalesce into the FLIPC write-behind buffer and emit as
     * few large channel writes.  Returns >= 0 (owns the offset update) or
     * -1 to fall through to the Mach fs_write below.  Umbrella libc.so
     * stub always returns -1 → Mach path. */
    {
        ssize_t wr = vfs_flipc_write_fastpath(fd, fs_port, handle, buf, count);
        if (wr >= 0)
            return wr;
    }

    /* MIG OOL transfers expect to own the buffer, but our caller's
     * 'buf' may live on the stack or be reused.  Pass a copy by value
     * via the inline pointer_t form: MIG copies it for us. */
    kr = fs_write(fs_port, handle, offset, (pointer_t)buf,
                  (mach_msg_type_number_t)count, &written);
    if (vfs_send_died(kr)) {
        pthread_mutex_lock(&vfs_lock);
        vfs_mark_port_dead_locked(fs_port);
        pthread_mutex_unlock(&vfs_lock);
        return -1;
    }
    if (kr != KERN_SUCCESS)
        return -1;
    /*
     * #716: and no more written than was sent.  The count is the server's to
     * say, and the caller's offset moved by it: a server that answered more
     * put the next write past bytes nobody wrote, and told the caller they
     * were written.
     */
    if (written > count)
        return -1;

    pthread_mutex_lock(&vfs_lock);
    e = vfs_fd_get(fd);
    if (e) {
        e->offset += written;
        e->pf_len  = 0;        /* #232: content changed — drop prefetch */
    }
    pthread_mutex_unlock(&vfs_lock);
    return (ssize_t)written;
}

off_t
vfs_lseek(vfs_fd_t fd, off_t offset, int whence)
{
    struct vfs_fd_entry *e;
    off_t new_off = -1;
    vfs_stat_t st;

    /* #232: flush buffered writes so the seek base / future ops are
     * coherent (a jump also ends the contiguous write-behind run). */
    vfs_flipc_wb_flush(fd);

    /* SEEK_END requires a stat for the file size; do it before grabbing
     * the lock to avoid an RPC under the mutex. */
    if (whence == VFS_SEEK_END) {
        if (vfs_fstat(fd, &st) != 0)
            return -1;
    }

    pthread_mutex_lock(&vfs_lock);
    e = vfs_fd_get(fd);
    if (!e || e->dead) {
        pthread_mutex_unlock(&vfs_lock);
        return -1;
    }
    switch (whence) {
    case VFS_SEEK_SET:  new_off = offset;                      break;
    case VFS_SEEK_CUR:  new_off = (off_t)e->offset + offset;   break;
    case VFS_SEEK_END:  new_off = (off_t)st.st_size + offset;  break;
    default:
        pthread_mutex_unlock(&vfs_lock);
        return -1;
    }
    if (new_off < 0) {
        pthread_mutex_unlock(&vfs_lock);
        return -1;
    }
    e->offset = (vfs_u64_t)new_off;
    pthread_mutex_unlock(&vfs_lock);
    return new_off;
}

int
vfs_stat(const char *path, vfs_stat_t *out)
{
    mach_port_t fs_port;
    const char *rel = path;
    kern_return_t kr;

    if (!path || !out || path[0] != '/')
        return VFS_ERR_INVAL;

    vfs_init();

    /* Resolve + stat, retrying once through a fresh resolve if the
     * fs_server proved dead (see vfs_open for the rationale). */
    int attempt;
    for (attempt = 0; attempt < 2; attempt++) {
        pthread_mutex_lock(&vfs_lock);
        fs_port = vfs_resolve_mount(path, &rel);
        pthread_mutex_unlock(&vfs_lock);
        if (fs_port == MACH_PORT_NULL)
            return VFS_ERR_NOENT;

        kr = fs_stat(fs_port, (char *)rel, out);
        if (!vfs_send_died(kr))
            break;
        pthread_mutex_lock(&vfs_lock);
        vfs_mark_port_dead_locked(fs_port);
        pthread_mutex_unlock(&vfs_lock);
    }
    return kr;
}

kern_return_t
vfs_read_whole(const char *path, uint64_t most, vm_address_t *data,
               vm_size_t *bytes)
{
    vm_address_t  at = 0;
    uint64_t      done = 0;
    vfs_stat_t    st;
    vfs_fd_t      fd;
    ssize_t       r = 1;
    kern_return_t kr;

    *data = 0;
    *bytes = 0;
    kr = vfs_open_rc(path, VFS_O_RDONLY, 0, &fd);
    if (kr != KERN_SUCCESS)
        return kr;
    kr = vfs_fstat(fd, &st);
    if (kr == KERN_SUCCESS && st.st_size == 0)
        kr = VFS_ERR_INVAL;
    if (kr == KERN_SUCCESS && st.st_size > most)
        kr = VFS_ERR_FBIG;
    if (kr == KERN_SUCCESS)
        kr = vm_allocate(mach_task_self(), &at, (vm_size_t)st.st_size, TRUE);
    if (kr == KERN_SUCCESS) {
        /* The file's offset is the descriptor's, and a read may be short. */
        for (; done < st.st_size && r > 0; done += r > 0 ? (uint64_t)r : 0)
            r = vfs_read(fd, (char *)at + done, (size_t)(st.st_size - done));
        if (done != st.st_size) {
            (void)vm_deallocate(mach_task_self(), at, (vm_size_t)st.st_size);
            kr = VFS_ERR_IO;
        }
    }
    (void)vfs_close(fd);
    if (kr == KERN_SUCCESS) {
        *data = at;
        *bytes = (vm_size_t)st.st_size;
    }
    return kr;
}

int
vfs_wait_root(unsigned int limit_ms)
{
    mach_port_t port = MACH_PORT_NULL;
    vfs_stat_t st;

    if (netname_wait_mount_for(name_server_port, "/", limit_ms, &port)
        != KERN_SUCCESS)
        return VFS_ROOT_ABSENT;
    /* The port is vfs_stat()'s to look up, and to keep in the mount cache. */
    (void)mach_port_deallocate(mach_task_self(), port);
    return vfs_stat("/", &st);
}

int
vfs_fstat(vfs_fd_t fd, vfs_stat_t *out)
{
    struct vfs_fd_entry *e;
    mach_port_t fs_port;
    vfs_u64_t handle;
    kern_return_t kr;

    if (!out)
        return VFS_ERR_INVAL;

    /* #232: flush buffered writes so st_size reflects them. */
    vfs_flipc_wb_flush(fd);

    pthread_mutex_lock(&vfs_lock);
    e = vfs_fd_get(fd);
    if (!e || e->dead) {
        pthread_mutex_unlock(&vfs_lock);
        return VFS_ERR_BADHANDLE;
    }
    fs_port = e->fs_port;
    handle  = e->handle;
    pthread_mutex_unlock(&vfs_lock);

    kr = fs_fstat(fs_port, handle, out);
    if (vfs_send_died(kr)) {
        pthread_mutex_lock(&vfs_lock);
        vfs_mark_port_dead_locked(fs_port);
        pthread_mutex_unlock(&vfs_lock);
        return kr;
    }
    return kr;
}

/*
 * #964: fs_readdir() gives up to VFS_DIRENT_MAX entries out of line, each
 * carrying the cookie that goes on after it.  When `max' is fewer than came,
 * the next call goes on after the last one copied, and nothing is skipped.
 */
int
vfs_readdir(vfs_fd_t fd, vfs_dirent_t *out, unsigned int max, uint64_t *cookie)
{
    struct vfs_fd_entry *e;
    mach_port_t fs_port;
    vfs_u64_t handle, next = 0;
    pointer_t entries = 0;
    mach_msg_type_number_t count = 0;
    unsigned int got, n;
    kern_return_t kr;

    if (out == NULL || cookie == NULL || max == 0)
        return -1;

    pthread_mutex_lock(&vfs_lock);
    e = vfs_fd_get(fd);
    if (!e || e->dead) {
        pthread_mutex_unlock(&vfs_lock);
        return -1;
    }
    fs_port = e->fs_port;
    handle  = e->handle;
    pthread_mutex_unlock(&vfs_lock);

    kr = fs_readdir(fs_port, handle, (vfs_u64_t)*cookie, &entries, &count,
                    &next);
    if (kr != KERN_SUCCESS) {
        if (vfs_send_died(kr)) {
            pthread_mutex_lock(&vfs_lock);
            vfs_mark_port_dead_locked(fs_port);
            pthread_mutex_unlock(&vfs_lock);
        }
        return -1;
    }
    got = count / (mach_msg_type_number_t)sizeof(vfs_dirent_t);
    n = got < max ? got : max;
    if (n > 0)
        memcpy(out, (const void *)entries, (size_t)n * sizeof(vfs_dirent_t));
    if (entries != 0)
        (void)vm_deallocate(mach_task_self(), (vm_address_t)entries, count);
    *cookie = (n < got) ? out[n - 1].d_cookie : (uint64_t)next;
    return (int)n;
}

int
vfs_sync(vfs_fd_t fd)
{
    struct vfs_fd_entry *e;
    mach_port_t fs_port;
    kern_return_t kr, late;

    /* #232: push buffered writes to the server before syncing. */
    vfs_flipc_wb_flush(fd);

    pthread_mutex_lock(&vfs_lock);
    e = vfs_fd_get(fd);
    if (!e || e->dead) {
        pthread_mutex_unlock(&vfs_lock);
        return -1;
    }
    fs_port = e->fs_port;
    late = vfs_late_error(e);
    pthread_mutex_unlock(&vfs_lock);

    kr = fs_sync(fs_port);
    if (vfs_send_died(kr)) {
        pthread_mutex_lock(&vfs_lock);
        vfs_mark_port_dead_locked(fs_port);
        pthread_mutex_unlock(&vfs_lock);
        return -1;
    }
    return kr == KERN_SUCCESS && late == KERN_SUCCESS ? 0 : -1;
}

/*
 * vfs_mmap — request a Mach memory_object backing this fd's file
 * from the fs_server.  Caller hands the returned send right to
 * vm_map; the kernel will then route faults to the fs server via
 * libfspager (#276 Phase B).
 *
 * The fs_port + handle are read under vfs_lock just like every other
 * op.  Flush the write-behind window first so the memory object
 * starts from a coherent on-server state (matters once we wire
 * MAP_SHARED in Phase D; harmless before).
 */
int
vfs_mmap(vfs_fd_t fd, int prot, int flags, mach_port_t *out_port)
{
    struct vfs_fd_entry *e;
    mach_port_t fs_port;
    vfs_u64_t handle;
    mach_port_t mem_obj = MACH_PORT_NULL;
    kern_return_t kr;

    if (!out_port)
        return -1;

    vfs_flipc_wb_flush(fd);

    pthread_mutex_lock(&vfs_lock);
    e = vfs_fd_get(fd);
    if (!e || e->dead) {
        pthread_mutex_unlock(&vfs_lock);
        return -1;
    }
    fs_port = e->fs_port;
    handle  = e->handle;
    pthread_mutex_unlock(&vfs_lock);

    kr = fs_mmap(fs_port, handle,
                 (vfs_u32_t)prot, (vfs_u32_t)flags, &mem_obj);
    if (vfs_send_died(kr)) {
        pthread_mutex_lock(&vfs_lock);
        vfs_mark_port_dead_locked(fs_port);
        pthread_mutex_unlock(&vfs_lock);
        return -1;
    }
    if (kr != KERN_SUCCESS || mem_obj == MACH_PORT_NULL)
        return -1;

    *out_port = mem_obj;
    return 0;
}

/* ------------------------------------------------------------------ */
/*  fork inheritance support (#262 step 2)                              */
/* ------------------------------------------------------------------ */

/*
 * Collect the distinct fs_server send-right names behind every live
 * (in-use, non-dead) open fd into 'ports'.  Returns the count written,
 * capped at 'max'.  posix_fork.c uses this to re-insert each right into
 * the forked child's IPC space: the child's CoW'd vfs fd table holds
 * these port NAMES but they resolve to nothing until the rights are
 * inserted under the same names.  Distinct because several fds can share
 * one mount's fs_port and inserting a name twice is wasted work.
 */
int
vfs_enum_open_ports(mach_port_t *ports, int max)
{
    int n = 0;
    int i, j;

    if (!ports || max <= 0)
        return 0;

    pthread_mutex_lock(&vfs_lock);
    for (i = 0; i < VFS_MAX_FDS && n < max; i++) {
        mach_port_t p;
        int dup = 0;
        if (!vfs_fds[i].in_use || vfs_fds[i].dead)
            continue;
        p = vfs_fds[i].fs_port;
        if (p == MACH_PORT_NULL)
            continue;
        for (j = 0; j < n; j++)
            if (ports[j] == p) { dup = 1; break; }
        if (!dup)
            ports[n++] = p;
    }
    pthread_mutex_unlock(&vfs_lock);
    return n;
}

/*
 * Read out the persistent state of one open fd (#262 step 3, execve
 * handoff).  Returns 0 on success, -1 if the fd is invalid/dead.
 */
int
vfs_export_fd(vfs_fd_t fd, mach_port_t *port, vfs_u64_t *handle,
              vfs_u64_t *offset, int *flags, uint8_t *type)
{
    struct vfs_fd_entry *e;

    pthread_mutex_lock(&vfs_lock);
    e = vfs_fd_get(fd);
    if (!e || e->dead) {
        pthread_mutex_unlock(&vfs_lock);
        return -1;
    }
    if (port)   *port   = e->fs_port;
    if (handle) *handle = e->handle;
    if (offset) *offset = e->offset;
    if (flags)  *flags  = e->flags;
    if (type)   *type   = e->type;
    pthread_mutex_unlock(&vfs_lock);
    return 0;
}

/*
 * Recreate an fd entry from previously-exported state (#262 step 3).
 * 'port' must already be a valid send right in this task's IPC space
 * (the execve handoff inserts it before calling this).  Returns the new
 * vfs_fd_t, or VFS_FD_INVALID if the table is full.
 */
vfs_fd_t
vfs_import_fd(mach_port_t port, vfs_u64_t handle, vfs_u64_t offset,
              int flags, uint8_t type)
{
    vfs_fd_t fd;

    vfs_init();
    pthread_mutex_lock(&vfs_lock);
    fd = vfs_fd_alloc();
    if (fd == VFS_FD_INVALID) {
        pthread_mutex_unlock(&vfs_lock);
        return VFS_FD_INVALID;
    }
    vfs_fds[fd].in_use  = 1;
    vfs_fds[fd].dead    = 0;
    vfs_fds[fd].fs_port = port;
    vfs_fds[fd].handle  = handle;
    vfs_fds[fd].offset  = offset;
    vfs_fds[fd].flags   = flags;
    vfs_fds[fd].type    = type;
    pthread_mutex_unlock(&vfs_lock);
    return fd;
}

/* ------------------------------------------------------------------ */
/*  Namespace operations (v0.3.0, #231)                                */
/* ------------------------------------------------------------------ */

#define VFS_COPY_CHUNK  8192

int
vfs_unlink(const char *path)
{
    mach_port_t fs_port;
    const char *rel = path;
    kern_return_t kr = KERN_FAILURE;
    int attempt;

    if (!path || path[0] != '/')
        return VFS_ERR_INVAL;

    vfs_init();

    for (attempt = 0; attempt < 2; attempt++) {
        pthread_mutex_lock(&vfs_lock);
        fs_port = vfs_resolve_mount(path, &rel);
        pthread_mutex_unlock(&vfs_lock);
        if (fs_port == MACH_PORT_NULL)
            return VFS_ERR_NOENT;

        kr = fs_unlink(fs_port, (char *)rel);
        if (!vfs_send_died(kr))
            break;
        pthread_mutex_lock(&vfs_lock);
        vfs_mark_port_dead_locked(fs_port);
        pthread_mutex_unlock(&vfs_lock);
    }
    return kr;
}

/*
 * #599: the server has had fs_mkdir and fs_rmdir since #231; nothing on this
 * side asked them.  The same shape as vfs_unlink.
 */
int
vfs_mkdir(const char *path, int mode)
{
    mach_port_t fs_port;
    const char *rel = path;
    kern_return_t kr = KERN_FAILURE;
    int attempt;

    if (!path || path[0] != '/')
        return VFS_ERR_INVAL;

    vfs_init();

    for (attempt = 0; attempt < 2; attempt++) {
        pthread_mutex_lock(&vfs_lock);
        fs_port = vfs_resolve_mount(path, &rel);
        pthread_mutex_unlock(&vfs_lock);
        if (fs_port == MACH_PORT_NULL)
            return VFS_ERR_NOENT;

        kr = fs_mkdir(fs_port, (char *)rel, mode);
        if (!vfs_send_died(kr))
            break;
        pthread_mutex_lock(&vfs_lock);
        vfs_mark_port_dead_locked(fs_port);
        pthread_mutex_unlock(&vfs_lock);
    }
    return kr;
}

int
vfs_rmdir(const char *path)
{
    mach_port_t fs_port;
    const char *rel = path;
    kern_return_t kr = KERN_FAILURE;
    int attempt;

    if (!path || path[0] != '/')
        return VFS_ERR_INVAL;

    vfs_init();

    for (attempt = 0; attempt < 2; attempt++) {
        pthread_mutex_lock(&vfs_lock);
        fs_port = vfs_resolve_mount(path, &rel);
        pthread_mutex_unlock(&vfs_lock);
        if (fs_port == MACH_PORT_NULL)
            return VFS_ERR_NOENT;

        kr = fs_rmdir(fs_port, (char *)rel);
        if (!vfs_send_died(kr))
            break;
        pthread_mutex_lock(&vfs_lock);
        vfs_mark_port_dead_locked(fs_port);
        pthread_mutex_unlock(&vfs_lock);
    }
    return kr;
}

int
vfs_copy(const char *src, const char *dst)
{
    vfs_fd_t s, d;
    char buf[VFS_COPY_CHUNK];
    ssize_t n;
    int rc = 0;

    if (!src || !dst || src[0] != '/' || dst[0] != '/')
        return -1;

    s = vfs_open(src, VFS_O_RDONLY, 0);
    if (s == VFS_FD_INVALID)
        return -1;
    d = vfs_open(dst, VFS_O_RDWR | VFS_O_CREAT | VFS_O_TRUNC, 0644);
    if (d == VFS_FD_INVALID) {
        vfs_close(s);
        return -1;
    }

    for (;;) {
        n = vfs_read(s, buf, sizeof buf);
        if (n < 0) { rc = -1; break; }
        if (n == 0) break;                  /* EOF */
        ssize_t off = 0;
        while (off < n) {
            ssize_t w = vfs_write(d, buf + off, (size_t)(n - off));
            if (w <= 0) { rc = -1; break; }
            off += w;
        }
        if (rc != 0) break;
    }

    vfs_close(s);
    vfs_close(d);
    return rc;
}

int
vfs_rename(const char *oldpath, const char *newpath)
{
    mach_port_t po, pn;
    const char *orel = oldpath, *nrel = newpath;
    kern_return_t kr = KERN_FAILURE;
    int attempt;

    if (!oldpath || !newpath || oldpath[0] != '/' || newpath[0] != '/')
        return VFS_ERR_INVAL;

    vfs_init();

    for (attempt = 0; attempt < 2; attempt++) {
        pthread_mutex_lock(&vfs_lock);
        po = vfs_resolve_mount(oldpath, &orel);
        pn = vfs_resolve_mount(newpath, &nrel);
        pthread_mutex_unlock(&vfs_lock);
        if (po == MACH_PORT_NULL || pn == MACH_PORT_NULL)
            return VFS_ERR_NOENT;

        /* Different mounts can't share an atomic rename — POSIX returns
         * EXDEV; we synthesize it as copy + unlink of the source. */
        if (po != pn) {
            if (vfs_copy(oldpath, newpath) != 0)
                return VFS_ERR_IO;
            return vfs_unlink(oldpath);
        }

        kr = fs_rename(po, (char *)orel, (char *)nrel);
        if (!vfs_send_died(kr))
            break;
        pthread_mutex_lock(&vfs_lock);
        vfs_mark_port_dead_locked(po);
        pthread_mutex_unlock(&vfs_lock);
    }
    return kr;
}
