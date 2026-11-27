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
 * File:    kern/cap.h
 * Purpose: UrMach capability fast-path trap handlers.  These replace the
 *          RPC-to-cap_server round trip for the hot verify/use paths and
 *          implement the kernel side of the Uros capability system.
 *
 *          The kernel holds a single HMAC-SHA256 key, installed at boot
 *          by cap_server through a setup token (cap_id == 0).  The first
 *          task that registers a key becomes the trusted cap_server
 *          identity — all later register calls from other tasks are
 *          rejected.  The kernel also keeps a small revocation/consumed
 *          set keyed by cap_id so that revoke and use-once semantics
 *          survive the self-verifying token format.
 *
 * Trap slot numbers: 37, 38, 39, 40 in mach_trap_table.
 *
 * Design: /home/slex/Documenti/uros_docs/Uros_tecnico_v6.pdf §4, §7.
 */

#ifndef _KERN_CAP_H_
#define _KERN_CAP_H_

#include <mach/boolean.h>
#include <mach/kern_return.h>
#include <mach/cap_types.h>
#include <kern/kern_types.h>	/* #1007: task_t */

/*
 * One-time subsystem init — called from startup.c after the basic
 * task / thread / IPC plumbing is up.  Initializes locks and zeroes the
 * HMAC key and revocation table; does NOT install a key (cap_server
 * does that once it launches).
 */
extern void cap_init(void);

/*
 * Fast-path: validate `user_token` against the cap_hmac_key, ensure it
 * authorizes `op` on `resource_id`, and that it has not been revoked or
 * expired.  Pure check — no side effects on the token or on kernel state.
 */
/*
 * Verify a token that is already in kernel memory.
 *
 * ⚠️ Not urmach_cap_verify: that is a TRAP and copies its argument in from
 * user space.  A kernel caller has nothing to copy, and handing a kernel
 * pointer to a copyin is a fault waiting for the machine that checks.
 */
extern kern_return_t cap_check_in_kernel(const struct uros_cap *token,
                                         uint32_t resource_type,
                                         uint32_t op,
                                         uint64_t resource_id);

/*
 * #599: has this capability been revoked?  Takes cap_lock, a leaf, so it
 * may be called with device_table_lock held.
 */
extern boolean_t cap_id_revoked(uint64_t cap_id);

extern kern_return_t urmach_cap_verify(const struct uros_cap *user_token,
                                       uint64_t presenter,	/* #747 */
                                       uint32_t resource_type,
                                       uint32_t op,
                                       uint64_t resource_id);

/*
 * Add the id of `user_token' to the revocation set.  Only the cap_server task
 * (the one bootstrap named, urmach_cap_server_set()) may call this; others get
 * CAP_ERR_UNAUTHORIZED.  #974: the token itself, cap_server's own copy, whose
 * MAC is checked -- CAP_ERR_INVALID_TOKEN if it does not verify -- so that what
 * the kernel reads of it, its id and its deadline, is the issuer's.
 */
extern kern_return_t urmach_cap_revoke(const struct uros_cap *user_token);

/*
 * #974: how many revocations the kernel holds, and how many of those carry a
 * deadline after which it forgets them (trap 47).  Answered to any task.
 */
extern kern_return_t urmach_cap_census(natural_t *user_entries,
                                       natural_t *user_dated);

/*
 * #1007: `task' is dying, its threads gone and its ports not yet: the kernel
 * forgets the revocations of the tokens it owned, which nobody can present
 * again.  Called by task_terminate() beside device_master_task_terminating().
 */
extern void cap_task_terminating(task_t task);

/*
 * Setup / bookkeeping entry point:
 *   - If cap_id == 0 the token is a "setup token": the first 32 bytes
 *     of its hmac[] field are installed as the HMAC key, if the caller is
 *     the task urmach_cap_server_set() named; later setup tokens from it
 *     refresh the key, and from any other task, or before a task is named,
 *     return CAP_ERR_UNAUTHORIZED (#744 -- it was trust-on-first-use).
 *   - If cap_id != 0 the call is reserved for future cap bookkeeping
 *     (e.g. populating kernel-side metadata); v1 accepts and ignores it.
 */
extern kern_return_t urmach_cap_register(const struct uros_cap *user_token);

/*
 * Which task may install the key: the one bootstrap started as cap_server,
 * by the privileged host port (mach_host.defs, #744).  The kernel keeps a
 * reference to it; naming another forgets the key.
 */
struct host;
struct task;
extern kern_return_t urmach_cap_server_set(struct host *host_priv,
                                           struct task *task);
/* #537: the revocation epoch, for a server that keeps translations (trap 45) */
extern kern_return_t urmach_cap_epoch(void);

#endif /* _KERN_CAP_H_ */
