# Metal 4 backend — handoff (2026-11-30)

This document is the resume point for the native Metal 4 RSX backend work. It is
written to be read cold: it states where the tree is, what is finished, what is
blocked, and what the current failure is, with the evidence that produced each
statement. It deliberately repeats data from the review documents rather than
pointing at it, so a new reader does not need to reconstruct the trail.

Companion documents (authoritative, do not duplicate their internals here):

- `docs/research/review/METAL4-BACKEND-REVIEW-PART2.md` — findings **N1–N52**.
- `docs/research/review/METAL4-BACKEND-REVIEW.md` — part 1 (C/T/L/A/D/R/F ids).
- `docs/research/metal4/design/METAL4-REVIEW-IMPLEMENTATION.md` — change log.
- `docs/research/metal4/design/DS-STROBE-INVESTIGATION.md` — Demon's Souls strobe
  work; **do not edit** unless its own tracked change requires it.

---

## 1. One-paragraph state

The Part 2 remediation batch is committed and pushed on `metal4-dev` at
`31d28b9d1`. **`docs/research/review/METAL4-BACKEND-REVIEW-FINAL.md` is the
authoritative status for that commit**, not the counts below: the final review
reopened N12 as High F-4 and N40 as High F-6 (a present-queue use-after-free),
and found additional medium and low items. F-1, F-2, F-4 and F-6, M-1 to M-4,
M-6, M-8, M-11, M-19 and a first batch of low findings are fixed in the working
tree. The counts in this document describe the earlier commit. The tree builds and `build-tests/bin/rpcs3_test` passes
**704/704 (2 disabled)**. The one live product blocker is Demon's Souls: the
emulator runs (audio, input, FPS all move) but the picture is **entirely black**
because key fragment shaders fail to compile. Two root causes have been fixed
(a `uint`/`int` mismatch in the Metal border-colour helper, and GLSL `as_*`
intrinsics in an MSL kernel); the recompiler-side copy of the first bug was
identified and fixed in the working tree while this document was written, and a
rebuild was running. See §5 for the exact evidence and the remaining check.

---

## 2. Repository state (measured)

### 2.1 Git

| Fact | Value |
|---|---|
| Branch | `metal4-dev` |
| HEAD | `6afa59eb3e1652bf516e5448afe390b5a7bd8550` — *RSX/Metal: land the review part 2 remediation batch* |
| HEAD date | 2026-11-30 21:01:46 +0530 |
| HEAD author | `hsakaminusone <340957754+hsakaminusone@users.noreply.github.com>` |
| `origin/metal4-dev` | `6afa59eb3…` (identical to HEAD) |
| `origin/metal4` | `d1a25e073a0c4125552518f1e156736349b04900` (release branch; **never force-push**) |
| Working tree | clean (`git status --short` → 0 lines) |

Rebase point: `origin/metal4-dev` before this batch was `9cf743a0f`. There are
**10 commits** since `9cf743a0f`:

```
6afa59eb3 RSX/Metal: land the review part 2 remediation batch
7a70e129a RSX/Metal: stage the draw prepare phase and the present-side fixes (WIP)
35b2ecdab RSX/Metal: pad the scratch depth image to a whole tile
f1cfb0ce9 RSX/Metal: split the draw path into prepare and emit, retire on the commit value
0247925d5 RSX/Metal: move the draw path into its own translation unit
ba26cfff3 RSX/Metal: split the flip, the sync path and the capture window out
4ecf5a1e9 Metal 4: report the interpreter's refusal reasons in the overlay
c4d129a69 RSX: resolve the vertex copy's guest ranges before the pass opens
6d32e008c Qt: expose the Metal backend's settings in the GPU advanced page
60406724a RSX/Metal: begin the draw clause before the F6 prepare reads
```

The Part 2 batch commit `6afa59eb3` alone is **53 files, +3,688 / −1,969**
(`git show --stat HEAD`). The bulk is `MTLGSRender.cpp` (the draw/present split)
and `MTLCommandRecorder.cpp` (N7/N10/N17/N18/N26/N52).

> **Process discrepancy to fix before release:** the required author/committer
> is `hsaka -1.0 <340957754+hsakaminusone@users.noreply.github.com>`, but
> `6afa59eb3` was authored as `hsakaminusone`. Re-author the batch before the
> release squash (`git commit --amend --author=...` or a filtered rebase).

### 2.2 Build and tests

| Fact | Value |
|---|---|
| Build dir | `build-tests` (Ninja) |
| Build command | `cmake --build build-tests -j 10` |
| Last green build | 20:25 local, 2026-11-30 |
| Test result | **704/704 passed, 2 disabled**, `Total Test time (real) = 29.88 sec` |
| Test binary | `build-tests/bin/rpcs3_test` |
| App | `build-tests/bin/rpcs3.app/Contents/MacOS/rpcs3` |
| Disabled tests | `PackStartCodeNotAtBeginning/DmuxPamfSinglePack.Test/...` (#672), `M2vSequenceEndSplit/DmuxPamfMultiplePackSingleAu.Test/...` (#688) |

The build currently running in the background (started while this document was
written, PID 36333) includes the third shader fix in §5.4; re-run the command
above and confirm 704/704 before trusting it.

### 2.3 Release scrub

`python3 .metal4-release-scrub.py check` currently **fails** with **34 residual
lines**. They are almost entirely diagnostic *declarations* whose bodies are
EXCISE-fenced: the scrub checks the declaration is removed, not just the body.
Representative hits:

```
MTLCapture.h:47      diagnostic macro: // MTL_PROBE_VARIANT=freeze-present...
MTLCapture.h:119     diagnostic symbol: void diagnostic_tape_copy(...)
MTLDiagnosticState.h:20-29   diagnostic_present_index/frame_index/... /watchdog
MTLFrameCapture.cpp:39-71    diagnostic_pixel_size/block_size/image_byte_budget
MTLFrameCapture.cpp:154-163  probe::dump_directory() / diagnostic_image_bytes
MTLPresentFrame.cpp:730-734  diagnostic_refusal_total
MTLPresentFrame.cpp:921-922  diagnostic_present_index/frame_index
MTLStats.cpp:73-78           probe::dump_directory()
```

Two orphans after excision (would warn in the release build):

```
MTLFrameCapture.cpp:39  orphaned after excision (diagnostic_pixel_size)
MTLFrameCapture.cpp:41  orphaned after excision (diagnostic_block_size)
```

The scrub is **not** on the critical path for the black screen and was explicitly
deprioritised, but the release gate cannot pass until these declarations are
moved behind the same fence as their bodies (or marked `[[maybe_unused]]`).

---

## 3. Part 2 status (N1–N52)

Severity totals from the review document:

| Severity | Count | IDs |
|---|---:|---|
| High | 13 | N1, N2, N5, N6, N7, N12, N20, N24, N25, N31, N36, N37, N38 |
| Medium | 25 | N3, N4, N8–N11, N13–N16, N19, N21–N23, N27–N29, N32–N34, N39–N41, N46, N48 |
| Low | 14 | N17, N18, N26, N30, N35, N42–N45, N47, N49–N52 |

Implementation state:

| State | Count | IDs |
|---|---:|---|
| Fully closed | 48 | N1–N11, N13–N22, N23–N39, N40–N47, N49, N51 |
| Partial | 4 | **N12** (combined depth/stencil scale), **N48**, **N50**, **N52** |
| Blocked on confirmation | 0 | — |

N12, N16, N22, N40 and N42 were unblocked on 2026-11-30 with device probes
(Apple A18 Pro, macOS 27.2, SDK 27.2, `MTL_DEBUG_LAYER=1`):

- **N16:** all four packed 16-bit formats are valid render targets but reject
  shader writes (`Non-writeable texture format ...`). The resolve now runs as a
  single-sample colour pass for them, probed with a multisample read.
- **N22:** 200/200 concurrent MTL4 pipeline compiles with two compilers, the
  archive serializer attached and validation enabled, on the supported floor.
  The pool therefore stays sized by `maximumConcurrentCompilationTaskCount()`.
- **N40:** two command queues and shared-event waits are available; the present
  side now has its own queue and waits on the RSX completion value.
- **N42:** layer attach/detach and property writes now run on the main thread.

### 3.1 Item-by-item reference (severity · state · fix)

| ID | Sev | State | What was done / why open |
|---|---|---|---|
| N1 | H | closed | depth/stencil upload byte order un-swapped at the source |
| N2 | H | closed | write-back swap unified with upload swap |
| N3 | M | closed | in-place blit uses the explicit channel map |
| N4 | M | closed | `RSX_SHADER_CONTROL_DEPTH_BOUNDS_EMULATION` / `..._SAMPLE_MASK_EMULATION`; epilogues gated per draw in `MTLDrawPrepare.cpp:2398-2412`, emitted in `MTLFragmentProgram.cpp:660-710` |
| N5 | H | closed | refused inheritance copy no longer marks the surface written |
| N6 | H | closed | texel-width-changing typeless copies restored, no stale temporary |
| N7 | H | closed | depth→pack rounds without the fp32 `+0.5` overflow; `MathModeSafe` on the convert library |
| N8 | M | closed | depth pack format from `texture::get_guest_format()` |
| N9 | M | closed | `z16_float` texel size 2 |
| N10 | M | closed | derived per-format byte/word permutation model; MSL twin kernels |
| N11 | M | closed | scaled readback swaps |
| N12 | H | **partial** | per-call temporary colour texture + scaler; scaled depth readback now a depth pass for `Depth32Float`/`Depth16Unorm`; **open:** combined `Depth32Float_Stencil8` still refuses (the depth pass cannot write the stencil plane) |
| N13 | M–H | closed | background load no longer ORs `require_unresolve` |
| N14 | M | closed | unresolve before the draw that needs it |
| N15 | M | closed | present extent converted out of sample units |
| N16 | M | closed | probe: packed 16-bit formats are render targets, not shader-writeable; resolve runs as a colour pass (`resolve_color_render`) with the pipelines built at init |
| N17 | L | closed | resolve/unresolve return `bool`, flag cleared only on success |
| N18 | L | closed | T3 leftovers, resolve pipelines built at init |
| N19 | M | closed | interpreter border-colour emulation (Metal-only, `#ifdef _METAL_INTERPRETER`) — see §5.2 for the type bug found in it |
| N20 | H | closed | `interpreter_status {ready,pending,refused,failed}`, non-blocking `try_get`, 2 s bounded `wait` only for interpreter draws |
| N21 | L–M | closed | alpha-kill confined to `#ifdef _METAL_INTERPRETER` |
| N22 | M | closed | probe: 200/200 concurrent compilations with the archive serializer, two compilers and validation; pool stays sized by the device maximum |
| N23 | M | closed | `MTL_PIPELINE_LIST_VERSION` in `MTLPipeline.h` |
| N24 | H | closed | R2 shutdown leak fixed |
| N25 | H | closed | ZCULL gate uses the query's own `end_value` |
| N26 | L | closed | per-slot pool capped at `max_slot_command_buffers = 16` |
| N27 | M | closed | frames-in-flight latched once in `command_recorder::init` / `resource_manager::init` |
| N28 | M | closed | D5 strip→list rebase and vertex count |
| N29 | M | closed | C9 null-write guards |
| N30 | L | closed | device-loss fast fail shared across recorders |
| N31 | H | closed | R1 per-block imports actually created (the 4 GiB `u32` cast) |
| N32 | M | closed | mapping hook ordering |
| N33 | M | closed | replaced imports stay resident until the commit passes |
| N34 | M | closed | `buffer::borrow()` no longer evicts the guest window |
| N35 | L | closed | surface-cache address/offset field split |
| N36 | H | closed | lost-wakeup hang fixed in present waiter/worker |
| N37 | H | closed | present constant rings reset |
| N38 | H | closed | overlay temporaries retired on the present resources |
| N39 | M | closed | present thread defaults **off** |
| N40 | M | closed | present side has its own `MTL4CommandQueue`, its own residency attachment, and waits on the RSX completion event for the frame's value |
| N41 | M | closed | present resources fully torn down |
| N42 | L–M | closed | layer attach/detach and property writes run on the main thread (attach synchronously at init, detach asynchronously) |
| N43 | L | closed | `diagnostic_present_index` increment restored |
| N44 | L | closed | prefetched drawable not discarded unpresented |
| N45 | L | closed | present worker is `named_thread<present_thread_context>` with `NS::AutoreleasePool`; launched with `stx::launch_retainer{}` |
| N46 | M | closed | section sweep gated to `fatal`, named 30-frame period |
| N47 | L–M | closed | D3 scales the constant depth-bias term only, only for `z24s8_float` |
| N48 | M | **partial** | safety subset: tmp-write/rename, delete rejected archives, PID in stamp, `keep = 32`; **open:** worker-thread flush and generation-0 rotation (redesign) |
| N49 | L | closed | `MTL_GENERATOR_VERSION` bumped to 3 |
| N50 | L | **partial** | upstream formatting reverted for `emu_settings_type.cpp` and `GLSLCommon.cpp`; **open:** final Metal-only formatting pass |
| N51 | L–M | closed | diagnostics off in release; `MTL_DIAGNOSTICS=0` forces `MTL_DEBUG_LOGS`/`MTL_PERF_ENABLED` off; label/encoder hot paths gated |
| N52 | L | **partial** | named tuning constants, `g_abandoned_worker` cleared, bool `on_init()`, graceful init failure; **open:** replace tautological tests with fixed byte vectors, MSL CPU mirrors, doc corrections |

---

## 4. Part 1 status

All Part 1 **correctness** findings are closed. What remains is deferred by
design, needs a machine session, or is a process item:

| Item | State | Note |
|---|---|---|
| C18 | deferred | interpreter shadow compare / vertex textures are refusal-based (shared with GL/VK) |
| F6 / R3 | partial | guest reads are already pre-invalidated; remaining vertex/constant staging is performance-only |
| §8.4 | deferred | upload ring, memoryless MSAA, clone-target 8-pixel padding |
| §8.6 | partial | full LRU eviction not done |
| §8.8 / §8.9 / §8.10 | deferred | MetalFX, async transfer, passthrough DMA |
| §11 | pending | validation-layer runs |
| R9 | pending | upstream PRs |
| C22 | pending | rebase (branch operation) |
| F2 | pending | shared FIFO fork behaviour; tracked upstream; needs a guest A/B |

Implementation-log deviations worth knowing (from
`METAL4-REVIEW-IMPLEMENTATION.md` §5c):

| Review item | Review asked | Implemented | Why |
|---|---|---|---|
| R1 | retire on an object's own slot list | retire on the frame's open commit value | value already published by `commit_slot`; per-object list allocates |
| R2 | remove the slot list | kept as explicit fallback | pre-first-commit objects have no value |
| D2 | sample mask from a function constant, keep HSR | mask from `mtl_rasteriser_state.z`, HSR given up per draw | no generated variant needed |
| C10 | discard behind an enable bit | unconditional discard with `[0,1]` bounds when test off | one pipeline shape |
| C18 | implement shadow compare + vertex textures | refusal + per-reason counter | shared body across GL/VK |
| F6 | move the whole prepare phase | index span + fragment ucode pre-invalidated; vertex/constant fills stay in `emit_geometry` | needs R8 draw units |
| R6 | depth-2 present queue, `nextDrawable` off RSX | depth-2 queue + own recorder/heap/output; flip still waits for its own composition | overlay/texture cache are RSX-thread state |
| R3 | narrow barrier scope default | conservative barriers default on, narrow opt-in | narrow path unvalidated |

---

## 5. Active blocker: Demon's Souls black screen

### 5.1 Symptom and shape

The game boots; **audio, controller input and FPS all work**, but the window is
**entirely black**. That combination means the emulator and present loop are
alive and only the rendered image is missing. The log shows the frame's key
fragment shaders failing SPIR-V compilation, so their draws are dropped.

This is *not* the "blocks and rectangles" symptom analysed in Part 2 §2. The
Part 2 §2 hypothesis was T6 surface inheritance (N5/N6). In the current log the
four N5/N6 refusal strings occur **0 times**:

```
$ grep -cE "is not a copy|has no bit-preserving route|does not describe the same guest bytes" \
    ~/Library/Caches/rpcs3/RPCS3.log
0
```

The current failure is upstream of surface content: the shader never exists, so
there is nothing to sample. Fix the compile and re-evaluate whether the old
`blocks/rectangles` symptom returns.

### 5.2 Root cause A — `uint` bit index into `bitfieldExtract` (recompiler)

GLSL's `bitfieldExtract(value, offset, bits)` accepts only an **`int`** offset
and count. The Metal border-colour emulation passes a `uint`:

`rpcs3/Emu/RSX/Program/GLSLSnippets/RSXProg/RSXFragmentTextureOps.glsl:183`
(from Part 1 commit `d864d7978`, T11):

```glsl
bool _border_test(const in sampler_info params, const in uint bit, const in float coord)
{
    return _test_bit(params.flags, bit) && (coord < 0.0 || coord > 1.0);
}
```

`_test_bit(x, y)` expands to `_get_bits(x, y, 1)` → `bitfieldExtract(x, y, 1)`
(`RSXProgramCommon.glsl:4,6`). With `bit` a `uint`, glslang reports:

```
ERROR: 0:645: 'bitfieldExtract' : no matching overloaded function found
ERROR: 1 compilation errors.  No code generated.
```

This is the **recompiler** fragment path (`MTLTraits::recompile_fragment_program`
in `MTLProgramPipeline.cpp`), and it matches the log's message exactly:

```
0:00:57.756940 Metal: fragment SPIR-V compilation failed (fp id 4)
0:00:57.757719 Metal: library creation failed for msl bytes 0: unknown
0:00:57.782998 Metal: asynchronous pipeline failed (vp 3, fp 4): library compilation failed
```

`_BORDER_1/2/3` only expand when a sampled texture carries a non-preset border,
which is why only some programs failed (fp 4, fp 6, fp 8; earlier run fp 1, 3,
7) and the failing line shifts by ±1 with the prologue length (644/645/646).

**Fix (working tree, this session):** `const in uint bit` → `const in int bit`.
`grep -rn "const in uint bit" rpcs3/Emu/RSX/` now returns nothing.

### 5.3 Root cause B — the interpreter twin (same bug)

`rpcs3/Emu/RSX/Program/GLSLInterpreter/FragmentInterpreter.glsl:146`, added by
Part 2 **N19** (Metal-only border emulation):

```glsl
-bool _interpreter_border_test(const in sampler_info params, const in uint bit, const in float coord)
+bool _interpreter_border_test(const in sampler_info params, const in int bit, const in float coord)
```

The interpreter reports a different message
(`Metal: interpreter fragment GLSL compilation failed`), so it was not the log's
`fragment SPIR-V` failure, but it was the same latent defect and is now fixed.

### 5.4 Root cause C — GLSL `as_*` intrinsics in an MSL kernel

`rpcs3/Emu/RSX/MTL/MTLCommandRecorder.cpp` (depth pack/unpack MSL, kernels
`rsx_depth_to_pack` / `rsx_pack_to_depth`, from Part 1 `d864d7978`) used GLSL
bit-cast intrinsics. MSL has no `as_uint` / `as_float`; it uses
`as_type<T>(...)`. The log showed:

```
0:00:08.451917 Metal: depth conversion library creation failed:
             program_source:52:15: error: use of undeclared identifier 'as_uint'
```

Five sites fixed (lines 405, 419, 420, 451, 468):

```cpp
- as_uint(v)      -> as_type<uint>(v)
- as_float(0x..u) -> as_type<float>(0x..u)
- as_uint(scaled) -> as_type<uint>(scaled)
```

After the fix the current log has **0** `as_uint` occurrences. Every other raw
`<metal_stdlib>` block in `MTL/` was swept for the same class
(`as_*`, `*BitsTo*`, `bitfieldExtract`, `texelFetch`, …); `MTLUpscaler.cpp`
already used `as_type`, and no other offender remains.

### 5.5 Evidence table (current run, `~/Library/Caches/rpcs3/RPCS3.log`)

| Time | Line | Event |
|---|---|---|
| 0:00:57.756936 | 28859 | `ERROR: 0:645: 'bitfieldExtract' ...` |
| 0:00:57.756940 | 28864 | `fragment SPIR-V compilation failed (fp id 4)` |
| 0:00:57.757719 | 28866 | `library creation failed for msl bytes 0: unknown` |
| 0:00:57.782998 | 28943 | `asynchronous pipeline failed (vp 3, fp 4)` |
| 0:00:59.683604 | 29190 | `ERROR: 0:646: 'bitfieldExtract' ...` (fp 6) |
| 0:01:02.313743 | 31972 | `ERROR: 0:644: 'bitfieldExtract' ...` (fp 8) |

Counts: `bitfieldExtract` = 3, `fragment SPIR-V compilation failed` = 3,
`as_uint` = 0, N5/N6 refusal strings = 0.

### 5.6 Capture hook for a still-failing shader

The existing level-5 dump writes GLSL **after** the SPIR-V compile, so a failing
shader was never captured. A bounded pre-compile dump was added (committed in
`6afa59eb3`), `MTLProgramPipeline.cpp` around line 1302:

```cpp
#if MTL_DEBUG_LOGS
    // TODO(excise): level 5; the GLSL before the compile, so a program that
    // fails validation still leaves the source that failed.
    if (::mtl::probe::at_least(5))
    {
        std::error_code dump_error;
        std::filesystem::create_directories(probe::dump_directory(), dump_error);
        std::ofstream(std::string(probe::dump_directory()) + "/fp-" +
            std::to_string(data.id) + ".pre.glsl") << glsl;
    }
#endif
```

To capture (only needed if a shader still fails after §5.2):

```sh
MTL_PROBE=5 MTL_PROBE_DUMP_DIR="$PWD/build/probe-dump" \
  ./build-tests/bin/rpcs3.app/Contents/MacOS/rpcs3 \
  "filesdump/Demon's Souls (USA)/Demon's Souls (USA)"
# then inspect build/probe-dump/fp-4.pre.glsl around the reported line
```

This dump is `TODO(excise)`-fenced and must be removed (or kept behind the
release fence consistently) before the release scrub.

### 5.7 Game/config under test

Global `~/Library/Application Support/rpcs3/config.yml`:

| Setting | Value |
|---|---|
| Renderer | Metal |
| Resolution | 1280×720, scale **100** |
| Shader Mode | Async Recompiler with Shader Interpreter |
| Shader Compiler Threads | 0 (auto) |
| Write Color Buffers | true |
| Write Depth Buffer | false |
| Read Color Buffers | false |
| Read Depth Buffer | false |
| MSAA | Auto |
| VSync | Disabled |
| `metal_*` keys | none → defaults |

Per-game `custom_configs/config_BLUS30443.yml`:

| Setting | Value |
|---|---|
| Renderer | Metal, scale 100 |
| Metal Present Thread | **true** |
| Metal Frames In Flight | 3 |
| Metal Shader Math Mode | Relaxed |
| Metal Invariance | true |
| Conservative Metal Barriers | true |
| Metal Pipeline Archive | true |
| Metal Interpreter Mode | Hybrid |
| Metal Depth Bias Scale | 1 |
| Metal Diagnostics Overlay | false |
| Metal GPU Capture Frame | 0 |
| Metal GPU memory budget (MB) | 0 |
| Write Color / Depth | true / false |
| Read Color / Depth | false / false |
| MSAA | Auto |
| VSync | Disabled |

The per-game config exercises the present thread (N39/N45) and the hybrid
interpreter, which is correct for reproducing the current failure.

---

## 6. Constraints and invariants (do not violate)

1. **Commit identity:** author and committer must be
   `hsaka -1.0 <340957754+hsakaminusone@users.noreply.github.com>`.
2. **`release/metal4`** stays a single squashed commit with **no docs and no
   instrumentation**; never force-push `origin/metal4`.
3. `.kk-mesa` (KosmickKrisp) is a read-only reference; make no Mesa changes.
4. **F12** is the only capture trigger. Diagnostics are default-off, bounded, and
   fenced with `EXCISE` / `TODO(excise)`. `MTL_DEBUG_LOGS` defaults to 1; the
   release scrub removes `EXCISE` blocks, so **both** the diagnostic and the
   scrubbed path must compile.
5. Leave `DS-STROBE-INVESTIGATION.md` untouched unless its own tracked change
   requires it.
6. Do **not** use `pkill -f rpcs3`; kill by exact PID only.
7. No Vulkan/OpenGL switch for differential Demon's Souls testing; code
   comparison is allowed.
8. Docs are finalised at the very end; intermediate commits are allowed.

---

## 7. Recovery recipe (from a fresh shell)

```sh
cd /Users/abhakash/PersonalWS/rpcs3

# 1. Confirm state
git rev-parse --abbrev-ref HEAD          # metal4-dev
git log --oneline -1                     # 6afa59eb3 ...
git status --short                       # expect empty

# 2. Build + test
cmake --build build-tests -j 10
build-tests/bin/rpcs3_test                # expect 704/704 (2 disabled)

# 3. Release gate (currently fails: 34 residuals, see §2.3)
python3 .metal4-release-scrub.py check

# 4. Run the game
./build-tests/bin/rpcs3.app/Contents/MacOS/rpcs3 \
  "filesdump/Demon's Souls (USA)/Demon's Souls (USA)"
# Fresh log: ~/Library/Caches/rpcs3/RPCS3.log (truncated each launch)

# 5. If a shader still fails, capture its source
MTL_PROBE=5 MTL_PROBE_DUMP_DIR="$PWD/build/probe-dump" \
  ./build-tests/bin/rpcs3.app/Contents/MacOS/rpcs3 \
  "filesdump/Demon's Souls (USA)/Demon's Souls (USA)"
```

Useful log greps:

```sh
grep -nE "bitfieldExtract|as_uint|SPIR-V compilation failed|library creation failed" \
  ~/Library/Caches/rpcs3/RPCS3.log
grep -nE "is not a copy|has no bit-preserving route|does not describe the same guest bytes" \
  ~/Library/Caches/rpcs3/RPCS3.log      # N5/N6 surface-inheritance refusals
```

---

## 8. Next steps, in order

1. **Finish the black screen.** The working tree has the `uint`→`int` fix in
   `RSXFragmentTextureOps.glsl`; rebuild, relaunch, confirm the
   `bitfieldExtract` and `as_uint` errors are gone and the world renders. If a
   shader still fails, use the §5.6 pre-compile dump. Only then re-check the
   original "blocks/rectangles" symptom (N5/N6) with the refusal greps.
2. **N52 remainder.** Replace tautological tests with fixed byte vectors; add
   CPU mirrors for the MSL kernels; correct the implementation log.
3. **N48 remainder.** Worker-thread archive flush and generation-0 rotation.
4. **N50.** Final Metal-only formatting pass (do not reformat upstream files).
5. **Scrub.** Move diagnostic declarations behind the `EXCISE` fence and clear
   the two orphans; get `python3 .metal4-release-scrub.py check` clean.
6. **Blocked items, when a validation session is available:** N16 (packed 16-bit
   writes), N22 (compiler concurrency), N40 (present drawable wait), N42 (AppKit
   off-main-thread).
7. **Release:** re-author the batch to the required identity, update docs, then
   squash to `release/metal4` with no docs/instrumentation.

---

## 9. Key file map

| Concern | File(s) |
|---|---|
| Interpreter GLSL (N19, N21) | `rpcs3/Emu/RSX/Program/GLSLInterpreter/FragmentInterpreter.glsl`, `VertexInterpreter.glsl` |
| Recompiler fragment GLSL (N4, T11) | `rpcs3/Emu/RSX/MTL/MTLFragmentProgram.cpp`, `.../GLSLSnippets/RSXProg/RSXFragmentTextureOps.glsl` |
| Shader assembly / compile / MSL | `rpcs3/Emu/RSX/MTL/MTLShaderInterpreter.cpp`, `MTLProgramPipeline.cpp`, `SPIRVCommon.cpp` |
| Typeless copies / depth kernels | `rpcs3/Emu/RSX/MTL/MTLCommandRecorder.cpp`, `MTLFormats.cpp` |
| Surfaces / inheritance (N5, N12) | `rpcs3/Emu/RSX/MTL/MTLSurface.cpp` |
| Present thread (N36–N45) | `rpcs3/Emu/RSX/MTL/MTLPresentFrame.cpp`, `MTLGSRender.cpp`, `MTLPresenter.cpp` |
| Draw prepare/emit split | `MTLDrawPrepare.cpp`, `MTLDrawEmit.cpp` |
| Diagnostics / scrub | `MTLInstrumentation.h`, `MTLCapture.*`, `MTLDiagnosticState.h`, `MTLFrameCapture.*`, `MTLStats.cpp` |
| Settings | `rpcs3/Emu/system_config.h`, `rpcs3/rpcs3qt/emu_settings_type.cpp`, `rpcs3/rpcs3.plist.in` |
| Tests | `rpcs3/tests/test_rsx_metal4_state.cpp`, `test_rsx_metal4_format_roundtrip.cpp` |

---

## 10. Timeline of this session (for context)

| Time (local) | Event |
|---|---|
| ~19:00–20:00 | Part 2 batch staged in `7a70e129a`; N45 present-thread startup crash fixed with `stx::launch_retainer{}` |
| 20:17 | F12 screenshot captured; audio/input/FPS confirmed, screen black |
| 20:21 | N19 interpreter `uint`→`int` fix, `as_uint`→`as_type` fix |
| 20:25 | Build green (704/704); app relaunched; black screen persisted |
| 21:01 | Batch committed as `6afa59eb3` and pushed to `origin/metal4-dev` |
| this pass | Recompiler twin `RSXFragmentTextureOps.glsl:183` `uint`→`int` found and fixed; rebuild started; this document written |

---

## 11. The single most important open question

**Do the fragment shaders now compile after the `RSXFragmentTextureOps.glsl`
`uint`→`int` fix?** The evidence says the failing programs were the recompiler
path, and that helper is the recompiler's only `uint`-offset `bitfieldExtract`.
If the next run's log is free of `bitfieldExtract` and `as_uint`, the black
screen should be gone; if it is not, the pre-compile dump in §5.6 will name the
exact source line, and the fix will be local to whatever snippet that line is in.
