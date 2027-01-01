/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 *
 * A thread handed to an idle processor that prints (#849).
 *
 * The idle loop hands over the console's bytes and paints the screen, and its
 * processor is one that the scheduler hands threads to all the while.  A thread
 * that it is handed runs before the next byte and the next glyph, and what is
 * left goes on without that processor.
 *
 * Each arm leaves something for the idle loop to do and sleeps, so that the
 * loop of this processor begins it.  A callout looks at how far that has come,
 * from the clock's interrupt, between two bytes or glyphs, and wakes the thread
 * well before the end: so it is handed to its processor in the middle of the
 * printing, whatever a byte costs, and with one processor too.  What is asked
 * is how many more of them that processor's loop did before it ran -- the one
 * that it was at, and no other -- and not how long it waited, which is the
 * host's.
 *
 * [byte]  IP_LINES lines in the console's ring, that nobody has handed over.
 *
 * [left]  What [byte] left there is noted for the others as this processor goes
 *     to run the thread, and is handed over while that, which prints nothing,
 *     keeps its processor: within IP_LEFT_MS.  With no note they go on with it
 *     when one happens to wake up, within a second or so, and one that is awake
 *     at once: so the note itself is asked for, counted where it is made.
 *     None is due where another is at it as this one lets go, an idle processor
 *     that is awake or a thread that prints, and the console counts the times
 *     that nobody was: where it has not counted this one both are asked again,
 *     a tick later, for that processor to be asleep by then.  NOT ASKED with
 *     one processor, or where another was at it every time.
 *
 * [glyph] Rows of the screen marked as nobody knows them, to be painted whole,
 *     as many as take IP_PAINT_US at what a glyph has cost so far.  NOT ASKED
 *     with no framebuffer.
 *
 * An arm is asked again, IP_TRIES times at the most, where another idle
 * processor took it up, or where all was gone when the callout came: with a
 * clock that runs its callouts at the tick alone, ten milliseconds may be more
 * than it takes.
 */
#include <stdint.h>

#include <uros_development.h>

#if	UROS_DEVELOPMENT

#include <kern/callout.h>
#include <kern/cpu_number.h>
#include <kern/lock.h>			/* tick_pause */
#include <kern/misc_protos.h>		/* printf */
#include <kern/processor.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <mach/machine.h>		/* machine_slot[] */
#include <cpu/regs.h>			/* cpu_pause */
#include <ddb/cons.h>
#include <ddb/fbcons.h>
#include <ddb/idle_print_test.h>
#include <power_save.h>			/* machine_idle_pieces */
#include <time/tsc.h>

#define	IP_LINES	20
#define	IP_LOOK_US	100
#define	IP_LOOKS	20000		/* two seconds of them */
#define	IP_TRIES	5
#define	IP_LEFT_MS	2000
#define	IP_PAINT_US	4000

static struct callout		ip_call;
static int			ip_event;
static int			ip_cpu;
static unsigned			(*ip_left)(void);	/* of the arm */
static unsigned			ip_enough;	/* wake it at this much left */
static unsigned			ip_looks;
static volatile unsigned	ip_at_wake;
static volatile uint32_t	ip_done;	/* by this processor's loop */
static volatile uint32_t	ip_notes;	/* left on this processor */
static volatile uint32_t	ip_alone;	/* left by it, nobody at it */
static volatile int		ip_ours;	/* and it was at it */

static uint64_t			ip_glyphs0;
static unsigned			ip_cells;

static unsigned
ip_bytes_left(void)
{
	return cons_queued();
}

static unsigned
ip_glyphs_left(void)
{
	uint64_t	drawn = fbcons_glyphs() - ip_glyphs0;

	return drawn < ip_cells ? ip_cells - (unsigned) drawn : 0;
}

static void
ip_look(void *arg)
{
	(void) arg;
	if (ip_left() > ip_enough && ip_looks++ < IP_LOOKS) {
		callout_reset_on(&ip_call, IP_LOOK_US * 1000ULL, 0, ip_look,
				 (void *) 0, ip_cpu, C_DIRECT_EXEC);
		return;
	}
	ip_at_wake = ip_left();
	ip_done = machine_idle_pieces(ip_cpu);
	ip_notes = machine_idle_notes(ip_cpu);
	ip_alone = cons_idle_left_alone(ip_cpu);
	ip_ours = cons_idle_who() == ip_cpu;
	thread_wakeup((event_t) &ip_event);
}

/*
 * Sleep while the idle loop does what there is, `whole' of it, and be woken in
 * the middle.  True when it was asked; *more is how many the loop did since.
 */
static int
ip_sleep_through(unsigned (*how_much)(void), unsigned whole, unsigned *more)
{
	ip_left = how_much;
	ip_enough = whole - whole / 4;
	ip_looks = 0;
	callout_init(&ip_call);
	assert_wait((event_t) &ip_event, FALSE);
	callout_reset_on(&ip_call, IP_LOOK_US * 1000ULL, 0, ip_look,
			 (void *) 0, ip_cpu, C_DIRECT_EXEC);
	thread_block();
	*more = machine_idle_pieces(ip_cpu) - ip_done;
	(void) callout_drain(&ip_call);
	return ip_ours && ip_at_wake != 0;
}

static void
ip_queue_lines(void)
{
	static char	line[] = "idle_print_test: line 00, for the idle loop "
				 "to hand over a byte at a time (#849)\n";
	unsigned	i;

	for (i = 1; i <= IP_LINES; i++) {
		line[22] = (char) ('0' + i / 10);
		line[23] = (char) ('0' + i % 10);
		cons_queue_text(line);
	}
}

/* The microseconds that the ring takes to be empty, IP_LEFT_MS at the most. */
static uint64_t
ip_until_gone(uint64_t rate)
{
	uint64_t	t0 = rdtsc();

	while (cons_queued() != 0 && rdtsc() - t0 < IP_LEFT_MS * (rate / 1000))
		cpu_pause();
	return (rdtsc() - t0) / (rate / 1000000);
}

static int
ip_byte(uint64_t rate, int others, int *asked)
{
	unsigned	try, queued, did, whole = 0, left = 0, more = 0;
	uint64_t	us = 0;
	int		alone = 0, noted = 0, gone = 1, passed;

	for (try = 0; try < IP_TRIES; try++) {
		if (try != 0)
			tick_pause();
		ip_queue_lines();
		queued = cons_queued();
		if (!ip_sleep_through(ip_bytes_left, queued, &did))
			continue;
		whole = queued;
		left = ip_at_wake;
		more = did;
		if (!others || more > 1)
			break;
		alone = cons_idle_left_alone(ip_cpu) != ip_alone;
		noted = machine_idle_notes(ip_cpu) != ip_notes;
		us = ip_until_gone(rate);
		gone = cons_queued() == 0;
		if (alone || !gone)
			break;
	}
	if (left == 0) {
		printf("idle_print_test: [byte] NOT ASKED — in %u tries cpu "
		       "%d was not handing over the lines when a callout "
		       "looked, or had none left (#849)\n", IP_TRIES, ip_cpu);
		return 0;
	}
	passed = more <= 1;
	(*asked)++;
	printf("idle_print_test: [byte] cpu %d's idle loop was handing over %u "
	       "bytes, %u of them left when a thread was handed to it, and did "
	       "%u more before that ran%s (#849)\n", ip_cpu, whole, left, more,
	       passed ? "" : " -- WRONG, it waited for them");
	if (!others || !passed || (!alone && gone)) {
		printf("idle_print_test: [left] NOT ASKED — %s (#849)\n",
		       !others ? "one processor: nobody else to hand them "
				 "over" :
		       !passed ? "[byte] left them to nobody" :
		       "another was at it each time that this one let go");
		return passed;
	}
	(*asked)++;
	passed += noted && gone;
	printf("idle_print_test: [left] what cpu %d left, which kept a thread: "
	       "%s for the others, and %s %llu us on%s (#849)\n", ip_cpu,
	       noted ? "noted" : "not noted",
	       gone ? "handed over by one of them" : "still in the ring",
	       (unsigned long long) us,
	       noted && gone ? "" : " -- WRONG, they go on with it by chance");
	return passed;
}

/* Rows that take IP_PAINT_US to paint, by what a glyph has cost so far. */
static unsigned
ip_rows(uint64_t rate)
{
	uint64_t	glyphs = fbcons_glyphs(), rows;

	if (glyphs == 0)
		return fbcons_rows();
	rows = IP_PAINT_US * (rate / 1000000) /
	       (fbcons_cycles() / glyphs + 1) / fbcons_cols();
	return rows < 2 ? 2 :
	       rows > fbcons_rows() ? fbcons_rows() : (unsigned) rows;
}

static int
ip_glyph(uint64_t rate, int *asked)
{
	unsigned	try, rows, more = 0;

	if (!fbcons_present()) {
		printf("idle_print_test: [glyph] NOT ASKED — the kernel draws "
		       "on no screen (#849)\n");
		return 0;
	}
	rows = ip_rows(rate);
	ip_cells = rows * fbcons_cols();
	for (try = 0; try < IP_TRIES; try++) {
		ip_glyphs0 = fbcons_glyphs();
		fbcons_forget_rows(rows);
		if (ip_sleep_through(ip_glyphs_left, ip_cells, &more))
			break;
	}
	if (try == IP_TRIES) {
		printf("idle_print_test: [glyph] NOT ASKED — in %u tries cpu "
		       "%d was not painting when a callout looked, or had "
		       "painted all (#849)\n", IP_TRIES, ip_cpu);
		return 0;
	}
	(*asked)++;
	printf("idle_print_test: [glyph] cpu %d's idle loop was painting %u "
	       "glyphs, %u of them left when a thread was handed to it, and "
	       "did %u more before that ran%s (#849)\n", ip_cpu, ip_cells,
	       ip_at_wake, more,
	       more <= 1 ? "" : " -- WRONG, it waited for them");
	return more <= 1;
}

void
idle_print_test(void)
{
	uint64_t	rate = tsc_hz();
	int		asked = 0, passed = 0, others = 0, c;

	if (rate == 0) {
		printf("idle_print_test: NOT ASKED — the TSC has no rate, and "
		       "how long is asked of it (#849)\n");
		return;
	}
	printf("idle_print_test: starting: a thread handed to an idle "
	       "processor that prints (#849)\n");
	ip_cpu = thread_bind_here();	/* where the tests after it run too */
	for (c = 0; c < NCPUS; c++)
		others += c != ip_cpu && machine_slot[c].is_cpu &&
			  machine_slot[c].running;

	passed += ip_byte(rate, others, &asked);
	passed += ip_glyph(rate, &asked);

	thread_bind(current_thread(), PROCESSOR_NULL);
	printf("idle_print_test: %d of %d arms passed%s (#849)\n", passed,
	       asked, passed == asked ? "" : " -- WRONG");
}

#endif	/* UROS_DEVELOPMENT */
