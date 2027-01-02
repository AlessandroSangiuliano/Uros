/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 *
 * -c: the quiet census walks the threads while other processors end them (#657).
 *
 * The census walked default_pset.threads with no lock, from the idle loop,
 * and on the campaign it read a thread freed under it.  Here
 * CENSUS_TEST_VICTIMS kernel threads wait on an event; this thread wakes them
 * all and at once walks the list through quiet_census_walk(), which is the
 * census's own walk under the processor set's lock.  The victims run on the
 * other processors and end, and their threads are freed after the lock is
 * given back.  The walk must come back.  The test says how many victims had
 * already run on to their end by then: that is the evidence that the deaths
 * met the walk.
 *
 * And CENSUS_TEST_SLEEPERS more sleep on a mutex this thread holds through
 * the walk (#1066).  The census follows a sleeper's wait event into the mutex
 * it names and says who holds it; that block ran only when a wedge left a
 * sleeper on a mutex, so no boot asked it, and the fault it took in the
 * nightly of 03/12 -- the wait event read once to be checked and again to be
 * followed -- was found by a boot that was not looking for it.  The walk says
 * how many sleepers it followed into this mutex and found held by this
 * thread, and every one of them must be.  That question needs no second
 * processor and is asked on one as well, each question with its own verdict;
 * the victims' needs another processor to end them, and is not asked there.
 *
 * And what the census takes for a machine that has stopped (#805), which is
 * census_quiet_test()'s.  Three things that are not one, each longer or thicker
 * than its quiet:
 *
 *   [storm] a kernel thread at work on the boot processor for a second more
 *           than the census's quiet, a second at a time, since no pass stands
 *           for much longer (#1026), and then a storm of cross-calls to that
 *           processor from a thread on another, each of them a pass of its idle
 *           loop.  The first is not idle time, and the second is passes and no
 *           time.  The thread that starts the kernel sleeps through both, so
 *           nothing else says that the machine is at work.  With each pass
 *           taken for a tick, or the thread's time counted with the idle time,
 *           the census speaks in the storm.
 *   [naps]  the thread that starts the kernel asleep a tick at a time, for a
 *           second more than the quiet: the shape of the kernel's own checks,
 *           which wait and wait again.  It runs between the naps, so the
 *           machine is at work.
 *   [hold]  the same thread asleep as long at one stretch, the census held
 *           (quiet_census_hold(), #1024): it does not run, and nothing but the
 *           hold says that it waits on purpose.
 *
 * What is one is asked by -S's boot, which under -b restarts at the census
 * (entries 43 and 52): the same thread parked for good, and beside it a kernel
 * thread that asks again for ever, a mutex_pause() at a time
 * (census_stop_test()).  A kernel thread's running is no sign of a machine at
 * work (#599), and what the boot processor waits between its wakeups is idle
 * time.
 */

#include <stdint.h>

#include <kern/cpu_number.h>
#include <kern/lock.h>			/* mutex_pause, the sleepers' mutex */
#include <kern/misc_protos.h>
#include <kern/processor.h>
#include <kern/sched_prim.h>
#include <kern/task.h>
#include <kern/thread.h>
#include <kern/time_out.h>		/* hz */

#include <cpu/census_test.h>
#include <cpu/ipi.h>			/* ipi_call_mask() (#805) */
#include <cpu/quiet_census.h>
#include <cpu/regs.h>			/* cpu_pause() (#805) */
#include <sync/atomic.h>
#include <sync/mutex.h>			/* MUTEX_EVENT() (#1066) */
#include <time/tsc.h>

#define	CENSUS_TEST_VICTIMS	24
#define	CENSUS_TEST_SLEEPERS	4	/* on census_test_mutex (#1066) */
#define	CENSUS_TEST_WAIT_S	10
#define	CENSUS_TEST_LONGER_S	(QUIET_CENSUS_SECS + 1)	/* than its quiet */
#define	CENSUS_TEST_STORM_S	2	/* and the storm, less */
#define	CENSUS_TEST_STORM	2000	/* passes: twenty seconds of ticks */

static int		census_test_event;	/* the victims sleep on it */
static volatile uint32_t census_test_waiting;	/* victims asleep, or about to be */
static volatile uint32_t census_test_ending;	/* victims woken and ending */
static mutex_t		census_test_mutex;	/* the sleepers sleep on it (#1066) */

static void
census_test_victim(void)
{
	assert_wait((event_t) &census_test_event, FALSE);
	(void) atomic_add32(&census_test_waiting, 1);
	thread_block();
	(void) atomic_add32(&census_test_ending, 1);
	thread_terminate_self();
}

/*
 * A sleeper asks for the mutex the walker holds, and sleeps in _mutex_lock()
 * with the mutex's event as its wait event until the walk is over (#1066).
 */
static void
census_test_sleeper(void)
{
	mutex_lock(&census_test_mutex);
	mutex_unlock(&census_test_mutex);
	thread_terminate_self();
}

/*
 * How many of the sleepers sleep on the mutex: in a wait whose event is the
 * mutex's.  None gets past it while this thread holds it, so a count that has
 * reached them all stays there until the mutex is given back.
 */
static int
census_test_asleep(thread_t *sleeper, int n)
{
	int	i, asleep = 0;

	for (i = 0; i < n; i++)
		if ((sleeper[i]->state & TH_WAIT) != 0 &&
		    sleeper[i]->wait_event == MUTEX_EVENT(&census_test_mutex))
			asleep++;
	return asleep;
}

/* Every way out once the sleepers exist: the mutex back, then the binding. */
static void
census_test_release(void)
{
	mutex_unlock(&census_test_mutex);
	thread_bind(current_thread(), PROCESSOR_NULL);
}

void
census_test(void)
{
	uint64_t	hz = tsc_hz(), t0;
	thread_t	sleeper[CENSUS_TEST_SLEEPERS];
	int		i, me, ncpu = 0, n, had, ending;
	unsigned int	ended, unreadable, watched;

	for (i = 0; i < NCPUS; i++) {
		processor_t p = cpu_to_processor(i);

		if (p == PROCESSOR_NULL || p->state == PROCESSOR_OFF_LINE)
			continue;
		ncpu++;
	}
	/*
	 * Threads end under the walk only where another processor runs them
	 * (#657); the sleepers on the mutex need none, and one processor is a
	 * machine of the first class, so their question is asked on it too
	 * (#1066): mutex_pause() blocks, and they run and fall asleep then.
	 */
	ending = ncpu >= 2;

	me = thread_bind_here();
	if (ending)
		printf("census_test: starting: %u threads asleep, woken now "
		       "while processor %d walks the census, and %u asleep on "
		       "a mutex it holds (#657, #1066)\n",
		       CENSUS_TEST_VICTIMS, me, CENSUS_TEST_SLEEPERS);
	else
		printf("census_test: starting: processor %d, the only one, "
		       "walks the census with %u threads asleep on a mutex it "
		       "holds (#1066)\n", me, CENSUS_TEST_SLEEPERS);
	mutex_init(&census_test_mutex, ETAP_NO_TRACE);
	mutex_lock(&census_test_mutex);
	for (i = 0; i < CENSUS_TEST_SLEEPERS; i++) {
		sleeper[i] = kernel_thread(kernel_task, census_test_sleeper,
					   (char *) 0);
		if (sleeper[i] == THREAD_NULL) {
			printf("census_test: NOT ASKED — sleeper %d of %u could "
			       "not be made (#1066)\n", i, CENSUS_TEST_SLEEPERS);
			census_test_release();
			return;
		}
	}
	for (i = 0; ending && i < CENSUS_TEST_VICTIMS; i++) {
		if (kernel_thread(kernel_task, census_test_victim,
				  (char *) 0) == THREAD_NULL) {
			printf("census_test: NOT ASKED — victim %d of %u could "
			       "not be made (#657)\n", i, CENSUS_TEST_VICTIMS);
			break;
		}
	}
	t0 = rdtsc();
	while (census_test_waiting < (uint32_t) i ||
	       census_test_asleep(sleeper, CENSUS_TEST_SLEEPERS) <
	       CENSUS_TEST_SLEEPERS) {
		if (hz != 0 && rdtsc() - t0 >= hz * CENSUS_TEST_WAIT_S) {
			printf("census_test: WRONG — %u of %d victims and %d "
			       "of %u sleepers asleep after %u s: a thread "
			       "that was made never ran (#657, #1066, #1122)\n",
			       census_test_waiting, i,
			       census_test_asleep(sleeper, CENSUS_TEST_SLEEPERS),
			       CENSUS_TEST_SLEEPERS, CENSUS_TEST_WAIT_S);
			thread_wakeup((event_t) &census_test_event);
			census_test_release();
			return;
		}
		mutex_pause();
	}
	if (ending && i < CENSUS_TEST_VICTIMS) {
		thread_wakeup((event_t) &census_test_event);
		census_test_release();
		return;
	}

	if (ending)
		thread_wakeup((event_t) &census_test_event);
	n = quiet_census_walk(&had, &unreadable, &census_test_mutex, &watched);
	ended = census_test_ending;
	census_test_release();

	/*
	 * 🔑 The count the set had and the count the walk listed are the same
	 * number when nothing leaves the list during the walk -- which the lock
	 * is for.  Without it, the threads that ended were taken off the list
	 * ahead of the walk and it listed fewer; a walk standing on one as it
	 * was freed would follow a pointer out of freed memory instead.  With
	 * one processor nothing ends under the walk and the question is not
	 * posed, though a walk that lost a thread there is wrong all the same.
	 */
	if (n != had)
		printf("census_test: WRONG — the census listed %d of the %d "
		       "threads the processor set had when it began, while %u "
		       "of the %u woken threads ran on to their end: threads "
		       "were taken off the list under the walk (#657)\n", n,
		       had, ended, ending ? CENSUS_TEST_VICTIMS : 0);
	else if (!ending)
		printf("census_test: NOT ASKED — %d processor: no other "
		       "processor ends a thread while this one walks (#657)\n",
		       ncpu);
	else
		printf("census_test: PASS — listed all %d threads the set had "
		       "when the walk began, %u of the %u woken ones having "
		       "ended under it, %u pointers skipped (#657)\n", n, ended,
		       CENSUS_TEST_VICTIMS, unreadable);
	/*
	 * 🔑 And every sleeper followed into the mutex and found it held by
	 * this thread: a sleeper the census did not follow is one whose wait
	 * event it did not read as this mutex's, or one it did not take the
	 * mutex block for at all, and either is a census that cannot name the
	 * holder of a lock a wedge piles up behind (#476, #1066).
	 */
	if (watched != CENSUS_TEST_SLEEPERS)
		printf("census_test: WRONG — the census followed %u of the %u "
		       "threads asleep on a mutex this thread held through the "
		       "walk into that mutex, held by this thread (#1066)\n",
		       watched, CENSUS_TEST_SLEEPERS);
	else
		printf("census_test: PASS — followed %u of the %u sleepers on "
		       "this thread's mutex into it, held by this thread, "
		       "%u pointers skipped (#1066)\n", watched,
		       CENSUS_TEST_SLEEPERS, unreadable);
}

/* ── What it takes for a stop (#805) ─────────────────────────────── */

static thread_t		census_storm_asker;	/* the test's thread */
static int		census_storm_event;	/* the one that calls waits here */
static int		census_storm_over;	/* and the test's thread here */
static int		census_hold_event;	/* nobody signals it */
static volatile int	census_storm_state;	/* 1 worked, 2 stormed */
static volatile uint32_t census_storm_worked_ms;
static volatile uint32_t census_storm_ms;
static volatile uint32_t census_storm_calls;
static volatile uint32_t census_storm_passes;

static uint32_t
census_test_ms(uint64_t since)
{
	return (uint32_t) ((rdtsc() - since) / (tsc_hz() / 1000));
}

/*
 * At work on the boot processor, and then a word to the one that calls.
 *
 * 🔑 The work begins once the census has gone round with the test's thread
 * asleep.  That thread's last run is work to the census, whose quiet counts
 * from the first pass that sees it.  Were that the first pass after this work,
 * the work would lie before all that is counted, and a census that took it for
 * idle time would pass: so it did, 4 times of 4, with
 * ablations/805-busy-time-is-idle-time.patch.  Two passes, as the first may
 * have been under way, and have looked already, when the thread fell asleep.
 */
static void
census_test_worker(void)
{
	unsigned long	asleep, now;
	uint64_t	from, t0;
	unsigned	s;

	thread_bind(current_thread(), master_processor);
	thread_block();
	while ((census_storm_asker->state & (TH_RUN | TH_WAIT)) != TH_WAIT)
		tick_pause();
	(void) quiet_census_said(&asleep);
	do {
		tick_pause();
		(void) quiet_census_said(&now);
	} while (now - asleep < 2);

	from = rdtsc();
	for (s = 0; s < CENSUS_TEST_LONGER_S; s++) {
		t0 = rdtsc();
		while (rdtsc() - t0 < tsc_hz())
			cpu_pause();
		tick_pause();		/* and the census goes round */
	}
	census_storm_worked_ms = census_test_ms(from);
	__atomic_store_n(&census_storm_state, 1, __ATOMIC_SEQ_CST);
	thread_wakeup((event_t) &census_storm_event);
	thread_terminate_self();
}

static void
census_test_called(void *arg)
{
	(void) arg;
}

/*
 * From another processor: once the worker is done, a call after a call to the
 * boot processor, which has nothing to run, until its idle loop has gone round
 * CENSUS_TEST_STORM times.
 */
static void
census_test_caller(void)
{
	unsigned long	first, now;
	uint64_t	t0;
	uint32_t	calls = 0;

	while (__atomic_load_n(&census_storm_state, __ATOMIC_SEQ_CST) == 0) {
		assert_wait((event_t) &census_storm_event, FALSE);
		if (__atomic_load_n(&census_storm_state, __ATOMIC_SEQ_CST) != 0)
			clear_wait(current_thread(), THREAD_AWAKENED, FALSE);
		thread_block();
	}
	(void) quiet_census_said(&first);
	t0 = rdtsc();
	do {
		ipi_call_mask(1ULL << master_cpu, census_test_called, 0);
		calls++;
		(void) quiet_census_said(&now);
	} while (now - first < CENSUS_TEST_STORM &&
		 rdtsc() - t0 < CENSUS_TEST_STORM_S * tsc_hz());
	census_storm_ms = census_test_ms(t0);
	census_storm_calls = calls;
	census_storm_passes = (uint32_t) (now - first);
	__atomic_store_n(&census_storm_state, 2, __ATOMIC_SEQ_CST);
	thread_wakeup((event_t) &census_storm_over);
	thread_terminate_self();
}

static void
census_test_storm(void)
{
	thread_t	caller, self = current_thread();
	processor_t	other = PROCESSOR_NULL;
	unsigned long	passes;
	int		i;

	for (i = 0; i < NCPUS; i++) {
		processor_t p = cpu_to_processor(i);

		if (i != master_cpu && p != PROCESSOR_NULL &&
		    p->state != PROCESSOR_OFF_LINE)
			other = p;
	}
	if (other == PROCESSOR_NULL) {
		printf("census_test: [storm] NOT ASKED — one processor: no "
		       "other calls it (#805)\n");
		return;
	}
	printf("census_test: [storm] starting: a thread at work on processor "
	       "%d for %llu s, and then calls to it until its idle loop has "
	       "gone round %u times (#805)\n", master_cpu,
	       CENSUS_TEST_LONGER_S, CENSUS_TEST_STORM);
	census_storm_asker = self;
	/* The worker first: with no caller it ends by itself. */
	if (kernel_thread(kernel_task, census_test_worker,
			  (char *) 0) == THREAD_NULL ||
	    (caller = kernel_thread(kernel_task, census_test_caller,
				    (char *) 0)) == THREAD_NULL) {
		printf("census_test: [storm] NOT ASKED — a thread could not be "
		       "made (#805)\n");
		return;
	}
	thread_bind(caller, other);	/* where it wakes, the worker done */

	/* One wait for both: this thread is not to run while they last. */
	assert_wait((event_t) &census_storm_over, FALSE);
	thread_set_timeout((int) (CENSUS_TEST_LONGER_S + CENSUS_TEST_WAIT_S) * hz);
	if (__atomic_load_n(&census_storm_state, __ATOMIC_SEQ_CST) == 2)
		clear_wait(self, THREAD_AWAKENED, FALSE);
	thread_block();
	thread_timer_cancel(self);

	if (quiet_census_said(&passes))
		printf("census_test: [storm] WRONG — %u calls to processor %d in "
		       "%u ms, after a thread had worked on it for %u ms, were "
		       "taken for a machine that had stopped (#805)\n",
		       census_storm_calls, master_cpu, census_storm_ms,
		       census_storm_worked_ms);
	else if (census_storm_state != 2 ||
		 census_storm_passes < CENSUS_TEST_STORM)
		printf("census_test: [storm] NOT ASKED — %u calls in %u ms sent "
		       "processor %d's idle loop round %u times, not %u "
		       "(#805)\n", census_storm_calls, census_storm_ms,
		       master_cpu, census_storm_passes, CENSUS_TEST_STORM);
	else
		printf("census_test: [storm] PASS — %u calls to processor %d in "
		       "%u ms sent its idle loop round %u times, after a thread "
		       "had worked on it for %u ms: not a stop (#805)\n",
		       census_storm_calls, master_cpu, census_storm_ms,
		       census_storm_passes, census_storm_worked_ms);
}

static void
census_test_naps(void)
{
	unsigned long	passes;
	uint64_t	t0 = rdtsc();
	unsigned	naps = 0;

	printf("census_test: [naps] starting: this thread asleep a tick at a "
	       "time for %llu s (#805)\n", CENSUS_TEST_LONGER_S);
	while (rdtsc() - t0 < CENSUS_TEST_LONGER_S * tsc_hz()) {
		tick_pause();
		naps++;
	}
	printf("census_test: [naps] %s — %u naps in %u ms were %s (#805)\n",
	       quiet_census_said(&passes) ? "WRONG" : "PASS", naps,
	       census_test_ms(t0), quiet_census_said(&passes) ?
	       "taken for a machine that had stopped" : "not a stop");
}

static void
census_test_hold(void)
{
	thread_t	self = current_thread();
	unsigned long	passes;
	uint64_t	t0 = rdtsc();

	printf("census_test: [hold] starting: this thread asleep for %llu s at a "
	       "stretch, the census held (#805)\n", CENSUS_TEST_LONGER_S);
	quiet_census_hold();
	assert_wait((event_t) &census_hold_event, FALSE);
	thread_set_timeout((int) CENSUS_TEST_LONGER_S * hz);
	thread_block();
	thread_timer_cancel(self);
	quiet_census_release();
	printf("census_test: [hold] %s — one sleep of %u ms was %s (#805)\n",
	       quiet_census_said(&passes) ? "WRONG" : "PASS",
	       census_test_ms(t0), quiet_census_said(&passes) ?
	       "taken for a machine that had stopped" : "not a stop");
}

/* Bound to the processor that counts, which it wakes each millisecond. */
static void
census_test_asker(void)
{
	thread_bind(current_thread(), master_processor);
	for (;;)
		mutex_pause();
}

/* -b -S, from the thread that is about to park: the census is to speak. */
void
census_stop_test(void)
{
	if (kernel_thread(kernel_task, census_test_asker,
			  (char *) 0) == THREAD_NULL)
		printf("census_test: [stop] NOT ASKED — a thread could not be "
		       "made (#805)\n");
	else
		printf("census_test: [stop] a kernel thread asks again for ever "
		       "on processor %d, a millisecond at a time, and this one "
		       "waits for good: the census is to speak (#805)\n",
		       master_cpu);
}

void
census_quiet_test(void)
{
	static const struct {
		const char	*name;
		void		(*ask)(void);
	} asked[] = {
		{ "storm", census_test_storm },
		{ "naps", census_test_naps },
		{ "hold", census_test_hold },
	};
	unsigned long	passes;
	unsigned	i;

	for (i = 0; i < sizeof(asked) / sizeof(asked[0]); i++)
		if (tsc_hz() == 0)
			printf("census_test: [%s] NOT ASKED — the TSC has no "
			       "rate, and the census takes each pass for a "
			       "tick (#805)\n", asked[i].name);
		else if (quiet_census_said(&passes))
			printf("census_test: [%s] NOT ASKED — the census has "
			       "spoken already, and speaks once (#805)\n",
			       asked[i].name);
		else
			(*asked[i].ask)();
}
