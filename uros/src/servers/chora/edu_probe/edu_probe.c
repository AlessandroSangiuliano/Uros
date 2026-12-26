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
 * edu_probe -- a test module of chora, for QEMU's educational device: it maps
 * a region, takes one interrupt by message (#977), and moves a buffer through
 * the device and back by DMA (#978).
 *
 * edu (vendor 1234h, device 11e8h, docs/specs/edu.rst in QEMU 11.1.2) has MSI
 * with one message and no MSI-X table, which is why it is here: a device of
 * the kind that took its INTx line before #977, and on q35 could not even do
 * that, since libdriver takes no line above 15.  Written to its register 60h,
 * it raises an interrupt and keeps the value in its status, 24h, until the
 * value is written to 64h -- which the handler does, as edu.rst says a driver
 * using MSI must.
 *
 * It also has a buffer of its own, 4096 bytes at 40000h of its address space,
 * and a DMA engine that copies between that buffer and an address of the
 * machine's: told a source, a destination, a count and a direction, it moves
 * the bytes 100 ms later by its clock, then raises 100h.  That is the round
 * trip below: a pattern from a buffer of driver_dma_alloc() into the device,
 * the buffer zeroed, and the device's copy back into it -- so a byte that
 * reads right came through the device, at the address libdriver gave.
 *
 * So: the device's first region mapped; the interrupt asked of libdriver,
 * which must be a message; 977h raised; up to a second for the handler; the
 * device told to read memory of the machine's before it has been given any,
 * which has to be refused where the machine confines it (#610), and nothing of
 * it be in the device's buffer once it has one to show that in (#1179); the
 * round trip at the device's whole reach; the device's reach declared as
 * edu's default 28 bits, and the round trip again, through an address the
 * kernel must place below them (#417); then the reach declared as 20 bits,
 * where neither memory nor addresses are free, and a buffer that must be
 * refused -- the system going on after it (#821).  chora said the claim, and
 * this says the rest.
 *
 * ⚠️ A test module: what it was asked to see and did not is a WRONG.
 */

#include "libdriver.h"
#include "chora_module.h"

#include <mach.h>
#include <mach/thread_switch.h>
#include <sys/timers.h>			/* #1009: getclock(), the waits */
#include <stdio.h>			/* snprintf */

#define EDU_INTR_STATUS		0x24u
#define EDU_INTR_RAISE		0x60u
#define EDU_INTR_ACK		0x64u
#define EDU_INTR_VALUE		0x977u

/* The DMA engine's registers, eight bytes wide (edu.rst). */
#define EDU_DMA_SRC		0x80u
#define EDU_DMA_DST		0x88u
#define EDU_DMA_COUNT		0x90u
#define EDU_DMA_CMD		0x98u
#define EDU_DMA_RUN		0x1u
#define EDU_DMA_TO_RAM		0x2u		/* 0: from the machine's memory */
#define EDU_DMA_RAISE		0x4u
#define EDU_DMA_DONE		0x100u		/* the status it raises */

/*
 * Memory of the machine's that is given to no device, the kernel's own image:
 * read by the device into its buffer, where it stays, before the device has
 * been given anything (#610).
 */
#define EDU_NOT_GIVEN		0x100000u

#define EDU_BUF			0x40000u	/* in the device's own space */
#define EDU_BUF_BYTES		4096u

/*
 * What edu's DMA reaches.  Its default is 28 bits, for students to honour; the
 * harness gives it all 64 (run-x86_64.sh's --edu), so that the first round
 * trip, at the whole reach libdriver starts a device with, can go through an
 * IOVA from 4 GiB up (IOMMU_IOVA_BASE).  edu has no register that says, so
 * that is the harness's word.  ⚠️ Booted without it, edu cuts every address to
 * 28 bits: an IOVA becomes one its domain never granted, and the round trip
 * faults and says WRONG; a physical address above 256 MiB would become
 * someone else's memory.
 *
 * Then the reach is declared as edu's default, and the kernel must place the
 * address below it (#417); and as 20 bits, 1 MiB, below which the kernel
 * hands out no memory -- the first megabyte is the firmware's, under
 * bootmem.c's low water mark -- and the low IOVA window does not begin.
 */
#define EDU_DMA_REACH_DEFAULT	((1ULL << 28) - 1)
#define EDU_DMA_REACH_NONE	((1ULL << 20) - 1)

#define PROBE_WAIT_MS		2000		/* two seconds, by the clock */
#define DMA_WAIT_MS		6000		/* six seconds, by the clock */

/*
 * #1009: whether the wait has had its chances, ms / 10 waits of 10 ms and ms
 * of the clock since t0, both, with the milliseconds read in *took.  What it
 * waits for is the interrupt thread's to do, and a loaded processor stretches
 * the waits: the clock alone gives up on a thread that has not run, as
 * uart.so's transmit ring did (#1009, 28/11).  The waits were all of it, 100
 * and 300 of 10 ms, and from 963ca2cc each lasted 20: "in a second" and "in
 * 3 s" were two and six, and missed in no merge test.  Since #1025 a wait of
 * 10 ms lasts 10, so the two and six seconds are asked.  A clock refused
 * counts the waits, as before.
 */
static int
probe_over(const struct timespec *t0, int *clocked, int waits, int ms,
	   long *took)
{
	struct timespec	t;

	if (*clocked && getclock(TIMEOFDAY, &t) == 0)
		*took = (long)(t.tv_sec - t0->tv_sec) * 1000 +
			(t.tv_nsec - t0->tv_nsec) / 1000000;
	else {
		*clocked = 0;	/* what *took is, for the line */
		*took = (long)waits * 10;
	}
	return waits >= ms / 10 && *took >= ms;
}

static volatile uint32_t	*regs;
static volatile uint64_t	*regs64;	/* the same, by eight bytes */
static volatile int		rang;
static volatile uint32_t	rang_status;

/* On the interrupt thread: what was raised, read and acknowledged. */
static void
edu_interrupt(struct driver *d, void *arg)
{
	(void)d;
	(void)arg;
	rang_status = regs[EDU_INTR_STATUS / 4];
	regs[EDU_INTR_ACK / 4] = rang_status;
	rang++;
}

/* Byte `i' of the round trip's pattern: no two blocks of 256 bytes alike. */
static uint8_t
edu_pattern(unsigned int i)
{
	return (uint8_t)(i ^ (i >> 8) ^ 0xA5u);
}

/*
 * One transfer of the device's whole buffer, and the interrupt that says it
 * is done: 0, or -1 with a line.  ⚠️ On -1 the device may be moving the bytes
 * still, and the caller keeps the buffer rather than give back memory a
 * device may yet write.
 */
static int
edu_dma(struct driver *d, uint64_t src, uint64_t dst, uint32_t cmd)
{
	int	before = rang;
	int	i, clocked;
	struct timespec	t0;
	long	took = 0;

	regs64[EDU_DMA_SRC / 8] = src;
	regs64[EDU_DMA_DST / 8] = dst;
	regs64[EDU_DMA_COUNT / 8] = EDU_BUF_BYTES;
	regs64[EDU_DMA_CMD / 8] = cmd | EDU_DMA_RUN | EDU_DMA_RAISE;

	clocked = getclock(TIMEOFDAY, &t0) == 0;
	for (i = 0;
	     rang == before && !probe_over(&t0, &clocked, i, DMA_WAIT_MS, &took);
	     i++)
		(void)thread_switch(MACH_PORT_NULL, SWITCH_OPTION_WAIT, 10);

	if (rang == before) {
		driver_log(d, "WRONG -- told to move %u bytes from 0x%llx to "
			   "0x%llx, the device raised nothing in %d waits and "
			   "%ld ms %s", EDU_BUF_BYTES, (unsigned long long)src,
			   (unsigned long long)dst, i, took, clocked ?
			   "of the clock" : "counted, the clock refused");
		return -1;
	}
	if ((rang_status & EDU_DMA_DONE) == 0) {
		driver_log(d, "WRONG -- told to move %u bytes from 0x%llx to "
			   "0x%llx, the device raised 0x%x, not 0x%x",
			   EDU_BUF_BYTES, (unsigned long long)src,
			   (unsigned long long)dst, (unsigned)rang_status,
			   EDU_DMA_DONE);
		return -1;
	}
	return 0;
}

/*
 * #1181: how often what the kernel could not say is asked again.
 *
 * An engine keeps so many refusals until they are read, QEMU's Intel one a
 * single one, and any device's take the place: with another edu beside this
 * one, reading what it was not given in the same moment, one of the two
 * refusals went uncounted, and the kernel says that it may have.  The wait
 * grows, and by more for the one of the two that is function 1, so that they
 * come apart.
 */
#define EDU_ASKS	16

static void
edu_wait_to_ask(const struct driver *d, int asked)
{
	if (asked != 0)
		(void)thread_switch(MACH_PORT_NULL, SWITCH_OPTION_WAIT,
				    asked * (10 + 7 * (int)d->func));
}

/*
 * What the kernel says of the device's DMA between two readings, as the end
 * of a line: `said' is for the ones that carry numbers.
 */
static const char *
edu_refusals(const struct driver_dma_faults *before,
	     const struct driver_dma_faults *after, char *said, size_t len)
{
	switch (driver_dma_verdict(before, after)) {
	case DRIVER_DMA_NOT_CONFINED:
		return "on a device nothing confines";
	case DRIVER_DMA_NOT_REFUSED:
		return "and the kernel refused none of it";
	case DRIVER_DMA_REFUSED:
		(void)snprintf(said, len, "and the kernel refused it %u times, "
			       "the last at 0x%llx",
			       (unsigned)(after->count - before->count),
			       (unsigned long long)after->address);
		return said;
	case DRIVER_DMA_UNKNOWN:
		break;
	}
	(void)snprintf(said, len, "and the kernel cannot say what it refused: "
		       "%u refusals may have gone uncounted",
		       (unsigned)(after->lost - before->lost));
	return said;
}

/*
 * #1179: whether what was refused in between was another edu's, one behind the
 * same bridge: an engine cannot tell the two apart, and counts for both.  Told by
 * the address, which none but edu_reads_what_it_has_not() asks for.
 */
static int
edu_anothers(enum driver_dma_verdict verdict,
	     const struct driver_dma_faults *after)
{
	return verdict == DRIVER_DMA_REFUSED && after->address == EDU_NOT_GIVEN;
}

/*
 * The round trip: the pattern into the device's buffer from one of
 * driver_dma_alloc()'s, that buffer zeroed, and the device's copy back into
 * it.  Every byte must read as it was written, and where the machine confines
 * the device the kernel must have refused none of its DMA: read once the
 * buffer is granted, when the device has its domain, and once both halves are
 * done.  Where it cannot say, or says it of another edu, the trip is made again
 * (#1181, #1179).
 *
 * With `came', first how many bytes that are not zero the device's buffer has
 * already, copied out into the memory it was just given (#1179).
 */
static int
edu_round_trip(struct driver *d, const char *within, unsigned int *came)
{
	struct driver_dma		buf;
	struct driver_dma_faults	before, after;
	enum driver_dma_verdict		verdict;
	volatile uint8_t		*p;
	kern_return_t			kr;
	unsigned int			i, wrong = 0, first = 0;
	int				asked;
	char				said[96];

	kr = driver_dma_alloc(d, EDU_BUF_BYTES, &buf);
	if (kr != KERN_SUCCESS) {
		driver_log(d, "WRONG -- no DMA buffer of %u bytes%s: 0x%x",
			   EDU_BUF_BYTES, within, kr);
		return -1;
	}
	p = (volatile uint8_t *)buf.va;

	if (came != NULL) {
		if (edu_dma(d, EDU_BUF, buf.device_addr, EDU_DMA_TO_RAM) != 0)
			return -1;
		for (i = 0, *came = 0; i < EDU_BUF_BYTES; i++)
			*came += p[i] != 0;
	}

	for (asked = 0, verdict = DRIVER_DMA_UNKNOWN;
	     asked < EDU_ASKS && (verdict == DRIVER_DMA_UNKNOWN ||
				  edu_anothers(verdict, &after)) && wrong == 0;
	     asked++) {
		edu_wait_to_ask(d, asked);
		if (driver_dma_faults(d, &before) != KERN_SUCCESS) {
			driver_log(d, "WRONG -- no reading of the device's "
				   "refused DMA to compare with");
			driver_dma_free(d, &buf);
			return -1;
		}

		for (i = 0; i < EDU_BUF_BYTES; i++)
			p[i] = edu_pattern(i);
		if (edu_dma(d, buf.device_addr, EDU_BUF, 0) != 0)
			return -1;

		for (i = 0; i < EDU_BUF_BYTES; i++)
			p[i] = 0;
		if (edu_dma(d, EDU_BUF, buf.device_addr, EDU_DMA_TO_RAM) != 0)
			return -1;

		if (driver_dma_faults(d, &after) != KERN_SUCCESS) {
			driver_log(d, "WRONG -- no reading of the device's "
				   "refused DMA after the round trip");
			driver_dma_free(d, &buf);
			return -1;
		}
		verdict = driver_dma_verdict(&before, &after);

		for (i = 0; i < EDU_BUF_BYTES; i++)
			if (p[i] != edu_pattern(i) && wrong++ == 0)
				first = i;
	}
	if (wrong != 0) {
		driver_log(d, "WRONG -- a DMA round trip of %u bytes through the "
			   "device's buffer%s, at device address 0x%llx: %u "
			   "bytes came back different, the first at %u, 0x%02x "
			   "for 0x%02x, %s", EDU_BUF_BYTES, within,
			   (unsigned long long)buf.device_addr, wrong, first,
			   (unsigned)p[first], (unsigned)edu_pattern(first),
			   edu_refusals(&before, &after, said, sizeof said));
		driver_dma_free(d, &buf);
		return -1;
	}
	if (verdict == DRIVER_DMA_REFUSED || verdict == DRIVER_DMA_UNKNOWN) {
		driver_log(d, "WRONG -- a DMA round trip of %u bytes through the "
			   "device's buffer%s, at device address 0x%llx: every "
			   "byte came back, %s", EDU_BUF_BYTES, within,
			   (unsigned long long)buf.device_addr,
			   edu_refusals(&before, &after, said, sizeof said));
		driver_dma_free(d, &buf);
		return -1;
	}
	driver_log(d, "a DMA round trip of %u bytes through the device's "
		   "buffer%s, at device address 0x%llx: every byte came back, "
		   "%s", EDU_BUF_BYTES, within,
		   (unsigned long long)buf.device_addr,
		   edu_refusals(&before, &after, said, sizeof said));
	driver_dma_free(d, &buf);
	return 0;
}

/*
 * #610: the device told to read what it was not given, before it is given
 * anything: from its claim on it is to reach nothing, and it reached all of
 * memory until its first buffer.  Whether anything confines it is known once it
 * has had one, so the verdict is judged there, edu_was_closed().
 */
static int
edu_reads_what_it_has_not(struct driver *d, enum driver_dma_verdict *verdict)
{
	struct driver_dma_faults	before, after;
	int				asked;

	*verdict = DRIVER_DMA_UNKNOWN;
	for (asked = 0; asked < EDU_ASKS && *verdict == DRIVER_DMA_UNKNOWN;
	     asked++) {
		edu_wait_to_ask(d, asked);
		if (driver_dma_faults(d, &before) != KERN_SUCCESS)
			return -1;
		if (edu_dma(d, EDU_NOT_GIVEN, EDU_BUF, 0) != 0)
			return -1;
		if (driver_dma_faults(d, &after) != KERN_SUCCESS)
			return -1;
		*verdict = driver_dma_verdict(&before, &after);
	}
	return 0;
}

/*
 * What came of it is asked of the device as well as of the kernel (#1179): its
 * buffer, zero until then, holds what it read.  Behind a PCI Express to PCI
 * bridge QEMU's AMD engine writes a refusal down as another device's, by its
 * device and function alone (hw/i386/amd_iommu.c, 11.1.3): there the kernel knows
 * of none, and the buffer says it.
 */
static int
edu_was_closed(struct driver *d, enum driver_dma_verdict verdict,
	       unsigned int came)
{
	struct driver_dma_faults	now;

	if (driver_dma_faults(d, &now) != KERN_SUCCESS)
		return -1;
	if (!now.confined) {
		driver_log(d, "a read of memory it was not given -- NOT ASKED, "
			   "nothing confines the device here (#610)");
		return 0;
	}
	if (came != 0) {
		driver_log(d, "WRONG -- before its first buffer the device was "
			   "told to read memory at 0x%x, and %s: %u bytes of it "
			   "came (#610)", EDU_NOT_GIVEN,
			   verdict == DRIVER_DMA_REFUSED
			   ? "the kernel says that it refused it"
			   : "nothing refused it", came);
		return -1;
	}
	if (verdict != DRIVER_DMA_REFUSED) {
		driver_log(d, "before its first buffer the device was told to "
			   "read memory at 0x%x, and nothing of it came, but the "
			   "kernel knows of no refusal of this device's (#1179)",
			   EDU_NOT_GIVEN);
		return 0;
	}
	driver_log(d, "before its first buffer the device was told to read "
		   "memory at 0x%x, and was refused it (#610)", EDU_NOT_GIVEN);
	return 0;
}

/*
 * The reach declared (#417): edu's default 28 bits, and the round trip again,
 * through an address the kernel placed below them -- from the low IOVA window
 * where the machine translates, memory below 256 MiB where it does not; then
 * 20 bits, below which no memory is free and the low window does not begin,
 * and a buffer that must be refused, and one within 28 bits given after it.
 * That refusal is the kernel's to make,
 * not libdriver's: libdriver's own line, that the kernel placed a buffer past
 * the reach, would be the kernel's promise broken, and the merge test asks
 * for its absence.
 */
static int
edu_reaches(struct driver *d)
{
	struct driver_dma	buf;
	kern_return_t		kr;

	if (driver_dma_reach(d, EDU_DMA_REACH_DEFAULT) != KERN_SUCCESS) {
		driver_log(d, "WRONG -- the device's reach, edu's default 28 "
			   "bits, was not taken");
		return -1;
	}
	if (edu_round_trip(d, " within edu's default 28 bits", NULL) != 0)
		return -1;

	if (driver_dma_reach(d, EDU_DMA_REACH_NONE) != KERN_SUCCESS) {
		driver_log(d, "WRONG -- the device's reach, 20 bits, was not "
			   "taken");
		return -1;
	}
	kr = driver_dma_alloc(d, EDU_BUF_BYTES, &buf);
	if (kr == KERN_SUCCESS) {
		driver_log(d, "WRONG -- a DMA buffer within 20 bits, where "
			   "nothing is free: given, at device address 0x%llx",
			   (unsigned long long)buf.device_addr);
		driver_dma_free(d, &buf);
		return -1;
	}
	driver_log(d, "a DMA buffer within 20 bits, where nothing is free: "
		   "refused, 0x%x", kr);

	/*
	 * #821: and the allocator answers after the refusal.  The refusal used
	 * to keep the page queues' lock, and the boot ended no worse for it,
	 * since nothing after this asked for it: this does, through the same
	 * path, and would wait for ever.
	 */
	if (driver_dma_reach(d, EDU_DMA_REACH_DEFAULT) != KERN_SUCCESS)
		return -1;
	kr = driver_dma_alloc(d, EDU_BUF_BYTES, &buf);
	if (kr != KERN_SUCCESS) {
		driver_log(d, "WRONG -- after that refusal, no DMA buffer within "
			   "28 bits: 0x%x", kr);
		return -1;
	}
	driver_log(d, "after it, a DMA buffer within 28 bits again: given, at "
		   "device address 0x%llx", (unsigned long long)buf.device_addr);
	driver_dma_free(d, &buf);
	return 0;
}

static int
edu_attach(struct driver *d)
{
	volatile void	*va = NULL;
	vm_size_t	size = 0;
	kern_return_t	kr;
	int		i, clocked;
	struct timespec	t0;
	long		took = 0;
	enum driver_dma_verdict	early;
	unsigned int	came = 0;

	kr = driver_map_region(d, 0, &va, &size);
	if (kr != KERN_SUCCESS) {
		driver_log(d, "WRONG -- region 0, the registers, would not map: "
			   "0x%x", kr);
		return -1;
	}
	regs = (volatile uint32_t *)va;
	regs64 = (volatile uint64_t *)va;
	driver_log(d, "mapped region 0, %lu bytes at 0x%lx", (unsigned long)size,
		   (unsigned long)(vm_address_t)va);

	kr = driver_interrupt(d, edu_interrupt, NULL);
	if (kr != KERN_SUCCESS) {
		driver_log(d, "WRONG -- no interrupt to take: 0x%x", kr);
		return -1;
	}
	if (!d->irq_message) {
		driver_log(d, "WRONG -- given INTx line %u, where its MSI was a "
			   "message to take", (unsigned)d->irq_slot);
		return -1;
	}

	regs[EDU_INTR_RAISE / 4] = EDU_INTR_VALUE;
	clocked = getclock(TIMEOFDAY, &t0) == 0;
	for (i = 0;
	     rang == 0 && !probe_over(&t0, &clocked, i, PROBE_WAIT_MS, &took);
	     i++)
		(void)thread_switch(MACH_PORT_NULL, SWITCH_OPTION_WAIT, 10);

	if (rang == 0) {
		driver_log(d, "WRONG -- told to raise 0x%x, the device sent "
			   "nothing in %d waits and %ld ms %s to message slot "
			   "%u", EDU_INTR_VALUE, i, took, clocked ? "of the "
			   "clock" : "counted, the clock refused",
			   (unsigned)d->irq_slot);
		return -1;
	}
	driver_log(d, "took an interrupt, message slot %u, status 0x%x",
		   (unsigned)d->irq_slot, (unsigned)rang_status);

	if (edu_reads_what_it_has_not(d, &early) != 0)
		return -1;
	if (edu_round_trip(d, "", &came) != 0)
		return -1;
	if (edu_was_closed(d, early, came) != 0)
		return -1;
	return edu_reaches(d);
}

/* edu, vendor 1234h and device 11e8h, and nothing else (#964). */
CHORA_DRIVES(CHORA_DRIVES_PCI_ID(0x1234, 0x11e8));

/*
 * The module's name, and the symbol of its operations after it, which chora
 * looks up as <name>_chora_ops (#964).  The build compiles this file twice:
 * as edu_probe, in the bundle's pool misc, and as edu_next, on the disk and in
 * no pool, which chora_test hands the HAL to update edu's driver with -- a
 * module of another name, for the same device.
 */
#ifndef EDU_MODULE
#define EDU_MODULE	edu_probe
#endif
#define EDU_NAME_(m)	#m
#define EDU_NAME(m)	EDU_NAME_(m)
#define EDU_OPS_(m)	m##_chora_ops
#define EDU_OPS(m)	EDU_OPS_(m)

const struct chora_module_ops EDU_OPS(EDU_MODULE) = {
	.name	= EDU_NAME(EDU_MODULE),
	.attach	= edu_attach,
};
