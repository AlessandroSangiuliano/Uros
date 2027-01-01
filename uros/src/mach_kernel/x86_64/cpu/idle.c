/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 *
 * What a processor with nothing to do does (#461).
 *
 * Until this file the answer was "spin".  <x86_64/power_save.h> answered
 * POWER_SAVE 0, which was the honest answer while there was no idle path here
 * at all -- and the header said so, and said it would flip in the same change
 * that gave the target one.  This is that change: the application processors
 * are in the scheduler now, and three of them turning a `pause' loop at full
 * rate is not a machine at rest.
 *
 * ── THE ONE THING THAT CAN GO WRONG ──────────────────────────────────
 *
 * A waiting processor wakes for what its wait listens to and for nothing
 * else, so the scheduler has to wake it when it gives it work.  Between the
 * wake and the wait there is a window: the idle loop finds nothing to run, the
 * dispatcher publishes a thread and wakes it, and only then does the processor
 * wait -- for a wake that has already come and gone.  It sleeps until
 * something else happens to it.  On an otherwise idle machine that was its next
 * tick, and since #1026 it has none: nothing has to come.
 *
 * ── THE WORD (#738) ─────────────────────────────────────────────────
 *
 * Each processor has one word, alone on its monitor line, that it writes as
 * it goes to wait and that a waker exchanges as it gives it work:
 *
 *   RUNNING	not polling and not waiting: running a thread, or in its idle
 *		loop outside the poll and the wait -- the reports, the
 *		scheduler's loop, whatever takes its time there.  The waker
 *		sends nothing: the loop reads next_thread before it polls or
 *		waits.
 *   POLLING	in the poll before the wait, which reads the word, next_thread,
 *		the run queues and the ASTs between PAUSEs, and nothing else.
 *		The exchange is the whole wake.
 *   MWAIT	waiting in MWAIT, with this word's line armed by MONITOR.  The
 *		exchange is a store to that line, and the store ends the wait.
 *   HALTED	waiting in HLT, or about to, with interrupts off.  No store ends
 *		that: the waker sends the AST vector, an IPI.
 *
 * Two halves close the window, and they are the two halves of a Dekker pair:
 *
 *   this side	 writes MWAIT or HALTED into its word with a locked exchange,
 *		 and only then reads again the places work can appear, and the
 *		 word.  The read is the point: if the dispatcher published before
 *		 the exchange, this sees it and does not wait.
 *
 *   that side	 publishes the work, and only then exchanges the word for
 *		 RUNNING.  If it publishes after this side's read, this side's
 *		 state is already in the word, and the exchange finds it: a store
 *		 into a monitored line, or HALTED and the IPI.
 *
 * Each side's exchange is its fence.  x86 keeps stores in order and loads in
 * order, and it does NOT keep a store ahead of a later load -- exactly the
 * ordering both halves depend on.  A locked instruction is ordered with every
 * load and store around it (SDM 325462-093US, Vol. 3A 11.2.2), so the exchange
 * that writes the word is the barrier as well: a fence beside it would be
 * decoration.
 *
 * And the halt itself is `sti; hlt' as one step, because x86 does not
 * recognise an interrupt between those two instructions.  Enabling and then
 * halting as two statements would reopen the window inside the code that
 * exists to close it.
 */

#include <stdint.h>

#include <kern/ast.h>			/* need_ast */
#include <kern/cpu_number.h>
#include <kern/processor.h>
#include <kern/thread.h>		/* THREAD_NULL */
#include <cpu/quiet_census.h>		/* #476: who never ran */
#include <mach/machine.h>		/* machine_info.avail_cpus */

#include <cpu/ipi.h>
#include <cpu/regs.h>
#include <time/clock_event.h>	/* #461: say what the ticks recorded */
#include <cpu/smp.h>			/* real_ncpus */
#include <power_save.h>
#include <sync/atomic.h>		/* #738: the word's exchange */
#include <cpu/percpu.h>		/* #526: raised_by, raised_on */
#include <kern/cpu_data.h>		/* #849: interrupt_level */
#include <ddb/cons.h>			/* #849: cons_idle */
#include <cpu/spl.h>			/* #526: splget */
#include <ddb/ksym.h>			/* #526: the raise, by name */
#include <kern/misc_protos.h>		/* printf */
#include <trap/trap.h>			/* #617: thread_return_ast_report */
#include <boot/bootarg.h>		/* #738: idle_hlt= */
#include <time/tsc.h>			/* #738: the poll's length */

/*
 * How long a processor that has run out of work polls before it waits (#738).
 *
 * Not zero, because entering and leaving a wait is not free and a processor
 * that is about to be given work would pay it for nothing.  Not long, because
 * the poll is a processor kept awake for a thread that is not coming.  What it
 * buys is the case where work arrives within a few microseconds of the last
 * thread blocking, which is the common shape in a microkernel where a server
 * replies almost immediately.
 *
 * As long as the passes it replaces, until the A/B chooses (the issue's last
 * box): before it, a processor made 64 fruitless passes of the scheduler's
 * idle loop, and on omen at -smp 2 an application processor's 62 middle ones
 * took a median of 19864 TSC ticks under KVM and 23117 with cpu-pm=on -- 7 and
 * 8 us at its 2.81 GHz -- and 243566 under TCG; the boot processor's, which
 * counted the census on each pass, about 60000.  In time, because a PAUSE is
 * not one: the same machine took 50 TSC ticks a PAUSE under KVM and 113 with
 * cpu-pm=on, and Intel's optimization manual gives a PAUSE about ten cycles
 * before Skylake and as many as 140 from it.  The TSC is read once in
 * IDLE_POLL_CLOCK_EVERY PAUSEs; where it has no rate -- tsc_hz() is zero once
 * the watchdog has withdrawn it -- the poll counts IDLE_POLL_SPINS PAUSEs,
 * eight microseconds at omen's 40 ns.
 *
 * idle_poll=N on the command line makes it N nanoseconds, for the A/B: 0
 * waits at once, the arm with MWAIT and no poll, and a value past a tick at
 * 100 Hz, which would make the poll a busy loop, is cut to one.  Where the TSC
 * has no rate the PAUSEs scale with it.
 */
#define IDLE_POLL_NS		8000
#define IDLE_POLL_NS_MAX	10000000ull
#define IDLE_POLL_CLOCK_EVERY	64
#define IDLE_POLL_SPINS		200
#define IDLE_POLL_SPENT		0xffffffffu	/* this stint's poll is over */

/*
 * #319: the processor set's run queue is one line that every processor's
 * enqueue writes, and idle processors reading it on every spin would take it
 * from the writers on every write -- so the poll reads it once in this many
 * PAUSEs, about as often as the scheduler's loop did once in 64 passes.
 */
#define IDLE_POLL_SET_EVERY	256

/*
 * The word's values (#738), as the comment at the top describes them and
 * <power_save.h> declares them for machine_idle_state()'s readers.  RUNNING is
 * zero, so a processor that has never been idle reads as running.
 */
#define IDLE_RUNNING		MACHINE_IDLE_RUNNING
#define IDLE_POLLING		MACHINE_IDLE_POLLING
#define IDLE_MWAIT		MACHINE_IDLE_MWAIT
#define IDLE_HALTED		MACHINE_IDLE_HALTED

/*
 * 🔴 THE WORD IS ALONE ON THE LARGEST MONITOR LINE (#738).
 *
 * MONITOR arms a line, not a word, and the SDM asks for the word to fit the
 * smallest monitor line and to be padded to the largest, CPUID.05H:EAX and
 * EBX, or wakes are missed or false (325462-093US, Vol. 3A 11.10.5): another
 * field on the line would end the wait every time it was written.  Those are
 * a processor's to say, and this array is laid out before any processor is
 * asked, so the padding is a bound the processor is held to: one whose
 * largest line is longer waits in HLT and says why (idle_choose()).
 *
 * And per processor by index rather than through %gs: the word is written by
 * OTHER processors, which reach a per-CPU block only through their own
 * segment base.  State that crosses processors lives where every processor
 * can address it.
 */
#define IDLE_WORD_LINE		128

struct idle_word {
	volatile uint32_t	state;
	uint8_t			pad[IDLE_WORD_LINE - sizeof(uint32_t)];
} __attribute__((aligned(IDLE_WORD_LINE)));

_Static_assert(sizeof(struct idle_word) == IDLE_WORD_LINE,
	       "struct idle_word is one monitor line");

static struct idle_word idle_word[NCPUS];

/* How a processor waits, chosen on its first wait (idle_choose()). */
#define IDLE_KIND_UNCHOSEN	0u
#define IDLE_KIND_HLT		1u
#define IDLE_KIND_MWAIT		2u
#define IDLE_KIND_MWAIT_FLUSH	3u	/* MWAIT, a CLFLUSH before MONITOR */

/*
 * What only the waiting processor writes: its passes, its waits, and #526's
 * report.  A line apart from its word, which wakers write, so that counting a
 * pass writes nothing to a line another processor reads or that MONITOR arms.
 */
struct idle_state {
	uint32_t		polled;		/* #738: PAUSEs, or IDLE_POLL_SPENT */
	uint32_t		kind;		/* #738: IDLE_KIND_* */
	uint64_t		naps;		/* times this one halted */
	uint64_t		mwaits;		/* #738: times it waited in MWAIT */
	uint32_t		said_level;	/* #526: said once */
	uint32_t		found_level;	/* #526: the first level found */
	uint64_t		found_by;	/* ... the raise that left it */
	void			*found_on;	/* ... and on which thread */
	uint32_t		levels_found;	/* #526: how many times */
	volatile uint32_t	shown;		/* #738: machine_idle_state()'s */
	uint64_t		poll_t0;	/* #738: the stint's poll began */
} __attribute__((aligned(64)));

_Static_assert(sizeof(struct idle_state) == 64,
	       "struct idle_state is one cache line");

static struct idle_state idle_state[NCPUS];

/*
 * What a processor's wakeups of idle processors found (#738), by what the
 * exchange read in the target's word, and what its cross-calls found there.
 * Written only by the waker, on lines of its own, so that counting writes
 * nothing to the target's word.
 */
struct idle_wakes {
	uint64_t	knocks;		/* HALTED: an IPI */
	uint64_t	polling;	/* POLLING: the exchange alone */
	uint64_t	mwait;		/* MWAIT: the exchange's store */
	uint64_t	running;	/* RUNNING: nothing, not waiting yet */
	uint64_t	own;		/* none: the target was this processor */
	uint64_t	call_polling;	/* a cross-call, POLLING: the store */
	uint64_t	call_mwait;	/* ... MWAIT: the store */
	uint64_t	call_halted;	/* ... HALTED: its interrupt */
	uint64_t	call_running;	/* ... RUNNING: its interrupt */
	uint8_t		pad[128 - 72];
} __attribute__((aligned(64)));

_Static_assert(sizeof(struct idle_wakes) == 128,
	       "struct idle_wakes is two cache lines");

static struct idle_wakes idle_wakes[NCPUS];

/*
 * #849: how a processor's idle loop looks for a thread to run while it does
 * something else: when it last looked, what it has done since, and the most and
 * the longest that it ever went without a look.  Written by that processor, but
 * for `given', which is whoever hands it a thread, and `notes', which threads
 * and handlers leave there too (machine_idle_note()).
 */
struct idle_look {
	uint64_t		at;		/* 0: it runs a thread */
	uint64_t		longest;	/* cycles between two looks */
	uint32_t		pieces;		/* since the last look */
	uint32_t		most;		/* between two */
	volatile uint64_t	given;		/* the thread it was handed */
	uint64_t		waited;		/* the longest that it did */
	uint32_t		done;		/* pieces, since boot */
	volatile uint32_t	notes;		/* left there, since boot */
	uint8_t			pad[64 - 56];
} __attribute__((aligned(64)));

_Static_assert(sizeof(struct idle_look) == 64,
	       "struct idle_look is one cache line");

#if	UROS_DEVELOPMENT
static struct idle_look	idle_look[NCPUS];
#endif

static volatile uint32_t	idle_noted;	/* machine_idle_note()'s */
static volatile uint32_t	idle_poked;	/* machine_idle_poke()'s wakes */

/*
 * 🔴 An idle processor whose level was above zero (#526).
 *
 * The idle loop used to restore the level it found -- `s = splsched(); ...
 * splx(s)' -- and a raised one was held for ever: each pass sampled it again
 * and restored it again.  At SPLHI that defers the processor's own tick, and
 * when that processor was the master, timeout_tick() never ran again and every
 * timed wait in the machine slept for good.  That is how #526's boots stopped,
 * read on a live kernel: processor 0 idle at 14, `s' = 14 in the idle loop's
 * frame, the tick pending, timeout_ticks frozen.
 *
 * The loop now waits at zero (kern/sched_prim.c).  What it found is still a
 * defect -- somebody left a level raised that the idle thread then inherited --
 * so it is recorded here with the raise from zero that splx() kept, and said
 * once by machine_idle(), at level zero.  Said, then mended: a mend alone would
 * let the boot go on and leave the path unknown.
 */
void
machine_idle_found_level(unsigned level)
{
	int			mycpu = cpu_number();
	struct idle_state	*st;
	struct percpu		*p = percpu();

	if (level == SPL0 || mycpu < 0 || mycpu >= NCPUS)
		return;

	st = &idle_state[mycpu];
	st->levels_found++;
	if (st->found_level != 0)
		return;				/* the first one is the one said */
	st->found_level = level;
	st->found_by = p->raised_by;
	st->found_on = p->raised_on;
}

static void
idle_say_level(int mycpu, struct idle_state *st)
{
	const char	*nm;
	uint64_t	off = 0;

	if (st->found_level == 0 || st->said_level)
		return;
	st->said_level = 1;

	nm = ksym_lookup_call(st->found_by, &off);
	if (nm != 0)
		printf("idle: processor %d went to wait at level %u, %u time(s) "
		       "so far -- WRONG; it was raised from zero by %s+0x%lx on "
		       "thread %p and never lowered (#526)\n", mycpu,
		       st->found_level, st->levels_found, nm,
		       (unsigned long) off, st->found_on);
	else
		printf("idle: processor %d went to wait at level %u, %u time(s) "
		       "so far -- WRONG; it was raised from zero at %p on thread "
		       "%p and never lowered (#526)\n", mycpu, st->found_level,
		       st->levels_found, (void *)(uintptr_t) st->found_by,
		       st->found_on);
}

/*
 * Every place work can appear, read again once the word says the wait (#738).
 * Not just next_thread: a thread may have been queued on this processor's own
 * run queue or on the set's without anyone going through the dispatch to an
 * idle processor at all, and an AST may be pending against this processor for
 * something that is not scheduling.  And the word itself: a waker that came
 * after this processor's exchange has written RUNNING there.
 */
static inline int
idle_nothing_to_do(int mycpu, processor_t me, uint32_t waiting)
{
	return idle_word[mycpu].state == waiting &&
	       me->next_thread == THREAD_NULL &&
	       me->runq.count == 0 &&
	       me->processor_set->runq.count == 0 &&
	       (need_ast[mycpu] & ~AST_SCHEDULING) == 0;
}

/*
 * #738: what the poll reads between PAUSEs -- the word, which a waker's
 * exchange changes, and what the scheduler's loop read on every pass: the
 * dispatch slot, this processor's run queue and its ASTs, and the set's run
 * queue once in IDLE_POLL_SET_EVERY PAUSEs (#319).  Any of them ends the poll,
 * and the scheduler's loop, back from machine_idle(), finds what it was.
 */
static inline int
idle_poll_nothing(int mycpu, processor_t me, uint32_t n)
{
	return idle_word[mycpu].state == IDLE_POLLING &&
	       me->next_thread == THREAD_NULL &&
	       me->runq.count == 0 &&
	       (need_ast[mycpu] & ~AST_SCHEDULING) == 0 &&
	       (n % IDLE_POLL_SET_EVERY != 0 ||
		me->processor_set->runq.count == 0);
}

/*
 * 🔴 THE IDLE LOOP PRINTED, AND A THREAD HANDED TO ITS PROCESSOR WAITED (#849).
 *
 * A processor with nothing to run says what its clock and the census have for
 * it, hands over the console's bytes and paints the screen, and while it does
 * it is PROCESSOR_IDLE: thread_setrun() hands it whatever wakes up, and that
 * waited for all of it, as nobody preempts an idle thread.  A scroll was 1.6 to
 * 3.1 ms on omen's metal, the census's report 68 ms on a GitHub runner -- where
 * the thread that gives the devices' slots back waited for it, and cap_test
 * found a table full (#1105).
 *
 * So the loop does all that a byte or a glyph at a time and looks here between
 * two (cons_idle(), fbcons_paint_row()); its own printf() only queues
 * (cons_flush()), a line or a few a pass (clock_event_report_piece(),
 * quiet_census_pass()).  What is left when a thread comes is for the next
 * processor that has nothing to run.
 *
 * ⚠️ AND NOT ON THE WAY DOWN.  A loop that panics does not come back to what it
 * leaves, and no other processor will: it says it all, and draws it, whoever
 * waits for its processor (cons_async_set(0)).
 *
 * The thread's own binding says which processor it is, and not cpu_number():
 * the loop has its interrupts on, where that is asked of a pinned thread alone
 * (#626).
 */
static processor_t
idle_loop_of(void)
{
	thread_t	self = (thread_t) percpu_active_thread();
	processor_t	me;

	if (self == THREAD_NULL || (self->state & TH_IDLE) == 0 ||
	    !cons_async())
		return PROCESSOR_NULL;
	me = self->bound_processor;
	return cpu_data[me->slot_num].interrupt_level == 0 ? me :
							     PROCESSOR_NULL;
}

int
machine_idle_loop(void)
{
	return idle_loop_of() != PROCESSOR_NULL;
}

/* The loop has looked, just now. */
static inline void
idle_looked(int cpu)
{
#if	UROS_DEVELOPMENT
	struct idle_look	*l = &idle_look[cpu];
	uint64_t		now = rdtsc();

	if (l->pieces > l->most)
		l->most = l->pieces;
	l->pieces = 0;
	if (l->at != 0 && (int64_t) (now - l->at) > (int64_t) l->longest)
		l->longest = now - l->at;
	l->at = now;
#endif
}

/* It leaves for a thread, and has looked: the next look is a first one. */
static inline void
idle_looks_no_more(int cpu)
{
#if	UROS_DEVELOPMENT
	idle_looked(cpu);
	idle_look[cpu].at = 0;
#endif
}

/* The poll and the wait look all the time: the time starts as they end. */
static inline void
idle_look_begins(int cpu)
{
#if	UROS_DEVELOPMENT
	idle_look[cpu].at = rdtsc();
#endif
}

int
machine_idle_wanted(void)
{
	processor_t	me = idle_loop_of();

	if (me == PROCESSOR_NULL)
		return 0;
	idle_looked(me->slot_num);
	return me->next_thread != THREAD_NULL || me->runq.count != 0 ||
	       me->processor_set->runq.count != 0 ||
	       (need_ast[me->slot_num] & ~AST_SCHEDULING) != 0;
}

void
machine_idle_piece(void)
{
#if	UROS_DEVELOPMENT
	processor_t	me = idle_loop_of();

	if (me != PROCESSOR_NULL) {
		idle_look[me->slot_num].pieces++;
		idle_look[me->slot_num].done++;
	}
#endif
}

#if	UROS_DEVELOPMENT
uint32_t
machine_idle_pieces(int cpu)
{
	return *(volatile uint32_t *) &idle_look[cpu].done;
}

uint32_t
machine_idle_notes(int cpu)
{
	return idle_look[cpu].notes;
}

void
machine_idle_given(int cpu)
{
	idle_look[cpu].given = rdtsc();
}

void
machine_idle_taken(int cpu)
{
	struct idle_look	*l = &idle_look[cpu];
	uint64_t		waited = rdtsc() - l->given;

	if (l->given != 0 && (int64_t) waited > (int64_t) l->waited)
		l->waited = waited;
	l->given = 0;
}

void
machine_idle_looks(struct machine_idle_looks *all)
{
	int	c;

	all->pieces = 0;
	all->cycles = all->wait_cycles = 0;
	all->cpu = all->wait_cpu = 0;
	for (c = 0; c < NCPUS; c++) {
		if (idle_look[c].most > all->pieces)
			all->pieces = idle_look[c].most;
		if (idle_look[c].pieces > all->pieces)	/* with no look since */
			all->pieces = idle_look[c].pieces;
		if (idle_look[c].longest > all->cycles) {
			all->cycles = idle_look[c].longest;
			all->cpu = c;
		}
		if (idle_look[c].waited > all->wait_cycles) {
			all->wait_cycles = idle_look[c].waited;
			all->wait_cpu = c;
		}
	}
}
#endif	/* UROS_DEVELOPMENT */

/*
 * 🔑 OUT OF THE POLL AND OUT OF THE WAIT (#738): RUNNING back into the word, by
 * the exchange that is this side's fence.  So the word says POLLING or MWAIT
 * only while the processor reads it -- in the poll's loop, or with its line
 * armed for MWAIT -- and RUNNING everywhere else: at the reports, in the
 * scheduler's loop, in whatever a later change puts there, all of which can
 * take as long as they take without a waker counting on a read that is not
 * happening.
 *
 * Then the cross-call a store brought, if one did: a sender that found the
 * word saying POLLING or MWAIT sent no interrupt, and it published the call
 * before its exchange, which came before this one -- the other half of the
 * pair (x86_64/cpu/ipi.c, call_gen).  A call whose sender comes after this
 * exchange finds RUNNING and sends its interrupt.
 */
static void
idle_leave(int mycpu)
{
	(void) atomic_swap32(&idle_word[mycpu].state, IDLE_RUNNING);
	idle_state[mycpu].shown = IDLE_RUNNING;
	idle_look_begins(mycpu);			/* #849 */
	ipi_call_answer_here();
}

/*
 * The poll's length in nanoseconds (#738): idle_poll='s number, IDLE_POLL_NS
 * where the command line has none, read once and said once, by the first
 * processor that runs out of work -- the A/B reads its arm off the boot, as
 * every boot's conditions are read off it (#564).
 */
static volatile uint64_t	idle_poll_ns = ~0ull;	/* not read yet */

static uint64_t
idle_poll_length(int mycpu)
{
	uint64_t	v = idle_poll_ns;
	int		r, cut = 0;

	if (v != ~0ull)
		return v;
	r = boot_value("idle_poll", &v);
	if (r != 1)
		v = IDLE_POLL_NS;
	else if (v > IDLE_POLL_NS_MAX) {
		v = IDLE_POLL_NS_MAX;
		cut = 1;
	}
	if (atomic_cmpxchg64(&idle_poll_ns, ~0ull, v) != ~0ull)
		return idle_poll_ns;		/* another processor was first */
	if (v == 0)
		printf("idle: processor %d waits without polling, as idle_poll=0 "
		       "asks (#738)\n", mycpu);
	else
		printf("idle: processor %d polls %llu ns before it waits%s "
		       "(#738)\n", mycpu, (unsigned long long) v,
		       cut ? ": idle_poll= asked for more than a tick" :
		       r == 1 ? ", as idle_poll= asks" :
		       r < 0 ? ": idle_poll= is not a number of nanoseconds" :
		       ", which idle_poll= can change");
	return v;
}

/*
 * 🔑 THE POLL (#738).  POLLING into the word by a plain store -- a waker that
 * reads it sends nothing, and one that read RUNNING just before it sent
 * nothing either, the poll reading next_thread -- then idle_poll_nothing()'s
 * reads, a PAUSE between each, until one finds work or the stint's time is up,
 * and out by idle_leave().  The time is the stint's, from its first PAUSE: a
 * poll that the scheduler's loop breaks off, for an AST, goes on where it
 * stopped, and each call counts at least one PAUSE, so that the stint ends
 * whatever keeps breaking it off.
 */
static void
idle_poll(int mycpu, struct idle_state *st, processor_t me)
{
	uint64_t	hz = tsc_hz(), ns = idle_poll_length(mycpu), limit = 0;
	uint64_t	spins = IDLE_POLL_SPINS * ns / IDLE_POLL_NS;
	uint32_t	n = st->polled;

	if (n == 0)
		st->poll_t0 = rdtsc();
	if (hz != 0)
		limit = hz * ns / 1000000000ull;

	idle_word[mycpu].state = IDLE_POLLING;
	st->shown = IDLE_POLLING;
	for (;;) {
		if (!idle_poll_nothing(mycpu, me, n)) {
			st->polled = n + 1;		/* work: the stint goes on */
			break;
		}
		cpu_pause();
		n++;
		if (hz != 0 ? n % IDLE_POLL_CLOCK_EVERY == 0 &&
			      rdtsc() - st->poll_t0 >= limit
			    : n >= spins) {
			st->polled = IDLE_POLL_SPENT;	/* time: the wait next */
			break;
		}
	}
	idle_leave(mycpu);
}

/*
 * The wait in HLT, entered and left with interrupts off and returning with
 * them on.  HALTED goes into the word first, by the exchange that is this
 * side's fence; a waker that reads it after sends the IPI, which stays pending
 * until `sti; hlt' and then ends the halt.
 */
static void
idle_wait_hlt(int mycpu, struct idle_state *st, processor_t me)
{
	(void) atomic_swap32(&idle_word[mycpu].state, IDLE_HALTED);
	if (idle_nothing_to_do(mycpu, me, IDLE_HALTED)) {
		st->naps++;
		st->shown = IDLE_HALTED;
		__asm__ __volatile__("sti; hlt" : : : "memory");
	} else
		interrupts_enable();
}

/*
 * MONITOR and MWAIT (SDM 325462-093US, Vol. 2B).  MONITOR arms the line that
 * holds RAX's address, with no extensions or hints in ECX and EDX.  MWAIT's
 * EAX is the state, 0 being C1 and its first sub-state; ECX bit 0 makes an
 * interrupt end the wait even while interrupts are masked, which is how the
 * wait below takes its interrupt after it and not inside it.
 */
#define IDLE_MWAIT_C1		0x00u
#define IDLE_MWAIT_BREAK_IF	0x01u

static inline void
idle_monitor(const volatile void *addr)
{
	__asm__ __volatile__("monitor" : : "a"(addr), "c"(0), "d"(0) : "memory");
}

static inline void
idle_mwait(uint32_t hint, uint32_t ext)
{
	__asm__ __volatile__("mwait" : : "a"(hint), "c"(ext) : "memory");
}

static inline void
idle_clflush(const volatile void *addr)
{
	__asm__ __volatile__("clflush (%0)" : : "r"(addr) : "memory");
}

/*
 * 🔑 The wait in MWAIT (#738), entered with interrupts off and returning with
 * them on, in this order:
 *
 *   1. MWAIT goes into the word, by the exchange that is this side's fence.
 *   2. MONITOR arms the word's line -- after a CLFLUSH on the three processors
 *      that need one (idle_choose()).
 *   3. The word and every place work can appear are read again.  🔴 This read
 *      is the one that cannot move: a waker's store between 1 and 2 armed
 *      nothing, so only a read after MONITOR sees it.  A store after 2 is a
 *      write to the armed line, and MWAIT does not wait at all.
 *   4. MWAIT C1, with ECX bit 0: the store ends it, and so does any interrupt,
 *      held pending because interrupts are off.
 *   5. `sti', which takes that interrupt -- after the wait, so that the wait
 *      does not rest on the one instruction `sti' shadows (#865).
 *
 * A return that nothing explains is allowed (Vol. 2B, MWAIT): the idle loop
 * reads its work again either way.
 */
static void
idle_wait_mwait(int mycpu, struct idle_state *st, processor_t me)
{
	volatile uint32_t	*w = &idle_word[mycpu].state;

	(void) atomic_swap32(w, IDLE_MWAIT);
	if (st->kind == IDLE_KIND_MWAIT_FLUSH)
		idle_clflush(w);
	idle_monitor(w);
	if (idle_nothing_to_do(mycpu, me, IDLE_MWAIT)) {
		st->mwaits++;
		st->shown = IDLE_MWAIT;
		idle_mwait(IDLE_MWAIT_C1, IDLE_MWAIT_BREAK_IF);
	}
	interrupts_enable();
}

/*
 * 🔴 WHERE CPUID'S MWAIT IS NOT ONE (#738).
 *
 * A processor waits in MWAIT only where every one of these holds, and in HLT
 * otherwise, saying which one did not -- once for each reason and each kind of
 * processor (idle_core_kind()), by the first processor of that kind that finds
 * it:
 *
 *   - idle_hlt=1 is not on the command line: the A/B's arm that asks for HLT.
 *   - CPUID.01H:ECX[3] offers MONITOR and MWAIT.  KVM offers them to a guest
 *     only when qemu runs it with `-overcommit cpu-pm=on', and runs both
 *     instructions as a NOP otherwise (arch/x86/kvm/cpuid.c, x86.c).
 *   - Not QEMU's TCG, which offers both, and with them leaf 5's ECX[0] and
 *     ECX[1] (target/i386/cpu.c), while its MONITOR arms nothing and its MWAIT
 *     is a PAUSE with more than one processor and a HLT with one -- and any
 *     ECX but 0 is #GP (target/i386/tcg/system/misc_helper.c, QEMU 11.1.3).
 *     Its hypervisor leaf says "TCGTCGTCGTCG".
 *   - Leaf 5 exists, its ECX offers the extensions and an interrupt as a break
 *     event (bits 0 and 1), and its EDX at least one C1 sub-state: the wait
 *     takes its interrupt after it, which only ECX[0] = 1 allows, and an
 *     extension the processor does not offer is #GP(0).
 *   - The word fits the smallest monitor line and the padding covers the
 *     largest, CPUID.05H:EAX and EBX (Vol. 3A 11.10.5).
 *   - Not a processor on which a store may not end the wait: Goldmont and
 *     Lunar Lake M, where Linux sets X86_BUG_MONITOR and keeps the IPI
 *     (arch/x86/kernel/cpu/intel.c).  Dunnington, Nehalem-EX and Westmere-EX
 *     wait in MWAIT after a CLFLUSH of the line, as Linux's
 *     X86_BUG_CLFLUSH_MONITOR does.
 *   - Not an AMD K8 or family 10h processor, whose local APIC timer can stop
 *     in C1E (erratum 400, X86_BUG_AMD_E400 in arch/x86/kernel/cpu/amd.c):
 *     an idle processor's next deadline would stop with it.
 */
enum {
	IDLE_WHY_MWAIT,
	IDLE_WHY_MWAIT_FLUSH,
	IDLE_WHY_ASKED,
	IDLE_WHY_NO_MONITOR,
	IDLE_WHY_TCG,
	IDLE_WHY_NO_LEAF5,
	IDLE_WHY_NO_BREAK,
	IDLE_WHY_NO_C1,
	IDLE_WHY_LINE,
	IDLE_WHY_ERRATUM,
	IDLE_WHY_AMD_C1E
};

/*
 * The kind of processor this one is, so that the choice is said for each kind:
 * on a hybrid part -- CPUID.07H:EDX[15] -- CPUID.1AH:EAX[31:24] names a
 * performance core (40H) or an efficient one (20H), whose leaf 5 and model
 * need not be the other's (SDM 325462-093US, Vol. 2A, CPUID).  OMEGA's
 * i9-13900K is one.  Elsewhere every processor is of one kind.
 */
enum {
	IDLE_CORE_ONE,
	IDLE_CORE_E,
	IDLE_CORE_P,
	IDLE_CORE_OTHER,
	IDLE_CORE_KINDS
};

static const char *const	idle_core_name[IDLE_CORE_KINDS] = {
	"", " (an efficient core)", " (a performance core)",
	" (a hybrid part's core of another kind)"
};

static unsigned
idle_core_kind(uint32_t top)
{
	uint32_t	a, b, c, d;

	if (top < 0x1a || !cpu_is_intel())
		return IDLE_CORE_ONE;
	cpuid(7, &a, &b, &c, &d);
	if ((d & (1u << 15)) == 0)
		return IDLE_CORE_ONE;
	cpuid(0x1a, &a, &b, &c, &d);
	switch (a >> 24) {
	case 0x20:
		return IDLE_CORE_E;
	case 0x40:
		return IDLE_CORE_P;
	default:
		return IDLE_CORE_OTHER;
	}
}

/* A bit for each reason said for each kind: why * IDLE_CORE_KINDS + kind. */
static volatile uint64_t	idle_said_why;

/* QEMU's TCG, by its hypervisor leaf. */
static int
idle_under_tcg(void)
{
	static const char	tcg[12] = "TCGTCGTCGTCG";
	uint32_t		a, r[3];
	int			i;

	if (!cpu_under_hypervisor())
		return 0;
	cpuid(0x40000000, &a, &r[0], &r[1], &r[2]);
	for (i = 0; i < 12; i++)
		if ((char)(r[i / 4] >> (8 * (i % 4))) != tcg[i])
			return 0;
	return 1;
}

static uint32_t
idle_choose(int mycpu)
{
	uint32_t	a, b, c, d, top, ecx5 = 0, edx5 = 0;
	uint32_t	small = 0, large = 0, why, kind;
	unsigned	family, model, core;
	const char	*cn;
	uint64_t	v;

	cpuid(0, &top, &b, &c, &d);
	cpuid(1, &a, &b, &c, &d);
	cpu_family_model(&family, &model);
	if (top >= 5) {
		cpuid(5, &a, &b, &ecx5, &edx5);
		small = a & 0xffff;
		large = b & 0xffff;
	}

	if (boot_value("idle_hlt", &v) == 1 && v != 0)
		why = IDLE_WHY_ASKED;
	else if ((c & (1u << 3)) == 0)
		why = IDLE_WHY_NO_MONITOR;
	else if (idle_under_tcg())
		why = IDLE_WHY_TCG;
	else if (top < 5)
		why = IDLE_WHY_NO_LEAF5;
	else if ((ecx5 & 0x3) != 0x3)
		why = IDLE_WHY_NO_BREAK;
	else if (((edx5 >> 4) & 0xf) == 0)
		why = IDLE_WHY_NO_C1;
	else if (small < sizeof(uint32_t) || large > IDLE_WORD_LINE)
		why = IDLE_WHY_LINE;
	else if (cpu_is_intel() && family == 6 &&
		 (model == 0x5c || model == 0xbd))
		why = IDLE_WHY_ERRATUM;
	else if (cpu_is_amd() && (family == 0xf || family == 0x10))
		why = IDLE_WHY_AMD_C1E;
	else if (cpu_is_intel() && family == 6 &&
		 (model == 0x1d || model == 0x2e || model == 0x2f))
		why = IDLE_WHY_MWAIT_FLUSH;
	else
		why = IDLE_WHY_MWAIT;

	kind = why == IDLE_WHY_MWAIT ? IDLE_KIND_MWAIT :
	       why == IDLE_WHY_MWAIT_FLUSH ? IDLE_KIND_MWAIT_FLUSH :
	       IDLE_KIND_HLT;
	core = idle_core_kind(top);
	cn = idle_core_name[core];
	if (atomic_test_and_set_bit(&idle_said_why, why * IDLE_CORE_KINDS + core))
		return kind;

	switch (why) {
	case IDLE_WHY_MWAIT:
	case IDLE_WHY_MWAIT_FLUSH:
		printf("idle: processor %d%s waits in MWAIT C1, woken by a store "
		       "to its word: monitor lines of %u to %u bytes, CPUID.05H:"
		       "ECX %#x, EDX %#x%s (#738)\n", mycpu, cn, small, large, ecx5,
		       edx5, why == IDLE_WHY_MWAIT_FLUSH ?
		       ", with a CLFLUSH before MONITOR" : "");
		break;
	case IDLE_WHY_ASKED:
		printf("idle: processor %d%s waits in HLT: idle_hlt=1 on the "
		       "command line (#738)\n", mycpu, cn);
		break;
	case IDLE_WHY_NO_MONITOR:
		printf("idle: processor %d%s waits in HLT: CPUID.01H:ECX[3] "
		       "offers no MONITOR and MWAIT%s (#738)\n", mycpu, cn,
		       cpu_under_hypervisor() ? ", as KVM's guests have them "
		       "only with qemu's -overcommit cpu-pm=on" : "");
		break;
	case IDLE_WHY_TCG:
		printf("idle: processor %d%s waits in HLT: QEMU's TCG offers "
		       "MONITOR and MWAIT, but its MONITOR arms nothing and its "
		       "MWAIT does not wait (#738)\n", mycpu, cn);
		break;
	case IDLE_WHY_NO_LEAF5:
		printf("idle: processor %d%s waits in HLT: MONITOR offered, but "
		       "no CPUID leaf 5 (highest %#x) (#738)\n", mycpu, cn, top);
		break;
	case IDLE_WHY_NO_BREAK:
		printf("idle: processor %d%s waits in HLT: CPUID.05H:ECX %#x "
		       "offers no interrupt as a break event, which the wait "
		       "needs to take its interrupt after it (#738)\n", mycpu, cn,
		       ecx5);
		break;
	case IDLE_WHY_NO_C1:
		printf("idle: processor %d%s waits in HLT: CPUID.05H:EDX %#x "
		       "has no C1 sub-state for MWAIT (#738)\n", mycpu, cn, edx5);
		break;
	case IDLE_WHY_LINE:
		printf("idle: processor %d%s waits in HLT: its monitor lines are "
		       "%u to %u bytes, and the word is padded to %u (#738)\n",
		       mycpu, cn, small, large, IDLE_WORD_LINE);
		break;
	case IDLE_WHY_ERRATUM:
		printf("idle: processor %d%s waits in HLT: family 6 model %#x, "
		       "where a store may not end MWAIT (#738)\n", mycpu, cn, model);
		break;
	case IDLE_WHY_AMD_C1E:
		printf("idle: processor %d%s waits in HLT: AMD family %#x, whose "
		       "local APIC timer can stop in C1E (erratum 400) (#738)\n",
		       mycpu, cn, family);
		break;
	}
	return kind;
}

void
machine_idle(int mycpu)
{
	struct idle_state	*st;
	processor_t		me;
	int			more;

	if (mycpu < 0 || mycpu >= NCPUS)
		return;

	st = &idle_state[mycpu];
	idle_looked(mycpu);		/* the loop has, before this pass */

	/* #1026: before the notes are read, so that one left later is asked
	 * for again. */
	if (idle_noted)
		(void) atomic_swap32(&idle_noted, 0);

	/*
	 * #849: what the console has queued goes first, and what this pass says
	 * after it is queued too, for the call below: so nothing that this loop
	 * says ever waits for room.  When there is more, the loop looks for a
	 * thread and passes again.
	 */
	if (cons_idle(mycpu))
		return;

	/*
	 * A processor with nothing to do is the right place to say what its
	 * clock has been recording (#461).  Thread context, interrupts on, and
	 * every processor passes through here -- which is exactly what the tick
	 * handler is not and cannot do.  #849: a line a pass.
	 */
	more = clock_event_report_piece();

	/*
	 * And, for the same reason, what every thread in the system is doing
	 * once nothing is doing anything (#476).  Prints once, after a long
	 * stretch of quiet; see kern/quiet_census.c for why this is not a gdb
	 * script.  #849: a piece a pass, and it says when it has more.
	 */
	more |= quiet_census_pass(mycpu);

	/* #526: and whether the idle loop found this processor's level raised. */
	idle_say_level(mycpu, st);

	/* #617: and whether a return to ring 3 left with an AST pending. */
	thread_return_ast_report();

	/*
	 * #599: refusals an engine recorded are no longer read here.  A
	 * processor spinning in a driver never comes here, so a refusal
	 * nobody asked about waited for the spin to end, and on a
	 * uniprocessor it could wait for ever; the fault log has a thread of
	 * its own (x86_64/cpu/iommu_fault.c).
	 */

	/* #849: what this pass has said, before it waits. */
	(void) idle_poll_length(mycpu);
	if (cons_idle(mycpu) || more)
		return;

	/*
	 * Never while processors are still arriving.  Bring-up runs with
	 * interrupt routing that is only partly built, and a boot that hangs is
	 * far easier to read as a spin than as a halt -- a halted processor and
	 * a wedged one look identical from outside.  The same gate the
	 * scheduler's own hand-off uses.
	 */
	if (machine_info.avail_cpus < real_ncpus) {
		clock_event_idle_exit((unsigned) mycpu);  /* #1026: no wait */
		return;
	}

	me = current_processor();

	/*
	 * #738: the poll, until the stint's time is up, and then the wait --
	 * at once where idle_poll=0 asks for no poll.
	 */
	if (st->polled != IDLE_POLL_SPENT) {
		if (idle_poll_length(mycpu) != 0) {
			idle_poll(mycpu, st, me);
			return;
		}
		st->polled = IDLE_POLL_SPENT;
	}

	/* #738: how this processor waits, asked of it on its first wait. */
	if (st->kind == IDLE_KIND_UNCHOSEN) {
		st->kind = idle_choose(mycpu);
		return;			/* #849: which says it */
	}

	/*
	 * From here to the wait, closed.  Anything that arrives is held pending
	 * and ends the wait itself rather than being consumed before it.
	 */
	interrupts_disable();
	clock_event_idle((unsigned) mycpu);	/* #1026: with no tick */
	if (st->kind == IDLE_KIND_HLT)
		idle_wait_hlt(mycpu, st, me);
	else
		idle_wait_mwait(mycpu, st, me);

	/* Back to the loop, which reads next_thread before it waits again. */
	idle_leave(mycpu);
}

void
machine_idle_exit(int mycpu)
{
	if (mycpu < 0 || mycpu >= NCPUS)
		return;

	/*
	 * #738: the next stint polls again.  The word says RUNNING already:
	 * machine_idle() leaves the poll and the wait by putting it back.
	 */
	idle_state[mycpu].polled = 0;

	/*
	 * #599: the quiet census no longer counts this as work -- it asks
	 * whether a user task's thread ran (cpu/quiet_census.c).
	 */

	/*
	 * #849: and what this processor was handing over is for another to go
	 * on with: one that has nothing to run, or the first that has not.  The
	 * lines of a report that it has not said yet are the next one's that
	 * comes by, or the TSC's watchdog's, which looks once a second.
	 */
	idle_looks_no_more(mycpu);
	if (cons_idle_leave(mycpu))
		machine_idle_note();

	/* #1026: and the thread finds its processor's tick on. */
	clock_event_idle_exit((unsigned) mycpu);
}

/* #1026: something noted for the next idle pass to say (<power_save.h>). */
void
machine_idle_note(void)
{
	idle_noted = 1;
#if	UROS_DEVELOPMENT
	/* A count: a thread moved meanwhile counts on the one it left. */
	(void) atomic_add32(&idle_look[cpu_number_hint()].notes, 1);
#endif
}

int
machine_idle_noted(void)
{
	return idle_noted != 0;
}

/*
 * #1026: at every tick, a load where nothing is noted.  One that polls, or
 * this one if it is the idle one, passes by itself; of those that wait, the
 * first is woken, and with none waiting every processor has a thread to run
 * and the note stays, for the first that has not.
 */
void
machine_idle_poke(void)
{
	int		cpu;

	if (!idle_noted)
		return;
	for (cpu = 0; cpu < NCPUS; cpu++) {
		uint32_t	shown = idle_state[cpu].shown;

		if (shown == IDLE_RUNNING)
			continue;
		if (shown != IDLE_POLLING) {
			machine_idle_wake(cpu);
			(void) atomic_add32(&idle_poked, 1);
		}
		return;
	}
}

uint32_t
machine_idle_pokes(void)
{
	return idle_poked;
}

void
machine_idle_wake(int cpu)
{
	struct idle_wakes	*wk;

	if (cpu < 0 || cpu >= NCPUS)
		return;

	/*
	 * Not the processor this runs on (#787).  Its word says a wait only
	 * from machine_idle()'s exchange, with interrupts off, to the end of
	 * the wait, so if it says one here, this is an interrupt that ended
	 * the wait, and machine_idle() returns after it to an idle loop that
	 * reads next_thread.  The knock was an IPI to itself, on every wakeup
	 * from idle at one processor.
	 */
	wk = &idle_wakes[cpu_number()];
	if (cpu == cpu_number()) {
		wk->own++;				/* #738 */
		return;
	}

	/*
	 * The other half of the pair (#738).  The caller has already published
	 * the thread and the DISPATCHING state, and the exchange is a locked
	 * instruction, which keeps those stores ahead of its read of the word:
	 * a processor whose wait went into the word after this read would
	 * otherwise sleep on work already given to it.  And it reads and
	 * writes in one step, so that what it found is what it answers.
	 */
	switch (atomic_swap32(&idle_word[cpu].state, IDLE_RUNNING)) {
	case IDLE_POLLING:
		wk->polling++;		/* the loop reads next_thread next */
		return;
	case IDLE_MWAIT:
		wk->mwait++;		/* the store ended the wait */
		return;
	case IDLE_HALTED:
		wk->knocks++;
		break;
	default:
		wk->running++;		/* it reads next_thread before it waits */
		return;
	}

	/*
	 * HALTED: the AST vector.  The whole requirement is the interrupt: the
	 * processor has to wake up and read memory again, and taking an
	 * interrupt and returning from it is how it gets back to the top of its
	 * idle loop to do so.  Its handler runs ast_check() (#603), which on an
	 * idle processor has its idle thread to look at (#748).
	 */
	ipi_ast_check((uint32_t) cpu);
}

/*
 * 🔑 A CROSS-CALL'S WAKE (#738), by the same word: 1 when the store was the
 * whole wake, 0 when the sender must send the call's interrupt.  The sender
 * has published the call, and the exchange, a locked instruction, keeps that
 * ahead of its read of the word -- the other half of the pair idle_leave()
 * makes:
 *
 *   POLLING	the poll reads the word, finds RUNNING, and idle_leave() takes
 *		the call.
 *   MWAIT	the store into the armed line ends the wait, and idle_leave()
 *		takes the call.
 *   HALTED	no store ends HLT: the call's interrupt, which its handler
 *		answers.
 *   RUNNING	running a thread, or idle outside the poll and the wait: the
 *		interrupt, which reaches it wherever it is.
 *
 * A word that says RUNNING is read and not exchanged, as Linux reads a
 * target's flags before it tries to set them: a call to a processor running a
 * thread then costs its sender a shared read of the line, not the line taken
 * from its owner.  The other three are exchanged, and what the exchange read
 * is the answer.  Counted in the sender's share, by what it found.
 */
int
machine_idle_call_wake(int cpu)
{
	struct idle_wakes	*wk = &idle_wakes[cpu_number()];

	if (cpu < 0 || cpu >= NCPUS)
		return 0;
	if (idle_word[cpu].state == IDLE_RUNNING) {
		wk->call_running++;
		return 0;
	}
	switch (atomic_swap32(&idle_word[cpu].state, IDLE_RUNNING)) {
	case IDLE_POLLING:
		wk->call_polling++;
		return 1;
	case IDLE_MWAIT:
		wk->call_mwait++;
		return 1;
	case IDLE_HALTED:
		wk->call_halted++;
		return 0;
	default:
		wk->call_running++;
		return 0;
	}
}

/*
 * #738: what a processor says it is doing, for a test (see <power_save.h>):
 * POLLING from the poll's first read, MWAIT or HALTED from the last read before
 * the wait, RUNNING from idle_leave() on.  Read from the processor's own line,
 * which only it writes and nothing arms -- not from the word: on AMD a read of
 * the line MONITOR armed can end the wait, and on pavillion's Zen 2 the test
 * that read the word to see whether the processor waited found it awake in 79
 * of 80 tries.
 */
uint32_t
machine_idle_state(int cpu)
{
	if (cpu < 0 || cpu >= NCPUS)
		return IDLE_RUNNING;
	return idle_state[cpu].shown;
}

/*
 * #738: the machine's wakeups of idle processors so far, by what each found,
 * and its waits -- for host_info(HOST_IDLE_WAKE_INFO), which a benchmark reads
 * before and after what it measures, and for the census.  Each count has one
 * writer; the sum is a snapshot, and exact once the processors it counts are
 * quiet.
 */
void
machine_idle_wake_counts(struct machine_idle_counts *c)
{
	struct machine_idle_counts	one;
	int				cpu;

	*c = (struct machine_idle_counts){ 0 };
	for (cpu = 0; cpu < NCPUS; cpu++) {
		machine_idle_wake_counts_cpu(cpu, &one);
		c->knocks += one.knocks;
		c->polling += one.polling;
		c->mwait += one.mwait;
		c->running += one.running;
		c->own += one.own;
		c->halts += one.halts;
		c->mwaits += one.mwaits;
		c->call_polling += one.call_polling;
		c->call_mwait += one.call_mwait;
		c->call_halted += one.call_halted;
		c->call_running += one.call_running;
	}
}

/*
 * #738: one processor's share -- what its wakeups found, as the waker, and its
 * own waits -- for a test that wakes from one processor and has to know what
 * that wake found, whatever the others are doing meanwhile.
 */
void
machine_idle_wake_counts_cpu(int cpu, struct machine_idle_counts *c)
{
	*c = (struct machine_idle_counts){ 0 };
	if (cpu < 0 || cpu >= NCPUS)
		return;
	c->knocks = idle_wakes[cpu].knocks;
	c->polling = idle_wakes[cpu].polling;
	c->mwait = idle_wakes[cpu].mwait;
	c->running = idle_wakes[cpu].running;
	c->own = idle_wakes[cpu].own;
	c->halts = idle_state[cpu].naps;
	c->mwaits = idle_state[cpu].mwaits;
	c->call_polling = idle_wakes[cpu].call_polling;
	c->call_mwait = idle_wakes[cpu].call_mwait;
	c->call_halted = idle_wakes[cpu].call_halted;
	c->call_running = idle_wakes[cpu].call_running;
}
