/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 */

/*
 * disk_use.c -- what a test of chora's disks uses one by: disk_use.h says what.
 */

#include "disk_use.h"

#include <mach.h>
#include <mach/clock.h>
#include <mach/clock_types.h>
#include <mach/mach_host.h>
#include <mach/mach_traps.h>		/* mach_host_self() */
#include <mach/thread_switch.h>
#include <string.h>

#include "device_master.h"

#define PAGE	4096u

mach_port_t	master;

int64_t
now_us(void)
{
	static mach_port_t	clk;
	tvalspec_t		t = { 0, 0 };

	if (clk == MACH_PORT_NULL)
		(void) host_get_clock_service(mach_host_self(), URMACH_CAP_CLOCK, &clk);
	(void) clock_get_time(clk, &t);
	return (int64_t)t.tv_sec * 1000000 + t.tv_nsec / 1000;
}

void
rest(int ms)
{
	(void) thread_switch(MACH_PORT_NULL, SWITCH_OPTION_WAIT, ms);
}

kern_return_t
buffer_get(struct buffer *b, unsigned int pages)
{
	vm_address_t		kva = 0, uva = 0, *list = NULL;
	mach_msg_type_number_t	n = 0;
	kern_return_t		kr;

	memset(b, 0, sizeof *b);
	kr = device_dma_alloc_sg(master, DEVICE_DMA_NO_BDF, pages, mach_task_self(),
				 &kva, &uva, &list, &n, &b->region);
	if (kr != KERN_SUCCESS)
		return kr;
	b->va = (uint8_t *)uva;
	b->kva = kva;
	b->size = pages * PAGE;
	b->at = list[0];
	(void) vm_deallocate(mach_task_self(), (vm_address_t)list, n * sizeof *list);
	return KERN_SUCCESS;
}

kern_return_t
buffer_put(struct buffer *b)
{
	kern_return_t	kr = KERN_SUCCESS;

	if (b->kva != 0)
		kr = device_dma_free(master, DEVICE_DMA_NO_BDF, b->kva, b->size);
	b->kva = 0;
	return kr;
}

kern_return_t
use(mach_port_t window, unsigned int depth, unsigned int pages, struct used *u)
{
	kern_return_t	kr;

	memset(u, 0, sizeof *u);
	kr = blk_queue_open(window, depth, &u->q);
	if (kr != KERN_SUCCESS)
		return kr;
	kr = buffer_get(&u->b, pages);
	if (kr == KERN_SUCCESS)
		kr = blk_queue_lend(u->q, u->b.region, &u->number);
	return kr;
}

void
let_go(struct used *u)
{
	if (u->q != NULL)
		blk_queue_close(u->q);
	(void) buffer_put(&u->b);
	u->q = NULL;
}

/* One request, waited for. */
kern_return_t
one(struct used *u, uint32_t op, uint64_t block, uint32_t bytes, uint64_t offset)
{
	struct blk_request	r = { .op = op, .buffer = u->number, .offset = offset,
				      .block = block, .bytes = bytes };
	struct blk_request	*it = &r;
	kern_return_t		kr = blk_carry_out(u->q, &it, 1);

	return kr == KERN_SUCCESS ? r.kr : kr;
}
