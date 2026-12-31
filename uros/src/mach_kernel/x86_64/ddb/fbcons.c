/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 *
 * The other output (#568).  See fbcons.h for what this is and is not.
 */

#include <stdint.h>
#include <string.h>		/* #1147: the grid's scroll */

#include <device/fbcons_font.h>
#include <device/fbcons_utf8.h>	/* #661 */
#include <ddb/cons.h>
#include <ddb/fbcons.h>
#include <cpu/percpu.h>		/* #1147: whether a thread has run */
#include <cpu/regs.h>
#include <pmap/pmap.h>
#include <time/tsc.h>
#include <sync/atomic.h>
#include <boot/bootarg.h>	/* #666: boot_flag('f') */
#include <kern/cpu_data.h>	/* #1147: a painter is not preempted */
#include <kern/cpu_number.h>	/* #1147: and is this processor */
#include <kern/misc_protos.h>	/* #666: delay() */
#include <power_save.h>		/* #849: an idle processor's painter */
#include <uros_development.h>	/* #1109: UROS_DEVELOPMENT, or it reads as 0 */

#define FONT_W		8
#define FONT_H		16

#define FB_FG		0x00ffffffu	/* white */
#define FB_BG		0x00000000u	/* black */

/*
 * The cell grid's bound, and why it is a bound rather than an allocation.
 *
 * 🔑 THE FRAMEBUFFER IS NEVER READ BACK, and this array is the whole reason.
 * Device memory is mapped uncached, and reads from it are punishingly slow --
 * a scroll done the obvious way, by moving pixels within the framebuffer,
 * reads the entire screen for every line and dominates the console's cost.
 * i386 measured exactly that in #371.  Linux reached the same place from the
 * other direction (`fbcon' prefers redrawing to moving pixels) and so did
 * FreeBSD (`vt' keeps a character buffer and redraws from it): three systems,
 * one conclusion.
 *
 * So what is kept is the CHARACTERS on screen, not their pixels: 64 KB that
 * is independent of the panel's resolution, where a pixel shadow would have to
 * be sized for the largest panel and could not be.  Static, because this has
 * to work before there is an allocator.
 *
 * 3840x2160 at 8x16 is 480 by 135, which is a 4K panel with nothing to spare
 * and everything smaller with room left.  A panel larger than this loses the
 * rows and columns past the bound rather than writing outside the array.
 */
#define FB_MAX_COLS	480
#define FB_MAX_ROWS	135

/*
 * ── The screen JUMPS, it does not slide (#568) ─────────────────────────
 *
 * 🔴 SCROLLING IS THE WHOLE COST OF THIS CONSOLE, and it is not close.  An
 * entry-14 boot drew 1.78 MILLION glyphs, of which eight thousand were the
 * initial clear: everything else was five hundred and forty-five scrolls, each
 * redrawing most of the screen so that it could move up by one row.
 *
 * A scroll by ONE row changes every row, so the work per printed line is a
 * whole screen.  A scroll by HALF a screen changes every row exactly as much,
 * for twenty-five printed lines instead of one.  The work per line falls by
 * the step, and the step costs nothing but the way it looks: the picture jumps
 * half a page instead of sliding, which is what a terminal called jump scroll
 * and what every early console did for the same reason.
 *
 * ⚠️ Nothing is lost by jumping.  After a jump the cursor sits in the middle of
 * the screen and the lines printed since are all still there; a machine that
 * stops shows everything from the last jump, plus the half above it.
 *
 * Two is the fraction and not eight, because the other half of a boot log is
 * usually what explains the line you are reading.
 */
#define FB_SCROLL_FRACTION	2

static struct mb2_framebuffer	fbcons_fb;	/* what the loader said */

static uint8_t		*fb_base;	/* mapped, or zero */
static unsigned		 fb_bytespp;
static unsigned		 fb_cols, fb_rows;
static unsigned		 fb_col, fb_row;
static unsigned		 fb_step;	/* rows the screen jumps by */
static int		 fb_ready;

/*
 * #499: the framebuffer while a task maps it.
 *
 *   fb_held     a task maps the framebuffer: set by fbcons_hand_over(),
 *               cleared by fbcons_take_back(), both from device_master.c
 *               through the machine layer;
 *   fb_given    the kernel does not draw: fb_held, except on the way down,
 *               which takes the screen back so that a panic can be read on a
 *               machine whose only output is the screen (05/12), and given
 *               again when DDB lets the machine go on;
 *   fb_drawing  draws in flight, so that fbcons_hand_over() returns only once
 *               none that began before the flag is still writing.
 *
 * 🔑 THE GRID GOES ON AND THE SCREEN DOES NOT.  grid_cell() still writes into
 * fb_cell[] what would be on screen, so the screen that comes back is today's
 * and not the one the handover froze.  fbcons_take_back() repaints all of it:
 * the task drew over every cell, so the painter's comparison against fb_shown[]
 * no longer says what is in the framebuffer.
 */
static volatile uint32_t fb_held;
static volatile uint32_t fb_given;
static volatile uint32_t fb_drawing;

/*
 * #1109: the display while it does not decode memory.
 *
 * 🔴 WHAT IS DRAWN THEN IS LOST, AND IN A VIRTUAL MACHINE IT IS NOT CHEAP.  The
 * display's regions are measured with its decoding switched off, by the HAL's
 * scan and again by the kernel as a driver claims it, and whoever printed
 * meanwhile drew on a device that did not answer: 128 stores a glyph, each an
 * exit to the emulator, and one scroll's five thousand glyphs held the
 * processor for 7 s on victus.  On a machine with one processor the thread that
 * was to switch the decoding on again waited for all of them.  And no glyph of
 * them was ever on the panel, while fb_shown[] said that it was.
 *
 *   fb_dark     what keeps the display from decoding, a bit for each function
 *               the framebuffer is behind (cpu/pci_screen.c): while any is
 *               set nobody draws, and a painter leaves its rows marked;
 *   fb_off      the same, once the glyph in flight when the bit was set is on
 *               the panel: only now may the decoding go;
 *   fb_lost     glyphs drawn with a bit of fb_off set, which is none unless one
 *               of the two above is not kept.
 */
static volatile uint64_t fb_dark;
static volatile uint64_t fb_off;
static uint64_t		 fb_lost;
static uint64_t		 fb_dark_times;
static uint64_t		 fb_dark_since;		/* cycles, as is the next */
static uint64_t		 fb_dark_longest;

/*
 * What is ON SCREEN right now, one byte a cell.
 *
 * Not "what has been printed": the difference is what makes the scroll cheap
 * below.  BSS, which the loader zeroes on this target, so every cell starts as
 * the code zero -- and fbcons_init() paints the screen black and fills this
 * with spaces before anything is drawn, so the two agree from the first glyph.
 */
static uint8_t		 fb_cell[FB_MAX_ROWS * FB_MAX_COLS];

/*
 * ── The grid, and the panel painted from it (#1147) ────────────────────
 *
 * 🔴 A GLYPH WAS DRAWN WHERE ITS BYTE WAS HANDED TO THE PORT, which is inside
 * cons.c's hold of the port's lock, and a hold masks interrupts.  On GitHub's
 * Intel 6975P-C runners under KVM a glyph sometimes cost 2.8 ms and a line's
 * end that scrolled up to 2.8 s, all of it with interrupts off; and the clock
 * tick, which drained the console before it armed the next tick, stopped the
 * clock for half a second at a time, once for 13.6 s.
 *
 * So a byte now changes the GRID and nothing else.  fbcons_putc() decodes it,
 * moves the cursor, writes the cell, and at the bottom scrolls by copying the
 * grid's rows: memory, in the order the wire has the bytes, under the port's
 * lock.  fbcons_paint() draws the panel from the grid, outside every hold, in
 * whoever asks: a drainer after each byte it handed over, with interrupts as
 * it has them, an idle processor, the way down.
 *
 *   fb_shown    what the panel shows, cell for cell, as fb_cell[] is what it
 *               should show; written by the painter alone
 *   fb_dirty    rows whose cells changed since a painter last looked
 *   fb_stale    rows whose panel nobody knows -- nothing drawn on it yet, or
 *               a task drew over it (#499) -- painted every cell, whatever
 *               fb_shown[] says
 *   fb_painter  who paints: zero, or the painting processor's number + 1
 *
 * 🔑 ONE PAINTER AT A TIME, AND NO ROW LEFT MARKED WITH NOBODY TO PAINT IT.
 * Two painters on one cell could leave the panel showing the glyph fb_shown[]
 * does not name, and that cell would never be drawn again.  A writer that
 * finds a painter at work may leave its rows to it, because a painter that
 * lets go looks at the marks once more: a row marked while it held the flag
 * is painted by it, or by whoever took the flag after it.  While the display
 * does not decode (#1109) nobody paints, and the marks wait for it: a painter
 * that finds it dark puts back the marks of what it has not drawn, and whoever
 * prints next, or a processor with nothing to do, paints once it answers.
 *
 * ⚠️ WHAT THIS GIVES UP: a line that scrolls away before anybody paints is
 * never on the panel.  A drainer paints after each byte, so it takes one that
 * paints nothing -- a writer with interrupts masked -- handing over more than
 * half a screen, and those lines were on the panel, before, only for as long
 * as the rest of the burst took to draw.
 */
static uint8_t		 fb_shown[FB_MAX_ROWS * FB_MAX_COLS];

#define FB_ROW_WORDS	((FB_MAX_ROWS + 63) / 64)

static volatile uint64_t fb_dirty[FB_ROW_WORDS];
static volatile uint64_t fb_stale[FB_ROW_WORDS];
static volatile uint32_t fb_painter;

/*
 * How long the way down waits for a painter elsewhere before it paints
 * regardless, and whether a wait has already run out (#1147): cons.c's
 * bound for the port's lock, for the same reason -- a processor stopped or
 * parked with the flag will never let go, and once one wait has failed the
 * next byte tries once instead of paying the bound again.
 */
#define FB_PAINTER_SPINS	1000000u

static int		 fb_painter_gave_up;

/*
 * #1147: the looks that painted, and of them those made with interrupts
 * masked once a thread had run -- which nothing but the way down may make,
 * and which the quiet census says WRONG of (cons_ring_so_far()).  Advisory
 * and unlocked, like the counts above.
 */
static uint64_t		 fb_paints;
static uint64_t		 fb_paints_masked;
static uint64_t		 fb_paint_cycles;	/* in fbcons_paint_as(), waits included */

/*
 * ⚠️ Advisory and unlocked, like the console's own counters and for the same
 * reason: this file takes no lock anywhere, deliberately, and a lost update
 * costs a number where a lock would cost the path that has to work when locks
 * do not.
 */
static uint64_t		 fb_cycles;
static uint64_t		 fb_glyphs;
static uint64_t		 fb_scrolls;

/*
 * The UTF-8 being decoded, and what could not be drawn as itself (#661).
 * One for the console, live and replayed alike: the bytes kept before the
 * screen existed are drawn first, and a sequence they leave open is finished
 * by the live bytes after them, which is the order the wire had -- unless
 * bytes between the two were not kept, past FB_EARLY_SIZE, and then
 * fbcons_early_draw() closes it first.
 */
static struct fbcons_utf8 fb_utf8;

/*
 * ── What was printed before there was a screen (#666) ──────────────────
 *
 * fbcons_init() cannot run before the pmap can map device memory, so every
 * byte the boot prints before machine_init() -- the self-tests in boot_c.c
 * among them -- went to COM1 and nowhere else.  On a machine with no serial
 * port that is everything up to setup_main(): on pavillion the screen stayed
 * black for 2.3 s after GRUB, and the interrupt remapping lines of #598 were
 * never seen.  klog does not have them either: klog_putc() drops what comes
 * before klog_init(), and kputs() reaches the console without passing it.
 *
 * So the bytes this console is handed while it cannot draw are kept here,
 * and with -f fbcons_init() draws them once it can, a line at a time slowly
 * enough for a camera, before it goes on live.  Without -f they are counted
 * and not drawn, and the screen starts as it always did.
 *
 * ⚠️ No lock, like the rest of this file: a writer takes its slot with one
 * atomic add, so two processors cannot be handed the same one.  What that
 * leaves is a slot taken and not yet written when the drawing reaches it,
 * and a byte offered after the drawing has looked for the last time: one
 * wrong or missing glyph, on a screen the line below says is incomplete.
 *
 * Static, and so for the life of the system: this kernel has no way to give
 * memory of its own image back to the VM.
 */
#define FB_EARLY_SIZE		65536u
#define FB_EARLY_LINE_US	8000	/* the pause after each line, with -f */

static char		 fb_early[FB_EARLY_SIZE];
static volatile uint32_t fb_early_len;	/* bytes offered: may pass the size */
static volatile int	 fb_early_closed;

void fbcons_remember(const struct mb2_framebuffer *fb)
{
	fbcons_fb = *fb;
}

int fbcons_loader_framebuffer(struct mb2_framebuffer *out)
{
	*out = fbcons_fb;
	return fbcons_fb.present;
}

int fbcons_present(void)
{
	return fb_ready;
}

unsigned fbcons_cols(void)
{
	return fb_cols;
}

unsigned fbcons_rows(void)
{
	return fb_rows;
}

uint64_t fbcons_cycles(void)
{
	return fb_cycles;
}

uint64_t fbcons_glyphs(void)
{
	return fb_glyphs;
}

uint64_t fbcons_scrolls(void)
{
	return fb_scrolls;
}

uint32_t fbcons_no_glyph(uint32_t *first)
{
	uint32_t n = fb_utf8.no_glyph;

	barrier();		/* the count, then the first it names: #661 */
	*first = fb_utf8.first_no_glyph;
	return n;
}

uint32_t fbcons_not_utf8(void)
{
	return fb_utf8.not_utf8;
}

/*
 * One glyph, straight into the framebuffer.
 *
 * The 32-bit path writes each row of the glyph as eight consecutive 32-bit
 * stores, which is the case every UEFI machine and this emulator produce.  It
 * is separate from the general one because consecutive stores are what a
 * write-combining buffer can coalesce, and a per-pixel call with a width
 * switch inside it cannot be coalesced by anything.
 *
 * ⚠️ Colours are white on black, so the channel order -- RGB against BGR --
 * does not matter: both are the same under any permutation.  That is why this
 * does not use the colour layout the boot reads from the tag for gpu_server
 * (#499).
 */
static void render_glyph(uint8_t c, unsigned col, unsigned row)
{
	const unsigned char	*g = fbcons_font8x16[c];
	unsigned		 y0 = row * FONT_H;
	unsigned		 x0 = col * FONT_W;
	unsigned		 gy, gx;

	if (fb_bytespp == 4) {
		for (gy = 0; gy < FONT_H; gy++) {
			unsigned char	 bits = g[gy];
			uint32_t	*p;

			p = (uint32_t *)(fb_base + (uint64_t)(y0 + gy) *
					 fbcons_fb.pitch + (uint64_t)x0 * 4);

			for (gx = 0; gx < FONT_W; gx++)
				*p++ = (bits & (0x80 >> gx)) ? FB_FG : FB_BG;
		}
		return;
	}

	for (gy = 0; gy < FONT_H; gy++) {
		unsigned char	 bits = g[gy];
		uint8_t		*p;

		p = fb_base + (uint64_t)(y0 + gy) * fbcons_fb.pitch +
		    (uint64_t)x0 * fb_bytespp;

		for (gx = 0; gx < FONT_W; gx++) {
			uint32_t colour = (bits & (0x80 >> gx)) ? FB_FG : FB_BG;
			unsigned b;

			for (b = 0; b < fb_bytespp; b++)
				*p++ = (uint8_t)(colour >> (8 * b));
		}
	}
}

/*
 * A cell of the grid, and its row marked for the painter (#1147).
 *
 * ⚠️ The mark after the cell, by a locked instruction.  A painter clears a
 * row's mark before it reads the row's cells, so a cell written after the
 * painter read it is marked after the painter cleared the mark, and painted
 * at the next look.  Testing the mark first and skipping the locked write
 * would let the cell's store wait in the store buffer past the painter's
 * read, which x86 allows a load to pass: the row clean, the panel stale.
 */
static void grid_cell(uint8_t c, unsigned col, unsigned row)
{
	fb_cell[row * FB_MAX_COLS + col] = c;
	(void) atomic_test_and_set_bit(&fb_dirty[row / 64], row % 64);
}

/*
 * A cell of the panel -- unless a task maps the framebuffer, when the panel is
 * the task's and nothing is drawn on it (#499).  Zero when the display does not
 * decode, and the cell is still to be drawn (#1109).
 */
static int paint_cell(uint8_t c, unsigned col, unsigned row)
{
	uint64_t t0;
	int	 dark;

	/*
	 * #499: counted in before the flags are read, by a locked instruction,
	 * so a handover, or a display about to stop decoding (#1109), that
	 * raised its flag and then found no draw in flight cannot be followed
	 * by this glyph.
	 */
	(void) atomic_add32(&fb_drawing, 1);
	dark = fb_dark != 0;
	if (!dark && !fb_given) {
		t0 = rdtsc_ordered();
		render_glyph(c, col, row);
		fb_cycles += rdtsc_ordered() - t0;
		fb_glyphs++;
		if (fb_off != 0)
			fb_lost++;
	}
	(void) atomic_add32(&fb_drawing, (uint32_t)-1);
	return !dark;
}

/*
 * Every row, in one of the two maps (#1147).  Rows past the screen's are
 * marked too, and the painter passes over them.
 */
static void fbcons_mark(volatile uint64_t *map)
{
	unsigned w;

	for (w = 0; w < FB_ROW_WORDS; w++)
		(void) atomic_swap64(&map[w], ~0ULL);
}

/*
 * Jump the grid up by fb_step rows, and mark every row (#568, #1147).
 *
 * 🔑 THE GRID'S ROWS MOVE, AND NOTHING IS DRAWN HERE.  This redrew, in place,
 * every cell whose row below held something else -- the whole cost of this
 * console, and inside the port's hold.  The painter makes the same comparison
 * now, each cell against what the panel shows, outside it: a cell whose glyph
 * did not change is still not drawn.
 *
 * ⚠️ Top down: row r is written from row r + fb_step, which must still hold
 * its old contents when r is done.  Going the other way would smear the top
 * line down the screen.
 */
static void fbcons_scroll(void)
{
	unsigned r;

	for (r = 0; r + fb_step < fb_rows; r++)
		memcpy(&fb_cell[r * FB_MAX_COLS],
		       &fb_cell[(r + fb_step) * FB_MAX_COLS], fb_cols);
	for (r = fb_rows - fb_step; r < fb_rows; r++)
		memset(&fb_cell[r * FB_MAX_COLS], ' ', fb_cols);
	fbcons_mark(fb_dirty);

	fb_row = fb_rows - fb_step;
	fb_scrolls++;
}

void fbcons_flush(void)
{
	if (fb_ready)
		__asm__ volatile("sfence" : : : "memory");
}

/*
 * Whether a row is marked (#1147), asked without the flag: a row marked after
 * the answer is marked by a writer that paints it or leaves it to a painter
 * at work, who looks again when it lets go.
 */
static int fbcons_marked(void)
{
	unsigned w;

	for (w = 0; w < FB_ROW_WORDS; w++)
		if (fb_dirty[w] != 0)
			return 1;
	return 0;
}

/* And whether it can be painted: not while the display is dark (#1109). */
static int fbcons_to_paint(void)
{
	return fb_dark == 0 && fbcons_marked();
}

/* A painter at work looks at the marks once more when it lets go. */
int fbcons_owes(void)
{
	return fb_ready && fb_painter == 0 && fbcons_to_paint();
}

/*
 * One row, drawn where the panel differs from the grid (#1147).  Zero when the
 * display stopped decoding before its end (#1109): the cells drawn are, and the
 * others are as they were -- a stale row stale again, every cell of it.  And
 * when the painter is an idle processor's, and that one has a thread to run
 * (#849): it looks before each glyph, one of which has cost 2.8 ms.
 */
static int fbcons_paint_row(unsigned r)
{
	const volatile uint8_t	*grid = fb_cell;
	int			 all;
	unsigned		 c, i;

	all = atomic_test_and_clear_bit(&fb_stale[r / 64], r % 64);
	for (c = 0; c < fb_cols; c++) {
		uint8_t want;

		i = r * FB_MAX_COLS + c;
		want = grid[i];
		if (!all && want == fb_shown[i])
			continue;
		if (machine_idle_wanted() || !paint_cell(want, c, r)) {
			if (all)
				(void) atomic_test_and_set_bit(&fb_stale[r / 64],
							       r % 64);
			return 0;
		}
		machine_idle_piece();
		fb_shown[i] = want;
	}
	return 1;
}

/*
 * Every marked row (#1147), by the painter.  The fence at the end puts it on
 * the panel: once a look and not once a glyph, as it was once a line (#568).
 *
 * ⚠️ The mark is cleared BEFORE the row is read, so a byte that writes a cell
 * after the read marks the row again (grid_cell()) and the next look draws
 * it.  A row read in the middle of a scroll's copy is drawn as it was read,
 * and the scroll's own marks draw it again.
 *
 * #1109: a row the display stopped decoding in, and those after it, are marked
 * again as they were found, before the painter lets go of the flag.  So is one
 * that an idle processor's painter leaves for a thread (#849).
 */
static void fbcons_paint_rows(void)
{
	unsigned w, b;

	for (w = 0; w < FB_ROW_WORDS; w++) {
		uint64_t rows = atomic_swap64(&fb_dirty[w], 0);

		for (b = 0; rows != 0; b++, rows >>= 1) {
			if ((rows & 1) == 0 || w * 64 + b >= fb_rows)
				continue;
			if (!fbcons_paint_row(w * 64 + b))
				break;
		}
		for (; rows != 0; b++, rows >>= 1)
			if ((rows & 1) != 0)
				(void) atomic_test_and_set_bit(&fb_dirty[w], b);
	}
	__asm__ volatile("sfence" : : : "memory");
}

/*
 * The painter's flag (#1147): 1 when it is taken, 0 when another processor
 * holds it and will paint what is marked, -1 when the way down paints
 * without it.
 */
static int fbcons_painter_take(uint32_t me, int how)
{
	unsigned	spins = 0;
	uint32_t	holder;

	for (;;) {
		holder = fb_painter;
		if (holder == 0) {
			if (atomic_cmpxchg32(&fb_painter, 0, me) == 0) {
				if (how == FBCONS_PAINT_NOW)
					fb_painter_gave_up = 0;
				return 1;
			}
			continue;
		}
		/*
		 * This processor's own painter, under an interrupt or a fault in
		 * the middle of a glyph: it paints what is marked when it goes
		 * on, and a wait for it here would never end.
		 */
		if (holder == me)
			return how == FBCONS_PAINT_NOW ? -1 : 0;
		if (how == FBCONS_PAINT_TRY)
			return 0;
		if (how == FBCONS_PAINT_NOW &&
		    (fb_painter_gave_up || ++spins >= FB_PAINTER_SPINS)) {
			fb_painter_gave_up = 1;
			return -1;
		}
		cpu_pause();
	}
}

/*
 * Paint what is marked (#1147); fbcons.h says the three ways to ask.
 *
 * Preemption off while the flag is held or waited for, as a spin lock's
 * holder has it (#461): a painter taken off its processor would leave every
 * writer that waits for it waiting for the scheduler.
 *
 * 🔑 A PAINTER THAT LETS GO LOOKS AGAIN.  A writer that found the flag held
 * left its rows to this painter; if they were marked after this painter's
 * last look, the look after letting go finds them, and takes the flag again
 * -- or finds it taken by another, who will paint them.  The exchange that
 * lets go is a locked instruction, so the look is not made before it.
 *
 * #1109: and so is the one that says that the display decodes again, so of a
 * painter that lets go because it was dark, and somebody who asks to paint
 * once it is not, one sees the other's.
 */
static void fbcons_paint_as(int how)
{
	uint32_t	me;
	int		held, masked;
	uint64_t	t0;

	if (!fbcons_to_paint())
		return;
	t0 = rdtsc_ordered();
	/*
	 * Asked once, of the way this paint was asked for: the looks after
	 * letting go are tries whoever asked, and the way down's are not
	 * a writer's (found in review: a DDB session that went on would have
	 * been counted, and the census said WRONG of it).
	 */
	masked = how != FBCONS_PAINT_NOW && !interrupts_enabled() &&
		 percpu_active_thread() != 0;
	disable_preemption();
	/*
	 * The number through %gs, read pinned, and not the local APIC's id:
	 * that is a register, and under KVM without a virtual APIC every read
	 * of it is an exit to the host -- once a byte, it made a console byte
	 * a quarter dearer under KVM on victus.  fbcons paints only once the
	 * screen is open, by which time every processor has its block.
	 */
	me = (uint32_t) cpu_number() + 1;
	for (;;) {
		held = fbcons_painter_take(me, how);
		if (held == 0)
			break;
		fb_paints++;
		if (masked)
			fb_paints_masked++;
		fbcons_paint_rows();
		if (held < 0)
			break;
		(void) atomic_swap32(&fb_painter, 0);
		if (!fbcons_to_paint() || machine_idle_wanted())
			break;
		how = FBCONS_PAINT_TRY;
	}
	enable_preemption_no_check();
	fb_paint_cycles += rdtsc_ordered() - t0;
}

void fbcons_paint(int how)
{
	if (fb_ready)
		fbcons_paint_as(how);
}

void fbcons_paint_counts(uint64_t *paints, uint64_t *masked)
{
	*paints = fb_paints;
	*masked = fb_paints_masked;
}

uint64_t fbcons_paint_cycles(void)
{
	return fb_paint_cycles;
}

/*
 * Every cell, as the grid has it (#499): the panel forgotten -- a task, the
 * firmware or nothing at all drew what it holds -- so every row is stale and
 * every cell of it painted (#1147).  Stale first and marked after, so a
 * painter that finds a row marked finds it stale.
 */
static void fbcons_repaint(int how)
{
	fbcons_mark(fb_stale);
	fbcons_mark(fb_dirty);
	fbcons_paint_as(how);
}

#if	UROS_DEVELOPMENT
void fbcons_forget_rows(unsigned rows)
{
	unsigned r;

	for (r = 0; r < rows && r < fb_rows; r++) {
		(void) atomic_test_and_set_bit(&fb_stale[r / 64], r % 64);
		(void) atomic_test_and_set_bit(&fb_dirty[r / 64], r % 64);
	}
}
#endif

/* Raise the flag, and wait out the draws that began before it (#499). */
static void fbcons_stop_drawing(void)
{
	fb_given = 1;
	__asm__ volatile("mfence" : : : "memory");
	while (fb_drawing != 0)
		__asm__ volatile("pause" : : : "memory");
	fbcons_flush();
}

/*
 * The display is about to stop decoding, for the reason numbered `why', and
 * decodes again (#1109).  See fbcons.h.
 *
 * ⚠️ The bit in fb_dark first and the wait after it, as fbcons_stop_drawing()
 * has them: a painter counts itself in and then reads the flag, so once the
 * count has been seen at zero no glyph goes on.  The wait is for one glyph of
 * a painter on another processor; one on this processor has ended, since a
 * painter keeps its processor.
 */
void fbcons_dark(unsigned why)
{
	if (atomic_test_and_set_bit(&fb_dark, why))
		return;
	while (fb_drawing != 0)
		cpu_pause();
	if (fb_off == 0) {
		fb_dark_times++;
		fb_dark_since = rdtsc_ordered();
	}
	(void) atomic_test_and_set_bit(&fb_off, why);
}

void fbcons_lit(unsigned why)
{
	if (!atomic_test_and_clear_bit(&fb_off, why))
		return;
	if (fb_off == 0) {
		uint64_t t = rdtsc_ordered() - fb_dark_since;

		if (t > fb_dark_longest)
			fb_dark_longest = t;
	}
	(void) atomic_test_and_clear_bit(&fb_dark, why);
}

int fbcons_dark_counts(uint64_t *times, uint64_t *longest, uint64_t *lost)
{
	*times = fb_dark_times;
	*longest = fb_dark_longest;
	*lost = fb_lost;
	return fb_dark != 0;
}

#if	UROS_DEVELOPMENT
/* The cells the panel is not known to show as the grid has them. */
static unsigned fbcons_behind(void)
{
	unsigned r, c, n = 0;

	for (r = 0; r < fb_rows; r++)
		for (c = 0; c < fb_cols; c++)
			if (fb_shown[r * FB_MAX_COLS + c] !=
			    fb_cell[r * FB_MAX_COLS + c])
				n++;
	return n;
}

#define FB_DARK_SELFTEST	63u	/* no function's: they count from 0 */

/*
 * The row the line is said on is stale as well, as every row is that a task
 * drew over (#499): all its cells are due, and not those of the line alone.
 * And the rows are gone through while the display is dark as a painter does
 * that had begun before it was, which takes their marks and has to put them
 * back.
 */
void fbcons_dark_selftest(void)
{
	uint64_t	then, after;
	unsigned	waiting, left, row;
	int		marked;

	if (!fb_ready)
		return;
	cons_flush();

	row = fb_row;
	then = fb_glyphs;
	fbcons_dark(FB_DARK_SELFTEST);
	(void) atomic_test_and_set_bit(&fb_stale[row / 64], row % 64);
	cons_printf("UrMach x86-64: fbcons: this line is said while nothing "
		    "may be drawn (#1109)\n");
	cons_flush();
	fbcons_paint_rows();
	then = fb_glyphs - then;
	waiting = fbcons_behind();
	marked = fbcons_marked();

	fbcons_lit(FB_DARK_SELFTEST);
	after = fb_glyphs;
	cons_flush();
	after = fb_glyphs - after;
	left = fbcons_behind();

	/* Not one of the times this boot's display stopped decoding. */
	fb_dark_times = 0;
	fb_dark_longest = 0;

	cons_printf("UrMach x86-64: fbcons: a line said while the display is "
		    "dark: %llu glyphs drawn then, and %u cells left to draw%s; "
		    "once it is not, %llu drawn of the %u of a row to be drawn "
		    "whole, and %u left%s (#1109)\n",
		    (unsigned long long) then, waiting,
		    marked ? "" : " in no row that is marked",
		    (unsigned long long) after, fb_cols, left,
		    then == 0 && waiting != 0 && marked && after >= fb_cols &&
		    left == 0 && !fbcons_marked() ? "" :
		    " -- WRONG, none, some, as many and none are due");
}
#endif	/* UROS_DEVELOPMENT */

void fbcons_hand_over(void)
{
	if (!fb_ready || fb_held)
		return;
	fb_held = 1;
	fbcons_stop_drawing();
}

/* The last mapping gone, and a thread with no lock held (#499). */
void fbcons_take_back(void)
{
	if (!fb_held)
		return;
	fb_held = 0;
	fb_given = 0;
	fbcons_repaint(FBCONS_PAINT_WAIT);
}

/*
 * #499: the way down takes the screen back from the task that maps it, as it
 * takes COM1 back from its driver (cons_async_set()), and for the same reason:
 * a panic nobody can read is the one failure the console exists to prevent.
 * It runs before the other processors are stopped, so the task may draw for a
 * moment more over what is repainted -- a panic possibly garbled beats a panic
 * lost, the trade COM1 makes too.  fb_held stays: DDB may let the machine go
 * on, and then fbcons_ddb_left() gives the screen back.
 */
void fbcons_way_down(void)
{
	if (!fb_ready || !fb_given)
		return;
	fb_given = 0;
	fbcons_repaint(FBCONS_PAINT_NOW);
}

/*
 * ⚠️ AND NO WAIT FOR THE DRAWS IN FLIGHT (#970).  DDB gives the console back
 * before it lets the other processors go (ddb_enter: cons_ddb_session(0), then
 * ddb_release_others()), and one its NMI parked inside paint_cell(), between
 * the two counts, keeps fb_drawing above zero until it runs again -- as does
 * this processor, when the breakpoint DDB stopped at was inside paint_cell():
 * fbcons_stop_drawing()'s wait would never end, and the machine would hang
 * leaving the debugger.  The flag goes up and nothing waits: a glyph a parked
 * processor had begun may land on the task's screen when it runs on, the
 * trade the way down makes for a panic.
 */
void fbcons_ddb_left(void)
{
	if (fb_held && !fb_given) {
		fb_given = 1;
		__asm__ volatile("mfence" : : : "memory");
	}
}

/*
 * The line that ended reaches the panel when it is painted, and the painter's
 * fence puts it there (#568, #1147).
 */
static void fbcons_newline(void)
{
	fb_col = 0;
	if (fb_row + 1 < fb_rows)
		fb_row++;
	else
		fbcons_scroll();	/* and it decides where the cursor lands */
}

/*
 * A glyph where the cursor is.  Its number is the font's, not a byte's: the
 * decoder hands over 0x1A for U+2192, which as a byte is a control code.
 */
static void fbcons_put(uint8_t glyph)
{
	if (fb_col >= fb_cols)
		fbcons_newline();

	grid_cell(glyph, fb_col, fb_row);
	fb_col++;
}

static void fbcons_draw(uint8_t c)
{
	switch (c) {
	case '\r':
		fb_col = 0;
		return;
	case '\n':
		fbcons_newline();
		return;
	case '\b':
		if (fb_col > 0)
			fb_col--;
		return;
	case '\t':
		do {
			fbcons_draw(' ');
		} while ((fb_col & 7) != 0 && fb_col != 0);
		return;
	default:
		break;
	}

	/*
	 * Anything else below a space is a control code with no glyph.  Drawn
	 * as nothing rather than as the font's picture of it: the console's
	 * job here is to be readable, and a screen full of smiling faces from
	 * codepage 437 is how a bell becomes a bug report.
	 */
	if (c < 0x20)
		return;

	fbcons_put(c);
}

/*
 * A byte as the console is handed it, through the decoder (#661): an ASCII
 * byte acted on as above, and a glyph for what the bytes before it spelled.
 */
static void fbcons_byte(uint8_t b)
{
	unsigned int	out[2];
	unsigned int	n, i;

	n = fbcons_utf8_feed(&fb_utf8, b, out);
	for (i = 0; i < n; i++)
		if (out[i] & FBCONS_UTF8_GLYPH)
			fbcons_put((uint8_t) out[i]);
		else
			fbcons_draw((uint8_t) out[i]);
}

/* Kept for fbcons_init() to draw, while there is no screen (#666). */
static void fbcons_keep(char c)
{
	uint32_t slot;

	if (fb_early_closed)
		return;
	slot = atomic_add32(&fb_early_len, 1);
	if (slot < FB_EARLY_SIZE)
		fb_early[slot] = c;
}

void fbcons_putc(char ch)
{
	if (!fb_ready) {
		fbcons_keep(ch);
		return;
	}
	fbcons_byte((uint8_t)ch);
}

/*
 * The decoder against sequences whose answer is known (#661), at every boot
 * and before anything is drawn with it.  On a state of its own: the console's
 * is the screen's, and a test that left a sequence open in it would break the
 * first character drawn after.
 *
 * The cases are the ones the decoder has to tell apart.  The em dash, which
 * the font has no glyph for and an alias gives one, and is why this exists;
 * U+2192, a glyph whose number is a control code's; a code point the font
 * cannot draw, and the first of them kept; and broken bytes, replaced one
 * maximal subpart at a time -- an overlong form and a surrogate, three each,
 * since their second byte is out of the first's range (Table 3-7), and a
 * sequence an ASCII byte cut short, one and the byte.
 */
#define G	FBCONS_UTF8_GLYPH
#define R	(FBCONS_UTF8_GLYPH | FBCONS_FONT_REPLACEMENT)

static const struct {
	const char	*in;
	unsigned int	 want[4];	/* what is drawn, then zero */
	unsigned int	 no_glyph;	/* and the counts after it */
	unsigned int	 first;
	unsigned int	 not_utf8;
} fb_utf8_cases[] = {
	{ "\xe2\x80\x94",	{ G | 0xc4 },		0, 0, 0 },	/* — */
	{ "\xe2\x86\x92",	{ G | 0x1a },		0, 0, 0 },	/* → */
	{ "\xc3\xa9",		{ G | 0x82 },		0, 0, 0 },	/* é */
	{ "\xc2\xa0",		{ G | 0xff },		0, 0, 0 },	/* nbsp */
	{ "A\t\n",		{ 'A', '\t', '\n' },	0, 0, 0 },
	{ "\xe2\x9a\xa0",	{ R },			1, 0x26a0, 0 },	/* ⚠ */
	{ "\xf0\x9f\x98\x80",	{ R },			1, 0x1f600, 0 },
	{ "\xe0\x80\x80",	{ R, R, R },		0, 0, 3 },	/* overlong */
	{ "\xed\xa0\x80",	{ R, R, R },		0, 0, 3 },	/* surrogate */
	{ "\xe2\x80" "A",	{ R, 'A' },		0, 0, 1 },	/* cut short */
	{ "\x94",		{ R },			0, 0, 1 },	/* alone */
};

#undef G
#undef R

void fbcons_utf8_selftest(void)
{
	unsigned int	nc = sizeof(fb_utf8_cases) / sizeof(fb_utf8_cases[0]);
	unsigned int	i, j, k, n, due, got[8], out[2];

	for (i = 0; i < nc; i++) {
		struct fbcons_utf8	 u = { 0 };
		const char		*p;
		int			 same;

		n = 0;
		for (p = fb_utf8_cases[i].in; *p; p++) {
			k = fbcons_utf8_feed(&u, (unsigned char) *p, out);
			for (j = 0; j < k && n < 8; j++)
				got[n++] = out[j];
		}
		for (due = 0; due < 4 && fb_utf8_cases[i].want[due]; due++)
			;
		same = n == due && u.need == 0 &&
		       u.no_glyph == fb_utf8_cases[i].no_glyph &&
		       u.first_no_glyph == fb_utf8_cases[i].first &&
		       u.not_utf8 == fb_utf8_cases[i].not_utf8;
		for (j = 0; same && j < n; j++)
			same = got[j] == fb_utf8_cases[i].want[j];
		if (same)
			continue;
		cons_printf("UrMach x86-64: fbcons: the UTF-8 decoder drew case "
			    "%u of %u as %u glyphs or bytes, the first %x, "
			    "where %u were due, the first %x; %u without a glyph "
			    "(the first %x) and %u not UTF-8, where %u (%x) and "
			    "%u were — WRONG (#661)\n",
			    i, nc, n, n ? got[0] : 0, due,
			    fb_utf8_cases[i].want[0], u.no_glyph,
			    u.first_no_glyph, u.not_utf8,
			    fb_utf8_cases[i].no_glyph, fb_utf8_cases[i].first,
			    fb_utf8_cases[i].not_utf8);
		return;
	}
	cons_printf("UrMach x86-64: fbcons: the UTF-8 decoder drew all %u "
		    "cases as the font's table and Unicode's maximal subparts "
		    "say (#661)\n", nc);
}

/*
 * What was kept so far, for the other reader of the same bytes: #373's zone,
 * which starts after the first of them were said and before fbcons_init()
 * closes the buffer.  How many are in it, and in *offered how many were
 * handed over in all, which is more once the buffer has filled.  Read on the
 * boot processor before any other runs, so no slot is taken and unwritten.
 */
uint32_t fbcons_early(const char **bytes, uint32_t *offered)
{
	uint32_t len = fb_early_len;

	*bytes = fb_early;
	*offered = len;
	return len < FB_EARLY_SIZE ? len : FB_EARLY_SIZE;
}

/*
 * What the range registers say about the framebuffer's aperture.
 *
 * 🔑 REPORTED, NOT ACTED ON, and that is a deliberate difference from i386.
 * #372 checks this and declines write-combining when the aperture is already
 * write-BACK, because forcing WC on it would slow scattered stores.  That
 * caveat does not apply here: the only alternative this pmap offers for device
 * memory is UNCACHEABLE, and write-combining beats uncacheable either way --
 * the SDM's combining rules give WC for MTRR-UC with PAT-WC and for MTRR-WB
 * with PAT-WC alike.  So there is no branch, only a number on the record, and
 * a machine where the choice turns out to matter will be visible rather than
 * guessed at.
 *
 * Variable ranges only: the fixed ones cover the first megabyte and a linear
 * framebuffer is never there.
 */
static unsigned fbcons_mtrr_type(uint64_t pa)
{
	uint64_t	def = rdmsr(0x2FF);		/* IA32_MTRR_DEF_TYPE */
	unsigned	vcnt = (unsigned)(rdmsr(0xFE) & 0xFF);	/* MTRRCAP */
	unsigned	i;

	/* E clear: the registers are off and the whole space is uncacheable. */
	if ((def & (1ULL << 11)) == 0)
		return 0;

	for (i = 0; i < vcnt; i++) {
		uint64_t base = rdmsr(0x200 + 2 * i);
		uint64_t mask = rdmsr(0x201 + 2 * i);

		if ((mask & (1ULL << 11)) == 0)		/* V, valid */
			continue;
		if ((pa & mask & ~0xFFFULL) == (base & mask & ~0xFFFULL))
			return (unsigned)(base & 0xFF);
	}

	return (unsigned)(def & 0xFF);
}

static const char *fbcons_memtype_name(unsigned t)
{
	switch (t) {
	case 0:	return "UC";
	case 1:	return "WC";
	case 4:	return "WT";
	case 5:	return "WP";
	case 6:	return "WB";
	default: return "?";
	}
}

/* The screen, mapped and cleared: 1 when it can be drawn on. */
static int fbcons_open(void)
{
	uint64_t	va, size;
	unsigned	r, c;

	if (!fbcons_fb.present)
		return 0;

	/*
	 * 🔴 The depths this can draw, and a refusal that says so.  A mode
	 * with a depth nothing here handles is not a failure of the machine
	 * and must not be silent either: a console that quietly drew nothing
	 * would be indistinguishable from one that is broken, which is the
	 * whole failure mode this file exists to remove.
	 */
	fb_bytespp = fbcons_fb.bpp / 8;
	if (fb_bytespp < 2 || fb_bytespp > 4) {
		cons_printf("UrMach x86-64: fbcons: the loader's framebuffer "
			    "is %u bits a pixel, which this cannot draw into "
			    "— screen output is off, COM1 is unaffected "
			    "(#568)\n", (unsigned) fbcons_fb.bpp);
		return 0;
	}

	fb_cols = fbcons_fb.width / FONT_W;
	fb_rows = fbcons_fb.height / FONT_H;
	if (fb_cols > FB_MAX_COLS)
		fb_cols = FB_MAX_COLS;
	if (fb_rows > FB_MAX_ROWS)
		fb_rows = FB_MAX_ROWS;
	if (fb_cols == 0 || fb_rows == 0) {
		cons_printf("UrMach x86-64: fbcons: %ux%u is smaller than one "
			    "character — screen output is off (#568)\n",
			    fbcons_fb.width, fbcons_fb.height);
		return 0;
	}

	/*
	 * Map only the scanlines the console will use.  The panel may be
	 * taller than FB_MAX_ROWS characters, and mapping rows nothing will
	 * ever write is address space spent on nothing -- the device region is
	 * a bump allocator that never gives anything back.
	 */
	size = (uint64_t)fbcons_fb.pitch * (uint64_t)(fb_rows * FONT_H);

	/*
	 * 🔴 WRITE-COMBINING, and it is the difference between a console and a
	 * console that costs seventeen seconds of a boot.  Mapped uncacheable,
	 * a glyph is 128 separate four-byte bus transactions -- 9675 ns under
	 * KVM, measured.  Nothing is read back from here, ever, so there is no
	 * reason for a store to be delivered on its own.
	 *
	 * ⚠️ pmap_enable_wc() must already have run ON THIS PROCESSOR, which
	 * machine_init() does immediately above this call, and each application
	 * processor does for itself: the attribute table is per-processor.
	 */
	va = pmap_map_device_wc(fbcons_fb.addr, size);
	if (va == 0) {
		cons_printf("UrMach x86-64: fbcons: could not map the "
			    "framebuffer at %llx — screen output is off "
			    "(#568)\n",
			    (unsigned long long) fbcons_fb.addr);
		return 0;
	}
	fb_base = (uint8_t *)(uintptr_t)va;

	/*
	 * A black screen and a grid of spaces that agrees with it.
	 *
	 * ⚠️ Painted rather than assumed cleared.  Whatever the firmware or
	 * the loader left on the panel is still there, and a console that
	 * started writing over a GRUB menu would be legible only in the places
	 * it had reached.  Every row stale, so every cell is painted through
	 * paint_cell() and the cost of the clear is counted like every other
	 * glyph: it is the largest single thing this console ever does, and a
	 * per-boot figure that silently left it out would be describing a
	 * different console.
	 */
	for (r = 0; r < fb_rows; r++)
		for (c = 0; c < fb_cols; c++)
			fb_cell[r * FB_MAX_COLS + c] = ' ';
	fbcons_repaint(FBCONS_PAINT_NOW);

	cons_printf("UrMach x86-64: fbcons: %ux%u characters at %llx, the "
		    "aperture's range registers say %s, mapped "
		    "write-combining (#568)\n",
		    fb_cols, fb_rows, (unsigned long long) fbcons_fb.addr,
		    fbcons_memtype_name(fbcons_mtrr_type(fbcons_fb.addr)));

	fb_step = fb_rows / FB_SCROLL_FRACTION;
	if (fb_step == 0)
		fb_step = 1;

	fb_col = 0;
	fb_row = 0;
	return 1;
}

/*
 * What the console was handed while it could not draw, and what becomes of it
 * (#666).  With -f it is drawn in order, and after each line the boot waits
 * FB_EARLY_LINE_US, so that a camera pointed at a machine with no serial port
 * can read it; without -f only its size is said.  Either way the keeping stops
 * here: from now on a byte is drawn, or there is no screen to draw it on.
 *
 * ⚠️ fb_ready stays clear while the kept bytes are drawn, so a line printed
 * meanwhile -- the pauses are long, and an interrupt may print -- is kept
 * behind them and drawn in its turn, not in the middle of one of them.
 */
static void fbcons_early_draw(void)
{
	uint32_t	drawn = 0, lines = 0, kept, offered;
	int		paced = boot_flag('f');
	uint64_t	glyphs = fb_glyphs;
	uint8_t		c;

	if (paced)
		for (;;) {
			kept = fb_early_len;
			if (kept > FB_EARLY_SIZE)
				kept = FB_EARLY_SIZE;
			if (drawn == kept)
				break;
			c = (uint8_t) fb_early[drawn++];
			fbcons_byte(c);
			if (c == '\n') {
				lines++;
				fbcons_paint_as(FBCONS_PAINT_NOW);
				delay(FB_EARLY_LINE_US);
			}
		}
	fbcons_paint_as(FBCONS_PAINT_NOW);	/* #1147: a line left open */

	fb_early_closed = 1;
	offered = fb_early_len;
	/*
	 * #661: bytes were offered past those kept, and a sequence the last
	 * kept byte left open was finished among them -- the wire had it
	 * whole.  It is closed here, while nothing else draws, and not by the
	 * first live byte, which would draw a ■ for it and count it as not
	 * UTF-8 in every report after; the screen says what it lost below.
	 */
	if (paced && offered > drawn)
		fb_utf8.need = 0;
	fb_ready = 1;
	glyphs = fb_glyphs - glyphs;	/* read, not inferred from the bytes */

	if (!paced) {
		cons_printf("UrMach x86-64: fbcons: %u bytes were printed before "
			    "the screen existed and went to COM1 only; -f draws "
			    "them here (#666)\n", offered);
		return;
	}
	cons_printf("UrMach x86-64: fbcons: -f: the %u lines printed before the "
		    "screen existed are drawn above: %u bytes, %llu glyphs, one "
		    "line every %u ms (#666)\n", lines, drawn,
		    (unsigned long long) glyphs, FB_EARLY_LINE_US / 1000);
	if (offered > drawn)
		cons_printf("UrMach x86-64: fbcons: %u bytes printed before the "
			    "screen existed are not on it (this keeps %u), and "
			    "COM1 had them (#666)\n", offered - drawn,
			    FB_EARLY_SIZE);
}

void fbcons_init(void)
{
	if (fbcons_open())
		fbcons_early_draw();
	else
		fb_early_closed = 1;
}
