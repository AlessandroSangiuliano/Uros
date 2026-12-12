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
 * Revision 2.4.2.1  92/01/09  18:44:17  jsb
 * 	From durriya@ri.osf.org: defined kernel_boot_info_t.
 * 	[92/01/08  15:01:53  jsb]
 * 
 * Revision 2.4  91/05/14  16:51:48  mrt
 * 	Correcting copyright
 * 
 * Revision 2.3  91/02/05  17:31:58  mrt
 * 	Changed to new Mach copyright
 * 	[91/02/01  17:17:13  mrt]
 * 
 * Revision 2.2  90/06/02  14:57:58  rpd
 * 	Added HOST_LOAD_INFO and related definitions.
 * 	[90/04/27            rpd]
 * 	Created for new host/processor technology.
 * 	[90/03/26  23:50:51  rpd]
 * 
 * 	Cleanup changes.
 * 	[89/08/02            dlb]
 * 	Add sched_info flavor to return minimum times for use by
 * 	external schedulers.
 * 	[89/06/08            dlb]
 * 	Added kernel_version type definitions.
 * 	[88/12/02            dlb]
 * 
 * Revision 2.4  89/10/15  02:05:31  rpd
 * 	Minor cleanups.
 * 
 * Revision 2.3  89/10/11  17:32:15  dlb
 * 	Include mach/machine/vm_types.h instead of mach/vm_param.h
 * 	[89/10/11            dlb]
 * 
 * Revision 2.2  89/10/11  14:36:55  dlb
 * 	Add sched_info flavor to return minimum times for use by
 * 	external schedulers.
 * 	[89/06/08            dlb]
 * 
 * 	Added kernel_version type definitions.
 * 	[88/12/02            dlb]
 * 
 * 30-Nov-88  David Black (dlb) at Carnegie-Mellon University
 *	Created.  2 flavors so far: basic info,  slot numbers.
 *
 */
/* CMU_ENDHIST */
/* 
 * Mach Operating System
 * Copyright (c) 1991,1990,1989,1988 Carnegie Mellon University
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
 *	File:	mach/host_info.h
 *
 *	Definitions for host_info call.
 */

#ifndef	_MACH_HOST_INFO_H_
#define	_MACH_HOST_INFO_H_

#include <mach/vm_statistics.h>
#include <mach/machine.h>
#include <mach/machine/vm_types.h>
#include <mach/time_value.h>

/*
 *	Generic information structure to allow for expansion.
 */
typedef integer_t	*host_info_t;		/* varying array of int. */

#define	HOST_INFO_MAX	(1024)		/* max array size */
typedef integer_t	host_info_data_t[HOST_INFO_MAX];

#define KERNEL_VERSION_MAX (512)
typedef char	kernel_version_t[KERNEL_VERSION_MAX];

#define KERNEL_BOOT_INFO_MAX (4096)
typedef char	kernel_boot_info_t[KERNEL_BOOT_INFO_MAX];

/* #200: max bytes per host_get_log RPC.  Must match the array bound
 * in mach/mach_klog.defs. */
#define KLOG_DATA_MAX	(4096)
typedef char	klog_data_t[KLOG_DATA_MAX];

#define	KERNEL_BOOTMAGIC_MAX	(8192)

/*
 *	Currently defined information.
 */
/* host_info() */
typedef	integer_t	host_flavor_t;
#define HOST_BASIC_INFO		1	/* basic info */
#define HOST_SCHED_INFO		3	/* scheduling info */
#define HOST_RESOURCE_SIZES	4	/* kernel struct sizes */
#define HOST_PRIORITY_INFO	5	/* priority information */
#define HOST_PAGING_INFO	6	/* VM/paging info */
#define HOST_IPC_CACHE_INFO	7	/* kmsg pool cache statistics */
#define HOST_RPC_HANDOFF_INFO	8	/* hand-offs on block, by task (#446) */
#define HOST_IDLE_WAKE_INFO	9	/* wakeups of idle processors (#738) */
#define HOST_TIME_INFO		10	/* what the kernel times by (#1024) */

struct host_basic_info {
	integer_t	max_cpus;	/* max number of cpus possible */
	integer_t	avail_cpus;	/* number of cpus now available */
	vm_size_t	memory_size;	/* size of memory in bytes */
	cpu_type_t	cpu_type;	/* cpu type */
	cpu_subtype_t	cpu_subtype;	/* cpu subtype */
};

typedef	struct host_basic_info	host_basic_info_data_t;
typedef struct host_basic_info	*host_basic_info_t;
#define HOST_BASIC_INFO_COUNT \
		(sizeof(host_basic_info_data_t)/sizeof(integer_t))

struct host_sched_info {
	integer_t	min_timeout;	/* minimum timeout in milliseconds */
	integer_t	min_quantum;	/* minimum quantum in milliseconds */
};

typedef	struct host_sched_info	host_sched_info_data_t;
typedef struct host_sched_info	*host_sched_info_t;
#define HOST_SCHED_INFO_COUNT \
		(sizeof(host_sched_info_data_t)/sizeof(integer_t))

struct kernel_resource_sizes {
	vm_size_t	task;
        vm_size_t	thread;
        vm_size_t	port;
        vm_size_t	memory_region;
        vm_size_t	memory_object;
};

typedef struct kernel_resource_sizes	kernel_resource_sizes_data_t;
typedef struct kernel_resource_sizes	*kernel_resource_sizes_t;
#define HOST_RESOURCE_SIZES_COUNT \
		(sizeof(kernel_resource_sizes_data_t)/sizeof(integer_t))

struct host_priority_info {
    	integer_t	kernel_priority;
    	integer_t	system_priority;
    	integer_t	server_priority;
    	integer_t	user_priority;
    	integer_t	depress_priority;
    	integer_t	idle_priority;
    	integer_t	minimum_priority;
	integer_t	maximum_priority;
};

typedef struct host_priority_info	host_priority_info_data_t;
typedef struct host_priority_info	*host_priority_info_t;
#define HOST_PRIORITY_INFO_COUNT \
		(sizeof(host_priority_info_data_t)/sizeof(integer_t))

/* host_statistics() */
#define	HOST_LOAD_INFO		1	/* System loading stats */
#define HOST_VM_INFO		2	/* Virtual memory stats */
#define HOST_CPU_LOAD_INFO	3	/* CPU load stats */

struct host_load_info {
	integer_t	avenrun[3];	/* scaled by LOAD_SCALE */
	integer_t	mach_factor[3];	/* scaled by LOAD_SCALE */
};

typedef struct host_load_info	host_load_info_data_t;
typedef struct host_load_info	*host_load_info_t;
#define	HOST_LOAD_INFO_COUNT \
		(sizeof(host_load_info_data_t)/sizeof(integer_t))

/* in <mach/vm_statistics.h> */
#define	HOST_VM_INFO_COUNT \
		(sizeof(vm_statistics_data_t)/sizeof(integer_t))

/*
 * #415: unsigned int, which is what Mach's ABI says and what the transport
 * assumes.  These travel as an array of natural_t whose length is
 * sizeof(this)/sizeof(natural_t), so with `unsigned long' each counter
 * occupied two elements on x86-64 and one here -- the count adjusts, so
 * nothing breaks while both sides are built for the same target, but the
 * structure stops being the one the interface describes and every reader
 * that walks the array as integers sees halves of counters.
 */
struct host_cpu_load_info {		/* number of ticks while running... */
	unsigned int	cpu_ticks[CPU_STATE_MAX]; /* ... in the given mode */
};
typedef struct host_cpu_load_info	host_cpu_load_info_data_t;
typedef struct host_cpu_load_info	*host_cpu_load_info_t;
#define HOST_CPU_LOAD_INFO_COUNT \
		(sizeof (host_cpu_load_info_data_t) / sizeof (integer_t))

struct host_paging_info {
	time_value_t	sample_time;	/* (TOD) time sample taken */
	time_value_t	reset_time;	/* (TOD) time at last reset */

			/* Information about page queues */
	long	pagesize;		/* page size in bytes */
	long	free_count;		/* # of pages free */
	long	active_count;		/* # of pages active */
	long	inactive_count;		/* # of pages inactive */
	long	wire_count;		/* # of pages wired down */

			/* Information about page faults */
	long	faults;			/* # of faults */
	long	zero_fill_count;	/* # of zero fill pages */
	long	pageins;		/* # of faults resulting in pageins */
	long	pages_pagedin;		/* # of pages paged in */
	long	cow_faults;		/* # of copy-on-write faults */
	long	reactivations;		/* # of pages reactivated */

			/* Information about object cache performance */
	long	lookups;		/* object cache lookups */
	long	hits;			/* object cache hits */

			/* Information about page replacement algorithm */
	long	pageouts;		/* # of pageout operations (clusters) */
	long	pages_pagedout;		/* # of pages paged out */
};

typedef struct host_paging_info	host_paging_info_data_t;
typedef struct host_paging_info	*host_paging_info_t;
#define HOST_PAGING_INFO_COUNT \
		(sizeof(host_paging_info_data_t)/sizeof(int))

struct host_ipc_cache_info {
	unsigned int	tries;		/* total ikm_cache_get() attempts */
	unsigned int	misses;		/* cache misses (fell through to kalloc) */
	unsigned int	stash;		/* cache slots per CPU (IKM_STASH) */
	unsigned int	saved_size;	/* cached kmsg size in bytes (IKM_SAVED_KMSG_SIZE) */
};

typedef struct host_ipc_cache_info	host_ipc_cache_info_data_t;
typedef struct host_ipc_cache_info	*host_ipc_cache_info_t;
#define HOST_IPC_CACHE_INFO_COUNT \
		(sizeof(host_ipc_cache_info_data_t)/sizeof(integer_t))

/*
 * #446: what the hand-off on block (#356) has done since boot -- the woken
 * threads it queued on their waker's processor, of the waker's task and of
 * another, and those of another task the same-task fence sent to an idle
 * processor instead -- and how far it reaches.  The counts are the boot's, so a caller
 * reads them before and after what it measures, and subtracts: unsigned, so a
 * difference stays right across one wrap.
 */
struct host_rpc_handoff_info {
	unsigned int	reach;		/* 0 off, 1 the waker's task only, 2 any */
	unsigned int	same_task;	/* woken threads of the waker's task */
	unsigned int	other_task;	/* woken threads of another task */
	unsigned int	other_task_fenced; /* of another task, kept out */
	/*
	 * #777: the bets lost and undone, by where it showed.  Appended, so a
	 * caller that asks for the four above (HOST_RPC_HANDOFF_INFO_COUNT_446)
	 * still gets them, and the count it is handed back says which it got.
	 */
	unsigned int	undone_receive;	/* a receive that found a message */
	unsigned int	undone_return;	/* a return to user space unblocked */
	unsigned int	undone_left;	/* the waker left, for another thread */
	unsigned int	undone_tick;	/* a tick found it still pending */
	/*
	 * Whether a receiver in a wait is switched to from inside the send
	 * (-N): no run queue, so no hand-off and no bet.  From outside that
	 * cannot be told from a bet lost and left, so it is said here.
	 */
	unsigned int	direct_switch;
};

typedef struct host_rpc_handoff_info	host_rpc_handoff_info_data_t;
typedef struct host_rpc_handoff_info	*host_rpc_handoff_info_t;
#define HOST_RPC_HANDOFF_INFO_COUNT \
		(sizeof(host_rpc_handoff_info_data_t)/sizeof(integer_t))
#define HOST_RPC_HANDOFF_INFO_COUNT_446	4	/* the fields before #777 */

/*
 * #738: the wakeups of idle processors since boot, by what each found, and the
 * waits.  A thread handed to an idle processor halted in HLT costs an IPI; one
 * handed to an idle processor still polling, or waiting in MWAIT, costs a
 * store to a word it watches; one handed to an idle processor not yet waiting,
 * or to the waker's own, costs nothing.  And the cross-calls the same way: one
 * to a processor polling or in MWAIT is the store, one to a processor halted
 * or running a thread is the call's interrupt.  The boot's counts, read before
 * and after what is measured and subtracted, as #446's.  A kernel that does
 * not count them refuses the flavor (KERN_INVALID_ARGUMENT).
 */
struct host_idle_wake_info {
	unsigned int	knocks;		/* to a halted processor: an IPI */
	unsigned int	polling;	/* to one polling: the store */
	unsigned int	mwait;		/* to one in MWAIT: the store */
	unsigned int	running;	/* to one not waiting yet: nothing */
	unsigned int	own;		/* to the waker's own processor */
	unsigned int	halts;		/* times a processor waited in HLT */
	unsigned int	mwaits;		/* times a processor waited in MWAIT */
	unsigned int	call_polling;	/* a cross-call to one polling: the store */
	unsigned int	call_mwait;	/* ... to one in MWAIT: the store */
	unsigned int	call_halted;	/* ... to one halted: its interrupt */
	unsigned int	call_running;	/* ... to one running: its interrupt */
};

typedef struct host_idle_wake_info	host_idle_wake_info_data_t;
typedef struct host_idle_wake_info	*host_idle_wake_info_t;
#define HOST_IDLE_WAKE_INFO_COUNT \
		(sizeof(host_idle_wake_info_data_t)/sizeof(integer_t))

/*
 * #1024: what the kernel keeps time by, for a program that times itself on
 * the TSC and wants the kernel's rate rather than one of its own guessing.
 * The TSC's rate in Hz, in two halves, is the one the kernel arms its timer
 * by: zero where it has none, or where the watchdog took the TSC away, and a
 * reading by it is then NOT ASKED.  The tick's rate, and the clock event's
 * backend.  A kernel that does not say refuses the flavor
 * (KERN_INVALID_ARGUMENT).
 */
struct host_time_info {
	unsigned int	tsc_hz_low;	/* the TSC's rate in Hz, low 32 bits */
	unsigned int	tsc_hz_high;	/* ... and high 32 bits */
	unsigned int	hz;		/* ticks per second */
	unsigned int	backend;	/* HOST_TIME_BACKEND_* */
};

#define HOST_TIME_BACKEND_NONE		0	/* no timer armed yet */
#define HOST_TIME_BACKEND_TSC_DEADLINE	1	/* IA32_TSC_DEADLINE */
#define HOST_TIME_BACKEND_LAPIC		2	/* the local APIC's one-shot */
#define HOST_TIME_BACKEND_HPET		3	/* the HPET's comparators */

typedef struct host_time_info	host_time_info_data_t;
typedef struct host_time_info	*host_time_info_t;
#define HOST_TIME_INFO_COUNT \
		(sizeof(host_time_info_data_t)/sizeof(integer_t))

#endif	/* _MACH_HOST_INFO_H_ */
