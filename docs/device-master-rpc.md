# Device Master RPC Interface

Kernel primitives for userspace drivers. All RPCs are sent to the
`master_device_port` (privileged — only the bootstrap server and
tasks it delegates to may hold a send right).

MIG subsystem `device_master`, base ID **2900**.

Source files:
- `uros/src/mach_kernel/device/device_master.defs` — MIG definitions
- `uros/src/mach_kernel/device/device_master.c` — kernel implementation
- `uros/src/mach_kernel/device/device_master.h` — kernel header

## PCI Configuration Space

### device_pci_config_read

```c
kern_return_t device_pci_config_read(
    mach_port_t  master_port,   // master_device_port
    unsigned int bus,           // PCI bus number (0-255)
    unsigned int slot,          // PCI device/slot (0-31)
    unsigned int func,          // PCI function (0-7)
    unsigned int reg,           // register offset (must be 4-byte aligned)
    unsigned int *data          // OUT: 32-bit value read
);
```

Reads a 32-bit register from PCI configuration space using the
legacy I/O port mechanism (CF8h/CFCh). Supports both PCI config
mode 1 and mode 2.

Returns `KERN_FAILURE` if PCI is not available (`NPCI=0`) or the
tag is invalid.

### device_pci_config_write

```c
kern_return_t device_pci_config_write(
    mach_port_t  master_port,
    unsigned int bus,
    unsigned int slot,
    unsigned int func,
    unsigned int reg,           // must be 4-byte aligned
    unsigned int data           // 32-bit value to write
);
```

Writes a 32-bit register to PCI configuration space.

A task writes the command register (`0x04`) of a device it has claimed. The
task that has claimed the bus, the HAL, writes the BARs as well, to measure them.
Every other register answers `KERN_NO_ACCESS` and is left as it was (#1181): the
kernel keeps devices apart with registers that are in the devices themselves, and
a function reset or a change of power state would clear them.

## Interrupt Forwarding

### device_intr_register

```c
kern_return_t device_intr_register(
    mach_port_t  master_port,
    unsigned int irq,           // IRQ number (0-15 on i386 PIC)
    mach_port_t  notify_port    // send right for notifications
);
```

Registers an IRQ for forwarding to userspace. When the IRQ fires,
the kernel sends a simple `mach_msg_header_t` to `notify_port` with:

- `msgh_id = 3000 + irq` (IRQ_NOTIFY_MSGH_BASE + irq)
- `msgh_size = sizeof(mach_msg_header_t)` (24 bytes)
- No message body

The kernel replaces the existing ISR with a forwarding handler.
Only one registration per IRQ is allowed. The driver must call
`mach_msg_receive()` on a port set containing `notify_port` to
receive interrupts.

**Typical driver loop:**

```c
mach_port_t notify;
mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &notify);
mach_port_insert_right(mach_task_self(), notify, notify,
                       MACH_MSG_TYPE_MAKE_SEND);
device_intr_register(master_device_port, ahci_irq, notify);

for (;;) {
    mach_msg_header_t msg;
    mach_msg_receive(&msg, ...);
    /* handle interrupt: read AHCI IS register, process completions */
}
```

Returns `KERN_RESOURCE_SHORTAGE` if the IRQ is already registered.

### device_intr_unregister

```c
kern_return_t device_intr_unregister(
    mach_port_t  master_port,
    unsigned int irq
);
```

Restores the original interrupt handler for the given IRQ.

## DMA Buffer Allocation

### device_dma_alloc

```c
kern_return_t device_dma_alloc(
    mach_port_t   master_port,
    natural_t     bdf,          // the device that will use it, claimed by the
                                // caller, or DEVICE_DMA_NO_BDF
    vm_size_t     size,         // requested size (rounded up to page)
    vm_address_t  *vaddr,       // OUT: kernel virtual address
    vm_address_t  *dma_addr,    // OUT: the address to program the device with
    uint64_t      *region_id    // OUT: what a capability for it names
);
```

Allocates a physically contiguous, wired memory region suitable
for DMA. Uses `kmem_alloc_contig()` which guarantees physical
contiguity. `dma_addr` is not always the physical address: where an IOMMU
confines the device it is an address in the device's own domain, which
means nothing to the processor or to another device (#432).

The returned `vaddr` is a kernel virtual address. To access the
buffer from userspace, the driver must map it into its own address
space using `device_map()` on the appropriate device, or the kernel
can be extended to map it directly (future work).

Typical uses for AHCI:
- Command List (1 KB, 1 KB aligned)
- Received FIS area (256 bytes per port)
- Command Tables (~256 bytes + PRDT entries each)

### device_dma_free

```c
kern_return_t device_dma_free(
    mach_port_t   master_port,
    natural_t     bdf,          // the bdf the buffer was allocated for
    vm_address_t  vaddr,        // kernel virtual address from dma_alloc
    vm_size_t     size          // same size passed to dma_alloc
);
```

Frees a previously allocated DMA buffer.

## Error Codes

| Code | Meaning |
|------|---------|
| KERN_SUCCESS | Operation completed |
| KERN_INVALID_ARGUMENT | Bad port, out-of-range parameter, or IRQ not registered (unregister) |
| KERN_FAILURE | PCI not available, invalid PCI tag, or pmap_extract failed |
| KERN_RESOURCE_SHORTAGE | IRQ already registered by another driver |

## Security Model

All RPCs require the `master_device_port`. Bootstrap hands it, through
`bootstrap_ports()`, only to the servers its configuration names with
`-D` (#620). Every other task gets a null port, and prints on the console
that `bootstrap_console()` gives to any task. The master host port goes
the same way to the servers named with `-H`; the root ledgers and the
host security port go to no task.

Holding the port is not enough to reach a device:

- An I/O port is reached only by the task that claimed it, every byte of
  the access: a legacy range claimed with `device_io_port_claim()`, or the
  I/O window of a PCI device claimed with `device_claim()`. A port nobody
  claimed is refused (#620).
- A bridge is claimed by nobody, nor is an IOMMU that is a function, and two
  devices that nothing keeps apart are claimed by one task, or by two whose
  capabilities both carry `CAP_OP_PCI_BESIDE` (#1181,
  `docs/capability_system.md` §6.3).
- A function other than 0 is there only if function 0 says that the device has
  others: a claim of one that is not answers `KERN_INVALID_ARGUMENT` (#1181).
- The ports the kernel keeps are refused even to a claim.
  `device_md_io_reserved()` names them: the 8254 and its gate, the PCI
  configuration ports, the CMOS, the 8259s and their edge/level registers,
  the ISA DMA controller, and on x86-64 the ACPI PM timer where it is a
  port.
- MMIO and DMA are reached only inside the regions of a claimed device
  (#511), and a device's interrupts only by the task that claimed it.
- Each of the three needs its operation in the claim, as the capability
  presented to `device_claim()` carried it (#621): DMA for the buffer
  calls, MMIO for `device_mmio_map()` and `device_region_map()`, IRQ for
  `device_msi_register()` and for `device_intr_register()` on a line the
  device raises. A second claim by the holder only narrows them.
- Where an IOMMU translates (x86-64, unless `iommu=` on the boot's command line
  says otherwise, #619), a device is closed by its
  claim: from then on it reaches the buffers it is given, the memory firmware
  reserves for it, and nothing else (#610). `device_dma_faults()` answers whether
  it is closed, in a domain or not confined.
- A device that nothing confines, as any on a machine without an IOMMU, is claimed
  only with a capability that carries `CAP_OP_PCI_UNCONFINED` (#619): its driver
  reaches all of memory through it. Its buffers are given at their physical
  addresses. The drivers of the system have it.
- A device that takes physical addresses and no others, as a virtio one does that
  does not offer `VIRTIO_F_ACCESS_PLATFORM`, is said to with `device_dma_identity()`,
  before its first buffer, on a capability that carries the same permission. Its DMA
  may go round the IOMMU, and the kernel cannot see whether it does: so it has a
  domain, with each buffer at its own address, and it is stopped with its claim, and
  waited for by what it was lent, as one that nothing confines (#1216).
- Devices that an engine cannot tell apart, as those behind one PCI bridge, have
  one domain: each reaches the buffers given to any of them, and they have one
  holder, or two whose capabilities both allow it (#1179).
- A claim ends when the capability it rests on is revoked, by hand or by its
  deadline, and when its task dies. Its interrupts, the mappings of its
  registers (#745) and its DMA domain, with every buffer in it, end with it.
  Where no IOMMU polices the device its bus mastering is turned off, and the
  device stops, before any buffer of a dead driver goes back (#619). The device has
  that driver's addresses still, so the next one resets it before it turns the bus
  mastering on, in the command register, or has the kernel do it with
  `device_msi_register()` (#1216).
  A call that was already in the kernel is given nothing by a claim that has
  ended: it answers `KERN_NO_ACCESS` (#610).
- The next claim of the device waits for that end, and starts with the device
  in no domain (#610).
- A driver whose device is lent other tasks' buffers, with
  `device_dma_map_foreign_op()` and its two companions, gives a port with
  `device_dma_lent_notify()`. It is asked there, when such a buffer is freed,
  whether the device is done with it: which one, `device_dma_lent_going()` says,
  and `device_dma_lent_done()` is the answer. The memory goes back with it, or with
  the end of the claim (#1196). So it is on every machine: an IOMMU takes the
  buffer out of the device's reach at once, and a hypervisor's device may have
  looked its address up before that (#965).
- A driver whose device does not reach all of memory says so first, with
  `device_dma_reach()`, before it asks for a buffer. Where nothing translates, a page
  lent to it from past that is refused with `KERN_RESOURCE_SHORTAGE`
  (`device_dma_map_foreign_op`): it has the transfer done into a buffer of its own,
  and `device_dma_copy_lent()` carries the bytes (#417).
- The buffers of all tasks are in one table, and a task may have a share of it and
  no more (#535). A slot that it has given back stays in its share until nobody
  can be reading it, a tick or two, and whoever finds no other waits for one (#610,
  #1105). `device_dma_share()` says how many slots the caller may have, how many
  buffers it holds and how many slots of its own are at rest.

## On x86-64

The same calls, with two differences. Configuration space is reached through
ECAM, the memory-mapped configuration of PCI Express, where the machine has it,
and through the ports where it does not. And where the kernel isolates devices
(#619) the DMA calls work on
IOMMU domains, on Intel's engines and on AMD's: `docs/capability_system.md`,
§6.3, says what a claimed device reaches and what a revocation takes back.
