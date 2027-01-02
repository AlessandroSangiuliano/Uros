/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in all
 * copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE.
 */

/*
 * blk.h — Block I/O abstraction layer
 *
 * Decouples filesystem servers from specific block drivers (AHCI,
 * virtio-blk, NVMe, etc.), and from how each is spoken to: a disk that chora
 * serves by the queue that it has (#965), and block_device_server's by messages.
 * blk_open_cap() finds out which.
 *
 * 🔑 A PROGRAM SAYS WHERE ITS MEMORY IS, AND NEVER WHERE THE PAGES ARE (#965).
 * Memory that was lent to the device, blk_lend(), is moved to and from by the disk
 * itself, wherever a call names it; any other goes by a copy.
 */

#ifndef LIBBLK_BLK_H
#define LIBBLK_BLK_H

#include <stdint.h>
#include <mach/port.h>
#include <mach/kern_return.h>
#include <device/device_types.h>

/*
 * Opaque block device handle.
 */
struct blk_dev;

/*
 * blk_open — Discover a block driver by name and open the device.
 *
 * Looks up `driver_name` via netname, opens the device, queries
 * sector size and capacity, and probes for extended capabilities
 * (batch write, phys-addressed I/O).
 *
 * Returns NULL on failure.
 */
struct blk_dev *blk_open(mach_port_t name_server_port,
			 const char *driver_name);

/*
 * blk_open_try — Non-blocking variant of blk_open.
 *
 * Uses netname_look_up (immediate return) instead of netname_notify
 * (blocks until name appears).  Returns NULL if the driver has not
 * registered yet.  Useful for optional/conditional mounts.
 */
struct blk_dev *blk_open_try(mach_port_t name_server_port,
			     const char *driver_name);

/*
 * blk_open_cap — the device of that name, to be read and written, with the capability
 * that says so asked for and shown: a window of chora's with its queue where that is what
 * the name stands for, and a handle of block_device_server's otherwise.  `wait' for the
 * name to be checked in, or have NULL at once where it is not.  `device_port' is the
 * device master's, which the memory that copies go through is asked of.
 *
 * NULL otherwise, with a line that says which step refused.  Both programs that show a
 * capability link libcap for it, and a program on x86-64 libblkq besides.
 */
struct blk_dev *blk_open_cap(mach_port_t name_server_port, mach_port_t device_port,
			     const char *name, int wait);

/*
 * 🔑 A DISK'S DRIVER MAY DIE, AND ANOTHER BE STARTED IN ITS PLACE, while a device is open
 * (#968).  Where it is served by a queue that is this library's to see to: the same disk or
 * partition is opened again by its name, what was lent is lent again, and what had not been
 * answered is asked again.  Whoever called waits for as long as it takes, and is told
 * nothing.  Only when there is no driver to come -- the HAL has given up on it, or it was
 * stopped on request -- does a call fail, with KERN_TERMINATED; and the next one looks
 * again.
 */

/*
 * blk_read_only — whether what blk_open_cap() opened is not to be written: a partition that
 * its disk's table says is another system's, and that this task's manifest does not let it
 * write (CAP_OP_VOLUME_OTHERS, #967).
 */
int blk_read_only(const struct blk_dev *dev);

/*
 * blk_lend — `bytes' at `va' are the disk's to reach by itself from now on: pages of
 * device_dma_alloc_sg()'s, `region' being the kernel's name for them and `pages' where
 * each lies, which is copied.  For a device that blk_open_cap() opened, and for as long
 * as it is open: whoever lends memory frees it after blk_close(), and not before.
 */
kern_return_t blk_lend(struct blk_dev *dev, vm_address_t va, vm_size_t bytes,
		       uint64_t region, const vm_address_t *pages);

/*
 * blk_flush — what was written before this, and answered, is on the disk itself and not
 * in a cache of its own.  Nothing where the device is block_device_server's, which has no
 * such request (#968).
 */
kern_return_t blk_flush(struct blk_dev *dev);

/*
 * blk_close — Release all resources associated with a block device.
 */
void blk_close(struct blk_dev *dev);

/*
 * blk_read — Read sectors from the device.
 *
 * Reads `bytes_wanted` bytes starting at sector `recnum`.
 * On success, `*data` points to the received buffer and
 * `*bytes_read` contains the actual byte count.
 *
 * The caller must vm_deallocate the returned buffer.
 */
kern_return_t blk_read(struct blk_dev *dev,
		       recnum_t recnum,
		       io_buf_len_t bytes_wanted,
		       io_buf_ptr_t *data,
		       mach_msg_type_number_t *bytes_read);

/*
 * blk_write — Write data to the device.
 *
 * Writes `data_count` bytes starting at sector `recnum`.
 * Returns the number of bytes actually written in `*bytes_written`.
 */
kern_return_t blk_write(struct blk_dev *dev,
			recnum_t recnum,
			io_buf_ptr_t data,
			mach_msg_type_number_t data_count,
			io_buf_len_t *bytes_written);

/*
 * blk_move — pieces of the device and of this task's memory, read or written, and what
 * became of each in its `kr'.  How many failed.  Where the device has a queue they are
 * under way together, as many as it takes, and are carried out in any order; by messages,
 * one after the other, those that follow one another on the disk in one message.
 */
struct blk_piece {
	recnum_t	recnum;
	vm_address_t	at;
	vm_size_t	bytes;
	kern_return_t	kr;
};

unsigned int blk_move(struct blk_dev *dev, int write, struct blk_piece *p,
		      unsigned int count);

/*
 * blk_write_batch — Write multiple non-contiguous blocks in one RPC.
 *
 * If the driver supports batch writes, sends all blocks in a single
 * message.  Otherwise falls back to individual blk_write calls.
 *
 * `recnums` and `data_bufs` are parallel arrays of `count` entries.
 */
kern_return_t blk_write_batch(struct blk_dev *dev,
			      recnum_t *recnums,
			      io_buf_ptr_t *data_bufs,
			      mach_msg_type_number_t *data_sizes,
			      unsigned int count,
			      io_buf_len_t *total_written);

/*
 * blk_read_overwrite — Read directly into a caller-provided buffer.
 *
 * Avoids OOL allocation; the kernel writes directly into `buffer`.
 */
kern_return_t blk_read_overwrite(struct blk_dev *dev,
				 recnum_t recnum,
				 io_buf_len_t bytes_wanted,
				 vm_offset_t buffer,
				 mach_msg_type_number_t *bytes_read);

/*
 * blk_set_port — replace the underlying device send right.
 *
 * After authenticating the partition with device_open_cap, the caller
 * gets back a per-(client, partition) handle port; raw I/O on the
 * original master port is rejected by BDS.  Use this to wire the
 * authenticated port into the blk_dev so subsequent blk_read/blk_write
 * RPCs go through the gate.  The previous bd_port send right is
 * deallocated.
 */
void blk_set_port(struct blk_dev *dev, mach_port_t new_port);

/*
 * Device properties.
 */
mach_port_t	blk_port(struct blk_dev *dev);
unsigned int	blk_rec_size(struct blk_dev *dev);
unsigned int	blk_capacity_sectors(struct blk_dev *dev);
const char     *blk_driver_name(struct blk_dev *dev);
int		blk_has_batch(struct blk_dev *dev);

#endif /* LIBBLK_BLK_H */
