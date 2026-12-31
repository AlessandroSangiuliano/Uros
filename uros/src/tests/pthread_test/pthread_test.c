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
 * POSIX Threads test suite for Uros.
 *
 * Tests: create/join, mutex, cond signal/broadcast, TSD, once, cancel, and
 * the first use of a statically initialised mutex and condition variable by
 * two threads at once (#667).
 * Runs as a Mach standalone server (loaded by bootstrap).
 */

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>			/* malloc/free — the subject of [24] */
#include <string.h>			/* strlen, for #763's long line */
#include <sys/timers.h>
#include <mach/mach_traps.h>
#include <mach/thread_switch.h>
#include <mach/policy.h>		/* POLICY_TIMESHARE_INFO (#153) */
#include <mach/thread_info.h>		/* THREAD_SCHED_TIMESHARE_INFO (#153) */
#include <mach.h>			/* thread_info() user stub (#153) */
#include <mach/mach_host.h>		/* vm_wire, vm_remap, thread_* (#548) */
#include <device/device.h>		/* device_read/write (#548) */
#include <mach/clock.h>			/* host_get_clock_service, REALTIME_CLOCK */
#include <signal.h>
#include <mach/port.h>
#include <mach/urmach_futex.h>		/* urmach_futex() itself (#710) */
#include "gpu_console.h"

static int pass = 1;
static int test_num;

static void
test_ok(const char *name)
{
	printf("  [%d] %s: OK\n", ++test_num, name);
}

static void
test_fail(const char *name, const char *detail)
{
	printf("  [%d] %s: FAIL — %s\n", ++test_num, name, detail);
	pass = 0;
}

/* ----------------------------------------------------------------
 * Test 1: create + join + return value
 * ---------------------------------------------------------------- */

#define NTHREADS	4
#define ITERATIONS	1000

static pthread_mutex_t counter_mutex = PTHREAD_MUTEX_INITIALIZER;
static int shared_counter;

static void *
thread_counter(void *arg)
{
	int id = (int)(long)arg;
	int i;

	for (i = 0; i < ITERATIONS; i++) {
		pthread_mutex_lock(&counter_mutex);
		shared_counter++;
		pthread_mutex_unlock(&counter_mutex);
	}
	return (void *)(long)(id * 10);
}

static void
test_create_join(void)
{
	pthread_t threads[NTHREADS];
	void *retval;
	int i, rc;
	int expected = NTHREADS * ITERATIONS;

	shared_counter = 0;

	for (i = 0; i < NTHREADS; i++) {
		rc = pthread_create(&threads[i], NULL, thread_counter,
				    (void *)(long)i);
		if (rc != 0) {
			test_fail("create", "pthread_create failed");
			return;
		}
	}

	for (i = 0; i < NTHREADS; i++) {
		rc = pthread_join(threads[i], &retval);
		if (rc != 0) {
			test_fail("join", "pthread_join failed");
			return;
		}
		if ((int)(long)retval != i * 10) {
			test_fail("join retval", "wrong return value");
			return;
		}
	}

	if (shared_counter != expected) {
		char buf[80];
		snprintf(buf, sizeof(buf), "counter=%d expected=%d",
			 shared_counter, expected);
		test_fail("mutex correctness", buf);
		return;
	}

	test_ok("create/join/mutex");
}

/*
 * #667: a join that gives up, for the condition-variable cases.  A waiter
 * that slept through its wakeup held the boot for twenty minutes with nothing
 * said, and the threads walked afterwards could not tell a wakeup never
 * counted from one counted and lost.  So the case says what the wakeup saw,
 * what the waiter waits for and what the variable holds now, tries one more
 * wakeup, and fails by name.
 *
 * Thirty seconds, where a waiter comes back in milliseconds: no machine this
 * runs on is that slow, and a FAIL in a healthy boot would cost more than a
 * late one.
 */
#define COND_JOIN_LIMIT_S	30

static int
cond_join_bounded(const char *name, pthread_t th, void **retval,
		  pthread_cond_t *cond, int seq_before, int seq_after,
		  int waiters_seen)
{
	struct timespec deadline;
	pthread_cond_t *on = (pthread_cond_t *)NULL;
	int waited = -1, seq_now = -1, waiters_now = -1, rc;
	char buf[128];

	rc = getclock(TIMEOFDAY, &deadline);
	if (rc != 0) {
		snprintf(buf, sizeof(buf),
			 "getclock(TIMEOFDAY) returned %d, so no join was bounded",
			 rc);
		test_fail(name, buf);
		return 0;
	}
	deadline.tv_sec += COND_JOIN_LIMIT_S;
	if (pthread_timedjoin_np(th, retval, &deadline) == 0)
		return 1;

	(void) pthread_cond_waiting_np(th, &on, &waited);
	(void) pthread_cond_state_np(cond, &seq_now, &waiters_now);
	printf("pthread_test: %s: the waiter is not back %d s after its wakeup"
	       " (#667): the wakeup saw %d waiter(s) and took the generation"
	       " from %d to %d (-1: not yet initialised); the waiter %s %d;"
	       " the variable holds %d with %d waiter(s)\n",
	       name, COND_JOIN_LIMIT_S, waiters_seen, seq_before, seq_after,
	       on == cond ? "sleeps on it, waiting for generation"
	       : on != (pthread_cond_t *)NULL
	       ? "sleeps on another variable, waiting for generation"
	       : "is in no condition-variable wait, and last read generation",
	       waited, seq_now, waiters_now);

	pthread_cond_broadcast(cond);
	rc = getclock(TIMEOFDAY, &deadline);
	deadline.tv_sec += 5;
	rc = rc != 0 ? rc : pthread_timedjoin_np(th, retval, &deadline);
	printf("pthread_test: %s: a second wakeup, a broadcast, %s\n", name,
	       rc == 0 ? "brought it back" : "did not bring it back either");
	snprintf(buf, sizeof(buf), "the waiter slept through its wakeup%s (#667)",
		 rc == 0 ? "" : " and through a second");
	test_fail(name, buf);
	return 0;
}

/* ----------------------------------------------------------------
 * Test 2: condition variable — signal
 * ---------------------------------------------------------------- */

static pthread_mutex_t cond_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  cond_var   = PTHREAD_COND_INITIALIZER;
static int cond_flag;

static void *
thread_cond_waiter(void *arg)
{
	pthread_mutex_lock(&cond_mutex);
	while (!cond_flag)
		pthread_cond_wait(&cond_var, &cond_mutex);
	pthread_mutex_unlock(&cond_mutex);
	return (void *)42;
}

/*
 * #667: until `cond' counts `n' waiters, and how many it counted: a wakeup
 * waits for this.  [2] gave its waiter a depress of 10 ms, which is not a wait
 * for anything (#584), and a waiter that had not reached pthread_cond_wait() by
 * then found cond_flag set and never waited: the wakeup the case is for was
 * needed only when the waiter happened to be asleep first, and
 * ablations/667-signal-wakes-nobody was caught only then.  So did [3] with its
 * three, until #1124.  A waiter is counted under the variable's lock, before it
 * lets the mutex go, so once it is counted it is in the wait or on its way
 * into it.
 *
 * #1009: the thirty seconds by the clock.  They were counted as 30000 waits of
 * 1 ms, which a tick made 300 s, and since 963ca2cc's tick more 600 s: a waiter
 * that never came held the boot ten minutes, the harness's whole silence.  A
 * clock refused counts the waits, as before.
 */
static int
cond_counts(pthread_cond_t *cond, int n)
{
	struct timespec t0, t;
	int clocked = getclock(TIMEOFDAY, &t0) == 0;
	int unused, waiters_now = -1;
	long waited_ms = 0;

	for (;;) {
		if (pthread_cond_state_np(cond, &unused, &waiters_now) == 0
		    && waiters_now >= n)
			break;
		if (clocked && getclock(TIMEOFDAY, &t) == 0)
			waited_ms = (long) (t.tv_sec - t0.tv_sec) * 1000 +
				    (t.tv_nsec - t0.tv_nsec) / 1000000;
		else
			waited_ms++;
		if (waited_ms >= COND_JOIN_LIMIT_S * 1000)
			break;
		(void) thread_switch(MACH_PORT_NULL, SWITCH_OPTION_WAIT, 1);
	}
	return waiters_now;
}

static void
test_cond_signal(void)
{
	pthread_t th;
	void *retval;
	int seq_before = -1, seq_after = -1, waiters_seen = -1, unused;

	cond_flag = 0;
	pthread_create(&th, NULL, thread_cond_waiter, NULL);

	if (cond_counts(&cond_var, 1) <= 0) {
		test_fail("cond_signal", "the waiter was not waiting after "
			  "thirty seconds, so the signal would ask nothing");
		pthread_mutex_lock(&cond_mutex);
		cond_flag = 1;
		pthread_cond_signal(&cond_var);
		pthread_mutex_unlock(&cond_mutex);
		(void) pthread_join(th, &retval);
		return;
	}

	pthread_mutex_lock(&cond_mutex);
	cond_flag = 1;
	(void) pthread_cond_state_np(&cond_var, &seq_before, &waiters_seen);
	pthread_cond_signal(&cond_var);
	(void) pthread_cond_state_np(&cond_var, &seq_after, &unused);
	pthread_mutex_unlock(&cond_mutex);

	if (!cond_join_bounded("cond_signal", th, &retval, &cond_var,
			       seq_before, seq_after, waiters_seen))
		return;
	if ((int)(long)retval == 42)
		test_ok("cond_signal");
	else
		test_fail("cond_signal", "wrong retval from waiter");
}

/* ----------------------------------------------------------------
 * Test 3: condition variable — broadcast
 * ---------------------------------------------------------------- */

#define NBCAST 3

static pthread_mutex_t bcast_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  bcast_cond  = PTHREAD_COND_INITIALIZER;
static int bcast_go;
static int bcast_count;

static void *
thread_bcast_waiter(void *arg)
{
	pthread_mutex_lock(&bcast_mutex);
	while (!bcast_go)
		pthread_cond_wait(&bcast_cond, &bcast_mutex);
	bcast_count++;
	pthread_mutex_unlock(&bcast_mutex);
	return NULL;
}

static void
test_cond_broadcast(void)
{
	pthread_t threads[NBCAST];
	int i, seq_before = -1, seq_after = -1, waiters_seen = -1, unused;

	bcast_go = 0;
	bcast_count = 0;

	for (i = 0; i < NBCAST; i++)
		pthread_create(&threads[i], NULL, thread_bcast_waiter, NULL);

	/* All of them asleep, or the wakeup of all asks less (#1124). */
	i = cond_counts(&bcast_cond, NBCAST);
	if (i < NBCAST) {
		char buf[96];

		snprintf(buf, sizeof(buf), "%d of %d waiters were waiting "
			 "after thirty seconds", i < 0 ? 0 : i, NBCAST);
		test_fail("cond_broadcast", buf);
		pthread_mutex_lock(&bcast_mutex);
		bcast_go = 1;
		pthread_cond_broadcast(&bcast_cond);
		pthread_mutex_unlock(&bcast_mutex);
		for (i = 0; i < NBCAST; i++)
			(void) pthread_join(threads[i], NULL);
		return;
	}

	pthread_mutex_lock(&bcast_mutex);
	bcast_go = 1;
	(void) pthread_cond_state_np(&bcast_cond, &seq_before, &waiters_seen);
	pthread_cond_broadcast(&bcast_cond);
	(void) pthread_cond_state_np(&bcast_cond, &seq_after, &unused);
	pthread_mutex_unlock(&bcast_mutex);

	for (i = 0; i < NBCAST; i++)
		if (!cond_join_bounded("cond_broadcast", threads[i], NULL,
				       &bcast_cond, seq_before, seq_after,
				       waiters_seen))
			return;

	if (bcast_count == NBCAST)
		test_ok("cond_broadcast");
	else {
		char buf[80];
		snprintf(buf, sizeof(buf), "woke %d/%d", bcast_count, NBCAST);
		test_fail("cond_broadcast", buf);
	}
}

/* ----------------------------------------------------------------
 * Test 4: thread-specific data (TSD)
 * ---------------------------------------------------------------- */

#define TSD_THREADS	2
#define TSD_BASE	100

static pthread_key_t tsd_key;

/*
 * ── One slot per thread, and why a counter could not work (#536) ────────
 *
 * 🔴 THIS WAS A SINGLE `int' INCREMENTED BY BOTH DESTRUCTORS.  They run as
 * their threads exit, so `tsd_destructor_called++' is a read-modify-write
 * from two processors: both destructors running and one increment being lost
 * produces `called 1 times (expected 2)', which is exactly the message that
 * was seen once in 544 boots at -smp 4.
 *
 * 🔑 So the arm could not tell apart the two things it exists to separate --
 * a destructor libpthreads failed to call, and an increment this test lost.
 * Its verdict was the same either way, and the rarity argued for neither.
 *
 * ⚠️ Separate slots and not an atomic counter.  A counter answers "how many
 * ran", and what the test means is that EACH thread's destructor ran: with
 * one number, one thread's destructor running twice while the other's never
 * does is indistinguishable from success.  The destructor is handed the
 * value that was stored, so it can say which thread it is being called for
 * without asking anybody.
 */
static volatile int tsd_destructor_seen[TSD_THREADS];

static void
tsd_destructor(void *val)
{
	int id = (int)(long)val - TSD_BASE;

	if (id >= 0 && id < TSD_THREADS)
		tsd_destructor_seen[id] = 1;
}

static void *
thread_tsd(void *arg)
{
	int id = (int)(long)arg;
	pthread_setspecific(tsd_key, (void *)(long)(id + TSD_BASE));
	int val = (int)(long)pthread_getspecific(tsd_key);
	if (val != id + TSD_BASE)
		pass = 0;
	return NULL;
}

static void
test_tsd(void)
{
	pthread_t t1, t2;

	tsd_destructor_seen[0] = 0;
	tsd_destructor_seen[1] = 0;
	pthread_key_create(&tsd_key, tsd_destructor);

	pthread_create(&t1, NULL, thread_tsd, (void *)0);
	pthread_create(&t2, NULL, thread_tsd, (void *)1);
	pthread_join(t1, NULL);
	pthread_join(t2, NULL);

	/*
	 * Both joins have returned, so both threads have finished exiting and
	 * the reads below need no synchronisation of their own.
	 */
	if (tsd_destructor_seen[0] && tsd_destructor_seen[1])
		test_ok("TSD key/get/set/destructor");
	else {
		char buf[80];
		snprintf(buf, sizeof(buf),
			 "destructor not called for thread %s%s%s",
			 tsd_destructor_seen[0] ? "" : "0",
			 (!tsd_destructor_seen[0] && !tsd_destructor_seen[1])
				? " and " : "",
			 tsd_destructor_seen[1] ? "" : "1");
		test_fail("TSD destructor", buf);
	}

	pthread_key_delete(tsd_key);
}

/* ----------------------------------------------------------------
 * Test 5: pthread_once
 * ---------------------------------------------------------------- */

static pthread_once_t once_ctl = PTHREAD_ONCE_INIT;
static int once_count;

static void
once_init(void)
{
	once_count++;
}

static void *
thread_once(void *arg)
{
	pthread_once(&once_ctl, once_init);
	return NULL;
}

static void
test_once(void)
{
	pthread_t t1, t2;

	once_count = 0;
	pthread_create(&t1, NULL, thread_once, NULL);
	pthread_create(&t2, NULL, thread_once, NULL);
	pthread_join(t1, NULL);
	pthread_join(t2, NULL);

	/* Also call from main thread */
	pthread_once(&once_ctl, once_init);

	if (once_count == 1)
		test_ok("pthread_once");
	else {
		char buf[80];
		snprintf(buf, sizeof(buf), "init called %d times", once_count);
		test_fail("pthread_once", buf);
	}
}

/* ----------------------------------------------------------------
 * Test 6: cancel + testcancel
 * ---------------------------------------------------------------- */

static void *
thread_cancel_target(void *arg)
{
	/*
	 * Spin calling testcancel until the main thread sets the
	 * cancel-pending flag.  testcancel will call pthread_exit
	 * once the flag is set.
	 */
	for (;;)
		pthread_testcancel();
	return NULL;
}

static void
test_cancel(void)
{
	pthread_t th;
	void *retval;

	pthread_create(&th, NULL, thread_cancel_target, NULL);

	/* Give target a chance to start */
	thread_switch(MACH_PORT_NULL, SWITCH_OPTION_DEPRESS, 10);

	pthread_cancel(th);
	pthread_join(th, &retval);

	/*
	 * When testcancel fires it calls pthread_exit(0),
	 * so retval should be 0 (== PTHREAD_CANCELED in our impl).
	 */
	if (retval == (void *)0)
		test_ok("cancel/testcancel");
	else
		test_fail("cancel/testcancel", "unexpected retval");
}

/* ----------------------------------------------------------------
 * Test 7: stacksize attribute
 * ---------------------------------------------------------------- */

static void
test_stacksize_attr(void)
{
	pthread_attr_t attr;
	size_t sz;

	pthread_attr_init(&attr);

	/* Default should be _PTHREAD_DEFAULT_STACKSIZE (64K) */
	pthread_attr_getstacksize(&attr, &sz);
	if (sz != 0x10000) {
		test_fail("stacksize default", "unexpected default size");
		return;
	}

	/* Set to 128K */
	if (pthread_attr_setstacksize(&attr, 0x20000) != 0) {
		test_fail("stacksize set 128K", "setstacksize failed");
		return;
	}
	pthread_attr_getstacksize(&attr, &sz);
	if (sz != 0x20000) {
		test_fail("stacksize get 128K", "wrong value after set");
		return;
	}

	/* Non-power-of-two should fail */
	if (pthread_attr_setstacksize(&attr, 0x18000) == 0) {
		test_fail("stacksize non-pow2", "should have failed");
		return;
	}

	/* Too small should fail */
	if (pthread_attr_setstacksize(&attr, 0x1000) == 0) {
		test_fail("stacksize too small", "should have failed");
		return;
	}

	pthread_attr_destroy(&attr);
	test_ok("stacksize attr");
}

/* ----------------------------------------------------------------
 * Test 8: read-write lock
 *
 * #1124: one writer added one to a number 500 times and three readers looked
 * at it, so that a lock which kept nobody out counted 500 as well.  Now two
 * writers add to two numbers, and yield between the one and the other now and
 * then, where whoever the lock lets in finds them apart; and what a held lock
 * answers -- a reader lets another in and no writer, a writer nobody -- is
 * asked by a thread that does not hold it.
 * ---------------------------------------------------------------- */

#define NRW_READERS	3
#define NRW_WRITERS	2
#define NRW_ITERS	500
#define NRW_YIELD	16	/* a yield with the lock held, one in so many */

static pthread_rwlock_t test_rwlock;
static volatile int rwlock_a, rwlock_b;
static volatile int rwlock_readers_in, rwlock_writers_in;
static volatile int rwlock_beside;	/* holders that found one too many */
static volatile int rwlock_refused;	/* calls that did not answer 0 */

static void
rwlock_yield(int i)
{
	if (i % NRW_YIELD == 0)
		(void) thread_switch(MACH_PORT_NULL, SWITCH_OPTION_NONE, 0);
}

static void *
thread_rwlock_reader(void *arg)
{
	int i, a;

	for (i = 0; i < NRW_ITERS; i++) {
		if (pthread_rwlock_rdlock(&test_rwlock) != 0)
			(void) __sync_add_and_fetch(&rwlock_refused, 1);
		(void) __sync_add_and_fetch(&rwlock_readers_in, 1);
		a = rwlock_a;
		rwlock_yield(i);
		if (rwlock_writers_in != 0 || a != rwlock_b)
			(void) __sync_add_and_fetch(&rwlock_beside, 1);
		(void) __sync_sub_and_fetch(&rwlock_readers_in, 1);
		if (pthread_rwlock_unlock(&test_rwlock) != 0)
			(void) __sync_add_and_fetch(&rwlock_refused, 1);
	}
	return NULL;
}

static void *
thread_rwlock_writer(void *arg)
{
	int i;

	for (i = 0; i < NRW_ITERS; i++) {
		if (pthread_rwlock_wrlock(&test_rwlock) != 0)
			(void) __sync_add_and_fetch(&rwlock_refused, 1);
		if (__sync_add_and_fetch(&rwlock_writers_in, 1) != 1 ||
		    rwlock_readers_in != 0)
			(void) __sync_add_and_fetch(&rwlock_beside, 1);
		rwlock_a++;
		rwlock_yield(i);
		rwlock_b++;
		(void) __sync_sub_and_fetch(&rwlock_writers_in, 1);
		if (pthread_rwlock_unlock(&test_rwlock) != 0)
			(void) __sync_add_and_fetch(&rwlock_refused, 1);
	}
	return NULL;
}

/* What the lock answers to one that would read, and to one that would write. */
static void *
thread_rwlock_try(void *arg)
{
	int *rc = arg;

	rc[0] = pthread_rwlock_tryrdlock(&test_rwlock);
	if (rc[0] == 0)
		(void) pthread_rwlock_unlock(&test_rwlock);
	rc[1] = pthread_rwlock_trywrlock(&test_rwlock);
	if (rc[1] == 0)
		(void) pthread_rwlock_unlock(&test_rwlock);
	return NULL;
}

static int
rwlock_answers(int rd, int wr, const char *held)
{
	pthread_t th;
	int rc[2] = { -1, -1 };
	char buf[96];

	if (pthread_create(&th, NULL, thread_rwlock_try, rc) != 0) {
		test_fail("rwlock", "pthread_create failed");
		return 0;
	}
	(void) pthread_join(th, NULL);
	if (rc[0] == rd && rc[1] == wr)
		return 1;
	snprintf(buf, sizeof(buf), "%s, a try to read answered %d and one to "
		 "write %d, not %d and %d", held, rc[0], rc[1], rd, wr);
	test_fail("rwlock", buf);
	return 0;
}

static void
test_rwlock_func(void)
{
	pthread_t readers[NRW_READERS], writers[NRW_WRITERS];
	int i, ok;

	pthread_rwlock_init(&test_rwlock, NULL);

	(void) pthread_rwlock_rdlock(&test_rwlock);
	ok = rwlock_answers(0, EBUSY, "held to read");
	(void) pthread_rwlock_unlock(&test_rwlock);
	(void) pthread_rwlock_wrlock(&test_rwlock);
	ok = ok && rwlock_answers(EBUSY, EBUSY, "held to write");
	(void) pthread_rwlock_unlock(&test_rwlock);
	if (!ok || !rwlock_answers(0, 0, "held by nobody"))
		return;

	for (i = 0; i < NRW_WRITERS; i++)
		pthread_create(&writers[i], NULL, thread_rwlock_writer, NULL);
	for (i = 0; i < NRW_READERS; i++)
		pthread_create(&readers[i], NULL, thread_rwlock_reader, NULL);

	for (i = 0; i < NRW_WRITERS; i++)
		pthread_join(writers[i], NULL);
	for (i = 0; i < NRW_READERS; i++)
		pthread_join(readers[i], NULL);

	if (rwlock_a == NRW_WRITERS * NRW_ITERS && rwlock_b == rwlock_a &&
	    rwlock_beside == 0 && rwlock_refused == 0) {
		test_ok("rwlock (readers+writers)");
	} else {
		char buf[128];
		snprintf(buf, sizeof(buf), "counted %d and %d of %d; %d times "
			 "a holder found one that the lock keeps out; %d calls "
			 "refused", rwlock_a, rwlock_b, NRW_WRITERS * NRW_ITERS,
			 rwlock_beside, rwlock_refused);
		test_fail("rwlock", buf);
	}
	pthread_rwlock_destroy(&test_rwlock);
}

/* ----------------------------------------------------------------
 * Test 9: barrier
 *
 * #1124: only the PTHREAD_BARRIER_SERIAL_THREAD answers were counted, and one
 * that let everybody through as they came gave one as well.  So each thread
 * says that it has arrived before it waits, and none may be let go before all
 * have, a hundred turns one after another.
 * ---------------------------------------------------------------- */

#define NBARRIER	4
#define NBARRIER_TURNS	100

static pthread_barrier_t test_barrier;
static volatile int barrier_arrived[NBARRIER_TURNS];
static volatile int barrier_serial[NBARRIER_TURNS];
static volatile int barrier_early, barrier_refused;

static void *
thread_barrier(void *arg)
{
	int turn, rc;

	for (turn = 0; turn < NBARRIER_TURNS; turn++) {
		(void) __sync_add_and_fetch(&barrier_arrived[turn], 1);
		rc = pthread_barrier_wait(&test_barrier);
		if (barrier_arrived[turn] != NBARRIER)
			(void) __sync_add_and_fetch(&barrier_early, 1);
		if (rc == PTHREAD_BARRIER_SERIAL_THREAD)
			(void) __sync_add_and_fetch(&barrier_serial[turn], 1);
		else if (rc != 0)
			(void) __sync_add_and_fetch(&barrier_refused, 1);
	}
	return NULL;
}

static void
test_barrier_func(void)
{
	pthread_t threads[NBARRIER];
	int i, serial = 0;

	pthread_barrier_init(&test_barrier, NULL, NBARRIER);

	for (i = 0; i < NBARRIER; i++)
		pthread_create(&threads[i], NULL, thread_barrier, NULL);

	for (i = 0; i < NBARRIER; i++)
		pthread_join(threads[i], NULL);

	/* Exactly one thread of each turn should get SERIAL_THREAD */
	for (i = 0; i < NBARRIER_TURNS; i++)
		serial += barrier_serial[i] == 1;
	if (serial == NBARRIER_TURNS && barrier_early == 0 &&
	    barrier_refused == 0)
		test_ok("barrier");
	else {
		char buf[128];
		snprintf(buf, sizeof(buf), "%d of %d turns had one serial "
			 "thread; %d times a thread was let go before all had "
			 "come; %d calls refused", serial, NBARRIER_TURNS,
			 barrier_early, barrier_refused);
		test_fail("barrier", buf);
	}
	pthread_barrier_destroy(&test_barrier);
}

/* ----------------------------------------------------------------
 * Test 10: spinlock
 * ---------------------------------------------------------------- */

#define NSPIN_THREADS 4
#define NSPIN_ITERS   1000

static pthread_spinlock_t test_spinlock;
static int spin_counter;

static void *
thread_spinlock(void *arg)
{
	int i;
	for (i = 0; i < NSPIN_ITERS; i++) {
		pthread_spin_lock(&test_spinlock);
		spin_counter++;
		pthread_spin_unlock(&test_spinlock);
	}
	return NULL;
}

static void
test_spinlock_func(void)
{
	pthread_t threads[NSPIN_THREADS];
	int i;
	int expected = NSPIN_THREADS * NSPIN_ITERS;

	spin_counter = 0;
	pthread_spin_init(&test_spinlock, 0);

	for (i = 0; i < NSPIN_THREADS; i++)
		pthread_create(&threads[i], NULL, thread_spinlock, NULL);

	for (i = 0; i < NSPIN_THREADS; i++)
		pthread_join(threads[i], NULL);

	if (spin_counter == expected)
		test_ok("spinlock");
	else {
		char buf[80];
		snprintf(buf, sizeof(buf), "counter=%d expected=%d",
			 spin_counter, expected);
		test_fail("spinlock", buf);
	}
	pthread_spin_destroy(&test_spinlock);
}

/* ----------------------------------------------------------------
 * Test 11: thread-safe errno
 * ---------------------------------------------------------------- */

static int errno_ok;

static void *
thread_errno(void *arg)
{
	int id = (int)(long)arg;

	/* Set errno to a unique value per thread */
	errno = 100 + id;

	/* Yield to let other thread run */
	thread_switch(MACH_PORT_NULL, SWITCH_OPTION_DEPRESS, 10);

	/* Verify our errno wasn't clobbered */
	if (errno != 100 + id)
		errno_ok = 0;
	return NULL;
}

static void
test_errno_threadsafe(void)
{
	pthread_t t1, t2;

	errno_ok = 1;
	pthread_create(&t1, NULL, thread_errno, (void *)1);
	pthread_create(&t2, NULL, thread_errno, (void *)2);
	pthread_join(t1, NULL);
	pthread_join(t2, NULL);

	if (errno_ok)
		test_ok("thread-safe errno");
	else
		test_fail("thread-safe errno", "errno clobbered across threads");
}

/* ----------------------------------------------------------------
 * Test 12: mutex ERRORCHECK type
 * ---------------------------------------------------------------- */

static void
test_mutex_errorcheck(void)
{
	pthread_mutex_t mtx;
	pthread_mutexattr_t attr;
	int rc;

	pthread_mutexattr_init(&attr);
	pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_ERRORCHECK);
	pthread_mutex_init(&mtx, &attr);
	pthread_mutexattr_destroy(&attr);

	rc = pthread_mutex_lock(&mtx);
	if (rc != 0) {
		test_fail("errorcheck first lock", "unexpected error");
		return;
	}

	/* Re-lock should return EDEADLK, not deadlock */
	rc = pthread_mutex_lock(&mtx);
	if (rc != EDEADLK) {
		char buf[80];
		snprintf(buf, sizeof(buf), "expected EDEADLK(%d), got %d",
			 EDEADLK, rc);
		test_fail("errorcheck re-lock", buf);
		pthread_mutex_unlock(&mtx);
		pthread_mutex_destroy(&mtx);
		return;
	}

	pthread_mutex_unlock(&mtx);
	pthread_mutex_destroy(&mtx);
	test_ok("mutex ERRORCHECK");
}

/* ----------------------------------------------------------------
 * Test 13: mutex RECURSIVE type
 * ---------------------------------------------------------------- */

static void
test_mutex_recursive(void)
{
	pthread_mutex_t mtx;
	pthread_mutexattr_t attr;
	int i, rc;

	pthread_mutexattr_init(&attr);
	pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
	pthread_mutex_init(&mtx, &attr);
	pthread_mutexattr_destroy(&attr);

	/* Lock 5 times recursively */
	for (i = 0; i < 5; i++) {
		rc = pthread_mutex_lock(&mtx);
		if (rc != 0) {
			char buf[80];
			snprintf(buf, sizeof(buf), "lock %d failed rc=%d", i, rc);
			test_fail("recursive lock", buf);
			pthread_mutex_destroy(&mtx);
			return;
		}
	}

	/* Unlock 5 times — all should succeed */
	for (i = 0; i < 5; i++) {
		rc = pthread_mutex_unlock(&mtx);
		if (rc != 0) {
			char buf[80];
			snprintf(buf, sizeof(buf), "unlock %d failed rc=%d", i, rc);
			test_fail("recursive unlock", buf);
			pthread_mutex_destroy(&mtx);
			return;
		}
	}

	/* Verify fully unlocked: trylock should succeed */
	rc = pthread_mutex_trylock(&mtx);
	if (rc != 0) {
		test_fail("recursive fully unlocked", "trylock failed after full unlock");
		pthread_mutex_destroy(&mtx);
		return;
	}
	pthread_mutex_unlock(&mtx);

	pthread_mutex_destroy(&mtx);
	test_ok("mutex RECURSIVE");
}

/* ----------------------------------------------------------------
 * Test 14: mutex timedlock (timeout)
 * ---------------------------------------------------------------- */

static pthread_mutex_t timedlock_mtx;

/*
 * #393: this test needs the holder to provably own the mutex while the prober
 * runs, so the prober exercises the CONTENDED path -- the only one that ever
 * consults the deadline (POSIX: an uncontended timedlock succeeds without
 * looking at abstime, so a free mutex legitimately returns 0).
 *
 * It used to arrange that with thread_switch(DEPRESS, ms) on both sides, which
 * is a scheduler hint, not synchronisation: DEPRESS lowers the caller's
 * priority and yields, it does not block for the given time.  On UP that
 * happened to hand the CPU to the holder and the test passed.  On SMP the
 * prober has its own CPU and yields to nobody, so it raced ahead and probed a
 * mutex the holder had not taken yet -- and timedlock correctly returned 0.
 *
 * These two flags make the ordering explicit and total, so the test asserts the
 * timeout and nothing about the scheduler or the CPU count.  One condvar serves
 * two predicates, hence broadcast rather than signal.
 */
static pthread_mutex_t hs_mtx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  hs_cv  = PTHREAD_COND_INITIALIZER;
static int	       holder_locked;	/* holder -> prober: mutex is taken */
static int	       probe_done;	/* prober -> holder: you may release */

static void *
thread_timedlock_holder(void *arg)
{
	pthread_mutex_lock(&timedlock_mtx);

	/* Publish that the mutex is taken, then keep holding it until the
	 * prober says it is done -- so the probe cannot miss the contention in
	 * either direction. */
	pthread_mutex_lock(&hs_mtx);
	holder_locked = 1;
	pthread_cond_broadcast(&hs_cv);
	while (!probe_done)
		pthread_cond_wait(&hs_cv, &hs_mtx);
	pthread_mutex_unlock(&hs_mtx);

	pthread_mutex_unlock(&timedlock_mtx);
	return NULL;
}

static void
test_mutex_timedlock(void)
{
	struct timespec deadline;
	int rc;

	pthread_mutex_init(&timedlock_mtx, NULL);

	/* Test 1: timedlock on uncontended mutex — should succeed */
	rc = getclock(TIMEOFDAY, &deadline);
	if (rc != 0) {
		char		buf[128];
		mach_port_t	host = mach_host_self();
		mach_port_t	clk = MACH_PORT_NULL;
		kern_return_t	kr;

		/* getclock() collapses three kernel refusals into one errno.
		 * Ask the same question again here, where the answer can be
		 * printed: HOST_NULL, a clock_id out of range and a clock with
		 * no operations are three different bugs. */
		kr = host_get_clock_service(host, REALTIME_CLOCK, &clk);
		/* ⚠️ Two short lines, not one long one: libmach's printf
		 * flushes at 128 characters, so a diagnostic that runs past
		 * that is delivered in pieces. */
		printf("  clock: host 0x%x, hgcs 0x%x, port 0x%x\n",
		       (unsigned)host, (unsigned)kr, (unsigned)clk);
		snprintf(buf, sizeof(buf), "getclock %d (ENXIO %d, EIO %d)",
			 rc, ENXIO, EIO);
		test_fail("timedlock uncontended", buf);
		pthread_mutex_destroy(&timedlock_mtx);
		return;
	}
	deadline.tv_sec += 5;
	rc = pthread_mutex_timedlock(&timedlock_mtx, &deadline);
	if (rc != 0) {
		test_fail("timedlock uncontended", "unexpected error");
		pthread_mutex_destroy(&timedlock_mtx);
		return;
	}
	pthread_mutex_unlock(&timedlock_mtx);

	/* Test 2: timedlock with expired deadline — should return ETIMEDOUT */
	pthread_t holder;
	holder_locked = 0;
	probe_done = 0;
	pthread_create(&holder, NULL, thread_timedlock_holder, NULL);

	/* Wait until the holder provably owns the mutex (#393) — never assume a
	 * yield handed it the CPU. */
	pthread_mutex_lock(&hs_mtx);
	while (!holder_locked)
		pthread_cond_wait(&hs_cv, &hs_mtx);
	pthread_mutex_unlock(&hs_mtx);

	/* Set deadline in the past */
	deadline.tv_sec = 0;
	deadline.tv_nsec = 0;
	rc = pthread_mutex_timedlock(&timedlock_mtx, &deadline);

	/* Release the holder before judging rc: on the failure path we still
	 * join it below, and a holder parked on probe_done would wedge there. */
	pthread_mutex_lock(&hs_mtx);
	probe_done = 1;
	pthread_cond_broadcast(&hs_cv);
	pthread_mutex_unlock(&hs_mtx);

	if (rc != ETIMEDOUT) {
		char buf[80];
		snprintf(buf, sizeof(buf), "expected ETIMEDOUT(%d), got %d",
			 ETIMEDOUT, rc);
		test_fail("timedlock expired", buf);
		pthread_join(holder, NULL);
		pthread_mutex_destroy(&timedlock_mtx);
		return;
	}

	pthread_join(holder, NULL);
	pthread_mutex_destroy(&timedlock_mtx);
	test_ok("mutex timedlock");
}

/* ----------------------------------------------------------------
 * TSC timing for the two benchmarks below (#523)
 * ---------------------------------------------------------------- */

/*
 * 🔴 THE WHOLE COUNTER.  `rdtsc' returns 64 bits in EDX:EAX and both of
 * these benchmarks used to read `"=a"(start)' -- EAX alone, the high half
 * discarded.  That is a difference modulo 2^32, which at 3.9 GHz wraps every
 * 1.1 seconds, and a wrapped value is indistinguishable from a small one.
 *
 * ⚠️ [18] on i386 was wrapping, and reported i386 as 110x slower than x86-64
 * at creating a thread.  The number was believed long enough to be written
 * down.  What settled it was not reading the assembly: it was cutting the
 * loop count from 1000 to 100 and finding the reported TOTAL unchanged --
 * 983,177,000 against 921,955,771.  🔑 A total that does not scale with the
 * iteration count is not a time, whatever the explanation.
 *
 * [15] was never near the wrap, because its loop is short.  It is fixed in
 * the same pass anyway: it is the same instruction with the same defect, and
 * what keeps it safe is an iteration count, which is a thing somebody edits.
 */
static unsigned long long
tsc_now(void)
{
	unsigned int lo, hi;

	__asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
	return ((unsigned long long)hi << 32) | lo;
}

/*
 * One line of the two benchmarks below, so the printing rule lives once.
 *
 * 🔑 `total / n' IS A PLAIN 64-BIT DIVIDE, and on i386 that is a call to
 * __udivdi3 which this tree links no libgcc for.  It resolves anyway: #415
 * wrote that helper, MIT and ours, and libmach compiles the KERNEL's copy
 * rather than keeping a second one -- see the comment at
 * lib/libmach/CMakeLists.txt around the divide64.c line.  Confirmed from the
 * archive and not from the CMake:
 *
 *	nm libmach.a -> 00000000 T __udivdi3
 *
 * ⚠️ I wrote a shift-and-scale loop here first, to avoid a helper that was
 * already present and already linked.  The rule about libgcc is real; the
 * conclusion that the divide would not link was not checked.
 *
 * The 32-bit cast is checked rather than assumed, because an unrepresentable
 * value quietly narrowed is the entire subject of #523 and it would be a poor
 * joke to reintroduce it at the printf.  doprnt.c reads no `l' length
 * modifier for integers, so %llu is not available to say it any other way.
 */
static void
print_per_iter(const char *what, int n, unsigned long long total)
{
	unsigned long long	per = total / (unsigned int)n;

	if ((per >> 32) != 0)
		printf("  [%d] %s: %d iters, and the cost per iteration does "
		       "not fit the 32 bits this printf can show\n",
		       ++test_num, what, n);
	else
		printf("  [%d] %s: %d iters, %u cycles/pair\n",
		       ++test_num, what, n, (unsigned int)per);
}

/* ----------------------------------------------------------------
 * Test 15: mutex fast-path benchmark
 * ---------------------------------------------------------------- */

static void
test_mutex_bench(void)
{
	pthread_mutex_t bench_mtx = PTHREAD_MUTEX_INITIALIZER;
	unsigned long long start, end;
	int i;
	int n = 100000;

	start = tsc_now();
	for (i = 0; i < n; i++) {
		pthread_mutex_lock(&bench_mtx);
		pthread_mutex_unlock(&bench_mtx);
	}
	end = tsc_now();

	print_per_iter("mutex uncontended", n, end - start);
}

/* ----------------------------------------------------------------
 * Test 16: thread name kernel propagation
 * ---------------------------------------------------------------- */

/* Declared in <mach/mach_traps.h>, already included above (#426). */

static void *
thread_set_own_name(void *arg)
{
	int rc = pthread_setname_np(pthread_self(), "worker-1");
	return (void *)(long)rc;
}

static void
test_thread_name_kernel(void)
{
	kern_return_t kr;

	/* Direct trap call — set name on current thread */
	kr = mach_thread_set_name("main-thread");
	if (kr != KERN_SUCCESS) {
		char buf[80];
		snprintf(buf, sizeof(buf), "trap returned %d", kr);
		test_fail("thread name kernel (direct)", buf);
		return;
	}

	/*
	 * #763: a name longer than the kernel's field is cut, and only an
	 * address the kernel cannot read is refused.  copyinstr() fails on
	 * both, on both targets, and tells them apart by how much it took;
	 * the trap must not take the one for the other.
	 */
	kr = mach_thread_set_name("a-name-longer-than-fifteen");
	if (kr != KERN_SUCCESS) {
		char buf[80];
		snprintf(buf, sizeof(buf), "a 26-character name: trap returned "
			 "%d, the cut wanted", kr);
		test_fail("thread name kernel (long)", buf);
		return;
	}
	{
		vm_address_t	page = 0;
		kern_return_t	pkr;

		pkr = vm_allocate(mach_task_self(), &page, vm_page_size, TRUE);
		if (pkr == KERN_SUCCESS)
			pkr = vm_protect(mach_task_self(), page, vm_page_size,
					 FALSE, VM_PROT_NONE);
		if (pkr != KERN_SUCCESS) {
			char buf[80];
			snprintf(buf, sizeof(buf), "no unreadable page to ask "
				 "with: kr=%d", pkr);
			test_fail("thread name kernel (unreadable)", buf);
			return;
		}
		kr = mach_thread_set_name((const char *)page);
		(void) vm_deallocate(mach_task_self(), page, vm_page_size);
		if (kr != KERN_INVALID_ADDRESS) {
			char buf[80];
			snprintf(buf, sizeof(buf), "a name on an unreadable "
				 "page: trap returned %d", kr);
			test_fail("thread name kernel (unreadable)", buf);
			return;
		}
	}
	/*
	 * And mach_print's half, which only the log can show: 300 characters,
	 * of which the kernel prints 255 and says where it cut (#763).
	 */
	{
		static char	line[301];
		int		i;

		snprintf(line, sizeof(line), "pthread_test: 300 characters "
			 "through mach_print (#763) ");
		for (i = (int)strlen(line); i < 300; i++)
			line[i] = '.';
		line[300] = '\0';
		mach_print(line);
	}

	/* Verify userspace side still works after trap */
	char readback[16];
	pthread_setname_np(pthread_self(), "test-main");
	pthread_getname_np(pthread_self(), readback, sizeof(readback));
	if (readback[0] != 't' || readback[5] != 'm') {
		test_fail("thread name kernel (readback)", readback);
		return;
	}

	/* Test from child thread — pthread_setname_np should call the trap */
	pthread_t th;
	void *retval;
	pthread_create(&th, NULL, thread_set_own_name, NULL);
	pthread_join(th, &retval);
	if ((int)(long)retval != 0) {
		test_fail("thread name kernel (child)", "setname_np failed in child");
		return;
	}

	test_ok("thread name kernel");
}

/* ----------------------------------------------------------------
 * Test 17: per-thread signals (sigmask + kill + sigwait)
 * ---------------------------------------------------------------- */

static void *
thread_sigwait(void *arg)
{
	sigset_t wait_set;
	int sig;

	sigemptyset(&wait_set);
	sigaddset(&wait_set, SIGUSR1);

	/* Block until SIGUSR1 arrives */
	int rc = sigwait(&wait_set, &sig);
	if (rc != 0)
		return (void *)(long)-1;
	return (void *)(long)sig;
}

static void
test_signals(void)
{
	sigset_t set, old;
	int rc;

	/* Test 1: pthread_sigmask SIG_BLOCK / SIG_UNBLOCK */
	sigemptyset(&set);
	sigaddset(&set, SIGUSR1);
	rc = pthread_sigmask(SIG_BLOCK, &set, &old);
	if (rc != 0) {
		test_fail("sigmask block", "unexpected error");
		return;
	}
	/* old should be 0 (no signals blocked initially) */
	if (old != 0) {
		test_fail("sigmask old", "expected empty old mask");
		return;
	}
	/* Read back current mask */
	rc = pthread_sigmask(SIG_BLOCK, (sigset_t *)NULL, &old);
	if (rc != 0 || !sigismember(&old, SIGUSR1)) {
		test_fail("sigmask readback", "SIGUSR1 not in mask");
		return;
	}
	/* Unblock */
	rc = pthread_sigmask(SIG_UNBLOCK, &set, (sigset_t *)NULL);
	if (rc != 0) {
		test_fail("sigmask unblock", "unexpected error");
		return;
	}

	/* Test 2: pthread_kill(self, 0) — validity check */
	rc = pthread_kill(pthread_self(), 0);
	if (rc != 0) {
		test_fail("kill sig=0", "validity check failed");
		return;
	}

	/* Test 3: pthread_kill + sigwait across threads */
	pthread_t th;
	void *retval;
	pthread_create(&th, NULL, thread_sigwait, NULL);

	/* Give the waiter time to block in sigwait */
	thread_switch(MACH_PORT_NULL, SWITCH_OPTION_DEPRESS, 10);

	/* Send SIGUSR1 to the waiting thread */
	rc = pthread_kill(th, SIGUSR1);
	if (rc != 0) {
		test_fail("kill SIGUSR1", "pthread_kill failed");
		pthread_join(th, NULL);
		return;
	}

	pthread_join(th, &retval);
	if ((int)(long)retval != SIGUSR1) {
		char buf[80];
		snprintf(buf, sizeof(buf), "expected sig=%d, got %d",
			 SIGUSR1, (int)(long)retval);
		test_fail("sigwait result", buf);
		return;
	}

	test_ok("per-thread signals");
}

/* ----------------------------------------------------------------
 * Test 18: thread pool benchmark (create/join cycles)
 * ---------------------------------------------------------------- */

static void *
thread_noop(void *arg)
{
	return NULL;
}

static void
test_thread_pool_bench(void)
{
	unsigned long long start, end;
	int i;
	int n = 1000;
	pthread_t th;

	/* Warm up the pool with a few create/join cycles */
	for (i = 0; i < 4; i++) {
		pthread_create(&th, NULL, thread_noop, NULL);
		pthread_join(th, NULL);
	}

	/* Benchmark: create+join with thread pool active */
	start = tsc_now();
	for (i = 0; i < n; i++) {
		pthread_create(&th, NULL, thread_noop, NULL);
		pthread_join(th, NULL);
	}
	end = tsc_now();

	print_per_iter("create/join (pooled)", n, end - start);
}

/* ----------------------------------------------------------------
 * Test: pthread_timedjoin_np (#156)
 *
 * Two checks:
 *   a) timeout fires when the joinee is still alive
 *   b) success after the joinee terminates
 * ---------------------------------------------------------------- */

/*
 * #425: check (a) only means something while the joinee is still ALIVE -- a
 * timedjoin of a thread that has already terminated harvests it and returns 0
 * without ever consulting the deadline, exactly as an uncontended timedlock
 * legitimately returns 0.  So the joinee has to be provably running, and
 * thread_switch(DEPRESS, 200) cannot arrange that: it is a scheduler hint, not
 * a sleep.  thread_depress_priority() lowers the caller's priority and arms a
 * timer to restore it (kern/syscall_subr.c) -- the thread stays runnable and
 * merely runs last, so with a processor of its own the "slow" joinee ran
 * straight to completion.
 *
 * That made the check a measurement of the processor's clock: it won the race
 * at 3.99 GHz and lost it at 1.40 GHz, four runs out of four.
 *
 * This is the correction #393 already made to test 14, applied there and not
 * here.  The two flags below make the ordering explicit and total, so the
 * check asserts the timeout and nothing about the scheduler or the CPU count.
 */
static pthread_mutex_t tj_mtx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  tj_cv  = PTHREAD_COND_INITIALIZER;
static int	       tj_running;	/* joinee -> main: I am alive */
static int	       tj_may_exit;	/* main -> joinee: you may finish */

static void *
timedjoin_joinee(void *arg)
{
	(void)arg;

	pthread_mutex_lock(&tj_mtx);
	tj_running = 1;
	pthread_cond_broadcast(&tj_cv);
	while (!tj_may_exit)
		pthread_cond_wait(&tj_cv, &tj_mtx);
	pthread_mutex_unlock(&tj_mtx);

	return (void *)0x42424242;
}

static void
test_timedjoin_np(void)
{
	pthread_t t;
	struct timespec deadline;
	void *retval = NULL;
	int rc;

	tj_running = 0;
	tj_may_exit = 0;

	if (pthread_create(&t, NULL, timedjoin_joinee, NULL) != 0) {
		test_fail("timedjoin_np", "pthread_create failed");
		return;
	}

	/* Wait until the joinee provably exists -- never assume a yield handed
	 * it the CPU (#393). */
	pthread_mutex_lock(&tj_mtx);
	while (!tj_running)
		pthread_cond_wait(&tj_cv, &tj_mtx);
	pthread_mutex_unlock(&tj_mtx);

	/* (a) Past deadline, joinee alive → must return ETIMEDOUT immediately. */
	deadline.tv_sec = 0;
	deadline.tv_nsec = 0;
	rc = pthread_timedjoin_np(t, NULL, &deadline);

	/* Release the joinee before judging rc: on the failure path it would
	 * otherwise stay parked on tj_may_exit for ever. */
	pthread_mutex_lock(&tj_mtx);
	tj_may_exit = 1;
	pthread_cond_broadcast(&tj_cv);
	pthread_mutex_unlock(&tj_mtx);

	if (rc != ETIMEDOUT) {
		char buf[80];
		snprintf(buf, sizeof(buf), "(a) expected ETIMEDOUT(%d), got %d",
			 ETIMEDOUT, rc);
		test_fail("timedjoin_np", buf);
		/* Join only if (a) did NOT already harvest the thread.  A
		 * pthread_t whose join succeeded describes a stack that has
		 * gone back on the free list, and joining it a second time
		 * reads recycled bytes: if they still look like a joinable
		 * thread, the join parks on the joiners futex with no timeout
		 * and never returns.  A failing test that wedges the machine
		 * reports nothing at all. */
		if (rc != 0)
			pthread_join(t, NULL);
		return;
	}

	/* (b) Generous deadline → succeed once the joinee finishes.
	 *
	 * `deadline' still holds the expired {0,0} from (a).  A getclock that
	 * fails silently would leave it there, +5 would name five seconds
	 * after the epoch, and the join would report ETIMEDOUT the instant it
	 * was called -- a wrong answer indistinguishable from a real timeout.
	 * That is the defect this file was already carrying in four places
	 * inside libpthreads; the test must not carry it too. */
	rc = getclock(TIMEOFDAY, &deadline);
	if (rc != 0) {
		char buf[80];
		snprintf(buf, sizeof(buf),
			 "(b) getclock(TIMEOFDAY) returned %d (ENXIO %d, EIO %d)",
			 rc, ENXIO, EIO);
		test_fail("timedjoin_np", buf);
		return;
	}
	deadline.tv_sec += 5;
	rc = pthread_timedjoin_np(t, &retval, &deadline);
	if (rc != 0 || retval != (void *)0x42424242) {
		char buf[96];
		/* Name both halves: a join that timed out and a join that
		 * harvested the wrong value are different defects, and one
		 * message for the two cannot tell them apart. */
		snprintf(buf, sizeof(buf),
			 "(b) rc %d (want 0), retval %p (want 0x42424242)",
			 rc, retval);
		test_fail("timedjoin_np", buf);
		return;
	}

	test_ok("pthread_timedjoin_np");
}

/* ----------------------------------------------------------------
 * Test: pthread_setschedprio (#153)
 * ---------------------------------------------------------------- */

static void
test_setschedprio(void)
{
	pthread_t			self = pthread_self();
	struct sched_param		p;
	policy_timeshare_info_data_t	ti;
	mach_msg_type_number_t		cnt = POLICY_TIMESHARE_INFO_COUNT;
	int				policy, rc, target;

	/* Negative priority must be rejected up front. */
	if (pthread_setschedprio(self, -1) != EINVAL) {
		test_fail("setschedprio", "negative prio not rejected");
		return;
	}

	/* A wildly out-of-range priority must be rejected by the kernel. */
	if (pthread_setschedprio(self, 1000000) != EINVAL) {
		test_fail("setschedprio", "huge prio not rejected");
		return;
	}

	/*
	 * Pick a kernel-valid priority by reading the thread's current
	 * base priority: in Mach a thread may only lower its priority
	 * (numerically >= its max_priority), and the absolute range is
	 * NRQS-dependent, so re-applying the current value is the only
	 * portable "always valid" choice.
	 */
	target = -1;
	if (thread_info(mach_thread_self(), THREAD_SCHED_TIMESHARE_INFO,
			(thread_info_t)&ti, &cnt) == KERN_SUCCESS)
		target = ti.base_priority;
	if (target < 0) {
		test_fail("setschedprio", "could not read current priority");
		return;
	}

	rc = pthread_setschedprio(self, target);
	if (rc != 0) {
		char buf[80];
		snprintf(buf, sizeof(buf), "valid prio %d rc=%d", target, rc);
		test_fail("setschedprio", buf);
		return;
	}
	if (pthread_getschedparam(self, &policy, &p) != 0 ||
	    p.sched_priority != target) {
		test_fail("setschedprio", "getschedparam mismatch");
		return;
	}

	test_ok("pthread_setschedprio");
}

/* ----------------------------------------------------------------
 * Test: pthread_setschedparam / getschedparam round-trip (#273)
 * ---------------------------------------------------------------- */

static void
test_setschedparam(void)
{
	pthread_t		self = pthread_self();
	struct sched_param	p;
	int			policy, rc;

	/* The default policy must now be SCHED_OTHER (timeshare), matching
	 * the policy the kernel actually runs threads under (#273). */
	if (pthread_getschedparam(self, &policy, &p) != 0) {
		test_fail("setschedparam", "getschedparam failed");
		return;
	}
	if (policy != SCHED_OTHER) {
		char buf[80];
		snprintf(buf, sizeof(buf), "default policy %d != SCHED_OTHER",
			 policy);
		test_fail("setschedparam", buf);
		return;
	}

	/* NULL param and a bogus policy must both be rejected. */
	if (pthread_setschedparam(self, SCHED_OTHER, NULL) != EINVAL) {
		test_fail("setschedparam", "NULL param not rejected");
		return;
	}
	if (pthread_setschedparam(self, 999, &p) != EINVAL) {
		test_fail("setschedparam", "bogus policy not rejected");
		return;
	}

	/* Re-applying the current policy + base priority must take effect
	 * (write-through, not the old no-op stub) and be observable. */
	rc = pthread_setschedparam(self, SCHED_OTHER, &p);
	if (rc != 0) {
		char buf[80];
		snprintf(buf, sizeof(buf), "SCHED_OTHER apply rc=%d", rc);
		test_fail("setschedparam", buf);
		return;
	}
	if (pthread_getschedparam(self, &policy, &p) != 0 ||
	    policy != SCHED_OTHER) {
		test_fail("setschedparam", "policy not SCHED_OTHER after set");
		return;
	}

	test_ok("pthread_setschedparam");
}

/* ----------------------------------------------------------------
 * Test: FIFO and RR are the processor set's control port's to give (#786)
 *
 * #274 enabled them in the default set for every task, and this test said
 * so.  Since #786 a task asks for them with thread_set_policy() and the
 * set's control port; libpthreads holds no such port, so its answer is
 * POSIX's EPERM -- for the calling thread, which keeps its policy, and for
 * a thread created under them, which is not created at all.
 * ---------------------------------------------------------------- */

static void *
thread_report_policy(void *arg)
{
	int			*out = (int *)arg;	/* [0]=rc [1]=policy */
	struct sched_param	p;
	int			pol = -1;

	out[0] = pthread_getschedparam(pthread_self(), &pol, &p);
	out[1] = pol;
	return NULL;
}

static void
test_explicit_sched(void)
{
	pthread_attr_t		attr;
	pthread_t		th;
	struct sched_param	p;
	int			policy, after = -1, rc_rr, rc_fifo, rc_create;
	int			report[2] = { -1, -1 };

	pthread_getschedparam(pthread_self(), &policy, &p);
	rc_rr = pthread_setschedparam(pthread_self(), SCHED_RR, &p);
	rc_fifo = pthread_setschedparam(pthread_self(), SCHED_FIFO, &p);
	(void)pthread_getschedparam(pthread_self(), &after, &p);

	/*
	 * And a thread created under RR.  Reuse a kernel-valid base priority
	 * (the current thread's), so that the only thing wrong is the policy.
	 */
	pthread_attr_init(&attr);
	pthread_attr_setinheritsched(&attr, PTHREAD_EXPLICIT_SCHED);
	pthread_attr_setschedpolicy(&attr, SCHED_RR);
	pthread_attr_setschedparam(&attr, &p);
	rc_create = pthread_create(&th, &attr, thread_report_policy, report);
	if (rc_create == 0)
		pthread_join(th, NULL);

	if (rc_rr != EPERM || rc_fifo != EPERM || after != SCHED_OTHER ||
	    rc_create != EPERM) {
		char buf[160];
		snprintf(buf, sizeof(buf), "SCHED_RR rc=%d, SCHED_FIFO rc=%d, "
			 "policy after %d, a create under RR rc=%d (child "
			 "policy %d); EPERM is %d", rc_rr, rc_fifo, after,
			 rc_create, report[1], EPERM);
		test_fail("explicit_sched", buf);
		return;
	}

	test_ok("explicit_sched (FIFO and RR refused with EPERM without the "
		"set's control port, and no thread created under them, #786)");
}

/* ----------------------------------------------------------------
 * Test 24: one block belongs to one caller (#540)
 *
 * 🔥 THE DEFECT THIS ARM EXISTS FOR IS NOT REACHABLE BY A CAMPAIGN.  It was
 * found once in fifty-two boots -- bootstrap relocated pci_scan.so while it
 * had asked for irq_claim_test, because both threads were handed the same
 * sixteen-byte block -- and forty boots straight after it showed nothing.  A
 * green campaign after a fix would be indistinguishable from a green campaign
 * with the defect still in, so the fix has to be verified against something
 * that can provoke it on purpose.
 *
 * 🔑 The check is a PRESENCE, not an absence: a thread stamps its own id into
 * the block it was given and reads it back.  A different id there is not a
 * statistic, it is another thread's write into memory this one owns.
 *
 * ⚠️ On the first collision every thread stops.  The point is already made,
 * and going on means writing through a pointer somebody else has freed --
 * which corrupts the free list and can take the task down before it can say
 * what it saw.
 *
 * 🔴 THIS ARM DETECTS ON A MULTIPROCESSOR ONLY.  At -smp 1 it ran 800000
 * allocations under both accelerators and found nothing, on the same tree
 * where -smp 4 found a collision in the first few hundred.  That is a limit
 * of the instrument and NOT a finding about uniprocessors: the same
 * read-modify-write of a global is still there, and a timer interrupt landing
 * between the two halves is all it takes.  A pass here says nothing about
 * -smp 1, and this comment exists so nobody reads it as though it did.
 * ---------------------------------------------------------------- */

/*
 * ⚠️ THE COUNT IS A COST WHEN THE DEFECT IS ABSENT AND FREE WHEN IT IS
 * PRESENT, because a collision stops every thread.  At 200000 each the arm
 * finished in a fraction of a second while the race was still there, and then,
 * once the allocator was fixed, ran the whole 800000 and ate enough of a TCG
 * boot at -smp 4 that cap_test never reached its verdict.  An instrument that
 * changes the run it is measuring is measuring something else.
 *
 * 🔴 ONE BOOT IS NOT THE UNIT OF EVIDENCE, AND PRETENDING IT IS COST TWO
 * WRONG BOUNDS.  100000 was first chosen against the largest count seen so
 * far, and a later ablated boot ran all of it and reported nothing -- an
 * instrument built not to lie, saying green on a tree with the defect in it.
 *
 * 🔑 Twelve ablated boots under KVM settled it, and the shape of the answer
 * matters more than the rate.  First collision at 7, 17596, 33738, 53734,
 * 68877, 75309, 90739, 98433, and four boots that saw none: spread evenly
 * across the whole range, which is what a CONSTANT HAZARD PER ALLOCATION
 * looks like and not what a tail looks like.  So detection is memoryless,
 * about 1.1 expected collisions per 100000 allocations, and the bound is no
 * longer a guess: P(detect) = 1 - e^-(N/90000).  100000 gives two boots in
 * three; ten boots of a campaign give better than 99.99%.
 *
 * ⚠️ Which is why the bound stays small.  Buying certainty inside one boot
 * costs every boot -- 400000 for 99% -- while the campaign that already runs
 * buys the same certainty for nothing.  The arm reports its own rate so a
 * single green boot is never read as an all-clear.
 *
 * ⚠️ And a third outcome exists: one ablated boot started pthread_test and
 * never reached any verdict, which is the corrupted free list killing the
 * task rather than the detector catching it.  That is evidence FOR the
 * defect, and counting it as a miss would understate the arm.
 */
#define MR_THREADS	4
#define MR_ITERS	25000		/* x MR_THREADS = 100000 allocations */
#define MR_WORDS	4

struct mr_arg {
	unsigned int	idx;
	unsigned int	id;
	unsigned int	iters;		/* how far this thread got */
	unsigned int	shared;		/* two threads published one block */
	unsigned int	overwritten;	/* the stamp came back somebody else's */
	unsigned int	nulls;
};

static volatile int	mr_stop;

/*
 * 🔑 TWO DETECTORS, BECAUSE THE FIRST ONE MISSES HALF OF WHAT IT LOOKS FOR.
 * Reading back a stamp only shows a collision when the other thread wrote
 * between this thread's write and its read; when it writes first, this thread
 * overwrites the evidence and sees its own id.  The ablation showed the cost
 * of that directly -- with the free list unguarded the first collision turned
 * up after 4 allocations under TCG but after 96694 under KVM, against a bound
 * of 100000.  A bound that a real defect clears by three percent is a bound
 * that the next run gets past.
 *
 * So each thread also PUBLISHES the block it is holding, and looks at what
 * the others published.  Two live pointers being equal is not a symptom of
 * the defect, it is the defect, and it does not depend on who wrote first.
 * The slot is cleared before the free, so a pointer that has been given back
 * can never be mistaken for one still held.
 */
static void * volatile	mr_live[MR_THREADS];

static void *
malloc_race_thread(void *arg)
{
	struct mr_arg	*a = (struct mr_arg *)arg;
	unsigned int	i, k;

	for (i = 0; i < MR_ITERS && !mr_stop; i++) {
		volatile unsigned int *p;
		int		 bad = 0, bad_stamp = 0;

		p = (volatile unsigned int *)malloc(MR_WORDS * sizeof(*p));
		if (p == NULL) {
			a->nulls++;
			continue;
		}

		/*
		 * Published before the others are read, and both with full
		 * ordering: if two threads hold this block, whichever of them
		 * scans last is certain to see the other's slot.
		 */
		__atomic_store_n(&mr_live[a->idx], (void *)p, __ATOMIC_SEQ_CST);
		for (k = 0; k < MR_THREADS; k++)
			if (k != a->idx
			    && __atomic_load_n(&mr_live[k], __ATOMIC_SEQ_CST)
			       == (void *)p) {
				a->shared++;
				bad = 1;
			}

		for (k = 0; k < MR_WORDS; k++)
			p[k] = a->id;

		/*
		 * ⚠️ THIS YIELD WAS REMOVED ONCE, ON THE ARGUMENT THAT IT TAKES
		 * THE THREAD OUT OF THE ALLOCATOR RATHER THAN WIDENING THE
		 * WINDOW, AND THE ARGUMENT WAS WRITTEN DOWN AS A FINDING
		 * BEFORE IT WAS MEASURED.  It is not one: 8 of 12 with it, 5
		 * of 9 without, which at these sizes does not tell the two
		 * apart.  It stays because it costs nothing measurable and it
		 * is what keeps the stamp check alive -- without it the stamp
		 * never fires and only the published pointer does, leaving one
		 * detector where there were two.
		 */
		(void) thread_switch(MACH_PORT_NULL, SWITCH_OPTION_DEPRESS, 0);

		for (k = 0; k < MR_WORDS; k++)
			if (p[k] != a->id)
				bad_stamp = 1;
		if (bad_stamp) {
			a->overwritten++;	/* one event, not one per word */
			bad = 1;
		}

		if (bad) {
			mr_stop = 1;
			a->iters = i + 1;
			__atomic_store_n(&mr_live[a->idx], NULL,
					 __ATOMIC_SEQ_CST);
			return NULL;
		}

		__atomic_store_n(&mr_live[a->idx], NULL, __ATOMIC_SEQ_CST);
		free((void *)p);
	}

	a->iters = i;
	return NULL;
}

static void
test_malloc_under_threads(void)
{
	pthread_t	th[MR_THREADS];
	struct mr_arg	a[MR_THREADS];
	unsigned int	i;
	unsigned int	shared = 0, overwritten = 0, nulls = 0, iters = 0;
	char		buf[160];

	mr_stop = 0;
	for (i = 0; i < MR_THREADS; i++) {
		mr_live[i] = NULL;
		a[i].idx = i;
		a[i].id = 0xA5A50000u + i;
		a[i].iters = 0;
		a[i].shared = 0;
		a[i].overwritten = 0;
		a[i].nulls = 0;
	}

	for (i = 0; i < MR_THREADS; i++)
		if (pthread_create(&th[i], NULL, malloc_race_thread,
				   &a[i]) != 0) {
			test_fail("malloc under threads",
				  "pthread_create failed");
			mr_stop = 1;
			while (i-- > 0)
				pthread_join(th[i], NULL);
			return;
		}

	for (i = 0; i < MR_THREADS; i++) {
		pthread_join(th[i], NULL);
		shared += a[i].shared;
		overwritten += a[i].overwritten;
		nulls += a[i].nulls;
		iters += a[i].iters;
	}

	if (shared != 0 || overwritten != 0) {
		snprintf(buf, sizeof(buf),
			 "a block held two owners after %u allocation(s) "
			 "across %d threads — %u seen as two live pointers, "
			 "%u as a stamp read back wrong",
			 iters, MR_THREADS, shared, overwritten);
		test_fail("malloc under threads", buf);
		return;
	}

	printf("  [%d] malloc under threads: %u allocations across %d threads,"
	       " no block had two owners (%u refused) — measured to catch an"
	       " unlocked allocator 2 boots in 3, so one pass is not an"
	       " all-clear\n",
	       ++test_num, iters, MR_THREADS, nulls);
}

/* ----------------------------------------------------------------
 * Test 25: what the lock costs the caller who never contends for it (#540)
 *
 * 🔑 EVERY SINGLE-THREADED PROGRAM IN THE SYSTEM NOW PAYS FOR SERIALISATION
 * IT WILL NEVER NEED, and "an exchange is cheap" is an assertion until it is
 * a number.  One thread, no contention, the same shape as [15] so the two can
 * be read against each other: this is the whole price of #540 on the path
 * that is not the reason for #540.
 *
 * ⚠️ It is a cost per pair and not a percentage, because a percentage would
 * need a baseline from a tree that no longer exists.  To turn it into one,
 * ablate the lock and read this line again on the same machine.
 *
 * 🔴 THAT WAS DONE, AND IT TOOK THREE GOES TO GET AN ANSWER THAT HOLDS.  The
 * lock costs 35 cycles on an uncontended pair: 93 against 58, medians of ten
 * boots with the CPU pinned at 1.4 GHz and boost off.
 *
 * ⚠️ The first answer was 96 against 47 and the second was "no difference at
 * all", and both were the same broken instrument.  This machine has
 * constant_tsc: the counter ticks at a fixed rate while the core moves between
 * 1.4 and 3.0 GHz, so a cycles-per-pair read from it is TIME.  The same line of
 * code measured 93 in one batch and 33 in another, and comparing medians ACROSS
 * batches -- five boots locked, then five ablated -- let the machine's speed
 * into the difference.  🔑 Repetition does not make a comparison valid; it
 * makes an invalid one precise.
 *
 * 🔑 What makes these two numbers comparable is not that there are ten of them.
 * It is that they come from ONE boot each, and that a control run with the flag
 * forced to 1 -- identical code at both points -- measured the two positions as
 * differing by zero across ten boots.  Without that control the difference
 * below could just as well have been the cost of starting a program.
 * ---------------------------------------------------------------- */

/*
 * ⚠️ TWO MEASUREMENTS, AND WHEN EACH IS TAKEN IS THE POINT (#542).  The
 * allocator skips its lock entirely until this task has made a thread, so a
 * bench that runs at the end of pthread_test can only ever see the locked
 * path.  The unlocked one has to be timed before the first pthread_create,
 * and it is: same program, same boot, same machine, which is a far better
 * comparison than two boots of two trees.
 */
static unsigned long long	mb_single_total;
static int			mb_single_n;
static int			mb_single_mt;	/* flag as it stood then */

#define MB_ITERS	100000

static unsigned long long
malloc_bench_run(int n)
{
	unsigned long long	start, end;
	void			*p;
	int			i;

	/* Warm the free list so the bump-pointer and vm_map paths are not
	   what gets measured. */
	p = malloc(32);
	free(p);

	start = tsc_now();
	for (i = 0; i < n; i++) {
		p = malloc(32);
		free(p);
	}
	end = tsc_now();

	return end - start;
}

/* Called first thing in main(), before any thread exists. */
static void
malloc_bench_single(void)
{
	mb_single_mt = _malloc_is_multithreaded();
	mb_single_n = MB_ITERS;
	mb_single_total = malloc_bench_run(MB_ITERS);
}

static void
test_malloc_bench(void)
{
	unsigned long long	locked = malloc_bench_run(MB_ITERS);
	unsigned long long	per_locked = locked / MB_ITERS;
	unsigned long long	per_single = (mb_single_n != 0)
					     ? mb_single_total / (unsigned int)mb_single_n
					     : 0;

	printf("  [%d] malloc/free uncontended: %d iters, %u cycles/pair with"
	       " the lock, %u before this task had a thread\n",
	       ++test_num, MB_ITERS, (unsigned int)per_locked,
	       (unsigned int)per_single);

	/*
	 * 🔑 The flag checked from both sides.  Stuck at one is safe and
	 * silently useless; stuck at zero is #540 again.  A passing boot shows
	 * neither unless something asks.
	 */
	if (mb_single_mt != 0)
		test_fail("allocator fast path",
			  "this task already counted as multithreaded before "
			  "it made a thread — the fast path never runs");
	else if (_malloc_is_multithreaded() == 0)
		test_fail("allocator fast path",
			  "this task made threads and the allocator still "
			  "thinks it is alone — #540 is open again");
	else
		test_ok("allocator fast path off before the first thread, on "
			"after");
}

/* ----------------------------------------------------------------
 * Test 27: what a kernel trap costs against an RPC (#543)
 *
 * 🔑 mach_port_allocate IS THE RIGHT SUBJECT.  It is the most frequent thing a
 * capability system does, it has a real trap (number 72), and until #543 every
 * call built a 36-byte Request, called mach_msg, waited for a 40-byte Reply and
 * unpacked it, while syscall_mach_port_allocate sat compiled in libmach with
 * nobody calling it.
 *
 * ⚠️ THE TWO PATHS CANNOT BE TIMED IN ONE BOOT, and that is the whole
 * difficulty.  With the fast path emitted, the message path is never taken --
 * there is nothing left to compare against.  So the comparison is between two
 * builds, made with and without MIG_TRAP_SKIP=mach_port, which is the shape of
 * measurement that was invalid earlier in this same work: two batches with the
 * machine free to change speed between them.
 *
 * 🔑 What makes it valid here is a CONTROL INSIDE THE EXPERIMENT.  Arms [15]
 * and [25] measure a pthread mutex pair and a malloc/free pair, and neither
 * touches mach_port_allocate.  If those two read the same in both builds, the
 * difference in this arm is the fast path; if they move as well, the machine
 * moved and the run says nothing.  Read all three numbers or none.
 *
 * 🔴 And the clock must be pinned.  This machine has constant_tsc: the counter
 * ticks at a fixed rate while the core moves between 1.4 and 3.0 GHz, so a
 * cycles-per-pair read from it is TIME.  The same line of code has measured 93
 * and 33 on this tree.
 * ---------------------------------------------------------------- */

static void
bench_one(const char *what, int n, unsigned long long total)
{
	print_per_iter(what, n, total);
}

/*
 * 🔴 IT SAYS WHICH CALL FAILED AND WITH WHAT.  The first version printed
 * "task_info did not complete" and returned, which is two defects in one line:
 * a failure with no kern_return_t is a failure nobody can act on, and the early
 * return made task_info's failure hide thread_create's number for the whole
 * batch it was in.  A bench that stops at the first thing that goes wrong
 * measures less than one that carries on and says what went wrong.
 */
static void
bench_failed(const char *what, int done, kern_return_t kr)
{
	char	buf[120];

	snprintf(buf, sizeof(buf),
		 "%s stopped after %d iteration(s), kr=%d (0x%x)",
		 what, done, (int)kr, (unsigned)kr);
	test_fail("trap bench", buf);
}

static void
test_trap_vs_rpc_bench(void)
{
	unsigned long long	start, end;
	mach_port_t		p;
	vm_offset_t		addr;
	kern_return_t		kr = KERN_SUCCESS;
	int			i;

	/*
	 * ── mach_port_allocate + mach_port_destroy ──
	 * The most frequent thing a capability system does.
	 */
	if (mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE,
			       &p) == KERN_SUCCESS)
		(void) mach_port_destroy(mach_task_self(), p);
	start = tsc_now();
	for (i = 0; i < 20000; i++) {
		kr = mach_port_allocate(mach_task_self(),
					MACH_PORT_RIGHT_RECEIVE, &p);
		if (kr != KERN_SUCCESS)
			break;
		kr = mach_port_destroy(mach_task_self(), p);
		if (kr != KERN_SUCCESS)
			break;
	}
	end = tsc_now();
	if (i != 20000)
		bench_failed("mach_port_allocate+destroy", i, kr);
	else
		bench_one("mach_port_allocate+destroy", 20000, end - start);

	/*
	 * ── vm_allocate + vm_deallocate ──
	 * One page, the path malloc itself takes for a large block.
	 */
	addr = 0;
	if (vm_allocate(mach_task_self(), &addr, 4096, TRUE) == KERN_SUCCESS)
		(void) vm_deallocate(mach_task_self(), addr, 4096);
	start = tsc_now();
	for (i = 0; i < 20000; i++) {
		addr = 0;
		kr = vm_allocate(mach_task_self(), &addr, 4096, TRUE);
		if (kr != KERN_SUCCESS)
			break;
		kr = vm_deallocate(mach_task_self(), addr, 4096);
		if (kr != KERN_SUCCESS)
			break;
	}
	end = tsc_now();
	if (i != 20000)
		bench_failed("vm_allocate+deallocate", i, kr);
	else
		bench_one("vm_allocate+deallocate", 20000, end - start);

	/*
	 * ── vm_protect ──
	 * One call per iteration, alternating the protection so nothing is
	 * optimised away and the map entry is really touched.
	 */
	addr = 0;
	if (vm_allocate(mach_task_self(), &addr, 4096, TRUE) != KERN_SUCCESS) {
		test_fail("trap bench", "vm_allocate for the protect bench");
		return;
	}
	start = tsc_now();
	for (i = 0; i < 20000; i++) {
		vm_prot_t prot = (i & 1) ? VM_PROT_READ
					 : (VM_PROT_READ | VM_PROT_WRITE);
		kr = vm_protect(mach_task_self(), addr, 4096, FALSE, prot);
		if (kr != KERN_SUCCESS)
			break;
	}
	end = tsc_now();
	(void) vm_deallocate(mach_task_self(), addr, 4096);
	if (i != 20000)
		bench_failed("vm_protect (one call)", i, kr);
	else
		bench_one("vm_protect (one call)", 20000, end - start);

	/*
	 * ── task_info ──
	 * Read-only, with an out array: the shape where a message has to carry
	 * a reply body back and a trap copies out directly.
	 */
	{
		struct task_basic_info	info;
		mach_msg_type_number_t	cnt;

		start = tsc_now();
		for (i = 0; i < 20000; i++) {
			cnt = TASK_BASIC_INFO_COUNT;
			kr = task_info(mach_task_self(), TASK_BASIC_INFO,
				       (task_info_t)&info, &cnt);
			if (kr != KERN_SUCCESS)
				break;
		}
		end = tsc_now();
		if (i != 20000)
			bench_failed("task_info (one call)", i, kr);
		else
			bench_one("task_info (one call)", 20000, end - start);
	}

	/*
	 * ── thread_create + thread_terminate ──
	 * Far heavier than the rest, so fewer iterations: what is being asked
	 * is what fraction of a costly operation the message path was.
	 */
	{
		mach_port_t	th;
		int		made = 0;

		start = tsc_now();
		for (i = 0; i < 2000; i++) {
			/*
			 * #542: before, not after — see mach.h.  This task
			 * plainly has threads by the time an arm numbered in
			 * the thirties runs, so the flag is long since set and
			 * nothing here depends on the call.  It is here because
			 * "it happens to be fine at this call site" is the
			 * reasoning the rule exists to refuse, and the checker
			 * that caught this omission has no exemption list on
			 * purpose.
			 */
			mach_note_thread_created();
			kr = thread_create(mach_task_self(), &th);
			if (kr != KERN_SUCCESS)
				break;
			kr = thread_terminate(th);
			if (kr != KERN_SUCCESS)
				break;
			(void) mach_port_deallocate(mach_task_self(), th);
			made++;
		}
		end = tsc_now();
		if (made != 2000)
			bench_failed("thread_create+terminate", made, kr);
		else
			bench_one("thread_create+terminate", 2000, end - start);
	}
}

/* ----------------------------------------------------------------
 * Test 32: every accelerated routine, through whichever path this build has
 *
 * 🔑 THE CALLS DO NOT HAVE TO SUCCEED.  THEY HAVE TO AGREE.  #543 gave 44
 * routines a trap fast path, measured five of them, and found that one of the
 * five -- task_info(TASK_BASIC_INFO) -- had never once worked through the
 * message path on x86-64.  One in five.  The other thirty-nine had never been
 * looked at, because until #543 the trap layer was compiled and uncalled.
 *
 * So this prints a kern_return_t for each, and the same binary is run in a
 * build with the fast paths and in one built with MIG_TRAP_SKIP=syscall_.
 * A routine that answers differently on the two paths is the task_info defect,
 * and that is the one shape already known to be real.  host_statistics refused
 * for want of the privileged port and device_read refused for want of a device
 * are both fine -- as long as each refuses the same way twice.
 *
 * ⚠️ Its limit, said rather than implied: agreeing on a return code is not
 * agreeing on everything.  Both paths could answer KERN_SUCCESS and do
 * different things.  This catches the class that has already bitten.
 *
 * ⚠️ And it lives in pthread_test for the timing machinery and because this
 * program runs on every boot -- not because it is about threads.  A test task
 * of its own would need a bootstrap.conf entry and a manifest, which is work
 * that belongs to the sweep and not to its first version.
 * ---------------------------------------------------------------- */

/*
 * 🔴 THE COUNT EXISTS BECAUSE TWO LINES WENT MISSING.  The first run of this
 * sweep printed 44 lines where the source has 46: vm_map and task_create
 * produced nothing at all -- no fragment, no garbled remains, which rules out
 * the interleaving of #544 and points at #510, printf dropping output on a
 * device error and reporting the length as though it had not.
 *
 * 🔑 This sweep's whole deliverable is a LIST TO DIFF, so a line that vanishes
 * at random is worse than a wrong line: the diff shows a difference that is not
 * there, and whoever reads it goes looking for a defect in the kernel.  The
 * counter makes the loss detectable -- compare the tally at the end against the
 * number of lines received, and a mismatch says "this run lost output" instead
 * of "these two routines differ".
 */
static int sweep_count;

static void
sweep_report(const char *name, int n, unsigned long long cycles,
	     kern_return_t kr)
{
	sweep_count++;
	printf("  sweep %-30s kr=%-6d %u cycles\n", name, (int)kr,
	       (unsigned)(cycles / (unsigned)n));
}

/*
 * ── The pair, split, and run TWICE (#566) ─────────────────────────────────
 *
 * The paired rows run the same body -- create then terminate, 200 times --
 * and differ only in which return code they report, so neither can say which
 * half is expensive.  These do: 200 creates into an array, timed, then 200
 * terminates out of it, timed.
 *
 * 🔑 AND THE POINT IN THE BOOT IS ITSELF A VARIABLE.  Run after the paired
 * rows, both halves came out uniprocessor-cheap on four processors, which
 * said the expense is not in the routines -- but it said it about a different
 * moment.  So this runs at two points, before the paired rows and after, and
 * the four numbers together say whether the routines are expensive INSIDE the
 * window or only the alternation is.
 *
 * ⚠️ The array is what makes the split possible and is also its cost: two
 * hundred tasks are alive at once, which the paired rows never do.
 */
static void
sweep_split_pair(mach_port_t me, const char *when)
{
	static mach_port_t	kids[200];
	char			name[40];
	unsigned long long	t0;
	int			i, made = 0;

	t0 = tsc_now();
	for (i = 0; i < 200; i++)
		if (task_create(me, NULL, 0, FALSE, &kids[made])
		    == KERN_SUCCESS)
			made++;
	snprintf(name, sizeof name, "task_create(alone,%s)", when);
	sweep_report(name, made ? made : 1, tsc_now() - t0,
		     made == 200 ? KERN_SUCCESS : KERN_FAILURE);

	t0 = tsc_now();
	for (i = 0; i < made; i++)
		(void) task_terminate(kids[i]);
	snprintf(name, sizeof name, "task_terminate(alone,%s)", when);
	sweep_report(name, made ? made : 1, tsc_now() - t0, KERN_SUCCESS);
}


#define SWEEP(nm, n, expr)	do {					\
	unsigned long long s_ = tsc_now();				\
	kern_return_t k_ = KERN_SUCCESS;				\
	int i_;								\
	for (i_ = 0; i_ < (n); i_++)					\
		k_ = (expr);						\
	sweep_report(nm, (n), tsc_now() - s_, k_);			\
} while (0)

static void
test_trap_sweep(void)
{
	mach_port_t		me = mach_task_self();
	mach_port_t		host = mach_host_self();
	mach_port_t		port = MACH_PORT_NULL;
	mach_port_t		pset = MACH_PORT_NULL;
	mach_port_t		child = MACH_PORT_NULL;
	mach_port_t		cthread = MACH_PORT_NULL;
	mach_port_t		clk = MACH_PORT_NULL;
	vm_offset_t		mem = 0;
	kern_return_t		kr;

	printf("  sweep: every routine #543 accelerated, one line each\n");

	/* ── objects this sweep owns, so the destructive calls have a safe
	   subject ── */
	(void) mach_port_allocate(me, MACH_PORT_RIGHT_RECEIVE, &port);
	(void) mach_port_allocate(me, MACH_PORT_RIGHT_PORT_SET, &pset);
	(void) vm_allocate(me, &mem, 4096, TRUE);
	kr = task_create(me, NULL, 0, FALSE, &child);
	if (kr == KERN_SUCCESS) {
		mach_note_thread_created();	/* #542 */
		(void) thread_create(child, &cthread);
	}
	(void) host_get_clock_service(host, REALTIME_CLOCK, &clk);

	/* ── the ones that are safe to repeat ── */
	SWEEP("clock_get_time", 2000, ({ tvalspec_t tv;
		clock_get_time(clk, &tv); }));
	SWEEP("task_info", 2000, ({ struct task_basic_info bi;
		mach_msg_type_number_t c = TASK_BASIC_INFO_COUNT;
		task_info(me, TASK_BASIC_INFO, (task_info_t)&bi, &c); }));
	SWEEP("thread_info", 2000, ({ struct thread_basic_info ti;
		mach_msg_type_number_t c = THREAD_BASIC_INFO_COUNT;
		thread_info(mach_thread_self(), THREAD_BASIC_INFO,
			    (thread_info_t)&ti, &c); }));
	SWEEP("vm_region", 2000, ({ vm_address_t a = mem; vm_size_t sz;
		vm_region_basic_info_data_t bi;
		mach_msg_type_number_t c = VM_REGION_BASIC_INFO_COUNT;
		mach_port_t obj = MACH_PORT_NULL;
		vm_region(me, &a, &sz, VM_REGION_BASIC_INFO,
			  (vm_region_info_t)&bi, &c, &obj); }));
	SWEEP("vm_protect", 2000,
	      vm_protect(me, mem, 4096, FALSE,
			 (i_ & 1) ? VM_PROT_READ
				  : (VM_PROT_READ | VM_PROT_WRITE)));
	/*
	 * ⚠️ THE PROTECT SWEEP ABOVE LEFT THE PAGE READ-ONLY.  It alternates on
	 * i_, the count is even, so the last iteration sets VM_PROT_READ -- and
	 * vm_write further down then failed, differently on the two paths, and
	 * was very nearly reported as a disagreement between them.  An artefact
	 * of the test has to be removed before anything it produces is called a
	 * finding.
	 */
	(void) vm_protect(me, mem, 4096, FALSE,
			  VM_PROT_READ | VM_PROT_WRITE);

	SWEEP("vm_msync", 2000, vm_msync(me, mem, 4096, VM_SYNC_ASYNCHRONOUS));
	SWEEP("vm_behavior_set", 2000,
	      vm_behavior_set(me, mem, 4096, VM_BEHAVIOR_DEFAULT));
	SWEEP("vm_machine_attribute", 2000, ({ vm_machine_attribute_val_t v =
		MATTR_VAL_GET;
		vm_machine_attribute(me, mem, 4096, MATTR_CACHE, &v); }));
	SWEEP("vm_write", 2000, vm_write(me, mem, (vm_offset_t)&kr,
					 sizeof(kr)));
	SWEEP("host_statistics", 500, ({ host_basic_info_data_t hi;
		mach_msg_type_number_t c = HOST_BASIC_INFO_COUNT;
		host_statistics(host, HOST_BASIC_INFO, (host_info_t)&hi, &c); }));
	SWEEP("vm_wire", 500,
	      vm_wire(host, me, mem, 4096, VM_PROT_READ | VM_PROT_WRITE));
	SWEEP("device_read", 500, ({ io_buf_ptr_t d; mach_msg_type_number_t n;
		device_read(MACH_PORT_NULL, 0, 0, 512, &d, &n); }));
	/*
	 * io_buf_len_t and not mach_msg_type_number_t (#569): device_write's
	 * bytes_written is an integer_t, which is SIGNED, and the test was
	 * handing it the address of an unsigned one.  The interface carries
	 * the type; a caller that picks its own is guessing (#448).
	 */
	SWEEP("device_write", 500, ({ io_buf_len_t n;
		device_write(MACH_PORT_NULL, 0, 0, (io_buf_ptr_t)mem, 512,
			     &n); }));
	/*
	 * ⚠️ ONCE, NOT 500 TIMES, and two calls rather than one.
	 *
	 * With a non-zero map_size this costs 9.93M cycles and answers
	 * KERN_INVALID_ADDRESS; with map_size 0 it costs 33.7k and succeeds.
	 * The difference is one branch: a non-zero size goes through
	 * kmem_suballoc with anywhere=FALSE at the caller's address, and the
	 * address this sweep passes is 0, which nothing in the system passes.
	 *
	 * 🔴 THE 9.93M IS NOT WHAT kmem_suballoc COSTS.  Measured inside the
	 * kernel, the four calls a boot really makes -- all anywhere=TRUE --
	 * total 15660 cycles, about 11 microseconds, and the largest of them
	 * carves out 480 MB for 10500.  A "4096-byte" call costing a thousand
	 * times a 480 MB one was the sign that the two were not the same
	 * operation, and it was read as a defect first.
	 *
	 * 🔑 Both calls stay because the ASYMMETRY is the finding and it is not
	 * explained: why the branch that succeeds with size 0 fails with size
	 * 4096.  It is dead API -- the code beside it clones a symbol table for
	 * OSF's in-kernel servers -- so it is recorded rather than chased.
	 *
	 * And once, not 500 times: each call builds a whole task, and a test
	 * that runs on every boot has no business doing that in a loop.
	 */
	/*
	 * #752: kernel_task_create now takes the privileged host port.  Pass
	 * MACH_PORT_NULL: the sweep measures the call, and it is refused --
	 * KERN_NO_ACCESS on i386, KERN_NOT_SUPPORTED on x86-64 -- as it should be
	 * for a task that does not hold host_priv.
	 */
	SWEEP("kernel_task_create", 1, ({ mach_port_t k;
		kernel_task_create(me, MACH_PORT_NULL, 0, 4096, &k); }));
	SWEEP("kernel_task_create(size0)", 1, ({ mach_port_t k;
		kernel_task_create(me, MACH_PORT_NULL, 0, 0, &k); }));
	SWEEP("thread_depress_abort", 2000,
	      thread_depress_abort(mach_thread_self()));

	/* ── port operations, each on something this sweep made ── */
	SWEEP("mach_port_allocate", 2000, ({ mach_port_t q;
		kern_return_t r = mach_port_allocate(me,
				MACH_PORT_RIGHT_RECEIVE, &q);
		if (r == KERN_SUCCESS) (void)mach_port_destroy(me, q); r; }));
	SWEEP("mach_port_destroy", 2000, ({ mach_port_t q;
		kern_return_t r = mach_port_allocate(me,
				MACH_PORT_RIGHT_RECEIVE, &q);
		if (r == KERN_SUCCESS) r = mach_port_destroy(me, q); r; }));
	SWEEP("mach_port_allocate_name", 2000, ({ mach_port_t nm = 0x4000u;
		kern_return_t r = mach_port_allocate_name(me,
				MACH_PORT_RIGHT_RECEIVE, nm);
		if (r == KERN_SUCCESS) (void)mach_port_destroy(me, nm); r; }));
	SWEEP("mach_port_allocate_qos", 2000, ({ mach_port_qos_t q;
		mach_port_t nm;
		memset(&q, 0, sizeof(q));
		kern_return_t r = mach_port_allocate_qos(me,
				MACH_PORT_RIGHT_RECEIVE, &q, &nm);
		if (r == KERN_SUCCESS) (void)mach_port_destroy(me, nm); r; }));
	SWEEP("mach_port_allocate_full", 500, ({ mach_port_qos_t q;
		mach_port_t nm = MACH_PORT_NULL;
		memset(&q, 0, sizeof(q));
		kern_return_t r = mach_port_allocate_full(me,
				MACH_PORT_RIGHT_RECEIVE, MACH_PORT_NULL,
				&q, &nm);
		if (r == KERN_SUCCESS) (void)mach_port_destroy(me, nm); r; }));
	SWEEP("mach_port_allocate_subsystem", 500, ({ mach_port_t nm;
		kern_return_t r = mach_port_allocate_subsystem(me,
				MACH_PORT_NULL, &nm);
		if (r == KERN_SUCCESS) (void)mach_port_destroy(me, nm); r; }));
	/*
	 * ⚠️ ONE NAME, REUSED, INSTEAD OF A RANGE PICKED OUT OF THE AIR.  The
	 * first version numbered names 0x5000 upwards and reported kr=13
	 * (name exists) -- and worse, two DIFFERENT codes across runs of the
	 * same build, which read as an unstable routine when it was an unstable
	 * test.  A sweep whose own arguments are not deterministic cannot tell
	 * anyone anything about the thing it is sweeping.
	 */
	SWEEP("mach_port_insert_right", 2000, ({ mach_port_t nm = 0x5000u;
		kern_return_t r = mach_port_insert_right(me, nm, port,
				MACH_MSG_TYPE_MAKE_SEND);
		if (r == KERN_SUCCESS)
			(void)mach_port_deallocate(me, nm); r; }));
	SWEEP("mach_port_deallocate", 2000, ({ mach_port_t nm = 0x5000u;
		kern_return_t r = mach_port_insert_right(me, nm, port,
				MACH_MSG_TYPE_MAKE_SEND);
		if (r == KERN_SUCCESS) r = mach_port_deallocate(me, nm); r; }));
	SWEEP("mach_port_mod_refs", 2000,
	      mach_port_mod_refs(me, port, MACH_PORT_RIGHT_RECEIVE, 0));
	SWEEP("mach_port_move_member", 2000,
	      mach_port_move_member(me, port, (i_ & 1) ? pset
						       : MACH_PORT_NULL));
	SWEEP("mach_port_rename", 2000, ({ mach_port_t a = 0x7000u, b = 0x7001u;
		kern_return_t r = mach_port_allocate_name(me,
				MACH_PORT_RIGHT_RECEIVE, a);
		if (r == KERN_SUCCESS) {
			r = mach_port_rename(me, a, b);
			(void)mach_port_destroy(me,
					r == KERN_SUCCESS ? b : a);
		} r; }));
	SWEEP("mach_port_request_notification", 2000, ({ mach_port_t prev;
		mach_port_request_notification(me, port,
			MACH_NOTIFY_NO_SENDERS, 0, port,
			MACH_MSG_TYPE_MAKE_SEND_ONCE, &prev); }));

	/* ── vm pairs ── */
	SWEEP("vm_allocate", 2000, ({ vm_offset_t a = 0;
		kern_return_t r = vm_allocate(me, &a, 4096, TRUE);
		if (r == KERN_SUCCESS) (void)vm_deallocate(me, a, 4096); r; }));
	SWEEP("vm_deallocate", 2000, ({ vm_offset_t a = 0;
		kern_return_t r = vm_allocate(me, &a, 4096, TRUE);
		if (r == KERN_SUCCESS) r = vm_deallocate(me, a, 4096); r; }));
	SWEEP("vm_map", 2000, ({ vm_offset_t a = 0;
		kern_return_t r = vm_map(me, &a, 4096, 0, TRUE,
				MEMORY_OBJECT_NULL, 0, FALSE,
				VM_PROT_READ | VM_PROT_WRITE, VM_PROT_ALL,
				VM_INHERIT_DEFAULT);
		if (r == KERN_SUCCESS) (void)vm_deallocate(me, a, 4096); r; }));
	SWEEP("vm_remap", 500, ({ vm_offset_t a = 0;
		vm_prot_t cur, max;
		kern_return_t r = vm_remap(me, &a, 4096, 0, TRUE, me, mem,
				FALSE, &cur, &max, VM_INHERIT_DEFAULT);
		if (r == KERN_SUCCESS) (void)vm_deallocate(me, a, 4096); r; }));

	/* ── task and thread, on the child so nothing here kills the test ── */
	sweep_split_pair(me, "early");


	/*
	 * 🔴 THIS ROW IS TIMED TWICE, AND THE TWO NUMBERS ANSWER DIFFERENT
	 * QUESTIONS (#566).
	 *
	 * Every other row here reports `tsc_now()' deltas, which is WALL
	 * CLOCK: the time between two instants, whoever was running in
	 * between.  On one processor that is the same as this thread's own
	 * time, because nothing else can run.  On four it is not, and this
	 * row is where the difference was found -- 30 617 222 cycles an
	 * iteration against 6 483 for the same work a few rows later, with
	 * hal_server enumerating PCI and printing 158 lines in between.
	 *
	 * So it also reports what THREAD_BASIC_INFO says this thread was
	 * given.  A wall figure far above the thread figure means the
	 * measurement contains somebody else's work and may not be quoted as
	 * the cost of a trap; the two agreeing means it may.
	 */
	{
		struct thread_basic_info	ti;
		mach_msg_type_number_t		tic;
		unsigned long long		t0;
		unsigned			cpu_us0 = 0, cpu_us1 = 0;
		mach_port_t			self = mach_thread_self();
		int				i;
		kern_return_t			r = KERN_SUCCESS;

		tic = THREAD_BASIC_INFO_COUNT;
		if (thread_info(self, THREAD_BASIC_INFO, (thread_info_t)&ti,
				&tic) == KERN_SUCCESS)
			cpu_us0 = (unsigned)(ti.user_time.seconds * 1000000
					     + ti.user_time.microseconds
					     + ti.system_time.seconds * 1000000
					     + ti.system_time.microseconds);

		t0 = tsc_now();
		for (i = 0; i < 200; i++) {
			mach_port_t c2;

			r = task_create(me, NULL, 0, FALSE, &c2);
			if (r == KERN_SUCCESS)
				(void) task_terminate(c2);
		}
		{
			unsigned long long wall = tsc_now() - t0;

			tic = THREAD_BASIC_INFO_COUNT;
			if (thread_info(self, THREAD_BASIC_INFO,
					(thread_info_t)&ti, &tic)
			    == KERN_SUCCESS)
				cpu_us1 = (unsigned)(
					ti.user_time.seconds * 1000000
					+ ti.user_time.microseconds
					+ ti.system_time.seconds * 1000000
					+ ti.system_time.microseconds);

			sweep_report("task_create", 200, wall, r);
			sweep_count--;	/* the line below is the same row */
			printf("  sweep %-30s kr=%-6d %u us of thread time "
			       "for the 200 (#566)\n", "task_create(cpu)",
			       (int)KERN_SUCCESS, cpu_us1 - cpu_us0);
			sweep_count++;
		}
	}
	SWEEP("task_terminate", 200, ({ mach_port_t c2;
		kern_return_t r = task_create(me, NULL, 0, FALSE, &c2);
		if (r == KERN_SUCCESS) r = task_terminate(c2); r; }));
	sweep_split_pair(me, "late");

	SWEEP("task_suspend", 500, task_suspend(child));
	SWEEP("task_info(child)", 500, ({ struct task_basic_info bi;
		mach_msg_type_number_t c = TASK_BASIC_INFO_COUNT;
		task_info(child, TASK_BASIC_INFO, (task_info_t)&bi, &c); }));
	SWEEP("task_set_special_port", 500,
	      task_set_special_port(child, TASK_BOOTSTRAP_PORT,
				    MACH_PORT_NULL));
	SWEEP("task_set_exception_ports", 500,
	      task_set_exception_ports(child, EXC_MASK_BAD_ACCESS,
				       MACH_PORT_NULL, EXCEPTION_DEFAULT, 0));
	SWEEP("task_set_port_space", 500, task_set_port_space(child, 64));
	/*
	 * #660: both rows end every thread they make, and the row that times
	 * thread_create used to drop thread_terminate's answer -- a refusal
	 * nobody counted.  Each row now says how many of its 200 were
	 * refused, and with what.
	 */
	/*
	 * The send right each thread_create() hands back is kept and released
	 * after the row, outside the timed loop: the rows time the calls they
	 * name, and the rights are still ours to give back.
	 */
	{
		static mach_port_t	made[200];
		int			refused = 0, n = 0, j;
		kern_return_t		last = KERN_SUCCESS;

		SWEEP("thread_create", 200, ({ mach_port_t th;
			mach_note_thread_created();
			kern_return_t r = thread_create(child, &th);
			if (r == KERN_SUCCESS) {
				kern_return_t t = thread_terminate(th);
				if (t != KERN_SUCCESS) { refused++; last = t; }
				made[n++] = th;
			} r; }));
		for (j = 0; j < n; j++)
			(void) mach_port_deallocate(me, made[j]);
		printf("  sweep thread_create: %d of 200 thread_terminate "
		       "calls refused, the last with kr=%d (#660)\n",
		       refused, (int)last);
		refused = 0;
		n = 0;
		last = KERN_SUCCESS;
		SWEEP("thread_terminate", 200, ({ mach_port_t th;
			mach_note_thread_created();
			kern_return_t r = thread_create(child, &th);
			if (r == KERN_SUCCESS) {
				r = thread_terminate(th);
				if (r != KERN_SUCCESS) { refused++; last = r; }
				made[n++] = th;
			} r; }));
		for (j = 0; j < n; j++)
			(void) mach_port_deallocate(me, made[j]);
		printf("  sweep thread_terminate: %d of 200 thread_terminate "
		       "calls refused, the last with kr=%d (#660)\n",
		       refused, (int)last);
	}
	SWEEP("thread_create_running", 200, ({ mach_port_t th;
		natural_t st[4] = { 0, 0, 0, 0 };
		mach_note_thread_created();
		/* A deliberately invalid flavor: the answer must be the same
		   refusal on both paths, and no thread starts running with a
		   state this test has no business inventing. */
		thread_create_running(child, 0x7fffffff, st, 4, &th); }));
	SWEEP("thread_suspend", 500, thread_suspend(cthread));
	SWEEP("thread_abort_safely", 500, thread_abort_safely(cthread));
	SWEEP("thread_info(child)", 500, ({ struct thread_basic_info ti;
		mach_msg_type_number_t c = THREAD_BASIC_INFO_COUNT;
		thread_info(cthread, THREAD_BASIC_INFO,
			    (thread_info_t)&ti, &c); }));
	SWEEP("thread_set_exception_ports", 500,
	      thread_set_exception_ports(cthread, EXC_MASK_BAD_ACCESS,
					 MACH_PORT_NULL, EXCEPTION_DEFAULT, 0));
	SWEEP("thread_set_state", 500, ({ natural_t st[4] = { 0, 0, 0, 0 };
		thread_set_state(cthread, 0x7fffffff, st, 4); }));

	/* ── tear down what the sweep made ── */
	if (cthread != MACH_PORT_NULL) {
		(void) thread_terminate(cthread);
		(void) mach_port_deallocate(me, cthread);
	}
	if (child != MACH_PORT_NULL) {
		(void) task_terminate(child);
		(void) mach_port_deallocate(me, child);
	}
	if (mem != 0)
		(void) vm_deallocate(me, mem, 4096);
	if (pset != MACH_PORT_NULL)
		(void) mach_port_destroy(me, pset);
	if (port != MACH_PORT_NULL)
		(void) mach_port_destroy(me, port);

	/*
	 * ⚠️ Printed LAST and read FIRST.  If the number of `sweep' lines a
	 * reader has does not equal this, the run lost console output and the
	 * lines it does have cannot be diffed against another run.
	 */
	printf("  sweep: %d routines swept — a reader with fewer than %d "
	       "'sweep' lines has lost output, not found a difference\n",
	       sweep_count, sweep_count);
	test_ok("trap sweep: every accelerated routine called, kr reported");
}

/* ----------------------------------------------------------------
 * #667: statically initialised objects, used for the first time by two
 * threads at once
 * ---------------------------------------------------------------- */

/*
 * How long a thread waits at the gate before the case gives up on it, in
 * yields.  Generous: under TCG a new thread can take a while to run at all.
 */
#define FIRST_USE_PATIENCE	1000000

/*
 * How long each thread holds the mutex: longer than the widen makes the first
 * initialiser wait, so that its late fields land while the other is inside.
 */
#define FIRST_LOCK_HOLD_MS	100

/* How late the second signaller comes, while the first initialises. */
#define FIRST_COND_LATE_MS	10

static volatile int first_use_ready;
static volatile int first_use_go;

/* Both threads wait here and are let go together. */
static void
first_use_gate(void)
{
	__atomic_add_fetch(&first_use_ready, 1, __ATOMIC_SEQ_CST);
	while (!first_use_go)
		(void) thread_switch(MACH_PORT_NULL, SWITCH_OPTION_NONE, 0);
}

/* Starts two threads at the gate and lets them go; says what failed. */
static int
first_use_run(const char *name, void *(*body)(void *))
{
	pthread_t th[2];
	int i;

	first_use_ready = 0;
	first_use_go = 0;
	for (i = 0; i < 2; i++)
		if (pthread_create(&th[i], NULL, body, (void *)(long)i) != 0) {
			test_fail(name, "pthread_create failed");
			return 0;
		}
	for (i = 0; i < FIRST_USE_PATIENCE && first_use_ready < 2; i++)
		(void) thread_switch(MACH_PORT_NULL, SWITCH_OPTION_NONE, 0);
	first_use_go = 1;
	if (first_use_ready < 2) {
		test_fail(name, "the two threads never reached the gate");
		return 0;
	}
	for (i = 0; i < 2; i++)
		(void) pthread_join(th[i], NULL);
	return 1;
}

/*
 * PTHREAD_MUTEX_INITIALIZER sets the signature alone, and the first lock
 * initialises the rest.  Two threads that take such a mutex for the first time
 * together must still exclude each other, and they did not: each initialised
 * it, the later one wrote `state = 0' over the earlier one's hold, and both
 * were inside.  That is how cond_signal's waiter read cond_flag as 0 after
 * the signal had set it, and slept through a wakeup that had gone by.
 *
 * Each thread holds the mutex FIRST_LOCK_HOLD_MS, and neither may find the
 * other inside.  The window is a few instructions wide, so a boot rarely
 * meets it: ablations/667-widen-first-use.patch makes the first thread to
 * initialise the mutex wait, so that the second one meets the initialisation
 * half done.
 */
static pthread_mutex_t first_lock_mutex = PTHREAD_MUTEX_INITIALIZER;
static volatile int first_lock_inside;
static volatile int first_lock_overlap;
static volatile int first_lock_rc[2] = { -1, -1 };

static void *
first_lock_taker(void *arg)
{
	int me = (int)(long)arg;

	first_use_gate();
	first_lock_rc[me] = pthread_mutex_lock(&first_lock_mutex);
	if (first_lock_rc[me] != 0)
		return NULL;
	if (__atomic_add_fetch(&first_lock_inside, 1, __ATOMIC_SEQ_CST) > 1)
		first_lock_overlap = 1;
	(void) thread_switch(MACH_PORT_NULL, SWITCH_OPTION_WAIT,
			     FIRST_LOCK_HOLD_MS);
	__atomic_sub_fetch(&first_lock_inside, 1, __ATOMIC_SEQ_CST);
	(void) pthread_mutex_unlock(&first_lock_mutex);
	return NULL;
}

static void
test_static_mutex_first_lock(void)
{
	const char *name = "static mutex, first lock by two threads at once";
	char buf[128];

	if (!first_use_run(name, first_lock_taker))
		return;
	if (first_lock_rc[0] != 0 || first_lock_rc[1] != 0) {
		snprintf(buf, sizeof(buf), "pthread_mutex_lock answered %d "
			 "and %d (#667)", first_lock_rc[0], first_lock_rc[1]);
		test_fail(name, buf);
		return;
	}
	if (first_lock_overlap) {
		test_fail(name, "both threads were inside it at once (#667)");
		return;
	}
	test_ok(name);
}

/*
 * PTHREAD_COND_INITIALIZER is initialised by its first use too, under a
 * compare-and-swap, and a caller that came while another thread was
 * initialising it found neither the initial signature nor the final one and
 * answered EINVAL: a signal dropped, since nothing in the tree reads that
 * answer.
 *
 * One thread signals the fresh variable, the other FIRST_COND_LATE_MS later,
 * and both answers must be 0.  Without ablations/667-widen-first-use.patch,
 * which holds the initialiser between the swap and the signature, the second
 * call nearly always comes after the first is done.
 */
static pthread_cond_t first_use_cond = PTHREAD_COND_INITIALIZER;
static volatile int first_use_rc[2] = { -1, -1 };

static void *
first_use_signaller(void *arg)
{
	int me = (int)(long)arg;

	first_use_gate();
	if (me == 1)
		(void) thread_switch(MACH_PORT_NULL, SWITCH_OPTION_WAIT,
				     FIRST_COND_LATE_MS);
	first_use_rc[me] = pthread_cond_signal(&first_use_cond);
	return NULL;
}

static void
test_static_cond_first_use(void)
{
	const char *name = "static condition variable, signalled while "
			   "another thread initialises it";
	char buf[128];

	if (!first_use_run(name, first_use_signaller))
		return;
	if (first_use_rc[0] != 0 || first_use_rc[1] != 0) {
		snprintf(buf, sizeof(buf), "pthread_cond_signal answered %d "
			 "and %d (#667)", first_use_rc[0], first_use_rc[1]);
		test_fail(name, buf);
		return;
	}
	test_ok(name);
}

/* ----------------------------------------------------------------
 * #710: a futex wait whose page is unmapped between its two reads
 * ---------------------------------------------------------------- */

/*
 * futex_wait() reads the word once to fault its page in, declares its wait at
 * splsched, and reads it again, so that a wake between the two is not lost.
 * Nothing holds the page in between: another thread of the task can unmap it,
 * and the second read then faults with the wait declared.  vm_fault() could
 * sleep there, inside the declared wait, which panics -- so the kernel has to
 * fail that read instead, and answer the wait with KERN_NOT_WAITING, which its
 * callers already retry on.
 *
 * The window is a few instructions.  ablations/710-widen-futex-reread.patch
 * holds the waiter in it 100 ms when the word holds FUTEX_UNMAP_WORD, and a
 * thread of this case unmaps the page FUTEX_UNMAP_DELAY_MS after the waiter
 * says it is calling the kernel.  That thread is started first and SPINS
 * through its delay rather than sleeping: a sleep ends on a timer interrupt,
 * and one armed on the processor the waiter is held on at splsched fires only
 * after the window -- two boots in twelve said NOT ASKED that way.  The case
 * tries up to FUTEX_UNMAP_TRIES times, and the first try that lands in the
 * window decides.  Without the widen every try times out and the case says
 * that it did not ask.  At one processor it never asks: nobody can unmap while
 * the waiter is at splsched.  Last, by cow_test's rule: with the fix taken
 * out, it is the case that ends the run.
 */
#define	FUTEX_UNMAP_WORD	0x07100710u
#define	FUTEX_UNMAP_DELAY_MS	20
#define	FUTEX_UNMAP_TIMEOUT_MS	300
#define	FUTEX_UNMAP_TRIES	3

static vm_address_t		futex_unmap_page;
static mach_port_t		futex_unmap_clock;
static volatile int		futex_unmap_calling;
static volatile kern_return_t	futex_unmap_kr;
static volatile kern_return_t	futex_unmap_dealloc_kr;

static void *
futex_unmap_waiter(void *arg)
{
	(void) arg;
	futex_unmap_calling = 1;
	futex_unmap_kr = urmach_futex((unsigned int *) futex_unmap_page,
				      URMACH_FUTEX_WAIT | URMACH_FUTEX_PRIVATE,
				      FUTEX_UNMAP_WORD, FUTEX_UNMAP_TIMEOUT_MS,
				      0);
	return 0;
}

static void *
futex_unmap_unmapper(void *arg)
{
	tvalspec_t	t0, now;
	long		ms;

	(void) arg;
	while (!futex_unmap_calling)
		;
	(void) clock_get_time(futex_unmap_clock, &t0);
	do {
		(void) clock_get_time(futex_unmap_clock, &now);
		ms = (long) (now.tv_sec - t0.tv_sec) * 1000 +
		     ((long) now.tv_nsec - (long) t0.tv_nsec) / 1000000;
	} while (ms < FUTEX_UNMAP_DELAY_MS);
	futex_unmap_dealloc_kr = vm_deallocate(mach_task_self(),
					       futex_unmap_page, 4096);
	return 0;
}

static void
test_futex_wait_page_unmapped(void)
{
	static const char	name[] = "futex wait, its page unmapped between "
					 "its two reads";
	mach_port_t		me = mach_task_self();
	pthread_t		waiter, unmapper;
	kern_return_t		kr;
	char			buf[256];
	int			try;

	kr = host_get_clock_service(mach_host_self(), REALTIME_CLOCK,
				    &futex_unmap_clock);
	if (kr != KERN_SUCCESS) {
		snprintf(buf, sizeof(buf), "host_get_clock_service answered "
			 "%d (#710)", (int) kr);
		test_fail(name, buf);
		return;
	}
	for (try = 1; try <= FUTEX_UNMAP_TRIES; try++) {
		futex_unmap_page = 0;
		futex_unmap_calling = 0;
		futex_unmap_kr = -1;
		futex_unmap_dealloc_kr = -1;
		kr = vm_allocate(me, &futex_unmap_page, 4096, TRUE);
		if (kr != KERN_SUCCESS) {
			snprintf(buf, sizeof(buf), "vm_allocate answered %d "
				 "(#710)", (int) kr);
			test_fail(name, buf);
			return;
		}
		*(volatile unsigned int *) futex_unmap_page = FUTEX_UNMAP_WORD;
		if (pthread_create(&unmapper, NULL, futex_unmap_unmapper,
				   NULL) != 0) {
			(void) vm_deallocate(me, futex_unmap_page, 4096);
			test_fail(name, "the unmapping thread was not created "
				  "(#710)");
			return;
		}
		if (pthread_create(&waiter, NULL, futex_unmap_waiter,
				   NULL) != 0) {
			futex_unmap_calling = 1;	/* the unmapper ends */
			(void) pthread_join(unmapper, NULL);
			test_fail(name, "the waiter was not created (#710)");
			return;
		}
		(void) pthread_join(waiter, NULL);
		(void) pthread_join(unmapper, NULL);

		if (futex_unmap_dealloc_kr != KERN_SUCCESS) {
			snprintf(buf, sizeof(buf), "vm_deallocate answered %d, "
				 "so the page was not taken away (#710)",
				 (int) futex_unmap_dealloc_kr);
			test_fail(name, buf);
			return;
		}
		if (futex_unmap_kr == KERN_NOT_WAITING) {
			printf("  [%d] %s: OK — at try %d of %d the second read "
			       "failed with the wait declared, and the wait "
			       "answered KERN_NOT_WAITING (#710)\n", ++test_num,
			       name, try, FUTEX_UNMAP_TRIES);
			return;
		}
		if (futex_unmap_kr != KERN_OPERATION_TIMED_OUT) {
			snprintf(buf, sizeof(buf), "the wait answered %d at "
				 "try %d, where a word that was there at the "
				 "call and is gone at the second read is "
				 "KERN_NOT_WAITING (%d) (#710)",
				 (int) futex_unmap_kr, try,
				 (int) KERN_NOT_WAITING);
			test_fail(name, buf);
			return;
		}
	}
	printf("  [%d] %s: NOT ASKED — %d tries timed out after %d ms each, so "
	       "the unmap came after both reads; "
	       "ablations/710-widen-futex-reread.patch holds the window open "
	       "(#710)\n", ++test_num, name, FUTEX_UNMAP_TRIES,
	       FUTEX_UNMAP_TIMEOUT_MS);
}

/* ----------------------------------------------------------------
 * Test: a thread ending through a full pool keeps its stack until it
 * is gone (#617)
 * ---------------------------------------------------------------- */

/*
 * #617: pthread_exit() parks its kernel thread in the pool when it can, and
 * when the pool is full it ends the thread.  It used to give the stack back
 * first: _pthread_free_stack() put it on free_stacks, and the thread then ran
 * mach_thread_self() and thread_terminate() on it.  A pthread_create() that
 * found the pool empty in between popped that stack and put its struct
 * _pthread at the top, where the ending thread's frames were, and the ending
 * thread returned through the new one's (i386 under TCG, in ipc_bench).
 *
 * This case makes the two meet.  OWNSTACK_POOL threads end and fill the
 * pool; one more, the leaver, ends while the pool is full; and while it does,
 * OWNSTACK_TAKERS threads are created: enough to take every parked thread and
 * then one stack from free_stacks.
 *
 * 🔑 A pthread_t IS THE STRUCT AT THE TOP OF ITS STACK, so a new thread whose
 * pthread_t is the leaver's has the leaver's stack.  On the leaver's own
 * kernel thread that is the pool handing the leaver back, stack and all; on
 * another kernel thread, while the leaver's has not died, it is the defect.
 * That is said at once through mach_print(), which takes no lock, because the
 * leaver returns through whatever the new thread wrote and can end the task
 * before this case says anything else.
 *
 * ⚠️ THE WINDOW IS A FEW INSTRUCTIONS WIDE.  The threads are created once the
 * leaver is seen blocked after giving its stack back, and only
 * ablations/617-widen-stack-given-back.patch blocks it there: otherwise it is
 * gone first and this case says NOT ASKED, as it does when the leaver was
 * parked instead, the pool not being full.
 */
#define	OWNSTACK_POOL		8	/* libpthreads' _THREAD_POOL_MAX */
#define	OWNSTACK_TAKERS		(OWNSTACK_POOL + 1)
#define	OWNSTACK_NAPS		400	/* waits of a tick or so, per state */

#define	OWNSTACK_RUNNING	0
#define	OWNSTACK_BLOCKED	1
#define	OWNSTACK_GONE		2	/* its port is a dead name */
#define	OWNSTACK_UNKNOWN	3	/* a call failed: see its answer */
#define	OWNSTACK_ENDING		4	/* its port is alive and holds no thread */

static volatile int		ownstack_fill_end;	/* main -> fillers */
static volatile int		ownstack_filler_out[OWNSTACK_POOL];
static volatile mach_port_t	ownstack_filler_port[OWNSTACK_POOL];
static volatile int		ownstack_leave;		/* main -> leaver */
static volatile int		ownstack_leaver_out;
static volatile mach_port_t	ownstack_leaver_port;
static pthread_t volatile	ownstack_leaver_self;
static volatile int		ownstack_takers_end;	/* main -> takers */
static volatile mach_port_t	ownstack_taker_port[OWNSTACK_TAKERS];

/*
 * A tick or so: 10 ms.  It asked 1, which lasted a tick while timeouts were
 * counted in ticks, and 400 of them were the 4 s OWNSTACK_NAPS says -- 8 from
 * 963ca2cc on; since #1025 they lasted 0.43 s (#1009).
 */
static void
ownstack_nap(void)
{
	(void) thread_switch(MACH_PORT_NULL, SWITCH_OPTION_WAIT, 10);
}

/* Naps until cond holds, OWNSTACK_NAPS times at most. */
#define	OWNSTACK_AWAIT(cond)						\
	do {								\
		int _n;							\
		for (_n = 0; _n < OWNSTACK_NAPS && !(cond); _n++)	\
			ownstack_nap();					\
	} while (0)

static void *
ownstack_filler(void *arg)
{
	long i = (long) arg;

	ownstack_filler_port[i] = mach_thread_self();
	while (!ownstack_fill_end)
		ownstack_nap();
	ownstack_filler_out[i] = 1;	/* what blocks it next is the pool */
	return NULL;
}

static void *
ownstack_leaver(void *arg)
{
	(void) arg;
	ownstack_leaver_self = pthread_self();
	ownstack_leaver_port = mach_thread_self();
	while (!ownstack_leave)
		ownstack_nap();
	ownstack_leaver_out = 1;
	return NULL;
}

static void *
ownstack_taker(void *arg)
{
	ownstack_taker_port[(long) arg] = mach_thread_self();
	while (!ownstack_takers_end)
		ownstack_nap();
	return NULL;
}

/* Where one thread is, as OWNSTACK_*, with a failing answer in *krp. */
static int
ownstack_state(mach_port_t thread, kern_return_t *krp)
{
	struct thread_basic_info info;
	mach_msg_type_number_t count = THREAD_BASIC_INFO_COUNT;
	mach_port_type_t type;
	kern_return_t kr;

	kr = mach_port_type(mach_task_self(), thread, &type);
	if (kr == KERN_SUCCESS && (type & MACH_PORT_TYPE_DEAD_NAME))
		return OWNSTACK_GONE;
	if (kr == KERN_SUCCESS)
		kr = thread_info(thread, THREAD_BASIC_INFO,
				 (thread_info_t) &info, &count);
	if (kr != KERN_SUCCESS) {
		/* It may have died between the two calls. */
		if (mach_port_type(mach_task_self(), thread, &type) ==
		    KERN_SUCCESS && (type & MACH_PORT_TYPE_DEAD_NAME))
			return OWNSTACK_GONE;
		/*
		 * Or it is being destroyed.  The kernel takes the thread off
		 * its port before it destroys the port (ipc_thread_terminate(),
		 * then ipc_thr_act_terminate()), and in between thread_info()
		 * finds no thread there, KERN_INVALID_ARGUMENT, or an inactive
		 * one, KERN_TERMINATED.  A thread in that state runs no user
		 * code; its port has not died yet, so its stack is not free.
		 */
		if (kr == KERN_INVALID_ARGUMENT || kr == KERN_TERMINATED)
			return OWNSTACK_ENDING;
		*krp = kr;
		return OWNSTACK_UNKNOWN;
	}
	return info.run_state == TH_STATE_WAITING ? OWNSTACK_BLOCKED
						  : OWNSTACK_RUNNING;
}

/* Naps until `thread' is no longer running; answers where it was last. */
static int
ownstack_settle(mach_port_t thread, kern_return_t *krp)
{
	int n, s = OWNSTACK_RUNNING;

	for (n = 0; n < OWNSTACK_NAPS; n++) {
		s = ownstack_state(thread, krp);
		if (s != OWNSTACK_RUNNING)
			break;
		ownstack_nap();
	}
	return s;
}

/* Every right this case took with mach_thread_self() goes back. */
static void
ownstack_release_ports(int takers)
{
	int i;

	for (i = 0; i < OWNSTACK_POOL; i++)
		if (ownstack_filler_port[i] != MACH_PORT_NULL)
			(void) mach_port_deallocate(mach_task_self(),
						    ownstack_filler_port[i]);
	if (ownstack_leaver_port != MACH_PORT_NULL)
		(void) mach_port_deallocate(mach_task_self(),
					    ownstack_leaver_port);
	for (i = 0; i < takers; i++)
		if (ownstack_taker_port[i] != MACH_PORT_NULL)
			(void) mach_port_deallocate(mach_task_self(),
						    ownstack_taker_port[i]);
}

static void
test_exit_keeps_own_stack(void)
{
	const char *name = "a thread ending through a full pool keeps its "
			   "stack until it is gone";
	pthread_attr_t detached;
	pthread_t th[OWNSTACK_TAKERS];
	kern_return_t kr = KERN_SUCCESS;
	static const char *const phase[] = { "", "before the new threads came",
		"while they were created", "while waiting for it to end" };
	char buf[220];
	int i, n, made, met = -1, reused = 0, unknown = 0, before, after;

	(void) pthread_attr_init(&detached);
	(void) pthread_attr_setdetachstate(&detached, PTHREAD_CREATE_DETACHED);

	/* The fillers and the leaver, alive at once: whatever the pool held
	 * went into them, and it is empty. */
	for (i = 0; i < OWNSTACK_POOL; i++)
		if (pthread_create(&th[i], &detached, ownstack_filler,
				   (void *) (long) i) != 0)
			break;
	if (i < OWNSTACK_POOL ||
	    pthread_create(&th[OWNSTACK_POOL], &detached, ownstack_leaver,
			   NULL) != 0) {
		ownstack_fill_end = ownstack_leave = 1;
		test_fail(name, "a filler or the leaver was not created (#617)");
		return;
	}
	for (i = 0; i < OWNSTACK_POOL; i++)
		OWNSTACK_AWAIT(ownstack_filler_port[i] != MACH_PORT_NULL);
	OWNSTACK_AWAIT(ownstack_leaver_port != MACH_PORT_NULL);

	/* The fillers end, and a filler that has returned blocks next in the
	 * pool and nowhere else: once each is blocked or gone, the pool is
	 * full. */
	ownstack_fill_end = 1;
	for (i = 0, n = OWNSTACK_RUNNING; i < OWNSTACK_POOL; i++) {
		OWNSTACK_AWAIT(ownstack_filler_out[i]);
		if (!ownstack_filler_out[i] ||
		    ownstack_filler_port[i] == MACH_PORT_NULL)
			break;
		n = ownstack_settle(ownstack_filler_port[i], &kr);
		if (n == OWNSTACK_RUNNING || n == OWNSTACK_UNKNOWN)
			break;
	}
	if (i < OWNSTACK_POOL || ownstack_leaver_port == MACH_PORT_NULL) {
		ownstack_leave = 1;
		ownstack_release_ports(0);
		if (n == OWNSTACK_UNKNOWN) {
			snprintf(buf, sizeof(buf), "mach_port_type() or "
				 "thread_info() answered %d about filler %d "
				 "(#617)", (int) kr, i + 1);
			test_fail(name, buf);
		} else if (i < OWNSTACK_POOL)
			printf("  [%d] %s: NOT ASKED — filler %d of %d had not "
			       "parked, so the pool may not be full (#617)\n",
			       ++test_num, name, i + 1, OWNSTACK_POOL);
		else
			printf("  [%d] %s: NOT ASKED — the leaver never ran "
			       "(#617)\n", ++test_num, name);
		return;
	}

	/* The leaver ends, finds the pool full, gives its stack back and
	 * ends its kernel thread.  Blocked in between only under the widen. */
	ownstack_leave = 1;
	OWNSTACK_AWAIT(ownstack_leaver_out);
	before = ownstack_settle(ownstack_leaver_port, &kr);

	/* Every parked thread, and then one stack from free_stacks. */
	for (made = 0; made < OWNSTACK_TAKERS; made++) {
		if (pthread_create(&th[made], NULL, ownstack_taker,
				   (void *) (long) made) != 0)
			break;
		if (th[made] != ownstack_leaver_self)
			continue;
		OWNSTACK_AWAIT(ownstack_taker_port[made] != MACH_PORT_NULL);
		if (ownstack_taker_port[made] == ownstack_leaver_port) {
			reused = 1;	/* the pool handed the leaver back */
			continue;
		}
		n = ownstack_state(ownstack_leaver_port, &kr);
		if (n == OWNSTACK_UNKNOWN && unknown == 0)
			unknown = 2;
		else if (n != OWNSTACK_GONE && met < 0) {
			met = made;
			mach_print("pthread_test: #617: a new thread was given "
				   "the stack of a thread still ending: FAIL\n");
		}
	}

	if (before == OWNSTACK_UNKNOWN && unknown == 0)
		unknown = 1;

	/* The leaver's kernel thread dies, unless the pool kept it. */
	after = OWNSTACK_RUNNING;
	for (n = 0; n < OWNSTACK_NAPS; n++) {
		after = ownstack_state(ownstack_leaver_port, &kr);
		if (after == OWNSTACK_GONE || after == OWNSTACK_UNKNOWN)
			break;
		ownstack_nap();
	}
	if (after == OWNSTACK_UNKNOWN && unknown == 0)
		unknown = 3;

	ownstack_takers_end = 1;
	for (i = 0; i < made; i++)
		(void) pthread_join(th[i], NULL);
	ownstack_release_ports(made);

	if (made < OWNSTACK_TAKERS) {
		snprintf(buf, sizeof(buf), "new thread %d of %d was not "
			 "created (#617)", made + 1, OWNSTACK_TAKERS);
		test_fail(name, buf);
	} else if (met >= 0) {
		snprintf(buf, sizeof(buf), "new thread %d of %d was given the "
			 "stack of the leaver while its kernel thread was "
			 "still there (#617)", met + 1, OWNSTACK_TAKERS);
		test_fail(name, buf);
	} else if (unknown) {
		snprintf(buf, sizeof(buf), "mach_port_type() or thread_info() "
			 "answered %d about the leaver %s (#617)", (int) kr,
			 phase[unknown]);
		test_fail(name, buf);
	} else if (reused || (after != OWNSTACK_GONE &&
			      after != OWNSTACK_ENDING)) {
		printf("  [%d] %s: NOT ASKED — the leaver was parked, the pool "
		       "not being full (#617)\n", ++test_num, name);
	} else if (before != OWNSTACK_BLOCKED) {
		printf("  [%d] %s: NOT ASKED — the leaver had ended before the "
		       "new threads came; ablations/617-widen-stack-given-back"
		       ".patch holds it there (#617)\n", ++test_num, name);
	} else {
		printf("  [%d] %s: OK — the leaver was held after giving its "
		       "stack back, %d threads were created, and none was given "
		       "its stack (#617)\n", ++test_num, name, OWNSTACK_TAKERS);
	}
}

/* ----------------------------------------------------------------
 * #925: a wait that an abort ends, in the pool's park and in a join
 *
 * futex_wait() answers KERN_SUCCESS for a wait thread_abort() interrupted,
 * as for one that was woken, and the kernel hands wakes on to other waiters
 * on purpose (#460): a waiter has to look at its word again.  The pool's
 * park took the first return for pthread_create()'s wake, and the thread
 * ran its last function again with its entry still in the pool -- which is
 * how act_test's arm [39] hung in pthread_join().  pthread_join() and
 * pthread_timedjoin_np() took it for the exit, and answered EINVAL for a
 * thread still running.
 *
 * Both are asked by aborting the wait itself, on a thread thread_info()
 * says is waiting, so that the abort ends the wait every time and nothing
 * has to hold a window open.
 * ---------------------------------------------------------------- */

#define	PARKABORT_HOLDERS	8	/* the pool holds 8: every parked one taken */
#define	PARKABORT_ABORTS	3
#define	PARKABORT_SETTLE_MS	200	/* a join's end to the park, or to a wait */

static volatile int		parkabort_holders_in;
static volatile int		parkabort_holders_end;
static volatile int		parkabort_runs;
static volatile mach_port_t	parkabort_port;
static volatile int		parkabort_reused_runs;
static volatile mach_port_t	parkabort_reused_port;

static void
parkabort_nap(unsigned int ms)
{
	(void) thread_switch(MACH_PORT_NULL, SWITCH_OPTION_WAIT, ms);
}

static void *
parkabort_holder(void *arg)
{
	(void) arg;
	(void) __atomic_add_fetch(&parkabort_holders_in, 1, __ATOMIC_RELAXED);
	while (!parkabort_holders_end)
		ownstack_nap();
	return NULL;
}

/* The thread that parks.  Its port is taken on the first run only, so a
 * second run is counted and nothing else. */
static void *
parkabort_once(void *arg)
{
	(void) arg;
	if (__atomic_add_fetch(&parkabort_runs, 1, __ATOMIC_RELAXED) == 1)
		parkabort_port = mach_thread_self();
	return NULL;
}

static void *
parkabort_reused(void *arg)
{
	(void) arg;
	if (__atomic_add_fetch(&parkabort_reused_runs, 1,
			       __ATOMIC_RELAXED) == 1)
		parkabort_reused_port = mach_thread_self();
	return NULL;
}

static void
test_park_survives_abort(void)
{
	const char *name = "a parked thread whose park is aborted stays parked";
	pthread_t holder[PARKABORT_HOLDERS], t, u;
	kern_return_t kr = KERN_SUCCESS, abort_kr = KERN_SUCCESS;
	int i, made, runs, aborts = 0, reused = 0;
	int state = OWNSTACK_RUNNING;
	char buf[240];

	/*
	 * Every parked thread taken out of the pool first, so that the thread
	 * below parks when it ends: with the pool full it would terminate.
	 */
	parkabort_holders_in = 0;
	parkabort_holders_end = 0;
	for (made = 0; made < PARKABORT_HOLDERS; made++)
		if (pthread_create(&holder[made], NULL, parkabort_holder,
				   NULL) != 0)
			break;
	OWNSTACK_AWAIT(parkabort_holders_in == made);

	parkabort_runs = 0;
	parkabort_port = MACH_PORT_NULL;
	parkabort_reused_runs = 0;
	parkabort_reused_port = MACH_PORT_NULL;
	if (pthread_create(&t, NULL, parkabort_once, NULL) != 0) {
		parkabort_holders_end = 1;
		for (i = 0; i < made; i++)
			(void) pthread_join(holder[i], NULL);
		test_fail(name, "pthread_create failed (#925)");
		return;
	}
	(void) pthread_join(t, NULL);

	/*
	 * The join released it from its death wait; it parks a few calls
	 * later.  Each abort is fired on a thread thread_info() says is
	 * waiting, which after the nap is the park.
	 */
	parkabort_nap(PARKABORT_SETTLE_MS);
	for (i = 0; i < PARKABORT_ABORTS && parkabort_runs == 1; i++) {
		state = ownstack_settle(parkabort_port, &kr);
		if (state != OWNSTACK_BLOCKED)
			break;
		abort_kr = thread_abort(parkabort_port);
		if (abort_kr != KERN_SUCCESS)
			break;
		aborts++;
		parkabort_nap(PARKABORT_SETTLE_MS);
	}
	runs = parkabort_runs;

	/*
	 * 🔴 THE CATCH, SAID BEFORE ANY CLEANUP (#925).  Under the ablation
	 * the aborted park re-ran its function (runs > 1) and left the pool
	 * with a duplicate entry, so a later pool use -- the holder joins
	 * below among them -- can hang on a lost wakeup.  A test that hangs
	 * after finding the bug reports nothing, so the FAIL goes out now, and
	 * only then the best-effort cleanup, which need not finish.
	 */
	if (runs != 1) {
		snprintf(buf, sizeof(buf), "its function ran %d times, after "
			 "%d abort(s) of its park: the park took the abort for "
			 "pthread_create()'s wake (#925)", runs, aborts);
		test_fail(name, buf);
		parkabort_holders_end = 1;	/* may not wake a broken pool */
		return;
	}

	/* The fix held: the pool is intact.  The next create takes a parked
	 * thread and must run its own function once; the parked one, unless
	 * another parked after it. */
	if (aborts == PARKABORT_ABORTS &&
	    pthread_create(&u, NULL, parkabort_reused, NULL) == 0) {
		(void) pthread_join(u, NULL);
		reused = 1;
	}

	parkabort_holders_end = 1;
	for (i = 0; i < made; i++)
		(void) pthread_join(holder[i], NULL);
	if (parkabort_port != MACH_PORT_NULL)
		(void) mach_port_deallocate(mach_task_self(), parkabort_port);
	if (parkabort_reused_port != MACH_PORT_NULL)
		(void) mach_port_deallocate(mach_task_self(),
					    parkabort_reused_port);

	if (aborts == 0 && abort_kr != KERN_SUCCESS) {
		snprintf(buf, sizeof(buf), "thread_abort() answered %d on the "
			 "parked thread (#925)", (int) abort_kr);
		test_fail(name, buf);
	} else if (aborts == 0) {
		printf("  [%d] %s: NOT ASKED — the thread was not waiting after "
		       "its join (state %d, kr %d): the pool did not keep it "
		       "(#925)\n", ++test_num, name, state, (int) kr);
	} else if (aborts < PARKABORT_ABORTS) {
		snprintf(buf, sizeof(buf), "after %d abort(s) the thread was no "
			 "longer waiting (state %d, kr %d, thread_abort %d) "
			 "(#925)", aborts, state, (int) kr, (int) abort_kr);
		test_fail(name, buf);
	} else if (!reused || parkabort_reused_runs != 1) {
		snprintf(buf, sizeof(buf), "the next pthread_create() ran its "
			 "function %d times (#925)", parkabort_reused_runs);
		test_fail(name, buf);
	} else {
		printf("  [%d] %s: OK — waiting in its park, it was aborted %d "
		       "times and its function ran once; the next "
		       "pthread_create() ran its own once, on %s (#925)\n",
		       ++test_num, name, aborts,
		       parkabort_reused_port == parkabort_port
		       ? "that kernel thread"
		       : "another kernel thread, parked after it");
	}
}

static volatile int		joinabort_release;
static volatile mach_port_t	joinabort_port[2];
static volatile int		joinabort_returned[2];
static volatile int		joinabort_rc[2];
static void * volatile		joinabort_value[2];
static pthread_t		joinabort_target[2];

static void *
joinabort_target_fn(void *arg)
{
	while (!joinabort_release)
		ownstack_nap();
	return arg;
}

/* Joiner 0 joins its target with pthread_join(), joiner 1 with
 * pthread_timedjoin_np() and a deadline 30 s away. */
static void *
joinabort_joiner(void *arg)
{
	long i = (long) arg;
	struct timespec deadline;
	void *v = NULL;
	int rc;

	joinabort_port[i] = mach_thread_self();
	if (i == 0)
		rc = pthread_join(joinabort_target[0], &v);
	else if (getclock(TIMEOFDAY, &deadline) != 0)
		rc = -1;
	else {
		deadline.tv_sec += 30;
		rc = pthread_timedjoin_np(joinabort_target[1], &v, &deadline);
	}
	joinabort_value[i] = v;
	joinabort_rc[i] = rc;
	joinabort_returned[i] = 1;
	return NULL;
}

static void
test_join_survives_abort(void)
{
	static const char *const how[2] = {
		"pthread_join()", "pthread_timedjoin_np()"
	};
	const char *name = "a join whose wait is aborted goes on waiting";
	pthread_t joiner[2];
	kern_return_t kr = KERN_SUCCESS, abort_kr[2];
	int i, j, made_t, made_j, wrong = 0, unasked = 0;
	int aborts[2], early[2], state[2];
	char buf[320];

	joinabort_release = 0;
	for (i = 0; i < 2; i++) {
		joinabort_port[i] = MACH_PORT_NULL;
		joinabort_returned[i] = 0;
		joinabort_rc[i] = -1;
		joinabort_value[i] = NULL;
		abort_kr[i] = KERN_SUCCESS;
		aborts[i] = early[i] = 0;
		state[i] = OWNSTACK_RUNNING;
	}

	for (made_t = 0; made_t < 2; made_t++)
		if (pthread_create(&joinabort_target[made_t], NULL,
				   joinabort_target_fn,
				   (void *) (long) (0x9250 + made_t)) != 0)
			break;
	made_j = 0;
	if (made_t == 2)
		for (; made_j < 2; made_j++)
			if (pthread_create(&joiner[made_j], NULL,
					   joinabort_joiner,
					   (void *) (long) made_j) != 0)
				break;
	for (i = 0; i < made_j; i++)
		OWNSTACK_AWAIT(joinabort_port[i] != MACH_PORT_NULL);
	parkabort_nap(PARKABORT_SETTLE_MS);

	/* Each joiner's wait aborted while its thread still runs. */
	for (i = 0; i < made_j; i++) {
		for (j = 0; j < PARKABORT_ABORTS && !joinabort_returned[i];
		     j++) {
			state[i] = ownstack_settle(joinabort_port[i], &kr);
			if (state[i] != OWNSTACK_BLOCKED)
				break;
			abort_kr[i] = thread_abort(joinabort_port[i]);
			if (abort_kr[i] != KERN_SUCCESS)
				break;
			aborts[i]++;
			parkabort_nap(PARKABORT_SETTLE_MS);
		}
		early[i] = joinabort_returned[i];
	}

	joinabort_release = 1;
	for (i = 0; i < made_j; i++) {
		OWNSTACK_AWAIT(joinabort_returned[i]);
		if (joinabort_returned[i])
			(void) pthread_join(joiner[i], NULL);
	}
	/* A join that answered something else left its target to harvest. */
	for (i = 0; i < made_t; i++)
		if (i >= made_j || (joinabort_returned[i] &&
				    joinabort_rc[i] != 0))
			(void) pthread_join(joinabort_target[i], NULL);
	for (i = 0; i < made_j; i++)
		if (joinabort_port[i] != MACH_PORT_NULL)
			(void) mach_port_deallocate(mach_task_self(),
						    joinabort_port[i]);

	if (made_t < 2 || made_j < 2) {
		test_fail(name, "pthread_create failed (#925)");
		return;
	}
	buf[0] = '\0';
	for (i = 0; i < 2 && !wrong; i++) {
		if (early[i]) {
			snprintf(buf, sizeof(buf), "%s answered %d after %d "
				 "abort(s) of its wait, while its thread was "
				 "still running (#925)", how[i],
				 joinabort_rc[i], aborts[i]);
			wrong = 1;
		} else if (aborts[i] == 0 && abort_kr[i] != KERN_SUCCESS) {
			snprintf(buf, sizeof(buf), "thread_abort() answered %d "
				 "on the thread in %s (#925)",
				 (int) abort_kr[i], how[i]);
			wrong = 1;
		} else if (aborts[i] == 0) {
			unasked = 1;
		} else if (aborts[i] < PARKABORT_ABORTS) {
			snprintf(buf, sizeof(buf), "the thread in %s was no "
				 "longer waiting after %d abort(s) (state %d, "
				 "thread_abort %d) (#925)", how[i], aborts[i],
				 state[i], (int) abort_kr[i]);
			wrong = 1;
		} else if (!joinabort_returned[i]) {
			snprintf(buf, sizeof(buf), "%s did not return once its "
				 "thread had ended (#925)", how[i]);
			wrong = 1;
		} else if (joinabort_rc[i] != 0 ||
			   joinabort_value[i] != (void *) (long) (0x9250 + i)) {
			snprintf(buf, sizeof(buf), "%s answered %d with %p, not "
				 "0 with %p (#925)", how[i], joinabort_rc[i],
				 joinabort_value[i],
				 (void *) (long) (0x9250 + i));
			wrong = 1;
		}
	}
	if (wrong)
		test_fail(name, buf);
	else if (unasked)
		printf("  [%d] %s: NOT ASKED — a joiner was not waiting (states "
		       "%d and %d, kr %d) (#925)\n", ++test_num, name,
		       state[0], state[1], (int) kr);
	else
		printf("  [%d] %s: OK — pthread_join() and "
		       "pthread_timedjoin_np() were each aborted %d times while "
		       "their thread ran, went on waiting, and answered 0 with "
		       "its value once it ended (#925)\n", ++test_num, name,
		       PARKABORT_ABORTS);
}

/* ----------------------------------------------------------------
 * #1233: a thread that has nothing left to wait for, and has not run yet
 *
 * A lock that never told it so, a barrier where it could not find it out, and
 * a barrier and a condition variable destroyed as soon as it has been let go,
 * while it is still on its way out.  Each is asked with the thread held where
 * it matters -- thread_info() says that it is asleep in its wait, and it is
 * suspended there where it must not run -- so that nothing is left to who runs
 * first.
 * ---------------------------------------------------------------- */

static int
joined_in_time(pthread_t th)
{
	struct timespec deadline;

	if (getclock(TIMEOFDAY, &deadline) != 0)
		return pthread_join(th, NULL) == 0;
	deadline.tv_sec += COND_JOIN_LIMIT_S;
	return pthread_timedjoin_np(th, NULL, &deadline) == 0;
}

/*
 * A reader waits behind a writer that is waiting, since a writer goes first.
 * This program reads all the while, a writer waits for it until a deadline, and
 * a reader comes behind that one: when the writer gives up, the reader is let
 * in beside this program's.
 */
#define RWBEHIND_FIRST_MS	100	/* the writer's patience, doubled ... */
#define RWBEHIND_TRIES		7	/* ... until the reader slept in time */

struct rwbehind {
	int			ms;
	int			writer_rc, reader_rc;
	volatile int		writer_out;
	volatile mach_port_t	reader;		/* once it is about to wait */
};

static void *
thread_rwbehind_writer(void *arg)
{
	struct rwbehind *w = arg;
	struct timespec deadline;

	w->writer_rc = getclock(TIMEOFDAY, &deadline);
	if (w->writer_rc == 0) {
		deadline.tv_sec += w->ms / 1000;
		deadline.tv_nsec += (w->ms % 1000) * 1000000;
		if (deadline.tv_nsec >= 1000000000) {
			deadline.tv_nsec -= 1000000000;
			deadline.tv_sec++;
		}
		w->writer_rc = pthread_rwlock_timedwrlock(&test_rwlock,
							  &deadline);
		if (w->writer_rc == 0)
			(void) pthread_rwlock_unlock(&test_rwlock);
	}
	w->writer_out = 1;
	return NULL;
}

static void *
thread_rwbehind_reader(void *arg)
{
	struct rwbehind *w = arg;

	w->reader = mach_thread_self();
	w->reader_rc = pthread_rwlock_rdlock(&test_rwlock);
	if (w->reader_rc == 0)
		(void) pthread_rwlock_unlock(&test_rwlock);
	return NULL;
}

static void
test_rwlock_writer_gives_up(void)
{
	const char *name = "a reader behind a writer that gives up goes on";
	struct rwbehind w;
	pthread_t writer, reader;
	kern_return_t kr = KERN_SUCCESS;
	int try, asked = 0, back = 1;
	char buf[128];

	memset(&w, 0, sizeof(w));
	w.ms = RWBEHIND_FIRST_MS;
	for (try = 0; try < RWBEHIND_TRIES && !asked; try++, w.ms *= 2) {
		w.writer_out = 0;
		w.reader = MACH_PORT_NULL;
		pthread_rwlock_init(&test_rwlock, NULL);
		(void) pthread_rwlock_rdlock(&test_rwlock);
		if (pthread_create(&writer, NULL, thread_rwbehind_writer, &w)
		    != 0) {
			test_fail(name, "pthread_create failed (#1233)");
			return;
		}
		/* A writer that waits keeps the next reader out. */
		while (!w.writer_out &&
		       pthread_rwlock_tryrdlock(&test_rwlock) == 0) {
			(void) pthread_rwlock_unlock(&test_rwlock);
			ownstack_nap();
		}
		if (pthread_create(&reader, NULL, thread_rwbehind_reader, &w)
		    != 0) {
			(void) pthread_join(writer, NULL);
			test_fail(name, "pthread_create failed (#1233)");
			return;
		}
		while (w.reader == MACH_PORT_NULL)
			ownstack_nap();
		asked = ownstack_settle(w.reader, &kr) == OWNSTACK_BLOCKED &&
			!w.writer_out;
		(void) pthread_join(writer, NULL);
		back = joined_in_time(reader);
		(void) pthread_rwlock_unlock(&test_rwlock);
		if (!back) {
			/* What lets every reader go: a writer that has been. */
			(void) pthread_rwlock_wrlock(&test_rwlock);
			(void) pthread_rwlock_unlock(&test_rwlock);
			(void) pthread_join(reader, NULL);
			asked = 1;
		}
		(void) mach_port_deallocate(mach_task_self(), w.reader);
		pthread_rwlock_destroy(&test_rwlock);
	}

	if (!back) {
		snprintf(buf, sizeof(buf), "the writer gave up (%d), and the "
			 "reader behind it was asleep %d s later (#1233)",
			 w.writer_rc, COND_JOIN_LIMIT_S);
		test_fail(name, buf);
	} else if (!asked) {
		printf("  [%d] %s: NOT ASKED — the writer had given up before "
		       "the reader slept, %d times (#1233)\n", ++test_num, name,
		       try);
	} else if (w.writer_rc != ETIMEDOUT || w.reader_rc != 0) {
		snprintf(buf, sizeof(buf), "the writer was answered %d and the "
			 "reader %d (#1233)", w.writer_rc, w.reader_rc);
		test_fail(name, buf);
	} else
		test_ok(name);
}

/*
 * A barrier for two has any number of threads come to it, two a turn.  One that
 * was let go by a turn and has not run since must find that it was, whatever
 * turns have gone by.
 */
struct bslept {
	int			rc;
	volatile mach_port_t	port;		/* once it is about to wait */
};

static void *
thread_bslept(void *arg)
{
	struct bslept *b = arg;

	b->port = mach_thread_self();
	b->rc = pthread_barrier_wait(&test_barrier);
	return NULL;
}

/* One more thread, asleep in the wait that `fn' makes: 1, or 0 when it could
 * not be made to. */
static int
bslept_waits(void *(*fn)(void *), struct bslept *b, pthread_t *th)
{
	kern_return_t kr = KERN_SUCCESS;

	b->rc = -2;
	b->port = MACH_PORT_NULL;
	if (pthread_create(th, NULL, fn, b) != 0)
		return 0;
	while (b->port == MACH_PORT_NULL)
		ownstack_nap();
	return ownstack_settle(b->port, &kr) == OWNSTACK_BLOCKED;
}

static void
test_barrier_two_turns(void)
{
	const char *name = "a barrier's waiter asleep for two turns goes on";
	struct bslept first, second;
	pthread_t th1, th2;
	int back, rc1, rc2;
	char buf[128];

	pthread_barrier_init(&test_barrier, NULL, 2);
	if (!bslept_waits(thread_bslept, &first, &th1) ||
	    thread_suspend(first.port) != KERN_SUCCESS) {
		test_fail(name, "no thread could be held in its wait (#1233)");
		return;
	}
	rc1 = pthread_barrier_wait(&test_barrier);	/* it is let go ... */
	if (!bslept_waits(thread_bslept, &second, &th2)) {
		test_fail(name, "no second thread came to wait (#1233)");
		return;
	}
	rc2 = pthread_barrier_wait(&test_barrier);	/* ... and another */
	(void) pthread_join(th2, NULL);
	(void) thread_resume(first.port);

	back = joined_in_time(th1);
	if (!back) {
		/* A third turn lets it go. */
		if (bslept_waits(thread_bslept, &second, &th2))
			(void) pthread_barrier_wait(&test_barrier);
		(void) pthread_join(th2, NULL);
		(void) pthread_join(th1, NULL);
	}
	if (!back) {
		snprintf(buf, sizeof(buf), "a turn let it go, it ran after "
			 "another, and it was asleep %d s later (#1233)",
			 COND_JOIN_LIMIT_S);
		test_fail(name, buf);
	} else if (rc1 != PTHREAD_BARRIER_SERIAL_THREAD ||
		   rc2 != PTHREAD_BARRIER_SERIAL_THREAD || first.rc != 0 ||
		   second.rc != 0) {
		snprintf(buf, sizeof(buf), "the two turns answered %d and %d, "
			 "and %d and %d (#1233)", rc1, first.rc, rc2,
			 second.rc);
		test_fail(name, buf);
	} else
		test_ok(name);
	(void) mach_port_deallocate(mach_task_self(), first.port);
	(void) mach_port_deallocate(mach_task_self(), second.port);
	pthread_barrier_destroy(&test_barrier);
}

/*
 * The thread that ends a turn destroys the barrier, and gives its memory to
 * something else, at once: the destroy waits for whoever was let go and is on
 * its way out, which must not look there afterwards.  POSIX does not ask for
 * it, and musl's barrier does the same (pthread_barrier.c).  The memory is
 * given to something that reads as the turn that thread waited for the end of.
 */
static volatile mach_port_t	bgone_port;

static void *
thread_bgone_resume(void *arg)
{
	parkabort_nap(PARKABORT_SETTLE_MS);
	(void) thread_resume(bgone_port);
	return NULL;
}

static void
test_barrier_destroyed_at_once(void)
{
	const char *name = "a barrier destroyed as its turn ends is left alone";
	static const pthread_barrier_t zeros;
	struct bslept b;
	pthread_t th, resumer;
	int rc, rc_destroy, back;
	char buf[128];

	pthread_barrier_init(&test_barrier, NULL, 2);
	if (!bslept_waits(thread_bslept, &b, &th) ||
	    thread_suspend(b.port) != KERN_SUCCESS) {
		test_fail(name, "no thread could be held in its wait (#1233)");
		return;
	}
	bgone_port = b.port;
	if (pthread_create(&resumer, NULL, thread_bgone_resume, NULL) != 0) {
		(void) thread_resume(b.port);
		test_fail(name, "pthread_create failed (#1233)");
		return;
	}
	rc = pthread_barrier_wait(&test_barrier);
	rc_destroy = pthread_barrier_destroy(&test_barrier);
	test_barrier = zeros;
	(void) pthread_join(resumer, NULL);

	back = joined_in_time(th);
	if (!back) {
		/* What it reads there now is another turn. */
		memset(&test_barrier, 0xff, sizeof(test_barrier));
		(void) thread_abort(b.port);
		(void) pthread_join(th, NULL);
	}
	if (!back) {
		snprintf(buf, sizeof(buf), "the thread that was let go went "
			 "back to sleep on what is there now, %d s ago (#1233)",
			 COND_JOIN_LIMIT_S);
		test_fail(name, buf);
	} else if (rc != PTHREAD_BARRIER_SERIAL_THREAD || rc_destroy != 0 ||
		   b.rc != 0) {
		snprintf(buf, sizeof(buf), "the turn answered %d and %d, and "
			 "the destroy %d (#1233)", rc, b.rc, rc_destroy);
		test_fail(name, buf);
	} else
		test_ok(name);
	(void) mach_port_deallocate(mach_task_self(), b.port);
}

/*
 * Nobody is blocked on a condition variable from the moment a broadcast has let
 * its waiters go: a wait may name another mutex then, and the variable may be
 * destroyed and its memory used again, as in the example of POSIX's page of
 * pthread_cond_destroy().  The waiter is held in its wait until both have been
 * asked, and leaves what the memory has in it by then as it is.
 */
static pthread_cond_t	cgone_cond;
static pthread_mutex_t	cgone_mtx, cgone_other;

static void *
thread_cgone(void *arg)
{
	struct bslept *b = arg;

	b->port = mach_thread_self();
	(void) pthread_mutex_lock(&cgone_mtx);
	b->rc = pthread_cond_wait(&cgone_cond, &cgone_mtx);
	(void) pthread_mutex_unlock(&cgone_mtx);
	return NULL;
}

static void
test_cond_destroyed_at_once(void)
{
	const char *name = "a condition variable is free once all are let go";
	static const pthread_cond_t zeros;
	struct timespec now;
	struct bslept b;
	pthread_t th, resumer;
	int rc_other = -1, rc_destroy, back, touched = 0;
	char buf[160];

	pthread_cond_init(&cgone_cond, NULL);
	pthread_mutex_init(&cgone_mtx, NULL);
	pthread_mutex_init(&cgone_other, NULL);
	if (!bslept_waits(thread_cgone, &b, &th) ||
	    thread_suspend(b.port) != KERN_SUCCESS) {
		test_fail(name, "no thread could be held in its wait (#1233)");
		return;
	}
	(void) pthread_mutex_lock(&cgone_mtx);
	(void) pthread_cond_broadcast(&cgone_cond);
	(void) pthread_mutex_unlock(&cgone_mtx);

	(void) pthread_mutex_lock(&cgone_other);
	if (getclock(TIMEOFDAY, &now) == 0)
		rc_other = pthread_cond_timedwait(&cgone_cond, &cgone_other,
						  &now);
	(void) pthread_mutex_unlock(&cgone_other);

	bgone_port = b.port;
	if (pthread_create(&resumer, NULL, thread_bgone_resume, NULL) != 0) {
		(void) thread_resume(b.port);
		test_fail(name, "pthread_create failed (#1233)");
		return;
	}
	rc_destroy = pthread_cond_destroy(&cgone_cond);
	if (rc_destroy == 0)
		cgone_cond = zeros;
	(void) pthread_join(resumer, NULL);
	back = joined_in_time(th);
	if (rc_destroy == 0)
		touched = memcmp(&cgone_cond, &zeros, sizeof(zeros)) != 0;

	if (rc_other != ETIMEDOUT || rc_destroy != 0) {
		snprintf(buf, sizeof(buf), "with its one waiter let go and not "
			 "out yet, a wait with another mutex was answered %d, "
			 "and the destroy %d (#1233)", rc_other, rc_destroy);
		test_fail(name, buf);
	} else if (!back || touched || b.rc != 0) {
		snprintf(buf, sizeof(buf), "the thread that was let go %s, and "
			 "its wait answered %d (#1233)",
			 !back ? "did not come back"
			 : touched ? "wrote where the variable had been"
			 : "came back", b.rc);
		test_fail(name, buf);
	} else
		test_ok(name);
	if (back) {
		pthread_mutex_destroy(&cgone_mtx);
		pthread_mutex_destroy(&cgone_other);
	}
	(void) mach_port_deallocate(mach_task_self(), b.port);
}

/* ----------------------------------------------------------------
 * #1041: libmach's string functions, the one copy of each libmach.a holds
 * now, as a program on libmach's crt0 links them.  strncat() appends at most
 * n characters and the terminator after them: the copy that ran wrote the
 * terminator over the n-th when the source was n long or longer.  strcmp()
 * and strncmp() compare unsigned chars, which the removed copy did not, and
 * strncpy() pads with zeros up to n.  They are called through volatile
 * pointers, so that the compiler's own copies of them, which fold constant
 * arguments, are not what answers.
 * ---------------------------------------------------------------- */

static char	*(*volatile ls_strncat)(char *, const char *, size_t) = strncat;
static char	*(*volatile ls_strncpy)(char *, const char *, size_t) = strncpy;
static int	 (*volatile ls_strcmp)(const char *, const char *) = strcmp;
static int	 (*volatile ls_strncmp)(const char *, const char *, size_t) = strncmp;
static size_t	 (*volatile ls_strlen)(const char *) = strlen;

static void
test_libmach_strings(void)
{
	static const struct {
		size_t		n;
		const char	*want;
	} cat[] = {
		{ 2, "abcd" },			/* n shorter than the source */
		{ 4, "abcdef" },		/* n the source's length */
		{ 9, "abcdef" },		/* n longer */
	};
	char		buf[16], detail[160];
	unsigned	i, bad = 0;

	detail[0] = 0;
	for (i = 0; i < sizeof cat / sizeof cat[0]; i++) {
		memset(buf, 'z', sizeof buf);
		buf[0] = 'a';
		buf[1] = 'b';
		buf[2] = 0;
		(void)ls_strncat(buf, "cdef", cat[i].n);
		if (memcmp(buf, cat[i].want, ls_strlen(cat[i].want) + 1) != 0) {
			buf[sizeof buf - 1] = 0;
			printf("pthread_test: strncat(\"ab\", \"cdef\", %zu) read "
			       "\"%s\" where \"%s\" is due -- WRONG (#1041)\n",
			       cat[i].n, buf, cat[i].want);
			if (bad++ == 0)
				snprintf(detail, sizeof detail, "strncat(\"ab\", "
					 "\"cdef\", %zu) read \"%s\"", cat[i].n, buf);
		}
	}
	if (ls_strcmp("\x80", "a") <= 0 || ls_strncmp("x\x80", "xa", 2) <= 0) {
		printf("pthread_test: strcmp(\"\\x80\", \"a\") answered %d and "
		       "strncmp(\"x\\x80\", \"xa\", 2) %d, where a byte past 0x7f "
		       "is the greater -- WRONG (#1041)\n", ls_strcmp("\x80", "a"),
		       ls_strncmp("x\x80", "xa", 2));
		if (bad++ == 0)
			snprintf(detail, sizeof detail, "strcmp or strncmp compared "
				 "signed chars");
	}
	memset(buf, 'z', sizeof buf);
	(void)ls_strncpy(buf, "ab", 5);
	if (memcmp(buf, "ab\0\0\0z", 6) != 0 || ls_strlen("abcdef") != 6) {
		printf("pthread_test: strncpy(\"ab\", 5) left %02x %02x %02x %02x "
		       "%02x %02x, where 61 62 00 00 00 7a are due, and "
		       "strlen(\"abcdef\") answered %zu -- WRONG (#1041)\n",
		       (unsigned char)buf[0], (unsigned char)buf[1],
		       (unsigned char)buf[2], (unsigned char)buf[3],
		       (unsigned char)buf[4], (unsigned char)buf[5],
		       ls_strlen("abcdef"));
		if (bad++ == 0)
			snprintf(detail, sizeof detail, "strncpy's padding or "
				 "strlen");
	}
	if (bad == 0)
		test_ok("libmach's strncat appends n characters and the "
			"terminator, strcmp and strncmp compare unsigned chars, "
			"strncpy pads (#1041)");
	else
		test_fail("libmach's string functions (#1041)", detail);
}

/* ----------------------------------------------------------------
 * #1013: libmach's usleep() and sleep() wait the time they are asked
 * ---------------------------------------------------------------- */

/*
 * On x86-64 they slept by clock_sleep() on the realtime clock, which has no
 * alarm there: refused at once, and they returned without waiting.  Each is
 * timed here by the monotonic clock -- URMACH_MONOTONIC_CLOCK on x86-64, the
 * realtime clock, time since boot, on i386 -- and must last at least what it
 * was asked.  And a usleep() whose thread is aborted halfway, which ends the
 * receive it waits in, must still last what it was asked: the rest is waited
 * again.  No upper bound: TCG and a loaded host lengthen a sleep, and one
 * that never ends is a silence the harness waits out.
 */

/* libmach's, as sa_mach.h says them; this test includes no sa_mach.h. */
extern void usleep(int);
extern void sleep(int);

#if defined(__x86_64__)
#define	US_CLOCK	URMACH_MONOTONIC_CLOCK
#else
#define	US_CLOCK	REALTIME_CLOCK
#endif

static int
us_now(mach_port_t clk, unsigned long long *us)
{
	tvalspec_t	t;

	if (clock_get_time(clk, &t) != KERN_SUCCESS)
		return -1;
	*us = (unsigned long long)t.tv_sec * 1000000ULL +
	      (unsigned long long)t.tv_nsec / 1000ULL;
	return 0;
}

/* The thread whose usleep(1000000) is aborted, and what it measured. */
static mach_port_t		us_clk = MACH_PORT_NULL;
static mach_port_t		us_sleeper_port = MACH_PORT_NULL;
static volatile int		us_sleeper_in;
static unsigned long long	us_sleeper_t0, us_sleeper_t1;
static int			us_sleeper_clock_ok;

static void *
us_sleeper(void *arg)
{
	(void)arg;
	us_sleeper_port = mach_thread_self();
	us_sleeper_clock_ok = us_now(us_clk, &us_sleeper_t0) == 0;
	us_sleeper_in = 1;
	usleep(1000000);
	if (us_now(us_clk, &us_sleeper_t1) != 0)
		us_sleeper_clock_ok = 0;
	return NULL;
}

/* What test_usleep_sleeps() asks, its clock taken: each failure ends it. */
static void
usleep_measured(const char *name)
{
	kern_return_t		abort_kr;
	unsigned long long	t0, t1, t2, t3, ta = 0, slept_us, slept_s, slept_ab, at;
	pthread_t		t;
	char			buf[320];
	int			i, ta_ok;

	if (us_now(us_clk, &t0) != 0) {
		test_fail(name, "the monotonic clock did not answer, so nothing was timed");
		return;
	}
	usleep(200000);
	if (us_now(us_clk, &t1) != 0 || us_now(us_clk, &t2) != 0) {
		test_fail(name, "the monotonic clock stopped answering");
		return;
	}
	sleep(1);
	if (us_now(us_clk, &t3) != 0) {
		test_fail(name, "the monotonic clock stopped answering");
		return;
	}
	slept_us = t1 - t0;
	slept_s = t3 - t2;
	/* Said at once: with sleeps that do not wait, the abort below finds
	 * its thread gone, and would say only that. */
	if (slept_us < 200000ULL || slept_s < 1000000ULL) {
		snprintf(buf, sizeof(buf), "usleep(200000) lasted %llu us and sleep(1) "
			 "%llu us by the monotonic clock: %s returned before the time "
			 "it was asked", slept_us, slept_s,
			 slept_us < 200000ULL ?
			 (slept_s < 1000000ULL ? "each" : "usleep()") : "sleep()");
		test_fail(name, buf);
		return;
	}

	/*
	 * The aborted one: the sleeper is in its receive once it has said so
	 * and half a second has gone by; thread_abort() then ends that receive.
	 */
	us_sleeper_in = 0;
	us_sleeper_port = MACH_PORT_NULL;
	if (pthread_create(&t, NULL, us_sleeper, NULL) != 0) {
		test_fail(name, "pthread_create of the thread to abort failed");
		return;
	}
	for (i = 0; i < 500 && !us_sleeper_in; i++)
		usleep(10000);
	usleep(500000);
	ta_ok = us_now(us_clk, &ta) == 0;
	abort_kr = thread_abort(us_sleeper_port);
	(void)pthread_join(t, NULL);
	if (us_sleeper_port != MACH_PORT_NULL)
		(void)mach_port_deallocate(mach_task_self(), us_sleeper_port);
	if (!ta_ok || !us_sleeper_clock_ok || abort_kr != KERN_SUCCESS) {
		snprintf(buf, sizeof(buf), "the aborted sleep could not be asked: "
			 "thread_abort() answered %d, the clock %s", (int)abort_kr,
			 ta_ok && us_sleeper_clock_ok ? "answered" : "did not answer");
		test_fail(name, buf);
		return;
	}
	slept_ab = us_sleeper_t1 - us_sleeper_t0;
	at = ta - us_sleeper_t0;

	if (slept_ab >= 1000000ULL) {
		snprintf(buf, sizeof(buf), "usleep(200000) lasted %llu us, sleep(1) %llu us, "
			 "and usleep(1000000) aborted at %llu us %llu us, by the monotonic "
			 "clock: each at least what it was asked (#1013)",
			 slept_us, slept_s, at, slept_ab);
		test_ok(buf);
	} else {
		snprintf(buf, sizeof(buf), "usleep(200000) lasted %llu us, sleep(1) %llu us, "
			 "and usleep(1000000) aborted at %llu us %llu us, by the monotonic "
			 "clock: the aborted usleep(1000000) returned before the time it "
			 "was asked", slept_us, slept_s, at, slept_ab);
		test_fail(name, buf);
	}
}

static void
test_usleep_sleeps(void)
{
	const char	*name = "usleep() and sleep() wait the time asked (#1013)";
	mach_port_t	host;
	kern_return_t	kr;

	/* mach_host_self() hands a reference each time: given back. */
	host = mach_host_self();
	kr = host_get_clock_service(host, US_CLOCK, &us_clk);
	(void)mach_port_deallocate(mach_task_self(), host);
	if (kr != KERN_SUCCESS) {
		test_fail(name, "the monotonic clock could not be asked for, so nothing was timed");
		return;
	}
	usleep_measured(name);
	(void)mach_port_deallocate(mach_task_self(), us_clk);
	us_clk = MACH_PORT_NULL;
}

/* ----------------------------------------------------------------
 * main
 * ---------------------------------------------------------------- */

/* ----------------------------------------------------------------
 * #1001: malloc(), realloc() and calloc() answer NULL for a size whose
 * header and rounding to a page do not fit in a size_t.  The sum and the
 * rounding were made in size_t: within the header's bytes of SIZE_MAX the
 * sum wrapped and a block a few bytes long came back; within a page of it
 * the rounding came to 0 and malloc() read a NULL free list, the task dying
 * where its caller expected NULL; realloc() made the same count, and calloc()
 * multiplied its two counts in size_t.  The sums that wrap are asked first,
 * each line said as it comes, so that a tree that hands out a short block
 * says so before one that dies on the next size can.
 * ---------------------------------------------------------------- */

/* libmach defines calloc() with no header that says it, as cfree() (malloc.c). */
extern void *calloc(size_t nmemb, size_t size);

static void
test_malloc_size_bounds(void)
{
	static const size_t below_max[] = {
		0, 1, 7, 8, 16,				/* the sum wraps */
		4095, 4096 - 16, 4096 - 1,		/* the rounding is 0 */
	};
	char	detail[160];
	void	*p, *q;
	unsigned i, bad = 0;

	detail[0] = 0;
	for (i = 0; i < sizeof below_max / sizeof below_max[0]; i++) {
		p = malloc((size_t)-1 - below_max[i]);
		if (p != NULL) {
			printf("pthread_test: malloc(SIZE_MAX - %zu) answered %p "
			       "-- WRONG, a block for a size that does not fit "
			       "(#1001)\n", below_max[i], p);
			if (bad++ == 0)
				snprintf(detail, sizeof detail, "malloc(SIZE_MAX "
					 "- %zu) answered a block", below_max[i]);
		}
	}
	q = malloc(16);
	for (i = 0; q != NULL && i < sizeof below_max / sizeof below_max[0];
	     i++) {
		p = realloc(q, (size_t)-1 - below_max[i]);
		if (p != NULL) {
			printf("pthread_test: realloc(16 bytes, SIZE_MAX - %zu) "
			       "answered %p -- WRONG, a block for a size that does "
			       "not fit (#1001)\n", below_max[i], p);
			if (bad++ == 0)
				snprintf(detail, sizeof detail, "realloc(SIZE_MAX "
					 "- %zu) answered a block", below_max[i]);
			q = p;
		}
	}
	p = calloc((size_t)-1 / 2 + 2, 2);
	if (p != NULL) {
		printf("pthread_test: calloc(SIZE_MAX / 2 + 2, 2) answered %p -- "
		       "WRONG, its product wrapped (#1001)\n", p);
		if (bad++ == 0)
			snprintf(detail, sizeof detail, "calloc's product wrapped");
	}
	free(q);
	if (bad == 0)
		test_ok("malloc, realloc and calloc answer NULL for a size past "
			"SIZE_MAX less a header and a page (#1001)");
	else
		test_fail("malloc's size bounds (#1001)", detail);
}

int
main(int argc, char **argv)
{
	/* Mirror printf onto gpu_server's text plane so test output lands
	 * on the QEMU/VGA window too, not only the serial console.  Async
	 * because servers launch in parallel and gpu_server may not be
	 * netname-registered yet. */
	/*
	 * ⚠️ BEFORE gpu_console_init_async, which is async because it starts a
	 * thread.  This has to be the first thing main() does or the number it
	 * takes is the locked one under another name (#542).
	 */
	malloc_bench_single();

	(void)gpu_console_init_async("pthread_test", 100u, 50u);

	printf("pthread_test: starting\n");
	test_num = 0;

	/*
	 * #667: first, before any other case uses a static object.  With
	 * the fix taken out, a static mutex's first use can leave the mutex
	 * held for good, and a case that comes after one never reaches these:
	 * cond_broadcast's mutex stopped five boots of six that way.
	 */
	test_static_mutex_first_lock();
	test_static_cond_first_use();

	/*
	 * #925: early, before the pool is used heavily.  The ablation that
	 * reverts the park's re-check makes an aborted park re-run its
	 * function and corrupt the pool; a later pool use then hangs, and a
	 * hung pthread_test never prints this arm's verdict.  Run first, where
	 * the abort is the only thing that touches the parked thread, so the
	 * FAIL goes out before anything can hang.
	 */
	test_park_survives_abort();

	test_create_join();
	test_cond_signal();
	test_cond_broadcast();
	test_tsd();
	test_once();
	test_cancel();
	test_stacksize_attr();
	test_rwlock_func();
	test_barrier_func();
	test_spinlock_func();
	test_errno_threadsafe();
	test_mutex_errorcheck();
	test_mutex_recursive();
	test_mutex_timedlock();
	test_mutex_bench();
	test_thread_name_kernel();
	test_signals();
	test_thread_pool_bench();
	{
		extern int sched_yield(void);
		extern int pthread_yield(void);
		if (sched_yield() == 0 && pthread_yield() == 0)
			test_ok("yield (sched_yield/pthread_yield)");
		else
			test_fail("yield", "non-zero return");
	}
	test_timedjoin_np();
	test_setschedprio();
	test_setschedparam();
	test_explicit_sched();
	test_malloc_under_threads();
	test_malloc_size_bounds();
	test_usleep_sleeps();
	test_malloc_bench();
	test_trap_vs_rpc_bench();
	test_trap_sweep();
	test_futex_wait_page_unmapped();
	test_exit_keeps_own_stack();
	test_join_survives_abort();
	test_rwlock_writer_gives_up();			/* #1233 */
	test_barrier_two_turns();
	test_barrier_destroyed_at_once();
	test_cond_destroyed_at_once();
	test_libmach_strings();				/* #1041 */

	if (pass)
		printf("pthread_test: ALL %d TESTS PASSED\n", test_num);
	else
		printf("pthread_test: SOME TESTS FAILED\n");

	return pass ? 0 : 1;
}
