# FLIPC v2 — High-Performance IPC for Uros

**Library version: 0.2.0**, and version 2 of the format

> **0.2.0** (#430) — version 2 of the format, with every offset in §2.1; a release is
> ordered as a commit is (#933); a handle has its own sizes, checked once (#928); a
> producer whose turn has not come sleeps (#1086); nobody looks at the ring where there
> is one processor (#125); batches whose descriptors have a slot each. The semaphores are
> gone, and with them the ports in the shared memory.

> **0.1.0 highlights** — multi-producer (MPSC) channels (#126), multi-channel
> wait via pollset (#122), bounded `consume_wait_timed` (#123), producer-side
> doorbell coalescing with explicit `produce_flush` (#124).

## Table of Contents

1. [Introduction](#1-introduction)
2. [Architecture](#2-architecture)
3. [When to Use FLIPC v2 vs Mach IPC](#3-when-to-use-flipc-v2-vs-mach-ipc)
4. [API Reference](#4-api-reference)
5. [Tutorial](#5-tutorial)
6. [Performance](#6-performance)

---

## 1. Introduction

FLIPC v2 is a high-performance IPC mechanism for the Uros operating system. It
provides shared-memory, lock-free communication channels between tasks, designed
for hot-path data transfer where Mach IPC overhead is unacceptable.

**FLIPC v2 is complementary to Mach IPC, not a replacement.** Mach IPC provides
capabilities, port rights, and fine-grained security. FLIPC v2 provides raw
speed for trusted server-to-server and driver-to-server communication.

### Key Properties

- **Zero kernel traps** on the fast path (produce/consume)
- **Lock-free** SPSC ring buffer protocol; opt-in MPSC mode for fan-in workloads
- **Adaptive wakeup**: spin-poll first, then sleep on a futex (with optional
  bounded `consume_wait_timed` and producer-side doorbell coalescing)
- **Multi-channel wait**: a single `flipc2_poll()` call waits for N channels at once
  (pollset)
- **Cache-line aligned** structures to eliminate false sharing
- **Corruption detection** and DoS defense (spurious wakeup limit)
- **Named endpoint discovery** via the Mach name server
- **Shared buffer pools** for multi-channel memory pooling

### Use Cases

| Scenario | Example |
|----------|---------|
| Disk I/O pipeline | ext2_server → ahci_driver (commands + completion) |
| Block read/write | client → ext2_server (high-throughput data) |
| GPU rendering | game engine → GPU driver (command buffer + textures) |
| Audio streaming | audio server → client (low-latency PCM frames) |
| Inter-server data bus | any pair of trusted servers |

---

## 2. Architecture

### 2.1 Channel

A **channel** is the core FLIPC v2 primitive. It connects exactly two tasks in a
point-to-point, unidirectional link: one **producer** and one **consumer**.

A channel consists of a single shared memory region containing:

```
Offset 0                                              Offset channel_size
┌───────────────────┬─────────────────┬──────────────────────┐
│  Channel Header   │  Descriptor     │    Inline Data       │
│  (384 bytes)      │  Ring           │    Region            │
│  6 cache lines    │  (N × 64 B)     │                      │
└───────────────────┴─────────────────┴──────────────────────┘
```

- **Channel Header** (384 bytes): the constants, what the producer writes and what the
  consumer writes, in lines of their own.
- **Descriptor Ring**: circular array of 64-byte descriptors (one cache line each).
  Power-of-2 sizing enables fast modulo via bitmask.
- **Inline Data Region**: bulk payload area referenced by descriptors via offset+length.

#### The format (version 2, #430)

The channel is a **wire format**: two programs that were built apart read and write it,
and one that has a field in another place reads the wrong one and nothing fails. All
fields are little-endian, of the width in the table, and none is a port name, a pointer
or another type of the machine's. `flipc2.h` checks each offset as it is compiled,
`flipc_test` [1] writes and reads a channel by the numbers below, and
`flipc2_channel_attach()` refuses a channel of another `version`.

| part | in a flat channel at | in an isolated one at | written by |
|---|---|---|---|
| constants | 0 | 0 | whoever makes the channel, once |
| producer's | 64 | 4096 | the producer, or producers |
| consumer's | 256 | 8192 | the consumer |
| ring | 384 | 12288 | the producer |
| data region | after `ring_entries` × 64 bytes of ring | the same | the producer |

| constants | | producer's | | consumer's | |
|---|---|---|---|---|---|
| `magic` | 0 | `tail` | 0 | `head` | 0 |
| `version` | 4 | `wakeups` | 4 | `wakeups` | 4 |
| `channel_size` | 8 | `sleepers` | 64 | `sleepers` | 64 |
| `ring_offset` | 12 | `reserved` | 128 | `wakeup_thresh` | 68 |
| `ring_entries` | 16 | `in_line` | 132 | | |
| `ring_mask` | 20 | | | | |
| `data_offset` | 24 | | | | |
| `data_size` | 28 | | | | |
| `desc_size` | 32 | | | | |
| `layout_flags` | 36 | | | | |

All of them are 32 bits. A **descriptor** has `opcode` at 0 and `flags` at 4, 32 bits
each; `cookie` at 8, `data_offset` at 16, `data_length` at 24 and three `param` at 32,
40 and 48, 64 bits each; and `status` at 56, 32 bits.

Every cache line has one side that writes it, and what is written with every descriptor
(`tail`, `head`) is never on a line that the other side reads with every descriptor
(`sleepers`). In version 1 it was, and a flat channel had the two sides' statistics
side by side: a descriptor from one processor to another cost up to three times as much.

For bidirectional communication (RPC pattern), create **two channels**: one for
requests (forward), one for replies (reverse).

### 2.2 Descriptor

Each ring slot is a 64-byte descriptor:

```c
struct flipc2_desc {
    uint32_t    opcode;         /* application-defined operation type     */
    uint32_t    flags;          /* FLIPC2_FLAG_* (data location, batch)   */
    uint64_t    cookie;         /* request/reply correlation ID           */
    uint64_t    data_offset;    /* byte offset into data region           */
    uint64_t    data_length;    /* payload size in bytes                  */
    uint64_t    param[3];       /* opcode-specific parameters             */
    uint32_t    status;         /* completion status (reply descriptors)  */
    uint32_t    _reserved;      /* padding to 64 bytes                   */
};
```

The descriptor carries **metadata only**. Bulk data lives in the data region (or
a buffer group), referenced by `data_offset` and `data_length`.

Data location is indicated by `flags`:

| Flag | Value | Meaning |
|------|-------|---------|
| `FLIPC2_FLAG_DATA_INLINE` | 0x0 | Data in channel's inline data region |
| `FLIPC2_FLAG_DATA_MAPPED` | 0x1 | Data in page-mapped zero-copy region (reserved) |
| `FLIPC2_FLAG_BATCH` | 0x2 | More descriptors follow (batch hint) |
| `FLIPC2_FLAG_DATA_BUFGROUP` | 0x4 | Data in a shared buffer group |

### 2.3 Lock-Free Protocol

The ring uses monotonically increasing 32-bit counters (the producer's `tail`, the
consumer's `head`) that wrap naturally. No full/empty ambiguity — the ring is:

- **Empty** when `tail == head`
- **Full** when `tail - head == ring_entries`

They come round 2^32 after some minutes at full speed, and nothing marks it: a handle may
be made at any moment, and looks at both before it says what is there (`flipc_test` [12]).

```
PRODUCER                                CONSUMER
    │                                       │
    │ d = produce_reserve()                 │
    │ fill d->opcode, data_offset, ...      │
    │ produce_commit()  ──────────────────► peek()  → sees new descriptor
    │   └─ advance tail                     │   └─ read data via data_offset
    │   └─ if the consumer sleeps:          │   consume_release()
    │        futex wake on tail             │     └─ advance head
    │                                       │     └─ if a producer sleeps:
    │                                       │          futex wake on head
```

**What orders what.** The two indices are all that the sides tell each other. A `tail`
says that the descriptors before it are written, a `head` that those before it have been
read and may be written over. So an index is stored after what it speaks of (release) and
loaded before what it allows (acquire). x86 keeps both by itself; the code says them all
the same, as C11 atomics, for the compiler and for a processor that would not.

One order x86 does not keep. A side that has moved its index looks whether the other
sleeps, and a side about to sleep says so and looks at the index again: each stores one
word and loads the other's, and a load may be done before one's own store is seen. When
both do, nobody is woken and one of them sleeps. The four accesses are sequentially
consistent, which on x86 makes the store an `xchg`. `uros/tools/litmus` has it proved,
and `flipc_test` [5] asks it of the processor (#299, #933).

### 2.4 Adaptive Wakeup

A side that waits:

1. **Looks** at the other's index as many times as the call says (`FLIPC2_SPIN_DEFAULT`
   is 4096), with a `PAUSE` after each: an answer that comes in the meantime costs no
   trap. Where the task has one processor it does not look at all, whatever the call
   says, since the peer cannot be running (#430). How many looks are right where there
   are more is #125's: 4096 are 60 to 210 µs by the processor, and a sleep and a wake
   are 2.
2. **Says that it sleeps**: adds one to its `sleepers`, and looks at the index again, so
   that the other has either moved it already or will see somebody to wake.
3. **Sleeps** on that index with the futex (#324), which does not sleep if the index has
   moved: one kernel trap, and one for who wakes it.

A producer waits for room this way on a full ring, and a consumer for data on an empty
one. `flipc2_poll()` waits for data on many channels at once.

### 2.5 Corruption Detection and DoS Defense

- **Ring corruption**: if `tail - head > ring_entries`, the ring is
  declared corrupt. All operations return NULL/error.
- **Spurious wakeup limit**: if the consumer is woken and no
  data is available 64 consecutive times, the channel is declared dead (protects
  against a peer that only wakes).
- **The header is read once** (#928): each field is read, checked and kept in the handle
  when the channel is attached to. What the peer writes there later moves no bound and no
  size, not even that of what is unmapped at the end.

### 2.6 Endpoint Registry

For named channel discovery, FLIPC v2 provides an **endpoint** abstraction built
on top of raw channels. A server creates a named endpoint, registers it with the
Mach name server, and accepts client connections. Each connection creates a pair
of channels (forward + reverse).

```
┌──────────┐   netname_look_up("disk_io")   ┌──────────────┐
│  Client   │ ─────────────────────────────► │  Server      │
│           │                                │  (endpoint)  │
│           │ ── connect(token) ───────────► │              │
│           │ ◄─ memory entries ───────────── │              │
│           │    vm_map() them into itself    │              │
│           │                                │              │
│  fwd_ch ──│────── shared memory ───────────│── fwd_ch     │
│  rev_ch ──│────── shared memory ───────────│── rev_ch     │
└──────────┘                                └──────────────┘
```

The endpoint handles:
- Client connection via MIG RPC
- Dead-name notifications on the connection's token (client crash, and
  disconnect, cleanup)
- Up to 64 simultaneous connections per endpoint

🔑 Nobody holds anybody's task port (#911).  The client sends a token, a port
it made for the connection and holds the receive right of, with
`MACH_MSG_TYPE_MAKE_SEND`; the server answers a memory entry for each channel
(`urmach_make_memory_entry()`), and the client maps the entries itself with
`vm_map()`.  Until #911 the client sent its task port and the server
`vm_remap()`ped the channels into it, so every endpoint held all of every
connected client.  The token is the connection: its dead name ends it, whether
the client died or destroyed it, and one token names one connection.

### 2.7 Buffer Groups

A **buffer group** is a shared memory pool that multiple channels can reference.
Instead of each channel having its own data region, channels share a common pool
of fixed-size buffer slots.

```
┌──────────────────────────────────────────────┐
│  Buffer Group (shared memory)                │
│  ┌────────┬─────────┬──────────────────────┐ │
│  │ Header │ next[]  │  Data Slots          │ │
│  │ (64 B) │ free    │  [slot0][slot1]...   │ │
│  │        │ list    │                      │ │
│  └────────┴─────────┴──────────────────────┘ │
└──────────────────────────────────────────────┘
       ▲              ▲              ▲
       │              │              │
   Channel A      Channel B      Channel C
```

**Allocation** is lock-free: a CAS-based LIFO free list with 64-bit tagged
pointers (ABA-safe, uses `cmpxchg8b` on i686). Alloc/free costs ~23 ns.

Its header is a wire format as a channel's is, checked the same way and read once when
the group is attached to: `magic` at 0, `version` 4, `pool_size` 8, `slot_size` 12,
`slot_count` 16, `next_offset` 20, `data_offset` 24 and `slot_stride` 28, of 32 bits
each, and the list's head at 32, of 64: the slot in the lower half, a version that each
change adds one to in the upper. An offset that a peer gives is measured whole, in 64
bits (`flipc2_bufgroup_data_safe()`, `flipc2_bufgroup_free()`, #430).

Use buffer groups when:
- Multiple channels transfer similar-sized data (avoid per-channel data region waste)
- You need dynamic allocation (channels' inline regions use bump allocation)
- You want to decouple buffer lifetime from channel lifetime

### 2.8 Page-Isolated Layout

The **flat layout** (default) packs all channel data contiguously: header, ring,
and inline data share the same virtual memory pages. This is fine for mutually
trusted tasks, but a misbehaving peer could overwrite fields it shouldn't touch.

The **isolated layout** (`FLIPC2_CREATE_ISOLATED` flag) splits the channel into
page-aligned sections so that `vm_protect` can enforce per-role access:

```
Flat layout (default):                 Isolated layout:
┌──────────────────────────────┐       ┌──────────────────────────────┐
│  Header + Ring + Data        │       │  Page 0: Constants (4 KB)    │ RO both
│  (contiguous, RW both)       │       │  magic, version, offsets     │
└──────────────────────────────┘       ├──────────────────────────────┤
                                       │  Page 1: Producer (4 KB)     │ RW producer
                                       │  tail, sleepers, reserved    │ RO consumer
                                       │                              │
                                       ├──────────────────────────────┤
                                       │  Page 2: Consumer (4 KB)     │ RO producer
                                       │  head, sleepers,             │ RW consumer
                                       │  wakeup_thresh               │
                                       ├──────────────────────────────┤
                                       │  Page 3+: Ring + Data        │ RW producer
                                       │  descriptor ring + inline    │ RO consumer
                                       │  data region                 │
                                       └──────────────────────────────┘
```

**Key properties:**
- **Zero fast-path overhead**: the handle has a pointer to each side's part
  (`ch->prod`, `ch->cons`), so inline functions work identically
  for both flat and isolated layouts — no extra indirection.
- **Default since v0.0.3**: `flipc2_channel_create()` creates isolated channels
  automatically. Use `flipc2_channel_create_ex()` with `FLIPC2_CREATE_FLAT` to
  force flat layout, which has the same lines and fewer pages.
- **Minimum size**: 16 KB (3 metadata pages + 1+ ring/data page). The flat
  layout minimum remains 4 KB.
- **Auto-detected on attach**: `flipc2_channel_attach` reads `layout_flags`
  from the header and sets up pointers accordingly.

**Sharing with protections:**

Use `flipc2_channel_share_isolated()` instead of `flipc2_channel_share()`:

```c
/* Share fwd channel: child is the consumer */
flipc2_channel_share_isolated(fwd_ch, child_task,
                               FLIPC2_ROLE_CONSUMER, &child_addr);

/* Share rev channel: child is the producer */
flipc2_channel_share_isolated(rev_ch, child_task,
                               FLIPC2_ROLE_PRODUCER, &child_addr);
```

This performs one `vm_remap` for the full region, then four `vm_protect` calls
to set per-section access based on the role.  ⚠️ They set the *current*
protection only: the maximum stays read-write, and the peer can set it back.

**Endpoint integration**: pass `FLIPC2_CREATE_ISOLATED` as flags to
`flipc2_endpoint_create()` and connections will automatically use isolated
channels with per-role protections.  There they hold: the server's memory
entry gives each section the most the client's role may have as its
*maximum* protection (`flipc2_channel_make_entry()`, #911), which the client
cannot raise.

### Decision Matrix

| Communication Pattern | Use | Why |
|----------------------|-----|-----|
| Single RPC (request + reply) | **Mach IPC** | One trap on each side, send and receive together, and the sender runs the receiver it wakes (Direct Thread Switch) |
| Streaming / pipeline | **FLIPC v2** | 19x–150x faster (no kernel traps) |
| Batching (N ops per frame) | **FLIPC v2** | 60 commands in 0.38 µs vs ~84 µs with Mach |
| Fire-and-forget notifications | **FLIPC v2** | No reply overhead, no port lookup |
| Setup / teardown (rare) | **Mach IPC** | Capability-based, port naming, security checks |
| Untrusted client communication | **Mach IPC** | Fine-grained capabilities, port rights isolation |

### Driver ↔ Server Communication

```
                    Mach IPC                 FLIPC v2
                    (control plane)          (data plane)
                         │                       │
  ┌─────────┐  device_open()  ┌────────────┐     │
  │  Client  │ ──────────────►│   Server   │     │
  │          │  device_close() │            │     │
  └─────────┘                 │            │  cmd channel
                              │            │ ════════════► ┌──────────┐
                              │            │               │  Driver  │
                              │            │ ◄════════════ │          │
                              └────────────┘  data channel └──────────┘
```

**Data path → FLIPC v2 always**, not just for high throughput:

The driver↔server data path is a **two-channel pipeline** (command + completion),
not a true RPC. Even a single 4 KB produce+consume costs 86 ns on FLIPC v2
vs 1.6 µs on Mach IPC. There is no reason to use Mach IPC for data transfer
between trusted servers, regardless of frequency.

**Control path → Mach IPC**:

`device_open`, `device_close`, `device_set_status` — rare operations that benefit
from Mach's capability checking and port-based security model.

### Performance Summary

| Scenario | Mach IPC | FLIPC v2 | Winner |
|----------|----------|----------|--------|
| Intra-task RPC (null) | 1.38 µs | 1.98 µs | Mach (+30%) |
| Inter-task RPC (null) | 1.80 µs | 2.59 µs | Mach (+30%) |
| Unidirectional 128B | ~1.50 µs | 12 ns | **FLIPC (125x)** |
| Unidirectional 4 KB | ~1.61 µs | 86 ns | **FLIPC (19x)** |
| Batch 16 descriptors | N/A | 6 ns/desc | **FLIPC** |
| Batch 64 descriptors | N/A | 5 ns/desc | **FLIPC** |
| Buffer group alloc+free | N/A | 23 ns | **FLIPC** |

---

## 4. API Reference

### 4.1 Header

```c
#include <flipc2.h>
```

Link with `libflipc2`. Fast-path functions are `static inline` in the header —
no library call overhead on the hot path.

### 4.2 Return Codes

All API functions return `flipc2_return_t` (typedef for `int`):

| Code | Value | Meaning |
|------|-------|---------|
| `FLIPC2_SUCCESS` | 0 | Operation succeeded |
| `FLIPC2_ERR_INVALID_ARGUMENT` | -1 | NULL pointer or out-of-range parameter |
| `FLIPC2_ERR_RESOURCE_SHORTAGE` | -2 | `vm_allocate` failed |
| `FLIPC2_ERR_CHANNEL_FULL` | -3 | Ring is full |
| `FLIPC2_ERR_CHANNEL_EMPTY` | -4 | Ring is empty |
| `FLIPC2_ERR_NOT_CONNECTED` | -5 | Invalid header (magic/version mismatch) |
| `FLIPC2_ERR_ALREADY_CONNECTED` | -6 | Already connected |
| `FLIPC2_ERR_KERNEL` | -7 | Mach kernel call failed |
| `FLIPC2_ERR_DATA_REGION_FULL` | -8 | Data region exhausted |
| `FLIPC2_ERR_SIZE_ALIGNMENT` | -9 | Channel too small for header + ring |
| `FLIPC2_ERR_MAP_FAILED` | -10 | `vm_remap` failed |
| `FLIPC2_ERR_RING_CORRUPT` | -11 | Ring pointers inconsistent |
| `FLIPC2_ERR_NAME_EXISTS` | -12 | Endpoint name already registered |
| `FLIPC2_ERR_NAME_NOT_FOUND` | -13 | Endpoint name not found |
| `FLIPC2_ERR_MAX_CLIENTS` | -14 | Endpoint client limit reached |
| `FLIPC2_ERR_PEER_DEAD` | -15 | Peer task has died |
| `FLIPC2_ERR_POOL_EMPTY` | -16 | Buffer group pool exhausted |
| `FLIPC2_ERR_TIMEOUT` | -17 | `consume_wait_timed` deadline elapsed (#123) |

### 4.3 Constants

```c
/* Channel sizing */
#define FLIPC2_CHANNEL_SIZE_MIN      4096          /* 4 KB  */
#define FLIPC2_CHANNEL_SIZE_MAX      (16*1024*1024) /* 16 MB */
#define FLIPC2_CHANNEL_SIZE_DEFAULT  (256*1024)     /* 256 KB */

#define FLIPC2_RING_ENTRIES_MIN      16
#define FLIPC2_RING_ENTRIES_MAX      16384
#define FLIPC2_RING_ENTRIES_DEFAULT  256

/* Structure sizes */
#define FLIPC2_HEADER_SIZE           384    /* channel header, 6 cache lines */
#define FLIPC2_DESC_SIZE             64     /* descriptor, 1 cache line */

/* Wakeup tuning */
#define FLIPC2_SPIN_DEFAULT          4096
#define FLIPC2_MAX_SPURIOUS_WAKEUPS  64

/* Buffer group */
#define FLIPC2_BUFGROUP_SLOT_SIZE_MIN   64
#define FLIPC2_BUFGROUP_SLOT_SIZE_MAX   65536
#define FLIPC2_BUFGROUP_POOL_SIZE_MIN   4096
#define FLIPC2_BUFGROUP_POOL_SIZE_MAX   (16*1024*1024)
#define FLIPC2_BUFGROUP_SLOT_NONE       0xFFFFFFFF

/* Isolated layout */
#define FLIPC2_LAYOUT_FLAT              0x00000000
#define FLIPC2_LAYOUT_ISOLATED          0x00000001
#define FLIPC2_CREATE_ISOLATED          0x00000001
#define FLIPC2_CREATE_FLAT              0x00000002  /* force flat layout */
#define FLIPC2_CREATE_MPSC              0x00000004  /* multi-producer (#126) */
#define FLIPC2_ROLE_PRODUCER            1
#define FLIPC2_ROLE_CONSUMER            2
#define FLIPC2_CHANNEL_SIZE_MIN_ISOLATED 16384  /* 16 KB minimum */
```

### 4.4 Channel API

#### Create and Destroy

```c
flipc2_return_t
flipc2_channel_create(uint32_t channel_size,
                      uint32_t ring_entries,
                      flipc2_channel_t *channel);
```

Allocates shared memory and initializes the channel header. Uses **isolated layout by default**
(minimum 16 KB, auto-adjusted). `ring_entries` must be a power of 2 in `[16, 16384]`.
Which side the creator is on is its own choice.

```c
flipc2_return_t
flipc2_channel_create_ex(uint32_t channel_size,
                          uint32_t ring_entries,
                          uint32_t flags,
                          flipc2_channel_t *channel);
```

Extended version with explicit flags. Pass `FLIPC2_CREATE_ISOLATED` for
page-isolated layout (minimum 16 KB). Pass `FLIPC2_CREATE_FLAT` for flat layout.
Pass 0 for flat layout (backward compatible).

```c
flipc2_return_t flipc2_channel_destroy(flipc2_channel_t channel);
```

Zeroes the magic, so that nobody attaches any more, and deallocates the
shared memory. Only the creator calls this.

#### Attach (Peer Side)

```c
flipc2_return_t
flipc2_channel_attach(vm_address_t base_addr,
                      flipc2_channel_t *channel);
```

Creates a handle for an existing channel at `base_addr`. Reads each field of the
header once and keeps what it checked (#928): `FLIPC2_ERR_NOT_CONNECTED` for what is no
channel or one of another version of the format, `FLIPC2_ERR_INVALID_ARGUMENT` for one
whose fields do not go together. Used for intra-task peers or an inherited mapping.

```c
flipc2_return_t
flipc2_channel_attach_remote(vm_address_t base_addr,
                             uint32_t mapped_size,
                             flipc2_channel_t *channel);
```

Same as `attach`, but records `mapped_size` so that `detach` will `vm_deallocate`
the mapping, and refuses a header that says that the channel is larger than that. Use for
inter-task peers.

```c
flipc2_return_t flipc2_channel_detach(flipc2_channel_t channel);
```

Frees the handle. If `mapped_size > 0`, deallocates the `vm_remap`'d region.
Peers (non-creators) call this.

#### Inter-Task Sharing

```c
flipc2_return_t
flipc2_channel_share(flipc2_channel_t channel,
                     mach_port_t target_task,
                     vm_address_t *out_addr);
```

Maps the channel's shared memory into `target_task` via `vm_remap` with
`VM_INHERIT_SHARE` (true shared mapping, not COW). Returns the address in the
target task. The target then calls `flipc2_channel_attach_remote()`.

```c
flipc2_return_t
flipc2_channel_share_isolated(flipc2_channel_t channel,
                               mach_port_t target_task,
                               uint32_t target_role,
                               vm_address_t *out_addr);
```

Same as `flipc2_channel_share`, but applies per-role page protections via
`vm_protect`. `target_role` is `FLIPC2_ROLE_PRODUCER` or `FLIPC2_ROLE_CONSUMER`.
Only works on channels created with `FLIPC2_CREATE_ISOLATED`.

#### Configuration

```c
void flipc2_channel_set_bufgroup(flipc2_channel_t ch,
                                 flipc2_bufgroup_t bg);
```

Associates a buffer group with this channel. After this, `flipc2_resolve_data()`
dispatches to the buffer group for descriptors with `FLIPC2_FLAG_DATA_BUFGROUP`.

```c
void
flipc2_channel_set_wakeup_threshold(flipc2_channel_t ch, uint32_t thresh);
```

**(#124)** Set the doorbell-coalescing threshold for this channel. The producer
signals the consumer only once at least `thresh` descriptors are pending in the
ring (or via `flipc2_produce_flush()`).
- `thresh = 0` or `1` — default (wake on every commit)
- `thresh > 1` — bulk mode; **pair with `flipc2_consume_wait_timed`** on the
  consumer side so a delayed flush cannot stall it indefinitely

The consumer's to call: it is the one that waits, and the word is among those that it
writes, which the producer of an isolated channel cannot (#430).

#### Pollset (multi-channel wait, #122)

```c
typedef struct flipc2_pollset *flipc2_pollset_t;
typedef struct flipc2_event { flipc2_channel_t channel; } flipc2_event_t;

flipc2_return_t flipc2_pollset_create(flipc2_pollset_t *out);
void            flipc2_pollset_destroy(flipc2_pollset_t ps);

flipc2_return_t flipc2_pollset_add(flipc2_pollset_t ps,
                                   flipc2_channel_t ch);
flipc2_return_t flipc2_pollset_remove(flipc2_pollset_t ps,
                                      flipc2_channel_t ch);

int flipc2_poll(flipc2_pollset_t ps,
                flipc2_event_t *events, int max_events,
                uint32_t timeout_ms);
```

`flipc2_poll()` sleeps on every channel's `tail` at once (`urmach_futex_waitv`, #325), so
a producer's ordinary wake reaches it. `timeout_ms = 0` is non-blocking;
`FLIPC2_FOREVER` is infinite. Returns the number of events filled, or a negative
`flipc2_return_t` on error; 0 before the time is up is possible, and the caller polls
again.

### 4.5 Producer Fast Path (inline)

```c
static inline struct flipc2_desc *
flipc2_produce_reserve(flipc2_channel_t ch);
```
Returns a pointer to the next writable ring slot, or `NULL` if full/corrupt. It is the same
slot until it is committed.
Non-blocking. Uses a cached copy of the consumer's `head`, read again only when it leaves no room.

```c
static inline struct flipc2_desc *
flipc2_produce_reserve_at(flipc2_channel_t ch, uint32_t ahead);
```
The slot `ahead` of that one, for a batch that `commit_n` publishes at once (#430).

```c
static inline void
flipc2_produce_commit(flipc2_channel_t ch);
```
Commits one descriptor: advances `tail`, wakes consumer if sleeping.

```c
static inline void
flipc2_produce_commit_n(flipc2_channel_t ch, uint32_t n);
```
Batch commit of N descriptors. One ordered store, one wakeup check.

```c
static inline struct flipc2_desc *
flipc2_produce_wait(flipc2_channel_t ch, uint32_t spin_count);
```
Blocking reserve: `spin_count` looks at the consumer's index, or none where there is one
processor (§2.4), then sleep until the consumer lets go of a slot.
Returns `NULL` only on ring corruption.

```c
static inline void
flipc2_produce_flush(flipc2_channel_t ch);
```
**(#124)** Force a consumer wakeup regardless of the doorbell-coalescing
threshold. Use at end-of-batch (RPC reply, frame flush, idle) when you have
just committed the final descriptor of a logical group.

#### Producer Fast Path — MPSC (#126)

For channels created with `FLIPC2_CREATE_MPSC`. Concurrent producers use a
two-counter discipline (`reserved` for atomic claim, `tail` for
in-order publish) so the consumer always sees a gap-free sequence. A producer whose
turn to publish has not come looks a few times and then sleeps, so that the one before it
can have the processor (#430).

```c
static inline struct flipc2_desc *
flipc2_produce_wait_mpsc(flipc2_channel_t ch, uint32_t spin_count,
                         uint32_t *out_idx);

static inline void
flipc2_produce_commit_mpsc(flipc2_channel_t ch, uint32_t my_idx);
```
The reserved index (`*out_idx`) must be passed verbatim to commit.

### 4.6 Consumer Fast Path (inline)

```c
static inline struct flipc2_desc *
flipc2_consume_peek(flipc2_channel_t ch);
```
Returns a pointer to the next available descriptor, or `NULL` if empty/corrupt.
Non-blocking. Does NOT advance `head`.

```c
static inline struct flipc2_desc *
flipc2_consume_peek_at(flipc2_channel_t ch, uint32_t ahead);
```
The descriptor `ahead` of that one, for a batch that `release_n` lets go of at once (#430).

```c
static inline void
flipc2_consume_release(flipc2_channel_t ch);
```
Releases one descriptor: advances `head`, wakes every producer that sleeps.

```c
static inline void
flipc2_consume_release_n(flipc2_channel_t ch, uint32_t n);
```
Batch release of N descriptors. The store is an ordered one, some 7 ns, once a batch.

```c
static inline struct flipc2_desc *
flipc2_consume_wait(flipc2_channel_t ch, uint32_t spin_count);
```
Blocking wait: `spin_count` looks at the ring, or none where there is one processor
(§2.4), then a sleep on the futex. Returns `NULL` on
corruption or DoS (64 consecutive spurious wakeups).

```c
static inline flipc2_return_t
flipc2_consume_wait_timed(flipc2_channel_t ch,
                          uint32_t spin_count,
                          uint32_t timeout_ms,
                          struct flipc2_desc **out_desc);
```
**(#123)** Bounded variant of `consume_wait` that distinguishes timeout from
ring corruption and DoS:
- `FLIPC2_SUCCESS` — `*out_desc` is a ready descriptor
- `FLIPC2_ERR_TIMEOUT` — deadline elapsed (or non-blocking with `timeout_ms == 0`), or
  the wait was ended by something else than data
- `FLIPC2_ERR_RING_CORRUPT`, `FLIPC2_ERR_PEER_DEAD`, `FLIPC2_ERR_KERNEL`

Required when the producer side enables doorbell coalescing
(`flipc2_channel_set_wakeup_threshold` > 1) so the consumer doesn't block
forever waiting for a wake the coalescer suppressed.

```c
static inline flipc2_return_t
flipc2_consume_wait_unless(flipc2_channel_t ch, uint32_t spin_count,
                           uint32_t timeout_ms, const volatile uint32_t *unless,
                           struct flipc2_desc **out_desc);

void flipc2_rouse_consumer(flipc2_channel_t ch, const volatile uint32_t *word);
```

**(#965)** For a thread that waits for its peer and may have something else to do by then,
of which its own task tells it: to stop, for one. `consume_wait_timed` that does not sleep
while `*unless`, a word of the task's, is set, and answers `FLIPC2_ERR_TIMEOUT` then. Whoever
has something for it sets the word, with `__ATOMIC_SEQ_CST`, and calls
`flipc2_rouse_consumer()` with the same word, which wakes the thread where it sleeps, until
it does not or has taken the word, left at zero. `libdriver`'s windows are served so
(`disk_queues.md`).

```c
static inline int
flipc2_produce_commit_owing(flipc2_channel_t ch, uint32_t n);
static inline void
flipc2_produce_wake(flipc2_channel_t ch);
static inline flipc2_return_t
flipc2_consume_wait_waking(flipc2_channel_t ch, uint32_t timeout_ms,
                           flipc2_channel_t asked, struct flipc2_desc **out_desc);
```

**(#965)** For who asks on one channel, is answered on another, and has nothing to do until
then. `flipc2_produce_commit_owing()` commits N and answers 1 where the consumer sleeps:
the wake is the caller's to give. `flipc2_consume_wait_waking()` gives it as this thread goes
to sleep on the answers, in one call of the futex, and the processor goes from one thread to
the other (the hand-off of the null RPC below). With a commit and a wait, another processor is
woken for the consumer while this one is left idle. `flipc2_produce_wake()` is for who owes a
wake and does not wait after all.

```c
static inline uint32_t
flipc2_available(flipc2_channel_t ch);
```
Returns the number of descriptors available for consumption.

### 4.7 Data Helpers (inline)

```c
static inline void *
flipc2_data_ptr(flipc2_channel_t ch, uint64_t offset);
```
Unchecked pointer to inline data at `offset`. Use on hot paths with validated offsets.

```c
static inline void *
flipc2_data_ptr_safe(flipc2_channel_t ch, uint64_t offset, uint64_t length);
```
Bounds-checked version. Returns `NULL` when `offset + length` passes the data
region, compared so that no sum can wrap. The region's size is the handle's own
copy (`ch->data_size`), taken once when the handle is set up, and never the
shared header's, which the peer writes: a check against that one would be the
peer's to pass (#715). On the side that attaches it was checked against the rest of the
header and, with `flipc2_channel_attach_remote()`, against what is mapped (#928).

```c
static inline void *
flipc2_resolve_data(flipc2_channel_t ch, uint32_t flags, uint64_t offset);
```
Dispatches based on `flags`: returns buffer group data if `FLIPC2_FLAG_DATA_BUFGROUP`,
otherwise inline data.

### 4.8 Endpoint API

#### Server Side

```c
flipc2_return_t
flipc2_endpoint_create(const char *name,
                       uint32_t max_clients,
                       uint32_t channel_size,
                       uint32_t ring_entries,
                       uint32_t flags,
                       flipc2_endpoint_t *ep);
```
Creates an endpoint. With a `name`, registers it with the Mach name server, and
any task that can reach the name server can connect. With `NULL` it is checked
in nowhere, and a client reaches it only through a send right to its port
(`flipc2_endpoint_port()`), which the creator hands to whom it chooses: ext_server
hands a mount's to a task that asks on the mount's port (#715). `max_clients`
is the maximum simultaneous connections (1–64). `channel_size` and `ring_entries`
are defaults for new connections. Pass `FLIPC2_CREATE_ISOLATED` in `flags` for
page-isolated channels with per-role protections; pass 0 for flat layout.

```c
flipc2_return_t
flipc2_endpoint_accept(flipc2_endpoint_t ep,
                       flipc2_channel_t *fwd_ch,
                       flipc2_channel_t *rev_ch);
```
Blocks until a client connects. Creates a channel pair (forward: server→client,
reverse: client→server), answers a memory entry for each, which the client
maps, and returns the server-side handles. Also handles dead-name
notifications on the connections' tokens transparently.

```c
flipc2_return_t flipc2_endpoint_destroy(flipc2_endpoint_t ep);
```
Destroys all connections, checks a named endpoint out of the name server,
frees resources.

```c
mach_port_t flipc2_endpoint_port(flipc2_endpoint_t ep);
```
Returns the endpoint's receive port for custom port-set multiplexing.

#### Client Side

```c
flipc2_return_t
flipc2_endpoint_connect(const char *name,
                        uint32_t channel_size,
                        uint32_t ring_entries,
                        flipc2_channel_t *fwd_ch,
                        flipc2_channel_t *rev_ch);
```
Looks up `name` in the Mach name server, connects to the endpoint with a token
made for the connection, and maps the two memory entries the server answers.
Returns channel handles (forward: server→client, reverse: client→server). Pass
0 for `channel_size`/`ring_entries` to use server defaults.

```c
flipc2_return_t
flipc2_endpoint_connect_port(mach_port_t server_port,
                             uint32_t channel_size,
                             uint32_t ring_entries,
                             flipc2_channel_t *fwd_ch,
                             flipc2_channel_t *rev_ch);
```
Same as `endpoint_connect` but takes a send right directly, with no name to
look up: the only way to an endpoint created without a name (#715).

```c
flipc2_return_t
flipc2_endpoint_disconnect(flipc2_channel_t fwd_ch,
                           flipc2_channel_t rev_ch);
```
Detaches both channels, and destroys the connection's token, whose dead name tells the endpoint the connection is over
(#911).  Before #911 the endpoint was never told and kept the slot until the
client died.

### 4.9 Buffer Group API

#### Setup

```c
flipc2_return_t
flipc2_bufgroup_create(mach_port_t host_priv,
                       uint32_t pool_size,
                       uint32_t slot_size,
                       flipc2_bufgroup_t *bg);
```
Creates a shared buffer pool. `pool_size` is the requested total memory (actual
allocation may be larger). `slot_size` is the usable data bytes per slot (stride
is 8-byte aligned). On creation, all slots are chained in a free list.

`host_priv` decides whether the pool is **wired**, and it is the caller's to
supply because a library cannot hold a privileged port (#546):

- `MACH_PORT_NULL` — the pool stays pageable, deliberately. A FLIPC fast path
  over a pageable pool can take a page fault, which is a trip into the kernel in
  the one place that claims not to make one. Choose this knowingly.
- a port that permits `vm_wire` — the pool is wired, and
  `FLIPC2_ERR_RESOURCE_SHORTAGE` comes back if it could not be. A caller that
  asked for wiring is never handed an unwired pool with a success code.

⚠️ Earlier revisions wired with `mach_host_self()` and discarded the answer, so
no pool was ever wired: `vm_wire` is declared `host_priv_t` and the unprivileged
host port is refused every time.

```c
flipc2_return_t flipc2_bufgroup_destroy(flipc2_bufgroup_t bg);
```
Zeroes magic, deallocates shared memory, frees handle.

```c
flipc2_return_t
flipc2_bufgroup_attach(vm_address_t base_addr,
                       flipc2_bufgroup_t *bg);
```
Creates a handle for an existing buffer group. Validates header.

```c
flipc2_return_t
flipc2_bufgroup_attach_remote(vm_address_t base_addr,
                              uint32_t mapped_size,
                              flipc2_bufgroup_t *bg);
```
Same as `attach`, records `mapped_size` for automatic cleanup on detach.

```c
flipc2_return_t flipc2_bufgroup_detach(flipc2_bufgroup_t bg);
```
Frees handle, deallocates mapping if remote.

```c
flipc2_return_t
flipc2_bufgroup_share(flipc2_bufgroup_t bg,
                      mach_port_t target_task,
                      vm_address_t *out_addr);
```
Maps the buffer group into `target_task` via `vm_remap` with `VM_INHERIT_SHARE`.

#### Fast Path (inline)

```c
static inline uint64_t
flipc2_bufgroup_alloc(flipc2_bufgroup_t bg);
```
Lock-free LIFO pop. Returns a byte offset into the data region, or `(uint64_t)-1`
if the pool is empty. Uses CAS with 64-bit tagged pointers (ABA-safe).

```c
static inline void
flipc2_bufgroup_free(flipc2_bufgroup_t bg, uint64_t offset);
```
Lock-free LIFO push. Returns slot to the free list.

```c
static inline void *
flipc2_bufgroup_data(flipc2_bufgroup_t bg, uint64_t offset);
```
Unchecked pointer to buffer slot data.

```c
static inline void *
flipc2_bufgroup_data_safe(flipc2_bufgroup_t bg,
                          uint64_t offset,
                          uint64_t length);
```
Bounds-checked version. Returns `NULL` if out of range.

---

## 5. Tutorial

### 5.1 Basic Channel — Intra-Task Produce/Consume

The simplest use: one thread produces, another consumes, within the same task.

```c
#include <flipc2.h>
#include <mach.h>
#include <string.h>

#define MY_OP_WRITE  1

void producer(flipc2_channel_t ch) {
    const char *message = "Hello, FLIPC!";

    /* Reserve a ring slot */
    struct flipc2_desc *d = flipc2_produce_reserve(ch);
    if (!d) return;  /* ring full */

    /* Copy payload into inline data region */
    uint64_t offset = 0;  /* simple fixed offset for this example */
    memcpy(flipc2_data_ptr(ch, offset), message, strlen(message));

    /* Fill descriptor */
    d->opcode      = MY_OP_WRITE;
    d->flags       = FLIPC2_FLAG_DATA_INLINE;
    d->data_offset = offset;
    d->data_length = strlen(message);
    d->cookie      = 42;

    /* Publish */
    flipc2_produce_commit(ch);
}

void consumer(flipc2_channel_t ch) {
    /* Wait for a descriptor (spin 4096 iterations, then block) */
    struct flipc2_desc *d = flipc2_consume_wait(ch, FLIPC2_SPIN_DEFAULT);
    if (!d) return;  /* corruption or DoS */

    /* Read data */
    void *data = flipc2_data_ptr(ch, d->data_offset);
    /* ... process d->opcode, data, d->data_length ... */

    /* Release the slot */
    flipc2_consume_release(ch);
}

int main(void) {
    flipc2_channel_t ch;

    /* Create a 64 KB channel with 64 ring entries */
    flipc2_return_t rc = flipc2_channel_create(
        64 * 1024,   /* channel_size */
        64,          /* ring_entries */
        &ch
    );
    if (rc != FLIPC2_SUCCESS) return 1;

    /* For intra-task: both producer and consumer use the same handle */
    producer(ch);
    consumer(ch);

    flipc2_channel_destroy(ch);
    return 0;
}
```

### 5.2 Batch Produce/Consume

Batching amortizes the wakeup cost over multiple descriptors.

```c
#define BATCH_SIZE 16

void producer_batch(flipc2_channel_t ch) {
    uint32_t n;

    for (n = 0; n < BATCH_SIZE; n++) {
        /* The n-th slot from here: flipc2_produce_reserve() is always the first */
        struct flipc2_desc *d = flipc2_produce_reserve_at(ch, n);
        if (!d) break;          /* no room for more */

        d->opcode = MY_OP_DRAW_CMD;
        d->flags  = FLIPC2_FLAG_DATA_INLINE;
        if (n < BATCH_SIZE - 1)
            d->flags |= FLIPC2_FLAG_BATCH; /* hint: more coming */
        d->param[0] = n;  /* draw command index */
    }

    /* Single commit + single wakeup for all of them */
    if (n > 0)
        flipc2_produce_commit_n(ch, n);
}

void consumer_batch(flipc2_channel_t ch) {
    /* Wait for first descriptor */
    struct flipc2_desc *d = flipc2_consume_wait(ch, FLIPC2_SPIN_DEFAULT);
    if (!d) return;

    /* Process all available descriptors, and let go of them at once */
    uint32_t count = flipc2_available(ch);
    for (uint32_t i = 0; i < count; i++) {
        d = flipc2_consume_peek_at(ch, i);
        /* ... process d ... */
    }
    flipc2_consume_release_n(ch, count);
}
```

### 5.3 Inter-Task Channel (Endpoint API)

The **endpoint API** is the recommended way to set up inter-task channels. It
handles everything automatically: name registration, channel creation, the
memory entries the client maps, and dead-name notifications.

```c
/*
 * Server: creates a named endpoint, accepts connections in a loop.
 */
void disk_io_server(void) {
    flipc2_endpoint_t ep;
    flipc2_return_t rc;

    /* Register endpoint "disk_io" with up to 8 clients */
    rc = flipc2_endpoint_create(
        "disk_io",         /* name (registered with Mach name server) */
        8,                 /* max simultaneous clients */
        256 * 1024,        /* default channel size */
        256,               /* default ring entries */
        0,                 /* flags: 0=flat, FLIPC2_CREATE_ISOLATED=isolated */
        &ep
    );
    if (rc != FLIPC2_SUCCESS) return;

    /* Accept loop */
    for (;;) {
        flipc2_channel_t fwd_ch, rev_ch;

        /* Block until a client connects */
        rc = flipc2_endpoint_accept(ep, &fwd_ch, &rev_ch);
        if (rc != FLIPC2_SUCCESS) continue;

        /* fwd_ch: server produces (send commands to client)
         * rev_ch: server consumes (receive requests from client) */

        /* Process requests on rev_ch */
        for (;;) {
            struct flipc2_desc *d = flipc2_consume_wait(rev_ch,
                                                         FLIPC2_SPIN_DEFAULT);
            if (!d) break;  /* channel dead */

            /* Handle request */
            switch (d->opcode) {
            case OP_READ_BLOCK:
                handle_read(fwd_ch, d);
                break;
            case OP_WRITE_BLOCK:
                handle_write(d);
                break;
            }
            flipc2_consume_release(rev_ch);
        }
    }

    flipc2_endpoint_destroy(ep);
}

/*
 * Client: connects to the "disk_io" endpoint by name.
 */
void disk_io_client(void) {
    flipc2_channel_t fwd_ch, rev_ch;

    /* Connect — looks up "disk_io" in the Mach name server,
     * server creates channels and maps them into our task */
    flipc2_return_t rc = flipc2_endpoint_connect(
        "disk_io",         /* endpoint name */
        0,                 /* channel_size: 0 = use server default */
        0,                 /* ring_entries: 0 = use server default */
        &fwd_ch,
        &rev_ch
    );
    if (rc != FLIPC2_SUCCESS) return;

    /* fwd_ch: client consumes (receive from server)
     * rev_ch: client produces (send requests to server) */

    /* Send a read request */
    struct flipc2_desc *d = flipc2_produce_reserve(rev_ch);
    if (d) {
        d->opcode  = OP_READ_BLOCK;
        d->param[0] = 42;  /* block number */
        d->cookie  = 1;
        flipc2_produce_commit(rev_ch);
    }

    /* Wait for response */
    d = flipc2_consume_wait(fwd_ch, FLIPC2_SPIN_DEFAULT);
    if (d) {
        void *block_data = flipc2_data_ptr(fwd_ch, d->data_offset);
        /* ... use block_data ... */
        flipc2_consume_release(fwd_ch);
    }

    /* Disconnect */
    flipc2_endpoint_disconnect(fwd_ch, rev_ch);
}
```

### 5.4 Buffer Groups

Buffer groups let multiple channels share a common memory pool.

```c
/*
 * Server manages a buffer pool shared with a driver.
 * Multiple command channels reference the same pool.
 */
void bufgroup_example(mach_port_t driver_task, mach_port_t host_priv) {
    flipc2_bufgroup_t bg;
    flipc2_channel_t cmd_ch, reply_ch;

    /* Create a buffer pool: 64 KB total, 256-byte slots, wired.
     * host_priv comes from bootstrap_ports; pass MACH_PORT_NULL to
     * accept a pageable pool. */
    flipc2_bufgroup_create(host_priv, 64 * 1024, 256, &bg);

    /* Create channels */
    flipc2_channel_create(64 * 1024, 256, &cmd_ch);
    flipc2_channel_create(64 * 1024, 256, &reply_ch);

    /* Associate buffer group with channel */
    flipc2_channel_set_bufgroup(cmd_ch, bg);

    /* Share everything with driver task */
    vm_address_t bg_addr, cmd_addr, reply_addr;
    flipc2_bufgroup_share(bg, driver_task, &bg_addr);
    flipc2_channel_share(cmd_ch, driver_task, &cmd_addr);
    flipc2_channel_share(reply_ch, driver_task, &reply_addr);

    /* Send a command using buffer group */
    uint64_t slot_offset = flipc2_bufgroup_alloc(bg);
    if (slot_offset == (uint64_t)-1) {
        /* pool empty — handle backpressure */
        return;
    }

    /* Fill buffer slot */
    void *buf = flipc2_bufgroup_data(bg, slot_offset);
    memcpy(buf, my_payload, 200);

    /* Produce descriptor referencing the buffer group slot */
    struct flipc2_desc *d = flipc2_produce_reserve(cmd_ch);
    d->opcode      = OP_DMA_WRITE;
    d->flags       = FLIPC2_FLAG_DATA_BUFGROUP;
    d->data_offset = slot_offset;
    d->data_length = 200;
    flipc2_produce_commit(cmd_ch);

    /* The driver processes the command, reads data from the shared
     * buffer pool, then frees the slot:
     *
     *   void *data = flipc2_bufgroup_data(bg, d->data_offset);
     *   process(data, d->data_length);
     *   flipc2_bufgroup_free(bg, d->data_offset);
     */

    /* ... cleanup ... */
    flipc2_channel_destroy(cmd_ch);
    flipc2_channel_destroy(reply_ch);
    flipc2_bufgroup_destroy(bg);
}
```

### 5.5 Advanced: Manual Inter-Task Setup

The endpoint API (Section 5.3) is the recommended way to establish inter-task
channels. However, if you need fine-grained control (e.g., custom channel sizes
per direction, or integration with an existing protocol), you can use the
low-level sharing primitives directly.

`flipc2_endpoint_accept` does the same, but for step 2: there the client maps the channels
itself, from memory entries, and nobody holds its task port (#911).

```c
/*
 * Manual setup — what the endpoint API does internally.
 * Use this only if you need control that the endpoint API doesn't provide.
 */
void manual_inter_task_setup(mach_port_t client_task) {
    flipc2_channel_t fwd_ch, rev_ch;

    /* 1. Create channels */
    flipc2_channel_create(256 * 1024, 256, &fwd_ch);
    flipc2_channel_create(256 * 1024, 256, &rev_ch);

    /* 2. Map shared memory into client task (vm_remap) */
    vm_address_t fwd_addr, rev_addr;
    flipc2_channel_share(fwd_ch, client_task, &fwd_addr);
    flipc2_channel_share(rev_ch, client_task, &rev_addr);

    /* 3. Communicate fwd_addr, rev_addr, channel_size to client
     *    (via Mach IPC message, MIG RPC, or inherited memory) */
}

/*
 * Client side: attach to channels created by the server.
 */
void manual_client_attach(vm_address_t fwd_addr, uint32_t size,
                          vm_address_t rev_addr) {
    flipc2_channel_t fwd_ch, rev_ch;

    /* Attach with mapped_size so detach will vm_deallocate, and a header
     * that says more than was mapped is refused: look at the answer. */
    flipc2_channel_attach_remote(fwd_addr, size, &fwd_ch);
    flipc2_channel_attach_remote(rev_addr, size, &rev_ch);
}
```

### 5.6 Multi-Producer Channel (MPSC, #126)

When several producer threads share a single channel — fan-in workloads such as
multiple worker threads logging to one collector — opt into MPSC mode at create
time. The consumer side is unchanged.

```c
void mpsc_example(void) {
    flipc2_channel_t ch;

    /* Opt into MPSC at create time. */
    flipc2_channel_create_ex(64 * 1024, 64,
                             FLIPC2_CREATE_MPSC, &ch);

    /* In each producer thread: */
    uint32_t idx;
    struct flipc2_desc *d = flipc2_produce_wait_mpsc(ch, 1024, &idx);
    d->cookie = my_payload;
    flipc2_produce_commit_mpsc(ch, idx);   /* must pass the reserved idx */

    /* Consumer side is the same as SPSC: */
    struct flipc2_desc *r = flipc2_consume_wait(ch, 4096);
    consume(r);
    flipc2_consume_release(ch);
}
```

The consumer always sees a gap-free in-order sequence: `commit_mpsc` waits for
the predecessor's slot to publish before advancing the `tail`, so partial
writes are never observed.

### 5.7 Multi-Channel Wait (Pollset, #122)

A pollset lets one consumer thread wait on many channels in one
sleep — equivalent to `epoll`/`kqueue` for FLIPC v2.

```c
void pollset_example(flipc2_channel_t *channels, int n) {
    flipc2_pollset_t ps;
    flipc2_event_t events[16];

    flipc2_pollset_create(&ps);
    for (int i = 0; i < n; i++)
        flipc2_pollset_add(ps, channels[i]);

    for (;;) {
        int got = flipc2_poll(ps, events, 16, /*timeout_ms=*/100);
        for (int i = 0; i < got; i++) {
            flipc2_channel_t ch = events[i].channel;
            struct flipc2_desc *d;
            while ((d = flipc2_consume_peek(ch)) != NULL) {
                handle(ch, d);
                flipc2_consume_release(ch);
            }
        }
    }
}
```

---

## 6. Performance

### 6.0 On x86-64, and what version 2 of the format changed (#430)

`ipc_bench flipc2` under KVM, four processors, the machine doing nothing else: the median
of 8 boots of each version, taken in turns.

| What | Ryzen 5 4600H, version 1 | version 2 | i7-7700HQ, version 1 | version 2 |
|------|---------|---------|---------|---------|
| a descriptor from one processor to another, flat | 214 ns | 66 ns | 89 ns | 42 ns |
| the same, isolated | 232 ns | 67 ns | 70 ns | 47 ns |
| produced and consumed by one thread, one at a time | 29 ns | 11 ns | 27 ns | 24 ns |
| the same with 128 bytes | 32 ns | 12 ns | 32 ns | 24 ns |
| the same with 4096 bytes | 97 ns | 78 ns | 106 ns | 97 ns |
| between two tasks in batches of 16, each | 428 ns | 284 ns | 224 ns | 182 ns |
| between two tasks in batches of 64, each | 88 ns | 68 ns | 70 ns | 53 ns |
| null RPC between two threads | 3.49 µs | 3.20 µs | 2.45 µs | 2.44 µs |
| null RPC between two tasks, by the futex's hand-off | 1.63 µs | 1.66 µs | 1.14 µs | 1.19 µs |
| a buffer allocated and freed | 8 ns | 9 ns | | |

A release is ordered now as a commit was (§2.3), and pays for it: some 7 ns on the i7 when
each descriptor is released by itself. `flipc2_consume_release_n()` pays once.

**The looks before a sleep** (§2.4), version 2 on the Ryzen: a client that asks again as
soon as it is answered, a server that only answers, and as many looks for both. The median
of 8 boots, and the wakes that 10,000 round trips took, both ways together.

| looks at most | a null round trip | wakes |
|------|---------|---------|
| 0 | 3.19 µs | 20,000 |
| 16 | 0.29 µs | 10 to 3,454 |
| 64 | 0.25 µs | 3 to 9 |
| 256 | 0.27 µs | 1 to 6 |
| 1024 | 0.32 µs | 0 to 2 |
| 4096 | 0.35 µs | 0 |

64 are worth as much as 4096 to whoever is answered at once, and 4096 cost 60 to 210 µs to
whoever is not. The default is still 4096, and what it should be is #125's.

The tables below are of version 1 on i686, one vCPU, the best of 3 runs.

### 6.1 FLIPC v2 Throughput (unidirectional, no kernel)

| Test | Latency |
|------|---------|
| null descriptor (single) | 9 ns |
| null descriptor (batch 16) | 6 ns/desc |
| null descriptor (batch 64) | 5 ns/desc |
| 128B produce+consume | 12 ns |
| 1024B produce+consume | 26 ns |
| 4096B produce+consume | 86 ns |

### 6.2 FLIPC v2 RPC (request + reply, two channels)

| Test | Intra-Task | Inter-Task |
|------|-----------|------------|
| null RPC | 1.98 µs | 2.59 µs |
| 128B RPC | 2.64 µs | 3.60 µs |
| 1024B RPC | 1.96 µs | 2.73 µs |
| 4096B RPC | 2.83 µs | 2.96 µs |

### 6.3 Endpoint (named discovery)

| Test | Latency |
|------|---------|
| create + destroy | 10.40 µs |
| null RPC (endpoint) | 2.12 µs |
| 128B RPC (endpoint) | 2.76 µs |

### 6.4 Buffer Group

| Test | Latency |
|------|---------|
| alloc + free (CAS) | 23 ns |
| 256B RPC (intra-task) | 1.70 µs |
| 256B RPC (inter-task) | 2.24 µs |

### 6.5 Page-Isolated Channels

| Test | Flat | Isolated | Delta |
|------|------|----------|-------|
| null RPC (intra-task) | 2.70 µs | 1.54 µs | Isolated 43% faster |
| 128B RPC (intra-task) | 2.85 µs | 1.95 µs | Isolated 32% faster |
| null RPC (inter-task) | 2.89 µs | 2.12 µs | Isolated 27% faster |
| 128B RPC (inter-task) | 3.39 µs | 2.58 µs | Isolated 24% faster |

The isolated layout is actually **faster** than flat — producer and consumer
fields on separate pages eliminate false sharing on cache lines.

### 6.6 Application Scenarios

| Scenario | Latency |
|----------|---------|
| 60 draw commands/frame (batched) | 0.38 µs/frame (6 ns/cmd) |
| Texture 16 KB chunk | 324 ns |
| Audio 4 KB PCM frame | 89 ns |
| Mixed frame (60 draw + tex + audio, intra) | 0.73 µs/frame |
| Mixed frame (62 desc, inter-task) | 4.10 µs/frame |

### 6.7 MPSC and Pollset (smoke tests)

These features ship with correctness smoke tests in `ipc_bench` rather than
microbenchmarks — the cost on the steady-state hot path is one extra atomic
fetch-add per produce (MPSC) or zero (pollset).  `flipc_test` asks more of both.

| Test | Result |
|------|--------|
| MPSC: 3 producers × 256 iters → 768 msgs, no dup, no miss | PASS |
| Pollset: 3 channels, fast/empty/slow paths | PASS |

### 6.8 Comparison with Mach IPC

| Pattern | Mach IPC | FLIPC v2 | Ratio |
|---------|----------|----------|-------|
| Single RPC (intra, null) | 1.38 µs | 1.98 µs | Mach 1.4x faster |
| Single RPC (inter, null) | 1.80 µs | 2.59 µs | Mach 1.4x faster |
| Unidirectional 128B | ~1.50 µs | 12 ns | **FLIPC 125x faster** |
| Unidirectional 4 KB | ~1.61 µs | 86 ns | **FLIPC 19x faster** |
| Batch 16 desc | N/A | 6 ns/desc | **FLIPC only** |
| Batch 64 desc | N/A | 5 ns/desc | **FLIPC only** |
| OOL zero-copy 4 KB | 2.03 µs | 86 ns | **FLIPC 24x faster** |
| OOL zero-copy 64 KB | 8.39 µs | N/A | Mach only |
