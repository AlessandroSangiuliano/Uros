# Micro-optimizations: what each one saved

One row per micro-optimization of a hot path: what it took out, where it is, and what it saved, as measured. A change that saves nothing measurable is listed too, with its number: a line of code has to pay for the reasoning it needs.

## How a saving is measured

- **Machine.** Bare metal, omen: i7-7700HQ, TSC at 2808 MHz, cores at 3408 MHz with `hwp_epp=0`, on AC.
- **Kernels.** Unprofiled, one per commit. All arms boot the same bundle: ipc_bench's `intra inter comb isweep icc`, with `-X`.
- **Boots.** Arms alternated (A B C D, then D C B A), four boots each.
- **The number.** Each row is the median of T/N, from ipc_bench's "(N iters, T us total)". That resolves 0.1 ns; the `us/op` column only resolves 10.
- **Units.** Cycles are TSC cycles at 2808 MHz, so 1 ns is 2.8 cycles. An inter round trip has two receives that block, so a saving per blocked receive counts twice.
- **Noise.** About ±5 ns per row with four boots. The sweep rows of inter, three repeats per boot, give twelve samples per arm and are the steadiest.
- **Layout.** Two builds also differ in where their code landed. In November arms that did not touch the hot path moved `comb` by 9 ns and `inter` by 11 ns, every boot the same way. Where a row that small is the question, one binary with a switch read at boot takes layout out of it.

## The ledger

| Change | Commit | Issue | Takes out | Saved per round trip | Status |
| --- | --- | --- | --- | --- | --- |
| A thread that blocks with a continuation is switched as i386's `Switch_context` does it: nothing saved for it, and its restart reached by a jump | `16fe677b` | #777 | The registers saved for a thread whose frames are abandoned, the frame written for it to resume through, and a `ret` into that frame that the processor had seen no call for | **inter: 30-47 ns (85-131 cycles) at every size of the sweep, median 36 ns (100 cycles); intra: 17-42 ns; comb: none (it does not block)** | Merged on 6 November (`4e8560c5`), and gone with the continuations it was for (#1078) |
| A thread resumed in its continuation starts with `sti`, and `clac` where SMAP is on, instead of `popfq` | `3528f7b6` | #777 | `popfq` at the fresh start | None measurable: +2 to +12 ns on the sweep, median +5 | Taken out: `popfq` again |
| A thread resumed from frames it saved gets its interrupt flag back by `sti` or `cli`, and `clac`, instead of `popfq` | `e8046d11` | #777 | `popfq` on every resume of saved frames, which includes the mach_msg hot path's direct switch | None measurable: comb -15 to +8 ns on four samples, sweep +3 to +11 ns | Taken out: `popfq` again |
| The per-thread port cache of mach_msg's hot path is gone: what it skipped, the space's lock, the lock-free resolve has skipped since #331 | `8f20cd51` | #868 | Four entries a thread, their lookup and two fills | Nothing measurable, by taking it out: +0.7 ns on `comb`'s null row, at most +8 ns on any row, none significant | Removed |

Measured 03/11/2026, against `9a803d02` (arm A), on `feature/777-hand-off-where-the-sender-blocks`. The first row was measured again the same day in a second session, against both A and the epic at `ccac34fd`: 30-38 ns a round trip across the sweep, and the branch as a whole about 27 ns faster than the epic.

These rows were read from `inter` and its sweep, and until #777 those rows received into 24 bytes: a null reply and its trailer are 32, so every receive ended in `MACH_RCV_TOO_LARGE` and the rows timed that error path, on both arms and since at least July. The differences above are in the switch, which both arms went through, and they stand. The totals do not, and `intra` and `inter` are to be measured again before they are compared with anything measured since.

### What the first row recovered

The continuations of #771 cost inter 50 ns at f6bd4a24. The switch was 31 of them: 40-47 TSC cycles more for every receive that blocks. The rest is the way out through the frame of a call that slept, which this ledger leaves as it is. The first row recovers more than the switch's share, because it also drops the registers that were saved for a thread blocking with a continuation, which every such switch paid before #771 as well.

### What became of the first row

Since #1078 no thread sleeps on a continuation: a receive that waits keeps its frames and wakes up in them, as before #771, and the switch that saved nothing has nobody to use it. Measured on OMEGA (i9-13900K, on its fast cores), release kernels under KVM, `ipc_bench` alone on the machine, eight boots an arm, the arms alternated and the kernel of before booted twice as often.

| ns, median of the boots | Before | Since #1078 | Difference |
| --- | --- | --- | --- |
| `intra`, null RPC | 1145 | 1094 | -52 |
| `intra`, 128 B | 1152 | 1101 | -52 |
| `intra`, 1024 B | 1178 | 1125 | -54 |
| `intra`, 4096 B | 1207 | 1155 | -53 |
| `inter`, null RPC | 1212 | 1176 | -36 |
| `inter`, 128 B | 1219 | 1178 | -41 |
| `inter`, 1024 B | 1248 | 1208 | -39 |
| `inter`, 4096 B | 1280 | 1230 | -50 |
| `comb`, null RPC | 630 | 628 | -2 |
| a null system call | 35 | 35 | 0 |

That is at one processor. At four `intra` takes 51 to 55 ns less and `inter` 31 to 46. Over the suite's 20 tests the median difference is -3.2% at one processor and -3.0% at four, where the kernel of before, booted again among the others, is 0.0% and 0.1% from itself. Of what the continuations had cost, the section above left the way out through the frame of a call that slept; that is gone with them, as such a call returns by SYSRET. `comb`, whose receives do not block, takes what it took.

On the metal, the machine at the top of this page with its eight processors, four boots an arm, the arms alternated: `intra`'s null RPC takes 1812 ns where it took 1899, and `inter`'s 1904 where it took 1977. From one size to the next `intra` takes 75 to 87 ns less and `inter` 61 to 74, `comb` is within 9 ns of what it was, a null system call takes 38 ns as before, and the median over the 20 tests is -3.6%.

The entry of a system call goes on storing the six callee-saved registers in its frame, as it has since #771: the way back does not need them any more, but whoever stops a thread that is asleep in a call reads them there. A fourth arm was the same kernel without those six stores: `intra` takes 2 ns less and `inter` 8 to 12 less at one processor, and at four there is nothing that chance does not make.

### The port cache

#868 made a hit of the per-thread port cache ask, with both ports locked, whether its mapping still held. That cost 2.4 ns on `comb`, four boots an arm, below the noise, and it left the cache reading an entry on every hit, so the question was what the cache still saved.

Two builds could not answer that. Without the cache `comb` read 11.8 ns higher, every boot the same way, but arms that do not touch the hot path had moved it by 8.6 ns. So the measure was one kernel, with a patch outside the tree that turned the lookup and the fills off from a boot value, six boots an arm, 6 November 2026. Under QEMU, with counters, a boot of these rows made 458735 hits with the cache on and none with it off.

| ns per RPC, mean of the boot | With | Without | Difference | p |
| --- | --- | --- | --- | --- |
| `comb`, null | 1154.1 | 1154.8 | +0.7 | 0.65 |
| `comb`, 128 B | 1177.1 | 1179.5 | +2.4 | 0.88 |
| `comb`, 1024 B | 1193.6 | 1199.7 | +6.1 | 0.17 |
| `comb`, 4096 B | 1293.8 | 1300.9 | +7.1 | 0.12 |
| `ccomb`, one space, one client | 1167.5 | 1174.1 | +6.6 | 0.15 |
| `ccomb`, one space, two clients | 815.3 | 816.9 | +1.6 | 0.60 |
| `ccomb`, one space, four clients | 712.4 | 707.7 | -4.7 | 0.61 |
| `ccomb`, across tasks, one client | 1373.9 | 1381.9 | +8.0 | 0.17 |
| `ccomb`, across tasks, two clients | 873.8 | 874.6 | +0.7 | 0.66 |
| `ccomb`, across tasks, four clients | 539.0 | 536.8 | -2.2 | 0.66 |

`p` is an exact permutation test over the boots. Only these rows can say: a request reaches the cache only when it sends and receives in one call on its reply port, as MIG's stubs make it. `intra`, `inter`, the sweep, `icc`, `cc` and `scale` make two calls, which is why `ccomb` was written. The cache was added in March to keep RPCs off the space's lock, and the lock-free resolve of #331 has kept them off it since June, so several clients in one space show nothing.
