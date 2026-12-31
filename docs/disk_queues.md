# The queues of a disk

A disk that one of chora's drivers serves is read and written by a queue (#965): two rings
of shared memory between the driver and each of its clients, and memory that the client has
lent to the disk. No message goes by for a request, and no physical address goes through a
client.

What a client calls is `libblk` (`uros/src/lib/libblk`). What both sides are built with is
`blkq_types.h`, the rings' two descriptors, and `blkq.defs`, what is asked by message, once
each. A module of chora that drives a disk gives `driver_disk.h` a way to write a command
and is given the rest: `ahci_disks` and `virtio_disk` do.

## A window is a port, and a port is the permission

A driver publishes a port for each of its disks, by two names: its task's and the disk's
number, `ahci_disks@00:05.0/1`, and `serial:` and the disk's serial number.

- `blkq_open()` on that port, with a `RESOURCE_BLK_DEVICE` capability for either name,
  answers a **window**: a port of the driver's by which the whole disk may be read,
  written, or both, as the capability says. That is the only time that a capability for the
  disk is shown. Who holds the window has the disk; who does not, has not.
- `blkq_narrow()` on a window answers another one: some of its blocks, for no more than it
  is for. It is a window like the first and can be handed on.
- A window made from another lives on without it. It ends when its last holder lets go of
  it, when whoever had it made withdraws it by its number (`blkq_withdraw()`), with all
  that was made from it, and when the capability that the disk was opened with is revoked.

The driver is the one that narrows, and it checks every request against its window. A
server that gives out partitions (#967) is therefore on nobody's way to the disk: it has
windows made, and hands them over.

## A request

`blkq_queue()` answers a window's two rings, FLIPC v2's isolated ones (`flipc2.md`): the
client writes the ring of requests and reads that of answers, and can write nothing else of
either. A request is one descriptor:

| | |
|---|---|
| what | read, write or flush |
| first block | counted from the window's first |
| buffer, and a place in it | the buffer by its number |
| how many bytes | whole blocks |
| cookie | the client's word, which the answer brings back |

The driver copies a descriptor before it looks at it, since the client can write there all
the while. Requests are carried out, and answered, in any order.

**The depth is the backpressure.** A window has as many requests at a time as it was given,
at most 64, and one is the client's until it has taken its answer off the ring. The driver
has a record and a place on the ring of answers for each of them, so it waits for no client.
One that has more than its depth has broken the only rule there is, and its window ends: who
waits for an answer there is told `KERN_TERMINATED`, and nobody waits for good.

**Nobody looks at anything in a loop.** Each window has a thread of its own in the driver,
which sleeps on the ring of requests. Requests that are submitted together wake it once.
The thread that takes the disk's interrupt writes the answers. A command has a deadline by
the clock, and at the deadline the disk is asked once more (#914).

## The memory

`blkq_lend()` lends the window a buffer of `device_dma_alloc_sg()`, by a capability for it
(`RESOURCE_DMA_BUFFER`) derived for the driver's task. The driver shows it to the kernel
once, for the whole buffer, and the client calls it by a number from then on.

The driver counts what the disk has under way in each buffer. An owner may free one at any
time, or die: its pages are nobody's until the driver has said to the kernel that the disk
is done with *that* buffer (#1196), whatever else the disk is doing. On a machine whose
IOMMU isolates the disk they are taken from the disk at once as well; but a hypervisor's
disk may have looked its addresses up by then, and write when it gets to it.

A buffer that the client takes back, and every one that a queue has as it is closed, is the
disk's no more: `libblk` revokes the capability that it had asked for, and the driver's, which
is a child of it, goes with it. On a machine that isolates the disk so does what the disk could
reach.

`libblk` lends pages of its own for memory that was not lent: such a request goes by a copy.

## What fails

A request has an answer of its own, by name: past the window's end, not whole blocks, a
write of a window that is only read, no such buffer (`blkq_types.h` lists them).

After a fatal error an AHCI port drops everything that it was doing, and does not say whose
fault it was. So a request that failed beside others is asked again, alone, and what it is
answered then is its own. A client does not see another's errors.

A command that the disk was never seen to end leaves its slot and its memory to the disk
until the driver ends.

## A flush

Most disks say that a write is done when it is in their own cache, which a loss of power
empties. A flush asks the disk to write that out, and answers for the writes that were
answered before it was asked for, and for no others. `ext_server` ends a sync with one, and
an unmount with another after its last write; a sync whose flush fails says so. Its
write-back every five seconds asks for none.

`struct blkq_about`'s `keeps_writes` says whether the disk has such a cache. Where it has
none, a flush is answered without it.

## libblk

`blk_open_cap()` opens a disk by its name, asks for the capability and shows it, and finds
out which of two protocols its server speaks.

| | a queue | messages |
|---|---|---|
| who | chora's drivers | `block_device_server`: the boot's disks (until #966), and i386 |
| `blk_lend()` | `blkq_lend()` | `device_register_dma()` |
| `blk_move()`, many pieces | all under way together | one message after another, pieces in a row on the disk in one |
| `blk_flush()` | asks the disk | nothing: that protocol has none |

`blk_queue.h` is the queue by itself, for who wants to submit and wait by hand:
`blk_submit()`, `blk_wait()`, `blk_done()`; and `blk_carry_out()`, for who has nothing else to
do until its requests are over. That one wakes the driver by going to sleep, so that the
processor goes from the client straight to the window's thread.

`ext_server`'s page cache is lent to the disk whole. A sync gives the disk up to 64 dirty
blocks at a time from where they lie, and reading ahead has it fill up to 32 slots of the
cache, wherever on the disk the file's blocks are.

## What this is not

- **The device's own queue.** A client that writes an NVMe disk's queue by itself has no
  driver to check its requests, so it is only for who has the whole disk, and it reaches
  all that the device reaches (#623).
- **Partitions.** A driver has whole disks (#967).

## Where it is asked

`blkq_test` (GRUB entry 87, `run-x86_64.sh --queue-disks`) asks fifteen questions of an
AHCI controller's disks and of virtio's. Entry 88 (`--queue-root ahci` or `virtio`) boots
with `/` and a second file system on such disks, one of either kind, and a third whose disk
refuses to empty its cache. The checks above are taken out one at a time by
`ablations/965-*`.
