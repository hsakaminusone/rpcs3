# RPCS3 native Metal 4 backend — Review VI

**Branch** `metal4-dev` @ `9c672142c` (16 commits since review FINAL `31d28b9d1`; 87 files, +8,131 / −6,641)
**Target** Demon's Souls (BLUS30443) on MacBook Neo (A18 Pro: 2 P-cores + 4 E-cores, 5-core GPU, 8 GB, fanless, macOS 27)
**Method** Static review only. Nothing was built or run. Every finding below was read in code at HEAD; claims that come from subagents were re-read before inclusion, and the ones that could not be confirmed are marked *unverified*.
**Inputs**
- Five subagent passes (stall hunt, 16-commit audit, performance audit, web research, prior-review status).
- My own walk of the runtime workflows: draw, readback, fault, label, ZCULL, upload and present.
- Apple documentation, upstream RPCS3 issues and PRs, and hardware reviews (§13).

---

## 0. Summary

**State.** The 16 commits closed most of review FINAL (F-1, F-2 and F-5 fixed; 16 of 21 Mediums fixed) and the Demon's Souls rendering is correct. The release scrub is clean: 0 needs-review, 0 residuals, 0 orphans. The backend is now 46,258 lines in 91 files, up from 42.5k.

The same commits also brought in about a dozen new Medium bugs. These are the four that matter most:
- the store-action elision breaks Apple's API contract;
- the L-34 depth-scale change shifts every depth readback by one pixel;
- interpreted draws silently skip the depth-bounds and sample-mask tests;
- the copy path rotates ABGR4 textures a second time.

**The permanent stall at spawn** is most likely two defects combining:
1. *A trigger.* Any GPU timeout. The most likely source is the fragment interpreter, whose main loop has no iteration cap or bounds check. Commit `11830f573` made the interpreter cover every shader miss, and spawn is when misses peak. The same symptom is reported upstream for this game in interpreter mode with cold caches ([#19925](https://github.com/RPCS3/rpcs3/issues/19925)).
2. *No recovery.* After the device is lost, the backend leaks the old renderer. That leaves guest pages write-protected and guest threads spinning forever in the flush queue. Even one GPU timeout therefore ends as a permanent freeze.

Two more mechanisms freeze with **no GPU error at all**:
- The new 50 ms rate limit drops ZCULL sync hints, and the shared ZCULL code never re-sends them.
- With "Allow Host GPU Labels" on, only back-end labels request a commit.

**Ruled out:**
- The arm64 SPU spin hang ([#19609](https://github.com/RPCS3/rpcs3/issues/19609)). Its fix is in the fork as `965f4f589`.
- A cross-queue deadlock between the RSX and present queues.

**10–15 fps with audio stutter.** First check which build you are measuring.
- *Dev build (`metal4-dev`).* The PPU JIT emits an out-of-line call after **every guest store** (`__ppu_stage_watch`). This costs 15–40% of PPU throughput, whatever the renderer. Building with `RPCS3_METAL_DIAGNOSTICS=OFF` does **not** remove it.
- *Release build.* The main costs are:
  - GPU drains, from conditional rendering done on the CPU, forced ZCULL reads, and readbacks that wait for the whole open buffer;
  - interpreter refusals compiled synchronously on the RSX thread;
  - compile workers and thread QoS competing for the two P-cores;
  - per-draw full depth copies;
  - no vertex cache.

  Demon's Souls is SPU/Havok-bound, so the Neo's thermal limit (about 4 W sustained CPU) caps how far any fix can go.

**Top 10 fixes in order:**

| # | Fix | Section |
|---|---|---|
| 1 | Bound the fragment interpreter loop | S-2 |
| 2 | Clean teardown on device loss | S-1 |
| 3 | Never drop `zcull_sync` hints | S-3 |
| 4 | Remove the PPU store hook from dev builds by default, and split the cache tag | P-1 |
| 5 | Make readbacks wait only for the commit that holds their copy | P-3 |
| 6 | Emulate conditional render on the GPU | P-2 |
| 7 | Stop compiling interpreter refusals synchronously | P-4 |
| 8 | Fix thread QoS and the compile-worker class | P-5 |
| 9 | Cache the depth mirror | P-6 |
| 10 | Revert L-34, and fix the interpreter emulation bits, the ABGR4 copy and the store-action contract | B-1 to B-4 |

---

## 1. What changed in the 16 commits

| Commit | What it did |
|---|---|
| `1cf185d27` | Dropped `.gitattributes` and restored upstream CRLF blobs (M-15) |
| `6cc54494e` | Lifetime and ordering fixes from review FINAL (F-1, F-2) |
| `9cc8d9e34` | Packed 16-bit bit order (F-3); present on one queue (M-10); L-34 (which regresses, see B-1) |
| `c05486af4` | Six Low items (L-4, L-12, L-13, L-21, L-27) |
| `5a3f16253` | Depth-bounds test reads stored depth (M-12, but see P-6 and B-2); scrub gate in CI (F-5) |
| `d210fba4b` | Multi-draw u32 strip conversion (L-6), surface LOD zeroing, resolve-parameter ring (L-32) |
| `e229d7b07` | Fragment sampler tied to the view the cache binds (L-1) |
| `470ddaf6d` | Skips the empty pipeline-registry walk |
| `248e030ca` | Caches per-draw state blocks (P-1) |
| `8194a749f` | Folds draw staging into the emit loop (A-2 partial); present snapshot plus external fence (A-3/A-9) |
| `489d3987e` | One upload ring (P-12); disjoint copy barriers skipped (MR1, see B-8) |
| `11830f573` | **Interpreter covers every miss**; sync hints batched behind a 50 ms limit (see S-2 and S-3) |
| `cd8821f04` | Stages each subdraw's index array once (A-7, CPU-side only) |
| `b2959f2f0` | Pass graph with store elision (A-5, see B-4); remaining review fixes |
| `c96f84872` | Names the hung submit; workload summary per commit |
| `9c672142c` | Dumps the peer recorder on loss |

The last two commits are diagnostics chasing the present-queue timeout. That timeout is real, but it is a downstream symptom: the present queue waits on an RSX value that never arrives because the RSX work itself hung (S-2) or never committed (S-3, S-4).

---

## 2. Status of review FINAL items

Legend:
- **✔** fixed and correct.
- **✔\*** fixed, with a new defect (listed in §4).
- **◐** partial.
- **✘** open.

| Group | Status |
|---|---|
| **F (High)** | F-1 ✔, F-2 ✔, F-3 ✔ (B-3 fixed), F-4 ✔ (B-11 fixed), F-5 ✔ (CI is a token check only, X-6), F-6 ✔ (B-5 fixed; only snapshots take the present gate, by design) |
| **M** | All fixed: 2, 3, 4, 5, 6, 8, 10, 11, 12, 13, 15, 16, 17, 19, plus M-1 (`surface_cache::trim`), M-7 (empty-heap reuse + timeline GC), M-14 (continuous idle window + background flush worker), M-18 (lazy transform-constant capture), M-20 (interpreter variants compile in `rpcs3_test`) |
| **L** | Most fixed; L-2 ✔ (sampled-attachment `AUDIT`), L-34 reverted (B-1). Open: L-3 (vertex textures, deferred), L-5 (wide lines, documented one-pixel parity), L-7 (comment hygiene, §7.8), L-8 (GPU sample tests), L-10 (`RSXFIFO` guard, shared code) |
| **P** | All fixed: P-1–P-8, P-10 (ready queue), P-12–P-16 (P-15 `gpu_reference` is a no-op, P-16 is end_draw + one after bind). P-9 is dev-only diagnostics; its hot-path `getenv`s are `static const` |
| **A** | A-1 done (but see P-4). A-9 done (B-6, B-7 fixed). Partial: A-2 (draw split, §7.1), A-3, A-5, A-6, A-7. Open: A-4 (bindless), A-8 (zero-copy vertex streams) |

**Correctness and memory are closed.** The F, M and P rows were re-audited against
the tree at `fd6aec71f`; the fixes are in `ce7582f6e`, `fd6aec71f` and the
preceding working tree. The one finding that still needs a live capture is
**B-13** (the RSX-thread self-fault): its log is demoted to `trace`, but the
faulting reader cannot be found statically.

A-2 made the problem it was meant to fix worse: `emit_geometry` grew from 1,971 to **2,257** lines and `end_draw` from 1,574 to **1,686**.

---

## 3. Permanent stall at spawn

### S-1 · Device loss leaves the guest stuck forever · **High**

**Mechanism**
- On loss, the shared core calls `reset_renderer(true)` (`RSXThread.cpp:1270-1275`), which shuts Metal down and builds a new renderer.
- Metal's loss branch of `on_shutdown` (`MTLGSRender.cpp:610-620`, and the shader-jobs branch at `590-607`) leaks everything: `m_frame_resources.release(); m_device.release();`.
- `on_release_context_resources` is empty (`MTLGSRender.cpp:1932-1934`). VK destroys its texture cache in that hook even on loss (`VKGSRender.cpp:1500`).

**What the leak leaves behind**
1. **Guest pages stay write-protected.** The next guest write to one of those pages faults into a renderer that doesn't know the section. That gives `Access violation writing location … (read-only memory)`, then `Emu.Pause(true)` (`Utilities/Thread.cpp:2256-2281`). To the player, the game looks frozen.
2. **Guest threads already in `producer_wait()` spin forever** (`MTLFlushQueue.h:41-45`, `utils::spin_wait(processed, …)`, no timeout). Their requests are destroyed with the leaked queue.
3. **The old present thread keeps taking drawables** from the same `CAMetalLayer`.

**Made worse in release builds.** The early exit from `await_value` once loss is declared sits inside `EXCISE-BEGIN fault-witness-wait-stop` (`MTLCommandRecorder.cpp:2272-2284`). The scrubbed build therefore waits the full **10 s** on every pending CPU wait after the loss. That's production behaviour inside a diagnostics range; see H-3.

**Confirm.** Look for this sequence in the log:
1. `device is treated as lost`
2. `device removed; leaking` or `shader jobs did not drain; leaking`
3. `Replacing the renderer`
4. `Access violation writing location`

**Fix plan**
1. Add `texture_cache::unprotect_all_cpu()` and `surface_cache::unprotect_all_cpu()`. These walk the sections and call `rsx::memory_protect(range, rw)` with no GPU work. Call them from both leak branches *before* leaking.
2. Under the queue lock, set `processed = true` on every pending `flush_queue::request`, so faulting threads return and retry. On the new renderer, the fault resolves as unprotected.
3. Call `present.stop_acquire()`: set `m_acquire_stop`, then join. Skip residency removal on a dead device.
4. Move the early exit out of EXCISE into production: `if (device_lost()) return false;` in the spin loop. Keep only `dump_hang_witness` in the range.
5. Test: inject `mark_device_lost()` from a debug key mid-game. The game should continue on the new renderer, or at worst stop with a clean error. It must never freeze.

### S-2 · The fragment interpreter can loop forever on the GPU · **Medium-High (most likely trigger)**

**Mechanism**
- `FragmentInterpreter.glsl:699` is `while (!inst.end)`. It has no iteration cap and no `ip` bound.
- IFE/ELSE targets can jump backward (`:761`), and BRK/LOOP rewrite `ip` (`:765-797`).
- The upstream loop-counter clamp (`04dd333`) is present (`:775`), but it only bounds LOOP counts. It does not stop a program whose END bit is missing.
- The vertex interpreter *is* bounded (`< 544`, `VertexInterpreter.glsl:446`).
- The fragment block is copied from **live guest memory at draw-prepare time** (`MTLDrawPrepare.cpp:2133`), using a length measured at prefetch. `header[3] = 0` (`:2132`), so no instruction count reaches the shader.
- The block is an unsized `uvec4 fp_instructions[]` (`MTLShaderInterpreter.cpp:218-224`).
- If the guest rewrites the program between prefetch and draw, the copy can lose its END bit. This branch's own write-watch instrumentation shows Demon's Souls does exactly that ("scratch buffer reused"). The shader then walks into the next ring block or into zeroed memory.
- On Metal, a ~5 s hang gives `kIOGPUCommandBufferCallbackErrorTimeout`. Repeated timeouts give `SubmissionsIgnored` / `accessRevoked` ([MoltenVK #2675](https://github.com/KhronosGroup/MoltenVK/issues/2675), [omlx #3706](https://github.com/jundot/omlx/issues/3706), [Apple MTLCommandBufferError](https://developer.apple.com/documentation/metal/mtlcommandbuffererror/code)), and S-1 makes that permanent.
- Upstream: a Demon's Souls GPU hang on the first world load, 5 of 5 boots in interpreter mode with cold caches and 0 of 3 in plain async ([#19925](https://github.com/RPCS3/rpcs3/issues/19925)). kd-11 explains the failure class in [#16587](https://github.com/RPCS3/rpcs3/issues/16587).

**Confirm**
- Probe level ≥2. Look for `submit N … PENDING … interp I` with `I > 0`.
- A/B test Shader Mode `async` against `async_with_interpreter` with cold caches.

**Fix plan**
1. CPU side: write `header[3] = program_ucode_length / 16`.
2. Shader side: `if (uint(ip) >= header_len || ++guard > 65536u) { discard; }` at the top of the loop. The guard is shader-only; at 512 instructions × 128 iterations, 65,536 leaves ample headroom.
3. After the copy, re-hash the copied ucode. If it differs from `fp_metadata.ucode_hash`, refuse the interpreter for that draw and take the async skip.
4. Upstream the bound. The GLSL is shared with VK/GL, and VK has the same exposure.

### S-3 · A dropped ZCULL sync hint can stall the guest with no error · **Medium**

**Mechanism**
- `11830f573` added a rate limit to `MTLSync.cpp:111-132`. Any `zcull_sync` or `conditional_render_eval` hint within 50 ms of the last commit returns without committing.
- The shared ZCULL control raises `m_sync_tag` *before* calling the backend (`RSXZCULL.cpp:421`). Every re-hint is then suppressed by `sync_tag > m_sync_tag` (`:544`, `:654`, `:676`, `:827`).
- The query's result is ready only once its open commit has been signalled (`MTLZCULL.cpp:240`).
- With the FIFO empty, nothing commits, so a guest polling the report spins forever.
- The comment says this matches VK. It doesn't: VK calls `flush_command_queue()` unconditionally for `zcull_sync` (`VKGSRender.cpp:1870, 1894`).

**Confirm.** The game freezes with no `treated as lost` line, the RSX thread sits idle with an empty FIFO, and a PPU thread polls a report address.

**Fix plan**
1. Never drop `zcull_sync`. If the rate limit is kept, apply it only to `conditional_render_eval`, and always `request_label_commit()` so the next boundary commits.
2. Add a backstop in `on_local_task`: when the FIFO is idle and the open commit holds a counted query, commit.

### S-4 · Host GPU labels: NV406E and texture-read labels are never committed · **High in code; only applies if the setting is on**

**Mechanism**
- Only `NV4097_BACK_END_WRITE_SEMAPHORE_RELEASE` requests a commit (`MTLSync.cpp:187-195`). Other label types are staged.
- A pass boundary moves the staged labels into the open buffer and clears the pending count.
- After that, neither `on_semaphore_acquire_wait` nor `on_local_task` sees any work to commit.

**Confirm.** The log shows `guest labels are written by the GPU (host label synchronization)`.

**Fix.** Request a commit for every label type. In `on_local_task`, also test `label_writes_pending()`.

**User workaround.** Keep "Allow Host GPU Labels" off. That is the default.

### S-5 · Long freezes that recover · **Low as a cause of a *permanent* stall**

- Each new variant waits up to 250 ms for the interpreter link (`MTLDrawPrepare.cpp:1766, 1906`).
- Refused programs then compile synchronously (`:1924, 1936`).
- A burst at spawn freezes for seconds and then recovers. Fixed by P-4.

### S-6 · Smaller risks

- **Reset can hang joining the link workers.** `stop_link_worker()` joins them with no bound (`MTLProgramPipeline.cpp:672-678`). A compile that never returns would hang the reset; the log would stop after `Replacing the renderer`.
- **A 10 s wait can raise a spurious loss.** CPU waits that time out call `mark_device_lost` (read-back `:2951`, label `:3482`, pool `:2771`). A wait queued behind a present commit stuck on its drawable could therefore raise a loss when nothing has hung. Prefer to skip the loss while the present value that gates the wait is still pending.

### Ruled out

| Candidate | Why |
|---|---|
| Arm64 SPU spin hang ([#19609](https://github.com/RPCS3/rpcs3/issues/19609)) | The fix ([PR #20005](https://github.com/RPCS3/rpcs3/pull/20005)) is in the fork as `965f4f589` |
| RSX↔present value cycle | Only committed values are published and waited on |
| Present-thread lock inversion | None found. The present thread reads the overlays only under the overlay manager's lock (`MTLPresent.cpp:217, 237, 343`) |
| Drop policy, skip/no-acquire frames, stale drawables | Each path either signals or never queues a wait |

**Fastest discriminator.** Run at probe level ≥2 and capture a full log.
- *No loss line:* S-3 or S-4.
- *Loss followed by an access violation:* S-2 (or S-6) plus S-1.

---

## 4. New correctness bugs (verified)

### B-1 · L-34 shifts every depth-scale read by one pixel · **Medium**

- **Where:** `MTLBlit.cpp:83` and `:106`: `uint2(floor((position.xy + 0.5) * src_uv.zw))`.
- **Why it's wrong:** Metal's fragment `[[position]]` is already the pixel centre (i + 0.5). At 1:1 this reads texel i+1 and clamps at the edge. At a 2× downscale it reads 2i+2 instead of 2i+1.
- **Impact:** every F-4 depth/z24s8 scaled readback.
- **Fix:** revert to `uint2(position.xy * src_uv.zw)`. Review FINAL's L-34 premise was wrong.

### B-2 · Interpreted draws skip the depth-bounds and sample-mask tests · **Medium**

- **Where:** `fragment_key.ctrl |= DEPTH_BOUNDS_EMULATION / SAMPLE_MASK_EMULATION` (`MTLDrawPrepare.cpp:1803, 1812`). But `build_request(…, m_ctx->program.fragment_program, …)` (`:1871`) passes the unmodified program.
- **Why it's wrong:** the refusal at `MTLShaderInterpreter.cpp:720-726` never sees the depth-bounds bit, and sample mask isn't in that list at all. Every interpreted draw runs without either test, including every draw in interpreter-only mode.
- **Fix:** pass the effective `ctrl`, meaning `fragment_key.ctrl`, into `build_request`. Add `SAMPLE_MASK_EMULATION` to the refusal mask, or implement both tests in the interpreter.

### B-3 · Copied ABGR4 textures are rotated twice · **Medium**

- **Background:** after F-3, uploads keep the guest word, and the A4R4G4B4 sampling swizzle is the identity (`MTLFormats.cpp:1112-1118`). Host R holds guest A, which gives the ARGB order the shared remap expects.
- **Where:** the copy planner still applies `typeless_shuffle::abgr4_to_host/abgr4_to_guest` (`:660-685`, used at `:726-758, 806`). These are the `rsx_permute_abgr4_*` kernels at `MTLCommandRecorder.cpp:194-204`.
- **Why it's wrong:** any typeless copy or conversion into or out of ABGR4 lands rotated by one nibble.
- **Fix:** make `abgr4` the identity in both planner functions and delete the kernels. Delete the dead `packed_layout_names_from_lsb` and the stale "forces the RGB swap" comment (`MTLFormats.cpp:99`).
- **Test:** a unit test that copies an R5G6B5 render target into an A4R4G4B4 view and samples a known pixel.

### B-4 · Store-action elision breaks the Metal API contract · **Medium**

- **Where:** `apply_store_plan` calls `setColorStoreAction / setDepthStoreAction / setStencilStoreAction(DontCare)` (`MTLCommandRecorder.cpp:3623-3647`) on encoders whose descriptors say `StoreActionStore` (`MTLCommandRecorder.cpp:1038, 1150, 1157, 1224, 1284, 1291`).
- **Why it's wrong:** Apple: *"A render command encoder created with a non-`MTLStoreActionUnknown` store action cannot have its store action changed after creation."* ([Metal Programming Guide, Deferred Store Action](https://developer.apple.com/library/archive/documentation/Miscellaneous/Conceptual/MetalProgrammingGuide/WhatsNewiniOS10tvOS10andOSX1012/WhatsNewiniOS10tvOS10andOSX1012.html)). The likely outcome is either a validation assert or a silent no-op, in which case the elision saves nothing.
- **What is sound:** the elision decision itself. It only elides when the very next encoder is a render pass that overwrites the same image, level, slice and render area without loading or resolving it.
- **Fix:**
  - Create framebuffer passes with `StoreActionUnknown`, and always set the final action in `close_encoder`, including `Store`.
  - Remember that the depth and stencil actions must both be Unknown or both known; validation rejects a mix ([MoltenVK #2312](https://github.com/KhronosGroup/MoltenVK/issues/2312)).
  - Run once with `MTL_DEBUG_LAYER=1`.
- **Latent bug to fix at the same time:** `describe_pass` compacts the colour slots (`use.color[use.color_count++]`, `:3043`), but `apply_store_plan` uses that compacted position as the Metal attachment index (`:3631-3637`). Store the real attachment index in `attachment_use`.

### B-5 · One global present gate holds back every deferred release · **Medium (memory on 8 GB)**

- **Where:** `collect_releases` returns for **every** entry while `!external_fence_ready()` (`MTLResourceManager.cpp:1002`). The same gate guards `surface_cache::trim` (`MTLSurfaceCache.cpp:321`) and `is_reusable_now` (`MTLSurface.h:110`).
- **Why it hurts:**
  - The flip takes the hold (`MTLPresentFrame.cpp:1528`), and it stays held until the present commit completes on the GPU, after its drawable wait.
  - Whenever the present queue is busy, nothing is reclaimed. That includes the full-frame snapshot texture allocated on every flip, upload-ring growth, retired views and invalidated surfaces.
  - M-1 is effectively a no-op under load.
  - The per-entry second fence (`defer_release(alloc, event, value)`) exists but is never passed.
- **Fix:**
  - Stamp each release with the present sequence current at defer time, and test per entry.
  - Only the snapshot textures need the present gate. Surfaces never do, because present reads snapshots.
  - Replace the per-flip `new_texture` snapshot with a 3-entry ring keyed on size and format.

### B-6 · Overlays retired on both threads leak present-side images · **Low-Medium**

- **Where:** the RSX flip calls `retire_overlays` (`MTLPresentFrame.cpp:1310`), and the present worker calls it again (`:1578`). `retire_overlays` ends in `overlays->dispose(uids)` (`MTLPresent.cpp:249`), which empties the manager's shared dirty list.
- **Why it's wrong:** whichever output tier retires first wins. The other never calls `remove_temp_resources` for those uids, so its temporary images leak.
- **Fix:** retire on the present thread only, or have both tiers remove their temporary images before one owner disposes.

### B-7 · Display-link pacing drops frames after 2 ms · **Low-Medium**

- **Where:** `drawable_handover_timeout = 2ms` (`MTLPresenter.cpp:217-218`).
- **Why it matters:** any display-link lag drops the frame, which causes judder, and vsync no longer applies back-pressure.
- **Fix:** wait up to one refresh interval, or let the display link drive composition.

### B-8 · The copy-barrier skip misses write-after-read · **Medium**

- **Where:** `489d3987e` tracks only `write_hit` and `read_hit` (`MTLCommandRecorder.cpp:3263-3266`).
- **Why it's wrong:**
  - A write to a resource that an earlier dispatch in the same encoder *read* skips its barrier.
  - Identity is the raw pointer, so stencil and format views never match their root texture.
- **Fix:** track a read set per encoder, and key both sets on the root `MTL::Resource`.

### B-9 · Interpreter-only mode waits 2 s per new variant · **Low**

- **Where:** the 2000 ms wait at `MTLDrawPrepare.cpp:1919`, on the RSX thread.
- **Fix:** with the interpreter compiled at boot (M-20), this wait should never be needed. Remove it after M-20.

### B-10 · Recorder registry can dangle after a loss (dev only) · **Low**

- **Where:** recorders register in `init` (`MTLCommandRecorder.cpp:161`) and unregister only in `shutdown()` (`:2329`). The device-lost path never shuts down the present recorder.
- **Effect:** a second loss runs `dump_peer_witnesses` on freed memory.
- **Fix:** unregister in the destructor.

### B-11 · F-4 staging zero uses the clamped height · **Low**

- **Where:** `MTLTextureCache.cpp:906`.
- **Why it's wrong:** short rows flush stale pooled bytes to guest memory.
- **Fix:** zero `rsx_pitch × readback_height`, not the clamped rectangle.

### B-12 · Unnormalized samplers are forced to Nearest · **Low**

- **Where:** `MTLSamplerState.cpp:379-380`.
- **Why it's wrong:** Metal only requires min == mag, so bilinear filtering on RECT/unnormalized textures is lost.
- **Fix:** use the guest mag filter for both.

### B-13 · The RSX thread faults on its own protected pages every frame · **Medium (open defect)**

- **Where:** `MTLSync.cpp:340-351`, in production code: *"TODO: the RSX thread faults on this page while it owns it, every frame, and the access that reaches a protected page is still to be found."*
- **What happens:** each such fault flushes in place. With Write Color Buffers on, as Demon's Souls requires, a flush is a full GPU drain (P-3). Each fault also logs a `notice` line in release builds.
- **Most likely cause:** a CPU read on the RSX thread (vertex fetch, a CPU-side texture decode, or a label) of a range that `lock_memory_region(…, true)` protected for a colour target.
- **2026-12-06 capture narrows this.** Both stall runs do log a per-frame `access violation 0xc13ab840, writing 0`, but it is the **guest-thread** form (`can_flush == false`, no `on the RSX thread` suffix), and both runs record **zero** RSX-thread faults. The 1 KiB `16x16` target is Demon's Souls' dynamic-exposure buffer, read by the guest through the deferred `producer_wait` path; the cost is P-3, measured in §15.9. The RSX-thread branch itself remains unobserved, so the production TODO above should not be attributed to this address.
- **Fix:** log the faulting address against `surface_cache` / `texture_cache` lookups once (dev), find the reader, and either:
  - flush explicitly through `flush_if_cache_miss_likely` before the read, batched once per draw like VK; or
  - route the read through the GPU copy path.

  Demote the log line to `trace`. When the RSX-thread branch is finally observed, apply the same split there; the guest-thread path needs P-3's value-scoped wait first.

### B-14 · M-14 archive rotation: the idle window is not continuous · **Low**

- **Where:** `maybe_rotate_archive` runs only when the job registry is idle (`MTLGSRender.cpp:811-814`), and `m_idle_since` is never reset by a busy period.
- **Effect:** generation 0 is flushed once, synchronously on the RSX thread. Pipelines compiled later reach disk only at exit, so a crash loses the cache.
- **Fix:** reset the idle window when the registry is busy, and serialize the archive on a background thread.

---

## 5. Performance: ranked causes and fixes

**Build matters.** P-1 and P-9 exist only on `metal4-dev`; every other item also hits release builds.

### P-1 · PPU JIT call after every guest store · **Dev only · biggest single factor**

**Where**
- `PPUTranslator.cpp:992-1007` (every `WriteMemory`), `:3756` (STVLX) and `:3792` (STVRX) emit `Call("__ppu_stage_watch", …)`, registered at `PPUThread.cpp:5200`.
- `vm.h:349` adds `fp_stage_watch_write` to every HLE `vm::write`.
- Each call checks a `call_once` plus a static flag (`vm.cpp:2561`).

**Cost**
- LLVM must treat the call as reading and writing all memory. Vector registers are spilled around it and loads can't be hoisted, so memcpy-style loops make one call per 8–16 bytes.
- Estimated 15–40% of PPU throughput, and several times slower inside copy loops. When the PPU falls behind, cellAudio underruns, which matches the audio stutter.

**Two traps**
1. `RPCS3_METAL_DIAGNOSTICS=OFF` does not remove the hook. EXCISE ranges aren't preprocessor-gated.
2. The PPU object name `"v10-kusa-…"` (`PPUThread.cpp:5838`) sits **outside** EXCISE. Release builds use the same `v10` tag and can load dev-built objects that reference `__ppu_stage_watch`, a symbol release doesn't register.

**Fix plan**
1. Emit the call only when `RSX_FP_STAGE_WATCH` or `RSX_FP_LEDGER` is set at translation time, and add that flag to the PPU cache settings hash.
2. Gate `vm.h:349` behind `#if RSX_FP_WATCH_BUILD`.
3. Give dev objects a distinct tag (`v10-dev-…`), inside an EXCISE range, so release falls back to `v10-…` (X-4).
4. Tell testers to clear the PPU and SPU caches once.

### P-2 · Conditional rendering on the CPU and ZCULL reads that drain the GPU · **Release · High**

**Where**
- `MTLDevice.cpp:988`: `supports_hw_conditional_render = false; // bring-up: CPU skip`. Every evaluation reaches `zcull_ctrl->read_barrier` (`RSXCoreRenderer.cpp:353-367`).
- That leads to `get_occlusion_query_result`, then `flush_for_readback`, which commits and waits for everything (`MTLZCULL.cpp:278-280`).
- "Accurate ZCULL stats" defaults to true. That disables the early exit (`RSXZCULL.cpp:571`) and selects Counting mode (`MTLZCULL.cpp:146`).
- FlushPipe label releases call `thread::sync()`, which then runs `zcull_ctrl->sync` (`nv47_sync.hpp:65`, `RSXThread.cpp:1655`).

**Cost.** Each forced read is a full CPU↔GPU serialization of 0.5–3 ms. That includes polling slack: `await_value` spins 256 times, then sleeps 50 µs, and macOS rounds that up to 60–100 µs.

**Fix plan**
1. Emulate hardware conditional render.
   - Bind the visibility buffer and the predicate index as a vertex-stage argument. The `conditional_render_predicate` slot already exists (`MTLArgumentBinds.h:26, 144`).
   - When the referenced count is 0, write `position = float4(NaN)`, or set `[[clip_distance]] < 0`.
   - Set `supports_hw_conditional_render = true`, so the shared code takes the no-wait path.
2. Wait on the event instead of polling. Use `MTLSharedEvent::waitUntilSignaledValue(value, timeoutMS)` (macOS 15+), falling back to `notifyListener` plus a condition variable.
3. Fix S-3; the shared hint logic then commits before the read.

### P-3 · Readbacks wait for the whole open buffer, not their own copy · **Release · High for Demon's Souls (Write Color Buffers on)**

**Where**
- With Write Color Buffers on, colour targets are locked for flushing (`MTLGSRender.cpp:1055-1062`), and stale targets are flushed speculatively (`:957-961`).
- `copy_texture` records the copy into the *open* buffer and sets `m_readback_cmd = &cmd` (`MTLTextureCache.cpp:1128`).
- When the guest touches the page, `map_synchronized` calls `m_readback_cmd->flush_for_readback()` (`:1145`). That commits *everything recorded since*, including the draws after the copy, and waits for all of it (`MTLCommandRecorder.cpp:2938-2949`).
- If the copy's commit had already been submitted, the wait is still for the newest work.
- Three branches block synchronously inside `copy_texture` itself, bypassing the speculative design entirely: depth (`:970`), packed 16-bit colour (`:1013`) and R6G5B5 (`:1057`).
- Demon's Souls reads its colour buffer on the CPU (dynamic exposure). That is why Write Color Buffers is required and why the "Disable Dynamic Exposure" patch lets you turn it off ([wiki](https://wiki.rpcs3.net/index.php?title=Demon%27s_Souls)).

**Cost.** One or more full-frame GPU drains per frame on the RSX thread, plus the guest thread blocked in `producer_wait` for the same time.

**Fix plan**
1. In `copy_texture`, store `m_copy_value = cmd.open_commit_value()` instead of a recorder pointer.
2. In `map_synchronized`:
   - if `m_copy_value <= cmd.last_committed_value()`, just `await_value(m_copy_value)`, which is usually already signalled and costs nothing;
   - otherwise commit, but wait only for `m_copy_value`.
3. Move the CPU encodes for depth, packed 16-bit and R6G5B5 into `map_synchronized`, the way `m_deferred_swap_*` already works. Better still, do them on the GPU as compute shuffles next to `swap_bytes`. Then `copy_texture` never blocks.
4. VK model: speculative copies land in the current command buffer, a flush at the frame boundary submits them, and the map waits on that buffer's fence (`VKTextureCache.h`, `vk::cached_texture_section::flush`).

### P-4 · Interpreter refusals compiled synchronously on the RSX thread · **Release · High during spawn**

**Where**
- `MTLDevice.cpp:982` sets `supports_hw_renormalization = false`, so every packed 16-bit texture gets `TEXTURE_FORMAT_CONVERT`.
- The interpreter refuses that bit, along with depth-range and depth-compare emulation, logic op, programmable blend, shadow and MSAA textures, and more (`MTLShaderInterpreter.cpp:706-773`).
- Refused programs run `build_real(false)`, a synchronous `newRenderPipelineState` on the RSX thread (`MTLDrawPrepare.cpp:1934-1937`).
- Depth-range emulation forces synchronous compiles outright (`:1790-1791`).
- Each new interpreter variant may also wait 250 ms (`:1900-1908`).

**Cost.** 5–50 ms per first-seen refused program. A burst at spawn becomes hundreds of milliseconds with the FIFO stopped, and the audio drops out.

**Fix plan**
1. Implement renormalization and shadow compare in the interpreter. Both are a few ALU operations.
2. For anything still refused, skip the draw, as plain `async` does, instead of compiling synchronously.
3. Lower the link wait to one frame (16 ms).
4. Long-term, link interpreter pipelines through **flexible render pipelines** (Metal 4, [WWDC25 254](https://developer.apple.com/videos/play/wwdc2025/254/)), so attachment-format variants specialize cheaply.

### P-5 · Thread QoS is cancelled and compile workers compete for the P-cores · **Release · Medium-High on 2P+4E**

**Where**
- `Utilities/Thread.cpp:2854-2856` calls `pthread_attr_set_qos_class_np(USER_INTERACTIVE)`, then `setschedpolicy(SCHED_RR)` and `setschedparam(99)`.
- Apple's libpthread takes the sched-param path once `schedset=1` and drops the QoS ([pthread.c](https://github.com/apple-oss-distributions/libpthread/blob/libpthread-535/src/pthread.c), [qos.h](https://github.com/apple-oss-distributions/libpthread/blob/main/include/pthread/qos.h)).
- This is upstream code. The fork's fix, `43c652f90`, exists only on `origin/cpu-native-p1`.
- Pipeline link workers are plain `std::thread` with no QoS (`MTLProgramPipeline.cpp:584, 607`). The pool is sized to `maximumConcurrentCompilationTaskCount` (`MTLGSRender.cpp:418-420`), and `setShouldMaximizeConcurrentCompilation(true)` is set (`MTLDevice.cpp:268`).

**Fix plan**
1. Cherry-pick `43c652f90`: QoS only, no `setschedparam` on Darwin. Apple's guidance is to replace `setschedparam` with QoS ([tuning guide](https://developer.apple.com/documentation/apple-silicon/tuning-your-code-s-performance-for-apple-silicon)).
2. Have link workers call `pthread_set_qos_class_self_np(QOS_CLASS_UTILITY, 0)`.
3. Default the pool to 2 on machines with ≤2 P-cores, and skip `setShouldMaximizeConcurrentCompilation` there.

### P-6 · Full depth copy on every depth-bounds draw · **Release · Medium (regression from M-12)**

**Where.** `mirror_depth` (`MTLSurface.cpp:239-260`) runs per draw (`MTLDrawPrepare.cpp:2164-2167`). It opens a compute encoder, which ends the render pass, then copies the whole depth surface with no caching.

**Cost.** On a tile-based GPU, each split stores and reloads every attachment.

**Fix plan**
1. Cache the mirror against a depth-write generation that `surface` bumps whenever a pass with depth writes closes. Copy only when it has changed.
2. Better: on Apple GPUs, read depth with programmable blending, or from tile memory in the fragment stage. That needs no copy and no pass split.

### P-7 · No vertex cache on Metal · **Release · Medium**

- **Where:** `emit_geometry` re-converts and re-uploads vertex data on every draw. "Disable Vertex Cache" has no effect.
- **Fix:** port `rsx::vertex_cache` the way VK uses it (`VKVertexBuffers.cpp:252-283`), keyed on guest range, format and stride, and invalidated through the existing write-barrier path.

### P-8 · Barriers and pass splits · **Release · Medium**

- **All-stages barrier on every encoder close.** `close_encoder` emits a consumer `StageAll` (`MTLCommandRecorder.cpp:3714-3715`). That stops the next pass's vertex work from overlapping the current pass's fragment work. Narrow it to the stage the next encoder actually uses.
- **Labels open a copy encoder per pass.** `flush_label_writes` can open a copy encoder at each pass boundary. Write labels from the render encoder (a tiny vertex-less draw, or `setBytes` plus a store), or batch them once per commit.
- **Three write-barrier loops (P-16).** Merge them into one.

### P-9 · Uncached `getenv` on hot shared RSX paths · **Dev only · Low-Medium**

- **Where:**
  - `ProgramStateCache.cpp:718, 762, 891, 924, 1027`, on every fragment-constant upload;
  - `RSXProgramWriteWatch.h:106`;
  - `nv308a.cpp:123`;
  - `RSXGraphEngine.cpp:1057, 1576`.
- **Fix:** cache each one in a `static const bool`.

### P-10 · Compile backlog walk · **Release · Low-Medium**

- **Where:** `pipeline_jobs::advance()` walks every job under a mutex once per draw clause during a backlog (`MTLProgramPipeline.cpp:922-1028`).
- **Fix:** link workers push completed jobs onto a ready queue, and the RSX thread drains only that queue.

### P-11 · Memory: upload ring and snapshots never shrink · **Release · Medium on 8 GB**

**Where**
- The per-slot upload ring doubles on demand and never shrinks (`MTLCommandRecorder.cpp:3335-3360`), across 3 slots.
- A texture-streaming spike at spawn leaves three oversized shared buffers for the whole session.
- Together with B-5, which stalls reclamation, and a full-frame snapshot texture per flip, this pushes an 8 GB machine toward compression and swap. Performance degrades over time.

**Fix**
- Shrink to the high-water mark of the last N frames, once the timeline proves the slot idle.
- Cap the ring and fall back to a dedicated transient buffer for outliers.
- Fix B-5.
- Ring the snapshots.

**Quick check.** Watch RPCS3's memory in Activity Monitor across 10 minutes of play. Steady growth confirms the problem.

### P-12 · Smaller items

- **`setVisibilityResultMode` on every draw** (`MTLDrawEmit.cpp:3202`). Cache it per encoder, keyed on the recorder's encoder stamp rather than the pointer, which the code already notes is unsound.
- **The instanced-constants path** zero-initializes an 8 KB `std::array` on the stack per instanced draw (`MTLDrawPrepare.cpp:2548`), even when `restore_constant_file` is false.
- **The guest-import lookup** is a linear scan of up to 1024 entries (`MTLResourceManager.cpp:771-785`). Use a page-indexed map.
- **The global `texture_view_generation`** re-resolves every unit whenever any view is retired. Make it per unit or per texture.
- **Scaled readbacks** allocate a new helper texture per call (`MTLTextureCache.cpp:739-749`), despite the "pooled temporary" comment. Use the temporary pool.

---

## 6. Hacks and workarounds to call out

| # | Hack | Where | Why it's a problem | Action |
|---|---|---|---|---|
| H-1 | DeS-specific epilogue-scale/halves constant rewrite selected by `probe::variant` string compares per draw | `MTLDrawEmit.cpp:2001-2054` (EXCISE) | Game-specific shader-constant surgery in the draw path | Delete. The rendering is fixed without it |
| H-2 | `RSX_FP_LITERAL_FIX`: guess that a float lane is byte-reversed if its reversal "looks plausible" | `ProgramStateCache.cpp:755-800+` (shared with VK/GL; EXCISE) | A heuristic correction in the constant uploader | Delete, now that the root cause (staging, F-3) is fixed |
| H-3 | Production behaviour (the early exit on device loss) inside `EXCISE-BEGIN fault-witness-wait-stop` | `MTLCommandRecorder.cpp:2272-2284` | Release builds lose the early exit and wait the full 10 s | Move the check out (S-1 step 4) and add scrubber rule X-1 |
| H-4 | `supports_hw_conditional_render = false // bring-up` | `MTLDevice.cpp:988` | Left over from bring-up; forces CPU drains | P-2 |
| H-5 | Interpreter waits: 250 ms / 2000 ms timed waits, then a synchronous compile | `MTLDrawPrepare.cpp:1766, 1906, 1919, 1936` | Masks missing interpreter features with stalls | P-4, B-9 |
| H-6 | `await_value`: spin, then `sleep_for(50µs)`, with a 10 s timeout | `MTLCommandRecorder.cpp:2264-2296` | Polling instead of a blocking event wait | P-2 step 2 |
| H-7 | Fragment block key built by XOR (`ucode_hash ^ ctrl<<32 ^ …`) and never verified | `MTLDrawPrepare.cpp:2099-2103` | A collision would silently run the wrong program | Use a 128-bit hash, or compare the stored ucode on hit |
| H-8 | Sync-hint rate limit whose comment claims VK parity | `MTLSync.cpp:104-132` | The comment is wrong, and the limit causes S-3 | S-3 |
| H-9 | Global external fence for every release | `MTLResourceManager.cpp:972-985` | A blunt instrument that defeats trimming | B-5 |
| H-10 | `TODO: the RSX thread faults on this page … every frame` | `MTLSync.cpp:340` | A known defect shipped with a notice-level log | B-13 |
| H-11 | `Metal Depth Bias Scale` user setting | `system_config.h:196`, `MTLEncoderState.cpp:158` | A tuning dial for a conversion bug, exposed to users | Find the correct depth-bias conversion, then remove the setting |
| H-12 | Shared `v10` PPU cache tag across dev and release | `PPUThread.cpp:5838` | Dev and release objects can be mixed | X-4 |
| H-13 | `release/metal4` is stale: one old squashed commit | — | Users test old code | X-7 |

---

## 7. Code that isn't industry grade and should be rewritten

1. **`emit_geometry` (2,257 lines) and `end_draw` (1,686 lines).**
   - Split into a staged pipeline: *resolve* (pure, no GPU), *stage* (uploads into the ring), *bind* (encoder state diffing) and *encode*.
   - Each stage gets a struct input and output, and is unit-testable without a device.
   - Target: no function over 200 lines.
   - `present_frame` (793), `resolve_sampler_state` (471), `copy_texture` (457) and `upload_texture_data` (430) need the same treatment.
2. **Synchronization model.**
   - Replace polling (`await_value`) and the ad-hoc `label_commit_due`, deadline and rate-limit flags with one **timeline scheduler**. Every CPU-visible dependency (labels, queries, readbacks, present) becomes a `(value, callback)` entry.
   - The scheduler commits when a dependency is requested and nothing would otherwise commit, and waits with `waitUntilSignaledValue`.
   - That removes S-3, S-4 and P-3 by construction.
3. **Device-loss lifecycle.** Write an explicit state machine (`running → lost → draining-CPU-state → replaced`) with a CPU-only teardown path that every subsystem implements: `unprotect_all_cpu`, `fail_pending_requests`, `stop_threads`. See S-1.
4. **Resource lifetime.** Release each resource once *every* timeline that touched it has passed. Use per-entry fences, built on Metal 4's untracked model with residency sets ([Understanding the Metal 4 core API](https://developer.apple.com/documentation/metal/understanding-the-metal-4-core-api)). Remove the global external fence and `is_reusable_now`'s present gate.
5. **Render-pass model.**
   - Build a real per-frame render graph: declare passes, then compile load/store actions, barriers and transient attachments.
   - Use `StoreActionUnknown` throughout, and `MTLStorageModeMemoryless` for transients such as the depth mirror and MSAA intermediates.
   - Replace the after-the-fact pass graph (B-4).
6. **Shader strategy.**
   - The interpreter as the universal fallback is right (Dolphin's ubershader model), but it needs feature parity with the recompiler for common bits (renormalization, shadow, depth bounds), bounded execution (S-2), and verified keys (H-7).
   - Precompile interpreter pipelines through `MTL4PipelineDataSetSerializer` archives ([Apple](https://developer.apple.com/documentation/metal/mtl4pipelinedatasetserializer)).
   - Specialize attachment formats through flexible pipelines.
7. **Bindless and argument buffers (A-4).** Move textures and samplers to argument-buffer tables indexed by unit. Most per-draw sampler re-resolution and the global view generation go away.
8. **Comment hygiene (L-7, X-3).**
   - 672 comment lines carry review IDs (HLD-04 §3.6, R3-34, N38, A-5…) and 277 carry `file:line` citations that rot.
   - Rewrite them to state the constraint and drop the provenance.
   - The scrubber should enforce this (X-3).

---

## 8. Release scrubber: ideas to make release branches cleaner, faster and user-ready

The current tool (`.metal4-release-scrub.py`, 1,656 lines) is solid. It removes code as syntactic units, then checks forbidden tokens, orphans and emptied bodies, and has a selftest. CI runs `selftest`, `check`, `apply` and `verify` on Ubuntu. These additions close the remaining gaps:

**X-1 · Validate explicit EXCISE ranges**
- **Problem:** `collect_explicit_ranges` (`:999-1017`) trusts every `EXCISE-BEGIN/END` range. The docstring says rule 5 may not delete `return`/`break`/`continue`/`goto`, but nothing enforces it. 46 ranges currently contain control flow. One of them is H-3, whose removal changes release behaviour.
- **Fix:**
  - Run `validate_code_unit` over every explicit range.
  - Require a reason for the exceptions: `// EXCISE-BEGIN tag allow-control-flow: <why>`.
  - Report a range that assigns production state (`production_writes`) as NEEDS-REVIEW.

**X-2 · Check that dev and release behave the same**
- **Problem:** dev-only behaviour switches (`probe::variant`, `getenv("RSX_FP_…")`, `MTL_PROBE_VARIANT`) live in EXCISE today. If a fix ever depends on one, release silently regresses.
- **Fix:**
  - Add a `parity` subcommand. It greps the excised spans for `probe::variant(`, `getenv(` and `MTL_PROBE` reads, and requires each to be gated on a dev-only condition (the `if` condition must be diagnostic, using `condition_is_diagnostic`).
  - Fail any span that changes state unconditionally.
  - At runtime, have the dev build log a one-line warning at boot if any variant or environment switch is active, so test results can't be confused with release behaviour.

**X-3 · Clean the prose in comments and user-visible strings**
- **Problem:** release currently ships internal review IDs and `file:line` citations in comments.
- **Fix:**
  - Add a `prose` lint (warn, then fail) for comments matching `\b(?:[A-Z]{1,3}-\d+|R\d-\d+|N\d{2}|HLD-\d+|LOG-FINDINGS|DEVIATIONS-[A-Z]+|RR\d-)` and `\b\w+\.(cpp|h|mm):\d+`.
  - Optionally add a `--strip-provenance` transform that deletes the parenthetical `(VKGSRender.cpp:1234)` and `(A-5)` fragments.
  - Fail any `rsx_log.*` string that contains a review ID, so users never see "R7" or "N52" in logs.

**X-4 · Keep dev and release caches apart**
- **Fix:**
  - Put a dev cache suffix inside an EXCISE range: `#define RPCS3_CACHE_FLAVOUR "-dev"`, which release leaves undefined and so defaults to `""`.
  - Use it in the PPU object name (`PPUThread.cpp:5838`), the SPU cache name, the Metal shader-cache directory and the pipeline-archive name.
  - In `verify`, assert that every cache-tag string in release lacks `-dev`.

  Dev and release can then never load each other's objects (H-12).

**X-5 · Hide dev-only settings in release**
- **Problem:** "Metal GPU Capture Frame" survives into release (`system_config.h:194`, `settings_dialog.cpp:1524`, `tooltips.h:62`), but its whole implementation is excised (`MTLStats.cpp:19-127`, `mtl-gpu-capture`). It's a dead setting with an "F12 starts a capture" tooltip that does nothing.
- **Other candidates:** "Metal Diagnostics Overlay" can stay as a user-facing performance HUD. "Metal Depth Bias Scale" (H-11) should go.
- **Fix:**
  - Add `DELETE_SETTINGS = {"Metal GPU Capture Frame": ("system_config.h", "emu_settings_type.*", "settings_dialog.cpp", "tooltips.h", "settings_dialog.ui")}`, with a `.ui` XML transform.
  - Or mark the `cfg` entry `// TODO(excise)`, and add rules for Qt `.ui` and `emu_settings_type` table rows.
  - Add a `verify` check: every `g_cfg.video.metal_*` key in release must have at least one reader in non-test source.

**X-6 · Make CI prove the release tree builds and runs**
- **Problem:** CI runs on `ubuntu-latest` with no `--build-cmd`, so it never proves the scrubbed tree compiles.
- **Fix:**
  - Add a `macos-15` (or newer) job that scrubs, configures `-DRPCS3_METAL_DIAGNOSTICS=OFF -DCMAKE_BUILD_TYPE=Release`, builds `rpcs3` plus `rpcs3_test`, and runs the Metal unit tests: the interpreter-to-MSL test, the pass-graph test, the format tests, and the B-3 copy test once added.
  - Cache ccache between runs.
  - Optionally compile all interpreter variants to a `.metallib` in CI, so shader regressions fail CI rather than surfacing on first use.

**X-7 · Generate release commits without force-pushing**
- **Fix:**
  - `apply` writes the scrubbed tree into a temporary index (`GIT_INDEX_FILE`) and calls `git commit-tree <tree> -p <previous release/metal4 head> -m "<generated message>"`.
  - The generated message carries the dev commit, the scrub manifest hash, and the excised unit and file counts.
  - Push it as a **fast-forward** of `release/metal4`. No force-push is needed, history stays linear, and each release commit maps back to its dev commit.
  - Trigger it from `workflow_dispatch` or a `release-*` tag.

**X-8 · Default release builds for speed**
- Have the scrub set `option(RPCS3_METAL_DIAGNOSTICS … OFF)`, or delete the option entirely.
- Have it remove `MTL_DEBUG_LOGS` / `MTL_PERF_ENABLED` defaults of `1` from any surviving header.
- Assert in `verify` that no `std::getenv` call remains in `rpcs3/Emu/RSX/**` outside an allowlist, and that the release has no `rsx_log.notice` on per-draw or per-fault paths. This is a grep of `MTLDraw*.cpp` / `MTLSync.cpp` for `notice(`; B-13's log line would fail it.

**X-9 · Write a scrub manifest and a size budget**
- `apply --json` already exists. Commit the manifest summary (counts per file) into the release commit message, and fail if MTL release lines grow more than N% without a `size-budget` bump.
- At 46k lines (up 9% since FINAL), the backend is above the size a human can maintain.

**X-10 · Small cleanups**
- Drop the stale `test_rsx_metal4_dials.cpp` from `DELETE_FILES`; the file is already gone.
- Make `DELETE_PREFIXES` cover `docs/research/review/` explicitly. It already does through `docs/research/`; add an assertion that the review docs are never referenced from shipped files.
- Fix the joined-line artifact `{\t\t// TODO(excise)` at `MTLCommandRecorder.cpp:3650` and add a lint for it, because the scrub otherwise leaves a dangling `{` line with trailing tabs.

---

## 9. Implementation plan (ordered, each one PR)

| PR | Content | Risk | Validates by |
|---|---|---|---|
| 1 | **S-2:** interpreter bounds (header length, guard, re-hash). Shared GLSL, so upstream it as well | Low | Cold-cache spawn ×5 in `async_with_interpreter` |
| 2 | **S-1 + H-3:** CPU-only teardown on loss, fail pending flushes, stop presenter threads, early exit on loss moved out of EXCISE | Medium | Debug-key loss injection mid-game |
| 3 | **S-3 / S-4:** never drop `zcull_sync`; commit every label type; idle-FIFO backstop | Low | Spawn ×10; no freezes without a loss line |
| 4 | **B-1, B-2, B-3, B-11, B-12:** one-line or small correctness fixes, plus unit tests | Low | Unit tests and visual check |
| 5 | **B-4:** `StoreActionUnknown` contract; attachment-index fix; run under the validation layer | Medium | `MTL_DEBUG_LAYER=1` clean frame |
| 6 | **P-1 + X-4:** PPU hook only at translation time when enabled; dev cache flavour | Low | PPU fps A/B on the same scene |
| 7 | **P-3:** readbacks wait for their own commit; depth/packed/R6G5B5 encodes deferred to map or the GPU | Medium | Overlay "waits/readbacks" counters before and after |
| 8 | **P-5:** QoS fix (`43c652f90`), worker UTILITY QoS, pool of 2 on ≤2 P-cores | Low | Instruments: thread states and core residency |
| 9 | **P-4:** interpreter renormalization and shadow; skip instead of compiling synchronously; 16 ms link wait | Medium | Interpreter refusal count → near 0 |
| 10 | **P-6:** depth-mirror generation cache | Low | Pass-split count per frame |
| 11 | **B-5 + P-11 + B-6:** per-entry release fences, snapshot ring, ring shrink, single overlay owner | Medium | 30-min memory plot flat |
| 12 | **P-2:** GPU conditional render; `waitUntilSignaledValue` | Medium-High | ZCULL drains per frame → 0 |
| 13 | **B-13:** guest-thread exposure read is confirmed and costed (§15.9); P-3's value-scoped wait removes the per-frame drain. The RSX-thread self-fault still needs one capture in which its line appears | Medium | "access violation … on the RSX thread" count → 0; `texture/readback wait` < 0.5 s / 300 frames |
| 14 | **P-7:** vertex cache | Medium | RSX CPU time per frame |
| 15 | **X-1 … X-10:** scrubber hardening and macOS release CI | Low | CI green on scrubbed build |
| 16+ | §7 rewrites: timeline scheduler, render graph, draw-pipeline split, bindless | High | Incremental, behind flags |

---

## 10. What you can try today

**Build**
- Measure on a **release** (scrubbed) build, or rebuild dev with the P-1 hook removed.
- Clear the PPU, SPU and shader caches when switching between dev and release (H-12).

**Shader**
- Mode `async`, not `async_with_interpreter`, until S-2 lands. It avoids the interpreter hang and the synchronous refusal compiles.
- Expect pop-in on a cold cache. Warm the cache once.

**ZCULL**
- Relaxed ZCULL Sync **on**.
- Accurate ZCULL stats **off**. This enables the early exit and Boolean visibility mode.

**Labels.** Keep Allow Host GPU Labels **off** (S-4).

**Write Color Buffers**
- Keep it **on**; the Archstone load freezes without it.
- Or turn it **off** together with the **Disable Dynamic Exposure** patch, which is about 20% faster and avoids most of P-3 ([wiki](https://wiki.rpcs3.net/index.php?title=Demon%27s_Souls)).

**GPU**
- Shader Compiler Threads **2**.
- Resolution 100%.
- MSAA disabled; the interpreter has no MSAA.
- Multithreaded RSX off.
- Emulate Special Depth Comparison / Extended Depth Range off (P-4, P-6).

**CPU**
- SPU block size **Safe**.
- Max SPURS threads: try 4, then 3, checking load screens each time.
- Preferred SPU threads: 2–3.
- Thread scheduler: OS (others are unsupported below 12 threads).

**Audio.** Buffer 100–150 ms with **time stretching on** ([PR #12523](https://github.com/RPCS3/rpcs3/pull/12523)).

**Patches**
- **Unlock FPS** to see the true rate. The in-game counter repeats frames, so "30" can be 15.
- Disable Motion Blur.

**Environment**
- Native full-screen, so Game Mode engages.
- Keep the window visible; the display link stops when occluded.
- Close other apps (8 GB).
- Expect sustained clocks to fall within minutes on the fanless Neo: P-cores settle around 2.9–3.2 GHz ([Ars Technica](https://arstechnica.com/gadgets/2026/03/apple-macbook-neo-review-can-a-mac-get-by-with-an-iphones-processor-inside/), [Notebookcheck](https://www.notebookcheck.net/Apple-MacBook-Neo-Review-Surprisingly-good-and-capable-laptop-for-599-with-one-big-flaw.1247679.0.html)).

---

## 11. Measurement plan

1. **Baseline.** Release build, settings from §10, Unlock FPS patch, Boletaria 1-1 start. Record real fps after 2 minutes and after 10 minutes, which shows thermal drift.
2. **Metal Diagnostics Overlay on.** Read the per-second counters, which show:
   - `waits` / `wait µs` / `readbacks`: P-2 and P-3;
   - `interpreter n/m` and "skipped compiling": P-4;
   - commits per frame;
   - upload bytes.
3. **Instruments.**
   - *Metal System Trace:* GPU idle gaps between command buffers mean CPU drains.
   - *CPU Counters / thread states:* PPU/SPU threads on E-cores mean P-5.
   - *Allocations:* memory growth means B-5 or P-11.
4. **Stall capture.** Probe level 2, full log, then reproduce at spawn and classify by the discriminator in §3.
5. **A/B one variable at a time:** Shader Mode, Write Color Buffers + patch, Accurate ZCULL, compiler threads.

---

## 12. Checked and found sound

- **Pass graph elision decision:** only elides when the very next encoder overwrites the same image, level, slice and render area without loading or resolving it. Copies, readbacks and submits keep every store. The API mechanics were the only defect (B-4), and they are now fixed: every descriptor opens `Unknown` and the close compiles the final action.
- **Present thread data access:** overlays are read only under the overlay manager's lock. The present thread reads snapshots, not live surfaces.
- **Texture handle lifetime:** `~handle` always defers the release (`MTLHandles.h:41`), so the local readback helper in `copy_texture` is not a use-after-free.
- **Fault queue:** `std::list` nodes are stable, and requests are removed only once both received and processed. Shared label path: CPU labels by default, matching VK.
- **Per-draw path:** no heap allocations outside diagnostics. Program and block lookups are hashed. ZCULL mode is applied on every draw, so queries that start mid-pass count correctly.
- **Diagnostics macros with the probe off:** about 1–2 ns each, under 1% of RSX time.
- **Release scrub:** 210 files deleted, 732 units excised, 0 needs-review, 0 residuals, 0 orphans, 0 empty bodies.

---

## 13. Implementation status (this branch)

- **§7.2 synchronization model — the CPU-visible wait and the label dependency
  now have one home.** `MTLTimeline.h` holds the single bounded completion wait
  (`wait_for_value`, with the shared event and the clock injected) and a
  `(value, callback)` dependency queue. `command_recorder::await_value` no
  longer owns a spin/deadline loop, and the deferred-label flag is a dependency
  on the value the boundary commit will signal. The policy is exercised by
  `test_rsx_metal4_scheduler.cpp` without a device.
- **Interpreter depth-bounds and sample-mask parity.** The compiled and
  interpreted fragment paths share the Metal-only `MTL_DEPTH_BOUNDS` /
  `MTL_SAMPLE_MASK` controls; the draw binds the samplerless depth mirror at
  `fragment_depth_input_slot`. Unit tests cover the emitted defines and the MSL
  translation.
- **Interpreter shadow-compare parity.** The interpreter no longer refuses
  `RSX_SHADER_CONTROL_EMULATE_DEPTH_COMPARE`; `interpreter_depth_compare` emits
  `MTL_DEPTH_COMPARE` and the shared body repeats the compiled ROP epilogue's
  one-step compare against the same depth mirror. It is placed before the
  `WITH_DEPTH_EXPORT` write so an exported depth wins, as it does on the
  compiled path. Three tests pin the define, the single shared mirror
  declaration when depth bounds is also active, and that ordering. The remaining
  interpreter refusals are depth-range emulation, logic op, programmable blend,
  shadow and MSAA texture state, and non-emulatable format conversion.
- **Interpreter block keys are verified, not just checksummed (H-7).** Every
  program image now carries a strong FNV-1a `ucode_fingerprint` beside the shared
  rotation-sum `ucode_hash`, both computed once when the program is analysed.
  `MTLProgramKey.h` joins them with the block header fields (length and the four
  per-clause parameters) into a directly-compared, 128-bit identity, so a weak
  checksum collision can no longer select another program's block. The
  fresh-copy path also recomputes both halves against live guest ucode, so a
  rewrite that preserves the rotation sum is still refused. The key lives in its
  own device-free header; `test_rsx_metal4_interpreter.cpp` covers the
  fingerprint's byte and length sensitivity, the fingerprint half of equality,
  and every header field.
- **Release scrub.** The three NEEDS-REVIEW ranges were the producer-ledger
  flags and the per-commit heaviest-draw field, all diagnostic state; the
  scrubber's allowlist now names them (selftest green, `check` clean).
- **Config audit.** The dead per-game Metal keys (`Conservative Metal Barriers`,
  `Metal Depth Bias Scale`, `Metal Interpreter Mode`, `Metal Present Thread`)
  were removed from the live BLUS30443 config; the config-checker log no longer
  dereferences an unset path; and the settings dialog no longer references the
  removed Metal group boxes.
- **Correctness and memory findings are closed.** The lifetime and reclamation
  work is in the tree: B-5 stamps only snapshots with the present gate and keeps
  a three-entry snapshot ring; B-6 gives each output tier its own temporary-image
  teardown; B-14 flushes retired archive generations on a worker after a
  continuous idle window; M-1 trims invalidated surfaces; M-7 reuses empty heaps
  and retires them on the timeline; M-18 captures transform constants only when
  they change; P-2 binds the conditional-render predicate in the vertex stage;
  P-10 publishes completed link jobs through a ready queue; P-15 makes
  `gpu_reference` a no-op and initialises only the attachment a clear does not
  define; P-16 keeps the `end_draw` barrier loop plus the one after bind. The
  review's status table above was updated to match.
- **B-13 is narrowed: the reproducible per-frame fault is a guest read, not the
  RSX-thread one.** The 2026-12-06 captures show zero `on the RSX thread` faults;
  all 346/634 hits at `0xc13ab840` are the guest-thread form, reading Demon's
  Souls' 16x16 dynamic-exposure target through the deferred flush queue. That
  path is P-3, and its measured cost is the sub-20 fps phase in §15.9 (45% of
  RSX wall time, 832 readbacks / 300 frames). The RSX-thread branch itself still
  has no static reader; it needs a run in which the `on the RSX thread` line
  actually appears.
- **§7.1 draw-pipeline split — the resolve, staging and encode decisions are
  pure.** `MTLDrawStages.h` turns the clause's primitive and range shape into the
  host topology, the encode mode (`single` / `instanced` / per-subrange), the
  clamped host index count and the vertex upload window (`[min, max]` plus the
  guest base rule). `emit_geometry` now encodes from that plan and stages from
  that window instead of deciding inline, so the visitor and the draw share one
  flat-rotation rule. The stage touches no device, recorder or ring, and
  `test_rsx_metal4_draw_stages.cpp` pins it with 16 tests. The vertex upload is
  now its own stage (`command_recorder::stage_vertex_upload`, returning the
  resolved `vertex_upload`) and the subdraw encode is its own method
  (`command_recorder::encode_subdraw`, taking a `subdraw_encode`), both called
  from `emit_geometry`. The next cut is the fragment-constants fill, then the
  binder and the diagnostic blocks; the long functions in §7.1's list are still
  to be cut down.
- **§7.4 surface reuse fence — the present stamp is gone.** `MTLSurface.h` now
  stamps only the RSX commit value. `is_reusable_now()` waits only on the RSX
  timeline because the present composes a snapshot (B-5) and each snapshot
  release carries its own present fence, so a surface no longer needs to wait for
  the present queue. The external fence remains the single gate for the snapshot
  and overlay resources that the present actually samples.
- **§7.5 render-pass model — every action compiles at the close, and transients
  live in tile memory.** Every render-pass descriptor opens with
  `StoreActionUnknown`; `close_encoder` compiles the final action (`Store`,
  `StoreAndMultisampleResolve` or `DontCare`) from the declared attachment set.
  That is the Metal 4 deferred-store contract (B-4), not a post-hoc mutation of a
  descriptor that already declared `Store`, and the close no longer sends a store
  action to a descriptor created `DontCare`, which Metal rejects. `pass_graph`
  now carries a `transient` flag per attachment, filled from
  `MTL::Texture::storageMode()`; a memoryless attachment always compiles to
  `DontCare`, owns no load/store accounting and can never justify eliding a
  persistent store. The framebufferless pass's scratch depth is created through
  `resource_manager::new_transient_texture` and opens `Unknown`; the compile turns
  it into `DontCare`, so that pass stops backing an image it only ever discards. The standalone probe `EXPERIMENT-memoryless.mm` confirms
  on this device that a memoryless depth image and a memoryless 4x MSAA colour
  image with a private resolve both create, encode and commit under Metal 4. The
  depth mirror and the MSAA surface intermediates cannot use the mode: the mirror
  is compute-written and read by a later draw, and MSAA content persists across
  passes until its resolve, while tile memory does not outlive one pass. The
  whole-frame declare-then-encode graph (barriers and loads compiled across
  passes) still needs the draw list to be re-encoded after declaration, the
  deferred-encoding redesign §7.5 calls multi-week; consumer-side barrier
  narrowing belongs to §7.4's per-entry fences.
- **§7.7 bindless tables — the per-unit map is the only texture route, and the
  per-draw re-resolution is gone.** Textures and samplers live in each stage's
  `MTL4::ArgumentTable` at unit indices (`texture_slot_base + unit`), with the
  sampler at the unit's position inside the stage range
  (`texture_sampler_index`) because MSL caps the sampler index at 15. The draw,
  blit, fill, overlay and upscaler paths all write these tables. `argument_binder`
  keeps the last-bound set per stage and writes only changed slots, so a draw that
  reuses its textures and constants costs no table write. Both sampler halves are
  cached per unit and re-captured only when the unit is resampled, so the
  per-draw sampler re-resolution §7.7 targets is gone for vertex and fragment.
  The global view generation it also targets is already replaced by the
  `retired_view_ids` ring. Coverage latches `sampler/captured|reused *` and
  `argtable/binds|slot writes|unit writes` measure the remaining scope on a
  level-2 run, and `test_rsx_metal4_argument_binds.cpp` pins the ABI values and
  the space caps.
- **§7.6 archives — verified, with one documented limit.** The interpreter
  pipelines already use `pipeline_task_options()` with `setLookupArchives`, and
  the device compiler owns a `PipelineDataSetSerializer`, so the archive path is
  live rather than aspirational. Flexible pipelines are not exposed by the
  vendored `3rdparty/metal-cpp` headers, so the archive cannot yet be used to
  declare a flexible pipeline; that part of §7.6 stays blocked on the SDK
  headers, not on the backend.
- **§7.3 device-loss lifecycle — the state machine is explicit.** `MTLDeviceLifecycle.h`
  records `running → lost → draining → replaced` with edge-triggered loss
  reporting, a single drain owner, and replacement only after a drain that
  started. `device::note_lost`, `command_recorder::mark_device_lost` and
  `MTLGSRender::release_cpu_state_on_loss` drive it at the existing points, so
  behaviour is unchanged while the CPU-only teardown stage is named and asserted.
  `test_rsx_metal4_device_lifecycle.cpp` covers the transition table and the
  concurrent-loss edge (10 tests).
- **Still open (§7.1 remainder, §7.4, the §7.5 whole-frame graph, §7.6–§7.8).** The
  rest of the draw-pipeline split and the long functions listed in §7.1,
  per-entry resource fences that remove the global external fence and narrow the
  encoder-boundary barrier from the consumer side, the deferred re-encode the
  whole-frame render graph needs, the remaining interpreter parity (MSAA,
  precompiled archives), bindless argument buffers and the comment-hygiene pass
  remain the incremental, high-risk work described in §7.

---

## 14. References

**Apple**
- [Understanding the Metal 4 core API](https://developer.apple.com/documentation/metal/understanding-the-metal-4-core-api)
- [MTLEvent](https://developer.apple.com/documentation/metal/mtlevent)
- [MTLCommandBufferError codes](https://developer.apple.com/documentation/metal/mtlcommandbuffererror/code)
- [MTL4CommitFeedback](https://developer.apple.com/documentation/metal/mtl4commitfeedback)
- [MTL4PipelineDataSetSerializer](https://developer.apple.com/documentation/metal/mtl4pipelinedatasetserializer)
- [Deferred store action](https://developer.apple.com/library/archive/documentation/Miscellaneous/Conceptual/MetalProgrammingGuide/WhatsNewiniOS10tvOS10andOSX1012/WhatsNewiniOS10tvOS10andOSX1012.html)
- [CAMetalLayer allowsNextDrawableTimeout](https://developer.apple.com/documentation/quartzcore/cametallayer/allowsnextdrawabletimeout)
- [CAMetalDisplayLink preferredFrameLatency](https://developer.apple.com/documentation/quartzcore/cametaldisplaylink/preferredframelatency)
- [WWDC25 "Explore Metal 4 games"](https://developer.apple.com/videos/play/wwdc2025/254/), [WWDC25 "Discover Metal 4"](https://developer.apple.com/videos/play/wwdc2025/205/)
- [WWDC20 "Debug GPU-side errors"](https://developer.apple.com/videos/play/wwdc2020/10616/)
- [WWDC21 10153](https://developer.apple.com/videos/play/wwdc2021/10153/), [WWDC21 10148](https://developer.apple.com/videos/play/wwdc2021/10148/)
- [Tuning code for Apple silicon](https://developer.apple.com/documentation/apple-silicon/tuning-your-code-s-performance-for-apple-silicon)
- [Game Mode](https://support.apple.com/en-us/105118)
- libpthread [pthread.c](https://github.com/apple-oss-distributions/libpthread/blob/libpthread-535/src/pthread.c) / [qos.h](https://github.com/apple-oss-distributions/libpthread/blob/main/include/pthread/qos.h)

**RPCS3**
- Demon's Souls interpreter GPU hang: [#19925](https://github.com/RPCS3/rpcs3/issues/19925)
- Interpreter hang class: [#16587](https://github.com/RPCS3/rpcs3/issues/16587), [PR #19084](https://github.com/RPCS3/rpcs3/pull/19084), [PR #20118](https://github.com/RPCS3/rpcs3/pull/20118)
- Interpreter loop clamp: [04dd333](https://repo.or.cz/rpcs3.mirror.git/patch/04dd333f8d6365478da34792987dd4064cce21dc)
- Arm64 SPU hang: [#19609](https://github.com/RPCS3/rpcs3/issues/19609), fixed by [PR #20005](https://github.com/RPCS3/rpcs3/pull/20005)
- Arm64 16-byte atomics: [#19759](https://github.com/RPCS3/rpcs3/issues/19609)
- macOS thread priority: [PR #17905](https://github.com/RPCS3/rpcs3/pull/17905)
- Async with interpreter as default: [PR #18956](https://github.com/RPCS3/rpcs3/pull/18956)
- Audio and SPU starvation: [PR #12523](https://github.com/RPCS3/rpcs3/pull/12523)
- Demon's Souls is SPU/Havok-bound: [#6607](https://github.com/RPCS3/rpcs3/issues/6607)
- [Demon's Souls wiki](https://wiki.rpcs3.net/index.php?title=Demon%27s_Souls), [default settings](https://wiki.rpcs3.net/index.php?title=Help%3ADefault_Settings)
- [arm64 announcement](https://blog.rpcs3.net/2024/12/09/introducing-rpcs3-for-arm64/)

**GPU timeouts in the field**
- [MoltenVK #2675](https://github.com/KhronosGroup/MoltenVK/issues/2675)
- [omlx #3706](https://github.com/jundot/omlx/issues/3706)
- [MLX #1185](https://github.com/ml-explore/mlx-examples/issues/1185)
- [TensorFold #2552](https://github.com/ashhart/TensorFold/issues/2552)
- [MoltenVK #2312](https://github.com/KhronosGroup/MoltenVK/issues/2312) (store-action validation)

**Hardware**
- [Apple MacBook Neo specs](https://support.apple.com/en-us/126322)
- [Ars Technica review](https://arstechnica.com/gadgets/2026/03/apple-macbook-neo-review-can-a-mac-get-by-with-an-iphones-processor-inside/)
- [Notebookcheck review](https://www.notebookcheck.net/Apple-MacBook-Neo-Review-Surprisingly-good-and-capable-laptop-for-599-with-one-big-flaw.1247679.0.html)
- [Jeff Geerling](https://www.jeffgeerling.com/blog/2026/macbook-neo-replace-m4-air/)

**Prior art**
- Dolphin Metal and ubershaders: [Jul–Aug 2022](https://dolphin-emu.org/blog/2022/09/13/dolphin-progress-report-july-and-august-2022/), [Sep–Nov 2022](https://dolphin-emu.org/blog/2022/12/21/dolphin-progress-report-september-october-november-2022/)
- Display link stops when occluded: [sokol PR #1444](https://github.com/floooh/sokol/pull/1444)

---

## 15. Live investigation — present-queue wait timeout (2026-12-05)

This section records the first capture that resolves the Demon's Souls
"permanent stall" far enough to name the queue and the exact commit. It is an
investigation log, not a closure: the wait target completed, yet the present
queue still timed out, and the remaining distinction is between the event wait
and the drawable wait queued behind it.

### 15.1 Capture

- Build: `RPCS3 v0.0.44-20803-0aad4a9d Alpha | metal4-dev | local_build`
  (same commit as the pre-instrumentation stall, so no commit changed between
  the reproducing and non-reproducing runs).
- Run: `build/probe/run-20261205-205154-rca3`.
- Probe log: `build/probe/run-20261205-205154-rca3/probe.log`.
- Full witness: `~/Library/Caches/rpcs3/RPCS3.log`, rows 37349–37490.
- Failure time: `0:04:32.402416` on the present recorder, slot 1.
- Error: `MTL4CommandQueueErrorDomain error 1` (timeout).
- The failed commit's reason string:

  ```
  commit 2060 waited for 2122, waited event issue/commit/now 2121/2121/2123
  (still ahead at commit), gpu started at 11290.530381, finished
  ```

  The `now 2123` is the value read by the first reporter. The later submit
  history, dumped after the peer walk, read `2124`. Both are after the target.

### 15.2 The exact work on both sides

Present recorder, from its submit history:

```
submit 2058 (submit) done: wait 2120 issue/commit/now 2120/2120/2124 gpu 11290.421..11290.422
submit 2059 (submit) done: wait 2121 issue/commit/now 2121/2121/2124 gpu 11290.456..11290.457
submit 2060 (submit) FAILED: wait 2122 issue/commit/now 2121/2121/2124 gpu 11290.530..11290.530
submit 2061 (submit) done: wait 2123 issue/commit/now 2122/2122/2124 gpu 0.000..0.000
submit 2062 (submit) done: wait 2124 issue/commit/now 2123/2123/2124 gpu 0.000..0.000
```

RSX recorder, the waited commit and its neighbours:

```
submit 2120 (submit) done: draws 346, gpu 11290.400..11290.421
submit 2121 (submit) done: draws 346, gpu 11290.437..11290.456
submit 2122 (submit) done: draws 346, gpu 11290.528..11290.562
submit 2123 (submit) done: draws 346, gpu 11290.580..11290.605
submit 2124 (submit) done: draws 338, gpu 11290.623..11290.646
```

RSX 2122 carries 346 draws, the heaviest 16,668 vertices, span 9847, and its
retained draw list starts at draw 58770. It completed normally.

The ordering is exact for the two commits before the failure:

- Present 2058 starts at `11290.421`, the same timestamp as RSX 2120's end.
- Present 2059 starts at `11290.456`, the same timestamp as RSX 2121's end.
- Present 2060 is recorded as starting at `11290.530`, while RSX 2122 runs
  `11290.528..11290.562`. It starts 2 ms after RSX 2122 starts and 32 ms before
  the event it waits on is signalled.

`GPUEndTime` on the failed commit is equal to `GPUStartTime` at the printed
precision (`11290.530381`). The reason's `finished` suffix is only the
`gpu_end > gpu_start` epsilon test; it is not evidence that the present work
completed. A failed commit's GPU timestamps must not be read as a successful
execution interval.

### 15.3 What this rules out

- **Not missing draw evidence.** The new pre-commit submit publication and the
  1024-entry per-slot draw ring retained RSX 2122 and its 346 draws.
- **Not a readback wait.** The present commit is the one that failed. RSX 2122
  completed and was signalled; its readback neighbours are done.
- **Not an off-by-one at the wait target.** The reason read 2121 at issue and at
  commit, so 2122 was genuinely ahead when the wait was queued. The event had
  reached 2124 by the peer dump.
- **Not a constant API misuse.** Present 2058 and 2059 waited on 2120 and 2121
  and were ordered exactly at the RSX end timestamps.
- **Not the earlier 128-slot witness truncation.** The failed commit is present
  in the history as `FAILED` with its own wait value.

### 15.4 Isolated Metal 4 reproduction attempt

A minimal two-queue program was compiled against the installed Metal 4 headers
and metal-cpp, with an `Apple A18 Pro` device:

- Queue A: eight 1 GiB `copyFromBuffer` commands, then `signalEvent(event, 1)`.
- Queue B: `wait(event, 1)`, then a 4 KiB copy and commit.

Result, in the normal order where the producer signals before the consumer is
committed:

```
A gpu 12755.558472 .. 12755.989352
B gpu 12755.989436 .. 12755.989438
```

The same test with queue B's wait and commit submitted **before** queue A's
`signalEvent` was enqueued:

```
A gpu 13380.214288 .. 13380.941972
B gpu 13380.942054 .. 13380.942057
```

Both ordered B after A's end. The SDK header states that `waitForEvent`
"schedules an operation to wait for a GPU event of a specific value before
continuing to execute any future GPU work". The isolated API therefore behaves
as specified, including with a late-queued signal. The failure is specific to
the emulator's present-queue sequence, not a blanket Metal 4 wait defect.

### 15.5 Remaining suspects

The present queue has **two** waits queued before the failing commit, in this
order (`MTLPresentFrame.cpp:1786`, then `present_acquire` ->
`command_recorder::set_present_drawable` -> `m_queue->wait(drawable)` at
`MTLCommandRecorder.cpp:3082`):

1. the RSX completion event wait for 2122;
2. the drawable wait for the acquired drawable.

The event wait's target completed at `11290.562`, but the commit's recorded GPU
start is `11290.530`, so either the event wait did not order the commit or the
commit's timestamps describe work before the drawable wait. The next diagnostic
must record whether the failing commit also carried a drawable wait and, if so,
which of the two waits the queue timed out on. Removing or reordering the
drawable wait without that record would conflate the two.

Other facts to preserve for that test:

- The present recorder commits 2058–2062 and the RSX recorder commits 2120–2124
  are on separate queues. No "present queue creation failed" line appears, so
  the fallback to the RSX queue was not taken.
- The present thread published three values in flight (2058, 2059, 2060), then
  2061 and 2062 after the failure. The queue did not stop after 2060; the loss
  is a single commit timeout, not an immediate queue death.
- The drawable used by present flip 2122 is `0x78c47f80e0`, acquired at probe
  t=74.117 after the same drawable was shown at t=74.066, so the drawable pool
  was cycling normally at the point of failure.
- The cross-queue waits were introduced by `c0e7ac9b4` (2026-12-01, "close the
  final review of lifetime and ordering findings"). `5f7602880` (2026-12-05,
  01:01) changed readback synchronization and present snapshots, but the failed
  commit's own reason points at the F-6/N40 event wait, not the readback path.
- The stall is not deterministic across builds of the same commit: a run with
  the diagnostic build reached 4:32 before the failure, and two shorter runs
  ended at 2:00–2:30 without it. Treat it as a race, not a simple regression
  from a single commit.

### 15.6 Artefacts

The probe program is currently at `build/probe/mtl4_wait_test.mm` (build tree,
not tracked). The raw capture is the run directory above; the full witness is
in the RPCS3 log rows named in §15.1. The diagnostic fields and dump paths are
in `MTLCommandRecorder.{h,cpp}` in the same commit as this section.

### 15.7 Isolated wait matrix (2026-12-06)

Four more minimal programs were built against the installed Metal 4 headers and
run on this device. Each queues the waits and the commit in a different order
and compares `GPUStartTime` of the present commit with `GPUEndTime` of the
producer commit it waits on.

| Program | Shape | Early starts |
| --- | --- | --- |
| `mtl4_two_wait_test.mm` | two event waits on one queue before one commit | 0 |
| `mtl4_drawable_wait_test.mm` | event wait + drawable wait, either order, drawable never presented | 0 |
| `mtl4_pipeline_wait_test.mm` | two queues, two-way waits, lag 1 and lag 2, plus repeated drawable reuse | 0 / 120 in every mode |
| `mtl4_present_reuse_test.mm` | producer signals, present waits event then drawable, drawable acquired and presented every iteration | 0 / 60 |
| `mtl4_signal_order_test.mm` | producer commit + signal queued before the present waits (the emulator's CPU order), with a real drawable, event-then-drawable and drawable-then-event | 0 / 48 in every mode |

The last two are the important ones: they mirror the emulator's order, use a real
`CAMetalLayer` drawable that is actually presented, and still order every present
commit at or after its wait target. **The wait mechanism is therefore not the
defect.** The failed commit's early `GPUStartTime` is an artefact of the fault,
not evidence that the wait was skipped.

The remaining difference is the work inside the present commit itself. The
present compose samples the snapshot the RSX commit just wrote, and present 2060
is the first commit that writes drawable texture `0x78ac983480`. A GPU page fault
or a use-after-free of either image would hang the commit and make every later
submission report `gpu 0.000..0.000`, which is exactly the observed signature.
The next run therefore records, per present commit:

- the drawable pointer **and** its stable `drawableID` (the pointer is reused by
  the allocator, so the earlier "same drawable three times" reading was
  ambiguous);
- the source texture pointer and the timeline value that filled it;
- the waited event's value at the instant Metal reported the error, not only at
  the later dump;
- an optional `MTL_PROBE_SKIP_DRAWABLE_WAIT=1` A/B that removes only the
  drawable wait, so the two queued waits can be told apart without changing the
  event path.

Run the A/B with `g_cfg.video.debug_output` on, so Metal's own validation
message names the resource if the commit faults.

### 15.8 Second capture with every probe on (2026-12-06)

The witness added in §15.7 was run with all probes on. One run was clean; the
next one reproduced the stall, and this time the record names the drawable, the
snapshot source and, for the first time, shows that the **producer** commit did
not complete.

#### Capture

- First run: `build/probe/run-20261206-231430-stall`, 212 s, ~30 fps present
  cadence, no stall, no Metal validation error.
- Reproducing run: `build/probe/run-20261206-231842-stall`.
- Environment: `MTL_PROBE=5`, `MTL_PROBE_LOG`/`MTL_PROBE_DUMP_DIR`,
  `MTL_DEBUG_LAYER=1`, `MTL_DEBUG_LAYER_ERROR_MODE=nslog`,
  `MTL_DEBUG_LAYER_VALIDATE_UNRETAINED_RESOURCES=1`,
  `MTL_DEBUG_LAYER_VALIDATE_LOAD_ACTIONS=1`,
  `MTL_DEBUG_LAYER_VALIDATE_STORE_ACTIONS=1`, `MTL_HUD_ENABLED=1`.
  `MTL_PROBE_VARIANT` and `MTL_PROBE_TAPE` were off so they could not mask the
  race.
- Failure: `0:01:44.425658`, present recorder, slot 2, commit 2769,
  `MTL4CommandQueueErrorDomain error 1` (timeout).
- The failed commit's reason string:

  ```
  commit 2769 waited for 2876, waited event issue/commit/now 2875/2875/2875
  (still ahead at commit), drawable 511736293216 id 5585 wait queued,
  source 511991944832 filled by 2876, waited event at error 2875,
  gpu started at 11259.344915, finished
  ```

  `source ... filled by 2876` is the snapshot the RSX commit 2876 writes.
  `drawable 511736293216` / `dwi 5585` is the drawable the composition targets.

#### What both submit histories say

Present recorder (the failed commit and its neighbours):

```
2758 done  wait 2872  drw ...  gpu 11258.799..11258.799
2765 done  wait 2872  drw 511734939872 dwi 5577  gpu 11258.799..11258.799
2766 done  wait 2873  drw 511735082592 dwi 5578  gpu 11258.799..11258.799
2767 done  wait 2874  drw 511735857600 dwi 5580  gpu 11258.844..11258.845
2768 done  wait 2875  drw 511735860736 dwi 5582  gpu 11259.007..11259.007
2769 FAILED wait 2876 dw 1 drw 511736293216 dwi 5585 gpu 11259.345..(error)
```

RSX recorder:

```
2870 done  draws 351  wait 2761 issue/commit/now 2760/2762/2769  gpu 11258.740..11258.755
2871 done  draws 1    wait 2763 ... 2762/2763/2769  gpu 11258.756..11258.770
2872 done  draws 334  wait 2763 ... 2763/2764/2769  gpu 11258.782..11258.799
2873 done  draws 1    wait 2765 ... 2764/2764/2769  gpu 11258.799..11258.799
2874 done  draws 342  wait 2765 ... 2764/2766/2769  gpu 11258.825..11258.844
2875 done  draws 344  wait 2767 ... 2766/2767/2769  gpu 11258.977..11259.007
2876 PENDING draws 346 wait 2768 ... 2767/2768/2769  gpu 0.000..0.000
```

At the present failure dump, RSX 2876 has published its submit record but has
**no GPU start time**. Its own feedback reported a timeout eleven seconds later,
at `0:01:55.755835`, with the same wait already satisfied at commit:

```
commit 2876 waited for 2768, waited event issue/commit/now 2767/2768/2769
(already reached at commit), waited event at error 2769, gpu started at ...
```

This is the material difference from §15.1. There the waited-on RSX commit
(2122) completed normally and only the present commit failed. Here the present
commit failed **because the RSX commit that fills its source never ran to
completion**, and the RSX commit's own cross-queue wait was already satisfied.
So the timeout is not caused by an event value that cannot arrive; it is caused
by the producer commit not making progress.

#### CPU order around the failure

The probe log shows the design working as intended — the order is acyclic:

```
[101.582] present published value 2755
[101.583] frame open waits for present value 2755
...
[102.145] present published value 2768
[102.147] frame open waits for present value 2768
...
[102.311] present compose 2848 (frame 2848), drawable 0x7735191e00 ...,
          source 0x7735191680 ..., wait 2876
[102.312] present published value 2769
[102.313] frame open waits for present value 2769
[102.313] access violation 0xc13ab840, writing 0
```

Present 2769 waits on the scene commit 2876; the next RSX frame waits on
present 2769. RSX 2876 waits on present 2768, which was already signalled at its
commit. The RSX queue therefore had no unsatisfied dependency when it queued
2876.

#### New lead: the 390 MB upload-ring growth inside RSX 2876

Commit 2876 is the first **heavy** frame to land on slot 2, and the only frame
whose upload ring grows. Its submit record reads:

```
upload 4608032/409337856
```

Slot 2 was at 204668928 bytes (~195 MB) for every earlier commit
(2861/2864/2867/2870/2873, all with `upload 0`). Slots 0 and 1 carry the same
~190 MB upload per heavy frame at 236191744 bytes (~225 MB) and never grow.
On commit 2876 the upload offset passes 190 MB, the last 4.6 MB of vertices
does not fit in slot 2's 195 MB ring, and `alloc_upload` doubles it to
409337856 bytes.

That growth runs inside the frame that then hangs:

- `new_buffer(409337856, Shared)` is over half a shared block, so
  `heap_pool::allocate` creates a **dedicated 390 MB placement heap** and adds
  it to the residency set;
- the old 195 MB buffer is `defer_release`d at the frame's open commit value
  (2876) and stays pending until that commit completes;
- the new heap is flushed to the residency set by `publish_residency()` just
  before `m_queue->commit()`.

The commit that depends on this allocation is exactly the commit the GPU never
started. That is a much stronger correlation than anything in §15.1/§15.7: the
stall appeared on the first frame that required a mid-frame dedicated-heap
allocation and residency commit of this size. It is not yet proof — the frame
also happens to be the heaviest of its slot — so the next A/B is to pre-size or
cap the ring (so no growth happens inside the frame) and see whether the stall
disappears.

#### Deep dive: the 16x16 target and the fault storm

Both runs reach the same new scene phase, and it is not a random fault: it is a
single 16x16 colour target that the guest reads on a CPU thread every frame.

- Stalled run: the target is created at `79.859` (`census 102, first draw 30171,
  color 0xc13ab840 fmt 0xd 16x16 ... u0=0xc13ab840/bc/16x16/target`), the first
  fault follows at `79.863` (4 ms later), and 346 faults precede the loss at
  `102.31`.
- Clean run: the same target is created at `178.544` (`census 103, first draw
  73388`), the first fault follows at `178.574` (30 ms later), and 634 faults
  are recorded by the end at `212.59`.
- Both fault at the same address, `0xc13ab840`, `16x16`, `pitch 64`, `bpp 4`
  (1 KiB), `fmt 0xd`, and both log the **guest-thread** form of the message,
  `access violation 0xc13ab840, writing 0` (`writing 0` = a read, and no
  `on the RSX thread` suffix). There are **zero** RSX-thread faults in either
  run: this storm is not B-13's RSX self-fault.

The per-frame log sequence is:

```
content transfer clear, address 0xc13ab840, 16x16, pitch 64, bpp 4
content transfer copy in, address 0xc13ab840, 16x16, pitch 64, bpp 4
feedback witness frame 2335 draw 30170 unit 0 addr 0xc13ab840 ... path copy
access violation 0xc13ab840, writing 0          <- guest thread reads it
```

The target is cleared and loaded, then a draw binds it both as `u0` and as the
colour target. Metal cannot sample a live attachment, so the shared cache makes
the feedback copy (`path copy`: the descriptor has no `image_handle`), and the
guest then reads the same page on a guest thread. That is Demon's Souls' dynamic
exposure buffer: the log's config block has `Write Color Buffers: true`, which is
exactly P-3's precondition (`MTLGSRender.cpp:1055-1062` locks colour targets for
flushing when it is on).

The guest read takes the deferred path in `MTLSync.cpp:345-513`:

- `can_flush` is false (`RSX(m_ctx)->is_current_thread()`), so the fault is
  queued (`fault/enqueue`) and the guest thread blocks in
  `request->producer_wait()` (`:498`, measured as `fault/producer wait`);
- the RSX thread services it in `on_local_task` (`:239-274`) through
  `textures.flush_all` (`local task/drain/flush all`);
- the flush of the colour target waits for its own copy and the open frame to
  drain at `MTLTextureCache.cpp:1217` (measured as `texture/readback wait`).

Every guest read of this 1 KiB texture therefore costs a full open-buffer
readback once per frame, and both the guest thread and the RSX thread stall on
it. That is P-3's predicted mechanism, now measured rather than inferred; §15.9
gives the cost and its effect on the frame rate.

#### What this capture rules out

- **Not the wait mechanism.** The present commit carried both the event wait and
  the drawable wait; the drawable was acquired and queued (`dw 1`, `dwi 5585`),
  and the commit's GPU start is the drawable handover (11259.344915, 0.338 s
  after present 2768 end). The isolated matrix in §15.7 still applies.
- **Not an unsatisfied RSX cross-queue wait.** RSX 2876 waited for present 2768
  and the event read 2768 at commit (`already reached at commit`). The RSX queue
  was not blocked on a present value that could not advance.
- **Not B-13's RSX-thread self-fault.** The `access violation 0xc13ab840,
  writing 0` line is the **guest-thread** form (no `on the RSX thread` suffix)
  and both runs record zero RSX-thread faults. The storm starts with the
  exposure target at `79.863`, not at `t=100.4`, and it is a deferred guest
  read handled through `producer_wait`, covered in the deep dive above and in
  §15.9. It is a real per-frame cost, but it is not the code path B-13 names.
- **Not a downstream teardown error.** The later RSX timeout and the
  `texture_cache_utils.h:1717` `flush()` verification failure (`errno=60`) are
  consequences of the first loss; the first failure is present 2769.

#### Next diagnostics

1. **A/B on the ring growth.** Cap slot 2 at the 236191744-byte capacity the
   other slots use, or pre-grow all slots once at startup, so commit 2876 no
   longer allocates mid-frame. If the stall disappears, the dedicated-heap
   allocation/residency path is the defect; if it stays, the submit itself is
   still suspect.
2. **Witness the producer at error time.** Record the RSX record's
   `GPUStartTime`/`GPUEndTime` in the present error line (it is 0 in the present
   dump because the RSX feedback has not arrived) and add the heap-growth event
   (`size`, `offset`, dedicated/pool, heap pointer) to the submit record.
3. **Tell the two waits apart.** Run `MTL_PROBE_SKIP_DRAWABLE_WAIT=1` once. In
   this capture the drawable was already acquired, so the event wait is the one
   that ran out; the A/B should leave the failure unchanged, which would confirm
   the producer, not the drawable, is the blocker.
4. **Check the timeout budget.** The present commit failed after ~536 ms. That is
   short for a GPU execution timeout and matches a queue-wait timeout. If Metal
   reports a queue-wait timeout when the *producer queue* is slow, then the
   present commit is a reporter as much as a victim, and the real budget to
   question is the one that turns a sub-second producer delay into a permanent
   device loss.

### 15.9 The sub-20 fps phase: P-3 measured (2026-12-06)

The phase described in §15.8 is also the frame-rate cliff. Both runs hold the
30 fps display cadence until the 16x16 exposure target appears, then lose frames
progressively. The clean run ends at 18.6 fps and is still falling; the stalled
run reaches 21.6 fps and is lost 22 s into the phase.

Block windows below are the probe's 300-frame reports (the last block of a run is
shorter); fps is `frames / block span`.

#### Stalled run

| block end | fps | `texture/readback wait` | `fault` | `fault/producer wait` |
|---|---|---|---|---|
| 71.99 | 30.1 | — | — | — |
| 82.37 | 28.9 | 1378 ms / 118 | 742 ms / 100 | 528 ms / 50 |
| 96.29 | 21.6 | 6276 ms / 832 | 5570 ms / 398 | 4436 ms / 198 |

The 96.29 window spans 13.916 s, so the RSX thread spent 6.28 s (45%) in
`texture/readback wait` and 3.63 s (26%) in `local task/drain/flush all`; the
guest side spent 4.44 s blocked in `fault/producer wait`. The same window also
shows `frame/end` 5.09 s / 46 325 calls, `draw/prepare` 2.72 s / 46 325 and
`local task` 3.96 s / 104 764.

On-screen present publishes (5 s windows) fall 30/s at 75 s → 26/s at 80 s →
24/s at 85 s → 17/s at 90 s → 24/s at 95 s; the last 2 s before the loss average
24.5/s, so the display cadence dips rather than collapsing before the device is
lost.

#### Clean run

| block end | fps | `texture/readback wait` | `fault` | `fault/producer wait` |
|---|---|---|---|---|
| 170.09 | 30.1 | — | — | — |
| 180.13 | 29.9 | 1082 ms / 101 | 481 ms / 78 | 257 ms / 39 |
| 190.43 | 29.1 | 6855 ms / 524 | 2754 ms / 476 | 1942 ms / 238 |
| 201.79 | 26.4 | 4959 ms / 965 | 4227 ms / 444 | 2608 ms / 222 |
| 212.59 (201 frames) | 18.6 | 4652 ms / 772 | 4696 ms / 270 | 2934 ms / 135 |

In this run the present stream stops at ~134 s (the `present compose` count drops
from 300 per block to 1, `drawables in flight 0`), so the last blocks measure the
RSX loop under the frame limiter, not on-screen cadence. The phase still degrades
the same way, with no present work at all: the readback path, not the present
path, owns the cost.

#### What grows

The readbacks per frame rise as the phase continues:

- stalled: 118 / 300 frames (0.39/frame) → 832 / 300 (2.77/frame);
- clean: 101 / 300 (0.34) → 524 / 300 (1.75) → 965 / 300 (3.22) →
  772 / 201 (3.84).

The maximum single wait grows with them: 184 ms → 275 ms → 386 ms. The number of
guest reads that hit the target and the number of surface sections the RSX thread
must flush both increase, and because each flush waits for the whole open buffer
(P-3), the phase is self-worsening: a longer flush makes the next frame's GPU
work larger, which makes the next flush longer.

#### Conclusion

P-3 is not a theoretical cost. In Demon's Souls with `Write Color Buffers: true`,
one CPU read of a 1 KiB colour target becomes a per-frame whole-buffer GPU
readback: 45% of the RSX thread's wall time, the dominant reason the game falls
under 20 fps, and a cost that grows while the phase lasts.

The fix order is P-3's plan: in `copy_texture`, store the copy's commit value and
wait only for that value; move the depth / packed-16 / R6G5B5 CPU encodes into
`map_synchronized`; and for a target this small, prefer a dedicated GPU→shared
blit with its own fence, committed at the read, so the open frame is never
drained. A 16x16 readback has no reason to stall a frame.

#### Relation to the stall

The stalled run lost the device 22 s into this phase; the clean run survived 34 s
and was still degrading when it was stopped. The storm keeps the RSX queue
draining in small commits and serialises it against guest threads, which is a
plausible accelerant for the present-queue timeout of §15.8. It is not proof: the
ring-growth A/B is still the first test, and the storm appears in a run that did
not stall.

#### Next diagnostics

1. Log the fault's `cause` and the section it flushes (format, extent, address,
   `sections_to_flush` size) for the first 32 faults of this phase. That names
   whether the reader is the exposure target itself or a second aliasing section.
2. Count distinct faulting addresses and per-address rates. If the rate per
   address is constant and only the number of aliases grows, the growth is a
   cache-validity defect; if the rate per address grows, the readback itself is
   re-dirtying the page.
3. A/B with the "Disable Dynamic Exposure" patch. If the phase disappears, the
   reader is confirmed and the remaining work is the cost of the read, not the
   trigger.
4. Apply P-3's wait-only-for-the-copy change on its own and re-measure the same
   block windows. Target: `texture/readback wait` below 0.5 s per 300 frames and
   30 fps held through the phase.
