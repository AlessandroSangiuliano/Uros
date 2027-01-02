/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 *
 * The debugger's console (#428).
 */

#include <stdarg.h>
#include <stdint.h>

#include <cpu/lapic.h>	/* lapic_id: who holds a report, #659 */
#include <cpu/percpu.h>	/* #1147: whether a thread has run */
#include <cpu/regs.h>
#include <ddb/cons.h>
#include <ddb/fbcons.h>
#include <ddb/ramoops.h>	/* #373: the third keeper of what is said */
#include <kern/cpu_data.h>	/* #1147: get_interrupt_level() */
#include <kern/lock.h>
#include <kern/klog.h>	/* #497: the cursor the forwarder starts from */
#include <kern/misc_protos.h>	/* #920: printf_log_only_here() */
#include <power_save.h>		/* #849: whether the idle loop has a thread */
#include <sync/atomic.h>
#include <time/tsc.h>

/*
 * The lock every printf() holds for the length of a line, and consolewrite()
 * for the length of a chunk.  Taken once in this file, at the handover, for a
 * reason recorded there (#497, found by #538's four-processor boot).
 */
decl_simple_lock_data(extern, printf_lock)

#define COM1		0x3F8

#define UART_DATA	0		/* receive when read, transmit when written */
#define UART_LCR	3
#define UART_MCR	4
#define UART_IIR	2	/* read: interrupt id, and whether the FIFO is on */
#define UART_LSR	5
#define UART_SCR	7	/* scratch: the chip keeps it, and uses it for nothing */

#define IIR_FIFO_ON	0xC0	/* both bits: a 16550 with a working FIFO */

/*
 * How many bytes may be handed over after ONE look at the transmitter (#567).
 *
 * 🔑 THRE MEANS THE FIFO IS EMPTY, NOT THAT ONE BYTE FITS.  boot.S turns the
 * FIFO on -- FCR 0xC7 -- and every writer here then waited for THRE before
 * EVERY byte, which is the worst of both: the sixteen-byte buffer is enabled
 * and the code uses one slot of it, paying a read of the line status register
 * for each byte.  Under KVM that read is an exit to the host, so it was half
 * the cost of the console.
 *
 * ⚠️ PROBED, NOT ASSUMED.  A 16450 has no FIFO and takes one byte at a time;
 * writing sixteen to it drops fifteen.  The 16550 says so in IIR's top two
 * bits after FCR has been written, which is the only way to tell them apart,
 * and a port that does not answer keeps the old depth of one.
 */
#define CONS_FIFO_DEPTH	16

#define LSR_DATA_READY	0x01
#define LSR_THR_EMPTY	0x20

#define MCR_DTR		0x01
#define MCR_RTS		0x02
#define MCR_LOOPBACK	0x10

/*
 * Capture (#415).
 *
 * The formatter below is what panic() prints through, and a formatter nobody
 * can check is a strange thing to put under the one message that gets read
 * when everything else has stopped working.  Checking it means being able to
 * read back what it wrote, so the console can be pointed at memory for the
 * length of a selftest.
 *
 * Deliberately a plain pointer and not a lock: this runs on one CPU during
 * boot, before there is anything to race with, and the alternative -- a
 * second write path used only by tests -- would verify a copy of the code
 * rather than the code.
 */
static void	cons_queue(char c, int log_only);
static void	cons_wire_byte(char c);
static void	cons_queued_first(void);

/*
 * Nonzero once a task has claimed COM1 and the console has stepped back
 * (#497).  Read on the two paths that reach the port and nowhere else.
 *
 * #599: written under cons_tx_lock -- the handover, the take-back when a
 * driver lets go -- and read under it by the two paths that reach the port
 * once a driver can exist: the drain, and the tick's poll for DDB's break
 * character.  A byte the drain had already decided to send cannot reach the
 * chip after the handover returns, and the poll cannot take a byte of the
 * driver's input.  Read without the lock only where the ring is off: early
 * boot, before there is a driver, and the way down, which takes the port
 * back first (cons_port_take_back, the stated exception).
 */
static int	cons_port_given_away;

/*
 * #499: the hand-overs said so far -- COM1's to its driver (#497), the
 * framebuffer's to the task that maps it -- for the line each of them says,
 * which names where this kernel's output goes after it.  Set under printf_lock
 * with that line, which comes before the hand-over itself, so a line said after
 * the other's never names the output that one gave away; cleared when the
 * output comes back.  The way down takes both back and says neither, and
 * leaves these alone.
 */
static int	cons_port_said_given;
static int	cons_fb_said_given;

/* #499: whether a UART answers at COM1, as the boot asked: 1, 0, or -1 unasked. */
static int	cons_uart_answered = -1;

/*
 * #599: LCR as the console had it when it let the port go, bit 7 clear; put
 * back when the port comes back, so the console never writes THR into a
 * divisor latch the driver -- or a sequence stopped half-way -- left open.
 */
static uint8_t	cons_port_lcr;

/*
 * Where klog stood when the port changed hands (#497).  Every line finished
 * before this cursor reached the wire under this kernel's own hand; every
 * line after it is in the ring from here on and is the forwarder's to carry.
 * Taken under printf_lock beside the flag, so that no line straddles it.
 */
static unsigned int	cons_port_klog_from;

static char	*cons_capture_buf;
static unsigned	 cons_capture_len;
static unsigned	 cons_capture_max;

/*
 * ── The transmitter may refuse, and a byte that waits for it forever is a
 *    machine that stops (#551) ──────────────────────────────────────────
 *
 * cons_putc() spun on LSR_THR_EMPTY with no bound.  Around it, printf() holds
 * printf_lock across every byte of a line, with preemption off and -- since
 * #528 -- interrupts masked for the hold; and an unprivileged trap can make
 * the kernel print: kernel_task_create() with an address the map refuses
 * printed a 55-byte diagnostic, 9.6 million cycles on the machine that found
 * it, and a loop over that trap was a program that kept a CPU inside a device
 * spin, under the lock the whole system prints through, for as long as it
 * liked.  If THRE never came at all -- a host whose stdout stopped draining, a
 * UART left mid-state by whoever owns it in userspace -- it never came back.
 *
 * Two bounds, and the second is the one that matters:
 *
 *   1. A byte waits at most CONS_THRE_SPINS polls.  i386's com_putc has done
 *      this since before this port existed.
 *
 *   2. 🔑 AND THE NEXT BYTE DOES NOT WAIT AGAIN.  With (1) alone a stuck
 *      transmitter turns a 55-byte line into 55 times the bound: longer than
 *      the unbounded wait ever was on a healthy port, and still under the
 *      lock.  So one timeout marks the port stuck, and while the mark stands
 *      every byte polls ONCE and is dropped if there is still no room.  The
 *      mark clears itself the first time a poll finds room -- which is the
 *      very next byte to try -- so a port that drains again resumes output at
 *      the byte after the last one lost, with nothing to reset and nobody to
 *      tell.
 *
 * What is lost is bytes on the wire and nothing else: printf() gives every
 * byte to the log ring (klog_putc) as well as to this, so host_get_log still
 * holds the whole line.  How many were lost is counted and said once per boot
 * by cons_cost_report(), because a console that has been dropping output is
 * the first thing a reader of that boot's log needs to know.
 *
 * ⚠️ The three words below are advisory and unlocked on purpose.  printf() and
 * consolewrite() reach here under printf_lock, but panic and the debugger do
 * not and must not; a lost update to a count of dropped bytes costs a number,
 * and a lock here would cost the one path that has to work when locks do not.
 */
static unsigned	cons_tx_stuck;		/* the last byte found no room in its bound */
static unsigned	cons_fifo_depth;	/* 0 until probed; then 16 or 1 */
static unsigned	cons_fifo_room;		/* bytes still writable without looking */
static unsigned	cons_tx_dropped_count;
static unsigned	cons_tx_spins_peak;	/* most polls one byte needed since reset */

/*
 * ── The wire leaves the critical section (#567) ───────────────────────
 *
 * printf() holds printf_lock across every byte of a line, with preemption off
 * and -- since #528 -- interrupts masked for the hold, and the device wait was
 * INSIDE that hold.  A byte costs what the device costs: 83 us under KVM, 87
 * us of wire on the metal at the 115200 baud boot.S now programs.  So a
 * 47-byte line was some four milliseconds of one processor with interrupts
 * off, and an entry-14 boot is 62 163 bytes of it.
 *
 * 🔑 THE LOCK PROTECTS NO DATA STRUCTURE.  It makes a line a line on a wire
 * that every processor shares, which is the whole of its job, and that is why
 * the obvious repair -- render under the lock, emit outside it -- was refused
 * when this was last looked at: two writers' bytes would mix on the wire,
 * which is the shape #544 chased through thirteen red runs.
 *
 * A ring answers that objection rather than arguing with it.  Bytes enter the
 * ring in the order the lock granted, and leave it in ring order, so a line is
 * still a line no matter which processor hands it to the port.  The lock now
 * covers a memory write per byte; the device is outside it.
 *
 * ⚠️ WHAT THIS DOES NOT CLAIM.  It does not make a byte cheaper.  Under an
 * accelerator the cost IS the `outb' -- an exit to the host and a chardev
 * write -- and somebody still pays it; the ring only decides who, and when.
 * What it changes is that the wire is no longer inside a window where this
 * processor cannot be rescheduled and cannot take an interrupt, and that on
 * the metal, where the cost is the wire itself, the transmitter now drains
 * while the kernel works instead of the kernel standing still while it
 * drains.  A boot's total is unchanged on an accelerator and must be: a
 * measurement that showed one getting faster would be measuring something
 * else.
 *
 * ── Two locks, and why that is not one too many ───────────────────────
 *
 * cons_ring_lock covers the two indices and nothing else, so a writer holds
 * it for one store.  cons_tx_lock covers the port and, more to the point, the
 * ORDER of bytes on it: a drainer holds it across taking a byte OUT of the
 * ring and writing that byte, so two drainers cannot have their bytes arrive
 * out of ring order.  A writer never takes cons_tx_lock, so a writer never
 * waits for the wire -- which is the entire point.  Lock order where both are
 * held is tx then ring, and only drainers hold both.
 *
 * 🔑 And the hold is ONE BYTE, not one line: hw_lock masks interrupts for as
 * long as it is held, so a line-long hold would have moved this change's
 * window from printf_lock onto this lock and changed nothing.  cons_tx_one()
 * says the rest.
 *
 * 🔑 hw_lock and not simple_lock, for the reason #566 found: hw_lock_init()
 * writes a zero and BSS is already zero, so these need nothing to have
 * happened first.  And hw_lock masks interrupts for the hold, which is what
 * makes the rest of this sound: an interrupt cannot land on a processor
 * inside either section, so a handler that prints can never meet the hold it
 * interrupted.  Which is also why nothing slow may be done inside one: the
 * screen was, until #1147.
 * #599: the debugger parks with an NMI, which the mask does not stop, so a
 * processor CAN be parked holding the port -- in cons_set_divisor with the
 * latch open, most dangerously.  Every writer that must not wait for ever
 * takes the lock with a bound (cons_tx_lock_bounded), and DDB's session
 * closes and reopens the latch (cons_ddb_session).
 */
#define CONS_RING_SIZE	4096u	/* a power of two: the indices wrap by modulo */

/*
 * How many times a writer that found the ring full will pay for room before
 * it gives the byte up.  Each attempt either empties the ring -- the flush
 * below drains until the ring is empty -- or finds the port stuck and
 * discards the queue, so one is normally enough and four is room for other
 * processors refilling it underneath.  A byte given up here is still in klog,
 * and cons_cost_report() says how many there were.
 */
#define CONS_RING_FULL_TRIES	4

static char		cons_ring[CONS_RING_SIZE];
/*
 * #920: one bit a slot, set for a byte a printf_log_only() queued -- the
 * wire and the zone are handed it, the screen is not.  Written and read under
 * cons_ring_lock, with the byte it describes.
 */
static uint8_t		cons_ring_log_only[CONS_RING_SIZE / 8];
static unsigned		cons_ring_head;		/* bytes queued,  modular */
static unsigned		cons_ring_tail;		/* bytes emitted, modular */
static hw_lock_data_t	cons_ring_lock;		/* the two indices */
static hw_lock_data_t	cons_tx_lock;		/* the port, and the order on it */
static int		cons_async_on;		/* armed: cons_putc queues */

/*
 * ⚠️ Advisory and unlocked, like the three counters above and for the same
 * reason: a lost update costs a number, and a lock here would cost the path
 * that has to work when locks do not.
 */
static unsigned		cons_drain_counts[CONS_DRAIN_SITES];
static unsigned		cons_backpressure_count;
static uint64_t		cons_wire_cycles_count;
static unsigned		cons_drains_in_interrupt_count;	/* #1147: none */

unsigned cons_tx_dropped(void)
{
	return cons_tx_dropped_count;
}

unsigned cons_tx_spins_high(void)
{
	return cons_tx_spins_peak;
}

unsigned cons_drains(unsigned site)
{
	return site < CONS_DRAIN_SITES ? cons_drain_counts[site] : 0;
}

unsigned cons_backpressure(void)
{
	return cons_backpressure_count;
}

uint64_t cons_wire_cycles(void)
{
	return cons_wire_cycles_count;
}

unsigned cons_drains_in_interrupt(void)
{
	return cons_drains_in_interrupt_count;
}

unsigned cons_queued(void)
{
	return cons_ring_head - cons_ring_tail;
}

void cons_tx_spins_reset(void)
{
	cons_tx_spins_peak = 0;
}

void cons_capture_begin(char *buf, unsigned max)
{
	cons_capture_len = 0;
	cons_capture_max = max;
	cons_capture_buf = buf;
}

unsigned cons_capture_end(void)
{
	unsigned len = cons_capture_len;

	cons_capture_buf = 0;
	return len;
}

void cons_putc(char c)
{
	if (cons_capture_buf != 0) {
		/*
		 * One short of the maximum, so the caller always has room for
		 * a terminator without having to remember to leave it.
		 */
		if (cons_capture_len + 1 < cons_capture_max)
			cons_capture_buf[cons_capture_len++] = c;
		cons_capture_buf[cons_capture_len] = '\0';
		return;
	}

	if (cons_async_on) {
		cons_queue(c, printf_log_only_here());
		return;
	}

	cons_queued_first();
	cons_wire_byte(c);
}

/*
 * Ask the port whether it has a FIFO, once (#567).
 *
 * Lazily, on the first byte, because there is no other moment that is both
 * after boot.S has written FCR and before anything prints -- this file has no
 * init of its own, deliberately: it is the writer of last resort and the fewer
 * things that must have happened before it works, the better.
 */
static void cons_fifo_probe(void)
{
	cons_fifo_depth = ((inb(COM1 + UART_IIR) & IIR_FIFO_ON) == IIR_FIFO_ON)
			  ? CONS_FIFO_DEPTH : 1;
	cons_fifo_room = 0;
}

/*
 * How many bytes the port will take right now, for a writer that may wait for
 * room and for one that may not (#567).
 *
 * One place, because there are two callers -- the direct writer below and the
 * ring's drain -- and the bound of #551 has to be the same thing for both.
 * Zero means the caller may not write: either there is no room and it said it
 * would not wait, or the port is stuck.  What that means for the byte in hand
 * is the caller's decision.
 *
 * ablations/551-unbounded.patch puts the original loop back, so that
 * scripts/uart-stall.py can show the machine it stops -- a bound nothing has
 * ever hit is untested code, and this is how it is hit.  The `may_wait' exit
 * is outside the patch: it is about who is asking, not about the bound.
 */
static unsigned cons_tx_room(int may_wait)
{
	unsigned spins = 0;

	if (cons_fifo_depth == 0)
		cons_fifo_probe();

	/*
	 * A look at the transmitter buys a whole FIFO (#567).  When the room
	 * from the last look is used up -- or when the port has no FIFO, where
	 * the depth is one and this is every byte, exactly as before -- look
	 * again.
	 */
	if (cons_fifo_room != 0)
		return cons_fifo_room;

	while (!(inb(COM1 + UART_LSR) & LSR_THR_EMPTY)) {
		if (!may_wait)
			return 0;
		if (cons_tx_stuck || ++spins >= CONS_THRE_SPINS) {
			cons_tx_stuck = 1;
			return 0;
		}
		cpu_pause();
	}

	cons_tx_stuck = 0;
	if (spins > cons_tx_spins_peak)
		cons_tx_spins_peak = spins;
	cons_fifo_room = cons_fifo_depth;
	return cons_fifo_room;
}

/*
 * Straight to the port (#551, #567) -- #599: under the port's lock, taken with
 * a bound, once the lock package can be used at all (cons_locks_usable).
 *
 * ⚠️ IT USED TO TAKE NO LOCK, ON PURPOSE: trap.c's reporter writes through
 * here because its one message has to reach a reader when everything else has
 * stopped, which an unbounded lock cannot promise.  A bounded one can: a
 * holder that is running lets go within the bound, and after it -- a holder
 * parked or halted for good -- the byte goes without the lock if the divisor
 * latch is closed, and a failed wait is remembered so the bytes after it do
 * not each pay the bound (cons_tx_lock_bounded).  What the unlocked write cost
 * was not only interleaving with the drain: with the ring off, a printf on one
 * processor went into DLL under another processor's divisor sequence.
 *
 * 🔴 THE UNDERFLOW GUARD STAYS.  cons_fifo_room is unsigned, and a decrement
 * of zero is four billion -- which cons_tx_room() would then hand out as room.
 * A byte written without the lock can still race the drain's decrement, so
 * the decrement is guarded here and in cons_tx_one(), which costs a compare.
 *
 * When the ring is not armed -- early boot, and everything after the way down
 * has turned it off -- this is also cons_putc()'s path.
 */
/*
 * ── The other outputs are handed a byte where the port is (#568) ──────
 *
 * 🔑 NOT IN cnputc(), because cnputc() is not the bottom: the debugger prints
 * through cons_puts() and the trap reporter through cons_putc_wire(), neither
 * of which goes near the machine-independent name.  A mirror placed there
 * would have left a fault report and a debugger prompt invisible on a machine
 * whose only output is the screen -- the one machine this exists for.
 *
 * 🔴 AND NOT IN cons_putc() EITHER, which is where it went first and where it
 * cost the property #567 had just bought.  cons_putc() runs under printf_lock
 * with preemption off and interrupts masked; a glyph is 559 ns; the per-boot
 * line went straight from 287 ns of window a byte to 1026.  Handing the byte
 * over where it reaches the PORT puts it in the same place the wire already
 * is -- outside that lock when the ring is armed, and in the caller's thread
 * when it is not, which is exactly the rule the wire follows.
 *
 * There are three places a byte is handed over -- cons_wire_put(), the drain,
 * and the queue that a stuck port throws away -- and each hands it once, so no
 * path hands twice and none hands nothing: to the screen's grid, to #373's
 * zone, which Linux reads back after a reset, and to the last byte said, which
 * a report asks before its first line (#702), through one name.
 * ramoops_putc() does nothing until the zone is started, and never waits long.
 *
 * 🔴 THE GRID, AND NOT THE PANEL (#1147).  The glyph was drawn here too, inside
 * the hold of the port's lock, which masks interrupts: on GitHub's Intel
 * 6975P-C runners under KVM a glyph sometimes cost 2.8 ms and a line's end
 * that scrolled up to 2.8 s, the processor's interrupts off for all of it, and
 * the clock tick, which drained this ring before it armed the next tick,
 * stopped the clock for half a second at a time, once for 13.6 s.  So the hold
 * hands fbcons a cell of its grid, which is memory -- a scroll a copy of rows
 * -- and the drainer paints the panel from the grid once it has let the lock
 * go, after every byte (cons_drain_run()), with interrupts as it has them: a
 * slow screen slows the thread that printed, not its processor's clock.  One
 * with interrupts masked paints nothing once a thread has run, and the next
 * drainer with them on, or an idle processor, paints its rows (cons_paint()).
 *
 * ⚠️ AFTER EVERY BYTE, AND NOT A LINE AHEAD OF THE WIRE.  #1147's first version
 * handed the grid each byte as it was queued and painted a writer's whole
 * chunk before the chunk went to the wire, and fbcons-readback.py --freeze,
 * which stops the machine on a word it reads on the wire, found rows on the
 * screen the wire did not have yet -- a consolewrite() chunk painted whole
 * while its first bytes were still going out at 83 us a byte, in 2 of the 8
 * fixed boots of #920's two screen ablations on OMEGA.  Painted after each
 * byte, the panel is behind the wire by at most the glyph being painted, as it
 * was at most one ahead when each was drawn in the hold.
 *
 * ⚠️ Order on the screen is order on the wire only where the port's lock
 * serialises both: the drain and the stuck port's queue hand bytes over under
 * it, in ring order.  cons_wire_byte() hands one over without it when its
 * bounded wait fails -- a byte the port refuses is still a byte said -- so with
 * the ring off, from the trap reporter and on the way down, two processors can
 * reach the screen in one order and the wire in the other (#661).
 */
/* The last byte said, for a report to know whether it starts a line (#702). */
static volatile char	cons_last_said;

static inline void cons_said_but(char c, int log_only)
{
	cons_last_said = c;
	if (!log_only)
		fbcons_putc(c);		/* the grid, and nothing drawn (#1147) */
	ramoops_putc(c);
}

static inline void cons_said(char c)
{
	cons_said_but(c, 0);
}

/*
 * #920: the byte in the ring's slot i, and whether a printf_log_only()
 * queued it.  Under cons_ring_lock.
 */
static inline int cons_ring_slot_log_only(unsigned i)
{
	return (cons_ring_log_only[i / 8] >> (i % 8)) & 1;
}

/*
 * Bytes the wire already has, for the other outputs (#661).
 *
 * boot.S says its first line in 32-bit mode, where nothing in this file can
 * be called, and writes it to the port itself.  It hands the same line here
 * from the higher half, before anything else is said, so that the screen and
 * #373's zone have it too, in its place.  On a machine with no serial port
 * that line went nowhere at all, and #666's replay never had it.
 */
void cons_said_already(const char *s)
{
	for (; *s; s++)
		cons_said(*s);
}
/*
 * #599: cons_tx_lock for a writer that must not wait for ever -- the ring
 * off, the way down, a debugger -- where a processor parked or halted with the
 * lock held would never let go.  A bounded wait; one that fails is remembered
 * (cons_tx_gave_up) so the next caller tries once, until a wait succeeds.
 */
#define	CONS_TX_BOUNDED_SPINS	1000000u

static int	cons_tx_gave_up;

/*
 * #599: whether the lock package can be used at all.  hw_lock reaches the
 * per-CPU block through %gs for its preemption and interrupt counters, and
 * before the boot processor had a block %gs had a zero base: address zero, a
 * page of the interrupt vector table in the kernel's own space and an
 * unmapped one in the self-tests' pmap (found in review: the first early byte
 * through the locked path would have faulted there).  The boot block answers
 * there now (#665), but until percpu_selftest() there is still one processor
 * and nothing to exclude, and the console takes no lock -- the rule pci_cfg.c
 * and ioapic.c follow for the same reason.
 */
static int	cons_locks_usable;

void cons_percpu_ready(void)
{
	cons_locks_usable = 1;
}

static int cons_tx_lock_bounded(void)
{
	unsigned int i, n = cons_tx_gave_up ? 1 : CONS_TX_BOUNDED_SPINS;

	for (i = 0; i < n; i++) {
		if (hw_lock_try(&cons_tx_lock)) {
			cons_tx_gave_up = 0;
			return 1;
		}
		cpu_pause();
	}
	cons_tx_gave_up = 1;
	return 0;
}

/*
 * The panel, painted from the grid by whoever just handed bytes over, once
 * the port's lock is let go (#1147).
 *
 *   the ring off      early boot before printf_init(), and the way down: now,
 *                     waiting a bounded time for a painter elsewhere --
 *                     nobody else is going to, and the machine may stop at
 *                     the next line;
 *   interrupts on     waiting for a painter elsewhere, which slows this
 *                     thread and nothing else;
 *   interrupts off    not at all, once a thread has run.  An interrupt
 *                     handler, or a writer inside a masked hold, leaves its
 *                     rows to the next drainer with interrupts on or to an
 *                     idle processor (cons_drain()): the screen's time is a
 *                     device's, and is not paid with the clock stopped.
 *                     Before any thread has run it paints if no painter is at
 *                     work: setup_main() runs masked with no tick yet to
 *                     stop, and on a machine whose only output is the screen
 *                     nothing else would paint a boot that stopped there.
 *
 * An idle processor (CONS_DRAIN_DEFERRED) only tries, as the rest of its drain
 * does: it must be ready for a thread, and a painter at work elsewhere paints
 * what is marked before it stops.
 */
static void cons_paint(void)
{
	if (!cons_async_on)
		fbcons_paint(FBCONS_PAINT_NOW);
	else if (interrupts_enabled())
		fbcons_paint(FBCONS_PAINT_WAIT);
	else if (percpu_active_thread() == 0)
		fbcons_paint(FBCONS_PAINT_TRY);
}

static void cons_paint_after(unsigned site)
{
	if (site != CONS_DRAIN_DEFERRED || !cons_async_on)
		cons_paint();
	else if (interrupts_enabled() || percpu_active_thread() == 0)
		fbcons_paint(FBCONS_PAINT_TRY);
}

/*
 * 🔑 ONE PROCESSOR'S REPORT AT A TIME (#659).
 *
 * A fatal trap's report goes to the wire a byte at a time, and so does every
 * other processor's console: an application processor's "no handler" came out
 * interleaved byte by byte with the boot processor's next lines under KVM,
 * "no handler — halted" unreadable, on every boot of a campaign.  Linux's
 * answer is printk_cpu_sync, a report at a time with the owner free to nest;
 * this is that, bounded.  A reporter holds it for its whole report, and again
 * from inside it (a backtrace, a fault in the report, an NMI); every other
 * processor's byte to the wire -- written directly or drained from the ring --
 * waits while it is held, for at most CONS_REPORT_CYCLES, and once a wait has
 * run that long it is not paid again for the same report: the holder may be
 * the processor that will never let go.  Keyed by APIC id, which a processor
 * can read before its per-CPU page; before cons_percpu_ready() there is one
 * processor, and nothing to wait for.  It replaces trap.c's backtrace lock,
 * which kept two backtraces apart and nothing else.
 */
#define	CONS_REPORT_NOBODY	0xFFFFFFFFu
#define	CONS_REPORT_CYCLES	4000000000ULL	/* a second at 4 GHz, more below */

static volatile uint32_t	cons_report_owner = CONS_REPORT_NOBODY;
static unsigned			cons_report_depth;
static volatile uint32_t	cons_report_epoch;
static volatile uint32_t	cons_report_waited_out = ~0u;

static uint32_t cons_report_me(void)
{
	return lapic_present() ? lapic_id() : 0;
}

static void cons_wire_put(char c, int locked);

void cons_report_begin(void)
{
	uint32_t me, seen, seen_epoch;
	uint64_t t0;

	if (!cons_locks_usable)
		return;
	me = cons_report_me();
	if (cons_report_owner == me) {
		cons_report_depth++;
		return;
	}
	seen = cons_report_owner;
	seen_epoch = cons_report_epoch;
	t0 = rdtsc_ordered();
	while (!__sync_bool_compare_and_swap(&cons_report_owner,
					     CONS_REPORT_NOBODY, me)) {
		uint32_t owner = cons_report_owner;

		/*
		 * #702: the report is taken FROM the holder this processor
		 * waited for, by an exchange, and a holder that took it in the
		 * meantime gets a whole bound of its own.  It was taken by a
		 * plain store, and two processors whose waits for the same
		 * holder ran out together both took it, 9471 cycles apart,
		 * and said their reports at once, a byte of each in turn.
		 */
		if (owner != seen || cons_report_epoch != seen_epoch) {
			seen = owner;
			seen_epoch = cons_report_epoch;
			t0 = rdtsc_ordered();
		} else if (owner != CONS_REPORT_NOBODY &&
			   rdtsc_ordered() - t0 >= CONS_REPORT_CYCLES &&
			   __sync_bool_compare_and_swap(&cons_report_owner,
							owner, me)) {
			/* a holder that never let go: the report is said */
			break;
		}
		cpu_pause();
	}
	cons_report_depth = 0;
	cons_report_epoch++;

	/*
	 * #702: and on a line of its own.  A processor stopped, or made to
	 * wait, in the middle of a line leaves the wire there, and the first
	 * line of a report came out glued to it -- "#7   cpu 3 backtrace", a
	 * whole line of neither.  The other line stays cut; this one does not.
	 * Asked under the port's lock, which every byte to the wire is written
	 * under, so that no byte lands between the question and the newline.
	 */
	{
		int locked = cons_tx_lock_bounded();

		if (cons_last_said != 0 && cons_last_said != '\n')
			cons_wire_put('\n', locked);
		if (locked)
			hw_lock_unlock(&cons_tx_lock);
		cons_paint();	/* #1147: after the hold */
	}
}

void cons_report_end(void)
{
	if (!cons_locks_usable || cons_report_owner != cons_report_me())
		return;
	if (cons_report_depth > 0) {
		cons_report_depth--;
		return;
	}
	__sync_synchronize();
	cons_report_owner = CONS_REPORT_NOBODY;
}

/* Whether another processor holds a report this one has not waited out. */
static int cons_report_elsewhere(void)
{
	uint32_t owner = cons_report_owner;

	return owner != CONS_REPORT_NOBODY && cons_locks_usable
	       && owner != cons_report_me()
	       && cons_report_waited_out != cons_report_epoch;
}

static void cons_report_wait(void)
{
	uint32_t owner, epoch;
	uint64_t t0;

	if (!cons_report_elsewhere())
		return;
	owner = cons_report_owner;
	epoch = cons_report_epoch;
	t0 = rdtsc_ordered();
	while (cons_report_owner == owner && cons_report_epoch == epoch) {
		if (rdtsc_ordered() - t0 >= CONS_REPORT_CYCLES) {
			cons_report_waited_out = epoch;
			return;
		}
		cpu_pause();
	}
}

/*
 * One byte to the port, the port's lock held if `locked' (#599, #702).
 *
 * Before the port, and not after: a byte the transmitter refuses is still a
 * byte this kernel said, and on a machine where the screen is the only output
 * there is, dropping it from the screen because a wire nobody is reading
 * would not take it is the wrong way round.  And under the lock, so that the
 * last byte said is the last the wire has, which is what a report asks before
 * its first line (cons_report_begin).
 */
static void cons_wire_put(char c, int locked)
{
	cons_said(c);

	/*
	 * Somebody else drives this chip now (#497).  fbcons above has the
	 * byte and klog had it before either of them, so this is a byte that
	 * changes destination and not a byte that is lost -- which is why it
	 * is not counted as dropped.
	 */
	if (cons_port_given_away)
		return;

	/*
	 * #599: the bound is for a holder that is parked or halted and will
	 * never let go; after it the byte goes only if the latch is closed --
	 * a processor parked in a divisor sequence leaves it open (found in
	 * review: a printf on a third processor went into DLL) -- and the
	 * failure is remembered until a wait succeeds, so the bytes after it
	 * do not each pay the bound.
	 */
	if (!locked && cons_locks_usable && (inb(COM1 + UART_LCR) & 0x80)) {
		cons_tx_dropped_count++;
		return;
	}
	if (cons_tx_room(1) == 0) {
		cons_tx_dropped_count++;
	} else {
		outb(COM1 + UART_DATA, (uint8_t)c);
		if (cons_fifo_room != 0)
			cons_fifo_room--;
	}
}

/*
 * #599: under the port's lock, with a bound, once the lock package can be
 * used (before cons_percpu_ready there is one processor and no lock).  This
 * path runs with the ring off -- early boot, and the way down, where the other
 * processors may still be running (a DDB entry drains the ring before it
 * stops them).
 */
static void cons_wire_byte(char c)
{
	int locked;

	/*
	 * Not inside another processor's report (#659) -- and not between a
	 * report's start and its first line either (#702).  The wait was for
	 * the report found here, and the byte went as soon as that one ended:
	 * into the next one, begun meanwhile by another processor, whose first
	 * line it then led -- "7  cpu 0 backtrace", and "clo   cpu 3
	 * backtrace" in a campaign's boot.  So the question is asked again with
	 * the port's lock held, which a report's first newline takes too, and
	 * a byte that finds another report there waits for that one as well.
	 */
	for (;;) {
		cons_report_wait();
		locked = cons_locks_usable ? cons_tx_lock_bounded() : 0;
		if (!locked || !cons_report_elsewhere())
			break;
		hw_lock_unlock(&cons_tx_lock);
	}
	cons_wire_put(c, locked);
	if (locked)
		hw_lock_unlock(&cons_tx_lock);
	cons_paint();	/* #1147: after the hold */
}

void cons_putc_wire(char c)
{
	cons_wire_byte(c);
}

/*
 * #599: the divisor, set by the kernel for the task that holds COM1
 * (device_io_port_set_divisor): LCR with bit 7, DLL, DLM, the latch read back
 * while open, LCR as it was, under cons_tx_lock -- which every THR write from
 * the drain takes.  By the time a driver holds COM1 the console has stepped
 * back from the port (cons_port_given_away), so this is uncontended in the
 * ordinary case; the lock orders it against the take-back when the driver
 * lets go (cons_port_reclaim).  The way down takes the port back without
 * touching LCR; a latch a parked or stopped sequence left open is closed by
 * DDB's session or by a halt's cons_port_close_latch(), and every THR write
 * after the take-back waits for this lock, bounded.  Answers what the latch
 * held; the caller says it (device_md_io_set_divisor).
 */
unsigned int cons_set_divisor(unsigned int divisor)
{
	uint8_t		lcr;
	unsigned int	readback;

	hw_lock_lock(&cons_tx_lock);
	lcr = inb(COM1 + UART_LCR) & (uint8_t)~0x80u;
	outb(COM1 + UART_LCR, lcr | 0x80u);
	outb(COM1 + 0, (uint8_t)(divisor & 0xFFu));
	outb(COM1 + 1, (uint8_t)((divisor >> 8) & 0xFFu));
	readback = inb(COM1 + 0) | ((unsigned int)inb(COM1 + 1) << 8);
	outb(COM1 + UART_LCR, lcr);
	hw_lock_unlock(&cons_tx_lock);
	return readback;
}

/*
 * #599: a COM1 register reached by the task that holds it
 * (device_io_port_read/write, one byte), under the same lock, so it cannot
 * land inside cons_set_divisor's sequence -- a THR write into DLL, an LCR
 * write closing the latch before DLM -- nor be overwritten by the LCR it
 * restores.  LCR bit 7 is refused before this; it is cleared here as well,
 * because a latch opened by one locked write and left open is a latch the
 * next byte lands in.
 */
unsigned int cons_port_in(unsigned int port)
{
	unsigned int v;

	hw_lock_lock(&cons_tx_lock);
	v = inb((uint16_t)port);
	hw_lock_unlock(&cons_tx_lock);
	return v;
}

void cons_port_out(unsigned int port, unsigned int value)
{
	if (port == COM1 + UART_LCR)
		value &= ~0x80u;
	hw_lock_lock(&cons_tx_lock);
	outb((uint16_t)port, (uint8_t)value);
	/*
	 * #373: a byte the task holding COM1 sent -- uart.so's output, which
	 * never passes the three places above -- is the console's all the same,
	 * and the zone keeps it.  A write to the data register here is a byte
	 * and never a divisor: the latch cannot be open, since the LCR write
	 * above clears bit 7 and cons_set_divisor() closes it inside its hold.
	 */
	if (port == COM1 + UART_DATA)
		ramoops_putc((char)value);
	hw_lock_unlock(&cons_tx_lock);
}

/*
 * Hand ONE byte from the ring to the port.
 *
 * 🔴 ONE BYTE PER HOLD, AND THAT IS THE WHOLE POINT.  hw_lock masks
 * interrupts and holds preemption off for as long as it is held, so the
 * length of this section is the length of the window this change exists to
 * shorten.  A whole line under one hold would have moved that window off
 * printf_lock and onto this lock, unchanged; taking the port for one byte
 * makes the window ONE BYTE -- a constant the kernel chooses, where it used
 * to be the length of a line that ring 3 chooses, up to CONSOLE_CHUNK bytes
 * through consolewrite().
 *
 * ⚠️ Chunking would not have bought the FIFO back: cons_fifo_room outlives a
 * hold, so a look at the transmitter still buys sixteen bytes (#567) across
 * sixteen holds.  What the hold costs on top is one exchange per byte,
 * against a device that costs 83 us -- three orders of magnitude apart.
 *
 * ⚠️ And the honest caveat, which is about the metal and not about this
 * code.  Under both accelerators the wait inside cons_tx_room() is nothing:
 * the slowest healthy byte of every boot so far polled ZERO times, because
 * qemu's transmitter has room again before the `outb' that filled it
 * returns.  On a real wire the sixteenth byte waits for the FIFO to empty --
 * some 1.4 ms at 115200 -- and that wait is inside this hold.  It is a
 * property of the port rather than of the caller's line, which is the
 * difference that matters, but it is not zero and saying otherwise would be
 * a claim no boot has checked.
 *
 * Returns 1 if a byte went, 0 if the port would not take one or the ring
 * turned out to be empty.
 */
static int cons_tx_one(int may_wait)
{
	char	c = 0;
	int	went = 0;
	int	log_only = 0;

	/*
	 * Not inside another processor's report (#659): a drain that may wait
	 * waits for it, bounded; one that may not leaves the byte in the ring.
	 */
	for (;;) {
		if (may_wait)
			cons_report_wait();
		else if (cons_report_elsewhere())
			return 0;

		if (may_wait)
			hw_lock_lock(&cons_tx_lock);
		else if (!hw_lock_try(&cons_tx_lock))
			return 0;

		/* #702: asked again under the lock, as cons_wire_byte() does */
		if (!cons_report_elsewhere())
			break;
		hw_lock_unlock(&cons_tx_lock);
		if (!may_wait)
			return 0;
	}

	if (cons_tx_room(may_wait) == 0) {
		/*
		 * No room, and this caller was allowed to wait for it: the
		 * port is stuck, which #551 treats as a condition and not an
		 * event.  So the queue goes rather than standing between the
		 * machine and everything it prints from here on -- klog still
		 * holds every byte of it, and cons_cost_report() says how many
		 * were lost.  A caller that would not wait simply leaves them
		 * for the next writer, or an idle processor's drain.
		 */
		if (may_wait) {
			/*
			 * ⚠️ Handed over on the way out (#568).  These bytes
			 * are lost to the wire, which is what a stuck port
			 * means; they are not lost to the screen, which is
			 * working, nor to the zone.  Bounded by the ring, and
			 * only the grid's cells here: the panel is painted
			 * after the hold (#1147).
			 */
			hw_lock_lock(&cons_ring_lock);
			while (cons_ring_head != cons_ring_tail) {
				unsigned i = cons_ring_tail++ % CONS_RING_SIZE;

				cons_said_but(cons_ring[i],
					      cons_ring_slot_log_only(i));
				cons_tx_dropped_count++;
			}
			hw_lock_unlock(&cons_ring_lock);
		}
		hw_lock_unlock(&cons_tx_lock);
		return 0;
	}

	hw_lock_lock(&cons_ring_lock);
	if (cons_ring_head != cons_ring_tail) {
		unsigned i = cons_ring_tail++ % CONS_RING_SIZE;

		c = cons_ring[i];
		log_only = cons_ring_slot_log_only(i);
		went = 1;
	}
	hw_lock_unlock(&cons_ring_lock);

	if (went) {
		/*
		 * The screen's grid unless log-only (#920), the zone (#568,
		 * #373); the panel is painted after this hold (#1147).
		 */
		cons_said_but(c, log_only);
		/* And not to the port, if it is no longer ours (#497). */
		if (!cons_port_given_away) {
			outb(COM1 + UART_DATA, (uint8_t)c);
			/* Guarded against the unlocked writer: see
			 * cons_putc_wire(). */
			if (cons_fifo_room != 0)
				cons_fifo_room--;
		}
	}

	hw_lock_unlock(&cons_tx_lock);
	return went;
}

/*
 * Hand over what is queued, and count where it was done from.
 *
 * 🔑 A DRAINER OWES THE RING WHAT IT FOUND, not what arrives while it works.
 * Without that, a processor that started draining while others kept printing
 * would stay here for as long as they cared to print -- the unbounded wait of
 * #551 rebuilt out of other people's lines.  The snapshot is taken unlocked,
 * which is right: it is a budget and not an invariant.
 *
 * 🔴 AND THE IDLE LOOP'S OWES NOTHING ONCE ITS PROCESSOR HAS A THREAD (#849).
 * It was handed one meanwhile, and that one waited for the rest of the ring:
 * up to 4096 bytes, 139 ms on a GitHub runner.  It looks before each byte.
 *
 * #1147: and the panel after every byte, once the port's lock is let go, as
 * cons_paint_after() says for the site -- so that the screen keeps step with
 * the wire, at most a glyph behind it.  The wire's cycles are the drain's
 * without the painting between its bytes, which cons_cost_report() takes off
 * a line's window apart; fbcons's count is every processor's, and what another
 * painted meanwhile is taken off here and added there alike.
 *
 * 🔴 AND A DEFERRED DRAIN IN AN INTERRUPT HANDLER IS COUNTED: the tick made one
 * at every tick until #1147, and the quiet census says WRONG of any.
 */
static unsigned cons_drain_run(int may_wait, unsigned site)
{
	unsigned	owed, sent;
	int		idle;
	uint64_t	t0, p0, t, p;

	owed = cons_ring_head - cons_ring_tail;
	if (owed == 0)
		return 0;

	idle = machine_idle_loop();
	if (site == CONS_DRAIN_DEFERRED && !idle)
		cons_drains_in_interrupt_count++;
	p0 = fbcons_paint_cycles();
	t0 = rdtsc_ordered();
	for (sent = 0; sent < owed; sent++) {
		if (site == CONS_DRAIN_DEFERRED && machine_idle_wanted())
			break;
		if (!cons_tx_one(may_wait))
			break;
		if (idle)
			machine_idle_piece();
		cons_paint_after(site);
	}
	if (sent != 0)
		cons_drain_counts[site]++;	/* not one that moved none */
	t = rdtsc_ordered() - t0;
	p = fbcons_paint_cycles() - p0;
	cons_wire_cycles_count += t - (p < t ? p : t);
	return sent;
}

/*
 * Push what the port will take right now and return.  Never waits -- neither
 * for the port's lock nor for the transmitter, nor for a painter -- so it is
 * safe from the idle loop, which must be ready for a thread; what it cannot
 * place stays in the ring for the next visit.  And the panel after it, the
 * rows a writer with interrupts masked handed over and did not paint, unless
 * a painter is at work elsewhere (cons_paint_after(), #1147).
 *
 * 🔴 NOT FROM THE CLOCK TICK, which called this before it armed the next
 * tick until #1147, with interrupts masked: a byte's glyph was drawn there,
 * and on GitHub's Intel 6975P-C runners under KVM a drain of 186 bytes held
 * the tick 0.52 s, and one 13.6 s -- the clock stopped for as long, and every
 * tick of it lost.  It got out nothing a writer had not: a writer waits for
 * the port's lock and hands over the whole ring, its own bytes and whatever
 * was queued before them, so the only bytes left behind are those queued
 * with no flush after them -- cons_printf() with the ring on -- which the
 * next writer or an idle processor hands over.
 *
 * The unlocked look at the two indices inside cons_drain_run() is what keeps
 * this off the port entirely when there is nothing to send, and that is also
 * what keeps the ring's side off the lock on the way down: once the ring is
 * empty and cons_async_set(0) has run, no drainer takes cons_tx_lock again.
 * #599: other takers do -- uart.so's register and divisor RPCs, and the
 * tick's poll -- so a processor can still be stopped or parked holding it;
 * see cons_tx_lock_bounded() and cons_ddb_session().
 */
void cons_drain(void)
{
	(void) cons_drain_run(0, CONS_DRAIN_DEFERRED);
	cons_paint_after(CONS_DRAIN_DEFERRED);
}

/*
 * ── The idle loop's turn (#849) ───────────────────────────────────────
 *
 * What the idle loop prints is queued and no more (cons_flush()), and this is
 * what hands it over: a byte at a time, for as long as the processor has
 * nothing to run, and before it waits.  Until #849 its printf() handed over
 * the whole line as any thread's does, waiting for the port.
 *
 *   cons_writers	the threads handing over what they printed, and what
 *			they found.  While one is at it the loop leaves it the
 *			ring, and may wait, unless some of what is there is a
 *			loop's own, which that one may not have found.
 *   cons_idle_upto	where a loop's own end, in the ring's count of bytes.
 *   cons_idle_drainer	the idle processor at it, its number + 1, or zero.
 *			One at a time: the port takes a byte at a time, and
 *			the others would do no more than contend for its lock.
 *   cons_idle_tail	how far the ring had been handed over when that one
 *   cons_idle_since	last saw it move, and when that was.
 *
 * 🔑 NOTHING QUEUED WITH NOBODY TO HAND IT OVER.  A processor that finds
 * another at it leaves its lines to that one, which looks at the ring once more
 * after it has let go: each of the two writes and then reads with a locked
 * instruction between, so one of them sees the other.  And who goes while there
 * is something left that nobody is at -- a processor that has a thread to run,
 * or the last of the writers, which hands over what it found and no more --
 * notes it, for the next one that is idle (machine_idle_note()).
 *
 * 🔴 AND WHAT THE LOOP SAYS FINDS ROOM.  A full ring makes whoever prints wait
 * for the port (cons_queue()), and the loop would, with its processor handed a
 * thread: it says a line or a few of them a pass, and not before the ring has
 * CONS_IDLE_ROOM free for them and for what others print meanwhile.
 *
 * It does not contend for the port with a thread, whose bytes come first, until
 * nothing has moved for CONS_IDLE_WRITER_US: that thread was taken off its
 * processor.  And where nothing moves with the port asked, for want of room or
 * for another processor's report (#659), it gives up after CONS_IDLE_STALL_US
 * and waits: what is queued is then the next writer's, who waits within #551's
 * bound, and its own next pass's.  Sixteen bytes, a whole FIFO, take 1.4 ms on
 * a wire at 115200 baud.
 */
#define	CONS_IDLE_ROOM		(CONS_RING_SIZE - 1024)
#define	CONS_IDLE_WRITER_US	5000
#define	CONS_IDLE_STALL_US	20000

static volatile uint32_t cons_writers;
static volatile unsigned cons_idle_upto;	/* under cons_ring_lock */
static volatile uint32_t cons_idle_drainer;
static unsigned		cons_idle_tail;		/* these two the drainer's */
static uint64_t		cons_idle_since;

static int cons_idle_owes(void)
{
	return cons_ring_head != cons_ring_tail || fbcons_owes();
}

/* Whether nothing has moved for so long. */
static int cons_idle_still_for(uint64_t us)
{
	uint64_t	rate = tsc_hz();

	return rate == 0 || rdtsc() - cons_idle_since > us * (rate / 1000000);
}

/*
 * This processor is the one at it, or has become it.  The exchange is not
 * spared where the word already names another: it is a locked instruction, and
 * what this processor queued is seen by that one after it.
 */
static int cons_idle_take(uint32_t me)
{
	if (cons_idle_drainer != me) {
		if (atomic_cmpxchg32(&cons_idle_drainer, 0, me) != 0)
			return 0;
		cons_idle_since = 0;
	}
	if (cons_idle_since == 0 || cons_idle_tail != cons_ring_tail) {
		cons_idle_tail = cons_ring_tail;
		cons_idle_since = rdtsc() | 1;
	}
	return 1;
}

int cons_idle(int mycpu)
{
	uint32_t	me = (uint32_t) mycpu + 1;
	int		stuck = 0;

	if (!cons_async_on)
		return 0;
	while (cons_idle_owes() && !stuck) {
		if (cons_writers != 0 &&
		    (int) (cons_idle_upto - cons_ring_tail) <= 0)
			break;			/* a thread is at it */
		if (!cons_idle_take(me))
			break;			/* another processor is */
		if (cons_writers != 0 &&
		    !cons_idle_still_for(CONS_IDLE_WRITER_US))
			return 1;

		cons_drain();
		if (machine_idle_wanted())
			return 1;		/* cons_idle_leave() lets go */
		if (cons_idle_owes()) {
			if (cons_ring_tail != cons_idle_tail ||
			    !cons_idle_still_for(CONS_IDLE_STALL_US))
				return 1;
			stuck = 1;
		}
		(void) atomic_swap32(&cons_idle_drainer, 0);
	}
	if (cons_idle_drainer == me)
		(void) atomic_swap32(&cons_idle_drainer, 0);
	return !stuck && CONS_RING_SIZE - cons_queued() < CONS_IDLE_ROOM;
}

#if	UROS_DEVELOPMENT
static volatile uint32_t	cons_idle_alone[NCPUS];
#endif

int cons_idle_leave(int mycpu)
{
	int	nobody;

	if (cons_idle_drainer == (uint32_t) mycpu + 1)
		(void) atomic_swap32(&cons_idle_drainer, 0);
	nobody = cons_idle_drainer == 0 && cons_writers == 0 &&
		 cons_idle_owes();
#if	UROS_DEVELOPMENT
	cons_idle_alone[mycpu] += nobody;
#endif
	return nobody;
}

#if	UROS_DEVELOPMENT
int cons_idle_who(void)
{
	return (int) cons_idle_drainer - 1;
}

uint32_t cons_idle_left_alone(int cpu)
{
	return cons_idle_alone[cpu];
}
#endif

/*
 * #849: what is queued goes before a byte that is written at once.
 *
 * The ring is turned off with the other processors still running, by the one
 * that takes the machine down, and that one then hands over what is in it
 * (cons_async_set()).  A line that another printed meanwhile went straight to
 * the port, among those bytes, one of each in turn: "quiqet_cuensus: coinsolee
 * ts_o far", at the halt that ends entry 6.  What the idle loop says is queued
 * and no more, so its next line finds the one before it still there.
 *
 * So whoever has a byte for the port hands over what is queued, along with that
 * one, and its own after it.  With a try at the port's lock and no more, and
 * CONS_QUEUED_CYCLES without a byte gone: a processor parked with that lock
 * held, or a port that takes nothing, does not keep a line from who has it to
 * say.  That wait is not paid again for the same bytes, and the bytes that went
 * ahead of them are counted (cons_ring_report()).
 */
#define	CONS_QUEUED_CYCLES	400000000ULL	/* 0.1 s at 4 GHz */

static unsigned		cons_queued_left = ~0u;	/* the tail that did not move */
static unsigned		cons_ahead_count;

static void cons_queued_first(void)
{
	unsigned	tail = cons_ring_tail;
	uint64_t	t0 = 0;

	while (cons_ring_head != cons_ring_tail) {
		if (cons_ring_tail == cons_queued_left) {
			cons_ahead_count++;
			return;
		}
		cons_report_wait();
		if (cons_tx_one(0))
			cons_paint();
		if (t0 == 0 || cons_ring_tail != tail) {
			tail = cons_ring_tail;
			t0 = rdtsc_ordered();
		} else if (rdtsc_ordered() - t0 >= CONS_QUEUED_CYCLES)
			cons_queued_left = tail;
		else
			cpu_pause();
	}
}

unsigned cons_ahead(void)
{
	return cons_ahead_count;
}

/*
 * Get what is queued onto the wire, waiting for the transmitter within the
 * bound of #551, and onto the panel a byte at a time (cons_drain_run()) --
 * and then the rows a writer with interrupts masked left (cons_paint(),
 * #1147), which find this writer here even when another drained its bytes.
 *
 * This is what printf() calls once it has let printf_lock go, so the device
 * time is paid by the thread that printed -- as it always was -- but outside
 * the window where that thread cannot be rescheduled and takes no interrupt.
 *
 * #849: but for the idle loop, whose processor may be handed a thread while it
 * prints, and which hands its lines over by itself (cons_idle()).
 */
static void cons_flush_now(void)
{
	(void) atomic_add32(&cons_writers, 1);
	(void) cons_drain_run(1, CONS_DRAIN_WRITER);
	cons_paint();
	if (atomic_add32(&cons_writers, (uint32_t) -1) == 1 && cons_async_on &&
	    cons_idle_owes())
		machine_idle_note();
}

void cons_flush(void)
{
	if (machine_idle_loop())
		return;
	cons_flush_now();
}

#if	UROS_DEVELOPMENT
void cons_queue_text(const char *text)
{
	simple_lock(&printf_lock);
	for (; *text; text++)
		cons_queue(*text, 1);
	simple_unlock(&printf_lock);
}
#endif

/*
 * The framebuffer, handed to the task that maps it and taken back when the
 * last mapping goes (#499).  See cons.h.
 *
 * 🔑 ANNOUNCED WHILE THE KERNEL STILL DRAWS.  The line is the last the screen
 * gets from the kernel, and it says why: so it is said and flushed -- the drain
 * draws it -- before fbcons_hand_over() raises the flag, as COM1's handover
 * says itself on the wire before it goes quiet.
 *
 * ⚠️ AND WHERE TO READ THE KERNEL FROM THEN ON, AS IT IS.  COM1 only while its
 * hand-over has not been said and a UART answers there: the first version named
 * COM1 always, and omen, which has none -- nor have pavillion and OMEGA (#670)
 * -- said it on the screen it was giving away.  In the char build fb_test lets
 * the screen go before char_server takes COM1, so the lists as they are never
 * show the other ends; a VT server holding both (#501) will.
 */
void cons_fb_release(unsigned long task)
{
	const char *goes;

	if (!fbcons_present())
		return;
	simple_lock(&printf_lock);
	cons_fb_said_given = 1;
	if (cons_port_said_given)
		goes = "klog alone, COM1 being its driver's";
	else if (cons_uart_answered == 0)
		goes = "klog alone, no UART answering at COM1";
	else if (cons_uart_answered < 0)
		goes = "klog, and to COM1 if a UART answers there";
	else
		goes = "COM1 and klog";
	cons_printf("UrMach x86-64: console: the framebuffer is handed to task "
		    "0x%lx; this kernel draws on it no longer, and its output "
		    "goes on to %s (#499)\n", task, goes);
	simple_unlock(&printf_lock);
	cons_flush();
	fbcons_hand_over();
}

void cons_fb_reclaim(unsigned long task)
{
	if (!fbcons_present())
		return;
	fbcons_take_back();
	simple_lock(&printf_lock);
	cons_fb_said_given = 0;
	cons_printf("UrMach x86-64: console: the framebuffer is this kernel's "
		    "again, task 0x%lx having let it go (#499)\n", task);
	simple_unlock(&printf_lock);
	cons_flush();
}

/*
 * Hand COM1 over, and take it back (#497).  See cons.h for why.
 */
unsigned int cons_port_release(void)
{
	if (cons_port_given_away)
		return cons_port_klog_from;

	/*
	 * 🔑 EMPTY THE RING FIRST, AND THE CHIP AFTER IT.  Whatever is queued
	 * was said while the port was still ours, and the new owner is about
	 * to program the line and reset both FIFOs -- so a byte still sitting
	 * in the ring when the flag goes up would reach the screen and never
	 * the wire, and a byte still in the transmitter would be erased
	 * mid-flight.  Draining here is the difference between handing over a
	 * port and abandoning one.
	 */
	/*
	 * 🔑 ANNOUNCED ON THE WIRE, WHICH MEANS BEFORE THE FLAG AND NOT AFTER.
	 * This line's whole job is to tell whoever is reading the serial log
	 * why it is about to go quiet; printed after the handover it would go
	 * to the framebuffer and the klog ring -- to everywhere except the
	 * reader it is addressed to.
	 */
	/*
	 * ⚠️ UNDER printf_lock, LIKE EVERY LINE THIS KERNEL SAYS (#775).  The
	 * announcement went into the ring with nothing held, and a line another
	 * processor was saying at the same moment came out inside it, byte for
	 * byte: `COM1 handed over to its dr i swveep task_tereminate ...'.  Only
	 * the saying is under the lock -- the flush below stays outside it, so
	 * the window the lock holds is not the whole ring, as the note under it
	 * asks.
	 */
	/*
	 * #499: the screen only while fbcons draws on it and no task has been
	 * handed it -- the line named the framebuffer in every boot, with -f or
	 * without it, and whoever held it.
	 */
	simple_lock(&printf_lock);
	cons_port_said_given = 1;
	cons_printf("UrMach x86-64: console: COM1 handed over to its driver; "
		    "this kernel's output goes to %s from here (#497)\n",
		    !fbcons_present() ? "klog alone" :
		    cons_fb_said_given ? "klog alone, the framebuffer being "
					 "a task's" :
		    "klog and the framebuffer");
	simple_unlock(&printf_lock);

	cons_flush();

	/*
	 * 🔥 UNDER printf_lock, AND THE FIRST VERSION WAS NOT.  Draining the
	 * ring and waiting for the transmitter covers every byte that has
	 * been SAID; it does not cover a line another processor is in the
	 * middle of saying.  #538's four-processor boot showed exactly that:
	 * cap_test's line reached the wire up to "must N", the flag went up,
	 * the rest of it went to klog and the framebuffer -- and the forwarder
	 * starts at klog's tip, so that tail never reached the wire at all.
	 * Every printf() holds printf_lock for the length of its line and
	 * consolewrite() for the length of its chunk, so holding it here means
	 * nobody is mid-line when the port changes hands.
	 *
	 * ⚠️ The masked window is the SECOND flush, which is only what arrived
	 * since the first one a moment ago, and the bounded wait for the
	 * transmitter -- not the whole ring.  Lock order: this is a spin lock,
	 * the table mutex is not held (device_master.c calls this hook after
	 * unlocking, with the mutex that keeps the hand-overs in order, #1213),
	 * and the ring locks nest inside it as they do under every printf().
	 */
	simple_lock(&printf_lock);
	cons_flush();
	hw_lock_lock(&cons_tx_lock);	/* #599: the flag's lock, see its note */
	{
		/*
		 * ⚠️ BOUNDED, because #551 is what an unbounded wait on this
		 * chip costs and this is the same chip.  A transmitter that
		 * never empties is a transmitter nobody is going to rescue by
		 * waiting longer, and the handover has to complete either way:
		 * the alternative to giving up here is a kernel that stops
		 * because a serial port would not drain.
		 */
		unsigned spins = 0;

		while ((inb(COM1 + UART_LSR) & LSR_THR_EMPTY) == 0) {
			if (++spins >= CONS_THRE_SPINS)
				break;
			cpu_pause();
		}
	}
	cons_port_lcr = inb(COM1 + UART_LCR) & (uint8_t)~0x80u;
	cons_port_given_away = 1;
	hw_lock_unlock(&cons_tx_lock);
	/*
	 * 🔥 THE CURSOR, HERE, UNDER THE SAME LOCK.  The first forwarder
	 * skipped klog to its own tip when it started, milliseconds after
	 * this flag went up -- and every line the kernel said in between,
	 * including the one naming why a task had just died, was in the
	 * ring, off the wire, and never forwarded.  Found while reading a
	 * boot in which cap_test terminated eight lines after the handover
	 * with nothing to say why.
	 */
	cons_port_klog_from = (unsigned int) klog_cursor();
	simple_unlock(&printf_lock);
	return cons_port_klog_from;
}

/*
 * #599: the way down takes the port back -- the flag, and nothing else.  It
 * runs BEFORE the other processors are stopped (the ring has to drain while
 * there is a whole machine to drain it), so it takes no lock and does not
 * touch LCR: a write here could land inside a divisor sequence still running
 * on another processor, or be undone by one that opens the latch after it.
 * The latch is the stop's business: cons_ddb_session() for DDB, which also
 * gives the port back to the driver on leaving, and cons_port_close_latch()
 * for a halt.
 */
static int	cons_port_taken_back;	/* from a driver that still holds it */

static void cons_port_take_back(void)
{
	if (cons_port_given_away)
		cons_port_taken_back = 1;
	cons_port_given_away = 0;
}

/*
 * A driver let the port go.  Under cons_tx_lock, so a divisor sequence of
 * the driver's still running on another processor ends before LCR -- the
 * word length, parity and stop bits the console had, not the divisor -- is
 * put back under it.
 */
void cons_port_reclaim(void)
{
	hw_lock_lock(&cons_tx_lock);
	if (cons_port_given_away)
		outb(COM1 + UART_LCR, cons_port_lcr);
	cons_port_given_away = 0;
	cons_port_taken_back = 0;
	cons_port_said_given = 0;	/* #499: for the framebuffer's line */
	hw_lock_unlock(&cons_tx_lock);
}

/*
 * #599: DDB's session on COM1, from after the others are stopped until before
 * they are let go (ddb_enter), outermost only.  Entry saves LCR and closes the
 * latch a processor parked in the middle of a divisor sequence may have left
 * open; DDB's bytes then go without the port's lock when that parked
 * processor holds it (the bounded wait gives up), which is why the latch has
 * to be closed.  Exit puts LCR back exactly, so that sequence goes on where it
 * meant to, and gives the port back to a driver the way down took it from --
 * without that, the driver's input was read by the tick's poll and its
 * divisor sequence raced a console writing THR with no lock, for the rest of
 * the boot (found in review).  No lock at either end: a parked processor may
 * hold cons_tx_lock.
 */
static int	cons_ddb_lcr = -1;

void cons_ddb_session(int entering)
{
	if (entering) {
		cons_ddb_lcr = inb(COM1 + UART_LCR);
		if (cons_ddb_lcr & 0x80)
			outb(COM1 + UART_LCR, (uint8_t)(cons_ddb_lcr & 0x7F));
	} else if (cons_ddb_lcr >= 0) {
		outb(COM1 + UART_LCR, (uint8_t)cons_ddb_lcr);
		cons_ddb_lcr = -1;
		/*
		 * A wait on the port's lock that failed during the session
		 * failed against a parked holder, which is about to run again:
		 * the next writer waits properly.
		 */
		cons_tx_gave_up = 0;
		if (cons_port_taken_back) {
			cons_port_taken_back = 0;
			cons_port_given_away = 1;
		}
		fbcons_ddb_left();	/* #499: and the screen, to its task */
	}
}

/*
 * #599: a halt: the latch closed, so the last words reach the wire as bytes
 * and not as a divisor.  The halt IPI is not waited for, and a processor in a
 * divisor sequence takes it only once the sequence ends, with interrupts back
 * on -- so the latch is looked at under the port's lock, taken with the bound
 * (found in review: closed right after the send, it raced the sequence).
 * From then on every THR write takes the lock too (cons_wire_byte), so a
 * sequence that starts before its processor halts is waited for, not written
 * into.  Without the lock -- a holder that will never let go -- the latch is
 * closed anyway: that holder is stopped.
 */
void cons_port_close_latch(void)
{
	int locked = cons_locks_usable ? cons_tx_lock_bounded() : 0;
	uint8_t lcr = inb(COM1 + UART_LCR);

	if (lcr & 0x80)
		outb(COM1 + UART_LCR, (uint8_t)(lcr & 0x7F));
	if (locked)
		hw_lock_unlock(&cons_tx_lock);
}

int cons_port_is_ours(void)
{
	return cons_port_given_away ? 0 : 1;
}

/*
 * Append one byte, and pay for room if the ring has none.
 *
 * A full ring means this writer is outrunning the wire, and then it drains the
 * ring itself: back pressure, and the price is exactly what the console used
 * to charge every writer for every byte.  It is counted, because a boot that
 * pays it often has a ring that is too small and that is a fact about this
 * ring rather than a guess about it.
 */
static void cons_queue(char c, int log_only)
{
	unsigned tries;

	for (tries = 0; ; tries++) {
		hw_lock_lock(&cons_ring_lock);
		if (cons_ring_head - cons_ring_tail < CONS_RING_SIZE) {
			unsigned i = cons_ring_head++ % CONS_RING_SIZE;
			uint8_t bit = (uint8_t) (1u << (i % 8));

			cons_ring[i] = c;
			/* #920: a slot is reused, so the bit is written
			 * either way */
			if (log_only)
				cons_ring_log_only[i / 8] |= bit;
			else
				cons_ring_log_only[i / 8] &= (uint8_t) ~bit;
			if (machine_idle_loop())
				cons_idle_upto = cons_ring_head; /* #849 */
			hw_lock_unlock(&cons_ring_lock);
			return;
		}
		hw_lock_unlock(&cons_ring_lock);

		if (tries >= CONS_RING_FULL_TRIES) {
			cons_tx_dropped_count++;
			return;
		}
		cons_backpressure_count++;
		cons_flush_now();	/* whoever asks: it is out of room */
	}
}

/*
 * Arm the ring, or take it away.
 *
 * 🔴 TAKING IT AWAY IS ALSO A FLUSH, and in that order: nothing new may be
 * queued from the moment this is called, and what is already queued goes out
 * before it returns, and before any byte that another processor prints
 * meanwhile (#849, cons_queued_first()).  A console that stopped buffering
 * with bytes still buffered would be precisely the failure this has to avoid
 * -- on this target the serial port is the only output there is (#497), so a
 * line that is in a ring and not on the wire is a line lost if the machine
 * stops.
 *
 * The named places that take it away are panic(), the debugger and
 * halt_all_cpus(); the end of a self-test run flushes without disarming,
 * because the machine goes on afterwards.
 *
 * ablations/567-no-ring.patch refuses to arm, which leaves every byte on the
 * synchronous path this file had before -- the other arm of the measurement,
 * in a binary that differs in nothing else.
 */
void cons_async_set(int on)
{
	if (!on) {
		/*
		 * 🔴 AND THE PORT COMES BACK (#497), BEFORE THE DRAIN.
		 *
		 * Every caller of this is the machine dying or being debugged:
		 * halt_cpu(), the stop-the-others path, and DDB entry.  Those
		 * are exactly the moments the handover must not survive --
		 * a panic reaching only klog and a framebuffer is invisible on
		 * a headless box (#373), and a debugger prompt on a line whose
		 * owner is a task that is no longer scheduled is a debugger
		 * nobody can answer.
		 *
		 * ⚠️ A STATED EXCEPTION AND NOT A RACE.  The driver still
		 * believes it owns the chip, so on the way down the two
		 * writers CAN meet -- which is the thing this issue removed
		 * everywhere else.  It is the right trade and it is deliberate:
		 * a message that arrives possibly garbled beats a message that
		 * is lost, and a machine that is stopping has no further use
		 * for the property.
		 *
		 * ⚠️ Before the drain, so the bytes that were queued while the
		 * port was somebody else's still leave on the wire.
		 */
		cons_port_take_back();
		/*
		 * #499: and the screen, from the task that maps the
		 * framebuffer, before the drain for the same reason: what was
		 * queued while it was the task's is drawn now.
		 */
		fbcons_way_down();

		cons_async_on = 0;
		/* #1147: rows a masked writer left, before the drain paints */
		fbcons_paint(FBCONS_PAINT_NOW);
		while (cons_drain_run(1, CONS_DRAIN_DOWN) != 0)
			;
		return;
	}
	cons_async_on = 1;
}

int cons_async(void)
{
	return cons_async_on;
}

void cons_puts(const char *s)
{
	for (; *s; s++)
		cons_putc(*s);
}

void cons_puthex64(uint64_t v)
{
	cons_puts("0x");
	for (int i = 60; i >= 0; i -= 4)
		cons_putc("0123456789abcdef"[(v >> i) & 0xF]);
}

void cons_putdec(uint64_t v)
{
	char buf[20];
	int i = 0;

	if (v == 0) {
		cons_putc('0');
		return;
	}

	while (v > 0) {
		buf[i++] = '0' + (char)(v % 10);
		v /= 10;
	}
	while (i > 0)
		cons_putc(buf[--i]);
}

/*
 * Formatted output (#415).
 *
 * This exists because panic() has to be variadic.  The machine-independent
 * tree declares `void panic(const char *, ...)` and the x86-64 tree defined
 * `void panic(const char *)`, so every panic in MI code was going to hand its
 * arguments to a function that had no way to take them -- and print the
 * format string with the values missing, at the one moment when the values
 * are the whole message.
 *
 * The conversions are the ones the tree actually uses, counted rather than
 * guessed: across every panic() in kern/ ipc/ vm/ device/ intel/ i386/ there
 * are exactly three, %x (54), %s (50) and %d (31).  %u, %c, %p and %% come
 * along because they cost a line each and their absence would be a surprise.
 *
 * The length modifiers are not padding of the set: on this target an address
 * is sixty-four bits and %x prints thirty-two, so without %lx a panic can
 * report half a pointer, which is worse than reporting none.  That is the
 * same defect this audit is looking for, and it would be odd to build it into
 * the tool doing the looking.
 *
 * No field widths, no precision, no padding.  Nothing in the tree asks for
 * them, and a formatter that quietly accepts more than it implements is how
 * you end up trusting output that was never produced.
 */
static void cons_putdec_signed(int64_t v)
{
	if (v < 0) {
		cons_putc('-');
		/* Negated as unsigned: -INT64_MIN does not fit in int64_t. */
		cons_putdec(-(uint64_t)v);
		return;
	}
	cons_putdec((uint64_t)v);
}

static void cons_puthex(uint64_t v, unsigned digits)
{
	for (int i = (int)(digits - 1) * 4; i >= 0; i -= 4)
		cons_putc("0123456789abcdef"[(v >> i) & 0xF]);
}

void cons_vprintf(const char *fmt, va_list ap)
{
	for (; *fmt; fmt++) {
		unsigned longs = 0;
		const char *spec;

		if (*fmt != '%') {
			cons_putc(*fmt);
			continue;
		}

		spec = fmt++;
		while (*fmt == 'l') {
			longs++;
			fmt++;
		}

		switch (*fmt) {
		case 's': {
			const char *s = va_arg(ap, const char *);

			cons_puts(s != 0 ? s : "(null)");
			break;
		}
		case 'c':
			cons_putc((char)va_arg(ap, int));
			break;
		case 'd':
			cons_putdec_signed(longs ? va_arg(ap, int64_t)
					         : va_arg(ap, int));
			break;
		case 'u':
			cons_putdec(longs ? va_arg(ap, uint64_t)
					  : va_arg(ap, unsigned int));
			break;
		case 'x':
			if (longs)
				cons_puthex(va_arg(ap, uint64_t), 16);
			else
				cons_puthex(va_arg(ap, unsigned int), 8);
			break;
		case 'p':
			cons_puthex64((uint64_t)(uintptr_t)
				      va_arg(ap, void *));
			break;
		case '%':
			cons_putc('%');
			break;
		case '\0':
			/* Trailing '%': print it and stop, rather than run off. */
			cons_putc('%');
			return;
		default:
			/*
			 * Unknown conversion.  Its argument cannot be consumed
			 * without knowing its width, so everything after this
			 * is reading the wrong slot -- which is exactly the
			 * kind of quietly wrong output panic must not produce.
			 * The specifier is echoed verbatim so the reader can
			 * see what was asked for, and the rest is abandoned
			 * rather than invented.
			 */
			while (spec <= fmt)
				cons_putc(*spec++);
			cons_puts(" <unsupported conversion, rest dropped>");
			return;
		}
	}
}

void cons_printf(const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	cons_vprintf(fmt, ap);
	va_end(ap);
}

int cons_getc_nowait(void)
{
	if (!(inb(COM1 + UART_LSR) & LSR_DATA_READY))
		return -1;

	return inb(COM1 + UART_DATA);
}

/*
 * #599: the tick's poll for DDB's break character: a byte only from a port
 * that is still the console's, decided under the lock the handover is made
 * under.  Once a driver holds COM1 the byte is its input, and a poll that
 * read it every ten milliseconds took it from under the driver's interrupt.
 * A lock somebody holds -- another processor's drain or one of uart.so's RPCs;
 * never this processor's own, which holds it with interrupts off -- is a
 * tick without a poll, and the next tick asks again.
 */
int cons_poll_getc(void)
{
	int c = -1;

	if (!hw_lock_try(&cons_tx_lock))
		return -1;
	if (!cons_port_given_away)
		c = cons_getc_nowait();
	hw_lock_unlock(&cons_tx_lock);
	return c;
}

int cons_getc(void)
{
	int c;

	while ((c = cons_getc_nowait()) < 0)
		cpu_pause();

	return c;
}

/*
 * Whether a UART answers at COM1 at all (#670).
 *
 * With none, every inb returns 0xFF, and every other register reads as an
 * answer: LSR says the transmitter is empty and a byte is waiting, and the
 * byte is 0xFF.  The scratch register is the one that can tell the two apart,
 * because a chip keeps whatever is written there and an empty bus keeps
 * nothing.  Two patterns, so that a register stuck at either one cannot pass.
 * The same question, asked the same way, that uart.so's probe asks before it
 * claims the port (uart_scratch_test() in servers/char_server/modules/uart.c),
 * so the kernel and the driver mean one thing by "a UART is there".
 *
 * ⚠️ At boot, before the port can be handed over (#497): the scratch register
 * is outside the window a driver claims (device_md_io_window()), and nothing
 * else here ever writes it, so this takes no lock.  The answer is kept for the
 * framebuffer's hand-over line (#499).
 */
int cons_uart_present(uint8_t *wrote, uint8_t *read)
{
	static const uint8_t patterns[] = { 0x55, 0xAA };

	for (unsigned i = 0; i < sizeof(patterns); i++) {
		uint8_t got;

		outb(COM1 + UART_SCR, patterns[i]);
		got = inb(COM1 + UART_SCR);
		if (got != patterns[i]) {
			*wrote = patterns[i];
			*read = got;
			cons_uart_answered = 0;
			return 0;
		}
	}
	cons_uart_answered = 1;
	return 1;
}

/*
 * How long to wait for the loopback byte before giving up.
 *
 * Bounded, unlike the command prompt, and for the opposite reason: nobody is
 * going to type this one. If the byte does not come back the port is not
 * what this code thinks it is, and a probe that hung would turn a diagnosis
 * into a boot that stops with no explanation — which is the failure this
 * whole file exists to end.
 */
#define LOOPBACK_SPINS	100000u

int cons_loopback_probe(uint8_t byte)
{
	uint8_t saved_mcr;
	int was_async = cons_async_on;
	int result = -1;

	/*
	 * Nothing may be in flight while the port is disconnected from the
	 * outside (#567): a queued byte handed to a loopback transmitter is a
	 * byte that never leaves the machine, and it would come back as this
	 * probe's answer.  So the ring is emptied and disarmed first -- which
	 * also waits for any drain already running, since the flush takes the
	 * port's lock -- and with an empty ring no drainer will take that lock
	 * again for as long as this runs.
	 */
	cons_async_set(0);
	saved_mcr = inb(COM1 + UART_MCR);

	/*
	 * Anything already waiting is drained first: a byte that arrived from
	 * outside before this started would come back as the answer, and the
	 * probe would report a working receiver on the strength of somebody
	 * having pressed a key.
	 */
	for (unsigned i = 0; i < 16 && cons_getc_nowait() >= 0; i++)
		;

	outb(COM1 + UART_MCR, MCR_DTR | MCR_RTS | MCR_LOOPBACK);

	/*
	 * Bounded like every other wait on this register (#551).  A byte that
	 * cannot be handed to the transmitter is a byte that will not come
	 * back, and the loop below then answers -1 for the right reason.
	 */
	for (unsigned i = 0; i < CONS_THRE_SPINS; i++) {
		if (inb(COM1 + UART_LSR) & LSR_THR_EMPTY)
			break;
		cpu_pause();
	}
	if (inb(COM1 + UART_LSR) & LSR_THR_EMPTY)
		outb(COM1 + UART_DATA, byte);

	for (unsigned i = 0; i < LOOPBACK_SPINS; i++) {
		if (inb(COM1 + UART_LSR) & LSR_DATA_READY) {
			result = inb(COM1 + UART_DATA);
			break;
		}
		cpu_pause();
	}

	/*
	 * The port goes back to whatever it was before anything is said about
	 * the result — including on the path where nothing came back, which is
	 * exactly the path where leaving the port in loopback would silence
	 * the report explaining why.
	 */
	outb(COM1 + UART_MCR, saved_mcr);

	/*
	 * Whatever this did to the port, the room counted before it is not
	 * counted any more (#567): the next byte looks at the transmitter
	 * again rather than trusting a number taken across a loopback.
	 */
	cons_fifo_room = 0;
	if (was_async)
		cons_async_set(1);
	return result;
}

void cons_puthex8(uint8_t v)
{
	static const char hex[] = "0123456789abcdef";

	cons_putc(hex[(v >> 4) & 0xF]);
	cons_putc(hex[v & 0xF]);
}
