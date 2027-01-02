/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 */

/*
 * blk_driver.h -- what is to be expected of a disk's driver (#968), by the HAL, which starts
 * one again when it dies, and by the driver itself.
 */

#ifndef _BLK_DRIVER_H_
#define _BLK_DRIVER_H_

#include <stdint.h>

enum blk_driver {
	BLK_DRIVER_NONE,	/* there is none, nor will the HAL start one by itself */
	BLK_DRIVER_TO_COME,	/* it is being started, or has not served yet */
	BLK_DRIVER_SERVES,	/* whatever its disks are found by is out */
};

/* The driver of the PCI function `device', bus << 8 | slot << 3 | function. */
enum blk_driver	blk_driver_of(uint32_t device);

#endif /* _BLK_DRIVER_H_ */
