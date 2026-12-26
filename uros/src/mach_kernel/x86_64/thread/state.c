/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 *
 * What a thread's registers look like from outside (#408, MD contract 3/6).
 *
 * The shape, and why it is not a widened i386_thread_state, is in
 * <thread/state.h>.
 */

#include <stdint.h>

#include <cpu/desc.h>
#include <cpu/regs.h>
#include <pmap/layout.h>
#include <thread/fpu.h>
#include <thread/state.h>
#include <trap/trap.h>

void thread_state_from_frame(const struct trap_frame *frame,
			     uint64_t fs_base, uint64_t gs_base,
			     struct x86_64_thread_state *state)
{
	state->rax = frame->rax;
	state->rbx = frame->rbx;
	state->rcx = frame->rcx;
	state->rdx = frame->rdx;
	state->rdi = frame->rdi;
	state->rsi = frame->rsi;
	state->rbp = frame->rbp;
	state->rsp = frame->rsp;
	state->r8  = frame->r8;
	state->r9  = frame->r9;
	state->r10 = frame->r10;
	state->r11 = frame->r11;
	state->r12 = frame->r12;
	state->r13 = frame->r13;
	state->r14 = frame->r14;
	state->r15 = frame->r15;

	state->rip = frame->rip;
	state->rflags = frame->rflags;
	state->cs = frame->cs;
	state->ss = frame->ss;

	/*
	 * 🔴 A THREAD IN A SYSTEM CALL HAS NOT GOT THE OTHER EIGHT (#1198).
	 *
	 * The call destroys them (<syscall/syscall.h>) and its entry does not
	 * save them, so what the frame has in their places is what the thread's
	 * last trap left there: registers of some earlier moment, which were
	 * answered as this one's.  What the thread goes back with is known: SYSRET
	 * leaves rcx with rip and r11 with rflags, and the way out zeroes the six
	 * (CLEAR_CLOBBERED, syscall/entry.S).  So that is the answer, and a state
	 * that is read and written back unchanged is one the thread would have had.
	 */
	if (frame->vector == TF_CALL) {
		state->rcx = frame->rip;
		state->r11 = frame->rflags;
		state->rdi = 0;
		state->rsi = 0;
		state->rdx = 0;
		state->r8  = 0;
		state->r9  = 0;
		state->r10 = 0;
	}

	/*
	 * The bases are the CALLER's to supply, because the frame has nowhere
	 * to keep them -- they are MSRs, and nothing pushes them.
	 *
	 * 🔥 This used to read them with rdmsr(), under a note saying that was
	 * correct only while the thread being asked about was the one running.
	 * It was not: act_machine_get_state() is asked about a thread that is
	 * STOPPED, by definition -- thread_get_state() waits for it to block
	 * before asking -- so the answer was the running kernel's bases, and
	 * gs_base was this processor's per-CPU block.  A kernel base is exactly
	 * what the write direction must refuse (#440), so every read-modify-
	 * write of a stopped thread's state was refused.
	 *
	 * A parameter rather than a read, so that each caller says where its
	 * answer comes from: the pcb for a real thread, a chosen value for the
	 * self-test that has no thread at all.
	 */
	state->fs_base = fs_base;
	state->gs_base = gs_base;
}

/*
 * The flag bits a thread may choose for itself: the arithmetic results, the
 * direction flag, and the single-step flag a debugger sets.
 *
 * Everything else is refused by omission — most importantly the two I/O
 * privilege bits, which would hand out access to every port on the machine,
 * and the nested-task flag, which changes what a return instruction does.
 */
#define RFLAGS_USER_SETTABLE	0x0DD5UL	/* CF PF AF ZF SF TF DF OF */
#define RFLAGS_ALWAYS_ONE	0x0002UL	/* reserved, and must be set */

/*
 * The frame a thread is born with (#422).
 *
 * 🔥 On i386 this has always existed and is why the loader works there.  Its
 * pcb carries the user frame INSIDE it, and pcb_init() fills the selectors in
 * as the thread is made under a comment that says exactly what it is for:
 * "Guarantee that the bootstrapped thread will be in user mode."  So on that
 * machine a thread that has never run still HAS registers, and
 * thread_get_state() on it answers.
 *
 * Here the frame is a POINTER into the kernel stack, and it used to be null
 * until somebody wrote one.  act_machine_get_state() refuses a null frame --
 * correctly, there is nothing to read -- so thread_get_state() on a fresh
 * thread returned KERN_INVALID_ARGUMENT.
 *
 * ⚠️ Which nobody saw, because the loader does not look.  bootstrap's
 * set_regs() reads the state, changes rip and rsp, and writes it back, and it
 * ignores both return values -- the same eleven lines on both machines, and
 * correct on the one where the read answers.  Here the read failed, the
 * structure it was to fill stayed as the stack had left it, and fifteen
 * general registers of somebody else's locals were written into the frame of
 * a task about to enter ring 3.
 *
 * The selectors and rflags were never at risk: thread_state_to_frame() imposes
 * those below and always has.  That is precisely why this was quiet -- the
 * thread started at the right address, on the right stack, at ring 3, with
 * interrupts on, and with rubbish in rbx.
 *
 * So a thread is given its frame when it is given its stack, and this is the
 * one place that says what an untouched one contains.
 */
void thread_frame_init(struct trap_frame *frame)
{
	unsigned i;

	for (i = 0; i < sizeof *frame; i++)
		((volatile unsigned char *) frame)[i] = 0;

	frame->cs     = USER_CS_RPL3;
	frame->ss     = USER_DS_RPL3;
	frame->rflags = RFLAGS_ALWAYS_ONE | RFLAGS_IF;
	frame->vector = TF_WHOLE;	/* and not T_DIVIDE_ERROR's zero (#1198) */
}

int thread_state_bases_ok(const struct x86_64_thread_state *state)
{
	return va_is_canonical(state->fs_base) && va_is_user(state->fs_base)
	    && va_is_canonical(state->gs_base) && va_is_user(state->gs_base);
}

int thread_state_to_frame(const struct x86_64_thread_state *state,
			  struct trap_frame *frame)
{
	/*
	 * Before anything is written, because a frame half built from a
	 * request that is about to be refused is worse than either answer.
	 */
	if (!thread_state_bases_ok(state))
		return 0;			/* refused, frame untouched */

	frame->rax = state->rax;
	frame->rbx = state->rbx;
	frame->rcx = state->rcx;
	frame->rdx = state->rdx;
	frame->rdi = state->rdi;
	frame->rsi = state->rsi;
	frame->rbp = state->rbp;
	frame->rsp = state->rsp;
	frame->r8  = state->r8;
	frame->r9  = state->r9;
	frame->r10 = state->r10;
	frame->r11 = state->r11;
	frame->r12 = state->r12;
	frame->r13 = state->r13;
	frame->r14 = state->r14;
	frame->r15 = state->r15;

	frame->rip = state->rip;

	/*
	 * And here the copying stops.
	 *
	 * These three fields decide privilege, and they arrive from whoever
	 * holds a port to this thread.  A code segment naming ring 0 would be
	 * a request to execute as the kernel; I/O privilege in the flags would
	 * be a request for every port on the machine; interrupts disabled
	 * would be a request the machine cannot take the processor back.
	 *
	 * So they are not copied.  The selectors are imposed, and the flags
	 * are reduced to the bits a thread is entitled to choose, with the two
	 * the architecture requires added back.
	 *
	 * The round trip is therefore deliberately not the identity, and a
	 * test that demanded it would be demanding the hole.
	 */
	frame->cs = USER_CS_RPL3;
	frame->ss = USER_DS_RPL3;
	frame->rflags = (state->rflags & RFLAGS_USER_SETTABLE)
		      | RFLAGS_ALWAYS_ONE | RFLAGS_IF;

	/*
	 * 🔴 AND A THREAD IN A SYSTEM CALL IS TO TAKE ALL OF THEM (#1198).  Its
	 * way out is SYSRET, which would load three and throw the others away,
	 * after this had answered that they were applied.  A frame that a trap
	 * wrote keeps its vector: it goes back by IRETQ whatever is here, and the
	 * vector is why the thread stopped (exception_state_from_frame()).
	 */
	if (frame->vector == TF_CALL)
		frame->vector = TF_WHOLE;

	/*
	 * ⚠️ fs_base and gs_base are checked above and go no further here,
	 * because they are not in a frame.  The caller stores them in the pcb,
	 * and act_machine_switch_pcb() loads the FS base (#414): this check is
	 * what keeps a kernel address and a non-canonical one out of that
	 * `wrmsr', which would fault at ring 0.
	 */
	return 1;				/* applied */
}

/*
 * The legacy image is the first 512 bytes of the save area under FXSAVE and
 * under XSAVE alike — the extended components live above it — which is what
 * lets one flavour serve both.  But under XSAVE the header decides whether
 * those bytes are the thread's: fpu_area_get_legacy() reads a component the
 * header calls initial as initial, and fpu_area_set_legacy() marks what it
 * writes (#786).
 */
void float_state_from_area(const void *area, struct x86_64_float_state *state)
{
	state->valid = 1;
	state->reserved = 0;

	fpu_area_get_legacy(area, state->fx_image);
}

/*
 * 🔴 Not a copy any more (#786): fpu_area_set_legacy() refuses an image whose
 * MXCSR the restore would fault on, in the switch, in ring 0.  An image
 * marked not valid has nothing to write, and is not refused.
 */
int float_state_to_area(const struct x86_64_float_state *state, void *area)
{
	if (!state->valid)
		return 1;

	return fpu_area_set_legacy(area, state->fx_image);
}

void exception_state_from_frame(const struct trap_frame *frame,
				uint64_t fault_addr,
				struct x86_64_exception_state *state)
{
	/*
	 * No trap brought the thread here: it is in a system call, or has not run
	 * yet.  The words of the last one are still in the frame, and are not an
	 * answer (#1198).
	 */
	if (frame->vector >= IDT_VECTORS) {
		state->trapno = x86_64_TRAP_NONE;
		state->err = 0;
		state->faultvaddr = 0;
		return;
	}

	state->trapno = frame->vector;
	state->err = frame->error;

	/*
	 * Only a page fault has one.
	 *
	 * 🔥 And it is the CALLER's to supply, as the segment bases are above
	 * (#1198).  This read CR2, which is the processor's: the address of the
	 * last fault that processor took, of anybody.  The thread asked about is
	 * stopped, and whoever asks has run since, on this processor or on
	 * another, so the address was another thread's more often than not.
	 */
	state->faultvaddr = frame->vector == T_PAGE_FAULT ? fault_addr : 0;
}

/*
 * Flavor to size, in natural_t words (#453).
 *
 * <kern/exception.c> indexes this directly with the flavor a server asked
 * for, so the array is indexed by flavor number and entry zero is the hole
 * where no flavor lives.  THREAD_STATE_NONE has no state and so has size
 * zero, which is what makes "none" answerable through the same table as the
 * rest instead of through a special case at every call site.
 *
 * The assertion below is the point of writing it as an array with a checked
 * length: adding a flavor to <mach/x86_64/thread_status.h> without adding
 * its size here would otherwise read one past the end and return whatever
 * followed, as a word count, to code about to copy that many words.
 */
static unsigned int state_count[] = {
	/* no flavor 0 */		0,
	/* x86_64_THREAD_STATE */	x86_64_THREAD_STATE_COUNT,
	/* x86_64_FLOAT_STATE */	x86_64_FLOAT_STATE_COUNT,
	/* x86_64_EXCEPTION_STATE */	x86_64_EXCEPTION_STATE_COUNT,
	/* THREAD_STATE_NONE */		0,
};

_Static_assert(sizeof(state_count) / sizeof(state_count[0])
	       == THREAD_STATE_NONE + 1,
	       "state_count[] and the flavor list in "
	       "<mach/x86_64/thread_status.h> have drifted apart");

/*
 * The only way to the table, because its size is known only here (#887).  A
 * flavor comes from whoever registered an exception port, so the bound is
 * here, in the one place every reader goes through.  0 means no state, for a
 * flavor outside the table as for THREAD_STATE_NONE, and a negative number
 * leaves through the unsigned comparison.
 */
unsigned int
urmach_state_count(int flavor)
{
	if ((unsigned int) flavor >= sizeof(state_count) / sizeof(state_count[0]))
		return 0;
	return state_count[flavor];
}

/*
 * And that every size in it fits the buffer the exception path puts on its
 * stack (#408).
 *
 * <kern/exception.c> declares `natural_t state[THREAD_MACHINE_STATE_MAX]',
 * asks urmach_state_count() for the count, and hands both to
 * act_machine_get_state().  Nothing between those three lines compares the
 * table against the buffer, so a flavor whose size exceeded the maximum would
 * be written past the end of a kernel stack array, by a flavor that was a
 * legal one.  urmach_state_count() bounds the index and these bound the
 * entries: a flavor outside the table is answered 0 and never reaches a
 * buffer (#887).
 *
 * The assertion in <thread/state.h> does not cover this: it ties
 * THREAD_MACHINE_STATE_MAX to what a *message* can carry, and
 * THREAD_MACHINE_STATE_MAX is itself defined as the float flavor's count, so
 * a new and larger flavor would satisfy it while overflowing the buffer.
 * These are the other direction, one per flavor, so that adding one stops the
 * build until the maximum is raised with it.
 */
_Static_assert(x86_64_THREAD_STATE_COUNT <= THREAD_MACHINE_STATE_MAX,
	       "the thread state flavor no longer fits the buffer "
	       "kern/exception.c reads it into");
_Static_assert(x86_64_FLOAT_STATE_COUNT <= THREAD_MACHINE_STATE_MAX,
	       "the float state flavor no longer fits the buffer "
	       "kern/exception.c reads it into");
_Static_assert(x86_64_EXCEPTION_STATE_COUNT <= THREAD_MACHINE_STATE_MAX,
	       "the exception state flavor no longer fits the buffer "
	       "kern/exception.c reads it into");
