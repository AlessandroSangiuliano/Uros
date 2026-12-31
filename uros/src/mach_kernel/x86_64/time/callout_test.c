/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 *
 * callout_test: six of the callout queues' promises (#1025, #722).
 *
 * [1] A callout put on another processor's queue runs there at its deadline.
 *     This thread, bound to one processor, puts a callout 2 ms ahead on the
 *     queue of another, CT_ROUNDS times, each processor in turn -- each time
 *     once that processor's timer is armed CT_LEAD_NS ahead or more, for its
 *     tick or its queue's next event, or for nothing, its tick stopped and
 *     its queue empty (#1026), so that only the message
 *     machine_callout_new() sends it (IPI_VECTOR_CALLOUT) can bring the
 *     callout in on time: without the message the callout waits for that
 *     interrupt, 4 ms late or more.  Put at any moment, it came in on time
 *     without the message wherever the other's timer happened to fire inside
 *     its 2 ms.  So the median lateness must stay under CT_LATE_NS, each
 *     callout must run on the processor asked, and none may run before its
 *     deadline.  A round whose processor's timer is not armed that far ahead
 *     within CT_WAIT_TICKS is not put, and with fewer than half of them put
 *     the arm is NOT ASKED.  NOT ASKED with one processor, and where the
 *     queues run at the tick (ct_at_the_tick()): there a callout waits for its
 *     processor's tick, message or none.
 *
 * [2] A thread's wait timer makes the thread runnable in the clock's
 *     interrupt.  This thread waits CT_SLEEPS times with a 1 ms timeout, and
 *     thread_timeout() counts its runs by where they were: none may have been
 *     handed to a softclock thread (callout_running_direct()).
 *
 * [3] Where the queues run at the tick, no processor's timer is armed for its
 *     queue, and [2]'s sleeps must take no interrupt of a queue's own.  On a
 *     timebase that counts ticks, a timer armed between two of them comes,
 *     finds nothing due by the time the timebase still reads, the tick before,
 *     and is armed again as far past that, until the next tick.  NOT ASKED
 *     where each processor arms its timer for its queue.
 *
 * [4] A wait from now on a timebase that counts ticks never ends a tick
 *     early.  The timebase reads up to a tick behind the time, and a wait
 *     adds one count of its source to what it asks (callout_when()).  This
 *     thread, bound to the master, sleeps CT_PHASED times for 10 ms, the
 *     i-th begun i/CT_PHASED of a tick after the master counted one, timed
 *     by the TSC: none may end more than half a tick before its time.
 *     Without the count the i-th ends i/CT_PHASED of a tick early, half of
 *     them by more than half a tick; with it, only as early as a tick is
 *     counted late, which TCG on a loaded host made up to 1.5 ms (88d0e738).
 *
 * [5] And the master's queue runs after its tick is counted: [4]'s sleeps
 *     end at the tick that counts past their deadline, and their median
 *     must stay within the time asked and a count of the source.  A queue
 *     run before the count reads the tick before, and every sleep lasts a
 *     tick more.  [4] and [5] NOT ASKED where the timebase counts finer
 *     than the tick, or with no TSC rate to time the sleeps by.
 *
 * [6] The deadline's extremes (#722).  timeout_ticks was 32 bits, wrapped
 *     after 497 days at 100 Hz and fired a timeout across the wrap early; a
 *     deadline is nanoseconds in 64 bits since #1025, and UINT64_MAX is
 *     never.  A callout put at UINT64_MAX must stay on its queue; one put at
 *     a deadline long past must run at once; and one asked for from now for
 *     so long that now and it overflow 64 bits must be put at never by
 *     callout_when()'s clamp, and stay -- without the clamp it wraps to a
 *     deadline already past and runs at once.  So must a thread that asks
 *     urmach_wait_until() for as long, through its own clamp: still waiting
 *     CT_X_MS after it was seen in its wait, and KERN_ABORTED when woken.
 *     Asked on every timebase.
 *
 * [7] A timer that lost its interrupt is found by the backstop's message, on
 *     a processor that never waits (#1061).  This thread, bound to a
 *     processor not the master's, has its timer lose the interrupt it is
 *     armed for just after a tick (clock_event_lose()), and spins with
 *     interrupts on: never at its idle loop, as #1061's master spun on
 *     thread_switch(), and with no tick to preempt it.  The backstop's
 *     interrupt, on the master, must find its deadline a second gone and send
 *     it a message, whose handler finds the loss and arms the timer again,
 *     within CT_LOST_SECS: found by nothing else, and not found, are WRONG.
 *     The loss is the test's, not counted and not said WRONG by the kernel.
 *     NOT ASKED with one processor, with no backstop, on the HPET's
 *     broadcast, with no TSC rate, and where an interrupt of the timer
 *     already waited at each of CT_LOST_TRIES ticks.
 *
 * [8] A timer that lost its interrupt on the boot processor, which waits, is
 *     found by the backstop (#1061), at one processor as at more.  This
 *     thread, bound to the master, sleeps CT_LOST_NAP_NS, and the master, with
 *     nothing to run, stops its tick meanwhile and arms its timer for its
 *     queue alone: that is the interrupt it loses
 *     (clock_event_lose_when_stopped(), #1026).  No interrupt of its timer
 *     will end the wait.  The backstop's must (time/backstop.c), finding the
 *     loss a second on and arming the timer again, the sleep's callout long
 *     due and so run at once, within CT_LOST_SECS.  Armed for that callout's
 *     deadline, and not for now, the interrupt is counted as late as the loss
 *     was long, and that is WRONG too (#1027).  Not found, the sleep
 *     never ends, and neither does callout_test.  Where every processor keeps
 *     its tick the one lost is the tick, just after another, as in [7].  A
 *     sleep that ends on time, the loss not found, is one that some other
 *     thread's run on the master mended, whose tick armed the timer again: it
 *     is asked again, CT_LOST_TRIES times at most.  NOT ASKED as [7] is, but
 *     for one processor; where there is no backstop, its start said WRONG.
 *
 * [9] The backstop, silent, is mended by the master's tick (#1061), or with
 *     that stopped by an interrupt of its queue's (#1026): the RTC's
 *     register C left unread once, as a lost edge leaves IRQ 8 high, or the
 *     8254's channel 0 stopped (backstop_silence()).  Within CT_SILENCE_SECS
 *     the master must have read register C again or started the channel again,
 *     and two of the backstop's interrupts have come after.  The silence is
 *     the test's, not said WRONG.  This thread waits for it on another
 *     processor, the master idle, whose looks are then few (#1026); with one
 *     processor it keeps the master busy, whose tick looks a hundred times a
 *     second.  NOT ASKED where there is no backstop, and where the RTC gives
 *     CT_NOT_SILENT interrupts with register C unread: an I/O APIC that takes
 *     each raise of a line still high as an edge, as QEMU's own does under TCG
 *     and with kernel-irqchip=split, leaves it no silence to make -- and no
 *     edge of its own to lose.
 *
 * Every development boot, after tick_hold, from machine_processors_ready().
 */
#include <stdint.h>
#include <kern/callout.h>
#include <kern/cpu_number.h>
#include <kern/misc_protos.h>		/* printf */
#include <kern/processor.h>
#include <kern/sched_prim.h>
#include <mach/clock_types.h>		/* TIME_RELATIVE: [6] */
#include <kern/thread.h>
#include <kern/time_out.h>		/* timeout_ticks */
#include <mach/machine.h>		/* machine_slot[] */
#include <mach/host_info.h>		/* HOST_TIME_BACKEND_HPET */
#include <machine_time.h>		/* machine_time_info */
#include <cpu/regs.h>			/* cpu_pause */
#include <time/clock_event.h>		/* the tick's period, the queues' interrupts */
#include <time/timebase.h>
#include <time/tsc.h>			/* tsc_hz, rdtsc: [4]'s ruler */
#include <time/callout_test.h>
#include <time/backstop.h>		/* [8], [9] */

#define	CT_ROUNDS	16
#define	CT_AHEAD_NS	2000000ULL	/* the callout's deadline, from now */
#define	CT_LATE_NS	2000000ULL	/* the median's bound: a fifth of a tick */
#define	CT_LEAD_NS	6000000ULL	/* [1]: the other's timer armed this far */
#define	CT_WAIT_TICKS	50		/* a round's wait, half a second */
#define	CT_SLEEPS	8
#define	CT_PHASED	16		/* [4], [5]: sleeps begun at spread phases */
#define	CT_PHASED_NS	10000000ULL	/* each one's 10 ms */
#define	CT_X_MS		50		/* [6]: how long never is looked at */
#define	CT_X_BEGIN	1000		/* [6]: ticks its thread has to begin */
#define	CT_X_FAR	(UINT64_MAX - 1000)	/* [6]: from now, past 64 bits */
#define	CT_LOST_SECS	3		/* [7]: how long the spin waits */
#define	CT_LOST_TRIES	8		/* [7]: ticks to make the loss at */
#define	CT_LOST_DUE_MS	20		/* [7]: a callout due meanwhile */
#define	CT_LOST_NAP_NS	30000000ULL	/* [8]: the sleep on the lost timer */
#define	CT_SILENCE_SECS	5		/* [9]: the backstop's mending */
#define	CT_NOT_SILENT	6		/* [9]: its interrupts, unsilenced */
#define	CT_NS_PER_SEC	1000000000ULL

static struct callout		ct_co;
static volatile int		ct_fired;
static volatile int		ct_ran_on;
static volatile uint64_t	ct_at;
static int			ct_sleep_event;
static struct callout		ct_x[3];	/* [6]: never, long past, far */
static volatile int		ct_x_ran[3];
static volatile uint64_t	ct_x_at[3];
static thread_t volatile	ct_xw_self;	/* [6]: urmach_wait_until()'s */
static volatile int		ct_xw_done;
static volatile kern_return_t	ct_xw_kr;

static void
ct_fire(void *arg)
{
	(void) arg;
	ct_at = machine_callout_now();
	ct_ran_on = cpu_number();
	ct_fired = 1;
}

/*
 * Why the queues run at the tick here, or null where each processor arms its
 * timer for its queue.  At the tick a callout runs at its processor's first
 * tick at or past its deadline: with the HPET's broadcast, whose comparators
 * no processor arms for itself; with no TSC rate, by which a deadline is
 * armed; and on a timebase that counts ticks, which reads a time between two
 * ticks only at the second.  Read from the clock's own facts and not from the
 * kernel's clock_event_queue_at_the_tick(), so that [3] holds the kernel to
 * them.
 */
static const char *
ct_at_the_tick(void)
{
	struct machine_time_info	t;

	machine_time_info(&t);
	if (t.backend == HOST_TIME_BACKEND_HPET)
		return ("the HPET's broadcast, which no processor arms for "
			"itself");
	if (t.tsc_hz == 0)
		return ("no TSC rate to arm a deadline by");
	if (timebase_resolution_ns() >= clock_event_tick_ns())
		return ("a timebase that counts ticks");
	return ((const char *) 0);
}

/* The interrupts the processors' timers gave for their queues alone. */
static uint64_t
ct_queue_interrupts(void)
{
	uint64_t	n = 0;
	unsigned	c;

	for (c = 0; c < NCPUS; c++)
		n += clock_event_callout_interrupts(c);
	return (n);
}

/* The next online processor after `from' that is not `self', or -1. */
static int
ct_other(int from, int self)
{
	int	i, c;

	for (i = 1; i <= NCPUS; i++) {
		c = (from + i) % NCPUS;
		if (c != self && machine_slot[c].is_cpu &&
		    machine_slot[c].running)
			return (c);
	}
	return (-1);
}

/*
 * [1]: whether `cpu''s timer is armed `lead' TSC counts past now or more, or
 * for nothing.  Its count and this processor's are taken as one TSC, as the
 * timebase takes them where it is on the TSC (#318): nanoseconds apart,
 * against milliseconds.
 */
static int
ct_led(int cpu, uint64_t lead)
{
	uint64_t	armed = clock_event_armed_tsc((unsigned) cpu);
	uint64_t	now = rdtsc();

	if (armed == 0)
		return (clock_event_tick_off((unsigned) cpu));
	return (armed > now && armed - now >= lead);
}

/* [1]: true when it was asked; *ok whether it passed. */
static int
ct_remote(int *ok)
{
	uint64_t	late[CT_ROUNDS], x, deadline, lead;
	unsigned	r, i, j, done = 0, early = 0, elsewhere = 0, missing = 0;
	unsigned	unput = 0, stopped = 0;
	int		self, b;
	natural_t	t0;
	const char	*why = ct_at_the_tick();

	if (why != 0) {
		printf("callout_test: [1] a callout on another processor's "
		       "queue: NOT ASKED -- the queues run at the tick here, "
		       "with %s (#1025)\n", why);
		return (0);
	}

	/* Bound where it is, its number read once it cannot move (#646). */
	self = thread_bind_here();
	b = ct_other(self, self);
	if (b < 0) {
		thread_bind(current_thread(), PROCESSOR_NULL);
		printf("callout_test: [1] a callout on another processor's "
		       "queue: NOT ASKED -- one processor (#1025)\n");
		return (0);
	}

	/* CT_LEAD_NS in the TSC's counts: ct_at_the_tick() found it a rate. */
	lead = (CT_LEAD_NS * tsc_hz()) / CT_NS_PER_SEC;
	callout_init(&ct_co);
	for (r = 0; r < CT_ROUNDS; r++, b = ct_other(b, self)) {
		t0 = timeout_ticks;
		while (!ct_led(b, lead) && timeout_ticks - t0 < CT_WAIT_TICKS)
			cpu_pause();
		if (!ct_led(b, lead)) {
			unput++;
			continue;
		}
		stopped += clock_event_tick_off((unsigned) b);
		ct_fired = 0;
		deadline = machine_callout_now() + CT_AHEAD_NS;
		(void) callout_reset_on(&ct_co, deadline, 0, ct_fire,
					(void *) 0, b,
					C_ABSOLUTE | C_DIRECT_EXEC);
		t0 = timeout_ticks;
		while (!ct_fired && timeout_ticks - t0 < CT_WAIT_TICKS)
			cpu_pause();
		while (callout_running(&ct_co))
			cpu_pause();
		if (!ct_fired) {
			(void) callout_stop(&ct_co);
			missing++;
			continue;
		}
		if (ct_at < deadline)
			early++;
		if (ct_ran_on != b)
			elsewhere++;
		late[done++] = ct_at >= deadline ? ct_at - deadline : 0;
	}
	thread_bind(current_thread(), PROCESSOR_NULL);

	if (2 * unput > CT_ROUNDS) {
		printf("callout_test: [1] a callout on another processor's "
		       "queue: NOT ASKED -- in %u of %u rounds its timer was not "
		       "armed 6 ms ahead within %u ticks (#1025)\n", unput,
		       CT_ROUNDS, CT_WAIT_TICKS);
		return (0);
	}
	for (i = 1; i < done; i++) {
		x = late[i];
		for (j = i; j > 0 && late[j - 1] > x; j--)
			late[j] = late[j - 1];
		late[j] = x;
	}
	*ok = missing == 0 && early == 0 && elsewhere == 0 &&
	      late[done / 2] < CT_LATE_NS;
	printf("callout_test: [1] %u callouts put 2 ms ahead on another "
	       "processor's queue, its timer armed 6 ms ahead or more, its "
	       "tick stopped in %u: median %llu ns late, the most %llu; %u "
	       "early, %u elsewhere, %u never ran, %u not put%s (#1025)\n",
	       CT_ROUNDS - unput, stopped,
	       done ? (unsigned long long) late[done / 2] : 0ULL,
	       done ? (unsigned long long) late[done - 1] : 0ULL, early,
	       elsewhere, missing, unput, *ok ? "" : " -- WRONG");
	return (1);
}

/*
 * [2], always asked, and [3], asked where the queues run at the tick: *ok2 and
 * *ok3 whether they passed; true when [3] was asked.
 */
static int
ct_direct(int *ok2, int *ok3)
{
	unsigned long	d0 = thread_timeouts_direct;
	unsigned long	t0 = thread_timeouts_threaded;
	uint64_t	q0 = ct_queue_interrupts(), q;
	unsigned long	d, t;
	unsigned	i;
	const char	*why = ct_at_the_tick();

	for (i = 0; i < CT_SLEEPS; i++) {
		assert_wait((event_t) &ct_sleep_event, FALSE);
		thread_set_timeout_ns(1000000);
		thread_block();
	}
	q = ct_queue_interrupts() - q0;
	d = thread_timeouts_direct - d0;
	t = thread_timeouts_threaded - t0;
	*ok2 = t == 0 && d >= CT_SLEEPS;
	printf("callout_test: [2] a wait timer's wakeup, %u sleeps of 1 ms: "
	       "%lu in the clock's interrupt, %lu in a softclock thread%s "
	       "(#1025)\n", CT_SLEEPS, d, t, *ok2 ? "" : " -- WRONG");

	if (why == 0) {
		printf("callout_test: [3] a queue's own interrupts where the "
		       "queues run at the tick: NOT ASKED -- each processor arms "
		       "its timer for its queue (#1025)\n");
		return (0);
	}
	*ok3 = q == 0;
	printf("callout_test: [3] the queues run at the tick here, with %s: "
	       "[2]'s %u sleeps took %llu interrupts of a queue's own, where "
	       "none is armed%s (#1025)\n", why, CT_SLEEPS,
	       (unsigned long long) q, *ok3 ? "" : " -- WRONG");
	return (1);
}

/*
 * [4] and [5], asked where the timebase counts ticks: *ok4 and *ok5 whether
 * they passed; true when they were asked.
 */
static int
ct_phased(int *ok4, int *ok5)
{
	uint64_t	rate = tsc_hz(), tick = clock_event_tick_ns();
	uint64_t	count = timebase_resolution_ns();
	uint64_t	d[CT_PHASED], t0, tb, x, spin;
	unsigned	i, j, early = 0;

	if (rate == 0 || count < tick) {
		printf("callout_test: [4] [5] a wait from now on a timebase that "
		       "counts ticks: NOT ASKED -- %s (#1025)\n",
		       rate == 0 ? "no TSC rate to time it by"
				 : "the timebase counts finer than the tick");
		return (0);
	}
	thread_bind(current_thread(), cpu_to_processor(master_cpu));
	thread_block();	/* runs next where it is bound */
	for (i = 0; i < CT_PHASED; i++) {
		/* The moment the master counts a tick, */
		tb = timebase_mono_ns();
		while (timebase_mono_ns() == tb)
			cpu_pause();
		/* and i/CT_PHASED of a tick after it, by the TSC. */
		spin = tick * i / CT_PHASED * rate / CT_NS_PER_SEC;
		t0 = rdtsc();
		while (rdtsc() - t0 < spin)
			cpu_pause();
		t0 = rdtsc();
		assert_wait((event_t) &ct_sleep_event, FALSE);
		thread_set_timeout_ns(CT_PHASED_NS);
		thread_block();
		d[i] = (rdtsc() - t0) * CT_NS_PER_SEC / rate;
	}
	thread_bind(current_thread(), PROCESSOR_NULL);

	for (i = 1; i < CT_PHASED; i++) {
		x = d[i];
		for (j = i; j > 0 && d[j - 1] > x; j--)
			d[j] = d[j - 1];
		d[j] = x;
	}
	for (i = 0; i < CT_PHASED; i++)
		if (d[i] + tick / 2 < CT_PHASED_NS)
			early++;
	*ok4 = early == 0;
	*ok5 = d[CT_PHASED / 2] <= CT_PHASED_NS + count;
	printf("callout_test: [4] %u sleeps of 10 ms on the master, begun at "
	       "spread phases of its tick on a timebase that counts ticks: the "
	       "shortest %llu us, %u ended more than half a tick early%s "
	       "(#1025)\n", CT_PHASED, (unsigned long long) (d[0] / 1000),
	       early, *ok4 ? "" : " -- WRONG");
	printf("callout_test: [5] their median %llu us, %s the 10 ms asked and "
	       "a count of the source, %llu us%s (#1025)\n",
	       (unsigned long long) (d[CT_PHASED / 2] / 1000),
	       *ok5 ? "within" : "past", (unsigned long long) (count / 1000),
	       *ok5 ? "" : " -- WRONG");
	return (1);
}

static void
ct_x_fire(void *arg)
{
	int	i = (int) (uintptr_t) arg;

	ct_x_at[i] = machine_callout_now();
	ct_x_ran[i] = 1;
}

/* [6]'s thread: asks urmach_wait_until() for CT_X_FAR from now. */
static void
ct_x_waiter(void)
{
	ct_xw_self = current_thread();
	ct_xw_kr = urmach_wait_until(CT_X_FAR, 0, TIME_RELATIVE);
	ct_xw_done = 1;
	thread_terminate_self();
}

/* [6], always asked: *ok whether it passed. */
static void
ct_extremes(int *ok)
{
	uint64_t	put, past_us = 0;
	int		never_ran, far_ran, never_kept, far_kept, waited;
	int		stop_never, stop_far, woke, ok_q, ok_w, begun;
	unsigned	i;
	natural_t	t0;

	for (i = 0; i < 3; i++) {
		callout_init(&ct_x[i]);
		ct_x_ran[i] = 0;
	}
	ct_xw_self = THREAD_NULL;
	ct_xw_done = 0;
	ct_xw_kr = KERN_FAILURE;
	if (kernel_thread(kernel_task, ct_x_waiter, (char *) 0) == THREAD_NULL) {
		printf("callout_test: [6] the deadline's extremes: a thread could "
		       "not be made -- WRONG (#722)\n");
		*ok = 0;
		return;
	}
	/*
	 * #1190: until the thread is in its wait, or back from it.  It had the
	 * CT_X_MS below to begin in too, and on a runner whose host had just
	 * kept a processor 45 ms it had not run by their end, and was said to
	 * have returned.
	 */
	t0 = timeout_ticks;
	while (!(begun = ct_xw_done || (ct_xw_self != THREAD_NULL &&
				callout_pending(&ct_xw_self->timer))) &&
	       timeout_ticks - t0 < CT_X_BEGIN) {
		assert_wait((event_t) &ct_sleep_event, FALSE);
		thread_set_timeout_ns(1000000);
		thread_block();
	}

	put = machine_callout_now();
	(void) callout_reset_on(&ct_x[0], UINT64_MAX, 0, ct_x_fire,
				(void *) 0, -1, C_ABSOLUTE | C_DIRECT_EXEC);
	(void) callout_reset_on(&ct_x[1], 1, 0, ct_x_fire, (void *) 1, -1,
				C_ABSOLUTE | C_DIRECT_EXEC);
	(void) callout_reset_on(&ct_x[2], CT_X_FAR, 0, ct_x_fire,
				(void *) 2, -1, C_DIRECT_EXEC);

	/* CT_X_MS asleep: long past is due at once, never and far not. */
	assert_wait((event_t) &ct_sleep_event, FALSE);
	thread_set_timeout_ns((uint64_t) CT_X_MS * 1000000);
	thread_block();

	never_ran = ct_x_ran[0];
	far_ran = ct_x_ran[2];
	if (ct_x_ran[1] && ct_x_at[1] >= put)
		past_us = (ct_x_at[1] - put) / 1000;
	never_kept = callout_pending(&ct_x[0]) != 0;
	far_kept = callout_pending(&ct_x[2]) != 0;
	stop_never = callout_stop(&ct_x[0]);
	stop_far = callout_stop(&ct_x[2]);
	waited = begun && !ct_xw_done;

	/* The thread woken as an abort would: KERN_ABORTED, not a timeout. */
	woke = 0;
	if (ct_xw_self != THREAD_NULL) {
		t0 = timeout_ticks;
		while (!ct_xw_done && timeout_ticks - t0 < CT_WAIT_TICKS) {
			thread_wakeup((event_t) &ct_xw_self->timer);
			assert_wait((event_t) &ct_sleep_event, FALSE);
			thread_set_timeout_ns(1000000);
			thread_block();
		}
		woke = ct_xw_done && ct_xw_kr == KERN_ABORTED;
	}

	ok_q = !never_ran && never_kept && stop_never == 1 && ct_x_ran[1] &&
	       !far_ran && far_kept && stop_far == 1;
	ok_w = waited && woke;
	*ok = ok_q && ok_w;
	/* Two lines, each under a kernel line's 256 bytes (#802). */
	printf("callout_test: [6] the deadline's extremes: a callout at "
	       "UINT64_MAX %s, one at a deadline long past %s%llu us after it "
	       "was put, one asked from now for UINT64_MAX - 1000 ns %s%s "
	       "(#722)\n",
	       never_ran ? "ran" : never_kept && stop_never == 1 ?
	       "stayed on its queue" : "left its queue unrun",
	       ct_x_ran[1] ? "ran " : "never ran, ", (unsigned long long) past_us,
	       far_ran ? "ran" : far_kept && stop_far == 1 ?
	       "stayed on its queue" : "left its queue unrun",
	       ok_q ? "" : " -- WRONG");
	printf("callout_test: [6] and a thread that asked urmach_wait_until() "
	       "as long %s after %d ms, answering 0x%x when woken%s (#722)\n",
	       waited ? "was waiting" : begun ? "had returned" :
	       "had not begun", CT_X_MS,
	       (unsigned) ct_xw_kr, ok_w ? "" : " -- WRONG");
}

/*
 * [7], [8]: why a timer's loss cannot be asked for here, or null -- from the
 * clock's own facts, as ct_at_the_tick() reads them: the HPET's broadcast arms
 * no processor's timer for a deadline of its own, and with no TSC rate no
 * deadline is armed by it.
 */
static const char *
ct_lost_why(uint64_t *rate)
{
	struct machine_time_info	t;

	machine_time_info(&t);
	*rate = t.tsc_hz;
	if (t.backend == HOST_TIME_BACKEND_HPET)
		return ("the HPET's broadcast, whose deadline is no processor's "
			"own");
	if (t.backend != HOST_TIME_BACKEND_TSC_DEADLINE &&
	    t.backend != HOST_TIME_BACKEND_LAPIC)
		return ("no timer of a processor's own");
	if (t.tsc_hz == 0)
		return ("no TSC rate to arm a deadline by");
	return ((const char *) 0);
}

/*
 * [7], [8]: this thread bound to `x', and `x''s timer made to lose the
 * interrupt it is armed for just after one of its ticks, so that its next one
 * is a tick away -- at CT_LOST_TRIES ticks at most.  True when it lost one,
 * the thread still bound; false, unbound.
 */
static int
ct_lose_on(int x, uint64_t rate)
{
	uint64_t	t0;
	unsigned long	ticks;
	unsigned	tries;
	int		lost = 0;

	thread_bind(current_thread(), cpu_to_processor(x));
	thread_block();	/* runs next where it is bound */
	for (tries = 0; tries < CT_LOST_TRIES && !lost; tries++) {
		ticks = clock_event_ticks((unsigned) x);
		t0 = rdtsc();
		while (clock_event_ticks((unsigned) x) == ticks &&
		       rdtsc() - t0 < rate)
			cpu_pause();
		interrupts_disable();
		lost = clock_event_lose();
		interrupts_enable();
	}
	if (!lost)
		thread_bind(current_thread(), PROCESSOR_NULL);
	return (lost);
}

#define	CT_LOST_NOT_MADE	"an interrupt of its timer already waited in " \
				"the APIC at each tick tried"

/*
 * #1027: a timer found with its interrupt lost is armed for what is due, whose
 * deadline is `ms' gone by, and its interrupt comes at once.  It is late from
 * when it was armed: true if it is not counted as late as the loss was long, in
 * *late the latest that one came so far on `x', `before' that it was the loss.
 */
static int
ct_late_from_now(int x, uint64_t before, uint64_t ms, uint64_t *late)
{
	*late = clock_event_latest_us((unsigned) x);
	return (*late <= before || *late < ms * 900);
}

/*
 * [7]: true when it was asked; *ok whether it passed.  A callout on the queue
 * of the processor whose timer lost its interrupt falls due meanwhile, and runs
 * as soon as the loss is found.
 */
static int
ct_lost(int *ok)
{
	uint64_t	rate, t0, waited, late0, late = 0;
	unsigned	found;
	const char	*why = ct_lost_why(&rate);
	int		x = ct_other(master_cpu, master_cpu);

	if (why == 0 && x < 0)
		why = "one processor, none to be sent a message";
	if (why == 0 && backstop_source() == BACKSTOP_NONE)
		why = "no backstop to send it, as its start said";
	if (why == 0 && !ct_lose_on(x, rate))
		why = CT_LOST_NOT_MADE;
	if (why != 0) {
		printf("callout_test: [7] a timer's lost interrupt, found by "
		       "the backstop's message: NOT ASKED -- %s (#1061)\n", why);
		return (0);
	}
	late0 = clock_event_latest_us((unsigned) x);
	ct_fired = 0;
	callout_init(&ct_co);
	(void) callout_reset_on(&ct_co, machine_callout_now() +
				CT_LOST_DUE_MS * 1000000ULL, 0, ct_fire,
				(void *) 0, x, C_ABSOLUTE | C_DIRECT_EXEC);
	t0 = rdtsc();
	while ((found = clock_event_lose_found((unsigned) x)) == 0 &&
	       rdtsc() - t0 < CT_LOST_SECS * rate)
		cpu_pause();
	waited = rdtsc() - t0;
	if (found == 0) {
		interrupts_disable();
		clock_event_lose_undo();
		interrupts_enable();
	}
	t0 = rdtsc();
	while (!ct_fired && rdtsc() - t0 < rate)
		cpu_pause();
	thread_bind(current_thread(), PROCESSOR_NULL);
	if (!ct_fired)
		(void) callout_stop(&ct_co);
	while (callout_running(&ct_co))
		cpu_pause();

	*ok = ct_late_from_now(x, late0, waited * 1000 / rate - CT_LOST_DUE_MS,
			       &late) &&
	      found == CLOCK_EVENT_LOST_BY_MESSAGE + 1 && ct_fired;
	printf("callout_test: [7] cpu %d's timer lost the interrupt it was armed "
	       "for, its thread spinning and never waiting: %s %llu ms on, a "
	       "callout due meanwhile %s, its latest interrupt so far %llu us "
	       "after its deadline%s (#1061)\n", x,
	       found == 0 ? "not found" :
	       found == CLOCK_EVENT_LOST_BY_MESSAGE + 1 ?
	       "found at another processor's message" :
	       "found by the backstop, on a processor not the backstop's,",
	       (unsigned long long) (waited * 1000 / rate),
	       ct_fired ? "run then" : "never run", (unsigned long long) late,
	       *ok ? "" : " -- WRONG");
	return (1);
}

/* [8]'s sleep on a timer that loses its interrupt: how long it was, TSC. */
static uint64_t
ct_lost_nap(unsigned *found)
{
	uint64_t	t0 = rdtsc(), slept;

	assert_wait((event_t) &ct_sleep_event, FALSE);
	thread_set_timeout_ns(CT_LOST_NAP_NS);
	thread_block();
	slept = rdtsc() - t0;
	*found = clock_event_lose_found((unsigned) master_cpu);
	if (*found == 0) {
		interrupts_disable();
		clock_event_lose_undo();
		interrupts_enable();
	}
	return (slept);
}

/* [8]: true when it was asked; *ok whether it passed. */
static int
ct_lost_backstop(int *ok)
{
	uint64_t	rate, slept = 0, late;
	uint64_t	late0 = clock_event_latest_us((unsigned) master_cpu);
	unsigned	found = 0, tries;
	const char	*why = ct_lost_why(&rate);

	if (why == 0 && backstop_source() == BACKSTOP_NONE)
		why = "no backstop, as its start said";
	if (why == 0 && clock_event_tick_kept() != 0) {
		if (ct_lose_on(master_cpu, rate))
			slept = ct_lost_nap(&found);
		else
			why = CT_LOST_NOT_MADE;
	} else if (why == 0) {
		thread_bind(current_thread(), cpu_to_processor(master_cpu));
		thread_block();		/* runs next where it is bound */
		for (tries = 0; tries < CT_LOST_TRIES && found == 0 &&
		     slept < rate / 2; tries++) {
			interrupts_disable();
			clock_event_lose_when_stopped();
			interrupts_enable();
			slept = ct_lost_nap(&found);
		}
		if (found == 0 && slept < rate / 2)
			why = "the master ran something else in every sleep, "
			      "and its timer was armed again for it";
	}
	thread_bind(current_thread(), PROCESSOR_NULL);
	if (why != 0) {
		printf("callout_test: [8] a timer's lost interrupt on the boot "
		       "processor, waiting, found by the backstop: NOT ASKED -- %s "
		       "(#1061)\n", why);
		return (0);
	}

	*ok = ct_late_from_now(master_cpu, late0, slept * 1000 / rate -
			       CT_LOST_NAP_NS / 1000000, &late) &&
	      found == CLOCK_EVENT_LOST_BY_BACKSTOP + 1 &&
	      slept < CT_LOST_SECS * rate;
	printf("callout_test: [8] the boot processor's timer lost the interrupt "
	       "it was armed for, its thread asleep for 30 ms: %s%s, the sleep "
	       "%llu ms, its latest interrupt so far %llu us after its "
	       "deadline%s (#1061)\n",
	       found == 0 ? "not found" :
	       found == CLOCK_EVENT_LOST_BY_BACKSTOP + 1 ?
	       "found by the backstop, " : "found at another processor's message",
	       found == CLOCK_EVENT_LOST_BY_BACKSTOP + 1 ? backstop_name() : "",
	       (unsigned long long) (slept * 1000 / rate),
	       (unsigned long long) late, *ok ? "" : " -- WRONG");
	return (1);
}

/* [9]: true when it was asked; *ok whether it passed. */
static int
ct_backstop_silence(int *ok)
{
	uint64_t	rate = tsc_hz(), t0, b0 = 0, bs, waited;
	uint32_t	m0 = backstop_mended_asked();
	int		mended = 0, x;

	if (backstop_source() == BACKSTOP_NONE || rate == 0) {
		printf("callout_test: [9] the backstop, silent, mended by the "
		       "master: NOT ASKED -- %s (#1061)\n",
		       rate == 0 ? "no TSC rate" : backstop_why_none());
		return (0);
	}
	x = ct_other(master_cpu, master_cpu);
	thread_bind(current_thread(),
		    cpu_to_processor(x < 0 ? master_cpu : x));
	thread_block();			/* runs next where it is bound */
	(void) backstop_silence();
	bs = backstop_interrupts();
	t0 = rdtsc();
	while (rdtsc() - t0 < CT_SILENCE_SECS * rate) {
		if (!mended && backstop_mended_asked() != m0) {
			mended = 1;
			b0 = backstop_interrupts();
		}
		if (mended && backstop_interrupts() - b0 >= 2)
			break;
		if (!mended && backstop_interrupts() - bs >= CT_NOT_SILENT)
			break;
		cpu_pause();
	}
	waited = rdtsc() - t0;
	thread_bind(current_thread(), PROCESSOR_NULL);
	if (!mended && backstop_interrupts() - bs >= CT_NOT_SILENT) {
		backstop_silence_cancel();
		printf("callout_test: [9] the backstop, silent, mended by the "
		       "master: NOT ASKED -- %s gave %u interrupts with "
		       "register C unread: an I/O APIC taking each raise of a "
		       "line still high as an edge, as QEMU's does, leaves it no "
		       "silence (#1061)\n", backstop_name(),
		       (unsigned) (backstop_interrupts() - bs));
		return (0);
	}
	*ok = mended && backstop_interrupts() - b0 >= 2;
	printf("callout_test: [9] the backstop, %s, %s: %s %llu ms on, the "
	       "master %s%s (#1061)\n", backstop_name(),
	       backstop_source() == BACKSTOP_RTC ?
	       "its register C left unread once" : "its channel 0 stopped",
	       !mended ? "not mended" : *ok ?
	       "mended by the master, and beating again," :
	       "mended by the master, and not beating again,",
	       (unsigned long long) (waited * 1000 / rate),
	       x < 0 ? "busy" : "idle", *ok ? "" : " -- WRONG");
	return (1);
}

void
callout_test(void)
{
	int	asked = 0, passed = 0, ok, ok3, ok4, ok5, ok6, ok7, ok8, ok9;

	printf("callout_test: starting: a callout on another processor's "
	       "queue, a wait timer's wakeup in the clock's interrupt, and the "
	       "queues at the tick (#1025)\n");
	ok = 0;
	if (ct_remote(&ok)) {
		asked++;
		passed += ok;
	}
	ok = 0;
	ok3 = 0;
	if (ct_direct(&ok, &ok3)) {
		asked++;
		passed += ok3;
	}
	asked++;
	passed += ok;
	ok4 = 0;
	ok5 = 0;
	if (ct_phased(&ok4, &ok5)) {
		asked += 2;
		passed += ok4 + ok5;
	}
	ok6 = 0;
	ct_extremes(&ok6);
	asked++;
	passed += ok6;
	ok7 = 0;
	if (ct_lost(&ok7)) {
		asked++;
		passed += ok7;
	}
	ok8 = 0;
	if (ct_lost_backstop(&ok8)) {
		asked++;
		passed += ok8;
	}
	ok9 = 0;
	if (ct_backstop_silence(&ok9)) {
		asked++;
		passed += ok9;
	}
	printf("callout_test: %d of %d arms passed%s\n", passed, asked,
	       passed == asked ? "" : " -- WRONG");
}
