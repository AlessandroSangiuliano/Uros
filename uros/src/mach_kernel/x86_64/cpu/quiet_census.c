/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 *
 * What the machine looks like once it has stopped doing anything (#476).
 *
 * #476 is a boot that goes quiet: two tasks are created and resumed, and one
 * of them sometimes never runs.  The serial log says nothing about it, because
 * a thread that never runs prints nothing -- so the state has to be read out
 * of the kernel rather than waited for.
 *
 * 🔥 IT CANNOT BE READ WITH GDB, and that is measured rather than assumed.
 * With the stub attached the failure stopped appearing: eleven runs and none,
 * against three in nine without it.  If the true rate were the one measured
 * without it, eleven clean runs would happen about one time in a hundred.  The
 * instrument was closing the window it was there to look through.
 *
 * ⚠️ Which is why this prints and does not stop anything.  No breakpoint, no
 * halted processor, no gdb: a census taken from the idle loop, in thread
 * context with interrupts on, on a processor that by definition has nothing
 * else to do.  <x86_64/cpu/idle.c> already establishes that this is the right
 * place -- clock_event_drain_reports() is there for the same reason, and says
 * so.
 *
 * Once, and only after a long stretch of quiet.  A census printed while the
 * boot is still working would be a picture of a system mid-stride, which is
 * the one thing it must not be mistaken for.
 */

#include <ddb/ksym.h>
#include <mach/kern_return.h>
#include <kern/thread.h>
#include <kern/task.h>
#include <kern/processor.h>
#include <kern/cpu_number.h>
#include <kern/cpu_data.h>	/* #558: who is on each processor */
#include <kern/sched_prim.h>	/* #615: sched_bound_displaced */
#include <mach/machine.h>	/* machine_slot[] */
#include <kern/misc_protos.h>
#include <kern/lock.h>
#include <mach/vm_param.h>	/* VM_MIN_KERNEL_ADDRESS (#657) */
#include <kern/mutex_track.h>
#include <kern/zalloc.h>	/* #749: the threads' zone, its lock and count */
#include <vm/vm_page.h>
#include <vm/vm_object.h>
#include <pmap/pmap.h>
#include <thread/context.h>
#include <sync/mutex_trace.h>
#include <sync/mutex.h>		/* #753: MUTEX_OF_EVENT() */
#include <sync/atomic.h>	/* #1066: atomic_load64(), one load */
#include <boot/bootarg.h>	/* #373: -b */
#include <uros_development.h>	/* #1067: census=1 in a release kernel */
#include <stack_usage.h>	/* #1078: the deepest kernel stack */
#include <cpu/reset.h>		/* #595: reset_census_over() */
#include <cpu/quiet_census.h>
#include <cpu/percpu.h>	/* #599: returns to ring 3, all processors */
#include <ddb/cons_cost.h>	/* #567: the console's counts, with each report */
#include <power_save.h>		/* #738: machine_idle_wake_counts() */
#include <trap/trap.h>		/* #857: a line's deferrals */
#include <time/clock_event.h>	/* #1061: the timer interrupts lost */
#include <time/backstop.h>	/* #1061: and the backstop */
#include <time/tsc.h>		/* #805: rdtsc(), tsc_hz() */
#include <time/line.h>		/* #1161: a line built without the set's lock */

/*
 * How long "quiet" is: QUIET_CENSUS_SECS in which the boot processor had
 * nothing to run (#805), added up at the passes of its idle loop.
 *
 * 🔴 IT WAS THE PASSES ALONE, AND THEY ARE NOT A CLOCK.  They were taken to
 * come at the tick's rate, and a pass is a wake: every cross-call to an idle
 * processor is one, so a thread that freed memory a page at a time, a
 * cross-call each, made five hundred of them in a fraction of a second, and
 * under -b the census stopped omen in the middle of it, six boots of six
 * (#804).  Nor are the tick's own one each: they are two, a poll and a wait
 * (#738), and the five seconds five hundred stood for were two and a half.
 *
 * So it is time, and the time is what that processor's idle thread is charged,
 * by the TSC, at every switch (#788): from its first pass to the end of its last
 * wait, and nothing of what any other thread ran.  ⚠️ Adding it up here, from
 * one pass to the next, loses the wait that a wakeup ends, since no pass comes
 * after it: beside a kernel thread that asked again for ever, a mutex_pause()
 * at a time, five seconds took fifty-one to add up.
 *
 * ⚠️ And no pass stands for more than QUIET_STEP_SECS, for a clock can jump:
 * a virtual machine stopped by hand and let go on finds its TSC that much
 * further on at its next pass, and one pass is no stretch of quiet.  Until
 * #1026 five hundred passes were asked for beside the time against that, which
 * the tick made in two and a half seconds; a processor with nothing to run has
 * none, and passes a few times a second, for its callouts and the backstop.
 * Where the TSC has no rate every processor keeps its tick, and a pass stands
 * for QUIET_PASS_US, so that five hundred of them are the time, as they were.
 *
 * ⚠️ Both begin again at work (quiet_worked()).  Without that this would
 * eventually fire on a healthy system that simply had a slow patch, and a
 * census of a system that is about to carry on is a false report.
 */
/*
 * ⚠️ Counted on the BOOT PROCESSOR ONLY, and that is a correction rather than
 * a simplification.
 *
 * The first version counted every processor's passes and guarded the report
 * with a plain `if (said) return; said = 1;'.  Four processors went through
 * that guard before any of them had written it: the census printed forty-one
 * times, and the lines interleaved into each other and into bootstrap's --
 * `state=0x4bootstrap: 2 boot modules'.  A race, inside the instrument built
 * to look for a race, found by the run that was only meant to prove the thing
 * could print at all.
 *
 * One processor removes both faults at once and needs no atomic: there is no
 * second writer to lose to.
 */
#define	QUIET_STEP_SECS	2		/* the most that a pass stands for */
#define	QUIET_PASS_US	10000		/* and, with no TSC rate, each one */
#define	QUIET_US	(QUIET_CENSUS_SECS * 1000000)

/*
 * The one processor that owns the count.  Since #599 the work that resets it
 * is looked for on every processor -- by this processor, in its own pass --
 * so there is still one writer.
 *
 * 🔥 The version before this counted here and let every processor reset, and
 * it reported nothing at all -- not even the line it printed about itself.
 * With four processors leaving idle on every tick the count could never
 * reach its threshold, and the symptom was silence.  Which is the shape every
 * defect in this instrument has had: an absence, indistinguishable from
 * "the thing being looked for did not happen".
 */
#define	QUIET_CPU	0

/* #558: no string.h here, and one comparison does not justify pulling it in. */
static int census_streq(const char *a, const char *b)
{
	while (*a && *a == *b) { a++; b++; }
	return *a == *b;
}

static unsigned long	quiet_passes;
static uint64_t		quiet_us;	/* idle since the last work (#1026) */
static uint64_t		quiet_idle;	/* the idle time at the last pass */
static unsigned long	quiet_all_passes;		/* #599: never reset */
static uint64_t		quiet_all_us;			/* nor this */
static uint64_t		quiet_next_report = QUIET_US / 5;

/* #849: the periodic report's next piece, or as many when none is under way. */
#define	QUIET_REPORT_PIECES	11

static unsigned int	quiet_report_piece = QUIET_REPORT_PIECES;
static unsigned long	quiet_resets;
static uint64_t		quiet_peak_us;
static int		quiet_said;
static unsigned int	quiet_lock_busy;	/* #657: passes put off */

/*
 * #476, #599: what counts as work.  It used to be the idle loop handing
 * processor 0 a thread, any thread -- and the kernel's own periodic threads,
 * the TSC watchdog every second and the IOMMU fault reporter every 100 ms,
 * wake it whatever the machine is doing (through the softclock thread, as
 * every timed wakeup does).  The count never reached its threshold: the boot
 * that stopped with every thread waiting (599-caccia2-2) printed no census in
 * 90 s of quiet, and only gdb named the lost wakeup.  Registering those two
 * threads as exempt did not help, for the softclock reason (found in review).
 *
 * So the question is asked of ring 3, on every processor: a return to user
 * mode since the last pass (percpu's user_returns, counted at the exits to
 * ring 3 -- trap_common's, thread_user_frame_return and SYSRET's; not the NMI/#DB
 * path's, which a user loop's tick makes up for).  A user loop that never
 * calls the kernel returns at every tick that interrupts it; a user thread
 * stuck in the kernel, spinning or asleep, does not.
 *
 * ⚠️ WHAT IT CANNOT SEE: a stop that leaves any user thread returning to
 * ring 3.  The measure is summed over every processor, so a poller keeps it
 * far below the threshold -- char_server's klog forwarder, which polls every
 * 10 ms once uart.so holds COM1 on x86-64, is one (found in review): after
 * each of its returns the time starts again, so the peak that the census
 * reports under it is some ten milliseconds.  The census names a machine on
 * which ring 3 has gone quiet everywhere, which is the shape of 599-caccia2-2;
 * a stop of some tasks while others poll needs a different instrument -- a
 * wait that outlives a bound -- and is not this.  A first version
 * asked whether a user task's thread was given a processor or was on one
 * now, which a thread spinning in the kernel on another processor answered
 * for ever, and which followed another processor's thread with nothing
 * keeping it alive (found in review).  Kernel threads are not work here.
 */
static uint64_t	quiet_returns;

/*
 * 🔴 BUT FOR ONE, WHILE THERE IS NO RING 3 YET (#805): the thread that starts
 * the kernel.  It makes the kernel's own checks, and they wait on purpose with
 * every processor idle -- callout_test a second, twice, for a timer's lost
 * interrupt (#1061), the check of the memory firmware reserves a fifth of a
 * second three times a device (#610), idle_wake_test ten seconds a tick at a
 * time (#738).  Nothing reset the count between them, and their sum was quiet
 * enough: under -I -b omen restarted in callout_test, before bootstrap, and
 * its log ended with "the boot is over" and nothing WRONG.  Holding the census
 * in each (quiet_census_hold(), #1024) is for each new check to remember, and
 * two did not.
 *
 * So while the checks run, that thread's having run since the last pass is
 * work: every switch to it changes the time it is charged (#788), however
 * short its turn.  One that waits for what never comes runs no more, and is
 * named after the same quiet as any stop -- which is what -S's boot shows.
 * machine_processors_ready() gives the thread, and takes it back before
 * bootstrap; it lives as long as the machine, as the pageout daemon.
 */
static thread_t	quiet_startup = THREAD_NULL;
static int64_t	quiet_startup_ran;

/*
 * 🔴 AND THE COUNTS ARE SAID ONCE BEFORE RING 3 HAS THE PROCESSORS (#1115).
 *
 * The first report comes when cpu 0 has been idle for a second in all.  The
 * kernel's own checks leave it that long, idle_tick_test by itself more, but
 * not under -H: every processor keeps its tick there, that test has nothing to
 * ask, and they leave a quarter of a second.  Then, on one processor, comes a
 * program that need never sleep -- boot_probe calls the kernel for ever -- and
 * cpu 0 is idle no more: in a quarter of an hour nobody said what the census
 * had counted.
 *
 * So the thread that made the checks sleeps, before it goes on, until the first
 * report has been said to its last line.  Its sleeping is what leaves cpu 0
 * idle.
 */
#if	UROS_DEVELOPMENT
#define	QUIET_FIRST_NAPS	2000

static int	quiet_reported;

static void
quiet_first_report(void)
{
	int	naps;

	for (naps = 0; naps < QUIET_FIRST_NAPS; naps++) {
		if (__atomic_load_n(&quiet_reported, __ATOMIC_ACQUIRE) ||
		    __atomic_load_n(&quiet_said, __ATOMIC_RELAXED))
			return;
		mutex_pause();
	}
	printf("startup: WRONG — in %d sleeps of 1 ms before ring 3, cpu 0's "
	       "idle loop has not said the quiet census's first report "
	       "(#1115)\n", QUIET_FIRST_NAPS);
}
#else
#define	quiet_first_report()	((void) 0)
#endif

/*
 * 🔴 AND A CENSUS THAT SPOKE BEFORE CHECKS THAT CAME TO THEIR END WAS WRONG.
 * It is said, because nothing else says it: without -b the boot goes on, the
 * census's lines are ones the harness passes over, and in 80 boots of #610's
 * ablations it had spoken, which it does once, before anything could stop.
 */
void
quiet_census_startup(thread_t startup)
{
	if (startup == THREAD_NULL)
		quiet_first_report();		/* #1115 */
	__atomic_store_n(&quiet_startup, startup, __ATOMIC_RELEASE);
	if (startup == THREAD_NULL &&
	    __atomic_load_n(&quiet_said, __ATOMIC_RELAXED))
		printf("startup: WRONG — the quiet census took the kernel's own "
		       "checks for a machine that had stopped, and they came to "
		       "their end: one of them slept %llu s or more at a stretch "
		       "and did not hold it (#805)\n", QUIET_CENSUS_SECS);
}

/* Whether anything worked since this was last asked. */
static int
quiet_worked(void)
{
	thread_t	startup = __atomic_load_n(&quiet_startup,
						  __ATOMIC_ACQUIRE);
	uint64_t	returns = percpu_user_returns();
	int64_t		ran = startup == THREAD_NULL ? quiet_startup_ran :
			      __atomic_load_n(&startup->cpu_time,
					      __ATOMIC_RELAXED);
	int		worked = returns != quiet_returns ||
				 ran != quiet_startup_ran;

	quiet_returns = returns;
	quiet_startup_ran = ran;
	return worked;
}

static void
quiet_work(void)
{
	if (quiet_us > quiet_peak_us)
		quiet_peak_us = quiet_us;
	quiet_resets++;
	quiet_passes = 0;
	quiet_us = 0;
}

/*
 * What this pass adds to the quiet, in microseconds: how long this processor
 * has had nothing to run since the last one -- what its idle thread, which runs
 * this, has been charged meanwhile (#788) -- QUIET_STEP_SECS at most.
 */
static uint64_t
quiet_step(void)
{
	uint64_t	idle, step, rate = tsc_hz();

	if (rate == 0)
		return QUIET_PASS_US;
	idle = (uint64_t) (current_thread()->cpu_time + (int64_t) rdtsc());
	step = idle - quiet_idle;
	quiet_idle = idle;
	if (step > QUIET_STEP_SECS * rate)
		step = QUIET_STEP_SECS * rate;
	return step / (rate / 1000000);
}

/* #805: for census_test: the passes so far, and whether the census has spoken. */
int
quiet_census_said(unsigned long *passes)
{
	*passes = __atomic_load_n(&quiet_all_passes, __ATOMIC_RELAXED);
	return __atomic_load_n(&quiet_said, __ATOMIC_RELAXED);
}

/*
 * #1024: a wait the kernel makes on purpose, with every processor idle and no
 * ring 3 yet -- the time baseline's idle window, ten seconds on the metal --
 * is not a machine that has stopped.  Under -b the census that fired in it
 * restarted omen before bootstrap had run.  So such a wait holds the census:
 * while held it counts no pass, and once released it counts from zero, as
 * after work.  A count, for waits that might nest; cpu 0 reads it in its pass.
 *
 * For ONE wait longer than the census's quiet: its thread does not run while
 * it lasts.  Shorter ones, however many, are work already (quiet_worked()).
 */
static volatile int	quiet_held;

void
quiet_census_hold(void)
{
	__atomic_add_fetch(&quiet_held, 1, __ATOMIC_SEQ_CST);
}

void
quiet_census_release(void)
{
	__atomic_sub_fetch(&quiet_held, 1, __ATOMIC_SEQ_CST);
}

/*
 * #615: a census line built here and printed with ONE printf(), which
 * printf_lock delivers whole.  The thread lines, the stack lines and the
 * per-processor lines were each a dozen printf() calls, and another
 * processor's line could land after any of them -- in three boots of one
 * series it landed after the first: "state=0x1clock_event: cpu 1 -- 10
 * ticks took ...", failed by the harness as GARBLED.  What does not fit is
 * cut, and the cut is said.
 *
 * 🔴 ONE BUFFER, BECAUSE ONE LOCK (#1161).  Every line built here is built
 * under the processor set's lock: census_threads() and what it calls, for the
 * census of cpu 0's idle pass and for quiet_census_walk(), which -c runs on
 * whatever processor census_test's thread is on (#657).  This said that only
 * cpu 0 runs the census, so one static line serves -- and the periodic report,
 * which cpu 0 prints without that lock, built its I/O APIC (#857) and
 * lost-timer (#1061) lines here too.  In 2 of the 16 boots of entry 35 under
 * TCG at four processors the walk's line of a thread and the lost-timer line
 * came out mixed byte by byte, 288 and 262 bytes, and the harness failed them
 * as TOO LONG.  A line built without the processor set's lock is built in a
 * struct line of its own, on its builder's stack (time/line.h).
 */
static char	census_line[1024];
static unsigned	census_len;
static int	census_cut;

static void
census_putc(char c)
{
	if (census_len < sizeof(census_line) - 1)
		census_line[census_len++] = c;
	else
		census_cut = 1;
}

static void
census_add(const char *fmt, ...)
{
	va_list	ap;

	va_start(ap, fmt);
	_doprnt(fmt, &ap, census_putc, 16);
	va_end(ap);
}

static void
census_said(void)
{
	census_line[census_len] = '\0';
	printf("%s%s\n", census_line, census_cut ? " [cut]" : "");
	census_len = 0;
	census_cut = 0;
}

/*
 * The states, spelled out.
 *
 * ⚠️ Names and not the hex, because the hex is what the log already could not
 * explain.  A reader looking at #476 wants to know whether the thread that
 * never ran is asleep, suspended or runnable-and-unchosen -- those are three
 * different defects in three different pieces of code, and the number is the
 * same shape for all of them.
 */
static void
census_state(int state)
{
	if (state & TH_WAIT)
		census_add(" WAIT");
	if (state & TH_SUSP)
		census_add(" SUSP");
	if (state & TH_RUN)
		census_add(" RUN");
	if (state & TH_UNINT)
		census_add(" UNINT");
	if (state & TH_IDLE)
		census_add(" IDLE");
	if (state == 0)
		census_add(" (none)");
}

/*
 * #558: the stack of a thread that is asleep, walked from its switch frame.
 *
 * The two halves below name a cycle, and the cycle does not fit the code: a
 * thread asleep at vm_fault.c:685 is reported as the holder of the very
 * object lock that line releases before it blocks -- in three boots of
 * three.  Either the holder record is stale, which the lock word printed
 * beside it answers, or something further up this thread's stack still holds
 * the lock, and only the stack can say what.
 *
 * The debugger's `T' reads the same frame through the same CTX_ indices.
 *
 * Every read stays inside the thread's own kernel stack, which is wired, and
 * stays so while the thread is locked: each frame used to be asked of the
 * kernel pmap first, as x86_64_backtrace() does.  ⚠️ The machine has been
 * idle that long when this runs, but another processor can still wake
 * a sleeper during the walk.  That gives a wrong chain, never a fault -- so a
 * chain is evidence when it agrees with the from= on the line above it.
 *
 * 🔴 The pmap's answer did not hold (#1078): swapin_thread(), on another
 * processor, maps each page of a stack anew, and for a moment it is not mapped.
 * A read then faults, in the idle thread, which must not wait for the page
 * (thread_stack_lock_try()).  So the addresses are copied with the thread
 * locked, and looked up after.
 */
#define	CENSUS_STACK_MAX	16

/*
 * 🔴 WHETHER A POINTER OUT OF A THREAD CAN BE FOLLOWED AT ALL (#657).
 *
 * The census holds the processor set's lock while it walks, which keeps every
 * thread on the list from being freed.  It does not keep what a thread points
 * to: a mutex or a page a sleeper names can go once the sleep ends.  So every
 * pointer the census follows out of a thread is asked first whether it is a
 * kernel address with a page behind it, as the stack walk below asks of each
 * frame.
 * What that answers is "no fault"; whether the bytes are still the object's
 * it cannot answer, and a line read through a stale pointer is a wrong line,
 * which the census already says of its stacks.
 */
static unsigned int	census_unreadable;	/* pointers skipped, since boot */

static boolean_t
census_readable(const void *p, size_t len)
{
	pmap_t		kernel = pmap_kernel();
	vm_offset_t	a = (vm_offset_t) p;

	if (a >= VM_MIN_KERNEL_ADDRESS && a + len >= a &&
	    pmap_extract(kernel, a) != 0 && pmap_extract(kernel, a + len - 1) != 0)
		return TRUE;
	census_unreadable++;
	return FALSE;
}

/*
 * 🔴 AND THE POINTER IT ASKED ABOUT IS THE ONE IT FOLLOWS (#1066).
 *
 * The lock keeps the threads on the list; it does not stop them.  They run on
 * the other processors, are woken and wake others while the census reads
 * them, so a field read once to be asked about and read again to be followed
 * can be two values.  The mutex block below asked census_readable() about
 * MUTEX_OF_EVENT(th->wait_event) and then read th->wait_event again: a wakeup
 * on another processor in between had written WAKING_EVENT, ~0, and the census
 * read a mutex at ~0 - 1 and faulted, processor 0 halted (run 46988552595,
 * entry 49 under TCG at four processors, the boot still at work).
 *
 * So a pointer the census follows out of a thread, a page or an
 * object is loaded once, into a local, and that local is both asked about
 * and followed.  The load goes through atomic_load64(): a plain load is one
 * read to the processor, and the volatile is what keeps the compiler from
 * reading the field again where the source reads the local.
 */
_Static_assert(sizeof (void *) == sizeof (uint64_t),
	       "CENSUS_LOAD() loads a pointer as one 64-bit word");
#define	CENSUS_LOAD(field)						\
	((__typeof__(field)) (uintptr_t)				\
	 atomic_load64((const volatile uint64_t *) &(field)))

static void
census_stack(thread_t th)
{
	uint64_t	 ret[CENSUS_STACK_MAX];
	uint64_t	 low, high, sp, rbp;
	unsigned	 depth, frames = 0;
	boolean_t	 inside, ran = FALSE;
	spl_t		 s;

	if ((th->state & TH_RUN) != 0 || th->kernel_stack == 0)
		return;

	s = splsched();
	if (!thread_stack_lock_try(th)) {
		splx(s);
		printf("quiet_census:     stack th=%p: swapped out, or its "
		       "thread is locked, not walked\n", th);
		return;
	}
	low = (uint64_t) th->kernel_stack;
	high = low + KERNEL_STACK_SIZE;
	sp = th->mact.xxx_pcb.ctx.rsp;
	inside = sp >= low && sp + (CTX_RETURN + 1) * 8 <= high;
	if (inside && !context_never_ran(&th->mact.xxx_pcb.ctx)) {
		ran = TRUE;
		rbp = ((const uint64_t *) sp)[CTX_RBP];
		while (frames < CENSUS_STACK_MAX && (rbp & 7) == 0 &&
		       rbp >= low && rbp + 16 <= high) {
			const uint64_t *frame = (const uint64_t *) rbp;

			if (frame[1] == 0)
				break;
			ret[frames++] = frame[1];
			if (frame[0] <= rbp)
				break;
			rbp = frame[0];
		}
	}
	thread_unlock(th);
	splx(s);

	if (!inside) {
		printf("quiet_census:     stack th=%p: its saved sp %p is not "
		       "inside its own stack, not walked\n", th, (void *) sp);
		return;
	}
	if (!ran)
		return;			/* no frames, and nothing it holds */

	census_add("quiet_census:     stack th=%p:", th);
	for (depth = 0; depth < frames; depth++) {
		uint64_t	off = 0;
		const char     *nm;

		/* the lookup on its own line: see report_symbol() in trap.c */
		nm = ksym_lookup_call(ret[depth], &off);
		if (nm != 0)
			census_add(" %s+0x%lx", nm, (unsigned long) off);
		else
			census_add(" %p", (void *) ret[depth]);
	}
	census_said();
}

/*
 * A mutex a caller of quiet_census_walk() holds, and how many sleepers on it
 * the walk followed into it and found it held by that caller (#1066).  -c
 * keeps sleepers on one so that the mutex block below is taken on every such
 * boot and seen to name the holder, where otherwise a boot's census followed
 * a mutex only when a wedge left a sleeper on one.  Written and read under the
 * processor set's lock, by the walk's caller and the walk.
 */
static const mutex_t	*census_watch;
static unsigned int	 census_watched;

/*
 * The census's walk: every thread of the processor set, a line each, then who
 * is on each processor.  Answers how many threads it listed.
 *
 * 🔴 The caller holds the processor set's lock (#657): it is what keeps every
 * thread on the list from being freed under the walk.  quiet_census_pass()
 * tries it from the idle thread; quiet_census_walk() waits for it, and -c
 * walks through it while other processors end threads.
 *
 * #849: with `next' it lists the first thread that it has not listed yet, and
 * answers 1, or 0 when it has listed them all.  The idle loop's census asks for
 * one a pass and lets the lock go: it held it while it printed them all, two
 * seconds on a wire for a hundred and thirty threads.  A thread's line is what
 * it was when it was said, as it was then too, since the lock keeps the list
 * and stops nobody.
 */
static void census_processor(int i);

static int
census_threads(int next)
{
	thread_t	th;
	int		n = 0, i;

	/*
	 * ⚠️ The NAME as well as the pointer (#425).
	 *
	 * This report used to give `task=0xffffc000004d83a0' and nothing else,
	 * and struct task had no name field -- it has had one since #963, which
	 * only a task given a name fills -- so a wedge log listed five live
	 * user tasks that could not be told apart, and the debugger was no help
	 * because list_tasks() prints the same bare pointer.  Twice in one
	 * afternoon the question "which program is stuck?" had to be answered by
	 * guessing from who had failed to report.
	 *
	 * thread->name is filled by libmach's crt0 from argv[0] before main()
	 * runs, so every task carries its own program name on its first thread
	 * from its first instruction -- no new kernel field and no new RPC.
	 * ⚠️ Sixteen bytes: the bundle's names all fit, but a long server name
	 * (block_device_server, virtual_terminal_server) arrives truncated.
	 */
	queue_iterate(&default_pset.threads, th, thread_t, pset_threads) {
		int		walk = 0;
		pcb_t		pcb;
		event_t		ev;

		if (next && th->census_listed)
			continue;
		census_add("quiet_census:   th=%p state=%#x", th, th->state);
		census_state(th->state);
		/*
		 * #561: does this thread's vector state travel with it?  A
		 * count of exemptions says how many were granted; this says to
		 * WHOM, which is the question when the count and the effect
		 * disagree.
		 */
		pcb = CENSUS_LOAD(th->mact.pcb);
		if (pcb != PCB_NULL && census_readable(pcb, sizeof *pcb))
			census_add(" fpu=%d", pcb->ctx.fpu_switch);
		/*
		 * The wait event once, for this line and both blocks below that
		 * follow it (#1066).  WAKING_EVENT is a thread that
		 * thread_wakeup_prim() has taken off its wait queue and not yet
		 * woken: it names no object, and is said and not followed.
		 */
		ev = CENSUS_LOAD(th->wait_event);
		if (ev == WAKING_EVENT)
			census_add(" wait_event=WAKING_EVENT, being woken");
		else
			census_add(" wait_event=%p", (void *) ev);

		/*
		 * 🔑 A RUNNABLE THREAD ON AN IDLE MACHINE IS TWO DEFECTS, AND
		 * THE STATE ALONE NAMES NEITHER (#558).
		 *
		 * TH_RUN with every processor in its idle thread means either
		 * the thread is on a run queue nobody selects from -- an
		 * accounting defect, the queue's count or its bitmap -- or it
		 * is on NO queue at all, which is a thread lost between a
		 * wakeup that claimed it and a dispatch that never happened.
		 * Those want different fixes, and `runq' separates them in one
		 * field.
		 *
		 * Only for the runnable non-idle threads: the idle threads are
		 * TH_RUN by definition and are never on a queue, so printing it
		 * for them would add a column of noise to every census.
		 */
		if ((th->state & TH_RUN) && !(th->state & TH_IDLE))
			census_add(" runq=%p pri=%d/%d", (void *) th->runq,
			       (int) th->sched_pri, (int) th->priority);

		/*
		 * #558: the name, not the address.
		 *
		 * An address says a thread is asleep on something; the FUNCTION
		 * that put it there says what that something IS -- lock_write
		 * means a lock_t, _mutex_lock a mutex_t, vm_fault_page a page.
		 * The kernel already carries its own symbols for backtraces, so
		 * this costs a lookup and removes a host-side step that has to
		 * be done against the exact image, which #558 spent an hour
		 * discovering is not always still around.
		 */
		void *from = CENSUS_LOAD(th->wait_from);

		if (from != 0) {
			uint64_t    off = 0;
			const char *nm = ksym_lookup_call((uint64_t) from, &off);

			if (nm != 0)
				census_add(" from=%s+0x%lx", nm, (unsigned long) off);
			else
				census_add(" from=%p", from);

			/*
			 * 🔑 And when the sleeper is in vm_fault_page the event
			 * IS a vm_page -- the type is known, so dereferencing it
			 * is sound rather than a guess at an arbitrary address.
			 * A page still `busy' with sleepers on it is the whole
			 * shape of the wedge this was written for.
			 */
			/*
			 * 🔑 #558: when the sleeper is in _mutex_lock the event
			 * names a mutex_t -- MUTEX_OF_EVENT(), since the event
			 * is the mutex's odd &m->locked and not the mutex
			 * (#753) -- and this kernel already records who took
			 * it -- MUTEX_OWNER_TRACK (#383) keeps own_thr
			 * and own_pc, built for exactly this: "a deadlocked
			 * mutex whose own_thr points at a thread the census
			 * also lists tells you the cycle".
			 *
			 * So the two halves join here: this line names the
			 * holder, and the holder's own line, a few above or
			 * below, says what IT is waiting for.
			 */
			/*
			 * 🔑 THE WORD, NOT THE HASH (#558).  kern/sync_sema.c
			 * records it for exactly this: the wait event is a hash
			 * chosen so distinct words rarely collide, which is
			 * right for matching a wake to a waiter and useless for
			 * reading a report -- eight threads on eight hashes say
			 * only that they are eight different words.
			 */
			if (th->futex_uaddr != 0)
				census_add(" futex=%p", (void *) th->futex_uaddr);

			if (nm != 0 && ev != NO_EVENT && ev != WAKING_EVENT &&
			    census_streq(nm, "_mutex_lock") &&
			    census_readable((void *) MUTEX_OF_EVENT(ev),
					    sizeof (mutex_t))) {
				mutex_t	   *mx = MUTEX_OF_EVENT(ev);
				vm_offset_t holder = mx->own_thr;
				uint64_t    poff = 0;
				const char *pn;

				census_add(" [mutex held-by=%p", (void *) holder);
				pn = ksym_lookup_call((uint64_t) mx->own_pc, &poff);
				if (pn != 0)
					census_add(" taken-at=%s+0x%lx", pn,
					       (unsigned long) poff);
				else
					census_add(" taken-at=%p", (void *) mx->own_pc);
				/*
				 * ⚠️ And whether it is held at all.  held-by
				 * is a note written beside the lock word, not
				 * the word: a free word under five sleepers
				 * is a lost wakeup (#476), a held one is a
				 * holder, and the note alone cannot tell them
				 * apart.
				 */
				census_add(" locked=%d]", (int) mx->locked);
				if (mx == census_watch &&
				    holder == (vm_offset_t) current_thread())
					census_watched++;
				walk = 1;
			}

			if (nm != 0 && ev != NO_EVENT && ev != WAKING_EVENT &&
			    census_streq(nm, "vm_fault_page") &&
			    census_readable((void *) ev, sizeof (struct vm_page))) {
				vm_page_t   m = (vm_page_t) ev;
				vm_object_t obj = CENSUS_LOAD(m->object);

#if	MACH_ASSERT
				/*
				 * #558: and WHICH LINE marked it busy.  The
				 * state alone names a symptom; the site names
				 * the defect.  vm_fault.c, which is where
				 * every one of these sites lives.
				 */
				if (m->busy && m->busy_line != 0)
					census_add(" busied-at=vm_fault.c:%u",
					       m->busy_line);
#endif	/* MACH_ASSERT */
				census_add(" [page busy=%d wanted=%d wire=%d"
				       " obj=%p off=0x%lx]",
				       (int) m->busy, (int) m->wanted,
				       (int) m->wire_count, obj,
				       (unsigned long) m->offset);
				/*
				 * The lock of the page's own object, read from
				 * this side too: the sleeper released it at
				 * vm_fault.c:686, so a word held here with
				 * this thread's name on it is the contradiction
				 * the stack below has to explain.
				 */
				if (obj != VM_OBJECT_NULL &&
				    census_readable(obj, sizeof *obj))
					census_add(" [obj-lock locked=%d owner=%p]",
					       (int) obj->Lock.locked,
					       (void *) obj->Lock.own_thr);
				walk = 1;
			}
		}
		/*
		 * 🔑 AND WHERE RING 3 WAS (#558).
		 *
		 * Nine threads asleep in urmach_futex are nine identical kernel
		 * stacks, and the question is which call in the thread library
		 * each of them made -- the same question #425 answered for the
		 * debugger, with the same frame: the one the trap pushed on the
		 * way in, still in this thread's own kernel stack.
		 *
		 * ⚠️ Printed as a bare address on purpose.  The symbols this
		 * kernel carries are its OWN, and naming a user address from
		 * them would produce a confident wrong answer; resolve it
		 * outside, against the program's binary.
		 */
		{
			task_t		   tk = CENSUS_LOAD(th->task);
			struct trap_frame *user = CENSUS_LOAD(th->mact.xxx_pcb.user);

			census_add(" task=%p susp=%d", tk, th->suspend_count);
			if (user != 0 && census_readable(user, sizeof *user))
				census_add(" user-rip=%p", (void *) user->rip);
			/*
			 * 🔑 A HALTED THREAD STILL ON THIS LIST IS ONE NOBODY
			 * FREED, AND ITS COUNT SAYS SO (#660).
			 *
			 * The reaper gives back the thread's own reference, and
			 * the thread leaves the list when the last goes
			 * (thread_reference()): what is left is somebody's.
			 */
			if ((th->state & TH_HALTED) != 0) {
				census_add(" ref=%ld active=%d",
					   th->ref_count, th->active);
				if (tk != TASK_NULL &&
				    census_readable(tk, sizeof *tk))
					census_add(" [task active=%d ref=%d"
						   " threads=%d]",
						   (int) tk->active,
						   tk->ref_count,
						   tk->thread_count);
			}
		}
		if (th->name[0] != '\0')
			census_add(" name=\"%s\"", th->name);
		census_said();
		if (walk)
			census_stack(th);
		n++;
		if (next) {
			th->census_listed = TRUE;
			return n;
		}
	}
	if (next)
		return 0;

	printf("quiet_census: %d threads listed\n", n);
	for (i = 0; i < NCPUS; i++)
		census_processor(i);
	return n;
}

/*
 * 🔥 AND WHO IS ON EACH PROCESSOR, WITHOUT WHICH "IDLE" IS HALF A WORD (#558).
 *
 * The census's count is of cpu 0's idle passes, and since #599 it is reset only
 * by a return to ring 3 on ANY processor -- a thread running or spinning in
 * kernel mode, user task's or kernel's, resets nothing, so either can be the
 * one found RUNNING here.  A thread listed as TH_RUN on no run queue then has
 * two readings that the list cannot tell apart: lost between a wakeup that
 * claimed it and a dispatch that never came, or RUNNING on another processor
 * all along, spinning somewhere.
 *
 * The active thread per processor decides it, and it is the same field the
 * debugger reads to answer "which thread is this".
 */
static void
census_processor(int i)
{
	thread_t	active;

	if (!machine_slot[i].is_cpu || !machine_slot[i].running)
		return;
	active = CENSUS_LOAD(cpu_data[i].active_thread);
	census_add("quiet_census: cpu %d active=%p", i, active);
	if (active != THREAD_NULL && census_readable(active, sizeof *active)) {
		census_add(" state=%#x", active->state);
		census_state(active->state);
		if (active->name[0] != '\0')
			census_add(" name=\"%s\"", active->name);
	}
	census_said();
}

/*
 * The walk for a caller that may sleep: -c (#657).  Answers how many threads it
 * listed; *had is how many the processor set had when the walk began, and
 * *unreadable how many pointers out of them it skipped.  Under the lock the
 * first two are the same number: no thread joins or leaves the list while it
 * is held.  *watched is how many sleepers on `watch', a mutex the caller
 * holds, the walk followed into it and found held by the caller (#1066).
 */
int
quiet_census_walk(int *had, unsigned int *unreadable, const mutex_t *watch,
		  unsigned int *watched)
{
	unsigned int	before;
	int		n;

	pset_lock(&default_pset);
	*had = default_pset.thread_count;
	before = census_unreadable;
	census_watch = watch;
	census_watched = 0;
	n = census_threads(0);
	*watched = census_watched;
	census_watch = 0;
	*unreadable = census_unreadable - before;
	pset_unlock(&default_pset);
	return n;
}

/*
 * 🔴 NO KERNEL STACK OUTLIVES ITS THREAD (#749).
 *
 * Every stack x86-64 takes is a thread's, so the stacks held can never be more
 * than the threads that exist.  On omen at 29bd5e94, before
 * thread_machine_destroy() gave them back, entry 15 ended with 3095 held for
 * 39 threads alive.
 *
 * ⚠️ Set beside the count of the threads' zone, read under the zone's own lock,
 * and not beside the processor set's: the set lets a thread go a moment before
 * it is destroyed, and that moment would read as a stack too many.  A thread is
 * counted by zalloc() before thread_machine_create() takes its stack, and
 * uncounted by zfree() after thread_machine_destroy() gives it back, both under
 * that lock, so while it is held no creation or destruction can put a stack
 * outside the count.  The lock is zalloc.c's, taken here through the struct
 * that holds it (kern/zalloc.h); the threads' zone has no per-processor
 * magazine (#330) to count elements outside it.
 *
 * With each report as the machine goes idle, because the harness ends an
 * ordinary run before the census below is reached.
 */
extern struct zone	*thread_zone;	/* kern/thread.c */

static void
quiet_stacks_so_far(int periodic)
{
	uint64_t	taken, given_back, held;
	int		threads;

	simple_lock(&thread_zone->lock);
	threads = thread_zone->count;
	thread_machine_stack_counts(&taken, &given_back);
	simple_unlock(&thread_zone->lock);
	held = taken - given_back;

	printf_log_only_if(periodic && held <= (uint64_t) threads,
	       "quiet_census: kernel stacks taken %llu, given back %llu, so "
	       "%llu held, by %d threads, %d of them in the default set%s "
	       "(#749)\n",
	       (unsigned long long) taken, (unsigned long long) given_back,
	       (unsigned long long) held, threads, default_pset.thread_count,
	       held > (uint64_t) threads ?
	       " -- WRONG, a kernel stack outlived its thread" :
	       " -- no kernel stack outlived its thread");
}

/*
 * How much of its kernel stack the thread that went deepest has used so far
 * (#1078), of the 16 KiB that each has: nothing guards the memory below, and a
 * stack that is used to its end has gone on into it (#780).  The interrupts
 * that a thread takes in the kernel are in the number, as they are on its
 * stack.  Of development kernels, which mark their stacks (STACK_USAGE).
 *
 * The threads are walked under their processor set's lock, which the idle
 * thread must not sleep for: with a periodic report it is tried, and when it
 * is busy the line says so, and has no number.  The census below holds it.
 * 🔴 And each stack is read with its thread locked and the stack wired, for a
 * page of one that a swapper has faults, and the idle thread must not sleep for
 * that either (thread_stack_lock_try()): the line says how many it did not
 * read.  With each report as the machine goes idle, for the reason
 * quiet_stacks_so_far() gives.  FALSE, and nothing said, when this processor
 * was given a thread to run meanwhile: to be asked again (#849).
 */
#if	STACK_USAGE
static boolean_t
quiet_deepest_stack_so_far(int periodic)
{
	vm_size_t	used, user;
	unsigned int	stacks, unread;

	if (periodic && !pset_lock_try(&default_pset)) {
		printf_log_only("quiet_census: the deepest kernel stack so far: "
		       "not looked for, the processor set's lock was busy "
		       "(#1078)\n");
		return TRUE;
	}
	used = stack_deepest(&default_pset, &user, &stacks, &unread,
			     machine_idle_wanted);
	if (periodic)
		pset_unlock(&default_pset);
	if (stacks == 0)
		return FALSE;

	printf_log_only_if(periodic && used <= stack_max_use,
	       "quiet_census: the deepest kernel stack so far: %lu bytes of %u, "
	       "and %lu without the kernel task's threads, in %u stacks; %u "
	       "not read, swapped out or locked%s (#1078)\n",
	       (unsigned long) used, (unsigned int) KERNEL_STACK_SIZE,
	       (unsigned long) user, stacks, unread,
	       used > stack_max_use ?
	       " -- WRONG, it was used to its end" : "");
	return TRUE;
}
#else	/* STACK_USAGE */
#define	quiet_deepest_stack_so_far(periodic)	TRUE
#endif	/* STACK_USAGE */

/*
 * 🔴 NO FLOATING-POINT AREA OUTLIVES ITS THREAD (#749).
 *
 * The area is the pcb's, and the pcb is in the thread: thread_machine_create()
 * gives each thread one, and act_machine_destroy() frees it as the thread goes.
 * So the areas held can never be more than the threads that exist.
 *
 * ⚠️ Beside the threads' zone's count, read under the zone's lock, as the
 * stacks are and for the same reason.  With each report as the machine goes
 * idle, for the reason quiet_stacks_so_far() gives.
 */
static void
quiet_fpu_areas_so_far(int periodic)
{
	uint64_t	taken, given_back, held;
	int		threads;

	simple_lock(&thread_zone->lock);
	threads = thread_zone->count;
	thread_machine_fpu_area_counts(&taken, &given_back);
	simple_unlock(&thread_zone->lock);
	held = taken - given_back;

	printf_log_only_if(periodic && held <= (uint64_t) threads,
	       "quiet_census: floating-point areas taken %llu, given back %llu, "
	       "so %llu held, by %d threads%s (#749)\n",
	       (unsigned long long) taken, (unsigned long long) given_back,
	       (unsigned long long) held, threads,
	       held > (uint64_t) threads ?
	       " -- WRONG, a floating-point area outlived its thread" :
	       " -- no floating-point area outlived its thread");
}

/*
 * #446: what the hand-off did, said at zero too, so that a boot whose hand-off
 * never happened is told from one that was not asked.  On this target it
 * reaches a thread of any task, so none of another task may
 * have been sent to an idle processor by the same-task fence: one that was is
 * the fence back, and is said as WRONG (ablations/446-fence-back.patch).  With
 * each report as the machine goes idle, for the reason quiet_stacks_so_far()
 * gives.
 */
static void quiet_handoff_so_far(int periodic);

/*
 * #738: what the wakeups of idle processors found since boot, by what the
 * waker's exchange read in the target's word -- halted, and knocked with an
 * IPI; polling or in MWAIT, and woken by the store alone; not yet waiting; or
 * the waker's own -- and how many times the processors waited, in HLT and in
 * MWAIT (x86_64/cpu/idle.c).  ipc_bench says the same through
 * host_info(HOST_IDLE_WAKE_INFO), but of its own run, in a bundle of its own:
 * the full bundle's run ends at cow_test's verdict, and an ipc_bench appended
 * after it is cut off where it stands (servers/bootstrap/CMakeLists.txt,
 * UROS_BUNDLE_IPC_BENCH).  So these reports are what counts a whole suite's
 * wakes, up to the last of them.  With each report as the machine goes idle,
 * for the reason quiet_stacks_so_far() gives.  And the cross-calls, by what
 * each found in its target's word: polling or in MWAIT, and sent as the store
 * alone, or halted or running, and sent as an interrupt.  Three lines, so that
 * none comes near the console's 256 bytes (#802).
 */
static void
quiet_idle_wakes_so_far(int periodic)
{
	struct machine_idle_counts	c;

	machine_idle_wake_counts(&c);
	printf_log_only_if(periodic,
	       "quiet_census: idle wakes so far: %llu by an IPI to a halted "
	       "processor, %llu found it polling, %llu found it in MWAIT, %llu "
	       "found it not yet waiting, %llu the waker's own (#738)\n",
	       (unsigned long long) c.knocks, (unsigned long long) c.polling,
	       (unsigned long long) c.mwait, (unsigned long long) c.running,
	       (unsigned long long) c.own);
	printf_log_only_if(periodic,
	       "quiet_census: idle waits so far: %llu in HLT, %llu in MWAIT "
	       "(#738)\n",
	       (unsigned long long) c.halts, (unsigned long long) c.mwaits);
	printf_log_only_if(periodic,
	       "quiet_census: cross-calls so far: %llu by a store to a polling "
	       "processor, %llu to one in MWAIT, %llu by an interrupt to a halted "
	       "one, %llu to one running (#738)\n",
	       (unsigned long long) c.call_polling,
	       (unsigned long long) c.call_mwait,
	       (unsigned long long) c.call_halted,
	       (unsigned long long) c.call_running);
}

/*
 * #857: how many times each line of the I/O APIC was held back by a raised
 * level, so far -- the lines deferred at least once, and "none" when no line
 * was.  Once per occurrence is what a deferral should cost; a level line
 * acknowledged with its pin open comes back at once, and costs thousands.
 * Built into one line and printed with one call -- a line of its own and not
 * census_line, which only the processor set's lock keeps whole: the periodic
 * report calls this without it (#1161).
 */
static void
quiet_deferrals_so_far(int periodic)
{
	struct line	l;
	unsigned int	irq, lines = 0;

	line_start(&l);
	put_s(&l, "quiet_census: deferrals so far of the I/O APIC's lines:");
	for (irq = 0; irq < 16; irq++) {
		uint32_t	n = urmach_device_md_irq_deferrals(irq);

		if (n == 0)
			continue;
		put_s(&l, lines++ != 0 ? ", irq " : " irq ");
		put_u(&l, irq);
		put_s(&l, ": ");
		put_u(&l, n);
	}
	put_s(&l, lines == 0 ? " none (#857)" : " (#857)");
	printf_log_only_if(periodic, "%s\n", l.b);
}

/*
 * #1061: the backstop -- which device, its interrupts so far and the silences
 * the master's tick mended, the machine's and callout_test [9]'s, those it
 * mended with its tick stopped, having seen no end of them, and the RTC's own,
 * which had not beaten (#1026) -- or why there is none.
 */
static void
quiet_backstop_so_far(int periodic)
{
	if (backstop_source() == BACKSTOP_NONE) {
		printf_log_only_if(periodic, "quiet_census: no backstop: %s "
				   "(#1061)\n", backstop_why_none());
		return;
	}
	printf_log_only_if(periodic, "quiet_census: the backstop, %s: %llu "
			   "interrupts, %u silences mended, %u asked by "
			   "callout_test, %u with the master asleep and %u "
			   "of a clock that had not beaten (#1061)\n",
			   backstop_name(),
			   (unsigned long long) backstop_interrupts(),
			   backstop_mended(), backstop_mended_asked(),
			   backstop_mended_unseen(), backstop_still());
}

/*
 * #1061: the timer interrupts each processor up lost so far -- each said WRONG
 * as it was found, the first four of each processor -- and "none" when none
 * was; and how long after its deadline, at the latest, an interrupt of any
 * processor's timer has come, which a second after its deadline calls lost.
 * Built into one line of its own and printed with one call, as the
 * deferrals' is, and for the same reason (#1161).
 *
 * #1122: and the ticks that never came, in a line that clock_event.c makes.
 */
static void
quiet_timer_losses_so_far(int periodic)
{
	struct line	l;
	unsigned int	c, lost = 0, latest_cpu = 0;
	uint64_t	latest = 0;

	line_start(&l);
	put_s(&l, "quiet_census: timer interrupts lost so far:");
	for (c = 0; c < NCPUS; c++) {
		uint32_t	n;
		uint64_t	us;

		if (!machine_slot[c].is_cpu || !machine_slot[c].running)
			continue;
		n = clock_event_lost_so_far(c);
		us = clock_event_latest_us(c);
		if (us > latest) {
			latest = us;
			latest_cpu = c;
		}
		if (n == 0)
			continue;
		put_s(&l, lost++ != 0 ? ", cpu " : " cpu ");
		put_u(&l, c);
		put_s(&l, ": ");
		put_u(&l, n);
	}
	put_s(&l, lost == 0 ? " none; the latest that came, " :
			      "; the latest that came, ");
	put_u(&l, latest);
	put_s(&l, " us after its deadline, cpu ");
	put_u(&l, latest_cpu);
	put_s(&l, "'s (#1061)");
	printf_log_only_if(periodic, "%s\n", l.b);
	clock_event_missing_so_far("quiet_census: ", periodic);
}

/*
 * #615: whether the scheduler ever queued a bound thread on a run queue not its
 * own processor's, where another processor may take it -- silent at zero;
 * ablations/615-displaced-to-set.patch is how it is seen to speak.  In each
 * periodic report too, since most boots never reach the census (#1122).
 */
static void
quiet_displaced_so_far(void)
{
	if (sched_bound_displaced != 0)
		printf("quiet_census: the scheduler queued %u bound thread(s) "
		       "on a run queue not their processor's, the last bound "
		       "to processor %d -- WRONG (#615)\n",
		       sched_bound_displaced, sched_bound_displaced_slot);
}

static void
quiet_handoff_so_far(int periodic)
{
	unsigned long	same, other, fenced;
	unsigned long	undone[SCHED_HANDOFF_UNDO_WHERE];

	if (sched_rpc_handoff == SCHED_RPC_HANDOFF_OFF)
		return;

	sched_rpc_handoff_counts(&same, &other, &fenced);
	printf_log_only_if(periodic &&
	       !(sched_rpc_handoff == SCHED_RPC_HANDOFF_ANY_TASK && fenced != 0),
	       "quiet_census: the hand-off has queued %lu woken thread(s) on their "
	       "waker's processor, %lu of them of another task; %lu of another "
	       "task sent to an idle processor by the same-task fence (#446)%s\n",
	       same + other, other, fenced,
	       sched_rpc_handoff == SCHED_RPC_HANDOFF_ANY_TASK && fenced != 0 ?
	       " -- WRONG: the hand-off reaches any task here" : "");
	/* #777: on a line of its own, under the console's 256 bytes (#802) */
	sched_rpc_handoff_undone(undone);
	printf_log_only_if(periodic,
	       "quiet_census: of those, %lu bet(s) lost and undone -- %lu at a "
	       "receive that found a message, %lu at a return to user space "
	       "without a block, %lu when the waker left for another thread, "
	       "%lu at a tick (#777)\n",
	       undone[SCHED_HANDOFF_UNDO_RECEIVE] +
	       undone[SCHED_HANDOFF_UNDO_RETURN] +
	       undone[URMACH_HANDOFF_UNDO_LEFT] +
	       undone[URMACH_HANDOFF_UNDO_TICK],
	       undone[SCHED_HANDOFF_UNDO_RECEIVE],
	       undone[SCHED_HANDOFF_UNDO_RETURN],
	       undone[URMACH_HANDOFF_UNDO_LEFT],
	       undone[URMACH_HANDOFF_UNDO_TICK]);
}

/*
 * 🔴 A RELEASE KERNEL TAKES NO CENSUS UNLESS census=1 ASKS FOR IT (#1067).
 *
 * In a development kernel the census is what explains a boot that stops when
 * nobody expected it to (#476, #558), and the harness reads its periodic
 * lines (#749, #771, #446): it must not wait to be asked.  In a release kernel
 * nothing reads it, and what it costs is real: it can take a boot still at
 * work for a stopped one (#805), its lines carry heap pointers, stack symbols
 * and other tasks' user rip into a log any task can read (#863), and it once
 * faulted (#1066).  So there it runs only when the command line says
 * census=1, for debugging on the metal, knowing what it then writes.  Asked
 * of the command line once and kept: this is every idle pass of the boot
 * processor, and only the boot processor's idle thread asks.
 */
#if	!UROS_DEVELOPMENT
static int	census_asked = -1;	/* -1: the command line not asked yet */

static int
census_release_asked(void)
{
	uint64_t	v;

	if (census_asked < 0)
		census_asked = boot_value("census", &v) == 1 && v != 0;
	return census_asked;
}
#endif	/* !UROS_DEVELOPMENT */

/*
 * #849: how a processor's idle loop looked for a thread to run while it printed
 * and painted: the longest that one handed to it waited, whatever for -- the
 * wakeup from the wait is in it, and under an accelerator the host -- and the
 * most that a loop did between two looks, which is one byte or one glyph.  More
 * is the loop that prints to the end before it looks, whatever the host does.
 */
#if	UROS_DEVELOPMENT
static void
quiet_looks_so_far(int periodic)
{
	struct machine_idle_looks	l;
	uint64_t			rate = tsc_hz() / 1000000;

	machine_idle_looks(&l);
	if (rate == 0)
		rate = 1;
	printf_log_only_if(periodic && l.pieces <= 1,
	       "quiet_census: a thread handed to an idle processor waited %llu "
	       "us for it at the most, cpu %d; one that prints looked for a "
	       "thread every %u byte(s) or glyph(s), and every %llu us, at the "
	       "worst%s (#849)\n",
	       (unsigned long long) (l.wait_cycles / rate), l.wait_cpu,
	       l.pieces, (unsigned long long) (l.cycles / rate),
	       l.pieces > 1 ? " -- WRONG, a thread waits for its printing" :
	       "");
}
#else
#define	quiet_looks_so_far(periodic)
#endif

/*
 * What the idle loop says of all this it says a piece a pass (#849), a line or
 * a few of them, and comes back for the next: its processor may be handed a
 * thread meanwhile.  All fourteen lines of a periodic report were said in one
 * pass, and all the census in another.
 */
static void
quiet_report(void)
{
	switch (quiet_report_piece++) {
	case 0:
		printf_log_only("quiet_census: passes=%lu in %llu ms, "
		       "peak=%llu ms, resets=%lu (after %lu idle passes of cpu "
		       "0, %llu ms)\n", quiet_passes,
		       (unsigned long long) quiet_us / 1000,
		       (unsigned long long) quiet_peak_us / 1000, quiet_resets,
		       quiet_all_passes,
		       (unsigned long long) quiet_all_us / 1000);
		break;
	case 1:
		cons_ring_so_far("quiet_census: ", 1);
		break;
	case 2:
		quiet_stacks_so_far(1);
		break;
	case 3:
		if (!quiet_deepest_stack_so_far(1))
			quiet_report_piece--;
		break;
	case 4:
		quiet_fpu_areas_so_far(1);
		break;
	case 5:
		quiet_displaced_so_far();
		quiet_handoff_so_far(1);
		break;
	case 6:
		quiet_idle_wakes_so_far(1);
		break;
	case 7:
		quiet_looks_so_far(1);
		break;
	case 8:
		quiet_deferrals_so_far(1);
		break;
	case 9:
		quiet_timer_losses_so_far(1);
		break;
	case 10:
		quiet_backstop_so_far(1);
#if	UROS_DEVELOPMENT
		__atomic_store_n(&quiet_reported, 1, __ATOMIC_RELEASE);
#endif
		break;
	}
}

/* And the census's, in their order; the first ones under the set's lock. */
enum {
	CENSUS_BEGINS,
	CENSUS_STACKS,
	CENSUS_DEEPEST,
	CENSUS_FPU_AREAS,
	CENSUS_HANDOFF,
	CENSUS_DEFERRALS,
	CENSUS_LOSSES,
	CENSUS_BACKSTOP,
	CENSUS_THREADS,
	CENSUS_LISTED,
	CENSUS_PROCESSORS,
	CENSUS_LOCKS,		/* from here without it */
	CENSUS_LOOKS,		/* the last, with the census itself in it */
	CENSUS_RESET,
	CENSUS_OVER
};

static unsigned int	quiet_piece = CENSUS_BEGINS;
static unsigned int	quiet_listed;		/* threads, so far */
static int		quiet_processor;	/* the next one to say */

static void
quiet_census_locked_piece(void)
{
	switch (quiet_piece++) {
	case CENSUS_BEGINS:
		quiet_said = 1;

		/*
		 * The console's counts first (#567): the census below is what a
		 * reader of a stopped boot looks at, and the bytes still queued
		 * are part of it.
		 */
		cons_ring_so_far("quiet_census: ", 0);

		printf("quiet_census (#476): the machine has been idle for "
		       "%llu ms, %lu idle passes; %d tasks and %d threads, "
		       "walked under the processor set's lock, found busy %u "
		       "times (#657)\n", (unsigned long long) quiet_us / 1000,
		       quiet_passes, default_pset.task_count,
		       default_pset.thread_count, quiet_lock_busy);
		break;
	case CENSUS_STACKS:
		quiet_stacks_so_far(0);
		break;
	case CENSUS_DEEPEST:
		if (!quiet_deepest_stack_so_far(0))
			quiet_piece = CENSUS_DEEPEST;
		break;
	case CENSUS_FPU_AREAS:
		quiet_fpu_areas_so_far(0);
		break;
	case CENSUS_HANDOFF:
		quiet_displaced_so_far();
		quiet_handoff_so_far(0);
		break;
	case CENSUS_DEFERRALS:
		quiet_deferrals_so_far(0);
		break;
	case CENSUS_LOSSES:
		quiet_timer_losses_so_far(0);
		break;
	case CENSUS_BACKSTOP:
		quiet_backstop_so_far(0);
		break;
	case CENSUS_THREADS:
		if (census_threads(1) != 0) {
			quiet_listed++;
			quiet_piece = CENSUS_THREADS;	/* and the next */
		}
		break;
	case CENSUS_LISTED:
		printf("quiet_census: %u threads listed\n", quiet_listed);
		break;
	case CENSUS_PROCESSORS:
		census_processor(quiet_processor++);
		if (quiet_processor < NCPUS)
			quiet_piece = CENSUS_PROCESSORS;
		break;
	}
}

static void
quiet_census_locks(void)
{
	/*
	 * And who is holding the one that everything piles up behind (#476).
	 *
	 * In a boot that stops, the census shows threads asleep uninterruptibly
	 * on vm_page_queue_lock and on map locks, and a task created but never
	 * resumed behind them.  That is a lock held and not released, not a
	 * thread the scheduler forgot -- and the only thing missing from the
	 * report was the name of the holder.
	 *
	 * ⚠️ own_thr is only meaningful because <x86_64/sync/mutex.h> now writes
	 * it.  It obeyed MACH_LDEBUG, which is off, while the field it fills is
	 * created by MUTEX_OWNER_TRACK, which is on -- so on this machine the
	 * holder had never been recorded, and a report reading this field would
	 * have named whatever the heap contained.
	 */
	/*
	 * ⚠️ Two switches, and they are not the same question.  The state and
	 * the owner cost nothing to print and are what named #476, so they are
	 * here whenever the fields exist; the transition trace has hooks on the
	 * hot path of every mutex in the kernel, so it is off unless somebody
	 * is hunting.
	 */
	mutex_trace_report();		/* nothing unless MUTEX_TRACE_ON */

	/*
	 * 🔑 Whether the vector-state exemption fires, and how often (#561).
	 *
	 * The switch carries a thread's FPU state only for threads that
	 * declared they need it; every thread of the kernel task is exempt.
	 * That is worth 228 ns a round trip where it applies (#554) and
	 * NOTHING at all if it never applies, and the two are indistinguishable
	 * without a count.  Printed here because here is after the work: the
	 * census runs when the machine has gone quiet.
	 */
	/*
	 * 🔑 THE FREE HALF OF THE OBSERVATION (#561).
	 *
	 * How OFTEN the vector-state exemption fires was counted once, on the
	 * switch path, to justify the change -- and then taken off it: three
	 * increments on every context switch is a cost paid for ever to learn
	 * something learned once.
	 *
	 * What stays is what catches the failure, and it costs nothing here:
	 * this number, written at thread creation, and the `fpu=' on each
	 * thread's line above.  The way the exemption broke was that it was
	 * granted and then thrown away by a second context_init(), and the
	 * shape of that was exactly "exempted at creation says 14, and every
	 * live kernel thread says fpu=1".  Both halves are printed, so that
	 * disagreement cannot hide.
	 */
	printf("quiet_census: contexts exempted from vector state at "
	       "creation=%lu (#561)\n", context_fpu_exempted);
#if	CONTEXT_FPU_COUNT
	{
		unsigned long long sw, sa, re;

		context_fpu_counts(&sw, &sa, &re);
		printf("quiet_census: fpu switches=%llu, saves skipped=%llu, "
		       "restores skipped=%llu (#561)\n", sw, sa, re);
	}
#endif	/* CONTEXT_FPU_COUNT */

#if	MUTEX_OWNER_TRACK
	printf("quiet_census: vm_page_queue_lock locked=%d "
	       "owner=%p took_it_at=%p\n",
	       (int) vm_page_queue_lock.locked,
	       (void *) vm_page_queue_lock.own_thr,
	       (void *) vm_page_queue_lock.own_pc);
#endif	/* MUTEX_OWNER_TRACK */
}

/*
 * The next piece of the census; nonzero while there are more, and the loop is
 * to come back before it waits.
 */
static int
quiet_census_piece(void)
{
	if (quiet_piece < CENSUS_LOCKS) {
		/*
		 * 🔴 THE THREADS ARE WALKED UNDER THEIR PROCESSOR SET'S LOCK
		 * (#657).
		 *
		 * thread_deallocate() takes a thread off default_pset.threads
		 * under this lock and frees it after; the walk took no lock,
		 * and on the campaign it read a thread freed under it -- a
		 * pointer in it of 0xf000ff53f000ff53, the real-mode vector
		 * table's bytes, and a general protection fault in the census
		 * of a boot that had nothing wrong in it (run 37601446776,
		 * entry 22, forty threads dying after act_test).  The lock is a
		 * mutex and this is the idle thread, which must not sleep: so
		 * it is tried, and a busy lock puts the census off to the next
		 * idle pass, counted and said in the census's first line.
		 */
		if (!pset_lock_try(&default_pset)) {
			quiet_lock_busy++;
			return 0;
		}
		quiet_census_locked_piece();
		pset_unlock(&default_pset);
		return 1;
	}
	if (quiet_piece == CENSUS_LOCKS)
		quiet_census_locks();
	else if (quiet_piece == CENSUS_LOOKS)
		quiet_looks_so_far(0);
	else if (quiet_piece == CENSUS_RESET && boot_flag('b')) {
		/*
		 * -b: the census is the kernel's own word that the boot has
		 * finished, or has stopped making progress, and either way
		 * there is nothing more to wait for: the machine restarts
		 * (#373).  On the bare metal of #595 that is a machine nobody
		 * has to go and reset, and with #373's zone a log that survives
		 * it.
		 *
		 * Here, after the processor set's lock was let go and the last
		 * line handed over: this processor holds nothing, and
		 * halt_all_cpus() stops the others only where they hold nothing
		 * either.  The idle thread must not sleep, and nothing on the
		 * way down does -- the console's waits spin within #551's
		 * bound.
		 */
		quiet_piece = CENSUS_OVER;
		reset_census_over();	/* now, or reset_hold= later (#595) */
	}
	if (quiet_piece < CENSUS_OVER)
		quiet_piece++;
	return quiet_piece < CENSUS_OVER;
}

/* #849: nonzero when there is more to say, and the loop should not wait. */
int
quiet_census_pass(int mycpu)
{
	uint64_t	step;

	if (mycpu != QUIET_CPU)
		return 0;
#if	!UROS_DEVELOPMENT
	if (!census_release_asked())
		return 0;
#endif
	if (quiet_said)
		return quiet_census_piece();

	step = quiet_step();
	if (__atomic_load_n(&quiet_held, __ATOMIC_SEQ_CST) != 0) {
		quiet_passes = 0;	/* #1024: a wait on purpose */
		quiet_us = 0;
		return 0;
	}

	if (quiet_worked())
		quiet_work();
	else
		quiet_us += step;

	/*
	 * ⚠️ A word about itself, rarely, because the first versions of this
	 * reported NOTHING and an absence cannot say which cause it had: cpu 0
	 * not reaching the threshold, or the count being reset by work.  The
	 * peak and the reset count separate those -- but only if the line is
	 * printed whatever the count does.  #599: it was printed when the count
	 * reached a hundred, so a count that work kept resetting (a user poller
	 * that returns to ring 3 every 10 ms: char_server's klog forwarder)
	 * silenced the one line meant to explain a silent census (found in
	 * review).  So it is driven by all the idle time since boot, which work
	 * does not reset, a line per doubling: a long idle run costs a handful.
	 *
	 * ⚠️ And the first of them comes at a fifth of the threshold, written in
	 * terms of it.  quiet_all_us is never below quiet_us, so the first line
	 * always comes before the census can fire.  The first version
	 * of this started at a thousand, above the threshold of five hundred: a
	 * boot quiet from the start (-S, or a wedge early in the boot) fired the
	 * census first, and quiet_said then kept this line from ever being
	 * printed (found in review).  The same happened once before, when the
	 * threshold came down from three thousand under an interval of a
	 * thousand.
	 *
	 * With it, the console's counts so far (#567, #568), one line: the
	 * kernel cannot tell which moment ends an ordinary run -- the harness
	 * stops a kernel that has nothing left to do rather than waiting for it
	 * to halt -- so each report carries them, and what came after the last
	 * report is in none.  It begins with this line's word, so the harness
	 * reads it as idle chatter: a line it counted as progress would put
	 * off, at every doubling, its verdict on a boot that has stopped.
	 * halt_cpu() says the final copy (cons_ring_report).
	 */
	quiet_passes++;
	quiet_all_passes++;
	quiet_all_us += step;
	if (quiet_report_piece == QUIET_REPORT_PIECES &&
	    quiet_all_us >= quiet_next_report) {
		quiet_next_report *= 2;
		quiet_report_piece = 0;
	}
	if (quiet_report_piece < QUIET_REPORT_PIECES) {
		quiet_report();
		return 1;
	}

	if (quiet_us < QUIET_US)
		return 0;
	return quiet_census_piece();
}
