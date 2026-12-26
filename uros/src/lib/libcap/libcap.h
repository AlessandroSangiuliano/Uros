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
 * File:    libcap.h
 * Purpose: Client API for the Uros capability system.  Wraps the MIG
 *          RPC interface (cap_server.defs) in a small, stable surface
 *          that hides token serialization and port lookup from clients.
 *
 * Migration plan:
 *   Issue A — all calls are RPC to cap_server.
 *   Issue B — cap_verify() switches to the UrMach fast-path trap
 *             (urmach_cap_verify); cap_request/derive/revoke stay RPC.
 */

#ifndef _LIBCAP_LIBCAP_H_
#define _LIBCAP_LIBCAP_H_

#include <mach.h>
#include <mach/cap_types.h>
#include <mach/cap_manifest.h>	/* cap_manifest_build() (#982) */

#ifdef __cplusplus
extern "C" {
#endif

/*
 * CAP_TOKEN_MAX — on-wire upper bound for the opaque token blob.  Must
 * match cap_server.defs (cap_token_t = array[*:256]).  sizeof(struct
 * uros_cap) must stay below this number.
 */
#define CAP_TOKEN_MAX    256

/*
 * cap_server_port() — look up the cap_server via netname.  Cached
 * after first call.  Returns MACH_PORT_NULL on failure.
 */
mach_port_t cap_server_port(void);

/*
 * cap_request() — ask cap_server to issue a fresh capability for a
 * resource.  On success, *out is filled with a signed token.
 *
 * lifetime_ms: 0 = never expires.
 */
kern_return_t cap_request(uint32_t resource_type,
                          uint64_t resource_id,
                          uint64_t ops,
                          uint32_t lifetime_ms,
                          struct uros_cap *out);

/*
 * cap_request_to_drive() — a capability to claim a device with, for a driver of
 * the system's own: `ops' and, where this task's manifest gives them, leave to
 * hold the device beside another task's that nothing keeps apart from it
 * (CAP_OP_PCI_BESIDE, #1181) and to have it where nothing confines it
 * (CAP_OP_PCI_UNCONFINED, #619).  Where the manifest gives neither, `ops'
 * alone, and the kernel refuses the claim while such a device is another
 * task's, and on a machine without an IOMMU always.
 */
kern_return_t cap_request_to_drive(uint32_t resource_type,
                                   uint64_t resource_id,
                                   uint64_t ops,
                                   struct uros_cap *out);

/*
 * cap_derive() — delegate a reduced-ops child token from parent.
 * reduced_ops must be a subset of parent->allowed_ops.
 */
kern_return_t cap_derive(const struct uros_cap *parent,
                         uint64_t reduced_ops,
                         uint32_t lifetime_ms,
                         struct uros_cap *out);

/*
 * cap_derive_for() — a child for another task, named by a port that task
 * receives on (#747): the child's owner is that task, so only it can present
 * the child.  CAP_ERR_NO_DELEGATE for a port no task receives on.  Only the
 * parent's owner derives.
 */
kern_return_t cap_derive_for(const struct uros_cap *parent,
                             uint64_t reduced_ops,
                             uint32_t lifetime_ms,
                             mach_port_t delegate,
                             struct uros_cap *out);

/*
 * cap_revoke() — revoke a capability and its whole subtree.
 */
kern_return_t cap_revoke(uint64_t cap_id);

/*
 * cap_verify() — check that the caller is allowed to perform `op`
 * on the resource of kind `resource_type` named `resource_id` using
 * `token`.  In Issue A this is an RPC; once Issue B lands it routes to
 * the UrMach fast-path trap.  The kind is asked as the trap asks it
 * (#599, #745), and so is who presents it (#747): the identity of the task
 * presenting the token, which a server reads from the request's trailer
 * with urmach_msg_sender(), and a task asking of its own token reads with
 * cap_self().
 */
kern_return_t cap_verify(const struct uros_cap *token,
                         uint64_t presenter,	/* #747: who presents it */
                         uint32_t resource_type,
                         uint64_t op,
                         uint64_t resource_id);

/*
 * cap_subscribe_revoke() — register a notify port to receive
 * cap_revoke_notify(cap_id) messages from cap_server (Issue #183).
 * The port must already be wired into the caller's message dispatch
 * loop; cap_server fires cap_revoke_notify on every successful
 * cap_revoke.  Used by resource servers (e.g. block_device_server)
 * to drop cap-gated state synchronously when a token is revoked.
 */
kern_return_t cap_subscribe_revoke(mach_port_t notify_port);

/*
 * cap_verify_local() — Issue B fast path: go straight to the UrMach
 * urmach_cap_verify trap (slot 37) without an RPC to cap_server.  Use
 * this in hot paths where the caller already holds a token; use
 * cap_verify() when cap_server-specific policy is needed.
 */
kern_return_t cap_verify_local(const struct uros_cap *token,
                              uint64_t presenter,     /* #747 */
                              uint32_t resource_type, /* #599 */
                              uint32_t op,
                              uint64_t resource_id);

/*
 * cap_self() — this task's identity (#747), the presenter of a token it asks
 * about itself: read once with task_info(TASK_SECURITY_TOKEN) and kept, since
 * nothing changes it.  0 if it cannot be read, which no token is issued to.
 */
uint64_t cap_self(void);

/*
 * cap_provision() — bootstrap-side wrapper around the
 * cap_provision_task RPC (#216 v2.1).  Hands cap_server a manifest
 * blob and the receive of a per-task cap_port the child task will
 * use for every future cap_request.  Bootstrap typically stamps the
 * returned port into the child via task_set_special_port(TASK_CAP_PORT).
 *
 * Named differently from the server-side MIG handler
 * (cap_provision_task) so libcap.a can be safely linked into the
 * cap_server binary without symbol collision — same pattern as
 * cap_request / cap_acquire.
 *
 * Returns KERN_SUCCESS on a successful install; otherwise one of
 * CAP_ERR_* (manifest invalid / no slot / no memory) or the
 * underlying mach_msg failure.
 *
 * `provisioner' is cap_server's provisioning port (#743), the only port
 * cap_provision_task answers on; bootstrap holds its one send right.  It
 * is an argument and not looked up, because no lookup can find it: on
 * the port every task inherits, or on a per-task port, the answer is
 * CAP_ERR_NOT_PROVISIONER.  The returned port is the caller's to give
 * back once the task holds it.
 *
 * `task_port' is the task's full port, which the caller keeps: cap_server
 * is handed the task's identity port, made from it here, and refuses a
 * port that carries more (#938).
 */
kern_return_t cap_provision(mach_port_t provisioner,
                            mach_port_t task_port,
                            const void *manifest_blob,
                            unsigned int manifest_len,
                            mach_port_t *out_task_cap_port);

/*
 * cap_derive_child() — the cap_derive_task RPC (#743).  A per-task port for the
 * child `task_port', asked on its parent's per-task port `parent_cap_port':
 * the child gets what `manifest_blob' asks for, cut to what the parent's
 * manifest may hand on.  exec_server asks it with the port its caller passed
 * to exec_load.  The returned port is the caller's to give back once the
 * child holds it.  CAP_ERR_NOT_DELEGABLE when `parent_cap_port' is no task's
 * per-task port.  As with cap_provision(), cap_server is handed the child's
 * identity port, never `task_port' itself (#938).
 */
kern_return_t cap_derive_child(mach_port_t parent_cap_port,
                               mach_port_t task_port,
                               const void *manifest_blob,
                               unsigned int manifest_len,
                               mach_port_t *out_task_cap_port);

/*
 * cap_manifest_build() — a manifest blob composed at run time, laid out as
 * mkmanifest writes one (#982): the header, the required entries, the
 * delegatable ones, the name with its NUL, zeros up to a multiple of four.
 * For a task that starts another and writes into the child's manifest what only
 * it knows -- the HAL, the address of the device a driver is started for.  The
 * blob goes to cap_derive_child(), which cuts it to what the caller's own
 * manifest may hand on, so this grants nothing by itself.  Answers the blob's
 * length, or 0 when it does not fit in `size', or a list or the name is longer
 * than a manifest may have.
 */
unsigned int cap_manifest_build(const char *name,
                                const cap_manifest_entry_t *required,
                                unsigned int n_required,
                                const cap_manifest_entry_t *delegatable,
                                unsigned int n_delegatable,
                                void *buf, unsigned int size);

#ifdef __cplusplus
}
#endif

#endif /* _LIBCAP_LIBCAP_H_ */
