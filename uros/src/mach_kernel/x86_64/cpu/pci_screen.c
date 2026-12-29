/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 */

/*
 *	pci_screen.c — the functions the console's screen is behind, and what
 *	the console is told of them (#1109).  See <cpu/pci_screen.h>.
 */

#include <stdint.h>

#include <boot/multiboot2.h>
#include <cpu/pci_screen.h>
#include <cpu/pci_tree.h>
#include <cpu/regs.h>
#include <ddb/fbcons.h>
#include <device/pci.h>
#include <kern/misc_protos.h>	/* printf */
#include <sync/atomic.h>

/* From the root down, the display last; how many, once they are all written. */
static uint16_t		 screen_path[PCI_PATH_MAX];
static volatile uint32_t screen_steps;

/*
 * Held around a write and what the console is told of it, so that the two agree
 * whoever writes at once.  As pci_cfg.c's lock of the port pair, and for its
 * reasons: with interrupts off, and none of the lock package's.  What is waited
 * for under it is a glyph being drawn on another processor.
 */
static volatile uint8_t	 screen_lock;
static uint64_t		 screen_flags;

int
pci_screen_before(uint8_t bus, uint8_t dev, uint8_t func, uint32_t value)
{
	uint16_t	bdf = (uint16_t)((bus << 8) | (dev << 3) | func);
	unsigned	n = screen_steps, i;
	uint64_t	flags;

	for (i = 0; i < n; i++)
		if (screen_path[i] == bdf)
			break;
	if (i == n)
		return -1;

	flags = read_rflags();
	interrupts_disable();
	while (atomic_swap8(&screen_lock, 1) != 0)
		cpu_pause();
	screen_flags = flags;

	if (!(value & PCI_CMD_MEM_ENABLE))
		fbcons_dark(i);
	return (int)i;
}

void
pci_screen_after(int which, uint32_t value)
{
	uint64_t flags = screen_flags;

	if (value & PCI_CMD_MEM_ENABLE)
		fbcons_lit((unsigned)which);
	(void) atomic_swap8(&screen_lock, 0);
	if (flags & RFLAGS_IF)
		interrupts_enable();
}

void
pci_screen_init(void)
{
	struct mb2_framebuffer	fb;
	unsigned		n;
	uint16_t		screen;

	if (!fbcons_present() || !fbcons_loader_framebuffer(&fb))
		return;

	n = pci_path(fb.addr, screen_path);
	if (n == 0) {
		printf("UrMach x86-64: console: the screen at 0x%llx is in no "
		       "device's region, so nothing says when it stops "
		       "answering (#1109)\n", (unsigned long long)fb.addr);
		return;
	}
	(void) atomic_swap32(&screen_steps, n);

	screen = screen_path[n - 1];
	printf("UrMach x86-64: console: the screen at 0x%llx is %02x:%02x.%u's, "
	       "behind %u bridge(s); nothing is drawn on it while a function it "
	       "is behind does not decode memory (#1109)\n",
	       (unsigned long long)fb.addr, screen >> 8, (screen >> 3) & 0x1F,
	       screen & 7, n - 1);
}
