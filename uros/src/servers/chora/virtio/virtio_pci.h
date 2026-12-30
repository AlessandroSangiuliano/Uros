/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 */

/*
 * virtio_pci -- a virtio device on the PCI bus, over libdriver (#914).
 *
 * What every such device has alike: where its structures are, the reset and the
 * agreement on features, its one interrupt, and its split virtqueues.  What the
 * device is for is its driver's: virtio_blk here, a network card's in #978.
 *
 * The modern interface alone, written from VIRTIO 1.4, Committee Specification 01
 * (8 April 2026), whose sections are named where they decide.  The legacy one is
 * in I/O ports, which libdriver maps to nobody.
 */

#ifndef _VIRTIO_PCI_H_
#define _VIRTIO_PCI_H_

#include "libdriver.h"

/* Feature bits that are no device's own (§6). */
#define VIRTIO_F_INDIRECT_DESC		((uint64_t)1 << 28)
#define VIRTIO_F_VERSION_1		((uint64_t)1 << 32)
#define VIRTIO_F_ACCESS_PLATFORM	((uint64_t)1 << 33)

struct virtio_pci {
	struct driver		*d;
	struct {
		volatile uint8_t *va;
		vm_size_t	size;
	}			bar[6];		/* those with a structure in */
	volatile uint8_t	*common, *notify, *isr, *config;
	uint32_t		notify_bytes, config_bytes;
	uint32_t		notify_multiplier;
	uint64_t		features;	/* agreed on */
	uint32_t		command;	/* PCI_COMMAND as it was found, */
	int			commanded;	/* once it is written */
	void			(*rang)(void *arg);
	void			*arg;
};

/*
 * The device taken: reset, its features agreed on, of `wanted' those that it
 * offers, and its interrupt given to `rang', which is called on a thread of its
 * own.  VERSION_1 is wanted of all of them, and ACCESS_PLATFORM taken where it is
 * offered (§6.1); where it is not, the memory that libdriver has for the device from
 * here on is at physical addresses (#978).  1, and the device waits for its queues;
 * or -1, said, and nothing that was asked for is kept.
 */
int		virtio_open(struct virtio_pci *v, struct driver *d,
			    uint64_t wanted, void (*rang)(void *arg), void *arg);

/* The device works from here on: its queues are started, and none after this. */
void		virtio_ready(struct virtio_pci *v);

/*
 * The device reset, which stops it from reading or writing any memory (§3.3.1).
 * 0 when it does not come out of it: then what it was given is not to go back.
 */
int		virtio_reset(struct virtio_pci *v);

/* And let go of, with what virtio_open() asked for. */
void		virtio_close(struct virtio_pci *v);

/* The device's own configuration, little-endian and `at' bytes in: each field by an
 * access of its own width (§4.1.3.1), zero past the end.  virtio_config_read() is
 * for one of `bytes' bytes, read again while the device changes it. */
uint16_t	virtio_config16(const struct virtio_pci *v, unsigned int at);
uint32_t	virtio_config32(const struct virtio_pci *v, unsigned int at);
uint64_t	virtio_config64(const struct virtio_pci *v, unsigned int at);
void		virtio_config_read(const struct virtio_pci *v, unsigned int at,
				   uint8_t *to, unsigned int bytes);

/* ---- split virtqueues (§2.7) ---- */

struct virtq_desc {
	uint64_t	addr;
	uint32_t	len;
	uint16_t	flags;
	uint16_t	next;
};
#define VIRTQ_DESC_F_NEXT		1
#define VIRTQ_DESC_F_WRITE		2	/* the device writes it */
#define VIRTQ_DESC_F_INDIRECT		4

struct virtq_avail {
	uint16_t	flags;
	uint16_t	idx;
	uint16_t	ring[];
};
#define VIRTQ_AVAIL_F_NO_INTERRUPT	1

struct virtq_used_elem {
	uint32_t	id;
	uint32_t	len;
};

struct virtq_used {
	uint16_t		flags;
	uint16_t		idx;
	struct virtq_used_elem	ring[];
};
#define VIRTQ_USED_F_NO_NOTIFY		1

struct virtio_queue {
	unsigned int			index;
	unsigned int			size;	/* a power of two */
	struct virtq_desc		*desc;
	volatile struct virtq_avail	*avail;
	volatile struct virtq_used	*used;
	volatile uint16_t		*bell;
	uint16_t			given;	/* avail->idx, as we have it */
	uint16_t			seen;	/* used->idx, as far as looked */
};

/* The size of the device's queue `index' at the most, 0 for one it has not. */
unsigned int	virtio_queue_most(struct virtio_pci *v, unsigned int index);

/* The memory that one of `size' takes, on 16 bytes. */
vm_size_t	virtio_queue_bytes(unsigned int size);

/*
 * Queue `index', of `size', in that much zeroed memory: `va' for this task, `at'
 * for the device.  0 when the device does not take it, said.
 */
int		virtio_queue_start(struct virtio_pci *v, struct virtio_queue *q,
				   unsigned int index, unsigned int size,
				   void *va, uint64_t at);

/* The chain that begins at descriptor `head' given to the device, which is told. */
void		virtio_queue_give(struct virtio_queue *q, uint16_t head);

/* Or the two apart, for many: each put where it finds it, and it told once.  Before
 * virtio_ready() they are put, and it is not told (§3.1.1). */
void		virtio_queue_put(struct virtio_queue *q, uint16_t head);
void		virtio_queue_tell(struct virtio_queue *q);

/* 1, with the head of a chain that the device is done with and how many bytes it
 * says that it wrote there; 0 for no more, and for a queue that is not started.
 * Both are its word, and no more. */
int		virtio_queue_done(struct virtio_queue *q, uint32_t *head,
				  uint32_t *bytes);

/* For a test: no interrupt asked for as chains are done with, or again one. */
void		virtio_queue_hold(struct virtio_queue *q, int held);

#endif /* _VIRTIO_PCI_H_ */
