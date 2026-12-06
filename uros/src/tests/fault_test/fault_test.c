/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 *
 * The three arms of #467, each asked of a real task (#467).
 *
 * #467 is where a fault stops being a halt and becomes something the kernel
 * does on behalf of a thread.  It has three arms, and the issue says why they
 * could not be written before #422: each of them needs a `vm_map_t' that comes
 * from a thread, and until bootstrap ran as init there was no thread to have
 * one.  The ring-3 probe in syscall/probe.S is not a substitute -- it is a page
 * and a stack pointer entered with iretq, with no task around it.
 *
 * So this is a task.  It runs as a bundle entry beside the name server, prints
 * one line per arm, and each line is a value rather than a verdict wherever a
 * value says more.
 *
 * ⚠️ The three are deliberately in this order, because each one that passes is
 * a precondition for reading the next honestly: a program that cannot fault on
 * its own memory and carry on cannot be trusted to report anything at all.
 *
 * Two came later, each a question of the same kind asked of the same task:
 * [4], a copy the kernel cannot make, and [5], a single step from ring 3,
 * reported from the step's own frame (#650).
 */

#include <mach.h>
#include <mach/mach_traps.h>
#include <mach/message.h>
#include <mach/exception.h>
#include <mach/task_special_ports.h>
#include <mach/vm_prot.h>

/*
 * ⚠️ mach_host.h and not mach.h: task_set_exception_ports is generated from
 * mach_host.defs, and the umbrella header does not pull that half in.  Without
 * this the call compiles as an implicit declaration returning int -- which on
 * this target means five arguments passed to a prototype nobody checked.
 */
#include <mach/mach_host.h>

#include <stdio.h>
#include <pthread.h>

#include "exc_server.h"

/*
 * What ring 3 writes and reads back, and it is a pattern rather than a flag.
 *
 * A page arriving from vm_allocate is zero, so a test that stored 1 and found
 * 1 would also pass on a kernel that never let the store happen and handed
 * back a different zero page.  A value that could not have been there by
 * accident is the difference between "the store landed" and "something is
 * readable here".
 */
#define WITNESS		0x5eeded1eafULL

/*
 * How many arms there are: the summary line says it and the exit status
 * compares with it, so it is said once.  The two used to be written apart and
 * disagreed -- "of 4 arms passed" printed, and an exit status that asked for 3.
 */
#define FT_ARMS		6

/*
 * Where the second arm faults, and why this address.
 *
 * The lower half is the task's to have and this task does not have this piece
 * of it: nothing has been vm_allocate'd here, so the fault is a real
 * KERN_INVALID_ADDRESS rather than a protection question, and EXC_BAD_ACCESS
 * is what the task's handler must be told.
 *
 * ⚠️ Not a null pointer, and not a kernel address.  Zero is where a hundred
 * other defects also land, so a report naming zero would not distinguish this
 * arm from any of them.  And an address in the upper half is a question of
 * its own: the processor faults on it like on any other, and the kernel has
 * to answer it without asking a map -- arm six (#807).  This comment used to
 * say the processor refused it before the kernel had an opinion; the kernel
 * had one, and it was to resolve the fault in kernel_map.
 */
#define UNOWNED		((vm_offset_t) 0x0000200000000000ULL)

static mach_port_t	exc_port;
static volatile int	exception_seen;
static volatile int	exception_type;
static volatile natural_t exception_code0;

/*
 * ── Arm one: a fault on memory the task owns and has never touched ────
 *
 * vm_allocate maps a range and populates nothing; the first store into it is a
 * page fault that vm_fault() is supposed to resolve, after which the very same
 * instruction runs again and succeeds.  Before #467 this halted the machine.
 *
 * Two pages rather than one, because the second is what the third arm needs
 * untouched, and allocating them together is what makes them adjacent.
 */
static vm_address_t	region;
static vm_size_t	region_size;

static int
arm_one_fault_and_resume(void)
{
	volatile unsigned long long	*p;
	kern_return_t			kr;

	region_size = 2 * vm_page_size;
	region = 0;

	kr = vm_allocate(mach_task_self(), &region, region_size, TRUE);
	if (kr != KERN_SUCCESS) {
		printf("fault_test: [1] vm_allocate failed (%d) — WRONG\n", kr);
		return 0;
	}

	/*
	 * The fault.  Nothing here checks for it: if it is not resolved this
	 * store never completes and there is no line after this one, which is
	 * itself the report on a kernel that cannot do it.
	 */
	p = (volatile unsigned long long *) region;
	*p = WITNESS;

	if (*p != WITNESS) {
		printf("fault_test: [1] wrote 0x%llx, read 0x%llx — WRONG\n",
		       (unsigned long long) WITNESS, (unsigned long long) *p);
		return 0;
	}

	printf("fault_test: [1] a fault on an unmapped-but-valid page resolved "
	       "and the instruction resumed, leaving 0x%llx\n",
	       (unsigned long long) *p);
	return 1;
}

/*
 * ── Arm three: the kernel faults, in ring 0, on the task's memory ─────
 *
 * The kernel copies a message out of the sender's buffer with one copyinmsg()
 * of the whole send_size (ipc/ipc_kmsg.c).  So a message whose header sits on a
 * page this task has touched and whose tail runs onto a page it has NOT is a
 * copyin, in ring 0, across a mapping that is real and not yet resident.
 *
 * That is the arm the issue words as "copyin on a user page that is mapped but
 * not resident succeeds instead of returning an error", and it is the one with
 * the sharpest failure: before #467 the fault-recovery table answered first,
 * the copy returned an error, and mach_msg told the caller the task did not
 * have memory it does in fact have.
 *
 * ⚠️ The tail is never written by this program.  A page becomes resident by
 * being touched, so a test that filled the tail with a pattern would destroy
 * the very condition it is testing.  Zero is therefore the only content it can
 * have, and zero is what the receive checks for -- which is sound here because
 * the receive buffer is scribbled with a non-zero pattern first, so zeros in it
 * afterwards came from the message and not from never having been written.
 */
#define SCRIBBLE	0xA5

static int
arm_three_copyin_not_resident(void)
{
	mach_port_t		port = MACH_PORT_NULL;
	mach_msg_header_t	*msg;
	unsigned char		*rcv;
	mach_msg_size_t		send_size;
	vm_address_t		rcv_region = 0;
	kern_return_t		kr;
	mach_msg_return_t	mr;
	unsigned int		i;
	unsigned int		zeros;

	kr = mach_port_allocate(mach_task_self(),
				MACH_PORT_RIGHT_RECEIVE, &port);
	if (kr != KERN_SUCCESS) {
		printf("fault_test: [3] mach_port_allocate failed (%d) — WRONG\n",
		       kr);
		return 0;
	}
	(void) mach_port_insert_right(mach_task_self(), port, port,
				      MACH_MSG_TYPE_MAKE_SEND);

	/*
	 * The header goes near the end of the first page -- the one arm one
	 * touched -- so that a message a little larger than what is left runs
	 * onto the second, which nothing has touched.
	 */
	send_size = (mach_msg_size_t) (vm_page_size / 2);
	msg = (mach_msg_header_t *) (region + vm_page_size - (vm_page_size / 4));

	msg->msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0);
	msg->msgh_size = send_size;
	msg->msgh_remote_port = port;
	msg->msgh_local_port = MACH_PORT_NULL;
	msg->msgh_id = 0x467;

	/* A buffer to receive into, scribbled so that zeros in it mean something. */
	kr = vm_allocate(mach_task_self(), &rcv_region,
			 (vm_size_t) (2 * vm_page_size), TRUE);
	if (kr != KERN_SUCCESS) {
		printf("fault_test: [3] vm_allocate failed (%d) — WRONG\n", kr);
		return 0;
	}
	rcv = (unsigned char *) rcv_region;
	for (i = 0; i < 2 * vm_page_size; i++)
		rcv[i] = SCRIBBLE;

	mr = mach_msg(msg, MACH_SEND_MSG, send_size, 0,
		      MACH_PORT_NULL, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
	if (mr != MACH_MSG_SUCCESS) {
		printf("fault_test: [3] the send returned 0x%x — WRONG, the "
		       "kernel could not copy in a page the task owns\n", mr);
		return 0;
	}

	mr = mach_msg((mach_msg_header_t *) rcv, MACH_RCV_MSG, 0,
		      (mach_msg_size_t) (2 * vm_page_size), port,
		      MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
	if (mr != MACH_MSG_SUCCESS) {
		printf("fault_test: [3] the receive returned 0x%x — WRONG\n", mr);
		return 0;
	}

	/*
	 * Count the tail that came from the untouched page.  It has to be
	 * zeros, and it has to be the right number of them: a copy that stopped
	 * at the page boundary would leave the scribble behind it.
	 */
	zeros = 0;
	for (i = sizeof(mach_msg_header_t); i < send_size; i++)
		if (rcv[i] == 0)
			zeros++;

	printf("fault_test: [3] a message whose tail lay on an untouched page "
	       "copied in whole: %u of %u bytes arrived, %u zero%s\n",
	       (unsigned) send_size, (unsigned) send_size, zeros,
	       (zeros == send_size - sizeof(mach_msg_header_t))
	       ? " — the whole tail" : " — WRONG, the copy stopped short");

	return zeros == send_size - sizeof(mach_msg_header_t);
}

/*
 * ── Arm two: a fault on memory the task does NOT own ──────────────────
 *
 * vm_fault() will refuse this one, and refusing is the right answer: the arm
 * is about what happens next.  The machine-independent exception() path is
 * supposed to find the port the task named and send it a message describing
 * the fault, so that a debugger or a personality server hears about it instead
 * of the machine stopping.
 *
 * ⚠️ Two threads, and not because the fault needs one.  A thread that faults
 * is suspended inside exception_raise() waiting for its handler to answer, so
 * a program that faulted on its only thread would have nobody left to receive
 * the message it just sent.  The faulting thread is therefore the disposable
 * one and the main thread is the handler.
 */
static volatile int	victim_resumed;

static void *
the_thread_that_faults(void *arg)
{
	volatile unsigned long *p = (volatile unsigned long *) UNOWNED;
	unsigned long		got;

	(void) arg;

	/*
	 * A read rather than a write, so that a kernel which resolved this by
	 * accident would have to have invented a mapping rather than merely
	 * been generous about permissions.
	 *
	 * It does not come back until the handler below has made the address
	 * good and answered: that round trip IS the arm.
	 */
	got = *p;

	victim_resumed = 1;
	printf("fault_test: [2] and the thread resumed at the instruction that "
	       "faulted, reading 0x%lx from the page its handler mapped\n", got);
	return NULL;
}

/*
 * ── Arm five: a single step from ring 3, reported from its own frame ──
 *
 * A debug exception runs on a stack of its own, IST_DEBUG, and the frame the
 * processor pushes for it lands there -- not at the top of the thread's
 * kernel stack, where pcb->user points and where thread_get_state() reads.
 * From ring 3 the exception becomes EXC_BREAKPOINT and the thread waits in
 * exception() while this handler runs.  If nothing moved the frame, the state
 * read here is the one the thread's LAST ordinary entry saved -- a system call
 * or an interrupt -- and a debugger stepping a program is shown where the
 * program was some time before.
 *
 * So a thread sets TF with popfq and executes one more instruction: a TF set
 * by popf takes effect one instruction late, so the trap comes after that
 * instruction, and the rip read here must be the address after it, which this
 * file names ft_step_after.  The rflags read must have TF set, as the step's
 * own frame does and a system call's never would.  Then the handler sends the
 * thread to a landing function with TF clear.
 *
 * ⚠️ The stack pointer the thread lands on is the one in the state read here.
 * When that state is stale it is still this thread's own stack, from a moment
 * earlier, and that is all pthread_exit() needs: the landing never returns.
 */
#define RFLAGS_TF	0x100UL

extern char			ft_step_after[];
static mach_port_t		step_port;
static volatile int		step_seen, step_type, step_landed;
static volatile int		step_fell_through, step_extra;
static volatile natural_t	step_code0;
static volatile uint64_t	step_rip, step_rflags;
static volatile kern_return_t	step_get_kr, step_set_kr;

static void
the_step_landing(void)
{
	step_landed = 1;
	pthread_exit(NULL);
}

static void *
the_thread_that_steps(void *arg)
{
	(void) arg;

	/*
	 * Below the red zone first: pushfq writes under the stack pointer,
	 * where a function may keep its locals.  The add that puts the stack
	 * pointer back is the one instruction stepped.
	 */
	__asm__ volatile(
		"subq	$128, %%rsp\n\t"
		"pushfq\n\t"
		"orq	$0x100, (%%rsp)\n\t"
		"popfq\n\t"
		"addq	$128, %%rsp\n\t"
		".globl	ft_step_after\n"
		"ft_step_after:\n\t"
		"nop\n\t"
		: : : "memory", "cc");

	/* No trap, or one whose handler let the thread go on from here. */
	step_fell_through = 1;
	return NULL;
}

/*
 * Arm five's half of the handler: what the state says, kept, and the thread
 * sent on to the landing with TF clear -- whatever the state said, so that a
 * thread shown a stale frame does not go on stepping.
 */
static kern_return_t
step_caught(mach_port_t thread, mach_port_t task, exception_data_t code,
	    mach_msg_type_number_t codeCnt)
{
	struct x86_64_thread_state	st;
	mach_msg_type_number_t		n = x86_64_THREAD_STATE_COUNT;

	if (step_seen) {
		/* A second trap: TF was still set when the thread resumed. */
		step_extra++;
	} else {
		step_type = EXC_BREAKPOINT;
		step_code0 = (codeCnt > 0) ? code[0] : 0;
		step_seen = 1;
	}

	step_get_kr = thread_get_state(thread, x86_64_THREAD_STATE,
				       (thread_state_t) &st, &n);
	if (step_get_kr == KERN_SUCCESS) {
		if (step_extra == 0) {
			step_rip = st.rip;
			step_rflags = st.rflags;
		}
		st.rip = (uint64_t) (uintptr_t) the_step_landing;
		st.rsp = (st.rsp & ~15UL) - 8;	/* as a call leaves it */
		st.rflags &= ~RFLAGS_TF;
		step_set_kr = thread_set_state(thread, x86_64_THREAD_STATE,
					       (thread_state_t) &st,
					       x86_64_THREAD_STATE_COUNT);
	}

	/* Both rights came with the message, and they are this handler's. */
	(void) mach_port_deallocate(mach_task_self(), thread);
	(void) mach_port_deallocate(mach_task_self(), task);
	return KERN_SUCCESS;
}

/*
 * ── Arm six's thread and handler: a load from ring 3 on the kernel half ───
 *
 * The thread loads one word from kh_target, an address of the kernel half,
 * and nothing should let it: the processor faults, and the kernel has to send
 * that fault to this task without asking any map (#807).  There is no address
 * to make good, so the handler sends the thread on to a landing instead, as
 * arm five's does.  A thread that comes back from the load with a value has
 * read the kernel's memory, and says so.
 */
static mach_port_t		kh_port;
static volatile int		kh_seen, kh_type, kh_landed, kh_fell_through;
static volatile natural_t	kh_code0;
static volatile uint64_t	kh_target;
static volatile kern_return_t	kh_state_kr;

static void
the_kernel_half_landing(void)
{
	kh_landed = 1;
	pthread_exit(NULL);
}

static void *
the_thread_that_reads_the_kernel_half(void *arg)
{
	uint64_t	word;

	(void) arg;
	__asm__ volatile("movq	(%1), %0" : "=r" (word) : "r" (kh_target)
			 : "memory");
	(void) word;
	kh_fell_through = 1;
	return NULL;
}

static kern_return_t
kh_caught(mach_port_t thread, mach_port_t task, int exception,
	  exception_data_t code, mach_msg_type_number_t codeCnt)
{
	struct x86_64_thread_state	st;
	mach_msg_type_number_t		n = x86_64_THREAD_STATE_COUNT;

	kh_type = exception;
	kh_code0 = (codeCnt > 0) ? code[0] : 0;
	kh_seen = 1;

	kh_state_kr = thread_get_state(thread, x86_64_THREAD_STATE,
				       (thread_state_t) &st, &n);
	if (kh_state_kr == KERN_SUCCESS) {
		st.rip = (uint64_t) (uintptr_t) the_kernel_half_landing;
		st.rsp = (st.rsp & ~15UL) - 8;	/* as a call leaves it */
		kh_state_kr = thread_set_state(thread, x86_64_THREAD_STATE,
					       (thread_state_t) &st,
					       x86_64_THREAD_STATE_COUNT);
	}

	(void) mach_port_deallocate(mach_task_self(), thread);
	(void) mach_port_deallocate(mach_task_self(), task);
	return KERN_SUCCESS;
}

/*
 * What exc_server calls when the message arrives.  MIG demands this name and
 * this shape; it is the whole of the handler.
 */
kern_return_t
catch_exception_raise(mach_port_t exception_port, mach_port_t thread,
		      mach_port_t task, int exception,
		      exception_data_t code, mach_msg_type_number_t codeCnt)
{
	if (exception == EXC_BREAKPOINT)
		return step_caught(thread, task, code, codeCnt);
	if (exception_port == kh_port)
		return kh_caught(thread, task, exception, code, codeCnt);

	(void) exception_port;
	(void) task;

	vm_address_t	fix = UNOWNED;

	(void) exception_port;
	(void) thread;

	exception_type = exception;
	exception_code0 = (codeCnt > 0) ? code[0] : 0;
	exception_seen = 1;

	/*
	 * Make the address good, then answer, which is what a handler is FOR.
	 *
	 * ⚠️ Not thread_terminate(), and the difference is a kernel panic.
	 * Terminating a thread that is stopped inside exception_raise() runs
	 * the activation return handlers, and x86-64's act_machine_return() is
	 * still the stub #453 left: `this machine has no RPC activation chain
	 * to return through'.  Found by this test doing exactly that, on four
	 * processors; see the issue it opened.
	 *
	 * Repairing and resuming is also the better demonstration.  Answering
	 * KERN_SUCCESS sends the thread back to the instruction that faulted,
	 * so a run that prints the line below has shown the whole round trip --
	 * fault, message, handler, reply, resume -- which is what a pager or a
	 * debugger does and what the arm is really about.
	 */
	if (vm_allocate(task, &fix, vm_page_size, FALSE) != KERN_SUCCESS) {
		printf("fault_test: [2] the handler could not map 0x%lx — WRONG\n",
		       (unsigned long) UNOWNED);
		return KERN_FAILURE;
	}

	return KERN_SUCCESS;
}

kern_return_t
catch_exception_raise_state(mach_port_t exception_port, int exception,
			    exception_data_t code, mach_msg_type_number_t codeCnt,
			    int *flavor, thread_state_t old_state,
			    mach_msg_type_number_t old_stateCnt,
			    thread_state_t new_state,
			    mach_msg_type_number_t *new_stateCnt)
{
	(void) exception_port; (void) exception; (void) code; (void) codeCnt;
	(void) flavor; (void) old_state; (void) old_stateCnt;
	(void) new_state; (void) new_stateCnt;
	return KERN_FAILURE;
}

kern_return_t
catch_exception_raise_state_identity(mach_port_t exception_port,
				     mach_port_t thread, mach_port_t task,
				     int exception, exception_data_t code,
				     mach_msg_type_number_t codeCnt,
				     int *flavor, thread_state_t old_state,
				     mach_msg_type_number_t old_stateCnt,
				     thread_state_t new_state,
				     mach_msg_type_number_t *new_stateCnt)
{
	(void) exception_port; (void) thread; (void) task; (void) exception;
	(void) code; (void) codeCnt; (void) flavor; (void) old_state;
	(void) old_stateCnt; (void) new_state; (void) new_stateCnt;
	return KERN_FAILURE;
}

/*
 * [4] A COPY THE KERNEL CANNOT MAKE MUST FAIL, AND THIS TASK MUST SURVIVE IT.
 *
 * Arm three covers the copy that faults and RECOVERS -- a page the task owns
 * and has not touched, which vm_fault brings in.  Nothing covered the other
 * half: an address the task does not own at all, where the copy has to give up
 * through the recovery table and answer an error.
 *
 * 🔑 The two are different mechanisms, not two sizes of the same one.  Arm
 * three exercises vm_fault; this exercises EX_TABLE.  A copy routine can pass
 * arm three and, on the unrecoverable address, fault the KERNEL -- which is a
 * panic, not an error return -- or loop for ever retrying an instruction
 * vm_fault keeps answering success to, which is exactly what #468 did for
 * months while every self-test passed.
 *
 * ⚠️ The address is in the user half and deliberately far from anything this
 * task maps, so the range check inside copyin() lets it through and the page
 * tables are what refuse it.  An address in the KERNEL half would be rejected
 * by the range check and would test that instead -- a different guard, and the
 * one that is easy to pass by accident.
 */
static int
arm_four_copy_that_must_fail(void)
{
	mach_port_t		port = MACH_PORT_NULL;
	mach_msg_header_t	*bad;
	mach_msg_return_t	mr;
	kern_return_t		kr;

	kr = mach_port_allocate(mach_task_self(),
				MACH_PORT_RIGHT_RECEIVE, &port);
	if (kr != KERN_SUCCESS) {
		printf("fault_test: [4] mach_port_allocate failed (%d) — "
		       "WRONG\n", kr);
		return 0;
	}

	/*
	 * A user address this task has never mapped.  Well below VM_MAX_ADDRESS
	 * so the range check passes it, and nowhere near the heap, the stack or
	 * the region arm one allocated.
	 */
	bad = (mach_msg_header_t *) (uintptr_t) 0x0000600000000000ULL;

	mr = mach_msg(bad, MACH_SEND_MSG, sizeof (mach_msg_header_t), 0,
		      MACH_PORT_NULL, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);

	printf("fault_test: [4] a send whose header is at %p returned 0x%x%s\n",
	       (void *) bad, (unsigned) mr,
	       (mr == MACH_SEND_INVALID_DATA)
	       ? " — MACH_SEND_INVALID_DATA: the copy gave up and said so"
	       : " — WRONG, expected MACH_SEND_INVALID_DATA (0x10000002)");

	/*
	 * 🔑 And the program is still here to print this, which is half the
	 * claim: a kernel that faulted on that address instead of recovering
	 * would not have come back to user mode at all.
	 */
	(void) mach_port_deallocate(mach_task_self(), port);

	return mr == MACH_SEND_INVALID_DATA;
}

static int
arm_two_exception_to_the_task(void)
{
	pthread_t	victim;
	kern_return_t	kr;

	kr = mach_port_allocate(mach_task_self(),
				MACH_PORT_RIGHT_RECEIVE, &exc_port);
	if (kr != KERN_SUCCESS) {
		printf("fault_test: [2] mach_port_allocate failed (%d) — WRONG\n",
		       kr);
		return 0;
	}
	kr = mach_port_insert_right(mach_task_self(), exc_port, exc_port,
				    MACH_MSG_TYPE_MAKE_SEND);
	if (kr != KERN_SUCCESS) {
		printf("fault_test: [2] insert_right failed (%d) — WRONG\n", kr);
		return 0;
	}

	kr = task_set_exception_ports(mach_task_self(), EXC_MASK_BAD_ACCESS,
				      exc_port, EXCEPTION_DEFAULT,
				      THREAD_STATE_NONE);
	if (kr != KERN_SUCCESS) {
		printf("fault_test: [2] task_set_exception_ports failed (%d)"
		       " — WRONG\n", kr);
		return 0;
	}

	if (pthread_create(&victim, NULL, the_thread_that_faults, NULL) != 0) {
		printf("fault_test: [2] pthread_create failed — WRONG\n");
		return 0;
	}

	/*
	 * One message, and then stop asking.  mach_msg_server_once returns
	 * after it has demultiplexed exactly one, which is all this arm has to
	 * see; a loop would leave the program with nothing to print.
	 */
	(void) mach_msg_server_once(exc_server, 4096, exc_port,
				    MACH_MSG_OPTION_NONE);

	if (!exception_seen) {
		printf("fault_test: [2] no exception arrived — WRONG\n");
		return 0;
	}

	/*
	 * Wait for the thread the handler sent back, so that the line it prints
	 * is inside this arm rather than racing the summary below it.
	 */
	(void) pthread_join(victim, NULL);

	printf("fault_test: [2] a fault on 0x%lx reached the task's exception "
	       "port as exception %d code %u%s\n",
	       (unsigned long) UNOWNED, exception_type,
	       (unsigned) exception_code0,
	       (exception_type == EXC_BAD_ACCESS)
	       ? " — EXC_BAD_ACCESS, named by the kernel and not by this program"
	       : " — WRONG, that is not EXC_BAD_ACCESS");

	if (!victim_resumed) {
		printf("fault_test: [2] but the thread never came back — WRONG\n");
		return 0;
	}

	return exception_type == EXC_BAD_ACCESS;
}

/*
 * One exception message on `port', waited for at most `ms' milliseconds,
 * handled and answered.  mach_msg_server_once() waits for ever, and a step
 * that never traps -- or a fault the kernel keeps resolving (arm six) --
 * would leave this program waiting with it.
 */
static boolean_t
serve_one(mach_port_t port, mach_msg_timeout_t ms)
{
	union {
		mach_msg_header_t	head;
		char			room[1024];
	} req, rep;

	if (mach_msg(&req.head, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof req,
		     port, ms, MACH_PORT_NULL) != MACH_MSG_SUCCESS)
		return FALSE;
	(void) exc_server(&req.head, &rep.head);
	(void) mach_msg(&rep.head, MACH_SEND_MSG, rep.head.msgh_size, 0,
			MACH_PORT_NULL, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
	return TRUE;
}

static int
arm_five_single_step(void)
{
	pthread_t	stepper;
	kern_return_t	kr;
	unsigned	waited;
	int		ok = 0;

	kr = mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE,
				&step_port);
	if (kr == KERN_SUCCESS)
		kr = mach_port_insert_right(mach_task_self(), step_port,
					    step_port, MACH_MSG_TYPE_MAKE_SEND);
	if (kr == KERN_SUCCESS)
		kr = task_set_exception_ports(mach_task_self(),
					      EXC_MASK_BREAKPOINT, step_port,
					      EXCEPTION_DEFAULT,
					      THREAD_STATE_NONE);
	if (kr != KERN_SUCCESS) {
		printf("fault_test: [5] the exception port could not be set up "
		       "(%d) — WRONG\n", kr);
		return 0;
	}

	if (pthread_create(&stepper, NULL, the_thread_that_steps, NULL) != 0) {
		printf("fault_test: [5] pthread_create failed — WRONG\n");
		return 0;
	}

	if (!serve_one(step_port, 5000)) {
		printf("fault_test: [5] no exception arrived in 5 s%s — WRONG\n",
		       step_fell_through ? ", and the thread went on past the "
					   "step" : "");
		return 0;
	}

	/*
	 * The landing, bounded, and serving on the way: a thread that resumed
	 * with TF still set traps again, and that message must be answered or
	 * the thread waits in exception() for ever.
	 */
	for (waited = 0; !step_landed && !step_fell_through && waited < 500;
	     waited++)
		(void) serve_one(step_port, 10);
	if (step_landed || step_fell_through)
		(void) pthread_join(stepper, NULL);

	printf("fault_test: [5] a single step from ring 3 reached the task as "
	       "exception %d code %u; the handler read rip %p and rflags 0x%lx, "
	       "and the step ended at %p\n", step_type, (unsigned) step_code0,
	       (void *) (uintptr_t) step_rip, (unsigned long) step_rflags,
	       (void *) ft_step_after);

	if (step_type != EXC_BREAKPOINT || step_code0 != EXC_X86_64_SGLSTP)
		printf("fault_test: [5] WRONG — expected EXC_BREAKPOINT (%d) code "
		       "EXC_X86_64_SGLSTP (%d)\n", EXC_BREAKPOINT,
		       EXC_X86_64_SGLSTP);
	else if (step_get_kr != KERN_SUCCESS || step_set_kr != KERN_SUCCESS)
		printf("fault_test: [5] WRONG — thread_get_state answered %d and "
		       "thread_set_state %d\n", step_get_kr, step_set_kr);
	else if (step_rip != (uint64_t) (uintptr_t) ft_step_after
		 || (step_rflags & RFLAGS_TF) == 0)
		printf("fault_test: [5] WRONG — the state the handler read is not "
		       "the step's: the frame of an earlier entry into the kernel "
		       "(#650)\n");
	else if (!step_landed)
		printf("fault_test: [5] WRONG — the thread did not arrive where "
		       "the handler sent it%s\n", step_fell_through
		       ? ": it went on from the step instead" : "");
	else if (step_extra != 0)
		printf("fault_test: [5] WRONG — %d more traps after the handler "
		       "cleared TF\n", step_extra);
	else {
		printf("fault_test: [5] the handler read the step's own frame and "
		       "the thread went where it was sent\n");
		ok = 1;
	}

	(void) task_set_exception_ports(mach_task_self(), EXC_MASK_BREAKPOINT,
					MACH_PORT_NULL, EXCEPTION_DEFAULT,
					THREAD_STATE_NONE);
	(void) mach_port_mod_refs(mach_task_self(), step_port,
				  MACH_PORT_RIGHT_RECEIVE, -1);
	(void) mach_port_deallocate(mach_task_self(), step_port);
	return ok;
}

/*
 * [6] A LOAD FROM RING 3 ON THE KERNEL HALF IS THE TASK'S ERROR, AND NOTHING
 * MORE (#807).
 *
 * The page-fault path chose its map by the address alone, so a fault from
 * ring 3 on a kernel address went to kernel_map -- where kmem_init() had
 * reserved the direct map as ordinary zero-fill memory, and vm_fault()
 * "resolved" the load by putting a page in place of the direct map's leaf.
 * The page was the kernel's, so the load faulted again, and again, and the
 * kernel had lost the memory the leaf mapped.
 *
 * Two addresses, both inside kernel_map: the direct map's base, and the
 * kernel heap's base, where the VM keeps the tables it took before it existed.
 * For each the task must be told EXC_BAD_ACCESS with KERN_INVALID_ADDRESS,
 * the answer of a map that does not hold the address -- because none was
 * asked.  KERN_PROTECTION_FAILURE is kernel_map's answer, since kmem_init()
 * reserves that range with no access: the kernel asked its own map.  No
 * exception at all within five seconds is the old behaviour, the fault
 * resolved over and over.
 *
 * The addresses are DIRECT_MAP_BASE and KERNEL_HEAP_BASE of
 * x86_64/pmap/layout.h, written out because no header hands them to a task.
 * The subcode would say which address faulted, but it carries 32 bits (#837).
 *
 * Then the kernel is asked to zero-fill pages for this task, which it does
 * through the direct map: a kernel that had lost part of it would stop there.
 */
#define KH_PAGES	64

static int
arm_six_kernel_half(void)
{
	static const struct {
		uint64_t	va;
		const char	*what;
	} probe[] = {
		{ 0xffff800000000000ULL, "the direct map's base" },
		{ 0xffffc00000000000ULL, "the kernel heap's base" },
	};
	kern_return_t	kr;
	vm_address_t	fresh = 0;
	unsigned	i, waited, zeroed = 0;
	int		ok = 1;

	kr = mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE,
				&kh_port);
	if (kr == KERN_SUCCESS)
		kr = mach_port_insert_right(mach_task_self(), kh_port,
					    kh_port, MACH_MSG_TYPE_MAKE_SEND);
	if (kr == KERN_SUCCESS)
		kr = task_set_exception_ports(mach_task_self(),
					      EXC_MASK_BAD_ACCESS, kh_port,
					      EXCEPTION_DEFAULT,
					      THREAD_STATE_NONE);
	if (kr != KERN_SUCCESS) {
		printf("fault_test: [6] the exception port could not be set up "
		       "(%d) — WRONG\n", kr);
		return 0;
	}

	for (i = 0; i < sizeof probe / sizeof probe[0]; i++) {
		pthread_t	reader;

		kh_seen = kh_landed = kh_fell_through = 0;
		kh_type = 0;
		kh_code0 = 0;
		kh_state_kr = KERN_SUCCESS;
		kh_target = probe[i].va;

		if (pthread_create(&reader, NULL,
				   the_thread_that_reads_the_kernel_half,
				   NULL) != 0) {
			printf("fault_test: [6] pthread_create failed — WRONG\n");
			ok = 0;
			break;
		}

		if (!serve_one(kh_port, 5000)) {
			printf("fault_test: [6] a load from ring 3 at 0x%lx, %s, "
			       "raised no exception in 5 s%s — WRONG (#807)\n",
			       (unsigned long) probe[i].va, probe[i].what,
			       kh_fell_through
			       ? ", and came back with the kernel's word"
			       : ": the kernel kept resolving it");
			ok = 0;
			continue;	/* that reader cannot be joined */
		}

		for (waited = 0; !kh_landed && !kh_fell_through && waited < 500;
		     waited++)
			(void) serve_one(kh_port, 10);
		if (kh_landed || kh_fell_through)
			(void) pthread_join(reader, NULL);

		/*
		 * Each outcome is one printf, the whole line.  Printed in two,
		 * the line let another thread's output in between, and under
		 * TCG it did: it came out cut right after its code.
		 */
#define KH_LINE	"fault_test: [6] a load from ring 3 at 0x%lx, %s, reached " \
		"the task as exception %d code %u — "
#define KH_ARGS	(unsigned long) probe[i].va, probe[i].what, kh_type, \
		(unsigned) kh_code0

		if (kh_type == EXC_BAD_ACCESS && kh_code0 == KERN_INVALID_ADDRESS
		    && kh_landed) {
			printf(KH_LINE "EXC_BAD_ACCESS, KERN_INVALID_ADDRESS: "
			       "no map was asked\n", KH_ARGS);
			continue;
		}
		ok = 0;
		if (kh_type == EXC_BAD_ACCESS
		    && kh_code0 == KERN_PROTECTION_FAILURE)
			printf(KH_LINE "WRONG, KERN_PROTECTION_FAILURE is "
			       "kernel_map's answer: the kernel asked its own "
			       "map (#807)\n", KH_ARGS);
		else if (kh_type != EXC_BAD_ACCESS
			 || kh_code0 != KERN_INVALID_ADDRESS)
			printf(KH_LINE "WRONG, expected EXC_BAD_ACCESS (%d) code "
			       "KERN_INVALID_ADDRESS (%d)\n", KH_ARGS,
			       EXC_BAD_ACCESS, KERN_INVALID_ADDRESS);
		else
			printf(KH_LINE "WRONG, the thread did not arrive where "
			       "the handler sent it (state %d)%s\n", KH_ARGS,
			       kh_state_kr, kh_fell_through
			       ? ", it went on past the load" : "");
#undef KH_ARGS
#undef KH_LINE
	}

	(void) task_set_exception_ports(mach_task_self(), EXC_MASK_BAD_ACCESS,
					MACH_PORT_NULL, EXCEPTION_DEFAULT,
					THREAD_STATE_NONE);
	(void) mach_port_mod_refs(mach_task_self(), kh_port,
				  MACH_PORT_RIGHT_RECEIVE, -1);
	(void) mach_port_deallocate(mach_task_self(), kh_port);

	kr = vm_allocate(mach_task_self(), &fresh, KH_PAGES * vm_page_size,
			 TRUE);
	if (kr != KERN_SUCCESS) {
		printf("fault_test: [6] vm_allocate of %d pages answered %d — "
		       "WRONG\n", KH_PAGES, kr);
		return 0;
	}
	for (i = 0; i < KH_PAGES; i++) {
		volatile uint64_t *w = (volatile uint64_t *)
				       (fresh + (vm_address_t) i * vm_page_size);

		if (*w == 0)
			zeroed++;
		*w = i + 1;
	}
	(void) vm_deallocate(mach_task_self(), fresh, KH_PAGES * vm_page_size);

	printf("fault_test: [6] and then the kernel zero-filled %u of %d new "
	       "pages for this task%s\n", zeroed, KH_PAGES,
	       zeroed == KH_PAGES ? ": it still reaches its memory"
				  : " — WRONG");
	return ok && zeroed == KH_PAGES;
}

int
main(int argc, char **argv)
{
	int	passed = 0;

	printf("fault_test: started (#467)\n");

	/*
	 * #488: what this task was told it is called, and where that came
	 * from -- which is not the stack.
	 *
	 * A server bootstrap loads gets argv by RPC: crt0 calls
	 * bootstrap_arguments() on the task port, and reads a System V frame
	 * off the entry stack only when that fails, which is the execve'd
	 * case.  Printing it here is the consumer that tests that path: a task
	 * that cannot say its own name is a boot-path failure and not a
	 * failure of this test's own subject.
	 */
	if (argc > 0 && argv != 0 && argv[0] != 0)
		printf("fault_test: argv[0] is \"%s\", argc %d (#488)\n",
		       argv[0], argc);
	else
		printf("fault_test: NO arguments — argc %d, argv %p (#488)\n",
		       argc, (void *) argv);

	passed += arm_one_fault_and_resume();
	passed += arm_three_copyin_not_resident();
	passed += arm_four_copy_that_must_fail();
	passed += arm_two_exception_to_the_task();
	passed += arm_five_single_step();
	passed += arm_six_kernel_half();

	printf("fault_test: %d of %d arms passed%s\n", passed, FT_ARMS,
	       passed == FT_ARMS ? "" : " -- WRONG");

	/*
	 * 🔴 IT ENDS, and the note that used to be here said it must not.
	 *
	 * That note read: "returning would take the only thread out from under
	 * a program whose output the boot log is still the record of".  The
	 * premise was FALSE when it was written -- returning terminated
	 * nothing, because crt0 routes it through pthread_exit(), where a
	 * joinable main thread waited for a joiner it does not have (#513).  So
	 * this loop was guarding against something that could not happen, while
	 * the task it was protecting stayed alive holding its ports and its
	 * address space for the rest of the boot either way.
	 *
	 * ⚠️ It is TRUE now, and returning is still right: printf reaches the
	 * console synchronously, so by this line the log already has every word
	 * this program is the record of.  There is nothing left to be taken out
	 * from under.
	 *
	 * The exception thread is joined in arm two, so this is the last one.
	 */
	return passed == FT_ARMS ? 0 : 1;
}
