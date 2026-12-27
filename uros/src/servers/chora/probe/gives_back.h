/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 */

/*
 * gives_back -- the question that a probe asks of any driver over libdriver, whatever
 * its device is (#914): what it had and did not need, or could not use, goes back.
 * ahci_probe, virtio_blk_probe and virtio_net_probe ask it.
 */

#ifndef _GIVES_BACK_H_
#define _GIVES_BACK_H_

#include "libdriver.h"

/* What opens a driver's controller and what closes it. */
struct probed_opening {
	struct driver		*d;
	void			*what;
	int			(*open)(void *what);	/* -1: refused */
	void			(*close)(void *what);
};

/*
 * Every way out of open() that a refusal makes, taken: with the first thing that
 * it asks libdriver for refused, then the second, until it opens whole, and
 * closed.  Nothing that it had may be kept.  Closed as this begins and ends.  1 where
 * it was so, and 0, WRONG, with a line.
 */
int	probe_gives_back(const struct probed_opening *o);

/* How many things the module has of libdriver's at this moment. */
unsigned int	probe_holds(const struct driver *d);

#endif /* _GIVES_BACK_H_ */
