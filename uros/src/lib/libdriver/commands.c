/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 */

/*
 * The commands a device was given and is not done with (#914): libdriver.h says
 * what they are for and what a module owes.  Here, who sleeps and who wakes.
 *
 * A slot goes FREE, TAKEN by the thread that will give its command, GIVEN to the
 * device, and then DONE or FAILED, as the device says, or LOST when its deadline
 * has passed and the device is not done.  Its word is what the giver sleeps on.
 * Every change is made under the lock, and so are the giving and the asking: a
 * look between a slot marked GIVEN and the device told of it would find a command
 * that the device is not carrying out, and call it over.
 *
 * The wakes are made with the lock let go.  By then the slot may be another
 * command's, whose giver wakes for nothing, sees that it is GIVEN still, and
 * sleeps for what is left of its time.
 */

#include "libdriver.h"

#include <mach.h>
#include <mach/urmach_futex.h>
#include <string.h>
#include <sys/timers.h>			/* getclock() */

enum { FREE, TAKEN, GIVEN, DONE, FAILED, LOST };

#define SLOT(s)		((uint64_t)1 << (s))

kern_return_t
driver_commands_init(struct driver_commands *q, struct driver *d,
		     const struct driver_commands_ops *ops, void *arg,
		     unsigned int n)
{
	if (n == 0 || n > DRIVER_COMMANDS_MAX || ops->give == NULL ||
	    ops->over == NULL)
		return KERN_INVALID_ARGUMENT;
	memset(q, 0, sizeof *q);
	q->d = d;
	q->ops = ops;
	q->arg = arg;
	q->n = n;
	return pthread_mutex_init(&q->lock, NULL) == 0 ? KERN_SUCCESS
						       : KERN_FAILURE;
}

void
driver_commands_end(struct driver_commands *q)
{
	if (q->n == 0)
		return;
	if (q->given != 0)
		driver_log(q->d, "WRONG -- the queue of its commands ends with "
			   "some that the device has still, 0x%llx",
			   (unsigned long long)q->given);
	(void)pthread_mutex_destroy(&q->lock);
	q->n = 0;
}

void
driver_commands_depth(struct driver_commands *q, unsigned int n)
{
	pthread_mutex_lock(&q->lock);
	if (n != 0 && n < q->n)
		q->n = n;
	pthread_mutex_unlock(&q->lock);
}

int
driver_command_begin(struct driver_commands *q)
{
	unsigned int	s, freed;

	for (;;) {
		pthread_mutex_lock(&q->lock);
		if (q->taken < q->n)
			break;
		if (q->lost == (q->n == 64 ? ~(uint64_t)0 : SLOT(q->n) - 1)) {
			pthread_mutex_unlock(&q->lock);
			return -1;
		}
		freed = q->freed;
		pthread_mutex_unlock(&q->lock);
		(void)urmach_futex(&q->freed,
				   URMACH_FUTEX_WAIT | URMACH_FUTEX_PRIVATE,
				   freed, 0, NULL);
	}
	for (s = 0; q->state[s] != FREE; s++)
		;
	q->state[s] = TAKEN;
	q->taken++;
	pthread_mutex_unlock(&q->lock);
	return (int)s;
}

void
driver_command_give(struct driver_commands *q, unsigned int slot)
{
	pthread_mutex_lock(&q->lock);
	__atomic_store_n(&q->state[slot], GIVEN, __ATOMIC_RELAXED);
	q->given |= SLOT(slot);
	q->count.given++;
	q->ops->give(q->arg, slot);
	pthread_mutex_unlock(&q->lock);
}

/* With the lock held: the device asked, and what it is done with, a bit each. */
static uint64_t
ask(struct driver_commands *q)
{
	uint64_t	over, failed = 0;
	unsigned int	s;

	if (q->given == 0)
		return 0;
	q->count.looks++;
	over = q->ops->over(q->arg, q->given, &failed) & q->given;
	q->given &= ~over;
	for (s = 0; s < q->n; s++)
		if (over & SLOT(s))
			__atomic_store_n(&q->state[s], failed & SLOT(s) ? FAILED
					 : DONE, __ATOMIC_RELEASE);
	return over;
}

static void
wake(struct driver_commands *q, uint64_t over)
{
	unsigned int	s;

	for (s = 0; over != 0; s++, over >>= 1)
		if (over & 1)
			(void)urmach_futex(&q->state[s], URMACH_FUTEX_WAKE
					   | URMACH_FUTEX_PRIVATE, 1, 0, NULL);
}

void
driver_commands_look(struct driver_commands *q)
{
	uint64_t	over;

	pthread_mutex_lock(&q->lock);
	over = ask(q);
	pthread_mutex_unlock(&q->lock);
	wake(q, over);
}

/* Milliseconds gone since `t0', or -1 where the clock does not answer. */
static int64_t
gone_ms(const struct timespec *t0)
{
	struct timespec	t;

	if (getclock(TIMEOFDAY, &t) != 0)
		return -1;
	return (int64_t)(t.tv_sec - t0->tv_sec) * 1000
	       + (t.tv_nsec - t0->tv_nsec) / 1000000;
}

/* Whether it is GIVEN still, `ms' after this was called. */
static int
slept_out(struct driver_commands *q, unsigned int slot, unsigned int ms)
{
	struct timespec	t0;
	int		clocked = getclock(TIMEOFDAY, &t0) == 0;
	int64_t		gone = 0;

	while (gone < (int64_t)ms) {
		if (__atomic_load_n(&q->state[slot], __ATOMIC_ACQUIRE) != GIVEN)
			return 0;
		/*
		 * The kernel says when the whole of it has passed.  Any other
		 * return is a wake, for this command or for the one before it
		 * in the slot, or a wait that something ended, and what is left
		 * is asked of the clock.
		 */
		if (urmach_futex(&q->state[slot],
				 URMACH_FUTEX_WAIT | URMACH_FUTEX_PRIVATE, GIVEN,
				 ms - (unsigned int)gone, NULL)
		    == KERN_OPERATION_TIMED_OUT)
			break;
		if (clocked && (gone = gone_ms(&t0)) < 0)
			clocked = 0;
		if (!clocked)
			gone = 0;	/* and the kernel's own is what is left */
	}
	return __atomic_load_n(&q->state[slot], __ATOMIC_ACQUIRE) == GIVEN;
}

kern_return_t
driver_command_wait(struct driver_commands *q, unsigned int slot,
		    unsigned int ms)
{
	if (slept_out(q, slot, ms)) {
		uint64_t	over;
		int		found, late;

		pthread_mutex_lock(&q->lock);
		found = q->state[slot] == GIVEN;	/* or since then */
		over = found ? ask(q) : 0;
		late = q->state[slot] == GIVEN;
		if (late) {
			q->state[slot] = LOST;
			q->given &= ~SLOT(slot);
			q->lost |= SLOT(slot);
			q->count.late++;
			q->freed++;	/* none may be left to sleep for */
		} else if (found) {
			q->count.at_deadline++;
		}
		pthread_mutex_unlock(&q->lock);
		wake(q, over & ~SLOT(slot));
		if (late) {
			(void)urmach_futex(&q->freed, URMACH_FUTEX_WAKE
					   | URMACH_FUTEX_PRIVATE, INT32_MAX, 0,
					   NULL);
			return KERN_OPERATION_TIMED_OUT;
		}
		if (found)
			driver_log(q->d, "command %u was over, and its interrupt "
				   "never came: found when its %u ms were up",
				   slot, ms);
	}
	return __atomic_load_n(&q->state[slot], __ATOMIC_ACQUIRE) == DONE
	       ? KERN_SUCCESS : KERN_FAILURE;
}

void
driver_command_end(struct driver_commands *q, unsigned int slot)
{
	int	mine, given;

	pthread_mutex_lock(&q->lock);
	given = q->state[slot] == GIVEN;
	mine = q->state[slot] != LOST && !given;
	if (mine) {
		q->state[slot] = FREE;
		q->taken--;
		q->freed++;
	}
	pthread_mutex_unlock(&q->lock);
	if (given)
		driver_log(q->d, "WRONG -- command %u was let go of, never waited "
			   "for, and the device has it still", slot);
	if (mine)
		(void)urmach_futex(&q->freed, URMACH_FUTEX_WAKE
				   | URMACH_FUTEX_PRIVATE, 1, 0, NULL);
}
