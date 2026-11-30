# RPCS3 native Metal 4 backend: review, part 2 (the remediation commits)

**Version:** 2.0, 2026-11-30.
**Code under review:** `/Users/aa77982/PersonalWS/rpcs3`, branch `metal4-dev`, the 20 commits from `359bb8445` to `f6ec238bc` on top of the part 1 doc commit `5149149de`. That is 240 files, +17,617/−6,680 lines, most of it in `rpcs3/Emu/RSX/MTL/`.
**Part 1:** `docs/research/review/METAL4-BACKEND-REVIEW.md`. IDs such as C*, T*, L*, A*, D* and R* refer to part 1. New findings in this document are **N1–N52**.
**Method:**
- Static reading only; nothing was compiled or run.
- Every line number is at `f6ec238bc`.
- The Vulkan backend (`rpcs3/Emu/RSX/VK/`) is the reference for intended behaviour.
- Confidence labels:
  - **verified:** I read the code path and the failure follows from it.
  - **derived:** the code is verified, but the user-visible effect is inferred.
  - **needs confirmation:** it depends on Metal driver behaviour or on a runtime fact that static reading can't settle. The text says what would settle it.

**Reported problem:** after the first remediation commits, Demon's Souls shows "everything as blocks and rectangles" once in game.

---

## Contents

1. Summary
2. The Demon's Souls regression
3. Findings by area
   - 3.1 Surface inheritance and typeless copies (T6)
   - 3.2 Guest byte order (T2)
   - 3.3 MSAA sample mosaic (T3)
   - 3.4 Blits (T5)
   - 3.5 Shaders, interpreter and pipeline cache
   - 3.6 Submission, synchronisation and object lifetime
   - 3.7 Guest-memory imports (R1)
   - 3.8 Presentation (R6, L4)
   - 3.9 Memory pressure, depth bias and the pipeline archive
   - 3.10 Hacks, workarounds, debug code and process
4. Verified as correct
5. Commit-by-commit status
6. Fix plan, in order
7. Workflow trace: where the new findings sit

---

## 1. Summary

**The Demon's Souls regression most likely comes from the T6 surface-inheritance rewrite in `d864d7978`, not from the command-recorder rewrite.** That reverses part 2 draft 1, which ranked the recorder first.

- **The recorder is sound.** I traced the recorder's slot lifecycle in full (section 2.2):
  - The allocator is reset only after the slot's *last* completion value has signalled.
  - Mid-frame commits reuse the allocator without a reset.
  - The per-slot rings reset only in `begin_frame`, after that wait.
  - Label staging is reused only after a wait.
- **The new inheritance code fails in a way that matches the symptom (N5).** It refuses any copy whose source and destination rectangles differ in size, including copies between identical formats. Even when the copy is refused, it marks the new surface as holding the old surface's data.
- **What the refused surface shows.** It keeps uninitialised placement-heap memory: tiles of whatever image last used those pages. That looks like blocks and rectangles.
- **What the old code did instead.** Before `d864d7978`, the same path always issued a raw `copyFromTexture` (section 2.3). The result was imperfect, but the surface held real image data. The texture-cache equivalent (N6) produces stale sampled textures through the same kind of refusal.

**Totals.**

| Severity | Count | IDs |
|---|---|---|
| High | 13 | N1, N2, N5, N6, N7, N12, N20, N24, N25, N31, N36, N37, N38 |
| Medium | 25 | N3, N4, N8–N11, N13–N16, N19, N21–N23, N27–N29, N32–N34, N39–N41, N46, N48 (N13 is close to high) |
| Low | 14 | N17, N18, N26, N30, N35, N42–N45, N47, N49–N52 |

Section 3.10 also lists hacks, debug code left in shipping paths, and process problems.

**Fix first** (the full order with effort is in section 6):

1. N5 and N6: stop marking a refused inheritance copy as done, and restore the size- and texel-width-changing copy routes. This is the regression fix.
2. N7: the depth-to-colour kernel packs depth 1.0 to 0.
3. N1 and N2: byte-order consistency between upload, write-back and flush.
4. N31: the R1 per-block import code never runs, because of a `u32` cast of 4 GiB.
5. N36, N37 and N38: the present thread can hang the RSX thread, leaks a ring buffer on every overflow, and shows stale overlay images.
6. N24 and N25: R2 leaks the whole backend at shutdown, and the ZCULL gate can open before the query's work is committed.
7. N20: interpreter-only mode compiles the full shader synchronously on every pipeline miss.
8. N12: texture-cache readback and surface load at resolution scales other than 100%, or with host MSAA off.

---

## 2. The Demon's Souls regression

### 2.1 Two classes of cause

When boxes and rectangles replace the world, there are two classes of cause:

1. **Geometry or constants are wrong.** Vertices, indices or transform constants are read from the wrong bytes, so triangles collapse or stretch.
2. **Surface or texture contents are wrong.** The geometry is right, but surfaces sample uninitialised or misplaced memory. On untracked placement heaps, uninitialised memory shows tiles of earlier images.

**Class 2 is now the leading explanation**, given what section 2.2 clears and what section 2.3 finds.

### 2.2 Suspects cleared by reading the code

| Change | Commit | Why it can't produce the symptom |
|---|---|---|
| C8: the scissor is no longer mirrored | `359bb8445` | `scale_offset` is filled with `flip_y = false` (`MTLGSRender.cpp:5668`), as in VK. Metal's viewport `{0, H, W, −H}` (`MTLRasterState.cpp:127-136`) puts NDC y = −1 on row 0, as VK's positive viewport does. VK doesn't mirror its scissor either |
| C19: the viewport depth is always [0, 1] | `359bb8445` | Metal always uses the fp32 fallback z transform (`MTLVertexProgram.cpp:283`). VK on devices without unrestricted depth range uses the same range (`VKGSRender.cpp:1347-1356`) |
| D1, T1, T4, S1, C1 | `359bb8445` | D1 changes only block addresses, T1 only one format, and T4 leaves 2D unchanged. S1 adds ordering. Relaxed math (C1) is stricter than Fast |
| C31: index count clamp | `d864d7978` | Clamps only past the end of the index buffer, after an underflow check (`MTLGSRender.cpp:7352`) |
| T11: border colour in the shader | `d864d7978` | Bits 29–31 don't collide with anything: format features occupy bits 25–28 (`TextureUtils.h:140-143`, `RSXGraphEngine.cpp:1499`). The `TIU_slot` layout matches GLSL `sampler_info` (`program_util.h:17-25`, `RSXDefines2.glsl:4-12`). Vertex samplers never get the override. A clamped transform skips the override (`MTLGSRender.cpp:4215-4229`, `:6307-6333`) |
| C5: invariance | `d864d7978`, `3192fffaa` | `require_explicit_invariance` plus `setPreserveInvariance(true)`. Correct, and behind a setting |
| T9, T10 | `d864d7978` | Correct (section 4) |
| **The recorder rewrite (A1, A2, L1–L3)** | `d864d7978` | Traced in full at `MTLCommandRecorder.cpp:1650-1965`:<br>• `begin_frame` waits for `slot.completion_value`, which is the slot's *last* commit (`commit_slot` sets it on every commit, `:2407-2409`).<br>• `recycle_slot` resets the allocator only after that wait (`:1804-1821`).<br>• Mid-frame commits (`commit_open_buffer`, `:1823-1872`) end the open buffer and take the next one from the same allocator without resetting it, which is what Metal 4 allows.<br>• Rings reset in `on_frame_begin` and `constants.begin_frame` after the wait.<br>• Label staging is reused only after `flush_for_readback` has waited (`:1938-1940`, `:2088-2103`).<br>• Argument tables are rewritten within a frame, which is safe because Metal 4 snapshots table bindings at encode time.<br>No path resets anything early |
| R8 moves | `4cd762a30` … `871ea138c` | Pure moves (section 4) |
| NV47 `nv0039`, `nv3089`, `nv308a` (2,900 lines) | `60819dbd1` | `git show -w` is empty: the changes are line endings only (H1 restore) |
| Shared `GLSLCommon.cpp` in `3192fffaa` | `3192fffaa` | Reformatting only |

### 2.3 Ranked suspects

**1. N5: T6 inheritance refuses a copy, then marks the surface as written** (`d864d7978`). Confidence: verified (code); derived (that Demon's Souls hits it).

- **Before** (`d864d7978^:MTLSurface.cpp`, `flush_old_contents`):
  - Every valid source got `encoder->copyFromTexture(src, …, src extent, target, dst origin)`, then `newest_tag = source->last_use_tag; copied = true;`.
  - When formats or sizes didn't match, the result was a raw bit copy of the source extent. It was wrong in detail, but the surface held real image data.
- **After** (`MTLSurface.cpp:448-454`):
  ```cpp
  copied = cmd.copy_typeless(cmd, src_region, dst_region) || copied;
  optimize_copy = optimize_copy && !covers;
  newest_tag = source->last_use_tag;
  ```
  `copy_typeless` (`MTLCommandRecorder.cpp:960-1110`) returns false in these cases:
  - Same format but a different rectangle size: `"a same-format copy between different-sized regions is not a copy"` (`:992-996`).
  - Two colour formats with different texel sizes, or different rectangle sizes: `"typeless copy between colour formats %u and %u has no bit-preserving route"` (`:1011-1016`).
  - Any depth ↔ depth pair with different formats: `"typeless copy between depth formats … has no bit-preserving route"`.
  - A depth ↔ colour pair whose sizes don't describe the same bytes: `"a depth/colour typeless copy does not describe the same guest bytes"`.
- **The refusal is then hidden.** `newest_tag` and `stencil_init_flags` are taken anyway, and `on_write_copy(newest_tag, …)` (`:473`) records the inheritance as done.
- **The background is skipped too.** The pre-check at `:345-375` clears `erase_bkgnd` and skips `initialize_memory` whenever a source rectangle covers the target, before anyone knows the copy will be refused.
- **The result:** an uninitialised surface marked valid. It is sampled, blended onto and presented with heap garbage, which looks like blocks of old images.
- **Routine triggers:**
  - `get_transferable_region` scales the source width by the ratio of the two bytes-per-pixel values, so a 32-bit target over an old 16-bit or 64-bit surface gets a different source width.
  - Surfaces created under different resolution-scaling configs.
  - An MSAA source with a single-sample target, after `to_samples` (`:330-337`, `:418-420`).
  - z16 ↔ z24s8 aliasing.
- **How to confirm without a build:** search `RPCS3.log` for the four messages above. Any hit in the broken scene confirms N5. Each refusal is logged on every copy, so a hit is unmistakable.

**2. N6: texture-cache typeless copies refuse different texel widths** (`d864d7978`). Confidence: verified (code).

- The old code converted between texel widths: `convert_w = src_w * src_texel / dst_texel` and a 256-byte-aligned buffer round trip.
- The new call site (`MTLTextureCache.cpp:1072-1110`) calls `copy_typeless`, which refuses that case. The result is ignored (`cmd.copy_typeless(cmd, src_region, dst_region); continue;`).
- The pooled temporary therefore keeps whatever an earlier user left in it. A render target sampled under a narrower or wider texture format (A8R8G8B8 as R5G6B5, G8B8 or DEPTH16) samples stale tiles.

**3. N12 (MSAA and resolution-scale size mismatches) and T5 in-place blits (`f52939820`).**

- N12 matters only when host MSAA is off and the guest uses AA, or when the resolution scale isn't 100%. Section 3.3 has the details.
- T5 in-place blits used to do nothing and now run. Any error in the source rectangle's coordinate space now writes wrong rectangles; N3 is one such error.

**4. The T2 byte-order set (N1, N2, N11).** These produce wrong colours and depth, not wrong shapes. They become a whole-frame problem only when rendered surfaces go round trip through guest memory.

**5. The recorder.** Cleared (section 2.2).

### 2.4 How to confirm and fix

1. **Log check (no build).** Search `RPCS3.log` from the broken scene for:
   - `is not a copy`
   - `has no bit-preserving route`
   - `does not describe the same guest bytes`
2. **One-line runtime split (one build).** In `MTLSurface.cpp:448`, temporarily restore the old raw copy when `copy_typeless` refuses:
   ```cpp
   if (!cmd.copy_typeless(cmd, src_region, dst_region))
   {
       // TEMPORARY bisect aid: pre-d864d7978 behaviour
       const MTL::Size extent = MTL::Size::Make(std::min(src.width(), dst.width()), std::min(src.height(), dst.height()), 1);
       cmd.open_compute()->copyFromTexture(src_region.image, 0, 0, MTL::Origin::Make(src.x1, src.y1, 0), extent,
           dst_region.image, 0, 0, MTL::Origin::Make(dst.x1, dst.y1, 0));
   }
   copied = true;
   ```
   If the blocks disappear, N5 is the cause. This is *not* the fix: a raw cross-format copy is illegal under API validation.
3. **The real fix** is in section 3.1 (N5 and N6).
4. **If the log shows no refusals,** fall back to the bisect order: builds `f52939820`, `d864d7978` and `3192fffaa`. Then capture one broken frame with "Metal GPU Capture Frame" and check whether the vertex positions are right.

---

## 3. Findings by area

Each finding gives severity, confidence, location, what is wrong with a concrete scenario, and the fix.

### 3.1 Surface inheritance and typeless copies (T6)

#### N5. A refused inheritance copy leaves the surface uninitialised but marks it written
*H · verified · `d864d7978` · `MTLSurface.cpp:345-375`, `:425-475`.* Mechanism and triggers are in section 2.3.

**Fix.**

1. **Only a successful copy counts.**
   ```cpp
   // MTLSurface.cpp, flush_old_contents, inside the copy loop
   const bool ok = cmd.copy_typeless(cmd, src_region, dst_region) ||
       scaled_typeless_copy(cmd, *source, src, dst);           // step 3

   if (!ok)
   {
       refused_cover |= covers;
       continue;
   }

   if (covers)
   {
       stencil_init_flags = source->stencil_init_flags;
   }

   copied = true;
   optimize_copy = optimize_copy && !covers;
   newest_tag = source->last_use_tag;
   ```
   Move the existing `stencil_init_flags` assignment from `:428-433` into this block.
2. **The background test must use the same predicate.** Add `bool command_recorder::can_copy_typeless(const typeless_region&, const typeless_region&) const`. It runs the same checks as `copy_typeless` without encoding anything.
   - In the pre-check at `:358-361`, count a covering source only when `can_copy_typeless(...) || can_scale_typeless(...)`.
   - After the loop, if `refused_cover` is set and nothing else covered the target, call `initialize_memory(cmd, rsx::surface_access::memory_write)` *before* `on_write_copy`. In practice that means doing the predicate pass first.
3. **Add the scaled typeless route VK has** (`VKRenderTargets.cpp:1060-1123`, which calls `hw_blitter.scale_image(... typeless_info)` for every inheritance).
   - Metal already has the shader-based scaler `blitter::scale_image(cmd, texture* src, texture* dst, areai src_area, areai dst_area, bool interpolate, const rsx::typeless_xfer& xfer)` (`MTLBlit.h:90-91`).
   - Plumb a `blitter*` into `surface` (set it from `surface_cache` when a surface is created).
   - Implement `scaled_typeless_copy` like this:
     - If the formats are equal and only the sizes differ, call `scale_image(source, this, src, dst, false, {})`.
     - If the formats differ, first `copy_typeless` into a temporary of the *source's* size in the destination format. The texture cache's `get_typeless_helper`-style pool works for this. Then scale that temporary into the target.
     - Depth ↔ depth with different formats goes through the existing depth ↔ colour kernel to a temporary in R32Uint, then colour ↔ depth into the target.
4. **Rate-limit the refusal logs.** Use one line per (source format, destination format, reason) per session. As written, they flood the log every frame.

#### N6. Texture-cache typeless copies between texel widths regressed to "refuse, keep stale temporary"
*H · verified · `d864d7978` · `MTLTextureCache.cpp:1072-1110`; refusal at `MTLCommandRecorder.cpp:1011-1016`.*

- **What's wrong:**
  - The colour ↔ colour route requires `src_texel == dst_texel && src_w == dst_w && src_h == dst_h`.
  - After the shared code's `coordinate_transform`, a 4-byte source viewed as a 2-byte texture has `src_w ≈ dst_w / 2`, so the copy is refused.
  - The call site ignores the result, so the temporary isn't written.
- **Fix:**
  - Accept equal byte rows. In the colour branch, replace the refusal condition with `src_w * src_texel != dst_w * dst_texel || src_h != dst_h`.
  - Copy the source extent into the staging buffer at `align(src_w * src_texel, 256)` bytes per row, then copy `dst_w × dst_h` out of it at the same pitch. That is the pre-T6 algorithm.
  - Have the call site check the result. On failure, fall back to `blitter::scale_image` for formats of the same class. Otherwise clear the temporary and log once.

#### N7. The depth-to-colour kernel packs depth 1.0 (far plane) to 0
*H · verified · `d864d7978` · `MTLCommandRecorder.cpp:256-265` (kernel `rsx_depth_to_pack`, mode 0).*

```metal
depth24 = uint(clamp(v, 0.0f, 1.0f) * 16777215.0f + 0.5f);
((device uint*)(packed + pack_offset))[gid.x] = (depth24 << 8) | s;
```

- **Why it's wrong:**
  - 16777215 is 2^24 − 1. In fp32 the spacing above 2^23 is 1.0, so `16777215.0 + 0.5` is a tie, which rounds to even: 16777216.
  - `uint(16777216) << 8` overflows to `0`.
  - The CPU encoder in the same commit documents this overflow and avoids it with f64 and a clamp (`MTLFormats.cpp:433-442`).
- **Scenario:** a z24s8 buffer read through a BGRA8 alias (depth of field, fog, SSAO) sees the sky, cleared to 1.0, at depth 0, the near plane. On a colour → depth round trip, the far plane becomes 0 and later LESS or LEQUAL tests reject everything.
- **Fix** (VK's `f32_to_unorm24` from `ShuffleBytes.glsl`, plus a clamp):
  ```metal
  const float scaled = clamp(v, 0.0f, 1.0f) * 16777215.0f;
  depth24 = min(uint(scaled) + uint(fract(scaled) >= 0.5f), 0x00FFFFFFu);
  ```
  - Compile the swap and convert libraries with `MathModeSafe` (`MTLCommandRecorder.cpp:126-131`, `:339-344`). Otherwise `float(depth24) / 16777215.0f` in the reverse kernel can turn into a reciprocal multiply that doesn't round-trip 1.0 exactly.
  - Add a test that runs a CPU mirror of both kernels on 0.0, 0.5, 1.0 and `nextafter(1.0, 0)`.

#### N8. `depth_format_of` defaults non-surface depth textures to `z24s8_uint`
*M · verified · `MTLTextureCache.cpp:1080-1091`.*

- **What's wrong:** uploaded DEPTH16 textures (`Depth16Unorm`) and DEPTH16_FLOAT textures (`Depth32Float`) are described as `z24s8_uint`.
  - The kernel then reads a 16-bit plane as float.
  - `copy_typeless` issues a stencil `copyFromTexture` on a texture that has no stencil, with `bytesPerRow = align(w, 256)`. That is below `2w` for `w > 128`, so it's a Metal API violation.
  - DEPTH24_D8_FLOAT textures get mode 0 instead of 1.
- **Fix:**
  - Derive the format from the section's gcm format: `get_depth_texture_decode_format(gcm_format, out)` already exists (`MTLTextureCache.cpp:743-745`).
  - In `copy_typeless`, assert that the pixel format fits the mode: modes 0 and 1 need `Depth32Float_Stencil8`, mode 2 needs `Depth16Unorm`, and mode 3 needs `Depth32Float`.
  - Copy stencil only when the format is `Depth32Float_Stencil8`.

#### N9. `get_texel_size(Depth32Float)` returns 4, but the guest `z16_float` texel is 2
*M · verified · `MTLFormats.cpp:274`.*

- **What's wrong:** `d864d7978` redefined `get_texel_size` as the guest grid and changed `D32FS8` from 8 to 4 to match. It missed `Depth32Float`, which this backend uses only for `z16_float`. VK returns 2 (`VKFormats.cpp:325-327`).
- **Effect:** the `coordinate_transform` conversion at `MTLTextureCache.cpp:1032`, `:1042` and `:1054-1058` halves or doubles x and width for z16_float sections.
- **Fix:** return 2 for `PixelFormatDepth32Float` in `get_texel_size`, and keep `depth_plane_texel_size` at 4. Update `test_rsx_metal4_state.cpp:2291`. Either use `host_texel_size` somewhere or delete it; only tests call it.

#### N10. Typeless colour copies treat host bit patterns as guest bit patterns
*M · verified (code), derived (effect) · `MTLCommandRecorder.cpp:1018-1042`.*

- **4-byte formats:** VK shuffles 16-bit halves for BGRA8 ↔ RG16F/RG16Unorm (`cs_shuffle_32_16`, `VKTexture.cpp:494-523`). Metal copies raw bytes, so R and G are swapped.
- **Packed 16-bit formats:** `B5G6R5Unorm`, `BGR5A1Unorm` and `A1BGR5Unorm` store their fields permuted relative to the guest. That's why `permute_r5g6b5` and `x1r5g5b5_to_host` exist. A raw D16 ↔ R5G6B5 or R5G6B5 ↔ RG8 copy is therefore not bit-preserving in guest terms.
- **Fix:**
  - Add a `mode` to the existing swap kernel library: `shuffle_32_16` (swap 16-bit halves) and `r5g6b5_host_to_guest` / `guest_to_host`.
  - Run the matching mode on the staging buffer between the two copies.
  - Refuse any pair that has no defined shuffle.

### 3.2 Guest byte order (T2)

#### N1. Depth and stencil textures uploaded from guest memory are byte-swapped twice
*H · verified · `d864d7978`.*

- **What's wrong:**
  - `decode_depth_plane` and `decode_stencil_plane` (`MTLFormats.cpp:370-420`) now read `be_t<u32>` and `be_t<u16>`. That's right for `surface::load_background`, which reads the guest window (`MTLSurface.cpp:588`, `:618`).
  - The texture upload path calls them on a staging buffer that the shared uploader already swapped, because Metal's caps set `supports_byteswap = false` (`MTLTextureCache.cpp:131-136`, `:473`, `:497`; `TextureUtils.cpp:1034-1037`, `:1186`).
- **Effect:** every `DEPTH24_D8` and `DEPTH16` texture uploaded from memory decodes to wrong depth. Stencil takes the top depth byte.
- **Fix:**
  ```cpp
  // MTLFormats.h
  enum class source_order { guest_big_endian, host_native };
  void decode_depth_plane(void* dst, const void* src, u32 width, u32 height, u32 src_pitch,
      u32 src_bpp, rsx::surface_depth_format2 format, source_order order);
  void decode_stencil_plane(void* dst, const void* src, u32 width, u32 height, u32 src_pitch,
      u32 src_bpp, u32 dst_pitch, source_order order);

  // MTLFormats.cpp, inside both loops
  const u32 word = src_bpp == 4
      ? (order == source_order::guest_big_endian
          ? static_cast<u32>(read_from_ptr_unsafe<be_t<u32>>(src_row, x * 4))
          : read_from_ptr_unsafe<u32>(src_row, x * 4))
      : (order == source_order::guest_big_endian
          ? static_cast<u32>(read_from_ptr_unsafe<be_t<u16>>(src_row, x * 2))
          : read_from_ptr_unsafe<u16>(src_row, x * 2));

  // MTLSurface.cpp:588, :618   -> source_order::guest_big_endian
  // MTLTextureCache.cpp:473, :497 -> source_order::host_native
  ```
- **Test:** push a known guest z24s8 word through `upload_texture_subresource` with Metal's caps, then `decode_depth_plane(host_native)`, and compare the result with the expected depth. The existing tests flipped both encode and decode together, so they can't catch this.

#### N2. Upload and write-back swap, the texture-cache flush doesn't
*H · verified (paths), derived (titles hit) · `d864d7978`, `f64b1291a`.*

- **What's wrong:**
  - `load_background` swaps (`MTLSurface.cpp:675-676`), and so does `write_to_memory` (`:978-985`).
  - The texture-cache raw flush in `copy_texture` (`MTLTextureCache.cpp:897-915`) does not.
  - `f64b1291a` sets `pack_unpack_swap_bytes` (`MTLTextureCache.h:196-201`), but nothing reads it. In VK that flag is what makes the flush swap (`VKTextureCache.cpp:100-151`).
- **Effect:** a colour surface that is flushed, then reloaded, comes back with reversed channels. CPU and SPU readers see little-endian words.
- **Fix** (after the raw `copyFromTexture`, `MTLTextureCache.cpp:915`):
  ```cpp
  if (pack_unpack_swap_bytes)
  {
      if (const u32 element_size = guest_endian_element_size(rsx::get_format_block_size_in_bytes(gcm_format)))
      {
          emit_barrier(encoder, barrier_spec{ MTL::StageBlit, MTL::StageDispatch, MTL4::VisibilityOptionDevice, false });
          cmd.swap_bytes(encoder, m_staging->value(), dst_offset, static_cast<u64>(rsx_pitch) * transfer_height, element_size);
      }
  }
  ```
  - Assert that `dst_offset` and the length are multiples of `element_size`. `swap_bytes` silently drops tail bytes (`MTLCommandRecorder.cpp:168-181`).
  - Leave out the depth and packed-16 branches, which already encode big-endian.
  - Add a round-trip test: guest A8R8G8B8 → `load_background` → flush → compare bytes.

#### N11. The scaled readback in `write_to_memory` never swaps
*M · verified · `MTLSurface.cpp:1091-1113`, the "Scaled colour" branch. A scaled `z16_uint` depth surface also takes it.*

- **What's wrong:** T2 added the swap only to the unscaled branch (`:976-985`). At any resolution scale other than 100%, the guest receives little-endian words.
- **Fix:** after `resample_plane_row`, swap each row in place when `m_depth || rsx::get_compatible_gcm_format(color_format).second`:
  ```cpp
  if (element_size == 4) for (u32 x = 0; x < guest_w; ++x) { auto* p = row + x * 4; *reinterpret_cast<u32*>(p) = utils::bswap(*reinterpret_cast<u32*>(p)); }
  else if (element_size == 2) for (u32 x = 0; x < guest_w * (bpp / 2); ++x) { auto* p = row + x * 2; *reinterpret_cast<u16*>(p) = utils::bswap(*reinterpret_cast<u16*>(p)); }
  ```
  `write_to_memory` is currently reachable only through `surface_store::write_to_dma_buffers`, which has no callers. Fix it anyway, or delete the function.

### 3.3 MSAA sample mosaic (T3)

**What is correct.** The sample → texel mapping matches VK for 2x (2×1) and 4x (2×2) in both directions. Neither backend sets custom sample positions. Depth unresolve writes `[[depth(any)]]` per sample, and stencil export uses always / replace / 0xff. Section 4 has the full list. The problems are in sizing and in state flags.

**A fact several findings depend on.** `surface::samples()` is the *host* sample count (`MTLSurface.h:40`, `return sample_count()`). `samples_x` and `samples_y` are always the guest values (`set_aa_mode`, `surface_utils.h:285-306`). With host MSAA off (anti-aliasing level anything but Auto, `MTLSurface.cpp:71-73`), the image is pixel-sized even when the guest surface is 2x or 4x. VK has the same layout and handles it by scaling.

#### N12. Texture-cache readback and surface load ignore size mismatches (resolution scale, host MSAA off)
*H · verified · `MTLTextureCache.cpp:652-661`, `:679-915`; `MTLSurface.cpp:560-566`, `:702-718`.*

- **Readback:**
  - `readback_width` is scaled by `samples_x` only when `surf->samples() > 1`, which is the host count.
  - The copy reads `transfer_width × transfer_height` straight from the source image. Nothing compares it with the image's size.
- **What breaks:**
  - **Resolution scale other than 100%:** the copy takes the top-left crop of the scaled image. This predates T3.
  - **Host MSAA off with guest 2x or 4x:** only W texels per row are written into a 2W-wide guest row. The CPU sees the left half, unduplicated, and the rest stays stale.
  - **Load background:** it copies `target_w × target_h` at `sourceBytesPerRow = rsx_pitch`. Above 100% scale, `bytesPerRow < width * bpp`, which violates Metal's copy rules and over-reads the guest range. With host MSAA off, the left half of each mosaic row is squeezed into the pixel image.
- **VK reference:**
  - Readback: `transfer_width *= samples_x` unconditionally. When that differs from the image size, `copy_scaled_image` into a typeless helper (`VKTextureCache.h:238-262`).
  - Load: upload at guest size into a helper, then a scaled copy (`VKRenderTargets.cpp:756-806`).
- **Fix (readback):**
  ```cpp
  // MTLTextureCache.cpp, framebuffer_storage branch
  readback_width  = width  * surf->samples_x;   // always, the guest layout
  readback_height = height * surf->samples_y;
  target = surf->get_surface(rsx::surface_access::transfer_read);

  if (target->width() != readback_width || target->height() != readback_height)
  {
      texture* helper = cmd_textures.get_typeless_helper(target->pixel_format(), readback_width, readback_height); // pooled, per format/size
      blitter.scale_image(cmd, target->value(), helper->value(),
          areai{0, 0, s32(target->width()), s32(target->height())},
          areai{0, 0, s32(readback_width), s32(readback_height)},
          /*interpolate*/ !is_depth_format(target->pixel_format()));
      target = helper;
  }
  ```
  - Depth formats go through the depth branch below, which then reads `helper`.
  - `get_typeless_helper` and the `blitter` reference are new plumbing. Add a small per-format, per-size texture pool to the texture cache, mirroring `vk::get_typeless_helper`. Pass the frame's `blitter` into `copy_texture`; it is already owned by the frame resources.
- **Fix (load):**
  - Upload into a guest-sized temporary: `surface_width * samples_x` × `surface_height * samples_y`, at `rsx_pitch`.
  - Then `blitter.scale_image` it into the target when the sizes differ.
  - Apply this to all four copy sites at `MTLSurface.cpp:564-565`, `:591-594`, `:702-704` and `:715-718`.

#### N13. A CPU background load ORs in `require_unresolve`, so a stale `require_resolve` wins
*M–H · verified · `MTLSurface.cpp:722-725`, consumed at `:291-304`.*

- **What's wrong:**
  ```cpp
  if (sample_count() > 1) { msaa_flags |= rsx::surface_state_flags::require_unresolve; }
  ```
  VK assigns: `msaa_flags = require_unresolve` (`VKRenderTargets.cpp:804`).
- **Scenario:**
  1. A draw writes a 4x surface, which sets `require_resolve`.
  2. The guest CPU rewrites the memory, so `load_background` uploads into the mosaic. The flags are now resolve|unresolve.
  3. A transfer read resolves stale samples over the fresh upload.
  4. A shader write skips unresolve, because of the `else if` at `:299`.
- **Fix:**
  - `msaa_flags = rsx::surface_state_flags::require_unresolve;`
  - In the clear branch of `initialize_memory` (`:491-504`), set `msaa_flags = rsx::surface_state_flags::ready;` as VK does (`VKRenderTargets.cpp:829`).

#### N14. Unresolve runs only when the framebuffer is rebound, not before every draw
*M · verified · `MTLGSRender.cpp:2165-2194`.*

- **What's wrong:**
  - The `write_barrier` loop sits after `if (layout.ignore_change && attachments.valid()) return true;`.
  - VK calls `write_barrier` on every bound target on every draw (`VKDraw.cpp:1334-1341`, which the comment itself cites).
- **Scenario:**
  1. A blit into a bound MSAA target writes the mosaic and sets `require_unresolve` through `on_write_copy`.
  2. The registers don't change, so the next draw doesn't rebind and renders over stale samples.
  3. The next resolve erases the blit.
- **Fix:** move the loop to the per-draw path, before the pass opens. `write_barrier` is a flag test when nothing is pending.

#### N15. Present averages the mosaic but returns an extent in sample units
*M · verified · `MTLGSRender.cpp:7532-7533`, `:7571-7609`.*

- **What's wrong:**
  - `surface_width` and `surface_height` are `surface_metrics::samples` (2W).
  - After `average_mosaic`, `image` is pixel-sized (`target->width()`), but `width = min(surface_width, width)` stays in sample units.
  - A display buffer that covers the full mosaic gets a 2W source rectangle over a W texture.
- **Fix:**
  - When the averaged image is used, divide by `samples_x` and `samples_y` before `apply_resolution_scale`.
  - Better: present the mosaic as stored, as VK does (`VKPresent.cpp:365-367`). The averaging departs from both VK and hardware.

#### N16. Colour resolve kernels may write packed 16-bit formats that don't support shader writes
*M · needs confirmation · `MTLCommandRecorder.cpp:401-419` (`texture2d<float, access::write>`); `MTLSurface.cpp:121-124`; `MTLFormats.cpp:95-101`.*

- **What's wrong:** `r5g6b5` maps to `B5G6R5Unorm` and `x1r5g5b5` maps to `BGR5A1Unorm`. As far as I can tell, Apple's pixel-format capability tables don't list Write for these formats.
- **Confirm:** check the Metal Feature Set Tables, or run a 2x R5G6B5 render target under API validation.
- **Fix if confirmed:** resolve these formats through a single-sample render pass into the mosaic, reusing the depth-resolve pass shape with a colour output. Or write through an `R16Uint` view, with the mosaic created with `PixelFormatView`.

#### N17. A failed resolve or unresolve still clears its flag
*L · verified · `MTLSurface.cpp:762-765`, `:792-795`; silent returns at `MTLCommandRecorder.cpp:713-716`, `:777-786`.*

**Fix:** return `bool` from `resolve_color`, `resolve_depth_stencil`, `unresolve_color` and `unresolve_depth_stencil`, and clear the flag only on success.

#### N18. T3 leftovers
*L · verified.*

- **Two barrier calls are always refused.**
  - At `MTLCommandRecorder.cpp:727` and `:753`, `emit_barrier({StageAll, StageDispatch, …, false})` is rejected by `stages_legal_intra_pass`, because StageAll includes the fragment and tile stages. The return value is ignored.
  - Ordering is still correct, from the encoder-close barrier and the reused-encoder edge, but the code misleads.
  - Fix: delete them, or pass `cross_pass = true`.
- **Stale store-resolve code and comments.**
  - `MTLGSRender.cpp:3843-3857` and `:3865-3870` still describe resolve-on-store and record scheduler writes for the mosaic.
  - The framebuffer key at `MTLFramebuffer.cpp:73-86` still hashes `resolve_surface`.
  - Fix: delete them.
- **Resolve pipelines compile lazily, synchronously and without the archive.** `MTLCommandRecorder.cpp:597` and `:694` pass `nullptr` options. Fix: prebuild BGRA8, RGBA16F, D32FS8 and D32F for 2x and 4x at init with `pipeline_task_options()`, as O1 does for blit and fill.
- **Unused helpers.** `mosaic_width()` and `mosaic_height()` (`MTLSurface.h:91-98`) are never called.

### 3.4 Blits (T5)

#### N3. In-place blits sample through the default channel map
*M · verified (code), derived (effect) · `f52939820` · `MTLBlit.cpp`, the in-place branch (around `:640-677`).*

- **What's wrong:** the staged copy is sampled through `staging->get_view(rsx::default_remap_vector)`. The normal path samples `source`, the view that carries the unit's channel map. The comment says the opposite.
- **Fix:** build the staging view with the same remap that produced `source`. If `source` came from `src->get_view(remap)`, use `staging->get_view(remap)`. If `source` is the image itself, keep the default.

### 3.5 Shaders, interpreter and pipeline cache

#### N4. Every fragment shader writes `[[sample_mask]]` and has a `discard`
*M (performance) · verified (code), derived (cost) · pre-existing (`4ff3feb5c`) · `MTLFragmentProgram.cpp:657-686`.*

- **What's wrong:** `insertMainEnd` appends a depth-bounds `discard` and `gl_SampleMask[0] = int(mtl_rasteriser_state.z)` to every program. On Apple's TBDR GPUs, either feature disables hidden-surface removal and early-Z, and they're active on every draw.
- **Fix:** add two bits to the fragment program key and emit each epilogue only when its bit is set. The values stay in the rasteriser-state block.
  - `depth_bounds_active` (`depth_bounds_test_enabled()`)
  - `sample_mask_active` (MSAA on and the mask isn't 0xFFFF)

  Measure with Xcode's HSR counters.

#### N19. The interpreter has no T11 border-colour emulation, but its sampler is still forced to clamp-to-edge
*M · verified · `FragmentInterpreter.glsl:375-425`, `:432-480` (no `_BORDER_*`); `MTLSamplerState.cpp:320-322`.*

- **Scenario:** a texture with a non-preset border colour, drawn by the interpreter, shows stretched edge texels instead of the border. That lasts until the real pipeline is ready in async mode, and permanently in interpreter-only mode.
- **Fix:** port `_border_test` and `_border_color` into `_texture` and `_textureLod`, keyed on `BORDER_*` bits 29–31 of `texture_parameters[...].flags`. Gate the port behind a Metal define (see N21). Or refuse in `build_request` (`MTLShaderInterpreter.cpp:690-737`) when any referenced unit has a border mask.

#### N20. Interpreter-only mode does a full synchronous compile whenever an interpreter link is pending
*H · verified · `MTLGSRender.cpp:4497-4503`; `MTLShaderInterpreter.cpp:1112-1116`.*

```cpp
// try_get: a queued link returns nullptr
if (pipeline->link.load(std::memory_order_acquire) != interpreter_pipeline::ready) { return nullptr; }
// draw path
if (interpreter_only && !interpreted && !(program && program->state)) { build_real(false); }
```

- **What's wrong:**
  - The comment at `:4424-4427` says the fallback covers only "refused or failed".
  - In practice every new interpreter variant or pipeline-state combination hits the synchronous GLSL → SPIR-V → MSL → PSO build on the RSX thread. That's worse than the synchronous interpreter link C17 removed.
  - The finished real pipeline is never looked up again, because `build_real` is skipped in interpreter-only mode.
- **Fix:**
  ```cpp
  enum class interpreter_status { ready, pending, refused, failed };
  interpreter_status try_get(const request&, interpreter_pipeline*& out);
  // draw path, interpreter_only:
  //   pending          -> wait on that link (bounded) or run it inline; never build_real
  //   refused | failed -> build_real(false)
  ```

#### N21. Alpha-kill was added to the shared `FragmentInterpreter.glsl`, which changes VK and GL too
*L–M · verified · `3192fffaa` · `FragmentInterpreter.glsl:123-127`, `:418-422`, `:475-479`, `:993-998`.*

- **What's wrong:** VK's and GL's `texture_parameters.flags` also carry the ALPHAKILL bit (bit 4), so their interpreters now discard too. The logic is correct, but it changes upstream backends without an upstream review, and the comment's rationale ("Metal executes a discarded fragment's stores") is Metal-specific.
- **Fix:** wrap the additions in `#ifdef _METAL_INTERPRETER` (define it in the Metal interpreter prelude). Or upstream them as a separate change for all backends.

#### N22. C26 removed the compiler mutex without the validation part 1 required
*M · needs confirmation · `MTLProgramPipeline.cpp:1382-1388`.*

- **What's wrong:**
  - Part 1 said to drop the serializer mutex only "if validation shows it is re-entrant".
  - Synchronous builds, blit, fill, overlay and resolve pipeline creation, and the worker pool sized to `maximumConcurrentCompilationTaskCount()` (`MTLProgramPipeline.cpp:581-589`) now call the serializer-backed compiler concurrently.
  - The header still says the async path crashes in `MTLHashKey` when a serializer is attached.
- **Confirm:** Recompiler mode with the archive on, Metal API validation on, and a cold cache, on macOS 26 and on macOS 27.
- **Fix if it fails:** keep one `std::mutex` around compiler calls whenever a serializer is attached, and force the pool to 1 below macOS 27.

#### N23. The C14 key also renames the guest pipeline-list folder
*M · verified · `MTLGSRender.cpp:1878-1879`.*

- **What's wrong:**
  - `shader_cache(..., "metal", "v" + mtl::code_generation_key())` makes the version string a directory (`rsx_cache.h:256`, `pipelines/metal/<version>`).
  - That cache holds guest pipeline descriptions, not generated MSL. Toggling fast-math or invariance, or bumping the generator, starts it cold.
  - Old folders are never deleted.
- **Fix:** use `code_generation_key()` only for the binary archive. Version the pipeline list by a constant tied to the `pipeline_properties` layout.

### 3.6 Submission, synchronisation and object lifetime

#### N24. R2 leaks every release made at shutdown, which is effectively the whole backend
*H · verified · `17b20486d` · `MTLResourceManager.cpp:882-886`, `:393-424`, `:937-950`.*

- **What's wrong:**
  - After the first commit, every `defer_release` goes to `m_pending_releases`, stamped with `m_open_commit_value`.
  - `resource_manager::shutdown()` calls `garbage_collect()`, which drains only `m_deferred`.
  - At shutdown, the label staging buffer (`MTLCommandRecorder.cpp:1530`), `textures.destroy()`, `constants.shutdown()`, zcull and `m_present_resolve` all land in `m_pending_releases`, and no collection follows.
  - The heaps are released while placement resources still retain them, so nothing is freed. Every boot/stop cycle leaks the backend.
- **Fix** (in `resource_manager::shutdown()`, before `garbage_collect()`):
  ```cpp
  // The recorder drained before this call (the caller leaks instead when it did not).
  for (const pending_release& entry : m_pending_releases)
  {
      release_list_one(entry.allocation);   // span free, residency remove, release, as collect_releases does
  }
  m_pending_releases.clear();
  m_open_commit_value = 0;
  ```

#### N25. The ZCULL gate passes on a feedback from an earlier chunk
*H · verified · `17b20486d` · `MTLZCULL.cpp:247`, `:261`.*

```cpp
entry->end_commit = m_recorder ? m_recorder->completed_commits(m_current_slot) : 0;
...
if (m_recorder && m_recorder->completed_commits(entry.end_slot) > entry.end_commit) return true;
```

- **What's wrong:** `completed_commits` counts feedbacks whose generation matches the slot's *current* generation (`MTLCommandRecorder.cpp:2476-2483`).
- **Scenario:**
  1. Chunk 1, a readback or label commit, is in flight.
  2. The query ends in the still-open buffer.
  3. Chunk 1's feedback arrives. Its generation still matches, because the open buffer hasn't committed, so the count rises and the gate opens.
  4. The CPU reads a partial counter. Conditional rendering then skips draws, which shows as flicker.
- The commit message says the count is a fallback, but it runs first.
- **Fix:** gate on `end_value` only, keeping the slot-reuse fallback. Delete the count check, or move it below the event check and make it compare against the generation the open buffer will carry (`slot.generation + 1` at query end).

#### N26. The command-buffer pool grows without limit, and its comment describes a wait that doesn't exist
*L · verified · `MTLCommandRecorder.cpp:1778-1786`.*

**Fix:** cap at 16 buffers per slot. Past the cap, commit, await the last value, reset the allocator and restart at index 0. Or fix the comment to say the pool grows unbounded.

#### N27. "Metal Frames In Flight" can change at runtime, which desyncs slot bookkeeping
*M · verified · `system_config.h:204` (`true` = dynamic); `MTLDevice.cpp:46`; `MTLCommandRecorder.cpp:1905`; `MTLResourceManager.cpp:786`, `:806`.*

- **What's wrong:** `active_frame_slot_count()` reads the config on every call.
- **Scenario:**
  1. The recorder is on slot 2 when the setting goes from 3 to 2.
  2. `on_frame_begin(2)` maps to resource slot 0, so surfaces are reused while slot 2's GPU work is still running.
  3. Slot 2's completion counter stops advancing, so its surfaces are never reused.
- **Fix:** make the setting static (drop the fourth constructor argument). Latch the value once in `recorder.init` and `resources.init`, and pass it through, instead of reading `g_cfg` per call.

#### N28. The D5 strip-to-list conversion skips the index rebase and its vertex count overflows
*M · verified · `60819dbd1` · `MTLGSRender.cpp:1195-1231` (conversion), `:976-1020` (`convert_strip_to_list`), `:1364-1365` (normal path), `:5493`.*

- **What's wrong:**
  - The converted result never sets `index_rebase = true` or `vertex_index_offset = vertex_data_base_index()`, so the base index is ignored.
  - `min_index` and `max_index` come from raw values. The conversion runs exactly when `strip_uses_max_index` is true, so `0xFFFFFFFF` is included.
  - `vertex_count = (max − min) + 1` then wraps to 0, or to about 4 billion, and the ring allocation fails and drops the draw.
- **Fix:**
  - Rebase while converting: `value = (value + base) & 0xFFFFF`, which is `get_index_from_base`.
  - Compute min and max on the rebased values, and set `result.index_rebase = true; result.vertex_index_offset = base;`.
  - That also removes `0xFFFFFFFF` from the buffer.
- **Needs confirmation:** whether Metal also restarts list topologies at `0xFFFFFFFF`. If it does, conversion without the rebase can never work.

#### N29. C9 is incomplete, and the instancing callbacks can write through null
*M · verified · `MTLGSRender.cpp:5028-5042`; vertex rings at `:5508-5525`; index ring at `:1096`, `:1215`, `:1237`, `:1391`.*

- **What's wrong:**
  - `alloc_instancing_lookup` and `alloc_instancing_constants` return null when the ring can't grow. The `io_buffer` callbacks return `{nullptr, size}`, and `fill_constants_instancing_buffer` writes through it.
  - Vertex and index ring failures only latch a probe, which is compiled out of release builds.
- **Fix:**
  - In each callback, on null, call `note_draw_dropped("instancing")`, set `frame.draw_dropped = true` and return a static scratch buffer of `size` bytes. Check `draw_dropped` before encoding.
  - Add `note_draw_dropped` at the vertex and index sites.

#### N30. The device-loss fast fail applies only to the recorder that saw the loss
*L · verified · `MTLCommandRecorder.cpp:1428`.*

**Fix:** `if (m_device_lost || (m_lost && m_lost->load(std::memory_order_acquire))) return false;`. This matters now that the present thread has its own recorder.

### 3.7 Guest-memory imports (R1)

#### N31. R1 per-block imports are never created: `end` is always 0
*H · verified · `60819dbd1` · `MTLResourceManager.cpp:607-610`; `MTLDevice.h:41`.*

```cpp
const u32 end = std::min<u32>(static_cast<u32>(...), static_cast<u32>(guest_address_space)); // 0x1'0000'0000 -> 0
const u32 length = end - base;  // wraps to 4 GiB - base
```

- **What's wrong:**
  - `vm::check_addr(base, readable, 4GiB − base)` fails at the first unmapped page, so the entry is skipped. The queue was already swapped empty, so the range is gone for good.
  - The overlap test `block.base < end` (`:630`) is never true, and the label-page cleanup (`:645`) never runs.
  - So R1, and the "label path prefers imports made after a remap" change from `649018206`, do nothing.
- **Fix:**
  ```cpp
  const u64 end64 = std::min<u64>((u64{address} + size + granularity - 1) & ~u64{granularity - 1}, guest_address_space);
  const u32 length = static_cast<u32>(end64 - base);
  const u64 end = end64;   // and compare block ranges in u64
  ```
  Add a unit test that queues a 64 KB mapping and expects one block.

Fixing N31 makes N32–N34 live, so fix them in the same change.

#### N32. The mapping hook fires before the pages exist
*M (latent) · `vm.cpp:812-828` (hook) vs `:862` (shm map) and `:878-884` (`g_pages` flags).*

- **What's wrong:** if the RSX thread drains the queue between the hook and the page flags being set, `check_addr` fails and the range is dropped.
- **Fix:** call `notify_guest_mapping` after the `g_pages` loop, just before `range_lock->release(0)`. Or re-queue entries that fail the check, with a retry limit.

#### N33. Replaced imports leave the residency set while the open command buffer still uses them
*M (latent) · `MTLResourceManager.cpp:637`, `:649`, `:686`.*

- **What's wrong:** the code calls `m_residency.remove(block.buffer)` next to `defer_release`. `label_buffer()` runs `process_pending_mappings()` during `commit_open_buffer`, before `publish_residency()`. So the buffer being committed can reference an allocation that was just removed.
- **Fix:** delete the three eager `remove` calls. The release paths already remove residency at release time (`:921`, `:966`).

#### N34. `buffer::borrow()` would evict the guest window from residency
*M (latent, dead code today) · `MTLHandles.h:160-170`.*

- **What's wrong:** `retain(); adopt(value, true);` makes `~handle` call `defer_release(m_guest)`, and the release path removes the allocation from the persistent set. It's reachable only through `write_to_dma_buffers`, which has no callers, but it would break whoever enables it.
- **Fix:** `adopt(value, false)` for borrowed buffers. If extra lifetime is wanted, add a `defer_unref()` that only calls `release()`.

#### N35. `MTLSurfaceCache.cpp` mixes guest addresses and import offsets in one field
*L (latent) · `MTLSurfaceCache.cpp:286`, `:306-308`.*

**Fix:** keep `guest_address` and `import_offset` as separate fields.

### 3.8 Presentation (R6, L4)

#### N36. A lost wakeup can hang the RSX thread forever
*H · verified · `f6ec238bc` · `MTLGSRender.cpp:8305-8309` (waiter), `:8405-8409` (worker).*

```cpp
present_compose(*request);
m_present_completed.fetch_add(1, std::memory_order_release);  // no lock held
m_present_idle.notify_all();
```

- **What's wrong:** the RSX thread checks the predicate under `m_present_mutex`. The worker can increment and notify between that check and the block, and no further notification ever comes.
- **Fix:**
  ```cpp
  present_compose(*request);
  lock.lock();
  m_present_completed.fetch_add(1, std::memory_order_relaxed);   // or a plain u64 under the mutex
  lock.unlock();
  m_present_idle.notify_all();
  lock.lock();
  ```

#### N37. The present-side constant rings are never reset, so a buffer leaks on every overflow
*H · verified · `MTLGSRender.cpp:8463`; only `:2103` calls `constants.begin_frame` (RSX side); `MTLConstants.cpp:96-108`, `:125-145`.*

- **What's wrong:** `present_compose` calls `resources.recorder.begin_frame()` but never `resources.constants.begin_frame(slot)`.
  - The present rings never rewind.
  - Each overflow retires the old buffer into `m_retired`, which only `begin_frame` releases.
  - Every overlay, FSR or scale uniform and every overlay vertex feeds the leak, in both present-thread modes.
- **Fix:**
  ```cpp
  if (!resources.recorder.begin_frame()) return false;
  const u32 slot = resources.recorder.slot();
  resources.constants.begin_frame(slot);
  resources.output.on_slot_complete(slot);
  ```

#### N38. Overlay temporary images are retired on the wrong output
*H · verified · retirement at `MTLGSRender.cpp:8316` (`resources` = `*m_frame_resources`); composition uses `*m_present_resources` (`:8447`, `:8590`).*

- **What's wrong:** the present output's `ui_overlay_renderer` caches textures by `image_info_base*` (`MTLOverlays.cpp:619`), but it never receives `remove_temp_resources(uid)`.
  - Its textures leak.
  - A new image at a reused heap address with `dirty == false` returns the old texture, so dialogs and the home menu show wrong icons or thumbnails.
- **Fix:** after the composition wait at `:8305-8309`, call `m_present_resources->output.retire_overlays(RSX(m_ctx)->overlay_manager());`. Keep the RSX-side call for the capture-with-overlays renderer.

#### N39. The R6 thread adds a thread hop but no overlap, and its default contradicts the plan
*M · verified · `MTLGSRender.cpp:8299-8309`; `system_config.h:200`.*

- **No overlap:** every flip waits for its own composition, including the drawable handover and the present. So RSX present time doesn't drop, and the depth-2 queue never holds more than one request.
- **Wrong default and missing plan steps:**
  - The R1–R8 plan says default **off**; the config default is `true`.
  - The queue-full replace/drop policy isn't implemented.
  - The `MTLPresentFrame.cpp` move was skipped.
- **Wrong comments:** the comments saying nothing waits on the display, or that the thread waits on the frame's commit value, are false.
- **Untested:** the docs say this commit was syntax-checked only.
- **Fix:**
  - Default it off.
  - Double-buffer what composition reads: overlay snapshots, and the source image retained per request.
  - Then remove the wait and correct the comments.

#### N40. The present thread waits on the drawable on the shared queue
*M (becomes high once N39's wait is removed) · `MTLCommandRecorder.cpp:1975`.*

- **What's wrong:** `m_queue->wait(drawable)` stalls every later commit on the queue, the RSX thread's included. Once composition overlaps the next frame, RSX frame N+1 can also commit writes to the source surface ahead of frame N's present commit.
- **Fix:** give the present side its own `MTL4CommandQueue`. Make it wait on the RSX completion event for the frame's value (`queue->wait(event, value)`). Retain or copy the source image per request.

#### N41. Present resources are never fully torn down
*M · verified · `MTLGSRender.cpp:2010-2011`; early returns at `:1958`, `:1971`.*

- **What's wrong:**
  - Only `output` and `constants` are shut down. `m_present_resources->resources.shutdown()` never runs, so its heaps and its persistent residency set stay attached to the queue.
  - The leak paths skip `m_present_resources->recorder.shutdown()`.
- **Fix:** after `recorder.shutdown()` succeeds, call `output.shutdown()`, `constants.shutdown()` and `resources.shutdown()`, then `m_present_resources.reset()`, before the RSX-side teardown. Do the same on the leak paths, minus the frees.

#### N42. L4 is incomplete: AppKit and CoreAnimation are still touched off the main thread
*L–M · `MTLMetalLayer.mm:174-176`, `:184-205`, `:285`, `:297-304`, `:323`.*

**Fix:** `dispatch_async(dispatch_get_main_queue(), …)` for the layer property writes, `wantsLayer` and attach/detach. Publish `maximumFramesPerSecond` from the main thread together with the drawable size, in one struct behind a seqlock so the width/height pair can't tear.

#### N43. `diagnostic_present_index` is no longer incremented
*L · `f6ec238bc` removed `++diagnostic_present_index`; it's used at `:8251`, `:8338`, `:8346`.*

**Fix:** restore the increment at the top of `present_frame` under `MTL_DEBUG_LOGS`.

#### N44. Drawable prefetch can throw a drawable away unpresented
*L · `MTLPresenter.cpp:100`, `:127-131`.*

**Fix:** wait on `m_acquire_request && !m_acquired`.

#### N45. The present thread is a bare `std::thread` with no autorelease pool
*L.*

**Fix:** use `named_thread`, and wrap each `present_compose` in `NS::AutoreleasePool`.

### 3.9 Memory pressure, depth bias and the pipeline archive

#### N46. §8.6 runs the section sweep at "severe", every 30 frames, with no over-allocation gate
*M · verified · `MTLGSRender.cpp:7785-7807`.*

- **What's wrong:** VK runs `evict_unused` only at `fatal`, only when `is_overallocated()`, and only after a hard sync (`VKGSRender.cpp:1182-1213`).
- **Scenario:** under sustained pressure, which a low "Metal GPU memory budget" makes easy, every 30 frames every shader-read section is marked dirty and uploaded again. The memory comes straight back, so nothing is gained.
- **Needs confirmation:** whether `currentAllocatedSize()` counts the 4 GiB no-copy guest window. The R7 stats line prints it.
- **Fix:** `if (severity >= rsx::problem_severity::fatal && textures.is_overallocated())`, using a named constant for the period. Exclude the guest window from the load calculation.

#### N47. D3 scales the slope factor too, and applies to every depth format
*L–M · verified · `MTLEncoderState.cpp:98-99`.*

```cpp
encoder->setDepthBias(state.depth_bias * bias_scale, state.depth_slope_scale * bias_scale, 0.0f);
```

- **What's wrong:** only the constant unit differs between D24 and D32F. GL and VK scale only the constant (`GLDraw.cpp:263-279`, `VKDraw.cpp:222-236`).
- **Fix:** `setDepthBias(state.depth_bias * scale_for_target, state.depth_slope_scale, 0.0f)`, where `scale_for_target` is the setting only when the bound depth target is a float-backed z24s8, and 1.0 otherwise.

#### N48. C29 archive rotation: generation 0 is never flushed mid-session, and file handling is unsafe
*M · `MTLDevice.cpp:451-465`, `:520-534`, `:572-574`, `:614-630`, `:335`.*

- **Generation 0** holds the boot and first-load compile storm, and it's written only at clean exit. A crash in the first minutes loses it, which defeats the stated purpose.
- **Old generations are deleted without compaction.** Archives beyond the newest 8 are deleted outright, contradicting "compaction never loses a pipeline".
- **Writes go straight to the final name.** `serializeAsArchiveAndFlushToURL` writes to the final file, so a crash mid-write leaves a truncated `.bin` that every later boot loads and rejects.
- **The flush hitches the RSX thread.** It's synchronous, at a frame boundary, every 5 minutes.
- **Same-second restarts collide.** The session stamp has 1-second resolution and `m_flush_index` restarts at 0, so a restart within one second overwrites `-0.bin`.
- **Fix:**
  - Write to `*.tmp`, then `rename`.
  - Delete archives that fail to load.
  - Move the interpreter and fixed pipelines to their own compiler with no serializer, so generation 0 can rotate like any other.
  - Flush on a worker thread.
  - Add the PID or a counter to the stamp.
  - Compact by loading the oldest archives into the current serializer before deleting them, or raise `keep` and fix the comment.

#### N49. The math-mode key ID was reused
*L · `MTLDevice.cpp:27-42`.*

**What's wrong:** ID 1 used to mean Safe and now means Fast, so old Safe caches match the new Fast key.

**Fix:** bump the key version.

### 3.10 Hacks, workarounds, debug code and process

#### N50. Upstream code was reformatted, which adds merge noise and contradicts the commit message
*L · verified.*

- **The upstream files:**
  - `rpcs3qt/emu_settings_type.cpp` (`3192fffaa`, 463 lines) is a pure re-indent with one added line (`MetalInvariance`). Every key and string is unchanged, so configs are safe.
  - `GLSLCommon.cpp:449-480` was reformatted the same way.
  - The message says only lines "added on top of upstream" were reformatted, but every upstream settings change will now conflict.
- **The Metal files:** the clang-format pass collapsed multi-line expressions into lines of 300+ characters:
  - `MTLSamplerState.cpp:320-322` and `:360` (all of `operator==` on one line)
  - `MTLSurface.cpp:897-899` and `:930`
  - `MTLHandles.cpp` (`get_format_view`)
- **Fix:**
  - Revert both upstream files to upstream formatting, keeping only the functional line.
  - Set `ColumnLimit` in the Metal directory's `.clang-format`, and run it over the Metal files only.

#### N51. Debug and diagnostic code sits in shipping and hot paths
*L–M · verified (examples).*

- **The close-encoder path:**
  - `close_encoder` runs `note_encoder_event` and an `MTL_NOTE(3, …)` on every encoder close (`MTLCommandRecorder.cpp:2300-2307`).
  - The "encoder watch" trap calls `backtrace()` (`:2309-2326`).
  - These are `EXCISE` blocks that are still compiled in.
- **The label path:** `flush_label_writes` encodes an extra probe copy (`m_label_probe`) whenever `m_diag_label_address` is set. `write_label` always sets it (`:2111-2115`, `:2268-2285`), so every label batch pays for a second blit and a queue barrier.
- **The capture setting:**
  - `MetalCaptureEnabled` is set in the shipping `rpcs3.plist.in:35`, which keeps capture hooks on in release builds.
  - `getenv("RPCS3_MTL_CAPTURE")` runs on every presented frame (`MTLStats.cpp:27`).
- **The diagnostics switch:**
  - `MTL_DIAGNOSTICS=0` doesn't force `MTL_DEBUG_LOGS` off (`MTLInstrumentation.h:144-156`).
  - The R8 moves made the capture units compile even with the logs off, contradicting "a build with both off carries no code".
- **Fix:**
  - Gate the encoder provenance, the watch trap and the label probe behind `MTL_DEBUG_LOGS`.
  - Set `m_diag_label_address` only when that macro is on.
  - Read the capture env var once at init.
  - Make `MetalCaptureEnabled` a debug-only plist key.

#### N52. Magic numbers, `die()`, and tests that can't fail
*L.*

- **Unexplained tuning constants:**
  - The 150 µs label-commit deadline (`MTLGSRender.cpp`, A2)
  - The 30-frame reclaim period
  - The 256-block import cap that evicts the oldest import regardless of use
  - The 64 KB import granularity, coarser than the 16 KB host page
  - The 10-second `recorder_feedback_timeout`
  - The 2 ms drawable handover

  Fix: name each one, and add a one-line reason or a setting.
- **`die()` instead of a clean failure:**
  - L6: `g_abandoned_worker` is never cleared, even after the worker finishes. `die()` in `on_init` (`MTLGSRender.cpp:1797-1803`) kills the process when a renderer restart should simply refuse.
  - `allocate_slot` `die()`s on an allocation failure.
  - Fix: clear the flag when the worker exits, and return a failure that the UI reports.
- **Tests that restate the code under test:**
  - `AGuestSurfaceSwapsTheChannelWord` and `AGammaTextureHasAnSrgbViewOnlyWhenTheHostFormatDoes` (`test_rsx_metal4_state.cpp:2323`, `:2362`) duplicate the switch tables they check. The first is also duplicated in `test_rsx_metal4_format_roundtrip.cpp:204`.
  - The depth tests flip encode and decode together, so they can't catch N1 or N7.
  - No test runs an MSL kernel. The texel-size expectation bakes in N9.
  - Fix: test against fixed byte vectors from VK's CPU helpers, and add CPU mirrors of the kernels.
- **Inaccurate commit messages and docs:**
  - `3192fffaa` says "no link mutex", but `m_link_mutex` remains; it was `m_compile_mutex` that went.
  - The interpreter "boot prebuild" predates that commit.
  - The R1–R8 plan cites SHAs (`abe65c3d1`, `983154103`, `559307fe9`) that aren't in the history.
  - Fix: correct the docs. Reviewers rely on them.

---

## 4. Verified as correct

**Part 1 fixes:**

| ID | Where | Notes |
|---|---|---|
| S1 | `open_copy_encoder` (`MTLCommandRecorder.cpp:2037-2049`) | Encoder-scope Blit\|Dispatch edge between reused copies |
| D1 | `MTLConstants.h:77-90` | 48 bytes; `alignas` and `offsetof` asserts were added in `60819dbd1`. The stride template parameter wasn't added |
| T1 | `MTLFormats.cpp` (arm64 A4R4G4B4 case, around `:713-725`) | Matches the derivation |
| T4 | `MTLTextureCache.cpp:192-207` | `bytesPerImage` is one slice |
| C8, C19 | `MTLRasterState.cpp:138-151`, `MTLEncoderState.cpp:113` | Section 2.2 |
| C27 | `MTLProgramPipeline.cpp` | Retry, then latch. The classifier is fragile (localized strings, broad "archive" and "not available" matches); the real backoff is 0/50/100 ms, not 50/100/200 |
| C30, C11 | `MTLDevice.cpp:266`, `MTLSamplerState.cpp:318` | As specified |
| C31, C12, T10, U1 | `MTLGSRender.cpp:7352`, `MTLTextureCache.cpp:690`, `MTLFramebuffer.cpp:205`, `MTLUpscaler.cpp` | As specified |
| T7 | `MTLSurface.cpp` stencil upload | Low byte of the big-endian word, separate upload with a barrier, `stencil_init_flags \|= 1 << 9` |
| T8, C20 | `MTLHandles.cpp` `get_format_view`, `MTLTextureCache.h:412`, `MTLSurface.cpp:100`, `:127` | sRGB ↔ linear views need no `PixelFormatView`. Two caveats remain:<br>• Whether a view of a swizzled view composes the swizzle twice (`MTLHandles.cpp:78-117`) needs confirmation; safer to build from the root image.<br>• VK skips sRGB when bx2 or texel remapping is disabled, and prefers SNORM (`VKDraw.cpp:365-388`); Metal doesn't |
| T9 | `MTLSamplerState.cpp:279-284` | Nearest mip selection, LOD range clamped |
| T11 | Section 2.2 | Correct on the compiled path. N19 for the interpreter |
| C5 | `MTLVertexProgram.cpp:289`, `:457`; `MTLShader.cpp` | Behind the `metal_invariance` setting, included in the archive key |
| C25 | `MTLCommandRecorder.cpp:1852` | `rsx::mm_flush()` is lock-protected and has no callbacks. Safe from both threads |
| C28 | `MTLProgramPipeline.cpp` | Generation-checked deliveries; `reset_latch` releases the old task |

**This pass:**

- **Recorder slot lifecycle** (section 2.2), and R2 stamping across mid-frame commits: a release stamped with the open value V is covered by the commit that signals V.
- **FSR per-slot tables** (`dae2d6525`): indexing is in range. Not strictly needed, since tables are snapshotted at encode time, but harmless.
- **T2 swap kernels:** the bswap16/32 arithmetic and the barriers are correct. The element width follows channel width (8 → 2, 16 → 4), as in VK. The swap gate matches VK's `get_compatible_gcm_format().second`.
- **T6 kernel modes 1–3:** they match VK (`f32_to_d24f`, `encode_e4m12`, passthrough). The `copy_typeless` copy parameters are right: 256-byte rows, depth and stencil plane options, and a barrier between the planes.
- **T3:**
  - The sample mapping matches VK in both directions.
  - Default sample positions match.
  - Texture usage flags are right.
  - Depth resolves run before the copy encoder opens.
  - `on_write_copy` sets `require_unresolve`, and draws set `require_resolve`.
- **Shared code:**
  - The `vm.cpp` hook leaves VK and GL notifications unchanged.
  - The `RSXRendererFactory.cpp` and NV47 changes are line-ending restores (H1).
  - `color_utils.hpp` bits 29–31 are free.
- **Settings:** the new enums serialise. Defaults are reasonable except `Metal Present Thread` (N39). `emu_settings_type.cpp` keys are unchanged.
- **R8 moves:** per-commit verdicts:
  - `4cd762a30`: move, plus `dump_host_image` and its helpers are no longer under `MTL_DEBUG_LOGS` (stated in the message).
  - `b8039cad3`, `463c9fdca`, `7886fc38c`, `963c010ce`, `871ea138c`: pure moves. Globals became reference aliases, an array size became a named constant, and default member initialisers were added. No behaviour change.
  - CMake lists the new files.
- **Present ordering:** `wait(drawable)`, encode, commit, `signalDrawable`, present. Composition uses its own recorder, allocators and argument tables, so no allocator is shared across threads. `present_drain` runs first in `on_shutdown`.

---

## 5. Commit-by-commit status

| Commit | Subject | Status and findings |
|---|---|---|
| `359bb8445` | Encoder ordering; format/raster fixes | Correct |
| `cd9c2cd5e` | C13 pre-flush | Matches VK |
| `f52939820` | T5 in-place blits | N3 |
| `d864d7978` | Surface contract plus submission/lifetime | Recorder correct. **N5 (regression), N6, N7**, N1, N2, N8, N9, N10, N11, N29, N48, N52 |
| `3192fffaa` | T3, C17/C26, C14, O1, C18 | N12, N13, N14, N15, N16, N17, N18, N19, **N20**, N21, N22, N23, N50 |
| `f64b1291a` | T2 gate | Correct gate; the flag is unread (N2) |
| `60819dbd1` | Pools, R1, L4, acquire thread, D5, D3, settings | **N31**, N26, N27, N28, N32, N33, N42, N44, N46, N47, N49, N51 |
| `649018206` | Audit fixes, C28, frames in flight, §8.6, H4 tests | N34, N35, N27, N46, N52 |
| `17b20486d` | R2 timeline; ZCULL gate | **N24, N25** |
| `dae2d6525` | FSR tables; pool log; fast fail | Correct; N30 |
| `4cd762a30` … `871ea138c` | R8 moves | Moves only (section 4) |
| `63ec5fb22` | Present request split | N37, N38, N41 |
| `f6ec238bc` | R6 present thread | **N36**, N39, N40, N43, N45 |

---

## 6. Fix plan, in order

| # | Fix | IDs | Size | Why at this position |
|---|---|---|---|---|
| 1 | Only a successful inheritance copy counts. Use a shared `can_copy_typeless` predicate for the background test, and rate-limit the logs | N5 | ~40 lines | The regression fix; restores "initialised or copied" |
| 2 | Scaled typeless inheritance through `blitter::scale_image` | N5 | ~120 lines | Closes the routine refusals (bpp change, scale change, MSAA ↔ 1x, z16 ↔ z24) |
| 3 | Texture-cache colour route accepts equal byte rows; the call site checks the result | N6 | ~40 lines | Stale sampled textures |
| 4 | Depth-pack rounding; Safe math for the convert and swap libraries; kernel mirror test | N7 | ~15 lines | Far-plane depth corruption |
| 5 | `source_order` for the depth and stencil decoders; flush-side swap; scaled readback swap | N1, N2, N11 | ~60 lines | Byte-order consistency |
| 6 | Present thread: lock the completion counter; reset the present rings; retire overlays on the present output; default the thread off | N36, N37, N38, N39 | ~25 lines | Hang, leak, wrong UI images |
| 7 | Drain `m_pending_releases` at shutdown | N24 | ~10 lines | Backend leak per boot cycle |
| 8 | ZCULL gate on the event value only | N25 | ~5 lines | Conditional-render flicker |
| 9 | Interpreter status enum; no `build_real` on pending | N20 | ~40 lines | RSX-thread compile stalls in interpreter-only mode |
| 10 | Readback and load at guest size, with a scaled copy when sizes differ | N12 | ~100 lines | Resolution scale and host-MSAA-off correctness |
| 11 | MSAA flags: assign, per-draw unresolve, failure-aware flag clears | N13, N14, N17 | ~25 lines | MSAA content loss |
| 12 | R1: u64 arithmetic, hook after page flags, no eager residency remove, borrowed buffers not owned | N31–N35 | ~30 lines | Makes R1 work; the latent bugs ship together |
| 13 | Depth-format plumbing in typeless copies; `get_texel_size(D32F) = 2`; typeless shuffles | N8, N9, N10 | ~60 lines | Correct typeless results |
| 14 | D5 rebase; instancing null guard; C9 at every ring | N28, N29 | ~40 lines | Dropped or garbage draws |
| 15 | Frames in flight latched; §8.6 gated like VK; D3 constant-only | N27, N46, N47 | ~30 lines | Stability under setting changes and memory pressure |
| 16 | Present teardown; L4 main-thread writes; own present queue before removing the wait | N40, N41, N42 | ~80 lines | Needed before R6 can overlap |
| 17 | Archive: temp-and-rename, generation-0 rotation, worker flush, pipeline list not keyed by the codegen key | N23, N48, N49 | ~80 lines | Cache durability |
| 18 | HSR variant bits | N4 | ~40 lines | Performance |
| 19 | Interpreter T11 port behind a Metal define; alpha-kill behind a Metal define | N19, N21 | ~40 lines | Parity, and upstream hygiene |
| 20 | Compiler mutex decision after the validation run | N22 | test plus ~10 lines | Safety on macOS 26 |
| 21 | Hygiene: revert upstream reformatting, gate debug code, name constants, real tests, fix commit and doc text | N18, N26, N30, N43–N45, N50–N52 | — | Maintainability |

---

## 7. Workflow trace: where the new findings sit

**Surface bind and draw:**

1. `MTLGSRender::on_framebuffer_layout` (`:2165`): `attachments.bind`, `write_barrier` only on rebind (N14).
2. `surface::memory_barrier` (`MTLSurface.cpp:257-305`) branches three ways:
   - No old contents: `erase_bkgnd` → `initialize_memory` → `load_background`, with the size mismatch (N12), the OR'd MSAA flag (N13) and the byte swap (N1 on the texture side).
   - Old contents present: `flush_old_contents` → `copy_typeless`. A refusal is marked as written (**N5**). The depth-pack kernel has the rounding bug (N7).
   - MSAA: resolve or unresolve, with the flag cleared even on failure (N17).
3. Draw constants are filled, including the T11 border fields. Rings are allocated (N29 for instancing). The pipeline comes from `try_get` or `build_real` (N20). Then the draw is encoded.

**Texture sample of a render target:**

1. The shared `texture_cache_helpers` either sample the multisampled image directly with `sampler2DMS`, or, for a strict feedback read, sample the mosaic.
2. A format change goes through `MTLTextureCache` `copy_transfer_regions` → `copy_typeless`, which refuses different texel widths (**N6**). The depth-format default is wrong (N8), and so is the D32F texel size (N9).

**CPU read of a render target:**

- The texture-cache flush runs `copy_texture`, which has no scaling (N12) and no swap (N2).
- Surface `write_to_memory` is unreachable today, and its scaled path doesn't swap (N11).

**Submission:**

1. `commit_open_buffer`: flush labels → close encoder → `mm_flush` → publish residency (N33 once R1 works) → `endCommandBuffer` → `commit_slot`, which signals the event at value V.
2. `begin_frame`: await the slot's V → collect releases → recycle the allocator.
3. ZCULL reads its gate (N25). Shutdown drains `m_pending_releases` (N24).

**Present:**

1. The flip queues a `present_request` and waits for its composition (N36 lost wakeup, N39 no overlap).
2. The present thread runs `present_compose`: its own `recorder.begin_frame` with no `constants.begin_frame` (N37), `wait(drawable)` on the shared queue (N40), compose, commit, `signalDrawable`, present.
3. The flip retires overlays on the RSX output, not the present output (N38). Teardown is incomplete (N41).
