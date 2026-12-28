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
 * ahci_module.c — AHCI driver module: match, probe, HBA init, IDENTIFY
 *
 * Implements the block_driver_ops interface for AHCI (SATA) controllers.
 * All AHCI HW logic from the original ahci_driver.c is here and in
 * ahci_io.c.
 */

#include <mach.h>
#include <mach/mach_traps.h>
#include <mach/mach_port.h>
#include <mach/thread_switch.h>	/* #921: a link waited for asleep */
#include <mach/mach_host.h>
#include <mach/clock.h>
#include <mach/clock_types.h>
#include <sa_mach.h>
#include <device/device.h>
#include <device/device_types.h>
#include <stdio.h>
#include "../block_server.h"
#include "ahci_module.h"
#include <device/pci.h>
#include "device_master.h"

/*
 * The configuration header comes from <device/pci.h> (#427).  It used to be
 * declared here AND in ahci.h, four lines apart in the same driver.
 */

/* Static state — we support one AHCI controller for now */
/*
 * 🔴 ONE STATE PER CONTROLLER, and it used to be ONE STATE.
 *
 * `probe' hands the framework a pointer through *priv, and the framework
 * keeps it in ctrl->priv for the life of that controller.  A single static
 * instance meant every controller was handed the SAME pointer, so the second
 * probe overwrote the first controller's ABAR, its port table, its DMA
 * addresses and its disk geometry -- while the first controller's partitions
 * were already registered and pointing at it.
 *
 * ⚠️ Invisible on i386 and on the default board, where there is exactly one
 * ahci controller and a singleton is indistinguishable from a correct
 * allocation.  q35 is what exposed it: that chipset has its own AHCI at
 * 0:31.2 besides the one the command line adds, so a boot there probes twice.
 *
 * 🔑 And the way it announced itself was not a crash.  The second probe found
 * no drive, failed, and left the shared state describing a port with nothing
 * on it -- so the FIRST controller's next read timed out with SSTS=0 and the
 * command engine stopped, on a port that had reported a disk and a running
 * engine minutes earlier.  The register dump is what named it: hardware that
 * says "no device" about a device it had just identified is not hardware
 * that changed its mind.
 *
 * The slot is taken but not committed until probe succeeds, so a controller
 * that fails to come up does not consume one.  Probes are sequential.
 */
static struct ahci_state ahci_st[MAX_CONTROLLERS];

/*
 * ⚠️ The region id is answered and discarded here.  It exists so a buffer's
 * OWNER can be given a capability naming it (#432), and this driver is the
 * owner of its own buffers: nobody else ever asks to map them.  Named rather
 * than passed as a null so that the day one of these is handed to another
 * server, the line that has to change is visible.
 */
static uint64_t unused_region;

static unsigned ahci_n_states;


/* ================================================================
 * PCI match — AHCI SATA controller (class 01:06:01)
 * ================================================================ */

static int
ahci_match(unsigned int vendor_device, unsigned int class_rev)
{
	return ((class_rev >> 24) & 0xFF) == PCI_CLASS_STORAGE &&
	       ((class_rev >> 16) & 0xFF) == PCI_SUBCLASS_SATA &&
	       ((class_rev >>  8) & 0xFF) == PCI_PROGIF_AHCI;
}

/* ================================================================
 * Port start / stop helpers
 * ================================================================ */

static int ahci_wait_port(struct ahci_state *st, int port,
			  unsigned int deadline_ms,
			  int (*cond)(struct ahci_state *, int));

/*
 * #921: how long a port is given to stop, and its device to be ready.  The
 * first is the specification's: "software should wait at least 500
 * milliseconds" for PxCMD.CR, and as long for PxCMD.FR (AHCI 1.3.1 §10.1.2,
 * step 3).  These were 500 reads each, and the device wait 500000 -- counts,
 * which last what a read costs and on a real controller far less than that.
 * The second is chosen: a disk at rest clears BSY once it has spun up, in
 * seconds.
 */
#define AHCI_STOP_MS		500
#define AHCI_READY_MS		10000

static int
ahci_cmd_not_running(struct ahci_state *st, int port)
{
	return !(port_read(st, port, PORT_CMD) & PORT_CMD_CR);
}

static int
ahci_fis_not_running(struct ahci_state *st, int port)
{
	return !(port_read(st, port, PORT_CMD) & PORT_CMD_FR);
}

static int
ahci_device_ready(struct ahci_state *st, int port)
{
	return !(port_read(st, port, PORT_TFD) &
		 (PORT_TFD_STS_BSY | PORT_TFD_STS_DRQ));
}

/*
 * The port idle: ST cleared and CR gone, then FRE cleared and FR gone.
 * 0 when it is; -1, said, when either did not clear in time -- and then the
 * controller may still write the port's FIS area, so nothing it was given may
 * be freed (#921).
 */
static int
ahci_port_stop(struct ahci_state *st, int port)
{
	uint32_t cmd;

	cmd = port_read(st, port, PORT_CMD);
	port_write(st, port, PORT_CMD, cmd & ~PORT_CMD_ST);
	if (ahci_wait_port(st, port, AHCI_STOP_MS, ahci_cmd_not_running) != 1) {
		printf("ahci: port %d: CR still set %u ms after ST was cleared "
		       "(PxCMD 0x%08X) (#921)\n", port, (unsigned)AHCI_STOP_MS,
		       port_read(st, port, PORT_CMD));
		return -1;
	}

	cmd = port_read(st, port, PORT_CMD);
	port_write(st, port, PORT_CMD, cmd & ~PORT_CMD_FRE);
	if (ahci_wait_port(st, port, AHCI_STOP_MS, ahci_fis_not_running) != 1) {
		printf("ahci: port %d: FR still set %u ms after FRE was cleared "
		       "(PxCMD 0x%08X) (#921)\n", port, (unsigned)AHCI_STOP_MS,
		       port_read(st, port, PORT_CMD));
		return -1;
	}
	return 0;
}

/*
 * FIS receive on, the device waited for until it is ready, then the command
 * list started.  0 when it started; -1, said, when the device never cleared
 * BSY and DRQ -- the port is not started (#921).
 */
static int
ahci_port_start(struct ahci_state *st, int port)
{
	uint32_t cmd;

	cmd = port_read(st, port, PORT_CMD);
	port_write(st, port, PORT_CMD, cmd | PORT_CMD_FRE | PORT_CMD_SUD);

	if (ahci_wait_port(st, port, AHCI_READY_MS, ahci_device_ready) != 1) {
		printf("ahci: port %d: the device was not ready in %u ms "
		       "(PxTFD 0x%08X) -- not used (#921)\n", port,
		       (unsigned)AHCI_READY_MS, port_read(st, port, PORT_TFD));
		return -1;
	}

	cmd = port_read(st, port, PORT_CMD);
	port_write(st, port, PORT_CMD, cmd | PORT_CMD_ST);
	return 0;
}

/* ================================================================
 * HBA reset
 * ================================================================ */

static int
ahci_hba_reset(struct ahci_state *st)
{
	int i;

	if (ahci_read(st, AHCI_CAP2) & CAP2_BOH) {
		ahci_write(st, AHCI_BOHC,
			   ahci_read(st, AHCI_BOHC) | BOHC_OOS);
		for (i = 0; i < 25000; i++)
			if (!(ahci_read(st, AHCI_BOHC) & BOHC_BOS))
				break;
	}

	ahci_write(st, AHCI_GHC, GHC_AE);

	ahci_write(st, AHCI_GHC, ahci_read(st, AHCI_GHC) | GHC_HR);
	for (i = 0; i < 1000000; i++)
		if (!(ahci_read(st, AHCI_GHC) & GHC_HR))
			break;
	if (ahci_read(st, AHCI_GHC) & GHC_HR) {
		printf("ahci: HBA reset timed out\n");
		return -1;
	}

	ahci_write(st, AHCI_GHC, GHC_AE);

	printf("ahci: HBA reset OK  version=0x%08X  cap=0x%08X\n",
	       ahci_read(st, AHCI_VS), ahci_read(st, AHCI_CAP));
	return 0;
}

/* ================================================================
 * Waiting for a port, on the clock (#921)
 * ================================================================ */

/*
 * A port's register waited for against the kernel's REALTIME_CLOCK, with a
 * millisecond's sleep between two looks -- never on a count of reads, as
 * virtio's requests are not since #697: a count lasts what a read costs on
 * this bus under this hypervisor.  On QEMU a link is up before the first read;
 * on a real controller it takes milliseconds after the COMRESET, and a disk
 * spinning up from rest keeps BSY for seconds.
 *
 * 1 when cond() held within deadline_ms, 0 when it did not, -1 -- said --
 * when there was no clock to bound the wait with.
 */
#define AHCI_LOOK_MS		1

static int
ahci_clock_ms(mach_port_t clk, uint64_t *ms)
{
	tvalspec_t	t;

	if (clock_get_time(clk, &t) != KERN_SUCCESS)
		return -1;
	*ms = (uint64_t)t.tv_sec * 1000u + (uint64_t)t.tv_nsec / 1000000u;
	return 0;
}

static int
ahci_wait_port(struct ahci_state *st, int port, unsigned int deadline_ms,
	       int (*cond)(struct ahci_state *, int))
{
	mach_port_t	host, clk = MACH_PORT_NULL;
	uint64_t	start, now;
	kern_return_t	kr;
	int		r;

	if (cond(st, port))
		return 1;
	host = mach_host_self();
	kr = host_get_clock_service(host, REALTIME_CLOCK, &clk);
	(void) mach_port_deallocate(mach_task_self(), host);
	if (kr == KERN_SUCCESS && ahci_clock_ms(clk, &start) != 0)
		kr = KERN_FAILURE;
	if (kr != KERN_SUCCESS) {
		printf("ahci: port %d: no clock to bound a wait with (kr=%d) "
		       "-- the port is not used rather than waited for without "
		       "end (#921)\n", port, (int)kr);
		r = -1;
	} else {
		for (;;) {
			(void) thread_switch(MACH_PORT_NULL,
					     SWITCH_OPTION_WAIT, AHCI_LOOK_MS);
			if (cond(st, port)) {
				r = 1;
				break;
			}
			if (ahci_clock_ms(clk, &now) != 0) {
				printf("ahci: port %d: the clock stopped "
				       "answering during a wait (#921)\n",
				       port);
				r = -1;
				break;
			}
			if (now - start >= deadline_ms) {
				r = 0;
				break;
			}
		}
	}
	if (clk != MACH_PORT_NULL)
		(void) mach_port_deallocate(mach_task_self(), clk);
	return r;
}

/*
 * 🔴 A CONTROLLER WITHOUT 64-BIT ADDRESSING IS NEVER HANDED MEMORY ABOVE
 * 4 GiB (#921).
 *
 * With CAP.S64A clear "the 32-bit upper bits of the port DMA Descriptor, the
 * PRD Base, and each PRD entry ... are read-only and treated as '0' by the
 * HBA" (AHCI 1.3.1, CAP in §3.1.1).  So the upper halves #520 writes are
 * dropped, and a buffer above 4 GiB is reached at the same offset in the
 * bottom 4 GiB -- a DMA into memory that belongs to somebody else.  Nothing
 * asked: a machine with more than 4 GiB, as lapsus with 12, can be handed
 * such a buffer.  1 when the controller reaches all of [pa, pa + len).
 */
static int
ahci_dma_reachable(struct ahci_state *st, vm_address_t pa, vm_size_t len)
{
	if (ahci_read(st, AHCI_CAP) & CAP_S64A)
		return 1;
	return (uint64_t)pa + (uint64_t)len <= 0x100000000ull;
}

/*
 * #417: and the kernel is told, before it gives this controller an address:
 * where an engine translates, every address began at 4 GiB, and such a
 * controller had no buffer it could use on a machine of any size.  The check
 * above stays, on what the kernel answers.
 *
 * GHC.AE first: "software shall set this bit to '1' before accessing other AHCI
 * registers" (AHCI 1.3.1, §3.1.2), and firmware may have left it clear.
 */
static int
ahci_declare_reach(struct ahci_state *st)
{
	kern_return_t	kr;

	ahci_write(st, AHCI_GHC, ahci_read(st, AHCI_GHC) | GHC_AE);
	if (ahci_read(st, AHCI_CAP) & CAP_S64A)
		return 0;

	kr = device_dma_reach(st->master_device, AHCI_BDF(st), AHCI_REACH_32);
	if (kr != KERN_SUCCESS) {
		printf("ahci: this controller addresses 4 GiB (no CAP.S64A), "
		       "and the kernel would not record it: 0x%x -- not driving "
		       "it (#417)\n", (unsigned)kr);
		return -1;
	}
	return 0;
}

/* ================================================================
 * Port discovery
 * ================================================================ */

/*
 * #921: how long a port is given.  The specification bounds none of these
 * ("software should wait for communication to be re-established as indicated
 * by PxSSTS.DET being set to 3h", AHCI 1.3.1 §10.4.2), so they are chosen, and
 * each well past what a device takes: a device answers a COMRESET in a few
 * milliseconds, its link is up in some tens, and a disk at rest spins up in
 * seconds, which is when it clears BSY.  An empty port costs the first, once.
 */
#define AHCI_LINK_SEEN_MS	50	/* anything on the wire at all */
#define AHCI_LINK_UP_MS		1000	/* and its link up, DET = 3 */

static int
ahci_link_seen(struct ahci_state *st, int port)
{
	return (port_read(st, port, PORT_SSTS) & SSTS_DET_MASK)
	    != SSTS_DET_NONE;
}

static int
ahci_link_up(struct ahci_state *st, int port)
{
	return (port_read(st, port, PORT_SSTS) & SSTS_DET_MASK)
	    == SSTS_DET_PRESENT;
}

/*
 * 🔴 THE LINK IS BROUGHT UP BEFORE THE PORT IS ASKED WHETHER A DEVICE IS
 * THERE (#921).
 *
 * The HBA reset resets every port.  On an HBA that supports staggered spin-up
 * it also clears PxCMD.SUD, and such a port sends no COMRESET, so has no link,
 * until software sets SUD again: "If staggered spin-up is supported, then it
 * is the responsibility of software to spin-up each port after the reset has
 * completed" (AHCI 1.3.1, GHC.HR in §3.1.2; and §10.4.3, "software is
 * responsible for setting the PxCMD.SUD and PxSCTL.DET fields").  SUD going
 * from 0 to 1 starts the COMRESET (§3.3.7); PxSCTL.DET is 0 after the reset,
 * and SUD set over it is the spin-up of §10.10.1's table.
 *
 * The scan read DET once, straight after the reset, and set SUD only in
 * ahci_port_start(), for the ports it had already found.  On lapsus's ICH10,
 * CAP 0xEF20FFC5 with SSS set, no port could ever be found -- its three disks
 * among them: "no device found (PI=0x0000003F)", the probe failed, and the
 * block server, with no partition anywhere, exited by design.  QEMU's
 * ich9-ahci has no SSS and answers DET = 3 from the first read, so no QEMU
 * boot could see it.  Without SSS the reset's own COMRESET still takes the
 * link some milliseconds to come back, and one read straight after it was a
 * race that only an emulator never loses.
 *
 * 1 with the link up, 0 with nothing on the wire or a link that never came
 * up (said), -1 with no clock (said).
 */
static int
ahci_port_link(struct ahci_state *st, int port)
{
	int r;

	if (ahci_read(st, AHCI_CAP) & CAP_SSS)
		port_write(st, port, PORT_CMD,
			   port_read(st, port, PORT_CMD) | PORT_CMD_SUD);

	r = ahci_wait_port(st, port, AHCI_LINK_SEEN_MS, ahci_link_seen);
	if (r != 1)
		return r;
	r = ahci_wait_port(st, port, AHCI_LINK_UP_MS, ahci_link_up);
	if (r == 0)
		printf("ahci: port %d: something is on the wire and its link "
		       "did not come up in %u ms (SStatus 0x%08X) -- not used "
		       "(#921)\n", port, (unsigned)AHCI_LINK_UP_MS,
		       port_read(st, port, PORT_SSTS));
	return r;
}

static int
ahci_port_scan(struct ahci_state *st)
{
	uint32_t pi = ahci_read(st, AHCI_PI);
	int port, link;

	st->n_ports = 0;
	for (port = 0; port < AHCI_MAX_PORTS; port++) {
		if (!(pi & (1u << port)))
			continue;

		/*
		 * 🔑 "PI says this port exists" and "this port's registers are
		 * inside what the device decodes" are two different statements,
		 * and only the first one was being made (#427).  The mapping is
		 * now the measured size of the ABAR rather than a constant big
		 * enough for any controller, so a port beyond it is a read past
		 * the end of the region -- which is exactly the case the old
		 * constant hid by mapping a page the device does not own.
		 *
		 * ⚠️ A disagreement between PI and the BAR size is the device
		 * contradicting itself, so it is said out loud rather than
		 * skipped: whichever of the two is wrong, somebody wants to
		 * know which controller said it.
		 */
		if (AHCI_PORT_BASE + ((unsigned)port + 1) * AHCI_PORT_SIZE
		    > st->abar_size) {
			printf("ahci: PI claims port %d, whose registers end "
			       "past the 0x%X bytes the ABAR measures — not "
			       "using it\n", port, (unsigned)st->abar_size);
			continue;
		}

		/* #921: the link first, then the question */
		link = ahci_port_link(st, port);
		if (link < 0)
			return -1;
		if (link == 0)
			continue;
		if (st->n_ports >= MAX_AHCI_PORTS) {
			/*
			 * 🔴 A disk dropped without a word is a disk that does
			 * not exist as far as anything above here can tell.
			 * This used to `break' in silence, so a controller
			 * with more ports than the driver holds simply had
			 * fewer disks, and nothing anywhere said which ones.
			 */
			printf("ahci: PI reports more ports than the %u this "
			       "driver holds — port %d and any after it are "
			       "not being used\n",
			       (unsigned)MAX_AHCI_PORTS, port);
			break;
		}

		/* #921: the link, and not the signature yet: PxSIG holds what
		 * the device's first D2H Register FIS said (§3.3.9), which
		 * comes once the port receives FISes -- after its start */
		printf("ahci: device on port %d, link up (SStatus 0x%08X)\n",
		       port, port_read(st, port, PORT_SSTS));
		st->ports[st->n_ports].hba_port = port;
		st->n_ports++;
	}

	if (st->n_ports == 0) {
		printf("ahci: no device found (PI=0x%08X)\n", pi);
		return -1;
	}
	printf("ahci: found %d port(s)\n", st->n_ports);
	return 0;
}

/* ================================================================
 * Port initialisation
 * ================================================================ */

static int
ahci_port_init(struct ahci_state *st, int port_idx)
{
	struct ahci_port_info *pi = &st->ports[port_idx];
	int hba_port = pi->hba_port;
	kern_return_t kr;
	vm_address_t dma_kva, dma_uva, dma_pa;

	kr = device_dma_alloc(st->master_device, AHCI_BDF(st), 4096,
			      &dma_kva, &dma_pa, &unused_region);
	if (kr != KERN_SUCCESS) {
		printf("ahci: port %d CLB/FB alloc of 4096 bytes failed "
		       "(kr=%d)\n", hba_port, (int)kr);
		return -1;
	}
	kr = device_dma_map_user(st->master_device, dma_kva, 4096,
				 mach_task_self(), &dma_uva);
	if (kr != KERN_SUCCESS) {
		printf("ahci: port %d CLB/FB map of 4096 bytes failed "
		       "(kr=%d)\n", hba_port, (int)kr);
		return -1;
	}

	pi->clb_dma  = dma_pa;
	pi->clb_uva = dma_uva;
	pi->fb_dma   = dma_pa  + 1024;
	pi->fb_uva  = dma_uva + 1024;
	pi->dma_kva = dma_kva;

	/* #921: given back by the probe's failure, as the page is recorded */
	if (!ahci_dma_reachable(st, dma_pa, 4096)) {
		printf("ahci: port %d: its command list page is at 0x%llX, past "
		       "the 4 GiB this controller can address (no CAP.S64A) -- "
		       "refused (#921)\n", hba_port, (unsigned long long)dma_pa);
		return -1;
	}

	memset((void *)dma_uva, 0, 4096);

	/* #921: the port must be idle before CLB and FB change under it */
	if (ahci_port_stop(st, hba_port) < 0)
		return 1;

	/*
	 * 🔴 THE UPPER HALVES ARE WRITTEN, not zeroed (#520).  They were
	 * literal zeros, which on i386 was the only value they could have had
	 * -- a physical address is 32 bits there, so the field and the constant
	 * agreed.  Here the allocator may return a frame above 4 GiB and the
	 * controller would have fetched its command list from the bottom of
	 * memory instead: not a failure, a DMA to somewhere real.
	 *
	 * ⚠️ Order matters.  The specification has software write the low half
	 * and then the upper, and the port must be stopped for either -- which
	 * ahci_port_stop() above has just done.
	 */
	port_write(st, hba_port, PORT_CLB,  ahci_pa_lo(pi->clb_dma));
	port_write(st, hba_port, PORT_CLBU, ahci_pa_hi(pi->clb_dma));
	port_write(st, hba_port, PORT_FB,   ahci_pa_lo(pi->fb_dma));
	port_write(st, hba_port, PORT_FBU,  ahci_pa_hi(pi->fb_dma));

	port_write(st, hba_port, PORT_SERR, ~0u);
	port_write(st, hba_port, PORT_IS,   ~0u);

	port_write(st, hba_port, PORT_IE,
		   PORT_IE_DHRE | PORT_IE_SDBE | PORT_IE_TFEE);

	if (ahci_port_start(st, hba_port) < 0)
		return 1;

	printf("ahci: port %d initialised  cmd=0x%08X  tfd=0x%08X\n",
	       hba_port,
	       port_read(st, hba_port, PORT_CMD),
	       port_read(st, hba_port, PORT_TFD));
	return 0;
}

/*
 * 🔴 A PORT THAT IS NOT A DISK THIS DRIVER DRIVES LEAVES THE TABLE (#921).
 *
 * ports[] is what get_disks() hands out, one disk per entry, so a port left in
 * it is a disk to everything above: lapsus's Marvell has one device, an ATAPI
 * one on port 7, and the controller came up as "1 disk(s)" whose MBR read the
 * device refused.  Taken out here, the port stopped first and, only once it is
 * idle, its command list and FIS area given back -- a port that would not stop
 * may still write there, and keeps them.  The table is compacted, so the
 * entries stay in port order.
 */
static int
ahci_port_drop(struct ahci_state *st, int port_idx)
{
	struct ahci_port_info *pi = &st->ports[port_idx];
	int i, kept = 0;

	/*
	 * 🔴 SILENCED FIRST (#921).  After its start the device's first D2H
	 * Register FIS set PxIS.DHRS, which PxIE enables, and nothing cleared
	 * it: the interrupt handler clears PxIS only for the ports in the
	 * table, and IS's bit for a port comes back while that port's PxIS and
	 * PxIE meet.  Once GHC.IE came on at the end of the probe the line was
	 * asserted again as soon as the handler unmasked it -- a storm on the
	 * processor taking it, which under KVM lost half its ticks of a
	 * ten-second window ("the clock stopped", five boots out of five with
	 * the CD drive on port 2, and none where the drive was sent IDENTIFY,
	 * whose submission happens to clear PxIS).  PxIE off, PxIS cleared,
	 * then IS's bit, in that order (AHCI 1.3.1 §10.1.2, step 7).
	 */
	port_write(st, pi->hba_port, PORT_IE, 0);
	port_write(st, pi->hba_port, PORT_IS, ~0u);
	ahci_write(st, AHCI_IS, 1u << pi->hba_port);
	/* read back, not assumed: what the port will interrupt with now */
	printf("ahci: port %d dropped, its interrupts off: PxIE 0x%08X, PxIS "
	       "0x%08X (#921)\n", pi->hba_port,
	       port_read(st, pi->hba_port, PORT_IE),
	       port_read(st, pi->hba_port, PORT_IS));

	if (pi->clb_uva != 0 && ahci_port_stop(st, pi->hba_port) == 0) {
		(void) vm_deallocate(mach_task_self(), pi->clb_uva, 4096);
		(void) device_dma_free(st->master_device, AHCI_BDF(st),
				       pi->dma_kva, 4096);
	} else if (pi->clb_uva != 0) {
		printf("ahci: port %d did not stop: its command list and FIS "
		       "area stay held (#921)\n", pi->hba_port);
		kept = 1;
	}
	for (i = port_idx; i + 1 < st->n_ports; i++)
		st->ports[i] = st->ports[i + 1];
	st->n_ports--;
	memset(&st->ports[st->n_ports], 0, sizeof(st->ports[0]));
	return kept ? -1 : 0;
}

/*
 * 🔴 A PROBE THAT FAILS GIVES BACK WHAT IT WAS LENT (#921).
 *
 * Every failure after the shared buffers were allocated returned with them
 * held, and with the command list and FIS area of each port it had set up:
 * the DMA region table is shared and finite, and the block server kept the
 * regions of a controller it was not driving until it died.  lapsus's ICH10
 * failed its probe so, and the kernel took its two regions back only at the
 * server's exit: "died holding DMA region 1 (4096 bytes, lent to 0
 * devices...)".  Each port is stopped and dropped first; if one would not
 * stop, the controller may still read the command table or write the data
 * buffer, and those stay held as well, said.  -1, for the caller to return.
 */
static int
ahci_probe_fail(struct ahci_state *st)
{
	int		kept = 0;
	unsigned	given = 0;

	while (st->n_ports > 0) {
		if (st->ports[0].clb_uva != 0)
			given++;
		if (ahci_port_drop(st, 0) < 0) {
			kept = 1;
			given--;
		}
	}
	if (kept) {
		printf("ahci: a port would not stop, so the command table and "
		       "the data buffer stay held too (#921)\n");
		return -1;
	}
	if (st->ct_uva != 0)
		(void) vm_deallocate(mach_task_self(), st->ct_uva,
				     AHCI_PROBE_BUF_BYTES);
	if (st->ct_kva != 0) {
		(void) device_dma_free(st->master_device, AHCI_BDF(st),
				       st->ct_kva, AHCI_PROBE_BUF_BYTES);
		given++;
	}
	if (st->data_uva != 0)
		(void) vm_deallocate(mach_task_self(), st->data_uva,
				     AHCI_PROBE_BUF_BYTES);
	if (st->data_kva != 0) {
		(void) device_dma_free(st->master_device, AHCI_BDF(st),
				       st->data_kva, AHCI_PROBE_BUF_BYTES);
		given++;
	}
	st->ct_uva = st->ct_kva = st->ct_dma = 0;
	st->data_uva = st->data_kva = st->data_dma = 0;
	printf("ahci: the probe failed, and gave back the %u DMA buffer(s) it "
	       "had been lent (#921)\n", given);
	return -1;
}

/*
 * #921: what the device on a started port is.  PxSIG holds what its first
 * D2H Register FIS said (AHCI 1.3.1 §3.3.9), so it is read here, after the
 * start has waited for the device to be ready -- the scan read it before the
 * port could receive a FIS at all, and printed 0xFFFFFFFF for every port on
 * QEMU.  1 for an ATA device; 0, said, for anything else.
 */
static int
ahci_port_is_ata(struct ahci_state *st, int port_idx)
{
	int		port = st->ports[port_idx].hba_port;
	uint32_t	sig = port_read(st, port, PORT_SIG);
	const char	*what;

	switch (sig) {
	case AHCI_SIG_ATA:
		printf("ahci: port %d: an ATA device (sig=0x%08X)\n",
		       port, sig);
		return 1;
	case AHCI_SIG_ATAPI:
		what = "an ATAPI device";
		break;
	case AHCI_SIG_PM:
		what = "a port multiplier, which this driver does not drive";
		break;
	case AHCI_SIG_SEMB:
		what = "an enclosure management bridge";
		break;
	default:
		what = "a device whose signature this driver does not know";
		break;
	}
	printf("ahci: port %d: %s (sig=0x%08X) -- not a disk this driver "
	       "drives, not used (#921)\n", port, what, sig);
	return 0;
}

/* ================================================================
 * IDENTIFY DEVICE
 * ================================================================ */

static int
ahci_identify(struct ahci_state *st, int port_idx)
{
	struct ahci_port_info *pi = &st->ports[port_idx];
	struct ata_fis_h2d fis;
	uint16_t *buf = (uint16_t *)st->data_uva;
	char model[41];
	uint32_t lba28;
	uint64_t sectors;
	unsigned int i;

	memset(&fis, 0, sizeof(fis));
	fis.fis_type = FIS_TYPE_H2D;
	fis.flags    = FIS_H2D_FLAG_CMD;
	fis.command  = ATA_CMD_IDENTIFY;
	fis.device   = 0;

	if (ahci_submit_cmd(st, port_idx, &fis, st->data_dma, 512, 0) < 0) {
		printf("ahci: IDENTIFY failed on port %d\n", pi->hba_port);
		return -1;
	}

	for (i = 0; i < 20; i++) {
		uint16_t w = buf[27 + i];
		model[i * 2]     = (char)((w >> 8) & 0xFF);
		model[i * 2 + 1] = (char)(w & 0xFF);
	}
	model[40] = '\0';
	for (i = 39; i > 0 && model[i] == ' '; i--)
		model[i] = '\0';

	/*
	 * Capacity.  Words 60-61 hold a 28-bit sector count, which the ATA
	 * spec saturates at 0x0FFFFFFF for anything past 128 GiB — a 1 TB
	 * disk reported exactly that and came out as ~131071 MB (#399).  When
	 * the device announces LBA48 the real count lives in words 100-103,
	 * so prefer that.  The I/O path already issues READ/WRITE DMA EXT and
	 * NCQ commands, so nothing else has to change to address it.
	 */
	lba28 = ((uint32_t)buf[ATA_ID_LBA28_CAP + 1] << 16) |
		 buf[ATA_ID_LBA28_CAP];
	sectors = lba28;

	if (buf[ATA_ID_CMD_SET_2] & ATA_ID_CMD_SET_2_LBA48) {
		uint64_t lba48 = 0;
		for (i = 0; i < 4; i++)
			lba48 |= (uint64_t)buf[ATA_ID_LBA48_CAP + i] << (16 * i);
		if (lba48 > sectors)
			sectors = lba48;
	}

	/*
	 * The block stack carries sector counts as uint32_t, so it can
	 * address just under 2 TiB.  Report the truth and clamp rather than
	 * truncating silently; a bigger disk stays usable up to the limit.
	 */
	if (sectors > 0xFFFFFFFFull) {
		printf("ahci: port %d has %llu sectors; clamping to the "
		       "32-bit sector limit (~2 TiB addressable)\n",
		       pi->hba_port, (unsigned long long)sectors);
		sectors = 0xFFFFFFFFull;
	}
	pi->disk_sectors = (uint32_t)sectors;

	printf("ahci: port %d model: %s\n", pi->hba_port, model);
	printf("ahci: port %d sectors: %u  capacity: ~%u MB%s\n",
	       pi->hba_port, pi->disk_sectors, pi->disk_sectors / 2048,
	       (sectors > lba28) ? " (LBA48)" : "");

	{
		uint32_t cap = ahci_read(st, AHCI_CAP);
		int hba_ncq = (cap & CAP_SNCQ) != 0;
		unsigned int hba_slots =
			((cap >> CAP_NCS_SHIFT) & CAP_NCS_MASK) + 1;
		int dev_ncq = (buf[ATA_ID_SATA_CAP] & ATA_ID_SATA_CAP_NCQ) != 0;
		unsigned int dev_qdepth = (buf[ATA_ID_QUEUE_DEPTH] & 0x1F) + 1;

		if (hba_ncq && dev_ncq) {
			pi->ncq_supported = 1;
			pi->ncq_depth = hba_slots < dev_qdepth
				    ? hba_slots : dev_qdepth;
			printf("ahci: port %d NCQ depth=%u\n",
			       pi->hba_port, pi->ncq_depth);
		} else {
			pi->ncq_supported = 0;
			pi->ncq_depth = 0;
		}

		if (hba_slots > st->batch_slots)
			st->batch_slots = hba_slots;
	}

	return 0;
}

/* ================================================================
 * Reallocate DMA buffers for detected batch_slots
 * ================================================================ */

static int
ahci_realloc_batch_buffers(struct ahci_state *st)
{
	kern_return_t	kr;
	unsigned int	ct_size;
	unsigned int	n_pages;

	/*
	 * 🔴 THE NEW BUFFERS ARE BUILT BESIDE THE OLD ONES, NOT ON TOP OF THEM
	 * (#531).
	 *
	 * This used to free first and allocate second.  When the allocation
	 * then failed it returned -1 with `st->ct_uva' and `st->ct_kva' still
	 * holding the addresses it had just released -- and the caller's
	 * "fall back to one slot" adjusts the SIZES and not the pointers.  The
	 * driver went on to use a mapping that no longer existed:
	 *
	 *	ahci: CT realloc (20480 bytes) failed
	 *	ahci: DMA realloc failed, falling back to 1 slot
	 *	exception_no_server: terminating task ... code[1]=0x29000
	 *
	 * 0x29000 was the page right after the ABAR at 0x28000, which is
	 * exactly where the mapping it had just deallocated used to be.  The
	 * block server died, and the kernel then panicked reclaiming the DMA
	 * region it was still holding -- so a failed allocation took the whole
	 * machine down.
	 *
	 * 🔑 The allocation that fails is not an unlikely one.  The region
	 * table is shared and finite (sixteen slots), so ANY task holding
	 * several of them makes this path the ordinary case rather than the
	 * exceptional one.  It was reached by dma_reclaim_test doing exactly
	 * what it is for.
	 *
	 * ⚠️ So on every failure the old buffers must still be there and still
	 * be mapped: this returns -1 having changed nothing.
	 */
	vm_address_t	new_ct_kva = 0, new_ct_dma = 0, new_ct_uva = 0;
	vm_address_t	new_data_kva = 0, new_data_uva = 0;
	vm_address_t	new_list[AHCI_MAX_SG_PAGES];
	unsigned int	new_pages = 0;
	mach_msg_type_number_t pa_count = 0;

	/*
	 * 🔴 ONE SLOT KEEPS THE PROBE'S BUFFERS, AND SO THEIR SIZES (#921).
	 *
	 * The caller sets the sizes from the slot count before this: 128 KB of
	 * data and 256 sectors of readahead for one slot.  This returned with
	 * the probe's buffers still in place, AHCI_PROBE_BUF_BYTES of data, and
	 * the sizes left as they were -- so a read of a whole slot had the
	 * controller write 124 KB past the buffer, a DMA into whatever memory
	 * follows it.  An HBA with one command slot (CAP.NCS = 0) is allowed,
	 * and lapsus's Marvell reached this with no IDENTIFY answered:
	 * "batch_slots=1  data=128 KB" over a buffer of 4 KB.
	 */
	if (st->batch_slots <= 1) {
		st->batch_data_size = AHCI_PROBE_BUF_BYTES;
		st->ra_sectors = AHCI_PROBE_SECTORS;
		return 0;
	}

	ct_size = st->batch_slots * CT_STRIDE;
	ct_size = (ct_size + 4095u) & ~4095u;

	kr = device_dma_alloc(st->master_device, AHCI_BDF(st), ct_size,
			      &new_ct_kva, &new_ct_dma, &unused_region);
	if (kr != KERN_SUCCESS) {
		printf("ahci: CT realloc (%u bytes) failed (kr=%d) — keeping "
		       "the buffers it already had\n", ct_size, (int)kr);
		return -1;
	}

	kr = device_dma_map_user(st->master_device, new_ct_kva, ct_size,
				 mach_task_self(), &new_ct_uva);
	if (kr != KERN_SUCCESS) {
		printf("ahci: CT remap failed (kr=%d) — keeping the buffers "
		       "it already had\n", (int)kr);
		(void) device_dma_free(st->master_device, AHCI_BDF(st),
				       new_ct_kva, ct_size);
		return -1;
	}

	n_pages = st->batch_slots * PRDT_PER_SLOT;
	if (n_pages > AHCI_MAX_SG_PAGES)
		n_pages = AHCI_MAX_SG_PAGES;

	{
		vm_address_t *pa_list = NULL;

		kr = device_dma_alloc_sg(st->master_device, AHCI_BDF(st),
					 n_pages, mach_task_self(),
					 &new_data_kva, &new_data_uva,
					 &pa_list, &pa_count, &unused_region);
		if (kr != KERN_SUCCESS) {
			printf("ahci: scatter-gather alloc (%u pages) failed "
			       "(kr=%d) — keeping the buffers it already "
			       "had\n", n_pages, (int)kr);
			(void) vm_deallocate(mach_task_self(), new_ct_uva,
					     ct_size);
			(void) device_dma_free(st->master_device,
					       AHCI_BDF(st), new_ct_kva,
					       ct_size);
			return -1;
		}

		if (pa_count > AHCI_MAX_SG_PAGES)
			pa_count = AHCI_MAX_SG_PAGES;

		for (unsigned p = 0; p < pa_count; p++)
			new_list[p] = pa_list[p];
		new_pages = (unsigned int) pa_count;

		/* #921: every page, and the command table, reachable */
		{
			unsigned p, far = 0;

			for (p = 0; p < new_pages; p++)
				if (!ahci_dma_reachable(st, new_list[p], 4096))
					far++;
			if (far != 0 ||
			    !ahci_dma_reachable(st, new_ct_dma, ct_size)) {
				printf("ahci: %u of %u batch pages, or the "
				       "command table, are past the 4 GiB this "
				       "controller can address (no CAP.S64A) -- "
				       "keeping the buffers it already had "
				       "(#921)\n", far, new_pages);
				(void) vm_deallocate(mach_task_self(),
						     (vm_address_t)pa_list,
						     (vm_size_t)pa_count
						     * sizeof(vm_address_t));
				(void) vm_deallocate(mach_task_self(),
						     new_data_uva,
						     n_pages * 4096u);
				(void) device_dma_free(st->master_device,
						       AHCI_BDF(st),
						       new_data_kva,
						       n_pages * 4096u);
				(void) vm_deallocate(mach_task_self(),
						     new_ct_uva, ct_size);
				(void) device_dma_free(st->master_device,
						       AHCI_BDF(st),
						       new_ct_kva, ct_size);
				return -1;
			}
		}

		/*
		 * ⚠️ Released whatever happens next.  Out-of-line memory a
		 * receiver forgets is a leak of one allocation per mount,
		 * which is the shape of leak that never gets noticed.
		 */
		(void) vm_deallocate(mach_task_self(),
				     (vm_address_t)pa_list,
				     (vm_size_t)pa_count
				     * sizeof(vm_address_t));
	}

	/*
	 * Everything the controller will need exists.  Only now do the old
	 * buffers go, and only now does any field of `st' change -- so there
	 * is no instant at which the state describes memory that is not
	 * there.
	 *
	 * ⚠️ The old ones are the probe's, which are one page each.  That is
	 * the only size they are ever allocated at, and this function is
	 * called once; if a second caller ever appears, the old size has to
	 * be carried in the state rather than written here.
	 */
	(void) vm_deallocate(mach_task_self(), st->ct_uva,
			     AHCI_PROBE_BUF_BYTES);
	(void) device_dma_free(st->master_device, AHCI_BDF(st),
			       st->ct_kva, AHCI_PROBE_BUF_BYTES);
	(void) vm_deallocate(mach_task_self(), st->data_uva,
			     AHCI_PROBE_BUF_BYTES);
	(void) device_dma_free(st->master_device, AHCI_BDF(st),
			       st->data_kva, AHCI_PROBE_BUF_BYTES);

	st->ct_kva = new_ct_kva;
	st->ct_dma = new_ct_dma;
	st->ct_uva = new_ct_uva;
	st->data_kva = new_data_kva;
	st->data_uva = new_data_uva;

	for (unsigned p = 0; p < new_pages; p++)
		st->data_dma_list[p] = new_list[p];

	st->data_n_pages = n_pages;
	st->data_dma = st->data_dma_list[0];

	st->batch_data_size = st->batch_slots * SLOT_DATA_SIZE;
	st->ra_sectors = st->batch_slots * SECTORS_PER_SLOT;

	printf("ahci: DMA reallocated: ct=%u bytes  data=%u pages "
	       "(%u KB, scatter-gather, %u slots)\n",
	       ct_size, n_pages, n_pages * 4, st->batch_slots);

	return 0;
}

/* ================================================================
 * The isolation, demonstrated rather than asserted (#432 stage 3d)
 * ================================================================ */

/*
 * Ask this controller to read a sector into a page it was never granted, and
 * require the transfer to FAIL.
 *
 * 🔴 THIS IS THE DONE-WHEN OF #432 AND NOT A DECORATION.  Everything else in
 * that issue can be true of a kernel that quietly polices nothing: the tables
 * are built, they read back, the engine says translation is on, and every
 * driver goes on working -- which is also exactly what happens if the domain
 * is never consulted.  The only observation that tells the two apart is a DMA
 * that is REFUSED, and it has to be one this code caused on purpose.
 *
 * 🔑 THE TARGET PAGE IS SAFE, AND CHOOSING IT WAS THE WHOLE DESIGN.  It is a
 * page allocated with DEVICE_DMA_NO_BDF -- real memory, wired, owned by this
 * server, and in NO device's domain.  So:
 *
 *   - if the isolation works, the read is refused and nothing is written;
 *   - if it does not, one sector lands in a page of OUR OWN that nothing
 *     reads.
 *
 * ⚠️ Every other candidate is worse.  An address past the top of memory fails
 * for a reason that is not the IOMMU; a page granted to another device
 * corrupts that device's buffer when the isolation is absent; an arbitrary
 * physical address corrupts the kernel.  A test whose failure mode is "the
 * machine is now wrong somewhere else" cannot be run on every boot.
 *
 * ⚠️ And it says so and moves on when the machine does not remap.  A default
 * boot, an i386, a board with no engine: device_dma_faults answers zero
 * because nothing was refused, which is indistinguishable from "the transfer
 * worked" -- so the verdict is read from whether the machine CAN refuse,
 * asked before the attempt rather than inferred from it.
 */
/*
 * #599: the verdict device_master.defs writes beside device_dma_faults, in one
 * place.  Between two answers about a confined device: the count moved --
 * refused; otherwise `lost' moved -- unknown, refusals may have gone
 * uncounted; otherwise not refused.  Compared with != because the counts wrap
 * modulo 2^32.
 */
enum ahci_dma_verdict { AHCI_NOT_REFUSED, AHCI_UNKNOWN, AHCI_REFUSED };

static enum ahci_dma_verdict
ahci_dma_verdict(natural_t count0, natural_t lost0, natural_t count1,
		 natural_t lost1)
{
	if (count1 != count0)
		return AHCI_REFUSED;
	if (lost1 != lost0)
		return AHCI_UNKNOWN;
	return AHCI_NOT_REFUSED;
}

/* The whole time-stamp counter: EDX:EAX, never EAX alone (#523). */
static unsigned long long
ahci_tsc(void)
{
	unsigned int lo, hi;

	__asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
	return ((unsigned long long)hi << 32) | lo;
}

/* One sector into `pa', which this controller was never granted. */
static int
ahci_read_into_ungranted(struct ahci_state *st, vm_address_t pa)
{
	struct ata_fis_h2d fis;

	memset(&fis, 0, sizeof(fis));
	fis.fis_type	= FIS_TYPE_H2D;
	fis.flags	= FIS_H2D_FLAG_CMD;
	fis.command	= ATA_CMD_READ_DMA_EXT;
	fis.device	= ATA_DEV_LBA;
	fis.sector_count = 1;
	return ahci_submit_cmd(st, 0, &fis, pa, 512, 0);
}

/*
 * #599 [iommu-spin]: a refusal the kernel had to be asked about is a failure.
 * One more refused read into the page, then 2^32 time-stamp cycles spent
 * here, in user mode and with no system call -- a processor that never goes
 * idle -- and only then the question.  The count must have moved, and the
 * refusal must already have been read out of the engines by something other
 * than the question: `undrained' is how many the question itself had to
 * read.  The idle loop was the only other reader, and a processor spinning
 * in a driver never runs it.  Each line prints the values its verdict rests
 * on, as read.
 */
static void
ahci_iommu_spin(struct ahci_state *st, vm_address_t pa)
{
	natural_t	confined = 0, c0 = 0, c1 = 0, l0 = 0, l1 = 0;
	natural_t	u0 = 0, u1 = 0;
	vm_address_t	refused = 0;
	unsigned long long t0;
	kern_return_t	kr0, kr1;
	int		rc;

	kr0 = device_dma_faults(st->master_device, AHCI_BDF(st), &confined,
				&c0, &refused, &l0, &u0);
	rc = ahci_read_into_ungranted(st, pa);
	t0 = ahci_tsc();
	while (ahci_tsc() - t0 < (1ULL << 32))
		__asm__ volatile("pause");
	kr1 = device_dma_faults(st->master_device, AHCI_BDF(st), &confined,
				&c1, &refused, &l1, &u1);

	/*
	 * #599: each outcome named for what it is (found in review: every
	 * failure said "nothing had read the engines", including a count that
	 * never moved and a failed call, and `lost' was never consulted).
	 */
	if (kr0 != KERN_SUCCESS || kr1 != KERN_SUCCESS)
		printf("ahci: [iommu-spin] WRONG — device_dma_faults failed "
		       "(kr %d, %d): the question was not answered\n",
		       kr0, kr1);
	else if (!confined)
		printf("ahci: [iommu-spin] NOT ASKED — this controller is not "
		       "confined, so nothing it reads is refused (#563)\n");
	else if (c1 != c0 && u1 == 0)
		printf("ahci: [iommu-spin] the refusal was read out while this "
		       "driver spun 2^32 cycles: count %u -> %u, undrained 0, "
		       "lost %u -> %u\n", (unsigned)c0, (unsigned)c1,
		       (unsigned)l0, (unsigned)l1);
	else if (c1 != c0)
		printf("ahci: [iommu-spin] WRONG — after 2^32 cycles of "
		       "spinning, count %u -> %u but the question itself read "
		       "%u of them out: nothing had read the engines but the "
		       "question\n", (unsigned)c0, (unsigned)c1, (unsigned)u1);
	else if (l1 != l0)
		printf("ahci: [iommu-spin] UNKNOWN — the count stood at %u and "
		       "lost moved %u -> %u: the refusal may have been dropped "
		       "(the read returned %d)\n", (unsigned)c1, (unsigned)l0,
		       (unsigned)l1, rc);
	else
		printf("ahci: [iommu-spin] WRONG — the count stood at %u and "
		       "lost at %u: the read left no record and nothing said "
		       "one was lost -- refused unrecorded, or not refused at "
		       "all (the [iommu] line says which it saw; the read "
		       "returned %d)\n", (unsigned)c1, (unsigned)l1, rc);
}

/*
 * #599, #686 [iommu-burst]: eight refused reads, and every one recorded.
 * Each is asked about before the next is made, and the question reads the
 * engines out.  A VT-d engine "may collapse additional faults from the same
 * source-id" while one of its records is unread (Rev 5.20 §7.2.1), and
 * QEMU's does, so eight reads made back to back promise one record, not
 * eight: on victus each of eight such bursts left exactly one.  What an
 * engine does promise is that once a device's records are read out, its
 * next fault is recorded.  So after each read the count must have grown,
 * or `lost' must have moved.  By how much is not asked: a read left one
 * record in every boot on victus, and two in the boot where the burst this
 * replaced, which scaled by the first read's count, expected sixteen
 * (#686).  A read that moves nothing is a refusal gone missing, or an
 * engine that has stopped logging.
 */
#define AHCI_BURST	8u

static void
ahci_iommu_burst(struct ahci_state *st, vm_address_t pa, int asked)
{
	natural_t	confined = 0, c0 = 0, c = 0, c1 = 0, l0 = 0, l = 0;
	natural_t	l1 = 0, u = 0, missing = 0;
	vm_address_t	refused = 0;
	kern_return_t	kr;
	unsigned	i;

	if (!asked) {
		printf("ahci: [iommu-burst] NOT ASKED — the first refused read "
		       "was not seen recorded, so there is nothing to repeat\n");
		return;
	}
	kr = device_dma_faults(st->master_device, AHCI_BDF(st), &confined,
			       &c0, &refused, &l0, &u);
	c = c0;
	l = l0;
	for (i = 0; i < AHCI_BURST && kr == KERN_SUCCESS; i++) {
		(void) ahci_read_into_ungranted(st, pa);
		kr = device_dma_faults(st->master_device, AHCI_BDF(st),
				       &confined, &c1, &refused, &l1, &u);
		if (kr == KERN_SUCCESS && c1 == c && l1 == l)
			missing++;
		c = c1;
		l = l1;
	}
	if (kr != KERN_SUCCESS) {
		/* #599: a failed call leaves zeros, which are not answers */
		printf("ahci: [iommu-burst] WRONG — device_dma_faults failed "
		       "(kr %d) after %u reads: the question was not "
		       "answered\n", kr, i);
		return;
	}
	if (missing == 0)
		printf("ahci: [iommu-burst] %u refused reads, each asked about "
		       "before the next: %u recorded, lost %u -> %u — every "
		       "one recorded, or counted as lost\n", AHCI_BURST,
		       (unsigned)(c - c0), (unsigned)l0, (unsigned)l);
	else
		printf("ahci: [iommu-burst] WRONG — %u of %u refused reads, "
		       "each asked about before the next, moved neither the "
		       "count (%u recorded) nor lost (%u): refusals went "
		       "missing and nothing said so\n", (unsigned)missing,
		       AHCI_BURST, (unsigned)(c - c0), (unsigned)l);
}

static void
ahci_iommu_selftest(struct ahci_state *st)
{
	vm_address_t	kva = 0, pa = 0;
	natural_t	confined = 0, before = 0, after = 0;
	natural_t	lost0 = 0, lost1 = 0, undrained = 0;
	vm_address_t	refused = 0;
	enum ahci_dma_verdict v;
	kern_return_t	kr;
	int		rc;

	if (st->n_ports == 0)
		return;

	/*
	 * #599 [iommu-bdf]: a bdf that is not a device is refused, not
	 * answered "nothing refused, not confined".  Before the confined
	 * check, so that every target asks it: i386 answers it too.
	 */
	kr = device_dma_faults(st->master_device, 0x10000, &confined, &before,
			       &refused, &lost0, &undrained);
	if (kr == KERN_INVALID_ARGUMENT)
		printf("ahci: [iommu-bdf] a bdf that is not a device (0x10000) "
		       "is refused (kr=%d)\n", kr);
	else
		printf("ahci: [iommu-bdf] WRONG — a bdf that is not a device "
		       "(0x10000) was answered (kr=%d, confined %u, count %u)\n",
		       kr, (unsigned)confined, (unsigned)before);

	/*
	 * 🔑 ASKED BEFORE, so that "no faults" afterwards means something.  A
	 * count read only after the attempt cannot tell a refusal that
	 * happened from one that happened earlier, and cannot tell either from
	 * a machine that never refuses anything.
	 */
	kr = device_dma_faults(st->master_device, AHCI_BDF(st),
			       &confined, &before, &refused, &lost0,
			       &undrained);
	if (kr != KERN_SUCCESS)
		return;

	/*
	 * 🔴 AND IF THIS DEVICE IS NOT CONFINED, THERE IS NOTHING TO
	 * DEMONSTRATE.  A default boot, an i386, a board with no engine: the
	 * DMA below would succeed, and printing "nothing is policing its DMA"
	 * there is true and useless -- an alarm on every boot of every machine
	 * that never asked to be policed.  Said once, quietly, and skipped.
	 */
	if (!confined) {
		printf("ahci: [iommu] this controller is not in a domain — "
		       "its DMA reaches all of memory, as it always has\n");
		return;
	}

	kr = device_dma_alloc(st->master_device, DEVICE_DMA_NO_BDF, 4096,
			      &kva, &pa, &unused_region);
	if (kr != KERN_SUCCESS)
		return;

	printf("ahci: [iommu] asking port 0 to read one sector into "
	       "0x%08lX, a page granted to no device\n", (unsigned long)pa);

	rc = ahci_read_into_ungranted(st, pa);

	kr = device_dma_faults(st->master_device, AHCI_BDF(st),
			       &confined, &after, &refused, &lost1, &undrained);
	v = ahci_dma_verdict(before, lost0, after, lost1);

	/*
	 * 🔥 AND THE COMMAND REPORTS SUCCESS.  rc comes back 0: the controller
	 * cleared CI, raised no task-file error, and told this driver the read
	 * was done -- while not one byte reached memory.  That is not a defect
	 * in the engine or in AHCI; a DMA write refused on the bus is not an
	 * ATA error, and there is nowhere for the device to put it.
	 *
	 * 🔑 WHICH IS THE ARGUMENT FOR device_dma_faults() IN ONE LINE.  Every
	 * symptom available to a driver says the transfer worked, so a driver
	 * that could not ask the kernel would go looking for a corrupt disk.
	 */
	if (kr == KERN_SUCCESS && v == AHCI_REFUSED && refused != 0)
		printf("ahci: [iommu] refused at 0x%08lX — and the command "
		       "returned %d, so the device never noticed: the domain "
		       "is enforced, and only the kernel can say so\n",
		       (unsigned long)refused, rc);
	/*
	 * ⚠️ REFUSED, AND THE ENGINE DID NOT SAY WHERE.  Reported apart from
	 * the case above rather than printed as "at 0x00000000", which is an
	 * address and would be read as one.  It is what QEMU's amd-iommu does:
	 * the refusal is real and the address quadword of its event is zero.
	 */
	else if (kr == KERN_SUCCESS && v == AHCI_REFUSED)
		printf("ahci: [iommu] refused %u time(s), and the command "
		       "returned %d — but the engine recorded no address, so "
		       "the refusal is known and the page is not\n",
		       (unsigned)(after - before), rc);
	/*
	 * #599: no refusal recorded, and the kernel says refusals may have
	 * gone uncounted in between -- neither a pass nor a hole.
	 */
	else if (kr == KERN_SUCCESS && v == AHCI_UNKNOWN)
		printf("ahci: [iommu] UNKNOWN — no refusal recorded, and the "
		       "kernel may have lost some in between (lost %u -> %u); "
		       "the command returned %d\n", (unsigned)lost0,
		       (unsigned)lost1, rc);
	else if (rc < 0)
		printf("ahci: [iommu] WRONG — the transfer failed (%d) and no "
		       "refusal was recorded: blocked, but not by anything that "
		       "said so\n", rc);
	else
		printf("ahci: [iommu] WRONG — the transfer succeeded into a page "
		       "this device was never granted, though the kernel says "
		       "it is confined: the domain is built and not enforced\n");

	ahci_iommu_spin(st, pa);
	ahci_iommu_burst(st, pa, kr == KERN_SUCCESS && v == AHCI_REFUSED);
	device_dma_free(st->master_device, DEVICE_DMA_NO_BDF, kva, 4096);
}

/* ================================================================
 * Probe — full AHCI controller initialisation
 * ================================================================ */

static int
ahci_probe(unsigned int bus, unsigned int slot, unsigned int func,
	   mach_port_t master_dev, mach_port_t irq,
	   const struct pci_bar_region *bars, unsigned int n_bars,
	   void **priv)
{
	struct ahci_state *st;

	if (ahci_n_states >= MAX_CONTROLLERS) {
		printf("ahci: %u controllers already, and the framework holds "
		       "no more — refusing to probe %u:%u.%u\n",
		       ahci_n_states, bus, slot, func);
		return -1;
	}
	st = &ahci_st[ahci_n_states];
	memset(st, 0, sizeof(*st));
	kern_return_t kr;
	const struct pci_bar_region *abar_region;
	unsigned int abar_index;
	vm_size_t abar_mapped_size = 0;
	uint64_t abar_phys;
	unsigned int cmd_reg, irq_reg;
	int i;
	int line_held = 0;	/* #1132: the interrupt line registered */

	st->pci_bus  = bus;
	st->pci_slot = slot;
	st->pci_func = func;
	st->master_device = master_dev;
	st->batch_slots = 1;

	/*
	 * The ABAR, from the regions the HAL decoded (#427).
	 *
	 * 🔑 Found by the SLOT it starts at and not by index.  AHCI puts the
	 * ABAR in slot 5, and slot 5 is not region 5: this controller reports
	 * two regions, an I/O one at slot 4 and this one, so indexing would
	 * have read the wrong one on the machine it was written for.
	 *
	 * ⚠️ Slot 5 can only be 32 bits wide -- a 64-bit BAR there would need
	 * a slot 6, which a type 0 header does not have -- so this driver
	 * never meets the two-slot case.  The lookup goes through the decode
	 * anyway, because the reason it is safe is a property of the standard
	 * and not something this file should be asserting on its own.
	 */
	abar_region = NULL;
	abar_index  = 0;
	for (i = 0; i < (int)n_bars; i++)
		if (bars[i].slot == 5 && !(bars[i].flags & PCI_REGION_IO)) {
			abar_region = &bars[i];
			abar_index  = (unsigned int)i;
		}

	if (abar_region == NULL) {
		printf("ahci: no memory region at BAR slot 5 among %u "
		       "region(s) — this is not an AHCI controller, or the "
		       "HAL did not decode it\n", n_bars);
		return -1;
	}
	abar_phys = abar_region->base;
	printf("ahci: ABAR phys = 0x%08X%08X  size = 0x%08X%08X\n",
	       (unsigned int)(abar_phys >> 32),
	       (unsigned int)(abar_phys & 0xFFFFFFFFu),
	       (unsigned int)(abar_region->size >> 32),
	       (unsigned int)(abar_region->size & 0xFFFFFFFFu));

	/*
	 * 🔴 THE SIZE IS THE DEVICE'S ANSWER, NOT THIS DRIVER'S GUESS (#427).
	 *
	 * This mapped a constant 8 KiB, on the grounds that 0x100 + 32 * 0x80
	 * covers every port a controller can have.  The controller these suites
	 * boot on answers for 4 KiB, so the second page of the mapping was
	 * whatever physical memory happens to follow the ABAR -- reachable
	 * through `st->abar', writable, and silent, because a mapping does not
	 * have to reach a device to succeed.
	 *
	 * ⚠️ A size of zero is refused rather than treated as a small region --
	 * what it means is below -- and mapping zero bytes would fail later and
	 * further away.  Below 0x100 there is not even a generic host control
	 * block, so the driver could not read CAP to find out what it is
	 * talking to.
	 */
	if (abar_region->size == 0) {
		/*
		 * Zero is not a measurement of 0 bytes.  It is what the
		 * registry holds for a region the HAL did not size -- a
		 * refused step of its probe, which pci_scan names in its own
		 * line (#577) -- and for one it measured as decoding nothing,
		 * which pci_scan drops from its copy but the registry keeps.
		 * Either way there is no window here to drive.
		 */
		printf("ahci: BAR5 has no size: the HAL did not measure it, or "
		       "measured it decoding nothing (pci_scan's lines say "
		       "which) — refusing to drive it\n");
		return -1;
	}
	if (abar_region->size < AHCI_PORT_BASE) {
		printf("ahci: BAR5 measures 0x%08X%08X bytes, which is less "
		       "than the 0x%X a host control block occupies — refusing "
		       "to drive it\n",
		       (unsigned int)(abar_region->size >> 32),
		       (unsigned int)(abar_region->size & 0xFFFFFFFFu),
		       AHCI_PORT_BASE);
		return -1;
	}
	st->abar_size = (vm_size_t)abar_region->size;

	/*
	 * Enable PCI memory space, and the bus master once it has been reset.
	 *
	 * 🔴 NOT BEFORE (#1216): a controller that was stopped with its last
	 * driver's claim has that one's addresses still, whose memory is
	 * somebody else's by now, and would go on with them.
	 *
	 * ⚠️ Both halves checked, as virtio_blk's are since #570 (#577).  The
	 * write discarded its answer, and a refused read skipped it without a
	 * word, so the probe went on with whatever the register already held.
	 * On QEMU's board that was memory decoding and bus mastering, left on
	 * by the firmware and put back by pci_scan, and the probe worked by
	 * luck.  On a controller that did not have them, every ABAR read
	 * returns all ones FROM THE BUS -- the absent-device value, with no
	 * refusal left anywhere to say why -- and a controller that cannot
	 * master the bus never moves a byte of the DMA set up next.  A driver
	 * the kernel will not let configure its own device does not drive it.
	 */
	kr = device_pci_config_read(master_dev, bus, slot, func,
				    PCI_COMMAND, &cmd_reg);
	if (kr == KERN_SUCCESS) {
		cmd_reg = (cmd_reg & ~PCI_CMD_BUS_MASTER) | PCI_CMD_MEM_ENABLE;
		kr = device_pci_config_write(master_dev, bus, slot, func,
					     PCI_COMMAND, cmd_reg);
	}
	if (kr != KERN_SUCCESS) {
		printf("ahci %u:%u.%u: the kernel refused the command register "
		       "(kr=%d) — memory decoding and bus mastering cannot be "
		       "checked or turned on; not probing (#577)\n", bus, slot,
		       func, (int)kr);
		return -1;
	}

	/* Read IRQ */
	kr = device_pci_config_read(master_dev, bus, slot, func,
				    PCI_INTERRUPT_LINE, &irq_reg);
	if (kr == KERN_SUCCESS) {
		st->ahci_irq = irq_reg & 0xFF;
		printf("ahci: IRQ = %u\n", st->ahci_irq);
	}

	/* Map ABAR */
	/*
	 * #427: no casts on either side any more.  This was
	 *
	 *	device_mmio_map(..., bar5 & ~0xFu, ..., (unsigned int *)&st->abar)
	 *
	 * -- a four-byte store into a pointer that is eight bytes wide on the
	 * target this is being ported to.  The driver was written correctly
	 * against a contract that was wrong, and the contract is what changed:
	 * the RPC now carries vm_address_t in and out, so the physical address
	 * goes in whole and the user address comes back whole.
	 */
	/*
	 * ── The region, not the address (#511) ───────────────────────────
	 *
	 * 🔴 THIS USED TO PASS A PHYSICAL ADDRESS, which meant the driver had
	 * to find out where its own registers were and then ask for that
	 * number -- and the number could have been anybody's.  It says WHICH
	 * region now, and the kernel supplies both the address and the width
	 * from what it measured when it handed the device over.
	 *
	 * 🔑 AND THE TWO DECODES CHECK EACH OTHER.  The HAL's list and the
	 * kernel's are built by different code walking the same slots, so the
	 * position of the ABAR in one is the position in the other -- which is
	 * a coincidence until something compares them.  The size that comes
	 * back is compared with the size the HAL measured, so two decodes that
	 * disagreed would say so here rather than handing this driver a window
	 * onto a different region of its own device.
	 *
	 * ⚠️ The comment above this one warns that slot 5 is not region 5.
	 * That is exactly the confusion this comparison exists to catch.
	 */
	kr = device_region_map(master_dev, AHCI_BDF(st), abar_index,
			       mach_task_self(),
			       (vm_address_t *)&st->abar, &abar_mapped_size);
	if (kr != KERN_SUCCESS) {
		printf("ahci: device_region_map(region %u) failed (kr=%d)\n",
		       abar_index, (int)kr);
		return -1;
	}
	if ((uint64_t)abar_mapped_size != abar_region->size) {
		printf("ahci: region %u is %llu bytes to the kernel and %llu "
		       "to the HAL — the two decodes disagree, so this is not "
		       "the ABAR\n", abar_index,
		       (unsigned long long)abar_mapped_size,
		       (unsigned long long)abar_region->size);
		return -1;
	}
	/*
	 * ⚠️ %p and not %08X.  It was the latter, which on i386 printed the
	 * whole address and here would print its bottom half -- the exact
	 * "printed a vm_offset_t with %x" that <mach/x86_64/vm_types.h> names.
	 * A diagnostic that lies about an address is worse than none: it is the
	 * line somebody reads while looking for why a mapping is wrong.
	 */
	printf("ahci: ABAR mapped at uva=%p\n", (void *)st->abar);

	if (ahci_declare_reach(st) < 0)
		return -1;

	/*
	 * ⚠️ These four say what was asked for and what came back.  They used
	 * to say only that they had failed, and each of them ends the probe --
	 * the whole controller leaves the run, with its disks, and the only
	 * trace is one line that names no cause.  Roughly half of the -smp 4
	 * boots in every campaign since #529 have taken one of these paths and
	 * nobody could tell from a log which resource had run out.
	 */

	/* Initial CT buffer (1 page) */
	kr = device_dma_alloc(master_dev, AHCI_BDF(st), 4096,
			      &st->ct_kva, &st->ct_dma, &unused_region);
	if (kr != KERN_SUCCESS) {
		printf("ahci: CT alloc of 4096 bytes failed (kr=%d)\n",
		       (int)kr);
		return -1;
	}
	kr = device_dma_map_user(master_dev, st->ct_kva, 4096,
				 mach_task_self(), &st->ct_uva);
	if (kr != KERN_SUCCESS) {
		printf("ahci: CT map of 4096 bytes failed (kr=%d)\n", (int)kr);
		st->ct_uva = 0;
		return ahci_probe_fail(st);
	}

	/* Initial data buffer (1 page) */
	kr = device_dma_alloc(master_dev, AHCI_BDF(st), AHCI_PROBE_BUF_BYTES,
			      &st->data_kva, &st->data_dma, &unused_region);
	if (kr != KERN_SUCCESS) {
		printf("ahci: data alloc of %u bytes failed (kr=%d)\n",
		       (unsigned)AHCI_PROBE_BUF_BYTES, (int)kr);
		st->data_kva = 0;
		return ahci_probe_fail(st);
	}
	kr = device_dma_map_user(master_dev, st->data_kva,
				 AHCI_PROBE_BUF_BYTES,
				 mach_task_self(), &st->data_uva);
	if (kr != KERN_SUCCESS) {
		printf("ahci: data map of %u bytes failed (kr=%d)\n",
		       (unsigned)AHCI_PROBE_BUF_BYTES, (int)kr);
		st->data_uva = 0;
		return ahci_probe_fail(st);
	}

	st->data_dma_list[0] = st->data_dma;
	st->data_n_pages = 1;

	if (!ahci_dma_reachable(st, st->ct_dma, 4096) ||
	    !ahci_dma_reachable(st, st->data_dma, AHCI_PROBE_BUF_BYTES)) {
		printf("ahci: the command table (0x%llX) or the data buffer "
		       "(0x%llX) is past the 4 GiB this controller can address "
		       "(no CAP.S64A) -- refused (#921)\n",
		       (unsigned long long)st->ct_dma,
		       (unsigned long long)st->data_dma);
		return ahci_probe_fail(st);
	}

	printf("ahci: DMA: ct at 0x%08lX, data at 0x%08lX — the addresses\n\t       the controller is programmed with, not where the memory is\n",
	       (unsigned long) st->ct_dma,
	       (unsigned long) st->data_dma);

	/* HBA reset + AHCI enable */
	if (ahci_hba_reset(st) < 0)
		return ahci_probe_fail(st);
	kr = device_pci_config_write(master_dev, bus, slot, func, PCI_COMMAND,
				     cmd_reg | PCI_CMD_BUS_MASTER);
	if (kr != KERN_SUCCESS) {
		printf("ahci %u:%u.%u: the kernel refused the command register "
		       "(kr=%d) — bus mastering cannot be turned on; not "
		       "probing (#1216)\n", bus, slot, func, (int)kr);
		return ahci_probe_fail(st);
	}

	/* Find and init ports */
	if (ahci_port_scan(st) < 0)
		return ahci_probe_fail(st);

	/*
	 * #921: a port whose device never became ready, or that is not an ATA
	 * device, leaves the table; an allocation that fails still fails the
	 * probe, as it did.
	 */
	for (i = 0; i < st->n_ports; ) {
		int r = ahci_port_init(st, i);

		if (r < 0)
			return ahci_probe_fail(st);
		if (r > 0 || !ahci_port_is_ata(st, i)) {
			ahci_port_drop(st, i);
			continue;
		}
		i++;
	}

	/*
	 * Identify disks and detect batch slots.
	 *
	 * 🔴 #921: A PORT WHOSE IDENTIFY FAILS IS NOT A DISK.  Its answer was
	 * dropped, so the port stayed in the table -- a disk of no sectors and
	 * no model to everything above, whose MBR the block server then tried
	 * to read.  It leaves the table now; and a controller left with no
	 * disk fails its probe instead of being bound with none.  IDENTIFY is
	 * polled -- GHC.IE is set at the end of the probe -- so the interrupt
	 * line is registered after this, and a probe that fails here holds
	 * none.
	 */
	for (i = 0; i < st->n_ports; ) {
		if (ahci_identify(st, i) < 0) {
			/* not judged here (#839): IDENTIFY DEVICE is ATA's command */
			printf("ahci: port %d: no answer to IDENTIFY DEVICE -- "
			       "not a disk, not used (#921)\n",
			       st->ports[i].hba_port);
			ahci_port_drop(st, i);
			continue;
		}
		i++;
	}
	if (st->n_ports == 0) {
		printf("ahci: no disk on this controller among the devices "
		       "its ports answered with -- not driving it (#921)\n");
		return ahci_probe_fail(st);
	}

	/*
	 * Register IRQ.
	 *
	 * 🔴 A LINE NOT HELD LEAVES THE CONTROLLER QUIET (#1132).  The answer
	 * was read only to print a success, and GHC.IE was set below whatever
	 * it was.  On the e1000e board this controller and the virtio-blk disk
	 * both raise line 11, the kernel takes one registration per line
	 * whoever asks, and virtio's came first.  The controller then
	 * interrupted on a line whose notifications went to virtio's handler,
	 * and nothing cleared its PxIS, which a command's end sets and only
	 * the next submission clears: the line was up whenever the controller
	 * was idle, rang again at each unmask, and processor 1, taking it at
	 * SPLHI inside device_intr_enable (#857), lost more than half its
	 * ticks.  The commands are polled (#914), so a controller without its
	 * line loses nothing by keeping GHC.IE clear.
	 */
	if (st->ahci_irq > 0 && st->ahci_irq < 16) {
		kr = device_intr_register(master_dev, st->ahci_irq, irq,
					  MACH_MSG_TYPE_MAKE_SEND);
		if (kr == KERN_SUCCESS) {
			printf("ahci: IRQ %u registered\n", st->ahci_irq);
			line_held = 1;
		} else
			printf("ahci: IRQ %u not registered: 0x%x, %s -- the "
			       "controller's interrupt stays off, its commands "
			       "polled (#1132)\n", st->ahci_irq, (unsigned)kr,
			       kr == KERN_RESOURCE_SHORTAGE
			       ? "the line is registered already"
			       : kr == KERN_NO_ACCESS
			       ? "the line is another task's"
			       : "refused");
	} else
		printf("ahci: IRQ %u is not a line this driver can register "
		       "-- the controller's interrupt stays off, its commands "
		       "polled (#1132)\n", st->ahci_irq);

	st->batch_data_size = st->batch_slots * SLOT_DATA_SIZE;
	st->ra_sectors = st->batch_slots * SECTORS_PER_SLOT;

	if (ahci_realloc_batch_buffers(st) < 0) {
		/*
		 * 🔑 THIS IS ONLY CORRECT BECAUSE THE FAILURE CHANGED NOTHING
		 * (#531).  What is being restored here are the SIZES; the
		 * buffers themselves are the probe's single-page ones, still
		 * allocated and still mapped, because ahci_realloc_batch_
		 * buffers() now builds the new pair beside the old and frees
		 * the old only once both have succeeded.
		 *
		 * ⚠️ When it freed first, these three lines described one-slot
		 * buffers that did not exist, and the next use of st->ct_uva
		 * faulted on an unmapped page.  The block server died and the
		 * kernel panicked reclaiming the DMA region it still held --
		 * from a failed allocation.
		 */
		printf("ahci: DMA realloc failed, falling back to the probe's "
		       "single page — %u bytes of data, %u sectors of "
		       "readahead\n",
		       AHCI_PROBE_BUF_BYTES, AHCI_PROBE_SECTORS);
		st->batch_slots = 1;
		st->batch_data_size = AHCI_PROBE_BUF_BYTES;
		st->ra_sectors = AHCI_PROBE_SECTORS;
		st->data_n_pages = 1;
	}
	/* #921: the sizes the buffers have, said after they have them */
	printf("ahci: batch_slots=%u  data=%u KB  readahead=%u sectors\n",
	       st->batch_slots, st->batch_data_size / 1024, st->ra_sectors);

	/*
	 * Enable AHCI global interrupt delivery (#222).  Safe now that the
	 * kernel masks the line at the PIC on each forwarded notification
	 * and the userspace handler re-unmasks via device_intr_enable after
	 * clearing PORT_IS — no level-triggered storm.
	 *
	 * 🔴 On a line this task holds, and on no other (#1132): see the
	 * registration above.  The register is read back and said either way:
	 * IE set on the line held, and clear without one, since the HBA reset
	 * left it clear and nothing else here may set it.
	 */
	if (line_held)
		ahci_write(st, AHCI_GHC, ahci_read(st, AHCI_GHC) | GHC_IE);
	{
		uint32_t	ghc = ahci_read(st, AHCI_GHC);
		int		ie = (ghc & GHC_IE) != 0;

		if (ie != line_held)
			printf("ahci: GHC read back 0x%08X, IE %s -- WRONG: the "
			       "controller %s (#1132)\n", ghc,
			       ie ? "set" : "clear",
			       ie ? "interrupts on a line it does not hold"
				  : "does not interrupt on the line it holds");
		else
			printf("ahci: GHC read back 0x%08X, IE %s: the controller "
			       "%s (#1132)\n", ghc, ie ? "set" : "clear",
			       ie ? "interrupts on its line"
				  : "does not interrupt");
	}

	ahci_iommu_selftest(st);

	ahci_n_states++;		/* committed: this controller came up */

	*priv = st;
	return 0;
}

/* ================================================================
 * get_disks — return disk info for each port
 * ================================================================ */

static int
ahci_get_disks(void *priv, struct blk_disk_info *info, int max_disks)
{
	struct ahci_state *st = (struct ahci_state *)priv;
	int i, count;

	count = st->n_ports;
	if (count > max_disks)
		count = max_disks;

	for (i = 0; i < count; i++) {
		info[i].total_sectors    = st->ports[i].disk_sectors;
		info[i].ncq_supported    = st->ports[i].ncq_supported;
		info[i].ncq_depth        = st->ports[i].ncq_depth;
		info[i].max_transfer_bytes = st->batch_data_size;
	}

	return count;
}

/* ================================================================
 * Module ops callbacks — delegate to ahci_io.c
 * ================================================================ */

static int
ahci_mod_read_sectors(void *priv, int disk, uint32_t lba,
		      unsigned int count,
		      vm_offset_t *buf, unsigned int *buf_size)
{
	struct ahci_state *st = (struct ahci_state *)priv;
	unsigned int total = count * SECTOR_SIZE;
	unsigned int offset, chunk;

	/*
	 * 🔴 EACH CHUNK IS COPIED OUT AS IT ARRIVES, and it used to be one
	 * memcpy of `total' AFTER the loop (#531).
	 *
	 * Every round of the loop reads into the SAME bounce buffer, so a
	 * transfer that needed more than one round left only the last chunk
	 * there -- and the copy afterwards took `total' bytes from a buffer
	 * holding `chunk'.  Two defects in one line: the caller was handed
	 * whatever followed the buffer in place of everything but the tail,
	 * and the read ran off the end of the mapping.
	 *
	 * ⚠️ It was invisible in the ordinary configuration and that is the
	 * whole reason it lasted: batch_data_size is four megabytes there and
	 * readahead is capped at the same figure, so the loop runs exactly
	 * once and `total == chunk'.  It fires the moment the driver falls
	 * back to the probe's single page -- which, until the two commits
	 * before this one, it never survived long enough to do.
	 */
	{
		kern_return_t	kr;
		vm_offset_t	out;

		kr = vm_allocate(mach_task_self(), &out, total, TRUE);
		if (kr != KERN_SUCCESS)
			return -1;

		for (offset = 0; offset < total; offset += chunk) {
			unsigned int batch_sects;

			chunk = total - offset;
			if (chunk > st->batch_data_size)
				chunk = st->batch_data_size;
			batch_sects = chunk / SECTOR_SIZE;

			if (ahci_submit_batch(st, disk,
					      lba + offset / SECTOR_SIZE,
					      batch_sects, 0) < 0) {
				(void) vm_deallocate(mach_task_self(), out,
						     total);
				return -1;
			}

			memcpy((void *)(out + offset),
			       (void *)st->data_uva, chunk);
		}

		*buf = out;
		*buf_size = total;
	}
	return 0;
}

static int
ahci_mod_write_sectors(void *priv, int disk, uint32_t lba,
		       unsigned int count,
		       vm_offset_t buf, unsigned int size)
{
	struct ahci_state *st = (struct ahci_state *)priv;
	unsigned int total = count * SECTOR_SIZE;
	unsigned int offset, chunk;

	for (offset = 0; offset < total; offset += chunk) {
		unsigned int batch_sects;

		chunk = total - offset;
		if (chunk > st->batch_data_size)
			chunk = st->batch_data_size;
		batch_sects = chunk / SECTOR_SIZE;

		memcpy((void *)st->data_uva,
		       (void *)(buf + offset), chunk);
		if (ahci_submit_batch(st, disk,
				      lba + offset / SECTOR_SIZE,
				      batch_sects, 1) < 0)
			return -1;
	}
	return 0;
}

static void
ahci_mod_irq_handler(void *priv)
{
	struct ahci_state *st = (struct ahci_state *)priv;
	int i;

	ahci_write(st, AHCI_IS, ~0u);
	for (i = 0; i < st->n_ports; i++)
		port_write(st, st->ports[i].hba_port, PORT_IS, ~0u);

	/*
	 * Device-side status cleared above; re-unmask the line at the PIC
	 * so the next assertion (level-triggered PCI) can fire (#222).
	 */
	(void)device_intr_enable(st->master_device, st->ahci_irq);
}

static int
ahci_mod_read_phys(void *priv, int disk, uint32_t lba,
		   unsigned int count,
		   vm_address_t *phys_addrs, unsigned int n_pa,
		   unsigned int total_bytes)
{
	struct ahci_state *st = (struct ahci_state *)priv;
	return ahci_submit_phys(st, disk, lba, count, 0,
				phys_addrs, n_pa, total_bytes);
}

static int
ahci_mod_write_phys(void *priv, int disk, uint32_t lba,
		    unsigned int count,
		    vm_address_t *phys_addrs, unsigned int n_pa,
		    unsigned int total_bytes)
{
	struct ahci_state *st = (struct ahci_state *)priv;
	return ahci_submit_phys(st, disk, lba, count, 1,
				phys_addrs, n_pa, total_bytes);
}

static int
ahci_mod_write_batch(void *priv, int disk,
		     uint32_t *lbas, unsigned int *sizes, unsigned int n,
		     vm_offset_t buf, unsigned int buf_size)
{
	struct ahci_state *st = (struct ahci_state *)priv;
	unsigned int i, data_off = 0;

	for (i = 0; i < n; i++) {
		unsigned int sz = sizes[i];
		unsigned int wr_total, lba, off, chunk;

		if (sz == 0)
			continue;
		/*
		 * #711: the server's own check, in the order that cannot wrap
		 * -- data_off + sz did, and the copy below read past the
		 * caller's buffer.  This module does not know who calls it.
		 */
		if (!blk_batch_entry_fits(data_off, sz, buf_size))
			return -1;

		wr_total = (sz + SECTOR_SIZE - 1) & ~(SECTOR_SIZE - 1);
		lba = lbas[i];

		for (off = 0; off < wr_total; off += chunk) {
			unsigned int sects, cpy;

			chunk = wr_total - off;
			if (chunk > st->batch_data_size)
				chunk = st->batch_data_size;
			sects = chunk / SECTOR_SIZE;

			cpy = (off + chunk <= sz) ? chunk
						  : (sz > off ? sz - off : 0);
			if (cpy < chunk)
				memset((void *)st->data_uva, 0, chunk);
			if (cpy > 0)
				memcpy((void *)st->data_uva,
				       (void *)(buf + data_off + off), cpy);
			if (ahci_submit_batch(st, disk, lba,
					      sects, 1) < 0)
				return -1;
			lba += sects;
		}
		data_off += sz;
	}
	return 0;
}

/* ================================================================
 * Module ops vtable
 * ================================================================ */

/*
 * #1196: a command issued and not ended, on any port: its bit is in PxCI, or in
 * PxSACT for a queued one, until the HBA clears it.  The HBA clears none after
 * an error, and a port is not started again here (#730), so one that has
 * failed says yes from then on.
 */
static int
ahci_mod_busy(void *priv)
{
	struct ahci_state *st = priv;
	int i;

	for (i = 0; i < st->n_ports; i++)
		if (port_read(st, st->ports[i].hba_port, PORT_CI) != 0
		    || port_read(st, st->ports[i].hba_port, PORT_SACT) != 0)
			return 1;
	return 0;
}

const struct block_driver_ops ahci_module_ops = {
	.name			= "ahci",
	.match			= ahci_match,
	.probe			= ahci_probe,
	.get_disks		= ahci_get_disks,
	.read_sectors		= ahci_mod_read_sectors,
	.write_sectors		= ahci_mod_write_sectors,
	.irq_handler		= ahci_mod_irq_handler,
	.read_sectors_phys	= ahci_mod_read_phys,
	.write_sectors_phys	= ahci_mod_write_phys,
	.write_batch		= ahci_mod_write_batch,
	.busy			= ahci_mod_busy,
};
