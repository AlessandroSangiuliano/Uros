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

#ifndef _MACH_MACH_SYSCALLS_H_
#define	_MACH_MACH_SYSCALLS_H_

#include <mach/kern_return.h>
#include <mach/boolean.h>
#include <mach/port.h>
#include <mach/std_types.h>
#include <mach/mach_types.h>
#include <mach/exception.h>
#include <mach/message.h>	/* mach_msg_type_number_t and the other mach_msg_*
				 * types below: every includer had happened to
				 * include <mach.h> first, until one did not (#761) */
#include <device/device_types.h>

/*
 * The longest string mach_print() carries, its terminator included (#510).
 *
 * ⚠️ A longer one does not come out whole on either target, and not in the
 * same way: x86-64's copyinstr() fails a string that has not ended within the
 * bound, so mach_print() prints the line saying it could not read the string
 * and none of the string; i386's stops at the bound and reports success, so
 * the string is cut.  A caller with more to say splits it, at this size --
 * published here, where the kernel that enforces it and the libraries that
 * split for it both read it, rather than copied into each.
 */
#define	MACH_PRINT_MAX	256

extern kern_return_t syscall_task_create(
				mach_port_t		parent_task,
				ledger_port_array_t	ledgers,
				mach_msg_type_number_t	num_ledgers,
				boolean_t		inherit_memory,
				mach_port_t		*child_task);

extern kern_return_t syscall_kernel_task_create(
				mach_port_t	parent_task,
				mach_port_t	host_port,
				vm_offset_t	map_base,
				vm_size_t	map_size,
				mach_port_t	*child_task);

extern kern_return_t syscall_task_terminate(
				mach_port_t	task);

extern kern_return_t syscall_vm_allocate(
				mach_port_t	target_map,
				vm_offset_t	*address,
				vm_size_t	size,
				boolean_t	anywhere);

extern kern_return_t syscall_vm_deallocate(
				mach_port_t	target_map,
				vm_offset_t	start,
				vm_size_t	size);

extern kern_return_t syscall_vm_behavior_set(
				mach_port_t	target_map,
				vm_offset_t	address,
				vm_size_t	size,
				vm_behavior_t	new_behavior);

extern kern_return_t syscall_vm_write(
				mach_port_t		target_map,
				vm_address_t		address,
				vm_offset_t		data,
				mach_msg_type_number_t	size);

extern kern_return_t syscall_vm_wire(
				mach_port_t	host_port,
				mach_port_t	target_map,
				vm_offset_t	start,
				vm_size_t	size,
				vm_prot_t	access);

extern kern_return_t syscall_vm_machine_attribute(
				mach_port_t			target_map,
				vm_address_t			address,
				vm_size_t			size,
				vm_machine_attribute_t		attribute,
				vm_machine_attribute_val_t	*value);

extern kern_return_t syscall_task_suspend(
				mach_port_t	task);

extern kern_return_t syscall_task_set_special_port(
				mach_port_t	task,
				int		which_port,
				mach_port_t	port_name);

extern kern_return_t syscall_vm_map(
				mach_port_t	target_map,
				vm_offset_t	*address,
				vm_size_t	size,
				vm_offset_t	mask,
				boolean_t	anywhere,
				mach_port_t	memory_object,
				vm_offset_t	offset,
				boolean_t	copy,
				vm_prot_t	cur_protection,
				vm_prot_t	max_protection,
				vm_inherit_t	inheritance);

extern kern_return_t syscall_vm_remap(
				mach_port_t	target_map,
				vm_offset_t	*address,
				vm_size_t	size,
				vm_offset_t	mask,
				boolean_t	anywhere,
				mach_port_t	src_map,
				vm_offset_t	memory_address,
				boolean_t	copy,
				vm_prot_t	*cur_protection,
				vm_prot_t	*max_protection,
				vm_inherit_t	inheritance);

extern kern_return_t syscall_vm_region(
				mach_port_t		target_map,
				vm_offset_t		*address,
				vm_size_t		*size,
				vm_region_flavor_t	flavor,
				vm_region_info_t	info,
				mach_msg_type_number_t	*count,
				mach_port_t		*object_name);


/*
 * 🔑 `const natural_t *' AND NOT `thread_state_t' (#543).  The same operation
 * is declared twice in this system -- here as a trap, and in mach.defs as an
 * RPC -- and the two disagreed: MIG renders an `in' array as `const natural_t *'
 * because the stub only reads it, while this said `unsigned int *'.  The kernel
 * side only copies IN from it, so const is the accurate one, and the compiler
 * found the disagreement the moment a generated stub started calling the trap.
 */
extern kern_return_t syscall_thread_create_running(
				mach_port_t		parent_task,
				int			flavor,
				const natural_t		*new_state,
				natural_t		new_state_count,
				mach_port_t		*child_thread);

extern kern_return_t syscall_vm_read_overwrite(
				mach_port_t	target_map,
				vm_address_t	address,
				vm_size_t	size,
				vm_address_t	data,
				vm_size_t	*data_size);

extern kern_return_t syscall_mach_port_allocate(
				mach_port_t		task,
				mach_port_right_t	right,
				mach_port_t		*namep);

extern kern_return_t syscall_mach_port_allocate_name(
				mach_port_t		task,
				mach_port_right_t	right,
				mach_port_t		name);

extern kern_return_t syscall_mach_port_deallocate(
				mach_port_t	task,
				mach_port_t	name);

extern kern_return_t syscall_mach_port_destroy(
				mach_port_t	task,
				mach_port_t	name);

extern kern_return_t syscall_mach_port_insert_right(
				mach_port_t		task,
				mach_port_t		name,
				mach_port_t		right,
				mach_msg_type_name_t	rightType);

extern kern_return_t syscall_mach_port_move_member(
				mach_port_t		task,
				mach_port_t		name,
				mach_port_t		after);

extern kern_return_t syscall_thread_depress_abort(
				mach_port_t	thread);

extern kern_return_t	syscall_clock_get_time(
				mach_port_t	clock_name,
				tvalspec_t	*cur_time);	/* OUT */

extern kern_return_t	clock_sleep_trap(
				mach_port_t	clock_name,
				sleep_type_t	sleep_type,
				int		sleep_sec,
				int		sleep_nsec,
				tvalspec_t	*wakeup_time);

extern kern_return_t syscall_device_read(
				mach_port_t		device,
				dev_mode_t		mode,
				recnum_t		recnum,
				io_buf_len_t		bytes_wanted,
				io_buf_ptr_t		*data_ptr,
				mach_msg_type_number_t	*data_count_ptr);

extern kern_return_t syscall_device_read_overwrite(
				mach_port_t		device,
				dev_mode_t		mode,
				recnum_t		recnum,
				io_buf_len_t		bytes_wanted,
				vm_address_t		buffer,
				mach_msg_type_number_t	*data_count_ptr);

extern kern_return_t syscall_device_read_request(
				mach_port_t		device,
				mach_port_t		reply_port,
				dev_mode_t		mode,
				recnum_t		recnum,
				io_buf_len_t		bytes_wanted);

extern kern_return_t syscall_device_read_overwrite_request(
				mach_port_t		device,
				mach_port_t		reply_port,
				dev_mode_t		mode,
				recnum_t		recnum,
				io_buf_len_t		bytes_wanted,
				vm_address_t		buffer);

extern kern_return_t device_read_async(
				mach_port_t		device,
				mach_port_t		queue,
				mach_port_t		request_id,
				dev_mode_t		mode,
				recnum_t		recnum,
				io_buf_len_t		bytes_wanted);

extern kern_return_t device_read_async_inband(
				mach_port_t		device,
				mach_port_t		queue,
				mach_port_t		request_id,
				dev_mode_t		mode,
				recnum_t		recnum,
				io_buf_len_t		bytes_wanted);

extern kern_return_t device_read_overwrite_async(
				mach_port_t		device,
				mach_port_t		queue,
				mach_port_t		request_id,
				dev_mode_t		mode,
				recnum_t		recnum,
				io_buf_len_t		bytes_wanted,
				vm_address_t		buffer);

extern kern_return_t syscall_device_write(
				mach_port_t		device,
				dev_mode_t		mode,
				recnum_t		recnum,
				io_buf_ptr_t		data,
				mach_msg_type_number_t	data_count,
				io_buf_len_t		*bytes_written_ptr);

extern kern_return_t syscall_device_write_request(
				mach_port_t		device,
				mach_port_t		reply_port,
				dev_mode_t		mode,
				recnum_t		recnum,
				io_buf_ptr_t		data,
				mach_msg_type_number_t	data_count);

extern kern_return_t device_write_async(
				mach_port_t		device,
				mach_port_t		queue,
				mach_port_t		request_id,
				dev_mode_t		mode,
				recnum_t		recnum,
				io_buf_ptr_t		data,
				mach_msg_type_number_t	data_count);

extern kern_return_t device_write_async_inband(
				mach_port_t		device,
				mach_port_t		queue,
				mach_port_t		request_id,
				dev_mode_t		mode,
				recnum_t		recnum,
				io_buf_ptr_t		data,
				mach_msg_type_number_t	data_count);

extern kern_return_t io_done_queue_wait(
				mach_port_t		queue,
				io_done_result_t	*result);

extern	kern_return_t	evc_wait(
				unsigned	ev_id);

extern	kern_return_t	syscall_vm_msync(
				mach_port_t             target_map,
				vm_address_t            address,
				vm_size_t               size,
				vm_sync_t               sync_flags);

extern	kern_return_t	syscall_thread_set_exception_ports(
				mach_port_t		thread,
				exception_mask_t	new_mask,
				mach_port_t		new_port,
				exception_behavior_t	new_behavior,
				thread_state_flavor_t	new_flavor);

extern	kern_return_t	syscall_mach_port_destroy(
				mach_port_t		task,
				mach_port_t		name);

extern	kern_return_t	syscall_task_set_exception_ports(
				mach_port_t		task,
				exception_mask_t	new_mask,
				mach_port_t		new_port,
				exception_behavior_t	new_behavior,
				thread_state_flavor_t	new_flavor);

extern	kern_return_t	syscall_mach_port_rename(
				mach_port_t		task,
				mach_port_t		old_name,
				mach_port_t		new_name);

extern kern_return_t syscall_vm_protect(
				mach_port_t	target_map,
				vm_offset_t	address,
				vm_size_t	size,
				boolean_t	set_maximum,
				vm_prot_t	new_protection);

extern kern_return_t syscall_vm_remap(
				mach_port_t	target_map,
				vm_offset_t	*address,
				vm_size_t	size,
				vm_offset_t	mask,
				boolean_t	anywhere,
				mach_port_t	src_map,
				vm_offset_t	memory_address,
				boolean_t	copy,
				vm_prot_t	*cur_protection,
				vm_prot_t	*max_protection,
				vm_inherit_t	inheritance);

extern kern_return_t syscall_vm_region(
				mach_port_t		target_map,
				vm_address_t		*address,
				vm_size_t		*size,
				vm_region_flavor_t	flavor,
				vm_region_info_t	info,
				mach_msg_type_number_t	*count,
				mach_port_t		*object_name);

extern kern_return_t syscall_task_info(
				mach_port_t		task,
				task_flavor_t		flavor,
				task_info_t		info_out,
				mach_msg_type_number_t	*info_cnt);

extern	kern_return_t	syscall_mach_port_allocate_subsystem(
				mach_port_t		task,
				mach_port_t		subsystem_name,
				mach_port_t		*namep);

extern kern_return_t syscall_mach_port_allocate_qos(
				mach_port_t		task,
				mach_port_right_t	right,
				mach_port_qos_t		*qosp,
				mach_port_t		*namep);

extern kern_return_t syscall_mach_port_allocate_full(
				mach_port_t		task,
				mach_port_right_t	right,
				mach_port_t		subsystem_name,
				mach_port_qos_t		*qos,
				mach_port_t		*namep);

extern kern_return_t syscall_task_set_port_space(
				mach_port_t	task,
				int		table_entries);

extern kern_return_t syscall_thread_info(
				mach_port_t		thread,
				thread_flavor_t		flavor,
				thread_info_t		info_out,
				mach_msg_type_number_t	*info_cnt);

extern kern_return_t syscall_thread_create(
				mach_port_t	parent_task,
				mach_port_t	*child_thread);

extern kern_return_t syscall_thread_terminate(
				mach_port_t	target_thread);

/*
 * Uros-specific trap (#257): register a user-space address the kernel
 * zeroes when the calling thread terminates — the kernel half of
 * Linux's CLONE_CHILD_CLEARTID, used by libposix-uros to wake a
 * pthread joiner that's polling __thread_list_lock.  Pass 0 to clear.
 */
extern kern_return_t urmach_thread_set_fs_base(
	vm_offset_t		base);

extern kern_return_t urmach_thread_set_cleartid(
				vm_offset_t	cleartid_addr);

/*
 * Uros-specific trap (#1025): wait until `when' on URMACH_MONOTONIC_CLOCK,
 * with TIME_ABSOLUTE, or `when' nanoseconds from now, with TIME_RELATIVE
 * (the flags of clock_sleep()), and at most `precision' nanoseconds past
 * it.  KERN_SUCCESS once the time has come, KERN_ABORTED if the wait was
 * aborted first, KERN_INVALID_VALUE for other flags.
 */
extern kern_return_t urmach_wait_until(
				unsigned long long	when,
				unsigned long long	precision,
				int			flags);
				
extern kern_return_t syscall_thread_abort_safely(
				mach_port_t	target_thread);

/* const, for the reason given at syscall_thread_create_running (#543). */
extern kern_return_t syscall_thread_set_state(
				mach_port_t		target_thread,
				int			flavor,
				const natural_t		*state,
				mach_msg_type_number_t	state_count);

extern kern_return_t syscall_thread_suspend(
				mach_port_t	target_thread);

extern kern_return_t syscall_host_statistics(
				mach_port_t		host_port,
				host_flavor_t		flavor,
				host_info_t		info,
				mach_msg_type_number_t	*count);

extern kern_return_t syscall_mach_port_mod_refs(
				mach_port_t		target_task,
				mach_port_t		port_name,
				mach_port_right_t	right,
				mach_port_delta_t	delta);

extern kern_return_t syscall_mach_port_request_notification(
				mach_port_t		target_task,
				mach_port_t		port_name,
				mach_msg_id_t		id,
				mach_port_mscount_t	sync,
				mach_port_t		notify_name,
				mach_msg_type_name_t	notify_type,
				mach_port_t		*previousp);

extern kern_return_t syscall_memory_object_change_attributes(
				mach_port_t		memory_control,
				memory_object_flavor_t	flavor,
				memory_object_info_t	attributes,
				mach_msg_type_number_t	count,
				mach_port_t		reply_to);

extern kern_return_t syscall_memory_object_data_error(
				mach_port_t	object_name,
				vm_offset_t	offset,
				vm_size_t	size,
				kern_return_t	error_value);

extern kern_return_t syscall_memory_object_data_unavailable(
				mach_port_t	object_name,
				vm_offset_t	offset,
				vm_size_t	size);

extern kern_return_t syscall_memory_object_synchronize_completed(
				mach_port_t	object_name,
				vm_offset_t	offset,
				vm_size_t	size);

extern kern_return_t syscall_memory_object_lock_request(
				mach_port_t		object_name,
				vm_offset_t		offset,
				vm_size_t		size,
				memory_object_return_t	should_return,
				boolean_t		should_flush,
				vm_prot_t		prot,
				mach_port_t		reply_to_name);

extern kern_return_t syscall_memory_object_discard_reply(
				mach_port_t		object_name,
				vm_offset_t		requested_offset,
				vm_size_t		requested_size,
				vm_offset_t		discard_offset,
				vm_size_t		discard_size,
				memory_object_return_t	should_return,
				mach_port_t		reply_to);

extern kern_return_t syscall_memory_object_data_supply(
				mach_port_t		object_name,
				vm_offset_t		offset,
				vm_offset_t		data,
				mach_msg_type_number_t	data_cnt,
				boolean_t		dataDealloc,
				vm_prot_t		lock_value,
				boolean_t		precious,
				mach_port_t		reply_to_name);

/*
 * NB: definition of below function is still in kern/syscall_subr.c --
 * it's very messy to move it elsewhere.
 */
extern kern_return_t syscall_thread_switch(
				mach_port_t		thread_name,
				int			option,
				mach_msg_timeout_t	option_time);

#endif	/* _MACH_MACH_SYSCALLS_H_ */
