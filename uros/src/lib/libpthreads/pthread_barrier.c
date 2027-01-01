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
 * POSIX Pthread Library
 *   Barrier support (POSIX.1-2001)
 *
 * A barrier blocks until 'count' threads have called wait().
 * One thread receives PTHREAD_BARRIER_SERIAL_THREAD, the rest get 0.
 *
 * #1233: `phase' counts the turns, and it is what the rest wait on: a thread
 * goes on when it is no longer what it was as that thread came.  It was a 0
 * and a 1 in turn, which a second turn put back to what it was: a thread that
 * had been let go and had not run before that one ended -- a barrier has any
 * number of threads come to it, and not only `count' -- found its own phase
 * there and slept again, until a third.
 *
 * And a thread that has been let go looks at the phase once more on its way
 * out, by when the one that ended the turn may have destroyed the barrier and
 * given its memory to something else.  POSIX has that undefined until the
 * others have returned from the call, which nothing tells that thread, and
 * musl's barrier waits for them.  So does pthread_barrier_destroy(): `inside'
 * is how many are still to go, with a bit there that has the last one wake it.
 */

#include "pthread_internals.h"

#define BARRIER_ENDING	0x40000000

int
pthread_barrierattr_init(pthread_barrierattr_t *attr)
{
	attr->sig = _PTHREAD_BARRIER_ATTR_SIG;
	attr->pshared = 0;
	return (ESUCCESS);
}

int
pthread_barrierattr_destroy(pthread_barrierattr_t *attr)
{
	attr->sig = _PTHREAD_NO_SIG;
	return (ESUCCESS);
}

int
pthread_barrierattr_getpshared(const pthread_barrierattr_t *attr, int *pshared)
{
	if (attr->sig != _PTHREAD_BARRIER_ATTR_SIG)
		return (EINVAL);
	if (pshared != (int *)NULL)
		*pshared = attr->pshared;
	return (ESUCCESS);
}

int
pthread_barrierattr_setpshared(pthread_barrierattr_t *attr, int pshared)
{
	if (attr->sig != _PTHREAD_BARRIER_ATTR_SIG)
		return (EINVAL);
	if (pshared == PTHREAD_PROCESS_PRIVATE)
	{
		attr->pshared = pshared;
		return (ESUCCESS);
	}
	if (pshared == PTHREAD_PROCESS_SHARED)
		return (ENOTSUP);
	return (EINVAL);
}

int
pthread_barrier_init(pthread_barrier_t *barrier,
		     const pthread_barrierattr_t *attr,
		     unsigned count)
{
	if (count == 0)
		return (EINVAL);

	LOCK_INIT(barrier->lock);
	barrier->sig = _PTHREAD_BARRIER_SIG;
	barrier->count = (int)count;
	barrier->waiting = 0;
	barrier->phase = 0;
	barrier->inside = 0;
	/* #324: the phase below is itself the futex word — no Mach
	 * semaphore is needed. */
	return (ESUCCESS);
}

int
pthread_barrier_destroy(pthread_barrier_t *barrier)
{
	int inside;

	if (barrier->sig != _PTHREAD_BARRIER_SIG)
		return (EINVAL);

	LOCK(barrier->lock);
	if (barrier->waiting != 0) {
		UNLOCK(barrier->lock);
		return (EBUSY);
	}
	barrier->sig = _PTHREAD_NO_SIG;
	UNLOCK(barrier->lock);
	/* #1233: those let go and not out yet.  The last one's wakeup may come
	 * after this has returned: it names the address and does not look. */
	inside = __atomic_or_fetch(&barrier->inside, BARRIER_ENDING,
				   __ATOMIC_ACQ_REL);
	while (inside != BARRIER_ENDING) {
		(void) _pthread_futex_wait(&barrier->inside, inside, 0);
		inside = __atomic_load_n(&barrier->inside, __ATOMIC_ACQUIRE);
	}
	/* #324: no kernel object to free. */
	return (ESUCCESS);
}

int
pthread_barrier_wait(pthread_barrier_t *barrier)
{
	int my_phase;

	if (barrier->sig != _PTHREAD_BARRIER_SIG)
		return (EINVAL);

	LOCK(barrier->lock);
	my_phase = barrier->phase;
	barrier->waiting++;

	if (barrier->waiting == barrier->count) {
		/* Last thread: the next phase, and everyone released.  It wraps
		 * after four thousand million turns, unsigned. */
		barrier->waiting = 0;
		__atomic_store_n(&barrier->phase, (int)((unsigned)my_phase + 1),
				 __ATOMIC_RELEASE);
		UNLOCK(barrier->lock);
		/* Wake all (count - 1) blocked threads on the phase word */
		_pthread_futex_wake_all(&barrier->phase);
		return (PTHREAD_BARRIER_SERIAL_THREAD);
	}

	/* Not last: block while the phase still reads my_phase.  A turn that
	 * ends after this snapshot makes urmach_futex return at once (no lost
	 * wakeup); the loop also absorbs any spurious wakeup.  The count is
	 * taken from without the lock, below. */
	__atomic_add_fetch(&barrier->inside, 1, __ATOMIC_RELAXED);
	UNLOCK(barrier->lock);
	while (__atomic_load_n(&barrier->phase, __ATOMIC_ACQUIRE) == my_phase)
		(void) _pthread_futex_wait(&barrier->phase, my_phase, 0);
	if (__atomic_sub_fetch(&barrier->inside, 1, __ATOMIC_ACQ_REL)
	    == BARRIER_ENDING)
		_pthread_futex_wake_all(&barrier->inside);
	return (ESUCCESS);
}
