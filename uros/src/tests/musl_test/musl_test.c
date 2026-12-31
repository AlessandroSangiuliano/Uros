/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 *
 * A static C program asks its C library what a program asks it (#414).
 *
 * This is the box "a static musl binary runs", and it is written as a program
 * and not as a test of libposix-uros: nothing here knows it is on Mach, there
 * is no Mach header and no trap, only POSIX and musl's gettid() (arm 24).
 * An arm that passes says the whole path holds, from the libc call through
 * musl's patched syscall_arch.h and the dispatch table to the kernel, on the
 * numbers and the structure layouts of this target.
 *
 * Each arm reads back what it did.  Where an arm needs something this boot may
 * not have -- a disk, a process server -- it says NOT ASKED and does not count.
 * A process server is known missing when fork() answers ENOSYS, and by nothing
 * else: any other refusal of a fork is the arm's WRONG (fork_refused()).
 */

#define _GNU_SOURCE		/* gettid() */

#include <errno.h>
#include <fcntl.h>
#include <limits.h>	/* PIPE_BUF (#904) */
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <spawn.h>	/* posix_spawn (#1146) */
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>	/* struct rusage (#934) */
#include <sys/stat.h>
#include <sys/time.h>	/* gettimeofday (#923) */
#include <sys/uio.h>	/* writev (#904) */
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define PAGE		4096u

static int	arms_run;
static int	arms_passed;

/*
 * One arm's verdict, one line.  `ok' is the arm's own conclusion and what
 * follows says what was read, either way.
 *
 * #802: no line past 256 bytes.  Past them a line leaves the console in two
 * holds, and another writer can land between them -- [25], [30], [32], [42]
 * and [44] said up to 313 bytes.  What an arm has to say past that goes on in
 * verdict_more(), on a line of its own.
 */
static void
verdict(int arm, int ok, const char *fmt, ...)
{
	char	text[400];
	va_list	ap;

	va_start(ap, fmt);
	vsnprintf(text, sizeof text, fmt, ap);
	va_end(ap);

	arms_run++;
	if (ok)
		arms_passed++;
	printf("musl_test: [%d] %s%s\n", arm, ok ? "" : "WRONG -- ", text);
}

/*
 * #802: the rest of an arm's verdict, a line of its own saying the verdict
 * again, so that each line reads alone.  It counts nothing: verdict() has.
 */
static void
verdict_more(int arm, int ok, const char *fmt, ...)
{
	char	text[400];
	va_list	ap;

	va_start(ap, fmt);
	vsnprintf(text, sizeof text, fmt, ap);
	va_end(ap);

	printf("musl_test: [%d] %s%s\n", arm, ok ? "" : "WRONG -- ", text);
}

static void
not_asked(int arm, const char *why)
{
	printf("musl_test: [%d] NOT ASKED -- %s\n", arm, why);
}

/*
 * ── A refused fork (#936) ──────────────────────────────────────────────────
 *
 * fork() answers ENOSYS on a boot with no process server, where no fork can
 * be made, and EAGAIN for every other refusal.  Only the first is NOT ASKED.
 * The arms took every EAGAIN for "no process server", and so a fork refused
 * with proc_server there -- the kernel's KERN_FAILURE for a child that had
 * already run (#936) -- was excused in every arm but [21], which counts its
 * forks: one boot's [12] said NOT ASKED for musl_test's first fork, its child
 * registered a moment before.
 *
 * A child that forks for its arm answers FORK_NO_SERVER or FORK_REFUSED, and
 * run_bounded() answers RB_NO_SERVER or RB_REFUSED for a fork of its own.
 */
#define FORK_NO_SERVER	64	/* a child's fork answered ENOSYS */
#define FORK_REFUSED	68	/* a child's fork was refused otherwise */
#define RB_NO_SERVER	(-2)	/* run_bounded()'s fork answered ENOSYS */
#define RB_REFUSED	(-3)	/* run_bounded()'s fork was refused otherwise */

/* What an arm says of a fork of its own that answered -1 with `err'. */
static void
fork_refused(int arm, int err)
{
	if (err == ENOSYS)
		not_asked(arm, "fork refused: no process server on this boot");
	else
		verdict(arm, 0, "a fork was refused, errno %d, on a boot with a "
			"process server (#936)", err);
}

/*
 * Whether there is a process server, asked of fork() (#1123): for an arm that
 * does not fork, or that would count its forks.  0 where there is none, said.
 */
static int
forks_are_answered(int arm)
{
	pid_t	pid = fork();

	if (pid == 0)
		_exit(0);
	if (pid > 0)
		(void)waitpid(pid, NULL, 0);
	else if (errno == ENOSYS) {
		fork_refused(arm, ENOSYS);
		return 0;
	}
	return 1;
}

/* What a child answers its arm with when its own fork answered -1. */
static int
fork_refused_status(void)
{
	return errno == ENOSYS ? FORK_NO_SERVER : FORK_REFUSED;
}

/*
 * What an arm says of run_bounded()'s answer `r' when a fork was refused,
 * run_bounded()'s or its child's: 1 if it said it, 0 if `r' is no refusal.
 */
static int
bounded_fork_refused(int arm, int r)
{
	if (r == RB_NO_SERVER || r == FORK_NO_SERVER) {
		not_asked(arm, "fork refused: no process server on this boot");
		return 1;
	}
	if (r == RB_REFUSED || r == FORK_REFUSED) {
		verdict(arm, 0, "a fork was refused on a boot with a process "
			"server (#936)");
		return 1;
	}
	return 0;
}

/* The longest a thread is given to do what an arm waits for, by the clock. */
#define WAIT_MS		5000

static int
access_by_stat(const char *path)
{
	struct stat	st;

	return stat(path, &st);
}

static void
pause_a_little(void)
{
	struct timespec	ts = { 0, 10 * 1000 * 1000 };

	(void)nanosleep(&ts, NULL);
}

/*
 * #1009: CLOCK_MONOTONIC in milliseconds, or -1 if it is refused.  A time an
 * arm must keep is counted by it and not in pause_a_little()s: since 963ca2cc
 * a timed wait lasts at least what it asks, a tick more at 100 Hz, so each of
 * a run of 10 ms sleeps lasts 20 ms and a time counted in them doubles.
 */
static long long
mono_ms(void)
{
	struct timespec	now;

	if (clock_gettime(CLOCK_MONOTONIC, &now) != 0)
		return -1;
	return (long long)now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

/*
 * #1009: a window by the clock, its pauses only pacing it.  Every window of
 * this program was counted in pause_a_little()s or naps, "15 s of 10 ms steps",
 * and doubled at once with 963ca2cc, the times it prints with it.  A clock
 * refused counts the pauses at what they ask, as before.
 */
struct mt_window {
	long long	t0;
	int		pauses;
	int		step_ms;
};

static void
mt_window_start(struct mt_window *w, int step_ms)
{
	w->t0 = mono_ms();
	w->pauses = 0;
	w->step_ms = step_ms;
}

static long long
mt_window_ms(const struct mt_window *w)
{
	long long	now = w->t0 >= 0 ? mono_ms() : -1;

	return now >= 0 ? now - w->t0 : (long long)w->pauses * w->step_ms;
}

static int
mt_window_over(const struct mt_window *w, long long limit_ms)
{
	return mt_window_ms(w) >= limit_ms;
}

/*
 * #1009: a patience, which a window is not: a wait for another thread to run,
 * or to give back, is a number of chances given it, not a time -- a pause
 * ends at a tick, and the pauser looks again only when the processor comes
 * back to it.  So a patience gives up after its pauses, limit_ms / step of
 * them, as they were counted before; the clock only says how long they took.
 * Bounded by a second of the clock, act_test's rpc_pair_start() lost its
 * thread at one processor under TCG (27/11).  The waits of 10 s and more stay
 * windows by the clock, wide enough.
 */
static int
mt_window_spent(const struct mt_window *w, long long limit_ms)
{
	return (long long)w->pauses >=
	       limit_ms / (w->step_ms > 0 ? w->step_ms : 1);
}

static void
mt_window_pause(struct mt_window *w)
{
	struct timespec	ts = { w->step_ms / 1000,
			       (long)(w->step_ms % 1000) * 1000 * 1000 };

	(void)nanosleep(&ts, NULL);
	w->pauses++;
}

/*
 * ── [1] Formatting, which is varargs and floating point ─────────────────
 *
 * x86-64 passes a double in a vector register and a long in a general one, and
 * a va_list is a structure and not a pointer: all of it is musl's and the
 * compiler's, and all of it needs the SSE state the kernel keeps for a thread.
 */
static void
arm_format(void)
{
	char		buf[80];
	const char	*want = "42 word 2.500 deadbeefcafe";

	snprintf(buf, sizeof buf, "%d %s %.3f %lx", 42, "word", 2.5,
		 0xdeadbeefcafeUL);
	verdict(1, strcmp(buf, want) == 0, "snprintf gave \"%s\"", buf);
}

/*
 * ── [2] The allocator, which on this system is mmap ─────────────────────
 *
 * brk answers ENOMEM, so everything malloc() hands out comes from the handler
 * that has a different name and a different unit on this target.
 */
static void
arm_malloc(void)
{
	static const size_t	sizes[] = { 16, 4096, 70000, 1 << 21 };
	size_t			i, j;

	for (i = 0; i < sizeof sizes / sizeof sizes[0]; i++) {
		unsigned char	*p = malloc(sizes[i]);

		if (p == NULL) {
			verdict(2, 0, "malloc(%zu) failed, errno %d", sizes[i],
				errno);
			return;
		}
		for (j = 0; j < sizes[i]; j += 512)
			p[j] = (unsigned char)(j >> 9) ^ 0x5a;
		for (j = 0; j < sizes[i]; j += 512)
			if (p[j] != ((unsigned char)(j >> 9) ^ 0x5a)) {
				verdict(2, 0, "byte %zu of a %zu-byte block "
					"changed", j, sizes[i]);
				return;
			}
		free(p);
	}
	verdict(2, 1, "four blocks up to 2 MiB written, read back and freed");
}

/*
 * ── [3] mmap, mprotect, munmap, by address ──────────────────────────────
 */
static void
arm_mmap(void)
{
	unsigned char	*p;
	unsigned char	*again;

	p = mmap(NULL, 3 * PAGE, PROT_READ | PROT_WRITE,
		 MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (p == MAP_FAILED) {
		verdict(3, 0, "mmap failed, errno %d", errno);
		return;
	}
	if ((uintptr_t)p & (PAGE - 1)) {
		verdict(3, 0, "mmap answered %p, not on a page", (void *)p);
		return;
	}
	p[0] = 1;
	p[2 * PAGE] = 3;
	if (mprotect(p + PAGE, PAGE, PROT_READ) != 0) {
		verdict(3, 0, "mprotect failed, errno %d", errno);
		return;
	}
	if (munmap(p, 3 * PAGE) != 0) {
		verdict(3, 0, "munmap failed, errno %d", errno);
		return;
	}
	/* Uros's MAP_FIXED is refused on a busy address, so this asks whether
	 * the range really went. */
	again = mmap(p, PAGE, PROT_READ | PROT_WRITE,
		     MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
	if (again != p) {
		verdict(3, 0, "the range at %p did not come back after "
			"munmap: %p, errno %d", (void *)p, (void *)again,
			errno);
		return;
	}
	if (again[0] != 0) {
		verdict(3, 0, "a fresh page read %u", again[0]);
		return;
	}
	(void)munmap(again, PAGE);
	verdict(3, 1, "three pages mapped, protected and unmapped; the "
		"address was free again and read zero");
}

/*
 * ── [4] errno and __thread: what the FS base is for ─────────────────────
 *
 * errno lives in musl's thread structure and a __thread variable in the block
 * below it, and both are reached through %fs.  The initial value of tls_word
 * comes from the program's PT_TLS segment, so a program started with no view of
 * its own headers reads zero, or somebody else's word.
 */
static __thread int	tls_word = 0x5a5a;
static __thread long	tls_zero;

struct tls_report {
	int	first_word;
	long	first_zero;
	int	errno_kept;
	int	word_kept;
	int	done;
};

static void *
tls_thread(void *arg)
{
	struct tls_report	*r = arg;

	r->first_word = tls_word;
	r->first_zero = tls_zero;
	errno = ERANGE;
	tls_word = 0x1111;
	pause_a_little();		/* a processor, and back */
	r->errno_kept = (errno == ERANGE);
	r->word_kept = (tls_word == 0x1111);
	__atomic_store_n(&r->done, 1, __ATOMIC_SEQ_CST);
	return NULL;
}

static void
arm_tls(void)
{
	static struct tls_report	r;	/* the thread may never get to it */
	pthread_t		th;
	struct mt_window	w;
	int			rc;

	if (tls_word != 0x5a5a || tls_zero != 0) {
		verdict(4, 0, "the main thread's __thread variables read %#x "
			"and %ld", tls_word, tls_zero);
		return;
	}
	memset(&r, 0, sizeof r);
	errno = EDOM;
	tls_word = 0x2222;
	rc = pthread_create(&th, NULL, tls_thread, &r);
	if (rc != 0) {
		verdict(4, 0, "pthread_create said %d", rc);
		return;
	}
	/*
	 * Waited for by hand and not by pthread_join() alone: a thread with no
	 * thread pointer dies on its first read of it, and the arm has to say
	 * so and not stop here for good.  pause_a_little() keeps errno, and
	 * the check below reads it.
	 */
	mt_window_start(&w, 10);
	while (!__atomic_load_n(&r.done, __ATOMIC_SEQ_CST) &&
	       !mt_window_spent(&w, WAIT_MS))
		mt_window_pause(&w);
	if (!__atomic_load_n(&r.done, __ATOMIC_SEQ_CST)) {
		verdict(4, 0, "a new thread never got as far as its own word");
		return;
	}
	(void)pthread_join(th, NULL);
	if (errno != EDOM || tls_word != 0x2222) {
		verdict(4, 0, "the main thread's errno became %d and its "
			"word %#x while another thread wrote its own", errno,
			tls_word);
		return;
	}
	verdict(4, r.first_word == 0x5a5a && r.first_zero == 0 && r.errno_kept
		&& r.word_kept, "a new thread started with word %#x and %ld, "
		"and kept its own errno (%d) and word (%d)", r.first_word,
		r.first_zero, r.errno_kept, r.word_kept);
}

/*
 * ── [5] Threads, a mutex and a condition variable ───────────────────────
 */
#define T_THREADS	8
#define T_ROUNDS	20000
#define T_MS		(12 * WAIT_MS)		/* the threads' time, 60 s */

static pthread_mutex_t	t_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t	t_cond = PTHREAD_COND_INITIALIZER;
static int		t_count;
static int		t_released;
static int		t_finished;	/* threads that have counted */

static void *
count_thread(void *arg)
{
	int	i;

	(void)arg;
	(void)pthread_mutex_lock(&t_lock);
	while (!t_released)
		(void)pthread_cond_wait(&t_cond, &t_lock);
	(void)pthread_mutex_unlock(&t_lock);

	for (i = 0; i < T_ROUNDS; i++) {
		(void)pthread_mutex_lock(&t_lock);
		t_count++;
		(void)pthread_mutex_unlock(&t_lock);
	}
	__atomic_add_fetch(&t_finished, 1, __ATOMIC_SEQ_CST);
	return arg;
}

static void
arm_threads(void)
{
	pthread_t	th[T_THREADS];
	struct mt_window w;
	void		*back;
	int		i, rc, bad = 0, finished;

	for (i = 0; i < T_THREADS; i++) {
		rc = pthread_create(&th[i], NULL, count_thread,
				    (void *)(uintptr_t)(i + 1));
		if (rc != 0) {
			verdict(5, 0, "pthread_create %d said %d", i, rc);
			return;
		}
	}
	(void)pthread_mutex_lock(&t_lock);
	t_released = 1;
	(void)pthread_cond_broadcast(&t_cond);
	(void)pthread_mutex_unlock(&t_lock);

	/* #1123: one that never ends is said here, and not joined for good. */
	mt_window_start(&w, 10);
	while (__atomic_load_n(&t_finished, __ATOMIC_SEQ_CST) < T_THREADS &&
	       !mt_window_over(&w, T_MS))
		mt_window_pause(&w);
	finished = __atomic_load_n(&t_finished, __ATOMIC_SEQ_CST);
	if (finished < T_THREADS) {
		verdict(5, 0, "of %d threads, %d had counted to the end after "
			"%lld ms", T_THREADS, finished, mt_window_ms(&w));
		return;
	}

	for (i = 0; i < T_THREADS; i++) {
		(void)pthread_join(th[i], &back);
		if ((uintptr_t)back != (uintptr_t)(i + 1))
			bad++;
	}
	verdict(5, t_count == T_THREADS * T_ROUNDS && bad == 0,
		"%d threads counted to %d under a mutex (want %d), and "
		"%d join answers were wrong", T_THREADS, t_count,
		T_THREADS * T_ROUNDS, bad);
}

/*
 * ── [6] A detached thread gives back the stack it stands on ─────────────
 *
 * musl's __unmapself cannot be a C call on any target: the stack goes in the
 * middle of it.  Once the thread is gone, the address its stack had can be
 * asked for again, and MAP_FIXED here is refused if it is still in use.
 */
#define D_THREADS	16

static int		d_done;
static uintptr_t	d_stack[D_THREADS];

static void *
detached_thread(void *arg)
{
	char	here;

	d_stack[(uintptr_t)arg] = (uintptr_t)&here;
	__atomic_add_fetch(&d_done, 1, __ATOMIC_SEQ_CST);
	return NULL;
}

/*
 * A thread that has counted itself still has its way to go, so the answer may
 * take a moment.  The moments are one budget for the whole arm: it was one per
 * thread, and on a kernel where no stack ever comes back that is eighty seconds,
 * by which time the boot had ended with the verdict unsaid.
 */
static int
address_is_free(uintptr_t where, struct mt_window *budget)
{
	uintptr_t	page = where & ~(uintptr_t)(PAGE - 1);
	void		*p;

	for (;;) {
		p = mmap((void *)page, PAGE, PROT_READ | PROT_WRITE,
			 MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
		if (p == (void *)page) {
			(void)munmap(p, PAGE);
			return 1;
		}
		if (mt_window_spent(budget, WAIT_MS))
			return 0;
		mt_window_pause(budget);
	}
}

static void
arm_detached(void)
{
	pthread_attr_t	attr;
	pthread_t	th;
	struct mt_window w, budget;
	int		i, rc, freed = 0;

	(void)pthread_attr_init(&attr);
	(void)pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
	for (i = 0; i < D_THREADS; i++) {
		rc = pthread_create(&th, &attr, detached_thread,
				    (void *)(uintptr_t)i);
		if (rc != 0) {
			verdict(6, 0, "pthread_create %d said %d", i, rc);
			return;
		}
	}
	(void)pthread_attr_destroy(&attr);

	mt_window_start(&w, 10);
	while (__atomic_load_n(&d_done, __ATOMIC_SEQ_CST) < D_THREADS &&
	       !mt_window_spent(&w, WAIT_MS))
		mt_window_pause(&w);
	if (__atomic_load_n(&d_done, __ATOMIC_SEQ_CST) < D_THREADS) {
		verdict(6, 0, "%d of %d detached threads ran",
			__atomic_load_n(&d_done, __ATOMIC_SEQ_CST), D_THREADS);
		return;
	}
	mt_window_start(&budget, 10);
	for (i = 0; i < D_THREADS; i++)
		freed += address_is_free(d_stack[i], &budget);
	verdict(6, freed == D_THREADS, "%d detached threads ended and %d of "
		"their stacks were given back", D_THREADS, freed);
}

/*
 * ── [7] Signal actions and masks, in the kernel's layouts ───────────────
 *
 * Nothing is delivered here: that is sig_test's.  This is the structure the
 * rt_ calls carry, which has cost two defects on i386 (#397, #401) and whose
 * words are another size here.  SIGKILL and SIGSTOP, asked for with the two,
 * must not be blocked: the rule was written again when the mask became the
 * thread's (#1169).
 */
static void
handler_a(int sig)
{
	(void)sig;
}

static void
arm_signals(void)
{
	struct sigaction	sa, old;
	sigset_t		set, was;
	struct {
		sigset_t	set;
		uint64_t	guard;
	} back;
	int			ks;

	memset(&sa, 0, sizeof sa);
	sa.sa_handler = handler_a;
	sa.sa_flags = SA_RESTART;
	(void)sigemptyset(&sa.sa_mask);
	(void)sigaddset(&sa.sa_mask, SIGTERM);
	if (sigaction(SIGUSR1, &sa, NULL) != 0) {
		verdict(7, 0, "sigaction failed, errno %d", errno);
		return;
	}
	memset(&old, 0xff, sizeof old);
	if (sigaction(SIGUSR1, NULL, &old) != 0) {
		verdict(7, 0, "reading the action failed, errno %d", errno);
		return;
	}
	if (old.sa_handler != handler_a || !(old.sa_flags & SA_RESTART)
	    || !sigismember(&old.sa_mask, SIGTERM)) {
		verdict(7, 0, "the action came back different: handler %p, "
			"flags %#x", (void *)(uintptr_t)old.sa_handler,
			(unsigned)old.sa_flags);
		return;
	}

	(void)sigemptyset(&set);
	(void)sigaddset(&set, SIGUSR2);
	(void)sigaddset(&set, SIGRTMIN + 5);	/* above bit 31 */
	(void)sigaddset(&set, SIGKILL);		/* never blocked (#1169) */
	(void)sigaddset(&set, SIGSTOP);
	if (sigprocmask(SIG_BLOCK, &set, &was) != 0) {
		verdict(7, 0, "sigprocmask failed, errno %d", errno);
		return;
	}
	memset(&back, 0, sizeof back);
	back.guard = 0x1234567890abcdefULL;
	if (sigprocmask(SIG_SETMASK, &was, &back.set) != 0) {
		verdict(7, 0, "sigprocmask failed reading back, errno %d",
			errno);
		return;
	}
	ks = sigismember(&back.set, SIGKILL) != 0
	     || sigismember(&back.set, SIGSTOP) != 0;
	verdict(7, sigismember(&back.set, SIGUSR2) == 1
		&& sigismember(&back.set, SIGRTMIN + 5) == 1 && !ks
		&& back.guard == 0x1234567890abcdefULL,
		"the action came back whole, and the mask with a signal on "
		"each side of bit 31, nothing written past it%s",
		/* not judged here (#839) */
		ks ? "; SIGKILL or SIGSTOP BLOCKED when asked (#1169)"
		: ", and neither SIGKILL nor SIGSTOP blocked when asked");
}

/*
 * ── [8] A descriptor that is not a file ─────────────────────────────────
 */
static void
arm_console(void)
{
	struct stat	st;
	off_t		off;
	int		rc;

	rc = fstat(1, &st);
	if (rc != 0) {
		verdict(8, 0, "fstat(1) failed, errno %d", errno);
		return;
	}
	off = lseek(1, 0, SEEK_CUR);
	verdict(8, S_ISCHR(st.st_mode) && off == (off_t)-1 && errno == ESPIPE,
		"standard output has mode %#o, and lseek on it answered %ld "
		"with errno %d", (unsigned)st.st_mode, (long)off, errno);
}

/*
 * ── [9] A file: stat, fstat, lseek and read agree ───────────────────────
 *
 * On x86-64 the stat family and lseek are different numbers with other
 * structures behind them, and a size read through the wrong layout does not
 * look wrong.  So three ways of asking for the size must give one answer, and
 * the bytes at an offset must be the bytes that offset holds.
 */
#define F_PATH		"/mach_servers/cow_test"	/* on the root disk, and nobody writes it */
#define F_MOUNT_MS	15000				/* by the clock (#1009) */

static void
arm_file(void)
{
	struct stat	by_name, by_fd;
	unsigned char	head[16], again[16];
	off_t		end, middle;
	struct mt_window w;
	int		fd, found = 0;

	mt_window_start(&w, 10);
	for (;;) {
		if (stat(F_PATH, &by_name) == 0) {
			found = 1;
			break;
		}
		if (mt_window_over(&w, F_MOUNT_MS))
			break;
		mt_window_pause(&w);
	}
	if (!found) {
		not_asked(9, "no file on a mounted disk on this boot");
		return;
	}
	fd = open(F_PATH, O_RDONLY);
	if (fd < 0) {
		verdict(9, 0, "open failed, errno %d", errno);
		return;
	}
	if (fstat(fd, &by_fd) != 0) {
		verdict(9, 0, "fstat failed, errno %d", errno);
		(void)close(fd);
		return;
	}
	end = lseek(fd, 0, SEEK_END);
	middle = end / 2;
	if (lseek(fd, middle, SEEK_SET) != middle
	    || read(fd, head, sizeof head) != (ssize_t)sizeof head
	    || lseek(fd, middle, SEEK_SET) != middle
	    || read(fd, again, sizeof again) != (ssize_t)sizeof again) {
		verdict(9, 0, "seeking and reading at %ld failed, errno %d",
			(long)middle, errno);
		(void)close(fd);
		return;
	}
	(void)close(fd);
	verdict(9, by_name.st_size == by_fd.st_size && by_fd.st_size == end
		&& S_ISREG(by_fd.st_mode) && by_fd.st_nlink >= 1
		&& memcmp(head, again, sizeof head) == 0,
		"stat, fstat and lseek each said %ld, %ld, %ld bytes, mode "
		"%#o, and the same offset read the same bytes twice",
		(long)by_name.st_size, (long)by_fd.st_size, (long)end,
		(unsigned)by_fd.st_mode);
}

/*
 * ── [10] nanosleep's timespec ───────────────────────────────────────────
 *
 * The layout is the point: a good one sleeps and a bad one is refused, and with
 * the two fields read at the wrong width both answers would be other answers.
 */
static void
arm_sleep(void)
{
	struct timespec	good = { 0, 2 * 1000 * 1000 };
	struct timespec	bad = { 0, 2000 * 1000 * 1000L };
	int		rc_good, rc_bad, err_bad;

	rc_good = nanosleep(&good, NULL);
	rc_bad = nanosleep(&bad, NULL);
	err_bad = errno;
	verdict(10, rc_good == 0 && rc_bad == -1 && err_bad == EINVAL,
		"2 ms answered %d, and two billion nanoseconds %d with errno "
		"%d", rc_good, rc_bad, err_bad);
}

/*
 * ── [11] setjmp, and a canary that is there ─────────────────────────────
 *
 * This file is built with -fstack-protector-strong, so every function above
 * with an array has read %fs:0x28 going in and coming out.  What is left to ask
 * is that the word is not the zero it would be with nothing behind it.
 */
static void
arm_jump(void)
{
	jmp_buf			env;
	volatile int		count = 0;
	unsigned long		canary;

	__asm__ __volatile__("movq %%fs:0x28, %0" : "=r"(canary));
	if (setjmp(env) == 0) {
		count = 1;
		longjmp(env, 1);
	}
	count++;
	verdict(11, count == 2 && canary != 0, "longjmp came back with count "
		"%d, and the canary is %s", count, canary ? "set" : "zero");
}

/*
 * ── [12] fork and waitpid ───────────────────────────────────────────────
 *
 * The child writes a global, which it has its own copy of, and leaves a status.
 * fork needs a process server to register the child with.
 */
static int	fork_word = 7;

static void
arm_fork(void)
{
	pid_t	pid, got;
	int	status = 0;

	pid = fork();
	if (pid < 0) {
		fork_refused(12, errno);
		return;
	}
	if (pid == 0) {
		fork_word = 8;
		_exit(fork_word == 8 ? 42 : 43);
	}
	got = waitpid(pid, &status, 0);
	verdict(12, got == pid && WIFEXITED(status)
		&& WEXITSTATUS(status) == 42 && fork_word == 7,
		"child %d left status %#x, and the parent's word is still %d",
		(int)pid, (unsigned)status, fork_word);
}

/*
 * ── [13] A file mapped at an offset ─────────────────────────────────────
 *
 * This is where mmap and mmap2 differ: the same offset in bytes here and in
 * pages there.  So the page at one page into the file, read and mapped, must
 * be one page of bytes.
 */
static void
arm_file_map(void)
{
	unsigned char	by_read[PAGE];
	unsigned char	*mapped;
	int		fd, same;

	fd = open(F_PATH, O_RDONLY);
	if (fd < 0) {
		not_asked(13, "no file on a mounted disk on this boot");
		return;
	}
	if (lseek(fd, PAGE, SEEK_SET) != PAGE
	    || read(fd, by_read, PAGE) != (ssize_t)PAGE) {
		verdict(13, 0, "reading the second page failed, errno %d",
			errno);
		(void)close(fd);
		return;
	}
	mapped = mmap(NULL, PAGE, PROT_READ, MAP_PRIVATE, fd, PAGE);
	if (mapped == MAP_FAILED) {
		verdict(13, 0, "mmap of the file failed, errno %d", errno);
		(void)close(fd);
		return;
	}
	same = memcmp(mapped, by_read, PAGE) == 0;
	(void)munmap(mapped, PAGE);
	(void)close(fd);
	verdict(13, same, "the second page of a file, mapped and read, was "
		"%s", same ? "the same" : "not the same");
}

/*
 * ── [14], [15], [16] Another program, through exec_server ───────────────
 *
 * A static C program and a dynamic one, each of which returns from main, and
 * hello_exec, which has nothing under it.  The status waitpid reads back is
 * the whole of what the parent can see here: what each of them printed on its
 * way is the harness's to read.
 *
 * hello_exec is run twice (#1123).  Told to end, it says all it says and ends
 * itself, and that is waited for, however late the program comes to a
 * processor.  Told to wait, it says nothing and waits, and is killed once
 * /proc/N/stat has its name.  [15] and [52] gave their program a second from
 * its start and killed it, whatever it had done by then: one that had not run
 * at all passed, and one that had said its first line and not its last failed
 * its boot, where every arm of every test had passed.
 *
 * With no library a program cannot say how it ends, and proc_server gives
 * SIGKILL's status to one that was killed, that ended itself or that faulted.
 * So where these arms say that it ended by itself, run-x86_64.sh asks for its
 * last line.
 */
/*
 * No disk is a boot this arm has nothing to say about.  A disk with the file
 * the other arms read and without this program is an image built wrong, and it
 * said NOT ASKED about that too, in a boot that looked clean.
 */
static int
program_is_there(int arm, const char *path)
{
	if (access_by_stat(path) == 0)
		return 1;
	if (access_by_stat(F_PATH) == 0)
		verdict(arm, 0, "a disk is mounted, and %s is not on it", path);
	else
		not_asked(arm, "no disk mounted on this boot");
	return 0;
}

static pid_t
start_program(const char *path, const char *told)
{
	char	*argv[3];
	char	*envp[1];
	pid_t	pid;

	argv[0] = (char *)path;
	argv[1] = (char *)told;		/* or NULL, and it is told nothing */
	argv[2] = NULL;
	envp[0] = NULL;
	pid = fork();
	if (pid == 0) {
		(void)execve(path, argv, envp);
		_exit(127);
	}
	return pid;
}

static void
arm_program(int arm, const char *path)
{
	pid_t	pid, got;
	int	status = 0;

	if (!program_is_there(arm, path))
		return;
	pid = start_program(path, NULL);
	if (pid < 0) {
		fork_refused(arm, errno);
		return;
	}
	got = waitpid(pid, &status, 0);
	verdict(arm, got == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0,
		"%s ended with status %#x", path, (unsigned)status);
}

#define PROGRAM_MS	30000	/* what a program is given, by the clock */

/* 1 when a child has ended by itself, 0 if it had not in PROGRAM_MS. */
static int
ended_by_itself(pid_t pid, int *status)
{
	struct mt_window w;

	mt_window_start(&w, 10);
	while (waitpid(pid, status, WNOHANG) != pid) {
		if (mt_window_over(&w, PROGRAM_MS)) {
			(void)kill(pid, SIGKILL);
			(void)waitpid(pid, status, 0);
			return 0;
		}
		mt_window_pause(&w);
	}
	return 1;
}

/*
 * What /proc/N/stat says of a child: 1 when it is `name' now and has not ended,
 * -1 when it has ended, 0 while it is neither.  waitpid() with WNOHANG would say
 * the second too, but that it does not wait is [35]'s to judge (#934): where it
 * did, this test stopped here, at a program that is told to wait (#985).
 */
static int
has_become(pid_t pid, const char *name)
{
	char	path[32], want[64], buf[256], *state;
	int	fd;
	ssize_t	n;

	snprintf(path, sizeof path, "/proc/%d/stat", (int)pid);
	snprintf(want, sizeof want, "%d (%s) R", (int)pid, name);
	fd = open(path, O_RDONLY);
	if (fd < 0)
		return 0;
	n = read(fd, buf, sizeof buf - 1);
	(void)close(fd);
	buf[n > 0 ? n : 0] = '\0';
	if (strncmp(buf, want, strlen(want)) == 0)
		return 1;
	state = strrchr(buf, ')');
	return state != NULL && strncmp(state, ") Z", 3) == 0 ? -1 : 0;
}

/* A program with no library, that says all it says and ends itself. */
static void
arm_program_no_libc(int arm, const char *path)
{
	pid_t	pid;
	int	status = 0, ended;

	if (!program_is_there(arm, path))
		return;
	pid = start_program(path, NULL);
	if (pid < 0) {
		fork_refused(arm, errno);
		return;
	}
	ended = ended_by_itself(pid, &status);
	verdict(arm, ended && WIFSIGNALED(status), "%s %s, status %#x", path,
		ended ? "ended by itself" : "had not ended in 30 s",
		(unsigned)status);
}

static void
arm_hello_exec(void)
{
	const char	*path = "/hello_exec";
	struct mt_window w;
	pid_t	pid, got;
	int	status = 0, killed = 0, ended, there, ms;

	if (!program_is_there(15, path))
		return;
	pid = start_program(path, "end");
	if (pid < 0) {
		fork_refused(15, errno);
		return;
	}
	ended = ended_by_itself(pid, &status);

	pid = start_program(path, "wait");
	if (pid < 0) {
		fork_refused(15, errno);
		return;
	}
	mt_window_start(&w, 10);
	for (;;) {
		there = has_become(pid, "hello_exec");
		if (there != 0 || mt_window_over(&w, PROGRAM_MS))
			break;
		mt_window_pause(&w);
	}
	ms = (int)mt_window_ms(&w);
	if (there >= 0) {
		pause_a_little();	/* it is mostly asleep by then */
		(void)kill(pid, SIGKILL);
	}
	got = waitpid(pid, &killed, 0);
	verdict(15, ended && WIFSIGNALED(status) && there == 1 && got == pid
		&& WIFSIGNALED(killed) && WTERMSIG(killed) == SIGKILL,
		"%s %s, status %#x; told to wait, it %s %d ms after its "
		"fork%s, status %#x", path,
		ended ? "ended by itself" : "had not ended in 30 s",
		(unsigned)status, there > 0 ? "was there" :
		there == 0 ? "was not there" : "had ended", ms,
		there < 0 ? "" : " and was killed", (unsigned)killed);
}

/*
 * ── [17], [18] What waitpid says about a task that did not exit ─────────
 *
 * The address is the one the harness knows to be asked for.  A program with
 * this library under it catches the exception and says what it was; hello_exec
 * has nothing, and proc_server sees only that it has gone.  Either way the
 * status must not read as an exit.
 */
#define FAULT_ADDRESS	0x5300000

static void
arm_fault(void)
{
	pid_t	pid, got;
	int	status = 0;

	pid = fork();
	if (pid < 0) {
		fork_refused(17, errno);
		return;
	}
	if (pid == 0) {
		*(volatile int *)FAULT_ADDRESS = 1;
		_exit(0);
	}
	got = waitpid(pid, &status, 0);
	verdict(17, got == pid && WIFSIGNALED(status)
		&& WTERMSIG(status) == SIGSEGV, "a child that wrote to a page "
		"nobody mapped left status %#x", (unsigned)status);
}

static void
arm_fault_with_no_libc(void)
{
	char	*argv[3];
	char	*envp[1];
	pid_t	pid, got;
	int	status = 0;

	if (!program_is_there(18, "/hello_exec"))
		return;
	argv[0] = (char *)"/hello_exec";
	argv[1] = (char *)"fault";
	argv[2] = NULL;
	envp[0] = NULL;
	pid = fork();
	if (pid < 0) {
		fork_refused(18, errno);
		return;
	}
	if (pid == 0) {
		(void)execve(argv[0], argv, envp);
		_exit(127);
	}
	got = waitpid(pid, &status, 0);
	verdict(18, got == pid && WIFSIGNALED(status), "a program with no "
		"library that faulted left status %#x", (unsigned)status);
}

/*
 * ── [19] An exec'd program and page zero ────────────────────────────────
 *
 * This program again, through exec_server, with an argument.  Everything here
 * so far is a task bootstrap loaded, and bootstrap keeps page zero out of a
 * task's reach; what exec_server starts has to have it kept out as well.
 */
/*
 * ── [20] /proc/N/stat ───────────────────────────────────────────────────
 *
 * The one surface of proc_server a program reads as a file.  It is text, so
 * what can go wrong on this target is where it is served from and whether the
 * numbers in it are the process that asked (#496).
 */
static void
arm_proc(void)
{
	char	path[32], buf[256];
	char	state = 0;
	int	fd, pid = 0;
	ssize_t	n;

	if (!forks_are_answered(20))
		return;
	snprintf(path, sizeof path, "/proc/%d/stat", (int)getpid());
	fd = open(path, O_RDONLY);
	if (fd < 0) {
		verdict(20, 0, "open(%s) failed, errno %d", path, errno);
		return;
	}
	n = read(fd, buf, sizeof buf - 1);
	(void)close(fd);
	if (n <= 0) {
		verdict(20, 0, "reading %s answered %ld, errno %d", path,
			(long)n, errno);
		return;
	}
	buf[n] = '\0';
	(void)sscanf(buf, "%d (%*[^)]) %c", &pid, &state);
	verdict(20, pid == (int)getpid() && state == 'R', "%s says pid %d, "
		"state %c", path, pid, state);
}

/*
 * ── [24] A thread knows who it is from its first instruction ───────────
 *
 * musl owns a mutex by the thread's id, so a thread that took one before it
 * had an id could not give it back once it had: an error-checking mutex says
 * so, EPERM, where the others let it pass.  So the first thing each of these
 * does is to ask for its id, and the next to take a mutex, which it holds
 * until it has one.  It runs before the arms that make threads in earnest,
 * because what this leaves behind stops them.  A mutex each: one refused and
 * left on a thread's robust list, then taken by the next thread, ties the two
 * lists in a knot, and the first of them never gets out to let this arm answer.
 *
 * And none of them ends before the arm has answered.  A thread that ends goes
 * through the thread list, which one with no id can tear: in 3 boots of 8 of
 * 733-tid-after-resume, under KVM and TCG, this program died in pthread_exit,
 * at a null pointer, before this arm had said a word.
 */
#define O_THREADS	8

static pthread_mutex_t	o_lock[O_THREADS];
static int		o_nameless, o_refused, o_answered, o_go;

static void *
own_id_thread(void *arg)
{
	pthread_mutex_t	*m = arg;
	pid_t		first = gettid();
	struct mt_window w;
	int		rc;

	rc = pthread_mutex_lock(m);
	if (rc == 0) {
		pause_a_little();
		mt_window_start(&w, 10);
		while (gettid() == 0 && !mt_window_spent(&w, WAIT_MS))
			mt_window_pause(&w);
		rc = pthread_mutex_unlock(m);
	}
	if (first == 0)
		__atomic_add_fetch(&o_nameless, 1, __ATOMIC_SEQ_CST);
	if (rc != 0)
		__atomic_add_fetch(&o_refused, 1, __ATOMIC_SEQ_CST);
	__atomic_add_fetch(&o_answered, 1, __ATOMIC_SEQ_CST);
	while (!__atomic_load_n(&o_go, __ATOMIC_SEQ_CST))
		pause_a_little();
	return NULL;
}

static void
arm_own_id(void)
{
	pthread_mutexattr_t	attr;
	pthread_t		th[O_THREADS];
	struct mt_window	w;
	long long		waited;
	int			i, rc = 0, made = 0;
	int			answered, nameless, refused;

	(void)pthread_mutexattr_init(&attr);
	(void)pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_ERRORCHECK);
	for (i = 0; i < O_THREADS; i++)
		(void)pthread_mutex_init(&o_lock[i], &attr);
	(void)pthread_mutexattr_destroy(&attr);
	for (i = 0; i < O_THREADS && rc == 0; i++) {
		rc = pthread_create(&th[i], NULL, own_id_thread, &o_lock[i]);
		if (rc == 0)
			made++;
	}
	mt_window_start(&w, 10);
	while (__atomic_load_n(&o_answered, __ATOMIC_SEQ_CST) < made &&
	       !mt_window_spent(&w, WAIT_MS))
		mt_window_pause(&w);
	waited = mt_window_ms(&w);
	answered = __atomic_load_n(&o_answered, __ATOMIC_SEQ_CST);
	nameless = __atomic_load_n(&o_nameless, __ATOMIC_SEQ_CST);
	refused = __atomic_load_n(&o_refused, __ATOMIC_SEQ_CST);
	if (rc != 0)
		verdict(24, 0, "pthread_create %d said %d", made, rc);
	else if (answered < made) {
		verdict(24, 0, "of %d threads, %d had answered after %lld ms",
			made, answered, waited);
		/* #1123: not joined: one that has not run may never do so. */
		__atomic_store_n(&o_go, 1, __ATOMIC_SEQ_CST);
		return;
	} else
		verdict(24, nameless == 0 && refused == 0,
			"%d threads asked for their id as their first act, %d "
			"got none, and %d were refused back the error-checking "
			"mutex they took next", made, nameless, refused);
	/* Only now may they end. */
	__atomic_store_n(&o_go, 1, __ATOMIC_SEQ_CST);
	for (i = 0; i < made; i++)
		(void)pthread_join(th[i], NULL);
}

/*
 * ── [22] Threads in the servers at once ─────────────────────────────────
 *
 * Four kinds of request to two servers, from four threads, so that a reply that
 * reached the wrong thread is a reply of the wrong shape, and a thread whose
 * reply was taken never comes back.
 *
 * They go at the pace of the slowest.  A stat takes 3.8 ms under KVM and 31 ms
 * under TCG, and a thousand of each of the others take 30 ms between them, so
 * with a thousand rounds each those three were over after three stats, and
 * stat went on alone, where nothing could take its reply, past this arm's 15 s
 * on every boot under TCG.
 *
 * And it waits for them.  On one processor stat and its server keep it for a
 * quantum, and under KVM the 20 were over before any of the others had
 * finished a call.
 *
 * 🔴 #922: SLOW IS NOT LOST.  The wait was 15 s for the whole arm, and under
 * TCG at -smp 4 on GitHub's EPYC 7763 a stat took about a second (two disk
 * reads each, #912): 12 and 16 of the 20 in three boots, with no wrong answer
 * in any thread, and the arm said WRONG.  The defect it is for is a reply that
 * reached the wrong thread, whose own thread then never comes back.  So the
 * stat thread ends on its count or, once it has a few, on its time, and the
 * wait ends when the four have ended or when one of them has completed no call
 * for R_STALL_MS -- per thread, because with the stat thread stuck the fast
 * three would go on completing calls for ever.  WRONG names the thread that
 * stopped.  #1009: both times by the clock; counted in 10 ms sleeps, they
 * doubled when each sleep came to last 20 ms, and the old arm's 15 s with them,
 * so that 922-wait-whole-arm was caught no longer.
 */
#define R_THREADS	4
#define R_ROUNDS	1000	/* the least of each of the fast three */
#define R_STAT		3	/* the kind that goes to the file server */
#define R_STATS		20	/* and how many of it, which ends all four */
#define R_STATS_LEAST	3	/* #922: the fewest, when its time ends it */
#define R_STAT_MS	10000	/* #922: the stat thread's time, by the clock */
#define R_STALL_MS	15000	/* #922: no call this long, by the clock */

static const char *const r_kind[R_THREADS] = {
	"getsid", "getpgid", "kill", "stat"
};
static int	r_wrong[R_THREADS], r_round[R_THREADS], r_ended[R_THREADS];
static int	r_done, r_over;
/*
 * #922: the stat thread's time is up -- raised by the wait, which counts it by
 * the clock (#1009), served since #923.  When this was written no handler
 * served clock_gettime(), and the first version of this read a timespec the
 * call had never written, so the time never ran out: mono_ms() says -1 for a
 * refusal, and the arm says it could not count its times.
 */
static int	r_stat_time_up;

static int
rpc_others_under_way(void)
{
	int	k;

	for (k = 0; k < R_STAT; k++)
		if (__atomic_load_n(&r_round[k], __ATOMIC_SEQ_CST) == 0)
			return 0;
	return 1;
}

static void *
rpc_thread(void *arg)
{
	int		kind = (int)(uintptr_t)arg;
	int		i, ok;

	while (kind == R_STAT && !rpc_others_under_way()
	       && !__atomic_load_n(&r_over, __ATOMIC_SEQ_CST))
		pause_a_little();
	for (i = 0; ; i++) {
		struct stat	st;

		switch (kind) {
		case 0:
			ok = getsid(0) > 0;
			break;
		case 1:
			ok = getpgid(0) > 0;
			break;
		case 2:
			ok = kill(getpid(), 0) == 0;
			break;
		default:
			ok = stat(F_PATH, &st) == 0;
			break;
		}
		if (!ok)
			__atomic_add_fetch(&r_wrong[kind], 1, __ATOMIC_SEQ_CST);
		__atomic_store_n(&r_round[kind], i + 1, __ATOMIC_SEQ_CST);
		if (kind == R_STAT) {
			/* #922: on its count, or on its time with a few */
			if (i + 1 >= R_STATS || (i + 1 >= R_STATS_LEAST &&
			    __atomic_load_n(&r_stat_time_up,
					    __ATOMIC_SEQ_CST))) {
				__atomic_store_n(&r_over, 1, __ATOMIC_SEQ_CST);
				break;
			}
		} else if (i + 1 >= R_ROUNDS &&
			   __atomic_load_n(&r_over, __ATOMIC_SEQ_CST)) {
			break;
		}
	}
	__atomic_store_n(&r_ended[kind], 1, __ATOMIC_SEQ_CST);
	__atomic_add_fetch(&r_done, 1, __ATOMIC_SEQ_CST);
	return NULL;
}

static void
arm_threads_in_servers(void)
{
	pthread_attr_t	attr;
	pthread_t	th;
	int		i, k, n, rc, done, stuck = -1;
	int		seen[R_THREADS] = { 0 };
	long long	t0, now, last[R_THREADS];

	if (access_by_stat(F_PATH) != 0) {
		not_asked(22, "no disk mounted on this boot");
		return;
	}
	(void)pthread_attr_init(&attr);
	(void)pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
	for (i = 0; i < R_THREADS; i++) {
		rc = pthread_create(&th, &attr, rpc_thread,
				    (void *)(uintptr_t)i);
		if (rc != 0) {
			verdict(22, 0, "pthread_create %d said %d", i, rc);
			return;
		}
	}
	(void)pthread_attr_destroy(&attr);

	/* #922: until all four have ended, or one has completed no call for
	 * R_STALL_MS -- the reply it waits for is not coming.  #1009: by the
	 * clock, each thread from its last call. */
	t0 = mono_ms();
	for (k = 0; k < R_THREADS; k++)
		last[k] = t0;
	while (__atomic_load_n(&r_done, __ATOMIC_SEQ_CST) < R_THREADS
	       && stuck < 0 && t0 >= 0) {
		pause_a_little();
		now = mono_ms();
		if (now < 0) {
			t0 = -1;
			break;
		}
		if (now - t0 >= R_STAT_MS)
			__atomic_store_n(&r_stat_time_up, 1, __ATOMIC_SEQ_CST);
		for (k = 0; k < R_THREADS; k++) {
			n = __atomic_load_n(&r_round[k], __ATOMIC_SEQ_CST);
			if (__atomic_load_n(&r_ended[k], __ATOMIC_SEQ_CST)
			    || n != seen[k])
				last[k] = now;
			else if (now - last[k] >= R_STALL_MS && stuck < 0)
				stuck = k;
			seen[k] = n;
		}
	}
	done = __atomic_load_n(&r_done, __ATOMIC_SEQ_CST);
	__atomic_store_n(&r_over, 1, __ATOMIC_SEQ_CST); /* if stat never came back */
	if (t0 < 0) {
		verdict(22, 0, "CLOCK_MONOTONIC refused: the arm could not count "
			"its times, %d of %d threads ended", done, R_THREADS);
		return;
	}
	if (stuck >= 0) {
		verdict(22, 0, "the %s thread completed no call in %d s, after "
			"%d: a reply that never came back -- %s %d/%d, %s %d/%d, "
			"%s %d/%d, %s %d/%d made/wrong", r_kind[stuck],
			R_STALL_MS / 1000, r_round[stuck],
			r_kind[0], r_round[0], r_wrong[0],
			r_kind[1], r_round[1], r_wrong[1],
			r_kind[2], r_round[2], r_wrong[2],
			r_kind[3], r_round[3], r_wrong[3]);
		return;
	}
	verdict(22, done == R_THREADS
		&& r_wrong[0] + r_wrong[1] + r_wrong[2] + r_wrong[3] == 0,
		"%d of %d threads ended, at once in two servers: %s %d made "
		"and %d wrong, %s %d and %d, %s %d and %d, %s %d and %d",
		done, R_THREADS,
		r_kind[0], r_round[0], r_wrong[0],
		r_kind[1], r_round[1], r_wrong[1],
		r_kind[2], r_round[2], r_wrong[2],
		r_kind[3], r_round[3], r_wrong[3]);
}

/*
 * ── [23] The null signal ────────────────────────────────────────────────
 *
 * kill(pid, 0) sends nothing and asks whether the process is there.  A child
 * that has ended and has not been waited for still is, and once it has been
 * the pid is nobody's.
 */
static void
arm_null_signal(void)
{
	pid_t	child;
	int	self, before, after, saved, status = 0;

	self = kill(getpid(), 0);
	child = fork();
	if (child < 0) {
		fork_refused(23, errno);
		return;
	}
	if (child == 0)
		_exit(0);
	before = kill(child, 0);
	(void)waitpid(child, &status, 0);
	errno = 0;
	after = kill(child, 0);
	saved = errno;
	verdict(23, self == 0 && before == 0 && after == -1 && saved == ESRCH,
		"kill(pid, 0) answered %d for this process, %d for a child not "
		"yet waited for, and %d with errno %d once it was", self, before,
		after, saved);
}

/*
 * ── [21] Many forks ─────────────────────────────────────────────────────
 *
 * Each child has a whole personality to bring up, with two threads of its own,
 * in the time it takes to answer, so a race there is met about once in a
 * hundred forks and no single fork shows it.  Each child leaves its own number,
 * so that a status that came from somewhere else is not taken for the answer.
 */
#define FORKS		200

static void
arm_many_forks(void)
{
	int	i, wrong = 0, last = 0;

	if (!forks_are_answered(21))
		return;

	for (i = 0; i < FORKS; i++) {
		int	status = 0;
		pid_t	pid = fork();

		if (pid < 0) {
			verdict(21, 0, "fork %d failed, errno %d", i, errno);
			return;
		}
		if (pid == 0)
			_exit(i & 0x7f);
		if (waitpid(pid, &status, 0) != pid || !WIFEXITED(status)
		    || WEXITSTATUS(status) != (i & 0x7f)) {
			wrong++;
			last = status;
		}
	}
	verdict(21, wrong == 0, "%d children, each its number back, and %d "
		"wrong, the last with status %#x", FORKS, wrong,
		(unsigned)last);
}

static int
as_exec_child(void)
{
	void	*anywhere, *at_zero;

	anywhere = mmap(NULL, PAGE, PROT_READ | PROT_WRITE,
			MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	at_zero = mmap(NULL, PAGE, PROT_READ | PROT_WRITE,
		       MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
	/* 0 for "as it should be": what the status can carry is one byte. */
	if (anywhere == MAP_FAILED || anywhere == NULL)
		return 1;
	if (at_zero != MAP_FAILED)
		return 2;
	return 0;
}

static void
arm_page_zero(void)
{
	char	*argv[3];
	char	*envp[1];
	pid_t	pid, got;
	int	status = 0;

	if (!program_is_there(19, "/musl_test"))
		return;
	argv[0] = (char *)"/musl_test";
	argv[1] = (char *)"child";
	argv[2] = NULL;
	envp[0] = NULL;
	pid = fork();
	if (pid < 0) {
		fork_refused(19, errno);
		return;
	}
	if (pid == 0) {
		(void)execve(argv[0], argv, envp);
		_exit(127);
	}
	got = waitpid(pid, &status, 0);
	verdict(19, got == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0,
		"an exec'd program was refused page zero, by an allocation "
		"that could land anywhere and by asking for it: status %#x",
		(unsigned)status);
}

/*
 * ── [25] The two clocks, and the sleeps they measure (#923) ─────────────
 *
 * clock_gettime() reaches libposix-uros as SYS_clock_gettime, which had no
 * handler: it answered ENOSYS and left the timespec as it was.  Both clocks
 * must answer, gettimeofday() must agree with the calendar to the second, and
 * a clock nobody has must be refused with EINVAL.
 *
 * The monotonic clock is then read 100000 times by four threads at once, each
 * sleeping a millisecond every 1000 readings so that it wakes on whatever
 * processor is free.  Before each reading a thread takes the largest reading
 * any of them has published, and after it publishes its own: no reading may
 * be below what was published before it was taken.  The processors' TSCs
 * need not agree, and the kernel's clock must not show it.  One thread alone
 * could not see it: a thread that wakes goes back to the processor it last
 * ran on when that one is idle (HW_FOOTPRINT), and with the kernel's floor
 * taken out it read 0 of 100000 back.
 *
 * And 50 sleeps of 10 ms must each take at least 10 ms -- a timed wait counted
 * from the next tick could end up to a tick early, which at 100 Hz is the
 * whole of a 10 ms sleep.  A sleep is short when both clocks say so, and the
 * shortest is said by the clock that measured it longer: where the TSCs
 * disagree the monotonic clock pauses rather than go back, and it alone
 * measures short a sleep that began on a processor ahead of the rest.
 *
 * It must have gone on, though: one that stands still goes back in no reading,
 * and is short in every sleep, which is judged by the other clock (#1123).
 * Over the 50 it must show nine tenths of what the calendar does.
 */
#define CLK_READERS	4
#define CLK_READS	25000			/* each, 100000 in all */
#define CLK_MS		(12 * WAIT_MS)		/* the readers' time, 60 s */
#define CLK_NAP_NS	(10LL * 1000 * 1000)

static long long	clk_published;	/* ns, the largest reading published */
static long long	clk_worst;	/* ns, the furthest one went back */
static int		clk_back;	/* readings below what was published */
static int		clk_refused;	/* readers refused a reading */
static int		clk_finished;	/* readers done */

static long long
ts_ns(const struct timespec *t)
{
	return (long long)t->tv_sec * 1000000000LL + t->tv_nsec;
}

/* *x becomes v if v is larger, with any number of threads at it. */
static void
clk_raise(long long *x, long long v)
{
	long long	cur = __atomic_load_n(x, __ATOMIC_SEQ_CST);

	while (v > cur && !__atomic_compare_exchange_n(x, &cur, v, 0,
						       __ATOMIC_SEQ_CST,
						       __ATOMIC_SEQ_CST))
		;
}

static void *
clock_reader(void *arg)
{
	struct timespec	ms = { 0, 1000 * 1000 }, now;
	long long	seen, mine;
	int		i;

	for (i = 0; i < CLK_READS; i++) {
		if (i % 1000 == 999)
			(void)nanosleep(&ms, NULL);
		seen = __atomic_load_n(&clk_published, __ATOMIC_SEQ_CST);
		if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) {
			__atomic_add_fetch(&clk_refused, 1, __ATOMIC_SEQ_CST);
			break;
		}
		mine = ts_ns(&now);
		if (mine < seen) {
			__atomic_add_fetch(&clk_back, 1, __ATOMIC_SEQ_CST);
			clk_raise(&clk_worst, seen - mine);
		}
		clk_raise(&clk_published, mine);
	}
	__atomic_add_fetch(&clk_finished, 1, __ATOMIC_SEQ_CST);
	return arg;
}

static void
arm_clocks(void)
{
	struct timespec	mono = { -1, -1 }, cal = { -1, -1 }, other;
	struct timespec	start, end, ma, mb, ca, cb;
	struct timespec	nap = { 0, 10 * 1000 * 1000 };
	struct timeval	tv = { -1, -1 };
	pthread_t	th[CLK_READERS];
	int		rc_mono, rc_cal, rc_tv, rc_other, err_other, i;
	int		rc = 0, made = 0, finished;
	struct mt_window w;
	long long	waited;
	int		short_both = 0, short_mono = 0;
	long long	dm, dc, longer, shortest = -1, took = -1;
	long long	sum_m = 0, sum_c = 0;	/* ns, the 50 sleeps' */

	rc_mono = clock_gettime(CLOCK_MONOTONIC, &mono);
	rc_cal = clock_gettime(CLOCK_REALTIME, &cal);
	rc_tv = gettimeofday(&tv, NULL);
	errno = 0;
	rc_other = clock_gettime((clockid_t)99, &other);
	err_other = errno;

	(void)clock_gettime(CLOCK_MONOTONIC, &start);
	for (i = 0; i < CLK_READERS && rc_mono == 0 && rc == 0; i++) {
		rc = pthread_create(&th[i], NULL, clock_reader, NULL);
		if (rc == 0)
			made++;
	}
	mt_window_start(&w, 10);
	while (__atomic_load_n(&clk_finished, __ATOMIC_SEQ_CST) < made &&
	       !mt_window_over(&w, CLK_MS))
		mt_window_pause(&w);
	waited = mt_window_ms(&w);
	finished = __atomic_load_n(&clk_finished, __ATOMIC_SEQ_CST);
	if (finished == made) {
		for (i = 0; i < made; i++)
			(void)pthread_join(th[i], NULL);
		if (clock_gettime(CLOCK_MONOTONIC, &end) == 0 && rc_mono == 0)
			took = (ts_ns(&end) - ts_ns(&start)) / 1000000;
	}

	for (i = 0; i < 50 && rc_mono == 0 && rc_cal == 0; i++) {
		(void)clock_gettime(CLOCK_MONOTONIC, &ma);
		(void)clock_gettime(CLOCK_REALTIME, &ca);
		(void)nanosleep(&nap, NULL);
		(void)clock_gettime(CLOCK_MONOTONIC, &mb);
		(void)clock_gettime(CLOCK_REALTIME, &cb);
		dm = ts_ns(&mb) - ts_ns(&ma);
		dc = ts_ns(&cb) - ts_ns(&ca);
		sum_m += dm;
		sum_c += dc;
		longer = dm > dc ? dm : dc;
		if (shortest < 0 || longer < shortest)
			shortest = longer;
		if (dm < CLK_NAP_NS)
			short_mono++;
		if (longer < CLK_NAP_NS)
			short_both++;
	}

	if (rc != 0)
		verdict(25, 0, "pthread_create %d said %d", made, rc);
	else if (finished < made)
		verdict(25, 0, "of %d threads reading the monotonic clock, %d "
			"had finished after %lld ms", made, finished, waited);
	else {
		int ok = rc_mono == 0 && rc_cal == 0 && rc_tv == 0 &&
			rc_other == -1 && err_other == EINVAL &&
			clk_refused == 0 && clk_back == 0 && short_both == 0 &&
			sum_m >= sum_c / 10 * 9 &&
			tv.tv_sec - cal.tv_sec >= 0 &&
			tv.tv_sec - cal.tv_sec <= 1;

		verdict(25, ok, "monotonic %lld.%09ld, calendar %lld, day %lld; "
			"clock 99: %d errno %d; %d of 100000 readings by %d "
			"threads went back, by %lld ns at most, %d threads "
			"refused, in %lld ms",
			(long long)mono.tv_sec, (long)mono.tv_nsec,
			(long long)cal.tv_sec, (long long)tv.tv_sec, rc_other,
			err_other, clk_back, made, clk_worst, clk_refused,
			took);
		verdict_more(25, ok, "and %d of 50 10 ms sleeps short by both "
			"clocks, %d by the monotonic one, shortest %lld ns; "
			"over them it went on by %lld ms, and the calendar by "
			"%lld", short_both, short_mono, shortest,
			sum_m / 1000000, sum_c / 1000000);
	}
}

/*
 * ── [26] The environment a program is started with (#916) ───────────────
 *
 * crt0 has a static program's environment, from the bootstrap server or from
 * the stack exec_server built, and musl's __environ was never set from it:
 * getenv() answered NULL for every name, environ read NULL, and execv()
 * passed an empty environment on.  Nor was the program's name, so err() and
 * warn() said "(null)".  This program starts itself again with two
 * variables.  The child reads one back, counts what environ holds and reads
 * its own short name, prints what it read, and answers in its status which
 * of them were wrong: libposix-uros has no pipe() to send the reading back
 * on (#904).
 */
#define ENV_FIRST	"MUSL_TEST_FIRST=1"
#define ENV_NAME	"MUSL_TEST_ENV"
#define ENV_VALUE	"set by arm 26 (#916)"

/* The child's status, a bit for each thing it found wrong. */
#define ENV_NONE	1	/* getenv() found no ENV_NAME */
#define ENV_OTHER	2	/* it found another value */
#define ENV_COUNT	4	/* environ held other than the two */
#define ENV_NAMED	8	/* its short name was not musl_test */

static int
as_env_child(void)
{
	const char	*v = getenv(ENV_NAME);
	char		**e;
	int		n = 0, wrong = 0;

	for (e = environ; e != NULL && *e != NULL; e++)
		n++;
	if (v == NULL)
		wrong |= ENV_NONE;
	else if (strcmp(v, ENV_VALUE) != 0)
		wrong |= ENV_OTHER;
	if (n != 2)
		wrong |= ENV_COUNT;
	if (program_invocation_short_name == NULL ||
	    strcmp(program_invocation_short_name, "musl_test") != 0)
		wrong |= ENV_NAMED;
	/* musl prints a null string as "(null)", which is what it was */
	printf("musl_test (env child): getenv(\"%s\") gave %s%s%s, environ "
	       "held %d, and the program's short name is %s\n", ENV_NAME,
	       v != NULL ? "\"" : "", v != NULL ? v : "nothing",
	       v != NULL ? "\"" : "", n, program_invocation_short_name);
	return wrong;
}

static void
arm_environment(void)
{
	char	*argv[3];
	char	*envp[3];
	pid_t	pid, got;
	int	status = 0, wrong;

	if (!program_is_there(26, "/musl_test"))
		return;
	argv[0] = (char *)"/musl_test";
	argv[1] = (char *)"env";
	argv[2] = NULL;
	envp[0] = (char *)ENV_FIRST;
	envp[1] = (char *)ENV_NAME "=" ENV_VALUE;
	envp[2] = NULL;
	pid = fork();
	if (pid < 0) {
		fork_refused(26, errno);
		return;
	}
	if (pid == 0) {
		(void)execve(argv[0], argv, envp);
		_exit(127);
	}
	got = waitpid(pid, &status, 0);
	wrong = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
	if (got != pid || wrong < 0 || wrong > 15)
		verdict(26, 0, "a child exec'd with two variables ended with "
			"status %#x", (unsigned)status);
	else
		verdict(26, wrong == 0, "a child exec'd with %s and %s=\"%s\" "
			"answered %d: getenv() found %s, environ held %s, and "
			"its short name was %s", ENV_FIRST, ENV_NAME, ENV_VALUE,
			wrong, (wrong & ENV_NONE) ? "nothing" :
			(wrong & ENV_OTHER) ? "another value" : "it",
			(wrong & ENV_COUNT) ? "other than two" : "two",
			(wrong & ENV_NAMED) ? "not musl_test" : "musl_test");
}

/*
 * ── [30] dup(), dup2() and dup3(): two names for one description (#897) ─
 *
 * A descriptor names an open file description, and the description holds the
 * offset.  dup() gives it a second number, so a read through one moves the
 * other's offset too, and the file stays open until the last name closes.
 * The three answered ENOSYS, and the table under them kept a description per
 * descriptor.  The file is one on the root disk that nobody writes; the arm
 * only reads it.
 */
#define DUP_READ	16

static void
arm_dup(void)
{
	char	buf[DUP_READ];
	off_t	shared, by_two, after_close;
	int	fd, d, two, same, rc_bad, err_bad, rc_neg, err_neg;
	int	rc_self, err_self, rc_flag, err_flag, rc_gone, err_gone, ok;

	if (!program_is_there(30, F_PATH))
		return;
	fd = open(F_PATH, O_RDONLY);
	if (fd < 0) {
		verdict(30, 0, "open failed, errno %d", errno);
		return;
	}
	d = dup(fd);
	if (d < 0) {
		verdict(30, 0, "dup(%d) failed, errno %d", fd, errno);
		(void)close(fd);
		return;
	}
	if (read(fd, buf, sizeof buf) != (ssize_t)sizeof buf) {
		verdict(30, 0, "reading %d bytes failed, errno %d", DUP_READ,
			errno);
		(void)close(d);
		(void)close(fd);
		return;
	}
	shared = lseek(d, 0, SEEK_CUR);
	two = dup2(fd, 20);
	by_two = lseek(20, 0, SEEK_CUR);
	same = dup2(fd, fd);
	rc_neg = dup2(fd, -1);
	err_neg = errno;
	rc_self = dup3(fd, fd, 0);
	err_self = errno;
	rc_flag = dup3(fd, 21, 0x1);	/* not a flag dup3() takes */
	err_flag = errno;
	/* The first name closed, the others still reach the file. */
	(void)close(fd);
	after_close = lseek(d, 0, SEEK_CUR);
	(void)close(d);
	rc_bad = dup2(d, 21);		/* closed, so nothing to copy */
	err_bad = errno;
	(void)close(20);
	rc_gone = (int)lseek(20, 0, SEEK_CUR);
	err_gone = errno;
	ok = d >= 0 && d != fd && shared == DUP_READ && two == 20
		&& by_two == DUP_READ && same == fd && rc_neg == -1
		&& err_neg == EBADF && rc_self == -1 && err_self == EINVAL
		&& rc_flag == -1 && err_flag == EINVAL
		&& after_close == DUP_READ && rc_bad == -1 && err_bad == EBADF
		&& rc_gone == -1 && err_gone == EBADF;
	verdict(30, ok,
		"after %d bytes read on %d, its dup %d was at %ld and dup2's "
		"20 at %ld; dup2 onto itself gave %d, onto -1 %d errno %d; "
		"dup3 onto itself %d errno %d, with a bad flag %d errno %d",
		DUP_READ, fd, d, (long)shared, (long)by_two, same, rc_neg,
		err_neg, rc_self, err_self, rc_flag, err_flag);
	verdict_more(30, ok,
		"and with %d closed, %d was at %ld; dup2 of a closed one %d "
		"errno %d, and 20 closed read %d errno %d", fd, d,
		(long)after_close, rc_bad, err_bad, rc_gone, err_gone);
}

/*
 * ── [31] A dup() is still one description after execve() (#897) ────────
 *
 * The descriptors that cross an exec go to the new image as records, and the
 * new image opens each record again.  Two names of one description came out
 * two opens of the file, each with an offset of its own, each writing over
 * what the other wrote.  And a name dup3() gave with O_CLOEXEC must not
 * cross at all.  This program starts itself again holding 20 and 21, one
 * description, and 22, made with O_CLOEXEC; the child reads through 20, looks
 * at 21's offset and at 22, prints what it found, and answers in its status.
 *
 * The parent keeps its own 20, 21 and 22 open until the child is done.  Its
 * copies and the child's share one open file in the file server, and a
 * close() in either closes it for both, so that the child's read failed:
 * #932.  This arm asks about the exec, and that is a question of its own.
 */
#define DUP_LOST	1	/* 20 or 21 did not cross, or at another offset */
#define DUP_APART	2	/* a read on 20 left 21's offset where it was */
#define DUP_CLOEXEC	4	/* 22, made with O_CLOEXEC, crossed */
#define DUP_UNREAD	8	/* the read on 20 itself failed */

static int
as_dup_child(void)
{
	char	buf[DUP_READ];
	off_t	at20, at21, moved = -1, at22;
	ssize_t	got = -2;		/* -2: not asked */
	int	wrong = 0, err_read = 0, err22;

	at20 = lseek(20, 0, SEEK_CUR);
	at21 = lseek(21, 0, SEEK_CUR);
	if (at20 != DUP_READ || at21 != DUP_READ) {
		wrong |= DUP_LOST;
	} else {
		got = read(20, buf, sizeof buf);
		err_read = errno;
		if (got != (ssize_t)sizeof buf)
			wrong |= DUP_UNREAD;
		else if ((moved = lseek(21, 0, SEEK_CUR)) != 2 * DUP_READ)
			wrong |= DUP_APART;
	}
	at22 = lseek(22, 0, SEEK_CUR);
	err22 = errno;
	if (at22 != -1 || err22 != EBADF)
		wrong |= DUP_CLOEXEC;
	printf("musl_test (dup child): 20 at %ld and 21 at %ld; a read of %d "
	       "bytes on 20 gave %ld errno %d, and 21 was then at %ld; 22 "
	       "answered %ld errno %d\n", (long)at20, (long)at21, DUP_READ,
	       (long)got, got < 0 ? err_read : 0, (long)moved, (long)at22,
	       err22);
	return wrong;
}

static void
arm_dup_across_exec(void)
{
	char	buf[DUP_READ];
	char	*argv[3];
	char	*envp[1];
	pid_t	pid, got;
	int	fd, status = 0, wrong, rc20, rc21, rc22;

	if (!program_is_there(31, "/musl_test"))
		return;
	fd = open(F_PATH, O_RDONLY);
	if (fd < 0) {
		verdict(31, 0, "open failed, errno %d", errno);
		return;
	}
	if (read(fd, buf, sizeof buf) != (ssize_t)sizeof buf) {
		verdict(31, 0, "reading %d bytes failed, errno %d", DUP_READ,
			errno);
		(void)close(fd);
		return;
	}
	rc20 = dup2(fd, 20);
	rc21 = dup2(fd, 21);
	rc22 = dup3(fd, 22, O_CLOEXEC);
	(void)close(fd);
	if (rc20 != 20 || rc21 != 21 || rc22 != 22) {
		verdict(31, 0, "dup2 onto 20 and 21 gave %d and %d, dup3 onto "
			"22 %d, errno %d", rc20, rc21, rc22, errno);
		(void)close(20);
		(void)close(21);
		(void)close(22);
		return;
	}
	argv[0] = (char *)"/musl_test";
	argv[1] = (char *)"dup";
	argv[2] = NULL;
	envp[0] = NULL;
	pid = fork();
	if (pid < 0) {
		fork_refused(31, errno);
		(void)close(20);
		(void)close(21);
		(void)close(22);
		return;
	}
	if (pid == 0) {
		(void)execve(argv[0], argv, envp);
		_exit(127);
	}
	got = waitpid(pid, &status, 0);
	/* Only now: a close before the child's read closed the file for the
	 * child too (#932, and the comment above). */
	(void)close(20);
	(void)close(21);
	(void)close(22);
	wrong = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
	if (got != pid || wrong < 0 || wrong > 15)
		verdict(31, 0, "a child exec'd holding 20, 21 and 22 ended "
			"with status %#x", (unsigned)status);
	else
		verdict(31, wrong == 0, "a child exec'd holding 20 and 21, one "
			"description at %d, and 22 made with O_CLOEXEC answered "
			"%d: 20 and 21 %s, %s, and 22 %s", DUP_READ, wrong,
			(wrong & DUP_LOST) ? "did not both cross at that offset"
			: "crossed at that offset",
			(wrong & DUP_LOST) ? "the read was not asked"
			: (wrong & DUP_UNREAD) ? "the read on 20 failed"
			: (wrong & DUP_APART) ? "a read on 20 left 21 where it was"
			: "a read on 20 moved 21",
			(wrong & DUP_CLOEXEC) ? "crossed" : "did not cross");
}

/*
 * ── [32] A pipe in one process (#904) ─────────────────────────────────────
 *
 * pipe() answered ENOSYS.  Bytes written come out in order and once, a read
 * takes part of a write and the next read the rest, writev()'s pieces come
 * out as one run, a dup() of the write end writes into the same pipe, and the
 * ends say what they are: a FIFO to fstat(), not seekable, and each refusing
 * the other's call.  With O_NONBLOCK an empty pipe answers EAGAIN to a read,
 * and the pipe takes 64 KiB, as Linux's does, and then EAGAIN to a write.
 */
#define PIPE_HOLDS	65536

static void
arm_pipe(void)
{
	char		buf[PIPE_BUF];
	struct iovec	v[2];
	struct stat	st;
	int		fds[2], nb[2], d;
	ssize_t		w1, r1, r2, wv, rv, wd, rd, r_wrong, w_wrong, r_empty;
	ssize_t		w_full, r_drain, w_again;
	int		e_seek, e_rwrong, e_wwrong, e_empty, e_full, fifo;
	long		filled = 0;
	int		bytes_ok, ok;

	if (pipe(fds) != 0) {
		verdict(32, 0, "pipe failed, errno %d", errno);
		return;
	}
	w1 = write(fds[1], "abcdefghij", 10);
	r1 = read(fds[0], buf, 4);
	r2 = read(fds[0], buf + 4, sizeof buf - 4);
	bytes_ok = r1 == 4 && r2 == 6 && memcmp(buf, "abcdefghij", 10) == 0;
	v[0].iov_base = (void *)"12";
	v[0].iov_len = 2;
	v[1].iov_base = (void *)"345";
	v[1].iov_len = 3;
	wv = writev(fds[1], v, 2);
	rv = read(fds[0], buf, sizeof buf);
	bytes_ok = bytes_ok && rv == 5 && memcmp(buf, "12345", 5) == 0;
	d = dup(fds[1]);
	wd = d >= 0 ? write(d, "x", 1) : -1;
	if (d >= 0)
		(void)close(d);
	rd = read(fds[0], buf, sizeof buf);
	bytes_ok = bytes_ok && rd == 1 && buf[0] == 'x';
	fifo = fstat(fds[0], &st) == 0 && S_ISFIFO(st.st_mode);
	e_seek = lseek(fds[0], 0, SEEK_CUR) == -1 ? errno : 0;
	r_wrong = read(fds[1], buf, 1);
	e_rwrong = errno;
	w_wrong = write(fds[0], "y", 1);
	e_wwrong = errno;
	(void)close(fds[0]);
	(void)close(fds[1]);

	if (pipe2(nb, O_NONBLOCK) != 0) {
		verdict(32, 0, "pipe2(O_NONBLOCK) failed, errno %d", errno);
		return;
	}
	r_empty = read(nb[0], buf, sizeof buf);
	e_empty = errno;
	memset(buf, 'z', sizeof buf);
	for (;;) {
		ssize_t	w = write(nb[1], buf, sizeof buf);

		if (w <= 0 || filled > 2 * PIPE_HOLDS)
			break;
		filled += w;
	}
	w_full = write(nb[1], buf, 1);
	e_full = errno;
	r_drain = read(nb[0], buf, sizeof buf);
	w_again = write(nb[1], buf, sizeof buf);
	(void)close(nb[0]);
	(void)close(nb[1]);

	ok = w1 == 10 && bytes_ok && wv == 5 && wd == 1 && fifo
		&& e_seek == ESPIPE && r_wrong == -1 && e_rwrong == EBADF
		&& w_wrong == -1 && e_wwrong == EBADF && r_empty == -1
		&& e_empty == EAGAIN && filled == PIPE_HOLDS && w_full == -1
		&& e_full == EAGAIN && r_drain == PIPE_BUF
		&& w_again == PIPE_BUF;
	verdict(32, ok,
		"10 bytes read as %zd and %zd, writev's 5 as %zd, a dup's byte "
		"as %zd, %s; %s, lseek errno %d, read on the write end %zd "
		"errno %d, write on the read end %zd errno %d", r1, r2, rv, rd,
		/* not judged here (#839) */
		bytes_ok ? "in order" : "NOT in order",
		fifo ? "a FIFO" : "NOT a FIFO", e_seek, r_wrong, e_rwrong,
		w_wrong, e_wwrong);
	verdict_more(32, ok,
		"and with O_NONBLOCK: empty read %zd errno %d, took %ld bytes, "
		"then %zd errno %d, and after a read of %zd a write of %zd",
		r_empty, e_empty, filled, w_full, e_full, r_drain, w_again);
}

/*
 * Children that may block, watched: a child waiting on a pipe that nothing
 * will write or end -- a pipe_server missing, or the end of file broken -- is
 * a boot with no verdict.  Each is given `secs'; one still there then is
 * killed.  Returns
 * how many were killed, each one's status in status[], and in *others how
 * many children not in pid[] the wait collected.
 *
 * The wait is waitpid(-1, WNOHANG), the one non-blocking wait libposix-uros
 * has: given a pid, WNOHANG is not honoured and the call blocks
 * (posix_wait.c), which held this watch on a child that never ended.  Every
 * arm above waits for its own children, so by here what it collects is one
 * of these, and *others says so if not.
 */
static int
watch_children(pid_t *pid, int n, int secs, int *status, int *others)
{
	int	left = n, killed = 0, i, st, ours;
	pid_t	got;
	struct mt_window w;

	*others = 0;
	for (i = 0; i < n; i++)
		status[i] = -1;
	/* #1009: secs by the clock, which the lines that print them say. */
	mt_window_start(&w, 10);
	while (left > 0 && !mt_window_over(&w, (long long)secs * 1000)) {
		while (left > 0 && (got = waitpid(-1, &st, WNOHANG)) > 0) {
			ours = 0;
			for (i = 0; i < n; i++)
				if (pid[i] == got && status[i] == -1) {
					status[i] = st;
					left--;
					ours = 1;
				}
			if (!ours)
				(*others)++;
		}
		if (left > 0)
			mt_window_pause(&w);
	}
	for (i = 0; i < n; i++) {
		if (status[i] != -1)
			continue;
		(void)kill(pid[i], SIGKILL);
		(void)waitpid(pid[i], &status[i], 0);
		killed++;
	}
	return killed;
}

/*
 * ── [33] Two processes write one pipe at once (#904) ──────────────────────
 *
 * A write of up to PIPE_BUF bytes is whole however many write.  Two children
 * each write 64 records of PIPE_BUF bytes, each record filled with its
 * writer's mark and number, and a third reads all 128 and looks at every
 * record: one writer's bytes only, and each writer's numbers in order.  The
 * 512 KiB go round the 64 KiB ring eight times, so records are split where it
 * wraps, and the three block on a full pipe and on an empty one.
 */
#define PW_RECORDS	64

/* What the reading child answers in its status. */
#define PW_TORN		1	/* a record held two writers' bytes */
#define PW_ORDER	2	/* a writer's records came out of order */
#define PW_READ		4	/* a read failed */

static void
pipe_record(unsigned char *rec, int writer, int n)
{
	memset(rec, (writer * 64 + n) & 0xff, PIPE_BUF);
	rec[0] = (unsigned char)writer;
	rec[1] = (unsigned char)n;
}

static int
pipe_writer(int fd, int writer)
{
	unsigned char	rec[PIPE_BUF];
	int		n;

	for (n = 0; n < PW_RECORDS; n++) {
		pipe_record(rec, writer, n);
		if (write(fd, rec, sizeof rec) != (ssize_t)sizeof rec)
			return 1;
	}
	return 0;
}

static int
pipe_reader(int fd)
{
	static unsigned char	rec[PIPE_BUF];
	unsigned char		want[PIPE_BUF];
	int			next[3] = { 0, 0, 0 };
	int			wrong = 0, got, k;
	size_t			have;

	for (k = 0; k < 2 * PW_RECORDS; k++) {
		for (have = 0; have < sizeof rec; have += (size_t)got) {
			got = (int)read(fd, rec + have, sizeof rec - have);
			if (got <= 0)
				return wrong | PW_READ;
		}
		if (rec[0] != 1 && rec[0] != 2) {
			wrong |= PW_TORN;
			continue;
		}
		pipe_record(want, rec[0], rec[1]);
		if (memcmp(rec, want, sizeof want) != 0)
			wrong |= PW_TORN;
		if (rec[1] != next[rec[0]])
			wrong |= PW_ORDER;
		next[rec[0]] = rec[1] + 1;
	}
	if (next[1] != PW_RECORDS || next[2] != PW_RECORDS)
		wrong |= PW_ORDER;
	return wrong;
}

static void
arm_pipe_writers(void)
{
	pid_t	pid[3];
	int	status[3], fds[2], i, killed, others, rstat, w1, w2;

	if (pipe(fds) != 0) {
		verdict(33, 0, "pipe failed, errno %d", errno);
		return;
	}
	for (i = 0; i < 3; i++) {
		pid[i] = fork();
		if (pid[i] < 0) {
			int	e = errno;	/* the fork's, before the cleanup */

			while (--i >= 0) {
				(void)kill(pid[i], SIGKILL);
				(void)waitpid(pid[i], NULL, 0);
			}
			(void)close(fds[0]);
			(void)close(fds[1]);
			fork_refused(33, e);
			return;
		}
		if (pid[i] == 0)
			_exit(i == 0 ? pipe_reader(fds[0])
				     : pipe_writer(fds[1], i));
	}
	(void)close(fds[0]);
	(void)close(fds[1]);
	killed = watch_children(pid, 3, 60, status, &others);
	rstat = WIFEXITED(status[0]) ? WEXITSTATUS(status[0]) : -1;
	w1 = WIFEXITED(status[1]) ? WEXITSTATUS(status[1]) : -1;
	w2 = WIFEXITED(status[2]) ? WEXITSTATUS(status[2]) : -1;
	verdict(33, killed == 0 && others == 0 && rstat == 0 && w1 == 0 &&
		w2 == 0,
		"two writers of %d records of %d bytes each ended %d and %d, "
		"and the reader of all %d answered %d: %s, %s%s; %d of 3 still "
		"there after 60 s, %d other children collected", PW_RECORDS,
		PIPE_BUF, w1, w2,
		2 * PW_RECORDS, rstat,
		/* not judged here (#839) */
		rstat < 0 ? "no answer" : (rstat & PW_TORN) ? "a record TORN"
		: "every record whole",
		rstat < 0 ? "no answer" : (rstat & PW_ORDER)
		? "OUT of order" : "each writer's in order",
		rstat > 0 && (rstat & PW_READ) ? ", a read FAILED" : "",
		killed, others);
}

/*
 * ── [42] End of file (#904) ──────────────────────────────────────────────
 *
 * A read on a pipe whose writers have all gone answers what is left in it,
 * then 0.  In one process, with O_NONBLOCK, so that a pipe with no end of
 * file answers EAGAIN instead of holding the arm: five bytes written, the
 * write end closed, and reads of 2, 3, and then 0 bytes.  close() tells
 * pipe_server before it returns (pipe_leave), so the third read cannot find
 * the pipe as it was.  And across fork: one child writes EOF_BYTES in three
 * writes and exits, which lets its write end go; another reads until 0.  The
 * parent holds no end, so the writer's going is the end of file.
 */
#define EOF_BYTES	300

static int
eof_reader(int fd)
{
	char	buf[128];
	long	have = 0;
	ssize_t	got;

	while ((got = read(fd, buf, sizeof buf)) > 0)
		have += got;
	if (got < 0)
		return 1;
	return have == EOF_BYTES ? 0 : 2;
}

static int
eof_writer(int fd)
{
	char	buf[EOF_BYTES / 3];
	int	i;

	memset(buf, 'e', sizeof buf);
	for (i = 0; i < 3; i++)
		if (write(fd, buf, sizeof buf) != (ssize_t)sizeof buf)
			return 1;
	return 0;
}

static void
arm_pipe_eof(void)
{
	char	buf[8];
	pid_t	pid[2];
	int	fds[2], status[2], killed, others, i, rstat, wstat;
	int	r1, r2, r3, e3, ok;

	if (pipe2(fds, O_NONBLOCK) != 0) {
		verdict(42, 0, "pipe2 failed, errno %d", errno);
		return;
	}
	(void)write(fds[1], "hello", 5);
	(void)close(fds[1]);
	r1 = (int)read(fds[0], buf, 2);
	r2 = (int)read(fds[0], buf, 3);
	errno = 0;
	r3 = (int)read(fds[0], buf, sizeof buf);
	e3 = errno;
	(void)close(fds[0]);

	if (pipe(fds) != 0) {
		verdict(42, 0, "pipe failed, errno %d", errno);
		return;
	}
	for (i = 0; i < 2; i++) {
		pid[i] = fork();
		if (pid[i] < 0) {
			int	e = errno;	/* the fork's, before the cleanup */

			while (--i >= 0) {
				(void)kill(pid[i], SIGKILL);
				(void)waitpid(pid[i], NULL, 0);
			}
			(void)close(fds[0]);
			(void)close(fds[1]);
			fork_refused(42, e);
			return;
		}
		if (pid[i] == 0) {
			if (i == 0) {
				(void)close(fds[1]);
				_exit(eof_reader(fds[0]));
			}
			(void)close(fds[0]);
			_exit(eof_writer(fds[1]));
		}
	}
	(void)close(fds[0]);
	(void)close(fds[1]);
	killed = watch_children(pid, 2, 30, status, &others);
	rstat = WIFEXITED(status[0]) ? WEXITSTATUS(status[0]) : -1;
	wstat = WIFEXITED(status[1]) ? WEXITSTATUS(status[1]) : -1;
	ok = r1 == 2 && r2 == 3 && r3 == 0 && killed == 0 &&
		others == 0 && rstat == 0 && wstat == 0;
	verdict(42, ok,
		"in one process, 5 bytes and the write end closed: reads of "
		"%d, %d and %d (errno %d), %s; across fork the writer of %d "
		"bytes ended %d and the reader to end of file %d (%s)",
		r1, r2, r3, e3, r3 == 0 ? "end of file" : "NO end of file",
		EOF_BYTES, wstat, rstat,
		rstat == 0 ? "all of them, then 0" : rstat == 2 ? "a WRONG count"
		: rstat == 1 ? "a read FAILED" : "no answer");
	verdict_more(42, ok, "and %d of 2 still there after 30 s, %d other "
		"children collected", killed, others);
}

/*
 * ── [43] EPIPE and SIGPIPE (#904) ────────────────────────────────────────
 *
 * A write on a pipe whose readers have all gone answers EPIPE and raises
 * SIGPIPE.  The parent closes the read end before it forks, so the readers
 * are gone before either child writes.  One child ignores SIGPIPE and must
 * get -1 with EPIPE; the other leaves SIGPIPE as it is and must end by it.
 * The signal goes through proc_server and may come after the write returns,
 * so that child waits for it a while, and exits with 3 if it never comes.
 * Both in children: a SIGPIPE ignored here could come after the arm put the
 * old disposition back, and end musl_test.
 */
static void
arm_pipe_epipe(void)
{
	pid_t	pid[2];
	int	fds[2], status[2], killed, others, i, quiet, loud;

	if (pipe(fds) != 0) {
		verdict(43, 0, "pipe failed, errno %d", errno);
		return;
	}
	(void)close(fds[0]);
	for (i = 0; i < 2; i++) {
		pid[i] = fork();
		if (pid[i] < 0) {
			int	e = errno;	/* the fork's, before the cleanup */

			while (--i >= 0) {
				(void)kill(pid[i], SIGKILL);
				(void)waitpid(pid[i], NULL, 0);
			}
			(void)close(fds[1]);
			fork_refused(43, e);
			return;
		}
		if (pid[i] == 0) {
			ssize_t	w;

			(void)signal(SIGPIPE, i == 0 ? SIG_IGN : SIG_DFL);
			errno = 0;
			w = write(fds[1], "x", 1);
			if (i == 0)
				_exit(w == -1 && errno == EPIPE ? 0
				      : w == -1 ? 2 : 1);
			sleep(5);
			_exit(3);
		}
	}
	(void)close(fds[1]);
	killed = watch_children(pid, 2, 30, status, &others);
	quiet = WIFEXITED(status[0]) ? WEXITSTATUS(status[0]) : -1;
	loud = WIFSIGNALED(status[1]) ? WTERMSIG(status[1]) : -1;
	verdict(43, killed == 0 && others == 0 && quiet == 0 &&
		loud == SIGPIPE,
		"with no reader left, the child that ignores SIGPIPE got %s, "
		"and the other ended %s; %d of 2 still there after 30 s, %d "
		"other children collected",
		/* not judged here (#839) */
		quiet == 0 ? "-1 with EPIPE" : quiet == 1 ? "its byte WRITTEN"
		: quiet == 2 ? "another errno" : "no answer",
		loud == SIGPIPE ? "by SIGPIPE"
		: WIFEXITED(status[1]) && WEXITSTATUS(status[1]) == 3
		? "with NO SIGPIPE" : "some other way", killed, others);
}

/*
 * ── [44] A holder killed with an end open (#904) ─────────────────────────
 *
 * Memory cannot tell that a task died; the death of its tokens can.  A child
 * that holds the write end and sleeps is killed, and a reader in another
 * child must then see end of file.  And a writer killed while it holds the
 * writers' lock: the pipe is full when it writes one byte, so it sleeps
 * inside write() with the lock held, and killed there it can never let the
 * lock go.  pipe_server frees it once the dead writer has no token on the
 * pipe left; then a second writer's ten bytes come out, after a reader has
 * drained the ring.  Without the free, the second writer waits for the lock
 * for good, and the reader for its bytes: both are watched.
 *
 * Each of the two that are killed says first, on another pipe, that it has come
 * to its sleep or to its write (#1123): a fixed time was all that said so, and
 * a child killed before it had the pipe asked nothing.  The time that is left
 * is for the few instructions from there on.  And that word is waited for as
 * the children are, for a time and no more: a pipe that fork() copied brings
 * none, and this program waited for good.
 */
#define HK_FILL		65536	/* the ring, full */
#define HK_MS		200	/* from a child's word to its sleep */
#define HK_COME_MS	30000	/* and for its word */

/* What the draining reader answers: 0, its ten bytes after the fill. */
static int
hk_drain(int fd)
{
	static char	chunk[4096];
	char		got[10];
	ssize_t		n;
	long		drained = 0;
	size_t		have = 0;

	while (drained < HK_FILL) {
		n = read(fd, chunk, sizeof chunk);
		if (n <= 0)
			return 1;
		drained += n;
	}
	while (have < sizeof got) {
		n = read(fd, got + have, sizeof got - have);
		if (n <= 0)
			return 2;
		have += (size_t)n;
	}
	return memcmp(got, "0123456789", sizeof got) == 0 ? 0 : 3;
}

/* Whether the child has come to where it is to be killed: said[] is made
 * O_NONBLOCK, and there is no fcntl() here to make it so later. */
static int
hk_has_come(int said[2])
{
	struct mt_window w;
	ssize_t	n;
	char	c;

	(void)close(said[1]);
	mt_window_start(&w, 10);
	while ((n = read(said[0], &c, 1)) < 0 && errno == EAGAIN &&
	       !mt_window_over(&w, HK_COME_MS))
		mt_window_pause(&w);
	(void)close(said[0]);
	if (n == 1)
		usleep(HK_MS * 1000);
	return n == 1;
}

static void
arm_pipe_holder_killed(void)
{
	static char	chunk[4096];
	char		got[16];
	pid_t		pid[2], w1, two[2];
	int		fds[2], said[2], status[2], killed, others, i, rstat;
	int		n, ok, dstat = -1, w2stat = -1, come[2] = { 0, 0 };

	/* A writer that sleeps, killed: the reader's end of file. */
	if (pipe(fds) != 0 || pipe2(said, O_NONBLOCK) != 0) {
		verdict(44, 0, "pipe failed, errno %d", errno);
		return;
	}
	for (i = 0; i < 2; i++) {
		pid[i] = fork();
		if (pid[i] < 0) {
			int	e = errno;	/* the fork's, before the cleanup */

			while (--i >= 0) {
				(void)kill(pid[i], SIGKILL);
				(void)waitpid(pid[i], NULL, 0);
			}
			(void)close(fds[0]);
			(void)close(fds[1]);
			(void)close(said[0]);
			(void)close(said[1]);
			fork_refused(44, e);
			return;
		}
		if (pid[i] == 0) {
			if (i == 0) {
				(void)close(said[1]);
				(void)close(fds[1]);
				_exit(read(fds[0], got, sizeof got) == 0 ? 0
				      : 1);
			}
			(void)close(fds[0]);
			(void)write(said[1], "s", 1);
			sleep(60);
			_exit(0);
		}
	}
	(void)close(fds[0]);
	(void)close(fds[1]);
	come[0] = hk_has_come(said);
	(void)kill(pid[1], SIGKILL);
	killed = watch_children(pid, 2, 30, status, &others);
	rstat = WIFEXITED(status[0]) ? WEXITSTATUS(status[0]) : -1;

	/* A writer killed holding the writers' lock. */
	if (pipe(fds) != 0 || pipe2(said, O_NONBLOCK) != 0) {
		verdict(44, 0, "pipe failed, errno %d", errno);
		return;
	}
	memset(chunk, 'f', sizeof chunk);
	for (n = 0; n < HK_FILL; n += (int)sizeof chunk)
		if (write(fds[1], chunk, sizeof chunk) != (ssize_t)sizeof chunk)
			break;
	w1 = fork();
	if (w1 == 0) {
		(void)write(said[1], "w", 1);
		(void)write(fds[1], "!", 1);	/* full: sleeps with the lock */
		_exit(0);
	}
	come[1] = hk_has_come(said);
	two[0] = two[1] = -1;
	if (w1 > 0) {
		(void)kill(w1, SIGKILL);
		(void)waitpid(w1, NULL, 0);
		for (i = 0; i < 2; i++) {
			two[i] = fork();
			if (two[i] == 0) {
				if (i == 0)
					_exit(write(fds[1], "0123456789", 10)
					      == 10 ? 0 : 1);
				_exit(hk_drain(fds[0]));
			}
		}
	}
	(void)close(fds[0]);
	(void)close(fds[1]);
	if (two[0] > 0 && two[1] > 0) {
		int	st[2] = { 0, 0 }, oth = 0;

		killed += watch_children(two, 2, 30, st, &oth);
		others += oth;
		w2stat = WIFEXITED(st[0]) ? WEXITSTATUS(st[0]) : -1;
		dstat = WIFEXITED(st[1]) ? WEXITSTATUS(st[1]) : -1;
	} else {
		for (i = 0; i < 2; i++)
			if (two[i] > 0) {
				(void)kill(two[i], SIGKILL);
				(void)waitpid(two[i], NULL, 0);
			}
	}
	ok = killed == 0 && others == 0 && rstat == 0 && w1 > 0 &&
		come[0] && come[1] && w2stat == 0 && dstat == 0;
	verdict(44, ok,
		"the reader of a pipe whose writer was killed asleep ended %d "
		"(%s); after a writer was killed holding the writers' lock, a "
		"second writer of 10 bytes ended %d",
		rstat, rstat == 0 ? "end of file" : "NO end of file", w2stat);
	verdict_more(44, ok,
		"and the reader of the full ring and those 10 ended %d (%s); %d "
		"still there after their time, %d other children collected%s",
		/* not judged here (#839) */
		dstat, dstat == 0 ? "the lock was freed"
		: dstat == 3 ? "WRONG bytes" : "the lock was NOT freed",
		killed, others, come[0] && come[1] ? ""
		: "; no word came from one of the two that were killed");
}

/*
 * ── [45] a | b, across fork() and execve() (#904) ────────────────────────
 *
 * What a shell does for a pipeline: two children, the first with the pipe's
 * write end on its stdout and the second with its read end on its stdin,
 * each exec'ing musl_test again in a mode of its own.  The writer writes
 * PX_COUNT lines and exits; the reader reads its stdin to end of file and
 * answers whether it got exactly those bytes.  Both ends cross the exec on
 * fd 1 and fd 0, mapped in the new images from pipe_server, and the end of
 * file comes when the exec'd writer exits.
 */
#define PX_LINE		"a line through a pipe across an exec\n"
#define PX_COUNT	200

static int
as_pipe_writer(void)
{
	int	i;

	for (i = 0; i < PX_COUNT; i++)
		if (write(1, PX_LINE, sizeof PX_LINE - 1) !=
		    (ssize_t)(sizeof PX_LINE - 1))
			return 1;
	return 0;
}

static int
as_pipe_reader(void)
{
	static char	buf[4 * sizeof PX_LINE];
	long		have = 0;
	ssize_t		got, k;

	while ((got = read(0, buf, sizeof buf)) > 0) {
		for (k = 0; k < got; k++)
			if (buf[k] != PX_LINE[(have + k) %
					      (long)(sizeof PX_LINE - 1)])
				return 2;
		have += got;
	}
	if (got < 0)
		return 1;
	return have == PX_COUNT * (long)(sizeof PX_LINE - 1) ? 0 : 3;
}

/*
 * #904: the pipelines scripts/ush-x86_64.py types at ush, which waits for the
 * lines these print, as a shell's user would read them: ush's own word on
 * its children is not their output.  `pipe-out | pipe-count': pipe-count
 * reads its stdin to end of file and says whether it got all pipe-out wrote,
 * [45]'s 200 lines.  `pipe-yes | pipe-head': pipe-head reads one line and
 * goes; pipe-yes, SIGPIPE ignored, writes until a write fails, and says how.
 */
static int
as_pipe_counter(void)
{
	static char	buf[4 * sizeof PX_LINE];
	const long	want = PX_COUNT * (long)(sizeof PX_LINE - 1);
	long		have = 0, wrong = 0;
	ssize_t		got, k;

	while ((got = read(0, buf, sizeof buf)) > 0) {
		for (k = 0; k < got; k++)
			if (buf[k] != PX_LINE[(have + k) %
					      (long)(sizeof PX_LINE - 1)])
				wrong++;
		have += got;
	}
	if (got < 0)
		printf("musl_test (pipe-count): WRONG -- read answered errno "
		       "%d after %ld bytes\n", errno, have);
	else if (have == want && wrong == 0)
		printf("musl_test (pipe-count): %ld bytes, %d lines as written, "
		       "then end of file\n", have, PX_COUNT);
	else
		printf("musl_test (pipe-count): WRONG -- %ld bytes of %ld, %ld "
		       "of them NOT as written, then end of file\n", have, want,
		       wrong);
	return 0;
}

static int
as_pipe_yes(void)
{
	long	lines = 0;

	(void)signal(SIGPIPE, SIG_IGN);
	while (write(1, PX_LINE, sizeof PX_LINE - 1) ==
	       (ssize_t)(sizeof PX_LINE - 1))
		lines++;
	if (errno == EPIPE)
		fprintf(stderr, "musl_test (pipe-yes): write answered EPIPE once "
			"the reader had gone\n");
	else
		fprintf(stderr, "musl_test (pipe-yes): WRONG -- write answered "
			"errno %d, NOT EPIPE, after %ld lines\n", errno,
			lines);
	return errno == EPIPE ? 0 : 1;
}

static int
as_pipe_head(void)
{
	char	line[sizeof PX_LINE], c;
	size_t	n = 0;

	while (n < sizeof line - 1 && read(0, &c, 1) == 1) {
		line[n++] = c;
		if (c == '\n')
			break;
	}
	line[n] = '\0';
	printf("musl_test (pipe-head): %s, and gone\n",
	       strcmp(line, PX_LINE) == 0 ? "one line read"
	       : "WRONG -- NOT the line written read");
	return 0;
}

/*
 * #1165: a foreground job's first command, typed at ush
 * (scripts/ush-x86_64.py), asks at its start whether its own process group is
 * its terminal's foreground one.  ush started it with fork() and execve(), its
 * fork child taking the terminal before its exec; it starts it with
 * posix_spawn() now, and the child's tcsetpgrp action
 * (posix_spawn_file_actions_addtcsetpgrp_np) takes it before main().  A child
 * that ran before the shell gave it the terminal would read it from the
 * background, and SIGTTIN would stop it.
 */
static int
as_fg_probe(void)
{
	pid_t	fg = tcgetpgrp(0), own = getpgrp();

	if (fg == own) {
		printf("musl_test (fg-probe): its terminal's foreground group its "
		       "own from its start\n");
		return 0;
	}
	printf("musl_test (fg-probe): WRONG -- its terminal's foreground group "
	       "%d at its start, NOT its own %d\n", (int)fg, (int)own);
	return 1;
}

/*
 * #1171: typed at ush (scripts/ush-x86_64.py), LEAVERS processes, one after
 * another, that each leave a child behind.  proc_server has an entry for each
 * process whose end nobody has taken, and refuses fork() to everybody once its
 * table is full.  An orphan's stayed for good: some 240 of these filled it, and
 * the shell had no next command.  EAGAIN is asked again, for those that are
 * ending as it comes.
 */
#define LEAVERS		1000

static pid_t
fork_again(void)
{
	struct mt_window	w;
	pid_t			p;

	mt_window_start(&w, 10);
	while ((p = fork()) < 0 && errno == EAGAIN &&
	       !mt_window_spent(&w, WAIT_MS))
		mt_window_pause(&w);
	return p;
}

static int
as_leaver(void)
{
	int	left, st = 0;
	pid_t	p = 0;

	for (left = 0; left < LEAVERS; left++) {
		p = fork_again();
		if (p == 0)
			_exit(fork_again() < 0);
		if (p < 0 || waitpid(p, &st, 0) != p || st != 0)
			break;
	}
	if (left == LEAVERS) {
		printf("musl_test (leave-children): %d processes left a child "
		       "each, and fork() answers\n", left);
		return 0;
	}
	printf("musl_test (leave-children): WRONG -- %d processes of %d left a "
	       "child each, and then %s\n", left, LEAVERS,
	       p < 0 || (WIFEXITED(st) && WEXITSTATUS(st) == 1) ?
	       "fork() was refused" : "a wait failed");
	return 1;
}

static void
arm_pipe_exec(void)
{
	char	*argv[3], *envp[1];
	pid_t	pid[2];
	int	fds[2], status[2], killed, others, i, ws, rs;

	if (!program_is_there(45, "/musl_test"))	/* #1087 */
		return;
	if (pipe(fds) != 0) {
		verdict(45, 0, "pipe failed, errno %d", errno);
		return;
	}
	envp[0] = NULL;
	for (i = 0; i < 2; i++) {
		pid[i] = fork();
		if (pid[i] < 0) {
			int	e = errno;	/* the fork's, before the cleanup */

			while (--i >= 0) {
				(void)kill(pid[i], SIGKILL);
				(void)waitpid(pid[i], NULL, 0);
			}
			(void)close(fds[0]);
			(void)close(fds[1]);
			fork_refused(45, e);
			return;
		}
		if (pid[i] == 0) {
			argv[0] = (char *)"/musl_test";
			argv[1] = (char *)(i == 0 ? "pipe-out" : "pipe-in");
			argv[2] = NULL;
			if (dup2(fds[i == 0 ? 1 : 0], i == 0 ? 1 : 0) < 0)
				_exit(126);
			(void)close(fds[0]);
			(void)close(fds[1]);
			(void)execve(argv[0], argv, envp);
			_exit(127);
		}
	}
	(void)close(fds[0]);
	(void)close(fds[1]);
	killed = watch_children(pid, 2, 60, status, &others);
	ws = WIFEXITED(status[0]) ? WEXITSTATUS(status[0]) : -1;
	rs = WIFEXITED(status[1]) ? WEXITSTATUS(status[1]) : -1;
	verdict(45, killed == 0 && others == 0 && ws == 0 && rs == 0,
		"a writer exec'd with the pipe on its stdout ended %d, and a "
		"reader exec'd with it on its stdin ended %d (%s); %d of 2 still "
		"there after 60 s, %d other children collected", ws, rs,
		rs == 0 ? "every byte, then end of file"
		: rs == 2 ? "a WRONG byte" : rs == 3 ? "a WRONG count"
		: rs == 1 ? "a read FAILED" : rs == 126 ? "dup2 FAILED"
		: rs == 127 ? "the exec FAILED" : "no answer", killed, others);
}

/*
 * ── [34] A pipe from one process to another, in a stream (#904) ──────────
 *
 * One child writes 256 KiB in writes of 1000 bytes, which fit the ring's
 * edges nowhere in particular, and another reads them in reads of 777 and
 * checks every byte: four times the ring, so each side waits for the other
 * again and again, and a read takes the rest of one write and the start of
 * the next.
 */
#define PS_BYTES	(256 * 1024)

static unsigned char
pipe_stream_byte(long i)
{
	return (unsigned char)((i * 7) ^ (i >> 9));
}

static int
pipe_stream_writer(int fd)
{
	unsigned char	chunk[1000];
	long		i = 0;
	int		k;

	while (i < PS_BYTES) {
		int	n = PS_BYTES - i < (long)sizeof chunk
			    ? (int)(PS_BYTES - i) : (int)sizeof chunk;

		for (k = 0; k < n; k++)
			chunk[k] = pipe_stream_byte(i + k);
		if (write(fd, chunk, (size_t)n) != n)
			return 1;
		i += n;
	}
	return 0;
}

static int
pipe_stream_reader(int fd)
{
	unsigned char	chunk[777];
	long		i = 0;
	int		k;

	while (i < PS_BYTES) {
		ssize_t	got = read(fd, chunk, sizeof chunk);

		if (got <= 0)
			return 2;
		for (k = 0; k < got; k++)
			if (chunk[k] != pipe_stream_byte(i + k))
				return 1;
		i += got;
	}
	return 0;
}

static void
arm_pipe_stream(void)
{
	pid_t	pid[2];
	int	status[2], fds[2], killed, others, rs, ws, e = 0;

	if (pipe(fds) != 0) {
		verdict(34, 0, "pipe failed, errno %d", errno);
		return;
	}
	pid[0] = fork();
	e = errno;	/* read only if a fork answered -1 */
	if (pid[0] == 0)
		_exit(pipe_stream_reader(fds[0]));
	pid[1] = pid[0] < 0 ? -1 : fork();
	if (pid[1] < 0 && pid[0] >= 0)
		e = errno;
	if (pid[1] == 0)
		_exit(pipe_stream_writer(fds[1]));
	(void)close(fds[0]);
	(void)close(fds[1]);
	if (pid[0] < 0 || pid[1] < 0) {
		if (pid[0] > 0) {
			(void)kill(pid[0], SIGKILL);
			(void)waitpid(pid[0], NULL, 0);
		}
		fork_refused(34, e);
		return;
	}
	killed = watch_children(pid, 2, 60, status, &others);
	rs = WIFEXITED(status[0]) ? WEXITSTATUS(status[0]) : -1;
	ws = WIFEXITED(status[1]) ? WEXITSTATUS(status[1]) : -1;
	verdict(34, killed == 0 && others == 0 && rs == 0 && ws == 0,
		"%d bytes written in 1000s ended %d and read in 777s ended %d "
		"(%s); %d of 2 still there after 60 s, %d other children "
		"collected", PS_BYTES, ws, rs,
		rs == 0 ? "every byte as written" : rs == 1 ? "a byte WRONG"
		: rs == 2 ? "a read FAILED" : "no answer", killed, others);
}

/*
 * ── The wait (#934) ────────────────────────────────────────────────────────
 *
 * The arms below ask what waitpid(), wait4() and waitid() answer.  An arm
 * whose own waits block runs them in a child of its own, given a bound
 * (run_bounded()), so that a wait that never returns is a WRONG and not a
 * boot with no verdict; that child prints what it read, and answers in its
 * status, a bit for each thing it found wrong.
 */

static void
nap_ms(long ms)
{
	struct timespec	ts = { ms / 1000, (ms % 1000) * 1000 * 1000 };

	(void)nanosleep(&ts, NULL);
}

/*
 * #1166: a child of an arm goes on when its parent has looked, and not after
 * a time.  The parent writes a byte, and the child naps until it reads it.
 * [37]'s and [46]'s children stopped themselves again 200 ms after they were
 * continued: a stop takes the place of a continue that nobody has waited for
 * yet, as it does on Linux, so a parent that was not back by then waited for
 * that continue for good.  [35]'s and [48]'s were to be found running, and
 * had a time to be.  At one processor a parent has no time of its own: the
 * others' turns come first, and the host's.
 *
 * A child that is never told gives up after UNTOLD_MS of naps, so that an arm
 * whose parent is held by the defect it asks about ends, and says so.
 * `fd' is the read end of a pipe made with O_NONBLOCK.
 */
#define UNTOLD_MS	10000	/* the naps of a child that is never told */
#define UNTOLD		9	/* and what it ends with */

static int
told(int fd)
{
	struct mt_window w;
	char		b;

	mt_window_start(&w, 10);
	while (read(fd, &b, 1) != 1) {
		if (mt_window_spent(&w, UNTOLD_MS))
			return 0;
		mt_window_pause(&w);
	}
	return 1;
}

static void
tell(int fd)
{
	(void)write(fd, "x", 1);
}

/* A child that waits to be killed, in short naps, and exits UNTOLD if nothing
 * has ended it in as many of them, so that an arm whose kill went nowhere
 * still ends well within its bound. */
static void wait_to_be_killed(void) __attribute__((noreturn));
static void
wait_to_be_killed(void)
{
	struct mt_window w;

	mt_window_start(&w, 100);
	while (!mt_window_spent(&w, UNTOLD_MS))
		mt_window_pause(&w);
	_exit(UNTOLD);
}

/*
 * Runs `fn' in a child and gives it `secs': its exit status, -1 if it was
 * still there and was killed or did not exit, -2 if no child could be made.
 * The watch is waitpid() with WNOHANG and a pid, which [35] asks first.
 */
static int
run_bounded(int (*fn)(void), int secs)
{
	pid_t	pid, got;
	int	st = 0;
	struct mt_window w;

	pid = fork();
	if (pid < 0)
		return errno == ENOSYS ? RB_NO_SERVER : RB_REFUSED;
	if (pid == 0)
		_exit(fn());
	/* #1009: secs by the clock, which the lines that print them say. */
	mt_window_start(&w, 10);
	while (!mt_window_over(&w, (long long)secs * 1000)) {
		got = waitpid(pid, &st, WNOHANG);
		if (got == pid)
			return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
		if (got < 0)
			return -1;
		mt_window_pause(&w);
	}
	(void)kill(pid, SIGKILL);
	(void)waitpid(pid, &st, 0);
	return -1;
}

/*
 * #1166: run_bounded() for an arm that waits for a child's stops, which says
 * where it was when a wait never ends.  The runner writes a digit with step()
 * as each of its waits answers, and its child a letter as it goes to do each
 * thing, each on a pipe of its own; both are in `did', the runner's first,
 * however the run ended.
 *
 * A pipe for each, because a child stopped in the middle of its write() has
 * the pipe's writers' lock until it is continued (posix_pipe.c), and it is
 * the runner that continues it.  With one pipe for both the runner waited for
 * that lock for good, once in the 2832 boots of a campaign (26/12), in the
 * step() after the wait that the line named.
 */
struct stop_story {
	const char	*wait[8];	/* what the runner waits for, in order */
	const char	*child[4];	/* what `a' to `d' say the child went to do */
};

static int	runner_steps[2] = { -1, -1 };
static int	child_steps[2] = { -1, -1 };

static void
step(char c)
{
	(void)write(c >= 'a' ? child_steps[1] : runner_steps[1], &c, 1);
}

/* What was written on `p' goes after the `n' characters of `did', and `p' is
 * closed.  Returns how many characters `did' has now. */
static size_t
steps_told(int p[2], char *did, size_t n, size_t size)
{
	ssize_t	r = read(p[0], did + n, size - 1 - n);

	if (r > 0)
		n += (size_t)r;
	did[n] = '\0';
	(void)close(p[0]);
	(void)close(p[1]);
	p[0] = p[1] = -1;
	return n;
}

static int
run_stepped(int (*fn)(void), int secs, char *did, size_t size)
{
	size_t	n;
	int	r;

	(void)pipe2(runner_steps, O_NONBLOCK);
	(void)pipe2(child_steps, O_NONBLOCK);
	r = run_bounded(fn, secs);
	n = steps_told(runner_steps, did, 0, size);
	(void)steps_told(child_steps, did, n, size);
	return r;
}

/* The wait the runner had not come back from. */
static const char *
story_wait(const struct stop_story *s, const char *did)
{
	unsigned	n = 0;

	for (; *did != '\0'; did++)
		if (*did >= '1' && *did <= '8')
			n++;
	return n < 8 && s->wait[n] != NULL ? s->wait[n] : "nothing more";
}

/* What its child had last gone to do. */
static const char *
story_child(const struct stop_story *s, const char *did)
{
	const char	*what = "begin";

	for (; *did != '\0'; did++)
		if (*did >= 'a' && *did <= 'd')
			what = s->child[*did - 'a'];
	return what;
}

/*
 * ── [35] WNOHANG with a pid (#934) ─────────────────────────────────────────
 *
 * It was not honoured: the call blocked until the child ended, which held
 * the watch of [33] and [34] on a child that never did.  A child that exits 7
 * once it is told must be answered 0 while it runs, at once, its status once
 * it has ended, and ECHILD after that.
 *
 * #1166: told once the first answer is in.  It exited 300 ms after it began:
 * over 936's widen, which holds its parent for 200 of them on the way out of
 * the fork, it had ended before it was first asked for (25/12).
 */
static void
arm_wait_nohang(void)
{
	struct timespec	t0, t1;
	struct mt_window w;
	pid_t		pid, first, got, after;
	int		p[2], st = 0, e_after;
	long		first_ms;

	if (pipe2(p, O_NONBLOCK) != 0) {
		verdict(35, 0, "pipe2() refused, errno %d", errno);
		return;
	}
	pid = fork();
	if (pid < 0) {
		int	e = errno;	/* the fork's, before the cleanup */

		(void)close(p[0]);
		(void)close(p[1]);
		fork_refused(35, e);
		return;
	}
	if (pid == 0) {
		(void)told(p[0]);
		_exit(7);
	}
	(void)clock_gettime(CLOCK_MONOTONIC, &t0);
	first = waitpid(pid, &st, WNOHANG);
	(void)clock_gettime(CLOCK_MONOTONIC, &t1);
	tell(p[1]);
	first_ms = (t1.tv_sec - t0.tv_sec) * 1000 +
		   (t1.tv_nsec - t0.tv_nsec) / 1000000;
	got = first;
	mt_window_start(&w, 10);		/* #1009: 10 s by the clock */
	while (got == 0 && !mt_window_over(&w, 10000)) {
		mt_window_pause(&w);
		got = waitpid(pid, &st, WNOHANG);
	}
	if (got == 0) {
		(void)kill(pid, SIGKILL);
		(void)waitpid(pid, NULL, 0);
	}
	after = waitpid(pid, NULL, WNOHANG);
	e_after = errno;
	(void)close(p[0]);
	(void)close(p[1]);
	verdict(35, first == 0 && got == pid && WIFEXITED(st) &&
		WEXITSTATUS(st) == 7 && after == -1 && e_after == ECHILD,
		"a running child's first WNOHANG answered %d in %ld ms, a later "
		"one %d with status %#x, and one after it had been reaped %d "
		"errno %d", (int)first, first_ms, (int)got, (unsigned)st,
		(int)after, e_after);
}

/*
 * ── [36] A wait for any child, for this group, and for another (#934) ─────
 *
 * Only waitpid(-1, WNOHANG) was served; without WNOHANG, and for a group,
 * the answer was EINVAL, so wait() was too.  Two children stay in this
 * group and end after 100 and 200 ms, and a third makes a group of its own
 * and ends after 300.  waitpid(-group) must give the third though the others
 * ended first, waitpid(0) and wait() the other two, and then ECHILD.
 */
#define WG_GROUP	1	/* waitpid(-group) gave another child */
#define WG_OURS		2	/* waitpid(0) and wait() did not give this group's two */
#define WG_ECHILD	4	/* with none left, the answer was not ECHILD */

static int
wait_groups_run(void)
{
	pid_t	a, b, c, gb, g1, g2, none, nohang;
	int	sb = 0, s1 = 0, s2 = 0, e_none, e_nohang, wrong = 0, ok1, ok2;

	a = fork();
	if (a == 0) {
		nap_ms(100);
		_exit(11);
	}
	c = fork();
	if (c == 0) {
		nap_ms(200);
		_exit(13);
	}
	b = fork();
	if (b == 0) {
		(void)setpgid(0, 0);
		nap_ms(300);
		_exit(12);
	}
	if (a < 0 || b < 0 || c < 0)
		return fork_refused_status();
	(void)setpgid(b, b);	/* as a shell does, beside the child's own */
	gb = waitpid(-b, &sb, 0);
	g1 = waitpid(0, &s1, 0);
	g2 = wait(&s2);
	none = wait(NULL);
	e_none = errno;
	nohang = waitpid(-1, NULL, WNOHANG);
	e_nohang = errno;
	if (gb != b || !WIFEXITED(sb) || WEXITSTATUS(sb) != 12)
		wrong |= WG_GROUP;
	ok1 = WIFEXITED(s1) && WEXITSTATUS(s1) == (g1 == a ? 11 : 13);
	ok2 = WIFEXITED(s2) && WEXITSTATUS(s2) == (g2 == a ? 11 : 13);
	if (!((g1 == a && g2 == c) || (g1 == c && g2 == a)) || !ok1 || !ok2)
		wrong |= WG_OURS;
	if (none != -1 || e_none != ECHILD || nohang != -1 ||
	    e_nohang != ECHILD)
		wrong |= WG_ECHILD;
	printf("musl_test (waits): waitpid(-%d) gave %d status %#x; "
	       "waitpid(0) %d status %#x and wait() %d status %#x, of %d and "
	       "%d; then wait() %d errno %d, and WNOHANG %d errno %d\n",
	       (int)b, (int)gb, (unsigned)sb, (int)g1, (unsigned)s1, (int)g2,
	       (unsigned)s2, (int)a, (int)c, (int)none, e_none, (int)nohang,
	       e_nohang);
	return wrong;
}

static void
arm_wait_groups(void)
{
	int	r = run_bounded(wait_groups_run, 30);

	if (bounded_fork_refused(36, r))
		return;
	verdict(36, r == 0, "waits for another group, for this group and for "
		"any child answered %d: %s, %s, %s", r,
		/* not judged here (#839) */
		r < 0 ? "they did not end in 30 s" : (r & WG_GROUP)
		? "the other group's wait gave another child"
		: "the other group's child came first",
		r < 0 ? "-" : (r & WG_OURS) ? "this group's two did NOT follow"
		: "this group's two followed",
		r < 0 ? "-" : (r & WG_ECHILD) ? "and then NOT ECHILD"
		: "and then ECHILD");
}

/*
 * ── [37] A stopped child and a continued one (#934) ──────────────────────
 *
 * WUNTRACED and WCONTINUED were ignored, SIGTSTP at SIG_DFL stopped nothing
 * in a program of musl, and killpg()'s stop was not marked, so the
 * kill(SIGCONT) a shell then sends did not resume it.  A child in a group of
 * its own stops itself with raise(SIGTSTP) and then with SIGSTOP, and is
 * stopped once more by killpg(), each waited for and each continued; each
 * stop must be reported once, with its signal, and each continue.
 *
 * #1166: the child stops itself again once it is told that its continue was
 * reported, and the line at the bound names the wait that did not end.
 */
#define WS_TSTP		1	/* SIGTSTP's stop not reported as SIGTSTP */
#define WS_ONCE		2	/* a stop reported a second time */
#define WS_CONT		4	/* a continue not reported */
#define WS_STOP		8	/* SIGSTOP's stop not reported as SIGSTOP */
#define WS_GROUP	16	/* killpg()'s stop not reported, or not continued */
#define WS_KILL		32	/* the end by SIGKILL not reported as one */
#define WS_PIPE		128	/* pipe2() refused; 64 and 68 are a fork's */

static const struct stop_story	ws_story = {
	{ "SIGTSTP's stop", "that stop again", "SIGTSTP's continue",
	  "SIGSTOP's stop", "SIGSTOP's continue", "killpg()'s stop",
	  "killpg()'s continue", "SIGKILL's end" },
	{ "raise SIGTSTP", "wait to be told", "stop itself",
	  "wait to be killed" },
};

static int
wait_stops_run(void)
{
	pid_t	c, r1, r2, r3, r4, r5, r6, r7, r8;
	int	s1 = 0, s2 = 0, s3 = 0, s4 = 0, s5 = 0, s6 = 0, s7 = 0;
	int	s8 = 0, p[2], wrong = 0;

	if (pipe2(p, O_NONBLOCK) != 0)
		return WS_PIPE;
	c = fork();
	if (c < 0)
		return fork_refused_status();
	if (c == 0) {
		(void)setpgid(0, 0);
		nap_ms(200);
		step('a');
		(void)raise(SIGTSTP);		/* stopped by its default action */
		step('b');
		if (!told(p[0]))
			_exit(UNTOLD);
		step('c');
		(void)kill(getpid(), SIGSTOP);
		step('d');
		wait_to_be_killed();
	}
	(void)setpgid(c, c);
	r1 = waitpid(c, &s1, WUNTRACED);	/* waited for before it came */
	step('1');
	r2 = waitpid(c, &s2, WUNTRACED | WNOHANG);
	step('2');
	(void)kill(c, SIGCONT);
	r3 = waitpid(c, &s3, WCONTINUED);
	step('3');
	tell(p[1]);				/* #1166: it may stop again */
	r4 = waitpid(c, &s4, WUNTRACED);	/* its own SIGSTOP */
	step('4');
	(void)kill(c, SIGCONT);
	r5 = waitpid(c, &s5, WCONTINUED);
	step('5');
	(void)killpg(c, SIGSTOP);
	r6 = waitpid(c, &s6, WUNTRACED);
	step('6');
	(void)kill(c, SIGCONT);			/* resumes what killpg() stopped */
	r7 = waitpid(c, &s7, WCONTINUED);
	step('7');
	(void)kill(c, SIGKILL);
	r8 = waitpid(c, &s8, 0);
	step('8');
	if (r1 != c || !WIFSTOPPED(s1) || WSTOPSIG(s1) != SIGTSTP)
		wrong |= WS_TSTP;
	if (r2 != 0)
		wrong |= WS_ONCE;
	if (r3 != c || !WIFCONTINUED(s3) || r5 != c || !WIFCONTINUED(s5))
		wrong |= WS_CONT;
	if (r4 != c || !WIFSTOPPED(s4) || WSTOPSIG(s4) != SIGSTOP)
		wrong |= WS_STOP;
	if (r6 != c || !WIFSTOPPED(s6) || r7 != c || !WIFCONTINUED(s7))
		wrong |= WS_GROUP;
	if (r8 != c || !WIFSIGNALED(s8) || WTERMSIG(s8) != SIGKILL)
		wrong |= WS_KILL;
	printf("musl_test (stops): raise(SIGTSTP) %d %#x, again %d, continued "
	       "%d %#x, SIGSTOP %d %#x, continued %d %#x, killpg() %d %#x, "
	       "continued %d %#x, SIGKILL %d %#x\n", (int)r1, (unsigned)s1,
	       (int)r2, (int)r3, (unsigned)s3, (int)r4, (unsigned)s4, (int)r5,
	       (unsigned)s5, (int)r6, (unsigned)s6, (int)r7, (unsigned)s7,
	       (int)r8, (unsigned)s8);
	return wrong;
}

static void
arm_wait_stops(void)
{
	char	did[32];
	int	r = run_stepped(wait_stops_run, 60, did, sizeof did);

	if (bounded_fork_refused(37, r))
		return;
	if (r < 0) {
		verdict(37, 0, "a child stopped by SIGTSTP, by SIGSTOP and by "
			"killpg(): the wait for %s did not end in 60 s, and the "
			"child had last gone to %s", story_wait(&ws_story, did),
			story_child(&ws_story, did));
		return;
	}
	verdict(37, r == 0, "a child stopped by SIGTSTP, by SIGSTOP and by "
		"killpg(), each continued, then killed, answered %d%s%s%s%s%s%s",
		/* not judged here (#839) */
		r, (r & WS_PIPE) ? "; pipe2() refused" : "",
		(r & WS_TSTP) ? "; SIGTSTP's stop NOT reported as one"
		: "", (r & WS_ONCE) ? "; a stop reported TWICE" : "",
		(r & WS_CONT) ? "; a continue NOT reported" : "",
		(r & WS_STOP) ? "; SIGSTOP's stop NOT reported" : "",
		(r & (WS_GROUP | WS_KILL))
		? "; killpg()'s stop or the kill NOT reported" : "");
}

/*
 * ── [38] wait4()'s rusage (#934) ──────────────────────────────────────────
 *
 * It was left as the caller had it, and what proc_server read of a task's
 * time counted only its threads that had ended.  A child spins and exits, and
 * wait4() must give it some of that time.
 *
 * #1025: spun until it has been ON THE PROCESSOR 500 ms, by its own reading of
 * the clock, and asked for half of that.  It spun 500 ms of the wall, and the
 * test asked for 50 ms "on a busy boot": at one processor under TCG, in entry
 * 55, the child stood still up to 2.8 s of its 500 on #1025's union -- each
 * time beside act_test's [48], threads that hand the processor to one another
 * with thread_switch() and a hint, or near [25]'s spinner, where on the epic
 * it always fell inside act_test's sleepy [43] -- and wait4() gave it 40 ms
 * once.  The test asked how much of the wall the child had, which is not what
 * wait4() answers.  A gap of more than RU_GAP_US between two readings of the
 * clock was time off the processor: a reading comes every 20 us under KVM and
 * every 0.3 ms under TCG.  There is no clock of a process's CPU time to ask
 * instead: clock_gettime() reads the realtime and the monotonic clocks alone.
 */
#define RU_RUN_US	500000LL	/* on the processor, by its own clock */
#define RU_GAP_US	2000LL		/* a longer gap was time off it */
#define RU_WALL_US	20000000LL	/* within this much of the wall */
#define RU_NOT_ON	2		/* the child's answer: not on it so long */

static long long
ru_us(const struct timespec *a, const struct timespec *b)
{
	return (long long)(b->tv_sec - a->tv_sec) * 1000000LL +
	       (long long)(b->tv_nsec - a->tv_nsec) / 1000LL;
}

static volatile unsigned long	ru_spun;	/* what a spinning child counts */

/*
 * [38]'s and [49]'s child: spins until it has been on the processor for
 * RU_RUN_US by its own reading of the clock, or RU_WALL_US of the wall have
 * gone.  Returns how long it was on it, and gives the wall's time in `*wall'.
 */
static long long
ru_spin(long long *wall)
{
	struct timespec	t0, pv, t;
	long long	on = 0, gap;
	int		i;

	(void)clock_gettime(CLOCK_MONOTONIC, &t0);
	pv = t0;
	do {
		for (i = 0; i < 100000; i++)
			ru_spun++;
		(void)clock_gettime(CLOCK_MONOTONIC, &t);
		gap = ru_us(&pv, &t);
		if (gap <= RU_GAP_US)
			on += gap;
		pv = t;
		*wall = ru_us(&t0, &t);
	} while (on < RU_RUN_US && *wall < RU_WALL_US);
	return on;
}

static int
wait_rusage_run(void)
{
	struct rusage	ru;
	pid_t		c, r;
	int		st = 0;
	long		user_ms, sys_ms;

	memset(&ru, 0, sizeof ru);
	c = fork();
	if (c < 0)
		return fork_refused_status();
	if (c == 0) {
		long long	wall, on = ru_spin(&wall);

		printf("musl_test (rusage): the child was on the processor %lld "
		       "ms by its own clock, in %lld ms of the wall\n",
		       on / 1000, wall / 1000);
		(void)fflush(stdout);	/* _exit() flushes nothing */
		_exit(on < RU_RUN_US ? RU_NOT_ON : 0);
	}
	r = wait4(c, &st, 0, &ru);
	user_ms = ru.ru_utime.tv_sec * 1000 + ru.ru_utime.tv_usec / 1000;
	sys_ms = ru.ru_stime.tv_sec * 1000 + ru.ru_stime.tv_usec / 1000;
	printf("musl_test (rusage): a child that spun on the processor for 500 "
	       "ms ended %d status %#x, and wait4() gave %ld ms of user time and "
	       "%ld ms of system time\n", (int)r, (unsigned)st, user_ms, sys_ms);
	if (r == c && WIFEXITED(st) && WEXITSTATUS(st) == RU_NOT_ON)
		return RU_NOT_ON;
	return r == c && WIFEXITED(st) && WEXITSTATUS(st) == 0 &&
	       user_ms + sys_ms >= RU_RUN_US / 2000 &&
	       user_ms + sys_ms < 60000 ? 0 : 1;
}

static void
arm_wait_rusage(void)
{
	int	r = run_bounded(wait_rusage_run, 30);

	if (bounded_fork_refused(38, r))
		return;
	if (r == RU_NOT_ON) {
		not_asked(38, "the child was not on the processor 500 ms in 20 s "
			  "of the wall");
		return;
	}
	verdict(38, r == 0, "wait4() of a child that spun on the processor for "
		"500 ms answered %d: %s", r,
		/* not judged here (#839) */
		r < 0 ? "it did not end in 30 s" : r == 0
		? "its time was there, half of it at least"
		: "its time was NOT there");
}

/*
 * ── [39] waitid() (#934) ──────────────────────────────────────────────────
 *
 * It answered ENOSYS.  A child that exits 3 is reported with WNOWAIT and is
 * there to report again, then gone; a running child gives WNOHANG 0 and a
 * si_pid of 0; and a child in a group of its own is reported stopped by
 * P_PGID, continued, and killed, each in siginfo_t.
 */
#define WI_NOWAIT	1	/* the exit not reported twice with WNOWAIT first */
#define WI_ECHILD	2	/* the reaped child not answered ECHILD */
#define WI_NOHANG	4	/* WNOHANG with a running child not 0 and si_pid 0 */
#define WI_STOP		8	/* P_PGID's stop not CLD_STOPPED and SIGSTOP */
#define WI_CONT		16	/* the continue not CLD_CONTINUED */
#define WI_KILLED	32	/* the end not CLD_KILLED and SIGKILL */

static int
wait_waitid_run(void)
{
	siginfo_t	i1, i2, i3, i4, i5, i6, i7;
	pid_t		c1, c2;
	int		r1, r2, r3, r4, r5, r6, r7, e3, wrong = 0;

	memset(&i1, 0, sizeof i1);
	memset(&i2, 0, sizeof i2);
	memset(&i3, 0, sizeof i3);
	memset(&i5, 0, sizeof i5);
	memset(&i6, 0, sizeof i6);
	memset(&i7, 0, sizeof i7);
	c1 = fork();
	if (c1 < 0)
		return fork_refused_status();
	if (c1 == 0) {
		nap_ms(100);
		_exit(3);
	}
	r1 = waitid(P_PID, (id_t)c1, &i1, WEXITED | WNOWAIT);
	r2 = waitid(P_PID, (id_t)c1, &i2, WEXITED);
	r3 = waitid(P_PID, (id_t)c1, &i3, WEXITED | WNOHANG);
	e3 = errno;
	c2 = fork();
	if (c2 < 0)
		return fork_refused_status();
	if (c2 == 0) {
		(void)setpgid(0, 0);
		for (;;)
			nap_ms(100);
	}
	(void)setpgid(c2, c2);
	memset(&i4, 0xff, sizeof i4);		/* so that a 0 is seen written */
	r4 = waitid(P_ALL, 0, &i4, WEXITED | WNOHANG);
	(void)kill(c2, SIGSTOP);
	r5 = waitid(P_PGID, (id_t)c2, &i5, WSTOPPED);
	(void)kill(c2, SIGCONT);
	r6 = waitid(P_PID, (id_t)c2, &i6, WCONTINUED);
	(void)kill(c2, SIGKILL);
	r7 = waitid(P_PID, (id_t)c2, &i7, WEXITED);
	if (r1 != 0 || i1.si_pid != c1 || i1.si_signo != SIGCHLD ||
	    i1.si_code != CLD_EXITED || i1.si_status != 3 || r2 != 0 ||
	    i2.si_pid != c1 || i2.si_code != CLD_EXITED || i2.si_status != 3)
		wrong |= WI_NOWAIT;
	if (r3 != -1 || e3 != ECHILD)
		wrong |= WI_ECHILD;
	if (r4 != 0 || i4.si_pid != 0)
		wrong |= WI_NOHANG;
	if (r5 != 0 || i5.si_pid != c2 || i5.si_code != CLD_STOPPED ||
	    i5.si_status != SIGSTOP)
		wrong |= WI_STOP;
	if (r6 != 0 || i6.si_pid != c2 || i6.si_code != CLD_CONTINUED ||
	    i6.si_status != SIGCONT)
		wrong |= WI_CONT;
	if (r7 != 0 || i7.si_pid != c2 || i7.si_code != CLD_KILLED ||
	    i7.si_status != SIGKILL)
		wrong |= WI_KILLED;
	printf("musl_test (waitid): WNOWAIT %d pid %d code %d status %d, again "
	       "%d pid %d code %d status %d, then %d errno %d; WNOHANG %d pid "
	       "%d; stopped %d code %d status %d; continued %d code %d status "
	       "%d; killed %d code %d status %d\n", r1, (int)i1.si_pid,
	       i1.si_code, i1.si_status, r2, (int)i2.si_pid, i2.si_code,
	       i2.si_status, r3, e3, r4, (int)i4.si_pid, r5, i5.si_code,
	       i5.si_status, r6, i6.si_code, i6.si_status, r7, i7.si_code,
	       i7.si_status);
	return wrong;
}

static void
arm_waitid(void)
{
	int	r = run_bounded(wait_waitid_run, 30);

	if (bounded_fork_refused(39, r))
		return;
	verdict(39, r == 0, "waitid() of an exit with WNOWAIT, a running child "
		"with WNOHANG, and a stop, a continue and a kill answered %d%s",
		r, r < 0 ? ": it did not end in 30 s" : r > 0
		? ": see the line above" : "");
}

/*
 * ── [40] A waiter that goes away leaves the child (#934) ─────────────────
 *
 * proc_server reaped a child the moment it sent the report, even to a port
 * nobody received on any more.  This program's thread waits for a child,
 * and the program then execs itself: the thread is gone with the old image,
 * and the new one, the same process, must find the child's exit.
 *
 * #1036: the child ends when the new image says it is running, on a byte
 * written to a pipe it inherited across the exec, and not 3 s after it
 * began.  At one processor under KVM on GitHub's runners an exec took longer
 * than the 3 s, the old image's thread took the child's report before it was
 * gone, and the arm said WRONG of a tree that did nothing wrong.
 * run_bounded()'s 30 s bound the whole.
 *
 * #1123: this program has the pipe's one write end, and the exec is to bring it
 * across.  So a child whose pipe closed with no byte on it, WGONE_UNTOLD, and a
 * new image whose write is refused, are both a write end that the exec lost,
 * and WRONG: the arm said NOT ASKED of them, as if the child had been early.
 *
 * #1051: the old image's wait stood after the hand-off, until its task
 * died, and a report sent to it in that time went with the task, the child
 * reaped: the new image's wait waited the 30 s out.  proc_server lets the
 * old image's waits go at the hand-off, and the exec stops the old image's
 * other threads before it.  The waiting thread asks again when its wait is
 * let go, as a program that retries on EINTR does, so that a thread still
 * running after the hand-off would wait again with the old image's port,
 * and the arm asks the stop as well.
 */
#define WGONE_TOLD	9	/* the new image's byte came: the child ends */
#define WGONE_UNTOLD	10	/* its pipe closed with no byte on it */

static pid_t	wgone_child;

static void *
wgone_waiter(void *arg)
{
	int	st;

	(void)arg;
	while (waitpid(wgone_child, &st, 0) < 0 && errno == EINTR)
		;				/* gone with the exec */
	return NULL;
}

static int
wait_gone_run(void)
{
	pthread_t	t;
	char		arg[16], wfd[16];
	char		*argv[5];
	char		*envp[1];
	int		p[2];
	char		c;

	if (pipe(p) != 0)
		return 67;
	wgone_child = fork();
	if (wgone_child < 0)
		return fork_refused_status();
	if (wgone_child == 0) {
		(void)close(p[1]);
		_exit(read(p[0], &c, 1) == 1 ? WGONE_TOLD : WGONE_UNTOLD);
	}
	(void)close(p[0]);
	if (pthread_create(&t, NULL, wgone_waiter, NULL) != 0)
		return 65;
	nap_ms(100);				/* the thread is waiting */
	snprintf(arg, sizeof arg, "%d", (int)wgone_child);
	snprintf(wfd, sizeof wfd, "%d", p[1]);	/* crosses the exec */
	argv[0] = (char *)"/musl_test";
	argv[1] = (char *)"waitgone";
	argv[2] = arg;
	argv[3] = wfd;
	argv[4] = NULL;
	envp[0] = NULL;
	(void)execve(argv[0], argv, envp);
	return 66;
}

/* The new image: tells the child to end, then waits for it.  0 found, 1 not
 * found, 2 the pipe's write end did not come across the exec. */
static int
as_waitgone_child(const char *arg, const char *wfd)
{
	pid_t	pid = (pid_t)atoi(arg), got;
	int	st = 0, w = atoi(wfd), told;

	told = write(w, "x", 1) == 1;
	(void)close(w);
	got = waitpid(pid, &st, 0);
	printf("musl_test (waiter gone): after the exec the child was %s, and "
	       "waitpid(%d) gave %d status %#x\n",
	       /* not judged here (#839) */
	       told ? "told to end"
	       : "NOT told, the write on its pipe refused",
	       (int)pid, (int)got, (unsigned)st);
	if (!told || (got == pid && WIFEXITED(st) &&
		      WEXITSTATUS(st) == WGONE_UNTOLD))
		return 2;
	return got == pid && WIFEXITED(st) &&
	       WEXITSTATUS(st) == WGONE_TOLD ? 0 : 1;
}

static void
arm_wait_gone(void)
{
	int	r;

	if (!program_is_there(40, "/musl_test"))
		return;
	r = run_bounded(wait_gone_run, 30);
	if (bounded_fork_refused(40, r))
		return;
	verdict(40, r == 0, "a waiting thread gone with an exec, and the new "
		"image's wait answered %d: %s", r,
		/* not judged here (#839) */
		r == 0 ? "it found the child's exit"
		: r == 1 ? "it did NOT find the child's exit"
		: r == 2 ? "the pipe's write end did not cross the exec (#1123)"
		: r == 65 ? "no thread could be made"
		: r == 66 ? "the exec failed"
		: r == 67 ? "no pipe could be made" : "it did not end in 30 s");
}

/*
 * ── [41] An exit with 130 and a death by SIGINT (#934) ───────────────────
 *
 * Both were recorded as 128 + 2, and both came back as a death by SIGINT.
 */
static int
wait_codes_run(void)
{
	pid_t	a, b, ga, gb;
	int	sa = 0, sb = 0;

	a = fork();
	if (a == 0)
		_exit(130);
	b = fork();
	if (b == 0) {
		(void)raise(SIGINT);
		nap_ms(1000);
		_exit(99);
	}
	if (a < 0 || b < 0)
		return fork_refused_status();
	ga = waitpid(a, &sa, 0);
	gb = waitpid(b, &sb, 0);
	printf("musl_test (codes): exit(130) %d status %#x, raise(SIGINT) %d "
	       "status %#x\n", (int)ga, (unsigned)sa, (int)gb, (unsigned)sb);
	return (ga == a && WIFEXITED(sa) && WEXITSTATUS(sa) == 130 ? 0 : 1) |
	       (gb == b && WIFSIGNALED(sb) && WTERMSIG(sb) == SIGINT ? 0 : 2);
}

static void
arm_wait_codes(void)
{
	int	r = run_bounded(wait_codes_run, 30);

	if (bounded_fork_refused(41, r))
		return;
	verdict(41, r == 0, "an exit with 130 and a death by SIGINT answered "
		"%d: %s, %s", r,
		/* not judged here (#839) */
		r < 0 ? "they did not end in 30 s" : (r & 1)
		? "the exit NOT read as an exit with 130"
		: "the exit read as an exit with 130",
		r < 0 ? "-" : (r & 2) ? "the death NOT read as SIGINT's"
		: "the death read as SIGINT's");
}

/*
 * ── [46] SIGTTIN and SIGTTOU at SIG_DFL (#934) ───────────────────────────
 *
 * The signal thread dropped both: libposix-uros's table of default actions
 * had no entry for either, so a background group that read the terminal, or
 * wrote it under TOSTOP, went on.  A child in a group of its own raises
 * SIGTTIN and then SIGTTOU; each must stop it and be reported under
 * WUNTRACED with its signal, and each continue under WCONTINUED.
 *
 * #1166: SIGTTOU once it is told that the first continue was reported, as in
 * [37].
 */
#define WT_TTIN		1	/* SIGTTIN's stop not reported as SIGTTIN */
#define WT_TTOU		2	/* SIGTTOU's stop not reported as SIGTTOU */
#define WT_CONT		4	/* a continue not reported */
#define WT_KILL		8	/* the end by SIGKILL not reported as one */
#define WT_PIPE		128	/* pipe2() refused; 64 and 68 are a fork's */

static const struct stop_story	wt_story = {
	{ "SIGTTIN's stop", "SIGTTIN's continue", "SIGTTOU's stop",
	  "SIGTTOU's continue", "SIGKILL's end" },
	{ "raise SIGTTIN", "wait to be told", "raise SIGTTOU",
	  "wait to be killed" },
};

static int
wait_tty_stops_run(void)
{
	pid_t	c, r1, r2, r3, r4, r5;
	int	s1 = 0, s2 = 0, s3 = 0, s4 = 0, s5 = 0, p[2], wrong = 0;

	if (pipe2(p, O_NONBLOCK) != 0)
		return WT_PIPE;
	c = fork();
	if (c < 0)
		return fork_refused_status();
	if (c == 0) {
		(void)setpgid(0, 0);
		nap_ms(200);
		step('a');
		(void)raise(SIGTTIN);		/* stopped by its default action */
		step('b');
		if (!told(p[0]))
			_exit(UNTOLD);
		step('c');
		(void)raise(SIGTTOU);
		step('d');
		wait_to_be_killed();
	}
	(void)setpgid(c, c);
	r1 = waitpid(c, &s1, WUNTRACED);
	step('1');
	(void)kill(c, SIGCONT);
	r2 = waitpid(c, &s2, WCONTINUED);
	step('2');
	tell(p[1]);				/* #1166: it may stop again */
	r3 = waitpid(c, &s3, WUNTRACED);
	step('3');
	(void)kill(c, SIGCONT);
	r4 = waitpid(c, &s4, WCONTINUED);
	step('4');
	(void)kill(c, SIGKILL);
	r5 = waitpid(c, &s5, 0);
	step('5');
	if (r1 != c || !WIFSTOPPED(s1) || WSTOPSIG(s1) != SIGTTIN)
		wrong |= WT_TTIN;
	if (r3 != c || !WIFSTOPPED(s3) || WSTOPSIG(s3) != SIGTTOU)
		wrong |= WT_TTOU;
	if (r2 != c || !WIFCONTINUED(s2) || r4 != c || !WIFCONTINUED(s4))
		wrong |= WT_CONT;
	if (r5 != c || !WIFSIGNALED(s5) || WTERMSIG(s5) != SIGKILL)
		wrong |= WT_KILL;
	printf("musl_test (tty stops): raise(SIGTTIN) %d %#x, continued %d %#x, "
	       "raise(SIGTTOU) %d %#x, continued %d %#x, SIGKILL %d %#x\n",
	       (int)r1, (unsigned)s1, (int)r2, (unsigned)s2, (int)r3,
	       (unsigned)s3, (int)r4, (unsigned)s4, (int)r5, (unsigned)s5);
	return wrong;
}

static void
arm_wait_tty_stops(void)
{
	char	did[32];
	int	r = run_stepped(wait_tty_stops_run, 60, did, sizeof did);

	if (bounded_fork_refused(46, r))
		return;
	if (r < 0) {
		verdict(46, 0, "a child stopped by SIGTTIN and by SIGTTOU: the "
			"wait for %s did not end in 60 s, and the child had last "
			"gone to %s", story_wait(&wt_story, did),
			story_child(&wt_story, did));
		return;
	}
	verdict(46, r == 0, "a child stopped by SIGTTIN and by SIGTTOU, each "
		"continued, then killed, answered %d%s%s%s%s%s", r,
		/* not judged here (#839) */
		(r & WT_PIPE) ? "; pipe2() refused" : "",
		(r & WT_TTIN) ? "; SIGTTIN's stop NOT reported as one" : "",
		(r & WT_TTOU) ? "; SIGTTOU's stop NOT reported as one" : "",
		(r & WT_CONT) ? "; a continue NOT reported" : "",
		(r & WT_KILL) ? "; the kill NOT reported as SIGKILL's" : "");
}

/*
 * ── [47] kill() of a group of three, and kill(0) (#934) ──────────────────
 *
 * kill(-group, sig) and kill(0, sig) went to proc_kill() as a pid, which none
 * is; [37] asks killpg(), musl's kill(-group), of a group with one process in
 * it.  Here three children make a group and a fourth stays out of it:
 * kill(-group, SIGTERM) must end the three and not the fourth, which is
 * asked how it ended: an exit 9 is its own 10 s run out, no kill.  A process
 * takes its signals itself, some time after proc_server has them (#1172), so
 * that the fourth is there still, once the three have ended, says nothing: it
 * is sent a SIGURG, which it takes after a SIGTERM, whose number is the lower,
 * and says on a pipe that it has.  Then a
 * child leads a group of its own with SIGTERM ignored and makes two more in
 * it, which put SIGTERM back to SIG_DFL: its kill(0, SIGTERM) must end the
 * two and not itself.
 */
#define WK_GROUP	1	/* kill(-group) did not end the three by SIGTERM */
#define WK_OUT		2	/* a signal ended the child outside the group */
#define WK_ZERO		4	/* kill(0) did not end the two by SIGTERM */
#define WK_SELF		8	/* kill(0)'s caller did not come back from it */
#define WK_LOST		16	/* the child outside: its wait did not say how */
#define WK_SETUP	32	/* kill(0)'s group not made: a pipe or fork refused */

static int	wk_fds[2];	/* the fourth child's word */

static void
wk_is_there(int sig)
{
	(void)sig;
	(void)write(wk_fds[1], "x", 1);
}

/* [47]'s second group, led by the caller of kill(0): 0 if its two ended by
 * SIGTERM and it did not, 2 if its pipe or a fork was refused. */
static int
kill_zero_leader(void)
{
	pid_t	q[2], got;
	int	fds[2], st, i, ended = 0, rc;
	char	b;

	(void)setpgid(0, 0);
	(void)signal(SIGTERM, SIG_IGN);
	if (pipe(fds) != 0)
		return 2;
	for (i = 0; i < 2; i++) {
		q[i] = fork();
		if (q[i] < 0)
			return 2;
		if (q[i] == 0) {
			(void)signal(SIGTERM, SIG_DFL);
			(void)write(fds[1], "x", 1);	/* SIG_DFL now: kill me */
			wait_to_be_killed();
		}
	}
	(void)close(fds[1]);
	for (i = 0; i < 2; i++)
		if (read(fds[0], &b, 1) != 1)
			break;
	rc = kill(0, SIGTERM);
	for (i = 0; i < 2; i++) {
		st = 0;
		got = waitpid(q[i], &st, 0);
		if (got == q[i] && WIFSIGNALED(st) && WTERMSIG(st) == SIGTERM)
			ended++;
	}
	printf("musl_test (kill(0)): kill(0, SIGTERM) answered %d, and %d of the "
	       "2 in its group ended by it\n", rc, ended);
	return rc == 0 && ended == 2 ? 0 : 1;
}

static int
kill_groups_run(void)
{
	pid_t	c[3], out, z, got, alive;
	int	st, i, ended = 0, rk, ost = 0, zst = 0, wrong = 0;
	char	b;

	for (i = 0; i < 3; i++) {
		c[i] = fork();
		if (c[i] < 0)
			return fork_refused_status();
		if (c[i] == 0) {
			(void)setpgid(0, i == 0 ? 0 : c[0]);
			wait_to_be_killed();
		}
		(void)setpgid(c[i], c[0]);	/* as a shell does */
	}
	if (pipe(wk_fds) != 0)
		return WK_LOST;
	out = fork();
	if (out < 0)
		return fork_refused_status();
	if (out == 0) {
		(void)close(wk_fds[0]);
		(void)signal(SIGURG, wk_is_there);
		(void)write(wk_fds[1], "x", 1);		/* it can be asked now */
		wait_to_be_killed();
	}
	(void)close(wk_fds[1]);
	(void)read(wk_fds[0], &b, 1);
	rk = kill(-c[0], SIGTERM);
	for (i = 0; i < 3; i++) {
		st = 0;
		got = waitpid(c[i], &st, 0);
		if (got == c[i] && WIFSIGNALED(st) && WTERMSIG(st) == SIGTERM)
			ended++;
	}
	if (rk != 0 || ended != 3)
		wrong |= WK_GROUP;
	/* 0: still there, by its own word.  When the group's kill went nowhere,
	 * the waits for the three outlast its 10 s too, and it is gone with its
	 * exit 9.  The pipe ends with it. */
	(void)kill(out, SIGURG);
	alive = read(wk_fds[0], &b, 1) == 1 ? 0 : waitpid(out, &ost, 0);
	(void)close(wk_fds[0]);
	if (alive == out && WIFSIGNALED(ost))
		wrong |= WK_OUT;
	else if (alive != 0 &&
	    !(alive == out && WIFEXITED(ost) && WEXITSTATUS(ost) == 9))
		wrong |= WK_LOST;
	if (alive == 0) {
		(void)kill(out, SIGKILL);
		(void)waitpid(out, &st, 0);
	}
	z = fork();
	if (z < 0)
		return fork_refused_status();
	if (z == 0)
		_exit(kill_zero_leader());
	got = waitpid(z, &zst, 0);
	if (got != z || !WIFEXITED(zst))
		wrong |= WK_SELF;
	else if (WEXITSTATUS(zst) == 2)
		wrong |= WK_SETUP;
	else if (WEXITSTATUS(zst) != 0)
		wrong |= WK_ZERO;
	printf("musl_test (group kills): kill(-%d, SIGTERM) answered %d and ended "
	       "%d of 3; the one outside, %d, wait %d status %#x; kill(0)'s "
	       "caller %d status %#x\n", (int)c[0], rk, ended, (int)out,
	       (int)alive, (unsigned)ost, (int)got, (unsigned)zst);
	return wrong;
}

static void
arm_kill_groups(void)
{
	int	r = run_bounded(kill_groups_run, 60);

	if (bounded_fork_refused(47, r))
		return;
	verdict(47, r == 0, "kill(-group, SIGTERM) of a group of three and "
		"kill(0, SIGTERM) from inside a group answered %d: %s, %s, %s", r,
		/* not judged here (#839) */
		r < 0 ? "they did not end in 60 s" : (r & WK_GROUP)
		? "the three NOT all ended by SIGTERM"
		: "the three ended by SIGTERM",
		r < 0 ? "-" : (r & WK_OUT) ? "the child outside it WAS reached"
		: (r & WK_LOST) ? "the child outside it NOT found by its wait"
		: "the child outside it was not",
		r < 0 ? "-" : (r & WK_SELF) ? "kill(0)'s caller did NOT come back"
		: (r & WK_SETUP) ? "kill(0)'s group NOT made, a pipe or fork refused"
		: (r & WK_ZERO) ? "kill(0) did NOT end the two"
		: "kill(0) ended the two and not its caller");
}

/*
 * ── [48] WNOHANG for a group, and for this group (#934) ──────────────────
 *
 * [36] waits for a group, for this group and for any child blocking, and
 * asks WNOHANG only once no child is left.  Here two children make a group,
 * which end with 21 and 22, and a third stays in this group and ends with 23.
 * While they run, waitpid(-group, WNOHANG) and waitpid(0, WNOHANG) must
 * answer 0; polled, the group's must give its two, in that order, and never
 * the third, then ECHILD; this group's must give the third, then ECHILD.
 *
 * #1166: each ends when it is told to: the first of the group once both have
 * answered 0, this group's once the first was given, and the second once
 * this group's was.  They ended 1.5 s, 2.25 s and 3 s after they began.
 */
#define WN_RUNNING	1	/* a WNOHANG with children running did not answer 0 */
#define WN_GROUP	2	/* the group's did not give its two, or gave another */
#define WN_OURS		4	/* this group's did not give the third */
#define WN_ECHILD	8	/* with none left, the answer was not ECHILD */
#define WN_PIPE		128	/* pipe2() refused; 64 and 68 are a fork's */

static int
wait_group_nohang_run(void)
{
	pid_t	a, b, c, r, r0g, r0o, g1 = 0, g2 = 0, o1 = 0, gend, oend;
	int	s, s1 = 0, s2 = 0, s3 = 0, e_g, e_o, wrong = 0;
	int	pa[2], pb[2], pc[2];
	struct mt_window w;

	if (pipe2(pa, O_NONBLOCK) != 0 || pipe2(pb, O_NONBLOCK) != 0 ||
	    pipe2(pc, O_NONBLOCK) != 0)
		return WN_PIPE;
	a = fork();
	if (a < 0)
		return fork_refused_status();
	if (a == 0) {
		(void)setpgid(0, 0);
		(void)told(pa[0]);
		_exit(21);
	}
	(void)setpgid(a, a);
	b = fork();
	if (b == 0) {
		(void)setpgid(0, a);
		(void)told(pb[0]);
		_exit(22);
	}
	c = fork();
	if (c == 0) {
		(void)told(pc[0]);
		_exit(23);
	}
	if (b < 0 || c < 0)
		return fork_refused_status();
	(void)setpgid(b, a);			/* as a shell does */
	r0g = waitpid(-a, NULL, WNOHANG);
	r0o = waitpid(0, NULL, WNOHANG);
	tell(pa[1]);
	mt_window_start(&w, 10);		/* #1009: 10 s by the clock */
	while ((g2 == 0 || o1 == 0) && !mt_window_over(&w, 10000)) {
		if (g2 == 0) {
			s = 0;
			r = waitpid(-a, &s, WNOHANG);
			if (r < 0)
				break;
			if (r > 0 && g1 == 0) {
				g1 = r;
				s1 = s;
				tell(pc[1]);
			} else if (r > 0) {
				g2 = r;
				s2 = s;
			}
		}
		if (o1 == 0) {
			s = 0;
			r = waitpid(0, &s, WNOHANG);
			if (r < 0)
				break;
			if (r > 0) {
				o1 = r;
				s3 = s;
				tell(pb[1]);
			}
		}
		mt_window_pause(&w);
	}
	gend = waitpid(-a, NULL, WNOHANG);
	e_g = errno;
	oend = waitpid(0, NULL, WNOHANG);
	e_o = errno;
	if (r0g != 0 || r0o != 0)
		wrong |= WN_RUNNING;
	if (g1 != a || !WIFEXITED(s1) || WEXITSTATUS(s1) != 21 ||
	    g2 != b || !WIFEXITED(s2) || WEXITSTATUS(s2) != 22)
		wrong |= WN_GROUP;
	if (o1 != c || !WIFEXITED(s3) || WEXITSTATUS(s3) != 23)
		wrong |= WN_OURS;
	if (gend != -1 || e_g != ECHILD || oend != -1 || e_o != ECHILD)
		wrong |= WN_ECHILD;
	printf("musl_test (group WNOHANG): while running %d and %d; the group's "
	       "gave %d status %#x and %d status %#x, of %d and %d; this group's "
	       "%d status %#x, of %d; then %d errno %d and %d errno %d\n",
	       (int)r0g, (int)r0o, (int)g1, (unsigned)s1, (int)g2, (unsigned)s2,
	       (int)a, (int)b, (int)o1, (unsigned)s3, (int)c, (int)gend, e_g,
	       (int)oend, e_o);
	return wrong;
}

static void
arm_wait_group_nohang(void)
{
	int	r = run_bounded(wait_group_nohang_run, 30);

	if (bounded_fork_refused(48, r))
		return;
	verdict(48, r == 0, "WNOHANG for a group and for this group, asked while "
		"their children ended, answered %d: %s, %s, %s, %s", r,
		/* not judged here (#839) */
		r < 0 ? "they did not end in 30 s" : (r & WN_PIPE)
		? "pipe2() refused" : (r & WN_RUNNING)
		? "a WNOHANG with children running did NOT answer 0"
		: "0 while they ran",
		r < 0 ? "-" : (r & WN_GROUP) ? "the group's did NOT give its two alone"
		: "the group's gave its two, in order",
		r < 0 ? "-" : (r & WN_OURS) ? "this group's did NOT give its child"
		: "this group's gave its child",
		r < 0 ? "-" : (r & WN_ECHILD) ? "and then NOT ECHILD"
		: "and then ECHILD");
}

/*
 * ── [49] wait4() of a child killed by SIGKILL (#934) ─────────────────────
 *
 * A task ended from outside cannot be asked its time once it has gone, so
 * proc_server reads it before it ends a task for a signal.  A child spins
 * until it is killed; the parent sends SIGKILL, and wait4() must say it died
 * of SIGKILL and give it its time.
 *
 * #1190: killed once it has been ON THE PROCESSOR 500 ms by its own clock, as
 * [38]'s is, which it says through a pipe and spins on; and asked for half of
 * that.  It was killed after 600 ms of the wall and asked for 50 ms.  At one
 * processor under KVM, in entry 55, whose load keeps three threads running and
 * whose -t holds the processor in the tick for 0.3 s at a time (#688), and
 * beside act_test's [52] and [53], it had 46 ms of the 600.
 */
#define KR_NOT_ON	4		/* it said it was not on it so long */
#define KR_UNHEARD	8		/* it did not say, or no pipe to say it by */

static int
wait_killed_rusage_run(void)
{
	struct rusage	ru;
	pid_t		c, r;
	int		st = 0, told[2];
	long		user_ms, sys_ms;
	long long	on = 0, wall = 0;

	memset(&ru, 0, sizeof ru);
	if (pipe(told) != 0)
		return KR_UNHEARD;
	c = fork();
	if (c < 0)
		return fork_refused_status();
	if (c == 0) {
		on = ru_spin(&wall);
		if (write(told[1], &on, sizeof on) != sizeof on)
			_exit(2);
		for (;;)
			ru_spun++;		/* until SIGKILL */
	}
	(void)close(told[1]);		/* a child that ends unheard is an EOF */
	if (read(told[0], &on, sizeof on) != sizeof on)
		on = -1;
	(void)kill(c, SIGKILL);
	r = wait4(c, &st, 0, &ru);
	user_ms = ru.ru_utime.tv_sec * 1000 + ru.ru_utime.tv_usec / 1000;
	sys_ms = ru.ru_stime.tv_sec * 1000 + ru.ru_stime.tv_usec / 1000;
	printf("musl_test (killed rusage): a child that spun until SIGKILL, on "
	       "the processor %lld ms by its own clock when it was sent, ended %d "
	       "status %#x, and wait4() gave %ld ms of user time and %ld ms of "
	       "system time\n", on / 1000, (int)r, (unsigned)st, user_ms, sys_ms);
	if (on >= 0 && on < RU_RUN_US)
		return KR_NOT_ON;
	return (r == c && WIFSIGNALED(st) && WTERMSIG(st) == SIGKILL ? 0 : 1) |
	       (user_ms + sys_ms >= RU_RUN_US / 2000 &&
		user_ms + sys_ms < 60000 ? 0 : 2) | (on < 0 ? KR_UNHEARD : 0);
}

static void
arm_wait_killed_rusage(void)
{
	int	r = run_bounded(wait_killed_rusage_run, 30);

	if (bounded_fork_refused(49, r))
		return;
	if (r == KR_NOT_ON) {
		not_asked(49, "the child was not on the processor 500 ms in 20 s "
			  "of the wall");
		return;
	}
	verdict(49, r == 0, "wait4() of a child killed by SIGKILL after 500 ms "
		"on the processor answered %d: %s, %s%s", r,
		/* not judged here (#839) */
		r < 0 ? "it did not end in 30 s" : (r & 1)
		? "its death NOT read as SIGKILL's" : "its death read as SIGKILL's",
		r < 0 ? "-" : (r & 2) ? "its time NOT there" : "its time there",
		r >= 0 && (r & KR_UNHEARD) ? ", and it was NOT heard from" : "");
}

/*
 * ── [50] Ten signals at SIG_DFL that no arm sent (#953) ────────────────────
 *
 * libposix-uros's signal thread took a signal's default action from a list
 * of its own, and dropped the eight it left out whose default ends the
 * process: SIGSTKFLT, SIGXCPU, SIGXFSZ, SIGVTALRM, SIGPROF, SIGIO, SIGPWR and
 * SIGSYS.  Ten children each raise one signal at SIG_DFL, then SIGUSR1, whose
 * handler they have: the signal thread takes the two in that order, so a
 * child whose handler ran went on through the first.  Each of the eight must
 * end its child by that signal; SIGURG and SIGWINCH, whose default is to
 * ignore them, must leave theirs to exit 0 once its handler ran.
 */
static volatile sig_atomic_t	dfl_marked;

static void
dfl_mark(int s)
{
	(void)s;
	dfl_marked = 1;
}

/* [50]'s child: exits 0 once SIGUSR1's handler ran after `sig', 9 if it had
 * not run in 10 s. */
static void dfl_child(int sig) __attribute__((noreturn));
static void
dfl_child(int sig)
{
	struct mt_window w;

	(void)signal(sig, SIG_DFL);
	(void)signal(SIGUSR1, dfl_mark);
	(void)raise(sig);
	(void)raise(SIGUSR1);
	mt_window_start(&w, 10);		/* #1009: 10 s by the clock */
	while (!dfl_marked && !mt_window_over(&w, 10000))
		mt_window_pause(&w);
	_exit(dfl_marked ? 0 : 9);
}

static const int	dfl_sig[10] = {
	SIGSTKFLT, SIGXCPU, SIGXFSZ, SIGVTALRM, SIGPROF, SIGIO, SIGPWR, SIGSYS,
	SIGURG, SIGWINCH			/* the two ignored */
};

/* How many of the eight did not end their child by their signal, plus 16
 * for each of SIGURG and SIGWINCH that did not leave its child to exit 0. */
static int
default_actions_run(void)
{
	pid_t	c[10];
	int	st[10], i, ends = 0, ignored = 0;

	for (i = 0; i < 10; i++) {
		c[i] = fork();
		if (c[i] < 0)
			return fork_refused_status();
		if (c[i] == 0)
			dfl_child(dfl_sig[i]);
	}
	for (i = 0; i < 10; i++) {
		st[i] = 0;
		if (waitpid(c[i], &st[i], 0) != c[i])
			st[i] = -1;
		if (i < 8 && !(st[i] != -1 && WIFSIGNALED(st[i]) &&
		    WTERMSIG(st[i]) == dfl_sig[i]))
			ends++;
		if (i >= 8 && !(st[i] != -1 && WIFEXITED(st[i]) &&
		    WEXITSTATUS(st[i]) == 0))
			ignored++;
	}
	printf("musl_test (default actions): SIGSTKFLT %#x, SIGXCPU %#x, SIGXFSZ "
	       "%#x, SIGVTALRM %#x, SIGPROF %#x, SIGIO %#x, SIGPWR %#x, SIGSYS "
	       "%#x; SIGURG %#x, SIGWINCH %#x\n", (unsigned)st[0], (unsigned)st[1],
	       (unsigned)st[2], (unsigned)st[3], (unsigned)st[4], (unsigned)st[5],
	       (unsigned)st[6], (unsigned)st[7], (unsigned)st[8], (unsigned)st[9]);
	return ends + 16 * ignored;
}

static void
arm_default_actions(void)
{
	int	r = run_bounded(default_actions_run, 30);

	if (bounded_fork_refused(50, r))
		return;
	verdict(50, r == 0, "eight signals whose default ends a process, and "
		"SIGURG and SIGWINCH, each raised at SIG_DFL in a child of its own, "
		"answered %d: %s, %s", r,
		/* not judged here (#839) */
		r < 0 ? "they did not end in 30 s" : (r & 15)
		? "of the eight, one or more did NOT end its child by that signal"
		: "each of the eight ended its child by that signal",
		r < 0 ? "-" : (r & 48) ? "SIGURG or SIGWINCH did NOT leave its child "
		"to go on" : "SIGURG and SIGWINCH left theirs to go on");
}

/*
 * ── [51] A program, or a dynamic linker, of another machine is refused (#963)
 *
 * exec_server runs this machine's programs only, and loads this machine's
 * dynamic linkers only.  /elf32_probe is an i386 program, and /interp_probe an
 * x86-64 one whose PT_INTERP names /elf32_ldso_probe, an i386 one.  The one
 * right answer to an execve of either is ENOEXEC.  A server that started one
 * leaves a child killed by the fault its first instruction is, and any other
 * errno is a refusal for another reason: the child exits with that errno,
 * which the line prints.
 */
#define E32_REFUSED	200	/* [51]'s child's status when execve said ENOEXEC */

/*
 * The status an execve of `path' left its child with: -1 with no child, errno
 * as fork() left it, and -2 if the child could not be waited for.
 */
static int
exec_status(const char *path)
{
	char	*argv[2];
	char	*envp[1];
	pid_t	pid;
	int	status = 0;

	argv[0] = (char *)path;
	argv[1] = NULL;
	envp[0] = NULL;
	pid = fork();
	if (pid < 0)
		return -1;
	if (pid == 0) {
		(void)execve(argv[0], argv, envp);
		_exit(errno == ENOEXEC ? E32_REFUSED : (errno & 0x7f));
	}
	if (waitpid(pid, &status, 0) != pid)
		return -2;
	return status;
}

static void
arm_other_machine(void)
{
	int	program, ldso;

	if (!program_is_there(51, "/elf32_probe")
	    || !program_is_there(51, "/interp_probe")
	    || !program_is_there(51, "/elf32_ldso_probe"))
		return;
	program = exec_status("/elf32_probe");
	if (program == -1) {
		fork_refused(51, errno);
		return;
	}
	ldso = exec_status("/interp_probe");
	if (ldso == -1) {
		fork_refused(51, errno);
		return;
	}
	verdict(51, program >= 0 && WIFEXITED(program)
		&& WEXITSTATUS(program) == E32_REFUSED && ldso >= 0
		&& WIFEXITED(ldso) && WEXITSTATUS(ldso) == E32_REFUSED,
		"an execve of an i386 program left status %#x, and of a program "
		"whose dynamic linker is i386 %#x; %#x is ENOEXEC's",
		(unsigned)program, (unsigned)ldso, (unsigned)(E32_REFUSED << 8));
}

/*
 * ── [52] A position-independent program that names no dynamic linker (#963)
 *
 * exec_server relocates it.  /hello_pie checks four of its own pointers and
 * says what it read on lines of its own, which run-x86_64.sh holds it to, and
 * ends itself, as hello_exec does in [15].  An exec that was refused leaves an
 * exit status, and is a WRONG; a program that faulted leaves the status of one
 * that ended itself, and it is run-x86_64.sh that misses its last line.
 */

/*
 * ── [53] A handler raise() runs has run when raise() returns (#1044) ──────
 *
 * kill() of the caller's own process returned once proc_server had queued
 * the signal, and the signal thread ran its handler when it next ran: the
 * caller went on first.  POSIX has a signal a process sends itself delivered
 * before kill() returns, and raise() is a kill() of the calling thread.  A
 * child counts SIGUSR1 in a handler and raises it RH_ROUNDS times, looking
 * at the count as each raise() returns: each look must find its own counted.
 * A handler behind is given 2 s to catch up, so each round is asked alone.
 *
 * The handler sleeps RH_NAP_MS before it counts.  At one processor the
 * signal thread, woken by the signal before the caller by proc_server's
 * answer, ran a handler that never blocked to its end before raise()
 * returned, and the kill() that did not wait passed by that order alone:
 * 1044-kill-self-not-waited's first boot, under KVM.
 */
#define RH_ROUNDS	20
#define RH_NAP_MS	2
#define RH_REFUSED	1	/* a raise() answered other than 0 */
#define RH_BEHIND	2	/* raise() returned before its handler had run */
#define RH_NEVER	4	/* a handler did not run in 2 s */
#define RH_ACTION	8	/* sigaction() refused */

static volatile sig_atomic_t	rh_count;

static void
rh_handler(int signo)
{
	struct timespec	ts = { 0, RH_NAP_MS * 1000 * 1000 };

	(void)signo;
	(void)nanosleep(&ts, NULL);
	rh_count++;
}

static int
raise_handler_run(void)
{
	struct sigaction	sa;
	struct mt_window	w;
	int			i, behind = 0, first = -1, wrong = 0;

	memset(&sa, 0, sizeof sa);
	sa.sa_handler = rh_handler;
	if (sigaction(SIGUSR1, &sa, NULL) != 0)
		return RH_ACTION;
	for (i = 0; i < RH_ROUNDS; i++) {
		if (raise(SIGUSR1) != 0) {
			wrong |= RH_REFUSED;
			break;
		}
		if (rh_count == i + 1)
			continue;
		wrong |= RH_BEHIND;
		behind++;
		if (first < 0)
			first = i;
		mt_window_start(&w, 10);
		while (rh_count < i + 1 && !mt_window_over(&w, 2000))
			mt_window_pause(&w);
		if (rh_count < i + 1) {
			wrong |= RH_NEVER;
			break;
		}
	}
	printf("musl_test (raise handler): %d raise(SIGUSR1) of %d asked, %d "
	       "returned before the handler had run, the first in round %d; "
	       "the handler counted %d\n", i, RH_ROUNDS, behind, first,
	       (int)rh_count);
	return wrong;
}

static void
arm_raise_handler(void)
{
	int	r = run_bounded(raise_handler_run, 30);

	if (bounded_fork_refused(53, r))
		return;
	verdict(53, r == 0, "%d raise(SIGUSR1) calls, each looked at as it "
		"returned: %s%s%s%s%s", RH_ROUNDS,
		r == 0 ? "every handler had run when its raise() returned" : "",
		r < 0 ? "the child did not end in 30 s" : "",
		r > 0 && (r & RH_BEHIND)
		? "raise() returned before its handler had run" : "",
		r > 0 && (r & (RH_REFUSED | RH_ACTION))
		? (r & RH_BEHIND ? "; a raise() or the sigaction() refused"
		   : "a raise() or the sigaction() refused") : "",
		r > 0 && (r & RH_NEVER) ? "; a handler never ran in 2 s" : "");
}

/*
 * ── [54] raise(SIGTSTP) has stopped the process when it returns (#1044) ───
 *
 * [37]'s child, at one processor under TCG, stopped for its raise(SIGTSTP)
 * only after the SIGSTOP it sent itself 200 ms later: the stop was the signal
 * thread's to make, after raise() had returned.  A child raises SIGTSTP and,
 * as raise() returns, writes a byte to a pipe; once waitpid() says it
 * stopped, the pipe must be empty, and once it is continued the byte must
 * come.
 */
#define RS_TSTP		1	/* not reported stopped by SIGTSTP */
#define RS_EARLY	2	/* the byte was there before the continue */
#define RS_NOBYTE	4	/* no byte in WAIT_MS after the continue */
#define RS_PIPE		8	/* pipe2() refused */

static int
raise_stop_run(void)
{
	struct mt_window w;
	int		p[2], st = 0, st2 = 0, e_early, wrong = 0;
	pid_t		c, r;
	ssize_t		early, late = -1;
	char		b;

	if (pipe2(p, O_NONBLOCK) != 0)
		return RS_PIPE;
	c = fork();
	if (c < 0)
		return fork_refused_status();
	if (c == 0) {
		(void)close(p[0]);
		(void)raise(SIGTSTP);
		(void)write(p[1], "x", 1);
		for (;;)
			nap_ms(100);
	}
	(void)close(p[1]);
	r = waitpid(c, &st, WUNTRACED);
	errno = 0;
	early = read(p[0], &b, 1);
	e_early = errno;
	(void)kill(c, SIGCONT);
	mt_window_start(&w, 10);
	while (!mt_window_over(&w, WAIT_MS)) {
		late = read(p[0], &b, 1);
		if (late == 1)
			break;
		mt_window_pause(&w);
	}
	(void)kill(c, SIGKILL);
	(void)waitpid(c, &st2, 0);
	(void)close(p[0]);
	if (r != c || !WIFSTOPPED(st) || WSTOPSIG(st) != SIGTSTP)
		wrong |= RS_TSTP;
	if (early == 1)
		wrong |= RS_EARLY;
	if (early != 1 && late != 1)	/* a byte read early is not read again */
		wrong |= RS_NOBYTE;
	printf("musl_test (raise stop): waitpid() %d status %#x; the pipe read "
	       "%zd, errno %d, before the continue, and %zd after it\n", (int)r,
	       (unsigned)st, early, e_early, late);
	return wrong;
}

static void
arm_raise_stop(void)
{
	int	r = run_bounded(raise_stop_run, 30);

	if (bounded_fork_refused(54, r))
		return;
	verdict(54, r == 0, "a child that raised SIGTSTP and then wrote a byte "
		"answered %d%s%s%s%s%s", r,
		/* not judged here (#839) */
		r < 0 ? ": it did not end in 30 s" : "",
		r > 0 && (r & RS_TSTP) ? "; its stop NOT reported as SIGTSTP's"
		: "",
		r > 0 && (r & RS_EARLY)
		? "; the byte was in the pipe while it was stopped: raise() "
		  "returned before the stop" : "",
		r > 0 && (r & RS_NOBYTE) ? "; no byte once it was continued" : "",
		r > 0 && (r & RS_PIPE) ? "; pipe2() refused" : "");
}

/*
 * ── [55] posix_spawn() comes back to its caller (#1146) ────────────────────
 *
 * musl's posix_spawn() started its child with __clone(CLONE_VM|CLONE_VFORK),
 * and libposix-uros's __clone() makes a thread in the caller's own task, with
 * no TLS: at one processor posix_spawn() answered at once with the thread's
 * port name for a pid and the program never started, waitpid() saying
 * ECHILD; at four the thread faulted on its own thread state, and the fault
 * ended the caller (#1165).  A child of this arm's own calls posix_spawn() on
 * /hello_world, which exits 0, waits for the pid it was given, and answers
 * SPAWN_RETURNED when that pid ended with hello_world's status.
 */
#define SPAWN_RETURNED	 55	/* [55]/[56]'s child came back, and read right */
#define SPAWN_BAD_STATUS 56	/* it came back; the status it read was wrong */
#define SPAWN_FAILED	 57	/* it came back; the call said it failed */
#define SPAWN_NO_CHILD	 58	/* it came back; the pid it gave is no child */

static int
spawn_probe(void)
{
	char	*argv[2];
	char	*envp[1];
	pid_t	pid = 0, got;
	int	st = 0;

	argv[0] = (char *)"/hello_world";
	argv[1] = NULL;
	envp[0] = NULL;
	if (posix_spawn(&pid, "/hello_world", NULL, NULL, argv, envp) != 0)
		return SPAWN_FAILED;
	got = waitpid(pid, &st, 0);
	if (got < 0 && errno == ECHILD)
		return SPAWN_NO_CHILD;
	return got == pid && WIFEXITED(st) && WEXITSTATUS(st) == 0 ?
	       SPAWN_RETURNED : SPAWN_BAD_STATUS;
}

/* What [55] and [56] say of their child's answer `r'. */
static void
spawn_verdict(int arm, const char *call, int r)
{
	if (bounded_fork_refused(arm, r))
		return;
	if (r == SPAWN_RETURNED)
		verdict(arm, 1, "%s came back to its caller, and the status "
			"of what it started was read", call);
	else if (r == SPAWN_BAD_STATUS)
		verdict(arm, 0, "%s came back to its caller, and the status "
			"read of what it started was not that program's", call);
	else if (r == SPAWN_FAILED)
		verdict(arm, 0, "%s came back to its caller, saying it failed",
			call);
	else if (r == SPAWN_NO_CHILD)
		verdict(arm, 0, "%s came back to its caller with a pid that "
			"names no child of it: waitpid() answered ECHILD", call);
	else if (r == -1)
		verdict(arm, 0, "%s did not come back in 10 s, and its caller "
			"was killed", call);
	else
		verdict(arm, 0, "%s did not come back: its caller's pid ended "
			"with status %d, what it started ended its caller and "
			"took its place", call, r);
}

static void
arm_posix_spawn(void)
{
	if (!program_is_there(55, "/hello_world"))
		return;
	spawn_verdict(55, "posix_spawn() of /hello_world",
		      run_bounded(spawn_probe, 10));
}

/*
 * ── [56] system() comes back to its caller (#1146) ─────────────────────────
 *
 * musl's system() is a posix_spawn() of /bin/sh and a waitpid() of the pid it
 * gave.  The disk has no /bin/sh, and the right answer is then -1 with
 * posix_spawn()'s ENOENT; a shell that ran answers 3 in the status.
 */
static int
system_probe(void)
{
	int	st = system("exit 3"), e = errno;

	if (st == -1 && e == ECHILD)
		return SPAWN_NO_CHILD;
	/* No /bin/sh on the disk: posix_spawn()'s ENOENT, and -1, is right. */
	if (st == -1)
		return e == ENOENT && access_by_stat("/bin/sh") != 0 ?
		       SPAWN_RETURNED : SPAWN_FAILED;
	return WIFEXITED(st) && WEXITSTATUS(st) == 3 ?
	       SPAWN_RETURNED : SPAWN_BAD_STATUS;
}

static void
arm_system(void)
{
	spawn_verdict(56, "system(\"exit 3\")", run_bounded(system_probe, 10));
}

/*
 * ── [57]-[62] posix_spawn()'s file actions and attributes (#1165) ─────────
 *
 * Each arm's child of its own calls posix_spawn() on /musl_test itself, given
 * "spawn-child" and what to look at, and waits for it.  The program spawned
 * looks from inside -- its descriptors, its signal state, its group and its
 * session -- and exits with a bit for each thing it found wrong, 0 for none
 * (as_spawn_child()).  The arm's child then looks at its own side, which a
 * spawn must leave as it was -- its signal mask, its signal dispositions, its
 * group and its session after every spawn (spn_run()), its descriptors as
 * each arm has them -- and answers 0 when all was right, the spawned
 * program's bits -- the second spawn's bits up -- or one of SPN_* below.
 * The descriptors are read, never written: F_PATH, which nobody writes.
 */
#define SPN_PROG		"/musl_test"
/*
 * The descriptors the arms use, far above what musl_test holds: an arm's child
 * is a fork, and its close of one it inherited would close the file for
 * musl_test as well (#932), so it closes none it did not make.
 */
#define SPN_OPEN_FD		50	/* [57]: the child's open action */
#define SPN_DUP_FD		51	/* [57]: a dup2() of it */
#define SPN_HELD_FD		52	/* [57]: the caller's, closed in the child */
#define SPN_TO_FD		53	/* [58]: the dup2()'s target */
#define SPN_CLOEXEC_FD		54	/* [58]: close-on-exec, dup2()'s source */
#define SPN_UNNAMED_FD		55	/* [58]: close-on-exec, never named */
#define SPN_SELF_FD		56	/* [58]: close-on-exec, dup2()'d onto itself */
#define SPN_A			0x01
#define SPN_B			0x02
#define SPN_C			0x04
#define SPN_D			0x08
#define SPN_SECOND		3		/* the second spawn's bits, shifted */
#define SPN_CALL_FAILED		100	/* posix_spawn() said it failed */
#define SPN_NOT_WAITED		101	/* the child's exit status was not read */
#define SPN_CALLER_HURT		102	/* the caller's own descriptors changed */
#define SPN_SETUP		103	/* the arm's own opens failed */
#define SPN_WRONG_ERRNO		104	/* a refusal answered another errno */
#define SPN_NOT_REFUSED		105	/* posix_spawn() answered 0 where it must
					   refuse */
#define SPN_CALLER_MASK		106	/* the caller's own signal mask changed */
#define SPN_CALLER_ACTIONS	107	/* the caller's own dispositions changed */
#define SPN_CALLER_GROUP	108	/* the caller's group or session changed */
#define SPN_ACTIONS_FAILED	127	/* the child's file actions failed, before
					   its main(), as POSIX has it end */

/*
 * What a spawn must leave of its caller as it was, besides the descriptors
 * each arm looks at (#1165): the calling thread's signal mask, the
 * process's signal dispositions, and its process group and session.  A
 * clone that shared the caller's memory ran its child's code on the
 * caller's own signal state, and a spawn that asks proc_server to move a
 * process could name the wrong one.  Signals 1 to 64; sigaction() refuses
 * a few of them, and is asked the same both times.
 */
#define SPN_NSIG		65

struct spn_caller {
	sigset_t	mask;
	void		(*handler[SPN_NSIG])(int);
	int		answered[SPN_NSIG];
	pid_t		pgrp, sid;
};

static void
spn_caller_look(struct spn_caller *c)
{
	struct sigaction sa;
	int	s;

	(void)sigprocmask(SIG_BLOCK, NULL, &c->mask);
	for (s = 1; s < SPN_NSIG; s++) {
		c->answered[s] = sigaction(s, NULL, &sa) == 0;
		c->handler[s] = c->answered[s] ? sa.sa_handler : SIG_DFL;
	}
	c->pgrp = getpgrp();
	c->sid = getsid(0);
}

/* 0 when the caller is as `before' found it, else what changed. */
static int
spn_caller_changed(const struct spn_caller *before)
{
	struct spn_caller now;
	int	s;

	spn_caller_look(&now);
	for (s = 1; s < SPN_NSIG; s++)
		if (sigismember(&now.mask, s) != sigismember(&before->mask, s))
			return SPN_CALLER_MASK;
	for (s = 1; s < SPN_NSIG; s++)
		if (now.answered[s] != before->answered[s] ||
		    now.handler[s] != before->handler[s])
			return SPN_CALLER_ACTIONS;
	if (now.pgrp != before->pgrp || now.sid != before->sid)
		return SPN_CALLER_GROUP;
	return 0;
}

static int
spn_run(const char *mode, const posix_spawn_file_actions_t *fa,
	const posix_spawnattr_t *attr)
{
	struct spn_caller before;
	char	*argv[4];
	char	*envp[1];
	pid_t	pid = 0;
	int	st = 0, changed;

	argv[0] = (char *)SPN_PROG;
	argv[1] = (char *)"spawn-child";
	argv[2] = (char *)mode;
	argv[3] = NULL;
	envp[0] = NULL;
	spn_caller_look(&before);
	if (posix_spawn(&pid, SPN_PROG, fa, attr, argv, envp) != 0)
		return SPN_CALL_FAILED;
	if (waitpid(pid, &st, 0) != pid || !WIFEXITED(st))
		return SPN_NOT_WAITED;
	changed = spn_caller_changed(&before);
	if (changed != 0)
		return changed;
	return WEXITSTATUS(st);
}

/* F_PATH's first `n' bytes, read by a descriptor of this process's own. */
static int
spn_head(unsigned char *buf, int n)
{
	int	f = open(F_PATH, O_RDONLY), ok;

	if (f < 0)
		return 0;
	ok = read(f, buf, n) == n;
	(void)close(f);
	return ok;
}

/* Whether descriptor `fd' names nothing: what a closed one answers. */
static int
spn_closed(int fd)
{
	return lseek(fd, 0, SEEK_CUR) == -1 && errno == EBADF;
}

/* What an arm says of its child's answer `r'. */
static void
spn_verdict(int arm, int r, const char *right, const char *subject,
	    const char *const *bits, int nbits)
{
	char		why[320];
	size_t		n = 0;
	int		i;

	if (bounded_fork_refused(arm, r))
		return;
	if (r == 0) {
		verdict(arm, 1, "%s", right);
		return;
	}
	if (r == -1)
		snprintf(why, sizeof why, "its child did not come back in 10 s, "
			 "or was killed");
	else if (r == SPN_CALL_FAILED)
		snprintf(why, sizeof why, "posix_spawn() said it failed");
	else if (r == SPN_NOT_WAITED)
		snprintf(why, sizeof why, "the spawned program's exit status "
			 "was not read");
	else if (r == SPN_CALLER_HURT)
		snprintf(why, sizeof why, "the caller's own descriptors were "
			 "changed by the spawn");
	else if (r == SPN_CALLER_MASK)
		snprintf(why, sizeof why, "the caller's own signal mask was "
			 "changed by the spawn");
	else if (r == SPN_CALLER_ACTIONS)
		snprintf(why, sizeof why, "the caller's own signal dispositions "
			 "were changed by the spawn");
	else if (r == SPN_CALLER_GROUP)
		snprintf(why, sizeof why, "the caller's own process group or "
			 "session was changed by the spawn");
	else if (r == SPN_SETUP)
		snprintf(why, sizeof why, "the arm's own opens of %s failed",
			 F_PATH);
	else if (r == SPN_WRONG_ERRNO)
		snprintf(why, sizeof why, "a refusal answered another errno");
	else if (r == SPN_NOT_REFUSED)
		snprintf(why, sizeof why, "posix_spawn() answered 0 where it "
			 "must refuse");
	else if (r == SPN_ACTIONS_FAILED)
		snprintf(why, sizeof why, "the spawned program ended with 127 "
			 "before its main(): one of its file actions failed");
	else {
		why[0] = '\0';
		for (i = 0; i < nbits && n < sizeof why; i++)
			if (r & (1 << i))
				n += (size_t)snprintf(why + n, sizeof why - n,
						      "%s%s", n ? "; " : "",
						      bits[i]);
		if (n == 0)
			snprintf(why, sizeof why, "the child answered %d", r);
	}
	verdict(arm, 0, "%s: %s", subject, why);
}

/*
 * ── [57] The file actions: open, dup2, close (#1165) ──────────────────────
 *
 * The child must find F_PATH open on 50, 51 a dup2() of it at one offset,
 * and 52, which the caller holds, closed.  The caller must find 50 and 51
 * still free and 52 still its file: the child's close of a descriptor lent
 * it tells the file's server nothing, which would close it for the caller as
 * well (#932).
 */
static int
spawn_probe_actions(void)
{
	posix_spawn_file_actions_t fa;
	unsigned char	want[2 * DUP_READ], got[2 * DUP_READ];
	int		f, r;

	if (!spn_head(want, sizeof want) || !spn_closed(SPN_OPEN_FD) ||
	    !spn_closed(SPN_DUP_FD) || !spn_closed(SPN_HELD_FD))
		return SPN_SETUP;
	f = open(F_PATH, O_RDONLY);
	if (f < 0 || dup2(f, SPN_HELD_FD) != SPN_HELD_FD)
		return SPN_SETUP;
	(void)close(f);
	(void)posix_spawn_file_actions_init(&fa);
	(void)posix_spawn_file_actions_addopen(&fa, SPN_OPEN_FD, F_PATH,
					       O_RDONLY, 0);
	(void)posix_spawn_file_actions_adddup2(&fa, SPN_OPEN_FD, SPN_DUP_FD);
	(void)posix_spawn_file_actions_addclose(&fa, SPN_HELD_FD);
	r = spn_run("57", &fa, NULL);
	(void)posix_spawn_file_actions_destroy(&fa);
	if (r != 0)
		return r;
	if (!spn_closed(SPN_OPEN_FD) || !spn_closed(SPN_DUP_FD) ||
	    lseek(SPN_HELD_FD, 0, SEEK_SET) != 0 ||
	    read(SPN_HELD_FD, got, sizeof got) != (ssize_t)sizeof got ||
	    memcmp(got, want, sizeof got) != 0)
		return SPN_CALLER_HURT;
	return 0;
}

static void
arm_spawn_actions(void)
{
	static const char *const bits[] = {
		"50 did not read F_PATH's first bytes",
		"51 did not read on from where 50 left: no dup2() of it",
		"52 was still open in the child",
	};

	if (!program_is_there(57, SPN_PROG) || !program_is_there(57, F_PATH))
		return;
	spn_verdict(57, run_bounded(spawn_probe_actions, 10),
		    "a spawned child found F_PATH open on 50 by its open action, "
		    "51 a dup2() of it at the same offset and 52 closed, and "
		    "the caller its 50 and 51 free and its 52 still its file",
		    "posix_spawn()'s file actions", bits, 3);
}

/*
 * ── [58] A close-on-exec file reaches a spawned child through a dup2() ────
 *
 * Only (#1165): 54, 55 and 56 are close-on-exec in the caller, and the child
 * is asked a dup2() of 54 onto 53 and one of 56 onto itself.  It must find
 * 53 its file, 54 and 55 closed, as after a fork and an exec, and 56 open: a
 * dup2() of a descriptor onto itself hands it over with FD_CLOEXEC clear, as
 * musl's own child cleared it.  The caller must find 54, 55 and 56 still its
 * files and 53 free, and 56 still close-on-exec: Uros serves no fcntl(), so
 * a second spawn, which names 56 in no action, must find it closed.
 */
#define SPN_CLOEXEC_SECOND	4	/* the second spawn's bit, shifted */

static int
spawn_probe_cloexec(void)
{
	posix_spawn_file_actions_t fa;
	unsigned char	buf[DUP_READ];
	int		a, b, c, r;

	if (!spn_closed(SPN_TO_FD) || !spn_closed(SPN_CLOEXEC_FD) ||
	    !spn_closed(SPN_UNNAMED_FD) || !spn_closed(SPN_SELF_FD))
		return SPN_SETUP;
	a = open(F_PATH, O_RDONLY | O_CLOEXEC);
	b = open(F_PATH, O_RDONLY | O_CLOEXEC);
	c = open(F_PATH, O_RDONLY | O_CLOEXEC);
	if (a < 0 || b < 0 || c < 0 ||
	    dup3(a, SPN_CLOEXEC_FD, O_CLOEXEC) != SPN_CLOEXEC_FD ||
	    dup3(b, SPN_UNNAMED_FD, O_CLOEXEC) != SPN_UNNAMED_FD ||
	    dup3(c, SPN_SELF_FD, O_CLOEXEC) != SPN_SELF_FD)
		return SPN_SETUP;
	(void)close(a);
	(void)close(b);
	(void)close(c);
	(void)posix_spawn_file_actions_init(&fa);
	(void)posix_spawn_file_actions_adddup2(&fa, SPN_CLOEXEC_FD, SPN_TO_FD);
	(void)posix_spawn_file_actions_adddup2(&fa, SPN_SELF_FD, SPN_SELF_FD);
	r = spn_run("58", &fa, NULL);
	(void)posix_spawn_file_actions_destroy(&fa);
	if (r != 0)
		return r;
	if (!spn_closed(SPN_TO_FD) || lseek(SPN_CLOEXEC_FD, 0, SEEK_SET) != 0 ||
	    read(SPN_CLOEXEC_FD, buf, sizeof buf) != (ssize_t)sizeof buf ||
	    lseek(SPN_UNNAMED_FD, 0, SEEK_SET) != 0 ||
	    read(SPN_UNNAMED_FD, buf, sizeof buf) != (ssize_t)sizeof buf ||
	    lseek(SPN_SELF_FD, 0, SEEK_SET) != 0 ||
	    read(SPN_SELF_FD, buf, sizeof buf) != (ssize_t)sizeof buf)
		return SPN_CALLER_HURT;
	r = spn_run("58b", NULL, NULL);
	return r != 0 && r < SPN_CALL_FAILED ? r << SPN_CLOEXEC_SECOND : r;
}

static void
arm_spawn_cloexec(void)
{
	static const char *const bits[] = {
		"53 did not read F_PATH: the dup2() of a close-on-exec 54",
		"54, close-on-exec, was still open in the child",
		"55, close-on-exec and never named, was open in the child",
		"56, close-on-exec and dup2()'d onto itself, did not read F_PATH "
		"in the child",
		"56 was no longer close-on-exec in the caller: a second spawn, "
		"which named it in no action, found it open",
	};

	if (!program_is_there(58, SPN_PROG) || !program_is_there(58, F_PATH))
		return;
	spn_verdict(58, run_bounded(spawn_probe_cloexec, 10),
		    "a spawned child found 53 a dup2() of the caller's "
		    "close-on-exec 54, 54 and 55 closed, and 56, dup2()'d onto "
		    "itself, open; and the caller 54, 55 and 56 still its files, "
		    "56 still close-on-exec",
		    "a close-on-exec file and posix_spawn()", bits, 5);
}

/*
 * ── [59] A spawned child's signal mask (#1165) ─────────────────────────────
 *
 * The caller's, with SIGUSR2 blocked; and POSIX_SPAWN_SETSIGMASK's, SIGUSR1
 * alone, when it is asked for.
 */
static int
spawn_probe_mask(void)
{
	posix_spawnattr_t	at;
	sigset_t		s;
	int			r;

	sigemptyset(&s);
	sigaddset(&s, SIGUSR2);
	(void)sigprocmask(SIG_BLOCK, &s, NULL);
	r = spn_run("59a", NULL, NULL);
	if (r != 0)
		return r;
	(void)posix_spawnattr_init(&at);
	sigemptyset(&s);
	sigaddset(&s, SIGUSR1);
	(void)posix_spawnattr_setsigmask(&at, &s);
	(void)posix_spawnattr_setflags(&at, POSIX_SPAWN_SETSIGMASK);
	r = spn_run("59b", NULL, &at);
	(void)posix_spawnattr_destroy(&at);
	return r != 0 && r < SPN_CALL_FAILED ? r << SPN_SECOND : r;
}

static void
arm_spawn_mask(void)
{
	static const char *const bits[] = {
		"with no mask asked, SIGUSR2, the caller's, was not blocked",
		"with no mask asked, SIGUSR1 was blocked",
		"",
		"with POSIX_SPAWN_SETSIGMASK's SIGUSR1, SIGUSR1 was not blocked",
		"with POSIX_SPAWN_SETSIGMASK's SIGUSR1, SIGUSR2 was blocked",
	};

	if (!program_is_there(59, SPN_PROG))
		return;
	spn_verdict(59, run_bounded(spawn_probe_mask, 10),
		    "a spawned child's signal mask was its caller's, SIGUSR2, "
		    "and POSIX_SPAWN_SETSIGMASK's, SIGUSR1, when asked, and the "
		    "caller's own was left as it was",
		    "a spawned child's signal mask", bits, 5);
}

/*
 * ── [60] A spawned child's ignored and default signals (#1165) ────────────
 *
 * The caller ignores SIGUSR1 and SIGUSR2 and catches SIGTERM, and asks
 * POSIX_SPAWN_SETSIGDEF for SIGUSR2.  The child must find SIGUSR1 ignored, as
 * an exec keeps it, SIGUSR2 at its default, and SIGTERM at its default, as an
 * exec gives back a caught signal.
 */
static void
spn_on_term(int sig)
{
	(void)sig;
}

static int
spawn_probe_dispositions(void)
{
	posix_spawnattr_t	at;
	struct sigaction	sa;
	sigset_t		d;
	int			r;

	memset(&sa, 0, sizeof sa);
	sa.sa_handler = SIG_IGN;
	(void)sigaction(SIGUSR1, &sa, NULL);
	(void)sigaction(SIGUSR2, &sa, NULL);
	sa.sa_handler = spn_on_term;
	(void)sigaction(SIGTERM, &sa, NULL);
	(void)posix_spawnattr_init(&at);
	sigemptyset(&d);
	sigaddset(&d, SIGUSR2);
	(void)posix_spawnattr_setsigdefault(&at, &d);
	(void)posix_spawnattr_setflags(&at, POSIX_SPAWN_SETSIGDEF);
	r = spn_run("60", NULL, &at);
	(void)posix_spawnattr_destroy(&at);
	return r;
}

static void
arm_spawn_dispositions(void)
{
	static const char *const bits[] = {
		"SIGUSR1, ignored by the caller, was not ignored",
		"SIGUSR2, which POSIX_SPAWN_SETSIGDEF names, was not at its "
		"default",
		"SIGTERM, caught by the caller, was not at its default",
	};

	if (!program_is_there(60, SPN_PROG))
		return;
	spn_verdict(60, run_bounded(spawn_probe_dispositions, 10),
		    "a spawned child kept SIGUSR1 ignored, had SIGUSR2 at its "
		    "default by POSIX_SPAWN_SETSIGDEF, and SIGTERM, which the "
		    "caller catches, at its default, and the caller's own "
		    "dispositions were left as they were",
		    "a spawned child's signal dispositions", bits, 3);
}

/*
 * ── [61] A spawned child's process group and session (#1165) ───────────────
 *
 * POSIX_SPAWN_SETPGROUP with 0 makes the child a group of its own, and
 * POSIX_SPAWN_SETSID a session of its own, which proc_server is asked for
 * before the child runs.
 */
static int
spawn_probe_group(void)
{
	posix_spawnattr_t	at;
	int			r;

	(void)posix_spawnattr_init(&at);
	(void)posix_spawnattr_setpgroup(&at, 0);
	(void)posix_spawnattr_setflags(&at, POSIX_SPAWN_SETPGROUP);
	r = spn_run("61a", NULL, &at);
	if (r == 0) {
		(void)posix_spawnattr_setflags(&at, POSIX_SPAWN_SETSID);
		r = spn_run("61b", NULL, &at);
		if (r != 0 && r < SPN_CALL_FAILED)
			r <<= SPN_SECOND;
	}
	(void)posix_spawnattr_destroy(&at);
	return r;
}

static void
arm_spawn_group(void)
{
	static const char *const bits[] = {
		"with POSIX_SPAWN_SETPGROUP 0, the child was not its own group",
		"",
		"",
		"with POSIX_SPAWN_SETSID, the child was not its own session",
		"with POSIX_SPAWN_SETSID, the child was not its own group",
	};

	if (!program_is_there(61, SPN_PROG))
		return;
	spn_verdict(61, run_bounded(spawn_probe_group, 10),
		    "a spawned child was a process group of its own with "
		    "POSIX_SPAWN_SETPGROUP, and a session of its own with "
		    "POSIX_SPAWN_SETSID, and the caller's group and session were "
		    "left as they were",
		    "a spawned child's group and session", bits, 5);
}

/*
 * ── [62] What a posix_spawn() refuses, and posix_spawnp()'s search (#1165) ─
 *
 * A program that is not there is ENOENT, with the caller still running to be
 * told; a chdir() action ENOSYS, Uros having no current directory; and
 * posix_spawnp() finds hello_world in the second directory of PATH.
 */
static int
spawn_probe_refusals(void)
{
	posix_spawn_file_actions_t fa;
	char	*argv[2];
	char	*envp[1];
	pid_t	pid = 0;
	int	st = 0, r;

	argv[0] = (char *)"hello_world";
	argv[1] = NULL;
	envp[0] = NULL;
	r = posix_spawn(&pid, "/musl_test_no_such_program", NULL, NULL, argv,
			envp);
	if (r != ENOENT)
		return r == 0 ? SPN_NOT_REFUSED : SPN_WRONG_ERRNO;
	(void)posix_spawn_file_actions_init(&fa);
	(void)posix_spawn_file_actions_addchdir_np(&fa, "/");
	r = posix_spawn(&pid, "/hello_world", &fa, NULL, argv, envp);
	(void)posix_spawn_file_actions_destroy(&fa);
	if (r == 0)
		(void)waitpid(pid, &st, 0);     /* what it started, reaped */
	if (r != ENOSYS)
		return r == 0 ? SPN_NOT_REFUSED : SPN_WRONG_ERRNO;
	(void)setenv("PATH", "/musl_test_nowhere:/", 1);
	if (posix_spawnp(&pid, "hello_world", NULL, NULL, argv, envp) != 0)
		return SPN_CALL_FAILED;
	if (waitpid(pid, &st, 0) != pid || !WIFEXITED(st) ||
	    WEXITSTATUS(st) != 0)
		return SPN_NOT_WAITED;
	return 0;
}

static void
arm_spawn_refusals(void)
{
	if (!program_is_there(62, SPN_PROG) || !program_is_there(62, "/hello_world"))
		return;
	spn_verdict(62, run_bounded(spawn_probe_refusals, 10),
		    "posix_spawn() of a program not there answered ENOENT to a "
		    "caller still running, a chdir action ENOSYS, and "
		    "posix_spawnp() found hello_world in PATH's second "
		    "directory, which exited 0",
		    "posix_spawn()'s refusals and posix_spawnp()'s search",
		    NULL, 0);
}

/*
 * ── [69] A pipe's end handed to a spawned child is the child's own (#1165) ─
 *
 * A shell starts each command of a pipeline with the pipe's ends handed to it
 * by dup2() actions, and closes its own copies at once.  pipe_server counts
 * an end's holders by their tokens, and the spawn handed the child the
 * caller's own token, as an exec hands its new image, which is the same
 * process: the caller's close of its copy then left the end held by nobody,
 * and the child lost it.  ush's second command ended with 127 before its
 * main(), its dup2() from a read end that was gone.  Here the caller hands a
 * child its read end on stdin, closes its own copy, and writes a line: the
 * write must find a reader, and the child must read the line.  SIGPIPE is
 * ignored in the arm's child, so that a refused write answers EPIPE.
 */
#define SPN_PIPE_LINE	"musl_test [69]: a line through the pipe\n"

static int
spawn_probe_pipe(void)
{
	posix_spawn_file_actions_t fa;
	char	*argv[4], *envp[1];
	pid_t	pid = 0;
	int	q[2], st = 0, wrong = 0, r;
	ssize_t	w;

	if (signal(SIGPIPE, SIG_IGN) == SIG_ERR || pipe(q) != 0)
		return SPN_SETUP;
	(void)posix_spawn_file_actions_init(&fa);
	(void)posix_spawn_file_actions_adddup2(&fa, q[0], 0);
	(void)posix_spawn_file_actions_addclose(&fa, q[0]);
	(void)posix_spawn_file_actions_addclose(&fa, q[1]);
	argv[0] = (char *)SPN_PROG;
	argv[1] = (char *)"spawn-child";
	argv[2] = (char *)"69";
	argv[3] = NULL;
	envp[0] = NULL;
	r = posix_spawn(&pid, SPN_PROG, &fa, NULL, argv, envp);
	(void)posix_spawn_file_actions_destroy(&fa);
	if (r != 0)
		return SPN_CALL_FAILED;
	(void)close(q[0]);		/* as a shell lets its copy go */
	w = write(q[1], SPN_PIPE_LINE, sizeof SPN_PIPE_LINE - 1);
	(void)close(q[1]);
	if (w != (ssize_t)(sizeof SPN_PIPE_LINE - 1))
		wrong |= SPN_B;
	if (waitpid(pid, &st, 0) != pid || !WIFEXITED(st))
		return SPN_NOT_WAITED;
	if (WEXITSTATUS(st) == SPN_ACTIONS_FAILED)
		return SPN_ACTIONS_FAILED;
	return wrong | WEXITSTATUS(st);
}

static void
arm_spawn_pipe(void)
{
	static const char *const bits[] = {
		"the child did not read the caller's line on its stdin",
		"the caller's write was refused once it had closed its copy: "
		"no reader left",
	};

	if (!program_is_there(69, SPN_PROG))
		return;
	spn_verdict(69, run_bounded(spawn_probe_pipe, 10),
		    "a pipe's read end handed to a spawned child stayed its own "
		    "once the caller closed its copy: the caller's line written, "
		    "and read by the child",
		    "a pipe's end handed to a spawned child", bits, 2);
}

/*
 * ── [83] A close-on-exec pipe's end reaches a spawned child by a dup2() ────
 *
 * That is how popen() hands the shell its pipe (#1204), and any program that
 * reads what its child writes and keeps the pipe from its other children.  The
 * end was not among what the child was handed, its dup2() failed, and it ended
 * with 127 before its main().  The disk has no /bin/sh for popen() itself to
 * run, so the arm takes its steps: a child writes on a pipe that is its stdout
 * by a dup2() from a close-on-exec end, and the caller reads that to its end;
 * another reads on its stdin what the caller writes, to its end; and each finds
 * closed the end that it was given by, and the other one.  And two
 * close-on-exec descriptors of one file, each dup2()'d in a third child, come
 * to one offset there, as [57]'s.
 */
#define SPN_POPEN_LINE	"musl_test (spawn child 83r): 0\n"

/* One child of `mode', its stdout or its stdin, `to', the pipe's end 1 or 0. */
static int
spawn_popen_one(const char *mode, int to)
{
	posix_spawn_file_actions_t fa;
	char	line[2 * sizeof SPN_POPEN_LINE], *argv[4], *envp[1];
	size_t	n = 0;
	ssize_t	k;
	pid_t	pid = 0;
	int	p[2], st = 0, wrong = 0, r;

	if (pipe2(p, O_CLOEXEC) != 0 ||
	    dup3(p[to], SPN_CLOEXEC_FD, O_CLOEXEC) != SPN_CLOEXEC_FD ||
	    dup3(p[!to], SPN_UNNAMED_FD, O_CLOEXEC) != SPN_UNNAMED_FD)
		return SPN_SETUP;
	(void)close(p[0]);
	(void)close(p[1]);
	(void)posix_spawn_file_actions_init(&fa);
	(void)posix_spawn_file_actions_adddup2(&fa, SPN_CLOEXEC_FD, to);
	argv[0] = (char *)SPN_PROG;
	argv[1] = (char *)"spawn-child";
	argv[2] = (char *)mode;
	argv[3] = NULL;
	envp[0] = NULL;
	r = posix_spawn(&pid, SPN_PROG, &fa, NULL, argv, envp);
	(void)posix_spawn_file_actions_destroy(&fa);
	if (r != 0)
		return SPN_CALL_FAILED;
	(void)close(SPN_CLOEXEC_FD);
	if (to == 1) {
		while (n < sizeof line &&
		       (k = read(SPN_UNNAMED_FD, line + n, sizeof line - n)) > 0)
			n += (size_t)k;
		if (n != sizeof SPN_POPEN_LINE - 1 ||
		    memcmp(line, SPN_POPEN_LINE, n) != 0)
			wrong = SPN_A;
	} else {
		k = write(SPN_UNNAMED_FD, SPN_PIPE_LINE,
			  sizeof SPN_PIPE_LINE - 1);
		if (k != (ssize_t)(sizeof SPN_PIPE_LINE - 1))
			wrong = SPN_C;
	}
	(void)close(SPN_UNNAMED_FD);
	if (waitpid(pid, &st, 0) != pid || !WIFEXITED(st))
		return SPN_NOT_WAITED;
	r = WEXITSTATUS(st);
	return r >= SPN_CALL_FAILED ? r : wrong | r;
}

static int
spawn_probe_popen(void)
{
	posix_spawn_file_actions_t fa;
	int	f, r;

	if (signal(SIGPIPE, SIG_IGN) == SIG_ERR ||
	    !spn_closed(SPN_CLOEXEC_FD) || !spn_closed(SPN_UNNAMED_FD) ||
	    !spn_closed(SPN_SELF_FD))
		return SPN_SETUP;
	r = spawn_popen_one("83r", 1);
	if (r == 0)
		r = spawn_popen_one("83w", 0);
	if (r != 0)
		return r;
	f = open(F_PATH, O_RDONLY);
	if (f < 0 || dup3(f, SPN_CLOEXEC_FD, O_CLOEXEC) != SPN_CLOEXEC_FD ||
	    dup3(f, SPN_SELF_FD, O_CLOEXEC) != SPN_SELF_FD)
		return SPN_SETUP;
	(void)close(f);
	(void)posix_spawn_file_actions_init(&fa);
	(void)posix_spawn_file_actions_adddup2(&fa, SPN_CLOEXEC_FD, SPN_OPEN_FD);
	(void)posix_spawn_file_actions_adddup2(&fa, SPN_SELF_FD, SPN_DUP_FD);
	r = spn_run("57", &fa, NULL);
	(void)posix_spawn_file_actions_destroy(&fa);
	return r != 0 && r < SPN_CALL_FAILED ? SPN_D : r;
}

static void
arm_spawn_popen(void)
{
	static const char *const bits[] = {
		"what the child wrote on its stdout did not come to the caller",
		"an end marked close-on-exec was open in a child",
		"what the caller wrote did not come to the child's stdin",
		"two close-on-exec descriptors of one file came to two offsets "
		"in the child",
	};

	if (!program_is_there(83, SPN_PROG) || !program_is_there(83, F_PATH))
		return;
	spn_verdict(83, run_bounded(spawn_probe_popen, 20),
		    "a spawned child wrote to its caller, and another read from "
		    "it, by a pipe that is close-on-exec, dup2()'d onto its "
		    "stdout or its stdin and closed there, and two close-on-exec "
		    "descriptors of one file came to one offset",
		    "popen()'s steps, posix_spawn() of a dup2() from a "
		    "close-on-exec pipe", bits, 4);
}

/*
 * ── [70] What a spawn cannot honour is refused, RESETIDS honoured (#1165) ─
 *
 * Uros has no current directory and no scheduling attributes a spawn could
 * set.  An fchdir action, as [62]'s chdir, and POSIX_SPAWN_SETSCHEDPARAM and
 * POSIX_SPAWN_SETSCHEDULER must each be refused with ENOSYS, starting
 * nothing.  POSIX_SPAWN_RESETIDS, with one user, has nothing to reset: the
 * spawn must start its program, which finds its effective ids its real ones.
 * POSIX_SPAWN_USEVFORK, a hint musl and glibc take and do nothing with, must
 * be taken too, and its spawn be as one without it.
 */
#define SPN_RESETIDS_CHILD	3	/* RESETIDS's child's bits, shifted */
#define SPN_USEVFORK		0x10	/* USEVFORK refused, or its child wrong */

/* 0 when posix_spawn() refuses with ENOSYS; what it started is reaped. */
static int
spn_refused(const posix_spawn_file_actions_t *fa,
	    const posix_spawnattr_t *attr)
{
	char	*argv[4], *envp[1];
	pid_t	pid = 0;
	int	st = 0, r;

	argv[0] = (char *)SPN_PROG;
	argv[1] = (char *)"spawn-child";
	argv[2] = (char *)"70";
	argv[3] = NULL;
	envp[0] = NULL;
	r = posix_spawn(&pid, SPN_PROG, fa, attr, argv, envp);
	if (r == 0)
		(void)waitpid(pid, &st, 0);
	return r != ENOSYS;
}

static int
spawn_probe_unhonoured(void)
{
	posix_spawn_file_actions_t fa;
	posix_spawnattr_t at;
	int	wrong = 0, r;

	(void)posix_spawn_file_actions_init(&fa);
	(void)posix_spawn_file_actions_addfchdir_np(&fa, 0);
	if (spn_refused(&fa, NULL))
		wrong |= SPN_A;
	(void)posix_spawn_file_actions_destroy(&fa);
	(void)posix_spawnattr_init(&at);
	(void)posix_spawnattr_setflags(&at, POSIX_SPAWN_SETSCHEDPARAM);
	if (spn_refused(NULL, &at))
		wrong |= SPN_B;
	(void)posix_spawnattr_setflags(&at, POSIX_SPAWN_SETSCHEDULER);
	if (spn_refused(NULL, &at))
		wrong |= SPN_C;
	(void)posix_spawnattr_setflags(&at, POSIX_SPAWN_RESETIDS);
	r = spn_run("70", NULL, &at);
	if (r >= SPN_CALL_FAILED) {
		(void)posix_spawnattr_destroy(&at);
		return r;
	}
	wrong |= r << SPN_RESETIDS_CHILD;
	if (posix_spawnattr_setflags(&at, POSIX_SPAWN_USEVFORK) != 0)
		r = SPN_CALL_FAILED;
	else
		r = spn_run("70", NULL, &at);
	(void)posix_spawnattr_destroy(&at);
	if (r == SPN_CALL_FAILED || (r != 0 && r < SPN_CALL_FAILED))
		wrong |= SPN_USEVFORK;
	else if (r != 0)
		return r;
	return wrong;
}

static void
arm_spawn_unhonoured(void)
{
	static const char *const bits[] = {
		"an fchdir action was not refused with ENOSYS",
		"POSIX_SPAWN_SETSCHEDPARAM was not refused with ENOSYS",
		"POSIX_SPAWN_SETSCHEDULER was not refused with ENOSYS",
		"POSIX_SPAWN_RESETIDS's child found its effective ids not its "
		"real ones",
		"POSIX_SPAWN_USEVFORK was refused, or its child found its "
		"effective ids not its real ones",
	};

	if (!program_is_there(70, SPN_PROG))
		return;
	spn_verdict(70, run_bounded(spawn_probe_unhonoured, 10),
		    "an fchdir action, POSIX_SPAWN_SETSCHEDPARAM and "
		    "POSIX_SPAWN_SETSCHEDULER each refused with ENOSYS, and "
		    "POSIX_SPAWN_RESETIDS's child started, its effective ids its "
		    "real ones, as POSIX_SPAWN_USEVFORK's, which changes nothing",
		    "what a spawn cannot honour, and POSIX_SPAWN_RESETIDS and "
		    "POSIX_SPAWN_USEVFORK", bits, 5);
}

/*
 * ── [71] A program that cannot be loaded is refused with ENOEXEC (#1165) ──
 *
 * [51] asks execve() for an i386 program, and for an x86-64 one whose dynamic
 * linker is i386.  posix_spawn() must refuse both as execve() does, with
 * ENOEXEC, to a caller still running, and start nothing; posix_spawnp() must
 * end its search of PATH at the first and say so, as execvp() does, and not
 * go on to a later directory.
 */
static int
spawn_probe_enoexec(void)
{
	char	*argv[2], *envp[1];
	pid_t	pid = 0;
	int	st = 0, wrong = 0, r;

	argv[0] = (char *)"probe";
	argv[1] = NULL;
	envp[0] = NULL;
	r = posix_spawn(&pid, "/elf32_probe", NULL, NULL, argv, envp);
	if (r == 0)
		(void)waitpid(pid, &st, 0);
	if (r != ENOEXEC)
		wrong |= SPN_A;
	r = posix_spawn(&pid, "/interp_probe", NULL, NULL, argv, envp);
	if (r == 0)
		(void)waitpid(pid, &st, 0);
	if (r != ENOEXEC)
		wrong |= SPN_B;
	(void)setenv("PATH", "/musl_test_nowhere:/:/musl_test_nowhere_after", 1);
	r = posix_spawnp(&pid, "elf32_probe", NULL, NULL, argv, envp);
	if (r == 0)
		(void)waitpid(pid, &st, 0);
	if (r != ENOEXEC)
		wrong |= SPN_C;
	if (waitpid(-1, &st, WNOHANG) != -1 || errno != ECHILD)
		wrong |= SPN_C << 1;
	return wrong;
}

static void
arm_spawn_enoexec(void)
{
	static const char *const bits[] = {
		"posix_spawn() of /elf32_probe, an i386 program, did not answer "
		"ENOEXEC",
		"posix_spawn() of /interp_probe, its dynamic linker i386, did not "
		"answer ENOEXEC",
		"posix_spawnp() of elf32_probe did not end its search with "
		"ENOEXEC",
		"a child was left to the caller",
	};

	if (!program_is_there(71, "/elf32_probe") ||
	    !program_is_there(71, "/interp_probe"))
		return;
	spn_verdict(71, run_bounded(spawn_probe_enoexec, 10),
		    "posix_spawn() of an i386 program and of one whose dynamic "
		    "linker is i386 each answered ENOEXEC to a caller still "
		    "running, posix_spawnp() ended its search there with ENOEXEC, "
		    "and no child was left",
		    "programs that cannot be loaded", bits, 4);
}

/*
 * ── a thread that is aborted makes its threads all the same (#1192) ──
 *
 * pthread_create() sets the state of the thread it has made, which can be
 * still on its way to where it waits to be resumed.  Aborted as it waits for
 * it, the one that makes it is told KERN_ABORTED since #1192, and asks again.
 * Here a thread is aborted over and over as it makes others, which stay until
 * it has done.  act_test [66] asks the same of libpthreads', and says why the
 * new threads' priority is the worse, and why the time between two aborts is
 * not always the same, nor none.
 *
 * Beside a task that never sleeps the naps can be spent at one processor with
 * none of the new threads run (#1223).  Then the maker is left alone, for half
 * a second with nothing else changed, and after that they have the priority
 * they would have had: if it makes the rest, and no processor was idle before
 * that, the arm is not asked, as [66] there, which says what the half second is
 * for.
 *
 * The calls are libmach's, whose headers are not a musl program's.
 */
extern unsigned	mach_thread_self(void);
extern int	thread_abort(unsigned thread);
extern int	mach_port_deallocate(unsigned task, unsigned name);
extern int	syscall_thread_switch(unsigned thread, int option, unsigned ms);
extern unsigned	mach_task_self(void);
extern int	task_info(unsigned task, int flavor, int *info, unsigned *count);
extern int	task_policy(unsigned task, int policy, int *base, unsigned count,
			    int set_limit, int change);
extern unsigned	mach_host_self(void);
extern int	host_processor_info(unsigned host, int flavor, unsigned *cpus,
				    int *info, unsigned *count);

#define AM_TIMESHARE_BASE	10	/* TASK_SCHED_TIMESHARE_INFO */
#define AM_TIMESHARE		1	/* POLICY_TIMESHARE */
#define AM_CPU_LOAD		2	/* PROCESSOR_CPU_LOAD_INFO */
#define AM_CPU_STATES		4	/* CPU_STATE_MAX: what it counts, */
#define AM_CPU_IDLE		3	/* CPU_STATE_IDLE: the last */
#define AM_INFO_MAX		512	/* PROCESSOR_INFO_ARRAY_MAX */

#define AM_THREADS	64
#define AM_STEPS	32	/* times between two aborts, each longer */
#define AM_SPIN		250	/* by so many turns of a loop */
#define AM_NAP		1024	/* aborts between two naps, which let all run */
#define AM_NAPS		1000	/* the patience, counted and not timed (#1009) */
#define AM_PRIORITY	28	/* the new threads' */
#define AM_QUIET_MS	500	/* not aborted, and nothing else changed */
#define AM_ALONE_MS	10000	/* and the maker's after that */
#define AM_IDLE_MS	100	/* in all: act_test's ACT_IDLE_MS */

static volatile unsigned	am_maker;
static volatile int		am_start, am_made, am_error, am_done, am_go;
static pthread_t		am_thread[AM_THREADS];

static void *
am_waits(void *arg)
{
	while (!am_go)
		nap_ms(10);
	return arg;
}

static void *
am_makes(void *arg)
{
	int	r;

	am_maker = mach_thread_self();
	while (!am_start)
		nap_ms(1);
	while (am_made < AM_THREADS) {
		r = pthread_create(&am_thread[am_made], NULL, am_waits, NULL);
		if (r != 0) {
			am_error = r;
			break;
		}
		am_made++;
	}
	am_done = 1;
	return arg;
}

/*
 * What the processors did, in ticks, read twice to say for how long they were
 * idle in between (#1223), as act_test's act_idle_was() does for its [66].
 */
struct am_ticks {
	unsigned	idle, all, cpus;	/* 0 if refused */
	long long	at_ms;
};

static void
am_ticks_read(struct am_ticks *t)
{
	int		cpu[AM_INFO_MAX];
	unsigned	host = mach_host_self(), cpus = 0, n = AM_INFO_MAX, i;

	memset(t, 0, sizeof *t);
	t->at_ms = mono_ms();
	if (host_processor_info(host, AM_CPU_LOAD, &cpus, cpu, &n) == 0 &&
	    n == cpus * AM_CPU_STATES) {
		t->cpus = cpus;
		for (i = 0; i < n; i++) {
			t->all += (unsigned)cpu[i];
			if (i % AM_CPU_STATES == AM_CPU_IDLE)
				t->idle += (unsigned)cpu[i];
		}
	}
	(void)mach_port_deallocate(mach_task_self(), host);
}

/* The ms they were idle between the two, of *of; or -1. */
static long long
am_idle_ms(const struct am_ticks *a, const struct am_ticks *b, long long *of)
{
	unsigned	all = b->all - a->all;

	*of = (b->at_ms - a->at_ms) * b->cpus;
	if (a->cpus == 0 || b->cpus == 0 || all == 0)
		return -1;
	return *of * (b->idle - a->idle) / all;
}

static void
arm_aborted_maker(void)
{
	pthread_t	maker;
	struct mt_window w;
	struct am_ticks	before, after;
	unsigned	aborts = 0, naps = 0, round, n = 1;
	volatile unsigned spin;
	int		i, rc, kr, was = 0, worse = AM_PRIORITY, spent, made;
	long long	idle, of, quiet;
	char		how[96], said[256];

	kr = task_info(mach_task_self(), AM_TIMESHARE_BASE, &was, &n);
	rc = pthread_create(&maker, NULL, am_makes, NULL);
	if (kr != 0 || rc != 0) {
		verdict(72, 0, "task_info() said 0x%x, pthread_create %d", kr,
			rc);
		return;
	}
	for (; am_maker == 0 && naps < AM_NAPS; naps++)
		nap_ms(1);
	/* Of the threads made from now on. */
	kr = task_policy(mach_task_self(), AM_TIMESHARE, &worse, 1, 0, 0);
	am_ticks_read(&before);
	am_start = 1;
	for (round = 1, naps = 0; !am_done && naps < AM_NAPS; round++) {
		if (thread_abort(am_maker) == 0)
			aborts++;
		if (round % AM_NAP == 0) {
			nap_ms(1);
			naps++;
		}
		for (spin = round % AM_STEPS * AM_SPIN; spin > 0; spin--)
			continue;
		(void)syscall_thread_switch(round % 8 == 0 ? am_maker : 0, 0, 0);
	}
	spent = !am_done;
	mt_window_start(&w, 10);
	while (!am_done && !mt_window_spent(&w, AM_QUIET_MS))
		mt_window_pause(&w);
	quiet = mt_window_ms(&w);
	made = am_made;
	am_ticks_read(&after);
	idle = am_idle_ms(&before, &after, &of);
	/* Of those it has made as well: each is waited for below. */
	rc = task_policy(mach_task_self(), AM_TIMESHARE, &was, 1, 0, 1);
	mt_window_start(&w, 10);
	while (!am_done && !mt_window_spent(&w, AM_ALONE_MS))
		mt_window_pause(&w);
	am_go = 1;
	if (!am_done) {
		verdict(72, 0, "a thread aborted %u times had made %d of %d "
			"threads, and %d when it had been left alone for %lld "
			"ms", aborts, made, AM_THREADS, am_made,
			quiet + mt_window_ms(&w));
		return;
	}
	(void)pthread_join(maker, NULL);
	for (i = 0; i < am_made; i++)
		(void)pthread_join(am_thread[i], NULL);
	(void)mach_port_deallocate(mach_task_self(), am_maker);
	if (am_made != AM_THREADS)
		verdict(72, 0, "a thread aborted %u times made %d threads, and "
			"pthread_create() said %d of the next", aborts, am_made,
			am_error);
	else if (kr != 0 || rc != 0)
		verdict(72, 0, "task_policy() said 0x%x and 0x%x", kr, rc);
	else if (!spent)
		verdict(72, 1, "a thread aborted %u times as it made %d threads "
			"made them all", aborts, am_made);
	else {
		if (idle < 0)
			snprintf(how, sizeof how, "whether a processor was "
				 "idle was not told");
		else
			snprintf(how, sizeof how, "the processors were idle "
				 "for %lld ms of %lld", idle, of);
		snprintf(said, sizeof said, "a thread aborted %u times had "
			 "made %d of %d threads after %lld ms, the last %lld "
			 "of them left alone; %s%s", aborts, made, AM_THREADS,
			 after.at_ms - before.at_ms, quiet, how,
			 made == AM_THREADS ? "" :
			 "; it made the rest at this program's priority");
		if (idle >= 0 && idle < AM_IDLE_MS)
			not_asked(72, said);
		else
			verdict(72, 0, "%s", said);
	}
}

/*
 * The program [57]-[61], [69] and [70] spawn: "spawn-child" and the arm,
 * looking at what it was handed and exiting with a bit for each thing wrong,
 * 0 for none.
 */
static int
as_spawn_child(const char *mode)
{
	unsigned char	want[2 * DUP_READ], got[2 * DUP_READ];
	struct sigaction sa;
	sigset_t	cur;
	int		wrong = 0;

	if (strcmp(mode, "57") == 0) {
		if (!spn_head(want, sizeof want))
			return SPN_A | SPN_B;
		if (read(SPN_OPEN_FD, got, DUP_READ) != DUP_READ ||
		    memcmp(got, want, DUP_READ) != 0)
			wrong |= SPN_A;
		if (read(SPN_DUP_FD, got + DUP_READ, DUP_READ) != DUP_READ ||
		    memcmp(got + DUP_READ, want + DUP_READ, DUP_READ) != 0)
			wrong |= SPN_B;
		if (!spn_closed(SPN_HELD_FD))
			wrong |= SPN_C;
	} else if (strcmp(mode, "58") == 0) {
		if (!spn_head(want, DUP_READ) ||
		    read(SPN_TO_FD, got, DUP_READ) != DUP_READ ||
		    memcmp(got, want, DUP_READ) != 0)
			wrong |= SPN_A;
		if (!spn_closed(SPN_CLOEXEC_FD))
			wrong |= SPN_B;
		if (!spn_closed(SPN_UNNAMED_FD))
			wrong |= SPN_C;
		if (!spn_head(want, DUP_READ) ||
		    read(SPN_SELF_FD, got, DUP_READ) != DUP_READ ||
		    memcmp(got, want, DUP_READ) != 0)
			wrong |= SPN_D;
	} else if (strcmp(mode, "58b") == 0) {
		if (!spn_closed(SPN_SELF_FD))
			wrong |= SPN_A;
	} else if (strcmp(mode, "59a") == 0 || strcmp(mode, "59b") == 0) {
		int	usr1 = mode[2] == 'b';

		(void)sigprocmask(SIG_BLOCK, NULL, &cur);
		if (!sigismember(&cur, usr1 ? SIGUSR1 : SIGUSR2))
			wrong |= SPN_A;
		if (sigismember(&cur, usr1 ? SIGUSR2 : SIGUSR1))
			wrong |= SPN_B;
	} else if (strcmp(mode, "60") == 0) {
		if (sigaction(SIGUSR1, NULL, &sa) != 0 ||
		    sa.sa_handler != SIG_IGN)
			wrong |= SPN_A;
		if (sigaction(SIGUSR2, NULL, &sa) != 0 ||
		    sa.sa_handler != SIG_DFL)
			wrong |= SPN_B;
		if (sigaction(SIGTERM, NULL, &sa) != 0 ||
		    sa.sa_handler != SIG_DFL)
			wrong |= SPN_C;
	} else if (strcmp(mode, "69") == 0 || strcmp(mode, "83w") == 0) {
		char	line[sizeof SPN_PIPE_LINE];
		size_t	n = 0;
		ssize_t	k;

		while (n < sizeof line - 1 &&
		       (k = read(0, line + n, sizeof line - 1 - n)) > 0)
			n += (size_t)k;
		line[n] = '\0';
		if (strcmp(line, SPN_PIPE_LINE) != 0)
			wrong |= mode[0] == '6' ? SPN_A : SPN_C;
		/* [83]: to its end, which comes if no end is left open here */
		if (mode[0] == '8' && read(0, line, 1) != 0)
			wrong |= SPN_C;
		if (mode[0] == '8' && (!spn_closed(SPN_CLOEXEC_FD) ||
				       !spn_closed(SPN_UNNAMED_FD)))
			wrong |= SPN_B;
	} else if (strcmp(mode, "83r") == 0) {
		if (!spn_closed(SPN_CLOEXEC_FD) || !spn_closed(SPN_UNNAMED_FD))
			wrong |= SPN_B;
	} else if (strcmp(mode, "70") == 0) {
		if (getuid() != geteuid() || getgid() != getegid())
			wrong |= SPN_A;
	} else if (strcmp(mode, "61a") == 0) {
		if (getpgrp() != getpid())
			wrong |= SPN_A;
	} else if (strcmp(mode, "61b") == 0) {
		if (getsid(0) != getpid())
			wrong |= SPN_A;
		if (getpgrp() != getpid())
			wrong |= SPN_B;
	} else {
		wrong = SPN_A | SPN_B | SPN_C;
	}
	printf("musl_test (spawn child %s): %d\n", mode, wrong);
	return wrong;
}

/*
 * ── [63] A fork child keeps its parent's signal actions and mask (#1169) ──
 *
 * POSIX has a fork child keep its parent's signal dispositions, and the mask
 * of the thread that called fork().  libposix-uros's child ran
 * __uros_signals_init() again, as a new process does, and that sets every
 * signal to SIG_DFL and empties the mask.  A child catches SIGUSR1, ignores
 * SIGUSR2 and blocks SIGALRM, and forks; its own child reads the three back
 * as it starts, and answers a bit for each it found otherwise.
 */
#define FS_CAUGHT	1	/* SIGUSR1's handler not the parent's */
#define FS_IGNORED	2	/* SIGUSR2 not ignored */
#define FS_BLOCKED	4	/* SIGALRM not blocked */
#define FS_SETUP	8	/* the parent's sigaction() or sigprocmask() refused */
#define FS_NO_EXIT	16	/* the child's end was not an exit */

static void
fs_handler(int signo)
{
	(void)signo;
}

static int
fork_signals_run(void)
{
	struct sigaction	sa, got;
	sigset_t		s, cur;
	pid_t			c;
	int			st = 0, wrong = 0;

	memset(&sa, 0, sizeof sa);
	sa.sa_handler = fs_handler;
	sigemptyset(&s);
	sigaddset(&s, SIGALRM);
	if (sigaction(SIGUSR1, &sa, NULL) != 0 ||
	    signal(SIGUSR2, SIG_IGN) == SIG_ERR ||
	    sigprocmask(SIG_BLOCK, &s, NULL) != 0)
		return FS_SETUP;
	c = fork();
	if (c < 0)
		return fork_refused_status();
	if (c == 0) {
		if (sigaction(SIGUSR1, NULL, &got) != 0 ||
		    got.sa_handler != fs_handler)
			wrong |= FS_CAUGHT;
		if (sigaction(SIGUSR2, NULL, &got) != 0 ||
		    got.sa_handler != SIG_IGN)
			wrong |= FS_IGNORED;
		if (sigprocmask(SIG_BLOCK, NULL, &cur) != 0 ||
		    !sigismember(&cur, SIGALRM))
			wrong |= FS_BLOCKED;
		_exit(wrong);
	}
	if (waitpid(c, &st, 0) != c || !WIFEXITED(st))
		return FS_NO_EXIT;
	return WEXITSTATUS(st);
}

static void
arm_fork_signals(void)
{
	int	r = run_bounded(fork_signals_run, 30);

	if (bounded_fork_refused(63, r))
		return;
	verdict(63, r == 0, "a fork child of a process that catches SIGUSR1, "
		"ignores SIGUSR2 and blocks SIGALRM answered %d%s%s%s%s%s%s", r,
		/* not judged here (#839) */
		r == 0 ? ": it found all three as its parent had them" : "",
		r < 0 ? ": it did not end in 30 s" : "",
		r > 0 && (r & FS_CAUGHT) ? "; SIGUSR1's handler NOT kept" : "",
		r > 0 && (r & FS_IGNORED) ? "; SIGUSR2 NOT kept ignored" : "",
		r > 0 && (r & FS_BLOCKED) ? "; SIGALRM NOT kept blocked" : "",
		r > 0 && (r & (FS_SETUP | FS_NO_EXIT))
		? "; the parent's setup or the child's exit FAILED" : "");
}

/*
 * ── [64] An exec'd image keeps the ignored signals, the mask and the pending
 *    signals (#1169) ──
 *
 * POSIX has an exec keep ignored each signal its caller ignored, put each it
 * caught back to its default, and keep the calling thread's mask and the
 * signals pending.  An exec'd image ran __uros_signals_init() from scratch:
 * every signal at SIG_DFL, the mask empty and nothing pending.  A child
 * catches SIGUSR1, ignores SIGUSR2, blocks SIGALRM and SIGURG and raises
 * SIGURG, and execs this program, which reads the four back.  The pending one
 * is SIGURG, whose default ignores it: an image that kept the pending signals
 * and not the mask takes it at once, where a pending SIGALRM would end it.
 * The image sends itself SIGWINCH, whose default ignores it too, before it
 * reads its pending signals: its signal thread then looks at them again, and
 * would deliver SIGURG if it counted the image's thread one that has it
 * unblocked.
 */
#define ES_CAUGHT	1	/* SIGUSR1 not back at its default */
#define ES_IGNORED	2	/* SIGUSR2 not kept ignored */
#define ES_BLOCKED	4	/* SIGALRM not kept blocked */
#define ES_SETUP	8	/* the child's sigaction(), raise() or sigprocmask() refused */
#define ES_EXEC		16	/* the execve() came back */
#define ES_PENDING	32	/* SIGURG not kept pending */

static volatile sig_atomic_t	es_caught;

static void
es_handler(int signo)
{
	(void)signo;
	es_caught++;
}

static int
exec_signals_run(void)
{
	struct sigaction	sa;
	sigset_t		s, p;
	char			*argv[3], *envp[1];

	memset(&sa, 0, sizeof sa);
	sa.sa_handler = es_handler;
	sigemptyset(&s);
	sigaddset(&s, SIGALRM);
	sigaddset(&s, SIGURG);
	if (sigaction(SIGUSR1, &sa, NULL) != 0 ||
	    signal(SIGUSR2, SIG_IGN) == SIG_ERR ||
	    raise(SIGUSR1) != 0 || es_caught != 1 ||
	    sigprocmask(SIG_BLOCK, &s, NULL) != 0 ||
	    raise(SIGURG) != 0 || sigpending(&p) != 0 ||
	    !sigismember(&p, SIGURG))
		return ES_SETUP;
	argv[0] = (char *)"/musl_test";
	argv[1] = (char *)"exec-signals";
	argv[2] = NULL;
	envp[0] = NULL;
	(void)execve(argv[0], argv, envp);
	return ES_EXEC;
}

/* [64]'s image: what the exec left it, a bit for each thing otherwise. */
static int
as_exec_signals_child(void)
{
	struct sigaction	got;
	sigset_t		cur, p;
	int			wrong = 0;

	if (sigaction(SIGUSR1, NULL, &got) != 0 || got.sa_handler != SIG_DFL)
		wrong |= ES_CAUGHT;
	if (sigaction(SIGUSR2, NULL, &got) != 0 || got.sa_handler != SIG_IGN)
		wrong |= ES_IGNORED;
	if (sigprocmask(SIG_BLOCK, NULL, &cur) != 0 ||
	    !sigismember(&cur, SIGALRM))
		wrong |= ES_BLOCKED;
	(void)raise(SIGWINCH);
	if (sigpending(&p) != 0 || !sigismember(&p, SIGURG))
		wrong |= ES_PENDING;
	return wrong;
}

static void
arm_exec_signals(void)
{
	int	r;

	if (!program_is_there(64, "/musl_test"))
		return;
	r = run_bounded(exec_signals_run, 30);
	if (bounded_fork_refused(64, r))
		return;
	verdict(64, r == 0, "an image exec'd after catching SIGUSR1, ignoring "
		"SIGUSR2 and blocking SIGALRM, SIGURG pending, answered "
		"%d%s%s%s%s%s%s%s", r,
		/* not judged here (#839) */
		r == 0 ? ": SIGUSR1 at its default, SIGUSR2 ignored, SIGALRM "
		"blocked, SIGURG pending" : "",
		r < 0 ? ": it did not end in 30 s" : "",
		r > 0 && (r & ES_CAUGHT) ? "; SIGUSR1 NOT at its default" : "",
		r > 0 && (r & ES_IGNORED) ? "; SIGUSR2 NOT kept ignored" : "",
		r > 0 && (r & ES_BLOCKED) ? "; SIGALRM NOT kept blocked" : "",
		r > 0 && (r & ES_PENDING) ? "; SIGURG NOT pending" : "",
		r > 0 && (r & (ES_SETUP | ES_EXEC))
		? "; setup or exec FAILED" : "");
}

/*
 * ── [73] A signal sent to a process in its execve reaches its new image
 *    (#1200) ──
 *
 * POSIX has an exec keep the signals pending, and the call read them as it
 * began.  One that came after that, as the new image was loaded and until the
 * process's pid named it, stayed with the old image: kill() had said that it was
 * sent, and nobody took it.  A process blocks a dozen signals and execs this
 * program, and another sends them to it meanwhile, 20 ms apart; each that kill()
 * says is sent goes down a pipe after.  The image finds there which they were,
 * and each must be pending.
 */
#define EL_IN		20	/* the pipe's read end, in the image */
#define EL_SETUP	32	/* the pipe or the mask refused */
#define EL_EXEC		33	/* the execve() came back */
#define EL_NONE		34	/* none was sent */
#define EL_READ		35	/* the image could not read which were sent */

static const unsigned char	el_signals[] = {
	SIGHUP, SIGINT, SIGQUIT, SIGUSR1, SIGUSR2, SIGALRM, SIGTERM, SIGXCPU,
	SIGXFSZ, SIGVTALRM, SIGPROF, SIGIO,
};

static void
el_mask(sigset_t *s)
{
	sigemptyset(s);
	for (unsigned i = 0; i < sizeof el_signals; i++)
		sigaddset(s, el_signals[i]);
}

static void
el_sender(pid_t to, int out)
{
	for (unsigned i = 0; i < sizeof el_signals; i++) {
		if (kill(to, el_signals[i]) != 0 ||
		    write(out, &el_signals[i], 1) != 1)
			break;
		nap_ms(20);
	}
}

static int
exec_late_run(void)
{
	pid_t		self = getpid(), sender;
	sigset_t	s;
	char		*argv[3], *envp[1];
	int		p[2];

	el_mask(&s);
	/* The write end goes with this image, and the reader comes to its end
	 * once the sender has ended. */
	if (pipe2(p, O_CLOEXEC) != 0 || dup2(p[0], EL_IN) != EL_IN ||
	    sigprocmask(SIG_BLOCK, &s, NULL) != 0)
		return EL_SETUP;
	sender = fork();
	if (sender < 0)
		return fork_refused_status();
	if (sender == 0) {
		el_sender(self, p[1]);
		_exit(0);
	}
	argv[0] = (char *)"/musl_test";
	argv[1] = (char *)"exec-late";
	argv[2] = NULL;
	envp[0] = NULL;
	(void)execve(argv[0], argv, envp);
	return EL_EXEC;
}

/* [73]'s image: how many of the signals sent to it are not pending. */
static int
as_exec_late_child(void)
{
	unsigned char	sent[sizeof el_signals];
	sigset_t	p;
	ssize_t		n = 0, got;
	int		lost = 0;

	while ((size_t)n < sizeof sent &&
	       (got = read(EL_IN, sent + n, sizeof sent - (size_t)n)) != 0) {
		if (got < 0)
			return EL_READ;
		n += got;
	}
	(void)waitpid(-1, NULL, 0);		/* the sender */
	if (sigpending(&p) != 0)
		return EL_READ;
	if (n == 0)
		return EL_NONE;
	for (ssize_t i = 0; i < n; i++)
		if (!sigismember(&p, sent[i]))
			lost++;
	return lost;
}

static void
arm_exec_late(void)
{
	int	r;

	if (!program_is_there(73, "/musl_test"))
		return;
	r = run_bounded(exec_late_run, 30);
	if (bounded_fork_refused(73, r))
		return;
	verdict(73, r == 0, "a process sent signals that it blocks as it exec'd "
		"answered %d%s%s%s%s", r,
		/* not judged here (#839) */
		r == 0 ? ": each that kill() said was sent is pending in its "
		"new image" : "",
		r < 0 ? ": it did not end in 30 s" : "",
		r > 0 && r <= (int)sizeof el_signals
		? ": so many of them are LOST" : "",
		r > (int)sizeof el_signals ? ": it could NOT be asked" : "");
}

/*
 * ── [74] A signal sent to a child as fork() returns finds what its parent
 *    left it (#1201) ──
 *
 * POSIX has a fork child keep its parent's dispositions and mask, from its
 * first instruction.  proc_server sends a signal on to the port that the
 * child's libposix-uros makes as it starts, and took the signal's default
 * action while there was none: a child that ignores a signal, catches it or
 * blocks it was ended by one that came right after the fork.  The runner
 * ignores SIGUSR2, catches SIGUSR1 and blocks SIGALRM, and sends each to a
 * child of its own as soon as it has the pid; the child is told then, and
 * answers what came of it.  Ten times over, for a child may have its port by
 * then.  And it sends SIGTERM, at its default, to a child of _Fork()'s, which
 * has no signal thread and will not have one: it must end, for _Fork() blocks
 * every signal as it makes the child, and gives the mask back.
 */
#define FE_KILLED	100	/* and the signal: the child was ended by it */
#define FE_CAUGHT	1	/* its handler did not run in the child */
#define FE_PENDING	2	/* it is not pending in the child */
#define FE_OUTLIVED	3	/* _Fork()'s child went on after a SIGTERM */
#define FE_SETUP	4	/* a call refused */
#define FE_TIMES	10

static volatile sig_atomic_t	fe_ran;

static void
fe_handler(int signo)
{
	(void)signo;
	fe_ran = 1;
}

/* What `signo', sent to a child as fork() returns, comes to: 0, or an FE_*. */
static int
fe_one(int signo)
{
	struct mt_window	w;
	sigset_t		p;
	pid_t			c;
	int			go[2], st = 0;
	char			b = 'g';

	if (pipe(go) != 0)
		return FE_SETUP;
	c = fork();
	if (c < 0)
		return fork_refused_status();
	if (c == 0) {
		if (read(go[0], &b, 1) != 1)
			_exit(FE_SETUP);
		if (signo == SIGUSR1) {
			mt_window_start(&w, 10);
			while (!fe_ran && !mt_window_spent(&w, 5000))
				mt_window_pause(&w);
			_exit(fe_ran ? 0 : FE_CAUGHT);
		}
		if (signo == SIGALRM)
			_exit(sigpending(&p) == 0 && sigismember(&p, signo)
			      ? 0 : FE_PENDING);
		_exit(0);
	}
	(void)kill(c, signo);
	(void)write(go[1], &b, 1);
	if (waitpid(c, &st, 0) != c)
		return FE_SETUP;
	(void)close(go[0]);
	(void)close(go[1]);
	return WIFSIGNALED(st) ? FE_KILLED + WTERMSIG(st) : WEXITSTATUS(st);
}

/* A SIGTERM to a child of _Fork()'s: 0 if it ended it, or an FE_*. */
static int
fe_bare(void)
{
	struct mt_window	w;
	pid_t			c = _Fork(), got = 0;
	int			st = 0;

	if (c < 0)
		return fork_refused_status();
	mt_window_start(&w, 10);
	if (c == 0)
		for (;;)
			mt_window_pause(&w);
	(void)kill(c, SIGTERM);
	while (got == 0 && !mt_window_spent(&w, 5000)) {
		got = waitpid(c, &st, WNOHANG);
		if (got == 0)
			mt_window_pause(&w);
	}
	if (got == 0) {
		(void)kill(c, SIGKILL);
		(void)waitpid(c, &st, 0);
		return FE_OUTLIVED;
	}
	return got == c && WIFSIGNALED(st) && WTERMSIG(st) == SIGTERM ? 0 :
	       FE_SETUP;
}

static int
fork_early_run(void)
{
	struct sigaction	sa;
	sigset_t		s;
	int			r = 0;

	memset(&sa, 0, sizeof sa);
	sa.sa_handler = fe_handler;
	sigemptyset(&s);
	sigaddset(&s, SIGALRM);
	if (sigaction(SIGUSR1, &sa, NULL) != 0 ||
	    signal(SIGUSR2, SIG_IGN) == SIG_ERR ||
	    sigprocmask(SIG_BLOCK, &s, NULL) != 0)
		return FE_SETUP;
	for (int i = 0; r == 0 && i < FE_TIMES; i++)
		if ((r = fe_one(SIGUSR2)) == 0 && (r = fe_one(SIGUSR1)) == 0)
			r = fe_one(SIGALRM);
	return r != 0 ? r : fe_bare();
}

/* What [74] and [75] say of an answer that is not 0. */
static const char *
fe_says(int r)
{
	switch (r) {
	case 0:				return "";
	case FE_KILLED + SIGUSR1:	return ": SIGUSR1, caught, killed it";
	case FE_KILLED + SIGUSR2:	return ": SIGUSR2, ignored, killed it";
	case FE_KILLED + SIGALRM:	return ": SIGALRM, blocked, killed it";
	case FE_CAUGHT:			return ": SIGUSR1's handler did not run";
	case FE_PENDING:		return ": SIGALRM, blocked, is lost";
	case FE_OUTLIVED:		return ": SIGTERM did not end _Fork()'s";
	}
	return r < 0 ? ": it did not end in 30 s" : ": it could not be asked";
}

static void
arm_fork_early(void)
{
	int	r = run_bounded(fork_early_run, 30);

	if (bounded_fork_refused(74, r))
		return;
	verdict(74, r == 0, "%d children, each sent a signal as fork() returned, "
		"answered %d%s%s", 3 * FE_TIMES + 1, r,
		r == 0 ? ": one ignored did nothing, one caught ran its "
		"handler, one blocked waited, and one at its default ended "
		"_Fork()'s" : "", fe_says(r));
}

/*
 * ── [75] And a signal sent as a new image starts finds what its exec left it
 *    (#1201) ──
 *
 * The same between an exec's hand-off of the pid and the port of the new
 * image, which keeps the signals ignored and the mask.  A child ignores SIGUSR2
 * and blocks SIGALRM, says so and execs this program, and its parent sends it
 * both over and over until the image says that it runs, and tells it so.  The
 * image looks then, and not before: on a busy host the parent may have sent
 * none yet as it runs, and the exec is asked for again until it had.
 */
#define EE_OUT		21	/* what they say goes here, the child and its image */
#define EE_IN		22	/* the parent's word to the image comes here */
#define EE_TRIES	10

/*
 * #1172: proc_server sent each signal as a message on its process's port, on
 * its one thread and with no timeout, and waited there for good once the port
 * of one that takes none was full: stopped, or in its execve().  No fork, kill
 * or wait of the system had an answer then, run_bounded()'s among them, and no
 * arm said a word.  So [75] and [76], which send that many, have a thread that
 * says it, and asks proc_server nothing.
 */
static int		sw_arm;
static volatile int	sw_over;

static void *
sw_thread(void *arg)
{
	struct mt_window	w;

	(void)arg;
	mt_window_start(&w, 50);
	while (!sw_over && !mt_window_over(&w, 25000))
		mt_window_pause(&w);
	if (!sw_over) {
		printf("musl_test: [%d] WRONG -- 25 s after its first signal "
		       "was sent proc_server has yet to answer: it waits for "
		       "room on a port (#1172)\n", sw_arm);
		fflush(stdout);
	}
	return NULL;
}

static int
server_watched(int arm)
{
	pthread_t	th;

	sw_arm = arm;
	return pthread_create(&th, NULL, sw_thread, NULL) == 0;
}

/*
 * Send `c' SIGUSR2 and SIGALRM over and over until its image says on `from' that
 * it runs, and tell it on `to' that it has been sent both.  What became of it, 0
 * or an FE_*; *early is set if they were sent before it ran.
 */
static int
ee_send(pid_t c, int from, int to, int *early)
{
	int	st = 0, runs;
	char	b = 's';

	do {
		(void)kill(c, SIGUSR2);
		(void)kill(c, SIGALRM);
		runs = read(from, &b, 1) == 1;
		if (!runs)
			*early = 1;
	} while (!runs && waitpid(c, &st, WNOHANG) == 0);
	if (runs && (write(to, &b, 1) != 1 || waitpid(c, &st, 0) != c))
		return FE_SETUP;
	return WIFSIGNALED(st) ? FE_KILLED + WTERMSIG(st) : WEXITSTATUS(st);
}

static int
exec_early_one(int *early)
{
	sigset_t	s;
	pid_t		c;
	int		p[2], go[2], st = 0, r = FE_SETUP;
	char		b, *argv[3], *envp[1];

	if (pipe2(p, O_NONBLOCK) != 0 || pipe2(go, O_NONBLOCK) != 0)
		return FE_SETUP;
	c = fork();
	if (c < 0)
		return fork_refused_status();
	if (c == 0) {
		sigemptyset(&s);
		sigaddset(&s, SIGALRM);
		if (dup2(p[1], EE_OUT) != EE_OUT || dup2(go[0], EE_IN) != EE_IN ||
		    signal(SIGUSR2, SIG_IGN) == SIG_ERR ||
		    sigprocmask(SIG_BLOCK, &s, NULL) != 0 ||
		    write(EE_OUT, "x", 1) != 1)
			_exit(FE_SETUP);
		argv[0] = (char *)"/musl_test";
		argv[1] = (char *)"exec-early";
		argv[2] = NULL;
		envp[0] = NULL;
		(void)execve(argv[0], argv, envp);
		_exit(FE_SETUP);
	}
	/* A byte before the exec, and one from the image's main(). */
	while (read(p[0], &b, 1) != 1 && waitpid(c, &st, WNOHANG) == 0)
		;
	if (st == 0)
		r = ee_send(c, p[0], go[1], early);
	(void)close(p[0]);
	(void)close(p[1]);
	(void)close(go[0]);
	(void)close(go[1]);
	return r;
}

static int
exec_early_run(void)
{
	int	r = 0, early = 0;

	if (!server_watched(75))
		return FE_SETUP;
	for (int i = 0; r == 0 && !early && i < EE_TRIES; i++)
		r = exec_early_one(&early);
	sw_over = 1;
	return r;
}

/* [75]'s image, and [77]'s: SIGALRM, which it has been sent, is pending. */
static int
as_exec_early_child(void)
{
	struct mt_window	w;
	sigset_t		p;
	char			b;

	if (write(EE_OUT, "x", 1) != 1)
		return FE_SETUP;
	mt_window_start(&w, 1);
	while (read(EE_IN, &b, 1) != 1) {
		if (mt_window_spent(&w, 10000))
			return FE_SETUP;
		mt_window_pause(&w);
	}
	return sigpending(&p) == 0 && sigismember(&p, SIGALRM) ? 0 : FE_PENDING;
}

static void
arm_exec_early(void)
{
	int	r;

	if (!program_is_there(75, "/musl_test"))
		return;
	r = run_bounded(exec_early_run, 30);
	if (bounded_fork_refused(75, r))
		return;
	verdict(75, r == 0, "a process sent two signals over and over as it "
		"exec'd answered %d%s%s", r, r == 0 ? ": the one ignored did "
		"nothing, and the one blocked is pending in its new image" : "",
		fe_says(r));
}

/*
 * ── [82] A signal caught, and sent about an execve (#1200) ──
 *
 * It is the old image's, and its handler runs to its end, or it is the new
 * one's, where it is at its default.  The exec stopped the thread that takes the
 * signals wherever that was: it had taken one and had yet to run its handler, or
 * was in it, and the signal went with it: neither image had it.  A child catches
 * SIGUSR1 with a handler that says when it begins and, a millisecond later, when
 * it ends, and execs this program, which says that it runs.  It is sent the
 * signal once: before it is let go to its exec, or after, the exec's length by
 * tenths.
 */
#define XC_TIMES	10
#define XC_NONE		-1	/* sent none */
#define XC_BEFORE	-2	/* sent it before its exec */
#define XC_CUT		6	/* the handler began, and did not end */
#define XC_LOST		7	/* it did not begin, and the image outlived it */
#define XC_TWICE	8	/* it ran, and the signal ended the image too */

static void
xc_handler(int signo)
{
	(void)signo;
	(void)write(EE_OUT, "b", 1);
	nap_ms(1);
	(void)write(EE_OUT, "e", 1);
}

/* What the child says on `fd', bits 1, 2, 4 and 8 of *seen for "beri", until it
 * says `what' or has ended, for `ms' in naps of `step'.  0 if it said it. */
static int
xc_read(int fd, pid_t c, char what, int step, int ms, int *seen, int *st)
{
	static const char	said[] = "beri";
	struct mt_window	w;
	const char		*k;
	char			b;
	int			over;

	mt_window_start(&w, step);
	do {
		over = *st != 0 || waitpid(c, st, WNOHANG) != 0;
		while (read(fd, &b, 1) == 1) {
			if (b != 0 && (k = strchr(said, b)) != NULL)
				*seen |= 1 << (k - said);
			if (b == what)
				return 0;
		}
		if (!over)
			mt_window_pause(&w);
	} while (!over && !mt_window_spent(&w, ms));
	return 1;
}

/* One exec, sent SIGUSR1 `late' ms after it is let go, or XC_BEFORE that, or
 * XC_NONE: 0 or an XC_*.  *ms is how long it took. */
static int
exec_caught_one(long late, long *ms)
{
	struct mt_window	w;
	pid_t			c;
	int			p[2], go[2], st = 0, seen = 0, r = 0;
	char			b = 'g', *argv[3], *envp[1];

	if (pipe2(p, O_NONBLOCK) != 0 || pipe2(go, O_CLOEXEC) != 0)
		return FE_SETUP;
	c = fork();
	if (c < 0)
		return fork_refused_status();
	if (c == 0) {
		argv[0] = (char *)"/musl_test";
		argv[1] = (char *)"exec-caught";
		argv[2] = NULL;
		envp[0] = NULL;
		if (dup2(p[1], EE_OUT) == EE_OUT &&
		    signal(SIGUSR1, xc_handler) != SIG_ERR &&
		    write(EE_OUT, "r", 1) == 1 && read(go[0], &b, 1) == 1)
			(void)execve(argv[0], argv, envp);
		_exit(FE_SETUP);
	}
	if (xc_read(p[0], c, 'r', 1, 10000, &seen, &st) != 0 ||
	    (late == XC_BEFORE && kill(c, SIGUSR1) != 0) ||
	    write(go[1], &b, 1) != 1)
		r = FE_SETUP;
	mt_window_start(&w, 1);
	if (r == 0 && late >= 0) {
		if (late > 0)
			nap_ms(late);
		if (kill(c, SIGUSR1) != 0)
			r = FE_SETUP;
	}
	if (r == 0) {
		/* The image's first line, or its end; and with no word of a
		 * handler by then, the end that the signal is to it. */
		(void)xc_read(p[0], c, 'i', 1, 10000, &seen, &st);
		*ms = (long)mt_window_ms(&w);
		if (late != XC_NONE && !(seen & 1))
			(void)xc_read(p[0], c, 0, 10, 5000, &seen, &st);
		if ((seen & 3) == 1)
			r = XC_CUT;
		else if (seen & 1)
			r = st != 0 ? XC_TWICE : 0;
		else if (st == 0)
			r = late != XC_NONE ? XC_LOST : 0;
		else if (late == XC_NONE || !WIFSIGNALED(st) ||
			 WTERMSIG(st) != SIGUSR1)
			r = FE_SETUP;
	}
	if (st == 0) {
		(void)kill(c, SIGKILL);
		(void)waitpid(c, &st, 0);
	}
	(void)close(p[0]);
	(void)close(p[1]);
	(void)close(go[0]);
	(void)close(go[1]);
	return r;
}

static int
exec_caught_run(void)
{
	long	took = 0, ms = 0;
	int	r = exec_caught_one(XC_NONE, &took);

	for (int i = 0; r == 0 && i < XC_TIMES; i++) {
		r = exec_caught_one(XC_BEFORE, &ms);
		if (r == 0)
			r = exec_caught_one(took * i / XC_TIMES, &ms);
	}
	return r;
}

static int	as_spawn_wait_child(void);

/* [82]'s image: it says that it runs, and waits for what ends it. */
static int
as_exec_caught_child(void)
{
	if (write(EE_OUT, "i", 1) != 1)
		return FE_SETUP;
	return as_spawn_wait_child();
}

static void
arm_exec_caught(void)
{
	int	r;

	if (!program_is_there(82, "/musl_test"))
		return;
	r = run_bounded(exec_caught_run, 60);
	if (bounded_fork_refused(82, r))
		return;
	verdict(82, r == 0, "a process sent a signal that it catches about its "
		"exec, %d times, answered %d%s", 2 * XC_TIMES, r,
		r == 0 ? ": its handler ran to its end, or it ended the new "
		"image" :
		r == XC_CUT ? ": its handler began, and was cut short" :
		r == XC_LOST ? ": no handler ran and the new image outlived "
		"it: it is lost" :
		r == XC_TWICE ? ": both images had it, twice" :
		r < 0 ? ": it did not end in 60 s" : ": it could not be asked");
}

/*
 * ── [65] Each thread its own signal mask (#1169) ──
 *
 * POSIX gives each thread a signal mask of its own: a thread starts with the
 * mask of the thread that made it, a change is the changer's alone, and a
 * fork child is given the forking thread's.  libposix-uros kept one word for
 * the process, so a thread's pthread_sigmask() was every thread's, and the
 * block of the application signals that musl's __pthread_exit() makes in the
 * thread that ends stayed in the process for good.  The main thread blocks
 * SIGUSR2 alone and makes a thread, which reads its mask, blocks SIGALRM and
 * waits while the main thread reads its own and blocks SIGUSR1; then the
 * thread reads its mask again, forks a child that reads the one it was
 * given, and ends, and the main thread reads its own once more.  Each read
 * must be what that thread asked for, no more and no less, and a bit is
 * answered for each that is not.
 */
#define TM_START	1	/* the thread did not start with its maker's mask */
#define TM_MAKER	2	/* the maker's mask changed by the thread's block */
#define TM_THREAD	4	/* the thread's mask changed by its maker */
#define TM_FORK		8	/* the thread's fork child given another mask */
#define TM_END		16	/* the thread's end changed its maker's mask */
#define TM_SETUP	32	/* a pthread_sigmask(), the thread's making, a join or a wait refused */

static pthread_mutex_t	tm_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t	tm_cond = PTHREAD_COND_INITIALIZER;
static int		tm_step;
static int		tm_fork_errno;

/* 1 if `got' blocks the signals `want' blocks, 1 to 64, and no other. */
static int
tm_same(const sigset_t *got, const sigset_t *want)
{
	for (int s = 1; s < _NSIG; s++)
		if (sigismember(got, s) != sigismember(want, s))
			return 0;
	return 1;
}

static void
tm_reach(int step)
{
	(void)pthread_mutex_lock(&tm_lock);
	tm_step = step;
	(void)pthread_cond_broadcast(&tm_cond);
	(void)pthread_mutex_unlock(&tm_lock);
}

static void
tm_wait_for(int step)
{
	(void)pthread_mutex_lock(&tm_lock);
	while (tm_step < step)
		(void)pthread_cond_wait(&tm_cond, &tm_lock);
	(void)pthread_mutex_unlock(&tm_lock);
}

static void *
tm_thread(void *arg)
{
	sigset_t	cur, s, want;
	pid_t		c;
	int		st = 0, wrong = 0;

	(void)arg;
	sigemptyset(&want);
	sigaddset(&want, SIGUSR2);
	if (pthread_sigmask(SIG_BLOCK, NULL, &cur) != 0)
		wrong |= TM_SETUP;
	else if (!tm_same(&cur, &want))
		wrong |= TM_START;
	sigemptyset(&s);
	sigaddset(&s, SIGALRM);
	if (pthread_sigmask(SIG_BLOCK, &s, NULL) != 0)
		wrong |= TM_SETUP;
	tm_reach(1);
	tm_wait_for(2);

	sigaddset(&want, SIGALRM);
	if (pthread_sigmask(SIG_BLOCK, NULL, &cur) != 0)
		wrong |= TM_SETUP;
	else if (!tm_same(&cur, &want))
		wrong |= TM_THREAD;
	c = fork();
	if (c < 0) {
		tm_fork_errno = errno;
	} else if (c == 0) {
		if (sigprocmask(SIG_BLOCK, NULL, &cur) != 0)
			_exit(2);
		_exit(tm_same(&cur, &want) ? 0 : 1);
	} else if (waitpid(c, &st, 0) != c || !WIFEXITED(st) ||
		   WEXITSTATUS(st) > 1) {
		wrong |= TM_SETUP;
	} else if (WEXITSTATUS(st) == 1) {
		wrong |= TM_FORK;
	}
	return (void *)(uintptr_t)wrong;
}

static int
thread_masks_run(void)
{
	sigset_t	cur, s, want;
	pthread_t	th;
	void		*back = NULL;
	int		wrong = 0;

	sigemptyset(&want);
	sigaddset(&want, SIGUSR2);
	if (pthread_sigmask(SIG_SETMASK, &want, NULL) != 0 ||
	    pthread_create(&th, NULL, tm_thread, NULL) != 0)
		return TM_SETUP;
	tm_wait_for(1);
	if (pthread_sigmask(SIG_BLOCK, NULL, &cur) != 0)
		wrong |= TM_SETUP;
	else if (!tm_same(&cur, &want))
		wrong |= TM_MAKER;
	sigemptyset(&s);
	sigaddset(&s, SIGUSR1);
	if (pthread_sigmask(SIG_BLOCK, &s, NULL) != 0)
		wrong |= TM_SETUP;
	tm_reach(2);
	if (pthread_join(th, &back) != 0)
		return wrong | TM_SETUP;
	if (tm_fork_errno != 0)
		return tm_fork_errno == ENOSYS ? FORK_NO_SERVER : FORK_REFUSED;
	wrong |= (int)(uintptr_t)back;

	sigaddset(&want, SIGUSR1);
	if (pthread_sigmask(SIG_BLOCK, NULL, &cur) != 0)
		wrong |= TM_SETUP;
	else if (!tm_same(&cur, &want))
		wrong |= TM_END;
	return wrong;
}

static void
arm_thread_masks(void)
{
	int	r = run_bounded(thread_masks_run, 30);

	if (bounded_fork_refused(65, r))
		return;
	verdict(65, r == 0, "a thread's own signal mask, made with SIGUSR2 "
		"blocked, answered %d%s%s%s%s%s%s%s%s", r,
		/* not judged here (#839) */
		r == 0 ? ": it started with it, its SIGALRM and its maker's "
		"SIGUSR1 were each the blocker's alone, its fork child was "
		"given its own, and its end left its maker's as it was" : "",
		r < 0 ? ": it did not end in 30 s" : "",
		r > 0 && (r & TM_START) ? "; NOT started with its maker's" : "",
		r > 0 && (r & TM_MAKER) ? "; its maker's CHANGED by it" : "",
		r > 0 && (r & TM_THREAD) ? "; its own CHANGED by its maker" : "",
		r > 0 && (r & TM_FORK) ? "; its child given ANOTHER" : "",
		r > 0 && (r & TM_END) ? "; its end CHANGED its maker's" : "",
		r > 0 && (r & TM_SETUP) ? "; a call FAILED" : "");
}

/*
 * ── [66] A signal sent while blocked waits for its unblocking (#1169) ──
 *
 * POSIX keeps a blocked signal pending, once however often it was sent, shows
 * it in sigpending(), and delivers it before the sigprocmask() that unblocks
 * it returns.  A fork child starts with no signal pending, and a pending
 * signal set to SIG_IGN is dropped.  libposix-uros delivered every signal as
 * it came, blocked or not, and did not serve sigpending().  A child with a
 * handler for SIGUSR1 blocks it and raises it twice, reads sigpending(),
 * forks a child that reads its own, and unblocks SIGUSR1; the handler
 * unblocks SIGUSR2 in its own mask, which POSIX puts back as it returns.
 * Then the child raises SIGUSR2 blocked, which must wait all the same, sets
 * it to SIG_IGN and back, and unblocks it.
 */
#define BP_EARLY	1	/* a handler ran while its signal was blocked */
#define BP_UNSEEN	2	/* sigpending() did not show SIGUSR1 */
#define BP_RUNS		4	/* SIGUSR1's handler had not run once when the unblocking returned */
#define BP_KEPT		8	/* sigpending() showed SIGUSR1 once it had run */
#define BP_CHILD	16	/* a fork child had SIGUSR1 pending */
#define BP_IGNORED	32	/* SIGUSR2, pending and set to SIG_IGN, was not dropped */
#define BP_SETUP	128	/* a sigaction(), sigprocmask() or the child's wait refused */

static volatile sig_atomic_t	bp_usr1, bp_usr2;

static void
bp_handler(int signo)
{
	sigset_t	u;

	if (signo == SIGUSR1) {
		bp_usr1++;
		sigemptyset(&u);
		sigaddset(&u, SIGUSR2);
		(void)sigprocmask(SIG_UNBLOCK, &u, NULL);
	} else {
		bp_usr2++;
	}
}

static int
blocked_pending_run(void)
{
	struct sigaction	sa;
	sigset_t		s1, s2, p;
	pid_t			c;
	int			st = 0, wrong = 0;

	memset(&sa, 0, sizeof sa);
	sa.sa_handler = bp_handler;
	sigemptyset(&s1);
	sigaddset(&s1, SIGUSR1);
	sigemptyset(&s2);
	sigaddset(&s2, SIGUSR2);
	if (sigaction(SIGUSR1, &sa, NULL) != 0 ||
	    sigaction(SIGUSR2, &sa, NULL) != 0 ||
	    sigprocmask(SIG_BLOCK, &s1, NULL) != 0)
		return BP_SETUP;
	(void)raise(SIGUSR1);
	(void)raise(SIGUSR1);
	if (bp_usr1 != 0)
		wrong |= BP_EARLY;
	if (sigpending(&p) != 0 || !sigismember(&p, SIGUSR1))
		wrong |= BP_UNSEEN;
	c = fork();
	if (c < 0)
		return fork_refused_status();
	if (c == 0) {
		if (sigpending(&p) != 0)
			_exit(2);
		_exit(sigismember(&p, SIGUSR1) ? 1 : 0);
	}
	if (waitpid(c, &st, 0) != c || !WIFEXITED(st) || WEXITSTATUS(st) > 2)
		wrong |= BP_SETUP;
	else if (WEXITSTATUS(st) == 1)
		wrong |= BP_CHILD;
	else if (WEXITSTATUS(st) == 2)
		wrong |= BP_UNSEEN;
	if (sigprocmask(SIG_UNBLOCK, &s1, NULL) != 0)
		return wrong | BP_SETUP;
	if (bp_usr1 != 1)
		wrong |= BP_RUNS;
	if (sigpending(&p) == 0 && sigismember(&p, SIGUSR1))
		wrong |= BP_KEPT;

	if (sigprocmask(SIG_BLOCK, &s2, NULL) != 0)
		return wrong | BP_SETUP;
	(void)raise(SIGUSR2);
	if (bp_usr2 != 0)
		return wrong | BP_EARLY;
	sa.sa_handler = SIG_IGN;
	if (sigaction(SIGUSR2, &sa, NULL) != 0)
		return wrong | BP_SETUP;
	if (sigpending(&p) == 0 && sigismember(&p, SIGUSR2))
		wrong |= BP_IGNORED;
	sa.sa_handler = bp_handler;
	if (sigaction(SIGUSR2, &sa, NULL) != 0 ||
	    sigprocmask(SIG_UNBLOCK, &s2, NULL) != 0)
		return wrong | BP_SETUP;
	if (bp_usr2 != 0)
		wrong |= BP_IGNORED;
	return wrong;
}

static void
arm_blocked_pending(void)
{
	int	r = run_bounded(blocked_pending_run, 30);

	if (bounded_fork_refused(66, r))
		return;
	verdict(66, r == 0, "a signal raised while blocked answered %d%s%s%s%s%s%s%s%s",
		r,
		/* not judged here (#839) */
		r == 0 ? ": SIGUSR1, raised twice, was pending once, none in a "
		"fork child, ran once as it was unblocked, and SIGUSR2, pending, "
		"was dropped by SIG_IGN" : "",
		r < 0 ? ": it did not end in 30 s" : "",
		r > 0 && (r & BP_EARLY) ? "; a handler RAN while blocked" : "",
		r > 0 && (r & BP_UNSEEN) ? "; sigpending() did NOT show it" : "",
		r > 0 && (r & BP_RUNS) ? "; NOT run once by its unblocking" : "",
		r > 0 && (r & BP_KEPT) ? "; still pending once run" : "",
		r > 0 && (r & BP_CHILD) ? "; a fork child had it PENDING" : "",
		r > 0 && (r & (BP_IGNORED | BP_SETUP)) ?
		"; SIG_IGN did NOT drop it, or a call FAILED" : "");
}

/*
 * ── [67] A signal sent to the process waits for a thread that has it
 *    unblocked (#1169) ──
 *
 * POSIX delivers a signal sent to a process to one of its threads that has
 * it unblocked, and keeps it pending while every thread blocks it -- a thread
 * being made among them, which starts with its maker's mask.  The main thread
 * blocks SIGUSR1 and raises it, makes a thread and sends itself SIGUSR2, whose
 * handler runs: SIGUSR1 must still wait.  The thread unblocks SIGUSR1, which
 * must have run when its sigprocmask() returns; the main thread sends it
 * again, and it must run; the thread blocks it, the main thread sends it, and
 * it must wait, shown by sigpending(); the thread unblocks it, and it must
 * have run.  Last the thread blocks it, another process sends it and says so
 * down a pipe once its kill() has returned, and the thread unblocks it then:
 * it must have run as its sigprocmask() returns, though the signal thread may
 * have yet to hear of it.  It comes from another process, which queues nothing
 * behind it: a kill() of the caller's own process comes back once the signal
 * thread has been through what there is (#1044).
 */
#define PT_EARLY	1	/* SIGUSR1 ran while every thread blocked it */
#define PT_NEWBORN	2	/* a thread being made took it, its maker blocking it */
#define PT_LATE		4	/* its unblocking returned before it had run */
#define PT_HELD		8	/* it did not run, a thread having it unblocked */
#define PT_UNSEEN	16	/* sigpending() did not show it while it waited */
#define PT_LOST		32	/* unblocked once sent by another, it never ran */
#define PT_SETUP	128	/* a sigaction(), pthread_sigmask(), the thread or a wait refused */

static volatile sig_atomic_t	pt_usr1, pt_usr2;
static pthread_mutex_t		pt_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t		pt_cond = PTHREAD_COND_INITIALIZER;
static int			pt_step;
static int			pt_sent;	/* a byte once it is sent */

static void
pt_handler(int signo)
{
	if (signo == SIGUSR1)
		pt_usr1++;
	else
		pt_usr2++;
}

static void
pt_reach(int step)
{
	(void)pthread_mutex_lock(&pt_lock);
	pt_step = step;
	(void)pthread_cond_broadcast(&pt_cond);
	(void)pthread_mutex_unlock(&pt_lock);
}

static void
pt_wait_for(int step)
{
	(void)pthread_mutex_lock(&pt_lock);
	while (pt_step < step)
		(void)pthread_cond_wait(&pt_cond, &pt_lock);
	(void)pthread_mutex_unlock(&pt_lock);
}

/* 1 if SIGUSR1 has run `n' times by `ms' milliseconds from now. */
static int
pt_ran_by(int n, long ms)
{
	for (long t = 0; pt_usr1 < n && t < ms; t += 10)
		nap_ms(10);
	return pt_usr1 >= n;
}

static void *
pt_thread(void *arg)
{
	sigset_t	s1;
	int		wrong = 0;
	char		b;

	(void)arg;
	sigemptyset(&s1);
	sigaddset(&s1, SIGUSR1);
	pt_wait_for(1);
	if (pthread_sigmask(SIG_UNBLOCK, &s1, NULL) != 0)
		wrong |= PT_SETUP;
	else if (pt_usr1 != 1)
		wrong |= PT_LATE;
	pt_reach(2);
	pt_wait_for(3);
	if (pthread_sigmask(SIG_BLOCK, &s1, NULL) != 0)
		wrong |= PT_SETUP;
	pt_reach(4);
	pt_wait_for(5);
	if (pthread_sigmask(SIG_UNBLOCK, &s1, NULL) != 0)
		wrong |= PT_SETUP;
	else if (pt_usr1 != 3)
		wrong |= PT_LATE;
	if (pthread_sigmask(SIG_BLOCK, &s1, NULL) != 0)
		wrong |= PT_SETUP;
	pt_reach(6);
	if (read(pt_sent, &b, 1) != 1 ||
	    pthread_sigmask(SIG_UNBLOCK, &s1, NULL) != 0)
		wrong |= PT_SETUP;
	else if (pt_usr1 != 4)
		wrong |= pt_ran_by(4, 2000) ? PT_LATE : PT_LOST;
	return (void *)(uintptr_t)wrong;
}

static int
process_signal_run(void)
{
	struct sigaction	sa;
	sigset_t		s1, p;
	pthread_t		th;
	void			*back = NULL;
	pid_t			sender;
	int			wrong = 0, go[2], sent[2];
	char			b;

	/* The other process, which sends SIGUSR1 once it reads a byte. */
	if (pipe(go) != 0 || pipe(sent) != 0)
		return PT_SETUP;
	sender = fork();
	if (sender < 0)
		return fork_refused_status();
	if (sender == 0) {
		(void)close(go[1]);
		if (read(go[0], &b, 1) == 1 && kill(getppid(), SIGUSR1) == 0)
			(void)write(sent[1], &b, 1);
		_exit(0);
	}
	(void)close(go[0]);
	(void)close(sent[1]);
	pt_sent = sent[0];

	memset(&sa, 0, sizeof sa);
	sa.sa_handler = pt_handler;
	sigemptyset(&s1);
	sigaddset(&s1, SIGUSR1);
	if (sigaction(SIGUSR1, &sa, NULL) != 0 ||
	    sigaction(SIGUSR2, &sa, NULL) != 0 ||
	    pthread_sigmask(SIG_BLOCK, &s1, NULL) != 0)
		return PT_SETUP;
	(void)raise(SIGUSR1);
	if (pt_usr1 != 0)
		wrong |= PT_EARLY;
	if (pthread_create(&th, NULL, pt_thread, NULL) != 0)
		return wrong | PT_SETUP;
	(void)kill(getpid(), SIGUSR2);
	if (pt_usr2 != 1 || pt_usr1 != (wrong & PT_EARLY ? 1 : 0))
		wrong |= pt_usr2 != 1 ? PT_SETUP : PT_NEWBORN;

	pt_reach(1);
	pt_wait_for(2);
	(void)kill(getpid(), SIGUSR1);
	if (!pt_ran_by(2, 2000))
		wrong |= PT_HELD;
	pt_reach(3);
	pt_wait_for(4);
	(void)kill(getpid(), SIGUSR1);
	if (pt_usr1 != 2)
		wrong |= PT_EARLY;
	if (sigpending(&p) != 0 || !sigismember(&p, SIGUSR1))
		wrong |= PT_UNSEEN;
	pt_reach(5);
	pt_wait_for(6);
	if (write(go[1], "x", 1) != 1)
		wrong |= PT_SETUP;
	if (pthread_join(th, &back) != 0 || waitpid(sender, NULL, 0) != sender)
		return wrong | PT_SETUP;
	return wrong | (int)(uintptr_t)back;
}

static void
arm_process_signal(void)
{
	int	r = run_bounded(process_signal_run, 30);

	if (bounded_fork_refused(67, r))
		return;
	verdict(67, r == 0, "a signal sent to a process of two threads answered "
		"%d%s%s%s%s%s%s%s%s", r,
		/* not judged here (#839) */
		r == 0 ? ": it waited while each blocked it, a thread being made "
		"too, and ran when one had it unblocked, before an unblocking "
		"returned, one that another process had sent as well" : "",
		r < 0 ? ": it did not end in 30 s" : "",
		r > 0 && (r & PT_EARLY) ? "; RAN while each blocked it" : "",
		r > 0 && (r & PT_NEWBORN) ? "; a thread being made TOOK it" : "",
		r > 0 && (r & PT_LATE) ? "; an unblocking returned BEFORE it" : "",
		r > 0 && (r & PT_HELD) ? "; HELD, a thread unblocking it" : "",
		r > 0 && (r & PT_UNSEEN) ? "; sigpending() did NOT show it" : "",
		r > 0 && (r & (PT_LOST | PT_SETUP)) ?
		"; LOST, or a call FAILED" : "");
}

/*
 * ── [68] A fork child's signal waits for the child's own thread (#1169) ──
 *
 * A fork child has one thread, the copy of the one that forked, and a signal
 * sent to it waits while that thread blocks it, whatever the parent's other
 * threads had unblocked.  libposix-uros counts, for each signal, the threads
 * that have it unblocked, and a child's count is its own thread's alone.  The
 * main thread blocks SIGUSR1 while another thread has it unblocked, and
 * forks; the child catches SIGUSR1, raises it, and must find it pending and
 * its handler not run.
 */
#define FC_RAN		1	/* the child's handler ran, its thread blocking SIGUSR1 */
#define FC_UNSEEN	2	/* the child's sigpending() did not show SIGUSR1 */
#define FC_SETUP	4	/* a call, the thread or the child's wait refused */

static volatile sig_atomic_t	fc_ran;
static pthread_mutex_t		fc_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t		fc_cond = PTHREAD_COND_INITIALIZER;
static int			fc_step;

static void
fc_handler(int signo)
{
	(void)signo;
	fc_ran++;
}

static void
fc_reach(int step)
{
	(void)pthread_mutex_lock(&fc_lock);
	fc_step = step;
	(void)pthread_cond_broadcast(&fc_cond);
	(void)pthread_mutex_unlock(&fc_lock);
}

static void
fc_wait_for(int step)
{
	(void)pthread_mutex_lock(&fc_lock);
	while (fc_step < step)
		(void)pthread_cond_wait(&fc_cond, &fc_lock);
	(void)pthread_mutex_unlock(&fc_lock);
}

static void *
fc_thread(void *arg)
{
	sigset_t	s1;

	sigemptyset(&s1);
	sigaddset(&s1, SIGUSR1);
	*(int *)arg = pthread_sigmask(SIG_UNBLOCK, &s1, NULL) != 0;
	fc_reach(1);
	fc_wait_for(2);
	return NULL;
}

static int
fork_child_count_run(void)
{
	struct sigaction	sa;
	sigset_t		s1, p;
	pthread_t		th;
	pid_t			c;
	int			st = 0, refused = 0, wrong = 0;

	sigemptyset(&s1);
	sigaddset(&s1, SIGUSR1);
	if (pthread_sigmask(SIG_BLOCK, &s1, NULL) != 0 ||
	    pthread_create(&th, NULL, fc_thread, &refused) != 0)
		return FC_SETUP;
	fc_wait_for(1);
	c = fork();
	if (c == 0) {
		memset(&sa, 0, sizeof sa);
		sa.sa_handler = fc_handler;
		if (sigaction(SIGUSR1, &sa, NULL) != 0 || raise(SIGUSR1) != 0)
			_exit(FC_SETUP);
		if (fc_ran != 0)
			wrong |= FC_RAN;
		if (sigpending(&p) != 0 || !sigismember(&p, SIGUSR1))
			wrong |= FC_UNSEEN;
		_exit(wrong);
	}
	fc_reach(2);
	if (pthread_join(th, NULL) != 0 || refused)
		wrong |= FC_SETUP;
	if (c < 0)
		return fork_refused_status();
	if (waitpid(c, &st, 0) != c || !WIFEXITED(st))
		return wrong | FC_SETUP;
	return wrong | WEXITSTATUS(st);
}

static void
arm_fork_child_count(void)
{
	int	r = run_bounded(fork_child_count_run, 30);

	if (bounded_fork_refused(68, r))
		return;
	verdict(68, r == 0, "a fork child whose only thread blocks SIGUSR1, its "
		"parent's other thread having it unblocked, answered %d%s%s%s%s%s",
		r,
		/* not judged here (#839) */
		r == 0 ? ": SIGUSR1 it raised waited pending, its handler not run"
		: "",
		r < 0 ? ": it did not end in 30 s" : "",
		r > 0 && (r & FC_RAN) ? "; its handler RAN" : "",
		r > 0 && (r & FC_UNSEEN) ? "; sigpending() did NOT show it" : "",
		r > 0 && (r & FC_SETUP) ? "; a call FAILED" : "");
}

/*
 * ── [76] A stopped process sent more signals than a port holds (#1172) ─────
 *
 * A port holds 10 messages (MACH_PORT_QLIMIT_DEFAULT), and what made room on a
 * stopped process's was the SIGCONT that proc_server no longer served.  A child
 * catches the dozen of [73] and SIGCONT, and is stopped.  It is
 * sent each of the dozen, twice over, and SIGTSTP, which it leaves at its
 * default; a process is forked and waited for; and it is continued.  It must
 * run its handler once for each of the dozen and once for SIGCONT, and not
 * stop again, for a SIGCONT discards the stops that wait.
 */
#define SO_MISSED	1	/* a signal that it was sent did not run */
#define SO_TWICE	2	/* one ran more than once */
#define SO_CONT		4	/* SIGCONT's handler did not run */
#define SO_AGAIN	8	/* it stopped again */
#define SO_OTHER	16	/* the other process was not made, or waited for */
#define SO_SETUP	32	/* a call refused */

static volatile sig_atomic_t	so_ran[32];

static void
so_handler(int signo)
{
	if (signo > 0 && signo < 32)
		so_ran[signo]++;
}

/* How many of the dozen, and SIGCONT, have yet to run. */
static int
so_missing(void)
{
	int	n = so_ran[SIGCONT] == 0;

	for (unsigned i = 0; i < sizeof el_signals; i++)
		n += so_ran[el_signals[i]] == 0;
	return n;
}

static int
so_child(int ready)
{
	struct sigaction	sa;
	struct mt_window	w;
	int			r = 0;

	memset(&sa, 0, sizeof sa);
	sa.sa_handler = so_handler;
	for (unsigned i = 0; i < sizeof el_signals; i++)
		if (sigaction(el_signals[i], &sa, NULL) != 0)
			return SO_SETUP;
	if (sigaction(SIGCONT, &sa, NULL) != 0 || write(ready, "r", 1) != 1)
		return SO_SETUP;
	mt_window_start(&w, 10);
	while (so_missing() != 0 && !mt_window_over(&w, 10000))
		mt_window_pause(&w);
	mt_window_pause(&w);	/* a second one of any would run by now */
	if (so_ran[SIGCONT] == 0)
		r |= SO_CONT;
	for (unsigned i = 0; i < sizeof el_signals; i++)
		r |= so_ran[el_signals[i]] == 0 ? SO_MISSED :
		     so_ran[el_signals[i]] > 1 ? SO_TWICE : 0;
	return r | (so_ran[SIGCONT] > 1 ? SO_TWICE : 0);
}

static int
stopped_full_run(void)
{
	pid_t		c, other;
	int		ready[2], st = 0, r = 0;
	char		b;

	if (pipe(ready) != 0)
		return SO_SETUP;
	c = fork();
	if (c < 0)
		return fork_refused_status();
	if (c == 0)
		_exit(so_child(ready[1]));
	if (read(ready[0], &b, 1) != 1 || kill(c, SIGSTOP) != 0 ||
	    waitpid(c, &st, WUNTRACED) != c || !WIFSTOPPED(st) ||
	    !server_watched(76))
		r = SO_SETUP;
	for (int twice = 0; r == 0 && twice < 2; twice++)
		for (unsigned i = 0; i < sizeof el_signals; i++)
			if (kill(c, el_signals[i]) != 0)
				r = SO_SETUP;
	if (r == 0 && kill(c, SIGTSTP) != 0)
		r = SO_SETUP;
	if (r == 0) {
		other = fork();
		if (other == 0)
			_exit(23);
		if (other < 0 || waitpid(other, &st, 0) != other ||
		    !WIFEXITED(st) || WEXITSTATUS(st) != 23)
			r |= SO_OTHER;
	}
	if (kill(c, SIGCONT) != 0)
		r |= SO_SETUP;
	sw_over = 1;
	if (waitpid(c, &st, WUNTRACED) != c)
		return r | SO_SETUP;
	if (WIFSTOPPED(st)) {
		(void)kill(c, SIGKILL);
		(void)waitpid(c, &st, 0);
		return r | SO_AGAIN;
	}
	return r | (WIFEXITED(st) ? WEXITSTATUS(st) : SO_SETUP);
}

static void
arm_stopped_full(void)
{
	int	r = run_bounded(stopped_full_run, 60);

	if (bounded_fork_refused(76, r))
		return;
	verdict(76, r == 0, "a stopped process sent %d signals, each twice, "
		"answered %d%s%s%s%s%s%s%s%s", (int)sizeof el_signals, r,
		/* not judged here (#839) */
		r == 0 ? ": another was forked and waited for, and each ran "
		"once as it was continued" : "",
		r < 0 ? ": it did not end in 60 s" : "",
		r > 0 && (r & SO_MISSED) ? "; one did NOT run" : "",
		r > 0 && (r & SO_TWICE) ? "; one ran TWICE" : "",
		r > 0 && (r & SO_CONT) ? "; SIGCONT's handler did NOT run" : "",
		r > 0 && (r & SO_AGAIN) ? "; it STOPPED again" : "",
		r > 0 && (r & SO_OTHER) ? "; the other was NOT reaped" : "",
		r > 0 && (r & SO_SETUP) ? "; a call FAILED" : "");
}

/*
 * ── [77] A signal sent to a program as posix_spawn() returns (#1201) ───────
 *
 * The program starts with what its caller ignores ignored, but for
 * POSIX_SPAWN_SETSIGDEF's, and with the caller's mask or
 * POSIX_SPAWN_SETSIGMASK's, and a signal that comes before its first
 * instruction finds it so.  The runner ignores SIGUSR1 and SIGUSR2.  It spawns
 * this program with SIGALRM blocked and sends it SIGUSR2 and SIGALRM until it
 * says that it runs, [75]'s image, as [75] does; and once more with SIGUSR1 back
 * at its default, sent as the call returns: that must end it.
 */
#define SE_OUTLIVED	5	/* a signal at its default did not end it */

static int
spawn_early_run(void)
{
	posix_spawnattr_t		at;
	posix_spawn_file_actions_t	fa;
	sigset_t			s;
	pid_t				c;
	int				p[2], go[2], st = 0, r = 0, early = 0;
	char				*argv[3], *envp[1];

	argv[0] = (char *)"/musl_test";
	argv[1] = (char *)"exec-early";
	argv[2] = NULL;
	envp[0] = NULL;
	sigemptyset(&s);
	sigaddset(&s, SIGALRM);
	if (pipe2(p, O_NONBLOCK) != 0 || pipe2(go, O_NONBLOCK) != 0 ||
	    signal(SIGUSR1, SIG_IGN) == SIG_ERR ||
	    signal(SIGUSR2, SIG_IGN) == SIG_ERR ||
	    posix_spawnattr_init(&at) != 0 ||
	    posix_spawnattr_setsigmask(&at, &s) != 0 ||
	    posix_spawnattr_setflags(&at, POSIX_SPAWN_SETSIGMASK) != 0 ||
	    posix_spawn_file_actions_init(&fa) != 0 ||
	    posix_spawn_file_actions_adddup2(&fa, p[1], EE_OUT) != 0 ||
	    posix_spawn_file_actions_adddup2(&fa, go[0], EE_IN) != 0)
		return FE_SETUP;
	for (int i = 0; r == 0 && !early && i < EE_TRIES; i++) {
		if (posix_spawn(&c, argv[0], &fa, &at, argv, envp) != 0)
			return FE_SETUP;
		r = ee_send(c, p[0], go[1], &early);
	}
	if (r != 0)
		return r;

	argv[1] = (char *)"spawn-wait";
	sigemptyset(&s);
	sigaddset(&s, SIGUSR1);
	if (posix_spawnattr_setsigdefault(&at, &s) != 0 ||
	    posix_spawnattr_setflags(&at, POSIX_SPAWN_SETSIGDEF) != 0 ||
	    posix_spawn(&c, argv[0], NULL, &at, argv, envp) != 0)
		return FE_SETUP;
	if (kill(c, SIGUSR1) != 0 || waitpid(c, &st, 0) != c)
		return FE_SETUP;
	return WIFSIGNALED(st) && WTERMSIG(st) == SIGUSR1 ? 0 : SE_OUTLIVED;
}

/* [77]'s second image: it waits for the signal that ends it. */
static int
as_spawn_wait_child(void)
{
	struct mt_window	w;

	mt_window_start(&w, 100);
	while (!mt_window_over(&w, 10000))
		mt_window_pause(&w);
	return SE_OUTLIVED;
}

static void
arm_spawn_early(void)
{
	int	r;

	if (!program_is_there(77, "/musl_test"))
		return;
	r = run_bounded(spawn_early_run, 40);
	if (bounded_fork_refused(77, r))
		return;
	verdict(77, r == 0, "a program sent signals as posix_spawn() returned "
		"answered %d%s%s", r, r == 0 ? ": one ignored did nothing, one "
		"blocked waited, and one at its default ended it" :
		r == SE_OUTLIVED ? ": SIGUSR1, at its default, did not end it" :
		"", r == SE_OUTLIVED ? "" : fe_says(r));
}

/*
 * ── [78] A child that ends as its parent's new image starts (#1201) ────────
 *
 * It leaves its parent a SIGCHLD, which waits if the parent blocks it.
 * proc_server sent one only to a process that had a signal port, and a new
 * image has none until it has started.  A process blocks SIGCHLD, has a child
 * that reads a pipe until its end, and execs this program: the pipe's other
 * end, close-on-exec, goes with the old image, once the pid is the new one's.
 */
#define CE_LOST		1	/* no SIGCHLD is pending for the image */
#define CE_WAIT		2	/* the image's wait did not have the child */
#define CE_SETUP	4	/* a call refused */

static int
exec_child_end_run(void)
{
	sigset_t	s;
	pid_t		c;
	int		p[2];
	char		b, *argv[3], *envp[1];

	sigemptyset(&s);
	sigaddset(&s, SIGCHLD);
	if (pipe2(p, O_CLOEXEC) != 0 || sigprocmask(SIG_BLOCK, &s, NULL) != 0)
		return CE_SETUP;
	c = fork();
	if (c < 0)
		return fork_refused_status();
	if (c == 0) {
		(void)close(p[1]);
		_exit(read(p[0], &b, 1) == 0 ? 7 : 8);
	}
	argv[0] = (char *)"/musl_test";
	argv[1] = (char *)"exec-child-end";
	argv[2] = NULL;
	envp[0] = NULL;
	(void)execve(argv[0], argv, envp);
	return CE_SETUP;
}

/* [78]'s image: it waits for the child, and looks for its SIGCHLD. */
static int
as_exec_child_end(void)
{
	struct mt_window	w;
	sigset_t		p;
	int			st = 0;

	if (waitpid(-1, &st, 0) < 0 || !WIFEXITED(st) || WEXITSTATUS(st) != 7)
		return CE_WAIT;
	mt_window_start(&w, 10);
	while (!mt_window_spent(&w, 1000)) {
		if (sigpending(&p) != 0)
			return CE_SETUP;
		if (sigismember(&p, SIGCHLD))
			return 0;
		mt_window_pause(&w);
	}
	return CE_LOST;
}

static void
arm_exec_child_end(void)
{
	int	r;

	if (!program_is_there(78, "/musl_test"))
		return;
	r = run_bounded(exec_child_end_run, 30);
	if (bounded_fork_refused(78, r))
		return;
	verdict(78, r == 0, "a process that blocks SIGCHLD, whose child ended as "
		"its new image started, answered %d%s%s%s%s%s", r,
		/* not judged here (#839) */
		r == 0 ? ": the image has it pending" : "",
		r < 0 ? ": it did not end in 30 s" : "",
		r > 0 && (r & CE_LOST) ? ": it is LOST" : "",
		r > 0 && (r & CE_WAIT) ? ": its wait did NOT have the child"
		: "",
		r > 0 && (r & CE_SETUP) ? ": a call FAILED" : "");
}

/*
 * ── [79] A signal that waits behind a stop (#1172) ─────────────────────────
 *
 * A child blocks SIGTSTP, at its default, and SIGXFSZ, which it catches, sends
 * itself both and unblocks them in one call.  SIGTSTP is the lower number, and
 * stops it; once it is continued the handler must run, and before that call
 * returns, with no signal sent to it after the stop.
 */
#define BS_EARLY	1	/* the handler ran while SIGXFSZ was blocked */
#define BS_LATE		2	/* it had not run as sigprocmask() returned */
#define BS_NO_STOP	4	/* the child did not stop */
#define BS_SETUP	8	/* a call refused */

static volatile sig_atomic_t	bs_ran;

static void
bs_handler(int signo)
{
	(void)signo;
	bs_ran = 1;
}

static int
bs_child(void)
{
	sigset_t	s;

	sigemptyset(&s);
	sigaddset(&s, SIGTSTP);
	sigaddset(&s, SIGXFSZ);
	if (signal(SIGXFSZ, bs_handler) == SIG_ERR ||
	    sigprocmask(SIG_BLOCK, &s, NULL) != 0 ||
	    kill(getpid(), SIGXFSZ) != 0 || kill(getpid(), SIGTSTP) != 0)
		return BS_SETUP;
	if (bs_ran)
		return BS_EARLY;
	if (sigprocmask(SIG_UNBLOCK, &s, NULL) != 0)
		return BS_SETUP;
	return bs_ran ? 0 : BS_LATE;
}

static int
behind_stop_run(void)
{
	pid_t	c = fork();
	int	st = 0, r = 0;

	if (c < 0)
		return fork_refused_status();
	if (c == 0)
		_exit(bs_child());
	if (waitpid(c, &st, WUNTRACED) != c)
		return BS_SETUP;
	if (WIFSTOPPED(st)) {
		if (WSTOPSIG(st) != SIGTSTP)
			r = BS_NO_STOP;
		if (kill(c, SIGCONT) != 0 || waitpid(c, &st, 0) != c)
			return BS_SETUP;
	} else {
		r = BS_NO_STOP;
	}
	return r | (WIFEXITED(st) ? WEXITSTATUS(st) : BS_SETUP);
}

static void
arm_behind_stop(void)
{
	int	r = run_bounded(behind_stop_run, 30);

	if (bounded_fork_refused(79, r))
		return;
	verdict(79, r == 0, "a child that unblocked a stop and a signal that it "
		"catches, both pending, answered %d%s%s%s%s%s%s", r,
		/* not judged here (#839) */
		r == 0 ? ": it stopped, and once continued its handler had run "
		"as the call returned" : "",
		r < 0 ? ": it did not end in 30 s" : "",
		r > 0 && (r & BS_EARLY) ? "; the handler ran BLOCKED" : "",
		r > 0 && (r & BS_LATE) ? "; the handler had NOT run" : "",
		r > 0 && (r & BS_NO_STOP) ? "; it did NOT stop" : "",
		r > 0 && (r & BS_SETUP) ? "; a call FAILED" : "");
}

/*
 * ── [80] A handler changed for another as its signal comes (#1172) ─────────
 *
 * A signal that is caught before a sigaction() and after it is caught at any
 * moment of it.  A child changes SIGUSR1 from one handler to the other and
 * back while its parent sends it, until it has run them 200 times: the default
 * action, which a slot emptied before it was filled gave it for a moment, ends
 * it.
 */
#define HC_ENOUGH	200

static volatile sig_atomic_t	hc_ran;

static void
hc_one(int signo)
{
	(void)signo;
	hc_ran++;
}

static void
hc_other(int signo)
{
	(void)signo;
	hc_ran++;
}

static int
handler_change_run(void)
{
	struct sigaction	one, other;
	int			ready[2], st = 0;
	pid_t			c;
	char			b;

	memset(&one, 0, sizeof one);
	memset(&other, 0, sizeof other);
	one.sa_handler = hc_one;
	other.sa_handler = hc_other;
	if (pipe(ready) != 0)
		return FE_SETUP;
	c = fork();
	if (c < 0)
		return fork_refused_status();
	if (c == 0) {
		if (sigaction(SIGUSR1, &one, NULL) != 0 ||
		    write(ready[1], "r", 1) != 1)
			_exit(FE_SETUP);
		while (hc_ran < HC_ENOUGH)
			if (sigaction(SIGUSR1, &other, NULL) != 0 ||
			    sigaction(SIGUSR1, &one, NULL) != 0)
				_exit(FE_SETUP);
		_exit(0);
	}
	if (read(ready[0], &b, 1) != 1)
		return FE_SETUP;
	while (waitpid(c, &st, WNOHANG) == 0)
		(void)kill(c, SIGUSR1);
	return WIFSIGNALED(st) ? FE_KILLED + WTERMSIG(st) : WEXITSTATUS(st);
}

static void
arm_handler_change(void)
{
	int	r = run_bounded(handler_change_run, 60);

	if (bounded_fork_refused(80, r))
		return;
	verdict(80, r == 0, "a child that changed one handler of SIGUSR1 for "
		"another as it was sent it answered %d%s%s", r,
		r == 0 ? ": one of the two ran each time" :
		r < 0 ? ": it did not end in 60 s" : "",
		r == FE_KILLED + SIGUSR1 ? ": it was ended by it" : "");
}

/*
 * ── [81] A signal unblocked as another one comes (#1172) ───────────────────
 *
 * A pending signal that a thread unblocks is delivered before its call returns
 * (POSIX), whoever finds it.  The signal thread, at another signal's message,
 * can find it unblocked and take it before that thread has asked for it, which
 * then finds nothing pending.  A child blocks SIGUSR1, sends it to itself,
 * unblocks it and looks if its handler, which naps before it counts itself, has
 * ended, over and over; its parent sends it SIGUSR2 all the while.
 */
#define US_LATE		1	/* the handler had not ended by then */
#define US_SETUP	2	/* a call refused */
#define US_TIMES	100

static volatile sig_atomic_t	us_ran;

static void
us_handler(int signo)
{
	struct timespec	ts = { 0, 1000 * 1000 };

	if (signo == SIGUSR1) {
		(void)nanosleep(&ts, NULL);
		us_ran++;
	}
}

static int
us_child(void)
{
	sigset_t	s;

	sigemptyset(&s);
	sigaddset(&s, SIGUSR1);
	for (int i = 0; i < US_TIMES; i++) {
		if (sigprocmask(SIG_BLOCK, &s, NULL) != 0 ||
		    kill(getpid(), SIGUSR1) != 0 ||
		    sigprocmask(SIG_UNBLOCK, &s, NULL) != 0)
			return US_SETUP;
		if (us_ran != i + 1)
			return US_LATE;
	}
	return 0;
}

static int
unblock_beside_run(void)
{
	pid_t	c;
	int	st = 0;

	if (signal(SIGUSR1, us_handler) == SIG_ERR ||
	    signal(SIGUSR2, us_handler) == SIG_ERR)
		return US_SETUP;
	c = fork();
	if (c < 0)
		return fork_refused_status();
	if (c == 0)
		_exit(us_child());
	while (waitpid(c, &st, WNOHANG) == 0)
		(void)kill(c, SIGUSR2);
	return WIFEXITED(st) ? WEXITSTATUS(st) : US_SETUP;
}

static void
arm_unblock_beside(void)
{
	int	r = run_bounded(unblock_beside_run, 60);

	if (bounded_fork_refused(81, r))
		return;
	verdict(81, r == 0, "a child that unblocked a signal %d times as another "
		"came answered %d%s%s%s%s", US_TIMES, r,
		/* not judged here (#839) */
		r == 0 ? ": its handler had ended each time as the call returned"
		: "",
		r < 0 ? ": it did not end in 60 s" : "",
		r > 0 && (r & US_LATE) ? ": its handler had NOT ended once as "
		"the call returned" : "",
		r > 0 && (r & US_SETUP) ? ": a call FAILED" : "");
}

/*
 * ── [84] A child's parent, and an orphan's (#1171) ─────────────────────────
 *
 * getppid() answers the pid of the process that made the caller, and 1 once
 * that one has ended.  The end of an orphan is taken for its parent, and so is
 * the end of a child that its parent did not wait for: neither pid is
 * anybody's then, and kill() says so.
 *
 * A parent leaves two children, one that it knows has ended and one that has
 * read its parent's pid, and which reads it again once the runner has had the
 * parent's end.
 */
#define OR_PARENT	1	/* a child did not read its parent's pid */
#define OR_ADOPTED	2	/* nor an orphan 1 */
#define OR_ENDED	4	/* a child that ended before its parent is there */
#define OR_LEFT		8	/* an orphan that has ended is there */
#define OR_SETUP	16	/* a call refused */

struct orphans_told {
	pid_t	ended;		/* the child that has ended */
	pid_t	orphan;		/* the other one, */
	pid_t	parent;		/* what it reads as its parent's pid, */
	pid_t	after;		/* and once that one has ended */
};

/* The orphan: its parent goes once this has said so on `ready'. */
static int
the_orphan(struct orphans_told *t, int ready, int go, int told)
{
	char	b = 'r';

	t->orphan = getpid();
	t->parent = getppid();
	if (write(ready, &b, 1) != 1 || read(go, &b, 1) != 1)
		return OR_SETUP;
	t->after = getppid();
	return write(told, t, sizeof *t) == (ssize_t)sizeof *t ? 0 : OR_SETUP;
}

/* Their parent, which `maker' made. */
static int
leaves_two(pid_t maker, int go[2], int told)
{
	struct orphans_told	t;
	siginfo_t		si;
	int			ready[2];
	pid_t			c;
	char			b;

	memset(&t, 0, sizeof t);
	if (pipe(ready) != 0)
		return OR_SETUP;
	t.ended = fork();
	if (t.ended < 0)
		return fork_refused_status();
	if (t.ended == 0)
		_exit(0);
	if (waitid(P_PID, (id_t)t.ended, &si, WEXITED | WNOWAIT) != 0)
		return OR_SETUP;
	c = fork();
	if (c < 0)
		return fork_refused_status();
	if (c == 0) {
		(void)close(go[1]);
		_exit(the_orphan(&t, ready[1], go[0], told));
	}
	if (read(ready[0], &b, 1) != 1)
		return OR_SETUP;
	return getppid() == maker ? 0 : OR_PARENT;
}

static int
orphans_run(void)
{
	struct orphans_told	t;
	struct mt_window	w;
	int			go[2], told[2], st = 0, wrong;
	pid_t			p, self = getpid();
	char			b;

	if (pipe(go) != 0 || pipe(told) != 0)
		return OR_SETUP;
	p = fork();
	if (p < 0)
		return fork_refused_status();
	if (p == 0)
		_exit(leaves_two(self, go, told[1]));
	(void)close(told[1]);
	if (waitpid(p, &st, 0) != p || !WIFEXITED(st))
		return OR_SETUP;
	wrong = WEXITSTATUS(st);
	if (wrong & ~OR_PARENT)
		return wrong;
	if (write(go[1], "g", 1) != 1 ||
	    read(told[0], &t, sizeof t) != (ssize_t)sizeof t)
		return wrong | OR_SETUP;
	if (t.parent != p)
		wrong |= OR_PARENT;
	if (t.after != 1)
		wrong |= OR_ADOPTED;
	if (kill(t.ended, 0) == 0 || errno != ESRCH)
		wrong |= OR_ENDED;
	/* The orphan has the last end of this pipe, until it is gone. */
	if (read(told[0], &b, 1) != 0)
		return wrong | OR_SETUP;
	mt_window_start(&w, 10);
	while (kill(t.orphan, 0) == 0 && !mt_window_spent(&w, WAIT_MS))
		mt_window_pause(&w);
	if (kill(t.orphan, 0) == 0 || errno != ESRCH)
		wrong |= OR_LEFT;
	return wrong;
}

static void
arm_orphans(void)
{
	int	r = run_bounded(orphans_run, 60);
	pid_t	mine = getppid();

	if (bounded_fork_refused(84, r))
		return;
	verdict(84, r == 0 && mine > 0, "a process that left two children "
		"answered %d, and musl_test's own parent is %d%s%s%s%s%s%s%s",
		r, (int)mine,
		/* not judged here (#839) */
		r == 0 ? ": a child read its parent's pid, and 1 once that had "
		"ended, and neither is there any more" : "",
		r < 0 ? ": it did not end in 60 s" : "",
		r > 0 && (r & OR_PARENT) ? "; a child did NOT read its "
		"parent's pid" : "",
		r > 0 && (r & OR_ADOPTED) ? "; an orphan did NOT read 1" : "",
		r > 0 && (r & OR_ENDED) ? "; one that ended before its parent "
		"is there STILL" : "",
		r > 0 && (r & OR_LEFT) ? "; an orphan that ended is there "
		"STILL" : "",
		r > 0 && (r & OR_SETUP) ? "; a call FAILED" : "");
}

/*
 * ── [85] A process killed as it makes another (#1205) ──────────────────────
 *
 * fork(), posix_spawn() and execve() make the new task first and let its thread
 * go last.  A SIGKILL in between left that task for good, with a pid and never
 * run, or before any server had heard of it.  So did an execve() that stopped
 * another thread of its process in the middle of a fork().  Now what a task had
 * made and nobody had started ends with it.
 *
 * MK_EACH processes do each of the three over and over, each in a group of its
 * own, and have their SIGKILL a little after they have begun, each a little
 * later than the one before.  Nobody may be left in the group, and in the end
 * there must be as many tasks as there were, but for a few that the rest of the
 * system makes and ends.  exec_server was loading a program into most of those
 * tasks, so another one is spawned then, and must end as it always does.
 *
 * Between the two, MK_EXECS processes call execve() while a thread of theirs
 * forks.  The new image has that thread's children, and waits for all of them:
 * the end of one that was never started is told it as any other.
 *
 * The tasks are counted by the kernel's zone of them.  The calls are libmach's
 * (see [83]), and the record is zone_info_t's of mach_debug/zone_info.h.
 */
extern unsigned	mach_host_self(void);
extern int	vm_deallocate(unsigned task, unsigned long addr,
			      unsigned long size);

struct mk_zone {
	int		count;
	unsigned long	cur_size, max_size, elem_size, alloc_size;
	int		pageable, sleepable, exhaustible, collectable;
};
extern int	host_zone_info(unsigned host, char (**names)[80], unsigned *n,
			       struct mk_zone **info, unsigned *m);

#define MK_FORK		0	/* what a process does over and over */
#define MK_SPAWN	1
#define MK_EXEC		2
#define MK_WAYS		3
#define MK_EACH		12
#define MK_FIRST_US	200	/* the first one's time before its SIGKILL, */
#define MK_STEP_US	400	/* and how much longer each next one has */
#define MK_EXECS	8
#define MK_SLACK	6	/* tasks of the rest of the system */
#define MK_SELF		"/musl_test"

struct makers_told {
	int	left;		/* processes left in the groups of the killed */
	int	unended;	/* images that had a child that did not end */
	int	before, after;	/* the tasks there were, and are */
	int	refused;	/* a call that the arm needs failed */
};

static int	makers_told[2];

static void
mk_leave_told(void)
{
	(void)close(makers_told[0]);
	(void)close(makers_told[1]);
}

/* /musl_test itself, told `what', in the place of this program. */
static void
mk_exec(const char *what)
{
	char	*argv[] = { (char *)MK_SELF, (char *)what, NULL };
	char	*envp[] = { NULL };

	(void)execve(MK_SELF, argv, envp);
}

static int
mk_spawn(pid_t *p)
{
	char	*argv[] = { (char *)MK_SELF, (char *)"end-at-once", NULL };
	char	*envp[] = { NULL };

	return posix_spawn(p, MK_SELF, NULL, NULL, argv, envp);
}

static void
mk_sleep_us(int us)
{
	struct timespec	ts = { us / 1000000, (long)(us % 1000000) * 1000 };

	(void)nanosleep(&ts, NULL);
}

/*
 * What one does until it is killed, once it has said so on `begun'.  It has let
 * go of the arm's pipes by then: pipe_server is asked by each fork() of a
 * process that has some, and reads a notification for each end that one had as
 * it was killed.  With 300 ms spent on each (904-widen-late-notice) the arm did
 * not end in its 60 s.
 */
static void mk_worker(int way, const int begun[2]) __attribute__((noreturn));
static void
mk_worker(int way, const int begun[2])
{
	pid_t	p;

	(void)close(begun[0]);
	mk_leave_told();
	if (setpgid(0, 0) != 0 || write(begun[1], "b", 1) != 1)
		_exit(1);
	(void)close(begun[1]);
	if (way == MK_EXEC) {
		mk_exec("exec-over");
		_exit(1);
	}
	for (;;) {
		if (way == MK_FORK)
			p = fork();
		else if (mk_spawn(&p) != 0)
			p = -1;
		if (p == 0)
			_exit(0);
		if (p > 0)
			(void)waitpid(p, NULL, 0);
	}
}

/* The end of all this image's children, which a thread of the one before made. */
static int
as_reaps_all(void)
{
	struct mt_window	w;
	pid_t			p;

	mt_window_start(&w, 5);
	while ((p = waitpid(-1, NULL, WNOHANG)) >= 0) {
		if (p > 0)
			continue;
		if (mt_window_spent(&w, WAIT_MS))
			return 1;
		mt_window_pause(&w);
	}
	return errno == ECHILD ? 0 : 2;
}

static void *
mk_forks(void *begun)
{
	pid_t	p;

	for (;;) {
		p = fork();
		if (p == 0)
			_exit(0);
		*(volatile int *)begun = 1;
		if (p > 0)
			(void)waitpid(p, NULL, 0);
	}
	return NULL;
}

/* The tasks there are, or 0 if the kernel does not say. */
static int
mk_tasks(void)
{
	char		(*names)[80] = NULL;
	struct mk_zone	*info = NULL;
	unsigned	n = 0, m = 0, i, host = mach_host_self();
	int		tasks = 0;

	if (host_zone_info(host, &names, &n, &info, &m) == 0) {
		for (i = 0; i < n && i < m; i++)
			if (strcmp(names[i], "tasks") == 0 &&
			    info[i].count > 0 && info[i].elem_size > 0 &&
			    info[i].count * info[i].elem_size <=
			    info[i].cur_size)
				tasks = info[i].count;
		(void)vm_deallocate(mach_task_self(), (unsigned long)names,
				    n * sizeof *names);
		(void)vm_deallocate(mach_task_self(), (unsigned long)info,
				    m * sizeof *info);
	}
	(void)mach_port_deallocate(mach_task_self(), host);
	return tasks;
}

/* One process that is killed as it does `way', `us' after it has begun. */
static void
mk_kill_one(int way, int us, struct makers_told *t)
{
	struct mt_window	w;
	int			begun[2];
	pid_t			p;
	char			b;

	if (pipe(begun) != 0) {
		t->refused++;
		return;
	}
	p = fork();
	if (p == 0)
		mk_worker(way, begun);
	(void)close(begun[1]);
	if (p < 0 || read(begun[0], &b, 1) != 1)
		t->refused++;
	(void)close(begun[0]);
	if (p < 0)
		return;
	mk_sleep_us(us);
	(void)kill(p, SIGKILL);
	(void)waitpid(p, NULL, 0);
	/* The one that it had started ends by itself; the first that does not
	 * has had the patience of all. */
	mt_window_start(&w, 2);
	while (kill(-p, 0) == 0 && t->left == 0 &&
	       !mt_window_spent(&w, WAIT_MS))
		mt_window_pause(&w);
	if (kill(-p, SIGKILL) == 0)
		t->left++;
}

/* A process that calls execve() as its thread forks, `us' after it began to. */
static void
mk_exec_one(int us, struct makers_told *t)
{
	volatile int	begun = 0;
	pthread_t	th;
	pid_t		p;
	int		st = 0;

	p = fork();
	if (p == 0) {
		mk_leave_told();
		if (pthread_create(&th, NULL, mk_forks, (void *)&begun) != 0)
			_exit(2);
		while (!begun)
			mk_sleep_us(100);
		mk_sleep_us(us);
		mk_exec("reaps-all");
		_exit(2);
	}
	if (p < 0 || waitpid(p, &st, 0) != p || !WIFEXITED(st) ||
	    WEXITSTATUS(st) > 1)
		t->refused++;
	else if (WEXITSTATUS(st) == 1)
		t->unended++;
}

static int
makers_run(void)
{
	struct makers_told	t;
	struct mt_window	w;
	int			way, i, now, st = 1;
	pid_t			p;

	memset(&t, 0, sizeof t);
	/* The least of a few: the rest of the system's come and go. */
	for (i = 0; i < 10; i++) {
		now = mk_tasks();
		if (i == 0 || now < t.before)
			t.before = now;
		nap_ms(5);
	}
	for (way = 0; way < MK_WAYS; way++)
		for (i = 0; i < MK_EACH; i++)
			mk_kill_one(way, MK_FIRST_US + i * MK_STEP_US, &t);
	for (i = 0; i < MK_EXECS && t.unended == 0; i++)
		mk_exec_one(i * MK_STEP_US, &t);
	if (mk_spawn(&p) != 0 || waitpid(p, &st, 0) != p || st != 0)
		t.refused++;
	mt_window_start(&w, 10);
	while ((t.after = mk_tasks()) > t.before + MK_SLACK &&
	       !mt_window_spent(&w, WAIT_MS))
		mt_window_pause(&w);
	return write(makers_told[1], &t, sizeof t) == (ssize_t)sizeof t ? 0 : 1;
}

static void
arm_killed_makers(void)
{
	struct makers_told	t;
	int			r, ok;

	if (!program_is_there(85, MK_SELF))
		return;
	memset(&t, 0, sizeof t);
	if (pipe(makers_told) != 0) {
		verdict(85, 0, "pipe failed, errno %d", errno);
		return;
	}
	r = run_bounded(makers_run, 60);
	if (r == 0 && read(makers_told[0], &t, sizeof t) != (ssize_t)sizeof t)
		r = 1;
	(void)close(makers_told[0]);
	(void)close(makers_told[1]);
	if (bounded_fork_refused(85, r))
		return;
	ok = r == 0 && t.refused == 0 && t.left == 0 && t.unended == 0 &&
	     t.before > 0 && t.after > 0 && t.after <= t.before + MK_SLACK;
	verdict(85, ok, "%d processes killed as they made another left %d%s; "
		"tasks before %d, after %d%s%s%s%s", MK_WAYS * MK_EACH, t.left,
		t.left > 0 ? " that never ended" : "", t.before, t.after,
		t.after > t.before + MK_SLACK ? ": those they made are there "
		"still" : "",
		t.unended > 0 ? "; an image exec'd as a thread forked has a "
		"child that did not end" : "",
		t.refused > 0 ? "; a call FAILED" : "",
		r != 0 ? "; it did not end in 60 s" : "");
}

int
main(int argc, char **argv)
{
	/* #904, [45]: the two ends of a pipeline, exec'd. */
	if (argc > 1 && strcmp(argv[1], "pipe-out") == 0)
		return as_pipe_writer();
	if (argc > 1 && strcmp(argv[1], "pipe-in") == 0)
		return as_pipe_reader();
	/* #904: the pipelines typed at ush (scripts/ush-x86_64.py). */
	if (argc > 1 && strcmp(argv[1], "pipe-count") == 0)
		return as_pipe_counter();
	if (argc > 1 && strcmp(argv[1], "pipe-yes") == 0)
		return as_pipe_yes();
	if (argc > 1 && strcmp(argv[1], "pipe-head") == 0)
		return as_pipe_head();
	/* #1165: a foreground job's first command, typed at ush. */
	if (argc > 1 && strcmp(argv[1], "fg-probe") == 0)
		return as_fg_probe();
	/* #1171: a command that leaves a thousand children, typed at ush. */
	if (argc > 1 && strcmp(argv[1], "leave-children") == 0)
		return as_leaver();
	if (argc > 1 && strcmp(argv[1], "child") == 0)
		return as_exec_child();
	if (argc > 1 && strcmp(argv[1], "env") == 0)
		return as_env_child();
	/* #1169, [64]: an image exec'd with signals caught, ignored, blocked. */
	if (argc > 1 && strcmp(argv[1], "exec-signals") == 0)
		return as_exec_signals_child();
	/* #1200, [73]: an image sent signals as it was loaded. */
	if (argc > 1 && strcmp(argv[1], "exec-late") == 0)
		return as_exec_late_child();
	/* #1201, [75]: an image sent signals as it started. */
	if (argc > 1 && strcmp(argv[1], "exec-early") == 0)
		return as_exec_early_child();
	/* #1200, [82]: an image sent a signal that the old one caught. */
	if (argc > 1 && strcmp(argv[1], "exec-caught") == 0)
		return as_exec_caught_child();
	/* #1201, [77]: a program spawned to be ended by a signal. */
	if (argc > 1 && strcmp(argv[1], "spawn-wait") == 0)
		return as_spawn_wait_child();
	/* #1201, [78]: an image whose child ended as it started. */
	if (argc > 1 && strcmp(argv[1], "exec-child-end") == 0)
		return as_exec_child_end();
	if (argc > 1 && strcmp(argv[1], "dup") == 0)
		return as_dup_child();
	if (argc > 3 && strcmp(argv[1], "waitgone") == 0)
		return as_waitgone_child(argv[2], argv[3]);
	/* #1165: what [57]-[61] spawn. */
	if (argc > 2 && strcmp(argv[1], "spawn-child") == 0)
		return as_spawn_child(argv[2]);
	/* #1205, [85]: what is spawned, and what execs itself until it is
	 * killed, and an image exec'd as a thread forked. */
	if (argc > 1 && strcmp(argv[1], "end-at-once") == 0)
		return 0;
	if (argc > 1 && strcmp(argv[1], "exec-over") == 0) {
		mk_exec("exec-over");
		return 1;
	}
	if (argc > 1 && strcmp(argv[1], "reaps-all") == 0)
		return as_reaps_all();

	printf("musl_test: started -- a static C program, on %zu-bit "
	       "pointers (#414)\n", sizeof(void *) * 8);

	arm_format();
	arm_malloc();
	arm_mmap();
	arm_tls();
	arm_own_id();
	arm_threads();
	arm_detached();
	arm_signals();
	arm_console();
	arm_file();
	arm_sleep();
	arm_jump();
	arm_fork();
	arm_file_map();
	arm_program(14, "/hello_world");
	arm_hello_exec();
	arm_program(16, "/hello_dyn_world");
	arm_fault();
	arm_fault_with_no_libc();
	arm_page_zero();
	arm_proc();
	arm_many_forks();
	arm_threads_in_servers();
	arm_null_signal();
	arm_clocks();
	arm_environment();
	/*
	 * #917: two programs that call libmach's mach_error() and
	 * mach_error_string(), static against uros_libc and dynamic against
	 * libc.so.  Each prints the text of KERN_INVALID_ARGUMENT and exits 0
	 * only if it is the one libmach's table holds; neither linked before.
	 */
	arm_program(27, "/mach_error_test");
	arm_program(28, "/mach_error_dyn");
	/*
	 * #929: a program linked as a build that is not ours links it,
	 * -static with a plain -lc through the installed musl-gcc.specs.  It
	 * starts in musl's crt1, and exits 0 only if getpid() answered and
	 * printf() printed.
	 */
	arm_program(29, "/static_lc_test");
	/* #897: dup(), dup2() and dup3(), in this task and across execve(). */
	arm_dup();
	arm_dup_across_exec();
	/* #904: pipes, in this process and between processes. */
	arm_pipe();
	arm_pipe_writers();
	/* #904: a pipe's ends going, which pipe_server sees by its tokens.
	 * Numbered after #934's wait arms, and called here, before [34]. */
	arm_pipe_eof();
	arm_pipe_epipe();
	arm_pipe_holder_killed();
	arm_pipe_exec();
	arm_pipe_stream();
	/* #934: the wait, every form of it. */
	arm_wait_nohang();
	arm_wait_groups();
	arm_wait_stops();
	arm_wait_rusage();
	arm_waitid();
	arm_wait_gone();
	arm_wait_codes();
	arm_wait_tty_stops();
	arm_kill_groups();
	arm_wait_group_nohang();
	arm_wait_killed_rusage();
	/* #953: the default action of the signals no arm above sends. */
	arm_default_actions();
	/* #963: what exec_server will not run, and what it relocates. */
	arm_other_machine();
	arm_program_no_libc(52, "/hello_pie");
	/* #1044: a signal a process sends itself, delivered before kill() returns. */
	arm_raise_handler();
	arm_raise_stop();
	arm_fork_signals();
	arm_exec_signals();
	arm_exec_late();
	arm_fork_early();
	arm_exec_early();
	arm_exec_caught();
	arm_stopped_full();
	arm_exec_child_end();
	arm_behind_stop();
	arm_handler_change();
	arm_unblock_beside();
	arm_thread_masks();
	/* #1169: a blocked signal waits, for the process and in each thread. */
	arm_blocked_pending();
	arm_process_signal();
	arm_fork_child_count();

	/* #1146: posix_spawn() and system() come back to their caller. */
	arm_posix_spawn();
	arm_system();
	arm_spawn_actions();
	arm_spawn_cloexec();
	arm_spawn_mask();
	arm_spawn_dispositions();
	arm_spawn_group();
	arm_spawn_refusals();
	arm_spawn_pipe();
	arm_spawn_popen();
	arm_spawn_unhonoured();
	arm_spawn_enoexec();
	arm_spawn_early();
	/* #1192: pthread_create(), in a thread that others abort. */
	arm_aborted_maker();
	/* #1171: a parent's pid, and the children that one leaves. */
	arm_orphans();
	/* #1205: processes killed as they make others. */
	arm_killed_makers();

	printf("musl_test: %d of %d arms passed%s\n", arms_passed, arms_run,
	       arms_passed == arms_run ? "" : " -- WRONG");
	return 0;
}
