/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 *
 * tick_hold: the kept time holds through a tick held back (#318, #717).
 *
 * `time', the kept time, is set from the timebase at every tick of the master
 * processor (kern/posixtime.c's utime_tick(), machine_timebase_tick()), where
 * it was advanced by one tick a tick.  A tick held back -- at SPLHI, with
 * interrupts off, or on a virtual processor its host does not run -- comes
 * once when the hold ends: every backend is one-shot, fires once during the
 * hold, and is armed again from the moment the handler runs (#717).  The
 * ticks the hold spanned were lost to `time' for good.
 *
 * This holds the master for TH_MS, five ticks and a half, at SPLHI and then
 * with interrupts off, each from one edge of `time' -- the moment a tick
 * changed it -- to the first edge after the hold, and asks that `time' moved
 * by what the TSC did, within a tick and a millisecond.  Counted a tick a
 * tick, it moves by the one tick the hold gave back.
 *
 * And a timeout due inside each hold, TH_DUE_MS in, must fire when the hold
 * ends, within a tick and a millisecond of it (#717): the timeouts are
 * deadlines on the timebase since #1025, and the interrupt the hold held back
 * runs the master's callout queue at the time it is.  Counted in ticks, as
 * they were, they lost the hold's ticks as the kept time did, and a timeout
 * due inside the hold fired as many ticks after it.
 *
 * Every development boot, from machine_processors_ready(), at one processor as
 * at more: it is the master's tick that keeps the time.  NOT ASKED where the
 * timebase reads the tick, which a hold stops as it stops the kept time -- the
 * tick is what a machine with no counter to read has -- or where the TSC has
 * no rate to time the hold by.
 */

#include <stdint.h>

#include <kern/callout.h>		/* #717: a timeout inside the hold */
#include <kern/cpu_number.h>		/* master_cpu */
#include <kern/misc_protos.h>		/* printf */
#include <kern/posixtime.h>		/* utime_get */
#include <kern/processor.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <kern/time_out.h>		/* tick: microseconds a tick */
#include <cpu/percpu.h>			/* percpu_intr_disable */
#include <cpu/regs.h>			/* cpu_pause */
#include <cpu/spl.h>			/* splhigh */
#include <time/tsc.h>
#include <time/timebase.h>
#include <time/tick_hold_test.h>

#define	TH_MS		55		/* the hold: five ticks and a half */
#define	TH_EDGE_MS	200		/* the longest wait for an edge */
#define	TH_DUE_MS	40		/* #717: the timeout's deadline, inside it */

static struct callout		th_co;
static volatile int		th_fired;
static volatile uint64_t	th_fired_tsc;

static void
th_fire(void *arg)
{
	(void) arg;
	th_fired_tsc = rdtsc_ordered();
	th_fired = 1;
}

static uint64_t
th_usec(const time_value_t *t)
{
	return (uint64_t) t->seconds * 1000000ULL + (uint64_t) t->microseconds;
}

/*
 * Spin until a tick changes `time', and say when by the TSC: 0 if none did
 * within TH_EDGE_MS.
 */
static int
th_edge(time_value_t *at, uint64_t *tsc, uint64_t rate)
{
	time_value_t	was, now;
	uint64_t	t0 = rdtsc_ordered();

	utime_get(&was);
	do {
		if ((rdtsc_ordered() - t0) / (rate / 1000) > TH_EDGE_MS)
			return 0;
		cpu_pause();
		utime_get(&now);
	} while (now.seconds == was.seconds &&
		 now.microseconds == was.microseconds);
	*tsc = rdtsc_ordered();
	*at = now;
	return 1;
}

static void
th_spin(uint64_t rate, unsigned ms)
{
	uint64_t	t0 = rdtsc_ordered();

	while ((rdtsc_ordered() - t0) / (rate / 1000) < ms)
		cpu_pause();
}

/* One hold: at SPLHI, or with interrupts off. */
static void
th_one(int intr_off, uint64_t rate)
{
	const char	*how = intr_off ? "with interrupts off" : "at SPLHI";
	time_value_t	t0, t1;
	uint64_t	c0, c1, kept, went, apart, allowed, c_end, w, late;
	spl_t		s = 0;

	if (!th_edge(&t0, &c0, rate)) {
		printf("tick_hold: the master held %s: NOT ASKED -- no tick "
		       "changed the kept time in %u ms (#318, #717)\n", how,
		       TH_EDGE_MS);
		return;
	}
	/* #717: a timeout due TH_DUE_MS into the hold, on the master's queue. */
	callout_init(&th_co);
	th_fired = 0;
	(void) callout_reset_on(&th_co, machine_callout_now() +
				(uint64_t) TH_DUE_MS * 1000000ULL, 0, th_fire,
				(void *) 0, master_cpu, C_ABSOLUTE | C_DIRECT_EXEC);
	if (intr_off) {
		percpu_intr_disable();
		th_spin(rate, TH_MS);
		c_end = rdtsc_ordered();
		percpu_intr_enable();
	} else {
		s = splhigh();
		th_spin(rate, TH_MS);
		c_end = rdtsc_ordered();
		splx(s);
	}

	/*
	 * #717: the timeout first, on a line of its own (#802), and drained if it
	 * did not fire, so that the next hold puts it on no queue it is still on.
	 */
	w = rdtsc_ordered();
	while (!th_fired && (rdtsc_ordered() - w) / (rate / 1000) < TH_EDGE_MS)
		cpu_pause();
	allowed = (uint64_t) tick + 1000;
	if (!th_fired) {
		(void) callout_drain(&th_co);
		printf("tick_hold: the master held %s: a timeout due %u ms into "
		       "the hold had not fired %u ms after it -- WRONG (#717)\n",
		       how, TH_DUE_MS, TH_EDGE_MS);
	} else if (th_fired_tsc < c_end) {
		printf("tick_hold: the master held %s: a timeout due %u ms into "
		       "the hold fired before it ended, on a master held -- "
		       "WRONG (#717)\n", how, TH_DUE_MS);
	} else {
		late = (th_fired_tsc - c_end) / (rate / 1000000);
		printf("tick_hold: the master held %s: a timeout due %u ms into "
		       "the hold fired %llu us after it ended%s (#717)\n", how,
		       TH_DUE_MS, (unsigned long long) late, late <= allowed ?
		       ", within a tick" : " -- WRONG, more than a tick: the "
		       "hold's ticks were lost to the timeouts");
	}
	if (!th_edge(&t1, &c1, rate)) {
		printf("tick_hold: the master held %s for %u ms: WRONG -- no "
		       "tick changed the kept time in %u ms after the hold "
		       "(#318, #717)\n", how, TH_MS, TH_EDGE_MS);
		return;
	}
	kept = th_usec(&t1) - th_usec(&t0);
	went = (c1 - c0) / (rate / 1000000);
	apart = kept > went ? kept - went : went - kept;
	allowed = (uint64_t) tick + 1000;
	printf("tick_hold: the master held %s for %u ms: the kept time moved "
	       "%llu us from a tick's edge to the first after the hold, the "
	       "TSC %llu us%s (#318, #717)\n", how, TH_MS,
	       (unsigned long long) kept, (unsigned long long) went,
	       apart <= allowed ? " -- within a tick"
	       : " -- WRONG, more than a tick apart: the hold's ticks were lost");
}

void
tick_hold_test(void)
{
	uint64_t	rate = tsc_hz();

	if (rate < 1000000) {
		printf("tick_hold: NOT ASKED -- the TSC has no rate to time the "
		       "hold by (#318, #717)\n");
		return;
	}
	if (!timebase_ready() || timebase_resolution_ns() >=
	    (uint64_t) tick * 1000ULL) {
		printf("tick_hold: NOT ASKED -- the timebase reads %s, which a "
		       "hold stops as it stops the kept time (#318, #717)\n",
		       timebase_source_name());
		return;
	}
	thread_bind(current_thread(), master_processor);
	thread_block((void (*)(void)) 0);	/* runs next on the master */
	th_one(0, rate);
	th_one(1, rate);
	thread_bind(current_thread(), PROCESSOR_NULL);
}
