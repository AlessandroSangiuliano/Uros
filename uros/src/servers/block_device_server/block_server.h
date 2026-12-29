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
 * block_server.h — Modular block device server framework
 *
 * Defines the module interface (block_driver_ops), controller and
 * partition structures, and framework-level constants and declarations.
 * Each hardware driver (AHCI, virtio-blk, ...) implements a module
 * that plugs into this framework via the ops vtable.
 */

#ifndef _BLOCK_SERVER_H_
#define _BLOCK_SERVER_H_

#include <mach.h>
#include <pci_bar.h>		/* #427: struct pci_bar_region */
#include <mach/mach_types.h>
#include <mach/cap_types.h>	/* struct uros_cap in a handle, #599 */
#include <device/device_types.h>	/* dev_mode_t in a handle, #614 */
#include <stdint.h>

/* ================================================================
 * Constants
 * ================================================================ */

#define SECTOR_SIZE		512u

#define MAX_CONTROLLERS		8
/*
 * 🔴 What one controller can present.  AHCI's PxPI is a 32-bit mask, so a
 * SATA controller has at most 32 ports and QEMU's ich9 already reports six.
 * This was 4 and the AHCI driver's own port limit was also 4, in another file
 * that did not mention this one -- equal by coincidence, and the coincidence
 * was load-bearing: get_disks() fills this array.  ahci_module.h now says so
 * in a _Static_assert.
 */
#define MAX_DISKS_PER_CTRL	32
#define MAX_MBR_PARTS		4
#define MAX_PARTITIONS		32

#define MBR_TYPE_LINUX		0x83
#define MBR_TYPE_LINUX_SWAP	0x82

/*
 * GPT protective MBR (#400): a GPT-partitioned disk carries a valid MBR
 * whose single entry has this type, so it reaches the MBR walker and
 * simply matches nothing.  Recognised only to report it.
 */
#define MBR_TYPE_GPT_PROTECTIVE	0xEE

#define IRQ_NOTIFY_MSGH_BASE	3000

/* ================================================================
 * Disk info — returned by module get_disks()
 * ================================================================ */

struct blk_disk_info {
	uint32_t	total_sectors;		/* 512-byte sectors */
	int		ncq_supported;		/* 0/1 */
	unsigned int	ncq_depth;		/* 0 if no NCQ */
	unsigned int	max_transfer_bytes;	/* max single I/O */
};

/* ================================================================
 * Module interface: block_driver_ops
 *
 * Each hardware driver implements this vtable.  The framework calls
 * match() during PCI scan, probe() to initialise hardware, and the
 * I/O functions during normal operation.
 * ================================================================ */

struct block_driver_ops {
	const char	*name;

	/*
	 * PCI matching — return nonzero if this module handles the device
	 * identified by vendor_device (PCI_VENDOR_ID register) and
	 * class_rev (PCI_CLASS_REV register).
	 */
	int  (*match)(unsigned int vendor_device, unsigned int class_rev);

	/*
	 * Probe and initialise the hardware.  Receives PCI bus/device/func,
	 * the kernel device_master port, and a pre-allocated IRQ port.
	 * On success, stores an opaque private handle in *priv and
	 * returns 0.  On failure returns negative.
	 */
	/*
	 * #427: `bars' is the device's regions as the HAL decoded them, and
	 * `n_bars' is how many there are -- a count and not a constant,
	 * because a 64-bit memory BAR occupies two of the six slots.  A
	 * module finds its region by asking which slot it starts at rather
	 * than by indexing, since the two numbers are not the same.
	 *
	 * ⚠️ BORROWED.  The buffer is out-of-line memory the framework
	 * releases as soon as probe() returns; a module that needs a region
	 * after that copies it.
	 */
	int  (*probe)(unsigned int bus, unsigned int slot, unsigned int func,
		      mach_port_t master_device, mach_port_t irq_port,
		      const struct pci_bar_region *bars, unsigned int n_bars,
		      void **priv);

	/*
	 * Enumerate disks attached to this controller.  Fills up to
	 * max_disks entries in info[] and returns the number of disks found.
	 */
	int  (*get_disks)(void *priv, struct blk_disk_info *info,
			  int max_disks);

	/*
	 * Read sectors from disk 'disk' starting at 'lba'.
	 * Allocates a buffer (vm_allocate) and returns it in *buf.
	 * *buf_size is set to the number of bytes actually read.
	 * Returns 0 on success, negative on error.
	 */
	int  (*read_sectors)(void *priv, int disk, uint32_t lba,
			     unsigned int count,
			     vm_offset_t *buf, unsigned int *buf_size);

	/*
	 * Write sectors to disk 'disk' starting at 'lba'.
	 * Data is at 'buf', 'size' bytes.
	 * Returns 0 on success, negative on error.
	 */
	int  (*write_sectors)(void *priv, int disk, uint32_t lba,
			      unsigned int count,
			      vm_offset_t buf, unsigned int size);

	/*
	 * Acknowledge an IRQ from this controller.
	 */
	void (*irq_handler)(void *priv);

	/*
	 * Optional: read using caller-supplied physical addresses for
	 * zero-copy DMA.  NULL if not supported.
	 */
	int  (*read_sectors_phys)(void *priv, int disk, uint32_t lba,
				  unsigned int count,
				  vm_address_t *phys_addrs,
				  unsigned int n_pa,
				  unsigned int total_bytes);

	/*
	 * Optional: write using caller-supplied physical addresses.
	 * NULL if not supported.
	 */
	int  (*write_sectors_phys)(void *priv, int disk, uint32_t lba,
				   unsigned int count,
				   vm_address_t *phys_addrs,
				   unsigned int n_pa,
				   unsigned int total_bytes);

	/*
	 * Optional: batch write — multiple non-contiguous blocks in one
	 * operation.  NULL if not supported.
	 */
	int  (*write_batch)(void *priv, int disk,
			    uint32_t *lbas, unsigned int *sizes,
			    unsigned int n,
			    vm_offset_t buf, unsigned int buf_size);

	/*
	 * #1196: whether the device has a request in its hands still, read off
	 * the device or what it writes.  Asked between two requests, when it
	 * has one only if the module gave up on it, after an error or a wait
	 * too long: then it may be moving bytes yet, whatever the caller was
	 * told.  NULL for a module that cannot tell, which is taken for yes.
	 */
	int  (*busy)(void *priv);
};

/* ================================================================
 * Controller — one per probed PCI device
 * ================================================================ */

struct blk_controller {
	const struct block_driver_ops	*ops;
	void		*priv;
	unsigned int	pci_bus, pci_slot, pci_func;
	mach_port_t	irq_port;
	int		n_disks;
	struct blk_disk_info disks[MAX_DISKS_PER_CTRL];
};

/* ================================================================
 * Partition — one per MBR/GPT partition found on each disk
 * ================================================================ */

/*
 * Both struct blk_partition and struct blk_handle are reachable from a
 * Mach port via the protected payload; ds_device_read / ds_device_write
 * dispatch on the leading magic word to tell which one they got.
 *
 * BLK_MAGIC_PART  — published "discovery" port for a partition, returned
 *                   by netname_look_up.  Callers must call
 *                   device_open_cap on it to get an authenticated
 *                   handle; raw read/write on this port are rejected.
 * BLK_MAGIC_HANDLE — handle returned by a successful device_open_cap.
 *                    Possession is the authentication: read/write
 *                    succeed, no further token required.
 */
#define BLK_MAGIC_PART		0x424c4b50u	/* 'BLKP' */
#define BLK_MAGIC_HANDLE	0x424c4b48u	/* 'BLKH' */

/* ================================================================
 * What a protected payload can carry (#520)
 * ================================================================ */

/*
 * 🔴 THE PAYLOAD IS AN INDEX, BECAUSE IT CANNOT BE A POINTER.
 *
 * This server addresses its objects by protected payload: the kernel
 * substitutes the payload into `msgh_local_port' on delivery, so the MIG stub's
 * port argument arrives already carrying the object and no lookup is needed.
 * That is what the mechanism is for, and it is worth keeping.
 *
 * What cannot be kept is putting a POINTER in it.  The payload is a
 * `natural_t' in the port (`ip_protected_payload' in <ipc/ipc_port.h>) and it
 * is delivered in `msgh_local_port', which is a mach_port_t field of the
 * message header -- 32 bits on both targets, deliberately and permanently,
 * because widening it would change the header ABI.  On i386 a pointer fitted
 * and the cast was invisible; here the top half is simply gone, and what comes
 * back is a valid-looking address in the low 4 GiB that points at nothing.
 *
 * So the payload names an entry in a table instead.  🔑 Which is also strictly
 * safer than what it replaces: a payload the server did not issue now indexes
 * a bounds-checked array and is refused, where before it was dereferenced.
 *
 * ⚠️ Zero is not an index.  A port with no payload set delivers zero, and the
 * whole point is to tell that apart from a real object -- so the payload is
 * `index + 1' and blk_object_for(0) answers NULL.
 */
#define BLK_MAX_PAYLOAD_OBJECTS	512

/*
 * Register an object and get the payload that names it, or zero when the table
 * is full.  ⚠️ Zero must be checked: publishing a port whose payload was never
 * issued would leave a port that answers every call with D_NO_SUCH_DEVICE, and
 * no line anywhere saying why.
 */
natural_t blk_payload_register(void *object);

/* The object a payload names, or NULL if it names none. */
void *blk_object_for(natural_t payload);

/* Give an index back when the object it named is freed. */
void blk_payload_release(natural_t payload);

/*
 * Read the disk back and check the bytes against the table this server
 * built out of them (#520).  Called once, after the partitions are
 * published and before the message loop, so a disk that cannot be read
 * says so before anything depends on it.
 */
void blk_readback_selftest(void);

/*
 * What a read costs, in timestamp-counter cycles per sector, once per
 * partition.
 *
 * 🔑 Cycles and not bytes per second: this server does not know the counter's
 * frequency, and #432 wants a RATIO between two runs of the same boot, which
 * needs no frequency.  Virtio is the control -- QEMU's transitional device
 * does its DMA outside the emulated IOMMU and AHCI goes through it, so one
 * boot measures both a treated and an untreated disk on the same machine at
 * the same clock.
 */
void blk_read_bench(void);

struct blk_partition {
	uint32_t	magic;			/* BLK_MAGIC_PART */
	struct blk_controller	*ctrl;
	int		disk_index;
	uint32_t	start_lba;
	uint32_t	num_sectors;
	mach_port_t	recv_port;
	natural_t	payload;		/* names it to blk_object_for() */
	char		name[32];		/* driver-specific: e.g. "ahci0a" */
	char		stable_name[32];	/* driver-agnostic: e.g. "disk0a" */
	/*
	 * #915: what -W decides by, read once before the message loop
	 * (blk_write_label_read()): whether an ext2 superblock is where
	 * mke2fs puts one, and the volume label in it.
	 */
	int		is_ext2;
	char		label[17];
	int		said_write_refused;	/* the refusal is said once */
	int		label_published;	/* #915: as "label:<label>" too */
};

/*
 * #711: whether a transfer of nsectors from recnum stays inside the partition.
 * Every data path asks here before it computes an LBA: read, write, each entry
 * of a batch, and the two physical paths.  In 64 bits and in the order that
 * cannot wrap: recnum first, then what is left of the partition after it.  The
 * sum it replaces, recnum + nsectors > num_sectors, was taken in 32 bits, and
 * on a partition at LBA 2048 a recnum of 0xFFFFF800 with 1 MiB summed to 0,
 * passed, and put the transfer on LBA 0.
 */
static inline int
blk_part_range_ok(const struct blk_partition *part, uint64_t recnum,
		  uint64_t nsectors)
{
	return recnum <= part->num_sectors &&
	       nsectors <= (uint64_t)part->num_sectors - recnum;
}

/*
 * #711: whether a batch entry of sz bytes at data_off lies inside the
 * data_count bytes the client sent.  The server asks it of every entry before
 * the batch goes to a module, and the AHCI module asks it again before it
 * copies.  In the order that cannot wrap -- data_off + sz did, and an entry of
 * 0xFFFFFE00 bytes after one of 512 passed and was copied from past the
 * client's buffer -- and in whole sectors: an entry is written as whole sectors
 * from its own offset, so one that is not was read past its end, into the page
 * after the client's data when that ended near a page's end, a page nobody had
 * mapped.
 */
static inline int
blk_batch_entry_fits(unsigned int data_off, unsigned int sz,
		     unsigned int data_count)
{
	return data_off <= data_count && sz <= data_count - data_off &&
	       sz % SECTOR_SIZE == 0;
}

/*
 * #915: -W LABEL, writes to the one partition whose ext2 volume is labelled
 * LABEL.  blk_write_label_set() takes the label from the command line,
 * blk_write_label_read() reads every partition's label once the partitions
 * are known and before anyone can open one, and blk_write_refused() answers
 * the open that would hand out a write right: 1 to refuse it.
 */
void blk_write_label_set(const char *label);
void blk_write_label_read(void);
int  blk_write_refused(struct blk_partition *part);

/*
 * Per-(client, partition) authenticated handle.  Allocated by
 * ds_device_open_cap after a successful urmach_cap_verify; lives until
 * the client drops the last send right (cleanup via no-senders
 * notification — see comment in ds_device_open_cap).
 */
/*
 * #537 step 3: a buffer's translation, kept.  The device address of its first
 * page (`base'; the rest consecutive, or each page at its own physical address
 * when `identity'), the directions the grant allows, and its pages sorted by
 * physical address with their place in the buffer.  npages == 0: nothing kept,
 * the kernel is asked per transfer.  Kept only where the device is isolated:
 * a revocation or a free takes the grant down, and the IOMMU refuses what a
 * stale entry would send.
 */
struct blk_xlate_page {
	vm_address_t		pa;
	unsigned int		page;
};
struct blk_xlate {
	unsigned int		npages;
	int			identity;
	natural_t		ops;
	vm_address_t		base;
	struct blk_xlate_page	*ix;
	uint32_t		epoch;	/* urmach_cap_epoch() before it was taken */
};

struct blk_handle {
	uint32_t		magic;		/* BLK_MAGIC_HANDLE */
	struct blk_partition	*part;
	mach_port_t		recv_port;
	natural_t		payload;	/* names it to blk_object_for() */
	uint64_t		cap_id;		/* matched against cap_revoke_notify */
	int			revoked;	/* set by blk_cap_revoke_notify (#183) */
	/*
	 * #744: the token the open was granted on, what it was checked for and
	 * against, and urmach_cap_epoch() before that check -- so a revocation
	 * the notice never brought is still seen at the handle's next use.
	 */
	struct uros_cap		cap;
	uint64_t		presenter;	/* #747: who opened it with cap */
	uint32_t		cap_op;
	uint64_t		cap_resource_id;
	uint32_t		cap_epoch;
	/*
	 * #614: what the handle was opened for, D_READ and D_WRITE as the open
	 * asked them -- the token was checked for exactly those, so a transfer
	 * in a direction not named here holds no right to it.  said_mode keeps
	 * the refusal to one line a handle.
	 */
	dev_mode_t		mode;
	int			said_mode;
	struct blk_handle	*next;		/* linked-list link, head in block_device.c */

	/*
	 * #599: the buffer capabilities this handle's client handed over with
	 * device_register_dma, tried for THIS handle's physical transfers and
	 * nobody else's.  They were kept per controller and tried for any
	 * client, so once one client handed its buffer over, every task with
	 * a handle on that controller could have the disk read and write it.
	 * A full handle refuses a new one; it evicts none whose buffer
	 * is there (#1196: and lets go of the others first).  Let go in
	 * blk_handle_destroy.  Single-threaded server (the one
	 * mach_msg_server in block_server.c): no lock.
	 */
#define BLK_HANDLE_DMA_CAPS	4
	struct uros_cap		dma_cap[BLK_HANDLE_DMA_CAPS];
	/*
	 * #537 step 3: beside dma_cap[i], what device_dma_map_foreign_region
	 * answered for it when the device is isolated -- moved and freed with
	 * the capability, wherever that one is moved or forgotten.
	 */
	struct blk_xlate	dma_xlate[BLK_HANDLE_DMA_CAPS];
	unsigned int		n_dma_caps;
	unsigned int		dma_last;	/* answered last: tried first */
	unsigned int		dropped;	/* capabilities forgotten */
	unsigned int		refusals;	/* physical requests refused */
	kern_return_t		refusal_kr;	/* the last refusal's code */
	unsigned int		dma_asked;	/* #599: capabilities the last
						   blk_dma_for asked with */
	kern_return_t		dma_final_kr;	/* ... and the kernel's code
						   for the last it forgot */

	/*
	 * #599: what asking the kernel for every page costs, against the
	 * transfer it is asked for (TSC cycles).  Said at powers of two from
	 * 1024 pages, and when the handle ends; phys_said_pages is the last
	 * power said.
	 */
	uint64_t		phys_req, phys_pages, xlate_cyc, xfer_cyc;
	uint64_t		phys_said_pages;
	uint64_t		carried_pages;	/* #417: past the device's reach */

	/*
	 * #537: the checks after transfers on kept translations -- how many
	 * and their cycles (inside xlate_cyc too), how many times a table's
	 * capability was verified again because the epoch had moved and what
	 * that cost, and the epoch as last read.
	 */
	uint64_t		held_n, held_cyc, held_moved, held_moved_cyc;
	uint32_t		held_epoch;
};

/* ================================================================
 * MBR structures
 * ================================================================ */

#define MBR_BOOTSZ	446
#define MBR_NUMPART	4
#define MBR_MAGIC	0xAA55

struct mbr_part_entry {
	unsigned char	bootid;
	unsigned char	beghead;
	unsigned char	begsect;
	unsigned char	begcyl;
	unsigned char	systid;
	unsigned char	endhead;
	unsigned char	endsect;
	unsigned char	endcyl;
	uint32_t	relsect;
	uint32_t	numsect;
} __attribute__((packed));

struct mbr_block {
	char			bootinst[MBR_BOOTSZ];
	struct mbr_part_entry	parts[MBR_NUMPART];
	uint16_t		signature;
} __attribute__((packed));

/* ================================================================
 * Global state — shared between framework files
 * ================================================================ */

extern struct blk_controller	controllers[];
extern int			n_controllers;

extern struct blk_partition	partitions[];
extern int			n_partitions;

extern mach_port_t	host_port;
extern mach_port_t	device_port;
extern mach_port_t	master_device;
extern mach_port_t	security_port;
extern mach_port_t	root_ledger_wired;
extern mach_port_t	root_ledger_paged;
extern mach_port_t	port_set;

/* ================================================================
 * Framework functions (block_partition.c)
 * ================================================================ */

int  blk_read_mbr(struct blk_controller *ctrl, int disk_idx,
		   const char *prefix, int stable_disk_idx);
void blk_mbr_selftest(void);	/* #711: the entry check on made-up tables */
void blk_register_partitions(void);

/*
 * The RDTSC helper that used to be here is gone (#523).
 *
 * 🔴 It was `__asm__ volatile("rdtsc" : "=A" (tsc))', which is correct on
 * i386 -- there `"A"' is the EDX:EAX pair -- and WRONG on x86-64, where a
 * 64-bit value is a single word and `"A"' selects one register.  The high
 * half of the counter would have been dropped on the target this server was
 * just ported to, silently, in a header that compiles either way.
 *
 * 🔑 And nothing called it.  Its comment said "shared by benchmark code" and
 * no benchmark code in this server exists; a symbol never defined is a link
 * error, one never called is silence.  Deleted rather than fixed, because a
 * correct helper nobody uses is a correct helper nobody checks, and the
 * kernel already keeps one in <time/tsc.h> for anyone who needs it.
 */

/* mach_port_set_protected_payload now comes from <mach/mach_port.h> (MIG-generated) */

/*
 * #747: who sent the request being served, by the identity the kernel stamped
 * in its trailer -- the presenter of a token it carries.  Set by blk_demux()
 * around each request; one message loop, so one request at a time.
 */
extern uint64_t blk_request_sender;

#endif /* _BLOCK_SERVER_H_ */
