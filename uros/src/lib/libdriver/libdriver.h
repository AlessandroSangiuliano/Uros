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
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.
 */

/*
 * libdriver -- what a module of chora is written against (#963, #773).
 *
 * chora is one program for every device: it is started on one device, claims
 * it, loads the module that drives it and hands the module a `struct driver'.
 * The module does the rest through these calls -- the device's configuration
 * space, its regions mapped, its interrupt delivered to a handler on a thread
 * of its own, its DMA buffers (#978) -- and says what it does with
 * driver_log(), under the task's name, which is the device's.
 *
 * The module is a shared object loaded into chora, and resolves these names
 * against chora's own symbols, so it links against nothing.
 */

#ifndef _LIBDRIVER_H_
#define _LIBDRIVER_H_

#include <mach.h>
#include <pthread.h>		/* struct driver_commands' lock (#914) */
#include <stdint.h>
#include <mach/task_name.h>	/* URMACH_TASK_NAME_MAX */
#include <mach/cap_types.h>	/* struct uros_cap */
#include <device/framebuffer.h>	/* struct device_framebuffer (#499) */

/*
 * The name a driver's task is given, MODULE@BB:DD.F (#963, #964), and the
 * room it leaves a module's name: the kernel keeps a task's name to
 * URMACH_TASK_NAME_MAX with its terminator.  One place, so that the HAL, which
 * refuses a module no chora could name its task after, counts as chora does.
 */
#define DRIVER_TASK_NAME_FMT	"%s@%02x:%02x.%x"
#define DRIVER_MODULE_NAME_MAX	(URMACH_TASK_NAME_MAX - sizeof "@BB:DD.F")

/*
 * What the module has had of the calls below and has not given back (#914).  A
 * module that refuses its device gives back all of it, on whichever way out it
 * takes: chora asks, and says WRONG of one that did not.  Nothing would show it
 * otherwise, the kernel taking back what a task had as it dies.
 */
struct driver_held {
	unsigned int	regions;	/* driver_map_region() */
	unsigned int	buffers;	/* driver_dma_alloc() */
	unsigned int	interrupts;	/* driver_interrupt() */
};

/*
 * The device a chora drives.  Filled by driver_open(), read by the module;
 * the interrupt half is driver_interrupt()'s.
 */
struct driver {
	char		name[URMACH_TASK_NAME_MAX];	/* module@bb:dd.f */
	unsigned int	bus, slot, func;
	natural_t	bdf;			/* bus << 8 | slot << 3 | func */
	uint32_t	vendor_device;		/* PCI 0x00, as the HAL read it */
	uint32_t	class_rev;		/* PCI 0x08, as the HAL read it */
	mach_port_t	master_device;
	struct uros_cap	token;			/* the capability the claim rests on */

	uint64_t	dma_reach;		/* driver_dma_reach()'s; all ones */

	mach_port_t	irq_port;		/* MACH_PORT_NULL: none asked for */
	natural_t	irq_slot;		/* what device_intr_enable() takes */
	int		irq_message;		/* 1: a message; 0: the INTx line */
	void	      (*irq_handler)(struct driver *, void *);
	void	       *irq_arg;
	pthread_t	irq_thread;
	int		irq_ends;		/* driver_interrupt_end() was called */

	struct driver_held	held;
	unsigned int	refuse;			/* driver_refuse()'s, or 0 */

	/* #970: the ports chora's control thread serves; NULL until it does */
	mach_port_t	serve_set;

	/* #965: what clients have lent the device (driver_lent_take()) */
	pthread_mutex_t		lent_lock;	/* the two below, and all in them */
	struct driver_lent	*lent;
	mach_port_t		lent_port;	/* the kernel asks here of one that goes */
};

/*
 * chora's half: open `bdf' for `module' -- name this task module@bb:dd.f,
 * take the master device port from bootstrap, ask the HAL what the device is,
 * ask this task's capability port for it, and claim it.  0 when the device is
 * claimed, and the claim said; -1 with a line saying which step refused.
 */
int		driver_open(struct driver *d, const char *module, natural_t bdf);

/*
 * Milliseconds since the machine started, by a clock that is never set and never goes
 * back (#1227): what a wait is measured by.  -1 where it does not answer.
 */
int64_t		driver_now_ms(void);

/* A line under the task's name: "module@bb:dd.f: ...". */
void		driver_log(const struct driver *d, const char *fmt, ...)
			__attribute__((format(printf, 2, 3)));

/* What a device says of itself, `s', made fit for a line of the log and for a name: a
 * character that no terminal prints is a '?'. */
void		driver_text(char *s);

/* The claimed device's configuration space, a 32-bit register at `reg'. */
kern_return_t	driver_config_read(const struct driver *d, unsigned int reg,
				   uint32_t *value);
kern_return_t	driver_config_write(const struct driver *d, unsigned int reg,
				    uint32_t value);

/*
 * The device's registers decoded, and its bus mastering off, or on.  A refusal is
 * said.
 *
 * 🔴 OFF, THE DEVICE RESET, AND ONLY THEN ON (#1216).  One that was stopped with its
 * last driver's claim has that one's addresses still, and goes on with them once it is
 * let at memory again: what is there by now is somebody else's.  driver_interrupt()
 * turns it on as well, where the device has a message.
 */
kern_return_t	driver_bus_master(const struct driver *d, int on);

/*
 * Map the device's region `index' -- its position among the regions the
 * device decodes, not a BAR slot -- into this task.  The kernel says where
 * and how wide; an I/O region is refused, since it is not memory.  *va is the
 * region's first byte.  driver_unmap_region() takes back what this gave.
 */
kern_return_t	driver_map_region(struct driver *d, unsigned int index,
				  volatile void **va, vm_size_t *size);
kern_return_t	driver_unmap_region(struct driver *d, volatile void *va,
				    vm_size_t size);

/*
 * The same, by BAR slot, 0 to 5, which is how a specification or the device itself
 * names a region (#978): the kernel says which one it is.
 */
kern_return_t	driver_map_bar(struct driver *d, unsigned int bar,
			       volatile void **va, vm_size_t *size);

/*
 * The framebuffer the loader lit, if it lies in this device (#499, #970):
 * device_framebuffer() for the device chora claimed.  fb->flags says whether the
 * kernel publishes one and whether it is in this device; when it is,
 * driver_map_region(d, fb->region, ...) maps the region and the framebuffer
 * starts fb->offset bytes in.  Mapping it is what makes the kernel's console
 * step back from it, and the last mapping gone gives the screen back.
 */
kern_return_t	driver_framebuffer(const struct driver *d,
				   struct device_framebuffer *fb);

/*
 * Deliver the device's interrupt to `handler', on a thread of its own: a
 * message where the device has one -- entry 0 of its MSI-X table, or its plain
 * MSI where it has no table (#977) -- and its INTx line otherwise.
 * After each call of the handler a line is unmasked, so the handler must have
 * quieted the device by then -- a level-triggered line still asserted would ring
 * again at once.  d->irq_message says whether it got a message,
 * and a module that routes the device's causes to an entry needs to know.
 * Which kind of message is the kernel's to choose (device_master.defs).
 */
kern_return_t	driver_interrupt(struct driver *d,
				 void (*handler)(struct driver *, void *),
				 void *arg);

/*
 * Give it back: none is delivered after this, and the handler is not running
 * when it returns, nor will be.  Not for the handler to call.  Nothing where
 * there was none.
 */
void		driver_interrupt_end(struct driver *d);

/*
 * #914: the commands that a device was given and is not done with.
 *
 * A device is given a command and left to it, and raises its interrupt when one
 * is over; which one is read off the device.  A module keeps them here, each
 * under the number that the device knows it by: a slot of an AHCI port, a chain
 * of a virtqueue.  Whoever gives one sleeps until it is over and holds no
 * processor, and nobody asks the device in a loop: it is asked once for each
 * interrupt, by the handler.
 *
 *	slot = driver_command_begin(q);		(slept for while all are taken)
 *	  ... the command written where the device reads number `slot' ...
 *	driver_command_give(q, slot);
 *	kr = driver_command_wait(q, slot, ms);
 *	driver_command_end(q, slot);
 *
 * and in the handler, the device quieted: driver_commands_look(q).
 *
 * 🔑 A COMMAND HAS UNTIL ITS DEADLINE, BY THE CLOCK, and not so many looks.  At
 * the deadline the device is asked once more, since what was lost may be the
 * interrupt and not the command: one that is over is carried out all the same,
 * and that its interrupt never came is said.  One that is not is the device's
 * still.  It may write in that command's memory whenever it likes, so the slot
 * is given to nobody again, and the caller keeps the memory.
 *
 * 🔑 OR NOBODY SLEEPS FOR IT (#965), and one thread has as many under way as the
 * device holds:
 *
 *	number = driver_command_send(q, slot, over, its);
 *
 * in place of give(), wait() and end().  over(its, slot, kr, beside) is called when
 * the command is over, once, by the thread that saw it, which is the interrupt's in
 * nearly every case: it reads what the device left of the command, ends the slot, and
 * sleeps for nothing.  The deadline is the sender's to look after, with
 * driver_command_late().
 */
#define DRIVER_COMMANDS_MAX	64

/*
 * `kr' as driver_command_wait() answers.  `beside': how many others failed in the same
 * look, any of which may be the one that this one failed for: after some errors a device
 * carries out none of what it had.
 */
typedef void driver_command_over_t(void *its, unsigned int slot, kern_return_t kr,
				   unsigned int beside);

struct driver_commands_ops {
	/* Tell the device of the command written under `slot'. */
	void		(*give)(void *arg, unsigned int slot);
	/*
	 * Ask the device, once, which of the commands in `given' it is done
	 * with, a bit each; and of those, in *failed, which it did not carry
	 * out.  Never called while a command is being given, so that one the
	 * device has not heard of yet is not taken for one it has finished.
	 */
	uint64_t	(*over)(void *arg, uint64_t given, uint64_t *failed);
};

/* What became of them, for whoever measures a driver; read at rest. */
struct driver_commands_count {
	uint32_t	given;
	uint32_t	looks;		/* times the device was asked */
	uint32_t	at_deadline;	/* over, and no interrupt had said so */
	uint32_t	late;		/* not over by their deadline */
};

struct driver_commands {
	struct driver				*d;
	const struct driver_commands_ops	*ops;
	void					*arg;
	unsigned int				n;
	pthread_mutex_t				lock;	/* what follows */
	uint64_t				given;	/* the device's, a bit each */
	uint64_t				lost;	/* its for good */
	unsigned int				taken;	/* slots that are not free */
	int					alone;	/* one is, or waits to be, */
	unsigned int				only;	/* its slot and 1, once it is */
	unsigned int				state[DRIVER_COMMANDS_MAX];
	struct {
		driver_command_over_t	*over;	/* NULL: somebody sleeps for it */
		void			*its;
		uint32_t		number;
	}					sent[DRIVER_COMMANDS_MAX];
	uint32_t				number;	/* the last one's */
	unsigned int				freed;	/* slept on for a slot */
	struct driver_commands_count		count;
};

/* `n' slots, 1 to DRIVER_COMMANDS_MAX, numbered from 0. */
kern_return_t	driver_commands_init(struct driver_commands *q, struct driver *d,
				     const struct driver_commands_ops *ops,
				     void *arg, unsigned int n);

/* The end of them, once nobody gives one and nothing looks at them any more. */
void		driver_commands_end(struct driver_commands *q);

/*
 * It holds `n' from now on, no more than it was said to: a disk says how many it
 * holds in the answer to a first command.  Called with none under way.
 */
void		driver_commands_depth(struct driver_commands *q, unsigned int n);

/*
 * A slot, this thread's until driver_command_end(): slept for while every one is
 * taken, which is how a device's depth holds its callers back.  -1 when none
 * will ever be free, all of them lost to commands that never ended.
 */
int		driver_command_begin(struct driver_commands *q);
void		driver_command_give(struct driver_commands *q, unsigned int slot);

/*
 * #965: the same for whoever has sent some, whose deadlines nobody else looks after while
 * it sleeps here: slept for `ms' at the most, and DRIVER_COMMAND_NOT_YET then.  With
 * `alone' it is a slot to give one command from with nothing else under way, and nothing
 * given until its driver_command_end(); what is lost is not waited for.  *kept, 0 before
 * the first call, says between one and the next that the others are held back already: it
 * is called until it answers otherwise.
 */
#define DRIVER_COMMAND_NOT_YET	(-2)

int		driver_command_begin_within(struct driver_commands *q, int alone,
					    unsigned int ms, int *kept);

/*
 * Sleep until the command in `slot' is over, `ms' at the most.  KERN_SUCCESS:
 * carried out.  KERN_FAILURE: over, and the device says that it was not.
 * KERN_OPERATION_TIMED_OUT: the device is not done with it.
 */
kern_return_t	driver_command_wait(struct driver_commands *q, unsigned int slot,
				    unsigned int ms);
void		driver_command_end(struct driver_commands *q, unsigned int slot);

/* #965: give it, and have over() called when it is over.  Its number, which no other
 * command has. */
uint32_t	driver_command_send(struct driver_commands *q, unsigned int slot,
				    driver_command_over_t *over, void *its);

/*
 * The one that was sent from `slot' under `number' has had its time: the device is asked
 * once more, and over() is called for what is over by now, that one among them; or for
 * that one alone, with KERN_OPERATION_TIMED_OUT, and its slot and its memory are the
 * device's for good.  Nothing where it was over already.
 */
void		driver_command_late(struct driver_commands *q, unsigned int slot,
				    uint32_t number);

/* From the interrupt's handler: whose commands are over are woken, or told. */
void		driver_commands_look(struct driver_commands *q);

/*
 * A DMA buffer of the device's (#978): physically contiguous, mapped in this
 * task, and the address the DEVICE must be given, which is not that mapping.
 * Where the machine confines the device it is an IOVA, a number that means
 * something only in the device's own domain; elsewhere the physical address.
 * The module needs to know neither, only to give the device this one
 * (device_dma_alloc's contract, device_master.defs).
 *
 * ⚠️ The device reaches it only as a bus master, bit 2 of its command
 * register: the kernel sets it where it arms the device's MSI or MSI-X
 * (pci_msi.c, pci_msix.c), and a module on an INTx line sets it itself, with
 * driver_bus_master().
 */
struct driver_dma {
	volatile void	*va;		/* this task's mapping */
	vm_size_t	size;
	uint64_t	device_addr;	/* what the device is programmed with */
	vm_address_t	kva;		/* the kernel's, which device_dma_free takes */
};

/*
 * How far the device's DMA reaches, the highest address it can use, inclusive
 * (#417): its DMA mask, as Linux's dma_set_mask() takes it.  The kernel places
 * every address it gives the device from then on below it -- the buffers of
 * driver_dma_alloc(), and the pages other servers lend the device -- an IOVA
 * placed below it where the machine translates, memory taken below it where
 * it does not.  A device whose DMA has fewer bits than the machine's says so
 * before its first buffer: AHCI without S64A, QEMU's edu at its default 28.
 * Until then it reaches everything.
 */
kern_return_t	driver_dma_reach(struct driver *d, uint64_t reach);

/*
 * The device takes physical addresses and no others (#978): a virtio one does that
 * does not offer to go by the platform's.  Said before its first buffer, every time
 * that it is opened.  Such a device may go round the IOMMU, so KERN_NO_ACCESS for a
 * driver that the policy does not trust with what nothing confines
 * (device_dma_identity in device_master.defs, #1216).
 */
kern_return_t	driver_dma_physical(struct driver *d);

/*
 * A buffer of `size' bytes for the device, zeroed, within its reach.  One the
 * kernel placed beyond the reach declared is given back and refused, said:
 * that is the kernel's promise broken, and a device would cut the address.
 */
kern_return_t	driver_dma_alloc(struct driver *d, vm_size_t size,
				 struct driver_dma *out);

/*
 * Give it back: this task's mapping, then the buffer.  The device must have
 * stopped using it: what it writes after this lands in memory the kernel may
 * have given to someone else, or in nothing.  A refusal of the kernel's is
 * said, since the buffer then stays allocated.
 */
void		driver_dma_free(struct driver *d, struct driver_dma *dma);

/*
 * Or leave it to the device, which may write in it still: after a command that
 * never ended, or a device that would not stop.  It is mapped and allocated until
 * the task ends and the claim with it, when the kernel stops the device first; and
 * it is no longer something that the module forgot.
 */
void		driver_dma_leave(struct driver *d, struct driver_dma *dma);

/*
 * For a test of a module's ways out (#914): the `n'-th thing it asks for from now
 * on, a region, a buffer or the interrupt, is refused, as if there were none left;
 * 0 for no refusal.  Answers how far away the one set before still was, 0 when it
 * was made: so a test refuses the first, then the second, until what it calls
 * comes to its end without reaching the one refused.
 */
unsigned int	driver_refuse(struct driver *d, unsigned int n);

/*
 * What the kernel knows of the device's refused DMA (#599): a reading, which
 * means something only against an earlier one.  Where the machine confines
 * the device, an address it was never granted is refused and counted; where
 * nothing confines it, nothing is refused, and no reading can say a transfer
 * was not.
 */
struct driver_dma_faults {
	int		confined;	/* 0: nothing confines the device */
	natural_t	count;		/* refusals since boot, modulo 2^32 */
	uint64_t	address;	/* the last refused */
	natural_t	lost;		/* times refusals may have gone uncounted */
	natural_t	undrained;	/* of `count', what this reading itself took
					 * out of the engines: nobody had before */
};

kern_return_t	driver_dma_faults(const struct driver *d,
				  struct driver_dma_faults *now);

/*
 * Between two readings, device_master.defs' verdict: REFUSED where `count'
 * moved, UNKNOWN where only `lost' did, NOT_REFUSED where neither, and
 * NOT_CONFINED where the later reading says nothing confines the device.
 */
enum driver_dma_verdict {
	DRIVER_DMA_NOT_CONFINED,
	DRIVER_DMA_NOT_REFUSED,
	DRIVER_DMA_REFUSED,
	DRIVER_DMA_UNKNOWN
};

enum driver_dma_verdict	driver_dma_verdict(
				const struct driver_dma_faults *before,
				const struct driver_dma_faults *after);

/*
 * #970: the module's own clients.
 *
 * chora serves its control port, MODULE@BB:DD.F, on its first thread: its own
 * routines (chora.defs) first, then the module's, through the module's serve()
 * (chora_module.h).  Every request comes with its sender's identity in its
 * trailer, which urmach_msg_sender() reads (<mach/urmach_identity.h>).  These
 * are what a module needs to give a client something of its own: a port served
 * beside the control port that says when the client lets it go, the memory the
 * client lends, and a check of the capability it shows.
 */

/*
 * A port for a client: a receive right of the module's, served on the control
 * thread beside the control port, so that its requests reach serve(); and word
 * when the last send right to it goes -- the client's death included -- as a
 * MACH_NOTIFY_NO_SENDERS on the port itself, which reaches serve() as well.
 * The module gives the client its send right, in a reply (make-send).
 * KERN_FAILURE before chora serves anything.
 */
kern_return_t	driver_client_port(struct driver *d, mach_port_t *port);

/* The end of one: the receive right destroyed, and out of the set with it. */
void		driver_client_port_end(struct driver *d, mach_port_t port);

/*
 * Map, read-only and anywhere in this task, the first `size' bytes of memory a
 * client lent through a memory entry (#911).  KERN_INVALID_ARGUMENT for a port
 * that is no memory entry, or one that names fewer bytes: the host is asked,
 * and nothing is sent to the port.  The caller keeps the entry's right, and
 * deallocates it when done with it.
 */
kern_return_t	driver_map_lent(struct driver *d, mach_port_t entry,
				vm_size_t size, const volatile void **va);
void		driver_unmap_lent(struct driver *d, const volatile void *va,
				  vm_size_t size);

/*
 * Whether `sender', a request's sender as urmach_msg_sender() reads it, holds
 * `cap' for `op' on this device: a capability of `type' whose resource is the
 * device's bdf, issued to that task (#747).  KERN_SUCCESS or the refusal.
 */
kern_return_t	driver_client_holds(const struct driver *d,
				    const struct uros_cap *cap,
				    uint64_t sender, uint32_t type,
				    uint64_t op);

/*
 * ── A buffer that a client lends the device (#965) ───────────────────
 *
 * A client that has memory for a device to reach -- pages of
 * device_dma_alloc_sg() -- derives a capability for them (RESOURCE_DMA_BUFFER) to this
 * task, and hands it over, once.  After that it says no address: it names the loan, a
 * place in it and how many bytes, and driver_lent_begin() says where that is for the
 * device.
 *
 * 🔴 EACH TRANSFER IS COUNTED, from driver_lent_begin() to driver_lent_end().  The owner
 * may free the buffer, or die, at any time.  Where no engine takes it away from the
 * device then, the kernel keeps its memory and asks this task (#1196), and the answer is
 * given when the count of that buffer is at none, whatever else the device is doing.  So
 * a transfer that the device was never seen to end has no end: driver_lent_end() is not
 * called for a command that is lost, and the memory stays with nobody until the device
 * is stopped with the claim.
 *
 * And the capability has to hold through a transfer, not only before it: an engine
 * refuses the device what was withdrawn, and a device may say all the same that it is
 * done (#537).  driver_lent_end() says whether it did.
 *
 * take() from chora's control thread, which a module's serve() is on; the others from any.
 */
struct driver_lent;

/* A part of what a command moves, as the device is told of it. */
struct driver_segment {
	uint64_t	at;		/* the device's address */
	uint32_t	bytes;
	uint32_t	pad;
};

/* The loan that `cap' is, or the kernel's refusal of it.  Held by who took it. */
kern_return_t	driver_lent_take(struct driver *d, const struct uros_cap *cap,
				 struct driver_lent **b);
uint64_t	driver_lent_bytes(const struct driver_lent *b);

/*
 * Held once more, until a driver_lent_drop() of its own: for a request that was found to
 * name it, and has not begun.  Its client may take it back in between, and what is held by
 * nobody and has nothing under way is there no longer.
 */
void		driver_lent_hold(struct driver *d, struct driver_lent *b);

/*
 * `bytes' of it from `offset' on are the device's to move, `op' being what it does to
 * them: CAP_OP_DMA_DEVICE_READ or CAP_OP_DMA_DEVICE_WRITE.  Where they are, in no more
 * than *segments parts, and how many those are.  KERN_INVALID_ARGUMENT for any past its
 * end; KERN_PROTECTION_FAILURE for what the capability does not let; KERN_INVALID_ADDRESS
 * for one that is going; a CAP_ERR_* where it was withdrawn; KERN_RESOURCE_SHORTAGE for
 * a page that the device does not reach (driver_lent_carry()), or too many parts.
 * Refused, nothing is counted.
 */
kern_return_t	driver_lent_begin(struct driver *d, struct driver_lent *b,
				  uint64_t op, uint64_t offset, uint32_t bytes,
				  struct driver_segment *seg,
				  unsigned int *segments);

/* The device was seen to be done with one.  KERN_SUCCESS if the capability held. */
kern_return_t	driver_lent_end(struct driver *d, struct driver_lent *b);

/*
 * What the device would have moved, moved by the kernel: `bytes' from `offset' on, to this
 * task's memory at `at', or with `into' from there into the buffer (device_dma_copy_lent(),
 * #417).  For a page past the device's reach: the device is given `at', which it reaches.
 * By the capability that the buffer was lent on, and so refused where a transfer would be.
 */
kern_return_t	driver_lent_carry(struct driver *d, struct driver_lent *b, int into,
				  uint64_t offset, uint32_t bytes, vm_address_t at);

/* Let go of by one that held it: the client takes it back, or is gone, or a request is
 * over.  What is under way in it is waited for, and by nobody: whichever comes last, this
 * or driver_lent_end(), finishes it. */
void		driver_lent_drop(struct driver *d, struct driver_lent *b);

/* chora's: whether `in' is the kernel's word that a loan is going, and it is seen to. */
int		driver_lent_rang(struct driver *d, const mach_msg_header_t *in);

#endif /* _LIBDRIVER_H_ */
