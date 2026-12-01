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

#if defined(__has_include)
#  if __has_include(<sys/timers.h>)
#    include <sys/timers.h>
#  else
/* provide minimal fallback types/macros needed when <sys/timers.h> is absent */
struct timespec { long tv_sec; long tv_nsec; };
#    define TIMEOFDAY 0
#  endif
#else
#  include <sys/timers.h>
#endif
#include <errno.h>
#include <mach.h>
#include <mach/clock.h>
#include <mach/mach_traps.h>

static mach_port_t realtime_clock_port;

/* Return a clock value for the given clock type.  We accept only TIMEOFDAY,
   as this is the only value defined by POSIX.  Currently we return just the
   Mach real-time clock value, but we have no way of knowing what the zero
   time for that clock is.  So all this function guarantees is that the
   difference between invocations corresponds to the elapsed time.  */
int
getclock(int clktype, struct timespec *val)
{
    tvalspec_t now;

    if (clktype != TIMEOFDAY)
	return EINVAL;
    /* ⚠️ Two different failures, two different answers.  Both used to be
       EIO, so a caller that reported "getclock failed" could not say whether
       the clock service was never obtained or a call on it was refused --
       and those have nothing in common but the word failure. */
    if (realtime_clock_port == MACH_PORT_NULL) {
	/* #1013: mach_host_self() hands a reference to the host port each
	   time, and one not given back was kept for good -- at every call,
	   where the clock is refused. */
	mach_port_t host = mach_host_self();
	kern_return_t kr = host_get_clock_service(host, REALTIME_CLOCK,
						  &realtime_clock_port);

	(void)mach_port_deallocate(mach_task_self(), host);
	if (kr != KERN_SUCCESS)
	    return ENXIO;
    }
    if (clock_get_time(realtime_clock_port, &now) != KERN_SUCCESS)
	return EIO;
    val->tv_sec = now.tv_sec;
    val->tv_nsec = now.tv_nsec;
    return 0;
}
