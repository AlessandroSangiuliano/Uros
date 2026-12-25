# What MACH_ASSERT switches, and what each thing under it is (#485)

Both targets built `CMAKE_BUILD_TYPE=Release` with `MACH_ASSERT=1`, and the
question "should Release carry assertions" had no answer while there was one
build configuration named after the one it is not. This is the record of
sorting out what was actually filed under that switch.

The mechanical half is `scripts/assert-census.py`; run it rather than trusting
the counts below, which are a snapshot. This file is the half a tool cannot
do: what each thing **is**.

## The rule

Four kinds, not three. The issue was written expecting three; reading the code
found a fourth that explains most of the damage.

| kind | belongs | may compile out |
|---|---|---|
| **invariant** | under `MACH_ASSERT` | yes — the caller is wrong, and a build may take their word |
| **integrity** | outside it, always on | **no** — it stands between corruption and a wild dereference |
| **hunt apparatus** | its own switch, default off | yes, and it should not have needed saying |
| **implementation swap** | nowhere near an assertion switch | — it is not a check at all |

The tree already knew the rule in two places before this issue: `first_free_check`
in `vm_map.c` and `vm_page_free_verify` in `vm_resident.c` are both expensive
checks behind their own runtime flag, default off. Everything below is bringing
the outliers into line with those two.

### Telling integrity from invariant

An invariant says *this cannot happen and the program is wrong if it does*. An
integrity check says *this word is not what it must be, and the next line
dereferences it*. The test is not how serious it sounds; it is whether removing
it turns a detected corruption into a followed pointer.

## What was found, and what was done

### Hunt apparatus wearing the word "assert"

Four, and together they were most of the cost.

| what | where | cost | now |
|---|---|---|---|
| #385 free-page poison | `vm_page_grab`, `vm_page_release` | **44% of a copy-on-write fault**; kernel fault 5,790 → 3,390 cycles when gated (−41%) | `VM_PAGE_POISON`, off (#482) |
| port allocation list | `ipc_port_init`, `ipc_object_destroy` | a **global mutex per port alloc and free** | `IPC_PORT_TRACK`, off |
| port debug fields | `struct ipc_port` | **96 bytes/port i386, 152 x86-64** — 41–44% of the struct; 6.7 MB of the port zone | follows `IPC_PORT_TRACK` |
| `-Z` zone poison | `ADD_TO_ZONE`, `REMOVE_FROM_ZONE` | already behind `zfree_clear`, default off — a load and a branch | left, and `-Z` now *says* when the machinery is absent |

### Integrity checks that could be compiled away

Four, now unconditional.

- **`REMOVE_FROM_ZONE`'s range check.** The free-list head is not a kernel data
  address ⇒ something wrote into freed memory, and the next line follows it.
- **`zfree`'s `from_zone_map` check.** A pointer from elsewhere about to be
  linked into this zone's free list, where the next allocation hands it out.
  Catching it here is catching it at the door.
- **`choose_thread` and `choose_pset_thread`.** `runq->count` and the bitmap say
  a thread sits at `runq->low`; if they disagree with the queue, `q->next` is
  the queue head cast to `thread_t` and the next line writes through it.

The other three of `zfree`'s checks — NULL zone, freeing into `zone_zone` — are
invariants and stay.

### Implementation swaps, which are not checks

`MACH_ASSERT` does not only add assertions. In three places it changes what the
code **is**, so that there is a function body to assert inside:

- `i386/pio.h` — the inline port accessors compile **only when assertions are
  off**, so they had never been compiled at all. They did not assemble (a
  hand-written `0x66` prefix a current assembler rejects) and did not link
  (`extern __inline__` emits a definition under `-std=gnu11`, colliding with
  `locore.S`). Fixed, not deleted, and #433 kept them: they are what a kernel
  without assertions compiles.
- ❌ `i386/AT386/mp/mp.h` — **retracted.** This entry said `MACH_ASSERT`
  selects between a call and an inline sequence for `DISABLE_PREEMPTION`, so
  that a build option decided whether i386 preempts on interrupt exit. It does
  not. That `#if MACH_ASSERT` fork sits **inside** `#if MACH_RT`, and `MACH_RT`
  is **0** on both targets — `cmake/kernel-config.cmake`, through
  `config-include/mach_rt.h`, with no `-D` on any command line. The arm that
  compiles is `#else /* MACH_RT */`, which defines all six macros as nothing.
  The fork is dead code in every kernel this tree builds, in both flavours, and
  **the two flavours do not schedule differently.**

  🔑 The error was reading the header instead of asking the build, and the
  evidence quoted for it — `_disable_preemption: ret` in the linked kernel —
  was consistent with **both** explanations, so it discriminated nothing. What
  discriminates: `interrupt.S` uses the macros 7 times and its object contains
  no preemption instruction; of every assembly object in the kernel exactly one
  mentions `preemption`, and those are the six stubs, `ret` because of a
  `#if MACH_RT` in `i386_lock.S` itself. 39 macro uses across three files
  compile to nothing. [feedback: ask the build]

  What is underneath is worse and is now **#486**: `get_preemption_level()` is
  the constant `0` on i386, and `ipi_mp_handler()` tests it to decide whether
  it may run `ast_check()` and `hertz_tick()` on a processor holding a
  scheduler lock. That guard has never been able to fire.
- `vm/vm_map.h` — `vm_map_reference` and its siblings become **functions**
  instead of macros that inline lock-and-increment. 24 call sites.

⚠️ This is why the measurement this issue owes is not "what do the assertions
cost". Part of what `MACH_ASSERT` costs is de-inlining.

### Correct already

`device/net_device.c` is the one place that got this right without being told:
its `#else` branch does not drop the unit bounds check, it rewrites it as an
explicit `if` and `panic`, because `assert()` would be dead there.

### Fields that only assertions read

Flagged by the tool's assignment heuristic and **not** defects, recorded so
nobody re-reads them: `kernel_stack_swapped_in` and `user_stack_swapped_in`
(`thread_swap.c`, `thread_act.c`) and `vm_object_template.paging_object`. The
one apparently unguarded read, `thread_act.c:1197`, is itself inside an
`assert()`. A tool cannot tell a field only assertions read from one the kernel
reads; this is the record of a person having checked.

### Behaviour that was hiding under the switch

Two, now unconditional, because they were not checks at all:

- `vm_page_grab_fictitious` set `m->fictitious = TRUE` only under
  `MACH_ASSERT || ZONE_DEBUG`, and 113 unguarded places read that field.
- `act_machine_switch_act` cleared `->lower` and `->higher` — the activation
  stack's own links, read from 55 unguarded places — only under `MACH_ASSERT`.
  (The function and the links went with OSF's migrating RPC, #1053.)

## The two kernels

`UROS_KERNEL_FLAVOR` is the knob; `CMAKE_BUILD_TYPE` is the optimisation axis
and answers a different question. Every configure prints which kernel it is
building, and the flavour drives userland's `assert()` as well — the kernel and
the userland beside it used to have opposite policies in the same build.

    cmake -DUROS_KERNEL_FLAVOR=development   # default: assertions on
    cmake -DUROS_KERNEL_FLAVOR=release       # off

**A release kernel is not a silent one.** `panic()` is in `kern/debug.c` with no
guard; `Assert()` is what sits under the switch. Every always-on check above
still fires, still prints, still backtraces. What a release kernel loses is
*earliness*: the report arrives at the consequence rather than at the cause,
where the stack no longer names the culprit. Getting a report off a machine in
the field is #373 and no setting here substitutes for it.

⚠️ Before this issue, `MACH_ASSERT=OFF` had **never once compiled**. Three
latent defects had to be fixed to make it a configuration that exists.

## The numbers

Three runs per arm, a dedicated build tree, performance governor on AC at
3993 MHz, i386, suites green and identical in both:

| | `port alloc + destroy` | `.text` |
|---|---|---|
| development | 1.34 µs/op | 786,596 |
| release | **1.28 µs/op** | **692,900** |
| | −4.5% | −93,696 (−11.9%) |

### The port tracking arm, and what it could not see

One arm differing in exactly one thing — `IPC_PORT_TRACK` on, everything else
identical — against the development baseline:

| | runs | median |
|---|---|---|
| development | 1.37 · 1.28 · 1.34 | 1.34 |
| **+ port tracking** | 1.29 · 1.50 · 1.30 | **1.30** |

The arm **with** the extra work measures **faster**. That is impossible: adding
a global mutex to port allocation cannot speed it up.

🔑 Which is what makes the run useful instead of ambiguous. The impossibility
says the instrument's noise floor is above the effect — spread 17%
(1.28–1.50) against an effect predicted below 1%. A result of *+0.03* could
have been told as "the cost of the lock"; the wrong sign removes that option.

⚠️ The conclusion is **not** "the tracking is free". It is that `ipc_bench` is
single-threaded, so the global mutex is never contended and what is being paid
is one uncontended acquisition — tens of cycles on a 1.3 µs operation. The
real cost of a global lock is contention at `NCPUS=64`, which a one-thread
benchmark cannot produce by construction. Seeing it needs either a counter
inside `ipc_port_init` (the shape of #482's `fault_profile`) or a
multiprocessor workload.

This changes no decision. The tracking stays off because it is debugging
apparatus, and its 96/152 bytes per port were measured directly with gdb
rather than inferred from a benchmark.

### On the flavour comparison

⚠️ The 4.5% is **not** what assertions cost. The two kernels also differ in
de-inlining and in whether the port tracking is compiled. Separating those
needs one arm each, not one number.

❌ This paragraph used to name a third difference — that the two flavours
preempt differently on interrupt exit — and that was wrong; see the retraction
above. The two flavours schedule identically. It changes the list of confounds,
not the conclusion: 4.5% still cannot be attributed to assertions alone.

🔑 The result that matters more than the percentage: **a release kernel boots
and passes.** 850 lines, eleven verdicts, including the `device_open_cap`
zero-token rejection, checked by presence in both logs rather than inferred
from a diff that had merely reordered it.

## Still open

- **The #385 canary** in `vm_page_release`. Same category as the integrity
  checks moved out, but its cost is a lock per page free rather than a
  comparison, and no one has measured it.

  ⚠️ Note what clause this does and does not fall under. The done-when asks for
  the cost of *what survives into Release*, and the canary does not: it is
  still inside `MACH_ASSERT`. The measurement is owed by the comment this work
  wrote, not by the issue. It wants a targeted counter, not another blunt A/B —
  the port-tracking arm above is the demonstration of what a blunt one is worth
  here.

- **What survives into Release is four comparisons** — the zone free-list range
  check, the wild free, and the run-queue check in two functions. Their cost is
  below the measurement floor of every instrument this project has, and that
  floor is now a number rather than an excuse: 17% on the benchmark above.
  Saying "a comparison costs less than 17% of 1.3 µs" is true and useless;
  measuring it needs an instrument nobody has built, and the reason to build
  one would be a suspicion, which there is not.

- **#486**. It no longer blocks a flavour A/B — the retraction above is why —
  but it is the live defect this classification turned up, and the sharper
  one: a guard against a self-deadlock that cannot fire, in the mature
  target's interrupt path.
