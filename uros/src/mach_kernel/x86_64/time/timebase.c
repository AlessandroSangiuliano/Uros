/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 *
 * The timebase (#318): the kernel's time, read from the TSC on whichever
 * processor asks.
 *
 * Time since the timebase started, in nanoseconds, is a line through the TSC:
 *
 *	mono = base_ns + ((TSC - base_tsc) * mult) >> 32
 *
 * mult being nanoseconds per count in 32.32 fixed point, and the product
 * taken in 128 bits, so that no interval the counter holds overflows it.  The
 * time of day is that plus an offset: real = mono + wall_off.  The four are
 * one pair, published under a sequence that a writer makes odd while it
 * writes: a reader takes them together or takes them again, so that no
 * reading pairs one base with another's offset.  They change only when the
 * rate does (the refinement, a second after the scheduler starts), when the
 * source does (the watchdog takes the TSC away), or when the time of day is
 * set or slewed -- not at every tick.
 *
 * Of the clock before it, which interpolated from an anchor the master's
 * tick stamped and added it to `time', the time the tick counted: that
 * anchor was stamped before utime_tick() advanced `time', and a reading
 * between the two paired the new anchor with the old time, up to a tick
 * back (clock_walk saw 64 and 96 such steps in 300 ms at four processors);
 * and its delta, rdtsc() - anchor taken unsigned, made a counter a little
 * behind the anchor a whole tick ahead.  Here there is no anchor per tick,
 * and a counter behind the base is refused -- the reading is the base -- and
 * not wrapped.  `time' itself is now set from here at every tick
 * (machine_timebase_tick()), so a tick held back costs `time' no time (#717).
 *
 * Where the TSC is taken away (tsc_distrust(), the watchdog's verdict), the
 * line goes on from the tick: the master's tick count times the tick, from
 * the moment of the change, so that the time does not jump.  The choice of a
 * source from what the machine reports, the HPET's counter among them, and
 * the processors' agreement, are #318's next steps.
 */

#include <stdint.h>

#include <kern/lock.h>			/* hw_lock */
#include <kern/time_out.h>		/* tick */
#include <kern/cpu_number.h>		/* master_cpu */
#include <time/clock_event.h>		/* clock_event_ticks */
#include <time/tsc.h>
#include <time/timebase.h>
#include <machine_timebase.h>		/* the hooks kern/posixtime.c calls */

#define	NS_PER_SEC	1000000000ULL

enum tb_source { TB_NONE = 0, TB_TSC, TB_TICK };

struct tb_pair {
	uint64_t	base_ns;	/* time since start at the base */
	uint64_t	base_count;	/* the source's count at the base */
	uint64_t	mult;		/* ns per count, 32.32 */
	int64_t		wall_off;	/* time of day = mono + wall_off */
	unsigned	source;		/* enum tb_source */
};

static struct tb_pair	tb;		/* under tb_seq */
static volatile uint32_t tb_seq;	/* odd while a writer writes */
static hw_lock_data_t	tb_wlock;	/* one writer at a time */
static int		tb_wlock_ready;
static int64_t		tb_wall_early;	/* a time of day set before the start */
static int		tb_wall_early_set;

static uint64_t
tb_mult(uint64_t rate)
{
	return (uint64_t) (((unsigned __int128) NS_PER_SEC << 32) / rate);
}

static uint64_t
tb_count(unsigned source)
{
	if (source == TB_TSC)
		return rdtsc_ordered();
	if (source == TB_TICK)
		return (uint64_t) clock_event_ticks((unsigned) master_cpu);
	return 0;
}

/*
 * The time on `p's line at `count'.  A count behind the base -- a processor
 * whose counter is a little behind the one that took the base, or a read the
 * processor took before the pair -- is refused, not wrapped: the base.
 */
static uint64_t
tb_at(const struct tb_pair *p, uint64_t count)
{
	int64_t	d = (int64_t) (count - p->base_count);

	if (d <= 0)
		return p->base_ns;
	return p->base_ns +
	    (uint64_t) (((unsigned __int128) (uint64_t) d * p->mult) >> 32);
}

static void
tb_read(struct tb_pair *p)
{
	uint32_t	seq;

	do {
		while ((seq = tb_seq) & 1)
			__asm__ __volatile__("pause");
		__asm__ __volatile__("" ::: "memory");
		*p = tb;
		__asm__ __volatile__("" ::: "memory");
	} while (tb_seq != seq);
}

static void
tb_write_begin(void)
{
	hw_lock_lock(&tb_wlock);
	tb_seq++;
	__asm__ __volatile__("" ::: "memory");
}

static void
tb_write_end(void)
{
	__asm__ __volatile__("" ::: "memory");
	tb_seq++;
	hw_lock_unlock(&tb_wlock);
}

int
timebase_ready(void)
{
	return tb.source != TB_NONE;
}

int
timebase_on_tsc(void)
{
	return tb.source == TB_TSC;
}

uint64_t
timebase_mono_ns(void)
{
	struct tb_pair	p;

	tb_read(&p);
	if (p.source == TB_NONE)
		return 0;
	return tb_at(&p, tb_count(p.source));
}

uint64_t
timebase_real_ns(void)
{
	struct tb_pair	p;

	tb_read(&p);
	if (p.source == TB_NONE)
		return 0;
	return (uint64_t) ((int64_t) tb_at(&p, tb_count(p.source)) +
			   p.wall_off);
}

/*
 * Both from one pair and one count, for a caller that needs them to agree:
 * the time of day is the monotonic time plus the offset of the same pair.
 */
void
timebase_both_ns(uint64_t *mono, uint64_t *real)
{
	struct tb_pair	p;
	uint64_t	m;

	tb_read(&p);
	m = p.source == TB_NONE ? 0 : tb_at(&p, tb_count(p.source));
	*mono = m;
	*real = p.source == TB_NONE ? 0 : (uint64_t) ((int64_t) m + p.wall_off);
}

/* At the boot's calibration: the line starts at zero, at this count. */
void
timebase_start(uint64_t rate)
{
	if (!tb_wlock_ready) {
		hw_lock_init(&tb_wlock);
		tb_wlock_ready = 1;
	}
	if (rate == 0)
		return;
	tb_write_begin();
	tb.base_count = rdtsc_ordered();
	tb.base_ns = 0;
	tb.mult = tb_mult(rate);
	tb.wall_off = tb_wall_early_set ? tb_wall_early : 0;
	tb.source = TB_TSC;
	tb_write_end();
}

/* A new rate for the TSC: the line goes on from where the old one is now. */
void
timebase_rate(uint64_t rate)
{
	uint64_t	now;

	if (rate == 0 || tb.source != TB_TSC)
		return;
	tb_write_begin();
	now = rdtsc_ordered();
	tb.base_ns = tb_at(&tb, now);
	tb.base_count = now;
	tb.mult = tb_mult(rate);
	tb_write_end();
}

/*
 * The TSC taken away: the line goes on from the master's tick count, from
 * where the TSC's line is now.
 */
void
timebase_withdraw_tsc(void)
{
	if (tb.source != TB_TSC)
		return;
	tb_write_begin();
	tb.base_ns = tb_at(&tb, rdtsc_ordered());
	tb.base_count = tb_count(TB_TICK);
	tb.mult = tb_mult(clock_event_hz() ? clock_event_hz() : 100);
	tb.source = TB_TICK;
	tb_write_end();
}

/* The time of day set: the offset that makes it so, from now on. */
void
timebase_set_real(uint64_t real_ns)
{
	if (tb.source == TB_NONE) {
		tb_wall_early = (int64_t) real_ns;
		tb_wall_early_set = 1;
		return;
	}
	tb_write_begin();
	tb.wall_off = (int64_t) real_ns -
	    (int64_t) tb_at(&tb, tb_count(tb.source));
	tb_write_end();
}

/* The time of day moved by `delta_ns', as adjtime() slews it. */
void
timebase_slew(int64_t delta_ns)
{
	if (tb.source == TB_NONE)
		return;
	tb_write_begin();
	tb.wall_off += delta_ns;
	tb_write_end();
}

const char *
timebase_source_name(void)
{
	return tb.source == TB_TSC ? "the TSC"
	     : tb.source == TB_TICK ? "the tick"
	     : "none";
}

/*
 * ── kern/posixtime.c's hooks (<machine_timebase.h>) ───────────────────────
 */

int
machine_timebase_tick(volatile time_value_t *t, integer_t *timedelta,
		      integer_t tickdelta)
{
	uint64_t	real;

	if (!timebase_ready())
		return 0;
	/* adjtime()'s slew, a tickdelta a tick, as utime_tick() made it */
	if (*timedelta < 0) {
		timebase_slew(-(int64_t) tickdelta * 1000);
		*timedelta += tickdelta;
	} else if (*timedelta > 0) {
		timebase_slew((int64_t) tickdelta * 1000);
		*timedelta -= tickdelta;
	}
	real = timebase_real_ns();
	t->seconds = (integer_t) (real / NS_PER_SEC);
	t->microseconds = (integer_t) ((real % NS_PER_SEC) / 1000);
	return 1;
}

void
machine_timebase_set(time_value_t t)
{
	timebase_set_real((uint64_t) t.seconds * NS_PER_SEC +
			  (uint64_t) t.microseconds * 1000);
}
