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
 * And five arms ask what the kernel charges a thread for (#788), through
 * thread_info(): [10] a known time, [11] which half of it a second in ring 3
 * and a second in the kernel go to, [12] a thread that is asleep at every tick,
 * and whether timesharing sees it, [13] a thread that runs while another reads
 * it, and [14] a second in the kernel after many ticks that found the thread in
 * ring 3 and hardly running.  The kernel charged a tick, 10 ms, to whoever ran
 * when the tick came: 0 for [10] and [12], however long they ran, and 10 ms at
 * a time for [13] and [14].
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
 * All five arms read the thread's own two times, user and system, which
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

/* What was charged from one reading to the next, in nanoseconds. */
static int64_t
tt_all(const struct tt_times *was, const struct tt_times *is)
{
	return (is->user - was->user + is->system - was->system) * 1000;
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

#define	TT_WINDOWS	40		/* [10]'s windows left alone */
#define	TT_TRIES	2000		/* and how many they are looked for in */
#define	TT_WINDOW_US	250		/* each: a host that ticks at 1000 Hz
					 * comes between longer ones */

/*
 * [10] A known time, and thread_info() around it.
 *
 * In a window left alone, no step of the loop longer than a turn of it and
 * neither call of thread_info() more than TT_CALL_NS longer than a quarter of
 * such calls, nothing ran on this processor but the thread.  It must be charged
 * the time that passed between the two readings: the loop's, and one call's,
 * since each reading is taken at the same place in its call.  In every window
 * within the microsecond thread_info() rounds each reading to and one more,
 * and within one microsecond on their average, where the rounding goes away.
 */
#define	TT_CALL_NS	400

struct tt_window {
	int64_t		charged;	/* between the readings, ns */
	uint64_t	passed;		/* from one call to the other */
	uint64_t	unseen;		/* and what of it the loop did not see */
	uint64_t	call[2];	/* how long each reading took */
};

static void
tt_window(mach_port_t self, struct tt_window *w)
{
	struct tt_times	t0, t1;
	uint64_t	c0, c1, c2, seen;

	c0 = tt_tsc();
	tt_times(self, &t0, NULL);
	c1 = tt_tsc();
	w->call[0] = c1 - c0;
	seen = tt_run(tt_hz / 1000000 * TT_WINDOW_US);
	c2 = tt_tsc();
	w->passed = c2 - c1;
	w->unseen = w->passed - seen;
	tt_times(self, &t1, NULL);
	w->call[1] = tt_tsc() - c2;
	w->charged = tt_all(&t0, &t1);
}

static void
tt_charged(unsigned arm)
{
	static uint64_t	took[2][100];
	mach_port_t	self = mach_thread_self();
	struct tt_window	w, worst;
	int64_t		off, sum = 0, most = 0;
	unsigned	i, clean = 0, wrong = 0, tries;

	tt_asked++;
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
		off = w.charged - tt_ns(w.passed
					+ (w.call[0] + w.call[1]) / 2);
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
		printf("time_test: [%u] charged for the time it ran: NOT ASKED "
		       "-- %u of %u windows of %u us were left alone (#788)\n",
		       arm, clean, tries, TT_WINDOW_US);
		return;
	}
	sum /= clean;
	wrong += sum < -1000 || sum > 1000;
	printf("time_test: [%u] %u us and a call of thread_info() of %lld ns, "
	       "%u windows left alone of %u: charged %lld ns off on average, "
	       "%lld at worst%s (#788)\n", arm, TT_WINDOW_US,
	       (long long) tt_ns(took[0][25]), clean, tries, (long long) sum,
	       (long long) most,
	       wrong != 0 ? " -- WRONG, not the time it ran" : "");
	if (wrong != 0)
		printf("time_test: [%u] WRONG -- the worst was charged %lld ns, "
		       "where %lld passed between its calls, which took %lld "
		       "and %lld where %lld and %lld are usual\n", arm,
		       (long long) worst.charged,
		       (long long) tt_ns(worst.passed),
		       (long long) tt_ns(worst.call[0]),
		       (long long) tt_ns(worst.call[1]),
		       (long long) tt_ns(took[0][25]),
		       (long long) tt_ns(took[1][25]));
	if (tt_all_read(arm) && wrong == 0)
		tt_passed++;
}

#define	TT_HALF_MS	1000
#define	TT_PAGES	2048

/* TT_PAGES pages that are all there, or 0. */
static vm_offset_t
tt_pages(void)
{
	vm_offset_t	area;
	unsigned	j;

	if (vm_allocate(mach_task_self(), &area, TT_PAGES * vm_page_size, TRUE)
							!= KERN_SUCCESS)
		return 0;
	for (j = 0; j < TT_PAGES; j++)
		*(volatile char *) (area + j * vm_page_size) = 1;
	return area;
}

/* TT_HALF_MS in the kernel, in calls over them: how many, 0 if one failed. */
static unsigned
tt_in_kernel(vm_offset_t area)
{
	uint64_t	start = tt_tsc(), want = tt_hz / 1000 * TT_HALF_MS;
	unsigned	calls;

	for (calls = 0; tt_tsc() - start < want; calls++)
		if (vm_protect(mach_task_self(), area, TT_PAGES * vm_page_size,
			       FALSE, calls & 1 ? VM_PROT_READ | VM_PROT_WRITE
						: VM_PROT_READ) != KERN_SUCCESS)
			return 0;
	return calls;
}

/*
 * [11] Its two halves: a second in ring 3, and a second in the kernel.
 *
 * What a thread ran is counted, and how much of it was in ring 3 is sampled:
 * each tick gives the half it finds the thread in what the thread ran since the
 * one before.  So what is asked is a second, a hundred ticks, and not a window.
 * The one in ring 3 is tt_run()'s loop.  The other is vm_protect() of TT_PAGES
 * pages that are all there: a tenth of a millisecond a call, of which a kernel
 * that counted ring 3's time apart gave ring 3 a thousandth.  Three quarters of
 * what the thread is charged in each second must go to the half it was spent
 * in: a few ticks of a hundred may well find it in the other, as TCG's do, and
 * a quarter of them do not.
 */
static void
tt_halves(unsigned arm)
{
	mach_port_t	self = mach_thread_self();
	struct tt_times	t0, t1, t2;
	vm_offset_t	area = tt_pages();
	int64_t		ring3, kernel, user, system;
	unsigned	calls = 0, wrong;
	char		a[24], b[24], c[24], d[24];

	tt_asked++;
	tt_times(self, &t0, NULL);
	(void) tt_run(tt_hz / 1000 * TT_HALF_MS);
	tt_times(self, &t1, NULL);
	if (area != 0)
		calls = tt_in_kernel(area);
	tt_times(self, &t2, NULL);
	if (area != 0)
		(void) vm_deallocate(mach_task_self(), area,
				     TT_PAGES * vm_page_size);
	(void) mach_port_deallocate(mach_task_self(), self);

	ring3 = tt_all(&t0, &t1);
	user = (t1.user - t0.user) * 1000;
	kernel = tt_all(&t1, &t2);
	system = (t2.system - t1.system) * 1000;
	wrong = ring3 <= 0 || user < ring3 / 4 * 3
		|| kernel <= 0 || system < kernel / 4 * 3;
	printf("time_test: [%u] %u ms in ring 3, charged %s ms, %s of it as "
	       "user; %u ms of vm_protect() of %u pages x%u, charged %s ms, %s "
	       "of it as system%s%s (#788)\n", arm, TT_HALF_MS,
	       tt_ms3(a, sizeof a, ring3), tt_ms3(b, sizeof b, user),
	       TT_HALF_MS, TT_PAGES, calls,
	       tt_ms3(c, sizeof c, kernel), tt_ms3(d, sizeof d, system),
	       wrong ? " -- WRONG, not the half it was in" : "",
	       calls == 0 ? " -- WRONG, a call failed" : "");
	if (tt_all_read(arm) && !wrong && calls != 0)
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
 * that never ran.  It must be charged what it saw itself run, and no more than
 * the time it did not ask to sleep, a nap lasting no less than it was asked
 * for; and timesharing must see it, in its usage and in its priority.
 */
#define	TT_CHEAT_TICKS	300

static void
tt_cheat(unsigned arm)
{
	mach_port_t		self = mach_thread_self();
	policy_timeshare_info_data_t	p;
	mach_msg_type_number_t	n = POLICY_TIMESHARE_INFO_COUNT;
	uint64_t		period = tt_hz / tt_tick_hz, tick, now;
	uint64_t		turn, seen = 0, gone;
	struct tt_times		t0, t1;
	struct timespec		nap = { 0, 160000000L / (long) tt_tick_hz };
	int64_t			all, awake;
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
	gone = tt_tsc();
	for (i = 0; i < TT_CHEAT_TICKS; i++) {
		now = tt_tsc() - tick;
		turn = now / period;
		now %= period;
		if (now < period * 9 / 10)
			seen += tt_run(period * 9 / 10 - now);
		met += (tt_tsc() - tick) / period != turn;
		(void) nanosleep(&nap, NULL);
	}
	gone = tt_tsc() - gone;
	tt_times(self, &t1, &usage);
	if (thread_info(self, THREAD_SCHED_TIMESHARE_INFO, (thread_info_t) &p,
			&n) != KERN_SUCCESS)
		p.base_priority = p.cur_priority = -1;
	(void) mach_port_deallocate(mach_task_self(), self);

	all = tt_all(&t0, &t1);
	awake = tt_ns(gone) - (int64_t) TT_CHEAT_TICKS * nap.tv_nsec;
	less = all < tt_ns(seen) - 2000;
	more = all > awake + awake / 100;
	/* Aged by 5/8 a second, three seconds in: under half what it ran. */
	unseen = usage < (int) (seen * 1000 / gone) / 4
		 || p.cur_priority <= p.base_priority;
	printf("time_test: [%u] asleep at %u ticks of %u: ran %s ms of %s, "
	       "charged %s%s; its usage %d of 1000, its priority %d "
	       "from %d%s (#788)\n", arm, TT_CHEAT_TICKS - met, TT_CHEAT_TICKS,
	       tt_ms3(a, sizeof a, tt_ns(seen)), tt_ms3(b, sizeof b, tt_ns(gone)),
	       tt_ms3(c, sizeof c, all),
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
 * tt_busy() goes in and out of the kernel as fast as it can, runs in ring 3,
 * gives its processor up and sleeps, and for a second another thread reads its
 * times as fast as it can.  Every tick changes how the kernel divides them,
 * back as well as forward, and every sleep stops an account that a reading may
 * have found running: neither half may be told less than the reading before
 * told it.
 *
 * And the two together grow by no more than the time that passed, from the
 * first reading to the last.  From one to the next they may: a reading that
 * comes between the processor's reading its clock and its writing the account
 * is short by that moment, and the one after it is not.  However many readings
 * fall there, what those steps are too long by comes to no more than the time
 * the processor spent there: some nanoseconds a switch, or what a hypervisor
 * keeps it there for.  TT_OVER of the whole is let pass; a kernel that charged
 * a tick to whoever ran, 10 ms at a time, was over by all of it.
 */
#define	TT_READ_MS	1000
#define	TT_OVER		100		/* one part in a hundred */

static volatile int	tt_stop;
static volatile mach_port_t	tt_busy_port;

static void *
tt_busy(void *arg)
{
	struct timespec	nap = { 0, 20000 };
	unsigned	i;

	tt_busy_port = mach_thread_self();
	while (!tt_stop) {
		for (i = 0; i < 200; i++)
			(void) swtch();
		(void) tt_run(tt_hz / 50000);	/* 20 us */
		(void) nanosleep(&nap, NULL);
	}
	return arg;
}

static void
tt_read_running(unsigned arm)
{
	struct tt_times	first, was, is;
	pthread_t	th;
	uint64_t	start, before, c0, c1;
	int64_t		grew, passed, most = 0, over = 0;
	unsigned	i, back = 0, steps = 0, wrong;
	char		a[24], b[24], c[24], d[24], e[24];

	tt_asked++;
	if (pthread_create(&th, NULL, tt_busy, NULL) != 0) {
		printf("time_test: [%u] WRONG -- no thread to read\n", arm);
		return;
	}
	while (tt_busy_port == MACH_PORT_NULL)
		(void) nanosleep(&(struct timespec) { 0, 1000000 }, NULL);
	start = before = c1 = tt_tsc();
	tt_times(tt_busy_port, &first, NULL);
	was = first;
	for (i = 0; c1 - start < tt_hz / 1000 * TT_READ_MS; i++) {
		c0 = tt_tsc();
		tt_times(tt_busy_port, &is, NULL);
		c1 = tt_tsc();
		grew = tt_all(&was, &is);
		passed = tt_ns(c1 - before) + 2000;
		if (is.user < was.user || is.system < was.system)
			back++;
		if (grew > passed) {
			steps++;
			over += grew - passed;
			if (grew - passed > most)
				most = grew - passed;
		}
		was = is;
		before = c0;
		if (i % 100 == 0)	/* one processor: the other's turn */
			(void) swtch();
	}
	tt_stop = 1;
	(void) pthread_join(th, NULL);
	(void) mach_port_deallocate(mach_task_self(), tt_busy_port);

	grew = tt_all(&first, &was);
	passed = tt_ns(c1 - start);
	wrong = back != 0 || over > passed / TT_OVER || grew > passed + 2000;
	printf("time_test: [%u] a running thread read %u times in %s ms: %u went "
	       "back, %u steps longer than their time, by %s ms at most and %s "
	       "in all; charged %s ms as user, %s as system%s (#788)\n", arm, i,
	       tt_ms3(a, sizeof a, passed), back, steps, tt_ms3(b, sizeof b, most),
	       tt_ms3(e, sizeof e, over),
	       tt_ms3(c, sizeof c, (was.user - first.user) * 1000),
	       tt_ms3(d, sizeof d, (was.system - first.system) * 1000),
	       !wrong ? "" : back != 0 ? " -- WRONG, less than it said before"
	       : " -- WRONG, more than the time that passed");
	if (tt_all_read(arm) && !wrong)
		tt_passed++;
}

/*
 * [14] A second in the kernel, after ticks that found the thread in ring 3 and
 * hardly running.
 *
 * The thread is a new one, so that nothing else is in its account.  It sleeps,
 * and wakes TT_MET_US before its processor's tick to run in ring 3 until the
 * tick has come: each of TT_MET ticks finds it there, and it has run that long
 * since the one before.  Then it spends a second in vm_protect(), as [11] does,
 * and three quarters of what that is charged must be the kernel's.  They are
 * where a tick is worth what the thread ran since the last.  Where every tick
 * was worth the same, the TT_MET outnumbered the hundred of that second, and
 * half of it was told as ring 3's.
 *
 * Each processor's tick has its own place, and a thread that wakes may do it on
 * another processor than it slept on.  So the place is looked for again there,
 * and after TT_MISSED rounds in which nothing came at it: a tick a whole period
 * late moves the ones after it.  Looking for it is twenty periods in ring 3.
 */
#define	TT_MET		150
#define	TT_MET_US	500
#define	TT_MISSED	5
#define	TT_LOOKED	8

struct tt_met {
	vm_offset_t	area;		/* the pages of its calls */
	unsigned	met;		/* the ticks that found it */
	unsigned	looked;		/* times it looked for their place */
	unsigned	calls;		/* and the calls after them */
	struct tt_times	t[2];		/* its times before those, and after */
};

/* This processor, by the id its APIC came up with: CPUID.01H:EBX[31:24]. */
static unsigned
tt_processor(void)
{
	unsigned	a = 1, b, c = 0, d;

	__asm__ volatile("cpuid" : "+a" (a), "=b" (b), "+c" (c), "=d" (d));
	return b >> 24;
}

/* tt_run(), and whether something came between two of its readings. */
static int
tt_run_met(uint64_t want)
{
	uint64_t	start, last, now;
	int		met = 0;

	start = last = __builtin_ia32_rdtsc();
	do {
		now = __builtin_ia32_rdtsc();
		met |= now - last > tt_gap;
		last = now;
	} while (now - start < want);
	return met;
}

static void *
tt_met_by_ticks(void *arg)
{
	struct tt_met	*m = arg;
	mach_port_t	self = mach_thread_self();
	uint64_t	period = tt_hz / tt_tick_hz, tick = 0, left;
	uint64_t	near = tt_hz / 1000000 * TT_MET_US;
	struct timespec	nap = { 0, 0 };
	unsigned	i, cpu = 0, missed = TT_MISSED;

	for (i = 0; m->met < TT_MET && i < 3 * TT_MET; i++) {
		if (missed == TT_MISSED || tt_processor() != cpu) {
			if (m->looked++ == TT_LOOKED)
				break;
			missed = 0;
			cpu = tt_processor();
			tick = tt_find_tick(period);
		}
		left = period - (tt_tsc() - tick) % period;
		if (left > near) {
			nap.tv_nsec = (long) tt_ns(left - near);
			(void) nanosleep(&nap, NULL);
			left = period - (tt_tsc() - tick) % period;
		}
		missed++;
		if (left > near || tt_processor() != cpu)
			continue;	/* it woke late, or elsewhere */
		if (left > near / 10)
			(void) tt_run(left - near / 10);
		if (tt_run_met(near / 5)) {
			m->met++;
			missed = 0;
		}
	}
	tt_times(self, &m->t[0], NULL);
	m->calls = tt_in_kernel(m->area);
	tt_times(self, &m->t[1], NULL);
	(void) mach_port_deallocate(mach_task_self(), self);
	return arg;
}

static void
tt_hardly_running(unsigned arm)
{
	struct tt_met	m;
	pthread_t	th;
	int64_t		kernel, system;
	unsigned	wrong;
	char		a[24], b[24], c[24];

	memset(&m, 0, sizeof m);
	m.area = tt_pages();
	if (m.area == 0
	    || pthread_create(&th, NULL, tt_met_by_ticks, &m) != 0) {
		tt_asked++;
		printf("time_test: [%u] WRONG -- no pages, or no thread for "
		       "the ticks to find (#788)\n", arm);
		return;
	}
	(void) pthread_join(th, NULL);
	(void) vm_deallocate(mach_task_self(), m.area, TT_PAGES * vm_page_size);
	if (m.met < TT_MET / 3 * 2) {
		printf("time_test: [%u] found by ticks while it hardly runs: NOT "
		       "ASKED -- %u ticks of %u found it, their place looked "
		       "for %u times (#788)\n", arm, m.met, TT_MET, m.looked);
		return;
	}

	tt_asked++;
	kernel = tt_all(&m.t[0], &m.t[1]);
	system = (m.t[1].system - m.t[0].system) * 1000;
	wrong = kernel <= 0 || system < kernel / 4 * 3;
	printf("time_test: [%u] found in ring 3 by %u ticks, their place looked "
	       "for x%u, in the %s ms it ran, then %u ms of vm_protect() x%u, "
	       "charged %s ms, %s of it as system%s%s (#788)\n", arm, m.met,
	       m.looked,
	       tt_ms3(a, sizeof a, (m.t[0].user + m.t[0].system) * 1000),
	       TT_HALF_MS, m.calls, tt_ms3(b, sizeof b, kernel),
	       tt_ms3(c, sizeof c, system),
	       wrong ? " -- WRONG, not the half it was in" : "",
	       m.calls == 0 ? " -- WRONG, a call failed" : "");
	if (tt_all_read(arm) && !wrong && m.calls != 0)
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
		printf("time_test: [10] to [14]: NOT ASKED -- the kernel gives "
		       "no TSC rate and tick rate to time them by (#788)\n");
	} else {
		tt_find_gap();
		tt_charged(10);
		tt_halves(11);
		tt_cheat(12);
		tt_read_running(13);
		tt_hardly_running(14);
	}

	printf("time_test: %u of %u arms passed%s\n", tt_passed, tt_asked,
	       tt_passed == tt_asked ? "" : " -- WRONG");
	return tt_passed == tt_asked ? 0 : 1;
}
