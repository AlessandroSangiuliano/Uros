/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 *
 * hal_device.h -- what a client of the HAL sees of a device: the record that
 * hal_list_devices() answers an array of, and the states of the driver that the
 * HAL started for it, which hal_get_driver_state() answers.
 *
 * Its own header (#968), as hal_state.h is: hal_server.h has the HAL's own
 * globals too, whose names are what a client calls its ports.
 */

#ifndef _HAL_DEVICE_H_
#define _HAL_DEVICE_H_

#include <stdint.h>
#include <pci_bar.h>		/* #427: struct pci_bar_region */
#include <hal_state.h>		/* HAL_DEV_* */

#define HAL_MAX_DEVICES		128
#define HAL_MAX_BARS		6

/* ================================================================
 * Device record
 *
 * This is the on-the-wire layout returned by hal_list_devices (OOL
 * buffer holds an array of these back-to-back).  Keep it POD and
 * fixed-size so the client can iterate without MIG typing help.
 *
 * ⚠️ Untyped means producer and consumer must come from the same build --
 * true before #427 and still true after it.  It is written down because the
 * regions below carry 64-bit members, which change this struct's alignment
 * and padding as well as its size: the half a reader does not see.
 * ================================================================ */

struct hal_device_info {
	uint32_t	bus;
	uint32_t	slot;
	uint32_t	func;
	uint32_t	vendor_device;		/* PCI 0x00 */
	uint32_t	class_rev;		/* PCI 0x08 */
	uint32_t	irq;			/* PCI 0x3C interrupt line */

	/*
	 * The device's regions, decoded (#427).
	 *
	 * 🔑 REGIONS, and a count, where this was `uint32_t bars[6]' -- the six
	 * raw slot values, filled on every scan and read by nothing.  Six slots
	 * are not six regions: a 64-bit memory BAR occupies two of them, so how
	 * many there are is not known until pci_bars_decode() has walked them,
	 * and n_bars is what makes that answer sayable at all.
	 *
	 * ⚠️ The old field could not have been corrected in place.  A decoded
	 * BAR is a 64-bit base plus a size plus the space type, and none of the
	 * three fits in a uint32_t -- fixing the loop while keeping the type
	 * would have written a truncated address more carefully, with every
	 * guard still green.
	 *
	 * `size' is filled in by the measurement, which happens once: see
	 * pci_bar.h for why a size is probed rather than read, and
	 * hal_registry_add() for why a rescan no longer touches this record at
	 * all -- a refresh from a fresh scan would put zeros back over every
	 * size the HAL had measured.
	 */
	uint32_t		n_bars;
	struct pci_bar_region	bars[HAL_MAX_BARS];

	/*
	 * 🔴 WHICH DRIVER BOUND THIS DEVICE IS NOT IN HERE, and #513 put it
	 * here first and moved it out.  This record is what a SCAN produces --
	 * what the bus says about a device -- and hal_registry_add() refreshes
	 * it wholesale every time a rescan sees the same BDF.  A field the scan
	 * cannot produce, kept in the record the scan overwrites, survives only
	 * because somebody remembered to copy it across; and that is the defect
	 * #427 described in the field it removed, rebuilt with a guard in front
	 * of it.
	 *
	 * 🔑 Kept beside the registry instead, where the refresh cannot reach
	 * it: impossible rather than remembered.  hal_get_device_state() is how
	 * it is read, and it is a separate routine for a second reason -- this
	 * one changes while a machine runs and everything above it does not.
	 */
};

/*
 * #964: the state of the driver the HAL started for a device, which
 * get_driver_state() answers, and how many times it was started.  A chora
 * that dies is started again after a delay, HAL_CHORA_BACKOFF_MS doubled with
 * each death that comes within HAL_CHORA_STEADY_S of its start; after
 * HAL_CHORA_STARTS_MAX such starts in a row the HAL gives up, and says so.
 * A death the HAL asked for is no crash: a stopped driver stays ended, and an
 * updated one is started at its end with its new module, once.
 */
#define HAL_DRIVER_NONE		0	/* the HAL started no driver for it */
#define HAL_DRIVER_RUNNING	1	/* its chora runs */
#define HAL_DRIVER_RESTARTING	2	/* it died, and is started again soon */
#define HAL_DRIVER_GAVE_UP	3	/* it died soon after each of its last starts */
#define HAL_DRIVER_STOPPED	4	/* stopped on request, started only on request */
#define HAL_DRIVER_UPDATING	5	/* ended on request, started again at its end */

#endif /* _HAL_DEVICE_H_ */
