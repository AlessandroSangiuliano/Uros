/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 *
 * Which of the machine's pages are free, a bit each in the order of their
 * addresses (#821): how pages that lie side by side are found.
 */

#ifndef	_VM_FREE_MAP_H_
#define	_VM_FREE_MAP_H_

#include <mach/boolean.h>

#define	FREE_MAP_BITS		(8 * (unsigned int) sizeof(unsigned long))
#define	FREE_MAP_WORDS(n)	(((n) + FREE_MAP_BITS - 1) / FREE_MAP_BITS)

static __inline__ void
free_map_set(
	unsigned long	*map,
	unsigned int	i)
{
	map[i / FREE_MAP_BITS] |= 1UL << (i % FREE_MAP_BITS);
}

static __inline__ void
free_map_clear(
	unsigned long	*map,
	unsigned int	i)
{
	map[i / FREE_MAP_BITS] &= ~(1UL << (i % FREE_MAP_BITS));
}

static __inline__ boolean_t
free_map_is_set(
	const unsigned long	*map,
	unsigned int		i)
{
	return (map[i / FREE_MAP_BITS] >> (i % FREE_MAP_BITS)) & 1;
}

/*
 * The first bit from i on, below n, that is set, or that is clear: n where
 * there is none.  A word at a time.
 */
static __inline__ unsigned int
free_map_next(
	const unsigned long	*map,
	unsigned int		i,
	unsigned int		n,
	boolean_t		set)
{
	unsigned long	flip = set ? 0UL : ~0UL;
	unsigned long	bits;
	unsigned int	w = i / FREE_MAP_BITS;

	if (i >= n)
		return n;

	bits = (map[w] ^ flip) & (~0UL << (i % FREE_MAP_BITS));
	while (bits == 0) {
		if (++w >= FREE_MAP_WORDS(n))
			return n;
		bits = map[w] ^ flip;
	}

	i = w * FREE_MAP_BITS + (unsigned int) __builtin_ctzl(bits);
	return i < n ? i : n;
}

/*
 * The first bit from i on that has `run' set ones side by side from itself on,
 * all below n: n where there is none.
 *
 * A word is looked at twice at most, however the bits lie: where every other
 * page is free there are half as many runs as pages, and a look at each of
 * them would take as long as one at each page.
 */
static __inline__ unsigned int
free_map_run(
	const unsigned long	*map,
	unsigned int		i,
	unsigned int		n,
	unsigned int		run)
{
	unsigned int	words = FREE_MAP_WORDS(n);
	unsigned int	w, have, step, begin, end;
	unsigned long	bits, next, from;

	if (run > FREE_MAP_BITS) {
		/*
		 * It goes past the end of the word that it begins in: from the
		 * last clear bit of a word on, and nowhere else in it.
		 */
		for (; i < n; i = end) {
			w = i / FREE_MAP_BITS;
			bits = ~map[w];
			end = (w + 1) * FREE_MAP_BITS;
			begin = end - (bits == 0 ? FREE_MAP_BITS :
				       (unsigned int) __builtin_clzl(bits));
			if (begin < i)
				begin = i;
			end = free_map_next(map, end, n, FALSE);
			if (begin < end && end - begin >= run)
				return begin;
		}
		return n;
	}

	from = ~0UL << (i % FREE_MAP_BITS);
	for (w = i / FREE_MAP_BITS; w < words; w++, from = ~0UL) {
		bits = map[w];
		next = w + 1 < words ? map[w + 1] : 0;

		/* A bit stays set where `have' of them begin. */
		for (have = 1; have < run && bits != 0; have += step) {
			step = have < run - have ? have : run - have;
			bits &= bits >> step | next << (FREE_MAP_BITS - step);
			next &= next >> step;
		}
		bits &= from;
		if (bits != 0) {
			i = w * FREE_MAP_BITS +
			    (unsigned int) __builtin_ctzl(bits);
			return i < n && n - i >= run ? i : n;
		}
	}
	return n;
}

#endif	/* _VM_FREE_MAP_H_ */
