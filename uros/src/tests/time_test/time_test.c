/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 *
 * time_test (#1024): the waits a program asks for, timed -- the user half of
 * the time before #1023 changes it.  The kernel's half, an idle processor's
 * wakeups and one arm of the timer, is in its boot lines
 * (x86_64/time/time_baseline.c).
 *
 * nanosleep(), mach_msg()'s receive timeout and, since #1025, clock_sleep() on
 * the realtime clock, each of 1, 10 and 15 ms, TT_WAITS times back to back, as a program that sleeps in a loop asks them,
 * timed by the TSC in user mode and turned into time at the rate the kernel
 * arms its timer by, which host_info(HOST_TIME_INFO) gives.  Of each arm: how
 * long its waits lasted, and how late each ended -- from the moment it asked
 * for to this thread running again, through the master's tick, softclock and
 * the switch -- the median, the minimum and the maximum.
 *
 * A wait that ended before the time it asked for is WRONG: POSIX lets a sleep
 * last longer and never shorter, and 963ca2cc added a tick to every timeout so
 * that none does; a wait that answered anything but its timeout is WRONG as
 * well.  Every arm is NOT ASKED where the kernel gives no TSC rate: the
 * watchdog took the TSC away, or the kernel does not say.
 *
 * And an arm whose median wait ended past its time by more than its precision
 * and half a tick is WRONG (#1025).  The precision is what the timer queue may
 * add to bring near timers to one interrupt: none for nanosleep(), which POSIX
 * gives no way to declare one, a sixteenth for mach_msg()'s timeout, which
 * cannot declare one either, and none for clock_sleep(), which asks for a time
 * and is given it (#1025: the realtime clock's alarm is a callout).  A wait counted in ticks, as every wait was
 * before #1025, ends most of a tick past its time when it starts just after a
 * tick, as back-to-back waits do; one ended at its deadline is late only by
 * the time its thread took to run, well inside half a tick.
 *
 * And four arms ask what the kernel charges a thread for (#788), through
 * thread_info(): [10] a known time in ring 3, [11] a known time inside one
 * system call, [12] a thread that is asleep at every tick, and whether
 * timesharing sees it, and [13] a thread that runs while another reads it.
 * The kernel charged a tick, 10 ms, to whoever ran when the tick came: 0 for
 * the first three, however long they ran, and 10 ms at a time for the last.
 *
 * Alone in a boot of its own, GRUB entry 78's time.conf, so that nothing else
 * runs while it waits and the numbers are the waits' own.
 */

#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include <mach.h>
#include <mach_init.h>
#include <mach/mach_host.h>
#include <mach/host_info.h>
#include <mach/mach_port.h>
#include <mach/mach_traps.h>	/* mach_host_self */
#include <mach/message.h>
#include <mach/mach_syscalls.h>	/* clock_sleep_trap (#1025) */
#include <mach/clock_types.h>	/* REALTIME_CLOCK, TIME_RELATIVE */
#include <mach/clock.h>		/* host_get_clock_service */
#include <mach/policy.h>	/* policy_timeshare_info (#788) */
#include <mach/thread_info.h>

#define	TT_WAITS	100	/* waits of each arm, as #1024 asks */

static const unsigned	tt_ms[3] = { 1, 10, 15 };

static uint64_t		tt_hz;		/* the kernel's TSC rate, 0: none */
static unsigned		tt_tick_hz;	/* its ticks a second, 0: unsaid */
static uint64_t		tt_c[TT_WAITS];	/* each wait, in TSC counts */
static mach_port_t	tt_port;	/* a port nobody sends to */
static mach_port_t	tt_clock;	/* the realtime clock (#1025) */
static unsigned		tt_asked, tt_passed;

static inline uint64_t
tt_tsc(void)
{
	uint32_t	lo, hi;

	__asm__ __volatile__("lfence; rdtsc; lfence"
			     : "=a" (lo), "=d" (hi) :: "memory");
	return ((uint64_t) hi << 32) | lo;
}

/* TSC counts as nanoseconds, split so that neither part overflows. */
static int64_t
tt_ns(uint64_t c)
{
	return (int64_t) (c / tt_hz * 1000000000ULL
			  + c % tt_hz * 1000000000ULL / tt_hz);
}

static void
tt_sort(uint64_t *v, unsigned n)
{
	unsigned	i, j;
	uint64_t	x;

	for (i = 1; i < n; i++) {
		x = v[i];
		for (j = i; j > 0 && v[j - 1] > x; j--)
			v[j] = v[j - 1];
		v[j] = x;
	}
}

/* Nanoseconds as milliseconds to the microsecond, "-1.234" for a negative. */
static const char *
tt_ms3(char *b, size_t n, int64_t ns)
{
	uint64_t	u = ns < 0 ? (uint64_t) -ns : (uint64_t) ns;

	u /= 1000;			/* microseconds */
	snprintf(b, n, "%s%llu.%03llu", ns < 0 ? "-" : "",
		 (unsigned long long) (u / 1000),
		 (unsigned long long) (u % 1000));
	return b;
}

static int
tt_nanosleep(unsigned ms)
{
	struct timespec	ts = { (time_t) (ms / 1000),
			       (long) (ms % 1000) * 1000000L };

	return nanosleep(&ts, NULL) == 0 ? 0 : -1;
}

/* A receive on a port nobody sends to: its timeout is the only way out. */
static int
tt_receive(unsigned ms)
{
	struct {
		mach_msg_header_t	h;
		char			body[256];
	}		m;
	kern_return_t	kr;

	kr = mach_msg(&m.h, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof m,
		      tt_port, ms, MACH_PORT_NULL);
	return kr == MACH_RCV_TIMED_OUT ? 0 : -1;
}

/*
 * clock_sleep() on the realtime clock, its alarm a callout since #1025: it was
 * refused at once before, the clock having no c_setalrm (#1013).
 */
static int
tt_clock_sleep(unsigned ms)
{
	tvalspec_t	wake;

	return clock_sleep_trap(tt_clock, TIME_RELATIVE, (int) (ms / 1000),
				(int) (ms % 1000) * 1000000, &wake)
	       == KERN_SUCCESS ? 0 : -1;
}

/*
 * An arm: `ms' asked TT_WAITS times through `wait', its precision a
 * `prec_den'th of the time asked, or none where `prec_den' is 0.
 */
static void
tt_arm(unsigned arm, const char *what, unsigned ms, unsigned prec_den,
       int (*wait)(unsigned))
{
	char		a[24], b[24], c[24], d[24], e[24], f[24], g[24], h[24];
	unsigned	i, early = 0, failed = 0, late = 0;
	int64_t		asked = (int64_t) ms * 1000000;
	int64_t		prec = prec_den != 0 ? asked / prec_den : 0;
	int64_t		half_tick;

	if (tt_hz == 0) {
		printf("time_test: [%u] %s(%u ms): NOT ASKED -- the kernel "
		       "gives no TSC rate to time it by\n", arm, what, ms);
		return;
	}
	tt_asked++;
	for (i = 0; i < TT_WAITS; i++) {
		uint64_t	t0 = tt_tsc();

		if (wait(ms) != 0)
			failed++;
		tt_c[i] = tt_tsc() - t0;
	}
	tt_sort(tt_c, TT_WAITS);
	for (i = 0; i < TT_WAITS; i++)
		if (tt_ns(tt_c[i]) < asked)
			early++;

	printf("time_test: [%u] %s(%u ms) x%u: lasted median %s ms, minimum "
	       "%s, maximum %s; late by median %s, minimum %s, maximum %s%s\n",
	       arm, what, ms, TT_WAITS,
	       tt_ms3(a, sizeof a, tt_ns(tt_c[TT_WAITS / 2])),
	       tt_ms3(b, sizeof b, tt_ns(tt_c[0])),
	       tt_ms3(c, sizeof c, tt_ns(tt_c[TT_WAITS - 1])),
	       tt_ms3(d, sizeof d, tt_ns(tt_c[TT_WAITS / 2]) - asked),
	       tt_ms3(e, sizeof e, tt_ns(tt_c[0]) - asked),
	       tt_ms3(f, sizeof f, tt_ns(tt_c[TT_WAITS - 1]) - asked),
	       early != 0 ? " -- WRONG, a wait ended before the time it asked"
	       : failed != 0 ? " -- WRONG, a wait answered other than its "
			       "timeout"
	       : " -- none shorter than asked");
	if (tt_tick_hz == 0) {
		printf("time_test: [%u] how late the median ended: NOT ASKED -- "
		       "the kernel gives no tick rate (#1025)\n", arm);
	} else {
		half_tick = 500000000LL / tt_tick_hz;
		late = tt_ns(tt_c[TT_WAITS / 2]) - asked > prec + half_tick;
		printf("time_test: [%u] the median ended %s ms past its time, %s "
		       "its precision %s and half a tick %s%s (#1025)\n",
		       arm, d, late ? "beyond" : "within",
		       tt_ms3(g, sizeof g, prec), tt_ms3(h, sizeof h, half_tick),
		       late ? " -- WRONG" : "");
	}
	if (early != 0 || failed != 0)
		printf("time_test: [%u] WRONG -- %u of %u ended early, %u of %u "
		       "answered other than their timeout\n",
		       arm, early, TT_WAITS, failed, TT_WAITS);
	if (early == 0 && failed == 0 && late == 0)
		tt_passed++;
}

/*
 * ---- What a thread is charged for (#788) -------------------------------
 *
 * All four arms read the thread's own two times, user and system, which
 * thread_info() gives in whole microseconds, and hold them against the TSC
 * read in ring 3.
 */

/* What a thread has been charged, in microseconds. */
struct tt_times {
	int64_t	user;
	int64_t	system;
};

static unsigned	tt_unread;		/* thread_info() refused */

static void
tt_times(mach_port_t thread, struct tt_times *t, int *usage)
{
	thread_basic_info_data_t	b;
	mach_msg_type_number_t		n = THREAD_BASIC_INFO_COUNT;

	if (thread_info(thread, THREAD_BASIC_INFO, (thread_info_t) &b, &n)
							!= KERN_SUCCESS) {
		memset(&b, 0, sizeof b);
		tt_unread++;
	}
	t->user = (int64_t) b.user_time.seconds * 1000000
		  + b.user_time.microseconds;
	t->system = (int64_t) b.system_time.seconds * 1000000
		    + b.system_time.microseconds;
	if (usage != NULL)
		*usage = b.cpu_usage;
}

/* Whether every reading of the arm just run was answered, and says so if not. */
static int
tt_all_read(unsigned arm)
{
	unsigned	n = tt_unread;

	tt_unread = 0;
	if (n != 0)
		printf("time_test: [%u] WRONG -- thread_info() refused %u "
		       "readings (#788)\n", arm, n);
	return n == 0;
}

static int64_t
tt_us(uint64_t c)
{
	return tt_ns(c) / 1000;
}

/*
 * Run in ring 3 until `want' counts of the TSC have gone by, and answer how
 * many of them were this thread's for certain.
 *
 * A step is one turn of the loop: the counts between two readings that nothing
 * came between.  A longer one was spent elsewhere -- in an interrupt, in
 * another thread, in the host -- and is not known to be this thread's, so it
 * is not counted.
 */
static uint64_t	tt_gap;			/* the longest step that is one turn */

static uint64_t
tt_run(uint64_t want)
{
	uint64_t	seen = 0, start, last, now;

	start = last = __builtin_ia32_rdtsc();
	do {
		now = __builtin_ia32_rdtsc();
		if (now - last <= tt_gap)
			seen += now - last;
		last = now;
	} while (now - start < want);
	return seen;
}

/* A turn of tt_run()'s loop here and now: eight medians, and 200 ns at least. */
static void
tt_find_gap(void)
{
	static uint64_t	step[1001];
	uint64_t	last, now;
	unsigned	i;

	last = __builtin_ia32_rdtsc();
	for (i = 0; i < 1001; i++) {
		now = __builtin_ia32_rdtsc();
		step[i] = now - last;
		last = now;
	}
	tt_sort(step, 1001);
	tt_gap = step[500] * 8;
	if (tt_gap < tt_hz / 5000000)
		tt_gap = tt_hz / 5000000;
}

#define	TT_WINDOWS	40		/* undisturbed windows of [10] and [11] */
#define	TT_TRIES	2000		/* and how many they are looked for in */
#define	TT_WINDOW_US	250		/* each of [10]'s: a host that ticks at
					 * 1000 Hz comes between longer ones */
#define	TT_PAGES	2048		/* what [11] gives back in one call */

/*
 * [10] A known time in ring 3, and thread_info() around it.
 *
 * In a window left alone, no step of the loop longer than a turn of it, the
 * time in ring 3 is known: what the loop counted, and the user half of one call
 * of thread_info() -- the way out of the first and the way into the second --
 * which a thousand calls back to back give.  The loop does not see those two:
 * what came there, a host that ran something else, made the call longer, and a
 * window is left alone only where neither call took TT_CALL_NS more than such
 * calls do.  In every one the user time charged must be the time known, within
 * the microsecond thread_info() rounds each reading to and one more, and within
 * one microsecond on their average, where the rounding goes away.
 */
#define	TT_CALL_NS	400

struct tt_window {
	int64_t		user;		/* charged between the readings, ns */
	uint64_t	seen;		/* what the loop counted between them */
	uint64_t	unseen;		/* and what it did not */
	uint64_t	call[2];	/* how long each reading took */
};

static void
tt_window(mach_port_t self, struct tt_window *w)
{
	struct tt_times	t0, t1;
	uint64_t	c0, c1, c2;

	c0 = tt_tsc();
	tt_times(self, &t0, NULL);
	c1 = tt_tsc();
	w->call[0] = c1 - c0;
	w->seen = tt_run(tt_hz / 1000000 * TT_WINDOW_US);
	c2 = tt_tsc();
	w->unseen = c2 - c1 - w->seen;
	tt_times(self, &t1, NULL);
	w->call[1] = tt_tsc() - c2;
	w->user = (t1.user - t0.user) * 1000;
}

static void
tt_charged_user(unsigned arm)
{
	static uint64_t	took[2][100];
	mach_port_t	self = mach_thread_self();
	struct tt_times	t0, t1;
	struct tt_window	w, worst;
	int64_t		call, off, sum = 0, most = 0;
	unsigned	i, clean = 0, wrong = 0, tries;
	char		a[24], b[24], c[24];

	tt_asked++;
	tt_times(self, &t0, NULL);
	for (i = 0; i < 1000; i++)
		tt_times(self, &t1, NULL);
	call = t1.user - t0.user;	/* of a thousand: in nanoseconds */

	/* What the two calls of a window take: a quarter took no longer. */
	for (i = 0; i < 100; i++) {
		tt_window(self, &w);
		took[0][i] = w.call[0];
		took[1][i] = w.call[1];
	}
	tt_sort(took[0], 100);
	tt_sort(took[1], 100);

	memset(&worst, 0, sizeof worst);
	for (tries = 0; tries < TT_TRIES && clean < TT_WINDOWS; tries++) {
		tt_window(self, &w);
		if (w.unseen > tt_gap
		    || tt_ns(w.call[0]) > tt_ns(took[0][25]) + TT_CALL_NS
		    || tt_ns(w.call[1]) > tt_ns(took[1][25]) + TT_CALL_NS)
			continue;
		clean++;
		off = w.user - tt_ns(w.seen) - call;
		sum += off;
		if (off < -2000 || off > 2000)
			wrong++;
		if (clean == 1 || (off < 0 ? -off : off)
				  > (most < 0 ? -most : most)) {
			most = off;
			worst = w;
		}
	}
	(void) mach_port_deallocate(mach_task_self(), self);
	if (clean < TT_WINDOWS / 4) {
		tt_asked--;
		printf("time_test: [%u] charged for ring 3: NOT ASKED -- %u of "
		       "%u windows of %u us were left alone (#788)\n",
		       arm, clean, tries, TT_WINDOW_US);
		return;
	}
	sum /= clean;
	wrong += sum < -1000 || sum > 1000;
	printf("time_test: [%u] %u us in ring 3, %u windows left alone of %u: "
	       "charged as user %s ms off on average, %s at worst, a call of "
	       "thread_info() being %s%s (#788)\n", arm, TT_WINDOW_US, clean,
	       tries,
	       tt_ms3(a, sizeof a, sum), tt_ms3(b, sizeof b, most),
	       tt_ms3(c, sizeof c, call),
	       wrong != 0 ? " -- WRONG, not the time it ran" : "");
	if (wrong != 0)
		printf("time_test: [%u] WRONG -- the worst was charged %lld ns, "
		       "the loop saw %lld and not %lld, its calls took %lld and "
		       "%lld where %lld and %lld are usual\n", arm,
		       (long long) worst.user, (long long) tt_ns(worst.seen),
		       (long long) tt_ns(worst.unseen),
		       (long long) tt_ns(worst.call[0]),
		       (long long) tt_ns(worst.call[1]),
		       (long long) tt_ns(took[0][25]),
		       (long long) tt_ns(took[1][25]));
	if (tt_all_read(arm) && wrong == 0)
		tt_passed++;
}

/*
 * [11] One long system call, and thread_info() around it.
 *
 * vm_deallocate() of pages all touched frees each of them in this thread, in
 * the kernel: a tenth of a millisecond or more in one call.  The time that
 * passed around the call is known, and in a window nothing else ran in, the
 * thread is charged all of it, as system time but for the way in and out.  A
 * window in which another thread ran is charged less, and none is ever charged
 * more than the time that passed: half the windows must be charged what
 * passed, and every one no more.  And half must be charged a tenth of it at
 * most as user, for the stubs' own ring 3: a host that ran something else in
 * there makes one more.
 */
static void
tt_charged_system(unsigned arm)
{
	mach_port_t	self = mach_thread_self();
	struct tt_times	t0, t1;
	vm_offset_t	area;
	int64_t		in = 0, out, user, all, low = 0, high = 0;
	uint64_t	c0, c1, c2, c3;
	unsigned	i, j, whole = 0, over = 0, failed = 0, system = 0;
	char		a[24], b[24], c[24];

	tt_asked++;
	for (i = 0; i < TT_WINDOWS; i++) {
		area = 0;
		if (vm_allocate(mach_task_self(), &area,
				TT_PAGES * vm_page_size, TRUE) != KERN_SUCCESS) {
			failed++;
			continue;
		}
		for (j = 0; j < TT_PAGES; j++)
			*(volatile char *) (area + j * vm_page_size) = 1;
		c0 = tt_tsc();
		tt_times(self, &t0, NULL);
		c1 = tt_tsc();
		if (vm_deallocate(mach_task_self(), area,
				  TT_PAGES * vm_page_size) != KERN_SUCCESS)
			failed++;
		c2 = tt_tsc();
		tt_times(self, &t1, NULL);
		c3 = tt_tsc();
		in = tt_ns(c2 - c1);	/* passed between the two readings, */
		out = tt_ns(c3 - c0);	/* at least and at most */
		user = (t1.user - t0.user) * 1000;
		all = user + (t1.system - t0.system) * 1000;
		if (all >= in - 2000)
			whole++;
		if (all > out + 2000)
			over++;
		if (i == 0 || all - in < low)
			low = all - in;
		if (i == 0 || all - out > high)
			high = all - out;
		if (user <= in / 10 + 2000)
			system++;
	}
	(void) mach_port_deallocate(mach_task_self(), self);
	failed += system < TT_WINDOWS / 2;
	printf("time_test: [%u] vm_deallocate() of %u pages x%u, the last %s ms: "
	       "%u charged the time that passed, %u more than it, %u a tenth of "
	       "it at most as user%s (#788)\n", arm, TT_PAGES, TT_WINDOWS,
	       tt_ms3(a, sizeof a, in), whole, over, system,
	       whole < TT_WINDOWS / 2 || over != 0 || failed != 0
	       ? " -- WRONG" : "");
	if (whole < TT_WINDOWS / 2 || over != 0)
		printf("time_test: [%u] WRONG -- charged from %s ms off what "
		       "passed to %s ms past it\n", arm,
		       tt_ms3(b, sizeof b, low), tt_ms3(c, sizeof c, high));
	if (tt_all_read(arm) && whole >= TT_WINDOWS / 2 && over == 0
	    && failed == 0)
		tt_passed++;
}

/*
 * Where in its period this processor's tick comes, by what it does to
 * tt_run()'s loop: a step longer than a turn, at the same place in every
 * period.  A host's own ticks do the same to a guest, at their places, and
 * are shorter -- one exit, and no interrupt of ours -- so the place is the one
 * whose longest step was longest in three periods of four.  The TSC at the
 * last of them, or 0 where no place had one.
 */
#define	TT_PLACES	50
#define	TT_PERIODS	20

static uint64_t
tt_find_tick(uint64_t period)
{
	static uint64_t	step[TT_PLACES][TT_PERIODS], at[TT_PLACES];
	uint64_t	start, last, now, best = tt_gap, tick = 0;
	unsigned	k, turn = 0;

	memset(step, 0, sizeof step);
	start = last = __builtin_ia32_rdtsc();
	for (;;) {
		now = __builtin_ia32_rdtsc();
		turn = (unsigned) ((last - start) / period);
		if (turn >= TT_PERIODS)
			break;
		k = (unsigned) ((last - start) % period * TT_PLACES / period);
		if (now - last > step[k][turn]) {
			step[k][turn] = now - last;
			if (now - last > tt_gap)
				at[k] = last;
		}
		last = now;
	}
	for (k = 0; k < TT_PLACES; k++) {
		tt_sort(step[k], TT_PERIODS);
		if (step[k][TT_PERIODS / 4] > best) {
			best = step[k][TT_PERIODS / 4];
			tick = at[k];
		}
	}
	return tick;
}

/*
 * [12] The cheat (Tsafrir, Etsion and Feitelson, "Secretly Monopolizing the
 * CPU Without Superuser Privileges", USENIX Security 2007).
 *
 * The thread finds where its processor's tick comes, then runs from just after
 * a tick to nine tenths of the way to the next and sleeps past it, for three
 * seconds.  It ran four fifths of them, and the kernel that charges whoever
 * runs at the tick charges it nothing and leaves it the priority of a thread
 * that never ran.  It must be charged as user what it saw itself run, and no
 * more than the time it was not asleep; and timesharing must see it, in its
 * usage and in its priority.
 */
#define	TT_CHEAT_TICKS	300

static void
tt_cheat(unsigned arm)
{
	mach_port_t		self = mach_thread_self();
	policy_timeshare_info_data_t	p;
	mach_msg_type_number_t	n = POLICY_TIMESHARE_INFO_COUNT;
	uint64_t		period = tt_hz / tt_tick_hz, tick, now, from;
	uint64_t		turn, seen = 0, awake = 0, gone;
	struct tt_times		t0, t1;
	struct timespec		nap = { 0, 160000000L / (long) tt_tick_hz };
	int64_t			user;
	int			usage = 0, less, more, unseen;
	unsigned		i, met = 0;
	char			a[24], b[24], c[24];

	tick = tt_find_tick(period);
	if (tick == 0) {
		(void) mach_port_deallocate(mach_task_self(), self);
		printf("time_test: [%u] asleep at every tick: NOT ASKED -- no "
		       "tick found at one place in %u periods (#788)\n", arm,
		       TT_PERIODS);
		return;
	}
	tt_asked++;
	(void) nanosleep(&nap, NULL);
	tt_times(self, &t0, NULL);
	from = tt_tsc();
	gone = from;
	for (i = 0; i < TT_CHEAT_TICKS; i++) {
		now = tt_tsc() - tick;
		turn = now / period;
		now %= period;
		if (now < period * 9 / 10)
			seen += tt_run(period * 9 / 10 - now);
		met += (tt_tsc() - tick) / period != turn;
		awake += tt_tsc() - from;
		(void) nanosleep(&nap, NULL);
		from = tt_tsc();
	}
	gone = tt_tsc() - gone;
	tt_times(self, &t1, &usage);
	if (thread_info(self, THREAD_SCHED_TIMESHARE_INFO, (thread_info_t) &p,
			&n) != KERN_SUCCESS)
		p.base_priority = p.cur_priority = -1;
	(void) mach_port_deallocate(mach_task_self(), self);

	user = (t1.user - t0.user) * 1000;
	less = user < tt_ns(seen) - 2000;
	more = user > tt_ns(awake) + tt_ns(awake) / 100;
	/* Aged by 5/8 a second, three seconds in: under half what it ran. */
	unseen = usage < (int) (seen * 1000 / gone) / 4
		 || p.cur_priority <= p.base_priority;
	printf("time_test: [%u] asleep at %u ticks of %u: ran %s ms of %s, "
	       "charged %s as user%s; its usage %d of 1000, its priority %d "
	       "from %d%s (#788)\n", arm, TT_CHEAT_TICKS - met, TT_CHEAT_TICKS,
	       tt_ms3(a, sizeof a, tt_ns(seen)), tt_ms3(b, sizeof b, tt_ns(gone)),
	       tt_ms3(c, sizeof c, user),
	       less ? " -- WRONG, less than it ran" :
	       more ? " -- WRONG, more than it was awake" : "",
	       usage, p.cur_priority, p.base_priority,
	       unseen ? " -- WRONG, timesharing does not see it" : "");
	if (tt_all_read(arm) && !less && !more && !unseen)
		tt_passed++;
}

/*
 * [13] A thread that runs, read by another.
 *
 * tt_busy() goes in and out of the kernel as fast as it can, runs in ring 3
 * and gives its processor up.  Each reading of its times is no less than the
 * one before, and grows by no more than the time from before the one to after
 * the other, the kernel having read the clock somewhere in each.
 */
#define	TT_READINGS	20000

static volatile int	tt_stop;
static volatile mach_port_t	tt_busy_port;

static void *
tt_busy(void *arg)
{
	unsigned	i;

	tt_busy_port = mach_thread_self();
	while (!tt_stop) {
		for (i = 0; i < 200; i++)
			(void) swtch();
		(void) tt_run(tt_hz / 50000);	/* 20 us */
	}
	return arg;
}

static void
tt_read_running(unsigned arm)
{
	struct tt_times	was, is;
	pthread_t	th;
	uint64_t	before, c0, c1;
	int64_t		grew, passed, worst = 0;
	unsigned	i, back = 0, over = 0, still = 0;
	char		a[24], b[24];

	tt_asked++;
	if (pthread_create(&th, NULL, tt_busy, NULL) != 0) {
		printf("time_test: [%u] WRONG -- no thread to read\n", arm);
		return;
	}
	while (tt_busy_port == MACH_PORT_NULL)
		(void) nanosleep(&(struct timespec) { 0, 1000000 }, NULL);
	before = tt_tsc();
	tt_times(tt_busy_port, &was, NULL);
	for (i = 0; i < TT_READINGS; i++) {
		c0 = tt_tsc();
		tt_times(tt_busy_port, &is, NULL);
		c1 = tt_tsc();
		grew = is.user - was.user + is.system - was.system;
		passed = tt_us(c1 - before) + 2;
		if (is.user < was.user || is.system < was.system)
			back++;
		if (grew > passed)
			over++;
		if (grew - passed > worst)
			worst = grew - passed;
		if (grew == 0)
			still++;
		was = is;
		before = c0;
		if (i % 100 == 0)	/* one processor: the other's turn */
			(void) swtch();
	}
	tt_stop = 1;
	(void) pthread_join(th, NULL);
	(void) mach_port_deallocate(mach_task_self(), tt_busy_port);
	printf("time_test: [%u] a running thread read %u times: %u went back, "
	       "%u grew by more than the time between them%s, %u did not grow; "
	       "%s ms as user, %s as system%s (#788)\n", arm, TT_READINGS,
	       back, over, over != 0 ? " and 2 us" : "", still,
	       tt_ms3(a, sizeof a, was.user * 1000),
	       tt_ms3(b, sizeof b, was.system * 1000),
	       back != 0 || over != 0 ? " -- WRONG" : "");
	if (over != 0)
		printf("time_test: [%u] WRONG -- by up to %lld us\n", arm,
		       (long long) worst);
	if (tt_all_read(arm) && back == 0 && over == 0)
		tt_passed++;
}

int
main(void)
{
	host_time_info_data_t	t;
	mach_msg_type_number_t	n = HOST_TIME_INFO_COUNT;
	mach_port_t		host = mach_host_self();
	kern_return_t		kr;
	unsigned		i, arm = 0;

	printf("time_test: started (#1024)\n");
	kr = host_info(host, HOST_TIME_INFO, (host_info_t) &t, &n);
	if (host_get_clock_service(host, REALTIME_CLOCK, &tt_clock)
							!= KERN_SUCCESS)
		tt_clock = MACH_PORT_NULL;
	(void) mach_port_deallocate(mach_task_self(), host);
	if (kr == KERN_SUCCESS && n >= HOST_TIME_INFO_COUNT) {
		tt_hz = (uint64_t) t.tsc_hz_high << 32 | t.tsc_hz_low;
		tt_tick_hz = t.hz;
	}
	printf("time_test: host_info(HOST_TIME_INFO) answered kr=%d: the TSC at "
	       "%llu Hz, %u ticks a second, backend %u (#1024)\n", (int) kr,
	       (unsigned long long) tt_hz, kr == KERN_SUCCESS ? t.hz : 0,
	       kr == KERN_SUCCESS ? t.backend : 0);

	if (mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE,
			       &tt_port) != KERN_SUCCESS) {
		printf("time_test: WRONG -- no port to receive on\n");
		tt_port = MACH_PORT_NULL;
	}

	for (i = 0; i < 3; i++)
		tt_arm(++arm, "nanosleep", tt_ms[i], 0, tt_nanosleep);
	for (i = 0; i < 3; i++) {
		if (tt_port == MACH_PORT_NULL) {
			tt_asked++;
			printf("time_test: [%u] WRONG -- mach_msg(%u ms) has no "
			       "port to receive on\n", ++arm, tt_ms[i]);
			continue;
		}
		tt_arm(++arm, "mach_msg receive", tt_ms[i], 16, tt_receive);
	}
	for (i = 0; i < 3; i++) {
		if (tt_clock == MACH_PORT_NULL) {
			tt_asked++;
			printf("time_test: [%u] WRONG -- clock_sleep(%u ms) has no "
			       "clock to sleep on\n", ++arm, tt_ms[i]);
			continue;
		}
		tt_arm(++arm, "clock_sleep", tt_ms[i], 0, tt_clock_sleep);
	}

	if (tt_hz == 0 || tt_tick_hz == 0) {
		printf("time_test: [10] to [13]: NOT ASKED -- the kernel gives "
		       "no TSC rate and tick rate to time them by (#788)\n");
	} else {
		tt_find_gap();
		tt_charged_user(10);
		tt_charged_system(11);
		tt_cheat(12);
		tt_read_running(13);
	}

	printf("time_test: %u of %u arms passed%s\n", tt_passed, tt_asked,
	       tt_passed == tt_asked ? "" : " -- WRONG");
	return tt_passed == tt_asked ? 0 : 1;
}
