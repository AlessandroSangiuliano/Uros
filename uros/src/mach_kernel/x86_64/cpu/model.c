/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 *
 * What the machine-independent kernel asks about this machine as a whole
 * (#453): how much memory it has, what it was booted with, and how to stop
 * it.
 *
 * i386 keeps these in AT386/model_dep.c along with its console, its
 * interrupt tables and its boot-argument parser.  They are separated here
 * because they have nothing to do with each other beyond being the answers a
 * machine gives about itself.
 */

#include <stdint.h>

#include <mach/machine/vm_param.h>
#include <kern/misc_protos.h>

#include <boot/multiboot2.h>
#include <cpu/ipi.h>
#include <cpu/regs.h>		/* #461: cpu_pause while the panic prints */
#include <ddb/cons.h>
#include <ddb/fbcons.h>
#include <ddb/cons_cost.h>	/* #567: one line about the ring, at the halt */
#include <cpu/smp.h>
#include <sync/atomic.h>	/* #461: one stop broadcast, not four */
#include <trap/trap.h>		/* x86_64_backtrace on the panic path */
#include <kern/boot_modules.h>
#include <cpu/reset.h>		/* #373: halt_all_cpus(TRUE) */
#include <boot/bootarg.h>	/* #373: -b */
#include <time/clock_event.h>	/* #1122: whose clock stopped, at the halt */

/*
 * How much physical memory this machine has, in bytes.
 *
 * ⚠️ Usable memory and not the top of it.  mb2_top_of_ram() answers where
 * memory ends, which counts every hole and every region the firmware kept --
 * ACPI tables, the framebuffer, whatever a UEFI machine reserved.  The
 * machine-independent VM subtracts this from what it manages to work out how
 * much it has wired (vm_resident.c: `vm_page_wire_count = atop(mem_size) -
 * vm_page_free_count'), so counting memory that was never ours would make
 * the kernel believe it had wired pages it does not have -- an unsigned
 * subtraction that goes the wrong way, and a wired count near four billion.
 *
 * Set once, at boot, from what the loader reported.  i386 computes the same
 * quantity by subtracting its BIOS hole from the last address.
 */
vm_size_t	mem_size;

void
machine_mem_size_init(void)
{
	mem_size = (vm_size_t) mb2_usable_ram(mb2_info());
}

/*
 * The string the machine was booted with, copied into the caller's buffer.
 *
 * Copied and not returned by pointer because the caller owns the buffer and
 * the interface says so; the command line itself lives in the loader's
 * structure, which nothing here promises to keep.
 */
char *
machine_boot_info(char *buf, vm_size_t buf_len)
{
	const char	*cmdline = machine_boot_cmdline();
	vm_size_t	i;

	if (buf_len == 0)
		return buf;

	for (i = 0; i + 1 < buf_len && cmdline[i] != '\0'; i++)
		buf[i] = cmdline[i];

	buf[i] = '\0';
	return buf;
}

/*
 * Stop this processor, and do not come back.
 *
 * `cli' before `hlt', and the loop around them, are all three necessary and
 * for different reasons: without cli an interrupt wakes the halt and
 * execution continues past it; without the loop a non-maskable interrupt --
 * which cli does not stop -- does the same; and hlt rather than a spin so a
 * halted processor stops drawing power and stops competing for the memory
 * bus with whichever one is still doing something.
 *
 * ⚠️ On the way past, the backtrace -- but only when the machine is dying.
 *
 * kern/debug.c's panic() ends here: with no debugger on this machine (#428)
 * it prints its message and calls halt_cpu(), so this is the last machine-
 * dependent code to run and the last moment the stack still means something.
 * A symbolised call stack is the single most useful thing to have on a
 * machine that is being brought up, and this is where it belongs -- not in a
 * second panic() competing with the real one (#453).
 *
 * panicstr is what distinguishes the two ways in.  An orderly halt -- an
 * operator asking for one, the last processor in halt_all_cpus -- has no
 * backtrace to give: it says the console's final copy (#567) and stops.
 */
static volatile uint64_t halt_broadcast;

/* #373: how many processors have stopped in halt_cpu(), for a restart to wait on. */
static volatile uint32_t cpus_halted;

/* #373: -b after a panic -- one processor restarts the machine, and when. */
static volatile uint64_t panic_reset_claim;
#define	PANIC_RESET_SECONDS	5

static void halt_wait_others(void);

void
halt_cpu(void)
{
	/*
	 * 🔴 THE LAST BYTES GO OUT BEFORE THE PROCESSOR STOPS (#567).
	 *
	 * This is the end of every run on this target -- a panic, a self-test
	 * that halts the machine because the boot WAS the test, an operator's
	 * halt -- and it is the last moment anything can be handed to the
	 * port.  A line that is in the ring and not on the wire when the `hlt'
	 * runs is a line the harness reading this boot will never see, and on
	 * this target the port is the only output there is (#497).
	 *
	 * First, and not after the backtrace: everything printed from here on
	 * -- the backtrace included -- then reaches the port in this thread,
	 * which is the only thread there will be.
	 */
	cons_async_set(0);
	fbcons_flush();		/* #568: and out of the write-combining buffers */

	if (panicstr != (const char *) 0) {
		uint64_t spins;

		/*
		 * Let the processor that got there first finish saying what
		 * happened (#461).
		 *
		 * Every processor but one arrives here through panic()'s
		 * `somebody else is already panicking' arm, and arrives at once
		 * -- the first boot with the application processors scheduling
		 * had three of them fail identically in the same microsecond.
		 * Their backtraces are worth having, and printed during the
		 * message they destroy it: the run that produced them had not
		 * one legible line of the panic itself.
		 *
		 * panicwait is what panic() raises around the message.  Bounded,
		 * because a processor that dies mid-message must not silence the
		 * rest: after the wait the report is made anyway.
		 *
		 * #599: and BEFORE the stop below, which is an interrupt no spl
		 * masks (class 15).  A second panicker that sent it first took
		 * the panicking processor out of its own message as soon as its
		 * first printf let go of printf_lock, whose hold is the only
		 * thing masking interrupts there: "panic" went out without
		 * "(cpu N): ...", the string the harness knows a panic by (found
		 * in review).
		 */
		for (spins = 0; spins < CPU_SPIN_BUDGET && panicwait; spins++)
			cpu_pause();

		/*
		 * #599: and no interrupt after it -- this processor never
		 * returns from here.  Every processor that has waited races
		 * for the stop below, and the ones that lose it go on to the
		 * backtrace lock with interrupts open: the winner's stop,
		 * arriving late, entered halt_cpu() a second time inside the
		 * backtrace lock's hold, and the nested call spent its whole
		 * bound on the lock its own outer frame held, with every other
		 * processor waiting behind it (found in review).  Not before
		 * the wait: a processor waiting there still answers the
		 * others' requests.  The nesting count keeps it masked, since
		 * it restores the flag it found (percpu_intr_enable).
		 */
		interrupts_disable();

		/*
		 * Stop the rest of the machine, once, from whoever gets here
		 * first (#461).
		 *
		 * ⚠️ NEW, AND NEW BECAUSE THE PROCESSORS ARE.  panic() ends in
		 * halt_cpu(), which stops THIS processor -- and until #461 the
		 * others were parked in a halt loop of their own, so there was
		 * nothing else running to stop.  Now they are scheduling: the
		 * first four-processor boot with them in the scheduler ended
		 * with the boot processor panicking at bootstrap_create (#422)
		 * and three processors carrying on, running the idle threads of
		 * a kernel that had declared itself broken.
		 *
		 * The guard is what keeps this from being a broadcast storm: a
		 * processor arriving here through the stop interrupt must not
		 * send another.
		 */
		if (atomic_cmpxchg64(&halt_broadcast, 0, 1) == 0)
			ipi_halt_others();
		cons_port_close_latch();	/* #599: under the port's lock */

		/*
		 * The console's final copy (#567), inside the backtrace lock's
		 * hold: after the message, for the reason above, and not
		 * through the backtraces of the processors the stop reaches,
		 * which arrive here at once (found in review, #599).  Said
		 * once, by whichever processor takes the lock first; the ring
		 * is off by then, so it goes out as it is printed.
		 */
		x86_64_backtrace_after((uint64_t)(uintptr_t)
				       __builtin_frame_address(0),
				       cons_ring_report);

		/*
		 * -b: and then the machine restarts (#373), so that a panic on a
		 * machine nobody is watching does not sit there, and what
		 * survives the restart -- the zone Linux reads back -- ends with
		 * it.  Once, by whichever processor gets here first, after the
		 * others' backtraces and a few seconds for a reader of the
		 * screen.  Not with the debugger armed: panic() has gone there
		 * instead, and the operator decides.
		 */
		if (boot_flag('b') &&
		    atomic_cmpxchg64(&panic_reset_claim, 0, 1) == 0) {
			halt_wait_others();
			printf("panic: -b: restarting the machine in %u seconds "
			       "(#373)\n", PANIC_RESET_SECONDS);
			reset_wait_us(PANIC_RESET_SECONDS * 1000000u);
			reset_machine();
		}
	} else {
		/* The console's final copy (#567); an orderly halt has no
		 * message to wait for. */
		cons_ring_report();
		fbcons_flush();
	}

	atomic_add32(&cpus_halted, 1);	/* #373: see halt_wait_others() */
	for (;;)
		__asm__ volatile("cli; hlt");
}

/*
 * Until every other processor online has stopped in halt_cpu(), or the bound
 * runs out (#373).  A restart written while one of them is still printing --
 * the console's final copy, a panic's backtrace -- cuts its line, in the one
 * record of the boot that survives the restart.  Bounded, because a processor
 * that never takes the stop must not keep the machine from restarting.
 */
static void
halt_wait_others(void)
{
	unsigned	others = smp_online_count() - 1;
	uint64_t	spins;

	for (spins = 0; spins < CPU_SPIN_BUDGET && cpus_halted < others;
	     spins++)
		cpu_pause();
}

static void __attribute__((noreturn))
halt_all_cpus_then_reset(void)
{
	halt_wait_others();
	cons_port_close_latch();
	fbcons_flush();
	reset_machine();
}

/*
 * Stop the machine, or restart it.
 *
 * The restart is #373's: the processors are stopped exactly as for a halt,
 * and then, instead of this one halting too, it waits for them and the
 * machine is reset the way the FADT says, with the fallbacks after it
 * (cpu/reset.c).  Until #373 this panicked rather than halt quietly -- a
 * caller that asked for a reboot and got a halt cannot tell a reboot that
 * failed from the halt it did not ask for.
 */
void
halt_all_cpus(boolean_t reboot)
{
	/*
	 * #1122: whose clock has stopped, for a boot that ends here with a
	 * window of the tick's still open: judged while every processor ticks.
	 */
	clock_event_missing_so_far("clock_event: at the halt, ", 0);

	/*
	 * Before the others are stopped (#567): a processor that is stopped
	 * while the console still buffers is a processor that will not come
	 * back to drain it, and this one ends in halt_cpu() which disarms the
	 * ring anyway -- doing it here means the bytes leave while there is
	 * still a whole machine to do it with.
	 */
	cons_async_set(0);

	/*
	 * 🔴 AND FROM THE STOP ON, THIS THREAD KEEPS THIS PROCESSOR (#1025).
	 *
	 * The stop takes the others away without telling the scheduler: a
	 * processor stopped in its idle loop stays on the set's idle queue, and
	 * thread_setrun() hands a runnable thread to the first processor there,
	 * as its next_thread.  A thread that called this -- the restart of -b
	 * (cpu/reset.c), host_reboot()'s caller -- and was preempted after the
	 * stop went back through thread_setrun() to a stopped processor, and
	 * the machine was never restarted.  Each processor's softclock is bound
	 * to it and runs above such a thread, so a callout of this processor's
	 * that falls due in the window takes the processor from it.  Entry 52
	 * lost its restart in 2 of 16 boots at four processors under KVM in the
	 * merge test of #1025's union (run 49146535868): "restarting the
	 * machine", processors 1 to 3 stopped together, processor 0 idle for
	 * fourteen minutes, and the restarting thread on neither run queue.
	 *
	 * Interrupts off, as halt_cpu() turns them off before its own stop: a
	 * thread leaves its processor only at a trap's return (trap_take_ast()),
	 * and no handler then runs here that could spin on a lock a stopped
	 * processor holds.  What follows -- the wait for the others, the latch,
	 * the reset -- runs with them off on a panic's way down already.
	 */
	interrupts_disable();

	/*
	 * The others first, then this one: stopping this processor first would
	 * leave the rest running with nobody to stop them.
	 *
	 * ⚠️ NOT over the general call-others IPI, which is what stood here and
	 * was wrong (#461).  The argument was that halting is a function and
	 * the machine already has "run this function", so a dedicated vector
	 * would be a second path for no gain.  What that missed is what
	 * ipi_call_others() is: it refuses to run with interrupts off, it takes
	 * a lock, and it waits for every target to ACKNOWLEDGE -- which a
	 * processor that halts inside the handler can never do.  So it would
	 * have spun its whole budget and then panicked about a processor that
	 * never answered, from inside a shutdown.
	 *
	 * Never noticed because nothing has ever called this.  Produced, and
	 * consumed by nobody.
	 */
	ipi_halt_others();
	if (reboot)
		halt_all_cpus_then_reset();
	cons_port_close_latch();	/* #599: under the port's lock */
	halt_cpu();
}

/*
 * Debugger() is not here any more (#428).
 *
 * It lives in x86_64/ddb/ddb.c, because what it now does is the debugger's
 * business: it raises a breakpoint so that the entry stubs build a REAL trap
 * frame, rather than handing the debugger a frame describing itself.  This
 * file used to answer it with a panic saying there was no debugger, which was
 * true when it was written.
 */
/*
 * A character to the console (#453).
 *
 * The machine-independent printf() reaches the console through this one name,
 * so it is the whole of what kern/printf.c needs from a machine: everything
 * above it -- format parsing, the log buffer, the %-conversions -- is shared,
 * and everything below is x86_64/ddb/cons.c, which knows the serial port --
 * and only that.  ⚠️ This claimed a framebuffer as well, and this target has
 * none; the line above said "the screen" for the same reason (#497).
 *
 * ⚠️ A thin forwarder and not a rename.  cons_putc() is this target's own
 * interface and is called directly by early boot, before there is a kernel
 * to have a printf() in; keeping the two names distinct is what lets the
 * early path go on working when the machine-independent one is torn out or
 * replaced.
 */
void
cnputc(char c)
{
	cons_putc(c);
}

/*
 * And the two that go with it once the wire is written outside the caller's
 * critical section (#567).  Thin forwarders for the same reason as cnputc:
 * cons_async_set() and cons_flush() are this target's own interface and are
 * called directly by code that runs before there is a kernel to have a printf()
 * in.
 */
void
cnasync(boolean_t on)
{
	cons_async_set(on ? 1 : 0);
}

void
cnflush(void)
{
	cons_flush();
}

/*
 * A character from the console, or -1 if there is none waiting.
 *
 * kern/printf.c uses it for the "more" prompt -- the pause a long listing
 * offers so an operator can read a screen before the next one arrives.
 * Nothing else in the kernel reads the console.
 */
int
cngetc(void)
{
	return cons_getc();
}

/*
 * Which processor keeps time (#453).
 *
 * The machine-independent tree reads it to decide who owns the clock and who
 * answers the "master" questions.  Zero because that is the processor the
 * firmware started, and because x86_64/cpu/smp.c numbers the others from its
 * APIC id upwards -- so the boot processor is index zero by construction
 * rather than by convention.
 *
 * ⚠️ It is a variable and not a constant because the interface says so: a
 * machine may in principle hand the clock to another processor.  This one
 * does not, and if it ever does -- for a core that is not parked, say -- the
 * assignment lives here rather than in whoever wanted it moved.
 */
int	master_cpu = 0;

/*
 * Whether the debugger is running.
 *
 * Read by kern/printf.c, which routes its output differently while a debugger
 * has the console, and by anything that must not block when the machine is
 * stopped.  Always false until #428 makes DDB reachable here; it is defined
 * rather than assumed absent because every reader tests it and a missing
 * symbol would not link.
 */
int	db_active = 0;
