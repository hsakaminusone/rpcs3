# RPCS3 Metal 4 Backend — Final Consolidated Review

| | |
|---|---|
| Version | 1.0 (2026-12-01) |
| Branch / HEAD | `metal4-dev` @ `5d9f9cbbb` ("close the four hardware-blocked findings") |
| Supersedes | `METAL4-BACKEND-REVIEW.md` (Part 1), `-PART2.md`, `-PART3.md` for tracking. Those stay as history. |
| Method | Static review only; nothing was built or run. Every Part 1, 2 and 3 item was re-checked against the code at HEAD. Five areas were audited fresh, and the final commit (`5d9f9cbbb`) was read hunk by hunk. |

Every finding carries a validation tag:
- **V** — verified line by line in the code, or against Apple / MoltenVK documentation.
- **R** — reviewer-verified with `file:line` evidence and a consistent spot-check, but not every line was re-read.
- **U** — needs a runtime or validation-layer check.

---

## 1. Summary

1. **The Part 3 regression window is closed.** All six regression-window Highs (R3-1 to R3-6) and the three older Highs (R3-10 to R3-12) are fixed correctly:
   - **R3-1** (the F6 index scan) was replaced by an exact per-subdraw span, which is better than the proposed fix.
   - **R3-2 / R3-3 / R3-14 / R3-15 / R3-16:** prepare owns all per-subdraw state, and emit reads only `prepared_subdraw`.
   - **R3-4:** the encoder is reopened through the recorder.
   - **R3-5:** `_METAL_INTERPRETER` is in the fragment builder.
   - **R3-6:** the group-4 route is restored.
   - **R3-10:** `LOGIC_OP` moved to `0x100`, with `static_assert`s.
   - **R3-11:** the scratch flag is added.
   - **R3-12:** the convert barrier is added.
2. **Part 2 is mostly closed.** Of 52 items:
   - 39 are done correctly;
   - 3 are done but buggy (N6, N12, and N40, which is now High F-6);
   - 9 are partial;
   - 1 is deviated (N47).

   The last commit landed the four items that were waiting on device probes. The compiler-pool item (N22) is closed. The main-thread AppKit item (N42) is done, with a deadlock risk. The packed 16-bit MSAA resolve (N16) is half done. The separate present queue (N40) has a lifetime bug.
3. **Part 1:** almost every item is done. Still open:
   - **C27:** pipeline retry can still latch permanently.
   - **L7:** heap retirement only runs when the GPU is fully idle.
   - **C10:** depth bounds tests the wrong depth.
   - **C28:** compile jobs hold raw program pointers.
   - **T1:** the packed 16-bit format convention is refuted (see 4).
4. **Six Highs. Three are use-after-free bugs:**
   - **F-1:** cached sampler descriptors are never invalidated after the frame-end trim, the unmap purge or the memory-pressure eviction. This is a host use-after-free that Vulkan avoids.
   - **F-2:** texture views are freed immediately when a surface changes format or is cloned. Also a host use-after-free that Vulkan avoids.
   - **F-3 (T1):** the backend assumes Metal names packed 16-bit formats from the most significant bit. Apple's documentation and MoltenVK say the opposite.
   - **F-4 (N12):** the readback (still for z24s8, the common depth format) and the load paths can copy outside the texture.
   - **F-5 (process):** the release scrub gate fails: 30 residuals, 3 needs-review, 2 orphans. A release cut would also delete four test files, including the 114-test state suite.
   - **F-6 (N40):** with Present Thread on, the RSX queue can free or overwrite surfaces and flip temporaries while the new present queue is still reading them. This is a GPU use-after-free.
5. **Performance.** Per draw, the backend:
   - re-uploads about 1.2 KB of constants;
   - re-applies about 11 encoder states and 2 argument tables;
   - copies the 8 KB transform-constant file per subdraw in multi-range clauses.

   Barriers default to all-stages. Vulkan avoids all of these, and the fixes are about a day each (§5).
6. **Maintainability.**
   - **Size:** 42,483 lines (Vulkan: 34,073).
   - **Diagnostics:** about 25% of the code. The scrubber removes them for release, but dev builds, which is where testing happens, run diagnostics that change GPU state (M-17).
   - **Function size:** `end_draw` is 1,574 lines and `emit_geometry` 1,971 (Vulkan: 111 and 267).
   - **Comments:** about 670 cite review or design IDs and 334 cite another file's line. Both rot on every rebase.

   A target layout of about 24k lines is in §7.
7. **Path to state of the art:**
   - **Correctness and lifetime first** (phase 1).
   - **Release hygiene** (phase 2).
   - **Then the per-draw quick wins** (phase 3).
   - **Then simplification:** fold prepare/emit, one timeline (phase 4).
   - **Then the redesigns:**
     - interpreter-first with flexible pipelines;
     - bindless textures;
     - GPU index conversion;
     - a pass graph with memoryless MSAA;
     - zero-copy vertex streams;
     - a finished present queue with display-link pacing (phase 5).

---

## 2. Status of the earlier reviews at HEAD

### 2.1 Closed (verified done correctly)

| Doc | Closed items |
|---|---|
| Part 1 | F7, S1, A1/R1, C25, L1, L2, L3 (document the caveat), ZCULL, A2, R2, C4, T5, C17/C26, C30, C14 (deviated, acceptable), L6, C1/C22/C23, C5, U1, T2, T3, T4, T6, T7, T9/T10/T11/C11, C8/C2/C19, D1, C20, D3, C9, L5, P1/R6, L4, C13, C31, C12, C7, F3, F4, F6 (step 1), H1, H2, H5.8, §10, R7, D2 (closed by R3-13) |
| Part 2 | N1, N3, N4, N5 (caveat L-12), N7, N8, N9, N10, N11, N13, N14, N15, N17, N19/N21, N20, N22 (device probe; U, accepted), N23, N24, N25, N26, N27, N28, N29, N30, N31, N32, N33, N34, N35, N36, N37, N38, N41 (minor gap L-14), N42 (caveats in M-11), N43, N44, N45, N46 (note L-13), N49, N51 |
| Part 3 | R3-1 (deviated, better), R3-2, R3-3, R3-4, R3-5, R3-6, R3-9, R3-10, R3-11, R3-12, R3-13, R3-14, R3-15, R3-17, R3-19, R3-20, R3-21, R3-22, R3-23, R3-24, R3-26, R3-27, R3-28, R3-30, R3-31, R3-33, R3-34, R3-35, R3-36, R3-37, R3-38 (try/catch impossible under `-fno-exceptions`; the wait remains, L-20) |

**Notes on the last commit's closures:**
- **N22:** the commit records a device probe showing `MTL4::Compiler` is safe at the device-maximum pool size. The pool comment (`MTLProgramPipeline.h:382-387`) now matches the code.
- **N42:**
  - `attach_metal_layer` and `detach_metal_layer` now run their AppKit and CoreAnimation work on the main thread.
  - `set_metal_layer_drawable` already did (`MTLMetalLayer.mm:258-290`).
  - The synchronous attach is a deadlock risk, and the published width and height can still be read as a torn pair (M-11).

### 2.2 Still open, carried into §3 and §4

| Source | Item | Status | Final ID |
|---|---|---|---|
| Part 1 | T1 packed 16-bit order | premise refuted | **F-3** |
| Part 1 | C27 retry latch | done but buggy | **M-6** |
| Part 1 | L7 heap retirement | partial | **M-7** |
| Part 1 | C10 depth bounds (also R3-32) | deviated, not acceptable | **M-12** |
| Part 1 | C28 raw program pointers | partial | **M-19** |
| Part 1 | T8, C6, C18, O1, D4, D5, H3, H4, H5.9, F2, C29 gen 0 | partial or not done | L-1 … L-10, M-14 |
| Part 2 | N12 scaled readback | done but buggy: depth-only formats now scaled; z24s8 and the load path still copy out of bounds | **F-4** |
| Part 2 | N40 present queue | done but buggy: no present→RSX ordering; default config unchanged | **F-6**, M-10 |
| Part 2 | N6 | done but buggy | **M-5** |
| Part 2 | N2 | partial | **M-4** |
| Part 2 | N16 packed MSAA resolve | partial: surface resolve fixed, present average not | **M-8** |
| Part 2 | N42 | done, with caveats | **M-11** |
| Part 2 | N47 | deviated | **M-13** |
| Part 2 | N48, N39, N50, N52, N18 | partial | M-14, L-11, M-15, L-15, L-16 |
| Part 3 | R3-7 | partial | M-16 |
| Part 3 | R3-25 | done but buggy | M-15 |
| Part 3 | R3-8, R3-18, R3-29, R3-32, R3-39 and the new follow-ups | caveats | L-17 … L-25, M-18 |

The design handoff (`METAL4-HANDOFF-2026-11-30.md`) counts 48 of 52 Part 2 items closed. This review counts 39, because N2, N6, N12, N16 and N40 are not fully correct at HEAD (L-33).

---

## 3. High-severity findings

### F-1 · High · V — cached texture bindings are never invalidated after a trim, purge or eviction (use-after-free)

**Evidence**
- A unit re-resolves only when `dirty || test_if_descriptor_expired(...)` (`MTLGSRender.cpp:1318`, and `:1629` for vertex units). `is_expired` only detects surface-backed descriptors, so a plain uploaded texture keeps its cached `image_handle`.
- `invalidate_samplers()` (`MTLGSRender.cpp:2097`) is never called after any of these:
  - `resources.textures.on_frame_end()` (`MTLPresentFrame.cpp:1229`), which runs `trim_sections()` and may call `purge_unreleased_sections()` (`MTLTextureCache.h:949-962`);
  - the unmap branch of `on_invalidate_memory_range` (`MTLGSRender.cpp:2078-2080`), which also ignores the result's `invalidate_samplers`;
  - `textures.evict_unused({})` under fatal memory pressure (`MTLPresentFrame.cpp:645`).
- Vulkan sets `m_samplers_dirty` in all of these places (`VKPresent.cpp:204`; `VKGSRender.cpp:1054-1057, 1157, 1279`).

**Risk.** A texture unit whose registers don't change binds a destroyed section image: `resolve_texture_bind` → `image->resource_id()`. That is a CPU use-after-free and GPU sampling of freed memory. It can show up as corruption, black textures or crashes after an unmap, under memory pressure, or after the zombie purge.

**Implementation plan**
1. Add `MTLGSRender::invalidate_samplers()` calls:
   - after `resources.textures.on_frame_end()` in `MTLPresentFrame.cpp` (mirrors `VKPresent.cpp:204`);
   - in `on_invalidate_memory_range`: `if (data.invalidate_samplers || (cause == unmap && data.violation_handled)) invalidate_samplers();`, with the purge kept in the unmap branch;
   - after a successful `evict_unused` and after `cache.handle_memory_pressure` returns true (mirrors `VKGSRender.cpp:1251-1279`).
2. `on_frame_end` runs on the RSX thread inside `present_frame`, even with the present thread on, so a plain store is enough. If that ever moves, make the dirty masks atomic.
3. Make the "no texture is bound at a flip" comment (`MTLPresentFrame.cpp:641-643`) accurate.

**Validation**
- Add a unit test with a fake cache: bind a texture to unit 0, trim, and assert that the next resolve uploads.
- Run once with `MTL_DEBUG_LAYER=1` and ASan on a title that streams textures, such as an open-world game.

---

### F-2 · High · V — texture views are destroyed immediately while descriptors or in-flight GPU work still reference them

**Evidence**
- `texture::set_native_component_layout` calls `m_views.clear()` on a `std::unordered_map<u32, std::unique_ptr<texture>>` (`MTLHandles.h:107-116, 137`).
- It is called from `invalidate_surface_contents` and `clone_surface` (`MTLSurfaceCache.cpp:105-122, 216-221`).
- `texture::get_format_view` also replaces `m_format_view` when a different format is asked for (`MTLHandles.cpp:85-118`). That frees the previous view immediately, and the code never checks `newTextureView` for nil (`:110`).
- A surface-backed descriptor's `image_handle` can be one of these views, and `is_expired` dereferences it.
- Metal 4 command buffers and argument tables don't retain resources.
- Vulkan hands each old view to `vk::get_resource_manager()->dispose()`.

**Risk.** A CPU use-after-free in `test_if_descriptor_expired`. On the GPU, sampling a released view from a command buffer still in flight.

**Implementation plan**
1. In `MTLHandles.h`, replace the immediate destruction with a timeline retire:
   - Add `void texture::retire_views()`, which moves every `unique_ptr<texture>` in `m_views`, plus `m_format_view`, into `m_resources->defer_release_object(...)`.
   - `defer_release_object` is a new overload that takes ownership of a `texture` and releases its `MTL::Texture*` once the open commit value has signalled.
2. Call `retire_views()` from `set_native_component_layout`, and from `get_format_view` before it replaces the view.
3. In `get_format_view`, check that the result is non-null: `if (!view->value()) return this;`. In the caller (`MTLTextureCache.cpp:1366`), test `view && view->value()` before clearing the gamma bit.
4. After step 1, invalidate the samplers of units bound to that surface. Calling `invalidate_samplers()` from the surface cache's invalidate hook is enough.

**Validation**
- ASan on a WCB-heavy title.
- Add a unit test: create a view, change the layout, then check the old view stays alive until `collect_releases(value)`.

---

### F-3 · High · V (premise) / U (net effect) — packed 16-bit formats use the wrong bit-order convention (Part 1 T1)

**Evidence**
- `MTLFormats.cpp:554-580` and `MTLFormats.h:140,172` state "`B5G6R5Unorm` stores `B[15:11] G[10:5] R[4:0]`", and the same for `A1BGR5`, `BGR5A1` and `ABGR4`.
- `get_texture_component_layout` swaps R and B for `R5G6B5`, `R5G5B5A1`, `A1R5G5B5`, `D1R5G5B5` and `A4R4G4B4` (`MTLFormats.cpp:1074-1094`). The `m_permute_r5g6b5` kernel and the typeless shuffles use the same convention.
- **External fact (V):** Metal names packed formats from the least significant bit.
  - Apple's older `MTLPixelFormat` documentation: "`MTLPixelFormatB5G6R5Unorm` data would be stored in memory as `gggbbbbb rrrrrggg`".
  - MoltenVK maps `VK_FORMAT_R5G6B5_UNORM_PACK16` (R in bits 15:11) to `B5G6R5Unorm`. Its maintainer confirms that "Apple pixel formats are always described in a little-endian layout ... both with R in high-end bits" (MoltenVK issues #353 and #1805, `MVKPixelFormats.mm`).
- **Consequence.** Guest `R5G6B5` (R in bits 15:11) is `B5G6R5Unorm` with no permutation. Guest `A1R5G5B5` is `BGR5A1Unorm` (A at bit 15). `A4R4G4B4` needs a field rotation to fit `ABGR4Unorm`, whose fields are R[15:12] G[11:8] B[7:4] A[3:0].

**Risk.**
- Where the CPU permutation and the swizzle both apply (surface load followed by sampling), the two errors cancel.
- Where only one applies, red and blue swap. That covers:
  - GPU-rendered 565/1555/4444 surfaces flushed to guest memory;
  - plain texture uploads (no CPU permutation, R/B swizzle applied);
  - typeless copies between packed and plain formats.
- Which titles are affected depends on the path, so this needs a GPU test.

**Implementation plan**
1. **Test first.** Add a GPU round-trip test (`test_rsx_metal4_packed_formats.cpp`) per packed guest format:
   - a known word uploaded as a texture, sampled, rendered to RGBA8 and read back;
   - the same word loaded into a surface, cleared by a draw to a known colour, and flushed to guest memory;
   - compare both against the Vulkan backend's CPU decode tables.
2. **Flip the convention.**
   - `packed_word_to_host` becomes identity for `r5g6b5`, and for `x1r5g5b5` / `a1r5g5b5` onto `BGR5A1Unorm`. Map the guest R5G5B5A1 layout explicitly, with A at bit 0, onto `A1BGR5Unorm`.
   - `A4R4G4B4` onto `ABGR4Unorm` becomes a rotate-left by 4 bits of the 16-bit word, or the identity format plus a swizzle `{G,B,A,R}`.
   - Set the R/B-swapped swizzles in `get_texture_component_layout` to identity order to match.
   - Regenerate the permute kernel and the `typeless_shuffle` entries (`MTLFormats.cpp:670-700`) from one table, so the CPU, kernel and swizzle can't disagree again.
3. Fix the comments in `MTLFormats.h:140-172` and `MTLFormats.cpp:1082-1088`, which claim the opposite.

**Validation.** The new GPU test, the existing `format_roundtrip` CPU tests updated to the new table, and a 565 title (many PS3 UI and video paths use it).

---

### F-4 · High · V — readback and load copy outside the texture at non-100% scale or with host MSAA off (Part 2 N12)

**What the last commit fixed**
- `thread_local g_section_blitter` is gone. The readback uses `cmd.get_blitter()`, which is set on the RSX recorder (`MTLGSRender.cpp:425`).
- A new `blitter::scale_depth_image` (`MTLBlit.cpp`, a full-screen depth pass with nearest `read()`) resamples `Depth16Unorm` and `Depth32Float` into a guest-sized image (`MTLTextureCache.cpp:698-718`).

**Evidence of what remains**
- **Readback** (`MTLTextureCache.cpp:647-760`):
  - `readback_width = width * surf->samples_x` is set unconditionally for framebuffer sections (`:663`).
  - `Depth32Float_Stencil8` is declined by both the new branch and `scale_depth_image`. That is the host format for both guest z24s8 formats, so it covers nearly every depth readback.
  - The declined case logs "has no scaler" and falls through. `copyFromTexture` then uses `transfer_width/height`, derived from `readback_width`, against a smaller texture. The copy is never clamped.
  - A failed allocation of the scaled temporary falls through the same way.
  - A recorder without a blitter (any recorder other than the RSX one) also falls through.
- **Load** (`MTLSurface.cpp:731-957`, R; untouched by the commit):
  - Depth decodes `target_w*4` bytes per row at host width above 100%, reading beyond `rsx_pitch`.
  - A failed temporary allocation copies the guest extent into a smaller target.

**Risk.** An out-of-bounds `copyFromTexture`: an API violation with undefined behaviour, a possible GPU fault, and garbage written back to guest memory. It happens for z24s8 surfaces with host MSAA off and a guest MSAA surface, at any scale other than 100%, with Write Color Buffers or depth readback on.

**Implementation plan**
1. **Clamp first.** Before any copy: `copy_w = min(transfer_width, target->width())` and `copy_h = min(transfer_height, target->height())`. Zero-fill the rest of the staging rows. This turns every remaining fall-through into a safe partial copy.
2. **z24s8:**
   - Scale depth with the new pass into a guest-sized `Depth32Float_Stencil8` target.
   - Write stencil in a second pass using `[[stencil]]` export: read the source's stencil view (`X32_Stencil8`, which already exists for the mosaic) and set `stencilAttachment` with `StoreActionStore`.
   - Apple GPUs from A13/M1 onward support stencil export, and the backend already uses it in `rsx_unresolve_depth_stencil`.
   - Alternatively, resample depth and stencil into two plain temporaries (`R32Float`, `R8Uint`) with one compute kernel and pack them in the existing z24s8 readback encoder. That needs no stencil export.
3. **Off-RSX recorders:** assert the blitter is present, or defer the flush to the RSX thread, as Vulkan does through `on_local_task`.
4. **Load:** decode depth at guest width into a guest-sized temporary and scale it with `scale_depth_image`, mirroring colour at `MTLSurface.cpp:944-951`. On allocation failure, clear instead of copying.
5. **Filtering:** nearest is correct for depth. Leave the colour path's `interpolate = true` as it is, since Vulkan matches.

**Validation.** A unit test of the clamp maths, and a run with Metal validation, host MSAA off, a guest MSAA z24s8 surface and scale at 50/150%, with Write Color Buffers and depth readback on.

---

### F-5 · High (process) · V — the release scrub fails, and a release cut drops most unit tests

**Evidence** (`python3 .metal4-release-scrub.py check` at HEAD, read-only; unchanged by the last commit)
- It reports `files deleted: 208, needs review: 3, residuals: 30, orphans: 2`.
- **Residuals:** whole diagnostic files missing from `DELETE_FILES`:
  - `MTLCapture.h` (`diagnostic_tape_*`);
  - `MTLDiagnosticState.h` (the `diagnostic_*` globals and the watchdog atomics);
  - `MTLFrameCapture.cpp/.h` (`probe::`, `diagnostic_image_*`);
  - `MTLStats.cpp:73,78` (`probe::dump_directory()`);
  - `MTLPresentFrame.cpp:953-954` (`[[maybe_unused]] diagnostic_*`).
- **Needs review:** `MTLDrawPrepare.cpp:718, 870, 1025`.
  - A `TODO(excise)` marker covers `ring_dropped = true;`, but `ring_dropped` is production state that drives `note_draw_dropped` (`:1587-1596`).
  - The scrubber correctly refuses. If the marker were "fixed" by widening it, the release would lose the C9 drop accounting.
- **Orphans:** `MTLFrameCapture.cpp:39,41`.
- **Tests:** `DELETE_FILES` also removes `test_rsx_metal4_state.cpp` (114 tests), `_mapping` (29), `_interpreter` (6) and `_dials` (85). A release build keeps only the scheduler, format round-trip, FSR, pass-policy, surface-writeback and texture-type tests.

**Risk.** No release can be cut. The production-contract tests in `state` and `mapping` (such as the format, sampler and blend mappings) don't ship with the code they protect.

**Implementation plan**
1. Add `MTLCapture.cpp/.h`, `MTLFrameCapture.cpp/.h`, `MTLDiagnosticState.h` and `MTLWindowDiagnostics.h` to `DELETE_FILES`. Fence their includes and call sites with `TODO(excise)` or `EXCISE`. For `MTLStats.cpp:70-80`, fence the trace-file writer.
2. At `MTLDrawPrepare.cpp:718/870/1025`, move the marker so it covers only the `MTL_PROBE_LATCH(...)` line. Keep `ring_dropped = true;` and `return {};` outside it.
3. In `MTLPresentFrame.cpp:953-954`, fence the two locals together with their only readers.
4. Split `test_rsx_metal4_state.cpp` and `_mapping.cpp`:
   - a production part that ships (format, sampler, blend and key tests);
   - a dev-inventory part that is deleted.

   Only the inventory-backed `dials` file and the dev-only interpreter refusal tests should stay in `DELETE_FILES`.
5. **CI:** on every push to `metal4-dev`, run:
   - `scrub check`;
   - then `apply` in a temporary clone;
   - then `verify --build-cmd "<cmake build + ctest>"`.

   Fail the push status on residuals.

**Validation.** `check` reports `residuals: 0, needs review: 0, orphans: 0`, and `verify` builds and tests the scrubbed tree.

---

### F-6 · High · V — the separate present queue has no present→RSX ordering (GPU use-after-free and write-after-read race; Part 2 N40)

**What the last commit built** (Present Thread on only; it defaults to off, `system_config.h:202`)
- **Queue:** `device::m_present_queue` (`MTLDevice.cpp:288-296`). The presenter, the present recorder and the present arena use it, and the RSX residency set is attached to it (`MTLGSRender.cpp:433-475`).
- **RSX→present ordering:** each `present_request` carries the RSX recorder's completion event and `last_committed_value()` (`MTLPresentFrame.cpp:1086-1105`). The composition begins with `queue->wait(event, value)` (`:1419`; `MTLCommandRecorder.cpp:2210-2218`).
  - This ordering is correct: the flip's conversion and resolves are encoded before the RSX submit whose value is carried.

**Evidence of the bug**
- **Nothing orders the RSX queue behind the present queue.** `wait_for_event` has one caller, the present side. The RSX recorder never waits on the present recorder's event.
- **The flip handshake counts commits, not GPU completion.**
  - `m_present_completed` is incremented right after the composition is committed (`MTLPresentFrame.cpp:1360`).
  - The flip's `m_present_idle` wait (`:1199`) is satisfied at that point, while the present queue may not even have passed its RSX wait yet.
- **Resources the present GPU work reads, but the RSX side owns and recycles:**
  - `m_flip_convert[eye]` and `m_present_resolve[eye]`: rewritten by the next flip on the RSX queue (`MTLPresentFrame.cpp:229, 364`), and released through `resources.resources.defer_release`, which is stamped with the RSX timeline.
  - the source surface: the guest renders the next frame into it, or the surface cache recycles or trims it.
  - texture-cache sections released by `textures.on_frame_end()` (`:1229`) right after the hand-over.
- **Before this commit, queue order made all of this safe.** The present and RSX work shared one queue, so RSX work queued after the composition could not start until the composition finished. The comment that justified it was removed, but no replacement ordering was added.

**Risk** (only with Present Thread on)
- The RSX queue can run commit V+1 while the present queue is still reading the frame from commit V. The present then samples a convert or resolve image, or a surface, that is being overwritten, which shows as tearing or mixed frames.
- Worse, a placement-heap allocation retired on the RSX timeline can be aliased by a new resource while the present queue still reads it. That is a GPU use-after-free, which can fault the GPU or put garbage on screen.
- The per-game configs used for Demon's Souls testing should be checked for `Metal Present Thread: true`.

**Implementation plan**
1. **Give the RSX queue a present→RSX wait.** The present recorder already has a completion event. Before the RSX recorder opens the commit that first writes a present-read resource, it calls:
   - `recorder.wait_for_event(present.completion_event(), last_present_commit)`, where `last_present_commit` is published by the present thread (an atomic) after each submit.
   - The simplest correct point is `begin_frame` of the frame after a flip.
   - The wait stalls only the RSX GPU queue, never the CPU, and costs nothing when the present has already finished.
2. **Make releases honour both timelines.** For objects the present side reads (convert and resolve images, the source's backing allocation and retired sections), stamp the release with a pair (RSX value, present value). Make `collect_releases` require both to have signalled.
   - Implement this as a second "external fence" check in `resource_manager`.
   - Step 1 alone covers reuse. Step 2 is needed because a release can be collected by an RSX commit that doesn't write the resource.
3. **Optionally remove the overlap hazard entirely:** double-buffer `m_flip_convert` and `m_present_resolve` per in-flight present (two sets, indexed by present parity), so the next flip never writes what the previous present reads.
4. **Fix the handshake comment** (`MTLPresentFrame.cpp:1186-1191`): the flip waits for the composition to be committed, not executed.
5. **Make the default config benefit too (M-10):** with the thread off, the drawable wait at `MTLCommandRecorder.cpp:2462` is still on the RSX queue.
   - Option 1: always use the present queue for the final composition, even when the composition is encoded on the RSX thread. Encode it on the present recorder and keep the two waits from steps 1–2.
   - Option 2: delete the thread setting and make the present queue unconditional (A-9).

**Validation**
- A unit test of the dual-timeline release with a fake event pair.
- A run with Metal validation, `MTL_SHADER_VALIDATION=1` and Present Thread on in a title with MSAA (so `m_present_resolve` is used) and a stereo or interlaced output (`m_flip_convert`).
- Xcode's GPU timeline should show the RSX command buffer that writes `m_flip_convert` starting after the previous present's command buffer ends.

---

## 4. Medium and Low findings

Each row has an implementation plan in its "Fix / plan" cell. Medium items have numbered steps.

### 4.1 Medium

| ID | Tag | Finding and evidence | Fix / plan |
|---|---|---|---|
| **M-1** | V | **Invalidated surfaces are never freed.** No `trim`, `free_invalidated` or `run_cleanup_internal` call exists in `MTL/`. `cache.handle_memory_pressure` only adds to `invalidated_resources`. Vulkan trims every flip (`VKPresent.cpp:199`). | 1. Add `surface_cache::trim(command_recorder&, problem_severity)`. It erases `invalidated_resources` entries that have `!has_refs()`, pass `is_reusable_now()` (the frame-slot guard) and have been unused for at least N frames, then calls `run_cleanup_internal`. With the present thread on, also apply F-6's present fence. 2. Call it after `textures.on_frame_end()` in present. 3. Count it in `MTLStats` (`surfaces_freed`). **Validate:** memory stays flat over a 10-minute scene loop. |
| **M-2** | V + Apple docs | **Unnormalized vertex sampler breaks Metal's rules.** `capture_vertex_sampler` keeps `nearest_nearest` (mip filter Nearest), the guest S/T wrap and anisotropy (`MTLSamplerState.cpp:283-297`, `:324-347`). With `normalizedCoordinates = NO`, Apple requires clamp address modes, `notMipmapped`, min equal to mag, and anisotropy 1. Otherwise sampling is undefined. | 1. In `create_sampler_state`, when `state.unnormalized_coords`: Nearest min/mag (or the guest mag for both), `MipFilterNotMipmapped`, S/T/R `ClampToEdge`, `maxAnisotropy = 1`, `lodMin = lodMax = 0`. 2. Apply this in the descriptor builder so fragment samplers are covered too. **Validate:** a unit test of the descriptor fields, plus the Metal validation layer. |
| **M-3** | V | **The temporary-image pool trim ignores refs.** `m_temporary_surfaces.resize(max/2)` (`MTLTextureCache.h:956-959`) runs before `baseclass::on_frame_end()` releases `m_temporary_subresource_cache`, whose views point at the dropped entries. | 1. Move the resize after `baseclass::on_frame_end()`. 2. Erase only entries with `!has_refs()` (`std::erase_if` with the `has_refs()` predicate) until the size is at most `max/2`. |
| **M-4** | V | **Blit-engine destination and DMA-only sections flush little-endian (N2).** `pack_unpack_swap_bytes` is set only on framebuffer sections (`MTLTextureCache.h:201`). Vulkan sets it for `blit_engine_dst` and the DMA-only (nul) section (`VKTextureCache.cpp:1190, 1218`). | 1. Add `cached.set_unpack_swap_bytes(true)` in the `blit_engine_dst` branch (`MTLTextureCache.h:~760`). 2. Add it in `create_nul_section`. **Validate:** a writeback test with a blit-engine destination, compared against a CPU big-endian decode. |
| **M-5** | V | **N6 fallback** (`MTLTextureCache.cpp:1190-1230`). (a) It resamples any colour pair with `scale_image`, which converts the format instead of preserving the bits. (b) A refused depth copy leaves the stale pooled temporary. (c) The log isn't throttled. (d) `dst_z` is passed to `scale_image` but not into `typeless_region` (`:1204`). (e) Depth ↔ RG16 is refused for modes 0 and 1. | 1. Resample only when `get_format_class(src) == get_format_class(dst)`; otherwise refuse. 2. On refusal, clear the destination region (`clear_texture`). 3. Throttle with a per-pair set, like `m_typeless_refusals`. 4. Set `dst_region.z = dst_z`. 5. Add a `shuffle_32_16` route, as Vulkan's `vk::copy_image_typeless` does. 6. Depth-to-depth scaling can now reuse `scale_depth_image`. **Validate:** extend `format_roundtrip` with RG16 ↔ D24S8. |
| **M-6** | V | **C27: pipeline retry still latches.** The first soft failure retries immediately and sets `retry_at`. A second soft failure before `retry_at` falls into `else if (libraries_done)` and is published as failed (`MTLProgramPipeline.cpp:962-994`). | 1. Record `retry_at = now + backoff(attempts)` when the failure is detected. 2. Retry only `if (!hard && attempts < 3 && libraries_done && now >= retry_at)`. 3. Publish only `if (hard \|\| attempts >= 3)`; otherwise stay in `link_failed`. **Validate:** a scheduler test with an injected soft-failure sequence. |
| **M-7** | V | **L7: heap GC only when the ring is idle.** `garbage_collect()` runs only `if (ring_idle())` (`MTLCommandRecorder.cpp:2164-2166`). With 2–3 frames in flight that is rare, so empty dedicated heaps accumulate. Also, `allocate` never reuses an empty heap (R). | 1. When a heap becomes empty, stamp it with `m_open_commit_value` and push it to `m_pending_releases`, so `collect_releases` frees it on the timeline. 2. Compare emptiness against the recorded requested size. 3. Reuse empty heaps of the same size class before creating new ones. **Validate:** a heap-count stat over a level transition. |
| **M-8** | V/U | **N16, half done.** The surface resolve for the four packed formats now runs as a colour render pass (`rsx_resolve_color_render`, `MTLCommandRecorder.cpp:633-654, 944-1007`). Two write paths remain: (a) the present-side MSAA average, `rsx_present_average`, a compute kernel with `texture2d<float, access::write> output` (`MTLCommandRecorder.cpp:579-583`), writes `m_present_resolve`. That texture is created in the source's pixel format with `ShaderWrite` (`MTLPresentFrame.cpp:364-385`), so a packed-format MSAA flip hits the same "non-writeable format" failure. (b) Packed mosaics are still created with `ShaderWrite` (`MTLSurface.cpp:118-127`). That is unneeded now, and it disables lossless compression. | 1. Present average: when `get_packed_word_layout(image->pixelFormat()) != none`, allocate `m_present_resolve` as `RGBA8Unorm` (or `RGBA16Float`). The output pass samples it, so its format needn't match the source. Alternatively, add a render-pass variant like `rsx_resolve_color_render`. 2. In `MTLSurface.cpp`, add `ShaderWrite` only when the mosaic format isn't packed. 3. Run the validation layer on a 565 MSAA scene. |
| **M-10** | V | **N40 in the default config.** With Present Thread off (the default), the presenter and the drawable wait (`MTLCommandRecorder.cpp:2462`) stay on the RSX queue. Every later RSX commit waits for display hand-over. | F-6 step 5 / A-9: one present queue in every configuration. |
| **M-11** | V | **N42 caveats.** (a) `attach_metal_layer` hops to the main thread with `dispatch_sync` from the RSX thread (`MTLMetalLayer.mm:174-256`). The comment claims "no main-thread path waits on the RSX thread at this point". But if the user stops emulation during boot, the main thread joins the RSX thread, and the RSX thread is blocked in `dispatch_sync`, so both deadlock. (b) The main queue is drained only while the main thread runs its run loop. A modal Qt dialog or `BlockingCallFromMainThread` in flight can stall boot. (c) `g_published_layer_state.width` and `.height` are separate atomics (`MTLMetalLayer.mm:85-86, 268-270`), so a reader can see a torn pair. The detach path (`dispatch_async` with retained view and layer) is correct. | 1. Make attach asynchronous. Create the presenter in a "pending" state, `dispatch_async` the attach, publish the layer through an atomic when it completes, and have `presenter::valid()` return false until then, so the first frames run without a present. 2. Or use `Emu.BlockingCallFromMainThread`, which is stop-aware, instead of `dispatch_sync`. 3. Pack width and height into one `std::atomic<u64>`. |
| **M-12** | V | **C10 / R3-32: depth bounds compares fragment z, not the stored depth** (`MTLFragmentProgram.cpp:658-708`). The new comment at `:678-687` describes the extension incorrectly. | 1. When the depth-bounds test is enabled for a pass, mirror depth to an `R32Float` colour attachment and read it with `[[color(n)]]` as a programmable-blend input, which Apple GPUs support on tile memory. Alternatively, copy a depth snapshot before the pass and sample it. 2. Test the stored value against the bounds. 3. Fix the comment. **Validate:** a deferred-lighting title (depth-bounds light volumes). |
| **M-13** | V | **N47: depth-bias scale gated on `z24s8_float`** (`MTLEncoderState.cpp:69`). Both guest z24s8 formats are hosted as `Depth32Float_Stencil8`. Vulkan's note says the float formula already matches, and the mismatch is for the fixed-point guest format. | 1. Gate on `z24s8_uint`. 2. Or derive the unit (`1/(2^24−1)` versus the float ULP) analytically and delete the `Metal Depth Bias Scale` setting (§7.3). **Validate:** a shadow-acne test scene for each guest depth format. |
| **M-14** | R | **N48 / C29: archive generation 0** (the boot compile storm) only reaches disk at clean exit, and flushes synchronously on the RSX thread (`MTLDevice.cpp:659-720`). | 1. Rotate generation 0 after the first idle period (`jobs.idle()` for at least 5 s). 2. Run `flush_generation(retired)` on a worker; it only touches the retired serializer. |
| **M-15** | V | **N50 / R3-25: CRLF not restored.** `git ls-files --eol` shows `i/lf w/lf attr/text eol=crlf` for `FragmentInterpreter.glsl` and `RSXRenderBackend.h`, so the files still differ from upstream on every line. `text eol=crlf` forces LF into the index. | 1. Delete `.gitattributes`. 2. Restore both blobs from upstream (`git show <upstream>:<path>`), reapply the functional hunks with CRLF, and commit with `core.autocrlf=false`. 3. Verify that `git diff upstream -- <file>` shows only the functional hunks. |
| **M-16** | R | **R3-7: shared `texture_cache.cpp` hash strategy** is gated on page size above 4096 (`:69-70`). Vulkan and GL on Apple Silicon, and on 16K/64K ARM Linux, therefore still behave differently from upstream. | Add a `traits::requires_page_aligned_protection` flag (default false) that only the Metal texture-cache traits set, and use it instead of the page-size test. |
| **M-17** | V | **Dev-build diagnostics change behaviour.** With the defaults `MTL_DEBUG_LOGS=1` / `MTL_PERF_ENABLED=1` (`MTLInstrumentation.h:143-151`): every 30th draw calls `get_merged_texture_memory_region`, which runs `surface->memory_barrier()` (`surface_store.h:~1403`) and `fopen`s dumps to `/tmp/mtl4-dump` (`MTLDrawPrepare.cpp:2142-2292`). The first 24 draws close the render encoder (`:3175-3181`). The scrubber removes all of this for release, but the Demon's Souls testing runs on dev builds. | 1. Make every diagnostic side-effect-free: replace `get_merged_texture_memory_region` with a read-only lookup, and gate file dumps on `probe::at_least(5)`. 2. Gate the 24-draw close on `probe::at_least(3)`. 3. Add a CMake option `RPCS3_METAL_DIAGNOSTICS` (dev default ON, with probes off unless `MTL_PROBE` is set). 4. A/B testing then compares like with like. |
| **M-18** | R | **R3-16 cost:** every subdraw in a multi-range clause captures and re-uploads the 8 KB transform file (`MTLDrawPrepare.cpp:1714-1718`; `MTLDrawEmit.cpp:793-811`). | See P-2 / QW3. |
| **M-19** | V | **C28: compile jobs hold raw program pointers** (`work->vertex = &vertex`, `MTLProgramPipeline.cpp:729-730`). This becomes a use-after-free the moment program eviction exists. | Hold `std::shared_ptr` to the programs in `job`, or forbid program eviction while `m_jobs` references them (assert it). |
| **M-20** | U | **First compile of the interpreter's `_METAL_INTERPRETER` blocks on Metal** (border, alpha-kill, discard; R3-5 just enabled them). If the fragment interpreter library fails, Interpreter-only mode is black, and Hybrid skips draws until real pipelines exist. This is a prime Demon's Souls black-screen suspect. | 1. Grep the log for `interpreter library creation failed` / `interpreter fragment GLSL`. 2. Add a CI shader-compile test that builds both interpreter variants through glslang and SPIRV-Cross. |

M-9 (N22) is closed and is listed in §2.1.

### 4.2 Low

| ID | Tag | Finding | Fix / plan |
|---|---|---|---|
| L-1 | R | T8: depth-compare samplers are always nearest, and the gamma decision isn't tied to the bound view (`MTLSamplerState.cpp:255-266`) | Allow linear with compare (PCF); derive `gamma_in_shader` from the bound view |
| L-2 | R | C6: the sampled-attachment check only runs when an encoder is open | Add a debug `ensure` that no bound texture is a current attachment |
| L-3 | R | C18: the interpreter refuses vertex textures | Implement them in the interpreter body (shared with GL/VK) |
| L-4 | R | O1: blit and fill pipelines are built on first use. The new depth-blit pipelines also build lazily (`MTLBlit.cpp`, `depth_pipeline`) | Warm the common formats in `on_init`, as the commit already does for the packed resolve |
| L-5 | R | D4: line width is captured but never applied | Expand wide lines to quads in a geometry-free vertex path, or document the limitation |
| L-6 | R | D5: u32 strip conversion only for `is_single_draw()` | Extend to multi-draw clauses |
| L-7 | V | H3: about 670 doc-ID and 334 `file:line` comment citations; the last commit added more (`N16:`, `N40:`, `N42:`, `N12:`) | §7.4 |
| L-8 | R | H4: no GPU sample or readback tests | Generalise the F-3 test harness |
| L-9 | R | H5.9: dead fields and slot (`line_width`, `point_sprite_*`, `user_clip_control`, `conditional_render_predicate`, the interpreter key/address fields, `current_*`) | Delete (QW7) |
| L-10 | U | F2: the FIFO cache size underflows when `put` is behind the cache (`RSXFIFO.cpp:150,165-169`; shared code) | Signed branch plus clamp; check against upstream first |
| L-11 | R | N39: the flip still waits for its own composition every frame, so the thread overlaps only CPU encode, not GPU work | Superseded by A-9 |
| L-12 | R | N5 caveat: recovery only when `refused_cover && !copied` | Track the covering copy's success; initialise before copying |
| L-13 | U | N46: "fatal" means above 95%; steady state may sit there and re-upload every 30 frames | Require two consecutive fatal readings |
| L-14 | R | N41: the present recorder isn't shut down in the leak paths (`MTLGSRender.cpp:580-630`) | Call `recorder.shutdown()` there |
| L-15 | V | N52: `die()` remains (`MTLCommandRecorder.cpp:2279`; `MTLDevice.cpp:285, 295, 388, 749`; the last commit added `:295` for the present queue). Tautological tests (`test_rsx_metal4_state.cpp:2323,2362`). Docs cite non-existent commits | `mark_device_lost` and return `false`, propagated to `on_init`. A missing present queue should fall back to the RSX queue, not abort. Replace the tests with fixed byte vectors |
| L-16 | V | N18: resolve pipelines are built with `nullptr` task options, so they aren't archived (`MTLCommandRecorder.cpp:927`), now including the four packed-resolve pipelines | Pass `m_task_options`; delete stale comments and `note_write` |
| L-17 | R | R3-8: the emulation-bit tracker is per renderer, but the hint is per context | Store it in context resources, or reset it in `on_bind_context` |
| L-18 | R | R3-10: the pipeline list isn't versioned (`MTL_PIPELINE_LIST_VERSION = 1`) | Bump to 2 |
| L-19 | R | R3-10: no `static_assert` checks the custom bits against the guest mask `0xCE` | Add `static_assert((bit & 0xCE) == 0)` per bit, and note that 0x100 is inside `META_GCM_FLAGS_MASK` |
| L-20 | V | R3-38: unbounded flip wait for the composition (`MTLPresentFrame.cpp:1192-1205`) | Bounded wait (2 s) with device-loss escalation |
| L-21 | R | R3-29: the `.tmp` sweep ignores reused PIDs | Also sweep when the PID equals `getpid()` with a different session stamp, or after 24 h |
| L-22 | R | R3-18: predicate-pass `initialize_memory(memory_write)` can leave an MSAA resolve image uncleared (`MTLSurface.cpp:403`) | Pass `access` |
| L-23 | V | Off-by-one: `0xFFFFFFFFull - address` (`MTLDrawPrepare.cpp:1765`) | `0x1'0000'0000ull - address` |
| L-24 | R | Stale comments: the prepare header (`:1490-1494`), R3-35 "wait below", `:1876-1877` "bound no-copy" | Rewrite |
| L-25 | R | The R3-4 fix opens an empty compute encoder just to carry a barrier (`MTLSurface.cpp:525`) | Emit only when the encoder is still current |
| L-26 | R | The fragment sampler LOD for render-target sources uses the guest mip count (Vulkan uses 1 level and zero LOD/bias) | Clamp to `[0,0]` when surface-backed |
| L-27 | R | Bias quantisation is skipped when `force_nearest` switches the mip filter | Quantise based on the effective mip filter |
| L-28 | U | A guest-thread fault queues `invalidate_samplers` to `on_local_task` (`MTLSync.cpp`) | Set an atomic dirty flag immediately |
| L-29 | R | R1: the guest import cap is 256; past it, reads fall back to a stale window | Raise it or make it LRU by use; count evictions |
| L-30 | V | The `Metal Present Thread` setting forks the present path (queue choice at `MTLGSRender.cpp:439-441, 459-461, 472-475`) | Remove the setting once A-9 lands |
| L-31 | V | The `resolve_kind` enum in `MTLCommandRecorder.h:423-431` is mis-indented (mixed tab depth) after the N16 edit | Reformat |
| L-32 | V | The packed resolve allocates a fresh 16-byte shared buffer per call (`MTLCommandRecorder.cpp:965`), as other resolves do (P-12) | Use the constants ring (`alloc_blit_values` pattern) |
| L-33 | V | The handoff doc says N16/N22/N40/N42 were "fixed in the working tree" although they are committed, and counts 48/52 closed, which conflicts with this review | Update it to point at this review's status table |
| L-34 | R | `scale_depth_image` reads with `uint2(position.xy * step)` and no half-texel offset. That is correct for nearest at integer ratios; at non-integer ratios it picks the lower-left texel, matching Vulkan's `vkCmdBlitImage` nearest only approximately | Accept, or use `floor((x + 0.5) * step)` explicitly and document it |

---

## 5. Performance (per-draw hot path)

The figures assume a steady-state draw that joins an open pass, with one subdraw, four textures and about 2,000 draws per frame. All are **R**, except the encoder-state and table rows, which are **V**.

| ID | Cost | Where | Fix (plan) |
|---|---|---|---|
| **P-1** | About 1.2 KB of constant blocks and 6 ring allocations per subdraw: `vertex_context`, `fragment_context`, 16×48 B `sampler_info`, stipple, `vs_params` (about 2.4 MB of writes per frame) | `MTLDrawEmit.cpp:712-762` | **QW2:** cache each block's index and ring address in `frame_resources`. Re-fill only on `draw_state.dirty` groups (`vertex_env`, `fragment_env`, `fragment_texture_env`, stipple), an invalid latch or a changed ring address. Invalidate in `open_frame` and when the interpreter toggles. Keep only `draw_parameters` per subdraw, as Vulkan does (`VKGSRender.cpp:2157-2277`). |
| **P-2** | An 8 KB heap copy, an 8 KB copy and a 7.5 KB refill per subdraw in multi-range clauses | `MTLDrawPrepare.cpp:1714-1718`; `MTLDrawEmit.cpp:793` | **QW3:** capture only on `transform_constants_changed`; upload straight into the ring in prepare and store the block index; delete the `std::vector<u128>` member. |
| **P-3** | `setRenderPipelineState` plus 10 encoder setters re-applied every draw, even when joining the open pass (V) | `MTLDrawPrepare.cpp:2899-2917`; `MTLEncoderState.cpp:74-127` | **QW4:** keep `last_pipeline`, `last_encoder_state` and `last_scissor`, reset when `frame.encoder` changes; apply only the changed fields. |
| **P-4** | 2 `setArgumentTable` calls per subdraw (V) | `MTLDrawEmit.cpp:2265-2266` | **QW4:** bind only when the table pointer or encoder changes. Metal 4 snapshots table contents at draw encode, so re-binding the same table is unnecessary. |
| **P-5** | Heap copies of the vertex-layout snapshot (vector plus `simple_array`) | `MTLDrawSubmission.h:62-70` | Fixed-capacity arrays (QW6); disappears with A-2. |
| **P-6** | `pipeline_jobs::advance()` takes a mutex and walks all jobs per clause | `MTLGSRender.cpp:~795`; `MTLProgramPipeline.cpp:904` | **QW5:** an `m_attention` atomic bumped by completion handlers; `advance()` returns early, with no lock, when it is 0. |
| **P-7** | Sampler capture and an `unordered_map` lookup per referenced unit per draw | `MTLGSRender.cpp:~1260`; `MTLSamplerState.cpp:401` | Cache the resolved `sampler` per unit and re-capture only when the unit is dirty (needs F-1 first). |
| **P-8** | Two hashed instruction-block lookups per draw while the interpreter is active | `MTLDrawPrepare.cpp:2584-2661` | Key on (program id, `shader_control`) and skip when unchanged since the last draw. |
| **P-9** | An all-stages barrier at every encoder close (conservative default), and a Blit+Dispatch barrier on every copy-encoder reuse | `MTLCommandRecorder.cpp:2843` and the copy-encoder reuse path | **MR1:** narrow by default after a validation sweep; track a copy write-set and barrier only on overlap. |
| **P-10** | Encoder churn: uploads, resolves, readbacks, labels and the depth mirror close the render pass (tile store and reload). The packed resolve and the depth readback scale add more passes | `MTLCommandRecorder.cpp` encoder open/close paths | Hoist uploads before the pass (A-5); count with `render_encoders`. |
| **P-11** | 16 `flush_for_readback` sites (commit plus CPU wait) | the readback call sites in `MTLTextureCache.cpp`, `MTLSurface.cpp`, `MTLZCULL.cpp` | Keep them, but make flushes asynchronous where the guest allows it (ZCULL sync hints, `on_sync_hint`, which Metal doesn't implement). |
| **P-12** | A fresh shared buffer per texture upload, conversion and resolve, including 16-byte parameter blocks (L-32) | `MTLTextureCache.cpp` upload paths; `MTLSurface.cpp:785-1201`; `MTLCommandRecorder.cpp` resolve paths | **MR2:** a per-slot upload ring (bump allocator, retired on the timeline). |
| **P-13** | CPU byteswap on every texture upload (`supports_byteswap = false`) | texture cache traits | GPU swap on upload (A-6). |
| **P-14** | `variant_tokens()` returns `std::vector<std::string>` by value (dev builds) | `MTLInstrumentation.h:240-290` | Return a const reference (QW6). |
| **P-15** | Surface initialisation before a full clear: `memory_barrier(gpu_reference)` loads or clears every attachment at bind | `MTLSurfaceCache.cpp:135` | Treat `gpu_reference` as a no-op, as Vulkan does (`VKRenderTargets.cpp:948-958`), and skip the barrier for full clears (`VKGSRender.cpp:1602-1644`). |
| **P-16** | Duplicate write-barrier loops in `on_framebuffer_bound` (V: `MTLGSRender.cpp:~816-842`) and `end_draw` | as cited | Keep the `end_draw` loop (N14) and one after `bind`. |

---

## 6. Architecture: the path to state of the art

Each proposal lists its benefit, cost and risk, what it deletes, and its implementation plan. The order is the recommended one.

**A-1. Interpreter-first with flexible pipelines (Dolphin ubershader model).**
- **Benefit:** no draw is ever skipped, and far fewer pipeline variants.
- **Cost / risk:** medium to large, medium risk.
- **Deletes:** the synchronous `build_real(false)` paths, the 2 s wait, the yield-and-skip path (`MTLDrawPrepare.cpp:2483-2531`) and the `Metal Interpreter Mode` setting.
- **Plan:**
  1. Close the interpreter refusals: logic op (the GLSL already exists in `RSXFragmentPrologue.glsl`), programmable blend, depth compare and the MSAA ROP.
  2. Split `pipeline_properties` into a shader key and a specialisation key (blend, write mask, formats).
  3. Build unspecialised `MTL4::RenderPipelineDescriptor`s and specialise them asynchronously with the Metal 4 compiler. N22 confirmed the compiler is safe at device-maximum concurrency.
  4. Make the interpreter the fallback for every miss.
- **Validation:** `draws_skipped_compiling == 0` on a cold cache across 5 titles.

**A-2. Fold prepare and emit back into one loop, keeping the pre-pass guest-range resolve.**
- **Benefit:** deletes the snapshot, restore and capture machinery (R3-2/3/16) and the pass-restart path (about 500 lines), and fixes P-2 and P-5 for good.
- **Plan:**
  1. Keep the pre-pass range invalidation, computed with a dependency walk and no copies.
  2. Inside the open pass, per subdraw: dependencies, then stage, bind and draw.
  3. Add a debug assert that no fault arrives while the pass is open (`pass_restarts == 0`).
  4. Delete `vertex_layout_snapshot`, `restore_vertex_layout`, the restart block (`MTLDrawEmit.cpp:2103-2148`) and the `frame.pass_*` fields.

**A-3. One timeline per queue, with explicit cross-queue fences.**
- **What it replaces:** slot serials (`MTLResourceManager.cpp:~840-870`), the feedback counter `m_completed`, the ZCULL generations and `binder_generation`. All of them become commit values.
- **Benefit:** removes a whole class of ordering bugs. F-6 shows why it matters: the backend now has two queues, and every release must name the timeline values it depends on.
- **Cost / risk:** small to medium.
- **Plan:**
  1. Surfaces carry the commit value of their last use on each queue (`rsx_value`, `present_value`), and reuse checks both events.
  2. `defer_release` takes an optional second fence, F-6 step 2. This is the one mechanism for all cross-queue lifetime.
  3. ZCULL keeps only `end_value`.
  4. Feedback reports only errors and timing.

**A-4. Bindless textures.**
- **Benefit:** no per-unit binds; the interpreter's binder and compact mapping go away.
- **Plan:**
  1. Build a global argument buffer of `MTLResourceID` with a free list, plus a sampler table, made resident through the persistent residency set.
  2. Textures register at creation and retire on the timeline (needs F-2's retire).
  3. Shaders index `tex_table[params.tex_index[u]]`.

**A-5. A pass graph per segment between readbacks.**
- **Benefit:** the biggest bandwidth win on tile-based GPUs.
- **Cost / risk:** large, high risk.
- **Plan:**
  1. Record passes and copies.
  2. Hoist copies ahead of passes.
  3. Infer load/store actions from later reads.
  4. Use `MTLStorageModeMemoryless` MSAA attachments when nothing samples them, and merge compatible passes.
  5. Derive barriers from real dependencies.
- **Deletes:** `metal_conservative_barriers`, `MTLPassPolicy` and the ad-hoc pass splits.

**A-6. GPU upload path.**
- **What it is:** a per-slot upload ring (MR2), plus compute kernels that deswizzle and byte-swap straight from the guest window.
- **Benefit:** fixes P-12 and P-13.
- **Plan:** set `supports_byteswap = true` once the kernel exists, and validate against the CPU path in `format_roundtrip`.

**A-7. GPU index conversion.**
- **What it is:** a compute pre-pass that swaps, widens and expands indices from the guest window into the index ring. Avoid pure vertex-ID pulling, which loses the post-transform cache.
- **Deletes:** most of `draw_command_visitor` (`MTLDrawPrepare.cpp:558-1056`).
- **Validation:** a CPU-reference test per primitive type.

**A-8. Zero-copy vertex streams.**
- **What it is:** bind the guest window plus an offset when a page-tracked vertex range is clean, and copy otherwise.
- **Cost / risk:** high risk (CPU overwrite while the GPU reads, and import staleness).
- **Plan:** do this last, behind a toggle, with write-protection reused from the texture cache's protection utilities.

**A-9. Present: one present queue, always, paced by the display.**

The last commit built the queue but kept two present paths (thread on and off) and left out the reverse fence. The target:
1. **One configuration.** The present queue is always used.
   - The RSX thread encodes the flip's source preparation on the RSX recorder, as today.
   - The composition and the drawable wait go on the present recorder, which is fed either by the RSX thread directly or by a light present thread.
   - Delete the `Metal Present Thread` setting (L-30) and the queue-choice branches (`MTLGSRender.cpp:439-475`).
2. **Two fences:**
   - RSX→present already exists (the request's `wait_event` / `wait_value`).
   - Present→RSX is F-6 steps 1–2.
3. **Drawable acquisition and pacing.**
   - Keep the presenter's ahead-of-time `nextDrawable` acquire.
   - Add `CAMetalDisplayLink` with `preferredFrameLatency = 2` to drive acquisition on the display's cadence, replacing the timeout-based acquire.
   - Present with `presentDrawable:afterMinimumDuration:` when vsync pacing is wanted.
4. **Remove the per-flip CPU handshake** (`m_present_idle`, L-11, L-20) once the overlay and texture-cache reads the composition makes are snapshotted at hand-over. Then the RSX thread never waits on the present side's CPU.

- **Deletes:** one setting, the queue-choice branches and the CPU handshake. Unless the light thread is kept, it also deletes `submit_present_request`, `present_worker` and `present_drain` (about 250 lines).
- **Validation:**
  - On the GPU timeline, the RSX queue never waits on a drawable.
  - The F-6 tests pass.
  - Frame pacing is stable at 30 and 60 Hz on a ProMotion display.

**Not recommended:** indirect command buffers. RSX changes state on almost every draw.

---

## 7. Maintainability

### 7.1 Measurements (V)

| Metric | Value |
|---|---|
| Lines | 42,483 in `MTL/` (Vulkan 34,073); 92 files |
| Largest files | DrawPrepare 3,395; CommandRecorder 3,007; DrawEmit 2,473; GSRender 2,110; Instrumentation.h 1,792; PresentFrame 1,596; ProgramPipeline 1,494 |
| Largest functions (R) | `emit_geometry` 1,971; `end_draw` 1,574; `present_frame` about 690; `resolve_sampler_state` 429; `get_present_source` 401; `upload_texture_data` 397; `copy_texture` about 390 |
| Diagnostics | 573 `TODO(excise)`; 98 `#if MTL_DEBUG_LOGS` blocks; 88 `EXCISE` ranges; 285 `MTL_PROBE*`; 206 `MTL_PERF*`; 11 environment variables; about 25% of lines |
| Comment-to-code ratio (R) | 0.27 (Vulkan 0.06) |
| Doc-ID / `file:line` comment citations | about 680 IDs (V, regex count; rising); 334 `file:line` (R) |
| Mutable statics (R) | about 141, of which about 110 are diagnostic. Structural ones: `g_guest_mapping_*`, `g_published_layer_state` (M-11), and process-wide "reported once" flags that survive a renderer restart. `g_section_blitter` is gone. |

### 7.2 Scrubber integration

The scrubber is the right tool, and it is well designed: syntactic units, a forbidden-token gate, an orphan scan and production-write detection. Three changes make it part of the workflow:
1. Fix F-5 so `check` passes.
2. Run `check`, and `apply` plus `verify`, in CI on every push.
3. Keep the dev tree's diagnostics side-effect-free (M-17), so dev and release builds render identically.

The last commit's new code is scrub-clean: its only diagnostics are inside existing `MTL_DEBUG_LOGS` blocks.

### 7.3 Settings (11 Metal-specific)

| Setting | Verdict |
|---|---|
| Shader Math Mode | Keep |
| Frames In Flight | Keep (advanced) |
| GPU Capture Frame | Keep one: this or `RPCS3_MTL_CAPTURE` |
| Invariance, Pipeline Archive | Debug-only (dev tree), with a "Clear Metal cache" action instead of the archive toggle |
| Interpreter Mode | Remove (duplicates Shader Mode; A-1) |
| Present Thread | Remove; the present queue becomes unconditional (A-9) |
| Depth Bias Scale | Remove (M-13: derive the unit) |
| Conservative Barriers | Remove after MR1 validation |
| Diagnostics Overlay | Merge into the performance overlay's detail level |
| GPU memory budget | Merge with "VRAM allocation limit" |

### 7.4 Comments and docs

- Replace each doc-ID or `file:line` citation with the constraint itself, in one sentence. A design-doc reference is acceptable only to a committed path, such as `docs/.../HLD-02.md §2.6`.
  - The last commit's new comments show the pattern to stop. "N16: the packed 16-bit colour formats are not writeable textures, so ..." should read "The packed 16-bit colour formats are not shader-writable, so ...".
- Target a comment-to-code ratio of 0.10 or lower.
- Do it file by file, driven by a script that lists matching lines (`rg -n '\b(N\d+|R3-\d+|HLD-\d+|[A-Z]\d{1,2})\b|\w+\.(cpp|h):\d+'`).
- Remove the game-specific experiment blocks (`epilogue-scale-variant` and the other `MTL_PROBE_VARIANT` options). They are dev-only, but they encode one title's shader constants in a generic backend.

### 7.5 Target module layout (about 24k lines)

| Module | Built from today's | Approx. lines |
|---|---|---|
| `MTLGSRender` (lifecycle only) | GSRender | 800 |
| `MTLDevice` | Device | 600 |
| `MTLSubmission` (command buffers, per-queue timelines, cross-queue fences, encoders) | CommandRecorder minus kernels | 950 |
| `MTLBarriers` / `MTLPassScheduler` | Barrier, PassScheduler, PassPolicy | 400 |
| `MTLResources` (heaps, residency, dual-fence retire queue, upload ring, imports) | ResourceManager, Handles | 950 |
| `MTLDraw` (orchestration, functions of at most 150 lines) | DrawPrepare | 350 |
| `MTLDrawGeometry` | DrawPrepare, DrawEmit | 600 |
| `MTLDrawConstants` (dirty-group blocks) | Constants, DrawEmit | 700 |
| `MTLDrawBind` (tables, bindless) | ArgumentBinds, DrawEmit | 300 |
| `MTLDrawState` (raster, blend, depth/stencil, sampler capture) | 6 small state files | 500 |
| `MTLProgramCache` / `MTLInterpreter` / emitters | ProgramPipeline, Pipeline, Shader, ShaderInterpreter, Vertex/FragmentProgram | 3,350 |
| `MTLTextureCache` / `MTLSurface*` / `MTLFormats` (one table, F-3) | same | 4,000 |
| `MTLKernels` (typeless, resolve, swap) | split from CommandRecorder | 750 |
| `MTLBlit` / `MTLFill` (colour and depth scaling) | same | 900 |
| `MTLPresent` (one queue: present, presenter and flip merged) | Present, Presenter, PresentFrame | 900 |
| `MTLMetalLayer.mm`, `MTLUpscaler`, `MTLOverlays`, `MTLSync`, `MTLZCULL`, `MTLStats` / `MTLTrace.h` | same | 3,100 |
| optional `rpcs3_metal_debug` target (capture and probe tooling) | Capture, FrameCapture, Instrumentation | outside the core |

---

## 8. Roadmap

Each phase lists the items it closes and how to confirm it worked.

| Phase | Steps | Exit criteria |
|---|---|---|
| **1. Correctness and lifetime** (about 1 week) | F-1, F-2, F-4 (clamp first, then z24s8), **F-6** (or force Present Thread off until it lands), M-3, M-1, M-2, M-4, M-5, M-6, M-8, M-11, M-19; F-3 test, then fix; M-20 log check | ASan plus Metal validation are clean on 5 titles with Present Thread on and off; the packed-format GPU test passes; memory is flat over 10 minutes |
| **2. Release hygiene** (2–3 days) | F-5 (scrub clean, CI job, test split), M-15 (CRLF), M-17 (side-effect-free diagnostics), L-15, L-16, L-18, L-19, L-23, L-31, L-33 | `scrub check` = 0/0/0; `verify --build-cmd` passes; `git diff upstream` on shared files shows only functional hunks |
| **3. Per-draw quick wins** (about 1 week) | QW2 (P-1), QW3 (P-2/M-18), QW4 (P-3/P-4), QW5 (P-6), QW6 (P-5/P-14), P-7, P-15, P-16, QW7 (dead state, settings), L-32 | The new stats `env_uploads`, `state_sets` and `table_binds` are near zero per draw in static scenes; no screenshot diffs |
| **4. Simplification** (2–3 weeks) | A-2 (fold, about −500 lines), A-3 (per-queue timelines and dual-fence releases), A-9 steps 1–2 (one present queue, delete the setting), MR1 (narrow barriers, P-9), MR2 (upload ring, P-12), M-7, M-10, M-14, M-16, M-13 | `MTL/` at or below 30k lines; no function above 400 lines; `pass_restarts == 0`; the RSX queue never waits on a drawable |
| **5. State of the art** (staged, each behind a toggle until proven) | A-1 interpreter-first and flexible pipelines → A-4 bindless → A-7 GPU index → A-5 pass graph and memoryless MSAA → A-6 GPU upload → A-9 steps 3–4 (display-link pacing, no CPU handshake) → A-8 zero-copy vertex | `draws_skipped_compiling == 0` on a cold cache; fewer encoders and tile stores per frame in Xcode GPU traces; CPU frame time below the Vulkan backend's on the same Mac (MoltenVK) |
| **6. Deviations needing design** | M-12 (stored-depth bounds), L-3 (vertex textures in the interpreter), L-5 (wide lines) | Each lands with a regression scene |

**Demon's Souls black screen**, in order of likelihood, given that the Part 3 regression-window candidates are fixed:
1. M-20: the interpreter library compile.
2. F-1 / F-2: stale or freed texture bindings.
3. M-17: dev-build diagnostics that close encoders and force surface barriers.
4. With Present Thread on, F-6.

Check the log for M-20 first, then run once with `MTL_PROBE` unset and Present Thread off.

---

## Appendix A — Validation log

These checks were made directly for this review:
- **Final commit `5d9f9cbbb`:** the full diff of all 16 files was read.
  - The N40 conclusion rests on three checks:
    - `rg wait_for_event` shows the present side as the only caller;
    - `m_present_completed` is incremented after commit (`MTLPresentFrame.cpp:1360`);
    - `m_flip_convert` / `m_present_resolve` are written on the RSX recorder (`:229, 364`).
  - The drawable wait is at `MTLCommandRecorder.cpp:2462` and the signal at `:2384`.
  - The Present Thread default is `false` (`system_config.h:202`).
- **F-1:** `rg invalidate_samplers` callers; `MTLGSRender.cpp:1318, 1629, 2078-2097`; `MTLPresentFrame.cpp:645, 1229`; `VKPresent.cpp:204`, `VKGSRender.cpp:1054-1279`.
- **F-2:** `MTLHandles.h:100-137`, `MTLHandles.cpp:78-118`, `MTLTextureCache.cpp:1366`.
- **F-3:** `MTLFormats.cpp:540-600, 1060-1094`; the Apple `MTLPixelFormat` documentation; MoltenVK `MVKPixelFormats.mm` and issues #353 and #1805.
- **F-4:** `MTLTextureCache.cpp:647-760`; `MTLBlit.cpp` `scale_depth_image` (declines `Depth32Float_Stencil8`); no clamp between the fall-through and `get_texture_readback_region`.
- **F-5:** `python3 .metal4-release-scrub.py check` at `5d9f9cbbb` (208 / 3 / 30 / 2); `MTLDrawPrepare.cpp:706-722, 1587-1596`.
- **F-6:** as for the final commit above; plus `MTLGSRender.cpp:433-475` and `MTLResourceManager.cpp` `residency_manager::attach`.
- **M-1:** `rg trim|free_invalidated|run_cleanup_internal`, with no hits.
- **M-2:** `MTLSamplerState.cpp:270-350`; Apple `MTLSamplerDescriptor.normalizedCoordinates`; the MSL spec §2.10.
- **M-3:** `MTLTextureCache.h:945-962`.
- **M-4:** `MTLTextureCache.h:750-772`, `VKTextureCache.cpp:1185-1220`.
- **M-5:** `MTLTextureCache.cpp:1190-1230`.
- **M-6:** `MTLProgramPipeline.cpp:960-996`.
- **M-7:** `MTLCommandRecorder.cpp:2160-2170`.
- **M-8:** `MTLCommandRecorder.cpp:579-583, 944-1007`; `MTLPresentFrame.cpp:360-392`; `MTLSurface.cpp:118-127`.
- **M-11:** `MTLMetalLayer.mm:174-256, 258-290, 351-395`.
- **M-13:** `MTLEncoderState.cpp:62-72`, `VKDraw.cpp:215-236`.
- **M-15:** `git ls-files --eol` and `.gitattributes`.
- **M-17:** `MTLInstrumentation.h:143-167`; `MTLDrawPrepare.cpp:2105-2292, 3170-3185`; `surface_store.h:1302-1404`.
- **M-19:** `MTLProgramPipeline.cpp:726-733`.
- **N22 closure:** `MTLProgramPipeline.cpp:583-602` and `.h:382-387` agree; the device probe is recorded in the handoff (not re-run; static review).
- **R3-13 / D2 closure:** `MTLDrawPrepare.cpp:2386-2395`, `MTLDrawEmit.cpp:771-783`.
- **sRGB view rule:** Apple `MTLTextureUsage.pixelFormatView` ("don't set this option if your texture view only converts between linear space and sRGB"). This confirms that R3-39's removal was correct; only F-2 step 3's nil check remains.
- **Measurements:** `wc -l` and `rg -c` in `MTL/` at `5d9f9cbbb`.

The remaining **R** items came from reviewers that each read the code with `file:line` evidence. They were spot-checked for consistency, and none was contradicted. **U** items need a runtime or validation-layer run, and the doc says which check to run for each. Line numbers in files untouched by `5d9f9cbbb` were checked at `ae5d61d4b` and are unchanged. Lines marked `~` are approximate because the function moved.
