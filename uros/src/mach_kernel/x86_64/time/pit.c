/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 *
 * The 8254 interval timer, used only as a ruler (#409).
 */

#include <stdint.h>

#include <cpu/regs.h>
#include <time/pit.h>
#include <time/rulers.h>
#include <time/tsc.h>

#define PIT_CHANNEL0	0x40
#define PIT_CHANNEL2	0x42
#define PIT_COMMAND	0x43

/*
 * The port that gates channel 2 and connects it to the speaker.  Bit 0 is
 * the gate — the counter does not count while it is clear — and bit 1 is the
 * speaker itself.  Bit 5 is the counter's output, which is what says the
 * countdown has finished, and it is read-only.
 */
#define PIT_GATE_PORT	0x61
#define PIT_GATE_ENABLE	0x01
#define PIT_SPEAKER_ON	0x02
#define PIT_OUTPUT	0x20

/*
 * Channel 2, access both bytes, mode 0, binary.
 *
 * Mode 0 is "interrupt on terminal count", which despite the name raises no
 * interrupt here — channel 2 has no interrupt line.  What it does is hold the
 * output low while counting and take it high when the count reaches zero,
 * which is precisely the one-shot edge this needs and is the only mode that
 * gives it.  The periodic modes keep reloading and never produce a lasting
 * edge to poll for.
 */
#define PIT_MODE0_CH2	0xB0

/*
 * Channel 0, access both bytes, mode 2, binary.
 *
 * Mode 2 is the rate generator: it reloads itself and pulses the output each
 * time the count expires, which is one interrupt per period and nothing to
 * re-arm. Mode 3 halves the count and produces a square wave instead, which
 * is the same rate expressed differently and one more thing to get wrong.
 */
#define PIT_MODE2_CH0	0x34

/*
 * #679: how long a wait on the 8254 may take before the 8254 is given up: the
 * budget every calibration gives a ruler (time/tsc.c and cpu/lapic.c pass the
 * same 2^34 to ruler_calibrate()), in TSC counts, which need no rate.  About
 * six seconds at 3 GHz -- far past any count the channel can hold, 54.9 ms,
 * and still an end.
 */
#define PIT_BUDGET	(1ULL << 34)

/*
 * #679: the reason a wait ran out, set by the first one that did and never
 * cleared.  An 8254 whose output did not follow its count once is not waited
 * on again, so a machine without one pays the budget once, not at every
 * window of every self-test.
 */
static const char *pit_ran_out;

const char *pit_refusal(void)
{
	const struct kernel_ruler *k = rulers_get(RULER_8254);

	if (pit_ran_out)
		return pit_ran_out;
	/*
	 * The calibration read channel 2 back against the TSC before any of
	 * the self-tests that wait on it (time/tsc.c), so whether it counts,
	 * and at the rate the other rulers count, is already known: a channel
	 * that never moved through a span counted nothing (time/ruler.h), and
	 * one the vote named disagreed.  One whose runs only failed to agree
	 * on a median still counts, and its windows are windows.  Under QEMU's
	 * pit=off the ports read all ones -- a counter that never moves, and
	 * an output already high, so every wait would return at once and
	 * every window be empty.
	 */
	if (!k->tsc.counted)
		return "the 8254's channel 2 did not count when the TSC's"
		       " calibration read it back";
	if (k->dissents)
		return "the 8254 disagreed with the other rulers at the TSC's"
		       " calibration";
	return 0;
}

int pit_delay_us(unsigned us)
{
	uint32_t count = ((uint64_t)PIT_HZ * us) / 1000000u;
	uint64_t start;
	uint8_t gate;

	/*
	 * Sixteen bits, and a zero count means 65536 rather than nothing — so
	 * both ends are refused rather than wrapped into a plausible answer.
	 */
	if (us == 0 || us > PIT_MAX_US || count == 0 || count > 0xFFFF)
		return 0;

	/* #679: an 8254 that does not count is not waited on (pit.h). */
	if (pit_refusal() != 0)
		return 0;

	/*
	 * Gate off first, so the counter is not running while it is being
	 * loaded, and the speaker off with it: a calibration has no business
	 * being audible.
	 */
	gate = inb(PIT_GATE_PORT);
	gate = (gate & ~(PIT_GATE_ENABLE | PIT_SPEAKER_ON));
	outb(PIT_GATE_PORT, gate);

	outb(PIT_COMMAND, PIT_MODE0_CH2);
	outb(PIT_CHANNEL2, (uint8_t)count);
	outb(PIT_CHANNEL2, (uint8_t)(count >> 8));

	/*
	 * And now the gate, which is the start.  Everything above happens with
	 * the counter stopped, so the interval being measured begins at this
	 * store and not at some point during the setup.
	 */
	outb(PIT_GATE_PORT, gate | PIT_GATE_ENABLE);
	start = rdtsc_ordered();

	/*
	 * Mode 0 holds the output low from the moment the count is loaded and
	 * raises it at terminal count, so this waits for the rising edge.
	 *
	 * 🔑 #679: BOUNDED, BECAUSE THE TWO REASONS FOR NO BOUND ARE GONE.  It
	 * had none on purpose: a bound needs a clock, and this was what built
	 * the clock -- and if the 8254 did not count, the boot stopped here
	 * with the calibration's line last on the wire.  Since #508 neither
	 * holds.  The calibrations read the 8254 back and bound every run by
	 * the TSC (time/ruler.c), and what waits here now are self-tests, all
	 * after the calibration and all before the screen exists: on a board
	 * whose firmware gates the 8254, and with no serial port, that was a
	 * black screen and no line.  Linux met it on Skylake and Apollo Lake,
	 * c8c4076723da ("x86/timer: Skip PIT initialization on modern
	 * chipsets").  So the TSC bounds this wait as it bounds the rulers,
	 * and a wait that runs out says why, once, for every caller after it.
	 */
	while ((inb(PIT_GATE_PORT) & PIT_OUTPUT) == 0) {
		if (rdtsc_ordered() - start > PIT_BUDGET) {
			outb(PIT_GATE_PORT, gate);
			pit_ran_out = "the 8254's output never rose, 2^34 TSC"
				      " counts after its count began";
			return 0;
		}
	}

	outb(PIT_GATE_PORT, gate);
	return 1;
}

int pit_periodic_start(unsigned hz)
{
	uint32_t count;

	if (hz == 0)
		return 0;

	count = PIT_HZ / hz;

	/*
	 * Zero means 65536 to the counter, so a rate too slow to express wraps
	 * to the fastest one available rather than to nothing — refused, since
	 * a signal generator running sixty times faster than asked would be a
	 * test that passes for the wrong reason.
	 */
	if (count == 0 || count > 0xFFFF)
		return 0;

	outb(PIT_COMMAND, PIT_MODE2_CH0);
	outb(PIT_CHANNEL0, (uint8_t)count);
	outb(PIT_CHANNEL0, (uint8_t)(count >> 8));
	return 1;
}

void pit_periodic_stop(void)
{
	/*
	 * Back to a one-shot with the longest count there is. Mode 2 reloads
	 * for ever, so leaving it programmed would leave a device raising an
	 * interrupt through every test that comes after this one; mode 0 runs
	 * down once and then holds its output high with nothing more to say.
	 */
	outb(PIT_COMMAND, 0x30);		/* channel 0, both bytes, mode 0 */
	outb(PIT_CHANNEL0, 0xFF);
	outb(PIT_CHANNEL0, 0xFF);
}

/*
 * Channel 2 as a ruler that is READ rather than waited on (#508).
 *
 * pit_delay_us() times an interval by programming the channel and polling its
 * output, so everything it does before the gate opens -- six port accesses --
 * sits inside a caller's TSC interval and outside the 8254's.  Under an
 * emulator each of those accesses can cost tens of microseconds, and phase 2
 * found the 8254 measuring the TSC 0.37% fast under KVM while three other
 * sources agreed with each other.  Here nothing is programmed during an
 * interval: the channel is started once, free-running, and read back.
 *
 * Mode 0 loaded with 0xFFFF: after terminal count the counter goes on
 * counting down from 0xFFFF, so it runs modulo 65536 -- a 16-bit ruler that
 * wraps every 54.9 ms, read through a latch so the two bytes belong to one
 * instant.
 */
#define PIT_LATCH_CH2	0x80	/* channel 2, counter latch */

void pit_ruler_start(void)
{
	uint8_t gate = inb(PIT_GATE_PORT) & ~(PIT_GATE_ENABLE | PIT_SPEAKER_ON);

	outb(PIT_GATE_PORT, gate);
	outb(PIT_COMMAND, PIT_MODE0_CH2);
	outb(PIT_CHANNEL2, 0xFF);
	outb(PIT_CHANNEL2, 0xFF);
	outb(PIT_GATE_PORT, gate | PIT_GATE_ENABLE);
}

uint16_t pit_ruler_read(void)
{
	uint8_t lo, hi;

	outb(PIT_COMMAND, PIT_LATCH_CH2);
	lo = inb(PIT_CHANNEL2);
	hi = inb(PIT_CHANNEL2);
	return (uint16_t)((hi << 8) | lo);
}

void pit_ruler_stop(void)
{
	outb(PIT_GATE_PORT,
	     inb(PIT_GATE_PORT) & ~(PIT_GATE_ENABLE | PIT_SPEAKER_ON));
}

static uint64_t pit_read_up(void)
{
	return (uint16_t)~pit_ruler_read();
}

const struct ruler pit_read_back = { pit_read_up, 0xffff, PIT_HZ };

