/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in all
 * copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE.
 */

/*
 * ipc_bench.c — IPC Performance Benchmark for OSFMK
 *
 * Measures Mach IPC latency both intra-task (thread-to-thread) and
 * inter-task (task-to-task).  Inspired by the old OSF mach_perf/ipc
 * test suite but written as a self-contained standalone Mach server.
 *
 * Tests performed:
 *   1. Intra-task null RPC        (cthread echo, no payload)
 *   2. Intra-task inline RPC      (128 / 1024 / 4096 bytes)
 *   3. Inter-task null RPC        (child task echo, no payload)
 *   4. Inter-task inline RPC      (128 / 1024 / 4096 bytes)
 *   5. Port operations            (alloc+destroy, mach_port_names)
 *
 * Timing uses the Mach REALTIME_CLOCK via clock_get_time().
 */

#include <mach.h>
#include <mach/mach_host.h>
#include <mach/processor_info.h>	/* #738: [cpus], the busy ticks */
#include <mach/bootstrap.h>
#include <mach/mach_port.h>
#include <mach/mach_traps.h>
#include <mach/message.h>
#include <mach/clock.h>
#include <mach/clock_types.h>
#include <mach/thread_switch.h>
#include <mach/mach_syscalls.h>	/* syscall_thread_switch */
#include <mach/machine/thread_status.h>	/* #552: this machine's, not i386's */
#include <mach/machine/port_name.h>	/* #552: MACH_PORT_GEN_BITS is the target's */
#include <sa_mach.h>
#include <pthread.h>
#include <device/device.h>
#include <device/device_types.h>
#include <mach/cap_types.h>	/* #744: the two capability traps timed */
#include <libcap.h>		/* #744: cap_verify, to wait for the key */
#include "gpu_console.h"
#include <stdio.h>
#include <string.h>

#include "disk_bench.h"
#include "mem_bench.h"
#include "flipc2_bench.h"

/* MIG stub — generated from mach_port.defs */
extern kern_return_t mach_port_set_protected_payload(
	mach_port_t task, mach_port_t name, unsigned payload);

/* Raw syscall traps: declared in <mach/mach_traps.h>, included above (#426). */

/* ===================================================================
 * Configuration
 * =================================================================== */

#define WARMUP_ITERS		100
#define BENCH_ITERS		10000
#define CHILD_STACK_SIZE	(64 * 1024)	/* 64 KB */

/*
 * Well-known port names inserted into the child task's IPC space for the
 * inter-task benchmark.
 *
 * 🔴 BUILT FROM AN INDEX, NOT WRITTEN AS A NUMBER (#552).
 *
 * They used to be the literals 0x1503 and 0x1603.  A port name is an index and
 * a generation packed into one word, and how wide the generation is belongs to
 * the target: eight bits on i386, TEN on x86-64 (#413 widened it, because a name
 * and the entry bits that hold it must be the same width).  So those two
 * literals are indices 21 and 22 on i386 -- two entries -- and index 5 and index
 * 5 on x86-64, the SAME ENTRY.  The second insert answered KERN_NAME_EXISTS and
 * the whole inter-task suite printed nothing but an error, on every size.
 *
 * 🔑 The assertion below is the point, not the fix.  Deriving the names from
 * indices makes them right on both targets today; the _Static_assert makes a
 * collision IMPOSSIBLE to reintroduce on the next target, where the field may be
 * a third width.  A comment saying "keep these apart" would have been read and
 * believed, exactly like the one that said to revisit an array bound "if other
 * flavors are added" while a word size broke it.
 */
#define CHILD_RECV_INDEX	0x15
#define CHILD_SEND_INDEX	0x16
#define CHILD_RECV_NAME		((mach_port_t) MACH_PORT_MAKE(CHILD_RECV_INDEX, 0))
#define CHILD_SEND_NAME		((mach_port_t) MACH_PORT_MAKE(CHILD_SEND_INDEX, 0))

_Static_assert(MACH_PORT_INDEX(CHILD_RECV_NAME)
	    != MACH_PORT_INDEX(CHILD_SEND_NAME),
	"the two child port names land on one entry: this target's generation "
	"field is wide enough to swallow the difference between the indices");

/* ===================================================================
 * Global ports
 * =================================================================== */

static mach_port_t	host_port;
static mach_port_t	device_port;
static mach_port_t	security_port;
static mach_port_t	root_ledger_wired;
static mach_port_t	root_ledger_paged;
static mach_port_t	clock_port;

/* ===================================================================
 * Message structures
 * =================================================================== */

/*
 * Null message — header only.
 */
typedef struct {
    mach_msg_header_t	head;
} bench_null_msg_t;

/*
 * Inline data messages for payload tests.
 */
typedef struct {
    mach_msg_header_t	head;
    char		data[128];
} bench_128_msg_t;

typedef struct {
    mach_msg_header_t	head;
    char		data[1024];
} bench_1024_msg_t;

typedef struct {
    mach_msg_header_t	head;
    char		data[4096];
} bench_4096_msg_t;

/*
 * Generic receive buffer — large enough for any message.
 */
typedef struct {
    mach_msg_header_t	head;
    char		data[4096 + 64];
} bench_recv_buf_t;

/* ===================================================================
 * kmsg cache statistics
 * =================================================================== */

typedef struct {
    unsigned int tries;
    unsigned int misses;
} cache_snap_t;

static int
cache_snap(cache_snap_t *s)
{
    host_ipc_cache_info_data_t	info;
    mach_msg_type_number_t		count = HOST_IPC_CACHE_INFO_COUNT;
    kern_return_t			kr;

    kr = host_info(host_port, HOST_IPC_CACHE_INFO,
		   (host_info_t)&info, &count);
    if (kr != KERN_SUCCESS)
	return 0;
    s->tries  = info.tries;
    s->misses = info.misses;
    return 1;
}

static void
print_cache_stats(const char *label,
		  const cache_snap_t *before, const cache_snap_t *after)
{
    unsigned int tries  = after->tries  - before->tries;
    unsigned int misses = after->misses - before->misses;
    unsigned int hits   = tries - misses;
    unsigned int pct    = tries ? (hits * 100) / tries : 0;

    printf("  [cache] %-30s tries=%-6u hits=%-6u misses=%-6u hit%%=%u%%\n",
	   label, tries, hits, misses, pct);
}

/* ===================================================================
 * What the hand-off did during a measurement (#446)
 *
 * The hand-off on block (#356) queues a woken thread on its waker's processor
 * instead of an idle one's.  Which arm a row was taken in, and whether the
 * hand-off happened in it at all, used to be known only from the command line
 * of the boot; a row now says it, read from the kernel before and after the
 * timed loop, so a row read alone cannot be put in the wrong arm.
 * =================================================================== */

typedef struct {
    unsigned int reach;
    unsigned int same_task;
    unsigned int other_task;
    unsigned int other_task_fenced;
    int		 has_undo;	/* #777: the kernel answered the four below */
    unsigned int undone_receive;
    unsigned int undone_return;
    unsigned int undone_left;
    unsigned int undone_tick;
} handoff_snap_t;

static int
handoff_snap(handoff_snap_t *s)
{
    host_rpc_handoff_info_data_t	info;
    mach_msg_type_number_t		count = HOST_RPC_HANDOFF_INFO_COUNT;
    kern_return_t			kr;

    kr = host_info(host_port, HOST_RPC_HANDOFF_INFO,
		   (host_info_t)&info, &count);
    if (kr != KERN_SUCCESS)
	return 0;
    s->reach      = info.reach;
    s->same_task  = info.same_task;
    s->other_task = info.other_task;
    s->other_task_fenced = info.other_task_fenced;
    /* #777: a kernel from before the undo answers four fields, and says so. */
    s->has_undo = (count >= HOST_RPC_HANDOFF_INFO_COUNT);
    s->undone_receive = s->has_undo ? info.undone_receive : 0;
    s->undone_return  = s->has_undo ? info.undone_return : 0;
    s->undone_left    = s->has_undo ? info.undone_left : 0;
    s->undone_tick    = s->has_undo ? info.undone_tick : 0;
    return 1;
}

/*
 * A line whether the hand-off is on or not, and one when the kernel did not answer: a
 * row without it would be read as one of an arm it was not taken in.  A row of
 * N round trips wakes at most 2N threads, one per message.
 */
static void
print_handoff_stats(const char *label, int ok,
		    const handoff_snap_t *before, const handoff_snap_t *after)
{
    unsigned int same, other, fenced;

    if (!ok) {
	printf("  [hand-off] %-30s not answered: host_info refused "
	       "HOST_RPC_HANDOFF_INFO\n", label);
	return;
    }
    if (after->reach == 0) {
	printf("  [hand-off] %-30s off\n", label);
	return;
    }
    same   = after->same_task  - before->same_task;
    other  = after->other_task - before->other_task;
    fenced = after->other_task_fenced - before->other_task_fenced;
    /*
     * #446: where the hand-off reaches any task, a woken thread of another
     * task sent to an idle processor is the same-task fence come back --
     * WRONG, which the harness fails the boot on.  Where it is same-task only (i386) it is the
     * fence doing its job, and only counted.
     */
    if (after->reach == 1)
	printf("  [hand-off] %-30s same task: %u woken on their waker's "
	       "processor, %u of another task; %u of another task kept out\n",
	       label, same + other, other, fenced);
    else if (after->reach == 2 && fenced == 0)
	printf("  [hand-off] %-30s any task: %u woken on their waker's "
	       "processor, %u of another task\n", label, same + other, other);
    else if (after->reach == 2)
	printf("  [hand-off] %-30s any task: %u woken on their waker's "
	       "processor, %u of another task; %u of another task kept out by "
	       "the fence -- WRONG (#446)\n", label, same + other, other, fenced);
    else
	printf("  [hand-off] %-30s reach %u: %u woken on their waker's "
	       "processor, %u of another task\n",
	       label, after->reach, same + other, other);

    /*
     * #777: the bets of this row that were lost and undone, on a line of its
     * own so the [hand-off] line keeps the form the analyses read.  A kernel from
     * before the undo has nothing to say here, and says nothing.
     */
    if (before->has_undo && after->has_undo)
	printf("  [undo] %-28s %u bet(s) lost and undone: %u at a receive "
	       "that found a message, %u at a return to user space without a "
	       "block, %u when the waker left for another thread, %u at a "
	       "tick\n", label,
	       (after->undone_receive - before->undone_receive) +
	       (after->undone_return - before->undone_return) +
	       (after->undone_left - before->undone_left) +
	       (after->undone_tick - before->undone_tick),
	       after->undone_receive - before->undone_receive,
	       after->undone_return - before->undone_return,
	       after->undone_left - before->undone_left,
	       after->undone_tick - before->undone_tick);
}

/* ===================================================================
 * What waking idle processors cost during a measurement (#738)
 *
 * A thread handed to an idle processor halted in HLT costs an IPI; one handed
 * to an idle processor still polling, or waiting in MWAIT, costs a store to a
 * word it watches; one handed to an idle processor not yet waiting, or to the
 * waker's own, costs nothing.  A row says how many of each it made, read from
 * the kernel before and after the timed loop as the hand-off's counts are,
 * and how many times the processors waited, in HLT and in MWAIT.
 * =================================================================== */

typedef struct {
    unsigned int knocks;
    unsigned int polling;
    unsigned int mwait;
    unsigned int running;
    unsigned int own;
    unsigned int halts;
    unsigned int mwaits;
} idle_snap_t;

static int
idle_snap(idle_snap_t *s)
{
    host_idle_wake_info_data_t	info;
    mach_msg_type_number_t	count = HOST_IDLE_WAKE_INFO_COUNT;

    if (host_info(host_port, HOST_IDLE_WAKE_INFO,
		  (host_info_t)&info, &count) != KERN_SUCCESS ||
	count < HOST_IDLE_WAKE_INFO_COUNT)
	return 0;
    s->knocks  = info.knocks;
    s->polling = info.polling;
    s->mwait   = info.mwait;
    s->running = info.running;
    s->own     = info.own;
    s->halts   = info.halts;
    s->mwaits  = info.mwaits;
    return 1;
}

/*
 * Nothing when the kernel does not count them: the run's first lines say so,
 * once, and a row without the line is a row of such a kernel.  Short words, so
 * that the line stays well under the console's 256 bytes with eight counts of
 * seven digits each (#802).
 */
static void
print_idle_stats(const char *label, int ok,
		 const idle_snap_t *before, const idle_snap_t *after)
{
    unsigned int knocks, polling, mwait, running, own;

    if (!ok)
	return;
    knocks  = after->knocks - before->knocks;
    polling = after->polling - before->polling;
    mwait   = after->mwait - before->mwait;
    running = after->running - before->running;
    own     = after->own - before->own;
    printf("  [idle] %-30s %u wake(s) of an idle cpu: %u IPI to a halted "
	   "one, %u found polling, %u in MWAIT, %u not yet waiting, %u own; "
	   "%u HLT, %u MWAIT\n", label,
	   knocks + polling + mwait + running + own, knocks, polling, mwait,
	   running, own, after->halts - before->halts,
	   after->mwaits - before->mwaits);
}

/* ===================================================================
 * Where a run's threads ran (#738)
 *
 * A run with several clients is a draw of where its threads land, and on a
 * machine with two kinds of core, or with pairs of hyperthreads, the draw is
 * part of the number.  Each processor's busy ticks -- user, nice and system,
 * from host_processor_info(PROCESSOR_CPU_LOAD_INFO) -- are read before and
 * after the run, and the row names the processors that took any, with how
 * many: a sample at the clock's rate, so a run of 20 ms gives a processor
 * busy throughout two ticks or so.  Only processors with a tick are named,
 * so that the line stays under the console's 256 bytes (#802).
 * =================================================================== */

#define	CPU_BUSY_MAX	64

typedef struct {
    natural_t	n;
    natural_t	busy[CPU_BUSY_MAX];
} cpu_busy_snap_t;

static int
cpu_busy_snap(cpu_busy_snap_t *s)
{
    integer_t			buf[PROCESSOR_INFO_ARRAY_MAX];
    mach_msg_type_number_t	count = PROCESSOR_INFO_ARRAY_MAX;
    natural_t			cpus = 0, c;
    kern_return_t		kr;

    kr = host_processor_info(host_port, PROCESSOR_CPU_LOAD_INFO, &cpus, buf,
			     &count);
    if (kr != KERN_SUCCESS || cpus == 0 ||
	count != cpus * PROCESSOR_CPU_LOAD_INFO_COUNT)
	return 0;
    if (cpus > CPU_BUSY_MAX)
	cpus = CPU_BUSY_MAX;
    s->n = cpus;
    for (c = 0; c < cpus; c++) {
	const integer_t	*t = &buf[c * PROCESSOR_CPU_LOAD_INFO_COUNT];

	s->busy[c] = (natural_t) t[CPU_STATE_USER] +
		     (natural_t) t[CPU_STATE_NICE] +
		     (natural_t) t[CPU_STATE_SYSTEM];
    }
    return 1;
}

static void
print_cpu_busy(const char *label, int ok,
	       const cpu_busy_snap_t *before, const cpu_busy_snap_t *after)
{
    char	list[180];
    int		len = 0, c, named = 0;

    if (!ok) {
	printf("  [cpus] %-30s not read\n", label);
	return;
    }
    list[0] = '\0';
    for (c = 0; c < (int) after->n; c++) {
	natural_t	d = after->busy[c] - before->busy[c];

	if (d == 0)
	    continue;
	if (len > (int) sizeof(list) - 12) {
	    len += snprintf(list + len, sizeof(list) - len, " ...");
	    break;
	}
	len += snprintf(list + len, sizeof(list) - len, " %d:%u", c, d);
	named++;
    }
    printf("  [cpus] %-30s busy ticks by processor:%s\n", label,
	   named ? list : " none");
}

/* ===================================================================
 * Timing helpers
 * =================================================================== */

static void
get_time(tvalspec_t *tv)
{
    clock_get_time(clock_port, tv);
}

/*
 * Return elapsed nanoseconds between two tvalspec_t values.
 *
 * 64 bits, and so is every value computed from it: a 32-bit unsigned long
 * wraps at 4.295 s on i386 and prints a plausible wrong number (#599).  Both
 * differences are taken signed (tv_sec is unsigned), so a clock that steps
 * back comes out right modulo 2^64.
 */
static unsigned long long
elapsed_ns(const tvalspec_t *before, const tvalspec_t *after)
{
    unsigned long long ns;
    ns  = (unsigned long long)((long long)after->tv_sec -
			       (long long)before->tv_sec) * 1000000000ULL;
    ns += (unsigned long long)(long long)(after->tv_nsec - before->tv_nsec);
    return ns;
}

/*
 * A row times what its loop does, and its loop used to drop what mach_msg()
 * answered, so a row timing an error read like any other.  Every call of a
 * timed loop goes through BENCH_CALL(), and the row says how many failed, as
 * WRONG, which the harness fails the boot on (#777).
 */
static volatile unsigned long bench_failed_calls;

#define BENCH_CALL(call)						\
    do {								\
	if ((call) != MACH_MSG_SUCCESS)					\
	    bench_failed_calls++;					\
    } while (0)

static void
bench_report_failed(const char *label)
{
    if (bench_failed_calls != 0) {
	printf("  %s: WRONG: %lu mach_msg() call(s) failed, this row timed "
	       "an error path (#777)\n", label, bench_failed_calls);
	bench_failed_calls = 0;
    }
}

static void
print_result(const char *label, unsigned long long total_ns, int iters)
{
    unsigned long long ns_per_op = total_ns / (unsigned long)iters;
    unsigned long long us_whole  = ns_per_op / 1000;
    unsigned long long us_frac   = (ns_per_op % 1000) / 10;   /* 2 decimal digits */
    unsigned long long total_us  = total_ns / 1000;

    printf("  %-34s %5llu.%02llu us/op  (%d iters, %llu us total)\n",
	   label, us_whole, us_frac, iters, total_us);
    bench_report_failed(label);
}

/* ===================================================================
 * SMP-correct echo-thread readiness handshake.
 *
 * The old code "synchronised" by calling thread_switch(YIELD/DEPRESS)
 * after pthread_create and assuming the echo thread had, by the time the
 * yield returned, started and blocked in mach_msg_receive.  That is a
 * uniprocessor assumption: on SMP the echo thread runs on another CPU
 * and the yield guarantees nothing.  Instead, the echo thread sends a
 * one-shot ping on a ready port as its very first action; spawn_echo()
 * blocks receiving it, so the benchmark loop only starts once the echo
 * thread is provably running.  Benches run sequentially, so a single
 * global ready port (live only across the handshake) suffices and lets
 * the four echo funcs keep their (void*)port argument unchanged.
 * =================================================================== */

static volatile mach_port_t g_echo_ready_port = MACH_PORT_NULL;

/* echo side: announce "I'm running" (call once at thread entry). */
static void
echo_signal_ready(void)
{
    mach_port_t		rp = g_echo_ready_port;
    mach_msg_header_t	m;

    if (rp == MACH_PORT_NULL)
	return;
    m.msgh_bits	       = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0);
    m.msgh_size	       = sizeof(m);
    m.msgh_remote_port = rp;
    m.msgh_local_port  = MACH_PORT_NULL;
    m.msgh_id	       = 0;
    (void) mach_msg(&m, MACH_SEND_MSG, sizeof(m), 0,
		    MACH_PORT_NULL, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
}

/* spawner side: create the echo thread and block until it is running.
 * Replaces "pthread_create + pthread_detach + thread_switch(yield)".
 * The 5 s timeout turns a libpthreads lost-wakeup (echo never scheduled)
 * into an explicit log line instead of a silent wedge — a clean signal
 * to distinguish a benchmark sync bug from a real threading bug. */
static void
spawn_echo(const char *label, void *(*fn)(void *), mach_port_t echo_port)
{
    pthread_t		th;
    mach_port_t		ready_port;
    /* Receive buffer must hold the header AND the trailer the kernel
     * appends, plus slack — receiving into a bare header overflows the
     * stack (the stack protector trips: "stack smashing detected"). */
    struct {
	mach_msg_header_t  head;
	mach_msg_trailer_t trailer;
	char		   pad[32];
    } m;
    kern_return_t	kr;

    if (mach_port_allocate(mach_task_self(),
			   MACH_PORT_RIGHT_RECEIVE, &ready_port)) {
	/* Fall back to the old best-effort yield if we can't make a port. */
	pthread_create(&th, NULL, fn, (void *)(unsigned long)echo_port);
	pthread_detach(th);
	thread_switch(MACH_PORT_NULL, SWITCH_OPTION_DEPRESS, 10);
	return;
    }
    mach_port_insert_right(mach_task_self(), ready_port, ready_port,
			   MACH_MSG_TYPE_MAKE_SEND);
    g_echo_ready_port = ready_port;

    pthread_create(&th, NULL, fn, (void *)(unsigned long)echo_port);
    pthread_detach(th);

    kr = mach_msg(&m.head, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof(m),
		  ready_port, 5000, MACH_PORT_NULL);
    if (kr == MACH_RCV_TIMED_OUT)
	printf("  %s: echo thread failed to start in 5s "
	       "(libpthreads lost wakeup?)\n", label);

    g_echo_ready_port = MACH_PORT_NULL;
    mach_port_destroy(mach_task_self(), ready_port);
}

/* ===================================================================
 * Intra-task echo thread (cthread)
 *
 * Receives a message on `port`, sends a reply back on the
 * remote_port embedded in the message header.
 * =================================================================== */

static void *
echo_thread_func(void *arg)
{
    mach_port_t		port = (mach_port_t)(unsigned long)arg;
    bench_recv_buf_t	msg;
    bench_null_msg_t	reply;
    kern_return_t	kr;

    echo_signal_ready();

    for (;;) {
	kr = mach_msg(&msg.head,
		      MACH_RCV_MSG,
		      0,
		      sizeof(msg),
		      port,
		      MACH_MSG_TIMEOUT_NONE,
		      MACH_PORT_NULL);
	if (kr != MACH_MSG_SUCCESS) {
	    /*
	     * Terminal errors mean the bench destroyed the receive port
	     * — exit instead of spinning on mach_msg(RCV) forever and
	     * polluting the next test's scheduling.
	     */
	    if (kr == MACH_RCV_PORT_DIED ||
		kr == MACH_RCV_PORT_CHANGED ||
		kr == MACH_RCV_INVALID_NAME ||
		kr == MACH_RCV_TIMED_OUT)
		break;
	    continue;
	}

	/* Send a minimal reply */
	reply.head.msgh_bits =
	    MACH_MSGH_BITS(MACH_MSG_TYPE_MOVE_SEND_ONCE, 0);
	reply.head.msgh_size	    = sizeof(reply);
	reply.head.msgh_remote_port = msg.head.msgh_remote_port;
	reply.head.msgh_local_port  = MACH_PORT_NULL;
	reply.head.msgh_id	    = msg.head.msgh_id + 100;

	mach_msg(&reply.head,
		 MACH_SEND_MSG | MACH_SEND_HANDOFF,
		 sizeof(reply),
		 0,
		 MACH_PORT_NULL,
		 MACH_MSG_TIMEOUT_NONE,
		 MACH_PORT_NULL);
    }

    return (void *)0;  /* not reached */
}

/* ===================================================================
 * Intra-task RPC benchmark
 *
 * Sends `iters` messages of `send_size` bytes to the echo cthread
 * and waits for the reply each time.
 * =================================================================== */

static void
bench_intra_rpc(const char *label, int send_size, int iters)
{
    cache_snap_t	cs_before = { 0 }, cs_after = { 0 };
    int			cs_ok;
    handoff_snap_t	ho_before = { 0 }, ho_after = { 0 };
    idle_snap_t	id_before = { 0 }, id_after = { 0 };
    int			id_ok = 0;
    int			ho_ok;
    mach_port_t		echo_port, reply_port;
    kern_return_t	kr;
    tvalspec_t		t0, t1;
    int			i;
    bench_recv_buf_t	send_buf;
    bench_recv_buf_t	recv_buf;

    /* Create echo port and reply port */
    kr = mach_port_allocate(mach_task_self(),
			    MACH_PORT_RIGHT_RECEIVE, &echo_port);
    if (kr) { printf("  %s: port alloc failed %d\n", label, kr); return; }

    kr = mach_port_insert_right(mach_task_self(),
				echo_port, echo_port,
				MACH_MSG_TYPE_MAKE_SEND);
    if (kr) { printf("  %s: insert right failed %d\n", label, kr); return; }

    reply_port = mach_reply_port();

    /* Spawn echo thread and wait until it is provably running (SMP-safe). */
    spawn_echo(label, echo_thread_func, echo_port);

    /* Warmup */
    for (i = 0; i < WARMUP_ITERS; i++) {
	send_buf.head.msgh_bits =
	    MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND,
			   MACH_MSG_TYPE_MAKE_SEND_ONCE);
	send_buf.head.msgh_size	      = send_size;
	send_buf.head.msgh_remote_port = echo_port;
	send_buf.head.msgh_local_port  = reply_port;
	send_buf.head.msgh_id	      = 1;

	BENCH_CALL(mach_msg(&send_buf.head, MACH_SEND_MSG | MACH_SEND_HANDOFF, send_size, 0,
		 MACH_PORT_NULL, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL));
	BENCH_CALL(mach_msg(&recv_buf.head, MACH_RCV_MSG, 0, sizeof(recv_buf),
		 reply_port, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL));
    }

    /* Timed run */
    ho_ok = handoff_snap(&ho_before);
    id_ok = idle_snap(&id_before);
    cs_ok = cache_snap(&cs_before);
    get_time(&t0);
    for (i = 0; i < iters; i++) {
	send_buf.head.msgh_bits =
	    MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND,
			   MACH_MSG_TYPE_MAKE_SEND_ONCE);
	send_buf.head.msgh_size	      = send_size;
	send_buf.head.msgh_remote_port = echo_port;
	send_buf.head.msgh_local_port  = reply_port;
	send_buf.head.msgh_id	      = 1;

	BENCH_CALL(mach_msg(&send_buf.head, MACH_SEND_MSG | MACH_SEND_HANDOFF, send_size, 0,
		 MACH_PORT_NULL, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL));
	BENCH_CALL(mach_msg(&recv_buf.head, MACH_RCV_MSG, 0, sizeof(recv_buf),
		 reply_port, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL));
    }
    get_time(&t1);
    cs_ok &= cache_snap(&cs_after);
    ho_ok &= handoff_snap(&ho_after);
    id_ok &= idle_snap(&id_after);

    print_result(label, elapsed_ns(&t0, &t1), iters);
    /*
     * 🔴 ONLY IF BOTH SNAPSHOTS ANSWERED (#569).  cache_snap() returns 0 when
     * host_info refuses and leaves the struct untouched; the print was
     * commented out, so nobody had ever noticed that its input could be
     * whatever was on the stack.  Enabling the line is what made the compiler
     * say so.
     */
    if (cs_ok)
	print_cache_stats(label, &cs_before, &cs_after);
    print_handoff_stats(label, ho_ok, &ho_before, &ho_after);
    print_idle_stats(label, id_ok, &id_before, &id_after);

    /* Cleanup: destroy ports (kills echo thread's receive) */
    mach_port_destroy(mach_task_self(), echo_port);
    mach_port_destroy(mach_task_self(), reply_port);
}

/* ===================================================================
 * Combined-trap (SEND|RCV) echo thread  [#320]
 *
 * MIG-server-style loop: the first iteration only receives; thereafter
 * each iteration SENDS the previous reply AND RECEIVES the next request
 * in a single mach_msg() trap.  The server therefore parks on TH_WAIT
 * between requests, so both peers take the mach_msg combined-message
 * hotpath (the L4-style hand-off) rather than the separate-call DTS path.
 * =================================================================== */

static void *
combined_echo_thread_func(void *arg)
{
    mach_port_t		port = (mach_port_t)(unsigned long)arg;
    bench_recv_buf_t	buf;
    kern_return_t	kr;
    mach_msg_option_t	opt	= MACH_RCV_MSG;	/* first time: receive only */
    mach_msg_size_t	send_sz = 0;

    echo_signal_ready();

    for (;;) {
	kr = mach_msg(&buf.head, opt, send_sz, sizeof(buf), port,
		      MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
	if (kr != MACH_MSG_SUCCESS) {
	    if (kr == MACH_RCV_PORT_DIED  || kr == MACH_RCV_PORT_CHANGED ||
		kr == MACH_RCV_INVALID_NAME || kr == MACH_RCV_TIMED_OUT  ||
		kr == MACH_SEND_INVALID_DEST)
		break;
	    opt = MACH_RCV_MSG; send_sz = 0;	/* resync to a clean receive */
	    continue;
	}

	/*
	 * buf holds a request; buf.head.msgh_remote_port is the client's
	 * send-once reply right.  Turn the buffer into a null reply to it,
	 * then SEND it and RCV the next request in one trap.
	 */
	buf.head.msgh_bits	 = MACH_MSGH_BITS(MACH_MSG_TYPE_MOVE_SEND_ONCE, 0);
	buf.head.msgh_local_port = MACH_PORT_NULL;
	buf.head.msgh_size	 = sizeof(bench_null_msg_t);
	buf.head.msgh_id	+= 100;
	opt	= MACH_SEND_MSG | MACH_RCV_MSG;
	send_sz = sizeof(bench_null_msg_t);
    }
    return (void *)0;
}

/* ===================================================================
 * Combined-trap intra-task RPC benchmark  [#320]
 *
 * The client issues one mach_msg(MACH_SEND_MSG|MACH_RCV_MSG) per round
 * trip (send the request to the echo port, receive the reply on its own
 * reply port) -- exactly what a MIG simpleroutine does.  This is the path
 * that exercises the SMP-safe hotpath (#315); bench_intra_rpc, by using
 * separate send/recv calls, does not.
 * =================================================================== */

static void
bench_combined_rpc(const char *label, int send_size, int iters)
{
    mach_port_t		echo_port, reply_port;
    kern_return_t	kr;
    tvalspec_t		t0, t1;
    int			i;
    bench_recv_buf_t	buf;	/* one buffer: send from it, receive into it */
    handoff_snap_t	ho_before = { 0 }, ho_after = { 0 };
    idle_snap_t	id_before = { 0 }, id_after = { 0 };
    int			id_ok = 0;
    int			ho_ok;

    kr = mach_port_allocate(mach_task_self(),
			    MACH_PORT_RIGHT_RECEIVE, &echo_port);
    if (kr) { printf("  %s: port alloc failed %d\n", label, kr); return; }
    kr = mach_port_insert_right(mach_task_self(), echo_port, echo_port,
				MACH_MSG_TYPE_MAKE_SEND);
    if (kr) { printf("  %s: insert right failed %d\n", label, kr); return; }
    reply_port = mach_reply_port();

    /* Spawn echo thread and wait until it is provably running (SMP-safe). */
    spawn_echo(label, combined_echo_thread_func, echo_port);

    for (i = 0; i < WARMUP_ITERS; i++) {
	buf.head.msgh_bits =
	    MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND,
			   MACH_MSG_TYPE_MAKE_SEND_ONCE);
	buf.head.msgh_size	  = send_size;
	buf.head.msgh_remote_port = echo_port;
	buf.head.msgh_local_port  = reply_port;
	buf.head.msgh_id	  = 1;
	BENCH_CALL(mach_msg(&buf.head, MACH_SEND_MSG | MACH_RCV_MSG, send_size,
		 sizeof(buf), reply_port, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL));
    }

    ho_ok = handoff_snap(&ho_before);

    id_ok = idle_snap(&id_before);
    get_time(&t0);
    for (i = 0; i < iters; i++) {
	buf.head.msgh_bits =
	    MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND,
			   MACH_MSG_TYPE_MAKE_SEND_ONCE);
	buf.head.msgh_size	  = send_size;
	buf.head.msgh_remote_port = echo_port;
	buf.head.msgh_local_port  = reply_port;
	buf.head.msgh_id	  = 1;
	BENCH_CALL(mach_msg(&buf.head, MACH_SEND_MSG | MACH_RCV_MSG, send_size,
		 sizeof(buf), reply_port, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL));
    }
    get_time(&t1);
    ho_ok &= handoff_snap(&ho_after);
    id_ok &= idle_snap(&id_after);

    print_result(label, elapsed_ns(&t0, &t1), iters);
    print_handoff_stats(label, ho_ok, &ho_before, &ho_after);
    print_idle_stats(label, id_ok, &id_before, &id_after);

    mach_port_destroy(mach_task_self(), echo_port);
    mach_port_destroy(mach_task_self(), reply_port);
}

/* ===================================================================
 * Inter-task: child echo entry point
 *
 * This function runs in the CHILD task.  It must not call any
 * MIG routine (bootstrap_ports, clock_get_time, etc.) — only raw
 * mach_msg() which is a direct syscall wrapper.
 *
 * Port names CHILD_RECV_NAME and CHILD_SEND_NAME are inserted
 * into the child's IPC space by the parent before thread resume.
 * =================================================================== */

static void __attribute__((noreturn, used))
child_echo_entry(void)
{
    bench_recv_buf_t	msg;
    bench_null_msg_t	reply;

    for (;;) {
	mach_msg(&msg.head,
		 MACH_RCV_MSG,
		 0,
		 sizeof(msg),
		 CHILD_RECV_NAME,
		 MACH_MSG_TIMEOUT_NONE,
		 MACH_PORT_NULL);

	reply.head.msgh_bits =
	    MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0);
	reply.head.msgh_size	    = sizeof(reply);
	reply.head.msgh_remote_port = CHILD_SEND_NAME;
	reply.head.msgh_local_port  = MACH_PORT_NULL;
	reply.head.msgh_id	    = msg.head.msgh_id + 100;

	mach_msg(&reply.head,
		 MACH_SEND_MSG | MACH_SEND_HANDOFF,
		 sizeof(reply),
		 0,
		 MACH_PORT_NULL,
		 MACH_MSG_TIMEOUT_NONE,
		 MACH_PORT_NULL);
    }
}

/* ===================================================================
 * An echo child: a task of its own, with one thread in child_echo_entry()
 *
 * The setup bench_inter_rpc() has always done, taken out of it so that the
 * concurrent inter-task suite (#446) starts its children the same way.
 * task_create(inherit_memory=TRUE) gives the child a COW copy of this address
 * space, so child_echo_entry() is at the same address there.  The child
 * receives on `to_child' (CHILD_RECV_NAME in its space) and answers on
 * `to_parent' (CHILD_SEND_NAME).
 * =================================================================== */

typedef struct {
    mach_port_t	task;
    mach_port_t	thread;
    mach_port_t	to_child;	/* our send right; the child holds the receive */
    mach_port_t	to_parent;	/* our receive right, for the child's answers */
} echo_child_t;

/*
 * 0 when the child's thread is running in `entry'.  On a failure, says which
 * step under `label' and returns -1, leaving what it took, as
 * bench_inter_rpc() always has.  #777's suites start children of their own
 * kinds the same way: a consumer, and a server for several clients.
 */
static int
child_start(const char *label, echo_child_t *c, void (*entry)(void))
{
    kern_return_t		kr;
    vm_offset_t			child_stack;

    /*
     * Step 1: Allocate ports.
     * to_child: parent will move the receive right to child.
     * to_parent: parent keeps the receive right for replies.
     */
    kr = mach_port_allocate(mach_task_self(),
			    MACH_PORT_RIGHT_RECEIVE,
			    &c->to_child);
    if (kr) { printf("  %s: alloc child_recv failed %d\n", label, kr); return -1; }

    /* Create a send right for parent to keep */
    kr = mach_port_insert_right(mach_task_self(),
				c->to_child, c->to_child,
				MACH_MSG_TYPE_MAKE_SEND);
    if (kr) { printf("  %s: insert send right failed %d\n", label, kr); return -1; }

    kr = mach_port_allocate(mach_task_self(),
			    MACH_PORT_RIGHT_RECEIVE,
			    &c->to_parent);
    if (kr) { printf("  %s: alloc parent_recv failed %d\n", label, kr); return -1; }

    /* Send right for to_parent (will give to child) */
    kr = mach_port_insert_right(mach_task_self(),
				c->to_parent, c->to_parent,
				MACH_MSG_TYPE_MAKE_SEND);
    if (kr) { printf("  %s: insert parent send right failed %d\n", label, kr); return -1; }

    /*
     * Step 2: Create child task.
     * inherit_memory=TRUE: child gets a COW copy of our address space,
     * so child_echo_entry() code is available at the same address.
     */
    kr = task_create(mach_task_self(),
		     (ledger_port_array_t)0, 0,
		     TRUE,  /* inherit memory */
		     &c->task);
    if (kr) { printf("  %s: task_create failed %d\n", label, kr); return -1; }

    /*
     * Step 3: Allocate stack in the child task's address space.
     */
    child_stack = 0;
    kr = vm_allocate(c->task, &child_stack, CHILD_STACK_SIZE, TRUE);
    if (kr) { printf("  %s: child stack alloc failed %d\n", label, kr); return -1; }

    /*
     * Step 4: Insert port rights into child's IPC space.
     *
     * CHILD_RECV_NAME: receive right — child receives benchmark
     *                  messages on this port.
     * CHILD_SEND_NAME: send right — child sends replies to parent
     *                  on this port.
     */
    kr = mach_port_insert_right(c->task,
				CHILD_RECV_NAME,
				c->to_child,
				MACH_MSG_TYPE_MOVE_RECEIVE);
    if (kr) { printf("  %s: insert child recv failed %d\n", label, kr); return -1; }
    /* Parent lost the receive right; still has send right */

    kr = mach_port_insert_right(c->task,
				CHILD_SEND_NAME,
				c->to_parent,
				MACH_MSG_TYPE_COPY_SEND);
    if (kr) { printf("  %s: insert child send failed %d\n", label, kr); return -1; }

    /*
     * Step 5: Create thread in child and give it a pc and a stack.
     */
    kr = thread_create(c->task, &c->thread);
    if (kr) { printf("  %s: thread_create failed %d\n", label, kr); return -1; }

    kr = bench_child_thread_start(c->thread, entry,
				  child_stack + CHILD_STACK_SIZE);
    if (kr) { printf("  %s: child thread start failed %d\n", label, kr); return -1; }

    /*
     * Step 6: Start child thread.
     */
    kr = thread_resume(c->thread);
    if (kr) { printf("  %s: thread_resume failed %d\n", label, kr); return -1; }

    return 0;
}

/* The echo child of inter, isweep and icc. */
static int
echo_child_start(const char *label, echo_child_t *c)
{
    return child_start(label, c, child_echo_entry);
}

/*
 * Destroy the child task, and the rights this task kept to it.
 */
static void
echo_child_stop(echo_child_t *c)
{
    task_terminate(c->task);
    mach_port_deallocate(mach_task_self(), c->thread);
    mach_port_deallocate(mach_task_self(), c->task);
    mach_port_destroy(mach_task_self(), c->to_child);
    mach_port_destroy(mach_task_self(), c->to_parent);
}

/* ===================================================================
 * Inter-task RPC benchmark
 *
 * Starts an echo child (above) and measures round-trip IPC latency to it.
 * =================================================================== */

static void
bench_inter_rpc(const char *label, int send_size, int iters)
{
    cache_snap_t		cs_before = { 0 }, cs_after = { 0 };
    int			cs_ok;
    handoff_snap_t		ho_before = { 0 }, ho_after = { 0 };
    idle_snap_t		id_before = { 0 }, id_after = { 0 };
    int			id_ok = 0;
    int			ho_ok;
    echo_child_t		child;
    tvalspec_t			t0, t1;
    int				i;
    bench_recv_buf_t		send_buf;
    bench_recv_buf_t		recv_buf;

    /*
     * Steps 1 to 6: the child, its ports and its running thread.
     */
    if (echo_child_start(label, &child) != 0)
	return;

    /* Let child settle */
    thread_switch(MACH_PORT_NULL, SWITCH_OPTION_DEPRESS, 10);

    /*
     * Step 7: Warmup.
     */
    for (i = 0; i < WARMUP_ITERS; i++) {
	send_buf.head.msgh_bits =
	    MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0);
	send_buf.head.msgh_size	      = send_size;
	send_buf.head.msgh_remote_port = child.to_child;
	send_buf.head.msgh_local_port  = MACH_PORT_NULL;
	send_buf.head.msgh_id	      = 1;

	BENCH_CALL(mach_msg(&send_buf.head, MACH_SEND_MSG | MACH_SEND_HANDOFF, send_size, 0,
		 MACH_PORT_NULL, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL));
	BENCH_CALL(mach_msg(&recv_buf.head, MACH_RCV_MSG, 0, sizeof(recv_buf),
		 child.to_parent, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL));
    }

    /*
     * Step 8: Timed run.
     */
    ho_ok = handoff_snap(&ho_before);
    id_ok = idle_snap(&id_before);
    cs_ok = cache_snap(&cs_before);
    get_time(&t0);
    for (i = 0; i < iters; i++) {
	send_buf.head.msgh_bits =
	    MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0);
	send_buf.head.msgh_size	      = send_size;
	send_buf.head.msgh_remote_port = child.to_child;
	send_buf.head.msgh_local_port  = MACH_PORT_NULL;
	send_buf.head.msgh_id	      = 1;

	BENCH_CALL(mach_msg(&send_buf.head, MACH_SEND_MSG | MACH_SEND_HANDOFF, send_size, 0,
		 MACH_PORT_NULL, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL));
	BENCH_CALL(mach_msg(&recv_buf.head, MACH_RCV_MSG, 0, sizeof(recv_buf),
		 child.to_parent, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL));
    }
    get_time(&t1);
    cs_ok &= cache_snap(&cs_after);
    ho_ok &= handoff_snap(&ho_after);
    id_ok &= idle_snap(&id_after);

    print_result(label, elapsed_ns(&t0, &t1), iters);
    /*
     * 🔴 ONLY IF BOTH SNAPSHOTS ANSWERED (#569).  cache_snap() returns 0 when
     * host_info refuses and leaves the struct untouched; the print was
     * commented out, so nobody had ever noticed that its input could be
     * whatever was on the stack.  Enabling the line is what made the compiler
     * say so.
     */
    if (cs_ok)
	print_cache_stats(label, &cs_before, &cs_after);
    print_handoff_stats(label, ho_ok, &ho_before, &ho_after);
    print_idle_stats(label, id_ok, &id_before, &id_after);

    /*
     * Step 9: Cleanup — destroy the child task.
     */
    echo_child_stop(&child);
}

/* ===================================================================
 * Inter-task RPC swept by size, repeated inside one boot (#446)
 *
 * THE QUESTION: is a message SIZE slow, or is the BOOT slow?
 *
 * The four-size inter table cannot answer it.  #446 measured eleven boots
 * of this path and found it bimodal, the fast mode appearing twice in the
 * eleven with a 27% gap to the median -- so "1024B read high on three boots
 * out of three" is three draws from a distribution whose slow mode is the
 * common one, and the same three boots would be unremarkable under a model
 * where the size means nothing at all.  Adding boots dilutes that slowly and
 * expensively: the lottery is decided once per boot, so a boot buys ONE
 * sample of it no matter how many iterations the row averages over.
 *
 * So the control goes INSIDE the boot.  Every size is measured REPS times in
 * the one boot, which holds the clock, the governor, the bundle and the
 * scheduler's history identical across the repeats by construction rather
 * than by assertion -- the four axes a cross-boot comparison has to name are
 * not even variables here.  Neighbours 768B and 1280B bracket the size under
 * suspicion, so a threshold has something to be a threshold BETWEEN.
 *
 * The two outcomes are different pictures, which is what makes this a
 * measurement and not another sample:
 *
 *   - a size that is intrinsically slow reads slow in EVERY repeat, and its
 *     neighbours read fast in every repeat -- a step that stays put;
 *   - a placement lottery scatters -- the same size reads fast in one repeat
 *     and slow in the next, and which size is high moves between repeats.
 *
 * ⚠️ Each measurement builds and tears down its own child task, so a repeat
 * is a fresh draw of whatever the placement decides, not a warm re-run of
 * the previous one.  That is deliberate: the thing under suspicion IS what a
 * fresh pair gets placed on.  It also means this suite creates one task per
 * row, which is why it is asked for by name and is not part of `all'.
 * =================================================================== */

#define	ISWEEP_REPS	3

static void
bench_inter_sweep(int iters)
{
    /*
     * Payload bytes, not message bytes: the label says what the caller
     * asked to send, and the header is added below the way every other
     * inter row adds it (sizeof(bench_1024_msg_t) is header + 1024).
     * 0 is the null RPC, the anchor the rest is read against.
     */
    static const struct {
	int		payload;
	const char	*label;
    } sizes[] = {
	{    0, "payload    0B (null)" },
	{   64, "payload   64B" },
	{  128, "payload  128B" },
	{  256, "payload  256B" },
	{  512, "payload  512B" },
	{  768, "payload  768B" },
	{ 1024, "payload 1024B" },
	{ 1280, "payload 1280B" },
	{ 1536, "payload 1536B" },
	{ 2048, "payload 2048B" },
	{ 3072, "payload 3072B" },
	{ 4096, "payload 4096B" },
    };
    const int	nsizes = (int)(sizeof(sizes) / sizeof(sizes[0]));
    int		rep, i;

    for (rep = 1; rep <= ISWEEP_REPS; rep++) {
	printf("  -- repeat %d of %d --\n", rep, ISWEEP_REPS);
	for (i = 0; i < nsizes; i++) {
	    bench_inter_rpc(sizes[i].label,
			    (int)sizeof(mach_msg_header_t) + sizes[i].payload,
			    iters);
	}
    }
}

/* ===================================================================
 * #558: task_create and task_terminate, concurrently, and nothing else
 *
 * THE DEFECT this exists to provoke: `pmap_destroy()' reaches `pv_remove()'
 * through its own page tables, so it rewrites the pv list of every page those
 * tables map -- pages belonging to arbitrary VM objects, none of them locked.
 * The readers of those same lists (`pmap_page_protect()' from the copy-on-write
 * path) hold the page's OBJECT lock. Two different locks, so no exclusion.
 * Underneath both, `pv_free_list' is a plain global push/pop with no lock and
 * no atomics, so two processors can be handed the same entry.
 *
 * ❌ WHY THE OTHER SUITES DO NOT PROVOKE IT, which is the point of this one.
 * `bench_inter_rpc()' terminates its child and creates the next from ONE
 * thread, in sequence -- and sequential code does not race with itself. Its
 * only overlap is accidental: the dying child's last reference dropped on
 * another processor while this thread is already inside the next fork. Forty
 * boots at `-smp 4', twenty under TCG and twenty under KVM, with `isweep'
 * doing 36 create/destroy pairs per boot instead of four, produced **nothing**.
 * That is not a rate for the defect; it is the shape of the workload.
 *
 * 🔑 So here the overlap IS the test. Every thread is a forker and a destroyer
 * at once, and they all fork from THIS task, so all of them walk the pv lists
 * of the same pages at the same time. No IPC, no child threads, no ports
 * beyond the task port each iteration must release: the shortest path from
 * `task_create()' to `vm_map_fork()' to `pmap_page_protect()', which is
 * exactly the backtrace in the crash report.
 *
 * ⚠️ THE REGION IS NOT DECORATION. An address space with nothing resident in
 * it is forked without `vm_map_fork()' ever reaching a page that has pv
 * entries, and then this provokes nothing while looking busy. The pages are
 * touched so they are resident and indexed.
 * =================================================================== */

/*
 * 🔑 THE WATCHDOG, NOT THE WORK, IS WHAT A BOOT COSTS. Measured on the first
 * run: 1000 concurrent fork-and-destroy pairs take 161 ms, or 161 us each, in
 * a boot whose watchdog is two minutes. Twenty boots of the old workload bought
 * 20,000 forks and seventy minutes; one boot buys 100,000 in sixteen seconds.
 * So the pressure goes here rather than into the boot count -- boots still have
 * their own value, since each one re-rolls the initial conditions a race may
 * depend on, but they are the expensive axis and no longer the only one.
 *
 * ⚠️ MORE THREADS THAN PROCESSORS ON PURPOSE. Eight workers on four CPUs get
 * preempted in the middle of a task_create, which widens the windows this is
 * hunting instead of narrowing them; four would let each worker run its
 * operation to completion far more often.
 */
#ifndef	FORKRACE_THREADS
#define FORKRACE_THREADS	8
#endif
#ifndef	FORKRACE_ITERS
#define FORKRACE_ITERS		12500
#endif
/*
 * 🔥 CHILDREN THAT RUN, AND HOW MANY ARE ALIVE AT ONCE (#558).
 *
 * Zero is the suite above: fork, terminate, release, and the child never runs.
 * That shape forks hard and provokes ALMOST NO pv traffic, which took eight
 * boots with the index's locks ablated to notice: a task that never runs never
 * faults, so its pmap holds no mappings, so `pmap_destroy()' has nothing to
 * take out of any pv list.  The only list long enough to walk was this task's
 * own, and the concurrent REMOVER the defect needs was not there at all.
 *
 * With a count, each worker keeps that many children ALIVE, each with a thread
 * reading the shared region.  Every page of the region then carries one pv
 * entry per living child -- lists of tens rather than of one -- and retiring a
 * child drives pmap_destroy() through all of them while the other children are
 * still faulting them in and every worker's next task_create() is walking the
 * same lists to write-protect them.  Reader, writer and allocator on the same
 * lists at the same time, which is the crash's shape.
 *
 * ⚠️ A child costs far more than a bare fork (a stack, a thread, its faults),
 * so the iteration count belongs lower when this is on -- both are cache
 * variables for that reason.
 */
#ifndef	FORKRACE_LIVE
#define FORKRACE_LIVE		0
#endif
#define FORKRACE_REGION		(1024 * 1024)
#define FORKRACE_PAGE		4096

typedef struct {
    int		iters;
    unsigned	made;
    unsigned	refused;
    pthread_t	th;
} forkrace_worker_t;

#if	FORKRACE_LIVE > 0
/*
 * The region the children read.  Written once before any of them exists, and
 * inherited by every child at the same address -- task_create(inherit_memory)
 * copies the address space, so a global holds for the child what it held for
 * the parent, which is the same property child_echo_entry() relies on.
 */
static vm_offset_t	forkrace_region_addr;

/*
 * READ, never write.  A write would copy the page and END the sharing this is
 * building: the point is many pmaps pointing at the SAME physical page, which
 * is what makes a pv list long.
 */
/*
 * 🔴 A CHILD ENDS BY ITSELF, and the first version did not.
 *
 * It read the region for ever and waited to be retired.  The run then reached
 * "Benchmark complete" and the machine stayed busy until the watchdog closed
 * it -- census passes pinned, resets climbing -- so the boot never reached an
 * end the harness recognises.  Whatever the reason a child outlived its
 * retirement, a workload that cannot finish cannot be measured, and a backstop
 * that costs a counter is cheaper than a campaign of runs nobody can classify.
 *
 * The parent still retires them; this is what happens when that is not enough.
 */
#define FORKRACE_CHILD_PASSES	200

static void
forkrace_child_entry(void)
{
    volatile const char	*p = (volatile const char *) forkrace_region_addr;
    unsigned long	 off;
    int			 pass;

    /*
     * The task's own libmach state before any RPC, as every child in
     * flipc2_bench_inter.c has.  This child inherited the parent's memory, and
     * with it the parent's hand-over to libpthreads: the task_terminate() below
     * looked its reply port up through pthread_self(), which on this raw stack
     * is garbage, and the child died there of EXC_BAD_ACCESS instead of ending
     * by itself -- 16 children in 16, at 1.4 GHz and at 4.3 GHz.  The task name
     * it would have sent to was the parent's too (#645).
     */
    mach_task_self_init();

    for (pass = 0; pass < FORKRACE_CHILD_PASSES; pass++) {
	for (off = 0; off < FORKRACE_REGION; off += FORKRACE_PAGE)
	    (void) p[off];

	/*
	 * Sleep between passes rather than spin: thirty-odd children spinning
	 * on four processors would starve the forkers, and it is the forkers
	 * that drive the walks this is hunting.
	 */
	(void) thread_switch(MACH_PORT_NULL, SWITCH_OPTION_WAIT, 20);
    }

    (void) task_terminate(mach_task_self());
    for (;;)
	(void) thread_switch(MACH_PORT_NULL, SWITCH_OPTION_WAIT, 1000);
}

/* One live child: a task, a stack, a thread reading the region.  Answers
 * whether it was made, and leaves only the TASK right held. */
static int
forkrace_spawn_live(mach_port_t *out)
{
    mach_port_t		task, thread;
    vm_offset_t		stack = 0;
    kern_return_t	kr;

    kr = task_create(mach_task_self(), (ledger_port_array_t)0, 0, TRUE, &task);
    if (kr != KERN_SUCCESS)
	return 0;

    kr = vm_allocate(task, &stack, CHILD_STACK_SIZE, TRUE);
    if (kr != KERN_SUCCESS)
	goto undo_task;

    kr = thread_create(task, &thread);
    if (kr != KERN_SUCCESS)
	goto undo_task;

    kr = bench_child_thread_start(thread, forkrace_child_entry,
				  stack + CHILD_STACK_SIZE);
    if (kr != KERN_SUCCESS)
	goto undo_thread;

    kr = thread_resume(thread);
    if (kr != KERN_SUCCESS)
	goto undo_thread;

    /* 🔴 The thread right is not needed once it is running, and a right this
     * loop keeps thousands of times is a leak that stops the next task. */
    (void) mach_port_deallocate(mach_task_self(), thread);
    *out = task;
    return 1;

undo_thread:
    (void) mach_port_deallocate(mach_task_self(), thread);
undo_task:
    (void) task_terminate(task);
    (void) mach_port_deallocate(mach_task_self(), task);
    return 0;
}

static void
forkrace_retire(mach_port_t task)
{
    (void) task_terminate(task);
    (void) mach_port_deallocate(mach_task_self(), task);
}
#endif	/* FORKRACE_LIVE > 0 */

static void *
forkrace_worker_func(void *arg)
{
    forkrace_worker_t	*w = (forkrace_worker_t *)arg;
    int			 i;

#if	FORKRACE_LIVE > 0
    mach_port_t		live[FORKRACE_LIVE];
    int			held = 0, oldest = 0;

    for (i = 0; i < w->iters; i++) {
	mach_port_t	child;

	if (!forkrace_spawn_live(&child)) {
	    w->refused++;
	    continue;
	}
	w->made++;

	if (held < FORKRACE_LIVE) {
	    live[held++] = child;
	    continue;
	}

	/*
	 * The ring is full: the oldest child dies while this one is starting
	 * to fault the same pages in, and every other worker is walking those
	 * lists too.
	 */
	{
	    mach_port_t	retire = live[oldest];

	    live[oldest] = child;
	    oldest = (oldest + 1) % FORKRACE_LIVE;
	    forkrace_retire(retire);
	}
    }

    while (held-- > 0)
	forkrace_retire(live[held]);

    return (void *) 0;
#else
    for (i = 0; i < w->iters; i++) {
	mach_port_t	child;
	kern_return_t	kr;

	kr = task_create(mach_task_self(), (ledger_port_array_t)0, 0,
			 TRUE, &child);
	if (kr != KERN_SUCCESS) {
	    w->refused++;
	    continue;
	}
	w->made++;

	(void) task_terminate(child);

	/*
	 * 🔴 The right is released, and it is not housekeeping here: the LAST
	 * reference is what carries the map to vm_map_deallocate() and so to
	 * pmap_destroy(). Leaking it would leave every child alive and this
	 * suite would fork a thousand tasks and destroy none of them.
	 */
	(void) mach_port_deallocate(mach_task_self(), child);
    }
    return (void *) 0;
#endif	/* FORKRACE_LIVE > 0 */
}

/*
 * 🔴 A HEARTBEAT, BECAUSE "IT HUNG" IS NOT A RESULT.
 *
 * The totals are printed after the join, so a run that wedges prints nothing
 * at all -- and then "wedged" carries no number, which makes "a resource ran
 * out at a fixed count" indistinguishable from "a race caught it somewhere
 * random".  Those want different fixes.
 *
 * The counters are read without synchronisation on purpose: they are aligned
 * words this only ever reads, a stale value costs a heartbeat's accuracy and
 * nothing else, and taking a lock here would serialise the very concurrency
 * the suite exists to create.
 *
 * Printing only on change keeps a wedge from filling the log, and five
 * unchanged seconds is reported once, with the count: that line is the whole
 * diagnostic value of a run that never finishes.
 *
 * 🔥 ITS OWN THREAD, AND IT SLEEPS (#584).  This was a loop in the suite's
 * thread around thread_switch(..., DEPRESS, 1000), which is a second only
 * while something else is runnable.  When all eight workers were inside the
 * kernel at once nothing was, and "five rounds" passed in no time: 11 of the
 * 12 STALLED lines of #558's hunt were followed by the totals of a run that
 * had finished.  SWITCH_OPTION_WAIT sleeps for real, and in a thread of its
 * own the suite's thread can simply join -- so t1 is taken the moment the
 * last worker ends, not when a heartbeat happens to look.  And it asks as
 * little of the kernel as a heartbeat can: one trap and a timer, no futex
 * and no clock server, because it exists to speak when the kernel is broken.
 */
typedef struct {
    forkrace_worker_t	*w;
    volatile int	 done;
} forkrace_watch_t;

static void *
forkrace_watchdog(void *arg)
{
    forkrace_watch_t	*wd = (forkrace_watch_t *)arg;
    unsigned		 last = 0, still = 0;
    tvalspec_t		 seen, now;

    get_time(&seen);
    for (;;) {
	unsigned	n = 0;
	int		k, running = 0;

	thread_switch(MACH_PORT_NULL, SWITCH_OPTION_WAIT, 1000);
	if (wd->done)
	    break;

	for (k = 0; k < FORKRACE_THREADS; k++) {
	    n += wd->w[k].made + wd->w[k].refused;
	    if ((int)(wd->w[k].made + wd->w[k].refused) < wd->w[k].iters)
		running = 1;
	}

	if (n != last) {
	    printf("  ... %u of %d\n", n, FORKRACE_THREADS * FORKRACE_ITERS);
	    last = n;
	    still = 0;
	    get_time(&seen);
	} else if (running && ++still == 5) {
	    get_time(&now);
	    printf("  !!! STALLED at %u of %d — no progress for %llu ms; the "
		   "totals below come only if it resumes\n", n,
		   FORKRACE_THREADS * FORKRACE_ITERS,
		   elapsed_ns(&seen, &now) / 1000000);
	    break;
	}
    }
    return (void *) 0;
}

static void
bench_forkrace(void)
{
    forkrace_worker_t	w[FORKRACE_THREADS];
    vm_offset_t		region = 0;
    kern_return_t	kr;
    tvalspec_t		t0, t1;
    unsigned		made = 0, refused = 0;
    unsigned long	off;
    int			i, watching;
    forkrace_watch_t	watch;
    pthread_t		watch_th;

    kr = vm_allocate(mach_task_self(), &region, FORKRACE_REGION, TRUE);
    if (kr != KERN_SUCCESS) {
	printf("  forkrace: region alloc failed %d — not run\n", kr);
	return;
    }
    for (off = 0; off < FORKRACE_REGION; off += FORKRACE_PAGE)
	((volatile char *) region)[off] = 1;

#if	FORKRACE_LIVE > 0
    /* Before any child exists, so every one of them inherits it. */
    forkrace_region_addr = region;
#endif

    for (i = 0; i < FORKRACE_THREADS; i++) {
	w[i].iters = FORKRACE_ITERS;
	w[i].made = 0;
	w[i].refused = 0;
    }

    get_time(&t0);
    for (i = 0; i < FORKRACE_THREADS; i++)
	pthread_create(&w[i].th, NULL, forkrace_worker_func, &w[i]);

    watch.w = w;
    watch.done = 0;
    watching = pthread_create(&watch_th, NULL, forkrace_watchdog, &watch) == 0;
    if (!watching)
	printf("  forkrace: no heartbeat thread -- a wedge will be silent\n");

    for (i = 0; i < FORKRACE_THREADS; i++)
	pthread_join(w[i].th, NULL);
    get_time(&t1);

    /* After t1: the heartbeat's last sleep is not part of the figure. */
    watch.done = 1;
    if (watching)
	pthread_join(watch_th, NULL);

    for (i = 0; i < FORKRACE_THREADS; i++) {
	made += w[i].made;
	refused += w[i].refused;
    }

    /*
     * The count is a PRESENCE control: a suite that forked nothing because
     * task_create refused every time would otherwise read exactly like a
     * suite that forked a thousand times and found no defect.
     */
    /*
     * ⚠️ The live count is part of the line because it changes what the run
     * MEANS: with zero the children never run and the pv lists stay one entry
     * long, which is a different experiment wearing the same name.
     */
    printf("  %d threads x %d iters over %d KB, %d live children each: "
	   "%u forked and destroyed, %u refused, %llu us\n",
	   FORKRACE_THREADS, FORKRACE_ITERS, FORKRACE_REGION / 1024,
	   FORKRACE_LIVE, made, refused, elapsed_ns(&t0, &t1) / 1000);

    (void) vm_deallocate(mach_task_self(), region, FORKRACE_REGION);
}

/* ===================================================================
 * Slow-path receive benchmark
 *
 * Guarantees the continuation path is exercised on every iteration.
 *
 * On NCPUS=1, a thread_switch(YIELD) before each send forces the echo
 * thread to run first, call mach_msg_receive, and block (no message
 * pending).  When the sender then sends, the kernel must wake up the
 * blocked receiver — this is the exact path where mach_msg_receive_
 * continue fires instead of restoring callee-saved registers.
 *
 * Comparing this number against bench_intra_rpc (where the receiver
 * may find the message already queued) isolates the slow-path cost.
 * The difference between builds with and without continuations shows
 * the continuation benefit directly.
 * =================================================================== */

/*
 * Echo thread used by the slow-path benchmark.
 * Identical to echo_thread_func but name distinguishes it for clarity.
 */
static void *
slow_echo_thread_func(void *arg)
{
    mach_port_t		port = (mach_port_t)(unsigned long)arg;
    bench_recv_buf_t	msg;
    bench_null_msg_t	reply;
    kern_return_t	kr;

    echo_signal_ready();

    for (;;) {
	kr = mach_msg(&msg.head,
		      MACH_RCV_MSG,
		      0,
		      sizeof(msg),
		      port,
		      MACH_MSG_TIMEOUT_NONE,
		      MACH_PORT_NULL);
	if (kr != MACH_MSG_SUCCESS) {
	    /*
	     * Terminal errors mean the bench destroyed the receive port
	     * — exit instead of spinning on mach_msg(RCV) forever and
	     * polluting the next test's scheduling.
	     */
	    if (kr == MACH_RCV_PORT_DIED ||
		kr == MACH_RCV_PORT_CHANGED ||
		kr == MACH_RCV_INVALID_NAME ||
		kr == MACH_RCV_TIMED_OUT)
		break;
	    continue;
	}

	reply.head.msgh_bits =
	    MACH_MSGH_BITS(MACH_MSG_TYPE_MOVE_SEND_ONCE, 0);
	reply.head.msgh_size	    = sizeof(reply);
	reply.head.msgh_remote_port = msg.head.msgh_remote_port;
	reply.head.msgh_local_port  = MACH_PORT_NULL;
	reply.head.msgh_id	    = msg.head.msgh_id + 100;

	mach_msg(&reply.head,
		 MACH_SEND_MSG | MACH_SEND_HANDOFF,
		 sizeof(reply),
		 0,
		 MACH_PORT_NULL,
		 MACH_MSG_TIMEOUT_NONE,
		 MACH_PORT_NULL);
    }
    return (void *)0;
}

/*
 * bench_slow_receive:
 *
 * Measures wakeup-from-blocked latency.  Before each send, yields the
 * CPU so the echo thread runs and enters mach_msg_receive (blocking).
 * The measured time is: yield + send + wakeup-via-continuation +
 * echo-reply + receive-reply.
 *
 * The yield overhead is small (~0.1 us) and constant across builds.
 * The wakeup cost is what changes.  This said that with continuations
 * the receiver "resumes without restoring callee-saved registers (~50-100
 * cycles faster than without)", and nothing measured it.  Measured when
 * x86-64 first honoured them (#771; omen, KVM, release, phase table and
 * fifteen boots per arm): the receive's time on the processor did not
 * move (+5 to +14 cycles in about 2750), and the whole null RPC got
 * slower, 1.669 us to 1.863, until the return through the frame took
 * SYSRET instead of iretq (1.700).  A continuation by itself saves
 * nothing here; what it makes possible -- no kernel stack for a parked
 * thread, and the stack handed to the receiver instead of a full switch
 * -- is #772's to measure.
 */
static void
bench_slow_receive(const char *label, int send_size, int iters)
{
    mach_port_t		echo_port, reply_port;
    kern_return_t	kr;
    tvalspec_t		t0, t1;
    int			i;
    bench_recv_buf_t	send_buf;
    bench_recv_buf_t	recv_buf;

    kr = mach_port_allocate(mach_task_self(),
			    MACH_PORT_RIGHT_RECEIVE, &echo_port);
    if (kr) { printf("  %s: port alloc failed %d\n", label, kr); return; }

    kr = mach_port_insert_right(mach_task_self(),
				echo_port, echo_port,
				MACH_MSG_TYPE_MAKE_SEND);
    if (kr) { printf("  %s: insert right failed %d\n", label, kr); return; }

    reply_port = mach_reply_port();

    /* Spawn echo thread and wait until it is provably running (SMP-safe). */
    spawn_echo(label, slow_echo_thread_func, echo_port);

    /* Warmup.  (The old per-iteration thread_switch(YIELD) here assumed UP
     * "echo is now blocked" semantics; on SMP it is unachievable and only
     * added a busy-yield spin, so it is gone — Mach queues the message and
     * the echo thread services it regardless of where it is.) */
    for (i = 0; i < WARMUP_ITERS; i++) {
	send_buf.head.msgh_bits =
	    MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND,
			   MACH_MSG_TYPE_MAKE_SEND_ONCE);
	send_buf.head.msgh_size	      = send_size;
	send_buf.head.msgh_remote_port = echo_port;
	send_buf.head.msgh_local_port  = reply_port;
	send_buf.head.msgh_id	      = 1;

	BENCH_CALL(mach_msg(&send_buf.head, MACH_SEND_MSG | MACH_SEND_HANDOFF, send_size, 0,
		 MACH_PORT_NULL, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL));
	BENCH_CALL(mach_msg(&recv_buf.head, MACH_RCV_MSG, 0, sizeof(recv_buf),
		 reply_port, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL));
    }

    /* Timed run */
    get_time(&t0);
    for (i = 0; i < iters; i++) {
	send_buf.head.msgh_bits =
	    MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND,
			   MACH_MSG_TYPE_MAKE_SEND_ONCE);
	send_buf.head.msgh_size	      = send_size;
	send_buf.head.msgh_remote_port = echo_port;
	send_buf.head.msgh_local_port  = reply_port;
	send_buf.head.msgh_id	      = 1;

	/* Send wakes the blocked echo thread — continuation fires here */
	BENCH_CALL(mach_msg(&send_buf.head, MACH_SEND_MSG | MACH_SEND_HANDOFF, send_size, 0,
		 MACH_PORT_NULL, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL));

	BENCH_CALL(mach_msg(&recv_buf.head, MACH_RCV_MSG, 0, sizeof(recv_buf),
		 reply_port, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL));
    }
    get_time(&t1);

    print_result(label, elapsed_ns(&t0, &t1), iters);

    mach_port_destroy(mach_task_self(), echo_port);
    mach_port_destroy(mach_task_self(), reply_port);
}

/* ===================================================================
 * Port-operation benchmarks
 * =================================================================== */

static void
bench_port_alloc_destroy(int iters)
{
    tvalspec_t		t0, t1;
    mach_port_t		port;
    int			i;

    /* Warmup */
    for (i = 0; i < WARMUP_ITERS; i++) {
	mach_port_allocate(mach_task_self(),
			   MACH_PORT_RIGHT_RECEIVE, &port);
	mach_port_destroy(mach_task_self(), port);
    }

    get_time(&t0);
    for (i = 0; i < iters; i++) {
	mach_port_allocate(mach_task_self(),
			   MACH_PORT_RIGHT_RECEIVE, &port);
	mach_port_destroy(mach_task_self(), port);
    }
    get_time(&t1);

    print_result("port alloc + destroy", elapsed_ns(&t0, &t1), iters);
}

static void
bench_port_names(int iters)
{
    tvalspec_t			t0, t1;
    mach_port_array_t		names;
    mach_msg_type_number_t	names_count;
    mach_port_type_array_t	types;
    mach_msg_type_number_t	types_count;
    int				i;

    /* Warmup */
    for (i = 0; i < WARMUP_ITERS; i++) {
	mach_port_names(mach_task_self(),
			&names, &names_count,
			&types, &types_count);
	vm_deallocate(mach_task_self(), (vm_offset_t)names,
		      names_count * sizeof(*names));
	vm_deallocate(mach_task_self(), (vm_offset_t)types,
		      types_count * sizeof(*types));
    }

    get_time(&t0);
    for (i = 0; i < iters; i++) {
	mach_port_names(mach_task_self(),
			&names, &names_count,
			&types, &types_count);
	vm_deallocate(mach_task_self(), (vm_offset_t)names,
		      names_count * sizeof(*names));
	vm_deallocate(mach_task_self(), (vm_offset_t)types,
		      types_count * sizeof(*types));
    }
    get_time(&t1);

    print_result("mach_port_names()", elapsed_ns(&t0, &t1), iters);
}

/* ===================================================================
 * Protected payload test
 *
 * Verifies that mach_port_set_protected_payload() causes the kernel
 * to deliver the payload in msgh_local_port with the
 * MACH_MSGH_BITS_PROTECTED_PAYLOAD bit set.
 * =================================================================== */

#define PP_MAGIC_PAYLOAD	0xDEAD0042

static void
test_protected_payload(void)
{
    mach_port_t		recv_port, send_port;
    kern_return_t	kr;
    int			pass = 0, fail = 0;

    /* Allocate a receive right and make a send right */
    kr = mach_port_allocate(mach_task_self(),
			    MACH_PORT_RIGHT_RECEIVE, &recv_port);
    if (kr != KERN_SUCCESS) {
	printf("  pp: port_allocate failed: %d\n", kr);
	return;
    }

    kr = mach_port_insert_right(mach_task_self(), recv_port,
				recv_port, MACH_MSG_TYPE_MAKE_SEND);
    if (kr != KERN_SUCCESS) {
	printf("  pp: insert_right failed: %d\n", kr);
	mach_port_destroy(mach_task_self(), recv_port);
	return;
    }
    send_port = recv_port;

    /* --- Test 1: without payload, msgh_local_port = port name --- */
    {
	bench_null_msg_t send_msg;
	mach_msg_empty_rcv_t recv_msg;

	send_msg.head.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0);
	send_msg.head.msgh_size = sizeof(send_msg);
	send_msg.head.msgh_remote_port = send_port;
	send_msg.head.msgh_local_port = MACH_PORT_NULL;
	send_msg.head.msgh_id = 999;

	kr = mach_msg(&send_msg.head, MACH_SEND_MSG,
		      sizeof(send_msg), 0, MACH_PORT_NULL,
		      MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
	if (kr != KERN_SUCCESS) {
	    printf("  pp: send failed: %d\n", kr);
	    fail++;
	} else {
	    kr = mach_msg(&recv_msg.header, MACH_RCV_MSG,
			  0, sizeof(recv_msg), recv_port,
			  MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
	    if (kr != KERN_SUCCESS) {
		printf("  pp: recv failed: %d\n", kr);
		fail++;
	    } else if (recv_msg.header.msgh_bits &
		       MACH_MSGH_BITS_PROTECTED_PAYLOAD) {
		printf("  pp: FAIL no-payload msg has PP bit set\n");
		fail++;
	    } else {
		pass++;
	    }
	}
    }

    /* --- Test 2: with payload, msgh_local_port = payload value --- */
    kr = mach_port_set_protected_payload(mach_task_self(),
					 recv_port, PP_MAGIC_PAYLOAD);
    if (kr != KERN_SUCCESS) {
	printf("  pp: set_protected_payload failed: %d\n", kr);
	fail++;
    } else {
	bench_null_msg_t send_msg;
	mach_msg_empty_rcv_t recv_msg;

	send_msg.head.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0);
	send_msg.head.msgh_size = sizeof(send_msg);
	send_msg.head.msgh_remote_port = send_port;
	send_msg.head.msgh_local_port = MACH_PORT_NULL;
	send_msg.head.msgh_id = 1000;

	kr = mach_msg(&send_msg.head, MACH_SEND_MSG,
		      sizeof(send_msg), 0, MACH_PORT_NULL,
		      MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
	if (kr != KERN_SUCCESS) {
	    printf("  pp: send w/payload failed: %d\n", kr);
	    fail++;
	} else {
	    kr = mach_msg(&recv_msg.header, MACH_RCV_MSG,
			  0, sizeof(recv_msg), recv_port,
			  MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
	    if (kr != KERN_SUCCESS) {
		printf("  pp: recv w/payload failed: %d\n", kr);
		fail++;
	    } else if (!(recv_msg.header.msgh_bits &
			 MACH_MSGH_BITS_PROTECTED_PAYLOAD)) {
		printf("  pp: FAIL payload msg missing PP bit\n");
		fail++;
	    } else if ((unsigned)recv_msg.header.msgh_local_port !=
		       PP_MAGIC_PAYLOAD) {
		printf("  pp: FAIL payload=0x%x expected 0x%x\n",
		       (unsigned)recv_msg.header.msgh_local_port,
		       PP_MAGIC_PAYLOAD);
		fail++;
	    } else {
		pass++;
	    }
	}
    }

    /* --- Test 3: clear payload (set to 0), reverts to port name --- */
    kr = mach_port_set_protected_payload(mach_task_self(),
					 recv_port, 0);
    if (kr != KERN_SUCCESS) {
	printf("  pp: clear payload failed: %d\n", kr);
	fail++;
    } else {
	bench_null_msg_t send_msg;
	mach_msg_empty_rcv_t recv_msg;

	send_msg.head.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0);
	send_msg.head.msgh_size = sizeof(send_msg);
	send_msg.head.msgh_remote_port = send_port;
	send_msg.head.msgh_local_port = MACH_PORT_NULL;
	send_msg.head.msgh_id = 1001;

	kr = mach_msg(&send_msg.head, MACH_SEND_MSG,
		      sizeof(send_msg), 0, MACH_PORT_NULL,
		      MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
	if (kr != KERN_SUCCESS) {
	    printf("  pp: send after clear failed: %d\n", kr);
	    fail++;
	} else {
	    kr = mach_msg(&recv_msg.header, MACH_RCV_MSG,
			  0, sizeof(recv_msg), recv_port,
			  MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
	    if (kr != KERN_SUCCESS) {
		printf("  pp: recv after clear failed: %d\n", kr);
		fail++;
	    } else if (recv_msg.header.msgh_bits &
		       MACH_MSGH_BITS_PROTECTED_PAYLOAD) {
		printf("  pp: FAIL cleared msg still has PP bit\n");
		fail++;
	    } else {
		pass++;
	    }
	}
    }

    mach_port_destroy(mach_task_self(), recv_port);

    printf("  protected payload: %d PASS, %d FAIL\n", pass, fail);
}

/* ===================================================================
 * Protected payload performance benchmark (intra-task)
 *
 * Measures RPC latency with the echo thread's receive port
 * having a protected payload set vs. not set.  Accepts send_size
 * to test with different inline data sizes.
 * =================================================================== */

static void
bench_pp_intra(const char *label, int send_size, int use_pp, int iters)
{
    mach_port_t		echo_port, reply_port;
    kern_return_t	kr;
    tvalspec_t		t0, t1;
    int			i;
    static bench_recv_buf_t	send_buf;
    static bench_recv_buf_t	recv_buf;

    kr = mach_port_allocate(mach_task_self(),
			    MACH_PORT_RIGHT_RECEIVE, &echo_port);
    if (kr) { printf("  pp bench: port alloc failed %d\n", kr); return; }

    kr = mach_port_insert_right(mach_task_self(),
				echo_port, echo_port,
				MACH_MSG_TYPE_MAKE_SEND);
    if (kr) { printf("  pp bench: insert right failed %d\n", kr); return; }

    if (use_pp) {
	kr = mach_port_set_protected_payload(mach_task_self(),
					     echo_port, PP_MAGIC_PAYLOAD);
	if (kr) { printf("  pp bench: set_payload failed %d\n", kr); return; }
    }

    reply_port = mach_reply_port();

    /* Spawn echo thread and wait until it is provably running (SMP-safe). */
    spawn_echo(label, echo_thread_func, echo_port);

    for (i = 0; i < WARMUP_ITERS; i++) {
	send_buf.head.msgh_bits =
	    MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND,
			   MACH_MSG_TYPE_MAKE_SEND_ONCE);
	send_buf.head.msgh_size	      = send_size;
	send_buf.head.msgh_remote_port = echo_port;
	send_buf.head.msgh_local_port  = reply_port;
	send_buf.head.msgh_id	      = 1;

	BENCH_CALL(mach_msg(&send_buf.head, MACH_SEND_MSG | MACH_SEND_HANDOFF, send_size, 0,
		 MACH_PORT_NULL, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL));
	BENCH_CALL(mach_msg(&recv_buf.head, MACH_RCV_MSG, 0, sizeof(recv_buf),
		 reply_port, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL));
    }

    get_time(&t0);
    for (i = 0; i < iters; i++) {
	send_buf.head.msgh_bits =
	    MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND,
			   MACH_MSG_TYPE_MAKE_SEND_ONCE);
	send_buf.head.msgh_size	      = send_size;
	send_buf.head.msgh_remote_port = echo_port;
	send_buf.head.msgh_local_port  = reply_port;
	send_buf.head.msgh_id	      = 1;

	BENCH_CALL(mach_msg(&send_buf.head, MACH_SEND_MSG | MACH_SEND_HANDOFF, send_size, 0,
		 MACH_PORT_NULL, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL));
	BENCH_CALL(mach_msg(&recv_buf.head, MACH_RCV_MSG, 0, sizeof(recv_buf),
		 reply_port, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL));
    }
    get_time(&t1);

    print_result(label, elapsed_ns(&t0, &t1), iters);

    mach_port_destroy(mach_task_self(), echo_port);
    mach_port_destroy(mach_task_self(), reply_port);
}

/* ===================================================================
 * Protected payload performance benchmark (inter-task)
 *
 * Like bench_inter_rpc but runs twice per size: once without payload,
 * once with payload set on the child's receive port before moving it.
 * =================================================================== */

static void
bench_pp_inter(const char *label, int send_size, int use_pp, int iters)
{
    kern_return_t		kr;
    mach_port_t			child_task, child_thread;
    mach_port_t			child_recv_port;
    mach_port_t			parent_recv_port;
    vm_offset_t			child_stack;
    tvalspec_t			t0, t1;
    int				i;
    static bench_recv_buf_t	send_buf;
    static bench_recv_buf_t	recv_buf;

    kr = mach_port_allocate(mach_task_self(),
			    MACH_PORT_RIGHT_RECEIVE,
			    &child_recv_port);
    if (kr) { printf("  %s: alloc child_recv failed %d\n", label, kr); return; }

    kr = mach_port_insert_right(mach_task_self(),
				child_recv_port, child_recv_port,
				MACH_MSG_TYPE_MAKE_SEND);
    if (kr) { printf("  %s: insert send right failed %d\n", label, kr); return; }

    if (use_pp) {
	kr = mach_port_set_protected_payload(mach_task_self(),
					     child_recv_port,
					     PP_MAGIC_PAYLOAD);
	if (kr) { printf("  %s: set_payload failed %d\n", label, kr); return; }
    }

    kr = mach_port_allocate(mach_task_self(),
			    MACH_PORT_RIGHT_RECEIVE,
			    &parent_recv_port);
    if (kr) { printf("  %s: alloc parent_recv failed %d\n", label, kr); return; }

    kr = mach_port_insert_right(mach_task_self(),
				parent_recv_port, parent_recv_port,
				MACH_MSG_TYPE_MAKE_SEND);
    if (kr) { printf("  %s: insert parent send failed %d\n", label, kr); return; }

    kr = task_create(mach_task_self(),
		     (ledger_port_array_t)0, 0,
		     TRUE, &child_task);
    if (kr) { printf("  %s: task_create failed %d\n", label, kr); return; }

    child_stack = 0;
    kr = vm_allocate(child_task, &child_stack, CHILD_STACK_SIZE, TRUE);
    if (kr) { printf("  %s: child stack alloc failed %d\n", label, kr); return; }

    kr = mach_port_insert_right(child_task,
				CHILD_RECV_NAME,
				child_recv_port,
				MACH_MSG_TYPE_MOVE_RECEIVE);
    if (kr) { printf("  %s: insert child recv failed %d\n", label, kr); return; }

    kr = mach_port_insert_right(child_task,
				CHILD_SEND_NAME,
				parent_recv_port,
				MACH_MSG_TYPE_COPY_SEND);
    if (kr) { printf("  %s: insert child send failed %d\n", label, kr); return; }

    kr = thread_create(child_task, &child_thread);
    if (kr) { printf("  %s: thread_create failed %d\n", label, kr); return; }

    kr = bench_child_thread_start(child_thread, child_echo_entry,
				  child_stack + CHILD_STACK_SIZE);
    if (kr) { printf("  %s: child thread start failed %d\n", label, kr); return; }

    kr = thread_resume(child_thread);
    if (kr) { printf("  %s: thread_resume failed %d\n", label, kr); return; }

    thread_switch(MACH_PORT_NULL, SWITCH_OPTION_DEPRESS, 10);

    for (i = 0; i < WARMUP_ITERS; i++) {
	send_buf.head.msgh_bits =
	    MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0);
	send_buf.head.msgh_size	      = send_size;
	send_buf.head.msgh_remote_port = child_recv_port;
	send_buf.head.msgh_local_port  = MACH_PORT_NULL;
	send_buf.head.msgh_id	      = 1;

	BENCH_CALL(mach_msg(&send_buf.head, MACH_SEND_MSG | MACH_SEND_HANDOFF, send_size, 0,
		 MACH_PORT_NULL, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL));
	BENCH_CALL(mach_msg(&recv_buf.head, MACH_RCV_MSG, 0, sizeof(recv_buf),
		 parent_recv_port, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL));
    }

    get_time(&t0);
    for (i = 0; i < iters; i++) {
	send_buf.head.msgh_bits =
	    MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0);
	send_buf.head.msgh_size	      = send_size;
	send_buf.head.msgh_remote_port = child_recv_port;
	send_buf.head.msgh_local_port  = MACH_PORT_NULL;
	send_buf.head.msgh_id	      = 1;

	BENCH_CALL(mach_msg(&send_buf.head, MACH_SEND_MSG | MACH_SEND_HANDOFF, send_size, 0,
		 MACH_PORT_NULL, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL));
	BENCH_CALL(mach_msg(&recv_buf.head, MACH_RCV_MSG, 0, sizeof(recv_buf),
		 parent_recv_port, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL));
    }
    get_time(&t1);

    print_result(label, elapsed_ns(&t0, &t1), iters);

    task_terminate(child_task);
    mach_port_deallocate(mach_task_self(), child_thread);
    mach_port_deallocate(mach_task_self(), child_task);
    mach_port_destroy(mach_task_self(), child_recv_port);
    mach_port_destroy(mach_task_self(), parent_recv_port);
}

/* ===================================================================
 * OOL (out-of-line) data benchmarks
 *
 * Sends a message with one OOL descriptor of the given size using
 * MACH_MSG_PHYSICAL_COPY.  The echo thread receives the OOL data
 * (kernel maps it into the receiver's address space), deallocates
 * it, and sends a null reply.
 *
 * This exercises the copyin path in ipc_kmsg_copyin_body() and the
 * copyout path in ipc_kmsg_copyout_body().  With the zero-copy
 * optimisation, large OOL regions use vm_map_copyin() with COW
 * instead of a physical copyin + vm_map_copyin(kernel_copy_map).
 * =================================================================== */

/*
 * OOL message — one out-of-line region.
 */
typedef struct {
    mach_msg_header_t		head;
    mach_msg_body_t		body;
    mach_msg_ool_descriptor_t	ool;
} bench_ool_send_msg_t;

typedef struct {
    mach_msg_header_t		head;
    mach_msg_body_t		body;
    mach_msg_ool_descriptor_t	ool;
    mach_msg_trailer_t		trailer;
} bench_ool_recv_msg_t;

/*
 * Echo thread for OOL messages: receives OOL data, deallocates it,
 * sends a null reply.
 */
static void *
ool_echo_thread_func(void *arg)
{
    mach_port_t		port = (mach_port_t)(unsigned long)arg;
    bench_ool_recv_msg_t msg;
    bench_null_msg_t	reply;
    kern_return_t	kr;

    echo_signal_ready();

    for (;;) {
	kr = mach_msg(&msg.head,
		      MACH_RCV_MSG,
		      0,
		      sizeof(msg),
		      port,
		      MACH_MSG_TIMEOUT_NONE,
		      MACH_PORT_NULL);
	if (kr != MACH_MSG_SUCCESS) {
	    /*
	     * Terminal errors mean the bench destroyed the receive port
	     * — exit instead of spinning on mach_msg(RCV) forever and
	     * polluting the next test's scheduling.
	     */
	    if (kr == MACH_RCV_PORT_DIED ||
		kr == MACH_RCV_PORT_CHANGED ||
		kr == MACH_RCV_INVALID_NAME ||
		kr == MACH_RCV_TIMED_OUT)
		break;
	    continue;
	}

	/* Deallocate received OOL data to avoid leaking memory */
	if ((msg.head.msgh_bits & MACH_MSGH_BITS_COMPLEX) &&
	    msg.body.msgh_descriptor_count == 1 &&
	    msg.ool.address != 0 && msg.ool.size > 0) {
	    vm_deallocate(mach_task_self(),
			  (vm_offset_t)msg.ool.address,
			  msg.ool.size);
	}

	reply.head.msgh_bits =
	    MACH_MSGH_BITS(MACH_MSG_TYPE_MOVE_SEND_ONCE, 0);
	reply.head.msgh_size	    = sizeof(reply);
	reply.head.msgh_remote_port = msg.head.msgh_remote_port;
	reply.head.msgh_local_port  = MACH_PORT_NULL;
	reply.head.msgh_id	    = msg.head.msgh_id + 100;

	mach_msg(&reply.head,
		 MACH_SEND_MSG | MACH_SEND_HANDOFF,
		 sizeof(reply),
		 0,
		 MACH_PORT_NULL,
		 MACH_MSG_TIMEOUT_NONE,
		 MACH_PORT_NULL);
    }
    return (void *)0;
}

#define OOL_BENCH_ITERS		5000

static void
bench_ool_intra_rpc(const char *label, vm_size_t ool_size, int iters)
{
    mach_port_t		echo_port, reply_port;
    kern_return_t	kr;
    tvalspec_t		t0, t1;
    int			i;
    bench_ool_send_msg_t send_buf;
    bench_recv_buf_t	recv_buf;
    vm_offset_t		data_buf;

    /* Allocate OOL data buffer */
    kr = vm_allocate(mach_task_self(), &data_buf, ool_size, TRUE);
    if (kr) { printf("  %s: vm_allocate failed %d\n", label, kr); return; }

    kr = mach_port_allocate(mach_task_self(),
			    MACH_PORT_RIGHT_RECEIVE, &echo_port);
    if (kr) { printf("  %s: port alloc failed %d\n", label, kr); return; }
    kr = mach_port_insert_right(mach_task_self(),
				echo_port, echo_port,
				MACH_MSG_TYPE_MAKE_SEND);
    if (kr) { printf("  %s: insert right failed %d\n", label, kr); return; }
    reply_port = mach_reply_port();

    /* Spawn echo thread and wait until it is provably running (SMP-safe). */
    spawn_echo(label, ool_echo_thread_func, echo_port);

    /* Warmup */
    for (i = 0; i < WARMUP_ITERS; i++) {
	send_buf.head.msgh_bits =
	    MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND,
			   MACH_MSG_TYPE_MAKE_SEND_ONCE) |
	    MACH_MSGH_BITS_COMPLEX;
	send_buf.head.msgh_size	      = sizeof(send_buf);
	send_buf.head.msgh_remote_port = echo_port;
	send_buf.head.msgh_local_port  = reply_port;
	send_buf.head.msgh_id	      = 1;
	send_buf.body.msgh_descriptor_count = 1;
	send_buf.ool.address     = (void *)data_buf;
	send_buf.ool.size        = ool_size;
	send_buf.ool.deallocate  = FALSE;
	send_buf.ool.copy        = MACH_MSG_PHYSICAL_COPY;
	send_buf.ool.type        = MACH_MSG_OOL_DESCRIPTOR;

	BENCH_CALL(mach_msg(&send_buf.head, MACH_SEND_MSG | MACH_SEND_HANDOFF, sizeof(send_buf), 0,
		 MACH_PORT_NULL, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL));
	BENCH_CALL(mach_msg(&recv_buf.head, MACH_RCV_MSG, 0, sizeof(recv_buf),
		 reply_port, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL));
    }

    /* Timed run */
    get_time(&t0);
    for (i = 0; i < iters; i++) {
	send_buf.head.msgh_bits =
	    MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND,
			   MACH_MSG_TYPE_MAKE_SEND_ONCE) |
	    MACH_MSGH_BITS_COMPLEX;
	send_buf.head.msgh_size	      = sizeof(send_buf);
	send_buf.head.msgh_remote_port = echo_port;
	send_buf.head.msgh_local_port  = reply_port;
	send_buf.head.msgh_id	      = 1;
	send_buf.body.msgh_descriptor_count = 1;
	send_buf.ool.address     = (void *)data_buf;
	send_buf.ool.size        = ool_size;
	send_buf.ool.deallocate  = FALSE;
	send_buf.ool.copy        = MACH_MSG_PHYSICAL_COPY;
	send_buf.ool.type        = MACH_MSG_OOL_DESCRIPTOR;

	BENCH_CALL(mach_msg(&send_buf.head, MACH_SEND_MSG | MACH_SEND_HANDOFF, sizeof(send_buf), 0,
		 MACH_PORT_NULL, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL));
	BENCH_CALL(mach_msg(&recv_buf.head, MACH_RCV_MSG, 0, sizeof(recv_buf),
		 reply_port, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL));
    }
    get_time(&t1);

    print_result(label, elapsed_ns(&t0, &t1), iters);

    vm_deallocate(mach_task_self(), data_buf, ool_size);
    mach_port_destroy(mach_task_self(), echo_port);
    mach_port_destroy(mach_task_self(), reply_port);
}

/* ===================================================================
 * Out-of-line PORT arrays, swept by port count (#415)
 *
 * The kernel keeps ipc_port_t pointers in message fields that are the
 * width of a port name.  On i386 those are the same four bytes; on
 * x86-64 they are not, and the candidate designs cost differently
 * depending on how many ports a message carries.  Counting live traffic
 * said 99.94% of messages carry one or two and nothing in three million
 * carried more than six -- but that is what this workload does, not an
 * upper bound.  task_threads() returns one port per thread, so a large
 * task asks for as many as it has.
 *
 * This measures the part that need not be guessed: what a message with
 * N ports costs, as N grows.  The ns/port column is the one to read.
 * Flat means the cost is proportional, and a design that pays per port
 * pays fairly.  A rise means something in the path is worse than linear
 * and the tail matters more than the average suggests.
 *
 * Each port travels as MAKE_SEND from a receive right this task holds,
 * so the same set can be sent every iteration; the echo side drops the
 * send right it was handed and frees the array, leaving the port count
 * where it started.
 * =================================================================== */

typedef struct {
    mach_msg_header_t			head;
    mach_msg_body_t			body;
    mach_msg_ool_ports_descriptor_t	ports;
} bench_oolp_send_msg_t;

typedef struct {
    mach_msg_header_t			head;
    mach_msg_body_t			body;
    mach_msg_ool_ports_descriptor_t	ports;
    mach_msg_trailer_t			trailer;
} bench_oolp_recv_msg_t;

/*
 * Echo thread for out-of-line port arrays.
 *
 * Releasing the rights matters here in a way it does not for OOL data:
 * every message hands this side one send right per port, and a
 * benchmark that leaked them would be measuring a port table growing
 * underneath it rather than the cost of carrying ports.
 */
static void *
oolp_echo_thread_func(void *arg)
{
    mach_port_t			port = (mach_port_t)(unsigned long)arg;
    bench_oolp_recv_msg_t	msg;
    bench_null_msg_t		reply;
    kern_return_t		kr;

    echo_signal_ready();

    for (;;) {
	kr = mach_msg(&msg.head, MACH_RCV_MSG, 0, sizeof(msg),
		      port, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
	if (kr != MACH_MSG_SUCCESS) {
	    if (kr == MACH_RCV_PORT_DIED ||
		kr == MACH_RCV_PORT_CHANGED ||
		kr == MACH_RCV_INVALID_NAME ||
		kr == MACH_RCV_TIMED_OUT)
		break;
	    continue;
	}

	if ((msg.head.msgh_bits & MACH_MSGH_BITS_COMPLEX) &&
	    msg.body.msgh_descriptor_count == 1 &&
	    msg.ports.address != 0 && msg.ports.count > 0) {
	    mach_port_t	   *names = (mach_port_t *) msg.ports.address;
	    unsigned int    n = msg.ports.count;
	    unsigned int    j;

	    for (j = 0; j < n; j++)
		if (names[j] != MACH_PORT_NULL)
		    mach_port_deallocate(mach_task_self(), names[j]);

	    vm_deallocate(mach_task_self(),
			  (vm_offset_t) msg.ports.address,
			  (vm_size_t) n * sizeof(mach_port_t));
	}

	reply.head.msgh_bits =
	    MACH_MSGH_BITS(MACH_MSG_TYPE_MOVE_SEND_ONCE, 0);
	reply.head.msgh_size	    = sizeof(reply);
	reply.head.msgh_remote_port = msg.head.msgh_remote_port;
	reply.head.msgh_local_port  = MACH_PORT_NULL;
	reply.head.msgh_id	    = msg.head.msgh_id + 100;
	mach_msg(&reply.head, MACH_SEND_MSG | MACH_SEND_HANDOFF, sizeof(reply), 0,
		 MACH_PORT_NULL, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
    }
    return (void *) 0;
}

/*
 * Constant work per point rather than constant iterations: a sweep
 * whose points take wildly different wall time measures the slow end on
 * fewest samples, which is where the noise is worst.  Bounded at both
 * ends so a small count still gets a decent sample and a large one
 * still finishes.
 */
static int
oolp_iters_for(unsigned int nports)
{
    unsigned int iters = 40000u / nports;

    if (iters > 2000u)
	iters = 2000u;
    if (iters < 30u)
	iters = 30u;
    return (int) iters;
}

/*
 * Returns FALSE when the port count could not be built, so the sweep
 * stops rather than going on to report numbers for arrays it did not
 * manage to make.
 */
static boolean_t
bench_ool_ports(unsigned int nports)
{
    mach_port_t			echo_port, reply_port;
    mach_port_t		       *names = 0;
    bench_oolp_send_msg_t	send_buf;
    bench_oolp_recv_msg_t	recv_buf;
    kern_return_t		kr;
    tvalspec_t			t0, t1;
    unsigned long long		ns, per_op;
    int				iters = oolp_iters_for(nports);
    unsigned int		i, made;

    kr = mach_port_allocate(mach_task_self(),
			    MACH_PORT_RIGHT_RECEIVE, &echo_port);
    if (kr) {
	printf("  %5u ports: echo port alloc failed %d\n", nports, kr);
	return FALSE;
    }
    kr = mach_port_insert_right(mach_task_self(), echo_port, echo_port,
				MACH_MSG_TYPE_MAKE_SEND);
    if (kr) {
	printf("  %5u ports: insert right failed %d\n", nports, kr);
	return FALSE;
    }
    reply_port = mach_reply_port();
    spawn_echo("oolp-echo", oolp_echo_thread_func, echo_port);

    /*
     * The ports to carry, made once and outside the timing: what is
     * being measured is carrying them, not creating them.
     */
    kr = vm_allocate(mach_task_self(), (vm_offset_t *) &names,
		     (vm_size_t) nports * sizeof(mach_port_t), TRUE);
    if (kr) {
	printf("  %5u ports: array alloc failed %d\n", nports, kr);
	return FALSE;
    }

    for (made = 0; made < nports; made++) {
	kr = mach_port_allocate(mach_task_self(),
				MACH_PORT_RIGHT_RECEIVE, &names[made]);
	if (kr != KERN_SUCCESS) {
	    printf("  %5u ports: only %u could be allocated (%d)"
		   " -- sweep stops here\n", nports, made, kr);
	    for (i = 0; i < made; i++)
		mach_port_destroy(mach_task_self(), names[i]);
	    return FALSE;
	}
    }

#define OOLP_FILL()							\
    do {								\
	send_buf.head.msgh_bits =					\
	    MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND,			\
			   MACH_MSG_TYPE_MAKE_SEND_ONCE) |		\
	    MACH_MSGH_BITS_COMPLEX;					\
	send_buf.head.msgh_size		= sizeof(send_buf);		\
	send_buf.head.msgh_remote_port	= echo_port;			\
	send_buf.head.msgh_local_port	= reply_port;			\
	send_buf.head.msgh_id		= 1;				\
	send_buf.body.msgh_descriptor_count = 1;			\
	send_buf.ports.address		= (void *) names;		\
	send_buf.ports.count		= nports;			\
	send_buf.ports.deallocate	= FALSE;			\
	send_buf.ports.copy		= MACH_MSG_PHYSICAL_COPY;	\
	send_buf.ports.disposition	= MACH_MSG_TYPE_MAKE_SEND;	\
	send_buf.ports.type		= MACH_MSG_OOL_PORTS_DESCRIPTOR;\
    } while (0)

    for (i = 0; i < 20u; i++) {
	OOLP_FILL();
	BENCH_CALL(mach_msg(&send_buf.head, MACH_SEND_MSG | MACH_SEND_HANDOFF, sizeof(send_buf), 0,
		 MACH_PORT_NULL, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL));
	BENCH_CALL(mach_msg(&recv_buf.head, MACH_RCV_MSG, 0, sizeof(recv_buf),
		 reply_port, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL));
    }

    get_time(&t0);
    for (i = 0; i < (unsigned int) iters; i++) {
	OOLP_FILL();
	BENCH_CALL(mach_msg(&send_buf.head, MACH_SEND_MSG | MACH_SEND_HANDOFF, sizeof(send_buf), 0,
		 MACH_PORT_NULL, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL));
	BENCH_CALL(mach_msg(&recv_buf.head, MACH_RCV_MSG, 0, sizeof(recv_buf),
		 reply_port, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL));
    }
    get_time(&t1);
#undef OOLP_FILL

    ns = elapsed_ns(&t0, &t1);
    per_op = ns / (unsigned long) iters;
    printf("  %5u %-11s %5llu.%02llu us/op  %6llu ns/port  (%d iters)\n",
	   nports, nports == 1 ? "port" : "ports",
	   per_op / 1000, (per_op % 1000) / 10,
	   per_op / (unsigned long) nports, iters);
    bench_report_failed("ool ports");

    for (i = 0; i < nports; i++)
	mach_port_destroy(mach_task_self(), names[i]);
    vm_deallocate(mach_task_self(), (vm_offset_t) names,
		  (vm_size_t) nports * sizeof(mach_port_t));
    mach_port_destroy(mach_task_self(), echo_port);
    return TRUE;
}

static void
bench_ool_ports_sweep(void)
{
    /*
     * The 1-port point is measured twice, first and last, and the two
     * do not agree: 173 us against 7.81, same count and same code.
     * Whatever the first measurement in a sweep pays for -- the echo
     * thread's first run, the port table growing, the kernel's zones
     * touched for the first time -- it pays once, and the first point
     * is where it lands.
     *
     * Kept rather than worked around.  A sweep that quietly discarded
     * its first point would be hiding the one number that says how
     * much of what follows is warm.  Read the repeat, not the opener.
     */
    static const unsigned int counts[] = {
	1, 2, 4, 8, 16, 32, 64, 128, 256, 512, 1024, 1
    };
    unsigned int i;

    for (i = 0; i < sizeof(counts) / sizeof(counts[0]); i++)
	if (!bench_ool_ports(counts[i]))
	    return;
}

/* ===================================================================
 * OOL inter-task benchmark
 *
 * Creates a child task (like bench_inter_rpc), but the parent sends
 * OOL data and the child deallocates it before replying.  This
 * measures the real cross-address-space COW cost that every server
 * pays when receiving data from a client.
 * =================================================================== */

/*
 * Child echo entry for OOL messages.
 * Receives OOL data, deallocates it, sends null reply.
 * Runs in the child task — only raw mach_msg(), no MIG.
 */
/*
 * Child echo entry for OOL messages.
 * Receives OOL data and sends a null reply.
 *
 * We intentionally skip vm_deallocate() on the received OOL data:
 * the child task has no cthread context (mig_get_reply_port crashes),
 * and the child is terminated when the benchmark ends, so all its
 * memory is reclaimed.  Only raw mach_msg() (direct SYSENTER) is safe.
 */
static void __attribute__((noreturn, used))
child_ool_echo_entry(void)
{
    bench_ool_recv_msg_t	msg;
    bench_null_msg_t		reply;

    for (;;) {
	mach_msg(&msg.head,
		 MACH_RCV_MSG,
		 0,
		 sizeof(msg),
		 CHILD_RECV_NAME,
		 MACH_MSG_TIMEOUT_NONE,
		 MACH_PORT_NULL);

	reply.head.msgh_bits =
	    MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0);
	reply.head.msgh_size	    = sizeof(reply);
	reply.head.msgh_remote_port = CHILD_SEND_NAME;
	reply.head.msgh_local_port  = MACH_PORT_NULL;
	reply.head.msgh_id	    = msg.head.msgh_id + 100;

	mach_msg(&reply.head,
		 MACH_SEND_MSG | MACH_SEND_HANDOFF,
		 sizeof(reply),
		 0,
		 MACH_PORT_NULL,
		 MACH_MSG_TIMEOUT_NONE,
		 MACH_PORT_NULL);
    }
}

static void
bench_ool_inter_rpc(const char *label, vm_size_t ool_size, int iters)
{
    kern_return_t		kr;
    mach_port_t			child_task, child_thread;
    mach_port_t			child_recv_port;
    mach_port_t			parent_recv_port;
    vm_offset_t			child_stack;
    tvalspec_t			t0, t1;
    int				i;
    bench_ool_send_msg_t	send_buf;
    bench_recv_buf_t		recv_buf;
    vm_offset_t			data_buf;

    /* Allocate OOL data buffer */
    kr = vm_allocate(mach_task_self(), &data_buf, ool_size, TRUE);
    if (kr) { printf("  %s: vm_allocate failed %d\n", label, kr); return; }

    /* Allocate ports */
    kr = mach_port_allocate(mach_task_self(),
			    MACH_PORT_RIGHT_RECEIVE, &child_recv_port);
    if (kr) { printf("  %s: alloc child_recv failed %d\n", label, kr); return; }
    kr = mach_port_insert_right(mach_task_self(),
				child_recv_port, child_recv_port,
				MACH_MSG_TYPE_MAKE_SEND);
    if (kr) { printf("  %s: insert send right failed %d\n", label, kr); return; }
    kr = mach_port_allocate(mach_task_self(),
			    MACH_PORT_RIGHT_RECEIVE, &parent_recv_port);
    if (kr) { printf("  %s: alloc parent_recv failed %d\n", label, kr); return; }
    kr = mach_port_insert_right(mach_task_self(),
				parent_recv_port, parent_recv_port,
				MACH_MSG_TYPE_MAKE_SEND);
    if (kr) { printf("  %s: insert parent send right failed %d\n", label, kr); return; }

    /* Create child task */
    kr = task_create(mach_task_self(),
		     (ledger_port_array_t)0, 0, TRUE, &child_task);
    if (kr) { printf("  %s: task_create failed %d\n", label, kr); return; }

    child_stack = 0;
    kr = vm_allocate(child_task, &child_stack, CHILD_STACK_SIZE, TRUE);
    if (kr) { printf("  %s: child stack alloc failed %d\n", label, kr); return; }

    /* Insert port rights into child */
    kr = mach_port_insert_right(child_task, CHILD_RECV_NAME,
				child_recv_port, MACH_MSG_TYPE_MOVE_RECEIVE);
    if (kr) { printf("  %s: insert child recv failed %d\n", label, kr); return; }
    kr = mach_port_insert_right(child_task, CHILD_SEND_NAME,
				parent_recv_port, MACH_MSG_TYPE_COPY_SEND);
    if (kr) { printf("  %s: insert child send failed %d\n", label, kr); return; }

    /* Create and start child thread */
    kr = thread_create(child_task, &child_thread);
    if (kr) { printf("  %s: thread_create failed %d\n", label, kr); return; }

    if (bench_child_thread_start(child_thread, child_ool_echo_entry,
				 child_stack + CHILD_STACK_SIZE)) {
	printf("  %s: child thread start failed\n", label);
	return;
    }
    thread_resume(child_thread);
    thread_switch(MACH_PORT_NULL, SWITCH_OPTION_DEPRESS, 10);

    /* Warmup */
    for (i = 0; i < WARMUP_ITERS; i++) {
	send_buf.head.msgh_bits =
	    MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0) |
	    MACH_MSGH_BITS_COMPLEX;
	send_buf.head.msgh_size	      = sizeof(send_buf);
	send_buf.head.msgh_remote_port = child_recv_port;
	send_buf.head.msgh_local_port  = MACH_PORT_NULL;
	send_buf.head.msgh_id	      = 1;
	send_buf.body.msgh_descriptor_count = 1;
	send_buf.ool.address     = (void *)data_buf;
	send_buf.ool.size        = ool_size;
	send_buf.ool.deallocate  = FALSE;
	send_buf.ool.copy        = MACH_MSG_PHYSICAL_COPY;
	send_buf.ool.type        = MACH_MSG_OOL_DESCRIPTOR;

	BENCH_CALL(mach_msg(&send_buf.head, MACH_SEND_MSG | MACH_SEND_HANDOFF, sizeof(send_buf), 0,
		 MACH_PORT_NULL, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL));
	BENCH_CALL(mach_msg(&recv_buf.head, MACH_RCV_MSG, 0, sizeof(recv_buf),
		 parent_recv_port, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL));
    }

    /* Timed run */
    get_time(&t0);
    for (i = 0; i < iters; i++) {
	send_buf.head.msgh_bits =
	    MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0) |
	    MACH_MSGH_BITS_COMPLEX;
	send_buf.head.msgh_size	      = sizeof(send_buf);
	send_buf.head.msgh_remote_port = child_recv_port;
	send_buf.head.msgh_local_port  = MACH_PORT_NULL;
	send_buf.head.msgh_id	      = 1;
	send_buf.body.msgh_descriptor_count = 1;
	send_buf.ool.address     = (void *)data_buf;
	send_buf.ool.size        = ool_size;
	send_buf.ool.deallocate  = FALSE;
	send_buf.ool.copy        = MACH_MSG_PHYSICAL_COPY;
	send_buf.ool.type        = MACH_MSG_OOL_DESCRIPTOR;

	BENCH_CALL(mach_msg(&send_buf.head, MACH_SEND_MSG | MACH_SEND_HANDOFF, sizeof(send_buf), 0,
		 MACH_PORT_NULL, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL));
	BENCH_CALL(mach_msg(&recv_buf.head, MACH_RCV_MSG, 0, sizeof(recv_buf),
		 parent_recv_port, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL));
    }
    get_time(&t1);

    print_result(label, elapsed_ns(&t0, &t1), iters);

    /* Cleanup */
    task_terminate(child_task);
    mach_port_deallocate(mach_task_self(), child_thread);
    mach_port_deallocate(mach_task_self(), child_task);
    mach_port_destroy(mach_task_self(), child_recv_port);
    mach_port_destroy(mach_task_self(), parent_recv_port);
    vm_deallocate(mach_task_self(), data_buf, ool_size);
}

/* ===================================================================
 * Raw syscall benchmarks (mach_null / mach_print)
 *
 * These measure the pure SYSENTER/SYSEXIT round-trip cost without
 * any IPC overhead.  Comparable to GNU Mach's mach_print benchmark.
 * =================================================================== */

#define SYSCALL_BENCH_ITERS	(1 << 18)	/* ~256K iterations */
#define SYSCALL_PRINT_ITERS	(1 << 14)	/* ~16K — printf is slow */

static void
bench_mach_null(int iters)
{
    tvalspec_t	t0, t1;
    int		i;

    /* Warmup */
    for (i = 0; i < WARMUP_ITERS; i++)
	mach_null();

    get_time(&t0);
    for (i = 0; i < iters; i++)
	mach_null();
    get_time(&t1);

    print_result("mach_null (noop trap)", elapsed_ns(&t0, &t1), iters);
}

/*
 * A round trip to the KERNEL, not to another task (#443).
 *
 * The MIG argument checks live in the generated kernel server stubs, so
 * they are paid by calls like this one and by nothing else: an intra-task
 * null RPC never touches a server stub, and mach_null is a trap that never
 * reaches MIG at all.  Measuring either of those to decide what TypeCheck
 * costs would return zero by construction -- a zero that means the
 * instrument was pointed the wrong way, not that the cost is absent.
 *
 * mach_port_type is chosen for doing almost nothing: one name in, one
 * word out.  The less work the routine does, the larger the share of the
 * measurement that IS the path being asked about.
 */
static void
bench_kernel_rpc(int iters)
{
    tvalspec_t		t0, t1;
    mach_port_t		name;
    mach_port_type_t	type;
    kern_return_t	kr;
    int			i;

    kr = mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &name);
    if (kr != KERN_SUCCESS) {
	printf("  krpc: port allocate failed %d\n", kr);
	return;
    }

    for (i = 0; i < WARMUP_ITERS; i++)
	(void) mach_port_type(mach_task_self(), name, &type);

    get_time(&t0);
    for (i = 0; i < iters; i++)
	(void) mach_port_type(mach_task_self(), name, &type);
    get_time(&t1);

    print_result("mach_port_type (kernel RPC)", elapsed_ns(&t0, &t1), iters);

    (void) mach_port_destroy(mach_task_self(), name);
}

static void
bench_mach_print(int iters)
{
    tvalspec_t	t0, t1;
    int		i;

    /* Warmup */
    for (i = 0; i < 10; i++)
	mach_print("");

    get_time(&t0);
    for (i = 0; i < iters; i++)
	mach_print("");
    get_time(&t1);

    print_result("mach_print(\"\") trap", elapsed_ns(&t0, &t1), iters);
}

/*
 * #744: what a resource server pays per use to see a revocation itself -- the
 * kernel's revocation epoch, one trap -- beside mach_null's noop trap above.
 * The block server reads it at every transfer, and asks the token again only
 * when it has moved.
 */
static void
bench_cap_epoch(int iters)
{
    tvalspec_t		t0, t1;
    volatile kern_return_t sink = 0;
    int			i;

    for (i = 0; i < WARMUP_ITERS; i++)
	sink = urmach_cap_epoch();

    get_time(&t0);
    for (i = 0; i < iters; i++)
	sink = urmach_cap_epoch();
    get_time(&t1);
    (void)sink;

    print_result("urmach_cap_epoch trap (#744)", elapsed_ns(&t0, &t1), iters);
}

/*
 * #744: what gpu_server and char_server pay per RPC today, in the kernel --
 * urmach_cap_verify, which copies the 120-byte token in and computes its HMAC
 * on every call.  #537's per-processor cache serves callers inside the kernel
 * only, not this trap.
 *
 * ⚠️ With a token that does not verify, so the revocation look-up under
 * cap_lock, which only a token whose MAC verifies reaches, is left out: this
 * is the copy and the HMAC, a floor under what a valid token costs.
 *
 * ⚠️ AND ONLY WITH A KEY INSTALLED.  Without one the trap answers
 * CAP_ERR_INTERNAL before computing anything, and a number taken then would be
 * of a trap that returns early.  So the answer is read first, and anything but
 * CAP_ERR_INVALID_TOKEN is said and not timed.
 */
static void
bench_cap_verify(int iters)
{
    struct uros_cap	bogus;
    tvalspec_t		t0, t1;
    kern_return_t	kr;
    int			i;

    memset(&bogus, 0x5A, sizeof(bogus));
    /*
     * cap_server installs its key before its first receive, so an answer
     * from it -- to the same garbage, by RPC -- says the key is in.  The RPC
     * waits in CAP_SERVER_SLOT's queue until cap_server serves, and is
     * refused at once in a bundle with no cap_server, which leaves the trap
     * below to say so.
     */
    (void)cap_verify(&bogus, cap_self(), RESOURCE_BLK_DEVICE, 1, 0);
    kr = urmach_cap_verify(&bogus, cap_self(), RESOURCE_BLK_DEVICE, 1, 0);
    if (kr != CAP_ERR_INVALID_TOKEN) {
	printf("  urmach_cap_verify (#744): NOT ASKED -- a garbage token came "
	       "back %d, not CAP_ERR_INVALID_TOKEN(%d): no key installed, so "
	       "no HMAC to time\n", (int)kr, CAP_ERR_INVALID_TOKEN);
	return;
    }

    for (i = 0; i < WARMUP_ITERS; i++)
	(void)urmach_cap_verify(&bogus, cap_self(), RESOURCE_BLK_DEVICE, 1, 0);

    get_time(&t0);
    for (i = 0; i < iters; i++)
	(void)urmach_cap_verify(&bogus, cap_self(), RESOURCE_BLK_DEVICE, 1, 0);
    get_time(&t1);

    print_result("urmach_cap_verify, copy+HMAC (#744)", elapsed_ns(&t0, &t1),
		 iters);
}

/* ===================================================================
 * Test suite selection
 *
 * Without arguments: run all suites.
 * With arguments: run only the named suites.
 *
 * Valid suite names (argv):
 *   syscall  — mach_null / mach_print trap
 *   intra    — intra-task Mach IPC RPC
 *   slow     — slow-path receive (continuation)
 *   inter    — inter-task Mach IPC RPC
 *   isweep   — inter-task RPC swept by size, repeated within one boot (#446)
 *   icc      — concurrent inter-task RPC, 1, 2 and 4 pairs, repeated (#446)
 *   prod     — a producer that does not wait, to a consumer in a task of its own (#777)
 *   srvq     — a server with requests queued, 2 and 4 clients (#777)
 *   forkrace — concurrent task_create/task_terminate, no IPC (#558)
 *   port     — port alloc/destroy, mach_port_names
 *   pp       — protected payload (test + intra + inter)
 *   ool      — out-of-line data (intra + inter)
 *   disk     — disk I/O (ahci + ext2)
 *   mem      — memory bandwidth
 *   flipc2   — all FLIPC v2 benchmarks
 *   ports    — out-of-line port arrays, swept by port count (#415)
 *   all      — everything (same as no arguments)
 * =================================================================== */

#define SUITE_SYSCALL	(1u <<  0)
#define SUITE_INTRA	(1u <<  1)
#define SUITE_SLOW	(1u <<  2)
#define SUITE_INTER	(1u <<  3)
#define SUITE_PORT	(1u <<  4)
#define SUITE_PP	(1u <<  5)
#define SUITE_OOL	(1u <<  6)
#define SUITE_DISK	(1u <<  7)
#define SUITE_MEM	(1u <<  8)
#define SUITE_FLIPC2	(1u <<  9)
#define SUITE_COMB	(1u << 10)
#define SUITE_CC	(1u << 11)	/* concurrent same-space (#327) */
#define SUITE_FAULT	(1u << 12)	/* concurrent same-space faults (#338) */
#define SUITE_SCALE	(1u << 13)	/* concurrency sweep, clean numbers (#319) */
#define SUITE_PORTS	(1u << 14)	/* out-of-line port arrays, by count (#415) */
#define SUITE_KRPC	(1u << 15)	/* MIG kernel RPC, where TypeCheck lives (#443) */
#define SUITE_ISWEEP	(1u << 16)	/* inter-task RPC by size, repeated (#446) */
#define SUITE_FORKRACE	(1u << 17)	/* concurrent task_create/terminate (#558) */
#define SUITE_ICC	(1u << 18)	/* concurrent inter-task RPC (#446) */
#define SUITE_PROD	(1u << 19)	/* a producer that does not wait (#777) */
#define SUITE_SRVQ	(1u << 20)	/* a server with requests queued (#777) */
#define SUITE_CCOMB	(1u << 21)	/* combined RPC, several clients (#868) */

/*
 *	`isweep' is a diagnostic and has to be ASKED FOR BY NAME, and so is
 *	`icc' (#446), which creates child tasks per run for the same reason,
 *	and so are #777's `prod' and `srvq', and #868's `ccomb', which do too.
 *
 *	It answers one question, it creates a child task per measurement, and
 *	it prints a block that is read as a picture rather than as a row in
 *	the baseline table -- so folding it into `all' would change what every
 *	unargumented run of this server produces, and the 20/06 tables are
 *	compared against those runs.  Naming it in `suites NOT run' is the
 *	honest form: it says the suite exists and did not run.
 */
#define SUITE_ALL	(0xFFFFFFFFu & ~SUITE_ISWEEP & ~SUITE_FORKRACE & ~SUITE_ICC \
			 & ~SUITE_PROD & ~SUITE_SRVQ & ~SUITE_CCOMB)

static int
streq(const char *a, const char *b)
{
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}

static unsigned int
parse_suites(int argc, char **argv)
{
    unsigned int mask = 0;
    int i;

    for (i = 1; i < argc; i++) {
	if (streq(argv[i], "all"))	    mask |= SUITE_ALL;
	else if (streq(argv[i], "syscall")) mask |= SUITE_SYSCALL;
	else if (streq(argv[i], "intra"))   mask |= SUITE_INTRA;
	else if (streq(argv[i], "slow"))    mask |= SUITE_SLOW;
	else if (streq(argv[i], "inter"))   mask |= SUITE_INTER;
	else if (streq(argv[i], "isweep"))  mask |= SUITE_ISWEEP;
	else if (streq(argv[i], "forkrace")) mask |= SUITE_FORKRACE;
	else if (streq(argv[i], "port"))    mask |= SUITE_PORT;
	else if (streq(argv[i], "pp"))	    mask |= SUITE_PP;
	else if (streq(argv[i], "ool"))	    mask |= SUITE_OOL;
	else if (streq(argv[i], "disk"))    mask |= SUITE_DISK;
	else if (streq(argv[i], "mem"))	    mask |= SUITE_MEM;
	else if (streq(argv[i], "flipc2"))  mask |= SUITE_FLIPC2;
	else if (streq(argv[i], "ports"))   mask |= SUITE_PORTS;
	else if (streq(argv[i], "krpc"))    mask |= SUITE_KRPC;
	else if (streq(argv[i], "comb"))    mask |= SUITE_COMB;
	else if (streq(argv[i], "cc"))	    mask |= SUITE_CC;
	else if (streq(argv[i], "icc"))	    mask |= SUITE_ICC;
	else if (streq(argv[i], "prod"))    mask |= SUITE_PROD;
	else if (streq(argv[i], "srvq"))    mask |= SUITE_SRVQ;
	else if (streq(argv[i], "ccomb"))   mask |= SUITE_CCOMB;
	else if (streq(argv[i], "fault"))   mask |= SUITE_FAULT;
	else if (streq(argv[i], "scale"))   mask |= SUITE_SCALE;
    }
    return mask ? mask : SUITE_ALL;
}

/* ===================================================================
 * Concurrent same-space RPC benchmark (#327)
 *
 * Spawns `nthreads` worker threads in THIS task, each driving its own
 * echo thread over a private port pair.  All of them share one ipc_space,
 * so every mach_msg they issue contends on the space lock.  With the old
 * mutex (is_read_lock == is_write_lock) the workers serialize on it; with
 * the #327 reader/writer lock the receive-side lookups run concurrently
 * while the send-side copyin still takes the write side.  We report the
 * aggregate ns/RPC so the scaling from x1 -> xN exposes the contention:
 * a flat number means full serialization, a dropping one means the read
 * side now overlaps.  Compare the same numbers against a mutex kernel
 * (A/B) to isolate the lock from raw CPU parallelism.
 * =================================================================== */

#define MAX_CC_THREADS	32	/* #319: oversubscription sweep up to 32 */
#define SCALE_ITERS	2000	/* per thread per run in the scale sweep */
#define SCALE_RUNS	5	/* runs per thread-count -> median (kill noise) */

typedef struct {
    mach_port_t	echo_port;
    mach_port_t	reply_port;
    int		iters;
    int		send_size;
    pthread_t	th;
} cc_worker_t;

static volatile int g_cc_go;	/* start barrier for the timed region */

static void *
cc_worker_func(void *arg)
{
    cc_worker_t		*w = (cc_worker_t *)arg;
    bench_recv_buf_t	send_buf;
    /*
     * #374: receive into a full-size buffer, not a header-only bench_null_msg_t.
     * A Mach receive writes the reply plus the kernel trailer, so a 24-byte
     * (header-only) stack buffer has zero slack -- any byte past it lands on this
     * frame's saved ebp / return address, the flaky scaling-sweep stack smash
     * (eip=0x0/0x18; 0x18 = sizeof(mach_msg_header_t)).  Every other receiver in
     * this file already uses bench_recv_buf_t; match them.
     */
    bench_recv_buf_t	recv_buf;
    int			i;

    /*
     * All workers begin together -- but YIELD while waiting, do not spin.
     *
     * ⚠️ This loop used to be a naked spin, and that is a livelock: the
     * thread that sets g_cc_go is the one still inside the pthread_create
     * loop above, so every worker already created is burning a processor
     * while the releaser needs one.  At eight workers on four processors it
     * wedges -- measured at 13% of runs on the current tree and 50% on the
     * tree before it, always at the tail of the #319 scaling sweep, never
     * earlier, because that is where the spinners first outnumber the
     * processors by enough to starve the creator.
     *
     * A barrier whose waiters can starve its releaser is not a barrier.
     *
     * ⚠️ thread_switch and not swtch_pri: swtch_pri depresses the caller's
     * priority until it next blocks, which would still be in force during
     * the timed region immediately below -- a fix that silently changes the
     * number the benchmark exists to produce.  This one gives up the
     * processor and nothing else.
     */
    while (!g_cc_go)
	(void) syscall_thread_switch(MACH_PORT_NULL, SWITCH_OPTION_NONE, 0);

    for (i = 0; i < w->iters; i++) {
	send_buf.head.msgh_bits =
	    MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND,
			   MACH_MSG_TYPE_MAKE_SEND_ONCE);
	send_buf.head.msgh_size	       = w->send_size;
	send_buf.head.msgh_remote_port = w->echo_port;
	send_buf.head.msgh_local_port  = w->reply_port;
	send_buf.head.msgh_id	       = 1;

	BENCH_CALL(mach_msg(&send_buf.head, MACH_SEND_MSG | MACH_SEND_HANDOFF, w->send_size, 0,
		 MACH_PORT_NULL, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL));
	BENCH_CALL(mach_msg(&recv_buf.head, MACH_RCV_MSG, 0, sizeof(recv_buf),
		 w->reply_port, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL));
    }
    return (void *)0;
}

/*
 * Run the concurrent same-space RPC workload ONCE and return the aggregate
 * wall-clock ns (no print).  Shared by the cc suite (#327) and the scale sweep
 * (#319).  nthreads workers each do iters RPCs through a private echo thread,
 * all released together by the g_cc_go barrier.
 */
static unsigned long long
cc_run_once(int nthreads, int send_size, int iters_per_thread)
{
    cc_worker_t		w[MAX_CC_THREADS];
    tvalspec_t		t0, t1;
    kern_return_t	kr;
    unsigned long long	total_ns;
    int			i;

    if (nthreads > MAX_CC_THREADS)
	nthreads = MAX_CC_THREADS;

    g_cc_go = 0;

    for (i = 0; i < nthreads; i++) {
	kr = mach_port_allocate(mach_task_self(),
				MACH_PORT_RIGHT_RECEIVE, &w[i].echo_port);
	if (kr) { printf("  cc[%d]: echo alloc failed %d\n", i, kr); return 0; }
	mach_port_insert_right(mach_task_self(), w[i].echo_port,
			       w[i].echo_port, MACH_MSG_TYPE_MAKE_SEND);
	w[i].reply_port = mach_reply_port();
	w[i].iters	= iters_per_thread;
	w[i].send_size	= send_size;
	spawn_echo("cc-echo", echo_thread_func, w[i].echo_port);
    }

    for (i = 0; i < nthreads; i++)
	pthread_create(&w[i].th, NULL, cc_worker_func, &w[i]);

    get_time(&t0);
    g_cc_go = 1;
    for (i = 0; i < nthreads; i++)
	pthread_join(w[i].th, NULL);
    get_time(&t1);
    total_ns = elapsed_ns(&t0, &t1);

    for (i = 0; i < nthreads; i++) {
	mach_port_destroy(mach_task_self(), w[i].echo_port);
	mach_port_destroy(mach_task_self(), w[i].reply_port);
    }
    return total_ns;
}

static void
bench_concurrent_samespace(int nthreads, int send_size, int iters_per_thread)
{
    unsigned long long	total_ns;
    long		total_rpc;

    if (nthreads > MAX_CC_THREADS)
	nthreads = MAX_CC_THREADS;
    total_ns  = cc_run_once(nthreads, send_size, iters_per_thread);
    total_rpc = (long)nthreads * iters_per_thread;
    printf("  concurrent same-space x%d   %ld RPCs in %llu ns  "
	   "(%llu ns/RPC aggregate)\n",
	   nthreads, total_rpc, total_ns,
	   total_ns / (total_rpc ? total_rpc : 1));
    bench_report_failed("concurrent same-space");
}

/* ===================================================================
 * Concurrent inter-task RPC (#446)
 *
 * cc above, with each worker's echo in a task of its own: `n' workers in this
 * task, each driving its own echo child (echo_child_start()) over a private
 * port pair, released together, the aggregate ns/RPC reported.  It is the
 * question #446 asks of the hand-off widened to any task.  A client and its
 * server on one processor is the hand-off's whole point for one pair; with
 * several pairs it is also processors the pairs no longer spread over.  One,
 * two and four pairs show what that costs, or saves.
 *
 * ⚠️ Every run starts its children afresh, so a run is a draw of where its
 * pairs land, as an inter row is (#446, the correction of 13/09).  So it is
 * repeated ICC_REPS times in the boot, and asked for by name, not by `all',
 * for isweep's reason.  Each worker warms its pair up before the others are
 * released, so the first faults of a fresh child are not in the timed region.
 * =================================================================== */

#define	ICC_REPS	3

typedef struct {
    echo_child_t	child;
    int			iters;
    pthread_t		th;
} icc_worker_t;

static volatile int	g_icc_ready;	/* workers whose warmup is done */

static void
icc_round_trip(icc_worker_t *w)
{
    bench_recv_buf_t	send_buf;
    bench_recv_buf_t	recv_buf;

    send_buf.head.msgh_bits =
	MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0);
    send_buf.head.msgh_size	   = sizeof(bench_null_msg_t);
    send_buf.head.msgh_remote_port = w->child.to_child;
    send_buf.head.msgh_local_port  = MACH_PORT_NULL;
    send_buf.head.msgh_id	   = 1;

    BENCH_CALL(mach_msg(&send_buf.head, MACH_SEND_MSG | MACH_SEND_HANDOFF, sizeof(bench_null_msg_t), 0,
	     MACH_PORT_NULL, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL));
    BENCH_CALL(mach_msg(&recv_buf.head, MACH_RCV_MSG, 0, sizeof(recv_buf),
	     w->child.to_parent, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL));
}

static void *
icc_worker_func(void *arg)
{
    icc_worker_t	*w = (icc_worker_t *)arg;
    int			i;

    for (i = 0; i < WARMUP_ITERS; i++)
	icc_round_trip(w);
    __sync_fetch_and_add(&g_icc_ready, 1);

    /* Released with the others, yielding while it waits: cc_worker_func(). */
    while (!g_cc_go)
	(void) syscall_thread_switch(MACH_PORT_NULL, SWITCH_OPTION_NONE, 0);

    for (i = 0; i < w->iters; i++)
	icc_round_trip(w);
    return (void *)0;
}

static const char *
icc_label(int n)
{
    switch (n) {
    case 1:  return "concurrent inter-task x1";
    case 2:  return "concurrent inter-task x2";
    case 4:  return "concurrent inter-task x4";
    default: return "concurrent inter-task";
    }
}

static void
bench_concurrent_intertask(int n, int iters_per_thread)
{
    icc_worker_t	w[MAX_CC_THREADS];
    handoff_snap_t	ho_before = { 0 }, ho_after = { 0 };
    idle_snap_t	id_before = { 0 }, id_after = { 0 };
    int			id_ok = 0;
    int			ho_ok, i, started;
    tvalspec_t		t0, t1;
    unsigned long long	total_ns;
    long		total_rpc;
    const char		*label;

    if (n > MAX_CC_THREADS)
	n = MAX_CC_THREADS;
    label = icc_label(n);

    g_cc_go = 0;
    g_icc_ready = 0;
    for (started = 0; started < n; started++) {
	w[started].iters = iters_per_thread;
	if (echo_child_start(label, &w[started].child) != 0)
	    break;
    }
    if (started < n) {
	printf("  %s: %d of %d children started -- not measured\n",
	       label, started, n);
	for (i = 0; i < started; i++)
	    echo_child_stop(&w[i].child);
	return;
    }

    /* Let the children settle, as bench_inter_rpc() does for one. */
    thread_switch(MACH_PORT_NULL, SWITCH_OPTION_DEPRESS, 10);

    for (i = 0; i < n; i++)
	pthread_create(&w[i].th, NULL, icc_worker_func, &w[i]);
    while (g_icc_ready < n)
	(void) syscall_thread_switch(MACH_PORT_NULL, SWITCH_OPTION_NONE, 0);

    ho_ok = handoff_snap(&ho_before);

    id_ok = idle_snap(&id_before);
    get_time(&t0);
    g_cc_go = 1;
    for (i = 0; i < n; i++)
	pthread_join(w[i].th, NULL);
    get_time(&t1);
    ho_ok &= handoff_snap(&ho_after);
    id_ok &= idle_snap(&id_after);

    total_ns  = elapsed_ns(&t0, &t1);
    total_rpc = (long)n * iters_per_thread;
    printf("  %s   %ld RPCs in %llu ns  (%llu ns/RPC aggregate)\n",
	   label, total_rpc, total_ns,
	   total_ns / (total_rpc ? total_rpc : 1));
    bench_report_failed(label);
    print_handoff_stats(label, ho_ok, &ho_before, &ho_after);
    print_idle_stats(label, id_ok, &id_before, &id_after);

    for (i = 0; i < n; i++)
	echo_child_stop(&w[i].child);
}

/* ===================================================================
 * Combined SEND|RCV RPC, several clients (#868)
 *
 * The client of every row above but `comb' makes two calls, a send and a
 * receive.  An RPC as MIG's stubs make it sends and receives in one call on its
 * reply port, and only that reaches the request side of mach_msg's hot path, so
 * `comb' was the one row of that shape, with one client and its server, in one
 * task.  These have n clients, each with a port pair of its own:
 *
 *   same-space  each server is a thread of this task, so n threads use one
 *		 ipc_space at once;
 *   inter-task  each server is a task of its own, answering as
 *		 mach_msg_server() does: an RPC as the system makes it.
 *
 * Each client warms its pair up before the others are released.  As with
 * `icc', a run is a draw of where its threads land, so it is repeated in the
 * boot and asked for by name.
 * =================================================================== */

typedef struct {
    mach_port_t		echo_port;
    mach_port_t		reply_port;
    echo_child_t	child;		/* inter-task only */
    int			iters;
    pthread_t		th;
} ccomb_worker_t;

static volatile int	g_ccomb_ready;	/* workers whose warmup is done */

/* The reply and the next request in one call, as mach_msg_server() makes them. */
static void __attribute__((noreturn, used))
child_combined_entry(void)
{
    bench_recv_buf_t	buf;
    mach_msg_option_t	opt = MACH_RCV_MSG;
    mach_msg_size_t	send_size = 0;

    for (;;) {
	BENCH_CALL(mach_msg(&buf.head, opt, send_size, sizeof(buf), CHILD_RECV_NAME,
		 MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL));
	buf.head.msgh_bits	 = MACH_MSGH_BITS(MACH_MSG_TYPE_MOVE_SEND_ONCE, 0);
	buf.head.msgh_size	 = sizeof(bench_null_msg_t);
	buf.head.msgh_local_port = MACH_PORT_NULL;
	buf.head.msgh_id	+= 100;
	opt	  = MACH_SEND_MSG | MACH_RCV_MSG;
	send_size = sizeof(bench_null_msg_t);
    }
}

static void
ccomb_round_trip(ccomb_worker_t *w)
{
    bench_recv_buf_t	buf;	/* one buffer: send from it, receive into it */

    buf.head.msgh_bits =
	MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, MACH_MSG_TYPE_MAKE_SEND_ONCE);
    buf.head.msgh_size	      = sizeof(bench_null_msg_t);
    buf.head.msgh_remote_port = w->echo_port;
    buf.head.msgh_local_port  = w->reply_port;
    buf.head.msgh_id	      = 1;

    BENCH_CALL(mach_msg(&buf.head, MACH_SEND_MSG | MACH_RCV_MSG,
	     sizeof(bench_null_msg_t), sizeof(buf), w->reply_port,
	     MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL));
}

static void *
ccomb_worker_func(void *arg)
{
    ccomb_worker_t	*w = (ccomb_worker_t *)arg;
    int			i;

    for (i = 0; i < WARMUP_ITERS; i++)
	ccomb_round_trip(w);
    __sync_fetch_and_add(&g_ccomb_ready, 1);

    /* Released with the others, yielding while it waits: cc_worker_func(). */
    while (!g_cc_go)
	(void) syscall_thread_switch(MACH_PORT_NULL, SWITCH_OPTION_NONE, 0);

    for (i = 0; i < w->iters; i++)
	ccomb_round_trip(w);
    return (void *)0;
}

static const char *
ccomb_label(int n, int intertask)
{
    switch (n) {
    case 1:  return intertask ? "combined inter-task x1" : "combined same-space x1";
    case 2:  return intertask ? "combined inter-task x2" : "combined same-space x2";
    case 4:  return intertask ? "combined inter-task x4" : "combined same-space x4";
    default: return "combined";
    }
}

/* Answers 0, or -1 with what it set up for this client taken down. */
static int
ccomb_pair_start(ccomb_worker_t *w, const char *label, int intertask)
{
    kern_return_t	kr;

    if (intertask) {
	if (child_start(label, &w->child, child_combined_entry) != 0)
	    return -1;
	w->echo_port = w->child.to_child;
    } else {
	kr = mach_port_allocate(mach_task_self(),
				MACH_PORT_RIGHT_RECEIVE, &w->echo_port);
	if (kr) { printf("  %s: port alloc failed %d\n", label, kr); return -1; }
	kr = mach_port_insert_right(mach_task_self(), w->echo_port,
				    w->echo_port, MACH_MSG_TYPE_MAKE_SEND);
	if (kr) {
	    printf("  %s: insert right failed %d\n", label, kr);
	    mach_port_destroy(mach_task_self(), w->echo_port);
	    return -1;
	}
	spawn_echo(label, combined_echo_thread_func, w->echo_port);
    }
    w->reply_port = mach_reply_port();
    return 0;
}

static void
ccomb_pair_stop(ccomb_worker_t *w, int intertask)
{
    if (intertask)
	echo_child_stop(&w->child);
    else
	mach_port_destroy(mach_task_self(), w->echo_port);
    mach_port_destroy(mach_task_self(), w->reply_port);
}

static void
bench_concurrent_combined(int n, int intertask, int iters_per_thread)
{
    ccomb_worker_t	w[MAX_CC_THREADS];
    handoff_snap_t	ho_before = { 0 }, ho_after = { 0 };
    idle_snap_t	id_before = { 0 }, id_after = { 0 };
    cpu_busy_snap_t	cpu_before = { 0 }, cpu_after = { 0 };
    int			id_ok = 0, cpu_ok = 0;
    int			ho_ok, i, started;
    tvalspec_t		t0, t1;
    unsigned long long	total_ns;
    long		total_rpc;
    const char		*label;

    if (n > MAX_CC_THREADS)
	n = MAX_CC_THREADS;
    label = ccomb_label(n, intertask);

    g_cc_go = 0;
    g_ccomb_ready = 0;
    for (started = 0; started < n; started++) {
	w[started].iters = iters_per_thread;
	if (ccomb_pair_start(&w[started], label, intertask) != 0)
	    break;
    }
    if (started < n) {
	printf("  %s: %d of %d servers started -- not measured\n",
	       label, started, n);
	for (i = 0; i < started; i++)
	    ccomb_pair_stop(&w[i], intertask);
	return;
    }

    /* Let the children settle, as bench_inter_rpc() does for one. */
    thread_switch(MACH_PORT_NULL, SWITCH_OPTION_DEPRESS, 10);

    for (i = 0; i < n; i++)
	pthread_create(&w[i].th, NULL, ccomb_worker_func, &w[i]);
    while (g_ccomb_ready < n)
	(void) syscall_thread_switch(MACH_PORT_NULL, SWITCH_OPTION_NONE, 0);

    ho_ok = handoff_snap(&ho_before);

    id_ok = idle_snap(&id_before);
    cpu_ok = cpu_busy_snap(&cpu_before);
    get_time(&t0);
    g_cc_go = 1;
    for (i = 0; i < n; i++)
	pthread_join(w[i].th, NULL);
    get_time(&t1);
    cpu_ok &= cpu_busy_snap(&cpu_after);
    ho_ok &= handoff_snap(&ho_after);
    id_ok &= idle_snap(&id_after);

    total_ns  = elapsed_ns(&t0, &t1);
    total_rpc = (long)n * iters_per_thread;
    printf("  %s   %ld RPCs in %llu ns  (%llu ns/RPC aggregate)\n",
	   label, total_rpc, total_ns,
	   total_ns / (total_rpc ? total_rpc : 1));
    bench_report_failed(label);
    print_handoff_stats(label, ho_ok, &ho_before, &ho_after);
    print_idle_stats(label, id_ok, &id_before, &id_after);
    print_cpu_busy(label, cpu_ok, &cpu_before, &cpu_after);

    for (i = 0; i < n; i++)
	ccomb_pair_stop(&w[i], intertask);
}

/* ===================================================================
 * Senders that do not block (#777)
 *
 * Every sender in the suites above blocks right after it sends, which is the
 * case the hand-off on block was made for.  #777 makes the hand-off happen
 * only where the kernel knows the sender blocks, and these two suites are the
 * cases that change makes a difference to -- a sender that does NOT block next:
 *
 *   prod  a producer that sends a message, works PROD_WORK_US without
 *	   blocking, and sends the next: a plain send, no option bit.  Where
 *	   every send bets on a block (-X before #777), the consumer it wakes is
 *	   queued behind it on its processor until a tick, a quantum, or a full
 *	   queue makes the producer stop.
 *   srvq  a server with requests queued: several clients, each in an RPC of
 *	   its own (the send and the receive of the reply in one call, as MIG's
 *	   stubs make it), to one server whose reply and next receive are one
 *	   call (as mach_msg_server() makes it).  With a request already queued
 *	   the server's reply does not block, and the client it answers must not
 *	   wait behind it.
 *
 * Both say how long the woken thread waited -- the consumer from a message's
 * send to its receive, a client a whole round trip -- in TSC ticks, turned into
 * microseconds by a rate this task measures against the clock first.  #777's
 * question is how many of those waits reach a millisecond.  The children are
 * created after the measurement, so their copy of this memory holds the rate:
 * they may not call MIG, and do not need to.
 * =================================================================== */

static inline unsigned long long
bench_tsc(void)
{
    unsigned int	lo, hi;

    __asm__ __volatile__("rdtsc" : "=a"(lo), "=d"(hi));
    return ((unsigned long long)hi << 32) | lo;
}

static unsigned long long	g_tsc_per_us;	/* 0 until measured */

/*
 * The TSC's rate against the clock, measured once: the clock read twice, around
 * TSC_CAL_TICKS of the TSC spun through -- 20 to 70 ms on the machines measured.
 *
 * ⚠️ TWO READINGS OF THE CLOCK, NOT A LOOP OF THEM.  The clock can step back by
 * a little between two readings on two processors (#318), and elapsed_ns() then
 * answers nearly 2^64.  The first version polled the clock until 20 ms had gone
 * and ended at once on such a step, with a rate of 0 (KVM, four processors,
 * 03/11); the second started again on one, and on omen's metal, at ccac34fd,
 * met one in each of ten tries.  Two readings tens of milliseconds apart are
 * not undone by a step of microseconds.  A rate outside 100 MHz to 20 GHz is
 * still refused, and a refusal says what it saw.
 */
#define	TSC_CAL_TICKS	(1ULL << 26)

static int
tsc_calibrate(const char *label)
{
    tvalspec_t		t0, t1;
    unsigned long long	c0, c1;
    unsigned long	spins;
    long long		d;
    int			tries;

    if (g_tsc_per_us != 0)
	return 0;
    for (tries = 0; tries < 3; tries++) {
	get_time(&t0);
	c0 = bench_tsc();
	/* Bounded: a TSC that stopped must not hold the benchmark for ever. */
	for (spins = 0; bench_tsc() - c0 < TSC_CAL_TICKS && spins < (1UL << 30);
	     spins++)
	    ;
	c1 = bench_tsc();
	get_time(&t1);
	d = ((long long)t1.tv_sec - (long long)t0.tv_sec) * 1000000000LL +
	    ((long long)t1.tv_nsec - (long long)t0.tv_nsec);
	if (d > 1000000LL) {
	    g_tsc_per_us = (c1 - c0) * 1000ULL / (unsigned long long)d;
	    if (g_tsc_per_us >= 100 && g_tsc_per_us <= 20000)
		return 0;
	}
	printf("  %s: the TSC ran %llu ticks in %lld ns of the clock -- "
	       "refused\n", label, c1 - c0, d);
	g_tsc_per_us = 0;
    }
    printf("  %s: the TSC's rate could not be measured in %d tries -- not "
	   "measured\n", label, tries);
    return -1;
}

/* How long woken threads waited, by decade of microseconds. */
#define	WAIT_BUCKETS	5	/* < 10 us, < 100 us, < 1 ms, < 10 ms, more */

typedef struct {
    unsigned int	n;
    unsigned int	bucket[WAIT_BUCKETS];
    unsigned long long	max_us;
} wait_hist_t;

/*
 * `from' and `to' may be read on two processors.  Their TSCs run together on
 * every machine this measures, but a reading that comes out before the stamp
 * is counted as no wait rather than as an unsigned wrap.
 */
static void
wait_hist_add(wait_hist_t *h, unsigned long long from, unsigned long long to)
{
    unsigned long long	us;
    int			b;

    us = (to > from && g_tsc_per_us != 0) ? (to - from) / g_tsc_per_us : 0;
    b = us < 10 ? 0 : us < 100 ? 1 : us < 1000 ? 2 : us < 10000 ? 3 : 4;
    h->n++;
    h->bucket[b]++;
    if (us > h->max_us)
	h->max_us = us;
}

static void
wait_hist_merge(wait_hist_t *into, const wait_hist_t *h)
{
    int	b;

    into->n += h->n;
    for (b = 0; b < WAIT_BUCKETS; b++)
	into->bucket[b] += h->bucket[b];
    if (h->max_us > into->max_us)
	into->max_us = h->max_us;
}

static void
wait_hist_print(const char *label, const wait_hist_t *h)
{
    printf("  [wait] %-28s %u: %u under 10 us, %u under 100 us, %u under "
	   "1 ms, %u under 10 ms, %u longer; max %llu us; %u of 1 ms or more\n",
	   label, h->n, h->bucket[0], h->bucket[1], h->bucket[2], h->bucket[3],
	   h->bucket[4], h->max_us, h->bucket[3] + h->bucket[4]);
}

/* ---- prod: a producer that does not wait ---- */

#define	PROD_MSGS	500
#define	PROD_WORK_US	2000	/* the producer's work between two sends */

/*
 * 🔑 WHOSE IS A LONG WAIT: THE SCHEDULER'S, OR THE WHOLE MACHINE'S.
 *
 * On omen's metal, at the first measurement, a few waits a boot still reached
 * 2.5 ms with the hand-off out of the way.  A wait the kernel caused leaves the
 * rest of the machine running; one that stopped every processor -- a system
 * management interrupt, firmware -- stops a thread spinning elsewhere too.  So
 * the consumer notes when each wait of a millisecond or more began, and a
 * thread of this task spins beside the producer noting every gap of 100 us or
 * more in its own reading of the TSC: a long wait with a gap at the same time
 * is the machine's.
 */
#define	PROD_LONG_MAX	8	/* noted, of each kind */
#define	PROD_LONG_US	1000
#define	STALL_GAP_US	100

typedef struct {
    mach_msg_header_t	head;
    unsigned long long	stamp;	/* bench_tsc() at the send */
    unsigned int	done;	/* 1: answer the histogram, start a new one */
    unsigned int	pad;
} prod_msg_t;

/*
 * 🔑 THE WAIT IN NANOSECONDS, NOT IN BUCKETS (#738).  The histogram's buckets
 * are ten times apart, and its first, under 10 us, holds a consumer woken by an
 * IPI out of HLT and one woken by a store out of MWAIT alike -- the difference
 * #738's A/B has to read.  So the consumer also keeps every wait of the round,
 * in TSC ticks, and answers the least, the median, the 90th and the 99th
 * percentile and the most, in nanoseconds: the nearest rank, the least wait
 * with at least that share of the round at or under it.  It sorts them itself
 * at the round's end, by insertion, since there are PROD_MSGS of them and the
 * child may call nothing; and the most is the histogram's max, in other units,
 * which a reader can hold the two lines to.
 */
#define	PROD_RANKS	5	/* least, median, p90, p99, most */

static const unsigned int	prod_rank_per_mille[PROD_RANKS] = { 0, 500, 900, 990, 1000 };
static unsigned long long	prod_wait_tsc[PROD_MSGS];	/* the consumer's, in its copy */

typedef struct {
    mach_msg_header_t	head;
    wait_hist_t		hist;
    unsigned int	nlong;	/* waits of PROD_LONG_US or more, all of them */
    unsigned int	nwait;	/* #738: waits kept, at most PROD_MSGS */
    unsigned long long	long_at[PROD_LONG_MAX];	/* the send's TSC */
    unsigned long long	long_us[PROD_LONG_MAX];
    unsigned long long	wait_ns[PROD_RANKS];	/* #738: by prod_rank_per_mille */
} prod_answer_t;

/* #738: the round's waits sorted, and their ranks into the answer. */
static void
prod_wait_ranks(prod_answer_t *o)
{
    unsigned int	i, j, k, n = o->nwait;
    unsigned long long	v;

    for (i = 1; i < n; i++) {
	v = prod_wait_tsc[i];
	for (j = i; j > 0 && prod_wait_tsc[j - 1] > v; j--)
	    prod_wait_tsc[j] = prod_wait_tsc[j - 1];
	prod_wait_tsc[j] = v;
    }
    for (i = 0; i < PROD_RANKS; i++) {
	if (n == 0 || g_tsc_per_us == 0) {
	    o->wait_ns[i] = 0;
	    continue;
	}
	k = prod_rank_per_mille[i] == 0 ? 0
	    : (prod_rank_per_mille[i] * n + 999) / 1000 - 1;
	o->wait_ns[i] = prod_wait_tsc[k] * 1000 / g_tsc_per_us;
    }
}

static void __attribute__((noreturn, used))
child_prod_entry(void)
{
    struct { prod_msg_t m; char trailer[64]; }	in;
    prod_answer_t				out;
    unsigned long long				now, us;

    memset(&out, 0, sizeof out);
    for (;;) {
	mach_msg(&in.m.head, MACH_RCV_MSG, 0, sizeof(in), CHILD_RECV_NAME,
		 MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
	now = bench_tsc();
	if (!in.m.done) {
	    wait_hist_add(&out.hist, in.m.stamp, now);
	    if (out.nwait < PROD_MSGS)
		prod_wait_tsc[out.nwait++] = now > in.m.stamp ? now - in.m.stamp : 0;
	    us = (now > in.m.stamp && g_tsc_per_us != 0)
		? (now - in.m.stamp) / g_tsc_per_us : 0;
	    if (us >= PROD_LONG_US) {
		if (out.nlong < PROD_LONG_MAX) {
		    out.long_at[out.nlong] = in.m.stamp;
		    out.long_us[out.nlong] = us;
		}
		out.nlong++;
	    }
	    continue;
	}
	prod_wait_ranks(&out);
	out.head.msgh_bits	  = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0);
	out.head.msgh_size	  = sizeof(out);
	out.head.msgh_remote_port = CHILD_SEND_NAME;
	out.head.msgh_local_port  = MACH_PORT_NULL;
	out.head.msgh_id	  = 777;
	mach_msg(&out.head, MACH_SEND_MSG, sizeof(out), 0, MACH_PORT_NULL,
		 MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
	memset(&out, 0, sizeof out);
    }
}

static volatile int		g_stall_stop;
static unsigned int		g_nstall;	/* gaps seen, all of them */
static unsigned long long	g_stall_at[PROD_LONG_MAX];
static unsigned long long	g_stall_us[PROD_LONG_MAX];

/* Spins until told to stop, noting each gap of STALL_GAP_US or more. */
static void *
stall_watch_func(void *arg)
{
    unsigned long long	last, now, gap = STALL_GAP_US * g_tsc_per_us;

    (void)arg;
    last = bench_tsc();
    while (!g_stall_stop) {
	now = bench_tsc();
	if (now - last >= gap) {
	    if (g_nstall < PROD_LONG_MAX) {
		g_stall_at[g_nstall] = last;
		g_stall_us[g_nstall] = (now - last) / g_tsc_per_us;
	    }
	    g_nstall++;
	}
	last = now;
    }
    return (void *)0;
}

/* "N: at +T us for D us, ..." -- times from `t0', the first `n' of `count'. */
static void
print_long_list(const char *tag, const char *label, const char *what,
		unsigned int count, const unsigned long long *at,
		const unsigned long long *dur, unsigned long long t0)
{
    unsigned int	i, n = count < PROD_LONG_MAX ? count : PROD_LONG_MAX;

    printf("  [%s] %-28s %u %s", tag, label, count, what);
    for (i = 0; i < n; i++)
	printf("%s at +%llu us for %llu us", i ? "," : ":",
	       (at[i] > t0 && g_tsc_per_us != 0) ? (at[i] - t0) / g_tsc_per_us : 0,
	       dur[i]);
    printf("\n");
}

static void
prod_send(echo_child_t *c, unsigned int done)
{
    prod_msg_t	m;

    m.head.msgh_bits	    = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0);
    m.head.msgh_size	    = sizeof(m);
    m.head.msgh_remote_port = c->to_child;
    m.head.msgh_local_port  = MACH_PORT_NULL;
    m.head.msgh_id	    = 1;
    m.done		    = done;
    m.pad		    = 0;
    m.stamp		    = bench_tsc();
    mach_msg(&m.head, MACH_SEND_MSG, sizeof(m), 0, MACH_PORT_NULL,
	     MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
}

/*
 * 🔑 THREE PROCESSORS OR NOTHING (#738).  The consumer must find a processor
 * with nothing to do, to be woken on.  The producer works on one, and the
 * thread watching for the machine's gaps spins on another, so below three the
 * consumer waits on a busy processor for a tick, every time: its waits are the
 * quantum's, neither an idle processor's wake nor the hand-off's queue (#777),
 * and they read like a result -- under KVM at -smp 2 a median of 8 ms, 390 of
 * the 500 waits past a millisecond, and not one wake of an idle processor
 * counted.  So below three, or where the host does not say how many it has,
 * prod says why and measures nothing.  Answers the processors available, or
 * -1.
 */
static int
prod_processors(void)
{
    host_basic_info_data_t	info;
    mach_msg_type_number_t	count = HOST_BASIC_INFO_COUNT;

    if (host_info(host_port, HOST_BASIC_INFO, (host_info_t)&info,
		  &count) != KERN_SUCCESS || count < HOST_BASIC_INFO_COUNT)
	return -1;
    return info.avail_cpus;
}

static void
bench_producer(void)
{
    const char		*label = "producer, 2 ms between sends";
    echo_child_t	c;
    struct { prod_answer_t a; char trailer[64]; }	ans;
    handoff_snap_t	ho_before = { 0 }, ho_after = { 0 };
    idle_snap_t	id_before = { 0 }, id_after = { 0 };
    int			id_ok = 0;
    int			ho_ok = 0, i, round, ncpu;
    unsigned long long	t, t0 = 0;
    pthread_t		watch;

    /* One printf for the line: another writer's line between two would cut it (#757). */
    ncpu = prod_processors();
    if (ncpu < 0) {
	printf("  %s   NOT ASKED -- host_info(HOST_BASIC_INFO) did not say how "
	       "many processors there are, and the consumer needs a third with "
	       "nothing to do, to be woken on\n", label);
	return;
    }
    if (ncpu < 3) {
	printf("  %s   NOT ASKED -- %d processor(s): the producer works on one "
	       "and the thread watching for the machine's gaps spins on another, "
	       "and the consumer needs a third with nothing to do, to be woken "
	       "on\n", label, ncpu);
	return;
    }
    if (tsc_calibrate(label) != 0)
	return;
    if (child_start(label, &c, child_prod_entry) != 0)
	return;
    thread_switch(MACH_PORT_NULL, SWITCH_OPTION_DEPRESS, 10);

    /* Round 0 warms the pair up and its answer is thrown away. */
    for (round = 0; round < 2; round++) {
	int	msgs = round == 0 ? 20 : PROD_MSGS;

	if (round == 1) {
	    g_stall_stop = 0;
	    g_nstall = 0;
	    pthread_create(&watch, NULL, stall_watch_func, NULL);
	    ho_ok = handoff_snap(&ho_before);
	    id_ok = idle_snap(&id_before);
	    t0 = bench_tsc();
	}
	for (i = 0; i < msgs; i++) {
	    prod_send(&c, 0);
	    t = bench_tsc();
	    while (bench_tsc() - t < PROD_WORK_US * g_tsc_per_us)
		;
	}
	if (round == 1) {
	    ho_ok &= handoff_snap(&ho_after);
	    id_ok &= idle_snap(&id_after);
	    g_stall_stop = 1;
	    pthread_join(watch, NULL);
	}
	prod_send(&c, 1);
	mach_msg(&ans.a.head, MACH_RCV_MSG, 0, sizeof(ans), c.to_parent,
		 MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
    }

    printf("  %s   %d messages to a consumer in a task of its own\n",
	   label, PROD_MSGS);
    wait_hist_print(label, &ans.a.hist);
    printf("  [wait-ns] %-28s %u: least %llu, median %llu, p90 %llu, p99 %llu, "
	   "most %llu\n", label, ans.a.nwait, ans.a.wait_ns[0], ans.a.wait_ns[1],
	   ans.a.wait_ns[2], ans.a.wait_ns[3], ans.a.wait_ns[4]);
    print_long_list("long", label, "wait(s) of 1 ms or more", ans.a.nlong,
		    ans.a.long_at, ans.a.long_us, t0);
    print_long_list("stall", label, "gap(s) of 100 us or more on a thread "
		    "spinning beside it", g_nstall, g_stall_at, g_stall_us, t0);
    print_handoff_stats(label, ho_ok, &ho_before, &ho_after);
    print_idle_stats(label, id_ok, &id_before, &id_after);
    echo_child_stop(&c);
}

/* ---- srvq: a server with requests queued ---- */

#define	SRVQ_WORK_US	5	/* the server's work on each request */
#define	SRVQ_ITERS	5000	/* round trips a client */

static void __attribute__((noreturn, used))
child_srvq_entry(void)
{
    bench_recv_buf_t	buf;
    mach_msg_option_t	opt = MACH_RCV_MSG;
    mach_msg_size_t	send_size = 0;
    unsigned long long	t;

    for (;;) {
	BENCH_CALL(mach_msg(&buf.head, opt, send_size, sizeof(buf), CHILD_RECV_NAME,
		 MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL));
	t = bench_tsc();
	while (bench_tsc() - t < SRVQ_WORK_US * g_tsc_per_us)
	    ;
	/*
	 * The reply, to the send-once right the request carried, and the next
	 * request, in one call, as mach_msg_server() makes them.
	 */
	buf.head.msgh_bits	 = MACH_MSGH_BITS(MACH_MSG_TYPE_MOVE_SEND_ONCE, 0);
	buf.head.msgh_size	 = sizeof(bench_null_msg_t);
	buf.head.msgh_local_port = MACH_PORT_NULL;
	buf.head.msgh_id	+= 100;
	opt	  = MACH_SEND_MSG | MACH_RCV_MSG;
	send_size = sizeof(bench_null_msg_t);
    }
}

typedef struct {
    mach_port_t	server;		/* this task's send right to the server */
    mach_port_t	reply;		/* this client's reply port */
    int		iters;
    wait_hist_t	hist;
    pthread_t	th;
} srvq_client_t;

static volatile int	g_srvq_ready, g_srvq_go;

static void *
srvq_client_func(void *arg)
{
    srvq_client_t	*c = (srvq_client_t *)arg;
    bench_recv_buf_t	buf;
    unsigned long long	t;
    int			i;

    for (i = -WARMUP_ITERS; i < c->iters; i++) {
	if (i == 0) {
	    __sync_fetch_and_add(&g_srvq_ready, 1);
	    while (!g_srvq_go)
		(void) syscall_thread_switch(MACH_PORT_NULL,
					     SWITCH_OPTION_NONE, 0);
	}
	buf.head.msgh_bits =
	    MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, MACH_MSG_TYPE_MAKE_SEND_ONCE);
	buf.head.msgh_size	  = sizeof(bench_null_msg_t);
	buf.head.msgh_remote_port = c->server;
	buf.head.msgh_local_port  = c->reply;
	buf.head.msgh_id	  = 1;
	t = bench_tsc();
	BENCH_CALL(mach_msg(&buf.head, MACH_SEND_MSG | MACH_RCV_MSG,
		 sizeof(bench_null_msg_t), sizeof(buf), c->reply,
		 MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL));
	if (i >= 0)
	    wait_hist_add(&c->hist, t, bench_tsc());
    }
    return (void *)0;
}

static void
bench_server_queue(int k)
{
    char		label[64];
    echo_child_t	s;
    srvq_client_t	c[MAX_CC_THREADS];
    handoff_snap_t	ho_before = { 0 }, ho_after = { 0 };
    idle_snap_t	id_before = { 0 }, id_after = { 0 };
    int			id_ok = 0;
    wait_hist_t		all;
    tvalspec_t		t0, t1;
    unsigned long long	total_ns;
    long		total_rpc;
    int			i, ho_ok;

    if (k > MAX_CC_THREADS)
	k = MAX_CC_THREADS;
    snprintf(label, sizeof label, "server with requests queued x%d", k);
    if (tsc_calibrate(label) != 0)
	return;
    if (child_start(label, &s, child_srvq_entry) != 0)
	return;
    thread_switch(MACH_PORT_NULL, SWITCH_OPTION_DEPRESS, 10);

    g_srvq_ready = 0;
    g_srvq_go = 0;
    for (i = 0; i < k; i++) {
	memset(&c[i], 0, sizeof c[i]);
	c[i].server = s.to_child;
	c[i].iters = SRVQ_ITERS;
	mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE,
			   &c[i].reply);
	pthread_create(&c[i].th, NULL, srvq_client_func, &c[i]);
    }
    while (g_srvq_ready < k)
	(void) syscall_thread_switch(MACH_PORT_NULL, SWITCH_OPTION_NONE, 0);

    ho_ok = handoff_snap(&ho_before);

    id_ok = idle_snap(&id_before);
    get_time(&t0);
    g_srvq_go = 1;
    for (i = 0; i < k; i++)
	pthread_join(c[i].th, NULL);
    get_time(&t1);
    ho_ok &= handoff_snap(&ho_after);
    id_ok &= idle_snap(&id_after);

    memset(&all, 0, sizeof all);
    for (i = 0; i < k; i++)
	wait_hist_merge(&all, &c[i].hist);
    total_ns  = elapsed_ns(&t0, &t1);
    total_rpc = (long)k * SRVQ_ITERS;
    printf("  %s   %ld RPCs in %llu ns  (%llu ns/RPC aggregate)\n",
	   label, total_rpc, total_ns, total_ns / (total_rpc ? total_rpc : 1));
    bench_report_failed(label);
    wait_hist_print(label, &all);
    print_handoff_stats(label, ho_ok, &ho_before, &ho_after);
    print_idle_stats(label, id_ok, &id_before, &id_after);

    for (i = 0; i < k; i++)
	mach_port_destroy(mach_task_self(), c[i].reply);
    echo_child_stop(&s);
}

/*
 * #319: concurrency sweep with median-of-N for CLEAN scaling numbers.  At the
 * current CPU count (set at boot, -cN), run the concurrent same-space RPC
 * workload at increasing thread counts; for each, take the median over
 * SCALE_RUNS runs (a warmup run is discarded) to kill the single-run variance.
 * Report aggregate ns/RPC -- the run's wall time over all its T * SCALE_ITERS
 * RPCs -- and the throughput against thr=1, which is base / nspr.  This
 * stresses the scheduler/runq + IPC wakeup (the #319 target): perfect scaling
 * makes the aggregate fall as 1/T up to the CPU count, the throughput rising to
 * that count and no further; a bottleneck keeps the aggregate flat or makes it
 * rise.  One boot = one clean curve for that CPU count; reboot with -cN for the
 * rest.
 *
 * 🔴 #556: THIS PRINTED T * base / nspr UNDER "speedup vs 1".  A run that does
 * not scale at all keeps the aggregate flat, and that printed T: 15.47x for
 * thr=16 on ONE processor, a number no processor can do, under a heading that
 * called it a result.  Perfect scaling on enough processors (nspr = base / T)
 * would have printed T squared.  The ratio of throughputs is base / nspr: 1.00x
 * on one processor whatever T.
 */
static void
bench_scale(void)
{
    static const int	tc[] = { 1, 2, 4, 6, 8, 12, 16, 24, 32 };
    int			ntc = (int)(sizeof(tc) / sizeof(tc[0]));
    int			send = (int)sizeof(bench_null_msg_t);
    unsigned long long	base_nspr = 0;
    int			i, r, a, b;

    printf("    thr   med ns/RPC(aggr)   throughput vs 1\n");
    for (i = 0; i < ntc; i++) {
	int			T = tc[i];
	unsigned long long	s[SCALE_RUNS], med, nspr, sx100;

	if (T > MAX_CC_THREADS)
	    break;

	(void) cc_run_once(T, send, SCALE_ITERS / 4);	/* warmup, discarded */
	for (r = 0; r < SCALE_RUNS; r++)
	    s[r] = cc_run_once(T, send, SCALE_ITERS);
	/* insertion sort of SCALE_RUNS samples -> median (no qsort/stdlib) */
	for (a = 1; a < SCALE_RUNS; a++) {
	    unsigned long long key = s[a];
	    for (b = a - 1; b >= 0 && s[b] > key; b--)
		s[b + 1] = s[b];
	    s[b + 1] = key;
	}
	med  = s[SCALE_RUNS / 2];
	nspr = med / ((unsigned long)T * SCALE_ITERS);
	if (nspr == 0)
	    nspr = 1;
	if (i == 0)
	    base_nspr = nspr;
	sx100 = base_nspr * 100 / nspr;		/* throughput x100, against thr=1 */
	printf("    %-4d  %-15llu   %llu.%02llux\n",
	       T, nspr, sx100 / 100, sx100 % 100);
    }
}

/* ===================================================================
 * pmap concurrent-fault stress (#338: split page-table locks)
 *
 * N worker threads (oversubscribed vs CPUs) each loop: mmap a private
 * anonymous chunk, write every page (faults it in -> pmap_enter on this
 * address space), read every page back checking the value (a racing
 * pmap_remove/enter or a missed TLB shootdown would corrupt it), then
 * munmap (-> pmap_remove).  All in ONE address space across all CPUs,
 * so it hammers the per-PT-page pt-locks, the pmd_same recheck, the
 * enter<->activate TLB barrier and the protocol-2/3 ordering -- the
 * paths KVM (TSO) cannot exercise.  Completion = no deadlock; the value
 * check = no corruption.
 * =================================================================== */

#define MAX_FAULT_THREADS	32

static volatile int	g_fault_go;
static volatile int	g_fault_err;

typedef struct {
    int			id;
    int			iters;
    int			chunk_kb;
    pthread_t		th;
    unsigned long	checksum;
} fault_worker_t;

static void *
fault_worker_func(void *arg)
{
    fault_worker_t	*w = (fault_worker_t *)arg;
    vm_size_t		sz = (vm_size_t)w->chunk_kb * 1024;
    unsigned long	sum = 0;
    int			it;
    vm_size_t		off;

    /* Same barrier, same defect, same fix -- see cc_worker_func above. */
    while (!g_fault_go)
	(void) syscall_thread_switch(MACH_PORT_NULL, SWITCH_OPTION_NONE, 0);

    for (it = 0; it < w->iters; it++) {
	vm_address_t	addr = 0;
	volatile char	*p;

	/* Mach-native anonymous map (== mmap MAP_ANON under the hood); the
	 * sa_mach header shadow makes <sys/mman.h> clash on off_t. */
	if (vm_allocate(mach_task_self(), &addr, sz, TRUE) != KERN_SUCCESS) {
	    g_fault_err = 1;
	    continue;
	}
	p = (volatile char *)addr;
	/* fault every page in (pmap_enter) */
	for (off = 0; off < sz; off += 4096)
	    p[off] = (char)((off >> 12) + it + w->id);
	/* read back: a racing remove/enter or stale TLB shows up here */
	for (off = 0; off < sz; off += 4096) {
	    if (p[off] != (char)((off >> 12) + it + w->id))
		g_fault_err = 1;
	    sum += (unsigned char)p[off];
	}
	vm_deallocate(mach_task_self(), addr, sz);	/* pmap_remove */
    }
    w->checksum = sum;
    return (void *)0;
}

static void
bench_fault_stress(int nthreads, int chunk_kb, int iters_per_thread)
{
    fault_worker_t	w[MAX_FAULT_THREADS];
    tvalspec_t		t0, t1;
    int			i;

    if (nthreads > MAX_FAULT_THREADS)
	nthreads = MAX_FAULT_THREADS;

    g_fault_go = 0;
    g_fault_err = 0;

    for (i = 0; i < nthreads; i++) {
	w[i].id		= i;
	w[i].iters	= iters_per_thread;
	w[i].chunk_kb	= chunk_kb;
	w[i].checksum	= 0;
	pthread_create(&w[i].th, NULL, fault_worker_func, &w[i]);
    }

    get_time(&t0);
    g_fault_go = 1;
    for (i = 0; i < nthreads; i++)
	pthread_join(w[i].th, NULL);
    get_time(&t1);

    {
	unsigned long long	total_ns = elapsed_ns(&t0, &t1);
	long			pages	 = (long)nthreads * iters_per_thread *
					   ((long)chunk_kb / 4);
	printf("  fault-stress x%-2d  %dKB x %d iters  "
	       "%ld page-faults in %llu ns  ->  %s\n",
	       nthreads, chunk_kb, iters_per_thread, pages, total_ns,
	       g_fault_err ? "**CORRUPTION/ERROR**" : "ok");
    }
}

/* ===================================================================
 * Radix overflow capability-table test (#331)
 *
 * Exercises the sparse-name code paths that the normal benchmark does
 * not: allocate_name at a high (sparse) index goes through the radix
 * overflow, a colliding index must be rejected with KERN_NAME_EXISTS,
 * and destroy must free the radix entry so the name can be re-used.
 * =================================================================== */

static void
test_radix_overflow(void)
{
    kern_return_t	kr;
    mach_port_t		self = mach_task_self();
    unsigned int	sparse = 0x100000;	/* 1M: well above the table */
    mach_port_t		name_a = (mach_port_t)((sparse << 8) | 0x11);
    mach_port_t		name_b = (mach_port_t)((sparse << 8) | 0x22); /* same idx, diff gen */
    mach_port_type_t	type;
    int			ok = 1;
    int			i;
    mach_port_t		names[8];

    /* 1) sparse allocate -> radix insert */
    kr = mach_port_allocate_name(self, MACH_PORT_RIGHT_RECEIVE, name_a);
    if (kr != KERN_SUCCESS) { printf("  radix: alloc sparse failed %d\n", kr); ok = 0; }

    /* 2) it must be found -> radix lookup */
    kr = mach_port_type(self, name_a, &type);
    if (kr != KERN_SUCCESS) { printf("  radix: type(sparse) failed %d\n", kr); ok = 0; }

    /* 3) colliding name (same index, different gen) -> KERN_NAME_EXISTS */
    kr = mach_port_allocate_name(self, MACH_PORT_RIGHT_RECEIVE, name_b);
    if (kr != KERN_NAME_EXISTS) {
	printf("  radix: collision expected KERN_NAME_EXISTS, got %d\n", kr);
	ok = 0;
    }

    /* 4) destroy -> radix delete */
    kr = mach_port_destroy(self, name_a);
    if (kr != KERN_SUCCESS) { printf("  radix: destroy(sparse) failed %d\n", kr); ok = 0; }

    /* 5) re-allocate the same name -> radix re-insert after delete */
    kr = mach_port_allocate_name(self, MACH_PORT_RIGHT_RECEIVE, name_a);
    if (kr != KERN_SUCCESS) { printf("  radix: re-alloc failed %d\n", kr); ok = 0; }
    (void) mach_port_destroy(self, name_a);

    /* 6) several sparse indices in different radix subtrees, then verify */
    for (i = 0; i < 8; i++) {
	names[i] = (mach_port_t)(((sparse + (i * 0x40000)) << 8) | 0x33);
	kr = mach_port_allocate_name(self, MACH_PORT_RIGHT_RECEIVE, names[i]);
	if (kr != KERN_SUCCESS) { printf("  radix: multi alloc[%d] failed %d\n", i, kr); ok = 0; }
    }
    for (i = 0; i < 8; i++) {
	kr = mach_port_type(self, names[i], &type);
	if (kr != KERN_SUCCESS) { printf("  radix: multi type[%d] failed %d\n", i, kr); ok = 0; }
    }
    for (i = 0; i < 8; i++)
	(void) mach_port_destroy(self, names[i]);

    printf("  radix overflow test: %s\n", ok ? "PASS" : "FAIL");
}

/* ===================================================================
 * Main
 * =================================================================== */

int
main(int argc, char **argv)
{
    kern_return_t	kr;
    unsigned int	suites;
    idle_snap_t		run_idle_before = { 0 }, run_idle_after = { 0 };
    int			run_idle_ok;

    /*
     * Step 1: Get privileged ports.
     */
    kr = bootstrap_ports(bootstrap_port,
			 &host_port,
			 &device_port,
			 &root_ledger_wired,
			 &root_ledger_paged,
			 &security_port);
    if (kr != KERN_SUCCESS)
	_exit(1);

    /*
     * Step 2: Initialize console + panic.
     */
    printf_init(device_port);
    /*
     * 🔴 AND GIVEN BACK (#511).  That port is bus authority -- configuration
     * space, MMIO, DMA, interrupts -- and this task wanted it to open a
     * console.  See the note above printf_init() in libmach/printf.c.
     */
    (void) mach_port_deallocate(mach_task_self(), device_port);
    panic_init(host_port);

    /* Mirror printf onto gpu_server's text plane (#222 follow-up).
     * Async because servers launch in parallel and gpu_server may not
     * be netname-registered yet when this main() runs. */
    (void)gpu_console_init_async("bench", 100u, 50u);

    suites = parse_suites(argc, argv);

    printf("\n");
    printf("=== OSFMK IPC Performance Benchmark ===\n");
    printf("    %d iterations per test, %d warmup\n", BENCH_ITERS, WARMUP_ITERS);

    /* #738: the wakeups of idle processors so far, and over the run below. */
    run_idle_ok = idle_snap(&run_idle_before);
    if (run_idle_ok)
	printf("    idle wakes since boot: %u IPI to a halted cpu, %u found "
	       "polling, %u in MWAIT, %u not yet waiting, %u own; %u HLT, %u "
	       "MWAIT\n", run_idle_before.knocks, run_idle_before.polling,
	       run_idle_before.mwait, run_idle_before.running,
	       run_idle_before.own, run_idle_before.halts,
	       run_idle_before.mwaits);
    else
	printf("    idle wakes: not counted by this kernel (host_info refused "
	       "HOST_IDLE_WAKE_INFO)\n");

    {
	host_ipc_cache_info_data_t	cinfo;
	mach_msg_type_number_t		cc = HOST_IPC_CACHE_INFO_COUNT;
	if (host_info(host_port, HOST_IPC_CACHE_INFO,
		      (host_info_t)&cinfo, &cc) == KERN_SUCCESS)
	    printf("    kmsg cache: %u slots/CPU, max msg size %u bytes\n\n",
		   cinfo.stash, cinfo.saved_size);
	else
	    printf("    kmsg cache: stats unavailable\n\n");
    }

    /*
     * Step 3: Get clock for timing.
     */
    kr = host_get_clock_service(host_port, REALTIME_CLOCK, &clock_port);
    if (kr != KERN_SUCCESS) {
	printf("(ipc_bench): clock_get failed: %d\n", kr);
	_exit(1);
    }

    /* ---------------------------------------------------------
     * Raw syscall benchmarks — measure SYSENTER/SYSEXIT cost
     * --------------------------------------------------------- */
    if (suites & SUITE_KRPC) {
	printf("--- Kernel RPC (where the MIG checks are) ---\n");
	bench_kernel_rpc(SYSCALL_BENCH_ITERS);
	printf("\n");
    }

    if (suites & SUITE_SYSCALL) {
	printf("--- Raw syscall (no IPC) ---\n");

	bench_mach_null(SYSCALL_BENCH_ITERS);
	bench_mach_print(SYSCALL_PRINT_ITERS);
	bench_cap_epoch(SYSCALL_BENCH_ITERS);		/* #744 */
	bench_cap_verify(SYSCALL_PRINT_ITERS);		/* #744: an HMAC each */

	printf("\n");
    }

    /*
     * 🔑 WHAT WILL AND WILL NOT RUN, SAID BEFORE ANY OF IT DOES (#552).
     *
     * «Benchmark complete» on its own is the sentence a reader takes for "all
     * of it ran", and the selector mask means that is usually false.  A suite
     * that prints nothing cannot be told from a suite that passed.
     *
     * 🔴 EARLY, BECAUSE A CUT RUN IS WHEN IT IS NEEDED -- but not FIRST, and
     * where it goes was measured rather than chosen.
     *
     * Version one sat above «Benchmark complete», which a cut run never
     * reaches: with ipc_bench in the default x86-64 bundle the harness ends the
     * run at cow_test's verdict (run-x86_64.sh: "cow_test ends the run, because
     * it is the LAST ENTRY IN THE BUNDLE") and the benchmark died after 18 of
     * its 67 lines.
     *
     * 🔥 Version two sat at the very top, and NEVER PRINTED.  Four boots to
     * establish what it is not: not the length (a 74-character line vanished,
     * and two 40-character ones vanished too), not the assembly across calls
     * (one printf per line vanished the same way), not the format (two CONSTANT
     * strings with no arguments vanished as well).  What survives is only the
     * LAST call before the next output, and the number lost grows with the
     * number added -- the accumulated text is discarded rather than written,
     * which is the mechanism #510 describes and had no confirmed specimen of.
     * Reported there.
     *
     * ⚠️ So it goes after the first two suites, where this task's output
     * demonstrably arrives: early enough for a cut run, late enough to exist.
     * Not a workaround for #510 -- that is a defect in printf -- but a
     * statement about where a line can be relied on until it is fixed.
     */
    {
	static const struct { unsigned bit; const char *name; } all_suites[] = {
	    { SUITE_KRPC,    "krpc" },    { SUITE_SYSCALL, "syscall" },
	    { SUITE_INTRA,   "intra" },   { SUITE_SLOW,    "slow" },
	    { SUITE_INTER,   "inter" },   { SUITE_COMB,    "comb" },
	    { SUITE_PORT,    "port" },    { SUITE_PORTS,   "ports" },
	    { SUITE_PP,      "pp" },      { SUITE_OOL,     "ool" },
	    { SUITE_MEM,     "mem" },     { SUITE_DISK,    "disk" },
	    { SUITE_FLIPC2,  "flipc2" },  { SUITE_CC,      "cc" },
	    { SUITE_FAULT,   "fault" },   { SUITE_SCALE,   "scale" },
	    { SUITE_ISWEEP,  "isweep" }, { SUITE_FORKRACE, "forkrace" },
	    { SUITE_ICC,     "icc" },     { SUITE_PROD,    "prod" },
	    { SUITE_SRVQ,    "srvq" },    { SUITE_CCOMB,   "ccomb" },
	};
	char		yes[160], no[160];	/* yes[] feeds the count only (see below) */
	unsigned	i, ny = 0, nn = 0;

	/*
	 * 🔴 ONE printf PER LINE, ASSEMBLED HERE FIRST.
	 *
	 * The first version built each line from a dozen printf calls -- an
	 * opening fragment, one per name, a closing newline -- and the
	 * "asked for" line NEVER ARRIVED: the log went straight from the kmsg
	 * cache line to "suites NOT asked for".  Measured, not guessed.
	 *
	 * 🔑 A line this console shows is a line one printf wrote.  Three
	 * times today a bench figure came out with another task's text spliced
	 * into it -- «ush$ null RPC», «ush: bound ctty ... null RPC» -- and
	 * #510 is open on printf dropping output on a device error while
	 * reporting the length as if it had not.  Anything assembled across
	 * calls is exposed to both.
	 */
	yes[0] = no[0] = '\0';
	for (i = 0; i < sizeof(all_suites)/sizeof(all_suites[0]); i++) {
	    char       *dst = (suites & all_suites[i].bit) ? yes : no;
	    unsigned   *n   = (suites & all_suites[i].bit) ? &ny : &nn;
	    const char *src = all_suites[i].name;
	    unsigned    len = 0;

	    while (dst[len] != '\0')
		len++;
	    if (len + 12 >= sizeof(yes))	/* both buffers are one size */
		continue;
	    if ((*n)++)
		dst[len++] = ' ';
	    while (*src != '\0')
		dst[len++] = *src++;
	    dst[len] = '\0';
	}

	/*
	 * ⚠️ DISCRIMINATOR #510: the long line printed in TWO short pieces.
	 * If both appear, the cause is the LENGTH; if one is missing, it is
	 * not.  The 74-character line disappeared twice out of two, while the
	 * 48-character one beside it always arrived.
	 */
	/*
	 * 🔴 ONE LINE, AND IT IS THE ONE THAT ARRIVES.
	 *
	 * There were two -- "asked for" and "NOT asked for" -- and the first
	 * NEVER PRINTED, wherever it was put.  Five boots to characterise it:
	 * not the length, not the assembly across calls, not the format, and
	 * not the position at the top of main.  Of the pair, only the LAST
	 * survives, and adding a third loses two.  Reported on #510, which
	 * describes that mechanism and had no confirmed specimen.
	 *
	 * 🔑 Dropping it costs nothing, which is why this is not a concession:
	 * the suites that DID run print their own results, so listing them adds
	 * nothing a reader cannot see.  What cannot be seen is what is missing,
	 * and that is the line kept.  A second line that silently does not
	 * arrive would be worse than no second line -- it would read as
	 * coverage.
	 */
	printf("--- suites NOT run: %s\n",
	       nn ? no : "(none, every suite was asked for)");

	/*
	 * ⚠️ `scale' gets a line of its own, because it is not merely one of
	 * sixteen: on one processor it stops making progress at thr=24 (#556).
	 * A reader who asks for it and gets a wedge should find the issue
	 * number here rather than in a CMakeLists.
	 */
	if (suites & SUITE_SCALE)
	    printf("--- note: scale wedges at thr=24 on a uniprocessor (#556)\n");
    }

    /* ---------------------------------------------------------
     * Intra-task benchmarks (thread-to-thread, same address space)
     * --------------------------------------------------------- */
    if (suites & SUITE_INTRA) {
	printf("--- Intra-task (thread-to-thread) ---\n");

	bench_intra_rpc("null RPC",
			(int)sizeof(bench_null_msg_t), BENCH_ITERS);
	bench_intra_rpc("128B inline RPC",
			(int)sizeof(bench_128_msg_t), BENCH_ITERS);
	bench_intra_rpc("1024B inline RPC",
			(int)sizeof(bench_1024_msg_t), BENCH_ITERS);
	bench_intra_rpc("4096B inline RPC",
			(int)sizeof(bench_4096_msg_t), BENCH_ITERS);

	printf("\n");
    }

    /* ---------------------------------------------------------
     * Slow-path receive: receiver always blocked before send.
     * --------------------------------------------------------- */
    if (suites & SUITE_SLOW) {
	printf("--- Slow-path receive (continuation path) ---\n");

	bench_slow_receive("null RPC (receiver blocked)",
			   (int)sizeof(bench_null_msg_t), BENCH_ITERS);
	bench_slow_receive("128B inline RPC (receiver blocked)",
			   (int)sizeof(bench_128_msg_t), BENCH_ITERS);
	bench_slow_receive("1024B inline RPC (receiver blocked)",
			   (int)sizeof(bench_1024_msg_t), BENCH_ITERS);
	bench_slow_receive("4096B inline RPC (receiver blocked)",
			   (int)sizeof(bench_4096_msg_t), BENCH_ITERS);

	printf("\n");
    }

    /* ---------------------------------------------------------
     * Inter-task benchmarks (task-to-task, separate address spaces)
     * --------------------------------------------------------- */
    if (suites & SUITE_INTER) {
	printf("--- Inter-task (task-to-task) ---\n");

	bench_inter_rpc("null RPC",
			(int)sizeof(bench_null_msg_t), BENCH_ITERS);
	bench_inter_rpc("128B inline RPC",
			(int)sizeof(bench_128_msg_t), BENCH_ITERS);
	bench_inter_rpc("1024B inline RPC",
			(int)sizeof(bench_1024_msg_t), BENCH_ITERS);
	bench_inter_rpc("4096B inline RPC",
			(int)sizeof(bench_4096_msg_t), BENCH_ITERS);

	printf("\n");
    }

    /* ---------------------------------------------------------
     * Concurrent task_create/task_terminate (#558) -- a provoker,
     * not a benchmark: it prints a count so that "it forked nothing"
     * cannot be read as "it forked and found nothing".
     * --------------------------------------------------------- */
    if (suites & SUITE_FORKRACE) {
	printf("--- Concurrent fork/destroy (#558) ---\n");

	bench_forkrace();

	printf("\n");
    }

    /* ---------------------------------------------------------
     * Inter-task swept by size, repeated within this boot (#446)
     * --------------------------------------------------------- */
    if (suites & SUITE_ISWEEP) {
	printf("--- Inter-task size sweep (%d repeats in this boot) ---\n",
	       ISWEEP_REPS);

	bench_inter_sweep(BENCH_ITERS);

	printf("\n");
    }

    /* ---------------------------------------------------------
     * Combined-trap (SEND|RCV) RPC -- exercises the mach_msg hotpath [#320]
     * --------------------------------------------------------- */
    if (suites & SUITE_COMB) {
	printf("--- Combined SEND|RCV intra-task (hotpath) ---\n");

	bench_combined_rpc("null RPC",
			   (int)sizeof(bench_null_msg_t), BENCH_ITERS);
	bench_combined_rpc("128B inline RPC",
			   (int)sizeof(bench_128_msg_t), BENCH_ITERS);
	bench_combined_rpc("1024B inline RPC",
			   (int)sizeof(bench_1024_msg_t), BENCH_ITERS);
	bench_combined_rpc("4096B inline RPC",
			   (int)sizeof(bench_4096_msg_t), BENCH_ITERS);

	printf("\n");
    }

    /* ---------------------------------------------------------
     * Concurrent same-space RPC -- N threads, one ipc_space [#327]
     * Exposes the ipc_space read/write lock contention; watch the
     * aggregate ns/RPC as the thread count scales x1 -> x4.
     * --------------------------------------------------------- */
    if (suites & SUITE_CC) {
	printf("--- Concurrent same-space RPC (ipc_space lock, #327) ---\n");

	bench_concurrent_samespace(1, (int)sizeof(bench_null_msg_t),
				   BENCH_ITERS);
	bench_concurrent_samespace(2, (int)sizeof(bench_null_msg_t),
				   BENCH_ITERS);
	bench_concurrent_samespace(4, (int)sizeof(bench_null_msg_t),
				   BENCH_ITERS);

	printf("\n");
    }

    /* ---------------------------------------------------------
     * Concurrent inter-task RPC -- N pairs, each server in a task of its
     * own, repeated within this boot [#446]
     * --------------------------------------------------------- */
    if (suites & SUITE_ICC) {
	int	rep;

	printf("--- Concurrent inter-task RPC (#446), %d repeats in this "
	       "boot ---\n", ICC_REPS);
	for (rep = 1; rep <= ICC_REPS; rep++) {
	    printf("  -- repeat %d of %d --\n", rep, ICC_REPS);
	    bench_concurrent_intertask(1, BENCH_ITERS);
	    bench_concurrent_intertask(2, BENCH_ITERS);
	    bench_concurrent_intertask(4, BENCH_ITERS);
	}

	printf("\n");
    }

    /* ---------------------------------------------------------
     * Combined SEND|RCV RPC, n clients: in one space, then across tasks,
     * repeated within this boot [#868]
     * --------------------------------------------------------- */
    if (suites & SUITE_CCOMB) {
	int	rep;

	printf("--- Combined SEND|RCV, several clients (#868), %d repeats in "
	       "this boot ---\n", ICC_REPS);
	for (rep = 1; rep <= ICC_REPS; rep++) {
	    printf("  -- repeat %d of %d --\n", rep, ICC_REPS);
	    bench_concurrent_combined(1, 0, BENCH_ITERS);
	    bench_concurrent_combined(2, 0, BENCH_ITERS);
	    bench_concurrent_combined(4, 0, BENCH_ITERS);
	    bench_concurrent_combined(1, 1, BENCH_ITERS);
	    bench_concurrent_combined(2, 1, BENCH_ITERS);
	    bench_concurrent_combined(4, 1, BENCH_ITERS);
	}

	printf("\n");
    }

    /* ---------------------------------------------------------
     * Senders that do not block next: a producer, and a server with
     * requests queued [#777]
     * --------------------------------------------------------- */
    if (suites & SUITE_PROD) {
	printf("--- Producer that does not wait (#777) ---\n");
	bench_producer();
	printf("\n");
    }
    if (suites & SUITE_SRVQ) {
	printf("--- Server with requests queued (#777) ---\n");
	bench_server_queue(2);
	bench_server_queue(4);
	printf("\n");
    }

    if (suites & SUITE_FAULT) {
	printf("--- pmap fault stress "
	       "(#338: concurrent same-space page faults) ---\n");
	printf("    completion = no deadlock;  'ok' = no corruption\n");
	bench_fault_stress(16, 2048, 256);	/* 16 thr, 2 MB chunks */
	bench_fault_stress(32, 1024, 256);	/* 32 thr (4x oversub), 1 MB */
	printf("\n");
    }

    if (suites & SUITE_SCALE) {
	printf("--- scaling sweep (#319: concurrent same-space RPC, "
	       "median of %d) ---\n", SCALE_RUNS);
	printf("    curve for the CURRENT cpu count (boot -cN); "
	       "throughput vs 1 can reach the cpu count, no more (#556)\n");
	bench_scale();
	printf("\n");
    }

    /* ---------------------------------------------------------
     * Port operation benchmarks
     * --------------------------------------------------------- */
    if (suites & SUITE_PORT) {
	printf("--- Port operations ---\n");

	bench_port_alloc_destroy(BENCH_ITERS);
	bench_port_names(BENCH_ITERS);
	test_radix_overflow();		/* #331 sparse/collision paths */
    }

    /* ---------------------------------------------------------
     * Protected payload test + benchmarks
     * --------------------------------------------------------- */
    if (suites & SUITE_PP) {
	printf("--- Protected payload ---\n");
	test_protected_payload();

	printf("--- PP intra-task ---\n");
	bench_pp_intra("null (no PP)",
		       (int)sizeof(bench_null_msg_t), 0, BENCH_ITERS);
	bench_pp_intra("null (w/ PP)",
		       (int)sizeof(bench_null_msg_t), 1, BENCH_ITERS);
	bench_pp_intra("128B (no PP)",
		       (int)sizeof(bench_128_msg_t), 0, BENCH_ITERS);
	bench_pp_intra("128B (w/ PP)",
		       (int)sizeof(bench_128_msg_t), 1, BENCH_ITERS);
	bench_pp_intra("1024B (no PP)",
		       (int)sizeof(bench_1024_msg_t), 0, BENCH_ITERS);
	bench_pp_intra("1024B (w/ PP)",
		       (int)sizeof(bench_1024_msg_t), 1, BENCH_ITERS);
	bench_pp_intra("4096B (no PP)",
		       (int)sizeof(bench_4096_msg_t), 0, BENCH_ITERS);
	bench_pp_intra("4096B (w/ PP)",
		       (int)sizeof(bench_4096_msg_t), 1, BENCH_ITERS);

	printf("--- PP inter-task ---\n");
	bench_pp_inter("null (no PP)",
		       (int)sizeof(bench_null_msg_t), 0, BENCH_ITERS);
	bench_pp_inter("null (w/ PP)",
		       (int)sizeof(bench_null_msg_t), 1, BENCH_ITERS);
	bench_pp_inter("128B (no PP)",
		       (int)sizeof(bench_128_msg_t), 0, BENCH_ITERS);
	bench_pp_inter("128B (w/ PP)",
		       (int)sizeof(bench_128_msg_t), 1, BENCH_ITERS);
	bench_pp_inter("1024B (no PP)",
		       (int)sizeof(bench_1024_msg_t), 0, BENCH_ITERS);
	bench_pp_inter("1024B (w/ PP)",
		       (int)sizeof(bench_1024_msg_t), 1, BENCH_ITERS);
	bench_pp_inter("4096B (no PP)",
		       (int)sizeof(bench_4096_msg_t), 0, BENCH_ITERS);
	bench_pp_inter("4096B (w/ PP)",
		       (int)sizeof(bench_4096_msg_t), 1, BENCH_ITERS);
    }

    /* ---------------------------------------------------------
     * OOL (out-of-line) data benchmarks
     * --------------------------------------------------------- */
    /* -----------------------------------------------------------
     * Out-of-line port arrays, by count (#415)
     * ----------------------------------------------------------- */
    if (suites & SUITE_PORTS) {
	printf("--- Out-of-line port arrays (intra-task) ---\n");
	bench_ool_ports_sweep();
	printf("\n");
    }

    if (suites & SUITE_OOL) {
	printf("--- OOL data (intra-task, PHYSICAL_COPY) ---\n");

	bench_ool_intra_rpc("4 KB OOL",   4096, OOL_BENCH_ITERS);
	bench_ool_intra_rpc("16 KB OOL", 16384, OOL_BENCH_ITERS);
	bench_ool_intra_rpc("64 KB OOL", 65536, OOL_BENCH_ITERS);

	printf("--- OOL data (inter-task, PHYSICAL_COPY) ---\n");

	bench_ool_inter_rpc("4 KB OOL inter",   4096, OOL_BENCH_ITERS);
	bench_ool_inter_rpc("16 KB OOL inter", 16384, OOL_BENCH_ITERS);
	bench_ool_inter_rpc("64 KB OOL inter", 65536, OOL_BENCH_ITERS);
    }

    /* ---------------------------------------------------------
     * Disk I/O benchmarks
     * --------------------------------------------------------- */
    if (suites & SUITE_DISK) {
	bench_disk_run(host_port, clock_port);
	/* #232 FLIPC v2 read/write A/B moved to the standalone flipc_bench
	 * binary (#272), launched from the shell on a quiescent system. */
    }

    /* ---------------------------------------------------------
     * Memory bandwidth benchmarks
     * --------------------------------------------------------- */
    if (suites & SUITE_MEM)
	bench_mem_run(clock_port);

    /* ---------------------------------------------------------
     * FLIPC v2 shared-memory channel benchmarks
     * --------------------------------------------------------- */
    if (suites & SUITE_FLIPC2)
	bench_flipc2_run(clock_port, host_port);

    /* libvfs smoke test (#220 v0.1) — hangs off the FLIPC suite gate
     * for now; pure correctness, not a perf bench. */
    if (suites & SUITE_FLIPC2) {
	/*
	 * On both targets since #498 put ext_server on x86-64.  It used to be
	 * compiled out there, first blaming libvfs (#553, fixed) and then
	 * ext_server (#498, done) -- two skips in a row that each named a
	 * reason which had stopped being true.  Whether a filesystem is
	 * mounted is a fact about THIS boot, so the suite asks it of the name
	 * server and says NOT ASKED when there is none.
	 */
	extern void bench_libvfs_smoke(void);
	bench_libvfs_smoke();
    }

    /* exec_server smoke test (#228 v0.1.0) — same FLIPC gate. */
    if (suites & SUITE_FLIPC2) {
	extern void bench_exec_smoke(void);
	bench_exec_smoke();
    }

    /* proc_server smoke test (#237 v0.1.0) — same FLIPC gate. */
    if (suites & SUITE_FLIPC2) {
	/* It looks exec_server and proc_server up itself and says so when
	 * either is absent -- which on x86-64 they are, until #421 and #496.
	 * It was compiled out there "because libvfs is not built" (#553),
	 * which stopped being true when #553 was fixed. */
	extern void bench_proc_smoke(void);
	bench_proc_smoke();
    }

    /* #738: and what the whole run did. */
    if (run_idle_ok && idle_snap(&run_idle_after))
	print_idle_stats("whole run", 1, &run_idle_before, &run_idle_after);

    printf("=== Benchmark complete ===\n");

    /*
     * Tell bootstrap we're done.
     */
    bootstrap_completed(bootstrap_port, mach_task_self());

    /*
     * Idle — don't exit, just sleep.
     *
     * SWITCH_OPTION_WAIT, which blocks for the time given (#584).  This was
     * DEPRESS, which only lowers the priority and hands the processor to
     * whoever else is runnable: on a machine at rest nobody is, it returns at
     * once, and the loop kept the processor 24 s of every 30.
     */
    for (;;)
	thread_switch(MACH_PORT_NULL, SWITCH_OPTION_WAIT, 1000);

    return 0;
}
