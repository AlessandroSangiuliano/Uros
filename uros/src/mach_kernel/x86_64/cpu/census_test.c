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
 */

#include <stdint.h>

#include <kern/cpu_number.h>
#include <kern/lock.h>			/* mutex_pause, the sleepers' mutex */
#include <kern/misc_protos.h>
#include <kern/processor.h>
#include <kern/sched_prim.h>
#include <kern/task.h>
#include <kern/thread.h>

#include <cpu/census_test.h>
#include <cpu/quiet_census.h>
#include <sync/atomic.h>
#include <sync/mutex.h>			/* MUTEX_EVENT() (#1066) */
#include <time/tsc.h>

#define	CENSUS_TEST_VICTIMS	24
#define	CENSUS_TEST_SLEEPERS	4	/* on census_test_mutex (#1066) */
#define	CENSUS_TEST_WAIT_S	10

static int		census_test_event;	/* the victims sleep on it */
static volatile uint32_t census_test_waiting;	/* victims asleep, or about to be */
static volatile uint32_t census_test_ending;	/* victims woken and ending */
static mutex_t		census_test_mutex;	/* the sleepers sleep on it (#1066) */

static void
census_test_victim(void)
{
	assert_wait((event_t) &census_test_event, FALSE);
	(void) atomic_add32(&census_test_waiting, 1);
	thread_block((void (*)(void)) 0);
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
			printf("census_test: NOT ASKED — %u of %d victims and "
			       "%d of %u sleepers asleep after %u s (#657, "
			       "#1066)\n", census_test_waiting, i,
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
		printf("census_test: starting: %u threads asleep, woken now while "
		       "processor %d walks the census, and %u asleep on a mutex "
		       "it holds (#657, #1066)\n", CENSUS_TEST_VICTIMS, me,
		       CENSUS_TEST_SLEEPERS);
	else
		printf("census_test: starting: processor %d, the only one, walks "
		       "the census with %u threads asleep on a mutex it holds "
		       "(#1066)\n", me, CENSUS_TEST_SLEEPERS);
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
