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
 * Revision 2.4.4.1  92/02/18  18:47:03  jeffreyh
 * 	Do not use simple lock macros if MACH_MP_DEBUG or
 * 	MACH_LOCK_MON are set.
 * 	[91/12/06            bernadat]
 * 
 * 	Dont use inline macros in case of debug
 * 	[91/06/25            bernadat]
 * 
 * Revision 2.4  91/11/12  11:50:47  rvb
 * 	Added simple_lock_pause.
 * 	[91/11/12            rpd]
 * 
 * Revision 2.3  91/05/14  16:11:00  mrt
 * 	Correcting copyright
 * 
 * Revision 2.2  91/05/08  12:39:08  dbg
 * 	Created.
 * 	[91/03/21            dbg]
 * 
 */
/* CMU_ENDHIST */
/* 
 * Mach Operating System
 * Copyright (c) 1991,1990 Carnegie Mellon University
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
 * Machine-dependent simple locks for the i386.
 */

#ifndef	_I386_LOCK_H_
#define	_I386_LOCK_H_

#include <mach_rt.h>
#include <mach_ldebug.h>
#include <cpus.h>

#include <kern/macro_help.h>
#include <kern/assert.h>


#define	NEED_ATOMIC	((NCPUS > 1) || MACH_RT)

typedef volatile char	hw_lock_data_t;
typedef	hw_lock_data_t	*hw_lock_t;
#define hw_lock_addr(hwl)	(&(hwl))

#if defined(__GNUC__)

/*
 *	General bit-lock routines.
 */

#define	bit_lock(bit,l)							\
	__asm__ volatile("	jmp	1f	\n			\
		 	0:	btl	%0, %1	\n			\
				jb	0b	\n			\
			1:	lock		\n			\
				btsl	%0,%1	\n			\
				jb	0b"			:	\
								:	\
			"r" (bit), "m" (*(volatile int *)(l))	:	\
			"memory");

/*
 *	Non-blocking variant of bit_lock: attempt to set the bit once.
 *	Returns TRUE if the bit was free and is now held by the caller,
 *	FALSE if it was already locked.  Used to acquire locks out of the
 *	natural order without spinning (deadlock-free back-off + retry),
 *	e.g. the canonical PVH->pmap ordering in intel/pmap.c (#329).
 *
 *	`lock btsl` sets CF to the previous value of the bit; `sbbl %0,%0`
 *	then yields 0 when CF==0 (bit was free, we took it) or -1 otherwise.
 */
#define	bit_lock_try(bit,l)						\
({									\
	int	__blt_taken;						\
	__asm__ volatile("	lock		\n			\
				btsl	%2,%1	\n			\
				sbbl	%0,%0"				\
			: "=r" (__blt_taken), "+m" (*(volatile int *)(l)) \
			: "r" (bit)					\
			: "memory", "cc");				\
	(__blt_taken == 0);						\
})

#define	bit_unlock(bit,l)						\
	__asm__ volatile("	lock		\n			\
				btrl	%0,%1"			:	\
								:	\
			"r" (bit), "m" (*(volatile int *)(l)));

/*
 *      Set or clear individual bits in a long word.
 *      The locked access is needed only to lock access
 *      to the word, not to individual bits.
 */

#define	i_bit_set(bit,l)						\
	__asm__ volatile("	lock		\n			\
				btsl	%0,%1"			:	\
								:	\
			"r" (bit), "m" (*(volatile int *)(l)));

#define	i_bit_clear(bit,l)						\
	__asm__ volatile("	lock		\n			\
				btrl	%0,%1"			:	\
								:	\
			"r" (bit), "m" (*(volatile int *)(l)));

static __inline__ char	xchgb(volatile char * cp, char new);

static __inline__ void	atomic_incl(long * p, long delta);
static __inline__ void	atomic_incs(short * p, short delta);
static __inline__ void	atomic_incb(char * p, char delta);

static __inline__ void	atomic_decl(long * p, long delta);
static __inline__ void	atomic_decs(short * p, short delta);
static __inline__ void	atomic_decb(char * p, char delta);

static __inline__ long	atomic_getl(long * p);
static __inline__ short	atomic_gets(short * p);
static __inline__ char	atomic_getb(char * p);

static __inline__ void	atomic_setl(long * p, long value);
static __inline__ void	atomic_sets(short * p, short value);
static __inline__ void	atomic_setb(char * p, char value);

static __inline__ long	atomic_add_fetchl(long * p, long delta);

static __inline__ char	xchgb(volatile char * cp, char new)
{
	register char	old = new;

	__asm__ volatile ("	xchgb	%0,%2"			:
			"=q" (old)				:
			"0" (new), "m" (*(volatile char *)cp) : "memory");
	return (old);
}

static __inline__ void	atomic_incl(long * p, long delta)
{
#if NEED_ATOMIC
	__asm__ volatile ("	lock		\n		\
				addl    %0,%1"		:	\
							:	\
				"r" (delta), "m" (*(volatile long *)p));
#else /* NEED_ATOMIC */
	*p += delta;
#endif /* NEED_ATOMIC */
}

static __inline__ void	atomic_incs(short * p, short delta)
{
#if NEED_ATOMIC
	__asm__ volatile ("	lock		\n		\
				addw    %0,%1"		:	\
							:	\
				"q" (delta), "m" (*(volatile short *)p));
#else /* NEED_ATOMIC */
	*p += delta;
#endif /* NEED_ATOMIC */
}

static __inline__ void	atomic_incb(char * p, char delta)
{
#if NEED_ATOMIC
	__asm__ volatile ("	lock		\n		\
				addb    %0,%1"		:	\
							:	\
				"q" (delta), "m" (*(volatile char *)p));
#else /* NEED_ATOMIC */
	*p += delta;
#endif /* NEED_ATOMIC */
}

static __inline__ void	atomic_decl(long * p, long delta)
{
#if NCPUS > 1
	__asm__ volatile ("	lock		\n		\
				subl	%0,%1"		:	\
							:	\
				"r" (delta), "m" (*(volatile long *)p));
#else /* NCPUS > 1 */
	*p -= delta;
#endif /* NCPUS > 1 */
}

static __inline__ void	atomic_decs(short * p, short delta)
{
#if NEED_ATOMIC
	__asm__ volatile ("	lock		\n		\
				subw    %0,%1"		:	\
							:	\
				"q" (delta), "m" (*(volatile short *)p));
#else /* NEED_ATOMIC */
	*p -= delta;
#endif /* NEED_ATOMIC */
}

static __inline__ void	atomic_decb(char * p, char delta)
{
#if NEED_ATOMIC
	__asm__ volatile ("	lock		\n		\
				subb    %0,%1"		:	\
							:	\
				"q" (delta), "m" (*(volatile char *)p));
#else /* NEED_ATOMIC */
	*p -= delta;
#endif /* NEED_ATOMIC */
}

static __inline__ long	atomic_getl(long * p)
{
	return (*p);
}

static __inline__ short	atomic_gets(short * p)
{
	return (*p);
}

static __inline__ char	atomic_getb(char * p)
{
	return (*p);
}

static __inline__ void	atomic_setl(long * p, long value)
{
	*p = value;
}

static __inline__ void	atomic_sets(short * p, short value)
{
	*p = value;
}

static __inline__ void	atomic_setb(char * p, char value)
{
	*p = value;
}

/*
 * Atomic add returning the NEW value.  xaddl writes the old value back into
 * its register operand, so add the delta to recover the new one.  Used for
 * lock-free refcounts where the releaser must learn whether it dropped the
 * last reference (#329 phase 1).
 */
static __inline__ long	atomic_add_fetchl(long * p, long delta)
{
#if NEED_ATOMIC
	register long	old = delta;

	__asm__ volatile ("	lock		\n		\
				xaddl	%0,%1"			:	\
			"+r" (old), "+m" (*(volatile long *)p)		:	\
								: "memory");
	return (old + delta);
#else /* NEED_ATOMIC */
	return (*p += delta);
#endif /* NEED_ATOMIC */
}

/*
 * A store before this is visible to the other processors before a load after
 * it is satisfied (#1026), under x86-64's name for it (x86_64/sync/barrier.h),
 * for the code that both compile.  The locked no-op on the stack that #338 and
 * the idle halt use, since an i686 has no mfence.
 */
#if NEED_ATOMIC
#define	smp_mb()	__asm__ volatile("lock; addl $0,0(%%esp)"	\
					 ::: "memory", "cc")
#else /* NEED_ATOMIC */
#define	smp_mb()	__asm__ volatile("" ::: "memory")
#endif /* NEED_ATOMIC */


#if	0
/*
 *	Take responsibility for inlining hw_locks rather
 *	than using function calls.
 */
#define	HW_LOCK_PROTOS
#endif	/* 0 */

#else	/* !defined(__GNUC__) */

extern void	i_bit_set(
	int index,
	void *addr);

extern void	i_bit_clear(
	int index,
	void *addr);

extern void bit_lock(
	int index,
	void *addr);

extern void bit_unlock(
	int index,
	void *addr);

/*
 * All other routines defined in __GNUC__ case lack
 * definitions otherwise. - XXX
 */

#endif	/* !defined(__GNUC__) */


#if	!(USLOCK_DEBUG || USLOCK_STATS)
/*
 *	Take responsibility for production-quality usimple_locks.
 *	Let the portable lock package build simple_locks in terms
 *	of usimple_locks, which is done efficiently with macros.
 *	Currently, these aren't inlined although they probably
 *	should be.  The portable lock package is used for the
 *	usimple_lock prototypes and data declarations.
 *
 *	For non-production configurations, punt entirely to the
 *	portable lock package.
 *
 *	N.B.  I've left in the hooks for ETAP, so we can
 *	compare the performance of stats-gathering on top
 *	of "production" locks v. stats-gathering on top
 *	of portable, C-based locks.
 */
/*
 * ⚠️ i386 does NOT define USIMPLE_LOCK_CALLS, and used to (#453).
 *
 * The macro means "this machine supplies its own usimple_locks".  i386 never
 * did -- the comment above says so itself, "punt entirely to the portable
 * lock package" -- and the claim was harmless only because the matching
 * guard in kern/lock.c was commented out with the note that the production
 * version "isn't ready yet".  Two halves that disagreed, and a third change
 * holding them apart.
 *
 * The guard is live now, because x86-64 does supply its own and needs the
 * override to work.  So the claim has to become true or go, and here it
 * goes: i386 uses the portable implementation, which is what it has always
 * actually done.
 */
#endif	/* !(USLOCK_DEBUG || USLOCK_STATS) */


#if	MACH_RT || (NCPUS > 1) || MACH_LDEBUG
/*
 * mutex_lock_assert_safe() lives in <kern/lock.c>; declared here as extern
 * because <i386/lock.h> cannot pull in <kern/thread.h> (cycle through
 * <kern/lock.h>).  #300.
 */
extern void mutex_lock_assert_safe(void);
#if	MACH_LDEBUG || !MACH_RT
#define	mutex_try(m)	(!(m)->interlock && _mutex_try(m))
#define	mutex_lock(m)							\
MACRO_BEGIN								\
	mutex_lock_assert_safe();					\
	_mutex_lock((m));						\
MACRO_END
#else	/* MACH_LDEBUG || !MACH_RT */
#define	mutex_try(m)	(!(m)->interlock && \
		!xchgb ((volatile char *)&((m)->locked), 1))
#define	mutex_lock(m)							\
	(mutex_lock_assert_safe(),					\
	 (mutex_try (m) ? (void) 1 : _mutex_lock (m)))
#endif	/* MACH_LDEBUG || !MACH_RT */
#else	/* MACH_RT || (NCPUS > 1) || MACH_LDEBUG */
#define	mutex_try	_mutex_try
#define	mutex_lock	_mutex_lock
#endif	/* MACH_RT || (NCPUS > 1) || MACH_LDEBUG */

/*
 * #486: under the same condition as the definition (i386/trap.c) and as every
 * caller.  A header that promises a symbol no archive delivers is how a link
 * error becomes a surprise instead of a statement.
 */
#if	MACH_RT
extern void		kernel_preempt_check (void);
#endif	/* MACH_RT */

#if	NCPUS > 1
/*
 * #599: a wait on another processor calls the clock watch every 1024 turns,
 * so that a stop of processor 0's tick is still said when every other
 * processor is spinning with interrupts off and taking no tick of its own
 * (i386/clock_watch.c, clock_watch_spin).  `turns' is the caller's counter;
 * `where' names the wait in the line.  kern/lock.c defines it empty for a
 * machine that does not.
 */
extern void		clock_watch_spin(const char *where);
#define	MACHINE_SPIN_WATCH(turns, where)				\
	do {								\
		if ((++(turns) & 0x3FF) == 0)				\
			clock_watch_spin(where);			\
	} while (0)
#endif	/* NCPUS > 1 */

#endif	/* _I386_LOCK_H_ */

