/*-
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Copyright (c) 1982, 1986, 1991, 1993
 *	The Regents of the University of California.  All rights reserved.
 * (c) UNIX System Laboratories, Inc.
 * All or some portions of this file are derived from material licensed
 * to the University of California by American Telephone and Telegraph
 * Co. or Unix System Laboratories, Inc. and are reproduced herein with
 * the permission of UNIX System Laboratories, Inc.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 * 3. Neither the name of the University nor the names of its contributors
 *    may be used to endorse or promote products derived from this software
 *    without specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE REGENTS AND CONTRIBUTORS ``AS IS'' AND
 * ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
 * ARE DISCLAIMED.  IN NO EVENT SHALL THE REGENTS OR CONTRIBUTORS BE LIABLE
 * FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
 * DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS
 * OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION)
 * HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT
 * LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY
 * OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF
 * SUCH DAMAGE.
 */
/*
 * Ported to UrMach from FreeBSD's sys/kern/kern_timeout.c at main
 * c4f92e9f77ef, last changed in 67f3eac87e41 (#1025).  The changes Copyright
 * (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>, under the
 * terms above.
 *
 * The callout mechanism is based on the work of Adam M. Costello and
 * George Varghese, published in a technical report entitled "Redesigning
 * the BSD Callout and Timer Facilities" and modified slightly for inclusion
 * in FreeBSD by Justin T. Gibbs.  The original work on the data structures
 * used in this implementation was published by G. Varghese and T. Lauck in
 * the paper "Hashed and Hierarchical Timing Wheels: Data Structures for
 * the Efficient Implementation of a Timer Facility" in the Proceedings of
 * the 11th ACM Annual Symposium on Operating Systems Principles,
 * Austin, Texas Nov 1987.
 *
 * A queue a processor: a wheel of buckets, each callout in the bucket of its
 * deadline, scanned by the processor's clock interrupt from where its last
 * scan ended to now.  A callout that may run in the interrupt (C_DIRECT_EXEC)
 * runs there; the others go to the processor's expire queue and its softclock
 * thread runs them.  Then the scan looks ahead for the next deadlines whose
 * windows, deadline to deadline and precision, overlap, and asks the machine
 * for one interrupt inside all of them (machine_callout_new()).
 *
 * What changed from FreeBSD, besides what <kern/callout.h> says:
 *
 *   - No goto: _callout_stop_safe()'s `again' is its loop, and
 *     softclock_call_cc()'s `skip' went with the callout's lock.
 *   - A drain waits with assert_wait() under the queue's lock and
 *     thread_block() after it, Mach's way, so the sleep queue's lock that
 *     FreeBSD takes and gives back around it is not needed.
 *   - The wheel is CALLWHEELSIZE buckets on every processor, where FreeBSD
 *     sizes it from maxproc and maxfiles, up to 32768.
 *   - The lock is a simple lock held at splsched(): the clock's interrupt
 *     waits for it to be given back on this processor, as FreeBSD's spin
 *     mutex keeps interrupts off.
 *   - No profiling, KTR, DTrace probes, sysctls or DDB commands.
 */

#include <cpus.h>
#include <mach_assert.h>
#include <kern/assert.h>
#include <kern/callout.h>
#include <kern/cpu_number.h>
#include <kern/lock.h>
#include <kern/misc_protos.h>
#include <kern/processor.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <kern/thread_swap.h>		/* thread_swappable() */
#include <mach/machine.h>		/* machine_slot[] */
#include <mach/mach_host_server.h>	/* thread_set_policy() */
#include <machine/machparam.h>		/* splsched() */
#include <machine_timebase.h>		/* machine_callout_*() */

/*
 * A bucket holds the callouts of 2^CC_HASH_SHIFT nanoseconds, 4.19 ms, where
 * FreeBSD's holds 1/256 s, 3.91 ms; the wheel turns once in 1.07 s.  A
 * callout further away than a turn waits in its bucket, passed over by each
 * scan that is not yet its time.
 */
#define	CC_HASH_SHIFT	22
#define	CALLWHEELSIZE	256
#define	CALLWHEELMASK	(CALLWHEELSIZE - 1)

#define	NS_1S		1000000000ULL

/* A callout's processor while it moves from one queue to another. */
#define	CPUBLOCK	NCPUS

/*
 * The callout cpu exec entities represent informations necessary for
 * describing the state of callouts currently running on the CPU and the ones
 * necessary for migrating callouts to the new callout cpu. In particular,
 * the first entry of the array cc_exec_entity holds informations for callout
 * running in SWI thread context, while the second one holds informations
 * for callout running directly from hardware interrupt context.
 * The cached informations are very important for deferring migration when
 * the migrating callout is already running.
 */
struct cc_exec {
	struct callout		*cc_curr;
	callout_func_t		*cc_last_func;
	void			*cc_last_arg;
	callout_func_t		*ce_migration_func;
	void			*ce_migration_arg;
	uint64_t		ce_migration_time;
	uint64_t		ce_migration_prec;
	int			ce_migration_cpu;
	boolean_t		cc_cancel;
	boolean_t		cc_waiting;
};

/*
 * There is one struct callout_cpu per cpu, holding all relevant
 * state for the callout processing thread on the individual CPU.
 */
struct callout_cpu {
	decl_simple_lock_data(,	cc_lock)
	struct cc_exec		cc_exec_entity[2];
	struct callout		*cc_next;
	queue_head_t		cc_callwheel[CALLWHEELSIZE];
	queue_head_t		cc_expireq;
	uint64_t		cc_firstevent;
	uint64_t		cc_lastscan;
	thread_t		cc_thread;
	unsigned		cc_bucket;
};

#define	callout_migrating(c)	((c)->c_iflags & CALLOUT_DFRMIGRATION)

#define	cc_exec_curr(cc, dir)		(cc)->cc_exec_entity[dir].cc_curr
#define	cc_exec_last_func(cc, dir)	(cc)->cc_exec_entity[dir].cc_last_func
#define	cc_exec_last_arg(cc, dir)	(cc)->cc_exec_entity[dir].cc_last_arg
#define	cc_exec_next(cc)		(cc)->cc_next
#define	cc_exec_cancel(cc, dir)		(cc)->cc_exec_entity[dir].cc_cancel
#define	cc_exec_waiting(cc, dir)	(cc)->cc_exec_entity[dir].cc_waiting
#define	cc_migration_func(cc, dir)	(cc)->cc_exec_entity[dir].ce_migration_func
#define	cc_migration_arg(cc, dir)	(cc)->cc_exec_entity[dir].ce_migration_arg
#define	cc_migration_cpu(cc, dir)	(cc)->cc_exec_entity[dir].ce_migration_cpu
#define	cc_migration_time(cc, dir)	(cc)->cc_exec_entity[dir].ce_migration_time
#define	cc_migration_prec(cc, dir)	(cc)->cc_exec_entity[dir].ce_migration_prec

static struct callout_cpu	cc_cpu[NCPUS];

#define	CC_CPU(cpu)	(&cc_cpu[(cpu)])
#define	CC_SELF()	CC_CPU(cpu_number())

/* Under splsched(), which every caller of these raises first. */
#define	CC_LOCK(cc)	simple_lock(&(cc)->cc_lock)
#define	CC_UNLOCK(cc)	simple_unlock(&(cc)->cc_lock)

static int	cc_default_cpu;

static void	softclock_call_cc(struct callout *c, struct callout_cpu *cc,
				  int direct);

/*
 * Locked by cc_lock:
 *   cc_curr         - If a callout is in progress, it is cc_curr.
 *                     If cc_curr is non-NULL, threads waiting in
 *                     callout_drain() will be woken up as soon as the
 *                     relevant callout completes.
 *   cc_cancel       - Changing to 1 with both callout_lock and cc_lock held
 *                     guarantees that the current callout will not run.
 *                     The softclock_call_cc() function sets this to 0 before it
 *                     drops callout_lock to acquire c_lock, and it calls
 *                     the handler only if curr_cancelled is still 0 after
 *                     cc_lock is successfully acquired.
 *   cc_waiting      - If a thread is waiting in callout_drain(), then
 *                     callout_wait is nonzero.  Set only when
 *                     cc_curr is non-NULL.
 *
 * Without a callout's lock (<kern/callout.h>) nothing sets cc_cancel to 1
 * here: it is kept for the day #479 brings the lock back.
 */

/*
 * Resets the execution entity tied to a specific callout cpu.
 */
static void
cc_cce_cleanup(struct callout_cpu *cc, int direct)
{
	cc_exec_curr(cc, direct) = NULL;
	cc_exec_cancel(cc, direct) = FALSE;
	cc_exec_waiting(cc, direct) = FALSE;
	cc_migration_cpu(cc, direct) = CPUBLOCK;
	cc_migration_time(cc, direct) = 0;
	cc_migration_prec(cc, direct) = 0;
	cc_migration_func(cc, direct) = NULL;
	cc_migration_arg(cc, direct) = NULL;
}

/*
 * Checks if migration is requested by a specific callout cpu.
 */
static int
cc_cce_migrating(struct callout_cpu *cc, int direct)
{
	return (cc_migration_cpu(cc, direct) != CPUBLOCK);
}

/*
 * Initialize the per-cpu callout structures.
 */
static void
callout_cpu_init(struct callout_cpu *cc)
{
	int i;

	simple_lock_init(&cc->cc_lock, ETAP_MISC_TIMER);
	for (i = 0; i < CALLWHEELSIZE; i++)
		queue_init(&cc->cc_callwheel[i]);
	queue_init(&cc->cc_expireq);
	cc->cc_next = NULL;
	cc->cc_firstevent = UINT64_MAX;
	cc->cc_lastscan = 0;
	cc->cc_thread = THREAD_NULL;
	cc->cc_bucket = 0;
	for (i = 0; i < 2; i++)
		cc_cce_cleanup(cc, i);
}

/*
 * Every processor's queue, numbered or not: a callout is only ever put on the
 * queue of a processor that runs, and the array is NCPUS long anyway.
 */
void
callout_cpu_init_all(void)
{
	int cpu;

	cc_default_cpu = master_cpu;
	for (cpu = 0; cpu < NCPUS; cpu++)
		callout_cpu_init(CC_CPU(cpu));
}

/*
 * Switches the cpu tied to a specific callout.
 * The function expects a locked incoming callout cpu and returns with
 * locked outcoming callout cpu.
 *
 * FreeBSD keeps interrupts and preemption off between the two locks with
 * spinlock_enter(); here the caller's splsched() is held across them.
 */
static struct callout_cpu *
callout_cpu_switch(struct callout *c, struct callout_cpu *cc, int new_cpu)
{
	struct callout_cpu *new_cc;

	assert(c != NULL && cc != NULL);

	c->c_cpu = CPUBLOCK;
	CC_UNLOCK(cc);
	new_cc = CC_CPU(new_cpu);
	CC_LOCK(new_cc);
	c->c_cpu = new_cpu;
	return (new_cc);
}

static inline unsigned
callout_hash(uint64_t ns)
{
	return ((unsigned) (ns >> CC_HASH_SHIFT));
}

static inline unsigned
callout_get_bucket(uint64_t ns)
{
	return (callout_hash(ns) & CALLWHEELMASK);
}

/* The callout a queue entry is: c_links is struct callout's first member. */
static inline struct callout *
callout_of(queue_entry_t e)
{
	return ((struct callout *) e);
}

int
callout_process(uint64_t now)
{
	struct callout *c, *next;
	struct callout_cpu *cc;
	queue_t sc;
	uint64_t first, last, lookahead, max, tmp_max;
	unsigned firstb, lastb, nowb;
	boolean_t wake;
	int cpu, due = 0;
	spl_t s;

	s = splsched();
	cpu = cpu_number();
	cc = CC_CPU(cpu);
	CC_LOCK(cc);

	/* Compute the buckets of the last scan and present times. */
	firstb = callout_hash(cc->cc_lastscan);
	cc->cc_lastscan = now;
	nowb = callout_hash(now);

	/* Compute the last bucket and minimum time of the bucket after it. */
	if (nowb == firstb)
		lookahead = (NS_1S / 16);
	else if (nowb - firstb == 1)
		lookahead = (NS_1S / 8);
	else
		lookahead = NS_1S;
	first = last = now;
	first += (lookahead / 2);
	last += lookahead;
	last &= ~(((uint64_t) 1 << CC_HASH_SHIFT) - 1);
	lastb = callout_hash(last) - 1;
	max = last;

	/*
	 * Check if we wrapped around the entire wheel from the last scan.
	 * In case, we need to scan entirely the wheel for pending callouts.
	 */
	if (lastb - firstb >= CALLWHEELSIZE) {
		lastb = firstb + CALLWHEELSIZE - 1;
		if (nowb - firstb >= CALLWHEELSIZE)
			nowb = lastb;
	}

	/* Iterate callwheel from firstb to nowb and then up to lastb. */
	do {
		sc = &cc->cc_callwheel[firstb & CALLWHEELMASK];
		for (c = callout_of(queue_first(sc));
		     !queue_end(sc, (queue_entry_t) c); c = next) {
			next = callout_of(queue_next(&c->c_links));
			/* Run the callout if present time within allowed. */
			if (c->c_time <= now) {
				due++;
				/*
				 * Consumer told us the callout may be run
				 * directly from hardware interrupt context.
				 */
				if (c->c_iflags & CALLOUT_DIRECT) {
					cc_exec_next(cc) = next;
					cc->cc_bucket = firstb & CALLWHEELMASK;
					remqueue(sc, &c->c_links);
					softclock_call_cc(c, cc, 1);
					next = cc_exec_next(cc);
					cc_exec_next(cc) = NULL;
				} else {
					remqueue(sc, &c->c_links);
					enqueue_tail(&cc->cc_expireq,
						     &c->c_links);
					c->c_iflags |= CALLOUT_PROCESSED;
				}
			} else if (c->c_time >= max) {
				/*
				 * Skip events in the distant future.
				 */
				;
			} else if (c->c_time > last) {
				/*
				 * Event minimal time is bigger than present
				 * maximal time, so it cannot be aggregated.
				 */
				lastb = nowb;
			} else {
				/*
				 * Update first and last time, respecting this
				 * event.
				 */
				if (c->c_time < first)
					first = c->c_time;
				tmp_max = c->c_time + c->c_precision;
				if (tmp_max < last)
					last = tmp_max;
			}
		}
		/* Proceed with the next bucket. */
		firstb++;
		/*
		 * Stop if we looked after present time and found
		 * some event we can't execute at now.
		 * Stop if we looked far enough into the future.
		 */
	} while (((int)(firstb - lastb)) <= 0);
	cc->cc_firstevent = last;
	machine_callout_new(cpu, last, first);

	wake = !queue_empty(&cc->cc_expireq);
	CC_UNLOCK(cc);
	if (wake)
		thread_wakeup((event_t) &cc->cc_expireq);
	splx(s);
	return (due);
}

/*
 * #1026: this processor's next event, for one with nothing to run that stops
 * its tick and sleeps until then.  callout_process() looks a second ahead at
 * most, and with nothing in what it looked at has the machine's clock come by
 * at its end, to look on: on FreeBSD an idle processor wakes for that once a
 * second.  Here the whole wheel is looked at, once, and the clock is told the
 * moment by which the first of the callouts must have run, or UINT64_MAX,
 * never, where none waits.  One put on the queue later is told as ever, if it
 * comes sooner (callout_cc_add()).
 *
 * From the bucket of the last scan, before which nothing waits, up to the one
 * that begins past the moment found: nothing in a bucket is due before the
 * bucket begins.
 */
void
callout_next_event(void)
{
	struct callout *c;
	struct callout_cpu *cc;
	queue_t sc;
	uint64_t bucket, first, last, when;
	int cpu, i;
	spl_t s;

	s = splsched();
	cpu = cpu_number();
	cc = CC_CPU(cpu);
	CC_LOCK(cc);
	first = last = UINT64_MAX;
	bucket = cc->cc_lastscan >> CC_HASH_SHIFT;
	for (i = 0; i < CALLWHEELSIZE && (bucket << CC_HASH_SHIFT) < last;
	     i++, bucket++) {
		sc = &cc->cc_callwheel[bucket & CALLWHEELMASK];
		for (c = callout_of(queue_first(sc));
		     !queue_end(sc, (queue_entry_t) c);
		     c = callout_of(queue_next(&c->c_links))) {
			if (c->c_time < first)
				first = c->c_time;
			/* No overflow: callout_cc_add() saw to it. */
			when = c->c_time + c->c_precision;
			if (when < last)
				last = when;
		}
	}
	cc->cc_firstevent = last;
	machine_callout_new(cpu, last, first);
	CC_UNLOCK(cc);
	splx(s);
}

/*
 * #1026: whether nothing waits on `cpu''s queue, which then has no deadline of
 * its own.  idle_tick_test's.
 */
boolean_t
callout_queue_empty(int cpu)
{
	struct callout_cpu *cc = CC_CPU(cpu);
	boolean_t empty;
	int i;
	spl_t s;

	s = splsched();
	CC_LOCK(cc);
	empty = queue_empty(&cc->cc_expireq);
	for (i = 0; empty && i < CALLWHEELSIZE; i++)
		empty = queue_empty(&cc->cc_callwheel[i]);
	CC_UNLOCK(cc);
	splx(s);
	return (empty);
}

static struct callout_cpu *
callout_lock(struct callout *c)
{
	struct callout_cpu *cc;
	int cpu;

	for (;;) {
		cpu = c->c_cpu;
		if (cpu == CPUBLOCK) {
			while (c->c_cpu == CPUBLOCK)
				__builtin_ia32_pause();
			continue;
		}
		cc = CC_CPU(cpu);
		CC_LOCK(cc);
		if (cpu == c->c_cpu)
			break;
		CC_UNLOCK(cc);
	}
	return (cc);
}

static void
callout_cc_add(struct callout *c, struct callout_cpu *cc,
    uint64_t when, uint64_t precision, callout_func_t *func,
    void *arg, int flags)
{
	unsigned bucket;

	if (when < cc->cc_lastscan)
		when = cc->cc_lastscan;
	c->c_arg = arg;
	c->c_iflags |= CALLOUT_PENDING;
	c->c_iflags &= ~CALLOUT_PROCESSED;
	c->c_flags |= CALLOUT_ACTIVE;
	if (flags & C_DIRECT_EXEC)
		c->c_iflags |= CALLOUT_DIRECT;
	c->c_func = func;
	c->c_time = when;
	c->c_precision = precision;
	bucket = callout_get_bucket(c->c_time);
	enqueue_head(&cc->cc_callwheel[bucket], &c->c_links);
	if (cc->cc_bucket == bucket)
		cc_exec_next(cc) = c;

	/*
	 * Inform the machine's clock there's a new callout
	 * that has been inserted, but only if really required.
	 */
	if (UINT64_MAX - c->c_time < c->c_precision)
		c->c_precision = UINT64_MAX - c->c_time;
	when = c->c_time + c->c_precision;
	if (when < cc->cc_firstevent) {
		cc->cc_firstevent = when;
		machine_callout_new(c->c_cpu, when, c->c_time);
	}
}

static void
softclock_call_cc(struct callout *c, struct callout_cpu *cc, int direct)
{
	callout_func_t *c_func, *new_func;
	void *c_arg, *new_arg;
	struct callout_cpu *new_cc;
	uint64_t new_prec, new_time;
	int flags, new_cpu;

	assert((c->c_iflags & CALLOUT_PENDING) == CALLOUT_PENDING);
	assert((c->c_flags & CALLOUT_ACTIVE) == CALLOUT_ACTIVE);
	c_func = c->c_func;
	c_arg = c->c_arg;
	c->c_iflags &= ~CALLOUT_PENDING;

	cc_exec_curr(cc, direct) = c;
	cc_exec_last_func(cc, direct) = c_func;
	cc_exec_last_arg(cc, direct) = c_arg;
	cc_exec_cancel(cc, direct) = FALSE;
	CC_UNLOCK(cc);
	c_func(c_arg);
	CC_LOCK(cc);
	assert(cc_exec_curr(cc, direct) == c);
	cc_exec_curr(cc, direct) = NULL;
	if (cc_exec_waiting(cc, direct)) {
		/*
		 * There is someone waiting for the
		 * callout to complete.
		 * If the callout was scheduled for
		 * migration just cancel it.
		 */
		if (cc_cce_migrating(cc, direct)) {
			cc_cce_cleanup(cc, direct);

			/*
			 * It should be assert here that the callout is not
			 * destroyed but that is not easy.
			 */
			c->c_iflags &= ~CALLOUT_DFRMIGRATION;
		}
		cc_exec_waiting(cc, direct) = FALSE;
		CC_UNLOCK(cc);
		thread_wakeup((event_t) &cc_exec_waiting(cc, direct));
		CC_LOCK(cc);
	} else if (cc_cce_migrating(cc, direct)) {
		/*
		 * If the callout was scheduled for
		 * migration just perform it now.
		 */
		new_cpu = cc_migration_cpu(cc, direct);
		new_time = cc_migration_time(cc, direct);
		new_prec = cc_migration_prec(cc, direct);
		new_func = cc_migration_func(cc, direct);
		new_arg = cc_migration_arg(cc, direct);
		cc_cce_cleanup(cc, direct);

		/*
		 * It should be assert here that the callout is not destroyed
		 * but that is not easy.
		 *
		 * As first thing, handle deferred callout stops.
		 */
		if (!callout_migrating(c))
			return;
		c->c_iflags &= ~CALLOUT_DFRMIGRATION;

		new_cc = callout_cpu_switch(c, cc, new_cpu);
		flags = (direct) ? C_DIRECT_EXEC : 0;
		callout_cc_add(c, new_cc, new_time, new_prec, new_func,
		    new_arg, flags);
		CC_UNLOCK(new_cc);
		CC_LOCK(cc);
	}
}

/*
 * The softclock thread of one processor, bound to it: the callouts its clock
 * found due that may not run in an interrupt.  FreeBSD's softclock_thread(),
 * with the privileges and the policy that timeout_thread() gave the one
 * softclock this replaces.
 */
static void
softclock_thread(void)
{
	thread_t			self = current_thread();
	struct callout_cpu		*cc;
	struct callout			*c;
	int				cpu = (int) (vm_offset_t) self->ith_other;
	kern_return_t			ret;
	struct policy_fifo_base		fifo_base;
	struct policy_fifo_limit	fifo_limit;
	spl_t				s;
	extern void vm_page_free_reserve(int pages);

	self->vm_privilege = TRUE;
	vm_page_free_reserve(5);	/* XXX, as timeout_thread() */
	stack_privilege(self);
	thread_swappable(current_thread(), FALSE);
	fifo_base.base_priority = BASEPRI_KERNEL + 1;
	fifo_limit.max_priority = BASEPRI_KERNEL + 1;
	ret = thread_set_policy(self, self->processor_set, POLICY_FIFO,
				(policy_base_t) &fifo_base,
				POLICY_FIFO_BASE_COUNT,
				(policy_limit_t) &fifo_limit,
				POLICY_FIFO_LIMIT_COUNT);
	if (ret != KERN_SUCCESS)
		printf("WARNING: softclock thread of cpu %d is being "
		       "TIMESHARED!\n", cpu);

#if	NCPUS > 1
	thread_bind(self, cpu_to_processor(cpu));
	mp_disable_preemption();
	if (cpu_number() != cpu) {
		mp_enable_preemption();
		thread_block();
	} else
		mp_enable_preemption();
#endif	/* NCPUS > 1 */

	cc = CC_CPU(cpu);
	s = splsched();
	CC_LOCK(cc);
	cc->cc_thread = self;
	for (;;) {
		while (queue_empty(&cc->cc_expireq)) {
			assert_wait((event_t) &cc->cc_expireq, FALSE);
			CC_UNLOCK(cc);
			splx(s);
			thread_block();
			s = splsched();
			CC_LOCK(cc);
		}
		while (!queue_empty(&cc->cc_expireq)) {
			c = callout_of(dequeue_head(&cc->cc_expireq));
			softclock_call_cc(c, cc, 0);
		}
	}
}

void
callout_start_softclocks(void)
{
	int cpu;

	for (cpu = 0; cpu < NCPUS; cpu++)
		if (machine_slot[cpu].is_cpu)
			(void) kernel_thread(kernel_task, softclock_thread,
					     (void *) (vm_offset_t) cpu);
}

/*
 * #461: whether `cpu''s softclock thread has reached its loop -- the startup's
 * census of idle processors names it beside a processor that never went idle,
 * since each one runs its own before its first idle (#1025).
 */
struct thread *
callout_softclock_thread(int cpu)
{
	return cpu >= 0 && cpu < NCPUS ? CC_CPU(cpu)->cc_thread : THREAD_NULL;
}

/*
 * The deadline and the precision of a callout asked for `when' from now, or
 * at `when' with C_ABSOLUTE.
 *
 * 🔑 One count of the clock's source more than asked, from now (#1025,
 * decided 12/12): a reading of a clock that moves a count at a time can be up
 * to a count behind the time, so a deadline taken from it without the count
 * could come before the time asked -- a tick, where the clock is kept at the
 * tick, i386's or x86-64's with timebase=tick; under a nanosecond on the
 * TSC.  FreeBSD's TIMESEL() adds its tick where it reads the time kept at
 * the tick, and only there.
 *
 * And a precision that nobody said is CALLOUT_PRECMAX at most (#1026).  While
 * every processor had its tick no callout was more than a tick late, whatever
 * its precision, because the tick runs what is due; a processor that sleeps
 * until the end of the precision would have made a minute's wait one of 63.75
 * seconds.
 */
void
callout_when(uint64_t when, uint64_t precision, int flags,
    uint64_t *res, uint64_t *prec_res)
{
	uint64_t to, to_pr;

	if ((flags & C_ABSOLUTE) != 0) {
		*res = when;
		*prec_res = precision;
		return;
	}
	to = machine_callout_now() + machine_callout_resolution();
	if (UINT64_MAX - to < when)
		to = UINT64_MAX;
	else
		to += when;
	*res = to;
	if (C_PRELGET(flags) >= 0)
		to_pr = when >> C_PRELGET(flags);
	else if ((to_pr = when >> CALLOUT_PRECEXP) > CALLOUT_PRECMAX)
		to_pr = CALLOUT_PRECMAX;
	*prec_res = to_pr > precision ? to_pr : precision;
}

/*
 * New interface; clients allocate their own callout structures.
 *
 * callout_reset() - establish or change a timeout
 * callout_stop() - disestablish a timeout
 * callout_init() - initialize a callout structure so that it can
 *	safely be passed to callout_reset() and callout_stop()
 *
 * <kern/callout.h> defines three convenience macros:
 *
 * callout_active() - returns truth if callout has not been stopped,
 *	drained, or deactivated since the last time the callout was
 *	reset.
 * callout_pending() - returns truth if callout is still waiting for timeout
 * callout_deactivate() - marks the callout as having been serviced
 */
int
callout_reset_on(struct callout *c, uint64_t when, uint64_t prec,
    callout_func_t *ftn, void *arg, int cpu, int flags)
{
	uint64_t to_ns, precision;
	struct callout_cpu *cc;
	int cancelled, direct;
	spl_t s;

	cancelled = 0;
	callout_when(when, prec, flags, &to_ns, &precision);

	/*
	 * This flag used to be added by callout_cc_add, but the
	 * first time you call this we could end up with the
	 * wrong direct flag if we don't do it before we add.
	 */
	if (flags & C_DIRECT_EXEC) {
		direct = 1;
	} else {
		direct = 0;
	}

	s = splsched();
	cc = callout_lock(c);
	if (cpu == -1)
		cpu = c->c_cpu;
	assert(cpu >= 0 && cpu < NCPUS);

	if (cc_exec_curr(cc, direct) == c) {
		/*
		 * We're being asked to reschedule a callout which is
		 * currently in progress.  FreeBSD cancels it here if it
		 * has a lock it has not taken yet; a callout here has none.
		 */
		if (cc_exec_waiting(cc, direct)) {
			/*
			 * Someone has called callout_drain to kill this
			 * callout.  Don't reschedule.
			 */
			CC_UNLOCK(cc);
			splx(s);
			return (cancelled);
		}
		if (callout_migrating(c)) {
			/*
			 * This only occurs when a second callout_reset_on
			 * is made after a previous one moved it into
			 * deferred migration (below). Note we do *not* change
			 * the prev_cpu even though the previous target may
			 * be different.
			 */
			cc_migration_cpu(cc, direct) = cpu;
			cc_migration_time(cc, direct) = to_ns;
			cc_migration_prec(cc, direct) = precision;
			cc_migration_func(cc, direct) = ftn;
			cc_migration_arg(cc, direct) = arg;
			cancelled = 1;
			CC_UNLOCK(cc);
			splx(s);
			return (cancelled);
		}
	}
	if (c->c_iflags & CALLOUT_PENDING) {
		if ((c->c_iflags & CALLOUT_PROCESSED) == 0) {
			if (cc_exec_next(cc) == c)
				cc_exec_next(cc) =
				    callout_of(queue_next(&c->c_links));
			remqueue(&cc->cc_callwheel[callout_get_bucket(
				 c->c_time)], &c->c_links);
		} else {
			remqueue(&cc->cc_expireq, &c->c_links);
		}
		cancelled = 1;
		c->c_iflags &= ~ CALLOUT_PENDING;
		c->c_flags &= ~ CALLOUT_ACTIVE;
	}

	/*
	 * If the callout must migrate try to perform it immediately.
	 * If the callout is currently running, just defer the migration
	 * to a more appropriate moment.
	 */
	if (c->c_cpu != cpu) {
		if (cc_exec_curr(cc, direct) == c) {
			/*
			 * Pending will have been removed since we are
			 * actually executing the callout on another
			 * CPU.  If we set both active and pending, the
			 * migration will occur in softclock_call_cc once the
			 * run is over, and this new callout will be placed on
			 * the new CPU via a call to callout_cpu_switch() which
			 * will get the lock on the right CPU followed by a
			 * call callout_cc_add() which will add it there.
			 */
			cc_migration_cpu(cc, direct) = cpu;
			cc_migration_time(cc, direct) = to_ns;
			cc_migration_prec(cc, direct) = precision;
			cc_migration_func(cc, direct) = ftn;
			cc_migration_arg(cc, direct) = arg;
			c->c_iflags |= (CALLOUT_DFRMIGRATION | CALLOUT_PENDING);
			c->c_flags |= CALLOUT_ACTIVE;
			CC_UNLOCK(cc);
			splx(s);
			return (cancelled);
		}
		cc = callout_cpu_switch(c, cc, cpu);
	}

	callout_cc_add(c, cc, to_ns, precision, ftn, arg, flags);
	CC_UNLOCK(cc);
	splx(s);

	return (cancelled);
}

int
_callout_stop_safe(struct callout *c, int flags)
{
	struct callout_cpu *cc;
	int direct, cancelled, not_on_a_list;
	spl_t s;

	if (c->c_iflags & CALLOUT_DIRECT) {
		direct = 1;
	} else {
		direct = 0;
	}

	/*
	 * FreeBSD's `again': taken once more after each wait for a run in
	 * progress to end, which only a drain makes.
	 */
	s = splsched();
	for (;;) {
		cc = callout_lock(c);

		if ((c->c_iflags & (CALLOUT_DFRMIGRATION | CALLOUT_PENDING)) ==
		    (CALLOUT_DFRMIGRATION | CALLOUT_PENDING) &&
		    ((c->c_flags & CALLOUT_ACTIVE) == CALLOUT_ACTIVE)) {
			/*
			 * Special case where this slipped in while we
			 * were migrating *as* the callout is about to
			 * execute.
			 *
			 * Get rid of the migration first. Then set
			 * the flag that tells this code *not* to
			 * try to remove it from any lists (its not
			 * on one yet). When the callout wheel runs,
			 * it will ignore this callout.
			 */
			c->c_iflags &= ~CALLOUT_PENDING;
			c->c_flags &= ~CALLOUT_ACTIVE;
			not_on_a_list = 1;
		} else {
			not_on_a_list = 0;
		}

		if (cc_exec_curr(cc, direct) != c || (flags & CS_DRAIN) == 0)
			break;

		/*
		 * The current callout is running (or just about to run)
		 * and blocking is allowed, so just wait for the current
		 * invocation to finish.  Migration could be cancelled here,
		 * but as long as it is still not sure when it will be packed
		 * up, just let softclock() take care of it.
		 */
		cc_exec_waiting(cc, direct) = TRUE;
		assert_wait((event_t) &cc_exec_waiting(cc, direct), FALSE);
		CC_UNLOCK(cc);
		splx(s);
		thread_block();
		s = splsched();
	}

	/*
	 * If the callout is running, try to stop it.
	 */
	if (cc_exec_curr(cc, direct) == c) {
		/*
		 * Succeed we to stop it or not, we must clear the
		 * active flag - this is what API users expect.
		 */
		c->c_flags &= ~CALLOUT_ACTIVE;

		if (callout_migrating(c)) {
			/*
			 * The callout is currently being serviced
			 * and the "next" callout is scheduled at
			 * its completion with a migration. We remove
			 * the migration flag so it *won't* get rescheduled,
			 * but we can't stop the one thats running so
			 * we return 0.
			 *
			 * We can't call cc_cce_cleanup here since
			 * if we do it will remove .ce_curr and
			 * its still running. This will prevent a
			 * reschedule of the callout when the
			 * execution completes.
			 */
			c->c_iflags &= ~CALLOUT_DFRMIGRATION;
			cc_migration_cpu(cc, direct) = CPUBLOCK;
			cc_migration_time(cc, direct) = 0;
			cc_migration_prec(cc, direct) = 0;
			cc_migration_func(cc, direct) = NULL;
			cc_migration_arg(cc, direct) = NULL;
			CC_UNLOCK(cc);
			splx(s);
			return (0);
		}
		cancelled = 0;
	} else
		cancelled = 1;

	if ((c->c_iflags & CALLOUT_PENDING) == 0) {
		/*
		 * For not scheduled and not executing callout return
		 * negative value.
		 */
		if (cc_exec_curr(cc, direct) != c)
			cancelled = -1;
		CC_UNLOCK(cc);
		splx(s);
		return (cancelled);
	}

	c->c_iflags &= ~CALLOUT_PENDING;
	c->c_flags &= ~CALLOUT_ACTIVE;

	if (not_on_a_list == 0) {
		if ((c->c_iflags & CALLOUT_PROCESSED) == 0) {
			if (cc_exec_next(cc) == c)
				cc_exec_next(cc) =
				    callout_of(queue_next(&c->c_links));
			remqueue(&cc->cc_callwheel[callout_get_bucket(
				 c->c_time)], &c->c_links);
		} else {
			remqueue(&cc->cc_expireq, &c->c_links);
		}
	}
	CC_UNLOCK(cc);
	splx(s);
	return (cancelled);
}

int
callout_running(struct callout *c)
{
	struct callout_cpu *cc;
	int running;
	spl_t s;

	s = splsched();
	cc = callout_lock(c);
	running = cc_exec_curr(cc, 0) == c || cc_exec_curr(cc, 1) == c;
	CC_UNLOCK(cc);
	splx(s);
	return (running);
}

int
callout_running_direct(struct callout *c)
{
	return (cc_exec_curr(CC_SELF(), 1) == c);
}

void
callout_init(struct callout *c)
{
	bzero((char *) c, sizeof *c);
	c->c_cpu = cc_default_cpu;
}
