/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 *
 * The other output (#568).
 *
 * Until now this target had one: COM1.  Every self-test verdict, every panic,
 * every printf left through it, which is why the serial port could not be
 * given to the userspace driver it belongs to (#497) and why a machine with no
 * COM port -- every recent laptop, and the one scripts/make-omen-boot.sh
 * exists for -- could not be booted here at all while i386 could.
 *
 * This draws the same bytes into the linear framebuffer the loader set up.
 * i386 has had it since #342; the names elsewhere are `earlycon=efifb' on
 * Linux, `vt_efifb' on FreeBSD, `genfb' on NetBSD.
 *
 * ── What it is not ────────────────────────────────────────────────────
 *
 * 🔴 NOT A DISPLAY DRIVER.  The graphics stack is gpu_server's, in user space.
 * This owns the framebuffer only until something with a better claim asks for
 * it, and what that handover looks like is #369's question on both targets.
 *
 * ⚠️ And not input.  Output only; a keyboard on a machine with no serial port
 * is #335.
 *
 * ── Why it can be trusted when nothing else can ───────────────────────
 *
 * No locks, no allocation after init, no interrupts, no scheduler, and no
 * reads back from the framebuffer.  That is the whole of its dependency list,
 * and it is the property that makes it worth having: the moment output matters
 * most is the moment the rest of the machine is least trustworthy.
 *
 * ⚠️ One flag, since #1147: who paints the panel from the grid.  A painter
 * holds preemption off; a writer that finds it held leaves its rows to it, or
 * waits for it only where interrupts are on, and the way down waits a bounded
 * time and then paints regardless.
 *
 * ⚠️ And since #1109 one that says that the display does not decode memory:
 * then nobody paints, the way down no more than another.
 */

#ifndef _X86_64_DDB_FBCONS_H_
#define _X86_64_DDB_FBCONS_H_

#include <stdint.h>

#include <boot/multiboot2.h>

/*
 * Keep what the loader said, for an init that happens much later.
 *
 * 🔑 Called from the boot narration, while GRUB's tag list is still where GRUB
 * left it and identity-mapped.  fbcons_init() cannot read it itself: it runs
 * after the pmap is up, by which time that memory is nobody's in particular.
 */
void fbcons_remember(const struct mb2_framebuffer *fb);

/*
 * What the loader said, for device_framebuffer() (#499): a copy of the record
 * fbcons_remember() kept, and whether it is a framebuffer at all -- direct RGB,
 * with pixels in it (mb2_framebuffer()'s `present').
 */
int fbcons_loader_framebuffer(struct mb2_framebuffer *out);

/*
 * Map the framebuffer and clear the screen.  A no-op when the loader gave us
 * none, or gave us one this cannot draw into -- and it says which, once,
 * because a boot that drew nothing because there was nothing to draw on and a
 * boot that drew nothing because this is broken look identical otherwise.
 *
 * ⚠️ Must run after the pmap can map device memory, which on this target means
 * machine_init() or later.  Nothing printed before that can be drawn when it
 * is printed -- structural, not an oversight: the framebuffer is above the low
 * identity map and there is no way to reach it earlier.  It is kept instead,
 * and with -f this draws it, a line at a time and slowly enough for a camera,
 * before the console goes on live; without -f it says only how many bytes
 * went to COM1 alone (#666).
 */
void fbcons_init(void);

/*
 * #499: a task maps the framebuffer, and the kernel stops drawing on it:
 * fbcons_hand_over() returns once no glyph that began before it is still being
 * written.  The cell grid goes on, and fbcons_take_back() -- the last mapping
 * gone -- repaints the screen from it.  fbcons_way_down() takes the screen
 * back for a panic or the debugger, and fbcons_ddb_left() gives it again when
 * the debugger lets the machine go on.  cons.c says each change on the console.
 */
void fbcons_hand_over(void);
void fbcons_take_back(void);
void fbcons_way_down(void);
void fbcons_ddb_left(void);

/*
 * #1109: the display stops decoding memory, and nothing written to it arrives.
 * fbcons_dark() is called before it does, and returns once no glyph is still
 * being written; fbcons_lit() once it decodes again.  The grid goes on between
 * the two, and its rows wait, marked, for whoever paints next.  `why' is a
 * number below 64, one for each thing that can darken the display: it is dark
 * while any of them does, and one said twice counts once.
 *
 * ⚠️ On the way down too.  What a panic says while the display is dark is in the
 * grid, in klog and on the wire, and not on the panel, where nothing written
 * would have arrived.
 */
void fbcons_dark(unsigned why);
void fbcons_lit(unsigned why);

/*
 * How many times the display was dark, for how many cycles at the longest, and
 * the glyphs drawn on it then -- none, on a console that keeps the two rules
 * above.  Non-zero while it is dark.
 */
int fbcons_dark_counts(uint64_t *times, uint64_t *longest, uint64_t *lost);

/*
 * A line said with the display dark, and read out of the grid and off what is
 * known of the panel: drawn then neither by a painter that begins nor by one
 * that had begun, and drawn once the display answers.  While one processor runs
 * and nothing else prints; a development kernel's.
 */
void fbcons_dark_selftest(void);

/*
 * One byte, of a character or of its UTF-8 sequence (#661), so every writer
 * may call it unconditionally.  Into the cell grid once fbcons_init() has
 * succeeded, and on the panel when fbcons_paint() next paints (#1147); before
 * that, kept for fbcons_init() to draw (the first 64 KiB, #666); after an
 * fbcons_init() that found no screen, a no-op.
 *
 * ⚠️ One writer at a time: the cursor, the decoder and the grid are the
 * caller's to serialise, and cons.c does it under the port's lock, in the
 * order the wire has the bytes.  Memory only, so it is cheap enough for that
 * lock: a scroll is a copy of the grid's rows, and nothing is drawn here.
 */
void fbcons_putc(char c);

/*
 * Paint the panel from the grid (#1147): the cells the bytes changed since the
 * last paint, and only those.
 *
 *   FBCONS_PAINT_TRY   a painter at work on another processor is left to it,
 *                      and it paints what is marked before it stops
 *   FBCONS_PAINT_WAIT  that painter is waited for -- a caller with interrupts
 *                      on, which a long paint elsewhere only slows
 *   FBCONS_PAINT_NOW   the way down's: that painter is waited for a bounded
 *                      time, and then the panel is painted regardless, since
 *                      one that never lets go is stopped -- a screen possibly
 *                      garbled beats a screen that says nothing
 *
 * A painter that is this processor's own, interrupted, is never waited for.
 * Whatever is painted is on the panel when this returns, past the
 * write-combining buffers.
 */
#define FBCONS_PAINT_TRY	0
#define FBCONS_PAINT_WAIT	1
#define FBCONS_PAINT_NOW	2

void fbcons_paint(int how);

/* #849: whether rows are marked, with a display that decodes and no painter. */
int fbcons_owes(void);

/* #849: the first `rows' rows, to be painted every cell of them: what is on the
 * panel forgotten, and nothing painted here.  idle_print_test's. */
void fbcons_forget_rows(unsigned rows);

/*
 * #1147: how many looks painted the panel, and how many of them with
 * interrupts masked once a thread had run, the way down's apart -- none, on a
 * console whose screen's time is never paid with the clock stopped.
 */
void fbcons_paint_counts(uint64_t *paints, uint64_t *masked);

/* #1147: the cycles spent asking to paint, a painter's wait included. */
uint64_t fbcons_paint_cycles(void);

/*
 * The bytes kept while there was no screen, so far (#666), for #373's zone to
 * start from: how many are kept, the bytes themselves in *bytes, and in
 * *offered how many were handed over in all -- more than kept once the 64 KiB
 * filled.
 */
uint32_t fbcons_early(const char **bytes, uint32_t *offered);

/*
 * Make sure what has been drawn is actually on the panel.
 *
 * 🔴 WRITE-COMBINING MEANS STORES MAY STILL BE IN A BUFFER.  That is the point
 * of it and it is fine while the machine goes on -- the buffer drains on the
 * next fence, locked instruction, port access or interrupt, of which a running
 * kernel has no shortage.  It is not fine at the end: a panic's last line
 * sitting in a store buffer when the processor halts is the one line that
 * mattered, lost to the optimisation that made the rest cheap.
 *
 * Called by every paint, which costs a fence per paint against a line or
 * more of glyphs, and on the way down.
 */
void fbcons_flush(void);

/* Whether anything is being drawn, for the per-boot report. */
int fbcons_present(void);

/* Geometry and cost, for the per-boot report (#568, #551's precedent). */
unsigned fbcons_cols(void);
unsigned fbcons_rows(void);
uint64_t fbcons_cycles(void);		/* cycles spent drawing, this boot */
uint64_t fbcons_glyphs(void);		/* glyphs drawn, this boot */
uint64_t fbcons_scrolls(void);		/* times the screen scrolled */

/*
 * What was drawn as the replacement glyph, ■, instead of itself (#661): code
 * points the font has no glyph for, the first of them in *first, and the
 * maximal subparts of bytes that were not UTF-8.  The first is a line that
 * does not read on the screen as it does on the wire; the second is broken on
 * both alike.
 */
uint32_t fbcons_no_glyph(uint32_t *first);
uint32_t fbcons_not_utf8(void);

/* The decoder against known sequences, said as a self-test line (#661). */
void fbcons_utf8_selftest(void);

#endif	/* _X86_64_DDB_FBCONS_H_ */
