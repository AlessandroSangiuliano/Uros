/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 *
 * The timebase (#318): the kernel's time, read from a counter on whichever
 * processor asks -- the TSC where the machine declares it fit to be read so,
 * the HPET's main counter where it does not, the tick where there is neither.
 *
 * Time since the timebase started, in nanoseconds, is a line through the
 * source's count:
 *
 *	mono = base_ns + ((count - base_count) * mult) >> 32
 *
 * mult being nanoseconds per count in 32.32 fixed point, and the product
 * taken in 128 bits, so that no interval the counter holds overflows it.  The
 * base keeps its fraction of a nanosecond, so that a line taken again from
 * any of its points goes on exactly as the old one would have: taking the
 * base again never moves the time.  The time of day is that plus an offset:
 * real = mono + wall_off.  They are one pair, published under a sequence that
 * a writer makes odd while it writes, under a hw_lock that masks the
 * writer's interrupts for the while (#528), so that no tick on the writer's
 * processor reads the pair half written: a reader takes the pair whole or
 * takes it again, and no reading pairs one base with another's offset.  The
 * pair changes when the rate does (the refinement, a second after the
 * scheduler starts), when the source does, when the time of day is set or
 * slewed, and, for a 32-bit count, every few seconds -- not at every tick.
 *
 * Of the clock before it, which interpolated from an anchor the master's
 * tick stamped and added it to `time', the time the tick counted: that
 * anchor was stamped before utime_tick() advanced `time', and a reading
 * between the two paired the new anchor with the old time, up to a tick
 * back (clock_walk saw 64 and 96 such steps in 300 ms at four processors);
 * and its delta, rdtsc() - anchor taken unsigned, made a counter a little
 * behind the anchor a whole tick ahead.  Here there is no anchor per tick,
 * and a count behind the base is refused -- the reading is the base -- and
 * not wrapped.  `time' itself is now set from here at every tick
 * (machine_timebase_tick()), so a tick held back costs `time' no time (#717).
 *
 * ── The source, from what the machine declares ──────────────────────────
 *
 * The TSC, where it has a rate and is declared fit: invariant by the
 * processor (CPUID 0x80000007 EDX[8]), or stable by the hypervisor -- KVM's
 * flag, which it sets only while its host keeps one clock from a TSC it
 * trusts (time/freq_source.h).  Else the HPET's main counter, where there is
 * one the rulers trust; else the tick.  Under qemu that puts TCG, which
 * declares nothing, on the HPET, and KVM on the TSC -- on victus; on
 * pavillion, whose own Linux has marked the host's TSC unstable, KVM's flag
 * is clear and KVM is on the HPET too.  The TSC is left later, for the HPET
 * or the tick, where a processor's counter does not agree with the master's
 * (time/tsc_agree.c) or the watchdog names it (time/tsc_watch.c); the HPET
 * where the watchdog names it.  The line goes on from where it is at every
 * change.
 *
 * timebase= on the boot line forces a source the machine has, so that each
 * is exercised: tsc, hpet, hpet32 -- the HPET's counter read as the 32-bit
 * count a 32-bit block has, pavillion's for one -- and tick.
 *
 * The rule is stated twice: by tb_choose(), which applies it, and by
 * timebase_wrong(), which says whether the source is the one the rule names,
 * for the lines that report the source.  A choice that departs from the rule
 * is WRONG there, and not merely different.
 */

#include <stdint.h>

#include <kern/lock.h>			/* hw_lock */
#include <kern/time_out.h>		/* hz */
#include <kern/cpu_number.h>		/* master_cpu */
#include <boot/bootarg.h>		/* timebase= */
#include <time/clock_event.h>		/* clock_event_ticks, clock_event_hz */
#include <time/freq_source.h>		/* freq_hypervisor_tsc_stable */
#include <time/hpet.h>
#include <time/rulers.h>		/* whether the rulers trust the HPET */
#include <time/tsc.h>
#include <time/timebase.h>
#include <machine_timebase.h>		/* the hooks kern/posixtime.c calls */

#define	NS_PER_SEC	1000000000ULL

/*
 * A 32-bit count is told from its last wrap only within 2^31 counts of its
 * base -- 21 s at 100 MHz, two and a half minutes at 14.318 MHz -- so the
 * master's tick takes the base again past a quarter of that.
 */
#define	TB_KEEP32	(1LL << 29)

enum tb_source { TB_NONE = 0, TB_TSC, TB_HPET, TB_TICK };

struct tb_pair {
	uint64_t	base_ns;	/* time since start at the base */
	uint64_t	base_frac;	/* and its fraction of a ns, in 2^-32 */
	uint64_t	base_count;	/* the source's count at the base */
	uint64_t	mult;		/* ns per count, 32.32 */
	int64_t		wall_off;	/* time of day = mono + wall_off */
	unsigned	source;		/* enum tb_source */
	unsigned	width;		/* the count's bits: 64, or 32 */
	uint32_t	count_off;	/* added to a 32-bit count (clock_walk) */
};

static struct tb_pair	tb;		/* under tb_seq */
static volatile uint32_t tb_seq;	/* odd while a writer writes */
static hw_lock_data_t	tb_wlock;	/* one writer at a time */
static int		tb_wlock_ready;
static int64_t		tb_wall_early;	/* a time of day set before the start */
static int		tb_wall_early_set;
static uint64_t		tb_tsc_rate;	/* the TSC's, as last given */
static uint64_t		tb_tsc_start;	/* and its count at the start (#788) */
static int		tb_tsc_left;	/* withdrawn, and not to be chosen again */
static const char	*tb_why = "it has not started";
static const char	*tb_asked = "";	/* what timebase= asked, where not done */

static uint64_t
tb_mult(uint64_t rate)
{
	if (rate == 0)
		return 0;
	return (uint64_t) (((unsigned __int128) NS_PER_SEC << 32) / rate);
}

/* Counts per second of `source'. */
static uint64_t
tb_source_hz(unsigned source)
{
	switch (source) {
	case TB_TSC:
		return tb_tsc_rate;
	case TB_HPET:
		return hpet_hz();
	case TB_TICK:
		/* the rate the master's ticks are counted at, once it ticks */
		return clock_event_hz() != 0 ? clock_event_hz()
					     : (uint64_t) hz;
	}
	return 0;
}

static uint64_t
tb_count(const struct tb_pair *p)
{
	switch (p->source) {
	case TB_TSC:
		return rdtsc_ordered();
	case TB_HPET:
		if (p->width == 32)
			return (uint32_t) (hpet_read32() + p->count_off);
		return hpet_read();
	case TB_TICK:
		return (uint64_t) clock_event_ticks((unsigned) master_cpu);
	}
	return 0;
}

/*
 * The counts since `p's base, signed.  A 32-bit count's difference is taken in
 * 32 bits, so that its wrap is a step like any other; and a count behind the
 * base is negative in either width.
 */
static int64_t
tb_delta(const struct tb_pair *p, uint64_t count)
{
	uint64_t	d = count - p->base_count;

	if (p->width == 32)
		return (int64_t) (int32_t) (uint32_t) d;
	return (int64_t) d;
}

/*
 * The time on `p's line at `count', in nanoseconds and the 2^-32 of one
 * below them.  A count behind the base -- a processor whose counter is a
 * little behind the one that took the base, or a read the processor took
 * before the pair -- is refused, not wrapped: the base.
 */
static void
tb_at_fp(const struct tb_pair *p, uint64_t count, uint64_t *ns, uint64_t *frac)
{
	int64_t			d = tb_delta(p, count);
	unsigned __int128	f;

	if (d <= 0) {
		*ns = p->base_ns;
		*frac = p->base_frac;
		return;
	}
	f = (unsigned __int128) (uint64_t) d * p->mult + p->base_frac;
	*ns = p->base_ns + (uint64_t) (f >> 32);
	*frac = (uint64_t) (uint32_t) f;
}

static uint64_t
tb_at(const struct tb_pair *p, uint64_t count)
{
	uint64_t	ns, frac;

	tb_at_fp(p, count, &ns, &frac);
	return ns;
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

/* The base taken again at `count', where the line is: a writer's. */
static void
tb_rebase(uint64_t count)
{
	uint64_t	ns, frac;

	tb_at_fp(&tb, count, &ns, &frac);
	tb.base_ns = ns;
	tb.base_frac = frac;
	tb.base_count = count;
}

/*
 * ── The choice ───────────────────────────────────────────────────────────
 */

static int
tb_hpet_usable(void)
{
	return hpet_present() && hpet_hz() != 0
	       && !rulers_get(RULER_HPET)->dissents;
}

/* The HPET's counter is read at its own width, or at 32 bits where asked. */
static unsigned
tb_hpet_width(int asked32)
{
	return asked32 || !hpet_counter_64() ? 32 : 64;
}

/*
 * The rule, applied: what timebase= forces, where the machine has it; else
 * the TSC, where it has a rate, is declared fit, and has not been left; else
 * the HPET's counter, where there is one the rulers trust; else the tick.
 */
static void
tb_choose(unsigned *source, unsigned *width)
{
	int	given = boot_word("timebase", "tick") != 0;
	int	f_tick = boot_word("timebase", "tick") == 1;
	int	f_hpet = boot_word("timebase", "hpet") == 1;
	int	f_hpet32 = boot_word("timebase", "hpet32") == 1;
	int	f_tsc = boot_word("timebase", "tsc") == 1;
	int	rated = tb_tsc_rate != 0 && !tb_tsc_left;

	*width = 64;
	tb_asked = given && !f_tick && !f_hpet && !f_hpet32 && !f_tsc
		   ? "timebase= names no source this kernel has; " : "";
	if (f_tick) {
		*source = TB_TICK;
		tb_why = "timebase=tick asks for it";
		return;
	}
	if (f_hpet || f_hpet32) {
		if (tb_hpet_usable()) {
			*source = TB_HPET;
			*width = tb_hpet_width(f_hpet32);
			tb_why = f_hpet32 ? "timebase=hpet32 asks for it"
					  : "timebase=hpet asks for it";
			return;
		}
		tb_asked = "timebase= asks for the HPET's counter, and there "
			   "is none the rulers trust; ";
	}
	if (f_tsc) {
		if (rated) {
			*source = TB_TSC;
			tb_why = "timebase=tsc asks for it";
			return;
		}
		tb_asked = "timebase=tsc asks for the TSC, which has no rate "
			   "or has been left; ";
	}
	if (rated && tsc_is_invariant()) {
		*source = TB_TSC;
		tb_why = "the processor declares it invariant";
		return;
	}
	if (rated && freq_hypervisor_tsc_stable()) {
		*source = TB_TSC;
		tb_why = "KVM declares it stable";
		return;
	}
	if (tb_hpet_usable()) {
		*source = TB_HPET;
		*width = tb_hpet_width(0);
		tb_why = tb_tsc_left ? "the TSC has been left"
		       : tb_tsc_rate == 0 ? "the TSC has no rate"
		       : "the TSC is declared neither invariant by the "
			 "processor nor stable by a hypervisor";
		return;
	}
	*source = TB_TICK;
	tb_why = tb_tsc_left ? "the TSC has been left, and there is no HPET "
			       "the rulers trust"
	       : tb_tsc_rate == 0 ? "the TSC has no rate, and there is no HPET "
				    "the rulers trust"
	       : "the TSC is declared neither invariant by the processor nor "
		 "stable by a hypervisor, and there is no HPET the rulers trust";
}

/*
 * To `source' read at `width', the line going on from where it is.  The new
 * source's count is read before the old one's, so that the time between the
 * two reads is a step forward, never one back.
 */
static void
tb_switch(unsigned source, unsigned width)
{
	struct tb_pair	n;
	uint64_t	count, ns, frac;

	tb_write_begin();
	n = tb;
	n.source = source;
	n.width = width;
	n.count_off = 0;
	count = tb_count(&n);
	if (tb.source == TB_NONE) {
		n.base_ns = 0;
		n.base_frac = 0;
		n.wall_off = tb_wall_early_set ? tb_wall_early : 0;
	} else {
		tb_at_fp(&tb, tb_count(&tb), &ns, &frac);
		n.base_ns = ns;
		n.base_frac = frac;
	}
	n.base_count = count;
	n.mult = tb_mult(tb_source_hz(source));
	tb = n;
	tb_write_end();
}

/*
 * The rule a second time, apart from tb_choose(), for the lines that say the
 * source: null where the source is the one the rule names, and its name
 * where it is not.
 */
const char *
timebase_wrong(void)
{
	unsigned	want, width = 64;
	int		usable = hpet_present() && hpet_hz() != 0
				 && !rulers_get(RULER_HPET)->dissents;
	int		rated = tsc_hz() != 0 && !tb_tsc_left;

	if (tb.source == TB_NONE)
		return (const char *) 0;
	if (boot_word("timebase", "tick") == 1) {
		want = TB_TICK;
	} else if (boot_word("timebase", "hpet32") == 1 && usable) {
		want = TB_HPET;
		width = 32;
	} else if (boot_word("timebase", "hpet") == 1 && usable) {
		want = TB_HPET;
		width = hpet_counter_64() ? 64 : 32;
	} else if (boot_word("timebase", "tsc") == 1 && rated) {
		want = TB_TSC;
	} else if (rated && (tsc_is_invariant()
			     || freq_hypervisor_tsc_stable())) {
		want = TB_TSC;
	} else if (usable) {
		want = TB_HPET;
		width = hpet_counter_64() ? 64 : 32;
	} else {
		want = TB_TICK;
	}
	if (want == tb.source && (want != TB_HPET || width == tb.width))
		return (const char *) 0;
	return want == TB_TSC ? "the TSC"
	     : want == TB_TICK ? "the tick"
	     : width == 32 ? "the HPET's counter, read as 32 bits"
	     : "the HPET's counter";
}

/*
 * ── What the rest of the kernel asks ────────────────────────────────────
 */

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
timebase_hz(void)
{
	return tb.source == TB_NONE ? 0 : tb_source_hz(tb.source);
}

unsigned
timebase_width(void)
{
	return tb.width;
}

/* What two readings can differ by, at least: a count, in nanoseconds. */
uint64_t
timebase_resolution_ns(void)
{
	uint64_t	rate = timebase_hz();

	return rate == 0 ? 0 : (NS_PER_SEC + rate - 1) / rate;
}

const char *
timebase_why(void)
{
	return tb_why;
}

const char *
timebase_asked(void)
{
	return tb_asked;
}

const char *
timebase_source_name(void)
{
	return tb.source == TB_TSC ? "the TSC"
	     : tb.source == TB_HPET ? "the HPET's counter"
	     : tb.source == TB_TICK ? "the tick"
	     : "none";
}

uint64_t
timebase_mono_ns(void)
{
	struct tb_pair	p;

	tb_read(&p);
	if (p.source == TB_NONE)
		return 0;
	return tb_at(&p, tb_count(&p));
}

uint64_t
timebase_real_ns(void)
{
	struct tb_pair	p;

	tb_read(&p);
	if (p.source == TB_NONE)
		return 0;
	return (uint64_t) ((int64_t) tb_at(&p, tb_count(&p)) + p.wall_off);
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
	m = p.source == TB_NONE ? 0 : tb_at(&p, tb_count(&p));
	*mono = m;
	*real = p.source == TB_NONE ? 0 : (uint64_t) ((int64_t) m + p.wall_off);
}

/*
 * At the boot's calibration, `rate' the TSC's or zero: the source chosen,
 * and the line started at zero.
 */
void
timebase_start(uint64_t rate)
{
	unsigned	source, width;

	if (!tb_wlock_ready) {
		hw_lock_init(&tb_wlock);
		tb_wlock_ready = 1;
	}
	tb_tsc_rate = rate;
	tb_choose(&source, &width);
	tb_tsc_start = rdtsc_ordered();
	tb_switch(source, width);
}

/*
 * How fast the TSC has counted against this time since both started (#788):
 * what a count of it is worth where no ruler gave it a rate, so that a thread's
 * processor time is not nothing there.  Both are halved until the product fits
 * a word, which leaves the count 33 bits at least.
 */
uint64_t
timebase_tsc_hz(void)
{
	uint64_t	ns = timebase_mono_ns();
	uint64_t	counts = rdtsc_ordered() - tb_tsc_start;

	while (counts >> 34) {
		counts >>= 1;
		ns >>= 1;
	}
	return ns == 0 ? 0 : counts * NS_PER_SEC / ns;
}

/* A new rate for the TSC: its line goes on from where it is now. */
void
timebase_rate(uint64_t rate)
{
	if (rate == 0 || !tb_wlock_ready)
		return;
	tb_write_begin();
	tb_tsc_rate = rate;
	if (tb.source == TB_TSC) {
		tb_rebase(tb_count(&tb));
		tb.mult = tb_mult(rate);
	}
	tb_write_end();
}

/*
 * The TSC taken away -- a processor's counter behind the master's, or the
 * watchdog's verdict: the line goes on from the source the rule names
 * without it, from where the TSC's line is now.
 */
void
timebase_withdraw_tsc(void)
{
	unsigned	source, width;

	tb_tsc_left = 1;
	if (tb.source != TB_TSC)
		return;
	tb_choose(&source, &width);
	tb_switch(source, width);
}

/*
 * The watchdog named the HPET (rulers_distrust()): the line goes on from the
 * source the rule names without it, if it was read from the HPET.
 */
void
timebase_withdraw_hpet(void)
{
	unsigned	source, width;

	if (tb.source != TB_HPET)
		return;
	tb_choose(&source, &width);
	if (source != TB_HPET)
		tb_switch(source, width);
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
	tb.wall_off = (int64_t) real_ns - (int64_t) tb_at(&tb, tb_count(&tb));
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

/*
 * A 32-bit count's base taken again before the count can no longer be told
 * from its wrap: from the master's tick (machine_timebase_tick()).
 */
static void
tb_keep(void)
{
	struct tb_pair	p;

	tb_read(&p);
	if (p.width != 32 || tb_delta(&p, tb_count(&p)) < TB_KEEP32)
		return;
	tb_write_begin();
	if (tb.width == 32)
		tb_rebase(tb_count(&tb));
	tb_write_end();
}

/*
 * For clock_walk (#318): where the count is a 32-bit one, an offset that puts
 * its wrap `ns' from now, so that the walk's readers cross it -- what a
 * 32-bit counter does every few minutes, in every boot that reads one.  The
 * line is taken again at the same moment, so it does not move.  0 where the
 * count is not 32 bits.  Compiled in release kernels too, as clock_walk is,
 * and called by nothing there.
 */
int
timebase_wrap_in(uint64_t ns)
{
	uint64_t	counts;
	uint32_t	raw;

	if (tb.source != TB_HPET || tb.width != 32)
		return 0;
	counts = ns * hpet_hz() / NS_PER_SEC;
	tb_write_begin();
	raw = hpet_read32();
	tb_rebase((uint32_t) (raw + tb.count_off));
	tb.count_off = (uint32_t) (0U - raw - (uint32_t) counts);
	tb.base_count = (uint32_t) (raw + tb.count_off);
	tb_write_end();
	return 1;
}

/* The source's count now, as the timebase reads it (clock_walk). */
uint64_t
timebase_count(void)
{
	struct tb_pair	p;

	tb_read(&p);
	return tb_count(&p);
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
	tb_keep();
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
