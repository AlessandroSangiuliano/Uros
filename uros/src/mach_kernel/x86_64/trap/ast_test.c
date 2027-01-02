/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 *
 * What a return to ring 0 is allowed to take (#463).
 *
 * ── Why this is built rather than waited for ──────────────────────────
 *
 * The defect announced itself as a race: about one boot in five tripped
 * kern/lock.c's mutex_lock_assert_safe(), and others simply stopped.  Chasing
 * that rate was useless, and the measurement that showed why is worth keeping:
 * six builds, ten boots each, and the only two that faulted were the two where
 * a new object file was LINKED IN — one of them never executing a single
 * instruction of it.  The window is a handful of instructions wide, so the
 * addresses alone move it from never to often, and "it does not reproduce on
 * my build" means nothing at all.
 *
 * A test that can only fail by luck is not a test.  So this does not wait for
 * the interleaving; it constructs it.
 *
 * ── The state being constructed, and why it is the honest one ─────────
 *
 * thread_hold() does two things to a thread it wants to stop:
 * install_special_handler() puts a handler on the thread and act_set_apc()
 * raises AST_APC.  If the target is at that moment between assert_wait() and
 * thread_block() -- a window every blocking path in the kernel passes through
 * -- then it has an interruptible wait outstanding AND an APC pending, and it
 * is still running.
 *
 * That is the whole of the bug's precondition, and it is reached here in two
 * lines: assert_wait(), then AST_APC raised on the running thread.  Not a
 * simulation of the race -- the same fields, in the same state, with the same
 * thing about to happen to them.
 *
 * ── What happens next, on each kernel ─────────────────────────────────
 *
 * The thread then spins with interrupts on, so the timer tick certainly
 * arrives, and every interrupt return calls trap_take_ast().
 *
 *   Without the fix, that return takes AST_ALL.  ast_taken() reaches
 *   act_execute_returnhandlers() -- which it tries BEFORE anything else and
 *   returns straight after -- and that takes thread_mutex_lock(), a mutex, on a
 *   thread whose wait_event is set.  mutex_lock_assert_safe() says no, and the
 *   machine panics.  If assertions were off it would be worse: the mutex would
 *   block the thread and the wakeup it is holding a wait for would be lost.
 *
 *   With the fix, the same return takes AST_KERNEL_SAFE.  AST_APC is not in
 *   it, so ast_taken() computes `reasons = need_ast & mask' without it and
 *   leaves the bit pending for a return that can have it.  The thread blocks,
 *   is woken, and goes round again.
 *
 * ⚠️ So the control arm of this test is a PANIC, not a WRONG line.  That is
 * deliberate: the failure is the kernel stopping, and a test that caught it
 * politely would be testing something else.  The harness greps for the
 * assertion, which is how the unfixed kernel is scored.
 *
 * ── And the same AST with no wait outstanding (#1122) ─────────────────
 *
 * Since #490 assert_wait() raises the preemption level until the thread blocks,
 * and a return to ring 0 above level zero looks at no AST at all.  So the
 * window above has had two guards ever since, and the one that this file is
 * about, which ASTs such a return may take, was asked by nothing.  Each round
 * opens a second window, at level zero, where only that one holds: AST_APC has
 * to be pending still at its end, and is gone if a return took it.  A return
 * that takes it with interrupts off, as they are there, does not come so far:
 * the kernel stops at the first, since what an APC runs may sleep (#1212).
 *
 * Both windows are judged, in every round, by what they held: an interrupt that
 * came and returned inside, and in the first the wait outstanding to the end.
 * One round's was printed, and none was judged.
 */

#include <kern/ast.h>
#include <kern/cpu_number.h>
#include <kern/misc_protos.h>
#include <kern/processor.h>
#include <kern/sched_prim.h>
#include <kern/task.h>
#include <kern/thread.h>
#include <kern/thread_act.h>
#include <kern/thread_swap.h>
#include <mach/machine.h>

#include <cpu/regs.h>
#include <cpu/spl.h>
#include <time/clock_event.h>		/* clock_event_interrupts */
#include <time/tsc.h>
#include <trap/ast_test.h>

/*
 * How many times the window is entered.  Each round is one arming and at
 * least one tick inside it, so the unfixed kernel has no way to reach the end
 * of the first one -- but more than one is worth having, because a fix that
 * merely moved the fault to the second iteration would otherwise read as a
 * pass.
 */
#define AST_PROBE_ROUNDS	20

static int		ast_probe_event;
static volatile int	ast_probe_armed;
static volatile int	ast_probe_rounds;
static volatile int	ast_probe_window_done;
static volatile int	ast_probe_slot = -1;

/* #1122: what the windows of both kinds held, AT_WAIT with a wait asserted. */
#define	AT_WAIT		0
#define	AT_ZERO		1

static struct {
	int	met;		/* an interrupt came and went inside */
	int	taken;		/* and AST_APC was gone at the end */
	int	cleared;	/* AT_WAIT: the wait was, and nothing asked */
} ast_probe_held[2];

/* Spin for `cycles', interrupts on, and note what came of AST_APC. */
static void
ast_probe_window(int at, int cpu, uint64_t cycles)
{
	uint64_t	came = clock_event_interrupts(cpu), t0 = rdtsc();

	while (rdtsc() - t0 < cycles)
		cpu_pause();
	if (at == AT_WAIT &&
	    current_thread()->wait_event != (event_t) &ast_probe_event)
		ast_probe_held[at].cleared++;
	else if ((current_thread()->ast & AST_APC) == 0)
		ast_probe_held[at].taken++;
	else if (clock_event_interrupts(cpu) != came)
		ast_probe_held[at].met++;
}

static void
ast_probe_body(void)
{
	uint64_t	window = tsc_hz() / 40;		/* 25 ms: two ticks */
	int		cpu = current_processor()->slot_num;	/* its own */

	ast_probe_slot = cpu;

	for (;;) {
		spl_t		s;

		s = splsched();
		thread_ast_set(current_thread(), AST_APC);
		ast_propagate(current_thread(), cpu);
		splx(s);
		ast_probe_window(AT_ZERO, cpu, window);

		/*
		 * ⚠️ Both halves under splsched, because that is what the AST
		 * macros in <kern/ast.h> assume and what assert_wait() runs at.
		 * Between them the thread is in the state thread_hold() would
		 * have left it in.
		 *
		 * ast_propagate() and not thread_ast_set() alone: the bit lives
		 * on the thread, and the trap return reads need_ast[] for
		 * this processor.  <kern/ast.h> says so at the definition --
		 * "if thread is the current thread, thread_ast_set should be
		 * followed by ast_propagate()" -- and without it this test
		 * would arm nothing and pass on a kernel that has the bug.
		 */
		s = splsched();
		assert_wait((event_t) &ast_probe_event, TRUE);
		thread_ast_set(current_thread(), AST_APC);
		ast_propagate(current_thread(), cpu_number());
		splx(s);

		ast_probe_armed++;

		/*
		 * Interrupts on, so the tick lands inside the window -- and
		 * NOBODY touching the event while it does.
		 *
		 * ⚠️ This is where the first version of this test was vacuous,
		 * and it passed on the unfixed kernel because of it.  The
		 * driver below used to call thread_wakeup() in a tight loop, so
		 * the wait was cleared within microseconds of being asserted
		 * and the AST arrived at a thread with nothing outstanding:
		 * its ast=0, need_ast=0, wait_event=0 at the end of the window
		 * -- the APC had been taken and there had been nothing left for
		 * it to violate.  The handshake is what makes the window real.
		 */
		ast_probe_window(AT_WAIT, cpu, window);
		ast_probe_window_done++;

		thread_block();

		ast_probe_rounds++;
	}
}

static void kernel_ast_test_body(int me);

/*
 * The driver stays on the processor it chose from (#646).  It read
 * cpu_number() bare, on an unbound thread, and then counted on running
 * there; a move in between left `me' naming a processor it had left.
 */
void
kernel_ast_test(void)
{
	processor_t	was = current_thread()->bound_processor;

	kernel_ast_test_body(thread_bind_here());
	thread_bind(current_thread(), was);
}

static void
kernel_ast_test_body(int me)
{
	thread_t	th;
	processor_t	target = PROCESSOR_NULL;
	uint64_t	t0, second;

	/*
	 * 🔑 NOT ASKED, not WRONG (#563).  An uncalibrated TSC is a property of
	 * the machine this booted on -- qemu offers no invariant counter, and
	 * tsc_calibrate() can find no agreeing median in four attempts -- so
	 * there is no ruler here, and a test with no ruler has not failed, it
	 * has not been run.  The sentence below already said as much while
	 * printing the word the harness greps for.
	 */
	second = tsc_hz();
	if (second == 0) {
		printf("ast_test: NOT ASKED — no calibrated TSC on this "
		       "machine, so the window cannot be timed (#463, #318)\n");
		return;
	}

	/*
	 * A processor that is not this one: the driver below waits on the
	 * probe, and a driver and a probe sharing one processor would be
	 * measuring the scheduler's fairness rather than the AST path.
	 */
	for (int i = 0; i < NCPUS; i++) {
		if (i == me || !machine_slot[i].is_cpu || !machine_slot[i].running)
			continue;
		target = cpu_to_processor(i);
		break;
	}

	/*
	 * 🔑 NOT ASKED (#563).  This runs only when more than one processor was
	 * ASKED for -- cpu/startup.c gates it on `want > 1' -- so reaching here
	 * means either the machine has one and the flag was passed anyway, or
	 * the others were woken and never arrived.  The second is a real defect
	 * and it is not this test's to report: startup.c already prints
	 * "%u of %u processors reached the scheduler" in the word the harness
	 * greps for.  Saying WRONG here a second time adds a symptom, not a
	 * finding, and buries the one verdict that names the cause.
	 */
	if (target == PROCESSOR_NULL) {
		printf("ast_test: NOT ASKED — alone, no processor other than "
		       "this one is running (#463)\n");
		return;
	}

	if (thread_create_at(kernel_task, &th, ast_probe_body) != KERN_SUCCESS) {
		printf("ast_test: WRONG — could not create the probe thread "
		       "(#463)\n");
		return;
	}

	thread_swappable(th, FALSE);

	kernel_thread_start(th, BASEPRI_SYSTEM, target);

	printf("ast_test: arming AST_APC inside the assert_wait window on "
	       "processor %d, %d times — an unfixed kernel cannot finish the "
	       "first (#463)\n", target->slot_num, AST_PROBE_ROUNDS);

	/*
	 * Wake it each time round.  The probe parks in thread_block() at the
	 * end of every round and nothing else will release it.
	 *
	 * Bounded, because the OTHER face of this defect is not a panic but a
	 * machine that stops: a thread parked by special_handler() on
	 * &suspend_count after the wakeup for it has gone by.  A test that
	 * waited for ever would report that one as silence, which is the
	 * failure mode this project keeps having to fix in its own tools.
	 */
	t0 = rdtsc();
	while (ast_probe_rounds < AST_PROBE_ROUNDS) {
		/*
		 * ⚠️ Only once the probe says its window is over.  Waking it
		 * while the window is open clears the very wait the window
		 * exists to hold, which is how the first version of this test
		 * passed on a kernel that has the defect.
		 */
		if (ast_probe_window_done > ast_probe_rounds)
			thread_wakeup((event_t) &ast_probe_event);

		if (rdtsc() - t0 > second * 30) {
			printf("ast_test: WRONG — %d of %d rounds after thirty "
			       "seconds, armed %d times: the probe is wedged, "
			       "which is this defect's quiet face (#463)\n",
			       ast_probe_rounds, AST_PROBE_ROUNDS,
			       ast_probe_armed);
			return;
		}
		cpu_pause();
	}

	if (ast_probe_slot != target->slot_num) {
		printf("ast_test: WRONG — the probe ran on processor %d and was "
		       "bound to %d, so it was not where the test put it "
		       "(#463)\n", ast_probe_slot, target->slot_num);
		return;
	}

	if (ast_probe_held[AT_WAIT].cleared != 0)
		printf("ast_test: WRONG — in %d of %d rounds the wait was over "
		       "before its window was: something woke the probe, and "
		       "they asked nothing (#463)\n",
		       ast_probe_held[AT_WAIT].cleared, AST_PROBE_ROUNDS);
	else if (ast_probe_held[AT_WAIT].taken + ast_probe_held[AT_ZERO].taken)
		printf("ast_test: WRONG — a return to ring 0 took AST_APC, "
		       "which is work for the way back to ring 3: in %d of %d "
		       "windows with a wait outstanding, and in %d at "
		       "preemption level zero (#463)\n",
		       ast_probe_held[AT_WAIT].taken,
		       AST_PROBE_ROUNDS, ast_probe_held[AT_ZERO].taken);
	else if (ast_probe_held[AT_WAIT].met == 0 ||
		 ast_probe_held[AT_ZERO].met == 0)
		printf("ast_test: NOT ASKED — no interrupt of processor %d's "
		       "timer came in any of the %d windows %s (#463, #1122)\n",
		       ast_probe_slot, AST_PROBE_ROUNDS,
		       ast_probe_held[AT_WAIT].met == 0 ?
		       "with a wait outstanding" : "at preemption level zero");
	else
		printf("ast_test: PASS — AST_APC was still pending after an "
		       "interrupt's return to ring 0 on processor %d in %d of "
		       "%d windows with a wait outstanding, and in %d at "
		       "preemption level zero (#463)\n", ast_probe_slot,
		       ast_probe_held[AT_WAIT].met, AST_PROBE_ROUNDS,
		       ast_probe_held[AT_ZERO].met);
}
