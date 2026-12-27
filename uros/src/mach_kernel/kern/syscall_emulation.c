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
 * Revision 2.13.4.3  92/03/28  10:10:25  jeffreyh
 * 	Use actual vector size instead of allocated memory size for
 * 	vm_map_copyin in task_get_emulation_vector.  This was breaking
 * 	remote task creation.
 * 	[92/03/24            dlb]
 * 	Pick up changes from MK71
 * 	[92/03/20  13:18:25  jeffreyh]
 * 
 * Revision 2.16  92/03/03  12:28:57  rpd
 * 	Added syscall_emulation_sync.
 * 	[92/03/03            rpd]
 * 
 * Revision 2.15  92/02/23  19:50:06  elf
 * 	Eliminate keep_wired argument from vm_map_copyin()
 * 	[92/02/23            danner]
 * 
 * Revision 2.14  92/01/03  20:15:18  dbg
 * 	Change new versions of calls to pass dispatch table out-of-line.
 * 	Old calls (xxx_*) use inline data.
 * 	[92/01/03            dbg]
 * 
 * 	Don't round up allocated vector size.
 * 	[92/01/02            dbg]
 * 
 * 	Remove fixed lower and upper bounds on emulated system call
 * 	table.  Now everyone can get as much as the MiG interface will
 * 	allow.
 * 	[91/12/18            dbg]
 * 
 * Revision 2.13.4.2  92/03/04  16:07:23  jeffreyh
 * 	Use vector_size instead of size_used in vm_map_copyin.
 * 	[92/03/04  14:54:49  jsb]
 * 
 * Revision 2.13.4.1  92/03/03  16:20:33  jeffreyh
 * 	Eliminate keep_wired argument from vm_map_copyin().
 * 	[92/02/26            jeffreyh]
 * 	Changes from TRUNK
 * 	[92/02/26  11:56:15  jeffreyh]
 * 
 * Revision 2.13  91/12/13  13:43:31  jsb
 * 	Increased eml_max_emulate_count for OSF/1+ server support.
 * 
 * Revision 2.12  91/11/15  14:08:35  rpd
 * 	Rewrote task_set_emulation_vector for greater clarity.
 * 	Fixed bcopy bug in task_get_emulation_vector.
 * 	Simplified and removed debugging printf from task_set_emulation.
 * 	[91/09/24  14:15:28  jsb]
 * 
 * Revision 2.11  91/10/09  16:11:47  af
 * 	Everyone gets as many syscalls as mips, needed
 * 	on e.g. vax and sun for AFS support.
 * 	[91/10/07            af]
 * 
 * Revision 2.10  91/08/24  12:00:20  af
 * 	Cast tags for bcopy
 * 	[91/08/14            rvb]
 * 
 * Revision 2.9  91/06/25  10:29:13  rpd
 * 	Fixed the includes.
 * 	[91/06/24            rpd]
 * 
 * Revision 2.8  91/06/06  17:07:33  jsb
 * 	Added task_get_emulation_vector, task_set_emulation_vector.
 * 	Task_set_emulation is now a call to task_set_emulation_vector.
 * 	[91/05/24  18:30:16  jsb]
 * 
 * Revision 2.7  91/05/18  14:33:39  rpd
 * 	Fixed eml_task_deallocate to always unlock.
 * 	[91/05/02            rpd]
 * 
 * Revision 2.6  91/05/14  16:47:09  mrt
 * 	Correcting copyright
 * 
 * Revision 2.5  91/02/05  17:29:26  mrt
 * 	Changed to new Mach copyright
 * 	[91/02/01  16:17:54  mrt]
 * 
 * Revision 2.3  90/12/05  20:42:15  af
 * 	I beg your pardon, Ultrix uses up to syscall #257 inclusive.
 * 	[90/12/03  22:57:35  af]
 * 
 * Revision 2.2  89/11/29  14:09:18  af
 * 	For mips, grow the max syscall limit, as Ultrix uses up to 256.
 * 	Rcs-ed.
 * 	[89/11/16            af]
 * 
 */
/* CMU_ENDHIST */
/* 
 * Mach Operating System
 * Copyright (c) 1991,1990,1989,1988,1987 Carnegie Mellon University
 * All Rights Reserved.
 * 
 * Permission to use, copy, modify and ditribute this software and its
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

#include <mach/kern_return.h>
#include <kern/syscall_emulation.h>
#include <kern/task.h>

/*
 * Exported interface
 */
#include <mach/mach_server.h>

/*
 * 🔴 NO SYSTEM CALL IS EMULATED (#1219).  A task could have a vector of
 * addresses in its program, to which its system calls were sent back, for a
 * server that ran the programs of another system.  Nobody here made one, and
 * x86-64 did not look at it.  Any program could set it, though, and nothing
 * looked at the range that it asked for: one whose end is past the largest
 * number was written outside the vector, and one that no memory could hold
 * stopped the kernel.  There is no vector any more.  The routines stay, to say
 * so, and because MIG numbers them by their place.
 */
kern_return_t
task_set_emulation_vector(
	task_t 			task,
	int			vector_start,
	emulation_vector_t	emulation_vector,
	mach_msg_type_number_t	emulation_vector_count)
{
	(void) task;
	(void) vector_start;
	(void) emulation_vector;
	(void) emulation_vector_count;
	return KERN_NOT_SUPPORTED;
}

kern_return_t
task_get_emulation_vector(
	task_t			task,
	int			*vector_start,
	emulation_vector_t	*emulation_vector,
	mach_msg_type_number_t	*emulation_vector_count)
{
	(void) task;
	(void) vector_start;
	(void) emulation_vector;
	(void) emulation_vector_count;
	return KERN_NOT_SUPPORTED;
}

kern_return_t
task_set_emulation(
	task_t		task,
	vm_offset_t	routine_entry_pt,
	int		routine_number)
{
	(void) task;
	(void) routine_entry_pt;
	(void) routine_number;
	return KERN_NOT_SUPPORTED;
}
