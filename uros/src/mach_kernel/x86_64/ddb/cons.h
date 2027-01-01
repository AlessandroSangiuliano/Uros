/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 *
 * The debugger's console (#428).
 *
 * Until now the kernel could only talk. Every line it has ever produced went
 * out of COM1 and nothing ever came back, which is enough to narrate a boot
 * and not enough for a debugger: a debugger is a conversation, and half of
 * one is a log.
 *
 * The port itself is already set up — boot.S programmes it to 115200 8N1 with
 * the FIFO on before the first announcement — so what is missing is only the
 * receiving half.
 *
 * ── Polled, and staying polled ────────────────────────────────────────
 *
 * No interrupts, deliberately. The moment this is most needed is the moment
 * the machine is least trustworthy: after a fault, possibly with interrupts
 * disabled, possibly on a processor whose interrupt controller is part of
 * what went wrong. A console that needs an interrupt to deliver a keystroke
 * is a console that stops working exactly when it is wanted.
 *
 * It costs a spin per character, which is free at human typing speed.
 */

#ifndef _X86_64_DDB_CONS_H_
#define _X86_64_DDB_CONS_H_

#include <stdarg.h>
#include <stdint.h>

/* One character out, waiting for room. */
/*
 * How many polls one byte may spend waiting for the transmitter (#551).
 *
 * In polls and not in time, because the first bytes go out before the TSC is
 * calibrated, and because the boot narration's kputc (boot_c.c) shares this
 * number so that the two polled writers cannot drift apart.  A poll costs
 * whatever an `inb' costs on the accelerator or the machine, so this is a
 * different length of time everywhere it runs -- which is why the number was
 * measured against a healthy byte and not chosen, and why cons_cost_report()
 * prints the slowest healthy byte of every boot beside it.
 *
 * Measured (victus, qemu 11.1.1, entry 6): under KVM and under TCG alike the
 * slowest healthy byte polled ZERO times -- qemu's 16550 has room again
 * before the `outb' that filled it returns, and the 80 µs a byte KVM shows
 * is paid inside that outb, not in this loop.  So on either accelerator the
 * bound is never approached by a working port, and only a stuck one reaches
 * it: 4000 polls is some 6 ms under KVM, paid once per stall (cons_putc
 * remembers).  On the metal a byte at 115200 baud takes 87 µs and a port
 * poll about one, so a healthy byte would poll near 90 times and this bound
 * is forty of them -- reasoning, not a measurement, and the per-boot line is
 * what will turn it into one on the first bare-metal boot.
 *
 * The number itself lives in cons_bound.h, where boot.S can read it too.
 */
#include <ddb/cons_bound.h>
#include <uros_development.h>	/* #849: cons_queue_text() */

void cons_putc(char c);
void cons_puts(const char *s);

/* What the wire was given before this could be called: boot.S's 32-bit line,
 * for the screen and the zone (#661). */
void cons_said_already(const char *s);

/*
 * The same write, straight to the wire, past the capture buffer (#551).  For
 * the trap path's reporting, whose one message must reach a reader when
 * everything else has stopped -- a selftest's capture included.
 */
void cons_putc_wire(char c);

/*
 * #659: a report on several lines, said by one processor at a time.  The
 * holder may take it again from inside (a backtrace, a fault in the report);
 * every other processor's byte to the wire waits while it is held, for at
 * most about a second, and not again for the same report.  A fatal trap's
 * report and every backtrace hold it.
 */
void cons_report_begin(void);
void cons_report_end(void);

/* What the bound has done on this boot, for cons_cost_report() (#551). */
unsigned cons_tx_dropped(void);
unsigned cons_tx_spins_high(void);
void cons_tx_spins_reset(void);

/*
 * ── The console that does not make the caller wait for the wire (#567) ──
 *
 * printf() rendered a line into the port one byte at a time, under a lock
 * held with preemption off and interrupts masked, and a byte costs what the
 * DEVICE costs.  Now it renders into a ring under that lock and the port is
 * written outside it, in ring order, so a line still arrives whole.  Why a
 * ring answers the interleaving objection, and what this does NOT claim, is
 * written above the ring in cons.c.
 *
 * ⚠️ The constraint that makes this delicate: on this target the serial port
 * is the only output there is (#497), so a line that is in the ring and not
 * on the wire is a line lost if the machine stops.  Every way down therefore
 * disarms the ring, and disarming flushes it.
 */

/*
 * Arm the ring, or take it away -- and taking it away flushes it first.
 * Armed by printf_init(), because that is the moment the kernel's own printf
 * becomes the writer; taken away by panic(), by the debugger and by
 * halt_all_cpus(), which are the named ways down.
 */
void cons_async_set(int on);
int  cons_async(void);		/* whether it is armed (#849) */

/*
 * Push what the port will take right now, painting the screen after each
 * byte, and return; never waits.  The idle loop's turn calls this, which is
 * what gets out the bytes queued with no flush after them, and paints the rows
 * a writer with interrupts masked left.  Not the clock tick, since #1147: see
 * cons.c.  #849: and it ends as soon as the processor has a thread to run.
 */
void cons_drain(void);

/*
 * #849: the idle loop's turn at the console, at every pass: what is queued
 * handed over, and the rows left painted, by one idle processor at a time.
 * Nonzero when the loop should pass again before it says or waits for anything:
 * there is more, or no room for what it would say, or its processor has a
 * thread to run.
 *
 * cons_idle_leave(), as that processor goes to run it: nonzero when something
 * is left that nobody is at, for another idle one to go on with.
 */
int cons_idle(int mycpu);
int cons_idle_leave(int mycpu);

#if	UROS_DEVELOPMENT
/*
 * #849: the idle processor that is at it, or -1; and how many times processor
 * `cpu' has gone to run a thread and left something that nobody was at.
 * idle_print_test's.
 */
int cons_idle_who(void);
uint32_t cons_idle_left_alone(int cpu);

/*
 * #849: text put in the ring by a thread that does not hand it over, for the
 * idle loop to; whole lines, for the log alone.  idle_print_test's.
 */
void cons_queue_text(const char *text);
#endif

/*
 * Push everything that is queued, waiting for the transmitter within the
 * bound of #551, and paint the screen after each byte.  printf() calls this
 * once it has let its lock go, and a self-test run calls it before the harness
 * reads what it printed.  The painting is the writer's, with interrupts as it
 * has them, and none at all with them masked once a thread has run (#1147).
 */
void cons_flush(void);

/*
 * Who owns COM1 (#497).
 *
 * 🔑 A DEVICE IS A RIGHT (#511), AND THIS ONE HAD NO OWNER.  The kernel's
 * console has written this port since the machine could print, and nothing
 * stopped a task holding the device master port writing it too -- the range
 * check in device_master.c lets any port behind no PCI BAR through, and says
 * so, because refusing everything unattributed would have taken the console
 * with it.  So "the kernel and the driver coexist" was a hope, and #544 is
 * fifty-three runs of what that hope is worth: thirteen of them garbled, two
 * writers interleaving inside a word.
 *
 * cons_port_release() is the kernel stepping back.  It is called when a task
 * claims the port, and after it the console's bytes go to the outputs this
 * target still has -- the klog ring, which has held every byte since #200,
 * and the framebuffer console of #568.  Nothing is lost; it stops being sent
 * to a chip somebody else is driving.
 *
 * 🔴 IT COULD NOT HAVE BEEN WRITTEN BEFORE #568.  Until this kernel had a
 * second mouth, giving the port away made it MUTE -- every self-test verdict,
 * every panic.  That is why this issue waited for that one.
 *
 * cons_port_reclaim() is a driver letting go: under the port's lock, with
 * the console's LCR put back.  The way down is cons_async_set(0), which takes
 * the port back with no lock -- a stated exception and not a race: a panic
 * takes the port back, because a message that arrives possibly garbled beats
 * a message that is lost.  A machine that is dying has no further use for the
 * property that two writers never meet.  #599: DDB's session closes the latch
 * after the others are stopped (cons_ddb_session), a halt closes it under
 * the port's lock (cons_port_close_latch), and a DDB session that continues
 * gives the port back to its driver.  Once the lock package can be used
 * (cons_percpu_ready) a THR write is made under the port's lock, taken three
 * ways.  cons_flush's drain, a task's register write and the way down's
 * drain wait for it -- the way down's before the other processors are
 * stopped, so a holder is running and lets go (cons_async_set(0) comes first
 * in DDB's entry and in halt_cpu; a processor the halt reaches later finds
 * the ring empty and takes nothing).  The idle loop's drain only tries it,
 * and leaves the byte queued when it is held.  cons_wire_byte
 * (the ring off, the way down, the reporter), which must not wait for ever,
 * waits with a bound, and after a failed wait writes without it if the
 * divisor latch is closed: a holder that is parked or halted will never let
 * go.  Two writes are made without it on purpose, both at boot:
 * cons_loopback_probe, on one processor with the ring off, and
 * cons_uart_present, to the scratch register, which no other writer here
 * touches (#670).
 */
/* Returns the klog cursor taken at the instant the port changed hands: the
 * forwarder's starting point (#497).  Idempotent; a second call returns the
 * same cursor. */
/*
 * #499: the framebuffer, handed to the task that maps it -- announced on the
 * screen first, then fbcons stops drawing -- and taken back, repainted, when the
 * last mapping of it goes.  The way down takes the screen back for a panic or
 * the debugger (cons_async_set()), and leaving the debugger gives it again.
 * Called by device_master.c through the machine layer, with no lock held.
 */
void cons_fb_release(unsigned long task);
void cons_fb_reclaim(unsigned long task);
unsigned int cons_port_release(void);
void cons_port_reclaim(void);
int cons_port_is_ours(void);
void cons_ddb_session(int entering);	/* #599: see cons.c */
void cons_port_close_latch(void);	/* #599: a halt, under the port's lock */
void cons_percpu_ready(void);	/* #599: the boot processor's %gs is set */
int cons_poll_getc(void);	/* #599: -1 unless the port is still ours */

/*
 * Where the bytes of this boot were actually handed to the port, counted so
 * that a drain nobody ever reached is visible as the zero it is rather than
 * passing for support.  cons_ring_report() prints them at a halt, and
 * cons_ring_so_far() with each of the quiet census's reports (#599).
 */
enum {
	CONS_DRAIN_WRITER = 0,	/* the thread that printed, after unlocking */
	CONS_DRAIN_DEFERRED,	/* an idle processor (the tick, until #1147) */
	CONS_DRAIN_DOWN,	/* panic, the debugger, halt_all_cpus */
	CONS_DRAIN_SITES
};

unsigned cons_drains(unsigned site);
unsigned cons_backpressure(void);	/* writers that had to pay for room */
unsigned cons_queued(void);		/* bytes in the ring right now */
unsigned cons_ahead(void);		/* #849: written over some queued */
uint64_t cons_wire_cycles(void);	/* cycles spent handing bytes over */
unsigned cons_drains_in_interrupt(void);	/* #1147: deferred, in a handler */

/*
 * Formatted output (#415), for panic() and anything else that has a value to
 * report rather than a sentence.  %s %c %d %u %x %p %%, with l/ll; no field
 * widths and no precision.  See cons.c for why that set and not another.
 */
void cons_printf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void cons_vprintf(const char *fmt, va_list ap)
	__attribute__((format(printf, 1, 0)));

/*
 * Point the console at memory instead of the port, so a selftest can read
 * back what the formatter produced. Always terminated; returns the length
 * written, which is short of max only because the terminator has room.
 */
void cons_capture_begin(char *buf, unsigned max);
unsigned cons_capture_end(void);

/*
 * Numbers, because three copies of this had accumulated — one in the boot
 * narration, one in the fault reporter, and the debugger would have been a
 * fourth. Formatting belongs with the thing that does the writing.
 */
void cons_puthex64(uint64_t v);
void cons_putdec(uint64_t v);

/*
 * One character in, or -1 if none has arrived.
 *
 * The non-blocking form is the one a break-key check wants: asking "has
 * anybody interrupted us" must not become "wait until somebody does".
 */
int cons_getc_nowait(void);

/*
 * One character in, waiting for it.
 *
 * Unbounded, and that is right here: this is the command prompt of a
 * debugger, and a debugger with a timeout is a debugger that walks away
 * while you are reading.
 */
int cons_getc(void);

/*
 * Send a byte to ourselves through the receiver and return what came back,
 * or -1 if nothing did.
 *
 * The 16550 can connect its transmitter to its own receiver — a bit in the
 * modem control register — which makes the receiving path testable without a
 * human at the other end and without anything leaving the machine. That
 * matters more than convenience: the receive path is otherwise only
 * exercised by somebody typing, so a kernel whose console cannot hear would
 * look exactly like a kernel nobody had typed at.
 *
 * ⚠️ The port is disconnected from the outside while this runs, so nothing
 * may be printed from within it, and the previous state is put back before
 * it returns.
 */
int cons_loopback_probe(uint8_t byte);

/*
 * Whether a UART answers at COM1, asked of its scratch register (#670): 1 if
 * both patterns written there read back, else 0 with the pattern written and
 * the byte read back in its place.  Without a UART every register reads 0xFF,
 * and cons_loopback_probe() would take that for a receiver that answered
 * wrongly; this is the question to ask first.
 */
int cons_uart_present(uint8_t *wrote, uint8_t *read);

/* One byte, two digits — for instruction bytes the decoder declined. */
void cons_puthex8(uint8_t v);

#endif	/* _X86_64_DDB_CONS_H_ */
