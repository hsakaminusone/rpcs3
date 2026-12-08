# Metal 4 review — applicability and implementation

**Status:** live implementation log, current through the 2026-11-29 R8 pass
(uncommitted at the time of writing). Companion to
`docs/research/review/METAL4-BACKEND-REVIEW.md` (v1, 2026-11-27).
**Tree:** `metal4-dev`, rebased onto `upstream/master` `0ca5eb0ef`
(2026-11-25), base of this work `ddee3c969`.
**Rule:** the review's line numbers are for `release/metal4` `e6fd9ca7b`.
Every finding below was re-read against `metal4-dev`; a finding is only
"present" when the code path still exists *after* the rebase.

The Demon's Souls handoff stays in `DS-STROBE-INVESTIGATION.md`. This file
does not replace it and does not repeat its measurements.

---

## 1. Why this file exists

The review is a static read of a different commit. The rebase brought in
upstream fixes that retire several findings, and `metal4-dev` already carries
work (F60–F62, the F10/ROP epilogue) that the review did not see. The useful
output is therefore not "the review says X" but "of X, these still exist here,
these explain a Demon's Souls symptom, and these are worth changing first".

Two findings were already fixed by the rebase and must not be re-fixed:

- **F7** (`sys_rsx` vblank/flip deadlock): upstream `7ef112187`.
- **C23 / C1 layer 1** (NaN guard): upstream `#20078` rewrote the clamp with
  integer bit tests; `FragmentProgramDecompiler.cpp` now uses
  `floatBitsToUint` / `_select`.

Two findings are already implemented in `metal4-dev` although the review
listed them as missing:

- **C10** (depth-bounds test): emitted in the fragment epilogue from
  `MTLFragmentProgram.cpp` `mtl_rasteriser_state.x/.y`.
- **D2** (MSAA sample mask): emitted as `gl_SampleMask[0]` from
  `mtl_rasteriser_state.z`.

---

## 2. Applicability table

`✔` = still present here; `✘` = retired/fixed; `~` = present but not on the
Demon's Souls path.

| ID | Finding | Here | Evidence / note |
|---|---|---|---|
| S1 | Reused compute encoder has no intra-encoder ordering | ✔ | `MTLCommandRecorder.cpp:754-761` returns `m_compute_encoder` with no `barrierAfterEncoderStages`; `MTLSurface.cpp:743-754` is `copyFromTexture` → `copyFromBuffer` in one encoder. |
| C4 | Blit render area ignores destination origin | ✘ | `MTLBlit.cpp:292-293` uses `dst_x1/dst_y1`; commit `160d310bf5`. |
| C1 | Fast math defeats NaN handling | ~ | Layer 1 fixed by rebase. Default is still `MathModeFast` (`MTLShader.cpp:261,321`). |
| D1 | Blend-constant block is 36 bytes | ✔ | `MTLConstants.h:77-86`; MSL block is 48 bytes (`MTLFragmentProgram.cpp:290-297`). |
| T5 | In-place blit is dropped | ✔ | `MTLBlit.cpp:527-529`. |
| C8 | Scissor is mirrored | ✔ | `MTLRasterState.cpp:137-145` computes `y = clip_height - y2`. |
| C2 | Clip size ignores resolution scale | ~ | `clip_width/height` stay raw (`MTLSurfaceState.cpp:53-54`), but F60 added scaled `raster_width/height` and the viewport/pass use those. Only scale ≠ 100 % is affected. |
| C19 | Viewport depth range double-applies | ✔ | `MTLEncoderState.cpp:104-106` uses `clip_min/clip_max`; the vertex shader already emits window z (`_EMULATE_ZCLIP_XFORM_*`). |
| T1 | A4R4G4B4 swizzle is wrong | ✔ | `MTLFormats.cpp:734-739` returns `{R,A,B,G}`; the correct permutation is the A1R5G5B5 one, `{A,B,G,R}`. |
| T4 | 3D upload strides a whole volume per slice | ✔ | `MTLTextureCache.cpp:195,200` set `rows = height * depth`; `:509` passes that as `sourceBytesPerImage`. |
| C27 | Failed link/latch never retries | ✔ | `MTLProgramPipeline.cpp:850` still requires `work->error[0] == '\0'`. |
| C30 | Compiler concurrency left at default | ✔ | No `setShouldMaximizeConcurrentCompilation` in `MTL/`. |
| C11 | Samplers do not support argument buffers | ✔ | No `setSupportArgumentBuffers` in `MTLSamplerState.cpp`. |
| T2 | Surface upload/readback skips the endian swap | ~ | `MTLTextureCache.cpp:132` sets `supports_byteswap = false`. Only observable with Read/Write Color Buffers, which the DS probe disables. |
| T3 | MSAA resolve is hardware averaging; unresolve is a no-op | ~ | `MTLSurface.cpp:507-566`; `unresolve()` only clears the flag. Only titles that read back MSAA. |
| L5 | Overlay image rewritten while a frame may sample it | ✔ | `MTLOverlays.cpp:553` `replaceRegion`. |
| C13 | Present fallback reads guest memory raw | ✔ | `MTLGSRender.cpp:8156` `vm::get_super_ptr`, no pre-flush, no format cast. |
| C17 | Interpreter resolved before the real pipeline | ✔ | Not on the DS produce-a-frame path; stutter only. |
| A1 | One command buffer per slot; mid-frame commit waits | ✔ | `MTLCommandRecorder.h:18-21`; performance, not pixels. |
| C14 | Cache keys miss code-changing inputs | ✔ | Archive name keys device + OS; the per-program key still misses the MSL options. Mostly a stale-binary hazard. |
| C5 | No position invariance | ✔ | `require_explicit_invariance` exists in `GLSLTypes.h` but is never set by the Metal emitters. |
| L1–L3 | Timeout/teardown/feedback | ~ | The recorder already abandons a stalled slot instead of resetting it (`MTLCommandRecorder.cpp:416-429`), so the review's L1 description is weaker here. Not on the pixel path. |
| R1 | Guest window is a snapshot at import | ✔ | `MTLDevice.cpp` no-copy import. Broad; needs its own measurement. |

The `Here` column is the state at the review re-read. Change set 1
(`49553cd6e`) implements S1, C1 layer 2, D1, T1, T4, C8, C19, C27, C30 and
C11; the C13 pre-flush follows in `b3075bc6a`. The remaining `✔` rows are
still open.

---

## 3. Demon's Souls mapping

The three symptoms and the findings that can produce them on this tree:

| Symptom | Primary | Secondary | Why |
|---|---|---|---|
| Whole-image black/grey flicker | **S1** | C13, T2 (only with read buffers), C19 | An unordered clear→upload or texture→buffer pair inside one encoder produces partially written images that change per frame. The present fallback reads raw guest bytes with no flush. |
| White water / floor | S1, D1 | C1 (Fast math), C19 | S1 can leave a texture half-written. D1 misaligns the blend constants after the first draw, so an alpha-blended water pass can take a wrong constant colour. C1 is the review's original explanation; its strongest layer is already fixed by the rebase, so it is now a residual. |
| Left-half blur / seam at x=640 | **T5** | C8/C2 (scale), C4 (already fixed) | C4 is in the tree, so the review's seam explanation is spent. An in-place scaled/filtered copy is dropped, which is exactly the shape of a screen-space blur that writes the scene target. C8 only matters when the game uses a partial scissor. |

The order below is value ÷ risk for *these* symptoms. Larger correctness work
that needs its own capture (T5 through a temporary, T2 endian, T3 mosaic) is
listed but not mixed into the first change set.

---

## 4. Change set 1 (commit `49553cd6e`)

Each item is small, local, and independently revertable.

1. **S1** — `open_copy_encoder()` emits an encoder-scope
   `barrierAfterEncoderStages(Blit|Dispatch, Blit|Dispatch)` when it returns an
   already-open encoder; `surface::write_to_memory` emits the same edge between
   its texture copy and its buffer copy. This is the Metal 4 rule: queue and
   producer barriers order *other* encoders, not commands inside one.
2. **D1** — pad `blend_values` to the 48 bytes the MSL block actually declares,
   so block *n* starts where the shader expects.
3. **T1** — A4R4G4B4 uses the same channel permutation as A1R5G5B5.
4. **T4** — per-slice source stride: `rows` stays the whole volume for the
   allocation, `image_rows` is one slice, and `sourceBytesPerImage` uses
   `image_rows`.
5. **C19** — the viewport depth range is always `[0, 1]`; the vertex shader
   already produced window z.
6. **C8** — the scissor is not mirrored and is clamped to the pass extent.
7. **C27** — a failed link is retried up to two times even when the failure
   carries an error string, then latched. This restores the branch the review
   found dead without retrying hard syntax errors forever.
8. **C30** — `setShouldMaximizeConcurrentCompilation(true)`.
9. **C11** — `setSupportArgumentBuffers(true)` on sampler descriptors.
10. **C1 layer 2** — the default MSL math mode becomes `Relaxed`; the
    `disable_msl_fast_math` option still selects `Safe`.

### Change set 2 (commit `b3075bc6a`)

11. **C13** (pre-flush only) — before the guest-memory present fallback reads
    `vm::get_super_ptr`, find the `blit_engine_dst` / `framebuffer_storage`
    sections overlapping the display range, `copy_texture` each unsynchronised
    section, `flush_for_readback()`, then `invalidate_range(..., read)`. This is
    the Vulkan sequence (`VKPresent.cpp:366-388`). The format-cast half of C13
    stays deferred with the T6 typeless copy path.

### Change set 3 (commit `cc7157d43`)

12. **T5** — an in-place scaled/filtered blit copies the normalised source
    region into a private single-sample 2D staging image, rebases the source
    rectangle (keeping a flip signed), then runs the existing scaled pass from
    the staging view. MSAA, 3D/array and out-of-bounds sources are rejected
    before allocation.

### Change set 4 (2026-11-28) — remaining review findings

Landed in this pass, each re-read against `metal4-dev` before editing:

13. **C27** — soft/hard compile-error classifier.  An error naming a syntax,
    validation or unsupported-feature problem latches on the first attempt;
    anything else retries three times with a 50 ms/100/200 ms backoff, clears
    both library latches and restarts the job at the library phase.
14. **C30** — the link pool is sized from
    `maximumConcurrentCompilationTaskCount()` (or the Shader Compiler Threads
    override) instead of one worker.
15. **O1** — overlay pipelines pass the device's task options, so a warm archive
    serves them; FSR keeps `MathModeSafe` (U1).
16. **A2** — the deferred label commit already landed; the pass boundary, the
    semaphore hook and the 150 us deadline are wired and unchanged here.
17. **R3** — the encoder-end barrier keeps its ALL→ALL producer form by default
    (`Conservative Metal Barriers` defaults to on) and narrows that side to the
    stages the encoder wrote when the setting is off.  The narrow form is a
    performance option until a validation-layer run covers it.  Comment in
    `close_encoder`.
18. **F6 + R3 prepare step** — `end_draw` resolves the index span, both
    program images and every enabled texture's guest range through
    `invalidate_range(read)` before any pass opens, so the CPU reads in
    `emit_geometry` (and the texture upload) cannot fault a protected page and
    end the encoder.  That is the prepare half of prepare/execute: the ordered
    reads happen while the boundary is still clean.  The restart counter is in
    `mtl::stats`.  The remaining in-pass CPU work is the vertex/constant
    upload, which needs the draw parameters and is the next split.  The 16 KB
    partial-page protection policy (fix 2) is shared code and stays an upstream
    proposal.
19. **C6** — the sampled-attachment test also compares each sampled guest range
    with the framebuffer layout, not only with the materialised attachments.
20. **L4** — `CAMetalLayer` size and visibility are read on the main thread and
    published through atomics (`metal_layer_request_state_refresh`); the RSX
    thread no longer calls `hiddenOrHasHiddenAncestor` or writes
    `drawableSize`.  The adopted layer is retained and released.
21. **R1-window** — `vm::on_notify_memory_mapped` reports every mapping (not
    only 1 MB pages), `rsx::thread::on_guest_memory_mapped` forwards it, and the
    resource manager creates a per-block no-copy import on the RSX thread.  The
    surface load, surface borrow and label paths resolve through `guest_buffer_for`;
    a range no import covers falls back to the window.
22. **C11** — the blit samplers declare `setSupportArgumentBuffers(true)`.
23. **C9** — ring drops and skipped draws are in the debug overlay; the byte
    rings already grow on demand.
24. **D3** — `metal_depth_bias_scale` (default 1.0) scales the guest bias and
    slope.  **D4** — line width is documented as MoltenVK parity.  **D5** — a
    u32 line/triangle strip with restart off that names `0xFFFFFFFF` is written
    as an independent list with the winding preserved.
25. **C18** — alpha kill was already in the shared body; refusal reasons are
    counted per reason and aggregated in `mtl::stats`.
26. **R7** — `mtl::stats` (encoders, commits, waits and wait time, restarts,
    ring drops, compile skips, interpreter draws/refusals, latched failures,
    upload/readback bytes), a once-per-second diagnostics log, pass debug
    groups and a `MTL::CaptureManager` window (`Metal GPU Capture Frame`,
    `RPCS3_MTL_CAPTURE=<frame>`).
27. **§10** — new settings: math mode enum (legacy Disable MSL Fast Math still
    forces Safe), interpreter mode, pipeline archive switch, conservative
    barriers, diagnostics overlay, capture frame, memory budget, depth-bias
    scale, frames in flight.  `active_frame_slot_count()` reads the frames-in-
    flight setting (2 or 3) and the slot rotation uses it; the per-slot rings
    stay sized to the maximum, so lowering it costs one idle slot of memory.
    Only `metal_invariance` is exposed in the Qt settings dialog so far; the
    rest are config-file settings (see the follow-up list).
28. **H1** — CRLF restored in `nv3089.cpp`, `nv0039.cpp`, `nv308a.cpp` and
    `RSXRendererFactory.cpp`, and the fork's real changes (the zero-scale
    default, the H2 invalidation offsets and the EXCISE blocks) are present in
    the committed files; a plain diff and a `--ignore-cr-at-eol` diff agree.
29. **R6/P1 (acquire half)** — the presenter owns an acquire thread:
    `acquire()` takes a drawable the thread already fetched and asks for the
    next one, so `nextDrawable` (which can block for the layer's whole
    one-second timeout) never runs on the RSX thread.  A 2 ms bounded wait
    covers the first frames; a display that is slower drops the frame.  The
    present itself and the layer's drawable-size publication stay on the RSX
    thread and the main thread respectively.
30. **R8 (first step)** — `MTLGSRender::frame_resources` moved out of the
    9.3k-line `MTLGSRender.cpp` into `MTLFrameResources.h`, and the shared
    diagnostics counters into `MTLDiagnosticState.h`, so the present path can
    become its own unit.  The present split itself was attempted and reverted:
    `present_frame` also reads the capture/dump subsystem's file-local state
    (`diagnostic_capture_active`, the frame-target table, the tape copies and
    `dump_host_image`), so that subsystem must move first.  Attempting the
    split without it produced 21 undeclared-identifier errors, which is the
    concrete order the remaining work has to follow.
31. **Plist** — `LSApplicationCategoryType` (games) and `LSSupportsGameMode`
    added; the capture key depends on the capture UI, which is still pending.

### Change set 5 (2026-11-28) — audit fixes on top of change set 4

A second pass re-read the review end to end and audited every change above
against it.  These defects were found and fixed:

1. **C27 retry could wedge a library.**  `reset_library_latch()` cleared the
   state but left the finished `MTL4::CompilerTask` attached;
   `attach_library_task()` refuses a second task while one is held, so a soft
   retry would submit a library compile and never see a completion.  The latch
   reset now releases the finished task.
2. **R1 mapping hook raced shutdown.**  The handler was a bare `std::function`
   written on the RSX thread and invoked from the guest mapping thread.  It is
   now installed through `set_guest_memory_mapped_handler()` under a mutex, and
   only `notify_guest_mapping()` (all page sizes) is called from `vm.cpp`; the
   shared 1 MB invalidation keeps its old condition, so VK/GL are unchanged.
   The owner bridge is also locked across the call, so a notification cannot
   reach a manager that `on_shutdown` is destroying.
3. **R1 imports were unbounded and could cover unmapped pages.**  A 4 KB
   notification rounds out to 64 KB, so the range is now checked with
   `vm::check_addr`, duplicate pending ranges are skipped, and the import list
   is capped at 256 blocks (oldest evicted).  The window still resolves an
   evicted range.
4. **R1 CPU decoders could dereference null.**  `guest_contents_for()` can
   return null for a range no import covers; the depth, stencil and packed16
   loaders now return instead of decoding through it.
5. **L4 layer references did not balance.**  `attach_metal_layer` retains for
   adopted Qt layers too, but `detach_metal_layer` released only the owned
   case; the release is now unconditional.  The main-queue blocks also retain
   the view and layer they touch, so a queued refresh or resize that runs after
   shutdown cannot read freed objects.
6. **L4 stale published size.**  `publish_layer_state` can read a
   `drawableSize` that a queued resize has not applied yet; it is overwritten by
   the next refresh, and the output path scales to the drawable it actually
   got, so no frame is lost.
7. **D5 converted multi-range clauses.**  The strip-to-list conversion wrote
   the whole index buffer, so a clause with subranges would have drawn every
   other subrange too.  It is now gated on `clause.is_single_draw()`.
8. **Interpreter mode disabled Interpreter Only.**  Requiring
   `metal_interpreter_mode == hybrid` also disabled the interpreter for
   Shader Mode "Interpreter Only", which has no real pipeline to fall back to.
   The setting now gates only the hybrid cover.
9. **Texture pre-invalidation was ineffective.**  Texture uploads already run
   in `resolve_sampler_state()` before any pass opens, and the dirty bits are
   consumed there, so the added sweep could never help.  It is removed.  F6
   covers the index span and the fragment ucode; the vertex and constant ring
   fills in `emit_geometry` still read guest memory inside the pass, and
   moving them needs the prepare half of the R3 prepare/execute split (R8
   item 1).  Until then the restart path is reduced, not eliminated.
10. **D1 had no layout guard beyond `sizeof`.**  `blend_values` is now
    `alignas(16)` with an `offsetof` assertion, and `block_ring` takes an
    explicit shader stride (`block_ring<blend_values, 48>`).
11. **The new config enums were not serialisable.**  `cfg::_enum` needs a
    `fmt_class_string` specialisation; `metal_math_mode` and
    `metal_interpreter_mode` now have one in `system_config_types.cpp` (without
    it, the config code fails to link).
12. **Capture destination directory.**  `startCapture` fails if the output
    directory does not exist, so it is created first.  The trace path is built
    as a `std::filesystem::path` join; the earlier `%smetal-frame-` format had
    no separator and wrote the trace beside the dump directory.  Upload/readback
    byte counters are now fed, and the once-per-second stats line reports
    `currentAllocatedSize`.  `MetalCaptureEnabled` is in `rpcs3.plist.in` for
    every build; capture still starts only when the setting or
    `RPCS3_MTL_CAPTURE` asks, so a release build captures nothing by default —
    the dev-only intent is documented, not enforced by the plist.
13. **A1 was a fixed 8-buffer pool.**  A frame that commits more than eight
    times waited mid-frame, which is the exact cost A1 removes.  The slot's
    buffer list is now a `std::vector` that grows on demand and is only reset
    at slot recycle.

Still open after this pass, with the reason:

- **R6/P1 (present half)** — the drawable fetch is off the RSX thread, but the
  output pass and `present()` still run there.  Moving them needs the capture
  subsystem's state to be thread-safe first, so it waits on the R8 order below.
- **R8** — `frame_resources` and the shared diagnostics state are out of the
  file; the next move is the capture/dump subsystem (its state is what keeps
  `present_frame` in the draw unit), then `present_frame` into
  `MTLPresentFrame.cpp`, then the draw preparation/emission split.
- **C18 shadow compare / vertex textures** — the interpreter's compact sampler
  arrays are declared as `texture2d<float>`; a shadow fetch needs a
  `depth2d<float>` declaration per shadow unit, i.e. a new type class in the
  interpreter's shader mapping, and vertex textures need a vertex-stage fetch
  path the shared GLSL body does not have.  Both are shader-generator work that
  cannot be validated without compiling MSL.  Both remain refusal reasons with
  counters, so the real pipeline draws them.
- **§8.4 upload ring / Memoryless MSAA** — the per-upload stub buffers
  (`MTLTextureCache.cpp`, `MTLSurface.cpp`) are still one-off.  A per-slot ring
  changes every call site from `(buffer, 0)` to `(buffer, offset)`, and
  Memoryless attachments cannot be read by the T3 mosaic kernel (the pass would
  have to resolve by store action instead), so both wait on a measurement.
- **§8.8 MetalFX, §8.9 async transfer, §8.10 passthrough DMA** — a new
  framework dependency, and the review itself defers the last two until R1/R3
  give the scheduler an event model.  Not attempted.
- **F6 vertex/constant prepare hoist** — see item 9 above; it is the R8 item 1
  split.
- **Qt exposure for the new settings** — only `metal_invariance` has a widget.
  Each additional setting needs an `emu_settings_type` entry, a `.ui` widget and
  a tooltip string, none of which can be built or checked here.
- **§11 validation** — debug-layer, shader-validation, FIFO and forced-hang runs
  still need a machine session.
- **§8.4 upload ring / Memoryless MSAA, §8.8 MetalFX, §8.9 async transfer,
  §8.10 passthrough DMA** — deferred redesigns that depend on R1/R3/R6.

### Change set 6 (2026-12-08) — review VII, PF/C/G track pass

Working set on `metal4-dev` (uncommitted until the build pass):

- **C-13.** `resource_manager::supported_sample_count` no longer folds a count
  the device rejects up to 4x.  The resolve mosaic and the native pitch are laid
  out from the guest `samples_x`/`samples_y`, so a different host count wrote the
  wrong number of samples into that grid.  The surface now renders at 1x and
  reports the lost antialiasing once per requested count.
- **G-7.** The archive key now carries a hash of the device name and the OS build
  (`kern.osversion`), not only the registry ID and the major version, and every
  `archive-*` file whose key does not match is pruned at start.  Old
  `pipelines/metal/vN` folders are pruned before the pipeline list loads, so a
  layout bump reclaims the superseded set.
- **G-8.** A present release deferred with no composition queued is stamped with
  the published present value and collected as soon as that value is signalled,
  instead of waiting for the next presentation to finish.  Only an entry
  deferred while a composition is queued keeps the shared external hold,
  because that composition's value is not known yet.
- **G-14.** `residency_manager` tracks which queues carry its set (Metal has no
  query), the renderer asserts the present queue carries the RSX set, and the
  presenter asserts its drawable set rides the device's present queue.  Queue
  recovery now moves every alias: a rebuilt present queue also moves the RSX
  manager's set that the composition samples, and a present queue that fell
  back to the RSX queue routes through the RSX recovery so the presenter, the
  present ring and their sets are not left on the dead object.
- **G-15.** The in-place blit staging image is cached by format and extent
  (16 entries, LRU) instead of allocated and made persistent on every use, so a
  per-draw in-place transfer stops churning the residency set.  The cache is
  released from `texture_cache::destroy()`.
- **G-18 (partial).** The macOS CI job's test step now runs with
  `MTL_DEBUG_LAYER=1` and `MTL_SHADER_VALIDATION=1`.  The current MTL tests are
  shader/state logic and create no device, so this is the hook for
  device-creating tests and the capture replay, not coverage of them yet.
- **G-21.** The 4 GiB mirror import is documented as a GPU window, not an access
  check, and a debug build asserts the import aliases the mirror rather than
  copying it.
- **G-22.** Format-table misses are counted (`unknown_surface_formats`,
  `unknown_texture_formats`) in release builds, beside the bounded log line.
- **PF-18.** Decision: keep the whole-frame render graph deferred.  The pass
  graph's prerequisites are PF-5 (one depth-mirror refresh per pass) and PF-17
  (staging before the pass), and neither has landed; the per-pass stats
  (`pass_restarts`, store bytes) are the measurement the decision needs.
- **PF-12 (first item).** `heap_pool::allocate` no longer inserts a zero-length
  free span when an aligned request ends exactly at a span's end, and the fresh
  block's tail span is guarded against the same case.
- **PF-19.** Verified already done: `framebuffer::ensure_scratch_depth` and the
  flip scratch are both padded to 8 texels and keyed on the padded extent.

Also verified in place, with no change needed: C-17 (the typeless-copy failure
is logged once per format pair and the destination is cleared), C-18 (the depth
word plans already route z24s8/z16 through two-byte and split-byte colour
formats), G-9/G-10 (every loss site goes through `note_lost`, which moves the
lifecycle and the flag together), G-11/C-6 (a read-back failure drops the
transaction), G-16 (the compute kernels bound their work by the host-computed
extent and the depth kernels test the extent), and G-20 (the deferred ZCULL list
has its capacity check).

## 5. Deferred (needs its own change and capture)

Section 5 was rewritten on 2026-11-28: every item that used to be listed here
(T2, T3, L5, C13, C2, C17, A1, R1, C14, C29) is implemented and verified by
reading the code, not by memory.  What actually remains:

- **C18** interpreter shadow compare and vertex textures — the interpreter's
  compact arrays are `texture2d<float>`; a shadow fetch needs a `depth2d`
  declaration class, and vertex textures need a vertex-stage fetch path the
  shared GLSL body lacks.
- **F6/R3** the remaining prepare phase — vertex and constant staging still
  happens in `emit_geometry` because the layout is only analysed there.
- **R3 step 2** the prepare/emit reordering — `MTLDrawPrepare.cpp` and
  `MTLDrawEmit.cpp` exist and hold the two halves unchanged; moving the
  vertex/constant staging *before* the pass opens is the part that changes when
  a guest read happens, so it is verified by `pass_restarts` in a run and not
  by a diff.  R8 itself is closed by the file split.
- **§8.4** upload ring, Memoryless MSAA, 8-pixel rounding — the 8-pixel half
  landed for the backend's own scratch depth image
  (`framebuffer::ensure_scratch_depth` pads the allocation to a whole tile and
  keys reuse on the padded extent, which nothing observes).  The clone targets
  still take the guest extent: a surface is copied and sampled by its logical
  size, so padding it needs the logical extent kept beside the allocation in
  `surface_storage_type` first.  The per-slot upload ring and the memoryless
  MSAA images (which need a per-frame "nothing samples this" proof) are open.
  **§8.6** LRU eviction; **§8.8** MetalFX; **§8.9** async transfer; **§8.10**
  passthrough DMA.
- **Release gate debt** — the units split in the R8 passes keep their
  diagnostic *definitions* behind `#if MTL_DEBUG_LOGS`, but the declarations in
  `MTLCapture.h`, `MTLDiagnosticState.h`, `MTLFrameCapture.h` and the two
  histories in `MTLStats.cpp` still name `diagnostic_*`/`probe::` tokens, so
  `.metal4-release-scrub.py apply` is not clean.  Making the tree releasable is
  a separate pass over the declarations, not part of the review's findings.
- **§11** validation runs, **R9** upstream PRs.

---

## 5a. Verification against the review (2026-11-28)

Each row was re-read in the current tree.  `file:line` is the evidence.

| Item | State | Evidence |
|---|---|---|
| F7 | upstream | `#20139` is in the base; `sys_rsx.cpp` lock discipline untouched |
| S1 | done | `MTLCommandRecorder.cpp:2033` encoder barrier; `MTLSurface.cpp:977` texture→buffer edge |
| C4 | done | `MTLBlit.cpp:311-314,328-329` render area spans `dst_x1/dst_y1`, not `w/h` |
| A1 | done | `MTLCommandRecorder.h:44` vector pool; `:1750` grows on demand; `begin_frame` recycles |
| C17 | done | `MTLGSRender.cpp:5205` real pipeline, `:5251` interpreter only on a miss |
| C1 | done | `MTLShader.cpp:37` math-mode enum; integer guards in the shared decompiler (C23) |
| T2 | done | `MTLSurface.cpp:975` format-table swap, `MTLFormats.cpp:388` `be_t` decoders |
| T1 | done | `MTLFormats.cpp:807` A4R4G4B4 swizzle `Alpha,Blue,Green,Red` |
| T4 | done | `MTLTextureCache.cpp:207` image stride, `:517` `row_pitch * image_rows` |
| T5 | done | `MTLBlit.cpp:576` temporary through a copy encoder |
| T3 | done | `MTLSurface.cpp:113-114` mosaic size; `MTLCommandRecorder.cpp:401` resolve kernel |
| T6 | done | `copy_typeless` used at `MTLSurface.cpp:450`, `MTLTextureCache.cpp:1109` |
| C8/C2 | done | `MTLRasterState.cpp:138` unmirrored clamped scissor; scaled extents in `MTLSurfaceState.cpp` |
| C19 | done | `MTLEncoderState.cpp:113-115` viewport always `[0,1]` |
| C27 | done | `MTLProgramPipeline.cpp:224` classifier, `:917` retry, latch reset releases the task |
| C14 | done | `MTLDevice.h:56` generator version; key feeds archive and `shader_cache` |
| L1 | done | `MTLCommandRecorder.cpp:1672` `mark_device_lost` on timeout |
| L2 | done | `shutdown()` returns `bool`; `on_shutdown` leaks instead of freeing |
| L3 | done | `feedback_owner` in `MTLCommandRecorder.cpp:50,1612` |
| L5 | done | `MTLOverlays.cpp:630` reallocates a dirty temp image |
| C20 | done | `MTLTextureCache.h:410`; `MTLSurface.cpp:100` only depth/stencil views |
| C10 | done (unconditional test) | bounds in `mtl_rasteriser_state.x/y` (`MTLGSRender.cpp:6481`), discard at `MTLFragmentProgram.cpp:653`; `[0,1]` when the guest test is off, so no enable bit is needed |
| D1 | done | `MTLConstants.h:89` 48-byte aligned block, `offsetof` assert, `block_ring<T, 48>` |
| A2 | done | label commit at the pass boundary and the 150 µs deadline (`MTLGSRender.cpp:9500`) |
| C26 | done | no `m_compile_mutex`; pool workers call the compiler directly |
| C30 | done | `MTLDevice.cpp:260` maximizes concurrency; pool sized in `on_init` |
| C29 | done | `MTLDevice.cpp:329` session stamp, per-session archive |
| C5 | done | `setPreserveInvariance` + `require_explicit_invariance` (`MTLShader.cpp:281`) |
| C13 | done | `MTLGSRender.cpp:8412-8429` overlapping flush + invalidate; format bitcast |
| C11 | done | `MTLSamplerState.cpp` and `MTLBlit.cpp:134` `setSupportArgumentBuffers(true)` |
| C9 | done | `note_draw_dropped` counts both, overlay + stats line |
| F6 | done | index span and fragment ucode resolved before the pass (`MTLGSRender.cpp:3936-3975`); the vertex arrays' own spans resolved for the largest index the clause names (`:3976-4100`); constants are host copies the register decoder maintains, not guest reads; a section that does not cover whole host pages uses the hash strategy instead of locking its neighbour's page (`texture_cache.cpp:20-42`); restarts are in the stats line |
| R1 | done | `notify_guest_mapping` all page sizes, block imports, `guest_buffer_for` |
| F2/F3/F5 | shared fork | unchanged by this work (tracked upstream) |
| F4 | done | all four waits of the review are off the RSX thread's critical path: `nextDrawable` is the presenter's acquire thread (P1), the output pass and the present run on the present thread (R6), readbacks and labels await only their own commit (A1), and the present-queue back pressure is bounded at 500 ms — past it the oldest queued flip is dropped and counted rather than blocking the flip.  What remains is `begin_frame`'s wait for its own slot, which the frame ring cannot avoid |
| L4 | done | main-thread writes, balanced retain/release, and the published size is now read: a drawable whose texture does not match the applied size is skipped instead of presented at the old extent |
| L6 | done | `MTLDevice.cpp:126` releases device, queue, compiler, serializer, archive |
| L7 | done | empty-heap retirement `MTLResourceManager.cpp:252` |
| T7 | done | stencil plane upload `MTLSurface.cpp:618` |
| T8 | done | `MTLTextureCache.cpp:1236` sRGB view + `GAMMA_CTRL_MASK` clear |
| T9 | done | `MTLSamplerState.cpp:280-284` keeps the LOD range |
| C6 | done | `layout_conflict()` in `samples_open_pass` |
| C18 | partial | alpha kill implemented by the shared body; the five refusal reasons are counted and now printed per reason while the overlay is on (`MTLGSRender.cpp:8447`).  Shadow compare and vertex textures still refuse: both are changes to the shared ubershader (`Program/GLSLInterpreter/*.glsl`) that GL and VK also compile, plus a depth-compare sampler in the argument table, and neither can be validated without a title capture — see §5c |
| C22 | pending | rebase is a branch operation |
| C25 | done | `rsx::mm_flush()` at submit (`MTLCommandRecorder.cpp:1842`) |
| D2 | done (variant-free) | the epilogue writes `gl_SampleMask[0]` from `mtl_rasteriser_state.z` (`MTLFragmentProgram.cpp:660`), fed at `MTLGSRender.cpp:6483`; the review's function-constant variant is not used, so HSR is given up on every draw |
| U1 | done | `MTLUpscaler.cpp:479` `MathModeSafe` |
| O1 | done | overlay pipelines use `pipeline_task_options()` |
| C28 | done | the library state machine is a refcounted `library_slot`; the completion handler captures the `shared_ptr`, and a replaced program's slot releases the library it receives |
| P1 | done | acquire thread; remainder is R6 |
| C12 | done | `ensure` returns instead of aborting; remaining parts documented |
| C31 | done | `MTLGSRender.cpp:8117` clamp |
| T10 | done | `MTLFramebuffer.cpp:205` `TextureType2DMultisample` |
| T11 | done | `MTLSamplerState.cpp:216` shader border fallback |
| C7 | done | single queue + encoder-end barrier, CPU-mapped guard kept |
| D3 | done | `metal_depth_bias_scale` in `MTLEncoderState.cpp:99` |
| D4 | documented | `MTLRasterState.h` states the parity and that expansion is not implemented |
| D5 | done | strip→list under `clause.is_single_draw()` |
| H1 | done | CRLF restored; plain and `--ignore-cr-at-eol` diffs agree |
| H3 | partial | design docs exist under `docs/research/metal4/` |
| H4 | done | dial, mapping, surface and texture tests plus the format round-trip table (`rpcs3/tests/test_rsx_metal4_format_roundtrip.cpp`) |
| R6 | done | `present_frame` commits the scene and queues a `mtl::present_request`; the present worker acquires, composes and presents on its own recorder and heap.  The flip waits for its own composition, not for a drawable: see §5c |
| R8 | done | the four units the review names exist: `MTLDrawPrepare.cpp` (the prepare phase of `end_draw` and its helpers), `MTLDrawEmit.cpp` (encoding the draws and subranges of `emit_geometry`), `MTLPresentFrame.cpp` and `MTLSync.cpp`, plus `MTLFrameResources.h`, `MTLDiagnosticState.h`, `MTLFrameCapture.h/.cpp`, `MTLCapture.h/.cpp`, `MTLFlushQueue.h` and `MTLWindowDiagnostics.h`.  `MTLGSRender.cpp` is 2029 lines, down from 9524.  The reordering that turns the prepare half into R3's prepare is R3 step 2 and stays open there |
| §10 | done (config only) | settings added and read; frames-in-flight is live through `active_frame_slot_count()`; only invariance has a Qt widget |
| §8.6 | done | budget = setting or `recommendedMaxWorkingSetSize`, `memory_load_severity()`, a throttled per-flip reclaim (sections at severe, held objects at moderate) and `currentAllocatedSize` in the stats line |
| R1 timeline | done (ZCULL included) | slot idleness and waits are on the shared event, and the ZCULL gate now accepts `signaled_value() >= end_value`; the feedback count stays as a fallback |
| R2 lifetime | done | one rule: a release is stamped with the value of the commit that is recording and freed when the completion timeline passes it.  The slot lists are gone (`m_deferred`, `quarantine`, `drain_quarantine`); an object retired while no commit is open cannot be named by one already recorded, so it is freed at once |
| R1-window lifetime | done | borrowed imports are retained by the buffer handle and dropped imports are deferred, not released in place; cached label pages leave with a replaced block; the per-page label import prefers a block import created after the remap |
| C27 classifier | done | transient markers decide soft/hard (a plain `error: ` no longer latches), backoff is 50/100/200 ms |
| vm mapping hook | done | one atomic load when no handler is installed; install/clear is ordered against the mapping thread |
| §11 | pending | needs a machine session |

## 5b. Independent audit follow-up (2026-11-28, same session)

A second pass re-read the tree against an external audit.  Each finding below is
resolved, reclassified, or left open with the reason.

| Audit finding | Outcome |
|---|---|
| H1: the staged index would delete the NV47 fixes | Not present in this tree: nothing is staged, the three NV47 files carry the zero-scale default, the H2 offsets and the EXCISE blocks in `HEAD`, and both diffs agree |
| R1-window: released borrowed buffers | Fixed.  `buffer::borrow` retains its import and releases it through the deferred queue; a replaced or evicted block import and any cached label page over it are deferred too, never released in place |
| C27: `error: ` classified every failure as hard, backoff off by one | Fixed.  Transient markers decide the retry; the delay is 50/100/200 ms |
| R3: narrowed barrier was the default | Fixed.  `Conservative Metal Barriers` defaults to on; the narrow producer scope is opt-in until validated |
| C30: stale single-worker documentation | Fixed.  The header states the queue-only ordering and the concurrent-compilation assumption |
| F6: only partly fixed | Confirmed and documented: the index span and fragment ucode are pre-invalidated, the vertex/constant ring fills are not |
| Settings not in the GUI | Open.  Only invariance has a widget; the rest are config-file settings |
| Capture path without a separator | Fixed with a path join; the plist key stays for all builds, capture stays opt-in |
| Label path did not resolve through the block imports | Fixed: `label_buffer` prefers a block import, and a replaced block drops its cached label pages |
| L4: published size never read | Fixed: the presenter skips a drawable whose extent does not match the applied size |
| vm hook cost / race | Fixed: an installed flag gives the empty case one atomic load; install and clear are ordered.  The owner-destruction race is documented (the handler is copied, so the function object itself cannot dangle) |
| C9 wording, R7 log level, R7 debug groups, R8 scope, stale log claims | C9 wording and the log claims are corrected here; the R7 log stays at notice because it is already gated by the diagnostics setting; debug groups stay per pass (a per-draw group allocates a string per draw) |

---

## 5c. R1/R2 and the R8 split (2026-11-28, later passes)

### Landed

| Commit | Change | Verification |
|---|---|---|
| `1901a6367` | R1/R2: objects retire on the completion timeline.  `resource_manager::set_open_commit_value` stamps a release with the value of the commit that opened the frame, `collect_releases(signaled)` frees what the timeline has passed; the recorder publishes at `begin_frame` and collects after each `commit_slot`.  ZCULL's `end_value` replaces the feedback-count gate; the count stays as a fallback for a pre-first-commit query | `-fsyntax-only`, `MTLCommandRecorder.cpp`, `MTLResourceManager.cpp`, `MTLZCULL.cpp` |
| `e5e16f8b6` | per-slot EASU/RCAS `ArgumentTable`s (one table per frame in flight, indexed by `recorder.slot()`), compiler pool size logged at `set_worker_count`, `await_value` fails immediately after device loss | `MTLUpscaler.cpp`, `MTLProgramPipeline.cpp`, `MTLCommandRecorder.cpp` |
| `14ed1ce7c` | R8: `dump_host_image` + host-format size helpers into `MTLFrameCapture.h/.cpp`, registered in `rpcs3/Emu/CMakeLists.txt`.  The old definition was inside `#if MTL_DEBUG_LOGS` while its declaration was unconditional | `MTLFrameCapture.cpp`, `MTLGSRender.cpp` |
| `a7d006f43` | R8: the capture window into `MTLCapture.h/.cpp` — `last_frame()`, `armed()`, `snapshot_end()`, `active()` | `MTLCapture.cpp`, `MTLGSRender.cpp` |
| `af490004a` | R8: black tally + feedback witness; `mtl::capture::feedback_binding` and its four accessors | same |
| `13ef532a8` | R8: tape freeze — `tape_frozen()`, `tape_freeze()` | same |
| `983154103` | R8: the whole pixel tape (slot table, allocator, budgets, `diagnostic_tape_copy`/`_flush`) | `MTLCapture.cpp`, `MTLGSRender.cpp` |
| `559307fe9` | R8: `frame_targets()`/`frame_target_count()`, `freeze_present_armed()`/`freeze_present_hold_frames()` | same |
| `abe65c3d1` | R6: the flip split into `mtl::present_request` + `present_compose` | full build |
| `f6ec238bc` | R6: the present thread, `present_resources`, the presenter mutex, the depth-2 queue and its drain | `-fsyntax-only` |
| `8cc334f88` | §10: the Qt widgets for the ten `metal_*` settings | `-fsyntax-only` (Qt not built here) |
| `1b7d35f39` | F6: the clause is begun before the prepare resolves the index span and the fragment ucode | `-fsyntax-only` |
| `fbe984fc0` | F6: the vertex copy's guest ranges resolved before `open_pass`; host-page-aligned sections only use the lock strategy | `-fsyntax-only` |
| (this pass) | R8: the capture window, arming and watchdog into `MTLCapture.cpp`; the flip into `MTLPresentFrame.cpp`; the flush queue into `MTLFlushQueue.h`; the sync path into `MTLSync.cpp` | `-fsyntax-only`: `MTLCapture.cpp`, `MTLPresentFrame.cpp`, `MTLSync.cpp`, `MTLGSRender.cpp`, `MTLFrameCapture.cpp` |

### Why the capture state moves by reference

Every accessor returns a **reference to state private to `MTLCapture.cpp`**, and
`MTLGSRender.cpp` binds those to the names its diagnostics already used
(`u64& diagnostic_capture_last_frame = mtl::capture::last_frame();`).  One owner
of the state, no call-site churn, and no window in which two copies can disagree.
This is what makes each move a small commit instead of a rename of ~200 sites.

### R6: the present thread

| Piece | Where | Why |
|---|---|---|
| `mtl::present_request` | `MTLPresent.h` | the flip's snapshot: the resolved source, the flip's statistics, the client area it measured, and the diagnostics indices it read before handing over |
| `present_compose` | `MTLGSRender.cpp` | acquire -> upscale -> compose -> present, on the present side's own objects |
| `present_resources` | `MTLFrameResources.h` | the present side's `resource_manager`, `command_recorder`, `frame_output` and `constants_heap`.  Two threads in one ring slot is the race R6 exists to remove |
| `present_worker` / `present_drain` | `MTLGSRender.cpp` | `std::thread` with a depth-2 queue, drained in `on_shutdown` before any teardown path |
| the scene submission | `present_frame` | the scene is committed before the request is queued, so the composition is ordered behind it by queue order alone; no timeline wait crosses the two threads |
| `present_acquire` / `present_submit` | `MTLGSRender.cpp` | the presenter is display state and `update_vsync` runs on the RSX thread; both reach it through one mutex |

The presenter's own acquire thread (P1) is what keeps `nextDrawable` off the RSX
thread; R6 removes the last two things the flip did with the drawable — the
acquire and the output pass — from that thread.

### Landed after the R6 split (2026-11-29)

1. **`MTLCapture.cpp` — the capture cluster.**  The arming policy
   (`arm_window`: the five-window limit, the 1200-frame gap, the press-extends
   rule), the pending-dump flag, the window's `last_frame`/`armed`/`snapshot_end`
   and the present-gap watchdog (thread, start/finish, stamp) are now in the
   capture unit.  The draw path and the flip both call into it, so neither owns
   a copy.  The per-window probe and dump budgets stay with the draw path
   (every reader is there); the arming clears them through
   `mtl::capture::reset_window_budgets()`, which `MTLGSRender.cpp` defines — one
   owner, one entry.
2. **`MTLPresentFrame.cpp` — the flip.**  `get_present_source`, the
   freeze-present arm, `present_frame`, `submit_present_request`,
   `present_worker`, `present_acquire`, `present_submit`, `present_drain`,
   `present_compose` and `post_present` moved verbatim (1359 lines).  The unit
   carries no state: it reads the capture unit through accessors, exactly as
   the draw path does.
3. **`MTLFlushQueue.h` — the shared flush queue.**  `MTLGSRender::flush_queue`
   was defined in the draw unit while the sync path drained it.  The type now
   has its own header, so both units see one definition and the draw unit no
   longer has to be included for the sync code to compile.
4. **`MTLSync.cpp` — the guest's side of the GPU state.**  `on_semaphore_acquire_wait`,
   `sync_label`, `release_GCM_label`, `on_local_task`, `write_barrier` and
   `on_access_violation` moved verbatim.
5. **`MTLDraw.cpp` — the draw path.**  `end_draw`, `emit_geometry` and the 68
   helper definitions only the draw path uses moved verbatim: the draw command
   visitor and its strip/list writers, the per-draw state dump, the draw census,
   the pipeline-state hashes, the literal-provenance and frozen-constant
   instruments, the patch and pixel probes, and the window budgets they spend.
   The frame-lifecycle entry points into that state (`diagnostic_frame_opened`,
   `diagnostic_reset_frame_state`, `diagnostic_census_report`,
   `mtl::capture::reset_window_budgets`) are the only exports; the budgets have
   one owner again, in the unit whose readers they all are.
   That unit is now split the way the review's R8 asks: `MTLDrawPrepare.cpp`
   holds `end_draw` with the 39 helpers only it uses (the pipeline key, the
   census, the patch/pixel probes, the state dump) and `MTLDrawEmit.cpp` holds
   `emit_geometry` with the 24 helpers only it uses (the draw command visitor,
   the strip/list writers, the provenance and frozen-constant instruments).
   The two halves share no helper; the three window counters both touch
   (`diagnostic_capture_index_dumps`, `diagnostic_capture_vertex_dumps` and the
   frame-target table) moved to `MTLWindowDiagnostics.h`.
6. **`MTLWindowDiagnostics.h` — the window state both halves touch.**  The
   sampled-image ledger and its dump budget, the feedback witness accessors and
   `sampled_guest_range` are inline here, because the draw path fills them while
   the frame lifecycle and the capture arming reset them.  The header holds no
   code that either half could own alone; everything else moved with the draw
   path rather than being exported.

`MTLGSRender.cpp` is 2029 lines, down from 9524.  Every moved function is
syntax-checked in its new unit, and each is defined in exactly one TU (checked
by name across the directory).  The same pass closed two behavioural items:
`resource_manager` retires on the commit value alone (R2 — the slot lists,
`quarantine` and `drain_quarantine` are gone, and an object retired with no
commit open is freed at once), and the present queue's back pressure is bounded
(F4 — 500 ms, then the oldest queued flip is dropped and counted, so the flip
can no longer wait on the display indefinitely).  The moved block keeps the release-excision
shape it had in the draw unit: the window arming, the pending flag, the
watchdog, the freeze-present arm, `active()` and the whole pixel tape sit under
`#if MTL_DEBUG_LOGS`, so `apply` deletes them with their call sites.
`.metal4-release-scrub.py check` reports 33 residuals, all in declarations and
comments of units split in earlier passes (`MTLFrameCapture.*`,
`MTLDiagnosticState.h`, `MTLStats.cpp`, `MTLCapture.h`, `MTLPresentFrame.cpp`)
— there are none in `MTLDrawPrepare.cpp`, `MTLDrawEmit.cpp` or
`MTLWindowDiagnostics.h`.  The headers need their diagnostic declarations
marked before a release build can pass the gate; that is separate from R8 and
is recorded in §5.

### Pending after R8

1. **R3 step 2 — the prepare/emit reordering.**  The files are split; what is
   left is moving the vertex/constant staging out of `MTLDrawEmit.cpp` and into
   `MTLDrawPrepare.cpp`, so no guest read happens while an encoder is open.  It
   is not a move: `emit_geometry` resolves `vertex_state` through
   `execute_pipeline_dependencies`, which both updates CPU state and encodes GPU
   work in subdraw order, so hoisting the staging without reordering that work
   needs the dependency update split into its two halves.  Every guest range is
   already pre-invalidated in `end_draw` (F6), so a read cannot fault today; the
   remaining gain is overlap, and `pass_restarts` is the measure.
2. The remaining in-pass CPU work is the vertex/constant ring fill; F6 already
   resolves and invalidates every enabled vertex array's own span before the
   pass opens, so the read is safe and only the restart cost remains.

### Deviations from the review doc

| Review item | What the review asked | What is implemented | Why |
|---|---|---|---|
| R1 | retire on an object's own slot list | retire on the frame's open commit value, with the recording-slot list kept for objects that predate the first commit | the value is already published by `commit_slot`; a per-object list allocates on every retire |
| R2 | remove the slot list outright | kept as an explicit fallback | an object created before the first commit has no value to stamp |
| D2 | sample mask from a function constant, HSR kept | mask from `mtl_rasteriser_state.z`, HSR given up per draw | no generated-shader variant is needed, and no MSL is compiled in this work |
| C10 | discard behind an enable bit | unconditional discard with `[0,1]` bounds when the guest test is off | one pipeline shape instead of two |
| C18 | implement shadow compare and vertex textures | refusal + per-reason counter | the interpreter body is shared with GL/VK; adding `depth2d` and a vertex fetch path changes two backends and cannot be validated here |
| F6 | move the whole prepare phase | index span and fragment ucode pre-invalidated; vertex/constant fills stay in `emit_geometry` | they are the R3 prepare split, which needs the R8 draw units first |
| R6 | present thread with a depth-2 queue, `nextDrawable` off the RSX thread | present thread with a depth-2 queue and its own recorder/heap/output ring (`present_resources`); the flip still waits for its own composition before retiring the frame | the overlay manager and the texture cache are RSX-thread state that the composition reads, so overlapping frames would race on them; the wait is on the composition and not on a drawable, and the blocking `nextDrawable` is already the presenter's own acquire thread (P1) |
| §10 | Qt widgets for every `metal_*` setting | ten widgets in the GPU advanced page, each with a tooltip and hidden off Apple; the legacy fast-math box is kept | — |
| R3 | narrow barrier scope as the default | conservative barriers default on, narrow scope opt-in | the narrow producer scope is unvalidated |

---

## 6. Log

| Date | Change | Build | Tests |
|---|---|---|---|
| 2026-11-27 | file created; S1/D1/T1/T4/C19/C8/C27/C30/C11/C1 implemented (`49553cd6e`) | `build-tests`, arm64 Release: clean | `rpcs3_test`: 690/690, 2 disabled; `.metal4-release-scrub.py check`: clean |
| 2026-11-27 | C13 pre-flush in the guest-memory present fallback (`b3075bc6a`) | `build-tests`, arm64 Release: clean | `rpcs3_test`: 690/690, 2 disabled; `.metal4-release-scrub.py check`: clean |
| 2026-11-27 | T5 in-place blit staging (`cc7157d43`); full remediation plan created | `build-tests`, arm64 Release: clean | `rpcs3_test`: 690/690, 2 disabled; `.metal4-release-scrub.py check`: clean |
| 2026-11-28 | the review's local findings (`1045f29be`) | not built in this session (user asked for no full build) | `-fsyntax-only` over 38 Metal/shared TUs: clean |
| 2026-11-28 | C28 slot, frames-in-flight reader, §8.6 reclaim, per-file audit fixes (this pass) | not built (same instruction) | `-fsyntax-only` over every touched TU: clean |
| 2026-11-28 | R1/R2 retirement on the completion timeline, ZCULL gate, per-slot FSR tables, device-loss fast fail (`1901a6367`, `e5e16f8b6`) | not built (same instruction) | `-fsyntax-only`: `MTLCommandRecorder`, `MTLResourceManager`, `MTLZCULL`, `MTLUpscaler`, `MTLProgramPipeline` |
| 2026-11-28 | R8 units: capture readback, window, witness, tape freeze (`14ed1ce7c`, `a7d006f43`, `af490004a`, `13ef532a8`) | not built (same instruction) | `-fsyntax-only`: `MTLFrameCapture.cpp`, `MTLCapture.cpp`, `MTLGSRender.cpp` |
| 2026-11-28 | R6: `present_request` + `present_compose` split (`abe65c3d1`) | full build, arm64: clean | `-fsyntax-only` |
| 2026-11-28 | R6: the present thread, `present_resources`, the presenter mutex, the composition wait (`f6ec238bc`) | not built | `-fsyntax-only`: `MTLGSRender.cpp`, `MTLCommandRecorder.cpp`, `MTLPresenter.cpp`, `MTLUpscaler.cpp`, `MTLFrameCapture.cpp` |
| 2026-11-29 | 10: the Qt widgets (`8cc334f88`); F6: the draw clause begun before the prepare (`1b7d35f39`); F6: vertex ranges resolved before the pass and the host-page rule (`fbe984fc0`); C18: the refusal breakdown in the overlay | not built (instruction: no builds) | `-fsyntax-only`: `MTLGSRender.cpp`, `texture_cache.cpp` |
| 2026-11-29 | R8: capture window/arming/watchdog into `MTLCapture.cpp`; the flip into `MTLPresentFrame.cpp`; `MTLFlushQueue.h`; the sync path into `MTLSync.cpp` | not built (instruction: no builds) | `-fsyntax-only`: `MTLCapture.cpp`, `MTLPresentFrame.cpp`, `MTLSync.cpp`, `MTLGSRender.cpp`, `MTLFrameCapture.cpp`; one definition per moved symbol |
| 2026-12-08 | review VII PF/C/G pass: C-13, G-7, G-8, G-14 (with queue-recovery moves), G-15, G-18, G-21, G-22, PF-12 (zero-length spans); PF-18 decision recorded | not built in this session (user deferred build and scrub) | pending: `ninja rpcs3_test`, `MTL*` tests, `.metal4-release-scrub.py check\|parity` |

### Notes from this pass

- **Rebase fallout fixed in passing.** `MTLProgramPipeline` still named
  `rsx::shader_loading_dialog`, which upstream renamed to
  `shader_loading_dialog_native`; the file did not compile until the two
  declarations were updated. This was present before the change set and is not
  a review finding.
- **S1 cost.** Every reuse of the shared compute encoder now emits an
  encoder-scope edge. Uploads in one encoder serialise, which is the review's
  documented cost; the alternative (tracked resource edges) is redesign R3.
- **C19 evidence.** `RSXVertexPrologue.glsl` takes the fallback
  `apply_zclip_xform`, whose own comment says the value is "the final depth
  that should be stored in the Z buffer"; the viewport must therefore stay
  `[0, 1]`. The guest clip range is still captured for the state dump.
- **Tests updated, not deleted.** The scissor test asserted the mirror and was
  inverted; a clamping case was added. The A4R4G4B4 table row and the
  `blend_values` size/offset assertions moved with the code.
- **C13 cost.** The flush only runs on the fallback path (no surface or cached
  texture covers the display range), so it does not add a readback to the
  common present. When it does run, it waits for the copies with
  `flush_for_readback()` before the CPU read, exactly as the VK path waits on
  its command buffer. `invalidate_range(read)` runs even when nothing was
  flushed, so a stale section cannot survive into the next frame.
- **Next measurement.** Run the Demon's Souls capture with the same probe
  configuration (`MTL_PROBE_FRAME_COUNT` raised for a ~5 s window) and compare
  `classify-present.py` against the `ds24e` baseline (`stable 125 / absent 78 /
  floor-white 22 / flash 7 / blur-left 0`). The seam is still expected to
  survive: T5 is not in this change set.

