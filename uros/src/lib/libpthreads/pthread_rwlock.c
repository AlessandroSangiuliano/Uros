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
 *   Read-write lock support (POSIX.1-2001)
 *
 * Implements multiple-reader / exclusive-writer semantics using
 * Mach kernel semaphores for blocking.  Writer-preference: when a
 * writer is waiting, new readers block to prevent writer starvation.
 */

#include "pthread_internals.h"
#include <sys/timers.h>		/* For struct timespec and getclock(). */

/*
 * #324: block/wake via urmach_futex on two generation counters instead of
 * the reader/writer Mach semaphores.  We repurpose the 32-bit reader_sem /
 * writer_sem slots (no longer ports) as those counters.  All lock state
 * (readers/writer/blocked_writers) stays under rwlock->lock; a blocker
 * snapshots the relevant seq under the lock and FUTEX_WAITs on it, an
 * unlocker bumps the seq under the lock then wakes — so a wake racing a
 * not-yet-blocked waiter is never lost.
 */
#define RWL_RSEQ(r)	((volatile int *)&(r)->reader_sem)
#define RWL_WSEQ(r)	((volatile int *)&(r)->writer_sem)

int
pthread_rwlockattr_init(pthread_rwlockattr_t *attr)
{
	attr->sig = _PTHREAD_RWLOCK_ATTR_SIG;
	attr->pshared = 0;
	return (ESUCCESS);
}

int
pthread_rwlockattr_destroy(pthread_rwlockattr_t *attr)
{
	attr->sig = _PTHREAD_NO_SIG;
	return (ESUCCESS);
}

int
pthread_rwlockattr_getpshared(const pthread_rwlockattr_t *attr, int *pshared)
{
	if (attr->sig != _PTHREAD_RWLOCK_ATTR_SIG)
		return (EINVAL);
	if (pshared != (int *)NULL)
		*pshared = attr->pshared;
	return (ESUCCESS);
}

int
pthread_rwlockattr_setpshared(pthread_rwlockattr_t *attr, int pshared)
{
	if (attr->sig != _PTHREAD_RWLOCK_ATTR_SIG)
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
pthread_rwlock_init(pthread_rwlock_t *rwlock,
		    const pthread_rwlockattr_t *attr)
{
	LOCK_INIT(rwlock->lock);
	rwlock->sig = _PTHREAD_RWLOCK_SIG;
	rwlock->readers = 0;
	rwlock->writer = 0;
	rwlock->blocked_writers = 0;
	*RWL_RSEQ(rwlock) = 0;		/* #324: futex seq counters, not ports */
	*RWL_WSEQ(rwlock) = 0;
	return (ESUCCESS);
}

int
pthread_rwlock_destroy(pthread_rwlock_t *rwlock)
{
	if (rwlock->sig != _PTHREAD_RWLOCK_SIG)
		return (EINVAL);

	LOCK(rwlock->lock);
	if (rwlock->readers != 0 || rwlock->writer != 0) {
		UNLOCK(rwlock->lock);
		return (EBUSY);
	}
	rwlock->sig = _PTHREAD_NO_SIG;
	UNLOCK(rwlock->lock);
	/* #324: no kernel objects to free. */
	return (ESUCCESS);
}

int
pthread_rwlock_rdlock(pthread_rwlock_t *rwlock)
{
	if (rwlock->sig != _PTHREAD_RWLOCK_SIG)
		return (EINVAL);

	LOCK(rwlock->lock);
	/*
	 * Block while a writer holds the lock or writers are waiting
	 * (writer-preference to prevent starvation).
	 */
	while (rwlock->writer || rwlock->blocked_writers > 0) {
		int s = *RWL_RSEQ(rwlock);
		UNLOCK(rwlock->lock);
		(void) _pthread_futex_wait(RWL_RSEQ(rwlock), s, 0);
		LOCK(rwlock->lock);
	}
	rwlock->readers++;
	UNLOCK(rwlock->lock);
	return (ESUCCESS);
}

int
pthread_rwlock_tryrdlock(pthread_rwlock_t *rwlock)
{
	if (rwlock->sig != _PTHREAD_RWLOCK_SIG)
		return (EINVAL);

	LOCK(rwlock->lock);
	if (rwlock->writer || rwlock->blocked_writers > 0) {
		UNLOCK(rwlock->lock);
		return (EBUSY);
	}
	rwlock->readers++;
	UNLOCK(rwlock->lock);
	return (ESUCCESS);
}

/*
 * The two helpers this file had are gone (#425): both are _pthread_timeout_ms()
 * in <pthread_internals.h> now, which is where the other three timed waits get
 * theirs.  They were a private copy of the same arithmetic, with the same two
 * defects -- getclock()'s failure ignored, leaving `now' uninitialised, and a
 * 64-bit subtraction assigned into tvalspec_t's 32-bit fields.
 */

int
pthread_rwlock_timedrdlock(pthread_rwlock_t *rwlock,
			   const struct timespec *abstime)
{
	kern_return_t kr;
	unsigned int tmo_ms;

	if (rwlock->sig != _PTHREAD_RWLOCK_SIG)
		return (EINVAL);

	LOCK(rwlock->lock);
	while (rwlock->writer || rwlock->blocked_writers > 0) {
		int s = *RWL_RSEQ(rwlock);
		UNLOCK(rwlock->lock);
		if (_pthread_timeout_ms(abstime, &tmo_ms) != 0)
			return (ETIMEDOUT);
		kr = _pthread_futex_wait(RWL_RSEQ(rwlock), s, tmo_ms);
		if (kr == KERN_OPERATION_TIMED_OUT)
			return (ETIMEDOUT);
		LOCK(rwlock->lock);
	}
	rwlock->readers++;
	UNLOCK(rwlock->lock);
	return (ESUCCESS);
}

/*
 * #1233: a writer that waited gives up at its deadline.  The readers behind it
 * wait for as long as a writer is waiting, and the last one to give up lets
 * them go on; where a writer has the lock, that one wakes them as it lets go
 * of it.  They were left asleep: the readers in front of the writer wake a
 * writer as they leave, and with none waiting they wake nobody.
 */
static int
rwlock_writer_gives_up(pthread_rwlock_t *rwlock)
{
	int go_on;

	LOCK(rwlock->lock);
	rwlock->blocked_writers--;
	go_on = rwlock->blocked_writers == 0 && !rwlock->writer;
	if (go_on)
		(*RWL_RSEQ(rwlock))++;
	UNLOCK(rwlock->lock);
	if (go_on)
		_pthread_futex_wake_all(RWL_RSEQ(rwlock));
	return (ETIMEDOUT);
}

int
pthread_rwlock_timedwrlock(pthread_rwlock_t *rwlock,
			   const struct timespec *abstime)
{
	kern_return_t kr;
	unsigned int tmo_ms;

	if (rwlock->sig != _PTHREAD_RWLOCK_SIG)
		return (EINVAL);

	LOCK(rwlock->lock);
	rwlock->blocked_writers++;
	while (rwlock->writer || rwlock->readers > 0) {
		int s = *RWL_WSEQ(rwlock);
		UNLOCK(rwlock->lock);
		if (_pthread_timeout_ms(abstime, &tmo_ms) != 0)
			return (rwlock_writer_gives_up(rwlock));
		kr = _pthread_futex_wait(RWL_WSEQ(rwlock), s, tmo_ms);
		if (kr == KERN_OPERATION_TIMED_OUT)
			return (rwlock_writer_gives_up(rwlock));
		LOCK(rwlock->lock);
	}
	rwlock->blocked_writers--;
	rwlock->writer = 1;
	UNLOCK(rwlock->lock);
	return (ESUCCESS);
}

int
pthread_rwlock_wrlock(pthread_rwlock_t *rwlock)
{
	if (rwlock->sig != _PTHREAD_RWLOCK_SIG)
		return (EINVAL);

	LOCK(rwlock->lock);
	rwlock->blocked_writers++;
	while (rwlock->writer || rwlock->readers > 0) {
		int s = *RWL_WSEQ(rwlock);
		UNLOCK(rwlock->lock);
		(void) _pthread_futex_wait(RWL_WSEQ(rwlock), s, 0);
		LOCK(rwlock->lock);
	}
	rwlock->blocked_writers--;
	rwlock->writer = 1;
	UNLOCK(rwlock->lock);
	return (ESUCCESS);
}

int
pthread_rwlock_trywrlock(pthread_rwlock_t *rwlock)
{
	if (rwlock->sig != _PTHREAD_RWLOCK_SIG)
		return (EINVAL);

	LOCK(rwlock->lock);
	if (rwlock->writer || rwlock->readers > 0) {
		UNLOCK(rwlock->lock);
		return (EBUSY);
	}
	rwlock->writer = 1;
	UNLOCK(rwlock->lock);
	return (ESUCCESS);
}

int
pthread_rwlock_unlock(pthread_rwlock_t *rwlock)
{
	if (rwlock->sig != _PTHREAD_RWLOCK_SIG)
		return (EINVAL);

	LOCK(rwlock->lock);
	if (rwlock->writer) {
		/* Writer releasing — prefer waiting writers */
		rwlock->writer = 0;
		if (rwlock->blocked_writers > 0) {
			(*RWL_WSEQ(rwlock))++;
			UNLOCK(rwlock->lock);
			_pthread_futex_wake_one(RWL_WSEQ(rwlock));
		} else {
			(*RWL_RSEQ(rwlock))++;
			UNLOCK(rwlock->lock);
			/* Wake all blocked readers */
			_pthread_futex_wake_all(RWL_RSEQ(rwlock));
		}
	} else if (rwlock->readers > 0) {
		rwlock->readers--;
		if (rwlock->readers == 0 && rwlock->blocked_writers > 0) {
			(*RWL_WSEQ(rwlock))++;
			UNLOCK(rwlock->lock);
			_pthread_futex_wake_one(RWL_WSEQ(rwlock));
		} else {
			UNLOCK(rwlock->lock);
		}
	} else {
		UNLOCK(rwlock->lock);
		return (EINVAL);
	}
	return (ESUCCESS);
}
