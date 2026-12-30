/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 */

/*
 * cons_cost.c — what one line on the console costs, said once per boot (#551)
 *
 * Nothing in the tree recorded what a kernel printf costs, which is how 9.6
 * million cycles inside a trap were read as a defect in the trap: the whole
 * of it was a 55-byte diagnostic leaving a polled UART at the DEVICE's pace,
 * under printf_lock with interrupts masked.  So the cost is measured on every
 * boot and written into the log beside the numbers it explains, on the
 * accelerator and the machine they were taken on -- which is the only place a
 * figure like this means anything (#516).
 *
 * Five lines of one length, two medians, and two numbers the line alone would
 * hide.
 *
 * 🔑 THE SECOND MEDIAN IS THE WINDOW (#567), and the old number is quoted
 * beside it in the line itself rather than left in a commit message: before
 * the console kept a ring, the whole of a line's cost was spent inside
 * printf_lock with preemption off and interrupts masked, so what the window
 * USED TO BE is the first figure on the line.  A reader comparing a log from
 * before this change with one from after needs both, and only one of them is
 * measurable on any given boot.
 *
 * ⚠️ The DEVICE's pace, and not the wire's: under an accelerator there is no
 * wire, and the two are not even the same order -- 83 us a byte under KVM
 * against the 87 us that 8N1 at the 115200 baud boot.S now programs takes on
 * a real line (#567; it was 260 at 38400, and 115200 is a decision made in
 * boot.S and repeated in grub.cfg).  Which of them a boot measured is decided
 * by what it booted on, which is why the conditions block beside this line is
 * part of the number (#516).
 *
 *   - the most polls a healthy byte spent waiting for the transmitter, beside
 *     the bound cons_putc() gives up at.  The bound is in polls, and a poll is
 *     a different length of time on every accelerator and every machine; this
 *     is how one that brings the two close is seen before it starts losing
 *     bytes, and how the number in cons.h was chosen in the first place.
 *
 *   - how many bytes that bound has dropped so far.  Zero on a healthy port;
 *     and on a log with holes in it, the first fact its reader needs.
 *
 * NOT ASKED (#563) for the time when the TSC is not calibrated: the cycles are
 * still a number and are still printed, but a microsecond figure without a
 * ruler would be a guess wearing a unit.
 */

#include <stdint.h>

#include <kern/misc_protos.h>
#include <ddb/cons.h>
#include <ddb/fbcons.h>
#include <ddb/cons_cost.h>
#include <time/tsc.h>

#define COST_LINES	5

/* The median of five: insertion sort, then the middle one. */
static uint64_t
cost_median(uint64_t v[COST_LINES])
{
	unsigned i, j;

	for (i = 1; i < COST_LINES; i++)
		for (j = i; j > 0 && v[j - 1] > v[j]; j--) {
			uint64_t t = v[j];

			v[j] = v[j - 1];
			v[j - 1] = t;
		}
	return v[COST_LINES / 2];
}

void
cons_cost_report(void)
{
	/*
	 * 47 bytes with the newline: the length #551 was measured at, so the
	 * figure here and the figure there are the same unit.
	 */
	static const char line[] =
		"console: this line is timed, five times (#551)\n";
	uint64_t	took[COST_LINES];
	uint64_t	hold[COST_LINES];
	uint64_t	t0, w0, p0, painted, hz, med, med_hold, us, ns_byte,
			ns_hold;
	unsigned	i, len, peak, dropped;

	len = sizeof line - 1;

	cons_tx_spins_reset();
	for (i = 0; i < COST_LINES; i++) {
		w0 = cons_wire_cycles();
		p0 = fbcons_paint_cycles();
		t0 = rdtsc_ordered();
		printf("%s", line);
		took[i] = rdtsc_ordered() - t0;

		/*
		 * What this line spent handing bytes to the port, which since
		 * #567 is outside printf_lock.  The rest is the WINDOW: the
		 * part of a printf in which this processor cannot be
		 * rescheduled and, on this target, takes no interrupt (#528).
		 *
		 * ⚠️ Subtracted and not measured directly, so it carries
		 * whatever the drain's own two rdtsc's cost; that is tens of
		 * cycles against a device that costs tens of thousands.  And
		 * with the ring not armed -- the #567 ablation, or i386 --
		 * cons_wire_cycles() never moves and the window is the whole
		 * line, which is exactly what it was.
		 *
		 * #1147: and what it spent painting the screen, which is
		 * outside the window too: after the line is in the ring, with
		 * interrupts as the writer had them.  The glyphs were drawn in
		 * the wire's drain until then, and counted with the wire.  The
		 * sum is every processor's, and an idle one may paint this
		 * line while this one waits for it, both counted: so never
		 * more than what is left of the line.
		 */
		hold[i] = took[i] - (cons_wire_cycles() - w0);
		painted = fbcons_paint_cycles() - p0;
		hold[i] -= painted < hold[i] ? painted : hold[i];
	}

	med = cost_median(took);
	med_hold = cost_median(hold);

	peak = cons_tx_spins_high();
	dropped = cons_tx_dropped();
	hz = tsc_hz();

	if (hz == 0) {
		printf("UrMach x86-64: console: a %u-byte line costs %llu "
		       "cycles, of which %llu is the window — before #567 the "
		       "window was ALL of it — and NOT ASKED for the time, no "
		       "calibrated TSC; the slowest byte polled %u times of "
		       "%u allowed, %u bytes dropped so far (#551, #567)\n",
		       len, (unsigned long long) med,
		       (unsigned long long) med_hold, peak, CONS_THRE_SPINS,
		       dropped);
	} else {
		us = med * 1000000ULL / hz;
		ns_byte = med * 1000000000ULL / hz / len;
		ns_hold = med_hold * 1000000000ULL / hz / len;
		printf("UrMach x86-64: console: a %u-byte line costs %llu "
		       "cycles = %llu us, %llu ns a byte, of which %llu ns a "
		       "byte is the WINDOW where this processor cannot be "
		       "rescheduled — before #567 the window was ALL of it; "
		       "the slowest byte polled %u times of %u allowed, %u "
		       "bytes dropped so far (#551, #567)\n",
		       len, (unsigned long long) med, (unsigned long long) us,
		       (unsigned long long) ns_byte,
		       (unsigned long long) ns_hold, peak, CONS_THRE_SPINS,
		       dropped);
	}

}

/*
 * Where the bytes of this boot were actually handed to the port (#567).
 *
 * 🔴 Printed rather than assumed, because a drain nobody ever reaches is not
 * support.  The tick's and the idle loop's is the one with no other caller to
 * prove it: it exists for the bytes a writer had to leave behind because
 * another processor held the port, so a boot in which it never fires is a
 * boot in which that never happened -- which is a fact a reader should be
 * shown rather than have to go looking for.
 *
 * ⚠️ At the END of the run and not beside the cost line, which is printed a
 * few lines into setup_main and would report a boot that has barely started
 * -- and in particular before there has been a single tick to drain anything.
 *
 * 🔑 AND THE KERNEL CANNOT KNOW WHICH MOMENT IS THE END.  This is the final
 * copy, said ONCE, by halt_cpu(): a panic (after the panicking processor's
 * message), a self-test that halts because the boot WAS the test, an
 * operator's halt.  An ordinary run has no such moment -- the harness stops
 * a kernel that has nothing left to do rather than waiting for it to halt --
 * so the quiet census says the same counts with each of its reports and when
 * it fires, one line each (cons_ring_so_far, below).  #599: the census used
 * to say this copy itself, once, and a census whose first report came after
 * it fired said none (found in review).
 *
 * ⚠️ A plain word and no atomic, so two processors halting together can both
 * print it.  That is the right way round for a report: a line said twice is a
 * reader's mild confusion, a line lost to a failed exchange is a boot with no
 * answer at all.  #702: and each copy is said inside the console's report, so
 * that two copies come one after the other.  In an orderly halt every
 * processor comes here, and under TCG three or four of them did (#707's and
 * #736's merge tests, entry 21): whole lines while printf_lock kept them
 * apart, a byte of each in turn once report_printf() went without it.
 */
static int	cons_ring_said;

/*
 * 🔴 NOT printf() (#702).  This copy is said inside the halting processor's
 * report, and printf() takes printf_lock -- which a processor waiting for that
 * same report can hold: once panic() has turned the ring off, its line goes to
 * the wire a byte at a time, and each byte waits for the report.  The report
 * waited for the lock, the lock's holder for the report, and when
 * CONS_REPORT_CYCLES ran out every stopped processor said its own report at
 * once; this copy and the panicking processor's backtrace never came.  So the
 * lines are formatted here and go out through cons_putc_wire(), which waits
 * only with a bound, as trap.c's backtraces do.
 */
static void
report_putc(char c)
{
	cons_putc_wire(c);
}

static void
report_printf(const char *fmt, ...)
{
	va_list	ap;

	va_start(ap, fmt);
	_doprnt(fmt, &ap, report_putc, 16);
	va_end(ap);
}

/*
 * What the framebuffer drew as ■ instead of itself (#661), in the words the
 * census line uses too, "N without a glyph".  For the reader of a log, and for
 * 661-em-dash-no-glyph, which catches its ablation by this count: the harness
 * does not read it.  run-x86_64.sh judges every line of the log against the
 * font's table (scripts/fbcons-no-glyph.py), because a count taken at the
 * last report never saw a line printed after it -- entry 9's warning sign.
 * Bytes that were not UTF-8 are as broken on the wire as here, and are only
 * counted.
 *
 * ⚠️ One call a line, never pieces: another processor's line can come
 * between two calls, and a line carrying two writers' output fails the run on
 * its own (#578).  And not sprintf() into a buffer, which takes a lock this
 * report, said on the way down, must not wait for (#655).
 */
static void
fbcons_replaced_report(void)
{
	uint32_t first;
	uint32_t n = fbcons_no_glyph(&first);

	if (n == 0)
		report_printf("UrMach x86-64: console: the framebuffer drew "
			      "every character it was handed: 0 without a "
			      "glyph, %u not UTF-8 (#661)\n",
			      fbcons_not_utf8());
	else
		report_printf("UrMach x86-64: console: the framebuffer drew ■ "
			      "for %u without a glyph (the first U+%04X), %u "
			      "not UTF-8 (#661)\n", n, first,
			      fbcons_not_utf8());
}

void
cons_ring_report(void)
{
	uint64_t hz;

	if (cons_ring_said)
		return;
	cons_ring_said = 1;

	/*
	 * #702: one processor's copy at a time, and no other processor's byte
	 * inside it (#659).  A panic's halting processor holds the report
	 * already, around its backtrace, and takes it again here; an orderly
	 * halt holds none until this.
	 */
	cons_report_begin();

	/*
	 * And the other output, beside the wire's figures rather than
	 * anywhere else (#568).  Two outputs with one cost recorded is how a
	 * reader concludes the wrong thing about the one that was not.
	 *
	 * ⚠️ The initial clear IS in these numbers, on purpose.  Painting the
	 * screen black is the largest single thing this console ever does --
	 * one glyph per cell, eight thousand of them on a 1280x800 panel --
	 * and a per-glyph figure that quietly left it out would describe a
	 * console nobody runs.
	 */
	if (!fbcons_present()) {
		report_printf("UrMach x86-64: console: no framebuffer was "
			      "drawn on this boot — COM1 was the only output "
			      "there was (#568)\n");
	} else {
		uint64_t g = fbcons_glyphs();
		uint64_t cyc = fbcons_cycles();

		hz = tsc_hz();
		if (hz == 0 || g == 0)
			report_printf("UrMach x86-64: console: the "
				      "framebuffer drew %llu glyphs in %llu "
				      "cycles on a %ux%u screen, %llu scrolls "
				      "— NOT ASKED for the time, no "
				      "calibrated TSC (#568)\n",
				      (unsigned long long) g,
				      (unsigned long long) cyc, fbcons_cols(),
				      fbcons_rows(),
				      (unsigned long long) fbcons_scrolls());
		else
			report_printf("UrMach x86-64: console: the "
				      "framebuffer drew %llu glyphs in %llu "
				      "cycles = %llu ns a glyph on a %ux%u "
				      "screen, %llu scrolls (#568)\n",
				      (unsigned long long) g,
				      (unsigned long long) cyc,
				      /*
				       * 🔴 DIVIDED BY THE GLYPHS FIRST.  cyc is
				       * the whole boot's: 5.7e10 under KVM,
				       * and multiplying that by a billion
				       * overflows a 64-bit unsigned and
				       * reported 223 ns for a glyph that costs
				       * 9600.  A number that is forty times
				       * too small, on the line whose job is to
				       * say what this console costs.
				       */
				      (unsigned long long)
				      ((cyc / g) * 1000000000ULL / hz),
				      fbcons_cols(), fbcons_rows(),
				      (unsigned long long) fbcons_scrolls());
		fbcons_replaced_report();
	}

	report_printf("UrMach x86-64: console: over this boot the ring was "
		      "handed over %u times by the thread that printed, %u by "
		      "an idle processor, %u on the way down; %u "
		      "writers paid for room, %u bytes are still queued "
		      "(#567)\n", cons_drains(CONS_DRAIN_WRITER),
		      cons_drains(CONS_DRAIN_DEFERRED),
		      cons_drains(CONS_DRAIN_DOWN), cons_backpressure(),
		      cons_queued());
	if (cons_ahead() != 0)
		report_printf("UrMach x86-64: console: %u bytes went to the "
			      "wire ahead of some that were queued -- WRONG, "
			      "two lines are mixed (#849)\n", cons_ahead());
	cons_report_end();
}

/*
 * The same counts so far, for the quiet census (#599): one line, beginning
 * with the caller's lead, taken at each of its reports and when it fires.
 *
 * ⚠️ Counts only, and none of this file's usual words.  The census says one
 * of these at every doubling of processor 0's idle passes, so its number
 * depends on how long a run lasts; the harness counts "UrMach x86-64:" lines
 * as self-tests and "NOT ASKED" lines as questions the machine could not
 * pose, and each copy in the final report's form added two of the first per
 * doubling, and one of the second on a boot with a framebuffer whose glyph
 * time it could not give -- no calibrated TSC, or no glyph drawn (found in
 * review).  The time a glyph takes is the final copy's.
 *
 * ⚠️ Not the run's figures, unless the census fired on a machine that had
 * gone quiet: a run the harness ends between two doublings has console work
 * after the last copy that no copy counts.
 */
void
cons_ring_so_far(const char *lead, int log_only)
{
	/* #920: log_only for the census's reports as the machine goes idle,
	 * which nobody reads on a healthy boot; the census proper is drawn */
	if (!fbcons_present())
		printf_log_only_if(log_only, "%sconsole so far: ring handed over %u/%u/%u times "
		       "(writer/idle/way down), %u writers paid for "
		       "room, %u bytes queued; no framebuffer (#567)\n", lead,
		       cons_drains(CONS_DRAIN_WRITER),
		       cons_drains(CONS_DRAIN_DEFERRED),
		       cons_drains(CONS_DRAIN_DOWN), cons_backpressure(),
		       cons_queued());
	else {
		uint32_t first;
		uint32_t n = fbcons_no_glyph(&first);

		/* #661: the count above, for the reader; the harness reads the log. */
		if (n == 0)
			printf_log_only_if(log_only,
			       "%sconsole so far: ring handed over %u/%u/%u "
			       "times (writer/idle/way down), %u "
			       "writers paid for room, %u bytes queued; "
			       "framebuffer %llu glyphs, %llu scrolls, 0 without "
			       "a glyph, %u not UTF-8 (#567, #568, #661)\n",
			       lead, cons_drains(CONS_DRAIN_WRITER),
			       cons_drains(CONS_DRAIN_DEFERRED),
			       cons_drains(CONS_DRAIN_DOWN),
			       cons_backpressure(), cons_queued(),
			       (unsigned long long) fbcons_glyphs(),
			       (unsigned long long) fbcons_scrolls(),
			       fbcons_not_utf8());
		else
			printf_log_only_if(log_only,
			       "%sconsole so far: ring handed over %u/%u/%u "
			       "times (writer/idle/way down), %u "
			       "writers paid for room, %u bytes queued; "
			       "framebuffer %llu glyphs, %llu scrolls, %u "
			       "without a glyph (the first U+%04X), %u not "
			       "UTF-8 (#567, #568, #661)\n",
			       lead, cons_drains(CONS_DRAIN_WRITER),
			       cons_drains(CONS_DRAIN_DEFERRED),
			       cons_drains(CONS_DRAIN_DOWN),
			       cons_backpressure(), cons_queued(),
			       (unsigned long long) fbcons_glyphs(),
			       (unsigned long long) fbcons_scrolls(),
			       n, first, fbcons_not_utf8());
	}

	/*
	 * #1147: and how the console was served.  The panel is never painted
	 * with interrupts masked once a thread has run, the way down's apart,
	 * and no interrupt handler drains the ring for others: the screen's
	 * time is a device's, and paid there it is paid with the processor's
	 * clock stopped -- the tick's drain paid it so, and stopped the clock
	 * for up to 13.6 s.  Drawn when it is WRONG, as every verdict is (#920).
	 */
	{
		uint64_t paints, masked;
		unsigned handlers = cons_drains_in_interrupt();

		fbcons_paint_counts(&paints, &masked);
		printf_log_only_if(log_only && masked == 0 && handlers == 0,
		       "%sthe panel painted %llu times so far, %llu with "
		       "interrupts masked once a thread had run; the ring "
		       "drained by %u interrupt handlers%s (#1147)\n", lead,
		       (unsigned long long) paints, (unsigned long long) masked,
		       handlers, masked == 0 && handlers == 0 ? "" :
		       " -- WRONG: the console paid with a processor's clock "
		       "stopped");
	}

	/*
	 * #1109: and how often the display stopped decoding under it, as its
	 * regions are measured: a time that is long says who held it there, and
	 * one that does not end why the screen says no more.
	 */
	if (fbcons_present()) {
		uint64_t times, longest, lost, us = tsc_hz() / 1000000;
		int dark = fbcons_dark_counts(&times, &longest, &lost);

		printf_log_only_if(log_only && !dark && lost == 0,
		       "%sthe display stopped decoding %llu times so far, for "
		       "%llu us at the longest%s; %llu glyphs drawn on it "
		       "then%s (#1109)\n", lead, (unsigned long long) times,
		       (unsigned long long) (us != 0 ? longest / us : 0),
		       dark ? ", and has not begun again" : "",
		       (unsigned long long) lost, lost == 0 ? "" :
		       " -- WRONG: they are on no panel");
	}
}
