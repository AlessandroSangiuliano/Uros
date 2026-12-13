/*
 * Copyright (c) 2026 Alessandro Sangiuliano <alex22_7@hotmail.com>
 *
 * Permission is hereby granted, free of charge, to any person obtaining
 * a copy of this software and associated documentation files (the
 * "Software"), to deal in the Software without restriction, including
 * without limitation the rights to use, copy, modify, merge, publish,
 * distribute, sublicense, and/or sell copies of the Software, and to
 * permit persons to whom the Software is furnished to do so, subject to
 * the following conditions:
 *
 * The above copyright notice and this permission notice shall be
 * included in all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,
 * EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
 * MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.
 * IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY
 * CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT,
 * TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE
 * SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
 */

/*
 * The clock devices this machine offers.
 *
 * ⚠️ This is the *device* interface -- clock_list[], the thing a task reaches
 * through host_get_clock_service() and clock_get_time().  It is not the
 * timebase: x86_64/time/ has had the PIT, the TSC and the local APIC timer
 * since #459, and they are what makes the scheduler tick.  What was missing
 * was the port a task can name.
 *
 * 🔥 What its absence cost.  `clock_count' was 0 and the file said so, calling
 * itself "a real gap rather than a decision".  It was right about being a gap
 * and wrong about being small: host_get_clock_service() takes the
 * `clock_id >= clock_count' branch for every id when the count is zero, so it
 * answered KERN_INVALID_ARGUMENT to everyone, always.  libmach's getclock()
 * turns that into a failure, and getclock() is what every absolute deadline in
 * libpthreads is computed from -- so pthread_mutex_timedlock(),
 * pthread_cond_timedwait(), the rwlock timed variants and
 * pthread_timedjoin_np() were all computing deadlines from a struct nobody had
 * written to.  The comment named the gap; nothing named the consumer.
 *
 * 🔑 The failure was invisible because it was not rare.  pthread_test's
 * timed-join arm passed about one boot in seven -- not because the clock
 * sometimes worked, but because the thread being joined had sometimes already
 * exited, and a join that finds its target finished does not consult the
 * deadline.  A defect that is masked by a race looks like a race.
 */

#include <mach/kern_return.h>
#include <mach/clock_types.h>
#include <mach/message.h>
#include <kern/clock.h>
#include <kern/posixtime.h>		/* bbc_gettime, utime_get, utime_set */
#include <kern/time_out.h>		/* tick -- microseconds per tick */
#include <x86_64/time/tsc.h>
#include <x86_64/sync/atomic.h>		/* atomic_cmpxchg64 -- the monotonic clock's floor */
#include <x86_64/time/timebase.h>	/* #318: both clocks read from it */
#include <kern/callout.h>		/* #1025: the alarms */
#include <kern/cpu_number.h>		/* #1025: the asking processor's queue */

/*
 * ⚠️ <sys/time.h> is deliberately not included, although it is where the rest
 * of the kernel gets the wall clock.  That header carries a BSD compatibility
 * macro, `#define tv_sec seconds', and this file's whole job is to fill in
 * tvalspec_t -- whose fields are named tv_sec and tv_nsec.  Including it
 * rewrites every one of those into a member tvalspec does not have, and the
 * compiler then reports the *rewritten* name, so the error names a field the
 * source never contains.  kern/posixtime.h reaches the same clock without the
 * macro.
 */

/*
 * ── REALTIME_CLOCK ────────────────────────────────────────────────────────
 *
 * The time of day, read from the timebase (#318, x86_64/time/timebase.c):
 * the monotonic time plus an offset, from one pair, seeded from the
 * battery-backed clock by utime_init() and moved by utime_set() and adjtime()
 * through kern/posixtime.c's hooks (<machine_timebase.h>).  `time', the kept
 * time, is set from the same timebase at every tick, so the two agree.
 *
 * ⚠️ This differs from i386 on purpose.  There, REALTIME_CLOCK is time since
 * boot with a sub-tick interpolation read from the 8254 or the TSC; the zero
 * is the moment the machine started and getclock()'s own comment settles for
 * guaranteeing only that differences are elapsed time.  Here it is time of
 * day, which is what a caller asking for TIMEOFDAY means, and it satisfies the
 * difference guarantee as well.
 */

/*
 * ⚠️ Named for what they do, not for the slot they fill.
 *
 * i386 calls these rtc_config/rtc_init/rtc_gettime, and `rtc_gettime' there
 * is a GLOBAL with a meaning kern/posixtime.c depends on: time since boot,
 * used to interpolate inside a tick.  This machine's REALTIME_CLOCK is time
 * of day.  Reusing the name for a different quantity is how a caller ends up
 * adding an interval to an absolute -- so these stay static, and stay called
 * what they are.  Only the ops tables are exported, because conf.c names
 * those and every architecture spells them the same way.
 */

static int
wall_config(void)
{
	/*
	 * Always present: it is a reading of a variable this kernel keeps, not
	 * an access to a device that may be absent.
	 */
	return (1);
}

static int
wall_init(void)
{
	return (0);
}

/*
 * #318: what no clock may give out -- a reading below one already given, on
 * any processor.  Both clocks are read from the timebase, whose pair is one
 * value under its sequence; a processor whose counter is a little behind the
 * one that gave the last reading would still read a little less, and this is
 * the floor that keeps it from showing: every reading of the monotonic time is
 * compared with the largest given so far, and a smaller one is answered with
 * that.  The time of day moves with it by the same amount, from the same pair,
 * so that it never steps back either but where it is set.
 */
static volatile uint64_t	mono_given;	/* the largest reading given out */

/* A reading of the monotonic time, through the floor: `m' or the largest. */
static uint64_t
mono_floor(uint64_t m)
{
	uint64_t	given, seen;

	given = mono_given;
	while (m > given) {
		seen = atomic_cmpxchg64(&mono_given, given, m);
		if (seen == given)
			return m;
		given = seen;
	}
	return given;
}

static void
clocks_read(uint64_t *mono, uint64_t *real)
{
	uint64_t	m, r, f;

	timebase_both_ns(&m, &r);
	f = mono_floor(m);
	*mono = f;
	*real = r + (f - m);
}

/*
 * #1025: the monotonic time through the floor, for the callout queues'
 * clock (clock_event.c's machine_callout_now()).  A deadline is a time on
 * the clock a program reads, so the queues read that clock.  On the timebase
 * alone, a processor whose counter is a little behind the one that gave the
 * last reading takes a deadline from now a little early, and one a little
 * ahead runs a callout while the clocks still read before its deadline: the
 * wait it ends is short by the skew, as musl_test [25]'s sleeps of 10 ms were
 * over 923-widen-tsc-skew (9.52 ms under TCG and 9.61 under KVM on OMEGA,
 * 13/12).  Read through the floor, a deadline from now is past every reading
 * given out, and a callout runs only once the floor itself has reached its
 * deadline, so every reading after its wakeup is at or past it.  0 before the
 * timebase starts, as timebase_mono_ns() answers.
 */
uint64_t
urmach_monotonic_ns(void)
{
	return mono_floor(timebase_mono_ns());
}

static kern_return_t
wall_gettime(tvalspec_t *cur_time)
{
	time_value_t	now;
	uint64_t	mono, real;

	/*
	 * #318: the time of day from the timebase, the monotonic time plus the
	 * offset of the same pair -- no anchor stamped by the tick, so no
	 * reading pairs a new anchor with the old time, and no delta that
	 * wraps.  Before the timebase starts, or on a machine whose calibration
	 * found no rate, `time' at the tick's resolution.
	 */
	if (timebase_ready()) {
		clocks_read(&mono, &real);
		cur_time->tv_sec  = (unsigned int) (real / NSEC_PER_SEC);
		cur_time->tv_nsec = (clock_res_t) (real % NSEC_PER_SEC);
		return (KERN_SUCCESS);
	}
	utime_get(&now);
	cur_time->tv_sec  = (unsigned int) now.seconds;
	cur_time->tv_nsec = (clock_res_t) now.microseconds * NSEC_PER_USEC;
	return (KERN_SUCCESS);
}

static kern_return_t
wall_settime(tvalspec_t *new_time)
{
	time_value_t	set;

	/*
	 * kern/clock.c has already rejected a tvalspec that is out of range
	 * and flushed the outstanding alarms; what is left is the write, and
	 * utime_set() is where the master-processor binding that write needs
	 * lives.  This is the same operation host_set_time() performs -- the
	 * difference is only which door the caller came through.
	 */
	set.seconds	 = (integer_t) new_time->tv_sec;
	set.microseconds = (integer_t) (new_time->tv_nsec / NSEC_PER_USEC);

	utime_set(set);
	return (KERN_SUCCESS);
}

static kern_return_t
wall_getattr(
	clock_flavor_t		flavor,
	clock_attr_t		attr,		/* OUT */
	mach_msg_type_number_t	*count)		/* IN/OUT */
{
	if (*count != 1)
		return (KERN_FAILURE);

	switch (flavor) {

	case CLOCK_GET_TIME_RES:
		/*
		 * 🔑 THE ANSWER CHANGED WHEN THE CLOCK DID, AND THAT IS PART OF
		 * THE CHANGE, NOT A FOLLOW-UP.
		 *
		 * This used to answer `tick' -- ten milliseconds -- and that was
		 * the truth while wall_gettime() returned a variable the tick
		 * advanced.  With the sub-tick interpolation above, two readings
		 * a microsecond apart are distinguishable, so continuing to
		 * report the tick would understate the clock by four orders of
		 * magnitude to every caller that asks before deciding whether
		 * this clock can measure what it wants.
		 *
		 * #318: one count of the timebase's source, in nanoseconds
		 * rounded up, now that the clock is the timebase's line through
		 * it: a nanosecond on a TSC of a gigahertz and more, whose counts
		 * a 32.32 fraction turns into nanoseconds; 10 ns on qemu's
		 * 100 MHz HPET and 70 on a 14.318 MHz one; the tick on the tick.
		 * (The interpolation before it divided by counts per microsecond,
		 * and said a microsecond.)
		 *
		 * ⚠️ The tick before the timebase starts, because then the clock
		 * is `time' and the tick really is the resolution.
		 */
		*attr = timebase_ready() ? (int) timebase_resolution_ns()
					 : (int) (tick * NSEC_PER_USEC);
		break;

	default:
		return (KERN_INVALID_VALUE);
	}

	*count = 1;
	return (KERN_SUCCESS);
}

/*
 * ⚠️ Three slots are empty, and each is empty for its own reason rather than
 * for the general one.  kern/clock.c tests all three for null before calling
 * them and turns the null into a refusal, so an empty slot is this machine
 * saying it does not offer that operation -- which is a true statement, and
 * not the same thing as a function that returns KERN_SUCCESS having done
 * nothing.
 *
 *   c_setattr  would change the resolution of the tick.  On i386 that is real
 *              -- rtc_setattr reprograms the 8254 divisor.  Here the tick
 *              rate is chosen by x86_64/time/clock_event.c, which the
 *              scheduler is running on; a device that appeared to change it
 *              would either lie or reach across into the scheduler's timer.
 *
 *   c_maptime  needs a device with a d_mmap routine -- i386 names one,
 *              "rtclock", in its dev_name_list.  This machine's list has the
 *              console and nothing else.  The page itself already exists
 *              (kern/posixtime.c allocates and maintains it), so what is
 *              missing is the device entry, not the mechanism.
 *
 *   c_setalrm  was empty until #1025, for want of a one-shot timer that
 *              was not the one the scheduler had claimed: the callout
 *              queues multiplex it now, and wall_setalrm() is below.
 */
static void	wall_setalrm(tvalspec_t *alarm_time);

struct clock_ops rtc_ops = {
	wall_config,	wall_init,	wall_gettime,	wall_settime,
	wall_getattr,	0,		0,		wall_setalrm,
};

/*
 * ── BATTERY_CLOCK ─────────────────────────────────────────────────────────
 *
 * The CMOS clock itself, read by bbc_gettime() in x86_64/time/rtc.c.  Offered
 * separately from REALTIME_CLOCK because they answer different questions: this
 * one is what the machine believes when it is switched on, and it keeps its
 * answer across a reboot.
 */

static int
bbclk_config(void)
{
	tvalspec_t	probe;

	/*
	 * Ask the hardware once.  bbc_gettime() refuses when it cannot get two
	 * matching readings or when the date it assembles is implausible, and
	 * a clock that cannot be read at configure time is a clock this machine
	 * does not have -- kern/clock.c clears cl_ops on a zero here, so the
	 * device disappears instead of being present and wrong.
	 */
	return (bbc_gettime(&probe) == KERN_SUCCESS);
}

static int
bbclk_init(void)
{
	return (0);
}

static kern_return_t
bbclk_getattr(
	clock_flavor_t		flavor,
	clock_attr_t		attr,		/* OUT */
	mach_msg_type_number_t	*count)		/* IN/OUT */
{
	if (*count != 1)
		return (KERN_FAILURE);

	switch (flavor) {

	case CLOCK_GET_TIME_RES:
		/* One second: the CMOS clock has no sub-second field. */
		*attr = NSEC_PER_SEC;
		break;

	default:
		return (KERN_INVALID_VALUE);
	}

	*count = 1;
	return (KERN_SUCCESS);
}

/*
 * ⚠️ No c_settime: x86_64/time/rtc.c says why there is no bbc_settime() to put
 * here.  Writing the hardware clock is a policy decision about who owns the
 * machine's idea of time, and this file is not where that is taken.
 */
struct clock_ops bbc_ops = {
	bbclk_config,	bbclk_init,	bbc_gettime,	0,
	bbclk_getattr,	0,		0,		0,
};

/*
 * ── URMACH_MONOTONIC_CLOCK (#923) ─────────────────────────────────────────
 *
 * Time since boot, which nothing sets and which never goes back: what POSIX's
 * CLOCK_MONOTONIC asks for, and what neither clock above is.  REALTIME_CLOCK
 * can be set, and its interpolation can come out below an earlier reading by
 * up to a tick; BATTERY_CLOCK counts whole seconds and is slow to read.
 *
 * #318: read from the timebase (x86_64/time/timebase.c): time since its start,
 * a line through the TSC whose pair changes only with the rate or the source,
 * and the floor above, so that no processor is given a reading below one
 * already given on another.  The clock pauses then, and never goes back.
 * Before the timebase starts, or on a machine whose calibration found no rate,
 * the master's tick counts it, a tick at a time, as it did.
 *
 * It has no c_settime: a monotonic clock that could be set would be
 * REALTIME_CLOCK again.
 */
static volatile uint64_t	mono_ticked;	/* the tick's count, as a fallback */

/*
 * The tick's half, on the master processor: the count a machine without a
 * timebase reads.  One writer, and a reader of a 64-bit aligned word sees it
 * whole.
 */
void
urmach_monotonic_tick(void)
{
	mono_ticked += (uint64_t) tick * NSEC_PER_USEC;
}

static int
mono_config(void)
{
	return (1);		/* a reading of variables this kernel keeps */
}

static int
mono_init(void)
{
	return (0);
}

static kern_return_t
mono_gettime(tvalspec_t *cur_time)
{
	uint64_t	ns, real;

	if (timebase_ready())
		clocks_read(&ns, &real);
	else
		ns = mono_ticked;

	cur_time->tv_sec  = (unsigned int) (ns / NSEC_PER_SEC);
	cur_time->tv_nsec = (clock_res_t) (ns % NSEC_PER_SEC);
	return (KERN_SUCCESS);
}

static kern_return_t
mono_getattr(
	clock_flavor_t		flavor,
	clock_attr_t		attr,		/* OUT */
	mach_msg_type_number_t	*count)		/* IN/OUT */
{
	if (*count != 1)
		return (KERN_FAILURE);

	switch (flavor) {

	case CLOCK_GET_TIME_RES:
		/* The wall clock's ruler, for the same reason (wall_getattr). */
		*attr = timebase_on_tsc() ? 1 : (int) (tick * NSEC_PER_USEC);
		break;

	default:
		return (KERN_INVALID_VALUE);
	}

	*count = 1;
	return (KERN_SUCCESS);
}

/*
 * ── The alarms (#1025) ───────────────────────────────────────────────────
 *
 * kern/clock.c keeps each clock's alarms sorted and asks the clock, through
 * c_setalrm, for one interrupt at the earliest; clock_alarm_intr() then wakes
 * the alarms that are due and asks again for the next.  Here that interrupt is
 * a callout on the queue of the processor that asked, at the alarm's time
 * turned into a deadline on the timebase, run in the clock's interrupt: what
 * clock_alarm_intr() does is wake threads, a sleeper or the alarm thread.  No
 * precision: clock_sleep() asks for a time, and gets it.
 *
 * The wall clock's alarm is a time of day, and its deadline is taken from the
 * offset between the two clocks when it is asked.  A time of day set or slewed
 * after that moves the alarm's time and not its deadline, and
 * clock_alarm_intr() reads the time of day when it runs and wakes only what is
 * due by it: an alarm the deadline reached early is asked for again, from the
 * new offset, and one it reached late is woken late by what the setting moved.
 * Before the timebase starts there is no offset, and the alarm is looked at
 * again a tick later until it is due.
 */
static struct callout	wall_alarm;
static struct callout	mono_alarm;

static void
alarm_arm(struct callout *c, callout_func_t *fire, int ready, uint64_t deadline)
{
	if (ready)
		(void) callout_reset_on(c, deadline, 0, fire, (void *) 0,
					cpu_number(), C_ABSOLUTE | C_DIRECT_EXEC);
	else
		(void) callout_reset_on(c, (uint64_t) tick * 1000, 0, fire,
					(void *) 0, cpu_number(), C_DIRECT_EXEC);
}

static void
wall_alarm_fire(void *arg)
{
	tvalspec_t	now;

	(void) arg;
	(void) wall_gettime(&now);
	clock_alarm_intr(REALTIME_CLOCK, &now);
}

static void
wall_setalrm(tvalspec_t *alarm_time)
{
	uint64_t	mono = 0, real = 0, at;

	if (timebase_ready())
		clocks_read(&mono, &real);
	at = (uint64_t) alarm_time->tv_sec * NSEC_PER_SEC
	   + (unsigned int) alarm_time->tv_nsec;
	alarm_arm(&wall_alarm, wall_alarm_fire, timebase_ready(),
		  at > real ? mono + (at - real) : mono);
}

static void
mono_alarm_fire(void *arg)
{
	tvalspec_t	now;

	(void) arg;
	(void) mono_gettime(&now);
	clock_alarm_intr(URMACH_MONOTONIC_CLOCK, &now);
}

static void
mono_setalrm(tvalspec_t *alarm_time)
{
	alarm_arm(&mono_alarm, mono_alarm_fire, timebase_ready(),
		  (uint64_t) alarm_time->tv_sec * NSEC_PER_SEC
		  + (unsigned int) alarm_time->tv_nsec);
}

struct clock_ops urmach_mono_ops = {
	mono_config,	mono_init,	mono_gettime,	0,
	mono_getattr,	0,		0,		mono_setalrm,
};
