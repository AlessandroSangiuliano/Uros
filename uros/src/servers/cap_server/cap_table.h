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
 * cap_table.h — cap_server internal storage for issued capabilities.
 *
 * One hash index, by id, used by the receive loop alone: no lock.
 *
 * #974: there were three, by id, by sender and by parent, and the two others
 * were written on every insertion and read by nothing.  The delegation tree is
 * walked by the links in the token itself (first_child_cap_id,
 * next_sibling_cap_id, parent_cap_id) since #745, and nothing looks an entry
 * up by the port it was asked on.  An entry that leaves the table now leaves
 * one chain.
 */

#ifndef _CAP_SERVER_CAP_TABLE_H_
#define _CAP_SERVER_CAP_TABLE_H_

#include <stdint.h>
#include <stddef.h>
#include <mach.h>
#include <mach/cap_types.h>

struct cap_entry {
    struct uros_cap  token;           /* signed + wire-format */
    /*
     * #1008: the slot it was asked for on, by its number
     * (cap_manifest_table_slot_id()), 0 for a port that is no slot's: who may
     * revoke it (cap_revoke_authorised()).  It was the port's name, which the
     * kernel gives another port once this one is gone, and a later slot given
     * that name could revoke what was asked for here.
     */
    uint64_t         slot;
    /*
     * #983: the deaths that end it, as the ids of cap_server's watches
     * ("A capability ends with its lender", cap_server.c): `lender' watches
     * the task whose per-task port it was asked on, `owner' the task it was
     * issued to -- its slot's watch, or for a borrower with no slot the port
     * cap_derive_for() named it by.  0: none.
     */
    uint64_t         lender;
    uint64_t         owner;
    struct cap_entry *next_by_id;
};

void cap_table_init(void);

/*
 * Ownership: the table takes ownership of `e` on success and returns 0.
 * The caller allocates the entry; on error it remains owned by the caller.
 */
int  cap_table_insert(struct cap_entry *e);

struct cap_entry *cap_table_find_by_id(uint64_t cap_id);

/*
 * #974: take `e' out of the table; the caller frees it.  Its place in the
 * delegation tree -- the links other tokens hold to it -- is the caller's to
 * mend: the table knows only its bucket's chain.
 */
void cap_table_remove(struct cap_entry *e);

/* #974: how many entries the table holds now. */
size_t cap_table_count(void);

/*
 * #974: how many ids have been handed out, and was `cap_id' one of them?  Ids
 * come from cap_table_alloc_id(), counting up from 1 and never reused, so an
 * id below the next one was.
 */
uint64_t cap_table_issued_count(void);
int      cap_table_issued(uint64_t cap_id);

/*
 * Every entry, in no order (#747): the first for NULL, the one after `e'
 * otherwise, and NULL after the last.  Marking an entry revoked moves none, so
 * a walk may revoke as it goes; inserting one while walking may or may not be
 * seen.
 */
struct cap_entry *cap_table_next(struct cap_entry *e);

/*
 * Mark a single entry revoked (token.revoked = 1).  Callers walk the
 * delegation tree themselves, by the links in the token, to implement
 * cascade revocation (cap_subtree_next() in cap_server.c).
 */
void cap_table_mark_revoked(struct cap_entry *e);

/*
 * Monotonic id generator used by cap_table_insert callers before they
 * sign the token.  Thread-safe (atomic fetch-add).
 */
uint64_t cap_table_alloc_id(void);

/*
 * HMAC helpers — sign or verify a token against the cap_server key.
 * sign: recomputes and writes token->hmac in place.
 * verify: returns 1 if HMAC matches, 0 otherwise.
 */
void cap_sign(struct uros_cap *token);
int  cap_verify_hmac(const struct uros_cap *token);

/*
 * Key setup.  Called once at cap_server startup; generates the HMAC
 * key from a mix of available entropy sources.  In Issue B the kernel
 * takes over key management via urmach_cap_register.
 */
const char *cap_key_init(void);	/* the key's random source, or NULL (#744) */

/*
 * Push the HMAC key to the UrMach kernel via urmach_cap_register with a
 * setup token (cap_id == 0).  This establishes cap_server as the
 * trusted capability-issuing task (TOFU) and enables the kernel-side
 * verify/use/revoke fast paths.  Returns 0 on success or a kern_return_t
 * error code.
 */
int cap_key_export_to_kernel(void);

#endif /* _CAP_SERVER_CAP_TABLE_H_ */
