/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 *
 * <power_save.h> for x86-64 (#450, #461).
 *
 * Whether an idle processor may stop instead of spinning.
 *
 * This answered 0 until #461, and the zero was a statement of fact rather than
 * a default: there was no idle path in x86_64/ at all, so kern/sched_prim.c's
 * three `#if POWER_SAVE' calls to machine_idle_wake() had nothing to reach.
 * Declaring the names here to make the header look complete would have moved
 * the failure from the compiler to the linker, and a build that links is not
 * the place to discover that a processor never halts.
 *
 * It said it would flip in the same change that gave the target an idle loop.
 * That change is #461 -- the application processors are in the scheduler now,
 * and three of them turning a `pause' loop at full rate is not a machine at
 * rest.  The implementation is x86_64/cpu/idle.c, and the declarations arrive
 * with it, as this header said they would.
 *
 * ⚠️ i386 also exports sched_idle_hlt, cleared by the -S boot flag.  It stays
 * absent here: the halt is closed by a Dekker pair rather than by a flag
 * somebody can turn off, and a control whose only use is to work around a race
 * is a race that has not been fixed.
 */

#ifndef _X86_64_POWER_SAVE_H_
#define _X86_64_POWER_SAVE_H_

#define POWER_SAVE	1

#ifndef __ASSEMBLER__

#include <stdint.h>
#include <cpu/spl.h>		/* #526: SPL0 */
#include <uros_development.h>	/* #849: MACHINE_IDLE_GIVEN() */

/*
 * #526: the level the idle loop waits at, whatever level it found.  The idle
 * thread holds nothing when a pass starts, so zero is always right for it --
 * and a raised level it restored instead was held for ever: the processor's
 * own tick deferred, and on the master every timeout in the machine with it.
 */
#define	MACHINE_IDLE_SPL	SPL0

/*
 * #526: the idle loop found this processor's level above MACHINE_IDLE_SPL as
 * it went to wait.  Recorded, with the raise from zero that left it there,
 * for machine_idle() to say once; called at splsched, so it only records.
 */
void		machine_idle_found_level(unsigned level);

/* One fruitless pass of the idle loop; may halt once it has had enough. */
void		machine_idle(int mycpu);

/* The idle stint is over -- this processor has a thread to run. */
void		machine_idle_exit(int mycpu);

/*
 * #1026: a handler cannot print, and leaves what it found for an idle
 * processor to say as it passes (machine_idle()).  While every processor had
 * its tick one passed within ten milliseconds; now those with nothing to run
 * sleep, and a busy one may leave a note that nobody reads.  So whoever leaves
 * one says so, and the next tick of a processor with a thread to run wakes one
 * that waits.  From an interrupt handler, both.
 */
void		machine_idle_note(void);
void		machine_idle_poke(void);
int		machine_idle_noted(void);	/* left, and not read yet */
uint32_t	machine_idle_pokes(void);	/* woken for one, so far */

/*
 * #849: the idle loop does more than wait: it hands the console's bytes to the
 * port, paints its rows, and says what the clocks and the census have for it.
 * Its processor is one that the scheduler hands threads to all the while.  So
 * it does all of it a piece at a time, a byte or a glyph, and looks for a
 * thread between two.
 *
 * machine_idle_loop() is whether the caller is that loop: the idle thread, no
 * interrupt's handler, and not one on its way down.  machine_idle_wanted() is
 * the look, FALSE for any other caller; machine_idle_piece() says that a piece
 * has been done, and the pieces between two looks are counted, for the census.
 */
int		machine_idle_loop(void);
int		machine_idle_wanted(void);
void		machine_idle_piece(void);

/* The most pieces that a processor has done between two looks, and the longest
 * that one has gone without one. */
struct machine_idle_looks {
	uint32_t	pieces;
	uint64_t	cycles;
	int		cpu;		/* whose the longest is */
	uint64_t	wait_cycles;	/* a thread handed to one, for it */
	int		wait_cpu;
};
void		machine_idle_looks(struct machine_idle_looks *l);

/*
 * A thread has been handed to processor `cpu', which was idle, and that one has
 * taken it: from urmach_processor_dispatch(), before the thread is there to be
 * seen, and from the idle loop.  Development kernels' alone, as the first is on
 * the way of every wakeup that crosses processors.
 */
#if	UROS_DEVELOPMENT
void		machine_idle_given(int cpu);
void		machine_idle_taken(int cpu);
#define	MACHINE_IDLE_GIVEN(cpu)	machine_idle_given(cpu)
#define	MACHINE_IDLE_TAKEN(cpu)	machine_idle_taken(cpu)

/* The pieces that processor `cpu's loop has done, and the notes left on that
 * processor (machine_idle_note()): idle_print_test's. */
uint32_t	machine_idle_pieces(int cpu);
uint32_t	machine_idle_notes(int cpu);
#endif

/*
 * Wake the target, which may be waiting.  Called by thread_setrun() at
 * splsched, immediately after publishing next_thread and the DISPATCHING
 * state -- the ordering matters and is explained in x86_64/cpu/idle.c.
 */
void		machine_idle_wake(int cpu);

/*
 * #738: a cross-call's wake of processor `cpu', by its word.  1 when the store
 * was the whole wake -- the word said POLLING or MWAIT, and the idle loop takes
 * the call as it leaves the poll or the wait -- and 0 when the sender must send
 * the call's interrupt.  For x86_64/cpu/ipi.c, once it has published the call.
 */
int		machine_idle_call_wake(int cpu);

/*
 * What a processor says it is doing (#738): running, or idle outside the poll
 * and the wait; polling before the wait; waiting in MWAIT; or halted.  The
 * idle word's values, said on the processor's own line and not read from the
 * word, whose line MONITOR arms: on AMD a read of it can end the wait.  A
 * snapshot, for a test that has to wake a processor while it waits; the
 * scheduler never asks.
 */
#define	MACHINE_IDLE_RUNNING	0u
#define	MACHINE_IDLE_POLLING	1u
#define	MACHINE_IDLE_MWAIT	2u
#define	MACHINE_IDLE_HALTED	3u
uint32_t	machine_idle_state(int cpu);

/*
 * What the processors' wakeups of idle processors found, by what the waker's
 * exchange read in the target's word, what their cross-calls found the same
 * way, and how many times they waited (#738).  Summed over the processors, for
 * host_info(HOST_IDLE_WAKE_INFO) and the census.
 *
 * Counted because the failure this mechanism can have is silent by nature: a
 * processor that waits and is never woken looks exactly like a processor with
 * nothing to do.  Waits that never grow mean the wait is not being reached;
 * waits far beyond the wakes mean processors are waking for something else,
 * which is a cost nobody asked for.
 */
struct machine_idle_counts {
	uint64_t	knocks;		/* HALTED: woken by an IPI */
	uint64_t	polling;	/* POLLING: the exchange alone */
	uint64_t	mwait;		/* MWAIT: the exchange's store */
	uint64_t	running;	/* RUNNING: not waiting yet, nothing sent */
	uint64_t	own;		/* the waker's own processor */
	uint64_t	halts;		/* waits in HLT */
	uint64_t	mwaits;		/* waits in MWAIT */
	uint64_t	call_polling;	/* cross-calls, POLLING: the store */
	uint64_t	call_mwait;	/* ... MWAIT: the store */
	uint64_t	call_halted;	/* ... HALTED: the call's interrupt */
	uint64_t	call_running;	/* ... RUNNING: the call's interrupt */
};

#define	MACHINE_IDLE_WAKE_COUNTS	1
void		machine_idle_wake_counts(struct machine_idle_counts *c);
/* One processor's share: its wakeups as the waker, and its own waits. */
void		machine_idle_wake_counts_cpu(int cpu,
					     struct machine_idle_counts *c);

#endif	/* __ASSEMBLER__ */

#endif /* _X86_64_POWER_SAVE_H_ */
