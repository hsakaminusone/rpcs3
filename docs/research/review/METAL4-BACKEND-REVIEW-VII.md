# RPCS3 native Metal 4 backend — Review VII

**Branch** `metal4-dev` @ `bc5a93dd9`. 14 commits since the REVIEW-VI doc commit `6d291885e`: 92 files, +5,798 / −1,784. The backend is 48,580 lines.
**Release branch** `origin/release/metal4` @ `a73cef456`, a single squash from 2026-11-28, now 9+ days and ~30 commits behind.
**Upstream reference** `RPCS3/rpcs3` master @ `ee50b804a` (2026-12-05). The fork's merge base is `63128b42f`.
**Target** Demon's Souls (BLUS30443) on a MacBook Neo: A18 Pro, 2 P + 4 E cores, 5-core GPU (Metal GPU family Apple9), 8 GB, fanless, about 4 W of sustained CPU, macOS 27.
**Dev host used for experiments** Apple M5 Pro (6 P + 12 E, GPU family Apple10), 48 GB, macOS 27.2.1, Command Line Tools SDK 27.2. There is no offline `metal` compiler, so shaders compile at runtime.

This document stands on its own. It replaces the earlier review series:
- `METAL4-BACKEND-REVIEW.md` (the original);
- `-PART2`, `-PART3`, `-FINAL`, `-VI`;
- `CPU-NATIVE-REVIEW.md`.

Every item from those documents that is still pending is restated here with its current evidence and fix. The rest are listed as fixed or obsolete in §16. Nothing needs to be read in the older documents to act on this one.

---

## How this review was done

**Static review.** The tree at `bc5a93dd9` was read directly. RPCS3 was not built or run.

**Experiments.** Eight standalone Metal 4 programs were built with metal-cpp/Objective-C++ in `/tmp/mtl4exp` and run on the M5 Pro (§13).

**KosmicKrisp.** A shallow sparse clone of Mesa's KosmicKrisp Vulkan-on-Metal driver (`/tmp/mesa-kk`) was compared area by area (§14). RPCS3's own Vulkan backend served as the parity reference.

**Investigations.** Ten subagent passes, each linked in the §19 ledger:
1. sync/readback/loss audit of the 14 commits;
2. shader/draw/pass audit of the 14 commits;
3. KosmicKrisp comparison;
4. Metal 4 API experiments;
5. whole-backend review A (resources, memory, textures, surfaces);
6. whole-backend review B (control: threads, sync, present, pipelines);
7. carry-over audit of the original review;
8. carry-over audit of Part 2 and Part 3;
9. carry-over audit of FINAL and the CPU-native review;
10. carry-over audit of the rest of REVIEW-VI.

**Own work.** My own pass over the commits, the runtime workflows and upstream's current state.

**The release scrubber**, run read-only: `selftest` passes, and `check` reports 211 files, 759 units, 0 needs-review, 0 residuals, 0 orphans, 0 empty bodies. That clean result does **not** mean the release tree compiles (R-1).

**Confidence labels.**
- **verified**: re-read in code by me.
- **reported**: a subagent's finding included as stated; plausible, not re-read.
- **measured**: an experiment result on the M5 Pro.
- **open**: needs a runtime run.

Findings that turned out to be wrong are listed in §19.8 with the reason.

**IDs.** IDs without a prefix are this document's own:

| Prefix | Meaning |
|---|---|
| R | release blocker |
| ST | stall |
| PF | performance |
| C | correctness |
| G | guarantee/robustness |
| M | memory |
| CPU | CPU emulation |
| T | tests/tooling |
| S | settings |
| X | experiment |
| K | KosmicKrisp |
| H | hack/hygiene |
| N | nitpick |
| RE | release engineering |
| U | upstream PR |

IDs from earlier documents always carry the document's name: "VI S-2", "FINAL M-5", "P2 N7", "P3 R3-12", "R1 C10" (original review), "CPU §3.4".

**Code blocks** are implementation sketches against the real names in the tree, not tested patches. The metal-cpp names used were checked in the vendored headers (`3rdparty/metal-cpp`): `NS::UnderlyingErrorKey`, `MTL4::CommandQueueError*`, `MTL::ResidencySet::requestResidency`.

---

## 0. Summary

### Where things stand

The Demon's Souls graphics bugs are fixed. The backend's draw and pass logic is careful and mostly mirrors Vulkan. The pipeline caching (binary archives, async compiles) and heap suballocation are ahead of KosmicKrisp. The 14 commits since REVIEW-VI fixed most of what that review asked for:
- dropped ZCULL hints;
- host labels;
- the PPU store hook (excised);
- thread QoS (the new code is confirmed by experiment);
- the depth-scale revert;
- ABGR4;
- the store-action contract, now compiled when the encoder closes;
- interpreter depth compare;
- the 128-bit interpreter key;
- readbacks that wait only for their own copy.

Of about 590 items raised across all seven reviews, roughly 380 are fixed or obsolete in code. Everything still pending is in this document.

### Three things are broken right now

1. **R-1 · The release build does not compile.** `7ab1b2a8e` uses three members outside EXCISE that are declared only inside EXCISE. The scrubber's `check` cannot see this.
2. **R-2 · The shared GLSL interpreter no longer compiles for Vulkan and OpenGL** when a variant uses textures. `RSX_RENORMALIZE_BIT` is defined only under `_METAL_INTERPRETER` but used outside it.
3. **ST-1 · A GPU hang becomes a permanent freeze.** `mark_device_lost` defers every loss while the present fence is pending, including errors reported by GPU feedback. After a hang that fence is never reached, so the loss is deferred forever.

### The permanent stall at spawn

```
first heavy frame at spawn, many new shaders → interpreter or compiled vertex program
  runs too long or loops (ST-2, ST-7)
  → GPU watchdog kills it (error code 1, underlying "GPU Hang"); the present commit that waits on it fails
  → present fence never reaches its value → external_fence_ready() stays false
  → every later feedback error and every 10 s CPU timeout is deferred (ST-1)
  → after 2–3 hangs Metal ignores the queue (SubmissionsIgnored); nothing detects it (ST-3)
  → guest threads spin in producer_wait with no timeout (ST-4) → permanent freeze
```

**Evidence.**
- Experiments show error code 1 is the hang watchdog. A single fragment draw is killed after about 50–70 ms on the M5 Pro. A queue that hangs 2–3 times is then ignored, while a fresh queue in the same process works.
- Cross-queue event waits never produce that error. They give up silently after about 4–5 s and run the dependent work anyway.
- The capture's feedback line for RSX commit 2876 reads "gpu started at …". Timestamps on failed commits are not fully reliable, so this is supporting evidence, not proof.
- The 390 MB upload-ring growth in that commit is a real defect (M-1). Experiments show it costs a 16–64 ms CPU hitch, not a hang.

### The sub-20 fps phase

`b3b1853f4` fixed the measured cost: readbacks wait only for their own copy. What remains:
- **Commit storm.** Every readback copy now commits, speculative ones included, and hints commit immediately. Each frame slot has 16 command buffers, so this leads to mid-frame drains (PF-1).
- **Upload volume.** About 190 MB per heavy frame through the upload ring: full surface reloads from guest memory (including every pitch change), full-chain texture clears and texture uploads. Vertex data is not part of it (PF-2).
- **Blocking work on the RSX thread:** shader translation and up to 16 ms interpreter waits (PF-3), depth mirrors that split passes (PF-5), queue-wide barriers (PF-6), CPU depth/fill work (PF-7), and a full-frame copy every flip (PF-8).
- **CPU side.** The background SPU compilers run at the top QoS class next to the PPU and SPU threads on 2 P-cores (CPU-1). Hot wait loops use `yield` (CPU-3).

Demon's Souls is SPU/Havok-bound, so the Neo's power limit caps the achievable gain. These fixes mostly recover 1% lows and stop the slide; they do not double the fps.

### Distance to a state-of-the-art default backend

Not launchable today, because of R-1 and R-2. After those come:

| Tier | Scope | Size | Effort |
|---|---|---|---|
| 1 | Must fix before Metal is the default on macOS | ~14 PRs | ~6–8 engineer-weeks |
| 2 | Parity with Vulkan | ~12 PRs | ~4 weeks |
| 3 | Best in class | ~10 PRs | ~4–6 weeks |

Scores (out of 10, §17): correctness 5, robustness 3, performance 4, memory 4, maintainability 3, testability 4, observability 6, API conformance 6, release hygiene 2.

### Top 14, in order

| # | Fix | Item |
|---|---|---|
| 1 | Fix the release build; make the scrubber compile the scrubbed tree | R-1, RE-2 |
| 2 | Fix the shared GLSL for VK/GL; glslang define-matrix test | R-2 |
| 3 | Never defer a loss reported by GPU feedback; bound CPU-timeout deferral | ST-1 |
| 4 | Classify hang vs ignored via the underlying error; recreate the queue or lose cleanly | ST-3 |
| 5 | Bound the fragment and vertex interpreters and compiled vertex programs | ST-2, ST-7 |
| 6 | Port VK's offloader deadlock branch; `producer_wait` with timeout and loss checks | ST-4 |
| 7 | StageAll consumer at unknown successors; carry producer stages past empty passes | C-1, C-5 |
| 8 | Chunked, capped upload ring with a correct high-water mark; `requestResidency` | M-1, G-13 |
| 9 | Depth-mirror generation; `stream_ring` generation | C-2, C-3 |
| 10 | Conditional-render predicate correctness | C-4 |
| 11 | Commit readbacks on map only; hint deadlines; pool waits on the oldest buffer | PF-1, C-6 |
| 12 | Diagnostics OFF by default and compiled out of release | H-1 |
| 13 | SPU LLVM workers off the top QoS class; `scoped_priority` restores the right class | CPU-1, CPU-2 |
| 14 | Regenerate `release/metal4` from HEAD, fast-forward only, with provenance trailers | RE-1 |

---

## 1. The backend in one page

These are the names the rest of the document uses.

**Threads.**
- **RSX thread:** FIFO, draw encoding, readbacks, texture cache.
- **Present thread** (`named_thread`): composes and presents.
- **Display-link acquire thread** (`MTLPresenter.cpp:81`).
- **Link workers:** `pipeline_jobs`, UTILITY QoS.
- **Archive flush worker.**
- **Dev watchdog.**
- **Guest threads:** PPU/SPU. They fault into the backend through `on_access_violation` (`MTLSync.cpp`) and wait in `producer_wait` (`MTLFlushQueue.h`).

**Queues and timelines.**
- **Two MTL4 command queues:** RSX (`command_recorder`) and present (its own recorder, `MTLDevice.cpp:312`). Each has a completion `SharedEvent`.
- **Cross-queue ordering:** the present commit waits on the RSX value that fills its source. The next RSX frame-open waits on the present value. `MTLTimeline.h` holds the bounded CPU wait: 2 ms slices of `waitUntilSignaledValue`, minimum 1 s, 10 s default.
- **Per-slot command buffers:** 3 frame slots, each with up to 16 command buffers (`max_slot_command_buffers`). When the pool is exhausted, `next_buffer` waits for the slot's previous frame.

**Submission.** `commit_open_buffer` → `commit_slot`:
1. flush residency;
2. publish the recent-submit record;
3. commit with `MTL4CommitOptions` and a feedback handler (`on_feedback`);
4. signal the completion event.

Readbacks commit their copy at encode time (`commit_readback_copy`). Labels and hints commit through the dependency scheduler (`commit_due`).

**Passes.** Render passes open with store action Unknown. The pass graph decides store actions at `close_encoder` (`describe_pass` / `apply_store_plan`). `close_encoder` always emits a producer barrier, whose consumer stages are chosen from the next encoder's kind. The `pass_scheduler` carries hazard edges that could not be emitted inside an encoder.

**Resources.**
- `resource_manager` suballocates placement heaps: 32 MB shared and 128 MB private blocks, with dedicated heaps for large requests.
- A persistent residency set (capacity 256) is committed before each commit. Removals are gated on the completion timeline.
- The 4 GiB guest window is imported no-copy and made resident, plus up to 1024 per-mapping imports.
- Each frame slot has an upload ring (`alloc_upload`) for textures, surface loads and staging. Constants and vertices use separate rings (`constants_heap`, `stream_ring`, `byte_ring`).

**Draws.**
- `end_draw` (`MTLDrawPrepare.cpp:1268`, 1719 lines) prepares state, programs and textures.
- `emit_geometry` (`MTLDrawEmit.cpp:1897`, 1491 lines) uploads windows and constants and encodes each subdraw.
- Argument tables use a fixed slot map (31 buffers, 51 textures, 16 samplers). Binders write only changed slots.

**Shaders.**
- **Compiled path:** RSX ucode → GLSL (shared decompilers) → glslang → SPIR-V → SPIRV-Cross → MSL → `newLibrary`.
- **Interpreter:** the shared GLSL interpreter with Metal extensions, keyed by a 128-bit block key.
- **Pipelines:** `MTL4Compiler`, with binary archives through `PipelineDataSetSerializer` and lookup archives.

**Present.**
- `present_frame` (795 lines) snapshots the source into a 3-entry ring and hands it to the present thread.
- The present thread composes into a drawable delivered by `CAMetalDisplayLink` and commits on the present queue with `waitForDrawable`/present.
- The layer is opaque, 3 drawables.

**Diagnostics.** A large dev layer, `MTL_DEBUG_LOGS` / `MTL_PERF_ENABLED`, `MTL_PROBE_*`, is marked with `EXCISE` / `TODO(excise)`. `.metal4-release-scrub.py` removes it for the squashed `release/metal4` branch.

---

## 2. Release blockers

### R-1 · The scrubbed release tree does not compile · **Blocker · verified**

**What.**
- `MTLCommandRecorder.cpp:4014–4016`, in `commit_slot` and outside any EXCISE block:
  ```cpp
  const u64 wait_value = m_pending_wait_value.exchange(0, std::memory_order_relaxed);
  auto* const wait_event = m_pending_wait_event.exchange(nullptr, std::memory_order_relaxed);
  const u64 wait_signaled_issue = m_pending_wait_signaled.exchange(0, std::memory_order_relaxed);
  const u64 wait_signaled_commit = wait_event ? wait_event->signaledValue() : 0;
  ```
- The three members are declared only inside `EXCISE-BEGIN fault-witness-wait-target` (`MTLCommandRecorder.h:862–877`). Their only writer (`:2650–2656`) is inside EXCISE as well.
- Introduced by `7ab1b2a8e` (present witness).

**Why the scrubber missed it.** `check` catches orphaned *definitions* and unbalanced ranges. It does not catch a *use* of an identifier that is declared only inside an excised range.

**Fix.**
1. Move the four lines, and every use of `wait_value`, `wait_event`, `wait_signaled_issue` and `wait_signaled_commit` in `commit_slot` (the recent-submit fields and the feedback witness), into a new `EXCISE-BEGIN fault-witness-wait-commit` range. Default the corresponding `recent_submit` fields to 0 in release.
2. Add the compile gate and identifier gate from RE-2.

### R-2 · The shared interpreter GLSL breaks VK and GL texture variants · **Blocker for the other backends · verified**

**What.**
- `#define RSX_RENORMALIZE_BIT 5` sits inside `#ifdef _METAL_INTERPRETER` (`Program/GLSLInterpreter/FragmentInterpreter.glsl:123–136`).
- It is used at `:483` (`_texture`) and `:564` (`_textureLod`), inside `#ifdef WITH_TEXTURES` but outside every Metal ifdef.
- VK (`VKShaderInterpreter.cpp:390`) and GL (`GLShaderInterpreter.cpp:410`) define `WITH_TEXTURES`, so glslang rejects the undeclared identifier. No other file defines the macro.
- This is P2 N21's gate done incompletely.

**Fix.** Renormalization is Metal-only today, so wrap both uses:
```glsl
#ifdef _METAL_INTERPRETER
	if (TEST_BIT(texture_parameters[ur0 + texture_base_index].flags, RSX_RENORMALIZE_BIT))
	{
		...
	}
#endif
```
If the behaviour should be shared, move the define out of the Metal block, and confirm VK/GL give the flag bit the same meaning.

**Prevent recurrence (T-1).** Run glslang on the interpreter source with each backend's define set: VK and GL `WITH_TEXTURES|WITH_FLOW_CTRL|WITH_STIPPLING`, Metal with `_METAL_INTERPRETER`. `test_rsx_metal4_interpreter.cpp` already links glslang.

### R-3 · The release branch is stale and has no provenance · **High · verified**

- `origin/release/metal4` is `a73cef456`, a single squash from 2026-11-28. The local `release/metal4` (`e6fd9ca7b`, 11-16) has diverged from it.
- Testers run code that is 9+ days and ~30 commits old, with no mapping from a release commit back to its dev commit.
- The fix is RE-1 (§12).

---

## 3. The permanent stall

### 3.1 Evidence

| Fact | Source |
|---|---|
| Present 2769 failed with error code 1, ~536 ms after commit; it waited on RSX 2876 | Second capture (2026-12-06) |
| RSX 2876's own cross-queue wait (on present 2768) was already satisfied when it was committed | Capture |
| 2876's feedback line reads "gpu started at …". The printer emits "never started" when `gpu_start == 0` (`MTLCommandRecorder.cpp:4304–4311`). At the moment of the present failure the dump showed 2876 at `0.000` because its feedback had not arrived. Timestamps on failed commits are unreliable. | Capture + code (verified); treat "started" as supporting, not proof |
| RSX feedback arrived ~11 s after the present failure | Capture |
| 2876 was the first heavy frame on slot 2 (346 draws); its upload ring doubled from 195 to 390 MB mid-frame | Capture |
| Error code 1 is `MTL4::CommandQueueErrorTimeout`; for a hang the underlying error is `kIOGPUCommandBufferCallbackErrorHang` | X-7 (measured) |
| A single fragment draw is killed after ~50–70 ms; 400 draws × 3.5 ms (1.4 s) in one pass are fine | X-7 |
| Compute is never killed (no feedback after 150 s) | X-7 |
| After 2–3 hangs a queue rejects everything within ~0.04 ms (underlying code 5, SubmissionsIgnored); a new queue works | X-7 |
| Cross-queue event waits give up **silently** after ~4 s (shared event) or ~5 s (plain event), then run the work with `error == nil` | X-1 |
| `rs.commit()` costs ~40–165 µs per MB of CPU; 390 MB ≈ 16–64 ms | X-2 |
| `addAllocation` without `commit()` drops GPU writes silently, with no error and no hang | X-2 |
| Removing an allocation while a command buffer uses it: no error, writes still land | X-2 |
| The backend never reads `NSUnderlyingErrorKey` (no match in `Emu/RSX/MTL`) | Verified |
| `mark_device_lost` returns early whenever `!external_fence_ready()` (`:2667`), including when called from `on_feedback` (`:4328`) | Verified |
| Interpreted fragments allow 65,536 iterations per pixel; the vertex interpreter has no iteration bound; compiled vertex programs use `while (true)` | Verified |

**Open timing question.** On the M5 Pro a hung fragment draw is killed within ~70 ms, but 2876's feedback came ~11 s later on the A18 Pro. One of three things is true:
- the A18 Pro watchdog behaves differently;
- the long work was compute (no watchdog), with a later fragment portion timing out;
- 2876 made slow progress rather than hanging.

The ST-3 logging change records 2876's start/end and underlying code, which decides it. Re-running X-7 on the A18 Pro decides the per-draw budget.

### 3.2 Ranked hypotheses for the trigger

1. **A shader running too long inside 2876 (most likely).**
   - The fragment interpreter allows 65,536 steps per pixel: ~6×10¹⁰ steps for a 720p pass at the bound.
   - The vertex interpreter is iteration-unbounded, and compiled vertex programs loop on `while (true)` with guest-controlled jumps.
   - Spawn is when interpreter coverage and new programs peak.
   - The A18 Pro GPU is roughly a quarter of the M5 Pro's, so even legitimate heavy interpreted full-screen work can cross a ~60 ms per-draw budget.
   - KosmicKrisp documents an M5 shader-compiler crash or hang on `while(true)` (WA2).
2. **A hazard from the narrowed barrier (C-1/C-5) or the same-pass predicate (C-4)** feeding garbage into a draw. More likely corruption than a hang, unless garbage reaches indices or counts.
3. **Wiring the 390 MB ring under memory pressure.** The rings total ~1.03 GB of wired shared memory (225+225+195+390 MB), plus the old ring until 2876 completes, plus guest imports, on 8 GB, with no `requestResidency`. Fits a slow start, not a 10 s hang.
4. **Residency-set mutation on the RSX thread while the set is attached to the present queue** (`MTLGSRender.cpp:496`). Synchronisation requirements are undocumented. Low (X-13 tests it).
5. **Removing a heap the present queue still uses.** `garbage_collect` gates removal on the RSX timeline only. Low; X-2 saw no fault.
6. **The commit storm (PF-1).** It slows everything, but cannot alone hang for 11 s.

### ST-1 · The loss deferral swallows real GPU errors · **High · verified**

```cpp
// MTLCommandRecorder.cpp:2660
void command_recorder::mark_device_lost(const char* why, u64 waited_value)
{
	if (m_resources && !m_resources->external_fence_ready())
	{
		rsx_log.warning("Metal 4: %s timed out while the present fence is pending; deferring the loss", why);
		return;
	}
	...
```

**Callers:**
- `begin_frame` (`:2561`);
- the probe watchdog (`:2781`);
- pool reset (`:2814`);
- `recycle_slot` (`:2855`);
- `flush_for_readback` (`:3044`);
- `sync_label` (`:3704`, `:3720`);
- **`on_feedback` (`:4328`)**.

**Failure.**
- RSX commit N hangs. The present commit that waits on N never signals, so `external_fence_ready()` stays false forever.
- Every feedback error and every 10 s CPU timeout returns early, and `m_device_lost` is never set. Each later wait spends 10 s and defers again.
- Related: `begin_frame` returns with `m_frame_open == false`, so every later `begin_draw` calls `open_frame` and waits another 10 s.
- `end_draw` (`MTLDrawPrepare.cpp:1269`) never checks `m_frame_open`, so draws keep encoding into a slot that was never recycled.

**History.** The deferral was REVIEW-VI's own advice, meant for **CPU** timeouts while a drawable is slow. Putting it inside `mark_device_lost`, which feedback also calls, made it swallow GPU errors.

**Fix.**
```cpp
// MTLCommandRecorder.h
enum class loss_source : u8 { cpu_timeout, gpu_feedback, device_removed, watchdog };
void mark_device_lost(const char* why, u64 waited_value, loss_source source);
std::atomic<u32> m_deferred_losses{0};

// MTLCommandRecorder.cpp
void command_recorder::mark_device_lost(const char* why, u64 waited_value, loss_source source)
{
	// A CPU timeout while the present fence is pending may be a slow drawable, so it
	// is deferred once.  GPU feedback is authoritative and is never deferred.
	if (source == loss_source::cpu_timeout && m_resources && !m_resources->external_fence_ready()
		&& m_deferred_losses.fetch_add(1, std::memory_order_relaxed) == 0)
	{
		rsx_log.warning("Metal 4: %s timed out while the present fence is pending; waiting once more", why);
		return;
	}
	...
}
```

- `on_feedback` passes `gpu_feedback`, and the `MTLDeviceWasRemovedNotification` observer passes `device_removed`.
- Reset `m_deferred_losses` when `begin_frame` sees `external_fence_ready()` true.
- `open_frame`: `if (m_device_lost.load(std::memory_order_acquire)) return false;` before any await.
- `end_draw`: `if (!cmd.frame_open()) return false;`.

**Test.** In `test_rsx_metal4_device_lifecycle.cpp`, stick `external_fence_ready` at false. Assert that a feedback loss sets the flag at once, and that a second CPU timeout sets it too.

### ST-2 · Interpreter loops are not bounded within the watchdog · **High · verified**

**Fragment interpreter.**
```glsl
// FragmentInterpreter.glsl:729
if (uint(ip) >= instruction_count || ++instruction_guard > 65536u) { discard; return; }
#ifdef WITH_FLOW_CTRL
if (ip == test_addr) { ip = jump_addr; ... }                 // :738 jump target from guest ucode
else if (ip == loop_end_addr) { ... ip = loop_start_addr; }  // :747
#endif
inst.words = ((fp_instructions[ip] << 8) & ...) | ...;       // :760 unchecked fetch
```
The literal fetch `fp_instructions[ip + 1]` (`:291`) is unchecked too.

**Vertex interpreter.**
```glsl
// VertexInterpreter.glsl:446 — address-bounded, not iteration-bounded; BRA/CAL (:529–570) can cycle
while (current_instruction >= 0 && current_instruction < 544)
```

**Defects.**
1. After a jump, the fetch at `:760` reads out of bounds once. X-6 shows far out-of-bounds reads return 0, so this is undefined program flow rather than a fault, but the pattern is fragile.
2. 65,536 iterations per fragment cannot fit a ~60 ms per-draw budget at 720p on a 5-core GPU.
3. If SPIRV-Cross lowers `discard` to demote semantics, `return` is the only exit, and code motion past it reintroduces the hang.
4. The unconditional `discard` in the loop body disables early-Z and hidden-surface removal for every interpreted fragment. The stipple path already shows the alternative: set a flag, then discard after the loop.
5. The 65,536 cap silently discards legitimate long loops (255 iterations × a ~400-instruction body) with no counter.
6. Upstream's fragment interpreter (`while (!inst.end)`) and vertex interpreter have no iteration bound at all, so this is an upstream bug too (U-3, U-4).

**Fix: fragment.**
```glsl
const uint kMaxSteps = MTL_INTERPRETER_MAX_STEPS;   // injected define; default 4096 (8 passes over 512 instructions)
uint steps = 0u;
bool aborted = false;
// inside the loop, AFTER the WITH_FLOW_CTRL rewrites and before the fetch at :760
if (uint(ip) + 1u >= instruction_count || ++steps > kMaxSteps)   // +1 covers the literal block at ip+1
{
	aborted = true;
	break;
}
// after the loop
if (aborted) { discard; }
```
Count aborts in a per-frame `device atomic_uint*` at a spare argument slot, read it back with the frame, and log once per frame.

**Fix: vertex interpreter.**
```glsl
uint vsteps = 0u;
while (current_instruction >= 0 && current_instruction < 544)
{
	if (++vsteps > 4352u) { gl_Position = vec4(0.0, 0.0, 2.0, 1.0); return; }   // 544 × 8; clipped vertex
	...
}
```

**Host side.** At block staging (`MTLDrawPrepare.cpp:2138–2166`), copy first and hash the copy (C-10). Reject programs whose measured length exceeds `instruction_count`.

### ST-7 · Compiled vertex programs loop on `while (true)` · **High · verified**

**What.**
- For any vertex program with branches, the shared decompiler emits `int jump_position = N; while (true) { … }`, and guest `BRA` instructions rewrite `jump_position` (`Program/VertexProgramDecompiler.cpp:547–560`, `:680–692`).
- A branch cycle in the guest program, or garbage ucode, becomes a GPU hang. It is also the exact shape of KosmicKrisp WA2.
- Fragment programs are already bounded (`for (i < rep_count ≤ 255)`, `FragmentProgramDecompiler.cpp:1581`).
- Upstream emits the same code, so this is an upstream PR (U-5).

**Fix.** Add `bool bounded_branch_loop` to the decompiler properties. Set it in `MTLVertexProgram.cpp:300/478` next to `require_explicit_invariance`, and bump `MTL_GENERATOR_VERSION` (`MTLDevice.h:75`).
```cpp
AddCode("uint _vp_steps = 0u;");
AddCode("while (true)");
AddCode("{");
if (m_prog_props.bounded_branch_loop)
	AddCode("if (++_vp_steps > 4352u) { gl_Position = vec4(0., 0., 2., 1.); return; }");
```

### ST-3 · No hang/ignored classification and no queue recovery · **High · verified + measured**

**What.**
- `on_feedback` formats `feedback->error()` but never reads `userInfo()[NSUnderlyingErrorKey]`. It cannot tell apart:
  - a hang (code 1, underlying hang);
  - an ignored queue (code 1, underlying code 5);
  - AccessRevoked (5), DeviceRemoved (4) or OutOfMemory (3).
- Per X-7, an ignored queue fails every later commit in microseconds, while a fresh `MTL4CommandQueue` works.

**Fix.**
```cpp
enum class gpu_fault { none, hang, ignored, access_revoked, removed, oom, other };

static gpu_fault classify(NS::Error* error)
{
	if (!error) return gpu_fault::none;
	const auto top = static_cast<MTL4::CommandQueueError>(error->code());
	if (top == MTL4::CommandQueueErrorAccessRevoked) return gpu_fault::access_revoked;
	if (top == MTL4::CommandQueueErrorDeviceRemoved) return gpu_fault::removed;
	if (top == MTL4::CommandQueueErrorOutOfMemory)   return gpu_fault::oom;
	if (auto* info = error->userInfo())
	{
		if (auto* u = static_cast<NS::Error*>(info->object(NS::UnderlyingErrorKey)))
		{
			// Observed on macOS 27.2.1: underlying MTL4CommandQueueErrorDomain code 5 with
			// "(00000004:kIOGPUCommandBufferCallbackErrorSubmissionsIgnored)", and
			// "(00000003:kIOGPUCommandBufferCallbackErrorHang)" for a hang.
			if (u->code() == 5 || contains(u, "SubmissionsIgnored")) return gpu_fault::ignored;
			if (contains(u, "Hang")) return gpu_fault::hang;
		}
	}
	return top == MTL4::CommandQueueErrorTimeout ? gpu_fault::hang : gpu_fault::other;
}
```
Log the full `localizedDescription()` of both errors once per fault, together with the commit's GPU start/end.

**Policy.**

| Fault | Action |
|---|---|
| `hang` | Count it, keep the queue, skip the frame. Treat a second hang within N seconds as `ignored`. |
| `ignored` | Recreate the queue (below). |
| `access_revoked` / `removed` / `oom` | Lose the device immediately; no deferral, no retry. |

**Queue recreation** (no device teardown):
1. Stop recording.
2. Create a new `MTL4CommandQueue` with the same descriptor.
3. Re-attach the persistent and layer residency sets (`residency_manager::attach`).
4. Signal the completion `SharedEvent` from the CPU to the last known-good value so waiters unblock.
5. Drop the frame's recorded work.
6. Mark every surface whose last writer was a failed commit as dirty, so it is re-initialised from guest memory.
7. Resume.

This sits between "freeze" and "leak the renderer" (G-5). It must also run for the present queue.

### ST-4 · Guest fault path: offloader deadlock, unbounded waits, races · **High · verified absence + reported**

**What.**
- `MTLSync.cpp:335–503` has no branch for the DMA offloader thread faulting. VK handles it (`VKGSRender.cpp:1093–1113`, serviced at `:1198`):
  ```cpp
  ensure(!(m_queue_status & flush_queue_state::deadlock));
  m_offloader_fault_ctx = ctx;
  m_offloader_fault_range = g_fxo->get<rsx::dma_manager>().get_fault_range(is_writing);
  m_queue_status |= flush_queue_state::deadlock;
  while (m_queue_status & flush_queue_state::deadlock) { utils::pause(); }
  ```
  With multithreaded RSX on, the offloader can fault into a page whose flush needs the RSX thread while the RSX thread waits on the offloader.
- Guest threads call `textures.invalidate_address(m_frame_resources->recorder, …)` with the RSX thread's recorder (VK passes a secondary list), and read `m_frame_resources` with no synchronisation.
- `producer_wait()` in `MTLFlushQueue.h` does `utils::spin_wait(processed, …); received = true;`:
  - `received` is a `volatile bool` written outside the lock and read under it in `remove_if`, which is a data race;
  - there is no timeout and no loss check.
- The shutdown leak branches (`MTLGSRender.cpp:644`, `:659`) return without `release_cpu_state_on_loss()`, so spinners are never woken and pages stay protected.
- `unprotect_all_cpu()` is a deferred `mm_protect` that only lands at the next `rsx::mm_flush()` (H-7).

**Fix.**
1. **Offloader branch** in `on_access_violation`, before the guest-thread path:
   ```cpp
   if (g_fxo->get<rsx::dma_manager>().is_current_thread())
   {
       ensure(!(m_queue_status & flush_queue_state::deadlock));
       m_offloader_fault_ctx = ctx;
       m_offloader_fault_range = g_fxo->get<rsx::dma_manager>().get_fault_range(is_writing);
       m_offloader_fault_cause = is_writing ? rsx::invalidation_cause::write : rsx::invalidation_cause::read;
       m_queue_status |= flush_queue_state::deadlock;
       while (m_queue_status & flush_queue_state::deadlock) { utils::pause(); }
       return true;
   }
   ```
   Service it in `do_local_task` like VK: flush the range, `rsx::mm_flush()`, clear the deadlock bit.
2. **Guest threads never encode.** Add `texture_cache::invalidate_address_deferred(range, cause)` that only computes `sections_to_flush` and queues the request, asserting no encoder use off the RSX thread. Publish frame resources through `std::atomic<frame_resources*>`.
3. **`producer_wait`:**
   ```cpp
   std::atomic<bool> received{false};
   bool producer_wait(const std::atomic<bool>& lost)
   {
       for (u32 spin = 0; !processed.load(std::memory_order_acquire); ++spin)
       {
           if (lost.load(std::memory_order_relaxed) || Emu.IsStopped()) return false;
           if (spin < 4096) { utils::pause(); }
           else { processed.wait(false, std::memory_order_acquire); }
       }
       received.store(true, std::memory_order_release);
       return true;
   }
   ```
   The RSX side does `processed.store(true); processed.notify_all();`. `release_cpu_state_on_loss()` completes and notifies every pending request.
4. **Shutdown:** every exit of `on_shutdown` calls `release_cpu_state_on_loss()` then `rsx::mm_flush()`.

### ST-5 · Upload-ring doubling under pressure (the 390 MB event) · **Medium-High · verified**

- Doubling creates a standalone shared buffer of 2× capacity mid-frame. `make_persistent` + `flush()` → `commit()` then costs 16–64 ms of RSX-thread CPU at 390 MB (X-2).
- The high-water bug shrinks it back to ~9 MB, so the next heavy frame repeats the growth.
- The full fix is M-1.
- **Cheap A/B first:** pre-size each slot's ring to 256 MB at init, behind a dev setting, and see whether the stall rate changes. This isolates hypothesis 3.

### ST-6 · The RSX thread faults on its own protected page every frame · **Medium · open defect**

**What.**
- `MTLSync.cpp:342–345`: "the RSX thread faults on this page while it owns it, every frame, and the access that reaches a protected page is still to be found." The flush then runs in place (`can_flush = is_current_thread()`, `:347`).
- The author's captures saw only guest-thread faults at `0xc13ab840`. But the comment and the in-place path still exist. So does the encoder-provenance code that drops draws when "a guest read ended the open pass" (`MTLDrawEmit.cpp:3140–3168`).

**Fix path.**
1. In the in-place branch (EXCISE), record the first 32 occurrences: faulting PC symbol (`backtrace()` frames 2–4), range, and the section's protection and context.
2. Usual culprits:
   - a CPU `memcpy` from guest memory inside `upload_texture_data` on a section it just protected;
   - a hash check reading guest memory;
   - the vertex window reading a protected index range.
3. `pass_restarts` is already a release counter (`MTLStats.h:26`, incremented at `MTLDrawEmit.cpp:3164`). Make its target 0, and fail the measurement run otherwise.

### ST-8 · Guest-fault census for the readback storm · **Medium · reported**

**What.**
- Readbacks per frame grew from 0.34 to 3.84 for a single 1 KiB target (Demon's Souls' 16×16 exposure target at `0xc13ab840`).
- `b3b1853f4` makes each wait cheaper but doesn't change the count, and with PF-1 each readback is also a commit.
- `on_access_violation` keeps only totals (`MTLSync.cpp:424–431`).

**Fix.**
- In the deferred path after `invalidate_address`, add an EXCISE block that logs the first 32 faults: address, cause, `sections_to_flush.size()`, and per section the base, size, format, context and `is_flushable()`.
- Keep a 64-entry address→count map, dumped every 300 frames with the number of distinct addresses.
- Add release counters `deferred_faults` and `readbacks` to the existing stats line.

**Remedy, depending on the result:**
- if the number of aliases grows, retire overlapping stale copy-in sections when a new section is created;
- if the per-address rate grows, re-lock a flushed section only after a later GPU write, as VK does.

**A/B.** The "Disable Dynamic Exposure" patch removes the reader entirely.

---
## 4. Performance

### 4.1 What `b3b1853f4` changed (verified)

```cpp
// MTLTextureCache.cpp
void cached_texture_section::publish_readback(command_recorder& cmd)
{
	m_readback_cmd = &cmd;
	m_readback_value = cmd.commit_readback_copy();
}
// MTLCommandRecorder.cpp:2960
u64 command_recorder::commit_readback_copy()
{
	const u64 value = commit_open_buffer("readback");
	if (value) { m_pass_graph.begin_segment(); }
	return value;
}
```

- `map_synchronized` (`MTLTextureCache.cpp:1220`) now waits only for `m_readback_value`. The queue runs in order, so the wait still covers every earlier commit, but not work recorded after the copy. That is correct.
- The cost: a commit and a pass-graph segment break at every `publish_readback` (four sites), including speculative copies that are never mapped. With Write Color Buffers on, that is several per frame.
- The design REVIEW-VI suggested was different: a dedicated small-target blit with its own fence, committed only at the read.

### 4.2 Where the ~190 MB per heavy frame comes from (verified)

`stats.upload_bytes` and the submit record's `upload X/Y` count the recorder's `alloc_upload` ring. Vertex data goes through `stream_ring` (`MTLConstants.cpp`), and transform constants live in `constants_heap`. Neither touches this ring.

| `alloc_upload` caller | Purpose |
|---|---|
| `MTLTextureCache.cpp:283` | `upload_texture_data` staging |
| `:525`, `:555` | depth-plane decode staging |
| `:649` | `clear_texture` CPU-filled staging |
| `MTLSurface.cpp:927/958/997/1034` | `load_background`, reloading a surface from guest memory |
| `MTLSurface.cpp:1354/1372` | `write_to_memory`: **dead code** (C-32) |
| `MTLCommandRecorder.cpp:972` | resolve-params overflow (16 B) |
| `MTLCommandRecorder.cpp:1504/1565–1568` | typeless/depth pack staging |

So the volume is texture uploads, full-chain clears and surface background reloads.

### PF-1 · Commit storm and the 16-buffer pool drain · **High · verified**

**Sources of commits:**
- `commit_readback_copy`, once per copy, speculative included;
- hints with no deadline, committed at local-task cadence (`on_local_task` every 64 FIFO cycles → `commit_due` → `commit_pending_labels`); the old 50 ms rate limit is gone;
- label boundaries in `open_pass` (`:3227`);
- semaphore-acquire waits with the 150 µs deadline (`MTLSync.cpp:183`);
- the ZCULL backstop, `sync_label` and `flush_for_readback`.

**The pool.** `max_slot_command_buffers = 16` (`MTLCommandRecorder.h:589`). When a slot uses all 16, `next_buffer` (`:2810`) calls `await_value(slot.completion_value, …)`, a full drain of the slot's previous frame in the middle of the current frame.

**Fix.**
1. **Speculative readbacks don't commit.**
   - Split `publish_readback` into `record_readback(cmd)`, which stores `m_readback_value = cmd.open_commit_value()` (the value the open buffer *will* signal), and `ensure_readback_committed()`.
   - `map_synchronized` calls the second one. It commits only when the copy is still in the open buffer (`cmd.open_commit_value() == m_readback_value`), then waits.
   - For a target this small (16×16), a dedicated GPU→shared blit committed at the read is equivalent and simpler.
2. **Hint deadlines.** `request_commit(now + 1 ms)` for ZCULL hints and labels with no CPU waiter. Commit immediately only when a CPU waiter exists (`producer_wait` or `sync_label` blocked).
3. **The pool waits on the oldest buffer, not the slot.**
   ```cpp
   if (slot.buffers_used == max_slot_command_buffers)
   {
       const u32 oldest = slot.buffer_cursor;
       if (!await_value(slot.buffer_values[oldest], wait_budget::short_wait)) { ... }
       // reuse that buffer
   }
   ```
   Alternatively raise the cap to 64. Command buffers are cheap; only the allocator must be reset after the slot completes.
4. **Counters:** `commits_per_frame`, `pool_waits_per_frame`, `readback_commits_per_frame` (release stats).

### PF-2 · ~190 MB per frame through the upload ring · **High on 8 GB · verified attribution**

**Causes, in likely order:**
1. **Surface background reloads.**
   - `load_background` stages a full surface from guest memory every time.
   - `surface_cache_traits::convert_pitch` (`MTLSurfaceCache.cpp:254–259`) never converts on the GPU. It sets `erase_bkgnd` and rebuilds from guest memory, so **every pitch change becomes a full reload**. VK converts on the GPU.
2. **Full-chain texture clears.** When fewer mips are supplied than expected, `clear_texture` (`MTLTextureCache.h:938–959`, `.cpp:596–660`) CPU-fills a full staging buffer for every level before the real upload. That roughly doubles the bytes, and also runs on reuse for contexts that aren't shader reads (`:834`). The 3D count bug (C-14) sends every 3D upload down this path.
3. Texture uploads proper, and DXT expansion when BC is unavailable (`MTLFormats.cpp:1053`).

**Fix.**
- **`load_background`.** The guest window is already an `MTL::Buffer` (`dev.window().buffer`), so copy from it directly:
  ```cpp
  encoder->copyFromBuffer(window, base_addr, rsx_pitch, rsx_pitch * target_h,
                          MTL::Size::Make(target_w, target_h, 1), upload->value(), 0, 0, MTL::Origin());
  ```
  For byte-swapped formats, run `swap_bytes` into a GPU temporary, not ring staging. Skip the load when the first draw's scissor covers the surface and the first operation is a clear.
- **`convert_pitch`.** A compute copy between pitches (`copy_typeless` with a different row pitch). Return the new surface instead of discarding.
- **`clear_texture`.** Clear only the *missing* levels, with `fillBuffer` into a reusable zero buffer or a render pass with `LoadActionClear`. No CPU fill.
- **Instrumentation.** `alloc_upload(size, align, upload_tag tag)` with a per-tag byte counter printed in the 300-frame block. That turns attribution from inference into measurement.
- This also folds in the original review's H5.2: surface DMA through the shared uploader.

### PF-3 · Shader work on the RSX thread · **High during spawn · reported, sites spot-checked**

| Site | What blocks |
|---|---|
| `MTLProgramPipeline.cpp:1269`, `:1316` | Decompile + glslang + SPIRV-Cross for every new program, in every mode |
| `MTLShaderInterpreter.cpp:947–1018` | Interpreter variants: GLSL→SPIR-V→MSL on the RSX thread; only MSL→library is async |
| `MTLDrawPrepare.cpp:1769` | `interpreter_link_wait_ms{16}`: up to 16 × 1 ms sleeps, at most once per draw (the two waits at `:1905` and `:1915` are mutually exclusive) |
| `MTLDrawPrepare.cpp:1931` | Interpreter-only mode falls back to a synchronous full compile |
| `MTLProgramPipeline.cpp:541` | `ensure_library_sync` waits up to 10 s |
| `MTLCommandRecorder.cpp:933`, `MTLBlit.cpp:295–338` (`:324`, `:367`), `MTLFill.cpp:224`, `MTLOverlays.cpp:321` | Internal pipelines are built lazily on first use. Blit formats are partly warmed (`MTLBlit.cpp:213–229`); fill, overlay and resolve are not. |
| Interpreter control variants (8 combinations) | Not prebuilt; first use links |

**Interpreter refusals that remain:**
- vertex textures;
- texture formats that need the compiled path;
- EMULATE_DEPTH_RANGE, PROGRAMMABLE_BLENDING, LOGIC_OP;
- shadow, redirected or multisampled textures, ROP_MULTISAMPLED;
- `mrt_buffers_count == 0`;
- alpha func "never";
- translation failure.

**Fix.**
1. Move decompile → glslang → SPIRV-Cross into `pipeline_jobs` (`MTLProgramPipeline.cpp:631`). On the RSX thread, a miss becomes `lookup(key)` → `enqueue(key, ucode_copy)` → `pending`.
2. Replace the 16 ms wait with: draw with the generic interpreter variant if it is linked, otherwise skip the draw and count it. Never block.
3. Pre-link all 8 interpreter control variants and every internal pipeline at `on_init`: blit formats from `get_compatible_*`, fill, overlays, resolve. With archives (`setLookupArchives`), the second run costs microseconds.
4. Shrink the refusal list. Vertex textures and logic op are the common ones; logic op can use framebuffer fetch (`[[color(0)]]`), which the compiled path already uses (`MTLShader.cpp:125–135`).
5. Link workers at `QOS_CLASS_USER_INITIATED` while a draw waits on them, otherwise `UTILITY`.

### PF-4 · Vertex path · **Medium · reported**

- **No zero-copy streams.** Streams Metal can express (stride ≤ 2048, aligned, a native format) could bind `window + guest_offset` with no `stream_ring` copy.
- **The vertex cache.** It honours `Disable Vertex Cache` (`MTLDrawEmit.cpp:1121`). `purge_range` is a linear scan per write barrier, and there is no purge on PPU writes (same as upstream VK's weak cache). Fix C-3 first; the cache is unsound until then.
- **One stray `0xFFFFFFFF` index** can widen the upload window to ~1M vertices (C-9).

### PF-5 · The depth mirror splits the pass on every refreshed draw · **Medium-High · reported**

- The mirror runs before the absorb check (`MTLDrawPrepare.cpp:2197–2205`). `mirror_depth` opens a compute encoder, which ends the render pass, whenever the depth changed.
- With depth writes on plus depth bounds or emulated compare, every draw costs a pass split, a full-surface copy and a queue barrier.
- Every sampled depth surface also keeps a full mirror forever (M-7).

**Fix.**
- Refresh once per pass (at pass open), keyed on C-2's depth generation.
- When the pass doesn't write depth, bind the depth attachment's texture directly instead of a copy.
- Native `setDepthTestMinBound:maxBound:` exists only on GPU family Apple10 (M5/A19 and later). KosmicKrisp uses it there (`kk_cmd_draw.c:1527–1533`). The A18 Pro is Apple9, so the Neo still needs the mirror path fixed. Use native depth bounds on Apple10+ as a fast path (K-9).

### PF-6 · Barrier granularity · **Medium · reported counts**

**Queue-wide StageAll.** There are 23 StageAll uses across 47 barrier sites. The queue-scope ones with a StageAll producer are:
- labels (`:3791`);
- the flip snapshot (`MTLPresentFrame.cpp:725`);
- the present pass (`:1911`);
- the depth mirror (`MTLSurface.cpp:265`);
- copies (`MTLSurface.cpp:461`, `MTLTextureCache.cpp:1371`, `MTLCommandRecorder.cpp:1061/1089`);
- present (`MTLPresent.cpp:347/395`);
- the default `m_encoder_writes = StageAll` (`.h:930`).

**Per-call barriers.**
- `upload_texture_data` dispatches `swap_bytes` per subresource, each with barriers.
- `copy_transfer_regions_impl` issues a StageAll→Blit queue barrier per call.

**Why it matters.** A queue-scope StageAll producer stops the next pass's vertex work from overlapping the previous pass's fragment work, which is the main overlap a tile-based GPU has.

**Fix.**
- Track producer stages per resource in the existing 64-entry write table, and use encoder-scope barriers inside a command buffer.
- Batch subresource swaps into one dispatch over the staging span, with one barrier.
- Keep queue-scope StageAll only at command-buffer boundaries (C-1).

### PF-7 · Synchronous CPU work on the RSX thread · **Medium · reported**

**Sites:**
- depth decode on upload (`MTLTextureCache.cpp:520–574`);
- depth encode on readback (`copy_texture`);
- a full staging `memset` per readback (`:895–904`);
- CPU depth decode in `load_background`;
- `clear_texture` CPU fill slice by slice (`:596–674`);
- every depth transfer declined by `supports_transfer` (`MTLBlit.cpp:610`) and done on the CPU;
- the remaining CPU deswizzle (FINAL A-6).

**Fix.**
- Route depth both ways through the existing `m_depth_to_pack` / `m_pack_to_depth` kernels.
- Use `fillBuffer` instead of CPU fills.
- Clear only rows not written instead of a full memset.
- Add depth blit pipelines that write `[[depth(any)]]` from the fragment shader.

### PF-8 · Present path · **Medium · reported**

**Problems:**
- `snapshot_present_source` (`MTLPresentFrame.cpp:593`) copies the full frame every flip.
- `CAMetalDisplayLink` has no `preferredFrameRateRange`, so it ticks at 120 Hz on ProMotion. The presenter drops all but the newest drawable (`MTLPresenter.cpp:285`), and `presentAfterMinimumDuration` (`:403`) is layered on top. That is two pacing sources and twice the wakeups on a fanless machine.
- A 500 ms back-pressure wait in `submit_present_request` (`:1601`) runs on the RSX thread.
- `update_vsync` takes `m_presenter_mutex`, while the acquire side can hold it for a refresh interval.
- **Sampler invalidation every flip (`:1427–1430`) is deliberate and must not simply be removed.** `textures.on_frame_end()` and the surface-cache `trim()` can destroy an image a texture unit still has bound (FINAL F-1).

**Fix.**
```objc
// MTLMetalLayer.mm, when the display link is created
link.preferredFrameRateRange = CAFrameRateRangeMake(guest_hz, guest_hz, guest_hz);   // 59.94 or 50
```
- Drop `presentAfterMinimumDuration` while the display link drives pacing.
- Present from the surface directly, held until the present fence. VK blits once inside the present pass. The present queue already waits on the RSX event, so the snapshot copy no longer buys safety.
- Back-pressure becomes a ring that drops the oldest pending flip on overflow.
- Have `on_frame_end()` and `trim()` return whether they destroyed anything, and invalidate samplers only then (or on an anisotropy/LOD-bias change). This keeps F-1 safe.
- Replace the vsync mutex with an `std::atomic<u32>` mailbox.
- Snapshot-ring reuse is also gated on the global external fence (`MTLPresentFrame.cpp:622`). G-8 fixes that.

### PF-9 · Thread classification in the backend · **Medium on 2P+4E · reported**

| Thread | Location | Now | Should be |
|---|---|---|---|
| Display-link acquire | `MTLPresenter.cpp:81` | unnamed, no QoS | USER_INTERACTIVE, named |
| Present (`named_thread`) | — | inherited | USER_INTERACTIVE |
| Link workers | `MTLProgramPipeline.cpp:631` | UTILITY | USER_INITIATED while a draw waits, else UTILITY |
| Archive flush | `MTLDevice.cpp:678` | none; pops LIFO | BACKGROUND, FIFO (N-14) |
| Watchdog | `MTLCapture.cpp:157` | none | dev only (H-1) |

X-8 measured that QoS and `SCHED_RR` are mutually exclusive: whichever is applied last wins. `sched_get_priority_max(SCHED_RR)` reports 47 while 99 is accepted and clamped to 63. Never add `setschedparam` to RSX, PPU or present threads. The emulator-wide thread policy is in §7 (CPU-1, CPU-2).

### PF-10 · 16 KB pages force hash protection on most textures · **Medium · reported**

- `requires_page_aligned_protection = true` (`MTLTextureCache.h:46`). Sections not aligned to 16 KB fall back to hash protection: a full FNV `fast_hash_internal` on every `sync_protection` lookup (`Common/texture_cache.cpp:27–39,70–71,196–258`).
- On the lock path, the 16 KB rounding also covers neighbouring guest data, causing false faults at about 5.7 µs each (CPU §3.7).

**Fix.**
- Hash a sampled subset (Vulkan-style fast sampling), or hash only the aligned middle and lock the aligned part.
- Cache the hash per section with a write epoch from `vm` write tracking, and skip rehashing when no CPU write happened since.
- Count partial-host-page sections and false-sharing faults per 16 KB page. Above a threshold, switch that page from protect-on-write to hash-on-use. The counter is also an upstream PR (U-9).

### PF-11 · Per-draw CPU cost · **Medium · reported, corrected**

**Per draw:**
- surface barrier tests;
- several encoder validity checks;
- a `fragment_key` copy;
- pipeline lookup;
- `samples_open_pass` (attachments × referenced textures);
- `prepare_draw_phase`;
- the pass-key check.

**Per subdraw:**
- **two** constant-ring allocations (`params`, `vs_params`, `MTLDrawEmit.cpp:2199–2200`); the vertex and fragment contexts are latched by validity;
- `stage_fragment_constants` (463 lines);
- an `attrib_data` memcpy;
- two binder diffs;
- `setArgumentTable` (latched);
- `encode_subdraw`.

**Good.** Binders write only changed slots, binds and state are latched per encoder, and pipeline dependencies are resolved before encoding.

**Bad.** With diagnostics on (the default), about half of `end_draw` (1719 lines, ~694 diagnostic) and `emit_geometry` (1491, ~854 diagnostic) is diagnostics. `watch_encoder` RAII and `MTL_PERF_SCOPE` run on every subdraw, even at probe level 0.

**Unknown.** Whether the per-draw path does any heap allocation (REVIEW-VI claimed none; unverified). Measure with Instruments Allocations.

**Target.** Under 1 µs per subdraw on A18 Pro after H-1, measured with `os_signpost` intervals. Add release counters `env_uploads`, `state_sets` and `table_binds` (FINAL phase 3).

### PF-12 · Linear scans and drains in allocators · **Low-Medium · reported**

- `heap_pool::allocate` scans all blocks and spans first-fit, inserting zero-length spans (`MTLResourceManager.cpp:181–215`, `:199`).
- The temporary pool lookup is linear (`MTLTextureCache.h:1079–1093`).
- Guest-import eviction does `min_element` over 1024 imports, a full `rebuild_guest_pages` and a 4 KB-page `unordered_map`. `process_pending_mappings` takes a mutex on every `guest_buffer_for` (`:754–767,788,826`).
- `sync_label` scans labels linearly (`:3664`); `write_label` fully drains when the label region wraps (`:3599`).

**Fix.**
- TLSF or size-class free lists in the heap pool.
- Index temporaries by `(format, w, h)`.
- Imports: an LRU list, an incremental index at 64 KB granularity, and an atomic "pending" flag to skip the mutex.
- Labels: a free list with per-label commit stamps instead of a wrap drain.

### PF-13 · Redundant pipelines from uniform-only state in the key · **Medium · verified**

**What.**
- `same_blend_state` (`MTLPipeline.cpp:20–29`) compares and hashes `alpha_test_enabled`, `logic_operation` and `shade_mode`.
- `apply_blend_state` (`MTLBlendState.cpp:97–123`) never puts them into the Metal descriptor; the shader reads the logic op from the blend block (`MTLDrawEmit.cpp:3135`).
- Changing any of them therefore builds an identical pipeline again: pure compile stutter.

**Fix.**
- Drop the three fields from `same_blend_state`, `MTLPipeline.h:107–110` and `MTLProgramPipeline.h:331–334`. Keep `logic_op_enabled`.
- Before hashing, canonicalise factors and equations to One/Zero/Add for attachments with blending disabled, or when logic op is enabled.

### PF-14 · Index conversion on the CPU · **Medium · reported**

`draw_command_visitor` (`MTLDrawEmit.cpp:242–660`) widens, swaps and expands indices on the RSX thread, competing for the P-cores (FINAL A-7).

**Fix.** A compute pre-pass that reads from the guest window into the index ring, with a CPU-reference test per primitive type. Keep the CPU path for tiny draws.

### PF-15 · Present conversion allocates a buffer every flip · **Medium · verified**

**What.** When the source format differs, `MTLPresentFrame.cpp:256–293` creates a new shared buffer (`:261`) every flip and copies texture → buffer → texture (P3 R3-12 alternative, P3 §6.4b).

**Fix.**
- When texel sizes match and the source has `PixelFormatView`, or the pair is sRGB↔linear, cache `tex->newTextureView(expected_format)` per `(texture, format)` and sample that.
- Otherwise keep the buffer path, with a persistent per-eye `MTL::Buffer* m_flip_staging[2]` that only grows.

### PF-16 · Drawable delivery holds one of three drawables idle · **Low-Medium · open (needs a runtime check)**

**What.**
- `maximumDrawableCount = 3` (`MTLMetalLayer.mm:265`), with `preferredFrameLatency = 2` (`:485`).
- The presenter always holds the newest delivered drawable (`MTLPresenter.cpp:96–108`), while one is being composed and one is on screen.
- The queue-level `wait(drawable)` is issued at acquire (`MTLCommandRecorder.cpp:3125`) (P3 §6.4c/§6.4e).
- An idle held drawable starves `nextDrawable` at 3 frames in flight, which would show up as irregular present pacing.

**Fix.**
- Make delivery demand-driven. The present thread sets `m_acquire_request = true` at the top of `present_compose`. The display-link callback keeps a drawable only when `m_acquire_request && !m_acquired`; otherwise it releases it immediately, returning it to the pool.
- Move `m_queue->wait(drawable)` to just before the composition's commit.

### PF-17 · Ring fills run inside the open render pass · **Medium · reported**

**What.**
- `stage_vertex_upload` (`MTLDrawEmit.cpp:1092`) and `stage_fragment_constants` (`:1432`) still run while the render encoder is open.
- Faults are already prevented by the pre-pass invalidation (`MTLDrawPrepare.cpp:2319`).
- Any copy those fills trigger still splits the pass with a tile store and reload (original R3 / §9.3).

**Fix.**
- Split `execute_pipeline_dependencies` into `update_cpu_state()` and `encode_gpu_work()`.
- Call the first, plus both staging functions, from `prepare_draw_phase` (`:963`) before `open_pass`.
- Cache the results in `frame.subdraw_staging[]` for `emit_geometry`.
- Target `pass_restarts == 0`.

### PF-18 · Whole-frame render graph: decide · **Low priority · decision needed**

- Done: store actions compiled at close and memoryless transients (VI §7.5, FINAL A-5).
- Not done: merging compatible passes, and declaring a whole frame before encoding it.

**Recommendation.** Defer until C-1, C-5, PF-5, PF-6 and PF-17 land. If pursued, record `draw_packet`s per pass during the frame (pipeline, argument-table deltas, draw args). At flip or commit, compile loads, stores and barriers from the declared attachment and resource sets, then encode. Put it behind a dev flag, and measure `pass_restarts` and store bytes from the pass-graph stats line.

### PF-19 · Smaller bandwidth items · **Low**

- Round internal scratch, flip-scratch (`MTLPresentFrame.cpp:480–495`) and temporary allocations up to 8 px with `utils::align(w, 8)`, keeping the logical extent separately (original §8.4).
- Hoist the remaining copies out of passes (original §9.3); covered by PF-17.

### PF-20 · Neo-specific budget notes

- Demon's Souls is SPU/Havok-bound, and the Neo sustains about 4 W of CPU. GPU time matters mostly through the interpreter: a 5-core GPU running a per-pixel interpreter loop on full-screen passes is where frame time and the watchdog (ST-2) meet.
- CPU-side wins on 2 P-cores come from keeping compile and background threads off the P-cores (CPU-1, CPU-5) and not spinning (CPU-3).

---

## 5. Correctness

### C-1 · End-of-encoder barrier narrowed when the next encoder is unknown · **High · verified** (found independently by four passes)

```cpp
// MTLCommandRecorder.cpp:3966–3975
const MTL::Stages consumer_stages = next_is_render_pass
	? (MTL::StageVertex | MTL::StageFragment)
	: (MTL::StageBlit | MTL::StageDispatch);
emit_producer_barrier(m_encoder, barrier_spec{ m_encoder_writes, consumer_stages, MTL4::VisibilityOptionDevice, true });
```

**Failure.**
- `next_is_render_pass` is false at submit, readback, label commits and compute opens. A render pass in the next command buffer or frame that samples or overwrites this pass's attachments then has no edge.
- `pass_scheduler::begin_frame` clears `m_carried` (`MTLPassScheduler.cpp:38–48`).
- The frame-open wait is on present value N−1, not N.
- Attachment loads (the tile stage) are missing from the render consumer set even when the next pass is known.
- The comment cites `kk_cmd_buffer.c:266` for an ALL→ALL barrier, which KosmicKrisp doesn't have (H-9).

**History.** Introduced by `5f7602880` (REVIEW-VI P-8). FINAL P-9 and the original's R3 had asked for narrowing; the "Conservative barriers" A/B switch that would have caught this was removed.

**Fix.**
```cpp
MTL::Stages consumer_stages = MTL::StageAll;                // unknown successor: full backstop
if (m_pending_next_pass)
	consumer_stages = MTL::StageVertex | MTL::StageFragment | MTL::StageTile;
else if (m_pending_next_is_copy_or_dispatch)
	consumer_stages = MTL::StageBlit | MTL::StageDispatch;
```
Alternatively open every command buffer with one `emit_queue_barrier(StageAll → StageAll)`, about one per commit. Pass the successor kind to `close_encoder` explicitly (H-8). Verify with Metal validation and a GPU timeline capture.

### C-5 · Barriers on stages with no work are dropped · **Medium · KosmicKrisp-documented**

**What.**
- KosmicKrisp: "Metal … will just drop the barrier if there's no work for a stage" (`kk_cmd_buffer.c:508–544`, flushed at end of command buffer `:64–104`). KK therefore carries pending producer stages forward.
- RPCS3's `m_encoder_writes` is fixed when the encoder opens (`:3284`, `:3493`), not set from the stages that actually ran.
- Example: compute → a render pass with no draws (clear only) → compute. The barrier into the empty pass may be dropped.

**Fix.**
- Track used stages per encoder: Vertex|Fragment in `encode_subdraw`, Dispatch on dispatch, Blit on copy.
- At close, OR any producer whose consumer had no work into `m_carried_producers`, and include that in the next encoder's first barrier.
- Turn clear-only passes into `LoadActionClear` on the next real pass instead of an empty encoder.
- Confirm with experiment X-11.

### C-2 · Depth mirror reused after newer depth writes · **High · verified logic**

**What.**
- `mirror_depth` reuses its copy while `m_depth_mirror_serial == write_serial` (`MTLSurface.cpp:241–273`).
- `write_serial` is bumped only in `on_write`/`on_write_fast` (`surface_utils.h:675,721`), and `surface_store.h:1515` returns early (`if (write_tag >= cache_tag && !m_invalidate_on_write) return;`). Only the first write after a framebuffer bind bumps it.
- Failure: A writes depth → B compares (mirror copied) → C writes depth with no bump → D compares against a stale mirror. Affects depth compare and depth bounds.

**Fix.**
```cpp
// MTLSurface.h
u64 m_depth_generation = 0;
void note_depth_write() { ++m_depth_generation; }
// MTLDrawPrepare.cpp near :2983 (draw with depth write) and MTLGSRender.cpp:1292 (clear)
if (ds && rsx::method_registers.depth_write_enabled()) ds->note_depth_write();
// mirror_depth
if (m_depth_mirror && m_depth_mirror_generation == m_depth_generation) return m_depth_mirror;
```

### C-3 · Vertex cache hands out offsets into a reallocated ring · **High · verified**

**What.**
- The cache check (`MTLDrawEmit.cpp:1115–1166`) keys on `persistent_stream().generation()`.
- `stream_ring::alloc` (`MTLConstants.cpp:~111–152`) replaces `m_buffer` (`m_retired.push_back(m_buffer); m_buffer = next;`) but never increments `m_generation`. Only `byte_ring` (`:217`) and the ring at `.h:228` do.
- The capacity is 8 MB (`MTLConstants.h:527`), so a mid-frame grow is plausible.

**Fix.** `++m_generation;` where `m_buffer = next;`, plus a unit test that forces a grow.

### C-4 · Conditional-render predicate is wrong in four ways · **High · reported (spot-checked)**

1. **Same-pass read.**
   - `MTLZCULL.cpp:281` zeroes the counter on the CPU, and the visibility result resolves at end of pass or commit. A draw in the same pass or commit reads 0 and is culled (`MTLVertexProgram.cpp:395`).
   - Fix: if the query's commit value is still the open one, bind the all-ones "pass" word.
2. **Multiple sources.**
   - `MTLGSRender.cpp:899` uses `sources.front()`; VK sums all.
   - Fix: reduce into a predicate word with a tiny compute dispatch after the sources' passes end, or use all-ones when `sources.size() > 1`.
3. **Interpreter.**
   - The vertex interpreter ignores the predicate, and `supports_hw_conditional_render = true` disables the core CPU skip (`RSXCoreRenderer.cpp:355–363`).
   - Fix: test the predicate word in the interpreter's vertex prologue (emit a clipped vertex), or skip interpreted draws on the CPU while a predicate is active.
4. **Counter reuse.**
   - Gating considers only writes.
   - Fix: stamp each counter with `last_predicate_read_value` and gate reuse on the maximum of the write and read values.

### C-6 · A readback timeout is ignored and stale bytes reach guest memory · **Medium · call site verified**

**What.**
- `flush_deferred_readback` (`MTLTextureCache.cpp:1204`) discards the result of `await_readback_value` and runs `apply_deferred_encode`.
- `commit_open_buffer` returns 0 when lost, and in the readback path `value == 0` means "nothing to wait for", which hides loss too (G-11).

**Fix.**
```cpp
if (!cmd.await_readback_value(m_readback_value))
{
	rsx_log.error("Metal 4: read-back for 0x%x timed out; guest memory left unchanged", get_section_base());
	m_deferred_encode.reset();
	return false;
}
```
Make `commit_open_buffer` return `std::optional<u64>`, with `nullopt` meaning lost.

### C-7 · MSAA depth bounds binds a 2D texture type to a multisampled mirror · **Medium · reported**

- `ROP_MULTISAMPLED` is set only for depth compare (`RSXGraphEngine.cpp:968`).
- With MSAA depth plus depth bounds, both paths declare `texture2D` (`MTLShaderInterpreter.cpp:338`, `MTLFragmentProgram.cpp:215–224`) for a `TextureType2DMultisample` mirror (`MTLSurface.cpp:186`).
- Fix: set the bit for depth bounds too and use `texture2DMS` + `texelFetch(…, gl_SampleID)`, or refuse MSAA depth bounds with a log line.

### C-8 · A missing mirror leaves slot 50 unbound · **Medium · reported**

- The mirror is bound only `if (sampler && mirror._impl)` (`MTLDrawPrepare.cpp:2196–2205`). The read is a `texelFetch`, so the sampler condition is unnecessary.
- Fix: drop the sampler condition. If the mirror is missing, drop the draw or clear the DEPTH_COMPARE/DEPTH_BOUNDS bits.

### C-9 · Vertex window arithmetic wraps · **Medium · reported**

- `stage_window` computes `count = max - min + 1` in u32. A u32 index `0xFFFFFFFF` with restart disabled yields 0, so stale vertices are read.
- Converted strips mask `(word + index_base) & 0xFFFFF` (`MTLDrawEmit.cpp:~173`). One stray `0xFFFFFFFF` widens the window to ~1M vertices (~32 MB) and reads guest memory far past the buffer.
- Fix: compute the span in u64 and clamp it to `0x100000`. When `span > 16 × index_count`, upload only the referenced vertices and remap the indices.

### C-10 · Interpreter block staging TOCTOU and draw drops · **Medium · reported**

- The rehash at `MTLDrawPrepare.cpp:2138–2148` reads live guest memory, and the `memcpy` at `:2166` reads it again.
- On mismatch the draw is dropped (`interpreter-fragment-mutated`) after the vertex block was allocated, and drops continue until a re-prefetch.
- Fix: copy first, hash the copy, and on mismatch set `fragment_program_ucode_dirty` and re-analyse in the same draw.

### C-11 · A residency removal can evict a reused pointer · **Medium · ordering verified**

- `make_persistent` calls `addAllocation` immediately; removals queue in `m_removals` and apply in `flush()` (`MTLResourceManager.cpp:355–386`).
- If an address is reused before the flush, the queued removal evicts the new allocation, and per X-2 its GPU writes are silently dropped.
- Fix: in `make_persistent`, `std::erase(m_removals, allocation);`. Better, retain queued removals (`retain()` on queue, `release()` after remove).

### C-12 · The copy-encoder write-after-read check misses undeclared reads and views · **Medium · reported**

- `:3447–3449` checks only reads declared through `read`. `read == nullptr` records nothing, and identity is the raw pointer, so a view never matches its root.
- Fix: assert a non-null `read`, and key by `texture->parentTexture() ?: texture`.

### C-13 · Unsupported MSAA counts fold to 4× without updating the layout · **Medium · reported**

`supported_sample_count` (`MTLSurface.cpp:73–75`) returns 4×, but `samples_x`/`samples_y` keep the guest mode. Derive them from the host count, or use 1× with a warning.

### C-14 · 3D uploads always look partial · **Medium · reported**

For 3D, `expected = mipmaps × depth` (`MTLTextureCache.h:921–925`), but the shared layout emits one subresource per mip (`TextureUtils.cpp:642–654`). Use `layer_count = 1` for 3D.

### C-15 · A failed background load marks the surface ready · **Medium · reported**

`load_background` returns void and has early returns (`MTLSurface.cpp:851–1126`), and `initialize_memory` marks the surface ready anyway (`:806`). Return `bool`; on failure clear to the format default, then mark ready.

### C-16 · `swap_bytes` failures are ignored in surface paths · **Low-Medium · reported**

`MTLSurface.cpp:1050`, `:1395`. Check the result and fall back as the texture path does.

### C-17 · Silent scaled-copy degrade; typeless copies clear the destination · **Medium · reported**

- `MTLTextureCache.cpp:811–834`: a failed scaled copy becomes a clamped partial copy with no log.
- A refused typeless copy clears the destination (`:1495–1510`).
- Route typeless copies through the existing pack kernels (`MTLCommandRecorder.cpp:1533–1680`), and log once per format pair.

### C-18 · Depth↔RG16 typeless copies are refused · **Medium · reported**

Still refused, and the destination is cleared at `MTLTextureCache.cpp:1500` (FINAL M-5e). Add a `shuffle_32_16` kernel route in `copy_typeless`, as VK's `copy_image_typeless` does.

### C-19 · ZCULL returns a partial count after a full drain · **Medium · reported**

`get_occlusion_query_result` (`MTLZCULL.cpp:328/353`) logs and returns a partial count. Return "not ready" so the core retries, as VK does.

### C-20 · The present fence pair can be read torn · **Low-Medium · reported**

`settle_external` stores the event and the value as two separate atomics (`MTLResourceManager.cpp:1045`), read separately at `:1061–1074`. Use a seqlock, or one `std::atomic<u128>` holding `{event_index, value}`.

### C-21 · The feedback handler touches RSX-owned state · **Medium · reported**

`on_feedback` runs on Metal's dispatch thread. It calls `dump_fault_witness`/`dump_hang_witness`, which read RSX state at probe level ≥2. `find_recent_submit` has an ABA race on the 32-entry ring, and the loss path reads `m_completion_sequence` non-atomically. Record `{value, status, gpu_start, gpu_end, code, underlying}` atomically into a lock-free mailbox, and do the rest on the RSX thread.

### C-22 · The present thread calls into RSX core state · **Medium · reported**

`RSX(m_ctx)->overlay_manager()` at `MTLPresentFrame.cpp:1684/1913`. Snapshot the overlay draw list on the RSX thread when the flip is queued.

### C-23 · Process-global retired-view ring · **Low-Medium · reported**

`MTLHandles.h:81–91` (`retired_view_ids[64]`, `texture_view_serial`) is shared by both resource managers, though the comment says "both ends run on the RSX thread". Make it per manager and assert the owning thread.

### C-24 · Unaligned 16-bit index offsets (KosmicKrisp WA13) · **Medium · reported**

Index out-of-bounds guarantees fail for buffers not 32-bit aligned (FB23291220, still active on macOS 27). Unwidened 16-bit subrange draws can start at a 2-byte offset (`MTLDrawEmit.cpp:1394–1395`). When `offset & 3`, copy the indices aligned into the ring, or widen to 32-bit.

### C-25 · Relaxed math folds NaN (KosmicKrisp WA14) · **Medium · reported**

- The compiler folds `NaN*0.0` and `0.0 < abs(NaN)` even in relaxed mode, and RPCS3 defaults to Relaxed (`MTLDevice.cpp:40–46`, `MTLShader.cpp:37–49`).
- The integer guards added for the original review's C1 (`FragmentProgramDecompiler.cpp:964`) don't cover this.
- Related: the interpreter's NaN test uses `isnan` (`FragmentInterpreter.glsl:303`), which fast or relaxed math may fold.

**Fix.**
- Wrap the mul and guard helpers in `#pragma METAL fp math_mode(safe)` (original §13.1), or compile affected programs with `MTL::MathModeSafe`.
- Replace `isnan(v)` with `(floatBitsToUint(v) & 0x7fffffffu) > 0x7f800000u`; this is also an upstream PR (U-6).
- Measure the cost before switching globally (X-14).

### C-26 · GPU-side cross-queue waits give up silently after 4–5 s · **Medium · measured (X-1)**

**What.** Waits encoded with `m_queue->wait(event, value)` (`:2657`), and the present queue's wait on RSX values, end silently after ~4 s (shared event) or ~5 s (plain event). The dependent work then runs with `error == nil` and reads incomplete data.

**Fix.** In feedback, for commits that carried a wait:
- check whether `GPUStartTime − commit_time ≥ 3.9 s`;
- check that `wait_event->signaledValue() >= wait_value`.

On a mismatch, flag the commit as "ran unsynchronised" and treat its outputs as dirty.

### C-27 · MTL4 encoders don't retain pipeline states · **Medium · measured (X-6) + audit**

**What.** A temporary PSO set on an MTL4 encoder silently did nothing once released.

**Where to audit.** Every `setRenderPipelineState`/`setComputePipelineState` whose object might be released before the commit completes:
- pipeline-cache eviction;
- interpreter variant replacement;
- lazily built internal pipelines being replaced.

**Fix.** A per-commit keep-alive list (`std::vector<NS::SharedPtr<NS::Object>>`) released when the commit's value completes. The `library_slot` lifetime fix (`MTLProgramPipeline.h:55`) covers libraries, not PSOs. `pipeline_jobs` also keeps a raw program pointer (`MTLProgramPipeline.cpp:748`), guarded by an assert option.

### C-28 · Near out-of-bounds GPU writes land in neighbouring memory · **Medium · measured (X-6)**

Writes 4–16 KB past a buffer persisted, far out-of-bounds writes were dropped, and out-of-bounds reads return 0. Clamp guest-controlled indices on the host before dispatching internal kernels: `swap_bytes`, depth pack/unpack, typeless copy, resolve, and the conditional-render reduction.

### C-29 · The sampler cache is unbounded; a nil sampler binds an empty unit · **Medium · reported**

The key includes float LOD and bias (`MTLSamplerState.h:134`, `.cpp:443–458`). Past `maxArgumentBufferSamplerCount` (~2048), `newSamplerState` returns nil and the unit is silently empty. Quantise to 1/256, add an LRU cap of ~1024, keep a fallback sampler, and log once. Also replace the hand-written `operator==` (`:406`, one 300+-character line) with `= default`, keeping the hash's field list in sync.

### C-30 · Opaque layer (KosmicKrisp Metal 4 presentation workaround) · **Low-Medium · verified**

`MTLMetalLayer.mm:260` sets `opaque = YES`. KosmicKrisp sets `NO` to "work around a Metal bug when presenting through Metal4" (`wsi_common_metal.c:896–903`). Add a dev switch and A/B it against presentation stalls and corruption (X-12).

### C-31 · Sample mask ignored for stencil without colour (KosmicKrisp WA7) · **Low · reported**

Depth/stencil-only passes that rely on the sample mask need a memoryless DontCare dummy colour attachment, or a shader `discard` fallback.

### C-32 · Dead surface write-back path with latent bugs · **verified dead**

- `surface_store::write_to_dma_buffers` (`Common/surface_store.h:970`) has no callers. That makes these dead:
  - `surface::write_to_memory` (292 lines);
  - `write_render_target_to_memory`;
  - `merge_bo_list` (`MTLSurfaceCache.cpp:276–313`).
- They contain two latent bugs:
  - a stale-MSAA-resolve read (VK asserts at `VKRenderTargets.cpp:848`);
  - a `merge_bo_list` that computes `base = n·BlockSize` when every entry is null.
- Delete them (H-10).

### C-33 · An sRGB view of a swizzled view may compose swizzles · **Medium · open (probe)**

**What.**
- Section textures are swizzled views (`MTLTextureCache.h:344`).
- The sRGB path calls `get_format_view()` on such a view (`MTLTextureCache.cpp:1691`). That calls `value()->newTextureView(fmt, …, m_view_channels)` on the view itself (`MTLHandles.cpp:106`).
- If Metal composes the parent's swizzle with the new one, gamma textures with a non-identity channel map sample permuted channels (P2 T8 caveat).

**Fix.**
- Probe first (X-15).
- Build from the root with the composed channels (`texture* root = m_image ? m_image : this;`), and cache per `(format, remap.encoded)` on the root. That also settles N-5's single-entry cache.

### C-34 · Present sources of a different size are dropped · **Low · reported**

A source with a different bytes-per-pixel is logged and left alone (`MTLPresentFrame.cpp:213–220`). Fall back to `copy_typeless` into the BGRA8 scratch when `can_copy_typeless` holds (original C13 tail).

### C-35 · FIFO cache-size underflow · **Low · reported (upstream code)**

`RSXFIFO.cpp:151` computes `(put | 0x7f) - m_cache_addr` with no guard when `put` is behind (FINAL L-10). The fork's FIFO is upstream's (`8058d9a82`). Confirm on upstream and fix there.

### C-36 · No shader-side user-clip option · **Low · reported**

Some titles need clip planes emulated in the shader (RPCS3 #19791). Add a key bit that replaces `gl_ClipDistance` (`MTLVertexProgram.cpp:229–234`) with a varying plus `if (d < 0) discard;`. Put it behind a setting, default off, and include it in the pipeline cache key.

### C-37 · Wide lines are not implemented · **Low · accepted parity**

Wide lines aren't implemented (`MTLRasterState.h:51`, original D4). Document it in the tooltip, or expand lines to quads in the index path if a title needs it.

### C-38 · Minor races and behaviour changes

- **Overlay retire race.** A uid dirtied between `MTLPresentFrame.cpp:1416` and `:1684` loses its RSX-tier images (capture tier only).
- **`instance_count = pass_count ? pass_count : 1`** now draws once when `pass_count == 0`. Intended, but a behaviour change: note it and test it.
- **Deliberate deviations from earlier advice, now recorded:**
  - packed MSAA present averages the mosaic instead of presenting it as stored (P2 N15);
  - depth bias is passed through unscaled, matching VK's non-NVIDIA path (`MTLRasterState.cpp:94–99` vs `VKDraw.cpp:222–236`; P2 N47, VI H-11).

---
## 6. Robustness, guarantees and memory

### G-1 · A 10 s CPU timeout is treated as device loss everywhere · **High · callers verified**

**What.**
- `await_value(…, timeout_seconds = 10)` (`MTLCommandRecorder.h:614`) feeds `mark_device_lost` from:
  - `begin_frame`;
  - the command-buffer pool;
  - `recycle_slot`;
  - `flush_for_readback`;
  - `sync_label`;
  - the present recorder's `begin_frame`.
- A stuck drawable (display asleep, lid closed, Stage Manager) or a thermally throttled long frame therefore destroys the renderer.
- VK recovers from a present timeout by setting `swapchain_unavailable` (`VKPresent.cpp:259–263`). Its readback fence waits die only on `VK_ERROR_DEVICE_LOST`.
- History: the original review's L1 deliberately made a CPU timeout mean loss. That is reversed here.

**Fix.**
- Loss comes only from Metal signals: the ST-3 fault classes, or `MTLDeviceWasRemovedNotification`.
- A CPU timeout logs, bumps `long_waits`, escalates the warning at 10/30/60 s, and keeps waiting.
- On the present side, a timeout drops the frame or recreates the layer.
- Keep the 2 ms `waitUntilSignaledValue` slices (X-5: p50 wake 53 µs, near-zero CPU).

### G-2 · A texture allocation failure crashes later · **High on 8 GB · reported**

**What.**
- `new_texture` results are not checked in `create_image` (`MTLTextureCache.h:442–450`), temporaries (`.cpp:1320`), and `MTLSurface.cpp:106` and `:138`.
- `get_view` (`MTLHandles.cpp:68–71`) doesn't check `newTextureView`.

**Fix.**
- Return null to the shared cache, which already handles section creation failing.
- On nil: `handle_memory_pressure(severity::high)`, retry once, then log once per `(format, w, h)`.

### G-3 · Late feedback after a loss shutdown is a use-after-free · **High · reported**

**What.**
- The loss branch of `on_shutdown` (`MTLGSRender.cpp:625–636`) releases the frame resources and the device and returns, without calling `m_present_resources->recorder.shutdown()`.
- `~command_recorder` (`:2333`) unregisters only inside EXCISE, and never nulls `m_feedback->recorder`.
- In-flight present feedback can arrive seconds later (the capture saw 11 s) and call `on_feedback` on freed memory.

**Fix** (outside EXCISE):
```cpp
command_recorder::~command_recorder()
{
	if (m_feedback)
	{
		std::lock_guard lock(m_feedback->lock);
		m_feedback->recorder = nullptr;   // the handler checks for null and returns
	}
	...
}
```

### G-4 · Release builds abort on input-driven conditions · **Medium · reported**

**What.** There are 25 `ensure()` calls in resource code. Notable ones:
- `encode_properties` on any dimension above 0x3fff (`MTLTextureCache.h:430–433`);
- `apply_deferred_encode` (`.cpp:1164`);
- `map_synchronized` (`:1224–1225`);
- `encode_depth_plane` (`MTLFormats.cpp:481`);
- `flush_old_contents` (`MTLSurface.cpp:585`);
- `label_buffer` (`MTLResourceManager.cpp:596`), which also maps a 64 KB no-copy import without `vm::check_addr` (`:607`).

**Fix.**
- Keep `ensure` for invariants only.
- Turn input-driven checks into `rsx_log.error` plus a fail-safe return.
- `label_buffer` validates its range and returns null, so the caller falls back to `guest_buffer()`.

### G-5 · Device loss leaks the old renderer · **High · reported**

- `MTLGSRender.cpp:732`: "A lost device is replaced, not shut down: the old renderer is leaked". That is hundreds of MB per loss on 8 GB.
- `on_init` refuses to start after `g_abandoned_worker` ("restart RPCS3").
- Fix: with ST-3, most "losses" become queue recreations. For a real loss, wait (bounded) for Metal completion handlers, then release, and recreate in place keyed by `registryID`.

### G-6 · Shutdown can leak and hang · **Medium · reported**

`on_shutdown` (`MTLGSRender.cpp:574–730`) and `recorder::shutdown` wait 10 s, then spin up to 10 s (pause plus 50 µs sleeps), then leak. `~pipeline_jobs` joins without a bound (`MTLProgramPipeline.cpp:699–701`), though the leak path never runs it. Write one ordered teardown that always releases CPU state (ST-4).

### G-7 · Pipeline archives · **Medium · reported**

**What.**
- Generation 0 is flushed in place after 5 s idle (`MTLDevice.cpp:812`), while the comment at `:825–827` says doing so "would race their compiles". Rotation is gated to macOS ≥ 27; generation 0 is not.
- WA11 (concurrent compilers corrupt the heap) was fixed in macOS 27 beta 5, but the check is major-version only (`:378`).
- `registryID` in the archive prefix may not be stable across boots, orphans are never pruned, and there is no content checksum (`:330–370`).
- Old pipeline-list folders (`pipelines/metal/v<old>`) are never pruned (`MTLGSRender.cpp:526–527`).

**Fix.**
- Flush only retired generations (P2 N48's original design: move the interpreter and fixed pipelines to a compiler without a serializer).
- Gate on `operatingSystemVersion` ≥ 27.0 plus a build check.
- Key archives on device name + OS build + `code_generation_key`, and prune mismatches at start.
- In `on_init`, remove every `pipelines/metal/*` entry except `v{MTL_PIPELINE_LIST_VERSION}`.

### G-8 · Releases wait for an idle present queue · **Medium · reported**

`collect_releases` gates entries marked external on one global `external_fence_ready()` (`MTLResourceManager.cpp:1061`), which needs zero holds *and* the latest present value. Snapshot-ring reuse uses the same gate (`MTLPresentFrame.cpp:622`). Under continuous presentation, releases pile up. Stamp each release with the present value current at release time, and gate per entry. This is VI B-5 / §7.4, still partial.

### G-9 · Three loss flags · **Medium · reported**

`device::m_lost`, the recorder's `m_device_lost` and `MTLDeviceLifecycle` all exist, and `check_device_status` (`:2039`) reads only the first. Make the lifecycle state machine the only source, with the other two as views.

### G-10 · `MTLDeviceLifecycle` is decorative · **Low-Medium · reported**

`note_loss`, `begin_drain` and `note_replaced` are written but never gate anything, and `begin_drain()`'s result is ignored. After a non-loss shutdown failure, the lifecycle says lost while `lost_flag` disagrees. Wire it in as G-9 says, or delete it.

### G-11 · `value == 0` hides loss in readback · **Low-Medium · reported**

See C-6.

### G-12 · macOS 26 is accepted; KosmicKrisp's WA20 kernel panic · **Medium · verified**

`metal4_supported()` uses `__builtin_available(macOS 26.0, *)` (`MTLDevice.cpp:103`), but the UI floor is 27 (`MTLAvailability.h:20–22`). On macOS 26, KosmicKrisp refuses allocations above 95% of `recommendedMaxWorkingSetSize − currentAllocatedSize` because they "could potentially trigger a known kernel panic" (`kk_bo.c:43–54`). KosmicKrisp WA12 and WA18 also apply on 26. Raise the check to 27.0.

### G-13 · No `requestResidency` on the persistent set; budget checked every 30 frames · **Medium · verified**

**What.**
- `requestResidency()` is called only on the layer's set (`MTLPresenter.cpp:71`). KosmicKrisp calls `commit()` + `requestResidency()` on its device set every submit (`kk_device.c:460–467`).
- `memory_load_severity` runs every 30 frames (`MTLDevice.cpp:909–960`, `MTLPresentFrame.cpp:814–840`). There is no check at allocation time.

**Fix.**
```cpp
void residency_manager::flush()
{
	...
	m_persistent->commit();
	if (m_added_since_request) { m_persistent->requestResidency(); m_added_since_request = false; }
}
// heap_pool::create_heap and ring growth
if (size > 0.9 * (device->recommendedMaxWorkingSetSize() - device->currentAllocatedSize()))
	handle_memory_pressure(severity::high);   // then retry once, else fail cleanly
```

### G-14 · Present-queue residency attachment unverified · **Low · reported**

`residency_manager::attach` exists (`MTLResourceManager.cpp:309–326`). Assert at init that `m_present_queue` carries both the persistent set and the layer set.

### G-15 · Transient upload buffers churn the residency set · **Low · reported**

Allocations above the 64 MB per-allocation cap become standalone buffers (`:3538–3553`), each added to and removed from the set. The in-place blit also calls `make_persistent` per use (`MTLBlit.cpp:870`). Carve both from the heap pool, and keep one persistent scratch texture per format and size class.

### G-16 · Internal compute has no watchdog · **Medium · measured (X-7)**

An infinite compute kernel was never killed. Every backend compute kernel needs loop counts bounded on the host from validated sizes: swap, pack, resolve and the predicate reduction.

### G-17 · One long draw can exceed the per-draw fragment limit · **Medium on A18 Pro · measured (X-7)**

The limit applies per draw, not per pass. At high resolution scale, or with interpreted full-screen draws on a 5-core GPU, split full-screen passes into tiles (a scissor per tile, re-issuing the draw), or cap resolution scale on the interpreter path.

### G-18 · No Metal validation in CI · **Medium · measured (X-3/X-4)**

**What.**
- The debug layer asserts on:
  - any store-action change after encoder creation, even Store→Store;
  - Load or Store on memoryless;
  - memoryless resources in a residency set.
- Release builds silently produce garbage instead.
- The tree is compliant today, but nothing keeps it so.

**Fix.** Add a CI job that runs the headless tests plus a short capture replay with `MTL_DEBUG_LAYER=1` and `MTL_SHADER_VALIDATION=1`, on a macOS runner. This also covers P3 §6.2 and FINAL's request for ASan plus validation on five titles.

### G-19 · `setenv("MTL_DEBUG_LAYER")` at runtime · **Low · reported**

`MTLDevice.cpp:260` mutates the environment while other threads may call `getenv`. Set it in the launcher, or before any thread starts.

### G-20 · An unchecked capacity invariant · **Low · reported**

`MTLZCULL.cpp:425` pushes into `m_deferred` assuming capacity. Add an `ensure`.

### G-21 · The 4 GiB guest mirror loses PROT_NONE fault detection · **Low-Medium · reported**

`memory_protect(g_sudo_addr, 4GiB, rw)` runs before the no-copy import (`MTLDevice.cpp:885–905`). Document it and assert the mirror is never used for access checks. Better, import only committed ranges.

### G-22 · Unknown formats silently become BGRA8 · **Low · reported**

`MTLFormats.cpp:51–84,944–977`, logged once with a 32-entry cap. Use magenta in debug builds, and add a release counter.

### G-23 · No RAII for Metal objects or CPU-write checks · **Low-Medium · reported**

**What.** Raw `retain`/`release` on `device` and `presenter` members. `replaceRegion` has no check that the GPU is done with the resource (`MTLOverlays.cpp:576`). Overlays use one argument-table pair (`MTLOverlays.h:114–115`), which is safe only because Metal 4 captures table contents per draw.

**Fix.**
- Add `template<class T> struct ref { T* p; ~ref(){ if (p) p->release(); } … }` to `MTLHandles.h`.
- Add a debug-only `resource_manager::cpu_write_check(MTL::Resource*)` that asserts the last-use value is at or below `signaledValue()`.
- Document the table-capture assumption.

### Memory

### M-1 · Upload ring: uncapped doubling and a wrong high-water mark · **High on 8 GB · verified**

```cpp
// MTLCommandRecorder.cpp:3577–3580
u64 capacity = std::max<u64>({ size + align, initial_capacity, slot.upload_capacity * 2 });
...
slot.upload_offset = 0;        // after swapping in the new buffer
// :2867 at slot recycle
slot.upload_high_water = std::max(slot.upload_high_water, slot.upload_offset);
```

**Defects.**
- `max_capacity = 64 MB` (`:3530`) only diverts *single* allocations above 64 MB. The ring itself doubles without limit (195 → 390 MB in commit 2876).
- After a mid-frame growth, `upload_offset` counts only bytes written after the swap (4.6 MB in 2876). The shrink then cuts 390 MB to ~9 MB, and the next heavy frame grows again.
- Shrinking is per slot, so light frames that alternate onto one slot shrink it.

**Fix: chained fixed chunks from the heap pool, no mid-frame swap.**
```cpp
struct upload_chunk { MTL::Buffer* buffer; u64 used; };
struct frame_slot { std::vector<upload_chunk> chunks; u64 frame_upload_bytes = 0; ... };

static constexpr u64 chunk_bytes = 16ull << 20;    // fits the 32 MB shared heap block
static constexpr u64 ring_cap    = 64ull << 20;    // resident per slot

upload_allocation command_recorder::alloc_upload(u64 size, u64 align, upload_tag tag)
{
	frame_slot& slot = m_slots[m_slot];
	upload_chunk& tail = slot.chunks.back();
	u64 offset = utils::align(tail.used, align);
	if (offset + size > tail.buffer->length())
	{
		const u64 bytes = std::max(chunk_bytes, utils::align<u64>(size, 0x1000));
		slot.chunks.push_back({ m_resources->heap_buffer(bytes, MTL::StorageModeShared), 0 });   // already resident
		offset = 0;
	}
	upload_chunk& use = slot.chunks.back();
	use.used = offset + size;
	slot.frame_upload_bytes += size;
	stats::get().upload_bytes_by_tag[tag] += size;
	return { use.buffer, offset, static_cast<u8*>(use.buffer->contents()) + offset };
}

// At slot recycle, after the slot's commit completed
m_global_upload_high_water = decay_max(m_global_upload_high_water, slot.frame_upload_bytes);
const u64 target = std::clamp(utils::align(m_global_upload_high_water, chunk_bytes), chunk_bytes, ring_cap);
resize_chunk0(slot, target);                // only between frames
release_extra_chunks_to_pool(slot);
slot.frame_upload_bytes = 0;
```

Heap-pool chunks are already resident, so a heavy frame never pays `rs.commit()` for a fresh 390 MB allocation (16–64 ms per X-2).

### M-2 · Heaps never shrink, so the pressure metric can't improve · **High on 8 GB · reported**

**What.**
- Pooled blocks (32 MB shared, 128 MB private) are never freed (`MTLResourceManager.h:19–20,55`).
- Pressure is measured with `currentAllocatedSize` (`MTLDevice.cpp:909–940`), which counts heap reservations, so trimming textures inside heaps never lowers it.
- The handler runs every 30 frames, escalates to fatal after two readings, and calls `evict_unused` each time (`MTLPresentFrame.cpp:826–866`). The eviction churns without effect.

**Fix.**
- Track live span bytes per heap, and release blocks that have been empty for 120 frames or more (via `defer_release` and residency removal).
- Measure `live_span_bytes + standalone_bytes`, excluding no-copy imports (M-9).
- Escalate to fatal only when two trims in a row freed less than 5% *and* `dispatch_source_memorypressure` reports critical.

### M-3 · Dedicated heaps never retire if the driver rounds the size · **Medium · reported**

- The empty test compares the freed span to `heap->size()`, and reuse needs an exact size match (`MTLResourceManager.cpp:133,141,277`).
- If the driver rounds the size, the heap never retires, and its span joins the first-fit scan.
- Fix: store the requested and actual sizes separately. Empty means `live_allocations == 0`. Reuse when `actual >= request && actual <= 2 × request`.

### M-4 · The present path duplicates ~89 MB of constant rings and its own arena · **Medium · reported**

`m_present_resources->constants.init(..., frame_slot_count)` (`MTLGSRender.cpp:409,498`, `MTLFrameResources.h:49`) gives the present path the draw path's capacities: ~29.5 MB per slot × 3. Its `resource_manager` reserves another 32 MB shared and 128 MB private. Use a present-only profile (under 1 MB per slot), and share the RSX private pool or use 8 MB blocks.

### M-5 · The temporary texture pool is capped by count, not bytes · **Medium · reported**

256 entries regardless of size (`MTLTextureCache.h:388,1079–1093`); VK caps at 256 MB (`VKTextureCache.cpp:1599–1600`). Use a 64 MB cap on 8 GB machines, indexed by `(format, w, h)`.

### M-6 · Per-section readback buffers only grow · **Medium · reported**

`m_staging`/`m_readback_plane` (`MTLTextureCache.cpp:860–878,1127–1155`). Borrow from the readback-helper pool (`:1252–1286`) per flush instead.

### M-7 · Depth mirrors persist forever · **Low-Medium · reported**

Every sampled depth surface keeps a full copy (`MTLSurface.cpp:171–201,241–273`). Free mirrors that haven't been sampled for N frames.

### M-8 · The 4 GiB window's accounting is unknown · **Medium · open**

Log `currentAllocatedSize` before and after `import_guest_window`. If the no-copy import counts, every pressure threshold is off by 4 GiB.

### M-9 · Steady-state estimate (720p, 1× scale, no MSAA) · **estimate**

| Item | Estimate |
|---|---|
| RSX constants rings (3 × ~29.5 MB) | ~96 MB |
| Present constants + present arena | ~96 MB + up to 128 MB private |
| RSX private heap high-water (128 MB blocks, never shrink) | next 128 MB multiple |
| Upload rings | 24–96 MB; spikes unbounded (M-1) |
| Render targets (~15 mixed + shadow maps) | 120–200 MB |
| Depth mirrors | 5–20 MB |
| Texture cache | 150–350 MB |
| Temporaries | 20–150 MB |
| Per-section readback + helpers | 10–80 MB |
| Present snapshots (3 × 3.7 MB) | ~11 MB |
| **Total** | **~0.75–1.3 GB steady; 1.5–2 GB on loading frames** |

At 4× MSAA or 150% scale, render targets grow 2.25–4×, for about 2–2.5 GB in total. RPCS3's CPU side (guest memory, LLVM caches, the process itself) adds another 2–3 GB, which puts the Neo at the edge of swap.

**Cuts, about 350–600 MB off the high-water mark in total:**

| Cut | Saving |
|---|---|
| Present-only constants profile (M-4) | ~80 MB |
| Share or shrink the present arena (M-4) | up to 128 MB |
| 32–64 MB private blocks + idle release (M-2) | 64–200 MB |
| Constant rings grown on demand from 25% | ~60 MB |
| Ring cap (M-1) | bounds the spike |
| Temporaries byte cap (M-5) | up to ~90 MB |
| Pooled readback buffers (M-6) | 10–60 MB |
| Mirror eviction (M-7) | 5–20 MB |
| Two present snapshots instead of three | ~4 MB |

---

## 7. CPU emulation on Apple silicon

### 7.1 Context

- **`cpu-native-p1` is not merged.** That branch (67 commits) was never merged into `metal4-dev`; the merge base is `9b8974d32`. Its key commits are not ancestors of HEAD: thread policy `7e284f705`, LSE2 atomics `e2b1abaf1`, the JIT guard work `cb45f4cb4`, decommit `5cb0b8ca3`, the region scan `6ea106653`, PGO `a284f2e6f`, IBTC `fa54f1aab`.
- **CPU-side changes HEAD does carry:**
  - Game Mode plist keys (`rpcs3.plist.in:31–34`);
  - QoS-only thread creation (`Utilities/Thread.cpp:2851–2855`);
  - the PPU/SPU `fp-stage-store-watch` hooks (dev only, excised from release);
  - the SPU LLVM fix `965f4f589`, which upstream also has.
- **Upstream** (`ee50b804a`, 2026-12-05) still has `SCHED_RR` 99 on every thread, no Game Mode keys, a 64-byte reservation stride, and hot-path yields. It already has `jit_write_guard` (non-nesting) and its own macOS decommit fix (`fb6737b1c`).
- **Expectations.** Upstream already handles the ARM basics:
  - native 16-byte atomics (LSE2);
  - no TSO needed, because the JIT emits explicit barriers;
  - NEON paths for every SPU op;
  - LLVM detecting `apple-m5` correctly.

  Apple-specific fixes mostly improve frame-time consistency on machines with few P-cores, such as the Neo. The only double-digit CPU lever is PPU region translation (CPU-12), and it isn't Apple-specific.

### CPU-1 · SPU LLVM compile workers run at the top QoS class · **High for the Neo · verified**

**What.**
- Every thread is created USER_INTERACTIVE (`Thread.cpp:2855`).
- PPU/SPRX workers lower themselves with `scoped_priority(-1)` (`PPUThread.cpp:4442,4667,6026`).
- The background SPU compiler group ("SPUW.", `spu_llvm_worker::operator()` at `SPUCommonRecompiler.cpp:9010`) never does. The only `scoped_priority` in that file is at `:980`, in a different function.
- With 6 cores, `worker_count = 2` (`:9220–9223`). Demon's Souls compiles SPU programs mid-game, so two compile threads compete at the top QoS with the PPU and SPU threads for the Neo's two P-cores.

**Fix.**
- Short term: `thread_ctrl::scoped_priority prio(-1);` at the top of `spu_llvm_worker::operator()`.
- Proper: `thread_ctrl::set_qos_role(role)` on Apple.

| Role | QoS |
|---|---|
| PPU / SPU / RSX / present | USER_INTERACTIVE |
| Compile workers (PPU, SPU, shader), request pending | USER_INITIATED |
| Compile workers, otherwise | UTILITY |
| Log writer, cache writer, file I/O, network | UTILITY or BACKGROUND |

Change QoS at runtime with `pthread_set_qos_class_self_np`, never with sched params (X-8).

### CPU-2 · `scoped_priority` restores the wrong class · **Medium · reported**

**What.** The destructor calls `set_native_priority(0)`, which maps to USER_INITIATED (`Thread.cpp:3930–3945`, `Thread.h:349–363`), not the thread's creation class (USER_INTERACTIVE). Any thread that changes its priority temporarily comes back one class lower.

**Fix.**
- In the constructor, save `pthread_get_qos_class_np(pthread_self(), &cls, &rel)` and restore it in the destructor.
- Implement "lower within class" with `relpri` (0 to −15), not a class change.

### CPU-3 · `std::this_thread::yield()` in hot wait loops · **Medium · verified counts**

**What.**
- Counts in upstream and HEAD: `SPUThread.cpp` 9, `vm.cpp` 4, `sys_ppu_thread.cpp` 4, `Thread.cpp` 3, and `PPUThread.cpp`, `CPUThread.cpp`, `RSXThread.cpp` 2 each.
- Notable sites:
  - reservation contention at `SPUThread.cpp:3848,3865` (after `busy_wait(500)`);
  - channel and state waits at `:2043,2106,2326,4816`;
  - the loop-detection decrementer poll at `:5841`.
- On XNU, `sched_yield` can depress the thread to priority 0 for milliseconds. Spinning P-cores also burn the fanless power budget.

**Fix.**
- In wait loops: a short `spin_wait` (the `ldaxr`/`wfe` helper at `asm.hpp:280–292,372–385`), then `atomic_t::wait` (ulock-backed).
- Where the intent is "let another thread run": `thread_switch(MACH_PORT_NULL, SWITCH_OPTION_NONE, 0)`, which doesn't depress priority.
- One PR per file, starting with SPU, with frame-time captures.

### CPU-4 · `busy_wait` spins with `isb` · **Low-Medium · reported**

`asm.hpp:178–181,211–220`. On ARM64, use a `wfe` loop with a timer bound instead of repeated `isb`. It saves power, and a spinning P-core stops taking power budget from its neighbours.

### CPU-5 · No P/E-aware defaults · **Medium for the Neo · reported**

**What.**
- `llvm_threads = 0` means all cores.
- `preferred_spu_threads` has no Apple default.
- The SPU worker formula (`SPUCommonRecompiler.cpp:9214–9223`) ignores perflevels.
- Perflevels appear only in the CPU brand string (`AArch64Common.cpp:285–297`).

**Fix.**
- Log `hw.perflevel0/1.physicalcpu` at boot.
- Default compile threads to the E-core count during gameplay, and SPU workers to `max(1, E/2)`.
- When PPU + SPU + RSX threads outnumber P-cores, suggest `Preferred SPU Threads = max(1, P−3)` in the per-game config.
- Pinning is impossible on macOS, so don't try.

### CPU-6 · 64-byte reservation slots on a 128-byte cache line · **Medium · verified**

**What.**
- `alignas(4096) u8 g_reservations[65536 / 128 * 64]` (`vm.cpp:67`; upstream `:61`), with `reservation_acquire` at `vm_reservation.h:30`, gives each 128-byte guest line a 64-byte slot.
- `hw.cachelinesize` is 128, so two neighbouring guest lines share one host line. SPURS PUTLLC on line N contends with polling on line N+1.

**Fix.**
```cpp
#if defined(__APPLE__) && defined(ARCH_ARM64)
constexpr usz res_stride = 128;
#else
constexpr usz res_stride = 64;
#endif
alignas(16384) u8 g_reservations[65536 / 128 * res_stride];
// reservation_acquire: g_reservations + (addr & 0xff80) / 128 * res_stride
```

**These must change in the same commit:**
- the SPU LLVM JIT inlines `(eal & 0xff80) >> 1` at `SPULLVMRecompiler.cpp:1425,1476,1586`;
- `SPUThread.cpp:2461` uses `/2 + 16` for the bitset;
- the SPU cache version must be bumped.

**Also:** `alignas(128)` for `cond_handle` and `root_info` (`util/atomic.cpp:172,641`). Per-thread `rdata` (`PPUThread.h:265`, `SPUThread.h:712`) is minor. Measure with reservation-miss counters on a SPURS title.

### CPU-7 · JIT icache and W^X hygiene · **Medium · reported**

**What.**
- `finalizeMemory` returns false without invalidating the instruction cache (`JITLLVM.cpp:373,435`).
- `jit_runtime::finalize` only issues ISB/DSB (`JITASM.cpp:338–341`).
- `handle_jit_memory_reset` forces write protection back on at exit (`vm_native.cpp:352–358`), clobbering an outer writable scope.
- `jit_write_guard` doesn't nest (`JIT.h:436–454`).

**Why it matters.** Stale instruction cache once code memory is reused.

**Fix.**
- Call `sys_icache_invalidate(addr, size)` on Apple (`__builtin___clear_cache` elsewhere) after every object load and asmjit commit. First confirm LLVM and asmjit don't already do it on this path.
- Add a `thread_local` nesting depth to `jit_write_guard`, and use it in `handle_jit_memory_reset`.
- Port from `cpu-native-p1` `cb45f4cb4`, `0a80fff95`, `14350dea3`.

### CPU-8 · 16 KB host pages over 4 KB guest pages for mmapper notifications (#19881) · **Medium correctness · reported**

There is no sub-page code in `vm.cpp`. Port `cpu-native-p1`'s sub-page map and T1 guard.

### CPU-9 · 16-byte atomic lowering matched to clang's LSE2 · **Low-Medium · reported**

The branch measured loads at 1.42 → 0.48 ns in host reservation code. Cherry-pick only the atomics part of `e2b1abaf1`, and split the wait-engine changes out.

### CPU-10 · Fault-site backpatching · **Medium · reported**

A fault costs ~5.7 µs versus 1–2 ns at a patched site. Rewrite a fastmem site that keeps faulting into a checked slow path, under the W^X guard plus an icache publish. This pairs with PF-10's 16 KB policy.

### CPU-11 · FPCR.DN for VMX; AFP/RPRES research · **Low · reported**

**What.**
- `gv_set_zeroing_denormals` sets only FZ, bit 24 (`util/simd.hpp:565–581`).
- Setting DN (bit 25) on PPU threads while `ppu_fix_vnan` is on would let the JIT skip `VecHandleNan` (`PPUTranslator.cpp:491`).
- Scalar FPU code needs NaN propagation, so validate with the PPU float tests.
- FEAT_AFP (FPCR.AH/FIZ/NEP) and FEAT_RPRES (12-bit FRECPE/FRSQRTE) could match SPU xfloat and the PPU estimate instructions more cheaply. That is research only, because LLVM assumes IEEE semantics.

### CPU-12 · PPU translation is one function per basic block · **High (the big lever) · verified**

**What.**
- `UseCondition` (`PPUTranslator.cpp:849–862`) flushes registers and tail-calls the fall-through on every conditional branch.
- Measured branch density: one branch every ~8 instructions, median block of 4.

**Fix, in order of payoff per effort:**
1. Merge `cpu-native-p1`'s loop-first region scan (`6ea106653`), and make `Translate()` emit one function per region with internal `br` edges, flushing only at region exits.
2. Patchable direct-branch block linking under the W^X guard plus icache publish.
3. A return-stack predictor for `bl`/`blr`.
4. Packed CR.

Keep per-block code as the tier-0 fallback. A plausible +15–40% in PPU-limited scenes, based on other recompilers; this is a guess until a prototype is measured. Propose it upstream as a design discussion, not a small PR.

### CPU-13 · Affinity hint is ignored on Apple silicon · **Low · reported**

`CPUThread.cpp:660` → `Thread.cpp:3999–4003` sets `THREAD_AFFINITY_POLICY`, which XNU ignores for placement. Skip it on `__APPLE__`.

### CPU-14 · Game Mode needs native fullscreen · **Low · open**

The plist keys are in. Game Mode only engages in native fullscreen (`toggleFullScreen:`). `gs_frame.cpp:462` uses `setVisibility(FullScreen)`. Confirm at runtime that the Game Mode menu-bar icon appears.

### CPU-15 · PGO for release builds · **Low-Medium · reported**

There is no PGO in CMake at HEAD. Port `a284f2e6f`'s two-stage PGO.

### CPU-16 · `os_workgroup` for frame-deadline threads · **Research**

Check whether a display-link workgroup can be joined from non-audio threads on macOS 27. If so, it is the sanctioned alternative to RR for per-frame deadlines.

### CPU-17 · Merge or drop the rest of `cpu-native-p1` · **Decision**

Decide explicitly for each item:
- the page index and invalidation epoch;
- 64 KB code-chunk reuse;
- IBTC (needs a counter-based check first);
- the STVLX/STVRX merge-store (HEAD's `PPUTranslator.cpp:3745` is upstream's);
- the 1 MiB gateway slab;
- the non-volatile direct tier;
- the PPU cache v10 sidecar.

None of these are in `metal4-dev` today.

### CPU-18 · Fix the SME claim in the design doc · **Trivial**

`docs/research/apple-silicon/01-native-cpu-redesign.md` (`:174, :2085, :2513–2514, :2640`) says SME is unusable from user space. A probe on the M5 Pro / macOS 27 showed a 64-byte streaming vector length with SVCR = 0x3. The conclusion "don't build SPU codegen on it" still holds, for different reasons: streaming-mode entry and exit are costly, NEON is unavailable inside it, and 512-bit vectors don't fit 128-bit SPU registers.

### CPU-19 · CPU measurement protocol · **Process**

- **Machines:** one with 4 or fewer P-cores (M1–M4 base or A18 Pro) and one Pro/Max.
- **Titles:** one PPU-bound (Demon's Souls), one SPURS-heavy, one texture-cache-heavy.
- **Metrics:** average fps, 1% and 0.1% lows, a frame-time histogram, PPU/SPU utilisation, reservation misses, and `powermetrics --samplers cpu_power` for P/E residency.
- **Tracing:** Instruments System Trace for QoS and core placement.
- **Runs:** a controlled cache state, 3+ runs, median and spread.

---

## 8. Hacks, fragile code, hygiene and nitpicks

### H-1 · Diagnostics are compiled in and on by default · **High · verified**

**What.**
- `CMakeLists.txt:42`: `option(RPCS3_METAL_DIAGNOSTICS ... ON)`.
- `MTLInstrumentation.h:135–142` defaults `MTL_DEBUG_LOGS=1` and `MTL_PERF_ENABLED=1`.
- That is about 3.3k lines of instrumentation, 99 `#if MTL_DEBUG_LOGS` blocks and 672 `MTL_PROBE_*`/`MTL_NOTE`/`MTL_PERF_*` sites.
- About 13 `getenv` switches change rendering:
  - `MTL_PROBE_VARIANT` arms (serialise, disable depth/cull, replace textures, force fragment programs, `freeze-fc`/`freeze-fs-offset` at `MTLDrawEmit.cpp:1018/1065`, `no-alpha-test`/`force-fp` at `MTLDevice.cpp:341–363`);
  - `MTL_PROBE_SKIP_FP` (`MTLDrawPrepare.cpp:165`);
  - `MTL_PROBE_ONLY_DRAW` (`:128`);
  - `MTL_PROBE_SKIP_DRAWABLE_WAIT` (`MTLCommandRecorder.cpp:3116`).
- `check_submit_watchdog` (`:2747`, `:2781`) can call `mark_device_lost`.
- Even at probe level 0, `watch_encoder` RAII (`MTLDrawEmit.cpp:1933–1944`), `probe::at_least` branches and `MTL_PERF_SCOPE/COUNT` run per subdraw.
- Shared `ProgramStateCache.cpp:754–1069` carries a diagnostic `getenv` census (inside EXCISE).

**Fix.**
- `RPCS3_METAL_DIAGNOSTICS` OFF for Release and RelWithDebInfo; ON only with `-DRPCS3_METAL_DEV=ON`.
- `MTL_DEBUG_LOGS` follows that option.
- Environment switches compile only under `MTL_DEBUG_LOGS`.
- The watchdog logs and never marks loss.
- The FINAL M-17 "dev-default ON" decision is reversed for any measured build.

### H-2 · Dev-only switches change behaviour and nothing announces them · **Medium · reported**

- The `skip-drawable-wait` EXCISE wraps an `if/else` around `m_queue->wait(drawable)` (`:3082`, `:3111–3121`), so dev and release take different present-ordering code.
- None of the active switches are logged.

**Fix.**
- Make EXCISE add-only: `if (dev_skip) { …; return; }` before the unchanged release path.
- Add `probe::active_switches()`, which collects variant names plus the `MTL_PROBE_*`/`RSX_FP_*` variables that are set. Log `"Metal 4: dev switches active: …"` from `on_init`, and append the list to the overlay stats line (EXCISE).
- RE-4 adds the matching scrubber gate.

### H-3 · Comment hygiene · **Medium · reported counts**

- About 18.9% of lines are comments.
- About 1288 internal-ID tokens (299 distinct): HLD-0x 192, N## 137, C## 114, P-# 79, R3-# 56, plus QW-, A-, L-, MR-, T- and others.
- 254 references to internal design docs, and 378 `file:line` citations.

**Fix.**
- Lint that rejects `\b(?:HLD-\d+|[A-Z]{1,3}-?\d{1,3})\b` and `\w+\.(?:cpp|h|mm):\d+` in comments under `Emu/RSX/MTL` (RE-5).
- Rewrite the existing hits as sentences stating the constraint **before** turning the lint on, or it fails on day one.

### H-4 · Giant functions and files · **Medium · verified/reported**

Of 1123 functions, 58 exceed 100 lines and 20 exceed 200:

| Function | Lines |
|---|---|
| `end_draw` | **1719** (up from 1686 at REVIEW-VI) |
| `emit_geometry` | 1491 |
| `present_frame` | **795** |
| `resolve_sampler_state` | 505 |
| `stage_fragment_constants` | 463 |
| `copy_texture` | 449 |
| `upload_texture_data` | 429 (a ~190-line debug block at `:324–514`) |
| `get_present_source` | 412 |
| `diagnostic_tape_flush` | 410 |
| `prepare_draw_phase` | 303 |
| `write_to_memory` | 291 (dead) |
| `load_background` | 275 |
| `flush_old_contents` | 253 |
| `build_fragment_glsl` | 245 |
| `copy_typeless` | 243 |
| `copy_transfer_regions_impl` | 240 |
| `on_init` | 223 |
| `device::init` | 215 |
| `reconcile_render_targets` | 211 |
| `dump_snapshot` | 204 |

Large files:

| File | Lines |
|---|---|
| `MTLCommandRecorder.cpp` | 4379 |
| `MTLDrawEmit.cpp` | 3391 |
| `MTLDrawPrepare.cpp` | 2989 |
| `MTLGSRender.cpp` | 2408 |
| `MTLPresentFrame.cpp` | 1955 |
| `MTLInstrumentation.h` | 1804 |
| `MTLTextureCache.cpp` | 1704 |
| `MTLSurface.cpp` | 1555 |
| `MTLResourceManager.cpp` | 1151 |
| `MTLFormats.cpp` | 1147 |
| `MTLTextureCache.h` | 1141 (mostly implementation) |

**Fix.** Split `end_draw` and `emit_geometry` along `MTLDrawStages.h`'s stages (resolve → window → bind → encode) into functions under 200 lines. Move diagnostics to `MTLDrawDiagnostics.cpp` behind one hook per stage. Split `present_frame` into snapshot / request / pressure / stats.

### H-5 · Changes to shared RSX code and game-specific code · **Medium · reported**

- About 8.9k lines outside `Emu/RSX/MTL`.
- `MTLDevice.cpp:236–250` lowers log levels: "Ridge Racer 7 alone emits ~318k…" (`TODO(revert)`).
- `on_fifo_desync` (`MTLGSRender.cpp:2127`) adds a hook in the shared backend for one game's forensics.
- `RSXProgramWriteWatch.h` reads `getenv`.
- `set_guest_memory_mapped_handler` on `rsx::thread` (`RSXThread.h:465`).
- The 128-bit key's byte-wise FNV runs for every backend (N-9).
- R-2.

**Fix.** Revert or upstream each hook on its own, and limit shared-code changes to interfaces VK/GL can also use.

### H-6 · Magic numbers · **Low-Medium · reported**

- 150 µs label deadline (`MTLSync.cpp:183`, polled with no timer);
- 16 ms interpreter wait;
- 50/100/200 ms link retries;
- `is_transient_compile_error` string matching (`:234`; original C27, still open);
- 10 minutes `preload_wait` (`:1254`);
- 5 s per library in interpreter shutdown;
- 32 archives kept;
- the 65,536 interpreter guard;
- the 10 s `await_value`;
- the 2 ms slice and the 1 s minimum;
- the 30-frame pressure cadence.

**Fix.** Put them in one `MTLTuning.h`, with a sentence each on what bounds the value, and a stats counter each.

### H-7 · Unprotect relies on a later `mm_flush` · **Medium · reported**

`unprotect_all_cpu()` is a deferred `mm_protect`. Call `rsx::mm_flush()` at the end of `release_cpu_state_on_loss()`.

### H-8 · Barrier stages depend on transient state at close · **Low-Medium**

`m_pending_next_pass` decides the consumer (C-1). Pass the successor kind to `close_encoder` explicitly.

### H-9 · A wrong external citation in a load-bearing comment · **Low · verified**

`MTLCommandRecorder.cpp:3965` cites `kk_cmd_buffer.c:266` for an ALL→ALL end-of-encoder barrier. KosmicKrisp's `end_encoder` (`:416–436`) emits only a BLIT barrier, and only for pending timestamp resolves.

### H-10 · Dead code · **Low · verified/reported**

- `write_to_memory`, `write_render_target_to_memory` and `merge_bo_list` (C-32).
- Dead `#if defined(__APPLE__)` / `!ARCH_X64` branches (`MTLTextureCache.cpp:204–208`, `MTLFormats.cpp:989–1027,1081–1118`).
- Identity helpers `packed_word_to_host`, `to_guest`, `inverse_packed_shuffle`, `forward_packed_shuffle` (`MTLFormats.cpp:550–582,653–664`).
- The `dependency_timeline` callback / `advance` / `commit_needed` API and `m_signaled` (always 0), used only by tests (N-4).
- `fill_texture_descriptor` (`MTLSurfaceState.cpp:72`), which has no callers.
- `surface_state::width()` returning the unscaled `clip_width` (`MTLSurfaceState.h:60`), a latent trap.
- `line_smooth` (`MTLRasterState.cpp:34`), which only feeds a diagnostic hash (`MTLDrawPrepare.cpp:241`).
- The empty anonymous namespace in `MTLArgumentBinds.cpp`.

### H-11 · Inconsistent error handling · **Medium · reported**

The same kind of failure becomes a `bool`, a silent fallback, a log-once or an `ensure` abort, depending on the file. Adopt one policy:
- `[[nodiscard]] bool` / `std::optional` for recoverable failures;
- `rsx_log.error` once per key;
- `ensure` for programmer invariants only.

### H-12 · Mutable globals · **Low-Medium · reported**

About 42 non-const statics:
- `g_abandoned_worker`;
- `g_published_layer_state`;
- `g_recorder_registry`;
- the watchdog thread;
- the retired-view ring;
- `stats::get()`;
- `g_guest_mapping_mutex` and its owner (`MTLResourceManager.cpp:21–22`);
- hot-path function-local statics;
- a never-freed diagnostic texture cache (`MTLGSRender.cpp:205`).

Move them into the renderer or device objects.

### H-13 · Implementation-heavy headers · **Low · reported**

`MTLTextureCache.h` is 1141 lines. Four near-identical `generate_*` functions with their own clear blocks (`:628–722`). Move the bodies to the `.cpp` and factor out the clear.

### H-14 · Unsettled slot map and an external reference · **Low · reported**

`MTLArgumentBinds.h:38–41` says slot values are "not settled", and `:82–83` references `/tmp/flprobe/tbl.mm`. Settle the map (the `static_assert`s already exist) and remove the `/tmp` reference.

### H-15 · No workaround table · **Low · from KosmicKrisp**

The workarounds are scattered:
- depth bounds disabled after a trap (`MTLEncoderState.cpp:128–136`);
- the BGRA8 fallback;
- `PixelFormatView` on depth;
- relaxed math;
- the 2-byte index offset.

Add `MTLWorkarounds.h`: an enum, an OS/GPU-family predicate, the FB number, and a dev `metal_disable_workarounds` bitmask, as KosmicKrisp has.

### H-16 · Formatting · **Low · reported**

The root `.clang-format` has `ColumnLimit: 0`, and lines of 300+ characters exist (`MTLSamplerState.cpp:406`, and spots in `MTLSurface.cpp`). Add `Emu/RSX/MTL/.clang-format` with `BasedOnStyle: InheritParentConfig` and `ColumnLimit: 140`, and run it on Metal files only.

### H-17 · Stale comments · **Low · reported**

- `MTLPresentFrame.cpp:849–850` (post-F-1).
- `MTLFormats.h:97` (`supports_byteswap` is now true).
- The REVIEW-VI doc cites commits `fd6aec71f` and `ce7582f6e`, which don't exist in the repo.
- `docs/research/metal4/design/METAL4-REVIEW-IMPLEMENTATION.md` claims D3 (depth-bias setting, since removed) and C17 (still waits) are done.

### Nitpicks

| ID | Nitpick | Fix |
|---|---|---|
| N-1 | `get_texel_size(Depth32Float)` returns the guest size, `host_texel_size` the host size (`MTLFormats.cpp:250–307`) | Rename to `guest_texel_size` |
| N-2 | z24s8_float comments say "low eight mantissa bits are stencil" (`:426,508`); the encode truncates (`>>7`) | Fix the comment; round to nearest |
| N-3 | Border colour chosen by `r+g+b > 1.35` (`MTLSamplerState.cpp:136`); `mirror_once` → `MirrorClampToEdge`; header says `depth_compare` comes from `shadow_textures` but the code uses the format range | Exact-match border colours; fix the header |
| N-4 | `dependency_timeline` callbacks dead; `clear()` on every commit (`:2916`, `:2923`) drops callbacks and collapses per-entry deadlines to the earliest | Delete the API, or run the callbacks and keep the later deadlines |
| N-5 | MSAA views forced to `2DMultisample` for array sources (`MTLHandles.cpp:54–57`); `get_format_view` caches one format | `2DMultisampleArray` when `arrayLength > 1`; a per-format map (C-33) |
| N-6 | Combined depth surfaces get `PixelFormatView` (`MTLSurface.cpp:100–103`), disabling lossless compression | Keep it only where a stencil view is sampled. First probe whether a stencil-only `X32_Stencil8` view needs it (X-16). P3 R3-39 kept it for that reason. |
| N-7 | `new_texture` mutates the caller's descriptor (`MTLResourceManager.cpp:870`) | Copy, or document |
| N-8 | Global guest-mapping mutex (`:21–22`) | Make it a member |
| N-9 | Byte-wise FNV-1a (`ProgramStateCache.cpp:35–49`) on every analyse for every backend, ~1–4 µs per switch | Word-wise hash, or compute lazily in Metal only |
| N-10 | The interpreter guard silently discards long loops | Abort counter (ST-2) |
| N-11 | Misleading "depth surface is stored in a colour buffer" comment near the mirror | Rewrite |
| N-12 | `apply_store_plan` gates on `storeAction != DontCare` instead of `== Unknown`, which would overwrite an explicit Store (X-3 asserts on that). Transient + resolve compiles to DontCare, dropping the resolve. No current users. | Gate on Unknown; map transient + resolve to `MultisampleResolve` |
| N-13 | The unnormalized-sampler block (`MTLSamplerState.cpp:369–388`) overrides `force_nearest` (`:347–353`) | `force_nearest ? Nearest : mag` |
| N-14 | The archive flush queue pops LIFO | FIFO |
| N-15 | The link worker pool never shrinks (clamped 1–16) | Idle timeout |
| N-16 | 2 ms slice and 1 s minimum undocumented and untested against loss | Document; test |
| N-17 | `emit_barrier` results checked in some places, ignored in others (`MTLCommandRecorder.cpp:1620,1664`) | `[[nodiscard]]` |
| N-18 | Optional `static_assert` stride template on the constant blocks (original D1) | Optional; can be dropped |

---
## 9. Tests and tooling

There are 13 test files with about 373 cases:
- `argument_binds`, `device_lifecycle`, `draw_stages`, `format_roundtrip`, `fsr`, `interpreter`, `mapping`, `pass_batch`, `pass_graph`, `scheduler`, `state`, `surface_writeback`, `texture_types`.

The pure-logic tests are strong: 128 scheduler, timeline and barrier cases, plus the pass graph. Nothing drives the GPU. Nothing tests the stateful and concurrent parts where the High bugs live.

| ID | Missing test or tool | Shape |
|---|---|---|
| T-1 | glslang define matrix for the shared interpreter (R-2) | Compile the interpreter with each backend's define set in `test_rsx_metal4_interpreter.cpp` |
| T-2 | Recorder submit / feedback / loss | A fake event + fake queue. Inject hang, ignored and revoked errors, plus a stuck present fence (ST-1, ST-3) |
| T-3 | Flush queue under contention | N guest threads in `producer_wait`; simulate loss; all return (ST-4) |
| T-4 | `pipeline_jobs` | Concurrency, retries, soft failure (FINAL M-6), shutdown deadline |
| T-5 | Heap allocator and upload ring, without a device | Pull `heap_pool` into a class with an injected allocator. Test coalescing, rounding (M-3), idle release (M-2), and ring heavy → light → heavy with no growth past the cap (M-1) |
| T-6 | `stream_ring` forced grow bumps the generation (C-3) | Unit |
| T-7 | Depth-pack kernel arithmetic (P2 N7) | Move the pack math into `MTLDepthPackMath.h`, written so it compiles as C++ and MSL. Test {0, 0.5, 1.0, `nextafter(1,0)`}: `unpack(pack(x))`, `pack(1.0) == 0xFFFFFF`. Splice the same source into the MSL. |
| T-8 | Byte-swap round trip (P2 N2) | Guest A8R8G8B8 bytes → CPU mirror of `rsx_bswap32` → expected host bytes → back |
| T-9 | Guest-import block maths (P2 N31) | Factor out `compute_import_block(addr, size, gran, space)`. Cases: 64 KB → one block; ending exactly at 4 GiB → `end == 0x1'0000'0000`, non-zero length; unaligned start |
| T-10 | Replace the tautological table tests (P2 N52, FINAL L-15) | `tests/test_rsx_metal4_state.cpp:2330`, `:2409` restate the switch tables. Use byte vectors from VK's CPU helpers instead |
| T-11 | 3D/cube/mip copy-region arithmetic (original H4) | Factor the span maths (`MTLTextureCache.cpp:219–261`) into a pure function; table-test `bytesPerImage == row_pitch * image_rows` |
| T-12 | Constant-ring stride reflection (original H4) | For each `block_ring<T>` (`MTLConstants.h:665–677`), compile its GLSL block through the SPIRV-Cross harness and `EXPECT_EQ(reflected_size, sizeof(T))` |
| T-13 | GPU harness: upload → sample → readback (FINAL L-8) | One device-backed test binary, reused for: packed formats (F-3), view retire (F-2), readback clamp (F-4), dual-timeline fake event (F-6), sampler fields (M-2), heap-count stat (M-7) |
| T-14 | Golden-image cross-backend diff (original R7) | Headless capture replay rendering N frames on Metal and on Vulkan (MoltenVK or KosmicKrisp). Compare the present source per channel with a tolerance mask. Store references under `rpcs3/tests/data/rsx/`; run on the macOS runner |
| T-15 | Validation-layer CI (G-18) | `MTL_DEBUG_LAYER=1`, `MTL_SHADER_VALIDATION=1` on T-13 and T-14 |
| T-16 | Capture hotkey and per-draw debug groups (original R7) | A `gs_frame` key sets `g_capture_frame = current + 1` (`MTLStats.cpp:24`). Add `pushDebugGroup` per draw clause under `MTL_DEBUG_LOGS`, using a static label table. Map "Renderdoc Compatibility" to arming the next frame's capture (S-3) |
| T-17 | AOT pipeline-script export (original R4) | A debug action that walks `program_cache` and writes each `MTL4RenderPipelineDescriptor` as `.mtl4-json` for `metal-tt` offline archives |
| T-18 | Shared format description (original H5.1 / R5) | `Common/gcm_format_desc.h` with `{gcm, bpe, swap_width, guest_argb_bits}`. Each backend supplies `{host_format, swizzle}`, and the round-trip test derives the swizzle |
| T-19 | Commit the experiment sources and capture evidence | `/tmp/mtl4exp` is volatile. REVIEW-VI's `mtl4_*.mm` programs, `EXPERIMENT-memoryless.mm`, the run directories and RPCS3.log are already **lost**. Commit sources, `build.sh` and results under `docs/research/metal4/experiments/` (already stripped from release by `DELETE_PREFIXES`), and trimmed witness rows under `docs/research/metal4/captures/<run>/` |

---

## 10. Settings and user advice

### 10.1 Settings that are broken or misleading

| ID | Setting | State | Fix |
|---|---|---|---|
| S-1 | Disable Hardware ColorSpace Remapping | Ignored. Only logged (`MTLDevice.cpp:207`); the sRGB view is taken unconditionally (`MTLTextureCache.cpp:1684–1685`). VK and GL gate on it (`VKDraw.cpp:369`, `GLDraw.cpp:377`) | Add `&& !g_cfg.video.disable_hardware_texel_remapping`, and make `guest_format_has_srgb_host()` return false under it, so `gamma_in_shader` (`MTLSamplerState.cpp:268`) stays consistent |
| S-2 | Force High Precision Z | Dead on Metal (always D32F) | Grey it out under Metal, with a tooltip |
| S-3 | Renderdoc Compatibility | Dead on Metal | Map it to arming a Metal capture of the next frame (`capture_begin_frame`, `MTLStats.cpp:66`) |
| S-4 | Disable MSL Fast Math (legacy) | Duplicates Math Mode (`system_config.h:183,187`) | Delete it; keep Math Mode |
| S-5 | Metal GPU Capture Frame | Dead in release (`system_config.h:194`, `settings_dialog.ui:3007`; implementation excised, `MTLStats.h:66–70`) | Hide it in release, or drop it (RE-7) |
| S-6 | Invariance, Pipeline Archive | User-visible (`settings_dialog.cpp:1506,1517`) | Move to dev-only; add a "Clear Metal cache" action (S-9) |
| S-7 | Diagnostics Overlay | Separate setting (`system_config.h:192`) | Fold into the performance overlay's detail level |
| S-8 | Metal memory budget | Separate from "VRAM allocation limit" (`MTLDevice.cpp:915`) | Merge |
| S-9 | Clear Metal cache | Missing | Game-list context-menu entry that deletes `shaders_cache/metal/archive-*` and the title's Metal shader-cache directory |
| S-10 | MetalFX spatial scaling | Missing (`output_scaling_mode` has no MetalFX value) | Add `output_scaling_mode::metalfx` and `MTLUpscaleMetalFX.cpp`. Build `MTLFX::SpatialScalerDescriptor` once per size and encode it on the present recorder before the overlay pass, next to FSR. Best-in-class tier |
| S-11 | New dev-only settings this review needs | — | Interpreter step limit (ST-2, default 4096); present layer opaque (C-30); disable-workarounds bitmask (H-15); upload ring cap / pre-size (ST-5). Dev-only, to keep the release settings surface small (FINAL §7.3 direction) |

`Disable Vertex Cache` is honoured (`MTLDrawEmit.cpp:1121`). `VSync Adaptive` works (`MTLPresenter.cpp:322–325`).

### 10.2 What to try on the current build

**Keep:**
- Measure on a release build with diagnostics off. This is blocked by R-1 until it's fixed; until then, a dev build with `-DRPCS3_METAL_DIAGNOSTICS=OFF`.
- Shader mode "Async (recompiler only)" versus "Async with shader interpreter" at spawn. If the stall disappears with recompiler only, ST-2/ST-7 is confirmed as the trigger.
- Write Color Buffers on (required for Demon's Souls), plus the "Disable Dynamic Exposure" patch. If 30 fps holds through the exposure phase, the remaining cost is PF-1/ST-8.
- Relaxed ZCULL on, Accurate ZCULL off (counting mode and no early exit still apply).
- MSAA off: the interpreter refuses MSAA, so those draws compile synchronously.
- Special depth / extended depth range off: still refused by the interpreter.
- The usual Demon's Souls SPU/audio settings and the Unlock FPS patch.
- Keep the window visible: the display link stops when the window is covered.

**Retire:**
- "Allow Host GPU Labels off": VI S-4 is fixed.
- "Compiler threads = 2": the pool auto-caps at 2 on machines with 2 or fewer P-cores (`MTLGSRender.cpp:423–429`).
- "Clear caches when switching builds": the PPU cache tag now has a `-dev` flavour (`PPUThread.cpp:7–11`, `:5863`).

---

## 11. Upstream pull requests

Current upstream (`ee50b804a`) was checked for each one; none has landed. They're ordered by how likely they are to be merged. Each PR is small and independent.

| ID | PR | Files | Evidence to attach |
|---|---|---|---|
| U-1 | macOS: declare the games category and Game Mode support | `rpcs3/rpcs3.plist.in` (4 lines; already in the fork) | Apple Game Mode docs; menu-bar icon in fullscreen |
| U-2 | macOS: stop forcing `SCHED_RR` 99 on every thread; QoS only | `Utilities/Thread.cpp:2780–2805` (the fork's version) | X-8 table (QoS wiped, priority clamped to 63, EINVAL/EPERM orders); Instruments System Trace and 1% lows on a 4-P-core Mac. Expect pushback without frame-time data. |
| U-3 | Interpreter: bound the vertex interpreter loop | `GLSLInterpreter/VertexInterpreter.glsl:446` | A guest branch cycle in stale or garbage ucode hangs the GPU on any backend |
| U-4 | Interpreter: bound the fragment interpreter; bounds-check after jumps | `FragmentInterpreter.glsl` (`while (!inst.end)` upstream) | Same reasoning; the ST-2 code |
| U-5 | Vertex decompiler: bound the `while (true)` jump loop | `Program/VertexProgramDecompiler.cpp:558` | ST-7. Upstream could make it unconditional |
| U-6 | Interpreter: NaN test without `isnan` | `FragmentInterpreter.glsl:303` | Fast/relaxed math may fold `isnan` |
| U-7 | nv308a/nv3089: invalidate at `dst_offset + out_offset`; nv3089 zero-scale default | `nv3089.cpp`, `nv308a.cpp` | Fixed in the fork, still buggy at the merge base (original H2, §12 PR1/PR4) |
| U-8 | vm/atomic: 128-byte reservation stride and wait-engine alignment on Apple arm64 | `vm.cpp`, `vm_reservation.h`, `atomic.cpp`, SPU JIT sites | CPU-6; reservation-miss counters on one SPURS title |
| U-9 | texture_cache: counter for partial-host-page sections and false-sharing faults | `Common/texture_cache.cpp` | Groundwork for the 16 KB policy (PF-10) |
| U-10 | SPU: replace `yield` in wait loops with a bounded spin + atomic wait | `SPUThread.cpp` (9 sites) | Frame-time captures |
| U-11 | macOS: log P/E counts; default LLVM compile threads to the E-core count; lower SPU LLVM workers | `AArch64Common.cpp`, compile-thread default, `SPUCommonRecompiler.cpp:9010` | CPU-1, CPU-5; compile-stutter numbers |
| U-12 | JIT: icache invalidate on ARM after finalize; nesting W^X guard; `handle_jit_memory_reset` restores state | `JITLLVM.cpp`, `JITASM.cpp`, `JIT.h`, `vm_native.cpp` | CPU-7, after confirming it's missing on this path |
| U-13 | util: 16-byte atomics matched to clang's LSE2 lowering | `cpu-native-p1` `e2b1abaf1`, atomics part only | Microbenchmark: 1.42 → 0.48 ns |
| U-14 | Vulkan: check the readback fence-wait result | `VKTextureCache.cpp:1473` (2 s, result ignored) | Same class as C-6 |
| U-15 | FIFO cache-size guard | `RSXFIFO.cpp:151` | C-35 |

**Propose as an issue or discussion first (not small):**
- PPU region translation and block linking (CPU-12);
- fault-site backpatching (CPU-10);
- the 16 KB texture-protection policy (PF-10);
- the sub-page guard (CPU-8, #19881);
- AFP/RPRES (CPU-11);
- a `supports_transfer` depth-blit path (PF-7).

**Don't send:**
- `965f4f589` (the #19609 SPU fix): already upstream.
- `jit_write_guard`: upstream has it, but the nesting is missing; that goes in U-12.
- The macOS decommit race: upstream fixed it its own way (`fb6737b1c`).
- Metal-only work: no upstream counterpart until a Metal backend is proposed upstream.

---

## 12. Release engineering and the scrubber

### RE-1 · Generate release commits fast-forward from HEAD, with provenance · **High · verified state**

**What.** See R-3. `cmd_apply` only rewrites the worktree (`.metal4-release-scrub.py:1368–1439`). CI builds `release/metal4` only after a push (`rpcs3.yml:10,94,130`). `metal4-scrub.yml` runs on Ubuntu with no build.

**Fix: a `release` subcommand.**
```bash
git worktree add --detach "$T" HEAD
python3 .metal4-release-scrub.py apply --root "$T" --json "$T/m.json"
GIT_INDEX_FILE="$T/idx" git -C "$T" add -A
tree=$(GIT_INDEX_FILE="$T/idx" git -C "$T" write-tree)
c=$(git commit-tree "$tree" -p origin/release/metal4 -m "metal4: release of $(git rev-parse --short HEAD)" \
     -m "Dev-Commit: $(git rev-parse HEAD)" -m "Scrub-Manifest: $(shasum -a 256 "$T/m.json" | cut -c1-64)" \
     -m "Units: <n>/<files>")
git merge-base --is-ancestor origin/release/metal4 "$c" && git push origin "$c:refs/heads/release/metal4"   # never force
```
Trigger it from `workflow_dispatch`, after the compile gate (RE-2). Build the release branch on a macOS runner (X-6 in REVIEW-VI).

### RE-2 · Compile gate and identifier gate · **High · R-1**

1. **Compile gate.** Scrub to a temp tree, then run `clang++ -std=c++20 -fsyntax-only -DMTL_DEBUG_LOGS=0 -DMTL_PERF_ENABLED=0 <includes>` on every Metal translation unit (`.cpp` and `.mm`).
2. **Identifier gate.** Collect identifiers declared inside excised ranges (`std::atomic<…> NAME`, `TYPE NAME;`, `TYPE NAME(`, `#define NAME`). Fail if any remain in the scrubbed text.

### RE-3 · Scope the allowlist and require real reasons · **Medium · reported**

`DIAGNOSTIC_STATE_NAMES` (`.py:135–143`) exempts generic names (`reason`, `settings`, `clear_color`, `fs_constants_offset`) in **every** range. All 44 `allow-control-flow` reasons are boilerplate ("diagnostic-only range: \<tag\>"). Key the exemptions by tag (`{"fp-stage-store-watch-settings": {"settings"}}`, or inline `// EXCISE-BEGIN tag writes: a,b`), and reject reasons matching `^diagnostic-only range:`.

### RE-4 · Dev/release parity gate · **Medium**

A `parity` subcommand: every excised span containing `probe::variant(` or `getenv(` must have a diagnostic `control_condition()`, or it is NEEDS-REVIEW. EXCISE ranges inside an `if/else` chain, or replacing a statement, are rejected (H-2).

### RE-5 · Prose and `getenv` lint · **Medium**

- Reject internal IDs and `file:line` citations in non-excised comments (H-3).
- No `getenv` outside excised ranges in `Emu/RSX/MTL` or in the shared RSX files the branch touches (H-1, H-5).
- Reject `\{\s*//\s*TODO\(excise\)` (joined-line artefacts).

### RE-6 · Defaults and cache flavour · **Medium**

- Assert `RPCS3_METAL_DIAGNOSTICS` defaults OFF and `MTL_DEBUG_LOGS` resolves to 0 in the release preset.
- The archive prefix (`MTLDevice.cpp:330`) separates dev builds only under `!NDEBUG`, so a RelWithDebInfo dev build shares the release archive key. Append `RPCS3_CACHE_FLAVOUR` (renamed from `RPCS3_PPU_OBJECT_FLAVOUR`) to `code_generation_key()`.
- In `cmd_verify` (`.py:1442–1477`), fail if the scrubbed tree contains `"-dev"` in any cache-name format string.

### RE-7 · Settings audit · **Low**

No dead settings in release (S-5).

### RE-8 · Manifest, shared-code report and size report · **Low**

Emit a manifest per release commit: units removed per file and the file list, with its hash in the RE-1 trailer. Also report:
- every non-Metal file the release commit touches, with line counts (H-5);
- functions over 200 lines and files over 2000 lines, as a warning.

### RE-9 · Small cleanups · **Trivial · reported**

- Drop the stale `test_rsx_metal4_dials.cpp` and `rsx_metal4_dial_list.inc` entries (`.py:100–101`, `:111–112`).
- Split the joined `\t{\t\t// TODO(excise)` at `MTLCommandRecorder.cpp:3896`.
- Shipped files must not cite `docs/research`.

---

## 13. Metal 4 experiments (M5 Pro, macOS 27.2.1)

The sources are in `/tmp/mtl4exp`: `e1`…`e8`, `common.h`, `render_common.h`, `build.sh`. Each was built with `clang++ -fobjc-arc`, with shaders compiled at runtime. All ran without the debug layer unless noted. The A18 Pro can differ in thresholds; re-run `e2` and `e7` there. Commit these sources (T-19).

### X-1 · Cross-queue event wait timeout (`e1_eventwait.mm`)

**Setup.** Queue B does `waitForEvent:ev value:1`, then a fill command buffer, then a second fill. The event is signalled after T seconds, or never.

| Event | T = 0.25–2 s | T = 4 s | T = 6 s / never |
|---|---|---|---|
| `MTLSharedEvent`, CPU signal | runs ~1 ms after the signal | times out at 4.002 s | both run at **~4.00 s** |
| `MTLEvent`, queue A signal | runs ~4 ms after the signal | runs after the signal, 4.009 s | both run at **~5.00 s** |

No error (`error == nil`); the fill executes, and `GPUStartTime` equals the end of the wait. There is no ~0.5 s wait timeout, and the queue keeps working. → C-26, §3.1.

### X-2 · Residency set growth (`e2_residency.mm`)

**Setup.** A shared placement heap is created mid-stream with 4 command buffers in flight, added to the queue-attached set, and every 16 KB page is touched.

| Heap | `newHeap` | `addAllocation` | `rs.commit()` | `requestResidency` | first use: commit → GPU start |
|---|---|---|---|---|---|
| 64 MB | 0.03 ms | ~0 | 0.002 ms* | 1.9–2.5 ms* | 0.8–3.9 ms |
| 256 MB | 0.05 ms | ~0 | 9.4–12 ms | 0.006 ms | 0.13–0.49 ms |
| 512 MB | 0.07 ms | ~0 | 19–31 ms | 0.006 ms | 0.14–0.49 ms |
| 1 GB | 0.1 ms | ~0 | **43–169 ms** | 0.01 ms | 0.1–0.5 ms |

\* The first heap absorbed one-time setup.

- `rs.commit()` costs ~40–165 µs/MB of blocking CPU. Remove + commit costs ~1–10 µs.
- **`addAllocation` without `commit()` silently drops every GPU write** (16 MB, 256 MB, 1 GB; buffers and heaps). `err = nil`, the queue stays healthy, and `containsAllocation` already returns YES.
- Removing a buffer while a command buffer using it is in flight (200 ms and 1.1 s kernels): no error, data written, and later command buffers also wrote.

→ ST-5, M-1, C-11, §20.

### X-3 · Store actions (`e3_storeactions.mm`)

| Case | Debug layer off | Debug layer on |
|---|---|---|
| Descriptor Store → `setColorStoreAction(DontCare)` | runs; pixel still stored | **asserts**: "store actions known at render command encoder init time may not be mutated" |
| Store → `setColorStoreAction(Store)` | runs | **asserts** the same |
| Unknown → Store | works | passes |
| Unknown, never set | **attachment not stored** (pixel 0) | no assert |
| Depth Unknown + stencil Store, depth never set | runs | no assert |
| Depth Unknown → DontCare + stencil Store | runs | passes |

→ N-12, G-18. The tree is compliant (§20).

### X-4 · Memoryless (`e4_memoryless.mm`)

**Setup.** 4× MSAA RGBA8 + Depth32Float memoryless (`allocatedSize` 0), resolved into a shared texture.

| Case | Debug off | Debug on |
|---|---|---|
| Clear + MultisampleResolve, depth DontCare | correct | passes |
| Memoryless in a residency set | ignored | **asserts** "residency sets do not support memoryless resources." |
| Load on colour | runs | **asserts** |
| Load on depth | **depth garbage** | asserts |
| StoreAndMultisampleResolve / depth Store | runs | **asserts** |

`new_transient_texture` is never made persistent, and it compiles to DontCare: compliant (§20). RSX MSAA surfaces must persist across passes, so memoryless MSAA (original §8.4, FINAL A-5) is won't-fix.

### X-5 · `waitUntilSignaledValue:timeoutMS:` (`e5_eventwake.mm`)

Works with `MTL4CommandQueue`. Latency from GPU end to CPU wake, 100 iterations:

| Method | p50 | p90 | p99 | max |
|---|---|---|---|---|
| `waitUntilSignaledValue` | 53.5 µs | 68.7 µs | 110.5 µs | 114 µs |
| poll `usleep(50)` | 61.4 µs | 83.8 µs | 92.7 µs | 94 µs |
| busy spin | 20.6 µs | 24.0 µs | 35.5 µs | 47 µs |

Timeouts of 1/5/20/100 ms returned after 1.13/5.64/21.0/101.0 ms. → `MTLTimeline.h` is right (§20).

### X-6 · Out-of-bounds access (`e6_oob.mm`)

**Setup.** A 4 KB buffer accessed by GPU address from compute and fragment shaders.

| Offset | Read | Write, then read |
|---|---|---|
| 0 | correct | correct |
| +4 KB, +16 KB | **0** | **persisted** |
| +1 GB, +16 GB, +256 GB | **0** | dropped |

No fault, no hang, `err = nil`. **MTL4 encoders do not retain PSOs**: a temporary PSO silently did nothing. → C-27, C-28, ST-2.

### X-7 · Non-terminating shaders (`e7_hang.mm`)

**Setup.** A loop with `step = 0` from a uniform, one fresh process per scenario.

| Workload | Result |
|---|---|
| Infinite fragment loop | killed at **50–70 ms**; `MTL4CommandQueueErrorDomain code=1`; underlying "Caused GPU Hang Error (00000003:kIOGPUCommandBufferCallbackErrorHang)" |
| Finite fragment draws | ~56 ms passed; ~64 ms killed in one run; 19 ms at higher clocks |
| One pass, 400 draws × ~3.5 ms (1.4 s) | **passes**: the limit is per draw |
| Infinite compute | **never killed** (150 s); the GPU was fine after process exit |
| Finite compute 1.8 s | passes |

**After a timeout:**
- After the first hang, the next trivial command buffer succeeds.
- After 2 (once 3) hangs, the queue is dead: every commit fails in ~0.04 ms without running. The top-level code stays 1; the underlying is `MTL4CommandQueueErrorDomain Code=5 "Ignored (for causing prior/excessive GPU errors) (00000004:kIOGPUCommandBufferCallbackErrorSubmissionsIgnored)"`.
- It is not process- or device-wide: a new MTL4 queue or a legacy queue works. Replacing the queue after every hang survived 6 hangs. 5 back-to-back processes never saw AccessRevoked or NotPermitted.

```objc
NSError* u = fb.error.userInfo[NSUnderlyingErrorKey];   // 1 = hang, 5 = SubmissionsIgnored
```
→ ST-2, ST-3, ST-7, G-16, G-17.

### X-8 · pthread QoS versus SCHED_RR (`e8_qos.cpp`)

| Attributes | QoS reported | Effective |
|---|---|---|
| Default | DEFAULT | timeshare, 31 |
| QoS USER_INTERACTIVE only | USER_INTERACTIVE | timeshare |
| QoS UI, then `setschedpolicy(RR)` + `setschedparam(99)` | **UNSPECIFIED** (wiped) | RR, reports 99, **Mach base 63** |
| RR/99 first, then `set_qos_class_np` | **EINVAL**, UNSPECIFIED | RR, 63 |
| Runtime `set_qos_self(UI)`, then `pthread_setschedparam(RR,47)` | UNSPECIFIED | RR, 47 |
| Runtime RR first, then `set_qos_self` | **EPERM** | RR, 47 |

`sched_get_priority_max(SCHED_RR)` reports 47, yet 99 is accepted and clamped to 63. → `Thread.cpp` is correct (§20), PF-9, CPU-1, CPU-2, U-2.

### Experiments still to run

| ID | Experiment | Decides |
|---|---|---|
| X-9 | `e7` on the A18 Pro: per-draw fragment limit and hang → ignored count | ST-2 cap; whether G-17 tiling is needed |
| X-10 | `e2` on the A18 Pro under pressure (allocate 5 GB anonymous first), 195/390 MB | ST-5 / hypothesis 3 |
| X-11 | Empty-stage barrier drop: compute A writes → empty render pass with the barrier → compute B reads; 10k iterations | C-5 |
| X-12 | `opaque` layer A/B with present-through-MTL4 | C-30 |
| X-13 | Residency-set add/remove/commit on thread A while queue B commits with the set attached | Hypothesis 4 |
| X-14 | `NaN*0.0` and `isnan` under relaxed versus safe math, M5 Pro and an M1-class GPU | C-25 |
| X-15 | sRGB view of a swizzled view: compose or replace? | C-33 |
| X-16 | Stencil-only `X32_Stencil8` view of `Depth32Float_Stencil8` without `PixelFormatView` under validation | N-6 |

---

## 14. KosmicKrisp and Vulkan comparison

KosmicKrisp paths are relative to `/tmp/mesa-kk/src/kosmickrisp/`, and its WSI files are under `/tmp/mesa-kk/src/vulkan/wsi/`.

**Where RPCS3 leads:**
- bounded sliced waits with a hang witness;
- detailed feedback diagnostics;
- binary archives (`PipelineDataSetSerializer`, 32 lookup archives, crash-safe flush), where KK recompiles MSL from its cache;
- async compiles plus `setShouldMaximizeConcurrentCompilation`;
- heap suballocation, where KK uses one heap per allocation;
- memoryless attachments (KK defines them but doesn't use them);
- the ZCULL encoder-generation cache.

| # | Area | KosmicKrisp | RPCS3 | Action |
|---|---|---|---|---|
| K-1 | Submit and sync | New commit options per commit; feedback → `check_device_lost` → `vk_device_set_lost`; DEVICE_LOST short-circuit; residency commit before command buffers; `waitForDrawable`/`signalDrawable` around each | Stricter waits; deferral hole (ST-1); no error classes (ST-3) | ST-1, ST-3 |
| K-2 | Residency | One device set; add/remove at alloc/free under a mutex; `commit()` + `requestResidency()` each submit; layer set requested | Persistent set (256), commit before each commit, timeline-gated removal; `requestResidency` only on the layer set | G-13, C-11 |
| K-3 | Budget | WA20: refuse > 95% of `recommendedMaxWorkingSetSize − currentAllocatedSize` on macOS 26 | Checked every 30 frames; accepts macOS 26 | G-12, G-13 |
| K-4 | Memory | Heap per allocation; 128 KiB command-buffer upload pool (≤32); dedicated above | Suballocation; ring 1 MB → **uncapped** (64 MB is the per-allocation cap) | M-1, G-15 |
| K-5 | Store actions | Unknown at creation, decided at end; LOAD + STORE_NONE forces store; a restarted pass is rewritten to LOAD | Unknown at open, store plan at close | Compliant; N-12 |
| K-6 | Barriers | Producer/consumer optimisation; queue barriers with alias visibility; in-pass barriers only to vertex/object/mesh; MSAA always splits; **pending stages chained because Metal drops barriers for stages with no work** | Fixed producer mask; consumer narrowed at unknown successor | C-1, C-5 |
| K-7 | Partial render areas | ALL↔FRAGMENT barrier, because Metal forbids overlapping passes | Full-surface passes, but check back-to-back scissored partial passes on one target | Verify |
| K-8 | Framebufferless | No attachments, array length 0; DXVK maximal extents caused device loss | Memoryless scratch depth | Keep; clamp extents to the surface |
| K-9 | Depth bounds | `setDepthTestMinBound` on GPU family ≥ 10 | Mirror emulation | Native on Apple10+ only; the A18 Pro (Apple9) keeps the mirror (PF-5) |
| K-10 | Pipelines | One `MTL4Compiler` per device (WA11); synchronous; MSL cache | Archives, async, rotation on 27+ | G-7. Flexible (unspecialized) pipelines for blend/format variants are blocked on the vendored metal-cpp; regenerate it with the macOS 27 headers |
| K-11 | Binding | Bindless; root/samplers/per-draw tables at slots 0/1/2; 2^20 descriptors | Fixed slot map (31/51/16), changed-slot writes | Keep (bindless was dropped deliberately, FINAL A-4). Use KK's root-table layout if textures outgrow 16 samplers |
| K-12 | Queries | Device-wide visibility buffer (32768); `MTL4CounterHeap` timestamps, reused inside a pass because reissue can return 0; predicates in compute | Persistent visibility buffer, Accumulate; no GPU timestamps | Add counter-heap timestamps for profiling; C-4 |
| K-13 | Present | `allowsNextDrawableTimeout`, 3 drawables, `nextDrawable` loop up to 1 s; presented handler + condition variable; **`opaque = NO` to work around a Metal 4 present bug** | Display-link handover, stale-size drop, `presentAfterMinimumDuration`, `opaque = YES` | C-30, PF-8, PF-16 |
| K-14 | Errors | Enum including AccessRevoked ("too many timeouts or hangs") | Witnesses only | ST-3 |
| K-15 | Testing | Vulkan CTS 1.4.6.2 on M1–M6, A18, macOS 26/27; workaround toggles by OS/family | 13 files, ~373 cases; no workaround table | T-*, H-15 |

**KosmicKrisp workarounds and RPCS3's exposure:**

| WA | Issue | Status |
|---|---|---|
| WA13 | Index OOB with non-32-bit-aligned buffers | Exposed (C-24) |
| WA14 | NaN folding under relaxed math | Exposed (C-25) |
| WA7 | Sample mask ignored for stencil without colour | Possibly exposed (C-31) |
| WA2 | M5 compiler crash/hang on `while(true)` | Exposed through compiled vertex programs (ST-7); ST-2's bounded loops avoid it in the interpreters |
| WA9 | Early loop reconvergence | Watch the interpreter loop |
| WA16 | M5 OOB LOD clamp | Don't rely on OOB LOD |
| WA10 | `bcsel` miscompile before M3 | Not on target |
| WA15 | Volatile coherent | Not used |
| WA19 | M1/M2 threadgroup spill zeros with indirect dispatch | Not used |
| WA20 | macOS 26 kernel panic past the working set | G-12 |
| WA12 | macOS 26 last-index drop | G-12 |
| WA18 | macOS 26 stale reads after a barrier on M3+ | G-12 |
| WA11 | Concurrent compilers on macOS 26 | Handled; G-7 |
| WA8 | Rosetta heap mismatch | Not applicable |
| WA1–6 | Older compiler bugs | Not on target |

**From KosmicKrisp code comments:**
- Producer barriers don't synchronise depth/stencil resolves, so KK forces meta resolves. RPCS3 resolves in its own pass: fine.
- Metal validation rejects empty calls. Audit zero-count draws and dispatches: `clamped_index_count == 0` must skip the call.
- Reissued timestamps inside a pass can return 0 (K-12).

**APIs KosmicKrisp uses that RPCS3 doesn't:**
- `requestResidency` on the main set;
- the working-set allocation gate;
- `MTL4CounterHeap` + `writeTimestampWithGranularity` + `resolveCounterHeap`;
- `MTLFence` `updateFence`/`waitForFence`;
- per-encoder used-stage queries;
- `setDepthTestMinBound:maxBound:`;
- `setVertexAmplificationCount`;
- indirect draws and dispatches;
- `waitForDrawable`/`signalDrawable` around every command buffer.

**RPCS3's Vulkan backend as the parity reference:**

| Area | Vulkan | Metal |
|---|---|---|
| Offloader deadlock (`VKGSRender.cpp:1093–1113`, `:1198`) | Handled | Missing (ST-4) |
| Present timeout (`VKPresent.cpp:259–263`) | `swapchain_unavailable`, recover | Device loss (G-1) |
| `flush_command_queue` (`:1741–1784`) | Hard sync resets and drains; loss raises a backend interrupt | — |
| Fence waits (`vkutils/sync.cpp:563–588`) | Bounded when a timeout is given; otherwise a spin that dies on error | — |
| Readback (`VKTextureCache.cpp:1460–1476`) | 2 s timeout, result ignored | Bounded; fix C-6 so the deferred path matches |
| Temporaries | 256 MB byte cap | Count cap (M-5) |
| Pitch conversion | GPU | Full reload (PF-2) |
| Conditional render | Sums all sources | First source only (C-4) |
| Typeless depth↔RG16 | `copy_image_typeless` | Refused (C-18) |
| ColorSpace remap setting | Honoured | Ignored (S-1) |
| Vertex cache | Weak cache, or null when disabled | Honours the setting; generation bug (C-3) |

---
## 15. Measurement plan

**Standard run.** Demon's Souls tutorial, spawn to the first fog gate. 3 runs, Neo on battery and on AC, release preset (after R-1), cold and warm caches recorded separately.

### 15.1 GPU backend metrics

| Metric | Source | Target |
|---|---|---|
| Stall rate at spawn | 20 cold-cache spawns | 0 permanent; every GPU fault ends in a recovered queue or a clean loss message |
| `interpreter_aborts` | ST-2 counter | 0 in normal content |
| GPU fault classes | ST-3 log | Counted per class |
| `commits_per_frame`, `pool_waits_per_frame`, `readback_commits_per_frame` | PF-1 counters | ≤ 6 commits, 0 pool waits |
| `deferred_faults`, `readbacks` per frame | ST-8 counters | Flat over the exposure phase |
| Texture/readback wait per 300 frames | probe block | < 0.5 s |
| `upload_bytes_by_tag` per heavy frame | PF-2 counter | < 32 MB; background reloads ~0 after warmup |
| Ring capacity per slot | M-1 | ≤ 64 MB; no growth events after warmup |
| `rs.commit()` time | `os_signpost` around `flush()` | < 1 ms p99 |
| `sync_compiles`, `draws_skipped_compiling` | PF-3 counters | 0 sync compiles after the first visit |
| `pass_restarts` | existing release counter | 0 |
| Per-subdraw CPU | `os_signpost` in `emit_geometry` | < 1 µs common path |
| `env_uploads`, `state_sets`, `table_binds` | PF-11 counters | Trend only |
| Variant draws (depth bounds, sample mask) and HSR-rejected ratio | counters at `MTLDrawPrepare.cpp:1808/1817` + Xcode GPU counters | Before/after the ST-2 discard change |
| Heap allocations on the per-draw path | Instruments Allocations | 0 |
| GPU-visible memory | `currentAllocatedSize` + `task_info` | < 1.2 GB at 720p; flat over 10 minutes |
| Frame pacing | display-link timestamps | 30 fps held through the exposure phase |

### 15.2 CPU metrics (CPU-19)

- Average fps, 1% and 0.1% lows, and a frame-time histogram.
- PPU/SPU utilisation and reservation misses.
- `powermetrics --samplers cpu_power` for P/E residency and package power.
- Instruments System Trace for QoS and core placement.
- Runs on a ≤4 P-core machine and on a Pro.

### 15.3 Capture checklist for the next stall

- 2876-equivalent `gpu started/ended`, plus the underlying error code and description.
- `interpreter_draws` and the heaviest draw in the failing commit.
- Ring growth events, `rs.commit()` time and `pass_restarts`.
- Whether the queue became SubmissionsIgnored.
- Active dev switches (H-2 banner).

### 15.4 Runtime validations still owed

These come from the original review's §11. Run each once:
- validation-layer run (G-18);
- no seam at 100% scale;
- Write Color Buffers without flashing;
- water with Safe math versus Relaxed (C-25);
- A4R4G4B4 titles, 3D-texture titles, RSX AA titles;
- depth range and invariance (original C19/C5);
- ASan plus validation on 5 titles.

---

## 16. Status of earlier review items

The four carry-over audits re-checked every actionable item in the six earlier documents against `bc5a93dd9` (§19.8):

| Document | Items checked | Result |
|---|---|---|
| Part 2 + Part 3 | 104 | 85 fixed, 11 obsolete, 8 pending |
| Original | ~120 | Nearly all H/M/L fixed; ~22 pending (roadmap, settings, upstream, hygiene) plus the compiled-vertex loop |
| FINAL + CPU-native | 159 | 79 fixed or obsolete, 80 pending (45 of them CPU-side) |
| REVIEW-VI (rest) | ~90 | Most hacks fixed; the rest partial or covered |

**Every pending item is restated in §2–§12 of this document.** The tables below give the status of the major items and map pending ones to their IDs here.

### 16.1 The 14 commits since REVIEW-VI

| Commit | Subject | Verdict |
|---|---|---|
| `5f7602880` | close S/P items, fix empty readback flushes | Hints and labels good. The loss deferral became ST-1, and the barrier narrowing became C-1. |
| `07750557d` | scratch tree passes the scrubber | Nothing functional |
| `f4e731b58` | close REVIEW-VI findings, completion timeline | `MTLTimeline.h` bounded sliced wait good; callback API dead (N-4) |
| `e63034369` | draw resolve stage + loss lifecycle | `MTLDrawStages.h` behaviour-preserving; lifecycle never gates (G-10) |
| `b4af0603f` | interpreter depth compare | Correct order versus depth export; MSAA depth bounds texture type (C-7) |
| `f08f959ee` | vertex window from pure inputs | Good; u32 wrap edges (C-9) |
| `0aad4a9d2` | verified 128-bit interpreter key | Correct; FNV cost on every backend (N-9) |
| `7ab1b2a8e` | present witness | **R-1 compile break** |
| `cdfe5a34b` | present witness (source/drawable) | Diagnostic only |
| `4ca17a5f9` | fragment literal block out of `emit_geometry` | Fine |
| `e726c74ac` | docs: second stall capture | Evidence; vertex data misattributed to the upload ring (§16.4) |
| `b3b1853f4` | readback waits bounded to their own copy | Fixes the wait; adds the commit storm (PF-1); ignores timeouts (C-6) |
| `77e820001` | pass actions compiled at close, tile-memory transients | Compliant with Apple's rules (X-3, X-4); latent edges (N-12) |
| `bc5a93dd9` | one commit scheduler with per-entry deadlines | Works; `clear()` collapses deadlines (N-4) |

### 16.2 REVIEW-VI S/B/P items

| Item | Status | Where now |
|---|---|---|
| S-1 loss teardown | Partial: unprotect, waiter wake and `stop_acquire` in; leak branches `:644/:659` skip release; deferred unprotect; `producer_wait` unbounded | ST-4, H-7 |
| S-2 interpreter bound | Partial: fragment guard before the jump, 65,536 cap; vertex interpreter address-bounded only; compiled vertex `while (true)` | ST-2, ST-7 |
| S-3 ZCULL hints | Fixed (`MTLSync.cpp:96–128`) | (PF-1 for cadence) |
| S-4 host labels | Fixed (+150 µs for all label types) | — |
| S-5 recoverable freezes | Mostly fixed: 250 ms → 16 ms (`MTLDrawPrepare.cpp:1769`), refusals skip (`:1939–1946`); interpreter-only still sync-builds (`:1931`) | PF-3 |
| S-6 smaller risks | Link-worker join bounded (10 s, then abandon, `MTLProgramPipeline.cpp:1187–1230`); `~pipeline_jobs` unbounded but unreachable on the leak path. The CPU-timeout deferral sits in `mark_device_lost`, which feedback calls: regression | ST-1, G-6 |
| B-1 depth scale | Fixed (`MTLBlit.cpp:84,107`) | — |
| B-2 interpreter depth bounds / sample mask | Fixed for non-MSAA | C-7 |
| B-3 ABGR4 | Fixed (identity) | — |
| B-4 store-action contract | Fixed | N-12 edges |
| B-5 global present gate | Partial | G-8 |
| B-6 overlay retire tiers | Fixed; minor race | C-38 |
| B-7 display-link pacing | Fixed (handover = one refresh) | PF-8 refinements |
| B-8 copy WAR | Partial | C-12 |
| B-9 interpreter-only 2 s wait | Fixed → one 16 ms wait (exclusive branches) + sync fallback | PF-3 |
| B-10 registry dangle | Fixed (dev); destructor doesn't detach feedback | G-3 |
| B-11 staging zero height | Fixed | — |
| B-12 unnormalized samplers | Fixed; overrides `force_nearest` | N-13 |
| B-13 RSX self-fault | Not done | ST-6 |
| B-14 archive idle window | Fixed; generation 0 still races | G-7 |
| P-1 PPU store hook | Fixed: excised, and dev emits the call only when the watch is on at translation (`PPUTranslator.cpp:1002`, `PPUThread.cpp:5854`) | — |
| P-2 conditional render | Fixed with four defects | C-4 |
| P-3 readback waits | Fixed with defects | PF-1, C-6 |
| P-4 interpreter refusals sync | Partial | PF-3 |
| P-5 thread QoS | Fixed (QoS only; X-8 confirms) | PF-9, CPU-1, CPU-2 |
| P-6 depth mirror | Broken (serial not bumped; pass split per refresh) | C-2, PF-5 |
| P-7 vertex cache | Broken (generation) | C-3 |
| P-8 barriers | Regressed | C-1 |
| P-9 `getenv` on hot paths | Partial | H-1 |
| P-10 compile backlog | Fixed (ready queue) | — |
| P-11 ring/snapshot shrink | Partial (no cap; high-water bug) | M-1, ST-5 |
| P-12 smaller items | Fixed/replaced (visibility mode, `saved_constants`, import page index, pooled readback helper; view generation → ring) | C-23 |
| §7.5 transients in tile memory | Done (X-4 compliant) | — |
| A-8 zero-copy vertex streams | Not done | PF-4 |

### 16.3 REVIEW-VI hacks, rewrites, scrubber, PR plan

**Hacks.**
- H-1 DeS epilogue rewrite: fixed (removed).
- H-2 `RSX_FP_LITERAL_FIX`: removed; a diagnostic census remains in shared code (H-5).
- H-3 loss exit inside EXCISE: fixed.
- H-4 CPU conditional render: fixed; defects in C-4.
- H-5 interpreter waits then sync compile: partial (PF-3).
- H-6 polling `await_value`: fixed (2 ms slices); timeout-as-loss is G-1.
- H-7 XOR block key: fixed; TOCTOU is C-10.
- H-8 50 ms hint limit: fixed.
- H-9 global external fence: partial (G-8).
- H-10 RSX self-fault TODO: open (ST-6).
- H-11 Depth Bias Scale: fixed (removed; matches VK non-NVIDIA).
- H-12 shared `v10` PPU tag: fixed (`v11` + `-dev`).
- H-13 stale release branch: open (R-3, RE-1).

**Rewrites.**
- 7.1 draw split: partial; `end_draw` grew to 1719 lines (H-4).
- 7.2 timeline scheduler: partial (N-4).
- 7.3 loss state machine: inert (G-9, G-10).
- 7.4 per-entry fences: partial (G-8).
- 7.5 render graph: partial (PF-18 decision).
- 7.6 shader strategy: archives live; interpreter refusals and flexible pipelines remain (PF-3, K-10).
- 7.7 bindless: replaced by argument tables (K-11).
- 7.8 comment hygiene: open (H-3).

**Scrubber.**
- X-1 range validation: partial (RE-3).
- X-2 parity: open (RE-4, H-2).
- X-3 prose lint: open (RE-5).
- X-4 cache flavour: partial (RE-6).
- X-5 dead capture setting: open (S-5).
- X-6 macOS release CI: partial (RE-1).
- X-7 fast-forward release commits: open (RE-1).
- X-8 release defaults: partial (H-1, RE-6).
- X-9 manifest and size budget: open (RE-8).
- X-10 small cleanups: open (RE-9, H-17).

**PR plan.**
- PR3, PR4, PR5, PR6 and PR8: done.
- PR1, PR2, PR9, PR11, PR15 and PR16: partial.
- PR7 and PR12: done with defects.
- PR10 and PR14: broken (C-2, C-3).
- PR13: open (ST-6).

**REVIEW-VI "checked and sound", re-checked:**
- Pass graph: still sound.
- `~handle` deferred release: still sound.
- Present-thread data access: challenged (C-22).
- Fault queue: challenged (ST-4).
- "Diagnostics cost under 1%": challenged (H-1).
- "Per-draw path has no heap allocations": unverified (§15).
- "Scrub clean": true for `check`, but not compile-proof (R-1).

**REVIEW-VI author claims.**
- Implemented as claimed: the timeline, depth bounds/sample mask, shadow compare, the 128-bit key, the scrub allowlist, B-6, B-14, M-1, P-10, draw stages, surfaces, compile-at-close, tables, archives.
- Lifecycle: exists but inert.
- B-5 "snapshots release on their own present fence": no, they use the global gate.
- `EXPERIMENT-memoryless.mm` doesn't exist.
- Two cited commits (`fd6aec71f`, `ce7582f6e`) don't exist.

**REVIEW-VI live investigation (§15).**
- Done: drawable-wait recording, the drawable ID/source/fill-value witness, the skip-drawable-wait switch.
- Obsolete: the event-versus-drawable suspects, the snapshot use-after-free suspect.
- Superseded: the ring A/B (ST-5 pre-size A/B, M-1).
- Partial: producer GPU times in the error line (ST-3).
- Answered: the timeout budget (X-7).
- Open: the fault census (ST-8), the Dynamic Exposure A/B (§10.2), the P-3 re-measure (§15).
- Lost: the evidence artefacts (T-19).

### 16.4 REVIEW-VI's stall claims, re-checked

| Claim | Now |
|---|---|
| "RSX 2876 never started on the GPU" (VI line 1214) | Not supported. Its own quoted line says "gpu started at …", and the printer emits "never started" only when the start time is 0. VI lines 1149–1150 described the present-failure dump, where 2876 showed `0.000` because its feedback hadn't arrived; that was accurate at the time. VI §15.2 warns that failed commits' timestamps are unreliable, so "started" is supporting evidence, not proof. |
| "The timeout is caused by the producer commit not making progress" | Consistent. Code 1 is the hang watchdog (X-7). |
| "The last 4.6 MB of vertices" in the upload ring | Misattributed: vertices use `stream_ring`. The 4.6 MB is post-growth `upload_offset`. |
| Lead: the 390 MB ring growth | Real defect (M-1); explains a 16–64 ms hitch, not a hang (X-2). Hypothesis 3. |
| §15.7: the wait mechanism is fine | Consistent with X-1, plus the silent 4–5 s give-up (C-26). |
| §15.9: sub-20 fps = P-3 readback storm | Consistent. `b3b1853f4` addresses the wait; PF-1 and ST-8 are the new cost. |
| §13: "B-13 narrowed: no RSX-thread faults observed" | The code still documents the per-frame RSX-thread fault (ST-6). Instrument before closing it. |

### 16.5 FINAL

**Fixed:**
- F-1 through F-4, F-6 (one residual, G-8);
- M-1 through M-4, M-6 through M-8, M-10 through M-13, M-15, M-16, M-18, M-19 (raw pointer behind an assert option);
- L-1, L-2, L-5, L-6, L-9, L-11 through L-14, L-16 through L-32;
- P-1 through P-8, P-12 through P-16.

**Obsolete:** L-33, L-34, A-4, §8.

**Pending, with where each lives now:**

| FINAL item | Here |
|---|---|
| F-5 CI build step | RE-1, RE-2 |
| M-5(e) depth↔RG16 | C-18 |
| M-14 generation 0 | G-7 |
| M-17 diagnostics default | H-1 (reversed) |
| M-20 interpreter compile | R-2, T-1 |
| L-3 interpreter vertex textures | PF-3 |
| L-4 warm internal pipelines | PF-3 |
| L-7 IDs in comments | H-3 |
| L-8 GPU tests | T-13 |
| L-10 FIFO underflow | C-35 |
| L-15 tautological tests | T-10 |
| P-9 barriers | C-1, C-5, PF-6 |
| P-10 encoder churn | PF-5, PF-6, PF-1 |
| P-11 async readback | PF-1, C-6 |
| A-1 interpreter-first / flexible pipelines | PF-3, K-10 |
| A-2 fold prepare/emit | H-4, PF-17 |
| A-3 per-queue timelines | G-8, G-9 |
| A-5 pass graph remainder | PF-18 |
| A-6 GPU uploads | PF-2, PF-7 |
| A-7 GPU index conversion | PF-14 |
| A-8 zero-copy streams | PF-4 |
| A-9 present pacing | PF-8, C-30 |
| §7.2 scrubber CI | RE-2 |
| §7.3a, b, c, h, i settings | S-4, S-5, S-6, S-7, S-8 |
| §7.4 probe variants | H-1 |
| §7.5 target layout | H-4 |
| T-F2/F3/F4/F6/M2/M6/M7 tests | T-13, T-4 |
| T-run (ASan + validation on 5 titles) | §15.4 |
| Phase 3 stats | PF-11 |

Stale comments `MTLPresentFrame.cpp:849–850` and `MTLFormats.h:97` are in H-17.

**Superseded FINAL decisions:**
- **P-9/MR1:** narrow by default. Now: StageAll at unknown successors (C-1).
- **M-17:** diagnostics on by default in dev. Now: off for any measured build (H-1).
- **A-4:** bindless. Now: keep the slot map (K-11).
- **A-5:** memoryless MSAA. Now: won't-fix (X-4).
- **A-9:** `presentAfterMinimumDuration` on top of the display link. Now: dropped (PF-8).
- **§7.3** removed settings, while this review proposes new ones. They are dev-only (S-11).
- **F-1** still stands: sampler invalidation is gated, not removed (PF-8).

### 16.6 Part 2 and Part 3

**Pending items, with where each lives now:**

| Item | Here |
|---|---|
| N4 HSR measurement | §15.1 |
| N7 depth-pack kernel test | T-7 |
| N2 round-trip test | T-8 |
| N22 macOS 26 | G-12 |
| N23 old pipeline folders | G-7 |
| N31 import block test | T-9 |
| N46 guest-window accounting | M-8, M-2 |
| N48 generation 0 | G-7 |
| N50 formatting | H-16 |
| N51 diagnostics default | H-1 |
| N52 magic numbers, tautological tests | H-6, T-10 |
| T8 caveat 1 (sRGB of a swizzled view) | C-33 |
| C27 classifier | H-6 |
| D1 stride template | N-18 |
| R3-12 alternative / §6.4b | PF-15 |
| §6.2 validation CI | G-18 |
| §6.4c/§6.4e drawable delivery | PF-16 |
| §6.6 interpreter coverage | PF-3 |
| §6.7 `requestResidency` | G-13 |

**Reconciliations:**
- **N21 versus R-2:** the gate is incomplete; fix with R-2 and T-1.
- **N39 snapshot ring versus PF-8:** present from the surface directly; PF-8 wins now that the present queue waits on the RSX event (N40).
- **R3-38 bounded 500 ms wait versus PF-8:** non-blocking ring.
- **N26 16-buffer cap versus PF-1:** wait on the oldest buffer, or raise the cap.
- **N46 fatal gate versus M-2:** insufficient until heaps shrink.
- **N48 versus G-7:** G-7 is N48's original design.
- **R3-39 versus N-6:** probe first (X-16).
- **R3-7 versus PF-10:** PF-10 is the follow-up.
- **N9 versus N-1:** rename.
- **IDs written into code comments by Part 2/3 fixes versus H-3:** rewrite before the lint.

**Deliberate deviations:**
- N15: the packed MSAA present averages instead of presenting the mosaic as stored.
- N47: depth bias is passed through unscaled.

Both are recorded in C-38.

### 16.7 The original review

**Fixed:**
- F7, S1, C4, A1, C1, T1 (by a different fix), T2–T6;
- C8+C2, C19, C27, C14 (pipeline list keyed on its own version), L1–L3, L5, C20, D1;
- A2, C5, C9, C10 (by a different fix), C11, C13 (same size), C23, C26, C29, C30;
- R1, L4, L6, L7, T7–T9, C6, C22, C25, D2;
- U1, C28, P1, C12, C31, T10, T11, C7, D5;
- H1, H5.3/.4/.7;
- R1, R6 and R8 of its redesign list;
- §9.1/.2/.4/.5/.6/.9/.10/.11/.12;
- WA14/17, WA13, WA11.

**Obsolete:** F2, F3, F5, D3, Conservative barriers.

**Pending, with where each lives now:**

| Original item | Here |
|---|---|
| C17 waits | PF-3 |
| F6 ring fills in pass | PF-17, ST-6, PF-10 |
| F4 RSX-thread waits | PF-8 |
| C18 refusals | PF-3 |
| O1 lazy internal pipelines | PF-3 |
| D4 line width | C-37 |
| H2 upstream PR | U-7 |
| H3 doc references | H-3 |
| H4 tests | T-11, T-12 |
| H5.1 format table | T-18 |
| H5.2 surface DMA | PF-2 |
| H5.5 overlay tables | G-23 |
| H5.6 file split | H-4 |
| H5.8 uniform fields in the pipeline key | PF-13 |
| H5.9 dead state | H-10 |
| R2 lifetime | G-23 |
| R3 split | PF-17 |
| R4 AOT | T-17 |
| R5 format table | T-18 |
| R7 golden images, hotkey, debug groups | T-14, T-16 |
| R9 upstream branch | §11 |
| §8.4 8 px rounding | PF-19 |
| §8.4 memoryless MSAA | won't-fix, X-4 |
| §8.5 texel remap | S-1 |
| §8.8 MetalFX | S-10 |
| §8.9 async queue, §8.10 passthrough DMA | deferred, §16.9 |
| §9.3 copies in pass | PF-17 |
| §9.8 flexible pipelines | K-10 |
| §10 settings | S-1, S-2, S-3, S-9, S-10 |
| Capture hotkey | T-16 |
| §11 runtime checks | §15.4 |
| §12 PRs 1–5 | U-1, U-6, U-7, U-9 |
| §12 issues (16 KB policy, `supports_transfer`) | §11 issue list |
| §13.1 per-helper pragma | C-25 |
| WA2 compiled vertex loop | ST-7 |
| #19791 shader clip | C-36 |
| C13 different-size tail | C-34 |

**Don't apply these original fixes:**
- **T1 swizzle** `{A,B,G,R}`: it misread `ABGR4Unorm` as MSB-first. The code uses Apple's LSB-first naming and returns `{R,G,B,A}`.
- **C10** `gl_FragCoord.z` test: depth bounds tests the *stored* depth, through the mirror.

**Reversed original decisions:**
- **L1 (CPU timeout = loss):** reversed by G-1.
- **C1 (relaxed math + integer guards is enough):** refined by C-25.
- **R3's "Conservative barriers" A/B switch:** it was deleted, and its absence hid C-1. Consider reinstating it as a dev-only switch.

**The tracker is wrong too.** `docs/research/metal4/design/METAL4-REVIEW-IMPLEMENTATION.md` §5a–5c marks D3 and C17 done (H-17), and its line numbers predate the file split.

### 16.8 The CPU-native review

`cpu-native-p1` is not merged (§7.1).

**Fixed at HEAD:**
- 3.2a (RR 99 dropped);
- 3.3a (Game Mode plist).

**Obsolete:**
- 2.1-decommit (upstream `fb6737b1c`);
- 2.1-v10;
- 2.1-prio;
- 2.1-nvtier.

**Pending, with where each lives now:**

| CPU-native item | Here |
|---|---|
| 2.1-JIT, PR2, PR3 | CPU-7 |
| 2.1-slab, pageidx, IBTC, stvlx | CPU-17 |
| 2.1-LSE2 | CPU-9 |
| 2.1-subpage | CPU-8 |
| 2.1-region, 3.1 | CPU-12 |
| 2.1-PGO | CPU-15 |
| 2.3 SME | CPU-18 |
| 3.2b | CPU-1 |
| 3.2c | CPU-2 |
| 3.2d | CPU-16 |
| 3.2e | CPU-13 |
| 3.3b | CPU-14 |
| 3.4a–c | CPU-6 |
| 3.5a | CPU-3 |
| 3.5b | CPU-4 |
| 3.6 | CPU-5 |
| 3.7a | CPU-10 |
| 3.7b | PF-10 |
| 3.8a, b | CPU-11 |
| §7 measurement | CPU-19 |

**One conflict.** The CPU review allowed short periodic `SCHED_RR` for audio. X-8 shows RR wipes QoS and clamps priority. If RR is ever used, request 47 and set no QoS.

### 16.9 Deferred by decision

| Item | Why deferred | Revisit when |
|---|---|---|
| Async transfer queue (`MTLDevice.cpp:992`) | Cross-queue waits give up silently (C-26), and the barrier model is still being fixed | After C-1, C-5, C-26 |
| Passthrough DMA (`MTLDevice.cpp:1001`) | Same reasons | Same |
| Memoryless MSAA surfaces | RSX MSAA content persists across passes | Won't-fix |
| Bindless | Fixed slot map suffices | Textures outgrow 16 samplers |
| Whole-frame render graph | Multi-week; per-pass fixes first | PF-18 |
| Wide lines | Parity with VK's practical behaviour | A title needs them |

---

## 17. Scorecard and distance to a state-of-the-art default backend

### 17.1 Scores (0–10)

| Dimension | Score | Why |
|---|---|---|
| Correctness | 5 | **For:** careful draw/pass logic matching Vulkan; compliant with Apple's store-action and memoryless rules. **Against:** C-1/C-5 barriers, C-2 mirror, C-3 vertex cache, C-4 predicate, ST-2/ST-7 bounds, R-2. |
| Robustness | 3 | ST-1 deferral, G-1 timeout-as-loss, G-5 leak, G-3 use-after-free, ST-4 unbounded guest spins, G-2 unchecked allocations, 25 release `ensure`s. |
| Performance | 4 | **Good:** binder diffs, latching, pass absorption, async links, archives, suballocation. **Bad:** PF-1, PF-2, PF-3, PF-5, PF-6, PF-8, PF-13. |
| Memory (8 GB) | 4 | Uncapped ring, heaps never shrink, present duplicates, no allocation-time budget. |
| Maintainability | 3 | 1719- and 1491-line functions, 600 `TODO(excise)`, ~1300 internal-ID tokens, 378 `file:line` comments, dead paths, 8.9k lines in shared code. |
| Testability | 4 | **For:** 13 files, ~373 cases, strong pure-logic tests. **Against:** nothing tests the recorder/feedback/loss path, the present thread, the flush queue, `pipeline_jobs`, the allocators or the ring, and nothing drives the GPU. |
| Observability | 6 | **For:** excellent dev witnesses, and a release stats line (commits, waits, restarts, skipped compiles, interpreter n/m, upload/readback bytes). **Against:** diagnostics on by default, switches through environment variables, silent fallbacks, no per-tag upload or fault census. |
| API conformance | 6 | Store actions and memoryless compliant; residency partial (no `requestResidency`, removal ordering); no validation CI. |
| Release hygiene | 2 | The release tree doesn't compile (R-1); diagnostics on (H-1); shared-code breakage (R-2); stale release branch (R-3). |
| CPU on Apple silicon | 4 | **For:** QoS-only and the Game Mode plist. **Against:** compile workers at top QoS, yields, 64-byte stride, and none of `cpu-native-p1` merged. |

### 17.2 Distance

**Tier 0: cannot ship (days).**
- R-1, R-2, RE-2.

**Tier 1: must fix before Metal is the default on macOS (~14 PRs, ~6–8 engineer-weeks).**

| Area | Items |
|---|---|
| Loss model | ST-1, ST-3, G-1, G-3, G-5, G-9, G-10 |
| Fault path | ST-4, ST-6 instrumentation, ST-8, H-7 |
| Shader bounds | ST-2, ST-7, C-10 |
| Barriers | C-1, C-5 |
| Upload ring and residency | M-1, G-13, C-11, G-12 |
| Depth mirror and vertex cache | C-2, C-3, C-8 |
| Conditional render | C-4 |
| Readbacks and commits | C-6, PF-1 |
| Diagnostics | H-1, H-2 |
| Allocation failure | G-2, G-4 |
| Memory that shrinks | M-2, M-3, M-4 |
| No blocking compiles | PF-3, PF-13 |
| CPU QoS | CPU-1, CPU-2 |
| Release pipeline | RE-1 |

Each comes with fault-injection tests (T-2 through T-6).

**Tier 2: parity with Vulkan (~12 PRs, ~4 weeks).**
- PF-2 (GPU pitch conversion, direct loads);
- C-19;
- the present side of G-1;
- PF-6, PF-7, M-5;
- PF-4 zero-copy streams;
- C-7, C-9, C-12 through C-18 and C-33;
- S-1 through S-3;
- H-5;
- CPU-3, CPU-5, CPU-6;
- T-13 and T-14.

**Tier 3: best in class (~10 PRs, ~4–6 weeks).**
- An end-to-end async pipeline (interpreter coverage, pre-warm, PF-17).
- Native depth bounds on Apple10+ (K-9).
- A lock-free present with one pacing source (PF-8, PF-15, PF-16).
- About 1 µs per subdraw on A18 Pro (PF-11 after H-4).
- `MTL4CounterHeap` GPU timestamps in the overlay (K-12).
- A workaround table and validation CI (H-15, G-18).
- MetalFX (S-10).
- Comment and size hygiene (H-3, H-4, H-10 through H-13).
- PPU region translation (CPU-12) as a parallel CPU track.

**Schedule risks:**
- ST-6, whose root cause is unknown;
- validating the ST-2/ST-7 caps against real content on the A18 Pro (X-9);
- the ST-3 queue-recreation path, which needs fault injection to test.

---

## 18. Ordered PR plan

### 18.1 Metal backend

Each line is one PR with its own test.

| # | PR | Items | Test |
|---|---|---|---|
| 1 | Release compile fix + scrubber compile/identifier gate | R-1, RE-2 | Scrubber compile check in CI |
| 2 | Shared GLSL fix + glslang define matrix | R-2 | T-1 |
| 3 | Loss source enum; feedback never deferred; `open_frame` fail-fast; `end_draw` frame guard | ST-1 | T-2 stuck present fence |
| 4 | Error classification, queue recreation, underlying-code logging | ST-3, K-1, K-14 | T-2 fake hang/ignored/revoked |
| 5 | Interpreter bounds (after-jump guard, `ip+1`, 4096 cap, abort counter, discard after loop; vertex guard) | ST-2, N-10 | GLSL tests: jump past end; an infinite loop terminates |
| 6 | Compiled vertex loop bound + generator bump | ST-7 | Decompiler output test |
| 7 | Offloader branch; atomic `producer_wait`; shutdown releases CPU state + `mm_flush` | ST-4, G-6, H-7 | T-3 |
| 8 | Feedback detach in the destructor; loss flags → lifecycle | G-3, G-9, G-10 | Destroy with in-flight fake feedback |
| 9 | StageAll at unknown successor + Tile; used-stage tracking, carried producers | C-1, C-5, H-8, H-9 | Pass scheduler: empty pass, command-buffer boundary; X-11 |
| 10 | Upload ring chunks + global high-water + per-tag counters; `requestResidency`; allocation-time gate; macOS 27 floor | M-1, ST-5, G-13, G-12, G-15, PF-2 instrumentation | T-5 |
| 11 | Residency erase-on-add | C-11 | Pointer-reuse unit test |
| 12 | Depth generation; mirror once per pass; slot 50 without sampler | C-2, PF-5, C-8 | Write/compare/write/compare |
| 13 | `stream_ring` generation | C-3 | T-6 |
| 14 | Conditional-render predicate | C-4 | ZCULL tests |
| 15 | Readback commit on map; hint deadlines; oldest-buffer pool wait; readback timeout handling | PF-1, C-6, G-11 | N speculative copies → 1 commit |
| 16 | Diagnostics OFF; switches dev-only; watchdog never loses; EXCISE add-only; switch banner | H-1, H-2 | Release preset build in CI |
| 17 | Allocation failure end to end; `ensure` audit; `label_buffer` validation | G-2, G-4 | Fault-injected nil allocations |
| 18 | Idle heap release; live-span metric; dedicated sizing; present-only constants | M-2, M-3, M-4, M-9 | T-5 |
| 19 | Async translation; no 16 ms waits; pre-link internal and interpreter variants; drop uniform-only pipeline-key fields | PF-3, PF-13 | `sync_compiles == 0` after warmup |
| 20 | Fault census + release counters | ST-8, ST-6 instrumentation | Counter output |
| 21 | GPU `convert_pitch`; direct background loads; missing-level clears; 3D count | PF-2, C-14 | Upload bytes per tag before/after |
| 22 | Present: frame-rate range, single pacing, no per-flip snapshot, non-blocking back-pressure, gated sampler invalidation, view-based conversion, demand-driven drawables, `opaque` A/B | PF-8, PF-15, PF-16, C-30, C-22 | Present-thread tests; X-12 |
| 23 | Thread names and QoS for backend threads | PF-9 | `qos_class_self` debug asserts |
| 24 | Correctness tail | C-7, C-9, C-10, C-12, C-13, C-15–C-21, C-23–C-29, C-31, C-33–C-36 | One test per item where device-free |
| 25 | Barrier granularity; batched swaps; GPU index conversion | PF-6, PF-14 | Pass graph tests |
| 26 | Prepare/emit split | PF-17 | `pass_restarts == 0` |
| 27 | Native depth bounds on Apple10+ | K-9 | Feature test |
| 28 | Settings fixes | S-1–S-9 | UI tests / manual |
| 29 | Tests and tooling | T-7–T-19 | — |
| 30 | Hygiene: dead code, comment lint, splits, globals, workaround table, `MTLTuning.h`, `.clang-format`, stale comments | H-3–H-6, H-10–H-17, N-* | Lint in CI |
| 31 | Validation CI | G-18, T-15 | CI job |
| 32 | Revert or upstream shared-core hooks | H-5, N-9 | VK/GL unchanged |
| 33 | MetalFX | S-10 | Visual check |

### 18.2 CPU (fork first, then upstream)

| # | PR | Items |
|---|---|---|
| C1 | SPU LLVM workers `scoped_priority(-1)`; role QoS API | CPU-1 |
| C2 | `scoped_priority` save/restore of the QoS class | CPU-2 |
| C3 | P/E logging and defaults | CPU-5 |
| C4 | SPU `yield` → spin + atomic wait; `busy_wait` `wfe` | CPU-3, CPU-4 |
| C5 | 128-byte reservation stride + JIT sites + SPU cache bump + `cond_handle`/`root_info` alignment | CPU-6 |
| C6 | icache invalidate; nesting W^X guard; `handle_jit_memory_reset` restore | CPU-7 |
| C7 | Sub-page guard | CPU-8 |
| C8 | LSE2 16-byte atomics | CPU-9 |
| C9 | Affinity hint skip on Apple; native fullscreen check | CPU-13, CPU-14 |
| C10 | PGO | CPU-15 |
| C11 | PPU region translation prototype | CPU-12 |
| C12 | Decide the rest of `cpu-native-p1` | CPU-17 |
| C13 | Design-doc SME correction | CPU-18 |

### 18.3 Upstream

U-1 through U-15 (§11), in that order. Send each only after the fork version has run through §15.

---

## 19. Source ledger

Each row maps a source item to its place in this document, with a verdict:
- **V** = verified in code;
- **R** = reported, included as stated;
- **D** = downgraded or merged;
- **X** = rejected (reason given);
- **M** = measured.

### 19.1 Sync/readback/loss commit audit ([audit](70c65858-cdee-4ecf-8ba8-c16ccd8bdd77))

| Source | Here | Verdict |
|---|---|---|
| Status table (S-1 … B-13, P-2, P-3, P-11) | §16.2 | V/R |
| H1 release build compile break | R-1 | V |
| H2 S-6 deferral swallows GPU errors | ST-1 | V |
| H3 use-after-free in late feedback after loss shutdown | G-3 | R |
| H4 predicate wrong four ways | C-4 | R |
| H5 close-encoder backstop narrowed | C-1 | V |
| M1 ring growth/shrink thrash, high-water undercount | M-1 | V |
| M2 readback timeout ignored | C-6 | R (call site V) |
| M3 commit storm | PF-1 | V |
| M4 vertex interpreter unbounded | ST-2 | V (address bound exists; no iteration bound) |
| Low: scheduler dead code, `clear()` collapses deadlines | N-4, H-10 | R |
| Low: lifecycle decorative | G-10 | R |
| Low: dedicated-heap exact-size reuse | M-3 | R |
| Low: B-6 dirty-uid race | C-38 | R |
| Low: interpreter-copy TOCTOU | C-10 | R |
| S-1 gaps: leak branches, deferred unprotect, `producer_wait` | ST-4, H-7 | R |
| B-8 partial (null `read`, view versus root) | C-12 | R |
| B-5 partial (global gate) | G-8 | R |
| 65,536 guard too large; unconditional discard costs early-Z | ST-2 | V |
| "2876 did start" | §3.1, §16.4 | V, with the timestamp caveat |
| Stall hypotheses 1–6 | §3.2 | R |
| Fragile: scrubber, skip-drawable-wait if/else, unprotect, `m_pending_next_pass`, magic numbers, `value == 0` | RE-2, H-2, H-7, H-8, H-6, G-11 | R |
| B-10 fixed in dev only | §16.2 | R |

### 19.2 Shader/draw/pass commit audit ([audit](5e068814-0504-4583-93d4-6887895f859f))

| Source | Here | Verdict |
|---|---|---|
| Status table | §16.2 | V/R |
| H-1 shared GLSL breaks VK/GL | R-2 | V |
| H-2 depth mirror stale | C-2 | V (logic) |
| H-3 `stream_ring` generation never bumped | C-3 | V |
| H-4 guard before jump, `ip + 1` fetch, discard-as-demote | ST-2 | V |
| M-1 MSAA depth bounds texture type | C-7 | R |
| M-2 barrier narrowing + Tile stage | C-1 | V |
| M-3 ring unbounded ("never shrinks") | M-1 | D: it shrinks; the defect is the high-water mark |
| M-4 `stage_window` wrap, `0xFFFFF` widening | C-9 | R |
| M-5 rehash TOCTOU, vertex block leak, drop versus re-analyse | C-10 | R |
| M-6 slot 50 unbound without sampler | C-8 | R |
| L-1 unnormalized overrides `force_nearest` | N-13 | R |
| L-2 silent 65,536 discard | N-10 | R |
| L-3 FNV on all backends | N-9, H-5 | R |
| L-4 store-plan gate `!= DontCare` | N-12 | R |
| L-5 transient + resolve → DontCare | N-12 | R |
| L-6 vertex cache: no PPU-write purge, linear `purge_range` | PF-4 | R |
| L-7 interpreter control variants not prebuilt | PF-3 | R |
| `instance_count` behaviour change | C-38 | R |
| Upload analysis #1: surface write-backs | — | **X**: `write_to_dma_buffers` has no callers; the path is dead (C-32) |
| Upload analysis #2: background loads | PF-2 | V |
| Upload analysis #3: full-chain clears + DXT expansion | PF-2 | R |
| Upload analysis #4: transform constants | — | **X** for the upload ring: they live in `constants_heap`. Kept as a general per-draw cost (PF-11). |
| Fragile list | ST-2, R-2, C-8, C-10, N-12, C-2, C-3, M-1, PF-2, N-9, H-10, N-11 | R |
| `07750557d` nothing functional | §16.1, §20 | R |

### 19.3 KosmicKrisp comparison ([comparison](b033519c-5499-4df4-ab53-108c6d9ac674))

| Source | Here | Verdict |
|---|---|---|
| (a) error codes 4/5 permanent; present-queue residency attach | ST-3, G-14 | R + X-7 |
| (b) no `requestResidency` on the persistent set | G-13 | V |
| (b) budget every 30 frames, no allocation gate | G-13 | R |
| (b) macOS 26 accepted versus UI 27; WA20 | G-12 | V |
| (b) 4 GiB window accounting | M-8 | open |
| (b) mid-frame residency commit not a documented hazard | §20, X-2 | R + M |
| (c) transient buffers above the cap churn residency | G-15 | R |
| (c) "ring 1–64 MB" | K-4 | **X**: the ring is uncapped; 64 MB is the per-allocation cap |
| (d1) barrier drop for stages without work | C-5 | R (KK-documented) |
| (d2) commit-boundary consumer | C-1 | V |
| (d3) wrong KK citation at `:3965` | H-9 | V |
| (e) WA11 minor version; flexible pipelines | G-7, K-10 | R |
| (f) bindless not needed; root table if growth | K-11 | R |
| (g) no GPU timestamps; KK reuse rule | K-12 | R |
| (h) `opaque = YES` versus KK workaround | C-30 | V |
| (i) workaround table | H-15 | R |
| (i) "no Metal unit tests in repo" | — | **X**: 13 `test_rsx_metal4_*` files exist |
| Pitfalls WA1–WA20 | §14 table, C-24, C-25, C-31, ST-2, ST-7, G-12 | R |
| Code-comment pitfalls (resolve barriers, empty calls, timestamps, DXVK extents, opaque) | §14, K-8, C-30 | R |
| `setDepthTestMinBound` on Apple10+ | K-9, PF-5 | R; the A18 Pro is Apple9 |
| Unused APIs | §14 | R |
| VK reference points | §14 VK table | R |

### 19.4 Metal 4 API experiments ([experiments](98d32d2e-06b8-41e9-811f-b32ea66202a5))

| Source | Here | Verdict |
|---|---|---|
| e1 silent 4 s/5 s wait give-up; no 0.5 s timeout | X-1, C-26, §3.1 | M |
| e2 commit cost; missing commit drops writes; in-flight removal harmless; `containsAllocation` before commit | X-2, ST-5, M-1, C-11, §20 | M |
| e3 store-action asserts incl. same value; Unknown never set loses data | X-3, N-12, G-18 | M |
| e4 memoryless rules | X-4, §20 | M; tree compliant (V) |
| e5 `waitUntilSignaledValue` latency and timeout accuracy | X-5, G-1, §20 | M |
| e6 OOB reads 0; near writes persist; far dropped; encoders don't retain PSOs | X-6, C-27, C-28, ST-2 | M |
| e7 fragment 50–70 ms kill; per-draw limit; compute never killed; ignored queue after 2–3 hangs; fresh queue works | X-7, ST-2, ST-3, ST-7, G-16, G-17 | M |
| e8 QoS versus RR exclusive; clamp to 63; EINVAL/EPERM orders | X-8, PF-9, CPU-1, CPU-2, U-2, §20 | M |

### 19.5 Whole-backend review A: resources, memory, textures, surfaces ([review A](9d1ddb85-c73c-4854-be26-1a1015998db1))

| Source | Here | Verdict |
|---|---|---|
| H1 commit-boundary barrier | C-1 | V |
| H2 unchecked texture allocation | G-2 | R |
| H3 heaps never shrink, pressure metric, fatal escalation | M-2 | R |
| H4 dedicated heap size rounding | M-3 | R |
| H5 residency pointer reuse | C-11 | R (ordering V) |
| H6 MSAA write-back stale resolve | C-32 | D: dead path (V) |
| H7 ring unbounded | M-1 | V |
| H8 16 KB page hash protection | PF-10 | R |
| H9 sampler cache unbounded | C-29 | R |
| H10 in-place blit barrier | — | D: covered by the close-encoder backstop when the next encoder is a render pass. Residency churn stays in G-15/PF-12. |
| M1 external releases | G-8 | R |
| M2 present duplicate constants + arena | M-4 | R |
| M3 `label_buffer` without `check_addr` | G-4 | R |
| M4 25 release `ensure`s | G-4 | R |
| M5 `load_background` failure marks ready | C-15 | R |
| M6 `swap_bytes` ignored | C-16 | R |
| M7 MSAA count fold | C-13 | R |
| M8 3D upload count | C-14 | R |
| M9 scaled copy silent; typeless clears | C-17 | R |
| M10 CPU paths on the RSX thread | PF-7 | R |
| M11 per-subresource barriers | PF-6 | R |
| M12 temporaries count cap | M-5 | R |
| M13 per-section readback buffers | M-6 | R |
| M14 persistent depth mirrors | M-7, PF-5 | R |
| M15 lazy blit pipelines | PF-3 | R |
| M16 depth transfers on the CPU | PF-7 | R |
| M17 first-fit linear | PF-12 | R |
| M18 import eviction | PF-12 | R |
| M19 4 GiB mirror protection | G-21 | R |
| L1 dead code, `merge_bo_list` bug, dead branches, identity helpers | H-10, C-32 | V/R |
| L2 BGRA8 fallback | G-22 | R |
| L3 naming, z24s8 comment/truncation | N-1, N-2 | R |
| L4 border heuristic, `mirror_once`, header mismatch | N-3 | R |
| L5 MSAA view arrays, single format view, global atomics | N-5, C-23 | R |
| L6 `convert_pitch` discards; `PixelFormatView` disables compression | PF-2, N-6 | V / R |
| L7 slot map unsettled, `/tmp` reference | H-14 | R |
| L8 `new_texture` mutates the descriptor | N-7 | R |
| L9 global mapping mutex | N-8, H-12 | R |
| Hygiene counts, long functions, large files, duplication, inconsistent errors | H-3, H-4, H-13, N-17, H-11 | R |
| Memory table and cuts | M-9 | R (estimate) |
| Scorecard, top 10 | §17, §18 | merged |

### 19.6 Whole-backend review B: control side ([review B](f7d65d4c-d6c1-482f-b345-649038036b95))

| Source | Here | Verdict |
|---|---|---|
| H1 loss deferral, `m_frame_open`, `end_draw` | ST-1 | V |
| H2 10 s timeout = loss everywhere | G-1 | R (callers V) |
| H3 offloader, wrong recorder, unsynchronised `m_frame_resources` | ST-4 | V (absence) / R |
| H4 `producer_wait` no timeout, volatile race, shutdown branches | ST-4 | R |
| H5 RSX self-fault TODO | ST-6 | V |
| H6 shader translation on the RSX thread, refusal list | PF-3 | R |
| H7 archive generation-0 flush race | G-7 | R |
| H8 diagnostics default ON, `getenv` switches, watchdog loss, hot-path cost | H-1 | V |
| H9 renderer leak on loss, `g_abandoned_worker` | G-5 | R |
| H10 16-buffer pool drain | PF-1 | V |
| M1 feedback handler reads RSX state; ABA; non-atomic | C-21 | R |
| M2 torn present fence pair | C-20 | R |
| M3 shutdown leak/hang | G-6 | R (link-worker join bounded at HEAD) |
| M4 present thread `overlay_manager` | C-22 | R |
| M5 ZCULL partial result | C-19 | R |
| M6 global retired-view ring | C-23 | R |
| M7 timeline callback API unused; `clear()` drops callbacks | N-4 | R |
| M8 queue-scope StageAll | PF-6 | R |
| M9 full-frame snapshot per flip | PF-8 | R |
| M10 depth-bounds per-draw pass split | PF-5 | R |
| M11 QoS for other threads | PF-9 | R |
| M12 display link 120 Hz, double pacing | PF-8 | R |
| M13 500 ms back-pressure; sampler invalidation per flip; vsync mutex | PF-8 | R; sampler part **corrected**: required by F-1, so gate it rather than remove it |
| M14 per-draw CPU cost | PF-11 | R; **corrected**: 2 ring allocations per subdraw, not 6–7 |
| M15 magic numbers | H-6 | R |
| M16 game-specific and RSX-core hooks (8.9k lines) | H-5 | R |
| M17 archive naming/validation | G-7 | R |
| M18 three loss flags | G-9 | R |
| L1 `m_deferred` capacity | G-20 | R |
| L2 runtime `setenv` | G-19 | R |
| L3 label linear scan and wrap drain | PF-12 | R |
| L4 archive flush LIFO | N-14 | R |
| L5 link pool never shrinks | N-15 | R |
| L6 2 ms slice undocumented | N-16 | R |
| L7 hot-path statics, never-freed diagnostic cache | H-12 | R |
| Metrics (48,580 lines, 1123 functions, markers, tokens, globals, tests) | H-3, H-4, H-12, §17 | R |
| Scorecard and distance | §17 | merged |

### 19.7 My own pass

| Finding | Here |
|---|---|
| `b3b1853f4` semantics: the wait covers prior work only; a commit per publish | §4.1, PF-1 |
| Upload ring consumers; vertex data not in it | §4.2, PF-2, §16.4 |
| `convert_pitch` discards and reloads from guest memory | PF-2 |
| The capture logs aren't on this machine (the Neo has them) | §15.3 |
| P-1 excised; P-5 QoS only | §16.2 |
| metal-cpp has `NS::UnderlyingErrorKey`, `MTL4::CommandQueueError*`, `ResidencySet::requestResidency` | ST-3, G-13 |
| Upstream state at `ee50b804a`: no CPU candidate landed; `jit_write_guard` and `965f4f589` already upstream | §7.1, §11 |
| `present_frame` is 795 lines (brace count) | H-4 |
| `pass_restarts` is a release counter; the waits at `:1905/:1915` are exclusive; the P-1 JIT gate | ST-6, PF-3, §16.2 |

### 19.8 Carry-over audits

| Audit | Scope | Result | Lives in |
|---|---|---|---|
| [Part 2 + Part 3 audit](05301c93-f620-40a9-8cfd-4bf9ef1514aa) | 104 items | 85 fixed, 11 obsolete, 8 pending; 11 reconciliations | §16.6, T-7–T-10, C-33, PF-15, PF-16, H-16, G-7, §15.1 HSR |
| [Original review audit](0d3c3650-0f37-4a60-b01c-4224aedbf180) | All H/M/L, R1–R9, §8–§13 | 22 pending not previously covered; compiled-vertex `while(true)`; two wrong original fixes; tracker errors | ST-7, PF-13, PF-17, S-1–S-3, S-9, S-10, T-11, T-12, T-14, T-16–T-18, G-23, C-34, C-36, C-37, PF-19, U-6, U-7, §15.4, §16.7, §16.9 |
| [FINAL + CPU-native audit](4b7b7b82-ffd8-4cff-8bea-390291aec0a0) | 159 items | `cpu-native-p1` not merged; 45 CPU items pending; FINAL tests and settings open; F-1 conflict | §7 (CPU-1–CPU-19), C-18, C-35, PF-14, PF-18, T-13, S-4–S-8, PF-11 stats, §16.5, §16.8 |
| [REVIEW-VI rest audit](6f40f24f-6379-45c1-b5e7-c32c3717c5d1) | All non-S/B/P REVIEW-VI items | 9 pending not previously covered; ~8 factual errors in the first VII draft; scrubber selftest/check clean | R-3, RE-1–RE-9, ST-8, PF-18, T-19, §10.2, §16.2–§16.4, H-17 |

### 19.9 Claims rejected or corrected

**Subagent claims rejected after reading the code:**
- "No Metal unit tests": there are 13 files.
- "Upload ring capped at 64 MB": that's the per-allocation cap.
- "Surface write-backs feed the upload ring": the path is dead.
- "Transform constants are in the upload ring": they're in `constants_heap`.
- "The ring never shrinks": it shrinks; the high-water mark is the bug.
- "The in-place blit races": covered by the backstop.

**Corrections to the first draft of this review** (all fixed above):
- PF-4 said `Disable Vertex Cache` is ignored. It is honoured.
- PF-11 said 6–7 ring allocations per subdraw. There are 2.
- PF-8 said to drop per-flip sampler invalidation. It must be gated instead (F-1).
- K-9/PF-5 implied native depth bounds helps the Neo. The A18 Pro is Apple9.
- REVIEW-VI status rows: S-5 is mostly fixed, not unchanged. S-6 is part fixed, part regressed. B-9 waits once, not twice. P-1 has no remaining dev JIT cost. P-12 has five sub-items, all fixed or replaced.
- "No release counters": `pass_restarts` and the release stats line exist.
- "2876 never started — contradicted" overstated the contradiction (§16.4).

---

## 20. Checked and found sound

- **Store-action compilation at close** (`describe_pass`, `apply_store_plan`). Every render encoder ends in `close_encoder`, and every descriptor site uses Unknown (X-3 compliant).
- **Memoryless transients.** DontCare load/store, never in the residency set (X-4 compliant).
- **Residency flush before every commit** (meets the X-2 requirement). Mid-frame residency commits are not a documented hazard.
- **Bounded sliced waits** in `MTLTimeline.h` (X-5 supports the design).
- **Thread QoS** in `Utilities/Thread.cpp` (X-8 confirms).
- **128-bit interpreter block key.** Field-wise compare; a collision costs only time.
- **Argument tables.** `static_assert`ed slot map, zeroed binder, resets on frame begin and table-generation change. Metal 4 captures table contents per draw, which is what makes the single overlay table pair safe.
- **The B-1, B-3, B-7 and B-11 fixes.**
- **The visibility-mode cache** keyed on encoder generation.
- **Header `instruction_count`** written once in shared code (`RSXDrawCommands.cpp:647`) and read by VK/GL/Metal.
- **`07750557d`** (nothing functional).
- **The pass-graph decision logic** and **`~handle` deferred release** (re-checked from REVIEW-VI).
- **`pipeline_jobs::shutdown`'s 10 s deadline** with abandonment.
- **The depth bias passthrough** matches VK's non-NVIDIA path.
- **The scrubber's `selftest` and `check`** pass (necessary, not sufficient: R-1).

---

## 21. References

**Apple**
- [Metal 4 overview](https://developer.apple.com/metal/)
- [MTL4CommandQueue](https://developer.apple.com/documentation/metal/mtl4commandqueue)
- [MTL4CommandQueueError](https://developer.apple.com/documentation/metal/mtl4commandqueueerror)
- [MTL4CommitOptions / feedback](https://developer.apple.com/documentation/metal/mtl4commitoptions)
- [Residency sets](https://developer.apple.com/documentation/metal/mtlresidencyset)
- [`requestResidency`](https://developer.apple.com/documentation/metal/mtlresidencyset/requestresidency())
- [Simplifying GPU resource management with residency sets](https://developer.apple.com/documentation/metal/simplifying-gpu-resource-management-with-residency-sets)
- [Memoryless storage](https://developer.apple.com/documentation/metal/mtlstoragemode/memoryless)
- [Deferred store actions (`StoreActionUnknown`)](https://developer.apple.com/documentation/metal/mtlstoreaction/unknown)
- [`waitUntilSignaledValue:timeoutMS:`](https://developer.apple.com/documentation/metal/mtlsharedevent/waituntilsignaledvalue(_:timeoutms:))
- [`CAMetalDisplayLink`](https://developer.apple.com/documentation/quartzcore/cametaldisplaylink) and [`preferredFrameRateRange`](https://developer.apple.com/documentation/quartzcore/cametaldisplaylink/preferredframeraterange)
- [MTL4RenderCommandEncoder (`setDepthTestMinBound:maxBound:`)](https://developer.apple.com/documentation/metal/mtl4rendercommandencoder)
- [MetalFX](https://developer.apple.com/documentation/metalfx)
- [Tuning your code's performance for Apple silicon (QoS)](https://developer.apple.com/documentation/apple-silicon/tuning-your-code-s-performance-for-apple-silicon)
- [Game Mode](https://developer.apple.com/documentation/metal/managing-your-game-window-for-metal-in-macos)
- Vendored headers: `3rdparty/metal-cpp/Metal/MTL4CommandQueue.hpp` (error enum), `Metal/MTLResidencySet.hpp`, `Foundation/NSError.hpp`.

**Mesa KosmicKrisp**
- [Mesa `src/kosmickrisp`](https://gitlab.freedesktop.org/mesa/mesa/-/tree/main/src/kosmickrisp); local clone `/tmp/mesa-kk`
- [`docs/drivers/kosmickrisp.rst`](https://gitlab.freedesktop.org/mesa/mesa/-/blob/main/docs/drivers/kosmickrisp.rst), [`workarounds.rst`](https://gitlab.freedesktop.org/mesa/mesa/-/blob/main/docs/drivers/kosmickrisp/workarounds.rst)
- `src/vulkan/wsi/wsi_common_metal.c`, `wsi_common_metal_layer.m`

**RPCS3**
- VK backend: `rpcs3/Emu/RSX/VK/VKGSRender.cpp` (offloader `:1093–1113`, `:1198`; flush `:1741–1784`), `VKPresent.cpp:259–263`, `VKTextureCache.cpp:1460–1476,1599–1600`, `vkutils/sync.cpp:563–588`, `VKDraw.cpp:222–236,369`.
- Shared interpreter: `rpcs3/Emu/RSX/Program/GLSLInterpreter/FragmentInterpreter.glsl`, `VertexInterpreter.glsl`; decompiler `Program/VertexProgramDecompiler.cpp`.
- Upstream master `ee50b804a` (2026-12-05).
- [#19925](https://github.com/RPCS3/rpcs3/issues/19925): Demon's Souls interpreter-mode stalls with cold caches.
- [#19609](https://github.com/RPCS3/rpcs3/issues/19609): arm64 SPU spin hang (fixed in `965f4f589`, also upstream).
- [#19881](https://github.com/RPCS3/rpcs3/issues/19881): 16 KB host pages and mmapper notifications.
- [#19791](https://github.com/RPCS3/rpcs3/issues/19791): shader-side clip.

**Superseded documents** (kept for history; everything pending is restated here)
- `docs/research/review/METAL4-BACKEND-REVIEW.md`, `-PART2.md`, `-PART3.md`, `-FINAL.md`, `-VI.md`
- `CPU-NATIVE-REVIEW.md`
- `docs/research/apple-silicon/01-native-cpu-redesign.md` (SME correction pending, CPU-18)
- `docs/research/metal4/design/METAL4-REVIEW-IMPLEMENTATION.md` (two wrong claims, H-17)

**Experiment sources**
- `/tmp/mtl4exp/e1_eventwait.mm` … `e8_qos.cpp`, `common.h`, `render_common.h`, `build.sh` (commit them: T-19)
