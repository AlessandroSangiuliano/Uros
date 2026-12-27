/*
 * Copyright 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 *
 * Permission is hereby granted, free of charge, to any person obtaining
 * a copy of this software and associated documentation files (the
 * "Software"), to deal in the Software without restriction, including
 * without limitation the rights to use, copy, modify, merge, publish,
 * distribute, sublicense, and/or sell copies of the Software, and to
 * permit persons to whom the Software is furnished to do so, subject to
 * the following conditions:
 *
 * The above copyright notice and this permission notice shall be
 * included in all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND.
 */

/*
 * libcap.c — client-side wrappers around the cap_server MIG interface.
 *
 * Thread-safety: cap_server_port() caches the port after first lookup
 * with no lock — concurrent callers may race on the first assignment
 * but will all converge to the same port send right, and the race is
 * harmless since netname_look_up is idempotent.
 */

#include <stddef.h>
#include <string.h>

#include <mach.h>
#include <mach/mach_port.h>
#include <mach_init.h>
#include <mach/cap_types.h>
#include <mach/urmach_identity.h>	/* #747: cap_self */
#include <mach/mach_traps.h>	/* the cap traps, declared once (#426) */
#include <mach/mach_host.h>	/* urmach_task_rights_port (#938) */
#include <mach/task_rights.h>	/* URMACH_TASK_RIGHTS_IDENTITY (#938) */

#include "libcap.h"

/*
 * MIG-generated user stub prototypes (from cap_server.defs).  Included
 * via the build system's generated header search path.
 */
#include "cap_server.h"

/*
 * netname_look_up: return a send right for the named service.
 */
extern kern_return_t netname_look_up(mach_port_t server_port,
                                     char *host_name,
                                     char *service_name,
                                     mach_port_t *service_port);

#define CAP_SERVER_NETNAME   "cap_server"

static mach_port_t cached_cap_port = MACH_PORT_NULL;

mach_port_t
cap_server_port(void)
{
    mach_port_t port;
    kern_return_t kr;

    /*
     * 🔴 THE PER-TASK PORT WINS OVER THE CACHE, AND IT DID NOT (#511).
     *
     * The cache used to be consulted first, so whichever server port was
     * resolved on the FIRST call was the one this task used for the rest of
     * its life -- and for a task whose per-task port arrives after that
     * first call, the pinned one is the well-known permissive server.
     *
     * bootstrap is exactly that task, and it is not a corner case: it calls
     * cap_provision for every child it starts, which resolves and caches the
     * well-known port long before it provisions ITSELF.  Its own request
     * then went to the permissive server while its manifest sat unread.
     *
     * 🔑 So the cache is for the netname lookup, which is the expensive part
     * and the only part worth remembering.  A per-task port is authority and
     * is checked every time.
     */
    if (mach_cap_port != MACH_PORT_NULL)
        return mach_cap_port;

    if (cached_cap_port != MACH_PORT_NULL)
        return cached_cap_port;

    /*
     * #216 v2.1 — prefer the per-task cap_port stamped by bootstrap
     * (TASK_CAP_PORT, exposed by libmach as mach_cap_port).  Manifest
     * enforcement runs on this path.  Fall back to the well-known
     * netname-looked-up cap_server (legacy / permissive) when no
     * per-task port was provisioned: bootstrap itself, unmigrated
     * servers, or tasks created outside the bootstrap-managed
     * lineage.
     */
    if (mach_cap_port != MACH_PORT_NULL) {
        cached_cap_port = mach_cap_port;
        return cached_cap_port;
    }

    /*
     * #744: the cap_server bootstrap started, from the registered port every
     * task inherits, before any name.  The name was whoever checked it in
     * first, and the first port found was kept for the task's life.  The name
     * is still asked by a task outside bootstrap's lineage, which has no slot;
     * the name server publishes it for the same port before anyone can ask.
     */
    if (MACH_PORT_VALID(urmach_cap_server_port)) {
        cached_cap_port = urmach_cap_server_port;
        return cached_cap_port;
    }

    kr = netname_look_up(name_server_port, "",
                         (char *)CAP_SERVER_NETNAME, &port);
    if (kr != KERN_SUCCESS)
        return MACH_PORT_NULL;

    cached_cap_port = port;
    return port;
}

/*
 * Helpers: the on-wire blob is sizeof(struct uros_cap).  We memcpy
 * between the struct and the byte array to keep the public API typed
 * while matching the opaque MIG transport.
 */

kern_return_t
cap_request(uint32_t resource_type,
            uint64_t resource_id,
            uint64_t ops,
            uint32_t lifetime_ms,
            struct uros_cap *out)
{
    mach_port_t srv = cap_server_port();
    if (srv == MACH_PORT_NULL) return CAP_ERR_INTERNAL;
    if (out == NULL) return CAP_ERR_INVALID_TOKEN;

    char buf[CAP_TOKEN_MAX];
    mach_msg_type_number_t buflen = CAP_TOKEN_MAX;

    kern_return_t kr = mig_cap_acquire(srv, resource_type, resource_id, ops,
                                       lifetime_ms, buf, &buflen);
    if (kr != KERN_SUCCESS) return kr;
    if (buflen != sizeof(struct uros_cap)) return CAP_ERR_INVALID_TOKEN;

    memcpy(out, buf, sizeof(struct uros_cap));
    return KERN_SUCCESS;
}

kern_return_t
cap_request_to_drive(uint32_t resource_type,
                     uint64_t resource_id,
                     uint64_t ops,
                     struct uros_cap *out)
{
    /* What the policy may say of a driver beside its operations, all of it
     * first and none of it last: each is asked for by itself too, since a
     * manifest may give either (#1181, #619). */
    static const uint64_t leave[] = {
        CAP_OP_PCI_BESIDE | CAP_OP_PCI_UNCONFINED,
        CAP_OP_PCI_UNCONFINED,
        CAP_OP_PCI_BESIDE,
        0
    };
    kern_return_t kr = CAP_ERR_NOT_IN_MANIFEST;
    unsigned      i;

    for (i = 0; i < sizeof leave / sizeof leave[0]
                && kr == CAP_ERR_NOT_IN_MANIFEST; i++)
        kr = cap_request(resource_type, resource_id, ops | leave[i], 0, out);
    return kr;
}

kern_return_t
__attribute__((weak)) cap_derive(const struct uros_cap *parent,
           uint64_t reduced_ops,
           uint32_t lifetime_ms,
           struct uros_cap *out)
{
    mach_port_t srv = cap_server_port();
    if (srv == MACH_PORT_NULL) return CAP_ERR_INTERNAL;
    if (parent == NULL || out == NULL) return CAP_ERR_INVALID_TOKEN;

    char in_buf[CAP_TOKEN_MAX];
    char out_buf[CAP_TOKEN_MAX];
    mach_msg_type_number_t out_len = CAP_TOKEN_MAX;

    memcpy(in_buf, parent, sizeof(struct uros_cap));

    kern_return_t kr = mig_cap_derive(srv, in_buf,
                                      (mach_msg_type_number_t)sizeof(struct uros_cap),
                                      reduced_ops, lifetime_ms,
                                      out_buf, &out_len);
    if (kr != KERN_SUCCESS) return kr;
    if (out_len != sizeof(struct uros_cap)) return CAP_ERR_INVALID_TOKEN;

    memcpy(out, out_buf, sizeof(struct uros_cap));
    return KERN_SUCCESS;
}

/*
 * #747: a child for another task, named by a port it receives on -- the
 * child's owner is that task, so only it can present the child.  Weak, as the
 * three above are: cap_server links this library and its routine of the same
 * name is the one it means.
 */
kern_return_t
__attribute__((weak)) cap_derive_for(const struct uros_cap *parent,
               uint64_t reduced_ops,
               uint32_t lifetime_ms,
               mach_port_t delegate,
               struct uros_cap *out)
{
    mach_port_t srv = cap_server_port();
    if (srv == MACH_PORT_NULL) return CAP_ERR_INTERNAL;
    if (parent == NULL || out == NULL) return CAP_ERR_INVALID_TOKEN;

    char in_buf[CAP_TOKEN_MAX];
    char out_buf[CAP_TOKEN_MAX];
    mach_msg_type_number_t out_len = CAP_TOKEN_MAX;

    memcpy(in_buf, parent, sizeof(struct uros_cap));

    kern_return_t kr = mig_cap_derive_for(srv, in_buf,
                                          (mach_msg_type_number_t)sizeof(struct uros_cap),
                                          reduced_ops, lifetime_ms, delegate,
                                          out_buf, &out_len);
    if (kr != KERN_SUCCESS) return kr;
    if (out_len != sizeof(struct uros_cap)) return CAP_ERR_INVALID_TOKEN;

    memcpy(out, out_buf, sizeof(struct uros_cap));
    return KERN_SUCCESS;
}

kern_return_t
__attribute__((weak)) cap_revoke(uint64_t cap_id)
{
    mach_port_t srv = cap_server_port();
    if (srv == MACH_PORT_NULL) return CAP_ERR_INTERNAL;
    return mig_cap_revoke(srv, cap_id);
}

kern_return_t
__attribute__((weak)) cap_subscribe_revoke(mach_port_t notify_port)
{
    mach_port_t srv = cap_server_port();
    if (srv == MACH_PORT_NULL) return CAP_ERR_INTERNAL;
    /*
     * mach_port_send_t in MIG expands to (port, type) at the wire.  COPY_SEND:
     * the caller keeps its right, and cap_server holds one of its own.  (This
     * said MOVE_SEND, which the call never passed.)
     */
    return mig_cap_subscribe_revoke(srv, notify_port,
                                    MACH_MSG_TYPE_COPY_SEND);
}

kern_return_t
__attribute__((weak)) cap_verify(const struct uros_cap *token, uint64_t presenter,
                                 uint32_t resource_type, uint64_t op,
                                 uint64_t resource_id)
{
    mach_port_t srv = cap_server_port();
    if (srv == MACH_PORT_NULL) return CAP_ERR_INTERNAL;
    if (token == NULL) return CAP_ERR_INVALID_TOKEN;

    char buf[CAP_TOKEN_MAX];
    memcpy(buf, token, sizeof(struct uros_cap));

    return mig_cap_verify(srv, buf,
                          (mach_msg_type_number_t)sizeof(struct uros_cap),
                          presenter, resource_type, op, resource_id);
}

/*
 * ⚠️ The declarations of the capability traps used to be HERE, with a comment saying no kernel-facing header shipped them.  That was
 * true and it was the problem: a token is a pointer, the other half of these
 * calls is an assembly stub that carries no types, and nothing anywhere
 * compared this file's idea of them with the kernel's.  They are declared in
 * <mach/mach_traps.h> now -- which kern/syscall_sw.c also includes, so the
 * trap table and this call site finally see one prototype (#426, #448).
 */

kern_return_t
cap_verify_local(const struct uros_cap *token,
                 uint64_t presenter,
                 uint32_t resource_type,
                 uint32_t op,
                 uint64_t resource_id)
{
    if (token == NULL) return CAP_ERR_INVALID_TOKEN;
    return urmach_cap_verify(token, presenter, resource_type, op, resource_id);
}

uint64_t
cap_self(void)
{
    static uint64_t        self;
    security_token_t       tok;
    mach_msg_type_number_t n = TASK_SECURITY_TOKEN_COUNT;

    if (self == 0 &&
        task_info(mach_task_self(), TASK_SECURITY_TOKEN, (task_info_t)&tok,
                  &n) == KERN_SUCCESS)
        self = urmach_identity_of(tok);
    return self;
}

/*
 * ⚠️ Hand-written, and it shadows the generated one rather than agreeing with
 * it -- so it went stale the moment the stub's signature moved.  #432 made an
 * in-line argument sent IN a `const' pointer, because that is what the stub
 * does with it, and this declaration said `char *' and turned a corrected
 * prototype into a link-time contradiction the compiler caught.
 *
 * 🔑 Kept and corrected rather than replaced with the generated header,
 * because including it here would pull cap_server's whole interface into a
 * library that wants one routine out of it.  The cost of that choice is
 * exactly this: a second copy of a signature, which is a thing that has to be
 * corrected in two places forever.
 */
extern kern_return_t mig_cap_provision_task(mach_port_t cap_server,
                                            mach_port_t task_port,
                                            const char *manifest,
                                            mach_msg_type_number_t manifestCnt,
                                            mach_port_t *task_cap_port);

/*
 * #938: cap_server is handed a task's IDENTITY port, never the task port.  It
 * keeps the port for as long as the task's per-task port lives, and needs it
 * only to tell which task a DMA region belongs to; a task port is the task's
 * memory and port rights as well, and cap_server refuses one.  The identity
 * port is made here from the task port the caller holds, and given back once
 * cap_server has its own copy.
 */
static kern_return_t
identity_port(mach_port_t task_port, mach_port_t *out)
{
    *out = MACH_PORT_NULL;
    return urmach_task_rights_port(task_port, URMACH_TASK_RIGHTS_IDENTITY,
                                   out);
}

kern_return_t
cap_provision(mach_port_t provisioner,
              mach_port_t task_port,
              const void *manifest_blob,
              unsigned int manifest_len,
              mach_port_t *out_task_cap_port)
{
    mach_port_t   id;
    kern_return_t kr;

    if (!MACH_PORT_VALID(provisioner)) return CAP_ERR_NOT_PROVISIONER;
    if (!manifest_blob || manifest_len == 0 || !out_task_cap_port)
        return CAP_ERR_INVALID_TOKEN;

    *out_task_cap_port = MACH_PORT_NULL;
    kr = identity_port(task_port, &id);
    if (kr != KERN_SUCCESS)
        return kr;
    kr = mig_cap_provision_task(provisioner, id,
                                (char *)manifest_blob,
                                (mach_msg_type_number_t)manifest_len,
                                out_task_cap_port);
    (void)mach_port_deallocate(mach_task_self(), id);
    return kr;
}

/* #743: the second signature kept by hand, for the reason given above. */
extern kern_return_t mig_cap_derive_task(mach_port_t parent_cap_port,
                                         mach_port_t task_port,
                                         const char *manifest,
                                         mach_msg_type_number_t manifestCnt,
                                         mach_port_t *task_cap_port);

kern_return_t
cap_derive_child(mach_port_t parent_cap_port,
                 mach_port_t task_port,
                 const void *manifest_blob,
                 unsigned int manifest_len,
                 mach_port_t *out_task_cap_port)
{
    mach_port_t   id;
    kern_return_t kr;

    if (!MACH_PORT_VALID(parent_cap_port)) return CAP_ERR_NOT_DELEGABLE;
    if (!manifest_blob || manifest_len == 0 || !out_task_cap_port)
        return CAP_ERR_INVALID_TOKEN;

    *out_task_cap_port = MACH_PORT_NULL;
    kr = identity_port(task_port, &id);		/* #938 */
    if (kr != KERN_SUCCESS)
        return kr;
    kr = mig_cap_derive_task(parent_cap_port, id,
                             (const char *)manifest_blob,
                             (mach_msg_type_number_t)manifest_len,
                             out_task_cap_port);
    (void)mach_port_deallocate(mach_task_self(), id);
    return kr;
}

/* #982: the layout is mkmanifest's (mkmanifest.c, the blob it writes), offset
 * by offset, so that cap_server reads one built here as it reads a file's. */
unsigned int
cap_manifest_build(const char *name,
                   const cap_manifest_entry_t *required,
                   unsigned int n_required,
                   const cap_manifest_entry_t *delegatable,
                   unsigned int n_delegatable,
                   void *buf, unsigned int size)
{
    cap_manifest_header_t h;
    unsigned int name_len, req_bytes, del_bytes, off, total;
    uint8_t *p = (uint8_t *)buf;

    if (name == NULL || buf == NULL ||
        n_required > CAP_MANIFEST_MAX_ENTRIES ||
        n_delegatable > CAP_MANIFEST_MAX_ENTRIES ||
        (n_required > 0 && required == NULL) ||
        (n_delegatable > 0 && delegatable == NULL))
        return 0;
    name_len = (unsigned int)strlen(name) + 1u;
    if (name_len > CAP_MANIFEST_MAX_NAME)
        return 0;
    req_bytes = n_required * (unsigned int)sizeof(cap_manifest_entry_t);
    del_bytes = n_delegatable * (unsigned int)sizeof(cap_manifest_entry_t);

    memset(&h, 0, sizeof h);
    h.magic = CAP_MANIFEST_MAGIC;
    h.version = (uint16_t)CAP_MANIFEST_VERSION;
    h.header_size = (uint16_t)sizeof h;
    off = (unsigned int)sizeof h;
    h.required_offset = off;
    h.required_count = n_required;
    off += req_bytes;
    h.delegatable_offset = off;
    h.delegatable_count = n_delegatable;
    off += del_bytes;
    h.name_offset = off;
    h.name_length = name_len;
    off += name_len;
    total = (off + 3u) & ~3u;
    if (total > size || total > CAP_MANIFEST_MAX_BYTES)
        return 0;
    h.total_size = total;

    memset(p, 0, total);
    memcpy(p, &h, sizeof h);
    if (req_bytes)
        memcpy(p + h.required_offset, required, req_bytes);
    if (del_bytes)
        memcpy(p + h.delegatable_offset, delegatable, del_bytes);
    memcpy(p + h.name_offset, name, name_len);
    return total;
}
