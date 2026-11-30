# RPCS3 Metal 4 Backend — Review Part 3

| | |
|---|---|
| Version | 1.0 (2026-11-30) |
| Branch / range | `metal4-dev`, `9cf743a0f..d37976786` (11 commits) |
| Inputs | `METAL4-HANDOFF-2026-11-30.md`, Part 2 (N1–N52), the code at `d37976786` |
| Method | Static review only. Nothing was built or run. Every finding marked CONFIRMED was re-read in the code at HEAD; SUSPECTED means the defect is real in code but its runtime effect is inferred. |

---

## 1. Summary

1. **The Demon's Souls black screen has no single proven cause from static analysis.** The `uint`→`int` fix in `d37976786` is correct and compiles (the `BORDER_*_BIT` constants are emitted as `#define X <int>`), so the three failing fragment programs from the handoff log should now build. Something else is still blanking the frame. Section 2 ranks the candidates. It separates defects that **entered in this commit range** (the regression window) from older defects that were already present when the game last rendered. It also lists five cheap runs that tell them apart.
2. **The top regression-window candidates:**
   - **R3-1:** the F6 index scan reads big-endian guest indices as host-endian and issues huge or wrapping read invalidations on every indexed draw.
   - **R3-4:** `flush_old_contents` emits a barrier on a compute encoder that a nested render pass or clear has already ended. Undefined behaviour in Metal 4; a command-buffer error discards the whole frame's RSX work, which matches "audio, input and FPS fine, picture black".
   - **R3-2 and R3-3:** the WIP prepare/emit split. Emit reads live registers and live ring buffers that prepare has already moved past.
3. **The remediation is less complete than the handoff claims.** The handoff says 45 of 52 Part 2 items are closed. Re-checking each one gives 32 done correctly, 8 done but buggy, 8 partial and 4 not done (the blocked N16, N22, N40, N42).
4. **The batch introduced new confirmed bugs:**
   - The Metal fragment interpreter never gets `_METAL_INTERPRETER`, so the N19 border emulation and the N21 alpha-kill are compiled out on Metal.
   - Depth↔32-bit-colour typeless copies are now refused.
   - The N4 variant bits don't invalidate the program-cache hint.
   - N28 applies the index base twice.
   - The shared `texture_cache.cpp` change alters protection strategy for Vulkan and GL.
5. **Older bugs that are still live and affect output:**
   - `RSX_SHADER_CONTROL_LOGIC_OP` and upstream `F16_FRAMEBUFFER` are both `0x1000`, so every FP16 32-bit-export draw is compiled as a logic-op draw.
   - The scratch depth image leaks into colour-only passes.
   - The present format conversion has an unbarriered texture→buffer→texture race.

Counts: 6 High in the regression window (R3-1 to R3-6), 3 older High (R3-10 to R3-12), plus Medium and Low items. Exact fixes are listed per finding, and section 7 orders them.

---

## 2. Demon's Souls black screen

### 2.1 What the evidence says

From handoff §5:
- The game boots; audio, controller input and FPS all work, but the window is entirely black.
- The F12 screenshot is also black.
- Before `d37976786` the log showed three `bitfieldExtract` fragment compile failures (fp 4, 6, 8). The interpreter fragment GLSL also failed to compile.
- The log showed `as_uint` errors in the depth-pack MSL kernel, which have since been fixed.
- There were zero N5/N6 refusal strings.

Two things follow:
- **The source image is already black before presentation.** F12 copies the flip source on the RSX command buffer, before the present thread or the drawable is involved. The present thread, drawable acquire and compose are therefore unlikely to be the cause.
- **The symptom is whole-frame, not per-draw.** Three failed programs can't blank every draw for the whole session once the interpreter compiles. The remaining cause either kills all RSX GPU work for the frame (a command-buffer error), or corrupts every target or every draw.

### 2.2 Cleared during this review

| Suspect | Why it is not the cause |
|---|---|
| `d37976786` fix itself | Correct: `_test_bit` → `bitfieldExtract(uint, int, int)` with `#define` int literals (`GLSLCommon.cpp:19`). |
| New N4 bits 0x2000 / 0x4000 | No collision: the guest word is masked to `0xCE \| USES_KIL` at `RSXGraphEngine.cpp:1241`. The cache compares `ctrl` in full (`ProgramStateCache.cpp:420,634`). |
| N4 depth-bounds values | `MTLDrawEmit.cpp:762-776` writes the block for every draw; `capture_depth_bounds` returns `{0,1}` when the test is off. The GLSL layout matches. |
| `draw_dropped` latch | Reset per draw (`MTLDrawPrepare.cpp:3021`). |
| Interpreter instruction-block caches | Cleared at every `begin_frame` (`MTLGSRender.cpp:735-736`). The rings only rotate there. |
| Interpreter `output_count` | `min(4, mrt_buffers_count)` (`MTLShaderInterpreter.cpp:753`). It is never 0 for a colour pass. |
| Failed compiles persisting across runs | None. The archive stores only successful pipelines; the shader cache stores ucode, not SPIR-V. |
| N25 ZCULL gate | Stricter than before, with a generation fallback. It cannot latch "skip every draw". |
| F3 typeless refusal | Real bug (R3-6), but `copy_typeless` always logs `has no bit-preserving route` on refusal, and the logged run had 0 hits. |
| R2 commit-value retirement | `m_open_commit_value` is only zero before the first frame and after shutdown. Each recorder owns its own `SharedEvent` (`MTLCommandRecorder.cpp:66`). See R3-9 for the pre-first-frame gap. |

### 2.3 Ranked candidates

"Window" means the defect entered in `9cf743a0f..d37976786`. "Old" means it predates the last build where the game rendered (`f6ec238bc` era). Old defects can still contribute, but they can't be the regression on their own.

| Rank | ID | Window? | Mechanism to whole-frame black | Confidence |
|---|---|---|---|---|
| 1 | R3-4 | Yes (`6afa59eb3`) | A call on an ended `MTL4::ComputeCommandEncoder`. If the command buffer faults, the GPU drops the frame's RSX work. The present command buffer is separate, so HUD and FPS still work. | Code CONFIRMED, effect SUSPECTED |
| 2 | R3-1 | Yes (`c4d129a69` / `7a70e129a`) | Every indexed draw read-invalidates MB-to-GB spans, possibly wrapped. With Write Color Buffers on, that flushes every framebuffer section in range mid-pass, on every draw. A wrapped range reaches `invalidate_range_impl_base`, which only `AUDIT`s validity. | Code CONFIRMED, effect SUSPECTED |
| 3 | R3-2, R3-3 | Yes (`7a70e129a`, WIP) | In multi-subdraw clauses, earlier subdraws get the last subdraw's attribute offsets, or a retired ring buffer, so geometry is garbage or offscreen. | CONFIRMED; whole-frame only if DS batches heavily |
| 4 | R3-9 | Yes (`f1cfb0ce9`) | Staging used by uploads or blits recorded before the first `begin_frame` is freed immediately. A texture cached that way stays corrupt for the session. | SUSPECTED |
| 5 | R3-10 | Old (`4a5d30354` + upstream `906493bc1`) | FP16 HDR targets are compiled as logic-op: clamped to [0,1] and quantized to 8 bits, so low-luminance HDR becomes 0 before tonemapping. The interpreter refuses these draws, so in Hybrid they stay skipped until the real pipeline is ready. | Code CONFIRMED |
| 6 | R3-11 | Old (`5aab4e4fe`) | After one attachment-less draw, the stale scratch depth is attached to colour-only passes. A size or sample mismatch gives a null `open_pass` and the draw is dropped; otherwise the colour draws are depth-tested against DontCare depth. | Code CONFIRMED |
| 7 | R3-12 | Old (moved in `ba26cfff3`) | The present format-convert copies race inside one compute encoder, which blacks both the screen and F12, but only when the source format differs from the display format. | Code CONFIRMED |
| 8 | R3-13 | Old (`4ff3feb5c`) | The interpreter writes the raw guest sample mask even when MSAA is off. A guest mask of 0 makes every interpreter-covered draw vanish. | SUSPECTED |

### 2.4 Five runs that discriminate (allowed under handoff §6)

All five are config or env toggles, plus one local revert. None needs the Vulkan/GL backends.

1. **Log greps on the current build.** Run before anything else:
   ```
   grep -nE "SPIR-V compilation failed|library creation failed|program cache returned no pipeline|interpreter fragment GLSL" RPCS3.log
   grep -nE "feedback|command buffer.*(error|fault)|MTL4CommitFeedback|device loss|could not open|pass could not" RPCS3.log
   grep -nE "has no bit-preserving route|framebufferless pass image" RPCS3.log
   ```
   - Any commit-feedback error points at R3-4 or R3-11.
   - A new compile failure means the shader path is still broken; use the level-5 pre-compile dump from `MTLProgramPipeline.cpp:~1302`.
2. **`MTL_DEBUG_LAYER=1 MTL_SHADER_VALIDATION=1`** (Metal API validation). This turns R3-4 (ended encoder) and R3-11 (attachment size or sample mismatch) into named asserts at the exact call.
3. **Write Color Buffers = false.** If the picture returns, R3-1's flush storm, or the N2 swap round trip, is involved.
4. **Shader mode = Recompiler (synchronous), interpreter off.** If the picture returns, the cause is on the interpreter side (R3-5, R3-13, R3-10 refusals). If it stays black, the cause is in the draw, surface or submit path.
5. **`git revert --no-commit 7a70e129a`** in the main checkout (no worktree), rebuild, run, then `git restore`. This isolates R3-2, R3-3 and R3-1, since the prepare phase lives there.

Optional: `MTL_PROBE=5` prints the "present format" line. `fmt 0x46` (RGBA8Unorm) means the R3-12 convert path is live.

---

## 3. Findings — regression window (new in `9cf743a0f..d37976786`)

### R3-1 · High · CONFIRMED — F6 index scan reads big-endian indices as host-endian

`MTLDrawPrepare.cpp:1826-1847`, `:1915-1924`

```cpp
u16 narrow = 0;
std::memcpy(&narrow, data + element * 2, 2);   // guest big-endian
value = narrow;
...
std::memcpy(&value, data + element * 4, 4);
...
const u64 length = std::min<u64>(static_cast<u64>(stride) * last_index, 0xFFFFFFFFull);
m_frame_resources->textures.invalidate_range(..., address_range32::start_length(address, static_cast<u32>(length)), invalidation_cause::read);
```

- **Endianness:** `raw_index_buffer` is guest memory. The rest of this file reads it with `be_t` (`strip_uses_max_index`, `widen_index_array`). Here a u16 index 1 reads as 256, and a u32 index 1 as 16 777 216. The span becomes MB for u16, and clamps to ~4 GB for u32, where `start_length` wraps (`Utilities/address_range.h:84`).
- **Restart handling:** the test is `value == umax`. A u16 `0xFFFF` restart is counted as vertex 65535, and the configured `restart_index()` is ignored.
- **Immediate draws:** immediate indexed draws use host-endian u32 indices, but the block reads them with `index_type()`.
- **Span length:** `stride * last_index` is one vertex short.
- **Subdraw state:** only subdraw 0's vertex base and array offsets are used.
- **Fix:**
  - Read with `be_t<u16>` / `be_t<u32>`, or host u32 when `draw_call.is_immediate_draw`.
  - Skip `restart_index_enabled() && value == (restart_index() & type_mask)`.
  - `length = stride * last_index + get_vertex_type_size_on_host(type, size)`, inclusive.
  - Clamp `length` to `0x1'0000'0000 - address`, and skip the invalidation when the range is not `valid()`.
  - Per subdraw, use the subdraw's own snapshot of base and offsets.

### R3-2 · High · CONFIRMED — vertex layout fill reads the last subdraw's array offsets

`MTLDrawEmit.cpp:1418` → `Core/RSXDrawCommands.cpp:369`

```cpp
const u32 local_address = (REGS(m_ctx)->vertex_arrays_info[attrib.index].offset() & 0x7fffffff);
offset_in_block[attrib.index] = persistent_offset + (local_address - block->base_offset);
```

- `prepare_draw_phase` runs every subdraw's dependency barriers first, including `NV4097_SET_VERTEX_DATA_ARRAY_OFFSET`.
- Emit then fills the layout from live registers, which hold the last subdraw's offsets, against the per-subdraw `block->base_offset` snapshot. The u32 subtraction can underflow.
- **Fix:** build the 16×2 layout array in `prepare_draw_phase`, store it in `prepared_subdraw`, and have emit `memcpy` it. Alternatively, snapshot the 16 `vertex_arrays_info` offsets per subdraw and restore them before the fill.

### R3-3 · High · CONFIRMED — ring growth mid-clause leaves earlier subdraws on a retired buffer

`MTLDrawEmit.cpp:2010-2011`, `:2388`

```cpp
binds.vertex_persistent_stream = frame.constants.persistent_stream().resource_id();
const MTL::GPUAddress index_address = frame.constants.index_ring().address() + input.index_offset;
```

- `stream_ring::alloc` and `byte_ring::alloc` swap `m_buffer` on growth (`MTLConstants.cpp:122-147`, `:204-215`).
- Prepare allocates for all subdraws before any emit. If subdraw k grows a ring, subdraws 0..k-1 hold offsets into the old buffer, but emit binds the new one.
- This is likelier for trivially-instanced clauses, because prepare uploads all N subdraws although only subdraw 0 is drawn (R3-14).
- **Fix:** record `MTL::ResourceID` for both streams and the index `GPUAddress` per subdraw at allocation time. Retired buffers live until the next `begin_frame`.

### R3-4 · High · CONFIRMED — barrier on an ended compute encoder in `flush_old_contents`

`MTLSurface.cpp:422` (`encoder = cmd.open_compute()`), `:480` (`scaled_typeless_copy`), `:503-509` (`initialize_memory`), `:515` (`emit_content_barrier(encoder, ...)`).

- `scaled_typeless_copy` runs `scale_image`, which opens a render pass and ends the open compute encoder.
- The refused-cover path calls `initialize_memory`, which may clear through a render pass, so it can end the encoder too.
- The cached `encoder` is then dangling when `emit_content_barrier` uses it. In Metal 4 that is a validation error, or undefined behaviour without the layer.
- `load_background` already handles this with `encoder = nullptr` after its scale.
- **Fix:** after `scaled_typeless_copy` and after `initialize_memory`, set `encoder = nullptr`. Before `:515`, emit the barrier through `cmd.open_compute()` again, or through a recorder helper that takes no encoder pointer.

### R3-5 · High · CONFIRMED — `_METAL_INTERPRETER` is defined in the vertex interpreter, not the fragment one

`MTLShaderInterpreter.cpp:88-93` (inside `build_vertex_glsl`); `build_fragment_glsl` (`:133-200`) never emits it.

- **What depends on it:** every `#ifdef _METAL_INTERPRETER` block is in `FragmentInterpreter.glsl` (lines 123, 133, 455, 470, 529, 544, 1066).
- **Effect on Metal:** the N19 border emulation and the N21/C18 deferred alpha-kill are compiled out, so alpha-tested geometry draws as opaque quads whenever the interpreter covers it.
- **Fix:** move `out << "#define _METAL_INTERPRETER 1\n\n";` to right after `decompiler.emitInterpreterPrelude(out);` at `:170`, and remove it from the vertex builder.

### R3-6 · High · CONFIRMED — depth↔32-bit colour typeless copies are refused

`MTLFormats.cpp:814-827`, reached from `MTLCommandRecorder.cpp:1281` and `:1432-1433`.

```cpp
op = typeless_shuffle::none;
return layout.group == 2;
```

- Modes 0 and 1 (z24s8 ↔ BGRA8, RGBA8, R32F) have a group-4 colour side, so `can_copy_typeless` is false for the classic depth-read-as-ARGB8 alias (shadow, SSAO, DoF). This is a regression from the parent commit.
- **Fix:**
  - Pass `mode` into the planner.
  - For modes 0 and 1 with a plain group-4 colour side, return `true` with `op = none`, since the kernel already writes 32-bit words.
  - Keep the 16-bit requirement only for modes 2 and 3.

### R3-7 · Medium-High · CONFIRMED — shared `texture_cache.cpp` change affects Vulkan and GL (`c4d129a69`)

`Common/texture_cache.cpp:27-39`, `:64`

```cpp
if (memory_range.length() < min_lockable_data_size || !covers_host_pages(memory_range))
    protection_strat = section_protection_strategy::hash;
```

- On x86 with 4 KB pages, most read-only texture sections are not page-aligned, so they move to hash protection.
- **Cost:** a full-range hash on every lookup.
- **Behaviour:** CPU writes no longer fault, so stale samplers survive until another invalidation.
- **Fix:** gate it to backends that need it. Use `utils::get_page_size() > 4096 && !covers_host_pages(...)`, or better a texture-cache trait that only the Metal cache sets.

### R3-8 · Medium · CONFIRMED — N4 variant bits don't invalidate the cache hint

`MTLDrawPrepare.cpp:2400-2419`. `search_fragment_program` returns the hinted program without comparing keys (`ProgramStateCache.h:282-286`). The hint is only invalidated on `fragment_program_dirty`, and `DEPTH_BOUNDS_*` / `ANTI_ALIASING_CONTROL` raise only draw-state groups (`rsx_methods.cpp:720-748`).

- **Effect:** toggling the test reuses the previous variant. The bounds test can go missing, or an unneeded discard keeps running and costs HSR.
- **Fix:** keep `m_last_emulation_bits`. When `fragment_key.ctrl & (DEPTH_BOUNDS_EMULATION | SAMPLE_MASK_EMULATION)` differs, call `cache_hint.invalidate(rsx::fragment_program_dirty)`.

### R3-9 · Medium · SUSPECTED — releases before the first frame retire immediately

`MTLResourceManager.cpp:877-886`. The old per-slot fallback is gone.

- `next_buffer()` can open a command buffer without `begin_frame`, and `scaled_image_from_memory` (`MTLGSRender.cpp:~1965`) doesn't call `open_frame()`.
- A staging buffer released by such work is freed while an uncommitted buffer still references it.
- **Fix:** call `m_resources->set_open_commit_value(m_completion_sequence + 1)` in `command_recorder::init`, so zero only occurs after shutdown.

### R3-14 · Medium · CONFIRMED — the prepare phase runs after `open_pass`, and over-prepares instanced clauses

`MTLDrawPrepare.cpp:2838` (`open_pass`) vs `:3148` (prepare).

- The comment says prepare runs "before any encoder opens", but the guest reads (constant barriers, vertex copy) still happen with the pass open.
- Trivially-instanced draws prepare all N passes but encode only subdraw 0 (`:3155`), which feeds R3-3.
- **Fix:** move the call before `open_pass` (after F6). For `is_trivial_instanced_draw && supports_hw_instanced_rendering`, prepare only subdraw 0.

### R3-15 · Medium · CONFIRMED — "no vertex inputs" discards subdraws that were already prepared

`MTLDrawPrepare.cpp:1553-1567` calls `m_prepared_subdraws.clear()`, so subdraws 0..k-1 that the old emit loop would have drawn disappear.

- **Fix:** don't clear. Run the remaining dependencies, `break`, and keep the vector.

### R3-16 · Medium · CONFIRMED — transform-constant fallback reads live registers

`MTLDrawPrepare.cpp:1673-1677`, `MTLDrawEmit.cpp:785-808`.

- The fallback path (`transform_constants_valid` false, ring moved, or dirty) runs `fill_vertex_program_constants_data` from live registers, which hold the last subdraw's file.
- **Fix:** carry a per-subdraw index to the latest capture forward, and always fill from it when `pass_count() > 1`.

### R3-17 · Medium · CONFIRMED — N28 applies the index base twice

- **Where:**
  - `convert_strip_to_list` (~`MTLDrawPrepare.cpp:590-650`) adds `index_base` to each index;
  - `:852-858` then sets `index_rebase = true` and `vertex_index_offset = index_base`;
  - `:1599-1604` rebases again.
- **Effect:** strips with a non-zero base read the wrong vertex window.
- **Fix:** either emit raw indices and keep the rebase, or keep the baked indices with `index_rebase = false; vertex_index_offset = 0`.

### R3-18 · Medium · CONFIRMED — N5 pre-check overpromises, and memory can be initialised twice

- **Where:** `MTLSurface.cpp:394`: `covered = cmd.can_copy_typeless(...) || can_scale_typeless(source)`. `can_scale_typeless` is `m_blitter && source && !m_depth`; it doesn't check that the format route exists.
- **Effect:**
  - A pre-check pass followed by a refused copy goes through the N5 recovery path, so `initialize_memory` runs at `:506`.
  - If `!newest_tag`, it runs again at `:524`.
- **Fix:**
  - Make `can_scale_typeless(source)` require `same_format || cmd.can_copy_typeless(temp_region, dst_region)`.
  - Guard the init with one `initialised` flag.

### R3-19 · Medium · CONFIRMED — N14 still doesn't unresolve before every draw

`RSXGraphEngine.cpp:811-816` returns before calling `on_framebuffer_bound` when context and config are unchanged, so the moved loop only runs on the `ignore_change` path.

- **Fix:** run the `write_barrier` / unresolve loop over bound targets at draw begin in `MTLDrawPrepare`, before `open_pass`, as `VKDraw.cpp` does.

### R3-20 · Medium · CONFIRMED (process) — the WIP commit is on the shared branch

`7a70e129a` is titled "(WIP)", and R3-1, R3-2, R3-3, R3-14, R3-15 and R3-16 all live in it.

- **Fix:** gate the prepare phase behind a setting until it passes the test plan, or finish it (all six fixes above) before the next `release/metal4` squash.

### Low (window)

| ID | Where | Issue | Fix |
|---|---|---|---|
| R3-21 | `MTLDrawPrepare.cpp:1636-1648` | The volatile-ring drop doesn't call `note_draw_dropped` (N29 partial). | Add the call. |
| R3-22 | `MTLDrawPrepare.cpp:2478-2493` | The N20 2 s wait busy-spins on `yield()`. | Use a condition variable, or `atomic::wait` on the link status. |
| R3-23 | `MTLFormats.cpp:290-298` | `host_texel_size(Depth32Float)` returns 2 (N9 side effect); only tests use it. | Return 4. |
| R3-24 | `MTLTextureCache.cpp:1202-1218` | The N6 fallback comment claims a class check and a clear that the code doesn't do. | Add the clear for format-class mismatches, or reword. |
| R3-25 | `FragmentInterpreter.glsl`, `RSXRenderBackend.h` | CRLF→LF conversion of upstream files (~2,400 churn lines) makes every rebase conflict, contradicting N50. | Restore CRLF; add `.gitattributes eol=crlf` for those paths. |
| R3-26 | `MTLPresentFrame.cpp:1100-1123` (`4ecf5a1e9`) | The refusal breakdown prints every frame while refusals continue, isn't EXCISE-fenced, and trips the release scrub. | Print inside the 1 Hz stats deadline, inside an EXCISE fence. |
| R3-27 | Qt page (`6d32e008c`) | "Metal Present Thread" is marked dynamic but only read in `on_init`. The math-mode combo stays live while "Disable fast math" forces Safe. The depth-bias spin box uses step 1.0 over a 0–16 range. | Make the setting non-dynamic; grey out the combo; `setSingleStep(0.05)`. |
| R3-28 | `MTLSurface.cpp:1313` | The N11 scaled branch lacks `m_depth \|\|` (the unscaled branch at `:1177` has it). | Mirror the unscaled condition. |
| R3-29 | N48 sweep | The `.tmp` sweep can delete a concurrent instance's in-progress archive. | Only sweep files whose PID stamp is not a live process. |

---

## 4. Findings — older defects still live

### R3-10 · High · CONFIRMED — `LOGIC_OP` and `F16_FRAMEBUFFER` share bit `0x1000`

`gcm_enums.h:459` (`RSX_SHADER_CONTROL_LOGIC_OP = 0x1000`, from `4a5d30354`) and `:473` (`F16_FRAMEBUFFER = 0x1000`, upstream `906493bc1`, merged 2026-11-12).

- **When it triggers:** `RSXGraphEngine.cpp:1296-1302` sets the bit for every 32-bit-export draw to a `w16z16y16x16` surface when shader precision isn't low, which is the default.
- **What Metal does with it:**
  - It enables `ROP_logic_op` (`MTLFragmentProgram.cpp:413`).
  - It declares the `frag_src_N` inputs and the blend push block (`:225`, `:283`).
  - It binds `blend_values` (`MTLDrawEmit.cpp:1475`, `:2052`).
  - The interpreter refuses the draw (`MTLShaderInterpreter.cpp:719-723`).
- **Output effect:** `_logic_op_quantize` clamps to [0,1] and rounds to 1/255 (`RSXFragmentPrologue.glsl:227-230`). With a non-COPY op left in the register, the output is that op; CLEAR gives black.
- **Fix:**
  - Move `LOGIC_OP` to `0x00000100`, which is free; `0x800` through `0x80000000` are all taken, and the guest mask at `:1241` is `0xCE`.
  - Add `static_assert`s that the Metal-private bits don't overlap upstream bits.
  - Bump `MTL_GENERATOR_VERSION` and clear `shaders_cache/metal`.

### R3-11 · High · CONFIRMED — scratch depth survives `framebuffer::reset()`

`MTLFramebuffer.cpp:87-97` (`reset()` never clears `m_scratch_depth`) and `:359-368` (`else if (m_scratch_depth)` attaches it to any pass without guest depth). `valid()`, `empty_pass()` and `current_key()` also test only the pointer (`MTLFramebuffer.h:55-56`, `.cpp:77`).

- **Effect:** after one attachment-less draw (ZCULL-only, for example), colour-only passes get a depth attachment with the old size and sample count. That is either an invalid descriptor (null `open_pass`, draw dropped) or a depth test against DontCare depth.
- **Fix:**
  - Add `bool m_use_scratch`. Set it only in `bind()`'s no-attachment branch, and clear it in `reset()`.
  - Gate `open_pass`, `valid()`, `empty_pass()` and `current_key()` on it.

### R3-12 · High · CONFIRMED — present format convert races inside one compute encoder

`MTLPresentFrame.cpp:276-285`: `copyFromTexture(tex → staging)` then `copyFromBuffer(staging → convert)` in one `MTL4::ComputeCommandEncoder` with no barrier between them. Metal 4 doesn't track hazards inside an encoder (`open_copy_encoder`'s own comment, `MTLCommandRecorder.cpp:2406-2415`).

- **When it runs:** whenever the source format differs from the display format (an `a8b8g8r8` surface → RGBA8 vs a BGRA8 display).
- **Effect:** both the compose and F12 read `m_flip_convert`, so both show zeros or stale data.
- **Fix:**
  - Insert `encoder->barrierAfterEncoderStages(MTL::StageBlit, MTL::StageBlit, MTL4::VisibilityOptionDevice)` between the two copies.
  - Better: drop the staging round trip and sample through `tex->newTextureView(expected_format)`. The surfaces now carry `PixelFormatView` (`7a70e129a`).

### R3-13 · Medium · SUSPECTED — interpreter writes the raw sample mask with MSAA off

`FragmentInterpreter.glsl:1058` writes `gl_SampleMask[0] = int(mtl_rasteriser_state.z)` unconditionally. `MTLDrawEmit.cpp:774` stores `draw_state.multisample.sample_mask` whether or not MSAA is enabled. The compiled path is gated (`MTLDrawPrepare.cpp:2405`); the interpreter isn't.

- **Effect:** a title that writes AA control as `enable=0, mask=0` loses every interpreter-covered draw.
- **Fix:**
  - Emit `(msaa_enabled && surface_antialias() != center_1_sample) ? sample_mask : 0xFFFFFFFFu`.
  - Use the same condition for `SAMPLE_MASK_EMULATION`.

### Other older items

| ID | Sev | Where | Issue | Fix |
|---|---|---|---|---|
| R3-30 | Med | `MTLPresentFrame.cpp:508-512` | The CPU fallback upload memcpys big-endian ARGB into BGRA8 without a swap (Vulkan reads `be_t<u32>`). | Swap per 32-bit word (per u16 for FP16), or run `recorder.swap_bytes` before the copy. |
| R3-31 | Med | `MTLCommandRecorder.cpp:2567-2570` | `sync_label` clears every label of the slot, including ones still staged in the open buffer, so a later NV406E acquire passes early. | For the current slot, erase only the first `committed_label_count` entries. |
| R3-32 | Med | `MTLFragmentProgram.cpp:676-697` | The depth-bounds test compares fragment z. RSX/`EXT_depth_bounds_test` compares the **stored** depth. | Design item: snapshot depth to R32F when bounds are enabled and sample it, or document it as a known deviation. |
| R3-33 | Med | `MTLSamplerState.cpp:229-237` | Border S/T bits are set for cube maps, whose direction vectors fall outside [0,1], so half the cube shows the border colour. | Skip `border_axis_mask` for `texture.cubemap()`. |
| R3-34 | Low | `MTLOverlays.cpp:374` | A 128-byte copy from a 112-byte `output_config` reads past the stack object. | Copy into a zeroed 128-byte block. |
| R3-35 | Low | `MTLPresentFrame.cpp:1062` | `capture_end_frame` runs before the present-thread wait, so GPU captures miss the compose. | Move it after the `m_present_idle` wait. |
| R3-36 | Low | `MTLPresent.cpp:427` | The screenshot copies `w*h*4` from an RGBA16F source. | Use the recorded pitch, or convert to BGRA8 first. |
| R3-37 | Low | `MTLPresenter.cpp:355,362` | `update_vsync` touches `NSView` / `CAMetalLayer` off the main thread (N42). | Dispatch to the main queue. |
| R3-38 | Low | `MTLPresentFrame.cpp:1138-1150` | The flip waits unboundedly for the compose. If `present_compose` throws, the RSX thread hangs. The present-side source lifetime also depends on this wait. | Wrap the compose in try/catch and always publish. Assert the wait, or stamp source releases on the present timeline. |
| R3-39 | Perf | `MTLSurface.cpp:101`, `MTLTextureCache.h:419` | `7a70e129a` adds `PixelFormatView` to every colour surface and sRGB-twinned texture, which disables lossless compression on Apple GPUs unless the view is only an sRGB↔linear swap. | Check Apple's compatible-view rules; keep the flag only where a non-sRGB reinterpretation is needed. |

---

## 5. Part 2 remediation — verified status

The handoff claims 45 of 52 closed. The re-check:

| Verdict | Count | IDs |
|---|---|---|
| Done, correct | 32 | N1, N2, N3, N7, N8, N10, N13, N15, N17, N18, N23, N24, N25, N26, N27, N30, N31, N32, N33, N34, N35, N36, N37, N38, N39, N41, N43, N44, N45, N47, N49, N51 (N26 stalls mid-frame at 16 buffers; perf only) |
| Done, buggy | 8 | N4 (R3-8, R3-13), N5 (R3-4, R3-18), N6 (R3-24), N9 (R3-23), N19 / N21 (R3-5), N28 (R3-17), N20 (R3-22) |
| Partial | 8 | N11 (R3-28), N12 (depth stays on the host grid; `g_section_blitter` is thread_local, so a non-RSX-thread flush falls back silently), N14 (R3-19), N29 (R3-21), N46 (device "fatal" used as a stand-in; no `is_overallocated()`), N48 (R3-29), N50 (R3-25), N52 |
| Not done | 4 | N16, N22, N40, N42 (blocked, as the handoff says) |

The table lists N7 as correct (`min(uint(scaled) + uint(fract(scaled) >= 0.5f), 0x00FFFFFF)`), but the typeless *route* into it is now refused by R3-6, so depth↔colour aliasing is still broken end to end.

---

## 6. Improvement opportunities

These are ordered by value against cost. None is required to fix the black screen.

1. **Finish or fence the prepare/emit split.** Prepare should own everything emit consumes: the layout array, the ring resource IDs and addresses, the constant captures, the index range. Emit should read only the `prepared_subdraw`. That makes the split testable, and it is what Vulkan's `VKDraw` effectively does with its per-subdraw upload info.
2. **Validation in CI and dev runs.** `MTL_DEBUG_LAYER=1` would have caught R3-4, R3-11 and R3-12 at the call site. Add a debug-config switch that turns it on, and a smoke test that renders one frame of a trace with validation on.
3. **One owner for control bits.** Move the Metal-private `RSX_SHADER_CONTROL_*` bits into a separate `metal_shader_control` word on the draw's program key, so an upstream merge can never collide again (R3-10). If they must stay in `ctrl`, add `static_assert`s for every pairwise overlap.
4. **Hazards in the presentation path.** Replace the staging convert with texture views (R3-12). Move the present path onto its own `MTL4CommandQueue`, ordered by `wait(event, value)` on the RSX timeline (N40). Call `waitForDrawable` just before the present commit, not at acquire. Pace with `CAMetalDisplayLink.preferredFrameLatency` instead of the prefetch thread and its 2 ms timeout. With 3 frames in flight and `maximumDrawableCount = 3`, the prefetch leaves the pool one short.
5. **Retire the WCB flush storm risk.** Any range the backend read-invalidates should be clamped to the guest window and checked with `valid()` in one helper, so a bad span (R3-1) can't reach the shared cache.
6. **Interpreter coverage.** Logic op, programmable blending, depth compare and MSAA ROP are the refusals that leave Hybrid draws uncovered. Logic op is cheap to support in the interpreter body, since the GLSL already exists in `RSXFragmentPrologue.glsl`. Fixing R3-10 also removes the false logic-op refusals on every FP16 draw.
7. **Residency.** Call `requestResidency()` on the persistent set after adding large heaps, which avoids first-use paging stalls. Keep `layer.residencySet` attached to the queue (already correct).
8. **Upstream hygiene.** Revert the CRLF churn (R3-25) and gate the shared `texture_cache.cpp` change (R3-7). Keep shared-code diffs additive and behind backend traits, so the eventual upstream PR is reviewable.

---

## 7. Fix plan (ordered)

| Step | Items | Why first |
|---|---|---|
| 1 | Discriminating runs in §2.4 (log greps, Metal validation, WCB off, recompiler-only, revert `7a70e129a`) | Picks among R3-1, R3-2, R3-3, R3-4 and R3-11 in one evening, with no code. |
| 2 | R3-4 (dangling encoder), R3-11 (scratch flag), R3-12 (convert barrier) | Small, isolated, and each can blank a whole frame or a whole pass. |
| 3 | R3-1 (F6 endianness and range clamp) | Every indexed draw is affected. |
| 4 | R3-2, R3-3, R3-14, R3-15, R3-16, or fence `7a70e129a` | Closes the WIP split. |
| 5 | R3-10 (move `LOGIC_OP`), R3-5 (`_METAL_INTERPRETER`), R3-13 (mask gate) | Shader correctness; affects HDR and interpreter-covered output. |
| 6 | R3-6 (typeless group 4), R3-18, R3-8 | Restores depth-as-colour aliasing and variant correctness. |
| 7 | R3-7, R3-9, R3-17, R3-19, R3-30, R3-31 | Shared-code gate, lifetime gap, rebase, unresolve, CPU present upload, label sync. |
| 8 | Lows (R3-21 … R3-39), then the blocked N16 / N22 / N40 / N42 | Hygiene and perf; unblocks the release scrub. |

After step 2 and again after step 4, re-run the handoff's greps and take an F12 capture. If the picture comes back with "blocks and rectangles", the Part 2 §2 surface-inheritance path (N5/N6, now with R3-6) is next.
