/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 *
 * The time before the change (#1024), the kernel's half: how often a
 * processor with nothing to run is woken, and by what, and what one arm of
 * this processor's timer costs, and one stop of its tick and its return
 * (#1026).  Every later step of #1023 reads its own before and after from
 * these lines; the waits a program asks for are time_test's, in user space.
 *
 * Every boot of a development kernel, from machine_processors_ready(), once
 * the backstop of the timer interrupts beats, which wakes the boot processor
 * too: the scheduler is up, the TSC calibrated and every other processor idle,
 * cons_cost_report()'s reason.  The window is a second, so that each boot of a
 * merge test reads these lines for a second's cost; time_idle=N on the kernel's
 * command line makes it N seconds, the ten the issue asks for on the metal.
 *
 * The window: this thread waits on an event nobody signals, so that no
 * processor, this one included, has anything to run, and the deliveries
 * trap_dispatch() counted on each, by vector (trap_vector_deliveries()),
 * before and after, say what woke it.  Its timer is named, and so are the
 * interprocessor vectors of cpu/ipi.h and the backstop's; the rest are said by
 * vector.  The window's own end is one of the deliveries of the processor whose
 * queue it waits on.  It opens once every processor has had the ticks of its
 * first tenth of a second, which it takes idle or not
 * (clock_event_first_ticks()).  It holds the quiet census
 * (quiet_census_hold()): a machine idle on purpose for ten seconds, before any
 * ring 3, is not one that stopped, and under -b the census restarted omen's
 * metal in the middle of the window.
 *
 * And how many waits each began in the window (#1026).  Far more of them than
 * deliveries, and something ends them that is no interrupt: on omen's metal
 * the firmware's SMIs, which end every wait in MWAIT sixty times a second
 * (#1188).
 *
 * 🔑 THE VERDICT (#1026).  A processor with nothing to run stops its tick, and
 * the timer's deliveries are told apart: so many ticks, and the rest for its
 * callout queue.  It takes one tick after each time it ran something, which
 * finds it idle, and TB_TICKS more for what the boot left it, a grace period
 * waited for; one that took more than that ticks with nothing to run, a
 * hundred in the second where nobody stops it, and is WRONG.  And so is one
 * whose timer comes for its queue and finds nothing due there, but for
 * TB_NOTHING a second: a callout taken back meanwhile leaves the timer armed
 * for it.  Where every processor keeps its tick (clock_event_tick_kept()) it is
 * WRONG for one whose tick was not delivered once: nothing counts its
 * deliveries, or its clock stopped.
 *
 * The ticks that found it running something are no part of that (#1122): beside
 * a processor that OMEGA's host held for 424 ms a thread ran here for 44 ticks
 * of the window, and they were taken for an idle one's.
 *
 * And what host_processor_info() says of the same window (#1026): each
 * processor's time by what it did, idle or not, in ticks, which has to be the
 * window's length whether its ticks came or not.  Off it by TB_LOAD_OFF at
 * most, either way: what no tick had found yet as the window opened, given
 * inside it, or as it closes (CPU_LOAD_UNFOUND), and three for the fractions.
 *
 * All of it is read at the window's end and only then written: a line takes a
 * tick on a serial port, and the last of many processors would have been
 * counted for all the lines of the others besides.
 *
 * The arm: clock_event_arm_cost(), TB_ARMS times on this processor with
 * interrupts off -- the backend's own arm, as the end of every tick calls it
 * -- and its median, minimum and maximum, in cycles and in nanoseconds at the
 * TSC's rate.  The LAPIC's one-shot where the backend is it: -T forces it
 * where the deadline works.  And the stop and the return, the same way
 * (clock_event_idle_cost()): what an idle stretch of a tick or more costs its
 * processor besides, a shorter one paying neither.
 *
 * All NOT ASKED where the TSC has no rate: the window is timed by it and the
 * timer is armed by it.
 */

#include <stdint.h>

#include <cpus.h>			/* NCPUS */
#include <kern/cpu_number.h>
#include <kern/cpu_time.h>		/* cpu_load_read */
#include <kern/misc_protos.h>		/* printf */
#include <kern/sched_prim.h>		/* assert_wait, thread_block */
#include <kern/thread.h>		/* current_thread */
#include <kern/time_out.h>		/* hz */
#include <mach/machine.h>		/* machine_slot[], who is up */
#include <x86_64/boot/bootarg.h>	/* boot_value */
#include <cpu/ipi.h>			/* the IPI vectors, by name */
#include <power_save.h>			/* machine_idle_wake_counts_cpu */
#include <trap/trap.h>			/* trap_vector_deliveries */
#include <time/backstop.h>		/* its vector */
#include <time/clock_event.h>
#include <time/line.h>			/* one printf per line (#593) */
#include <time/tsc.h>
#include <cpu/quiet_census.h>		/* the window holds the census */
#include <time/time_baseline.h>

#define	TB_VECTORS	(IDT_VECTORS - T_EXTERNAL_FIRST)
#define	TB_ARMS		1000	/* arms timed, as the issue's 100 waits */
#define	TB_SHOWN	3	/* vectors named beside the tick, the most first */
#define	TB_IDLE_MAX	600	/* time_idle=N is taken up to ten minutes */
#define	TB_LOAD_OFF	11	/* ticks the load may be off the window */
#define	TB_TICKS	10	/* ticks of an idle one, whatever woke it */
#define	TB_NOTHING	5	/* a second, for callouts taken back */

/* Each processor's counts where the window begins, and at its end how many of
 * them came in it. */
static uint32_t	tb_woken[NCPUS][TB_VECTORS];
static unsigned long tb_ticks[NCPUS];
static uint64_t	tb_nothing[NCPUS];
static uint64_t	tb_waits[NCPUS];
static natural_t tb_load[NCPUS][CPU_STATE_MAX];
static uint64_t	tb_cycles[TB_ARMS];
static int	tb_event;		/* nobody signals it: the wait's end is */

static void
tb_put_x(struct line *l, unsigned v)
{
	static const char	digits[] = "0123456789abcdef";
	char			s[5];

	s[0] = '0';
	s[1] = 'x';
	s[2] = digits[(v >> 4) & 0xf];
	s[3] = digits[v & 0xf];
	s[4] = '\0';
	put_s(l, s);
}

/* A vector beside its name, where it has one. */
static void
tb_put_vector(struct line *l, unsigned v)
{
	tb_put_x(l, v);
	if (v == IPI_VECTOR_CALL)
		put_s(l, " (call)");
	else if (v == IPI_VECTOR_AST)
		put_s(l, " (AST)");
	else if (v == IPI_VECTOR_CALLOUT)
		put_s(l, " (callout)");	/* #1025 */
	else if (v == IPI_VECTOR_HALT)
		put_s(l, " (halt)");
	else if (v == BACKSTOP_VECTOR)
		put_s(l, " (backstop)");	/* #1061 */
}

/* `x' in hundredths, as "I.FF". */
static void
tb_put_hundredths(struct line *l, uint64_t x)
{
	put_u(l, x / 100);
	put_s(l, ".");
	if (x % 100 < 10)
		put_s(l, "0");
	put_u(l, x % 100);
}

static int
tb_up(unsigned cpu)
{
	return machine_slot[cpu].is_cpu && machine_slot[cpu].running;
}

/*
 * Every count of processor `cpu', less what it was at the last call: called as
 * the window begins, with the counts at zero, and as it ends.
 */
static void
tb_count(unsigned cpu)
{
	struct machine_idle_counts	waits;
	natural_t			load[CPU_STATE_MAX];
	unsigned			i;

	machine_idle_wake_counts_cpu((int) cpu, &waits);
	tb_waits[cpu] = waits.halts + waits.mwaits - tb_waits[cpu];
	cpu_load_read((int) cpu, load);
	for (i = 0; i < CPU_STATE_MAX; i++)
		tb_load[cpu][i] = load[i] - tb_load[cpu][i];
	tb_ticks[cpu] = clock_event_ticks(cpu) - tb_ticks[cpu];
	tb_nothing[cpu] = clock_event_callouts_for_nothing(cpu) -
		tb_nothing[cpu];
	for (i = 0; i < TB_VECTORS; i++)
		tb_woken[cpu][i] = trap_vector_deliveries(cpu,
		    i + T_EXTERNAL_FIRST) - tb_woken[cpu][i];
}

/* The ticks of the window that found processor `cpu' running something. */
static natural_t
tb_busy(unsigned cpu)
{
	natural_t	busy = 0;
	int		state;

	for (state = 0; state < CPU_STATE_MAX; state++)
		if (state != CPU_STATE_IDLE)
			busy += tb_load[cpu][state];
	return busy;
}

/*
 * What the load says of the window, in ticks.  In the log alone, where it says
 * nothing is wrong (#920).
 */
static void
tb_load_say(unsigned cpu, uint64_t ticks)
{
	natural_t	idle = tb_load[cpu][CPU_STATE_IDLE];
	natural_t	busy = tb_busy(cpu);
	int		wrong;

	wrong = idle + busy + TB_LOAD_OFF < ticks ||
		idle + busy > ticks + TB_LOAD_OFF;
	printf_log_only_if(!wrong, "time: cpu %u, the window by "
			   "host_processor_info(): %u ticks idle and %u not, "
			   "of its %llu%s (#1026)\n", cpu, idle, busy,
			   (unsigned long long) ticks, wrong ?
			   " -- WRONG, they are not the time that passed" : "");
}

/* This thread asleep for `ticks', on an event nobody signals. */
static void
tb_sleep(int ticks)
{
	assert_wait((event_t) &tb_event, FALSE);
	thread_set_timeout(ticks);
	thread_block();
	thread_timer_cancel(current_thread());
}

/* Whether a processor is in its first tenth of a second of ticks. */
static int
tb_first_ticks(void)
{
	unsigned	cpu;

	for (cpu = 0; cpu < NCPUS; cpu++)
		if (tb_up(cpu) && clock_event_first_ticks(cpu))
			return 1;
	return 0;
}

/*
 * The idle window: what woke each processor while none had anything to run.
 */
static void
tb_idle_window(uint64_t rate)
{
	uint64_t	secs = 1, v, t0, t1, cycles;
	unsigned	cpu, vec, timer = clock_event_vector(), shown, i;
	int		kept = clock_event_tick_kept() != 0;
	struct line	l;

	if (boot_value("time_idle", &v) == 1 && v >= 1 && v <= TB_IDLE_MAX)
		secs = v;
	if (rate == 0) {
		printf("time: the idle window: NOT ASKED -- the TSC has no rate "
		       "to time it by (#1024)\n");
		return;
	}

	/* a second at most, for a processor whose tick does not come */
	for (i = 0; i < (unsigned) hz && tb_first_ticks(); i++)
		tb_sleep(1);
	for (cpu = 0; cpu < NCPUS; cpu++)
		if (tb_up(cpu))
			tb_count(cpu);
	quiet_census_hold();		/* a wait on purpose, not a stop */
	t0 = rdtsc_ordered();
	tb_sleep((int) secs * hz);
	t1 = rdtsc_ordered();
	for (cpu = 0; cpu < NCPUS; cpu++)
		if (tb_up(cpu))
			tb_count(cpu);
	quiet_census_release();
	cycles = t1 - t0;
	for (cpu = 0; cpu < NCPUS; cpu++)
		if (tb_up(cpu))
			tb_load_say(cpu, cycles * (uint64_t) hz / rate);

	for (cpu = 0; cpu < NCPUS; cpu++) {
		const uint32_t	*d = tb_woken[cpu];
		uint32_t	total = 0, at_timer, ticks, nothing;
		int		done[TB_VECTORS];

		if (!tb_up(cpu))
			continue;
		ticks = (uint32_t) tb_ticks[cpu];
		nothing = (uint32_t) tb_nothing[cpu];
		for (vec = 0; vec < TB_VECTORS; vec++) {
			done[vec] = 0;
			total += d[vec];
		}
		at_timer = timer >= T_EXTERNAL_FIRST && timer < IDT_VECTORS
		    ? d[timer - T_EXTERNAL_FIRST] : 0;
		if (timer >= T_EXTERNAL_FIRST && timer < IDT_VECTORS)
			done[timer - T_EXTERNAL_FIRST] = 1;

		line_start(&l);
		put_s(&l, "time: cpu ");
		put_u(&l, cpu);
		put_s(&l, ", ");
		tb_put_hundredths(&l, cycles * 100 / rate);
		put_s(&l, " s with nothing to run: woken ");
		put_u(&l, total);
		put_s(&l, " times, ");
		tb_put_hundredths(&l, (uint64_t) total * 100 * rate / cycles);
		put_s(&l, " a second, in ");
		put_u(&l, tb_waits[cpu]);
		put_s(&l, " waits -- ");
		put_u(&l, at_timer);
		put_s(&l, " by its timer, ");
		put_u(&l, ticks);
		put_s(&l, " of them ticks and ");
		put_u(&l, nothing);
		put_s(&l, " for nothing");
		for (shown = 0; shown < TB_SHOWN; shown++) {
			unsigned	best = TB_VECTORS;

			for (vec = 0; vec < TB_VECTORS; vec++)
				if (!done[vec] && d[vec] != 0 &&
				    (best == TB_VECTORS || d[vec] > d[best]))
					best = vec;
			if (best == TB_VECTORS)
				break;
			done[best] = 1;
			put_s(&l, ", ");
			put_u(&l, d[best]);
			put_s(&l, " by ");
			tb_put_vector(&l, best + T_EXTERNAL_FIRST);
		}
		for (i = 0, vec = 0; vec < TB_VECTORS; vec++)
			if (!done[vec] && d[vec] != 0)
				i += d[vec];
		if (i != 0) {
			put_s(&l, ", ");
			put_u(&l, i);
			put_s(&l, " by others");
		}
		if (kept && ticks == 0)
			put_s(&l, " -- WRONG, its own tick never came");
		else if (!kept && ticks > tb_busy(cpu) + TB_TICKS +
			 2 * (total > ticks ? total - ticks : 0))
			put_s(&l, " -- WRONG, it ticks with nothing to run "
				  "(#1026)");
		else if (nothing > TB_NOTHING * secs)
			put_s(&l, " -- WRONG, its timer comes with nothing due "
				  "(#1026)");
		put_s(&l, " (#1024)");
		printf("%s\n", l.b);
	}
}

/*
 * What `n' of them cost, in tb_cycles[], sorted: the median, the minimum and
 * the maximum.
 */
static void
tb_cost_say(const char *what, const char *issue, unsigned n, unsigned cpu,
	    uint64_t rate)
{
	unsigned	i, j;
	uint64_t	x;
	struct line	l;

	for (i = 1; i < n; i++) {
		x = tb_cycles[i];
		for (j = i; j > 0 && tb_cycles[j - 1] > x; j--)
			tb_cycles[j] = tb_cycles[j - 1];
		tb_cycles[j] = x;
	}

	line_start(&l);
	put_s(&l, "time: ");
	put_s(&l, what);
	put_s(&l, clock_event_name());
	put_s(&l, " timer, ");
	put_u(&l, n);
	put_s(&l, " times on cpu ");
	put_u(&l, cpu);
	put_s(&l, ": median ");
	put_u(&l, tb_cycles[n / 2]);
	put_s(&l, " cycles (");
	put_u(&l, tb_cycles[n / 2] * 1000000000ULL / rate);
	put_s(&l, " ns), minimum ");
	put_u(&l, tb_cycles[0]);
	put_s(&l, " (");
	put_u(&l, tb_cycles[0] * 1000000000ULL / rate);
	put_s(&l, " ns), maximum ");
	put_u(&l, tb_cycles[n - 1]);
	put_s(&l, " (");
	put_u(&l, tb_cycles[n - 1] * 1000000000ULL / rate);
	put_s(&l, " ns) ");
	put_s(&l, issue);
	printf("%s\n", l.b);
}

/*
 * One arm of this processor's timer, TB_ARMS of them; and one stop of its tick
 * with its return, as many.
 */
static void
tb_arm_cost(uint64_t rate)
{
	unsigned	n, cpu = 0;

	n = clock_event_arm_cost(tb_cycles, TB_ARMS, &cpu);
	if (n == 0)
		printf("time: one arm of the %s timer: NOT ASKED -- %s "
		       "(#1024)\n", clock_event_name(),
		       rate == 0 ? "the TSC has no rate to arm it by"
		       : "its deadline is the HPET's broadcast, not this "
			 "processor's own");
	else
		tb_cost_say("one arm of the ", "(#1024)", n, cpu, rate);

	n = clock_event_idle_cost(tb_cycles, TB_ARMS, &cpu);
	if (n == 0)
		printf("time: a tick stopped and back: NOT ASKED -- %s "
		       "(#1026)\n", clock_event_tick_kept() != 0 ?
		       clock_event_tick_kept()
		       : "no timer of a processor's own");
	else
		tb_cost_say("a tick stopped and back on the ", "(#1026)", n,
			    cpu, rate);
}

/* The rule that the window's load is read by, on cases of its own (#1026). */
static void
tb_load_cases(void)
{
	unsigned	cases, wrong = cpu_load_said_wrong(&cases);

	printf("time: a processor's load is never said to be less than it was "
	       "said before: %u cases, %u wrong%s (#1026)\n", cases, wrong,
	       wrong == 0 ? "" : " -- WRONG");
}

void
time_baseline_report(void)
{
	uint64_t	rate = tsc_hz();

	tb_arm_cost(rate);
	tb_load_cases();
	tb_idle_window(rate);
}
