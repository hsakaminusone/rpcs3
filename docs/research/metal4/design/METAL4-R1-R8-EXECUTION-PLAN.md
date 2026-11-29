# R1–R8 execution plan (2026-11-28)

This is the working plan for the review's long-term redesigns.  It records what
has landed, what each remaining item actually needs in this tree, and the order
that keeps every step verifiable between builds.  The authoritative behaviour
notes stay in `METAL4-REVIEW-IMPLEMENTATION.md`; this file is the engineering
plan.

Every step below obeys two rules:

1. **One lifetime model.** A GPU object is freed when the completion timeline
   passes the value of the commit that could still reference it.  Nothing
   reaches for "the slot" when a value is available.
2. **No step needs a build to be reviewable.** Each step is either a pure move,
   a new accessor with no behaviour change, or a switch with the old path kept
   behind a setting until the new one is measured.

---

## R1. Submission v2: one timeline, every commit tracked

**Landed.**

- `command_recorder::commit_slot` already assigns `++m_completion_sequence`, sets
  `slot.completion_value`, and calls `m_queue->signalEvent(m_completion_event,
  completion)` — one monotone value per commit on one queue.
- **New:** `open_commit_value()` (the value the commit being recorded will
  signal) and `signaled_value()` (what the GPU has reached).
- **New:** `resource_manager::set_open_commit_value()` /
  `collect_releases(signaled)` — the retire-on-value queue (R2).
- **New:** the ZCULL gate now accepts the event as proof:
  `signaled_value() >= entry.end_value` (`MTLZCULL.cpp`), with the delivered
  commit count kept as the fallback for a query already in a closed commit.

**Already event-based, verified while writing this plan.** `slot_idle()` compares
`slot.completion_value` against `signaledValue()`, `await_slot()` forwards to
`await_value()`, and `await_value()` is a bounded wait on the event with a pause
spin — no feedback round trip is on the RSX thread's path.

**Remaining.**

1. **The feedback block becomes diagnostic.** `on_feedback` keeps the counters,
   the GPU timing gauges and the device-lost detection; its `m_completed`
   counter only feeds the ZCULL fallback and the diagnostics now.  One
   `m_device_lost` path stays as it is.
2. **Readback waits.** `flush_for_readback` and `await_value` are value based;
   audit that every remaining `await_slot` call site names a value.
3. **Error propagation.** Done for the wait path: `mark_device_lost` sets the
   flag that makes `await_value` report failure at once instead of spinning out
   the timeout on a value the timeline can never reach.  A commit error that
   sets the flag therefore unblocks begin_frame, readback and shutdown.

Risk: a slot that never reports must still be recyclable.  The bound in
`await_slot` already handles it; with the event the bound applies to
`waitUntilSignaledValue`.

---

## R2. Lifetime v2: one queue, one rule

**Landed.**

- `resource_manager::defer_release` stamps `m_open_commit_value` when it is
  published and falls back to the recording slot before the first commit.
- `collect_releases(signaled)` frees every stamped object the timeline has
  passed, untracking its heap span and removing it from the residency set.
- The recorder publishes the open value at a frame begin and after every commit,
  and collects at both points (RSX thread only; the queue and the span map are
  not touched from the feedback thread).
- The guest-import path (R1-window) uses the same queue: a replaced block, an
  evicted block and a cached label page over one are deferred, never released in
  place.

**Remaining.**

1. **Remove the slot fallback** once every object is created inside a frame with
   a published value.  Then `m_deferred`, `quarantine` and `drain_quarantine`
   collapse into the one queue.  The surfaces' frame-serial reuse test
   (`is_frame_complete`) keeps its own clock, which is a different question: it
   asks when guest memory may be reused, not when an object may be freed.
2. **`mtl::ref<T>`.** A three-line RAII wrapper (`retain` in the constructor,
   `release`/`defer_release` in the destructor) for the objects the `device` and
   the passes own: the FSR pipelines, the overlay pipelines, the resolve
   pipelines and the swap library.  `MTLDevice.cpp` already releases them by
   hand in `shutdown()`; the wrapper makes that list impossible to forget.
3. **Per-slot argument tables for FSR and overlays.** FSR is done: the pass owns
   `std::array<ArgumentTable*, frame_slot_count>` for EASU and RCAS and indexes
   by `recorder.slot()` (`MTLUpscaler.h/.cpp`), so a table rewritten by the next
   frame cannot change what an in-flight commit reads.  The overlay tables
   (`MTLOverlays.cpp`) still need the same treatment; `overlay_pass::encode` has
   no slot argument yet and its callers must pass one.
4. **CPU-write check.** `cpu_write_check(obj)` in a debug build: a
   `replaceRegion`/`contents()` write on an object whose stamp the timeline has
   already passed is a use-after-submit and should assert with the object's
   stamp.

---

## R3. Barriers and encoder structure

**Landed.** Encoder-end producer narrowing (`m_encoder_writes`), the conservative
switch (now defaulting to on), the label commit at a pass boundary, the 150 µs
deadline, and the per-pass debug group.

**Remaining.**

1. **`copy_write_set`.** The compute encoder records `Blit | Dispatch` today.  A
   copy that only reads a buffer and writes a texture does not need the dispatch
   stage.  Track the stages per encoded command in a small bitset
   (`m_encoder_writes |= command_stages`) — the sites are the `copyFrom*`,
   `fillBuffer` and `dispatchThreads` wrappers in `MTLCommandRecorder.cpp`.
   Cheap, and only widens what is already there when in doubt.
2. **Prepare/execute split (the F6 remainder).** `emit_geometry` currently
   resolves the draw, fills the vertex/constant rings and encodes into one
   function.  The split:
   - `prepare_draw()`: the visitor's `vertex_input_state`, the ring allocations,
     `write_vertex_data_to_memory`, the constant fill, the pipeline-dependency
     decode.  Runs with no encoder open, so a guest read flushes a section
     without ending a pass.
   - `encode_draw()`: argument tables, encoder state, the draw calls.
   The restart path stays for the residual reads (a texture uploaded by a
   pipeline dependency), but it should stop firing for vertex/index/constant
   data.  Measured by `mtl::stats::pass_restarts`.
3. **Per-draw-clause debug groups.** Gate on `metal_diagnostics` and use a
   fixed `MTLSTR` per draw index bucket (no per-draw `NS::String` allocation).
   The capture then names a clause, not just a pass.

---

## R4. Shader compilation

**Landed.** C17/C26/C27/C29/C30/C14: the classifier and retry, the worker pool
sized by `maximumConcurrentCompilationTaskCount`, per-session archives, the
generator-versioned key, and the refcounted library slot.

**Remaining.**

1. **Split the pipeline key** into `shader_key` (code generation) and `spec_key`
   (blend/format/sample state) and cache the unspecialised pipeline per shader
   key.  `pipeline_properties::operator==` is the one place to split
   (`MTLPipeline.cpp`), and the cache `map<key, pipeline>` becomes
   `map<shader_key, unspecialised>` + `map<(shader_key, spec_key), state*>`.
   This needs Apple's flexible pipeline support to pay off; without it the split
   still removes duplicate compiles of the same MSL.
2. **Pool validation.** Done: `pipeline_jobs::set_worker_count` logs the pool
   size against the requested count once per growth, so a run says whether the
   device recommendation existed and whether the pool is the limiter.
   Per-worker compile counts are still absent.
3. **AOT export.** A debug action that writes the archive's `metal-tt` script
   for a session.  The serializer is already attached; this is an export path,
   not a new subsystem.

---

## R5. One format description

**Landed.** T1–T11, and the per-backend tables are covered by the table tests,
including the new byte-level round-trip file.

**Remaining.** A shared `rsx::format_description` (guest channels, host format,
swizzle, transfer size, sRGB view, BC/DXT expansion, swap flag) consumed by
Metal, VK and GL.  This is an upstream-first change: propose it as a refactor of
`TextureUtils` with the three tables as adapters, land it in the shared tree,
then delete the per-backend copies.  Doing it fork-only would drift again.

---

## R6. Present v2: the present thread

**Implemented, with one documented deviation.** `present_frame` no longer
touches a drawable: it commits the scene, builds an `mtl::present_request`
(source, flip stats, client area, diagnostics indices) and pushes it onto a
depth-2 queue.  `present_worker` composes the request on the present side's own
`present_resources` (recorder, heap, output tier) and presents there; the
presenter is reached through one mutex because `update_vsync` runs on the RSX
thread.

The deviation: the flip waits for its *own* composition before retiring the
frame's temporaries, because the overlay manager and the texture cache the
composition reads are RSX-thread state.  Overlapping frames needs those two
double-buffered; the wait is on the composition and never on a drawable, and the
blocking `nextDrawable` is already the presenter's acquire thread.  Keeping the
old path is `Metal Present Thread` in the config file.

**Design.**

1. RSX thread: commit the frame's scene work, then push
   `{present_source_texture, completion_value, output_geometry}` onto a depth-2
   queue and return.  No drawable is touched on this thread.
2. Present thread: wait for `completion_value` with the shared event, acquire a
   drawable, encode the final pass (copy, upscale, overlay) in its own command
   buffer on the same queue, signal the drawable, commit.  It owns its own
   argument tables and an allocator ring.
3. Main thread: owns the layer (already true — size/format/visibility are
   published and read).
4. Queue full: replace the oldest pending frame (full sync) or drop it (adaptive
   /no sync), matching the vsync mode.

**Steps, each shippable.**

1. **Extract the capture/dump subsystem** from `MTLGSRender.cpp`.
   `dump_host_image` is done (`MTLFrameCapture.h/.cpp`).  The rest —
   `diagnostic_capture_active`, `diagnostic_try_arm_capture`,
   `diagnostic_tape_copy/freeze`, the frame-target table and the feedback
   witness — is still file-local, and it is the blocker that made the earlier
   split attempt fail with 21 undeclared identifiers.
2. **Move present into `MTLPresentFrame.cpp`** with no behaviour change:
   `get_present_source`, `present_frame`, `post_present`.  Pure move, one commit.
3. **Introduce `mtl::present_request`** and have `present_frame` take one, still
   called synchronously from the RSX thread.  No threading yet; this step is
   what makes the thread possible.
4. **Add the queue and the thread**, behind `metal_present_thread` (default off),
   with the synchronous path kept for one release.
5. **Measure**: `mtl::stats::gpu_waits`, `wait_microseconds` and the acquire
   stall counters before/after; the RSX thread's present time must go to zero.

**Why it is staged this way.** The present path reads RSX state
(`RSX(m_ctx)->overlay_manager()`, the avconfig, the output geometry).  Moving it
before the capture subsystem and the request struct exist means moving those
reads too, in the same commit — which is why the earlier attempt could not
compile.

---

## R8. File structure

**Landed.** `MTLFrameResources.h`, `MTLDiagnosticState.h`, and
`MTLFrameCapture.h/.cpp`: `dump_host_image` with its pixel/block-size helpers now
lives in its own translation unit, declared in `MTLFrameCapture.h` and
registered in `rpcs3/Emu/CMakeLists.txt`.  `MTLGSRender.cpp` lost 213 lines and
no longer carries the readback code; the declaration left
`MTLDiagnosticState.h`, which is state only again.

**Landed since (2026-11-29).**

1. `MTLCapture.cpp` — the arming policy (`arm_window`), the pending-dump flag,
   the window's `last_frame`/`armed`/`snapshot_end` and the present-gap watchdog.
   The per-window probe budgets stay in the draw unit; arming clears them
   through `reset_window_budgets()`, defined there, so there is still one copy
   of every counter.
2. `MTLPresentFrame.cpp` — `get_present_source`, the freeze-present arm, the
   flip, the present thread and its drain, the composition and `post_present`.
3. `MTLFlushQueue.h` — the deferred flush queue's definition, shared by the draw
   path (posts) and the sync path (drains).
4. `MTLSync.cpp` — labels, semaphores, `sync_label`, `release_GCM_label`, local
   tasks, `write_barrier`, access violations.
5. `MTLDrawPrepare.cpp` — `end_draw` and the 39 helpers only it uses (the
   pipeline-state hashes, the draw census, the patch/pixel probes, the per-draw
   state dump, the only-draw and skip-fragment probes) plus the frame-lifecycle
   entry points `diagnostic_frame_opened`, `diagnostic_reset_frame_state`,
   `diagnostic_census_report` and `mtl::capture::reset_window_budgets`.
   `MTLDrawEmit.cpp` — `emit_geometry` and the 24 helpers only it uses (the
   draw command visitor and the strip/list writers, `vertex_input_state`, the
   literal-provenance and frozen-constant instruments, the world-draw counters).
   The halves share no helper; the three window counters both touch are inline
   in `MTLWindowDiagnostics.h`.
6. `MTLWindowDiagnostics.h` — the sampled-image ledger, its dump budget, the
   feedback witness accessors and `sampled_guest_range`, inline because the
   draw path fills them and the frame lifecycle resets them.

`MTLGSRender.cpp`: 9524 -> 2029 lines.

**R8 is closed by the file split.**  The reordering that makes
`MTLDrawPrepare.cpp` the prepare *phase* — moving the vertex/constant staging
out of the emit half — is R3 step 2.  It is not a move: `emit_geometry`
resolves `vertex_state` through `execute_pipeline_dependencies`, which updates
CPU state and encodes GPU work in subdraw order, so hoisting the staging needs
that call split first.  Every guest range is already pre-invalidated in
`end_draw` (F6), so today's reads cannot fault; the gain is overlap, and
`pass_restarts` is the measure in a run.

---

## Verification per step

| Step | What proves it |
|---|---|
| R1 idleness from the event | `mtl::stats::gpu_waits` / `wait_microseconds` drop; no slot timeout in a long run |
| R2 removal of the slot fallback | no `m_deferred` growth; `currentAllocatedSize` flat over a 10-minute run |
| R2 per-slot tables | one pass per frame still encodes the same argument table ids per slot |
| R3 `copy_write_set` | unchanged output; barriers/frame count from the capture |
| R3 prepare split | `pass_restarts` reaches zero in titles that used to restart |
| R4 key split | program cache lookups vs pipeline builds in the overlay |
| R6 present thread | RSX present time ~0; acquire stalls in the present thread only |
| R8 | byte-identical behaviour between the move's parent and child commits |

Until a machine session runs these, each step is code inspection only and the
plan says so.
