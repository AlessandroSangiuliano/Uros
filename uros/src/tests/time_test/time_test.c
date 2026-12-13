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
 * Alone in a boot of its own, GRUB entry 78's time.conf, so that nothing else
 * runs while it waits and the numbers are the waits' own.
 */

#include <errno.h>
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
	unsigned	i, j, early = 0, failed = 0, late = 0;
	int64_t		asked = (int64_t) ms * 1000000;
	int64_t		prec = prec_den != 0 ? asked / prec_den : 0;
	int64_t		half_tick;
	uint64_t	x;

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
	for (i = 1; i < TT_WAITS; i++) {
		x = tt_c[i];
		for (j = i; j > 0 && tt_c[j - 1] > x; j--)
			tt_c[j] = tt_c[j - 1];
		tt_c[j] = x;
	}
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

	printf("time_test: %u of %u arms passed%s\n", tt_passed, tt_asked,
	       tt_passed == tt_asked ? "" : " -- WRONG");
	return tt_passed == tt_asked ? 0 : 1;
}
