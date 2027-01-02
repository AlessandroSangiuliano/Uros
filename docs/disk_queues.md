# The queues of a disk

The disks of x86-64 are driven by chora, a task for each controller, which the HAL starts and
starts again (#773, #966). i386's are `block_device_server`'s, by messages.

A disk that one of chora's drivers serves is read and written by a queue (#965): two rings
of shared memory between the driver and each of its clients, and memory that the client has
lent to the disk. No message goes by for a request, and no physical address goes through a
client. The disk's partitions are served in the same way, by the same driver (#967).

What a client calls is `libblk` (`uros/src/lib/libblk`). What both sides are built with is
`blkq_types.h`, the rings' two descriptors, and `blkq.defs`, what is asked by message, once
each. A module of chora that drives a disk gives `driver_disk.h` a way to write a command
and is given the rest: `ahci_disks` and `virtio_disk` do.

## Disks, partitions, and their names

A driver publishes a port for each of its disks, and one for each partition that the disk's
table gives it, by names in the name server:

| Name | What it is | Of |
|---|---|---|
| `ahci_disks@00:05.0/1`, `ahci_disks@00:05.0/1/2` | its place: the driver, the disk, and the entry in the table | a disk, a partition |
| `serial:SERIAL`, `serial:SERIAL/2` | the disk's serial number, and the entry | a disk, a partition |
| `partuuid:ID` | the partition's identifier. In an MBR, the disk's signature and the entry, `1a2b3c4d-01` | a partition |
| `part:NAME` | the name that a GPT has for it | a partition |

The names say which partition it is, not in what order it was met: with a driver for each
controller, that would be whichever starts first. The driver reads the table and nothing that
is in a partition, so it knows no file system.

A name that two of one driver's have is neither's. Between two drivers the first has it, and
the second says so in the log: **who must not be mistaken goes by the identifier**, which is
also what the root is to be named by.

### The table

GPT, by its first copy, or by its second where the first does not hold, and MBR. A table that
does not hold gives no partition, and the log says what is wrong with it. An entry that lies
outside the disk or the table's own bounds is refused by itself, and of two that lie over each
other neither is served. Nothing is ever repaired or written: that is for who has the disk to
write.

What is on a disk may have been written by anybody, and the driver that reads it programs the
device's DMA. So the reader (`partitions.c`) is a function without state, allocation or calls
to any system, which `partitions_test` and `scripts/partitions-check.py` try on the build
machine: each thing that it compares wrong by itself, many tables made by chance, and beside
`sfdisk`.

The partitions of an MBR's extended one are not read.

### Who may write

1. **A partition is not a disk.** A disk is opened by a `RESOURCE_BLK_DEVICE` capability, and a
   partition by a `RESOURCE_VOLUME` one. A manifest that says any volume gives no disk.
2. **What is not ours is only read.** Uros's partitions are of a type of their own in a GPT,
   `7f12d6f7-a523-48bb-b52c-4902db1c0058`. To write one of any other, or any of an MBR's, the
   capability has `CAP_OP_VOLUME_OTHERS` beside `CAP_OP_VOLUME_WRITE`, and a manifest gives it
   by that partition's name: `required 15 name:partuuid:ID 0x7`. Without it the answer is
   `D_READ_ONLY`.
3. **One writer at a time.** Blocks that somebody has opened to write are opened to write by
   nobody else, by the partition or by its disk: `D_ALREADY_OPEN`. Anybody may read them
   meanwhile. So a disk is partitioned again once its partitions are unmounted.

Whoever opens blocks to write after somebody else has them once every write of that one is
over: the driver puts the message by until then, and answers it. A volume is closed and opened
again without being told that it is taken, and so is one whose server died and was started
again.

### When something changes

A table may have been written by whoever had the disk to write. The driver reads it again when
the last such window is over: a partition that is as it was keeps its port and its windows, one
that is not loses them, and names come and go with them.

A driver that dies is started again by the HAL and reads its tables again, so the same names
come back. Its clients' windows are gone, and `libblk` opens them again by name: see "When a
driver dies".

### What a boot has

`make-disk-x86_64.sh` makes three disks. The one that GRUB starts from keeps an MBR, where
GRUB's own code is, and an ext2 that GRUB reads: nothing of ours writes it. The two on the AHCI
controller have a GPT, and what is on them is asked for by name:

| Name | What it is |
|---|---|
| `part:uros-root` | `/`, which `ext_server` mounts by this name |
| `part:scratch` | nobody's file system: any test may write it |
| `part:disk2` | `/mnt/disk2` |

`bootstrap` drives no disk and holds no capability for one. What a list names and the bundle has
not is a file under `/mach_servers` of the root, read once `/` is mounted; if whoever was to
mount it dies first, the program is said to be missing and the list goes on. What `bootstrap`
answers to others, a module or a program, comes from the bundle alone: the thread that answers is
the one that whoever serves `/` may be asking.

A machine that keeps its log on a disk names one volume, `UROS_LOG_VOLUME`, `part:UROSLOG`
unless the build says otherwise, and no other partition of that machine is written, since none
is of Uros's type and one task has a line for that one by name (`make-baremetal-x86_64.sh
--log`).

## A window is a port, and a port is the permission

- `blkq_open()` on the port of a disk or of a partition, with a capability for one of its
  names, answers a **window**: a port of the driver's by which those blocks may be read,
  written, or both, as the capability says. That is the only time that a capability for them
  is shown. Who holds the window has them; who does not, has not.
- `blkq_narrow()` on a window answers another one: some of its blocks, for no more than it
  is for. It is a window like the first and can be handed on.
- A window made from another lives on without it. It ends when its last holder lets go of
  it, when whoever had it made withdraws it by its number (`blkq_withdraw()`), with all
  that was made from it, and when the capability that the disk was opened with is revoked.

The driver is the one that narrows, and it checks every request against its window. Whoever
gives out parts of what it has is therefore on nobody's way to the disk: it has windows made,
and hands them over. That is for a server of volumes that are made of several disks (#1234).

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

A controller without 64-bit addresses reaches 4 GiB. Where an IOMMU translates, it is given
addresses below that. Where nothing does, a buffer may lie past it, and then the request goes
through memory of the driver's that the disk reaches, a piece at a time, and the kernel carries
the bytes between that and the client's pages (`device_dma_copy_lent()`, #417). The driver says
so the first time.

## What fails

A request has an answer of its own, by name: past the window's end, not whole blocks, a
write of a window that is only read, no such buffer (`blkq_types.h` lists them).

After a fatal error an AHCI port drops everything that it was doing, and does not say whose
fault it was. So a request that failed beside others is asked again, alone, and what it is
answered then is its own. A client does not see another's errors.

A command that the disk was never seen to end leaves its slot and its memory to the disk
until the driver ends.

## When a driver dies

A program that uses a disk is not told that the driver of the disk has died. The HAL starts
another in its place, after 100 ms and twice as long for each death that comes soon after the
last, and gives up after five of those. `libblk` meanwhile:

1. finds its window ended, and waits for whoever else is at that queue to leave it;
2. waits for the name to be there again, **for as long as there is a driver to come**: the HAL
   says whether it has started one, is about to, or has given up, and the driver answers at its
   control port once its disks' names are out. No time ends the wait;
3. opens the volume by its name and with the same capability, and asks what it is. Its blocks,
   the disk's serial number and the identifier have to be those of before: a name leads to
   whoever has it, and what was meant for one partition is not written on another;
4. lends again every buffer that was lent;
5. and asks again, from the same memory, for what had not been answered.

A request may so be carried out twice. That is as good as once: nobody has been told that it is
over, so nobody has asked for anything that is to come after it.

A call fails with `KERN_TERMINATED` only where there is no driver to come: the HAL has given up,
or the driver was stopped on request. The next call looks again, so the disk is used again once
somebody starts the driver.

`driver_killed_test` (entry 91) kills the driver three times while a file and a partition on its
disks are written and another driver's disk is read. On a Ryzen 5 4600H under KVM, at four
processors, whoever writes waits 335, 443 and 645 ms at the longest, of which 100, 200 and 400
are the HAL's delays, and whoever reads the other disk 6.

What must not wait for `/` while its driver is dead is what it takes to start it: the HAL's loop,
which has the drivers' modules at hand, `bootstrap`'s thread that answers, the name server,
`cap_server`, and `exec_server` where it is given an image. The HAL reads the modules that are on
the root by a thread of their own, and keeps the bytes of each that it has started.

## A flush

Most disks say that a write is done when it is in their own cache, which a loss of power
empties. A flush asks the disk to write that out, and answers for the writes that were
answered before it was asked for, and for no others. `ext_server` ends a sync with one, and
an unmount with another after its last write; a sync whose flush fails says so. Its
write-back every five seconds asks for none.

`struct blkq_about`'s `keeps_writes` says whether the disk has such a cache. Where it has
none, a flush is answered without it.

## libblk

`blk_open_cap()` opens a disk or a partition by its name, asks for the capability that it
takes and shows it, and finds out which of two protocols its server speaks. Another system's
partition it opens to be read, which `blk_read_only()` says, unless the task's manifest lets it
write that one; `ext_server`, which writes what it mounts, does not mount it.

| | a queue | messages |
|---|---|---|
| who | chora's drivers, on x86-64 | `block_device_server`, on i386 |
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
- **A volume made of several disks.** A partition is a piece of one, and its driver serves it;
  a mirror is known to no driver, and wants a server above them (#1234).

## Where it is asked

`blkq_test` (GRUB entry 87, `run-x86_64.sh --queue-disks`) asks fifteen questions of an
AHCI controller's disks and of virtio's. Entry 88 (`--queue-root ahci` or `virtio`) boots
with `/` on such a disk and a second file system in a partition of another, a third whose disk
refuses to empty its cache, and a fourth that `ext_server` is not to mount. `volume_test`
(entry 89, `--volume-disks`) asks eleven questions of the partitions of six disks, and the host
compares afterwards what it was not to write. The checks above are taken out one at a time by
`ablations/965-*` and `ablations/967-*`.
