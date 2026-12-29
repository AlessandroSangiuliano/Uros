/*
 * libposix-uros — execve fd-inheritance: serialise (parent) + absorb
 * (new image).  See uros_fd_handoff.h for the wire format and the
 * end-to-end rationale.  This TU owns the Mach + libvfs glue; posix_fd.c
 * stays freestanding and only exposes the POSIX-fd table accessors.
 *
 * Author: Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * License: MIT
 */

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <mach.h>
#include <mach/mach_traps.h>
#include <mach/mach_interface.h>

#include "libvfs.h"                 /* vfs_export_fd / vfs_import_fd / vfs_fd_t */
#include "uros_fd_handoff.h"
#include "exec_types.h"             /* EXEC_FD_HANDOFF_VA */
#include "posix_pipe.h"             /* pipes across execve (#904) */
#include "pipe_types.h"             /* PIPE_END_READ, PIPE_END_WRITE */

_Static_assert(UROS_FD_HANDOFF_FIFO == VFS_FT_FIFO,
               "a pipe's handoff record must carry libvfs's FIFO type");

/* POSIX-fd table accessors (posix_fd.c). */
extern int  __uros_pfd_enum_inheritable(int *posix_fds, vfs_fd_t *vfds, int max);
extern void __uros_pfd_install(int posix_fd, vfs_fd_t vfd);
extern void __uros_pfd_install_lent(int posix_fd, vfs_fd_t vfd);	/* #1165 */
extern vfs_fd_t __uros_pfd_cloexec_file(int fd);			/* #1165 */
extern long __uros_close(int fd);
extern long __uros_dup2(int oldfd, int newfd);
extern long __uros_open(const char *path, int flags, int mode);
extern long __uros_tcsetpgrp_own_group(int fd);			/* #1165 */
extern void __uros_sig_inherit(int has_mask, uint64_t mask, uint64_t ignored);
extern void _exit(int status) __attribute__((noreturn));
extern int  __uros_pfd_install_alias(int posix_fd, int of_fd);
extern int  __uros_pfd_enum_pipes(int *posix_fds, struct uros_pipe **pipes,
                                  int *ends, int *nonblock, int *desc, int max);
extern int  __uros_pfd_cloexec_pipe(int fd, struct uros_pipe **pipe, int *end,
                                    int *nonblock, int *desc);	/* #1204 */
extern int  __uros_pfd_install_pipe(int posix_fd, struct uros_pipe *p, int end,
                                    int nonblock);

/* libvfs handoff helpers (header-less: libvfs.h omits them by design). */
extern int      vfs_export_fd(vfs_fd_t fd, mach_port_t *port, uint64_t *handle,
                              uint64_t *offset, int *flags, uint8_t *type);
extern vfs_fd_t vfs_import_fd(mach_port_t port, uint64_t handle, uint64_t offset,
                              int flags, uint8_t type);

/*
 * The description that a record stands for in this task, by which a second
 * descriptor of it is told from another open of the same file (#897): a file's
 * libvfs fd, and for a pipe's end, below them, its description's index.
 */
#define DESC_OF_PIPE(desc)  (VFS_FD_INVALID - 1 - (desc))

/*
 * Record `posix_fd' as record `out', a second name of an earlier record with
 * description `what', if there is one: the new image gives both one offset;
 * exported twice, they came out two opens of the file, each writing over what
 * the other wrote (#897).  Returns 1, or 0.
 */
static int
second_name(struct uros_fd_handoff *blob, int *of, int out, int what,
            int posix_fd)
{
    for (int j = 0; j < out; j++)
        if (of[j] == what && blob->recs[j].same_as == 0) {
            blob->recs[out] = blob->recs[j];
            blob->recs[out].posix_fd = posix_fd;
            blob->recs[out].same_as  = (uint8_t)(j + 1);
            of[out] = what;
            return 1;
        }
    return 0;
}

/* And as a file's own record, with libvfs fd `vfd'.  Returns 1, or 0. */
static int
file_record(struct uros_fd_handoff *blob, int *of, int out, vfs_fd_t vfd,
            int posix_fd)
{
    struct uros_fd_handoff_rec *r = &blob->recs[out];
    mach_port_t port = MACH_PORT_NULL;
    uint64_t    handle = 0, offset = 0;
    int         flags = 0;
    uint8_t     type = 0;

    if (vfs_export_fd(vfd, &port, &handle, &offset, &flags, &type) != 0 ||
        port == MACH_PORT_NULL)
        return 0;
    memset(r, 0, sizeof *r);
    r->posix_fd = posix_fd;
    r->fs_port  = (uint32_t)port;
    r->handle   = handle;
    r->offset   = offset;
    r->flags    = flags;
    r->type     = type;
    of[out] = vfd;
    return 1;
}

/* And as a pipe's end's (#904). */
static void
pipe_record(struct uros_fd_handoff *blob, int *of, int out,
            const struct uros_pipe *p, int end, int nonblock, int desc,
            int posix_fd)
{
    struct uros_fd_handoff_rec *r = &blob->recs[out];

    memset(r, 0, sizeof *r);
    r->posix_fd = posix_fd;
    r->fs_port  = p->port;
    r->handle   = p->token[end];
    r->flags    = (end == PIPE_END_WRITE ? UROS_FD_HANDOFF_PIPE_WRITE : 0) |
                  (nonblock ? UROS_FD_HANDOFF_PIPE_NONBLOCK : 0);
    r->type     = UROS_FD_HANDOFF_FIFO;
    of[out] = DESC_OF_PIPE(desc);
}

/*
 * Parent side: fill 'blob' with every surviving (non-CLOEXEC) open fd, and `of'
 * with the description of each.  Returns the record count.
 */
static int
serialize_fds(struct uros_fd_handoff *blob, int *of)
{
    int posix_fds[UROS_FD_HANDOFF_MAX];
    vfs_fd_t vfds[UROS_FD_HANDOFF_MAX];
    int n, i, out = 0;

    /* #232: push any buffered writes to the fs_servers before execve —
     * the write-behind buffers live in this (about-to-be-replaced) task's
     * heap and would otherwise be lost. */
    vfs_flush_all();

    memset(blob, 0, sizeof(*blob));
    blob->magic = UROS_FD_HANDOFF_MAGIC;

    n = __uros_pfd_enum_inheritable(posix_fds, vfds, UROS_FD_HANDOFF_MAX);
    for (i = 0; i < n; i++)
        if (second_name(blob, of, out, vfds[i], posix_fds[i]) ||
            file_record(blob, of, out, vfds[i], posix_fds[i]))
            out++;

    /*
     * #904: the pipe ends, after the files, from fd 0 up; same_as is the
     * earlier record's index in the whole blob.
     */
    {
        int               pfd[UROS_FD_HANDOFF_MAX], ends[UROS_FD_HANDOFF_MAX];
        int               nb[UROS_FD_HANDOFF_MAX], desc[UROS_FD_HANDOFF_MAX];
        struct uros_pipe *pp[UROS_FD_HANDOFF_MAX];
        int               k = __uros_pfd_enum_pipes(pfd, pp, ends, nb, desc,
                                                    UROS_FD_HANDOFF_MAX - out);

        for (i = 0; i < k; i++, out++)
            if (!second_name(blob, of, out, DESC_OF_PIPE(desc[i]), pfd[i]))
                pipe_record(blob, of, out, pp[i], ends[i], nb[i], desc[i],
                            pfd[i]);
    }
    blob->count = (uint32_t)out;
    return out;
}

/*
 * An execve's descriptors.  Returns the record count; the caller (posix_exec.c)
 * then inserts each rec.fs_port send right into the new task and vm_write's the
 * blob.
 */
int
__uros_serialize_fds(struct uros_fd_handoff *blob)
{
    int of[UROS_FD_HANDOFF_MAX];

    return serialize_fds(blob, of);
}

/*
 * #1165: a posix_spawn()'s descriptors.  Those an execve would hand over, each
 * marked lent: the parent goes on holding them, and the child's last close of
 * one must not close it at its server (#932).  And then each of `src', the
 * sources of the file actions' dup2()s, that this task marked close-on-exec and
 * so is not among them: handed over too, marked to be closed once the child's
 * actions have run.  Such a pipe's end was left out until #1204, and popen(),
 * whose pipe is one, had a child that ended with 127.  A source that this task
 * does not hold is not handed over, and the child's dup2() from it answers
 * EBADF, as it would after a fork.  Returns the record count.
 */
int
__uros_serialize_fds_lent(struct uros_fd_handoff *blob, const int *src,
                          int nsrc)
{
    int of[UROS_FD_HANDOFF_MAX];
    int out = serialize_fds(blob, of), i, j;

    for (i = 0; i < out; i++)
        if (blob->recs[i].type != UROS_FD_HANDOFF_FIFO)
            blob->recs[i].share = UROS_FD_HANDOFF_LENT;
    for (i = 0; i < nsrc && out < UROS_FD_HANDOFF_MAX; i++) {
        struct uros_pipe *p;
        int      have = 0, end, nonblock, desc;
        vfs_fd_t vfd;

        for (j = 0; j < out; j++)
            if (blob->recs[j].posix_fd == src[i])
                have = 1;
        if (have)
            continue;
        vfd = __uros_pfd_cloexec_file(src[i]);
        if (vfd != VFS_FD_INVALID) {
            if (!second_name(blob, of, out, vfd, src[i]) &&
                !file_record(blob, of, out, vfd, src[i]))
                continue;
            blob->recs[out].share = UROS_FD_HANDOFF_LENT;
        } else if (__uros_pfd_cloexec_pipe(src[i], &p, &end, &nonblock,
                                           &desc)) {
            if (!second_name(blob, of, out, DESC_OF_PIPE(desc), src[i]))
                pipe_record(blob, of, out, p, end, nonblock, desc, src[i]);
        } else {
            continue;
        }
        blob->recs[out].share |= UROS_FD_HANDOFF_CLOSE_AFTER;
        out++;
    }
    blob->count = (uint32_t)out;
    return out;
}

/*
 * The page this image's maker left it, a copy, read the first time it is asked
 * for: what it says of signals is taken before the program has its signal port
 * (__uros_absorb_signal_state()), and the descriptors after.  NULL when there
 * is none, as for what bootstrap loads: vm_read() of a page that is not there
 * is refused, and does not fault.
 */
static const unsigned char *
handoff_page(void)
{
    static const unsigned char *page;
    pointer_t data = 0;
    mach_msg_type_number_t cnt = 0;

    if (page != NULL)
        return page;
    if (vm_read(mach_task_self(), (vm_address_t)EXEC_FD_HANDOFF_VA,
                EXEC_FD_HANDOFF_SIZE, &data, &cnt) != KERN_SUCCESS)
        return NULL;
    if (cnt < EXEC_FD_HANDOFF_SIZE ||
        ((const struct uros_fd_handoff *)data)->magic != UROS_FD_HANDOFF_MAGIC) {
        (void)vm_deallocate(mach_task_self(), (vm_address_t)data, cnt);
        return NULL;
    }
    page = (const unsigned char *)data;
    return page;
}

/* The page's second half, a posix_spawn()'s or an execve's; NULL without. */
static const struct uros_spawn_handoff *
spawn_half(const unsigned char *page)
{
    const struct uros_spawn_handoff *h =
        (const void *)(page + UROS_SPAWN_HANDOFF_OFFSET);

    if (h->magic != UROS_SPAWN_HANDOFF_MAGIC ||
        h->bytes > UROS_SPAWN_HANDOFF_ROOM - sizeof *h)
        return NULL;
    return h;
}

/*
 * The signal mask and the signals to ignore that this image starts with, taken
 * (#1165, #1169).  __uros_signals_init() calls this before the program has its
 * signal port: a signal that waited for it is acted on as they say (#1201).
 */
void
__uros_absorb_signal_state(void)
{
    const unsigned char *page = handoff_page();
    const struct uros_spawn_handoff *h = page != NULL ? spawn_half(page) : NULL;

    if (h != NULL)
        __uros_sig_inherit((h->flags & UROS_SPAWN_HAS_MASK) != 0, h->sigmask,
                           h->ignored);
}

/*
 * #1165: the file actions a posix_spawn() handed its child, run in the order
 * they were added, as POSIX has a child run them before its exec: close,
 * dup2, open, and glibc's tcsetpgrp, which makes the child's group its
 * terminal's foreground one before any code of the program's own has run, so
 * that a foreground job's first command never reads its terminal from the
 * background.  `after' lists the descriptors to close once they have run,
 * and an action that makes one of them anew takes it off the list: a dup2()
 * onto it, an open() of it, or a dup2() of it onto itself, which POSIX says
 * clears its close-on-exec.  An action that fails ends the child with status
 * 127, before its main(): what posix_spawn() then gave its caller is the pid
 * of a child that exits 127, as POSIX allows.  A close() of a descriptor that
 * names nothing is no failure, as musl's child counted it none.
 */
static void
drop_after(int *after, int nafter, int fd)
{
    for (int i = 0; i < nafter; i++)
        if (after[i] == fd)
            after[i] = -1;
}

static void
run_spawn_actions(const unsigned char *page, int *after, int nafter)
{
    const struct uros_spawn_handoff *h = spawn_half(page);
    const unsigned char *p, *end;
    uint32_t i;
    long r, t;

    if (h == NULL)
        return;
    p = (const unsigned char *)(h + 1);
    end = p + h->bytes;
    for (i = 0; i < h->nactions; i++) {
        const struct uros_spawn_action *a = (const void *)p;
        size_t len = sizeof *a;

        if (p + len > end)
            _exit(127);
        if (a->cmd == UROS_SPAWN_ACT_OPEN) {
            const char *path = (const char *)(a + 1);

            len = (sizeof *a + a->pathlen + 7) & ~(size_t)7;
            if (a->pathlen == 0 || p + len > end ||
                path[a->pathlen - 1] != '\0')
                _exit(127);
            t = __uros_open(path, a->oflag, (int)a->mode);
            if (t < 0)
                _exit(127);
            if (t != a->fd) {
                r = __uros_dup2((int)t, a->fd);
                (void)__uros_close((int)t);
                if (r < 0)
                    _exit(127);
            }
            drop_after(after, nafter, a->fd);
        } else if (a->cmd == UROS_SPAWN_ACT_DUP2) {
            if (a->srcfd != a->fd && __uros_dup2(a->srcfd, a->fd) < 0)
                _exit(127);
            drop_after(after, nafter, a->fd);
        } else if (a->cmd == UROS_SPAWN_ACT_CLOSE) {
            (void)__uros_close(a->fd);
            drop_after(after, nafter, a->fd);
        } else if (a->cmd == UROS_SPAWN_ACT_TCSETPGRP) {
            if (__uros_tcsetpgrp_own_group(a->fd) < 0)
                _exit(127);
        } else {
            _exit(127);
        }
        p += len;
    }
    for (i = 0; i < (uint32_t)nafter; i++)
        if (after[i] >= 0)
            (void)__uros_close(after[i]);
}

/*
 * New-image side: rebuild the fd tables from the handoff page, if one
 * was planted.  Called from musl's __uros_libc_init before main runs.
 */
void
__uros_absorb_inherited_fds(void)
{
    const unsigned char *page = handoff_page();
    const struct uros_fd_handoff *h = (const void *)page;
    uint32_t i;

    int after[UROS_FD_HANDOFF_MAX];
    int nafter = 0;

    if (page == NULL)
        return;                     /* no handoff page — normal startup */

    for (i = 0; i < h->count && i < UROS_FD_HANDOFF_MAX; i++) {
        const struct uros_fd_handoff_rec *r = &h->recs[i];

        if (r->share & UROS_FD_HANDOFF_CLOSE_AFTER)
            after[nafter++] = r->posix_fd;

        /* #897: a second name of an earlier record's description.  Only an
         * earlier one: same_as is 1 + its index, so it is below i + 1. */
        if (r->same_as != 0 && r->same_as <= i) {
            (void)__uros_pfd_install_alias(r->posix_fd,
                                           h->recs[r->same_as - 1].posix_fd);
            continue;
        }
        if (r->same_as != 0)
            continue;               /* names a record at or after itself */
        /* #904: a pipe end, mapped from pipe_server, its token kept. */
        if (r->type == UROS_FD_HANDOFF_FIFO) {
            int end = (r->flags & UROS_FD_HANDOFF_PIPE_WRITE) ?
                      PIPE_END_WRITE : PIPE_END_READ;
            struct uros_pipe *p = __uros_pipe_adopt(r->fs_port,
                                                    (unsigned int)r->handle,
                                                    end);
            if (p != NULL &&
                __uros_pfd_install_pipe(r->posix_fd, p, end,
                    (r->flags & UROS_FD_HANDOFF_PIPE_NONBLOCK) != 0) != 0 &&
                p->refs == 0)
                __uros_pipe_free(p);    /* no description took it */
            continue;
        }
        vfs_fd_t vfd = vfs_import_fd((mach_port_t)r->fs_port, r->handle,
                                     r->offset, r->flags, r->type);
        if (vfd != VFS_FD_INVALID && (r->share & UROS_FD_HANDOFF_LENT))
            __uros_pfd_install_lent(r->posix_fd, vfd);
        else if (vfd != VFS_FD_INVALID)
            __uros_pfd_install(r->posix_fd, vfd);
    }

    /* #1165: what a posix_spawn() asked of this child, after its descriptors. */
    run_spawn_actions(page, after, nafter);

    (void)vm_deallocate(mach_task_self(), (vm_address_t)page,
                        EXEC_FD_HANDOFF_SIZE);
}
