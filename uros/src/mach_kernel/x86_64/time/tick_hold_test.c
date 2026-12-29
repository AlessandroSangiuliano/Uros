/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 *
 * tick_hold: the kept time goes on through a tick held back (#318, #717,
 * #1026).
 *
 * The kept time, the time of day that utime_get() gives, was advanced by one
 * tick at every tick of the master processor.  A tick held back -- at SPLHI,
 * with interrupts off, or on a virtual processor its host does not run -- comes
 * once when the hold ends: every backend is one-shot, fires once during the
 * hold, and is armed again from the moment the handler runs (#717).  The
 * ticks the hold spanned were lost to it for good.  #318 set it from the
 * timebase at each tick, and it was a tick behind at most, and all of the hold
 * for as long as the hold was; since #1026 it is read from the timebase when it
 * is asked for, and owes the tick nothing.
 *
 * This holds the master for TH_MS, five ticks and a half, at SPLHI and then
 * with interrupts off, and reads the kept time before the hold and at its end,
 * still held: it must have moved by what the TSC did.  Kept by the tick,
 * however the tick sets it, it has not moved.  And so for timeout_ticks, the
 * ticks since boot, which the master's tick counted (#1026).
 *
 * And a timeout due inside each hold, TH_DUE_MS in, must fire when the hold
 * ends, within a tick and a millisecond of it (#717): the timeouts are
 * deadlines on the timebase since #1025, and the interrupt the hold held back
 * runs the master's callout queue at the time it is.  Counted in ticks, as
 * they were, they lost the hold's ticks as the kept time did, and a timeout
 * due inside the hold fired as many ticks after it.
 *
 * Every development boot, from machine_processors_ready(), at one processor as
 * at more: it was the master's tick that kept the time.  NOT ASKED where the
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
#define	TH_WAIT_MS	200		/* the longest wait for the timeout */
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
 * The kept time, in microseconds, and the ticks since boot, with the TSC on
 * both sides of the reading.
 */
struct th_reading {
	uint64_t	before, kept, after;
	natural_t	ticks;
};

static void
th_read(struct th_reading *r)
{
	time_value_t	t;

	r->before = rdtsc_ordered();
	utime_get(&t);
	r->ticks = timeout_ticks;
	r->after = rdtsc_ordered();
	r->kept = th_usec(&t);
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
	struct th_reading	r0, r1;
	uint64_t	kept, least, most, slack, allowed, c_end, w, late;
	unsigned	ticks;
	spl_t		s = 0;

	/* #717: a timeout due TH_DUE_MS into the hold, on the master's queue. */
	callout_init(&th_co);
	th_fired = 0;
	(void) callout_reset_on(&th_co, machine_callout_now() +
				(uint64_t) TH_DUE_MS * 1000000ULL, 0, th_fire,
				(void *) 0, master_cpu, C_ABSOLUTE | C_DIRECT_EXEC);
	if (intr_off)
		percpu_intr_disable();
	else
		s = splhigh();
	th_read(&r0);
	th_spin(rate, TH_MS);
	th_read(&r1);
	c_end = r1.after;
	if (intr_off)
		percpu_intr_enable();
	else
		splx(s);

	/*
	 * #717: the timeout first, on a line of its own (#802), and drained if it
	 * did not fire, so that the next hold puts it on no queue it is still on.
	 */
	w = rdtsc_ordered();
	while (!th_fired && (rdtsc_ordered() - w) / (rate / 1000) < TH_WAIT_MS)
		cpu_pause();
	allowed = (uint64_t) tick + 1000;
	if (!th_fired) {
		(void) callout_drain(&th_co);
		printf("tick_hold: the master held %s: a timeout due %u ms into "
		       "the hold had not fired %u ms after it -- WRONG (#717)\n",
		       how, TH_DUE_MS, TH_WAIT_MS);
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
	/*
	 * The TSC went at least from after the first reading to before the
	 * second, and at most from before the one to after the other.  Beside
	 * that, two parts in a thousand: an adjtime() slew under way is one in
	 * two, the source's rate against the TSC's less than another.
	 */
	kept = r1.kept - r0.kept;
	least = (r1.before - r0.after) / (rate / 1000000);
	most = (r1.after - r0.before) / (rate / 1000000);
	slack = 2 + most / 500;
	printf("tick_hold: the master held %s for %u ms: the kept time moved "
	       "%llu us while it was held, the TSC %llu to %llu%s (#318, #717, "
	       "#1026)\n", how, TH_MS, (unsigned long long) kept,
	       (unsigned long long) least, (unsigned long long) most,
	       kept + slack >= least && kept <= most + slack ? ""
	       : " -- WRONG, it is the tick that keeps it");
	ticks = (unsigned) (r1.ticks - r0.ticks);
	printf("tick_hold: the master held %s for %u ms: %u tick(s) since boot "
	       "more at its end, of %d us each%s (#1026)\n", how, TH_MS, ticks,
	       tick, ticks >= (unsigned) (least / (unsigned) tick) &&
	       ticks <= (unsigned) (most / (unsigned) tick) + 1 ? ""
	       : " -- WRONG, it is the master's tick that counts them");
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
	thread_block();	/* runs next on the master */
	th_one(0, rate);
	th_one(1, rate);
	thread_bind(current_thread(), PROCESSOR_NULL);
}
