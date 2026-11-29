/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 */

/*
 * cap_manifest_table.h — per-task manifest registry consulted by
 * cap_server's policy layer (#216 v2.1).
 *
 * Each entry maps a per-task cap_port (held receive-side by
 * cap_server, send right handed back to the child task at
 * provisioning) to a validated copy of that task's manifest blob.
 * Identity == port: only the task that holds the send right can
 * make calls arriving on this receive port, so the port name
 * doubles as the principal.
 */

#ifndef _CAP_MANIFEST_TABLE_H_
#define _CAP_MANIFEST_TABLE_H_

#include <mach/cap_manifest.h>
#include <mach/port.h>
#include <mach/kern_return.h>
#include <stdint.h>

/* Initialise the table to empty.  Idempotent. */
void cap_manifest_table_init(void);

/*
 * Validate a freshly-received manifest blob.  Returns CAP_ERR_NONE
 * on success (caller may then call cap_manifest_table_install) or
 * CAP_ERR_MANIFEST_INVALID if any header field, offset, or array
 * size doesn't survive bounds checking against `blob_len`.
 *
 * On success *out_hdr points into `blob` so the caller doesn't have
 * to re-parse.  blob must outlive any subsequent reads via the
 * returned pointer; the table makes its own copy at install time.
 */
int cap_manifest_validate(const void *blob, uint32_t blob_len,
                          const cap_manifest_header_t **out_hdr);

/*
 * Register a manifest under `task_cap_port` (cap_server's receive
 * name).  Copies the blob into table-owned storage so the caller
 * can free its own buffer.  Returns CAP_ERR_NONE,
 * CAP_ERR_NO_MANIFEST_SLOT, or CAP_ERR_NO_MEMORY.
 */
/*
 * ⚠️ `task_port' is remembered, and #216 said it would be: cap_provision_task
 * carries it as "informational for now (audit / future cross-reference)".
 * #432 is that cross-reference -- issuing a capability for a DMA buffer means
 * asking the KERNEL whether the requesting task owns it, and the requester is
 * known here only as a port.  Since #938 it is the task's identity port, and
 * cap_server refuses any other: which task, and nothing of the task.
 *
 * `parent_cap_port' says what the slot is (#937).  MACH_PORT_NULL is a task
 * bootstrap provisions, which starts a family of its own.  A parent's per-task
 * port is a derivation, which joins the parent's family and is bounded twice:
 * the derived slots of the whole table by a quota, so that bootstrap always
 * has the rest for the tasks it starts, and those of one family by a smaller
 * bound, so that one family cannot take the quota from the others.  Past
 * them it answers CAP_ERR_DERIVED_QUOTA or CAP_ERR_LINEAGE_FULL, and a parent
 * that is no slot's port CAP_ERR_NOT_DELEGABLE.
 */
int cap_manifest_table_install(mach_port_t task_cap_port,
                               mach_port_t task_port,
                               mach_port_t parent_cap_port,
                               const void *blob, uint32_t blob_len);

/*
 * Look up the manifest installed for a given per-task cap_port.
 * Returns NULL when the port has no entry (legacy / well-known
 * path) — the caller treats that as "no enforcement, permissive".
 */
const cap_manifest_header_t *
cap_manifest_table_get(mach_port_t task_cap_port);

/* The task behind that cap_port, or MACH_PORT_NULL. */
mach_port_t cap_manifest_table_task(mach_port_t task_cap_port);

/*
 * #1008: the number of the slot whose per-task port `task_cap_port' is, given
 * when the slot was made and never given again, or 0 when the port is no
 * slot's -- the well-known port, the provisioning port, a port given back.  A
 * port's name is not such a number: it goes back to the kernel with the port,
 * and a later slot's port may be given it.
 */
uint64_t cap_manifest_table_slot_id(mach_port_t task_cap_port);

/*
 * #1035: the number of the family the slot of `task_cap_port' is in, given
 * when bootstrap provisioned the family's first task and never given again
 * (#937), or 0 when the port is no slot's.  What cap_server makes for a slot,
 * or for a loan asked on its port, is counted under it.
 */
uint64_t cap_manifest_table_family_of(mach_port_t task_cap_port);

/*
 * #983: the per-task port of a slot made for the task `task' names -- the
 * port cap_manifest_table_task() answers -- or MACH_PORT_NULL when no slot
 * is.  A task may hold more than one: a per-task port cap_derive_task() makes
 * for the task itself is a second slot of the same task.
 */
mach_port_t cap_manifest_table_port_of_task(mach_port_t task);

/*
 * Give back the slot of `task_cap_port' (#743): its manifest is freed and the
 * slot is free for the next task.  Answers the task port the slot held, which
 * is the caller's to release or not -- on an error path of the request that
 * brought it, mach_msg_server() releases it with the request -- or
 * MACH_PORT_NULL when no slot was that port's.
 */
mach_port_t cap_manifest_table_remove(mach_port_t task_cap_port);

/* How many slots hold a per-task port now, and how many there are (#743). */
unsigned cap_manifest_table_in_use(void);
unsigned cap_manifest_table_size(void);

/*
 * The bounds on derived slots (#937): how many hold a derived port now, and
 * the quota; how many of them belong to the family of `task_cap_port' -- 0
 * for a port that is no slot's -- and how many one family may hold.
 */
unsigned cap_manifest_table_derived(void);
unsigned cap_manifest_table_derived_quota(void);
unsigned cap_manifest_table_family(mach_port_t task_cap_port);
unsigned cap_manifest_table_family_max(void);

/*
 * What a child that asks for `asked' may have, from a parent whose manifest
 * is `parent' (#743): each of the child's lists cut to the parent's
 * delegatable[], and the child's name.  Both must be validated, and aligned
 * as a malloc'd blob is.  The new blob is malloc'd and validated, and the
 * caller's to free.  Returns CAP_ERR_NONE, CAP_ERR_MANIFEST_INVALID when a
 * list would grow past CAP_MANIFEST_MAX_ENTRIES, or CAP_ERR_NO_MEMORY.
 */
int cap_manifest_derive(const cap_manifest_header_t *parent,
                        const cap_manifest_header_t *asked,
                        void **out_blob, uint32_t *out_len);

/*
 * Helper: does the given manifest declare `type + resource_id + ops' in its
 * `caps_required' list?  Returns 1 when allowed, 0 when not.  NULL manifest is
 * treated as permissive (returns 1) so callers can pass through the legacy
 * path without special-casing.
 *
 * 🔴 `resource_id' IS THE V2 ADDITION.  A version-1 manifest could say "block
 * devices, with READ" and could not say WHICH -- so a task allowed one was
 * allowed all of them, and the file constrained the kind of authority without
 * constraining its extent.  An entry declaring CAP_MANIFEST_ANY_ID means what
 * every v1 entry meant, and says so.
 */
int cap_manifest_allows(const cap_manifest_header_t *m,
                        uint32_t type, uint64_t resource_id, uint64_t ops);

#endif /* _CAP_MANIFEST_TABLE_H_ */
