/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 */

/* gives_back.c -- see gives_back.h. */

#include "gives_back.h"

unsigned int
probe_holds(const struct driver *d)
{
	return d->held.regions + d->held.buffers + d->held.interrupts;
}

/*
 * The tests that find a driver right all go by the one way in, and what is not
 * given back is not given back on the ways out: so each of them is taken.
 */
int
probe_gives_back(const struct probed_opening *o)
{
	struct driver	*d = o->d;
	unsigned int	k, had = 0, kept = 0, not_opened = 0;
	int		opened = -1, whole = 0, ok;

	for (k = 1; k < 32 && !whole; k++) {
		(void)driver_refuse(d, k);
		opened = o->open(o->what);
		whole = driver_refuse(d, 0) != 0;	/* not come to the k-th */
		had = probe_holds(d);
		if (opened < 0) {
			not_opened++;
			kept += had;
		} else {
			o->close(o->what);	/* it did without, or had it all */
			kept += probe_holds(d);
		}
	}
	/* Its registers, its interrupt and its commands' memory, at the least. */
	ok = whole && opened > 0 && not_opened >= 3 && had >= 3 && kept == 0;
	driver_log(d, "%sthe controller opened %u times, each time with the next "
		   "thing it asks for refused: %u times it was not, and the last it "
		   "had all %u of them; %u were kept (#914)", ok ? "" : "WRONG -- ",
		   k - 1, not_opened, had, kept);
	return ok;
}
