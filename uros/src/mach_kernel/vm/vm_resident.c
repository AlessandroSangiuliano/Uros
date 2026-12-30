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
 */
/*
 * MkLinux
 */
/* CMU_HIST */
/*
 * Revision 2.20.3.1  92/03/03  16:27:21  jeffreyh
 * 	Changes from TRUNK
 * 	[92/02/26  12:36:11  jeffreyh]
 * 
 * Revision 2.21  92/01/14  16:48:32  rpd
 * 	Changed vm_page_info for CountInOut.
 * 	[92/01/14            rpd]
 * 
 * Revision 2.20  91/10/09  16:20:54  af
 * 	Added vm_page_deactivate_behind.
 * 	[91/10/05            rpd]
 * 
 * Revision 2.19  91/08/28  11:19:00  jsb
 * 	Added vm_page_free_count_minimum.
 * 	Fixed divergence between vm_page_free and vm_page_replace.
 * 	Fixed vm_page_deactivate to handle absent/fictitious pages properly.
 * 	[91/08/07            rpd]
 * 	Replaced divergent, expanded vm_page_free code in vm_page_replace
 * 	with a call to vm_page_free itself.
 * 	[91/08/15  18:49:59  jsb]
 * 
 * Revision 2.18  91/07/31  18:22:15  dbg
 * 	Redefine 'private' to mean private memory, not private page
 * 	structure.  Calling vm_page_free on a private page frees the
 * 	page structure but not the page.
 * 	[91/07/30  17:27:50  dbg]
 * 
 * Revision 2.17  91/07/01  08:28:24  jsb
 * 	Removed accidently merged hack.
 * 	[91/06/29  17:47:21  jsb]
 * 
 * 	20-Jun-91 David L. Black (dlb) at Open Software Foundation
 * 	Need vm_page_replace in all configurations.
 * 	[91/06/29  16:37:31  jsb]
 * 
 * Revision 2.16  91/06/20  07:33:45  rvb
 * 	Add pmap_page_grap_phys_addr() so that we don't have to
 *	export vm_page_t.
 * 
 * Revision 2.15  91/06/17  15:49:43  jsb
 * 	Renamed NORMA conditionals. Fixed vm_page_rename implementation.
 * 	[91/06/17  11:25:16  jsb]
 * 
 * Revision 2.14  91/06/06  17:08:43  jsb
 * 	NORMA_IPC: added vm_page_replace.
 * 	[91/05/14  09:40:19  jsb]
 * 
 * Revision 2.13  91/05/18  14:42:01  rpd
 * 	Renamed vm_page_fictitious_zone to vm_page_zone.
 * 	[91/05/16            rpd]
 * 
 * 	Moved deactivate-behind code from vm_page_alloc to vm_page_insert.
 * 	[91/04/21            rpd]
 * 
 * 	Fixed vm_page_deactivate as suggested by rfr,
 * 	to clear the reference bit on inactive/referenced pages.
 * 	[91/04/20            rpd]
 * 
 * 	Added vm_page_fictitious_addr.
 * 	[91/04/10            rpd]
 * 
 * 	Restored vm_page_laundry_count.
 * 	[91/04/07            rpd]
 * 
 * 	Changed vm_page_release to use thread_wakeup_one.
 * 	[91/04/05            rpd]
 * 	Added vm_page_grab_fictitious, etc.
 * 	[91/03/29            rpd]
 * 	Added vm_page_bootstrap, pmap_startup, pmap_steal_memory.
 * 	[91/03/25            rpd]
 * 
 * Revision 2.12  91/05/14  17:51:19  mrt
 * 	Correcting copyright
 * 
 * Revision 2.11  91/03/16  15:07:02  rpd
 * 	Reverted to the previous version of vm_page_deactivate,
 * 	which doesn't look at the busy bit.  Changed vm_page_alloc
 * 	to not deactivate busy pages.
 * 	[91/03/11            rpd]
 * 
 * 	Fixed simple-locking typo.
 * 	[91/03/09            rpd]
 * 	Added continuation argument to vm_page_wait.
 * 	[91/02/05            rpd]
 * 
 * Revision 2.10  91/02/05  18:00:27  mrt
 * 	Changed to new Mach copyright
 * 	[91/02/01  16:34:44  mrt]
 * 
 * Revision 2.9  91/01/08  16:46:06  rpd
 * 	Changed to singly-linked VP bucket chains.
 * 	[91/01/03            rpd]
 * 
 * 	Removed count field from VP buckets.
 * 	Added vm_page_info.
 * 	[91/01/02            rpd]
 * 	Added vm_page_grab, vm_page_release.
 * 	Changed vm_wait/VM_WAIT to vm_page_wait/VM_PAGE_WAIT.
 * 	[90/12/09  17:41:15  rpd]
 * 
 * Revision 2.8  90/11/05  14:35:12  rpd
 * 	Changed vm_page_deactivate to remove busy pages from the page queues.
 * 	Now it requires that the page's object be locked.
 * 	[90/11/04            rpd]
 * 
 * Revision 2.7  90/10/25  14:50:50  rwd
 * 	Made vm_page_alloc_deactivate_behind TRUE.
 * 	[90/10/24            rwd]
 * 
 * 	Removed the max_mapping field of pages.
 * 	[90/10/22            rpd]
 * 
 * Revision 2.6  90/10/12  13:07:03  rpd
 * 	Initialize vm_page_template's software reference bit.
 * 	In vm_page_deactivate, clear the software reference bit
 * 	in addition to using pmap_clear_reference.
 * 	[90/10/08            rpd]
 * 
 * Revision 2.5  90/08/27  22:16:11  dbg
 * 	Fixed vm_page_free, vm_page_wire, vm_page_unwire
 * 	to only modify vm_page_wire_count for real pages.
 * 	[90/08/23            rpd]
 * 
 * Revision 2.4  90/02/22  20:06:53  dbg
 * 	Fix vm_page_deactivate to work for pages that are wired or
 * 	already inactive.
 * 	[90/02/09            dbg]
 * 		PAGE_WAKEUP --> PAGE_WAKEUP_DONE in vm_page_free() to reflect
 * 		the fact that it clears the busy flag.  Remove PAGE_WAKEUP from
 * 		vm_page_unwire; callers are responsible for this, and it didn't
 * 		work right if the page was wired more than once.
 * 		[89/12/13            dlb]
 * 
 * Revision 2.3  90/01/11  11:48:34  dbg
 * 	Removed all spl protection from VM system.
 * 	Removed vm_page_free_synchronized.
 * 	[90/01/03            dbg]
 * 
 * 	Added changes from mainline:
 * 
 * 		Retract special preemption technology for pageout daemon.
 * 		[89/10/10            mwyoung]
 * 
 * 		Add documentation of global variables.
 * 		Declare vm_page_bucket_t for VP table; add count and
 * 		lock fields.
 * 		[89/04/29            mwyoung]
 * 
 * 		Separate "private" from "fictitious" page attributes.
 * 		[89/04/22            mwyoung]
 * 
 * 		Made the deactivate-behind optimization conditional on
 * 		vm_page_alloc_deactivate_behind, which is FALSE for now.
 * 		[89/08/31  19:32:59  rpd]
 * 
 * 		Increased zdata_size to allow for more zones.
 * 		[89/07/31  17:13:06  jsb]
 * 
 * 		Changed from 8 to 15 the threshold that triggers invocation of
 * 		Debugger() in vm_page_alloc().  On the M500 with few buffers
 * 		was causing trouble. [af]
 * 
 * Revision 2.2  89/09/08  11:29:00  dbg
 * 	Fixed vm_page_free to decrement vm_page_laundry_count
 * 	only if the freed page was in the laundry.  Also
 * 	made vm_page_free fix vm_page_wire_count when freeing
 * 	a wired page.
 * 
 * 	Revision 2.16  89/06/12  14:53:18  jsb
 * 		Picked up bug fix (missing splimp) from Sequent via dlb.
 * 		[89/06/12  14:38:34  jsb]
 * 
 * 	Revision 2.15  89/06/02  11:38:00  rvb
 * 		Changed from 8 to 15 the threshold that triggers invocation of
 * 		Debugger() in vm_page_alloc().  On the M500 with few buffers
 * 		was causing trouble. [af]
 * 
 * Revision 2.14  89/04/18  21:29:17  mwyoung
 * 	Recent history:
 * 		Add vm_page_fictitious_zone.
 * 		Handle absent pages in vm_page_free().
 * 		Eliminate use of owner and clean fields to vm_page_t.
 * 	History condensation:
 * 	 	Reorganize vm_page_startup to avoid bad physical addresses.
 * 		Use a template for initialization [mwyoung].
 * 		Provide separate vm_page_init() function for outside use [mwyoung].
 * 		Split up page system lock [dbg].
 * 		Initial external memory management integration [bolosky, mwyoung].
 * 		Plenty of bug fixes [dbg, avie, mwyoung].
 * 		Converted to active/inactive/free list queues [avie].
 * 		Created [avie].
 * 	[89/04/18            mwyoung]
 * 
 */
/* CMU_ENDHIST */
/* 
 * Mach Operating System
 * Copyright (c) 1991,1990,1989,1988,1987 Carnegie Mellon University
 * All Rights Reserved.
 * 
 * Permission to use, copy, modify and distribute this software and its
 * documentation is hereby granted, provided that both the copyright
 * notice and this permission notice appear in all copies of the
 * software, derivative works or modified versions, and any portions
 * thereof, and that both notices appear in supporting documentation.
 * 
 * CARNEGIE MELLON ALLOWS FREE USE OF THIS SOFTWARE IN ITS "AS IS"
 * CONDITION.  CARNEGIE MELLON DISCLAIMS ANY LIABILITY OF ANY KIND FOR
 * ANY DAMAGES WHATSOEVER RESULTING FROM THE USE OF THIS SOFTWARE.
 * 
 * Carnegie Mellon requests users of this software to return to
 * 
 *  Software Distribution Coordinator  or  Software.Distribution@CS.CMU.EDU
 *  School of Computer Science
 *  Carnegie Mellon University
 *  Pittsburgh PA 15213-3890
 * 
 * any improvements or extensions that they make and grant Carnegie Mellon
 * the rights to redistribute these changes.
 */
/*
 */
/*
 *	File:	vm/vm_page.c
 *	Author:	Avadis Tevanian, Jr., Michael Wayne Young
 *
 *	Resident memory management module.
 */

#include <mach/vm_prot.h>
#include <mach/vm_statistics.h>
#include <kern/counters.h>
#include <kern/sched_prim.h>
#include <kern/task.h>
#include <kern/thread.h>
#include <kern/zalloc.h>
#include <kern/xpr.h>
#include <vm/pmap.h>
#include <vm/vm_init.h>
#include <vm/vm_map.h>
#include <vm/vm_page.h>
#include <vm/vm_pageout.h>
#include <vm/vm_kern.h>			/* kernel_memory_allocate() */
#include <kern/misc_protos.h>
#include <kern/fault_profile.h>	/* #482 */
#include <zone_debug.h>
#include <vm/cpm.h>
#include <mach/machine/vm_param.h>	/* pa_is_lowmem */
#include <kern/boot_modules.h>		/* the boot image's pages */
#include <kern/tsc.h>
#include <vm/free_map.h>

/*
 *	Associated with page of user-allocatable memory is a
 *	page structure.
 */

/*
 *	These variables record the values returned by vm_page_bootstrap,
 *	for debugging purposes.  The implementation of pmap_steal_memory
 *	and pmap_startup here also uses them internally.
 */

vm_offset_t virtual_space_start;
vm_offset_t virtual_space_end;

/*
 *	The vm_page_lookup() routine, which provides for fast
 *	(virtual memory object, offset) to page lookup, employs
 *	the following hash table.  The vm_page_{insert,remove}
 *	routines install and remove associations in the table.
 *	[This table is often called the virtual-to-physical,
 *	or VP, table.]
 */
typedef struct {
	decl_mutex_data(,lock)
	vm_page_t	pages;
#if	MACH_PAGE_HASH_STATS
	int		cur_count;		/* current count */
	int		hi_count;		/* high water mark */
#endif /* MACH_PAGE_HASH_STATS */
} vm_page_bucket_t;

vm_page_bucket_t *vm_page_buckets;		/* Array of buckets */
unsigned int	vm_page_bucket_count = 0;	/* How big is array? */
unsigned int	vm_page_hash_mask;		/* Mask for hash function */
unsigned int	vm_page_hash_shift;		/* Shift for hash function */

#if	MACH_PAGE_HASH_STATS
/* This routine is only for debug.  It is intended to be called by
 * hand by a developer using a kernel debugger.  This routine prints
 * out vm_page_hash table statistics to the kernel debug console.
 */
void
hash_debug(void)
{
	int	i;
	int	numbuckets = 0;
	int	highsum = 0;
	int	maxdepth = 0;

	for (i = 0; i < vm_page_bucket_count; i++) {
		if (vm_page_buckets[i].hi_count) {
			numbuckets++;
			highsum += vm_page_buckets[i].hi_count;
			if (vm_page_buckets[i].hi_count > maxdepth)
				maxdepth = vm_page_buckets[i].hi_count;
		}
	}
	printf("Total number of buckets: %d\n", vm_page_bucket_count);
	printf("Number used buckets:     %d = %d%%\n",
		numbuckets, 100*numbuckets/vm_page_bucket_count);
	printf("Number unused buckets:   %d = %d%%\n",
		vm_page_bucket_count - numbuckets,
		100*(vm_page_bucket_count-numbuckets)/vm_page_bucket_count);
	printf("Sum of bucket max depth: %d\n", highsum);
	printf("Average bucket depth:    %d.%2d\n",
		highsum/vm_page_bucket_count,
		highsum%vm_page_bucket_count);
	printf("Maximum bucket depth:    %d\n", maxdepth);
}
#endif /* MACH_PAGE_HASH_STATS */

/*
 *	The virtual page size is currently implemented as a runtime
 *	variable, but is constant once initialized using vm_set_page_size.
 *	This initialization must be done in the machine-dependent
 *	bootstrap sequence, before calling other machine-independent
 *	initializations.
 *
 *	All references to the virtual page size outside this
 *	module must use the PAGE_SIZE, PAGE_MASK and PAGE_SHIFT
 *	constants.
 */
#ifndef PAGE_SIZE_FIXED
vm_size_t	page_size  = 4096;
vm_size_t	page_mask  = 4095;
int		page_shift = 12;
#endif /* PAGE_SIZE_FIXED */

/*
 *	Resident page structures are initialized from
 *	a template (see vm_page_alloc).
 *
 *	When adding a new field to the virtual memory
 *	object structure, be sure to add initialization
 *	(see vm_page_bootstrap).
 */
struct vm_page	vm_page_template;

/*
 *	Resident pages that represent real memory
 *	are allocated from a free list.
 */
queue_head_t	vm_page_queue_free;		/* lowmem free list */
vm_page_t	vm_page_queue_free_highmem;	/* highmem free list */
vm_page_t       vm_page_queue_fictitious;
decl_mutex_data(,vm_page_queue_free_lock)
unsigned int	vm_page_free_wanted;
int		vm_page_free_count;		/* total free (lowmem + highmem) */
int		vm_page_free_count_lowmem;	/* lowmem free only */
int		vm_page_fictitious_count;

unsigned int	vm_page_free_count_minimum;	/* debugging */

/*
 *	The structures of the memory's pages (#821): one array of them, in the
 *	order of the pages' addresses, and each stands for the same page for
 *	good.  And a bit for each, in the same order, set while the page is on
 *	vm_page_queue_free: pages that lie side by side are found there, a word
 *	at a time, and the free list need not be in any order.
 *
 *	The bits change with the free list, under vm_page_queue_free_lock.
 */
static vm_page_t	vm_page_array;
static unsigned int	vm_page_array_count;
static unsigned long	*vm_page_free_map;

/*
 *	Occasionally, the virtual memory system uses
 *	resident page structures that do not refer to
 *	real pages, for example to leave a page with
 *	important state information in the VP table.
 *
 *	These page structures are allocated the way
 *	most other kernel structures are.
 */
zone_t	vm_page_zone;
decl_mutex_data(,vm_page_alloc_lock)

/*
 *	Fictitious pages don't have a physical address,
 *	but we must initialize phys_addr to something.
 *	For debugging, this should be a strange value
 *	that the pmap module can recognize in assertions.
 */
vm_offset_t vm_page_fictitious_addr = (vm_offset_t) -1;

/*
 *	Resident page structures are also chained on
 *	queues that are used by the page replacement
 *	system (pageout daemon).  These queues are
 *	defined here, but are shared by the pageout
 *	module.
 */
queue_head_t	vm_page_queue_active;
queue_head_t	vm_page_queue_inactive;
decl_mutex_data(,vm_page_queue_lock)
int		vm_page_active_count;
int		vm_page_inactive_count;
int		vm_page_wire_count;
int		vm_page_gobble_count = 0;
int		vm_page_wire_count_warning = 0;
int		vm_page_gobble_count_warning = 0;

/* the following fields are protected by the vm_page_queue_lock */
int	vm_page_pin_count = 0;			/* number of pinned pages */

decl_simple_lock_data(,vm_page_preppin_lock)

/*
 *	Several page replacement parameters are also
 *	shared with this module, so that page allocation
 *	(done here in vm_page_alloc) can trigger the
 *	pageout daemon.
 */
int	vm_page_free_target = 0;
int	vm_page_free_min = 0;
int	vm_page_inactive_target = 0;
int	vm_page_free_reserved = 0;
int	vm_page_laundry_count = 0;

/*
 *	The VM system has a couple of heuristics for deciding
 *	that pages are "uninteresting" and should be placed
 *	on the inactive queue as likely candidates for replacement.
 *	These variables let the heuristics be controlled at run-time
 *	to make experimentation easier.
 */

boolean_t vm_page_deactivate_hint = TRUE;

/* 
 * Definition for automatic physical memory reservation.  Declared in
 * vm_page.h, defined here.  See vm_page.h for details.  There's an
 * extra zero entry to allow the code to compile if there are no requests
 * for physical memory allocation; pmem_reserve_ctl_size is decremented
 * by one to compensate.
 */
struct pmem_reserve pmem_reserve_ctl_array[] = {
    { 0, (vm_offset_t *) 0 }
};

struct pmem_reserve *pmem_reserve_ctl = &pmem_reserve_ctl_array[0];

int pmem_reserve_ctl_size =
  (sizeof(pmem_reserve_ctl_array) / sizeof(struct pmem_reserve)) - 1;

/*
 *	vm_set_page_size:
 *
 *	Sets the page size, perhaps based upon the memory
 *	size.  Must be called before any use of page-size
 *	dependent functions.
 *
 *	Sets page_shift and page_mask from page_size.
 */
void
vm_set_page_size(void)
{
#ifndef PAGE_SIZE_FIXED
	page_mask = page_size - 1;

	if ((page_mask & page_size) != 0)
		panic("vm_set_page_size: page size not a power of two");

	for (page_shift = 0; ; page_shift++)
		if ((1 << page_shift) == page_size)
			break;
#endif /* PAGE_SIZE_FIXED */
}

/*
 *	vm_page_bootstrap:
 *
 *	Initializes the resident memory module.
 *
 *	Allocates memory for the page cells, and
 *	for the object/offset-to-page hash table headers.
 *	Each page cell is initialized and placed on the free list.
 *	Returns the range of available kernel virtual memory.
 */

void
vm_page_bootstrap(
	vm_offset_t		*startp,
	vm_offset_t		*endp)
{
	register vm_page_t	m;
	int			i;
	unsigned int		log1;
	unsigned int		log2;
	unsigned int		size;

	/*
	 *	Initialize the vm_page template.
	 */

	m = &vm_page_template;
	m->object = VM_OBJECT_NULL;	/* reset later */
	m->offset = 0;			/* reset later */
	m->wire_count = 0;

	m->inactive = FALSE;
	m->active = FALSE;
	m->laundry = FALSE;
	m->free = FALSE;
	m->reference = FALSE;
	m->pageout = FALSE;
	m->poisoned = FALSE;	/* #385 hunt */

	m->busy = TRUE;
	m->wanted = FALSE;
	m->tabled = FALSE;
	m->fictitious = FALSE;
	m->private = FALSE;
	m->absent = FALSE;
	m->error = FALSE;
	m->dirty = FALSE;
	m->cleaning = FALSE;
	m->precious = FALSE;
	m->clustered = FALSE;
	m->lock_supplied = FALSE;
	m->unusual = FALSE;
	m->restart = FALSE;

	m->highmem = FALSE;
	m->phys_addr = 0;		/* reset later */

	m->page_lock = VM_PROT_NONE;
	m->unlock_request = VM_PROT_NONE;
	m->page_error = KERN_SUCCESS;

	/*
	 *	Initialize the page queues.
	 */

	mutex_init(&vm_page_queue_free_lock, ETAP_VM_PAGEQ_FREE);
	mutex_init(&vm_page_queue_lock, ETAP_VM_PAGEQ);
	simple_lock_init(&vm_page_preppin_lock, ETAP_VM_PREPPIN);

	queue_init(&vm_page_queue_free);
	vm_page_queue_free_highmem = VM_PAGE_NULL;
	vm_page_queue_fictitious = VM_PAGE_NULL;
	queue_init(&vm_page_queue_active);
	queue_init(&vm_page_queue_inactive);

	vm_page_free_wanted = 0;

	/*
	 *	Steal memory for the map and zone subsystems.
	 */

	vm_map_steal_memory();
	zone_steal_memory();

	/*
	 *	Allocate (and initialize) the virtual-to-physical
	 *	table hash buckets.
	 *
	 *	The number of buckets should be a power of two to
	 *	get a good hash function.  The following computation
	 *	chooses the first power of two that is greater
	 *	than the number of physical pages in the system.
	 */

	if (vm_page_bucket_count == 0) {
		unsigned int npages = pmap_free_pages();

		vm_page_bucket_count = 1;
		while (vm_page_bucket_count < npages)
			vm_page_bucket_count <<= 1;
	}

	vm_page_hash_mask = vm_page_bucket_count - 1;

	/*
	 *	Calculate object shift value for hashing algorithm:
	 *		O = log2(sizeof(struct vm_object))
	 *		B = log2(vm_page_bucket_count)
	 *	        hash shifts the object left by
	 *		B/2 - O
	 */
	size = vm_page_bucket_count;
	for (log1 = 0; size > 1; log1++) 
		size /= 2;
	size = sizeof(struct vm_object);
	for (log2 = 0; size > 1; log2++) 
		size /= 2;
	vm_page_hash_shift = log1/2 - log2 + 1;

	if (vm_page_hash_mask & vm_page_bucket_count)
		printf("vm_page_bootstrap: WARNING -- strange page hash\n");

	vm_page_buckets = (vm_page_bucket_t *)
		pmap_steal_memory(vm_page_bucket_count *
				  sizeof(vm_page_bucket_t));

	for (i = 0; i < vm_page_bucket_count; i++) {
		register vm_page_bucket_t *bucket = &vm_page_buckets[i];

		bucket->pages = VM_PAGE_NULL;
		mutex_init(&bucket->lock, ETAP_VM_BUCKET);
#if     MACH_PAGE_HASH_STATS
		bucket->cur_count = 0;
		bucket->hi_count = 0;
#endif /* MACH_PAGE_HASH_STATS */
	}

	/*
	 *	Machine-dependent code allocates the resident page table.
	 *	It uses vm_page_init to initialize the page frames.
	 *	The code also returns to us the virtual space available
	 *	to the kernel.  We don't trust the pmap module
	 *	to get the alignment right.
	 */

	pmap_startup(&virtual_space_start, &virtual_space_end);
	virtual_space_start = round_page(virtual_space_start);
	virtual_space_end = trunc_page(virtual_space_end);

	*startp = virtual_space_start;
	*endp = virtual_space_end;

	/*
	 *	Compute the initial "wire" count.
	 *	Up until now, the pages which have been set aside are not under 
	 *	the VM system's control, so although they aren't explicitly
	 *	wired, they nonetheless can't be moved. At this moment,
	 *	all VM managed pages are "free", courtesy of pmap_startup.
	 */
	vm_page_wire_count = atop(mem_size) - vm_page_free_count;	/* initial value */

	printf("vm_page_bootstrap: %d free pages (%d lowmem, %d highmem)\n",
		vm_page_free_count, vm_page_free_count_lowmem,
		vm_page_free_count - vm_page_free_count_lowmem);
	vm_page_free_count_minimum = vm_page_free_count;
}

#ifndef	MACHINE_PAGES
/*
 *	We implement pmap_steal_memory and pmap_startup with the help
 *	of two simpler functions, pmap_virtual_space and pmap_next_page.
 */

vm_offset_t
pmap_steal_memory(
	vm_size_t size)
{
	vm_offset_t addr, vaddr, paddr;

	/*
	 *	We round the size to a round multiple.
	 */

	size = (size + sizeof (void *) - 1) &~ (sizeof (void *) - 1);

	/*
	 *	If this is the first call to pmap_steal_memory,
	 *	we have to initialize ourself.
	 */

	if (virtual_space_start == virtual_space_end) {
		pmap_virtual_space(&virtual_space_start, &virtual_space_end);

		/*
		 *	The initial values must be aligned properly, and
		 *	we don't trust the pmap module to do it right.
		 */

		virtual_space_start = round_page(virtual_space_start);
		virtual_space_end = trunc_page(virtual_space_end);
	}

	/*
	 *	Allocate virtual memory for this request.
	 */

	addr = virtual_space_start;
	virtual_space_start += size;

	/*
	 *	Allocate and map physical pages to back new virtual pages.
	 */

	for (vaddr = round_page(addr);
	     vaddr < addr + size;
	     vaddr += PAGE_SIZE) {
		if (!pmap_next_page(&paddr))
			panic("pmap_steal_memory");

		/*
		 *	XXX Logically, these mappings should be wired,
		 *	but some pmap modules barf if they are.
		 */

		/*
		 * #407: nothing to unwind to.  This runs before the VM
		 * exists, stealing the memory the VM will be built out of,
		 * so a mapping that does not happen leaves the kernel with
		 * an address it believes in and cannot touch.
		 *
		 * i386 would already have panicked inside pmap_expand.  The
		 * difference is where it says so: here the message can name
		 * what was being mapped, which three levels down it cannot.
		 */
		if (pmap_enter(pmap_kernel(), vaddr, paddr,
			       VM_PROT_READ|VM_PROT_WRITE, FALSE) != 0)
			panic("pmap_steal_memory: could not map 0x%lx -> 0x%lx",
			      (unsigned long) vaddr, (unsigned long) paddr);
		/*
		 * Account for newly stolen memory
		 */
		vm_page_wire_count++;

	}

	return addr;
}

/*
 *	Put the pages of vm_page_array, which have an address and nothing else
 *	yet, in the order of their addresses (#821).
 *
 *	All but a few are: the machine gives its own, from `first' on, from the
 *	lowest up or from the highest down, and what it had taken and given back
 *	is not in its place.
 */
static void
vm_page_array_sort(
	unsigned int	first)
{
	vm_page_t	pages = vm_page_array;
	unsigned int	i, j, last = vm_page_array_count - 1;
	vm_offset_t	addr;

	if (pages[first].phys_addr > pages[last].phys_addr)
		for (i = first, j = last; i < j; i++, j--) {
			addr = pages[i].phys_addr;
			pages[i].phys_addr = pages[j].phys_addr;
			pages[j].phys_addr = addr;
		}

	for (i = 1; i <= last; i++) {
		addr = pages[i].phys_addr;
		for (j = i; j > 0 && pages[j - 1].phys_addr > addr; j--)
			pages[j].phys_addr = pages[j - 1].phys_addr;
		pages[j].phys_addr = addr;
	}
}

void
pmap_startup(
	vm_offset_t *startp,
	vm_offset_t *endp)
{
	unsigned int i, npages, image_pages;
	vm_offset_t paddr, image, image_end;
	vm_size_t image_size;
	vm_page_t m;

	/*
	 *	We calculate how many page frames we will have
	 *	and then allocate the page structures in one chunk.
	 */

	npages = ((PAGE_SIZE * pmap_free_pages() +
		   (round_page(virtual_space_start) - virtual_space_start)) /
		  (PAGE_SIZE + sizeof *vm_page_array));

	/*
	 *	The boot image's pages are of the memory too, and the machine
	 *	does not count them as free: exec_map() gives them to the first
	 *	task, and from then on they come and go as the others do (#821).
	 */
	if (!machine_boot_module(0, &image, &image_size))
		image = image_size = 0;
	image_end = round_page(image + image_size);
	image = trunc_page(image);
	image_pages = atop(image_end - image);
	npages += image_pages;

	vm_page_array = (vm_page_t)
		pmap_steal_memory(npages * sizeof *vm_page_array);
	vm_page_free_map = (unsigned long *)
		pmap_steal_memory(FREE_MAP_WORDS(npages) *
				  sizeof *vm_page_free_map);
	for (i = 0; i < FREE_MAP_WORDS(npages); i++)
		vm_page_free_map[i] = 0;

	for (i = 0; i < image_pages; i++)
		vm_page_array[i].phys_addr = image + i * PAGE_SIZE;
	while (i < npages && pmap_next_page(&paddr))
		vm_page_array[i++].phys_addr = paddr;
	if (i == image_pages)
		panic("pmap_startup: the machine has no free page");
	vm_page_array_count = i;
	vm_page_array_sort(image_pages);

	/*
	 *	Initialize the page frames, and release them in reverse order
	 *	so that physical pages initially get allocated in ascending
	 *	addresses.
	 */

	for (i = vm_page_array_count; i > 0; i--) {
		m = &vm_page_array[i - 1];
		paddr = m->phys_addr;
		vm_page_init(m, paddr);
		if (!pa_is_lowmem(paddr))
			m->highmem = TRUE;
		if (paddr < image || paddr >= image_end)
			vm_page_release(m);
	}

	/*
	 *	We have to re-align virtual_space_start,
	 *	because pmap_steal_memory has been using it.
	 */

	virtual_space_start = round_page(virtual_space_start);

	*startp = virtual_space_start;
	*endp = virtual_space_end;
}
#endif	/* MACHINE_PAGES */

/*
 *	Routine:	vm_page_module_init
 *	Purpose:
 *		Second initialization pass, to be done after
 *		the basic VM system is ready.
 */
void
vm_page_module_init(void)
{
	vm_page_zone = zinit((vm_size_t) sizeof(struct vm_page),
			     0, PAGE_SIZE, "vm pages");
#if	ZONE_DEBUG
	zone_debug_disable(vm_page_zone);
#endif	/* ZONE_DEBUG */

	/*
	 *	The fictitious pages, and they alone (#821): the memory's
	 *	own are pmap_startup()'s array, which is no part of this zone,
	 *	and one of them freed here is a wild free that zfree() finds.
	 */
	zone_change(vm_page_zone, Z_EXPAND, FALSE);
	zone_change(vm_page_zone, Z_EXHAUST, TRUE);

	mutex_init(&vm_page_alloc_lock, ETAP_VM_PAGE_ALLOC);
}

/*
 *	How many of `count' pages, in the order of their addresses, lie below
 *	one.
 */
static unsigned int
vm_page_count_below(
	vm_page_t	pages,
	unsigned int	count,
	vm_offset_t	phys_addr)
{
	unsigned int	low = 0, high = count, mid;

	while (low < high) {
		mid = low + (high - low) / 2;
		if (pages[mid].phys_addr < phys_addr)
			low = mid + 1;
		else
			high = mid;
	}
	return low;
}

/*
 *	vm_page_at:
 *
 *	The structure of the page at a physical address, whoever has it now;
 *	VM_PAGE_NULL where the memory has none there.
 */
vm_page_t
vm_page_at(
	vm_offset_t	phys_addr)
{
	unsigned int	i;

	phys_addr = trunc_page(phys_addr);
	i = vm_page_count_below(vm_page_array, vm_page_array_count, phys_addr);
	return i < vm_page_array_count &&
	       vm_page_array[i].phys_addr == phys_addr
	       ? &vm_page_array[i] : VM_PAGE_NULL;
}

/*
 *	vm_page_hash:
 *
 *	Distributes the object/offset key pair among hash buckets.
 *
 *	NOTE:	To get a good hash function, the bucket count should
 *		be a power of two.
 */
#define vm_page_hash(object, offset) (\
	( ((natural_t)(vm_offset_t)object<<vm_page_hash_shift) + (natural_t)atop(offset))\
	 & vm_page_hash_mask)

/*
 *	vm_page_insert:		[ internal use only ]
 *
 *	Inserts the given mem entry into the object/object-page
 *	table and object list.
 *
 *	The object must be locked.
 */

void
vm_page_insert(
	register vm_page_t	mem,
	register vm_object_t	object,
	register vm_offset_t	offset)
{
	register vm_page_bucket_t *bucket;

        XPR(XPR_VM_PAGE,
                "vm_page_insert, object 0x%X offset 0x%X page 0x%X\n",
                (integer_t)object, (integer_t)offset, (integer_t)mem, 0,0);

	VM_PAGE_CHECK(mem);

	if (mem->tabled)
		panic("vm_page_insert");

	assert(!object->internal || offset < object->size);

	/* only insert "pageout" pages into "pageout" objects,
	 * and normal pages into normal objects */
	assert(object->pageout == mem->pageout);

	/*
	 *	Record the object/offset pair in this page
	 */

	mem->object = object;
	mem->offset = offset;

	/*
	 *	Insert it into the object_object/offset hash table
	 */

	bucket = &vm_page_buckets[vm_page_hash(object, offset)];
	mutex_lock(&bucket->lock);
	mem->next = bucket->pages;
	bucket->pages = mem;
#if     MACH_PAGE_HASH_STATS
	if (++bucket->cur_count > bucket->hi_count)
		bucket->hi_count = bucket->cur_count;
#endif /* MACH_PAGE_HASH_STATS */
	mutex_unlock(&bucket->lock);

	/*
	 *	Now link into the object's list of backed pages.
	 */

	queue_enter(&object->memq, mem, vm_page_t, listq);
	mem->tabled = TRUE;

	/*
	 *	Show that the object has one more resident page.
	 */

	object->resident_page_count++;
}

/*
 *	vm_page_replace:
 *
 *	Exactly like vm_page_insert, except that we first
 *	remove any existing page at the given offset in object.
 *
 *	The object and page queues must be locked.
 */

void
vm_page_replace(
	register vm_page_t	mem,
	register vm_object_t	object,
	register vm_offset_t	offset)
{
	register vm_page_bucket_t *bucket;

	VM_PAGE_CHECK(mem);

	if (mem->tabled)
		panic("vm_page_replace");

	/*
	 *	Record the object/offset pair in this page
	 */

	mem->object = object;
	mem->offset = offset;

	/*
	 *	Insert it into the object_object/offset hash table,
	 *	replacing any page that might have been there.
	 */

	bucket = &vm_page_buckets[vm_page_hash(object, offset)];
	mutex_lock(&bucket->lock);
	if (bucket->pages) {
		vm_page_t *mp = &bucket->pages;
		register vm_page_t m = *mp;
		do {
			if (m->object == object && m->offset == offset) {
				/*
				 * Remove page from bucket and from object,
				 * and return it to the free list.
				 */
				*mp = m->next;
				queue_remove(&object->memq, m, vm_page_t,
					     listq);
				m->tabled = FALSE;
				object->resident_page_count--;

				/*
				 * Return page to the free list.
				 * Note the page is not tabled now, so this
				 * won't self-deadlock on the bucket lock.
				 */

				vm_page_free(m);
				break;
			}
			mp = &m->next;
		} while (m = *mp);
		mem->next = bucket->pages;
	} else {
		mem->next = VM_PAGE_NULL;
	}
	bucket->pages = mem;
	mutex_unlock(&bucket->lock);

	/*
	 *	Now link into the object's list of backed pages.
	 */

	queue_enter(&object->memq, mem, vm_page_t, listq);
	mem->tabled = TRUE;

	/*
	 *	And show that the object has one more resident
	 *	page.
	 */

	object->resident_page_count++;
}

/*
 *	vm_page_remove:		[ internal use only ]
 *
 *	Removes the given mem entry from the object/offset-page
 *	table and the object page list.
 *
 *	The object and page must be locked.
 */

void
vm_page_remove(
	register vm_page_t	mem)
{
	register vm_page_bucket_t	*bucket;
	register vm_page_t	this;

        XPR(XPR_VM_PAGE,
                "vm_page_remove, object 0x%X offset 0x%X page 0x%X\n",
                (integer_t)mem->object, (integer_t)mem->offset, 
		(integer_t)mem, 0,0);

	assert(mem->tabled);
	assert(!mem->cleaning);
	VM_PAGE_CHECK(mem);

	/*
	 *	Remove from the object_object/offset hash table
	 */

	bucket = &vm_page_buckets[vm_page_hash(mem->object, mem->offset)];
	mutex_lock(&bucket->lock);
	if ((this = bucket->pages) == mem) {
		/* optimize for common case */

		bucket->pages = mem->next;
	} else {
		register vm_page_t	*prev;

		for (prev = &this->next;
		     (this = *prev) != mem;
		     prev = &this->next)
			continue;
		*prev = this->next;
	}
#if     MACH_PAGE_HASH_STATS
	bucket->cur_count--;
#endif /* MACH_PAGE_HASH_STATS */
	mutex_unlock(&bucket->lock);

	/*
	 *	Now remove from the object's list of backed pages.
	 */

	queue_remove(&mem->object->memq, mem, vm_page_t, listq);

	/*
	 *	And show that the object has one fewer resident
	 *	page.
	 */

	mem->object->resident_page_count--;

	mem->tabled = FALSE;
	mem->object = VM_OBJECT_NULL;
	mem->offset = 0;
}

/*
 *	vm_page_lookup:
 *
 *	Returns the page associated with the object/offset
 *	pair specified; if none is found, VM_PAGE_NULL is returned.
 *
 *	The object must be locked.  No side effects.
 */

vm_page_t
vm_page_lookup(
	register vm_object_t	object,
	register vm_offset_t	offset)
{
	register vm_page_t	mem;
	register vm_page_bucket_t *bucket;

	/*
	 *	Search the hash table for this object/offset pair
	 */

	bucket = &vm_page_buckets[vm_page_hash(object, offset)];

	mutex_lock(&bucket->lock);
	for (mem = bucket->pages; mem != VM_PAGE_NULL; mem = mem->next) {
		VM_PAGE_CHECK(mem);
		if ((mem->object == object) && (mem->offset == offset))
			break;
	}
	mutex_unlock(&bucket->lock);
	return(mem);
}

/*
 *	vm_page_rename:
 *
 *	Move the given memory entry from its
 *	current object to the specified target object/offset.
 *
 *	The object must be locked.
 */
void
vm_page_rename(
	register vm_page_t	mem,
	register vm_object_t	new_object,
	vm_offset_t		new_offset)
{
	assert(mem->object != new_object);
	/*
	 *	Changes to mem->object require the page lock because
	 *	the pageout daemon uses that lock to get the object.
	 */

        XPR(XPR_VM_PAGE,
                "vm_page_rename, new object 0x%X, offset 0x%X page 0x%X\n",
                (integer_t)new_object, (integer_t)new_offset, 
		(integer_t)mem, 0,0);

	vm_page_lock_queues();
    	vm_page_remove(mem);
	vm_page_insert(mem, new_object, new_offset);
	vm_page_unlock_queues();
}

/*
 *	vm_page_init:
 *
 *	Initialize the fields in a new page.
 *	This takes a structure with random values and initializes it
 *	so that it can be given to vm_page_release or vm_page_insert.
 */
void
vm_page_init(
	vm_page_t	mem,
	vm_offset_t	phys_addr)
{
	*mem = vm_page_template;
	mem->phys_addr = phys_addr;
}

/*
 *	vm_page_grab_fictitious:
 *
 *	Remove a fictitious page from the free list.
 *	Returns VM_PAGE_NULL if there are no free pages.
 */
/*
 * ── #385 layer four: the poison, and why it now has its own switch (#482) ──
 *
 * The hunt for #385 left two layers behind, and they cost very different
 * things.  The canary is a pvh list-head read on each free -- "is anything
 * still mapping the page somebody is releasing" -- and it is the one that
 * actually caught the bug, with the freeing call chain on the stack.  Layer
 * four is forensic: vm_page_release() writes 0xF5EEF5EE over the whole page,
 * and vm_page_grab()/grab_any() read all 1024 words back, so that a word which
 * changed while the page sat free fingerprints whoever wrote it.
 *
 * 🔥 #482 measured what that costs, and it is not an assertion's worth.  In a
 * copy-on-write fault at one processor the read side alone was 8,910 cycles of
 * a 20,400-cycle fault -- 44% -- against 240 for the allocation it is bolted
 * to, and nearly three times the page copy the fault exists to perform.  The
 * write side is the same page again on every free.  Two whole-page traversals
 * and two kmap/kunmap pairs per page recycle.
 *
 * ⚠️ Being under MACH_ASSERT was not enough, and that is the actual mistake
 * rather than the cost.  MACH_ASSERT is on in Release on both targets, and
 * everything else under it is a comparison -- so an expensive forensic layer
 * filed beside cheap invariant checks is paid by everyone who never asked for
 * it, and every performance number this port has taken has had it in.
 *
 * So: its own switch, off, with the canary left where it is.
 *
 *	cmake -DUROS_VM_PAGE_POISON=ON
 *
 * Worth turning on the day a page is suspected of being written while free --
 * which is what it is for -- and not before.
 */
#ifndef	VM_PAGE_POISON
#define	VM_PAGE_POISON	0
#endif

int	c_vm_page_grab_fictitious = 0;
int	c_vm_page_release_fictitious = 0;
int	c_vm_page_more_fictitious = 0;

vm_page_t
vm_page_grab_fictitious(void)
{
	register vm_page_t m;

	m = (vm_page_t)zget(vm_page_zone);
	if (m) {
		m->free = FALSE;
		/*
		 * 🔥 Unconditional (#485).  This was inside
		 * `#if MACH_ASSERT || ZONE_DEBUG\', and `fictitious\' is read
		 * from 113 places that are not -- vm_fault.c among them.  With
		 * both switches off a fictitious page came back with
		 * fictitious == FALSE, which is not a check going missing, it
		 * is the wrong answer.
		 *
		 * ⚠️ Not redundant with vm_page_more_fictitious(), which does
		 * set both on every element on the way INTO the zone.  An
		 * element that has been through zfree/zget has had its first
		 * word used as the zone's free-list link, and vm_page_init is
		 * what puts that back.
		 *
		 * The cost is one vm_page_init per fictitious page, which is
		 * correctness rather than a check, and is why it is not behind
		 * a switch of any kind now.
		 */
		vm_page_init(m, vm_page_fictitious_addr);
		m->fictitious = TRUE;
	}

	c_vm_page_grab_fictitious++;
	return m;
}

/*
 *	vm_page_release_fictitious:
 *
 *	Release a fictitious page to the free list.
 */

void
vm_page_release_fictitious(
	register vm_page_t m)
{
	assert(!m->free);
	assert(m->busy);
	assert(m->fictitious);
	assert(m->phys_addr == vm_page_fictitious_addr);

	c_vm_page_release_fictitious++;

	if (m->free)
		panic("vm_page_release_fictitious");
	m->free = TRUE;
	zfree(vm_page_zone, (vm_offset_t)m);
}

/*
 *	vm_page_more_fictitious:
 *
 *	Add more fictitious pages to the free list.
 *	Allowed to block. This routine is way intimate
 *	with the zones code, for several reasons:
 *	1. the zone needs to be collectable in order to prevent
 *	   growth without bound. These structures are used by
 *	   the device pager (by the hundreds and thousands), as
 *	   private pages for pageout, and as blocking pages for
 *	   pagein. Temporary bursts in demand should not result in
 *	   permanent allocation of a resource.
 *	2. To smooth allocation humps, we allocate single pages
 *	   with kernel_memory_allocate(), and cram them into the
 *	   zone. This also allows us to initialize the vm_page_t's
 *	   on the way into the zone, so that zget() always returns
 *	   an initialized structure. The zone free element pointer
 *	   and the free page pointer are both the first item in the
 *	   vm_page_t.
 *	3. By having the pages in the zone pre-initialized, we need
 *	   not keep 2 levels of lists. The garbage collector simply
 *	   scans our list, and reduces physical memory usage as it
 *	   sees fit.
 */

void vm_page_more_fictitious(void)
{
	extern vm_map_t zone_map;
	register vm_page_t m;
	vm_offset_t addr;
	kern_return_t retval;
	int i;

	c_vm_page_more_fictitious++;

	/*
	 * Allocate a single page from the zone_map. Do not wait if no physical
	 * pages are immediately available, and do not zero the space. We need
	 * our own blocking lock here to prevent having multiple,
	 * simultaneous requests from piling up on the zone_map lock. Exactly
	 * one (of our) threads should be potentially waiting on the map lock.
	 * If winner is not vm-privileged, then the page allocation will fail,
	 * and it will temporarily block here in the vm_page_wait().
	 */
	mutex_lock(&vm_page_alloc_lock);
	/*
	 * If another thread allocated space, just bail out now.
	 */
	if (zone_free_count(vm_page_zone) > 5) {
		/*
		 * The number "5" is a small number that is larger than the
		 * number of fictitious pages that any single caller will
		 * attempt to allocate. Otherwise, a thread will attempt to
		 * acquire a fictitious page (vm_page_grab_fictitious), fail,
		 * release all of the resources and locks already acquired,
		 * and then call this routine. This routine finds the pages
		 * that the caller released, so fails to allocate new space.
		 * The process repeats infinitely. The largest known number
		 * of fictitious pages required in this manner is 2. 5 is
		 * simply a somewhat larger number.
		 */
		mutex_unlock(&vm_page_alloc_lock);
		return;
	}

	if ((retval = kernel_memory_allocate(zone_map,
			&addr, PAGE_SIZE, VM_PROT_ALL,
			KMA_KOBJECT|KMA_NOPAGEWAIT)) != KERN_SUCCESS) { 
		/*
		 * No page was available. Tell the pageout daemon, drop the
		 * lock to give another thread a chance at it, and
		 * wait for the pageout daemon to make progress.
		 */
		mutex_unlock(&vm_page_alloc_lock);
		vm_page_wait();
		return;
	}
	/*
	 * Initialize as many vm_page_t's as will fit on this page. This
	 * depends on the zone code disturbing ONLY the first item of
	 * each zone element.
	 */
	m = (vm_page_t)addr;
	for (i = PAGE_SIZE/sizeof(struct vm_page); i > 0; i--) {
		vm_page_init(m, vm_page_fictitious_addr);
		m->fictitious = TRUE;
		m++;
	}
	zcram(vm_page_zone, addr, PAGE_SIZE);
	mutex_unlock(&vm_page_alloc_lock);
}

/*
 *	vm_page_make_real:
 *
 *	Put a real page in the place that a fictitious one keeps in its object.
 *	Returns the real page, busy; the fictitious one is freed, and whoever
 *	waits for it is woken, and looks again.  With no memory it returns
 *	VM_PAGE_NULL, and the fictitious page is where it was.
 *
 *	The object must be locked.
 *
 *	#821: a page's structure stands for the same page for good.  This was
 *	vm_page_convert(), which had the two structures change places instead:
 *	the fictitious one took the real one's address, and the real one went to
 *	the zone.  A boot does it some thousands of times, and after them the
 *	structures of two pages that lie side by side could be anywhere.
 */
vm_page_t
vm_page_make_real(
	vm_page_t	m)
{
	vm_object_t	object = m->object;
	vm_offset_t	offset = m->offset;
	vm_page_t	real_m;

	assert(m->busy && m->tabled);
	assert(m->fictitious);
	assert(!m->dirty);

	real_m = vm_page_grab();
	if (real_m == VM_PAGE_NULL)
		return VM_PAGE_NULL;

	VM_PAGE_FREE(m);
	assert(real_m->busy);
	vm_page_insert(real_m, object, offset);
	return real_m;
}

/*
 *	vm_pool_low():
 *
 *	Return true if it is not likely that a non-vm_privileged thread
 *	can get memory without blocking.  Advisory only, since the
 *	situation may change under us.
 */
int
vm_pool_low(void)
{
	/* No locking, at worst we will fib. */
	return( vm_page_free_count < vm_page_free_reserved );
}

/*
 *	vm_page_grab:
 *
 *	Remove a page from the free list.
 *	Returns VM_PAGE_NULL if the free list is too small.
 */

unsigned long	vm_page_grab_count = 0;	/* measure demand */

/*
 *	A page on the free list, and off it: the list, the page's bit and the
 *	count together.  Under vm_page_queue_free_lock.
 */
static __inline__ void
vm_page_free_list_enter(
	vm_page_t	mem)
{
	unsigned int	i = mem - vm_page_array;

	/* its bit would be anywhere */
	if (mem < vm_page_array || mem >= vm_page_array + vm_page_array_count)
		panic("vm_page_release: page 0x%lx is freed by a structure "
		      "that is not its own, %p (#821)",
		      (unsigned long) mem->phys_addr, mem);

	queue_enter_first(&vm_page_queue_free, mem, vm_page_t, pageq);
	free_map_set(vm_page_free_map, i);
	vm_page_free_count_lowmem++;
}

static __inline__ void
vm_page_free_list_remove(
	vm_page_t	mem)
{
	queue_remove(&vm_page_queue_free, mem, vm_page_t, pageq);
	free_map_clear(vm_page_free_map, mem - vm_page_array);
	vm_page_free_count_lowmem--;
}

vm_page_t
vm_page_grab(void)
{
	register vm_page_t	mem;

	mutex_lock(&vm_page_queue_free_lock);
	vm_page_grab_count++;

	/*
	 *	Optionally produce warnings if the wire or gobble
	 *	counts exceed some threshold.
	 */
	if (vm_page_wire_count_warning > 0
	    && vm_page_wire_count >= vm_page_wire_count_warning) {
		printf("mk: vm_page_grab(): high wired page count of %d\n",
			vm_page_wire_count);
		assert(vm_page_wire_count < vm_page_wire_count_warning);
	}
	if (vm_page_gobble_count_warning > 0
	    && vm_page_gobble_count >= vm_page_gobble_count_warning) {
		printf("mk: vm_page_grab(): high gobbled page count of %d\n",
			vm_page_gobble_count);
		assert(vm_page_gobble_count < vm_page_gobble_count_warning);
	}

	/*
	 *	Only let privileged threads (involved in pageout)
	 *	dip into the reserved pool.
	 */

	if ((vm_page_free_count < vm_page_free_reserved) &&
	    !current_thread()->vm_privilege) {
		mutex_unlock(&vm_page_queue_free_lock);
		return VM_PAGE_NULL;
	}

	while (queue_empty(&vm_page_queue_free)) {
		mutex_unlock(&vm_page_queue_free_lock);
		VM_PAGE_WAIT();
		mutex_lock(&vm_page_queue_free_lock);
	}

	if (--vm_page_free_count < vm_page_free_count_minimum)
		vm_page_free_count_minimum = vm_page_free_count;
	mem = (vm_page_t) queue_first(&vm_page_queue_free);
	vm_page_free_list_remove(mem);
	mem->free = FALSE;
	if (mem->highmem)
		panic("vm_page_grab: highmem page 0x%lx on lowmem list!",
		      (unsigned long) mem->phys_addr);
	mutex_unlock(&vm_page_queue_free_lock);
	FP_MARK(FP_GRAB);		/* #482: allocating ends here */

#if	MACH_ASSERT && VM_PAGE_POISON
	/*
	 * #385 hunt, layer 4: verify the free-list poison (see
	 * vm_page_release).  A changed word means somebody wrote the
	 * page while it was free — dump what they wrote: it
	 * fingerprints the writer.  Only pages that went through the
	 * poisoning release (boot-time pages never did).
	 */
	if (mem->poisoned) {
		extern vm_offset_t kmap(vm_offset_t);
		extern void kunmap(vm_offset_t);
		unsigned int *w = (unsigned int *)kmap(mem->phys_addr);
		int i;
		mem->poisoned = FALSE;
		for (i = 0; i < PAGE_SIZE / 4; i++) {
			if (w[i] != 0xF5EEF5EE) {
				printf("#385: free page 0x%lx dirtied at +0x%x:"
				       " %08x %08x %08x %08x %08x %08x %08x %08x\n",
				       (unsigned long) mem->phys_addr, i * 4,
				       w[i], w[i+1], w[i+2], w[i+3],
				       w[i+4], w[i+5], w[i+6], w[i+7]);
				panic("vm_page_grab: page 0x%lx written while "
				      "free (#385 layer 4)",
				      (unsigned long) mem->phys_addr);
			}
		}
		kunmap(mem->phys_addr);
	}
#endif	/* MACH_ASSERT */
	/*
	 * #482.  Outside the #if, so the slice exists in both builds and reads
	 * zero in the one that does not scan -- a phase that vanishes with its
	 * cost leaves a table that cannot be compared against the other build.
	 */
	FP_MARK(FP_POISON);

	/*
	 *	Decide if we should poke the pageout daemon.
	 *	We do this if the free count is less than the low
	 *	water mark, or if the free count is less than the high
	 *	water mark (but above the low water mark) and the inactive
	 *	count is less than its target.
	 *
	 *	We don't have the counts locked ... if they change a little,
	 *	it doesn't really matter.
	 */

	if ((vm_page_free_count < vm_page_free_min) ||
	    ((vm_page_free_count < vm_page_free_target) &&
	     (vm_page_inactive_count < vm_page_inactive_target)))
		thread_wakeup((event_t) &vm_page_free_wanted);

	return mem;
}

/*
 *	vm_page_grab_any:
 *
 *	Remove a page from the free lists, preferring highmem pages
 *	to leave lowmem available for kernel allocations.
 *	Returns VM_PAGE_NULL if the free list is too small.
 *
 *	Used by the fault handler for user-space page faults where
 *	highmem pages are perfectly usable (mapped into user pmap).
 */
vm_page_t
vm_page_grab_any(void)
{
	register vm_page_t	mem;

	mutex_lock(&vm_page_queue_free_lock);

	if ((vm_page_free_count < vm_page_free_reserved) &&
	    !current_thread()->vm_privilege) {
		mutex_unlock(&vm_page_queue_free_lock);
		return VM_PAGE_NULL;
	}

	while (queue_empty(&vm_page_queue_free) &&
	       vm_page_queue_free_highmem == VM_PAGE_NULL) {
		mutex_unlock(&vm_page_queue_free_lock);
		VM_PAGE_WAIT();
		mutex_lock(&vm_page_queue_free_lock);
	}

	if (--vm_page_free_count < vm_page_free_count_minimum)
		vm_page_free_count_minimum = vm_page_free_count;

	/* Prefer highmem to preserve lowmem for kernel */
	if (vm_page_queue_free_highmem != VM_PAGE_NULL) {
		mem = vm_page_queue_free_highmem;
		vm_page_queue_free_highmem = (vm_page_t) mem->pageq.next;
	} else {
		mem = (vm_page_t) queue_first(&vm_page_queue_free);
		vm_page_free_list_remove(mem);
	}
	mem->free = FALSE;
	mutex_unlock(&vm_page_queue_free_lock);

#if	MACH_ASSERT && VM_PAGE_POISON
	/* #385 hunt, layer 4: same poison check as vm_page_grab() —
	 * this is the grab user-space faults come through. */
	if (mem->poisoned) {
		extern vm_offset_t kmap(vm_offset_t);
		extern void kunmap(vm_offset_t);
		unsigned int *w = (unsigned int *)kmap(mem->phys_addr);
		int i;
		mem->poisoned = FALSE;
		for (i = 0; i < PAGE_SIZE / 4; i++) {
			if (w[i] != 0xF5EEF5EE) {
				printf("#385: free page 0x%lx dirtied at +0x%x:"
				       " %08x %08x %08x %08x %08x %08x %08x %08x\n",
				       (unsigned long) mem->phys_addr, i * 4,
				       w[i], w[i+1], w[i+2], w[i+3],
				       w[i+4], w[i+5], w[i+6], w[i+7]);
				panic("vm_page_grab_any: page 0x%lx written "
				      "while free (#385 layer 4)",
				      (unsigned long) mem->phys_addr);
			}
		}
		kunmap(mem->phys_addr);
	}
#endif	/* MACH_ASSERT */

	if ((vm_page_free_count < vm_page_free_min) ||
	    ((vm_page_free_count < vm_page_free_target) &&
	     (vm_page_inactive_count < vm_page_inactive_target)))
		thread_wakeup((event_t) &vm_page_free_wanted);

	return mem;
}

/*
 *	vm_page_release:
 *
 *	Return a page to the free list.
 */

void
vm_page_release(
	register vm_page_t	mem)
{
#if	MACH_ASSERT
	extern boolean_t pmap_page_still_mapped(vm_offset_t phys);
#endif	/* MACH_ASSERT */

	assert(!mem->private && !mem->fictitious);

#if	MACH_ASSERT
	/*
	 * #385 canary: this is the single gate through which every page
	 * enters a free list.  A page arriving here while some pmap still
	 * maps it means somebody is freeing memory that is still in use --
	 * double deallocate, refcount race, a skipped pmap_page_protect --
	 * and it is caught with the freeing call chain still on the stack,
	 * which is how #385 was found.
	 *
	 * Cost: one pvh-locked list-head read per page free, on every page
	 * free in the kernel.
	 *
	 * ⚠️ OPEN (#485): what this catches is a page somebody can still write
	 * through after it has been handed to someone else, which is the same
	 * category as the free-list range check in REMOVE_FROM_ZONE -- and
	 * that one is outside MACH_ASSERT now.  This one is not, because its
	 * cost is a lock rather than a comparison and has never been measured.
	 * The measurement decides it.
	 */
	if (pmap_page_still_mapped(mem->phys_addr)) {
		/*
		 * ⚠️ Reported BEFORE the panic, because a panic message is one
		 * line and this is a list (#531).  Naming the page was never
		 * enough: what has to be known is which pmap still has it and
		 * at what address, and the pv list the check just walked holds
		 * both.
		 */
		extern void pmap_page_report_mappings(vm_offset_t phys);

		/*
		 * 🔑 WHICH PAGE, AND WHO IS FREEING IT (#531, done-when 1 and 2).
		 *
		 * The issue asks for the page to be identified -- kernel or
		 * user, and of which object -- and for the RELEASER to be named
		 * beside the holder.  The holder comes from the pv list below.
		 * The releaser is this thread, and the object is on the page
		 * record that is already in hand, so both cost a print.
		 *
		 * ⚠️ object may be VM_OBJECT_NULL here and that is not an error:
		 * a page removed from its object and then freed is the ordinary
		 * shape of a teardown.  Printed as NULL rather than skipped,
		 * because "no object" is itself an answer to "which object".
		 */
		printf("vm_page_release: page 0x%lx is about to be freed and "
		       "somebody still maps it (#385/#531)\n"
		       "  the page belongs to object %p at offset 0x%lx, "
		       "wired %d, released by thread %p of task %p%s\n",
		       (unsigned long) mem->phys_addr,
		       mem->object, (unsigned long) mem->offset,
		       (int) mem->wire_count,
		       current_thread(),
		       (void *) current_thread()->task,
		       /*
			* ⚠️ Said here rather than left to the reader.  The
			* releaser being the kernel's own teardown thread and
			* the holder being a user pmap is the whole reading of
			* this crash report, and without this the only way to tell
			* was to match the task address against a census from
			* ANOTHER boot -- an inference across two runs, which
			* is how a plausible wrong answer gets written down.
			*/
		       current_thread()->task == kernel_task ?
			   " (the KERNEL's)" : "");
		pmap_page_report_mappings(mem->phys_addr);
		panic("vm_page_release: page 0x%lx still mapped (#385)",
		      (unsigned long) mem->phys_addr);
	}

#if	VM_PAGE_POISON
	/*
	 * #385 hunt, layer 4: poison the page on its way into the free
	 * list.  vm_page_grab()/grab_any() verify the poison on the way
	 * out: any word that changed while the page sat in the free list
	 * was written through a stale translation or by in-flight DMA —
	 * and the overwritten content fingerprints the writer.  kmap
	 * reaches highmem too (user pages come from there first:
	 * grab_any prefers highmem).
	 */
	{
		extern vm_offset_t kmap(vm_offset_t);
		extern void kunmap(vm_offset_t);
		unsigned int *w = (unsigned int *)kmap(mem->phys_addr);
		int i;
		for (i = 0; i < PAGE_SIZE / 4; i++)
			w[i] = 0xF5EEF5EE;
		kunmap(mem->phys_addr);
		mem->poisoned = TRUE;
	}
#endif	/* VM_PAGE_POISON */
#endif	/* MACH_ASSERT */

	mutex_lock(&vm_page_queue_free_lock);
	if (mem->free)
		panic("vm_page_release");
	mem->free = TRUE;
	/*
	 * #344: route by the physical address, not the cached highmem flag.
	 * On large-RAM machines (omen 16 GB, reproduced under QEMU -m 6G) some
	 * pages above LOWMEM_LIMIT reached the free lists with highmem=FALSE
	 * (the pmap_startup labeling does not cover every page that ends up
	 * freed here).  Such a page on the lowmem list gets handed to
	 * vm_page_grab() as a page table -- which pmap_pte()/ptetokv() can only
	 * reach through the <512 MB direct-map window (phys+VM_MIN_KERNEL_ADDRESS
	 * overflows past 4 GB otherwise) -> #344 KLOWFAULT.  phys_addr is always
	 * correct, so derive the flag from it here: this is the single gate
	 * through which every page enters a free list, so it can never be wrong
	 * downstream.
	 */
	mem->highmem = !pa_is_lowmem(mem->phys_addr);
	if (mem->highmem) {
		mem->pageq.next = (queue_entry_t) vm_page_queue_free_highmem;
		vm_page_queue_free_highmem = mem;
	} else
		vm_page_free_list_enter(mem);
	vm_page_free_count++;

	/*
	 *	Check if we should wake up someone waiting for page.
	 *	But don't bother waking them unless they can allocate.
	 *
	 *	We wakeup only one thread, to prevent starvation.
	 *	Because the scheduling system handles wait queues FIFO,
	 *	if we wakeup all waiting threads, one greedy thread
	 *	can starve multiple niceguy threads.  When the threads
	 *	all wakeup, the greedy threads runs first, grabs the page,
	 *	and waits for another page.  It will be the first to run
	 *	when the next page is freed.
	 *
	 *	However, there is a slight danger here.
	 *	The thread we wake might not use the free page.
	 *	Then the other threads could wait indefinitely
	 *	while the page goes unused.  To forestall this,
	 *	the pageout daemon will keep making free pages
	 *	as long as vm_page_free_wanted is non-zero.
	 */

	if ((vm_page_free_wanted > 0) &&
	    (vm_page_free_count >= vm_page_free_reserved)) {
		vm_page_free_wanted--;
		thread_wakeup_one((event_t) &vm_page_free_count);
	}

	mutex_unlock(&vm_page_queue_free_lock);
}

/*
 *	vm_page_wait:
 *
 *	Wait for a page to become available.
 *	If there are plenty of free pages, then we don't sleep.
 */

void
vm_page_wait( void )
{
	/*
	 *	We can't use vm_page_free_reserved to make this
	 *	determination.  Consider: some thread might
	 *	need to allocate two pages.  The first allocation
	 *	succeeds, the second fails.  After the first page is freed,
	 *	a call to vm_page_wait must really block.
	 */

	mutex_lock(&vm_page_queue_free_lock);
	if (vm_page_free_count < vm_page_free_target) {
		if (vm_page_free_wanted++ == 0)
			thread_wakeup((event_t)&vm_page_free_wanted);
		if (current_thread()->vm_privilege) {
			extern void assert_wait_first(event_t event,
						      boolean_t interruptible);
			/*
			 * a VM privileged thread blocking for a free page
			 * really needs to get a page soon: the other waiters
			 * can wait a little longer.
			 */
			assert_wait_first((event_t)&vm_page_free_count, FALSE);
		} else {
			assert_wait((event_t)&vm_page_free_count, FALSE);
		}
		mutex_unlock(&vm_page_queue_free_lock);
		counter(c_vm_page_wait_block++);
		thread_block();
	} else
		mutex_unlock(&vm_page_queue_free_lock);
}

/*
 *	vm_page_alloc:
 *
 *	Allocate and return a memory cell associated
 *	with this VM object/offset pair.
 *
 *	Object must be locked.
 */

vm_page_t
vm_page_alloc(
	vm_object_t	object,
	vm_offset_t	offset)
{
	register vm_page_t	mem;

	/*
	 * #482.  Two marks, because this is two operations: taking a page off
	 * the free list, and putting it into an object and into the global page
	 * hash.  Together they were 46% of a copy-on-write fault -- by a wide
	 * margin the largest phase, larger than the copy and larger than the
	 * shootdown -- and "vm_page_alloc" names the function rather than the
	 * work, which is what an optimisation would have to touch.
	 *
	 * ⚠️ Charged to whatever sample is open, so a call from anywhere else
	 * during an armed fault would land in these buckets.  The fast
	 * copy-on-write path calls this exactly once, between two marks of its
	 * own, and nothing else in that stretch allocates.
	 */
	mem = vm_page_grab();
	if (mem == VM_PAGE_NULL)
		return VM_PAGE_NULL;

	vm_page_insert(mem, object, offset);
	FP_MARK(FP_INSERT);

	return(mem);
}

counter(unsigned int c_laundry_pages_freed = 0;)

int vm_pagein_cluster_unused = 0;
boolean_t	vm_page_free_verify = FALSE;
/*
 *	vm_page_free:
 *
 *	Returns the given page to the free list,
 *	disassociating it with any VM object.
 *
 *	Object and page queues must be locked prior to entry.
 */
void
vm_page_free(
	register vm_page_t	mem)
{
	vm_object_t	object = mem->object;

	assert(!mem->free);
	assert(!mem->cleaning);
	assert(!mem->pageout);
	assert(!vm_page_free_verify || pmap_verify_free(mem->phys_addr));

	if (mem->tabled)
		vm_page_remove(mem);	/* clears tabled, object, offset */
	VM_PAGE_QUEUES_REMOVE(mem);	/* clears active or inactive */

	if (mem->clustered) {
		mem->clustered = FALSE;
		vm_pagein_cluster_unused++;
	}

	if (mem->wire_count) {
		if (!mem->private && !mem->fictitious)
			vm_page_wire_count--;
		mem->wire_count = 0;
		assert(!mem->gobbled);
	} else if (mem->gobbled) {
		if (!mem->private && !mem->fictitious)
			vm_page_wire_count--;
		vm_page_gobble_count--;
	}
	mem->gobbled = FALSE;

	if (mem->laundry) {
		extern int vm_page_laundry_min;
		vm_page_laundry_count--;
		mem->laundry = FALSE;	/* laundry is now clear */
		counter(++c_laundry_pages_freed);
		if (vm_page_laundry_count < vm_page_laundry_min) {
			vm_page_laundry_min = 0;
			thread_wakeup((event_t) &vm_page_laundry_count);
		}
	}

	mem->discard_request = FALSE;

	PAGE_WAKEUP(mem);	/* clears wanted */

	if (mem->absent)
		vm_object_absent_release(object);

	assert(mem->prep_pin_count == 0);

		/* Some of these may be unnecessary */
	mem->page_lock = 0;
	mem->unlock_request = 0;
	mem->busy = TRUE;
	mem->absent = FALSE;
	mem->error = FALSE;
	mem->dirty = FALSE;
	mem->precious = FALSE;
	mem->reference = FALSE;

	mem->page_error = KERN_SUCCESS;

	if (mem->private) {
		mem->private = FALSE;
		mem->fictitious = TRUE;
		mem->phys_addr = vm_page_fictitious_addr;
	}
	if (mem->fictitious) {
		vm_page_release_fictitious(mem);
	} else {
		vm_page_init(mem, mem->phys_addr);
		vm_page_release(mem);
	}
}

/*
 *	vm_page_wire:
 *
 *	Mark this page as wired down by yet
 *	another map, removing it from paging queues
 *	as necessary.
 *
 *	The page's object and the page queues must be locked.
 */
void
vm_page_wire(
	register vm_page_t	mem)
{
	VM_PAGE_CHECK(mem);

	if (mem->wire_count == 0) {
		VM_PAGE_QUEUES_REMOVE(mem);
		if (!mem->private && !mem->fictitious && !mem->gobbled)
			vm_page_wire_count++;
		if (mem->gobbled)
			vm_page_gobble_count--;
		mem->gobbled = FALSE;
	}
	assert(!mem->gobbled);
	mem->wire_count++;
}

/*
 *      vm_page_gobble:
 *
 *      Mark this page as consumed by the vm/ipc/xmm subsystems.
 *
 *      Called only for freshly vm_page_grab()ed pages - w/ nothing locked.
 */
void
vm_page_gobble(
        register vm_page_t      mem)
{
        vm_page_lock_queues();
        VM_PAGE_CHECK(mem);

	assert(!mem->gobbled);
	assert(mem->wire_count == 0);

        if (!mem->gobbled && mem->wire_count == 0) {
                if (!mem->private && !mem->fictitious)
                        vm_page_wire_count++;
        }
	vm_page_gobble_count++;
        mem->gobbled = TRUE;
        vm_page_unlock_queues();
}

/*
 *	vm_page_unwire:
 *
 *	Release one wiring of this page, potentially
 *	enabling it to be paged again.
 *
 *	The page's object and the page queues must be locked.
 */
void
vm_page_unwire(
	register vm_page_t	mem)
{
	VM_PAGE_CHECK(mem);
	assert(mem->wire_count > 0);

	if (--mem->wire_count == 0) {
		assert(!mem->private && !mem->fictitious);
		vm_page_wire_count--;
		queue_enter(&vm_page_queue_active, mem, vm_page_t, pageq);
		vm_page_active_count++;
		mem->active = TRUE;
		mem->reference = TRUE;
	}
}

/*
 *	vm_page_deactivate:
 *
 *	Returns the given page to the inactive list,
 *	indicating that no physical maps have access
 *	to this page.  [Used by the physical mapping system.]
 *
 *	The page queues must be locked.
 */
void
vm_page_deactivate(
	register vm_page_t	m)
{
	VM_PAGE_CHECK(m);

	/*
	 *	This page is no longer very interesting.  If it was
	 *	interesting (active or inactive/referenced), then we
	 *	clear the reference bit and (re)enter it in the
	 *	inactive queue.  Note wired pages should not have
	 *	their reference bit cleared.
	 */
	if (m->gobbled) {		/* can this happen? */
		assert(m->wire_count == 0);
		if (!m->private && !m->fictitious)
			vm_page_wire_count--;
		vm_page_gobble_count--;
		m->gobbled = FALSE;
	}
	if (m->private || (m->wire_count != 0))
		return;
	if (m->active || (m->inactive && m->reference)) {
		if (!m->fictitious && !m->absent)
			pmap_clear_reference(m->phys_addr);
		m->reference = FALSE;
		VM_PAGE_QUEUES_REMOVE(m);
	}
	if (m->wire_count == 0 && !m->inactive) {
		queue_enter(&vm_page_queue_inactive, m, vm_page_t, pageq);
		m->inactive = TRUE;
		if (!m->fictitious)
			vm_page_inactive_count++;
	}
}

/*
 *	vm_page_activate:
 *
 *	Put the specified page on the active list (if appropriate).
 *
 *	The page queues must be locked.
 */

void
vm_page_activate(
	register vm_page_t	m)
{
	VM_PAGE_CHECK(m);

	if (m->gobbled) {
		assert(m->wire_count == 0);
		if (!m->private && !m->fictitious)
			vm_page_wire_count--;
		vm_page_gobble_count--;
		m->gobbled = FALSE;
	}
	if (m->private)
		return;

	if (m->inactive) {
		queue_remove(&vm_page_queue_inactive, m, vm_page_t, pageq);
		if (!m->fictitious)
			vm_page_inactive_count--;
		m->inactive = FALSE;
	}
	if (m->wire_count == 0) {
		if (m->active)
			panic("vm_page_activate: already active");

		queue_enter(&vm_page_queue_active, m, vm_page_t, pageq);
		m->active = TRUE;
		m->reference = TRUE;
		if (!m->fictitious)
			vm_page_active_count++;
	}
}

/*
 *	vm_page_part_zero_fill:
 *
 *	Zero-fill a part of the page.
 */
void
vm_page_part_zero_fill(
	vm_page_t	m,
	vm_offset_t	m_pa,
	vm_size_t	len)
{
	VM_PAGE_CHECK(m);

	pmap_zero_part_page(m->phys_addr, m_pa, len);
}

/*
 *	vm_page_zero_fill:
 *
 *	Zero-fill the specified page.
 */
void
vm_page_zero_fill(
	vm_page_t	m)
{
        XPR(XPR_VM_PAGE,
                "vm_page_zero_fill, object 0x%X offset 0x%X page 0x%X\n",
                (integer_t)m->object, (integer_t)m->offset, (integer_t)m, 0,0);

	VM_PAGE_CHECK(m);

	pmap_zero_page(m->phys_addr);
}

/*
 *	vm_page_part_copy:
 *
 *	copy part of one page to another
 */

void
vm_page_part_copy(
	vm_page_t	src_m,
	vm_offset_t	src_pa,
	vm_page_t	dst_m,
	vm_offset_t	dst_pa,
	vm_size_t	len)
{
	VM_PAGE_CHECK(src_m);
	VM_PAGE_CHECK(dst_m);

	pmap_copy_part_page(src_m->phys_addr, src_pa,
			dst_m->phys_addr, dst_pa, len);
}

/*
 *	vm_page_copy:
 *
 *	Copy one page to another
 */

void
vm_page_copy(
	vm_page_t	src_m,
	vm_page_t	dest_m)
{
        XPR(XPR_VM_PAGE,
        "vm_page_copy, object 0x%X offset 0x%X to object 0x%X offset 0x%X\n",
        (integer_t)src_m->object, src_m->offset, 
	(integer_t)dest_m->object, dest_m->offset,
	0);

	VM_PAGE_CHECK(src_m);
	VM_PAGE_CHECK(dest_m);

	pmap_copy_page(src_m->phys_addr, dest_m->phys_addr);
}

/*
 * Increment prep_count on a page.
 * Must be called in thread context.  Page must not disappear: object
 * must be locked, and the page pinned before it is unlocked.  A page that is
 * prepped or pinned is in use, and the pageout daemon leaves it where it is.
 */
kern_return_t
vm_page_prep(
	register vm_page_t	m)
{
	kern_return_t retval = KERN_SUCCESS;
	int s;

	assert(m != VM_PAGE_NULL);
   	vm_page_lock_queues();
   	if (!m->busy && !m->error && !m->fictitious && !m->absent) {
   		if (m->prep_pin_count != 0) {
			s = splvm();
   			vm_page_pin_lock();
	   		m->prep_count++;
   			vm_page_pin_unlock();
			splx(s);
   		} else {
	   		m->prep_count++;
		}
		assert(m->prep_count != 0);	/* check for wraparound */
   	} else {
		retval = KERN_FAILURE;
	}
   	vm_page_unlock_queues();
	return retval;
}


/*
 * Pin a page (increment pin count).
 * Must have been previously prepped.
 *
 * MUST BE CALLED AT SPLVM.
 *
 * May be called from thread or interrupt context.
 */
kern_return_t
vm_page_pin(
	register vm_page_t	m)
{
	kern_return_t retval = KERN_SUCCESS;

	assert(m != VM_PAGE_NULL);
	vm_page_pin_lock();
	if (m->prep_count == 0) {
		retval = KERN_FAILURE;
	} else {
		assert(!m->fictitious);
		if (m->pin_count == 0)
			vm_page_pin_count++;
		m->pin_count++;
	}
	vm_page_pin_unlock();
	return retval;
}


/*
 * Unprep a page (decrement prep count).
 * Must have been previously prepped.
 * Called to decrement prep count after an attempt to pin failed.
 * Must be called from thread context.
 */
kern_return_t
vm_page_unprep(
	register vm_page_t	m)
{
	kern_return_t retval = KERN_SUCCESS;
	int s;

	assert(m != VM_PAGE_NULL);
	vm_page_lock_queues();
	s = splvm();
	vm_page_pin_lock();
	assert(m->prep_count != 0);
	if (m->prep_count == 0)
		retval = KERN_FAILURE;		/* shouldn't happen */
	else
		m->prep_count--;
	vm_page_pin_unlock();
	splx(s);
	vm_page_unlock_queues();
	return retval;
}


/*
 * Unpin a page: decrement pin AND prep counts.
 * Must have been previously prepped AND pinned.
 *
 * MUST BE CALLED AT SPLVM.
 *
 * May be called from thread or interrupt context.
 */
kern_return_t
vm_page_unpin(
	register vm_page_t	m)
{
	kern_return_t retval = KERN_SUCCESS;

	assert(m != VM_PAGE_NULL);
	vm_page_pin_lock();
	assert(m->prep_count != 0 && m->pin_count != 0);
	assert(m->prep_count >= m->pin_count);
	assert(!m->fictitious);
	if (m->prep_count != 0 && m->pin_count != 0) {
		m->prep_count--;
		m->pin_count--;
		if (m->pin_count == 0)
			vm_page_pin_count--;
	} else {
		retval = KERN_FAILURE;		/* shouldn't happen */
	}
	vm_page_pin_unlock();
	return retval;
}

/*
 *	Currently, this is a primitive allocator that searches
 *	the free pages for a region large enough to satisfy the
 *	user's request.
 *
 *	Additional levels of effort:
 *		+ steal clean active/inactive pages
 *		+ force pageouts of dirty pages
 */

#define	SET_NEXT_PAGE(m,n)	((m)->pageq.next = (struct queue_entry *) (n))

#if	MACH_ASSERT
int	vm_page_verify_contiguous(
		vm_page_t	pages,
		unsigned int	npages);
#endif	/* MACH_ASSERT */

cpm_counter(unsigned int	vpfc_failed = 0;)
cpm_counter(unsigned int	vpfc_satisfied = 0;)

/*
 *	The lowest run of free pages, side by side, that ends at or below
 *	max_pa: see vm/cpm.h.
 *
 *	A word of the map answers for FREE_MAP_BITS pages, however the free
 *	ones lie among them.  The structures are read for the limit, and where
 *	a run is long enough for a hole in the memory: two that follow each
 *	other are not side by side there.  Each request put the whole free list
 *	in the order of the addresses, with every fault in the system waiting
 *	(#821).
 */
unsigned int
vm_page_free_run(
	const unsigned long	*map,
	vm_page_t		pages,
	unsigned int		count,
	unsigned int		npages,
	vm_offset_t		max_pa)
{
	unsigned int	first, last, below = count;
	vm_offset_t	span = (vm_offset_t) (npages - 1) * PAGE_SIZE;

	/* #417: the pages that end past max_pa are the last of them. */
	if (max_pa < PAGE_SIZE - 1)
		return count;
	max_pa -= PAGE_SIZE - 1;
	if (pages[count - 1].phys_addr > max_pa)
		below = vm_page_count_below(pages, count, max_pa + 1);

	for (first = 0;;) {
		first = free_map_run(map, first, below, npages);
		if (first == below)
			return count;		/* none is left */
		last = first + npages - 1;
		if (pages[last].phys_addr - pages[first].phys_addr == span)
			return first;

		/* A hole in the memory: on from the page after the last one. */
		for (first = last; pages[first].phys_addr ==
				   pages[first - 1].phys_addr + PAGE_SIZE;
		     first--)
			continue;
	}
}

#if	MACH_ASSERT
/*
 *	Check that the list of pages is ordered by
 *	ascending physical address and has no holes.
 */
int
vm_page_verify_contiguous(
	vm_page_t	pages,
	unsigned int	npages)
{
	register vm_page_t	m;
	unsigned int		page_count;
	vm_offset_t		prev_addr;

	prev_addr = pages->phys_addr;
	page_count = 1;
	for (m = NEXT_PAGE(pages); m != VM_PAGE_NULL; m = NEXT_PAGE(m)) {
		if (m->phys_addr != prev_addr + page_size) {
			printf("m %p prev_addr 0x%lx, current addr 0x%lx\n",
			       m, (unsigned long) prev_addr,
			       (unsigned long) m->phys_addr);
			printf("pages %p page_count %d\n", pages, page_count);
			panic("vm_page_verify_contiguous:  not contiguous!");
		}
		prev_addr = m->phys_addr;
		++page_count;
	}
	if (page_count != npages) {
		printf("pages %p actual count 0x%x but requested 0x%x\n",
		       pages, page_count, npages);
		panic("vm_page_verify_contiguous:  count error");
	}
	return 1;
}
#endif	/* MACH_ASSERT */


/*
 *	Find a region large enough to contain at least npages
 *	of contiguous physical memory, every page of it at or
 *	below max_pa (#417).
 *
 *	Requirements:
 *		- Called while holding vm_page_queue_free_lock, and the
 *		page queues' lock for the counts.
 *		- Doesn't respect vm_page_free_reserved; caller
 *		must not ask for more pages than are legal to grab.
 *
 *	Returns a pointer to a list of gobbled pages or	VM_PAGE_NULL.
 *
 */
static vm_page_t
vm_page_find_contiguous(
	int		npages,
	vm_offset_t	max_pa)
{
	vm_page_t	m, list = VM_PAGE_NULL;
	unsigned int	first;
	int		i;

	if (npages < 1)
		return VM_PAGE_NULL;

	first = vm_page_free_run(vm_page_free_map, vm_page_array,
				 vm_page_array_count, npages, max_pa);
	if (first == vm_page_array_count) {
		cpm_counter(++vpfc_failed);
		return VM_PAGE_NULL;
	}

	/*
	 *	Chop these pages out of the free list, the last one
	 *	first: the list that is returned goes up.  Mark them
	 *	all as gobbled.
	 */
	for (i = npages - 1; i >= 0; i--) {
		m = &vm_page_array[first + i];
		if (!m->free)
			panic("vm_page_find_contiguous: page 0x%lx is not "
			      "free, and its bit says that it is (#821)",
			      (unsigned long) m->phys_addr);
		assert(!m->wanted);
		vm_page_free_list_remove(m);
		m->free = FALSE;
		m->poisoned = FALSE;	/* #385 hunt: skip check */
		m->gobbled = TRUE;
		SET_NEXT_PAGE(m, list);
		list = m;
	}
	vm_page_free_count -= npages;
	if (vm_page_free_count < vm_page_free_count_minimum)
		vm_page_free_count_minimum = vm_page_free_count;
	/*
	 *	A gobbled page counts as wired, as in vm_page_gobble():
	 *	who wires it, or frees it, takes it that it does.  These
	 *	were not counted, and each request that was given back
	 *	left the count of the wired pages too low by its own.
	 */
	vm_page_wire_count += npages;
	vm_page_gobble_count += npages;
	cpm_counter(++vpfc_satisfied);
	assert(vm_page_verify_contiguous(list, npages));
	return list;
}

#if	UROS_DEVELOPMENT
/*
 *	For cpm_test: see vm/cpm.h.
 */
void
vm_page_census(
	struct vm_page_census	*c)
{
	vm_page_t	m;
	unsigned int	i, run = 0;
	boolean_t	is_free, beside;
	uint64_t	start;

	bzero((char *) c, sizeof *c);
	mutex_lock(&vm_page_queue_free_lock);

	for (i = 0; i < vm_page_array_count; i++) {
		m = &vm_page_array[i];
		is_free = m->free && !m->highmem;
		beside = i > 0 && m->phys_addr == m[-1].phys_addr + PAGE_SIZE;
		if ((i > 0 && m->phys_addr <= m[-1].phys_addr) ||
		    (i % 64 == 0 && vm_page_at(m->phys_addr) != m) ||
		    (i > 0 && !beside && vm_page_at(m->phys_addr - 1) !=
					 VM_PAGE_NULL))
			c->astray++;
		if (is_free != free_map_is_set(vm_page_free_map, i))
			c->differ++;
		if (c->where == 0 && c->astray + c->differ != 0)
			c->where = m->phys_addr;
		if (free_map_is_set(vm_page_free_map, i))
			c->bits++;
		run = !is_free ? 0 : beside ? run + 1 : 1;
		if (run > c->longest)
			c->longest = run;
	}
	c->array = vm_page_array;
	c->pages = i;
	c->counted = vm_page_free_count_lowmem;

	start = urmach_tsc();
	queue_iterate(&vm_page_queue_free, m, vm_page_t, pageq)
		c->listed++;
	c->walk = urmach_tsc() - start;

	mutex_unlock(&vm_page_queue_free_lock);
}
#endif	/* UROS_DEVELOPMENT */

/*
 *	Allocate a list of contiguous, wired pages.
 */
kern_return_t
cpm_allocate(
	vm_size_t	size,
	vm_page_t	*list,
	boolean_t	wire)
{
	return cpm_allocate_below(size, list, wire, ~(vm_offset_t)0);
}

/*
 *	The same, every page at or below max_pa: memory for a device
 *	whose DMA reaches no higher (#417).  The lowest run there is.
 */
kern_return_t
cpm_allocate_below(
	vm_size_t	size,
	vm_page_t	*list,
	boolean_t	wire,
	vm_offset_t	max_pa)
{
	register vm_page_t	m;
	vm_page_t		pages;
	unsigned int		npages;
	vm_size_t		available;

	if (size % page_size != 0)
		return KERN_INVALID_ARGUMENT;

	vm_page_lock_queues();
	mutex_lock(&vm_page_queue_free_lock);

	/*
	 *	Should also take active and inactive pages
	 *	into account...  One day...
	 *
	 *	#821: counted in vm_size_t, and nothing when free is at or
	 *	below the reserve.  As an int the shortfall went negative,
	 *	and compared with a size it became a large unsigned that let
	 *	every request through.
	 */
	available = vm_page_free_count > vm_page_free_reserved
		    ? (vm_size_t)(vm_page_free_count - vm_page_free_reserved)
		      * page_size
		    : 0;

	/*
	 *	#821: both refusals give back the queue lock as well as the
	 *	free lock.  They gave back the free lock only, and after a
	 *	refused request every fault in the system waited.
	 */
	if (size > available) {
		mutex_unlock(&vm_page_queue_free_lock);
		vm_page_unlock_queues();
		return KERN_RESOURCE_SHORTAGE;
	}

	npages = size / page_size;

	/*
	 *	Obtain a list of free pages large enough
	 *	to satisfy the request; the region will be
	 *	physically contiguous.
	 */
	pages = vm_page_find_contiguous(npages, max_pa);
	if (pages == VM_PAGE_NULL) {
		mutex_unlock(&vm_page_queue_free_lock);
		vm_page_unlock_queues();
		return KERN_NO_SPACE;
	}

	mutex_unlock(&vm_page_queue_free_lock);

	/*
	 *	Walk the returned list, wiring the pages.
	 */
	if (wire == TRUE)
		for (m = pages; m != VM_PAGE_NULL; m = NEXT_PAGE(m)) {
			/*
			 *	Essentially inlined vm_page_wire.
			 */
			assert(!m->active);
			assert(!m->inactive);
			assert(!m->private);
			assert(!m->fictitious);
			assert(m->wire_count == 0);
			assert(m->gobbled);
			m->gobbled = FALSE;
			m->wire_count++;
			--vm_page_gobble_count;
		}
	vm_page_unlock_queues();

	/*
	 *	The CPM pages should now be available and
	 *	ordered by ascending physical address.
	 */
	assert(vm_page_verify_contiguous(pages, npages));

	*list = pages;
	return KERN_SUCCESS;
}


#include <mach_vm_debug.h>
#if	MACH_VM_DEBUG

#include <mach_debug/hash_info.h>
#include <vm/vm_debug.h>

/*
 *	Routine:	vm_page_info
 *	Purpose:
 *		Return information about the global VP table.
 *		Fills the buffer with as much information as possible
 *		and returns the desired size of the buffer.
 *	Conditions:
 *		Nothing locked.  The caller should provide
 *		possibly-pageable memory.
 */

unsigned int
vm_page_info(
	hash_info_bucket_t *info,
	unsigned int count)
{
	int i;

	if (vm_page_bucket_count < count)
		count = vm_page_bucket_count;

	for (i = 0; i < count; i++) {
		vm_page_bucket_t *bucket = &vm_page_buckets[i];
		unsigned int bucket_count = 0;
		vm_page_t m;

		mutex_lock(&bucket->lock);
		for (m = bucket->pages; m != VM_PAGE_NULL; m = m->next)
			bucket_count++;
		mutex_unlock(&bucket->lock);

		/* don't touch pageable memory while holding locks */
		info[i].hib_count = bucket_count;
	}

	return vm_page_bucket_count;
}
#endif	/* MACH_VM_DEBUG */

#include <mach_kdb.h>
#if	MACH_KDB

#include <ddb/db_output.h>
#include <vm/vm_print.h>
#define	printf	kdbprintf

/*
 *	Routine:	vm_page_print [exported]
 */
void
vm_page_print(
	vm_page_t	p)
{
	extern int indent;

	iprintf("page 0x%x\n", p);

	indent += 2;

	iprintf("object=0x%x", p->object);
	printf(", offset=0x%x", p->offset);
	printf(", wire_count=%d", p->wire_count);
	printf(", prep_count=%d", p->prep_count);
	printf(", pin_count=%d\n", p->pin_count);

	iprintf("%sinactive, %sactive, %sgobbled, %slaundry, %sfree, %sref, %sdiscard\n",
		(p->inactive ? "" : "!"),
		(p->active ? "" : "!"),
		(p->gobbled ? "" : "!"),
		(p->laundry ? "" : "!"),
		(p->free ? "" : "!"),
		(p->reference ? "" : "!"),
		(p->discard_request ? "" : "!"));
	iprintf("%sbusy, %swanted, %stabled, %sfictitious, %sprivate, %sprecious\n",
		(p->busy ? "" : "!"),
		(p->wanted ? "" : "!"),
		(p->tabled ? "" : "!"),
		(p->fictitious ? "" : "!"),
		(p->private ? "" : "!"),
		(p->precious ? "" : "!"));
	iprintf("%sabsent, %serror, %sdirty, %scleaning, %spageout, %sclustered\n",
		(p->absent ? "" : "!"),
		(p->error ? "" : "!"),
		(p->dirty ? "" : "!"),
		(p->cleaning ? "" : "!"),
		(p->pageout ? "" : "!"),
		(p->clustered ? "" : "!"));
	iprintf("%slock_supplied, %soverwriting, %srestart, %sunusual\n",
		(p->lock_supplied ? "" : "!"),
		(p->overwriting ? "" : "!"),
		(p->restart ? "" : "!"),
		(p->unusual ? "" : "!"));

	iprintf("phys_addr=0x%x", p->phys_addr);
	printf(", page_error=0x%x", p->page_error);
	printf(", page_lock=0x%x", p->page_lock);
	printf(", unlock_request=%d\n", p->unlock_request);

	indent -= 2;
}
#endif	/* MACH_KDB */
