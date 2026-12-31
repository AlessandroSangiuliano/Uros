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
 * blk.c — Block I/O abstraction layer implementation
 *
 * Provides a driver-agnostic block I/O interface for filesystem
 * servers.  At blk_open() time, the driver is discovered via netname,
 * the device is opened, and extended capabilities (batch write,
 * phys-addressed DMA) are probed via weak symbols.
 *
 * All I/O methods transparently fall back to basic device_read/write
 * if extended capabilities are not available.
 */

#include <mach.h>
#include <mach/mach_port.h>
#include <device/device.h>
#include <device/device_types.h>
#include <sa_mach.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/*
 * netname_notify is provided by libnetname.  Declared weak so that
 * binaries which link libblk but never call blk_open() (e.g. bootstrap)
 * are not forced to link libnetname.
 */
typedef struct {
	mach_msg_header_t		head;
	mach_msg_body_t			body;
	mach_msg_port_descriptor_t	service;
	mach_msg_trailer_t		trailer;
} netname_notify_msg_t;

extern kern_return_t netname_notify(
	mach_port_t serv, const char *name,
	mach_port_t port) __attribute__((weak));

extern kern_return_t netname_look_up(
	mach_port_t serv, const char *host,
	const char *name, mach_port_t *port) __attribute__((weak));

#include "blk_private.h"

/* ================================================================
 * Extended driver capabilities (MIG stubs from ahci_batch.defs).
 *
 * Declared weak: resolve to NULL when the binary does not link the
 * corresponding MIG user stubs.  blk_open() checks these pointers
 * and records which capabilities are available.
 * ================================================================ */

extern kern_return_t device_write_batch(
	mach_port_t device,
	dev_mode_t mode,
	recnum_t *recnums, mach_msg_type_number_t recnumsCnt,
	unsigned int *sizes, mach_msg_type_number_t sizesCnt,
	io_buf_ptr_t data, mach_msg_type_number_t dataCnt,
	io_buf_len_t *bytes_written) __attribute__((weak));

extern kern_return_t device_read_phys(
	mach_port_t device,
	dev_mode_t mode, recnum_t recnum,
	io_buf_len_t bytes_wanted,
	vm_address_t *phys_addrs, mach_msg_type_number_t phys_addrsCnt,
	io_buf_len_t *bytes_read) __attribute__((weak));

extern kern_return_t device_write_phys(
	mach_port_t device,
	dev_mode_t mode, recnum_t recnum,
	io_buf_len_t bytes_to_write,
	vm_address_t *phys_addrs, mach_msg_type_number_t phys_addrsCnt,
	io_buf_len_t *bytes_written) __attribute__((weak));

extern kern_return_t device_read_overwrite(
	mach_port_t device,
	dev_mode_t mode, recnum_t recnum,
	io_buf_len_t bytes_wanted,
	vm_offset_t buffer,
	mach_msg_type_number_t *bytes_read) __attribute__((weak));

/* ================================================================
 * A device found and opened
 * ================================================================ */

/*
 * With netname_notify where it is waited for, which answers when the name is checked in;
 * with netname_look_up, which answers at once, where it is not.
 */
mach_port_t
blk_find(mach_port_t name_server_port, const char *name, int wait)
{
	mach_port_t		port = MACH_PORT_NULL, recv;
	netname_notify_msg_t	nmsg;
	kern_return_t		kr;

	if (!wait)
		return netname_look_up(name_server_port, "", (char *)name, &port)
		       == KERN_SUCCESS ? port : MACH_PORT_NULL;

	kr = mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &recv);
	if (kr != KERN_SUCCESS) {
		printf("blk_open: port alloc failed: %d\n", kr);
		return MACH_PORT_NULL;
	}
	kr = netname_notify(name_server_port, (char *)name, recv);
	if (kr != KERN_SUCCESS)
		printf("blk_open: netname_notify(%s) failed: %d\n", name, kr);
	else {
		kr = mach_msg(&nmsg.head, MACH_RCV_MSG, 0, sizeof(nmsg), recv,
			      MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
		if (kr != KERN_SUCCESS)
			printf("blk_open: notification recv failed: %d\n", kr);
		else
			port = nmsg.service.name;
	}
	mach_port_destroy(mach_task_self(), recv);
	return port;
}

void
blk_ask_size(mach_port_t port, unsigned int *rec_size, unsigned int *capacity)
{
	unsigned int		size_info[2] = { 0, 0 };
	mach_msg_type_number_t	info_cnt = 2;
	kern_return_t		kr;

	kr = device_get_status(port, DEV_GET_SIZE, (dev_status_t)size_info, &info_cnt);
	if (kr == KERN_SUCCESS && info_cnt >= 2 && size_info[1] != 0) {
		*rec_size = size_info[1];
		*capacity = size_info[0] / size_info[1];
	} else {
		/* Fallback: assume 512-byte sectors, unknown capacity */
		*rec_size = 512;
		*capacity = 0;
	}
}

struct blk_dev *
blk_dev_make(const char *name, mach_port_t port, unsigned int rec_size,
	     unsigned int capacity)
{
	struct blk_dev	*dev = (struct blk_dev *)malloc(sizeof(struct blk_dev));

	if (!dev) {
		printf("blk_open: malloc failed\n");
		return NULL;
	}
	memset(dev, 0, sizeof *dev);
	dev->bd_port = port;
	dev->bd_rec_size = rec_size;
	dev->bd_capacity = capacity;
	strncpy(dev->bd_name, name, BLK_NAME_MAX - 1);

	/* What this program links the stubs of. */
	dev->bd_has_batch = (device_write_batch != NULL);
	dev->bd_has_phys = (device_read_phys != NULL &&
			    device_write_phys != NULL);
	dev->bd_has_overwrite = (device_read_overwrite != NULL);
	return dev;
}

static struct blk_dev *
open_by_messages(mach_port_t name_server_port, const char *driver_name, int wait)
{
	mach_port_t	port = blk_find(name_server_port, driver_name, wait);
	unsigned int	rec_size, capacity;
	struct blk_dev	*dev;

	if (!MACH_PORT_VALID(port))
		return NULL;
	blk_ask_size(port, &rec_size, &capacity);
	dev = blk_dev_make(driver_name, port, rec_size, capacity);
	if (dev == NULL)
		return NULL;
	printf("blk: opened '%s' (port=%d, rec=%u, sectors=%u, "
	       "batch=%d, phys=%d, overwrite=%d)\n",
	       dev->bd_name, dev->bd_port, dev->bd_rec_size,
	       dev->bd_capacity, dev->bd_has_batch,
	       dev->bd_has_phys, dev->bd_has_overwrite);
	return dev;
}

struct blk_dev *
blk_open(mach_port_t name_server_port, const char *driver_name)
{
	return open_by_messages(name_server_port, driver_name, 1);
}

struct blk_dev *
blk_open_try(mach_port_t name_server_port, const char *driver_name)
{
	return open_by_messages(name_server_port, driver_name, 0);
}

/* ================================================================
 * blk_close
 * ================================================================ */

void
blk_close(struct blk_dev *dev)
{
	unsigned int	i;

	if (!dev)
		return;
	for (i = 0; i < dev->bd_n_lent; i++)
		free(dev->bd_lent[i].pages);
	if (dev->bd_way != NULL)
		dev->bd_way->close(dev);
	else {
		/*
		 * Issue #182: ask BDS to release the per-handle state synchronously
		 * before we drop our send right.  When bd_port is an authenticated
		 * handle this triggers ds_device_close (handle freed, receive port
		 * destroyed); for any other port (e.g. a raw discovery port) the
		 * server-side stub is a no-op.  We ignore the kr because the cleanup
		 * must proceed either way — a dead-name reply just means the server
		 * already tore the handle down.
		 */
		(void)device_close(dev->bd_port);
		mach_port_deallocate(mach_task_self(), dev->bd_port);
	}
	for (i = 0; i < dev->bd_n_cap; i++)
		dev->bd_give_back(dev->bd_cap[i]);
	free(dev);
}

/* ================================================================
 * Memory that the disk reaches by itself
 * ================================================================ */

const struct blk_lent *
blk_lent_at(const struct blk_dev *dev, vm_address_t at, vm_size_t bytes)
{
	unsigned int	i;

	for (i = 0; i < dev->bd_n_lent; i++) {
		const struct blk_lent	*l = &dev->bd_lent[i];

		if (at >= l->va && at - l->va < l->bytes
		    && bytes <= l->bytes - (at - l->va))
			return l;
	}
	return NULL;
}

/* ================================================================
 * By the block server's messages
 * ================================================================ */

/* The pages that one message of ahci_batch.defs carries, dma_sg_addr_t's bound, and what
 * goes in one message however it goes. */
#define PHYS_PAGES	32
#define BLK_PAGE	4096u
#define MESSAGE_MOST	(PHYS_PAGES * BLK_PAGE)

/*
 * Where the pages of a piece lie, if a message can name them: lent, and whole ones from
 * their start (#712).  What begins inside one -- a block of a file system whose blocks are
 * smaller -- goes by a copy: it was refused, and three such blocks of every four were read
 * by nobody.
 */
static const vm_address_t *
named(const struct blk_dev *dev, const struct blk_piece *p)
{
	const struct blk_lent	*l = dev->bd_has_phys
				     ? blk_lent_at(dev, p->at, p->bytes) : NULL;

	return l != NULL && (p->at - l->va) % BLK_PAGE == 0
	       ? l->pages + (p->at - l->va) / BLK_PAGE : NULL;
}

/* #599: every byte asked for, or an error. */
static kern_return_t
all_of_it(kern_return_t kr, vm_size_t moved, vm_size_t bytes)
{
	return kr == KERN_SUCCESS && moved != bytes ? D_IO_ERROR : kr;
}

/*
 * `n' pieces, one after the other on the disk, whose pages a message can name: PHYS_PAGES
 * at a time.  #599: a refusal is the answer.  The block server refuses a page that no
 * capability covers, and moving it another way would be around that, not through it.
 */
static kern_return_t
move_named(struct blk_dev *dev, int write, const struct blk_piece *p, unsigned int n)
{
	vm_address_t	pages[PHYS_PAGES];
	recnum_t	recnum = p->recnum;
	vm_size_t	bytes = 0, done = 0;
	unsigned int	k = 0;

	while (n > 0) {
		const vm_size_t	left = p->bytes - done;
		io_buf_len_t	moved = 0;
		kern_return_t	kr;

		pages[k++] = named(dev, p)[done / BLK_PAGE];
		bytes += left < BLK_PAGE ? left : BLK_PAGE;
		done += BLK_PAGE;
		if (done >= p->bytes) {
			p++;
			n--;
			done = 0;
		}
		if (k < PHYS_PAGES && n > 0)
			continue;
		kr = write ? device_write_phys(dev->bd_port, 0, recnum,
					       (io_buf_len_t)bytes, pages, k, &moved)
			   : device_read_phys(dev->bd_port, 0, recnum,
					      (io_buf_len_t)bytes, pages, k, &moved);
		kr = all_of_it(kr, (vm_size_t)moved, bytes);
		if (kr != KERN_SUCCESS)
			return kr;
		recnum += bytes / dev->bd_rec_size;
		bytes = 0;
		k = 0;
	}
	return KERN_SUCCESS;
}

/*
 * `n' pieces, one after the other on the disk, by a copy of all their `bytes', in memory
 * that is nobody's but this call's: what a message may carry out of line, as a page of the
 * DMA pool may not (#599).
 */
static kern_return_t
move_copied(struct blk_dev *dev, int write, const struct blk_piece *p, unsigned int n,
	    vm_size_t bytes)
{
	vm_address_t		copy = 0, at;
	mach_msg_type_number_t	got = 0;
	unsigned int		i;
	int			wrote = 0;
	kern_return_t		kr;

	if (write) {
		kr = vm_allocate(mach_task_self(), &copy, bytes, TRUE);
		if (kr != KERN_SUCCESS)
			return kr;
		for (i = 0, at = copy; i < n; at += p[i++].bytes)
			memcpy((void *)at, (const void *)p[i].at, p[i].bytes);
		kr = device_write(dev->bd_port, 0, p->recnum, (io_buf_ptr_t)copy,
				  (mach_msg_type_number_t)bytes, &wrote);
		(void) vm_deallocate(mach_task_self(), copy, bytes);
		return all_of_it(kr, (vm_size_t)wrote, bytes);
	}
	kr = device_read(dev->bd_port, 0, p->recnum, (int)bytes, (io_buf_ptr_t *)&copy,
			 &got);
	if (kr != KERN_SUCCESS)
		return kr;
	for (i = 0, at = copy; got >= bytes && i < n; at += p[i++].bytes)
		memcpy((void *)p[i].at, (const void *)at, p[i].bytes);
	if (got != 0)
		(void) vm_deallocate(mach_task_self(), copy, got);
	return got >= bytes ? KERN_SUCCESS : D_IO_ERROR;
}

/* One piece, by whichever message suits its memory: any that is not lent may be carried by
 * one as it is. */
static kern_return_t
move_alone(struct blk_dev *dev, int write, const struct blk_piece *p)
{
	mach_msg_type_number_t	got = 0;
	int			wrote = 0;
	kern_return_t		kr;

	if (named(dev, p) != NULL)
		return move_named(dev, write, p, 1);
	if (blk_lent_at(dev, p->at, p->bytes) != NULL
	    || (!write && !dev->bd_has_overwrite))
		return move_copied(dev, write, p, 1, p->bytes);
	if (write) {
		kr = device_write(dev->bd_port, 0, p->recnum, (io_buf_ptr_t)p->at,
				  (mach_msg_type_number_t)p->bytes, &wrote);
		return all_of_it(kr, (vm_size_t)wrote, p->bytes);
	}
	kr = device_read_overwrite(dev->bd_port, 0, p->recnum, (io_buf_len_t)p->bytes,
				   p->at, &got);
	return all_of_it(kr, got, p->bytes);
}

/*
 * The pieces one message after the other, those in a row on the disk together: a message
 * costs what it costs whatever it carries.  A row that failed is asked again piece by
 * piece, for what is wrong with one is not wrong with the others.
 */
static void
move_by_messages(struct blk_dev *dev, int write, struct blk_piece *p, unsigned int count)
{
	unsigned int	i, n;

	for (; count > 0; p += n, count -= n) {
		vm_size_t	bytes = p->bytes;
		int		by_name = named(dev, p) != NULL;
		kern_return_t	kr = KERN_FAILURE;

		for (n = 1; n < count; bytes += p[n++].bytes) {
			if (p[n].recnum != p[n - 1].recnum
					   + p[n - 1].bytes / dev->bd_rec_size
			    || bytes + p[n].bytes > MESSAGE_MOST)
				break;
			/* Whole pages, but for the last. */
			by_name = by_name && named(dev, &p[n]) != NULL
				  && p[n - 1].bytes % BLK_PAGE == 0;
		}
		if (n > 1)
			kr = by_name ? move_named(dev, write, p, n)
				     : move_copied(dev, write, p, n, bytes);
		for (i = 0; i < n; i++)
			p[i].kr = kr == KERN_SUCCESS ? kr
						     : move_alone(dev, write, &p[i]);
	}
}

/* ================================================================
 * By either
 * ================================================================ */

unsigned int
blk_move(struct blk_dev *dev, int write, struct blk_piece *p, unsigned int count)
{
	unsigned int	i, failed = 0;

	if (dev->bd_way != NULL)
		dev->bd_way->move(dev, write, p, count);
	else
		move_by_messages(dev, write, p, count);
	for (i = 0; i < count; i++)
		failed += p[i].kr != KERN_SUCCESS;
	return failed;
}

static kern_return_t
move_one(struct blk_dev *dev, int write, recnum_t recnum, vm_address_t at,
	 vm_size_t bytes)
{
	struct blk_piece	p = { recnum, at, bytes, KERN_FAILURE };

	(void)blk_move(dev, write, &p, 1);
	return p.kr;
}

kern_return_t
blk_read(struct blk_dev *dev,
	 recnum_t recnum,
	 io_buf_len_t bytes_wanted,
	 io_buf_ptr_t *data,
	 mach_msg_type_number_t *bytes_read)
{
	vm_address_t	at = 0;
	kern_return_t	kr;

	if (dev->bd_way == NULL)
		return device_read(dev->bd_port, 0, recnum,
				   (int)bytes_wanted,
				   data, bytes_read);
	*bytes_read = 0;
	kr = vm_allocate(mach_task_self(), &at, bytes_wanted, TRUE);
	if (kr != KERN_SUCCESS)
		return kr;
	kr = move_one(dev, 0, recnum, at, bytes_wanted);
	if (kr != KERN_SUCCESS) {
		(void) vm_deallocate(mach_task_self(), at, bytes_wanted);
		return kr;
	}
	*data = (io_buf_ptr_t)at;
	*bytes_read = (mach_msg_type_number_t)bytes_wanted;
	return KERN_SUCCESS;
}

kern_return_t
blk_write(struct blk_dev *dev,
	  recnum_t recnum,
	  io_buf_ptr_t data,
	  mach_msg_type_number_t data_count,
	  io_buf_len_t *bytes_written)
{
	const kern_return_t	kr = move_one(dev, 1, recnum, (vm_address_t)data,
					      data_count);

	*bytes_written = kr == KERN_SUCCESS ? (io_buf_len_t)data_count : 0;
	return kr;
}

kern_return_t
blk_read_overwrite(struct blk_dev *dev,
		   recnum_t recnum,
		   io_buf_len_t bytes_wanted,
		   vm_offset_t buffer,
		   mach_msg_type_number_t *bytes_read)
{
	const kern_return_t	kr = move_one(dev, 0, recnum, buffer, bytes_wanted);

	*bytes_read = kr == KERN_SUCCESS ? (mach_msg_type_number_t)bytes_wanted : 0;
	return kr;
}

kern_return_t
blk_flush(struct blk_dev *dev)
{
	return dev->bd_way != NULL ? dev->bd_way->flush(dev) : KERN_SUCCESS;
}

/* ================================================================
 * Batch write
 * ================================================================ */

static kern_return_t
blk_write_batch_fallback(struct blk_dev *dev,
			 recnum_t *recnums,
			 io_buf_ptr_t *data_bufs,
			 mach_msg_type_number_t *data_sizes,
			 unsigned int count,
			 io_buf_len_t *total_written)
{
	unsigned int i;
	io_buf_len_t written;
	io_buf_len_t total = 0;
	kern_return_t kr;

	for (i = 0; i < count; i++) {
		kr = device_write(dev->bd_port, 0, recnums[i],
				  data_bufs[i], data_sizes[i],
				  (int *)&written);
		if (kr != KERN_SUCCESS)
			return kr;
		total += written;
	}
	*total_written = total;
	return KERN_SUCCESS;
}

kern_return_t
blk_write_batch(struct blk_dev *dev,
		recnum_t *recnums,
		io_buf_ptr_t *data_bufs,
		mach_msg_type_number_t *data_sizes,
		unsigned int count,
		io_buf_len_t *total_written)
{
	if (dev->bd_way != NULL) {
		struct blk_piece	p[count];
		unsigned int		i;

		*total_written = 0;
		for (i = 0; i < count; i++)
			p[i] = (struct blk_piece){ recnums[i], (vm_address_t)
				data_bufs[i], data_sizes[i], KERN_SUCCESS };
		dev->bd_way->move(dev, 1, p, count);
		for (i = 0; i < count; i++) {
			if (p[i].kr != KERN_SUCCESS)
				return p[i].kr;
			*total_written += data_sizes[i];
		}
		return KERN_SUCCESS;
	}
	if (dev->bd_has_batch && count > 1) {
		/* Build concatenated buffer and size array for the
		 * batch RPC.  The MIG stub expects:
		 *   recnums[]  — array of sector numbers
		 *   sizes[]    — array of per-block sizes (unsigned int)
		 *   data       — concatenated block data
		 */
		vm_size_t total_size = 0;
		unsigned int i;
		unsigned int sizes[count];
		vm_offset_t concat;
		vm_offset_t off;
		kern_return_t kr;

		for (i = 0; i < count; i++) {
			sizes[i] = data_sizes[i];
			total_size += data_sizes[i];
		}

		kr = vm_allocate(mach_task_self(), &concat,
				 total_size, TRUE);
		if (kr == KERN_SUCCESS) {
			off = 0;
			for (i = 0; i < count; i++) {
				memcpy((void *)(concat + off),
				       (void *)data_bufs[i], data_sizes[i]);
				off += data_sizes[i];
			}

			kr = device_write_batch(dev->bd_port, 0,
						recnums, count,
						sizes, count,
						(io_buf_ptr_t)concat,
						(mach_msg_type_number_t)total_size,
						total_written);

			vm_deallocate(mach_task_self(), concat, total_size);
			return kr;
		}
		/* vm_allocate failed — fall through to per-block writes */
	}

	return blk_write_batch_fallback(dev, recnums, data_bufs, data_sizes,
					count, total_written);
}

/* ================================================================
 * Property accessors
 * ================================================================ */

mach_port_t
blk_port(struct blk_dev *dev)
{
	return dev->bd_port;
}

void
blk_set_port(struct blk_dev *dev, mach_port_t new_port)
{
	if (!dev || new_port == MACH_PORT_NULL || new_port == dev->bd_port)
		return;
	mach_port_deallocate(mach_task_self(), dev->bd_port);
	dev->bd_port = new_port;
}

unsigned int
blk_rec_size(struct blk_dev *dev)
{
	return dev->bd_rec_size;
}

int
blk_read_only(const struct blk_dev *dev)
{
	return dev->bd_read_only;
}

unsigned int
blk_capacity_sectors(struct blk_dev *dev)
{
	return dev->bd_capacity;
}

const char *
blk_driver_name(struct blk_dev *dev)
{
	return dev->bd_name;
}

int
blk_has_batch(struct blk_dev *dev)
{
	return dev->bd_way != NULL || dev->bd_has_batch;
}
