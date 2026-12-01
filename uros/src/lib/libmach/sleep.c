/*
 * Copyright 1991-1998 by Open Software Foundation, Inc. 
 *              All Rights Reserved 
 *  
 * Permission to use, copy, modify, and distribute this software and 
 * its documentation for any purpose and without fee is hereby granted, 
 * provided that the above copyright notice appears in all copies and 
 * that both the copyright notice and this permission notice appear in 
 * supporting documentation. 
 *  
 * OSF DISCLAIMS ALL WARRANTIES WITH REGARD TO THIS SOFTWARE 
 * INCLUDING ALL IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS 
 * FOR A PARTICULAR PURPOSE. 
 *  
 * IN NO EVENT SHALL OSF BE LIABLE FOR ANY SPECIAL, INDIRECT, OR 
 * CONSEQUENTIAL DAMAGES OR ANY DAMAGES WHATSOEVER RESULTING FROM 
 * LOSS OF USE, DATA OR PROFITS, WHETHER IN ACTION OF CONTRACT, 
 * NEGLIGENCE, OR OTHER TORTIOUS ACTION, ARISING OUT OF OR IN CONNECTION 
 * WITH THE USE OR PERFORMANCE OF THIS SOFTWARE. 
 */
/*
 * MkLinux
 */
#include <sa_mach.h>
#include <mach/clock.h>
#include <mach/clock_types.h>
#include <mach/mach_traps.h>

/*
 * #1013: usleep() and sleep() wait by a receive with a timeout on a port of
 * the call's own, and wait again until the time asked has passed by the
 * monotonic clock.
 *
 * They slept by clock_sleep() on the realtime clock and dropped its answer.
 * x86-64's realtime clock has no alarm -- clock_dev.c's rtc_ops leaves
 * c_setalrm unset, an alarm needing a one-shot timer the scheduler has not
 * claimed -- so clock_sleep() was refused at once, and every usleep() and
 * sleep() on x86-64 returned without waiting: proc_server's 0.8 s for tasks
 * to end after SIGTERM at shutdown, and printf's quarter second before the
 * rest of a line the console took only part of.  A timed wait needs no alarm,
 * on either target.  Nobody can send to the port, so the receive ends when
 * its timeout does; libposix-uros's nanosleep() sleeps the same way
 * (posix_time.c).  An abort of the thread ends it early only where the clock
 * can say what is left: there it is asked with MACH_RCV_INTERRUPT and made
 * again for the rest.  Without it libmach's mach_msg() makes the receive
 * again for its whole timeout, which is longer, never shorter.  Not thread_switch's
 * SWITCH_OPTION_WAIT: its trap is libpthreads', which a program of libmach's
 * need not link -- name_server does not.
 *
 * ⚠️ What is said of a refusal goes through mach_print, the console that
 * needs no port: printf sleeps here when its console is slow, and must not
 * be called from what it calls.
 */

/*
 * The clock the wait is measured by: time since boot.  x86-64's is
 * URMACH_MONOTONIC_CLOCK, which never goes back, its realtime clock being the
 * time of day; i386's realtime clock is time since boot, and libposix-uros's
 * clock_gettime() reads it for CLOCK_MONOTONIC (#923).  ⚠️ i386's can be set
 * (rtclock.c's rtc_settime()): set back, the wait is measured again from then
 * for what was left; set forward, it ends early, which nothing here can see.
 */
#if defined(__x86_64__)
#define	SLEEP_CLOCK	URMACH_MONOTONIC_CLOCK
#else
#define	SLEEP_CLOCK	REALTIME_CLOCK
#endif

static mach_port_t sleep_clock = MACH_PORT_NULL;

/*
 * The monotonic clock in microseconds, into *us; 0 when it answers, -1 when
 * it cannot be asked.  The clock's port is asked for once and kept: two
 * threads that ask at once keep the first, and the second gives its right
 * back.
 */
static int
sleep_now_us(unsigned long long *us)
{
	mach_port_t	port = sleep_clock;
	mach_port_t	host;
	kern_return_t	kr;
	tvalspec_t	now;

	if (port == MACH_PORT_NULL) {
		/*
		 * mach_host_self() hands a reference to the host port each
		 * time, given back here: where the clock is refused, every
		 * sleep asks again (libposix-uros's posix_time.c does so).
		 */
		host = mach_host_self();
		kr = host_get_clock_service(host, SLEEP_CLOCK, &port);
		(void)mach_port_deallocate(mach_task_self(), host);
		if (kr != KERN_SUCCESS)
			return -1;
		if (!__sync_bool_compare_and_swap(&sleep_clock,
						  MACH_PORT_NULL, port)) {
			(void)mach_port_deallocate(mach_task_self(), port);
			port = sleep_clock;
		}
	}
	if (clock_get_time(port, &now) != KERN_SUCCESS)
		return -1;
	*us = (unsigned long long)now.tv_sec * 1000000ULL +
	      (unsigned long long)now.tv_nsec / 1000ULL;
	return 0;
}

/* What is said of a refusal: the call that refused, and its code, in hex. */
static void
sleep_say(const char *what, kern_return_t kr)
{
	static int	said;
	char		line[160];
	const char	*a = "libmach: usleep() and sleep() do not wait, ";
	const char	*b = " refused, 0x";
	const char	*c = " (#1013)\n";
	char		*p = line;
	int		shift;

	if (said)
		return;
	said = 1;
	while (*a != '\0')
		*p++ = *a++;
	while (*what != '\0')
		*p++ = *what++;
	while (*b != '\0')
		*p++ = *b++;
	for (shift = 28; shift >= 0; shift -= 4)
		*p++ = "0123456789abcdef"[((unsigned int)kr >> shift) & 0xf];
	while (*c != '\0')
		*p++ = *c++;
	*p = '\0';
	mach_print(line);
}

static void
sleep_us(unsigned long long us)
{
	unsigned long long	start = 0, now = 0, left, ms;
	int			clocked;
	mach_port_t		port = MACH_PORT_NULL;
	mach_msg_header_t	hdr;
	kern_return_t		kr;

	kr = mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE,
				&port);
	if (kr != KERN_SUCCESS) {
		sleep_say("a port to wait on was", kr);
		return;
	}
	clocked = sleep_now_us(&start) == 0;
	for (left = us; left > 0; left = us - (now - start)) {
		/* Whole milliseconds, a remainder rounded up: never less. */
		ms = (left + 999ULL) / 1000ULL;
		if (ms > 0x7fffffffULL)
			ms = 0x7fffffffULL;
		kr = mach_msg(&hdr, MACH_RCV_MSG | MACH_RCV_TIMEOUT |
			      (clocked ? MACH_RCV_INTERRUPT : 0), 0,
			      sizeof (hdr), port, (mach_msg_timeout_t)ms,
			      MACH_PORT_NULL);
		if (kr != MACH_RCV_TIMED_OUT && kr != MACH_RCV_INTERRUPTED) {
			sleep_say("the receive it waits in was", kr);
			break;
		}
		/*
		 * Without the clock, the one wait, the whole of it.  With it,
		 * a wait an abort cut short is made again for what is left.
		 */
		if (!clocked || sleep_now_us(&now) != 0)
			break;
		if (now < start) {
			/* i386's clock set back: measured again from now. */
			start = now;
			us = left;
		}
		if (now - start >= us)
			break;
	}
	(void)mach_port_destroy(mach_task_self(), port);
}

void
sleep(int seconds)
{
	if (seconds > 0)
		sleep_us((unsigned long long)seconds * 1000000ULL);
}

void
usleep(int useconds)
{
	if (useconds > 0)
		sleep_us((unsigned long long)useconds);
}
