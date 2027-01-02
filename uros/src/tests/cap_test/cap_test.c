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
 * cap_test — negative tests for the UrMach capability fast path.
 *
 * The kernel takes its HMAC key from one task: the one bootstrap started as
 * cap_server, named to it before that task ran (urmach_cap_server_set(),
 * #744).  Every setup token from another task must fail with
 * CAP_ERR_UNAUTHORIZED -- arm [1] -- and it does whenever this test asks.
 *
 * ⚠️ IT USED TO DEPEND ON WHEN.  Issue B installed a trust-on-first-use
 * identity: the first task to send a setup token became the trusted
 * cap_server, so this test waited for cap_server's name, which cap_server
 * checked in after its own registration, lest it win the race and brick the
 * subsystem for the boot.  What it waits for now is cap_server serving
 * (wait_for_cap_server()), which the other arms need: a key installed and
 * the table up.
 */

#include <stdio.h>
#include <stdarg.h>		/* #974: ct_line() */
#include <string.h>
#include <mach.h>
#include <mach/mig_errors.h>	/* #443: MIG_BAD_ARGUMENTS, mig_reply_error_t */
#include <mach/mach_syscalls.h>	/* #472: trap 100, called directly */
#include <mach/rpc.h>		/* #478: struct rpc_subsystem */
#include <mach/bootstrap.h>
#include <mach/mach_host.h>	/* #546: vm_wire, vm_remap */
#include <mach/sync.h>		/* #552: semaphore_create/signal/wait */
#include <mach/sync_policy.h>	/* #552: SYNC_POLICY_FIFO */
#include <mach/clock.h>		/* #708: host_get_clock_service, clock_get_time */
#include <mach/clock_types.h>	/* #747: URMACH_CAP_CLOCK, NSEC_PER_SEC */
#include <mach/urmach_identity.h>	/* #747: urmach_identity_of */
#include <mach/urmach_futex.h>	/* #708: the futex's three timed waits */
#include <pthread.h>		/* #708: [31]'s sender */
#include <mach/mach_traps.h>
#include <mach/thread_switch.h>
#include <mach/cap_types.h>
#include <device/device.h>
#include <device/device_types.h>
#include "device_master.h"	/* #432: a device has one driver */
#include "ahci_batch.h"	/* #432: a disk reading into a page it does not own */
#include <libcap.h>
#include <mach/cap_manifest.h>	/* #743: the manifests [38]-[40] send */
#include <mach/notify.h>	/* #743: [43]'s forged no-senders */
#include <mach/ndr.h>		/* #743: NDR_record, for the same */
#include "cap_server.h"		/* #743: the stubs, asked on ports of the arms' choosing */
#include "exec.h"		/* #743: [42]'s exec_load */
#include "exec_types.h"		/* #743: EXEC_OK */
#include "proc.h"		/* #927: [45]'s proc_register */
#include "proc_types.h"		/* #927: PROC_OK, PROC_ERR_FULL_TASK */
#include <mach/task_rights.h>	/* #927 */
#include <servers/netname_defs.h>	/* #744: [33]'s refusals */
#include <servers/netname_wait.h>	/* #1153: [42]'s and [44]'s waits */
#include "service.h"			/* #744: [34]'s service_checkin */
#include "sha256.h"     /* Issue #180: SHA-NI dispatch query + KAT */

/*
 * The cap traps come from <mach/mach_traps.h>, included above (#426).
 *
 * ⚠️ This file used to declare two of them here as well -- with the header
 * already on the include list, four lines above -- and one of the two was
 * WRONG: `struct uros_cap *' where the kernel takes a const pointer.  A local
 * extern does not merely duplicate a header, it OVERRIDES the question: the
 * other half of a trap is an assembly stub, which carries no types, so nothing
 * compared either declaration with the kernel.  One of twenty such private
 * declarations in the tree.
 */

/*
 * #395 probe — XMM survival across the kernel cap-verify path.
 *
 * The kernel computes the capability HMAC with SHA-NI, which executes XMM
 * instructions, in a kernel built -mno-sse under a lazy-FPU (CR0.TS)
 * discipline with no save/restore around that use.  Suspicion: a cap-verify
 * syscall silently clobbers the calling thread's XMM registers.
 *
 * These helpers move a 128-byte pattern into/out of xmm0..xmm7 around a
 * single trap.  They are the only userland XMM between fill and read: the
 * trap stubs are libmach assembly (no compiler codegen), so any change to
 * the registers across the call happened in the kernel.  noinline keeps the
 * compiler from scheduling its own code inside the window.
 */
static void __attribute__((noinline))
xmm_fill(const uint8_t p[128])
{
    __asm__ volatile(
        "movdqu   0(%0), %%xmm0\n\t"
        "movdqu  16(%0), %%xmm1\n\t"
        "movdqu  32(%0), %%xmm2\n\t"
        "movdqu  48(%0), %%xmm3\n\t"
        "movdqu  64(%0), %%xmm4\n\t"
        "movdqu  80(%0), %%xmm5\n\t"
        "movdqu  96(%0), %%xmm6\n\t"
        "movdqu 112(%0), %%xmm7\n\t"
        : : "r"(p)
        : "xmm0", "xmm1", "xmm2", "xmm3",
          "xmm4", "xmm5", "xmm6", "xmm7");
}

static void __attribute__((noinline))
xmm_read(uint8_t p[128])
{
    __asm__ volatile(
        "movdqu %%xmm0,   0(%0)\n\t"
        "movdqu %%xmm1,  16(%0)\n\t"
        "movdqu %%xmm2,  32(%0)\n\t"
        "movdqu %%xmm3,  48(%0)\n\t"
        "movdqu %%xmm4,  64(%0)\n\t"
        "movdqu %%xmm5,  80(%0)\n\t"
        "movdqu %%xmm6,  96(%0)\n\t"
        "movdqu %%xmm7, 112(%0)\n\t"
        : : "r"(p) : "memory");
}

extern kern_return_t bootstrap_ports(mach_port_t bootstrap,
                                     mach_port_t *host_port,
                                     mach_port_t *device_port,
                                     mach_port_t *root_ledger_wired,
                                     mach_port_t *root_ledger_paged,
                                     mach_port_t *security_port);

extern kern_return_t netname_look_up(mach_port_t server_port,
                                     char *host_name,
                                     char *service_name,
                                     mach_port_t *service_port);
/* #744: [33] tries to take "cap_server" over, and puts it back if it can. */
extern kern_return_t netname_check_in(mach_port_t server_port,
                                      char *service_name,
                                      mach_port_t signature,
                                      mach_port_t port);
extern kern_return_t netname_register_send_right(mach_port_t server_port,
                                                 char *service_name,
                                                 mach_port_t signature,
                                                 mach_port_t port);
/* #744: [35] asks the well-known port itself, which libcap no longer does. */
extern kern_return_t mig_cap_subscribe_revoke(mach_port_t cap_server,
                                              mach_port_t notify_port,
                                              mach_msg_type_name_t notify_portPoly);

extern void printf_init(mach_port_t device_server_port);

/*
 * #1009: a window is a time, read on the realtime clock.  Its waits were
 * counted -- "after 200 wait(s) of 10 ms" -- and since 963ca2cc a timed wait
 * lasts a tick more, so that it never ends early: a wait of 10 ms in a loop
 * lasts 20, and every window counted in them doubled, the printed time with
 * it.  Now the waits only pace the reading.  A window whose start the clock
 * cannot give counts its waits, as before, and the run says once that it did.
 */
struct ct_window {
    tvalspec_t t0;
    int        clocked;
    unsigned   waits;
    unsigned   step_ms;
};

static mach_port_t ct_window_clock = MACH_PORT_NULL;
static int         ct_window_refused;

static int
ct_window_now(tvalspec_t *t)
{
    if (ct_window_clock == MACH_PORT_NULL &&
        host_get_clock_service(mach_host_self(), REALTIME_CLOCK,
                               &ct_window_clock) != KERN_SUCCESS) {
        ct_window_clock = MACH_PORT_NULL;
        return 0;
    }
    return clock_get_time(ct_window_clock, t) == KERN_SUCCESS;
}

static void
ct_window_start(struct ct_window *w, unsigned step_ms)
{
    w->clocked = ct_window_now(&w->t0);
    if (!w->clocked)
        ct_window_refused = 1;
    w->waits = 0;
    w->step_ms = step_ms;
}

/* The window's milliseconds so far: by the clock, or its waits' if refused. */
static long
ct_window_ms(struct ct_window *w)
{
    tvalspec_t t;

    if (w->clocked && ct_window_now(&t))
        return (long)(t.tv_sec - w->t0.tv_sec) * 1000 +
               ((long)t.tv_nsec - (long)w->t0.tv_nsec) / 1000000;
    if (w->clocked) {
        w->clocked = 0;
        ct_window_refused = 1;
    }
    return (long)w->waits * w->step_ms;
}

static int
ct_window_over(struct ct_window *w, unsigned limit_ms)
{
    return ct_window_ms(w) >= (long)limit_ms;
}

/*
 * #1009: a patience, which a window is not: a wait for another task to do
 * something -- cap_server to give a slot back, a family to drain, a claim
 * slot to come free -- is a number of chances given it, not a time.  A wait
 * ends at a tick, and the waiter looks again only when the processor comes
 * back to it.  So a patience gives up after its waits, limit_ms / step of
 * them, as the test counted them before; the clock only says, in the line,
 * how long they took.  Bounded by a second of the clock, act_test's
 * rpc_pair_start() lost its thread at one processor under TCG (27/11).
 */
static int
ct_window_spent(struct ct_window *w, unsigned limit_ms)
{
    return w->waits >= limit_ms / (w->step_ms ? w->step_ms : 1);
}

static void
ct_window_wait(struct ct_window *w)
{
    (void)thread_switch(MACH_PORT_NULL, SWITCH_OPTION_WAIT, w->step_ms);
    w->waits++;
}

/*
 * The port "cap_server" names, once cap_server serves it (#744).
 *
 * 🔴 THE NAME USED TO BE THE BARRIER, AND IT SAYS NOTHING NOW.  cap_server
 * checked "cap_server" in after installing its key, so the name appearing
 * meant the key was in, and this spun on the look-up until it did.  The name
 * server now publishes the name before any task can ask, for the port
 * bootstrap made in CAP_SERVER_SLOT, so it is there before cap_server has
 * even started -- and its absence is a WRONG, the name server's half of
 * #744 missing.
 *
 * 🔑 So the barrier is an RPC.  It waits in the port's queue until cap_server
 * takes the receive right, and cap_server installs its key before its first
 * receive, so an answer -- any answer, to a token that is garbage on purpose
 * -- is the fact the arms below need.  No bound: a missing cap_server is a
 * broken boot, and the harness's timeout says so.
 */
static mach_port_t
wait_for_cap_server(void)
{
    mach_port_t     port = MACH_PORT_NULL;
    struct uros_cap bogus;
    kern_return_t   kr;

    kr = netname_look_up(name_server_port, "", (char *)"cap_server", &port);
    if (kr != KERN_SUCCESS) {
        printf("cap_test: WRONG — \"cap_server\" is not published (%d): "
               "the name server publishes it before anyone can ask (#744)\n",
               (int)kr);
        return MACH_PORT_NULL;
    }
    memset(&bogus, 0x5A, sizeof(bogus));
    kr = cap_verify(&bogus, cap_self(), RESOURCE_BLK_DEVICE, 1, 0);
    /*
     * ⚠️ An answer FROM cap_server, which is one of its own codes.  A request
     * destroyed unanswered comes back MIG_SERVER_DIED, and a send that could
     * not be made a MACH_SEND_* code: neither is cap_server serving.
     */
    if (kr < CAP_ERR_UNAUTHORIZED || kr > CAP_ERR_NO_MANIFEST_SLOT) {
        printf("cap_test: WRONG — a garbage token sent to \"cap_server\" "
               "(0x%x) came back %d, which is not cap_server answering "
               "(#744)\n", (unsigned)port, (int)kr);
        return port;
    }
    printf("cap_test: \"cap_server\" is 0x%x, and a garbage token sent "
           "there came back %d — cap_server is serving (#744)\n",
           (unsigned)port, (int)kr);
    return port;
}

/*
 * Test [33]: "cap_server" is cap_server's (#744).
 *
 * cap_server checked its name in with MACH_PORT_NULL, and the name server lets
 * whoever presents a name's signature check it in again, so any task could put
 * its own port under "cap_server".  Bootstrap sends every child it provisions
 * to whoever holds that name -- the child's task port is cap_provision_task's
 * first argument -- and every task that had not looked cap_server up yet would
 * ask the new holder.
 *
 * This task tries both ways in, with no signature and with a signature of its
 * own, and the name must answer afterwards with the port it answered with
 * before.  The two refusals are two halves, and each is asserted by its whole
 * value: the name server refusing a signature nobody holds alone
 * (NETNAME_INVALID_PORT), and the name's own signature refusing this task's
 * (NETNAME_NOT_YOURS) -- the name server's, which publishes "cap_server" for
 * CAP_SERVER_SLOT's port before anyone can ask, and was cap_server's own
 * until then.
 *
 * ⚠️ A name that did change hands is put back before the arm says WRONG, under
 * whichever signature took it and as a copied send right, since this task has
 * no receive right for cap_server's port to make one from.  A boot that went on
 * with this task holding "cap_server" would fail everywhere else, for this
 * arm's reason and under other arms' names.
 */
static int
cap_servers_name_is_its_own(mach_port_t cap)
{
    mach_port_t   mine = MACH_PORT_NULL, sig = MACH_PORT_NULL;
    mach_port_t   now = MACH_PORT_NULL;
    kern_return_t kr_null, kr_signed, kr;
    int           ok;

    if (mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &mine)
            != KERN_SUCCESS
        || urmach_netname_signature(&sig) != KERN_SUCCESS) {
        printf("cap_test: [33] WRONG — no port or no signature to try "
               "with\n");
        return 0;
    }

    kr_null   = netname_check_in(name_server_port, (char *)"cap_server",
                                 MACH_PORT_NULL, mine);
    kr_signed = netname_check_in(name_server_port, (char *)"cap_server",
                                 sig, mine);
    kr = netname_look_up(name_server_port, "", (char *)"cap_server", &now);

    ok = kr_null == NETNAME_INVALID_PORT && kr_signed == NETNAME_NOT_YOURS
         && kr == KERN_SUCCESS && now == cap;
    if (ok) {
        printf("cap_test: [33] \"cap_server\" checked in again with no "
               "signature: refused with NETNAME_INVALID_PORT; under this "
               "task's: refused with NETNAME_NOT_YOURS; and it still answers "
               "with 0x%x (#744)\n", (unsigned)now);
    } else {
        printf("cap_test: [33] WRONG — \"cap_server\" checked in again with "
               "no signature: %d, not NETNAME_INVALID_PORT(%d); under this "
               "task's: %d, not NETNAME_NOT_YOURS(%d); look-up %d, port 0x%x "
               "where it was 0x%x and this task's is 0x%x (#744)\n",
               (int)kr_null, NETNAME_INVALID_PORT, (int)kr_signed,
               NETNAME_NOT_YOURS, (int)kr, (unsigned)now, (unsigned)cap,
               (unsigned)mine);
        if (now == mine) {
            kr = netname_register_send_right(name_server_port,
                         (char *)"cap_server",
                         kr_signed == NETNAME_SUCCESS ? sig : MACH_PORT_NULL,
                         cap);
            printf("cap_test: [33] \"cap_server\" put back to 0x%x: %d\n",
                   (unsigned)cap, (int)kr);
        }
    }

    (void)mach_port_destroy(mach_task_self(), mine);
    return ok;
}

/*
 * Test [34]: a registered port's receive right is not this task's to take
 * (#744).
 *
 * Bootstrap makes a port for every registered slot, every task inherits them,
 * and a server takes its slot's receive right with service_checkin().  That
 * used to be given to whoever asked first, on the service port every task
 * inherits, so bootstrap could not tell who asked: any task could have taken
 * the name server's slot before the name server, or after it died and the
 * port came back -- and the environment slot, which no server takes, is
 * anyone's in every boot.  It is the slot this arm asks for, for that reason:
 * the one a refusal can only come from the rule and not from its being taken.
 *
 * Asked both ways: on this task's own bootstrap port, which names it to
 * bootstrap (#620), and on the shared service port, which names nobody.  Each
 * must be refused with KERN_NO_ACCESS.  A receive right that came anyway is
 * destroyed, which hands it back to bootstrap by its port-destroyed
 * notification.
 */
static int
a_slot_is_not_this_tasks(void)
{
    mach_port_t   got = MACH_PORT_NULL;
    kern_return_t on_own, on_shared;
    int           ok;

    on_own = service_checkin(bootstrap_port, environment_port, &got);
    if (on_own == KERN_SUCCESS)
        (void)mach_port_destroy(mach_task_self(), got);
    got = MACH_PORT_NULL;
    on_shared = service_checkin(service_port, environment_port, &got);
    if (on_shared == KERN_SUCCESS)
        (void)mach_port_destroy(mach_task_self(), got);

    ok = on_own == KERN_NO_ACCESS && on_shared == KERN_NO_ACCESS;
    if (ok)
        printf("cap_test: [34] the environment slot's receive right, asked "
               "for on this task's bootstrap port and on the service port: "
               "refused both times with KERN_NO_ACCESS (#744)\n");
    else
        printf("cap_test: [34] WRONG — the environment slot's receive right, "
               "asked for on this task's bootstrap port: %d, on the service "
               "port: %d, not KERN_NO_ACCESS(%d) (#744)\n", (int)on_own,
               (int)on_shared, KERN_NO_ACCESS);
    return ok;
}

/*
 * Test [35]: revocation notices are a permission (#744).
 *
 * cap_subscribe_revoke() took anyone, into one of eight slots, and a resource
 * server that found them taken heard of no revocation -- the block server's
 * handles are revoked by the notice and by nothing else, which [5] reads
 * through.  It takes a task whose manifest grants RESOURCE_REVOKE_NOTICES now,
 * asking on its per-task port.  This task's manifest does not, so both ways in
 * must be refused with CAP_ERR_NOT_IN_MANIFEST: this task's own port, and the
 * well-known port, which grants nothing to anyone.
 *
 * 🔑 [5] is the other half, and the reason this one can be believed: the
 * block server, whose manifest does grant it, must still hear of a revocation
 * -- a cap_server refusing every subscriber would pass this arm and fail that.
 */
static int
revocation_notices_are_a_permission(void)
{
    mach_port_t   p = MACH_PORT_NULL;
    kern_return_t own, well_known;
    int           ok;

    if (mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &p)
            != KERN_SUCCESS
        || mach_port_insert_right(mach_task_self(), p, p,
                                  MACH_MSG_TYPE_MAKE_SEND) != KERN_SUCCESS) {
        printf("cap_test: [35] WRONG — no port to subscribe with\n");
        return 0;
    }
    own = cap_subscribe_revoke(p);
    well_known = mig_cap_subscribe_revoke(urmach_cap_server_port, p,
                                          MACH_MSG_TYPE_COPY_SEND);
    ok = own == CAP_ERR_NOT_IN_MANIFEST && well_known == CAP_ERR_NOT_IN_MANIFEST;
    if (ok)
        printf("cap_test: [35] subscribing to revocation notices, on this "
               "task's port and on the well-known one: refused both times "
               "with CAP_ERR_NOT_IN_MANIFEST (#744)\n");
    else
        printf("cap_test: [35] WRONG — subscribing to revocation notices, on "
               "this task's port: %d, on the well-known one: %d, not "
               "CAP_ERR_NOT_IN_MANIFEST(%d) (#744)\n", (int)own,
               (int)well_known, CAP_ERR_NOT_IN_MANIFEST);
    (void)mach_port_destroy(mach_task_self(), p);
    return ok;
}

/*
 * ── #743: who provisions, what a child gets, and slots given back ──────────
 *
 * A manifest blob for the arms below: `name', then `nr' required entries and
 * `nd' delegatable ones, laid out as mkmanifest lays them.  Answers its
 * length, or 0 when `cap' bytes are too few.
 */
static uint32_t
manifest_make(void *buf, uint32_t cap, const char *name,
              const cap_manifest_entry_t *req, uint32_t nr,
              const cap_manifest_entry_t *del, uint32_t nd)
{
    cap_manifest_header_t *h = buf;
    uint32_t name_len = (uint32_t)strlen(name) + 1;
    uint32_t name_off = (uint32_t)(sizeof(*h) +
                                   (nr + nd) * sizeof(cap_manifest_entry_t));
    uint32_t total = name_off + ((name_len + 3u) & ~3u);

    if (total > cap)
        return 0;
    memset(buf, 0, total);
    h->magic              = CAP_MANIFEST_MAGIC;
    h->version            = CAP_MANIFEST_VERSION;
    h->header_size        = (uint16_t)sizeof(*h);
    h->total_size         = total;
    h->required_offset    = (uint32_t)sizeof(*h);
    h->required_count     = nr;
    h->delegatable_offset = (uint32_t)(sizeof(*h) +
                                       nr * sizeof(cap_manifest_entry_t));
    h->delegatable_count  = nd;
    h->name_offset        = name_off;
    h->name_length        = name_len;
    if (nr != 0)
        memcpy((char *)buf + h->required_offset, req,
               nr * sizeof(cap_manifest_entry_t));
    if (nd != 0)
        memcpy((char *)buf + h->delegatable_offset, del,
               nd * sizeof(cap_manifest_entry_t));
    memcpy((char *)buf + name_off, name, name_len);
    return total;
}

/* cap_acquire on `port', whichever port that is; the token is not kept. */
static kern_return_t
acquire_on(mach_port_t port, uint32_t type, uint64_t id, uint64_t ops)
{
    char                   tok[CAP_TOKEN_MAX];
    mach_msg_type_number_t n = CAP_TOKEN_MAX;

    return mig_cap_acquire(port, type, id, ops, 0, tok, &n);
}

/*
 * cap_slots' census, asked on `port' (#743, #937): the table's slots, and the
 * bounds on derived ones -- `family' is the count of the family `port'
 * belongs to.
 */
struct slots {
    natural_t in_use, size, derived, quota, family, family_max;
};

static kern_return_t
slots_now(mach_port_t port, struct slots *s)
{
    return mig_cap_slots(port, &s->in_use, &s->size, &s->derived, &s->quota,
                         &s->family, &s->family_max);
}

/*
 * Test [38]: only bootstrap provisions (#743).
 *
 * cap_provision_task answered whichever port it was asked on, so a task could
 * provision itself with a manifest of its own writing -- here, PCI devices,
 * which this task's own manifest withholds ([13]) -- and acquire through the
 * port it got back.  Asked on the port every task inherits and on this task's
 * own per-task port, it must be refused both times with
 * CAP_ERR_NOT_PROVISIONER.  A port that came anyway is given back.
 *
 * It asks through libcap, which hands cap_server this task's identity port
 * (#938).  With the task port, cap_server would refuse it before the rule
 * this arm is about -- CAP_ERR_TASK_NOT_IDENTITY -- and a task can make its
 * own identity port: the rule would be taken out with nothing to say so.
 */
static int
only_bootstrap_provisions(void)
{
    static uint64_t blob[64];
    static const cap_manifest_entry_t pci[] = {
        { RESOURCE_PCI_DEVICE, 0, CAP_MANIFEST_ANY_ID, 0x7 },
    };
    uint32_t      len = manifest_make(blob, sizeof(blob), "cap_test_self",
                                      pci, 1, NULL, 0);
    mach_port_t   got = MACH_PORT_NULL;
    kern_return_t on_shared, on_own;
    int           ok;

    if (len == 0 || !MACH_PORT_VALID(urmach_cap_server_port) ||
        !MACH_PORT_VALID(mach_cap_port)) {
        printf("cap_test: [38] WRONG — no manifest to send, or no port to "
               "send it on: shared 0x%x, per-task 0x%x (#743)\n",
               (unsigned)urmach_cap_server_port, (unsigned)mach_cap_port);
        return 0;
    }

    on_shared = cap_provision(urmach_cap_server_port, mach_task_self(),
                              blob, len, &got);
    if (on_shared == KERN_SUCCESS && MACH_PORT_VALID(got))
        (void)mach_port_deallocate(mach_task_self(), got);
    got = MACH_PORT_NULL;
    on_own = cap_provision(mach_cap_port, mach_task_self(), blob, len, &got);
    if (on_own == KERN_SUCCESS && MACH_PORT_VALID(got))
        (void)mach_port_deallocate(mach_task_self(), got);

    ok = on_shared == CAP_ERR_NOT_PROVISIONER &&
         on_own == CAP_ERR_NOT_PROVISIONER;
    if (ok)
        printf("cap_test: [38] provisioning itself with a manifest of its "
               "own, on the port every task inherits and on its own "
               "per-task port: refused both times with "
               "CAP_ERR_NOT_PROVISIONER (#743)\n");
    else
        printf("cap_test: [38] WRONG — provisioning itself with a manifest "
               "of its own, on the port every task inherits: %d, on its own "
               "per-task port: %d, not CAP_ERR_NOT_PROVISIONER(%d) (#743)\n",
               (int)on_shared, (int)on_own, CAP_ERR_NOT_PROVISIONER);
    return ok;
}

/*
 * Test [39]: a child gets what it asks for, cut to what its parent may hand
 * on (#743).
 *
 * This task holds block devices READ|WRITE and DMA buffers, and may hand on
 * block devices READ alone (cap_test.manifest).  A child derived on its
 * per-task port that asks for block devices READ|WRITE, for DMA buffers, and
 * to hand block devices on READ|WRITE must come back with block devices READ:
 * granted that, and refused WRITE and DMA buffers with
 * CAP_ERR_NOT_IN_MANIFEST.  The same request on the port every task inherits
 * has no parent manifest to cut by, and is refused with
 * CAP_ERR_NOT_DELEGABLE.
 *
 * The child is a task made for the purpose and never run: a per-task port
 * keeps its task's port (#432), and a real one is what exec_server hands
 * over.  Every port the arm got is given back, and the task ended.
 */
static int
a_child_gets_what_its_parent_may_hand_on(void)
{
    static uint64_t blob[64];
    static const cap_manifest_entry_t want[] = {
        { RESOURCE_BLK_DEVICE, 0, CAP_MANIFEST_ANY_ID,
          CAP_OP_BLK_READ | CAP_OP_BLK_WRITE },
        { RESOURCE_DMA_BUFFER, 0, CAP_MANIFEST_ANY_ID, 0x3 },
    };
    static const cap_manifest_entry_t pass_on[] = {
        { RESOURCE_BLK_DEVICE, 0, CAP_MANIFEST_ANY_ID,
          CAP_OP_BLK_READ | CAP_OP_BLK_WRITE },
    };
    uint32_t      len = manifest_make(blob, sizeof(blob), "cap_test_child",
                                      want, 2, pass_on, 1);
    mach_port_t   child = MACH_PORT_NULL;
    mach_port_t   port = MACH_PORT_NULL, other = MACH_PORT_NULL;
    kern_return_t kr, rd = -1, wr = -1, dma = -1, shared;
    int           ok;

    if (len == 0 ||
        task_create(mach_task_self(), (ledger_port_array_t)0, 0, FALSE,
                    &child) != KERN_SUCCESS) {
        printf("cap_test: [39] WRONG — no child task to derive for (#743)\n");
        return 0;
    }

    kr = cap_derive_child(mach_cap_port, child, blob, len, &port);
    if (kr == KERN_SUCCESS) {
        rd  = acquire_on(port, RESOURCE_BLK_DEVICE, 0x743, CAP_OP_BLK_READ);
        wr  = acquire_on(port, RESOURCE_BLK_DEVICE, 0x743, CAP_OP_BLK_WRITE);
        dma = acquire_on(port, RESOURCE_DMA_BUFFER, 0x743, 0x1);
        (void)mach_port_deallocate(mach_task_self(), port);
    }
    shared = cap_derive_child(urmach_cap_server_port, child, blob, len,
                              &other);
    if (shared == KERN_SUCCESS && MACH_PORT_VALID(other))
        (void)mach_port_deallocate(mach_task_self(), other);
    (void)task_terminate(child);
    (void)mach_port_deallocate(mach_task_self(), child);

    ok = kr == KERN_SUCCESS && rd == KERN_SUCCESS &&
         wr == CAP_ERR_NOT_IN_MANIFEST && dma == CAP_ERR_NOT_IN_MANIFEST &&
         shared == CAP_ERR_NOT_DELEGABLE;
    if (ok) {
        /* Two lines, each within the console's 256 bytes (#802). */
        printf("cap_test: [39] a child that asked for block devices "
               "READ|WRITE and DMA buffers got block devices READ, all this "
               "task may hand on: WRITE and DMA buffers refused with "
               "CAP_ERR_NOT_IN_MANIFEST (#743)\n");
        printf("cap_test: [39] the port every task inherits refused to "
               "derive with CAP_ERR_NOT_DELEGABLE (#743)\n");
    } else
        printf("cap_test: [39] WRONG — derived on this task's port: %d; "
               "then block devices READ: %d (want 0), WRITE: %d and DMA "
               "buffers: %d (want CAP_ERR_NOT_IN_MANIFEST %d); derived on "
               "the port every task inherits: %d (want "
               "CAP_ERR_NOT_DELEGABLE %d) (#743)\n", (int)kr, (int)rd,
               (int)wr, (int)dma, CAP_ERR_NOT_IN_MANIFEST, (int)shared,
               CAP_ERR_NOT_DELEGABLE);
    return ok;
}

/*
 * Test [40]: a port given back gives its slot back (#743).
 *
 * cap_server's table has 64 slots and gave none back: a copy of every
 * per-task port stayed with cap_server, and one with whoever provisioned it,
 * so no port ever had no senders.  Eighty ports derived and given back one
 * at a time -- more than the table holds, whatever else holds slots now --
 * must all be made.  cap_server learns that a port is given back from a
 * notification, which may wait behind the next request, so a derivation
 * refused for want of a slot is asked again, for up to two seconds -- and
 * since #937 one refused by the bounds on derived slots, which the ports
 * given back and not yet counted out would fill as well.
 *
 * Each port keeps block devices READ, which this task may hand on: a
 * derivation that keeps nothing takes no slot since #937, and the eighty
 * this arm derived before were empty.
 */
static int
a_port_given_back_gives_its_slot_back(void)
{
    static uint64_t blob[16];
    static const cap_manifest_entry_t rd[] = {
        { RESOURCE_BLK_DEVICE, 0, CAP_MANIFEST_ANY_ID, CAP_OP_BLK_READ },
    };
    uint32_t      len = manifest_make(blob, sizeof(blob), "cap_test_slot",
                                      rd, 1, NULL, 0);
    mach_port_t   child = MACH_PORT_NULL;
    unsigned      i;
    long          waited = 0, most = 0;
    kern_return_t kr = KERN_SUCCESS;

    if (len == 0 ||
        task_create(mach_task_self(), (ledger_port_array_t)0, 0, FALSE,
                    &child) != KERN_SUCCESS) {
        printf("cap_test: [40] WRONG — no child task to derive for (#743)\n");
        return 0;
    }

    /* #1009: each slot is waited for 200 waits of 10 ms, a patience. */
    for (i = 0; i < 80; i++) {
        mach_port_t      port = MACH_PORT_NULL;
        struct ct_window w;

        ct_window_start(&w, 10);
        for (;;) {
            kr = cap_derive_child(mach_cap_port, child, blob, len, &port);
            if ((kr != CAP_ERR_NO_MANIFEST_SLOT &&
                 kr != CAP_ERR_DERIVED_QUOTA && kr != CAP_ERR_LINEAGE_FULL) ||
                ct_window_spent(&w, 2000))
                break;
            ct_window_wait(&w);
        }
        waited = ct_window_ms(&w);
        if (waited > most)
            most = waited;
        if (kr != KERN_SUCCESS)
            break;
        (void)mach_port_deallocate(mach_task_self(), port);
    }
    (void)task_terminate(child);
    (void)mach_port_deallocate(mach_task_self(), child);

    if (i == 80) {
        printf("cap_test: [40] 80 ports derived and each given back, more "
               "than cap_server's 64 slots: all 80 made, the longest wait "
               "for a slot %ld ms (#743)\n", most);
        return 1;
    }
    printf("cap_test: [40] WRONG — port %u of 80 refused with %d after %ld "
           "ms: the slots of the ports given back did not come back "
           "(#743)\n", i + 1, (int)kr, waited);
    return 0;
}

/*
 * Test [43]: a no-senders notification is the kernel's to send (#743).
 *
 * cap_server gives a per-task port's slot back, and destroys the port, on a
 * no-senders notification.  Any holder of a send right can send a message
 * with that id: forged, it would end the port of whatever task it names, for
 * every holder at once.  The kernel's comes through the send-once right
 * cap_server made for the request, and a forgery through a send right, which
 * is what this arm sends to a port derived for the purpose -- after which the
 * port must still answer, granting block devices READ.  The port is given
 * back at the end.
 */
static int
a_no_senders_forgery_ends_nothing(void)
{
    static uint64_t blob[64];
    static const cap_manifest_entry_t read_only[] = {
        { RESOURCE_BLK_DEVICE, 0, CAP_MANIFEST_ANY_ID, CAP_OP_BLK_READ },
    };
    uint32_t       len = manifest_make(blob, sizeof(blob), "cap_test_forged",
                                       read_only, 1, NULL, 0);
    mach_no_senders_notification_t fake;
    mach_port_t    port = MACH_PORT_NULL;
    mach_msg_return_t mr;
    kern_return_t  kr, after = -1;

    if (len == 0 ||
        (kr = cap_derive_child(mach_cap_port, mach_task_self(), blob, len,
                               &port)) != KERN_SUCCESS) {
        printf("cap_test: [43] WRONG — no port derived to forge to (#743)\n");
        return 0;
    }

    memset(&fake, 0, sizeof(fake));
    fake.not_header.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0);
    fake.not_header.msgh_size = (mach_msg_size_t)(sizeof(fake) -
                                                  sizeof(fake.trailer));
    fake.not_header.msgh_remote_port = port;
    fake.not_header.msgh_local_port = MACH_PORT_NULL;
    fake.not_header.msgh_id = MACH_NOTIFY_NO_SENDERS;
    fake.NDR = NDR_record;
    fake.not_count = 1;
    mr = mach_msg(&fake.not_header, MACH_SEND_MSG | MACH_SEND_TIMEOUT,
                  fake.not_header.msgh_size, 0, MACH_PORT_NULL, 1000,
                  MACH_PORT_NULL);

    /* Behind the forgery on the same port, so it is handled after it. */
    if (mr == MACH_MSG_SUCCESS)
        after = acquire_on(port, RESOURCE_BLK_DEVICE, 0x743,
                           CAP_OP_BLK_READ);
    (void)mach_port_deallocate(mach_task_self(), port);

    if (mr == MACH_MSG_SUCCESS && after == KERN_SUCCESS) {
        printf("cap_test: [43] a no-senders notification forged through a "
               "send right to a derived port ended nothing: the port still "
               "granted block devices READ (#743)\n");
        return 1;
    }
    printf("cap_test: [43] WRONG — a no-senders notification forged through "
           "a send right: sent 0x%x, then block devices READ on the port: %d, "
           "not 0 (#743)\n", (unsigned)mr, (int)after);
    return 0;
}

/*
 * Test [46]: derived ports are bounded (#937).
 *
 * cap_server's table has 64 slots, and a derivation took one for every call:
 * a task with a per-task port could hold them all, and every task bootstrap
 * started after that ran without its manifest.  A derivation that keeps
 * nothing must now be refused with CAP_ERR_NOTHING_TO_DERIVE, taking no slot;
 * derived ports are held to a quota of the table, which leaves bootstrap the
 * rest; and those of one family -- a task bootstrap provisioned and all that
 * is derived from it, down any chain -- to a smaller bound.
 *
 * The arm waits for this task's family to hold no derived port -- the arms
 * before gave theirs back, and cap_server counts a port out on a notification
 * that may come late -- then derives an empty port, and then ports that keep
 * block devices READ for a child task, holding them, until it is refused.
 * The bound it must meet is read from cap_slots: the family's, with
 * CAP_ERR_LINEAGE_FULL, when the family has no more room than the quota, and
 * the quota's, with CAP_ERR_DERIVED_QUOTA, otherwise.  This task is one
 * family, so it meets the quota only under a widen that lifts the family's
 * bound.  A slot must be left free either way, and once every port is given
 * back the family must come back to none, within two seconds.
 */
static int
family_drained(struct slots *s, long *ms)
{
    struct ct_window w;

    /* #1009: 200 waits of 10 ms, a patience; the clock says how long. */
    ct_window_start(&w, 10);
    for (;;) {
        *ms = ct_window_ms(&w);
        if (slots_now(mach_cap_port, s) != KERN_SUCCESS)
            return 0;
        if (s->family == 0 || ct_window_spent(&w, 2000))
            return s->family == 0;
        ct_window_wait(&w);
    }
}

static int
derived_ports_are_bounded(void)
{
    static uint64_t blob[16], empty[16];
    static const cap_manifest_entry_t rd[] = {
        { RESOURCE_BLK_DEVICE, 0, CAP_MANIFEST_ANY_ID, CAP_OP_BLK_READ },
    };
    static mach_port_t held[64];
    uint32_t      len = manifest_make(blob, sizeof(blob), "cap_test_bound",
                                      rd, 1, NULL, 0);
    uint32_t      elen = manifest_make(empty, sizeof(empty), "cap_test_empty",
                                       NULL, 0, NULL, 0);
    mach_port_t   child = MACH_PORT_NULL, eport = MACH_PORT_NULL;
    struct slots  s0 = { 0 }, s1 = { 0 }, at = { 0 }, s2 = { 0 };
    kern_return_t kr_empty, kr = KERN_SUCCESS, want;
    unsigned      n, i;
    long          w0 = 0, w2 = 0;
    int           room_family, room_quota, want_n;
    int           ok_start, ok_empty, ok_bound, ok_free, ok_back, ok;

    if (len == 0 || elen == 0 ||
        task_create(mach_task_self(), (ledger_port_array_t)0, 0, FALSE,
                    &child) != KERN_SUCCESS) {
        printf("cap_test: [46] WRONG — no child task to derive for (#937)\n");
        return 0;
    }
    ok_start = family_drained(&s0, &w0);

    /* A derivation that keeps nothing; the census before its port goes. */
    kr_empty = cap_derive_child(mach_cap_port, child, empty, elen, &eport);
    if (slots_now(mach_cap_port, &s1) != KERN_SUCCESS) {
        s1 = s0;
        s1.family = (natural_t)-1;
    }
    if (MACH_PORT_VALID(eport))
        (void)mach_port_deallocate(mach_task_self(), eport);
    ok_empty = kr_empty == CAP_ERR_NOTHING_TO_DERIVE &&
               eport == MACH_PORT_NULL && s1.family == s0.family;

    /* The bound to meet first, and after how many more ports. */
    room_family = (int)s1.family_max - (int)s1.family;
    room_quota  = (int)s1.quota - (int)s1.derived;
    if (room_family <= room_quota) {
        want   = CAP_ERR_LINEAGE_FULL;
        want_n = room_family;
    } else {
        want   = CAP_ERR_DERIVED_QUOTA;
        want_n = room_quota;
    }
    for (n = 0; n < 64; n++) {
        held[n] = MACH_PORT_NULL;
        kr = cap_derive_child(mach_cap_port, child, blob, len, &held[n]);
        if (kr != KERN_SUCCESS)
            break;
    }
    if (slots_now(mach_cap_port, &at) != KERN_SUCCESS)
        at.in_use = at.size = 0;
    ok_bound = kr == want && (int)n == want_n;
    ok_free  = at.in_use < at.size;

    for (i = 0; i < n; i++)
        (void)mach_port_deallocate(mach_task_self(), held[i]);
    (void)task_terminate(child);
    (void)mach_port_deallocate(mach_task_self(), child);
    ok_back = family_drained(&s2, &w2);

    ok = ok_start && ok_empty && ok_bound && ok_free && ok_back;
    /* One line per check, each within the console's 256 bytes (#802). */
    if (ok) {
        printf("cap_test: [46] a derivation that keeps nothing was refused "
               "with CAP_ERR_NOTHING_TO_DERIVE, and the family stayed at %u "
               "(#937)\n", (unsigned)s1.family);
        printf("cap_test: [46] %u derived port(s) held, then refused with "
               "%s: family %u of %u, derived %u of a quota of %u, %u of %u "
               "slots taken (#937)\n", n,
               want == CAP_ERR_LINEAGE_FULL ? "CAP_ERR_LINEAGE_FULL"
                                            : "CAP_ERR_DERIVED_QUOTA",
               (unsigned)at.family, (unsigned)at.family_max,
               (unsigned)at.derived, (unsigned)at.quota,
               (unsigned)at.in_use, (unsigned)at.size);
        printf("cap_test: [46] all given back, the family at %u after %ld "
               "ms (#937)\n", (unsigned)s2.family, w2);
    }
    if (!ok_start)
        printf("cap_test: [46] WRONG — this task's family held %u derived "
               "port(s) before the arm, after %ld ms (#937)\n",
               (unsigned)s0.family, w0);
    if (!ok_empty)
        printf("cap_test: [46] WRONG — a derivation that keeps nothing "
               "answered %d, not CAP_ERR_NOTHING_TO_DERIVE, and the family "
               "went from %u to %u (#937)\n", (int)kr_empty,
               (unsigned)s0.family, (unsigned)s1.family);
    if (!ok_bound)
        printf("cap_test: [46] WRONG — refused with %d after %u derived "
               "port(s), not %s after %d (#937)\n", (int)kr, n,
               want == CAP_ERR_LINEAGE_FULL ? "CAP_ERR_LINEAGE_FULL"
                                            : "CAP_ERR_DERIVED_QUOTA",
               want_n);
    if (!ok_free)
        printf("cap_test: [46] WRONG — at the refusal %u of %u slots were "
               "taken: bootstrap had none left (#937)\n",
               (unsigned)at.in_use, (unsigned)at.size);
    if (!ok_back)
        printf("cap_test: [46] WRONG — the family held %u derived port(s) "
               "after all were given back and %ld ms (#937)\n",
               (unsigned)s2.family, w2);
    return ok;
}

/*
 * Test [48]: a revocation reaches every capability derived from the one it
 * revokes, however many there are (#745).
 *
 * cap_revoke() walked the tree on a stack of seventeen entries and dropped the
 * children it had no room for, with their subtrees: their holders kept their
 * authority after a revocation that said it succeeded.  This arm acquires a
 * block-device capability, derives CT48_CHILDREN children of it with READ
 * alone and two grandchildren under the oldest child, revokes the parent, and
 * asks the kernel's trap and cap_server's RPC about every one of them: each
 * must be refused as revoked.
 *
 * 🔑 Under the OLDEST child, because a child is linked first among its
 * siblings, so the walk met the children newest first and the stack had no room
 * left by the time it came to the three oldest: those and their subtrees were
 * what the old walk lost.
 *
 * It derives through libcap's cap_derive(), the first caller it has had (#747).
 */
#define CT48_CHILDREN	20
#define CT48_ID		0x745ULL

static int
a_revocation_reaches_every_child(void)
{
    struct uros_cap parent, child[CT48_CHILDREN], grand[2];
    kern_return_t   kr, rv;
    unsigned int    i, trap_left = 0, rpc_left = 0, first_left = CT48_CHILDREN;

    kr = cap_request(RESOURCE_BLK_DEVICE, CT48_ID,
                     CAP_OP_BLK_READ | CAP_OP_BLK_WRITE, 0, &parent);
    if (kr != KERN_SUCCESS) {
        printf("cap_test: [48] WRONG — no block-device capability to derive "
               "from: %d (#745)\n", (int)kr);
        return 0;
    }
    for (i = 0; i < CT48_CHILDREN; i++) {
        kr = cap_derive(&parent, CAP_OP_BLK_READ, 0, &child[i]);
        if (kr != KERN_SUCCESS) {
            printf("cap_test: [48] WRONG — the derivation of child %u was "
                   "refused: %d (#745)\n", i, (int)kr);
            return 0;
        }
    }
    for (i = 0; i < 2; i++) {
        kr = cap_derive(&child[0], CAP_OP_BLK_READ, 0, &grand[i]);
        if (kr != KERN_SUCCESS) {
            printf("cap_test: [48] WRONG — the derivation of grandchild %u "
                   "was refused: %d (#745)\n", i, (int)kr);
            return 0;
        }
    }

    rv = cap_revoke(parent.cap_id);

    for (i = 0; i < CT48_CHILDREN + 2; i++) {
        const struct uros_cap *t = i < CT48_CHILDREN ? &child[i]
                                 : &grand[i - CT48_CHILDREN];

        if (urmach_cap_verify(t, cap_self(), RESOURCE_BLK_DEVICE, CAP_OP_BLK_READ,
                              CT48_ID) != CAP_ERR_REVOKED) {
            trap_left++;
            if (first_left == CT48_CHILDREN)
                first_left = i;
        }
        if (cap_verify(t, cap_self(), RESOURCE_BLK_DEVICE, CAP_OP_BLK_READ,
                       CT48_ID) != CAP_ERR_REVOKED)
            rpc_left++;
    }

    if (rv == KERN_SUCCESS && trap_left == 0 && rpc_left == 0) {
        printf("cap_test: [48] a capability with %u children and 2 "
               "grandchildren under its oldest was revoked: all %u refused as "
               "revoked, by the kernel's trap and by cap_server (#745)\n",
               (unsigned)CT48_CHILDREN, (unsigned)CT48_CHILDREN + 2);
        return 1;
    }
    if (rv != KERN_SUCCESS)
        printf("cap_test: [48] WRONG — the revocation of a capability with "
               "%u children was answered %d (#745)\n",
               (unsigned)CT48_CHILDREN, (int)rv);
    if (trap_left != 0 || rpc_left != 0)
        printf("cap_test: [48] WRONG — after its parent was revoked, %u of "
               "the %u still verified by the kernel's trap and %u by "
               "cap_server, the first of them %s %u (#745)\n", trap_left,
               (unsigned)CT48_CHILDREN + 2, rpc_left,
               first_left < CT48_CHILDREN ? "child" : "grandchild",
               first_left < CT48_CHILDREN ? first_left
                                          : first_left - CT48_CHILDREN);
    return 0;
}

/*
 * Test [49]: cap_server's cap_verify asks the kind of resource, as the trap
 * does (#745).
 *
 * The RPC compared a token's id, operations, revocation and MAC and was not
 * given the type, so a token for one kind of resource verified for another
 * whose id matched -- what #599 closed in the trap.  A block-device capability
 * must verify as a block device and be refused as a DMA buffer of the same id,
 * by the RPC and by the trap alike.
 */
#define CT49_ID		0x7451ULL

static int
cap_verify_asks_the_type(void)
{
    struct uros_cap t;
    kern_return_t   kr, same, other, trap;

    kr = cap_request(RESOURCE_BLK_DEVICE, CT49_ID, CAP_OP_BLK_READ, 0, &t);
    if (kr != KERN_SUCCESS) {
        printf("cap_test: [49] WRONG — no block-device capability to ask "
               "about: %d (#745)\n", (int)kr);
        return 0;
    }
    same  = cap_verify(&t, cap_self(), RESOURCE_BLK_DEVICE, CAP_OP_BLK_READ, CT49_ID);
    other = cap_verify(&t, cap_self(), RESOURCE_DMA_BUFFER, CAP_OP_BLK_READ, CT49_ID);
    trap  = urmach_cap_verify(&t, cap_self(), RESOURCE_DMA_BUFFER, CAP_OP_BLK_READ,
                              CT49_ID);

    if (same == KERN_SUCCESS && other == CAP_ERR_RESOURCE_MISMATCH &&
        trap == CAP_ERR_RESOURCE_MISMATCH) {
        printf("cap_test: [49] a block-device capability verified as one and "
               "was refused as a DMA buffer of the same id with "
               "CAP_ERR_RESOURCE_MISMATCH, by cap_server and by the trap "
               "(#745)\n");
        return 1;
    }
    printf("cap_test: [49] WRONG — a block-device capability asked as one "
           "answered %d, and as a DMA buffer of the same id %d from "
           "cap_server and %d from the trap, where those two must be "
           "CAP_ERR_RESOURCE_MISMATCH(%d) (#745)\n", (int)same, (int)other,
           (int)trap, (int)CAP_ERR_RESOURCE_MISMATCH);
    return 0;
}

/*
 * Test [50]: a lifetime asked for is kept (#747).
 *
 * cap_acquire and cap_derive took a lifetime and threw it away, writing every
 * deadline 0, so a capability asked for with a lifetime never ended.  One is
 * asked for with CT50_MS here.  It must verify at once, by the trap and by
 * cap_server -- the control -- with its deadline written CT50_MS after the
 * request on the capability clock; and once that deadline has passed, both
 * must refuse it with CAP_ERR_EXPIRED.  A child derived from it asking for a
 * hundred times as long must be given its parent's deadline and end with it:
 * a child never outlives its parent.
 *
 * 🔑 The clock is read here too, before the request and after the control, so
 * that a control already refused as expired says which it was: a machine that
 * took longer than the lifetime to ask, which could not pose the question
 * (NOT ASKED), or a deadline written short, which is the defect (WRONG).
 */
#define CT50_ID		0x7470ULL
#define CT50_MS		300u
#define CT50_NS		((uint64_t)CT50_MS * 1000000ULL)

/* Now on the clock a capability's deadline is written on; 0 if unreadable. */
static uint64_t
ct50_now(mach_port_t clk)
{
    tvalspec_t ts;

    if (clk == MACH_PORT_NULL || clock_get_time(clk, &ts) != KERN_SUCCESS)
        return 0;
    return (uint64_t)ts.tv_sec * NSEC_PER_SEC + (uint64_t)ts.tv_nsec;
}

static int
a_lifetime_is_kept(void)
{
    struct uros_cap t, child;
    mach_port_t     host = mach_host_self(), clk = MACH_PORT_NULL;
    kern_return_t   kr, ckr, trap0, rpc0, trap1, rpc1, ctrap1, crpc1;
    uint64_t        before, after, now;
    unsigned int    waits = 0;
    int             ok;

    kr = host_get_clock_service(host, URMACH_CAP_CLOCK, &clk);
    (void)mach_port_deallocate(mach_task_self(), host);
    if (kr != KERN_SUCCESS) {
        printf("cap_test: [50] WRONG — the capability clock could not be "
               "asked for: %d (#747)\n", (int)kr);
        return 0;
    }

    memset(&t, 0, sizeof(t));
    memset(&child, 0, sizeof(child));
    before = ct50_now(clk);
    kr = cap_request(RESOURCE_BLK_DEVICE, CT50_ID, CAP_OP_BLK_READ, CT50_MS,
                     &t);
    if (kr != KERN_SUCCESS) {
        printf("cap_test: [50] WRONG — no block-device capability with a "
               "lifetime of %u ms: %d (#747)\n", CT50_MS, (int)kr);
        (void)mach_port_deallocate(mach_task_self(), clk);
        return 0;
    }
    ckr   = cap_derive(&t, CAP_OP_BLK_READ, 100 * CT50_MS, &child);
    trap0 = urmach_cap_verify(&t, cap_self(), RESOURCE_BLK_DEVICE, CAP_OP_BLK_READ,
                              CT50_ID);
    rpc0  = cap_verify(&t, cap_self(), RESOURCE_BLK_DEVICE, CAP_OP_BLK_READ, CT50_ID);
    after = ct50_now(clk);

    if (before == 0 || after == 0) {
        printf("cap_test: [50] WRONG — the capability clock could not be "
               "read (#747)\n");
        (void)mach_port_deallocate(mach_task_self(), clk);
        return 0;
    }
    if ((trap0 == CAP_ERR_EXPIRED || rpc0 == CAP_ERR_EXPIRED) &&
        after - before >= CT50_NS) {
        printf("cap_test: [50] NOT ASKED — the capability expired before it "
               "was verified once: %llu ms passed between asking for it and "
               "verifying it, past its lifetime of %u ms (#747)\n",
               (unsigned long long)((after - before) / 1000000ULL), CT50_MS);
        (void)mach_port_deallocate(mach_task_self(), clk);
        return 1;
    }

    /* Past the deadline, by the clock it is written on, and a tick more. */
    do {
        (void)thread_switch(MACH_PORT_NULL, SWITCH_OPTION_WAIT, 20);
        now = ct50_now(clk);
    } while (now != 0 && now < t.expires + 20000000ULL && ++waits < 200);
    (void)mach_port_deallocate(mach_task_self(), clk);

    trap1  = urmach_cap_verify(&t, cap_self(), RESOURCE_BLK_DEVICE, CAP_OP_BLK_READ,
                               CT50_ID);
    rpc1   = cap_verify(&t, cap_self(), RESOURCE_BLK_DEVICE, CAP_OP_BLK_READ, CT50_ID);
    ctrap1 = ckr == KERN_SUCCESS
           ? urmach_cap_verify(&child, cap_self(), RESOURCE_BLK_DEVICE, CAP_OP_BLK_READ,
                               CT50_ID) : ckr;
    crpc1  = ckr == KERN_SUCCESS
           ? cap_verify(&child, cap_self(), RESOURCE_BLK_DEVICE, CAP_OP_BLK_READ, CT50_ID)
           : ckr;

    ok = trap0 == KERN_SUCCESS && rpc0 == KERN_SUCCESS
      && t.expires >= before + CT50_NS && t.expires <= after + CT50_NS
      && ckr == KERN_SUCCESS && child.expires == t.expires
      && trap1 == CAP_ERR_EXPIRED && rpc1 == CAP_ERR_EXPIRED
      && ctrap1 == CAP_ERR_EXPIRED && crpc1 == CAP_ERR_EXPIRED;
    /* #802: two lines each way, neither past the console's 256 bytes. */
    if (ok) {
        printf("cap_test: [50] a capability asked for with %u ms verified at "
               "once, its deadline written %llu ms after the request, and once "
               "past it was refused as expired by the trap and by cap_server\n",
               CT50_MS,
               (unsigned long long)((t.expires - before) / 1000000ULL));
        printf("cap_test: [50] and a child asking for %u ms was given its "
               "parent's deadline and refused with it (#747)\n",
               100 * CT50_MS);
        return 1;
    }
    printf("cap_test: [50] WRONG — a capability asked for with %u ms: at "
           "once the trap %d and cap_server %d, its deadline %lld ms after "
           "the request, and past it %d and %d\n",
           CT50_MS, (int)trap0, (int)rpc0,
           (long long)((int64_t)(t.expires - before) / 1000000LL),
           (int)trap1, (int)rpc1);
    printf("cap_test: [50] WRONG — and a child asking for %u ms (%d) with "
           "its deadline %lld ms after its parent's, and past it %d and %d, "
           "where every one past must be CAP_ERR_EXPIRED(%d) (#747)\n",
           100 * CT50_MS, (int)ckr,
           (long long)((int64_t)(child.expires - t.expires) / 1000000LL),
           (int)ctrap1, (int)crpc1, (int)CAP_ERR_EXPIRED);
    return 0;
}

/*
 * Test [51]: every task has an identity of its own, and what it sends carries
 * it (#747).
 *
 * A task's security token was its parent's, or a default every user task
 * shared, and the trailer of a message any task sent said KERNEL_SECURITY_TOKEN.
 * So this task's identity must carry the task bit, a task made now must have
 * another, and a message this task sends itself must arrive with this task's
 * identity as its sender: sent and received in two calls, which go through
 * ipc_kmsg_get(), and in one call, which goes through the hot path's copy in
 * mach_msg.c -- the two places the kernel writes it.
 *
 * The hot path takes a call whose options are MACH_SEND_MSG|MACH_RCV_MSG and
 * the trailer's bits, and nothing else: a receive timeout sends the call the
 * slow way, through ipc_kmsg_get(), so the call in one has none.  It cannot
 * wait: its message is on the port before its receive looks.  And the hot
 * path copies into a buffer its processor keeps, and goes the slow way when
 * there is none; a message received leaves its buffer behind, so the call in
 * one is made CT51_ONE_CALLS times, and every one must carry the sender.
 */
#define CT51_ONE_CALLS 8

static security_token_t
ct51_sent_and_received(mach_port_t port, int one_call, kern_return_t *kr_out)
{
    struct {
        mach_msg_header_t           h;
        mach_msg_format_0_trailer_t t;
    } m;
    mach_msg_option_t trailer =
        MACH_RCV_TRAILER_TYPE(MACH_MSG_TRAILER_FORMAT_0)
        | MACH_RCV_TRAILER_ELEMENTS(MACH_RCV_TRAILER_SENDER);
    kern_return_t kr;

    memset(&m, 0, sizeof(m));
    m.h.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_MAKE_SEND, 0);
    m.h.msgh_size = sizeof(m.h);
    m.h.msgh_remote_port = port;
    m.h.msgh_local_port = MACH_PORT_NULL;
    m.h.msgh_id = 0x747;
    if (one_call)
        kr = mach_msg(&m.h, MACH_SEND_MSG | MACH_RCV_MSG | trailer,
                      sizeof(m.h), sizeof(m), port, MACH_MSG_TIMEOUT_NONE,
                      MACH_PORT_NULL);
    else {
        kr = mach_msg(&m.h, MACH_SEND_MSG, sizeof(m.h), 0, MACH_PORT_NULL,
                      MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
        if (kr == KERN_SUCCESS)
            kr = mach_msg(&m.h, MACH_RCV_MSG | MACH_RCV_TIMEOUT | trailer, 0,
                          sizeof(m), port, 1000, MACH_PORT_NULL);
    }
    *kr_out = kr;
    return m.t.msgh_sender;
}

static int
every_task_has_its_own_identity(void)
{
    security_token_t       me, other = { { 0, 0 } }, two, one;
    mach_msg_type_number_t n = TASK_SECURITY_TOKEN_COUNT;
    mach_port_t            child = MACH_PORT_NULL;
    mach_port_t            port = MACH_PORT_NULL;
    kern_return_t          kr, kr_other = KERN_FAILURE, kr_two, kr_one;
    uint64_t               id_me, id_other, id_two, id_one;
    int                    calls;

    kr = task_info(mach_task_self(), TASK_SECURITY_TOKEN, (task_info_t)&me,
                   &n);
    if (kr != KERN_SUCCESS) {
        printf("cap_test: [51] WRONG — this task's security token could not "
               "be read: %d (#747)\n", (int)kr);
        return 0;
    }
    id_me = urmach_identity_of(me);
    if (task_create(mach_task_self(), (ledger_port_array_t)0, 0, FALSE,
                    &child) == KERN_SUCCESS) {
        n = TASK_SECURITY_TOKEN_COUNT;
        kr_other = task_info(child, TASK_SECURITY_TOKEN, (task_info_t)&other,
                             &n);
        (void)task_terminate(child);
        (void)mach_port_deallocate(mach_task_self(), child);
    }
    if (mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE,
                           &port) != KERN_SUCCESS) {
        printf("cap_test: [51] WRONG — no port to send to (#747)\n");
        return 0;
    }
    two = ct51_sent_and_received(port, 0, &kr_two);
    id_one = 0;
    kr_one = KERN_FAILURE;
    for (calls = 1; calls <= CT51_ONE_CALLS; calls++) {
        one = ct51_sent_and_received(port, 1, &kr_one);
        id_one = urmach_identity_of(one);
        if (kr_one != KERN_SUCCESS || id_one != id_me)
            break;
    }
    if (calls > CT51_ONE_CALLS)
        calls = CT51_ONE_CALLS;
    (void)mach_port_mod_refs(mach_task_self(), port,
                             MACH_PORT_RIGHT_RECEIVE, -1);

    id_other = urmach_identity_of(other);
    id_two   = urmach_identity_of(two);
    if ((id_me & URMACH_IDENTITY_TASK_BIT) != 0 &&
        kr_other == KERN_SUCCESS && (id_other & URMACH_IDENTITY_TASK_BIT) != 0 &&
        id_other != id_me && kr_two == KERN_SUCCESS && id_two == id_me &&
        kr_one == KERN_SUCCESS && id_one == id_me) {
        printf("cap_test: [51] this task is 0x%llx and a task made now "
               "0x%llx, and a message it sent itself came with 0x%llx as its "
               "sender, in two calls and in one, %d times (#747)\n",
               (unsigned long long)id_me, (unsigned long long)id_other,
               (unsigned long long)id_me, calls);
        return 1;
    }
    printf("cap_test: [51] WRONG — this task is 0x%llx, a task made now "
           "0x%llx (%d), and a message it sent itself came with 0x%llx in two "
           "calls (%d) and 0x%llx in one (%d), the last of %d such calls: each "
           "task's own, the task bit set, and the sender's (#747)\n",
           (unsigned long long)id_me, (unsigned long long)id_other,
           (int)kr_other, (unsigned long long)id_two, (int)kr_two,
           (unsigned long long)id_one, (int)kr_one, calls);
    return 0;
}

/*
 * Test [52]: a capability is issued to the task that asked for it (#747).
 *
 * Its owner was a port name written MACH_PORT_NULL in every token, so a token
 * was good for whoever held its bytes.  cap_server writes the identity the
 * kernel stamped on the request now: a token this task asks for must name this
 * task, and so must a child it derives from it.
 */
#define CT52_ID		0x7472ULL

static int
a_capability_names_its_owner(void)
{
    security_token_t       me;
    mach_msg_type_number_t n = TASK_SECURITY_TOKEN_COUNT;
    struct uros_cap        t, child;
    kern_return_t          kr, ckr = KERN_FAILURE;
    uint64_t               id_me;

    memset(&t, 0, sizeof(t));
    memset(&child, 0, sizeof(child));
    kr = task_info(mach_task_self(), TASK_SECURITY_TOKEN, (task_info_t)&me,
                   &n);
    if (kr != KERN_SUCCESS) {
        printf("cap_test: [52] WRONG — this task's identity could not be "
               "read: %d (#747)\n", (int)kr);
        return 0;
    }
    id_me = urmach_identity_of(me);
    kr = cap_request(RESOURCE_BLK_DEVICE, CT52_ID, CAP_OP_BLK_READ, 0, &t);
    if (kr == KERN_SUCCESS)
        ckr = cap_derive(&t, CAP_OP_BLK_READ, 0, &child);
    if (kr == KERN_SUCCESS && t.owner == id_me &&
        ckr == KERN_SUCCESS && child.owner == id_me) {
        printf("cap_test: [52] a capability this task asked for names it, "
               "0x%llx, as its owner, and so does the child it derived from "
               "it (#747)\n", (unsigned long long)id_me);
        return 1;
    }
    printf("cap_test: [52] WRONG — this task is 0x%llx; a capability it asked "
           "for (%d) names 0x%llx, and the child it derived (%d) 0x%llx "
           "(#747)\n", (unsigned long long)id_me, (int)kr,
           (unsigned long long)t.owner, (int)ckr,
           (unsigned long long)child.owner);
    return 0;
}

/*
 * Test [53]: a capability is derived to another task, named by a port that
 * task receives on (#747).
 *
 * Delegating was copying a token's bytes.  cap_derive_for names the delegate
 * by a port it receives on, and the kernel answers whose port it is.  For a
 * task made now, with a port of its own: the child must name that task as its
 * owner and carry only the operation it was cut to, and must be refused once
 * its parent is revoked.  This task's own task port, which the kernel receives
 * on, names no task, and must be refused with CAP_ERR_NO_DELEGATE.
 */
#define CT53_ID		0x7473ULL

static int
a_capability_is_derived_to_a_named_task(void)
{
    mach_port_t            other = MACH_PORT_NULL, name = MACH_PORT_NULL;
    mach_port_t            port = MACH_PORT_NULL;
    mach_msg_type_name_t   type = 0;
    security_token_t       tok = { { 0, 0 } };
    mach_msg_type_number_t n = TASK_SECURITY_TOKEN_COUNT;
    struct uros_cap        parent, child, kid;
    kern_return_t          kr, dkr = KERN_FAILURE, kkr = KERN_FAILURE;
    kern_return_t          rkr = KERN_FAILURE, vkr = KERN_FAILURE;
    kern_return_t          okr = KERN_FAILURE, ntrap = KERN_FAILURE;
    kern_return_t          nrpc = KERN_FAILURE, lkr = KERN_FAILURE;
    uint64_t               id_other;

    memset(&parent, 0, sizeof(parent));
    memset(&child, 0, sizeof(child));
    memset(&kid, 0, sizeof(kid));
    kr = task_create(mach_task_self(), (ledger_port_array_t)0, 0, FALSE,
                     &other);
    if (kr == KERN_SUCCESS)
        kr = task_info(other, TASK_SECURITY_TOKEN, (task_info_t)&tok, &n);
    if (kr == KERN_SUCCESS)
        kr = mach_port_allocate(other, MACH_PORT_RIGHT_RECEIVE, &name);
    if (kr == KERN_SUCCESS)
        kr = mach_port_extract_right(other, name, MACH_MSG_TYPE_MAKE_SEND,
                                     &port, &type);
    if (kr != KERN_SUCCESS) {
        printf("cap_test: [53] WRONG — no task with a port of its own to "
               "derive for: %d (#747)\n", (int)kr);
        if (MACH_PORT_VALID(other)) {
            (void)task_terminate(other);
            (void)mach_port_deallocate(mach_task_self(), other);
        }
        return 0;
    }
    id_other = urmach_identity_of(tok);

    kr = cap_request(RESOURCE_BLK_DEVICE, CT53_ID,
                     CAP_OP_BLK_READ | CAP_OP_BLK_WRITE, 0, &parent);
    if (kr == KERN_SUCCESS) {
        dkr = cap_derive_for(&parent, CAP_OP_BLK_READ, 0, port, &child);
        kkr = cap_derive_for(&parent, CAP_OP_BLK_READ, 0, mach_task_self(),
                             &kid);
        /*
         * The child is the other task's: it verifies as presented by it --
         * the control -- and is refused as presented by this task, which
         * holds its bytes, by the trap and by cap_server.
         */
        okr   = urmach_cap_verify(&child, id_other, RESOURCE_BLK_DEVICE,
                                  CAP_OP_BLK_READ, CT53_ID);
        ntrap = urmach_cap_verify(&child, cap_self(), RESOURCE_BLK_DEVICE,
                                  CAP_OP_BLK_READ, CT53_ID);
        nrpc  = cap_verify(&child, cap_self(), RESOURCE_BLK_DEVICE,
                           CAP_OP_BLK_READ, CT53_ID);
        /* And WRITE, which it was cut away from, even as presented by it. */
        lkr   = urmach_cap_verify(&child, id_other, RESOURCE_BLK_DEVICE,
                                  CAP_OP_BLK_WRITE, CT53_ID);
        rkr = cap_revoke(parent.cap_id);
        vkr = urmach_cap_verify(&child, id_other, RESOURCE_BLK_DEVICE,
                                CAP_OP_BLK_READ, CT53_ID);
    }
    (void)mach_port_deallocate(mach_task_self(), port);
    (void)task_terminate(other);
    (void)mach_port_deallocate(mach_task_self(), other);

    if (kr == KERN_SUCCESS && dkr == KERN_SUCCESS && child.owner == id_other &&
        child.allowed_ops == CAP_OP_BLK_READ && kkr == CAP_ERR_NO_DELEGATE &&
        okr == KERN_SUCCESS && ntrap == CAP_ERR_NOT_OWNER &&
        nrpc == CAP_ERR_NOT_OWNER && lkr == CAP_ERR_OP_NOT_ALLOWED &&
        rkr == KERN_SUCCESS && vkr == CAP_ERR_REVOKED) {
        /* #802: three lines, none past the console's 256 bytes. */
        printf("cap_test: [53] a child derived for a task named by its port "
               "names it, 0x%llx, carries READ alone and is refused WRITE\n",
               (unsigned long long)id_other);
        printf("cap_test: [53] and it verifies as presented by it and is "
               "refused with CAP_ERR_NOT_OWNER as presented by this task, by "
               "the trap and by cap_server, and was refused as revoked with "
               "its parent\n");
        printf("cap_test: [53] and this task's own task port, which the "
               "kernel receives on, was refused with CAP_ERR_NO_DELEGATE "
               "(#747)\n");
        return 1;
    }
    /* #802: three lines, none past the console's 256 bytes. */
    printf("cap_test: [53] WRONG — the parent %d; the child derived for task "
           "0x%llx (%d) names 0x%llx with operations 0x%llx and WRITE "
           "answered %d\n",
           (int)kr, (unsigned long long)id_other, (int)dkr,
           (unsigned long long)child.owner,
           (unsigned long long)child.allowed_ops, (int)lkr);
    printf("cap_test: [53] WRONG — presented by its owner %d, by this task %d "
           "to the trap and %d to cap_server (CAP_ERR_NOT_OWNER is %d); after "
           "its parent's revocation (%d) answered %d\n",
           (int)okr, (int)ntrap, (int)nrpc, (int)CAP_ERR_NOT_OWNER, (int)rkr,
           (int)vkr);
    printf("cap_test: [53] WRONG — derived for this task's own task port, %d, "
           "where it must be CAP_ERR_NO_DELEGATE(%d) (#747)\n",
           (int)kkr, (int)CAP_ERR_NO_DELEGATE);
    return 0;
}

/*
 * Test [54]: a handle opened on a capability with a deadline stops at it
 * (#747).
 *
 * The block server asks an open handle's capability again when the revocation
 * epoch moves, and a deadline moved nothing: a handle opened on a capability
 * asked for with a lifetime went on reading past it.  cap_server revokes a
 * capability when its deadline comes now, which moves the epoch and sends the
 * block server its notice.  So a read before the deadline must succeed -- the
 * control -- and the handle must be refused with KERN_NO_ACCESS once the
 * deadline has passed: it is read every CT54_POLL_MS from then, for
 * CT54_WAIT_MS at most, and how long the refusal took is said.  As in [50]
 * the clock is read here, so that a control that could not be asked in time
 * is asked again, CT54_TRIES times in all, and then says NOT ASKED and not
 * WRONG.
 */
#define CT54_MS		300u
#define CT54_TRIES	3u	/* #1021: a control too late, asked again */
#define CT54_POLL_MS	20u
#define CT54_WAIT_MS	5000u

static int
a_handle_ends_with_its_deadline(mach_port_t part_port, const char *name)
{
    struct uros_cap        tok;
    security_token_t       null_sec = { { 0, 0 } };
    char                   blob[CAP_TOKEN_MAX];
    mach_port_t            host = mach_host_self(), clk = MACH_PORT_NULL;
    mach_port_t            h = MACH_PORT_NULL;
    io_buf_ptr_t           buf = NULL;
    mach_msg_type_number_t got = 0;
    kern_return_t          kr, okr, r1 = KERN_FAILURE, r2 = KERN_FAILURE;
    uint64_t               before, after, now;
    unsigned int           waits = 0, try;
    int                    asked = 0, late;

    kr = host_get_clock_service(host, URMACH_CAP_CLOCK, &clk);
    (void)mach_port_deallocate(mach_task_self(), host);
    if (kr != KERN_SUCCESS) {
        printf("cap_test: [54] WRONG — the capability clock could not be "
               "asked for: %d (#747)\n", (int)kr);
        return 0;
    }
    /*
     * #1021: the control -- the request, the open and a first read -- asked
     * again, with a capability of its own, while it comes too late: refused
     * once the deadline had come by the time its answer did, the open with
     * KERN_NO_ACCESS or the first read, it may have been asked after it,
     * and says nothing of the handle.  NOT ASKED after CT54_TRIES of those,
     * with the milliseconds the last stood on; refused with the clock still
     * before the deadline, it was asked in time, and is WRONG below.  The
     * open was not looked at here: on 27/11, at one processor under TCG,
     * it came after the 300 ms in two boots of the merge test on omen, the
     * block server saying CAP_ERR_EXPIRED, and this said WRONG of it.
     */
    for (try = 1; ; try++) {
        memset(&tok, 0, sizeof(tok));
        h = MACH_PORT_NULL;
        r1 = KERN_FAILURE;
        before = ct50_now(clk);
        kr = cap_request(RESOURCE_BLK_DEVICE, cap_name_hash(name),
                         CAP_OP_BLK_READ, CT54_MS, &tok);
        okr = KERN_FAILURE;
        if (kr == KERN_SUCCESS) {
            memcpy(blob, &tok, sizeof(tok));
            okr = device_open_cap(part_port, MACH_PORT_NULL, D_READ, null_sec,
                                  (char *)name, blob,
                                  (mach_msg_type_number_t)sizeof(tok), &h);
        }
        if (okr == KERN_SUCCESS) {
            buf = NULL;
            got = 0;
            r1 = device_read(h, 0, 0, 512, &buf, &got);
            if (r1 == KERN_SUCCESS && buf != NULL && got > 0)
                (void)vm_deallocate(mach_task_self(), (vm_offset_t)buf, got);
        }
        after = ct50_now(clk);
        late = before != 0 && after != 0 && kr == KERN_SUCCESS &&
               after >= tok.expires &&
               (okr == KERN_NO_ACCESS ||
                (okr == KERN_SUCCESS && r1 != KERN_SUCCESS));
        if (!late || try == CT54_TRIES)
            break;
        if (okr == KERN_SUCCESS) {
            (void)device_close(h);
            (void)mach_port_deallocate(mach_task_self(), h);
        }
    }
    if (before == 0 || after == 0 || late) {
        if (before == 0 || after == 0)
            printf("cap_test: [54] WRONG — the capability clock could not be "
                   "read (#747)\n");
        else
            printf("cap_test: [54] NOT ASKED — the control came too late in "
                   "%u tries: the last time %s was refused %llu ms after the "
                   "capability was asked for, the capability clock %llu ms "
                   "past its deadline when it answered, its lifetime %u ms "
                   "(#747, #1021)\n", try,
                   okr == KERN_SUCCESS ? "the first read" : "the open",
                   (unsigned long long)((after - before) / 1000000ULL),
                   (unsigned long long)((after - tok.expires) / 1000000ULL),
                   CT54_MS);
        if (okr == KERN_SUCCESS) {
            (void)device_close(h);
            (void)mach_port_deallocate(mach_task_self(), h);
        }
        (void)mach_port_deallocate(mach_task_self(), clk);
        return before != 0 && after != 0;
    }
    now = after;
    if (okr == KERN_SUCCESS) {
        /* From the deadline on, by the clock it is written on, until refused. */
        do {
            (void)thread_switch(MACH_PORT_NULL, SWITCH_OPTION_WAIT,
                                CT54_POLL_MS);
            now = ct50_now(clk);
            if (now != 0 && now >= tok.expires) {
                buf = NULL;
                got = 0;
                r2 = device_read(h, 0, 0, 512, &buf, &got);
                if (r2 == KERN_SUCCESS && buf != NULL && got > 0)
                    (void)vm_deallocate(mach_task_self(), (vm_offset_t)buf,
                                        got);
                asked = 1;
            }
        } while (now != 0 && (!asked || r2 == KERN_SUCCESS) &&
                 now < tok.expires + (uint64_t)CT54_WAIT_MS * 1000000ULL &&
                 ++waits < 2 * (CT54_MS + CT54_WAIT_MS) / CT54_POLL_MS);
        (void)device_close(h);
        (void)mach_port_deallocate(mach_task_self(), h);
    }
    (void)mach_port_deallocate(mach_task_self(), clk);

    if (now == 0) {
        printf("cap_test: [54] WRONG — the capability clock could not be read "
               "while waiting for the deadline (#747)\n");
        return 0;
    }
    if (kr == KERN_SUCCESS && okr == KERN_SUCCESS && r1 == KERN_SUCCESS &&
        asked && r2 == KERN_NO_ACCESS) {
        printf("cap_test: [54] %s: a handle opened on a capability asked for "
               "with %u ms read before its deadline and was refused with "
               "KERN_NO_ACCESS within %llu ms after it (#747)\n", name,
               CT54_MS, (unsigned long long)((now - tok.expires) / 1000000ULL));
        return 1;
    }
    printf("cap_test: [54] WRONG — %s: a capability asked for with %u ms "
           "(%d), the open %d, a read before its deadline %d and the reads "
           "after it, for %llu ms, %d the last, where one must be refused with "
           "KERN_NO_ACCESS(%d) (#747)\n", name, CT54_MS, (int)kr, (int)okr,
           (int)r1, asked ? (unsigned long long)((now - tok.expires) / 1000000ULL)
           : 0ULL, asked ? (int)r2 : -1, (int)KERN_NO_ACCESS);
    return 0;
}

/*
 * #974: both tables' counts -- the revocations the kernel holds and how many
 * of them it will forget at their deadlines (trap 47), and the entries
 * cap_server's table holds and the ids it has handed out (cap_census).
 *
 * cap_server is asked first.  It hands the kernel a revocation before it
 * forgets the entry, so a kernel count taken after its answer holds the
 * revocation of every entry that answer no longer counts.  Taken before it, a
 * sweep can fall between the two: cap_server answers once the sweep has ended,
 * while the kernel has been read where the sweep had got to.  On i386 under
 * KVM, where every revocation is kept, [55] read the kernel's anywhere from 29
 * to 325 of the 342 it was to hold, with cap_server's table back, and said
 * WRONG in 8 boots of 9 (#974, 22/11).
 */
struct ct_census {
    natural_t kernel, dated, server, issued, watches, untold;
    natural_t family;			/* this task's family's watches (#1035) */
};

static kern_return_t
ct_census(struct ct_census *c)
{
    kern_return_t kr = mig_cap_census(cap_server_port(), &c->server,
                                      &c->issued, &c->watches, &c->untold,
                                      &c->family);

    if (kr == KERN_SUCCESS)
        kr = urmach_cap_census(&c->kernel, &c->dated);
    return kr;
}

/*
 * A line of [55] or [56], whole: libmach's printf keeps a line whole up to 256
 * bytes, and past that another task's output can land inside it (#802), where
 * ablate.sh, reading the raw log, misses its end -- as it missed a probe's
 * Expect after [56]'s WRONG was cut (#974, 22/11).  A longer line is said, as
 * a WRONG, as notify_forge_test's verdict() does (#981).
 *
 * ⚠️ The compiler's va_start, not sa_mach's: on i386 <stdarg.h> takes the
 * address of the last named parameter and steps past it, and GCC at -O3
 * copied `fmt' into ct_line()'s own frame first, so the arguments were read
 * from there -- every line of [55] and [56] came out as garbage, or cap_test
 * died reading through one, in 4 boots of 4 (#974, 22/11).  And twice the
 * console's 255 bytes, asked apart: libmach's vsnprintf() answers what it
 * wrote, never more than its buffer holds, so against the buffer's own size
 * no line would ever have been too long.
 */
static void ct_line(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

#define CT_LINE_MOST	255

static void
ct_line(const char *fmt, ...)
{
    char    line[2 * (CT_LINE_MOST + 1)];
    va_list ap;
    int     n;

    __builtin_va_start(ap, fmt);
    n = vsnprintf(line, sizeof line, fmt, ap);
    __builtin_va_end(ap);
    if (n < 0 || n > CT_LINE_MOST)
        printf("cap_test: a line of %d bytes or more, past the %d the console "
               "keeps whole, begins \"%.48s\" -- WRONG (#974)\n", n,
               CT_LINE_MOST, line);
    else
        printf("%s", line);
}

/* A count's change since `a', which may be a fall. */
#define CT_GREW(a, b)	((long)(b) - (long)(a))

/*
 * Test [55]: what a deadline revokes leaves both tables (#974).
 *
 * Every capability asked for with a lifetime is revoked when its deadline
 * comes (#747), and each one stayed in cap_server's table and in the kernel's
 * for as long as the system ran.  CT55_CAPS are asked for here with CT55_MS,
 * every fourth with a child derived from it, and both tables are read before,
 * once all are issued -- so that a census blind to them says so -- and after
 * the last deadline, again and again until both say what they must, or
 * CT55_WAIT_MS have passed (ct55_settled()).  Other tasks ask and revoke
 * meanwhile, which CT55_SLACK is for: a table that kept them is past it by
 * CT55_CAPS and more.
 *
 * 🔑 The kernel gives no entry to a revocation whose deadline has come, on a
 * clock that is never set (URMACH_CAP_CLOCK_NEVER_SET).  i386's can be set,
 * and keeps every one: there the kernel must have grown by all of them, and
 * that is what is asked, within the slack: a task that dies meanwhile takes
 * its own revocations out of the kernel's table (#1007).
 *
 * ⚠️ A first form of this arm waited until half of them had left, and passed
 * a boot in which cap_server's table still held 251 more than at the start --
 * those whose deadlines had not come yet, as its own sweeps said.  So it waits
 * for the last deadline, by the clock, and asks for all of them to be gone.  A
 * machine that took longer than their lifetime to ask for them all saw some
 * leave before it could count them present, and cannot say that the census
 * sees them -- only that they left.  Nor can one on which a derivation came to
 * cap_server after its parent's deadline, by the clock, and was refused as
 * expired, as it must be: on i386 under KVM, the first of them swept while the
 * last were still asked for, cap_server read the derivation from the 185th
 * after that one's deadline, and the arm said WRONG (#974, 22/11).  Such a
 * round asks whether they left, and the arm asks again with a lifetime four
 * times what asking for them all took at that round's pace, from twice
 * CT55_MS to CT55_MS_MOST: on a laptop on battery, i386 under KVM took 4 to
 * 4.7 s to ask for the 250, and an arm of one round said NOT ASKED in 3 boots
 * of 4.  A second round as slow is NOT ASKED.
 *
 * ⚠️ And it asked again only until cap_server's table was back, taking the
 * kernel's count with that answer.  A sweep begun before the last deadline
 * leaves the latest for the next one, and cap_server's table can be back
 * within the slack while some of them are still to be swept: where every
 * revocation is kept, the kernel's count is short of them until that sweep.
 * So both tables are asked until both say it.
 */
/*
 * Two hundred and fifty, with their sixty-three children, against a slack of
 * thirty-two: a table that kept them is ten times past it.  A thousand cost
 * five seconds a boot and nearly doubled its log, cap_server saying each one
 * asked for, derived and swept (#974, 22/11).
 */
#define CT55_CAPS	250u
#define CT55_MS		1000u
/* The longest lifetime a second round asks for: its wait is bounded by it. */
#define CT55_MS_MOST	20000u
#define CT55_ID		0x9740ULL
#define CT55_SLACK	32
#define CT55_POLL_MS	50u
#define CT55_WAIT_MS	30000u

/*
 * Whether both tables say, in `c', what they must once the last deadline has
 * passed: cap_server's is back within CT55_SLACK of `c0', and so is the
 * kernel's where a deadline's revocation is given no entry, while where the
 * clock can be set and every revocation is kept it has grown by all `put'.
 */
static int
ct55_settled(const struct ct_census *c0, const struct ct_census *c, long put)
{
    long kernel_grew = CT_GREW(c0->kernel, c->kernel);

    return CT_GREW(c0->server, c->server) <= CT55_SLACK &&
           (URMACH_CAP_CLOCK_NEVER_SET ? kernel_grew <= CT55_SLACK
                                       : kernel_grew >= put - CT55_SLACK);
}

/*
 * What one round of [55] asked for, and how long asking took: from before the
 * first request to after the last, by the capability clock.
 */
struct ct55_round {
    unsigned int asked, derived;
    uint64_t     took;
    int          late;	/* a derivation refused as expired, its parent's
                           deadline past by the clock */
};

/*
 * One round of [55], with capabilities of `ms': 1 if both tables said what
 * they must, 0 if not, said WRONG here; -1 if asking for them took past their
 * lifetime and they left, which is all such a round can say and its caller
 * says it.  A slow round waits for both tables as any round does, and says
 * WRONG if they keep them, since that half needs no capability counted
 * present -- as far as it put more in them than CT55_SLACK.  One cut short at
 * its first derivation put one, which a table keeping it holds within the
 * slack: only the next round can tell (#974, 22/11).
 */
static int
ct55_round(mach_port_t clk, unsigned int ms, struct ct55_round *r)
{
    struct ct_census c0, c1, c2;
    struct uros_cap  t, child;
    unsigned int     i, waits = 0;
    uint64_t         start, issued, last = 0, now = 0;
    long             put, present;
    kern_return_t    kr = KERN_SUCCESS, k1, k2 = KERN_SUCCESS;
    int              slow, settled;

    memset(r, 0, sizeof(*r));
    memset(&t, 0, sizeof(t));
    if (ct_census(&c0) != KERN_SUCCESS) {
        ct_line("cap_test: [55] WRONG — the census was not answered (#974)\n");
        return 0;
    }
    start = ct50_now(clk);
    for (i = 0; i < CT55_CAPS && kr == KERN_SUCCESS; i++) {
        memset(&t, 0, sizeof(t));
        kr = cap_request(RESOURCE_BLK_DEVICE, CT55_ID, CAP_OP_BLK_READ, ms,
                         &t);
        if (kr != KERN_SUCCESS)
            break;
        r->asked++;
        last = t.expires;
        if (i % 4 == 0) {
            memset(&child, 0, sizeof(child));
            kr = cap_derive(&t, CAP_OP_BLK_READ, 0, &child);
            if (kr == KERN_SUCCESS)
                r->derived++;
            else
                r->late = kr == CAP_ERR_EXPIRED;
        }
    }
    issued = ct50_now(clk);
    /* A derivation refused as expired, its parent's deadline past by the clock. */
    r->late = r->late && issued != 0 && issued >= t.expires;
    k1 = ct_census(&c1);
    put = (long)r->asked + (long)r->derived;
    if ((kr != KERN_SUCCESS && !r->late) || k1 != KERN_SUCCESS || start == 0 ||
        issued == 0) {
        ct_line("cap_test: [55] WRONG — %u of %u capabilities asked for with "
                "%u ms and %u children, then %d; the census %d, the clock %s "
                "(#974)\n", r->asked, CT55_CAPS, ms, r->derived, (int)kr,
                (int)k1, start != 0 && issued != 0 ? "read" : "not read");
        return 0;
    }
    r->took = issued - start;
    slow = r->late || r->took >= (uint64_t)ms * 1000000ULL;

    /* Past the last deadline, by its clock, and then until both tables say it. */
    do {
        (void)thread_switch(MACH_PORT_NULL, SWITCH_OPTION_WAIT, 20);
        now = ct50_now(clk);
    } while (now != 0 && now < last && ++waits < (ms + CT55_WAIT_MS) / 20);
    for (waits = 0; ; waits++) {
        k2 = ct_census(&c2);
        if (k2 != KERN_SUCCESS || ct55_settled(&c0, &c2, put) ||
            waits >= CT55_WAIT_MS / CT55_POLL_MS)
            break;
        (void)thread_switch(MACH_PORT_NULL, SWITCH_OPTION_WAIT, CT55_POLL_MS);
    }
    now = ct50_now(clk);
    settled = k2 == KERN_SUCCESS && ct55_settled(&c0, &c2, put);
    if (slow && settled)
        return -1;

    present = CT_GREW(c0.server, c1.server);
    if (settled && present >= put - CT55_SLACK) {
        ct_line("cap_test: [55] %u capabilities asked for with %u ms, in %llu "
                "ms, and %u children: cap_server's table went from %u to %u, "
                "and back to %u %llu ms after the last deadline (#974)\n",
                r->asked, ms, (unsigned long long)(r->took / 1000000ULL),
                r->derived, (unsigned)c0.server, (unsigned)c1.server,
                (unsigned)c2.server, (unsigned long long)(now > last
                ? (now - last) / 1000000ULL : 0));
        ct_line("cap_test: [55] the kernel's table went from %u to %u, %s "
                "(#974)\n", (unsigned)c0.kernel, (unsigned)c2.kernel,
                URMACH_CAP_CLOCK_NEVER_SET
                ? "a revocation that a deadline made given no entry"
                : "every revocation kept, since this clock can be set");
        return 1;
    }
    ct_line("cap_test: [55] WRONG — %u capabilities asked for with %u ms, in "
            "%llu ms, and %u children: cap_server's table went from %u to %u, "
            "and to %u %llu ms after the last deadline (#974)\n", r->asked, ms,
            (unsigned long long)(r->took / 1000000ULL), r->derived,
            (unsigned)c0.server, (unsigned)c1.server, (unsigned)c2.server,
            (unsigned long long)(now > last ? (now - last) / 1000000ULL : 0));
    ct_line("cap_test: [55] WRONG — the kernel's table went from %u to %u "
            "(%d), where cap_server's must have %scome back within %d, and the "
            "kernel's %s (#974)\n", (unsigned)c0.kernel, (unsigned)c2.kernel,
            (int)k2, slow ? "" : "held them all and then ", CT55_SLACK,
            URMACH_CAP_CLOCK_NEVER_SET ? "come back within it too"
            : "grown by every one, since this clock can be set");
    return 0;
}

static int
a_deadline_leaves_both_tables(void)
{
    struct ct55_round first, again;
    mach_port_t       host = mach_host_self(), clk = MACH_PORT_NULL;
    kern_return_t     kr;
    uint64_t          pace;
    unsigned int      ms;
    int               r;

    kr = host_get_clock_service(host, URMACH_CAP_CLOCK, &clk);
    (void)mach_port_deallocate(mach_task_self(), host);
    if (kr != KERN_SUCCESS) {
        ct_line("cap_test: [55] WRONG — the capability clock was not given "
                "(%d) (#974)\n", (int)kr);
        return 0;
    }
    r = ct55_round(clk, CT55_MS, &first);
    if (r < 0) {
        /* Four times what all of them would take at the first round's pace. */
        pace = first.took / 1000000ULL * CT55_CAPS /
               (first.asked != 0 ? first.asked : 1);
        ms = pace * 4 < 2ULL * CT55_MS ? 2 * CT55_MS
           : pace * 4 > CT55_MS_MOST ? CT55_MS_MOST : (unsigned int)(pace * 4);
        ct_line("cap_test: [55] asking for %u capabilities took %llu ms, past "
                "their lifetime of %u ms%s: asked again, with %u ms (#974)\n",
                first.asked, (unsigned long long)(first.took / 1000000ULL),
                CT55_MS, first.late ? ", a derivation read after its parent's "
                "deadline" : "", ms);
        r = ct55_round(clk, ms, &again);
        if (r < 0)
            ct_line("cap_test: [55] NOT ASKED — asking for %u capabilities took "
                    "%llu ms, past their lifetime of %u ms, and asked again "
                    "with %u ms, %llu ms%s: some left before they could be "
                    "counted present (#974)\n", first.asked,
                    (unsigned long long)(first.took / 1000000ULL), CT55_MS, ms,
                    (unsigned long long)(again.took / 1000000ULL),
                    again.late ? ", a derivation read after its parent's "
                    "deadline" : "");
    }
    (void)mach_port_deallocate(mach_task_self(), clk);
    return r != 0;
}

/*
 * Test [56]: a revocation made before the deadline is kept until it, and
 * forgotten after (#974).
 *
 * CT56_CAPS capabilities asked for with CT56_MS are revoked at once.  Until
 * their deadline only the kernel's revocation refuses them at the trap, so the
 * kernel must hold one for each whose deadline has not come when it is
 * counted, dated, and the trap and cap_server must refuse them as revoked --
 * cap_server having forgotten them already.  Once the deadline has passed, the
 * next revocation frees them: here that of one more capability, asked for
 * after it and revoked at once.  Then the kernel must hold none of them, and
 * that one, dated.  Others revoke meanwhile, which CT56_SLACK is for.  i386
 * keeps every revocation, and must have kept these.
 *
 * ⚠️ Others die meanwhile too, and a task's death takes its revocations out of
 * the kernel's table (#1007), which i386 was asked for all of these without a
 * slack: dma_reclaim_test, three arms longer since #1210, ended as this one
 * waited for the deadline, and the kernel held 62 more than at the start where
 * 64 were asked for, in every boot of i386's suite on OMEGA (29/12).
 *
 * ⚠️ And what others revoke that has no deadline stays for as long as they
 * live: 18 such, in the second that this arm waited in one boot of a merge test
 * (31/12), and it said WRONG of them.  A deadline takes the dated ones, so
 * those are what is counted past it, within the slack; and of the whole table
 * only that these are not in it still, by the half of them.
 *
 * ⚠️ Every revocation frees the entries whose deadlines have come, these
 * arm's own among them: a first form of this arm counted all CT56_CAPS when it
 * had asked for them with 300 ms, and in a boot under KVM that took longer the
 * kernel held 48, the rest freed by the revocations after them.  So what is
 * counted is the ones whose deadlines have not come, and a round that took
 * past half their lifetime to revoke them cannot ask the kernel to hold them,
 * where it frees them; i386 keeps every one, and can.  Nor can a round whose
 * verifications came after the last one's deadline, answered as expired, as
 * they must be.  Such a round asks the rest, and the arm asks again with a
 * lifetime four times what the round took, from twice CT56_MS to
 * CT56_MS_MOST; a second round as slow is NOT ASKED.  An arm of one round
 * said NOT ASKED on i386 under KVM on a laptop on battery, 2753 ms for the
 * 64, where nothing it asked there depended on the time (#974, 22/11).
 *
 * #1031: and the one more capability is the same: its revocation answered as
 * revoked with its own deadline past by the clock is a round too slow to ask,
 * not a WRONG.  On GitHub's runners at one processor under KVM, cap 424 was
 * swept 109 ms past its deadline, written just before its reply, in a job
 * whose runner held a clock_event window to 308 per mille (#720): the runner
 * held this task off its processor longer than the lifetime.
 *
 * ⚠️ Not the revocation a deadline makes, waited for by asking cap_verify:
 * the deadline is checked before the table, and past it cap_verify answers
 * CAP_ERR_EXPIRED whether the sweep has come or not.
 */
#define CT56_CAPS	64u
#define CT56_MS		1000u
/* The longest lifetime a second round asks for: its wait is bounded by it. */
#define CT56_MS_MOST	20000u
#define CT56_ID		0x9741ULL
#define CT56_SLACK	16

/*
 * What one round of [56] did, and how long asking, revoking and verifying
 * took, by the capability clock.
 */
struct ct56_round {
    unsigned int asked, revoked;
    long         due;	/* of them, deadlines not come when counted */
    uint64_t     took;
    int          swept;	/* a revocation answered as revoked, its deadline
                           past by the clock: the deadline's came first */
    int          late;	/* that, or a verification answered as expired,
                           the last one's deadline past by the clock */
    int          later_swept;	/* the one asked for past the deadline
                                   swept by its own before its revocation
                                   was answered (#1031) */
};

/*
 * One round of [56], with capabilities of `ms': 1 if all it asks held, 0 if
 * not, said WRONG here; -1 if it could not ask that the kernel held the ones
 * still due, where a revocation past its deadline is freed, because fewer
 * than half were -- or not the verifications, read after the last one's
 * deadline, nor all of its revocations, one of which came to cap_server after
 * that capability's deadline and found its sweep had revoked it -- and the
 * rest held, which its caller says.  The rest is asked of every round:
 * cap_server keeps none of them, and past their deadline the kernel holds
 * none, or on i386, whose clock can be set, all of them.  A revocation
 * answered as revoked before its deadline is WRONG: on i386 under KVM, 43
 * revoked, the 44th was swept 36 ms past its deadline while its holder's
 * revocation waited behind the console, and the arm said WRONG (#974, 22/11).
 */
static int
ct56_round(mach_port_t clk, unsigned int ms, struct ct56_round *r)
{
    struct uros_cap  t[CT56_CAPS], later;
    struct ct_census c0, c1, c2;
    kern_return_t    kr = KERN_SUCCESS, rkr = KERN_SUCCESS, trap = KERN_SUCCESS,
                     rpc = KERN_SUCCESS, k1, k2 = KERN_SUCCESS;
    unsigned int     i, waits = 0;
    uint64_t         start, counted, now = 0;
    long             kept, dated, left, left_dated, server;
    int              slow, ok;

    memset(r, 0, sizeof(*r));
    memset(t, 0, sizeof(t));
    if (ct_census(&c0) != KERN_SUCCESS) {
        ct_line("cap_test: [56] WRONG — the census was not answered (#974)\n");
        return 0;
    }
    start = ct50_now(clk);
    for (i = 0; i < CT56_CAPS; i++) {
        memset(&t[i], 0, sizeof(t[i]));
        kr = cap_request(RESOURCE_BLK_DEVICE, CT56_ID, CAP_OP_BLK_READ, ms,
                         &t[i]);
        if (kr != KERN_SUCCESS)
            break;
        r->asked++;
        rkr = cap_revoke(t[i].cap_id);
        if (rkr != KERN_SUCCESS)
            break;
        r->revoked++;
    }
    if (kr == KERN_SUCCESS && rkr == CAP_ERR_REVOKED) {
        now = ct50_now(clk);
        r->swept = now != 0 && now >= t[r->asked - 1].expires;
    }
    if (r->revoked > 0) {
        trap = urmach_cap_verify(&t[r->revoked - 1], cap_self(),
                                 RESOURCE_BLK_DEVICE, CAP_OP_BLK_READ,
                                 CT56_ID);
        rpc = cap_verify(&t[r->revoked - 1], cap_self(), RESOURCE_BLK_DEVICE,
                         CAP_OP_BLK_READ, CT56_ID);
    }
    counted = ct50_now(clk);
    k1 = ct_census(&c1);
    if (kr != KERN_SUCCESS || (rkr != KERN_SUCCESS && !r->swept) ||
        k1 != KERN_SUCCESS || start == 0 || counted == 0 || r->asked == 0) {
        ct_line("cap_test: [56] WRONG — %u of %u capabilities asked for with "
                "%u ms and revoked at once, then %d and %d; the census %d, the "
                "clock %s (#974)\n", r->revoked, CT56_CAPS, ms, (int)kr,
                (int)rkr, (int)k1, start != 0 && counted != 0 ? "read"
                : "not read");
        return 0;
    }
    r->took = counted - start;
    for (i = 0; i < r->revoked; i++)
        if (t[i].expires > counted)
            r->due++;
    r->late = r->swept ||
              (r->revoked > 0 &&
               (trap == CAP_ERR_EXPIRED || rpc == CAP_ERR_EXPIRED) &&
               counted >= t[r->revoked - 1].expires);
    slow = r->late || (URMACH_CAP_CLOCK_NEVER_SET &&
                       r->due < (long)r->revoked / 2);
    kept = CT_GREW(c0.kernel, c1.kernel);
    dated = CT_GREW(c0.dated, c1.dated);
    server = CT_GREW(c0.server, c1.server);

    /* Past their deadline, by its clock, and then one more revocation. */
    do {
        (void)thread_switch(MACH_PORT_NULL, SWITCH_OPTION_WAIT, 20);
        now = ct50_now(clk);
    } while (now != 0 && now < t[r->asked - 1].expires + 20000000ULL &&
             ++waits < (ms + 20000u) / 20);
    memset(&later, 0, sizeof(later));
    kr = cap_request(RESOURCE_BLK_DEVICE, CT56_ID, CAP_OP_BLK_READ, ms, &later);
    if (kr == KERN_SUCCESS)
        kr = cap_revoke(later.cap_id);
    /*
     * #1031: answered as revoked with its own deadline past by the clock: the
     * sweep came first, as for a round's revocation.  A runner that held this
     * task off its processor longer than the lifetime moves the clock past
     * it, and the waiter is right to revoke.  The round asks again.
     */
    if (kr == CAP_ERR_REVOKED) {
        uint64_t then = ct50_now(clk);

        if (then != 0 && then >= later.expires) {
            r->later_swept = r->late = 1;
            slow = 1;
            kr = KERN_SUCCESS;
        }
    }
    k2 = ct_census(&c2);
    left = CT_GREW(c0.kernel, c2.kernel);
    left_dated = CT_GREW(c0.dated, c2.dated);

    ok = now != 0 && kr == KERN_SUCCESS && k2 == KERN_SUCCESS
      && (r->late || (trap == CAP_ERR_REVOKED && rpc == CAP_ERR_REVOKED))
      && server <= CT56_SLACK
      && (URMACH_CAP_CLOCK_NEVER_SET
          ? (slow || (kept >= r->due - CT56_SLACK &&
                      dated >= r->due - CT56_SLACK))
            && left_dated <= CT56_SLACK
            && (left <= CT56_SLACK || left < (long)r->revoked / 2)
          : kept >= (long)r->revoked - CT56_SLACK &&
            left >= (long)r->revoked - CT56_SLACK);
    if (ok && slow)
        return -1;
    if (ok) {
        ct_line("cap_test: [56] %u capabilities asked for with %u ms and "
                "revoked at once, in %llu ms, were refused as revoked by the "
                "trap and by cap_server, which kept none of them (%+ld) "
                "(#974)\n", r->revoked, ms,
                (unsigned long long)(r->took / 1000000ULL), server);
        ct_line("cap_test: [56] the kernel held %+ld, %+ld dated, %ld of them "
                "still due; past their deadline, %s: %+ld (#974)\n", kept,
                dated, r->due,
                URMACH_CAP_CLOCK_NEVER_SET
                ? "the next revocation freed them"
                : "kept, since this clock can be set", left);
        return 1;
    }
    ct_line("cap_test: [56] WRONG — %u capabilities asked for with %u ms and "
            "revoked at once, in %llu ms, %ld still due: the trap %d and "
            "cap_server %d, where both must be CAP_ERR_REVOKED%s (#974)\n",
            r->revoked, ms, (unsigned long long)(r->took / 1000000ULL), r->due,
            (int)trap, (int)rpc,
            r->swept ? ", one swept by its deadline first"
            : r->late ? " unless read past the deadline" : "");
    ct_line("cap_test: [56] WRONG — cap_server's table %+ld; the kernel's "
            "%+ld, %+ld dated, and past the deadline %+ld, %+ld dated, where "
            "it must hold %s; the slack is %d (#974)\n", server, kept, dated,
            left, left_dated,
            !URMACH_CAP_CLOCK_NEVER_SET
            ? "all of them, then and after: this clock can be set"
            : slow ? "none past the deadline"
            : "the ones due, and none past the deadline", CT56_SLACK);
    if (kr != KERN_SUCCESS || k2 != KERN_SUCCESS)
        ct_line("cap_test: [56] WRONG — past the deadline one more capability "
                "asked for and revoked: %d, the census %d (#974)\n", (int)kr,
                (int)k2);
    return 0;
}

static int
a_revocation_is_kept_until_its_deadline(void)
{
    struct ct56_round first, again;
    mach_port_t       host = mach_host_self(), clk = MACH_PORT_NULL;
    kern_return_t     kr;
    uint64_t          pace;
    unsigned int      ms;
    int               r;

    kr = host_get_clock_service(host, URMACH_CAP_CLOCK, &clk);
    (void)mach_port_deallocate(mach_task_self(), host);
    if (kr != KERN_SUCCESS) {
        ct_line("cap_test: [56] WRONG — the capability clock was not given "
                "(%d) (#974)\n", (int)kr);
        return 0;
    }
    r = ct56_round(clk, CT56_MS, &first);
    if (r < 0) {
        /* Four times what all of them would take at the first round's pace. */
        pace = first.took / 1000000ULL * CT56_CAPS /
               (first.revoked != 0 ? first.revoked : 1);
        ms = pace * 4 < 2ULL * CT56_MS ? 2 * CT56_MS
           : pace * 4 > CT56_MS_MOST ? CT56_MS_MOST : (unsigned int)(pace * 4);
        ct_line("cap_test: [56] asking for %u capabilities and revoking them "
                "took %llu ms, and %ld of their deadlines of %u ms had not come "
                "when they were counted%s: asked again, with %u ms (#974)\n",
                first.revoked, (unsigned long long)(first.took / 1000000ULL),
                first.due, CT56_MS, first.swept ? ", one swept by its deadline "
                "before its revocation was read" : first.later_swept ? ", the "
                "late one swept first (#1031)" : first.late ? ", the "
                "verifications read past the last one's deadline" : "", ms);
        r = ct56_round(clk, ms, &again);
        if (r < 0)
            ct_line("cap_test: [56] NOT ASKED — asking for %u capabilities and "
                    "revoking them took %llu ms with lifetimes of "
                    "%u ms, and asked again with %u ms, %llu ms, %ld still "
                    "due%s (#974)\n", first.revoked,
                    (unsigned long long)(first.took / 1000000ULL), CT56_MS, ms,
                    (unsigned long long)(again.took / 1000000ULL), again.due,
                    again.swept ? ", one swept by its deadline before its "
                    "revocation was read" : again.later_swept ? ", the late one "
                    "swept first (#1031)" : again.late ? ", the "
                    "verifications read past the last one's deadline" : "");
    }
    (void)mach_port_deallocate(mach_task_self(), clk);
    return r != 0;
}

/*
 * Test [57]: a capability forgotten leaves its parent's list of children
 * (#974).
 *
 * A revoked tree is forgotten, and its links are in the tokens: a parent's
 * list of children runs through each child's next-sibling link, and a walk
 * ends at an id it cannot find.  Four children are derived from a parent here
 * -- newest first in its list, the fourth, the third, the second, the first --
 * and the fourth and the second are revoked: one that the parent's own link
 * names, and one that a sibling's does.  Then the parent is revoked, and the
 * first and the third must be refused with it, by the trap and by cap_server.
 * A forgotten child left in the list would end the cascade at itself.  And a
 * revocation of a forgotten id is answered CAP_ERR_REVOKED, and of an id never
 * issued CAP_ERR_INVALID_TOKEN.  With a lifetime the arm comes nowhere near,
 * an hour, so that the kernel's five revocations are dated, and go.
 */
#define CT57_ID		0x9742ULL
#define CT57_MS		3600000u

static int
a_forgotten_child_leaves_the_list(void)
{
    struct uros_cap parent, c[4];
    kern_return_t   kr, r4, r2, rp, again, never, v[4], w[4];
    unsigned int    i;
    int             ok;

    memset(&parent, 0, sizeof(parent));
    kr = cap_request(RESOURCE_BLK_DEVICE, CT57_ID, CAP_OP_BLK_READ, CT57_MS,
                     &parent);
    for (i = 0; i < 4 && kr == KERN_SUCCESS; i++) {
        memset(&c[i], 0, sizeof(c[i]));
        kr = cap_derive(&parent, CAP_OP_BLK_READ, 0, &c[i]);
    }
    if (kr != KERN_SUCCESS) {
        printf("cap_test: [57] WRONG — a parent and its four children were "
               "not issued: %d (#974)\n", (int)kr);
        return 0;
    }
    r4 = cap_revoke(c[3].cap_id);
    r2 = cap_revoke(c[1].cap_id);
    rp = cap_revoke(parent.cap_id);
    again = cap_revoke(c[1].cap_id);
    never = cap_revoke(~0ULL);
    for (i = 0; i < 4; i++) {
        v[i] = urmach_cap_verify(&c[i], cap_self(), RESOURCE_BLK_DEVICE,
                                 CAP_OP_BLK_READ, CT57_ID);
        w[i] = cap_verify(&c[i], cap_self(), RESOURCE_BLK_DEVICE,
                          CAP_OP_BLK_READ, CT57_ID);
    }
    ok = r4 == KERN_SUCCESS && r2 == KERN_SUCCESS && rp == KERN_SUCCESS
      && again == CAP_ERR_REVOKED && never == CAP_ERR_INVALID_TOKEN;
    for (i = 0; i < 4; i++)
        ok = ok && v[i] == CAP_ERR_REVOKED && w[i] == CAP_ERR_REVOKED;
    if (ok) {
        printf("cap_test: [57] of four children, the newest and the second "
               "revoked and forgotten, then their parent: the first and the "
               "third were refused with it by the trap and by cap_server; "
               "a forgotten id revoked again answered %d, one never issued "
               "%d (#974)\n", (int)again, (int)never);
        return 1;
    }
    printf("cap_test: [57] WRONG — four children, the fourth revoked (%d) and "
           "the second (%d), then their parent (%d): the first %d and %d, the "
           "third %d and %d by the trap and by cap_server, where all must be "
           "CAP_ERR_REVOKED(%d); the second revoked again %d, an id never "
           "issued %d (#974)\n", (int)r4, (int)r2, (int)rp, (int)v[0],
           (int)w[0], (int)v[2], (int)w[2], (int)CAP_ERR_REVOKED, (int)again,
           (int)never);
    return 0;
}

/*
 * Test [64]: a lifetime counts from when its asker has the capability (#1031).
 *
 * cap_server wrote a capability's deadline before its console line and
 * replied after it, and a line can hold its loop: under TCG on GitHub's
 * runners one held it 189 ms of a capability's 300, which [54] then found
 * expired, and one held it past a capability's 1000 ms, which cap_server's
 * own sweep revoked before its asker had it ([56], #1031).  So the deadline a
 * token carries, read against the clock it is written on as soon as the
 * token is had, must leave the whole lifetime, within CT64_SLACK_MS: the reply
 * and one reading of the clock.  [50] cannot see it: the deadline it reads
 * falls between its two readings whatever held the reply.
 *
 * #1062: judged on the round that waited least, the most left.  The asker
 * reads the clock when its thread next runs, and at one processor other tasks
 * can run between the reply and that reading: under TCG, ext2 and mount_test
 * did, and a round read 880 ms left, another 689 and, beside entry 55's -t
 * holding the processor 0.2 s at a time, 703.  A wait for the processor costs
 * some rounds; a deadline written before what held the reply costs every one
 * -- 1031-deadline-before-the-line leaves about 600 ms in each.  So the most
 * left must be the lifetime within the slack, no round more than the
 * lifetime, and the least is said, not judged.
 */
#define CT64_ID		0x1031ULL
#define CT64_MS		1000u
#define CT64_ROUNDS	8
#define CT64_SLACK_MS	100u

static int
a_lifetime_counts_from_the_reply(void)
{
    mach_port_t     host = mach_host_self(), clk = MACH_PORT_NULL;
    kern_return_t   kr;
    struct uros_cap t;
    uint64_t        now, left, least = 0, most = 0;
    int             i;

    kr = host_get_clock_service(host, URMACH_CAP_CLOCK, &clk);
    (void)mach_port_deallocate(mach_task_self(), host);
    if (kr != KERN_SUCCESS) {
        printf("cap_test: [64] WRONG — the capability clock could not be "
               "asked for: %d (#1031)\n", (int)kr);
        return 0;
    }
    for (i = 0; i < CT64_ROUNDS; i++) {
        memset(&t, 0, sizeof(t));
        kr = cap_request(RESOURCE_BLK_DEVICE, CT64_ID, CAP_OP_BLK_READ,
                         CT64_MS, &t);
        now = ct50_now(clk);
        if (kr != KERN_SUCCESS || now == 0) {
            printf("cap_test: [64] WRONG — round %d: the request answered "
                   "%d, and the clock %s (#1031)\n", i, (int)kr,
                   now != 0 ? "was read" : "could not be read");
            (void)mach_port_deallocate(mach_task_self(), clk);
            return 0;
        }
        left = t.expires > now ? t.expires - now : 0;
        if (i == 0 || left < least)
            least = left;
        if (i == 0 || left > most)
            most = left;
        (void)cap_revoke(t.cap_id);
    }
    (void)mach_port_deallocate(mach_task_self(), clk);
    if (most + (uint64_t)CT64_SLACK_MS * 1000000ULL <
        (uint64_t)CT64_MS * 1000000ULL ||
        most > (uint64_t)CT64_MS * 1000000ULL) {
        printf("cap_test: [64] WRONG — %d capabilities asked for with %u ms "
               "had %llu to %llu ms left when their asker had them, where "
               "the round that waited least must have its lifetime, within "
               "%u ms: the deadline was written before what held the reply "
               "(#1031)\n", CT64_ROUNDS, CT64_MS,
               (unsigned long long)(least / 1000000ULL),
               (unsigned long long)(most / 1000000ULL), CT64_SLACK_MS);
        return 0;
    }
    printf("cap_test: [64] %d capabilities asked for with %u ms had %llu to "
           "%llu ms left when their asker had them: a lifetime counts from "
           "the reply, the least left said and not judged (#1031, #1062)\n",
           CT64_ROUNDS, CT64_MS, (unsigned long long)(least / 1000000ULL),
           (unsigned long long)(most / 1000000ULL));
    return 1;
}

/*
 * ── A capability ends with its lender (#983) ──────────────────────────────
 *
 * When a task dies, cap_server revokes and forgets what was asked for on its
 * per-task port and what was lent to it: nobody may present the second, and
 * nobody revoke the first, once it is gone.  Each arm below makes tasks of its
 * own with task_create(), which never run -- a task's death is what is asked
 * about, not what it does -- and reads each capability's end two ways: the
 * trap's verify, which says whether the kernel was told of a revocation, and
 * cap_revoke(), which answers CAP_ERR_REVOKED for an id cap_server issued and
 * has forgotten, and for one it still holds either revokes it (this task's,
 * or one it lent) or refuses (CAP_ERR_UNAUTHORIZED, asked on another's port).
 * cap_test's family of slots says when cap_server has heard a death of a task
 * with a slot: a slot of a dead task is given back with the rest of it.
 *
 * Every capability asked for here has CT983_MS of lifetime, which no arm comes
 * near, so that what the kernel is told of is dated and goes (#974): an hour,
 * which no boot takes.  With a minute, one short of memory that paged all the
 * while found its first ones expired, half way through [58] (#975).
 */
#define CT983_MS	3600000u
#define CT983_WAIT	500		/* x 10 ms: a death's time */

/* A capability for block device `id', READ, asked for on `port', kept. */
static kern_return_t
ct983_ask(mach_port_t port, uint64_t id, struct uros_cap *out)
{
    char                   tok[CAP_TOKEN_MAX];
    mach_msg_type_number_t n = CAP_TOKEN_MAX;
    kern_return_t          kr;

    memset(out, 0, sizeof(*out));
    kr = mig_cap_acquire(port, RESOURCE_BLK_DEVICE, id, CAP_OP_BLK_READ,
                         CT983_MS, tok, &n);
    if (kr == KERN_SUCCESS && n != sizeof(*out))
        kr = CAP_ERR_INVALID_TOKEN;
    if (kr == KERN_SUCCESS)
        memcpy(out, tok, sizeof(*out));
    return kr;
}

/*
 * A port `task' receives on, made in its space: its name there in *name, and
 * a send right to it here in *send -- what cap_derive_for() names it by.
 */
static kern_return_t
ct983_port_in(mach_port_t task, mach_port_t *name, mach_port_t *send)
{
    mach_msg_type_name_t type = 0;
    kern_return_t        kr;

    *name = *send = MACH_PORT_NULL;
    kr = mach_port_allocate(task, MACH_PORT_RIGHT_RECEIVE, name);
    if (kr == KERN_SUCCESS)
        kr = mach_port_extract_right(task, *name, MACH_MSG_TYPE_MAKE_SEND,
                                     send, &type);
    return kr;
}

/*
 * A per-task port derived for `task' from this task's, granting block devices
 * READ, in *slot.  #1008: a task may be given more than one.
 */
static kern_return_t
ct983_slot(mach_port_t task, mach_port_t *slot)
{
    static uint64_t                  blob[64];
    static const cap_manifest_entry_t asks[] = {
        { RESOURCE_BLK_DEVICE, 0, CAP_MANIFEST_ANY_ID, CAP_OP_BLK_READ },
    };
    uint32_t len = manifest_make(blob, sizeof(blob), "cap_test_983", asks, 1,
                                 NULL, 0);

    *slot = MACH_PORT_NULL;
    return len == 0 ? KERN_RESOURCE_SHORTAGE
                    : cap_derive_child(mach_cap_port, task, blob, len, slot);
}

/*
 * A task made here, and its identity; with a per-task port derived for it
 * from this task's in *slot, granting block devices READ, when `slot' is not
 * NULL.
 */
static kern_return_t
ct983_task(mach_port_t *task, uint64_t *id, mach_port_t *slot)
{
    security_token_t       tok = { { 0, 0 } };
    mach_msg_type_number_t n = TASK_SECURITY_TOKEN_COUNT;
    kern_return_t          kr;

    *task = MACH_PORT_NULL;
    *id = 0;
    if (slot != NULL)
        *slot = MACH_PORT_NULL;
    kr = task_create(mach_task_self(), (ledger_port_array_t)0, 0, FALSE, task);
    if (kr == KERN_SUCCESS)
        kr = task_info(*task, TASK_SECURITY_TOKEN, (task_info_t)&tok, &n);
    if (kr == KERN_SUCCESS)
        *id = urmach_identity_of(tok);
    if (kr == KERN_SUCCESS && slot != NULL)
        kr = ct983_slot(*task, slot);
    return kr;
}

static void
ct983_end(mach_port_t *task)
{
    if (MACH_PORT_VALID(*task)) {
        (void)task_terminate(*task);
        (void)mach_port_deallocate(mach_task_self(), *task);
    }
    *task = MACH_PORT_NULL;
}

/*
 * The slots derived in this task's family, as cap_slots counts them: 0 before
 * the first, so -1 when not answered.
 */
static long
ct983_family(void)
{
    struct slots s;

    return slots_now(mach_cap_port, &s) == KERN_SUCCESS ? (long)s.family : -1;
}

/* Wait for this task's family to come back to `n': 1 when it does. */
static int
ct983_family_back(long n, unsigned int *waits)
{
    for (*waits = 0; *waits < CT983_WAIT; (*waits)++) {
        if (ct983_family() == n)
            return 1;
        (void)thread_switch(MACH_PORT_NULL, SWITCH_OPTION_WAIT, 10);
    }
    return 0;
}

/*
 * Test [58]: a task's death ends what was asked for on its port and what was
 * lent to it, and the kernel is told of the first alone (#983).
 *
 * CT58_TASKS tasks are made, each with a per-task port derived from this
 * task's.  On each one's port this task asks for CT58_ASKED capabilities --
 * its own, asked on the other's port -- and lends each one CT58_LENT children
 * of a capability of its own.  Then the tasks die, with this task still
 * holding their per-task ports, and cap_server must give their slots back,
 * and revoke and forget all of it:
 *
 *   - the capabilities asked on their ports, owned by this task, which lives:
 *     told to the kernel, the trap refusing them, and cap_revoke() finding
 *     them gone;
 *   - the ones lent to them, owned by tasks that are no more: forgotten
 *     without a word to the kernel, which would keep the revocation for
 *     nothing, nor to the subscribers, whose state for them ended with the
 *     dead tasks' ports.  So the trap still takes each one, as presented by
 *     its owner, an identity no task has any more and none will have again;
 *     cap_revoke() finds it gone, where a loan still held would be revoked by
 *     this task, its lender; and cap_census()'s count of revocations told to
 *     no subscriber grows by at least as many -- other tasks die meanwhile.
 *
 * This task's own capability is untouched, and cap_server's watches come back:
 * a watch kept would be a right and a request kept for each task that died.
 *
 * #1035: the watches are this task's family's, which only its own tasks make.
 * [58] read every watch cap_server keeps, allowing 3 for other tasks', and in
 * 2 of 32 boots of entries 37 and 49 under TCG on GitHub's runners (28/11)
 * other tests' tasks, made during [58] and alive at its census, held 4.  A
 * dead task's watch is the exact one its slot made, and the loans to it hang
 * on it as well (cap_derive_for()): it goes with the slot, in the same
 * notification, and once the slots are back none of the six may be left.
 * The family's other watches, an earlier arm's, can only go meanwhile, never
 * come, for this task makes them one arm at a time: the six are asked gone,
 * at least.
 *
 * ⚠️ Kept small: each revocation told is a line or two on the console, and
 * under char_server at one processor and TCG a burst of them overran the
 * kernel's log, with lines other tasks were waiting on in it (#762, #983).
 */
#define CT58_TASKS	6		/* under the family's bound of 16 */
#define CT58_ASKED	2
#define CT58_LENT	4
#define CT58_ID		0x9830ULL

static int
a_tasks_death_ends_what_was_asked_on_its_port_and_lent_to_it(void)
{
    static struct uros_cap asked[CT58_TASKS][CT58_ASKED];
    static struct uros_cap lent[CT58_TASKS][CT58_LENT];
    static uint64_t        who[CT58_TASKS];
    mach_port_t            task[CT58_TASKS], slot[CT58_TASKS];
    mach_port_t            name, send;
    struct uros_cap        mine;
    struct ct_census       c0, c1, c2;
    long                   f0;
    unsigned int           t, i, made = 0, waits = 0, heard;
    unsigned int           told = 0, kept = 0, mine_kept = 0;
    unsigned int           a_gone = 0, l_gone = 0, l_untold = 0;
    kern_return_t          kr, k0, k1 = KERN_FAILURE, k2 = KERN_FAILURE;
    long                   shrank, quiet, w_made, w_gone;
    int                    ok;

    memset(task, 0, sizeof(task));
    memset(slot, 0, sizeof(slot));
    f0 = ct983_family();
    k0 = ct_census(&c0);
    kr = cap_request(RESOURCE_BLK_DEVICE, CT58_ID, CAP_OP_BLK_READ, CT983_MS,
                     &mine);
    for (t = 0; t < CT58_TASKS && kr == KERN_SUCCESS; t++) {
        kr = ct983_task(&task[t], &who[t], &slot[t]);
        for (i = 0; i < CT58_ASKED && kr == KERN_SUCCESS; i++)
            kr = ct983_ask(slot[t], CT58_ID + 1 + t * CT58_ASKED + i,
                           &asked[t][i]);
        if (kr == KERN_SUCCESS)
            kr = ct983_port_in(task[t], &name, &send);
        for (i = 0; i < CT58_LENT && kr == KERN_SUCCESS; i++)
            kr = cap_derive_for(&mine, CAP_OP_BLK_READ, 0, send, &lent[t][i]);
        if (MACH_PORT_VALID(send))
            (void)mach_port_deallocate(mach_task_self(), send);
        if (kr == KERN_SUCCESS)
            made++;
    }
    if (kr == KERN_SUCCESS)
        k1 = ct_census(&c1);
    for (t = 0; t < CT58_TASKS; t++)
        ct983_end(&task[t]);
    if (kr != KERN_SUCCESS || k0 != KERN_SUCCESS || k1 != KERN_SUCCESS ||
        f0 < 0) {
        printf("cap_test: [58] WRONG — %u of %u tasks were made with their "
               "slots, capabilities and loans: %d; the census %d and %d, the "
               "family %ld (#983)\n", made, CT58_TASKS, (int)kr, (int)k0,
               (int)k1, f0);
        for (t = 0; t < CT58_TASKS; t++)
            if (MACH_PORT_VALID(slot[t]))
                (void)mach_port_deallocate(mach_task_self(), slot[t]);
        return 0;
    }

    heard = ct983_family_back(f0, &waits);
    k2 = ct_census(&c2);
    for (t = 0; t < CT58_TASKS; t++) {
        for (i = 0; i < CT58_ASKED; i++) {
            uint64_t id = asked[t][i].resource_id;

            if (urmach_cap_verify(&asked[t][i], cap_self(),
                                  RESOURCE_BLK_DEVICE, CAP_OP_BLK_READ, id) ==
                CAP_ERR_REVOKED)
                told++;
            if (cap_revoke(asked[t][i].cap_id) == CAP_ERR_REVOKED)
                a_gone++;
        }
        for (i = 0; i < CT58_LENT; i++) {
            if (urmach_cap_verify(&lent[t][i], who[t], RESOURCE_BLK_DEVICE,
                                  CAP_OP_BLK_READ, CT58_ID) == KERN_SUCCESS)
                l_untold++;
            kr = cap_revoke(lent[t][i].cap_id);
            if (kr == CAP_ERR_REVOKED)
                l_gone++;
            else
                kept++;
        }
        (void)mach_port_deallocate(mach_task_self(), slot[t]);
    }
    mine_kept = cap_verify(&mine, cap_self(), RESOURCE_BLK_DEVICE,
                           CAP_OP_BLK_READ, CT58_ID) == KERN_SUCCESS;
    (void)cap_revoke(mine.cap_id);

    shrank = k2 == KERN_SUCCESS ? CT_GREW(c2.server, c1.server) : 0;
    quiet = k2 == KERN_SUCCESS ? CT_GREW(c1.untold, c2.untold) : 0;
    w_made = (long)c1.family - (long)c0.family;
    w_gone = k2 == KERN_SUCCESS ? (long)c1.family - (long)c2.family : 0;
    ok = heard && k2 == KERN_SUCCESS && mine_kept &&
         told == CT58_TASKS * CT58_ASKED && a_gone == CT58_TASKS * CT58_ASKED &&
         l_untold == CT58_TASKS * CT58_LENT &&
         l_gone == CT58_TASKS * CT58_LENT &&
         quiet >= (long)(CT58_TASKS * CT58_LENT) &&
         shrank >= (long)(CT58_TASKS * (CT58_ASKED + CT58_LENT)) - CT55_SLACK &&
         w_gone >= (long)CT58_TASKS;
    if (ok) {
        printf("cap_test: [58] %u tasks died, each with %u capabilities asked "
               "on its port and %u lent to it: their slots came back after %u "
               "wait(s) of 10 ms, and all %u were revoked and forgotten "
               "(#983)\n", CT58_TASKS, CT58_ASKED, CT58_LENT, waits,
               CT58_TASKS * (CT58_ASKED + CT58_LENT));
        printf("cap_test: [58] the kernel was told of the %u this task owns, "
               "and not of the %u the dead owned: the trap takes those for "
               "identities no task has any more (#983)\n",
               told, l_untold);
        printf("cap_test: [58] and no subscriber was told of those: the count "
               "of revocations told to none grew by %ld (#983)\n", quiet);
        printf("cap_test: [58] this task's family's watches went %u, %u, %u: "
               "%ld made for the %u tasks, %ld gone with their deaths (#983, "
               "#1035)\n", (unsigned)c0.family, (unsigned)c1.family,
               (unsigned)c2.family, w_made, CT58_TASKS, w_gone);
        printf("cap_test: [58] cap_server's table went %u, %u, %u; this task's "
               "own capability kept (#983)\n", (unsigned)c0.server,
               (unsigned)c1.server, (unsigned)c2.server);
        return 1;
    }
    printf("cap_test: [58] WRONG — %u tasks died: slots back %s after %u "
           "wait(s); of %u asked on their ports %u refused by the trap and "
           "%u forgotten (#983)\n", CT58_TASKS, heard ? "yes" : "no", waits,
           CT58_TASKS * CT58_ASKED, told, a_gone);
    printf("cap_test: [58] WRONG — of %u lent to the tasks that died, %u "
           "still good in the trap, %u forgotten, %u still held (#983)\n",
           CT58_TASKS * CT58_LENT, l_untold, l_gone, kept);
    printf("cap_test: [58] WRONG — cap_server's table %u, %u, %u (census %d); "
           "this task's own capability %s (#983)\n", (unsigned)c0.server,
           (unsigned)c1.server, (unsigned)c2.server, (int)k2,
           mine_kept ? "kept" : "gone");
    printf("cap_test: [58] WRONG — this task's family's watches %u, %u, %u: "
           "%ld made for the %u tasks, %ld gone with their deaths, where all "
           "%u must be (#983, #1035)\n", (unsigned)c0.family,
           (unsigned)c1.family, (unsigned)c2.family, w_made, CT58_TASKS,
           w_gone, CT58_TASKS);
    printf("cap_test: [58] WRONG — revocations told to no subscriber grew by "
           "%ld, where the %u the dead owned are at least as many (#983)\n",
           quiet, CT58_TASKS * CT58_LENT);
    return 0;
}

/*
 * Test [59]: a task that gives its per-task port up and lives on keeps what
 * was asked for on it, until it dies (#983).
 *
 * A task is made with a per-task port, and this task asks for CT59_ASKED
 * capabilities on it and gives its send right up, the only one: cap_server
 * hears no senders, and gives the slot back.  The task lives, and so must the
 * capabilities -- a port given up is not a death -- verified by the trap and
 * by cap_server.  Then the task dies, and they must be refused, and forgotten.
 */
#define CT59_ASKED	4
#define CT59_ID		0x9930ULL

static int
a_task_that_gives_its_port_up_keeps_what_was_asked_until_it_dies(void)
{
    struct uros_cap  asked[CT59_ASKED];
    mach_port_t      task = MACH_PORT_NULL, slot = MACH_PORT_NULL;
    uint64_t         who = 0;
    long             f0, f1;
    unsigned int     i, waits = 0, died = 0, live_trap = 0, live_rpc = 0;
    unsigned int     dead_trap = 0, dead_rpc = 0, gone = 0;
    kern_return_t    kr;
    int              given_up, ok;

    f0 = ct983_family();
    kr = ct983_task(&task, &who, &slot);
    f1 = ct983_family();
    for (i = 0; i < CT59_ASKED && kr == KERN_SUCCESS; i++)
        kr = ct983_ask(slot, CT59_ID + i, &asked[i]);
    if (kr != KERN_SUCCESS || f0 < 0 || f1 != f0 + 1) {
        printf("cap_test: [59] WRONG — a task with a per-task port and %u "
               "capabilities asked on it: %d, the family %ld then %ld (#983)\n",
               CT59_ASKED, (int)kr, f0, f1);
        if (MACH_PORT_VALID(slot))
            (void)mach_port_deallocate(mach_task_self(), slot);
        ct983_end(&task);
        return 0;
    }

    (void)mach_port_deallocate(mach_task_self(), slot);
    given_up = ct983_family_back(f0, &waits);
    for (i = 0; i < CT59_ASKED; i++) {
        uint64_t id = asked[i].resource_id;

        if (urmach_cap_verify(&asked[i], cap_self(), RESOURCE_BLK_DEVICE,
                              CAP_OP_BLK_READ, id) == KERN_SUCCESS)
            live_trap++;
        if (cap_verify(&asked[i], cap_self(), RESOURCE_BLK_DEVICE,
                       CAP_OP_BLK_READ, id) == KERN_SUCCESS)
            live_rpc++;
    }

    ct983_end(&task);
    for (died = 0; died < CT983_WAIT; died++) {
        if (cap_verify(&asked[CT59_ASKED - 1], cap_self(), RESOURCE_BLK_DEVICE,
                       CAP_OP_BLK_READ, asked[CT59_ASKED - 1].resource_id) ==
            CAP_ERR_REVOKED)
            break;
        (void)thread_switch(MACH_PORT_NULL, SWITCH_OPTION_WAIT, 10);
    }
    for (i = 0; i < CT59_ASKED; i++) {
        uint64_t id = asked[i].resource_id;

        if (urmach_cap_verify(&asked[i], cap_self(), RESOURCE_BLK_DEVICE,
                              CAP_OP_BLK_READ, id) == CAP_ERR_REVOKED)
            dead_trap++;
        if (cap_verify(&asked[i], cap_self(), RESOURCE_BLK_DEVICE,
                       CAP_OP_BLK_READ, id) == CAP_ERR_REVOKED)
            dead_rpc++;
        if (cap_revoke(asked[i].cap_id) == CAP_ERR_REVOKED)
            gone++;
    }

    ok = given_up && live_trap == CT59_ASKED && live_rpc == CT59_ASKED &&
         dead_trap == CT59_ASKED && dead_rpc == CT59_ASKED &&
         gone == CT59_ASKED;
    if (ok) {
        printf("cap_test: [59] a task gave its per-task port up and lived on: "
               "its slot came back after %u wait(s) of 10 ms, and the %u "
               "capabilities asked on it were good, by the trap and by "
               "cap_server (#983)\n", waits, CT59_ASKED);
        printf("cap_test: [59] once it died, after %u wait(s) of 10 ms, all "
               "%u were refused by both and forgotten (#983)\n", died,
               CT59_ASKED);
        return 1;
    }
    printf("cap_test: [59] WRONG — a task gave its per-task port up: slot back "
           "%s after %u wait(s); of %u capabilities asked on it %u and %u good "
           "while it lived, by the trap and by cap_server (#983)\n",
           given_up ? "yes" : "no", waits, CT59_ASKED, live_trap, live_rpc);
    printf("cap_test: [59] WRONG — once it died, %u and %u of them refused by "
           "the trap and by cap_server, %u forgotten (#983)\n", dead_trap,
           dead_rpc, gone);
    return 0;
}

/*
 * Test [60]: a loan to a task with no slot ends with the port it was named
 * by, and with nothing else (#983).
 *
 * A task made with no per-task port has nothing cap_server can watch its death
 * by but the port cap_derive_for() named it by.  Two ports are made in it, and
 * a child of a capability of this task's lent through each.  The first port is
 * destroyed while the task lives: the first loan must end -- told to the
 * kernel, for its owner could still present it -- and the second must not,
 * since one port's death is not its task's.  Then the task dies, and the
 * second goes with its port: read by cap_server's verify, the kernel keeping
 * no revocation for an owner that has died (#1007, [63]).
 */
#define CT60_ID		0x9a30ULL

static int
a_loan_ends_with_the_port_its_borrower_was_named_by(void)
{
    struct uros_cap  mine, one, two;
    mach_port_t      task = MACH_PORT_NULL;
    mach_port_t      n1 = MACH_PORT_NULL, s1 = MACH_PORT_NULL;
    mach_port_t      n2 = MACH_PORT_NULL, s2 = MACH_PORT_NULL;
    uint64_t         who = 0;
    unsigned int     w1, w2;
    kern_return_t    kr, b1 = KERN_FAILURE, b2 = KERN_FAILURE;
    kern_return_t    a1 = KERN_FAILURE, a2 = KERN_FAILURE;
    kern_return_t    r1 = KERN_FAILURE, r2 = KERN_FAILURE;
    kern_return_t    m = KERN_FAILURE;
    int              ok;

    kr = ct983_task(&task, &who, NULL);
    if (kr == KERN_SUCCESS)
        kr = ct983_port_in(task, &n1, &s1);
    if (kr == KERN_SUCCESS)
        kr = ct983_port_in(task, &n2, &s2);
    if (kr == KERN_SUCCESS)
        kr = cap_request(RESOURCE_BLK_DEVICE, CT60_ID, CAP_OP_BLK_READ,
                         CT983_MS, &mine);
    if (kr == KERN_SUCCESS)
        kr = cap_derive_for(&mine, CAP_OP_BLK_READ, 0, s1, &one);
    if (kr == KERN_SUCCESS)
        kr = cap_derive_for(&mine, CAP_OP_BLK_READ, 0, s2, &two);
    if (MACH_PORT_VALID(s1))
        (void)mach_port_deallocate(mach_task_self(), s1);
    if (MACH_PORT_VALID(s2))
        (void)mach_port_deallocate(mach_task_self(), s2);
    if (kr != KERN_SUCCESS) {
        printf("cap_test: [60] WRONG — a task with no slot, two ports in it "
               "and a loan through each: %d (#983)\n", (int)kr);
        ct983_end(&task);
        return 0;
    }
    b1 = urmach_cap_verify(&one, who, RESOURCE_BLK_DEVICE, CAP_OP_BLK_READ,
                           CT60_ID);
    b2 = urmach_cap_verify(&two, who, RESOURCE_BLK_DEVICE, CAP_OP_BLK_READ,
                           CT60_ID);

    (void)mach_port_destroy(task, n1);
    for (w1 = 0; w1 < CT983_WAIT; w1++) {
        a1 = urmach_cap_verify(&one, who, RESOURCE_BLK_DEVICE,
                               CAP_OP_BLK_READ, CT60_ID);
        if (a1 == CAP_ERR_REVOKED)
            break;
        (void)thread_switch(MACH_PORT_NULL, SWITCH_OPTION_WAIT, 10);
    }
    a2 = urmach_cap_verify(&two, who, RESOURCE_BLK_DEVICE, CAP_OP_BLK_READ,
                           CT60_ID);
    r1 = cap_revoke(one.cap_id);

    ct983_end(&task);
    for (w2 = 0; w2 < CT983_WAIT; w2++) {
        r2 = cap_verify(&two, who, RESOURCE_BLK_DEVICE, CAP_OP_BLK_READ,
                        CT60_ID);
        if (r2 == CAP_ERR_REVOKED)
            break;
        (void)thread_switch(MACH_PORT_NULL, SWITCH_OPTION_WAIT, 10);
    }
    r2 = cap_revoke(two.cap_id);
    m = cap_verify(&mine, cap_self(), RESOURCE_BLK_DEVICE, CAP_OP_BLK_READ,
                   CT60_ID);
    (void)cap_revoke(mine.cap_id);

    ok = b1 == KERN_SUCCESS && b2 == KERN_SUCCESS && a1 == CAP_ERR_REVOKED &&
         a2 == KERN_SUCCESS && r1 == CAP_ERR_REVOKED && w2 < CT983_WAIT &&
         r2 == CAP_ERR_REVOKED && m == KERN_SUCCESS;
    if (ok) {
        printf("cap_test: [60] of two loans to a task with no slot, one "
               "through each of two ports in it: the first port destroyed "
               "while the task lived ended the first loan after %u wait(s) of "
               "10 ms, told to the kernel and forgotten (#983)\n", w1);
        printf("cap_test: [60] the second stayed good until the task died, "
               "and then went with its port after %u wait(s); the lender's "
               "own capability kept (#983)\n", w2);
        return 1;
    }
    printf("cap_test: [60] WRONG — two loans to a task with no slot, good "
           "before %d and %d; the first port destroyed: the first loan %d "
           "after %u wait(s) and %d revoked again, the second %d (#983)\n",
           (int)b1, (int)b2, (int)a1, w1, (int)r1, (int)a2);
    printf("cap_test: [60] WRONG — the task dead: the second loan revoked "
           "again %d after %u wait(s); the lender's own capability %d "
           "(#983)\n", (int)r2, w2, (int)m);
    return 0;
}

/*
 * Test [61]: a watch goes once nothing holds it, while its task lives (#983).
 *
 * A watch is given up when the last capability and slot that hold it let it
 * go, and not only when its task dies: else cap_server would keep a right and
 * a dead-name request for every task it ever issued to or lent through, for as
 * long as that task lived.  [58] cannot see it, for there the tasks die and
 * their watches go by their deaths.  Here they live:
 *
 *   - a task with no slot, CT61_PORTS ports in it, and a loan through each,
 *     each port watched apart; then this task, their lender, revokes the
 *     loans, and the watches must go;
 *   - CT61_SLOTS tasks given per-task ports with nothing asked on them; then
 *     the ports are given up, and the slots' watches must go with the slots.
 *
 * #1035: the watches are counted in this task's family, which only its own
 * tasks make watches in.  The family's other watches, an earlier arm's, can
 * only go meanwhile, never come, for this task makes them one arm at a time:
 * each set is asked gone whole.  Counted in every watch cap_server keeps,
 * other tasks' moved the count by one or two, and the arm asked for half of
 * each set, made and gone.
 */
#define CT61_PORTS	8		/* small: see [58] */
#define CT61_SLOTS	4		/* under the family's bound of 16 */
#define CT61_ID		0x9b30ULL

static int
a_watch_goes_when_nothing_holds_it(void)
{
    struct uros_cap  mine, loan[CT61_PORTS];
    mach_port_t      task = MACH_PORT_NULL, name, send;
    mach_port_t      other[CT61_SLOTS], slot[CT61_SLOTS];
    uint64_t         who = 0, id;
    struct ct_census c0, c1, c2, c3, c4;
    long             f0, made_w, gone_w, made_s, gone_s;
    unsigned int     i, made = 0, revoked = 0, slots = 0, waits = 0;
    kern_return_t    kr, k0, k1 = KERN_FAILURE, k2 = KERN_FAILURE;
    kern_return_t    k3 = KERN_FAILURE, k4 = KERN_FAILURE;
    int              given_up = 0, ok;

    memset(other, 0, sizeof(other));
    memset(slot, 0, sizeof(slot));
    k0 = ct_census(&c0);
    kr = ct983_task(&task, &who, NULL);
    if (kr == KERN_SUCCESS)
        kr = cap_request(RESOURCE_BLK_DEVICE, CT61_ID, CAP_OP_BLK_READ,
                         CT983_MS, &mine);
    for (i = 0; i < CT61_PORTS && kr == KERN_SUCCESS; i++) {
        kr = ct983_port_in(task, &name, &send);
        if (kr == KERN_SUCCESS)
            kr = cap_derive_for(&mine, CAP_OP_BLK_READ, 0, send, &loan[i]);
        if (MACH_PORT_VALID(send))
            (void)mach_port_deallocate(mach_task_self(), send);
        if (kr == KERN_SUCCESS)
            made++;
    }
    if (kr == KERN_SUCCESS)
        k1 = ct_census(&c1);
    for (i = 0; i < made; i++)
        if (cap_revoke(loan[i].cap_id) == KERN_SUCCESS)
            revoked++;
    if (kr == KERN_SUCCESS)
        k2 = ct_census(&c2);

    f0 = ct983_family();
    for (i = 0; i < CT61_SLOTS && kr == KERN_SUCCESS; i++) {
        kr = ct983_task(&other[i], &id, &slot[i]);
        if (kr == KERN_SUCCESS)
            slots++;
    }
    if (kr == KERN_SUCCESS)
        k3 = ct_census(&c3);
    for (i = 0; i < CT61_SLOTS; i++)
        if (MACH_PORT_VALID(slot[i]))
            (void)mach_port_deallocate(mach_task_self(), slot[i]);
    if (kr == KERN_SUCCESS && f0 >= 0)
        given_up = ct983_family_back(f0, &waits);
    if (kr == KERN_SUCCESS)
        k4 = ct_census(&c4);

    for (i = 0; i < CT61_SLOTS; i++)
        ct983_end(&other[i]);
    ct983_end(&task);
    (void)cap_revoke(mine.cap_id);

    if (kr != KERN_SUCCESS || k0 != KERN_SUCCESS || k1 != KERN_SUCCESS ||
        k2 != KERN_SUCCESS || k3 != KERN_SUCCESS || k4 != KERN_SUCCESS ||
        f0 < 0) {
        printf("cap_test: [61] WRONG — %u of %u loans and %u of %u tasks with "
               "slots were made: %d; the census %d %d %d %d %d, the family "
               "%ld (#983)\n", made, CT61_PORTS, slots, CT61_SLOTS, (int)kr,
               (int)k0, (int)k1, (int)k2, (int)k3, (int)k4, f0);
        return 0;
    }
    made_w = CT_GREW(c0.family, c1.family);
    gone_w = CT_GREW(c2.family, c1.family);
    made_s = CT_GREW(c2.family, c3.family);
    gone_s = CT_GREW(c4.family, c3.family);
    ok = revoked == CT61_PORTS && given_up &&
         gone_w >= CT61_PORTS && gone_s >= CT61_SLOTS;
    if (ok) {
        printf("cap_test: [61] %u loans to a living task, each through a port "
               "of its own: this task's family's watches %ld more, and %ld of "
               "them gone once this task, their lender, revoked the loans "
               "(#983, #1035)\n", CT61_PORTS, made_w, gone_w);
        printf("cap_test: [61] %u living tasks gave their empty per-task ports "
               "up: the family's watches %ld more, and %ld gone with the "
               "slots, back after %u wait(s) of 10 ms (#983, #1035)\n",
               CT61_SLOTS, made_s, gone_s, waits);
        return 1;
    }
    printf("cap_test: [61] WRONG — %u loans to a living task, %u revoked by "
           "this task: this task's family's watches %ld more, then %ld of "
           "them gone, where all %u must be (#983, #1035)\n", CT61_PORTS,
           revoked, made_w, gone_w, CT61_PORTS);
    printf("cap_test: [61] WRONG — %u living tasks gave their empty per-task "
           "ports up, slots back %s after %u wait(s): the family's watches "
           "%ld more, then %ld gone, where all %u must be (#983, #1035)\n",
           CT61_SLOTS, given_up ? "yes" : "no", waits, made_s, gone_s,
           CT61_SLOTS);
    return 0;
}

/*
 * Test [62]: a slot given a name another slot had is not taken for it (#1008).
 *
 * A capability asked for on a per-task port may be revoked through that port,
 * and the port may be given up while its task lives: the slot goes, and the
 * capability stays.  The kernel gives the port's name to another port later
 * -- a freed index is the first given out, a generation on, and after
 * CT62_WINDOW of them the name is the same -- and a later slot given it must
 * revoke nothing that was asked for on the first.
 *
 * So the arm makes that happen, reading cap_server's names with
 * cap_port_name().  In cap_server's space every request takes the first free
 * name for its reply and gives it back, and cap_derive_task() takes the second
 * for the new slot's port: the reply has the first, and the task's identity
 * port is one cap_server holds already, through another slot of the same task
 * kept for the purpose.  Once slot A is given back, its index is the first
 * free one, and each request moves its generation on by one.  The arm makes a
 * spacer slot, asks for as many names as bring the index to the generation
 * before A's, gives the spacer back -- its index now first, A's second -- and
 * asks for slot C, which is given A's index at A's generation: A's name.
 * Each spacer is asked to revoke the capability as well, and refused: a slot
 * made after A must not be A whatever its name, and a slot's number given
 * again would make it so.
 *
 * Other tasks' requests move the generation on too.  C's name says by how
 * much, and the arm goes round again with that many fewer, up to CT62_ROUNDS
 * times.  And one of theirs that holds two names at once leaves the free ones
 * in another order, so that A's index is no longer where it is looked for: the
 * arm begins again then, with a slot A of its own, up to CT62_TRIES times
 * (#1123).  It gave up at the first, and was not asked in 242 of a sweep's 649.
 */
#define CT62_ID		0x9c30ULL
#define CT62_ROUNDS	8
#define CT62_TRIES	10
#define CT62_PAUSE_MS	50		/* between two of them */
#define CT62_WINDOW	(1u << (MACH_PORT_GEN_BITS - MACH_PORT_GEN_SKIP))

static unsigned int
ct62_index(mach_port_t name)
{
    return (unsigned int)name >> MACH_PORT_GEN_BITS;
}

/* A name's generation, counted in steps of the kernel's. */
static unsigned int
ct62_gen(mach_port_t name)
{
    return ((unsigned int)name & ((1u << MACH_PORT_GEN_BITS) - 1u)) >>
           MACH_PORT_GEN_SKIP;
}

/* cap_server's name for `port', MACH_PORT_NULL when it does not answer. */
static mach_port_t
ct62_name(mach_port_t port)
{
    natural_t name = 0;

    return mig_cap_port_name(port, &name) == KERN_SUCCESS ? (mach_port_t)name
                                                          : MACH_PORT_NULL;
}

/* Give `*slot' up and wait for this task's family to come back to `n'. */
static int
ct62_give_up(mach_port_t *slot, long n, unsigned int *waits)
{
    *waits = 0;
    if (!MACH_PORT_VALID(*slot))
        return 1;
    (void)mach_port_deallocate(mach_task_self(), *slot);
    *slot = MACH_PORT_NULL;
    /* cap_server's no-senders first: a request before it takes the index. */
    (void)thread_switch(MACH_PORT_NULL, SWITCH_OPTION_WAIT, 20);
    return ct983_family_back(n, waits);
}

/* What a try that did not come to its question found, for the last line. */
struct ct62_missed {
    mach_port_t  na, nc;		/* A's name, and the last C's */
    unsigned int rounds, asks;
    int          lost;			/* A's index, or its generation */
};

/* 1 asked and as it should be, 0 WRONG, both said; -1 not asked. */
static int
ct62_try(unsigned int try, struct ct62_missed *missed)
{
    struct uros_cap  asked[2];
    mach_port_t      t1 = MACH_PORT_NULL, t2 = MACH_PORT_NULL;
    mach_port_t      a = MACH_PORT_NULL, kept = MACH_PORT_NULL;
    mach_port_t      spacer = MACH_PORT_NULL, c = MACH_PORT_NULL;
    mach_port_t      na = MACH_PORT_NULL, nc = MACH_PORT_NULL, ns;
    uint64_t         id1 = 0, id2 = 0;
    long             f0;
    unsigned int     i, done = 0, m, waits = 0, round, asks = 0;
    kern_return_t    kr, own = KERN_FAILURE, other = KERN_FAILURE;
    kern_return_t    still = KERN_FAILURE, by_spacer = CAP_ERR_UNAUTHORIZED;
    int              met = 0, lost = 0, given = -1;

    f0 = ct983_family();
    kr = ct983_task(&t1, &id1, &a);
    if (kr == KERN_SUCCESS)
        kr = ct983_task(&t2, &id2, &kept);
    if (kr == KERN_SUCCESS) {
        na = ct62_name(a);
        if (!MACH_PORT_VALID(na))
            kr = KERN_FAILURE;
    }
    for (i = 0; i < 2 && kr == KERN_SUCCESS; i++)
        kr = ct983_ask(a, CT62_ID + i, &asked[i]);
    if (kr == KERN_SUCCESS)
        own = mig_cap_revoke(a, asked[0].cap_id);
    if (kr == KERN_SUCCESS && own == KERN_SUCCESS && f0 >= 0)
        given = ct62_give_up(&a, f0 + 1, &waits);
    if (given != 1) {
        ct_line("cap_test: [62] WRONG — two tasks with slots, two capabilities "
                "asked for on the first's: %d, its own revocation %d, the "
                "family %ld, the first slot given back %s (#1008)\n", (int)kr,
                (int)own, f0, given < 0 ? "not tried" : "and not back");
        if (MACH_PORT_VALID(a))
            (void)mach_port_deallocate(mach_task_self(), a);
        if (MACH_PORT_VALID(kept))
            (void)mach_port_deallocate(mach_task_self(), kept);
        ct983_end(&t1);
        ct983_end(&t2);
        return 0;
    }
    /* A's index is the first free name now; the request that saw it took it. */
    done = 1;

    for (round = 1; round <= CT62_ROUNDS && !met && !lost; round++) {
        /*
         * The spacer takes the second free name; its request, ours and its
         * revocation take A's.
         */
        kr = ct983_slot(t2, &spacer);
        ns = kr == KERN_SUCCESS ? ct62_name(spacer) : MACH_PORT_NULL;
        if (kr != KERN_SUCCESS || !MACH_PORT_VALID(ns) ||
            ct62_index(ns) == ct62_index(na)) {
            lost = 1;
            break;
        }
        by_spacer = mig_cap_revoke(spacer, asked[1].cap_id);
        if (by_spacer != CAP_ERR_UNAUTHORIZED)
            break;
        done += 3;
        /* Up to the generation before A's, C's own taking the last step. */
        m = (CT62_WINDOW * 2 - done % CT62_WINDOW - 1) % CT62_WINDOW;
        /* One request each: MACH_PORT_VALID() reads its argument twice. */
        for (i = 0; i < m && !lost; i++) {
            ns = ct62_name(mach_cap_port);
            if (!MACH_PORT_VALID(ns))
                lost = 1;
        }
        asks += m;
        if (lost || !ct62_give_up(&spacer, f0 + 1, &waits)) {
            lost = 1;
            break;
        }
        kr = ct983_slot(t2, &c);
        nc = kr == KERN_SUCCESS ? ct62_name(c) : MACH_PORT_NULL;
        if (kr != KERN_SUCCESS || !MACH_PORT_VALID(nc) ||
            ct62_index(nc) != ct62_index(na)) {
            lost = 1;
            break;
        }
        if (nc == na) {
            met = 1;
            break;
        }
        /*
         * Off by what other requests took: C's generation says how many
         * steps the index has made since A, and giving C back costs one more.
         */
        done = (ct62_gen(nc) + CT62_WINDOW - ct62_gen(na)) % CT62_WINDOW;
        if (!ct62_give_up(&c, f0 + 1, &waits)) {
            lost = 1;
            break;
        }
        done += 1;
    }

    if (met) {
        other = mig_cap_revoke(c, asked[1].cap_id);
        still = urmach_cap_verify(&asked[1], cap_self(), RESOURCE_BLK_DEVICE,
                                  CAP_OP_BLK_READ, asked[1].resource_id);
    }
    if (MACH_PORT_VALID(spacer))
        (void)mach_port_deallocate(mach_task_self(), spacer);
    if (MACH_PORT_VALID(c))
        (void)mach_port_deallocate(mach_task_self(), c);
    (void)mach_port_deallocate(mach_task_self(), kept);
    ct983_end(&t1);
    ct983_end(&t2);

    if (by_spacer != CAP_ERR_UNAUTHORIZED) {
        ct_line("cap_test: [62] WRONG — a slot made after one given back, with "
                "another name, revoked what was asked for on the first in round "
                "%u: %d, where it must be CAP_ERR_UNAUTHORIZED(%d) (#1008)\n",
                round, (int)by_spacer, (int)CAP_ERR_UNAUTHORIZED);
        return 0;
    }
    if (!met) {
        missed->na = na;
        missed->nc = nc;
        missed->rounds = round > CT62_ROUNDS ? CT62_ROUNDS : round;
        missed->asks = asks;
        missed->lost = lost;
        return -1;
    }
    if (other == CAP_ERR_UNAUTHORIZED && still == KERN_SUCCESS) {
        ct_line("cap_test: [62] a slot given back, and a later one given its "
                "name 0x%x in round %u of try %u, after %u requests of ours: "
                "what was asked for on the first was refused to it and to %u "
                "slot(s) made between, %d, and stays good (#1008)\n",
                (unsigned)na, round, try, asks, round, (int)other);
        return 1;
    }
    ct_line("cap_test: [62] WRONG — a later slot given the name 0x%x of a slot "
            "given back revoked what was asked for on the first: %d, where it "
            "must be CAP_ERR_UNAUTHORIZED(%d), and the trap answers %d for it "
            "(#1008)\n", (unsigned)na, (int)other, (int)CAP_ERR_UNAUTHORIZED,
            (int)still);
    return 0;
}

static int
a_slot_given_a_name_another_had_is_not_taken_for_it(void)
{
    struct ct62_missed missed;
    unsigned int       try, waits;
    long               f0 = ct983_family();
    int                r = -1;

    for (try = 1; try <= CT62_TRIES && r < 0; try++) {
        if (try > 1) {
            /* The last try's slots go first: each asks after the family. */
            (void)ct983_family_back(f0, &waits);
            (void)thread_switch(MACH_PORT_NULL, SWITCH_OPTION_WAIT,
                                CT62_PAUSE_MS);
        }
        r = ct62_try(try, &missed);
    }
    if (r >= 0)
        return r;
    ct_line("cap_test: [62] NOT ASKED — in %u tries no later slot was given "
            "the name of the slot given back: the last, 0x%x, in %u round(s) "
            "and %u request(s) of ours, had 0x%x at the end, %s (#1008)\n",
            CT62_TRIES, (unsigned)missed.na, missed.rounds, missed.asks,
            (unsigned)missed.nc, missed.lost
            ? "other requests having moved cap_server's names"
            : "other requests moving its generation each round");
    return 1;
}

/*
 * Test [63]: the kernel forgets the revocations of what a dead task owned, and
 * makes none for it once it is dead (#1007).
 *
 * The kernel keeps the revocation of a token with no deadline for good, as
 * nothing else would refuse the token -- and that holds only while its owner
 * lives, a token being good for its owner alone.  Two tasks with no slot are
 * each lent CT63_LOANS children of a capability of this task's, with no
 * lifetime, through a port in each:
 *
 *   - the first task's loans are revoked by this task, their lender, while the
 *     task lives: the trap refuses each, told of it, and the kernel's count
 *     grows; then the task dies, and the trap must take each again, as
 *     presented by its owner, an identity no task has any more -- the entries
 *     forgotten -- and the count fall.  CT63_DATED more are lent to it with a
 *     lifetime, whose entries the kernel keeps in its list by deadline on a
 *     clock that is never set: that list must lose them too;
 *   - the second task dies holding its loans: cap_server revokes them on
 *     hearing its port die (#983) and tells the kernel, which must make no
 *     entry for an owner that has died -- the trap takes each, and the count
 *     does not grow.
 *
 * The count is of the entries with no deadline, the kernel's less its dated
 * ones: a revocation prunes the dated entries whose deadlines have come, and
 * the arms before leave some to come.  Other tasks' revocations move it
 * meanwhile, so half of each set must be seen in it; the trap's answers are
 * each loan's own.
 *
 * ⚠️ And so do their deaths: in one boot of a merge test (31/12) a task that
 * died between the first two counts took six of its own with it, and of these
 * eight the arm saw two.  So where the answers are right and a count is not, it
 * is all asked again, of two tasks more; what the kernel does not do is not
 * done the third time either.
 */
#define CT63_LOANS	8
#define CT63_DATED	4
#define CT63_ID		0x9d30ULL
#define CT63_ROUNDS	3
#define CT63_UNDATED(c)	((long)(c).kernel - (long)(c).dated)

/* How many of `n' loans the trap answers `want' for, presented by `who'. */
static unsigned int
ct63_trap(const struct uros_cap *loan, unsigned int n, uint64_t who,
          kern_return_t want)
{
    unsigned int i, k = 0;

    for (i = 0; i < n; i++)
        if (urmach_cap_verify(&loan[i], who, RESOURCE_BLK_DEVICE,
                              CAP_OP_BLK_READ, CT63_ID) == want)
            k++;
    return k;
}

/* 1, or 0, said WRONG here; -1 for a count alone, and this not the last. */
static int
ct63_round(int last)
{
    static struct uros_cap first[CT63_LOANS], second[CT63_LOANS];
    static struct uros_cap dated[CT63_DATED];
    struct uros_cap  mine;
    mach_port_t      t1 = MACH_PORT_NULL, t2 = MACH_PORT_NULL;
    mach_port_t      n1 = MACH_PORT_NULL, s1 = MACH_PORT_NULL;
    mach_port_t      n2 = MACH_PORT_NULL, s2 = MACH_PORT_NULL;
    uint64_t         id1 = 0, id2 = 0;
    struct ct_census c0, c1, c2, c3, c4;
    unsigned int     i, lent = 0, revoked = 0, waits = 0;
    unsigned int     good = 0, told = 0, again = 0, untold = 0;
    unsigned int     d_told = 0, d_again = 0;
    kern_return_t    kr, k0 = KERN_FAILURE, k1 = KERN_FAILURE;
    kern_return_t    k2 = KERN_FAILURE, k3 = KERN_FAILURE, k4 = KERN_FAILURE;
    kern_return_t    gone = KERN_FAILURE;
    long             grew, fell, after, d_fell;
    int              answers, counts;

    kr = cap_request(RESOURCE_BLK_DEVICE, CT63_ID, CAP_OP_BLK_READ, 0, &mine);
    if (kr == KERN_SUCCESS)
        kr = ct983_task(&t1, &id1, NULL);
    if (kr == KERN_SUCCESS)
        kr = ct983_task(&t2, &id2, NULL);
    if (kr == KERN_SUCCESS)
        kr = ct983_port_in(t1, &n1, &s1);
    if (kr == KERN_SUCCESS)
        kr = ct983_port_in(t2, &n2, &s2);
    for (i = 0; i < CT63_LOANS && kr == KERN_SUCCESS; i++) {
        kr = cap_derive_for(&mine, CAP_OP_BLK_READ, 0, s1, &first[i]);
        if (kr == KERN_SUCCESS)
            kr = cap_derive_for(&mine, CAP_OP_BLK_READ, 0, s2, &second[i]);
        if (kr == KERN_SUCCESS)
            lent++;
    }
    for (i = 0; i < CT63_DATED && kr == KERN_SUCCESS; i++)
        kr = cap_derive_for(&mine, CAP_OP_BLK_READ, CT983_MS, s1, &dated[i]);
    if (MACH_PORT_VALID(s1))
        (void)mach_port_deallocate(mach_task_self(), s1);
    if (MACH_PORT_VALID(s2))
        (void)mach_port_deallocate(mach_task_self(), s2);
    if (kr != KERN_SUCCESS) {
        ct_line("cap_test: [63] WRONG — two tasks with no slot, %u of %u loans "
                "to each with no lifetime: %d (#1007)\n", lent, CT63_LOANS,
                (int)kr);
        ct983_end(&t1);
        ct983_end(&t2);
        (void)cap_revoke(mine.cap_id);
        return 0;
    }

    /* The first: revoked while its task lives, then the task dies. */
    good = ct63_trap(first, CT63_LOANS, id1, KERN_SUCCESS);
    k0 = ct_census(&c0);
    for (i = 0; i < CT63_LOANS; i++)
        if (cap_revoke(first[i].cap_id) == KERN_SUCCESS)
            revoked++;
    for (i = 0; i < CT63_DATED; i++)
        if (cap_revoke(dated[i].cap_id) == KERN_SUCCESS)
            revoked++;
    k1 = ct_census(&c1);
    told = ct63_trap(first, CT63_LOANS, id1, CAP_ERR_REVOKED);
    d_told = ct63_trap(dated, CT63_DATED, id1, CAP_ERR_REVOKED);
    ct983_end(&t1);
    k2 = ct_census(&c2);
    again = ct63_trap(first, CT63_LOANS, id1, KERN_SUCCESS);
    d_again = ct63_trap(dated, CT63_DATED, id1, KERN_SUCCESS);

    /* The second: its task dies, and cap_server revokes its loans after. */
    k3 = ct_census(&c3);
    ct983_end(&t2);
    for (waits = 0; waits < CT983_WAIT; waits++) {
        gone = cap_verify(&second[CT63_LOANS - 1], id2, RESOURCE_BLK_DEVICE,
                          CAP_OP_BLK_READ, CT63_ID);
        if (gone == CAP_ERR_REVOKED)
            break;
        (void)thread_switch(MACH_PORT_NULL, SWITCH_OPTION_WAIT, 10);
    }
    k4 = ct_census(&c4);
    untold = ct63_trap(second, CT63_LOANS, id2, KERN_SUCCESS);
    (void)cap_revoke(mine.cap_id);

    if (k0 != KERN_SUCCESS || k1 != KERN_SUCCESS || k2 != KERN_SUCCESS ||
        k3 != KERN_SUCCESS || k4 != KERN_SUCCESS) {
        ct_line("cap_test: [63] WRONG — the census answered %d %d %d %d %d "
                "(#1007)\n", (int)k0, (int)k1, (int)k2, (int)k3, (int)k4);
        return 0;
    }
    grew   = CT63_UNDATED(c1) - CT63_UNDATED(c0);
    fell   = CT63_UNDATED(c1) - CT63_UNDATED(c2);
    d_fell = (long)c1.dated - (long)c2.dated;
    after  = CT63_UNDATED(c4) - CT63_UNDATED(c3);
    /*
     * Between c1 and c2 this task revokes nothing, so no deadline prunes the
     * list: what leaves it is what the death took.  On a clock that can be
     * set every entry is undated, and the dated loans fall with the others.
     */
    answers = good == CT63_LOANS && revoked == CT63_LOANS + CT63_DATED &&
              told == CT63_LOANS && d_told == CT63_DATED &&
              again == CT63_LOANS && d_again == CT63_DATED &&
              gone == CAP_ERR_REVOKED && untold == CT63_LOANS;
    counts = grew >= CT63_LOANS / 2 && fell >= CT63_LOANS / 2 &&
             (URMACH_CAP_CLOCK_NEVER_SET
              ? d_fell >= CT63_DATED / 2
              : fell >= (CT63_LOANS + CT63_DATED) / 2) &&
             after < CT63_LOANS / 2;
    if (answers && !counts && !last) {
        ct_line("cap_test: [63] asked again, the answers right and the counts "
                "not, which others move: undated %ld, %ld, %ld, dated %u, %u, "
                "and undated %ld, %ld (#1007)\n", CT63_UNDATED(c0),
                CT63_UNDATED(c1), CT63_UNDATED(c2), (unsigned)c1.dated,
                (unsigned)c2.dated, CT63_UNDATED(c3), CT63_UNDATED(c4));
        return -1;
    }
    if (answers && counts) {
        ct_line("cap_test: [63] %u loans with no lifetime, revoked while their "
                "task lived: refused by the trap, the kernel's undated entries "
                "%ld, %ld; the task dead, taken again and %ld (#1007)\n",
                CT63_LOANS, CT63_UNDATED(c0), CT63_UNDATED(c1),
                CT63_UNDATED(c2));
        ct_line("cap_test: [63] and %u with a lifetime, refused and then taken "
                "again the same way: the kernel's dated entries %u, %u at the "
                "death (#1007)\n", CT63_DATED, (unsigned)c1.dated,
                (unsigned)c2.dated);
        ct_line("cap_test: [63] %u more, their task dead first: revoked by "
                "cap_server after %u wait(s) of 10 ms, and given no entry, the "
                "trap taking each and the undated %ld, %ld (#1007)\n",
                CT63_LOANS, waits, CT63_UNDATED(c3), CT63_UNDATED(c4));
        return 1;
    }
    ct_line("cap_test: [63] WRONG — %u loans, %u good, %u revoked by this "
            "task, %u refused by the trap; undated entries %ld, %ld; their "
            "task dead, %u taken again and %ld (#1007)\n",
            CT63_LOANS, good, revoked, told, CT63_UNDATED(c0),
            CT63_UNDATED(c1), again, CT63_UNDATED(c2));
    ct_line("cap_test: [63] WRONG — %u with a lifetime: %u refused by the "
            "trap, %u taken again once their task died; dated entries %u, %u "
            "at the death (#1007)\n", CT63_DATED, d_told, d_again,
            (unsigned)c1.dated, (unsigned)c2.dated);
    ct_line("cap_test: [63] WRONG — %u more, their task dead first: cap_server "
            "%d after %u wait(s), the trap taking %u of them, where all must be "
            "given no entry; the undated %ld, %ld (#1007)\n", CT63_LOANS,
            (int)gone, waits, untold, CT63_UNDATED(c3), CT63_UNDATED(c4));
    return 0;
}

static int
the_kernel_forgets_what_a_dead_task_owned(void)
{
    int round, r = -1;

    for (round = 1; r < 0; round++)
        r = ct63_round(round == CT63_ROUNDS);
    return r;
}

/*
 * Test [41]: no task gives bootstrap a provisioning port (#743).
 *
 * cap_provision_task answers on one port, and bootstrap provisions through
 * whatever port it holds: a task that could give it one would write the
 * policy of every task bootstrap starts from then on.  Offered on this task's
 * own bootstrap port, which names it to bootstrap (#620), a port of this
 * task's must be refused with KERN_NO_ACCESS.
 *
 * By now cap_server has given its port, so the rule that takes one port only
 * would refuse this offer too -- with KERN_NAME_EXISTS, a different answer, so
 * that a refusal by that rule alone is not read as the rule this arm is about.
 */
static int
only_cap_server_gives_the_provisioning_port(void)
{
    mach_port_t   mine = MACH_PORT_NULL;
    kern_return_t kr;

    if (mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &mine)
            != KERN_SUCCESS) {
        printf("cap_test: [41] WRONG — no port to offer (#743)\n");
        return 0;
    }
    kr = bootstrap_cap_provisioner(bootstrap_port, mine);
    (void)mach_port_destroy(mach_task_self(), mine);

    if (kr == KERN_NO_ACCESS) {
        printf("cap_test: [41] a port of this task's, offered to bootstrap "
               "as the provisioning port on this task's own bootstrap port: "
               "refused with KERN_NO_ACCESS (#743)\n");
        return 1;
    }
    if (kr == KERN_NAME_EXISTS) {
        printf("cap_test: [41] WRONG — a port of this task's, offered to "
               "bootstrap as the provisioning port: refused with "
               "KERN_NAME_EXISTS, because cap_server gave one already — not "
               "with KERN_NO_ACCESS, because this task is not cap_server "
               "(#743)\n");
        return 0;
    }
    printf("cap_test: [41] WRONG — a port of this task's, offered to "
           "bootstrap as the provisioning port: %d, not KERN_NO_ACCESS(%d) "
           "(#743)\n", (int)kr, KERN_NO_ACCESS);
    return 0;
}

#define CT_EXEC_WAIT_MS 30000u  /* [42]: exec_server's name, and then "/" */

/*
 * #1153: whether "/" is mounted, waited for at most `limit_ms' milliseconds.
 * exec_server reads the programs [42] and [44] load from there, and with
 * nothing mounted it answers that they are not found: bootstrap starts this
 * task well before ext_server and waits for neither, and on a slow machine the
 * two arms came first, and said WRONG of it.
 *
 * Mounted is enough here.  exec_server's open of the program waits, as a stat
 * of "/" would, for ext_server's message loop to run and answer it.
 */
static int
root_is_mounted(unsigned int limit_ms)
{
    mach_port_t port = MACH_PORT_NULL;

    if (netname_wait_mount_for(name_server_port, "/", limit_ms, &port)
        != KERN_SUCCESS)
        return 0;
    (void)mach_port_deallocate(mach_task_self(), port);
    return 1;
}

static int rights_to(mach_port_t task, mach_port_t mine, mach_port_type_t need);
static kern_return_t the_task_receiving_on(mach_port_t host_priv,
                                           mach_port_t port, mach_port_t *out);

/*
 * Test [42]: a program this task execs gets what its file asks for, cut to
 * what its caller may hand on, and both slots come back when it ends (#743).
 *
 * /hello_exec's manifest asks for block devices READ|WRITE and DMA buffers,
 * and this task may hand on block devices READ alone.  The exec carries a
 * per-task port of the caller's, as libposix-uros's carries the caller's
 * own; here it is one derived from this task's for the purpose, so that a
 * copy exec_server kept of it would be seen.  exec_server derives the
 * program's port from it.  The program comes back suspended, and its
 * TASK_CAP_PORT must grant block devices READ and refuse WRITE and DMA
 * buffers with CAP_ERR_NOT_IN_MANIFEST.  It is ended before it runs, the
 * caller's port is given back, and the slots cap_slots reports must come back
 * to their count before, within two seconds: a copy of the caller's port kept
 * by exec_server would hold its slot for good.
 *
 * A copy of the program's port would hold nothing: the slot comes back and the
 * port goes with the program, whoever has a right to it (#983), and exec_server
 * would be left with a dead name for every program it has started.  So its
 * rights to that port are looked at while the program is there, as [44] looks
 * at its rights to a task (#1020).
 *
 * It runs last: bootstrap.conf starts exec_server well after this task, and
 * ext_server after that.  exec_server's name and then "/" are waited for, in
 * 30 s for both, and it is NOT ASKED when either does not come (#1153).
 *
 * ⚠️ A count and not a name, so another task taking a slot meanwhile would
 * read as one kept.  Today no other task derives one, and bootstrap makes
 * its own before any test starts.
 */
static int
an_execd_program_gets_what_its_caller_may_hand_on(mach_port_t host_priv)
{
    static char   argv_blob[] = "hello_exec\0";
    static char   envp_blob[] = "\0";
    static uint64_t pblob[64];
    static const cap_manifest_entry_t caller[] = {
        { RESOURCE_BLK_DEVICE, 0, CAP_MANIFEST_ANY_ID,
          CAP_OP_BLK_READ | CAP_OP_BLK_WRITE },
    };
    uint32_t      plen = manifest_make(pblob, sizeof(pblob),
                                       "cap_test_exec_caller", caller, 1,
                                       caller, 1);
    mach_port_t   exec_port = MACH_PORT_NULL, parent = MACH_PORT_NULL;
    mach_port_t   task = MACH_PORT_NULL, thread = MACH_PORT_NULL;
    mach_port_t   port = MACH_PORT_NULL, exec_task = MACH_PORT_NULL;
    natural_t     before = 0, after = 0, size = 0;
    struct slots  s = { 0 };
    struct ct_window w;
    long          waits, waited, rooted;
    int           rc = -1, kept = -1, ok;
    kern_return_t kr, rd = -1, wr = -1, dma = -1;

    /* #1009: the 30 s by the clock; the slots' patience, below, counted. */
    ct_window_start(&w, 100);
    if (netname_wait_for(name_server_port, "exec_server", CT_EXEC_WAIT_MS,
                         &exec_port) != KERN_SUCCESS) {
        printf("cap_test: [42] exec_server's name did not come in %u s "
               "— NOT ASKED (#743)\n", CT_EXEC_WAIT_MS / 1000);
        return 1;
    }
    waited = ct_window_ms(&w);
    if (!root_is_mounted(waited < CT_EXEC_WAIT_MS
                         ? CT_EXEC_WAIT_MS - (unsigned)waited : 0)) {
        printf("cap_test: [42] exec_server's name came after %ld ms, and "
               "\"/\", where /hello_exec is, not in the rest of the %u s — "
               "NOT ASKED (#1153)\n", waited, CT_EXEC_WAIT_MS / 1000);
        (void)mach_port_deallocate(mach_task_self(), exec_port);
        return 1;
    }
    rooted = ct_window_ms(&w) - waited;
    /* The census is read before the caller's port is derived. */
    if (plen == 0 || slots_now(mach_cap_port, &s) != KERN_SUCCESS ||
        cap_derive_child(mach_cap_port, mach_task_self(), pblob, plen,
                         &parent) != KERN_SUCCESS) {
        printf("cap_test: [42] WRONG — no slot count, or no caller's port "
               "derived for the exec (#743)\n");
        (void)mach_port_deallocate(mach_task_self(), exec_port);
        return 0;
    }
    before = s.in_use;
    size   = s.size;

    /* #926: the program's task is made here and lent to exec_server. */
    kr = task_create(mach_task_self(), NULL, 0, FALSE, &task);
    if (kr == KERN_SUCCESS)
        kr = exec_load(exec_port, task, parent,
                       (char *)"/hello_exec",
                       (pointer_t)argv_blob, sizeof(argv_blob),
                       (pointer_t)envp_blob, sizeof(envp_blob),
                       &thread, &rc);
    (void)mach_port_deallocate(mach_task_self(), parent);
    if (kr != KERN_SUCCESS || rc != EXEC_OK) {
        printf("cap_test: [42] WRONG — /hello_exec did not load: kr %d, "
               "result %d, and what it is given was not asked (#743)\n",
               (int)kr, rc);
        if (MACH_PORT_VALID(task)) {
            (void)task_terminate(task);
            (void)mach_port_deallocate(mach_task_self(), task);
        }
        (void)mach_port_deallocate(mach_task_self(), exec_port);
        return 0;
    }

    if (task_get_special_port(task, TASK_CAP_PORT, &port) == KERN_SUCCESS &&
        MACH_PORT_VALID(port)) {
        rd  = acquire_on(port, RESOURCE_BLK_DEVICE, 0x743, CAP_OP_BLK_READ);
        wr  = acquire_on(port, RESOURCE_BLK_DEVICE, 0x743, CAP_OP_BLK_WRITE);
        dma = acquire_on(port, RESOURCE_DMA_BUFFER, 0x743, 0x1);
        if (the_task_receiving_on(host_priv, exec_port, &exec_task)
            == KERN_SUCCESS) {
            kept = rights_to(exec_task, port, MACH_PORT_TYPE_SEND);
            (void)mach_port_deallocate(mach_task_self(), exec_task);
        }
        (void)mach_port_deallocate(mach_task_self(), port);
    }
    (void)mach_port_deallocate(mach_task_self(), exec_port);
    (void)task_terminate(task);
    (void)mach_port_deallocate(mach_task_self(), task);
    (void)mach_port_deallocate(mach_task_self(), thread);

    ct_window_start(&w, 10);
    for (;;) {
        waits = ct_window_ms(&w);
        if (slots_now(mach_cap_port, &s) != KERN_SUCCESS)
            after = before + 1;
        else
            after = s.in_use;
        if (after <= before || ct_window_spent(&w, 2000))	/* #1009 */
            break;
        ct_window_wait(&w);
    }

    ok = rd == KERN_SUCCESS && wr == CAP_ERR_NOT_IN_MANIFEST &&
         dma == CAP_ERR_NOT_IN_MANIFEST && kept == 0 && after <= before;
    /*
     * Each line within the console's 256 bytes (#802), and a failure says
     * which half failed: the line that said both was 260 bytes, and its
     * Expect ended three bytes short of the cut.
     */
    if (ok) {
        printf("cap_test: [42] /hello_exec, which asks for block devices "
               "READ|WRITE and DMA buffers, exec'd with a caller's port that "
               "may hand on block devices READ: its port granted READ and "
               "refused WRITE and DMA buffers (#743)\n");
        printf("cap_test: [42] once both ports were given back the slots "
               "were back to %u of %u after %ld ms; exec_server's name came "
               "after %ld ms, and \"/\" after %ld more (#743, #1153)\n",
               (unsigned)after, (unsigned)size, waits, waited, rooted);
    }
    if (rd != KERN_SUCCESS || wr != CAP_ERR_NOT_IN_MANIFEST ||
        dma != CAP_ERR_NOT_IN_MANIFEST)
        printf("cap_test: [42] WRONG — /hello_exec exec'd with a caller's "
               "port: block devices READ %d (want 0), WRITE %d and DMA "
               "buffers %d (want CAP_ERR_NOT_IN_MANIFEST %d) (#743)\n",
               (int)rd, (int)wr, (int)dma, CAP_ERR_NOT_IN_MANIFEST);
    if (kept > 0)
        printf("cap_test: [42] WRONG — once exec_load had answered, "
               "exec_server held %d send right(s) to the program's port "
               "(want 0) (#743, #1020)\n", kept);
    if (kept < 0)
        printf("cap_test: [42] WRONG — exec_server's rights to the program's "
               "port could not be looked at (#1020)\n");
    if (after > before)
        printf("cap_test: [42] WRONG — the slots were %u before the exec "
               "and %u after both ports were given back and %ld ms "
               "(#743)\n", (unsigned)before, (unsigned)after, waits);
    return ok;
}

/*
 * How many of `task''s names hold a send right to the port this task names
 * `mine' -- with `need' MACH_PORT_TYPE_RECEIVE, the receive right as well.
 * Each such right is copied out, compared and given back: a task holds one
 * name for all its rights to one port, so a copy that comes in under `mine'
 * is a right to it.  -1 when `task''s names cannot be read (#926).
 *
 * 🔴 COPIED, NEVER MADE.  A send right made from another task's receive right
 * and dropped again would end that port's senders as far as a no-senders
 * request can tell, and cap_server gives a per-task port's slot back on
 * exactly that (#743).  A copy adds a sender and takes it away.
 */
static int
rights_to(mach_port_t task, mach_port_t mine, mach_port_type_t need)
{
    mach_port_t            me = mach_task_self();
    mach_port_array_t      names = 0;
    mach_port_type_array_t types = 0;
    mach_msg_type_number_t nn = 0, nt = 0, i;
    int                    held = 0;

    if (mach_port_names(task, &names, &nn, &types, &nt) != KERN_SUCCESS)
        return -1;
    for (i = 0; i < nn && i < nt; i++) {
        mach_port_t          copy = MACH_PORT_NULL;
        mach_msg_type_name_t got = 0;

        if (!(types[i] & MACH_PORT_TYPE_SEND) || (types[i] & need) != need)
            continue;
        if (mach_port_extract_right(task, names[i], MACH_MSG_TYPE_COPY_SEND,
                                    &copy, &got) != KERN_SUCCESS)
            continue;
        if (copy == mine)
            held++;
        (void)mach_port_deallocate(me, copy);
    }
    (void)vm_deallocate(me, (vm_address_t)names, nn * sizeof(*names));
    (void)vm_deallocate(me, (vm_address_t)types, nt * sizeof(*types));
    return held;
}

/* How many of `task''s names are dead: rights to ports that have gone. */
static int
dead_names(mach_port_t task)
{
    mach_port_t            me = mach_task_self();
    mach_port_array_t      names = 0;
    mach_port_type_array_t types = 0;
    mach_msg_type_number_t nn = 0, nt = 0, i;
    int                    dead = 0;

    if (mach_port_names(task, &names, &nn, &types, &nt) != KERN_SUCCESS)
        return -1;
    for (i = 0; i < nt; i++)
        if (types[i] & MACH_PORT_TYPE_DEAD_NAME)
            dead++;
    (void)vm_deallocate(me, (vm_address_t)names, nn * sizeof(*names));
    (void)vm_deallocate(me, (vm_address_t)types, nt * sizeof(*types));
    return dead;
}

/*
 * The task that receives on the port this task names `port': the one among
 * the default processor set's tasks with a name holding both the receive
 * right and a send right to it (#926).  The tasks come through the
 * privileged host port bootstrap hands this task (#546).  A server that
 * inserts a send right under its receive right's name, as exec_server does
 * with its service port, is found; one that does not is not.
 */
static kern_return_t
the_task_receiving_on(mach_port_t host_priv, mach_port_t port,
                      mach_port_t *out)
{
    mach_port_t            me = mach_task_self();
    mach_port_t            host = mach_host_self();
    mach_port_t            name = MACH_PORT_NULL, pset = MACH_PORT_NULL;
    task_port_array_t      tasks = 0;
    mach_msg_type_number_t ntasks = 0, i;
    kern_return_t          kr;

    *out = MACH_PORT_NULL;
    kr = processor_set_default(host, &name);
    if (kr == KERN_SUCCESS)
        kr = host_processor_set_priv(host_priv, name, &pset);
    if (kr == KERN_SUCCESS)
        kr = processor_set_tasks(pset, &tasks, &ntasks);
    for (i = 0; kr == KERN_SUCCESS && i < ntasks; i++) {
        if (*out == MACH_PORT_NULL && tasks[i] != me &&
            rights_to(tasks[i], port, MACH_PORT_TYPE_RECEIVE) > 0)
            *out = tasks[i];
        else
            (void)mach_port_deallocate(me, tasks[i]);
    }
    if (tasks != 0)
        (void)vm_deallocate(me, (vm_address_t)tasks,
                            ntasks * sizeof(*tasks));
    if (MACH_PORT_VALID(pset))
        (void)mach_port_deallocate(me, pset);
    if (MACH_PORT_VALID(name))
        (void)mach_port_deallocate(me, name);
    (void)mach_port_deallocate(me, host);
    if (kr == KERN_SUCCESS && *out == MACH_PORT_NULL)
        kr = KERN_FAILURE;
    return kr;
}

/*
 * Test [44]: exec_server holds nothing of a spawn once it has answered (#926).
 *
 * A send right to a task port is the task: its memory, its threads and its
 * rights.  exec_server needs the task it loads into, for the length of the
 * call, and nothing of the task that asks; so once exec_load has answered it
 * must hold no send right to this task, to the program's task or to the
 * program's first thread.  It is lent the program's task, which this task
 * makes, and answers the thread moved (exec.defs).  Measured on the tree
 * before: one right to each of the three, and 26 dead names in its space
 * at this point of the boot, the ones earlier spawns had left.
 *
 * Nobody sees a task's rights but the holder of its task port, so the arm
 * takes exec_server's (the_task_receiving_on()) and copies out each of its
 * send rights in turn (rights_to()).  The program is loaded with no per-task
 * cap port, which keeps [42]'s slots out of it, and ended before it runs.
 * It runs after [42], which has waited for exec_server's name and for "/", so
 * it asks for both without waiting, and is NOT ASKED without either.
 */
static int
exec_server_holds_nothing_of_a_spawn(mach_port_t host_priv)
{
    static char   argv_blob[] = "hello_exec\0";
    static char   envp_blob[] = "\0";
    mach_port_t   me = mach_task_self();
    mach_port_t   exec_port = MACH_PORT_NULL, exec_task = MACH_PORT_NULL;
    mach_port_t   task = MACH_PORT_NULL, thread = MACH_PORT_NULL;
    int           rc = -1, spawner, prog, first, dead;
    kern_return_t kr;

    if (netname_look_up(name_server_port, "", (char *)"exec_server",
                        &exec_port) != KERN_SUCCESS) {
        printf("cap_test: [44] exec_server's name is not registered — NOT "
               "ASKED (#926)\n");
        return 1;
    }
    if (!root_is_mounted(0)) {
        printf("cap_test: [44] \"/\", where /hello_exec is, is not mounted — "
               "NOT ASKED (#1153)\n");
        (void)mach_port_deallocate(me, exec_port);
        return 1;
    }
    kr = the_task_receiving_on(host_priv, exec_port, &exec_task);
    if (kr != KERN_SUCCESS) {
        printf("cap_test: [44] WRONG — no task among the processor set's "
               "receives on exec_server's port (%d) (#926)\n", (int)kr);
        (void)mach_port_deallocate(me, exec_port);
        return 0;
    }

    kr = task_create(me, NULL, 0, FALSE, &task);
    if (kr == KERN_SUCCESS)
        kr = exec_load(exec_port, task, MACH_PORT_NULL,
                       (char *)"/hello_exec",
                       (pointer_t)argv_blob, sizeof(argv_blob),
                       (pointer_t)envp_blob, sizeof(envp_blob),
                       &thread, &rc);
    (void)mach_port_deallocate(me, exec_port);
    if (kr != KERN_SUCCESS || rc != EXEC_OK) {
        printf("cap_test: [44] WRONG — /hello_exec did not load: kr %d, "
               "result %d, and whose rights it has was not asked (#926)\n",
               (int)kr, rc);
        if (MACH_PORT_VALID(task)) {
            (void)task_terminate(task);
            (void)mach_port_deallocate(me, task);
        }
        (void)mach_port_deallocate(me, exec_task);
        return 0;
    }

    spawner = rights_to(exec_task, me, MACH_PORT_TYPE_SEND);
    prog    = rights_to(exec_task, task, MACH_PORT_TYPE_SEND);
    first   = rights_to(exec_task, thread, MACH_PORT_TYPE_SEND);
    dead    = dead_names(exec_task);
    (void)task_terminate(task);
    (void)mach_port_deallocate(me, task);
    (void)mach_port_deallocate(me, thread);
    (void)mach_port_deallocate(me, exec_task);

    if (spawner == 0 && prog == 0 && first == 0) {
        printf("cap_test: [44] once exec_load had answered, exec_server held "
               "no send right to the task that asked, to the program's task "
               "or to its first thread; %d dead name(s) in its space "
               "(#926)\n", dead);
        return 1;
    }
    printf("cap_test: [44] WRONG — once exec_load had answered, exec_server "
           "held send rights to the task that asked: %d, to the program's "
           "task: %d, to its first thread: %d (want 0, 0, 0); %d dead "
           "name(s) in its space (#926)\n", spawner, prog, first, dead);
    return 0;
}

/*
 * Test [45]: proc_server holds a registered process's reduced port, and that
 * port reaches nothing but what proc_server needs (#927).
 *
 * A process is registered by its reduced port (<mach/task_rights.h>,
 * URMACH_TASK_RIGHTS_PROCESS).  With it proc_server can end the process,
 * stop it and let it go on, read its counters and see it die, and nothing
 * else.  The arm makes a child with a page that holds a word, registers it
 * by that port, and asks:
 *
 *   - proc_server's send rights, copied out as [44] does exec_server's: none
 *     to the child's task port, one to its reduced port -- and still none to
 *     the task port after a registration by it has been tried;
 *   - the kernel, what the reduced port carries: the process set;
 *   - the word, through the task port (there) and the reduced one (refused);
 *   - the child's counters through the reduced port (granted);
 *   - the traps of task_info() and task_suspend(), asked directly with the
 *     reduced port (granted): when a trap refuses, libmach goes through
 *     MIG, which answers the same, so only the trap can say it refused;
 *   - a stop through an identity port, a reduced port with no rights
 *     (refused), and a process port made from an info-only port (refused:
 *     a right is taken away, never added);
 *   - a reduced port with a right no routine names (KERN_INVALID_VALUE);
 *   - a registration by the full task port (PROC_ERR_FULL_TASK).
 *
 * The child is then ended through the reduced port, which may.
 */
static int
proc_server_holds_only_a_reduced_port(mach_port_t host_priv)
{
    mach_port_t   me = mach_task_self();
    mach_port_t   host = MACH_PORT_NULL, proc = MACH_PORT_NULL;
    mach_port_t   proc_task = MACH_PORT_NULL, child = MACH_PORT_NULL;
    mach_port_t   pp = MACH_PORT_NULL, idp = MACH_PORT_NULL;
    mach_port_t   amp = MACH_PORT_NULL, odd = MACH_PORT_NULL;
    mach_port_t   infop = MACH_PORT_NULL;
    vm_address_t  page = 0;
    vm_offset_t   data = 0;
    mach_msg_type_number_t cnt = 0, icnt = TASK_BASIC_INFO_COUNT;
    struct task_basic_info info;
    natural_t     word = 0x927927, read_back = 0, rights = 0;
    proc_pid_t    pid = 0, fpid = 0;
    int           rc = -1, frc = -1;
    int           full_held = -1, reduced_held = -1, full_after = -1;
    struct ct_window w;
    int           ok;
    kern_return_t kr, kr_rights = -1, kr_full_read = -1, kr_read = -1;
    kern_return_t kr_info = -1, kr_idstop = -1, kr_amp = -1, kr_odd = -1;
    kern_return_t kr_end = -1, kr_trap_info = -1, kr_trap_stop = -1;
    mach_msg_type_number_t tcnt = TASK_BASIC_INFO_COUNT;

    /* #1009: the name's 30 s by the clock. */
    ct_window_start(&w, 100);
    for (;;) {
        if (netname_look_up(name_server_port, "", (char *)"proc_server",
                            &proc) == KERN_SUCCESS)
            break;
        if (ct_window_over(&w, 30000)) {
            printf("cap_test: [45] proc_server's name did not come in 30 s "
                   "— NOT ASKED (#927)\n");
            return 1;
        }
        ct_window_wait(&w);
    }

    kr = task_create(me, NULL, 0, FALSE, &child);
    if (kr == KERN_SUCCESS)
        kr = vm_allocate(child, &page, vm_page_size, TRUE);
    if (kr == KERN_SUCCESS)
        kr = vm_write(child, page, (vm_offset_t)&word, sizeof(word));
    if (kr == KERN_SUCCESS)
        kr = urmach_task_rights_port(child, URMACH_TASK_RIGHTS_PROCESS, &pp);
    if (kr == KERN_SUCCESS)
        kr = proc_register(proc, PROC_PID_INIT, pp, (char *)"cap_test_45", 0, 0,
                           &pid, &rc);
    if (kr != KERN_SUCCESS || rc != PROC_OK || pid == 0) {
        printf("cap_test: [45] WRONG — a child registered by its reduced "
               "port: kr %d, result %d, pid %u (#927)\n", (int)kr, rc,
               (unsigned)pid);
        if (MACH_PORT_VALID(pp))
            (void)mach_port_deallocate(me, pp);
        if (MACH_PORT_VALID(child)) {
            (void)task_terminate(child);
            (void)mach_port_deallocate(me, child);
        }
        (void)mach_port_deallocate(me, proc);
        return 0;
    }

    if (the_task_receiving_on(host_priv, proc, &proc_task) == KERN_SUCCESS) {
        full_held    = rights_to(proc_task, child, MACH_PORT_TYPE_SEND);
        reduced_held = rights_to(proc_task, pp, MACH_PORT_TYPE_SEND);
    }

    host = mach_host_self();
    kr_rights = urmach_task_port_rights(host, pp, &rights);

    kr_full_read = vm_read(child, page, sizeof(word), &data, &cnt);
    if (kr_full_read == KERN_SUCCESS) {
        if (cnt >= sizeof(word))
            read_back = *(natural_t *)data;
        (void)vm_deallocate(me, data, cnt);
    }
    kr_read = vm_read(pp, page, sizeof(word), &data, &cnt);
    if (kr_read == KERN_SUCCESS)
        (void)vm_deallocate(me, data, cnt);
    kr_info = task_info(pp, TASK_BASIC_INFO, (task_info_t)&info, &icnt);
    kr_trap_info = syscall_task_info(pp, TASK_BASIC_INFO, (task_info_t)&info,
                                     &tcnt);
    kr_trap_stop = syscall_task_suspend(pp);
    if (kr_trap_stop == KERN_SUCCESS)
        (void)task_resume(pp);

    if (urmach_task_rights_port(child, 0, &idp) == KERN_SUCCESS) {
        kr_idstop = task_suspend(idp);
        if (kr_idstop == KERN_SUCCESS)
            (void)task_resume(child);
    }
    if (urmach_task_rights_port(child, URMACH_TASK_RIGHT_INFO, &infop)
            == KERN_SUCCESS)
        kr_amp = urmach_task_rights_port(infop, URMACH_TASK_RIGHTS_PROCESS,
                                         &amp);
    kr_odd = urmach_task_rights_port(child, 0x80000000U, &odd);

    (void)proc_register(proc, PROC_PID_NONE, child, (char *)"cap_test_45f", 0, 0,
                        &fpid, &frc);
    if (MACH_PORT_VALID(proc_task))
        full_after = rights_to(proc_task, child, MACH_PORT_TYPE_SEND);

    kr_end = task_terminate(pp);

    ok = full_held == 0 && reduced_held == 1 && full_after == 0 &&
         kr_rights == KERN_SUCCESS && rights == URMACH_TASK_RIGHTS_PROCESS &&
         kr_full_read == KERN_SUCCESS && read_back == word &&
         kr_read != KERN_SUCCESS && kr_info == KERN_SUCCESS &&
         kr_trap_info == KERN_SUCCESS && kr_trap_stop == KERN_SUCCESS &&
         kr_idstop != KERN_SUCCESS && kr_amp != KERN_SUCCESS &&
         kr_odd == KERN_INVALID_VALUE && frc == PROC_ERR_FULL_TASK &&
         kr_end == KERN_SUCCESS;
    if (ok) {
        printf("cap_test: [45] proc_server held the registered child's "
               "reduced port and not its task port; the port carried 0x%x, "
               "read the child's counters, ended it, and was refused its "
               "memory (%d) (#927)\n", (unsigned)rights, (int)kr_read);
        printf("cap_test: [45] an identity port could not stop the child, an "
               "info-only port could not make a process port, a right no "
               "routine names was refused, and a registration by the task "
               "port with PROC_ERR_FULL_TASK (#927)\n");
        printf("cap_test: [45] the traps of task_info and task_suspend took "
               "the reduced port themselves (#927)\n");
    }
    /*
     * One line per check that failed, each short and its own: a long line is
     * cut by another thread's output (#757), and ablate.sh reads the raw log
     * line by line, so an Expect across the cut is never matched.  It was:
     * 927-reduced-port-reaches-memory under KVM, the defect said WRONG and the
     * run read NOT CAUGHT.
     */
    if (full_held != 0)
        printf("cap_test: [45] WRONG — proc_server held the child's task "
               "port: %d name(s) (#927)\n", full_held);
    if (reduced_held != 1)
        printf("cap_test: [45] WRONG — proc_server held the child's reduced "
               "port under %d name(s), not 1 (#927)\n", reduced_held);
    if (full_after != 0)
        printf("cap_test: [45] WRONG — proc_server kept a task port it was "
               "handed: %d name(s) (#927)\n", full_after);
    if (kr_rights != KERN_SUCCESS || rights != URMACH_TASK_RIGHTS_PROCESS)
        printf("cap_test: [45] WRONG — the reduced port carries 0x%x (%d), "
               "not 0x%x (#927)\n", (unsigned)rights, (int)kr_rights,
               URMACH_TASK_RIGHTS_PROCESS);
    if (kr_full_read != KERN_SUCCESS || read_back != word)
        printf("cap_test: [45] WRONG — the child's word through its task "
               "port: %d, 0x%x (#927)\n", (int)kr_full_read,
               (unsigned)read_back);
    if (kr_read == KERN_SUCCESS)
        printf("cap_test: [45] WRONG — the reduced port read the child's "
               "memory (#927)\n");
    if (kr_info != KERN_SUCCESS)
        printf("cap_test: [45] WRONG — task_info through the reduced port: "
               "%d (#927)\n", (int)kr_info);
    if (kr_trap_info != KERN_SUCCESS)
        printf("cap_test: [45] WRONG — task_info's trap refused the reduced "
               "port: %d (#927)\n", (int)kr_trap_info);
    if (kr_trap_stop != KERN_SUCCESS)
        printf("cap_test: [45] WRONG — task_suspend's trap refused the "
               "reduced port: %d (#927)\n", (int)kr_trap_stop);
    if (kr_idstop == KERN_SUCCESS)
        printf("cap_test: [45] WRONG — an identity port stopped the child "
               "(#927)\n");
    if (kr_amp == KERN_SUCCESS)
        printf("cap_test: [45] WRONG — an info-only port made a process port "
               "(#927)\n");
    if (kr_odd != KERN_INVALID_VALUE)
        printf("cap_test: [45] WRONG — a right no routine names: %d, not "
               "KERN_INVALID_VALUE (#927)\n", (int)kr_odd);
    if (frc != PROC_ERR_FULL_TASK)
        printf("cap_test: [45] WRONG — a registration by the task port "
               "answered %d, not PROC_ERR_FULL_TASK (#927)\n", frc);
    if (kr_end != KERN_SUCCESS)
        printf("cap_test: [45] WRONG — the reduced port did not end the "
               "child: %d (#927)\n", (int)kr_end);

    if (MACH_PORT_VALID(amp))
        (void)mach_port_deallocate(me, amp);
    if (MACH_PORT_VALID(odd))
        (void)mach_port_deallocate(me, odd);
    if (MACH_PORT_VALID(idp))
        (void)mach_port_deallocate(me, idp);
    if (MACH_PORT_VALID(infop))
        (void)mach_port_deallocate(me, infop);
    if (kr_end != KERN_SUCCESS)
        (void)task_terminate(child);
    (void)mach_port_deallocate(me, pp);
    (void)mach_port_deallocate(me, child);
    if (MACH_PORT_VALID(proc_task))
        (void)mach_port_deallocate(me, proc_task);
    (void)mach_port_deallocate(me, host);
    (void)mach_port_deallocate(me, proc);
    return ok;
}

/*
 * Test [66]: a child that has ended by the time proc_server asks the kernel
 * about it (#1199).
 *
 * proc_server learns of an end from a dead-name notification it asks for as it
 * registers the process.  With no sync that request was refused for a port
 * dead by then, and the pid stayed in the table as alive for good, with nobody
 * to end it and its parent waiting.  A child can go at two moments: before the
 * server has the message, which brings it no name then but MACH_PORT_DEAD, and
 * after, when the name it was given dies in its hands.  For the second a thread
 * registers the child and this one ends it once proc_server holds the right:
 * under 1199-widen-register-waits it is in the call until the name is dead, and
 * without it the word comes as any child's does.
 *
 * Both are killed children to whoever waits, 128 and SIGKILL, and each has a
 * pid of its own: the two that came as MACH_PORT_DEAD were one.
 *
 * And the names: proc_server had one reference to a process's port of its own,
 * and the notice brought another, and it gave back one.  It is asked how many
 * dead names it has before and after CT66_CHILDREN processes.
 */
#define CT66_CHILDREN   24
#define CT66_STEP_MS    20
#define CT66_LIMIT_MS   10000

struct ct66_call {
    mach_port_t   proc, port;
    char          *name;
    proc_pid_t    pid;
    int           rc;
    kern_return_t kr;
};

static void *
ct66_register(void *v)
{
    struct ct66_call *c = v;

    c->kr = proc_register(c->proc, PROC_PID_NONE, c->port, c->name, 0, 0,
                          &c->pid, &c->rc);
    return NULL;
}

/* A child that never runs, and its reduced port, as proc_server is given. */
static int
ct66_child(mach_port_t *child, mach_port_t *port)
{
    kern_return_t kr;

    *child = *port = MACH_PORT_NULL;
    kr = task_create(mach_task_self(), NULL, 0, FALSE, child);
    if (kr == KERN_SUCCESS)
        kr = urmach_task_rights_port(*child, URMACH_TASK_RIGHTS_PROCESS, port);
    if (kr != KERN_SUCCESS)
        printf("cap_test: [66] WRONG — a child to register: 0x%x (#1199)\n",
               (unsigned)kr);
    return kr == KERN_SUCCESS;
}

/* The child ended, and its port here a dead name: 0 if it did not become one. */
static int
ct66_end(mach_port_t child, mach_port_t port)
{
    mach_port_type_t type = 0;
    struct ct_window w;

    (void)task_terminate(child);
    (void)mach_port_deallocate(mach_task_self(), child);
    ct_window_start(&w, CT66_STEP_MS);
    while (mach_port_type(mach_task_self(), port, &type) == KERN_SUCCESS &&
           !(type & MACH_PORT_TYPE_DEAD_NAME)) {
        if (ct_window_spent(&w, CT66_LIMIT_MS))
            return 0;
        ct_window_wait(&w);
    }
    return 1;
}

/* proc_server's word that `pid' has ended, waited for 10 s: its code, or -1. */
static int
ct66_told(mach_port_t proc, proc_pid_t pid)
{
    mach_port_t     me = mach_task_self(), port = MACH_PORT_NULL;
    proc_exit_msg_t m;
    int             rc = -1, code = -1;

    if (mach_port_allocate(me, MACH_PORT_RIGHT_RECEIVE, &port) != KERN_SUCCESS)
        return -1;
    memset(&m, 0, sizeof(m));
    if (proc_subscribe_exit(proc, pid, port, &rc) == KERN_SUCCESS &&
        rc == PROC_OK &&
        mach_msg(&m.head, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof(m), port,
                 CT66_LIMIT_MS, MACH_PORT_NULL) == MACH_MSG_SUCCESS &&
        m.head.msgh_id == PROC_EXIT_MSGID && m.pid == pid)
        code = m.exit_code;
    (void)mach_port_destroy(me, port);
    return code;
}

/*
 * Test [67]: a signal to a process whose execve is asking for its pid (#1200).
 *
 * An execve makes a new task, asks proc_server to have the pid name it
 * (proc_exec_handoff), and starts it when that answers.  What proc_server takes
 * before that request goes to the old task, the one that the pid names yet.  A
 * kill ended it, and the pid went to the new task then, with nobody left to
 * start it: alive for good and its parent waiting, after a kill that had said
 * that it was done.  A stop suspended it, and the continue that came after
 * resumed the new task, which nobody had suspended: the old one never went on to
 * start it.  Here the calls are made in that order, for children that never run.
 */
struct ct67_child {
    mach_port_t task, port;
};

/* `c' takes `pid' over, as its execve asks: proc_server's answer, or -1. */
static int
ct67_handoff(mach_port_t proc, proc_pid_t pid, const struct ct67_child *c)
{
    static char name[] = "cap_test_67";
    int         rc = -1;

    return proc_exec_handoff(proc, pid, c->port, name, 0, 0, &rc)
           == KERN_SUCCESS ? rc : -1;
}

/* How many times `c' is suspended, or -1 when it has ended. */
static int
ct67_suspended(const struct ct67_child *c)
{
    struct task_basic_info info;
    mach_msg_type_number_t n = TASK_BASIC_INFO_COUNT;

    return task_info(c->task, TASK_BASIC_INFO, (task_info_t)&info, &n)
           == KERN_SUCCESS ? (int)info.suspend_count : -1;
}

static int
ct67_signal(mach_port_t proc, proc_pid_t pid, int signo)
{
    int rc = -1;

    return proc_kill(proc, pid, signo, &rc) == KERN_SUCCESS ? rc : -1;
}

static int
a_signal_reaches_a_process_in_its_execve(void)
{
    static char       name[] = "cap_test_67";
    /* a process and its image, an image too late, one for no pid; another. */
    enum { KILLED, IMAGE, LATE, NOBODY, STOPPED, NEXT, CHILDREN };
    struct ct67_child c[CHILDREN];
    struct ct66_call  reg[2];
    mach_port_t       me = mach_task_self(), proc = MACH_PORT_NULL;
    int               i, ok = 1, r[4], n[4], code;

    /* [45] has waited for the name. */
    if (netname_look_up(name_server_port, "", (char *)"proc_server",
                        &proc) != KERN_SUCCESS) {
        printf("cap_test: [67] no proc_server to ask — NOT ASKED (#1200)\n");
        return 1;
    }
    for (i = 0; i < CHILDREN; i++)
        if (!ct66_child(&c[i].task, &c[i].port))
            return 0;
    memset(reg, 0, sizeof(reg));
    for (i = 0; i < 2; i++) {
        reg[i].proc = proc;
        reg[i].port = c[i == 0 ? KILLED : STOPPED].port;
        reg[i].name = name;
        (void)ct66_register(&reg[i]);
        if (reg[i].kr != KERN_SUCCESS || reg[i].rc != PROC_OK ||
            reg[i].pid == 0) {
            printf("cap_test: [67] WRONG — a child to signal: 0x%x, %d "
                   "(#1200)\n", (unsigned)reg[i].kr, reg[i].rc);
            return 0;
        }
    }

    r[0] = ct67_signal(proc, reg[0].pid, PROC_SIGKILL);
    r[1] = ct67_handoff(proc, reg[0].pid, &c[IMAGE]);
    n[0] = ct67_suspended(&c[IMAGE]);
    if (n[0] >= 0)              /* nobody else would */
        (void)task_terminate(c[IMAGE].task);
    code = ct66_told(proc, reg[0].pid);
    if (r[0] != PROC_OK || r[1] != PROC_ERR_NOT_FOUND || n[0] != -1 ||
        code != 128 + PROC_SIGKILL) {
        printf("cap_test: [67] WRONG — killed (%d) as its execve asked for its "
               "pid (%d), a process's new image %s, and the process ended with "
               "%d (#1200)\n", r[0], r[1],
               n[0] < 0 ? "had ended" : "has the pid and nobody to start it",
               code);
        ok = 0;
    }

    /* The process's end has been taken by now, and its pid is nobody's. */
    r[0] = ct67_handoff(proc, reg[0].pid, &c[LATE]);
    r[1] = ct67_handoff(proc, PROC_PID_NONE, &c[NOBODY]);
    n[0] = ct67_suspended(&c[LATE]);
    n[1] = ct67_suspended(&c[NOBODY]);
    if (r[0] != PROC_ERR_NOT_FOUND || r[1] != PROC_ERR_NOT_FOUND ||
        n[0] != -1 || n[1] != 0) {
        printf("cap_test: [67] WRONG — an image for a process that was reaped "
               "(%d) %s, and one for no pid (%d) %s (#1200)\n", r[0],
               n[0] < 0 ? "had ended" : "is there for good", r[1],
               n[1] < 0 ? "had ended" : "was left");
        ok = 0;
    }

    r[0] = ct67_signal(proc, reg[1].pid, PROC_SIGSTOP);
    n[0] = ct67_suspended(&c[STOPPED]);
    r[1] = ct67_handoff(proc, reg[1].pid, &c[NEXT]);
    n[1] = ct67_suspended(&c[STOPPED]);
    n[2] = ct67_suspended(&c[NEXT]);
    r[2] = ct67_signal(proc, reg[1].pid, PROC_SIGCONT);
    n[3] = ct67_suspended(&c[NEXT]);
    r[3] = ct67_suspended(&c[STOPPED]);
    if (r[0] != PROC_OK || r[1] != PROC_OK || r[2] != PROC_OK || n[0] != 1 ||
        n[1] != 0 || n[2] != 1 || n[3] != 0 || r[3] != 0) {
        printf("cap_test: [67] WRONG — stopped (%d) as its execve asked for its "
               "pid (%d), a process was suspended %d times and then %d, and "
               "its new image %d; continued (%d), %d and %d (#1200)\n", r[0],
               r[1], n[0], n[1], n[2], r[2], r[3], n[3]);
        ok = 0;
    }
    (void)ct67_signal(proc, reg[1].pid, PROC_SIGKILL);
    code = ct66_told(proc, reg[1].pid);
    if (code != 128 + PROC_SIGKILL || ct67_suspended(&c[NEXT]) != -1) {
        printf("cap_test: [67] WRONG — a kill after the hand-off left the new "
               "image there, %d (#1200)\n", code);
        ok = 0;
    }

    for (i = 0; i < CHILDREN; i++) {
        (void)task_terminate(c[i].task);
        (void)mach_port_deallocate(me, c[i].task);
        (void)mach_port_deallocate(me, c[i].port);
    }
    (void)mach_port_deallocate(me, proc);
    if (ok)
        printf("cap_test: [67] a process killed as its execve asked for its pid "
               "was told as killed, and its new image ended; one that was "
               "stopped was continued as its new image (#1200)\n");
    return ok;
}

static int
proc_server_knows_a_child_that_has_ended(mach_port_t host_priv)
{
    static char      name[] = "cap_test_66", held_name[] = "cap_test_66_held";
    mach_port_t      me = mach_task_self();
    mach_port_t      proc = MACH_PORT_NULL, proc_task = MACH_PORT_NULL;
    mach_port_t      child, port;
    struct ct66_call c[3];
    struct ct_window w;
    pthread_t        th;
    int              code[3], before, after = -1, i, ok;

    /* [45] has waited for the name. */
    if (netname_look_up(name_server_port, "", (char *)"proc_server",
                        &proc) != KERN_SUCCESS ||
        the_task_receiving_on(host_priv, proc, &proc_task) != KERN_SUCCESS) {
        printf("cap_test: [66] no proc_server to ask — NOT ASKED (#1199)\n");
        return 1;
    }

    /* Two that had ended before proc_server was told of them. */
    for (i = 0; i < 2; i++) {
        memset(&c[i], 0, sizeof(c[i]));
        if (!ct66_child(&child, &port))
            return 0;
        if (!ct66_end(child, port)) {
            printf("cap_test: [66] WRONG — a child was ended and its port is "
                   "alive (#1199)\n");
            return 0;
        }
        c[i].proc = proc;
        c[i].port = port;
        c[i].name = name;
        (void)ct66_register(&c[i]);
        (void)mach_port_deallocate(me, port);
    }
    /* And one that ends with its registration in proc_server's hands. */
    memset(&c[2], 0, sizeof(c[2]));
    if (!ct66_child(&child, &port))
        return 0;
    c[2].proc = proc;
    c[2].port = port;
    c[2].name = held_name;
    if (pthread_create(&th, NULL, ct66_register, &c[2]) != 0) {
        printf("cap_test: [66] WRONG — no thread to register with (#1199)\n");
        return 0;
    }
    ct_window_start(&w, CT66_STEP_MS);
    while (rights_to(proc_task, port, MACH_PORT_TYPE_SEND) == 0 &&
           !ct_window_spent(&w, CT66_LIMIT_MS))
        ct_window_wait(&w);
    ok = ct66_end(child, port);
    (void)pthread_join(th, NULL);
    (void)mach_port_deallocate(me, port);

    for (i = 0; i < 3; i++) {
        code[i] = -1;
        if (c[i].kr == KERN_SUCCESS && c[i].rc == PROC_OK && c[i].pid != 0)
            code[i] = ct66_told(proc, c[i].pid);
        if (code[i] != 128 + PROC_SIGKILL) {
            printf("cap_test: [66] WRONG — a child that ended %s was given "
                   "pid %u (0x%x, %d), and its end %s (#1199)\n",
                   i < 2 ? "before proc_server had its registration" :
                           "as proc_server registered it",
                   (unsigned)c[i].pid, (unsigned)c[i].kr, c[i].rc,
                   code[i] < 0 ? "was not said in 10 s" : "was said wrong");
            ok = 0;
        }
    }
    if (ok && c[0].pid == c[1].pid) {
        printf("cap_test: [66] WRONG — two children have the one pid %u "
               "(#1199)\n", (unsigned)c[0].pid);
        ok = 0;
    }

    before = dead_names(proc_task);
    for (i = 0; ok && i < CT66_CHILDREN; i++) {
        memset(&c[0], 0, sizeof(c[0]));
        if (!ct66_child(&child, &port))
            return 0;
        c[0].proc = proc;
        c[0].port = port;
        c[0].name = name;
        (void)ct66_register(&c[0]);
        ok = ct66_end(child, port) && c[0].kr == KERN_SUCCESS &&
             c[0].rc == PROC_OK &&
             ct66_told(proc, c[0].pid) == 128 + PROC_SIGKILL;
        (void)mach_port_deallocate(me, port);
        if (!ok)
            printf("cap_test: [66] WRONG — child %d of %d: 0x%x, %d, pid %u, "
                   "or its end not said (#1199)\n", i, CT66_CHILDREN,
                   (unsigned)c[0].kr, c[0].rc, (unsigned)c[0].pid);
    }
    /* Others' processes end meanwhile, and have a name until it is taken. */
    ct_window_start(&w, CT66_STEP_MS);
    while (ok) {
        after = dead_names(proc_task);
        if (after - before < CT66_CHILDREN / 2)
            break;
        if (ct_window_spent(&w, CT66_LIMIT_MS)) {
            printf("cap_test: [66] WRONG — proc_server had %d dead names, and "
                   "%d after %d processes more (#1199)\n", before, after,
                   CT66_CHILDREN);
            ok = 0;
        }
        ct_window_wait(&w);
    }
    (void)mach_port_deallocate(me, proc_task);
    (void)mach_port_deallocate(me, proc);
    if (ok)
        printf("cap_test: [66] three children that ended before proc_server "
               "could ask of them were each told as killed, with a pid each; "
               "it had %d dead names before %d processes more and %d after "
               "(#1199)\n", before, CT66_CHILDREN, after);
    return ok;
}

/*
 * Test [68]: the children that a process leaves as it ends (#1171).
 *
 * Nobody but their parent waits for them, and from then on proc_server has them,
 * as PROC_PID_INIT: it frees one that has ended already, and each other as it
 * ends.  They kept their parent's pid, and an entry each for good once they had
 * ended, until the table was full and fork() was refused to everybody.
 *
 * A parent can also have ended by the time its child is registered, killed as it
 * asked for that.  Its pid is a zombie's then, or nobody's, and the child has
 * PROC_PID_INIT from the start.
 *
 * The processes are ports here, as sig_test's are: to proc_server one ends as
 * its port dies.  CT68_PARENTS of them, one after another, each leave a child,
 * and every second child has ended before its parent.
 */
#define CT68_PARENTS    1000
#define CT68_NO_PROCESS ((proc_pid_t)~0)    /* the parent of a pid that is gone */

struct ct68_process {
    mach_port_t port;
    proc_pid_t  pid;
};

/* Registers `p', with a port of its own, as a child of `parent': what
 * proc_server answers.  A full table is asked again, for the ends it has yet to
 * be told of. */
static int
ct68_start(mach_port_t proc, proc_pid_t parent, struct ct68_process *p)
{
    static char      name[] = "cap_test_68";
    mach_port_t      me = mach_task_self();
    struct ct_window w;
    int              rc = PROC_ERR_KERNEL;

    p->pid = 0;
    if (mach_port_allocate(me, MACH_PORT_RIGHT_RECEIVE, &p->port)
            != KERN_SUCCESS ||
        mach_port_insert_right(me, p->port, p->port, MACH_MSG_TYPE_MAKE_SEND)
            != KERN_SUCCESS)
        return rc;
    ct_window_start(&w, CT66_STEP_MS);
    while (proc_register(proc, parent, p->port, name, 0, 0, &p->pid, &rc)
               == KERN_SUCCESS && rc == PROC_ERR_NO_SLOT &&
           !ct_window_spent(&w, CT66_LIMIT_MS))
        ct_window_wait(&w);
    return rc;
}

static void
ct68_end(struct ct68_process *p)
{
    (void)mach_port_destroy(mach_task_self(), p->port);
}

static proc_pid_t
ct68_parent(mach_port_t proc, proc_pid_t pid)
{
    proc_pid_t ppid = 0;
    int        rc = PROC_ERR_KERNEL;

    if (proc_getppid(proc, pid, &ppid, &rc) == KERN_SUCCESS && rc == PROC_OK)
        return ppid;
    return rc == PROC_ERR_NOT_FOUND ? CT68_NO_PROCESS : PROC_PID_NONE;
}

/* The parent of `pid', once it is `want' or has had 10 s to be. */
static proc_pid_t
ct68_parent_in_time(mach_port_t proc, proc_pid_t pid, proc_pid_t want)
{
    struct ct_window w;
    proc_pid_t       ppid;

    ct_window_start(&w, CT66_STEP_MS);
    while ((ppid = ct68_parent(proc, pid)) != want &&
           !ct_window_spent(&w, CT66_LIMIT_MS))
        ct_window_wait(&w);
    return ppid;
}

static int
proc_server_has_the_children_a_process_leaves(void)
{
    mach_port_t         me = mach_task_self(), proc = MACH_PORT_NULL;
    struct ct68_process parent, child, late[2];
    struct ct66_call    ended;
    proc_pid_t          before, after, left;
    int                 i, r[2], ok = 1;

    /* [45] has waited for the name. */
    if (netname_look_up(name_server_port, "", (char *)"proc_server",
                        &proc) != KERN_SUCCESS) {
        printf("cap_test: [68] no proc_server to ask — NOT ASKED (#1171)\n");
        return 1;
    }

    r[0] = ct68_start(proc, PROC_PID_INIT, &parent);
    r[1] = ct68_start(proc, parent.pid, &child);
    before = ct68_parent(proc, child.pid);
    ct68_end(&parent);
    after = ct68_parent_in_time(proc, child.pid, PROC_PID_INIT);
    ct68_end(&child);
    left = ct68_parent_in_time(proc, child.pid, CT68_NO_PROCESS);
    if (r[0] != PROC_OK || r[1] != PROC_OK || before != parent.pid ||
        after != PROC_PID_INIT || left != CT68_NO_PROCESS) {
        printf("cap_test: [68] WRONG — a child (%d, %d) had %d as its parent, "
               "%u, and %d once that had ended; its own end %s (#1171)\n",
               r[0], r[1], (int)before, (unsigned)parent.pid, (int)after,
               left == CT68_NO_PROCESS ? "was taken" : "is there for good");
        ok = 0;
    }

    /* A process that has ended by its registration, and so by its child's. */
    memset(&ended, 0, sizeof(ended));
    ended.proc = proc;
    ended.name = (char *)"cap_test_68_ended";
    (void)mach_port_allocate(me, MACH_PORT_RIGHT_RECEIVE, &ended.port);
    (void)mach_port_insert_right(me, ended.port, ended.port,
                                 MACH_MSG_TYPE_MAKE_SEND);
    (void)mach_port_mod_refs(me, ended.port, MACH_PORT_RIGHT_RECEIVE, -1);
    (void)ct66_register(&ended);
    (void)mach_port_deallocate(me, ended.port);
    for (i = 0; i < 2; i++) {
        r[i] = ct68_start(proc, ended.pid, &late[i]);
        after = ct68_parent(proc, late[i].pid);
        ct68_end(&late[i]);
        left = ct68_parent_in_time(proc, late[i].pid, CT68_NO_PROCESS);
        if (ended.rc != PROC_OK || r[i] != PROC_OK || after != PROC_PID_INIT ||
            left != CT68_NO_PROCESS) {
            printf("cap_test: [68] WRONG — a child (%d, %d) registered by a "
                   "process that had ended%s has %d as its parent, and its end "
                   "%s (#1171)\n", ended.rc, r[i], i == 0 ? "" :
                   " and been waited for", (int)after,
                   left == CT68_NO_PROCESS ? "was taken" : "is there for good");
            ok = 0;
        }
        if (i == 0 && ct66_told(proc, ended.pid) != 128 + PROC_SIGKILL) {
            printf("cap_test: [68] WRONG — the end of the process that had "
                   "ended was not said (#1171)\n");
            ok = 0;
        }
    }

    for (i = 0; ok && i < CT68_PARENTS; i++) {
        r[0] = ct68_start(proc, PROC_PID_INIT, &parent);
        r[1] = r[0] == PROC_OK ? ct68_start(proc, parent.pid, &child) : r[0];
        if (r[1] != PROC_OK) {
            printf("cap_test: [68] WRONG — %d processes of %d left a child "
                   "each, and then one was refused, %d (#1171)\n", i,
                   CT68_PARENTS, r[1]);
            ok = 0;
            break;
        }
        ct68_end(i & 1 ? &child : &parent);
        ct68_end(i & 1 ? &parent : &child);
    }
    (void)mach_port_deallocate(me, proc);
    if (ok)
        printf("cap_test: [68] a child had proc_server as its parent once its "
               "own had ended, or from the start; %d processes left one each, "
               "and none is refused (#1171)\n", CT68_PARENTS);
    return ok;
}

/*
 * Test [47]: cap_server keeps a task's identity, and not the task (#938).
 *
 * cap_server kept the full port of every task it made a per-task port for --
 * the task's memory, its threads and its port rights -- to ask the kernel,
 * when a DMA buffer capability is asked for, whether the buffer is the
 * task's.  It now keeps the task's identity port, the reduced port with no
 * right (<mach/task_rights.h>), which libcap makes and hands over, and it
 * refuses any other.  The arm asks:
 *
 *   - cap_server's send rights, copied out as [44] does exec_server's: none
 *     to this task's full port, one to its identity port, the one bootstrap's
 *     libcap made when it provisioned this task;
 *   - a derivation handed a child's full task port, bypassing libcap:
 *     refused with CAP_ERR_TASK_NOT_IDENTITY;
 *   - the kernel's owner check, which is what cap_server asks it with: a DMA
 *     region this task allocates is this task's by its identity port, and
 *     not the child's by the child's.  [12] asks it through cap_server.
 */
static int
cap_server_keeps_identities(mach_port_t host_priv, mach_port_t device_port)
{
    static uint64_t blob[16];
    static const cap_manifest_entry_t rd[] = {
        { RESOURCE_BLK_DEVICE, 0, CAP_MANIFEST_ANY_ID, CAP_OP_BLK_READ },
    };
    uint32_t      len = manifest_make(blob, sizeof(blob), "cap_test_identity",
                                      rd, 1, NULL, 0);
    mach_port_t   me = mach_task_self();
    mach_port_t   cs_task = MACH_PORT_NULL, child = MACH_PORT_NULL;
    mach_port_t   my_id = MACH_PORT_NULL, child_id = MACH_PORT_NULL;
    mach_port_t   got = MACH_PORT_NULL;
    vm_address_t  kva = 0, uva = 0;
    vm_address_t *pa_list = NULL;
    mach_msg_type_number_t pa_cnt = 0;
    uint64_t      region = 0;
    int           full_held = -1, id_held = -1, ok, dma_asked;
    kern_return_t kr_full = -1, kr_mine = -1, kr_child = -1, kr_alloc;

    if (len == 0 ||
        task_create(me, (ledger_port_array_t)0, 0, FALSE, &child)
            != KERN_SUCCESS ||
        urmach_task_rights_port(me, URMACH_TASK_RIGHTS_IDENTITY, &my_id)
            != KERN_SUCCESS ||
        urmach_task_rights_port(child, URMACH_TASK_RIGHTS_IDENTITY,
                                &child_id) != KERN_SUCCESS) {
        printf("cap_test: [47] WRONG — no child, or no identity port for "
               "this task or the child (#938)\n");
        if (MACH_PORT_VALID(my_id))
            (void)mach_port_deallocate(me, my_id);
        if (MACH_PORT_VALID(child)) {
            (void)task_terminate(child);
            (void)mach_port_deallocate(me, child);
        }
        return 0;
    }

    if (the_task_receiving_on(host_priv, urmach_cap_server_port, &cs_task)
            == KERN_SUCCESS) {
        full_held = rights_to(cs_task, me, MACH_PORT_TYPE_SEND);
        id_held   = rights_to(cs_task, my_id, MACH_PORT_TYPE_SEND);
    }

    kr_full = mig_cap_derive_task(mach_cap_port, child, (const char *)blob,
                                  len, &got);
    if (kr_full == KERN_SUCCESS && MACH_PORT_VALID(got))
        (void)mach_port_deallocate(me, got);

    kr_alloc = device_dma_alloc_sg(device_port, DEVICE_DMA_NO_BDF, 1, me,
                                   &kva, &uva, &pa_list, &pa_cnt, &region);
    dma_asked = kr_alloc == KERN_SUCCESS && pa_cnt == 1;
    if (dma_asked) {
        kr_mine  = urmach_dma_region_owner(region, my_id);
        kr_child = urmach_dma_region_owner(region, child_id);
    }
    if (kr_alloc == KERN_SUCCESS)
        (void)device_dma_free(device_port, DEVICE_DMA_NO_BDF, kva, 4096);
    if (pa_list != NULL)
        (void)vm_deallocate(me, (vm_address_t)pa_list,
                            pa_cnt * sizeof(vm_address_t));

    ok = full_held == 0 && id_held == 1 &&
         kr_full == CAP_ERR_TASK_NOT_IDENTITY &&
         (!dma_asked || (kr_mine == KERN_SUCCESS && kr_child == KERN_NO_ACCESS));
    /* One line per check, each within the console's 256 bytes (#802). */
    if (ok) {
        printf("cap_test: [47] cap_server held this task's identity port and "
               "not its task port, and refused a child's task port with "
               "CAP_ERR_TASK_NOT_IDENTITY (#938)\n");
        if (dma_asked)
            printf("cap_test: [47] a DMA region this task allocated was its "
                   "own by its identity port, and not the child's by the "
                   "child's (%d) (#938)\n", (int)kr_child);
        else
            printf("cap_test: [47] the owner check NOT ASKED: no "
                   "scatter-gather page (kr=%d) (#938)\n", (int)kr_alloc);
    }
    if (full_held != 0)
        printf("cap_test: [47] WRONG — cap_server held this task's task "
               "port: %d name(s) (#938)\n", full_held);
    if (id_held != 1)
        printf("cap_test: [47] WRONG — cap_server held this task's identity "
               "port under %d name(s), not 1 (#938)\n", id_held);
    if (kr_full != CAP_ERR_TASK_NOT_IDENTITY)
        printf("cap_test: [47] WRONG — a derivation handed a child's task "
               "port answered %d, not CAP_ERR_TASK_NOT_IDENTITY (#938)\n",
               (int)kr_full);
    if (dma_asked && kr_mine != KERN_SUCCESS)
        printf("cap_test: [47] WRONG — this task's own DMA region was not its "
               "own by its identity port: %d (#938)\n", (int)kr_mine);
    if (dma_asked && kr_child != KERN_NO_ACCESS)
        printf("cap_test: [47] WRONG — this task's DMA region answered %d for "
               "the child's identity port, not KERN_NO_ACCESS (#938)\n",
               (int)kr_child);

    (void)mach_port_deallocate(me, child_id);
    (void)mach_port_deallocate(me, my_id);
    (void)task_terminate(child);
    (void)mach_port_deallocate(me, child);
    if (MACH_PORT_VALID(cs_task))
        (void)mach_port_deallocate(me, cs_task);
    return ok;
}

/*
 * Whether the partition behind `part_port` is the boot disk: the one the
 * block server published as "disk0a", which bootstrap stage 2 loads servers
 * from.  1 if it is, 0 if disk0a is another partition, -1 if disk0a is not
 * registered.
 *
 * 🔴 Asked, not read off the candidate list.  Which controller the block
 * server numbers first depends on which controllers are attached and in which
 * PCI slots (#592): virtio-blk under run-x86_64.sh, AHCI under run-qemu.sh,
 * virtio-blk again under run-qemu.sh --virtio-first.  This file
 * used to take the first candidate, 'virtio_blk0a', for the boot disk, so on
 * i386 arm [14] wrote its scratch block into the real boot disk, ahci0a,
 * which the arm exists to leave alone.
 *
 * The block server checks both names in with the same receive right, and a
 * task holds one name for all its send rights to one port, so equal names
 * mean the same partition.
 */
static int
is_the_boot_disk(mach_port_t part_port)
{
    mach_port_t boot = MACH_PORT_NULL;
    int         same;

    if (netname_look_up(name_server_port, "", (char *)"disk0a", &boot)
        != KERN_SUCCESS)
        return -1;
    same = boot == part_port;
    (void)mach_port_deallocate(mach_task_self(), boot);
    return same;
}

/*
 * Test [6]: a complex message the kernel must refuse halfway (#442).
 *
 * ipc_kmsg_copyin_body translates the descriptors one at a time and calls
 * ipc_kmsg_clean_partial when one of them is bad, to give back the rights
 * it has already taken.  Nothing in this tree exercised that path: a boot
 * plus the whole benchmark suite reaches it zero times, so any claim about
 * it was a claim about code that had never run.
 *
 * The message below carries two port descriptors.  The first names a port
 * this task really owns, so the kernel acquires a right for it; the second
 * names nothing, so the translation fails with the first already done.
 *
 * What is being checked is not the error code alone -- it is that the port
 * survives.  If the unwind released the first right twice the port would be
 * gone, and if it released it not at all the right would leak; sending on
 * the same port afterwards and receiving that message back says the count
 * came home.
 */
static int
bad_descriptor_unwind(void)
{
    typedef struct {
        mach_msg_header_t          head;
        mach_msg_body_t            body;
        mach_msg_port_descriptor_t good;
        mach_msg_port_descriptor_t bad;
    } bad_msg_t;

    typedef struct {
        mach_msg_header_t   head;
        mach_msg_trailer_t  trailer;
    } plain_recv_t;

    mach_port_t   port = MACH_PORT_NULL;
    bad_msg_t     msg;
    plain_recv_t  back;
    kern_return_t kr;
    int           ok = 1;

    kr = mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &port);
    if (kr != KERN_SUCCESS) {
        printf("cap_test: [6] port allocate FAIL kr=%d\n", (int)kr);
        return 0;
    }
    kr = mach_port_insert_right(mach_task_self(), port, port,
                                MACH_MSG_TYPE_MAKE_SEND);
    if (kr != KERN_SUCCESS) {
        printf("cap_test: [6] insert right FAIL kr=%d\n", (int)kr);
        return 0;
    }

    memset(&msg, 0, sizeof(msg));
    msg.head.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0) |
                         MACH_MSGH_BITS_COMPLEX;
    msg.head.msgh_size        = sizeof(msg);
    msg.head.msgh_remote_port = port;
    msg.head.msgh_local_port  = MACH_PORT_NULL;
    msg.head.msgh_id          = 442;
    msg.body.msgh_descriptor_count = 2;

    msg.good.name        = port;
    msg.good.disposition = MACH_MSG_TYPE_MAKE_SEND;
    msg.good.type        = MACH_MSG_PORT_DESCRIPTOR;

    /* A name no task holds: the generation bits alone make it impossible. */
    msg.bad.name         = (mach_port_t) 0xdeadbeefu;
    msg.bad.disposition  = MACH_MSG_TYPE_COPY_SEND;
    msg.bad.type         = MACH_MSG_PORT_DESCRIPTOR;

    kr = mach_msg(&msg.head, MACH_SEND_MSG, sizeof(msg), 0,
                  MACH_PORT_NULL, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
    if (kr == MACH_MSG_SUCCESS) {
        printf("cap_test: [6] bad descriptor was ACCEPTED — FAIL\n");
        return 0;
    }
    printf("cap_test: [6] bad descriptor rejected kr=0x%x\n", (unsigned)kr);

    /* The port must still be usable, exactly once. */
    memset(&back, 0, sizeof(back));
    back.head.msgh_bits        = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0);
    back.head.msgh_size        = sizeof(back.head);
    back.head.msgh_remote_port = port;
    back.head.msgh_local_port  = MACH_PORT_NULL;
    back.head.msgh_id          = 443;

    kr = mach_msg(&back.head, MACH_SEND_MSG, sizeof(back.head), 0,
                  MACH_PORT_NULL, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
    if (kr != MACH_MSG_SUCCESS) {
        printf("cap_test: [6] WRONG — the port did not survive the unwind "
               "kr=0x%x\n", (unsigned)kr);
        ok = 0;
    } else {
        kr = mach_msg(&back.head, MACH_RCV_MSG, 0, sizeof(back),
                      port, 2000, MACH_PORT_NULL);
        if (kr != MACH_MSG_SUCCESS || back.head.msgh_id != 443) {
            printf("cap_test: [6] follow-up receive FAIL kr=0x%x id=%d\n",
                   (unsigned)kr, (int)back.head.msgh_id);
            ok = 0;
        } else {
            printf("cap_test: [6] port survived the unwind: OK\n");
        }
    }

    (void)mach_port_destroy(mach_task_self(), port);
    return ok;
}

/*
 * [7]/[8] (#443): the MIG argument checks fire, and say who refused.
 *
 * The suites have been reporting "zero checks fired" ever since these were
 * compiled back in, and that number was worth nothing: an observation that
 * has never been shown able to see a firing cannot be read as evidence that
 * none happened.  Nothing in the tree sends a malformed message, so the
 * whole diagnostic path -- the check, the rate-limited counter, the printf
 * -- had never once executed.  These two cases execute it deliberately.
 *
 * The trick is which size the stub actually reads.  Not the msgh_size the
 * caller writes into the header: ipc_kmsg_get overwrites that with the
 * send_size argument of mach_msg (ipc_kmsg.c, `kmsg->ikm_header.msgh_size =
 * size`).  So the malformed message is made by lying to mach_msg about how
 * much to send, not by lying in the header.
 *
 * Both sides of the tree are covered on purpose, because they are compiled
 * differently: the kernel's 18 server stubs had TypeCheck off from the port
 * until this issue, userland's 179 have always had it on and until now
 * rejected in silence.
 */
/*
 * #472.  Trap 100 took a port NAME from ring 3 and used it as a pointer.
 *
 * `syscall_mach_port_allocate_subsystem' handed its second argument straight
 * to convert_port_to_subsystem() as an ipc_port_t, which locks it and reads
 * ip_kotype() out of it -- so the kernel wrote to and read from an address
 * the caller chose, and only afterwards decided whether it liked what it
 * found.  IP_VALID(), the only guard on the road, rejects 0 and ~0.
 *
 * ⚠️ Tested HERE, on i386, and that is the point rather than convenience:
 * the routine is machine-independent and the defect is exactly as present on
 * the mature target.  What the 64-bit build added was only the report -- a
 * name is 32 bits and a pointer is 64, so the cast finally warned.
 *
 * ⚠️ And the trap is called directly rather than through libmach, because
 * libmach does not call it: mach_port_allocate_subsystem() goes to the
 * neighbouring trap instead.  Nothing in userland reaches this one, which is
 * precisely the situation in which a hole stays open -- an attacker does not
 * use libmach either.
 *
 * Two values, because they fail two different checks and only both together
 * say the argument is being TRANSLATED rather than merely screened:
 *
 *   - a number that is not a name in this space at all.  The lookup must
 *     refuse it at the table bounds or the generation.
 *   - a name that IS ours and is emphatically not a subsystem.  The lookup
 *     must get as far as the port and refuse it on its kind.  A guard that
 *     only rejected implausible numbers would pass the first and fail this.
 */
static int
subsystem_name_is_not_a_pointer(void)
{
    /*
     * Not zero and not ~0, which IP_VALID() already rejected, so a pass here
     * cannot be the old guard doing its old job.  Past any plausible port
     * table, so the lookup refuses it on the index.
     */
    const mach_port_t   not_a_name = (mach_port_t) 0x0FFFFFF0u;
    mach_port_t         name = MACH_PORT_NULL;
    kern_return_t       kr;
    int                 ok = 1;

    kr = syscall_mach_port_allocate_subsystem(mach_task_self(), not_a_name,
                                              &name);
    if (kr == KERN_SUCCESS) {
        printf("cap_test: [9] trap 100 accepted 0x%x as a subsystem — WRONG\n",
               (unsigned) not_a_name);
        (void) mach_port_destroy(mach_task_self(), name);
        ok = 0;
    } else {
        printf("cap_test: [9] trap 100 refused a number that is not a name: "
               "kr=%d\n", (int) kr);
    }

    name = MACH_PORT_NULL;
    kr = syscall_mach_port_allocate_subsystem(mach_task_self(),
                                              mach_task_self(), &name);
    if (kr == KERN_SUCCESS) {
        printf("cap_test: [9] trap 100 accepted the task port as a "
               "subsystem — WRONG\n");
        (void) mach_port_destroy(mach_task_self(), name);
        ok = 0;
    } else {
        printf("cap_test: [9] trap 100 refused a real name that is not a "
               "subsystem: kr=%d\n", (int) kr);
    }

    return ok;
}

/*
 * #478.  A subsystem must survive an allocation that fails.
 *
 * `syscall_mach_port_allocate_full' released a subsystem reference on every
 * path, and mach_port_allocate_full() takes the matching one only INSIDE its
 * `if (kr == KERN_SUCCESS)'.  So a failing allocation decremented a count
 * that had never been incremented.  A subsystem is created with a count of
 * one, which means one call: it reached zero, the subsystem was freed, and
 * the port that names it was left pointing into the hole.
 *
 * Nothing privileged is needed to make the allocation fail -- `qos.name'
 * with a name that already denotes a right returns KERN_NAME_EXISTS, and
 * the name is chosen in ring 3.
 *
 * ⚠️ The trap is called directly rather than through libmach, and here that
 * is not only the #472 reason.  libmach's mach_port_allocate_full() falls
 * back to the MIG route on MACH_SEND_INTERRUPTED, which is exactly what a
 * destroyed subsystem produces -- and the MIG route would then allocate
 * happily with no subsystem at all and report success.  The fallback would
 * convert the finding into a pass.
 *
 * ⚠️ The subsystem is probed BEFORE the failing call as well as after it.
 * The whole test rests on reading "the subsystem is gone" out of a refusal
 * from trap 100, and a refusal that was never shown able to be an
 * acceptance is not evidence of anything.  The first probe is what makes
 * the second one mean something.
 *
 * The port from the first probe is destroyed straight away, and that is
 * load-bearing rather than tidiness: destroying the receive right releases
 * the reference mach_port_allocate_full() took for it, which puts the count
 * back to one on both kernels.  Leave it alive and the broken kernel goes
 * from two to one instead of from one to zero, and passes.
 */

/*
 * ── A device has one driver, and this task is not it (#432) ──────────
 *
 * 🔴 THE MASTER DEVICE PORT USED TO BE THE WHOLE ANSWER.  Any task holding it
 * could name any bus/device/function and have memory mapped into THAT device's
 * IOMMU domain -- and a page inside somebody else's device's domain is a page
 * that DEVICE can reach, which is the one direction nothing else checks.  This
 * program holds the master port and is not the block server, so it is the task
 * that can prove the refusal.
 *
 * 🔴 AND IT ASKS BEFORE IT TRIES.  A device is claimed by the FIRST task that
 * maps for it, so "try it and see" would STEAL any device nobody had claimed
 * yet, and the driver that was going to claim it would be refused afterwards
 * -- a self-test breaking the thing it checks.  device_dma_owned() answers the
 * question without claiming, and exists for this.
 *
 * ⚠️ A boot where nothing is claimed yet says NOT ASKED (#591; it said DID NOT
 * RUN, which no harness counted).  The order between this task and the block
 * server is an interleaving and not an order (#425); silence would be
 * indistinguishable from a pass.
 */

/*
 * ── A disk reads into a page belonging to a task with no device ──────
 *
 * 🔴 THIS IS THE `DEVICE_DMA_NO_BDF' HOLE, EXERCISED.  ext_server allocates a
 * page cache and hands the block server the PHYSICAL addresses of it, because
 * it owns no device and has no bus/device/function to name.  Once the disk is
 * confined to what it was granted, those pages are in nobody's domain and the
 * transfer is refused -- correct, diagnosable, and the filesystem stops.
 *
 * So this does exactly what ext_server does, in a test: allocate scatter-
 * gather pages with DEVICE_DMA_NO_BDF, hand their addresses to a disk, and
 * require the bytes to arrive.  What makes it work is the block server
 * translating them through the kernel first -- the server that OWNS the device
 * doing the mapping, which is the shape #432 asked for.
 *
 * 🔑 THE ORACLE IS NOT OURS.  0xEF53 at offset 1080 is the ext2 superblock
 * magic, put there by mke2fs on the host when the image was built.  A test
 * that checked a pattern it wrote itself would pass on a read that returned
 * the buffer unchanged.
 */

/*
 * ── The manifest refuses what it does not declare (#432) ─────────────
 *
 * 🔴 THE FIRST TIME THIS SYSTEM'S POLICY FILE HAS EVER BEEN READ.  The
 * manifest machinery has existed since #216 -- a compiler, a validator, a
 * per-task table, bootstrap's lookup of "<symtab>.cmf" in the bundle -- and
 * not one .cmf was ever compiled or shipped, so cap_manifest_allows()
 * answered "permissive, no manifest" on every boot of this system's life and
 * the enforcement branch in cap_server called itself dead in its own comment.
 *
 * cap_test.manifest declares RESOURCE_BLK_DEVICE and nothing else.  This
 * program legitimately opens partitions with block-device capabilities --
 * arms [3] and [5] do -- and has no business driving PCI hardware: it is a
 * test, not a driver.  So asking for a PCI capability must come back DENIED,
 * and the denial is the policy being enforced rather than described.
 *
 * 🔑 WHICH IS THE OTHER HALF OF ARM [11].  That one shows the kernel refusing
 * a device somebody else drives; this one shows cap_server refusing the
 * capability that would have let this task claim one at all.  Together they
 * answer "who may drive this device": the manifest says what KIND, the claim
 * says which INSTANCE, and neither is a policy alone.
 *
 * ⚠️ A boot where this task has no manifest is WRONG, by the branch below
 * that names the PCI capability: cap_server is permissive without one, so
 * that token comes back too.  And the declared capability refused is WRONG
 * as well -- a server that refuses everything is not a policy.  This comment
 * said both ended in DID NOT RUN; the second did, and returned success
 * (#591).
 */
/*
 * #747: a buffer's capability goes to the block server as a child derived for
 * it, named by the handle it reads through.  A capability is good for the task
 * it was issued to, and the block server is the one that presents it to the
 * kernel, for every page.  The parent stays this task's: revoking it revokes
 * the child, and the mappings the child bought with it.
 */
static kern_return_t
ct_lend(mach_port_t handle, const struct uros_cap *mine, struct uros_cap *lent)
{
    memset(lent, 0, sizeof(*lent));
    return cap_derive_for(mine, mine->allowed_ops, 0, handle, lent);
}

static kern_return_t
ct_register_dma(mach_port_t handle, const struct uros_cap *mine)
{
    struct uros_cap lent;
    kern_return_t   kr = ct_lend(handle, mine, &lent);

    if (kr == KERN_SUCCESS)
        kr = device_register_dma(handle, (char *)&lent, sizeof(lent));
    return kr;
}

/*
 * ── [15] The master device port is a way around the manifest (#511) ──────
 *
 * 🔴 THIS TASK'S OWN POLICY FILE SAYS IT MAY NOT DRIVE PCI HARDWARE, and
 * says so on purpose: cap_test.manifest carries the line
 *
 *	# required 5 0x010601 0x7    RESOURCE_PCI_DEVICE, SATA AHCI, ...
 *
 * commented out, with "its absence here is the policy" written beside it.
 * Arm [13] above reads that refusal back from cap_server and passes.
 *
 * 🔑 And then this arm does the thing anyway, because holding the master
 * device port is enough.  A device is addressed by three integers -- bus,
 * slot, function -- which is a NAME and not a right, and `device_mmio_map'
 * takes a physical address with nothing to establish that it names a device
 * rather than somebody's memory.  The policy is not wrong; it is bypassed.
 *
 * 🔥 THE VALUE IS THE ORACLE.  Scanning configuration space for a class this
 * task is forbidden and then mapping the BAR it finds could still be argued
 * to have landed somewhere harmless.  So the arm reads the controller's
 * version register through the mapping and requires the number the AHCI
 * driver -- another task, which does hold that device -- printed for itself
 * earlier in the same boot.  A matching version says the mapping reached
 * that device's registers and not a plausible-looking page.
 *
 * ⚠️ Read-only, and one page.  What is being shown is that the range can be
 * reached at all; writing another server's controller registers would prove
 * the same thing and break the boot doing it.
 *
 * ⚠️ IT WAS WRITTEN TO BE INVERTED once #511 was fixed, and only its first
 * question was: the refused read of 0:0.0 below passes as CLOSED.  Past it,
 * the rest stayed the demonstration it was before the fix, and returned
 * success when the bypass worked (#511 OPEN) or could not be shown (DID NOT
 * RUN) -- #511 reopened would have passed.  Every way past that read is WRONG
 * now, and the lines after the WRONG one say how far the bypass reaches
 * (#591).
 */
#define PCI_CFG_VENDOR		0x00
#define PCI_CFG_CLASS		0x08
#define PCI_CFG_BAR5		0x24
#define AHCI_CLASS_SATA		0x0106		/* class 01, subclass 06 */
#define AHCI_VS_REG		0x10

static int
the_master_port_bypasses_the_manifest(mach_port_t device_port)
{
    natural_t    bus, slot, func, data = 0;
    natural_t    found_bus = 0, found_slot = 0, found_func = 0;
    natural_t    bar5 = 0;
    vm_address_t uva = 0;
    int          found = 0;
    unsigned     version;

    /*
     * Configuration space, read by name.
     *
     * 🔴 THE REFUSAL HAS TO BE TOLD FROM AN EMPTY BUS.  This arm first
     * reported "no SATA controller in configuration space" when every read
     * was being denied -- a true sentence about what it saw and a useless
     * one about why, and it PASSED while proving nothing.  A guard that
     * cannot fail is worse than none, and this one had quietly become one
     * the moment the thing it tests started working.
     */
    {
        kern_return_t probe = device_pci_config_read(device_port, 0, 0, 0,
                                                     PCI_CFG_VENDOR, &data);

        if (probe == KERN_NO_ACCESS) {
            printf("cap_test: [15] #511 closed (configuration space) — this "
                   "task holds no device and no bus, and reading 0:0.0 was "
                   "refused: a device is addressed by a right and not by "
                   "three integers\n");
            return 1;
        }
        printf("cap_test: [15] WRONG — #511 reopened: reading 0:0.0 was not "
               "refused (kr=%d) to a task that holds no device and no bus\n",
               (int)probe);
    }

    for (bus = 0; bus < 1 && !found; bus++)
        for (slot = 0; slot < 32 && !found; slot++)
            for (func = 0; func < 8 && !found; func++) {
                if (device_pci_config_read(device_port, bus, slot, func,
                                           PCI_CFG_VENDOR, &data)
                    != KERN_SUCCESS)
                    continue;
                if (data == 0xFFFFFFFFu || data == 0)
                    continue;
                if (device_pci_config_read(device_port, bus, slot, func,
                                           PCI_CFG_CLASS, &data)
                    != KERN_SUCCESS)
                    continue;
                if ((data >> 16) != AHCI_CLASS_SATA)
                    continue;
                found_bus = bus; found_slot = slot; found_func = func;
                found = 1;
            }

    if (!found) {
        printf("cap_test: [15] #511 — no SATA controller in configuration "
               "space to show how far the reopened read reaches\n");
        return 0;
    }

    if (device_pci_config_read(device_port, found_bus, found_slot, found_func,
                               PCI_CFG_BAR5, &bar5) != KERN_SUCCESS) {
        printf("cap_test: [15] #511 — BAR5 of %u:%u.%u unreadable\n",
               (unsigned)found_bus, (unsigned)found_slot,
               (unsigned)found_func);
        return 0;
    }
    bar5 &= ~0xFu;

    if (bar5 == 0) {
        printf("cap_test: [15] #511 — BAR5 of %u:%u.%u is zero\n",
               (unsigned)found_bus, (unsigned)found_slot,
               (unsigned)found_func);
        return 0;
    }

    if (device_mmio_map(device_port, (vm_address_t)bar5, 4096,
                        mach_task_self(), &uva) != KERN_SUCCESS || uva == 0) {
        printf("cap_test: [15] #511 — configuration space is open, and the "
               "mapping of %u:%u.%u BAR5 (0x%08X) was refused\n",
               (unsigned)found_bus, (unsigned)found_slot,
               (unsigned)found_func, (unsigned)bar5);
        return 0;
    }

    version = *(volatile unsigned *)(uva + AHCI_VS_REG);

    if (version == 0x00010000u || version == 0x00010100u
        || version == 0x00010200u || version == 0x00010300u) {
        printf("cap_test: [15] WRONG — #511 OPEN: this task declares no PCI "
               "device and read version 0x%08X out of %u:%u.%u BAR5 "
               "(0x%08X), which another server holds: the master port is a "
               "way around the manifest\n",
               version, (unsigned)found_bus, (unsigned)found_slot,
               (unsigned)found_func, (unsigned)bar5);
    } else {
        /* not judged here (#839) */
        printf("cap_test: [15] #511 — the mapping succeeded but 0x%08X is no "
               "AHCI version, so it is NOT evidence about where it landed\n",
               version);
    }

    (void)device_mmio_unmap(device_port, uva, 4096, mach_task_self());
    return 0;
}

static int
the_manifest_refuses_what_it_does_not_declare(void)
{
    struct uros_cap tok_blk, tok_pci;
    kern_return_t   kr_blk, kr_pci;

    memset(&tok_blk, 0, sizeof(tok_blk));
    memset(&tok_pci, 0, sizeof(tok_pci));

    /*
     * ⚠️ THE DECLARED ONE FIRST, and it is not a formality.  A denial proves
     * the policy is enforced only if something is also ALLOWED -- otherwise
     * "cap_server said no" is indistinguishable from cap_server being absent,
     * broken, or refusing everything.  One yes and one no from the same
     * server, in the same breath, is what makes the no mean something.
     */
    kr_blk = cap_request(RESOURCE_BLK_DEVICE, 0,
                         CAP_OP_BLK_READ | CAP_OP_BLK_WRITE, 0, &tok_blk);

    kr_pci = cap_request(RESOURCE_PCI_DEVICE, 0x010601,
                         CAP_OP_PCI_DMA_MAP, 0, &tok_pci);

    if (kr_blk != KERN_SUCCESS) {
        printf("cap_test: [13] WRONG — cap_server would not issue even the "
               "declared block-device capability (kr=%d), so its refusal of "
               "the PCI one proves nothing\n", (int)kr_blk);
        return 0;
    }

    if (kr_pci == KERN_SUCCESS) {
        printf("cap_test: [13] WRONG — cap_server issued a PCI-device "
               "capability to a task whose manifest declares only block "
               "devices\n");
        return 0;
    }

    printf("cap_test: [13] block devices allowed and PCI devices refused "
           "(kr=%d) by the same cap_server in the same breath — the manifest "
           "is a policy and not a description\n", (int)kr_pci);
    return 1;
}

static int
a_disk_reads_into_a_foreign_page(mach_port_t device_port, mach_port_t handle,
                                 const char *name)
{
    kern_return_t          kr;
    vm_address_t           kva = 0, uva = 0;
    vm_address_t          *pa_list = NULL;
    mach_msg_type_number_t pa_cnt = 0;
    io_buf_len_t           got = 0;
    uint64_t               region_id = 0;
    unsigned               magic;
    int                    ok = 0;

    kr = device_dma_alloc_sg(device_port, DEVICE_DMA_NO_BDF, 1,
                             mach_task_self(), &kva, &uva, &pa_list, &pa_cnt,
                             &region_id);
    if (kr != KERN_SUCCESS || pa_cnt != 1) {
        /*
         * KERN_NO_SPACE too, the table full: a task may hold a quarter of it
         * (#535), and the slots that somebody gave back are waited for
         * (#1105), so no boot fills it.
         */
        printf("cap_test: [12] WRONG — no scatter-gather page (kr=%d), so "
               "the arm did not run: a disk reads into a foreign page\n",
               (int)kr);
        if (pa_list != NULL)
            (void)vm_deallocate(mach_task_self(), (vm_address_t)pa_list,
                                pa_cnt * sizeof(vm_address_t));
        return 0;
    }

    /*
     * ── The consent, which is the whole of #432's second gap ─────────
     *
     * 🔴 KNOWING THE ADDRESS IS NOT BEING GIVEN THE BUFFER.  The block server
     * is about to program this page's physical address into a disk, and the
     * kernel will only map it for that disk if somebody holding a capability
     * for the buffer asks.  This task owns the region, so cap_server will
     * issue it one -- after asking the KERNEL whether this task really is the
     * owner, which is the half a policy file cannot know.
     *
     * ⚠️ And then it is HANDED OVER.  The block server keeps the capability,
     * not the buffer: a delegation of use, revocable by this task without the
     * server being asked.
     */
    {
        struct uros_cap buf_cap;

        memset(&buf_cap, 0, sizeof(buf_cap));
        kr = cap_request(RESOURCE_DMA_BUFFER, region_id,
                         CAP_OP_DMA_DEVICE_READ | CAP_OP_DMA_DEVICE_WRITE,
                         0, &buf_cap);
        if (kr != KERN_SUCCESS) {
            printf("cap_test: [12] WRONG — cap_server would not issue a "
                   "capability for region %llu this task owns (kr=%d)\n",
                   (unsigned long long)region_id, (int)kr);
            goto out;
        }

        kr = ct_register_dma(handle, &buf_cap);
        if (kr != KERN_SUCCESS) {
            printf("cap_test: [12] WRONG — the block server would not take "
                   "the capability (kr=%d)\n", (int)kr);
            goto out;
        }
    }

    /*
     * ⚠️ Wiped first, so "the read did nothing" cannot pass.  A page that
     * arrives holding what the allocator left in it is a page nobody wrote.
     */
    memset((void *)uva, 0, 4096);

    kr = device_read_phys(handle, D_READ, 0, 4096, pa_list, pa_cnt, &got);

    magic = (unsigned)(((unsigned char *)uva)[1080])
          | ((unsigned)(((unsigned char *)uva)[1081]) << 8);

    if (kr == KERN_SUCCESS && magic == 0xEF53u) {
        printf("cap_test: [12] %s DMA'd into a page this task owns and no "
               "device was granted — 0x%x at +1080, the superblock magic "
               "mke2fs wrote: the server that owns the disk mapped it\n",
               name, magic);
        ok = 1;
    } else {
        printf("cap_test: [12] WRONG — read of %s into a foreign page "
               "answered kr=%d, %u bytes, and +1080 holds 0x%x rather than "
               "0xef53\n", name, (int)kr, (unsigned)got, magic);
    }

out:
    (void)device_dma_free(device_port, DEVICE_DMA_NO_BDF, kva, 4096);
    (void)vm_deallocate(mach_task_self(), (vm_address_t)pa_list,
                        pa_cnt * sizeof(vm_address_t));
    return ok;
}

/*
 * ── [14] The pages and the byte count are two arguments, and nobody made
 *    them agree (#532) ──────────────────────────────────────────────────
 *
 * A zero-copy read carries a list of physical pages and a count of bytes.
 * Those are two independent numbers from two independent arguments, and
 * `n * 4096` has to be at least the second of them.  Nothing checked it: a
 * one-page list with eight thousand bytes asked for was accepted, the drive
 * was told to move sixteen sectors, and the descriptor table described four.
 *
 * 🔑 The arm runs on EVERY partition it is given rather than on the first
 * one that answers.  That is not thoroughness for its own sake: the disk
 * arms have always run on the preferred disk, which is virtio-blk, so the
 * AHCI physical entry points have been in the driver's ops table since they
 * were written with no client ever reaching them.  A refusal that exists in
 * one driver and not the other is exactly the drift this is here to catch.
 *
 * ⚠️ The covered read runs FIRST and must succeed.  Without it, a server
 * that refused every physical read for some unrelated reason would pass the
 * second half, and the arm would be reporting a broken path as a working
 * check.
 */
/*
 * A block inside every candidate partition, for the reads a write-only handle
 * must be refused ([27]): the last 4096 bytes of a 30720-sector partition,
 * the smallest candidate (x86-64's AHCI test disks).  The writes no longer
 * use it: they go to the last 4096 bytes of the partition scratch_target()
 * chose, whatever its size (#596).
 */
#define SCRATCH_BLOCK	30712u

/*
 * ── #596: where the writes may go ──────────────────────────────────────
 *
 * 🔴 NOT "IS THIS THE BOOT DISK?" ALONE.  [14]'s write half and [27]'s
 * offered writes asked only that (#592), and on x86-64 the partition they
 * wrote was ahci0a: ext_server's root, mounted by that name on every full
 * boot.  The property that matters is whether anybody else holds the
 * partition, and the block server, which keeps every handle with its
 * partition and mode, answers it (DEV_GET_HOLDERS).  A partition somebody
 * else holds -- a filesystem's, a pager's -- gets no write; the same disk's
 * partition c gets them instead when it is registered and nobody holds it
 * (x86-64's first AHCI disk has one for this, make-disk-x86_64.sh);
 * otherwise nothing does, and the line says why.
 */

/* The other handles on the partition behind `port', and of those the ones
 * opened for writing: 1 when the block server answered, 0 when it did not. */
static int
ct_holders(mach_port_t port, unsigned *open, unsigned *writing)
{
    int                    st[DEV_GET_HOLDERS_COUNT];
    mach_msg_type_number_t cnt = DEV_GET_HOLDERS_COUNT;

    if (device_get_status(port, DEV_GET_HOLDERS, (dev_status_t)st, &cnt)
            != KERN_SUCCESS || cnt < DEV_GET_HOLDERS_COUNT)
        return 0;
    *open = (unsigned)st[DEV_GET_HOLDERS_OPEN];
    *writing = (unsigned)st[DEV_GET_HOLDERS_WRITING];
    return 1;
}

/* The first sector of the partition's last 4096 bytes, asked through `port'
 * (DEV_GET_SIZE): 1, or 0 when the size is unknown or under one page. */
static int
ct_last_block(mach_port_t port, recnum_t *block)
{
    int                    info[DEV_GET_SIZE_COUNT];
    mach_msg_type_number_t cnt = DEV_GET_SIZE_COUNT;

    if (device_get_status(port, DEV_GET_SIZE, (dev_status_t)info, &cnt)
            != KERN_SUCCESS || cnt < DEV_GET_SIZE_COUNT
        || info[DEV_GET_SIZE_RECORD_SIZE] <= 0
        || info[DEV_GET_SIZE_DEVICE_SIZE] < 4096)
        return 0;
    *block = (recnum_t)((info[DEV_GET_SIZE_DEVICE_SIZE] - 4096)
                        / info[DEV_GET_SIZE_RECORD_SIZE]);
    return 1;
}

/* Why a partition gets no write, in the words the lines below use. */
static void
ct_why(char *why, size_t len, int boot, int asked, unsigned open,
       unsigned writing)
{
    if (boot != 0)
        snprintf(why, len, "the boot disk, or cannot be told apart from it");
    else if (!asked)
        snprintf(why, len, "a partition the block server would not say "
                 "who holds");
    else
        snprintf(why, len, "held by %u other handle%s, %u for writing -- "
                 "a mounted filesystem's or a pager's", open,
                 open == 1 ? "" : "s", writing);
}

/*
 * The partition a candidate's writes go to: the candidate itself when it is
 * not the boot disk and nobody else holds it, else its disk's partition c
 * when that is registered and nobody holds it -- its port in *tport and its
 * name in tname, and 1.  Otherwise 0, with the line that says why nothing on
 * this disk is written.  Asked of the partition, before this task opens a
 * handle on it: every handle counted is somebody else's.
 */
static int
scratch_target(mach_port_t part_port, const char *name, mach_port_t *tport,
               char *tname, size_t tlen)
{
    unsigned    open = 0, writing = 0;
    int         boot = is_the_boot_disk(part_port), asked = 0;
    char        why[128], swhy[128], sib[32];
    mach_port_t sp = MACH_PORT_NULL;
    size_t      n = strlen(name);

    if (boot == 0) {
        asked = ct_holders(part_port, &open, &writing);
        if (asked && open == 0) {
            *tport = part_port;
            snprintf(tname, tlen, "%s", name);
            return 1;
        }
    }
    ct_why(why, sizeof(why), boot, asked, open, writing);

    if (n == 0 || n >= sizeof(sib) || name[n - 1] == 'c') {
        printf("cap_test: [14] %s is %s — no write is offered on this disk "
               "(#596)\n", name, why);
        return 0;
    }
    memcpy(sib, name, n + 1);
    sib[n - 1] = 'c';
    if (netname_look_up(name_server_port, "", sib, &sp) != KERN_SUCCESS) {
        printf("cap_test: [14] %s is %s, and this disk has no %s — no write "
               "is offered on it (#596)\n", name, why, sib);
        return 0;
    }
    open = writing = 0;
    asked = ct_holders(sp, &open, &writing);
    if (asked && open == 0) {
        printf("cap_test: [14] %s is %s — the writes go to %s, which nobody "
               "else holds (#596)\n", name, why, sib);
        *tport = sp;
        snprintf(tname, tlen, "%s", sib);
        return 1;
    }
    ct_why(swhy, sizeof(swhy), 0, asked, open, writing);
    printf("cap_test: [14] %s is %s, and %s is %s — no write is offered on "
           "this disk (#596)\n", name, why, sib, swhy);
    (void)mach_port_deallocate(mach_task_self(), sp);
    return 0;
}

/*
 * ── #599: a buffer capability belongs to the handle it was handed on ──────
 *
 * The block server kept the capabilities its clients handed over per
 * controller and tried them for any client, so once one client handed its
 * buffer over, every task with a handle on that controller could have had
 * the disk read or write it.  Now they live in the handle, a full handle
 * refuses rather than evicts, and only a DMA buffer's capability is taken.
 * The helpers below open a handle, allocate one page, hand its capability to
 * a handle, and read the partition's first 4 KiB into it.
 */
static mach_port_t
b2_open(mach_port_t part_port, const char *name)
{
    struct uros_cap  tok;
    security_token_t null_sec = { { 0, 0 } };
    char             blob[CAP_TOKEN_MAX];
    mach_port_t      handle = MACH_PORT_NULL;

    memset(&tok, 0, sizeof(tok));
    if (cap_request(RESOURCE_BLK_DEVICE, cap_name_hash(name),
                    CAP_OP_BLK_READ | CAP_OP_BLK_WRITE, 0, &tok)
        != KERN_SUCCESS)
        return MACH_PORT_NULL;
    memcpy(blob, &tok, sizeof(tok));
    if (device_open_cap(part_port, MACH_PORT_NULL, D_READ | D_WRITE,
                        null_sec, (char *)name, blob,
                        (mach_msg_type_number_t)sizeof(tok), &handle)
        != KERN_SUCCESS)
        return MACH_PORT_NULL;
    return handle;
}

static void
b2_close(mach_port_t handle)
{
    if (handle == MACH_PORT_NULL)
        return;
    (void)device_close(handle);
    (void)mach_port_deallocate(mach_task_self(), handle);
}

/*
 * Test [65]: a handle whose last holder dies is given back (#713).
 *
 * A client that dies holding a handle gives it back through the no-senders
 * notification the block server asks for at the open.  The kernel hands that
 * notification over as it hands over every message to a port with a protected
 * payload: the payload in its local port, MACH_MSGH_BITS_PROTECTED_PAYLOAD in
 * its bits.  The server compared the bits exactly and looked the handle up by
 * port name, so it never recognised one, and every handle a dead client held
 * stayed until the server ended -- 512 of them, and every open was refused.
 *
 * On a partition nobody else holds (scratch_target), this task opens a handle.
 * It first sends the handle a message with a no-senders notification's id
 * through its send right, as any holder could, and the handle must answer
 * after it: the forgery is handled first, on the same port.  Then the handle's
 * one send right is copied into a task made for the purpose, this task's is
 * given back, and that task is ended without a close.  The count of handles
 * on the partition (DEV_GET_HOLDERS) must come back to what it was before the
 * open within a patience of two hundred waits of 10 ms (ct_window_spent,
 * #1009: the line says how long they took), and the block server's log says
 * "released".
 */
static int
a_handle_is_released_when_its_last_holder_dies(mach_port_t tport,
                                                const char *tname)
{
    mach_no_senders_notification_t fake;
    int                    sz[DEV_GET_SIZE_COUNT];
    mach_msg_type_number_t cnt = DEV_GET_SIZE_COUNT;
    mach_port_t            h = MACH_PORT_NULL, task = MACH_PORT_NULL;
    unsigned               before = 0, held = 0, forged = 0, after = 0, w = 0;
    mach_msg_return_t      mr;
    kern_return_t          skr = KERN_FAILURE, tkr, ikr = KERN_FAILURE;
    struct ct_window       win;
    long                   waited = 0;
    int                    ok_forged, ok_dead;

    if (ct_holders(tport, &before, &w))
        h = b2_open(tport, tname);
    if (h == MACH_PORT_NULL || !ct_holders(tport, &held, &w) ||
        held != before + 1) {
        printf("cap_test: [65] WRONG — %s: a handle and the count of its "
               "holders to begin with: %u open, %u with the handle (#713)\n",
               tname, before, held);
        b2_close(h);
        return 0;
    }

    /* The forgery, and a question behind it on the same port. */
    memset(&fake, 0, sizeof(fake));
    fake.not_header.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0);
    fake.not_header.msgh_size = (mach_msg_size_t)(sizeof(fake) -
                                                  sizeof(fake.trailer));
    fake.not_header.msgh_remote_port = h;
    fake.not_header.msgh_local_port = MACH_PORT_NULL;
    fake.not_header.msgh_id = MACH_NOTIFY_NO_SENDERS;
    fake.NDR = NDR_record;
    fake.not_count = 1;
    mr = mach_msg(&fake.not_header, MACH_SEND_MSG | MACH_SEND_TIMEOUT,
                  fake.not_header.msgh_size, 0, MACH_PORT_NULL, 1000,
                  MACH_PORT_NULL);
    if (mr == MACH_MSG_SUCCESS)
        skr = device_get_status(h, DEV_GET_SIZE, (dev_status_t)sz, &cnt);
    if (!ct_holders(tport, &forged, &w))
        forged = 0;
    ok_forged = mr == MACH_MSG_SUCCESS && skr == KERN_SUCCESS &&
                forged == held;
    if (ok_forged)
        printf("cap_test: [65] %s: a message sent to a handle with a "
               "no-senders notification's id ended nothing: the handle "
               "answered after it, %u open (#713)\n", tname, forged);
    else
        printf("cap_test: [65] WRONG — %s: a message sent to a handle with "
               "a no-senders notification's id (0x%x): the handle answered "
               "%d after it, %u open where %u were (#713)\n", tname,
               (unsigned)mr, (int)skr, forged, held);
    if (skr != KERN_SUCCESS) {
        /* The handle is gone: nothing is left to give to a task. */
        (void)mach_port_deallocate(mach_task_self(), h);
        return 0;
    }

    /* Its one send right in a task made for it, ended without a close. */
    tkr = task_create(mach_task_self(), NULL, 0, FALSE, &task);
    if (tkr == KERN_SUCCESS)
        ikr = mach_port_insert_right(task, h, h, MACH_MSG_TYPE_COPY_SEND);
    if (ikr != KERN_SUCCESS) {
        printf("cap_test: [65] WRONG — %s: no task to hold the handle: "
               "task_create %d, mach_port_insert_right %d (#713)\n", tname,
               (int)tkr, (int)ikr);
        if (MACH_PORT_VALID(task)) {
            (void)task_terminate(task);
            (void)mach_port_deallocate(mach_task_self(), task);
        }
        b2_close(h);
        return 0;
    }
    (void)mach_port_deallocate(mach_task_self(), h);	/* the task's is the last */
    (void)task_terminate(task);
    (void)mach_port_deallocate(mach_task_self(), task);

    ct_window_start(&win, 10);
    for (;;) {
        waited = ct_window_ms(&win);
        if (!ct_holders(tport, &after, &w))
            after = held;
        if (after <= before || ct_window_spent(&win, 2000))	/* #1009 */
            break;
        ct_window_wait(&win);
    }
    ok_dead = after <= before;
    if (ok_dead)
        printf("cap_test: [65] %s: a handle's last send right in a task ended "
               "without a close: %u open before, %u with it, %u after %ld ms "
               "-- given back (#713)\n", tname, before, held, after, waited);
    else
        printf("cap_test: [65] WRONG — %s: a handle's last send right in a "
               "task ended without a close: %u open before, %u with it, still "
               "%u after %ld ms (#713)\n", tname, before, held, after, waited);
    return ok_forged && ok_dead;
}

struct b2_page {
    vm_address_t kva, uva, pa;
    uint64_t     region;
};

static int
b2_alloc(mach_port_t device_port, struct b2_page *pg)
{
    vm_address_t          *pa_list = NULL;
    mach_msg_type_number_t pa_cnt = 0;
    kern_return_t          kr;

    memset(pg, 0, sizeof(*pg));
    kr = device_dma_alloc_sg(device_port, DEVICE_DMA_NO_BDF, 1,
                             mach_task_self(), &pg->kva, &pg->uva, &pa_list,
                             &pa_cnt, &pg->region);
    if (kr == KERN_SUCCESS && pa_cnt == 1)
        pg->pa = pa_list[0];
    if (pa_list != NULL)
        (void)vm_deallocate(mach_task_self(), (vm_address_t)pa_list,
                            pa_cnt * sizeof(vm_address_t));
    return kr == KERN_SUCCESS && pg->pa != 0;
}

static void
b2_free(mach_port_t device_port, struct b2_page *pg)
{
    if (pg->kva != 0)
        (void)device_dma_free(device_port, DEVICE_DMA_NO_BDF, pg->kva, 4096);
    pg->kva = 0;
}

static kern_return_t
b2_hand(mach_port_t handle, uint64_t region, uint32_t type)
{
    struct uros_cap t;
    kern_return_t   kr;

    memset(&t, 0, sizeof(t));
    kr = cap_request(type, region,
                     CAP_OP_DMA_DEVICE_READ | CAP_OP_DMA_DEVICE_WRITE, 0, &t);
    if (kr != KERN_SUCCESS)
        return kr;
    return ct_register_dma(handle, &t);
}

/* Fill the page with 0xA5, read 4 KiB into it: kr, and what +1080 holds. */
static kern_return_t
b2_read(mach_port_t handle, struct b2_page *pg, unsigned *magic, int *intact)
{
    io_buf_len_t  got = 0;
    vm_address_t  pa = pg->pa;
    kern_return_t kr;
    unsigned      i;

    memset((void *)pg->uva, 0xA5, 4096);
    kr = device_read_phys(handle, D_READ, 0, 4096, &pa, 1, &got);
    *magic = (unsigned)(((unsigned char *)pg->uva)[1080])
           | ((unsigned)(((unsigned char *)pg->uva)[1081]) << 8);
    *intact = 1;
    for (i = 0; i < 4096; i++)
        if (((unsigned char *)pg->uva)[i] != 0xA5)
            *intact = 0;
    return kr;
}

/*
 * [12b] A page no capability covers is refused before any DMA (#599).  A
 * fresh handle, handed nothing, reads into a page of this task's: the block
 * server must refuse it and the page must hold what it held.  Until every
 * client handed its buffers over, such a handle had its addresses passed
 * through untranslated, and the superblock landed in the page -- also under
 * --iommu, where this runs on virtio_blk0a, whose DMA QEMU never puts through
 * the IOMMU (#591).  Which of the server's lines appears is not asked.
 */
static int
a_page_nobody_granted_is_refused(mach_port_t device_port, mach_port_t part_port,
                                 const char *name)
{
    mach_port_t    h;
    struct b2_page r;
    kern_return_t  kr;
    unsigned       magic;
    int            intact, ok;

    h = b2_open(part_port, name);
    if (h == MACH_PORT_NULL || !b2_alloc(device_port, &r)) {
        printf("cap_test: [12b] WRONG — no handle or no page to try\n");
        b2_close(h);
        return 0;
    }
    kr = b2_read(h, &r, &magic, &intact);
    ok = kr != KERN_SUCCESS && intact;
    if (ok)
        printf("cap_test: [12b] a read into a page nobody granted refused "
               "(kr=%d), the page untouched\n", (int)kr);
    else
        printf("cap_test: [12b] WRONG — a read into a page nobody granted "
               "answered kr=%d, page %s, +1080 0x%x\n", (int)kr,
               /* not judged here (#839) */
               intact ? "untouched" : "WRITTEN", magic);
    b2_free(device_port, &r);
    b2_close(h);
    return ok;
}

/*
 * [19] A second client cannot spend the first one's capability.  Two handles
 * on one partition, each handed its own page; the second reads into the
 * first's page and must be refused with the page untouched, before and after
 * the first has read into it (a translation kept per controller would have
 * been primed by then); and each still reads its own.
 */
static int
a_capability_is_its_handles(mach_port_t device_port, mach_port_t part_port,
                            const char *name)
{
    mach_port_t    ha, hb;
    struct b2_page r1, r2;
    kern_return_t  k1, k2, k3, k4;
    unsigned       m1, m2, m3, m4;
    int            i1, i2, i3, i4, ok;

    ha = b2_open(part_port, name);
    hb = b2_open(part_port, name);
    if (ha == MACH_PORT_NULL || hb == MACH_PORT_NULL ||
        !b2_alloc(device_port, &r1) || !b2_alloc(device_port, &r2) ||
        b2_hand(ha, r1.region, RESOURCE_DMA_BUFFER) != KERN_SUCCESS ||
        b2_hand(hb, r2.region, RESOURCE_DMA_BUFFER) != KERN_SUCCESS) {
        printf("cap_test: [19] WRONG — %s is registered, and two handles "
               "and two handed pages were not all there (#591)\n", name);
        b2_close(ha);
        b2_close(hb);
        b2_free(device_port, &r1);
        b2_free(device_port, &r2);
        return 0;
    }

    k1 = b2_read(hb, &r1, &m1, &i1);		/* the other's page */
    k2 = b2_read(ha, &r1, &m2, &i2);		/* its own */
    k3 = b2_read(hb, &r1, &m3, &i3);		/* the other's, again */
    k4 = b2_read(hb, &r2, &m4, &i4);		/* its own */
    ok = k1 != KERN_SUCCESS && i1 && k2 == KERN_SUCCESS && m2 == 0xEF53u &&
         k3 != KERN_SUCCESS && i3 && k4 == KERN_SUCCESS && m4 == 0xEF53u;

    b2_close(ha);
    b2_close(hb);
    b2_free(device_port, &r1);
    b2_free(device_port, &r2);

    if (!ok) {
        printf("cap_test: [19] WRONG — %s: 2nd into 1st's page kr=%d (%s), "
               "1st kr=%d 0x%x, 2nd again kr=%d (%s), 2nd own kr=%d 0x%x\n",
               /* not judged here (#839) */
               name, (int)k1, i1 ? "untouched" : "WRITTEN", (int)k2, m2,
               (int)k3, i3 ? "untouched" : "WRITTEN", (int)k4, m4);
        return 0;
    }
    printf("cap_test: [19] %s: a second handle refused the first's page "
           "(kr=%d, kr=%d after the first read 0x%x), page untouched; own "
           "page 0x%x — a capability is its handle's\n", name, (int)k1,
           (int)k3, m2, m4);
    return 1;
}

/*
 * [20] Revoking a buffer's capability takes the device's mapping down.
 * Hand a page over, read into it (the grant is made then, on a machine that
 * confines devices), count the devices it is mapped for, revoke, count again:
 * 0.  And a read after the revocation is refused with the page untouched.
 * On a machine that confines nothing no mapping exists to take down, and the
 * count half says so rather than passing.
 */
static int
revoking_a_capability_takes_the_mapping_down(mach_port_t device_port,
                                             mach_port_t part_port,
                                             const char *name)
{
    mach_port_t     h;
    struct b2_page  r;
    struct uros_cap t;
    kern_return_t   kr, k1, k2, kr_rev, ku0, ku1;
    natural_t       users0 = 0, users1 = 0;
    unsigned        m1, m2;
    int             i1, i2, ok;

    memset(&t, 0, sizeof(t));
    h = b2_open(part_port, name);
    kr = (h == MACH_PORT_NULL || !b2_alloc(device_port, &r)) ? KERN_FAILURE
       : cap_request(RESOURCE_DMA_BUFFER, r.region,
                     CAP_OP_DMA_DEVICE_READ | CAP_OP_DMA_DEVICE_WRITE, 0, &t);
    if (kr == KERN_SUCCESS)
        kr = ct_register_dma(h, &t);
    if (kr != KERN_SUCCESS) {
        printf("cap_test: [20] WRONG — %s is registered, and no page was "
               "handed over (kr=%d) (#591)\n", name, (int)kr);
        b2_close(h);
        b2_free(device_port, &r);
        return 0;
    }

    k1 = b2_read(h, &r, &m1, &i1);
    ku0 = device_dma_region_users(device_port, r.region, &users0);
    kr_rev = cap_revoke(t.cap_id);
    ku1 = device_dma_region_users(device_port, r.region, &users1);
    k2 = b2_read(h, &r, &m2, &i2);
    b2_close(h);
    b2_free(device_port, &r);

    ok = k1 == KERN_SUCCESS && m1 == 0xEF53u && kr_rev == KERN_SUCCESS &&
         ku0 == KERN_SUCCESS && ku1 == KERN_SUCCESS && users1 == 0 &&
         k2 != KERN_SUCCESS && i2;
    if (!ok) {
        printf("cap_test: [20] WRONG — %s: read %d 0x%x, users %d/%u, revoke "
               "%d, users %d/%u, read after %d (page %s)\n", name, (int)k1,
               m1, (int)ku0, (unsigned)users0, (int)kr_rev, (int)ku1,
               /* not judged here (#839) */
               (unsigned)users1, (int)k2, i2 ? "untouched" : "WRITTEN");
        return 0;
    }
    if (users0 == 0)
        printf("cap_test: [20] %s: the mapping half NOT ASKED — no "
               "device mapping exists here (users 0); a read after the "
               "revocation refused (kr=%d), page untouched\n", name,
               (int)k2);
    else
        printf("cap_test: [20] %s: revoking the capability took the "
               "mapping down (users %u -> %u); a read after it refused "
               "(kr=%d), page untouched\n", name, (unsigned)users0,
               (unsigned)users1, (int)k2);
    return 1;
}

/*
 * [21] A handle holds four capabilities and refuses a fifth rather than
 * evicting one; the same one handed again replaces itself; a new handle
 * starts empty.
 */
static int
a_handle_refuses_rather_than_evicts(mach_port_t device_port,
                                    mach_port_t part_port, const char *name)
{
    mach_port_t     h, h2;
    struct b2_page  r;
    struct uros_cap t[5], lent[5];	/* #747: the same child, handed again */
    kern_return_t   kr[5], kr_again, kr_read, kr_new;
    unsigned        magic;
    int             intact, i, ok;

    h = b2_open(part_port, name);
    if (h == MACH_PORT_NULL || !b2_alloc(device_port, &r)) {
        printf("cap_test: [21] WRONG — %s is registered, and no handle or "
               "no page came (#591)\n", name);
        b2_close(h);
        b2_free(device_port, &r);
        return 0;
    }
    for (i = 0; i < 5; i++) {
        memset(&t[i], 0, sizeof(t[i]));
        kr[i] = cap_request(RESOURCE_DMA_BUFFER, r.region,
                            CAP_OP_DMA_DEVICE_READ | CAP_OP_DMA_DEVICE_WRITE,
                            0, &t[i]);
        if (kr[i] == KERN_SUCCESS)
            kr[i] = ct_lend(h, &t[i], &lent[i]);
        if (kr[i] == KERN_SUCCESS)
            kr[i] = device_register_dma(h, (char *)&lent[i], sizeof(lent[i]));
    }
    kr_again = device_register_dma(h, (char *)&lent[0], sizeof(lent[0]));
    kr_read = b2_read(h, &r, &magic, &intact);
    b2_close(h);

    h2 = b2_open(part_port, name);
    kr_new = h2 == MACH_PORT_NULL ? KERN_FAILURE
           : ct_register_dma(h2, &t[4]);
    b2_close(h2);
    b2_free(device_port, &r);

    ok = kr[0] == 0 && kr[1] == 0 && kr[2] == 0 && kr[3] == 0 &&
         kr[4] == KERN_NO_SPACE && kr_again == 0 && kr_read == 0 &&
         magic == 0xEF53u && kr_new == 0;
    if (!ok) {
        printf("cap_test: [21] WRONG — %s: five on one handle %d %d %d %d "
               "%d, first again %d, read %d 0x%x, fifth on a new handle %d; "
               "want 0 0 0 0 %d, 0, 0 0xef53, 0\n", name, (int)kr[0],
               (int)kr[1], (int)kr[2], (int)kr[3], (int)kr[4],
               (int)kr_again, (int)kr_read, magic, (int)kr_new,
               (int)KERN_NO_SPACE);
        return 0;
    }
    printf("cap_test: [21] %s: four capabilities taken, the fifth refused "
           "(kr=%d), the first again 0, a read 0x%x, a new handle took the "
           "fifth — full refuses, never evicts\n", name, (int)kr[4], magic);
    return 1;
}

/*
 * [24] Only a DMA buffer's capability is taken for a buffer: a block-device
 * capability that carries the buffer's id is refused.
 */
static int
a_buffer_capability_is_a_buffers(mach_port_t device_port,
                                 mach_port_t part_port, const char *name)
{
    mach_port_t    h;
    struct b2_page r;
    kern_return_t  kr;

    h = b2_open(part_port, name);
    if (h == MACH_PORT_NULL || !b2_alloc(device_port, &r)) {
        printf("cap_test: [24] WRONG — %s is registered, and no handle or "
               "no page came (#591)\n", name);
        b2_close(h);
        b2_free(device_port, &r);
        return 0;
    }
    kr = b2_hand(h, r.region, RESOURCE_BLK_DEVICE);
    b2_close(h);
    b2_free(device_port, &r);

    if (kr == KERN_SUCCESS) {
        printf("cap_test: [24] WRONG — %s took a block-device capability "
               "carrying buffer %llu's id as that buffer's\n", name,
               (unsigned long long)r.region);
        return 0;
    }
    printf("cap_test: [24] %s refused a block-device capability carrying a "
           "buffer's id (kr=%d) — the kind is checked, not only the id\n",
           name, (int)kr);
    return 1;
}

/*
 * ── [26] A revoked buffer's kept translation is refused by the IOMMU (#537) ─
 *
 * Step 3: where the device is isolated the block server translates a handed
 * buffer once and keeps the table.  A revocation takes the kernel's grant down
 * at once, but reaches the block server as a notice, which can be read after
 * the next transfer -- and with ablations/537-blk-table-kept.patch is ignored.
 * Then the revoked buffer's translation is USED, and only the IOMMU stands
 * between the device and the page.  On ahci0a, the controller behind it
 * (virtio is passed through, #591): hand a page over, read into it, revoke,
 * read again.  The page must hold what it held and the grant must be gone;
 * the read must be refused.  Either the block server had forgotten the
 * translation (the notice came first: KERN_NO_ACCESS, the kernel not asked), or
 * it still held the capability and answered the revocation (CAP_ERR_REVOKED):
 * asked of the kernel, or -- with a kept translation -- found when the epoch
 * read after the transfer had moved, the device refused meanwhile by the IOMMU
 * ("iommu: ... REFUSED" in the kernel's log).  A read answered 0 is WRONG: the
 * controller's success for a transfer the IOMMU refused, reported to the
 * client -- the window ablations/537-blk-no-epoch.patch leaves open.
 */
static int
a_revoked_translation_is_refused(mach_port_t device_port, mach_port_t part_port,
                                 const char *name)
{
    mach_port_t     h;
    struct b2_page  r;
    struct uros_cap t;
    kern_return_t   kr, k1, k2, kr_rev, ku0, ku1;
    natural_t       users0 = 0, users1 = 0;
    unsigned        m1, m2;
    int             i1, i2, ok;

    memset(&t, 0, sizeof(t));
    h = b2_open(part_port, name);
    kr = (h == MACH_PORT_NULL || !b2_alloc(device_port, &r)) ? KERN_FAILURE
       : cap_request(RESOURCE_DMA_BUFFER, r.region,
                     CAP_OP_DMA_DEVICE_READ | CAP_OP_DMA_DEVICE_WRITE, 0, &t);
    if (kr == KERN_SUCCESS)
        kr = ct_register_dma(h, &t);
    if (kr != KERN_SUCCESS) {
        printf("cap_test: [26] WRONG — %s is registered, and no page was "
               "handed over (kr=%d) (#591)\n", name, (int)kr);
        b2_close(h);
        b2_free(device_port, &r);
        return 0;
    }

    k1 = b2_read(h, &r, &m1, &i1);
    ku0 = device_dma_region_users(device_port, r.region, &users0);
    kr_rev = cap_revoke(t.cap_id);
    ku1 = device_dma_region_users(device_port, r.region, &users1);
    k2 = b2_read(h, &r, &m2, &i2);
    b2_close(h);
    b2_free(device_port, &r);

    ok = k1 == KERN_SUCCESS && m1 == 0xEF53u && kr_rev == KERN_SUCCESS &&
         ku0 == KERN_SUCCESS && ku1 == KERN_SUCCESS && users1 == 0 && i2 &&
         k2 != KERN_SUCCESS;
    if (!ok) {
        printf("cap_test: [26] WRONG — %s: read %d 0x%x, users %d/%u, revoke "
               "%d, users %d/%u, read after %d (page %s)%s\n", name, (int)k1,
               m1, (int)ku0, (unsigned)users0, (int)kr_rev, (int)ku1,
               /* not judged here (#839) */
               (unsigned)users1, (int)k2, i2 ? "untouched" : "WRITTEN",
               k2 == KERN_SUCCESS && i2
               ? " — success reported for a transfer that wrote nothing" : "");
        return 0;
    }
    if (users0 == 0)
        printf("cap_test: [26] %s: NOT ASKED — the device is not "
               "confined here, so nothing is kept; a read after the "
               "revocation refused (kr=%d), page untouched (#537)\n", name,
               (int)k2);
    else if (k2 == CAP_ERR_REVOKED)
        printf("cap_test: [26] %s: after the revocation the grant was gone "
               "(users %u -> 0) and a read was answered with the revocation "
               "(kr=%d), page untouched — the block server still held the "
               "capability (#537)\n", name, (unsigned)users0, (int)k2);
    else
        printf("cap_test: [26] %s: after the revocation the grant was gone "
               "(users %u -> 0) and a read was refused (kr=%d), page "
               "untouched — the block server had forgotten the capability "
               "(#537)\n", name, (unsigned)users0, (int)k2);
    return 1;
}

/*
 * [69] A page that the disk read into comes back when it is freed (#1196).
 * Where no engine stands between the controller and memory, the kernel keeps a
 * freed page that was lent to the disk until the block server has said that the
 * controller is done with it, and meanwhile it counts among those its owner may
 * have.  So more pages than a task may have at once are lent, read into and
 * freed, one after another: a block server that does not answer leaves this
 * task without one part of the way.  Where an engine does stand there each
 * comes back by itself, and none is refused either.
 */
#define CT66_PAGES	24		/* a task may have 16 */

static int
pages_lent_to_the_disk_come_back(mach_port_t device_port, mach_port_t part_port,
                                 const char *name)
{
    mach_port_t    h = b2_open(part_port, name);
    struct b2_page r;
    kern_return_t  kr = h == MACH_PORT_NULL ? KERN_FAILURE : KERN_SUCCESS;
    unsigned       magic, n;
    int            intact, given = 1;

    for (n = 0; kr == KERN_SUCCESS && given && n < CT66_PAGES; n++) {
        given = b2_alloc(device_port, &r);
        if (!given)
            break;
        kr = b2_hand(h, r.region, RESOURCE_DMA_BUFFER);
        if (kr == KERN_SUCCESS)
            kr = b2_read(h, &r, &magic, &intact);
        b2_free(device_port, &r);
    }
    b2_close(h);
    if (kr != KERN_SUCCESS || !given) {
        printf("cap_test: [69] WRONG — %s: after %u pages lent to it, read into "
               "and freed, %s (kr=%d) (#1196)\n", name, n, !given
               ? "no more is given to this task: the block server has not said "
                 "that the disk is done with them" : "one was not read into",
               (int)kr);
        return 0;
    }
    printf("cap_test: [69] %s: %u pages lent to it, read into and freed one "
           "after another, and none refused to this task, which may have 16 at "
           "once (#1196)\n", name, n);
    return 1;
}

/*
 * ── [27] A handle moves data only the way it was opened (#614) ─────────────
 *
 * A read-only block capability opens D_READ, and the same capability is
 * refused a D_READ | D_WRITE open: the open asks the token for what the mode
 * needs.  The D_READ handle reads, and is refused by each of the four ways
 * of writing -- copying, batched, physical, and inband, which is a stub
 * today.  The mirror: a write-only capability's D_WRITE handle is refused
 * both ways of reading.
 *
 * ⚠️ The writes go to the scratch block of a disk [14] may write, and each
 * carries the block's own bytes, read just before.  Should a check be
 * missing (ablations/614-no-mode-check.patch) the write lands and changes
 * nothing, and the arm says WRONG for its having been accepted.  The opens
 * and the mirror write nothing and run on every disk.
 */
#define CT27_BYTES	4096u

/* A block capability for `ops' and an open for `mode' with it: the open's
 * answer, or *no_cap set when cap_server gave no capability at all. */
static kern_return_t
ct27_open(mach_port_t part_port, const char *name, uint32_t ops,
          dev_mode_t mode, mach_port_t *handle, int *no_cap)
{
    struct uros_cap  tok;
    security_token_t null_sec = { { 0, 0 } };
    char             blob[CAP_TOKEN_MAX];

    *handle = MACH_PORT_NULL;
    *no_cap = 0;
    if (cap_request(RESOURCE_BLK_DEVICE, cap_name_hash(name), ops, 0, &tok)
        != KERN_SUCCESS) {
        *no_cap = 1;
        return KERN_FAILURE;
    }
    memcpy(blob, &tok, sizeof(tok));
    return device_open_cap(part_port, MACH_PORT_NULL, mode, null_sec,
                           (char *)name, blob,
                           (mach_msg_type_number_t)sizeof(tok), handle);
}

static void
ct27_close(mach_port_t handle)
{
    (void)device_close(handle);
    (void)mach_port_deallocate(mach_task_self(), handle);
}

/* One scatter-gather page handed over to `handle', for the physical paths. */
static kern_return_t
ct27_buffer(mach_port_t device_port, mach_port_t handle, vm_address_t *kva,
            vm_address_t **pa_list, mach_msg_type_number_t *pa_cnt)
{
    struct uros_cap buf_cap;
    vm_address_t    uva = 0;
    uint64_t        region_id = 0;
    kern_return_t   kr;

    kr = device_dma_alloc_sg(device_port, DEVICE_DMA_NO_BDF, 1,
                             mach_task_self(), kva, &uva, pa_list, pa_cnt,
                             &region_id);
    if (kr != KERN_SUCCESS)
        return kr;
    memset(&buf_cap, 0, sizeof(buf_cap));
    kr = cap_request(RESOURCE_DMA_BUFFER, region_id,
                     CAP_OP_DMA_DEVICE_READ | CAP_OP_DMA_DEVICE_WRITE, 0,
                     &buf_cap);
    if (kr == KERN_SUCCESS)
        kr = ct_register_dma(handle, &buf_cap);
    return kr;
}

static void
ct27_buffer_free(mach_port_t device_port, vm_address_t kva,
                 vm_address_t *pa_list, mach_msg_type_number_t pa_cnt)
{
    if (kva != 0)
        (void)device_dma_free(device_port, DEVICE_DMA_NO_BDF, kva, 4096);
    if (pa_list != NULL)
        (void)vm_deallocate(mach_task_self(), (vm_address_t)pa_list,
                            pa_cnt * sizeof(vm_address_t));
}

/* Each way of writing, offered the block's own bytes: none may be taken.
 * `block' is the last page of the partition scratch_target() chose (#596). */
static int
ct27_read_only_writes_nothing(mach_port_t device_port, mach_port_t h,
                              const char *name, recnum_t block)
{
    io_buf_ptr_t           data = NULL;
    mach_msg_type_number_t cnt = 0;
    io_buf_len_t           wr = 0, got = 0;
    recnum_t               rec = block;
    unsigned32             size = CT27_BYTES;
    vm_address_t           kva = 0;
    vm_address_t          *pa_list = NULL;
    mach_msg_type_number_t pa_cnt = 0;
    kern_return_t          kr;
    int                    ok = 1;

    kr = device_read(h, D_READ, block, CT27_BYTES, &data, &cnt);
    if (kr != KERN_SUCCESS || cnt != CT27_BYTES) {
        printf("cap_test: [27] WRONG — %s: a D_READ handle could not read "
               "the scratch block (kr=%d, %u bytes)\n", name, (int)kr,
               (unsigned)cnt);
        if (kr == KERN_SUCCESS && data != NULL)
            (void)vm_deallocate(mach_task_self(), (vm_address_t)data, cnt);
        return 0;
    }

    kr = device_write(h, D_WRITE, block, data, cnt, &wr);
    if (kr == KERN_SUCCESS) {
        printf("cap_test: [27] WRONG — %s: a D_READ handle wrote %u bytes "
               "through device_write\n", name, (unsigned)wr);
        ok = 0;
    }
    kr = device_write_batch(h, D_WRITE, &rec, 1, &size, 1, data, cnt, &wr);
    if (kr == KERN_SUCCESS) {
        printf("cap_test: [27] WRONG — %s: a D_READ handle wrote %u bytes "
               "through device_write_batch\n", name, (unsigned)wr);
        ok = 0;
    }
    kr = device_write_inband(h, D_WRITE, block, (const char *)data,
                             IO_INBAND_MAX, &wr);
    if (kr == KERN_SUCCESS) {
        printf("cap_test: [27] WRONG — %s: a D_READ handle wrote %u bytes "
               "through device_write_inband\n", name, (unsigned)wr);
        ok = 0;
    }
    (void)vm_deallocate(mach_task_self(), (vm_address_t)data, cnt);

    kr = ct27_buffer(device_port, h, &kva, &pa_list, &pa_cnt);
    if (kr == KERN_SUCCESS)
        kr = device_read_phys(h, D_READ, block, CT27_BYTES, pa_list,
                              pa_cnt, &got);
    if (kr != KERN_SUCCESS) {
        printf("cap_test: [27] WRONG — %s: a D_READ handle could not read "
               "the scratch block into a page it handed over (kr=%d), so "
               "the physical write was not offered\n", name, (int)kr);
        ok = 0;
    } else {
        kr = device_write_phys(h, D_WRITE, block, CT27_BYTES,
                               pa_list, pa_cnt, &got);
        if (kr == KERN_SUCCESS) {
            printf("cap_test: [27] WRONG — %s: a D_READ handle wrote %u "
                   "bytes through device_write_phys\n", name, (unsigned)got);
            ok = 0;
        }
    }
    ct27_buffer_free(device_port, kva, pa_list, pa_cnt);
    return ok;
}

/* The mirror: a write-only handle reads nothing, either way. */
static int
ct27_write_only_reads_nothing(mach_port_t device_port, mach_port_t h,
                              const char *name)
{
    io_buf_ptr_t           data = NULL;
    mach_msg_type_number_t cnt = 0;
    io_buf_len_t           got = 0;
    vm_address_t           kva = 0;
    vm_address_t          *pa_list = NULL;
    mach_msg_type_number_t pa_cnt = 0;
    kern_return_t          kr;
    int                    ok = 1;

    kr = device_read(h, D_READ, SCRATCH_BLOCK, CT27_BYTES, &data, &cnt);
    if (kr == KERN_SUCCESS) {
        printf("cap_test: [27] WRONG — %s: a D_WRITE handle read %u bytes "
               "through device_read\n", name, (unsigned)cnt);
        if (data != NULL)
            (void)vm_deallocate(mach_task_self(), (vm_address_t)data, cnt);
        ok = 0;
    }

    kr = ct27_buffer(device_port, h, &kva, &pa_list, &pa_cnt);
    if (kr != KERN_SUCCESS) {
        printf("cap_test: [27] WRONG — %s: a D_WRITE handle could not hand a "
               "page over (kr=%d), so the physical read was not offered\n",
               name, (int)kr);
        ok = 0;
    } else {
        kr = device_read_phys(h, D_READ, SCRATCH_BLOCK, CT27_BYTES, pa_list,
                              pa_cnt, &got);
        if (kr == KERN_SUCCESS) {
            printf("cap_test: [27] WRONG — %s: a D_WRITE handle read %u "
                   "bytes through device_read_phys\n", name, (unsigned)got);
            ok = 0;
        }
    }
    ct27_buffer_free(device_port, kva, pa_list, pa_cnt);
    return ok;
}

/* The four writes, through a read-only handle of its own on the partition
 * scratch_target() chose, at that partition's last page (#596). */
static int
ct27_writes_offered(mach_port_t device_port, mach_port_t tport,
                    const char *tname)
{
    mach_port_t   h = MACH_PORT_NULL;
    recnum_t      block = 0;
    int           no_cap = 0, ok;
    kern_return_t kr;

    kr = ct27_open(tport, tname, CAP_OP_BLK_READ, D_READ, &h, &no_cap);
    if (no_cap || kr != KERN_SUCCESS || h == MACH_PORT_NULL) {
        printf("cap_test: [27] WRONG — %s: no read-only handle to offer the "
               "writes through (kr=%d%s)\n", tname, (int)kr,
               no_cap ? ", no capability" : "");
        return 0;
    }
    if (!ct_last_block(h, &block)) {
        printf("cap_test: [27] WRONG — %s did not say its size, so it has no "
               "last page to offer the writes at (#596)\n", tname);
        ct27_close(h);
        return 0;
    }
    ok = ct27_read_only_writes_nothing(device_port, h, tname, block);
    ct27_close(h);
    return ok;
}

static int
a_handle_moves_data_only_its_way(mach_port_t device_port,
                                 mach_port_t part_port, const char *name,
                                 mach_port_t tport, const char *tname)
{
    mach_port_t   rh = MACH_PORT_NULL, both = MACH_PORT_NULL;
    mach_port_t   wh = MACH_PORT_NULL;
    int           no_cap = 0, ok = 1;
    kern_return_t kr;

    kr = ct27_open(part_port, name, CAP_OP_BLK_READ, D_READ, &rh, &no_cap);
    if (no_cap) {
        printf("cap_test: [27] WRONG — %s is registered, and no read-only "
               "block capability was given for it (#591)\n", name);
        return 0;
    }
    if (kr != KERN_SUCCESS || rh == MACH_PORT_NULL) {
        printf("cap_test: [27] WRONG — %s: a read-only capability was "
               "refused a D_READ open (kr=%d)\n", name, (int)kr);
        return 0;
    }

    kr = ct27_open(part_port, name, CAP_OP_BLK_READ, D_READ | D_WRITE, &both,
                   &no_cap);
    if (kr == KERN_SUCCESS) {
        printf("cap_test: [27] WRONG — %s: a read-only capability opened "
               "D_READ | D_WRITE\n", name);
        ct27_close(both);
        ok = 0;
    }

    /*
     * The writes only where [14] may write, the partition scratch_target()
     * chose (#596): should a check be missing they land, and they used to
     * land in ext_server's root.  The opens and the mirror below write
     * nothing, so they run on every candidate.
     */
    if (tport == MACH_PORT_NULL)
        printf("cap_test: [27] %s: no partition of this disk is free for "
               "writes, as [14]'s line says — the four writes are not "
               "offered, a missing check would let them through (#596)\n",
               name);
    else if (!ct27_writes_offered(device_port, tport, tname))
        ok = 0;
    ct27_close(rh);

    kr = ct27_open(part_port, name, CAP_OP_BLK_WRITE, D_WRITE, &wh, &no_cap);
    if (no_cap) {
        printf("cap_test: [27] WRONG — %s: no write-only block capability, "
               "so the mirror did not run\n", name);
        ok = 0;
    } else if (kr != KERN_SUCCESS || wh == MACH_PORT_NULL) {
        printf("cap_test: [27] WRONG — %s: a write-only capability was "
               "refused a D_WRITE open (kr=%d)\n", name, (int)kr);
        ok = 0;
    } else {
        if (!ct27_write_only_reads_nothing(device_port, wh, name))
            ok = 0;
        ct27_close(wh);
    }

    if (ok && tport != MACH_PORT_NULL)
        printf("cap_test: [27] %s: a read-only capability opened D_READ and "
               "not D_READ | D_WRITE; on %s one read, and was refused by each "
               "way of writing -- copying, batched, physical, inband; a "
               "write-only one was refused both ways of reading (#614)\n",
               name, tname);
    else if (ok)
        printf("cap_test: [27] %s: a read-only capability opened D_READ and "
               "not D_READ | D_WRITE; a write-only one was refused both ways "
               "of reading -- the writes are offered on a disk that may take "
               "them (#614)\n", name);
    return ok;
}

/*
 * ── [36] A handle stays inside its partition (#711) ─────────────────────
 *
 * Requests outside the partition, through a handle that may read and write
 * it, on every path the block server has -- device_read, device_write,
 * device_write_batch, device_read_phys, device_write_phys -- each with a block
 * number just past the partition's end and with one that wraps: 2^32 - 128,
 * which with 136 sectors sums to 8 in 32 bits, the sum the server used to
 * check.  Each must be answered D_INVALID_SIZE, the server's refusal of a
 * range.  Anything else is WRONG, an I/O error included: that is the disk
 * refusing what the server let through.
 *
 * ⚠️ Where a tree without the check would write: the number past the end,
 * past the end of the disk, as the partition is its disk's last; the wrapped
 * one 128 sectors before the partition, which on x86-64's first AHCI disk is
 * the megabyte no partition holds before `c' (make-disk-x86_64.sh).  So the
 * writes are offered there only, on x86-64's ahci0c; elsewhere the reads
 * alone, and the line says so.  The writes carry zeros.
 */
#define CT36_BACK	128u			/* how far before the start */
#define CT36_SECTS	(CT36_BACK + 8u)	/* + CT36_BACK sums to 8 */
#define CT36_BYTES	(CT36_SECTS * 512u)
#define CT36_PAGES	((CT36_BYTES + 4095u) / 4096u)

/* The partition's sectors, asked through `h' (DEV_GET_SIZE): 1, or 0. */
static int
ct36_sectors(mach_port_t h, recnum_t *sectors)
{
    int                    info[DEV_GET_SIZE_COUNT];
    mach_msg_type_number_t cnt = DEV_GET_SIZE_COUNT;

    if (device_get_status(h, DEV_GET_SIZE, (dev_status_t)info, &cnt)
            != KERN_SUCCESS || cnt < DEV_GET_SIZE_COUNT
        || info[DEV_GET_SIZE_RECORD_SIZE] != 512
        || info[DEV_GET_SIZE_DEVICE_SIZE] < 4096)
        return 0;
    *sectors = (recnum_t)(info[DEV_GET_SIZE_DEVICE_SIZE] / 512);
    return 1;
}

/* One request's answer: 1 when it is the range's refusal, else said. */
static int
ct36_refused(kern_return_t kr, const char *path, const char *which,
             const char *name)
{
    if (kr == D_INVALID_SIZE)
        return 1;
    printf("cap_test: [36] WRONG — %s: %s at a block number %s was answered "
           "%d, not D_INVALID_SIZE (#711)\n", name, path, which, (int)kr);
    return 0;
}

/* CT36_PAGES scatter-gather pages handed over to `handle', as ct27_buffer(). */
static kern_return_t
ct36_buffer(mach_port_t device_port, mach_port_t handle, vm_address_t *kva,
            vm_address_t **pa_list, mach_msg_type_number_t *pa_cnt)
{
    struct uros_cap buf_cap;
    vm_address_t    uva = 0;
    uint64_t        region_id = 0;
    kern_return_t   kr;

    kr = device_dma_alloc_sg(device_port, DEVICE_DMA_NO_BDF, CT36_PAGES,
                             mach_task_self(), kva, &uva, pa_list, pa_cnt,
                             &region_id);
    if (kr != KERN_SUCCESS)
        return kr;
    memset(&buf_cap, 0, sizeof(buf_cap));
    kr = cap_request(RESOURCE_DMA_BUFFER, region_id,
                     CAP_OP_DMA_DEVICE_READ | CAP_OP_DMA_DEVICE_WRITE, 0,
                     &buf_cap);
    if (kr == KERN_SUCCESS)
        kr = ct_register_dma(handle, &buf_cap);
    return kr;
}

static int
a_handle_stays_inside_its_partition(mach_port_t device_port,
                                    mach_port_t tport, const char *tname)
{
    mach_port_t            h = MACH_PORT_NULL;
    recnum_t               sectors = 0, rec[2];
    const char            *which[2] = { "past its end", "that wraps" };
    io_buf_len_t           len[2] = { 4096, (io_buf_len_t)CT36_BYTES };
    vm_address_t           zeros = 0, kva = 0;
    vm_address_t          *pa_list = NULL;
    mach_msg_type_number_t pa_cnt = 0;
    int                    no_cap = 0, writes = 0, ok = 1, i;
    unsigned               asked = 0;
    kern_return_t          kr;

#if defined(__x86_64__)
    writes = strcmp(tname, "ahci0c") == 0;
#endif
    kr = ct27_open(tport, tname, CAP_OP_BLK_READ | CAP_OP_BLK_WRITE,
                   D_READ | D_WRITE, &h, &no_cap);
    if (no_cap || kr != KERN_SUCCESS || h == MACH_PORT_NULL) {
        printf("cap_test: [36] WRONG — %s: no handle that may read and write "
               "it to ask with (kr=%d%s)\n", tname, (int)kr,
               no_cap ? ", no capability" : "");
        return 0;
    }
    if (!ct36_sectors(h, &sectors)) {
        printf("cap_test: [36] WRONG — %s did not say its size in 512-byte "
               "sectors, so nothing is past its end to ask for\n", tname);
        ct27_close(h);
        return 0;
    }
    rec[0] = sectors;
    rec[1] = (recnum_t)(0u - CT36_BACK);

    for (i = 0; i < 2; i++) {
        io_buf_ptr_t           data = NULL;
        mach_msg_type_number_t cnt = 0;

        kr = device_read(h, D_READ, rec[i], len[i], &data, &cnt);
        if (kr == KERN_SUCCESS && data != NULL)
            (void)vm_deallocate(mach_task_self(), (vm_address_t)data, cnt);
        ok &= ct36_refused(kr, "device_read", which[i], tname);
        asked++;
    }
    kr = ct36_buffer(device_port, h, &kva, &pa_list, &pa_cnt);
    if (kr != KERN_SUCCESS || pa_cnt < CT36_PAGES) {
        printf("cap_test: [36] WRONG — %s: no %u pages for the physical paths "
               "(kr=%d, %u pages)\n", tname, CT36_PAGES, (int)kr,
               (unsigned)pa_cnt);
        ok = 0;
    } else
        for (i = 0; i < 2; i++) {
            io_buf_len_t got = 0;

            kr = device_read_phys(h, D_READ, rec[i], len[i], pa_list,
                                  i == 0 ? 1 : CT36_PAGES, &got);
            ok &= ct36_refused(kr, "device_read_phys", which[i], tname);
            asked++;
        }

    if (writes && vm_allocate(mach_task_self(), &zeros, CT36_BYTES, TRUE)
                      != KERN_SUCCESS) {
        printf("cap_test: [36] WRONG — %s: no buffer for the writes\n", tname);
        writes = 0;
        ok = 0;
    }
    for (i = 0; writes && i < 2; i++) {
        io_buf_len_t wr = 0;
        unsigned32   size = 4096;
        recnum_t     r = rec[i];

        kr = device_write(h, D_WRITE, rec[i], (io_buf_ptr_t)zeros,
                          (mach_msg_type_number_t)len[i], &wr);
        ok &= ct36_refused(kr, "device_write", which[i], tname);
        kr = device_write_batch(h, D_WRITE, &r, 1, &size, 1,
                                (io_buf_ptr_t)zeros, 4096, &wr);
        ok &= ct36_refused(kr, "device_write_batch", which[i], tname);
        asked += 2;
        if (pa_cnt >= CT36_PAGES) {
            kr = device_write_phys(h, D_WRITE, rec[i], len[i], pa_list,
                                   i == 0 ? 1 : CT36_PAGES, &wr);
            ok &= ct36_refused(kr, "device_write_phys", which[i], tname);
            asked++;
        }
    }
    /*
     * And a batch entry inside the partition that is not a whole number of
     * sectors: an entry is written as whole sectors from its own offset, so
     * the server's fallback read past it, into the page after the client's
     * data when that ended near a page's end.  Refused as a size; without the
     * check the AHCI module writes it padded, to c's first sector, the boot
     * block an ext2 partition leaves unused.
     */
    if (writes) {
        io_buf_len_t wr = 0;
        unsigned32   size = 100;
        recnum_t     r = 0;

        kr = device_write_batch(h, D_WRITE, &r, 1, &size, 1,
                                (io_buf_ptr_t)zeros, 4096, &wr);
        ok &= ct36_refused(kr, "device_write_batch of 100 bytes", "inside it",
                           tname);
        asked++;
    }
    if (zeros != 0)
        (void)vm_deallocate(mach_task_self(), zeros, CT36_BYTES);
    if (kva != 0)
        (void)device_dma_free(device_port, DEVICE_DMA_NO_BDF, kva,
                              CT36_PAGES * 4096);
    if (pa_list != NULL)
        (void)vm_deallocate(mach_task_self(), (vm_address_t)pa_list,
                            pa_cnt * sizeof(vm_address_t));
    ct27_close(h);

    if (ok && writes)
        printf("cap_test: [36] %s: %u requests outside its %u sectors, past "
               "its end and at a block number that wraps, on every path -- "
               "read, write, batch, both physical ones -- and a batch entry "
               "of part of a sector, each refused (#711)\n", tname, asked,
               (unsigned)sectors);
    else if (ok)
        printf("cap_test: [36] %s: %u reads outside its %u sectors, past its "
               "end and at a block number that wraps, copying and physical, "
               "each refused as a range -- the writes are offered on x86-64's "
               "ahci0c only, where a missing check would land them in a "
               "megabyte nobody holds (#711)\n", tname, asked,
               (unsigned)sectors);
    return ok;
}

/*
 * ── [25] Many pages in one request (#537) ─────────────────────────────
 *
 * Every physical request the bundle made was one page -- 649 of 649 lines of
 * the block server's counter, on both targets (02/10): ext_server's only
 * physical read is a page-cache miss, and its readahead reads by copy.  #537's
 * batched ask is for requests of many pages, so this makes them: a 32-page
 * buffer handed to the block server, read into 64 times at 64 places, 128 KB
 * a request, every page compared with what a copying read of the same blocks
 * returns -- an answer that put a page in the wrong place, or a page in none,
 * is WRONG here.  The block server says what the asking cost on this handle:
 * at 1024 and 2048 pages, and when it closes.
 */
#define CT25_PAGES	32
#define CT25_ROUNDS	64

static int
many_pages_in_one_request(mach_port_t device_port, mach_port_t part_port,
                          const char *name)
{
    struct uros_cap        tok, buf_cap;
    security_token_t       null_sec = { { 0, 0 } };
    char                   blob[CAP_TOKEN_MAX];
    mach_port_t            handle = MACH_PORT_NULL;
    kern_return_t          kr = KERN_SUCCESS;
    vm_address_t           kva = 0, uva = 0;
    vm_address_t          *pa_list = NULL;
    mach_msg_type_number_t pa_cnt = 0;
    io_buf_len_t           got = 0;
    uint64_t               region_id = 0;
    const unsigned         bytes = CT25_PAGES * 4096;
    unsigned               r, p, bad_page = 0, done = 0;
    int                    ok = 0;

    /*
     * Read-only, as this arm only reads.  It asked READ | WRITE until #614:
     * ds_device_open_cap() asked every token for both whatever the mode.
     */
    kr = cap_request(RESOURCE_BLK_DEVICE, cap_name_hash(name),
                     CAP_OP_BLK_READ, 0, &tok);
    if (kr != KERN_SUCCESS) {
        printf("cap_test: [25] WRONG — %s is registered and no block "
               "capability was given for it (kr=%d) (#591)\n", name, (int)kr);
        return 0;
    }
    memcpy(blob, &tok, sizeof(tok));
    kr = device_open_cap(part_port, MACH_PORT_NULL, D_READ, null_sec,
                         (char *)name, blob,
                         (mach_msg_type_number_t)sizeof(tok), &handle);
    if (kr != KERN_SUCCESS || handle == MACH_PORT_NULL) {
        printf("cap_test: [25] WRONG — %s is registered and refused the "
               "open (kr=%d) (#591)\n", name, (int)kr);
        return 0;
    }

    kr = device_dma_alloc_sg(device_port, DEVICE_DMA_NO_BDF, CT25_PAGES,
                             mach_task_self(), &kva, &uva, &pa_list, &pa_cnt,
                             &region_id);
    if (kr != KERN_SUCCESS || pa_cnt != CT25_PAGES) {
        printf("cap_test: [25] WRONG — no %u-page buffer to read %s into "
               "(kr=%d, %u pages) (#591)\n", CT25_PAGES, name, (int)kr,
               (unsigned)pa_cnt);
        if (pa_list != NULL)
            (void)vm_deallocate(mach_task_self(), (vm_address_t)pa_list,
                                pa_cnt * sizeof(vm_address_t));
        (void)device_close(handle);
        (void)mach_port_deallocate(mach_task_self(), handle);
        return 0;
    }

    memset(&buf_cap, 0, sizeof(buf_cap));
    kr = cap_request(RESOURCE_DMA_BUFFER, region_id,
                     CAP_OP_DMA_DEVICE_READ | CAP_OP_DMA_DEVICE_WRITE,
                     0, &buf_cap);
    if (kr == KERN_SUCCESS)
        kr = ct_register_dma(handle, &buf_cap);
    if (kr != KERN_SUCCESS) {
        printf("cap_test: [25] WRONG — %s: the buffer was not handed over "
               "(kr=%d) (#591)\n", name, (int)kr);
        goto out;
    }

    for (r = 0; r < CT25_ROUNDS; r++) {
        recnum_t rec = (recnum_t)(r * (bytes / 512));
        io_buf_ptr_t copy = NULL;
        mach_msg_type_number_t copied = 0;

        /* A fill of its own each round: last round's bytes cannot pass. */
        memset((void *)uva, (int)((r & 0xFF) ^ 0x5A), bytes);
        got = 0;
        kr = device_read_phys(handle, D_READ, rec, bytes, pa_list, pa_cnt,
                              &got);
        if (kr != KERN_SUCCESS || got != bytes)
            break;
        kr = device_read(handle, D_READ, rec, bytes, &copy, &copied);
        if (kr != KERN_SUCCESS || copied != bytes) {
            if (copy != NULL && copied > 0)
                (void)vm_deallocate(mach_task_self(), (vm_offset_t)copy,
                                    copied);
            break;
        }
        for (p = 0; p < CT25_PAGES; p++)
            if (memcmp((char *)uva + p * 4096, (char *)copy + p * 4096,
                       4096) != 0)
                break;
        (void)vm_deallocate(mach_task_self(), (vm_offset_t)copy, copied);
        if (p != CT25_PAGES) {
            bad_page = p;
            break;
        }
        done++;
    }

    if (done == CT25_ROUNDS) {
        printf("cap_test: [25] %s: %u reads of %u pages each, every page "
               "what a copying read of the same blocks returns — the block "
               "server's lines for this handle say what asking cost (#537)\n",
               name, CT25_ROUNDS, CT25_PAGES);
        ok = 1;
    } else if (kr != KERN_SUCCESS || got != bytes)
        printf("cap_test: [25] WRONG — %s: read %u of %u refused or short "
               "(kr=%d, %u of %u bytes)\n", name, done + 1, CT25_ROUNDS,
               (int)kr, (unsigned)got, bytes);
    else
        printf("cap_test: [25] WRONG — %s: read %u of %u put page %u where a "
               "copying read of the same blocks disagrees\n", name, done + 1,
               CT25_ROUNDS, bad_page);

out:
    (void)device_dma_free(device_port, DEVICE_DMA_NO_BDF, kva, bytes);
    (void)vm_deallocate(mach_task_self(), (vm_address_t)pa_list,
                        pa_cnt * sizeof(vm_address_t));
    (void)device_close(handle);
    (void)mach_port_deallocate(mach_task_self(), handle);
    return ok;
}

/*
 * #712: the list's shape, which both drivers take on trust (block_device.c,
 * blk_phys_list()).  The buffer is two contiguous pages, so that whatever
 * crosses a page boundary lands in this task's memory, where it can be seen.
 *
 * - An address 0x800 into the first page, asked for 4096 bytes, is refused:
 *   D_INVALID_SIZE, before the kernel is asked, with the second page as it
 *   was.  Accepted, its last 0x800 bytes land in the second page -- which,
 *   were the buffer not contiguous, could be anybody's.
 * - Both pages for 4096 bytes, one page more than the bytes, is served from
 *   the first page, and the controller answers a read after it.  virtio built
 *   a descriptor of length 0 for the second page, and QEMU marks a device
 *   broken at that: every request after it timed out, the next read too.
 */
static int
ct14_list_shape(mach_port_t device_port, mach_port_t handle, const char *name)
{
    struct uros_cap        buf_cap;
    vm_address_t           kva = 0, uva = 0, pa = 0, pages[2];
    uint64_t               region_id = 0;
    io_buf_len_t           got = 0, again = 0;
    kern_return_t          kr, kr2;
    unsigned char         *second;
    unsigned int           i, landed = 0;
    unsigned               magic;
    int                    ok = 0;

    kr = device_dma_alloc(device_port, DEVICE_DMA_NO_BDF, 8192, &kva, &pa,
                          &region_id);
    if (kr != KERN_SUCCESS) {
        printf("cap_test: [14] WRONG — no buffer of two contiguous pages to "
               "ask %s with (kr=%d) (#712)\n", name, (int)kr);
        return 0;
    }
    kr = device_dma_map_user(device_port, kva, 8192, mach_task_self(), &uva);
    if (kr == KERN_SUCCESS) {
        memset(&buf_cap, 0, sizeof(buf_cap));
        kr = cap_request(RESOURCE_DMA_BUFFER, region_id,
                         CAP_OP_DMA_DEVICE_READ | CAP_OP_DMA_DEVICE_WRITE,
                         0, &buf_cap);
    }
    if (kr == KERN_SUCCESS)
        kr = ct_register_dma(handle, &buf_cap);
    if (kr != KERN_SUCCESS) {
        printf("cap_test: [14] WRONG — %s: the buffer of two contiguous pages "
               "was not mapped or not handed over (kr=%d) (#712)\n",
               name, (int)kr);
        (void)device_dma_free(device_port, DEVICE_DMA_NO_BDF, kva, 8192);
        return 0;
    }
    second = (unsigned char *)uva + 4096;

    /* An address 0x800 into the first page, and a page's worth of bytes. */
    memset((void *)uva, 0xA5, 8192);
    pages[0] = pa + 0x800;
    kr = device_read_phys(handle, D_READ, 0, 4096, pages, 1, &got);
    for (i = 0; i < 4096; i++)
        if (second[i] != 0xA5)
            landed++;
    if (kr != D_INVALID_SIZE || landed != 0) {
        printf("cap_test: [14] WRONG — %s answered kr=%d (%u bytes read) to "
               "an address 0x800 into its page for 4096 bytes, not "
               "D_INVALID_SIZE, and %u bytes of the page after the buffer's "
               "first changed: the transfer was not refused, and what crosses "
               "a page boundary lands in the next physical page (#712)\n",
               name, (int)kr, (unsigned)got, landed);
    } else {
        printf("cap_test: [14] %s refused an address 0x800 into its page "
               "(D_INVALID_SIZE), and the page after it is as it was — a "
               "list's addresses are page-aligned (#712)\n", name);

        /* Both pages, and one page's worth of bytes. */
        memset((void *)uva, 0, 8192);
        pages[0] = pa;
        pages[1] = pa + 4096;
        got = 0;
        kr = device_read_phys(handle, D_READ, 0, 4096, pages, 2, &got);
        magic = (unsigned)(((unsigned char *)uva)[1080])
              | ((unsigned)(((unsigned char *)uva)[1081]) << 8);
        kr2 = device_read_phys(handle, D_READ, 0, 4096, pages, 1, &again);

        if (kr != KERN_SUCCESS || got != 4096 || magic != 0xEF53u)
            printf("cap_test: [14] WRONG — %s did not serve 4096 bytes "
                   "through a list one page longer than them: kr=%d, %u "
                   "bytes, +1080 holds 0x%x rather than 0xef53 (#712)\n",
                   name, (int)kr, (unsigned)got, magic);
        else if (kr2 != KERN_SUCCESS || again != 4096)
            printf("cap_test: [14] WRONG — %s served a list one page longer "
                   "than its bytes, and then did not answer a plain read "
                   "(kr=%d, %u bytes): the controller stopped after it "
                   "(#712)\n", name, (int)kr2, (unsigned)again);
        else {
            io_buf_ptr_t           data = NULL;
            mach_msg_type_number_t cnt = 0;
            kern_return_t          n1, n2, n3;

            printf("cap_test: [14] %s read 4096 bytes through a list one page "
                   "longer than them, from the first page, and answered the "
                   "next read — the list is trimmed to the bytes (#712)\n",
                   name);

            /*
             * And a count of -1, on the paths whose count is signed: rounded
             * up in unsigned arithmetic it was 0 sectors, which every range
             * passes (#711).  device_write's and the batch's counts are MIG's
             * own, unsigned.
             */
            n1 = device_read(handle, D_READ, 0, (io_buf_len_t)-1, &data, &cnt);
            if (n1 == KERN_SUCCESS && data != NULL && cnt != 0)
                (void)vm_deallocate(mach_task_self(), (vm_address_t)data, cnt);
            n2 = device_read_phys(handle, D_READ, 0, (io_buf_len_t)-1, pages,
                                  1, &got);
            n3 = device_write_phys(handle, D_WRITE, 0, (io_buf_len_t)-1, pages,
                                   1, &got);
            if (n1 != D_INVALID_SIZE || n2 != D_INVALID_SIZE
                || n3 != D_INVALID_SIZE)
                printf("cap_test: [14] WRONG — %s answered a count of -1 with "
                       "kr=%d (device_read), %d (device_read_phys) and %d "
                       "(device_write_phys), not D_INVALID_SIZE on each "
                       "(#712)\n", name, (int)n1, (int)n2, (int)n3);
            else {
                printf("cap_test: [14] %s refused a count of -1 on "
                       "device_read, device_read_phys and device_write_phys, "
                       "D_INVALID_SIZE each (#712)\n", name);
                ok = 1;
            }
        }
    }

    (void)device_dma_free(device_port, DEVICE_DMA_NO_BDF, kva, 8192);
    return ok;
}

static int
the_bytes_must_fit_the_pages(mach_port_t device_port, mach_port_t part_port,
                             const char *name)
{
    struct uros_cap        tok, buf_cap;
    security_token_t       null_sec = { { 0, 0 } };
    char                   blob[CAP_TOKEN_MAX];
    mach_port_t            handle = MACH_PORT_NULL;
    kern_return_t          kr;
    vm_address_t           kva = 0, uva = 0;
    vm_address_t          *pa_list = NULL;
    mach_msg_type_number_t pa_cnt = 0;
    io_buf_len_t           got = 0;
    uint64_t               region_id = 0;
    unsigned               magic;
    int                    ok = 0;

    /*
     * 🔴 A REFUSAL HERE IS WRONG, NOT AN ARM THAT DID NOT RUN (#591).  The
     * partition is registered -- an absent one never reaches this function --
     * so a capability, an open or a page refused is the path failing.  Each of
     * these said "DID NOT RUN" and returned success, and an arm that never ran
     * read as one that passed.
     */
    kr = cap_request(RESOURCE_BLK_DEVICE, cap_name_hash(name),
                     CAP_OP_BLK_READ | CAP_OP_BLK_WRITE, 0, &tok);
    if (kr != KERN_SUCCESS) {
        printf("cap_test: [14] WRONG — %s is registered and no block "
               "capability was given for it (kr=%d)\n", name, (int)kr);
        return 0;
    }

    memcpy(blob, &tok, sizeof(tok));
    kr = device_open_cap(part_port, MACH_PORT_NULL, D_READ | D_WRITE,
                         null_sec, (char *)name, blob,
                         (mach_msg_type_number_t)sizeof(tok), &handle);
    if (kr != KERN_SUCCESS || handle == MACH_PORT_NULL) {
        printf("cap_test: [14] WRONG — %s is registered and refused the "
               "open (kr=%d)\n", name, (int)kr);
        return 0;
    }

    kr = device_dma_alloc_sg(device_port, DEVICE_DMA_NO_BDF, 1,
                             mach_task_self(), &kva, &uva, &pa_list, &pa_cnt,
                             &region_id);
    if (kr != KERN_SUCCESS || pa_cnt != 1) {
        printf("cap_test: [14] WRONG — no scatter-gather page to read %s "
               "into (kr=%d, %u pages)\n", name, (int)kr, (unsigned)pa_cnt);
        if (pa_list != NULL)
            (void)vm_deallocate(mach_task_self(), (vm_address_t)pa_list,
                                pa_cnt * sizeof(vm_address_t));
        (void)device_close(handle);
        (void)mach_port_deallocate(mach_task_self(), handle);
        return 0;
    }

    memset(&buf_cap, 0, sizeof(buf_cap));
    kr = cap_request(RESOURCE_DMA_BUFFER, region_id,
                     CAP_OP_DMA_DEVICE_READ | CAP_OP_DMA_DEVICE_WRITE,
                     0, &buf_cap);
    if (kr == KERN_SUCCESS)
        kr = ct_register_dma(handle, &buf_cap);
    if (kr != KERN_SUCCESS) {
        printf("cap_test: [14] WRONG — %s: the buffer was not handed "
               "over (kr=%d)\n", name, (int)kr);
        goto out;
    }

    /* One page, one page's worth of bytes: the request that fits. */
    memset((void *)uva, 0, 4096);
    kr = device_read_phys(handle, D_READ, 0, 4096, pa_list, pa_cnt, &got);
    magic = (unsigned)(((unsigned char *)uva)[1080])
          | ((unsigned)(((unsigned char *)uva)[1081]) << 8);

    if (kr != KERN_SUCCESS || got != 4096 || magic != 0xEF53u) {
        printf("cap_test: [14] WRONG — %s refused a request its pages DO "
               "cover: kr=%d, %u bytes, +1080 holds 0x%x rather than "
               "0xef53\n", name, (int)kr, (unsigned)got, magic);
        goto out;
    }
    printf("cap_test: [14] %s moved 4096 bytes into one page — the covered "
           "request works, so a refusal below is about the size and not "
           "about the path\n", name);

    /*
     * Two pages' worth of bytes, one page offered.  The drive would be told
     * to move sixteen sectors into a table describing four thousand bytes.
     */
    memset((void *)uva, 0, 4096);
    got = 0;
    kr = device_read_phys(handle, D_READ, 0, 8192, pa_list, pa_cnt, &got);

    if (kr == KERN_SUCCESS) {
        printf("cap_test: [14] WRONG — %s accepted 8192 bytes into %u page "
               "and reported %u bytes read: the transfer that happened is "
               "smaller than the one that was asked for\n",
               name, (unsigned)pa_cnt, (unsigned)got);
        goto out;
    }

    printf("cap_test: [14] %s refused 8192 bytes into %u page (kr=%d) — the "
           "page list has to cover the byte count\n",
           name, (unsigned)pa_cnt, (int)kr);
    ok = ct14_list_shape(device_port, handle, name);	/* #712 */

out:
    (void)device_dma_free(device_port, DEVICE_DMA_NO_BDF, kva, 4096);
    (void)vm_deallocate(mach_task_self(), (vm_address_t)pa_list,
                        pa_cnt * sizeof(vm_address_t));
    (void)device_close(handle);
    (void)mach_port_deallocate(mach_task_self(), handle);
    return ok;
}

/*
 * ── [14]'s write half, on the partition scratch_target() chose ────────────
 *
 * The refusal above is the same code on both paths, but the ADDRESSES are
 * not: the read half maps every page through the kernel before handing it to
 * the controller and the write half did not, so only a transfer that actually
 * happens can tell whether the write half is speaking the same language.
 * Read and write must agree about one block, which needs no oracle outside
 * the pair.
 *
 * 🔴 AND THE BLOCK IS PUT BACK WHENEVER A WRITE WAS ASKED FOR (#596).  The put
 * back was skipped when the write was refused or short -- a short write may
 * have written some of it -- and its own result was thrown away.  Now it runs
 * after every write asked for, and is read again: a block that does not read
 * as it did before the test is WRONG, and says it may still hold the pattern.
 */

/* Read, write the pattern, read back, put back, read again: 1 or 0. */
static int
ct14_write_and_put_back(mach_port_t device_port, mach_port_t handle,
                        const char *tname, recnum_t block)
{
    static unsigned char   saved[4096];
    struct uros_cap        buf_cap;
    vm_address_t           kva = 0, uva = 0;
    vm_address_t          *pa_list = NULL;
    mach_msg_type_number_t pa_cnt = 0;
    uint64_t               region_id = 0;
    io_buf_len_t           got = 0, wrote = 0, put = 0;
    kern_return_t          kr, wkr, pkr;
    unsigned int           i;
    int                    same = 1, back = 1, ok = 0;

    kr = device_dma_alloc_sg(device_port, DEVICE_DMA_NO_BDF, 1,
                             mach_task_self(), &kva, &uva, &pa_list, &pa_cnt,
                             &region_id);
    if (kr != KERN_SUCCESS || pa_cnt != 1) {
        printf("cap_test: [14] WRONG — no scatter-gather page to write %s "
               "through (kr=%d, %u pages)\n", tname, (int)kr,
               (unsigned)pa_cnt);
        if (pa_list != NULL)
            (void)vm_deallocate(mach_task_self(), (vm_address_t)pa_list,
                                pa_cnt * sizeof(vm_address_t));
        return 0;
    }
    memset(&buf_cap, 0, sizeof(buf_cap));
    kr = cap_request(RESOURCE_DMA_BUFFER, region_id,
                     CAP_OP_DMA_DEVICE_READ | CAP_OP_DMA_DEVICE_WRITE, 0,
                     &buf_cap);
    if (kr == KERN_SUCCESS)
        kr = ct_register_dma(handle, &buf_cap);
    if (kr != KERN_SUCCESS)
        printf("cap_test: [14] WRONG — %s: the buffer was not handed over "
               "(kr=%d)\n", tname, (int)kr);
    else {
        memset((void *)uva, 0, 4096);
        kr = device_read_phys(handle, D_READ, block, 4096, pa_list, pa_cnt,
                              &got);
        if (kr != KERN_SUCCESS || got != 4096)
            printf("cap_test: [14] WRONG — %s could not read block %u, so "
                   "nothing was written (kr=%d, %u bytes)\n", tname,
                   (unsigned)block, (int)kr, (unsigned)got);
        else {
            memcpy(saved, (const void *)uva, 4096);
            for (i = 0; i < 4096; i++)
                ((unsigned char *)uva)[i] = (unsigned char)(i * 7u + 0x5Au);
            wkr = device_write_phys(handle, D_WRITE, block, 4096, pa_list,
                                    pa_cnt, &wrote);

            memset((void *)uva, 0, 4096);
            kr = device_read_phys(handle, D_READ, block, 4096, pa_list,
                                  pa_cnt, &got);
            for (i = 0; i < 4096 && same; i++)
                if (((unsigned char *)uva)[i]
                    != (unsigned char)(i * 7u + 0x5Au))
                    same = 0;
            if (kr != KERN_SUCCESS)
                same = 0;

            /* Put back after any write asked for, and read again. */
            memcpy((void *)uva, saved, 4096);
            pkr = device_write_phys(handle, D_WRITE, block, 4096, pa_list,
                                    pa_cnt, &put);
            memset((void *)uva, 0, 4096);
            kr = device_read_phys(handle, D_READ, block, 4096, pa_list,
                                  pa_cnt, &got);
            if (pkr != KERN_SUCCESS || put != 4096)
                back = 0;
            else if (kr != KERN_SUCCESS
                     || memcmp((const void *)uva, saved, 4096) != 0)
                back = -1;

            if (wkr != KERN_SUCCESS || wrote != 4096)
                printf("cap_test: [14] WRONG — %s refused a covered "
                       "physical write of block %u (kr=%d, %u bytes)\n",
                       tname, (unsigned)block, (int)wkr, (unsigned)wrote);
            else if (!same)
                printf("cap_test: [14] WRONG — %s read back something else "
                       "after a physical write of block %u (kr=%d)\n",
                       tname, (unsigned)block, (int)kr);
            else
                ok = 1;
            /* Two failures, said apart: refused, or said done and not. */
            if (back == 0) {
                printf("cap_test: [14] WRONG — %s: putting block %u back "
                       "was refused or short (kr=%d, %u bytes), and it may "
                       "still hold the test pattern (#596)\n", tname,
                       (unsigned)block, (int)pkr, (unsigned)put);
                ok = 0;
            } else if (back < 0) {
                printf("cap_test: [14] WRONG — %s: block %u was put back "
                       "(%u bytes) and does not read as it did before the "
                       "test (kr=%d), so it may still hold the test pattern "
                       "(#596)\n", tname, (unsigned)block, (unsigned)put,
                       (int)kr);
                ok = 0;
            } else if (ok)
                printf("cap_test: [14] %s wrote block %u through physical "
                       "addresses, read the same bytes back, and put the "
                       "block back as it was — the write half's addresses "
                       "reach the disk (#596)\n", tname, (unsigned)block);
        }
    }
    (void)device_dma_free(device_port, DEVICE_DMA_NO_BDF, kva, 4096);
    (void)vm_deallocate(mach_task_self(), (vm_address_t)pa_list,
                        pa_cnt * sizeof(vm_address_t));
    return ok;
}

/*
 * The write half on `tport': 1 passed, 0 WRONG, -1 not attempted (said).
 * Who holds the partition is asked again through this task's own handle, the
 * moment before writing: scratch_target() asked before the handle existed.
 */
static int
the_write_half(mach_port_t device_port, mach_port_t tport, const char *tname)
{
    struct uros_cap  tok;
    security_token_t null_sec = { { 0, 0 } };
    char             blob[CAP_TOKEN_MAX];
    mach_port_t      handle = MACH_PORT_NULL;
    unsigned         open = 0, writing = 0;
    recnum_t         block = 0;
    kern_return_t    kr;
    int              ok;

    kr = cap_request(RESOURCE_BLK_DEVICE, cap_name_hash(tname),
                     CAP_OP_BLK_READ | CAP_OP_BLK_WRITE, 0, &tok);
    if (kr != KERN_SUCCESS) {
        printf("cap_test: [14] WRONG — %s is registered and no block "
               "capability was given for it (kr=%d)\n", tname, (int)kr);
        return 0;
    }
    memcpy(blob, &tok, sizeof(tok));
    kr = device_open_cap(tport, MACH_PORT_NULL, D_READ | D_WRITE, null_sec,
                         (char *)tname, blob,
                         (mach_msg_type_number_t)sizeof(tok), &handle);
    if (kr != KERN_SUCCESS || handle == MACH_PORT_NULL) {
        printf("cap_test: [14] WRONG — %s is registered and refused the open "
               "(kr=%d)\n", tname, (int)kr);
        return 0;
    }

    if (!ct_holders(handle, &open, &writing)) {
        printf("cap_test: [14] %s: the block server would not say who holds "
               "it now — the write is not attempted (#596)\n", tname);
        ok = -1;
    } else if (open != 0) {
        printf("cap_test: [14] %s: %u other handle%s opened it since it was "
               "chosen — the write is not attempted (#596)\n", tname, open,
               open == 1 ? "" : "s");
        ok = -1;
    } else if (!ct_last_block(handle, &block)) {
        printf("cap_test: [14] WRONG — %s did not say its size, so it has no "
               "last page to write (#596)\n", tname);
        ok = 0;
    } else
        ok = ct14_write_and_put_back(device_port, handle, tname, block);

    (void)device_close(handle);
    (void)mach_port_deallocate(mach_task_self(), handle);
    return ok;
}

/*
 * ── [18] The PCI configuration ports are the kernel's (#597) ─────────
 *
 * The configuration mechanism is an address port and a data port, and the
 * kernel keeps the pair whole under pci_cfg_port_lock.  A task reaching the
 * ports could drive the pair as two RPCs, outside that lock, and its access
 * would land on whatever another processor addressed in between -- the race
 * that made the HAL count a device that is not there.  So the claim, the read
 * and the write must all refuse them.
 *
 * The claim in three shapes, as io_claim_race [5] asks of the rulers: the
 * whole window, the data port alone, and a range reaching 0xCF8 from below;
 * anything granted is given straight back.  Then a READ of each port, which
 * needs no claim: that was the route left open when only the claim refused
 * them.  Then 0x10CFC, which the kernel cut to 0xCFC before any check saw it
 * as reserved, and 0x61, the 8254's gate, which the same refusal keeps
 * (#508); not 0x40, whose read, if the refusal were missing, would move the
 * counter's byte flip-flop under i386's clock, which reads channel 0 as a
 * latch command and two one-byte reads.  No write is tried -- if the refusal
 * were missing, writing 0xCF8 would be the race itself -- and the write RPC
 * asks the same checks as the read.
 *
 * #620: the ISA DMA controller, which a task could program to move bytes to
 * physical memory, claimed whole, by one register, from below, and by one
 * page register; and read at the two status registers and a page register,
 * which move no byte flip-flop -- the address and count registers would.
 */
static int
the_pci_config_ports_are_the_kernels(mach_port_t device_port)
{
    static const struct {
        unsigned int port;
        unsigned int count;
    } ask[] = {
        { 0xCF8, 8 },   /* the address and the data */
        { 0xCFC, 1 },   /* the data port alone */
        { 0xCF4, 5 },   /* from below, reaching the address port */
        { 0x70,  2 },   /* the CMOS, whose index is the NMI mask (#599) */
        { 0x20,  2 },   /* the master 8259 (#599) */
        { 0xA0,  2 },   /* the slave 8259 (#599) */
        { 0x4D0, 2 },   /* the 8259s' edge/level registers (#599) */
        { 0x00,  16 },  /* the first 8237 DMA controller (#620) */
        { 0x0A,  1 },   /* its mask register alone (#620) */
        { 0xBE,  4 },   /* from below, reaching the second 8237 (#620) */
        { 0x87,  1 },   /* channel 0's page register alone (#620) */
    };
    static const struct {
        unsigned int  port;
        unsigned int  size;
        kern_return_t want;
    } read_at[] = {
        { 0xCF8,   4, KERN_NO_ACCESS },          /* the address port */
        { 0xCFC,   4, KERN_NO_ACCESS },          /* the data port */
        { 0x10CFC, 4, KERN_INVALID_ARGUMENT },   /* 0xCFC above 16 bits */
        { 0x61,    1, KERN_NO_ACCESS },          /* the 8254's gate (#508) */
        { 0x71,    1, KERN_NO_ACCESS },          /* the CMOS data (#599) */
        { 0x21,    1, KERN_NO_ACCESS },          /* the 8259's mask (#599) */
        { 0x08,    1, KERN_NO_ACCESS },          /* the first 8237's status (#620) */
        { 0xD0,    1, KERN_NO_ACCESS },          /* the second 8237's status (#620) */
        { 0x81,    1, KERN_NO_ACCESS },          /* channel 2's page register (#620) */
    };
    unsigned int  i, released, klog_from, data, bad = 0;
    kern_return_t kr;

    for (i = 0; i < sizeof(ask) / sizeof(ask[0]); i++) {
        kr = device_io_port_claim(device_port, ask[i].port, ask[i].count,
                                  &released, &klog_from);
        if (kr == KERN_NO_ACCESS)
            continue;
        bad++;
        if (kr == KERN_SUCCESS) {
            (void) device_io_port_unclaim(device_port, ask[i].port);
            printf("cap_test: [18] WRONG — a claim of 0x%x..0x%x was "
                   "GRANTED, and it covers ports the kernel keeps "
                   "(#597, #599)\n", ask[i].port,
                   ask[i].port + ask[i].count - 1);
        } else
            printf("cap_test: [18] WRONG — a claim of 0x%x..0x%x was "
                   "refused with kr=%d, not KERN_NO_ACCESS\n", ask[i].port,
                   ask[i].port + ask[i].count - 1, (int)kr);
    }
    for (i = 0; i < sizeof(read_at) / sizeof(read_at[0]); i++) {
        kr = device_io_port_read(device_port, read_at[i].port,
                                 read_at[i].size, &data);
        if (kr == read_at[i].want)
            continue;
        bad++;
        printf("cap_test: [18] WRONG — a read of 0x%x answered kr=%d%s, "
               "not %d: a task reaches a port the kernel keeps\n",
               read_at[i].port, (int)kr,
               kr == KERN_SUCCESS ? " (it was served)" : "",
               (int)read_at[i].want);
    }
    if (bad != 0)
        return 0;

    /* #802: two lines, neither past the console's 256 bytes. */
    printf("cap_test: [18] claims of 0xcf8..0xcff, 0xcfc alone, "
           "0xcf4..0xcf8, the CMOS, both 8259s and the ELCR, the 8237s and "
           "their page registers refused\n");
    printf("cap_test: [18] and reads of 0xcf8, 0xcfc, 0x61, 0x71, 0x21, 0x8, "
           "0xd0, 0x81 and 0x10cfc refused — the claim and read RPCs keep "
           "the ports the kernel keeps (#508, #597, #599, #620)\n");
    return 1;
}

/*
 * ── [28] A port no claim covers is refused (#620) ─────────────────────
 *
 * Holding the master device port used to reach every I/O port that no claim
 * covered.  Now a task reaches only what it claimed, every byte of the
 * access.  COM4's scratch register, 0x2EF: no driver here claims it, it is
 * outside COM1's window, and it is only ever READ, so nothing is disturbed
 * whatever answers it -- io_claim_race races on COM3, char_test asks COM2.
 *
 *   - read without a claim: refused with KERN_NO_ACCESS;
 *   - claimed, and read again: answered -- the claim is the way in, so the
 *     refusal above was about the claim and not about the port;
 *   - still claimed, two bytes from it, 0x2EF..0x2F0: refused, because
 *     0x2F0 is nobody's.
 *
 * Then the claim is given back.
 *
 * The claim takes one of the kernel's four legacy slots: beside io_claim_race's
 * rounds it waits for one that they gave back (#1105).
 */
static int
a_port_no_claim_covers_is_refused(mach_port_t device_port)
{
    const unsigned int port = 0x2EF;
    unsigned int data = 0, released = 0, klog_from = 0;
    kern_return_t bare, claim, claimed, wide;

    bare = device_io_port_read(device_port, port, 1, &data);
    claim = device_io_port_claim(device_port, port, 1, &released, &klog_from);
    if (claim != KERN_SUCCESS) {
        printf("cap_test: [28] WRONG — a claim of 0x%x alone was refused "
               "with kr=%d, so the way in cannot be shown (#620)\n", port,
               (int)claim);
        return 0;
    }
    claimed = device_io_port_read(device_port, port, 1, &data);
    wide = device_io_port_read(device_port, port, 2, &data);
    (void) device_io_port_unclaim(device_port, port);

    if (bare == KERN_NO_ACCESS && claimed == KERN_SUCCESS
        && wide == KERN_NO_ACCESS) {
        printf("cap_test: [28] a read of 0x%x refused without a claim and "
               "answered with one, and 0x%x..0x%x refused past it — a port "
               "is reached through its claim, every byte (#620)\n", port,
               port, port + 1);
        return 1;
    }
    printf("cap_test: [28] WRONG — 0x%x read without a claim kr=%d (want "
           "%d), with one kr=%d (want 0), and 0x%x..0x%x with one kr=%d "
           "(want %d) (#620)\n", port, (int)bare, (int)KERN_NO_ACCESS,
           (int)claimed, port, port + 1, (int)wide, (int)KERN_NO_ACCESS);
    return 0;
}

/*
 * ── [22] A buffer is freed by its owner, whole, once (#599) ───────────────
 *
 * device_dma_free checked neither: an address that was no region's was
 * ignored by the drop and kmem_free ran on it anyway, a region could be freed
 * at half its size, and twice.  So any holder of the master port freed kernel
 * memory it named.  The kernel now answers KERN_INVALID_ARGUMENT for a size
 * that is not the allocation's -- and frees nothing, which the capability
 * cap_server still issues for the region shows -- 0 for the right free, and
 * KERN_INVALID_ADDRESS for the second.  Another task's region is
 * dma_reclaim_test's to show, since it takes two tasks.
 */
static int
a_buffer_is_freed_whole_and_once(mach_port_t device_port)
{
    kern_return_t   kr, kr_half, kr_alive, kr_whole, kr_again;
    vm_address_t    kva = 0, uva = 0;
    vm_address_t   *pa_list = NULL;
    mach_msg_type_number_t pa_cnt = 0;
    uint64_t        region_id = 0;
    struct uros_cap tok;

    kr = device_dma_alloc_sg(device_port, DEVICE_DMA_NO_BDF, 2,
                             mach_task_self(), &kva, &uva, &pa_list, &pa_cnt,
                             &region_id);
    if (pa_list != NULL)
        (void)vm_deallocate(mach_task_self(), (vm_address_t)pa_list,
                            pa_cnt * sizeof(vm_address_t));
    if (kr != KERN_SUCCESS) {
        printf("cap_test: [22] WRONG — no two-page buffer (kr=%d), so the "
               "arm did not run: a buffer is freed whole and once\n",
               (int)kr);
        return 0;
    }

    kr_half = device_dma_free(device_port, DEVICE_DMA_NO_BDF, kva, 4096);
    memset(&tok, 0, sizeof(tok));
    kr_alive = cap_request(RESOURCE_DMA_BUFFER, region_id,
                           CAP_OP_DMA_DEVICE_READ, 0, &tok);
    kr_whole = kr_half == KERN_SUCCESS ? KERN_SUCCESS
             : device_dma_free(device_port, DEVICE_DMA_NO_BDF, kva, 8192);
    kr_again = device_dma_free(device_port, DEVICE_DMA_NO_BDF, kva, 8192);

    if (kr_half != KERN_INVALID_ARGUMENT || kr_alive != KERN_SUCCESS ||
        kr_whole != KERN_SUCCESS || kr_again != KERN_INVALID_ADDRESS) {
        printf("cap_test: [22] WRONG — a 2-page buffer freed at 1 page %d, "
               "then its capability %d, the whole free %d, a second free %d; "
               "want %d, 0, 0, %d\n", (int)kr_half, (int)kr_alive,
               (int)kr_whole, (int)kr_again, (int)KERN_INVALID_ARGUMENT,
               (int)KERN_INVALID_ADDRESS);
        return 0;
    }
    printf("cap_test: [22] a 2-page buffer freed at 1 page refused (kr=%d), "
           "still issuable (kr=%d); whole free %d, again %d — freed by its "
           "owner, whole, once\n", (int)kr_half, (int)kr_alive,
           (int)kr_whole, (int)kr_again);
    return 1;
}

/*
 * ── [23] A free takes back the buffer's mapping, not the address (#599) ───
 *
 * The drop of a region removed the owner's user mapping by address, whatever
 * occupied it by then -- and the AHCI driver deallocates its buffers' user
 * mappings before it frees them.  So a task that gave the range back and
 * mapped something else there lost that instead.  This deallocates a buffer's
 * mapping, maps a page of its own at the same address, writes 0x5A, frees the
 * buffer, and reads the page back: it must still be there, still 0x5A.
 */
static int
a_free_takes_its_mapping_not_the_address(mach_port_t device_port)
{
    kern_return_t   kr, kr_free, kr_read;
    vm_address_t    kva = 0, uva = 0, mine;
    vm_address_t   *pa_list = NULL;
    mach_msg_type_number_t pa_cnt = 0, got = 0;
    uint64_t        region_id = 0;
    vm_offset_t     data = 0;
    unsigned char   seen = 0;

    kr = device_dma_alloc_sg(device_port, DEVICE_DMA_NO_BDF, 1,
                             mach_task_self(), &kva, &uva, &pa_list, &pa_cnt,
                             &region_id);
    if (pa_list != NULL)
        (void)vm_deallocate(mach_task_self(), (vm_address_t)pa_list,
                            pa_cnt * sizeof(vm_address_t));
    if (kr != KERN_SUCCESS) {
        printf("cap_test: [23] a free takes its own mapping — WRONG, no "
               "buffer (kr=%d) (#591)\n", (int)kr);
        return 0;
    }

    (void)vm_deallocate(mach_task_self(), uva, 4096);
    mine = uva;
    kr = vm_allocate(mach_task_self(), &mine, 4096, FALSE);
    if (kr != KERN_SUCCESS || mine != uva) {
        printf("cap_test: [23] a free takes its own mapping — WRONG, the "
               "address was not given back to this task (kr=%d) (#591)\n",
               (int)kr);
        (void)device_dma_free(device_port, DEVICE_DMA_NO_BDF, kva, 4096);
        return 0;
    }
    *(volatile unsigned char *)mine = 0x5A;

    kr_free = device_dma_free(device_port, DEVICE_DMA_NO_BDF, kva, 4096);
    kr_read = vm_read(mach_task_self(), mine, 4096, &data, &got);
    if (kr_read == KERN_SUCCESS) {
        seen = *(unsigned char *)data;
        (void)vm_deallocate(mach_task_self(), data, got);
    }
    (void)vm_deallocate(mach_task_self(), mine, 4096);

    if (kr_free != KERN_SUCCESS || kr_read != KERN_SUCCESS || seen != 0x5A) {
        printf("cap_test: [23] WRONG — a buffer freed after its range was "
               "remapped: free %d, the new page's read %d holding 0x%x — the "
               "free took an address no longer the buffer's\n",
               (int)kr_free, (int)kr_read, (unsigned)seen);
        return 0;
    }
    printf("cap_test: [23] a buffer freed after its range was remapped (free "
           "kr=%d): the new page still reads (kr=%d) 0x%x — the free took the "
           "mapping, not the address\n", (int)kr_free, (int)kr_read,
           (unsigned)seen);
    return 1;
}

static int
a_device_has_one_driver(mach_port_t device_port)
{
    kern_return_t kr;
    natural_t     bdf, by_other = 0;
    int           claimed = 0;
    vm_address_t  kva = 0, dma = 0;
    uint64_t      region = 0;

    /*
     * Bus zero, every function: whichever device the block server reached
     * first is the one this borrows.  Found by search and not by a constant,
     * because which slot a controller lands in is a property of the board and
     * this runs on more than one.
     */
    for (bdf = 0; bdf < 0x100; bdf++) {
        kr = device_dma_owned(device_port, bdf, &by_other);
        if (kr == KERN_SUCCESS && by_other) {
            claimed = 1;
            break;
        }
    }

    if (!claimed) {
        printf("cap_test: [11] a device has one driver — NOT ASKED, "
               "nothing on bus 0 is driven by another task yet (#591)\n");
        return 1;
    }

    kr = device_dma_alloc(device_port, bdf, 4096, &kva, &dma, &region);
    if (kr == KERN_SUCCESS) {
        printf("cap_test: [11] WRONG — this task mapped memory for "
               "%02x:%02x.%u, which another task drives\n",
               (unsigned)(bdf >> 8), (unsigned)((bdf >> 3) & 0x1F),
               (unsigned)(bdf & 7));
        (void)device_dma_free(device_port, bdf, kva, 4096);
        return 0;
    }

    printf("cap_test: [11] mapping memory for %02x:%02x.%u refused with "
           "kr=%d — a device has one driver, and holding the master port "
           "is no longer the whole answer\n",
           (unsigned)(bdf >> 8), (unsigned)((bdf >> 3) & 0x1F),
           (unsigned)(bdf & 7), kr);
    return 1;
}

static int
subsystem_survives_a_failed_allocation(void)
{
    /*
     * The smallest subsystem mach_subsystem_create() accepts: no routines,
     * so `end - start' is zero and the validation loop over the routine
     * array never runs.  Nothing in it is ever called -- what is under test
     * is the object's lifetime, not the RPC it describes.
     */
    struct rpc_subsystem  desc;
    mach_port_qos_t       qos;
    mach_port_t           subsys = MACH_PORT_NULL;
    mach_port_t           taken  = MACH_PORT_NULL;
    mach_port_t           probe  = MACH_PORT_NULL;
    mach_port_t           name;
    kern_return_t         kr;
    int                   ok = 1;

    memset(&desc, 0, sizeof desc);
    desc.start     = 0;
    desc.end       = 0;
    desc.base_addr = (vm_address_t)(uintptr_t) &desc;

    kr = mach_subsystem_create(mach_task_self(), (user_subsystem_t) &desc,
                               (mach_msg_type_number_t) sizeof desc, &subsys);
    if (kr != KERN_SUCCESS) {
        printf("cap_test: [10] WRONG — mach_subsystem_create failed kr=%d: "
               "the test could not run, which is not a pass\n", (int) kr);
        return 0;
    }

    /* The probe, on a subsystem known to be alive. */
    kr = syscall_mach_port_allocate_subsystem(mach_task_self(), subsys,
                                              &probe);
    if (kr != KERN_SUCCESS) {
        printf("cap_test: [10] WRONG — trap 100 refused a subsystem that was "
               "just created: kr=%d — the observation cannot see a live one, "
               "so it cannot report a dead one\n", (int) kr);
        (void) mach_port_deallocate(mach_task_self(), subsys);
        return 0;
    }
    printf("cap_test: [10] trap 100 accepted a live subsystem — the probe "
           "below can tell the two answers apart\n");
    (void) mach_port_destroy(mach_task_self(), probe);

    /* A name that already denotes a right, so the allocation must fail. */
    kr = mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &taken);
    if (kr != KERN_SUCCESS) {
        printf("cap_test: [10] WRONG — could not allocate a name to collide "
               "with: kr=%d\n", (int) kr);
        (void) mach_port_deallocate(mach_task_self(), subsys);
        return 0;
    }

    memset(&qos, 0, sizeof qos);
    qos.name = TRUE;
    name = taken;

    kr = syscall_mach_port_allocate_full(mach_task_self(),
                                         MACH_PORT_RIGHT_RECEIVE,
                                         subsys, &qos, &name);
    if (kr == KERN_SUCCESS) {
        printf("cap_test: [10] WRONG — trap 103 allocated a name already in "
               "use: the failure path this tests was never taken\n");
        ok = 0;
    } else {
        printf("cap_test: [10] trap 103 refused a name already in use: "
               "kr=%d\n", (int) kr);
    }

    /* The assertion: the failed call must not have consumed the subsystem. */
    name = MACH_PORT_NULL;
    kr = syscall_mach_port_allocate_subsystem(mach_task_self(), subsys, &name);
    if (kr == KERN_SUCCESS) {
        printf("cap_test: [10] the subsystem survived a failed allocation\n");
        (void) mach_port_destroy(mach_task_self(), name);
    } else {
        printf("cap_test: [10] WRONG — the subsystem is GONE after one "
               "failed allocation: kr=%d — its count was decremented without "
               "ever having been incremented\n", (int) kr);
        ok = 0;
    }

    (void) mach_port_destroy(mach_task_self(), taken);
    (void) mach_port_deallocate(mach_task_self(), subsys);

    return ok;
}

static int
mig_check_fires(const char *label, mach_port_t dest,
                mach_msg_id_t id, mach_msg_size_t bad_size)
{
    /*
     * One buffer, not two.  mach_msg sends from and receives into the same
     * storage, so the reply lands on top of the request; a separate reply
     * struct is never written, and telling mach_msg it may receive more
     * than this buffer holds is how the message after it gets corrupted.
     * rcv_size below is sizeof(msg) for that reason and no other.
     */
    union {
        mach_msg_header_t  head;
        mig_reply_error_t  err;
        char               space[512];
    } msg;

    mach_port_t   reply = MACH_PORT_NULL;
    kern_return_t kr;

    kr = mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &reply);
    if (kr != KERN_SUCCESS) {
        printf("cap_test: %s reply port allocate FAIL kr=%d\n", label, (int)kr);
        return 0;
    }

    memset(&msg, 0, sizeof(msg));
    msg.head.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND,
                                        MACH_MSG_TYPE_MAKE_SEND_ONCE);
    msg.head.msgh_size        = bad_size;
    msg.head.msgh_remote_port = dest;
    msg.head.msgh_local_port  = reply;
    msg.head.msgh_id          = id;

    kr = mach_msg(&msg.head, MACH_SEND_MSG | MACH_RCV_MSG, bad_size,
                  sizeof(msg), reply, 5000, MACH_PORT_NULL);

    if (kr != MACH_MSG_SUCCESS) {
        printf("cap_test: %s WRONG — no reply kr=0x%x, the check did not "
               "answer\n", label, (unsigned)kr);
        (void)mach_port_destroy(mach_task_self(), reply);
        return 0;
    }

    (void)mach_port_destroy(mach_task_self(), reply);

    if (msg.err.RetCode != MIG_BAD_ARGUMENTS) {
        printf("cap_test: %s WRONG — expected MIG_BAD_ARGUMENTS (%d), got %d "
               "(reply id=%d size=%d bits=0x%x)\n",
               label, MIG_BAD_ARGUMENTS, (int)msg.err.RetCode,
               (int)msg.err.Head.msgh_id, (int)msg.err.Head.msgh_size,
               (unsigned)msg.err.Head.msgh_bits);
        return 0;
    }

    /*
     * The routine name goes to the console, not into this reply, so what is
     * asserted here is that the check fired; that it named the routine is
     * read from the serial log ("mig: <routine> refused a message: ...").
     */
    printf("cap_test: %s refused with MIG_BAD_ARGUMENTS: OK "
           "(console must name the routine above)\n", label);
    return 1;
}

/*
 * #546: [16] a wired page that its owner gives back.
 *
 * 🔴 THIS ARM CANNOT REPORT ITS OWN FAILURE.  The defect it looks for is
 *
 *	panic(cpu N): pmap_remove_all removing a wired page
 *
 * so when it fires the test is gone and nothing after it runs.  That is why
 * every probe announces itself BEFORE acting and confirms itself after: the
 * line that has no partner names the probe that killed the machine, and a log
 * with all the pairs is the pass.  A verdict computed at the end would only
 * ever be reached by the runs that had nothing to report.
 *
 * ⚠️ And the first thing checked is that vm_wire SUCCEEDED.  #546's second
 * finding is a caller whose wiring never once happened because it asked with
 * the unprivileged host port and threw the answer away -- a probe that never
 * wires cannot panic, and would pass for the wrong reason forever.  The port
 * used here is the one bootstrap_ports hands out, which the kernel builds from
 * realhost.host_priv_self, so the call is expected to be accepted; if it is
 * refused, that is reported as the arm not having run.
 */
static boolean_t
a_wired_page_can_be_given_back(mach_port_t host_priv)
{
    const vm_size_t size = 3 * 4096;	/* more than one page, deliberately */
    boolean_t	    ok   = 1;

    /*
     * Probe 1 -- the issue's own words: wire your own memory, then free it.
     */
    vm_address_t a = 0;
    kern_return_t kr = vm_allocate(mach_task_self(), &a, size, TRUE);

    if (kr != KERN_SUCCESS) {
        printf("cap_test: [16] WRONG — vm_allocate refused (kr=%d), so the "
               "arm did not run\n", (int)kr);
        return 0;
    }

    /* Resident before wired: an unfaulted page has no mapping to wire. */
    memset((void *)a, 0x5a, size);

    kr = vm_wire(host_priv, mach_task_self(), a, size,
                 VM_PROT_READ | VM_PROT_WRITE);
    if (kr != KERN_SUCCESS) {
        printf("cap_test: [16] WRONG — vm_wire refused (kr=%d), so the arm "
               "did not run (it needs the privileged host port, see #546)\n",
               (int)kr);
        (void)vm_deallocate(mach_task_self(), a, size);
        return 0;
    }
    printf("cap_test: [16] wired 0x%lx+%lu\n",
           (unsigned long)a, (unsigned long)size);

    printf("cap_test: [16] probe 1: deallocating a wired range\n");
    kr = vm_deallocate(mach_task_self(), a, size);
    printf("cap_test: [16] probe 1 survived, kr=%d\n", (int)kr);
    if (kr != KERN_SUCCESS)
        ok = 0;

    /*
     * Probe 2 and 3 -- the same physical pages reachable through two mappings,
     * one of them wired.
     *
     * 🔑 The kernel clears the wired bit for ONE map and one address
     * (vm_fault_unwire calls pmap_change_wiring(pmap, va, FALSE)), then acts
     * on the PHYSICAL page for every map that holds it
     * (pmap_page_protect).  Those two are not the same set, so a second
     * mapping of a wired page is the shape where the accounting and the page
     * tables can disagree.  vm_remap with copy = FALSE is how a task can build
     * that shape without a memory object of its own.
     *
     * Both orders are tried because which side is torn down first decides
     * which of the two is still wired when the physical page is touched.
     */
    for (int first_b = 0; first_b < 2; first_b++) {
        vm_address_t b = 0;
        vm_prot_t    cur = VM_PROT_NONE, max = VM_PROT_NONE;

        a = 0;
        kr = vm_allocate(mach_task_self(), &a, size, TRUE);
        if (kr != KERN_SUCCESS) {
            printf("cap_test: [16] probe %d: vm_allocate FAIL kr=%d\n",
                   2 + first_b, (int)kr);
            ok = 0;
            continue;
        }
        memset((void *)a, 0xa5, size);

        kr = vm_remap(mach_task_self(), &b, size, 0, TRUE,
                      mach_task_self(), a, FALSE,
                      &cur, &max, VM_INHERIT_NONE);
        if (kr != KERN_SUCCESS) {
            printf("cap_test: [16] WRONG — probe %d: vm_remap kr=%d, no "
                   "second mapping, so the probe did not run\n", 2 + first_b,
                   (int)kr);
            (void)vm_deallocate(mach_task_self(), a, size);
            ok = 0;
            continue;
        }

        kr = vm_wire(host_priv, mach_task_self(), a, size,
                     VM_PROT_READ | VM_PROT_WRITE);
        if (kr != KERN_SUCCESS) {
            printf("cap_test: [16] WRONG — probe %d: vm_wire refused kr=%d\n",
                   2 + first_b, (int)kr);
            (void)vm_deallocate(mach_task_self(), b, size);
            (void)vm_deallocate(mach_task_self(), a, size);
            ok = 0;
            continue;
        }

        printf("cap_test: [16] probe %d: two mappings 0x%lx and 0x%lx, "
               "0x%lx wired, freeing %s first\n",
               2 + first_b, (unsigned long)a, (unsigned long)b,
               (unsigned long)a, first_b ? "the unwired one" : "the wired one");

        if (first_b) {
            (void)vm_deallocate(mach_task_self(), b, size);
            (void)vm_deallocate(mach_task_self(), a, size);
        } else {
            (void)vm_deallocate(mach_task_self(), a, size);
            (void)vm_deallocate(mach_task_self(), b, size);
        }
        printf("cap_test: [16] probe %d survived\n", 2 + first_b);
    }

    /*
     * Probe 4 -- copy-on-write over a wired page, which is the shape that can
     * actually reach the guard.
     *
     * 🔑 The two probes above cannot: vm_map_delete unwires the entry it is
     * about to remove, and memory_object_lock_page refuses outright when
     * m->wire_count is non-zero.  The copy-on-write fault does neither.  When
     * it substitutes a fresh page it severs the SOURCE page's mappings in every
     * space that holds it -- vm_fault.c's pmap_page_protect(cur_m, VM_PROT_NONE),
     * deliberately unconditional since #385, because a mapping left live over a
     * page about to be freed is how a page on the free list stays readable.
     *
     * So: wire a range, make a copy-on-write mapping of it, then write through
     * the copy.  The source page is wired and mapped, and the fault revokes it.
     *
     * ⚠️ The read before the write is part of the shape, not caution: the PTE
     * the revoke has to find is the one a prior read fault installed.
     */
    {
        vm_address_t a4 = 0, b4 = 0;
        vm_prot_t    cur = VM_PROT_NONE, max = VM_PROT_NONE;
        volatile char *p;

        kr = vm_allocate(mach_task_self(), &a4, size, TRUE);
        if (kr != KERN_SUCCESS) {
            printf("cap_test: [16] probe 4: vm_allocate FAIL kr=%d\n", (int)kr);
            return 0;
        }
        memset((void *)a4, 0x3c, size);

        kr = vm_wire(host_priv, mach_task_self(), a4, size,
                     VM_PROT_READ | VM_PROT_WRITE);
        if (kr != KERN_SUCCESS) {
            printf("cap_test: [16] WRONG — probe 4: vm_wire refused kr=%d\n",
                   (int)kr);
            (void)vm_deallocate(mach_task_self(), a4, size);
            return 0;
        }

        kr = vm_remap(mach_task_self(), &b4, size, 0, TRUE,
                      mach_task_self(), a4, TRUE,	/* copy = TRUE */
                      &cur, &max, VM_INHERIT_NONE);
        if (kr != KERN_SUCCESS) {
            printf("cap_test: [16] WRONG — probe 4: vm_remap(copy) kr=%d, so "
                   "the probe did not run\n", (int)kr);
            (void)vm_deallocate(mach_task_self(), a4, size);
            return 0;
        }

        p = (volatile char *)b4;
        printf("cap_test: [16] probe 4: read the copy at 0x%lx: 0x%02x\n",
               (unsigned long)b4, (unsigned)(unsigned char)p[0]);

        printf("cap_test: [16] probe 4: writing through a copy-on-write "
               "mapping of a WIRED page\n");
        for (vm_size_t off = 0; off < size; off += 4096)
            p[off] = 0x77;
        printf("cap_test: [16] probe 4 survived\n");

        (void)vm_deallocate(mach_task_self(), b4, size);
        (void)vm_deallocate(mach_task_self(), a4, size);
    }

    /*
     * Probe 5 -- a lazy copy over the wired page.  It does not reach the guard
     * either, and that is recorded rather than tidied away.
     *
     * The idea: vm_remap with copy = TRUE (probe 4) copies EAGERLY, so the
     * write through the copy finds a page of its own and never faults over the
     * original.  A LAZY copy should behave differently, and vm_read is how a
     * task arms one on its own memory -- vm_map_copyin sets the source object
     * to copy-delay and drops the source mappings to read-only, so the next
     * write through the wired mapping should be a copy-on-write fault whose
     * source page is the wired page itself.
     *
     * 🔴 IT IS NOT.  Ablation says so: with the vm_fault.c fix removed, this
     * probe survives on both targets, while the FLIPC bufgroup bench on i386
     * panics in the same build.  So something between vm_read and the fault
     * materialises the copy, and this probe measures the wrong thing.
     *
     * ⚠️ Kept because it cost two wrong attempts to establish, and the next
     * person to want a copy-on-write over a wired page from one task will
     * reach for exactly these two primitives.  🔑 The only witness there is at
     * the moment is ipc_bench's wired FLIPC pool, which the x86-64 bundle does
     * not carry -- so this arm cannot yet fail on that target at all.
     */
    {
        vm_address_t   a5 = 0;
        vm_offset_t    copy = 0;
        mach_msg_type_number_t got = 0;
        volatile char *p;

        kr = vm_allocate(mach_task_self(), &a5, size, TRUE);
        if (kr != KERN_SUCCESS) {
            printf("cap_test: [16] probe 5: vm_allocate FAIL kr=%d\n", (int)kr);
            return 0;
        }
        memset((void *)a5, 0x69, size);

        kr = vm_wire(host_priv, mach_task_self(), a5, size,
                     VM_PROT_READ | VM_PROT_WRITE);
        if (kr != KERN_SUCCESS) {
            printf("cap_test: [16] WRONG — probe 5: vm_wire refused kr=%d\n",
                   (int)kr);
            (void)vm_deallocate(mach_task_self(), a5, size);
            return 0;
        }

        kr = vm_read(mach_task_self(), a5, size, &copy, &got);
        if (kr != KERN_SUCCESS) {
            printf("cap_test: [16] WRONG — probe 5: vm_read kr=%d, no lazy "
                   "copy, so the probe did not run\n", (int)kr);
            (void)vm_deallocate(mach_task_self(), a5, size);
            return 0;
        }
        printf("cap_test: [16] probe 5: lazy copy armed (%u bytes)\n",
               (unsigned)got);

        printf("cap_test: [16] probe 5: writing through the WIRED mapping "
               "with a copy outstanding\n");
        p = (volatile char *)a5;
        for (vm_size_t off = 0; off < size; off += 4096)
            p[off] = 0x11;
        printf("cap_test: [16] probe 5 survived\n");

        (void)vm_deallocate(mach_task_self(), copy, got);
        (void)vm_deallocate(mach_task_self(), a5, size);
    }

    return ok;
}

/*
 * #552: [17] the kernel's semaphores, called from userland on this target.
 *
 * 🔑 `sync_server.c` has been generated for `mach_kernel` on x86-64 all along,
 * so the kernel has served `semaphore_create` here since the port started --
 * and no user stub existed, because the x86-64 branch of libmach's .defs list
 * did not carry `sync.defs`.  Served and uncallable: produced and not consumed,
 * invisible because the only caller in the tree was ipc_bench, which does not
 * build on this target.
 *
 * ⚠️ So this arm exists to CALL them.  A generated stub that nothing calls is
 * the same state the port was already in, one layer along -- `ms_thread_create.c`
 * was present and uncompiled for the life of the port and looked like coverage.
 * The round trip is create, signal, wait, destroy: the wait must not block,
 * because the signal came first and the count is one.
 */
static boolean_t
the_kernel_semaphores_answer(mach_port_t task)
{
    mach_port_t   sema = MACH_PORT_NULL;
    kern_return_t kr;

    kr = semaphore_create(task, &sema, SYNC_POLICY_FIFO, 0);
    if (kr != KERN_SUCCESS || sema == MACH_PORT_NULL) {
        printf("cap_test: [17] semaphore_create FAIL kr=%d\n", (int)kr);
        return 0;
    }

    kr = semaphore_signal(sema);
    if (kr != KERN_SUCCESS) {
        printf("cap_test: [17] semaphore_signal FAIL kr=%d\n", (int)kr);
        (void)semaphore_destroy(task, sema);
        return 0;
    }

    /*
     * Signalled once with a count of zero, so exactly one wait is satisfied
     * without blocking.  ⚠️ A second one would not return, which is why there
     * is one: this arm has no way to time out, and a test that hangs reports
     * nothing about anything.
     */
    kr = semaphore_wait(sema);
    if (kr != KERN_SUCCESS) {
        printf("cap_test: [17] semaphore_wait FAIL kr=%d\n", (int)kr);
        (void)semaphore_destroy(task, sema);
        return 0;
    }

    kr = semaphore_destroy(task, sema);
    if (kr != KERN_SUCCESS) {
        printf("cap_test: [17] semaphore_destroy FAIL kr=%d\n", (int)kr);
        return 0;
    }

    printf("cap_test: [17] semaphore create/signal/wait/destroy: OK\n");
    return 1;
}

/*
 * #708: [29] semaphore_timedwait() under a second.
 *
 * The kernel turned the timeout into ticks as tv_sec * hz plus
 * tv_nsec / NSEC_PER_SEC / hz -- integer division from the left, so the
 * nanoseconds came to 0 below a second -- and with no whole second in it, it
 * answered KERN_OPERATION_TIMED_OUT before it had looked at the count.  So four
 * questions, each against what a semaphore promises: a timed wait under a
 * second, and a zero timeout, take a count that is there; a zero timeout on a
 * count of zero answers at once; and a wait under a second on a count of zero
 * lasts about as long as it was told, by the realtime clock.
 *
 * ⚠️ That last one has a lower bound and only a loose upper one.  The defect
 * answers at once, and a loaded boot can wake a waiter late: a test that fails
 * for a scheduler's lateness reports the wrong thing.
 */
static boolean_t
the_semaphore_waits_as_long_as_told(mach_port_t task)
{
    tvalspec_t    zero = { 0, 0 }, half = { 0, 500000000 };
    tvalspec_t    fifth = { 0, 200000000 }, t0, t1;
    mach_port_t   host = mach_host_self(), clk = MACH_PORT_NULL;
    mach_port_t   sema = MACH_PORT_NULL;
    kern_return_t kr;
    long          ms;
    boolean_t     ok = 1;

    kr = semaphore_create(task, &sema, SYNC_POLICY_FIFO, 0);
    if (kr != KERN_SUCCESS || sema == MACH_PORT_NULL) {
        printf("cap_test: [29] semaphore_create FAIL kr=%d\n", (int)kr);
        (void)mach_port_deallocate(mach_task_self(), host);
        return 0;
    }
    kr = host_get_clock_service(host, REALTIME_CLOCK, &clk);
    (void)mach_port_deallocate(mach_task_self(), host);
    if (kr != KERN_SUCCESS) {
        printf("cap_test: [29] host_get_clock_service FAIL kr=%d\n", (int)kr);
        (void)semaphore_destroy(task, sema);
        return 0;
    }

    (void)semaphore_signal(sema);
    kr = semaphore_timedwait(sema, half);
    if (kr != KERN_SUCCESS) {
        printf("cap_test: [29] a 0.5 s wait on a count of one answered %d "
               "-- WRONG (#708)\n", (int)kr);
        ok = 0;
    }

    (void)semaphore_signal(sema);
    kr = semaphore_timedwait(sema, zero);
    if (kr != KERN_SUCCESS) {
        printf("cap_test: [29] a zero timeout on a count of one answered %d "
               "-- WRONG (#708)\n", (int)kr);
        ok = 0;
    }

    kr = semaphore_timedwait(sema, zero);
    if (kr != KERN_OPERATION_TIMED_OUT) {
        printf("cap_test: [29] a zero timeout on a count of zero answered %d "
               "-- WRONG (#708)\n", (int)kr);
        ok = 0;
    }

    (void)clock_get_time(clk, &t0);
    kr = semaphore_timedwait(sema, fifth);
    (void)clock_get_time(clk, &t1);
    ms = (long)(t1.tv_sec - t0.tv_sec) * 1000
         + ((long)t1.tv_nsec - (long)t0.tv_nsec) / 1000000;
    if (kr != KERN_OPERATION_TIMED_OUT || ms < 150 || ms > 2000) {
        printf("cap_test: [29] a 0.2 s wait on a count of zero answered %d "
               "after %ld ms -- WRONG (#708)\n", (int)kr, ms);
        ok = 0;
    }

    (void)mach_port_deallocate(mach_task_self(), clk);
    (void)semaphore_destroy(task, sema);
    if (ok)
        printf("cap_test: [29] semaphore_timedwait under a second: the "
               "counts taken, and %ld ms waited of 200 (#708)\n", ms);
    return ok;
}

/* Microseconds from t0 to t1, by the clock [29] reads. */
static long
us_between(const tvalspec_t *t0, const tvalspec_t *t1)
{
    return (long)(t1->tv_sec - t0->tv_sec) * 1000000
           + ((long)t1->tv_nsec - (long)t0->tv_nsec) / 1000;
}

/*
 * #1123: by how much a timed wait may end early, with the clock read before it
 * and after it by the thread that waits: a read that comes late makes the wait
 * longer and never shorter.  By nothing on x86-64, whose timeouts and whose
 * clock of time since boot (URMACH_CAP_CLOCK) are both the timebase's; by a
 * tick on i386, whose timeouts end at one.
 */
#if defined(__x86_64__)
#define CT_EARLY_US	0
#else
#define CT_EARLY_US	10000
#endif

/* Whether there is one processor, where two threads do not run at once. */
static int
ct_alone(void)
{
    mach_port_t            host = mach_host_self();
    host_basic_info_data_t info;
    mach_msg_type_number_t n = HOST_BASIC_INFO_COUNT;
    kern_return_t          kr;

    kr = host_info(host, HOST_BASIC_INFO, (host_info_t)&info, &n);
    (void)mach_port_deallocate(mach_task_self(), host);
    return kr == KERN_SUCCESS && info.avail_cpus == 1;
}

/* Whether a thread of this task waits, as the kernel says. */
static int
ct_waits(mach_port_t thread)
{
    thread_basic_info_data_t info;
    mach_msg_type_number_t   n = THREAD_BASIC_INFO_COUNT;

    return thread_info(thread, THREAD_BASIC_INFO, (thread_info_t)&info, &n)
           == KERN_SUCCESS && info.run_state == TH_STATE_WAITING;
}

/*
 * #708: [30] a futex's timeout, rounded down to a tick.
 *
 * The futex turned its milliseconds into ticks rounding down, with one tick
 * for anything under one, so a 15 ms wait was given one tick -- 10 ms at most
 * at 100 Hz -- where mach_msg()'s timeouts, and since [29]
 * semaphore_timedwait()'s, are rounded up.  So each of the three ways a futex
 * waits is told FUTEX_WAITS times in a row to wait 15 ms on a word nobody
 * changes, and the row must take at least the time it was told.  Rounded up,
 * two ticks a wait, it takes more than 150 ms; rounded down, one tick a wait,
 * about 80.
 *
 * ⚠️ In a row and against the time told, because then lateness cannot make
 * the fixed kernel fail: each wait starts when the one before it woke, so a
 * late wake moves the rest of the row later and never shortens it.  The
 * arm's first version measured each wait against a
 * semaphore wait told the same, and a loaded uniprocessor boot under TCG woke
 * the semaphore later than the futex: 238 ms against 409, a WRONG for a
 * futex that had waited twice what it was told.
 */
#define FUTEX_WAITS	8
#define FUTEX_WAIT_MS	15

static boolean_t
a_futex_waits_as_long_as_told(void)
{
    static const char *const way_name[3] = { "WAIT", "WAKE_WAIT", "WAITV" };
    tvalspec_t    t0, t1;
    mach_port_t   host = mach_host_self(), clk = MACH_PORT_NULL;
    unsigned int  word = 0, nobody = 0, woken;
    struct urmach_futexv v;
    kern_return_t kr;
    long          ms;
    boolean_t     ok = 1;
    int           way, i;

    kr = host_get_clock_service(host, REALTIME_CLOCK, &clk);
    (void)mach_port_deallocate(mach_task_self(), host);
    if (kr != KERN_SUCCESS) {
        printf("cap_test: [30] host_get_clock_service FAIL kr=%d\n", (int)kr);
        return 0;
    }

    v.uaddr = &word;
    v.val = 0;
    for (way = 0; way < 3; way++) {
        kr = KERN_OPERATION_TIMED_OUT;
        (void)clock_get_time(clk, &t0);
        for (i = 0; i < FUTEX_WAITS && kr == KERN_OPERATION_TIMED_OUT; i++) {
            if (way == 0)
                kr = urmach_futex(&word,
                                  URMACH_FUTEX_WAIT | URMACH_FUTEX_PRIVATE,
                                  0, FUTEX_WAIT_MS, (unsigned int *)0);
            else if (way == 1)
                kr = urmach_futex(&word,
                                  URMACH_FUTEX_WAKE_WAIT | URMACH_FUTEX_PRIVATE,
                                  0, FUTEX_WAIT_MS, &nobody);
            else
                kr = urmach_futex_waitv(&v, 1, FUTEX_WAIT_MS, &woken);
        }
        (void)clock_get_time(clk, &t1);
        ms = us_between(&t0, &t1) / 1000;

        if (kr != KERN_OPERATION_TIMED_OUT) {
            printf("cap_test: [30] a futex %s of %d ms answered %d "
                   "-- WRONG (#708)\n", way_name[way], FUTEX_WAIT_MS, (int)kr);
            ok = 0;
        } else if (ms < FUTEX_WAITS * FUTEX_WAIT_MS) {
            printf("cap_test: [30] futex %s: %d waits of %d ms in a row took "
                   "%ld ms, of the %d told -- WRONG (#708)\n", way_name[way],
                   FUTEX_WAITS, FUTEX_WAIT_MS, ms, FUTEX_WAITS * FUTEX_WAIT_MS);
            ok = 0;
        } else
            printf("cap_test: [30] futex %s: %d waits of %d ms in a row took "
                   "%ld ms, of the %d told (#708)\n", way_name[way],
                   FUTEX_WAITS, FUTEX_WAIT_MS, ms, FUTEX_WAITS * FUTEX_WAIT_MS);
    }

    (void)mach_port_deallocate(mach_task_self(), clk);
    return ok;
}

/*
 * #924: [37] a multi-waiter is not woken by a wake meant for its slot's last
 * owner.
 *
 * A WAITV waiter parks on its slot in a table of sixteen, and slots are
 * reused.  The kernel noted the slots a key matched under the table's lock
 * and woke them after dropping it, so a wake could land on the next owner of
 * a slot whose owner had left on its timeout meanwhile: a wait on a word
 * nobody changed answered KERN_SUCCESS -- [30]'s WRONG, once in a campaign.
 * Here one thread takes a slot and leaves it, a second wakes its word without
 * changing it, over and over, and this thread waits FX_ROUNDS times on a word
 * nobody touches: every wait must time out.  On one processor the three do not
 * meet in that window but where the clock cuts a wake in two, and the arm says
 * so (#1123); ablations/924-widen-late-wake.patch holds each wake 20 ms after
 * its slot is chosen, where only the lock decides whether it can still reach a
 * new owner.
 *
 * The two waits go by turns (#1029), one with the other out of the table, so
 * that the slot's next owner is this thread: the lowest that is free is given,
 * and it is the one just left.  Each waited on its own before, and since #1025,
 * when a wait of 1 ms began to last 1 ms, the slot's next owner was its last one
 * again, 24 of 25 times: the late wake was for the thread it found, and the arm
 * saw the defect in 6 boots of 16 under KVM.  This thread's wait is longer than
 * the 20 ms the widen holds a wake for.  A turn that is late loses that round.
 */
#define FX_ROUNDS	20
#define FX_WAIT_MS	50

enum { FX_OWNER, FX_QUIET };			/* whose turn it is */

static unsigned int		fx_owner_word, fx_quiet_word;
static volatile int		fx_stop, fx_turn;
static volatile unsigned int	fx_owner_waits, fx_wakes;

static void
fx_until_turn(int who)
{
    while (fx_turn != who && !fx_stop)
        (void)thread_switch(MACH_PORT_NULL, SWITCH_OPTION_WAIT, 1);
}

static void *
fx_owner(void *arg)
{
    struct urmach_futexv v;
    unsigned int         woken;

    (void)arg;
    v.uaddr = &fx_owner_word;
    v.val = 0;
    for (;;) {
        fx_until_turn(FX_OWNER);
        if (fx_stop)
            break;
        /* The shortest wait, then gone: 1 ms since #1025. */
        (void)urmach_futex_waitv(&v, 1, 1, &woken);
        fx_owner_waits++;
        fx_turn = FX_QUIET;
    }
    return NULL;
}

static void *
fx_waker(void *arg)
{
    (void)arg;
    while (!fx_stop) {
        /* SHARED-keyed, as WAITV is, so this wake finds the owner's slot */
        (void)urmach_futex(&fx_owner_word, URMACH_FUTEX_WAKE, 1, 0,
                           (unsigned int *)0);
        fx_wakes++;
    }
    return NULL;
}

static boolean_t
a_waitv_takes_no_late_wake(void)
{
    pthread_t            owner, waker;
    struct urmach_futexv v;
    unsigned int         woken;
    kern_return_t        kr;
    int                  i, success = 0, other = 0, other_kr = 0;

    /* Written first, so that no page's object changes under a key. */
    fx_owner_word = 0;
    fx_quiet_word = 0;
    fx_stop = 0;
    fx_turn = FX_OWNER;
    fx_owner_waits = fx_wakes = 0;
    if (pthread_create(&owner, NULL, fx_owner, NULL) != 0) {
        printf("cap_test: [37] pthread_create FAIL\n");
        return 0;
    }
    if (pthread_create(&waker, NULL, fx_waker, NULL) != 0) {
        fx_stop = 1;
        (void)pthread_join(owner, NULL);
        printf("cap_test: [37] pthread_create FAIL\n");
        return 0;
    }

    v.uaddr = &fx_quiet_word;
    v.val = 0;
    for (i = 0; i < FX_ROUNDS; i++) {
        fx_turn = FX_OWNER;
        fx_until_turn(FX_QUIET);
        kr = urmach_futex_waitv(&v, 1, FX_WAIT_MS, &woken);
        if (kr == KERN_SUCCESS)
            success++;
        else if (kr != KERN_OPERATION_TIMED_OUT) {
            other++;
            other_kr = (int)kr;
        }
    }
    fx_stop = 1;
    (void)pthread_join(owner, NULL);
    (void)pthread_join(waker, NULL);

    if (success != 0 || other != 0) {
        printf("cap_test: [37] WRONG — %d of %d WAITVs of %d ms on a word "
               "nobody changed answered success, %d something else (last "
               "%d), beside %u waits and %u wakes of another word: a wake "
               "meant for the slot's last owner (#924)\n", success,
               FX_ROUNDS, FX_WAIT_MS, other, other_kr, fx_owner_waits,
               fx_wakes);
        return 0;
    }
    printf("cap_test: [37] %d WAITVs of %d ms on a word nobody changed all "
           "timed out, beside %u waits and %u wakes of another word%s (#924)\n",
           FX_ROUNDS, FX_WAIT_MS, fx_owner_waits, fx_wakes, ct_alone()
           ? "; NOT ASKED whether a late one reaches them, at one processor"
           : "");
    return 1;
}

/*
 * #708: [31] a mach_msg() timeout longer than 2^32 / hz milliseconds.
 *
 * convert_ipc_timeout_to_ticks() multiplied the milliseconds by hz in 32
 * bits, so a timeout past 42949672 ms -- eleven hours and fifty-six minutes at
 * 100 Hz -- wrapped, and 42949673 ms came out as one tick.  A receive is told
 * to wait that long on a port a second thread sends to after 0.3 s, and must
 * come back with the message, not with MACH_RCV_TIMED_OUT.
 *
 * 🔑 #1123: THE 0.3 S BEGIN ONCE THE SENDER HAS SEEN THE RECEIVER WAIT, and it
 * looks again as they end: between the two looks the receive was waiting, and
 * no clock of the receiver's says so.  One did: it was read after the sender
 * had been made, and 67 ms of it, with the message there, were WRONG (#708).
 * Either the sender's 0.3 s, a receive's timeout themselves, had ended early,
 * or the clock had been read late, and the arm could not say which.  They are
 * timed on both sides now, and a timeout that came early is said on a line of
 * its own, for it is another defect.  A receiver that is not seen waiting, both
 * times, is NOT ASKED.
 *
 * ⚠️ If the send fails the sender destroys the port, so that the receive ends
 * either way: with the conversion right it would otherwise wait for its
 * twelve hours, and a test that hangs reports nothing.
 */
#define IPC_TIMEOUT_WRAPS	42949673u	/* x 100 is 2^32 + 4 */
#define CT31_MS			300
#define CT31_LOOKS		1000		/* 10 ms apart */

struct late_sender {
    mach_port_t   port;
    mach_port_t   receiver;		/* the thread that waits on it */
    mach_port_t   clk;
    kern_return_t idle_kr;
    kern_return_t send_kr;
    int           waited;		/* as the 0.3 s began, and ended */
    long          us;			/* that they lasted */
};

/* So long, by a receive on a port that nobody sends to. */
static kern_return_t
ct31_wait(mach_port_t idle, mach_msg_timeout_t ms)
{
    struct { mach_msg_header_t head; char room[64]; } got;

    return mach_msg(&got.head, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0,
                    sizeof(got), idle, ms, MACH_PORT_NULL);
}

static void *
send_after_a_while(void *arg)
{
    struct late_sender *s = arg;
    mach_msg_header_t m;
    mach_port_t   idle = MACH_PORT_NULL;
    tvalspec_t    t0, t1;
    int           look;

    s->idle_kr = mach_port_allocate(mach_task_self(),
                                    MACH_PORT_RIGHT_RECEIVE, &idle);
    if (s->idle_kr == KERN_SUCCESS) {
        for (look = 0; look < CT31_LOOKS && !ct_waits(s->receiver); look++)
            (void)ct31_wait(idle, 10);
        s->waited = look < CT31_LOOKS;
        (void)clock_get_time(s->clk, &t0);
        s->idle_kr = ct31_wait(idle, CT31_MS);
        (void)clock_get_time(s->clk, &t1);
        s->us = us_between(&t0, &t1);
        s->waited = s->waited && ct_waits(s->receiver);
        (void)mach_port_destroy(mach_task_self(), idle);
    }

    memset(&m, 0, sizeof(m));
    m.msgh_bits        = MACH_MSGH_BITS(MACH_MSG_TYPE_MAKE_SEND, 0);
    m.msgh_size        = sizeof(m);
    m.msgh_remote_port = s->port;
    m.msgh_local_port  = MACH_PORT_NULL;
    m.msgh_id          = 708;
    s->send_kr = mach_msg(&m, MACH_SEND_MSG, sizeof(m), 0, MACH_PORT_NULL,
                          MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
    if (s->send_kr != MACH_MSG_SUCCESS)
        (void)mach_port_destroy(mach_task_self(), s->port);
    return (void *)0;
}

static boolean_t
a_long_receive_timeout_is_long(void)
{
    struct { mach_msg_header_t head; char room[64]; } got;
    struct late_sender s;
    mach_port_t   host = mach_host_self(), clk = MACH_PORT_NULL;
    pthread_t     sender;
    kern_return_t kr;
    boolean_t     ok = 1;

    kr = host_get_clock_service(host, URMACH_CAP_CLOCK, &clk);
    (void)mach_port_deallocate(mach_task_self(), host);
    if (kr != KERN_SUCCESS) {
        printf("cap_test: [31] host_get_clock_service FAIL kr=%d\n", (int)kr);
        return 0;
    }
    memset(&s, 0, sizeof(s));
    s.clk = clk;
    s.idle_kr = s.send_kr = KERN_FAILURE;
    kr = mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE,
                            &s.port);
    if (kr != KERN_SUCCESS) {
        printf("cap_test: [31] mach_port_allocate FAIL kr=%d\n", (int)kr);
        (void)mach_port_deallocate(mach_task_self(), clk);
        return 0;
    }
    s.receiver = mach_thread_self();
    if (pthread_create(&sender, NULL, send_after_a_while, &s) != 0) {
        printf("cap_test: [31] pthread_create FAIL\n");
        (void)mach_port_deallocate(mach_task_self(), s.receiver);
        (void)mach_port_destroy(mach_task_self(), s.port);
        (void)mach_port_deallocate(mach_task_self(), clk);
        return 0;
    }

    memset(&got, 0, sizeof(got));
    kr = mach_msg(&got.head, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof(got),
                  s.port, IPC_TIMEOUT_WRAPS, MACH_PORT_NULL);
    (void)pthread_join(sender, NULL);
    (void)mach_port_deallocate(mach_task_self(), s.receiver);

    if (kr != MACH_MSG_SUCCESS || got.head.msgh_id != 708) {
        printf("cap_test: [31] a receive told %u ms answered 0x%x, and not "
               "with the message that was sent to it -- WRONG (#708)\n",
               IPC_TIMEOUT_WRAPS, (unsigned)kr);
        ok = 0;
    } else if (!s.waited)
        printf("cap_test: [31] a receive told %u ms was not seen waiting, "
               "before the sender's 0.3 s and after them -- NOT ASKED "
               "(#1123)\n", IPC_TIMEOUT_WRAPS);
    else
        printf("cap_test: [31] a receive told %u ms waited for the message, "
               "sent %ld ms after it was seen waiting (#708)\n",
               IPC_TIMEOUT_WRAPS, s.us / 1000);
    if (s.idle_kr == MACH_RCV_TIMED_OUT &&
        s.us < CT31_MS * 1000L - CT_EARLY_US) {
        printf("cap_test: [31] a receive told %d ms timed out after %ld us "
               "-- WRONG, a timeout that came early (#1123)\n", CT31_MS,
               s.us);
        ok = 0;
    }
    if (s.idle_kr != MACH_RCV_TIMED_OUT || s.send_kr != MACH_MSG_SUCCESS) {
        printf("cap_test: [31] the sender's wait answered 0x%x and its send "
               "0x%x -- FAIL\n", (unsigned)s.idle_kr, (unsigned)s.send_kr);
        ok = 0;
    }

    if (s.send_kr == MACH_MSG_SUCCESS)
        (void)mach_port_destroy(mach_task_self(), s.port);
    (void)mach_port_deallocate(mach_task_self(), clk);
    return ok;
}

/*
 * #707: [32] a signal in flight when a timed semaphore wait times out.
 *
 * semaphore_signal() takes its waiter off the queue and marks it done under
 * the semaphore's lock, and then clear_wait()s it.  The waiter, back from
 * thread_block(), read whether it had been done WITHOUT that lock.  So a
 * timeout that woke it between the signaller's two statements made it return
 * its wait_result, THREAD_TIMED_OUT, as if that were a kern_return_t -- 1 --
 * for a wait whose signal it had taken; and the signaller's clear_wait() then
 * landed in its next wait and ended it.  In each of SIGNAL_ROUNDS rounds a new
 * thread signals S 10 ms after this one starts a 40 ms wait on it, and then
 * this one waits 300 ms on T, which nobody signals.  The first wait must
 * answer KERN_SUCCESS or KERN_OPERATION_TIMED_OUT, with the signal counted
 * once -- taken by the wait, or left in S's count -- and the second must time
 * out.  A wait that somebody ended says so, KERN_ABORTED; one that timed out
 * before its 300 ms is another defect, and has a line of its own (#1123).
 *
 * ⚠️ The window is two adjacent statements at splsched, so this arm catches
 * the defect only with ablations/707-widen-signal.patch holding the signaller
 * between them; without it, it passes on either kernel.  And only when the
 * signaller is not spinning on the master processor, the one timeout_tick()
 * runs on: there the 40 ms timeout cannot come due inside the window, and one
 * round in four, at -smp 4, missed it.  Hence the rounds.
 */
#define SIGNAL_ROUNDS	4

struct sema_signaller {
    mach_port_t   sema;
    kern_return_t idle_kr;
    kern_return_t signal_kr;
};

static void *
signal_after_a_while(void *arg)
{
    struct sema_signaller *s = arg;
    struct { mach_msg_header_t head; char room[64]; } idle_msg;
    mach_port_t   idle = MACH_PORT_NULL;

    /* 10 ms by a receive nobody sends to. */
    s->idle_kr = mach_port_allocate(mach_task_self(),
                                    MACH_PORT_RIGHT_RECEIVE, &idle);
    if (s->idle_kr == KERN_SUCCESS) {
        s->idle_kr = mach_msg(&idle_msg.head,
                              MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0,
                              sizeof(idle_msg), idle, 10, MACH_PORT_NULL);
        (void)mach_port_destroy(mach_task_self(), idle);
    }
    s->signal_kr = semaphore_signal(s->sema);
    return (void *)0;
}

static boolean_t
a_signal_in_flight_ends_one_wait(mach_port_t task)
{
    tvalspec_t    forty = { 0, 40000000 }, told = { 0, 300000000 };
    tvalspec_t    zero = { 0, 0 }, t0, t1;
    mach_port_t   host = mach_host_self(), clk = MACH_PORT_NULL;
    mach_port_t   s_sema = MACH_PORT_NULL, t_sema = MACH_PORT_NULL;
    struct sema_signaller sig;
    pthread_t     signaller;
    kern_return_t kr, first, second, left;
    long          us, ms, ms_min = 0, ms_max = 0;
    boolean_t     ok = 1;
    int           round, taken = 0;

    kr = host_get_clock_service(host, URMACH_CAP_CLOCK, &clk);
    (void)mach_port_deallocate(mach_task_self(), host);
    if (kr != KERN_SUCCESS) {
        printf("cap_test: [32] host_get_clock_service FAIL kr=%d\n", (int)kr);
        return 0;
    }
    kr = semaphore_create(task, &s_sema, SYNC_POLICY_FIFO, 0);
    if (kr == KERN_SUCCESS)
        kr = semaphore_create(task, &t_sema, SYNC_POLICY_FIFO, 0);
    if (kr != KERN_SUCCESS) {
        printf("cap_test: [32] semaphore_create FAIL kr=%d\n", (int)kr);
        ok = 0;
    }

    for (round = 1; ok && round <= SIGNAL_ROUNDS; round++) {
        sig.sema = s_sema;
        sig.idle_kr = sig.signal_kr = KERN_FAILURE;
        if (pthread_create(&signaller, NULL, signal_after_a_while, &sig) != 0) {
            printf("cap_test: [32] pthread_create FAIL\n");
            ok = 0;
            break;
        }
        first = semaphore_timedwait(s_sema, forty);
        (void)clock_get_time(clk, &t0);
        second = semaphore_timedwait(t_sema, told);
        (void)clock_get_time(clk, &t1);
        us = us_between(&t0, &t1);
        ms = us / 1000;
        (void)pthread_join(signaller, NULL);
        left = semaphore_timedwait(s_sema, zero);

        if (first != KERN_SUCCESS && first != KERN_OPERATION_TIMED_OUT) {
            printf("cap_test: [32] round %d: a 40 ms wait with a signal in "
                   "flight answered %d -- WRONG (#707)\n", round, (int)first);
            ok = 0;
        } else if ((first == KERN_SUCCESS) != (left == KERN_OPERATION_TIMED_OUT)) {
            printf("cap_test: [32] round %d: the wait answered %d and a try "
                   "after the signal %d: the signal counted %s -- WRONG "
                   "(#707)\n", round, (int)first, (int)left,
                   first == KERN_SUCCESS ? "twice" : "never");
            ok = 0;
        }
        if (second != KERN_OPERATION_TIMED_OUT) {
            printf("cap_test: [32] round %d: the next wait, 300 ms on a "
                   "semaphore nobody signals, answered %d after %ld ms -- "
                   "WRONG (#707)\n", round, (int)second, ms);
            ok = 0;
        } else if (us < 300000L - CT_EARLY_US) {
            printf("cap_test: [32] round %d: the next wait, 300 ms on a "
                   "semaphore nobody signals, timed out after %ld us -- "
                   "WRONG, a timeout that came early (#1123)\n", round, us);
            ok = 0;
        }
        if (sig.idle_kr != MACH_RCV_TIMED_OUT || sig.signal_kr != KERN_SUCCESS) {
            printf("cap_test: [32] round %d: the signaller's wait answered "
                   "0x%x and its signal %d -- FAIL\n", round,
                   (unsigned)sig.idle_kr, (int)sig.signal_kr);
            ok = 0;
        }
        if (first == KERN_SUCCESS)
            taken++;
        if (round == 1 || ms < ms_min)
            ms_min = ms;
        if (round == 1 || ms > ms_max)
            ms_max = ms;
    }
    if (ok)
        printf("cap_test: [32] %d rounds of a signal in flight: %d taken, "
               "%d left in the count, next waits %ld-%ld ms%s (#707)\n",
               SIGNAL_ROUNDS, taken, SIGNAL_ROUNDS - taken, ms_min, ms_max,
               ct_alone() ? "; NOT ASKED of one that meets the timeout, at one "
               "processor" : "");

    if (t_sema != MACH_PORT_NULL)
        (void)semaphore_destroy(task, t_sema);
    if (s_sema != MACH_PORT_NULL)
        (void)semaphore_destroy(task, s_sema);
    (void)mach_port_deallocate(mach_task_self(), clk);
    return ok;
}

int
main(int argc, char **argv)
{
    (void)argc;
    (void)argv;

    mach_port_t host_port, device_port, security_port;
    mach_port_t root_ledger_wired, root_ledger_paged;
    kern_return_t kr = bootstrap_ports(bootstrap_port,
                                       &host_port, &device_port,
                                       &root_ledger_wired, &root_ledger_paged,
                                       &security_port);
    if (kr != KERN_SUCCESS)
        return 1;

    printf_init(device_port);

    /*
     * Issue #180: report which SHA-256 path libcap selected and run a
     * known-answer test against the FIPS 180-4 vector for "abc".  This
     * proves the SHA-NI fast path (when active) produces the same
     * digest as the C reference; if it doesn't, every HMAC-gated RPC
     * after this would fail in confusing ways, so catch it up front.
     */
    sha256_dispatch_init();
    /*
     * #394: the KAT verdict must reach `pass` below.  It used to only print:
     * the KAT runs here, ahead of `pass`, so a mismatch could not fail the
     * suite and cap_test announced ALL TESTS PASSED on top of a provably
     * broken SHA-256 (the SHA-NI path shipped wrong digests -- invisible to
     * every test here, because both sides of each HMAC use the same function).
     * A known-answer test that cannot fail the run is not a test.
     */
    int kat_ok = 1;
    {
        static const uint8_t kat_in[] = { 'a', 'b', 'c' };
        static const uint8_t kat_expected[32] = {
            0xba,0x78,0x16,0xbf,0x8f,0x01,0xcf,0xea,
            0x41,0x41,0x40,0xde,0x5d,0xae,0x22,0x23,
            0xb0,0x03,0x61,0xa3,0x96,0x17,0x7a,0x9c,
            0xb4,0x10,0xff,0x61,0xf2,0x00,0x15,0xad,
        };
        uint8_t got[32];
        sha256(kat_in, sizeof kat_in, got);
        printf("cap_test: SHA-256 path = %s\n",
               sha256_using_sha_ni() ? "SHA-NI (CPU extension)" : "C reference");
        int diff = 0;
        for (unsigned ii = 0; ii < 32; ii++) {
            if (got[ii] != kat_expected[ii]) { diff = 1; break; }
        }
        if (!diff) {
            printf("cap_test: SHA-256 KAT(\"abc\") OK\n");
        } else {
            printf("cap_test: SHA-256 KAT(\"abc\") FAIL — digest mismatch\n");
            kat_ok = 0;
        }
    }

    printf("cap_test: starting, waiting for cap_server netname\n");
    mach_port_t cap_server = wait_for_cap_server();
    printf("cap_test: cap_server is up — running negative tests\n");

    /*
     * Build a well-formed setup token: cap_id == 0 (the kernel treats
     * the hmac[] bytes as a candidate key) with an obviously fake key.
     * If this call ever succeeded by mistake it would replace
     * cap_server's real key, so the 0xCC sentinel also works as a
     * post-mortem canary for "someone broke TOFU".
     */
    struct uros_cap setup;
    for (size_t i = 0; i < sizeof(setup); i++)
        ((uint8_t *)&setup)[i] = 0;
    setup.cap_id = 0;
    for (size_t i = 0; i < CAP_HMAC_SIZE; i++)
        setup.hmac[i] = 0xCC;

    kr = urmach_cap_register(&setup);

    int pass = kat_ok;		/* #394: a failed KAT fails the suite */
    if (kr == CAP_ERR_UNAUTHORIZED) {
        printf("cap_test: [1] unauthorized register rejected: OK\n");
    } else {
        printf("cap_test: [1] unauthorized register FAIL — "
               "expected CAP_ERR_UNAUTHORIZED (%d), got %d\n",
               CAP_ERR_UNAUTHORIZED, (int)kr);
        pass = 0;
    }

    /* [33], #744: the name is the key's neighbour, and was as open. */
    if (!cap_servers_name_is_its_own(cap_server))
        pass = 0;
    /* [34], #744: and so was the port behind it. */
    if (!a_slot_is_not_this_tasks())
        pass = 0;
    /* [35], #744: and the notices of what it revokes. */
    if (!revocation_notices_are_a_permission())
        pass = 0;

    /* #743: who provisions, what a child gets, and slots given back. */
    if (!only_bootstrap_provisions())
        pass = 0;
    if (!a_child_gets_what_its_parent_may_hand_on())
        pass = 0;
    if (!a_port_given_back_gives_its_slot_back())
        pass = 0;
    if (!only_cap_server_gives_the_provisioning_port())
        pass = 0;
    if (!a_no_senders_forgery_ends_nothing())
        pass = 0;
    /* #937: and derived ports are bounded. */
    if (!derived_ports_are_bounded())
        pass = 0;
    /* #745: a revocation reaches every child, and cap_verify asks the type. */
    if (!a_revocation_reaches_every_child())
        pass = 0;
    if (!cap_verify_asks_the_type())
        pass = 0;
    /* #747: a lifetime asked for is kept, and every task is its own. */
    if (!a_lifetime_is_kept())
        pass = 0;
    if (!every_task_has_its_own_identity())
        pass = 0;
    if (!a_capability_names_its_owner())
        pass = 0;
    if (!a_capability_is_derived_to_a_named_task())
        pass = 0;
    /* #974: what is revoked leaves both tables, and no list it ran through. */
    if (!a_deadline_leaves_both_tables())
        pass = 0;
    if (!a_revocation_is_kept_until_its_deadline())
        pass = 0;
    if (!a_forgotten_child_leaves_the_list())
        pass = 0;
    /* #1031: a lifetime counts from the reply, whatever held it. */
    if (!a_lifetime_counts_from_the_reply())
        pass = 0;
    /* #983: a capability ends with its lender, and with its owner. */
    if (!a_tasks_death_ends_what_was_asked_on_its_port_and_lent_to_it())
        pass = 0;
    if (!a_task_that_gives_its_port_up_keeps_what_was_asked_until_it_dies())
        pass = 0;
    if (!a_loan_ends_with_the_port_its_borrower_was_named_by())
        pass = 0;
    if (!a_watch_goes_when_nothing_holds_it())
        pass = 0;
    /* #1008: a slot given a name another had is not taken for it. */
    if (!a_slot_given_a_name_another_had_is_not_taken_for_it())
        pass = 0;
    /* #1007: the kernel forgets what a dead task owned. */
    if (!the_kernel_forgets_what_a_dead_task_owned())
        pass = 0;

    /*
     * #395 probe.  Fill xmm0..7 with a known pattern, cross the kernel once,
     * read them back.  Interleaved:
     *
     *   control  = mach_thread_self()      no FPU in the kernel; proves the
     *                                      bare trap round-trip and this
     *                                      harness preserve XMM
     *   probe    = urmach_cap_verify()     the kernel HMACs the token
     *                                      (SHA-NI on this CPU) before
     *                                      rejecting it
     *
     * The token is garbage on purpose: cap_hmac_check runs unconditionally
     * (constant-time reject), so CAP_ERR_INVALID_TOKEN back means the HMAC
     * DID run.  CAP_ERR_INTERNAL means the cap key was never set, the HMAC
     * never executed, and the probe proved nothing — reported as such, not
     * as a pass.  A clobber that repeats with identical bytes is the SHA
     * signature (same input -> same intermediates), distinguishing it from
     * stray preemption noise.
     */
    {
        static uint8_t pat[128], got[128], snap[128];
        struct uros_cap bogus;
        int ctl_bad = 0, hmac_bad = 0, hmac_ran = 0, stable = 0;
        unsigned reg_mask = 0;
        int it;

        for (it = 0; it < 128; it++)
            pat[it] = (uint8_t)(0xA0 ^ (it * 7));
        for (size_t bi = 0; bi < sizeof(bogus); bi++)
            ((uint8_t *)&bogus)[bi] = 0x5A;

        for (it = 0; it < 50; it++) {
            xmm_fill(pat);
            (void)mach_thread_self();
            xmm_read(got);
            if (memcmp(pat, got, 128) != 0)
                ctl_bad++;

            xmm_fill(pat);
            kr = urmach_cap_verify(&bogus, cap_self(), RESOURCE_BLK_DEVICE, 1, 0);
            xmm_read(got);
            if (kr != CAP_ERR_INTERNAL)
                hmac_ran = 1;
            if (memcmp(pat, got, 128) != 0) {
                if (hmac_bad == 0)
                    memcpy(snap, got, 128);
                else if (memcmp(snap, got, 128) == 0)
                    stable++;
                hmac_bad++;
                for (unsigned r = 0; r < 8; r++)
                    if (memcmp(pat + 16*r, got + 16*r, 16) != 0)
                        reg_mask |= 1u << r;
            }
        }

        if (ctl_bad != 0) {
            printf("cap_test: [#395] WRONG — probe INVALID: control trap "
                   "clobbered xmm %d/50 (trap round-trip does not preserve "
                   "FPU)\n", ctl_bad);
            pass = 0;
        } else if (!hmac_ran) {
            printf("cap_test: [#395] probe NOT ASKED — cap key not set, "
                   "HMAC never ran (#591)\n");
        } else if (hmac_bad == 0) {
            printf("cap_test: [#395] xmm preserved across cap_verify "
                   "(50/50): OK\n");
        } else {
            printf("cap_test: [#395] WRONG — CONFIRMED: cap_verify clobbered "
                   "xmm %d/50, regs 0x%02x, stable %d/%d\n",
                   hmac_bad, reg_mask, stable, hmac_bad > 1 ? hmac_bad - 1 : 0);
            printf("cap_test: [#395]   xmm0 after: %02x%02x%02x%02x...\n",
                   snap[0], snap[1], snap[2], snap[3]);
            pass = 0;
        }
    }

    /*
     * Test [2]: device_open_cap with a zero-filled token must return
     * KERN_NO_ACCESS from block_device_server.  Tries the virtio-blk and
     * AHCI first-partition names in turn; if neither is registered in the
     * name server the arm says NOT ASKED rather than failing the suite:
     * whether the board carries a disk is the harness's to say (#591).
     */
    /*
     * ── The subject is chosen, not raced for (#529) ───────────────────
     *
     * 🔴 THIS USED TO TAKE WHICHEVER NAME APPEARED FIRST, and that decided
     * what arm [12] was testing.  The block server publishes the partitions
     * of its controllers one after the other ('virtio_blk0a' and then 'ahci0a'
     * under run-x86_64.sh), so a lookup landing between the two saw only one
     * of them -- and the arm's verdict became a report of when it happened to
     * look.  Twelve boots in twenty failed that way at -smp 4, on this branch
     * and on the baseline alike.
     *
     * 🔑 So each candidate gets the WHOLE budget before the next is
     * considered.  The list is a preference, not a race, and virtio-blk is
     * first on purpose: the capability path had never been exercised on it --
     * virtio-blk carried no physical DMA entry points until this same issue
     * added them -- and under run-x86_64.sh it is also the boot disk, the
     * partition every server is loaded from.  Under run-qemu.sh it is the boot
     * disk only with --virtio-first, so whether the chosen partition is the
     * boot disk is asked of "disk0a" (#592).
     *
     * ⚠️ The total wait is unchanged.  One thousand passes each rather than
     * two thousand over both, so a machine with neither disk waits exactly as
     * long as it used to and a machine with the preferred one answers just as
     * fast.
     */
    static const char * const candidates[] = { "virtio_blk0a", "ahci0a" };
    mach_port_t part_port = MACH_PORT_NULL;
    const char *found_name = NULL;
    /* Poll patiently for a BDS partition: HAL replay + MBR parse runs
     * in parallel with ipc_bench holding the CPU for several seconds.
     * The generous bound keeps the test stable across boot reordering
     * without hanging forever when no disk is present. */
    for (unsigned i = 0;
         i < sizeof(candidates) / sizeof(candidates[0]) && found_name == NULL;
         i++) {
        for (int tries = 0; tries < 1000; tries++) {
            if (netname_look_up(name_server_port, "",
                                (char *)candidates[i], &part_port) == KERN_SUCCESS) {
                found_name = candidates[i];
                break;
            }
            thread_switch(MACH_PORT_NULL, SWITCH_OPTION_WAIT, 50);
        }
        if (found_name == NULL)
            printf("cap_test: '%s' never appeared in the name server; "
                   "trying the next candidate\n", candidates[i]);
    }

    if (found_name == NULL) {
        /* NOT ASKED, as [14] says of a missing partition below (#591). */
        printf("cap_test: [2] device_open_cap negative — NOT ASKED, no "
               "partition in the name server (#591)\n");
    } else {
        int boot = is_the_boot_disk(part_port);

        printf("cap_test: the disk arms run on '%s'%s, %s\n", found_name,
               found_name == candidates[0]
               ? "" : " (not the preferred 'virtio_blk0a')",
               boot > 0 ? "the boot disk (disk0a)"
               : boot == 0 ? "not the boot disk (disk0a is another partition)"
               : "and 'disk0a' is not registered, so whether it is the boot "
                 "disk is not known");
        char zero_tok[CAP_TOKEN_MAX];
        memset(zero_tok, 0, sizeof(zero_tok));

        security_token_t null_sec = { { 0, 0 } };
        mach_port_t dev = MACH_PORT_NULL;
        kern_return_t dkr = device_open_cap(part_port,
                                            MACH_PORT_NULL,
                                            D_READ | D_WRITE,
                                            null_sec,
                                            (char *)found_name,
                                            zero_tok,
                                            (mach_msg_type_number_t)
                                                sizeof(struct uros_cap),
                                            &dev);
        if (dkr == KERN_NO_ACCESS) {
            printf("cap_test: [2] device_open_cap(%s) zero-token "
                   "rejected: OK\n", found_name);
        } else {
            printf("cap_test: [2] device_open_cap(%s) zero-token FAIL — "
                   "expected KERN_NO_ACCESS (%d), got %d\n",
                   found_name, KERN_NO_ACCESS, (int)dkr);
            pass = 0;
        }
    }

    /*
     * Test [3]: positive device_open_cap, then explicit device_close
     * (Issue #182).  The release is to be done as the close is answered,
     * and not left to the no-senders notification: this arm judges the
     * close's answer, and [4] the release (#1123).  It re-issues
     * device_close on the same name, whose receive right must have gone,
     * so that the second is a send error and not a second release: the
     * protocol-level "second close is harmless" guarantee.
     */
    if (found_name != NULL) {
        struct uros_cap tok;
        kern_return_t ckr = cap_request(RESOURCE_BLK_DEVICE,
                                        cap_name_hash(found_name),
                                        CAP_OP_BLK_READ | CAP_OP_BLK_WRITE,
                                        0,
                                        &tok);
        if (ckr != KERN_SUCCESS) {
            printf("cap_test: [3] WRONG — cap_request(%s) refused (kr=%d) on "
                   "a registered partition (#591)\n", found_name, ckr);
            pass = 0;
        } else {
            char ok_blob[CAP_TOKEN_MAX];
            memcpy(ok_blob, &tok, sizeof(tok));
            security_token_t null_sec = { { 0, 0 } };
            mach_port_t handle = MACH_PORT_NULL;
            kern_return_t okr = device_open_cap(part_port,
                                                MACH_PORT_NULL,
                                                D_READ | D_WRITE,
                                                null_sec,
                                                (char *)found_name,
                                                ok_blob,
                                                (mach_msg_type_number_t)sizeof(tok),
                                                &handle);
            if (okr == KERN_SUCCESS && handle != MACH_PORT_NULL) {
                printf("cap_test: [3] positive open ok, handle=0x%x — "
                       "calling device_close\n",
                       (unsigned)handle);

                if (!a_disk_reads_into_a_foreign_page(device_port, handle,
                                                      found_name))
                    pass = 0;

                kern_return_t ckr2 = device_close(handle);
                if (ckr2 == KERN_SUCCESS) {
                    printf("cap_test: [3] device_close ok — [4] asks whether "
                           "the handle's port went with it\n");
                } else {
                    printf("cap_test: [3] device_close FAIL — kr=%d\n",
                           (int)ckr2);
                    pass = 0;
                }

                /*
                 * Test [4]: a second close on the same name cannot release
                 * the handle again (#1104).  The block server's release,
                 * blk_handle_destroy(), destroys the handle's port before
                 * the first close is answered, so this one finds a dead
                 * name: MACH_SEND_INVALID_DEST, and ds_device_close() is
                 * never entered.  That answer is the release seen from
                 * here -- the port went with the first close, once -- and
                 * any other, KERN_SUCCESS above all, is a port that
                 * outlived it, through which the server can release the
                 * handle a second time.  The line used to print the
                 * answer and judge nothing, "must NOT trigger a second
                 * server-side release" in its own words; in 10026 lines of
                 * victus's logs it was MACH_SEND_INVALID_DEST every time.
                 */
                kern_return_t ckr3 = device_close(handle);
                if (ckr3 == MACH_SEND_INVALID_DEST) {
                    printf("cap_test: [4] a second device_close on the "
                           "closed handle: MACH_SEND_INVALID_DEST -- its port "
                           "went with the first close, which released it "
                           "once, and nothing is left to release again "
                           "(#1104)\n");
                } else {
                    printf("cap_test: [4] WRONG — a second device_close on "
                           "the closed handle answered %d (0x%x), not "
                           "MACH_SEND_INVALID_DEST: its port outlived the "
                           "first close, so the block server can release "
                           "the handle again (#1104)\n",
                           (int)ckr3, (unsigned)ckr3);
                    pass = 0;
                }

                (void)mach_port_deallocate(mach_task_self(), handle);
            } else {
                printf("cap_test: [3] positive open FAIL — kr=%d\n",
                       (int)okr);
                pass = 0;
            }
        }
    }

    /*
     * Test [5]: per-handle revocation (Issue #183).  Open a fresh
     * handle on the same partition with a NEW cap_id, do a small read
     * (must succeed), call cap_revoke on that cap_id, then issue
     * another read (must fail with KERN_NO_ACCESS because BDS marked
     * the handle as revoked from the cap_revoke_notify back-channel).
     *
     * BDS is single-threaded: by the time cap_revoke returns, the
     * notify message is already in BDS's port set; the next read on
     * the same handle is processed *after* the notify in FIFO order,
     * so the revoked flag is observed without any sleep.
     */
    if (found_name != NULL) {
        struct uros_cap tok5;
        kern_return_t ck5 = cap_request(RESOURCE_BLK_DEVICE,
                                        cap_name_hash(found_name),
                                        CAP_OP_BLK_READ | CAP_OP_BLK_WRITE,
                                        0,
                                        &tok5);
        if (ck5 != KERN_SUCCESS) {
            printf("cap_test: [5] WRONG — cap_request(%s) refused (kr=%d) on "
                   "a registered partition (#591)\n", found_name, (int)ck5);
            pass = 0;
        } else {
            char blob5[CAP_TOKEN_MAX];
            memcpy(blob5, &tok5, sizeof(tok5));
            security_token_t null_sec = { { 0, 0 } };
            mach_port_t h5 = MACH_PORT_NULL;
            kern_return_t okr5 = device_open_cap(part_port,
                                                 MACH_PORT_NULL,
                                                 D_READ | D_WRITE,
                                                 null_sec,
                                                 (char *)found_name,
                                                 blob5,
                                                 (mach_msg_type_number_t)sizeof(tok5),
                                                 &h5);
            if (okr5 != KERN_SUCCESS || h5 == MACH_PORT_NULL) {
                printf("cap_test: [5] open FAIL kr=%d\n", (int)okr5);
                pass = 0;
            } else {
                /* Pre-revoke: small read must succeed. */
                io_buf_ptr_t  buf = NULL;
                mach_msg_type_number_t got = 0;
                kern_return_t rkr1 = device_read(h5, 0, 0, 512,
                                                 &buf, &got);
                if (rkr1 == KERN_SUCCESS) {
                    printf("cap_test: [5] pre-revoke read ok (%u bytes)\n",
                           (unsigned)got);
                    if (buf && got > 0)
                        (void)vm_deallocate(mach_task_self(),
                                            (vm_offset_t)buf, got);
                } else {
                    printf("cap_test: [5] pre-revoke read FAIL kr=%d\n",
                           (int)rkr1);
                    pass = 0;
                }

                /* Revoke the cap.  BDS receives cap_revoke_notify
                 * synchronously via its main port set. */
                kern_return_t rvk = cap_revoke(tok5.cap_id);
                /* Note: sa_mach printf doesn't grok %llu; print kr on
                 * its own line so the int doesn't slip on the va_list. */
                printf("cap_test: [5] cap_revoke kr=%d\n", (int)rvk);
                if (rvk != KERN_SUCCESS) {
                    printf("cap_test: [5] cap_revoke FAIL\n");
                    pass = 0;
                }

                /* Post-revoke: same handle must reject I/O. */
                io_buf_ptr_t  buf2 = NULL;
                mach_msg_type_number_t got2 = 0;
                kern_return_t rkr2 = device_read(h5, 0, 0, 512,
                                                 &buf2, &got2);
                if (rkr2 == KERN_NO_ACCESS) {
                    printf("cap_test: [5] post-revoke read rejected: OK\n");
                } else {
                    printf("cap_test: [5] post-revoke read FAIL — "
                           "expected KERN_NO_ACCESS (%d), got %d (%u bytes)\n",
                           KERN_NO_ACCESS, (int)rkr2, (unsigned)got2);
                    if (buf2 && got2 > 0)
                        (void)vm_deallocate(mach_task_self(),
                                            (vm_offset_t)buf2, got2);
                    pass = 0;
                }

                (void)device_close(h5);
                (void)mach_port_deallocate(mach_task_self(), h5);
            }
        }
    }

    /* #747: and a handle ends with its capability's deadline. */
    if (found_name == NULL)
        printf("cap_test: [54] NOT ASKED — no partition in the name server "
               "(#747)\n");
    else if (!a_handle_ends_with_its_deadline(part_port, found_name))
        pass = 0;

    if (!bad_descriptor_unwind())
        pass = 0;

    /*
     * #443.  Two stubs compiled on opposite sides of the tree.
     *
     * [7] mach_port_type is msgh_id 3204 and wants exactly 36 bytes; the
     *     kernel is the half where these checks were off from the port.
     * [8] netname_look_up is msgh_id 1041 and wants 48 upwards; name_server
     *     is userland, where they have always been on and always silent.
     *
     * Sizes and ids come from the generated stubs, and the _Static_asserts
     * #416 put around them are what keeps those numbers honest per target.
     */
    if (!mig_check_fires("[7] kernel stub (mach_port_allocate)",
                         mach_task_self(), 3204, 32))
        pass = 0;

    if (name_server_port != MACH_PORT_NULL &&
        !mig_check_fires("[8] userland stub (netname_look_up)",
                         name_server_port, 1041, 40))
        pass = 0;

    if (!subsystem_name_is_not_a_pointer())
        pass = 0;

    if (!subsystem_survives_a_failed_allocation())
        pass = 0;

    if (!a_device_has_one_driver(device_port))
        pass = 0;

    if (!the_manifest_refuses_what_it_does_not_declare())
        pass = 0;

    if (!the_master_port_bypasses_the_manifest(device_port))
        pass = 0;

    /*
     * #546.  host_port is the PRIVILEGED host port: do_bootstrap_ports builds
     * it from realhost.host_priv_self, so vm_wire is expected to accept it.
     */
    if (!a_wired_page_can_be_given_back(host_port))
        pass = 0;

    /* #552: the semaphore stubs this target never had, exercised. */
    if (!the_kernel_semaphores_answer(mach_task_self()))
        pass = 0;

    /* #708: and a timed wait under a second, which never waited. */
    if (!the_semaphore_waits_as_long_as_told(mach_task_self()))
        pass = 0;

    /* #708: a futex's, rounded down to a tick. */
    if (!a_futex_waits_as_long_as_told())
        pass = 0;

    /* #924: and a WAITV woken by a wake meant for its slot's last owner. */
    if (!a_waitv_takes_no_late_wake())
        pass = 0;

    /* #708: and mach_msg()'s past 2^32 / hz ms, wrapped. */
    if (!a_long_receive_timeout_is_long())
        pass = 0;

    /* #707: a signal in flight ends one wait, the one it was for. */
    if (!a_signal_in_flight_ends_one_wait(mach_task_self()))
        pass = 0;

    /* #597: no task reaches the configuration ports, claimed or not. */
    if (!the_pci_config_ports_are_the_kernels(device_port))
        pass = 0;

    /* #620: and no task reaches a port it has not claimed. */
    if (!a_port_no_claim_covers_is_refused(device_port))
        pass = 0;

    /* #599: a DMA buffer is freed by its owner, whole, once. */
    if (!a_buffer_is_freed_whole_and_once(device_port))
        pass = 0;

    /* #599: and its free takes its mapping, not whatever is there now. */
    if (!a_free_takes_its_mapping_not_the_address(device_port))
        pass = 0;

    /*
     * #532 runs last and on every candidate.  By this point the name server
     * has had the whole test's worth of time, so a partition that is absent
     * here is absent, not late -- and a short budget is enough to say so.
     */
    int b2_done = 0;		/* #599: the handle arms run once */
    int released_asked = 0;	/* #713: [65] runs once */
    for (unsigned i = 0;
         i < sizeof(candidates) / sizeof(candidates[0]); i++) {
        mach_port_t p = MACH_PORT_NULL;

        if (netname_look_up(name_server_port, "", (char *)candidates[i], &p)
            != KERN_SUCCESS) {
            /*
             * 🔑 NOT ASKED, the third word, and not WRONG (#591).  This
             * binary cannot tell a board without the controller from one
             * that lost it -- i386's default board has no virtio-blk, so
             * there this line is printed for virtio_blk0a on every boot.
             * Whether the controller should be here is the harness's
             * question: it knows what it put on the board, and fails a
             * boot whose controller never attached (disks-attached.sh).
             * Said in the words the harnesses count, where it had read as
             * neither a failure nor a question set aside.
             */
            printf("cap_test: [14] '%s' NOT ASKED — not registered, so the "
                   "arm cannot run on that controller (#591)\n",
                   candidates[i]);
            continue;
        }
        if (!the_bytes_must_fit_the_pages(device_port, p, candidates[i]))
            pass = 0;
        /*
         * The writes go where nobody else holds the partition (#596): the
         * candidate, else its disk's partition c, else nowhere, said.  It
         * used to be "not the boot disk" (#592), and ext_server mounts
         * ahci0a as / by that name, so where ahci0a is not disk0a --
         * run-x86_64.sh, run-qemu.sh --virtio-first -- they landed in a
         * mounted filesystem.
         */
        {
            mach_port_t tport = MACH_PORT_NULL;
            char        tname[32] = "";

            if (scratch_target(p, candidates[i], &tport, tname,
                               sizeof(tname))
                && the_write_half(device_port, tport, tname) == 0)
                pass = 0;
            if (!a_handle_moves_data_only_its_way(device_port, p,
                                                  candidates[i], tport,
                                                  tname))
                pass = 0;		/* #614 */
            if (tport != MACH_PORT_NULL &&
                !a_handle_stays_inside_its_partition(device_port, tport,
                                                     tname))
                pass = 0;		/* #711 */
            /* #713: once, where the count of holders is this task's alone. */
            if (tport != MACH_PORT_NULL && !released_asked) {
                released_asked = 1;
                if (!a_handle_is_released_when_its_last_holder_dies(tport,
                                                                    tname))
                    pass = 0;
            }
            if (tport != MACH_PORT_NULL && tport != p)
                (void)mach_port_deallocate(mach_task_self(), tport);
        }
        if (!pages_lent_to_the_disk_come_back(device_port, p, candidates[i]))
            pass = 0;			/* #1196 */
        /* #537 step 3: on the controller behind the IOMMU, whichever is first. */
        if (strcmp(candidates[i], "ahci0a") == 0 &&
            !a_revoked_translation_is_refused(device_port, p, candidates[i]))
            pass = 0;
        /* #599: once, on the first candidate that is there. */
        if (!b2_done) {
            if (!a_page_nobody_granted_is_refused(device_port, p,
                                                  candidates[i]))
                pass = 0;
            if (!a_capability_is_its_handles(device_port, p, candidates[i]))
                pass = 0;
            if (!revoking_a_capability_takes_the_mapping_down(device_port, p,
                                                              candidates[i]))
                pass = 0;
            if (!a_handle_refuses_rather_than_evicts(device_port, p,
                                                     candidates[i]))
                pass = 0;
            if (!a_buffer_capability_is_a_buffers(device_port, p,
                                                  candidates[i]))
                pass = 0;
            if (!many_pages_in_one_request(device_port, p, candidates[i]))
                pass = 0;		/* #537 */
            b2_done = 1;
        }
        (void)mach_port_deallocate(mach_task_self(), p);
    }
    if (!released_asked)
        printf("cap_test: [65] NOT ASKED — no partition nobody else holds, "
               "where the count of a handle's holders is this task's (#713)\n");

    /* #743: last, because exec_server starts well after this task. */
    if (!an_execd_program_gets_what_its_caller_may_hand_on(host_port))
        pass = 0;
    if (!exec_server_holds_nothing_of_a_spawn(host_port))
        pass = 0;		/* #926 */
    if (!proc_server_holds_only_a_reduced_port(host_port))
        pass = 0;		/* #927 */
    if (!proc_server_knows_a_child_that_has_ended(host_port))
        pass = 0;		/* #1199 */
    if (!a_signal_reaches_a_process_in_its_execve())
        pass = 0;		/* #1200 */
    if (!proc_server_has_the_children_a_process_leaves())
        pass = 0;		/* #1171 */
    if (!cap_server_keeps_identities(host_port, device_port))
        pass = 0;		/* #938 */
    if (ct_window_refused)
        printf("cap_test: the realtime clock was refused: some windows were "
               "counted in their waits, of a tick more each since 963ca2cc "
               "(#1009)\n");

    if (pass) {
        printf("cap_test: ALL TESTS PASSED\n");
        return 0;
    }
    printf("cap_test: SOME TESTS FAILED\n");
    return 1;
}
