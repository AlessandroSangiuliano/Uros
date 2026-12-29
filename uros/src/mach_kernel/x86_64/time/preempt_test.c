/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to
 * deal in the Software without restriction, including without limitation the
 * rights to use, copy, modify, merge, publish, distribute, sublicense, and/or
 * sell copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.
 */

/*
 * preempt_test.c — is a thread that never yields actually taken away? (#459)
 *
 * The clock exists and ticks at the right rate; that has been measured.  It
 * does not follow that anything is preempted: hertz_tick() decrementing a
 * quantum and raising an AST is one thing, the AST turning into a context
 * switch is another, and between them sit ast_check() and ast_taken() -- the
 * empty versions #453 wrote, which are correct for a kernel that never
 * preempts and wrong the moment it does.
 *
 * So this demonstrates it rather than asserting it, which is what #459 asks
 * for: two threads that never yield, a counter each, and a third that has to
 * get the processor back in order to report.
 *
 * WHY ALL THREE ARE BOUND TO ONE PROCESSOR.  On four processors the two
 * counters would both advance without anything ever being preempted -- they
 * would simply be running side by side, and the test would pass on a kernel
 * with no clock at all.  Bound to one, the only way both counters can move is
 * if the processor was taken from one and given to the other.
 *
 * AND WHY THE REPORTER IS ALSO A THREAD THAT NEVER SLEEPS.  If it blocked on
 * a timer it would prove that timeouts work, not that preemption does: the
 * scheduler would have handed the processor over voluntarily.  It spins on
 * the TSC, so the only way it ever prints is by being scheduled against two
 * peers that are not giving anything up.
 *
 * ⚠️ THE FAILURE IS SILENCE, AND THAT IS DELIBERATE.  Without preemption the
 * first thread scheduled runs forever and nothing is printed at all -- the
 * harness times out and the run fails.  A test that could only report success
 * would be no test; this one cannot report anything unless the property holds.
 * On a machine with one processor the first is the reporter, which says that
 * the others never ran.
 */

#include <x86_64/time/clock_event.h>
#include <x86_64/time/preempt_test.h>
#include <x86_64/time/tsc.h>
#include <time/rulers.h>		/* #723: a bound without the TSC's rate */
#include <x86_64/cpu/regs.h>
#include <x86_64/cpu/spl.h>
#include <kern/misc_protos.h>
#include <kern/thread.h>
#include <kern/sched_prim.h>
#include <kern/sched.h>			/* #723: min_quantum */
#include <kern/processor.h>
#include <kern/task.h>
#include <kern/thread_swap.h>
#include <kern/cpu_data.h>		/* #461: get_preemption_level */
#include <kern/cpu_number.h>
#include <mach/machine.h>		/* #461: machine_slot[] */
#include <mach/machine/vm_types.h>

/*
 * volatile because the whole point is that another thread reads them while
 * these loops run.  Without it the compiler is entitled to keep a counter in
 * a register for the life of the loop -- and the reporter would read zero
 * from a thread that had run billions of times, which reads exactly like a
 * thread that never ran.
 */
static volatile unsigned long	preempt_count_a;
static volatile unsigned long	preempt_count_b;
static volatile int		preempt_done;

/*
 * Whether the three are running on a processor other than this one, and
 * whether they have finished (#461).
 *
 * When they are, the reporter must NOT end the run: it is on an application
 * processor, and stopping that one would leave the boot processor waiting for
 * a verdict from a processor that has halted.  It raises `preempt_reported'
 * instead and the waiter ends the run, which also puts the machine's own
 * stop-everybody path under the one boot that has a reason to use it.
 */
static volatile int		preempt_remote;
static volatile int		preempt_reported;

/*
 * Where each of the three actually ran, and where they were asked to (#461).
 *
 * ⚠️ RECORDED AND CHECKED, because the binding failed silently once and the
 * result read as a pass.  The claim this test makes is "one processor, three
 * threads, none yielding", and it is only a claim about preemption while the
 * first three words are true: two counters advancing on two processors is two
 * threads running side by side, which a kernel with no clock at all would
 * produce.  A test whose precondition is a comment is a test that will one day
 * measure something else and say the same thing.
 */
static volatile int		preempt_slot_a = -1;
static volatile int		preempt_slot_b = -1;
static volatile int		preempt_slot_r = -1;
static volatile int		preempt_slot_want = -1;
static volatile int		preempt_probes;

/*
 * Who had the processor last, and how many times each of the three took it
 * back (#723).
 *
 * A thread that finds the processor last held by another has just been given
 * it, so the arrivals are the hand-overs -- the thing this test exists to
 * show, which its PASS line used to state without counting: "100 times a
 * second", the tick rate.  The scheduler hands a bound thread's processor
 * over once a quantum, min_quantum ticks, ten times a second at 100 Hz.
 *
 * Each thread counts only its own arrivals, so no count has two writers; and
 * the three only ever run one at a time.
 */
#define	PREEMPT_WINDOW	2	/* seconds the hand-overs are counted for */

#define	PREEMPT_A	0
#define	PREEMPT_B	1
#define	PREEMPT_R	2
static volatile int		preempt_owner = -1;
static volatile unsigned long	preempt_turns[3];

static __inline__ void
preempt_arrive(int me)
{
	if (preempt_owner != me) {
		preempt_owner = me;
		preempt_turns[me]++;
	}
}

static unsigned long
preempt_turns_all(void)
{
	return preempt_turns[PREEMPT_A] + preempt_turns[PREEMPT_B] +
	    preempt_turns[PREEMPT_R];
}

/*
 * A kernel thread that is bound BEFORE it can run (#461).
 *
 * ⚠️ kernel_thread() followed by thread_bind() does not do this, and the
 * difference is the whole validity of the test.  kernel_thread() sets TH_RUN
 * and calls thread_setrun() itself, so by the time it returns the thread is on
 * a run queue and any idle processor may already have taken it; the bind that
 * follows arrives after the race it was meant to prevent.
 *
 * That is not a subtle failure and it was not caught by reading.  The first
 * four-processor run of this test asked for three threads on processor 1 and
 * printed its verdict from processor 3 -- and a verdict about "one processor,
 * three threads" produced by threads that were on three processors is not a
 * weaker claim, it is a different one.  Two counters advancing means the
 * processor changed hands only if there was one processor to change.
 *
 * (The historical code knew: kern/thread.c bound inside kernel_thread() under
 * PARAGON860, for exactly this reason.)
 *
 * kernel_thread_start() binds it under the lock that puts it on a queue, and
 * is what kernel_thread() starts its own with (#1073).
 */
static thread_t
preempt_thread_bound(void (*fn)(void), processor_t target)
{
	thread_t	th;

	if (thread_create_at(kernel_task, &th, fn) != KERN_SUCCESS)
		return THREAD_NULL;

	thread_swappable(th, FALSE);

	kernel_thread_start(th, BASEPRI_SYSTEM, target);

	return th;
}

static void
preempt_worker_a(void)
{
	/*
	 * One line each, on entry.  The question when nothing is printed is
	 * WHICH of the three threads ever started, and a counter cannot answer
	 * it -- a thread that never runs and a thread that runs without being
	 * observed produce the same silence.
	 */
	/*
	 * The interrupt flag, reported because it is the property this thread
	 * depends on and the one that was wrong: a thread resumed on a fresh
	 * stack used to arrive here with IF clear, run forever, and take the
	 * clock down with it.
	 */
	{
		uint64_t fl;
		int lvl;

		__asm__ __volatile__("pushfq; popq %0" : "=r"(fl));
		/*
		 * Read BEFORE the printf, which raises the level itself: asked
		 * afterwards it would answer about printf and not about this
		 * thread (#461).
		 *
		 * Reported because a level that never returns to zero is
		 * indistinguishable from a clock that never fires -- both leave
		 * a thread running forever -- and the counter is new enough
		 * that "which of the two" is the first question.
		 */
		lvl = get_preemption_level();
		preempt_slot_a = current_processor()->slot_num;
		printf("preempt_test: worker a running on processor %d "
		       "(IF=%d, preemption level %d)\n", preempt_slot_a,
		       (int)((fl >> 9) & 1), lvl);
	}
	/*
	 * The level again, a few times, while this thread runs (#461).
	 *
	 * Read once at entry it says the thread started clean; it cannot say
	 * whether the counter DRIFTS.  An unbalanced pair anywhere in the
	 * kernel would walk it away from zero -- and since it is unsigned, one
	 * decrement too many wraps it to something enormous, at which point
	 * every trap return refuses to preempt and this loop runs forever.
	 * That failure and "the clock never fired" look identical from outside,
	 * which is why the counter is sampled rather than assumed.
	 */
	while (!preempt_done) {
		preempt_arrive(PREEMPT_A);
		if ((preempt_count_a & 0xFFFFFFF) == 0 && preempt_probes < 4) {
			preempt_probes++;
			printf("preempt_test: worker a still here, preemption "
			       "level %d after %lu turns\n",
			       get_preemption_level(), preempt_count_a);
		}
		preempt_count_a++;
	}
	/* Nothing to tidy: the reporter ends the run, and a worker that
	 * outlives it would only be racing the halt. */
	for (;;)
		cpu_pause();
}

static void
preempt_worker_b(void)
{
	preempt_slot_b = current_processor()->slot_num;
	printf("preempt_test: worker b running on processor %d\n",
	       preempt_slot_b);
	while (!preempt_done) {
		preempt_arrive(PREEMPT_B);
		preempt_count_b++;
	}
	for (;;)
		cpu_pause();
}

/*
 * End the run here -- but only when "here" is the boot processor.
 *
 * This boot exists to answer one question and it has been answered, or has
 * been declined; going on into bootstrap_create would end it in the #422
 * panic and bury the verdict under a backtrace.  On an application processor
 * the same halt would strand the boot processor waiting for a verdict from a
 * processor that has stopped, so it hands the ending back (#461).
 */
static void
preempt_end(void)
{
	if (preempt_remote) {
		preempt_reported = 1;
		for (;;)
			cpu_pause();
	}

	/*
	 * #779: through halt_all_cpus(), as the ending of #461 is.  It is the
	 * stop that says the console's final copy (#702); a bare hlt here
	 * left the one-processor boot -- the only one whose reporter is the
	 * boot processor -- as the one ending without it.
	 */
	printf("preempt_test: halting the machine — this boot was the test "
	       "(#459)\n");
	halt_all_cpus(FALSE);
	/*NOTREACHED*/
}

static void
preempt_reporter(void)
{
	uint64_t	t0, deadline;
	unsigned long	a, b, turns0, ticks0, turns, ticks, promised;

	/*
	 * Two seconds, measured against the TSC.  Long enough for about twenty
	 * hand-overs at 100 Hz, one a quantum (#723), so a single unlucky
	 * handover cannot be mistaken for the mechanism working.
	 *
	 * It was one second until #1195.  A thread that computes is a level
	 * worse than its peers after some 26 ticks since then, and gives way
	 * however much of its quantum is left: a quantum four times too long
	 * gave 3 hand-overs a second where it had given 2, and in a second that
	 * had only 74 ticks 3 passed for half of the 7 promised.
	 */
	preempt_slot_r = current_processor()->slot_num;
	printf("preempt_test: reporter running on processor %d\n",
	       preempt_slot_r);
	t0 = rdtsc();
	deadline = PREEMPT_WINDOW * tsc_hz();
	if (deadline == 0) {
		/*
		 * #586: a run that cannot be timed is NOT ASKED (#563), in the
		 * word the harness counts -- and it still has to END.  This used
		 * to return: the boot processor then waited for a report that
		 * never came, with no TSC to bound the wait.
		 */
		printf("preempt_test: NOT ASKED — no calibrated TSC, so the run "
		       "cannot be timed (#586, #318)\n");
		preempt_done = 1;
		preempt_end();
	}

	/*
	 * The window's hand-overs, and the ticks this processor took in it
	 * (#723).  The reporter holds the processor as the window opens, so its
	 * own arrival is counted before the window and not in it.
	 */
	preempt_arrive(PREEMPT_R);
	turns0 = preempt_turns_all();
	ticks0 = clock_event_ticks(preempt_slot_r);
	while (rdtsc() - t0 < deadline) {
		preempt_arrive(PREEMPT_R);
		cpu_pause();
	}
	turns = preempt_turns_all() - turns0;
	ticks = clock_event_ticks(preempt_slot_r) - ticks0;

	a = preempt_count_a;
	b = preempt_count_b;
	preempt_done = 1;

	printf("preempt_test: one processor, three threads, none yielding — "
	       "a=%lu b=%lu reporter ran\n", a, b);

	/*
	 * The verdict is about BOTH counters, not their sizes.  They will not
	 * be equal and are not expected to be: they start at different
	 * moments and the reporter steals time from both.  What matters is
	 * that neither is zero, because a zero means that thread never had
	 * the processor at all.
	 */
	if (a == 0 || b == 0)
		panic("preempt_test: a thread bound to this processor never "
		      "ran (a=%lu b=%lu) — the quantum is not being taken "
		      "away (#459)", a, b);

	/*
	 * And the precondition, checked last because it is checked against
	 * where the threads REALLY ran rather than where they were sent.
	 */
	if (preempt_slot_a != preempt_slot_want ||
	    preempt_slot_b != preempt_slot_want ||
	    preempt_slot_r != preempt_slot_want)
		panic("preempt_test: the three threads were meant to share "
		      "processor %d and ran on %d, %d and %d — they were not "
		      "confined, so two counters advancing says nothing about "
		      "preemption (#461)", preempt_slot_want,
		      preempt_slot_a, preempt_slot_b, preempt_slot_r);

	/*
	 * 🔑 AND HOW OFTEN, AGAINST WHAT THE SCHEDULER PROMISES (#723).  A bound
	 * thread is given min_quantum ticks (thread_select()), spends them a
	 * tick at a time (kern/priority.c), and at the end hands the processor
	 * to a peer of its priority: over `ticks' ticks, about
	 * ticks / min_quantum hand-overs.
	 *
	 * Judged against the ticks this processor took in the window, not
	 * against the second the TSC measured: a tick held back (#717) is a
	 * quantum stretched, not a promise broken.  From half the promise to
	 * twice it, and two more for where the window cuts a quantum.  A
	 * hand-over at every tick, or one every fourth quantum, is well outside.
	 * Half of an odd promise is not rounded down: 3 of 7 is less (#1195).
	 */
	promised = min_quantum > 0 ? ticks / (unsigned long) min_quantum : 0;
	if (2 * turns < promised || turns > 2 * promised + 2)
		printf("preempt_test: WRONG — processor %d changed hands %lu "
		       "times in %lu ticks, where a quantum of %d ticks "
		       "promises about %lu (#723)\n", preempt_slot_r, turns,
		       ticks, min_quantum, promised);
	else
		printf("preempt_test: PASS — processor %d was taken from a "
		       "running thread and given to another %lu times in %lu "
		       "ticks, where a quantum of %d ticks promises about %lu "
		       "(#723)\n", preempt_slot_r, turns, ticks, min_quantum,
		       promised);

	preempt_end();
}

/*
 * The reporter of the uniprocessor form, which makes the two it shares the
 * processor with.
 *
 * It has the processor first.  On a kernel that takes it from nobody it runs
 * to its end, and says that neither of the others ever ran.
 */
static void
preempt_reporter_here(void)
{
	processor_t	here = current_processor();

	/*
	 * All three on this processor, so that two counters advancing can
	 * only mean the processor changed hands.
	 */
	if (preempt_thread_bound(preempt_worker_a, here) == THREAD_NULL ||
	    preempt_thread_bound(preempt_worker_b, here) == THREAD_NULL)
		panic("preempt_test: could not create the test threads");

	preempt_reporter();
}

/*
 * The three on this processor, on a machine that has no other.
 *
 * Called by the first thread, where a machine with more processors has the
 * form below (#1212).  Until then load_context() called it, in place of
 * starting that thread, which went on to bootstrap_create() and panicked there
 * (#422) in less time than the test needs.  But a thread's making asks for
 * mutexes, its task's among them, and load_context() has no thread to put to
 * sleep on one: it runs at a raised preemption level.
 *
 * The first thread starts the reporter alone.  It is of a worse priority than
 * the three, and a worker it had started would have had the processor for
 * good, before the next was made.
 */
void
preempt_test_run(void)
{
	processor_t	here = master_processor;	/* there is no other */

	printf("preempt_test: starting — three threads bound to processor %d, "
	       "clock %s at %u Hz\n",
	       here->slot_num, clock_event_name(), clock_event_hz());

	preempt_slot_want = here->slot_num;

	if (preempt_thread_bound(preempt_reporter_here, here) == THREAD_NULL)
		panic("preempt_test: could not create the test threads");

	/* The reporter ends the run (preempt_end()), and nothing wakes this. */
	for (;;) {
		assert_wait((event_t) &preempt_slot_want, FALSE);
		thread_block();
	}
}

/*
 * The same three threads, on an application processor, watched from here
 * (#461).
 *
 * WHY THIS IS THE STRONGER TEST.  The uniprocessor form above shows that a
 * clock takes a processor away from a thread that will not give it up.  It
 * shows it on the processor the firmware started, which is the one processor
 * whose clock, quantum accounting and AST delivery had already run.  Every one
 * of those is per-processor state, and an application processor reaches all of
 * it through code that -- until this issue -- had never executed there.
 *
 * ⚠️ And the boot processor deliberately does nothing but wait.  If it went on
 * into bootstrap_create() it would panic there (#422) and, since #461, that
 * panic now stops every other processor -- including the three under test,
 * mid-measurement.  Waiting is not idleness here; it is the test.
 */
static void preempt_test_run_remote_body(int me);

/*
 * The driver stays on the processor it chose from (#646).  It read
 * cpu_number() bare, on an unbound thread, and then counted on running
 * there; a move in between left `me' naming a processor it had left.
 *
 * 🔑 AND IT CHOOSES FROM THE BOOT PROCESSOR (#723).  It is
 * start_kernel_threads(), unbound, and #646 bound it wherever it stood -- on
 * processor 1 at times.  The test never chooses the boot processor nor the
 * one the driver stands on, so at two processors the driver standing on
 * processor 1 left nothing to choose, and a healthy machine said NOT ASKED.
 * Moved to the boot processor first, it leaves every application processor
 * to choose from.
 */
void
preempt_test_run_remote(void)
{
	processor_t	was = current_thread()->bound_processor;
	int		me;

	thread_bind(current_thread(), master_processor);
	thread_block();	/* runs next where it is bound */
	me = cpu_number();			/* bound: it stays */
	if (me != master_cpu)
		printf("preempt_test: WRONG — the driver was bound to the boot "
		       "processor %d and runs on %d, so the processor it "
		       "chooses may be the one it stands on (#723)\n",
		       master_cpu, me);
	preempt_test_run_remote_body(me);
	thread_bind(current_thread(), was);
}

/*
 * A ruler to bound a wait on when the TSC has no rate (#723): the HPET, else
 * the PM timer -- read, never programmed, at a rate known without measuring
 * (#508), and counting whether or not the TSC calibrated.  One the vote did
 * not set aside first.  The 8254 is left out: it is a ruler only while
 * rulers_start() runs it.
 */
static struct kernel_ruler *
preempt_ruler(void)
{
	static const unsigned	ids[] = { RULER_HPET, RULER_PM };
	struct kernel_ruler	*k, *any = NULL;
	unsigned		i;

	for (i = 0; i < sizeof ids / sizeof ids[0]; i++) {
		k = rulers_get(ids[i]);
		if (k == NULL || !k->present)
			continue;
		if (!k->dissents)
			return k;
		if (any == NULL)
			any = k;
	}
	return any;
}

static void
preempt_test_run_remote_body(int me)
{
	thread_t		a, b, r;
	processor_t		target = PROCESSOR_NULL;
	uint64_t		t0, limit;
	struct kernel_ruler	*ruler;
	uint64_t		ruler_limit = 0, ruler_last = 0, ruler_gone = 0;
	int			i;

	/*
	 * The first processor that is neither this one nor the one the
	 * firmware started.  By slot rather than by position, because the slots
	 * are sparse: firmware does not promise consecutive APIC identifiers
	 * and this kernel indexes by them.
	 *
	 * ⚠️ master_cpu is excluded deliberately, and not because running there
	 * would be wrong.  When the driver could stand on an application
	 * processor, the "first processor that is not me" was observed to be
	 * processor 0.  That run proved something real, and it did not prove
	 * THIS: that a processor which has never in the history of this port run
	 * a thread can be given one and have it taken away again.  The driver
	 * now stands on the boot processor (#723), so `me' and master_cpu are
	 * one processor; both are named, because a driver that did not get there
	 * must still not choose the processor it stands on.
	 */
	for (i = 0; i < NCPUS; i++) {
		if (i == me || i == master_cpu)
			continue;
		if (!machine_slot[i].is_cpu || !machine_slot[i].running)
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
		printf("preempt_test: NOT ASKED — alone, this machine has no "
		       "application processor other than the boot processor "
		       "running (#461)\n");
		return;
	}

	printf("preempt_test: starting — three threads bound to processor %d, "
	       "watched from processor %d, clock %s at %u Hz\n",
	       target->slot_num, me, clock_event_name(), clock_event_hz());

	preempt_remote = 1;

	preempt_slot_want = target->slot_num;

	a = preempt_thread_bound(preempt_worker_a, target);
	b = preempt_thread_bound(preempt_worker_b, target);
	r = preempt_thread_bound(preempt_reporter, target);

	if (a == THREAD_NULL || b == THREAD_NULL || r == THREAD_NULL)
		panic("preempt_test: could not create the test threads");

	/*
	 * All three become runnable on a processor that is sitting in its idle
	 * thread, and the scheduler dispatching them to it is part of what is
	 * being tested.
	 */

	/*
	 * Ten seconds of this processor's TSC, against a test that needs two.
	 * Bounded because the failure this exists to catch is silence, and
	 * waiting forever for a verdict turns a failed test into a hung boot --
	 * which says strictly less.
	 *
	 * 🔑 AND WITHOUT THE TSC'S RATE, TEN SECONDS ON A RULER (#723).  The
	 * reporter then declines and ends the run -- if it ever runs, and a
	 * processor whose bound work never arrives is the very thing this waits
	 * to catch.  So the bound cannot rest on the reporter either.
	 */
	t0 = rdtsc();
	limit = tsc_hz() * 10;
	ruler = limit == 0 ? preempt_ruler() : NULL;
	if (ruler != NULL) {
		ruler_limit = ruler->r.hz * 10;
		ruler_last = ruler->r.read();
	} else if (limit == 0)
		printf("preempt_test: no calibrated TSC and no ruler, so the "
		       "wait for processor %d has no bound (#723)\n",
		       target->slot_num);

	while (!preempt_reported) {
		if (ruler != NULL) {
			uint64_t	now = ruler->r.read();

			/* Added up a read apart, so no difference nears a wrap. */
			ruler_gone += (now - ruler_last) & ruler->r.mask;
			ruler_last = now;
		}
		if ((limit != 0 && rdtsc() - t0 > limit) ||
		    (ruler != NULL && ruler_gone > ruler_limit)) {
			printf("preempt_test: WRONG — processor %d never "
			       "reported in ten seconds of the %s.  It "
			       "reached the scheduler and runs an idle thread, "
			       "but work bound to it either never arrives or "
			       "never yields (#461)\n", target->slot_num,
			       ruler != NULL ? ruler->name : "TSC");
			break;
		}
		clock_event_drain_reports();
		cpu_pause();
	}

	/*
	 * The run is over either way, and ending it through halt_all_cpus() is
	 * deliberate: it is the one path on this machine that stops every
	 * processor, it has never been called by anything, and this is the only
	 * boot with three processors running and a reason to stop them.
	 */
	printf("preempt_test: halting the machine — this boot was the test "
	       "(#461)\n");
	halt_all_cpus(FALSE);
	/*NOTREACHED*/
}
