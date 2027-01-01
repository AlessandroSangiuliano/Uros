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
 * sleeps for what is left of its time.  One that was sent (#965) is told of with the
 * lock let go too, and its slot is nobody else's until it has been: whether it was
 * sent is read with the lock held, for the slot of one that somebody slept for can
 * have been sent from by then.
 */

#include "libdriver.h"

#include <mach.h>
#include <mach/urmach_futex.h>
#include <string.h>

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

/* With the lock held: the command of `slot' is not there any more, and if it was given
 * alone the others may be again. */
static void
not_alone(struct driver_commands *q, unsigned int slot)
{
	if (q->only == slot + 1)
		q->only = q->alone = 0;
}

/*
 * A slot, slept for on `freed', which moves with every slot that is let go of and with
 * every one that is lost.  Alone, none is given to anybody else from now on, and all but
 * those that are lost have to be free.
 */
int
driver_command_begin_within(struct driver_commands *q, int alone, unsigned int ms,
			    int *mine)
{
	unsigned int	s, freed, lost, most;

	for (;;) {
		pthread_mutex_lock(&q->lock);
		for (lost = 0, s = 0; s < q->n; s++)
			lost += (q->lost & SLOT(s)) != 0;
		if (alone && !q->alone)
			q->alone = *mine = 1;
		most = !alone ? q->alone ? 0 : q->n : *mine ? lost + 1 : 0;
		if (lost < q->n && q->taken < most)
			break;
		if (lost == q->n) {
			if (*mine)
				q->alone = 0;
			pthread_mutex_unlock(&q->lock);
			return -1;
		}
		freed = q->freed;
		pthread_mutex_unlock(&q->lock);
		if (urmach_futex(&q->freed,
				 URMACH_FUTEX_WAIT | URMACH_FUTEX_PRIVATE, freed, ms,
				 NULL) == KERN_OPERATION_TIMED_OUT)
			return DRIVER_COMMAND_NOT_YET;
	}
	for (s = 0; q->state[s] != FREE; s++)
		;
	q->state[s] = TAKEN;
	q->taken++;
	if (alone)
		q->only = s + 1;
	pthread_mutex_unlock(&q->lock);
	return (int)s;
}

int
driver_command_begin(struct driver_commands *q)
{
	int	kept = 0;

	return driver_command_begin_within(q, 0, 0, &kept);
}

uint32_t
driver_command_send(struct driver_commands *q, unsigned int slot,
		    driver_command_over_t *over, void *its)
{
	uint32_t	number;

	pthread_mutex_lock(&q->lock);
	__atomic_store_n(&q->state[slot], GIVEN, __ATOMIC_RELAXED);
	q->sent[slot].over = over;
	q->sent[slot].its = its;
	q->sent[slot].number = number = ++q->number;
	q->given |= SLOT(slot);
	q->count.given++;
	q->ops->give(q->arg, slot);
	pthread_mutex_unlock(&q->lock);
	return number;
}

void
driver_command_give(struct driver_commands *q, unsigned int slot)
{
	(void)driver_command_send(q, slot, NULL, NULL);
}

/* What the device is done with, what of that it did not carry out, and what of it was
 * sent: a bit each. */
struct seen {
	uint64_t	over, failed, sent;
};

/* With the lock held: the device asked. */
static struct seen
ask(struct driver_commands *q)
{
	struct seen	saw = { 0, 0, 0 };
	unsigned int	s;

	if (q->given == 0)
		return saw;
	q->count.looks++;
	saw.over = q->ops->over(q->arg, q->given, &saw.failed) & q->given;
	saw.failed &= saw.over;
	q->given &= ~saw.over;
	for (s = 0; s < q->n; s++)
		if (saw.over & SLOT(s)) {
			if (q->sent[s].over != NULL)
				saw.sent |= SLOT(s);
			__atomic_store_n(&q->state[s], saw.failed & SLOT(s)
					 ? FAILED : DONE, __ATOMIC_RELEASE);
		}
	return saw;
}

/*
 * And without it: whoever sleeps for one of them is woken, and who sent one is told.
 */
static void
tell(struct driver_commands *q, struct seen saw)
{
	unsigned int	s, failed = 0;

	for (s = 0; s < DRIVER_COMMANDS_MAX; s++)
		failed += (saw.failed & SLOT(s)) != 0;
	for (s = 0; s < DRIVER_COMMANDS_MAX; s++) {
		int	bad = (saw.failed & SLOT(s)) != 0;

		if ((saw.over & SLOT(s)) == 0)
			continue;
		if (saw.sent & SLOT(s))
			q->sent[s].over(q->sent[s].its, s, bad ? KERN_FAILURE
					: KERN_SUCCESS, bad ? failed - 1 : 0);
		else
			(void)urmach_futex(&q->state[s], URMACH_FUTEX_WAKE
					   | URMACH_FUTEX_PRIVATE, 1, 0, NULL);
	}
}

void
driver_commands_look(struct driver_commands *q)
{
	struct seen	saw;

	pthread_mutex_lock(&q->lock);
	saw = ask(q);
	pthread_mutex_unlock(&q->lock);
	tell(q, saw);
}

/* Whether it is GIVEN still, `ms' after this was called. */
static int
slept_out(struct driver_commands *q, unsigned int slot, unsigned int ms)
{
	const int64_t	t0 = driver_now_ms();
	int64_t		t, gone = 0;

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
		/* Where it does not answer, the kernel's own is what is left. */
		t = driver_now_ms();
		gone = t0 >= 0 && t >= 0 ? t - t0 : 0;
	}
	return __atomic_load_n(&q->state[slot], __ATOMIC_ACQUIRE) == GIVEN;
}

/*
 * The deadline of the command in `slot', sent under `number', and it is not known to be
 * over.  The device is asked once more, and what is over by now is told.  DONE where
 * that one was over already, or GIVEN, and found so now; LOST where it is the device's
 * for good.
 */
static unsigned int
at_deadline(struct driver_commands *q, unsigned int slot, uint32_t number)
{
	struct seen	saw = { 0, 0, 0 };
	unsigned int	was = DONE;

	pthread_mutex_lock(&q->lock);
	if (q->state[slot] == GIVEN && q->sent[slot].number == number) {
		saw = ask(q);
		if (q->state[slot] != GIVEN) {
			q->count.at_deadline++;
			was = GIVEN;
		} else {
			q->state[slot] = was = LOST;
			q->given &= ~SLOT(slot);
			q->lost |= SLOT(slot);
			q->count.late++;
			q->freed++;	/* none may be left to sleep for */
			not_alone(q, slot);
		}
	}
	pthread_mutex_unlock(&q->lock);
	tell(q, saw);
	if (was == LOST)
		(void)urmach_futex(&q->freed, URMACH_FUTEX_WAKE
				   | URMACH_FUTEX_PRIVATE, INT32_MAX, 0, NULL);
	return was;
}

kern_return_t
driver_command_wait(struct driver_commands *q, unsigned int slot,
		    unsigned int ms)
{
	if (slept_out(q, slot, ms))
		switch (at_deadline(q, slot, q->sent[slot].number)) {
		case LOST:
			return KERN_OPERATION_TIMED_OUT;
		case GIVEN:
			driver_log(q->d, "command %u was over, and its interrupt "
				   "never came: found when its %u ms were up",
				   slot, ms);
		}
	return __atomic_load_n(&q->state[slot], __ATOMIC_ACQUIRE) == DONE
	       ? KERN_SUCCESS : KERN_FAILURE;
}

void
driver_command_late(struct driver_commands *q, unsigned int slot, uint32_t number)
{
	driver_command_over_t	*over;
	void			*its;

	pthread_mutex_lock(&q->lock);
	over = q->sent[slot].over;
	its = q->sent[slot].its;
	pthread_mutex_unlock(&q->lock);
	/* Lost, the slot is nobody's again, and what was read of it stays so. */
	if (at_deadline(q, slot, number) == LOST)
		over(its, slot, KERN_OPERATION_TIMED_OUT, 0);
}

void
driver_command_end(struct driver_commands *q, unsigned int slot)
{
	int	mine, given, all;

	pthread_mutex_lock(&q->lock);
	given = q->state[slot] == GIVEN;
	mine = q->state[slot] != LOST && !given;
	/* One is enough where any of them will do.  Where one waits for all the slots,
	 * or has had them, it has to be that one, or everybody. */
	all = q->alone;
	if (mine) {
		q->state[slot] = FREE;
		q->taken--;
		q->freed++;
		not_alone(q, slot);
	}
	pthread_mutex_unlock(&q->lock);
	if (given)
		driver_log(q->d, "WRONG -- command %u was let go of, never waited "
			   "for, and the device has it still", slot);
	if (mine)
		(void)urmach_futex(&q->freed, URMACH_FUTEX_WAKE
				   | URMACH_FUTEX_PRIVATE, all ? INT32_MAX : 1,
				   0, NULL);
}
