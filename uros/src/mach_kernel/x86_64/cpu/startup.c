/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 *
 * What kern/startup.c asks this machine to do, and the two odds and ends
 * that go with it (#453).
 *
 * These are the machine's half of the boot sequence: the machine-independent
 * side runs a fixed order and calls out at fixed points, and this is what
 * happens at those points.  Most of the work has already been done by the
 * time they are reached -- x86_64/boot/ brought the processor up long before
 * there was a kernel to have a startup path -- so several of them are the
 * honest answer "already done", written where somebody looking for the work
 * will find it.
 */

#include <stdint.h>

#include <kern/misc_protos.h>
#include <kern/processor.h>
#include <kern/sched_prim.h>	/* #428: -S parks the startup thread */	/* #461: real_ncpus */
#include <kern/startup.h>	/* #448: the interface, so it is checked */
#include <kern/clock.h>		/* #425: clock_config, the clock devices */
#include <mach/machine/vm_param.h>

#include <cpu/percpu.h>
#include <cpu/smp.h>
#include <cpu/spl.h>
#include <pmap/layout.h>
#include <pmap/pmap.h>
#include <thread/fpu.h>
#include <boot/bootarg.h>	/* #461: boot_flag */
#include <cpu/ioapic_race_test.h>	/* #599: -Y */
#include <cpu/msi_race_test.h>		/* #598: -m */
#include <cpu/halt_test.h>	/* #599: -Z */
#include <cpu/spl_test.h>	/* #526: -E */
#include <pmap/shootdown_test.h>	/* #638: -J */
#include <cpu/lapic.h>		/* #459: LAPIC_TIMER_VECTOR */
#include <cpu/regs.h>		/* #461: cpu_pause */
#include <time/clock_event.h>	/* #459: the scheduler clock */
#include <time/backstop.h>	/* #1061: a second interrupt */
#include <time/tsc.h>		/* #748: the hold's bound */
#include <cpu/ipi.h>		/* #748: the AST message, to this processor */
#include <time/preempt_test.h>	/* #461: -P on an application processor */
#include <time/rcu_tick_test.h>	/* #649: -U */
#include <cpu/sprintf_test.h>	/* #655: -K */
#include <cpu/console_marks_test.h>	/* #757: the marks, on the console */
#include <cpu/clear_wait_test.h>	/* #599: -V */
#include <cpu/wakee_test.h>	/* #777: -w */
#include <kern/callout.h>	/* #461: each processor's softclock */
#include <mach/machine.h>	/* #461: machine_slot[], who is up */
#include <ddb/ksym.h>		/* #461: what a busy processor runs */
#include <cpu/idle_wake_test.h>	/* #738: -s */
#include <cpu/idle_queue_test.h>	/* #1026: -s */
#include <time/timer_ref_test.h>	/* #787: -o */
#include <cpu/pset_test.h>	/* #787: -q */
#include <cpu/doassign_test.h>	/* #787: -z */
#include <cpu/assign_test.h>	/* #1073: -q */
#include <thread/kthread_test.h>	/* #1073: -q */
#include <time/rr_resume_test.h>	/* #787: -k */
#include <time/turn_test.h>		/* #1189: -k */
#include <time/slice_test.h>		/* #1027: -k */
#include <time/dispatch_test.h>	/* #787: -d */
#include <time/passover_test.h>	/* #787: -g */
#include <time/bound_ipi_test.h>	/* #787: -h */
#include <time/depress_ref_test.h>	/* #787: -y */
#include <time/clock_walk_test.h>	/* #318: the clocks from every processor */
#include <time/tick_hold_test.h>	/* #318, #717: the kept time through a hold */
#include <time/callout_test.h>		/* #1025: two of the callout queue's promises */
#include <time/idle_tick_test.h>	/* #1026: a processor with no tick */
#include <ddb/idle_print_test.h>	/* #849: an idle one that prints */
#include <time/tsc_agree.h>	/* #318: the counters against the master's */
#include <time/time_baseline.h>	/* #1024: the time before the change */
#include <time/timebase.h>	/* #1026: a 32-bit count's base */
#include <cpu/census_test.h>	/* #657: -c */
#include <cpu/quiet_census.h>	/* #805: this thread's running is work */
#include <uros_development.h>	/* #1067: -c is a development kernel's */
#include <cpu/clock_pins_test.h>	/* #600: the clock's pins are not a line's */
#include <trap/refused_fault_test.h>	/* #750: -j */
#include <sync/mutex_uaf_test.h>	/* #753: -u */
#include <cpu/hwp.h>		/* #736 */
#include <cpu/iommu.h>		/* #610: a device's reserved memory */
#include <cpu/iommu_group.h>	/* #1179: what is one device to an engine */
#include <vm/vm_kern.h>		/* #1179: two pages to ask it with */
#include <cpu/pmc.h>		/* #804 */
#include <thread/fpu_stress.h>	/* #408: -F, vector state across preemption */
#include <thread/state_test.h>	/* #408: the thread state flavour dispatch */
#include <ddb/thread_probe.h>	/* #428: -L, a thread asleep; #771: -l */
#include <ddb/cons_cost.h>	/* #551: what one line on the console costs */
#include <ddb/ddb.h>		/* #428: -B, Debugger() from ordinary context */
#include <trap/ast_test.h>	/* #463: -A, what a ring-0 return may take */
#include <trap/wait_preempt_test.h>	/* #490: -W, and what it may block */
#include <trap/handoff_test.h>	/* #607: -Q, the futex hand-off's wake */
#include <trap/swap_disable_test.h>	/* #642: -Q, thread_swap_disable() */
#include <syscall/profile_entry_test.h>	/* #622: -e */
#include <ipc/ipc_mqueue.h>	/* ipc_dts_smp, for -N */
#include <pmap/pmap.h>		/* #455: -C, the pmap under concurrency */
#include <trap/trap.h>		/* trap_set_handler */
#include <ddb/fbcons.h>	/* #568: the other output, mapped once the pmap is up */
#include <cpu/pci_screen.h>	/* #1109: and the functions it is behind */

/*
 * Machine initialisation, called once the machine-independent kernel is far
 * enough along to want a machine.
 *
 * Nothing, because everything it would do has happened: descriptor tables,
 * the interrupt controllers, the timers, the per-CPU blocks and the paging
 * structures were all built by x86_64/boot/ before C had a kernel around it.
 * The order is not ours to change -- a processor that reaches C without an
 * IDT triple-faults on its first mistake, so those cannot wait for a call
 * from the scheduler's startup.
 *
 * ⚠️ Empty, not absent, and not a panic: kern/startup.c calls it on the path
 * that must work.
 */
void
machine_init(void)
{
	/*
	 * Choose the clock backend and put its handler in the IDT (#459).
	 *
	 * Here because kern/startup.c calls this after timeout_init() and
	 * before any thread runs: the wheel the tick feeds exists, and
	 * nothing can tick yet.
	 *
	 * ⚠️ Chosen here, ARMED elsewhere.  No processor's timer is started
	 * by this call -- load_context() does that, for each processor, at the
	 * moment it acquires the first thread there is to charge time to.
	 */
	trap_set_handler(LAPIC_TIMER_VECTOR, clock_event_tick);
	clock_event_init(LAPIC_TIMER_VECTOR);
	timebase_keep_start();		/* #1026: a 32-bit count's base */

	/*
	 * #600: with the tick on the HPET's LegacyReplacement, no ISA line may
	 * take one of its pins.  Here, the first moment the clock's route is
	 * known, and before any task could ask for a line.
	 */
	clock_pins_test();

	/*
	 * The other output (#568).
	 *
	 * Here because this is the first machine-dependent call after
	 * vm_mem_bootstrap(), and mapping the framebuffer needs a pmap that
	 * can map device memory.  It is the same position i386 gives it --
	 * cninit(), after i386_init() -- and it has the same consequence,
	 * which is worth stating rather than discovering: everything printed
	 * BEFORE this line reached COM1 only when it was printed.  That is
	 * structural and not an oversight, because the framebuffer sits above
	 * the low identity map and there is no way to reach it earlier.  The
	 * console keeps those bytes, and with -f fbcons_init() draws them
	 * here, slowly enough for a camera (#666).
	 */
	pmap_enable_wc();
	fbcons_init();
	/* #1109: and what it is behind, which may stop it answering. */
	pci_screen_init();
#if	UROS_DEVELOPMENT
	fbcons_dark_selftest();
#endif	/* UROS_DEVELOPMENT */

	/*
	 * #356/#446/#777: the synchronous-RPC hand-off on block, and the ONE
	 * place this target sets it.  On, for a thread of any task.
	 *
	 * The machine-independent scheduler has read `sched_rpc_handoff' since
	 * #356 and nothing on x86-64 wrote it: the flag was set only in
	 * i386/AT386/model_dep.c, so the experiment was unreachable here --
	 * code consumed by two call sites and produced by none.  #559 found it
	 * while trying to make -smp 4 readable.
	 *
	 * 🔑 ON BY DEFAULT (#777).  It waited behind -X because the bet was a
	 * guess: every send assumed its sender blocked next, and a sender that
	 * did not kept the thread it woke queued behind it for a tick or a
	 * quantum.  Now a hint is set only where the kernel knows the sender
	 * blocks, ipc/mach_msg.c says how, and a bet lost is undone where it
	 * shows.  On omen's metal a producer's waits of a millisecond or more
	 * went from 92% to the few #849 explains, inter-task RPC cost 11-27%
	 * less, and under KVM file I/O through ext_server worsened nowhere.  -X
	 * is gone: ablations/777-hand-off-off.patch is the arm without it.
	 *
	 * 🔑 FOR A THREAD OF ANY TASK (#446).  #356 stopped it at the waker's
	 * task, a fence put up on i386, where a switch between tasks on one
	 * processor reloads cr3 and throws the whole TLB away, and the split was
	 * measured cheaper there.  Here it is not, with PCID or without.  On
	 * omen's metal (29/10, hwp_epp=0, six boots an arm, the arms one image a
	 * boot argument apart) an inter-task round trip handed off was 23-35%
	 * cheaper than split, and 19-31% with -n; on OMEGA under KVM, 43-51% and
	 * 37-45%.  The spread across draws went with it, the placement lottery
	 * #446 was filed for: every draw in one peak, below the fastest of the
	 * split's.  The fence stays on i386, where its measurement was taken;
	 * here ablations/446-fence-back.patch is how it comes back.
	 *
	 * ⚠️ An IBPB at every change of user space would undo this on a
	 * processor like omen's (#800, whose step 4 has the figures): two
	 * barriers a round trip, 2.55 us each there.  Nothing issues one today.
	 *
	 * ⚠️ Written once, here: machine_init() runs after the timers and before
	 * any thread does, so nothing has been placed yet.
	 */
	sched_rpc_handoff = SCHED_RPC_HANDOFF_ANY_TASK;

	/*
	 * Configure the clock devices (#425).
	 *
	 * ⚠️ Here because kern/startup.c calls machine_init() before
	 * clock_init(), and clock_config() has to run first: it is what asks
	 * each device whether it is there, and clock_init() calls c_init only
	 * on the ones that said yes.  Every other machine calls it from its
	 * model_dep.c for the same reason; this one had no call at all, which
	 * is the second half of why clock_list[] was empty and nobody noticed.
	 */
	clock_config();
}

/*
 * The kernel is up: run what had to wait for it.
 *
 * Of the two things i386 does here, this machine does one:
 *
 *   fpu_sanity_check()  NOT here.  It confirms CR4.OSFXSR survived bring-up,
 *                       because on i386 an AP once reached this point without
 *                       it.  This machine does not lazy-switch the FPU at all
 *                       -- state is saved eagerly with XSAVE and CR0.TS is
 *                       never armed (#408) -- so the bit it checks is
 *                       programmed on the one path that programs anything,
 *                       and there is no second path for it to disagree with.
 *
 *   hwp_init_cpu()      here (#736, #358 is i386's).  It was kept out as
 *                       something that "changes what the clock does under
 *                       measurement", and it does: the cores ran at whatever
 *                       clock the firmware left, and no number taken on metal
 *                       said which.  Now it hands the clock to the hardware
 *                       and measures it, and hwp=0 leaves it as it was.
 *
 * And a test, which is not bring-up: see below.
 */
void
machine_kernel_ready(void)
{
	/*
	 * #736: before the test below, so that the boot processor's clock is
	 * measured with nothing else running on it yet.
	 */
	hwp_init_cpu(1);
	pmc_init_cpu(1);		/* #804: no MSR touched without pmc= */

	/*
	 * The thread state flavour dispatch, checked here because this is the
	 * first point at which it can be (#408).
	 *
	 * It needs a task to hang a probe thread off and an allocator for
	 * a floating-point area, which is task_init() and vm_mem_init(), both
	 * of which kern/startup.c has run by now.  It needs nothing later — no
	 * scheduler, no second processor, no user space — so it runs on every
	 * boot rather than behind a flag.
	 *
	 * ⚠️ Before the first thread and before any port exists, which is the
	 * point: act_machine_get_state() and act_machine_set_state() are the
	 * only validation between a flavour number arriving from outside and a
	 * copy into a caller's buffer, and on this target neither had ever
	 * executed.
	 */
	thread_state_dispatch_test();

	/*
	 * -B: does the machine-independent kernel's way into the debugger
	 * actually work? (#428)
	 *
	 * Debugger() is the name every failed assert() and both panic() paths
	 * reach, and until this issue it answered with a panic saying there was
	 * no debugger.  Now it raises a breakpoint and the trap path opens the
	 * prompt -- and "DDB can be entered" is the one done-when of #428 that
	 * had never been demonstrated, on a target whose every boot log is a
	 * self-test run the debugger never opens.
	 *
	 * ⚠️ Called from ordinary kernel context on purpose, and not from a
	 * fault.  A fault already has a trap frame; this is the case that does
	 * NOT, and it is the case that decides whether the frame the debugger
	 * shows describes the caller or describes the debugger.
	 *
	 * ⚠️ And its return is part of the test.  Debugger() is a call, and
	 * kern/debug.c's panic() carries on after it on a double panic.  A
	 * debugger that could only be entered by never coming back would break
	 * the one caller that matters most.
	 */
	if (boot_flag('B')) {
		printf("ddb_test: calling Debugger() from ordinary kernel "
		       "context — the prompt should open (#428)\n");
		Debugger("boot flag -B");
		printf("ddb_test: Debugger() RETURNED — a call that comes back, "
		       "which is what panic() needs on a double panic (#428)\n");
	}
}

/*
 * This processor's software interrupt level.
 *
 * The machine-independent spelling of what <cpu/spl.h> calls splget().  Two
 * names for one thing is not worth an inline forwarder in a header the whole
 * tree includes, so it is a function here.
 */
spl_t
getspl(void)
{
	return splget();
}

/*
 * Set the clock back to its regular rate after the debugger or a
 * calibration has been using it.
 *
 * Nothing, because nothing on this machine changes the rate: the local APIC
 * timer is programmed once per processor at bring-up and the TSC is not
 * programmable at all.  i386 needs this because its 8254 is reprogrammed for
 * delay loops and calibration and has to be put back.
 */
void
rtclock_reset(void)
{
}

/*
 * Bring the other processors up.
 *
 * ⚠️ Already done, and unlike the version of this comment that stood here
 * until #461, that is now the whole truth.  x86_64/cpu/smp.c starts every
 * processor in one pipelined pass during boot, because the trampoline and the
 * funnel counter pacing it are shared: doing it one processor at a time would
 * mean building and tearing that machinery down repeatedly, and the
 * pipelining is what makes the bring-up fast.
 *
 * What the old comment left out was the other half — woken is not scheduling.
 * The processors reached long mode, took their tables and their controllers,
 * and then halted, because nothing called slave_main().  Four processors, and
 * a scheduler that owned one.  That half is machine_processors_ready() below,
 * and it cannot be done here: this call comes after bootstrap_create(), which
 * on this target does not return (#422).
 */
void
start_other_cpus(void)
{
}

/*
 * Let them into the scheduler (#461).
 *
 * Here, at the point where kern/startup.c guarantees every processor has an
 * idle thread, because the idle thread is exactly what an arriving processor
 * takes: slave_main() ends in cpu_launch_first_thread(THREAD_NULL), and the
 * THREAD_NULL means "use the one you were given".  Released one line earlier
 * and an AP finds THREAD_NULL where its first thread should be.
 */
/*
 * #606: does the pageout run on this target at all?
 *
 * The question #606 has to answer about itself: a page written only through
 * its mapping was freed as clean, but only if vm_pageout_scan() reaches the
 * page -- and that needs memory short enough to make it look.  Once a second
 * this prints the counters the scan keeps, when they move.  The first line is
 * printed at once, with the counters as they stand, so a run that shows only
 * that line is a run where the probe was there and the scan did nothing.
 *
 * A build option (UROS_PROBE_606_PAGEOUT), off by default: a question asked of
 * a few runs, not something every boot pays for.
 */
#ifndef	PROBE_606_PAGEOUT
#define	PROBE_606_PAGEOUT	0
#endif

#if	PROBE_606_PAGEOUT
#include <kern/thread.h>
#include <kern/time_out.h>
#include <vm/vm_page.h>

extern unsigned int vm_pageout_inactive;
extern unsigned int vm_pageout_inactive_clean;
extern unsigned int vm_pageout_inactive_dirty;
extern unsigned int vm_pageout_dirty_no_pager;

static int pageout_probe_event;

static void pageout_probe(void)
{
	unsigned int seen[4] = { ~0u, ~0u, ~0u, ~0u };

	for (;;) {
		unsigned int now[4];

		now[0] = vm_pageout_inactive;
		now[1] = vm_pageout_inactive_clean;
		now[2] = vm_pageout_inactive_dirty;
		now[3] = vm_pageout_dirty_no_pager;

		if (now[0] != seen[0] || now[1] != seen[1]
		    || now[2] != seen[2] || now[3] != seen[3]) {
			printf("pageout probe (#606): %u inactive pages "
			       "examined, %u freed as clean, %u sent to a "
			       "pager, %u kept for want of one; %d free, "
			       "target %d\n", now[0], now[1], now[2], now[3],
			       vm_page_free_count, vm_page_free_target);
			for (unsigned i = 0; i < 4; i++)
				seen[i] = now[i];
		}

		assert_wait((event_t) &pageout_probe_event, FALSE);
		thread_set_timeout(hz);
		thread_block();
		thread_timer_cancel(current_thread());
	}
}
#endif	/* PROBE_606_PAGEOUT */

/*
 * current_stack() names the stack this thread runs on (#648).
 *
 * It read a per-processor array that only i386's context switch writes, and
 * here it answered 0 -- which stack_privilege() then recorded for the alarm,
 * timeout, pageout and swapper threads.  Asked from a thread, which is what it
 * needs, and checked against something it does not compute: the address of a
 * local, which must lie in the KERNEL_STACK_SIZE bytes it names.  That is also
 * the property it now rests on, that a thread runs on its own kernel_stack.
 */
static void
current_stack_selftest(void)
{
	thread_t		self = current_thread();
	volatile char		here;
	vm_offset_t		stack = current_stack();
	vm_offset_t		at = (vm_offset_t) &here;

	stack_privilege(self);
	printf("startup: current_stack() answers %p and a local of the "
	       "asking function is at %p; stack_privilege() recorded %p "
	       "-- %s (#648)\n", (void *) stack, (void *) at,
	       (void *) self->stack_privilege,
	       stack == 0 ? "WRONG, no stack" :
	       (at < stack || at >= stack + KERNEL_STACK_SIZE)
	       ? "WRONG, the local is not on that stack" :
	       self->stack_privilege != stack
	       ? "WRONG, stack_privilege() recorded another" : "PASS");
}

#if	UROS_DEVELOPMENT
/*
 * #1179: the functions of this machine that are one device to an engine, asked
 * for what their claims and their drivers ask, a page of this check's granted to
 * two of each group.  They are left as drivers that have gone leave them.
 * Nothing is said where there are none, or where nothing is translated.
 */
static void
group_check(void)
{
	vm_offset_t	page = 0;
	uint64_t	pa[2];
	unsigned	tried = 0, functions = 0;
	uint16_t	first = 0;
	const char	*wrong;

	if (iommu_groups()->n == 0 || !iommu_can_isolate())
		return;
	if (kmem_alloc(kernel_map, &page, 2 * PAGE_SIZE) != KERN_SUCCESS) {
		printf("startup: iommu: no two pages to ask the groups with -- "
		       "WRONG (#1179)\n");
		return;
	}
	pa[0] = pmap_extract(pmap_kernel(), page);
	pa[1] = pmap_extract(pmap_kernel(), page + PAGE_SIZE);
	wrong = iommu_groups_tried(0, pa, &tried, &functions, &first);
	if (tried != 0)
		printf("startup: iommu: %u group(s) of %u functions in all, "
		       "%02x:%02x.%u%s: %s%s (#1179)\n", tried, functions,
		       (unsigned) (first >> 8), (unsigned) ((first >> 3) & 0x1f),
		       (unsigned) (first & 7),
		       wrong != 0 ? "'s" : "'s the first",
		       wrong != 0 ? "WRONG, " : "each group was closed as one, "
		       "given one domain, and let go of -- PASS",
		       wrong != 0 ? wrong : "");
	if (wrong == 0)			/* or an engine may reach it still */
		kmem_free(kernel_map, page, 2 * PAGE_SIZE);
}

/* A fifth of a second: some twelve frames of a screen, read out of memory. */
static void
region_wait(void)
{
	static int	event;

	assert_wait((event_t) &event, FALSE);
	thread_set_timeout(hz / 5);
	thread_block();
	thread_timer_cancel(current_thread());
}

/*
 * #610: each device of this machine that a reserved region names is closed as a
 * claim closes it, moved into a domain as its first grant moves it, and
 * released from it, and each time its region has to be in its reach whole, and
 * the engines to refuse the device nothing for a fifth of a second -- a
 * graphics controller reads the screen out of its region all the while.  It is
 * left as a driver that has gone leaves it, reaching its reserved memory and
 * nothing else.  One whose reserved memory no domain can hold has to be left as
 * it was by the claim and refused a domain.  Nothing is said where no device
 * has any, or nothing is translated.
 */
static void
reserved_region_check(void)
{
	struct iommu_fault_answer	f;
	enum iommu_region_device	its;
	unsigned			at = 0;
	uint16_t			bdf;

	while ((its = iommu_region_device(&at, &bdf)) != IOMMU_REGION_NO_MORE) {
		unsigned	pages, shut = 0, in = 0, out = 0;
		uint64_t	was, refused;
		int		closed, opened, released;

		if (its == IOMMU_REGION_REFUSED) {
			printf("startup: iommu: %02x:%02x.%u, which firmware "
			       "reserves memory for that no domain can hold, was "
			       "%s (#610)\n", (unsigned) (bdf >> 8),
			       (unsigned) ((bdf >> 3) & 0x1f),
			       (unsigned) (bdf & 7),
			       iommu_device_close(bdf) != IOMMU_LEFT_OPEN ?
			       "closed to it -- WRONG" :
			       iommu_domain_identity(bdf) ?
			       "given a domain without it -- WRONG" :
			       "refused a domain -- PASS");
			continue;
		}

		iommu_fault_ask(bdf, &f);
		was = f.recorded;
		closed = iommu_device_close(bdf) == IOMMU_CLOSED &&
			 iommu_device_reach(bdf) == IOMMU_REACHES_NOTHING;
		(void) iommu_region_pages(bdf, &shut);
		region_wait();
		opened = iommu_domain_identity(bdf);
		pages = iommu_region_pages(bdf, &in);
		region_wait();
		released = iommu_domain_release(bdf);
		(void) iommu_region_pages(bdf, &out);
		region_wait();
		iommu_fault_ask(bdf, &f);
		refused = f.recorded - was;

		printf("startup: iommu: %02x:%02x.%u was closed, given a domain, "
		       "and released from it: of the %u pages firmware reserves "
		       "for it %u, %u and then %u were in its reach, and %llu of "
		       "its requests refused -- %s (#610)\n",
		       (unsigned) (bdf >> 8), (unsigned) ((bdf >> 3) & 0x1f),
		       (unsigned) (bdf & 7), pages, shut, in, out,
		       (unsigned long long) refused,
		       !closed ? "WRONG, it was not closed" :
		       !opened ? "WRONG, it was not given one" :
		       shut != pages ? "WRONG, a claim takes them from it" :
		       !released ? "WRONG, it was not released" :
		       pages == 0 || in != pages ?
		       "WRONG, it lost them on the way in" :
		       out != pages ? "WRONG, it lost them with its driver" :
		       refused != 0 ? "WRONG, it reaches for more than its "
				      "tables say" : "PASS");
	}
}
#endif	/* UROS_DEVELOPMENT: a release kernel tests nothing */

/*
 * 🔴 THE AST MESSAGE IS HELD BY A RAISED LEVEL, AND ACKNOWLEDGED ONCE (#748).
 *
 * Its vector is class fourteen, beside the tick, so a raised level holds it:
 * in class fifteen it reached a processor RUNNING since cpu_up() and still
 * without a thread, and ast_check() stopped the machine.  Held, it is
 * acknowledged by the dispatch and run again when the level drops, so its
 * handler must not acknowledge it a second time.  Both asked of the real
 * handler, with two messages to this processor: one at level zero, which
 * must run at once, and one at SPLHI, which must not run while held and must
 * run once, as a replay, when the level drops.  Acknowledgements are counted
 * across the replay alone, with interrupts off, since the tick runs too: a
 * replay was acknowledged when it was held, and must add none.
 *
 * Here, with a thread and the scheduler running, because ast_check() is
 * scheduler code.  Asked before setup_main, it found the boot processor in
 * no state at all and panicked, once ast_check() lost its answer for a
 * processor with no thread.
 */
static void
ast_vector_check(void)
{
	unsigned	self;
	uint64_t	e0, r0, e, r, base, rbase, held, down, replays;
	uint64_t	at_zero, d, acks, spins;
	int		had = interrupts_enabled(), held_ok;
	spl_t		old;

	/*
	 * Held on this processor for the whole check: the messages go to it
	 * and the counts are its own, and a thread that moved in between would
	 * ask one processor and read another.  The kernel's check of
	 * cpu_number() said so, read here at level zero with preemption
	 * allowed: one WRONG in every boot.
	 */
	disable_preemption();
	self = (unsigned) cpu_number();

	/* One: at level zero, it runs at once.  Bounded. */
	ipi_ast_counts(self, &e0, &r0);
	ipi_ast_check(self);
	for (spins = 0; spins < 100000000ULL; spins++) {
		ipi_ast_counts(self, &e, &r);
		if (e != e0)
			break;
		cpu_pause();
	}
	ipi_ast_counts(self, &e, &r);
	at_zero = e - e0;

	/*
	 * Two: at SPLHI it arrives and is held, and runs only on the way
	 * down.  The wait ends when it has been held or when it has run,
	 * whichever it did.
	 */
	old = splhigh();
	ipi_ast_counts(self, &base, &rbase);
	d = spl_deferred_count();
	ipi_ast_check(self);
	for (spins = 0; spins < 100000000ULL; spins++) {
		ipi_ast_counts(self, &e, &r);
		if (spl_deferred_count() != d || e != base)
			break;
		cpu_pause();
	}
	interrupts_disable();
	ipi_ast_counts(self, &e, &r);
	held = e - base;
	acks = lapic_ack_count();
	splx(old);
	acks = lapic_ack_count() - acks;
	ipi_ast_counts(self, &e, &r);
	down = e - base - held;
	replays = r - rbase;
	if (had)
		interrupts_enable();
	enable_preemption();

	held_ok = at_zero == 1 && held == 0 && down == 1 && replays == 1;
	printf("startup: the AST message ran %u time at level zero, %u while "
	       "held at SPLHI and %u on the way down, as %u replay%s (#748)\n",
	       (unsigned) at_zero, (unsigned) held, (unsigned) down,
	       (unsigned) replays,
	       held_ok ? " -- a raised level holds it, as it holds the tick"
		       : " -- WRONG, a raised level does not hold the AST "
			 "message as it holds the tick");
	printf("startup: its replay added %u acknowledgements%s (#748)\n",
	       (unsigned) acks,
	       acks == 0 ? " -- one acknowledgement per message, given when "
			   "it was held"
			 : " -- WRONG, not one acknowledgement per message");
}

/*
 * 🔴 A REPLAY ADDS NO ACKNOWLEDGEMENT (#748).
 *
 * A vector a raised level holds back is acknowledged by trap_dispatch() when
 * it is held, and its handler runs again from spl_replay() when the level
 * drops.  A handler that acknowledged there as well dismissed whatever the
 * processor had in service by then -- the tick's did, until #748, and the
 * boot's own tests could not see it: the one that counts acknowledgements
 * runs before the clock does.  So, with the clock running and in thread
 * context, on every boot: hold the level until a tick has been held -- at a
 * hundred a second, within ten milliseconds -- then lower it with interrupts
 * off, so that the replay is all that runs, and see that the replay added no
 * acknowledgement.
 *
 * #1027: a tick, and not the first thing to come: another processor's message
 * can come before it, and a tick that acknowledged again was not asked about.
 * Nor the first interrupt of the timer's (#1122): it comes for a callout too,
 * and for the end of a slice, whose handler answers for itself, and under TCG
 * it was one of those in every boot.  Which of them it is the handler sees as
 * it runs, by the clock: so the level is held for a tick's length and more, and
 * the tick is due as it drops.
 * Where no tick comes to be held, whatever has been is looked at.
 */
static void
replay_ack_check(void)
{
	uint64_t	hz = tsc_hz(), t0, held0, acks, replays, spins, gone;
	unsigned long	ticks;
	int		had = interrupts_enabled(), held, me;
	spl_t		old;

	old = splhigh();
	me = cpu_number();
	held0 = spl_deferred_count();
	t0 = rdtsc_ordered();
	for (spins = 0;; spins++) {
		gone = rdtsc_ordered() - t0;
		if (hz != 0 ? gone > hz / 10 : spins > 400000000ULL)
			break;
		if (spl_pending_ticks() != 0 && gone > hz / 1000 * 11)
			break;
		cpu_pause();
	}
	interrupts_disable();
	ticks = clock_event_ticks(me);
	held = spl_deferred_count() != held0;
	acks = lapic_ack_count();
	replays = spl_replayed_count();
	splx(old);
	acks = lapic_ack_count() - acks;
	replays = spl_replayed_count() - replays;
	ticks = clock_event_ticks(me) - ticks;
	if (had)
		interrupts_enable();

	if (!held) {
		printf("startup: nothing arrived to be held in 100 ms at SPLHI, "
		       "so whether a replay adds an acknowledgement is NOT ASKED "
		       "(#748)\n");
		return;
	}
	printf("startup: %u replayed after a hold at SPLHI, %u of them the "
	       "tick, with %u acknowledgements added%s (#748)\n",
	       (unsigned) replays, (unsigned) ticks, (unsigned) acks,
	       acks != 0 || replays == 0
	       ? " -- WRONG, a replayed handler acknowledged again"
	       : ticks == 0
	       ? " -- NOT ASKED of a tick: none was due as the level dropped"
	       : " -- each was acknowledged once, when it was held");
}

void
machine_processors_ready(void)
{
	unsigned	want = (unsigned) real_ncpus;
	unsigned	got;

	/*
	 * #805: from here to the way out below the kernel's own checks run, on
	 * this thread, and they wait on purpose: its running is work to the
	 * quiet census, which nothing else is before there is a ring 3.
	 */
	quiet_census_startup(current_thread());

	current_stack_selftest();
	got = smp_ap_release_to_scheduler();

	if (got >= want) {
		unsigned	spins;
		int		idle;

		printf("startup: %u processors in the scheduler\n", got);

		/*
		 * And what the scheduler thinks it has (#461).
		 *
		 * cpu_up() is where a processor joins the processor set; going
		 * IDLE is a second thing that happens a little later, when its
		 * idle thread reaches the point of having nothing to run.  The
		 * two are worth separating: a processor that is in the set but
		 * never idle is one the scheduler will never dispatch to, and
		 * on the console that is indistinguishable from a processor
		 * that arrived.
		 *
		 * Every processor but this one, because this one is running the
		 * thread that is asking.  Bounded, and the count is printed
		 * whether or not it is reached -- the number is the answer, and
		 * a wait that gave up silently would turn a wrong number into
		 * no number.
		 */
		for (spins = 0; spins < CPU_SPIN_BUDGET; spins++) {
			idle = *(volatile int *) &default_pset.idle_count;
			if (idle >= (int) (got - 1))
				break;
			cpu_pause();
		}

		idle = *(volatile int *) &default_pset.idle_count;
		printf("startup: %d of %u processors idle in the scheduler%s\n",
		       idle, got,
		       idle >= (int) (got - 1) ? "" :
		       " — WRONG, one that never goes idle is one the "
		       "scheduler will never dispatch to (#461)");

		/*
		 * And which one, running what (#1025).  Twice on #1025's union
		 * under TCG at six processors, on GitHub's runners, one of them
		 * stayed out of the idle loop for the whole bound, where on
		 * OMEGA all five reach it in 5 ms; the line said only how many.
		 * Since #1025 each processor runs its own softclock thread
		 * before its first idle, so whether that one has reached its
		 * loop is said beside what the processor runs.
		 */
		if (idle < (int) (got - 1)) {
			unsigned	c;

			for (c = 0; c < NCPUS; c++) {
				processor_t	p = cpu_to_processor(c);
				thread_t	t;
				const char	*fn = 0;
				uint64_t	off = 0;

				if (!machine_slot[c].is_cpu ||
				    !machine_slot[c].running ||
				    c == (unsigned) cpu_number() ||
				    p->state == PROCESSOR_IDLE)
					continue;
				t = cpu_data[c].active_thread;
				if (t != THREAD_NULL && t->task == kernel_task &&
				    pmap_extract(pmap_kernel(), t->mact.pcb->
						 ctx.entry_stack - 8) != 0)
					fn = ksym_lookup(context_first_argument(
							 &t->mact.pcb->ctx),
							 &off);
				printf("startup: processor %u not idle: state %d, "
				       "next_thread %p, thread %p (idle thread %p, "
				       "softclock %p), state 0x%x, priority %d, "
				       "began in %s (#461)\n", c,
				       p->state, (void *) p->next_thread,
				       (void *) t, (void *) p->idle_thread,
				       (void *) callout_softclock_thread((int) c),
				       t != THREAD_NULL ? (unsigned) t->state : 0,
				       t != THREAD_NULL ? t->sched_pri : 0,
				       fn != 0 ? fn : "ring 3, or unknown");
			}
		}

		hwp_report();		/* #736: every processor is past it now */
		pmc_report();		/* #804: and past pmc_init_cpu() */

		/* With the clock running, in thread context (#748). */
		ast_vector_check();
		replay_ack_check();

		/*
		 * What one line on this console costs, once per boot (#551).
		 * Here because it is the first point with the scheduler up,
		 * the TSC calibrated and every other processor idle, so the
		 * number is the line's and not the boot's.
		 */
		cons_cost_report();

		/*
		 * The console's marks on the console itself (#757): two
		 * threads cut each other's lines through printf() and
		 * consolewrite(), and the ring says whether the marks came
		 * out.  Every boot, and here because a second thread can run
		 * and the other processors are idle.
		 */
		console_marks_test();

		/*
		 * #318: whether every processor's counter agrees with the
		 * master's, which the timebase reads the time from: where one
		 * does not, it leaves the TSC.  Every boot, release kernels too,
		 * since it decides what the time is read from; here for
		 * cons_cost_report()'s reason, every other processor idle in
		 * the scheduler, and before clock_walk, which then asks the
		 * clocks of the source it decided.
		 */
		tsc_agree_check();

#if	UROS_DEVELOPMENT
		/*
		 * #318: the clocks, read from every processor one reading at a
		 * time, never step back.  Here for cons_cost_report()'s reason:
		 * the other processors are in the scheduler and idle, so the
		 * readers bound to them run at once.
		 */
		clock_walk_test();

		/*
		 * #318, #717: the kept time holds through a tick held back on
		 * the master, at SPLHI and with interrupts off -- at one
		 * processor as at more, since it was the master's tick that
		 * kept the time (#1026).
		 */
		tick_hold_test();

		/*
		 * #1179: the functions whose requests carry an id in common are
		 * closed as one, given one domain and let go of, on a machine
		 * that translates and has some.  Here because a domain's lock is
		 * a mutex, and before bootstrap because no driver holds one of
		 * them, or a message's slot, yet.
		 */
		group_check();

		/*
		 * #610: and a device that firmware reserves memory for goes on
		 * reaching it in a domain of its own, and when it is released.
		 * Here for the same two reasons, no driver having claimed one.
		 */
		reserved_region_check();

		/*
		 * #456, #1122: and the space that was made before there was a
		 * zone and destroyed after it is back in the boot pool, now
		 * that a grace period can end.
		 */
		pmap_boundary_probe_report();
#endif	/* UROS_DEVELOPMENT */

		/*
		 * #1061: the backstop, a second interrupt that finds a timer
		 * interrupt lost (time/backstop.c).  Every boot, release kernels
		 * too, since a processor alone has nothing else to find one;
		 * after the self-tests above that count interrupts in short
		 * windows, and before callout_test, which asks it.
		 */
		backstop_start();
		clock_event_say_idle();		/* #1026 */

#if	UROS_DEVELOPMENT
		/*
		 * #1024: what wakes each processor while none has anything to
		 * run, over a second (time_idle=N for N), and what one arm of
		 * this processor's timer costs.  Every boot of a development
		 * kernel, here for cons_cost_report()'s reason, and once the
		 * backstop beats: it wakes this processor too (#1026).
		 */
		time_baseline_report();

		/*
		 * #1025: a callout put on another processor's queue runs there
		 * at its deadline, a wait timer's wakeup runs in the clock's
		 * interrupt, and where the queues run at the tick no timer is
		 * armed for them.
		 */
		callout_test();

		/*
		 * #1026: with their ticks stopped, a grace period still ends, a
		 * thread that runs is found by ticks again, and the timer is
		 * armed for the queue's own next deadline.
		 */
		idle_tick_test();

		/*
		 * #849: and a thread handed to a processor whose idle loop is
		 * printing, or painting, does not wait for it to end.
		 */
		idle_print_test();
#endif	/* UROS_DEVELOPMENT */

		/*
		 * -P: prove that a thread that never yields is taken off its
		 * processor (#459).  On a machine with more than one, off an
		 * APPLICATION processor, which is the claim #461 makes and the
		 * one the uniprocessor form cannot reach.
		 *
		 * Here because the three threads have to be bound to a processor
		 * that is already in the scheduler, and this is the first
		 * instant at which an application processor is; and because
		 * whoever makes them must be a thread (#1212).  Does not return.
		 */
		if (boot_flag('P') && want > 1)
			preempt_test_run_remote();
		else if (boot_flag('P'))
			preempt_test_run();

		/*
		 * -G: thread_get_state() and thread_set_state() themselves,
		 * against a thread that is genuinely stopped (#408).
		 *
		 * Here for the same reason as -P: the target has to be bound to
		 * a processor that is already in the scheduler, and this is the
		 * first instant at which one is.
		 *
		 * ⚠️ Returns, unlike the two around it, so the boot goes on to
		 * bootstrap_create() as usual and the ordinary end-of-run checks
		 * still apply.  What it leaves behind is one thread parked for
		 * ever in a wait nobody will signal -- which is the price of a
		 * target that thread_stop_wait() can actually stop, and why this
		 * is not on the ordinary boot.
		 *
		 * #779: not gated on `want > 1', and neither are the five
		 * below: on one processor each says why its question does not
		 * arise there, as -E does.  Gated, a one-processor boot of any
		 * of them said nothing and was passed.
		 */
		if (boot_flag('G'))
			thread_state_entry_test();

		/*
		 * -A: may a return to ring 0 run an AST_APC handler? (#463)
		 *
		 * Here for the same reason as the tests around it: the probe
		 * has to be bound to a processor already in the scheduler.
		 * Returns, so the boot goes on to bootstrap_create() as usual.
		 */
		if (boot_flag('A'))
			kernel_ast_test();

		/*
		 * -W: may a preemption AST sleep a thread that has declared a
		 * wait and still holds a lock? (#490)
		 *
		 * Next to -A because it is the same window seen from the other
		 * side: that one asks what a ring-0 return may RUN, this one
		 * what it may BLOCK.  Same requirement of a second processor,
		 * and it returns so the boot goes on.
		 */
		if (boot_flag('W'))
			kernel_wait_preempt_test();

		/*
		 * -Y: the I/O APIC's window raced from two processors (#599).
		 * Here for the reason of the tests above -- the second side is
		 * bound to a processor already in the scheduler.  The two pins
		 * it takes are ones nothing has routed, and nothing routes one
		 * while it runs: the drivers that claim lines come with
		 * bootstrap.  Returns, so the boot goes on.
		 */
		if (boot_flag('Y'))
			ioapic_window_race_test();

		/*
		 * -m: a function's MSI-X enable raced from two processors
		 * (#598's C10).  Here for the same reason, and before
		 * bootstrap for the same reason too: the device it takes is
		 * one no driver has claimed yet.  Returns.
		 */
		if (boot_flag('m'))
			msi_function_race_test();

		/*
		 * -Z: two processors panic at the same instant (#599).  The same
		 * requirement of a second processor; does not return when it
		 * runs, because the panic is the test (scripts/
		 * double-panic-check.sh reads the log).
		 */
		if (boot_flag('Z'))
			double_panic_test();

		/*
		 * -Q: the thread swapper's races.  The futex hand-off and the
		 * waiters it must not switch onto -- one the thread swapper has
		 * swapped out, one thread_stop() has stopped (#607); then
		 * thread_swap_disable() on a thread the swapper is moving
		 * (#642).
		 *
		 * NOT gated on `want > 1', unlike the two above: the waker and
		 * the waiter take turns on one processor as well as on two, and
		 * the uniprocessor is the configuration this project treats as
		 * first class.  Returns, so the boot goes on.
		 */
		if (boot_flag('Q')) {
			handoff_wake_test();
			swap_disable_test();
		}

		/*
		 * -N: the IPC Direct Thread Switch on (#329) -- x86-64's
		 * spelling of i386's -D, which this target already uses for
		 * something else.  Off by default on both, and on here for
		 * -O's sake: the switch is one of the wake paths that must
		 * decline a swapped-out receiver (#607).
		 *
		 * -O: the thread swapper made aggressive for the rest of the
		 * boot, so every wake path meets swapped-out threads (#607).
		 * Both before bootstrap_create(), so the whole userland runs
		 * under them.
		 */
		if (boot_flag('N')) {
			ipc_dts_smp = 1;
			printf("startup: the IPC direct thread switch is on (-N, "
			       "#329)\n");
		}
		if (boot_flag('O'))
			swapper_storm_start();

		/*
		 * -e: profiled traps taken off their processor between the
		 * entry and the dispatch (#622).  Before bootstrap_create() for
		 * -O's reason: the traps it asks about are the userland's, so
		 * the userland has to boot under its spinners.  Returns at once.
		 */
		if (boot_flag('e'))
			profile_entry_test_start();

		/*
		 * -M: what concurrency does to a pmap with no locking (#455).
		 *
		 * ⚠️ -M and not -C: C is the clock burn-in, and the flags are a
		 * single namespace across boot_c.c and this file.  Enumerated
		 * from the whole tree rather than from this file, which is how
		 * the collision was found.
		 *
		 * Here for the same reason as the tests around it -- the workers
		 * are bound to processors already in the scheduler.  Returns, so
		 * the boot goes on to bootstrap_create() as usual.
		 *
		 * ⚠️ Off the ordinary boot on purpose.  It provokes the race it
		 * measures, so a run that loses tables to it is the ANSWER and
		 * not a regression; putting that on every boot would make the
		 * end-of-run checks report a finding as a failure.
		 *
		 * ⚠️ It used to be gated on `want > 1' as well, from when the
		 * bench was only about concurrency.  It is not any more: it also
		 * measures what a collection gives back and what each arm of
		 * the exclusion costs, and the one-processor figure is the
		 * BASELINE of that curve -- the point where a lock is
		 * uncontended and free.  A bench that skips the uniprocessor is
		 * a bench that cannot say anything about the configuration this
		 * project treats as first class.
		 */
		if (boot_flag('M'))
			pmap_collect_bench();

		/*
		 * -R: the RCU queue with every processor kept busy (#608).
		 * Here for the same reason as -M: the spinners are bound to
		 * processors already in the scheduler.  Off the ordinary boot
		 * because it holds every processor for two seconds.
		 */
		if (boot_flag('R'))
			rcu_busy_bench();

		/*
		 * -E: a raise from level zero, preempted half-way (#526).  Not
		 * gated on `want > 1', like -R: on one processor it says why
		 * the question does not arise there.  Returns, so the boot goes
		 * on.
		 */
		if (boot_flag('E'))
			spl_raise_split_test();

		/*
		 * -J: a shootdown whose thread is moved half-way (#638).  -E's
		 * reasons; returns, so the boot goes on -- unless its second
		 * arm finds the defect, which ends the boot with the panic
		 * that names it.
		 */
		if (boot_flag('J'))
			shootdown_moved_test();

		/*
		 * -U: a read section held across clock ticks while a callback
		 * waits (#649).  -E's reasons, and the reader is bound to a
		 * processor already in the scheduler; returns, so the boot goes
		 * on.
		 */
		if (boot_flag('U'))
			rcu_tick_reader_test();

		/*
		 * -K: two processors call sprintf() at once (#655).  -E's
		 * reasons, and the second thread is bound to a processor already
		 * in the scheduler; returns, so the boot goes on.
		 */
		if (boot_flag('K'))
			sprintf_test();

		/*
		 * -V: a thread clears its own wait while another processor
		 * wakes it (#599).  -E's reasons, and the waker is bound to a
		 * processor already in the scheduler; returns, so the boot goes
		 * on.
		 */
		if (boot_flag('V'))
			clear_wait_test();

		/*
		 * -c: the quiet census walks the threads while other
		 * processors end them (#657), and what it takes for a stop
		 * (#805).  -E's reasons, and the victims run where the
		 * scheduler puts them; returns, so the boot goes on.
		 */
#if	UROS_DEVELOPMENT
		if (boot_flag('c')) {
			census_test();
			census_quiet_test();		/* #805 */
		}
#endif	/* UROS_DEVELOPMENT: a release kernel has no census_test (#1067) */

		/*
		 * -j: a fault from ring 0 on a task's present page that SMAP
		 * or SMEP refused is reported, not retried for ever (#750).
		 * Needs the scheduler up to bind the probe to each processor;
		 * returns, so the boot goes on.
		 */
		if (boot_flag('j'))
			refused_fault_test();

		/*
		 * -u: the x86-64 mutex's release is its last access to the
		 * mutex (#753).  Drives mutex_unlock() through the release
		 * window and checks nothing is written to the mutex after the
		 * swap -- NOT ASKED on a build without the widen's probe.
		 */
		if (boot_flag('u'))
			mutex_uaf_test();

		/*
		 * -o: a thread whose wakeup meets its timeout is destroyed
		 * (#787).  -E's reasons: the waker is this thread, bound where
		 * it is, and the sleepers run where the scheduler puts them;
		 * returns, so the boot goes on.
		 */
		if (boot_flag('o'))
			timer_ref_test();

		/*
		 * -q: a processor set's thread-changing calls come back (#787).
		 * -E's reasons: the driver and worker run where the scheduler
		 * puts them; returns, so the boot goes on.
		 */
		if (boot_flag('q')) {
			pset_test();
			kthread_test();
			assign_test();
		}

		/*
		 * -z: thread_doassign()'s retry does not lock the default set's
		 * mutex twice (#787).  NOT ASKED without the widen that adds the
		 * probe; returns, so the boot goes on.
		 */
		if (boot_flag('z'))
			doassign_test();

		/*
		 * -k: a round-robin thread preempted by a wakeup resumes before
		 * its peer (#787), one processor only, NOT ASKED on more; and
		 * a timesharing thread has its turn, and its priority brought
		 * up to date, whoever keeps the processor (#1189); and a turn
		 * ends at its deadline (#1027).  All return, so the boot goes
		 * on.
		 */
		if (boot_flag('k')) {
			rr_resume_test();
			turn_test();
			slice_test();
		}

		/*
		 * -d: a second wakeup on a dispatching processor does not take
		 * the place of a better thread (#787).  NOT ASKED on a build
		 * without the widen whose call site reaches its tick probe;
		 * returns, so the boot goes on.
		 */
		if (boot_flag('d'))
			dispatch_test();

		/*
		 * -g: a thread woken before it blocks is not passed over for a
		 * lower priority (#787).  Its threads are bound to one
		 * processor; returns, so the boot goes on.
		 */
		if (boot_flag('g'))
			passover_test();

		/*
		 * -h: a thread woken onto another processor's queue, better
		 * than what runs there, does not wait for its tick (#787).
		 * NOT ASKED on one processor; returns, so the boot goes on.
		 */
		if (boot_flag('h'))
			bound_ipi_test();

		/*
		 * -y: the priority-depression timer holds a reference on its
		 * thread (#787).  One processor is enough; returns, so the
		 * boot goes on.
		 */
		if (boot_flag('y'))
			depress_ref_test();

		/*
		 * -w: the hand-off on block reaches the thread it names, and
		 * that thread does not wait behind another one when its waker
		 * leaves (#777).  It binds a thread here, which a task cannot;
		 * returns, so the boot goes on.
		 */
		if (boot_flag('w'))
			wakee_test();

		/*
		 * -s: a wake of a waiting processor reaches it before its next
		 * tick, in MWAIT or in HLT, and in the window between its last
		 * read and its wait when the widen holds it there (#738).  It
		 * binds a thread to another processor; returns, so the boot goes
		 * on.  And a thread that goes on the set's run queue as a
		 * processor goes idle is not left there (#1026).
		 */
		if (boot_flag('s')) {
			idle_wake_test();
			idle_queue_test();
		}

#if	PROBE_606_PAGEOUT
		(void) kernel_thread(kernel_task, pageout_probe, (char *) 0);
#endif

		/*
		 * -L: a thread asleep, and the prompt opened on it (#428).
		 *
		 * Here because it needs the scheduler to actually take the
		 * thread off its processor, which is what saves the frames that
		 * the debugger has to walk.
		 */
		if (boot_flag('L'))
			sleeper_start();

		/*
		 * -l: a thread whose first function returns, and the machine
		 * stopped naming it (#771).  Does not return when it works --
		 * the panic is the test, and the merge test reads it (kind
		 * startret).
		 */
		if (boot_flag('l'))
			start_return_start();

		/*
		 * -S: stay up (#428).
		 *
		 * This kernel reaches bootstrap_create() and panics there
		 * within milliseconds of its first tick, because no userland
		 * bundle is loaded for this target yet (#422).  That is fine
		 * for a self-test run and leaves nothing to walk up to and
		 * examine: there is no RUNNING machine on x86-64, only a
		 * machine that has already stopped.
		 *
		 * So this parks the thread that would go on to
		 * bootstrap_create, and the machine simply idles -- four
		 * processors in machine_idle, the clock ticking, and the
		 * debugger's console door polled from that tick.  It is what
		 * the serial door needs to be DEMONSTRATED against rather than
		 * asserted, and it is worth having on its own: an operator who
		 * wants to look at a live kernel has had no way to keep one.
		 *
		 * Its stack stays as it is, for whoever breaks in to walk.
		 */
		if (boot_flag('S')) {
			static int stay_up_event;

#if	UROS_DEVELOPMENT
			if (boot_flag('b'))	/* #805: this is a stop */
				census_stop_test();
#endif	/* UROS_DEVELOPMENT */
			printf("startup: staying up on request (-S) — the "
			       "machine idles here; press Ctrl-\\ on the "
			       "console for the debugger (#428)\n");

			for (;;) {
				spl_t s = splsched();

				assert_wait((event_t) &stay_up_event, TRUE);
				splx(s);
				thread_block();
			}
		}

		/*
		 * -F: does vector state survive an involuntary switch? (#408)
		 *
		 * Here for the same reason as -P: the threads have to be bound
		 * to a processor that is already in the scheduler, and this is
		 * the first instant at which one is.  Not gated on `want > 1'
		 * (#779): on one processor fpu_stress_run() says why, and the
		 * boot ends here as it does on more.
		 */
		if (boot_flag('F')) {
			fpu_stress_run();
			printf("fpu_stress: halting the machine — this boot "
			       "was the test (#408)\n");
			halt_all_cpus(FALSE);
		}
		quiet_census_startup(THREAD_NULL);	/* #805 */
		return;
	}

	/*
	 * Reported and survived, not panicked on.  A processor that was woken
	 * and did not arrive is a fact about this boot, and the machine can run
	 * on the ones that did — real_ncpus is what was found, and the
	 * scheduler's own "is the machine up" test reads avail_cpus, so a
	 * machine short of a processor stays honestly short rather than
	 * pretending.
	 *
	 * ⚠️ It is said loudly, in the word the harness greps for, because the
	 * failure is otherwise invisible: a processor stuck before cpu_up() is a
	 * processor nothing ever dispatches to, which on the console looks
	 * exactly like a machine that has fewer processors.
	 *
	 * Of those that reported in: `want' is their count.  One that was woken
	 * and never did is said where they are woken (boot_c.c, #1122).
	 */
	printf("startup: WRONG — %u of %u processors reached the scheduler; "
	       "the rest were woken and never arrived (#461)\n", got, want);

	/* #1061: the backstop, on the processors that did. */
	backstop_start();
	quiet_census_startup(THREAD_NULL);		/* #805 */
}

/*
 * What a processor runs on its way into the scheduler, before it has a thread.
 *
 * fpu_init() again, and it is not redundant: ap_start_c() does it during
 * bring-up so that the processor can execute a vector instruction at all, and
 * this is the machine-independent kernel's own call site for the same
 * question.  The boot processor reaches here by neither path — setup_main()
 * does not call this — so the two are the AP's only coverage of it.
 *
 * ⚠️ i386 does two more things here, and this machine one of them.
 * fpu_sanity_check() is its answer to a bring-up path that once left
 * CR4.OSFXSR clear on an AP; here the bit is programmed on the one path that
 * programs anything.  hwp_init_cpu() runs on every processor because
 * IA32_HWP_REQUEST is one per thread, even where IA32_PM_ENABLE is one per
 * package, as on omen; and each one measures its own clock (#736).
 */
void
slave_machine_init(void)
{
	fpu_init();
	hwp_init_cpu(0);
	pmc_init_cpu(0);		/* #804: each processor has its own counters */

	/*
	 * And this processor's own memory-attribute table (#568).
	 *
	 * 🔴 PER-PROCESSOR, WHICH IS WHY IT IS HERE AND NOT ONLY ON THE BOOT
	 * ONE.  IA32_PAT is not shared: an application processor that had not
	 * been told would resolve the framebuffer's mapping through the
	 * architectural default for that entry -- write-through, which over an
	 * uncacheable aperture is uncacheable -- so anything it printed would
	 * be drawn at the old cost, on a screen the boot processor was drawing
	 * cheaply.  A difference of twenty times between two processors doing
	 * the same thing, and nothing anywhere would have said so.
	 *
	 * i386 left exactly this gap open in #372 and wrote it down; this
	 * target has a place to close it, so it is closed.
	 */
	pmap_enable_wc();
}

/*
 * A window onto a physical page, for the machine-independent code that wants
 * to read or write one without a mapping of its own.
 *
 * The direct map IS the window -- every physical page is already addressable
 * through it -- so this is an addition and its counterpart is nothing.  i386
 * cannot do this: it borrows a page-table entry, programs it, and has to
 * give it back, which is why kunmap() exists there and why kmap() takes a
 * lock.
 *
 * One of the things #407 predicted the direct map would delete, deleted.
 */
vm_offset_t
kmap(vm_offset_t phys_addr)
{
	return (vm_offset_t) phys_to_direct((uint64_t) phys_addr);
}

void
kunmap(vm_offset_t va)
{
	(void) va;
}

/*
 * The current call stack, as a list of return addresses, for whoever is
 * recording where something happened.
 *
 * Walks the frame pointer chain, which this kernel keeps precisely so that
 * this is possible: -fno-omit-frame-pointer is not an accident of the build
 * flags, it is the price paid for being able to say where the machine was.
 *
 * ⚠️ Stops at the first frame pointer that is not a kernel address rather
 * than trusting the chain.  A corrupted stack is exactly when somebody wants
 * a call stack, and a walker that followed a wild pointer would fault inside
 * the code recording the fault.
 */
void
machine_callstack(natural_t *buf, vm_size_t callstack_max)
{
	uint64_t	*frame = (uint64_t *) __builtin_frame_address(0);
	vm_size_t	i;

	for (i = 0; i < callstack_max; i++) {
		uint64_t	next;

		if (!va_is_kernel((uint64_t) frame))
			break;

		buf[i] = (natural_t) frame[1];	/* the return address */

		next = frame[0];		/* the caller's frame */
		if (next <= (uint64_t) frame)	/* stacks grow down */
			break;

		frame = (uint64_t *) next;
	}

	for (; i < callstack_max; i++)
		buf[i] = 0;
}
