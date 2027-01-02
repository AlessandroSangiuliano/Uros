/*
 * Copyright 1991-1998 by Open Software Foundation, Inc. 
 *              All Rights Reserved 
 *  
 * Permission to use, copy, modify, and distribute this software and 
 * its documentation for any purpose and without fee is hereby granted, 
 * provided that the above copyright notice appears in all copies and 
 * that both the copyright notice and this permission notice appear in 
 * supporting documentation. 
 *  
 * OSF DISCLAIMS ALL WARRANTIES WITH REGARD TO THIS SOFTWARE 
 * INCLUDING ALL IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS 
 * FOR A PARTICULAR PURPOSE. 
 *  
 * IN NO EVENT SHALL OSF BE LIABLE FOR ANY SPECIAL, INDIRECT, OR 
 * CONSEQUENTIAL DAMAGES OR ANY DAMAGES WHATSOEVER RESULTING FROM 
 * LOSS OF USE, DATA OR PROFITS, WHETHER IN ACTION OF CONTRACT, 
 * NEGLIGENCE, OR OTHER TORTIOUS ACTION, ARISING OUT OF OR IN CONNECTION 
 * WITH THE USE OR PERFORMANCE OF THIS SOFTWARE. 
 * 
 */
/*
 * MkLinux
 */
#ifndef	_VM_CPM_H_
#define	_VM_CPM_H_

/*
 *	File:	vm/cpm.h
 *	Author:	Alan Langerman
 *	Date:	April 1995 and January 1996
 *
 *	Contiguous physical memory allocator.
 */

#include <stdint.h>

#include <mach_kdb.h>
#include <mach_counters.h>
#include <uros_development.h>
#include <vm/vm_page.h>

/*
 *	Return a linked list of physically contiguous
 *	wired pages.  Caller is responsible for disposal
 *	via cpm_release.
 *
 *	These pages are all in "gobbled" state when .
 */
extern kern_return_t
	cpm_allocate(vm_size_t size, vm_page_t *list, boolean_t wire);

/*
 *	The same, every page at or below max_pa (#417): KERN_NO_SPACE
 *	when no run lies that low.
 */
extern kern_return_t
	cpm_allocate_below(vm_size_t size, vm_page_t *list, boolean_t wire,
			   vm_offset_t max_pa);

/*
 *	The lowest run of npages pages that are all free, lie side by side and
 *	end at or below max_pa: the place in `pages' of its first, or `count'
 *	when there is none (#821).  `pages' are `count' of them in the order of
 *	their addresses, and `map' has a bit for each, set while it is free.
 */
extern unsigned int
	vm_page_free_run(const unsigned long *map, vm_page_t pages,
			 unsigned int count, unsigned int npages,
			 vm_offset_t max_pa);

#if	UROS_DEVELOPMENT
/*
 *	The memory's pages, their map and the list of the free ones against each
 *	other, in one look under the free list's lock; and the test at boot that
 *	asks for it (vm/cpm_test.c).
 */
struct vm_page_census {
	vm_page_t	array;		/* their structures, in order */
	unsigned int	pages;		/* of them, the boot image's too */
	unsigned int	astray;		/* not above the one before, or not
					   found by its address */
	unsigned int	differ;		/* free and no bit, or the reverse */
	vm_offset_t	where;		/* the first of these */
	unsigned int	bits;		/* that are set */
	unsigned int	longest;	/* run of free ones, side by side */
	unsigned int	listed;		/* on the free list */
	unsigned int	counted;	/* vm_page_free_count_lowmem */
	uint64_t	walk;		/* cycles that the list took */
};

extern void	vm_page_census(struct vm_page_census *c);
extern void	cpm_test(void);
#endif	/* UROS_DEVELOPMENT */

/*
 *	CPM-specific event counters.
 */
#define	VM_CPM_COUNTERS		(MACH_KDB && MACH_COUNTERS && VM_CPM)
#if	VM_CPM_COUNTERS
#define	cpm_counter(foo)	foo
#else	/* VM_CPM_COUNTERS */
#define	cpm_counter(foo)
#endif	/* VM_CPM_COUNTERS */

#endif	/* _VM_CPM_H_ */
