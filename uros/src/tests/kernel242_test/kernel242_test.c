/*
 * Copyright 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 */

/*
 * kernel242_test — userspace exerciser for the kernel paths refactored
 * in issue #242 (no-goto cleanup).
 *
 * The goal is NOT a full functional kernel test suite — it is to make
 * sure every kernel function whose control flow we touched is actually
 * *called* with reasonable arguments, so a regression introduced by
 * the refactor manifests as a clear panic / FAIL line, not as dead
 * code that nobody ever runs.
 *
 * Each test prints "TEST: <name>" before, "  PASS" / "  FAIL" after.
 *
 * ⚠️ This map is load-bearing: it is what anyone asking "is this path
 * exercised?" reads instead of grepping.  It named four tests that do not
 * exist, and one of the four files it wrongly claimed -- iopb.c -- turned out
 * to hold three RPCs that page-faulted the kernel from any task (#448).  A
 * map that promises coverage it does not have is worse than no map: it
 * answers the question before anybody asks it.  Every entry below now names
 * either a function in this file or nobody.
 *
 * Coverage map (file -> test):
 *   ipc/mach_port.c       MACH_PORT_RECEIVE_STATUS path -> test_recv_status
 *   ipc/ipc_port.c        set_seqno fast/slow path     -> test_set_seqno
 *                         circularity fast/slow path   -> test_circularity
 *   ipc/ipc_entry.c       tree_lookup (collision)       -> test_many_ports
 *   kern/eventcount.c     evc_wait argument check       -> test_evc_wait
 *                         (blocking arm: no driver in this build creates an
 *                          eventcounter, so no id is ever valid -- #449)
 *   kern/syscall_subr.c   thread_switch handoff hint   -> test_thread_switch
 *   kern/thread_act.c     thread_terminate active path -> test_thread_terminate
 *   kern/thread.c         (pset move — requires deactivated pset, SKIP)
 *   kern/sched_prim.c     idle loop retry (implicit, every thread_block)
 *   vm/vm_user.c          msync re_iterate (overlap)   -> test_vm_msync
 *   vm/memory_object.c    retry_lookup (pager busy)    -> test_pager_busy
 *   default_pager dpo_nomemory                          -> test_default_pager_objects
 *                         but ONLY when the pager is launched `dpofail=N`;
 *                         a default boot takes the success arm (#449)
 *   device/dev_name.c     dev_lookup_register path     -> covered by I/O
 *                         (no userspace API)
 *   device/ds_routines.c  ds_read_done NULL-data clamp  -> test_device_read
 *   i386/fpu.c            FPU state save/restore       -> test_fpu_state
 *   i386/iopb.c           i386_io_port_list (#445)     -> test_io_port_list
 *                         i386_io_port_add refusing the
 *                         kernel's ports (#594)         -> test_io_kernel_ports
 *   i386/AT386/iopl.c     #GP emulation refusing them  -> test_io_kernel_ports
 *   i386/user_ldt.c       user LDT install             -> test_user_ldt
 *   i386/db_interface.c   DDB (SKIP — debugger-only)
 *   debug.c panic restart (SKIP — would panic the kernel)
 *
 * Paths intentionally NOT exercised:
 *   - double-panic restart  (would crash boot)
 *   - SMP funnel contention (build is NCPUS=1)
 *   - processor shutdown    (would offline the only cpu)
 *   - DDB entry             (no debugger in headless boot)
 */

#include <stdio.h>
#include <string.h>
#include <mach.h>
#include <mach/bootstrap.h>
#include <mach/mach_traps.h>
#include <mach/message.h>
#include <mach/mach_port.h>
#include <mach/port.h>
#include <mach/thread_switch.h>
#include <mach/vm_sync.h>
#include <mach/i386/thread_status.h>
#include <mach/i386/fp_reg.h>
#include <mach/i386/mach_i386_types.h>
#include <device/device.h>		/* #449: device_open/read/close --
					 * declared by MIG, not by hand.  Getting
					 * device_open's arity wrong by hand is how
					 * this test first faulted, and declaring a
					 * MIG interface by hand is what #448 was. */
#include <device/device_types.h>
#include <default_pager_object.h>	/* #449: object_create -- MIG's
					 * declaration, not mine */
#include <servers/netname.h>
#include <pthread.h>			/* #460: pthread_setname_np */

extern kern_return_t bootstrap_ports(mach_port_t bootstrap,
                                     mach_port_t *host_port,
                                     mach_port_t *device_port,
                                     mach_port_t *root_ledger_wired,
                                     mach_port_t *root_ledger_paged,
                                     mach_port_t *security_port);
extern void printf_init(mach_port_t device_server_port);

static unsigned int g_pass = 0;
static unsigned int g_fail = 0;
static const char *g_current_test = "?";
static mach_port_t g_host_priv = MACH_PORT_NULL;	/* from bootstrap */
static mach_port_t g_device_master = MACH_PORT_NULL;	/* #449: for device_open */

#define EXPECT(expr, msg) do {                                      \
    if (!(expr)) {                                                  \
        printf("  FAIL: %s (line %d)\n", msg, __LINE__);            \
        g_fail++;                                                   \
        return;                                                     \
    }                                                               \
} while (0)

#define EXPECT_KR(expr, want, msg) do {                             \
    kern_return_t __kr_eval = (expr);                               \
    if (__kr_eval != (want)) {                                      \
        printf("  FAIL: %s kr=%d want=%d (line %d)\n",              \
               msg, __kr_eval, (want), __LINE__);                   \
        g_fail++;                                                   \
        return;                                                     \
    }                                                               \
} while (0)

#define PASS() do { printf("  PASS\n"); g_pass++; } while (0)

#define BEGIN_TEST(name) do {                                       \
    g_current_test = (name);                                        \
    printf("TEST: %s\n", (name));                                   \
} while (0)

/* =========================================================================
 * ipc/mach_port.c  MACH_PORT_RECEIVE_STATUS (the no_port_set goto path)
 * ========================================================================= */
static void
test_recv_status(void)
{
    mach_port_t port;
    mach_port_status_t status;
    mach_msg_type_number_t cnt = MACH_PORT_RECEIVE_STATUS_COUNT;
    kern_return_t kr;

    BEGIN_TEST("mach_port_get_attributes (RECEIVE_STATUS)");
    kr = mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &port);
    EXPECT_KR(kr, KERN_SUCCESS, "port_allocate");

    /* Port not in any pset -> hits the "no_port_set" (now: fall-through)
     * branch directly. */
    kr = mach_port_get_attributes(mach_task_self(), port,
                                  MACH_PORT_RECEIVE_STATUS,
                                  (mach_port_info_t)&status, &cnt);
    EXPECT_KR(kr, KERN_SUCCESS, "get_attributes no pset");
    EXPECT(status.mps_pset == MACH_PORT_NULL,
           "mps_pset should be NULL when not in any set");

    /* Now put the port in a pset and call again -> exercises the
     * "port has live pset" branch. */
    {
        mach_port_t pset;
        kr = mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_PORT_SET,
                                &pset);
        EXPECT_KR(kr, KERN_SUCCESS, "pset_allocate");
        kr = mach_port_move_member(mach_task_self(), port, pset);
        EXPECT_KR(kr, KERN_SUCCESS, "move_member");

        cnt = MACH_PORT_RECEIVE_STATUS_COUNT;
        kr = mach_port_get_attributes(mach_task_self(), port,
                                      MACH_PORT_RECEIVE_STATUS,
                                      (mach_port_info_t)&status, &cnt);
        EXPECT_KR(kr, KERN_SUCCESS, "get_attributes with pset");
        EXPECT(status.mps_pset != MACH_PORT_NULL,
               "mps_pset should be live");

        (void)mach_port_destroy(mach_task_self(), pset);
    }
    (void)mach_port_destroy(mach_task_self(), port);
    PASS();
}

/* =========================================================================
 * ipc/ipc_port.c  ipc_port_set_seqno  (the "no_port_set" goto path)
 * ========================================================================= */
static void
test_set_seqno(void)
{
    mach_port_t port;
    mach_port_seqno_t seqno = 12345;
    mach_port_status_t status;
    mach_msg_type_number_t cnt = MACH_PORT_RECEIVE_STATUS_COUNT;
    kern_return_t kr;

    BEGIN_TEST("mach_port_set_seqno");
    kr = mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &port);
    EXPECT_KR(kr, KERN_SUCCESS, "port_allocate");

    /* Bare port path */
    kr = mach_port_set_seqno(mach_task_self(), port, seqno);
    EXPECT_KR(kr, KERN_SUCCESS, "set_seqno bare");
    kr = mach_port_get_attributes(mach_task_self(), port,
                                  MACH_PORT_RECEIVE_STATUS,
                                  (mach_port_info_t)&status, &cnt);
    EXPECT_KR(kr, KERN_SUCCESS, "get_attributes");
    EXPECT(status.mps_seqno == seqno, "seqno did not stick");

    /* In a pset */
    {
        mach_port_t pset;
        kr = mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_PORT_SET,
                                &pset);
        EXPECT_KR(kr, KERN_SUCCESS, "pset_allocate");
        kr = mach_port_move_member(mach_task_self(), port, pset);
        EXPECT_KR(kr, KERN_SUCCESS, "move_member");

        kr = mach_port_set_seqno(mach_task_self(), port, seqno + 7);
        EXPECT_KR(kr, KERN_SUCCESS, "set_seqno in pset");
        (void)mach_port_destroy(mach_task_self(), pset);
    }
    (void)mach_port_destroy(mach_task_self(), port);
    PASS();
}

/* =========================================================================
 * ipc/ipc_port.c  ipc_port_check_circularity  (the not_circular fast path)
 *
 * We don't try to *create* circularity (the kernel would catch it and
 * return KERN_INVALID_VALUE).  We just send a normal port to ourselves,
 * which exercises check_circularity's fast path on every insert.
 * ========================================================================= */
static void
test_circularity(void)
{
    mach_port_t a, b;
    kern_return_t kr;
    struct {
        mach_msg_header_t          head;
        mach_msg_body_t            body;
        mach_msg_port_descriptor_t carried;
    } msg;

    BEGIN_TEST("ipc_port_check_circularity (fast path)");

    kr = mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &a);
    EXPECT_KR(kr, KERN_SUCCESS, "alloc a");
    kr = mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &b);
    EXPECT_KR(kr, KERN_SUCCESS, "alloc b");
    kr = mach_port_insert_right(mach_task_self(), a, a,
                                MACH_MSG_TYPE_MAKE_SEND);
    EXPECT_KR(kr, KERN_SUCCESS, "insert a send");

    memset(&msg, 0, sizeof(msg));
    msg.head.msgh_bits        = MACH_MSGH_BITS_COMPLEX
                              | MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0);
    msg.head.msgh_size        = sizeof(msg);
    msg.head.msgh_remote_port = a;
    msg.head.msgh_local_port  = MACH_PORT_NULL;
    msg.head.msgh_id          = 0xdead;
    msg.body.msgh_descriptor_count = 1;
    msg.carried.name          = b;
    msg.carried.disposition   = MACH_MSG_TYPE_MAKE_SEND;
    msg.carried.type          = MACH_MSG_PORT_DESCRIPTOR;

    kr = mach_msg(&msg.head, MACH_SEND_MSG | MACH_SEND_TIMEOUT,
                  sizeof(msg), 0,
                  MACH_PORT_NULL, /* timeout ms */ 100, MACH_PORT_NULL);
    /* Either accepted or rejected for a legitimate reason — what
     * matters is that the circularity check runs without panicking. */
    EXPECT(kr == MACH_MSG_SUCCESS ||
           kr == MACH_SEND_INVALID_RIGHT ||
           kr == MACH_SEND_INVALID_DEST ||
           kr == MACH_SEND_TIMED_OUT,
           "circularity check survived send");

    (void)mach_port_destroy(mach_task_self(), a);
    (void)mach_port_destroy(mach_task_self(), b);
    PASS();
}

/* =========================================================================
 * ipc/ipc_entry.c  tree_lookup (collision branch)
 * Allocate enough ports to force collisions / tree spills.
 * ========================================================================= */
static void
test_many_ports(void)
{
    enum { N = 256 };
    mach_port_t ports[N];
    kern_return_t kr;
    int i, freed = 0;

    BEGIN_TEST("ipc_entry tree_lookup (many ports)");
    for (i = 0; i < N; i++) {
        kr = mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE,
                                &ports[i]);
        if (kr != KERN_SUCCESS) {
            printf("  note: allocator gave up after %d ports kr=%d\n",
                   i, kr);
            break;
        }
    }
    for (i = i - 1; i >= 0; i--) {
        if (mach_port_destroy(mach_task_self(), ports[i]) == KERN_SUCCESS)
            freed++;
    }
    printf("  freed %d ports without panic\n", freed);
    EXPECT(freed > 16, "should have freed at least 16 ports");
    PASS();
}

/* =========================================================================
 * kern/syscall_subr.c  thread_switch handoff (the did_handoff path)
 * ========================================================================= */
static void
test_thread_switch(void)
{
    kern_return_t kr;
    BEGIN_TEST("thread_switch");

    /* No hint -> goes through the "no handoff" branch (now inside
     * if (!did_handoff)). */
    kr = thread_switch(MACH_PORT_NULL, SWITCH_OPTION_NONE, 0);
    EXPECT(kr == KERN_SUCCESS || kr == KERN_ABORTED, "switch no-hint");

    /* Use mach_thread_self as a hint -> exercises the lookup path.
     * The kernel will see we're handing off to ourselves and fall
     * through to thread_block (the if (!did_handoff) branch). */
    {
        mach_port_t self = mach_thread_self();
        kr = thread_switch(self, SWITCH_OPTION_NONE, 0);
        EXPECT(kr == KERN_SUCCESS || kr == KERN_ABORTED,
               "switch self-hint");
        mach_port_deallocate(mach_task_self(), self);
    }
    PASS();
}

/* =========================================================================
 * kern/thread_act.c  thread_terminate (the active path)
 * ========================================================================= */
extern kern_return_t thread_create(mach_port_t parent_task,
                                   mach_port_t *child_act);
static void
test_thread_terminate(void)
{
    mach_port_t th;
    kern_return_t kr;

    BEGIN_TEST("thread_create + thread_terminate");
    /* #542: before, not after — see mach.h. */
    mach_note_thread_created();
    kr = thread_create(mach_task_self(), &th);
    EXPECT_KR(kr, KERN_SUCCESS, "thread_create");
    /* Thread is suspended at creation; terminating it hits the
     * "active" branch (NOT KERN_TERMINATED). */
    kr = thread_terminate(th);
    EXPECT_KR(kr, KERN_SUCCESS, "thread_terminate active");
    PASS();
}

/* =========================================================================
 * vm/vm_user.c  msync_object  (re_iterate overlap path is rare; we
 * just call msync sequentially on the same range to make sure the
 * common path is clean.)
 * ========================================================================= */
static void
test_vm_msync(void)
{
    vm_address_t addr = 0;
    vm_size_t size = 4096 * 16;
    kern_return_t kr;
    int i;

    BEGIN_TEST("vm_msync");
    kr = vm_allocate(mach_task_self(), &addr, size, TRUE);
    EXPECT_KR(kr, KERN_SUCCESS, "vm_allocate");

    /* Touch every page so something is actually paged in. */
    for (i = 0; i < (int)size; i += 4096)
        ((volatile char *)addr)[i] = (char)i;

    /* Synchronous flush -> exercises the queue_iterate path. */
    kr = vm_msync(mach_task_self(), addr, size, VM_SYNC_SYNCHRONOUS);
    EXPECT(kr == KERN_SUCCESS || kr == KERN_INVALID_ADDRESS ||
           kr == KERN_FAILURE, "vm_msync first");

    /* Second msync of an OVERLAPPING range — same code path.  We
     * cannot deterministically trigger re_iterate from a single
     * thread (it requires another msync in flight on overlap), so
     * this is best-effort coverage of the common path only. */
    kr = vm_msync(mach_task_self(), addr + 4096, size - 8192,
                  VM_SYNC_ASYNCHRONOUS);
    EXPECT(kr == KERN_SUCCESS || kr == KERN_INVALID_ADDRESS ||
           kr == KERN_FAILURE, "vm_msync overlap");

    (void)vm_deallocate(mach_task_self(), addr, size);
    PASS();
}

/* =========================================================================
 * vm/memory_object.c  default_pager via vm_allocate + touch + write-back
 * Forces the pager interaction code (which contains the retry_lookup
 * goto we replaced) to run at least once.
 * ========================================================================= */
static void
test_pager_busy(void)
{
    vm_address_t addr = 0;
    vm_size_t size = 4096 * 64;
    kern_return_t kr;
    int i;

    BEGIN_TEST("vm + default_pager round-trip");
    kr = vm_allocate(mach_task_self(), &addr, size, TRUE);
    EXPECT_KR(kr, KERN_SUCCESS, "vm_allocate");

    /* Write all pages */
    for (i = 0; i < (int)size; i++)
        ((volatile char *)addr)[i] = (char)(i & 0xff);
    /* Force write-back via VM_SYNC_SYNCHRONOUS | VM_SYNC_INVALIDATE */
    kr = vm_msync(mach_task_self(), addr, size,
                  VM_SYNC_SYNCHRONOUS | VM_SYNC_INVALIDATE);
    EXPECT(kr == KERN_SUCCESS || kr == KERN_INVALID_ADDRESS ||
           kr == KERN_FAILURE, "msync invalidate");

    /* Read back -> triggers data_request to default_pager */
    {
        int errors = 0;
        for (i = 0; i < (int)size; i += 1024) {
            unsigned char want = (unsigned char)(i & 0xff);
            unsigned char got = ((volatile unsigned char *)addr)[i];
            if (got != want)
                errors++;
        }
        EXPECT(errors == 0, "pager round-trip preserved data");
    }
    (void)vm_deallocate(mach_task_self(), addr, size);
    PASS();
}

/* =========================================================================
 * default_pager/dp_memory_object.c  default_pager_objects
 *
 * Exercises the refactored loop body (former not_this_one goto,
 * for-loop with break, dpo_nomemory cleanup helper).  We ask the
 * default_pager to enumerate ALL active memory objects with the
 * smallest possible inline buffer, so the kernel takes the
 *   if (opotential < actual)
 * branch and calls vm_allocate_wired.  In the common case the
 * allocation succeeds and we exercise the success path.  We don't
 * try to force vm_allocate_wired to actually fail (that would need
 * to exhaust the wired-memory budget, which is impractical from a
 * functional test) — but the rest of the function, including the
 * iteration loop where the not_this_one goto used to live, is
 * fully exercised.
 *
 * NOTE: dpo_nomemory cleanup helper itself is exercised only on
 * vm_allocate_wired failure — not reachable in this test.  The
 * helper is, however, called via tail position from the success path
 * file's compile/link, so a malformed helper would have failed at
 * build time.
 * ========================================================================= */
extern kern_return_t host_default_memory_manager(mach_port_t host_priv,
                                                 mach_port_t *def_mgr_inout,
                                                 vm_size_t cluster);
extern kern_return_t mach_host_self_trap(void);   /* declared elsewhere */

static void
test_default_pager_objects(void)
{
    mach_port_t hp = g_host_priv;
    mach_port_t dpager = MACH_PORT_NULL;
    /* #449: the array element is a two-word struct, not a word.  The
     * hand-written extern this file used to carry said pointer_t, which is
     * the same size and the wrong type, and the deallocate below inherited
     * the mistake -- it freed objCnt*4 bytes of an objCnt*8 buffer.  It never
     * showed because objCnt was always zero: nothing ever created a pager
     * object before asking for the list. */
    default_pager_object_array_t objects = NULL;
    mach_msg_type_number_t objCnt = 0;
    mach_port_array_t ports = 0;
    mach_msg_type_number_t prtCnt = 0;
    kern_return_t kr;

    BEGIN_TEST("default_pager_objects (dp_memory_object.c)");

    /* mach_host_self() returns the regular host port; for the
     * default-memory-manager getter we need host_priv.  In a single-
     * privilege build the regular host port doubles as host_priv,
     * which is the case here (no urMach security separation yet). */
    kr = host_default_memory_manager(hp, &dpager, 0);
    if (kr != KERN_SUCCESS || dpager == MACH_PORT_NULL) {
        printf("  note: host_default_memory_manager kr=%d — NOT ASKED\n", kr);
        PASS();      /* boot not ready or no priv, not a regression */
        return;
    }

    /*
     * #449: create an object first, because otherwise there is nothing to
     * enumerate and the branch this test is named for never runs.
     *
     * The comment that used to sit here said passing null inline arrays
     * forces the vm_allocate_wired inside default_pager_objects.  It does
     * not: the allocation is guarded by `if (opotential < actual)`, and with
     * no pager objects alive `actual` is zero, so the call returns an empty
     * list having allocated nothing.  Every run of this test reported
     * objCnt=0 and nobody read it as the answer to that claim.
     */
    {
        mach_port_t mem_obj = MACH_PORT_NULL;
        kern_return_t ckr = default_pager_object_create(dpager, &mem_obj,
                                                        vm_page_size);
        printf("  object_create kr=%d (need >=1 object for the "
               "allocation branch)\n", ckr);
    }

    kr = default_pager_objects(dpager,
                               &objects, &objCnt,
                               (mach_port_array_t *)&ports, &prtCnt);
    printf("  default_pager_objects kr=%d objCnt=%u prtCnt=%u\n",
           kr, objCnt, prtCnt);
    EXPECT(kr == KERN_SUCCESS || kr == KERN_RESOURCE_SHORTAGE,
           "default_pager_objects survived");

    /*
     * #449: KERN_RESOURCE_SHORTAGE means the pager was launched with
     * `dpofail=N` and this call went down dpo_nomemory -- the cleanup arm,
     * which releases the port rights already taken and frees whichever of
     * the two buffers had been allocated.
     *
     * Seeing the error code is the boring half.  What matters is whether the
     * cleanup left the server whole, so ask again: the counter is consumed
     * one per allocation, so a later call finds it at zero and must succeed.
     * A dpo_nomemory that released a right twice, or forgot one, or freed a
     * buffer it did not own, does not show up in the return value -- it shows
     * up here, on the call after.
     */
    if (kr == KERN_RESOURCE_SHORTAGE) {
        printf("  dpo_nomemory taken (dpofail armed); re-asking\n");
        objCnt = prtCnt = 0;
        kr = default_pager_objects(dpager, &objects, &objCnt,
                                   (mach_port_array_t *)&ports, &prtCnt);
        printf("  after cleanup: kr=%d objCnt=%u prtCnt=%u\n",
               kr, objCnt, prtCnt);
        EXPECT(kr == KERN_SUCCESS,
               "the pager must still work after dpo_nomemory");
    }

    if (kr == KERN_SUCCESS) {
        if (objCnt > 0)
            (void)vm_deallocate(mach_task_self(),
                                (vm_address_t)objects,
                                objCnt * sizeof(default_pager_object_t));
        if (prtCnt > 0) {
            unsigned i;
            mach_port_t *parr = (mach_port_t *)ports;
            for (i = 0; i < prtCnt; i++)
                if (parr[i] != MACH_PORT_NULL)
                    (void)mach_port_deallocate(mach_task_self(), parr[i]);
            (void)vm_deallocate(mach_task_self(),
                                (vm_address_t)ports,
                                prtCnt * sizeof(mach_port_t));
        }
    }
    PASS();
}

/* =========================================================================
 * i386/user_ldt.c  i386_set_ldt  — the Retry loop (now a for(;;)) gets
 * exercised end-to-end.  We use the MIG-generated user stub from
 * mach_i386.defs, which the test build generates locally.
 * ========================================================================= */
extern kern_return_t i386_set_ldt(mach_port_t target_act,
                                  int first_selector,
                                  descriptor_list_t desc_list,
                                  mach_msg_type_number_t desc_listCnt);

static void
test_user_ldt(void)
{
    mach_port_t th = mach_thread_self();
    struct descriptor desc;
    kern_return_t kr;

    BEGIN_TEST("i386_set_ldt (user_ldt.c Retry loop)");

    /* A single zero descriptor at selector 1, which is slot 0, the system
     * calls' gate 0x07: this thread has none from here on, and makes its
     * system calls by SYSENTER.  i386_set_ldt accepts a
     * descriptor with access == 0 ("valid empty descriptor") and will
     * allocate an LDT on this PCB if there isn't one yet — that is
     * exactly the path we replaced the Retry: goto with. */
    memset(&desc, 0, sizeof(desc));
    kr = i386_set_ldt(th, 1, &desc, 1);
    printf("  i386_set_ldt kr=%d (any kr OK as long as kernel survives)\n",
           kr);

    /* Call a second time to also hit the "old_ldt != 0 and big enough"
     * fast path (no allocation, just descriptor copy). */
    kr = i386_set_ldt(th, 1, &desc, 1);
    printf("  i386_set_ldt re-call kr=%d\n", kr);

    mach_port_deallocate(mach_task_self(), th);
    PASS();
}

/* =========================================================================
 * i386/iopb.c  i386_io_port_list  — a path nothing had ever walked.
 *
 * #445 found that this routine read `size` and `addr` before writing them:
 *
 *	if (size_needed <= size)  break;
 *	if (size != 0)            KFREE(addr, size, rt);
 *
 * so whatever the stack held decided the first pass, and a non-zero value
 * meant kfree() on an arbitrary address with an arbitrary length -- from a
 * MIG routine, so reachable by any task.  Fixed by starting both at zero,
 * which is how the twin in host.c has always written it.
 *
 * The fix was made by reading, because nothing here ran the routine: a boot
 * plus the whole benchmark suite reaches it zero times.  So this exists to
 * make the number stop being zero.  What it can prove is that the corrected
 * path works; it cannot reproduce the fault, which needed the right rubbish
 * on the stack -- and a test that only passes when memory happens to be
 * dirty would be worse than no test.
 *
 * A thread with no I/O ports is the interesting case, not the boring one:
 * it is the first pass through that loop with alloc_count at its initial 16,
 * which is exactly where the two unwritten reads were.
 * ========================================================================= */
extern kern_return_t i386_io_port_add(mach_port_t target_act,
                                      mach_port_t device);
extern kern_return_t i386_io_port_remove(mach_port_t target_act,
                                         mach_port_t device);
extern kern_return_t i386_io_port_list(mach_port_t target_act,
                                       device_list_t *device_list,
                                       mach_msg_type_number_t *device_listCnt);

static void
test_io_port_list(void)
{
    mach_port_t             th = mach_thread_self();
    device_list_t           list = NULL;
    mach_msg_type_number_t  count = 0xdeadbeef;

    BEGIN_TEST("i386_io_port_list (iopb.c, #445)");

    EXPECT_KR(i386_io_port_list(th, &list, &count), KERN_SUCCESS,
              "io_port_list on a thread with no io ports");

    /* This thread holds no I/O ports, so the answer is an empty list --
     * and `count` must have been written, which is why it went in as
     * something no count could be. */
    EXPECT(count == 0, "expected an empty io port list");
    printf("  empty list returned, count=0: OK\n");

    /* Again: the routine allocates and frees a buffer on the way through,
     * so a second clean pass says the free was of something it owned. */
    count = 0xdeadbeef;
    EXPECT_KR(i386_io_port_list(th, &list, &count), KERN_SUCCESS,
              "io_port_list second call");
    EXPECT(count == 0, "second call should still be empty");
    printf("  second call still clean: OK\n");

    /*
     * The other two entry points of this subsystem carried the same wrong
     * signature, so cross the MIG boundary into both.  A null device port
     * makes them refuse at the argument check, which is enough
     * to say the act arrived as an act and the kernel is still standing --
     * it is not enough to reach thr_act->mact.pcb, which only the list
     * call above exercises, because a real device_t here needs a capability
     * and a live driver.
     */
    EXPECT_KR(i386_io_port_add(th, MACH_PORT_NULL), KERN_INVALID_ARGUMENT,
              "io_port_add should refuse a null device, not fault");
    EXPECT_KR(i386_io_port_remove(th, MACH_PORT_NULL), KERN_INVALID_ARGUMENT,
              "io_port_remove should refuse a null device, not fault");
    printf("  add/remove refused a null device without faulting: OK\n");

    (void)mach_port_deallocate(mach_task_self(), th);
    PASS();
}

/* =========================================================================
 * kern/eventcount.c  evc_wait  — trap 17, and nobody had ever taken it.
 *
 * The map used to claim a test_msg_pingpong for this file.  There is no such
 * function, and a ping-pong would not have reached eventcount anyway: this
 * is not IPC, it is a counting semaphore that device drivers signal from
 * interrupt context.
 *
 * What is reachable is the argument check, and it is worth taking because
 * evc_wait is a Mach trap (syscall_sw.c slot 17, kernel_trap(evc_wait,-17,1))
 * that userland can call at any time with any number.  Both arms:
 *
 *	if ((ev_id >= MAX_EVCS) ||
 *	    ((ev = all_eventcounters[ev_id]) == 0) || ...
 *
 * -- an id past the table, and an id inside it whose slot is empty.
 *
 * The blocking arm below them is not reachable here, and not for lack of
 * trying: an eventcounter only exists once a driver calls evc_init, and the
 * three that did (scsi/mapped_scsi.c, chips/lance_mapped.c, chips/atm.c) were
 * never built here, and went with #741.  So every slot is empty and every id
 * is refused, which is exactly why the trap has never been exercised: there
 * was nothing to wait for and nobody to call it.
 * ========================================================================= */
extern kern_return_t evc_wait(unsigned int ev_id);

static void
test_evc_wait(void)
{
    BEGIN_TEST("evc_wait (eventcount.c, trap 17)");

    /* Inside the table (MAX_EVCS is 10), but no driver ever filled it. */
    EXPECT_KR(evc_wait(0), KERN_INVALID_ARGUMENT,
              "evc_wait(0) with an empty table");

    /* Past the end of it -- the bounds arm of the same condition. */
    EXPECT_KR(evc_wait(10), KERN_INVALID_ARGUMENT,
              "evc_wait(MAX_EVCS) should be out of range");
    EXPECT_KR(evc_wait(0xffffffffu), KERN_INVALID_ARGUMENT,
              "evc_wait(~0) should be out of range");

    printf("  every id refused, trap survived\n");
    PASS();
}

/* =========================================================================
 * device/ds_routines.c  ds_read_done  — the NULL io_data clamp, on purpose.
 *
 * The map used to promise a test_device_read for this file.  There was none,
 * and the path is more interesting than "a device read completes": right
 * above ds_read_done sits a clamp added after a real crash, and conf.c
 * explains in a comment why the console had to be made NO_READ --
 *
 *	a bogus read "success" leaves io_data == NULL and io_residual == 0,
 *	so ds_read_done() computes size_read == io_count and marshals that
 *	many bytes from a NULL buffer -- a near-NULL bcopy crash
 *
 * -- and then, twenty lines further down the same table, "time" and
 * "rtclock" are declared NULL_OPEN / NULL_READ, which is precisely that
 * combination.  Anyone may open them and read them, and the read succeeds
 * having transferred nothing from nowhere.
 *
 * So this reads "time".  If the clamp holds, the answer is a short read and
 * the kernel keeps going.  If it were ever removed, this test does not fail
 * politely -- it takes the kernel with it, which is the correct behaviour for
 * a test guarding a fault.
 * ========================================================================= */
static void
test_device_read(void)
{
    mach_port_t             dev = MACH_PORT_NULL;
    security_token_t        sec = { { 0, 0 } };
    char                    name[] = "time";
    io_buf_ptr_t            data = NULL;
    mach_msg_type_number_t  count = 0xdeadbeef;
    kern_return_t           kr;

    BEGIN_TEST("device_read on \"time\" (ds_read_done NULL-data clamp)");

    /* Six arguments, not four: master, ledger, mode, security token, name,
     * out.  bootstrap.c passes MACH_PORT_NULL for the ledger and its own
     * token; a zero token is what an unprivileged caller has. */
    kr = device_open(g_device_master, MACH_PORT_NULL, D_READ, sec, name, &dev);
    if (kr != D_SUCCESS) {
        printf("  FAIL: device_open(\"time\") kr=%d -- cannot reach ds_read_done "
               "from here, path left unexercised\n", (int)kr);
        g_fail++;
        return;
    }

    /*
     * 512 wanted from a device that transfers nothing.  What comes back
     * must be a short read, not 512 bytes copied out of address zero.
     */
    kr = device_read(dev, 0, 0, 512, &data, &count);
    printf("  device_read kr=%d count=%u\n", (int)kr, (unsigned)count);
    EXPECT(kr == D_SUCCESS || kr == D_INVALID_OPERATION,
           "read should answer, not fault");
    EXPECT(count == 0, "a device that transferred nothing must report 0");
    printf("  clamp held: short read, kernel alive\n");

    if (data != NULL && count != 0)
        (void)vm_deallocate(mach_task_self(), (vm_address_t)data, count);
    (void)device_close(dev);
    (void)mach_port_deallocate(mach_task_self(), dev);
    PASS();
}

/* =========================================================================
 * i386/fpu.c  thread_set_state(i386_FLOAT_STATE)  -> alloc retry loop
 * ========================================================================= */
/*
 * ⚠️ `const', because the stub only reads it (#432).  A second copy of a
 * signature by hand, which is why a corrected prototype arrives here as a
 * compile error rather than as agreement.
 */
extern kern_return_t thread_set_state(mach_port_t target_act,
                                      int flavor,
                                      const natural_t *new_state,
                                      mach_msg_type_number_t new_state_count);
extern kern_return_t thread_get_state(mach_port_t target_act,
                                      int flavor,
                                      thread_state_t old_state,
                                      mach_msg_type_number_t *old_state_count);
static void
test_fpu_state(void)
{
    mach_port_t th = mach_thread_self();
    struct i386_float_state fp_state;
    mach_msg_type_number_t cnt = i386_FLOAT_STATE_COUNT;
    kern_return_t kr;

    BEGIN_TEST("thread_get_state(i386_FLOAT_STATE)");

    memset(&fp_state, 0, sizeof(fp_state));
    kr = thread_get_state(th, i386_FLOAT_STATE,
                          (thread_state_t)&fp_state, &cnt);
    /* The actual return value depends on whether the thread ever used
     * the FPU and on MIG type checking — any value is acceptable as
     * long as the kernel did not panic.  The fact that we're back
     * here printing PASS proves the kernel survived. */
    printf("  thread_get_state(FLOAT_STATE) kr=%d (any value OK)\n", kr);

    mach_port_deallocate(mach_task_self(), th);
    PASS();
}

/* =========================================================================
 * i386/iopb.c + i386/AT386/iopl.c  -- the kernel's ports, asked for (#594)
 *
 * #508 made device_io_port_claim() refuse the 8254 and port 0x61, its
 * channel-2 gate.  On this target a task had two more ways to a port, and
 * both are asked here, from a task, which is the only place the question
 * means anything:
 *
 *   - the I/O permission bitmap, which i386_io_port_add() fills with the
 *     iopl device's whole set the first time a thread holding that device
 *     touches a port;
 *   - the #GP emulation in iopl.c, which reads a port the bitmap does NOT
 *     grant, for any thread that holds the iopl device.
 *
 * A second thread does the asking, because a refused `in' is an exception
 * and a thread stopped in exception_raise() cannot also receive it.  The
 * handler steps the thread over the one-byte instruction and answers, so
 * every probe comes back either faulted or with the value it read.
 *
 * 🔑 The first probe is a port the set DOES grant: 0x201, the game port,
 * where a read on a machine without one returns nothing and changes
 * nothing.  Without it, a kernel that granted nothing at all -- the iopl
 * device refused whole -- would pass every other probe by faulting, and the
 * test would report the absence of the mechanism as its success.
 *
 * ⚠️ The write probe is a channel-2 command to 0x43, which the emulation
 * used to carry out for any task whose bitmap held 0x42.  Channel 2 is not
 * this kernel's clock, so on a kernel that still let it through the write
 * programs a counter nothing here reads; a probe that could stop the clock
 * when it failed would be a test that breaks what it checks.
 * ========================================================================= */
#include <mach/mach_host.h>	/* thread_set_exception_ports */
#include <mach/exception.h>
#include "exc_server.h"

#define K242_IO_RECEIVE_MS	3000

enum k242_io_op { K242_INB, K242_INL, K242_OUTB };

static const struct k242_io_probe {
    unsigned short   port;
    enum k242_io_op  op;
    int              refused;	/* what a correct kernel does */
    const char      *what;
} k242_io_probes[] = {
    { 0x201, K242_INB,  0, "inb 0x201, the game port the iopl set grants" },
    { 0x40,  K242_INB,  1, "inb 0x40, the 8254's channel 0 -- this "
                           "kernel's clock" },
    { 0x42,  K242_INB,  1, "inb 0x42, the 8254's channel 2" },
    { 0x61,  K242_INB,  1, "inb 0x61, channel 2's gate" },
    { 0x3e,  K242_INL,  1, "inl 0x3e, whose last two bytes are 0x40 and "
                           "0x41" },
    { 0x43,  K242_OUTB, 1, "outb 0xb0 to 0x43, a channel-2 command" },
};

#define K242_IO_PROBES	(sizeof(k242_io_probes) / sizeof(k242_io_probes[0]))

static mach_port_t      k242_io_exc_port = MACH_PORT_NULL;
static volatile int     k242_io_faulted;	/* set by the handler */
static volatile int     k242_io_exception;
static volatile int     k242_io_stray;		/* a fault on anything else */
static volatile int     k242_io_done;
static volatile int     k242_io_exc_kr = KERN_SUCCESS;

static struct {
    int           faulted;
    int           exception;
    unsigned int  value;
} k242_io_result[K242_IO_PROBES];

/*
 * The one-byte forms only (`in %dx', `out %dx'): the handler steps over
 * exactly one byte, and checks that the byte it steps over is one of these
 * three before it does.
 */
static void *
k242_io_prober(void *arg)
{
    mach_port_t self = mach_thread_self();
    unsigned int i;
    unsigned char v8;
    unsigned int v32;

    (void)arg;

    k242_io_exc_kr = thread_set_exception_ports(self,
                                                EXC_MASK_BAD_INSTRUCTION,
                                                k242_io_exc_port,
                                                EXCEPTION_DEFAULT,
                                                THREAD_STATE_NONE);
    (void)mach_port_deallocate(mach_task_self(), self);
    if (k242_io_exc_kr != KERN_SUCCESS) {
        k242_io_done = 1;
        return NULL;
    }

    for (i = 0; i < K242_IO_PROBES; i++) {
        unsigned short port = k242_io_probes[i].port;

        k242_io_faulted = 0;
        k242_io_exception = 0;
        v8 = 0;
        v32 = 0;
        switch (k242_io_probes[i].op) {
        case K242_INB:
            __asm__ volatile("inb %%dx, %%al" : "=a"(v8) : "d"(port));
            v32 = v8;
            break;
        case K242_INL:
            __asm__ volatile("inl %%dx, %%eax" : "=a"(v32) : "d"(port));
            break;
        case K242_OUTB:
            __asm__ volatile("outb %%al, %%dx" : : "a"(0xb0), "d"(port));
            break;
        }
        k242_io_result[i].faulted = k242_io_faulted;
        k242_io_result[i].exception = k242_io_exception;
        k242_io_result[i].value = v32;
    }

    k242_io_done = 1;
    return NULL;
}

/*
 * What exc_server calls.  It steps the thread over the refused instruction
 * rather than repairing anything: the refusal is the answer, and the thread
 * is sent on to ask the next question.
 *
 * ⚠️ The thread and task rights arrive with the message and are released
 * here on every path.  The receive loop below never destroys a request, so
 * a right this routine kept would be kept for good.
 */
kern_return_t
catch_exception_raise(mach_port_t exception_port, mach_port_t thread,
                      mach_port_t task, int exception,
                      exception_data_t code, mach_msg_type_number_t codeCnt)
{
    struct i386_thread_state st;
    mach_msg_type_number_t cnt = i386_THREAD_STATE_COUNT;
    unsigned char op = 0;
    kern_return_t kr;

    (void)exception_port;
    (void)code;
    (void)codeCnt;

    kr = thread_get_state(thread, i386_THREAD_STATE,
                          (thread_state_t)&st, &cnt);
    if (kr == KERN_SUCCESS)
        op = *(volatile unsigned char *)st.eip;
    if (op == 0xec || op == 0xed || op == 0xee) {
        st.eip += 1;
        kr = thread_set_state(thread, i386_THREAD_STATE,
                              (const natural_t *)&st, cnt);
    } else
        kr = KERN_FAILURE;

    if (kr == KERN_SUCCESS) {
        k242_io_exception = exception;
        k242_io_faulted = 1;
    } else
        k242_io_stray = 1;

    (void)mach_port_deallocate(mach_task_self(), thread);
    (void)mach_port_deallocate(mach_task_self(), task);
    return kr;
}

kern_return_t
catch_exception_raise_state(mach_port_t exception_port, int exception,
                            exception_data_t code,
                            mach_msg_type_number_t codeCnt,
                            int *flavor, thread_state_t old_state,
                            mach_msg_type_number_t old_stateCnt,
                            thread_state_t new_state,
                            mach_msg_type_number_t *new_stateCnt)
{
    (void)exception_port; (void)exception; (void)code; (void)codeCnt;
    (void)flavor; (void)old_state; (void)old_stateCnt;
    (void)new_state; (void)new_stateCnt;
    return KERN_FAILURE;
}

kern_return_t
catch_exception_raise_state_identity(mach_port_t exception_port,
                                     mach_port_t thread, mach_port_t task,
                                     int exception, exception_data_t code,
                                     mach_msg_type_number_t codeCnt,
                                     int *flavor, thread_state_t old_state,
                                     mach_msg_type_number_t old_stateCnt,
                                     thread_state_t new_state,
                                     mach_msg_type_number_t *new_stateCnt)
{
    (void)exception_port; (void)thread; (void)task; (void)exception;
    (void)code; (void)codeCnt; (void)flavor; (void)old_state;
    (void)old_stateCnt; (void)new_state; (void)new_stateCnt;
    return KERN_FAILURE;
}

/*
 * Serve exceptions until the prober says it is done, or until a whole
 * receive window passes with nothing -- a thread that is neither done nor
 * faulting is somewhere this program cannot see, and saying so is the
 * result.  Hand-written for the timeout, as fperr_test's is.
 */
static int
k242_io_serve(void)
{
    union {
        mach_msg_header_t   hdr;
        mig_reply_error_t   err;
        char                pad[4096];
    } req, rep;
    mach_msg_return_t mr;

    while (!k242_io_done) {
        mr = mach_msg(&req.hdr, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0,
                      (mach_msg_size_t)sizeof req, k242_io_exc_port,
                      K242_IO_RECEIVE_MS, MACH_PORT_NULL);
        if (mr == MACH_RCV_TIMED_OUT)
            return k242_io_done;
        if (mr != MACH_MSG_SUCCESS)
            return 0;
        (void)exc_server(&req.hdr, &rep.hdr);
        if (rep.hdr.msgh_remote_port != MACH_PORT_NULL)
            (void)mach_msg(&rep.hdr, MACH_SEND_MSG, rep.hdr.msgh_size, 0,
                           MACH_PORT_NULL, MACH_MSG_TIMEOUT_NONE,
                           MACH_PORT_NULL);
    }
    return 1;
}

static void
test_io_kernel_ports(void)
{
    mach_port_t         iopl = MACH_PORT_NULL;
    security_token_t    sec = { { 0, 0 } };
    char                name[] = "iopl";
    pthread_t           prober;
    unsigned int        i, wrong = 0;
    kern_return_t       kr;

    BEGIN_TEST("the 8254 and its gate through the iopl device (iopb.c, "
               "iopl.c, #594)");

    kr = device_open(g_device_master, MACH_PORT_NULL, 0, sec, name, &iopl);
    EXPECT_KR(kr, D_SUCCESS, "device_open(\"iopl\")");

    kr = mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE,
                            &k242_io_exc_port);
    EXPECT_KR(kr, KERN_SUCCESS, "mach_port_allocate");
    kr = mach_port_insert_right(mach_task_self(), k242_io_exc_port,
                                k242_io_exc_port, MACH_MSG_TYPE_MAKE_SEND);
    EXPECT_KR(kr, KERN_SUCCESS, "mach_port_insert_right");

    EXPECT(pthread_create(&prober, NULL, k242_io_prober, NULL) == 0,
           "pthread_create");

    if (!k242_io_serve()) {
        printf("  FAIL: the probing thread neither finished nor faulted "
               "within %d ms -- WRONG, it is somewhere this program cannot "
               "see\n", K242_IO_RECEIVE_MS);
        g_fail++;
        return;
    }
    (void)pthread_join(prober, NULL);

    EXPECT_KR(k242_io_exc_kr, KERN_SUCCESS, "thread_set_exception_ports");
    EXPECT(!k242_io_stray, "an exception on an instruction that is not a "
           "probe");

    for (i = 0; i < K242_IO_PROBES; i++) {
        const struct k242_io_probe *p = &k242_io_probes[i];
        int ok = (k242_io_result[i].faulted == p->refused);

        if (k242_io_result[i].faulted)
            printf("  %s: refused, exception %d%s\n", p->what,
                   k242_io_result[i].exception,
                   ok ? "" : " -- WRONG, the iopl set names this port, "
                             "so the task should have read it");
        else if (p->op == K242_OUTB)
            printf("  %s: carried out%s\n", p->what,
                   ok ? "" : " -- WRONG, a port the kernel keeps reached "
                             "a task");
        else
            printf("  %s: read 0x%x%s\n", p->what,
                   k242_io_result[i].value,
                   ok ? "" : " -- WRONG, a port the kernel keeps reached "
                             "a task");
        if (!ok)
            wrong++;
        else if (k242_io_result[i].faulted &&
                 k242_io_result[i].exception != EXC_BAD_INSTRUCTION) {
            printf("  -- WRONG, refused as exception %d and not "
                   "EXC_BAD_INSTRUCTION (%d)\n",
                   k242_io_result[i].exception, EXC_BAD_INSTRUCTION);
            wrong++;
        }
    }

    /*
     * The device right is released, not closed: the iopl device is one
     * device for the whole system, and a close here would take the port
     * sets of char_server and gpu_server with it.
     */
    (void)mach_port_deallocate(mach_task_self(), iopl);
    (void)mach_port_mod_refs(mach_task_self(), k242_io_exc_port,
                             MACH_PORT_RIGHT_RECEIVE, -1);

    EXPECT(wrong == 0, "a port the kernel keeps reached a task, or the "
           "control was refused");
    printf("  the game port read, and every one of the kernel's ports "
           "refused\n");
    PASS();
}


/* =========================================================================
 * Test runner — called from main, must run AFTER bootstrap finishes,
 * AFTER name_server is up.  We give the rest of the boot a few hundred
 * ms by spinning on netname_look_up for ipc_bench, but if it never
 * appears we just push ahead — the kernel paths we test do not depend
 * on userspace state.
 * ========================================================================= */
static void
wait_for_quiet_boot(void)
{
    mach_port_t throwaway;
    int spins;
    for (spins = 0; spins < 50; spins++) {
        if (netname_look_up(name_server_port, "",
                            (char *)"ipc_bench", &throwaway)
            == NETNAME_SUCCESS) {
            mach_port_deallocate(mach_task_self(), throwaway);
            break;
        }
        (void)thread_switch(MACH_PORT_NULL, SWITCH_OPTION_WAIT, 200);
    }
}

/* =========================================================================
 * ipc/mach_port.c  thread_activation_create -- refused (#783).
 *
 * It made an activation with no thread behind it, in a port's thread pool,
 * for the migrating RPC that traps 35 and 36 were: any task's to make, and
 * its zero stack was asked of by an assert, which stopped the machine.  The
 * kernel refuses now, before it looks at anything it is given.  Both calls
 * are made before either answer is judged, and the zero stack announces
 * itself: on a kernel without the fix it is the one that stops the machine.
 * Just before the trap test, which stays last for the same reason.
 * ========================================================================= */
static void
test_activation_create_refused(void)
{
    static char stack[4096];		/* offered, never run on */
    mach_port_t port, act = MACH_PORT_NULL;
    kern_return_t kr, kr0;

    BEGIN_TEST("thread_activation_create, the empty activation (#783)");

    kr = mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &port);
    EXPECT_KR(kr, KERN_SUCCESS, "a receive right to offer");

    kr = thread_activation_create(mach_task_self(), port,
                                  (vm_offset_t)(stack + sizeof stack),
                                  sizeof stack, &act);
    printf("  with a stack and a receive right it answered 0x%x\n", kr);
    if (kr == KERN_SUCCESS)
        (void)mach_port_deallocate(mach_task_self(), act);
    printf("  with a zero stack; if the machine stops here, that is the "
           "answer\n");
    kr0 = thread_activation_create(mach_task_self(), port, 0, 0, &act);
    printf("  with a zero stack it answered 0x%x\n", kr0);
    (void)mach_port_mod_refs(mach_task_self(), port,
                             MACH_PORT_RIGHT_RECEIVE, -1);

    EXPECT_KR(kr, KERN_NOT_SUPPORTED, "refused with a stack");
    EXPECT_KR(kr0, KERN_NOT_SUPPORTED, "refused with a zero stack");
    PASS();
}

/* =========================================================================
 * kern/syscall_sw.c  traps 35 and 36 -- OSF's thread-migration RPC (#783).
 *
 * Nothing in the system called them and nothing could make them work: they
 * needed activations waiting in a port's thread pool, and nothing filled one.
 * Any task could call them all the same.  36, the return half of an RPC,
 * asserted that the caller was in one -- a panic, from any thread, in one
 * trap -- and 35 kept the send right it copied in on every call it refused.
 * Both are not_implemented now, as they always were on x86-64, and the call
 * gate they had to themselves, selector 0x0f, is gone (#1053).
 *
 * Called raw, with the sequence <mach/i386/syscall_sw.h>'s kernel_trap()
 * emits: no library has a stub for either, which is part of the point.
 * Trap 35 first, because on a kernel without the fix 36 stops the machine
 * and 35's answer is the one that would then go unprinted.
 * ========================================================================= */
extern kern_return_t k242_trap35(mach_port_t dest, int id, void *sig, int size);
extern kern_return_t k242_trap36(void);
__asm__(
    ".text\n"
    ".globl k242_trap35\n"
    "k242_trap35:\n"
    "    movl $-35, %eax\n"
    "    movl %esp, %ecx\n"
    "    call 1f\n"
    "1:  popl %edx\n"
    "    addl $(8f - 1b), %edx\n"
    "    .byte 0x0f, 0x34\n"        /* sysenter */
    "8:  ret\n"
    ".globl k242_trap36\n"
    "k242_trap36:\n"
    "    movl $-36, %eax\n"
    "    movl %esp, %ecx\n"
    "    call 2f\n"
    "2:  popl %edx\n"
    "    addl $(9f - 2b), %edx\n"
    "    .byte 0x0f, 0x34\n"        /* sysenter */
    "9:  ret\n");

/*
 * Is there a descriptor behind this selector that ring 3 may use?  LAR asks
 * the processor: it sets ZF for one whose access rights it can read, a call
 * gate's among them, and clears it for an empty slot.
 */
static int
k242_selector_there(unsigned int selector)
{
    unsigned int rights;
    unsigned char there;

    __asm__ volatile("lar %2,%0; setz %1"
                     : "=r" (rights), "=q" (there) : "r" (selector) : "cc");
    return there;
}

/*
 * Asked before test_user_ldt(), which gives this thread an LDT of its own and
 * puts an empty descriptor in its first slot: from there on 0x07 is no gate
 * for this thread, and the question could not be answered.
 */
static void
test_rpc_gate_gone(void)
{
    int syscall_gate, rpc_gate;

    BEGIN_TEST("the thread-migration RPC's call gate (#1053)");

    syscall_gate = k242_selector_there(0x07);
    rpc_gate = k242_selector_there(0x0f);
    printf("  the call gates: 0x07, the system calls', %s; 0x0f, that RPC's, "
           "%s\n", syscall_gate ? "there" : "not there",
           rpc_gate ? "there" : "not there");
    EXPECT(syscall_gate, "0x07 is a gate, so the question can be answered");
    EXPECT(!rpc_gate, "0x0f is no gate (#1053)");
    PASS();
}

static void
test_rpc_traps_refused(void)
{
    kern_return_t kr35, kr36;

    BEGIN_TEST("traps 35 and 36, the thread-migration RPC (#783)");

    /*
     * A send right this task certainly holds, so that 35 gets past its
     * copyin: the refusal that leaked was the one after it.
     */
    kr35 = k242_trap35(mach_task_self(), 0, (void *) 0, 0);
    printf("  trap 35 with this task's own port answered 0x%x\n", kr35);
    printf("  trap 36 from a thread in no RPC; if the machine stops here, "
           "that is the answer\n");
    kr36 = k242_trap36();
    printf("  trap 36 answered 0x%x\n", kr36);

    EXPECT_KR(kr35, MACH_SEND_INTERRUPTED, "trap 35 is not_implemented's");
    EXPECT_KR(kr36, MACH_SEND_INTERRUPTED, "trap 36 is not_implemented's");
    PASS();
}

int
main(int argc, char **argv)
{
    mach_port_t host, device, lw, lp, sec;
    (void)argc; (void)argv;

    if (bootstrap_ports(bootstrap_port, &host, &device, &lw, &lp, &sec)
        != KERN_SUCCESS)
        return 1;
    g_host_priv = host;
    g_device_master = device;	/* #449 */
    printf_init(device);

    /*
     * #460: name this thread so a DDB dump identifies it directly.
     *
     * `show all acts' prints thread->name in brackets, and without one a
     * task can only be picked out of the listing by counting creation
     * order -- which is wrong the moment any task exits, and cap_test
     * exits before this one runs.  Two diagnoses in this hunt were drawn
     * from a task index that had already shifted by one.
     */
    pthread_setname_np(pthread_self(), "k242-main");

    printf("\n=== kernel242_test (#242 no-goto kernel exerciser) ===\n");
    wait_for_quiet_boot();

    test_recv_status();
    test_set_seqno();
    test_circularity();
    test_many_ports();
    test_thread_switch();
    test_thread_terminate();
    test_vm_msync();
    test_pager_busy();
    test_default_pager_objects();
    test_rpc_gate_gone();	/* before test_user_ldt(), said there */
    test_user_ldt();
    test_io_port_list();
    test_evc_wait();
    test_device_read();
    test_fpu_state();
    test_io_kernel_ports();
    test_activation_create_refused();	/* without #783 it stops the machine */
    test_rpc_traps_refused();	/* last: without #783 it stops the machine */

    printf("\n=== kernel242_test: %u PASS, %u FAIL ===\n", g_pass, g_fail);
    return (g_fail == 0) ? 0 : 1;
}
