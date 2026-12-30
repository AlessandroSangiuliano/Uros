/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 */

/*
 *	pci_screen.h — the functions the console's screen is behind (#1109).
 *
 *	🔴 A FUNCTION WHOSE MEMORY DECODING IS SWITCHED OFF TAKES WHAT IS BEHIND
 *	IT OFF THE BUS, and the framebuffer the kernel's console draws on is
 *	behind some: a display, and the bridges above it.  It happens in every
 *	boot.  How long a region is can be measured only with the decoding off,
 *	and the display's are measured twice: by the HAL's scan, a call to the
 *	kernel for each access, and by the kernel as a driver claims it.  The
 *	console knew of neither and drew on, on a device that did not answer:
 *	ddb/fbcons.c says what that cost.
 *
 *	🔑 IT IS TOLD WHERE THE REGISTER IS WRITTEN.  Every write of configuration
 *	space is pci_cfg_write()'s, so whoever switches the decoding off passes
 *	here, and so will whoever does tomorrow: the console steps back before
 *	the write that switches it off, and goes on after the one that switches
 *	it on again.
 *
 *	⚠️ By the function and not by the address: a region's address is all ones
 *	for a part of the time this is about.  So the functions are looked up
 *	once, as the screen is opened, and nothing in this system moves one.
 */

#ifndef	_X86_64_CPU_PCI_SCREEN_H_
#define	_X86_64_CPU_PCI_SCREEN_H_

#include <stdint.h>

/* Look them up and say them, once fbcons_init() has opened the screen. */
void pci_screen_init(void);

/*
 * Around a write of `value' in the command register of a function of segment
 * 0.  pci_screen_before() answers which of the screen's functions it is, for
 * pci_screen_after() to be called with once the write is made, or -1 when it
 * is none of them and there is nothing to call.  Between the two no other
 * write of one of theirs is made.
 */
int pci_screen_before(uint8_t bus, uint8_t dev, uint8_t func, uint32_t value);
void pci_screen_after(int which, uint32_t value);

#endif	/* _X86_64_CPU_PCI_SCREEN_H_ */
