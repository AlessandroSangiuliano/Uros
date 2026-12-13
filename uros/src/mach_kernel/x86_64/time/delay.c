/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 *
 * delay(): spin for at least a number of microseconds (#624).
 *
 * <kern/misc_protos.h> declares it, and i386 has one: a loop counted out at
 * boot, whose length moves with the clock the core runs at.  x86-64 had none.
 * Here the time is read from a counter, never inferred from a count of
 * instructions.  The TSC, calibrated (time/tsc.c), is waited on up to a
 * deadline.  When tsc_hz() is zero -- the calibration agreed on no rate, or the
 * watchdog has withdrawn the TSC -- the wait is on the HPET's main counter,
 * and failing that on the ACPI PM timer.  Both can only be read, by any
 * processor at once.  The 8254's channel 2 is not among them:
 * pit_delay_us() reprograms it, and the kernel keeps it as a ruler (#508).
 *
 * 🔑 #679: A COUNTER THAT IS THERE IS NOT A COUNTER THAT COUNTS.  The HPET
 * and the PM timer were waited on wherever the ACPI tables described one
 * with a period in range, and for as long as it took: one that did not move
 * held delay() for ever.  Now each is waited on only if the TSC's
 * calibration heard it count -- a run of its ruler reached its span, a median
 * agreed or not -- and no vote or watchdog has named it since; and every wait
 * is bounded, so a counter that stops on the way is given up, for good, and
 * the next one asked.
 *
 * ⚠️ INVARIANT OR NOT.  This said the TSC it waits on is invariant, and
 * nothing asks: tsc_is_invariant() is only said on the boot line, and under
 * QEMU's default processor it says no of a host counter that is.  A counter
 * that is not invariant ticks with the core's clock, so a core running faster
 * than it did at the calibration ends the wait early -- AMD's K8 ran its TSC
 * so.  #318 settled the question for the timebase alone (tb_choose(), in
 * time/timebase.c); delay() asks nothing of the kind yet: #1140.
 */

#include <stdint.h>

#include <kern/cpu_data.h>		/* disable_preemption */
#include <kern/cpu_number.h>
#include <kern/misc_protos.h>

#include <cpu/regs.h>			/* cpu_pause */
#include <time/delay.h>
#include <time/hpet.h>
#include <time/pmtimer.h>
#include <time/rulers.h>
#include <time/tsc.h>

/*
 * #679: how long a wait on the HPET or the PM timer may take before that
 * counter is given up, in TSC counts, which need no rate: four times what was
 * asked at 5 GHz, faster than any x86-64 processor's TSC runs (cpu/reset.c
 * makes the same bet), and the rulers' budget on top, the 2^34 every
 * calibration gives a ruler (time/tsc.c).  Generous on purpose -- it is there
 * for a counter that stopped, not to time anything.
 */
#define DELAY_TSC_PER_US_MAX	5000ULL
#define DELAY_BUDGET(us)	(4 * (uint64_t)(us) * DELAY_TSC_PER_US_MAX \
				 + (1ULL << 34))

/*
 * The ticks a counter at hz makes in us microseconds, rounded up, and in two
 * parts so that no product overflows: whole seconds, then what is left.
 */
static uint64_t
ticks_in(unsigned us, uint64_t hz)
{
	return (uint64_t)(us / 1000000) * hz +
	    ((uint64_t)(us % 1000000) * hz + 999999) / 1000000;
}

/*
 * The TSC, one processor at a time.  A thread can be moved between two of
 * its reads, and nothing promises that two processors' counters agree to the
 * cycle, so each read and the look at where it ran are made with preemption
 * off and the PAUSE between them with it on: a move closes one stretch and
 * starts the next from what the last one counted.  Linux's delay_tsc() does
 * the same, for the same reason.  Time spent preempted is counted when the
 * thread comes back on the processor it left, and not when it moves: either
 * way the wait is at least as long as asked (#679 -- this said it was never
 * counted).
 */
int
delay_tsc_us(unsigned us)
{
	uint64_t	hz = tsc_hz();
	uint64_t	cycles, start, now;
	int		cpu;

	if (hz == 0)
		return 0;
	cycles = ticks_in(us, hz);
	disable_preemption();
	cpu = cpu_number();
	start = rdtsc_ordered();
	while ((now = rdtsc_ordered()) - start < cycles) {
		enable_preemption();
		cpu_pause();
		disable_preemption();
		if (cpu_number() != cpu) {
			cycles -= now - start;
			cpu = cpu_number();
			start = rdtsc_ordered();
		}
	}
	enable_preemption();
	return 1;
}

/*
 * A counter that wraps, read a PAUSE apart with the differences added up, so
 * that no one difference comes near a wrap: 43 s for the HPET read 32 bits
 * wide at 100 MHz, 4.7 s for a 24-bit PM timer.  Every processor reads the
 * same counter, so a move changes nothing.
 *
 * #679: one count more than asked, because the first read can land just
 * before the counter moves, and then the first count is a sliver of one --
 * delay(1) on the PM timer's 3.58 MHz waited four counts, which can be
 * 0.84 us.  And bounded by DELAY_BUDGET: returns 0 if the counter stopped.
 */
static int
delay_on(uint64_t ticks, unsigned us, uint32_t (*read)(void),
	 uint32_t (*delta)(uint32_t from, uint32_t to))
{
	uint64_t	elapsed = 0;
	uint64_t	start = rdtsc_ordered();
	uint32_t	last = read();
	uint32_t	now;

	ticks++;
	while (elapsed < ticks) {
		if (rdtsc_ordered() - start > DELAY_BUDGET(us))
			return 0;
		cpu_pause();
		now = read();
		elapsed += delta(last, now);
		last = now;
	}
	return 1;
}

/*
 * #679: whether delay() may wait on the counter `ruler' names: the TSC's
 * calibration heard it count, no vote or watchdog has named it since, and no
 * wait on it ran out its budget.  rulers_get() answers for every ruler, the
 * ones the tables did not describe included: those are not present.
 */
static int hpet_ran_out, pmtimer_ran_out;

int
delay_counter_usable(unsigned ruler)
{
	const struct kernel_ruler *k = rulers_get(ruler);

	if (k == 0 || !k->present || !k->tsc.counted || k->dissents)
		return 0;
	if (ruler == RULER_HPET)
		return !hpet_ran_out;
	if (ruler == RULER_PM)
		return !pmtimer_ran_out;
	return 0;
}

static uint32_t
hpet_delta32(uint32_t from, uint32_t to)
{
	return to - from;
}

int
delay_hpet_us(unsigned us)
{
	if (!delay_counter_usable(RULER_HPET))
		return 0;
	if (!delay_on(ticks_in(us, hpet_hz()), us, hpet_read32,
		      hpet_delta32)) {
		hpet_ran_out = 1;
		return 0;
	}
	return 1;
}

int
delay_pmtimer_us(unsigned us)
{
	if (!delay_counter_usable(RULER_PM))
		return 0;
	if (!delay_on(ticks_in(us, PMTIMER_HZ), us, pmtimer_read,
		      pmtimer_delta)) {
		pmtimer_ran_out = 1;
		return 0;
	}
	return 1;
}

/*
 * With none of the three there is nothing to count a microsecond on, and
 * returning would be a wait that never happened.
 */
void
delay(int n)
{
	if (n <= 0)
		return;
	if (!delay_tsc_us((unsigned)n) && !delay_hpet_us((unsigned)n) &&
	    !delay_pmtimer_us((unsigned)n))
		panic("delay(%d): no TSC rate, and no HPET or PM timer the TSC's "
		      "calibration heard count and that counts still -- called "
		      "before the rulers were found, or every counter is gone "
		      "(#624, #679)", n);
}
