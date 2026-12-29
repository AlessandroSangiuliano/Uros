/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 *
 * The time before the change (#1024), the kernel's half: how often a
 * processor with nothing to run is woken, and by what, and what one arm of
 * this processor's timer costs.  Every later step of #1023 reads its own
 * before and after from these lines; the waits a program asks for are
 * time_test's, in user space.
 *
 * Every boot of a development kernel, from machine_processors_ready(): the
 * first point with the scheduler up, the TSC calibrated and every other
 * processor idle, cons_cost_report()'s reason.  The window is a second, so
 * that each boot of a merge test reads these lines for a second's cost;
 * time_idle=N on the kernel's command line makes it N seconds, the ten the
 * issue asks for on the metal.
 *
 * The window: this thread waits on an event nobody signals, so that no
 * processor, this one included, has anything to run, and the deliveries
 * trap_dispatch() counted on each, by vector (trap_vector_deliveries()),
 * before and after, say what woke it.  The tick is named, and so are the
 * three interprocessor vectors of cpu/ipi.h; the rest are said by vector.  A
 * processor whose own tick was not delivered once in the window is WRONG:
 * either nothing counts its deliveries, or its tick stopped -- the tick that
 * #1023 takes away from an idle processor, which this line will then have to
 * say in other words.  The window's own end is the master's tick, one of its
 * deliveries, and costs nothing more.  It holds the quiet census
 * (quiet_census_hold()): a machine idle on purpose for ten seconds, before
 * any ring 3, is not one that stopped, and under -b the census restarted
 * omen's metal in the middle of the window.
 *
 * And what host_processor_info() says of the same window (#1026): each
 * processor's time by what it did, idle or not, in ticks, which has to be the
 * window's length whether its ticks came or not.  Off it by TB_LOAD_OFF at most,
 * either way: what no tick had found yet as the window opened, given inside it,
 * or as it closes (CPU_LOAD_UNFOUND), and three for the fractions.
 *
 * All of it is read at the window's end and only then written: a line takes a
 * tick on a serial port, and the last of many processors would have been
 * counted for all the lines of the others besides.
 *
 * The arm: clock_event_arm_cost(), TB_ARMS times on this processor with
 * interrupts off -- the backend's own arm, as the end of every tick calls it
 * -- and its median, minimum and maximum, in cycles and in nanoseconds at the
 * TSC's rate.  The LAPIC's one-shot where the backend is it: -T forces it
 * where the deadline works.
 *
 * Both NOT ASKED where the TSC has no rate: the window is timed by it and the
 * arm is armed by it.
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
#include <trap/trap.h>			/* trap_vector_deliveries */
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

/* Each processor's counts where the window begins, and at its end how many of
 * them came in it. */
static uint32_t	tb_woken[NCPUS][TB_VECTORS];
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
tb_put_vector(struct line *l, unsigned v, unsigned tick)
{
	tb_put_x(l, v);
	if (v == tick)
		put_s(l, " (its tick)");
	else if (v == IPI_VECTOR_CALL)
		put_s(l, " (call)");
	else if (v == IPI_VECTOR_AST)
		put_s(l, " (AST)");
	else if (v == IPI_VECTOR_CALLOUT)
		put_s(l, " (callout)");	/* #1025 */
	else if (v == IPI_VECTOR_HALT)
		put_s(l, " (halt)");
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
	natural_t	load[CPU_STATE_MAX];
	unsigned	i;

	cpu_load_read((int) cpu, load);
	for (i = 0; i < CPU_STATE_MAX; i++)
		tb_load[cpu][i] = load[i] - tb_load[cpu][i];
	for (i = 0; i < TB_VECTORS; i++)
		tb_woken[cpu][i] = trap_vector_deliveries(cpu,
		    i + T_EXTERNAL_FIRST) - tb_woken[cpu][i];
}

/*
 * What the load says of the window, in ticks.  In the log alone, where it says
 * nothing is wrong (#920).
 */
static void
tb_load_say(unsigned cpu, uint64_t ticks)
{
	natural_t	idle = tb_load[cpu][CPU_STATE_IDLE], busy = 0;
	int		state, wrong;

	for (state = 0; state < CPU_STATE_MAX; state++)
		if (state != CPU_STATE_IDLE)
			busy += tb_load[cpu][state];
	wrong = idle + busy + TB_LOAD_OFF < ticks ||
		idle + busy > ticks + TB_LOAD_OFF;
	printf_log_only_if(!wrong, "time: cpu %u, the window by "
			   "host_processor_info(): %u ticks idle and %u not, "
			   "of its %llu%s (#1026)\n", cpu, idle, busy,
			   (unsigned long long) ticks, wrong ?
			   " -- WRONG, they are not the time that passed" : "");
}

/*
 * The idle window: what woke each processor while none had anything to run.
 */
static void
tb_idle_window(uint64_t rate)
{
	uint64_t	secs = 1, v, t0, t1, cycles;
	unsigned	cpu, vec, tick = clock_event_vector(), shown, i;
	struct line	l;

	if (boot_value("time_idle", &v) == 1 && v >= 1 && v <= TB_IDLE_MAX)
		secs = v;
	if (rate == 0) {
		printf("time: the idle window: NOT ASKED -- the TSC has no rate "
		       "to time it by (#1024)\n");
		return;
	}

	for (cpu = 0; cpu < NCPUS; cpu++)
		if (tb_up(cpu))
			tb_count(cpu);
	quiet_census_hold();		/* a wait on purpose, not a stop */
	t0 = rdtsc_ordered();
	assert_wait((event_t) &tb_event, FALSE);
	thread_set_timeout((int) secs * hz);
	thread_block();
	thread_timer_cancel(current_thread());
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
		uint32_t	total = 0, at_tick;
		int		done[TB_VECTORS];

		if (!tb_up(cpu))
			continue;
		for (vec = 0; vec < TB_VECTORS; vec++) {
			done[vec] = 0;
			total += d[vec];
		}
		at_tick = tick >= T_EXTERNAL_FIRST && tick < IDT_VECTORS
		    ? d[tick - T_EXTERNAL_FIRST] : 0;
		if (tick >= T_EXTERNAL_FIRST && tick < IDT_VECTORS)
			done[tick - T_EXTERNAL_FIRST] = 1;

		line_start(&l);
		put_s(&l, "time: cpu ");
		put_u(&l, cpu);
		put_s(&l, ", ");
		tb_put_hundredths(&l, cycles * 100 / rate);
		put_s(&l, " s with nothing to run: woken ");
		put_u(&l, total);
		put_s(&l, " times, ");
		tb_put_hundredths(&l, (uint64_t) total * 100 * rate / cycles);
		put_s(&l, " a second -- ");
		put_u(&l, at_tick);
		put_s(&l, " by ");
		tb_put_vector(&l, tick, tick);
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
			tb_put_vector(&l, best + T_EXTERNAL_FIRST, tick);
		}
		for (i = 0, vec = 0; vec < TB_VECTORS; vec++)
			if (!done[vec] && d[vec] != 0)
				i += d[vec];
		if (i != 0) {
			put_s(&l, ", ");
			put_u(&l, i);
			put_s(&l, " by others");
		}
		if (at_tick == 0)
			put_s(&l, " -- WRONG, its own tick never came");
		put_s(&l, " (#1024)");
		printf("%s\n", l.b);
	}
}

/*
 * One arm of this processor's timer: TB_ARMS of them, sorted, and the
 * median, the minimum and the maximum.
 */
static void
tb_arm_cost(uint64_t rate)
{
	unsigned	n, i, j, cpu = 0;
	uint64_t	x;
	struct line	l;

	n = clock_event_arm_cost(tb_cycles, TB_ARMS, &cpu);
	if (n == 0) {
		printf("time: one arm of the %s timer: NOT ASKED -- %s (#1024)\n",
		       clock_event_name(),
		       rate == 0 ? "the TSC has no rate to arm it by"
		       : "its deadline is the HPET's broadcast, not this "
			 "processor's own");
		return;
	}
	for (i = 1; i < n; i++) {
		x = tb_cycles[i];
		for (j = i; j > 0 && tb_cycles[j - 1] > x; j--)
			tb_cycles[j] = tb_cycles[j - 1];
		tb_cycles[j] = x;
	}

	line_start(&l);
	put_s(&l, "time: one arm of the ");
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
	put_s(&l, " ns) (#1024)");
	printf("%s\n", l.b);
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
