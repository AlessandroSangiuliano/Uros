/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 */

/* ahci_ports.c -- see ahci_ports.h. */

#include "ahci_ports.h"

#include <mach.h>
#include <mach/thread_switch.h>
#include <string.h>
#include <sys/timers.h>			/* getclock() */

/*
 * How long a thing is given, by the clock.  The first is the specification's,
 * "at least 500 milliseconds" for a port to stop (§10.1.2, 3); so are the 25 for
 * firmware to let the controller go, two seconds more where it says that it is
 * busy (§10.6.3), and the second for a reset (§10.4.3).  The others are chosen,
 * as block_device_server's are (#921): a device answers on the wire in
 * milliseconds and has its link in tens of them, and a disk at rest takes seconds
 * to spin up, which is when it clears BSY.
 */
#define STOP_MS			500
#define HANDOFF_MS		25
#define HANDOFF_BUSY_MS		2000
#define RESET_MS		1000
#define SEEN_MS			50
#define LINK_MS			1000
#define READY_MS		10000
#define IDENTIFY_MS		10000

#define AHCI_ABAR		5	/* the registers' BAR (§2.1.11) */
#define BOHC_BB			(1u << 4)	/* firmware is busy letting go */
#define SCTL_DET_MASK		0x0Fu
#define SCTL_DET_RESET		0x01u

/* A command table: 128 bytes and a descriptor for each page.  Tables lie one
 * after another, and each begins on 128 bytes, as it has to. */
#define TABLE_BYTES		(128u + AHCI_PAGES * sizeof(struct ahci_prdt))
_Static_assert(TABLE_BYTES % 128 == 0, "a command table begins on 128 bytes");

/*
 * A port's memory: the command list, 1 KiB; the received FISes, on 256 bytes; what
 * the disk says that it is; and its command tables.  It begins on 1 KiB, as the
 * list has to.  A buffer holds as many ports as fit in the 64 pages that the kernel
 * gives at once.
 */
#define FISES_AT		1024u
#define IDENTITY_AT		(FISES_AT + sizeof(struct ahci_recv_fis))
#define IDENTITY_BYTES		512u
#define TABLES_AT		(IDENTITY_AT + IDENTITY_BYTES)
#define PORT_BYTES		((TABLES_AT + AHCI_MAX_SLOTS * TABLE_BYTES + 1023u) \
				 & ~1023u)
#define PORTS_A_BUFFER		((unsigned int)(64u * AHCI_PAGE / PORT_BYTES))
_Static_assert(TABLES_AT % 128 == 0, "a command table begins on 128 bytes");
_Static_assert(AHCI_BUFFERS * (64u * AHCI_PAGE / PORT_BYTES) >= AHCI_MAX_PORTS,
	       "every port has its memory");

/* What a port raises: a command over, by each of the ways there are, or not
 * carried out.  A FIS that only sets a transfer up raises nothing. */
#define PORT_RAISES		(PORT_IS_DHRS | PORT_IS_PSS | PORT_IS_SDBS \
				 | PORT_IS_FATAL)

static volatile uint32_t *
hba_reg(const struct ahci_hba *h, unsigned int reg)
{
	return (volatile uint32_t *)(h->regs + reg);
}

static volatile uint32_t *
port_reg(const struct ahci_port *p, unsigned int reg)
{
	return hba_reg(p->hba, AHCI_PORT_BASE + p->number * AHCI_PORT_SIZE + reg);
}

/*
 * Whether the bits of `reg' under `mask' come to read `want' within `ms': looked
 * at each millisecond and slept between, for what the device raises nothing for.
 */
static int
comes_to(volatile uint32_t *reg, uint32_t mask, uint32_t want, unsigned int ms)
{
	struct timespec	t0, t;
	int		clocked;

	if ((*reg & mask) == want)
		return 1;
	clocked = getclock(TIMEOFDAY, &t0) == 0;
	do {
		(void)thread_switch(MACH_PORT_NULL, SWITCH_OPTION_WAIT, 1);
		if ((*reg & mask) == want)
			return 1;
	} while (clocked && getclock(TIMEOFDAY, &t) == 0 &&
		 (int64_t)(t.tv_sec - t0.tv_sec) * 1000
		 + (t.tv_nsec - t0.tv_nsec) / 1000000 < (int64_t)ms);
	return 0;
}

/* ---- a port's commands ---- */

static void
port_give(void *arg, unsigned int slot)
{
	struct ahci_port	*p = arg;

	/* The command lies in memory before the device is told of it. */
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
	if (p->queued && !p->plain)
		*port_reg(p, PORT_SACT) = 1u << slot;
	*port_reg(p, PORT_CI) = 1u << slot;
}

/*
 * After a fatal error the HBA carries out nothing more until the port is started
 * again (§6.2.2): ST cleared, which clears PxCI and PxSACT with it, the errors
 * cleared, the device reset, and ST set.  §6.2.2.1 resets a device that holds BSY
 * or DRQ, and §10.4.2 a port that does not stop.  One that failed a queued
 * command is reset in any case: it takes no other until it is, or until its log
 * of the error is read (§6.2.2.2).
 */
static int
port_restart(struct ahci_port *p)
{
	int	stopped;

	*port_reg(p, PORT_CMD) &= ~PORT_CMD_ST;
	stopped = comes_to(port_reg(p, PORT_CMD), PORT_CMD_CR, 0, STOP_MS);
	*port_reg(p, PORT_SERR) = ~0u;
	*port_reg(p, PORT_IS) = ~0u;
	if (!stopped || p->queued ||
	    (*port_reg(p, PORT_TFD) & (PORT_TFD_STS_BSY | PORT_TFD_STS_DRQ))) {
		uint32_t	sctl = *port_reg(p, PORT_SCTL) & ~SCTL_DET_MASK;

		/* A COMRESET lasts a millisecond at least (§10.4.2). */
		*port_reg(p, PORT_SCTL) = sctl | SCTL_DET_RESET;
		(void)thread_switch(MACH_PORT_NULL, SWITCH_OPTION_WAIT, 2);
		*port_reg(p, PORT_SCTL) = sctl;
		if (!comes_to(port_reg(p, PORT_SSTS), SSTS_DET_MASK,
			      SSTS_DET_PRESENT, LINK_MS))
			return 0;
		*port_reg(p, PORT_SERR) = ~0u;
		if (!comes_to(port_reg(p, PORT_TFD),
			      PORT_TFD_STS_BSY | PORT_TFD_STS_DRQ, 0, READY_MS))
			return 0;
	}
	*port_reg(p, PORT_CMD) |= PORT_CMD_ST;
	return 1;
}

/*
 * Which are over: the port says which are running, in PxSACT where commands are
 * queued and in PxCI where they are not (§5.5.3).  After a fatal error those that
 * were running are carried out by nobody, and all of them failed.
 */
static uint64_t
port_over(void *arg, uint64_t given, uint64_t *failed)
{
	struct ahci_port	*p = arg;
	uint32_t		is, running;

	is = __atomic_exchange_n(&p->raised, 0, __ATOMIC_ACQUIRE);
	if (is == 0) {		/* a deadline asks, and no interrupt came */
		is = *port_reg(p, PORT_IS);
		*port_reg(p, PORT_IS) = is;
	}
	running = *port_reg(p, p->queued && !p->plain ? PORT_SACT : PORT_CI);
	if ((is & PORT_IS_FATAL) == 0)
		return given & ~(uint64_t)running;

	p->error.is = is;
	p->error.tfd = *port_reg(p, PORT_TFD);
	p->error.serr = *port_reg(p, PORT_SERR);
	*failed = given & running;
	if (!port_restart(p)) {
		p->dead = 1;
		driver_log(p->hba->d, "port %u would not start again after an "
			   "error (PxIS 0x%08x, PxTFD 0x%08x), and is used no more",
			   p->number, p->error.is, p->error.tfd);
	}
	return given;
}

static const struct driver_commands_ops port_commands = { port_give, port_over };

/*
 * The controller's one interrupt.  A port's own status is cleared before its bit
 * in IS, which would come back otherwise, and both before it is asked what is
 * running, so that whatever ends after that raises another (§5.5.3, §10.7.2.1).
 */
static void
ahci_rang(struct driver *d, void *arg)
{
	struct ahci_hba	*h = arg;
	uint32_t	ports = *hba_reg(h, AHCI_IS), is;
	unsigned int	i, n = h->n;		/* as many since it is taken */

	(void)d;
	for (i = 0; i < n; i++)
		if (ports & (1u << h->port[i].number)) {
			is = *port_reg(&h->port[i], PORT_IS);
			*port_reg(&h->port[i], PORT_IS) = is;
			(void)__atomic_fetch_or(&h->port[i].raised, is,
						__ATOMIC_RELEASE);
		}
	*hba_reg(h, AHCI_IS) = ports;
	for (i = 0; i < n; i++)
		if (ports & (1u << h->port[i].number))
			driver_commands_look(&h->port[i].commands);
}

void
ahci_hold_interrupts(struct ahci_port *p, int held)
{
	*port_reg(p, PORT_IE) = held ? 0 : PORT_RAISES;
}

static struct ahci_cmd_hdr *
header_of(const struct ahci_port *p, unsigned int slot)
{
	return (struct ahci_cmd_hdr *)p->memory + slot;
}

/* `fis' and what it is to move, where the HBA reads its command `slot'. */
static void
write_table(struct ahci_port *p, unsigned int slot, struct ata_fis_h2d *fis,
	    const struct driver_segment *seg, unsigned int segments, int write)
{
	struct ahci_cmd_hdr	*hdr = header_of(p, slot);
	struct ahci_cmd_table	*tbl;
	const uint64_t		at = p->memory_at + TABLES_AT + slot * TABLE_BYTES;
	unsigned int		i;

	/* A queued command's slot is its tag, in the count's place. */
	if (p->queued && !p->plain)
		fis->sector_count = (uint8_t)(slot << 3);

	tbl = (struct ahci_cmd_table *)(p->memory + TABLES_AT + slot * TABLE_BYTES);
	memset(tbl, 0, TABLE_BYTES);
	memcpy(tbl->cfis, fis, sizeof *fis);
	for (i = 0; i < segments; i++) {
		tbl->prdt[i].dba = (uint32_t)seg[i].at;
		tbl->prdt[i].dbau = (uint32_t)(seg[i].at >> 32);
		tbl->prdt[i].dbc = PRDT_DBC(seg[i].bytes);
	}

	memset(hdr, 0, sizeof *hdr);
	hdr->opts = (uint16_t)(CMD_HDR_CFL(sizeof *fis / 4)
			       | (write ? CMD_HDR_W : 0));
	hdr->prdtl = (uint16_t)segments;
	hdr->ctba = (uint32_t)at;
	hdr->ctbau = (uint32_t)(at >> 32);
}

/* A command that is over has moved all of its bytes: the HBA counts them, for one that
 * was not queued (§5.4.1). */
static int
moved_whole(const struct ahci_port *p, unsigned int slot, unsigned int bytes)
{
	const uint32_t	moved = *(volatile uint32_t *)&header_of(p, slot)->prdbc;

	if ((p->queued && !p->plain) || moved == bytes)
		return 1;
	driver_log(p->hba->d, "port %u moved %u bytes of %u, and said that it was "
		   "done", p->number, moved, bytes);
	return 0;
}

kern_return_t
ahci_command(struct ahci_port *p, struct ata_fis_h2d *fis, const uint64_t *pages,
	     unsigned int bytes, int write, unsigned int ms)
{
	struct driver_segment	seg[AHCI_PAGES];
	unsigned int		i, left = bytes;
	kern_return_t		kr;
	int			slot;

	if (bytes > AHCI_PAGES * AHCI_PAGE)
		return KERN_INVALID_ARGUMENT;
	for (i = 0; left != 0; i++) {
		seg[i] = (struct driver_segment){ pages[i], left < AHCI_PAGE ? left
						  : AHCI_PAGE, 0 };
		left -= seg[i].bytes;
	}
	slot = driver_command_begin(&p->commands);
	if (slot < 0)
		return KERN_RESOURCE_SHORTAGE;
	if (p->dead) {
		driver_command_end(&p->commands, (unsigned int)slot);
		return KERN_FAILURE;
	}
	write_table(p, (unsigned int)slot, fis, seg, i, write);
	driver_command_give(&p->commands, (unsigned int)slot);
	kr = driver_command_wait(&p->commands, (unsigned int)slot, ms);
	if (kr == KERN_SUCCESS && !moved_whole(p, (unsigned int)slot, bytes))
		kr = KERN_FAILURE;
	driver_command_end(&p->commands, (unsigned int)slot);
	return kr;
}

/* Sectors from `lba' on, read or written, as the port has them asked for. */
static void
move_fis(const struct ahci_port *p, struct ata_fis_h2d *fis, uint64_t lba,
	 unsigned int sectors, int write)
{
	memset(fis, 0, sizeof *fis);
	fis->fis_type = FIS_TYPE_H2D;
	fis->flags = FIS_H2D_FLAG_CMD;
	fis->device = ATA_DEV_LBA;
	fis->lba_lo = (uint8_t)lba;
	fis->lba_mid = (uint8_t)(lba >> 8);
	fis->lba_hi = (uint8_t)(lba >> 16);
	fis->lba_lo_exp = (uint8_t)(lba >> 24);
	fis->lba_mid_exp = (uint8_t)(lba >> 32);
	fis->lba_hi_exp = (uint8_t)(lba >> 40);
	if (p->queued) {
		fis->command = write ? ATA_CMD_WRITE_FPDMA_QUEUED
				     : ATA_CMD_READ_FPDMA_QUEUED;
		fis->features = (uint8_t)sectors;
		fis->features_exp = (uint8_t)(sectors >> 8);
	} else {
		fis->command = write ? ATA_CMD_WRITE_DMA_EXT
				     : ATA_CMD_READ_DMA_EXT;
		fis->sector_count = (uint8_t)sectors;
		fis->sector_count_exp = (uint8_t)(sectors >> 8);
	}
}

kern_return_t
ahci_move(struct ahci_port *p, uint64_t lba, unsigned int sectors,
	  const uint64_t *pages, int write, unsigned int ms)
{
	struct ata_fis_h2d	fis;

	if (sectors == 0 ||
	    sectors > AHCI_PAGES * AHCI_PAGE / p->sector_bytes ||
	    lba >= p->sectors || sectors > p->sectors - lba)
		return KERN_INVALID_ARGUMENT;
	move_fis(p, &fis, lba, sectors, write);
	return ahci_command(p, &fis, pages, sectors * p->sector_bytes, write, ms);
}

int
ahci_write_command(void *arg, unsigned int slot,
		   const struct driver_disk_command *c)
{
	struct ahci_port	*p = arg;
	struct ata_fis_h2d	fis;

	if (p->dead)
		return 0;
	/* Whoever gives a flush has every slot, so nothing else reads this. */
	p->plain = c->what == DRIVER_DISK_FLUSH;
	if (p->plain) {
		memset(&fis, 0, sizeof fis);
		fis.fis_type = FIS_TYPE_H2D;
		fis.flags = FIS_H2D_FLAG_CMD;
		fis.device = ATA_DEV_LBA;
		fis.command = ATA_CMD_FLUSH_CACHE_EXT;
	} else
		move_fis(p, &fis, c->block, c->blocks, c->what == DRIVER_DISK_WRITE);
	write_table(p, slot, &fis, c->segment, c->segments,
		    c->what == DRIVER_DISK_WRITE);
	return 1;
}

int
ahci_moved_whole(void *arg, unsigned int slot, const struct driver_disk_command *c)
{
	return moved_whole(arg, slot, c->bytes);
}

/* ---- the disk on a port ---- */

/* An IDENTIFY string: two characters a word, the first in the high byte, padded
 * with spaces at the end. */
static void
ata_string(char *to, const uint16_t *words, unsigned int n)
{
	unsigned int	i;

	for (i = 0; i < n; i++) {
		to[2 * i] = (char)(words[i] >> 8);
		to[2 * i + 1] = (char)words[i];
	}
	for (i = 2 * n; i > 0 && (to[i - 1] == ' ' || to[i - 1] == '\0'); i--)
		;
	to[i] = '\0';
	driver_text(to);
}

/*
 * What the disk is.  The first command its port carries out, and it raises its
 * interrupt as every other does.
 */
static int
port_identify(struct ahci_port *p)
{
	struct ahci_hba		*h = p->hba;
	struct ata_fis_h2d	fis;
	uint16_t		id[IDENTITY_BYTES / 2];
	uint64_t		at = p->memory_at + IDENTITY_AT;
	kern_return_t		kr;
	unsigned int		i;

	memset(&fis, 0, sizeof fis);
	fis.fis_type = FIS_TYPE_H2D;
	fis.flags = FIS_H2D_FLAG_CMD;
	fis.command = ATA_CMD_IDENTIFY;
	kr = ahci_command(p, &fis, &at, IDENTITY_BYTES, 0, IDENTIFY_MS);
	if (kr != KERN_SUCCESS) {
		driver_log(h->d, "port %u: the disk was asked what it is, and "
			   "answered 0x%x (PxIS 0x%08x, PxTFD 0x%08x)", p->number,
			   kr, p->error.is, p->error.tfd);
		return 0;
	}
	for (i = 0; i < IDENTITY_BYTES / 2; i++)
		id[i] = ((volatile uint16_t *)(p->memory + IDENTITY_AT))[i];

	ata_string(p->serial, id + 10, 10);
	ata_string(p->model, id + 27, 20);
	p->sector_bytes = 512;
	/* Word 106 is there where its two highest bits are 01, and bit 12 says
	 * that 117 and 118 are how long a sector is, in words. */
	if ((id[106] & 0xD000) == 0x5000)
		p->sector_bytes = 2u * ((uint32_t)id[117] | (uint32_t)id[118] << 16);
	if (id[ATA_ID_CMD_SET_2] & ATA_ID_CMD_SET_2_LBA48)
		p->sectors = (uint64_t)id[ATA_ID_LBA48_CAP]
			     | (uint64_t)id[ATA_ID_LBA48_CAP + 1] << 16
			     | (uint64_t)id[ATA_ID_LBA48_CAP + 2] << 32
			     | (uint64_t)id[ATA_ID_LBA48_CAP + 3] << 48;
	if (p->sectors == 0 || p->sector_bytes < 512 ||
	    p->sector_bytes > AHCI_PAGE) {
		driver_log(h->d, "port %u: \"%s\" has no 48-bit addresses, or "
			   "sectors of %u bytes: not driven", p->number, p->model,
			   p->sector_bytes);
		p->sectors = 0;
		return 0;
	}

	/* Words 82 and 83 say what it has, where the two highest bits of 83 are 01, and 85
	 * what of that is on: a cache of what is written, and a command to empty it. */
	p->keeps_writes = (id[ATA_ID_CMD_SET_2] & 0xC000) == 0x4000 &&
			  (id[ATA_ID_CMD_SET_2] & (1u << 13)) != 0 &&
			  (id[82] & (1u << 5)) != 0 && (id[85] & (1u << 5)) != 0;

	p->depth = h->slots;
	if ((h->cap & CAP_SNCQ) && id[ATA_ID_SATA_CAP] != 0xFFFF &&
	    (id[ATA_ID_SATA_CAP] & ATA_ID_SATA_CAP_NCQ)) {
		unsigned int	holds = (id[ATA_ID_QUEUE_DEPTH] & 0x1F) + 1u;

		p->queued = 1;
		if (holds < p->depth)
			p->depth = holds;
	}
	driver_commands_depth(&p->commands, p->depth);
	driver_log(h->d, "port %u: \"%s\", serial \"%s\", %llu sectors of %u bytes, "
		   "%u commands at a time%s%s", p->number, p->model, p->serial,
		   (unsigned long long)p->sectors, p->sector_bytes, p->depth,
		   p->queued ? ", queued" : "", p->keeps_writes
		   ? ", writes kept in a cache" : "");
	return 1;
}

/* The port idle, as firmware or the last driver may not have left it (§10.1.2). */
static int
port_stop(struct ahci_port *p)
{
	*port_reg(p, PORT_IE) = 0;
	*port_reg(p, PORT_CMD) &= ~PORT_CMD_ST;
	if (!comes_to(port_reg(p, PORT_CMD), PORT_CMD_CR, 0, STOP_MS))
		return 0;
	*port_reg(p, PORT_CMD) &= ~PORT_CMD_FRE;
	return comes_to(port_reg(p, PORT_CMD), PORT_CMD_FR, 0, STOP_MS);
}

/*
 * Whether a device is on the port and its link is up.  The link is asked for where
 * the HBA leaves the spinning up to software (CAP.SSS, #921).
 */
static int
port_linked(struct ahci_port *p)
{
	struct ahci_hba	*h = p->hba;

	if (h->cap & CAP_SSS)
		*port_reg(p, PORT_CMD) |= PORT_CMD_SUD;
	if (!comes_to(port_reg(p, PORT_SSTS), 0x1, 0x1, SEEN_MS))
		return 0;
	if (comes_to(port_reg(p, PORT_SSTS), SSTS_DET_MASK, SSTS_DET_PRESENT,
		     LINK_MS))
		return 1;
	driver_log(h->d, "port %u: a device, and no link with it in %u ms (PxSSTS "
		   "0x%08x)", p->number, LINK_MS, *port_reg(p, PORT_SSTS));
	return 0;
}

/*
 * A port with its memory, brought up; 1 with a disk.  The device is waited for,
 * then asked what it is by its signature, and only then is ST set, which is not to
 * be before (§10.1.2).  Nothing is asked for here, so that nothing is left where
 * it goes no further: the memory is the controller's.
 */
static int
port_start(struct ahci_port *p)
{
	struct ahci_hba	*h = p->hba;
	uint64_t	fises = p->memory_at + FISES_AT;
	uint32_t	sig;

	if (!port_stop(p)) {
		driver_log(h->d, "port %u would not stop (PxCMD 0x%08x): left as "
			   "it is", p->number, *port_reg(p, PORT_CMD));
		return 0;
	}
	*port_reg(p, PORT_CLB) = (uint32_t)p->memory_at;
	*port_reg(p, PORT_CLBU) = (uint32_t)(p->memory_at >> 32);
	*port_reg(p, PORT_FB) = (uint32_t)fises;
	*port_reg(p, PORT_FBU) = (uint32_t)(fises >> 32);
	*port_reg(p, PORT_CMD) |= PORT_CMD_FRE;
	*port_reg(p, PORT_SERR) = ~0u;
	*port_reg(p, PORT_IS) = ~0u;

	if (!comes_to(port_reg(p, PORT_TFD), PORT_TFD_STS_BSY | PORT_TFD_STS_DRQ,
		      0, READY_MS)) {
		driver_log(h->d, "port %u: the device was not ready in %u ms "
			   "(PxTFD 0x%08x)", p->number, READY_MS,
			   *port_reg(p, PORT_TFD));
		return 0;
	}
	sig = *port_reg(p, PORT_SIG);
	if (sig != AHCI_SIG_ATA) {
		driver_log(h->d, "port %u: no ATA disk, its signature is 0x%08x",
			   p->number, sig);
		return 0;
	}
	*port_reg(p, PORT_IE) = PORT_RAISES;
	*port_reg(p, PORT_CMD) |= PORT_CMD_ST;
	return port_identify(p);
}

/* ---- the controller ---- */

static int
hba_reset(struct ahci_hba *h)
{
	*hba_reg(h, AHCI_GHC) |= GHC_AE;
	*hba_reg(h, AHCI_GHC) |= GHC_HR;
	return comes_to(hba_reg(h, AHCI_GHC), GHC_HR, 0, RESET_MS);
}

/* The memory of the first `n' ports, and which part is whose. */
static int
ports_memory(struct ahci_hba *h, unsigned int n)
{
	unsigned int	i, b, in;

	for (b = 0; b * PORTS_A_BUFFER < n; b++) {
		in = n - b * PORTS_A_BUFFER;
		if (in > PORTS_A_BUFFER)
			in = PORTS_A_BUFFER;
		if (driver_dma_alloc(h->d, in * PORT_BYTES, &h->memory[b])
		    != KERN_SUCCESS)
			return 0;
	}
	for (i = 0; i < n; i++) {
		b = i / PORTS_A_BUFFER;
		in = i % PORTS_A_BUFFER * PORT_BYTES;
		h->port[i].memory = (uint8_t *)(uintptr_t)h->memory[b].va + in;
		h->port[i].memory_at = h->memory[b].device_addr + in;
	}
	return 1;
}

/*
 * ahci_open() but for what a refusal owes: every way out of here that is not a
 * number of disks leaves what was asked for to ahci_close(), which gives it back
 * from wherever this had got to.
 */
static int
bring_up(struct ahci_hba *h)
{
	struct driver	*d = h->d;
	volatile void	*va = NULL;
	uint32_t	pi;
	kern_return_t	kr;
	unsigned int	i, n = 0;
	int		disks = 0;

	kr = driver_map_bar(d, AHCI_ABAR, &va, &h->size);
	if (kr != KERN_SUCCESS) {
		driver_log(d, "no registers to map: 0x%x", kr);
		return -1;
	}
	h->regs = (volatile uint8_t *)va;
	if (h->size < AHCI_PORT_BASE + AHCI_PORT_SIZE) {
		driver_log(d, "its registers are %lu bytes, too few for a port",
			   (unsigned long)h->size);
		return -1;
	}
	h->commanded = driver_config_read(d, PCI_COMMAND, &h->command)
		       == KERN_SUCCESS &&
		       driver_bus_master(d, 0) == KERN_SUCCESS;
	if (!h->commanded)
		return -1;

	/* AE before any other register is read (§3.1.2), and after the reset,
	 * which clears it.  Firmware lets go first, where it can hold on. */
	*hba_reg(h, AHCI_GHC) |= GHC_AE;
	if (*hba_reg(h, AHCI_CAP2) & CAP2_BOH) {
		*hba_reg(h, AHCI_BOHC) |= BOHC_OOS;
		if (!comes_to(hba_reg(h, AHCI_BOHC), BOHC_BOS, 0, HANDOFF_MS) &&
		    (*hba_reg(h, AHCI_BOHC) & BOHC_BB))
			(void)comes_to(hba_reg(h, AHCI_BOHC), BOHC_BOS, 0,
				       HANDOFF_BUSY_MS);
	}
	if (!hba_reset(h)) {
		driver_log(d, "it did not come out of its reset in %u ms", RESET_MS);
		return -1;
	}
	/* Reset, so that it has nobody's addresses any more. */
	if (driver_bus_master(d, 1) != KERN_SUCCESS)
		return -1;
	*hba_reg(h, AHCI_GHC) |= GHC_AE;
	h->cap = *hba_reg(h, AHCI_CAP);
	h->slots = ((h->cap >> CAP_NCS_SHIFT) & CAP_NCS_MASK) + 1;
	pi = *hba_reg(h, AHCI_PI);

	/* Without S64A it reaches 4 GiB, and says so before its first buffer
	 * (#417). */
	if (!(h->cap & CAP_S64A) &&
	    driver_dma_reach(d, AHCI_REACH_32) != KERN_SUCCESS)
		return -1;

	/* Which ports have a device, and then memory for as many. */
	for (i = 0; i < AHCI_MAX_PORTS; i++) {
		if (!(pi & (1u << i)) ||
		    AHCI_PORT_BASE + (i + 1) * AHCI_PORT_SIZE > h->size)
			continue;
		h->port[n].hba = h;
		h->port[n].number = i;
		n += port_linked(&h->port[n]) != 0;
	}
	if (!ports_memory(h, n)) {
		driver_log(d, "no memory for the commands of %u ports", n);
		return -1;
	}
	for (i = 0; i < n; i++) {
		if (driver_commands_init(&h->port[i].commands, d, &port_commands,
					 &h->port[i], h->slots) != KERN_SUCCESS)
			return -1;
		h->n = i + 1;
	}

	*hba_reg(h, AHCI_IS) = ~0u;
	kr = driver_interrupt(d, ahci_rang, h);
	if (kr != KERN_SUCCESS) {
		driver_log(d, "no interrupt to take, and no command is polled for: "
			   "0x%x", kr);
		return -1;
	}
	*hba_reg(h, AHCI_GHC) |= GHC_IE;
	driver_log(d, "AHCI %x.%x, %u command slots a port, ports 0x%x, its "
		   "interrupt %s", *hba_reg(h, AHCI_VS) >> 16,
		   (*hba_reg(h, AHCI_VS) >> 8) & 0xFF, h->slots, pi,
		   d->irq_message ? "a message" : "a line");
	for (i = 0; i < n; i++)
		disks += port_start(&h->port[i]);
	return disks;
}

int
ahci_open(struct ahci_hba *h, struct driver *d)
{
	int	disks;

	memset(h, 0, sizeof *h);
	h->d = d;
	disks = bring_up(h);
	if (disks < 0)
		ahci_close(h);
	return disks;
}

/*
 * The reset first: the controller then raises nothing and has nothing of ours to
 * read or write (§10.4.3), which has to be so before the memory goes back.  One
 * that does not come out of it keeps the memory.
 */
void
ahci_close(struct ahci_hba *h)
{
	unsigned int	i;
	int		at_rest = 1;

	if (h->commanded)
		at_rest = hba_reset(h);
	driver_interrupt_end(h->d);
	for (i = 0; i < h->n; i++)
		driver_commands_end(&h->port[i].commands);
	h->n = 0;
	for (i = 0; i < AHCI_BUFFERS; i++)
		if (at_rest)
			driver_dma_free(h->d, &h->memory[i]);
		else
			driver_dma_leave(h->d, &h->memory[i]);
	if (h->commanded)
		(void)driver_config_write(h->d, PCI_COMMAND, h->command & 0xFFFFu);
	h->commanded = 0;
	if (h->regs != NULL)
		(void)driver_unmap_region(h->d, h->regs, h->size);
	h->regs = NULL;
}
