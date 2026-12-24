/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 *
 * The thread and activation surface the machine-independent kernel calls
 * (#453, on #408's ground).
 *
 * None of the mechanism is here.  x86_64/thread/ already has the switch
 * (context.c), the floating-point state (fpu.c) and the conversions between
 * a trap frame and the exported flavors (state.c).  This file is the layer
 * between those and the names kern/thread.c, kern/thread_act.c and
 * kern/machine.c reach for -- seventeen of them, which the link wanted all
 * at once.
 *
 * switch_context() is here now, and the convention that kept it out is
 * answered by a slot in the per-CPU block -- see <cpu/percpu.h> and the
 * routine itself below.
 *
 * ── Where the pcb lives ───────────────────────────────────────────────
 *
 * In the activation, with a pointer beside it, as on i386: `mact.xxx_pcb'
 * is the storage and `mact.pcb' points at it.  The indirection buys nothing
 * on either machine and is kept because the machine-independent tree writes
 * thr_act->mact.pcb and would otherwise need a per-machine spelling.
 */

#include <string.h>

#include <kern/kalloc.h>

#include <kern/thread.h>
#include <kern/syscall_profile.h>	/* #411 */
#include <time/clock_event.h>	/* #459: start this processor's clock */
#include <boot/bootarg.h>		/* #459: boot_flag */
#include <cpu/smp.h>			/* #461: real_ncpus */
#include <time/preempt_test.h>		/* #459/#461: the -P boot */
#include <kern/thread_act.h>
#include <kern/task.h>
#include <kern/sched_prim.h>
#include <kern/misc_protos.h>
#include <mach/thread_status.h>

#include <thread/context.h>
#include <thread/fpu.h>
#include <thread/state.h>
#include <trap/trap.h>
#include <cpu/desc.h>		/* #422: rsp0 follows the thread */
#include <cpu/percpu.h>
#include <kern/cpu_number.h>	/* #663: tss[] by processor number */
#include <kern/cpu_time.h>		/* #788: cpu_time_switch */
#include <cpu/regs.h>		/* #422: cpu_apic_id */
#include <sync/atomic.h>		/* #749: the stacks taken and given back */
#include <ddb/ksym.h>			/* #771: a continuation that returns, named */

/*
 * Module init.  Both halves exist because the machine-independent tree calls
 * them at different moments -- act_machine_init() before any activation and
 * thread_machine_init() before any thread -- and on this machine there is
 * one thing to do, which is to let the floating-point code work out what the
 * processor supports before anything asks it to save state.
 */
void
act_machine_init(void)
{
}

void
thread_machine_init(void)
{
	fpu_init();
}

kern_return_t
act_machine_create(struct task *task, thread_act_t thr_act)
{
	pcb_t	pcb = &thr_act->mact.xxx_pcb;

	(void) task;

	memset(pcb, 0, sizeof *pcb);
	simple_lock_init(&pcb->lock, ETAP_MISC_PCB);
	thr_act->mact.pcb = pcb;

	/*
	 * No user frame yet, and that is the honest state: `user' is the
	 * frame trap entry leaves behind, so a thread that has never been to
	 * ring 3 has none.  USER_REGS() asserts on it rather than handing
	 * back a zeroed one, because a zeroed frame reads as a thread stopped
	 * at address zero, which is a lie a debugger would repeat.
	 */
	return KERN_SUCCESS;
}

/*
 * The floating-point areas thread_machine_create() has given activations and
 * act_machine_destroy() has freed with them, for the census (#749), as the
 * kernel stacks are counted below.
 */
static volatile uint64_t	machine_fpu_areas_taken;
static volatile uint64_t	machine_fpu_areas_given_back;

void
act_machine_destroy(thread_act_t thr_act)
{
	pcb_t	pcb = thr_act->mact.pcb;

	/*
	 * 🔴 THE FLOATING-POINT AREA GOES WITH ITS ACTIVATION (#749).
	 *
	 * The area lives in the pcb, and the pcb is the activation's.  It was
	 * freed by thread_machine_destroy(), the shuttle's teardown, through
	 * the shuttle's top_act -- which names the activation only until the
	 * reaper drops it.  When the shuttle's last reference came after
	 * that, top_act named whatever the activation zone had made of the
	 * memory, and a live thread lost its area: #749's panic, at that
	 * thread's next switch.  Freed here, by the teardown of what holds
	 * it, the area cannot be reached through anything that does not.
	 */
	if (pcb != PCB_NULL && pcb->ctx.fpu_area != (void *) 0) {
		fpu_area_free(pcb->ctx.fpu_area);
		pcb->ctx.fpu_area = (void *) 0;
		atomic_inc64(&machine_fpu_areas_given_back);
	}
	thr_act->mact.pcb = PCB_NULL;
}

/*
 * Put this thread's FS base in the register, if it is not there.  On a
 * processor that cannot be left: the caller is switching, or holds splsched.
 */
static inline void
fs_base_load(pcb_t pcb)
{
	struct percpu	*p = percpu();

	if (p->fs_base != pcb->fs_base) {
		wrmsr(MSR_FS_BASE, pcb->fs_base);
		p->fs_base = pcb->fs_base;
	}
}

/*
 * Make this activation's state the one the processor will use.
 *
 * Two things, and neither is the register file: the registers are switched
 * by context_switch() on the way through.  What is left is where an entry
 * from ring 3 should land, and whose floating-point area the next lazy
 * restore should read.
 */
void
act_machine_switch_pcb(thread_act_t thr_act)
{
	pcb_t	pcb = thr_act->mact.pcb;

	if (pcb == PCB_NULL)
		return;

	/*
	 * Only the stack.  The floating-point state is switched eagerly by
	 * context_switch(), which saves the outgoing area and restores the
	 * incoming one -- there is no lazy model here to point at an area for
	 * later (#408 chose eager XSAVE over CR0.TS deliberately), so there
	 * is nothing for this to do about it.
	 */
	/*
	 * 🔥 Three values, and they must not be confused (#474, #770).
	 *
	 * The processor takes the TSS one and pushes DOWNWARD from it, so it is
	 * the END of the frame pcb->user names.  The syscall entry writes the
	 * frame at kernel_rsp, its BASE.  And both entries run C on
	 * kernel_stack, which must not be the frame: when the frame sat at the
	 * top of the stack and C ran from the top too, every C frame of every
	 * system call ran down through it, and thread_get_state() on a thread
	 * inside mach_msg answered out of the kernel's own stack with
	 * KERN_SUCCESS -- including a kernel text address where ring 3 expected
	 * its rip.
	 *
	 * context_init() decided all three, and context_switch() hands the
	 * processor the same two from the same fields: one decision, read in
	 * two places, rather than an address derived twice.
	 */
	percpu()->kernel_rsp = pcb->ctx.user_frame;
	percpu()->kernel_stack = pcb->ctx.entry_stack;
	/*
	 * ⚠️ TWO places, and only one of them was here (#422).
	 *
	 * A syscall reads its stack out of the per-CPU block, which is the line
	 * above.  A TRAP does not: the processor takes it from the task-state
	 * segment, in hardware, before a single kernel instruction runs -- so a
	 * fault or an interrupt arriving from ring 3 landed on whatever stack the
	 * TSS was built with, which is one four-kilobyte stack per PROCESSOR,
	 * shared by every thread that ever enters on it.
	 *
	 * Correct exactly while nothing ever comes from ring 3, and it was, until
	 * there was a user task.  Now it is two failures waiting: a thread that
	 * faults and then blocks leaves its kernel state where the next entry
	 * pushes over it, and the frame thread_set_state() wrote into a thread's
	 * own stack is not where the processor would build the next one.
	 */
	/*
	 * ⚠️ The processor's number from its own block, and not cpu_apic_id(),
	 * which is a CPUID (#439) -- and an APIC id besides, where tss[] is
	 * indexed by number (#663).
	 *
	 * This runs on every context switch -- switch_context() and
	 * machine_switch_act() are its only callers here -- and CPUID is
	 * unconditionally serialising, and under KVM an exit to the hypervisor.
	 * The processor's own block has held the number since percpu_activate()
	 * was handed it.  Both callers are scheduler paths, so that block exists.
	 *
	 * 🔑 Found by enumerating the class after taking two of these off the
	 * shootdown path, rather than by noticing this one: an instruction that
	 * costs a hypervisor exit reads in C exactly like a field access, and no
	 * warning distinguishes them.
	 */
	desc_set_rsp0(cpu_number(),
		      pcb->ctx.user_frame + sizeof(struct trap_frame));

	/*
	 * #414: the thread pointer.  Here, with the stack, because every way
	 * onto a processor passes through this routine, a new thread's first
	 * return to user space included.
	 *
	 * Not for a thread of the kernel, which never reads %fs: the idle
	 * thread between two turns of the same user thread would otherwise
	 * cost two writes for nothing.  And not when the base is already there:
	 * `wrmsr' is serialising.
	 *
	 * ⚠️ `wrmsr' and not WRFSBASE.  The instruction needs CR4.FSGSBASE, and
	 * that lets ring 3 write its own GS base, which the entry's test of
	 * who owns GS cannot stand: deny_user_segment_bases() in cpu/percpu.c.
	 */
	if (thr_act->task != kernel_task)
		fs_base_load(pcb);
}

/*
 *	Routine:	urmach_thread_set_fs_base [mach trap]
 *	Purpose:
 *		#414: this thread's FS base.  thread_set_state() does it for a
 *		thread that is stopped and refuses the caller, and musl's main
 *		thread has nobody else to set it: __init_tp() calls for it from
 *		the thread itself, as i386 installs its LDT entry.
 *	Conditions:
 *		Nothing locked.  At splsched, so that a switch between the two
 *		writes cannot leave the pcb and the processor disagreeing.
 *	Returns:
 *		KERN_SUCCESS
 *		KERN_INVALID_ARGUMENT	The base is not an address a thread may
 *					have, which `wrmsr' would fault on or
 *					hand ring 3 the kernel's half (#440).
 */
kern_return_t
urmach_thread_set_fs_base(
	vm_offset_t	base)
{
	pcb_t		pcb = current_act()->mact.pcb;
	spl_t		s;

	if (!va_is_canonical(base) || !va_is_user(base))
		return KERN_INVALID_ARGUMENT;

	s = splsched();
	pcb->fs_base = base;
	fs_base_load(pcb);
	splx(s);
	return KERN_SUCCESS;
}

/*
 * Prepare a thread that has never run so that switching to it arrives at
 * `start_pos'.
 *
 * The kernel stack is already attached by the machine-independent side; all
 * that is left is to write it to look exactly like a thread that was
 * switched out, which is what context_init() does and why a never-run thread
 * and an interrupted one are indistinguishable to the switch.
 */
/*
 * Where a thread that has never run begins -- and, since #771, where a thread
 * switched to with a continuation begins again, at the top of its stack: since
 * #777 by context_switch_to()'s jump, with no frame built for it (context.S).
 *
 * context_init() can only place a function and one argument, and the argument
 * a new thread needs -- which thread it took the processor from -- is not
 * known when its context is built.  It is known at the switch, and
 * switch_context() leaves it in this processor's prev_thread, so it is read
 * here rather than carried.
 */
static void
thread_begin_trampoline(void *unused)
{
	thread_t	prev = (thread_t) percpu()->prev_thread;
	void		(*continuation)(void);
	const char	*name;
	uint64_t	offset = 0;

	(void) unused;

	/*
	 * ⚠️ INTERRUPTS ARE ALREADY ON HERE: asserted, no longer turned on (#771).
	 *
	 * This used to execute an sti, saying that a thread that has never run
	 * inherits IF clear from the interrupt that preempted its predecessor,
	 * and that enabling it before the dispatch below stopped the machine on
	 * the first tick (#459, 6 August).  On 18 August #455 made the flag part
	 * of the thread: the switch pops RFLAGS with the rest, and the frame a
	 * new thread starts from carries CTX_RFLAGS_INITIAL, IF set.  From then
	 * on every thread arrived here with interrupts on, before the dispatch,
	 * and the sti had nothing left to do; since #771 so does every thread
	 * resumed in its continuation, once per receive that slept -- since
	 * #777 with no frame, the start loading the same constant (context.S's
	 * context_switch_to()).  The dispatch runs with interrupts on, as it
	 * does after every other switch: a thread resumed in place returns into
	 * thread_invoke() with the flag it blocked with and dispatches there.
	 *
	 * What IF clear here would mean now is a frame built without it, and
	 * that is said where it shows -- first, on arrival, before the dispatch
	 * below, which with interrupts off could wait for ever on a processor
	 * that needs this one to answer -- rather than repaired a line later,
	 * where an sti would hide the frame that lost it.
	 */
#if	MACH_ASSERT
	if (!interrupts_enabled())
		panic("thread %p arrived in the trampoline with interrupts off: the "
		      "switch did not set IF, which CTX_RFLAGS_INITIAL carries for "
		      "a thread that has never run and for one resumed in its "
		      "continuation (#455, #771, #777)",
		      current_thread());
#endif	/* MACH_ASSERT */

	/*
	 * The thread we took the processor from, first: it is still accounted
	 * as running until somebody says otherwise, and nothing else may
	 * happen on this processor until it has been said.
	 */
	if (prev != THREAD_NULL)
		thread_dispatch(prev);

	/*
	 * And the rest to the machine-independent trampoline, with THREAD_NULL
	 * because the dispatch is already done: enable_preemption() -- which
	 * thread_invoke() disabled on the way in and which a new thread never
	 * reaches the way out of -- then spllo(), then this thread's own
	 * function through self->continuation.
	 */
	continuation = current_thread()->continuation;
	thread_continue(THREAD_NULL);

	/*
	 * 🔴 A CONTINUATION THAT RETURNS IS NAMED HERE (#771).
	 *
	 * thread_continue() calls it and does not expect it back: since #771 a
	 * continuation begins on a fresh frame with nothing under it but this
	 * trampoline.  Falling out of here would reach context_thread_start's
	 * own panic, which can say only that "a thread function" returned, so
	 * the one that did is named first -- read before the call, since the
	 * field afterwards holds whatever the continuation last blocked with.
	 * A thread's start function begins the same way, and is named the same.
	 */
	name = ksym_lookup((uint64_t) (uintptr_t) continuation, &offset);
	panic("thread %p: its continuation %p <%s+0x%lx> returned, and nothing "
	      "is under a continuation to return to (#771)", current_thread(),
	      (void *) continuation, name != 0 ? name : "no symbol",
	      (unsigned long) offset);
}

/*
 * The kernel stacks this file has taken from stack_alloc() and given back to
 * stack_free(), for the census (#749): thread_machine_create() is the only
 * place on this machine that takes one.
 */
static volatile uint64_t	machine_stacks_taken;
static volatile uint64_t	machine_stacks_given_back;

kern_return_t
thread_machine_create(thread_t thread, thread_act_t thr_act,
		      void (*start_pos)(void))
{
	pcb_t	pcb = thr_act->mact.pcb;
	void	*fpu_area;

	if (pcb == PCB_NULL)
		return KERN_FAILURE;

	/*
	 * The kernel stack is allocated HERE, and that is this function's job
	 * rather than its precondition (#458).
	 *
	 * ⚠️ This used to test `thread->kernel_stack == 0' and answer
	 * KERN_RESOURCE_SHORTAGE, on the reading that the stack arrives with
	 * the thread.  It does not: kern/thread.c's thread_create_in() calls
	 * this before anything has given the shuttle a stack, so the test was
	 * true on the very first kernel thread and the boot stopped there --
	 * with a resource shortage on a machine with 116 MiB free, which is
	 * the kind of answer that sends you looking in the wrong place.
	 *
	 * i386 does the same thing in the same function.  The interface reads
	 * as though the stack were an input because the field is already in
	 * the structure; what settles it is who assigns it, and nobody else
	 * does.
	 */
	thread->kernel_stack = stack_alloc();
	if (thread->kernel_stack == 0)
		return KERN_RESOURCE_SHORTAGE;
	atomic_inc64(&machine_stacks_taken);

	/*
	 * The entry point is the MI trampoline, not the thread's own function
	 * (#459).
	 *
	 * kern/sched_prim.c says why, in thread_continue() itself: "the first
	 * time a newly-created thread executes, it magically appears here, and
	 * never executes the enable_preemption() call in thread_invoke()".
	 * Three things are owed to a thread that has never run, and every one
	 * of them is done by code the resumed path runs and the new path skips:
	 *
	 *   thread_dispatch(old)   the thread we took the processor FROM is
	 *                          still holding it in its own accounting.
	 *   enable_preemption()    thread_invoke() disabled it on the way in
	 *                          and re-enables on the way out, and a new
	 *                          thread never reaches that way out.
	 *   spllo()                the level, and with it the interrupt flag.
	 *                          Without it the first thread preempted into
	 *                          runs forever with interrupts off: no tick
	 *                          arrives, no quantum expires, and the
	 *                          processor is never taken back.
	 *
	 * ⚠️ Measured, and fixing the last one alone is not enough: an STI at
	 * the top of the trampoline lets the tick in BEFORE the switch has
	 * finished letting go, and the machine stops on the first one.  The
	 * three belong together and in this order, which is what
	 * thread_continue() already does.
	 *
	 * The thread's own function is reached from there through
	 * self->continuation, which thread_start() set to this same start_pos.
	 */
	(void) start_pos;

	/*
	 * ⚠️ The floating-point area is checked, and it was not (#408).
	 *
	 * fpu_area_alloc() calls kalloc() and can answer NULL, and this used to
	 * pass the answer straight into context_init() and return KERN_SUCCESS.
	 * context_init() ends in fpu_area_init(), which zeroes the area -- so on
	 * an allocation that failed, thread creation wrote through a null
	 * pointer and the machine took a page fault in the kernel.  The stack
	 * one screen up is checked exactly this way and for exactly this reason;
	 * this one was not, and nothing noticed because kalloc() has never
	 * failed on a machine that boots with 116 MiB free.
	 *
	 * The alternative -- carrying on with no area -- is worse and is what
	 * the rest of the file would then have to defend against: context_switch()
	 * already tests for a null area on both sides, and act_machine_get_state()
	 * does not, so a thread without one would be a thread a debugger could
	 * fault the kernel with.  Refusing here is what keeps "a thread with a
	 * pcb has somewhere to save its registers" an invariant rather than a
	 * thing to remember at every reader.
	 */
	fpu_area = fpu_area_alloc();
	if (fpu_area == (void *) 0) {
		stack_free(thread->kernel_stack);
		atomic_inc64(&machine_stacks_given_back);
		thread->kernel_stack = 0;
		return KERN_RESOURCE_SHORTAGE;
	}
	atomic_inc64(&machine_fpu_areas_taken);

	/*
	 * 🔑 The frame in the pcb, the whole stack for the kernel (#770).  The
	 * processor pushes from the frame's end, after aligning it down to
	 * sixteen: an end that is not aligned would put the frame eight bytes
	 * below the one pcb->user names, so it is refused here rather than
	 * trusted to the zone's carving.
	 *
	 * That carving is what makes it hold today, and nothing states it: the
	 * pcb is inside the activation (offset 32), the activation zone cuts
	 * page-aligned chunks into elements of sizeof (struct thread_activation)
	 * -- 1008 bytes, a multiple of sixteen because this member is aligned --
	 * and zinit() rounds an element only to eight.  An allocator that
	 * handed out eight-aligned space instead, a zone made non-collectable
	 * (zget_space()) or one with an eight-byte debug header, would fail here
	 * on the first thread whose activation landed on the other eight.
	 */
	if (((uintptr_t) (&pcb->user_frame + 1)) & 15)
		panic("thread: the pcb's frame ends at %p, not on sixteen bytes, "
		      "where the processor pushes (#770)",
		      (void *) (&pcb->user_frame + 1));

	context_init(&pcb->ctx,
		     (uint64_t) thread->kernel_stack + KERNEL_STACK_SIZE,
		     thread_begin_trampoline, (void *) 0,
		     fpu_area, (uint64_t) (uintptr_t) &pcb->user_frame);

	/*
	 * 🔴 AND WHETHER THE SWITCH HAS TO CARRY ITS VECTOR STATE (#561).
	 *
	 * This is the one place that answers no, and it answers it from the
	 * one fact that settles it: a thread of the kernel task NEVER RETURNS
	 * TO RING 3.  Everything it will ever execute is code this build
	 * compiles with -mgeneral-regs-only, and the binary is checked to
	 * contain no vector instruction outside the files allowed one.
	 *
	 * ⚠️ Asked of the ACTIVATION's task and not of the shuttle's: in this
	 * kernel a thread_shuttle has no task at all -- the activation owns
	 * that relation, which is what kern/exception.c asks when it needs the
	 * same answer.
	 *
	 * ⚠️ And of the task rather than of the activation's map.  An
	 * activation may borrow another task's map -- switch_context() says so
	 * -- and borrowing an address space changes where copyin() looks, not
	 * who executes.  The question here is whether ring 3 is ever reached,
	 * and that is the task's property.
	 *
	 * A kernel thread that does want vector registers asks:
	 * context_needs_vector_state(), which fpu_stress.c calls because it
	 * holds a pattern in all sixteen of them on purpose.
	 */
	if (thr_act->task == kernel_task)
		context_exempt_vector_state(&pcb->ctx);

	/*
	 * And its user frame, here, because here is where its pcb is given the
	 * frame's address (#422, #770).
	 *
	 * i386 does this in pcb_init(): the frame is embedded in the pcb there,
	 * so a thread has one from the moment it has an activation.  A thread
	 * on this machine had none until something wrote one, and
	 * thread_get_state() on a thread that has never run answered
	 * KERN_INVALID_ARGUMENT -- which the loader does not check, on either
	 * machine, and which on i386 it never needed to.
	 *
	 * ⚠️ The address is the one context_init() decided, in the same field
	 * the switch hands the processor as kernel_rsp and rsp0 (#770): the
	 * frame a reader reads and the frame an entry writes cannot be two
	 * places.
	 *
	 * 🔴 FOR A THREAD OF A USER TASK ONLY (#616).  A kernel thread never
	 * reaches ring 3, so it keeps pcb_init()'s honest state -- no frame --
	 * and thread_get_state() refuses it, where a zeroed frame answered as
	 * its registers: "a thread stopped at address zero, which is a lie a
	 * debugger would repeat".  The loader asks about a user thread that has
	 * not run yet, and that one still has its frame.  Given to every thread
	 * from #422 on, and state_test's check on it -- written five days
	 * before -- failed unseen until #615 ran entry 7.
	 */
	if (thr_act->task != kernel_task) {
		pcb->user = (struct trap_frame *)(uintptr_t) pcb->ctx.user_frame;
		thread_frame_init(pcb->user);
	}

	return KERN_SUCCESS;
}

void
thread_machine_destroy(thread_t thread)
{
	spl_t		s;

	/*
	 * 🔴 AND THE KERNEL STACK GOES BACK (#749).
	 *
	 * thread_machine_create() takes it and nothing else on this machine
	 * ever gave it back: every thread that ended kept its 16 KiB for the
	 * life of the machine.  Measured on omen at 29bd5e94, entry 15 at four
	 * processors: 3095 stacks taken under TCG and 2660 under KVM, none
	 * given back, for 39 and 32 threads alive -- about 48 MiB of a 512 MiB
	 * machine.  i386's thread_machine_destroy() frees it, at splsched as
	 * stack_free() asks, and the machine-independent side calls this only
	 * once the thread is off its processor for good.
	 *
	 * The stack is the shuttle's, and the only thing this frees.  Counted
	 * before the shuttle goes back to its zone, which is what lets the
	 * census hold the two side by side.
	 */
	if (thread->kernel_stack != 0) {
		s = splsched();
		stack_free(thread->kernel_stack);
		splx(s);
		thread->kernel_stack = 0;
		atomic_inc64(&machine_stacks_given_back);
	}

	/*
	 * And nothing of the activation's (#749).  The floating-point area is
	 * the pcb's, and act_machine_destroy() frees it with its activation:
	 * reached from here, through top_act, it was freed under a live
	 * thread whenever the shuttle outlived its activation.
	 */
}

void
thread_machine_stack_counts(uint64_t *taken, uint64_t *given_back)
{
	*taken = atomic_load64(&machine_stacks_taken);
	*given_back = atomic_load64(&machine_stacks_given_back);
}

void
thread_machine_fpu_area_counts(uint64_t *taken, uint64_t *given_back)
{
	*taken = atomic_load64(&machine_fpu_areas_taken);
	*given_back = atomic_load64(&machine_fpu_areas_given_back);
}

/*
 * Throw away whatever floating-point state this activation has, without
 * saving it.  Called when the state is about to be replaced wholesale, so
 * writing it out first would be work whose result is immediately discarded.
 */
void
thread_machine_flush(thread_act_t thr_act)
{
	if (thr_act != THR_ACT_NULL && thr_act->mact.pcb != PCB_NULL)
		fpu_area_init(thr_act->mact.pcb->ctx.fpu_area);
}

/*
 * Point a kernel stack at `continuation' -- the thread will resume there
 * rather than where it was interrupted.
 *
 * For a thread with nothing on its stack to come back to: one being started,
 * or sent back up an RPC whose server ended (kern/thread.c).  A thread that
 * blocks with a continuation does not come through here: the switch saves
 * nothing for it and jumps to its restart (context_switch_continuation(),
 * #771, #777), and what is on its stack is left as it was.
 */
void
machine_kernel_stack_init(thread_t thread, void (*continuation)(void))
{
	thread_act_t	thr_act = thread->top_act;
	pcb_t		pcb;

	assert(thr_act != THR_ACT_NULL);
	pcb = thr_act->mact.pcb;
	assert(pcb != PCB_NULL);

	/*
	 * Through the trampoline, exactly as thread_machine_create does (#459).
	 *
	 * This is the OTHER way a thread comes to start on a fresh stack.
	 * Naming the continuation as the entry point sends it
	 * straight into its own code, skipping thread_dispatch(), the balanced
	 * enable_preemption(), spllo() -- and the STI, so it resumes with
	 * interrupts disabled and is never interrupted again.
	 *
	 * Measured before this was fixed: a thread preempted into ran with
	 * IF=0 and spl=0 -- the software level correctly lowered, the hardware
	 * flag never restored -- and the clock delivered exactly two ticks for
	 * the life of the machine.
	 *
	 * ⚠️ The continuation is NOT lost by not being named here: thread_start()
	 * put it in self->continuation, and thread_continue() -- which the
	 * trampoline ends in -- is what calls it.  That is where a continuation
	 * is supposed to be invoked from, and going directly is what bypassed
	 * everything owed to a thread arriving on a fresh stack.
	 */
	/*
	 * 🔴 AND THE VECTOR-STATE DECISION SURVIVES THIS (#561).
	 *
	 * The context already exists here, and the call below gives it back
	 * its own area, pcb->ctx.fpu_area, which context_init() zeroes for a
	 * thread that has nothing in it yet.  The flag is another matter: it
	 * says what this THREAD needs, not what the stack it starts on needs,
	 * and it was decided before this runs, so it is kept across.
	 *
	 * ❌ Without this the exemption was granted at creation and thrown away
	 * here, and the counters said so: 14 contexts exempted, 8.8 MILLION
	 * switches, and not one save or restore skipped.  context_init() sets
	 * the safe default, which is correct for a context being built and
	 * wrong for one built already.
	 */
	int	keep_fpu_switch = pcb->ctx.fpu_switch;

	context_init(&pcb->ctx,
		     (uint64_t) thread->kernel_stack + KERNEL_STACK_SIZE,
		     thread_begin_trampoline, (void *) 0,
		     pcb->ctx.fpu_area, (uint64_t) (uintptr_t) &pcb->user_frame);
	pcb->ctx.fpu_switch = keep_fpu_switch;
	(void) continuation;
}

/*
 * A thread has changed which activation is on top.  The address space may
 * change with it -- an activation can be borrowing another task's map -- so
 * this is where the processor is told, and the new activation's frame and
 * floating-point area become the current ones.
 */
void
machine_switch_act(thread_t thread, thread_act_t old, thread_act_t new,
		   unsigned cpu)
{
	(void) old;
	(void) cpu;

	/*
	 * 🔴 Only an activation built for THIS thread (#770).
	 *
	 * A pcb holds its thread's switch state (ctx.rsp, on that thread's
	 * stack) and the stack the entries run C on (ctx.entry_stack), both
	 * decided by context_init() for the thread the activation was created
	 * with -- the frame belongs to the activation, as on i386, but here the
	 * stack does too.  So an activation run by another thread would hand
	 * the processor that other thread's stack, on this switch and on every
	 * switch after it.  Nothing does it: thread pools are never filled,
	 * since thread_activation_create() has no MIG routine (#783).  If it
	 * ever happens it stops here, by name, rather than on someone else's
	 * stack.
	 */
	if (new->mact.pcb != PCB_NULL
	    && new->mact.pcb->ctx.entry_stack
	       != (uint64_t) thread->kernel_stack + KERNEL_STACK_SIZE)
		panic("machine_switch_act: activation %p was built for another "
		      "thread's stack (%p, not this thread's %p): an activation "
		      "runs only on the thread it was created with (#770)",
		      (void *) new, (void *) new->mact.pcb->ctx.entry_stack,
		      (void *) ((uint64_t) thread->kernel_stack
				+ KERNEL_STACK_SIZE));

	act_machine_switch_pcb(new);
}

/*
 * The value a returning system call leaves for its caller.
 *
 * rax, because that is where the System V return register is and because
 * the syscall path restores the frame wholesale on the way out -- there is
 * no second copy of the register file to keep in step.
 */
void
thread_set_syscall_return(thread_t thread, kern_return_t retval)
{
	thread_act_t	thr_act = thread->top_act;

	assert(thr_act != THR_ACT_NULL);
	assert(thr_act->mact.pcb != PCB_NULL);
	assert(thr_act->mact.pcb->user != (struct trap_frame *) 0);

	thr_act->mact.pcb->user->rax = (uint64_t) retval;
	/*
	 * #771: and the mark the frame return counts this call by, at the
	 * instruction that leaves, where it counts the way it left.  Counted
	 * here instead, the call was one the census could catch between the two:
	 * run 41255283097, entry 27, said "1 were system calls that slept --
	 * WRONG, none of them left by SYSRET" with that call still on its way to
	 * its SYSRET, and every census after it found the two counts equal.
	 */
	thr_act->mact.pcb->user->vector = TF_VECTOR_SLEPT;
	/*
	 * #411/#392: the other way out of a Mach trap.
	 *
	 * A blocking receive leaves through the continuation and never unwinds
	 * urmach_msg's frame, so the sample it opened would stay open and the
	 * next trap on this thread would be counted as dropped.  Closing it
	 * here is what makes the breakdown describe the receive as well as the
	 * hand-off.
	 */
	SP_LEAVE();

}

kern_return_t
act_machine_get_state(thread_act_t thr_act, thread_flavor_t flavor,
		      thread_state_t state, mach_msg_type_number_t *count)
{
	pcb_t	pcb = thr_act->mact.pcb;

	if (pcb == PCB_NULL || pcb->user == (struct trap_frame *) 0)
		return KERN_INVALID_ARGUMENT;

	switch (flavor) {

	case x86_64_THREAD_STATE:
		if (*count < x86_64_THREAD_STATE_COUNT)
			return KERN_INVALID_ARGUMENT;
		thread_state_from_frame(pcb->user, pcb->fs_base, pcb->gs_base,
					(struct x86_64_thread_state *) state);
		*count = x86_64_THREAD_STATE_COUNT;
		return KERN_SUCCESS;

	case x86_64_FLOAT_STATE:
		if (*count < x86_64_FLOAT_STATE_COUNT)
			return KERN_INVALID_ARGUMENT;
		float_state_from_area(pcb->ctx.fpu_area,
				      (struct x86_64_float_state *) state);
		*count = x86_64_FLOAT_STATE_COUNT;
		return KERN_SUCCESS;

	case x86_64_EXCEPTION_STATE:
		if (*count < x86_64_EXCEPTION_STATE_COUNT)
			return KERN_INVALID_ARGUMENT;
		exception_state_from_frame(pcb->user,
					   (struct x86_64_exception_state *) state);
		*count = x86_64_EXCEPTION_STATE_COUNT;
		return KERN_SUCCESS;

	default:
		return KERN_INVALID_ARGUMENT;
	}
}

kern_return_t
act_machine_set_state(thread_act_t thr_act, thread_flavor_t flavor,
		      thread_state_t state, mach_msg_type_number_t count)
{
	pcb_t	pcb = thr_act->mact.pcb;

	if (pcb == PCB_NULL)
		return KERN_INVALID_ARGUMENT;

	/*
	 * ── Where a thread's user registers live, and who first says so ──
	 *
	 * thread_machine_create() -- a thread is given its frame where its pcb
	 * is set up, which is where the frame lives (#770) and how i386 has
	 * always done it (pcb_init), and why the loader works there.
	 *
	 * 🔥 This used to CREATE one here when it found none, and that was a
	 * repair aimed one function too late.  It made writing work and left
	 * READING refusing, so bootstrap's set_regs() -- which reads the state,
	 * changes rip and rsp, writes it back, and checks neither return value
	 * on either machine -- wrote fifteen registers of uninitialised stack
	 * into the frame of a task about to enter ring 3.
	 *
	 * ⚠️ And the address it computed for a pcb with no kernel stack was
	 * KERNEL_STACK_USER_FRAME(0), which is near the top of the address
	 * space and mapped nowhere.  Nothing dereferenced it, because
	 * thread_state_to_frame() refuses before it writes -- so #408's
	 * "registers were set on a thread that has no frame" passed on the
	 * strength of a bases check rather than on the claim it makes.  It
	 * passes for its own reason now.
	 */
	if (pcb->user == (struct trap_frame *) 0)
		return KERN_INVALID_ARGUMENT;

	switch (flavor) {

	case x86_64_THREAD_STATE:
		if (count < x86_64_THREAD_STATE_COUNT)
			return KERN_INVALID_ARGUMENT;
		/*
		 * ⚠️ Refused rather than clamped when the segment bases are
		 * not ones this thread may have: thread_state_to_frame()
		 * answers whether they are, and a set_state that quietly
		 * corrected them would let a task ask for a frame it could
		 * not otherwise reach and be told it succeeded.
		 *
		 * ⚠️ This line is unchanged and used to be wrong, which is the
		 * whole point (#408).  thread_state_to_frame() answered
		 * THREAD_STATE_OK == 0 and THREAD_STATE_REFUSED == -1, so
		 * reading it as a boolean inverted BOTH answers: a valid state
		 * was written to the frame and then reported as
		 * KERN_INVALID_ARGUMENT, and a state naming a kernel segment
		 * base was refused and reported as KERN_SUCCESS.  It is a
		 * predicate now -- see <thread/state.h> for why the constants
		 * were deleted rather than renumbered -- and the same spelling
		 * says what it means.
		 */
		if (!thread_state_to_frame((const struct x86_64_thread_state *)
					   state, pcb->user))
			return KERN_INVALID_ARGUMENT;
		/*
		 * ⚠️ After, and only after, the frame was accepted: the same
		 * call is what checked that these two are addresses this thread
		 * may have (#440), so storing them earlier would keep a pair
		 * that had just been refused.
		 */
		pcb->fs_base = ((const struct x86_64_thread_state *) state)->fs_base;
		pcb->gs_base = ((const struct x86_64_thread_state *) state)->gs_base;
		/*
		 * 🔴 THE THREAD THIS IS ABOUT MAY BE THE ONE RUNNING IT (#414).
		 *
		 * A frame is memory and a base is a register, and the register
		 * is loaded when a thread comes onto a processor.  This call
		 * does not always come from somewhere else: thread_create_running()
		 * sets the state through get_set_state(), which has the new
		 * thread do it for itself in a return handler, and an exception
		 * reply does the same with thread_setstatus().  The thread has
		 * been on this processor since before the store, with the base
		 * the old state had, and if thread_resume() gets in ahead of
		 * its suspension it goes back to ring 3 with no further switch.
		 * One forked child in a hundred read %fs:0 at address 0.
		 */
		if (thr_act == current_act()) {
			spl_t	s = splsched();

			fs_base_load(pcb);
			splx(s);
		}
		return KERN_SUCCESS;

	case x86_64_FLOAT_STATE:
		if (count < x86_64_FLOAT_STATE_COUNT)
			return KERN_INVALID_ARGUMENT;
		/*
		 * 🔴 Refused when the image's MXCSR is one the restore would
		 * fault on at this thread's next switch, in ring 0 (#786).
		 */
		if (!float_state_to_area((const struct x86_64_float_state *)
					 state, pcb->ctx.fpu_area))
			return KERN_INVALID_ARGUMENT;
		return KERN_SUCCESS;

	/*
	 * The exception state is what the machine reported about a fault --
	 * the vector, the error code, the faulting address.  It is read-only
	 * by nature: writing it would not change what happened.
	 */
	case x86_64_EXCEPTION_STATE:
		return KERN_INVALID_ARGUMENT;

	default:
		return KERN_INVALID_ARGUMENT;
	}
}

/*
 * Nothing accumulates that a sweep could return.
 *
 * i386's is empty too, and here the reason is one step stronger: the only
 * per-activation machine resource is the floating-point area, and it is
 * released in thread_machine_destroy() rather than left for a collector.
 * An empty function with a reason is worth more than no function, because
 * the machine-independent side calls this and would otherwise not link.
 */
void
consider_machine_collect(void)
{
}

int
dump_act(thread_act_t thr_act)
{
	pcb_t	pcb;

	if (thr_act == THR_ACT_NULL) {
		printf("dump_act: THR_ACT_NULL\n");
		return 0;
	}

	pcb = thr_act->mact.pcb;
	printf("act %p: task %p pcb %p\n", thr_act, thr_act->task, pcb);

	if (pcb == PCB_NULL)
		return 0;

	printf("  kernel rsp 0x%lx  stack top 0x%lx  fpu %p\n",
	       (unsigned long) pcb->ctx.rsp,
	       (unsigned long) pcb->ctx.kernel_stack_top,
	       pcb->ctx.fpu_area);

	if (pcb->user == (struct trap_frame *) 0) {
		printf("  no user frame -- never left the kernel\n");
		return 0;
	}

	printf("  user rip 0x%lx  rsp 0x%lx  rflags 0x%lx  cs 0x%lx\n",
	       (unsigned long) pcb->user->rip,
	       (unsigned long) pcb->user->rsp,
	       (unsigned long) pcb->user->rflags,
	       (unsigned long) pcb->user->cs);
	return 0;
}

/*
 * ── One that belongs to a facility this machine does not have ─────────
 *
 * It exists for tasks created by kernel_task_create() -- servers linked into
 * the kernel's own address space.  x86-64 has no collocation and no RPC trap
 * (#453, <mach/x86_64/rpc.h>), so there is no such task to convert an
 * activation for.
 *
 * It panics rather than doing nothing.  A silent no-op here would let a
 * caller believe an activation had been converted and continue with one that
 * had not, which is the failure this project refuses on purpose: the
 * plausible return.  If collocation ever arrives, it arrives with this.
 */
void
pcb_user_to_kernel(thread_act_t thr_act)
{
	(void) thr_act;
	panic("pcb_user_to_kernel: this machine has no kernel-loaded tasks "
	      "(#453)");
}

/*
 * ── How a thread leaves an RPC it is not going to finish (#475) ───────
 *
 * special_handler() calls this when it finds the activation it is running on
 * top of no longer active -- somebody called thread_terminate() on a thread
 * that was stopped inside a call.  Every blocking crossing arrives here:
 * exception_raise() waiting for a debugger's reply, a user thread asleep in
 * mach_msg, a device read.  All of them are reachable from ring 3 by a task
 * holding a thread port, so what this function does is what a user program
 * can ask for on purpose.
 *
 * It panicked until now, and the panic was not wrong when it was written:
 * i386's version has two cases and #453 had ported neither.
 *
 *   1. the activation is the only one on its thread -- terminate the thread
 *   2. it is one of several stacked by the short-circuited RPC path --
 *      unlink it, hand KERN_RPC_SERVER_TERMINATED to the one below, and
 *      resume that one on its own stack
 *
 * The second is the RPC activation chain, and it is the half that does not
 * exist here.  But the FIRST needs nothing machine-dependent at all: it is a
 * thread ending, and kern/thread.c already knows how to end one.  A stub
 * covering both was a stub covering one case too many, and the case it
 * refused is the only case this machine can reach.
 *
 * ⚠️ Nothing below checks that the chain is absent, and that is deliberate
 * rather than an omission: thread_terminate_self() opens by asserting
 * `thr_act->lower == THR_ACT_NULL' for exactly this reason, on every thread
 * that ends rather than only on the ones that end this way.  A second copy
 * of the same assertion here would be a second place to keep true.
 */
void
act_machine_return(kern_return_t code)
{

	/*
	 * The one caller passes KERN_TERMINATED and the name says why: an
	 * activation returns, on this machine, for no other reason.
	 */
	assert(code == KERN_TERMINATED);
	(void) code;

	thread_terminate_self();
	/*NOTREACHED*/
	panic("act_machine_return: a thread came back from its own end (#475)");
}

/*
 * An activation for a thread of the KERNEL's own making.
 *
 * ⚠️ The name misleads, and it misled me.  "kernel" here qualifies the thread
 * being created, not the "kernel-loaded" (collocated) task facility that
 * pcb_user_to_kernel and act_machine_return above belong to.  Every kernel
 * thread comes through here: kern/thread.c's thread_create_at() calls it
 * unconditionally, which is the first thing the boot proved when this
 * panicked on the startup thread (#458).
 *
 * So it is what i386's is -- a forwarder to the machine-independent
 * act_create() -- and there is no machine-dependent work in it on either
 * machine.  The hook exists because a machine COULD need to do something
 * here; this one does not, and the ones above genuinely refuse a facility
 * we have decided against.  Two different things that share a word.
 */
kern_return_t
act_create_kernel(task_t task, vm_offset_t stack, vm_size_t stack_size,
		  thread_act_t *out_act)
{
	return act_create(task, stack, stack_size, out_act);
}

/*
 * Somewhere for a thread's floating-point state to live (#453).
 *
 * Here and not in fpu.c because it is the machine-independent thread
 * lifecycle that needs it -- and because fpu.c is in the kernel today while
 * this file is not, so an allocator there would drag kalloc() across a
 * boundary the build has not reached yet.
 *
 * The area is not a fixed size -- fpu_area_size() answers what this
 * processor's enabled feature set needs -- so it cannot be a member of the
 * pcb without sizing that structure for the largest machine we might ever
 * run on.  It is allocated instead, once per thread, and released with it.
 *
 * ⚠️ The alignment is the reason this is a function and not a kalloc() at
 * the call site.  XSAVE and XRSTOR require their area to be 64-byte aligned
 * and raise #GP otherwise, and kalloc() promises no such thing -- its
 * buckets are powers of two, which *usually* come back aligned enough, and
 * "usually" is how a fault arrives on one machine and not another.  So the
 * request is over-sized deliberately, the pointer is aligned up by hand, and
 * the original is kept in the bytes immediately before it so that the free
 * can hand back what the allocator gave.
 */
void *fpu_area_alloc(void)
{
	vm_size_t	size = (vm_size_t) fpu_area_size();
	vm_size_t	total = size + FPU_AREA_ALIGN + sizeof(void *);
	vm_offset_t	raw = (vm_offset_t) kalloc(total);
	vm_offset_t	area;

	if (raw == 0)
		return (void *) 0;

	area = (raw + sizeof(void *) + FPU_AREA_ALIGN - 1)
	       & ~((vm_offset_t) FPU_AREA_ALIGN - 1);

	((vm_offset_t *) area)[-1] = raw;

	fpu_area_init((void *) area);
	return (void *) area;
}

void fpu_area_free(void *area)
{
	vm_offset_t	raw;
	vm_size_t	total;

	if (area == (void *) 0)
		return;

	raw   = ((vm_offset_t *) area)[-1];
	total = (vm_size_t) fpu_area_size() + FPU_AREA_ALIGN + sizeof(void *);

	kfree(raw, total);
}

/*
 * ── The switch ────────────────────────────────────────────────────────
 *
 * Everything that has to happen in the right order, and the order is not
 * negotiable:
 *
 *   1. the outgoing thread's floating-point state is saved and the
 *      incoming one's restored -- by context_switch(), eagerly, because
 *      this machine does not do lazy FPU (#408);
 *   2. the address space changes, if it is changing;
 *   3. the processor is told where an entry from ring 3 lands now, which
 *      must be true BEFORE the switch, because a system call arriving on
 *      the first instruction of the new thread reads it out of the
 *      per-CPU block before it has a stack to look anything up with;
 *   4. this thread's identity is left where the thread being resumed will
 *      look for it;
 *   5. the registers change.
 *
 * ⚠️ The answer is read AFTER the switch, and it is not `old'.  Mach's
 * interface says: the thread that was running before the caller resumed.
 * From the point of view of the code below the switch, that is whoever
 * switched *to us*, which is not known when this call is made and may be a
 * thread that does not exist yet.  Returning `old' would be right only for
 * the very first switch of each thread and wrong every time after.
 *
 * 🔴 `continuation' is honoured now (#771).  A non-null one means the
 * outgoing thread blocked declaring it does not need its kernel stack kept:
 * it resumes at the top of its stack, in thread_continue, and the frames it is
 * running in now are abandoned.  It used to be `(void)'d, and the thread
 * resumed by returning through those frames, on the stack it blocked on -- so
 * the continuation was never run and no stack could ever be given up, which
 * #772 (stack hand-off) needed.  Its floating-point area is kept, since it
 * still holds the live user state (its save is below, before the switch);
 * since #777 nothing else of the thread is written -- no registers, no frame
 * -- as i386's Switch_context writes nothing for one (cswitch.S).
 */
thread_t
switch_context(thread_t old, void (*continuation)(void), thread_t new)
{
	thread_act_t	old_act = old->top_act;
	thread_act_t	new_act = new->top_act;

	assert(old_act != THR_ACT_NULL && old_act->mact.pcb != PCB_NULL);
	assert(new_act != THR_ACT_NULL && new_act->mact.pcb != PCB_NULL);

	/*
	 * 🔴 A THREAD WITH NO FLOATING-POINT AREA IS NAMED BEFORE IT IS
	 * SWITCHED TO (#749).
	 *
	 * context_switch() refuses an incoming context with no floating-point
	 * area, and that is all it can say: it is handed two contexts, not the
	 * threads.  Two places write that null: act_machine_destroy(), which
	 * frees the area with its activation, and act_machine_create(), which
	 * zeroes a new activation's pcb before thread_machine_create() gives it
	 * one.  Neither is a thread that can run.
	 *
	 * ⚠️ This said "a thread already destroyed", and #749 was read that way
	 * for seven occurrences while the counts printed beside it said the
	 * thread was alive.  It was: a thread that had ended left its shuttle
	 * outliving its activation, and the shuttle's teardown freed the area
	 * through a top_act the activation zone had meanwhile given to this
	 * one.  So the panic says what it sees and supposes nothing.
	 *
	 * Here the thread is in hand.  Its last waker first: WAKER_TRACK keeps
	 * it in the thread.  Then what the thread and its activation were.
	 * Before the address space below, which reads the activation's map.
	 */
	if (new_act->mact.pcb->ctx.fpu_area == 0) {
#if	WAKER_TRACK
		waker_say(new);
#endif	/* WAKER_TRACK */
		panic("switch_context: thread %p, activation %p, has no "
		      "floating-point area: "
		      "state 0x%x%s, ref_count %ld, active %d; the activation's "
		      "ref_count %d, active %d, thread %p (#749)",
		      new, new_act, new->state,
		      (new->state & TH_HALTED) ? " (halted: the reaper's)" : "",
		      new->ref_count, new->active, new_act->ref_count,
		      new_act->active, new_act->thread);
	}

	/*
	 * 🔴 THE TWO HALVES OF HOW IT RESUMES AGREE (#771).
	 *
	 * Its continuation field says whether it resumes in a continuation, its
	 * context says where: a fresh frame at the top of its stack, or the
	 * frames it saved.  Below, on the way out, this function writes both;
	 * the debugger, the census and the IPC direct switch read the field
	 * alone.  A thread parked by the mach_msg hot path's direct switch
	 * used to keep a stale field over saved frames, and this is where that
	 * shows -- on the way back in -- rather than in what a reader of the
	 * field concludes.  Development kernels only: two loads and a compare
	 * on every switch.
	 */
#if	MACH_ASSERT
	if ((new->continuation != 0)
	    != context_resumes_fresh(&new_act->mact.pcb->ctx))
		panic("switch_context: thread %p resumes %s, and its continuation "
		      "field says %p -- saved sp %p, entry stack %p (#771)",
		      new, context_resumes_fresh(&new_act->mact.pcb->ctx)
		      ? "in a fresh frame" : "in frames it saved",
		      (void *) new->continuation,
		      (void *) new_act->mact.pcb->ctx.rsp,
		      (void *) new_act->mact.pcb->ctx.entry_stack);
#endif	/* MACH_ASSERT */

	/*
	 * The address space, if it is changing.  An activation may be
	 * borrowing another task's map, so this is asked of the activations
	 * and not of the tasks.
	 */
	if (old_act->map != new_act->map)
		PMAP_SWITCH_USER(new_act, new_act->map, cpu_number());

	/*
	 * Who this processor is running, BEFORE the switch (#459).
	 *
	 * load_context() has always done this and switch_context() did not --
	 * two functions doing the same job, one of which updated the
	 * processor's idea of its current thread and the other of which left
	 * it naming the thread being switched away from.
	 *
	 * It stayed invisible because nothing executed it: load_context()
	 * starts the FIRST thread, and a switch to a thread that has never run
	 * only happens once something takes a processor away and gives it to a
	 * new one -- which is preemption, and preemption did not work until
	 * this issue made it.
	 *
	 * ⚠️ Same shape as the defect #458 records in thread_machine_set_current
	 * below: current_thread() reads this processor's record of its thread,
	 * and a thread that starts while that still names somebody else reads
	 * its own fields through the wrong pointer.
	 * The symptom was a call through a null function pointer into the low
	 * physical page -- rip 0x3, with the interrupt vector table
	 * disassembling as instructions.
	 */
	thread_machine_set_current(new);

	/* Where ring 3 lands now, and whose floating-point area is next. */
	act_machine_switch_pcb(new_act);

	/*
	 * Leave our identity for whoever we are about to become, then go.
	 * Everything after context_switch() runs in a different world: a
	 * later moment, and possibly a different processor.
	 */
	percpu()->prev_thread = (void *) old;

	/*
	 * 🔴 WHAT THE OUTGOING THREAD WILL RESUME ON, RECORDED IN IT (#771).
	 *
	 * Its continuation or none, written on every switch, because this is
	 * the one place that decides it -- and whoever looks at a blocked
	 * thread reads the field to know whether it has frames worth walking:
	 * the debugger, the census, the IPC direct switch.  i386's
	 * Switch_context has always written it (cswitch.S).  Left to the
	 * callers it was right after thread_block() and stale after the
	 * mach_msg hot path's direct switch, which passes 0 and sets nothing:
	 * a parked server then read as resuming in mach_msg_receive_continue
	 * while it held live frames.
	 */
	old->continuation = continuation;

	if (continuation != 0) {
		/*
		 * The outgoing thread needs none of the frames it blocked in:
		 * switch away abandoning them, with nothing saved, and it
		 * starts again at the top of its stack (#771, #777).  It keeps
		 * the stack itself -- giving that up was #772's.
		 * thread_begin_trampoline ends in thread_continue(), which runs
		 * the continuation.
		 */
		context_switch_continuation(&old_act->mact.pcb->ctx,
					    &new_act->mact.pcb->ctx,
					    thread_begin_trampoline);
	} else
		context_switch(&old_act->mact.pcb->ctx, &new_act->mact.pcb->ctx);

	return (thread_t) percpu()->prev_thread;
}

/*
 * Become a thread that has never run, from a context that will not be
 * resumed -- the boot path, which is not a thread and does not need saving.
 *
 * ⚠️ Does not return, and must not: there is nowhere to return to.  The
 * caller's stack belongs to whatever was running before there were threads,
 * and the first thing the new thread does is take over the processor.
 */
void
load_context(thread_t thread)
{
	thread_act_t	act = thread->top_act;
	/*
	 * ⚠️ Zeroed, and that is not tidiness.  context_switch() reads
	 * old->fpu_area to decide whether there is outgoing state to save,
	 * and an uninitialised local would offer it whatever the stack last
	 * held -- a pointer it would then write a register file through.  The
	 * zero is the statement that there is no outgoing thread (#458).
	 */
	struct context	discard = { 0 };

	assert(act != THR_ACT_NULL && act->mact.pcb != PCB_NULL);

	thread_machine_set_current(thread);
	act_machine_switch_pcb(act);

	percpu()->prev_thread = (void *) 0;

	/*
	 * Start this processor's clock (#459).
	 *
	 * Here, and not in machine_init(), because this is the first instant
	 * at which a tick could be handled: hertz_tick() charges time to
	 * current_thread() and raises an AST against it, and until the line
	 * above there was no current thread to charge.
	 *
	 * ⚠️ i386 can arm earlier because its timer sits in a class that spl
	 * masks, so the first tick simply waits at the door until the AP drops
	 * to spllo inside the scheduler.  Here it could not while the timer was
	 * class 15, which SPLHI (14) lets through; since #522 it is class 14 and
	 * SPLHI defers it (#717), but the clock is still started when it is safe
	 * rather than held back after it is started.
	 *
	 * Every processor runs this for its own first thread, which is what
	 * makes the tick per-processor: scheduler accounting on 64 processors
	 * cannot be one CPU's business, and i386's boot processor already
	 * shows what happens when it is -- it receives no LAPIC tick at all.
	 */
	clock_event_setup_cpu();
	if (!clock_event_arm_tick())
		panic("load_context: the %s clock would not arm — this "
		      "processor would run the first thread and never be "
		      "preempted (#459)", clock_event_name());

	/*
	 * A context to save into that nobody will read.  context_switch()
	 * wants somewhere to put the outgoing registers and there is no
	 * outgoing thread, so it gets a local -- which becomes unreachable
	 * the moment the switch takes effect, which is exactly right.
	 */
	/*
	 * -P: prove the clock actually preempts, before handing the processor
	 * to the first thread (#459).
	 *
	 * Here because this is the first point at which threads can be created
	 * -- task_init() and thread_init() have run, which they had not when
	 * machine_init() was called -- and because the test needs the processor
	 * for a second, which the ordinary boot does not have to give: it stops
	 * at bootstrap_create (#422) within a few milliseconds.
	 *
	 * The three threads it creates are bound to this processor and simply
	 * become runnable; the switch below still goes to `thread', and the
	 * scheduler reaches them the moment it takes the processor back -- which
	 * is exactly the property under test.
	 */
	/*
	 * ⚠️ Only on a machine with one processor, and only on the boot
	 * processor (#461).
	 *
	 * Every processor entering the scheduler comes through here, so
	 * unguarded this would start four copies of the test, each creating
	 * three threads and each displacing the first thread its processor was
	 * given.  And on a machine with application processors the interesting
	 * question is not this one: the test that matters runs the three
	 * threads on a processor that is NOT the one the firmware started, from
	 * machine_processors_ready(), once they are in the scheduler to run
	 * them.
	 */
	if (boot_flag('P') && real_ncpus == 1 && cpu_number() == master_cpu) {
		thread_t reporter = preempt_test_run();

		if (reporter != THREAD_NULL) {
			/*
			 * The first thread is being charged already, by
			 * cpu_launch_first_thread(), and is not to run now: the
			 * processor's time is the reporter's from here (#788).
			 */
			cpu_time_switch(thread, reporter);
			thread = reporter;
			act = thread->top_act;
			thread_machine_set_current(thread);
			act_machine_switch_pcb(act);
		}
	}

	context_switch(&discard, &act->mact.pcb->ctx);

	panic("load_context: returned");
}

/*
 * Record which thread this processor is running.
 *
 * Kept in the per-CPU block rather than derived from the stack pointer, the
 * way some kernels do: the derivation needs the stack to be aligned to its
 * own size and this machine's kernel stacks are not, because they are
 * allocated by the machine-independent side.
 */
void
thread_machine_set_current(thread_t thread)
{
	/*
	 * ⚠️ TWO places, and they must agree (#458, #646).
	 *
	 * current_thread() reads the per-CPU block, in one %gs-relative load
	 * (<machine/cpu_data.h>), so the thread's identity changes with the
	 * first store below, which an interrupt cannot land inside -- and an
	 * interrupt can arrive here: a cross-call, class 15, above SPLHI at any
	 * level, and the tick, class 14, below it (#522, #717).  cpu_data[] is the
	 * machine-independent tree's array, read by processor number (ddb, the
	 * quiet census), and is written second.  The syscall entry reads the
	 * block's copy too, out of %gs before it has a stack.
	 *
	 * Before #458 this function set only the block, while current_thread()
	 * read cpu_data[]: the first thread read its continuation through a
	 * null self and called into the low physical page.  Before #646
	 * current_thread() read cpu_data[cpu_number()], two loads a migration
	 * could split.  The only other writer is processor_doshutdown(), which
	 * clears both.
	 */
	percpu_set_active_thread((void *) thread);
	cpu_data[cpu_number()].active_thread = thread;
}

/*
 * Leave this processor's thread behind and run the shutdown context on it.
 *
 * ⚠️ Not implemented, and it panics rather than doing something plausible.  The
 * machine-independent side calls it when a processor is being taken out of
 * service, and what it wants is for the current thread to be abandoned
 * safely -- which needs the shutdown context to exist and needs the
 * processor to be removable from the scheduler's sets.  Neither is true
 * here yet, and a version that switched somewhere plausible would leave a
 * processor running an unowned stack.
 *
 * Whoever writes it stops the thread's processor time too, before the thread
 * can run elsewhere (#788): thread_switch_prepare() does that at a switch to
 * another thread, and this is not one.
 */
void
switch_to_shutdown_context(thread_t thread, void (*routine)(processor_t),
			   processor_t processor)
{
	(void) thread;
	(void) routine;
	(void) processor;

	panic("switch_to_shutdown_context: taking a processor out of service "
	      "is not implemented on this machine yet (#453)");
}
