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
 * device/device_master.c
 *
 * Kernel primitives for userspace drivers: PCI config access,
 * interrupt forwarding, and DMA buffer allocation.
 *
 * All RPCs require the master_device_port (privileged).
 */

#include <pci.h>
#include <mach_assert.h>	/* #610: the development kernel's free check */

#include <mach/kern_return.h>
#include <mach/mach_types.h>
#include <mach/boolean.h>
#include <mach/vm_param.h>
#include <kern/assert.h>
#include <kern/misc_protos.h>
#include <kern/spl.h>
#include <kern/ipc_mig.h>
#include <kern/ipc_tt.h>
#include <kern/task.h>
#include <kern/lock.h>	/* #538: the tables' writer lock */
#include <kern/rcu.h>	/* #538: the readers' section */
#include <ipc/ipc_port.h>
#include <vm/vm_kern.h>
#include <vm/vm_map.h>
#include <vm/vm_user.h>	/* vm_allocate, for the out-of-line list (#520) */
#include <vm/pmap.h>
#include <device/device_master.h>
#include <device/device_port.h>

/*
 * What this file needs from the machine, named once (#457).
 *
 * 🔑 It used to include six <i386/...> headers outside any conditional, which
 * is why compiling it for x86-64 pulled <mach/i386/vm_types.h> in behind them
 * -- where vm_offset_t is thirty-two bits -- and is why the whole subsystem
 * sat behind MACH_DEVICE_MASTER=0 on this target.  Six operations, one
 * contract, and each machine answers it in its own device_machdep.c.
 */
#include <device/device_machdep.h>
#include <device/pci.h>		/* #1181: the registers of a header */
#include <machine/spl.h>

#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <kern/kalloc.h>
#include <kern/cap.h>		/* #432: a capability for a device's kind */
#include <kern/tsc.h>		/* #537: what one per-page ask costs */
#include <kern/cpu_data.h>	/* #537: disable_preemption */
#include <kern/cpu_number.h>
#include <cpus.h>		/* NCPUS */
#include <kern/ipc_mig.h>	/* port_name_to_task_right (#938) */
#include <mach/task_rights.h>	/* URMACH_TASK_RIGHTS_IDENTITY (#938) */

/*
 * #448: the interface, so the compiler can compare it with what is below.
 *
 * These are MIG entry points.  The generated stub is compiled against
 * device_master_server.h in its own translation unit; without that header
 * here, this file's own idea of each signature is never checked against it,
 * and two self-consistent halves can disagree indefinitely -- which is
 * exactly how #448 put a thread_t where the interface said thread_act_t and
 * nothing noticed until a caller finally arrived through MIG.
 *
 * The fourteen signatures below agree today, and this include is what will
 * keep saying so.  It matters most on the way to x86-64: natural_t stays 32
 * bits while pointers do not, and this is the interface the userland drivers
 * reach the hardware through.
 */
#include <device/device_master_server.h>

/*
 * The tables' writer lock and the publish barrier (#538).  Declared here,
 * ahead of device_master_init(), and explained at the claim table below --
 * the regime they implement is written beside the data it protects.
 */
#define	publish_barrier()	__asm__ __volatile__("" ::: "memory")

decl_mutex_data(static, device_table_lock)
decl_mutex_data(static, fb_hand_lock)	/* #1101: see fb_mappings */
decl_mutex_data(static, io_hand_lock)	/* #1213: see io_claim[] */

/*
 * #599: irq_forward_table's check-then-act sections -- register, the
 * message-signalled register, unregister, intr_enable, a task's death --
 * were guarded by splhigh() alone, which is per processor.  Two processors
 * registering one line both found it free, and two unregisters by one task
 * both found themselves the owner and both dropped its reference.  This spin
 * lock is taken inside splhigh() by every writer, and by the bottom half
 * for the two fields it reads.  Not device_table_lock: that one is a mutex,
 * and the sections below run with interrupts masked.  Nothing that can
 * block runs under it; task_deallocate() is called after it is dropped.
 */
decl_simple_lock_data(static, irq_forward_lock)

static void dma_ix_selftest(void);	/* #537: the page index against the walk */

/* The grace-period callbacks that make a retired slot reusable (#538);
 * defined beside the tables they belong to. */
static void	claim_slot_retired(struct urmach_rcu_head *h);
static void	io_slot_retired(struct urmach_rcu_head *h);
static void	dma_slot_retired(struct urmach_rcu_head *h);

/* #610: how a claim ends, beside device_master_cap_revoked(). */
static int	claim_wait_locked(natural_t bdf);
static int	device_unpoliced(natural_t bdf);
static int	device_policed(natural_t bdf);
static int	device_stop(natural_t bdf);
static void	regions_keep_locked(natural_t bdf);
static int	device_leaves_its_domain_locked(natural_t bdf);

/* #1105: a slot of device_claim[] waited for, beside claim_wait_locked(). */
static boolean_t	claim_slot_waited_locked(void);

/* #1196: a lent buffer that is going, beside dma_region_drop(). */
struct dma_region;
static void	dma_region_going(struct dma_region *r, int stuck);

/* ================================================================
 * Interrupt forwarding
 * ================================================================ */

struct irq_forward irq_forward_table[IRQ_FORWARD_MAX];

/*
 * ⚠️ What was on the line before is NOT saved here any more (#457).
 *
 * It used to be, in three arrays of intr_t, int and int -- i386's idea of a
 * handler, of the argument it is called with, and of a priority level.  This
 * file is machine-independent and held all three so that unregister could
 * hand them back; the machine holds them now, because the shape of what was
 * displaced is the machine's and unregister needs nothing but the line.
 *
 * Which also removed the last reason for <chips/busses.h> here.
 */

/*
 * IRQ delivery is split in two halves:
 *
 *   top-half (irq_forward_handler):
 *      Runs in interrupt context, at whatever level the machine gives
 *      device lines.  Just bumps a per-IRQ
 *      pending counter and wakes the bottom-half thread.
 *
 *   bottom-half (irq_forward_thread):
 *      A normal kernel thread.  Drains pending counters and calls
 *      mach_msg_send_from_kernel, which goes through the full IPC
 *      machinery (zone alloc, locks, possibly direct-thread-switch
 *      from #54).  None of that is safe from an IRQ handler — doing
 *      it inline corrupted curr_ipl and panicked intr_ret as soon
 *      as the keyboard fired its first scancode in #206.
 *
 * The userspace driver (e.g. ps2.so) drains the device on its own
 * inside the notification handler, so a single notification per IRQ
 * burst is enough — the counter is only there in case multiple IRQs
 * fire before the bottom-half runs.
 */

static volatile unsigned int	irq_pending[IRQ_FORWARD_MAX];
static int			irq_thread_started;
static int			irq_thread_wake_event;	/* address used as wait channel */

/*
 * #381: mask/unmask flow-control is only safe on lines where a masked
 * event is not lost.  The 8259 latches fronts in its IRR even while
 * masked, so with the legacy PIC masking is always safe.  The I/O APIC
 * does NOT latch a masked edge: a front arriving between the driver's
 * final drain and device_intr_enable's unmask is gone, and a device that
 * keeps INT asserted afterwards (16550 with a full RX FIFO) never fires
 * again — the intermittent, permanent serial-input freeze.  Level lines
 * re-fire on unmask, so for them the #222 storm protection stays.
 */
static boolean_t
irq_forward_mask_safe(int irq)
{
#if	NCPUS > 1
	return device_md_irq_is_level((unsigned int)irq);
#endif	/* NCPUS > 1 */
	return TRUE;
}

static void
irq_forward_handler(int irq)
{
	if (irq < 0 || irq >= IRQ_FORWARD_MAX)
		return;
	if (!irq_forward_table[irq].active ||
	    irq_forward_table[irq].notify_port == IP_NULL)
		return;

	/*
	 * Mask the IRQ at the PIC before EOI so a still-asserted
	 * level-triggered line (#222) cannot re-fire while the message
	 * is in flight.  Userspace driver calls device_intr_enable
	 * after clearing the device-side status register.
	 * #381: skip the mask on I/O APIC edge lines — see
	 * irq_forward_mask_safe().  Edge lines cannot storm: one front
	 * per event, and bursts coalesce in irq_pending[].
	 */
	if (irq_forward_mask_safe(irq))
		device_md_irq_mask(irq);

	/* Locked, because the drain takes this count from another processor
	 * (#538); see device_machdep.h. */
	device_md_irq_pending_note(&irq_pending[irq]);
	thread_wakeup((event_t)&irq_thread_wake_event);
}

static void
irq_forward_thread(void)
{
	for (;;) {
		int		irq;
		boolean_t	any;

		any = FALSE;
		for (irq = 0; irq < IRQ_FORWARD_MAX; irq++) {
			spl_t s;
			ipc_port_t notify;
			unsigned int pending;

			/*
			 * splhigh() still guards the TABLE fields against the
			 * handler on this processor; the COUNT is taken with an
			 * exchange because the handler may be on another one
			 * (#538).  Taking it zeroes it, so a burst noted on a
			 * line that was unregistered meanwhile is dropped here
			 * rather than left pending for ever.
			 */
			s = splhigh();
			simple_lock(&irq_forward_lock);
			pending = device_md_irq_pending_take(&irq_pending[irq]);
			if (pending == 0 || !irq_forward_table[irq].active) {
				simple_unlock(&irq_forward_lock);
				splx(s);
				continue;
			}
			notify = irq_forward_table[irq].notify_port;
			simple_unlock(&irq_forward_lock);
			splx(s);

			if (notify == IP_NULL)
				continue;
			any = TRUE;

			/*
			 * One message per burst.  ps2.so / future modules
			 * loop on PS2_STAT_OBF themselves, so there's no
			 * value in firing N notifications for N IRQs.
			 */
			{
				mach_msg_header_t msg;

				msg.msgh_bits =
				    MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0);
				msg.msgh_size = sizeof(msg);
				/*
				 * #442: the destination goes as an
				 * argument.  It used to be cast into
				 * msgh_remote_port, which is a NAME
				 * field: the same four bytes on i386,
				 * half a pointer on x86-64.
				 */
				msg.msgh_remote_port = MACH_PORT_NULL;
				msg.msgh_local_port  = MACH_PORT_NULL;
				msg.msgh_id = IRQ_NOTIFY_MSGH_BASE + irq;
				(void)mach_msg_send_from_kernel(notify,
							&msg, sizeof(msg),
							(ipc_port_t *) 0, 0);
			}
		}

		if (!any) {
			spl_t s = splhigh();
			boolean_t empty = TRUE;

			/*
			 * #381: register the wait BEFORE the re-check.
			 * splhigh() only quiesces THIS cpu — a top-half on
			 * another CPU can bump irq_pending[] and fire its
			 * thread_wakeup() between a bare re-check and
			 * assert_wait(); that wakeup finds no waiter and is
			 * lost, and we'd block forever with work pending.
			 * With the wait registered first, a concurrent
			 * wakeup marks it satisfied and thread_block()
			 * returns immediately; if we spot the work
			 * ourselves, cancel the wait and rescan.
			 */
			assert_wait((event_t)&irq_thread_wake_event,
				    FALSE);	/* uninterruptible */
			for (irq = 0; irq < IRQ_FORWARD_MAX; irq++) {
				if (irq_pending[irq] != 0) {
					empty = FALSE;
					break;
				}
			}
			if (empty) {
				splx(s);
				thread_block();
			} else {
				clear_wait(current_thread(),
					   THREAD_AWAKENED, FALSE);
				splx(s);
			}
		}
	}
}

static void
irq_forward_thread_start(void)
{
	if (irq_thread_started)
		return;
	irq_thread_started = 1;
	(void)kernel_thread(kernel_task, irq_forward_thread, NULL);
}

/*
 * ── The driver's port (#964) ─────────────────────────────────────────
 *
 * 🔴 THE MASTER PORT OPENS MORE THAN A DEVICE.  device_open() on it opens the
 * kernel's own devices, the boot disk among them; and of the routines below,
 * it takes the debugger, the I/O ports and DMA for another task.  A driver
 * needs none of that: what it does to its device, it does through its claim.
 *
 * 🔑 So a driver is given this port instead.  Bootstrap asks for it on the
 * master port, ds_master_device_driver_port(), and puts it in the device slot
 * of a driver's bootstrap_ports().  The routines a driver calls take it,
 * through check_driver_port(); every other routine takes the master port
 * alone, and so does device.defs whole -- ds_device_open() compares its port
 * with the master's.
 *
 * ⚠️ A kobject type of its own: ds_master_notify() asserts that a port of the
 * master's type is the master (#442).
 */
static ipc_port_t	driver_device_port = IP_NULL;

void
device_master_init(void)
{
	int i;

	driver_device_port = ipc_port_alloc_kernel();
	if (driver_device_port == IP_NULL)
		panic("can't allocate the driver's device port");
	ipc_kobject_set(driver_device_port, 1, IKOT_DRIVER_DEVICE);

	mutex_init(&device_table_lock, ETAP_NO_TRACE);
	mutex_init(&fb_hand_lock, ETAP_NO_TRACE);		/* #1101 */
	mutex_init(&io_hand_lock, ETAP_NO_TRACE);		/* #1213 */
	simple_lock_init(&irq_forward_lock, ETAP_NO_TRACE);
	dma_ix_selftest();			/* #537 */

	for (i = 0; i < IRQ_FORWARD_MAX; i++) {
		irq_forward_table[i].notify_port = IP_NULL;
		irq_forward_table[i].active = 0;
		irq_forward_table[i].owner = TASK_NULL;
		irq_forward_table[i].bdf = DEVICE_DMA_NO_BDF;	/* #745 */
	}
}

/*
 * Give back slot `i' of the forwarding table (#745), irq_forward_lock held at
 * splhigh: the one way a registration ends, whoever ends it -- its owner
 * unregistering, a revocation of the claim its device rests on, its owner's
 * death.  A message-signalled slot is disarmed in its device and a line given
 * back at its pin, the handler with it (#520); the pending count goes with the
 * entry (#457).  The owner's reference is handed to the caller, which drops it
 * outside the lock.
 *
 * ⚠️ The death of a driver used to mask its slots and nothing more:
 * device_md_irq_mask() returns at once for a message-signalled slot, so a dead
 * driver's MSI slots stayed armed in its device with their handler, and its
 * lines stayed held at their pins.  It takes this path now, as the other two.
 */
static task_t
irq_forward_release_locked(unsigned int i)
{
	task_t owner = irq_forward_table[i].owner;

	if (irq_forward_table[i].active) {
		/*
		 * 🔴 The right one of the two (#520).  A message-signalled
		 * slot has to be disarmed in the DEVICE; a line is masked at
		 * the pin.  This used to call the line's release for both, and
		 * the line's release returns without acting on anything above
		 * the sixteen lines -- so every MSI slot ever given back was
		 * left armed at a vector whose handler had just been released.
		 */
		if (irq_forward_table[i].msi)
			device_md_msi_unregister(i);
		else
			device_md_irq_unregister(i);
	}
	irq_forward_table[i].notify_port = IP_NULL;
	irq_forward_table[i].active = 0;
	irq_forward_table[i].msi = 0;
	irq_forward_table[i].bdf = DEVICE_DMA_NO_BDF;
	/*
	 * 🔴 AND THE COUNT, or the bottom half spins for ever (#457).
	 *
	 * A front can arrive between the top half's increment and this
	 * unregister, leaving irq_pending[i] non-zero on a line that is no
	 * longer active.  irq_forward_thread() then cannot make progress and
	 * cannot stop: its drain loop skips the entry -- `pending == 0 ||
	 * !active' -- without clearing it, so nothing is sent and `any' stays
	 * FALSE; and the block below that loop refuses to sleep precisely
	 * because some irq_pending[] is non-zero.  It cancels its own wait and
	 * rescans, at full speed, with nothing left that could ever clear the
	 * count.
	 *
	 * 🔑 Cleared HERE rather than tolerated in the loop, because a line
	 * nobody is registered for has no pending notifications by definition:
	 * this is where the state stops being true, so this is where it is not
	 * allowed to become false.  Teaching the drain loop to skip it more
	 * gracefully would have left the stranded count in existence and made
	 * the spin depend on the shape of a `continue'.
	 */
	irq_pending[i] = 0;
	irq_forward_table[i].owner = TASK_NULL;
	return owner;
}

/* ================================================================
 * MIG server routines (ds_master_ prefix from device_master.defs)
 * ================================================================ */

/*
 * Validate that the caller holds the master device port.
 */
static kern_return_t
check_master_port(ipc_port_t port)
{
	if (port == IP_NULL)
		return KERN_INVALID_ARGUMENT;
	if (port != master_device_port)
		return KERN_INVALID_ARGUMENT;
	return KERN_SUCCESS;
}

/*
 * #964: the master port, or the driver's port, for the routines a driver
 * calls.  Each of them is bound to the caller's claim by current_task(), so
 * that with no claim none of them does anything to a device, whichever port
 * the call came on -- read routine by routine on 23/11.  Two do something
 * without one, and on the driver's port they bind themselves to the caller's
 * device, asking port_is_driver(): device_intr_register(), which takes a line
 * no claimed device raises, and device_dma_faults(), which answers for any
 * device.
 */
static kern_return_t
check_driver_port(ipc_port_t port)
{
	if (port == IP_NULL)
		return KERN_INVALID_ARGUMENT;
	if (port != master_device_port && port != driver_device_port)
		return KERN_INVALID_ARGUMENT;
	return KERN_SUCCESS;
}

/*
 * ── Nothing is recorded for a task that has ended (#1210) ─────────────
 *
 * 🔴 A CALL CAN OUTLIVE ITS TASK.  What a task holds here is given back once,
 * as it ends (device_master_task_terminating()), when its threads have left
 * their processors -- and one that sleeps inside a call has left its own.  It
 * wakes up later and goes on with the call, and what the call recorded then
 * stayed for good: a device, a line or a range of ports that no driver could
 * have any more, a buffer's memory, and the task itself, by the reference that
 * a record holds.
 *
 * 🔑 So whoever is about to record something for a task asks this first, UNDER
 * THE LOCK THAT IT RECORDS UNDER, and refuses with KERN_TERMINATED.  The task
 * has stopped being active before its things are looked for, and every table is
 * looked through under its lock: what was recorded before is found there, and
 * what would come after is refused here.  Of the task that the record is for,
 * which is not always the one that calls: a buffer or a device's registers can
 * be mapped into another.
 */
static int
task_has_ended(task_t task)
{
	return !task->active;
}

static boolean_t
port_is_driver(ipc_port_t port)
{
	return port != IP_NULL && port == driver_device_port;
}

/*
 * ── Which task drives which device (#432) ────────────────────────────
 *
 * 🔴 HOLDING THE MASTER PORT USED TO BE THE WHOLE ANSWER, and that is the gap
 * #432 names: "a device capability carries the right to map memory for that
 * device... rather than inventing an ad-hoc grant mechanism".  What existed
 * was the ad-hoc mechanism -- any holder of the master port could name any
 * bus/device/function and have memory mapped into ITS domain.  Which matters
 * precisely because of what the rest of this issue built: a task that can
 * grant for someone else's device can put a page it owns inside that device's
 * domain, and then it is the DEVICE that reaches the page, which is the one
 * kind of reach nothing else here checks.
 *
 * 🔑 This does not answer the capability question -- issuing a per-device
 * token is cap_server's to do and needs a policy about WHO is entitled to a
 * device, which is a decision and not an implementation.  What it does is
 * remove the part that needs no policy at all: a device has ONE driver.  The
 * first task to grant for a bus/device/function claims it, and a second task
 * naming it is refused.
 *
 * 🔴 THE `task' FIELD IS COMPARED AND NEVER DEREFERENCED, and that is what
 * decides how a dead driver has to be handled.  This comment used to say the
 * claim was deliberately never released, and that leaving a dead driver's
 * device claimed was "the safe direction".  It was the unsafe one (#513):
 *
 *	the pointer is stored WITHOUT a reference;
 *	nothing ever dereferences it -- `claim.task == me' is the only use;
 *	tasks come from a zone, so zfree()/zalloc() RECYCLE the address.
 *
 * ⇒ A later, unrelated task allocated into the dead driver's block compares
 * equal and INHERITS the claim -- the IOMMU domain included.  🔑 It is not a
 * use-after-free, and that is why it survived: nothing is dereferenced, so
 * there is no invalid access for a checker or a fault to catch.  A silent
 * false match reads exactly like a correct one.
 *
 * ⇒ TWO ANSWERS, AND THE SECOND IS THE ONE THAT MAKES IT IMPOSSIBLE.
 * device_master_task_terminating() drops the entry when its owner dies, which
 * empties the window; and the entry now HOLDS A REFERENCE on the task, so the
 * address cannot be handed to anybody else while this table still names it.
 * The first keeps the invariant, the second means the code cannot break it --
 * and if the release ever regressed, the failure would be a device stuck
 * claimed by a task that is gone, which is the direction the old comment
 * claimed and did not have.
 *
 * ⚠️ The same shape as dma_region's `owner' three hundred lines down, which has
 * held a reference since #432 for exactly this reason.
 *
 * #963: and since the entry holds that reference, the claim's task is read
 * once more than it is compared: its name, copied by task_name_for_message()
 * for the line that refuses another task the device -- under
 * device_table_lock, while the entry names it, never after the lock goes.
 */
#define	DEVICE_MAX_CLAIMS	16

/*
 * ── What the kernel learns about a device when it is claimed (#511) ──────
 *
 * 🔴 THE KERNEL DID NOT KNOW WHERE A DEVICE'S REGISTERS WERE, and two checks
 * were crippled by it in the same way.  device_mmio_map could compare the
 * page a mapping STARTS on and not bound its span; device_io_port could
 * compare a port against a BAR's base and not its range, so a driver reading
 * its own registers at base+offset matched nothing and passed by default.
 *
 * 🔑 A size is not read, it is MEASURED -- write all ones into the slot, read
 * back what sticks, put the original value again (#427).  That is a write to
 * a live device, which is why the HAL is the only thing that has ever done
 * it and why the kernel could not simply ask the hardware whenever it liked.
 *
 * ⚠️ But there is exactly one instant when it is safe, and it is this one:
 * the claim is the moment the device changes hands.  It is granted only when
 * nobody holds the device, so at that point no driver is programming it and
 * no transfer is in flight -- and the decode is switched off around the probe
 * anyway, so the window never moves while it is answering.
 */
/*
 * ── The tables have no SMP serialisation, and never had (#511) ───────────
 *
 * 🔴 THERE IS NOT ONE simple_lock IN THIS FILE.  Every table here is guarded
 * by splhigh(), which blocks interrupts ON THE LOCAL PROCESSOR and serialises
 * nothing between processors.  So the claim table is walked by one processor
 * while another compacts it, and a reader can see an entry HALF COPIED --
 * device_master_task_terminating() releases a claim with
 *
 *	device_claim[i] = device_claim[device_nclaims - 1];
 *
 * which is a struct assignment, not an atomic one.
 *
 * ⚠️ It worked by accident on i386 and not by design anywhere: that target is
 * a uniprocessor in practice and MACH_RT is 0, so nothing preempts a kernel
 * path there.  x86-64 at -smp 4 has neither excuse.
 *
 * 🔑 AND MAKING THE ENTRY BIGGER IS WHAT MADE IT REACHABLE.  The measured
 * regions took this struct from about twenty-four bytes to about a hundred and
 * seventy, so the copy stopped being a couple of stores and became a memcpy --
 * and a race whose window grew sevenfold went from never seen in eighty boots
 * to twice in ten.  It read as `claimed by task 0x0': the bdf of the entry
 * being moved in, with a task field the copy had not reached yet.
 *
 * ⚠️ AND A LOCK IS NOT WHAT THIS ISSUE ADDS.  Twelve functions here touch the
 * table and several call each other; a simple_lock in this kernel masks
 * interrupts (#528), a configuration access takes a lock of its own (#531),
 * and mapping pages must not happen holding either.  That is a change with its
 * own shape and its own issue.  What is done below is narrower and sound: the
 * release stops MOVING entries, so there is nothing to tear, and a new entry
 * publishes itself by writing the field every lookup matches on LAST.
 */
#define	DEVICE_MAX_REGIONS	6

/*
 * ── One writer at a time (#538) ────────────────────────────────────────
 *
 * 🔑 THE TABLES BELOW HAVE ONE OWNER FOR WRITES AND NONE FOR READS.
 * device_table_lock is a mutex -- the primitive this kernel designed under
 * #452, cmpxchg uncontended and asleep under contention, masking nothing --
 * and it is the convention next door: device_lock() in ds_routines.c is the
 * same type.  Every path that MUTATES device_claim[], dma_region[] or
 * io_claim[] holds it around the mutation and around nothing else: never
 * across printf(), never across map_pages_into_task(), never across a
 * config-space measurement.  Those happen before the lock or after it, on
 * values built or copied out under it.
 *
 * Readers hold nothing, because they are the hot path -- check_io_port() on
 * every console byte since #497, check_claim() on every config access -- and
 * a spin lock on x86-64 masks interrupts for the hold (#528).  What a reader
 * relies on instead: an entry is built COMPLETE before the field every lookup
 * matches on is written, with a compiler barrier between the two, and a freed
 * slot is unlinked through that same field.  The machine keeps x86 stores in
 * order; the compiler does not, which is what the barrier is for.
 *
 * Every lock-free walk sits between urmach_rcu_read_lock() and
 * urmach_rcu_read_unlock(): preemption off and a per-CPU depth, no interrupt
 * masking, nestable -- and on x86-64 with one processor it is exactly what
 * stops trap_take_ast() from preempting the walk.  Nothing inside a section
 * sleeps, and nothing inside it printf()s: a refusal is recorded and said
 * after the section ends.  A section never keeps a table pointer past its
 * end; a path that must use one across a sleep -- mapping pages, granting
 * DMA -- re-finds the entry under the mutex and checks its identity (`id')
 * before it writes.  What the section buys is the next step: a freed slot is
 * REUSED only after a grace period, so a reader that matched an entry reads a
 * whole one.
 *
 * ⚠️ Lock order, stated once: device_table_lock -> hw_lock/simple_lock ->
 * pci_cfg_port_lock.  A mutex is never taken inside a hw_lock section.
 * Nothing asserts that, so it is a rule to read here.
 */
static struct device_claim_entry {
	natural_t	bdf;
	task_t		task;
	uint64_t	cap_id;		/* the token that established it */

	/*
	 * The device operations that token carries, CAP_OP_PCI_* (#621), and
	 * whether it may be beside another task's (CLAIM_BESIDE, #1181) and
	 * one that nothing confines (CLAIM_TRUSTED, #1216), each checked by
	 * the kernel when the claim was made; a later claim by the
	 * same task can only take some away.  Written under the mutex, read
	 * in the read sections like the rest; a word, so a reader sees the
	 * old value or the new one and never half of each.
	 */
	unsigned int	ops;

	/*
	 * #417: how far the device's DMA reaches, the highest address it can
	 * use, as its claimant declared through device_dma_reach -- all of
	 * them until it does.  A word, read and written like `ops'.
	 */
	vm_address_t	dma_reach;

	/*
	 * #1196: where the claimant hears that a buffer lent to the device is
	 * going, a send right, or IP_NULL (device_dma_lent_notify()).
	 */
	ipc_port_t	lent_notify;

	/* Measured once, when the device was handed over. */
	struct {
		uint64_t	base;
		uint64_t	size;
		int		is_io;
		unsigned int	bar;	/* the slot it was read from (#978) */
	} region[DEVICE_MAX_REGIONS];
	unsigned int	nregions;

	/*
	 * Retired, not yet reusable (#538).  Set under the mutex when the
	 * entry is unlinked, cleared by the grace-period callback; a slot is
	 * taken only when task == TASK_NULL AND this is clear, so a reader
	 * that matched the old entry finishes reading the old entry.
	 *
	 * #610: and an entry with no task and its bdf still in place is a
	 * claim that is ENDING -- nobody's, so every check of a claim refuses
	 * it, and nobody else's yet: claim_end_begin_locked().
	 */
	struct urmach_rcu_head	rcu;
	volatile int		retiring;
} device_claim[DEVICE_MAX_CLAIMS];

static unsigned device_nclaims;

/*
 * The device operations in `ops', CAP_OP_PCI_* bits, as the kernel's lines
 * name them (#621).
 */
_Static_assert(CAP_OP_PCI_DMA_MAP == 1 && CAP_OP_PCI_MMIO_MAP == 2
	       && CAP_OP_PCI_IRQ == 4, "claim_ops_name() indexes by these bits");

/* #1181: kept with them, and no operation: whether the claim may be beside
 * another task's of a device that nothing keeps apart from this one. */
#define	CLAIM_BESIDE	((unsigned int)CAP_OP_PCI_BESIDE)

/* #1216: nor is this: whether its driver is trusted with a device that nothing
 * confines, as one may turn out to be after it was claimed. */
#define	CLAIM_TRUSTED	((unsigned int)CAP_OP_PCI_UNCONFINED)

static const char *
claim_ops_name(unsigned int ops)
{
	static const char *const name[8] = {
		"no device operation", "DMA", "MMIO", "DMA and MMIO",
		"IRQ", "DMA and IRQ", "MMIO and IRQ", "DMA, MMIO and IRQ"
	};

	return name[ops & 7];
}

/*
 * ── Whose device is this physical address? (#511) ────────────────────────
 *
 * 🔴 device_mmio_map USED TO CHECK THAT THE ADDRESS WAS NOT ZERO.  Holding
 * the master device port was the whole of the authority, so any task that
 * asked bootstrap for it could map any physical range, read-write, into any
 * task it held a port for.  cap_test demonstrates it in one boot: it reads
 * the AHCI's BAR5 out of configuration space, maps it, and reads back the
 * controller's version register -- a device another server holds, from a
 * task whose own manifest declares no PCI device at all.
 *
 * 🔑 The answer is not a list of allowed addresses.  It is that a physical
 * range belongs to a DEVICE, and the kernel already records which task has
 * claimed which device.  So the question becomes one the claim table can
 * answer: which claimed device does this address belong to, and is that
 * claim this task's?
 *
 * Two ways an address belongs to a device, and both are needed:
 *
 *   a BAR, read out of the device's own configuration space.  Read-only:
 *   ⚠️ the SIZE of a BAR cannot be read, it has to be measured by writing
 *   ones into it and reading back what sticks (#427), and doing that to a
 *   device a driver is using would take the machine down.  So the base is
 *   what is compared, and see the note on the span below.
 *
 *   a LEGACY WINDOW, which is device memory that no BAR describes.  The
 *   VGA text buffer at 0xB8000 is the one this tree maps: gpu_server's vga
 *   module attaches to it, and a rule written only about BARs would have
 *   refused the i386 console -- found by counting what mmio_map is actually
 *   asked for on both targets rather than by reasoning about what it should
 *   be asked for.
 */
#define	VGA_LEGACY_BASE		0xA0000u
#define	VGA_LEGACY_END		0xC0000u

static natural_t
device_class_of(natural_t bdf)
{
	unsigned int class_word = device_md_pci_read((unsigned)(bdf >> 8),
						     (unsigned)((bdf >> 3) & 0x1F),
						     (unsigned)(bdf & 0x7),
						     0x08);
	return (natural_t)(class_word >> 24);
}

/*
 * Does this claimed device answer for `phys', and if so, where does the
 * region that holds it end?
 *
 * The end is rounded up to a page, because a mapping is made of pages: a
 * region smaller than one, or one that ends mid-page, is reachable only as
 * the whole page it sits in.  What lies in the rest of that page is the
 * page's, not the region's -- a limit of the granularity, and not a thing a
 * check can do better than.
 */
static int
device_owns_phys(unsigned int claim, vm_offset_t phys, uint64_t *end)
{
	natural_t    bdf = device_claim[claim].bdf;
	unsigned int b;

	if (phys >= VGA_LEGACY_BASE && phys < VGA_LEGACY_END) {
		*end = VGA_LEGACY_END;
		return device_class_of(bdf) == PCI_CLASS_DISPLAY;
	}

	/*
	 * 🔑 THE WHOLE REGION AND NOT ITS FIRST PAGE.  This compared the page
	 * a mapping started on, because the kernel did not know how big a
	 * region was and a size cannot be read.  It is measured at claim time
	 * now, so the question "is this address inside that device" has an
	 * answer instead of an approximation of one.
	 */
	for (b = 0; b < device_claim[claim].nregions; b++) {
		uint64_t base = device_claim[claim].region[b].base;
		uint64_t size = device_claim[claim].region[b].size;

		if (device_claim[claim].region[b].is_io)
			continue;

		if ((uint64_t)phys >= base && (uint64_t)phys < base + size) {
			*end = round_page(base + size);
			return 1;
		}
	}

	return 0;
}

/*
 * May this task map these physical pages?
 *
 * 🔴 THE WHOLE SPAN, AND NOT THE PAGE IT STARTS ON (#508).  This compared the
 * first page only, and said so: "the span is not bounded yet", because the
 * region sizes were the HAL's and the kernel did not have them.  It has had
 * them since the claim began measuring them (device_owns_phys() above says
 * so), and the comment here went on saying the opposite -- two halves of one
 * file disagreeing, while a task that held one BAR could ask for enough pages
 * to run past it.  On the boards these suites boot, the PCI windows end just
 * below the I/O APIC, the HPET and the local APIC: a mapping two megabytes
 * long from the last BAR reached all three.
 *
 * So the span must end where the region it starts in ends, rounded up to the
 * page the region's last byte is on.
 */
static kern_return_t
check_mmio_phys(vm_offset_t phys, vm_size_t len, natural_t *bdf_out)
{
	task_t me = current_task();
	unsigned i, n;
	natural_t other_bdf = DEVICE_DMA_NO_BDF, my_bdf = DEVICE_DMA_NO_BDF;
	int mine = 0;
	unsigned int ops = 0;
	uint64_t end = 0, region_end;

	urmach_rcu_read_lock();
	n = device_nclaims;
	for (i = 0; i < n; i++) {
		if (device_claim[i].task == TASK_NULL)
			continue;
		if (!device_owns_phys(i, phys, &region_end))
			continue;
		if (device_claim[i].task == me) {
			mine = 1;
			end = region_end;
			ops = device_claim[i].ops;
			my_bdf = device_claim[i].bdf;
		} else
			other_bdf = device_claim[i].bdf;
		break;
	}
	urmach_rcu_read_unlock();

	/* The device's, and the claim has to carry MMIO (#621). */
	if (mine && (ops & (unsigned int)CAP_OP_PCI_MMIO_MAP) == 0) {
		printf("device_mmio_map: 0x%lx belongs to %02x:%02x.%u, and "
		       "task 0x%lx's claim on it carries %s and not MMIO "
		       "(#621)\n", (unsigned long)phys,
		       (unsigned)(my_bdf >> 8), (unsigned)((my_bdf >> 3) & 0x1F),
		       (unsigned)(my_bdf & 7), (unsigned long)me,
		       claim_ops_name(ops));
		return KERN_NO_ACCESS;
	}

	if (mine && (uint64_t)phys + len <= end) {
		*bdf_out = my_bdf;		/* #745: whose mapping it is */
		return KERN_SUCCESS;
	}

	if (mine) {
		printf("device_mmio_map: 0x%lx..0x%lx runs past the end of the "
		       "region it starts in, which ends at 0x%lx (#508)\n",
		       (unsigned long)phys, (unsigned long)(phys + len - 1),
		       (unsigned long)end);
		return KERN_NO_ACCESS;
	}

	if (other_bdf != DEVICE_DMA_NO_BDF)
		printf("device_mmio_map: 0x%lx belongs to %u:%u.%u, which is "
		       "claimed by another task\n", (unsigned long)phys,
		       (unsigned)(other_bdf >> 8),
		       (unsigned)((other_bdf >> 3) & 0x1F),
		       (unsigned)(other_bdf & 0x7));
	else
		printf("device_mmio_map: 0x%lx belongs to no device this task "
		       "has claimed\n", (unsigned long)phys);
	return KERN_NO_ACCESS;
}

/*
 * Whether another task has claimed this device.  Asks and does not claim.
 */
static int
device_claimed_by_other(natural_t bdf)
{
	task_t me = current_task();
	unsigned i, n;
	int other = 0;

	urmach_rcu_read_lock();
	n = device_nclaims;
	for (i = 0; i < n; i++)
		if (device_claim[i].bdf == bdf) {
			/* #610: one that is ending is nobody's */
			other = (device_claim[i].task != TASK_NULL
				 && device_claim[i].task != me);
			break;
		}
	urmach_rcu_read_unlock();

	return other;
}

/*
 * May this task act on this device?
 *
 * 🔴 IT NO LONGER CLAIMS.  A device is claimed by device_claim(), which is
 * where a capability is presented; this only answers whether the claim already
 * belongs to the caller.  The two used to be one function, and the difference
 * is the whole of the policy: first-come-first-served is not an entitlement,
 * it is the absence of one.
 *
 * 🔑 And with an operation, whether the claim CARRIES it (#621): `op' is a
 * CAP_OP_PCI_* bit the capability behind the claim had to carry, `what' the
 * routine asking, for the refusal's line; 0 asks for the claim alone.  One
 * walk answers both, so a claim made by another thread of the task between
 * two looks cannot let an operation through unchecked.
 */
static kern_return_t
check_claim_op(natural_t bdf, unsigned int op, const char *what)
{
	task_t me = current_task();
	task_t holder = TASK_NULL;
	unsigned int ops = 0;
	unsigned i, n, hit = 0, at = 0;

	if (bdf == DEVICE_DMA_NO_BDF)
		return KERN_SUCCESS;

	urmach_rcu_read_lock();
	n = device_nclaims;
	for (i = 0; i < n; i++)
		if (device_claim[i].bdf == bdf) {
			holder = device_claim[i].task;
			ops = device_claim[i].ops;
			hit = 1;
			at = i;
			break;
		}
	urmach_rcu_read_unlock();

	if (hit && holder == me && (op == 0 || (ops & op) != 0))
		return KERN_SUCCESS;
	if (hit && holder == me) {
		printf("%s: %02x:%02x.%u REFUSED to task 0x%lx — its claim "
		       "carries %s and not %s (#621)\n", what,
		       (unsigned)(bdf >> 8), (unsigned)((bdf >> 3) & 0x1F),
		       (unsigned)(bdf & 7), (unsigned long)me,
		       claim_ops_name(ops), claim_ops_name(op));
		return KERN_NO_ACCESS;
	}
	if (hit && holder != TASK_NULL)		/* #610: not one that is ending */
		printf("device: %02x:%02x.%u REFUSED to task 0x%lx — "
		       "it is claimed by task 0x%lx (entry %u of %u)\n",
		       (unsigned)(bdf >> 8),
		       (unsigned)((bdf >> 3) & 0x1F),
		       (unsigned)(bdf & 7), (unsigned long)me,
		       (unsigned long)holder, at, n);
	return KERN_NO_ACCESS;
}

static kern_return_t
check_claim(natural_t bdf)
{
	return check_claim_op(bdf, 0, 0);
}

/*
 * #599, #610: is `bdf' still claimed by the calling task, with `op' in the
 * claim?  Asked under the lock what it lets through is recorded under, so
 * that the answer holds until that is done: device_table_lock for a grant,
 * which every writer of the claims takes, and irq_forward_lock for an
 * interrupt.  The end of a claim takes the holder out of the entry and then
 * gives back its interrupts under that lock (irq_forward_release_for()), so a
 * registration that finds the claim here is one the end will find there.
 *
 * 🔴 EVERY GRANT ASKS IT, AND GRANTS IN THE SAME HOLD (#610).
 * check_claim_op() answers at the top of a call that then allocates, and may
 * sleep, before it grants: a capability revoked in between ended the claim
 * and released the device's domain, and the grant opened a new one -- the old
 * holder's buffer mapped in it, at the first address every domain hands out,
 * for whoever claimed the device next.  Under the lock a grant is either in
 * the domain that the end of its claim releases, or refused.  And the
 * operation with the claim: a task that lost a claim carrying DMA can hold
 * another by now that does not.
 */
static int
claim_still_carries(natural_t bdf, unsigned int op)
{
	unsigned int i, n;
	int carries = 0;

	urmach_rcu_read_lock();
	n = device_nclaims;
	for (i = 0; i < n; i++)
		if (device_claim[i].bdf == bdf) {
			carries = device_claim[i].task == current_task()
				  && (device_claim[i].ops & op) != 0;
			break;
		}
	urmach_rcu_read_unlock();
	return carries;
}

/*
 * #417: how far `bdf''s DMA reaches, as its claimant declared -- everything
 * when it declared nothing, or nobody holds it.  The first in a read section,
 * the second for a caller that holds device_table_lock.
 *
 * #1229: and everything for no device.  That is the bdf that a slot of the
 * table has once its claim is over, with whatever its claimant had declared
 * still in it: memory asked for for no device was held to that, and refused
 * where no run of pages lay so low.
 */
static vm_address_t
claim_dma_reach(natural_t bdf)
{
	vm_address_t	reach = ~(vm_address_t)0;
	unsigned	i, n;

	if (bdf == DEVICE_DMA_NO_BDF)
		return reach;
	urmach_rcu_read_lock();
	n = device_nclaims;
	for (i = 0; i < n; i++)
		if (device_claim[i].bdf == bdf) {
			reach = device_claim[i].dma_reach;
			break;
		}
	urmach_rcu_read_unlock();
	return reach;
}

static vm_address_t
claim_dma_reach_locked(natural_t bdf)
{
	unsigned i;

	for (i = 0; i < device_nclaims; i++)
		if (device_claim[i].bdf == bdf)
			return device_claim[i].dma_reach;
	return ~(vm_address_t)0;
}

/* #417: whether the page at `pa' lies wholly at or below `reach'. */
static int
page_within(vm_address_t pa, vm_address_t reach)
{
	return pa <= reach && reach - pa >= PAGE_SIZE - 1;
}

/*
 * May this task look at this device's configuration space? (#511)
 *
 * 🔴 IT USED TO BE "DOES IT HOLD THE MASTER PORT", so a device was addressed
 * by three integers and answered to anybody -- a name and not a right.
 * cap_test walks the whole bus with it in one boot.
 *
 * 🔑 TWO AUTHORITIES AND NOT ONE, because enumeration is not the same act as
 * driving.  A driver reads the configuration space of the device it has
 * CLAIMED.  A scanner reads everything, and has to, because the whole point
 * of a scan is the devices nobody has claimed yet -- so it holds the BUS,
 * which its manifest grants by naming PCI devices with no instance.
 *
 * On the evidence of the tree there is exactly one of each kind: pci_scan.c
 * does the scanning, and every other caller is a driver looking at the
 * controller it already holds.
 */
static kern_return_t
check_cfg_access(natural_t bdf)
{
	task_t me = current_task();
	unsigned i, n;
	int bus = 0;

	urmach_rcu_read_lock();
	n = device_nclaims;
	for (i = 0; i < n; i++)
		if (device_claim[i].bdf == DEVICE_BDF_BUS
		    && device_claim[i].task == me) {
			bus = 1;
			break;
		}
	urmach_rcu_read_unlock();

	if (bus)
		return KERN_SUCCESS;
	return check_claim(bdf);
}

/*
 * ── What a task writes of configuration space (#1181) ────────────────
 *
 * 🔴 EVERY REGISTER OF THE DEVICE IT HELD, until now, and among them those that
 * keep the device where the kernel put it.  Access control is turned on in
 * registers of the device's own; a function reset, or a power state, clears
 * them without naming them; a BAR moved over another device's takes its
 * driver's accesses; and a bridge's hold the numbers and the windows of all
 * that is behind it.  A claim gives a device, and not where it stands.
 *
 * So a holder writes the command register, which is what the drivers here
 * write, and the scan, which holds the bus, the BARs it measures as well.  A
 * driver that comes to need another register asks the kernel for what it does.
 */
#define	CFG_HOLDER	1u	/* it holds the device */
#define	CFG_SCANNER	2u	/* it holds the bus    */

/* With device_table_lock held: which of the two the calling task is. */
static unsigned int
cfg_rights_locked(natural_t bdf)
{
	unsigned int i, rights = 0;

	for (i = 0; i < device_nclaims; i++) {
		if (device_claim[i].task != current_task())
			continue;
		if (device_claim[i].bdf == bdf)
			rights |= CFG_HOLDER;
		if (device_claim[i].bdf == DEVICE_BDF_BUS)
			rights |= CFG_SCANNER;
	}
	return rights;
}

/* A function's header byte, all ones where there is no function. */
static unsigned int
cfg_header(natural_t bdf)
{
	return PCI_HEADER_TYPE_OF(device_md_pci_read((unsigned)(bdf >> 8),
						     (unsigned)((bdf >> 3) & 0x1F),
						     (unsigned)(bdf & 7),
						     PCI_HDR_DWORD));
}

/* The kind of header it has: PCI_HEADER_TYPE_NORMAL, or a bridge's. */
static unsigned int
cfg_header_type(natural_t bdf)
{
	return cfg_header(bdf) & PCI_HEADER_TYPE_MASK;
}

/*
 * Whether `bdf' is a function, by what function 0 of its device says.
 *
 * 🔴 A DEVICE OF ONE FUNCTION "may optionally respond to all function numbers as
 * the same function" (PCI Local Bus Specification 3.0, 3.2.2.3.4), so a number
 * that answers may be another's device, claimed once more under it.  Function 0
 * says whether there are others, and a device with others always has it (ibid.).
 */
static int
cfg_function_is_there(natural_t bdf)
{
	unsigned int first;

	if ((bdf & 7) == 0)
		return 1;
	first = cfg_header(bdf & ~(natural_t)7);
	return first != 0xFFu && (first & PCI_HEADER_MULTIFUNC) != 0;
}

/* One dword of a function's configuration space. */
static unsigned int
cfg_dword(natural_t bdf, unsigned int reg)
{
	return device_md_pci_read((unsigned)(bdf >> 8),
				  (unsigned)((bdf >> 3) & 0x1F),
				  (unsigned)(bdf & 7), reg);
}

/*
 * Where a function's PCI Express capability is, or 0 for a conventional one.
 * The list has 48 dwords of configuration space to be in, and a list that goes
 * round is one that a broken device wrote.
 */
static unsigned int
cfg_express_cap(natural_t bdf)
{
	unsigned int	at, head, left = 48;

	if (!((cfg_dword(bdf, PCI_COMMAND) >> 16) & PCI_STATUS_CAP_LIST))
		return 0;
	at = cfg_dword(bdf, PCI_CAP_POINTER) & 0xFCu;
	while (at >= 0x40u && left-- != 0) {
		head = cfg_dword(bdf, at);
		if ((head & 0xFFu) == PCI_CAP_ID_EXP)
			return at;
		at = (head >> 8) & 0xFCu;
	}
	return 0;
}

/* Whether a read of the device's has no answer yet, as far as it can say. */
static int
device_reads_pending(natural_t bdf)
{
	unsigned int express = cfg_express_cap(bdf);

	return express != 0
	    && ((cfg_dword(bdf, express + PCI_EXP_DEVICE_CONTROL) >> 16)
		& PCI_EXP_STATUS_PENDING) != 0;
}

/*
 * A millisecond slept.  🔴 NOT mutex_pause() NOR tick_pause(): the thread may be
 * a dying driver's, whose waits end at once unless nothing may interrupt them,
 * and fifty of a tick each had gone by in no time.
 */
static void
device_rest(void)
{
	static int	nobody;			/* wakes it */

	assert_wait((event_t)&nobody, FALSE);
	thread_set_timeout_ns(1000000);
	thread_block();
}

#define	DEVICE_STOP_MS	500	/* for a read's answer */

/*
 * ── A device goes to memory no more (#1181, #619) ────────────────────
 *
 * Its bus mastering off: a function whose bit is clear "is not allowed to issue
 * any Memory or I/O Requests" (PCI Express Base 2.0, Table 7-3).  What it had
 * issued by then is on its way, and is waited for:
 *
 *	🔴 its writes, by reading the register back.  They are posted, and a
 *	write of the register overtakes them; its read does not: it "must pull
 *	out of the bridge any posted writes" that went before its answer (PCI
 *	Local Bus 3.0, Appendix E, requirement 5).  So once this has read, they
 *	have landed.
 *
 *	its reads, by Transactions Pending, which its PCI Express capability has
 *	set while one is unanswered (ibid., 7.8.5): "usually clear within a few
 *	milliseconds" (6.6.2), and given half a second.  A conventional device
 *	has no such bit, and a read that the bus told it to ask again it may not
 *	ask any more.
 *
 * The status half is written zero, which leaves what the device reports.
 *
 * Answers zero for a device that is not stopped: the bit stays set, as in one
 * whose maker wired it so, or a read has no answer still.  One that answers all
 * ones is not there to do anything.  With no lock held: it may sleep.
 */
static int
device_stop(natural_t bdf)
{
	unsigned int	cmd = cfg_dword(bdf, PCI_COMMAND), waited;

	if (cmd == ~0u)
		return 1;
	device_md_pci_write((unsigned)(bdf >> 8), (unsigned)((bdf >> 3) & 0x1F),
			    (unsigned)(bdf & 7), PCI_COMMAND,
			    cmd & 0xFFFFu & ~PCI_CMD_BUS_MASTER);
	cmd = cfg_dword(bdf, PCI_COMMAND);
	if (cmd == ~0u)
		return 1;
	if (cmd & PCI_CMD_BUS_MASTER)
		return 0;

	for (waited = 0; device_reads_pending(bdf); waited++) {
		if (waited == DEVICE_STOP_MS)
			return 0;
		device_rest();
	}
	return 1;
}

/*
 * #619: whether nothing here is known to say what this device may reach: no
 * engine does, or none covers it.  All that stops its DMA is then its bus
 * mastering.
 *
 * 🔴 #1216: OR IT TAKES PHYSICAL ADDRESSES (device_dma_identity()), which its
 * domain keeps it to only if it goes through the engine.  QEMU's virtio disk goes
 * round it, and was taken for confined: a page that had been lent to it was
 * another task's while it wrote there, and nothing stopped it when its driver
 * was gone.  Where the engine does have it, it is confined and stopped too.
 */
static int
device_unpoliced(natural_t bdf)
{
	return bdf != DEVICE_BDF_BUS && bdf != DEVICE_DMA_NO_BDF
	    && (device_md_dma_reach(bdf) == DEVICE_DMA_UNCONFINED
		|| device_md_dma_is_identity(bdf));
}

/*
 * With device_table_lock held: whether a claim of the device is there, one that
 * is ending among them.  Who waits for the device's driver has somebody to wait
 * for then: the end of the claim answers for a driver that does not.
 */
static int
device_claimed_locked(natural_t bdf)
{
	unsigned int	i;

	for (i = 0; i < device_nclaims; i++)
		if (device_claim[i].bdf == bdf)
			return 1;
	return 0;
}

/*
 * And whether it has a domain, to be granted its buffers in and told their
 * addresses there -- which is not the opposite: one that takes physical addresses
 * has one too.  Asked of the device and not of the machine (#619):
 * where the others are confined, one that is not has its buffers at their own
 * addresses, as every device of a machine without an engine.
 */
static int
device_policed(natural_t bdf)
{
	return bdf != DEVICE_BDF_BUS && bdf != DEVICE_DMA_NO_BDF
	    && device_md_dma_reach(bdf) != DEVICE_DMA_UNCONFINED;
}

static int
cfg_register_open(natural_t bdf, unsigned int reg, unsigned int rights)
{
	unsigned int slots = 0;

	if (reg == PCI_COMMAND)
		return 1;
	if (!(rights & CFG_SCANNER))
		return 0;

	switch (cfg_header_type(bdf)) {
	case PCI_HEADER_TYPE_NORMAL:
		slots = PCI_NUM_BAR_SLOTS;
		break;
	case PCI_HEADER_TYPE_BRIDGE:
		slots = PCI_NUM_BAR_SLOTS_BRIDGE;
		break;
	}
	return reg >= PCI_BAR0 && reg < PCI_BAR(slots);
}

/* ---- PCI configuration space ---- */

kern_return_t
ds_master_device_pci_config_read(
	ipc_port_t		master_port,
	unsigned int		bus,
	unsigned int		slot,
	unsigned int		func,
	unsigned int		reg,
	unsigned int		*data)
{
#if NPCI > 0
	kern_return_t kr;

	kr = check_driver_port(master_port);
	if (kr != KERN_SUCCESS)
		return kr;

	if (bus > 255 || slot > 31 || func > 7 || (reg & 3))
		return KERN_INVALID_ARGUMENT;

	kr = check_cfg_access((natural_t)((bus << 8) | (slot << 3) | func));
	if (kr != KERN_SUCCESS)
		return kr;

	*data = device_md_pci_read(bus, slot, func, reg);
	return KERN_SUCCESS;
#else
	return KERN_FAILURE;
#endif
}

kern_return_t
ds_master_device_pci_config_write(
	ipc_port_t		master_port,
	unsigned int		bus,
	unsigned int		slot,
	unsigned int		func,
	unsigned int		reg,
	unsigned int		data)
{
#if NPCI > 0
	kern_return_t kr;
	natural_t bdf;
	unsigned int rights;
	int open;

	kr = check_driver_port(master_port);
	if (kr != KERN_SUCCESS)
		return kr;

	if (bus > 255 || slot > 31 || func > 7 || (reg & 3))
		return KERN_INVALID_ARGUMENT;

	bdf = (natural_t)((bus << 8) | (slot << 3) | func);
	kr = check_cfg_access(bdf);
	if (kr != KERN_SUCCESS)
		return kr;

	/*
	 * #1181: and asked again in the hold that writes, as a grant asks
	 * (#610): a claim that ended after the look above would have had its
	 * device's command register written by a task that no longer has it.
	 *
	 * #1210: nor by one that has ended, whose claim stands until its
	 * buffers are back.  Its device is stopped before that (#619), and
	 * would have gone on, in pages that were nobody's by then.
	 */
	mutex_lock(&device_table_lock);
	if (task_has_ended(current_task())) {
		mutex_unlock(&device_table_lock);
		return KERN_TERMINATED;
	}
	rights = cfg_rights_locked(bdf);
	open = rights != 0 && cfg_register_open(bdf, reg, rights);
	if (open)
		device_md_pci_write(bus, slot, func, reg, data);
	mutex_unlock(&device_table_lock);
	/*
	 * #1109: what was said while this one kept the screen from answering is
	 * drawn now, and not when somebody next says something.
	 */
	if (open && reg == PCI_COMMAND)
		cnflush();
	if (open)
		return KERN_SUCCESS;

	if (rights != 0)
		printf("device: register 0x%x of %02x:%02x.%u REFUSED to task "
		       "0x%lx — a task writes its device's command register, "
		       "and the scan the BARs (#1181)\n", reg, bus, slot, func,
		       (unsigned long)current_task());
	return KERN_NO_ACCESS;
#else
	return KERN_FAILURE;
#endif
}

/* ---- Interrupt forwarding ---- */



/*
 * Measure a device's regions, once, at the instant it is claimed (#511).
 *
 * The sequence is the one <pci_bar.h> describes: write all ones into the
 * slot, read back what stuck, put the original value again.  Zeros come back
 * exactly where the device does not decode, so the size is the low run of
 * writable bits plus one.
 *
 * ⚠️ THE DECODE IS SWITCHED OFF AROUND IT.  Writing ones into a BAR moves the
 * device's window to the top of the address space for as long as it takes to
 * read it back, and a device still answering there would answer at the wrong
 * address.  Command register bit 0 is I/O decode and bit 1 is memory decode;
 * both go off and both come back.
 *
 * ⚠️ A slot that answers zero is unimplemented and is not a region.  A size
 * of zero and "nobody measured this" are the same value, which is why the
 * count below is what says how many there are rather than the array's length.
 */
static void
measure_regions(struct device_claim_entry *e, natural_t bdf)
{
	unsigned int bus  = (unsigned)(bdf >> 8);
	unsigned int slot = (unsigned)((bdf >> 3) & 0x1F);
	unsigned int func = (unsigned)(bdf & 0x7);
	unsigned int cmd, b, n = 0, hdr, nslots;

	e->nregions = 0;

	/*
	 * 🔴 HOW MANY SLOTS ARE BARS DEPENDS ON THE HEADER TYPE, and probing
	 * six of them unconditionally is a write to registers that are not
	 * BARs on most of the devices in a machine.
	 *
	 * ⚠️ A type 1 header -- a bridge -- has TWO BARs and then, from 0x18
	 * onwards, its BUS NUMBERS and its memory and I/O windows.  Writing
	 * all ones there does not measure anything: it reprograms which buses
	 * the bridge forwards.  The first device anything in this tree claims
	 * is the HOST BRIDGE, so this was not a corner case -- it was the
	 * common one, and it showed as a boot that reached idle and would not
	 * finish plus a claim refused for no reason a log could name.
	 *
	 * ⚠️ Anything that is neither type 0 nor type 1 gets no probe at all.
	 * A header this code does not know the shape of is one it must not
	 * write into, and reporting no regions is the honest answer for it.
	 */
	hdr = (device_md_pci_read(bus, slot, func, 0x0C) >> 16) & 0x7F;
	if (hdr == 0)
		nslots = 6;
	else if (hdr == 1)
		nslots = 2;
	else {
		printf("device: %u:%u.%u has header type %u — its regions are "
		       "not measured, because writing into a header this "
		       "kernel does not know the shape of is not a "
		       "measurement\n", bus, slot, func, hdr);
		return;
	}

	/*
	 * 🔴 NOTHING IS WRITTEN TO A DEVICE WITH NO BARS TO MEASURE, and that
	 * includes its command register.
	 *
	 * Switching the decode off is safe for a controller whose window is
	 * about to be probed and it is NOT safe in general: the first device
	 * anything claims here is the HOST BRIDGE, whose BARs read zero -- so
	 * not one of them was probed -- and clearing ITS memory-decode bit
	 * turns off the thing that decodes memory for the bus.  It showed as
	 * a boot that reached idle and would not finish, and as
	 * dma_reclaim [5] failing two boots in eight against zero in eighty
	 * before this function existed.
	 *
	 * ⚠️ So the slots are read first, and a device that has nothing to
	 * measure is left exactly as it was found.  A write for no reason is
	 * still a write.
	 */
	for (b = 0; b < nslots; b++) {
		unsigned int lo = device_md_pci_read(bus, slot, func,
						     0x10 + b * 4);
		if (lo != 0 && lo != 0xFFFFFFFFu)
			break;
	}
	if (b == nslots) {
		printf("device: %u:%u.%u has no regions to measure — nothing "
		       "was written to it\n", bus, slot, func);
		return;
	}

	/*
	 * #1181: the command half alone.  The other is the status register,
	 * whose bits a one clears, and written back as read it lost every error
	 * the device had pending.
	 */
	cmd = device_md_pci_read(bus, slot, func, PCI_COMMAND) & 0xFFFFu;
	device_md_pci_write(bus, slot, func, PCI_COMMAND,
			    cmd & ~(PCI_CMD_IO_ENABLE | PCI_CMD_MEM_ENABLE));

	for (b = 0; b < nslots && n < DEVICE_MAX_REGIONS; b++) {
		unsigned int	reg = 0x10 + b * 4;
		unsigned int	lo, probe, hi = 0, probe_hi = 0;
		uint64_t	base, size;
		int		is64, is_io;

		lo = device_md_pci_read(bus, slot, func, reg);
		if (lo == 0 || lo == 0xFFFFFFFFu)
			continue;

		is_io = (lo & 1) != 0;
		is64  = !is_io && ((lo >> 1) & 3) == 2;

		if (is64)
			hi = device_md_pci_read(bus, slot, func, reg + 4);

		device_md_pci_write(bus, slot, func, reg, 0xFFFFFFFFu);
		probe = device_md_pci_read(bus, slot, func, reg);
		device_md_pci_write(bus, slot, func, reg, lo);

		if (is64) {
			device_md_pci_write(bus, slot, func, reg + 4,
					    0xFFFFFFFFu);
			probe_hi = device_md_pci_read(bus, slot, func,
						      reg + 4);
			device_md_pci_write(bus, slot, func, reg + 4, hi);
		}

		if (is_io) {
			base = (uint64_t)(lo & ~0x3u);
			size = (uint64_t)((~(probe & ~0x3u) & 0xFFFFu) + 1);
		} else {
			base = (uint64_t)(lo & ~0xFu);
			size = (uint64_t)(~(probe & ~0xFu)) & 0xFFFFFFFFu;
			if (is64) {
				base |= (uint64_t)hi << 32;
				size |= (uint64_t)(~probe_hi) << 32;
			}
			size += 1;
		}

		if (base != 0 && size != 0 && size != 1) {
			e->region[n].base  = base;
			e->region[n].size  = size;
			e->region[n].is_io = is_io;
			e->region[n].bar   = b;
			n++;
		}

		if (is64)
			b++;
	}

	device_md_pci_write(bus, slot, func, PCI_COMMAND, cmd);
	e->nregions = n;

	/* #1109: and what others said meanwhile, if this was the screen. */
	printf("device: %u:%u.%u handed over with %u region(s) measured\n",
	       bus, slot, func, n);
}

/*
 * Is this interrupt line a claimed device's, and is that claim this task's?
 * (#511)
 *
 * 🔴 device_intr_register CHECKED THE MASTER PORT AND A BOUND.  So any task
 * bootstrap handed the port to could take the line a running driver's device
 * raises -- there is one handler per line, so taking it means the driver
 * stops getting its interrupts, and the driver is not told.
 *
 * 🔑 NOT "a claim is required", which would be the wrong rule.  Three kinds
 * of caller ask for a line and only one of them owns a PCI device:
 *
 *   a driver whose device raises that line -- the case this protects;
 *   char_server, whose serial and keyboard lines are ISA legacy and belong
 *   to no PCI device at all;
 *   irq_claim_test, which deliberately takes a line NOBODY drives, because
 *   what it is testing is the claim mechanism itself.
 *
 * So the rule is about the line's OWNER and not about the caller's holdings:
 * if a claimed device raises it, it is that task's, and only if the claim
 * carries IRQ (#621); otherwise the existing one-handler-per-line rule is the
 * whole of the arbitration, as it was, and no operation is asked for.
 *
 * ⚠️ Register 0x3C is the interrupt LINE, which is what the device was
 * programmed with rather than what it is wired to.  That is the number this
 * RPC is asked for, so it is the number to compare -- but it is written by
 * firmware and a device that was never programmed reads 0 or 0xFF, so those
 * two answers are not treated as owning line 0 or line 255.
 */
static kern_return_t
check_irq_owner(unsigned int irq, natural_t *bdf_out)
{
	task_t		me = current_task();
	unsigned	i, n;
	natural_t	other_bdf = DEVICE_DMA_NO_BDF, my_bdf = DEVICE_DMA_NO_BDF;
	int		mine = 0;
	unsigned int	ops = 0;

	/*
	 * The config-space read inside the section is a spin lock and a few
	 * port accesses, or one memory reference on ECAM (pci_cfg_port_lock
	 * is a leaf), never a sleep.
	 */
	urmach_rcu_read_lock();
	n = device_nclaims;
	for (i = 0; i < n; i++) {
		natural_t	bdf;
		unsigned int	line;

		if (device_claim[i].task == TASK_NULL)
			continue;
		bdf = device_claim[i].bdf;
		if (bdf == DEVICE_BDF_BUS)
			continue;

		line = device_md_pci_read((unsigned)(bdf >> 8),
					  (unsigned)((bdf >> 3) & 0x1F),
					  (unsigned)(bdf & 0x7), 0x3C) & 0xFF;
		if (line == 0 || line == 0xFF || line != irq)
			continue;

		/*
		 * #610: another task's device may raise the line too, and it
		 * is this task's all the same.  The first claim that raised it
		 * was the answer, so a driver was given its own device's line
		 * or refused it by which of the two had the earlier slot.
		 */
		if (device_claim[i].task == me) {
			mine = 1;
			ops = device_claim[i].ops;
			my_bdf = bdf;
			break;
		}
		other_bdf = bdf;
	}
	urmach_rcu_read_unlock();

	/* The caller's device raises it, and the claim has to carry IRQ. */
	if (mine && (ops & (unsigned int)CAP_OP_PCI_IRQ) == 0) {
		printf("device_intr_register: irq %u is raised by %u:%u.%u, "
		       "and task 0x%lx's claim on it carries %s and not IRQ "
		       "(#621)\n", irq, (unsigned)(my_bdf >> 8),
		       (unsigned)((my_bdf >> 3) & 0x1F), (unsigned)(my_bdf & 0x7),
		       (unsigned long)me, claim_ops_name(ops));
		return KERN_NO_ACCESS;
	}

	/*
	 * #745: and which device the line rests on, for a revocation of its
	 * claim to find it -- none, for a line no claimed device raises.
	 */
	if (mine || other_bdf == DEVICE_DMA_NO_BDF) {
		*bdf_out = mine ? my_bdf : DEVICE_DMA_NO_BDF;
		return KERN_SUCCESS;
	}

	printf("device_intr_register: irq %u is raised by %u:%u.%u, "
	       "which another task holds\n", irq,
	       (unsigned)(other_bdf >> 8), (unsigned)((other_bdf >> 3) & 0x1F),
	       (unsigned)(other_bdf & 0x7));
	return KERN_NO_ACCESS;
}

kern_return_t
ds_master_device_intr_register(
	ipc_port_t		master_port,
	unsigned int		irq,
	ipc_port_t		notify_port)
{
	task_t me = current_task();
	kern_return_t kr;
	spl_t s;
	natural_t bdf = DEVICE_DMA_NO_BDF;

	kr = check_driver_port(master_port);
	if (kr != KERN_SUCCESS)
		return kr;

	/*
	 * ⚠️ LINES and not MAX.  The table is thirty-two slots as of #457, and
	 * the upper half is message-signalled interrupts -- which have no line
	 * number, are never asked for by one, and are allocated by
	 * ds_master_device_msi_register() rather than named here.  Bounding
	 * this by the table's size would let a driver claim a slot the kernel
	 * hands out, and the machine would then refuse it for a different
	 * reason and with a different code.
	 */
	if (irq >= IRQ_FORWARD_LINES)
		return KERN_INVALID_ARGUMENT;

	kr = check_irq_owner(irq, &bdf);
	if (kr != KERN_SUCCESS)
		return kr;

	/*
	 * #964: a line no claimed device raises is taken by whoever asks on the
	 * master port -- ISA's servers, the keyboard's and the serial port's,
	 * hold no claim.  On the driver's port it is refused: a driver has its
	 * device's line and no other, and would otherwise take the keyboard's
	 * before its server did.
	 */
	if (bdf == DEVICE_DMA_NO_BDF && port_is_driver(master_port)) {
		printf("device_intr_register: irq %u is raised by no device "
		       "task 0x%lx holds, and it asked on a driver's port "
		       "(#964)\n", irq, (unsigned long)me);
		return KERN_NO_ACCESS;
	}

	if (notify_port == IP_NULL)
		return KERN_INVALID_ARGUMENT;


	/* Spawn the bottom-half kthread on first registration. */
	irq_forward_thread_start();

	/*
	 * #1212: the entry's reference on its owner, before the lock and not
	 * under it: a task's lock is one to sleep on.  Held by another, by who
	 * ends the task for one, it put this thread to sleep with
	 * irq_forward_lock taken and interrupts off, and on the processor that
	 * it woke up on it gave back what it had taken on this one.
	 */
	task_reference(me);

	s = splhigh();
	simple_lock(&irq_forward_lock);
	/*
	 * Inside the section and not before it (#538): read outside, two
	 * registrations for one line could both find it free, and both would
	 * write it and both would register a machine handler for it.
	 */
	if (irq_forward_table[irq].active) {
		simple_unlock(&irq_forward_lock);
		splx(s);
		task_deallocate(me);
		return KERN_RESOURCE_SHORTAGE;	/* already registered */
	}
	if (task_has_ended(me)) {			/* #1210 */
		simple_unlock(&irq_forward_lock);
		splx(s);
		task_deallocate(me);
		return KERN_TERMINATED;
	}
	/*
	 * #610: and the claim again, for a claimed device's line: one that
	 * ended since check_irq_owner() has given its interrupts back already,
	 * and this one would have stayed with a task that lost the device.
	 */
	if (bdf != DEVICE_DMA_NO_BDF
	    && !claim_still_carries(bdf, (unsigned int)CAP_OP_PCI_IRQ)) {
		simple_unlock(&irq_forward_lock);
		splx(s);
		task_deallocate(me);
		return KERN_NO_ACCESS;
	}

	/*
	 * The table entry before the claim, because the claim is what makes
	 * the handler reachable: on a machine that routes the line to another
	 * processor, the first interrupt can arrive before this one returns,
	 * and a top half that found active == 0 would drop it.
	 */
	irq_forward_table[irq].notify_port = notify_port;
	irq_forward_table[irq].active = 1;
	irq_forward_table[irq].owner = me;
	irq_forward_table[irq].bdf = bdf;		/* #745 */

	if (!device_md_irq_register(irq, irq_forward_handler)) {
		/*
		 * The machine has no vector or no controller for this line.
		 * Put the entry back rather than leaving a registration that
		 * nothing can ever deliver to -- and do not call unregister,
		 * which has nothing to undo.
		 */
		irq_forward_table[irq].notify_port = IP_NULL;
		irq_forward_table[irq].active = 0;
		irq_forward_table[irq].owner = TASK_NULL;
		irq_forward_table[irq].bdf = DEVICE_DMA_NO_BDF;
		simple_unlock(&irq_forward_lock);
		splx(s);
		task_deallocate(me);	/* outside the spin lock */
		return KERN_FAILURE;
	}

	simple_unlock(&irq_forward_lock);
	splx(s);

	return KERN_SUCCESS;
}

/*
 * A device's message-signalled interrupt (#457).
 *
 * 🔑 The same table, the same thread, the same notification.  What differs is
 * only that this side did not choose the slot: the caller has no line number
 * to give, because there is no line -- so the machine allocates one and hands
 * it back, and everything after this point treats it as any other slot.
 *
 * ⚠️ Which is why the entry is filled in BEFORE the machine is asked.  The
 * device is armed by device_md_msi_register(), and on a machine with more than
 * one processor the first interrupt can arrive before that call returns; a top
 * half that found active == 0 would drop it.  But the slot is not known until
 * afterwards -- so the entry is written against the slot the machine answers
 * with, and the window is closed by the forwarding table being checked under
 * splhigh() rather than by an ordering this file could arrange.
 */
kern_return_t
ds_master_device_msi_register(
	ipc_port_t		master_port,
	unsigned int		bus,
	unsigned int		dev,
	unsigned int		func,
	unsigned int		entry,
	ipc_port_t		notify_port,
	unsigned int		*slot_out)
{
	task_t		me = current_task();
	kern_return_t	kr;
	spl_t		s;
	unsigned int	slot = 0;

	kr = check_driver_port(master_port);
	if (kr != KERN_SUCCESS)
		return kr;

	if (notify_port == IP_NULL || slot_out == 0)
		return KERN_INVALID_ARGUMENT;

	/*
	 * 🔑 THE DEVICE IS NAMED, so the question is the ordinary one: is it
	 * this task's?  A message-signalled interrupt is programmed into the
	 * DEVICE's own table, so registering one is a write to whoever's
	 * device this is -- unlike a line, which is a property of the
	 * controller and can belong to nothing at all.
	 *
	 * And the claim has to carry IRQ (#621).  The first look only picks
	 * the line to print; the second answers both questions in one walk,
	 * and it is the one that lets the registration through.
	 */
	kr = check_claim((natural_t)((bus << 8) | (dev << 3) | func));
	if (kr != KERN_SUCCESS) {
		printf("device_msi_register: %u:%u.%u is not this task's\n",
		       bus, dev, func);
		return kr;
	}
	kr = check_claim_op((natural_t)((bus << 8) | (dev << 3) | func),
			    (unsigned int)CAP_OP_PCI_IRQ, "device_msi_register");
	if (kr != KERN_SUCCESS)
		return kr;

	irq_forward_thread_start();

	/*
	 * Under irq_forward_lock from the allocation on (#599): the machine's
	 * slot counter (x86-64's msi_next) is a read and an increment, and two
	 * processors allocating at once took the same slot.  #1212: and the
	 * entry's reference before it, as for a line.
	 */
	task_reference(me);
	s = splhigh();
	simple_lock(&irq_forward_lock);

	if (task_has_ended(me)) {			/* #1210 */
		simple_unlock(&irq_forward_lock);
		splx(s);
		task_deallocate(me);
		return KERN_TERMINATED;
	}

	/* #610: the claim again, as for a line (ds_master_device_intr_register). */
	if (!claim_still_carries((natural_t)((bus << 8) | (dev << 3) | func),
				 (unsigned int)CAP_OP_PCI_IRQ)) {
		simple_unlock(&irq_forward_lock);
		splx(s);
		task_deallocate(me);
		return KERN_NO_ACCESS;
	}

	/*
	 * #590: the machine's answer, as it gives it.  KERN_NOT_SUPPORTED is a
	 * device with no message-signalled interrupt and nothing else, the one
	 * refusal a caller may take for a board that cannot pose the question;
	 * this used to turn every refusal into KERN_FAILURE, and irq_claim_test
	 * read each as a card with no table.
	 */
	kr = device_md_msi_register(bus, dev, func, entry, irq_forward_handler,
				    &slot);
	if (kr != KERN_SUCCESS) {
		simple_unlock(&irq_forward_lock);
		splx(s);
		task_deallocate(me);
		return kr;
	}

	/*
	 * ⚠️ Bounded here as well as in the machine.  The slot is a number this
	 * file indexes a table with, and "the machine would not answer a bad
	 * one" is a claim about another file -- which is the arrangement that
	 * stops holding the day a third machine answers.
	 */
	if (slot >= IRQ_FORWARD_MAX) {
		device_md_msi_unregister(slot);
		simple_unlock(&irq_forward_lock);
		splx(s);
		task_deallocate(me);
		return KERN_FAILURE;
	}

	irq_forward_table[slot].notify_port = notify_port;
	irq_forward_table[slot].active = 1;
	irq_forward_table[slot].msi = 1;
	/*
	 * 🔑 THE OWNER, like a line's (#511) -- and this is the half that was
	 * found by the arm rather than by reading.  Recording it on the line
	 * path and not here left every message-signalled slot owned by
	 * nobody, so giving one back was refused: irq_claim_test's arm [8]
	 * said "a message-signalled slot cannot be released" and it was right.
	 *
	 * ⚠️ An owner recorded in one of two places that fill the same table is
	 * the shape #531 spent a day on.  Both fill it now.
	 */
	irq_forward_table[slot].owner = me;
	irq_forward_table[slot].bdf =			/* #745 */
	    (natural_t)((bus << 8) | (dev << 3) | func);

	simple_unlock(&irq_forward_lock);
	splx(s);

	*slot_out = slot;
	return KERN_SUCCESS;
}

kern_return_t
ds_master_device_intr_unregister(
	ipc_port_t		master_port,
	unsigned int		irq)
{
	kern_return_t kr;
	spl_t s;

	kr = check_driver_port(master_port);
	if (kr != KERN_SUCCESS)
		return kr;

	if (irq >= IRQ_FORWARD_MAX)
		return KERN_INVALID_ARGUMENT;

	/*
	 * The two checks inside the lock, with what they decide (#599): read
	 * before it, two unregisters of one line by one task both found it
	 * active and both found themselves its owner, and both dropped the
	 * owner's reference.
	 */
	s = splhigh();
	simple_lock(&irq_forward_lock);

	if (!irq_forward_table[irq].active) {
		simple_unlock(&irq_forward_lock);
		splx(s);
		return KERN_INVALID_ARGUMENT;
	}

	/*
	 * 🔑 THE LINE IS GIVEN BACK BY WHOEVER TOOK IT (#511).  Any active
	 * line used to do, so a task holding the master device port could
	 * stop a running driver's interrupts -- and the driver is not told,
	 * its notifications simply cease.
	 */
	if (irq_forward_table[irq].owner != current_task()) {
		simple_unlock(&irq_forward_lock);
		splx(s);
		printf("device_intr_unregister: irq %u was registered by "
		       "another task\n", irq);
		return KERN_NO_ACCESS;
	}

	/*
	 * The line first, the entry second -- the mirror of register, and for
	 * the mirror reason: until the line is given up an interrupt can still
	 * arrive, and it must find an entry that still says where to send it.
	 */
	{
		task_t owner = irq_forward_release_locked(irq);	/* #745 */

		simple_unlock(&irq_forward_lock);
		splx(s);
		/* The reference this line held on its owner goes back with it. */
		if (owner != TASK_NULL)
			task_deallocate(owner);
	}
	return KERN_SUCCESS;
}

/*
 * Re-enable the IRQ at the PIC after the userspace driver has processed
 * a forwarded notification (#222).  Drivers call this uniformly
 * regardless of trigger mode; #381 makes it the exact mirror of the
 * top-half — only lines the top-half actually masked (level, or legacy
 * 8259) are unmasked, so it cannot spuriously re-enable a line someone
 * else masked on purpose.
 */
kern_return_t
ds_master_device_intr_enable(
	ipc_port_t		master_port,
	unsigned int		irq)
{
	kern_return_t kr;
	spl_t s;

	kr = check_driver_port(master_port);
	if (kr != KERN_SUCCESS)
		return kr;

	if (irq >= IRQ_FORWARD_MAX)
		return KERN_INVALID_ARGUMENT;

	s = splhigh();
	simple_lock(&irq_forward_lock);
	/*
	 * The same question as unregister's, for the same reason: unmasking a
	 * line is an act on somebody's device.
	 */
	if (irq_forward_table[irq].owner != current_task()) {
		simple_unlock(&irq_forward_lock);
		splx(s);	/* #538: this return left the processor at SPLHI */
		printf("device_intr_enable: irq %u was registered by another "
		       "task\n", irq);
		return KERN_NO_ACCESS;
	}

	if (irq_forward_mask_safe((int)irq))
		device_md_irq_unmask(irq);
	simple_unlock(&irq_forward_lock);
	splx(s);

	return KERN_SUCCESS;
}

/* ---- DMA buffer allocation ---- */

/*
 * ── What the kernel handed out for DMA, and to whom (#432) ───────────
 *
 * 🔴 THE HOLE THIS CLOSES IS THE ONE #432 CALLED `DEVICE_DMA_NO_BDF'.
 * ext_server allocates scatter-gather pages that the BLOCK SERVER's disk will
 * read, and names no device because it owns none.  Once that disk is confined
 * the pages are in nobody's domain, so the first transfer into them is
 * refused -- correct, diagnosable, and useless: the filesystem stops working.
 *
 * The shape this issue asks for is that the server which OWNS the device does
 * the mapping.  It cannot do that with raw physical addresses unless the
 * kernel can tell a page it handed out for DMA from any other page in the
 * machine -- otherwise "map this address for my device" is a request to put
 * ARBITRARY physical memory inside a device's reach, which is the whole thing
 * being prevented.  So the kernel remembers what it allocated.
 *
 * 🔑 A REGION AND NOT A PAGE.  A four-megabyte page cache is one region of a
 * thousand frames, mapped for a device ONCE and given a thousand consecutive
 * addresses -- so the record is one entry, the invalidation is one flush, and
 * the driver's per-page question after the first is arithmetic.  A per-page
 * record would have been a thousand entries per buffer in a table sized for
 * sixteen.
 *
 * ⚠️ It narrows and does not close.  Any holder of the master port can map any
 * page the kernel allocated for DMA -- not any page in the machine, which is
 * where this started, but not only the ones somebody handed it either.  The
 * difference between those two is a capability naming the BUFFER, and that is
 * the same design cap_server owes this issue for devices.
 */
/*
 * The biggest contiguous buffer this will record, in pages.  ⚠️ A CEILING and
 * not a guess: the page list is built on the stack here, and a contiguous
 * allocation big enough to overflow it is refused rather than left
 * unrecorded.  Scatter-gather has no such limit -- its list is already in
 * memory the kernel allocated for it.
 */
#define	DEVICE_CONTIG_MAX_PAGES	64

/*
 * ── The table, and how much of it one task may hold (#535) ───────────────
 *
 * 🔴 A GLOBAL TABLE ANY TASK CAN EMPTY IS A DENIAL OF SERVICE, and it was
 * being reached by accident every boot.  dma_reclaim_test asks for regions
 * until it is refused -- which is its job: it is the fixture that checks a
 * dead task's regions come back -- and a driver probing inside that window
 * was told there was no room and gave up its controller for the whole boot.
 * Roughly half the -smp 4 boots lost the AHCI controller, its two disks and
 * everything downstream of them, in every campaign since #529.
 *
 * 🔑 A BIGGER TABLE CANNOT FIX THAT.  A task whose contract is "take
 * everything" takes sixty-four slots as readily as sixteen, so the size is
 * not the variable that decides; what decides is that no one task can be the
 * one holding all of them.  The bound is the fix and the size follows from
 * it, in that order.
 *
 * The numbers are measured and not chosen.  block_device_server peaks at
 * NINE regions held at once -- both AHCI ports, the virtio queues, and the
 * buffers that are reallocated during a probe -- so the per-task bound has
 * to be comfortably above nine, and the table has to leave nine free after
 * the greediest tasks have taken all they may.  The fixture is two tasks
 * that both fill, so 64 - 2*16 = 32 still covers the busiest real one.
 *
 * ⚠️ It is a bound per TASK and not per driver.  Every block driver is a
 * module inside one server, so that server asks as a single task for every
 * controller it owns.
 *
 * 🔴 AND A SLOT IS IN ITS TASK'S SHARE UNTIL IT CAN BE TAKEN AGAIN (#610).
 * The bound counted the regions held, and a slot given back rests for a grace
 * period first (#538): a task that gave its buffers back as fast as it asked
 * for them had as many slots resting as it liked, the whole table, and what
 * the bound was written for came back.  dma_reclaim_test's [9] and [10] do
 * just that, and irq_claim_test, beside them, was told there was no room.
 */
#define	DEVICE_MAX_DMA_REGIONS		64
#define	DEVICE_MAX_REGIONS_PER_TASK	16
#define	DEVICE_MAX_REGION_USERS	4

/* #537: one page of a region, as the region's sorted index holds it. */
struct dma_page_ix {
	vm_offset_t	pa;
	unsigned int	page;
};

struct dma_region {
	vm_offset_t	kva;		/* zero when the slot is free    */
	vm_size_t	size;
	unsigned int	npages;
	vm_offset_t	*pa;		/* npages entries, kalloc'd      */
	struct dma_page_ix *ix;		/* #537: the same pages by address */

	/*
	 * ── What makes this buffer nameable, and whose it is (#432) ──
	 *
	 * 🔴 A REGION NEEDS AN IDENTITY BEFORE ANYONE CAN BE GIVEN A
	 * CAPABILITY FOR IT.  device_dma_map_foreign (retired by #599) took a
	 * physical address and checked only that the kernel allocated it for
	 * DMA -- so any holder of the master port could put anybody's DMA
	 * buffer inside its own device's reach.  That is narrower than "all of physical memory",
	 * which is where this started, and it is not "only what somebody
	 * handed me".  Closing the difference means the buffer has a NAME a
	 * capability can carry, and an OWNER whose consent that capability
	 * represents.
	 *
	 * 🔑 The id never repeats, and that is the whole of its safety: a
	 * region freed and its slot reused would otherwise inherit the
	 * capabilities issued against the buffer that used to be there.  Sixty
	 * -four bits at one allocation per microsecond is six hundred thousand
	 * years, so the counter is not a thing that needs a policy.
	 */
	uint64_t	id;
	task_t		owner;		/* who allocated it; holds a ref */

	/*
	 * #610: the task whose share of the table the slot is in: the owner,
	 * and after the free the one that was, until the slot can be taken
	 * again (dma_share_locked()).  Compared with a task and never
	 * followed: it holds no reference, and a task made where a dead one
	 * was waits, at the most, for the slots that one gave back.
	 */
	task_t		share;

	/*
	 * #599: the device the owner allocated it for, or DEVICE_DMA_NO_BDF.
	 * The free is checked against it, and the drop revokes the owner's
	 * own grant from it -- so taking the grant back no longer depends on
	 * the freeing caller naming the right device.
	 */
	natural_t	own_bdf;

	/*
	 * 🔥 WHERE ELSE THIS MEMORY IS MAPPED, AND A PANIC A USER TASK COULD
	 * REACH.  device_dma_alloc_sg enters its pages into the caller's map
	 * with pmap_enter(..., wired), and device_dma_free frees the KERNEL
	 * side -- so freeing an sg buffer while the task still holds it hands
	 * the pages back to the VM with a wired mapping outstanding, and the
	 * next teardown finds it:
	 *
	 *	panic(cpu 0): pmap_remove_all removing a wired page
	 *
	 * ⚠️ Nothing hit it because nothing ever freed a scatter-gather
	 * buffer: the drivers allocate theirs once and keep them.  It took a
	 * test that did, and it panicked i386 from a userland RPC.
	 *
	 * So the region remembers the task it was mapped into, holding a
	 * reference, and the free takes that mapping down first.
	 *
	 * #1210: and whether the mapping is made.  With a task and not `mapped'
	 * its pages are being entered in the task's map at this moment, with
	 * no lock held, and dma_region_drop() waits.  That was told by a uva of
	 * 0, which is an address too, and the first that an empty map gives:
	 * a buffer mapped there was freed with the mapping standing.
	 */
	task_t		task;		/* null for a contiguous buffer  */
	vm_offset_t	uva;
	int		mapped;

	/* Which devices have been given this region, and where. */
	unsigned int	nusers;
	struct {
		natural_t	bdf;
		vm_offset_t	dma;	/* address of page zero          */
		/*
		 * #599: how that device reaches the region.  identity: each
		 * page at its own physical address, not at dma + page *
		 * PAGE_SIZE.  reads/writes: the directions the capability
		 * shown for it allows, which is what was mapped.
		 */
		unsigned char	identity;
		unsigned char	reads;
		unsigned char	writes;
		/*
		 * #599: the capability the grant rests on; revoking it takes
		 * the grant down (device_master_cap_revoked).  0 for a grant
		 * made on no capability (none are, since #599 retired
		 * device_dma_map_foreign).
		 */
		uint64_t	cap_id;
	} user[DEVICE_MAX_REGION_USERS];

	/*
	 * Retired, not yet reusable (#538): `pa' and `npages' stay valid
	 * until the callback frees them, because dma_region_of() reads both
	 * after testing kva -- and a reader that passed that test before the
	 * unlink must find them still there.
	 */
	struct urmach_rcu_head	rcu;
	volatile int		retiring;

	/*
	 * #619: the device it was allocated for could not be stopped, and no
	 * engine polices it: it may be writing here for good.  #1196: or one
	 * it was lent to.
	 */
	unsigned char		reached;

	/*
	 * #1196: the region is GOING.  Its owner freed it, or died, and a
	 * device it was lent to may be writing in it still: the memory stays
	 * where it was, at `going', and its slot in its owner's share.  No
	 * lookup finds it, `kva' and `id' being zero; its name is `going_id'
	 * now, and what is left in user[] is who is waited for.  `going_hold'
	 * is set while the free is still at its own part of the work.
	 */
	vm_offset_t		going;
	uint64_t		going_id;
	unsigned char		going_hold;
};

static struct dma_region dma_region[DEVICE_MAX_DMA_REGIONS];

/*
 * ⚠️ Starts at one.  Zero is the answer dma_region_owner() gives for a region
 * that does not exist, and an id that could also be zero would make "no such
 * buffer" and "the first buffer" the same reply.
 */
static uint64_t dma_region_next_id = 1;

/*
 * How many regions have been taken back from tasks that died holding them
 * (#530).
 *
 * 🔴 THE ONLY NUMBER THAT ANSWERS THE QUESTION.  "Were a dead task's regions
 * all given back?" cannot be answered by counting what a later task manages to
 * allocate: the table is shared, so a slot another task legitimately holds and
 * a slot that was never reclaimed look identical from out there.  This side
 * knows which slots were the dead task's, and this is it saying so in a number
 * rather than only in a printf.
 */
static uint64_t dma_regions_reclaimed;

/*
 * How many regions an explicit device_dma_free() has given back (#530).
 *
 * 🔑 The same argument as the reclaim counter above, for the arm that is the
 * control of it: "an explicit free returns the slots" cannot be checked by
 * freeing n and counting how many can be taken afterwards, because the table
 * is shared and somebody else's allocation is indistinguishable from a slot
 * that never came back.  This side knows how many it released.
 */
static uint64_t dma_regions_freed;

/*
 * Remember one allocation.  A failure here must fail the allocation: a region
 * that is not recorded is one no device can ever be given, and one whose pages
 * nothing will revoke.
 *
 * 🔑 TWO REFUSALS THAT USED TO LOOK LIKE ONE.  This answered zero both when
 * the sixteen-slot table was full and when the kernel could not find a few
 * bytes, and the caller turned both into KERN_RESOURCE_SHORTAGE -- so a
 * driver whose probe died could not tell a table that is full from a machine
 * that is out of memory.  They are different answers and they get different
 * codes: KERN_NO_SPACE for the table, every slot of which some task holds, and
 * KERN_RESOURCE_SHORTAGE for the memory.
 *
 * ⚠️ Not a printf.  The caller is the one that knows whether being refused
 * matters.
 */
/*
 * ── Which page of a region is at a physical address (#537) ───────────
 *
 * Every per-page DMA ask looked its page up by walking the region's pages in
 * order: about two thousand comparisons in ext2's 4096-page page cache, a
 * fifth of the ask on i386 and nearly a third on x86-64.  Each region now has
 * its pages sorted by address beside them, built once when it is recorded --
 * a heapsort, so no order of pages makes it slow -- and found by a binary
 * search, twelve steps for 4096.  The index lives and dies with `pa': kalloc'd
 * with it, published before `kva' with it, freed with it after the grace
 * period.  ablations/537-page-walk.patch puts the walk back, and
 * ablations/537-ix-unsorted.patch leaves the index in the order the pages
 * came in, which dma_ix_selftest() must call WRONG -- how it is shown able to.
 */

static void
dma_ix_sift(struct dma_page_ix *ix, unsigned int root, unsigned int n)
{
	for (;;) {
		unsigned int child = 2 * root + 1;
		struct dma_page_ix t;

		if (child >= n)
			return;
		if (child + 1 < n && ix[child + 1].pa > ix[child].pa)
			child++;
		if (ix[root].pa >= ix[child].pa)
			return;
		t = ix[root];
		ix[root] = ix[child];
		ix[child] = t;
		root = child;
	}
}

static void
dma_ix_build(struct dma_page_ix *ix, const vm_offset_t *pa, unsigned int n)
{
	struct dma_page_ix t;
	unsigned int i;

	for (i = 0; i < n; i++) {
		ix[i].pa = pa[i];
		ix[i].page = i;
	}
	for (i = n / 2; i-- > 0; )
		dma_ix_sift(ix, i, n);
	for (i = n; i-- > 1; ) {
		t = ix[0];
		ix[0] = ix[i];
		ix[i] = t;
		dma_ix_sift(ix, 0, i);
	}
}

/* Which page of `r' holds page-aligned `pa', or r->npages if none does. */
static unsigned int
dma_region_page(const struct dma_region *r, vm_offset_t pa)
{
	unsigned int lo = 0, hi = r->npages;

	while (lo < hi) {
		unsigned int mid = lo + (hi - lo) / 2;

		if (r->ix[mid].pa < pa)
			lo = mid + 1;
		else
			hi = mid;
	}
	return (lo < r->npages && r->ix[lo].pa == pa) ? r->ix[lo].page
						       : r->npages;
}

/*
 * #537: the index against the walk it replaces, on a buffer whose pages are
 * not in address order -- every page found where the walk finds it, and an
 * address that is not there found nowhere.  At init; the line says what it
 * read.
 */
#define	DMA_IX_TEST_PAGES	1024

static void
dma_ix_selftest(void)
{
	static vm_offset_t pa[DMA_IX_TEST_PAGES];
	static struct dma_page_ix ix[DMA_IX_TEST_PAGES];
	struct dma_region r;
	unsigned int i, found = 0, bad = DMA_IX_TEST_PAGES, absent;

	/* 7919 is prime to 1024: a permutation, far from address order. */
	for (i = 0; i < DMA_IX_TEST_PAGES; i++)
		pa[i] = (vm_offset_t)0x10000000 +
			(vm_offset_t)((i * 7919u) % DMA_IX_TEST_PAGES) * PAGE_SIZE;
	dma_ix_build(ix, pa, DMA_IX_TEST_PAGES);
	bzero((char *)&r, sizeof(r));
	r.npages = DMA_IX_TEST_PAGES;
	r.pa = pa;
	r.ix = ix;

	for (i = 0; i < DMA_IX_TEST_PAGES; i++) {
		if (dma_region_page(&r, pa[i]) == i)
			found++;
		else if (bad == DMA_IX_TEST_PAGES)
			bad = i;
	}
	absent = dma_region_page(&r, (vm_offset_t)0x10000000 +
				 (vm_offset_t)DMA_IX_TEST_PAGES * PAGE_SIZE);

	if (found == DMA_IX_TEST_PAGES && absent == DMA_IX_TEST_PAGES)
		printf("device: the page index of a %u-page buffer in scrambled "
		       "order: %u of %u addresses found at the page the walk "
		       "finds, one that is not there found nowhere (#537)\n",
		       DMA_IX_TEST_PAGES, found, DMA_IX_TEST_PAGES);
	else
		printf("device: the page index of a %u-page buffer: WRONG -- %u "
		       "of %u found where the walk finds them (first wrong: page "
		       "%u), the absent address answered %u (#537)\n",
		       DMA_IX_TEST_PAGES, found, DMA_IX_TEST_PAGES, bad, absent);
}

/*
 * With device_table_lock held: how many slots of the table are in `me's share,
 * the regions it holds and the slots it has given back that rest (#610).
 *
 * ⚠️ `kva' tells held from resting, and not `retiring': `kva' changes under
 * the lock, and dma_slot_retired() clears the other two without it.  A slot
 * that comes back while this counts is counted resting, and is gone from the
 * next count; it is never counted as held.
 *
 * #1196: one that waits for a driver is held.  How long that takes is the
 * driver's to say, and nobody is made to wait for it.
 */
static void
dma_share_count_locked(task_t me, unsigned int *held, unsigned int *resting)
{
	unsigned int	i;

	*held = *resting = 0;
	for (i = 0; i < DEVICE_MAX_DMA_REGIONS; i++) {
		if (dma_region[i].share != me)
			continue;
		if (dma_region[i].kva != 0 || dma_region[i].going_id != 0)
			(*held)++;
		else
			(*resting)++;
	}
}

/*
 * With device_table_lock held, which it lets go while it waits: whether `me'
 * may have one more slot of the table.  KERN_NO_ACCESS when it holds as many
 * regions as it may, which no waiting mends.
 *
 * #610: a share full with the slots it has given back is another matter.  They
 * rest until no reader can be in them (#538), a tick or two, and the task that
 * gave them back waits for them here rather than take the others' -- or be
 * refused, holding next to nothing.
 */
static kern_return_t
dma_share_locked(task_t me)
{
	unsigned int	held, resting;

	for (;;) {
		dma_share_count_locked(me, &held, &resting);
		if (held >= DEVICE_MAX_REGIONS_PER_TASK)
			return KERN_NO_ACCESS;
		if (held + resting < DEVICE_MAX_REGIONS_PER_TASK)
			return KERN_SUCCESS;

		mutex_unlock(&device_table_lock);
		tick_pause();
		mutex_lock(&device_table_lock);
	}
}

/*
 * With device_table_lock held, which it lets go while it waits: a slot of the
 * table for `me', or why there is none.
 *
 * #1105: a table with no slot free and some at rest is waited for too, whoever
 * gave them back.  Those of a task that has ended are in the way of nobody but
 * who comes next: four tasks that freed as fast as they asked, ended one after
 * another, had the whole table at rest, and whoever asked was told that it was
 * full, holding nothing.  They come back with the grace period, and the thread
 * that brings them can be kept from its processor as anyone can (#849).
 */
static kern_return_t
dma_slot_locked(task_t me, struct dma_region **slot)
{
	unsigned int	i, resting;
	kern_return_t	kr;

	for (;;) {
		kr = dma_share_locked(me);
		if (kr != KERN_SUCCESS)
			return kr;
		if (task_has_ended(me))			/* #1210 */
			return KERN_TERMINATED;

		resting = 0;
		for (i = 0; i < DEVICE_MAX_DMA_REGIONS; i++) {
			if (dma_region[i].kva != 0
			    || dma_region[i].going_id != 0)
				continue;
			if (!dma_region[i].retiring) {
				*slot = &dma_region[i];
				return KERN_SUCCESS;
			}
			resting++;
		}
		if (resting == 0)
			return KERN_NO_SPACE;

		mutex_unlock(&device_table_lock);
		tick_pause();
		mutex_lock(&device_table_lock);
	}
}

static kern_return_t
dma_region_add(vm_offset_t kva, vm_size_t size, const vm_offset_t *pa,
	       unsigned int npages, task_t task, vm_offset_t uva,
	       natural_t own_bdf, uint64_t *id_out)
{
	struct dma_region *r = 0;
	vm_offset_t	  *pa_copy;
	struct dma_page_ix *ix;
	task_t		   me = current_task();
	unsigned int	   i;
	uint64_t	   id;
	kern_return_t	   kr;

	/* Before the lock: kalloc may block, and a mutex is not held across
	 * anything that can (#538). */
	pa_copy = (vm_offset_t *) kalloc(npages * sizeof(vm_offset_t));
	if (pa_copy == 0)
		return KERN_RESOURCE_SHORTAGE;
	ix = (struct dma_page_ix *) kalloc(npages * sizeof(struct dma_page_ix));
	if (ix == 0) {
		kfree((vm_offset_t)pa_copy, npages * sizeof(vm_offset_t));
		return KERN_RESOURCE_SHORTAGE;
	}
	for (i = 0; i < npages; i++)
		pa_copy[i] = pa[i];
	dma_ix_build(ix, pa_copy, npages);

	mutex_lock(&device_table_lock);

	/*
	 * A ceiling per task, so a server that leaks buffers cannot take the
	 * table from every other one -- counted under the lock, because the
	 * count is what the lock exists to make true.  And the lock is let go
	 * if this has to wait for slots at rest, its own (#610) or anyone's
	 * (#1105), and before the task is asked about (#1210).
	 */
	kr = dma_slot_locked(me, &r);
	if (kr != KERN_SUCCESS) {
		mutex_unlock(&device_table_lock);
		kfree((vm_offset_t)pa_copy, npages * sizeof(vm_offset_t));
		kfree((vm_offset_t)ix, npages * sizeof(struct dma_page_ix));
		return kr;
	}

	/*
	 * Everything, then the barrier, then `kva' -- the field every lookup
	 * tests for "in use", which used to be written FIRST.
	 */
	r->pa = pa_copy;
	r->ix = ix;
	r->size = size;
	r->npages = npages;
	r->nusers = 0;
	r->task = task;
	r->uva = uva;
	r->mapped = task != TASK_NULL;
	r->id = id = dma_region_next_id++;
	r->owner = me;
	r->share = me;
	r->own_bdf = own_bdf;
	r->reached = 0;
	r->going = 0;
	r->going_id = 0;
	r->going_hold = 0;
	task_reference(me);
	if (task != TASK_NULL)
		task_reference(task);
	publish_barrier();
	r->kva = kva;

	mutex_unlock(&device_table_lock);

	if (id_out != 0)
		*id_out = id;

	return KERN_SUCCESS;
}

/* The region holding this physical page, and which page of it, or null. */
static struct dma_region *
dma_region_of(vm_offset_t pa, unsigned int *index)
{
	unsigned int i, p;

	for (i = 0; i < DEVICE_MAX_DMA_REGIONS; i++) {
		if (dma_region[i].kva == 0)
			continue;

		p = dma_region_page(&dma_region[i],
				    pa & ~(vm_offset_t)PAGE_MASK);
		if (p < dma_region[i].npages) {
			*index = p;
			return &dma_region[i];
		}
	}

	return 0;
}

/*
 * Forget an allocation, taking it back from every device it was given to.
 *
 * 🔴 THE FOREIGN MAPPINGS GO FIRST, and they are the reason this exists rather
 * than the free path simply revoking its own grant.  A region freed while
 * another device's domain still maps it is memory the VM can hand to a task's
 * stack while a disk can still write it -- which is the exact reach #432
 * exists to remove, reached by freeing in the wrong order.
 */
/*
 * #1210: with device_table_lock held, is the region `id' there still?  Whoever
 * grants a new buffer to a device asks, in the hold that grants.  Its record is
 * made before that, in another hold, and can have gone by then: it goes with
 * the task that the buffer is mapped into as with its owner, and any thread of
 * its owner can free it, by an address that is not hard to guess.  The device
 * was granted the pages all the same, whoever had been given them since.
 */
static int
dma_region_there_locked(uint64_t id)
{
	unsigned int i;

	for (i = 0; i < DEVICE_MAX_DMA_REGIONS; i++)
		if (dma_region[i].kva != 0 && dma_region[i].id == id)
			return 1;
	return 0;
}

/*
 * #599: `owner' is who asks.  TASK_NULL is the kernel itself -- an
 * allocation undoing its own record, a dying task's reclaim -- and nothing
 * is checked.  Any other owner is a device_dma_free on behalf of that task,
 * and the region must be one it owns, at the size and for the device it was
 * allocated at: KERN_INVALID_ADDRESS for no such region, KERN_NO_ACCESS for
 * somebody else's, KERN_INVALID_ARGUMENT for a size or a device that is not
 * the allocation's.  Checked and unlinked in one hold, so two frees of one
 * region cannot both pass.  Before this the free checked nothing: an unknown
 * address was ignored here and kmem_free ran on it anyway, so any holder of
 * the master port freed whatever kernel memory it named, and could free a
 * buffer twice.
 *
 * #1196: and the memory goes with the record, so whoever unlinks the one is who
 * gives the other back.  Each caller freed it after this, and two that dropped
 * one region -- its owner, and the task it was mapped for as it died -- freed
 * it twice.  It does not go back while a device may reach it: for good where an
 * engine would not let go of it (#610), and until the driver of each device
 * that it was lent to is done with it (dma_region_going()).
 *
 * #1210: `id', when it is not 0, is the region's own, and another that is at
 * `kva' by now is not it.  And a region that is being mapped is waited for: its
 * pages, given back in the middle of that, were mapped by one task and belonged
 * to another.
 */
static kern_return_t
dma_region_drop(vm_offset_t kva, task_t owner, vm_size_t size, natural_t bdf,
		uint64_t id)
{
	unsigned int i, u, still_mapped = 0;
	struct dma_region snap;

	mutex_lock(&device_table_lock);

	/*
	 * Two things can be under way that need its pages, and each is waited
	 * for with the lock let go.  So both are asked again after either, and
	 * the region is taken in the hold that finds neither.  It is the one
	 * seen first (#1210): it can go by another hand meanwhile, and whoever
	 * is at its address then is not it.
	 *
	 * #1210: its mapping into a task, while it is being made.
	 *
	 * #619: where no engine polices the device this was allocated for, what
	 * stops it is the end of its claim: until one that is under way on
	 * another processor is over the device may be writing here.
	 */
	for (i = 0; i < DEVICE_MAX_DMA_REGIONS; ) {
		struct dma_region *r = &dma_region[i];

		if (r->kva != kva || (id != 0 && r->id != id)) {
			i++;
			continue;
		}
		id = r->id;
		if (owner != TASK_NULL && r->owner != owner)
			break;			/* and refused, below */
		if (r->task != TASK_NULL && !r->mapped) {
			mutex_unlock(&device_table_lock);
			device_rest();
			mutex_lock(&device_table_lock);
		} else if (!device_unpoliced(r->own_bdf)
			   || !claim_wait_locked(r->own_bdf))
			break;
	}

	for (i = 0; i < DEVICE_MAX_DMA_REGIONS; i++) {
		struct dma_region *r = &dma_region[i];

		if (r->kva != kva)
			continue;
		if (id != 0 && r->id != id)		/* #1210 */
			break;

		if (owner != TASK_NULL && r->owner != owner) {
			mutex_unlock(&device_table_lock);
			return KERN_NO_ACCESS;
		}
		if (owner != TASK_NULL &&
		    (round_page(size) != r->size || bdf != r->own_bdf)) {
			mutex_unlock(&device_table_lock);
			return KERN_INVALID_ARGUMENT;
		}

		/*
		 * Snapshot, unlink under the lock, and do the slow half --
		 * revoking at the IOMMU, unmapping, freeing -- outside it, on
		 * the copy (#538).  The unlink is the whole slot: a later add
		 * takes it under the same lock and cannot see a half-cleared
		 * entry.
		 */
		snap = *r;
		r->kva = 0;			/* the field every lookup tests */
		publish_barrier();
		r->id = 0;
		/*
		 * #1196: the devices it was lent to stay, their drivers being
		 * waited for.
		 */
		r->nusers = 0;
		for (u = 0; u < snap.nusers; u++)
			if (device_claimed_locked(snap.user[u].bdf))
				r->user[r->nusers++] = snap.user[u];
		r->going = kva;
		r->going_id = snap.id;
		r->going_hold = 1;
		r->task = TASK_NULL;
		r->owner = TASK_NULL;
		/* pa and npages stay: dma_region_of() reads them after the
		 * kva test, and the callback is what frees them (#538).  And
		 * share stays: the slot is the owner's while it rests (#610). */
		r->retiring = 1;
		mutex_unlock(&device_table_lock);

		/*
		 * 🔴 #610: and a revoke that could not take its mapping back
		 * keeps the memory.  Every answer here was discarded and the
		 * caller freed the pages, so a device that still reached them
		 * reached whoever was given them next.
		 */
		for (u = 0; u < snap.nusers; u++)
			if (device_md_dma_revoke(snap.user[u].bdf,
						 (unsigned long)snap.pa[0],
						 (unsigned long)snap.size)
			    == DEVICE_MD_DMA_STILL_MAPPED)
				still_mapped++;

		/*
		 * #599: and the owner's own grant, from the record.  The free
		 * path revoked it from the caller's bdf and a pmap_extract of
		 * the first page; two of device_dma_alloc_sg's failure paths
		 * never revoked it at all.
		 */
		if (snap.own_bdf != DEVICE_DMA_NO_BDF && device_md_dma_isolates()
		    && device_md_dma_revoke(snap.own_bdf,
					    (unsigned long)snap.pa[0],
					    (unsigned long)snap.size)
		       == DEVICE_MD_DMA_STILL_MAPPED)
			still_mapped++;

		if (snap.task != TASK_NULL) {
			/*
			 * #599: only the pages that still map this region's
			 * frames.  This removed [uva, uva + size) by address,
			 * and the owner may have deallocated the range and
			 * mapped something else there before freeing -- the
			 * AHCI driver does exactly that -- which then went.
			 */
			(void) vm_map_remove_frames(snap.task->map, snap.uva,
						    snap.pa, snap.npages,
						    VM_MAP_NO_FLAGS);
			task_deallocate(snap.task);
		}
		if (snap.owner != TASK_NULL)
			task_deallocate(snap.owner);

		dma_region_going(r, still_mapped != 0);
		return KERN_SUCCESS;
	}
	mutex_unlock(&device_table_lock);
	return KERN_INVALID_ADDRESS;
}

/*
 * #610: a DMA buffer's memory goes back to the kernel -- unless a device may
 * reach it for good, as `kept' says.  Then it goes back to nobody, and the
 * console says so: a page a device can still write is a page nobody else may be
 * given.  Every caller freed it whatever the revokes had answered.
 */
static void
dma_memory_give_back(vm_map_t map, vm_offset_t kva, vm_size_t size,
		     boolean_t kept)
{
	if (kept) {
		printf("device: the %lu page%s of a DMA buffer at 0x%lx %s kept "
		       "and never freed -- a device's hold on %s could not "
		       "be taken back (#610)\n",
		       (unsigned long)(round_page(size) / PAGE_SIZE),
		       round_page(size) == PAGE_SIZE ? "" : "s",
		       (unsigned long)kva,
		       round_page(size) == PAGE_SIZE ? "is" : "are",
		       round_page(size) == PAGE_SIZE ? "it" : "them");
		return;
	}
#if MACH_ASSERT
	/*
	 * And a development kernel looks before it frees: a grant of this
	 * buffer that still stands -- the record every revoke looks up, by its
	 * first frame and size -- is a device that may still reach it.  Said,
	 * WRONG, and the memory freed as asked, so that the run goes on to the
	 * next question.  #1210: and memory that is not there was given back
	 * before, by somebody else, and its address can be another's next time.
	 */
	if (pmap_extract(pmap_kernel(), kva) == 0)
		printf("device: WRONG, a DMA buffer at 0x%lx is freed a second "
		       "time (#1210)\n", (unsigned long)kva);
	else if (device_md_dma_still_granted(
		(unsigned long)pmap_extract(pmap_kernel(), kva),
		(unsigned long)round_page(size)))
		printf("device: WRONG, a DMA buffer at 0x%lx is freed while a "
		       "device's grant of it stands (#610)\n",
		       (unsigned long)kva);
#endif
	kmem_free(map, kva, size);
}

/*
 * #610: the kernel undoing an allocation of its own -- a failure part way, a
 * dead task's reclaim: the record goes, and the memory with it.
 *
 * #1210: of the region `id', which no other ever is.  Where it has gone already
 * nothing is freed, since whoever took its record gave its memory back: an
 * allocation that fails while its task ends finds that, and by then another
 * task's buffer can be at that address.
 */
static void
dma_region_undo(vm_offset_t kva, uint64_t id)
{
	(void) dma_region_drop(kva, TASK_NULL, 0, 0, id);
}

/*
 * ── A lent buffer waits for the device (#1196) ───────────────────────
 *
 * 🔴 WHERE NO ENGINE POLICES A DEVICE, A FREE TAKES NOTHING FROM IT.  A task
 * lends its buffer to another task's device, as ext_server its page cache to
 * the block server's disk, and the kernel answered with the physical address
 * and wrote nothing down: freed with a transfer under way, or left by an owner
 * that died, the pages went to whoever asked next, and the device wrote in
 * them.  The device cannot be stopped for it, as the end of a claim stops one
 * (#619): its driver is alive, and it has other transfers to do.
 *
 * 🔴 AND WHERE ONE DOES, IT TAKES WHAT THE DEVICE HAS NOT LOOKED UP YET (#965).
 * An engine refuses what a device sends from then on.  A hypervisor's device is
 * a program: it may look its addresses up as it takes a request, and carry it
 * out when its own disk gets to it.  Such a buffer went back at once, and
 * QEMU's AHCI disk wrote in one a second after that, and in one whose owner had
 * died six times in as many seconds.  So the driver is asked on every machine.
 *
 * 🔑 ONLY THE DRIVER KNOWS WHEN A TRANSFER IS OVER, so it is asked, once, and
 * nothing is asked of it before.  The device is written down with the buffer
 * the first time it is given an address in it (dma_lent_note()).  A free
 * leaves such a region GOING: out of every lookup, its memory in place.  The
 * driver is sent a message, which says that there is something to ask about and
 * no more, so that one lost, late or sent twice changes nothing; it asks which
 * (device_dma_lent_going()) and answers for each that it has done
 * (device_dma_lent_done()).  The memory goes back with the last answer.
 *
 * ⚠️ WHAT A DRIVER OWES is in <device/device_master.defs>, and one that gives
 * no port to be asked at owes nothing: the end of its claim answers for it,
 * when the device has been stopped.  So a driver that knows nothing of this
 * holds a buffer too long, and never too short.
 */

/*
 * With device_table_lock held: whether a region that is going has gone, the
 * free having done its part, and nobody waited for -- or its memory not to go
 * back at all.  Nobody finds it after a yes, and dma_region_gone() is for who
 * was told so to call, once the lock is let go.
 */
static int
going_over_locked(struct dma_region *r)
{
	if (r->going_id == 0 || r->going_hold
	    || (r->nusers != 0 && !r->reached))
		return 0;
	r->going_id = 0;
	r->nusers = 0;
	return 1;
}

static void
dma_region_gone(struct dma_region *r)
{
	dma_memory_give_back(kernel_map, r->going, r->size,
			     (boolean_t)(r->reached != 0));
	r->going = 0;
	urmach_call_rcu(&r->rcu, dma_slot_retired);
}

/* With device_table_lock held: a send right, the caller's to use up, to where
 * the driver of `bdf' is asked; or none that can be sent to. */
static ipc_port_t
lent_port_locked(natural_t bdf)
{
	unsigned int i;

	for (i = 0; i < device_nclaims; i++)
		if (device_claim[i].bdf == bdf
		    && device_claim[i].task != TASK_NULL)
			return ipc_port_copy_send(device_claim[i].lent_notify);
	return IP_NULL;
}

/* With no lock held.  Uses up the send right. */
static void
lent_ring(ipc_port_t notify)
{
	mach_msg_header_t msg;

	msg.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_MOVE_SEND, 0);
	msg.msgh_size = sizeof(msg);
	msg.msgh_remote_port = MACH_PORT_NULL;
	msg.msgh_local_port = MACH_PORT_NULL;
	msg.msgh_id = DEVICE_DMA_LENT_MSGH_ID;
	(void) mach_msg_send_from_kernel(notify, &msg, sizeof(msg),
					 (ipc_port_t *) 0, 0);
}

/*
 * The free is done with its own part of `r': what engines hold is taken back,
 * or `stuck' for good, and the owner's mapping is down.  An answer may have
 * come before this, while the free held the region (`going_hold').
 */
static void
dma_region_going(struct dma_region *r, int stuck)
{
	ipc_port_t	at[DEVICE_MAX_REGION_USERS];
	natural_t	of[DEVICE_MAX_REGION_USERS];
	unsigned int	u, n = 0;
	unsigned long	bytes = (unsigned long)r->size;
	int		gone;

	mutex_lock(&device_table_lock);
	r->going_hold = 0;
	if (stuck)
		r->reached = 1;
	gone = going_over_locked(r);
	for (u = 0; u < r->nusers; u++) {
		/* #965: or nobody answers, and no claim's end does for them. */
		assert(device_claimed_locked(r->user[u].bdf));
		of[n] = r->user[u].bdf;
		at[n++] = lent_port_locked(r->user[u].bdf);
	}
	mutex_unlock(&device_table_lock);

	if (gone)
		dma_region_gone(r);
	for (u = 0; u < n; u++)
		if (IP_VALID(at[u]))
			lent_ring(at[u]);
		else
			printf("device: a buffer of %lu bytes that was lent to "
			       "%02x:%02x.%u is freed, and its driver cannot be "
			       "asked whether it is done with it: the memory "
			       "goes back when that claim ends (#1196)\n", bytes,
			       (unsigned)(of[u] >> 8),
			       (unsigned)((of[u] >> 3) & 0x1F),
			       (unsigned)(of[u] & 7));
}

/* With no lock held: the regions that waited for a claim that has ended. */
static void
going_sweep(void)
{
	unsigned int	i;
	int		gone;

	for (i = 0; i < DEVICE_MAX_DMA_REGIONS; i++) {
		mutex_lock(&device_table_lock);
		gone = going_over_locked(&dma_region[i]);
		mutex_unlock(&device_table_lock);
		if (gone)
			dma_region_gone(&dma_region[i]);
	}
}

/* With device_table_lock held: `bdf' out of the devices `r' was given to. */
static int
region_forget_user_locked(struct dma_region *r, natural_t bdf)
{
	unsigned int u;

	for (u = 0; u < r->nusers; u++)
		if (r->user[u].bdf == bdf) {
			r->user[u] = r->user[--r->nusers];
			return 1;
		}
	return 0;
}

/*
 * A driver says where it is asked: `notify', in place of what it gave before.
 * It is rung at once when a buffer waits for it already.
 */
kern_return_t
ds_master_device_dma_lent_notify(
	ipc_port_t		master_port,
	natural_t		bdf,
	ipc_port_t		notify)
{
	kern_return_t	kr;
	ipc_port_t	was = IP_NULL, now = IP_NULL;
	unsigned int	i, u;

	kr = check_driver_port(master_port);
	if (kr != KERN_SUCCESS)
		return kr;
	kr = check_claim(bdf);
	if (kr != KERN_SUCCESS)
		return kr;
	if (!IP_VALID(notify))
		return KERN_INVALID_ARGUMENT;

	kr = KERN_NO_ACCESS;		/* the claim ended in between */
	mutex_lock(&device_table_lock);
	for (i = 0; i < device_nclaims; i++)
		if (device_claim[i].bdf == bdf
		    && device_claim[i].task == current_task()) {
			was = device_claim[i].lent_notify;
			device_claim[i].lent_notify = notify;
			kr = KERN_SUCCESS;
			break;
		}
	for (i = 0; kr == KERN_SUCCESS && now == IP_NULL
		    && i < DEVICE_MAX_DMA_REGIONS; i++)
		for (u = 0; dma_region[i].going_id != 0
			    && u < dma_region[i].nusers; u++)
			if (dma_region[i].user[u].bdf == bdf) {
				now = lent_port_locked(bdf);
				break;
			}
	mutex_unlock(&device_table_lock);

	if (IP_VALID(was))
		ipc_port_release_send(was);
	if (IP_VALID(now))
		lent_ring(now);
	return kr;
}

/* The buffer, of those that wait for this driver, whose id is the lowest above
 * `after'; 0 for none. */
kern_return_t
ds_master_device_dma_lent_going(
	ipc_port_t		master_port,
	natural_t		bdf,
	cap_u64_t		after,
	cap_u64_t		*region)
{
	kern_return_t	kr;
	unsigned int	i, u;
	uint64_t	next = 0;

	kr = check_driver_port(master_port);
	if (kr != KERN_SUCCESS)
		return kr;
	kr = check_claim(bdf);
	if (kr != KERN_SUCCESS)
		return kr;

	mutex_lock(&device_table_lock);
	for (i = 0; i < DEVICE_MAX_DMA_REGIONS; i++) {
		const struct dma_region *r = &dma_region[i];

		if (r->going_id <= after || (next != 0 && r->going_id > next))
			continue;
		for (u = 0; u < r->nusers; u++)
			if (r->user[u].bdf == bdf)
				next = r->going_id;
	}
	mutex_unlock(&device_table_lock);

	*region = next;
	return KERN_SUCCESS;
}

/* The driver has no transfer under way in `region', and will start none. */
kern_return_t
ds_master_device_dma_lent_done(
	ipc_port_t		master_port,
	natural_t		bdf,
	cap_u64_t		region)
{
	kern_return_t	kr;
	unsigned int	i;
	int		gone;

	kr = check_driver_port(master_port);
	if (kr != KERN_SUCCESS)
		return kr;
	kr = check_claim(bdf);
	if (kr != KERN_SUCCESS)
		return kr;

	mutex_lock(&device_table_lock);
	for (i = 0; i < DEVICE_MAX_DMA_REGIONS; i++)
		if (dma_region[i].going_id == region && region != 0)
			break;
	if (i == DEVICE_MAX_DMA_REGIONS
	    || !region_forget_user_locked(&dma_region[i], bdf)) {
		mutex_unlock(&device_table_lock);
		return KERN_INVALID_ADDRESS;
	}
	gone = going_over_locked(&dma_region[i]);
	mutex_unlock(&device_table_lock);

	if (gone)
		dma_region_gone(&dma_region[i]);
	return KERN_SUCCESS;
}


/*
 * ── What a DMA buffer's `bdf' says (#432) ────────────────────────────
 *
 * Which device is going to read the buffer.  That is the fact the kernel
 * needs before it can put the pages in that device's IOMMU domain and hand
 * back an address that means nothing outside it -- and until #457 closed,
 * nothing anywhere carried it: device_dma_alloc took a size and gave back a
 * physical address, so the isolation the driver model claims was enforced by
 * the driver being well behaved.
 *
 * 🔴 AND IT IS NOW ACTED ON, ON A MACHINE THAT CAN (#432 stage 3d).  Every
 * page allocated for a named device is put in that device's IOMMU domain, and
 * the device, closed since its claim (#610), reaches what it has been granted
 * and nothing else in the machine.
 *
 * 🔴🔴 AND THE ADDRESS RETURNED IS NO LONGER THE PHYSICAL ONE (#432 stage 3e).
 * It is the address the DEVICE must be programmed with: an IOVA, meaningless
 * outside that device's domain -- another device given it reaches nothing, and
 * the processor cannot use it at all.  #457 closed with the clause "a
 * userspace driver server does DMA to a buffer it does not know the physical
 * address of", and until this it knew by construction.
 *
 * 🔑 That closes the isolation in the second direction.  Confining a device to
 * what it was granted stops it reaching elsewhere BY ACCIDENT; not telling it
 * where its memory is stops it doing so ON PURPOSE, because the number it
 * holds means nothing to anything else.
 *
 * ⚠️ On a machine that polices nothing the same field carries the physical
 * address, exactly as before.  One interface, two machines, and no driver has
 * to know which it is on -- which is what makes this a change of MEANING and
 * not of protocol: the parameter is "the address to program", and it always
 * was, it just used to have only one possible value.
 *
 * ⚠️ None of it happens for a device that no engine polices (device_policed()):
 * every one, on a machine with no remapping hardware or booted with iommu=off --
 * or with iommu=interrupts, on AMD too, whose engine is then on for messages
 * alone and which until #684 answered that it isolated.  That is i386 always,
 * and x86-64 where the hardware is missing or its firmware keeps it to itself.
 * On every other machine it is the one that no engine covers, or whose reserved
 * memory no domain can hold, and only a driver that the policy trusts with the
 * whole of memory has it (#619).
 *
 * 🔴 DEVICE_DMA_NO_BDF IS A HOLE, AND IT IS NOW A VISIBLE ONE.  ext_server
 * allocates pages that the BLOCK SERVER's disk will read, and names no device
 * because it owns none -- so those pages are granted to nobody, and the first
 * time a disk in a real domain is told to read into one, the transfer is
 * REFUSED and the fault names the address.  That is the correct behaviour and
 * an honest report of a protocol that is wrong: the server that owns the
 * device has to be the one that maps.  Before this the same mistake was made
 * silently and worked.
 */
kern_return_t
ds_master_device_dma_alloc(
	ipc_port_t		master_port,
	natural_t		bdf,
	vm_size_t		size,
	vm_address_t		*vaddr_out,
	vm_address_t		*dma_out,
	uint64_t		*region_id_out)
{
	kern_return_t kr;
	vm_offset_t kva;
	vm_offset_t pa;
	vm_address_t dma, reach;
	vm_offset_t max_pa;
	uint64_t region_id = 0;

	kr = check_driver_port(master_port);
	if (kr != KERN_SUCCESS)
		return kr;

	kr = check_claim_op(bdf, (unsigned int)CAP_OP_PCI_DMA_MAP,
			    "device_dma_alloc");
	if (kr != KERN_SUCCESS)
		return kr;

	if (size == 0)
		return KERN_INVALID_ARGUMENT;

	size = round_page(size);

	/*
	 * #417: where the device will be given an IOVA, the engine places it
	 * below the device's reach and the memory may lie anywhere; where it
	 * will be given the frame's own address -- nothing translates, or the
	 * device asked for physical addresses -- the memory itself is taken
	 * within the reach.
	 */
	reach = claim_dma_reach(bdf);
	max_pa = (device_policed(bdf) && device_md_dma_translates(bdf))
		 ? ~(vm_offset_t)0 : (vm_offset_t)reach;

	/*
	 * Allocate wired, physically contiguous memory.
	 * kmem_alloc_contig guarantees contiguity for DMA.
	 */
	kr = kmem_alloc_contig_below(kernel_map, &kva, size,
				     PAGE_MASK, 0, max_pa);
	if (kr != KERN_SUCCESS)
		return kr;

	/*
	 * Extract the physical address.
	 */
	pa = pmap_extract(pmap_kernel(), kva);
	if (pa == 0) {
		kmem_free(kernel_map, kva, size);
		return KERN_FAILURE;
	}

	/*
	 * The physical address is what a machine with nothing to police DMA
	 * hands out, and it is the FALLBACK here rather than the answer.
	 */
	dma = (vm_address_t)pa;

	/*
	 * ⚠️ The grant is a hard failure and not a warning.  A buffer the
	 * device cannot reach is not a slower buffer -- it is one every
	 * transfer into it faults on, at an address the driver believes it
	 * owns, and the driver's own error path has no way to tell that from
	 * the disk being broken.  Failing the allocation says it once, here.
	 */
	/*
	 * ⚠️ RECORDED BEFORE IT IS GRANTED, and failing to record fails the
	 * allocation.  A region the kernel does not remember is one no other
	 * server can ever be given and one whose foreign mappings nothing will
	 * revoke -- so an unrecorded buffer is worse than no buffer.
	 */
	{
		vm_offset_t	pages[DEVICE_CONTIG_MAX_PAGES];
		unsigned int	n = (unsigned int)(size / PAGE_SIZE), i;

		if (n == 0 || n > DEVICE_CONTIG_MAX_PAGES) {
			kmem_free(kernel_map, kva, size);
			return KERN_RESOURCE_SHORTAGE;
		}

		for (i = 0; i < n; i++)
			pages[i] = pa + (vm_offset_t)i * PAGE_SIZE;

		kr = dma_region_add(kva, size, pages, n, TASK_NULL, 0, bdf,
				    &region_id);
		if (kr != KERN_SUCCESS) {
			kmem_free(kernel_map, kva, size);
			return kr;
		}
	}

	if (device_policed(bdf)) {
		unsigned long iova = 0;

		/* #610: the claim again, in the hold that grants, and #1210:
		 * the buffer. */
		mutex_lock(&device_table_lock);
		if (!dma_region_there_locked(region_id))
			kr = KERN_INVALID_ADDRESS;
		else if (!claim_still_carries(bdf,
					(unsigned int)CAP_OP_PCI_DMA_MAP))
			kr = KERN_NO_ACCESS;
		else if (device_md_dma_grant(bdf, (unsigned long)pa,
				(unsigned long)size, TRUE, TRUE,
				(unsigned long)claim_dma_reach_locked(bdf),
				&iova) != DEVICE_MD_DMA_GRANTED)
			kr = KERN_FAILURE;
		mutex_unlock(&device_table_lock);
		if (kr != KERN_SUCCESS) {
			dma_region_undo(kva, region_id);
			return kr;
		}

		dma = (vm_address_t)iova;
	}

	*vaddr_out = kva;		/* #427: no narrowing cast */
	*dma_out = dma;
	*region_id_out = region_id;
	return KERN_SUCCESS;
}

kern_return_t
ds_master_device_dma_free(
	ipc_port_t		master_port,
	natural_t		bdf,
	vm_address_t		vaddr,
	vm_size_t		size)
{
	kern_return_t kr;

	kr = check_driver_port(master_port);
	if (kr != KERN_SUCCESS)
		return kr;

	kr = check_claim(bdf);
	if (kr != KERN_SUCCESS)
		return kr;

	if (size == 0)
		return KERN_INVALID_ARGUMENT;

	size = round_page(size);

	/*
	 * 🔴 REVOKED BEFORE THE MEMORY IS GIVEN BACK, and the order is the
	 * whole of it.  Freed first, the page returns to the VM and can be
	 * handed to anything -- a task's stack, another driver's buffer --
	 * while a device is still able to write it.  The drop takes back the
	 * owner's own grant and every device the region was lent to (the
	 * block server's disk still reaching a filesystem's page cache)
	 * before this frees a byte.
	 *
	 * #599: and only a live region this task owns, whole, for the device
	 * it was allocated for, once -- the drop says which it is not, and
	 * nothing is freed then.  This freed whatever it was handed.
	 *
	 * #610: the buffer is gone for its owner either way -- its record and
	 * its mapping are -- but its pages go back only when no device can
	 * reach them any more, which may be later (#1196).
	 */
	kr = dma_region_drop((vm_offset_t)vaddr, current_task(), size, bdf, 0);
	if (kr != KERN_SUCCESS)
		return kr;
	dma_regions_freed++;
	return KERN_SUCCESS;
}

/*
 * The one function that maps physical pages into a task, and records having
 * done it (#531).  Defined below, next to the other user-mapping entry
 * points; declared here because the scatter-gather allocator is the first
 * caller in the file.
 */
static kern_return_t map_pages_into_task(task_t, uint64_t, vm_offset_t,
					 const vm_offset_t *, unsigned int,
					 vm_offset_t *);

/* ---- Scatter-gather DMA allocation ---- */

/*
 * device_dma_alloc_sg — allocate n_pages individually wired pages,
 * map them contiguously into a user task, and return per-page PAs.
 *
 * Unlike device_dma_alloc (kmem_alloc_contig), pages need NOT be
 * physically contiguous.  kmem_alloc_wired gives contiguous kernel VA
 * with individually allocated physical pages — perfect for building
 * multi-entry PRDTs (scatter-gather DMA).
 */
/*
 * ── The address list travels out of line (#520) ──────────────────────
 *
 * `dma_addrs' is a vm_map_copy_t handed to MIG, not a caller-supplied buffer, and
 * every element is a full vm_address_t.  See the note on dma_sg_addr_t in
 * <device/device_master.defs> for why the shape changed with the width.
 *
 * ⚠️ The ceiling on n_pages is gone with the inline array that imposed it.
 * What bounds this now is the allocation itself: n_pages pages of wired kernel
 * memory, which fails when there are not that many.  A number that was a
 * message-layout limit pretending to be a policy is worse than no number.
 */
kern_return_t
ds_master_device_dma_alloc_sg(
	ipc_port_t		master_port,
	natural_t		bdf,
	unsigned int		n_pages,
	ipc_port_t		task_port,
	vm_address_t		*kva_out,
	vm_address_t		*uva_out,
	vm_address_t		**dma_addrs,
	mach_msg_type_number_t	*dma_addrs_count,
	uint64_t		*region_id_out)
{
	uint64_t	region_id = 0;
	kern_return_t	kr;
	task_t		task;
	vm_offset_t	kva;
	vm_size_t	size;
	vm_offset_t	uva;
	unsigned int	i;
	vm_offset_t	list;
	vm_size_t	list_bytes, list_size;
	vm_map_copy_t	list_copy;
	vm_address_t	reach;

	kr = check_master_port(master_port);
	if (kr != KERN_SUCCESS)
		return kr;

	kr = check_claim_op(bdf, (unsigned int)CAP_OP_PCI_DMA_MAP,
			    "device_dma_alloc_sg");
	if (kr != KERN_SUCCESS)
		return kr;

	if (n_pages == 0)
		return KERN_INVALID_ARGUMENT;

	task = convert_port_to_task(task_port);
	if (task == TASK_NULL)
		return KERN_INVALID_ARGUMENT;

	size = (vm_size_t)n_pages * PAGE_SIZE;

	/*
	 * The list first, because it is the cheapest thing to fail on and
	 * failing after the mapping would mean unmapping it again.
	 */
	list_bytes = (vm_size_t)n_pages * sizeof(vm_address_t);
	list_size = round_page(list_bytes);

	kr = vm_allocate(ipc_kernel_map, &list, list_size, TRUE);
	if (kr != KERN_SUCCESS) {
		task_deallocate(task);
		return kr;
	}

	/*
	 * Wired while it is filled, and unwired before it is copied out --
	 * the shape mach_port_names() uses, and for its reason: vm_map_copyin
	 * on a wired range is not the same operation.
	 */
	kr = vm_map_wire(ipc_kernel_map, list, list + list_size,
			 VM_PROT_READ | VM_PROT_WRITE, FALSE);
	if (kr != KERN_SUCCESS) {
		kmem_free(ipc_kernel_map, list, list_size);
		task_deallocate(task);
		return kr;
	}

	/*
	 * Allocate wired kernel pages.  kmem_alloc_wired gives us
	 * contiguous kernel VA but physical pages are allocated
	 * individually — no contiguity requirement.
	 *
	 * #417: but from anywhere.  A device that reaches less, and that will
	 * be given the frames' own addresses, has them from one run below its
	 * reach: a run is a list too, and the lowest there is.
	 */
	reach = claim_dma_reach(bdf);
	if (reach == ~(vm_address_t)0
	    || (device_policed(bdf) && device_md_dma_translates(bdf)))
		kr = kmem_alloc_wired(kernel_map, &kva, size);
	else
		kr = kmem_alloc_contig_below(kernel_map, &kva, size, PAGE_MASK,
					     0, (vm_offset_t)reach);
	if (kr != KERN_SUCCESS) {
		(void) vm_map_unwire(ipc_kernel_map, list, list + list_size,
				     FALSE);
		kmem_free(ipc_kernel_map, list, list_size);
		task_deallocate(task);
		return kr;
	}

	/*
	 * Collect the physical frames.  Only collect: the mapping is made
	 * below, by the one function that makes mappings (#531).
	 *
	 * #520: whole, where this used to write `(unsigned int)pa'.
	 * pmap_extract answers a vm_offset_t and the list now holds one, so a
	 * page above four gigabytes is named rather than silently folded into
	 * the low half of memory.
	 */
	for (i = 0; i < n_pages; i++)
		((vm_address_t *)list)[i] =
			pmap_extract(pmap_kernel(), kva + i * PAGE_SIZE);

	/*
	 * #417: where nothing will be granted, these frames are the addresses
	 * the device is given, so each must lie within its reach -- and one
	 * may not, where the reach was declared since they were taken.  Refused
	 * and said, rather than handed to a device that would cut its address.
	 * A grant below holds them to the reach itself: an IOVA placed under
	 * it, or an identity frame refused beyond it.
	 */
	reach = claim_dma_reach(bdf);
	if (!device_policed(bdf))
		for (i = 0; i < n_pages; i++)
			if (!page_within(((vm_address_t *)list)[i], reach)) {
				printf("device_dma_alloc_sg: %02x:%02x.%u's "
				       "page %u lies at 0x%lx, past the 0x%lx "
				       "its DMA reaches -- refused (#417)\n",
				       (unsigned)(bdf >> 8),
				       (unsigned)((bdf >> 3) & 0x1F),
				       (unsigned)(bdf & 7), i,
				       (unsigned long)((vm_address_t *)list)[i],
				       (unsigned long)reach);
				(void) vm_map_unwire(ipc_kernel_map, list,
						     list + list_size, FALSE);
				kmem_free(ipc_kernel_map, list, list_size);
				kmem_free(kernel_map, kva, size);
				task_deallocate(task);
				return KERN_RESOURCE_SHORTAGE;
			}

	/*
	 * 🔴 ONE GRANT OVER THE WHOLE LIST, AFTER IT IS COLLECTED, and not one
	 * per page inside the loop above.  These pages are contiguous in the
	 * kernel's address space and in the task's and NOT in physical memory,
	 * so a range granted from the first address would map whatever lies
	 * between them -- and n separate grants would give the driver n
	 * unrelated addresses and fill the kernel's record of what this device
	 * holds a thousand times over.  Granted together they get consecutive
	 * addresses: the scattering stays a fact about the machine.
	 *
	 * ⚠️ Which is why the list is REWRITTEN afterwards.  Up to here it
	 * holds physical addresses, because that is what pmap_extract answers
	 * and what a machine with no remapping hardware hands out; on one that
	 * confines this device, every entry becomes the address the DEVICE
	 * must be programmed with, and the physical addresses leave with the
	 * loop.
	 *
	 * ⚠️ The failure path is the one above, whole: the range is removed
	 * and the pages freed.  A partially granted scatter-gather list is the
	 * worst of both -- the driver gets an address list it believes, and
	 * the transfer faults on whichever entry was not reached.
	 */
	/*
	 * 🔴 RECORDED BEFORE THE LIST IS REWRITTEN, and this is the whole
	 * reason the recording is here and not beside the allocation.  Below
	 * this point `list' holds ADDRESSES THE DEVICE USES; the kernel's
	 * record has to hold the physical frames, because that is what another
	 * server will name when it asks to map this buffer for its own device.
	 * A recording taken afterwards would remember one domain's IOVAs as if
	 * they were physical memory.
	 */
	/*
	 * 🔑 THE REGION IS CREATED UNMAPPED, AND map_pages_into_task() BELOW
	 * RECORDS THE MAPPING (#531).
	 *
	 * It used to be created already carrying `task' and `uva', which made
	 * this the second place in the file that wrote that pair -- and the
	 * other one, device_dma_map_user(), did not write it at all.  A region
	 * allocated by one call and mapped by another therefore read back as
	 * mapped for nobody, and its pages were freed with a live user mapping
	 * on them.  One writer now, and it is the function that maps.
	 */
	kr = dma_region_add(kva, size, (const vm_offset_t *)list, n_pages,
			    TASK_NULL, 0, bdf, &region_id);
	if (kr != KERN_SUCCESS) {
		(void) vm_map_unwire(ipc_kernel_map, list, list + list_size,
				     FALSE);
		kmem_free(ipc_kernel_map, list, list_size);
		kmem_free(kernel_map, kva, size);
		task_deallocate(task);
		return kr;
	}

	/*
	 * ⚠️ After the region exists, so the helper has something to record
	 * into, and before the grant below rewrites the list into IOVAs -- the
	 * mapping wants the physical frames, like the record does.
	 */
	kr = map_pages_into_task(task, region_id, 0, (const vm_offset_t *)list,
				 n_pages, &uva);
	if (kr != KERN_SUCCESS) {
		dma_region_undo(kva, region_id);
		(void) vm_map_unwire(ipc_kernel_map, list, list + list_size,
				     FALSE);
		kmem_free(ipc_kernel_map, list, list_size);
		task_deallocate(task);
		return kr;
	}

	if (device_policed(bdf)) {
		unsigned long iova = 0;
		int identity = 0;

		/* #610, #1210: the claim and the buffer again, in the hold
		 * that grants, as in ds_master_device_dma_alloc(). */
		mutex_lock(&device_table_lock);
		if (!dma_region_there_locked(region_id))
			kr = KERN_INVALID_ADDRESS;
		else if (!claim_still_carries(bdf,
					(unsigned int)CAP_OP_PCI_DMA_MAP))
			kr = KERN_NO_ACCESS;
		else if (device_md_dma_grant_pages(bdf,
				(const unsigned long *)list, n_pages, TRUE, TRUE,
				(unsigned long)claim_dma_reach_locked(bdf),
				&iova, &identity) != DEVICE_MD_DMA_GRANTED)
			kr = KERN_RESOURCE_SHORTAGE;
		mutex_unlock(&device_table_lock);
		if (kr != KERN_SUCCESS) {
			/*
			 * dma_region_drop() takes the user mapping down
			 * itself now that the region records it (#531);
			 * removing the range here as well would be a second
			 * removal of a range that may since be somebody's.
			 */
			dma_region_undo(kva, region_id);
			(void) vm_map_unwire(ipc_kernel_map, list,
					     list + list_size, FALSE);
			kmem_free(ipc_kernel_map, list, list_size);
			task_deallocate(task);
			return kr;
		}

		/*
		 * #599: in an identity domain each page is reached at its
		 * own address, which is what the list already holds; the
		 * rewrite into a window would hand the driver the frames that
		 * follow the first one, which are somebody else's.
		 */
		if (!identity)
			for (i = 0; i < n_pages; i++)
				((vm_address_t *)list)[i] =
					(vm_address_t)(iova + (unsigned long)i
						       * PAGE_SIZE);
	}

	task_deallocate(task);

	kr = vm_map_unwire(ipc_kernel_map, list, list + list_size, FALSE);
	if (kr != KERN_SUCCESS) {
		kmem_free(ipc_kernel_map, list, list_size);
		/* The region owns the user mapping now, so it takes it down
		 * along with itself (#531). */
		dma_region_undo(kva, region_id);
		return kr;
	}

	/*
	 * ⚠️ list_bytes and not list_size: the caller is handed exactly the
	 * addresses it asked for, not the page the allocator rounded up to.
	 * Copying the rounding out would hand a driver whatever the tail of
	 * that page happened to contain, with a count that says it is data.
	 */
	kr = vm_map_copyin(ipc_kernel_map, list, list_bytes, TRUE, &list_copy);
	if (kr != KERN_SUCCESS) {
		kmem_free(ipc_kernel_map, list, list_size);
		/* The region owns the user mapping now, so it takes it down
		 * along with itself (#531). */
		dma_region_undo(kva, region_id);
		return kr;
	}

	*kva_out = kva;			/* #427: no narrowing cast */
	*uva_out = uva;
	*dma_addrs = (vm_address_t *) list_copy;
	*dma_addrs_count = n_pages;
	*region_id_out = region_id;
	return KERN_SUCCESS;
}

/* ---- User-space DMA and MMIO mapping ---- */

/* #1210: a mapping that was not made after all: the region can be mapped again,
 * or dropped. */
static void
dma_region_unreserve(struct dma_region *region, task_t task)
{
	mutex_lock(&device_table_lock);
	assert(region->task == task && !region->mapped);
	region->task = TASK_NULL;
	mutex_unlock(&device_table_lock);
	task_deallocate(task);
}

/*
 * Put `npages' physical pages into a task's map, and REMEMBER having done it.
 *
 * ── Why the remembering lives here (#531) ─────────────────────────────
 *
 * 🔴 THERE WERE THREE WAYS INTO A TASK'S MAP AND TWO PLACES THAT RECORDED.
 * device_dma_map_user and device_mmio_map came through this helper;
 * device_dma_alloc_sg had its own copy of the loop because its pages are not
 * contiguous.  The record was written by dma_region_add() at creation -- which
 * only the scatter-gather path reaches, since it maps as it allocates -- so a
 * region allocated by one call and mapped by another read back as `mapped for
 * task 0x0' for ever, and dma_region_drop() skipped its vm_map_remove().  The
 * pages went back to the VM with a live user mapping and vm_page_release
 * refused to free one.
 *
 * 🔑 The field even said so, in words: `task' was documented as null for a
 * contiguous buffer.  That was TRUE when it was written -- the field was invented for the sg path
 * and the panic it fixed -- and became false the day device_dma_map_user
 * started mapping contiguous regions into tasks.  Nobody came back to the
 * comment, because nothing made them.
 *
 * So the recording is not something a mapping function must remember to do:
 * it is what this function does, and it is the only function that maps.
 * `pa_list' is NULL for a contiguous run from `phys_base', which is the only
 * difference the two former callers had.
 *
 * ⚠️ AND A MAPPING THAT CANNOT BE RECORDED IS NOT MADE.  If the pages belong
 * to a region that already has its one slot filled, this fails rather than
 * mapping and staying quiet -- staying quiet is precisely what produced the
 * panic.  Pages belonging to no region at all are a different thing and are
 * allowed: that is device_mmio_map putting a BAR in a driver's map, and there
 * is nothing to record.
 *
 * #1210: and `want' says which of the two it is: the id of the region that the
 * pages are a buffer of, or 0 for a device's.  A buffer whose region had gone,
 * freed or taken back as its owner ended, was mapped as if it were a BAR, and
 * its pages were somebody else's by then.
 */
static kern_return_t
map_pages_into_task(task_t		task,
		    uint64_t		want,		/* #1210; 0: a BAR's */
		    vm_offset_t		phys_base,	/* page-aligned */
		    const vm_offset_t	*pa_list,	/* null: contiguous */
		    unsigned int	npages,
		    vm_offset_t		*uva_out)
{
	vm_map_t		map = task->map;
	vm_offset_t		uva = 0;
	vm_size_t		size = (vm_size_t) npages * PAGE_SIZE;
	struct dma_region	*region;
	unsigned int		page;
	kern_return_t		kr;
	unsigned int		i;
	int			reserved = 0;

	if (npages == 0)
		return KERN_INVALID_ARGUMENT;

	/*
	 * Find the region and RESERVE it under the lock (#538): a region
	 * records one mapping, and two mappers that both found `task' empty
	 * would both proceed.  The reservation is the task without `mapped',
	 * and while it stands nobody drops the region (#1210).
	 */
	mutex_lock(&device_table_lock);
	region = dma_region_of(pa_list ? pa_list[0] : phys_base, &page);
	if (want != 0 && (region == 0 || region->id != want)) {	/* #1210 */
		mutex_unlock(&device_table_lock);
		return KERN_INVALID_ADDRESS;
	}
	if (region != 0) {
		uint64_t	rid = region->id;
		task_t		rtask = region->task;
		vm_offset_t	ruva = region->uva;
		vm_size_t	rsize = region->size;

		if (rtask != TASK_NULL) {
			mutex_unlock(&device_table_lock);
			printf("device: refusing to map region %llu again: it "
			       "is already mapped for task 0x%lx at uva 0x%lx, "
			       "and a region records one mapping\n",
			       (unsigned long long)rid, (unsigned long)rtask,
			       (unsigned long)ruva);
			return KERN_RESOURCE_SHORTAGE;
		}
		if (size != rsize) {
			mutex_unlock(&device_table_lock);
			printf("device: refusing to map %lu bytes of region "
			       "%llu, which is %lu: the record covers the "
			       "whole region or nothing\n",
			       (unsigned long)size, (unsigned long long)rid,
			       (unsigned long)rsize);
			return KERN_INVALID_ARGUMENT;
		}
		if (task_has_ended(task)) {		/* #1210 */
			mutex_unlock(&device_table_lock);
			return KERN_TERMINATED;
		}
		task_reference(task);
		region->task = task;
		region->mapped = 0;
		reserved = 1;
	}
	mutex_unlock(&device_table_lock);

	kr = vm_map_enter(map, &uva, size, 0, TRUE,
			  VM_OBJECT_NULL, (vm_offset_t)0, FALSE,
			  VM_PROT_READ | VM_PROT_WRITE,
			  VM_PROT_READ | VM_PROT_WRITE,
			  VM_INHERIT_NONE);
	if (kr != KERN_SUCCESS) {
		if (reserved)
			dma_region_unreserve(region, task);
		return kr;
	}

	for (i = 0; i < npages; i++) {
		vm_offset_t pa = pa_list ? pa_list[i]
					 : phys_base + i * PAGE_SIZE;

		if (pmap_enter(map->pmap, uva + i * PAGE_SIZE, pa,
			       VM_PROT_READ | VM_PROT_WRITE, TRUE) != 0) {
			(void) vm_map_remove(map, uva, uva + size,
					     VM_MAP_NO_FLAGS);
			if (reserved)
				dma_region_unreserve(region, task);
			return KERN_RESOURCE_SHORTAGE;
		}
	}

	if (reserved) {
		mutex_lock(&device_table_lock);
		assert(region->task == task && !region->mapped);
		region->uva = uva;
		region->mapped = 1;
		mutex_unlock(&device_table_lock);
	}

	*uva_out = uva;
	return KERN_SUCCESS;
}

/*
 * device_dma_map_user — map a kernel DMA buffer into a user task.
 * kva: kernel VA returned by device_dma_alloc (physically contiguous).
 * Returns user VA accessible by the driver process.
 */
kern_return_t
ds_master_device_dma_map_user(
	ipc_port_t		master_port,
	vm_address_t		kva,
	vm_size_t		size,
	ipc_port_t		task_port,
	vm_address_t		*uva_out)
{
	uint64_t	id = 0;
	task_t		task;
	vm_offset_t	uva;
	vm_offset_t	pa = 0;
	kern_return_t	kr;

	kr = check_driver_port(master_port);
	if (kr != KERN_SUCCESS)
		return kr;

	if (kva == 0 || size == 0)
		return KERN_INVALID_ARGUMENT;

	/*
	 * 🔑 THE REGION HAS TO BE THIS TASK'S (#511).  Holding the master
	 * device port was the whole of the authority here, so any task that
	 * asked bootstrap for it could map ANOTHER server's DMA buffer into a
	 * task of its choosing -- the same defect as mmio_map's, one argument
	 * over, and it needs no claim to answer: the kernel made the
	 * allocation and recorded who asked for it.
	 *
	 * #1210: what is mapped below is the region found here, by its id and
	 * by its first frame as its record has it, or nothing: this address and
	 * that frame can be another's by then.  The id is 0 for a region that
	 * is going at this moment.
	 */
	{
		task_t		me = current_task();
		unsigned int	i;

		urmach_rcu_read_lock();
		for (i = 0; i < DEVICE_MAX_DMA_REGIONS; i++)
			if (dma_region[i].kva == kva) {
				if (dma_region[i].owner == me) {
					id = dma_region[i].id;
					pa = dma_region[i].pa[0];
				}
				break;
			}
		urmach_rcu_read_unlock();

		if (id == 0) {
			printf("device_dma_map_user: 0x%lx is not a region "
			       "this task allocated\n", (unsigned long)kva);
			return KERN_NO_ACCESS;
		}
	}

	task = convert_port_to_task(task_port);
	if (task == TASK_NULL)
		return KERN_INVALID_ARGUMENT;

	/*
	 * ── The mapping is RECORDED, and it never was (#531) ─────────────
	 *
	 * 🔴 THIS FUNCTION MAPPED AND REMEMBERED NOTHING.  `region' and `page'
	 * were declared right above and never assigned -- the fossil of a
	 * version that did.  So a region's `task'/`uva' pair was written in
	 * exactly one place, dma_region_add(), which means only the
	 * scatter-gather allocator ever recorded one: it maps as it allocates.
	 * A region from device_dma_alloc() and mapped afterwards by this call
	 * read back as `mapped for task 0x0' for ever.
	 *
	 * 🔥 And dma_region_drop() skips its vm_map_remove() when there is no
	 * task recorded, so those pages went back to the VM with a live user
	 * mapping still on them.  The bill is a panic in vm_page_release:
	 *
	 *	device: ... died holding DMA region 50 (12288 bytes,
	 *	        mapped for task 0x0 at uva 0x0 pmap 0x0)
	 *	  still mapped by pmap 0xffffc000013c5f20 at va 0x19000
	 *	panic: vm_page_release: page 0x2544000 still mapped (#385)
	 *
	 * -- the block server's virtio queue, allocated by one call and mapped
	 * by this one, which is the ordinary way a driver gets a ring it can
	 * both read and hand to a device.
	 *
	 * ⚠️ A kva that belongs to no region is REFUSED rather than mapped.
	 * Mapping one would be handing a task an arbitrary piece of kernel
	 * memory with nothing recording it -- and nothing here can revoke what
	 * it did not write down.  The helper below would map it, because
	 * device_mmio_map goes through the same code and a BAR is exactly that:
	 * physical memory with no region behind it.  So it is told which region
	 * it is to be, and finds it again under the mutex before it writes
	 * anything (#538).
	 */

	/*
	 * ⚠️ ONE SLOT, SO ONE MAPPING, AND THE WHOLE REGION.  Both are checked
	 * rather than assumed: a second mapping would overwrite the first and
	 * orphan it, and a partial one would leave dma_region_drop() removing
	 * a range wider than what was mapped -- which on a task's map is not a
	 * no-op, it is somebody else's mapping.
	 */
	kr = map_pages_into_task(task, id, pa, 0,
				 (unsigned int)(round_page(size) / PAGE_SIZE),
				 &uva);
	task_deallocate(task);
	if (kr != KERN_SUCCESS)
		return kr;

	*uva_out = uva;			/* #427: no narrowing cast */
	return KERN_SUCCESS;
}

/*
 * ── The mappings a claim made of its device's memory (#745) ──────────
 *
 * 🔴 A REVOCATION LEFT THE DRIVER ITS REGISTERS.  device_master_cap_revoked()
 * dropped the claim and its IOMMU domain, so the device stopped reaching
 * memory -- and the BARs the driver had mapped stayed in its address space, so
 * it went on programming the device.  Nothing recorded those mappings: the
 * kernel could not take back what it had never written down.
 *
 * 🔑 So every mapping of a claimed device's memory is written down here when it
 * is made -- the device, the task it was made in, where, how much, and the
 * frames -- and a mapping that cannot be written down is not made: one the
 * kernel could not take back is not one it may give.  It is written down under
 * device_table_lock with the claim looked for again, so a revocation that ran
 * between the check and the mapping finds the record, or the record finds the
 * claim gone and the mapping is undone.  #610: and MMIO in the claim, since the
 * one found can be another this task has made meanwhile, that carries none.
 *
 * ⚠️ Taken back by its frames and not by its address (vm_map_remove_frames(),
 * #599): the task may have unmapped the range and mapped something else there.
 * A task holds a reference while it is in the table, given back when its record
 * goes: when it unmaps, when the claim ends, when it dies.
 */
#define MMIO_MAPPINGS_MAX	64

struct mmio_mapping {
	natural_t	bdf;		/* DEVICE_DMA_NO_BDF: the slot is free */
	task_t		task;		/* where it was made, referenced */
	vm_offset_t	uva;		/* page-aligned */
	vm_size_t	size;		/* a whole number of pages */
	vm_offset_t	phys;		/* page-aligned, contiguous */
	uint8_t		fb;		/* #499: covers the published framebuffer */
	vm_map_t	map;		/* #1101: the map it is in, whose
					   mmio_records counts it */
};

static struct mmio_mapping mmio_mapping[MMIO_MAPPINGS_MAX] = {
	[0 ... MMIO_MAPPINGS_MAX - 1] = { .bdf = DEVICE_DMA_NO_BDF }
};

/*
 * ── The published framebuffer, while a task maps it (#499) ──────────────
 *
 * How many records above cover the framebuffer device_framebuffer() publishes,
 * under device_table_lock.  The first one made hands the screen over -- the
 * machine's own user of it, the framebuffer console on x86-64, steps back -- and
 * the last one gone takes it back.  A count and not a holder, because one task
 * may map the region twice, and the screen is the kernel's again only when no
 * mapping of it is left.
 *
 * 🔑 THE RECORDS, BECAUSE THEY ALREADY END EVERY WAY A MAPPING ENDS: the map
 * loses the range -- vm_deallocate(), device_mmio_unmap(), a piece of either,
 * an out-of-line send that deallocates -- and the VM says so
 * (device_mmio_range_removed, #1101), its claim ends (mmio_mappings_withdraw),
 * or it dies (mmio_mappings_task_died).  Counting anywhere else would have to
 * find those again, and a way it missed would leave the console silent for
 * the rest of the boot: before #1101 only device_mmio_unmap() of a whole
 * record was told, and a mapping deallocated, or unmapped in two pieces, kept
 * the console quiet until its task died.
 */
static unsigned int fb_mappings;

/*
 * fb_hand_lock, #1101: a change of fb_mappings and its application -- the console stepping
 * back, or coming back -- in one order.  Held from the change through the
 * call, so that a 1->0 and a 0->1 on two processors cannot reach the console
 * reversed: fbcons_hand_over() returns at once on a screen it still holds, and
 * the console went on drawing over the new owner's.  Taken before
 * device_table_lock, never with a map locked: what this file asks of the VM
 * while holding it, vm_map_remove_frames(), does not come back through the
 * notification vm_map_remove() sends.  Declared at the top, with
 * device_table_lock.
 */

/*
 * Does [phys, phys + size) cover any of the published framebuffer?  Any of it
 * and not all: a task that maps part of the screen draws on that part, and the
 * console drawing there too is the interleaving the handover ends.
 */
static int
mmio_covers_framebuffer(vm_offset_t phys, vm_size_t size)
{
	struct device_md_framebuffer	md;
	uint64_t			fb_end;

	if (!device_md_framebuffer(&md))
		return 0;
	fb_end = md.addr + (uint64_t)md.pitch * md.height;
	return (uint64_t)phys < fb_end && md.addr < (uint64_t)phys + size;
}

/*
 * Take back from `task' the pages of [uva, uva + size) that still map the
 * device's frames from `phys' on, and leave the rest.
 */
static void
mmio_mapping_take_back(task_t task, vm_offset_t uva, vm_size_t size,
		       vm_offset_t phys)
{
	vm_offset_t	pa[64];
	unsigned int	npages = (unsigned int)(size / PAGE_SIZE), done = 0;
	unsigned int	i, n;

	while (done < npages) {
		n = npages - done < 64 ? npages - done : 64;
		for (i = 0; i < n; i++)
			pa[i] = phys + (vm_offset_t)(done + i) * PAGE_SIZE;
		(void) vm_map_remove_frames(task->map,
					    uva + (vm_offset_t)done * PAGE_SIZE,
					    pa, n, VM_MAP_NO_FLAGS);
		done += n;
	}
}

/*
 * Write down a mapping just made of claimed device `bdf' in `task', for the
 * caller's claim.  If the claim is gone, the table is full or `task' has ended
 * (#1210), the mapping is taken back and the answer says why.
 */
static kern_return_t
mmio_mapping_keep(natural_t bdf, task_t task, vm_offset_t uva, vm_size_t size,
		  vm_offset_t phys)
{
	unsigned	i;
	kern_return_t	kr = KERN_RESOURCE_SHORTAGE;
	int		fb = mmio_covers_framebuffer(phys, size);	/* #499 */
	int		handed = 0;

	mutex_lock(&fb_hand_lock);			/* #1101 */
	mutex_lock(&device_table_lock);
	if (!claim_still_carries(bdf, (unsigned int)CAP_OP_PCI_MMIO_MAP)) {
		kr = KERN_NO_ACCESS;
	} else if (task_has_ended(task)) {		/* #1210 */
		kr = KERN_TERMINATED;
	} else {
		for (i = 0; i < MMIO_MAPPINGS_MAX; i++)
			if (mmio_mapping[i].bdf == DEVICE_DMA_NO_BDF)
				break;
		if (i < MMIO_MAPPINGS_MAX) {
			task_reference(task);
			mmio_mapping[i].task = task;
			mmio_mapping[i].uva  = uva;
			mmio_mapping[i].size = size;
			mmio_mapping[i].phys = phys;
			mmio_mapping[i].bdf  = bdf;
			mmio_mapping[i].fb   = (uint8_t)fb;
			mmio_mapping[i].map  = task->map;	/* #1101 */
			task->map->mmio_records++;
			if (fb && fb_mappings++ == 0)
				handed = 1;
			kr = KERN_SUCCESS;
		}
	}
	mutex_unlock(&device_table_lock);

	/* #499: after the record, device_table_lock let go -- and #1101, under
	 * fb_hand_lock, so that it reaches the console in the count's order. */
	if (handed)
		device_md_framebuffer_handed((unsigned long)task);
	mutex_unlock(&fb_hand_lock);

	if (kr != KERN_SUCCESS) {
		printf("device: a mapping of %02x:%02x.%u is not given: %s "
		       "(#745)\n", (unsigned)(bdf >> 8),
		       (unsigned)((bdf >> 3) & 0x1F), (unsigned)(bdf & 7),
		       kr == KERN_NO_ACCESS ? "its claim ended, or gave the "
		       "registers up, while it was made"
		       : kr == KERN_TERMINATED ? "the task it was made in has "
		       "ended"
		       : "the kernel has no room to record it, so it could "
		       "not be taken back");
		mmio_mapping_take_back(task, uva, size, phys);
	}
	return kr;
}

/*
 * #1101: a record's slot given up, under device_table_lock -- what it held for
 * the framebuffer's count and for its map's mmio_records given back.  1 if it
 * was the last of the framebuffer's.  The task's reference is the caller's to
 * drop, with the lock let go.
 */
static int
mmio_slot_free(unsigned int i)
{
	int last = mmio_mapping[i].fb && --fb_mappings == 0;

	mmio_mapping[i].map->mmio_records--;
	mmio_mapping[i].bdf = DEVICE_DMA_NO_BDF;
	mmio_mapping[i].task = TASK_NULL;
	mmio_mapping[i].map = VM_MAP_NULL;
	return last;
}

/*
 * #1101: what [start, end) took from the records made in `map'.  A record
 * wholly inside goes; one the range cuts keeps what is left of it -- its head,
 * its tail, or both as two records -- so that a mapping unmapped in pieces
 * gives its record up with its last piece.  Each piece covers the framebuffer
 * or not by its own frames, and the count follows; at zero the screen goes
 * back to the console, with fb_hand_lock held from the change.  A record cut
 * in two with no slot for its second piece is kept whole, and says so: the
 * screen then stays the task's until it dies, the way every partial unmap
 * left it before #1101.
 */
static void
mmio_records_cut(vm_map_t map, vm_offset_t start, vm_offset_t end)
{
	unsigned int i, j;

	mutex_lock(&fb_hand_lock);
	for (i = 0; i < MMIO_MAPPINGS_MAX; i++) {
		struct mmio_mapping	*m = &mmio_mapping[i];
		task_t			gone = TASK_NULL, task = TASK_NULL;
		vm_offset_t		rs, re, cs, ce;
		int			last = 0, before, after, whole = 0;

		mutex_lock(&device_table_lock);
		if (m->bdf == DEVICE_DMA_NO_BDF || m->map != map ||
		    m->uva >= end || m->uva + m->size <= start) {
			mutex_unlock(&device_table_lock);
			continue;
		}
		task = m->task;
		rs = m->uva;
		re = m->uva + m->size;
		cs = start > rs ? start : rs;
		ce = end < re ? end : re;
		before = fb_mappings;
		if (cs == rs && ce == re) {
			gone = task;
			last = mmio_slot_free(i);
		} else if (cs > rs && ce < re) {
			for (j = 0; j < MMIO_MAPPINGS_MAX; j++)
				if (mmio_mapping[j].bdf == DEVICE_DMA_NO_BDF)
					break;
			if (j == MMIO_MAPPINGS_MAX) {
				whole = 1;
			} else {
				task_reference(task);	/* the second record's */
				mmio_mapping[j] = *m;
				mmio_mapping[j].uva = ce;
				mmio_mapping[j].size = re - ce;
				mmio_mapping[j].phys = m->phys + (ce - rs);
				mmio_mapping[j].fb = (uint8_t)mmio_covers_framebuffer(
					mmio_mapping[j].phys, mmio_mapping[j].size);
				map->mmio_records++;
				fb_mappings += mmio_mapping[j].fb;
				fb_mappings -= m->fb;
				m->size = cs - rs;
				m->fb = (uint8_t)mmio_covers_framebuffer(m->phys,
									 m->size);
				fb_mappings += m->fb;
			}
		} else {
			fb_mappings -= m->fb;
			if (cs > rs) {			/* the head is left */
				m->size = cs - rs;
			} else {			/* the tail is left */
				m->phys += ce - rs;
				m->uva = ce;
				m->size = re - ce;
			}
			m->fb = (uint8_t)mmio_covers_framebuffer(m->phys, m->size);
			fb_mappings += m->fb;
		}
		after = fb_mappings;
		if (gone == TASK_NULL && before != 0 && after == 0)
			last = 1;
		mutex_unlock(&device_table_lock);

		if (whole)
			printf("device: a mapping in task 0x%lx at 0x%lx cut in "
			       "two, and no slot for its second piece: kept "
			       "whole (#1101)\n", (unsigned long)task,
			       (unsigned long)rs);
		if (last)
			device_md_framebuffer_returned((unsigned long)task);
		if (gone != TASK_NULL)
			task_deallocate(gone);
	}
	mutex_unlock(&fb_hand_lock);
}

/*
 * #1101: from the VM, of a range a map with records lost -- see vm_map.h.  No
 * lock held, the map unlocked.
 */
void
device_mmio_range_removed(vm_map_t map, vm_offset_t start, vm_offset_t end)
{
	mmio_records_cut(map, start, end);
}

/*
 * Take back every mapping of device `bdf', from whichever task it was made in,
 * except `dying', whose map is going anyway: its claim has ended.  Returns how
 * many were taken back.
 */
static unsigned int
mmio_mappings_withdraw(natural_t bdf, task_t dying)
{
	unsigned int i, taken = 0;

	mutex_lock(&fb_hand_lock);			/* #1101 */
	for (i = 0; i < MMIO_MAPPINGS_MAX; i++) {
		struct mmio_mapping m;
		int last;

		mutex_lock(&device_table_lock);
		if (mmio_mapping[i].bdf != bdf) {
			mutex_unlock(&device_table_lock);
			continue;
		}
		m = mmio_mapping[i];
		last = mmio_slot_free(i);		/* #499, #1101 */
		mutex_unlock(&device_table_lock);

		if (m.task != dying) {
			mmio_mapping_take_back(m.task, m.uva, m.size, m.phys);
			printf("device: the mapping of %02x:%02x.%u at 0x%lx (%lu "
			       "bytes) in task 0x%lx is taken back with its "
			       "claim (#745)\n", (unsigned)(bdf >> 8),
			       (unsigned)((bdf >> 3) & 0x1F), (unsigned)(bdf & 7),
			       (unsigned long)m.uva, (unsigned long)m.size,
			       (unsigned long)m.task);
			taken++;
		}
		/*
		 * #1101: the screen to the console once the mapping is gone,
		 * and not before: repainted first, the task could draw over the
		 * repaint until the take-back, and fbcons_scroll() trusts
		 * fb_cell[], so those cells were never drawn again.
		 */
		if (last)
			device_md_framebuffer_returned((unsigned long)m.task);
		task_deallocate(m.task);
	}
	mutex_unlock(&fb_hand_lock);
	return taken;
}

/*
 * The records of a task that is dying, given up with their references: its map
 * goes with it, and a reference kept here would pin its task struct (#513).
 */
static void
mmio_mappings_task_died(task_t task)
{
	unsigned int i;

	mutex_lock(&fb_hand_lock);			/* #1101 */
	for (i = 0; i < MMIO_MAPPINGS_MAX; i++) {
		task_t gone = TASK_NULL;
		int last = 0;

		mutex_lock(&device_table_lock);
		if (mmio_mapping[i].bdf != DEVICE_DMA_NO_BDF &&
		    mmio_mapping[i].task == task) {
			gone = mmio_mapping[i].task;
			last = mmio_slot_free(i);	/* #499, #1101 */
		}
		mutex_unlock(&device_table_lock);
		if (last)
			device_md_framebuffer_returned((unsigned long)gone);
		if (gone != TASK_NULL)
			task_deallocate(gone);
	}
	mutex_unlock(&fb_hand_lock);
}

/*
 * device_mmio_map — map a physical MMIO range (PCI BAR) into a user task.
 * phys_addr need not be page-aligned; the returned uva has the same
 * page offset as phys_addr.
 */
kern_return_t
ds_master_device_mmio_map(
	ipc_port_t		master_port,
	vm_address_t		phys_addr,
	vm_size_t		size,
	ipc_port_t		task_port,
	vm_address_t		*uva_out)
{
	task_t		task;
	vm_offset_t	phys_base;
	vm_offset_t	page_offset;
	vm_offset_t	uva;
	vm_size_t	round_sz;
	kern_return_t	kr;
	natural_t	bdf = DEVICE_DMA_NO_BDF;

	kr = check_master_port(master_port);
	if (kr != KERN_SUCCESS)
		return kr;

	if (phys_addr == 0 || size == 0)
		return KERN_INVALID_ARGUMENT;

	task = convert_port_to_task(task_port);
	if (task == TASK_NULL)
		return KERN_INVALID_ARGUMENT;

	phys_base   = trunc_page((vm_offset_t)phys_addr);
	page_offset = (vm_offset_t)phys_addr - phys_base;
	round_sz    = round_page(page_offset + size);

	kr = check_mmio_phys(phys_base, round_sz, &bdf);
	if (kr != KERN_SUCCESS) {
		task_deallocate(task);
		return kr;
	}

	kr = map_pages_into_task(task, 0, phys_base, 0,
				 (unsigned int)(round_sz / PAGE_SIZE), &uva);
	if (kr == KERN_SUCCESS)				/* #745 */
		kr = mmio_mapping_keep(bdf, task, uva, round_sz, phys_base);
	task_deallocate(task);
	if (kr != KERN_SUCCESS)
		return kr;

	/*
	 * #427: no cast.  This used to be `(unsigned int)(uva + page_offset)'
	 * -- an EXPLICIT narrowing of a 64-bit vm_offset_t, so the compiler
	 * said nothing, and the address a task was told to use was the low
	 * half of the one it had been given.  It would have worked anyway for
	 * a long time: vm_map_enter() searches from the map's min_offset, so
	 * the first hole in a sparse task is low.  Which is the worst shape a
	 * defect can have -- right until the low four gigabytes are busy.
	 */
	*uva_out = uva + page_offset;
	return KERN_SUCCESS;
}


/*
 * device_region_map — map one of a claimed device's regions (#511).
 *
 * 🔑 The caller says WHICH region and cannot say where it is.  The kernel
 * measured the device's regions when it was handed over, so both the address
 * and the width come from the hardware rather than from an argument -- there
 * is nothing here that could name somebody else's memory.
 */
kern_return_t
ds_master_device_region_map(
	ipc_port_t		master_port,
	natural_t		bdf,
	natural_t		index,
	ipc_port_t		task_port,
	vm_address_t		*uva_out,
	vm_size_t		*size_out)
{
	task_t		task;
	task_t		me = current_task();
	kern_return_t	kr;
	unsigned	i;
	vm_offset_t	phys_base, uva;
	vm_size_t	round_sz;
	unsigned int	page_offset;
	unsigned	n;
	uint64_t	rbase, rsize;

	kr = check_driver_port(master_port);
	if (kr != KERN_SUCCESS)
		return kr;

	/*
	 * Everything the mapping needs is copied out of the read section;
	 * the mapping itself sleeps and cannot be inside one (#538).
	 */
	urmach_rcu_read_lock();
	n = device_nclaims;
	for (i = 0; i < n; i++)
		if (device_claim[i].bdf == bdf)
			break;
	if (i == n || device_claim[i].task != me) {
		urmach_rcu_read_unlock();
		printf("device_region_map: %u:%u.%u is not this task's\n",
		       (unsigned)(bdf >> 8), (unsigned)((bdf >> 3) & 0x1F),
		       (unsigned)(bdf & 0x7));
		return KERN_NO_ACCESS;
	}
	if ((device_claim[i].ops & (unsigned int)CAP_OP_PCI_MMIO_MAP) == 0) {
		unsigned int ops = device_claim[i].ops;

		urmach_rcu_read_unlock();
		printf("device_region_map: %02x:%02x.%u REFUSED to task 0x%lx "
		       "— its claim carries %s and not MMIO (#621)\n",
		       (unsigned)(bdf >> 8), (unsigned)((bdf >> 3) & 0x1F),
		       (unsigned)(bdf & 7), (unsigned long)me,
		       claim_ops_name(ops));
		return KERN_NO_ACCESS;
	}
	if (index >= device_claim[i].nregions
	    || device_claim[i].region[index].is_io) {
		urmach_rcu_read_unlock();
		return KERN_INVALID_ARGUMENT;
	}
	rbase = device_claim[i].region[index].base;
	rsize = device_claim[i].region[index].size;
	urmach_rcu_read_unlock();

	task = convert_port_to_task(task_port);
	if (task == TASK_NULL)
		return KERN_INVALID_ARGUMENT;

	phys_base   = trunc_page((vm_offset_t)rbase);
	page_offset = (unsigned int)(rbase - phys_base);
	round_sz    = round_page(page_offset + rsize);

	kr = map_pages_into_task(task, 0, phys_base, 0,
				 (unsigned int)(round_sz / PAGE_SIZE), &uva);
	if (kr == KERN_SUCCESS)				/* #745 */
		kr = mmio_mapping_keep(bdf, task, uva, round_sz, phys_base);
	task_deallocate(task);
	if (kr != KERN_SUCCESS)
		return kr;

	*uva_out  = uva + page_offset;
	*size_out = (vm_size_t)rsize;
	return KERN_SUCCESS;
}

/*
 * Which region the device's BAR slot `bar' is (#978).
 *
 * A device says where a structure of its own lies by BAR slot -- a capability of
 * virtio's, or the MSI-X table's -- and a region is mapped by its place among those
 * that exist.  Who counts slots that are empty, unassigned or the upper half of
 * another is the loop that measured them, and nobody has to repeat it.
 */
kern_return_t
ds_master_device_region_of_bar(
	ipc_port_t		master_port,
	natural_t		bdf,
	natural_t		bar,
	natural_t		*index_out)
{
	task_t		me = current_task();
	kern_return_t	kr;
	unsigned int	i, n;

	kr = check_driver_port(master_port);
	if (kr != KERN_SUCCESS)
		return kr;

	kr = KERN_NO_ACCESS;
	urmach_rcu_read_lock();
	for (i = 0; i < device_nclaims; i++)
		if (device_claim[i].bdf == bdf && device_claim[i].task == me)
			break;
	if (i < device_nclaims) {
		kr = KERN_INVALID_ARGUMENT;
		for (n = 0; n < device_claim[i].nregions; n++)
			if (device_claim[i].region[n].bar == bar) {
				*index_out = n;
				kr = KERN_SUCCESS;
				break;
			}
	}
	urmach_rcu_read_unlock();
	return kr;
}

/*
 * device_mmio_unmap — remove an MMIO mapping from a user task.
 */
kern_return_t
ds_master_device_mmio_unmap(
	ipc_port_t		master_port,
	vm_address_t		uva,
	vm_size_t		size,
	ipc_port_t		task_port)
{
	task_t		task;
	kern_return_t	kr;

	kr = check_driver_port(master_port);
	if (kr != KERN_SUCCESS)
		return kr;

	task = convert_port_to_task(task_port);
	if (task == TASK_NULL)
		return KERN_INVALID_ARGUMENT;

	/*
	 * #745: and its record, which a revocation would otherwise take back
	 * -- given up by vm_map_remove()'s notice of the range, as for any
	 * other way the map loses it, a piece included (#1101).
	 */
	kr = vm_map_remove(task->map,
			   trunc_page((vm_offset_t)uva),
			   round_page((vm_offset_t)uva + size),
			   FALSE);
	task_deallocate(task);
	return kr;
}

/* ---- I/O port access ---- */


/*
 * Is this I/O port inside a claimed device's I/O BAR, and is that claim this
 * task's? (#511)
 *
 * 🔴 device_io_port_read/write CHECKED THE SIZE.  An x86 I/O port is the
 * other way into a device -- the virtio driver programs its whole queue
 * through BAR0 that way -- and any task holding the master device port could
 * write any port on the machine.
 *
 * 🔑 THE WHOLE WINDOW, not its first address.  This compared the BASE while
 * the kernel had no way to know how wide an I/O BAR was -- so virtio reading
 * its registers at base+offset matched nothing and passed by default, and the
 * check caught a stranger at the front door and not one that stepped
 * sideways.  The regions are measured when the device is claimed now, so the
 * range is the range.
 *
 * 🔑 A PORT NO CLAIM COVERS IS REFUSED, every byte of the access (#620).  It
 * used to stay reachable to any holder of the master device port, for the
 * legacy devices behind no PCI BAR -- the serial lines, the keyboard -- which
 * a driver reached without claiming them, and a rule that refused everything
 * unattributed would have taken them away.  Every driver in the tree claims
 * what it drives now -- char_server the UARTs and the 8042 -- the kernel's
 * console writes COM1 from inside the kernel, and a task that wants a legacy
 * port claims it first.  What device_md_io_reserved() names is refused even
 * to a claim: the 8254 and its gate, the PCI configuration ports, the CMOS,
 * the 8259s, the ISA DMA controller, and on x86-64 the PM timer where it is
 * a port (#508, #597, #599, #620).
 */
/*
 * Legacy I/O ranges a task has claimed (#497).
 *
 * 🔑 SEPARATE FROM device_claim[] BECAUSE IT ANSWERS A DIFFERENT QUESTION.
 * That table is about PCI: an entry is a bus/device/function, its regions are
 * MEASURED from the BARs when the device is handed over, and the whole point
 * is that the caller cannot name an address.  A legacy device has no BAR to
 * measure and no bdf to name it by, so the caller has to say where -- which is
 * the weaker contract, and mixing the two would weaken the strong one.
 *
 * ⚠️ Four entries, and that is the number of legacy ranges this system has any
 * business handing out: the two serial lines and the two halves of the 8042.
 * A fifth claim is refused rather than silently dropped.
 */
#define	IO_CLAIM_MAX	4

struct io_claim {
	task_t		task;
	unsigned int	base;
	unsigned int	count;
	struct urmach_rcu_head	rcu;		/* #538: see device_claim */
	volatile int		retiring;
};

static struct io_claim	io_claim[IO_CLAIM_MAX];

/*
 * io_hand_lock, #1213: a change of io_claim[] and its application, in one
 * order, as fb_hand_lock has it for the framebuffer (#1101).  The kernel's own
 * user of a range -- the console, of COM1 on x86-64 -- steps back from it when
 * it is claimed and takes it again when it is given back, and it is told once
 * device_table_lock has been let go.  Told with nothing held, it heard of two
 * changes in the other order: a port that a driver had just claimed was
 * written by the console too, and one that was nobody's by nobody, for the
 * rest of the boot.  Held from before the change until the console has been
 * told, by a claim, the range given back and the end of the task that has it.
 * Taken before device_table_lock.  Declared at the top, with it.
 */

/*
 * ── Retiring a slot (#538) ─────────────────────────────────────────────
 *
 * An entry is UNLINKED under the mutex -- the field every lookup matches on
 * goes first, with a barrier -- and its slot is marked retiring.  The mark
 * clears in a callback that urmach_call_rcu() runs after a grace period,
 * which every reader in a section has by then left.  Only then may the slot
 * be taken again.  Until then a reader that matched the old entry reads the
 * old entry's other fields whole, which is the whole of what the sections
 * are for.
 *
 * ⚠️ The callback runs in thread context but from the idle thread (rcu.h),
 * so it sleeps in nothing and takes no mutex: a store, and for a DMA region
 * a kfree, which rcu.h permits by name.  On one processor with nobody else
 * running, urmach_call_rcu() runs it inline, in the caller's context -- and
 * that is correct too, because a reader cannot be mid-walk on the only
 * processor while the unlinker is running on it.
 *
 * ⚠️ Task references are dropped at the unlink and not here: task_free()
 * reaches vm_map_deallocate(), which can sleep.  That is safe because no
 * reader follows a task pointer from an entry -- they compare it with
 * current_task(); the one lookup that follows it, claim_holder(), takes the
 * mutex instead.
 */
static void
claim_slot_retired(struct urmach_rcu_head *h)
{
	struct device_claim_entry *e = (struct device_claim_entry *)
		((char *)h - __builtin_offsetof(struct device_claim_entry, rcu));

	publish_barrier();
	e->retiring = 0;
}

static void
io_slot_retired(struct urmach_rcu_head *h)
{
	struct io_claim *e = (struct io_claim *)
		((char *)h - __builtin_offsetof(struct io_claim, rcu));

	publish_barrier();
	e->retiring = 0;
}

static void
dma_slot_retired(struct urmach_rcu_head *h)
{
	struct dma_region *r = (struct dma_region *)
		((char *)h - __builtin_offsetof(struct dma_region, rcu));

	if (r->pa != 0)
		kfree((vm_offset_t)r->pa, r->npages * sizeof(vm_offset_t));
	if (r->ix != 0)
		kfree((vm_offset_t)r->ix, r->npages * sizeof(struct dma_page_ix));
	r->pa = 0;
	r->ix = 0;
	r->npages = 0;
	r->share = TASK_NULL;		/* no longer anyone's (#610) */
	publish_barrier();
	r->retiring = 0;
}

/*
 * Does every port of [port, port + size) belong to this task, which said so
 * by claiming it?  KERN_SUCCESS when each one is inside a range it claimed;
 * KERN_NO_ACCESS when one is somebody else's, said, or nobody's (#620): a port
 * no task claimed is no longer every task's.  The refusal of a port nobody
 * claimed is silent, as check_io_port()'s of a reserved one is -- the caller
 * reports it, and a loop asking again would flood the console.
 */
static kern_return_t
check_io_claim(unsigned int port, unsigned int size)
{
	task_t		me = current_task();
	unsigned int	p, i;
	unsigned int	base = 0, count = 0;
	task_t		holder = TASK_NULL;

	urmach_rcu_read_lock();
	for (p = port; p < port + size; p++) {
		holder = TASK_NULL;
		for (i = 0; i < IO_CLAIM_MAX; i++) {
			task_t t = io_claim[i].task;

			if (t == TASK_NULL)
				continue;
			base  = io_claim[i].base;
			count = io_claim[i].count;
			if (p < base || p >= base + count)
				continue;
			holder = t;
			break;
		}
		if (holder != me)
			break;
	}
	urmach_rcu_read_unlock();

	if (holder == me)
		return KERN_SUCCESS;
	if (holder == TASK_NULL)
		return KERN_NO_ACCESS;
	/* The slot and what it says, not just the verdict: a refusal that
	 * names no range cannot be told from a table that has been
	 * overwritten -- and one was (#538). */
	printf("device_io_port: 0x%x is inside 0x%x..0x%x, which task %p "
	       "claimed (slot %u of %u; #497)\n", p, base,
	       base + count - 1, (void *)holder, i, (unsigned)IO_CLAIM_MAX);
	return KERN_NO_ACCESS;
}

/* #599: does the caller hold a claim covering all of [base, base + count)? */
static int
holds_io_window(unsigned int base, unsigned int count)
{
	task_t		me = current_task();
	unsigned int	i;
	int		held = 0;

	urmach_rcu_read_lock();
	for (i = 0; i < IO_CLAIM_MAX && !held; i++) {
		if (io_claim[i].task != me)
			continue;
		if (io_claim[i].base <= base &&
		    base + count <= io_claim[i].base + io_claim[i].count)
			held = 1;
	}
	urmach_rcu_read_unlock();
	return held;
}

/*
 * #599: see device_master.defs.  Refused to anyone but the holder of the
 * whole window, so a divisor can be set only by the one driver the kernel's
 * console knows is there.
 */
kern_return_t
ds_master_device_io_port_set_divisor(
	ipc_port_t		master_port,
	natural_t		port,
	natural_t		divisor,
	natural_t		*readback)
{
	unsigned int	rb = 0;
	kern_return_t	kr;

	kr = check_master_port(master_port);
	if (kr != KERN_SUCCESS)
		return kr;
	if (divisor == 0 || divisor > 0xFFFFu)
		return KERN_INVALID_ARGUMENT;
	if (!holds_io_window(port, 8u))
		return KERN_NO_ACCESS;
	if (!device_md_io_set_divisor(port, divisor, &rb))
		return KERN_INVALID_ARGUMENT;
	*readback = (natural_t)rb;
	return KERN_SUCCESS;
}

/* #599: see <device/device_machdep.h> */
int
device_io_port_held(unsigned int port)
{
	unsigned int	i;
	int		held = 0;

	urmach_rcu_read_lock();
	for (i = 0; i < IO_CLAIM_MAX && !held; i++) {
		if (io_claim[i].task == TASK_NULL)
			continue;
		if (io_claim[i].base <= port &&
		    port < io_claim[i].base + io_claim[i].count)
			held = 1;
	}
	urmach_rcu_read_unlock();
	return held;
}

static kern_return_t
check_io_port(unsigned int port, unsigned int size)
{
	task_t		me = current_task();
	unsigned	i, n, b;
	natural_t	other_bdf = DEVICE_DMA_NO_BDF;
	int		mine = 0, past_end = 0;

	/*
	 * 🔴 The ports the kernel keeps are kept from reads and writes too, not
	 * only from claims (#597).  Refusing the claim alone left them to every
	 * holder of the master port: an unclaimed port fell through to
	 * check_io_claim() below, which let it through until #620.  So a task
	 * could drive
	 * the PCI configuration pair as two RPCs outside pci_cfg_port_lock --
	 * the race #597 is about -- or program the 8254 the kernel measures
	 * time with (#508).  Still asked first, and of the whole access,
	 * [port, port + size): a device's I/O window is the BAR's to say, and
	 * a claim of one that decodes a reserved port must not reach it.
	 * Silent: a refusal is the caller's to report, and a loop that asked
	 * again would flood the console.
	 */
	if (device_md_io_reserved(port, size) != 0)
		return KERN_NO_ACCESS;

	/*
	 * #599: a chip reached only by the task that claimed all of it.  An
	 * unclaimed port fell through to check_io_claim() below, which let it
	 * through until #620 -- so any holder of the master port could write
	 * COM1's LCR without claiming a thing.
	 */
	{
		unsigned int wb, wc;

		if (device_md_io_window(port, size, &wb, &wc)) {
			/*
			 * One byte at a time: a 16550 is byte-wide, and a
			 * wider access reached LCR through outw/outl past
			 * the latch refusal and the chip's lock (review).
			 */
			if (size != 1)
				return KERN_INVALID_ARGUMENT;
			if (!holds_io_window(wb, wc))
				return KERN_NO_ACCESS;
		}
	}

	urmach_rcu_read_lock();
	n = device_nclaims;
	for (i = 0; i < n && !mine && !past_end
		    && other_bdf == DEVICE_DMA_NO_BDF; i++) {
		if (device_claim[i].task == TASK_NULL)
			continue;
		if (device_claim[i].bdf == DEVICE_BDF_BUS)
			continue;

		for (b = 0; b < device_claim[i].nregions; b++) {
			uint64_t base = device_claim[i].region[b].base;
			uint64_t rsize = device_claim[i].region[b].size;

			if (!device_claim[i].region[b].is_io)
				continue;
			if ((uint64_t)port < base
			    || (uint64_t)port >= base + rsize)
				continue;

			/*
			 * #620: all of the access, not its first byte -- a
			 * port past the window's end is the window's no
			 * longer, and a port no claim covers is refused.
			 */
			if (device_claim[i].task != me)
				other_bdf = device_claim[i].bdf;
			else if ((uint64_t)port + size <= base + rsize)
				mine = 1;
			else
				past_end = 1;
			break;
		}
	}
	urmach_rcu_read_unlock();

	if (mine)
		return KERN_SUCCESS;
	if (past_end) {
		printf("device_io_port: 0x%x..0x%x runs past the end of a "
		       "window this task holds (#620)\n", port,
		       port + size - 1);
		return KERN_NO_ACCESS;
	}
	if (other_bdf != DEVICE_DMA_NO_BDF) {
		printf("device_io_port: 0x%x is inside %u:%u.%u's "
		       "window, which another task holds\n", port,
		       (unsigned)(other_bdf >> 8),
		       (unsigned)((other_bdf >> 3) & 0x1F),
		       (unsigned)(other_bdf & 0x7));
		return KERN_NO_ACCESS;
	}

	/*
	 * Nothing measured owns it.  Before #497 that was the end of the
	 * question and the answer was always yes; then a task could SAY it
	 * owned a legacy range, and the hole closed where somebody had stepped
	 * into it; since #620 the hole is closed everywhere, and only a range
	 * this task said is its own is reached.
	 */
	return check_io_claim(port, size);
}

kern_return_t
ds_master_device_io_port_read(
	ipc_port_t		master_port,
	unsigned int		port,
	unsigned int		size,
	unsigned int		*data_out)
{
	kern_return_t kr;

	kr = check_master_port(master_port);
	if (kr != KERN_SUCCESS)
		return kr;

	if (size != 1 && size != 2 && size != 4)
		return KERN_INVALID_ARGUMENT;
	/*
	 * #597: the port is cut to 16 bits by device_md_io_read(), and every
	 * check below compares all 32, so 0x10CF8 passed as nothing reserved
	 * and reached 0xCF8.  The claim path already had this bound.
	 */
	if (port > 0xFFFF || port + size > 0x10000)
		return KERN_INVALID_ARGUMENT;

	kr = check_io_port(port, size);
	if (kr != KERN_SUCCESS)
		return kr;

	*data_out = device_md_io_read(port, size);
	return KERN_SUCCESS;
}

kern_return_t
ds_master_device_io_port_write(
	ipc_port_t		master_port,
	unsigned int		port,
	unsigned int		size,
	unsigned int		data)
{
	kern_return_t kr;

	kr = check_master_port(master_port);
	if (kr != KERN_SUCCESS)
		return kr;

	if (size != 1 && size != 2 && size != 4)
		return KERN_INVALID_ARGUMENT;
	/* The same bound as the read, for the same reason (#597). */
	if (port > 0xFFFF || port + size > 0x10000)
		return KERN_INVALID_ARGUMENT;

	kr = check_io_port(port, size);
	if (kr != KERN_SUCCESS)
		return kr;
	/* #599: the divisor latch is opened only by set_divisor */
	if (device_md_io_opens_latch(port, size, data))
		return KERN_NO_ACCESS;

	device_md_io_write(port, size, data);
	return KERN_SUCCESS;
}

/*
 * Which PCI claim of ANOTHER task has an I/O region overlapping
 * [port, port + count)?  Returns its index, or DEVICE_MAX_CLAIMS for none.
 * Called with device_table_lock held, which every writer of device_claim[]
 * holds too, so the answer cannot change before the caller acts on it.
 */
static unsigned int
io_range_in_other_bar(unsigned int port, unsigned int count, task_t me)
{
	unsigned int	i, b;

	for (i = 0; i < device_nclaims; i++) {
		if (device_claim[i].task == TASK_NULL
		    || device_claim[i].task == me
		    || device_claim[i].bdf == DEVICE_BDF_BUS)
			continue;
		for (b = 0; b < device_claim[i].nregions; b++) {
			uint64_t base = device_claim[i].region[b].base;
			uint64_t size = device_claim[i].region[b].size;

			if (!device_claim[i].region[b].is_io)
				continue;
			if ((uint64_t)port + count <= base
			    || (uint64_t)port >= base + size)
				continue;
			return i;
		}
	}
	return DEVICE_MAX_CLAIMS;
}

/*
 * The claim of a range, once the range is one that a task may have: recorded,
 * and the kernel's own user of it told.  With io_hand_lock held (#1213).  Told
 * KERN_RESOURCE_SHORTAGE, `*resting' says whether a slot is on its way back.
 */
static kern_return_t
io_port_claim_in_turn(
	unsigned int		port,
	unsigned int		count,
	unsigned int		*console_released,
	unsigned int		*klog_from,
	boolean_t		*resting)
{
	task_t		me = current_task();
	unsigned int	i, other, free_slot = IO_CLAIM_MAX;

	mutex_lock(&device_table_lock);
	/*
	 * 🔴 AND AGAINST THE I/O REGIONS OF THE PCI CLAIMS (#577).  This asked
	 * io_claim[] only, while check_io_port() asks device_claim[] FIRST --
	 * so a range inside another task's I/O BAR was granted here and then
	 * refused, port by port, to the task it had been granted to: a claim
	 * that succeeds and never delivers.  A range inside a BAR of our own is
	 * not an overlap; check_io_port() gives those ports to us either way.
	 *
	 * ⚠️ Asked FIRST, before the legacy table: a re-attach of an identical
	 * legacy claim is answered from that table without reaching anything
	 * after it, and a window claimed since the first attach would be
	 * granted again over the top.
	 */
	other = io_range_in_other_bar(port, count, me);
	if (other != DEVICE_MAX_CLAIMS) {
		natural_t	bdf = device_claim[other].bdf;
		task_t		holder = device_claim[other].task;

		mutex_unlock(&device_table_lock);
		printf("device_io_port_claim: 0x%x..0x%x REFUSED to task %p — "
		       "it overlaps an I/O window of %02x:%02x.%u, which task "
		       "%p holds (#577)\n", port, port + count - 1, (void *)me,
		       (unsigned)(bdf >> 8), (unsigned)((bdf >> 3) & 0x1F),
		       (unsigned)(bdf & 7), (void *)holder);
		return KERN_NO_ACCESS;
	}

	for (i = 0; i < IO_CLAIM_MAX; i++) {
		if (io_claim[i].task == TASK_NULL) {
			if (io_claim[i].retiring)
				*resting = TRUE;
			else if (free_slot == IO_CLAIM_MAX)
				free_slot = i;
			continue;
		}
		/* Overlapping somebody else's claim is a refusal, and
		 * overlapping our own is idempotent rather than a second
		 * entry: a driver that re-attaches must not consume slots. */
		if (port + count <= io_claim[i].base
		    || port >= io_claim[i].base + io_claim[i].count)
			continue;
		if (io_claim[i].task != me) {
			mutex_unlock(&device_table_lock);
			return KERN_NO_ACCESS;
		}
		if (io_claim[i].base == port && io_claim[i].count == count) {
			mutex_unlock(&device_table_lock);
			/* The hook is idempotent, and the answer has to be
			 * given again: a re-attach asks the same question. */
			*console_released = device_md_io_claimed(port, count, klog_from);
			return KERN_SUCCESS;
		}
		mutex_unlock(&device_table_lock);
		return KERN_INVALID_ARGUMENT;
	}

	if (free_slot == IO_CLAIM_MAX) {
		mutex_unlock(&device_table_lock);
		return KERN_RESOURCE_SHORTAGE;
	}
	if (task_has_ended(me)) {			/* #1210 */
		mutex_unlock(&device_table_lock);
		return KERN_TERMINATED;
	}

	/* The range, then the barrier, then the owner every lookup tests. */
	io_claim[free_slot].base  = port;
	io_claim[free_slot].count = count;
	publish_barrier();
	io_claim[free_slot].task  = me;
	mutex_unlock(&device_table_lock);

	/*
	 * ⚠️ No line per claim.  There was one, and #538's race test -- two
	 * tasks claiming and releasing a range four hundred times -- turned it
	 * into eight hundred kernel lines through the forwarder, which under
	 * TCG was the whole of a fifteen-minute budget.  A claim is the
	 * driver's event to report (uart.so says "COM1 attached"), and the one
	 * the kernel cares about -- the console stepping back -- is said by
	 * the console itself.
	 */

	/* After the record and before the reply: see device_machdep.h. */
	*console_released = device_md_io_claimed(port, count, klog_from);
	return KERN_SUCCESS;
}

/*
 * Claim a range of legacy I/O ports, and give it back (#497).
 *
 * See the comment beside these routines in device_master.defs for the hole
 * they close and the one they deliberately leave open.
 */
kern_return_t
ds_master_device_io_port_claim(
	ipc_port_t		master_port,
	unsigned int		port,
	unsigned int		count,
	unsigned int		*console_released,
	unsigned int		*klog_from)
{
	task_t		me = current_task();
	kern_return_t	kr;

	*console_released = 0;
	*klog_from = 0;

	kr = check_master_port(master_port);
	if (kr != KERN_SUCCESS)
		return kr;

	/*
	 * ⚠️ A range that wraps, or an empty one, is refused rather than
	 * clamped.  `base + count' is the comparison every check below makes,
	 * and a caller that could make it wrap would own every port by owning
	 * none.
	 */
	if (count == 0 || port + count < port || port + count > 0x10000u)
		return KERN_INVALID_ARGUMENT;

	/*
	 * #508: a range the kernel keeps is refused before anything is
	 * recorded.  Asked outside the lock because the answer is the
	 * machine's, not the table's.
	 */
	{
		const char *owner = device_md_io_reserved(port, count);

		if (owner != 0) {
			printf("device_io_port_claim: 0x%x..0x%x REFUSED to task "
			       "%p — it covers %s (#508, #597)\n", port,
			       port + count - 1, (void *)me, owner);
			return KERN_NO_ACCESS;
		}
	}

	/*
	 * #1105: with no slot free and one at rest, asked again a tick later,
	 * from the beginning -- the range may be another's by then -- and with
	 * nothing held meanwhile.  Four slots are few: three claims given back
	 * one after another had the table at rest, and the next to ask was
	 * told that it was full.
	 */
	for (;;) {
		boolean_t	resting = FALSE;

		mutex_lock(&io_hand_lock);		/* #1213 */
		kr = io_port_claim_in_turn(port, count, console_released,
					   klog_from, &resting);
		mutex_unlock(&io_hand_lock);
		if (kr != KERN_RESOURCE_SHORTAGE || !resting)
			return kr;
		tick_pause();
	}
}

kern_return_t
ds_master_device_io_port_unclaim(
	ipc_port_t		master_port,
	unsigned int		port)
{
	task_t		me = current_task();
	kern_return_t	kr;
	unsigned int	i, count;

	kr = check_master_port(master_port);
	if (kr != KERN_SUCCESS)
		return kr;

	mutex_lock(&io_hand_lock);			/* #1213 */
	mutex_lock(&device_table_lock);
	for (i = 0; i < IO_CLAIM_MAX; i++) {
		if (io_claim[i].task != me || io_claim[i].base != port)
			continue;

		count = io_claim[i].count;
		io_claim[i].task  = TASK_NULL;	/* unlinked first */
		publish_barrier();
		io_claim[i].retiring = 1;
		mutex_unlock(&device_table_lock);
		device_md_io_unclaimed(port, count);
		mutex_unlock(&io_hand_lock);
		urmach_call_rcu(&io_claim[i].rcu, io_slot_retired);
		return KERN_SUCCESS;
	}
	mutex_unlock(&device_table_lock);
	mutex_unlock(&io_hand_lock);

	/*
	 * ⚠️ Not found is KERN_INVALID_ARGUMENT and not success.  A driver
	 * that gave back a range it never held is a driver whose bookkeeping
	 * disagrees with the kernel's, and answering yes would hide that --
	 * the shape of a guard that can never fire.
	 */
	return KERN_INVALID_ARGUMENT;
}

/*
 * #382: console-break entry into DDB from a userspace console driver.
 *
 * The serial (uart.so) and keyboard (ps2.so) drivers own their devices'
 * RX paths, so the kernel-side break checks (com.c check_debugger,
 * ddb_kbd) never see the break key once char_server is up.  The driver
 * calls this when it spots Ctrl+D; we enter DDB right here, in the
 * driver's RPC context, and return when the operator continues — the
 * calling server thread simply blocks for the debug session.
 *
 * Gated by the debugger's own boot flag: when not armed we return
 * KERN_FAILURE and the driver delivers the byte as ordinary input instead.
 * Which flag that is belongs to the machine -- `-K' on i386, `-r' on x86-64,
 * two debuggers with two ways of being asked for.
 *
 * ⚠️ #457: the arming flag, the pre-park and the entry are ONE machine-
 * dependent operation, not a predicate this file acts on.  What has to happen
 * around the entry differs between the machines -- see
 * <device/device_machdep.h> -- and it used to be here as three externs
 * declared beside the code, which is why enumerating this file's includes did
 * not find it and the link did.
 */
kern_return_t
ds_master_device_ddb_break(
	ipc_port_t		master_port)
{
	kern_return_t kr;

	kr = check_master_port(master_port);
	if (kr != KERN_SUCCESS)
		return kr;

	if (!device_md_debugger_break())
		return KERN_FAILURE;

	printf("ddb: console break (Ctrl+D) session ended, resuming\n");
	return KERN_SUCCESS;
}

/*
 * ── Was it the IOMMU? (#432 stage 3d) ────────────────────────────────
 *
 * 🔑 A DRIVER'S FAILED TRANSFER HAS TWO ORDINARY EXPLANATIONS and the device
 * reports neither.  Either the hardware stopped answering, or the driver
 * programmed an address it was never granted -- and once #432 is doing its
 * job, the second one produces exactly the symptoms of the first: no
 * completion, no error bit, a command that simply never finishes.  The
 * difference is written down in the engine's fault records, inside the kernel,
 * where no driver can see it.
 *
 * 🔴 AND `confined' IS A SEPARATE FACT, not one that can be read off the
 * count.  Zero refusals is the answer on a machine with no remapping hardware
 * AND on a device that is behaving, and a self-test written to demonstrate the
 * isolation must tell those apart -- otherwise "the DMA was allowed" reads as
 * a pass on exactly the machine where it is the failure.
 */
kern_return_t
ds_master_device_dma_faults(
	ipc_port_t		master_port,
	natural_t		bdf,
	natural_t		*confined,
	natural_t		*count,
	vm_address_t		*address,
	natural_t		*lost,
	natural_t		*undrained)
{
	struct device_md_faults a;
	kern_return_t kr;

	kr = check_driver_port(master_port);
	if (kr != KERN_SUCCESS)
		return kr;

	/* #964: on the driver's port, the faults of the caller's own device. */
	if (port_is_driver(master_port) && check_claim(bdf) != KERN_SUCCESS)
		return KERN_NO_ACCESS;
	/*
	 * #599: a bdf that is not a device is refused.  It was answered
	 * "confined 0, count 0" -- a question about nothing, answered as data.
	 */
	if (!device_md_dma_faults(bdf, &a))
		return KERN_INVALID_ARGUMENT;

	*confined = (natural_t)device_md_dma_reach(bdf);	/* #610 */
	*count = (natural_t)a.count;
	*address = (vm_address_t)a.last;
	*lost = (natural_t)a.lost;
	*undrained = (natural_t)a.undrained;
	return KERN_SUCCESS;
}

/*
 * ── A device that must be programmed with physical addresses (#432) ──
 *
 * 🔴 NOT AN OPT-OUT OF ISOLATION, and the distinction is the whole of why this
 * exists rather than a flag that says "leave me alone".  Its domain contains
 * what it has been granted and nothing else, and every other address in the
 * machine faults for it -- where its DMA goes through the IOMMU.  What it gives
 * up is stage 3e -- not knowing where its memory is.
 *
 * 🔴 #1216: AND WHERE IT DOES NOT GO THROUGH THE IOMMU, NOTHING IS KEPT FROM IT.
 * QEMU's virtio devices do not, unless told to (#599), and this cannot see which
 * a device is.  So one that asks for this is treated as both: it has the domain,
 * and it is stopped with its claim and waited for as one that nothing confines.
 *
 * 🔑 AND IT IS A CONSTRAINT AND NOT A PREFERENCE.  A legacy virtio device is
 * SPECIFIED to take physical addresses: there is no VIRTIO_F_ACCESS_PLATFORM
 * to negotiate on the legacy interface, so there is no exchange in which it
 * could be told an address means something else.  Handed an IOVA it programs
 * it as a physical address, the transfer lands on unmapped memory, and the
 * only symptom is a request that never completes.  This tree's virtio driver
 * is that interface; the fix is virtio 1.0, and that is a driver rewrite.
 *
 * ⚠️ A driver could ask for this in order to learn its own physical addresses.
 * So the kernel SAYS SO, once a claim, on the console: a weakening that is
 * announced is one somebody can notice.  And it is let to a driver that the
 * policy trusts with a device which nothing confines, and to no other (#1216).
 */
kern_return_t
ds_master_device_dma_identity(
	ipc_port_t		master_port,
	natural_t		bdf)
{
	kern_return_t kr;
	int already;

	kr = check_driver_port(master_port);
	if (kr != KERN_SUCCESS)
		return kr;

	if (bdf == DEVICE_DMA_NO_BDF)
		return KERN_INVALID_ARGUMENT;

	kr = check_claim_op(bdf, (unsigned int)CAP_OP_PCI_DMA_MAP,
			    "device_dma_identity");
	if (kr != KERN_SUCCESS)
		return kr;

	/*
	 * ⚠️ Success on a machine that polices nothing, and it means what it
	 * says: physical addresses are what such a machine hands out anyway,
	 * so the caller has been given exactly what it asked for.  Failing
	 * here would make every driver carry a branch for the ordinary case.
	 * And for a device that nothing polices on one that does (#619).
	 */
	if (!device_policed(bdf))
		return KERN_SUCCESS;

	/*
	 * 🔴 #1216: AND IT MAY BE ONE THAT NOTHING CONFINES, which is given to
	 * whom the policy trusts with the machine (#619) and to nobody else.
	 *
	 * #610: the claim again, in the hold that opens the domain.
	 */
	mutex_lock(&device_table_lock);
	already = device_md_dma_is_identity(bdf);
	if (!claim_still_carries(bdf, (unsigned int)CAP_OP_PCI_DMA_MAP))
		kr = KERN_NO_ACCESS;
	else if (!claim_still_carries(bdf, CLAIM_TRUSTED))
		kr = KERN_PROTECTION_FAILURE;
	else if (!device_md_dma_identity(bdf))
		kr = KERN_FAILURE;
	mutex_unlock(&device_table_lock);
	if (kr == KERN_PROTECTION_FAILURE) {
		printf("device_dma_identity: %02x:%02x.%u REFUSED to task 0x%lx — "
		       "a device that takes physical addresses may be one that "
		       "nothing confines, and this one's capability does not "
		       "trust it with that (#1216)\n",
		       (unsigned)(bdf >> 8), (unsigned)((bdf >> 3) & 0x1F),
		       (unsigned)(bdf & 7), (unsigned long)current_task());
		return KERN_NO_ACCESS;
	}
	if (kr != KERN_SUCCESS || already)
		return kr;

	/*
	 * #599: the domain confines the device only if its DMA goes through
	 * the IOMMU, and this cannot tell.  QEMU sends a virtio device's DMA
	 * straight to memory unless it is told iommu_platform=on, which a
	 * legacy one cannot be (#591): without it virtio_bus_device_plugged
	 * leaves dma_as at address_space_memory.  Measured: under --iommu amd
	 * a page never granted to virtio_blk0a received the superblock.  This
	 * said "still confined".  #1216: and so its claim's end stops it
	 * (device_unpoliced()).
	 */
	printf("iommu: %02x:%02x.%u asked to be programmed with PHYSICAL "
	       "addresses — its domain holds what it is granted, which "
	       "confines it only if its DMA goes through the IOMMU: QEMU's "
	       "legacy virtio does not (#591)\n",
	       (unsigned)(bdf >> 8), (unsigned)((bdf >> 3) & 0x1F),
	       (unsigned)(bdf & 7));

	return KERN_SUCCESS;
}

/*
 * ── How far a device's DMA reaches (#417) ─────────────────────────────
 *
 * Its DMA mask, as a driver tells Linux with dma_set_mask(): the highest
 * address it can use.  Recorded in the claim, and read by every path that
 * gives this device an address -- its own buffers, contiguous and
 * scatter-gather, and the pages other servers lend it -- so that the address
 * is placed within it, rather than each path asking its caller, who for a
 * lent page does not know the device at all.
 *
 * ⚠️ What was placed before keeps its address: a buffer the device holds is
 * not moved under it.  Said once per change, as a device's first domain is:
 * a device that reaches less than the machine has is a fact about it the boot
 * log should carry.
 */
kern_return_t
ds_master_device_dma_reach(
	ipc_port_t		master_port,
	natural_t		bdf,
	vm_address_t		reach)
{
	vm_address_t	was = ~(vm_address_t)0;
	kern_return_t	kr;
	unsigned	i;

	kr = check_driver_port(master_port);
	if (kr != KERN_SUCCESS)
		return kr;

	if (bdf == DEVICE_DMA_NO_BDF)
		return KERN_INVALID_ARGUMENT;

	kr = check_claim_op(bdf, (unsigned int)CAP_OP_PCI_DMA_MAP,
			    "device_dma_reach");
	if (kr != KERN_SUCCESS)
		return kr;

	/*
	 * Under the lock, and on the entry still this task's: the claim may
	 * have been released since it was checked.
	 */
	mutex_lock(&device_table_lock);
	kr = KERN_NO_ACCESS;
	for (i = 0; i < device_nclaims; i++)
		if (device_claim[i].bdf == bdf) {
			if (device_claim[i].task == current_task()) {
				was = device_claim[i].dma_reach;
				device_claim[i].dma_reach = reach;
				kr = KERN_SUCCESS;
			}
			break;
		}
	mutex_unlock(&device_table_lock);

	if (kr == KERN_SUCCESS && was != reach)
		printf("device: %02x:%02x.%u's DMA reaches 0x%lx, and every "
		       "address it is given from now on lies below (#417)\n",
		       (unsigned)(bdf >> 8), (unsigned)((bdf >> 3) & 0x1F),
		       (unsigned)(bdf & 7), (unsigned long)reach);
	return kr;
}

/*
 * How big the region table is, and how much of it is taken (#530).
 *
 * 🔴 A TEST WAS COMPARING ITS OWN SHARE WITH THE TOTAL.  dma_reclaim_test
 * filled the table after a holder died and treated what it got as the whole
 * table; the table is shared, so another task holding three regions made it
 * report thirteen of sixteen and call the reclaim short.  The kernel had given
 * back all sixteen and said so, one printed line per region, and nothing
 * compared the two.
 *
 * 🔑 What a caller needs to know is not how many it got but how many there
 * were to get.  `in_use' read before a fill turns a short count from a mystery
 * into arithmetic.
 *
 * ⚠️ A count of a moment and not a reservation -- see the note in
 * <device/device_master.defs>.  It is also why this takes no lock: every
 * answer it could give is already stale when the caller reads it, so a lock
 * would buy a consistency the interface does not promise.  The slots are
 * whole words written by one processor at a time, so the count cannot be
 * torn, only out of date.
 */
kern_return_t
ds_master_device_dma_table(
	ipc_port_t		master_port,
	natural_t		*total,
	natural_t		*in_use,
	natural_t		*reclaimed,
	natural_t		*freed)
{
	kern_return_t	kr;
	unsigned int	i, used = 0;

	kr = check_master_port(master_port);
	if (kr != KERN_SUCCESS)
		return kr;

	urmach_rcu_read_lock();
	for (i = 0; i < DEVICE_MAX_DMA_REGIONS; i++)
		if (dma_region[i].kva != 0 || dma_region[i].going_id != 0)
			used++;
	urmach_rcu_read_unlock();

	*total = (natural_t) DEVICE_MAX_DMA_REGIONS;
	*in_use = (natural_t) used;
	*reclaimed = (natural_t) dma_regions_reclaimed;
	*freed = (natural_t) dma_regions_freed;
	return KERN_SUCCESS;
}

/*
 * How much of the region table is in the caller's share, and how much of it may
 * be (#610): what dma_share_locked() counts, said to the task it counts for.
 *
 * A share that is not kept could be told by who was refused, until a table with
 * nothing free but slots at rest was made to be waited for (#1105).  Now it
 * only makes the others wait, and the count is what there is to ask.
 */
kern_return_t
ds_master_device_dma_share(
	ipc_port_t		master_port,
	natural_t		*most,
	natural_t		*held,
	natural_t		*resting)
{
	kern_return_t	kr;
	unsigned int	in_hand, at_rest;

	kr = check_driver_port(master_port);
	if (kr != KERN_SUCCESS)
		return kr;

	mutex_lock(&device_table_lock);
	dma_share_count_locked(current_task(), &in_hand, &at_rest);
	mutex_unlock(&device_table_lock);

	*most = (natural_t) DEVICE_MAX_REGIONS_PER_TASK;
	*held = (natural_t) in_hand;
	*resting = (natural_t) at_rest;
	return KERN_SUCCESS;
}

/*
 * Does the task that receives on `driver' hold the claim on `bdf' (#533)?
 *
 * 🔴 THE QUESTION device_dma_owned() COULD NOT ANSWER, AND WAS BEING ASKED.
 * That one compares against the CALLER, so for a caller that never claims
 * anything -- the HAL -- it degrades into "does anybody hold it".  The HAL
 * used that to decide whether to believe a driver reporting BOUND, and "a
 * driver holds it" is not "THIS driver holds it": while dma_reclaim_test held
 * the host bridge, the block server's report about that same device was
 * accepted and the registry recorded the wrong driver.
 *
 * 🔑 A PORT IS AN IDENTITY THAT CANNOT BE FORGED.  Only the driver's own task
 * receives on the port it registered with, so this resolves that port to its
 * receiving space and compares it with the space of the task that made the
 * claim.  The security token would not have done: every task inherited
 * DEFAULT_USER_SECURITY_TOKEN, so it told nobody apart -- and since #747, when
 * each task got its own, it names who SENT a message, where the question here
 * is who receives on a port.
 *
 * ⚠️ `held' is 0 both for "no claim" and for "somebody else's claim", because
 * neither is permission to record a driver and the caller asking this does not
 * need them apart.  A caller that does should ask for that instead of reading
 * it out of this one -- which is the mistake this call exists to end.
 */
kern_return_t
ds_master_device_claim_holder(
	ipc_port_t		master_port,
	natural_t		bdf,
	ipc_port_t		driver,
	natural_t		*held)
{
	kern_return_t	kr;
	ipc_space_t	space = IS_NULL;
	unsigned	i;

	kr = check_master_port(master_port);
	if (kr != KERN_SUCCESS)
		return kr;

	*held = 0;

	if (!IP_VALID(driver))
		return KERN_INVALID_ARGUMENT;

	/*
	 * ⚠️ Under the port lock, and only while it is active: a port in
	 * transit or in limbo has no receiver, and reading the union then
	 * would answer with a destination port as if it were a space.
	 */
	ip_lock(driver);
	if (ip_active(driver))
		space = driver->ip_receiver;
	ip_unlock(driver);

	if (space == IS_NULL)
		return KERN_SUCCESS;

	/*
	 * Under the mutex and not in a read section, because this is the one
	 * lookup that DEREFERENCES the holder (its ipc space), and a task
	 * pointer in a retired entry is compared by every other reader and
	 * followed by none.  A rare RPC; the lock costs it nothing.
	 */
	mutex_lock(&device_table_lock);
	for (i = 0; i < device_nclaims; i++)
		if (device_claim[i].bdf == bdf) {
			*held = (device_claim[i].task != TASK_NULL
				 && device_claim[i].task->itk_space == space)
				? 1u : 0u;
			break;
		}
	mutex_unlock(&device_table_lock);

	return KERN_SUCCESS;
}

kern_return_t
ds_master_device_dma_owned(
	ipc_port_t		master_port,
	natural_t		bdf,
	natural_t		*by_other)
{
	kern_return_t kr;

	kr = check_master_port(master_port);
	if (kr != KERN_SUCCESS)
		return kr;

	*by_other = (natural_t)device_claimed_by_other(bdf);
	return KERN_SUCCESS;
}

/*
 * ── What one per-page ask costs, and where it goes (#537) ────────────
 *
 * The block server asks for every page of a physical transfer and counts each
 * ask whole, from its side: about 15 000 cycles a page at ~3.9 GHz, 47 000
 * under a 1.4 GHz cap.  This splits the part spent here -- the claim, the
 * capability's MAC, the region and the page in it, and the rest -- so the
 * step that pays can be chosen; the RPC is what the block server's number has
 * beyond the sum of these.
 *
 * Each processor adds into its own slot with preemption off, so the hot path
 * takes no lock and no two asks share a counter.  A slot carries a sequence
 * word, odd while its owner writes: on i386 a 64-bit counter is read in two
 * halves, and whoever sums the slots must not take one half from before an add
 * and one from after it.  A refused ask returns before it is counted.
 *
 * 🔴 AND NOTHING IS SAID FROM HERE.  The first version printed the total at
 * powers of two, from inside the ask that crossed one -- and the block server,
 * which times every ask from outside, counted the line as that ask's: 2.6 ms,
 * enough to move its per-page average from 15 400 cycles to 19 700 after the
 * first line.  The sums are read instead (device_dma_ask_cost) by the block
 * server, when it says its own count, outside the window it times.
 */
static struct dma_ask_cost {
	volatile uint32_t	seq;	/* odd while the owner writes */
	uint64_t		asks;
	uint64_t		claim;	/* the master port, the arguments, the claim */
	uint64_t		mac;	/* the token copied and verified */
	uint64_t		find;	/* the region by id, the page in it */
	uint64_t		rest;	/* the direction; with an IOMMU, the user list */
	uint64_t		grants;	/* asks that granted, counted apart... */
	uint64_t		grant_cyc;	/* ...whole, in none of the four */
} __attribute__((aligned(64))) dma_ask_cost[NCPUS];

/* One slot, whole: read again while its owner is between the two seq writes. */
static void
dma_ask_read(const struct dma_ask_cost *c, struct dma_ask_cost *into)
{
	uint32_t before;

	do {
		before = c->seq;
		publish_barrier();
		into->asks = c->asks;
		into->claim = c->claim;
		into->mac = c->mac;
		into->find = c->find;
		into->rest = c->rest;
		into->grants = c->grants;
		into->grant_cyc = c->grant_cyc;
		publish_barrier();
	} while ((before & 1) != 0 || c->seq != before);
}

/*
 * An answered ask of `pages' pages -- one, or a batch's (#537 step 2), whose
 * claim, MAC and region are paid once and so count as many pages' worth:
 * t0 at entry, t1 past the claim, t2 past the MAC, t3 past the region and the
 * pages; the rest ends now.  One that granted is counted
 * apart and whole: mapping a whole region costs as much as a thousand asks,
 * once, and in the averages since boot it hid what every other ask costs.
 */
static void
dma_ask_account(uint64_t t0, uint64_t t1, uint64_t t2, uint64_t t3,
		int granted, unsigned int pages)
{
	uint64_t t4 = urmach_tsc();
	struct dma_ask_cost *c;

	disable_preemption();
	c = &dma_ask_cost[cpu_number()];
	c->seq++;
	publish_barrier();
	if (granted) {
		c->grants++;
		c->grant_cyc += t4 - t0;
	} else {
		c->asks += pages;	/* a batched ask answers several */
		c->claim += t1 - t0;
		c->mac += t2 - t1;
		c->find += t3 - t2;
		c->rest += t4 - t3;
	}
	publish_barrier();
	c->seq++;
	enable_preemption();
}

kern_return_t
ds_master_device_dma_ask_cost(
	ipc_port_t	master_port,
	cap_u64_t	*asks,
	cap_u64_t	*claim,
	cap_u64_t	*mac,
	cap_u64_t	*find,
	cap_u64_t	*rest,
	cap_u64_t	*grants,
	cap_u64_t	*grant_cycles)
{
	struct dma_ask_cost one;
	kern_return_t kr;
	int i;

	kr = check_master_port(master_port);
	if (kr != KERN_SUCCESS)
		return kr;

	*asks = *claim = *mac = *find = *rest = *grants = *grant_cycles = 0;
	for (i = 0; i < NCPUS; i++) {
		dma_ask_read(&dma_ask_cost[i], &one);
		*asks += one.asks;
		*claim += one.claim;
		*mac += one.mac;
		*find += one.find;
		*rest += one.rest;
		*grants += one.grants;
		*grant_cycles += one.grant_cyc;
	}
	return KERN_SUCCESS;
}

/*
 * ── One page of somebody else's buffer, for one direction (#599) ─────
 *
 * See the note on device_dma_map_foreign_op in <device/device_master.defs>.
 * What changed from device_dma_map_foreign, which this replaces:
 *
 *  - the direction is the transfer's.  The old call checked no direction
 *    per request, so a capability that let the device only read a buffer
 *    was answered for a transfer that writes it, the engine refused the
 *    write, the controller reported success, and the client got junk;
 *  - the region is the one the capability names, found by its id, and the
 *    page must be in it -- not the region the page happens to be in,
 *    checked against every capability the caller holds in turn, which
 *    printed one "showed no capability" line per wrong one;
 *  - one MAC per call, not two: once the token verifies, its ops are the
 *    issuer's, and the direction is read from them;
 *  - refusals are silent: the caller says them, once, in its own words.
 */
/*
 * The device's grant on region `r' for this capability, with device_table_lock
 * held and `r' checked to be the region found: the grant already recorded
 * for the device -- its directions in *u_reads and *u_writes -- or, if there is
 * none, one made now for the directions the capability allows (#599, #537).
 *
 * #599: a capability revoked after the caller's check and before this lock is
 * refused here.  device_master_cap_revoked takes grants down under this same
 * lock, so a grant is either recorded before it walks the table -- and taken
 * down by it -- or refused now; none can rest on a revoked capability.
 *
 * 🔑 THE WHOLE REGION AT ONCE, at consecutive addresses (or each page at its
 * own, in an identity domain): a caller that asks page by page pays for the
 * mapping once, and one that keeps the region's translation (#537 step 3)
 * keeps what this made.
 */
static kern_return_t
dma_grant_locked(struct dma_region *r, natural_t bdf,
		 const struct uros_cap *cap, int reads, int writes,
		 unsigned long *base, int *identity, int *granted,
		 int *u_reads, int *u_writes)
{
	unsigned int u;
	kern_return_t kr;
	int made;

	for (u = 0; u < r->nusers; u++)
		if (r->user[u].bdf == bdf)
			break;
	if (u < r->nusers && !r->user[u].reads && !r->user[u].writes
	    && !r->user[u].identity)
		return KERN_FAILURE;	/* #610: a failed grant, standing */
	/* #1216: one with neither, at its own addresses, was taken back with
	 * its capability and is there for the free alone: made anew. */
	if (u < r->nusers && (r->user[u].reads || r->user[u].writes)) {
		*base = (unsigned long)r->user[u].dma;
		*identity = r->user[u].identity;
		*u_reads = r->user[u].reads;
		*u_writes = r->user[u].writes;
		return KERN_SUCCESS;
	}
	/*
	 * #610: the whole check and not the revoked mark alone.  A deadline's
	 * revocation leaves no mark (#974) -- the deadline refuses the token
	 * by itself -- so a grant could rest on a token that ended between the
	 * caller's check and here, with its revocation already gone by.
	 */
	kr = cap_check_in_kernel(cap, RESOURCE_DMA_BUFFER, 0, cap->resource_id);
	if (kr != KERN_SUCCESS)
		return kr;
	if (u == DEVICE_MAX_REGION_USERS)
		return KERN_RESOURCE_SHORTAGE;
	made = device_md_dma_grant_pages(bdf, (const unsigned long *)r->pa,
					 r->npages, reads, writes,
					 (unsigned long)claim_dma_reach_locked(bdf),
					 base, identity);
	if (made == DEVICE_MD_DMA_NOT_GRANTED)
		return KERN_FAILURE;
	if (made == DEVICE_MD_DMA_STILL_MAPPED) {
		/*
		 * 🔴 #610: refused, and the device may reach the buffer all the
		 * same: what the grant had mapped could not be taken back.  So
		 * the device is written down as having it, in neither
		 * direction, and what ends a grant ends this one -- the
		 * capability's revocation, the device leaving its domain, the
		 * buffer's free, which keeps the pages if it fails too.
		 */
		*base = 0;
		*identity = 0;
		reads = writes = 0;
	}
	r->user[u].bdf = bdf;
	r->user[u].dma = (vm_offset_t)*base;
	r->user[u].identity = (unsigned char)*identity;
	r->user[u].reads = (unsigned char)reads;
	r->user[u].writes = (unsigned char)writes;
	r->user[u].cap_id = cap->cap_id;
	publish_barrier();
	if (u == r->nusers)
		r->nusers++;
	if (made != DEVICE_MD_DMA_GRANTED)
		return KERN_FAILURE;
	*granted = 1;
	*u_reads = reads;
	*u_writes = writes;
	return KERN_SUCCESS;
}

#define	DMA_MAP_PAGES_MAX	32	/* dma_page_list_t's bound */

/*
 * #1196: the device of `bdf' is given an address in `r', the region `rid', and
 * no engine polices it: it is written down with the region, so that the free
 * asks its driver.  Asked for every request, so a look tells a device that is
 * written down already, and the lock is taken the first time.
 *
 * ⚠️ The look reads the list and then the id: a free that began before it had
 * finished has zeroed the id, and is refused below.  One that begins after it
 * finds the device in the list, and its driver, who counted the transfer before
 * it asked, does not answer until the transfer is over.
 */
static kern_return_t
dma_lent_note(struct dma_region *r, uint64_t rid, natural_t bdf,
	      uint64_t cap_id)
{
	kern_return_t	kr = KERN_SUCCESS;
	unsigned int	u, n;
	int		known = 0;

	urmach_rcu_read_lock();
	n = r->nusers;
	for (u = 0; u < n && u < DEVICE_MAX_REGION_USERS; u++)
		if (r->user[u].bdf == bdf)
			known = 1;
	publish_barrier();
	known = known && r->id == rid;
	urmach_rcu_read_unlock();
	if (known)
		return KERN_SUCCESS;

	mutex_lock(&device_table_lock);
	for (u = 0; u < r->nusers; u++)
		if (r->user[u].bdf == bdf)
			break;
	if (r->kva == 0 || r->id != rid)
		kr = KERN_INVALID_ADDRESS;
	else if (!claim_still_carries(bdf, (unsigned int)CAP_OP_PCI_DMA_MAP))
		kr = KERN_NO_ACCESS;
	else if (u == DEVICE_MAX_REGION_USERS)
		kr = KERN_RESOURCE_SHORTAGE;
	else if (u == r->nusers) {
		r->user[u].bdf = bdf;
		r->user[u].dma = 0;		/* each page at its own */
		r->user[u].identity = 1;
		r->user[u].reads = 0;		/* and nothing mapped */
		r->user[u].writes = 0;
		r->user[u].cap_id = cap_id;
		publish_barrier();
		r->nusers++;
	}
	mutex_unlock(&device_table_lock);
	return kr;
}

static kern_return_t
dma_map_foreign_pages(
	ipc_port_t		master_port,
	natural_t		bdf,
	const vm_address_t	*paddr,
	unsigned int		n,
	natural_t		op,
	cap_token_t		token,
	mach_msg_type_number_t	tokenCnt,
	vm_address_t		*dma_addr)
{
	kern_return_t		kr;
	struct dma_region	*r = 0;
	struct uros_cap		cap;
	unsigned int		i, k, page[DMA_MAP_PAGES_MAX];
	int			missing = 0, u_reads = 0, u_writes = 0;
	unsigned long		base = 0;
	uint64_t		rid;
	int			reads, writes, identity = 0, granted = 0;
	unsigned int		npages = 0;
	uint64_t		t0 = urmach_tsc(), t1, t2, t3;	/* #537 */

	kr = check_master_port(master_port);
	if (kr != KERN_SUCCESS)
		return kr;
	if (bdf == DEVICE_DMA_NO_BDF)
		return KERN_INVALID_ARGUMENT;
	if (op != CAP_OP_DMA_DEVICE_READ && op != CAP_OP_DMA_DEVICE_WRITE)
		return KERN_INVALID_ARGUMENT;
	if (tokenCnt != sizeof(struct uros_cap))
		return KERN_INVALID_ARGUMENT;
	if (n == 0 || n > DMA_MAP_PAGES_MAX)
		return KERN_INVALID_ARGUMENT;

	/*
	 * A device has one driver, and only that driver may map for it, with
	 * DMA in its claim (#621).
	 */
	kr = check_claim_op(bdf, (unsigned int)CAP_OP_PCI_DMA_MAP,
			    "device_dma_map_foreign_op");
	if (kr != KERN_SUCCESS)
		return kr;
	t1 = urmach_tsc();

	memcpy(&cap, token, sizeof(cap));

	/* The capability itself: authentic, a DMA buffer's, not revoked. */
	kr = cap_check_in_kernel(&cap, RESOURCE_DMA_BUFFER, 0, cap.resource_id);
	if (kr != KERN_SUCCESS)
		return kr;
	rid = cap.resource_id;
	t2 = urmach_tsc();

	/* The buffer it names, and the page inside it. */
	urmach_rcu_read_lock();
	for (i = 0; i < DEVICE_MAX_DMA_REGIONS; i++)
		if (dma_region[i].kva != 0 && dma_region[i].id == rid) {
			r = &dma_region[i];
			break;
		}
	if (r != 0) {
		npages = r->npages;
		for (k = 0; k < n; k++) {
			page[k] = dma_region_page(r, paddr[k] &
						  ~(vm_address_t)PAGE_MASK);
			if (page[k] == npages)
				missing = 1;
		}
	}
	urmach_rcu_read_unlock();
	t3 = urmach_tsc();
	if (r == 0)
		return KERN_INVALID_ADDRESS;
	if (missing)
		return KERN_NO_ACCESS;

	/* The direction this transfer needs. */
	if ((cap.allowed_ops & (uint64_t)op) == 0)
		return KERN_PROTECTION_FAILURE;
	reads = (cap.allowed_ops & CAP_OP_DMA_DEVICE_READ) != 0;
	writes = (cap.allowed_ops & CAP_OP_DMA_DEVICE_WRITE) != 0;

	/*
	 * ⚠️ Where nothing polices the device, the physical address IS the
	 * answer and no mapping happens -- after every check above, which is
	 * what makes it an answer and not a pass-through.
	 */
	if (!device_policed(bdf)) {
		/*
		 * #417: and within the device's reach, since the frame is
		 * what it is given: a lent page beyond is refused, not cut.
		 */
		vm_address_t reach = claim_dma_reach(bdf);

		for (k = 0; k < n; k++)
			if (!page_within(paddr[k] & ~(vm_address_t)PAGE_MASK,
					 reach))
				return KERN_RESOURCE_SHORTAGE;
		kr = dma_lent_note(r, rid, bdf, cap.cap_id);	/* #1196 */
		if (kr != KERN_SUCCESS)
			return kr;
		for (k = 0; k < n; k++)
			dma_addr[k] = paddr[k];
		dma_ask_account(t0, t1, t2, t3, 0, n);
		return KERN_SUCCESS;
	}

	/*
	 * The user list is searched and grown under the lock (#538), after
	 * checking that the slot still holds the region found above, by
	 * identity, and that the device is still this task's: the region may
	 * have been dropped, and the claim released, in between.
	 *
	 * #610: two answers, since they are two facts.  A claim that ended here
	 * is refused as one that had ended before the call, and not as a buffer
	 * that is gone: the block server forgets a capability on that.
	 */
	mutex_lock(&device_table_lock);
	if (r->kva == 0 || r->id != rid)
		kr = KERN_INVALID_ADDRESS;
	else if (!claim_still_carries(bdf, (unsigned int)CAP_OP_PCI_DMA_MAP))
		kr = KERN_NO_ACCESS;
	else
		kr = dma_grant_locked(r, bdf, &cap, reads, writes, &base,
				      &identity, &granted, &u_reads, &u_writes);
	if (kr == KERN_SUCCESS &&
	    ((op == CAP_OP_DMA_DEVICE_READ && !u_reads) ||
	     (op == CAP_OP_DMA_DEVICE_WRITE && !u_writes)))
		kr = KERN_PROTECTION_FAILURE;
	mutex_unlock(&device_table_lock);
	if (kr != KERN_SUCCESS)
		return kr;

	if (granted)
		printf("device: %02x:%02x.%u may now reach a %u-page buffer it "
		       "did not allocate, at 0x%lx (%s%s) — mapped by the server "
		       "that owns the device, on a capability its owner handed "
		       "over\n",
		       (unsigned)(bdf >> 8), (unsigned)((bdf >> 3) & 0x1F),
		       (unsigned)(bdf & 7), npages, base,
		       reads ? "reads" : "", writes ? (reads ? ", writes" :
						       "writes") : "");

	for (k = 0; k < n; k++) {
		if (identity)
			dma_addr[k] = paddr[k];
		else
			dma_addr[k] = (vm_address_t)(base +
				(unsigned long)page[k] * PAGE_SIZE +
				(paddr[k] & (vm_address_t)PAGE_MASK));
	}
	dma_ask_account(t0, t1, t2, t3, granted, n);
	return KERN_SUCCESS;
}

/*
 * #417: `bytes' of one lent page, carried for a device that does not reach it
 * (device_master.defs).
 *
 * Through a page of the kernel's own, because the caller's memory may fault and
 * the table's lock may not be held across that; and with every question asked
 * under the lock, the capability's too, as dma_grant_locked() asks it.
 */
kern_return_t
ds_master_device_dma_copy_lent(
	ipc_port_t		master_port,
	natural_t		bdf,
	vm_address_t		paddr,
	natural_t		op,
	cap_token_t		token,
	mach_msg_type_number_t	tokenCnt,
	vm_address_t		buffer,
	vm_size_t		bytes)
{
	const vm_offset_t	in = paddr & (vm_address_t)PAGE_MASK;
	struct dma_region	*r = 0;
	struct uros_cap		cap;
	kern_return_t		kr;
	vm_offset_t		tmp;
	unsigned int		i, page;

	kr = check_driver_port(master_port);
	if (kr != KERN_SUCCESS)
		return kr;
	if (bdf == DEVICE_DMA_NO_BDF || tokenCnt != sizeof(struct uros_cap)
	    || (op != CAP_OP_DMA_DEVICE_READ && op != CAP_OP_DMA_DEVICE_WRITE)
	    || bytes > PAGE_SIZE - in)
		return KERN_INVALID_ARGUMENT;
	kr = check_claim_op(bdf, (unsigned int)CAP_OP_PCI_DMA_MAP,
			    "device_dma_copy_lent");
	if (kr != KERN_SUCCESS)
		return kr;
	memcpy(&cap, token, sizeof(cap));

	tmp = (vm_offset_t)kalloc(PAGE_SIZE);
	if (tmp == 0)
		return KERN_RESOURCE_SHORTAGE;
	if (op == CAP_OP_DMA_DEVICE_WRITE && bytes != 0
	    && copyin((const char *)buffer, (char *)tmp, bytes) != 0) {
		kfree(tmp, PAGE_SIZE);
		return KERN_INVALID_ARGUMENT;
	}

	mutex_lock(&device_table_lock);
	kr = cap_check_in_kernel(&cap, RESOURCE_DMA_BUFFER, 0, cap.resource_id);
	if (kr == KERN_SUCCESS
	    && !claim_still_carries(bdf, (unsigned int)CAP_OP_PCI_DMA_MAP))
		kr = KERN_NO_ACCESS;
	if (kr == KERN_SUCCESS) {
		for (i = 0; i < DEVICE_MAX_DMA_REGIONS; i++)
			if (dma_region[i].kva != 0
			    && dma_region[i].id == cap.resource_id) {
				r = &dma_region[i];
				break;
			}
		if (r == 0)
			kr = KERN_INVALID_ADDRESS;
	}
	if (kr == KERN_SUCCESS) {
		page = dma_region_page(r, paddr - in);
		if (page == r->npages)
			kr = KERN_NO_ACCESS;
		else if ((cap.allowed_ops & (uint64_t)op) == 0)
			kr = KERN_PROTECTION_FAILURE;
		else if (op == CAP_OP_DMA_DEVICE_WRITE)
			memcpy((char *)r->kva + page * PAGE_SIZE + in,
			       (const char *)tmp, bytes);
		else
			memcpy((char *)tmp,
			       (const char *)r->kva + page * PAGE_SIZE + in,
			       bytes);
	}
	mutex_unlock(&device_table_lock);

	if (kr == KERN_SUCCESS && op == CAP_OP_DMA_DEVICE_READ && bytes != 0
	    && copyout((const char *)tmp, (char *)buffer, bytes) != 0)
		kr = KERN_INVALID_ARGUMENT;
	kfree(tmp, PAGE_SIZE);
	return kr;
}

kern_return_t
ds_master_device_dma_map_foreign_op(
	ipc_port_t		master_port,
	natural_t		bdf,
	vm_address_t		paddr,
	natural_t		op,
	cap_token_t		token,
	mach_msg_type_number_t	tokenCnt,
	vm_address_t		*dma_addr)
{
	return dma_map_foreign_pages(master_port, bdf, &paddr, 1, op, token,
				     tokenCnt, dma_addr);
}

/*
 * #537 step 2: the pages of one request in one ask -- see the note on
 * device_dma_map_foreign_ops in <device/device_master.defs>.
 */
kern_return_t
ds_master_device_dma_map_foreign_ops(
	ipc_port_t		master_port,
	natural_t		bdf,
	vm_address_t		*paddrs,
	mach_msg_type_number_t	paddrsCnt,
	natural_t		op,
	cap_token_t		token,
	mach_msg_type_number_t	tokenCnt,
	vm_address_t		*dma_addrs,
	mach_msg_type_number_t	*dma_addrsCnt)
{
	kern_return_t kr = dma_map_foreign_pages(master_port, bdf, paddrs,
						 paddrsCnt, op, token,
						 tokenCnt, dma_addrs);

	*dma_addrsCnt = kr == KERN_SUCCESS ? paddrsCnt : 0;
	return kr;
}

/*
 * #537 step 3: see the note on device_dma_map_foreign_region in
 * <device/device_master.defs>.  The checks of one page's ask, the grant of
 * dma_grant_locked(), and the region's pages copied out under the same hold
 * of device_table_lock, so the list is the region the grant is for: a drop
 * takes the lock to unlink it.  The list is filled wired and copied out
 * unwired, as ds_master_device_dma_alloc_sg's.
 */
kern_return_t
ds_master_device_dma_map_foreign_region(
	ipc_port_t		master_port,
	natural_t		bdf,
	cap_token_t		token,
	mach_msg_type_number_t	tokenCnt,
	natural_t		*isolated,
	natural_t		*identity,
	vm_address_t		*base,
	natural_t		*ops,
	vm_address_t		**pages,
	mach_msg_type_number_t	*pagesCnt)
{
	kern_return_t		kr;
	struct dma_region	*r = 0;
	struct uros_cap		cap;
	unsigned int		i, npages = 0;
	unsigned long		b = 0;
	int			reads, writes, id = 0, granted = 0, policed;
	int			u_reads = 0, u_writes = 0;
	vm_offset_t		list = 0;
	vm_size_t		list_bytes, list_size;
	vm_map_copy_t		list_copy;
	uint64_t		rid;

	*isolated = 0;
	*identity = 0;
	*base = 0;
	*ops = 0;
	*pages = 0;
	*pagesCnt = 0;

	kr = check_driver_port(master_port);
	if (kr != KERN_SUCCESS)
		return kr;
	if (bdf == DEVICE_DMA_NO_BDF || tokenCnt != sizeof(struct uros_cap))
		return KERN_INVALID_ARGUMENT;
	kr = check_claim_op(bdf, (unsigned int)CAP_OP_PCI_DMA_MAP,
			    "device_dma_map_foreign_region");
	if (kr != KERN_SUCCESS)
		return kr;
	memcpy(&cap, token, sizeof(cap));
	kr = cap_check_in_kernel(&cap, RESOURCE_DMA_BUFFER, 0, cap.resource_id);
	if (kr != KERN_SUCCESS)
		return kr;
	rid = cap.resource_id;
	reads = (cap.allowed_ops & CAP_OP_DMA_DEVICE_READ) != 0;
	writes = (cap.allowed_ops & CAP_OP_DMA_DEVICE_WRITE) != 0;
	if (!reads && !writes)
		return KERN_PROTECTION_FAILURE;

	urmach_rcu_read_lock();
	for (i = 0; i < DEVICE_MAX_DMA_REGIONS; i++)
		if (dma_region[i].kva != 0 && dma_region[i].id == rid) {
			r = &dma_region[i];
			npages = r->npages;
			break;
		}
	urmach_rcu_read_unlock();
	if (r == 0)
		return KERN_INVALID_ADDRESS;

	/*
	 * #965: where no engine polices the device there is nothing to grant: it is
	 * given each page where the page is, and written down with the buffer, whose
	 * free then waits for the driver (#1196).
	 */
	policed = device_policed(bdf);
	if (!policed) {
		kr = dma_lent_note(r, rid, bdf, cap.cap_id);
		if (kr != KERN_SUCCESS)
			return kr;
		id = 1;
		u_reads = reads;
		u_writes = writes;
	}

	list_bytes = npages * sizeof(vm_address_t);
	list_size = round_page(list_bytes);
	kr = kmem_alloc(ipc_kernel_map, &list, list_size);
	if (kr != KERN_SUCCESS)
		return kr;
	kr = vm_map_wire(ipc_kernel_map, list, list + list_size,
			 VM_PROT_READ | VM_PROT_WRITE, FALSE);
	if (kr != KERN_SUCCESS) {
		kmem_free(ipc_kernel_map, list, list_size);
		return kr;
	}

	mutex_lock(&device_table_lock);
	if (r->kva == 0 || r->id != rid || r->npages != npages)
		kr = KERN_INVALID_ADDRESS;
	else if (!claim_still_carries(bdf, (unsigned int)CAP_OP_PCI_DMA_MAP))
		kr = KERN_NO_ACCESS;		/* #610: as for one page's ask */
	else if (policed)
		kr = dma_grant_locked(r, bdf, &cap, reads, writes, &b, &id,
				      &granted, &u_reads, &u_writes);
	if (kr == KERN_SUCCESS)
		for (i = 0; i < npages; i++)
			((vm_address_t *)list)[i] = r->pa[i];
	mutex_unlock(&device_table_lock);
	if (kr != KERN_SUCCESS) {
		(void) vm_map_unwire(ipc_kernel_map, list, list + list_size,
				     FALSE);
		kmem_free(ipc_kernel_map, list, list_size);
		return kr;
	}

	if (granted)
		printf("device: %02x:%02x.%u may now reach a %u-page buffer it "
		       "did not allocate, at 0x%lx (%s%s) — mapped once for the "
		       "server that owns the device, which keeps the translation "
		       "(#537)\n",
		       (unsigned)(bdf >> 8), (unsigned)((bdf >> 3) & 0x1F),
		       (unsigned)(bdf & 7), npages, b,
		       reads ? "reads" : "", writes ? (reads ? ", writes" :
						       "writes") : "");

	kr = vm_map_unwire(ipc_kernel_map, list, list + list_size, FALSE);
	if (kr != KERN_SUCCESS) {
		kmem_free(ipc_kernel_map, list, list_size);
		return kr;
	}

	kr = vm_map_copyin(ipc_kernel_map, list, list_bytes, TRUE, &list_copy);
	if (kr != KERN_SUCCESS) {
		kmem_free(ipc_kernel_map, list, list_size);
		return kr;
	}

	/*
	 * 🔴 AN IDENTITY DOMAIN CONFINES NOTHING.  A device the IOMMU passes
	 * through -- legacy virtio, whose DMA QEMU never translates (#591) --
	 * reaches every physical page whatever this grant says, as with no IOMMU at
	 * all.  "Isolated" is the device's answer, not the machine's: what is kept
	 * here is not taken back from the device by anybody but its driver.
	 */
	*isolated = !id;
	*identity = (natural_t)id;
	*base = (vm_address_t)b;
	*ops = (u_reads ? CAP_OP_DMA_DEVICE_READ : 0) |
	       (u_writes ? CAP_OP_DMA_DEVICE_WRITE : 0);
	*pages = (vm_address_t *)list_copy;
	*pagesCnt = npages;
	return KERN_SUCCESS;
}

/*
 * How many devices this buffer is mapped for, asked by its owner (#599).  One
 * that no engine polices is written down with it, and has no mapping (#1196);
 * nor has one at physical addresses, once the capability has gone (#1216).
 */
kern_return_t
ds_master_device_dma_region_users(
	ipc_port_t		master_port,
	cap_u64_t		region_id,
	natural_t		*users)
{
	kern_return_t	kr;
	unsigned int	i, u, n = 0;

	kr = check_master_port(master_port);
	if (kr != KERN_SUCCESS)
		return kr;

	mutex_lock(&device_table_lock);
	for (i = 0; i < DEVICE_MAX_DMA_REGIONS; i++)
		if (dma_region[i].kva != 0 && dma_region[i].id == region_id)
			break;
	if (i == DEVICE_MAX_DMA_REGIONS) {
		mutex_unlock(&device_table_lock);
		return KERN_INVALID_ARGUMENT;
	}
	if (dma_region[i].owner != current_task()) {
		mutex_unlock(&device_table_lock);
		return KERN_NO_ACCESS;
	}
	for (u = 0; u < dma_region[i].nusers; u++)
		if (device_policed(dma_region[i].user[u].bdf)
		    && (dma_region[i].user[u].reads
			|| dma_region[i].user[u].writes
			|| !dma_region[i].user[u].identity))
			n++;
	*users = n;
	mutex_unlock(&device_table_lock);
	return KERN_SUCCESS;
}

/*
 * A claim its holder presented another capability for (#621): said when it
 * gave something up, so that an operation refused afterwards can be traced to
 * the moment the claim stopped carrying it.
 */
static void
claim_narrowed_say(natural_t bdf, task_t me, unsigned int was, unsigned int now)
{
	if (was & ~now & CLAIM_BESIDE)
		printf("device: %02x:%02x.%u — task 0x%lx narrowed its claim: it is "
		       "no longer to be beside another task's (#1181)\n",
		       (unsigned)(bdf >> 8), (unsigned)((bdf >> 3) & 0x1F),
		       (unsigned)(bdf & 7), (unsigned long)me);
	if (was & ~now & CLAIM_TRUSTED)
		printf("device: %02x:%02x.%u — task 0x%lx narrowed its claim: it is "
		       "no longer trusted with a device that nothing confines "
		       "(#1216)\n", (unsigned)(bdf >> 8),
		       (unsigned)((bdf >> 3) & 0x1F), (unsigned)(bdf & 7),
		       (unsigned long)me);
	if (((was ^ now) & ~(CLAIM_BESIDE | CLAIM_TRUSTED)) == 0)
		return;
	printf("device: %02x:%02x.%u — task 0x%lx narrowed its claim from %s "
	       "to %s (#621)\n", (unsigned)(bdf >> 8),
	       (unsigned)((bdf >> 3) & 0x1F), (unsigned)(bdf & 7),
	       (unsigned long)me, claim_ops_name(was), claim_ops_name(now));
}

/*
 * ── Two devices that nothing keeps apart have one holder (#1181) ──────
 *
 * 🔴 A DEVICE IN A DOMAIN OF ITS OWN CAN STILL WRITE ANOTHER'S REGISTERS, where
 * a switch, or the device both are functions of, sends the request across by
 * itself: no engine sees it.  Its driver gives the addresses, so the driver of
 * one would drive the other, which is another task's.  The boot names the
 * devices it is so of (device_md_dma_apart()), and they go to one task.
 *
 * #1179: and so do those that no engine can tell apart, behind one PCI bridge:
 * one domain is for all of them, and each reaches what any was granted.
 *
 * 🔑 OR TO TWO THAT ARE BOTH LET, by CAP_OP_PCI_BESIDE in the capability of
 * each: the policy's word that it trusts the one with the other's device, as it
 * does the system's own drivers.  One of the two is not enough, since each is
 * exposed to the other.  It is asked when the second is claimed, and said.
 */

/* With device_table_lock held: the first claim, from `i' on, that is another
 * task's and of a device nothing keeps apart from `bdf'; or device_nclaims. */
static unsigned int
claim_beside_locked(natural_t bdf, task_t me, unsigned int i)
{
	while (i < device_nclaims
	       && (device_claim[i].task == TASK_NULL
		   || device_claim[i].task == me
		   || device_md_dma_apart(device_claim[i].bdf, bdf)))
		i++;
	return i;
}

/*
 * With device_table_lock held.  Non-zero when another task holds a device that
 * nothing keeps apart from `bdf', and `ops' or its claim does not let the two be
 * beside each other: it is said, and the lock is let go.
 */
static int
claim_beside_refused(natural_t bdf, task_t me, unsigned int ops)
{
	char		me_name[URMACH_TASK_NAME_MAX];
	char		holder_name[URMACH_TASK_NAME_MAX];
	const char	*lets;
	task_t		holder;
	natural_t	beside;
	unsigned int	i;

	for (i = claim_beside_locked(bdf, me, 0);
	     i < device_nclaims && (ops & device_claim[i].ops & CLAIM_BESIDE);
	     i = claim_beside_locked(bdf, me, i + 1))
		;
	if (i == device_nclaims)
		return 0;

	holder = device_claim[i].task;
	beside = device_claim[i].bdf;
	lets = (ops & CLAIM_BESIDE) ? "only this task's"
	     : (device_claim[i].ops & CLAIM_BESIDE) ? "only the holder's"
	     : "neither";
	task_name_for_message(holder, holder_name);
	mutex_unlock(&device_table_lock);
	task_name_for_message(me, me_name);
	printf("device: %02x:%02x.%u REFUSED to task 0x%lx (%s) — nothing keeps "
	       "it apart from %02x:%02x.%u, which task 0x%lx (%s) holds, and %s "
	       "capability lets it be beside another task's (#1181)\n",
	       (unsigned)(bdf >> 8), (unsigned)((bdf >> 3) & 0x1F),
	       (unsigned)(bdf & 7), (unsigned long)me, me_name,
	       (unsigned)(beside >> 8), (unsigned)((beside >> 3) & 0x1F),
	       (unsigned)(beside & 7), (unsigned long)holder, holder_name, lets);
	return 1;
}

/*
 * ── Claiming a device, by showing a capability for its kind (#432) ───
 *
 * See the note on device_claim in <device/device_master.defs>.  In one line:
 * the token says what KIND of hardware this driver is for, and the claim says
 * which instance of it this task got — and neither is a policy alone.
 */
kern_return_t
ds_master_device_claim(
	ipc_port_t		master_port,
	natural_t		bdf,
	cap_token_t		token,
	mach_msg_type_number_t	tokenCnt)
{
	kern_return_t		kr;
	struct uros_cap		cap;
	unsigned int		class_word;
	uint64_t		class_id;
	task_t			me = current_task();
	unsigned		i;
	struct device_claim_entry fresh;
	unsigned int b;
	unsigned int		ops = 0, was;
	uint32_t		check_type;
	uint64_t		check_id;
	int			closed;		/* #610: DEVICE_MD_DMA_* */
	unsigned int		nbeside = 0;	/* #1181 */
	natural_t		beside = 0;
	task_t			beside_task = TASK_NULL;	/* a number to say */
	char			beside_name[URMACH_TASK_NAME_MAX];

	kr = check_driver_port(master_port);
	if (kr != KERN_SUCCESS)
		return kr;

	if (bdf != DEVICE_BDF_BUS && (bdf == DEVICE_DMA_NO_BDF || bdf > 0xFFFFu))
		return KERN_INVALID_ARGUMENT;

	/*
	 * ⚠️ The blob's length is checked against the struct rather than
	 * trusted: MIG bounds it at CAP_TOKEN_MAX, which is the WIRE cap and
	 * deliberately larger than the token so the stubs stay frozen while
	 * the struct evolves.  A short blob copied into a struct would be a
	 * token whose tail is whatever was on the stack.
	 */
	if (tokenCnt != sizeof(struct uros_cap))
		return KERN_INVALID_ARGUMENT;

	memcpy(&cap, token, sizeof(cap));

	/*
	 * 🔑 THE CLASS COMES FROM THE HARDWARE, NOT FROM THE CALLER.  The
	 * token is a signed statement about the task; this is the device
	 * answering for itself, out of its own configuration space.  A caller
	 * that named its own class would be presenting a capability for
	 * whatever it had one for.
	 *
	 * Register 0x08 is revision in 7:0 and class code in 31:8 — base
	 * class, sub-class and programming interface.
	 */
	if (bdf == DEVICE_BDF_BUS) {
		/*
		 * 🔑 THE BUS HAS NO CONFIGURATION SPACE OF ITS OWN, so there
		 * is no class to read out of the hardware and nothing for the
		 * capability to be matched against instance by instance.  What
		 * is required instead is a capability for PCI devices with NO
		 * instance named -- CAP_MANIFEST_ANY_ID -- which is a manifest
		 * saying "all of them" rather than "this one", and is the only
		 * shape of that sentence a policy file can write.
		 */
		class_id = CAP_MANIFEST_ANY_ID;
	} else {
		class_word = device_md_pci_read((unsigned)(bdf >> 8),
						(unsigned)((bdf >> 3) & 0x1F),
						(unsigned)(bdf & 7), 0x08);

		if (class_word == 0xFFFFFFFFu || !cfg_function_is_there(bdf))
			return KERN_INVALID_ARGUMENT;	/* nothing is there */

		class_id = (uint64_t)(class_word >> 8);

		/*
		 * #1181: a bridge is nobody's.  Its registers are where what is
		 * behind it stands, and whether that is kept apart: its holder
		 * would have every device there, with no claim of any.  Nor is an
		 * IOMMU, which some machines have as a function: it "cannot be
		 * used for any purpose other than" that (48882 Rev 3.11 §3.1),
		 * and it polices the others.
		 */
		if (cfg_header_type(bdf) != PCI_HEADER_TYPE_NORMAL
		    || (PCI_CLASS_OF(class_word) == PCI_CLASS_SYSTEM
			&& PCI_SUBCLASS_OF(class_word) == PCI_SUBCLASS_IOMMU)) {
			printf("device: %02x:%02x.%u REFUSED to task 0x%lx — it "
			       "is %s, and the kernel's (#1181)\n",
			       (unsigned)(bdf >> 8),
			       (unsigned)((bdf >> 3) & 0x1F),
			       (unsigned)(bdf & 7), (unsigned long)me,
			       cfg_header_type(bdf) != PCI_HEADER_TYPE_NORMAL
			       ? "a bridge" : "an IOMMU");
			return KERN_NO_ACCESS;
		}
	}

	/*
	 * 🔴 THE OP CHECKED HERE WAS CAP_OP_PCI_DMA_MAP, ALWAYS (#511).
	 *
	 * So claiming any device at all required DMA authority over it, and a
	 * server that only wants to map a device's registers had to be granted
	 * the right to program its DMA engine in order to say the device was
	 * its own.  gpu_server is exactly that server: it maps the VGA text
	 * window and does nothing else, its manifest declares MMIO alone, and
	 * the claim was refused for an op it never asked to use.
	 *
	 * 🔑 A CLAIM IS NOT AN OPERATION.  It says "this device is mine", and
	 * what may be done with it is what the capability's ops say.  So the
	 * check here is that the capability covers this device's class and
	 * carries at least one thing one can do to a device -- and WHICH
	 * things it carries are recorded with the claim (#621): each of the
	 * three is checked against the token here, HMAC and all, so that an
	 * operation afterwards needs to read a bit and not verify a token:
	 * the buffer calls ask for DMA, the register mappings for MMIO, and an
	 * interrupt of the device's for IRQ.
	 *
	 * 🔑 #982: or the capability names this one function, by its bus
	 * address, as the HAL derives it for a driver it starts: then that
	 * address is what each operation is checked against, and a token for
	 * one device claims no other, of the same class or not.  The type is
	 * read before the check and checked by it, under the MAC.  The bus is
	 * no function, and is refused such a token.
	 */
	if (cap.resource_type == RESOURCE_PCI_FUNCTION) {
		if (bdf == DEVICE_BDF_BUS) {
			printf("device: the bus REFUSED to task 0x%lx — a "
			       "capability for one function claims no bus\n",
			       (unsigned long)me);
			return KERN_NO_ACCESS;
		}
		check_type = RESOURCE_PCI_FUNCTION;
		check_id = (uint64_t)bdf;
	} else {
		check_type = RESOURCE_PCI_DEVICE;
		check_id = class_id;
	}
	kr = cap_check_in_kernel(&cap, check_type,
				 (uint32_t)CAP_OP_PCI_DMA_MAP, check_id);
	if (kr == KERN_SUCCESS)
		ops |= (unsigned int)CAP_OP_PCI_DMA_MAP;
	kr = cap_check_in_kernel(&cap, check_type,
				 (uint32_t)CAP_OP_PCI_MMIO_MAP, check_id);
	if (kr == KERN_SUCCESS)
		ops |= (unsigned int)CAP_OP_PCI_MMIO_MAP;
	kr = cap_check_in_kernel(&cap, check_type,
				 (uint32_t)CAP_OP_PCI_IRQ, check_id);
	if (kr == KERN_SUCCESS)
		ops |= (unsigned int)CAP_OP_PCI_IRQ;
	if (ops == 0 && check_type == RESOURCE_PCI_FUNCTION) {
		printf("device: %02x:%02x.%u REFUSED to task 0x%lx — its "
		       "capability does not cover this function with any "
		       "device operation (kr=%d)\n",
		       (unsigned)(bdf >> 8), (unsigned)((bdf >> 3) & 0x1F),
		       (unsigned)(bdf & 7), (unsigned long)me, (int)kr);
		return KERN_NO_ACCESS;
	}
	if (ops == 0) {
		printf("device: %02x:%02x.%u REFUSED to task 0x%lx — its "
		       "capability does not cover class 0x%06lx with any "
		       "device operation (kr=%d)\n",
		       (unsigned)(bdf >> 8), (unsigned)((bdf >> 3) & 0x1F),
		       (unsigned)(bdf & 7), (unsigned long)me,
		       (unsigned long)class_id, (int)kr);
		return KERN_NO_ACCESS;
	}
	/* #1181: no operation, and so asked of a token that has one. */
	if (cap_check_in_kernel(&cap, check_type, (uint32_t)CAP_OP_PCI_BESIDE,
				check_id) == KERN_SUCCESS)
		ops |= CLAIM_BESIDE;

	/* #619: nor is this, asked for below, of a device nothing confines. */
	if (cap_check_in_kernel(&cap, check_type,
				(uint32_t)CAP_OP_PCI_UNCONFINED, check_id)
	    == KERN_SUCCESS)
		ops |= CLAIM_TRUSTED;

	/*
	 * First look, under the lock: a device somebody else holds is refused
	 * before any of its registers is touched (#538).
	 *
	 * 🔑 A device this task already holds is NARROWED to the operations
	 * both capabilities carry (#621).  A claim can give an operation up and
	 * never gain one -- a driver that has mapped its registers can drop
	 * MMIO and keep running -- and it keeps the token that established it,
	 * which is what a revocation ends it by: another token presented here
	 * changes nothing about who may take the device away.
	 *
	 * #610: and a device whose last claim is ending is waited for, here
	 * and at the second look, until what that claim gave is back.
	 */
	mutex_lock(&device_table_lock);
	claim_wait_locked(bdf);
	for (i = 0; i < device_nclaims; i++)
		if (device_claim[i].bdf == bdf) {
			task_t holder = device_claim[i].task;
			char me_name[URMACH_TASK_NAME_MAX];
			char holder_name[URMACH_TASK_NAME_MAX];

			if (holder == me) {
				was = device_claim[i].ops;
				device_claim[i].ops = was & ops;
				mutex_unlock(&device_table_lock);
				claim_narrowed_say(bdf, me, was, was & ops);
				return KERN_SUCCESS;
			}
			/*
			 * #963: both tasks by name, the holder's copied while
			 * the lock is held -- its claim holds a reference on
			 * it, and once the lock goes the claim can go with it.
			 */
			task_name_for_message(holder, holder_name);
			mutex_unlock(&device_table_lock);
			task_name_for_message(me, me_name);
			printf("device: %02x:%02x.%u REFUSED to task 0x%lx (%s) — "
			       "it is claimed by task 0x%lx (%s) (entry %u of %u)\n",
			       (unsigned)(bdf >> 8),
			       (unsigned)((bdf >> 3) & 0x1F),
			       (unsigned)(bdf & 7), (unsigned long)me, me_name,
			       (unsigned long)holder, holder_name, i,
			       device_nclaims);
			return KERN_NO_ACCESS;
		}
	if (claim_beside_refused(bdf, me, ops))			/* #1181 */
		return KERN_NO_ACCESS;
	mutex_unlock(&device_table_lock);

	/*
	 * Measure into a copy nobody can see, and outside the lock (#538).
	 *
	 * measure_regions() is up to six BAR probes of several config accesses
	 * each, the device's decode switched off around them, and three
	 * printf()s -- not something to hold the table lock across, and not
	 * something to do INTO a slot that is already visible.  #511 published
	 * `bdf' last and then measured into the live entry, so on a reused slot
	 * the device was visible with nregions == 0 for the whole measurement
	 * and check_io_port() fell through to "unattributed" for anyone holding
	 * the master port.  The entry is complete before it is published now.
	 */
	fresh.nregions = 0;
	if (bdf != DEVICE_BDF_BUS)
		measure_regions(&fresh, bdf);

	task_reference(me);

	/*
	 * Second look, because the measurement took time and the lock was not
	 * held across it: a claimer that got in between is found here.
	 */
	mutex_lock(&device_table_lock);
	do
		claim_wait_locked(bdf);			/* #610 */
	while (claim_slot_waited_locked());		/* #1105 */
	for (i = 0; i < device_nclaims; i++)
		if (device_claim[i].bdf == bdf) {
			task_t holder = device_claim[i].task;
			char me_name[URMACH_TASK_NAME_MAX];
			char holder_name[URMACH_TASK_NAME_MAX];

			if (holder == me) {	/* another thread of this task */
				was = device_claim[i].ops;
				device_claim[i].ops = was & ops;
				mutex_unlock(&device_table_lock);
				task_deallocate(me);
				claim_narrowed_say(bdf, me, was, was & ops);
				return KERN_SUCCESS;
			}
			/* #963: the holder's name while its claim holds it */
			task_name_for_message(holder, holder_name);
			mutex_unlock(&device_table_lock);
			task_name_for_message(me, me_name);
			task_deallocate(me);
			printf("device: %02x:%02x.%u REFUSED to task 0x%lx (%s) — "
			       "task 0x%lx (%s) claimed it while this one was "
			       "measuring it (#538)\n",
			       (unsigned)(bdf >> 8),
			       (unsigned)((bdf >> 3) & 0x1F),
			       (unsigned)(bdf & 7), (unsigned long)me, me_name,
			       (unsigned long)holder, holder_name);
			return KERN_NO_ACCESS;
		}
	if (claim_beside_refused(bdf, me, ops)) {		/* #1181 */
		task_deallocate(me);
		return KERN_NO_ACCESS;
	}

	/*
	 * #1210: and the task, which may have ended while this slept: for the
	 * claim before it to end, above all, as a driver does that is started
	 * again.  Before the device is touched, since it can be another's from
	 * the moment this lets the lock go.
	 */
	if (task_has_ended(me)) {
		mutex_unlock(&device_table_lock);
		task_deallocate(me);
		return KERN_TERMINATED;
	}

	/*
	 * #610: and the capability again, whole, under the lock that a
	 * revocation walks this table under.  It was checked before the device
	 * was measured, which takes six BAR probes, and one revoked in between
	 * left a claim resting on it that nothing would ever take back.  A
	 * revocation marks the id before it walks, and a deadline's comes
	 * after the deadline: the claim is here for the walk to end, or
	 * refused now.
	 */
	kr = cap_check_in_kernel(&cap, check_type, 0, check_id);
	if (kr != KERN_SUCCESS) {
		mutex_unlock(&device_table_lock);
		task_deallocate(me);
		printf("device: %02x:%02x.%u REFUSED to task 0x%lx — its "
		       "capability ended while the device was measured (kr=%d) "
		       "(#610)\n", (unsigned)(bdf >> 8),
		       (unsigned)((bdf >> 3) & 0x1F), (unsigned)(bdf & 7),
		       (unsigned long)me, (int)kr);
		return kr;
	}

	/*
	 * #610: a claim starts with the device in no domain.  One is left only
	 * by a claim whose release failed, with what that claim was granted
	 * still in it: it goes now, or the device is not handed on.
	 */
	if (device_md_dma_confined(bdf)
	    && !device_leaves_its_domain_locked(bdf)) {
		mutex_unlock(&device_table_lock);
		task_deallocate(me);
		printf("device: %02x:%02x.%u REFUSED to task 0x%lx — it is still "
		       "in the domain of a claim that ended, which could not be "
		       "released (#610)\n", (unsigned)(bdf >> 8),
		       (unsigned)((bdf >> 3) & 0x1F), (unsigned)(bdf & 7),
		       (unsigned long)me);
		return KERN_FAILURE;
	}

	/* A released slot is reused before the table grows -- once its
	 * grace period is over (#538).  Where there is none to be had, each is
	 * a claim's: one at rest was waited for above (#1105). */
	for (i = 0; i < device_nclaims; i++)
		if (device_claim[i].task == TASK_NULL && !device_claim[i].retiring)
			break;
	if (i == device_nclaims && device_nclaims >= DEVICE_MAX_CLAIMS) {
		mutex_unlock(&device_table_lock);
		task_deallocate(me);
		return KERN_RESOURCE_SHORTAGE;
	}

	/*
	 * #610: and from the claim on the device reaches nothing but what it is
	 * granted, and what firmware reserves for it.  It passed through until
	 * its first grant, and a driver that asked for none had a device that
	 * reached all of memory.
	 */
	closed = bdf == DEVICE_BDF_BUS ? DEVICE_MD_DMA_LEFT_OPEN
				       : device_md_dma_close(bdf);
	if (closed == DEVICE_MD_DMA_CLOSE_FAILED) {
		mutex_unlock(&device_table_lock);
		task_deallocate(me);
		printf("device: %02x:%02x.%u REFUSED to task 0x%lx — its DMA "
		       "could not be closed for certain (#610)\n",
		       (unsigned)(bdf >> 8), (unsigned)((bdf >> 3) & 0x1F),
		       (unsigned)(bdf & 7), (unsigned long)me);
		return KERN_FAILURE;
	}

	/*
	 * 🔴 #619: AND ONE THAT NOTHING CONFINES GOES TO WHOM THE POLICY TRUSTS
	 * WITH THE MACHINE.  Its driver reaches all of memory through it, by
	 * the addresses it writes in the device's registers, and nothing here
	 * could take that back: such a device was given to any driver, which
	 * was refused only its buffers, and an honest one was stopped by that
	 * and no other.
	 */
	if (closed == DEVICE_MD_DMA_LEFT_OPEN && bdf != DEVICE_BDF_BUS
	    && !(ops & CLAIM_TRUSTED)) {
		char me_name[URMACH_TASK_NAME_MAX];

		mutex_unlock(&device_table_lock);
		task_name_for_message(me, me_name);
		task_deallocate(me);
		printf("device: %02x:%02x.%u REFUSED to task 0x%lx (%s) — nothing "
		       "confines it, so its driver would reach all of memory "
		       "through it, and this one's capability does not trust it "
		       "with that (#619)\n",
		       (unsigned)(bdf >> 8), (unsigned)((bdf >> 3) & 0x1F),
		       (unsigned)(bdf & 7), (unsigned long)me, me_name);
		return KERN_NO_ACCESS;
	}

	/*
	 * Everything, then the barrier, then the two fields lookups match on
	 * -- task for check_io_port(), bdf for check_claim() -- and, for a
	 * slot past the end, the count that brings it into the walk.
	 */
	device_claim[i].cap_id = cap.cap_id;
	device_claim[i].ops = ops;
	device_claim[i].dma_reach = ~(vm_address_t)0;
	device_claim[i].lent_notify = IP_NULL;			/* #1196 */
	for (b = 0; b < fresh.nregions; b++)
		device_claim[i].region[b] = fresh.region[b];
	device_claim[i].nregions = fresh.nregions;
	publish_barrier();
	device_claim[i].task = me;
	device_claim[i].bdf = bdf;
	if (i == device_nclaims) {
		publish_barrier();
		device_nclaims++;
	}
	/* #1181: beside whom, while the claims that say it are held. */
	for (b = claim_beside_locked(bdf, me, 0); b < device_nclaims;
	     b = claim_beside_locked(bdf, me, b + 1))
		if (nbeside++ == 0) {
			beside = device_claim[b].bdf;
			beside_task = device_claim[b].task;
			task_name_for_message(beside_task, beside_name);
		}
	mutex_unlock(&device_table_lock);

	if (bdf == DEVICE_BDF_BUS) {
		printf("device: the BUS is now scanned by task 0x%lx, which "
		       "showed a capability for PCI devices with no instance "
		       "named\n", (unsigned long)me);
		return KERN_SUCCESS;
	}

	printf("device: %02x:%02x.%u (class 0x%06lx) is now driven by task "
	       "0x%lx, which showed a capability for that class carrying %s\n",
	       (unsigned)(bdf >> 8), (unsigned)((bdf >> 3) & 0x1F),
	       (unsigned)(bdf & 7), (unsigned long)class_id,
	       (unsigned long)me, claim_ops_name(ops));
	if (nbeside != 0)
		printf("device: %02x:%02x.%u is given beside %u device(s) of "
		       "other tasks that nothing keeps apart from it, the first "
		       "%02x:%02x.%u of task 0x%lx (%s): their capabilities "
		       "allow it (#1181)\n",
		       (unsigned)(bdf >> 8), (unsigned)((bdf >> 3) & 0x1F),
		       (unsigned)(bdf & 7), nbeside, (unsigned)(beside >> 8),
		       (unsigned)((beside >> 3) & 0x1F), (unsigned)(beside & 7),
		       (unsigned long)beside_task, beside_name);
	if (closed == DEVICE_MD_DMA_LEFT_OPEN && device_md_dma_isolates())
		printf("device: %02x:%02x.%u is NOT CONFINED — no domain can be "
		       "given to it, so its DMA reaches whatever address its "
		       "driver gives it, which its capability allows (#619)\n",
		       (unsigned)(bdf >> 8),
		       (unsigned)((bdf >> 3) & 0x1F), (unsigned)(bdf & 7));
	return KERN_SUCCESS;
}

/*
 * #619: with device_table_lock held: a device that could not be stopped goes on
 * reaching the buffers it was given, which nothing polices, so their pages go
 * back to nobody (dma_memory_give_back()).  #1196: the ones it was lent too,
 * and the ones that were waiting for its driver.
 */
static void
regions_keep_locked(natural_t bdf)
{
	unsigned int i, u;

	for (i = 0; i < DEVICE_MAX_DMA_REGIONS; i++) {
		struct dma_region *r = &dma_region[i];

		if (r->kva == 0 && r->going_id == 0)
			continue;
		if (r->own_bdf == bdf)
			r->reached = 1;
		for (u = 0; u < r->nusers; u++)
			if (r->user[u].bdf == bdf)
				r->reached = 1;
	}
}

/*
 * #599: forget every foreign grant made for `bdf', whose domain has just been
 * released.  With device_table_lock held, in the same hold, so no region names
 * a domain that is gone.  The IOMMU side went with the domain; this is the
 * record.  A restarted driver found stale addresses here, and the user slots
 * leaked until each region was freed.
 *
 * #610: after the release and not at the claim's unlink, and only when there
 * is no domain left: a release that failed leaves the device's grants in a
 * domain an engine may still read, and each region has to go on naming the
 * device, so that its free takes the grant back or keeps the pages.
 *
 * #1196: and out of those that wait for its driver, which are asked of no more:
 * the device has been stopped, or what it reaches is kept
 * (regions_keep_locked()).  Who calls this looks for the ones that are over
 * now, the lock let go (going_sweep()).
 *
 * #965: and out of those alone when it is in the domain still, `out' being 0:
 * their free takes the grant back, or keeps the pages, by itself, and there is
 * no driver to answer for them any more.
 */
static void
purge_grants_for_locked(natural_t bdf, int out)
{
	unsigned int i;

	for (i = 0; i < DEVICE_MAX_DMA_REGIONS; i++)
		if (dma_region[i].going_id != 0
		    || (out && dma_region[i].kva != 0))
			(void) region_forget_user_locked(&dma_region[i], bdf);
}

/*
 * #610: with device_table_lock held, take `bdf' out of the domain it is in, if
 * it is in one, and forget what was granted into it.  Zero when it is still
 * in it: the release failed, and what it holds stays recorded.
 */
static int
device_leaves_its_domain_locked(natural_t bdf)
{
	int	out;

	(void) device_md_dma_release(bdf);
	out = !device_md_dma_confined(bdf);
	purge_grants_for_locked(bdf, out);
	return out;
}

/*
 * ── A claim ends when what it gave is back (#610) ────────────────────
 *
 * A claim gives its holder interrupts, mappings of the device's registers,
 * and DMA into a domain, and it ends in two halves around taking them back.
 *
 * The first, here, with device_table_lock held: the holder leaves the entry,
 * so that every check of the claim refuses it from now on -- a grant's, made
 * in the hold that grants, among them (claim_still_carries()) -- and the bdf
 * stays.  Answers the holder, whose reference is the caller's now.
 *
 * 🔴 THE BDF USED TO GO WITH THE HOLDER, and the device was free while the
 * interrupts, the mappings and the domain were still being taken from it.  A
 * task that claimed it in between was granted its first buffer in the domain
 * of the claim that was ending, the old holder's buffers in it still; and
 * then the end went on, and took the new claim's mappings and that domain.
 * While the bdf is here a claim of the device waits (claim_wait_locked()).
 */
static task_t
claim_end_begin_locked(unsigned int i)
{
	task_t holder = device_claim[i].task;

	device_claim[i].task = TASK_NULL;
	publish_barrier();
	device_claim[i].cap_id = 0;
	device_claim[i].ops = 0;
	device_claim[i].retiring = 1;
	return holder;
}

/*
 * The second half, with no lock held and the interrupts and the mappings
 * back: the device leaves its domain, the holder's reference goes, and the
 * device may be claimed again.  A domain that could not be released is said,
 * and tried again by the next claim, which has the device only if it goes.
 *
 * #610: and how the device is left is said: it was said to reach nothing by
 * every end of a claim, before its domain had gone and of a device that no
 * domain can be given to.  #619: of one that nothing polices, that it was
 * stopped.
 */
static void
claim_end_finish(unsigned int i, natural_t bdf, task_t holder)
{
	unsigned int	reach;
	int		out, stopped = 1;
	int		alone = device_unpoliced(bdf);	/* while it has a domain */
	ipc_port_t	notify;				/* #1196 */

	/*
	 * #1181: a domain does not stop what a device sends to one that nothing
	 * keeps apart from it, and the next to claim that one may be another
	 * task.  So it sends nothing: whoever claims it next turns that on,
	 * the device reset first (#1216).
	 *
	 * #1179: nor what it sends into the domain itself, where another that
	 * shares its id has a driver still: that one's buffers stay in it.
	 *
	 * 🔴 #619: nor is there a domain at all where no engine polices it, and
	 * that is every device of a machine without one.  The claim ended
	 * there, its driver could reach the device no more, and the device went
	 * on with what it had been told: a disk asked for a megabyte wrote it,
	 * whoever had been given the memory since.
	 */
	if (alone || !device_md_dma_apart(bdf, bdf))
		stopped = device_stop(bdf);

	mutex_lock(&device_table_lock);
	if (!stopped && alone)
		regions_keep_locked(bdf);	/* while they name it (#1196) */
	out = device_leaves_its_domain_locked(bdf);
	reach = device_md_dma_reach(bdf);
	notify = device_claim[i].lent_notify;
	device_claim[i].lent_notify = IP_NULL;
	device_claim[i].bdf = DEVICE_DMA_NO_BDF;
	mutex_unlock(&device_table_lock);
	thread_wakeup((event_t)&device_claim[i]);
	if (IP_VALID(notify))
		ipc_port_release_send(notify);
	going_sweep();

	if (out && bdf != DEVICE_BDF_BUS)
		printf("device: %02x:%02x.%u is left %s (#610)\n",
		       (unsigned)(bdf >> 8), (unsigned)((bdf >> 3) & 0x1F),
		       (unsigned)(bdf & 7), reach == DEVICE_DMA_CLOSED && alone
		       ? (stopped ? "closed, for an engine that has it, and "
				    "masters the bus no more"
				  : "closed, for an engine that has it, and "
				    "still mastering the bus")
		       : reach == DEVICE_DMA_CLOSED
		       ? "closed: it reaches no memory it is not granted"
		       : reach == DEVICE_DMA_IN_DOMAIN
		       ? (stopped ? "in the domain of one that shares its id, and "
				    "masters the bus no more"
				  : "in the domain of one that shares its id, "
				    "still mastering the bus")
		       : (stopped ? "NOT CONFINED, as it was, and masters the "
				    "bus no more"
				  : "NOT CONFINED, as it was, still mastering "
				    "the bus"));
	if (!stopped)
		printf("device: %02x:%02x.%u could not be stopped: its command "
		       "register keeps the bit, or a read of its has no answer "
		       "after half a second%s (#619)\n",
		       (unsigned)(bdf >> 8), (unsigned)((bdf >> 3) & 0x1F),
		       (unsigned)(bdf & 7), alone
		       ? " -- the buffers it was given go back to nobody" : "");
	if (!out)
		printf("device: %02x:%02x.%u could not be taken out of the "
		       "domain of the claim that ended -- the next claim tries "
		       "again before it has the device (#610)\n",
		       (unsigned)(bdf >> 8), (unsigned)((bdf >> 3) & 0x1F),
		       (unsigned)(bdf & 7));
	if (holder != TASK_NULL)
		task_deallocate(holder);
	urmach_call_rcu(&device_claim[i].rcu, claim_slot_retired);
}

/*
 * With device_table_lock held, which it lets go while it waits: whether it
 * has waited a tick, for a table of claims with no slot to take and one at
 * rest (#1105).  It is for whoever asks to look at everything again then.
 */
static boolean_t
claim_slot_waited_locked(void)
{
	unsigned int	i;
	boolean_t	resting = FALSE;

	if (device_nclaims < DEVICE_MAX_CLAIMS)
		return FALSE;
	for (i = 0; i < device_nclaims; i++) {
		if (device_claim[i].task != TASK_NULL)
			continue;
		if (!device_claim[i].retiring)
			return FALSE;
		resting = TRUE;
	}
	if (resting) {
		mutex_unlock(&device_table_lock);
		tick_pause();
		mutex_lock(&device_table_lock);
	}
	return resting;
}

/*
 * With device_table_lock held, which it lets go while it sleeps: until no
 * claim of `bdf' is ending, nor of a device that nothing keeps apart from it
 * (#1181).  What an end waits for is the kernel's own work, so the wait is
 * short, and nothing this caller holds is part of it.  Answers whether it
 * slept: what the caller had looked at may be otherwise by now (#1210).
 */
static int
claim_wait_locked(natural_t bdf)
{
	unsigned int i = 0;
	int slept = 0;

	while (i < device_nclaims)
		if (device_claim[i].task == TASK_NULL
		    && (device_claim[i].bdf == bdf
			|| !device_md_dma_apart(device_claim[i].bdf, bdf))) {
			thread_sleep_mutex((event_t)&device_claim[i],
					   &device_table_lock, FALSE);
			mutex_lock(&device_table_lock);
			slept = 1;
			i = 0;
		} else
			i++;
	return slept;
}

/*
 * ── A revoked capability takes the device with it (#432) ─────────────
 *
 * 🔴 THIS IS WHAT A MATERIALISED CAPABILITY OWES.  A capability that is
 * checked on every use is revoked by refusing the next one.  A capability that
 * is turned into a MAPPING -- and an IOMMU domain is a page table, which is
 * what a mapping has always been -- keeps working after its token is revoked,
 * because nothing consults the token again.  The only way to withdraw it is to
 * tear the mapping down, and that is this.
 *
 * Without it the whole arrangement is capability-SHAPED rather than a
 * capability system: authority that cannot be withdrawn is not authority that
 * was granted, it is authority that was released.
 *
 * 🔑 CALLED FROM THE KERNEL'S OWN REVOKE, NOT FROM AN IPC NOTIFICATION.
 * urmach_cap_revoke is a trap that only cap_server may make, so the kernel
 * learns of a revocation BEFORE anybody it would have to tell -- and a
 * teardown that waited for a message would leave a window in which the token
 * is void and the device still reaching.  cap_server's cap_revoke_notify fan-
 * out still happens, for the servers that hold handles; this is the half no
 * message could do in time.
 *
 * ⚠️ The device is left BLOCKED and not passing through.  See
 * iommu_domain_release(): a revocation that restored the entry the device
 * started in would have widened its reach, which is worse than not revoking
 * because somebody trusted it.
 */
/*
 * The interrupts of a claimed device, given back from its holder when the
 * capability behind the claim is revoked (#745): the lines its device raises
 * and the message-signalled slots in its table, and only those -- a driver
 * holds the interrupts of every device it claimed, and one claim's end is not
 * the others'.  A line no claimed device raises rests on no claim and stays.
 * Returns how many were given back.
 *
 * #610: every slot is looked at under the lock.  A look before it could pass a
 * slot that a registration was filling, having found the claim still there.
 */
static unsigned int
irq_forward_release_for(task_t holder, natural_t bdf)
{
	unsigned int i, n = 0;

	for (i = 0; i < IRQ_FORWARD_MAX; i++) {
		spl_t	s;
		task_t	owner;
		int	msi;

		s = splhigh();
		simple_lock(&irq_forward_lock);
		if (irq_forward_table[i].owner != holder ||
		    irq_forward_table[i].bdf != bdf) {
			simple_unlock(&irq_forward_lock);
			splx(s);
			continue;
		}
		msi = irq_forward_table[i].msi;	/* the release clears it */
		owner = irq_forward_release_locked(i);
		simple_unlock(&irq_forward_lock);
		splx(s);

		printf("device: %s %u of %02x:%02x.%u taken from task 0x%lx with "
		       "its claim (#745)\n", msi ? "message-signalled slot" :
		       "irq", i, (unsigned)(bdf >> 8), (unsigned)((bdf >> 3) & 0x1F),
		       (unsigned)(bdf & 7), (unsigned long)holder);
		n++;
		if (owner != TASK_NULL)
			task_deallocate(owner);
	}
	return n;
}

void
device_master_cap_revoked(uint64_t cap_id)
{
	unsigned i, u, torn = 0, stuck = 0;

	/*
	 * #599: first every foreign grant resting on the capability -- a
	 * buffer's owner withdrawing what it handed a driver.  The mapping is
	 * the capability materialised, so revoking the token without it
	 * changed nothing the device could reach.  Revoked under
	 * device_table_lock, in the order grants take (this lock, then the
	 * IOMMU's), so "one grant per (region, device)" is true at every
	 * instant; the slot is filled from the end.
	 */
	mutex_lock(&device_table_lock);
	for (i = 0; i < DEVICE_MAX_DMA_REGIONS; i++) {
		struct dma_region *r = &dma_region[i];

		if (r->kva == 0)
			continue;
		for (u = 0; u < r->nusers; ) {
			if (r->user[u].cap_id != cap_id || cap_id == 0) {
				u++;
				continue;
			}
			/*
			 * 🔴 #610: a mapping that could not be taken back
			 * stays recorded.  It was forgotten whatever the
			 * revoke answered, and the buffer's free then revoked
			 * every device but this one and freed the pages under
			 * it; kept, the free tries again, and keeps the pages
			 * if that fails too.
			 */
			if (device_policed(r->user[u].bdf)
			    && device_md_dma_revoke(r->user[u].bdf,
						    (unsigned long)r->pa[0],
						    (unsigned long)r->size)
			       == DEVICE_MD_DMA_STILL_MAPPED) {
				stuck++;
				u++;
				continue;
			}
			/*
			 * 🔴 #1196: but the device is not taken off the list.
			 * Its next ask is refused, and what it was told before
			 * it knows still: the free asks its driver, whatever
			 * has become of the capability.
			 * #1216: and by another it may be granted anew, one
			 * whose grant had failed too: nothing of it is mapped.
			 */
			if (device_claimed_locked(r->user[u].bdf)) {
				torn += r->user[u].reads || r->user[u].writes
					|| !r->user[u].identity;
				r->user[u].reads = 0;
				r->user[u].writes = 0;
				r->user[u].identity = 1;
				u++;
				continue;
			}
			r->user[u] = r->user[r->nusers - 1];
			r->nusers--;
			torn++;
		}
	}
	mutex_unlock(&device_table_lock);
	if (torn != 0)
		printf("device: capability %llu was revoked — %u device "
		       "mapping%s of a buffer resting on it taken down\n",
		       (unsigned long long)cap_id, torn, torn == 1 ? "" : "s");
	if (stuck != 0)
		printf("device: capability %llu was revoked, and %u device "
		       "mapping%s of a buffer resting on it could not be taken "
		       "back -- recorded still, the buffer's free tries again "
		       "(#610)\n",
		       (unsigned long long)cap_id, stuck, stuck == 1 ? "" : "s");

	for (i = 0; i < device_nclaims; i++) {
		natural_t bdf;
		task_t	  holder;

		/* Unlink under the lock, release the hardware outside it (#538). */
		mutex_lock(&device_table_lock);
		if (device_claim[i].cap_id != cap_id) {
			mutex_unlock(&device_table_lock);
			continue;
		}
		bdf = device_claim[i].bdf;
		/*
		 * 🔥 AND THE TOKEN, WHICH WAS LEFT BEHIND -- with an `i--' after
		 * it that dated from when a release COMPACTED this table by
		 * moving the last entry into the hole.  #511 stopped the moving
		 * and left the step back, so this loop re-examined the slot it
		 * had just freed, found the same cap_id still in it, and never
		 * advanced: an infinite loop on the first real revoke of a
		 * claimed device.  Entries do not move, so the loop simply goes
		 * on; the token is cleared so a recycled slot cannot answer to a
		 * dead capability.
		 */
		holder = claim_end_begin_locked(i);		/* #610 */
		mutex_unlock(&device_table_lock);

		printf("device: the capability behind %02x:%02x.%u was revoked "
		       "— the claim is dropped\n",
		       (unsigned)(bdf >> 8), (unsigned)((bdf >> 3) & 0x1F),
		       (unsigned)(bdf & 7));

		/*
		 * #745: and the device's interrupts, which the holder no longer
		 * has the right to hear -- before the domain, as a dying
		 * driver's are, so that the device stops being heard before its
		 * memory is taken from under it.
		 */
		(void) irq_forward_release_for(holder, bdf);
		/*
		 * #745: and the mappings of its regions, from every task they
		 * were made in: a driver that keeps its BARs keeps programming
		 * the device.
		 */
		(void) mmio_mappings_withdraw(bdf, TASK_NULL);

		claim_end_finish(i, bdf, holder);		/* #610 */
	}
}

#if MACH_ASSERT
/*
 * #1210: and a development kernel looks for what was left.  As each task ends,
 * when its things are back: is anything here recorded for one whose things were
 * back already?  Nobody looks for that again, and the task is kept by it for
 * good.  The first few are said, since each would be found at every end from
 * there on.
 *
 * The ranges of ports are not asked about: io_claim[] holds no reference on its
 * task, so there is none to look at.  The next driver that claims the range is
 * who finds one that stayed, as io_claim_race does.
 */
static void
device_records_left_say(task_t task)
{
	static unsigned int	said;
	const char		*what = 0;
	task_t			whose = TASK_NULL;
	unsigned int		i;
	spl_t			s;

	mutex_lock(&device_table_lock);
	task->devices_back = TRUE;
	for (i = 0; what == 0 && i < DEVICE_MAX_DMA_REGIONS; i++) {
		const struct dma_region *r = &dma_region[i];

		if (r->kva == 0)
			continue;
		if (r->owner->devices_back) {
			what = "a DMA buffer";
			whose = r->owner;
		} else if (r->task != TASK_NULL && r->task->devices_back) {
			what = "the mapping of a DMA buffer";
			whose = r->task;
		}
	}
	for (i = 0; what == 0 && i < MMIO_MAPPINGS_MAX; i++)
		if (mmio_mapping[i].bdf != DEVICE_DMA_NO_BDF
		    && mmio_mapping[i].task->devices_back) {
			what = "the mapping of a device's registers";
			whose = mmio_mapping[i].task;
		}
	for (i = 0; what == 0 && i < device_nclaims; i++)
		if (device_claim[i].task != TASK_NULL
		    && device_claim[i].task->devices_back) {
			what = "a device";
			whose = device_claim[i].task;
		}
	mutex_unlock(&device_table_lock);

	s = splhigh();
	simple_lock(&irq_forward_lock);
	for (i = 0; what == 0 && i < IRQ_FORWARD_MAX; i++)
		if (irq_forward_table[i].owner != TASK_NULL
		    && irq_forward_table[i].owner->devices_back) {
			what = "an interrupt";
			whose = irq_forward_table[i].owner;
		}
	simple_unlock(&irq_forward_lock);
	splx(s);

	if (what != 0 && said < 4) {
		said++;
		printf("device: WRONG, %s is recorded for task 0x%lx, which "
		       "has ended and given its things back: it stays for good "
		       "(#1210)\n", what, (unsigned long)whose);
	}
}
#endif	/* MACH_ASSERT */

/*
 * ── A driver that dies gives back what it was holding (#513) ─────────
 *
 * 🔴 THE OTHER WAY A MATERIALISED CAPABILITY ENDS.  device_master_cap_revoked
 * above handles the deliberate withdrawal; this one handles the driver simply
 * ceasing to exist, which is the commoner event and had no path at all.  What
 * a dead driver left behind was all three of:
 *
 *	its CLAIM, keyed on a task_t that the zone allocator will hand to
 *	somebody else -- see the note on device_claim[] for why a pointer that
 *	is only ever compared is the dangerous kind;
 *
 *	its DOMAIN, a page table its device keeps walking, since nothing
 *	consults a token to do that;
 *
 *	its BUFFERS, wired pages plus a task reference this file holds -- so
 *	the task struct itself could never be freed either.
 *
 * 🔑 THE BUFFERS BEFORE THE CLAIMS, and it is the same order device_dma_free
 * has for the same reason.  Dropping a region revokes the ranges lent to OTHER
 * devices, whose domains belong to servers that are still running and must be
 * reached one range at a time.  The dying task's own domain is not unmapped
 * range by range: releasing the claim detaches the device, which takes every
 * grant it held at once.
 *
 * ⚠️ The device is left detached and NOT restored to pass-through, for the
 * reason iommu_domain_release() gives: a teardown that put the device back
 * where it started would have widened its reach at the moment its driver died.
 * A new driver that claims it builds a fresh domain.
 *
 * #1210: once for each task, when it is not active any more: what a call that
 * is still under way would record for it after this is refused where it would
 * be recorded (task_has_ended()).  A call can be, on another processor and at
 * the same time as this: a thread that slept in one when its task ended goes
 * on with it, and one that was ended by itself before that is on none of the
 * task's lists, so that nobody waited for it to get out.
 */
void
device_master_task_terminating(task_t task)
{
	unsigned int i;

	if (task == TASK_NULL)
		return;

	/*
	 * ── The legacy I/O ranges (#497) ──────────────────────────────────
	 *
	 * 🔴 FIRST, AND IT IS THE ONE WHOSE LEAK IS NOT MERELY A LEAK.  A
	 * claim covering COM1 made the kernel's console step back; a driver
	 * that died holding it would leave that console speaking to klog and a
	 * framebuffer for ever, and on a headless box (#373) that is a machine
	 * that has gone silent for the rest of the boot.  Every other entry
	 * this hook reaps costs memory or a wedged device.  This one costs the
	 * ability to be told about them.
	 *
	 * ⚠️ device_md_io_unclaimed() is what puts the console back, so the
	 * range has to be handed to it before the slot is forgotten.
	 */
	mutex_lock(&io_hand_lock);			/* #1213 */
	for (i = 0; i < IO_CLAIM_MAX; i++) {
		unsigned int base, count;

		mutex_lock(&device_table_lock);
		if (io_claim[i].task != task) {
			mutex_unlock(&device_table_lock);
			continue;
		}
		base  = io_claim[i].base;
		count = io_claim[i].count;
		io_claim[i].task  = TASK_NULL;
		publish_barrier();
		io_claim[i].retiring = 1;
		mutex_unlock(&device_table_lock);
		urmach_call_rcu(&io_claim[i].rcu, io_slot_retired);

		printf("device_io_port: task %p died holding 0x%x..0x%x — "
		       "released (#497)\n", (void *)task, base,
		       base + count - 1);
		device_md_io_unclaimed(base, count);
	}
	mutex_unlock(&io_hand_lock);

	/*
	 * ── The interrupt lines first (#511) ──────────────────────────────
	 *
	 * 🔴 THIS HOOK DID NOT TOUCH THE FORWARDING TABLE.  A driver that died
	 * left its line registered, with a send right to a port nobody
	 * receives on -- so the line stayed taken, no new driver could have
	 * it, and every front raised on it queued a notification into a dead
	 * port.  The regions and the claims were released here from the start;
	 * the interrupts were not, and nobody noticed because until now the
	 * table recorded no owner to release them by.
	 *
	 * ⚠️ And now it must, because the entry holds a REFERENCE on its
	 * owner: a line never given back would pin the task struct for ever,
	 * which is the second half of the same defect #513 found in the
	 * regions.
	 *
	 * ⚠️ Before the buffers, because a device whose driver is gone should
	 * stop being able to raise an interrupt before its memory is taken
	 * out from under it.
	 *
	 * #1210: every slot is looked at under the lock, as at the end of a
	 * claim (#610): a look before it passed one that a registration, which
	 * had found the task active, was filling.
	 */
	for (i = 0; i < IRQ_FORWARD_MAX; i++) {
		spl_t	s;
		task_t	owner;

		s = splhigh();
		simple_lock(&irq_forward_lock);
		if (irq_forward_table[i].owner != task) {
			simple_unlock(&irq_forward_lock);
			splx(s);
			continue;
		}
		/*
		 * #745: given back as an unregister gives it back.  It was
		 * masked and nothing more, so a message-signalled slot stayed
		 * armed in the dead driver's device and a line stayed held at
		 * its pin (see irq_forward_release_locked()).
		 */
		owner = irq_forward_release_locked(i);
		simple_unlock(&irq_forward_lock);
		splx(s);

		printf("device: task 0x%lx died holding irq %u — the line is "
		       "given back\n", (unsigned long)task, (unsigned)i);

		if (owner != TASK_NULL)
			task_deallocate(owner);
	}

	/*
	 * ── And its devices, before any of its buffers (#619) ─────────────
	 *
	 * 🔴 THE BUFFERS WENT FIRST, AND NOTHING HAD STOPPED THE DEVICE.  With
	 * an engine that order is right, for the reason above: each buffer
	 * leaves the device's domain before its pages are freed.  Without one
	 * there is no domain for it to leave, and a disk whose driver had died
	 * in the middle of a read went on writing into pages that were somebody
	 * else's by then.  The claims are still this task's here, and a call of
	 * its that goes on after this does not turn the bus mastering on again:
	 * it finds that the task has ended (#1210).
	 */
	for (i = 0; i < device_nclaims; i++) {
		natural_t	bdf;
		int		mine;

		mutex_lock(&device_table_lock);
		mine = device_claim[i].task == task;
		bdf = device_claim[i].bdf;
		mutex_unlock(&device_table_lock);

		if (mine && device_unpoliced(bdf) && !device_stop(bdf)) {
			mutex_lock(&device_table_lock);
			regions_keep_locked(bdf);
			mutex_unlock(&device_table_lock);
		}
	}

	for (i = 0; i < DEVICE_MAX_DMA_REGIONS; i++) {
		struct dma_region	*r = &dma_region[i];
		vm_offset_t		kva, uva;
		vm_size_t		size;
		uint64_t		id;
		unsigned int		nusers;
		task_t			owner, into;
		void			*pmap;

		/*
		 * Read under the lock, what is said below too (#1210): a free
		 * by the owner can take the region meanwhile, and with it the
		 * reference on the task that it is mapped into.  drop() takes
		 * the lock again by itself.
		 */
		mutex_lock(&device_table_lock);
		if (r->kva == 0 || (r->owner != task && r->task != task)) {
			mutex_unlock(&device_table_lock);
			continue;
		}
		kva = r->kva;
		size = r->size;
		id = r->id;
		nusers = r->nusers;
		owner = r->owner;
		into = r->task;
		uva = r->uva;
		pmap = into != TASK_NULL && into->map != VM_MAP_NULL
		       ? (void *)into->map->pmap : (void *)0;
		mutex_unlock(&device_table_lock);

		/*
		 * ⚠️ WHO IT WAS MAPPED FOR, AND NOT JUST THAT IT WAS (#531).
		 *
		 * The reclaim panics in vm_page_release with a page somebody
		 * still maps, and the guard there now names the pmap and the
		 * address.  What that cannot say is what this side BELIEVED it
		 * was unmapping -- and the two together are what separate "the
		 * removal did not work" from "there was a second mapping this
		 * region never recorded".  One slot for one task is the shape
		 * #527 already found once in this file.
		 */
		printf("device: task 0x%lx died holding DMA region %llu (%lu "
		       "bytes, lent to %u device%s, owner 0x%lx, mapped for "
		       "task 0x%lx at uva 0x%lx pmap %p) — taking it back\n",
		       (unsigned long)task, (unsigned long long)id,
		       (unsigned long)size, nusers, nusers == 1 ? "" : "s",
		       (unsigned long)owner, (unsigned long)into,
		       (unsigned long)uva, pmap);

		/*
		 * ⚠️ The mapping in the dying task's own address space goes
		 * down in here, before the pages do.  Its map is still alive:
		 * this file's reference is one of the ones keeping it so, and
		 * that is exactly why the hook cannot live on the free path.
		 */
		dma_region_undo(kva, id);
		dma_regions_reclaimed++;
	}

	/*
	 * #745: the records of mappings made in this task go with it -- its
	 * map goes, and a reference kept there would pin its task struct.
	 */
	mmio_mappings_task_died(task);

	for (i = 0; i < device_nclaims; i++) {
		natural_t	bdf;

		/*
		 * Unlink under the lock, release the hardware outside it
		 * (#538).  Unlinked in place: a release used to move the last
		 * entry into the hole, and #511 stopped that because the move
		 * was a struct copy other processors walked through -- the
		 * "claimed by task 0x0" of two boots in ten.
		 */
		mutex_lock(&device_table_lock);
		if (device_claim[i].task != task) {
			mutex_unlock(&device_table_lock);
			continue;
		}
		bdf = device_claim[i].bdf;
		(void) claim_end_begin_locked(i);		/* #610 */
		mutex_unlock(&device_table_lock);

		printf("device: task 0x%lx died driving %02x:%02x.%u — the "
		       "claim is dropped\n", (unsigned long)task,
		       (unsigned)(bdf >> 8), (unsigned)((bdf >> 3) & 0x1F),
		       (unsigned)(bdf & 7));

		/* #745: and what its claim mapped in other tasks. */
		(void) mmio_mappings_withdraw(bdf, task);

		claim_end_finish(i, bdf, task);			/* #610 */
	}

#if MACH_ASSERT
	device_records_left_say(task);				/* #1210 */
#endif
}

/*
 * ── Does this task own that DMA region? (#432) ───────────────────────
 *
 * 🔴 THE HALF cap_server CANNOT KNOW.  Issuing a capability for a buffer means
 * deciding two things: may this task hold buffer capabilities at all, which is
 * its manifest and cap_server's business; and is THIS buffer that task's to
 * give away, which is a fact about an allocation the kernel made and nobody
 * else has ever been told.
 *
 * 🔑 Same shape as the device half.  There the manifest names a class and the
 * kernel reads the class off the hardware; here the manifest permits the KIND
 * of authority and the kernel supplies the instance.  Neither side is asked to
 * know something it has no way of knowing, which is why neither has to be
 * trusted about it.
 *
 * ⚠️ `task' is a name in the CALLER's space -- cap_server's -- and not a
 * global anything.  It is the send right cap_provision_task was handed and
 * that interface has carried since #216 as "informational for now (audit /
 * future cross-reference)".  This is that cross-reference.
 *
 * 🔑 WHICH TASK, AND NOTHING ELSE (#938).  The question needs the task's
 * identity, so the name may be any port on the task, its identity port
 * included -- which is all cap_server keeps of a task now.  It kept the full
 * task port, the task's memory and its port rights, of every task with a
 * manifest, for this comparison alone.
 */
kern_return_t
urmach_dma_region_owner(
	uint64_t		region_id,
	mach_port_name_t	task)
{
	task_t		t;
	unsigned int	i;
	kern_return_t	kr = KERN_INVALID_ARGUMENT;

	if (region_id == 0)
		return KERN_INVALID_ARGUMENT;

	t = port_name_to_task_right(task, URMACH_TASK_RIGHTS_IDENTITY);
	if (t == TASK_NULL)
		return KERN_INVALID_ARGUMENT;

	for (i = 0; i < DEVICE_MAX_DMA_REGIONS; i++)
		if (dma_region[i].kva != 0 && dma_region[i].id == region_id) {
			kr = dma_region[i].owner == t
			     ? KERN_SUCCESS : KERN_NO_ACCESS;
			break;
		}

	task_deallocate(t);
	return kr;
}

/*
 * #964: the driver's port, for bootstrap to give a driver in place of the
 * master port -- asked for on the master port alone, since it is the master
 * port's holder that decides who drives.  The same port every time.
 */
kern_return_t
ds_master_device_driver_port(
	ipc_port_t		master_port,
	ipc_port_t		*driver_port)
{
	kern_return_t	kr;

	kr = check_master_port(master_port);
	if (kr != KERN_SUCCESS)
		return kr;
	*driver_port = ipc_port_make_send(driver_device_port);
	return KERN_SUCCESS;
}

/*
 * device_framebuffer — the framebuffer the loader lit, inside a device the
 * caller has claimed (#499).
 *
 * 🔑 THE ANSWER IS A REGION AND AN OFFSET, NOT AN ADDRESS.  The framebuffer
 * the loader lit lies in a region of the display device, on QEMU's VGA as on
 * a GPU's aperture, and the kernel measured that device's regions when the
 * caller claimed it.  So the caller is told which region holds it and where
 * in it, maps the region with device_region_map(), and draws at the offset:
 * the same authority as any other region of its device, and no argument here
 * that could name somebody else's memory.
 *
 * ⚠️ WHOLLY INSIDE, OR NOT IN THIS DEVICE.  A framebuffer that ran past the
 * end of the region it starts in would be drawn partly into memory the
 * mapping does not cover, so the scanlines it has must fit, pitch times
 * height, before the region is named.  One that starts in no region of the
 * device is answered published but not in it, and the caller knows to look
 * at another display device.
 */
kern_return_t
ds_master_device_framebuffer(
	ipc_port_t		master_port,
	natural_t		bdf,
	device_framebuffer_t	*out)
{
	struct device_md_framebuffer	md;
	task_t				me = current_task();
	kern_return_t			kr;
	unsigned			i, n, r;
	uint64_t			fb_end;

	kr = check_driver_port(master_port);
	if (kr != KERN_SUCCESS)
		return kr;

	bzero((char *)out, sizeof(*out));

	urmach_rcu_read_lock();
	n = device_nclaims;
	for (i = 0; i < n; i++)
		if (device_claim[i].bdf == bdf)
			break;
	if (i == n || device_claim[i].task != me) {
		urmach_rcu_read_unlock();
		printf("device_framebuffer: %u:%u.%u is not this task's\n",
		       (unsigned)(bdf >> 8), (unsigned)((bdf >> 3) & 0x1F),
		       (unsigned)(bdf & 0x7));
		return KERN_NO_ACCESS;
	}

	if (!device_md_framebuffer(&md)) {
		urmach_rcu_read_unlock();
		return KERN_SUCCESS;		/* flags 0: none published */
	}

	out->flags      = DEVICE_FB_PUBLISHED;
	out->width      = md.width;
	out->height     = md.height;
	out->pitch      = md.pitch;
	out->bpp        = md.bpp;
	out->red_pos    = md.red_pos;
	out->red_size   = md.red_size;
	out->green_pos  = md.green_pos;
	out->green_size = md.green_size;
	out->blue_pos   = md.blue_pos;
	out->blue_size  = md.blue_size;

	fb_end = md.addr + (uint64_t)md.pitch * md.height;
	for (r = 0; r < device_claim[i].nregions; r++) {
		uint64_t base = device_claim[i].region[r].base;
		uint64_t size = device_claim[i].region[r].size;

		if (device_claim[i].region[r].is_io)
			continue;
		if (md.addr >= base && fb_end <= base + size) {
			out->flags  |= DEVICE_FB_IN_DEVICE;
			out->region  = r;
			out->offset  = md.addr - base;
			break;
		}
	}
	urmach_rcu_read_unlock();
	return KERN_SUCCESS;
}
