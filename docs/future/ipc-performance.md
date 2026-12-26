# IPC Performance — Analysis and Possible Future Implementations

## Current state

ipc_bench measures ~500k msg/s on KVM (single core, small inline messages).
The critical path for every message is:

```
userspace: mach_msg_trap (SYSENTER)
kernel:    ipc_kmsg_alloc()
           ipc_kmsg_copyin()          # copies data from the sender task
           ipc_mqueue_send()          # queues or transfers
           -- context switch --
           ipc_mqueue_receive()       # receiver wakes up
           ipc_kmsg_copyout()         # copies data into the receiver task
           ipc_kmsg_free()
userspace: return from mach_msg_trap (SYSEXIT)
```

Every round trip involves 2 SYSENTER/SYSEXIT, 2 kmsg allocations, 2 bcopy,
2 locked port lookups, and at least 1 full context switch (with FXSAVE/FXRSTOR).

---

## 1. Continuations

**Re-enabled, honoured, and removed.** OSF Mach came with almost all of them
and with the last step turned off: `thread_block_reason()` kept the
continuation as a flag and passed zero to the switch. IPC's receive was given a
real one by #53, on i386, and x86-64's switch honoured it from #771. Since #1078
no thread has one, on either target: a thread that sleeps keeps its frames and
wakes up in them, as Linux's and FreeBSD's do.

### What they were for

In Draves, Bershad, Rashid and Dean, "Using continuations to implement thread
management and communication in operating systems" (SOSP 1991), two things:

- a thread that sleeps gives its kernel stack away, so that a thousand of them
  use a few;
- a sender gives its own stack to the receiver it wakes, and neither saves nor
  restores a frame.

This section used to estimate 30-50% less latency for a synchronous RPC. Nobody
had measured it, and here neither of the two happened: a thread keeps its stack
from its creation to its end, and the stack hand-off was written for x86-64,
measured on omen's metal and not taken (#772): with 80860 hand-offs a boot a
null RPC took 2.39 us, where it had taken 2.37. The frames that it saves are in
the first cache of a processor of today.

### What they cost

- **Time.** When #771 honoured them, an inter-task round trip on omen's metal
  went from 1980 to 2030 ns: 31 of the 50 in the switch, 40-47 cycles for every
  receive that sleeps, and the rest on the way back to ring 3, where a call that
  had slept went through its thread's frame. #777 gave 30-47 ns back by saving
  nothing of a thread that gives its frames up. What was left of it is in
  `docs/bench/micro-optimizations.md` (#1078).
- **Two ways to resume**, a fresh frame at the top of the stack and the frames
  that were saved, with the check that the switch and the thread agreed on
  which; and two ways out to ring 3 for a system call, by the way it came and
  through the thread's frame, of which the second has to give back by hand what
  the first gets from the compiler.
- **A receive in two halves**, the one that goes to sleep and the one that is
  called on waking, with what the first knew handed over in the thread's fields.
- **A thread asleep with no frames**: neither the debugger nor the census could
  say where it was.

### What a stack is worth, if there are ever a million threads

A kernel stack is 16 KiB on x86-64 and most of a sleeping thread's is never
written. Giving that memory back does not need continuations: an unused page of
a stack can be one that is not there until it is touched, or be taken back from
a thread that has slept for long.

---

## 2. Dedicated kmsg Pool

### What it is
`ipc_kmsg_alloc` calls `kalloc(sizeof(ipc_kmsg_t) + msg_size)` for every
message. `kalloc` is a general-purpose allocator with a global lock. For
frequent, small messages this is a constant overhead.

A pre-allocated pool of `ipc_kmsg_t` + inline buffer up to a threshold (e.g.
256 bytes) allows O(1) lockless allocation (with a per-CPU free list).

### Structure

```c
/* ipc/ipc_kmsg.h */
#define IPC_KMSG_POOL_SIZE      512     /* pre-allocated messages per CPU */
#define IPC_KMSG_INLINE_MAX     256     /* threshold for pool vs kalloc */

struct ipc_kmsg_pool {
    ipc_kmsg_t  *freelist;              /* lockless LIFO stack */
    int          count;
    char         _pad[CACHE_LINE - sizeof(ipc_kmsg_t*) - sizeof(int)];
} __attribute__((aligned(64)));

/* one structure per CPU */
PERCPU_DEFINE(struct ipc_kmsg_pool, ipc_kmsg_pool);
```

### Flow

```c
ipc_kmsg_t ipc_kmsg_alloc(mach_msg_size_t msg_size) {
    if (msg_size <= IPC_KMSG_INLINE_MAX) {
        kmsg = percpu_pool_pop();
        if (kmsg) return kmsg;
    }
    /* fallback to kalloc for large messages or an exhausted pool */
    return kalloc(sizeof(ipc_kmsg_t) + msg_size);
}

void ipc_kmsg_free(ipc_kmsg_t kmsg) {
    if (kmsg->ikm_size <= IPC_KMSG_INLINE_MAX) {
        if (percpu_pool_push(kmsg)) return;
    }
    kfree(kmsg, sizeof(ipc_kmsg_t) + kmsg->ikm_size);
}
```

### Estimated gain
- `kalloc` on the hot path: ~50-100 cycles with lock.
- Pool hit: ~5-10 cycles (load + store on the free list).
- At 500k msg/s with 2 allocs/msg: ~50-100M cycles/s saved.

### Files involved

| File | Change |
|------|----------|
| `ipc/ipc_kmsg.c` | `ipc_kmsg_alloc()`, `ipc_kmsg_free()` |
| `ipc/ipc_kmsg.h` | pool definitions, threshold |
| `kern/cpu_data.h` | add `ipc_kmsg_pool` to `cpu_data_t` |
| `kern/startup.c` | initialize the pool for every CPU |

### Risks and drawbacks
- Fixed pre-allocated memory even when IPC is idle
  (512 × ~300 bytes = ~150 KB per CPU, acceptable).
- With SMP, stealing between CPUs adds complexity. For now (single core)
  not relevant.
- Pool exhaustion under load: the fallback to kalloc guarantees correctness
  but loses the benefit.

---

## 3. Zero-Copy for Large Messages

### What it is
For OOL (out-of-line) data, the kernel copies with bcopy. For large data
(> threshold) it is more efficient to transfer the ownership of the physical pages
from the sender task to the receiver without copying bytes.

### Existing mechanism

OSF Mach has `vm_map_copy_t` with three internal strategies:
- `VM_MAP_COPY_ENTRY_LIST` — list of vm_map_entry (large OOL)
- `VM_MAP_COPY_OBJECT` — vm_object with pages (CoW)
- `VM_MAP_COPY_KERNEL_BUFFER` — bcopy into a kernel buffer (small)

The problem: `ipc_kmsg_copyin_body` forces `VM_MAP_COPY_KERNEL_BUFFER`
even for data that would benefit from page remapping. The threshold must be
calibrated and the entry_list path completed.

### Recommended threshold

```c
/* ipc/ipc_kmsg.c */
#define IPC_KMSG_ZERO_COPY_THRESHOLD    (4 * PAGE_SIZE)   /* 16 KB */

if (ool_size >= IPC_KMSG_ZERO_COPY_THRESHOLD)
    vm_map_copyin(map, addr, size, TRUE /* destroy src */, &copy);
else
    /* classic bcopy */
```

### Files involved

| File | Change |
|------|----------|
| `ipc/ipc_kmsg.c` | `ipc_kmsg_copyin_body()`, `ipc_kmsg_copyout_body()` |
| `vm/vm_map.c` | check `vm_map_copyin` with `destroy=TRUE` |

### Risks and drawbacks
- "Move" semantics: the sender loses the pages after the send.
- CoW introduces a lazy page fault in the receiver at the first write.
- A bug in the ownership transfer corrupts the VM of one of the two tasks.

---

## 4. Per-Thread Port Lookup Cache

**Built, and removed.** This cache went in with #55 in March 2026 and came out
with #868 in November. By then the lock-free resolve of #331 had stopped taking
the space's lock, and the check the last risk below asks for had to read the
entry on every hit, so nothing was left for it to save: on one kernel, with the
cache switched off at boot, `comb` moved by +0.7 ns (p 0.65). The measure is in
`docs/bench/micro-optimizations.md`. The section stays for its reasoning.

### What it is
`ipc_port_translate_send(space, name)` does a hash table lookup + `ip_lock`
on every operation. A per-thread cache of the last N (name → ipc_port_t*).

### Structure

```c
/* kern/thread.h */
#define IPC_PORT_CACHE_SIZE     4

struct ipc_port_cache_entry {
    mach_port_name_t    name;
    ipc_port_t         *port;
    ipc_space_t        *space;      /* for invalidation */
};

struct thread {
    /* ... */
    struct ipc_port_cache_entry port_cache[IPC_PORT_CACHE_SIZE];
};
```

### Invalidation
The cache must be flushed when:
- The port is destroyed (`ipc_port_destroy`)
- The name is deallocated from the space
- The thread changes task/space

### Risks and drawbacks
- 64 extra bytes per thread (negligible).
- Incorrect invalidation → use-after-free. A generation counter
  or a validity check before using the cache is needed.
- Complexity in the port destruction path.

---

## 5. Direct Thread Switch (Send→Receive Fast Path)

### What it is
When the sender calls send and the receiver is already blocked in receive,
the kernel transfers the message and does a direct context switch, bypassing
the scheduler.

### Flow

```
mach_msg_send (client):
    if (receiver blocked on this port):
        transfer kmsg directly to receiver->ith_kmsg
        Switch_context(client, receiver)   /* immediate switch */
```

### Candidate code in the codebase

`mach_msg.c:1269` already checks whether the receiver is in `SAFE_EXTERNAL_RECEIVE`:

```c
if (!(((receiver->at_safe_point == SAFE_EXTERNAL_RECEIVE) || ...
```

This check is the natural hook for the direct switch.

### Files involved

| File | Change |
|------|----------|
| `ipc/ipc_mqueue.c` | `ipc_mqueue_send()` — detect a ready receiver |
| `kern/sched_prim.c` | `thread_handoff(old, new)` |
| `i386/cswitch.S` | handoff support |

### Risks and drawbacks
- On SMP, a direct switch makes sense only if sender and receiver are
  on the same CPU.
- It bypasses the scheduling policy (the receiver might have lower
  priority). To be decided whether that is acceptable.
- Critical window in which both threads change state atomically.

---

## Priorities and Suggested Roadmap

| # | Optimization | Impact | Complexity | Dependencies |
|---|---------------|---------|-------------|------------|
| 1 | kmsg pool | high | low | none |
| 2 | Continuations (removed by #1078, see section 1) | a loss | medium-high | none |
| 3 | Direct thread switch | high | medium | none |
| 4 | Port lookup cache (removed by #868, see section 4) | none measured | medium | none |
| 5 | Zero-copy OOL | medium | high | stable vm_map_copy |

**Suggested sequence**: kmsg pool → direct switch.

## Post-optimization target estimate

| Configuration | estimated msg/s |
|----------------|---------------|
| Current (baseline) | ~500k |
| + kmsg pool | ~600k |
| + continuations (removed by #1078: they made it slower) | ~1.2M |
| + direct switch | ~2M |
| + port cache (removed by #868: no gain measured) | ~2.2M |

Conservative estimates, based on CMU Mach 3.0 / Mach 4 data on comparable
hardware (i486/Pentium). Modern hardware with large caches and branch
predictors might give better results.

## References

- Draves, R. et al. — "The Case for User-level Resource Management" (1993)
- Bershad, B. et al. — "Lightweight Remote Procedure Call" (SOSP 1989)
- Liedtke, J. — "On Micro-Kernel Construction" (SOSP 1995)
- OSF Mach: `ipc/ipc_mqueue.c`, `kern/sched_prim.c`, `kern/mach_msg.c`
- Draves, R., Bershad, B., Rashid, R., Dean, R. — "Using Continuations to
  Implement Thread Management and Communication in Operating Systems" (SOSP 1991)
