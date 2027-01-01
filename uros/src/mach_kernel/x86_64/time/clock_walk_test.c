/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 *
 * clock_walk: the clocks, read from every processor, never step back (#318).
 *
 * A reader on each processor reads REALTIME_CLOCK and URMACH_MONOTONIC_CLOCK
 * in turn for CW_MS, each reading taken under one lock, so that the readings
 * of every processor are in one order -- the order the lock gave them -- and
 * one below the reading before it is a step back of the clock, not of the
 * test.  Each clock's steps back are counted, with the largest; and its steps
 * forward of more than a second, which no reading taken microseconds after
 * the one before can take -- a count that wrapped, where a floor turned its
 * step back into a leap and a pause.
 *
 * And each reader holds each clock to its own counter: from its first reading
 * to each later one, the clock may not have gone further than the TSC did,
 * nor less than the TSC did -- a reading that pairs one base with another's
 * count runs ahead, and a clock that has stopped, a count refused where it
 * should have been taken, falls behind.  From the first reading and not from
 * the one before: a clock stopped for a hundred milliseconds falls behind by
 * a microsecond between two readings a microsecond apart, which no slack can
 * tell from a rounding, and by the whole hundred milliseconds from the first
 * (12/12: 318-count32-taken-in-64-bits stopped the clocks half way through
 * the walk, and two consecutive readings told it once, where a reader under
 * TCG waited 3 ms between two).  The TSC is read on both sides of each
 * reading, so that what the counter did between two readings is bounded from
 * both sides, whatever held the reader in between; the slack is CW_SLACK_NS,
 * and two counts of the timebase's source more, two ticks where it is the tick:
 * one for the count a reading is behind, one for a count that comes late.
 *
 * What it is there to catch, of the clocks before #318's timebase:
 *   - the anchor stamped before the time moves: the master's tick stamps the
 *     TSC it interpolates from, then runs hertz_tick(), whose utime_tick()
 *     advances the kept time after timeout_tick(); a reading in between pairs
 *     the new anchor with the old time, and is up to a tick below the one
 *     before it;
 *   - a delta that wraps: rdtsc() - anchor taken unsigned, so that a counter a
 *     little behind the anchor -- another processor's, or a read taken before
 *     the anchor's load -- comes out as a whole tick, and the next reading is
 *     a tick below it.
 * The monotonic clock has the anchor and its time as one pair under a
 * sequence, and gives nothing below what it has given: it may pause, and must
 * not step back.
 *
 * And the time of day is walked while adjtime() holds it back (#1026), from
 * CW_SLEW_AT into the walk, so that the readers read across the beginning of
 * the slew, by CW_SLEW_US, more than a walk can do.  A slew made in steps, 5 us
 * at each of the master's ticks as it was, is a clock that steps back a hundred
 * times a second; and one that is not made at its rate has not moved the time
 * of day by what the time it lasted says, which a line of its own tells.  What
 * the walk held back is given back after it, by a slew the other way.
 *
 * Where the timebase reads a 32-bit count (timebase=hpet32), its wrap is put
 * in the middle of the walk (timebase_wrap_in()), and the line says the count
 * was seen to wrap: a 32-bit counter wraps every few minutes, and every
 * processor reads across it here.
 *
 * Every boot of a development kernel, from machine_processors_ready().  At one
 * processor the reader is this thread alone: a tick runs whole on the processor
 * that reads, and no reading lands inside another's, but what the time of day
 * does from one tick to the next is read there as well (#1026).
 */

#include <stdint.h>

#include <cpus.h>
#include <kern/clock.h>			/* struct clock_ops */
#include <kern/cpu_number.h>		/* master_cpu */
#include <kern/host.h>			/* realhost, for adjtime() */
#include <kern/lock.h>			/* hw_lock */
#include <kern/misc_protos.h>		/* printf */
#include <kern/processor.h>
#include <kern/sched_prim.h>
#include <kern/task.h>
#include <kern/thread.h>
#include <mach/mach_host_server.h>	/* host_adjust_time */
#include <mach/machine.h>		/* machine_slot[] */
#include <cpu/bound_thread.h>
#include <cpu/regs.h>			/* cpu_pause */
#include <time/tsc.h>
#include <time/timebase.h>
#include <time/clock_walk_test.h>

extern struct clock_ops	rtc_ops;		/* REALTIME_CLOCK */
extern struct clock_ops	urmach_mono_ops;	/* URMACH_MONOTONIC_CLOCK */

#define	CW_MS		300	/* how long the readers read */
#define	CW_SLEW_AT	100	/* #1026: and when in it adjtime() is asked */
#define	CW_SLEW_US	(-500000)	/* for this, in microseconds, */
#define	CW_SLEW_PER	2000		/* made at one of them in so many */
#define	CW_CLOCKS	2
/*
 * A step forward no reading can take: consecutive readings, one at a time
 * under the lock, are microseconds apart, and the whole walk lasts CW_MS.  A
 * count that wraps, where a floor keeps it from showing as a step back, shows
 * here: a reading years ahead, and every reading after it held there.
 */
#define	CW_JUMP_NS	1000000000ULL
/*
 * How far a clock may be from its reader's counter between two of the
 * reader's readings, either way.  A reading that pairs one base with another's
 * count runs ahead by up to the interval between the two bases, a tick when
 * the pair is taken again at every tick, where the floor only turns the step
 * back after it into a pause; a clock that stops falls behind by as long as it
 * stays stopped.  Less is a pause the floor made, or a rounding, and allowed.
 */
#define	CW_SLACK_NS	1000000ULL
static uint64_t		cw_slack;	/* CW_SLACK_NS and two counts of the source */

static hw_lock_data_t	cw_lock;
static uint64_t		cw_last[CW_CLOCKS];	/* under cw_lock */
static uint64_t		cw_back_max[CW_CLOCKS];
static uint32_t		cw_backs[CW_CLOCKS];
static uint64_t		cw_reads[CW_CLOCKS];
static uint32_t		cw_jumps[CW_CLOCKS];
static uint64_t		cw_jump_max[CW_CLOCKS];
static uint32_t		cw_aheads[CW_CLOCKS];
static uint32_t		cw_behinds[CW_CLOCKS];
static uint64_t		cw_apart_max[CW_CLOCKS];	/* ahead or behind */
static uint64_t		cw_first_clock[NCPUS][CW_CLOCKS];	/* each reader's first */
static uint64_t		cw_first_before[NCPUS][CW_CLOCKS];	/* its TSC around it */
static uint64_t		cw_first_after[NCPUS][CW_CLOCKS];
static uint64_t		cw_rate;
static volatile int	cw_go, cw_stop;
static volatile uint32_t cw_started, cw_ended;
static volatile int	cw_cpu_next;
static volatile int	cw_taken;		/* the new reader has read it */
static volatile int	cw_there[NCPUS];	/* and runs on that one */

static uint64_t
cw_read(int clock)
{
	tvalspec_t	t;
	struct clock_ops *ops = clock == 0 ? &rtc_ops : &urmach_mono_ops;

	if (ops->c_gettime(&t) != KERN_SUCCESS)
		return 0;
	return (uint64_t) t.tv_sec * 1000000000ULL + (uint64_t) t.tv_nsec;
}

/*
 * Counts to nanoseconds in two parts, the whole seconds and the rest, so that
 * 64 bits hold every product: the kernel has no 128-bit division.
 */
static uint64_t
cw_ns(uint64_t counts)
{
	return counts / cw_rate * 1000000000ULL
	       + counts % cw_rate * 1000000000ULL / cw_rate;
}

static void
cw_apart(int clock, uint64_t by)
{
	if (by > cw_apart_max[clock])
		cw_apart_max[clock] = by;
}

/* One reading of `clock' by the reader in `slot', in the order cw_lock gives. */
static void
cw_step(int clock, int slot)
{
	uint64_t	now, before, after, first, ran, most, least;

	hw_lock_lock(&cw_lock);
	before = rdtsc_ordered();
	now = cw_read(clock);
	after = rdtsc_ordered();
	first = cw_first_clock[slot][clock];
	if (first == 0) {
		cw_first_clock[slot][clock] = now;
		cw_first_before[slot][clock] = before;
		cw_first_after[slot][clock] = after;
	} else if (now >= first) {
		/*
		 * Since the reader's first reading the counter went at most
		 * from before that one to after this, and at least from after
		 * that one to before this.
		 */
		ran = now - first;
		most = cw_ns(after - cw_first_before[slot][clock]);
		least = cw_ns(before - cw_first_after[slot][clock]);
		if (ran > most + cw_slack) {
			cw_aheads[clock]++;
			cw_apart(clock, ran - most);
		} else if (ran + cw_slack < least) {
			cw_behinds[clock]++;
			cw_apart(clock, least - ran);
		}
	}
	if (now < cw_last[clock]) {
		cw_backs[clock]++;
		if (cw_last[clock] - now > cw_back_max[clock])
			cw_back_max[clock] = cw_last[clock] - now;
	} else {
		if (cw_last[clock] != 0 && now - cw_last[clock] > CW_JUMP_NS) {
			cw_jumps[clock]++;
			if (now - cw_last[clock] > cw_jump_max[clock])
				cw_jump_max[clock] = now - cw_last[clock];
		}
		cw_last[clock] = now;
	}
	cw_reads[clock]++;
	hw_lock_unlock(&cw_lock);
}

static void
cw_loop(int slot)
{
	(void) __atomic_add_fetch(&cw_started, 1, __ATOMIC_SEQ_CST);
	while (!cw_go)
		cpu_pause();
	while (!cw_stop) {
		cw_step(0, slot);
		cw_step(1, slot);
	}
	(void) __atomic_add_fetch(&cw_ended, 1, __ATOMIC_SEQ_CST);
}

/* A reader bound to the processor the starter hands it. */
static void
cw_reader(void)
{
	int	cpu = cw_cpu_next;

	cw_taken = 1;
	thread_bind(current_thread(), cpu_to_processor(cpu));
	thread_block();	/* runs next where it is bound */
	cw_there[cpu] = 1;
	cw_loop(cpu);
	thread_bind(current_thread(), PROCESSOR_NULL);
	thread_terminate_self();
}

/* #1026: adjtime(), in microseconds; answers what the slew before had left. */
static int64_t
cw_adjust(int64_t us)
{
	time_value_t	new, old;

	new.seconds = (integer_t) (us / 1000000);
	new.microseconds = (integer_t) (us % 1000000);
	if (host_adjust_time(&realhost, new, &old) != KERN_SUCCESS)
		return 0;
	return (int64_t) old.seconds * 1000000 + old.microseconds;
}

/*
 * The walk's slew, and when: the time is read before each of its two calls and
 * after it.  The host can take the processor away between a call and a reading
 * beside it, and a slew timed by that reading alone had 56 ms more than it had
 * lasted, once under TCG.
 */
struct cw_slew {
	int		begun;
	int64_t		before;		/* what the slew before had left */
	uint64_t	from, by;	/* it began between these two */
};

static void
cw_slew_begin(struct cw_slew *s)
{
	s->from = timebase_mono_ns();
	s->before = cw_adjust(CW_SLEW_US);
	s->by = timebase_mono_ns();
	s->begun = 1;
}

/* Ended, given back, and held to the time that it had, at least and at most. */
static void
cw_slew_end(const struct cw_slew *s)
{
	uint64_t	least = (timebase_mono_ns() - s->by) / 1000, most;
	int64_t		made = CW_SLEW_US - cw_adjust(0);
	int64_t		allowed = 5 + 2 * (int64_t) (timebase_resolution_ns()
						     / 1000 / CW_SLEW_PER);

	most = (timebase_mono_ns() - s->from) / 1000;
	(void) cw_adjust(s->before - made);
	printf("clock_walk: adjtime() held the time of day back meanwhile: "
	       "%lld us in %llu to %llu, one in %d asked for%s (#1026)\n",
	       (long long) made, (unsigned long long) least,
	       (unsigned long long) most, CW_SLEW_PER,
	       -made + allowed >= (int64_t) (least / CW_SLEW_PER) &&
	       -made - allowed <= (int64_t) (most / CW_SLEW_PER)
	       ? "" : " -- WRONG, not at that rate");
}

static int
cw_wait(volatile uint32_t *n, uint32_t want)
{
	uint64_t	spins;

	for (spins = 0; spins < 2000000000ULL; spins++) {
		if (*n >= want)
			return 1;
		cpu_pause();
	}
	return 0;
}

void
clock_walk_test(void)
{
	static const char *const names[CW_CLOCKS] = {
		"REALTIME_CLOCK", "URMACH_MONOTONIC_CLOCK"
	};
	uint64_t	rate = tsc_hz(), t0, ms, count0 = 0, count1 = 0;
	struct cw_slew	slew = { 0 };
	int		cpu, c, wrap;
	uint32_t	readers = 0;
	boolean_t	all = TRUE;

	if (rate == 0) {
		printf("clock_walk: NOT ASKED -- the TSC has no rate to time "
		       "the readers by (#318)\n");
		return;
	}

	hw_lock_init(&cw_lock);
	for (c = 0; c < CW_CLOCKS; c++) {
		cw_last[c] = 0;
		cw_back_max[c] = 0;
		cw_backs[c] = 0;
		cw_reads[c] = 0;
		cw_jumps[c] = 0;
		cw_jump_max[c] = 0;
		cw_aheads[c] = 0;
		cw_behinds[c] = 0;
		cw_apart_max[c] = 0;
		for (cpu = 0; cpu < NCPUS; cpu++) {
			cw_first_clock[cpu][c] = 0;
			cw_first_before[cpu][c] = 0;
			cw_first_after[cpu][c] = 0;
		}
	}
	cw_rate = rate;
	/*
	 * The clocks move a count of the timebase's source at a time, and a
	 * reading just after one is a count past the reading just before it,
	 * however little the counter went: a nanosecond on the TSC, ten on
	 * qemu's HPET, a tick on the tick.  And a second count, for a count
	 * that comes late: the tick's is an interrupt, which TCG on a loaded
	 * host delivers late, and a reader on the tick then falls behind its
	 * counter by the lateness on top of the tick -- 11.35 and 11.51 ms
	 * where 11 were allowed, in two of the 64 boots of entry 79 under TCG
	 * in run 48991202945.  On the TSC and the HPET the second count is a
	 * nanosecond or ten more; a clock stopped for long is caught still.
	 */
	cw_slack = CW_SLACK_NS + 2 * timebase_resolution_ns();
	cw_go = 0;
	cw_stop = 0;
	cw_started = 0;
	cw_ended = 0;

	/*
	 * This thread on the master, bound there so that which processor it is
	 * on is known without reading cpu_number() where it could move, and one
	 * reader on every other processor.
	 */
	thread_bind(current_thread(), master_processor);
	thread_block();
	printf("clock_walk: starting: a reader on each processor, one reading "
	       "at a time, for %u ms (#318)\n", CW_MS);
	for (cpu = 0; cpu < NCPUS && all; cpu++) {
		if (!machine_slot[cpu].is_cpu || !machine_slot[cpu].running ||
		    cpu == master_cpu)
			continue;
		cw_cpu_next = cpu;
		cw_taken = cw_there[cpu] = 0;
		if (kernel_thread(kernel_task, cw_reader, (char *) 0)
		    == THREAD_NULL)
			continue;
		all = bound_thread_ran("clock_walk", "a reader", cpu,
				       &cw_taken) &&
		      bound_thread_ran("clock_walk", "a reader", cpu,
				       &cw_there[cpu]);
		readers++;
	}
	if (!all) {
		cw_stop = 1;
		cw_go = 1;
		thread_bind(current_thread(), PROCESSOR_NULL);
		return;
	}

	/* A 32-bit count's wrap, half way through the walk. */
	wrap = timebase_wrap_in((uint64_t) CW_MS * 1000000ULL / 2);
	if (wrap)
		count0 = timebase_count();
	cw_go = 1;
	t0 = rdtsc();
	while ((ms = (rdtsc() - t0) / (rate / 1000)) < CW_MS) {
		if (!slew.begun && ms >= CW_SLEW_AT)
			cw_slew_begin(&slew);
		cw_step(0, master_cpu);
		cw_step(1, master_cpu);
	}
	cw_stop = 1;
	(void) cw_wait(&cw_ended, readers);
	if (wrap)
		count1 = timebase_count();
	thread_bind(current_thread(), PROCESSOR_NULL);
	if (slew.begun)
		cw_slew_end(&slew);
	else
		printf("clock_walk: adjtime(): NOT ASKED -- this thread did "
		       "not run between %u ms and %u of the walk (#1026)\n",
		       CW_SLEW_AT, CW_MS);

	/*
	 * Two lines a clock, the order and the counter: one would pass the 256
	 * bytes the console holds a line to (#802) with the counts a failure
	 * prints.
	 */
	for (c = 0; c < CW_CLOCKS; c++) {
		printf("clock_walk: %s read %llu times from %u processors "
		       "over %u ms, one reading at a time: %s%u step(s) back, "
		       "the largest %llu ns; %u leap(s) past a second, the "
		       "largest %llu ns (#318)\n",
		       names[c], (unsigned long long) cw_reads[c],
		       readers + 1, CW_MS,
		       cw_backs[c] == 0 && cw_jumps[c] == 0 ? "" : "WRONG -- ",
		       cw_backs[c], (unsigned long long) cw_back_max[c],
		       cw_jumps[c], (unsigned long long) cw_jump_max[c]);
		printf("clock_walk: %s against each reader's own counter: "
		       "%s%u run(s) past the counter and %u fall(s) behind it, "
		       "the furthest %llu ns, %llu ns allowed (#318)\n",
		       names[c],
		       cw_aheads[c] == 0 && cw_behinds[c] == 0 ? ""
		       : "WRONG -- ",
		       cw_aheads[c], cw_behinds[c],
		       (unsigned long long) cw_apart_max[c],
		       (unsigned long long) cw_slack);
	}
	/*
	 * The count was put a wrap away from its end, and must be seen to
	 * have crossed it: a walk that never read across a wrap said nothing
	 * about one.
	 */
	if (wrap)
		printf("clock_walk: the timebase's 32-bit count, put %u ms "
		       "from its wrap, read %llu before the walk and %llu after "
		       "it: %s (#318)\n", CW_MS / 2,
		       (unsigned long long) count0, (unsigned long long) count1,
		       count1 < count0 ? "it wrapped inside the walk"
		       : "WRONG -- it did not wrap inside the walk");
}
