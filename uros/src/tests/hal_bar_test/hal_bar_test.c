/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 *
 * What the HAL says about a device's regions, and whether it can be reached
 * when the device sits above four gigabytes (#427).
 *
 * ── Two halves, and only one of them needs a special machine ──────────
 *
 * The SIZES run on every boot.  A region's size is not a field anywhere in
 * configuration space -- it is measured, by writing all ones into the BAR and
 * reading back which bits the device refused -- so a size that arrives here at
 * all is evidence the measurement happened.  That a hal_rescan does not make
 * it again the sizes cannot say, since a probe puts back what it wrote: the
 * HAL counts its writes, and is asked for the count before and after (#1125).
 * ⚠️ That second one matters more than it looks: the probe writes to the
 * device, and hal_rescan is a public RPC, which i386's block server calls on
 * every boot.  A probe on that path would disable the decoding of a disk that
 * is in use.
 *
 * The HIGH half needs a device placed above four gigabytes, and no board these
 * suites boot on puts one there by itself.  It is provided deliberately:
 *
 *	scripts/run-x86_64.sh --q35 --high-bar --entry 14 120
 *
 * which adds QEMU's ivshmem-plain with two gigabytes of memory, a file of the
 * host's (scripts/high-bar-image.py); the merge test has a row for it (#1125).
 *
 * 🔑 THAT CONFIGURATION FORCES THE PLACEMENT RATHER THAN HOPING FOR IT.  The
 * 32-bit PCI hole on these boards is about two gigabytes wide with several
 * devices already in it, so a two-gigabyte prefetchable BAR cannot fit under
 * four gigabytes and the firmware has nowhere to put it but above.  A test
 * that merely waited to be unlucky would pass with the defect intact -- which
 * is the shape the whole issue is written around.
 *
 * ⚠️ When that device is absent this program says so, by name, in the word
 * run-x86_64.sh counts, NOT ASKED (#563), and reports the arms it did run.  It
 * does not report "skipped": a check that can quietly decline to check is how
 * a red line stops being read.
 *
 * ── What the arms are written to catch ────────────────────────────────
 *
 * Every one of them fails with a wrong ANSWER rather than with a crash.  A
 * 64-bit BAR read as two 32-bit ones yields a plausible address and a
 * plausible extra region; a size computed by complementing a read-back yields
 * four gigabytes for a thirty-two byte port range; a physical address
 * truncated to 32 bits yields a mapping that WORKS, of the wrong memory, until
 * the low four gigabytes are busy.  None of the three announces itself.
 *
 * 🔴 AND THE THIRD COULD PASS [11] AND [12] UNTIL #1125: they wrote a pattern
 * through the mapping and read it back, which any memory does.  What tells the
 * device's memory from another is what somebody else put there: the host marks
 * the card's first and last page before the boot, and the two arms read the
 * marks.
 */

#include <stdio.h>
#include <string.h>
#include <mach.h>
#include <mach/bootstrap.h>
#include <mach/cap_types.h>
#include <sa_mach.h>
#include <mach_init.h>			/* name_server_port */
#include <servers/netname_wait.h>
#include <libcap.h>			/* cap_request() */
#include "hal_server.h"			/* struct hal_device_info */
#include "hal.h"			/* the user half of hal.defs */
#include "device_master.h"		/* device_claim, device_mmio_map */

#define MAX_DEVS	HAL_MAX_DEVICES
#define HAL_THERE_MS	30000u		/* for the HAL to check in */

/*
 * The card of run-x86_64.sh --high-bar: QEMU's ivshmem (1af4:1110), of two
 * gigabytes, and the mark at the start of its first page and of its last, the
 * page's own place in the card's memory behind the two numbers
 * (scripts/high-bar-image.py).  The size is asked too, --edu-pair putting an
 * ivshmem on the board that nobody marks.
 */
#define	HIGH_BAR_CARD	0x11101AF4u
#define	HIGH_BAR_SIZE	0x80000000ull
#define	HIGH_BAR_MARK_0	0x534F5255u	/* "UROS" */
#define	HIGH_BAR_MARK_1	1125u

static struct hal_device_info	before[MAX_DEVS];
static struct hal_device_info	after[MAX_DEVS];

/*
 * ⚠️ Not `host_port' and `device_port'.  hal_server.h is included here for the
 * device record and it also declares the HAL's own globals under those names,
 * so the obvious spelling makes this program's ports a static redeclaration of
 * somebody else's externs -- which the compiler catches, and which would have
 * been a shared name if it had not.
 */
static mach_port_t	my_host_port;
static mach_port_t	my_device_port;
static mach_port_t	hal_port;

static int	passed;
static int	failed;

static void
arm(const char *name, int ok, const char *detail)
{
	if (ok) {
		printf("hal_bar: %s: OK\n", name);
		passed++;
		return;
	}
	printf("hal_bar: %s: WRONG — %s\n", name, detail);
	failed++;
}

static void
print_u64(const char *label, uint64_t v)
{
	printf("%s0x%08X%08X", label, (unsigned int)(v >> 32),
	       (unsigned int)(v & 0xFFFFFFFFu));
}

/*
 * Fetch the whole registry into `out'.  Returns how many records arrived, or
 * -1.  The buffer is out-of-line and is given back before returning: the
 * program asks twice and a leak here would be a leak per rescan.
 */
static int
fetch_registry(struct hal_device_info *out, unsigned int max)
{
	vm_offset_t		buf = 0;
	mach_msg_type_number_t	bytes = 0;
	unsigned int		n = 0;
	kern_return_t		kr;

	kr = hal_list_devices(hal_port, &buf, &bytes, &n);
	if (kr != KERN_SUCCESS) {
		printf("hal_bar: WRONG — hal_list_devices failed (kr=%d)\n", kr);
		return -1;
	}

	if (n > max)
		n = max;
	if (n > 0)
		memcpy(out, (const void *)buf,
		       (size_t)n * sizeof(struct hal_device_info));

	if (bytes != 0)
		(void) vm_deallocate(mach_task_self(), buf, bytes);

	return (int)n;
}

/*
 * ── The sizes, on whatever board this is ─────────────────────────────
 */
static void
check_sizes(int n)
{
	int		i;
	unsigned int	b;
	int		regions = 0;
	int		unmeasured = 0;
	int		not_power_of_two = 0;
	int		misaligned = 0;

	for (i = 0; i < n; i++)
		for (b = 0; b < before[i].n_bars; b++) {
			const struct pci_bar_region *r = &before[i].bars[b];

			regions++;

			if (r->size == 0) {
				printf("hal_bar:   %02u:%02u.%u bar%u has no "
				       "size\n", before[i].bus, before[i].slot,
				       before[i].func, r->slot);
				unmeasured++;
				continue;
			}

			/*
			 * 🔑 A BAR's size is a power of two BECAUSE OF HOW IT
			 * IS ENCODED, not by convention: the device hardwires
			 * the bits below its size to zero, so the answer is
			 * always a single bit.  A size that is not one did not
			 * come from a BAR -- it came from arithmetic that went
			 * wrong, which is the failure mode with no other
			 * symptom.
			 */
			if ((r->size & (r->size - 1)) != 0) {
				printf("hal_bar:   %02u:%02u.%u bar%u size is "
				       "not a power of two\n", before[i].bus,
				       before[i].slot, before[i].func, r->slot);
				not_power_of_two++;
			}

			/*
			 * And it is naturally aligned, for the same reason:
			 * the bits the device refuses to let anyone write are
			 * the bits below the size, so the base cannot have any
			 * of them set.
			 */
			if ((r->base & (r->size - 1)) != 0) {
				printf("hal_bar:   %02u:%02u.%u bar%u base is "
				       "not aligned to its size\n",
				       before[i].bus, before[i].slot,
				       before[i].func, r->slot);
				misaligned++;
			}
		}

	printf("hal_bar: %d device(s), %d region(s)\n", n, regions);

	arm("[1] the HAL found regions to report", regions > 0,
	    "no device on this board has a single BAR, which is not a board "
	    "this test can say anything about");

	arm("[2] every region carries a measured size", unmeasured == 0,
	    "a region arrived with size 0, which is what a HAL that never "
	    "probed reports");

	arm("[3] every size is a single bit", not_power_of_two == 0,
	    "a size that is not a power of two did not come from a BAR");

	arm("[4] every base is aligned to its size", misaligned == 0,
	    "a BAR cannot name an address below its own alignment, so either "
	    "the base or the size is wrong");
}

/* The driver that the HAL started for each device, and how many times (#964). */
struct driver_seen {
	int	state, starts;
};

static struct driver_seen	driver_before[MAX_DEVS], driver_after[MAX_DEVS];

static void
drivers_now(const struct hal_device_info *dev, int n, struct driver_seen *d)
{
	int	i;

	for (i = 0; i < n; i++)
		if (hal_get_driver_state(hal_port, dev[i].bus, dev[i].slot,
					 dev[i].func, &d[i].state, &d[i].starts)
		    != KERN_SUCCESS)
			d[i].state = d[i].starts = -1;
}

/*
 * ── The rescan, which must not touch anything ────────────────────────
 */
static void
check_rescan(int n_before)
{
	kern_return_t	kr;
	int		n_after, n_common, i;
	unsigned int	b;
	int		changed = 0, replaced = 0, driven = 0, moved = 0;
	unsigned int	scans = 0, writes = 0, scans_after = 0;
	unsigned int	writes_after = 0;

	drivers_now(before, n_before, driver_before);
	kr = hal_scan_counts(hal_port, &scans, &writes);
	if (kr == KERN_SUCCESS)
		kr = hal_rescan(hal_port);
	if (kr == KERN_SUCCESS)
		kr = hal_scan_counts(hal_port, &scans_after, &writes_after);
	if (kr != KERN_SUCCESS) {
		arm("[5] a rescan leaves every region exactly as it was", 0,
		    "hal_rescan itself failed, or the HAL's count of what it "
		    "wrote");
		return;
	}

	n_after = fetch_registry(after, MAX_DEVS);

	/*
	 * 🔴 Who, and not only how many (#597).  The count used to be the
	 * whole answer, so a phantom produced by a configuration read that
	 * answered about another device was reported as "the count changed"
	 * and nothing else.  The registry appends a new BDF at the end and
	 * overwrites a known BDF whose identity changed, so the entries past
	 * n_before are what appeared, and an index whose identity differs is
	 * what was replaced.
	 */
	n_common = n_after < n_before ? n_after : n_before;
	for (i = 0; i < n_common; i++)
		if (after[i].bus != before[i].bus
		    || after[i].slot != before[i].slot
		    || after[i].func != before[i].func
		    || after[i].vendor_device != before[i].vendor_device
		    || after[i].class_rev != before[i].class_rev) {
			printf("hal_bar:   entry %d was %02u:%02u.%u 0x%08x "
			       "class 0x%08x and is now %02u:%02u.%u 0x%08x "
			       "class 0x%08x\n", i,
			       before[i].bus, before[i].slot, before[i].func,
			       before[i].vendor_device, before[i].class_rev,
			       after[i].bus, after[i].slot, after[i].func,
			       after[i].vendor_device, after[i].class_rev);
			replaced++;
		}
	for (i = n_before; i < n_after; i++)
		printf("hal_bar:   the rescan added %02u:%02u.%u vendor/device "
		       "0x%08x class 0x%08x, %u region(s)\n",
		       after[i].bus, after[i].slot, after[i].func,
		       after[i].vendor_device, after[i].class_rev,
		       after[i].n_bars);

	if (n_after != n_before) {
		arm("[5] a rescan leaves every region exactly as it was", 0,
		    "the device count changed across a rescan of a bus that "
		    "did not change");
		return;
	}
	if (replaced != 0) {
		arm("[5] a rescan leaves every region exactly as it was", 0,
		    "a rescan replaced a device's identity in the registry");
		return;
	}

	for (i = 0; i < n_after; i++) {
		if (after[i].n_bars != before[i].n_bars) {
			changed++;
			continue;
		}
		for (b = 0; b < after[i].n_bars; b++)
			if (after[i].bars[b].base != before[i].bars[b].base
			    || after[i].bars[b].size != before[i].bars[b].size
			    || after[i].bars[b].flags != before[i].bars[b].flags
			    || after[i].bars[b].slot != before[i].bars[b].slot) {
				printf("hal_bar:   %02u:%02u.%u region %u "
				       "changed across a rescan\n",
				       after[i].bus, after[i].slot,
				       after[i].func, b);
				changed++;
			}
	}

	/*
	 * ⚠️ The record survived; whether the DEVICE was left alone it cannot
	 * say, because a probe that ran a second time would restore what it
	 * wrote and produce the same numbers.  It was left to the HAL's own
	 * line, `(N new, M measured)', which nobody read (#1125).  The writes
	 * themselves are counted, refused ones too, and the boot's scan made
	 * some: a count of none would be one that does not count.
	 */
	printf("hal_bar: the HAL wrote %u time(s) in the devices to measure "
	       "them in its first %u scan(s), and %u in %u once it had scanned "
	       "again\n", writes, scans, writes_after, scans_after);
	if (changed != 0)
		arm("[5] a rescan leaves every region exactly as it was", 0,
		    "a rescan overwrote the record, which is where a measured "
		    "size goes to die -- a scan has no size to report");
	else if (scans_after == scans)
		arm("[5] a rescan leaves every region exactly as it was", 0,
		    "hal_rescan answered, and the HAL has scanned nothing");
	else if (writes == 0)
		arm("[5] a rescan leaves every region exactly as it was", 0,
		    "the HAL counts no write of the measurement that these "
		    "sizes come from");
	else
		arm("[5] a rescan leaves every region exactly as it was",
		    writes_after == writes,
		    "the HAL wrote in devices that it had measured already, "
		    "and a disk in use stops while it is measured");

	/*
	 * And the drivers that the HAL started, it leaves running: a scan finds
	 * their devices again, and starts nothing on them.  A driver may die, or
	 * be started, by itself meanwhile, and is then said: crash_probe's does
	 * (#964), up to its limit.
	 */
	drivers_now(after, n_after, driver_after);
	for (i = 0; i < n_after; i++) {
		driven += driver_before[i].state == HAL_DRIVER_RUNNING;
		if (driver_before[i].state != HAL_DRIVER_RUNNING ||
		    (driver_after[i].state == driver_before[i].state &&
		     driver_after[i].starts == driver_before[i].starts))
			continue;
		printf("hal_bar:   %02u:%02u.%u's driver was in state %d after "
		       "%d start(s) and is now in %d after %d\n", after[i].bus,
		       after[i].slot, after[i].func, driver_before[i].state,
		       driver_before[i].starts, driver_after[i].state,
		       driver_after[i].starts);
		moved++;
	}
	if (driven == 0) {
		printf("hal_bar: [13] NOT ASKED — the HAL runs no driver on this "
		       "board\n");
		return;
	}
	printf("hal_bar: %d device(s) have a driver of the HAL's\n", driven);
	arm("[13] a rescan leaves every driver running, and starts none again",
	    moved == 0, "a driver was ended or started across a rescan");
}

/*
 * Whether the page mapped at `page' is the one that the host marked as `at' in
 * the card's memory; what is there instead is said.
 */
static int
marked(const volatile uint32_t *page, uint64_t at)
{
	uint32_t	v[4];
	int		i;

	for (i = 0; i < 4; i++)
		v[i] = page[i];
	if (v[0] == HIGH_BAR_MARK_0 && v[1] == HIGH_BAR_MARK_1
	    && v[2] == (uint32_t)at && v[3] == (uint32_t)(at >> 32))
		return 1;
	print_u64("hal_bar:   at ", at);
	printf(" of the card's memory the host wrote %08x %08x and the place, "
	       "and the mapping has %08x %08x %08x %08x\n", HIGH_BAR_MARK_0,
	       HIGH_BAR_MARK_1, v[0], v[1], v[2], v[3]);
	return 0;
}

/*
 * The device is this task's from here to its end.  hal_bar_test.manifest says
 * what for.
 */
static kern_return_t
claim(const struct hal_device_info *dev)
{
	struct uros_cap	tok;
	natural_t	bdf = dev->bus << 8 | dev->slot << 3 | dev->func;
	kern_return_t	kr;

	memset(&tok, 0, sizeof(tok));
	kr = cap_request(RESOURCE_PCI_FUNCTION, bdf,
			 CAP_OP_PCI_MMIO_MAP | CAP_OP_PCI_UNCONFINED, 0, &tok);
	if (kr != KERN_SUCCESS)
		return kr;
	return device_claim(my_device_port, bdf, (char *)&tok, sizeof(tok));
}

/*
 * ── The device above four gigabytes ──────────────────────────────────
 *
 * Returns 0 if there is none, in which case nothing here has run.
 */
static int
check_high_device(int n)
{
	const struct hal_device_info	*dev = NULL;
	const struct pci_bar_region	*high = NULL;
	vm_offset_t			buf = 0;
	mach_msg_type_number_t		bytes = 0;
	unsigned int			n_bars = 0;
	kern_return_t			kr;
	int				i, card = 0;
	unsigned int			b;

	/*
	 * ── Which high region, and it is not "the first one" ─────────
	 *
	 * [6] to [8] read what the HAL says, and any region will do.  The rest
	 * map one and write in it, and are asked of one device alone: the
	 * harness's card, whose memory the host has marked and which nobody
	 * drives.
	 *
	 * 🔴 THIS PROGRAM WROTE INTO THE BOOT DISK CONTROLLER'S REGISTERS, and it
	 * did so with a guard in front of it.  The rule was "write only to a
	 * PREFETCHABLE region", on the standard's own reasoning that prefetchable
	 * means memory-like -- no side effects on read, writes may be merged.  On
	 * the board that provides a high device, the two-gigabyte BAR pushes
	 * virtio-blk's modern register aperture above four gigabytes too, and QEMU
	 * marks that aperture prefetchable.  So the first high region belonged to
	 * the disk we had booted from, and the guard said yes.  A memory
	 * controller of another make, on a real machine, is the chipset's own.
	 *
	 * 🔴 AND SINCE #511 THE KERNEL MAPS A DEVICE'S REGISTERS FOR THE TASK
	 * THAT HAS CLAIMED IT AND FOR NO OTHER.  This one claimed nothing, so
	 * [9] was refused on every board that asked it, a free device's region
	 * too -- and no entry put one up there, and nobody saw (#1125).
	 */
	for (i = 0; i < n; i++)
		for (b = 0; b < before[i].n_bars; b++) {
			const struct pci_bar_region *r = &before[i].bars[b];
			int	its = before[i].vendor_device == HIGH_BAR_CARD
				      && r->size == HIGH_BAR_SIZE;

			if (r->base <= 0xFFFFFFFFull)
				continue;
			if (high == NULL || (!card && its)) {
				dev = &before[i];
				high = r;
				card = its;
			}
		}

	if (high == NULL)
		return 0;

	printf("hal_bar: %02u:%02u.%u bar%u is above four gigabytes: ",
	       dev->bus, dev->slot, dev->func, high->slot);
	print_u64("base=", high->base);
	print_u64("  size=", high->size);
	printf("%s\n", card ? ", the harness's card" : "");

	/*
	 * [6] It took two slots, and the slot after it is NOT a region of its
	 * own.  This is the defect in its original form: six slots read as six
	 * regions gives a device one more region than it has, whose "address"
	 * is the upper half of the previous one.
	 */
	arm("[6] the high region says it is 64-bit",
	    (high->flags & PCI_REGION_MEM_64) != 0,
	    "a region above four gigabytes that does not claim two slots is a "
	    "region whose address was assembled from something else");
	{
		int ghost = 0;

		for (b = 0; b < dev->n_bars; b++)
			if (dev->bars[b].slot == high->slot + 1)
				ghost = 1;

		arm("[7] the upper half is not a region of its own", !ghost,
		    "the slot holding the top 32 bits of this address was "
		    "reported as a separate device region");
	}

	/*
	 * [8] The dedicated RPC agrees with the listing.
	 *
	 * 🔑 Two producers, one answer.  hal_list_devices copies the whole
	 * record and hal_get_device_bars builds a buffer of regions on its own;
	 * they read the same table but not by the same code, and the second is
	 * the one every driver actually uses.
	 */
	kr = hal_get_device_bars(hal_port, dev->bus, dev->slot, dev->func,
				 &buf, &bytes, &n_bars);
	if (kr != KERN_SUCCESS) {
		arm("[8] get_device_bars agrees with list_devices", 0,
		    "hal_get_device_bars failed for a device list_devices "
		    "reported");
	} else {
		const struct pci_bar_region *v =
			(const struct pci_bar_region *)buf;
		int same = (n_bars == dev->n_bars);

		for (b = 0; same && b < n_bars; b++)
			same = v[b].base == dev->bars[b].base
			    && v[b].size == dev->bars[b].size
			    && v[b].flags == dev->bars[b].flags
			    && v[b].slot == dev->bars[b].slot;

		arm("[8] get_device_bars agrees with list_devices", same,
		    "the two RPCs that hand out regions disagree about this "
		    "device");

		if (bytes != 0)
			(void) vm_deallocate(mach_task_self(), buf, bytes);
	}

	/*
	 * [9] Mapping it.
	 *
	 * 🔴 ON A TARGET WHOSE ADDRESSES ARE 32 BITS THIS IS A REFUSAL, AND THE
	 * REFUSAL IS THE RESULT.  vm_address_t is exactly 32 bits wide on i386,
	 * so the address cannot be handed to the kernel at all -- and the
	 * interesting thing is that it got HERE: the region record carries a
	 * physical address at a fixed 64 bits on both targets, precisely so a
	 * machine that cannot map such a device can still say that it exists.
	 * A record whose width followed the target would have reported a
	 * different device, or none.
	 */
	if (sizeof(vm_address_t) < sizeof(uint64_t)) {
		arm("[9] a 32-bit machine reports the address whole and "
		    "declines to map it",
		    (uint64_t)(uint32_t)high->base != high->base,
		    "the base survived a round trip through 32 bits, so this "
		    "is not the address the device was placed at");
		printf("hal_bar: this target's addresses are %u bits — the "
		       "mapping arms belong to the 64-bit one\n",
		       (unsigned)(sizeof(vm_address_t) * 8));
		return 1;
	}

	if (!card) {
		printf("hal_bar: [9] to [12] NOT ASKED -- no region above four "
		       "gigabytes is the card's that run-x86_64.sh --high-bar "
		       "puts on the board, and this maps no other device's\n");
		return 1;
	}

	kr = claim(dev);
	if (kr != KERN_SUCCESS) {
		printf("hal_bar: the claim of the card answered 0x%x\n", kr);
		arm("[9] the region maps", 0, "the kernel maps it for the task "
		    "that has claimed the card, and this one could not");
		return 1;
	}

	{
		vm_address_t	uva = 0;
		vm_address_t	uva_far = 0;
		vm_size_t	page = 4096;

		kr = device_mmio_map(my_device_port, (vm_address_t)high->base,
				     page, mach_task_self(), &uva);
		arm("[9] the region maps", kr == KERN_SUCCESS && uva != 0,
		    "device_mmio_map refused a physical address above four "
		    "gigabytes");
		if (kr != KERN_SUCCESS)
			return 1;

		printf("hal_bar: mapped at uva=%p\n", (void *)uva);

		/*
		 * [11] and [12] The mapping reaches the device.
		 *
		 * 🔴 THESE ARE THE ARMS THE TRUNCATION DEFECT FAILS.  A physical
		 * address narrowed to 32 bits still MAPS -- vm_map_enter finds
		 * a hole and pmap_enter installs a page -- and what it maps is
		 * whatever lives at the lower 32 bits of the address, which are
		 * two gigabytes here: the machine's own memory, where it has
		 * more.  Every return code is success, and a pattern written
		 * through it reads back.  Only what was there before, put there
		 * by somebody else, tells the two apart.
		 */
		kr = device_mmio_unmap(my_device_port, uva, page,
				       mach_task_self());
		arm("[10] and it unmaps", kr == KERN_SUCCESS,
		    "device_mmio_unmap could not be given back the address it "
		    "handed out");

		kr = device_mmio_map(my_device_port, (vm_address_t)high->base,
				     page, mach_task_self(), &uva);
		if (kr != KERN_SUCCESS) {
			arm("[11] the region's first page is the one the host "
			    "marked", 0, "it would not map");
			return 1;
		}

		{
			volatile uint32_t *w = (volatile uint32_t *)uva;
			uint32_t	pattern = 0x5A3C96E1u;
			uint64_t	last = high->size - page;
			int		mark = marked(w, 0);

			/* Behind the mark, which the next boot's host makes. */
			w[4] = pattern;
			w[5] = ~pattern;
			arm("[11] the region's first page is the one the host "
			    "marked", mark && w[4] == pattern
			    && w[5] == ~pattern, mark
			    ? "what is written behind the mark does not read "
			      "back"
			    : "the mapping succeeded and does not reach the "
			      "memory the device answers for");

			/* [12] And its last, whose place needs 64 bits too. */
			kr = device_mmio_map(my_device_port,
					     (vm_address_t)(high->base
							    + last),
					     page, mach_task_self(), &uva_far);
			if (kr == KERN_SUCCESS) {
				arm("[12] and its last page the one the host "
				    "marked there",
				    marked((volatile uint32_t *)uva_far, last),
				    "the mapping of the region's end succeeded "
				    "and is of something else");
				(void) device_mmio_unmap(my_device_port,
							 uva_far, page,
							 mach_task_self());
			} else {
				arm("[12] and its last page the one the host "
				    "marked there", 0, "it would not map");
			}
		}

		(void) device_mmio_unmap(my_device_port, uva, page,
					 mach_task_self());
	}

	return 1;
}

int
main(void)
{
	kern_return_t	kr;
	mach_port_t	root_wired, root_paged, security;
	int		n;

	kr = bootstrap_ports(bootstrap_port, &my_host_port, &my_device_port,
			     &root_wired, &root_paged, &security);
	if (kr != KERN_SUCCESS)
		return 1;

	printf_init(my_device_port);

	printf("hal_bar: started — what the HAL says about BARs, and whether "
	       "one above four gigabytes can be reached\n");

	/* Waited for: bootstrap starts one program after another and waits for
	 * none of them, and the HAL has a bus to scan before it checks in. */
	kr = netname_wait_for(name_server_port, "hal", HAL_THERE_MS, &hal_port);
	if (kr != KERN_SUCCESS) {
		printf("hal_bar: WRONG — no \"hal\" in the name server in %u s "
		       "(0x%x)\n", HAL_THERE_MS / 1000, kr);
		printf("hal_bar: 0 of 1 arms passed -- WRONG\n");
		return 1;
	}

	n = fetch_registry(before, MAX_DEVS);
	if (n < 0) {
		printf("hal_bar: 0 of 0 arms passed\n");
		return 1;
	}

	check_sizes(n);
	check_rescan(n);

	if (check_high_device(n) == 0)
		printf("hal_bar: NOT ASKED — no region above four gigabytes "
		       "on this machine, so the high arms did not run; see the "
		       "header of this file for the invocation that provides "
		       "one\n");

	printf("hal_bar: %d of %d arms passed%s\n", passed, passed + failed,
	       failed == 0 ? "" : " -- WRONG");

	/*
	 * 🔴 END THE TASK.  A return from main() reaches exit() now (#513), and
	 * exit() is what ends a process; leaving the task alive would keep this
	 * program's ports and its share of the registry buffer for the rest of
	 * the boot, for no reason.
	 */
	return failed == 0 ? 0 : 1;
}
