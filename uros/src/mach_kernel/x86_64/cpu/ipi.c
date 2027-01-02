/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 *
 * Making another processor do something (#438).
 */

#include <stdint.h>

#include <kern/misc_protos.h>	/* #461: halt_cpu, panic */
#include <kern/ast.h>		/* #603: ast_check */
#include <kern/cpu_data.h>	/* #638: disable_preemption */

#include <cpu/answer_count.h>	/* #605: who answered, shared with tlb.c */
#include <cpu/ipi.h>
#include <cpu/lapic.h>
#include <cpu/percpu.h>
#include <cpu/regs.h>
#include <cpu/smp.h>
#include <sync/atomic.h>
#include <sync/barrier.h>
#include <sync/lock.h>
#include <time/tsc.h>		/* #638: the widened windows' clock */
#include <power_save.h>		/* #738: machine_idle_call_wake */
#include <trap/trap.h>


/*
 * One call in flight at a time, and the lock is what makes that true.
 *
 * A per-processor mailbox would let several run at once, and is what this
 * will become when there is a caller that wants it.  It is not this: the
 * only caller so far is a shootdown, which needs every processor to answer
 * before it can continue, so a second cross-call could not usefully start
 * while the first is outstanding anyway.  What the single slot buys is that
 * the receiving side has nothing to search — it reads one place, and it is
 * the right one.
 */
static hw_lock_data_t call_lock;

static void (* volatile call_fn)(void *);
static void * volatile call_arg;
static volatile uint64_t call_acks;

/* Per-processor, so a silent one can be named rather than merely counted. */
static struct answer_count served;

/*
 * 🔑 EACH CALL HAS A NUMBER, AND A PROCESSOR TAKES A NUMBER ONCE (#738).
 *
 * A call names its targets, call_mask, and gets a number, call_gen, written
 * after everything else the call asks and so seen only with it.  A processor
 * takes the call when the mask names it and the number is not the last one it
 * took, notes the number as it takes it, and answers nothing otherwise.  So a
 * call counts one answer from each of its targets, which is what its sender
 * waits for: a shootdown whose sender counted two answers from one processor
 * would go on while another target still held the translation.  And two ways
 * can lead to one call: its interrupt, and the idle loop of a processor whose
 * word said it was polling or in MWAIT, which is woken by a store and takes
 * the call itself (x86_64/cpu/idle.c) -- with an interrupt still to come from
 * a sender that found the word saying otherwise a moment before.
 *
 * Taken with interrupts off, in the handler and in the idle loop alike, so
 * that the two never interleave on one processor.  And the mask is emptied
 * once every target has answered, before the lock is given back: whatever
 * comes to the call after that finds nothing to take, rather than a function
 * whose argument lives on a stack its sender has since left.
 *
 * A line for each processor's note, since every target of a broadcast writes
 * its own at the same moment.
 */
static volatile uint64_t call_gen;
static volatile uint64_t call_mask;

struct call_taken {
	volatile uint64_t	gen;
	uint8_t			pad[64 - sizeof(uint64_t)];
} __attribute__((aligned(64)));

_Static_assert(sizeof(struct call_taken) == 64,
	       "struct call_taken is one cache line");

static struct call_taken taken[SMP_MAX_CPUS];

/*
 * Take the call if it names this processor and this processor has not taken
 * it: run it, count the answer, and say 1; otherwise 0.  Interrupts off.
 */
static int call_take(unsigned me)
{
	uint64_t	g = atomic_load64(&call_gen);
	void		(*fn)(void *);
	void		*arg;

	if (me >= SMP_MAX_CPUS || taken[me].gen == g ||
	    ((call_mask >> me) & 1) == 0)
		return 0;
	taken[me].gen = g;
	fn = call_fn;
	arg = call_arg;

	/*
	 * The read of the request happens before the work, and the count of
	 * the answer after it — the compiler is the only thing that could
	 * reorder either.  The processor will not: this side does a load
	 * (the request) followed by a store (the acknowledgement), and a
	 * store is never moved ahead of a load on this architecture.
	 */
	barrier();

	if (fn != 0)
		fn(arg);

	answer_count_mark(&served);

	barrier();
	atomic_inc64(&call_acks);
	return 1;
}

/*
 * Publish a call to `mask': what it asks first, its number last (#738).  Under
 * call_lock, so the number read here is the last one written.
 */
static void call_publish(uint64_t mask, void (*fn)(void *), void *arg)
{
	call_fn = fn;
	call_arg = arg;
	call_mask = mask;
	atomic_store64(&call_acks, 0);
	smp_wmb();
	atomic_store64(&call_gen, call_gen + 1);
}

/*
 * 🔴 WHO DID NOT ANSWER (#605).
 *
 * The line above promised it, and the panic that fires when an answer never
 * comes named nobody: the counter was read only by the boot self-tests.  So
 * each call photographs its targets' counts before it sends -- under call_lock,
 * one call in flight and so one photograph -- and a call that times out names
 * every target whose count has not moved.  A targeted call photographs the one
 * or two processors it names; a broadcast, every processor that answers one.
 *
 * The walk visits the set bits only: __builtin_ctzll is one instruction here
 * and needs nothing from libgcc, which this kernel does not link (#415).
 */
static uint64_t call_before[SMP_MAX_CPUS];

static void call_photograph(uint64_t targets)
{
	for (uint64_t m = targets; m != 0; m &= m - 1) {
		unsigned id = (unsigned) __builtin_ctzll(m);

		call_before[id] = answer_count_of(&served, id);
	}
}

/* Name each target that did not answer, and say how many did not. */
static unsigned call_name_silent(uint64_t targets)
{
	unsigned silent = 0;

	for (uint64_t m = targets; m != 0; m &= m - 1) {
		unsigned id = (unsigned) __builtin_ctzll(m);

		if (answer_count_of(&served, id) == call_before[id]) {
			printf("ipi: processor %u (APIC id %u) never answered "
			       "this cross-call (#605)\n", id, cpu_to_apic(id));
			silent++;
		}
	}
	return silent;
}

/*
 * Wait for `targets' answers, bounded, and on a timeout name every processor
 * in `who' that did not answer before stopping the machine (#605).  The
 * broadcast and the targeted call each had this loop and this panic, differing
 * only in the message; the message is one now, and says what was asked as well
 * as who stayed silent.
 *
 * Bounded, because the failure worth catching is an answer that never comes,
 * and waiting forever for it turns a report into a hang.  The count is
 * generous: a processor deep in a fault report can take a long time to get
 * round to this.
 */
static void ipi_wait_for_acks(uint64_t who, unsigned targets)
{
	uint64_t spins;
	uint32_t me;

	for (spins = 0; spins < CPU_SPIN_BUDGET; spins++) {
		if (atomic_load64(&call_acks) >= targets)
			return;
		cpu_pause();
	}
	if (atomic_load64(&call_acks) >= targets)
		return;

	/*
	 * 🔴 A CALL THAT NAMES ITS OWN SENDER (#638).
	 *
	 * The sender waits with call_lock held, and the hold masks interrupts,
	 * so a target set that includes it can only time out -- and the line
	 * below then reports a processor that "never answered" when it was
	 * never able to.  Both callers strike their own bit before sending, so
	 * the bit can only be here if the strike was made as another processor:
	 * the thread decided who it was and was moved before it sent.  Asked
	 * here, under the lock, where this thread can no longer move.
	 */
	me = cpu_number();
	if ((who & (1ULL << me)) != 0)
		printf("ipi: this cross-call names the processor sending it "
		       "(processor %u, APIC id %u): its targets were decided on "
		       "another processor, before the thread was moved here "
		       "(#638)\n", me, cpu_to_apic(me));

	panic("ipi: %u of %u processors never answered a cross-call "
	      "(targets 0x%llx, %llu answers arrived)",
	      call_name_silent(who), targets, (unsigned long long) who,
	      (unsigned long long) atomic_load64(&call_acks));
}

/*
 * #738: how many times each processor took the call's interrupt -- not how
 * many calls it answered, which its idle loop does too (ipi_calls_served()) --
 * so that a test can tell a call its interrupt brought from one the idle loop
 * took.  Written only by its processor, as the AST vector's are (#748).
 */
static uint64_t call_entries[SMP_MAX_CPUS];

/*
 * #1122: and what each has sent to another by name, counted beside the send by
 * the one that sends, on a line of its own.
 */
static struct ipi_sends {
	uint64_t	asts;
	uint64_t	calls;
} __attribute__((aligned(64))) ipi_sends[SMP_MAX_CPUS];

static void ipi_call_handler(struct trap_frame *frame)
{
	unsigned me = (unsigned) cpu_number();

	(void)frame;
	if (me < SMP_MAX_CPUS)
		call_entries[me]++;

	/*
	 * The call, if this processor has not taken it yet: an interrupt that
	 * comes after the idle loop answered its call answers nothing (#738).
	 */
	(void) call_take(me);

	/*
	 * Last, deliberately.  The controller holds this vector's priority
	 * busy until it is told the interrupt is finished, which means no
	 * second cross-call can arrive while this one is still running —
	 * exactly the property that makes the single slot above safe.
	 */
	lapic_eoi();
}


static void ipi_ast_handler(struct trap_frame *frame);
static void ipi_halt_handler(struct trap_frame *frame);

void ipi_init(void)
{
	hw_lock_init(&call_lock);
	trap_set_handler(IPI_VECTOR_CALL, ipi_call_handler);
	trap_set_handler(IPI_VECTOR_AST, ipi_ast_handler);
	trap_set_handler(IPI_VECTOR_HALT, ipi_halt_handler);
}

uint64_t ipi_calls_served(unsigned cpu)
{
	return answer_count_of(&served, cpu);
}

uint64_t ipi_call_interrupts(unsigned cpu)
{
	return cpu < SMP_MAX_CPUS ? atomic_load64(&call_entries[cpu]) : 0;
}

uint64_t ipi_asts_sent(unsigned cpu)
{
	return cpu < SMP_MAX_CPUS ? atomic_load64(&ipi_sends[cpu].asts) : 0;
}

uint64_t ipi_calls_sent(unsigned cpu)
{
	return cpu < SMP_MAX_CPUS ? atomic_load64(&ipi_sends[cpu].calls) : 0;
}

void ipi_call_answer_here(void)
{
	int was = interrupts_enabled();

	interrupts_disable();
	(void) call_take((unsigned) cpu_number());
	if (was)
		interrupts_enable();
}

/*
 * #738: a broadcast by its targets' words.  A processor polling or in MWAIT is
 * woken by the store and takes the call itself (machine_idle_call_wake()); the
 * rest get the call's interrupt -- by the shorthand when that is every one of
 * them, one message where a loop sends one per processor, and by name
 * otherwise.  The shorthand reaches whoever else is out there too, and they
 * take nothing: the call names `who'.
 */
static void call_send_others(uint64_t who)
{
	uint64_t	knock = 0, m;

	for (m = who; m != 0; m &= m - 1) {
		unsigned id = (unsigned) __builtin_ctzll(m);

		if (!machine_idle_call_wake((int) id))
			knock |= 1ULL << id;
	}
	if (knock == who) {
		lapic_broadcast_ipi(IPI_VECTOR_CALL);
		return;
	}
	for (m = knock; m != 0; m &= m - 1)	/* by number; the id (#663) */
		lapic_send_ipi(cpu_to_apic((unsigned) __builtin_ctzll(m)),
			       IPI_VECTOR_CALL);
}

void ipi_call_others(void (*fn)(void *), void *arg)
{
	unsigned targets = smp_online_count() - 1;
	unsigned counted = 0;
	uint32_t me;
	uint64_t who, m;

	if (targets == 0)
		return;

	/*
	 * Checked rather than trusted.  A processor that waits for answers
	 * with interrupts off cannot give one, and if a second processor is
	 * meanwhile waiting for this lock, neither will ever move.  That is a
	 * deadlock which needs two processors to ask at the same moment to
	 * appear at all.
	 */
	if (!interrupts_enabled())
		panic("ipi: a cross-call with interrupts off would deadlock");

	hw_lock_lock(&call_lock);

	/*
	 * Every processor that answers a broadcast, less this one -- asked
	 * under the lock, whose hold keeps this thread on this processor
	 * (#638).  Asked before it, "this one" could be the processor the
	 * thread had just left.  The broadcast still reached the right ones,
	 * since the shorthand leaves out whoever sends it, but the photograph
	 * below, and the names a timeout prints, were taken for the wrong
	 * processor.
	 */
	me = cpu_number();
	who = smp_answering_set() & ~(1ULL << me);
	for (m = who; m != 0; m &= m - 1)
		counted++;			/* no popcount: no libgcc (#415) */

	call_photograph(who);

	/*
	 * #738: the call names the processors counted, where the answering set
	 * and the count agree -- after the boot, always.  Before
	 * smp_start_others() the set lacks the boot processor, which the count
	 * has and the shorthand reaches; there the call names every processor
	 * but this one, as the shorthand does.
	 */
	call_publish(counted == targets ? who : ~(1ULL << me), fn, arg);

	/*
	 * The request is in place before the message that points at it.  In
	 * xAPIC mode that ordering is free: both are stores, and this
	 * architecture does not move a store ahead of another store.  In x2APIC
	 * mode the message is a WRMSR, which may pass earlier stores, and
	 * icr_send() fences in front of it (SDM Vol. 3A 253668-093US 13.12.3).
	 * The barrier here is against the compiler, which has no such
	 * scruples — and against a
	 * future where this is read by something whose memory model is
	 * weaker, which is the reason it is spelt smp_wmb() and not a
	 * comment.
	 */
	smp_wmb();

	if (counted == targets)
		call_send_others(who);
	else
		lapic_broadcast_ipi(IPI_VECTOR_CALL);

	ipi_wait_for_acks(who, targets);
	call_mask = 0;			/* #738: answered; see call_gen */

	hw_lock_unlock(&call_lock);
}

/*
 * Send to every processor in `mask', which no longer names this one, and wait
 * for all of them.
 */
static void ipi_call_targets(uint64_t mask, void (*fn)(void *), void *arg)
{
	unsigned targets;
	unsigned id;

	if (mask == 0)
		return;

	/* Same reason as ipi_call_others(): see the comment there. */
	if (!interrupts_enabled())
		panic("ipi: a cross-call with interrupts off would deadlock");

	hw_lock_lock(&call_lock);

	call_photograph(mask);
	call_publish(mask, fn, arg);

	smp_wmb();

	/*
	 * One message per target, and the loop is the difference from the
	 * broadcast: sending costs a store to the interrupt command register
	 * per processor, so a mask with sixty-three bits set is dearer to send
	 * than one broadcast.  It is still the right shape, because the mask
	 * that matters in practice has one bit or two — and because a
	 * broadcast to sixty-four processors to reach two of them makes the
	 * other sixty-two take an interrupt for nothing.
	 */
	/*
	 * ⚠️ Counted here rather than with __builtin_popcountll(), and the
	 * linker is what said so: gcc turns that builtin into a call to
	 * libgcc's __popcountdi2, and this kernel links no libgcc (#415).  The
	 * loop has to visit every set bit anyway, so counting in it costs an
	 * increment and removes the dependency rather than working around it.
	 */
	targets = 0;
	for (id = 0; id < 64; id++)
		if (mask & (1ULL << id)) {
			targets++;
			/*
			 * #738: one polling or in MWAIT is woken by the store
			 * and takes the call itself.
			 */
			if (machine_idle_call_wake((int) id))
				continue;
			/* The mask is by number, the hardware by id (#663). */
			lapic_send_ipi(cpu_to_apic(id), IPI_VECTOR_CALL);
			ipi_sends[cpu_number()].calls++;	/* #1122 */
		}

	ipi_wait_for_acks(mask, targets);
	call_mask = 0;			/* #738: answered; see call_gen */

	hw_lock_unlock(&call_lock);
}

void ipi_call_mask(uint64_t mask, void (*fn)(void *), void *arg)
{
	/*
	 * Never ourselves.  A processor inside this function is not going to
	 * take the interrupt it just sent, so a bit for the caller would be a
	 * target that can never acknowledge — the wait below would spin out
	 * its budget and panic, on a mask that was perfectly correct.
	 *
	 * 🔴 AND "OURSELVES" IS ASKED WHERE IT CANNOT CHANGE (#638).  Struck at
	 * level zero, the bit could be the processor the thread was about to
	 * leave: moved before it took the lock, the thread sent the call to
	 * the processor it had arrived at -- itself -- and waited, interrupts
	 * masked by the hold, for an answer only it could give.  So preemption
	 * goes off before the bit is struck and comes back after the call.
	 * Not call_lock instead: a mask that names only this processor is the
	 * common case, and it would then take the machine's one cross-call
	 * lock to send nothing.  ablations/638-strike-unpinned.patch strikes
	 * the bit with preemption on again.
	 */
	disable_preemption();
	mask &= ~(1ULL << cpu_number());
	ipi_call_targets(mask, fn, arg);
	enable_preemption();
}

/*
 * 🔴 THE AST INTERRUPT RUNS ast_check() (#603).
 *
 * This said the interrupt did nothing and that was the whole of it (#453):
 * "taking an interrupt and returning from it IS that point -- the check
 * lives on the return path".  The return path, trap_take_ast(), looks at
 * need_ast[cpu], and nothing had set it.  ast_check() is what does: it
 * copies the running thread's ASTs into that word -- act_set_apc()
 * reaches only its caller's own processor by itself, and sends this interrupt
 * to the one a running thread is on (#925) -- and raises AST_BLOCK when a
 * switch is due.  i386's handler calls it ("MP_AST: cross-CPU reschedule
 * request"); on this machine only the tick did.
 *
 * So cause_ast_check() asked for nothing.  A thread_suspend() of a thread
 * running here waited for this processor's next tick -- act_test's arm
 * seven, at four processors, touched up to 4324 pages inside the call --
 * and so did a preemption asked from another processor.
 *
 * #748: and how many times it ran on each processor, and how many of those
 * were replays, so that the boot can ask this handler -- not a stand-in --
 * whether a raised level holds it and whether it is acknowledged once
 * (ast_vector_selftest()).  Per processor, written only by its own.
 */
static uint64_t ast_entries[SMP_MAX_CPUS];
static uint64_t ast_replays[SMP_MAX_CPUS];

static void ipi_ast_handler(struct trap_frame *frame)
{
	unsigned cpu = (unsigned) cpu_number();

	(void) frame;
	if (cpu < SMP_MAX_CPUS) {
		ast_entries[cpu]++;
		if (trap_in_replay())
			ast_replays[cpu]++;
	}
	ast_check();

	/*
	 * #748: acknowledged only when it really arrived.  In class fourteen it
	 * can be held back by a raised level and run again when the level
	 * drops, and the acknowledgement was given when it was held: a second
	 * one would dismiss whatever the processor has in service by then (see
	 * trap_in_replay() in <trap/trap.h>).
	 */
	if (!trap_in_replay())
		lapic_eoi();
}

void ipi_ast_check(unsigned cpu)
{
	lapic_send_ipi(cpu_to_apic(cpu), IPI_VECTOR_AST);

	/* #1122: a caller may be moved meanwhile, as the boot's thread may. */
	disable_preemption();
	ipi_sends[cpu_number()].asts++;
	enable_preemption();
}

void ipi_ast_counts(unsigned cpu, uint64_t *entries, uint64_t *replays)
{
	*entries = cpu < SMP_MAX_CPUS ? ast_entries[cpu] : 0;
	*replays = cpu < SMP_MAX_CPUS ? ast_replays[cpu] : 0;
}

/*
 * The stop interrupt, which does not return (#461).
 *
 * No acknowledgement, because there is nobody left waiting for one, and no
 * end-of-interrupt either: this processor is not going to take another
 * interrupt.  halt_cpu() prints where it was, on the way past, and stops.
 */
static void ipi_halt_handler(struct trap_frame *frame)
{
	(void) frame;
	halt_cpu();
	/*NOTREACHED*/
}

void ipi_halt_others(void)
{
	if (smp_online_count() <= 1)
		return;

	lapic_broadcast_ipi(IPI_VECTOR_HALT);
}
