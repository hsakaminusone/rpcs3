# Metal experiments re-run on Apple A18 Pro (REVIEW-VIII §6/§9, REVIEW-VII §13)

**Date:** 2026-12-09
**Device:** Apple A18 Pro (Mac17,5), 2 performance + 4 efficiency cores, 8 GB RAM, macOS 27.2 (26B123)
**GPU:** Metal 4 supported, family Apple9 (Apple10 not supported), `recommendedMaxWorkingSetSize` = 5,726,633,984 bytes (5.33 GiB), `maxArgumentBufferSamplerCount` = 500,000
**Probe:** `exp_probe.mm` in this directory (consolidated rewrite of the lost
`e1`…`e8` sources). Caveats that apply to several rows:

- Most modes use the classic `MTLCommandQueue` API, not MTL4 queues, because
  the MTL4 ObjC encoders require argument tables. Where the doc's original
  used MTL4, differences are called out.
- `e7` hang loops use a per-iteration atomic add (the compiler otherwise
  closed-forms the recurrence or eliminates the loop). Measured rate on this
  device: ~26 ns/iteration single-threaded (420M iterations = 11.18 s compute).
- Two modes did not produce usable results: e11 (skipped, needs MTL4
  argument-table encoders) and e13 (probe segfault, see below).
- `inf_compute` was stopped externally before completion (see e7 notes).

## X-1 / cross-queue event waits (e1)

| Case | Result on A18 Pro (classic queues) |
|---|---|
| Shared event, signal at 0.5 s | Runs at ~506 ms, no error |
| Plain event, signal at 0.5 s | Runs at ~512 ms, no error |
| Shared event, signal at 6 s | Command buffer errors at 5.001 s: GPU Timeout (callback error 2) |
| Plain event, signal at 6 s | Command buffer errors at 5.001 s: GPU Timeout (callback error 2) |

The M5 Pro MTL4 result (VII §13) was: shared-event waits time out silently at
~4 s with no error, plain-event at ~5 s with no error, work then runs. On this
device with classic queues both event kinds surface a timeout **error** at
5.0 s. Either the queue flavour or the chip generation changes the outcome;
the practical consequence is the same one C-26 describes: a dependent commit
that waits longer than the timeout must be treated as unsynchronised, and here
it also carries an error the caller can check.

## X-2 / residency growth (e2), including X-10 pressure runs

Classic `MTLResidencySet`; heap created mid-stream with 4 trivial command
buffers in flight, then a compute kernel touches every 16 KB page.

| Heap | newHeap | addAllocation | commit | requestResidency | first-use CPU→commit | wait |
|---|---|---|---|---|---|---|
| 64 MB | 0.049 ms | 0.001 ms | 0.016 ms | 2.5 ms | 0.006 ms | 0.58 ms |
| 256 MB | 0.064 ms | 0.001 ms | 0.007 ms | 8.5 ms | 0.004 ms | 0.86 ms |
| 512 MB | 0.061 ms | 0.001 ms | 0.005 ms | 19.6 ms | 0.008 ms | 1.21 ms |
| 1 GB | 0.079 ms | 0.001 ms | 0.004 ms | 59.4 ms | 0.009 ms | 1.14 ms |

Difference from the M5 Pro MTL4 numbers: there, `commit()` carried the
size-proportional cost (9–169 ms) and `requestResidency` was ~0. Here it is
inverted — `commit()` is flat and `requestResidency` grows ~60 µs/MB.
Either the cost moved between the two calls on this OS/chip, or the classic
and MTL4 residency paths/accounting differ. The total (commit + request)
still grows with heap size, which is the part the backend design relies on.

**X-10 (5 GiB anonymous held):**

| Heap | commit | requestResidency | first-use wait | error |
|---|---|---|---|---|
| 195 MB | 0.009 ms | 8.7 ms | 1.10 ms | none |
| 390 MB | 0.011 ms | 14.2 ms | 0.74 ms | none |

No failures and no cost explosion at 195/390 MB under 5 GiB of anonymous
pressure. The `addAllocation`-without-`commit()` silent-drop sub-case from
X-2 was **not** re-run in this probe.

## X-3 / store actions (e3)

- Debug layer off: Store→DontCare, Store→Store, and Store untouched all run.
- Debug layer on: mutating the store action after encoder creation asserts
  ("store actions known at render command encoder init time may not be
  mutated"), matching the doc exactly.

## X-4 / memoryless (e4)

Probe setup after fixes: 4× MSAA colour + depth, both memoryless, resolve to
a shared texture; pipeline `rasterSampleCount = 4`.

| Case | Debug off | Debug on |
|---|---|---|
| Clear + MultisampleResolve | runs, no error | passes |
| Load (colour and depth) | runs, no error | passes (diverges from doc, see below) |
| Memoryless in a residency set | runs, no error | passes (diverges) |

Divergence from X-4 as recorded: the doc's debug-on asserts for load and for
residency membership did not reproduce. The probe's load case loads both
attachments together and its residency case adds the texture itself; the
original probe separated colour-load and depth-load. Treat the doc rows as
still standing for those exact shapes; this run only shows the combined
shape is accepted on this OS build.

## X-5 / wake latency (e5)

Signalled by a committed trivial buffer, 100 iterations each:

| Method | p50 | p90 | p99 | max |
|---|---|---|---|---|
| `waitUntilSignaledValue` | 46.8 µs | 171.9 µs | 1200.8 µs | 1200.8 µs |
| poll `usleep(50)` | 69.9 µs | 339.6 µs | 528.6 µs | 528.6 µs |
| busy spin | 57.6 µs | 339.8 µs | 936.1 µs | 936.1 µs |

Timeouts returned after 1.15 / 5.64 / 21.0 / 101.0 ms for 1/5/20/100 ms
requests, as documented. The p99 spikes (over 1 ms on the event wait) are
not in the M5 Pro table; they look like core-placement noise on the 2P+4E
part rather than a property of the wait itself.

## X-6 / out-of-bounds access (e6, two dispatches: write, then separate read)

| Offset | Pre-read | Post-read (separate dispatch) | Errors |
|---|---|---|---|
| 0 | 0 | 171 (0xAB, persisted) | none |
| +4 KB | 171 (anomaly, see below) | 0 (dropped) | none |
| +16 KB | 0 | 171 (persisted) | none |
| +1 GB | 0 | 0 (dropped) | none |
| +16 GB | 0 | 0 (dropped) | none |
| +256 GB | 0 | 0 (dropped) | none |

Mostly matches the M5 Pro table (near writes persist, far writes drop, reads
return 0, no fault). Two differences: the +4 KB write did **not** persist
here, and its pre-read returned the previous case's byte (171) despite the
buffer being re-zeroed on the CPU — carry-over in GPU-visible memory that the
CPU memset should have cleared. Near-OOB behaviour is therefore not a clean
"writes within N KB persist" rule on this chip; the backend's host-side
clamping (C-28) remains the right defence.

## X-7 / X-9 / hangs (e7, classic queue, one scenario per process)

| Scenario | Result |
|---|---|
| Infinite fragment loop | Killed by watchdog at ~98 ms wall. This run's error: command buffer discarded (InnocentVictim). Next trivial buffer succeeds — queue alive. |
| Finite fragment, 2.1M atomic iterations (~56 ms nominal) | Killed at 109 ms wall (Discarded/InnocentVictim). The per-draw limit for this workload is below this duration. |
| 400 draws × ~131K iterations (276 ms total) | **Passes** with no error. The limit is per draw, confirmed on A18 Pro. |
| Two infinite fragment hangs | Hang 1 and hang 2 both report the hang error; the next trivial buffer is **Ignored** (submissions ignored for prior GPU errors); a fresh queue works. |
| Infinite compute | **Not measured to completion.** The run was stopped externally during the hang (it blanked the terminal, as the doc's 150 s case would). Consistent with "never killed", but no completion data. |

Answers for X-9 on this device: the per-draw fragment limit exists and is
per-draw (400-draw case passes at 276 ms total while a single ~100 ms draw
dies); one hang leaves the queue usable, two hangs get it ignored, and a
fresh queue always works — the same shape as the M5 Pro numbers, with the
first-hang error text varying between runs (Hang vs InnocentVictim discard).

## X-8 / QoS vs SCHED_RR (e8)

| Step | Reported QoS | Policy | Priority |
|---|---|---|---|
| Default thread | 33 (DEFAULT) | 1 (other) | 31 |
| After `set_qos_class_self_np(USER_INTERACTIVE)` | 33 (unchanged in this readback) | 1 | 31 |
| Child after QoS then `pthread_setschedparam(SCHED_RR, 99)` (rc=0) | 0 (UNSPECIFIED) | 2 (RR) | 99 |
| `sched_get_priority_max(SCHED_RR)` | — | — | 47 |

Matches the doc's pattern: applying RR wipes the QoS class, 99 is accepted
despite the reported maximum of 47. (The main thread's QoS readback not
changing after `set_qos_self` differs from the doc's table; the child
sequence matches.)

## X-11 / empty-stage barrier drop (e11)

**Not run.** `barrierAfterStages` exists only on MTL4 encoders, whose buffer
bindings go through argument tables; the probe did not implement that path.
The question (does an empty pass drop the barrier into it?) remains open.

## X-12 / opaque layer A/B (e12)

Offscreen 64×64 `CAMetalLayer`, 300 presented frames each way:

| Mode | Nil drawables | Errors | Avg frame |
|---|---|---|---|
| opaque = YES | 0 | 0 | 8.312 ms |
| opaque = NO | 0 | 0 | 8.312 ms |

Identical and vsync-bound (120 Hz): no observable difference without a real
display/window. This does not decide C-30.

## X-13 / residency churn race (e13)

**Inconclusive.** The probe segfaulted during the churn loop (exit 139, no
output). The probe never attached the residency set to the queue (the classic
API path used here has no equivalent of the MTL4 queue attachment the backend
uses), so the crash is most likely the probe's own fault — a buffer touched
while its set was being mutated — rather than evidence about the driver
behaviour the experiment asks about. Re-run needs the MTL4 attachment path.

## X-14 / NaN under math modes (e14)

One kernel, three compile modes; identical results in all three on this device:

- `NaN * 0.0` → `0x7fc00000` (canonical NaN preserved, not folded to 0)
- `0.0 < fabs(NaN)` → false branch (2.0), as written
- `isnan(NaN)` → true
- `1.0 / 0.0` → `0x7f800000` (+inf)

No folding was observed under Relaxed or Fast for this shape. That does not
clear C-25 generally (other shapes/expressions may still fold), but the
specific `NaN*0` / `isnan` forms are intact here.

## X-15 / sRGB view of a swizzled view (e15) — **composes**

Texture bytes (BGRA memory) R=10, G=80, B=160. Sampling results:

| View | r | g | b |
|---|---|---|---|
| Base | 0.039 | 0.314 | 0.627 |
| Swizzled (R↔B) | 0.627 | 0.314 | 0.039 |
| sRGB view **of the swizzled view** | 0.352 | 0.080 | 0.003 |

0.352 / 0.080 / 0.003 are the sRGB decodes of 0.627 / 0.314 / 0.039 — i.e.
the swizzle is applied first and the sRGB interpretation then decodes the
swizzled channels. **Views compose; they do not replace.** C-33 is real:
building an sRGB view on top of an already-swizzled view double-applies the
remap, so the backend must build format views from the root image with the
composed channel map (or account for the composition).

## X-16 / stencil-only view without PixelFormatView (e16)

- Debug layer off: `X32_Stencil8` view creation succeeds.
- Debug layer on: validation aborts — "texture usage doesn't specify
  `MTLTextureUsagePixelFormatView`".

So the usage bit is required for validation-clean code, confirming N-6's
caution: removing it trades lossless compression for a validation failure.

## Not run

- **WFE probe (VIII B-11):** not re-run in this session.
- **4K-page spawn probe (VII Q-7):** not re-run; the doc already records the
  entitlement outcome (EBADMACHO without profile, SIGKILL with ad-hoc).
- **e11, e13:** see above.

## Headline differences from the M5 Pro results

1. Residency cost sits in `requestResidency`, not `commit()`, on this
   device/API flavour — totals still grow with heap size.
2. Classic-queue cross-queue waits past ~5 s produce a timeout **error** on
   the command buffer (the MTL4 M5 Pro runs reported no error).
3. Near-OOB writes are inconsistent at +4 KB (dropped here, persisted on
   M5 Pro; +16 KB persists on both).
4. No NaN folding in any math mode for the tested shapes.
5. Swizzled-then-sRGB views compose (C-33 confirmed real).

## M-4 guest window accounting (A18 Pro, 2026-12-11)

Measured by booting the app on the A18 Pro (the log line the accounting
code prints at import):

- allocated 475136 before, 4295442432 after a 4294967296 byte import
  (**4294967296 counted** — the full 4 GiB window).
- A second boot in the same session: 183828480 before, 4478795776 after,
  again 4294967296 counted.

On this device the recommended working set is about 5.33 GiB, so the 95%
cap leaves roughly 1 GiB for every heap, texture, ring and present
resource. Counting the import (current behaviour) is correct against the
driver's own limit; the remaining lever is importing only the guest
ranges RSX can reach instead of the whole 4 GiB window.
