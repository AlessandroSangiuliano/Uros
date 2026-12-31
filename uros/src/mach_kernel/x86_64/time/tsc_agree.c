/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 *
 * tsc_agree: whether every processor's counter agrees with the master's
 * (#318), the question the timebase stands on.
 *
 * The timebase reads the TSC of whichever processor asks, so a processor whose
 * counter is behind another's reads a time behind it.  The floor the clocks
 * are read under (x86_64/time/clock_dev.c) keeps that from showing as a step
 * back, as a pause, but a counter that does not agree is a counter the
 * timebase should not be read from.
 *
 * So, once the processors are in the scheduler: for each processor but the
 * master, a thread bound to it and this thread, bound to the master, read
 * their counters in turn for TA_MS, each reading under one lock, so that the
 * readings are in one order -- the order the lock gave them -- and a reading
 * below the one before it, taken on the other processor, is that processor's
 * counter behind.  The largest such step back, in counts and in nanoseconds,
 * is said for each processor.  A step back is the machine's, not the
 * kernel's: the TSC is left, for the source the rule names without it -- the
 * HPET's counter, or the tick (timebase_withdraw_tsc()) -- the line says so,
 * and the boot goes on.  Where it is the tick, a processor that waits with its
 * own stopped (#1026) has to take it back, and a second line says whether each
 * has.
 *
 * Every boot, release kernels too, because it decides what the time is read
 * from.  Asked wherever the TSC has a rate, the timebase on it or not: a
 * counter that does not agree is one the timebase must not take later, and
 * what the counters do is worth a line on every machine, under TCG as well.
 * On one processor there is nothing to agree with.
 */

#include <stdint.h>

#include <cpus.h>
#include <kern/cpu_number.h>		/* master_cpu */
#include <kern/lock.h>			/* hw_lock */
#include <kern/misc_protos.h>		/* printf */
#include <kern/processor.h>
#include <kern/sched_prim.h>
#include <kern/task.h>
#include <kern/thread.h>
#include <mach/machine.h>		/* machine_slot[] */
#include <cpu/regs.h>			/* cpu_pause */
#include <time/clock_event.h>		/* clock_event_tick_kept, _off */
#include <time/tsc.h>
#include <time/timebase.h>
#include <time/tsc_agree.h>

#define	TA_MS		5	/* how long each pair reads */
#define	TA_BACK_MS	500	/* at most, for the ticks to be back */

static hw_lock_data_t	ta_lock;
static uint64_t		ta_last;		/* under ta_lock */
static uint64_t		ta_back;		/* the largest step back */
static uint32_t		ta_backs;
static uint32_t		ta_turns[2];		/* readings of each side */
static volatile int	ta_go, ta_stop, ta_started, ta_ended;
static volatile int	ta_cpu;

static void
ta_read(int side)
{
	uint64_t	t;

	hw_lock_lock(&ta_lock);
	t = rdtsc_ordered();
	if (t < ta_last) {
		ta_backs++;
		if (ta_last - t > ta_back)
			ta_back = ta_last - t;
	} else {
		ta_last = t;
	}
	ta_turns[side]++;
	hw_lock_unlock(&ta_lock);
}

/* The other side, bound to the processor ta_cpu names. */
static void
ta_other(void)
{
	thread_bind(current_thread(), cpu_to_processor(ta_cpu));
	thread_block();	/* runs next where it is bound */
	ta_started = 1;
	while (!ta_go)
		cpu_pause();
	while (!ta_stop)
		ta_read(1);
	ta_ended = 1;
	thread_bind(current_thread(), PROCESSOR_NULL);
	thread_terminate_self();
}

static int
ta_wait(volatile int *flag)
{
	uint64_t	spins;

	for (spins = 0; spins < 2000000000ULL; spins++) {
		if (*flag)
			return 1;
		cpu_pause();
	}
	return 0;
}

/*
 * Where every processor is to take its tick from now on -- the timebase counts
 * the master's -- those that wait with it stopped take it back (#1026).  How
 * many have not, TA_BACK_MS on.
 */
static int
ta_ticks_stopped(uint64_t rate)
{
	uint64_t	t0 = rdtsc();
	int		cpu, off;

	do {
		cpu_pause();
		off = 0;
		for (cpu = 0; cpu < NCPUS; cpu++)
			if (machine_slot[cpu].is_cpu &&
			    machine_slot[cpu].running)
				off += clock_event_tick_off((unsigned) cpu);
	} while (off != 0 && rdtsc() - t0 < TA_BACK_MS * (rate / 1000));
	return off;
}

void
tsc_agree_check(void)
{
	uint64_t	rate = tsc_hz(), t0, worst = 0;
	int		cpu, asked = 0, behind = 0, worst_cpu = -1;
	int		was_tsc = timebase_on_tsc();
	const char	*wrong, *kept;

	if (rate == 0) {
		printf("tsc_agree: NOT ASKED -- the TSC has no rate to time "
		       "the turns by (#318)\n");
		return;
	}
	hw_lock_init(&ta_lock);
	thread_bind(current_thread(), master_processor);
	thread_block();

	for (cpu = 0; cpu < NCPUS; cpu++) {
		if (!machine_slot[cpu].is_cpu || !machine_slot[cpu].running ||
		    cpu == master_cpu)
			continue;
		ta_last = 0;
		ta_back = 0;
		ta_backs = 0;
		ta_turns[0] = ta_turns[1] = 0;
		ta_go = ta_stop = ta_started = ta_ended = 0;
		ta_cpu = cpu;
		if (kernel_thread(kernel_task, ta_other, (char *) 0)
		    == THREAD_NULL || !ta_wait(&ta_started)) {
			printf("tsc_agree: cpu %d: NOT ASKED -- no thread reached "
			       "it (#318)\n", cpu);
			ta_stop = 1;
			ta_go = 1;
			continue;
		}
		ta_go = 1;
		t0 = rdtsc();
		while ((rdtsc() - t0) / (rate / 1000) < TA_MS)
			ta_read(0);
		ta_stop = 1;
		(void) ta_wait(&ta_ended);
		asked++;
		if (ta_backs != 0) {
			behind++;
			if (ta_back > worst) {
				worst = ta_back;
				worst_cpu = cpu;
			}
		}
		printf("tsc_agree: cpu %d's counter and cpu %d's, read in turn "
		       "for %u ms, %u and %u times: %u step(s) back, the largest "
		       "%llu counts (%llu ns) (#318)\n", cpu, master_cpu, TA_MS,
		       ta_turns[1], ta_turns[0], ta_backs,
		       (unsigned long long) ta_back,
		       (unsigned long long) (ta_back * 1000000000ULL / rate));
	}
	thread_bind(current_thread(), PROCESSOR_NULL);

	if (asked == 0) {
		printf("tsc_agree: NOT ASKED -- one processor: nothing to agree "
		       "with (#318)\n");
		return;
	}
	if (behind == 0) {
		printf("tsc_agree: the counters of %d processor(s) agree with the "
		       "master's: %s%s (#318)\n", asked + 1,
		       was_tsc ? "the timebase stays on the TSC"
		       : "the timebase reads ",
		       was_tsc ? "" : timebase_source_name());
		return;
	}
	/*
	 * Left even where the timebase was not on it: a counter that does not
	 * agree is not one to be chosen later.  And the source it goes to is
	 * the rule's, which timebase_wrong() states apart from the code that
	 * chooses.
	 */
	timebase_withdraw_tsc();
	wrong = timebase_on_tsc() ? (const char *) 0 : timebase_wrong();
	printf("tsc_agree: %d of %d processor(s) read a counter behind the "
	       "master's, the most cpu %d by %llu counts: %s%s%s%s (#318)\n",
	       behind, asked, worst_cpu, (unsigned long long) worst,
	       was_tsc ? "the timebase leaves the TSC for "
	       : "the timebase was not on it, and reads ",
	       timebase_source_name(),
	       timebase_on_tsc() ? " -- WRONG, the timebase is still on the TSC"
	       : wrong != (const char *) 0 ? " -- WRONG, the rule names " : "",
	       wrong != (const char *) 0 ? wrong : "");
	kept = clock_event_tick_kept();
	if (kept != (const char *) 0) {
		cpu = ta_ticks_stopped(rate);
		printf("tsc_agree: every processor is to tick from here, as %s: "
		       "%d with its tick still stopped%s (#1026)\n", kept, cpu,
		       cpu == 0 ? "" : " -- WRONG");
	}
}
