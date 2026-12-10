# Metal 4 Backend Review IX: new bugs, exact fixes, state-of-the-art gaps, moonshots

**Date:** 2026-12-10
**Branch reviewed:** `metal4-dev` at `1016ed3b6` ("rsx/metal4: translate a shader program on the compiler pool").
**Previous review:** REVIEW-VIII at `9c374a2db` (docs commit `bbec1f820`).
**Scope:** the 75 commits pulled after REVIEW-VIII. They are mostly the REVIEW-VIII fix commits (B-1 to B-14, D-1 to D-11, P-1 to P-4) plus the CPU-native series (sub-page guard, fault-site stubs, page index, code-chunk reuse, region formation, IBTC, STVLX/STVRX).
**Method:** static reading of code and diffs, one commit at a time, no subagents. Nothing was built or run. Every line number below was re-read at `1016ed3b6` on the date above.

---

## How to read this document

Labels:

- **VERIFIED.** Re-read at `1016ed3b6` today; the defect is visible in the quoted lines.
- **REASONED.** The code is quoted, but the failure depends on runtime timing or driver behaviour I could not observe. The recipe says how to confirm it.
- **ESTIMATE.** A judgement, not a measurement.
- **NOT REVIEWED.** Listed in §5 so nobody assumes coverage that doesn't exist.

New IDs in this review:

- **H-n:** a high-priority bug. Fix before any customer build.
- **M-n:** a medium defect. Fix before the backend becomes the default.
- **L-n:** a low-priority defect or cleanup.
- **S-n:** a state-of-the-art gap (a feature, not a bug).
- **MS-n:** a moonshot (a structural redesign).

Each bug recipe uses the same layout: **What is wrong**, **Where**, **Why it happens**, **Exact change**, **How to check it**, **Commit message**.

Commit rules are unchanged: commit as `hsaka -1.0 <340957754+hsakaminusone@users.noreply.github.com>` using `git -c user.name="hsaka -1.0" -c user.email="340957754+hsakaminusone@users.noreply.github.com" commit ...`. Never force-push `origin/metal4`. Cut `release/metal4` with the scrubber's `release` subcommand, fast-forward only.

**Two cache versions must be bumped by the fixes in this review.** Forgetting either one means the fix never reaches a user with a warm cache:

| Constant | Where | Today | Bump for |
|---|---|---|---|
| `MTL_GENERATOR_VERSION` | `rpcs3/Emu/RSX/MTL/MTLDevice.h:87` | `7` | H-1 (vertex interpreter text changes) |
| PPU object name `"v11"` | `rpcs3/Emu/Cell/PPUThread.cpp`, the `fmt::append(obj_name, "v11" RPCS3_CACHE_FLAVOUR "-kusa-...` line (about 5902) | `v11` | H-3 and H-4 (PPU code generation changes). See M-8: the IBTC and STVLX commits already changed code generation without a bump. |

---

## 0. Summary

### 0.1 Verdict

Most REVIEW-VIII fixes landed correctly:

- B-1 (prune filter), B-12 (CRLF restore: the raw diff against upstream equals the ignore-CR diff);
- B-5 (sampler retirement), B-7 (barrier carry, now per stage), B-8 (depth-mirror generation coverage);
- B-10 (JIT guard depth), B-11 (WFE gated to `__APPLE__`), B-13 (95% allocation cap);
- D-1 to D-9 and D-11, P-1 to P-4.

The batch introduced **four high-priority bugs**:

1. **H-1:** the vertex interpreter's step cap is compiled out on Metal.
2. **H-2:** every game stop leaks the whole frame ring.
3. **H-3:** STVLX/STVRX became a non-atomic 16-byte read-modify-write.
4. **H-4:** the IBTC (indirect-branch cache) is slower than the path it replaced and can go stale.

There are also eight medium defects (§3) and ten low ones (§4).

The larger lesson is in §8. Most of these 75 commits are point fixes for the same five structural problems:

- ad-hoc GPU lifetime and waiting;
- incremental barrier tracking;
- an interpreter that needs runtime hang guards;
- no agreed memory model;
- an experimental JIT tier landing piecemeal in shared code.

The moonshots each remove one of those categories.

### 0.2 Fix first (in this order)

1. **H-1** Emit `MTL_INTERPRETER_MAX_STEPS` in `build_vertex_glsl`, then bump `MTL_GENERATOR_VERSION` to 8.
2. **H-2** Make teardown waits ignore `Emu.IsStopped()`.
3. **H-3** Replace the STVLX/STVRX merge-store with aligned partial stores. Bump the PPU object version.
4. **H-4** Remove the IBTC, or put it behind a default-off flag with the four fixes listed. Bump the PPU object version (same bump as H-3).
5. **M-1** Index subrange copy: take the right source buffer and pass the right length. The wrong length can read past the end of the ring buffer.
6. **M-2** MSL regeneration race.
7. **M-3** Don't apply the allocation cap to memoryless textures.
8. **M-5** Hang recovery: invalidate only what the dropped commit wrote.
9. **Neo log line** (M-4): one boot on the MacBook Neo, then read the `guest window accounting` line. It decides whether MS-4 is urgent.

### 0.3 Percent done (ESTIMATE)

| Scope | VIII | IX | Why |
|---|---|---|---|
| REVIEW-VII as a whole | ~50% | ~58% | B and D items landed; CPU-12 frontend exists but is unused |
| Tier 1 (must fix before default) | ~65% | ~75% | Loss, recovery and cap work landed; H-1 and H-2 are regressions inside Tier 1 |
| Tier 2 (Vulkan parity) | ~45% | ~48% | Little movement |
| Tier 3 (best in class) | ~15% | ~15% | No render graph, no MetalFX, no flexible pipelines yet |

### 0.4 Scorecard (ESTIMATE, 0–10)

| Dimension | VIII | IX | Why |
|---|---|---|---|
| Correctness | 6 | 6 | B-2, B-7 and B-8 closed; H-1, H-3 and M-1 opened |
| Robustness | 5 | 6 | Recovery budget, keep-queue-on-single-hang, stop-aware waits; H-2 leaks on stop |
| Performance | 5 | 5 | Upload and spill work help; the IBTC regresses PPU indirect calls |
| Memory | 4 | 5 | Hard cap landed; import accounting still unmeasured on the Neo |
| Maintainability | 3 | 3 | `end_draw` 1,784 lines, `emit_geometry` 1,512, `present_frame` 898 |
| Testability | 3 | 4 | New unit tests for the timeline, tiles and CPU pieces; still no device or replay tests |
| Observability | 7 | 7 | Unchanged |
| Release hygiene | 4 | 6 | Compile gate in CI, `workflow_dispatch` release, comment lint fails the build |
| CPU (Apple silicon) | 6 | 5 | WFE gated correctly, but H-3 and H-4 are live in every PPU LLVM build |

---

## 1. Status against REVIEW-VIII

### 1.1 Verified done

| Item | Evidence at `1016ed3b6` |
|---|---|
| B-1 prune | Only `v<N>` folders other than `keep` are removed |
| B-2 guard order | `FragmentInterpreter.glsl:727-738`: the guard runs after the flow-control rewrites |
| B-3 cap gating | The cap is under `#ifdef MTL_INTERPRETER_MAX_STEPS` in both interpreters. **The vertex side is now off on Metal too: see H-1.** |
| B-4 generator version | `MTL_GENERATOR_VERSION = 7` (`7b6a563a7`, `e40622e29`) |
| B-5 sampler retire | Evicted samplers retire through `samplers.collect()` (`MTLGSRender.cpp:1038`) |
| B-6 single drain | Debug `ensure` in `drain_feedback()` (`MTLCommandRecorder.cpp:5115-5122`). **It fires on cross-thread teardown: see L-1.** |
| B-7 carry | Per-stage carry (`0aaa449be`, `MTLBarrier.h`) |
| B-8 depth generation | Every surface writer bumps it |
| B-9 stop-aware waits | `wait_backend::stopped` (`MTLTimeline.h:43-44, 74-77`). **Over-applied to teardown: see H-2.** |
| B-10 JIT guard depth | `24a831d09` |
| B-11 WFE | `398217872`, `#ifdef __APPLE__` |
| B-12 CRLF | The raw diff against `b42e424bf` equals the ignore-CR diff |
| B-13 hard cap | `allocation_fits_working_set` (`MTLDevice.h:99-103`), checked in `heap_pool::create_heap` (`MTLResourceManager.cpp:160`). **Also applied to memoryless textures: see M-3.** |
| B-14 free MSL | `drop_msl_source()` (`MTLProgramPipeline.cpp:550`). **Regeneration races: see M-2.** |
| D-1 recovery cap and epoch | `recovery_budget` (`MTLTimeline.h:106-128`), `feedback_from_current_epoch` (`:97`) |
| D-2 bounded wait before reset | `adopt_queue` waits on the old queue for 2 s (`MTLCommandRecorder.cpp:3233-3251`) |
| D-3 overflow carries the worst fault | `m_worst_*` and `m_feedback_overflow` (`MTLCommandRecorder.cpp:5050-5075, 5139-5141`). **The fields aren't read as a group: see L-2.** |
| D-4 readback after loss | Readback waits carry the epoch |
| D-5 spill cap | `max_spill_per_slot = 128 MB` (`MTLCommandRecorder.cpp:4313`). **Refusals log an error every time: see L-3.** |
| D-6 index copy at record time | Done |
| D-7 validate then encode | `can_swap_bytes_batch` / `encode_swap_bytes_batch` (`MTLCommandRecorder.h:446-454`) |
| D-8 one dummy format | `k_dummy_color_format` (`MTLFramebuffer.cpp:277`) |
| D-9 flush union | `7ca0702a3`, `JITLLVM.cpp:237-260` |
| D-10 hashing gated to Metal | Gated, but by a configuration lookup on every call: see M-6 |
| D-11 event wait | `producer_wait` uses `wait_for_value` (`MTLFlushQueue.h:78-112`) |
| ST-3 keep the queue after one hang | `2fbed95fb` and `hang_is_a_repeat` (`MTLTimeline.h:136-139`). **It over-invalidates: see M-5.** |
| P-1 compile gate in CI | `.github/workflows/rpcs3.yml:271`. **It covers only Metal translation units: see L-6.** |
| P-2 release dispatch | `.github/workflows/metal4-release.yml:10` |
| P-3 comment lint | `2b407e703`: the scrubber now fails on internal IDs |
| P-4 dead code | `clip_surface_write_range` deleted (in `2b407e703`; see L-5) |

### 1.2 Still open from REVIEW-VIII

| Item | Status |
|---|---|
| Q-1 per-frame guest-fault counter | **Not done.** No counter exists in `vm`, `Cell` or `MTL`. It is still the prerequisite for any write-tracking decision (MS-5). |
| Q-3 uninitialised private arrays | Interpreter register files are zeroed (`e40622e29`). The general audit of generated MSL wasn't done. |
| Q-4 FB25499479 shift audit | Not done |
| P-5 stale implementation doc | `docs/research/metal4/design/METAL4-REVIEW-IMPLEMENTATION.md` still exists |
| P-6 split giant functions | Not started: `end_draw` (`MTLDrawPrepare.cpp:1361`, 1,784 lines), `emit_geometry` (`MTLDrawEmit.cpp:2103`, 1,512), `present_frame` (`MTLPresentFrame.cpp:893`, 898; it grew by 42) |
| §6 tests | T-B1, T-B9, T-D1 and the tile tests exist. T-B2, T-1, T-B4 (generator hash), T-B7 and T-IDX above the kernel threshold are still missing. No device-backed smoke test. |
| §7.3 Neo validation run | Not done. Nothing has been measured on the A18 Pro since the stall fixes. |
| REVIEW-VII leftovers | See §6 |

---

## 2. High-priority bugs (H-1 to H-4)

### H-1. The vertex interpreter's step cap is compiled out on Metal (VERIFIED, high)

**What is wrong.** B-3 moved both interpreter caps behind `#ifdef MTL_INTERPRETER_MAX_STEPS`, so Vulkan and OpenGL don't get them. Only the fragment builder defines that macro. The vertex interpreter's cap is therefore dead on Metal as well. An RSX vertex program with a runaway loop (or a corrupt branch target that cycles) spins the vertex stage until the GPU watchdog kills the command buffer. That is the hang class behind [#19925](https://github.com/RPCS3/rpcs3/issues/19925) and ST-2 that the cap was written to stop.

**Where.**

- `rpcs3/Emu/RSX/MTL/MTLShaderInterpreter.cpp:74-135` (`build_vertex_glsl`) emits `_METAL_INTERPRETER` at line 97 but no step-cap define.
- `rpcs3/Emu/RSX/MTL/MTLShaderInterpreter.cpp:308` (`build_fragment_glsl`) emits `#define MTL_INTERPRETER_MAX_STEPS 4096u`.
- `rpcs3/Emu/RSX/Program/GLSLInterpreter/VertexInterpreter.glsl:476-491`:

```glsl
uint vp_steps = 0u;
while (current_instruction >= 0 && current_instruction < 544)
{
    ...
#ifdef MTL_INTERPRETER_MAX_STEPS
    if (++vp_steps > 4352u)
    {
        gl_Position = vec4(0.0, 0.0, 2.0, 1.0);
        return;
    }
#endif
```

**Why it happens.** `aff6efd97` gated the vertex check on a macro that only the fragment builder emits. The vertex check also uses a literal (`4352u`, 544 instructions × 8) rather than the macro's value, so the macro acts only as an on/off switch. Nobody noticed that the vertex builder never turns it on.

**Exact change.**

1. Give the vertex side its own macro, so the shared GLSL doesn't depend on a fragment-sized constant. In `VertexInterpreter.glsl`:

```glsl
#ifdef MTL_INTERPRETER_MAX_VP_STEPS
    if (++vp_steps > MTL_INTERPRETER_MAX_VP_STEPS)
    {
        gl_Position = vec4(0.0, 0.0, 2.0, 1.0);
        return;
    }
#endif
```

   Update the comment block at lines 470-475 to name `MTL_INTERPRETER_MAX_VP_STEPS`. Vulkan and OpenGL still never define it, so they're unchanged.

2. In `build_vertex_glsl`, right after `out << "#define _METAL_INTERPRETER 1\n\n";` (line 97):

```cpp
// 544 instructions, each reachable eight times through nested loops, bounds
// every legitimate vertex program; past that the vertex is clipped instead
// of running into the GPU watchdog.
out << "#define MTL_INTERPRETER_MAX_VP_STEPS 4352u\n\n";
```

3. `MTLDevice.h:87`: `constexpr u32 MTL_GENERATOR_VERSION = 8;`. The interpreter text changes, and archived interpreter pipelines must not be served.

**How to check it.**

- Unit test (next to the existing interpreter text tests in `rpcs3/tests/test_rsx_metal4_*.cpp`):
  - the Metal vertex interpreter source contains `#define MTL_INTERPRETER_MAX_VP_STEPS`;
  - `program_common::interpreter::get_vertex_interpreter()` alone (the Vulkan and OpenGL path) does not define it.
  - If `build_vertex_glsl` sits in an anonymous namespace, expose it as `mtl::interpreter::vertex_source(u64 options)` for the test.
- Extend T-1 (REVIEW-VIII §6) to assert the macro is **used** after it is defined: the text contains both the define and `vp_steps > MTL_INTERPRETER_MAX_VP_STEPS`.

**Commit message.** `rsx/metal4: turn the vertex interpreter step cap back on`

---

### H-2. Every game stop leaks the whole frame ring (VERIFIED, high)

**What is wrong.** On stop, `command_recorder::shutdown()` must drain the frame ring before releasing the slots' Metal objects. It calls `await_value(..., "shutdown", ...)`, whose wait backend includes `[] { return Emu.IsStopped(); }`. `Emu.IsStopped()` is true for the whole `stopping` state, and `stopping` is exactly when the renderer tears down. The wait returns `stopped` on its first slice, `idle` is false, and every in-flight slot leaks: command buffers, allocators, upload rings, spill chunks, the graveyard and the label staging buffer. Each slot holds megabytes, and the recorder keeps three slots plus the present recorder. On an 8 GB machine, a few stop/boot cycles in one session add up.

It also logs a misleading error every time: "the frame ring did not drain in N s, k slot(s) still in flight; their objects are leaked rather than released". It took zero seconds, not N.

**Where.**

- `rpcs3/Emu/System.h:419`: `bool IsStopped(bool test_fully = false) const { return test_fully ? m_state == system_state::stopped : m_state <= system_state::stopping; }`
- `rpcs3/Emu/RSX/MTL/MTLCommandRecorder.cpp:2714-2725`: the backend with `[] { return Emu.IsStopped(); }` at 2719.
- `MTLCommandRecorder.cpp:2777-2781`: a second `if (Emu.IsStopped()) return false;` inside the timeout branch.
- `MTLCommandRecorder.cpp:2866`: `const bool idle = await_value(target, "shutdown", std::max<u32>(timeout_seconds, 1), 1);`
- `MTLCommandRecorder.cpp:2868-2879`: the leak branch.
- `MTLTimeline.h:74-77`: `wait_for_value` checks `stopped()` before the deadline, so the first slice already returns.
- Callers: `MTLGSRender.cpp:719, 741, 752` (`recorder.shutdown(budget())`).

**Why it happens.** B-9 was right for waits on the RSX thread *while the game runs*: a guest thread blocked in a frame or readback wait must not stop shutdown from progressing. It was applied to the one wait whose job is to finish during shutdown.

**Exact change.**

1. Add a purpose to the wait. In `MTLCommandRecorder.h` next to `await_value` (line 808):

```cpp
// Why the caller waits.  A frame or read-back wait gives up when the
// emulator stops, so a guest blocked on the GPU cannot hold the stop.
// A teardown wait runs during the stop and must finish its drain, bounded
// only by its own deadline.
enum class wait_purpose : u8
{
    frame,
    teardown,
};

bool await_value(u64 value, const char* what, u32 timeout_seconds = 10, u32 max_timeouts = 0,
    wait_purpose purpose = wait_purpose::frame);
```

2. In `await_value` (`MTLCommandRecorder.cpp:2689`), build the stop predicate from the purpose:

```cpp
std::function<bool()> stopped;

if (purpose == wait_purpose::frame)
{
    stopped = [] { return Emu.IsStopped(); };
}

const wait_backend backend
{
    [this] { return static_cast<u64>(m_completion_event->signaledValue()); },
    [this](u64 target, u64 timeout_ms) { m_completion_event->waitUntilSignaledValue(target, timeout_ms); },
    [this] { return m_lost && m_lost->load(std::memory_order_acquire); },
    std::move(stopped),
    [] { return std::chrono::steady_clock::now(); },
    [this] { drain_feedback(); },
};
```

   `wait_backend::stopped` is already documented as optional, and `wait_for_value` tests `backend.stopped && backend.stopped()`, so an empty function is safe.

3. Guard the second stop check (line 2778): `if (purpose == wait_purpose::frame && Emu.IsStopped())`.

4. `shutdown()` line 2866:

```cpp
const bool idle = await_value(target, "shutdown", std::max<u32>(timeout_seconds, 1), 1, wait_purpose::teardown);
```

5. Fix the log at 2877-2878: it prints `recorder_feedback_timeout`, but the wait used `std::max<u32>(timeout_seconds, 1)`. Print the value actually waited (see L-4).

6. Audit the other waits that run during stop:
   - `wait_idle()` (2810): check whether `MTLGSRender::on_exit` or the destructor calls it. If so, give it the teardown purpose too.
   - The `adopt_queue` wait at 3240-3250 keeps the stop predicate. Recovery during a stop should give up.

**How to check it.**

- Unit test at the `wait_for_value` level: with `stopped` empty, a backend whose `signaled()` reaches the target on the third poll returns `signaled`. With `stopped` returning true, it returns `stopped` on the first poll. This pins the contract `await_value` now relies on.
- Pure helper test: factor `std::function<bool()> stop_predicate_for(wait_purpose)` and assert it is empty for `teardown`.
- Manual (yours, on the Neo): stop Demon's Souls mid-gameplay. The log must not contain "the frame ring did not drain", and the return to the game list must still take under 2 s (REVIEW-VIII §7.3 step 6). The drain normally completes in one frame time.

**Commit message.** `rsx/metal4: let the shutdown drain finish while the emulator is stopping`

---

### H-3. STVLX/STVRX write bytes the guest never stored (VERIFIED, high)

**What is wrong.** `15fd90133` replaced the masked store with "load 16 bytes, select, store 16 bytes". The bytes outside the guest's range are written back from a copy read a few instructions earlier. If anything else writes one of those bytes in between, that write is lost:

- another PPU thread;
- an SPU DMA `PUT`;
- RSX writing back a surface;
- the reservation path (`stwcx`/`stdcx` on another thread to the same 16 bytes).

On real hardware, `stvlx`/`stvrx` never touch bytes outside the range. PS3 code uses them heavily for unaligned vector stores into shared job structures (SPURS task lists, ring buffers), which is exactly where another thread owns the neighbouring bytes.

STVRX already got an aligned fast path that skips the store when `offset == 0` (`PPUTranslator.cpp:3972-3982`). The commit also acknowledges the MMIO-neighbour problem in its comment, but the general case remains.

**Where.**

- `rpcs3/Emu/Cell/PPUTranslator.cpp:3919-3942` (`STVLX`): lines 3928-3930 do the load, select and store.
- `PPUTranslator.cpp:3964-4001` (`STVRX`): lines 3984-3986.
- The original code (before `15fd90133`): `m_ir->CreateMaskedStore(data.eval(m_ir), GetMemory(m_ir->CreateAnd(addr, ~0xfull)), llvm::Align(16), mask.eval(m_ir));`

**Why it happens.** On arm64 without SVE (every Apple chip), LLVM scalarises `llvm.masked.store` into 16 conditional byte stores and 31 branches, which motivated the change. The replacement trades correctness for speed.

**Exact change (recommended: aligned partial stores, at most 4 stores and no read-back).** The bytes a store-left writes are the contiguous range `[off, 16)` of the aligned block, and a store-right writes `[0, off)`, where `off = addr & 15`. Any contiguous range that ends (or starts) on a 16-byte boundary can be written with at most one store of each size 8, 4, 2 and 1, each naturally aligned. That's the classic alignment walk.

The `data` vector is already in guest memory order: lane `i` belongs to address `block + i`. Bitcasting it to `<2 x i64>`, `<4 x i32>` or `<8 x i16>` keeps that byte order, so element `k` of the `<N x iW>` view is exactly the bytes at `block + k*W/8`.

STVLX: write `[off, 16)`, walking up from `off`:

```cpp
void PPUTranslator::STVLX(ppu_opcode_t op)
{
    const auto addr = op.ra ? m_ir->CreateAdd(GetGpr(op.ra), GetGpr(op.rb)) : GetGpr(op.rb);
    const auto data = pshufb(get_vr<u8[16]>(op.vs), build<u8[16]>(127, 126, 125, 124, 123, 122, 121, 120, 119, 118, 117, 116, 115, 114, 113, 112) + vsplat<u8[16]>(trunc<u8>(value<u64>(addr) & 0xf)));
    const auto block = m_ir->CreateAnd(addr, ~0xfull);
    const auto off = m_ir->CreateAnd(addr, m_ir->getInt64(0xf));
    const auto vec = data.eval(m_ir);

    // Store-left writes [off, 16) of the aligned block and nothing else: a
    // neighbouring byte may belong to another thread, an SPU DMA or RSX.
    // Walking up from off, one naturally aligned store per set low bit
    // covers the range exactly.
    emit_partial_vector_store(block, off, vec, /*upward=*/true);
}
```

`emit_partial_vector_store` is a new private helper in `PPUTranslator`:

```cpp
// Writes the bytes [off, 16) (upward) or [0, off) (downward) of `vec` to the
// 16-byte block at guest address `block`, as at most one aligned store each
// of 8, 4, 2 and 1 bytes.  off == 0 upward is one 16-byte store; off == 0
// downward stores nothing.
void PPUTranslator::emit_partial_vector_store(Value* block, Value* off, Value* vec, bool upward)
{
    const auto store_piece = [&](u32 bytes, Value* pos)
    {
        const auto lanes = 16 / bytes;
        const auto view = m_ir->CreateBitCast(vec, llvm::FixedVectorType::get(m_ir->getIntNTy(bytes * 8), lanes));
        const auto value = m_ir->CreateExtractElement(view, m_ir->CreateUDiv(pos, m_ir->getInt64(bytes)));
        const auto ptr = GetMemory(m_ir->CreateAdd(block, pos));
        m_ir->CreateAlignedStore(value, ptr, llvm::MaybeAlign{bytes});
    };

    const auto when = [&](Value* cond, auto&& body)
    {
        const auto then_bb = BasicBlock::Create(m_context, "__pvs_then", m_function);
        const auto next_bb = BasicBlock::Create(m_context, "__pvs_next", m_function);
        m_ir->CreateCondBr(cond, then_bb, next_bb);
        m_ir->SetInsertPoint(then_bb);
        body();
        m_ir->CreateBr(next_bb);
        m_ir->SetInsertPoint(next_bb);
    };

    if (upward)
    {
        // off == 0: the whole block.
        when(m_ir->CreateICmpEQ(off, m_ir->getInt64(0)), [&]
        {
            m_ir->CreateAlignedStore(vec, GetMemory(block), llvm::MaybeAlign{16});
        });

        // pos advances through 1, 2, 4, 8 as each low bit is consumed.
        Value* pos = off;
        for (u32 bytes : {1u, 2u, 4u, 8u})
        {
            const auto bit = m_ir->CreateAnd(pos, m_ir->getInt64(bytes));
            const auto pos_now = pos;
            when(m_ir->CreateICmpNE(bit, m_ir->getInt64(0)), [&] { store_piece(bytes, pos_now); });
            pos = m_ir->CreateAdd(pos, bit);
        }
    }
    else
    {
        // [0, off): 8 at 0 if off&8, then 4 at off&8 if off&4, and so on.
        Value* pos = m_ir->getInt64(0);
        for (u32 bytes : {8u, 4u, 2u, 1u})
        {
            const auto bit = m_ir->CreateAnd(off, m_ir->getInt64(bytes));
            const auto pos_now = pos;
            when(m_ir->CreateICmpNE(bit, m_ir->getInt64(0)), [&] { store_piece(bytes, pos_now); });
            pos = m_ir->CreateAdd(pos, bit);
        }
    }
}
```

Notes:

- `pos` is computed with `add`/`and` outside the conditional blocks, so it dominates every use. The blocks only store.
- Each piece is naturally aligned. `pos` is a multiple of `bytes` at the point it's used: upward, all lower bits were already consumed; downward, `pos` is a sum of larger powers of two. So no store crosses the 16-byte block, and none crosses a page.
- Expected codegen on arm64: 4 test-and-branch instructions (`tbz`) plus at most 4 stores, versus 31 branches and 16 stores for the masked store. It's slightly more than the merge-store's 1 load, 1 select and 1 store, but correct.
- Keep the existing `fp_stage_watch` blocks after the store unchanged.

STVRX:

```cpp
void PPUTranslator::STVRX(ppu_opcode_t op)
{
    const auto addr = op.ra ? m_ir->CreateAdd(GetGpr(op.ra), GetGpr(op.rb)) : GetGpr(op.rb);
    const auto data = pshufb(get_vr<u8[16]>(op.vs), build<u8[16]>(255, 254, 253, 252, 251, 250, 249, 248, 247, 246, 245, 244, 243, 242, 241, 240) + vsplat<u8[16]>(trunc<u8>(value<u64>(addr) & 0xf)));
    const auto block = m_ir->CreateAnd(addr, ~0xfull);
    const auto off = m_ir->CreateAnd(addr, m_ir->getInt64(0xf));

    // Store-right writes [0, off) of the aligned block; off == 0 writes nothing.
    emit_partial_vector_store(block, off, data.eval(m_ir), /*upward=*/false);
}
```

The old aligned-skip block in STVRX (lines 3972-3982 comment and the `__stvrx_store` blocks) goes away: the downward walk stores nothing when `off == 0`.

**Fallback if you want the smallest diff:** revert both functions to `CreateMaskedStore`. It's correct, just slow on arm64.

**Do not** use a 128-bit compare-and-swap loop (`CASP`). It's correct but turns every unaligned vector store into an atomic with retries, which costs far more than the walk.

**Also:** bump the PPU object version `v11` → `v12` (see the top table and M-8). Without it, every user with a warm cache keeps running the merge-store.

**How to check it.**

- Unit test in `rpcs3/tests/` (the CPU-native tests already build a JIT): for each `off` in 0..15, fill a 16-byte block with `0xAA`, run STVLX from a vector of `0x00..0x0F`, and assert:
  - bytes `[off, 16)` equal the expected lanes;
  - bytes `[0, off)` are still `0xAA`.
  Mirror it for STVRX. That's 32 cases.
- Race test: thread A loops STVLX at `off = 8`, while thread B loops plain byte stores of an incrementing counter to byte 3 of the same block. After N iterations, byte 3 must equal B's last value. The merge-store fails this within thousands of iterations.

**Commit message.** `cpu: store STVLX/STVRX ranges without rewriting the neighbouring bytes`

---

### H-4. The IBTC is slower than what it replaced, and can go stale (VERIFIED, high)

**What is wrong.** Three separate problems:

1. **The hit path costs more than the miss path.** The old indirect call loaded `m_exec[target * 2]` (8 bytes) and `seg[target >> 1]` (2 bytes), two independent loads, then tail-called. The IBTC hit path does all of the following before the same tail call:
   - **Six atomic loads:** two `seq_cst` (`LDAR` on arm64, which can't be reordered past earlier stores) and four `acquire`.
   - **A real function call** to `__ibtc_epoch`, which is `get_ibtc_epoch()` → `jit_page::epoch()`, two out-of-line functions in other translation units. PPU code uses the GHC calling convention, where every register is caller-saved, so this C call forces LLVM to spill every live guest register around it.
   - **Six compares.**

   The comment calls the old path a "dependent table load". It wasn't: the target value comes straight from a register (CTR or LR), and the table address is `m_exec + target*2`, one load with no pointer chase.
2. **Cells alias.** There are only 64 cells per module (`PPUTranslator.h:90`, `ibtc_sites = 64`), assigned round-robin: `site = m_ibtc_site++ % ibtc_sites` (`PPUTranslator.cpp:689`). In a module with hundreds of indirect branches (every virtual call and every `bctr` through a function table), unrelated sites share cells and evict each other. Every eviction pays the miss path plus a compare-and-swap fill.
3. **It can go stale.** A hit trusts the cell while the global epoch is unchanged. The epoch is bumped only by `ppu_remove_hle_instructions` (`PPUThread.cpp:1223`, `note_invalidated`) and module destruction (`PPUThread.cpp:4005`, `note_invalidated_all`). Several other sites rewrite the execution table without a bump, so a cell filled before the write keeps calling the old entry:
   - `PPUThread.cpp:838`: `ppu_register_function_at(addr, size, ptr)` writes `ptr` directly. Its callers include:
     - `PPUThread.cpp:1193` in `ppu_form_branch_to_code` (game patches and far jumps installed at run time);
     - `PPUThread.cpp:5653` (far jumps);
     - `PPUModule.cpp:370` (HLE function stubs).
   - `PPUThread.cpp:1317, 1326`: debugger breakpoints installed and removed.
   - `PPUThread.cpp:521`: `ppu_fallback` installing the decoded interpreter entry.
   - `PPUThread.cpp:6332`: the `BLR_func` rewrite after a module compiles.

   Most of these happen at load time, before a cell could be filled. The run-time ones (patches through `ppu_form_branch_to_code`, breakpoints) are where a stale cell skips the change.

There's also no setting: the IBTC is unconditional in every PPU LLVM build (no key in `system_config.h`).

**Where.** `rpcs3/Emu/Cell/PPUTranslator.cpp:641-780` (`CallFunction`, the `indirect` branch); `PPUTranslator.h:88-90`; `PPUThread.cpp:26-30` (`get_ibtc_epoch`), `:5237` (symbol registration); `Utilities/jit_page_index.cpp:48-51` (`epoch()`), `:68-78` (`note_invalidated`).

**Exact change (recommended): remove it.**

1. Restore the pre-`8ec415eca` body of the `indirect` branch in `CallFunction`: store CIA, load `m_exec + target*2` and the segment, then tail-call. Keep the `ef3a80c0b` insight that everything must be emitted at the end of the block.
2. Delete `m_ibtc`, `m_ibtc_site` and `ibtc_sites` from `PPUTranslator.h`, `get_ibtc_epoch` from `PPUThread.cpp:26-30`, and the `"__ibtc_epoch"` entry at `:5237`.
3. Bump the PPU object version `v11` → `v12` (shared with H-3). This bump is mandatory here: cached objects compiled with the IBTC reference the `__ibtc_epoch` symbol. With the symbol removed and no bump, loading those objects fails symbol resolution.

**Alternative, if you want to keep it for measurement:** put it behind `cfg::_bool ppu_ibtc{ this, "PPU Indirect Branch Cache", false }` (not dynamic), add `ppu_settings::ibtc` to the object-name settings next to `subpage_guard` (`PPUThread.cpp:5894-5895`), and fix all three problems:

- **Epoch without a call.** Register a data symbol `__ibtc_epoch_ptr` pointing at `jit_page`'s `g_epoch` (expose it from `jit_page_index.cpp` as `const atomic_t<u64>* jit_page::epoch_address()`), and emit `load atomic i64, acquire` from it. No call, no spills.
- **No sequence lock.** Pack the cell into 16 bytes and use single-copy-atomic 128-bit access. Every Apple core implements FEAT_LSE2, under which an aligned `LDP`/`STP` of 16 bytes is single-copy atomic:
  - `word0 = (u64{target} << 32) | u32(epoch)`;
  - `word1 = host_entry | (u64{seg} << 48)`. User virtual addresses on arm64 macOS fit in 47 bits, and `seg` is the 16-bit segment index; shift it left by 13 after unpacking, as today.
  - Emit `load atomic i128, acquire, align 16` and `store atomic i128, release, align 16`. LLVM lowers both to `LDP`/`STP` when LSE2 is enabled (`+lse2`, implied by the `apple-*` CPUs).
  - The hit path becomes one 16-byte load, one 8-byte epoch load, and two compares.
- **No aliasing.** Size the cell array to the number of indirect sites in the module (count them in a pre-pass, or grow `ibtc_sites` to a per-module power of two at least as large as the site count).
- **No staleness.** Add `jit_page::note_invalidated(addr, 4)` in `ppu_register_function_at`'s `ptr` branch (line 838) and at the two breakpoint writes (1317, 1326). For the load-time bulk registration loops (5176, 5192), bump once after the loop, not per function.

Then measure:

- add `ibtc_hits`, `ibtc_misses` and `ibtc_fills` counters (relaxed atomics, logged every 10 s at notice level, under a debug setting);
- compare frame time against the flag off in two titles, one with heavy virtual dispatch (Demon's Souls) and one SPURS-heavy title.

Keep it only if the win is above noise.

**How to check it.**

- After removal: the PPU LLVM object for a test module contains no `__ibtc` global (`llvm-objdump --syms` on a cached `.obj`).
- With the flag kept: a unit test that patches the target of a filled site through `ppu_register_function_at(addr, 4, new_ptr)` and asserts the next call reaches `new_ptr`.

**Commit message (removal).** `cpu: drop the indirect-branch cache; the table load it fronted was already one load`

---

## 3. Medium defects (M-1 to M-8)

### M-1. The misaligned index-subrange copy can read the wrong buffer and pass a length past the ring's end (VERIFIED, medium-high)

**What is wrong.** When a 16-bit subrange starts at a 2-byte offset, `02dc9aee4` copies it to a 4-byte-aligned span of the index ring. That copy has two defects:

1. **Wrong source buffer.** The source pointer is derived from `ring.data()` as it was just before this `alloc`. If the ring was already reallocated earlier in the clause, `index_address` belongs to the *older* buffer, but `contents_before` points at the newer one. The comment at 1485-1486 says "the index ring can grow between subdraws; the address is the one this subdraw's offset belongs to". The copy then reads `count * 2` bytes at `input.index_offset + byte_offset` in the wrong buffer: wrong geometry, or garbage indices.
2. **Wrong length.** After the copy, `subrange_address` points at the new span of `count * type_size` bytes, but the draw still passes `subrange_length = input.index_length - byte_offset`, the remaining length of the *original* buffer. Metal 4's `drawIndexedPrimitives(..., indexBuffer, indexBufferLength, ...)` uses that length as the bounds for index fetch. So:
   - the GPU may fetch past the copied span into unrelated ring bytes;
   - if the span sits near the end of the ring, past the end of the `MTLBuffer` itself, a GPU address fault.

**Where.** `rpcs3/Emu/RSX/MTL/MTLDrawEmit.cpp:1500-1564`:

```cpp
MTL::GPUAddress subrange_address = index_buffer_address + byte_offset;
const u32 subrange_length = input.index_length - byte_offset;           // 1523
if ((subrange_address & 3u) != 0)
{
    auto& ring = frame.constants.index_ring();
    const void* contents_before = ring.data();                           // 1536
    ...
    const void* source_base = (ring.data() == contents_before || !contents_before)
        ? contents_before
        : (ring.retired().empty() ? nullptr : ring.retired().back()->contents());
    std::memcpy(dst, source + input.index_offset + byte_offset, count * type_size);
    subrange_address = ring.address() + aligned_offset;
}
encoder->drawIndexedPrimitives(primitive, count, index_type, subrange_address,
    subrange_length, 1, 0, 0);                                           // 1560-1561
```

**Exact change.**

1. Carry the CPU pointer that matches `index_address` in the draw input. Where the index upload stage sets `input.index_offset` (search for `index_offset =` in `MTLDrawPrepare.cpp` and `MTLDrawStages.h`), also set `input.index_cpu = static_cast<const u8*>(ring.data()) + input.index_offset;` from the **same** `ring.data()` the offset was allocated in. Add `const u8* index_cpu = nullptr;` to the input struct.
2. In the copy branch, replace the `contents_before`/`retired()` logic with:

```cpp
if (!input.index_cpu)
{
    break;
}

std::memcpy(dst, input.index_cpu + byte_offset, static_cast<usz>(count) * type_size);
subrange_address = ring.address() + aligned_offset;
subrange_length = count * type_size;
```

   Make `subrange_length` non-const. In the non-copy branch it stays `input.index_length - byte_offset`.
3. The ring keeps retired buffers alive until it recycles (that's already the contract the old code relied on), so `index_cpu` stays valid for the whole clause.

**Simpler alternative that removes the copy path entirely.** At upload, pad each subrange's start to a 4-byte boundary by inserting one restart index (`0xFFFF`) before any odd-offset 16-bit subrange. Restart is enabled on exactly this path (that's why the widen path couldn't take it). Then every subrange starts aligned, and the encode loop never copies. The cost is 2 bytes per odd subrange.

**How to check it.**

- Unit test on the pure part: factor the copy-branch decision and length into `draw::aligned_subrange(byte_offset, count, type_size, index_length)` returning `{needs_copy, length}`. Assert that `length == count * type_size` when `needs_copy` is true.
- Device-free test: drive two subdraws where the first forces `ring.alloc` to grow, then assert the second subdraw's copy source equals its own upload, not the new buffer.

**Commit message.** `rsx/metal4: copy a misaligned index subrange from its own buffer and bound it by the copy`

---

### M-2. Two threads can regenerate the same program's MSL text at once (VERIFIED code, REASONED timing; medium)

**What is wrong.** `shader_program::msl` is a `mutable std::string`.

- `regenerate_msl_source()` writes it when it's empty and `spv` isn't (`MTLProgramPipeline.cpp:566-574`).
- It's called from the RSX thread's synchronous path (`ensure_library_sync`, line 634) and from compiler-pool workers (`pipeline_jobs::submit_library`, line 911).
- Both call it **before** `slot->begin()` (641, 918), which is the only thing that serializes compiles.

So two threads can both see `msl.empty()`, both run `spv_to_msl`, and both assign to the same `std::string`. That's a data race on a heap object, which is undefined behaviour and can corrupt the heap. A third thread can also read `msl.size()` (`begin_library_compile`, line 522) during the write.

The window is narrow: `msl` is only empty after `drop_msl_source()` freed it (B-14) *and* the library slot was reset (`reset_latch()`, after a failure or recovery). That's exactly the recovery path, which is the worst place for heap corruption.

`1016ed3b6` added `m_translation_mutex` to serialize `translate()`, but regeneration doesn't take it.

**Exact change.** Stop storing regenerated text. Compile from a local string produced under the translation mutex:

```cpp
// MTLProgramPipeline.h, replacing regenerate_msl_source():
// The MSL to compile: the retained text if it is still held, else text
// regenerated from the SPIR-V.  Returned by value so a compile never reads
// the member while another thread drops or rebuilds it.
std::string msl_for_compile() const;
```

```cpp
// MTLProgramPipeline.cpp
std::string shader_program::msl_for_compile() const
{
    std::lock_guard lock(m_translation_mutex);

    if (!msl.empty() || spv.empty())
    {
        return msl;
    }

    std::string text;
    u32 mask = 0;
    spv_to_msl(spv, is_vertex, text, &mask);
    return text;
}
```

- `drop_msl_source()` takes the same lock before `std::string().swap(msl)`.
- In `ensure_library_sync` and `submit_library`, replace `regenerate_msl_source(); if (msl.empty()) ...; slot->begin(msl.size()); compile_msl(compiler, msl, ...)` with `const std::string text = msl_for_compile(); if (text.empty()) ...; slot->begin(text.size()); compile_msl(compiler, text, ...)`.
- `compile_msl_async` must copy `text` into the `NS::String` before returning (check that it already does; if it captures by reference, capture by value).
- `color_output_mask` is written by `spv_to_msl` today. It was already filled by the first translation and doesn't change on regeneration, so the local `mask` is discarded on purpose.

Cost: one string copy per compile (tens of KB), against a compile of roughly 100 ms.

**How to check it.** Thread-sanitizer run of the existing pipeline tests with a test that calls `msl_for_compile()` from 8 threads after `drop_msl_source()` on a program whose slot was reset. Under TSan the old code reports a race; the new code doesn't.

**Commit message.** `rsx/metal4: build regenerated MSL as a local under the translation lock`

---

### M-3. The allocation cap refuses memoryless textures, which use no memory (VERIFIED, medium)

**What is wrong.** `resource_manager::new_transient_texture` (`MTLResourceManager.cpp:1129-1155`):

- sets `StorageModeMemoryless`;
- computes `bytes = heapTextureSizeAndAlign(descriptor).size`, meaningless for a memoryless texture, which can't live in a heap;
- refuses the texture if `can_allocate(bytes)` fails.

Memoryless textures live in tile memory and have no backing allocation, so refusing them frees nothing. The callers are `framebuffer::ensure_scratch_depth` (`MTLFramebuffer.cpp:233`) and `ensure_dummy_color` (`:285`). A refusal makes them log an error and leave the pass without its attachment. Framebufferless passes (occlusion queries) and depth-only passes with a sample mask then break exactly when memory is tight.

**Exact change.** Delete the `can_allocate` block at `MTLResourceManager.cpp:1141-1146`, and drop the `bytes` computation if nothing else uses it. If a log of transient size is wanted, use `descriptor->width() * height() * sampleCount() * bytes_per_pixel` at level 3 for diagnostics only.

**How to check it.** A unit test with a fake `can_allocate` that always refuses: `new_transient_texture` still returns a texture. That needs a device, so put it in the device-backed smoke suite (§10). Or factor the refusal decision into `should_cap(storage_mode)` and assert it's false for memoryless.

**Commit message.** `rsx/metal4: do not cap memoryless transients against the working set`

---

### M-4. Whether the guest import counts against the cap was flipped three times, and the Neo decides (VERIFIED code; needs one measurement)

**What is wrong.** The cap is `currentAllocatedSize() + bytes <= 0.95 * recommendedMaxWorkingSetSize()` (`MTLDevice.h:99-103`, `MTLDevice.cpp:1218-1229`). `currentAllocatedSize()` may include the 4 GiB no-copy import of the guest window. The import's accounting was:

- subtracted in `2a1201c4b`;
- measured and subtracted in `0aaa449be`;
- added back in `e35dcc980`.

HEAD counts it. The comment at 1225-1229 argues that the driver's limit counts it too.

On the Neo, `recommendedMaxWorkingSetSize` = 5.33 GiB, so the cap is 5.06 GiB. If the driver charges the full 4 GiB import, about 1.06 GiB is left for every heap, texture, ring and present resource. Demon's Souls at 2× scale won't fit, and the cap starts refusing heaps: missing textures, or black surfaces.

**The deciding number already gets logged** (`MTLDevice.cpp:1142`): `Metal 4: guest window accounting: allocated %llu before, %llu after a %llu byte import (%llu counted)`.

**Exact change.**

1. Boot once on the Neo and read that line (M5 Pro numbers don't transfer; the A18 Pro driver may differ).
2. If `counted` is about 0, keep HEAD.
3. If `counted` is about 4 GiB, HEAD is still right to count it (the driver will enforce it), but the backend can't live inside 1 GiB. Do MS-4 (import only the ranges RSX can reach) before any Neo beta.
4. Either way, write the measured number into the comment at 1225 and into `docs/research/metal4/experiments/`, so the next change has data instead of an argument.

---

### M-5. One GPU hang erases every surface, including content no other copy holds (VERIFIED, medium)

**What is wrong.** On a single hang, `2fbed95fb` calls `cache.invalidate_range(0..0xFFFFFFFF)` and `attachments.reset()` (`MTLGSRender.cpp:1055` in the frame-begin path, and `:898` in `recover_gpu_queue`). The intent is correct: a surface half-written by the dropped commit must reload from guest memory. But the range is the whole address space, so it also erases surfaces written by **earlier, completed** commits that were never written back to guest memory. RPCS3 keeps render targets on the GPU until something reads them back. Examples:

- a shadow map or reflection rendered last frame and sampled this frame;
- a render-to-texture menu background.

Those surfaces reload from stale guest memory, giving a visible glitch every time the watchdog fires once. A hang should cost one frame, not every cached surface.

**Exact change.** Track what each commit wrote, and invalidate only that.

1. In `command_recorder`, keep a small ring of `{u64 completion_value; std::vector<utils::address_range32> writes;}`, one per commit, capped at the slot count plus one.
2. When a render pass opens (`framebuffer::open_pass`, `MTLFramebuffer.cpp:302`), append the colour and depth surfaces' guest ranges to the open commit's entry. Do the same for blit and compute writes into surfaces (the surface writers B-8 enumerated: `MTLSurface.cpp:341, 613, 805, 849, 891, 1187, 1230`).
3. The hang feedback record already carries the failing commit's `completion` value (it's stamped on every record). In the hang branch, invalidate the union of ranges for all commits whose value is greater than or equal to the hung value (the dropped commit, and later ones that may have read its output). Replace the full-range call at both sites with a loop over those ranges.
4. Keep `attachments.reset()`: it only drops the bound-attachment cache, not contents.

**How to check it.** Unit-test the pure part, `ranges_to_invalidate(entries, hung_value)`: given three commits with distinct ranges and a hang at the second, it returns the second and third commits' ranges only.

**Commit message.** `rsx/metal4: after a hang, erase only the surfaces the dropped commits wrote`

---

### M-6. The hashing hot paths look up the configured renderer on every call (VERIFIED, low-medium)

**What is wrong.** D-10 gated the new hashing to Metal with `resolve_render_backend_type(g_cfg.video.renderer) == video_renderer::metal`, which runs on every call:

- `rpcs3/Emu/RSX/rsx_cache.h:561` (`vertex_range_fingerprint`), once per vertex range per draw;
- `rpcs3/Emu/RSX/Common/texture_cache.cpp:218`, once per hashed section.

`resolve_render_backend_type` is an out-of-line switch in `RSXRendererFactory.cpp:29`, and `g_cfg.video.renderer` is an atomic config read. Each call is cheap, but it sits in two of the hottest RSX loops. It also isn't the shape upstream accepts: shared code shouldn't ask "am I Metal?".

**Exact change.** Use backend capability flags, following the existing precedent `supports_native_logic_op = true` (`RSXRenderBackend.h:114-117`):

1. In `rsx::backend_configuration` (`rpcs3/Emu/RSX/Core/RSXRenderBackend.h:96`):

```cpp
// Hash the whole vertex range for the weak vertex cache instead of the
// first word.  Off until measured on a backend.
bool supports_full_range_vertex_fingerprint = false;
// Hash texture sections with four independent FNV lanes.
bool supports_multilane_section_hash = false;
```

2. In `mtl::device::fill_backend_config` (`MTLDevice.cpp:1232`), set both true.
3. In `weak_vertex_cache`, add a `bool m_full_range = false;` member, set once when the renderer creates the cache (from `backend_config`). Pass it into `vertex_range_fingerprint(data, length, m_full_range)`.
4. In the texture cache, read the flag once at construction into a member, and branch on the member in the hash loop.

**How to check it.** Grep: no `resolve_render_backend_type` remains in `rsx_cache.h` or `texture_cache.cpp`. The existing hash tests still pass.

**Commit message.** `rsx: select the range hashes by backend capability, not by renderer lookup`

---

### M-7. The RSX thread re-points the present recorder while the present thread may be using it (VERIFIED code, REASONED timing; medium-low)

**What is wrong.** When the present queue fell back to the RSX queue and the RSX queue is rebuilt, `recover_gpu_queue()` (on the RSX thread) calls `m_present_resources->recorder.adopt_queue(queue)` and `frame.present.adopt_queue(queue)` (`MTLGSRender.cpp:883-891`). The present recorder normally runs on the present thread (`MTLGSRender.cpp:584`, `named_thread<present_thread_context>`). `adopt_queue` swaps `m_queue`, increments `m_queue_epoch` (a plain `u32`, `MTLCommandRecorder.h:1105`, incremented at `.cpp:3257`), and clears encoders, while the present thread may be mid-commit:

- `m_queue_epoch` is read at commit (`:4957`) and drained at `:5219`;
- `m_queue` and the encoders are used throughout.

This needs both a fallback present queue and an "ignored" hang, so it's rare. When it happens, it races on non-atomic recorder state.

**Exact change.**

1. Don't call into the present recorder from the RSX thread. Add `std::atomic<MTL4::CommandQueue*> m_pending_present_queue{nullptr};` to the present resources. `recover_gpu_queue` stores the new queue there (release).
2. At the top of each present iteration, the present thread does `if (auto* q = m_pending_present_queue.exchange(nullptr, std::memory_order_acq_rel)) { recorder.adopt_queue(q); presenter.adopt_queue(q); residency.replace(...); }`.
3. Make `m_queue_epoch` a `std::atomic<u32>` anyway (relaxed loads, release increment). It's a cheap safety net.

**Commit message.** `rsx/metal4: hand a rebuilt queue to the present thread instead of adopting it from RSX`

---

### M-8. PPU code generation changed without bumping the object-cache version (VERIFIED, medium)

**What is wrong.** The PPU object name embeds a hand-maintained version: `"v11" RPCS3_CACHE_FLAVOUR "-kusa-..."` (`PPUThread.cpp`, about line 5902). It was last set in `bf0222294`. Three later commits changed emitted PPU code without bumping it:

- `8ec415eca` (IBTC);
- `15fd90133` (STVLX/STVRX);
- `ef3a80c0b` (IBTC insert point).

Users with a cache from before `8ec415eca` still run the old code. Mixed caches can hold some objects from each version. The comment right above the line says exactly this must be bumped "whenever PPUTranslator's emitted code changes".

`MTL_GENERATOR_VERSION` (`MTLDevice.h:87`) has the same failure mode. REVIEW-VIII's B-4 was the same mistake on the Metal side.

**Exact change.**

1. Now: bump to `v12` in the H-3/H-4 commit.
2. Structural: derive both versions automatically. In CMake:

```cmake
file(SHA256 ${CMAKE_CURRENT_SOURCE_DIR}/Emu/Cell/PPUTranslator.cpp PPU_TRANSLATOR_SHA)
string(SUBSTRING ${PPU_TRANSLATOR_SHA} 0 12 PPU_TRANSLATOR_FP)
target_compile_definitions(rpcs3_emu PRIVATE PPU_TRANSLATOR_FP="${PPU_TRANSLATOR_FP}")
```

   Use `PPU_TRANSLATOR_FP` in the object name next to `v12`. CMake re-runs the hash when the file changes, because `file(SHA256)` registers no dependency. Add `set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS .../PPUTranslator.cpp)`.

   For Metal, hash the generator sources: `MTLShaderInterpreter.cpp`, the MSL emitters and `Program/GLSLInterpreter/*.glsl`. Then add T-B4 from REVIEW-VIII (a hash of the generator output for fixed programs).

   The scrubbed release has different file contents (excised blocks), so it gets a different fingerprint and its own cache. That's harmless.

**Commit message.** `cpu: bump the PPU object version for the STVLX/STVRX and IBTC changes`

---

### M-9. The interpreter tile grid is gated on "interpreter" and "single draw", not on cost (VERIFIED, low-medium)

**What is wrong.** `256cc422f` splits an interpreter draw into up to 4×4 scissor tiles, so each submission stays under the A18 Pro's roughly 100 ms per-draw fragment watchdog (X-7: one 400-draw command buffer totalling 276 ms survived, while a single 100 ms draw was killed). The mechanism is sound: the tiles are disjoint, so blending, stencil and visibility counting give the same result. But:

1. `plan_tiles` returns no tiling unless `single_draw`. Instanced draws and per-subrange draws (`MTLDrawStages.h`, `plan_tiles`) aren't tiled, although each subrange draw can cover the full screen.
2. The tile budget (`1 << 19` fragments) has no connection to cost. A 4-instruction interpreter program at 4K is cheap but still gets split 16 times. A 500-instruction loop program at native resolution, which might really trip the watchdog, isn't split at all (the area is under 512K).
3. It does nothing for the vertex stage, which needs H-1.

**Exact change.**

1. Short term: drop the `single_draw` condition. `emit_draw` is already generic over all three modes, and the loop in `MTLDrawEmit.cpp` wraps it.
2. Feed cost in: `tile_input.cost_per_fragment`, estimated from the fragment program's instruction count with loops multiplied by their maximum trip count (the interpreter key already knows `WITH_FLOW_CTRL`). Tile when `area * cost > budget`. Calibrate `budget` from X-7: about 100 ms divided by a measured per-fragment, per-instruction cost on the A18 Pro.
3. Long term: MS-3 computes the exact bound per program.

---

## 4. Low-priority defects and cleanups (L-1 to L-13)

### L-1. The debug "one drainer" check fires on cross-thread teardown (VERIFIED, low)

**What is wrong.** `drain_feedback()` latches the first caller's thread ID into `m_feedback_owner` and `ensure`s every later caller matches. During normal play the present recorder is only ever drained from the present thread, so its owner is the present thread. On stop, the teardown thread drains it (through `shutdown()` → `await_value` → the backend's `poll` → `drain_feedback`), the IDs differ, and the `ensure` aborts the debug build on every stop.

**Where.**
- `MTLCommandRecorder.cpp:5113-5122` (`drain_feedback`, the `#ifndef NDEBUG` owner latch).
- `MTLCommandRecorder.h:1102` (`std::thread::id m_feedback_owner{};`).
- `MTLGSRender.cpp:660` calls `present_drain()`, which joins the present thread (`MTLPresentFrame.cpp:1969`, `m_present_thread.reset()`), **before** the present recorder's `shutdown()` at `MTLGSRender.cpp:719` and `:741`.

**Why it happens.** The check assumes one recorder is drained by exactly one thread for its whole life. That holds except for the teardown handoff, which is legal precisely because the previous owner (the present thread) has already been joined.

**Exact change.** Re-seat the owner at the start of `shutdown()`, which runs only after the owning thread is joined:

```cpp
bool command_recorder::shutdown(u32 timeout_seconds)
{
#ifndef NDEBUG
    // The present recorder is drained by the present thread while it runs;
    // teardown drains it from the thread that calls shutdown().  That handoff
    // is legal only because the present thread was joined first
    // (present_drain() -> m_present_thread.reset() precedes this call).
    m_feedback_owner = std::this_thread::get_id();
#endif
    ...
```

The frame recorder is unaffected: it is drained by the RSX thread, which is also the thread that runs `on_exit` and calls its `shutdown()`.

**How to check it.** A debug unit test: drain a recorder once from thread A, join A, then call `shutdown()` from thread B. Today it aborts; after the change it passes. If a device-backed test isn't available, factor the owner reseat into `reset_feedback_owner_for_teardown()` and assert it clears the latch.

**Commit message.** `rsx/metal4: reseat the feedback-drain owner at teardown after the present thread joins`

---

### L-2. The overflow fault fields aren't read as one record (VERIFIED, low)

**What is wrong.** When the feedback ring overflows, the handler stores the worst dropped fault across five separate atomics: `m_worst_index`, `m_worst_epoch`, `m_worst_completion`, `m_worst_code` (relaxed) then `m_worst_error` (release), then sets `m_feedback_overflow`. `drain_feedback` exchanges `m_feedback_overflow` and `m_worst_error`, then loads the other four. A second overflow landing between the exchange and those loads replaces some fields, so the reconstructed `dropped` record can mix the index/epoch of one fault with the code of another, and be attributed to the wrong commit.

**Where.**
- Write side: `MTLCommandRecorder.cpp:5062-5075`.
- Read side: `MTLCommandRecorder.cpp:5139-5159`.
- Fields: `MTLCommandRecorder.h:1112-1117`.

**Why it happens.** The five fields are published as a release store on `m_worst_error`, but consumed as five independent loads. The release/acquire pair orders visibility, not atomicity of the group.

**Exact change.** The overflow path is cold (it only runs when a commit's feedback is dropped), so a lock is cheap. Replace the five atomics with one guarded struct:

```cpp
// MTLCommandRecorder.h
struct overflow_record
{
    bool present = false;
    u32 fault = 0;      // gpu_fault
    u32 index = 0;
    u32 epoch = 0;
    u64 completion = 0;
    s64 code = 0;
};
std::mutex m_overflow_lock;
overflow_record m_overflow;   // guarded by m_overflow_lock
```

Handler (keeps the most severe, atomically):

```cpp
std::lock_guard lock(m_overflow_lock);
if (!m_overflow.present ||
    gpu_fault_severity(fault) > gpu_fault_severity(static_cast<gpu_fault>(m_overflow.fault)))
{
    m_overflow = { true, static_cast<u32>(fault), index, epoch, completion, error->code() };
}
```

Drain:

```cpp
overflow_record dropped_src;
{
    std::lock_guard lock(m_overflow_lock);
    dropped_src = m_overflow;
    m_overflow = {};
}
if (dropped_src.present && dropped_src.fault != static_cast<u32>(gpu_fault::none))
{
    feedback_record dropped{};
    dropped.index = dropped_src.index;
    dropped.epoch = dropped_src.epoch;
    dropped.fault = dropped_src.fault;
    dropped.value = dropped_src.completion;
    dropped.code = dropped_src.code;
    ... // as today
    process_feedback(dropped);
}
```

The handler runs on the driver's feedback thread and the drain on the RSX thread, so the lock is uncontended except in the rare overflow.

**How to check it.** Unit test the helper: drive two overflow records with different `{index, epoch, code}` and the second more severe; assert the drained record equals the second record exactly, never a mix.

**Commit message.** `rsx/metal4: carry the dropped-fault fields as one locked record`

---

### L-3. Spill refusals log an error per refused upload (VERIFIED, low)

**What is wrong.** When a slot is past its 128 MB spill budget, every refused upload logs at error level. A frame that blows the budget refuses many uploads and floods the log, which costs RSX-thread time on the frame that is already in trouble and drowns the one line that matters.

**Where.** `MTLCommandRecorder.cpp:4337-4342` (the `rsx_log.error("Metal 4: upload spill refused ...")` inside `spill_alloc`). Slot recycle resets at `:2581` and `:3581`.

**Exact change.**

1. Add a counter to `frame_slot` next to `spill_total` (`MTLCommandRecorder.h:138`): `u32 spill_refusals = 0;`.
2. In the refusal branch, log only the first of a cycle at error, bump the counter otherwise:

```cpp
if (slot.spill_refusals++ == 0)
{
    rsx_log.error("Metal 4: upload spill refused: %llu bytes needs a %llu byte chunk past the %llu byte per-slot spill budget (further refusals this frame are counted, not logged)",
        static_cast<unsigned long long>(needed), static_cast<unsigned long long>(capacity),
        static_cast<unsigned long long>(max_spill_per_slot));
}
return spilled;
```

3. At both recycle sites (`:2581`, `:3581`), when resetting `spill_total`, emit the tally and clear it:

```cpp
if (slot.spill_refusals > 1)
{
    rsx_log.warning("Metal 4: slot refused %u uploads past the spill budget last cycle", slot.spill_refusals);
}
slot.spill_refusals = 0;
slot.spill_total = 0;
```

**How to check it.** Drive N > 1 refusals in one slot cycle; assert exactly one error line and, on recycle, one warning carrying the count.

**Commit message.** `rsx/metal4: log the first spill refusal per slot, then a count`

---

### L-4. The shutdown drain message reports the wrong timeout (VERIFIED, low)

**What is wrong.** The leak log after a failed shutdown drain prints `recorder_feedback_timeout`, but the drain waited for `std::max<u32>(timeout_seconds, 1)` seconds (the value `shutdown()` passed). The reported duration can be wrong, which misleads anyone reading a leak report.

**Where.** `MTLCommandRecorder.cpp:2877-2878` (the message), against the `await_value(target, "shutdown", std::max<u32>(timeout_seconds, 1), 1, ...)` call at `:2866` (the `wait_purpose` argument lands with H-2).

**Exact change.** Hold the effective timeout in a local and print it:

```cpp
const u32 drain_seconds = std::max<u32>(timeout_seconds, 1);
const bool idle = await_value(target, "shutdown", drain_seconds, 1, wait_purpose::teardown);
if (!idle)
{
    ...
    rsx_log.error("Metal 4: the frame ring did not drain in %u s, %u slot(s) still in flight; their objects are leaked rather than released",
        drain_seconds, in_flight);
}
```

**How to check it.** Read the log line after a forced non-drain in a device-backed test; the seconds value equals the budget passed. Land it in the H-2 commit.

**Commit message.** folded into H-2 (`rsx/metal4: let the shutdown drain finish while the emulator is stopping`).

---

### L-5. A "comments only" commit also deleted code and a test (VERIFIED, process)

**What is wrong.** `2b407e703` ("state every comment's constraint ...") also deleted `clip_surface_write_range`, its four `MTLSurfaceWriteback` tests and a `CMakeLists.txt` line. The body mentions it; the subject does not. Anyone scanning subjects, and the scrubber's own shared-code report, miss a functional deletion hidden in a comment pass.

**Where.** `2b407e703` across `.metal4-release-scrub.py`, `rpcs3/CMakeLists.txt`, and the deleted test file.

**Why it happens.** Nothing enforces one-change-per-commit, and the scrubber doesn't flag a comment-category commit that touches non-comment lines.

**Exact change (make the rule enforceable, not just advisory).**

1. Policy: a commit whose subject is comment/hygiene scoped carries no code deletion; code removal gets its own subject.
2. Enforce it in the scrubber. Add a check that, for a commit touching only files in the comment-scrub set, the diff has no net non-comment, non-blank deletions. In `.metal4-release-scrub.py`, where the comment lint runs, compare `mask_noncode(original)` against `mask_noncode(transformed)` for each file and fail if a masked (code) line vanished. Wire it into the `verify` subcommand so CI (P-1) catches it.

**How to check it.** A scrubber self-test: feed a file whose only change is a deleted function body under a comment-only commit label; the check fails. A pure comment rewrite passes.

**Commit message.** `metal4: fail the scrub when a comment-scoped change deletes code`

---

### L-6. The CI compile gate checks only Metal translation units (VERIFIED, process)

**What is wrong.** The scrubber's compile gate skips every entry whose path lacks `rpcs3/Emu/RSX/MTL/`. The scrubber also edits shared files (the `EXCISE` blocks in `PPUTranslator.cpp`, `PPUThread.cpp`, `rsx_cache.h`, `texture_cache.cpp` and others). A scrubbed shared file that no longer compiles passes the gate, so the release tree can be broken outside the Metal directory.

**Where.** `.metal4-release-scrub.py:2413-2458` (`compile_gate`, the `marker = "rpcs3/Emu/RSX/MTL/"` filter at `:2431-2433`). The modified-file set is already computed by `shared_code_report()` (`:1714-1730`), and `cmd_verify` (`:1884`) has both the transformed tree and the compile-commands.

**Exact change.**

1. Give `compile_gate` the scrubber's modified set: `compile_gate(root, compile_commands, extra_units)`.
2. In `cmd_verify`, build `extra_units` from the shared files the scrubber touched: every modified `*.cpp`/`*.mm`, plus, for each modified header, the translation units that include it. For headers, approximate by adding all `rpcs3/Emu/RSX/**/*.cpp` and `rpcs3/Emu/Cell/**/*.cpp` (a superset is fine for a syntax-only pass).
3. In `compile_gate`, union the current Metal-filtered list with `extra_units`, de-duplicated by resolved path.

Syntax-only (`-fsyntax-only`) over roughly 300 units runs in a minute or two on the macOS CI runner.

**How to check it.** Introduce a deliberate syntax error inside an `EXCISE` block of a shared file, scrub, and run `verify --compile-commands ...`; the gate must fail. Remove it; the gate passes.

**Commit message.** `metal4: extend the release compile gate to scrubbed shared files`

---

### L-7. Code-chunk reuse has no quiescence; keep it unwired until it does (VERIFIED code)

**What is wrong.** `jit_code_space` hands out a released 64 KB chunk once the chunk's release epoch is older than the caller's. The epoch tracks *cached links* (IBTC and link cells), not a PPU thread **currently executing** inside the old code. If wired into the recompiler, a chunk could be overwritten under a running thread, corrupting live code. Nothing calls `jit_code_space::acquire` in production today (only its test), so there is no live bug — but the primitive invites one.

**Where.** `Utilities/jit_code_space.cpp` (`acquire`/`release`), `rpcs3/tests/test_cpu_native_code_space.cpp`.

**Exact change (two options; pick before any wiring).**

- **Keep it out of the default build.** Guard the source and its CMake entry behind the CPU-native master switch (MS-5), so it ships only on that branch, with a header comment stating the missing invariant: "reuse is unsafe until a quiescent-state scheme proves no thread executes the old chunk."
- **Or add quiescent-state reclamation (QSBR) before wiring.** Each PPU thread publishes a local epoch at a safe point it already crosses (`cpu_thread::check_state`, which runs between guest blocks). A chunk released at global epoch E is reusable only once every running PPU thread has published an epoch > E. Store per-thread epochs in the existing thread registry; `acquire` scans them. The free list then yields a chunk only when `chunk.release_epoch < min(all thread epochs)`.

**How to check it.** For QSBR: a unit test with two fake threads where one stays "inside" a chunk (its epoch frozen); `acquire` must not return that chunk until the thread's epoch advances.

**Commit message.** `jit: gate code-chunk reuse behind the native tier until it has quiescence`

---

### L-8. Region formation is unused shared code (VERIFIED)

**What is wrong.** `1e6f90c75` builds `Utilities/ppu_region_scan.cpp` (220 lines) into every target, but "the translator does not consume regions yet". Dead code in the shared build is maintenance cost and widens the upstream-divergence surface the scrubber must reconcile.

**Where.** `Utilities/ppu_region_scan.{cpp,h}`, `rpcs3/CMakeLists.txt`, `rpcs3/Emu/CMakeLists.txt`. The fault-site pieces `Utilities/a64_mem_decode.h` and `Utilities/a64_site_stub.h` are in the same state if the patcher stays unwired.

**Exact change.** Move `ppu_region_scan.*` (and the a64 fault-site headers, if unwired) to the CPU-native branch (MS-5), behind the master switch. Keep their tests with them. If any must stay on `metal4-dev` for build reasons, compile them only when the native tier is enabled, so the default binary doesn't carry unreachable code.

**How to check it.** The default `metal4-dev` build links without `ppu_region_scan.o`; `nm` on the binary shows no `ppu_region_scan` symbols. The CPU-native branch still builds and its region tests pass.

**Commit message.** `cpu: move unused region formation to the native tier branch`

---

### L-9. The sub-page guard setting is marked dynamic but isn't (VERIFIED)

**What is wrong.** `ppu_subpage_guard` is declared with the `dynamic` flag true, implying it can change live. The translator reads it once at construction, and it is baked into the PPU object identity (it contributes to the cache name), so changing it mid-game does nothing until a recompile. A dynamic-marked setting that silently no-ops misleads the UI and the user.

**Where.**
- `rpcs3/Emu/system_config.h:79`: `cfg::_bool ppu_subpage_guard{ this, "PPU Sub-Page Guard", false, true };` (the 4th argument is `dynamic`, per `Utilities/Config.h:188`).
- `rpcs3/Emu/Cell/PPUTranslator.cpp:44`: `m_subpage_guard = g_cfg.core.ppu_subpage_guard.get();`
- `rpcs3/Emu/Cell/PPUThread.cpp:5894`: part of the object settings.

**Exact change.** Drop the dynamic flag:

```cpp
cfg::_bool ppu_subpage_guard{ this, "PPU Sub-Page Guard", false };
```

**How to check it.** It is a static recompile-time setting like `ppu_decoder`; the UI no longer offers a live toggle. No functional test needed beyond confirming the build and that the object name still varies with the flag.

**Commit message.** `cpu: mark the sub-page guard as a static (recompile) setting`

---

### L-10. The IBTC uses 64 round-robin cells that alias across sites (VERIFIED)

**What is wrong.** If H-4 is resolved by *keeping* the IBTC behind a flag rather than removing it, the 64-cell round-robin array still aliases: a module with hundreds of indirect sites (every virtual call, every `bctr` through a table) assigns many sites to one cell, which then thrash and miss. This is called out inside H-4; it is listed here so it isn't lost if the keep-it path is chosen.

**Where.** `rpcs3/Emu/Cell/PPUTranslator.h:90` (`static constexpr u32 ibtc_sites = 64;`), `PPUTranslator.cpp:689` (`site = m_ibtc_site++ % ibtc_sites`).

**Exact change (only relevant on the keep-it path).** Size the cell array to the module's indirect-site count. Count indirect branches in a pre-pass over the module and allocate `__ibtc` to the next power of two at least that large (cap it, e.g. 4096, to bound memory). Replace the modulo with a mask. This removes aliasing between unrelated sites. If H-4 removes the IBTC, this item is void.

**How to check it.** With the flag on, a synthetic module with 200 indirect sites shows no two distinct targets sharing a cell (instrument `ibtc_fills` per cell in a debug build; no cell is filled by two different `target` values in steady state).

**Commit message.** `cpu: size the indirect-branch cache per module to stop site aliasing`

---

### L-11. The interpreter tile plan bakes in the A18's per-draw watchdog (VERIFIED, portability)

**What is wrong.** `plan_tiles` splits an interpreted single-draw into a grid sized to keep each tile under "the driver's per-draw execution bound" — the ~100 ms fragment watchdog measured on the A18 Pro. The budget (`tile_pixels = 1u << 19`, ~512K fragments) and the 4×4 cap are constants chosen against that one GPU's throughput and watchdog, not derived from the device. On a faster M-series GPU the split is merely conservative (a few redundant draws); but the constant encodes a single machine's behaviour into a path every machine runs, and it is the only such spot in the backend. This is the portability face of M-9 (which wants the same path driven by real cost, not a pixel count).

**Where.** `rpcs3/Emu/RSX/MTL/MTLDrawStages.h:118-152` (`plan_tiles`): `constexpr u64 tile_pixels = 1u << 19;` at `:132`, the `side < 4` cap at `:145`.

**Why it happens.** The watchdog is undocumented, so the budget was tuned empirically on the dev target rather than computed from the program or probed from the device.

**Exact change (interim; the real fix is MS-3 feeding `max_steps`).** Make the budget a function of the interpreter's worst-case per-fragment cost and a device-scaled fragment-rate estimate, not a fixed pixel count:

1. Carry the program's step bound into `tile_input` (today's fixed `MTL_INTERPRETER_MAX_STEPS`, later MS-3's computed `max_steps`): `u32 max_steps = 4096;`.
2. Replace the fixed `tile_pixels` with `budget_fragments = target_cost / max_steps`, where `target_cost` is a steps-per-tile ceiling. Derive the ceiling from a conservative fragment-throughput estimate scaled by GPU core count (probe `[MTLDevice location]`-independent proxies: there is no public core-count API, so scale off `recommendedMaxWorkingSetSize` tier or a one-time micro-timing at init, and clamp to a safe floor equal to today's value so no machine regresses).
3. Keep the 4×4 cap but make it `max(4, ceil(sqrt(cells)))`-free only above a probed-fast tier; the floor stays 4 so the A18 path is unchanged.

The minimal, safe first step is item 1 plus making `tile_pixels` scale inversely with `max_steps`, so a cheap program tiles less and an expensive one tiles more, independent of the machine.

**How to check it.** With a fixed `max_steps`, output matches today on the A18 (the floor preserves the current grid). A synthetic cheap program (low `max_steps`) produces fewer tiles; an expensive one produces more; neither depends on hardcoded pixels. Confirm no tile exceeds the step ceiling in a debug count.

**Commit message.** `rsx/metal4: size interpreter tiling by program cost, not a fixed A18 pixel budget`

---

### L-12. The fixed pool and ring sizes don't scale up on large machines (VERIFIED, portability)

**What is wrong.** The heap-block and ring sizes are absolute constants tuned to the 8 GB target: they are correct on 8–16 GB machines but leave a 64–192 GB M-Max under-provisioned (more block churn and spill than necessary), because none of them scale with the device's working-set budget. This is not a correctness bug — the budget cap (B-13) and `recommendedMaxWorkingSetSize` still bound everything — only a "doesn't feel first-class on a big machine" gap.

**Where.**
- `rpcs3/Emu/RSX/MTL/MTLResourceManager.h:21-22`: `shared_block_size = 32 MB`, `private_block_size = 128 MB`.
- `MTLCommandRecorder.cpp:4308-4313`: upload ring `max_capacity = 64 MB`, `spill_chunk = 16 MB`, `max_spill_per_slot = 128 MB` (the ring presize already has an `MTL_UPLOAD_RING_PRESIZE_MB` env override at `:48`).
- `MTLConstants.h:529-537`: stream/volatile/index/instruction/overlay capacities.
- `MTLTextureCache.h:442, 1290`: readback pool 32 MB, cached-image pool 64 MB.

**Why it happens.** The sizes were picked for the Neo and never parameterised; the budget machinery arrived later and only governs the cap, not the block granularity.

**Exact change.** Introduce one memory tier at device init from `recommendedMaxWorkingSetSize()` (this is the natural home once MS-4's ledger exists), e.g. `small` (≤ 12 GB), `medium` (≤ 48 GB), `large` (> 48 GB). Scale the block and ring constants by tier (for example private block 128/256/512 MB; spill budget 128/256/512 MB per slot; readback pool 32/64/128 MB), with the `small` tier equal to today's values so the Neo and M1 are unchanged. Keep every value an absolute cap under the B-13 working-set cap so a large tier can't over-commit.

**How to check it.** On an 8–12 GB machine the constants equal today's (no behaviour change). On a 64 GB machine the private block and spill budget are larger; a memory-heavy title shows fewer block allocations and fewer spill refusals (the L-3 counter) with peak charged memory still under the B-13 cap.

**Commit message.** `rsx/metal4: scale heap-block and ring sizes by the device memory tier`

---

### L-13. The page index's per-page coverage map is built but never read (VERIFIED)

**What is wrong.** `jit_page` records which compiled modules cover each guest page, but nothing in production consumes that coverage: `note_compiled` fills `index.pages` and `forget_module` prunes it, while the only reader, `modules_over`, is called only from `test_cpu_native_page_index.cpp`. Worse, `note_invalidated(addr, size)` ignores its range entirely and just bumps the global epoch, so invalidation is never actually narrowed per page — the map provides no behaviour. It is maintained overhead (a locked `unordered_map` updated on every compile and every module release) with no effect, the same category as L-8.

**Where.**
- `Utilities/jit_page_index.cpp:53-66` (`note_compiled` writes the map), `:86-99` (`modules_over`, unused), `:69-78` (`note_invalidated` ignores `addr/size`), `:101-118` (`forget_module` prunes).
- Callers: `rpcs3/Emu/Cell/PPUThread.cpp:5302` (`note_compiled`), `:1223` (`note_invalidated`), `:3998` (`forget_module`), `:4005` (`note_invalidated_all`). No `modules_over` caller outside tests.

**Why it happens.** The index was landed ahead of the recompiler change that would consume it (narrow, per-page invalidation that replaces "drop the whole module"), which hasn't landed. Only the epoch half (used by the IBTC, H-4) is live.

**Exact change (pick one).**
- **Keep only the epoch.** If the near-term plan is still whole-module invalidation, drop the `pages` map, `note_compiled`, `modules_over` and `forget_module`'s map-pruning, and keep just `g_epoch` with `note_invalidated*`/`epoch()`. That removes a lock from the compile and release paths. The IBTC (H-4) only needs the epoch.
- **Or consume it.** If per-page invalidation is the real goal, wire `note_invalidated(addr, size)` to look up `modules_over(addr >> 12)` and invalidate only those modules, and have the recompiler call it. Until then it's dead weight.

Either way, move the file to the CPU-native branch (MS-5) with L-7/L-8 if the recompiler that would use it lives there.

**How to check it.** For the trim option: the default build still links the IBTC-epoch path, `modules_over` is gone, and the page-index tests that assert coverage are removed or moved with the map. For the consume option: a per-range `note_invalidated` leaves modules that don't cover the range valid (a test registers two modules on different pages, invalidates one page, and asserts the other module's links still pass the epoch check — which requires a per-module epoch, a larger change).

**Commit message.** `jit: drop the unused per-page coverage map, keep the invalidation epoch` (trim option)

---

## 5. Previously unreviewed commits — now reviewed

These were read only by commit message in REVIEW-VIII. They have now been read at code level. Verdicts below; the one new defect found is L-13.

### 5.1 `0aaa449be` — abandoned flushes, window accounting, wait timeouts, per-stage carry

Four changes; the two unread parts hold up.

- **Abandoned-flush state machine (`MTLFlushQueue.h`): sound.** `request_status` is `{pending=0, serviced=1, abandoned=2}`, a 4-byte atomic so the wait engine can block on it. `producer_wait` spins 4096 times, then blocks on the shared `wait_for_value` in 2 s slices, escalating at 10/30/60 s (`MTLFlushQueue.h:80-145`). It returns `processed == serviced`, so an abandoned request correctly returns `false` and the faulting thread takes its fault path rather than retrying into a still-protected page. Loss and `Emu.IsStopped()` both end the wait. No bug. (This is the exact "one wait, by purpose" pattern MS-1 would absorb; the escalation ladder is the same one H-2 should adopt.)
- **`wait_timeout` classification: sound.** The classification isn't in `MTLSync.cpp` (which only *consumes* `take_unsynchronised_commits()` at `:238`); it lives in `MTLCommandRecorder.cpp:5254-5275` and keys off the *wait record* (did the awaited event reach its value) rather than a time threshold. That makes it robust across GPUs — the "5.001 s on A18" in the comment is explanatory, not a constant (see Appendix B.2). No bug.

### 5.2 `17b44b93e` — hold present snapshots until composition settles

**Sound.** `snapshot_present_source` (`MTLPresentFrame.cpp:697-722`) takes `resources.hold_external()` *before* any snapshot release is deferred and before the flip's submit-collect runs, latching the present source into a private texture; the caller settles the hold after composition. This is a reference count around the snapshot's read lifetime, which is the correct shape — and another instance MS-1's timeline service would unify. No bug found in the ~50 changed lines.

### 5.3 `1016ed3b6` — translate a shader program on the compiler pool

**Sound, and the draw-path fallback is wired.** The `library_state` enum is `{..., ready, failed}` and `m_translation_state` is `{0 pending, 1 in progress, 2 done, 3 failed}` with acquire/release publication (`MTLProgramPipeline.h:42-47, 201`); `translation_ready()` tests `== 2`. The draw path falls back to the interpreter while a compile is in flight: `MTLDrawPrepare.cpp:1883-2060` sets `use_interpreter = true` when the compiled program isn't ready or `permanently_failed(...)` is true, and selects `interpreted->state` vs `program->state` accordingly (`:2579, :2647`). So a program compiles asynchronously and the frame renders through the ubershader meanwhile — the intended design. The only concurrency concern is the MSL-regeneration race already tracked as **M-2**; nothing new here.

### 5.4 `16041cb5e` — index compiled code by guest page with an invalidation epoch

**Half-wired; one new defect (L-13), and it confirms H-4.** The epoch side is correct: `g_epoch` starts at 1, and both `note_invalidated` and `note_invalidated_all` use pre-increment `return ++g_epoch` (the post-increment bug the commit mentions is fixed). Crucially, the IBTC validates against *this* epoch: `get_ibtc_epoch()` returns `jit_page::epoch()` (`PPUThread.cpp:27-30`), exposed to codegen as `__ibtc_epoch` (`:5237`). The epoch is bumped at `note_invalidated` (`:1223`, guest code change) and `note_invalidated_all` (`:4005`, module release).

Two findings:

- **It confirms H-4, not refutes it.** The epoch bumps only on code-byte changes and module releases. An exec-table *re-point* that doesn't change code bytes (the `ppu_register_function_at` writers H-4 lists) does not call `note_invalidated`, so `jit_page::epoch()` is unchanged and an IBTC cell keeps its stale target. H-4 stands as written.
- **The per-page coverage map is never read in production → L-13.** `note_compiled` populates `index.pages` and `forget_module` prunes it, but `modules_over` (the only reader) is called nowhere outside `test_cpu_native_page_index.cpp`. And `note_invalidated` ignores its `addr/size` and just bumps the global epoch, so invalidation is not actually narrowed per page. The map is maintained overhead with no consumer — same category as L-8.

### 5.5 CPU-native branch pieces (sub-page guard, fault-site) — off by default

- `3e3b7e8cc` (emit the T1 sub-page guard), `753de2d93` (share the mmapper page-fault notification), `b0ed7120a` (track sub-page state per host page): the guard is off by default (**L-9**) and the setting should be static (L-9's fix). Read at the level of the emission and the per-host-page state; no new bug beyond L-9, but this whole series belongs on the CPU-native branch (MS-5) rather than shared code.
- `6196351e4` (decode the faulting access and emit its stub), `1550ae051` (4-byte branch-patch primitive for fault sites): the patcher is unwired in production (its primitive is the same class as L-7's `jit_code_space` — no quiescence story), so there is no live path to be wrong. It must not be wired until MS-5 gives it a safe-point scheme. No live bug; tracked under MS-5 / L-7-L-8.

### 5.6 Smaller Metal commits — spot-reviewed, no defects

`fe46b29ed` (factor the guest import range + device smoke test), `007ddef66` (pin generator output, large index conversion, pack rounding, level extents), `0efc73925` (heap pool test against a real device), `3ea3235e1` (colour-space remap toggle), `0029b4614` (forced-nearest filters on unnormalized samplers), `76a4a5cec` (fingerprint program code a word at a time), `c9b2576ee` (arm Metal capture from Renderdoc Compatibility), `e2bc70d2a` (manual Metal 4 release-cut CI). Read at diff level; each is self-contained and consistent with its message. `70f296ebf` is cellDmuxPamf, not Metal — out of scope. Note: `007ddef66`'s generator-output pinning is exactly the hash the version bumps (M-8, T-B4) protect; keep them in sync.

### 5.7 Unit tests

Read beyond existence: the new tests (`test_cpu_native_page_index.cpp`, `test_cpu_native_code_space.cpp`, the heap-pool and device-smoke tests) exercise their units but, per L-7/L-8/L-13, test code paths that production doesn't yet call. They're correct tests of not-yet-wired mechanisms.

---

## 6. Pending carried over from REVIEW-VII and VIII

Details live in REVIEW-VII under each ID.

- **Stall and loss:**
  - ST-5, ST-8: finish and test.
  - ST-6: [#19610](https://github.com/RPCS3/rpcs3/issues/19610), 16K-page ZCULL, still tracing only.
  - G-5: shutdown on loss; the drain path is mostly dead code.
  - G-11, G-16, G-17.
- **Correctness:** C-8, C-9, C-12, C-17, C-18, C-36.
- **Memory:**
  - M-2 and M-5 of REVIEW-VII: budget reporting and pressure response.
  - M-4, M-6, M-7 of REVIEW-VII: shrinking pools and caches, purgeable idle heaps, a global budget. These fold into MS-4.
- **Performance:** PF-1 (readback path), PF-2, PF-3, PF-6, PF-7, PF-8, PF-12.
- **Settings and UX:** S-1 to S-3 (renderer settings surface), H-2 (switch banner), N-9, N-13. Add a tooltip noting that fast math is on (Q-5).
- **CPU:**
  - CPU-3 (SPU yield replacement), CPU-5, CPU-8.
  - CPU-10 and CPU-11 (P/E logging and SPU placement; they fold into MS-5).
  - CPU-12 (PPU region translation): the frontend exists, nothing consumes it.
  - CPU-14, CPU-16, CPU-17, CPU-19.
  - `cond_handle` and `root_info` 128-byte alignment.
  - Q-1 fault counter.
- **Tests:** T-1 to T-19 of REVIEW-VII. §10 below is the minimum.
- **Release:** P-5, P-6. Signing, notarisation, crash reporting and symbol upload before a public default.
- **Experiments:**
  - X-9 and X-10 on the A18 Pro (frame time and memory under the fixed stall path).
  - The REVIEW-VIII §7.3 Neo run.
  - The M-4 log line.
- **Upstream:** REVIEW-VIII §8 is unchanged. UP-2 (bounded interpreters) must wait for H-1, and its PR must include the vertex cap.

---

## 7. State-of-the-art gaps (S-1 to S-8)

"State of the art" here means the best shipping Metal emulator backends in 2026:

- **PCSX2** (TellowKrinkle): framebuffer fetch, and depth feedback ([#14326](https://github.com/PCSX2/pcsx2/pull/14326)).
- **Dolphin:** hybrid ubershaders ([blog, 2017](https://blog.dolphin-emu.org/blog/2017/07/30/ubershaders/)).
- **PPSSPP:** [Metal backend](https://github.com/hrydgard/ppsspp/blob/master/docs/metal-backend.md), October 2026. Pass merging (God of War 41 → 18 passes per frame), lazy passes, memoryless depth, background compiles.
- **Cemu:** [Metal backend](https://github.com/cemu-project/Cemu/pull/1287), merged December 2025. Binary archives, async pipelines.
- **Xenia-Edge:** Metal through the Metal Shader Converter (needs Metal 4).

What the backend already has (grep at HEAD):

- pipeline archives (`PipelineDataSetSerializer`, `lookupArchives`);
- `CAMetalDisplayLink`;
- an FSR1 port;
- `MTL4ArgumentTable`.

What it lacks:
- MetalFX;
- unspecialized/flexible pipelines;
- tile shaders and imageblocks;
- indirect command buffers;
- any render-graph pass merging.

### S-1. Metal 4 flexible (unspecialized) pipelines

**Why.** RSX pipeline state includes colour formats, blend state and write masks that change constantly, while the shader body doesn't. Today every combination is a full compile. Apple's Metal 4 answer ([WWDC25 session 254](https://developer.apple.com/videos/play/wwdc2025/254/)) is to compile the body once as an *unspecialized* pipeline, then specialize the cheap output stage per state. That's the fix for the compile half of stutter that archives can't cover: the first sighting of a new combination.

**How (low level).**

1. Split `pipeline_key` into `body_key` (vertex and fragment program IDs, vertex layout, interpreter options) and `output_key` (colour formats, blend, write mask, sample count).
2. For each `body_key`, build the unspecialized render pipeline once:
   - set the colour attachment pixel formats to `MTLPixelFormatUnspecialized`;
   - set blending to `MTL4BlendStateUnspecialized`;
   - set write masks to `MTLColorWriteMaskUnspecialized`.
   Check the exact enum names in the macOS 27 SDK's `MTL4RenderPipeline.h`.
3. For each `output_key`, call `MTL4Compiler::newRenderPipelineStateBySpecialization(descriptor, unspecializedPipeline, &error)`. Apple describes this as fast enough for the draw path.
4. Cache the specialized states by `{body_key, output_key}`. Archive the unspecialized ones in the existing pipeline data set.
5. Fragment programs that read their output format (packing paths) must remain fully specialized. Detect it through the existing `WITH_PACKING` option.

**Measure.** Count full compiles against specializations per frame in the first five minutes of Demon's Souls from a cold cache.

### S-2. Pass merging and tile memory (needs MS-2)

**Why.** On a TBDR GPU, every pass boundary that stores and reloads attachments costs a full-screen memory round trip. PPSSPP halved its pass count. RSX titles bind, unbind and rebind the same surfaces constantly.

**How.** MS-2's render graph merges adjacent passes with identical attachments and no intervening read of those attachments. It downgrades store actions to `DontCare` for attachments that are never read after the pass (depth in most frames), and allocates those as memoryless. Use programmable blending (framebuffer fetch, `[[color(n)]]` inputs in MSL) for RSX blend modes Metal lacks, and for logic ops (`supports_native_logic_op = false` today) instead of a ROP emulation pass.

### S-3. MetalFX upscaling

**Why.** No emulator ships MetalFX. RPCS3 has FSR1 on Vulkan and OpenGL ([#10664](https://github.com/RPCS3/rpcs3/pull/10664), [#15242](https://github.com/RPCS3/rpcs3/pull/15242)), plus run-time resolution scale ([#18461](https://github.com/RPCS3/rpcs3/pull/18461)). On the Neo, rendering at 1× and upscaling with MetalFX spatial costs a fraction of rendering at 2×.

**How.**

1. **Spatial upscaling first.** It needs colour only. At present, when the output size is above the guest size and the user picks "MetalFX", create an `MTLFXSpatialScaler` once per input/output size pair:
   - descriptor: `inputWidth`/`inputHeight` set to the flip surface size, `outputWidth`/`outputHeight` set to the drawable size, `colorTextureFormat` and `outputTextureFormat` matching the formats;
   - `colorProcessingMode = MTLFXSpatialScalerColorProcessingModePerceptual` for 8-bit sRGB output.

   Each frame, set `colorTexture` and `outputTexture` and call `encodeToCommandBuffer:`.

   Metal 4: check the macOS 27 SDK for the `MTL4CommandBuffer` overload (`MTLFXSpatialScaler` gained Metal 4 encode entry points in the 2025 SDK). The output texture needs `ShaderWrite` or `RenderTarget` usage and private storage.
2. Wire it as a fourth upscaler next to bilinear, nearest and FSR in the present path (`MTLPresentFrame.cpp`, where FSR is applied).
3. **Temporal upscaling and frame interpolation** need depth and motion vectors. Others already synthesize them: camera vectors from reprojection, plus per-object vectors by re-running the draw's vertex shader with last frame's constants ([nxnative #1514](https://github.com/seedds/nxnative/issues/1514), [Pinyon Shift](https://arcanite24.github.io/pinyon-shift/renderer/), [dkb-pc-recomp #584](https://github.com/Lucas-blip-png/dkb-pc-recomp/issues/584)). It's doable for RSX: it needs per-title camera-constant discovery and is research-grade. Keep it post-default.

### S-4. Frame pacing on ProMotion and variable-refresh displays

**How.** Drive presents from `CAMetalDisplayLink` (already present) with `preferredFrameRateRange` set to the guest's flip rate (30 or 60). Use `presentDrawable:afterMinimumDuration:` (not used today) to hold each frame for exactly 1/30 or 1/60 s, so 30 fps titles don't judder on 120 Hz panels. Measure with the present timestamps (`MTLDrawable.presentedTime`).

### S-5. Replay-based regression testing (MS-6)

Every other mature backend has a public compatibility record; this one has none. See MS-6.

### S-6. Hardware measurements

There are no A18 Pro numbers for frame time, memory peak or thermals after 30 minutes fanless (X-9, X-10, REVIEW-VIII §7.3). Without them, "state of the art" is a claim nobody can check.

### S-7. A shader front-end that stutters less

The pipeline goes GLSL → SPIR-V (glslang) → MSL (SPIRV-Cross) → Metal's compiler. PPSSPP measured its own translation at about 1 ms and Metal's compile at about 100 ms, so the bigger lever is fewer compiles (S-1 plus archives). The translation layers still cost memory (B-14 and M-2 exist because of the retained text) and complexity. MS-3 removes them.

### S-8. Indirect command buffers for repeated draw streams (optional)

Many RSX titles resubmit identical draw sequences every frame (UI, skyboxes). Encoding them once into an `MTLIndirectCommandBuffer` and replaying it saves CPU encode time on the Neo's two performance cores. It only pays off with stable keys, so do it after MS-2. Treat it as an experiment, not a commitment.

---

## 8. Moonshots (MS-1 to MS-9)

These are structural redesigns. Each one removes a whole category of point fixes like those in the 75 commits. The effort figures are ESTIMATES for one developer.

### MS-1. One GPU lifetime and timeline service

**Problem.** Lifetime, waiting and recovery are now implemented separately in:

- sampler retirement (B-5);
- the readback buffer pool;
- the graveyard (`m_graveyard_buffers`, `m_graveyard_retained`);
- depth-mirror trimming;
- present-snapshot holds (`17b44b93e`);
- `defer_release`;
- queue epochs, recovery budgets, stop-aware waits and abandoned flushes.

Each has slightly different rules. H-2, M-7 and L-2 are what that produces.

**Design.**

```cpp
namespace mtl::timeline
{
    // A point on one queue's timeline, valid only in one queue epoch.
    struct point { u32 queue; u32 epoch; u64 value; };

    enum class purpose : u8 { frame, readback, present, teardown, recovery };

    class service
    {
    public:
        // Release `object` once `when` is reached.  If the epoch dies
        // (queue rebuilt), the object moves to the graveyard and is freed at
        // teardown or when the old queue's last value is observed.
        void retire(NS::Object* object, point when);
        void retire(std::function<void()> fn, point when);

        // The one wait.  The purpose selects stop, loss and timeout behaviour
        // from a table, not from the caller's lambdas.
        wait_status wait(point p, purpose why, std::chrono::milliseconds budget);

        // Called by the owner thread between frames: advances every queue's
        // observed value, runs ready retirements, ages graveyards.
        void poll();

        // Queue recovery as an explicit state machine:
        // healthy -> hung_once -> ignored -> rebuilt(epoch+1) -> healthy,
        // with the budget from MTLTimeline.h.
        void on_fault(u32 queue, gpu_fault fault, point at);
    };
}
```

The wait policy table:

| purpose | gives up on stop | gives up on loss | default budget |
|---|---|---|---|
| frame | yes | yes | escalating warnings at 10, 30 and 60 s |
| readback | yes | yes | same |
| present | yes | yes | 2 s, then drop the frame |
| teardown | **no** | yes | the caller's budget |
| recovery | yes | yes | 2 s |

**Migration.**

1. Introduce `service` beside the existing code, backed by the current `MTLSharedEvent`s.
2. Move `defer_release` and the graveyard first (mechanical).
3. Move sampler retirement, the readback pool and the present holds.
4. Replace `await_value`, the `adopt_queue` wait and the flush-queue waits with `service::wait`.
5. Delete the old paths.

**Payoff.** About 1,000 lines removed. One testable state machine for recovery. H-2-class bugs become impossible, because purpose is a required argument.

**Effort.** 2–3 weeks.

### MS-2. Build each frame segment as a render graph

**Problem.** B-7, the per-stage carry, the empty-successor-pass carry, depth generations (B-8) and dummy attachments (D-8) all exist because barriers are emitted incrementally as RSX draws stream in.

**Design.** Record each segment, between forced flushes (flip, readback, label or fence the guest waits on, ring pressure), into a list of lightweight nodes:

```cpp
struct pass_node
{
    attachment_set attachments;        // surfaces, load/store intents
    small_vector<resource_use, 8> reads;   // textures, buffers, with stage
    small_vector<resource_use, 4> writes;
    small_vector<draw_record, 64> draws;   // already-resolved draw state
};
```

At the flush point, compile the segment:

1. **Merge** adjacent passes with identical attachments when no node in between reads those attachments.
2. **Derive load and store actions:** `Load` only if an earlier node in this segment, or a previous segment, wrote the attachment and it's read now. `Store` only if a later node or segment, a readback or present reads it. Otherwise `DontCare`, and memoryless if it's never stored.
3. **Emit the minimal barrier set** (Metal 4 stage-to-stage `barrierAfterQueueStages:beforeStages:`) from the read-after-write and write-after-read edges between nodes.
4. **Encode.**

The draw-level work (state resolution and uploads) stays where it is; only encoding moves.

**Risks.** RSX forces flushes often, so segments may be short, and the payoff then shrinks. Measure the average segment length in Demon's Souls before committing: log the node count per segment for a few hundred frames.

**Payoff.** S-2's TBDR savings, and the deletion of the carry, empty-pass and dummy logic.

**Effort.** 4–6 weeks.

### MS-3. A shader interpreter that is safe by construction, plus direct MSL or AIR emission

**Problem.** The interpreter keeps collecting hang mitigations: step caps (B-2, B-3, H-1), register zeroing (`e40622e29`) and now scissor tiles (`256cc422f`, M-9).

**Design.**

1. **Validate on the CPU.** When a program is first seen, decode RSX vertex and fragment microcode into a compact bytecode:
   - resolve every branch and call target;
   - reject out-of-range targets;
   - turn loops into explicit `{counter register, start, end, step}` records with a maximum trip count (RSX `LOOP`/`REP` counts come from constants, so the maximum is 255 per level);
   - compute `max_steps` by summing basic-block lengths times enclosing trip counts.
2. **Run a known-terminating program on the GPU.** The interpreter fetches validated bytecode with no address or step guards, because the CPU proved termination. Upload `max_steps` with the program.
3. **Tile by computed cost.** Feed `max_steps` into M-9's `cost_per_fragment`.
4. **Emit MSL directly** from the validated form, removing glslang and SPIRV-Cross from the compiled path. The interpreter stays in GLSL or MSL as the fallback. That removes the retained-text memory (B-14), the regeneration race (M-2) and two large dependencies from the hot compile path.
5. **Later, emit AIR** (Metal's LLVM-based IR) through `metal-objdump`-compatible bitcode. This is riskier (undocumented format) and only worth it if MSL front-end time measures above about 10% of compile time.

**Novelty note.** Dolphin's ubershaders interpret a fixed-structure pipeline with no loops. A bounded interpreter for a pipeline *with* loops and branches, with a CPU-computed static step bound, has moderate research novelty (§8 MS-9).

**Effort.** 3–4 weeks for steps 1–3; 6–8 weeks for step 4.

### MS-4. One memory ledger, and importing only what RSX can reach

**Problem.** There's no agreed model of what counts (M-4 flipped three times). The pressure response is spread across the cap, the trim heuristics and the per-30-frame severity check.

**Design.**

```cpp
enum class mem_class : u8 { guest_import, heap_private, heap_shared, transient, upload_ring,
                            spill, readback, present, shader_text, library, archive };

class ledger
{
public:
    void charge(mem_class c, i64 bytes);           // + on create, - on release
    u64 total(mem_class c) const;
    u64 driver_total() const;                      // currentAllocatedSize()
    u64 budget() const;                            // 0.95 * recommendedMaxWorkingSetSize
    // One policy: below 70% nothing; 70–85% trim caches (texture cache LRU,
    // pipeline LRU, readback pool, depth mirrors) in that order; 85–95% also
    // drop spill chunks and shrink upload rings at slot recycle; above 95%
    // refuse growth (the B-13 cap).
    pressure_level level() const;
};
```

Every allocation site charges the ledger. The overlay shows the per-class totals, so a Neo screenshot answers "where did the memory go?".

**The big lever: partial import.** RSX can only address local memory (256 MB) and the main-memory ranges the game maps into the RSX I/O space with `cellGcmMapMainMemory`/`cellGcmMapEaIoAddress`. Importing the entire 4 GiB guest window is necessary only if the driver doesn't charge it. If M-4 shows the driver charges it:

1. Import local memory once (256 MB).
2. For each I/O mapping, import that range as a separate no-copy buffer on page-aligned bounds (16 KB on the host) and keep a small table from I/O offset to `{MTLBuffer, GPU address}`.
3. When the game unmaps or remaps, retire the old buffer through MS-1, and import the new range.
4. Shader-side addressing of guest memory (vertex fetch, texture upload) goes through the table instead of one base address. Most paths already compute an address per resource, so this is a lookup at bind time, not in shaders.

Demon's Souls maps tens of MB of I/O, not 4 GiB, so the potential saving is roughly 3.5 GiB of charged memory on an 8 GB machine.

**Effort.** Ledger: 1–2 weeks. Partial import: 2–3 weeks, and only if M-4 says it's needed.

### MS-5. Separate the CPU-native tier, and measure before optimising

**Problem.** A new JIT tier is landing piece by piece in shared code:

- the fault-site patcher;
- the sub-page guard;
- region formation;
- code-chunk reuse;
- the page index;
- the IBTC.

Two of the live pieces are wrong (H-3, H-4), two are unused (L-7, L-8), and none is measured. Upstream won't take it (the RPCS3 lead's position in [#19369](https://github.com/RPCS3/rpcs3/issues/19369)).

**Design.**

1. Move the series to a `cpu-native` branch rebased on `metal4-dev`, behind one master setting, `Core: Native Apple Tier` (default off).
2. **Measure first** (Q-1 plus more), with per-frame counters logged in the overlay:
   - guest write faults (from `vm` handlers);
   - sub-page fault-path hits;
   - indirect-call count;
   - PPU, SPU and RSX thread busy time;
   - SPU thread migrations between P and E cores (from `thread_selfcounts` or `proc_pidinfo` sampling).
3. Then pick by data. My bet (ESTIMATE): on 2 P + 4 E cores, SPU scheduling beats PPU micro-optimisation.
   - **Cooperative SPU executor:** run N guest SPU contexts on M host threads (M = 4 on the Neo, pinned to E cores by QoS `UTILITY`), with explicit yield points at channel waits (`RdInMbox`, `RdSigNotify`, `RdEventStat`) instead of one host thread per SPU spinning or sleeping.
   - PPU and RSX get the two P cores at `USER_INTERACTIVE`.
   - This is CPU-10/CPU-11 turned into a design.

**Effort.** Branch split: 2 days. Instrumentation: 1 week. Cooperative SPU executor: 4–8 weeks (research-grade).

### MS-6. Regression testing by replaying captured frames

**Problem.** Every bug in this review was found by reading code. The dead vertex cap (H-1) would have been caught by any test that ran a looping vertex program.

**Design.**

1. Use RPCS3's existing RSX capture (`rsx::frame_capture_data`, the `.rrc` format) to record 20–50 Demon's Souls frames: title screen, Nexus, Boletarian spawn, a fog gate, a menu, a cutscene.
2. Add a headless replay mode for the Metal backend that renders a capture to an offscreen texture and writes a PNG.
3. On a self-hosted Apple-silicon runner (the M5 Pro dev host is enough), replay every capture on each push to `metal4-dev`. Compare against reference PNGs with a perceptual threshold (FLIP or SSIM above 0.99), and store the diff images as artifacts.
4. Add synthetic captures for known hazards: a looping vertex program (H-1), a misaligned index subrange (M-1), a depth-only pass with a sample mask (M-3).
5. Captures contain game data. Keep them in a private bucket, not the repo.

**Effort.** 2–3 weeks. It pays back on the first regression it catches.

### MS-7. Capability flags instead of renderer checks in shared code

Replace every `#ifdef MTL_...` and `resolve_render_backend_type(...) == metal` in shared RSX code with a field in `rsx::backend_configuration`, defaulting to the Vulkan and OpenGL behaviour. Follow `supports_native_logic_op` (`RSXRenderBackend.h:117`).

Candidates:
- the interpreter step caps (an emitter option rather than a macro);
- the two hash variants (M-6);
- any other `MTL_` gate in shared GLSL.

**Payoff.** Upstreamable shape, zero cost on other backends.

**Effort.** 3–5 days.

### MS-8. Synthesized motion vectors for MetalFX temporal upscaling and frame interpolation

This builds on S-3.

1. **Camera motion.** Find each title's view-projection constants (per-title profile, as in nxnative's `find_camera.py`). Reproject depth with `VP_prev · VP_cur⁻¹` in a compute pass to produce RG16F vectors.
2. **Per-object motion.** Match each draw to last frame's draw by `{index buffer address, index count, vertex program, fragment program}`, and keep last frame's vertex constants. Re-run the matched draw's vertex program with both constant sets, writing the delta with `depth == EQUAL` (dkb-pc-recomp reports 0.03 ms of GPU time).
3. Feed colour, depth, vectors and jitter into `MTLFXTemporalScaler`, or the frame interpolator in the macOS 26+ SDK.

**Not novel** (three projects do this in 2026), but it would be first-in-class for a PS3 emulator.

**Effort.** 6–10 weeks, mostly per-title discovery.

### MS-9. Publish the measurements (research)

There's no patentable invention here (prior art for every mechanism; see the previous discussion). What is new is data Apple doesn't document:

- **Per-draw fragment watchdog.** About 100 ms on the A18 Pro, separate from the documented command-buffer timeout ([`MTLCommandBufferError.timeout`](https://developer.apple.com/documentation/metal/mtlcommandbuffererror-swift.struct/code/timeout), about 5 s per [mlx #3302](https://github.com/ml-explore/mlx/issues/3302)).
- **Queue semantics after hangs.** One hang leaves the queue usable; two hangs make the queue ignore all work; a fresh queue works.
- **Residency cost.** It moves from `commit()` (M5 Pro) to `requestResidency` (A18 Pro, about 60 µs per MB).
- **Cross-queue wait timeout.** 5.001 s.
- **WFE wake latency.** Under 42 ns at p99, consistent with XNU's 1 µs event stream.
- **Write-fault round trip.** 5.5 µs on a P core and 11 µs on an E core.
- **The 4 KB-page process-mode gate.** See the research addendum.

Package these as a characterization paper ("Emulating Cell/RSX on a fanless 8 GB phone-class Apple SoC") for IISWC or ISPASS, or as an arXiv preprint plus a talk. It needs the Neo runs, frame-time and memory results before and after, and the probe code (`/tmp/research/probe4k/`, `docs/research/metal4/experiments/`) cleaned up and published. MS-3's bounded interpreter and MS-5's cooperative SPU executor are the two candidates for an actual research contribution if built and evaluated.

---

## 8A. High-level design deep-dives for S and MS

This section is the architecture layer under §7 and §8. Each item adds what the per-item "how" above leaves implicit: the component boundaries, the interfaces across them, the order the pieces land, the failure modes, and the acceptance criteria that say "done." Nothing here is a code change to make today; it is the design to build against once the H and M fixes have shipped. IDs match §7/§8.

### Design principles that bind all of these

Before the items, five rules the whole redesign obeys, so the items don't each re-argue them:

1. **One owner per fact.** Every piece of state (a timeline value, a byte of charged memory, a pass's store action) has exactly one component that decides it. Today's bugs (M-4's flip-flop, H-2's wrong predicate) are two components disagreeing about one fact. Each MS below names the owner.
2. **Policy in tables, not in call sites.** Wait behaviour, pressure response, store-action derivation — each is a table indexed by an enum, read in one place. A new caller picks a row; it can't invent a policy.
3. **Shadow, then switch, then delete.** Every MS lands beside the code it replaces, is proven equal on the replay suite (MS-6), takes over behind a flag, and only then deletes the old path. No big-bang cutovers.
4. **Measure before optimise.** MS-4's partial import, MS-5's SPU executor and MS-2's merging each ship a counter first and a mechanism second; the counter decides whether the mechanism is worth it. MS-6 exists so these measurements are repeatable.
5. **Default behaviour is the other backends' behaviour.** Anything that reaches shared RSX code (MS-7) defaults to the Vulkan/OpenGL path, so the work stays upstreamable and costs nothing on other backends.

MS-6 (replay CI) and MS-1 (timeline service) are load-bearing for the rest and come first in §9 for that reason: MS-6 is the safety net that makes "shadow, then switch" checkable, and MS-1 is the substrate the other services retire resources against.

---

### S-1 deep-dive. Flexible pipelines as a two-level cache

**Component boundary.** Introduce a `pipeline_cache` that sits between the draw path and `MTL4Compiler`, owning both levels:

```
draw path ── body_key ──▶ pipeline_cache ──▶ unspecialized pipeline (per body)
            output_key ──▶                └─▶ specialized state (per {body,output})
```

- `body_key` (owner of shader identity): vertex + fragment program IDs, vertex input layout, interpreter options (`WITH_PACKING` etc.).
- `output_key` (owner of the output stage): colour formats, blend state, write masks, sample count.

**Interface.**

```cpp
struct pipeline_handle { MTL::RenderPipelineState* pso; bool specialized; };
pipeline_handle pipeline_cache::get(const body_key&, const output_key&);
```

`get` finds or builds the unspecialized body (slow, archived), then finds or specializes the output stage (fast, per Apple). The draw path calls only `get`.

**Data flow / phasing.**
1. Phase 1 — plumbing: split today's monolithic `pipeline_key` into the two keys and route everything through `get`, but keep building fully-specialized pipelines (behaviour identical, zero risk). Land with a counter of distinct `body_key`s vs `output_key`s per frame — this tells you the win before you build it.
2. Phase 2 — flexible build: when the counter shows output-only churn, build the unspecialized body and call `newRenderPipelineStateBySpecialization`. Gate behind `supports_flexible_pipelines` (probe at device init).
3. Phase 3 — archive the bodies in the existing `PipelineDataSetSerializer` set so a warm start skips the slow half.

**Failure modes.** Packing fragment programs read their own output format and can't be specialized late — detect via `WITH_PACKING` and route them to the Phase-1 full build. If `newRenderPipelineStateBySpecialization` returns an error for a combination, fall back to a full compile and log once per body (not per draw).

**Acceptance.** From a cold cache in Demon's Souls' first five minutes: full compiles drop by the ratio the Phase-1 counter predicted (expect output_key churn ≫ body_key churn), and no new validation errors appear on the replay suite.

---

### S-2 / MS-2 deep-dive. The render graph and TBDR memory (one design, two IDs)

S-2 (pass merging, memoryless) is the payoff; MS-2 (the graph) is the mechanism. They are one design.

**Component boundary.** A `segment_builder` records nodes between forced flushes; a `segment_compiler` turns a node list into encoder calls. The draw path keeps resolving state and staging uploads exactly as today — only *encoding* moves behind the builder.

```
RSX draws ─▶ segment_builder.add(pass_node)   (record, no encode)
flush point ─▶ segment_compiler.compile(nodes) ─▶ merge ─▶ derive load/store ─▶ barriers ─▶ encode
```

**What forces a flush (segment boundary):** flip, readback, a label/fence the guest waits on, ring pressure. These are already the points the backend drains at today, so the boundary set is known.

**The three compiler passes, with owners:**
1. **Merge** (owner of pass boundaries): fuse adjacent nodes with identical `attachment_set` when nothing between them reads those attachments.
2. **Lifetime** (owner of load/store actions): `Load` iff a prior write in-segment or carried from the last segment is read here; `Store` iff a later node, a readback, or present reads it; else `DontCare`, and `memoryless` if never stored in the segment. This replaces the per-stage carry, the empty-successor carry, depth generations (B-8) and dummy attachments (D-8) with one derivation.
3. **Barriers** (owner of synchronization): emit Metal 4 stage-to-stage barriers only on the RAW/WAR edges between nodes, instead of the incremental barriers emitted as draws stream.

**Interaction with S-2 specifics.** Programmable blending (framebuffer fetch, `[[color(n)]]` inputs) covers RSX blend/logic-op modes Metal lacks, as a property of a node rather than a separate ROP pass; memoryless depth falls out of the lifetime pass automatically.

**Risk and the gate on building it.** RSX flushes often; short segments kill the payoff. **Measure first:** ship `segment_builder` in record-only mode that logs node count and merge-eligible adjacency per segment for a few hundred Demon's Souls frames. Build the compiler only if average segments are long enough to merge. This is principle 4 applied.

**Acceptance.** On the measured captures: pass count per frame drops materially (PPSSPP-class, order of ~2×), depth is memoryless in the frames where it's never sampled, and the replay suite is pixel-equal to pre-graph within threshold.

---

### S-3 / MS-8 deep-dive. Upscaling, spatial first then temporal

**Layering.** S-3 spatial is a drop-in present-path filter with no new inputs. MS-8 temporal needs depth + motion vectors and per-title camera discovery — a different risk class. Ship them as two rungs.

**Spatial (S-3), component boundary.** A `present_upscaler` owns one `MTLFXSpatialScaler` per `{input size, output size, format}` tuple, created lazily and cached. It slots in beside bilinear/nearest/FSR where FSR is applied in `MTLPresentFrame.cpp`.

```
flip surface ─▶ present_upscaler(mode == MetalFX spatial) ─▶ drawable
```

- Output texture: private storage, `RenderTarget`/`ShaderWrite` usage, perceptual color-processing for 8-bit sRGB.
- Metal 4 encode: use the `MTL4CommandBuffer` encode entry point from the macOS 27 SDK.

**Temporal (MS-8), the hard part is inputs, not the scaler.** Three producers feed `MTLFXTemporalScaler`:
1. **Camera motion** (per-title profile, owner = a `camera_profile` table keyed by title ID): reproject depth with `VP_prev · VP_cur⁻¹` in a compute pass → RG16F.
2. **Per-object motion** (owner = a draw-matcher): match this frame's draw to last frame's by `{index buffer addr, index count, vertex prog, fragment prog}`, keep last frame's vertex constants, re-run the matched vertex program with both constant sets writing the delta at `depth == EQUAL`.
3. **Jitter** the projection per frame and feed the sequence to the scaler.

**Phasing.** Spatial ships with the default once stable (it's safe and title-agnostic). Temporal stays post-default and per-title because camera-constant discovery is manual (nxnative-style). Frame interpolation is a further rung on the same inputs.

**Acceptance.** Spatial: rendering at 1× + MetalFX spatial to 2× costs a fraction of native 2× on the Neo (measure GPU frame time), with no present-path regressions on replay. Temporal: for one profiled title, no ghosting on the capture set at the chosen quality level.

---

### S-4 deep-dive. Frame pacing as a presentation contract

**Owner.** A `present_pacer` owns the cadence decision; the rest of the present path just hands it finished drawables.

**Design.** Drive presents from the existing `CAMetalDisplayLink`. Set `preferredFrameRateRange` to the guest flip rate (30 or 60). Hold each frame for exactly its period with `presentDrawable:afterMinimumDuration:` so a 30 fps title shows each frame for 1/30 s on a 120 Hz panel instead of racing and juddering. Close the loop on measured `MTLDrawable.presentedTime`: track present-to-present deltas, and if they drift from the target period, nudge the minimum-duration. Keep it a controller, not an open-loop sleep.

**Acceptance.** On a ProMotion display, a locked-30 title shows a flat present-interval histogram at 33.3 ms (no 16.7/50 ms bimodal judder) over a few minutes of capture replay.

---

### S-7 / MS-3 deep-dive. A terminating-by-construction interpreter, then direct emission

**The core idea, stated once.** Move termination from a runtime guard (step caps that keep needing fixes — B-2, B-3, H-1, M-9) to a CPU-side proof computed when a program is first seen. The GPU then runs with no address or step guards because the CPU already bounded it.

**Pipeline and owners.**
```
RSX microcode ─▶ validator (CPU) ─▶ bounded bytecode + max_steps ─▶ { interpreter run | MSL emit | AIR emit }
```
- **validator** (owner of safety): decode vertex/fragment microcode into compact bytecode; resolve and range-check every branch/call target; turn `LOOP`/`REP` into `{counter reg, start, end, step}` with the constant-derived max trip count (≤255/level); compute `max_steps = Σ(block length × enclosing trip counts)`. A program that fails validation is rejected before it reaches the GPU.
- **interpreter** (owner of the fallback path): fetch validated bytecode, no guards. `max_steps` is uploaded with the program and also feeds M-9's `cost_per_fragment` so tiling is driven by real cost, not the `single_draw` heuristic.
- **emitters**: emit MSL directly from the validated form (removes glslang + SPIRV-Cross, and with them B-14's retained text and M-2's regeneration race); AIR emission is a later, riskier rung, worth it only if MSL front-end time measures above ~10% of compile.

**Phasing / risk.** Steps 1–3 (validate + guard-free interpreter + cost-based tiling) are self-contained and testable with synthetic programs. Step 4 (MSL emit) is a bigger surface — ship it behind a flag with the glslang path as the shadow, compared on replay. Step 5 (AIR) is gated on a measurement.

**Novelty hook.** A bounded interpreter over a pipeline *with* loops and branches, bounded by a CPU-computed static step count, is the research-worthy piece (feeds MS-9). Dolphin's ubershaders have no loops to bound.

**Acceptance.** A synthetic looping vertex program that today needs the (currently dead, H-1) cap runs to completion with no runtime guard and produces the reference image; the interpreter source contains no step-cap constant on this path.

**Full implementation design: Appendix C**, grounded in the real RSX microcode layout (`RSXVertexProgram.h`, `RSXFragmentProgram.h`) and the existing decompilers.

---

### S-8 deep-dive. Indirect command buffers for stable draw streams

**Owner.** An `icb_cache` keyed by a stream signature (ordered draw keys + bindings). It sits above the encoder and is consulted only for streams flagged stable across frames (UI, skybox).

**Design.** On first sight, encode the stream into an `MTLIndirectCommandBuffer`; on later frames with the same signature, execute the ICB instead of re-encoding, saving CPU encode time on the Neo's two P cores. Only pays off after MS-2 gives stable, resolved draw records. Treat as an experiment: ship behind a flag with a hit-rate counter; keep it only if real titles hit it often.

**Acceptance.** Measured CPU encode time drops on a title with a large static UI, with identical output on replay; if hit-rate is low, it's abandoned without shipping.

---

### MS-1 deep-dive. The GPU lifetime and timeline service

Already has the interface in §8. The design layer:

**Why one service.** Eight subsystems (sampler retirement, readback pool, graveyard, depth-mirror trim, present holds, `defer_release`, queue epochs, stop-aware waits) each re-implement "do X when the GPU passes point P," with slightly different stop/loss/timeout rules. H-2, M-7 and L-2 are what divergent copies of one idea produce.

**The two owned facts.** (a) *When is a timeline point reached* — owned by `service::poll`, which advances every queue's observed value in one place. (b) *What a wait does on stop/loss/timeout* — owned by the purpose table (§8), so `teardown` can be the one row that does **not** give up on stop (that's H-2, made structurally impossible because `purpose` is a required argument).

**Recovery as an explicit machine.** `healthy → hung_once → ignored → rebuilt(epoch+1) → healthy`, driven by `on_fault`, replacing the scattered budget/epoch logic. A point in a dead epoch resolves by moving its object to the graveyard, freed when the old queue's last value is observed or at teardown.

**Migration order (shadow→switch→delete):** mechanical movers first (`defer_release`, graveyard), then sampler/readback/present holds, then replace `await_value`/`adopt_queue`/flush waits with `service::wait`, then delete. Each step is validated on the replay suite before the next.

**Acceptance.** ~1,000 lines removed; one recovery state machine with unit tests for each transition; no wait site constructs its own stop/loss lambdas.

---

### MS-4 deep-dive. The memory ledger and partial import

**Two owned facts.** (a) *What is charged* — every allocation site calls `ledger::charge(class, bytes)`, so there is one total per class and one driver total; this ends M-4's flip-flop because accounting has a single definition. (b) *What to do under pressure* — one `level()` policy (70/85/95% bands in §8), read in one place, replacing the cap + trim heuristics + per-30-frame check.

**The partial-import lever (the real memory win).** Importing the whole 4 GiB guest window only matters if the driver charges it — which M-4's Neo log line decides. If it does:
- Import local memory once (256 MB).
- Keep an `io_mapping_table`: for each `cellGcmMapMainMemory`/`cellGcmMapEaIoAddress` range, a no-copy `MTLBuffer` on 16 KB host-page bounds plus its GPU address, keyed by I/O offset.
- On unmap/remap, retire the old buffer through MS-1 and import the new range.
- Resource addressing (vertex fetch, texture upload) resolves through the table at bind time instead of one base address — most paths already compute a per-resource address, so this is a lookup, not a shader change.

Demon's Souls maps tens of MB of I/O, not 4 GiB, so the ceiling is ~3.5 GiB of charged memory reclaimed on an 8 GB machine — decisive for the Neo.

**Phasing.** Ledger + overlay first (so a screenshot answers "where did the memory go"), gated on nothing. Partial import second, gated on the M-4 measurement (principle 4).

**Acceptance.** Ledger: overlay per-class totals sum to the driver total within slack. Partial import (if built): peak charged memory in a Demon's Souls session drops toward the real mapped footprint, with no corruption on replay.

---

### MS-5 deep-dive. The CPU-native tier, split out and measured

**Problem restated structurally.** A JIT tier is landing in *shared* code (fault-site patcher, sub-page guard, region formation, chunk reuse, page index, IBTC): two live pieces are wrong (H-3, H-4), two are unused (L-7, L-8), none is measured, and upstream won't take it.

**Design.** Move the whole series to a `cpu-native` branch rebased on `metal4-dev`, behind one master setting (`Core: Native Apple Tier`, default off). Then, before optimising, ship instrumentation (owner of the decision): per-frame counters in the overlay for guest write faults, sub-page hits, indirect-call count, PPU/SPU/RSX busy time, and SPU P↔E migrations. Pick the optimisation by data.

**The bet, as a design.** On 2 P + 4 E cores, SPU *scheduling* likely beats PPU micro-optimisation. A cooperative SPU executor runs N guest SPU contexts on M host threads (M=4, pinned to E cores via QoS `UTILITY`) with explicit yields at channel waits (`RdInMbox`, `RdSigNotify`, `RdEventStat`) instead of one spinning host thread per SPU; PPU and RSX take the two P cores at `USER_INTERACTIVE`. This turns CPU-10/CPU-11 into a mechanism.

**Phasing.** Branch split (days) → instrumentation (a week) → executor (research-grade, weeks), each measured against the counters before the next.

**Acceptance.** Default `metal4-dev` binary links none of the native-tier objects (L-8's `nm` check); on the branch, the counters exist and the executor shows fewer SPU migrations and lower SPU busy time on the Neo without correctness regressions on replay.

**Full implementation design: Appendix D**, grounded in the real SPU thread and channel model (`SPUThread.h`/`SPUThread.cpp`), including the E-core-count probe the shipped code's `performance_core_count()` pattern implies.

---

### MS-6 deep-dive. Replay-based regression CI (build this first)

**Why first.** Every bug in this review came from reading code; the dead vertex cap (H-1) would have fallen out of any test that ran a looping vertex program. MS-6 is the net that makes principle 3 ("shadow, then switch") checkable for all the others, which is why §9 puts it ahead of the redesigns.

**Components.** (a) a capture set (RPCS3's `.rrc` via `rsx::frame_capture_data`): 20–50 Demon's Souls frames across title/Nexus/spawn/fog-gate/menu/cutscene, plus synthetic hazard captures (looping vertex program → H-1, misaligned index subrange → M-1, depth-only pass with sample mask → M-3); (b) a headless Metal replay mode rendering a capture to an offscreen texture → PNG; (c) a comparator (FLIP or SSIM ≥ 0.99) with diff images as artifacts; (d) a self-hosted Apple-silicon runner (the M5 Pro suffices) triggered on each push to `metal4-dev`.

**Data handling.** Captures contain game data → private bucket, never the repo.

**Acceptance.** A push that reintroduces any of the three synthetic hazards fails CI with a saved diff image; a clean push is green. First real regression it catches pays back the build cost.

---

### MS-7 deep-dive. Capability flags instead of renderer checks

**Design.** Replace every `#ifdef MTL_...` and `resolve_render_backend_type(...) == metal` in shared RSX code with a field on `rsx::backend_configuration`, defaulting to the Vulkan/OpenGL behaviour — exactly the shape of `supports_native_logic_op` (`RSXRenderBackend.h:117`). Candidates: interpreter step caps (an emitter option, which is also how M-9/MS-3 want it), the two hash variants (M-6), and any other `MTL_` gate in shared GLSL. This is the concrete form of principle 5 and the thing that keeps the shared-code edits upstreamable at zero cost to other backends.

**Acceptance.** No `MTL_`-specific `#ifdef` remains in shared RSX/GLSL; other backends' generated output is byte-identical before/after (hash test T-B4 covers it).

---

### MS-9 deep-dive. Publish the measurements

Not a code redesign — the deliverable is data Apple doesn't document, made reproducible by MS-6's harness and the probe code. The design work is turning the scattered findings (per-draw fragment watchdog ~100 ms; queue semantics after 1 vs 2 hangs; residency cost moving to `requestResidency` on the A18 Pro; 5.001 s cross-queue wait; sub-42 ns WFE wake; 5.5 µs/11 µs write-fault round trip on P/E; the 4 KB-page gate from Appendix A) into a characterization paper with before/after frame-time and memory results from the Neo runs. MS-3's bounded interpreter and MS-5's cooperative SPU executor are the two pieces that could be an actual contribution rather than a characterization, if built and evaluated. Venues: IISWC/ISPASS, or arXiv + a talk.

---

## 9. Order of work

One commit each, in this order. After each one, run the Metal unit tests on the M5 Pro.

1. H-1 vertex cap, then bump `MTL_GENERATOR_VERSION` to 8.
2. H-2 teardown waits, plus L-4.
3. H-3 STVLX/STVRX, H-4 IBTC removal, M-8 bump to `v12` (one PPU object bump for all three; separate commits, bump in the last one).
4. M-1 index subrange.
5. M-2 MSL regeneration.
6. M-3 memoryless cap.
7. M-5 hang invalidation.
8. M-7 present queue handoff.
9. L-1, L-2, L-3, L-9 (small, one commit each).
10. L-6 compile-gate scope, then cut `release/metal4`.
11. The Neo run (REVIEW-VIII §7.3) plus the M-4 log line plus Q-1. Then decide on MS-4's partial import.
12. M-6 capability flags (the start of MS-7), M-9 tile gating and L-11 (make `plan_tiles` cost-based, removing the A18 watchdog constant).
13. L-12 (scale heap-block and ring sizes by device memory tier) — fold into MS-4's ledger when it lands. L-13 (drop the unused per-page coverage map) rides with the CPU-native branch split (MS-5).
14. Then the moonshots, in this order: MS-6 replay CI (protects everything after it), MS-1 lifetime service, S-1 flexible pipelines, MS-4 ledger, MS-2 render graph, S-3 MetalFX spatial, MS-3 validated interpreter (Appendix C), MS-5 CPU tier (Appendix D), MS-8.

---

## 10. Tests to add

| # | Test | Asserts |
|---|---|---|
| T-H1 | Vertex interpreter text | The Metal vertex source defines and uses `MTL_INTERPRETER_MAX_VP_STEPS`; the shared VK/GL source doesn't define it |
| T-H2 | Teardown wait | `wait_for_value` with an empty `stopped` waits to `signaled`; `stop_predicate_for(teardown)` is empty |
| T-H3a | STVLX/STVRX bytes | For each offset 0..15, only the architected bytes change (32 cases) |
| T-H3b | STVLX race | A concurrent byte store to a neighbouring byte is never lost |
| T-H4 | Exec-table patch (if the IBTC stays) | After `ppu_register_function_at(addr, 4, new_ptr)` the next indirect call reaches `new_ptr` |
| T-M1 | Aligned subrange | `length == count * type_size` on the copy path; the source comes from the subdraw's own buffer after a ring growth |
| T-M2 | MSL under TSan | 8 threads call `msl_for_compile()` after a drop and reset; TSan is clean |
| T-M3 | Memoryless | The cap decision is false for memoryless storage |
| T-M5 | Hang ranges | `ranges_to_invalidate` returns only the hung and later commits' ranges |
| T-B4 | Generator hash | Generator output for fixed programs hashes to a constant; the failure message says to bump the version |
| T-dev | Device smoke | Create device and queue, commit an empty command buffer, wait. It makes the "validation layer" CI job real |
| T-replay | MS-6 | Each capture's image is within threshold of its reference |

---

## 11. Source ledger

- **Code read at `1016ed3b6`:**
  - `MTLShaderInterpreter.cpp:74-135, 308`; `VertexInterpreter.glsl:470-491`; `FragmentInterpreter.glsl:726-738` (H-1).
  - `System.h:419`; `MTLTimeline.h:25-91`; `MTLCommandRecorder.cpp:2689-2803, 2847-2915, 3225-3270` (H-2, L-4).
  - `PPUTranslator.cpp:3919-4001`, and the `15fd90133` diff (H-3).
  - `PPUTranslator.cpp:641-780`; `PPUTranslator.h:88-90`; `PPUThread.cpp:26-30, 505-523, 826-876, 1180-1224, 1300-1330, 3990-4006, 5237, 5885-5902, 6320-6335`; `PPUModule.cpp:370`; `Utilities/jit_page_index.cpp:1-80` (H-4, M-8).
  - `MTLDrawEmit.cpp:1480-1590`, and the `256cc422f` diff, including `MTLDrawStages.h` `plan_tiles` (M-1, M-9).
  - `MTLProgramPipeline.cpp:440-503, 505-667, 885-940`; `MTLProgramPipeline.h` (the `1016ed3b6` diff) (M-2).
  - `MTLResourceManager.cpp:150-175, 1095-1155`; `MTLFramebuffer.cpp:205-300` (M-3).
  - `MTLDevice.h:99-103`; `MTLDevice.cpp:1095-1145, 1195-1230` (M-4).
  - `MTLGSRender.cpp:820-905, 1035-1065` (M-5, M-7).
  - `rsx_cache.h:545-575`; `texture_cache.cpp:205-235`; `RSXRendererFactory.cpp:25-55`; `RSXRenderBackend.h:96-118` (M-6).
  - `MTLCommandRecorder.cpp:4950-4960, 5050-5145, 5210-5225, 4305-4340` (L-1, L-2, L-3, M-7).
  - `.metal4-release-scrub.py:1675-1730, 2413-2458` (L-6).
  - The `8b01c8424` diff (L-7); `1e6f90c75` and `6196351e4` messages (L-8, §5).
  - `system_config.h:79`; `Config.h:188` (L-9).
  - `git log` of the version constants (M-8).
- **External** (from the state-of-the-art research earlier in this session): PCSX2 #14326, PPSSPP `docs/metal-backend.md`, Cemu #1287, Dolphin ubershaders, WWDC25 session 254, RPCS3 #10664/#15242/#18461, nxnative #1514, Pinyon Shift, dkb-pc-recomp #584, Apple `MTLCommandBufferError.timeout`, mlx #3302, ODT-MMU (APPT 2023), IBM US 2012/0117355, Google US 12,608,209, Sony US 11,360,750 and US 12,017,140, Hera-JVM, Xenia #2028.
- **Measurements** cited from `docs/research/metal4/experiments/EXPERIMENTS-REVIEW-VIII-RESULTS.md` (A18 Pro) and `/tmp/research/probe4k/` (M5 Pro).
- **Previous reviews:** REVIEW-VIII (`docs/research/review/METAL4-BACKEND-REVIEW-VIII.md`), `APPLE-SILICON-REARCHITECTURE.md`.

## Appendix A: 4 KB pages on macOS 27 — the kernel gate and every unofficial bypass

**Updated:** 2026-12-10, from the shipping kernel on this host (`xnu-13432.41.4`, macOS 27.2.1, build 26B131, T6050), the open-source `xnu-12377.121.6`, and live probes under `/tmp/research/probe4k/`.

This supersedes REVIEW-VIII Q-7 and §2.1 of the rearchitecture doc, which said "blocked upstream" without the kernel detail. The conclusion is the same for RPCS3, but now it's grounded in the exact code.

### A.1 Where the decision is made

A process gets 4 KB pages only if, at `exec`, its address space is created with a 4 KB page shift. The chain:

1. `posix_spawnattr_set_4k_page_size_np(&attr)` sets `psa_4k` (`libsyscall .../posix_spawn.c:2653`; available since macOS 26.0 per `spawn.h:165`). Wine's loader does exactly this with `POSIX_SPAWN_SETEXEC` to re-exec itself.
2. `load_machfile()` sees `psa_4k`, sets `PMAP_CREATE_FORCE_4K_PAGES`, and sets `deferred_4k_check = true` (`bsd/kern/mach_loader.c:779-790`).
3. The map is built with `FOURK_PAGE_SHIFT` (`mach_loader.c:810-815`).
4. **The gate** (`mach_loader.c:990-1023`):

```c
if (deferred_4k_check &&
    !check_ent("com.apple.private.4k-pages") &&
    !ml_satisfies_x86_64_requirements(check_ent)) {
    bool fatal_mode = fourk_fatal_mode_enabled();
    ...
    if (fatal_mode) {
        imgp->ip_free_map = map;
        return LOAD_BADMACHO;   // exec fails with EBADMACHO (88)
    }
}
```

`check_ent` is `IOVnodeHasEntitlement(...)`, which reads the entitlement from the binary's code signature.

**`fourk_fatal_mode_enabled()` is `true` on any release build** (`mach_loader.c:701-721`): the non-fatal telemetry branch is `#if DEVELOPMENT || DEBUG` only. So on a shipping kernel the gate is hard: no entitlement, no 4 KB process.

### A.2 What satisfies the gate

Two entitlements open it:

- **`com.apple.private.4k-pages`** — an Apple-private entitlement. No developer account of any tier can get a profile for it. Reachable only with AMFI disabled (A.4).
- **`ml_satisfies_x86_64_requirements(check_ent)`** — this is the public cross-architecture path. The open-source stub (`osfmk/arm64/x86_64_compat.c:43`) just returns `false`, but the **shipping kernel's real implementation** does the entitlement check. Disassembly of `_ml_satisfies_x86_64_requirements` in `kernel.release.t6050`:

```asm
; x0 = check_ent block
ldr   x8, [x2, #0x10]! ; block invoke ptr
adrp  x1, ...0x54f     ; "com.apple.developer.cross-architecture-support"
blraa x8, x2           ; check_ent("com.apple.developer.cross-architecture-support")
tbz   w0, #0, +0x48    ; if false, try the other
mov   w0, #1 ; retab   ; -> true
...
ldr   x16, [x19, #0x10]
adrp  x1, ...0x57e     ; "com.apple.developer.cross-architecture-support-unmanaged"
braa  x16, x2          ; tail-call check_ent("...-unmanaged")
```

I resolved both string addresses out of the Mach-O `__TEXT` segment to confirm them: `0x…54f` = `com.apple.developer.cross-architecture-support`, `0x…57e` = `com.apple.developer.cross-architecture-support-unmanaged`. So the function is literally:

```c
return check_ent("com.apple.developer.cross-architecture-support")
    || check_ent("com.apple.developer.cross-architecture-support-unmanaged");
```

The same function also grants the "soft PAGEZERO" (1-page hard zero plus a soft remainder) at `mach_loader.c:1082` and `:2608`, and the custom-x18 ABI at `machine_task.c:335`. The three Wine features (4 KB pages, small PAGEZERO, x18) are gated by the same entitlement pair.

### A.3 The two failure modes, observed live

On this machine (SIP on, no boot-args), with the probe at `/tmp/research/probe4k/`:

| Signing | Result | Cause |
|---|---|---|
| Ad-hoc, **no** entitlements | Parent runs; `getpagesize()` = 16384; `mprotect` of a single 4 KB page returns -1; `posix_spawn(4k)` returns **88 (EBADMACHO)** | The kernel gate A.1 fails `fatal_mode` and returns `LOAD_BADMACHO` for the child |
| Ad-hoc, `com.apple.private.4k-pages` | Process **SIGKILLed at launch (137)** | AMFI kills a process that claims a restricted entitlement with no authorizing provisioning profile and no Apple anchor |
| Ad-hoc, `com.apple.developer.cross-architecture-support-unmanaged` | Process **SIGKILLed at launch (137)** | Same AMFI kill |

So there are **two independent gates**, and a bypass must clear both:

1. **AMFI** kills the process at launch if it carries a restricted entitlement it isn't authorized for (this is why even the parent, which never asks for 4 KB for itself, dies once it merely *carries* the entitlement string).
2. **The kernel 4K gate** refuses the `exec` (`EBADMACHO`) unless the entitlement is present and readable.

A legitimate provisioning profile clears both at once. Every unofficial route has to defeat AMFI first, after which the kernel gate reads the ad-hoc entitlement and passes.

### A.4 Unofficial bypasses, ranked

**1. The "unmanaged" free-account route (semi-official, closest to what the question asked).**

`com.apple.developer.cross-architecture-support-unmanaged` is Apple's free-tier ("unmanaged") twin of the paid entitlement. It does **not** need Apple Developer Program (paid) membership. But it is not account-free:

- it needs a free Apple ID / Personal Team;
- it needs a **provisioning profile** that authorizes the entitlement and lists the Mac's provisioning UDID, embedded in the `.app`;
- Personal Team profiles expire in about 7 days, so the app stops launching weekly until re-signed;
- it is bound to the registered device, so it can't be distributed to other users.

And as of December 2026 it may not even be obtainable: multiple developers report the "Cross-architecture Compatibility Framework" capability is **not exposed** in the free Personal Team portal ([Apple forum thread](https://developer.apple.com/forums/tags/entitlements?page=3), [Wine-devel Sep 2026](https://list.winehq.org/hyperkitty/list/wine-devel%40list.winehq.org/message/EYMEAE4QQE2CR4OBITUENL3LB67ECDLU/)), and Brendan Shanks (the Wine author who surfaced the entitlement) could not confirm free-account access. RPCS3's own maintainer notes the project "can't use the other entitlement as we're not part of the ADP" and is watching the unmanaged one ([#19881](https://github.com/RPCS3/rpcs3/issues/19881)).

Verdict: viable for your *own dev machine* if the capability ever appears for free teams, with weekly re-signing. Not shippable, because each user would need their own Apple ID, their device registered, and a weekly re-sign. This is the "unmanaged alternative" from the prompt: real, but per-device, expiring, currently possibly unavailable, and non-distributable.

**2. SIP off + `amfi_get_out_of_my_way=1` (the full bypass).**

This is the route Shanks called out ("disabling SIP and setting kernel boot args"). Confirmed mechanism:

1. Reboot to recoveryOS, `csrutil disable`.
2. Back in macOS, `sudo nvram boot-args=amfi_get_out_of_my_way=0x1` (on Apple silicon the boot-arg can only be set after SIP is disabled; [apfs issue #2](https://github.com/ahl/apfs/issues/2) documents the recovery → disable → reboot → set-boot-arg → reboot dance on macOS 26/27).
3. Reboot.
4. Ad-hoc sign with `com.apple.private.4k-pages` (simplest: it's the direct kernel gate and needs no cross-arch anything): `codesign -f -s - --entitlements p4k.plist your.app`.
5. Re-exec with `posix_spawnattr_set_4k_page_size_np` + `POSIX_SPAWN_SETEXEC`.

With AMFI's entitlement validation off, the ad-hoc entitlement is honoured, so gate 1 is gone and gate 2 reads the entitlement and passes. `amfi_get_out_of_my_way=1` disables entitlement checking **system-wide** ([threedots.ovh](https://threedots.ovh/blog/2021/02/things-to-not-do-on-apple-oses-disabling-amfi/)): any process can then claim any entitlement, including ones that read the keychain or sniff the network. Whole-machine security downgrade, dev box only, never for users.

**3. Selective AMFI relaxation (less bad than #2, same shippability).**

Instead of disabling AMFI globally, allow one binary's cdhash to carry restricted entitlements:

- **[`osy/AMFIExemption`](https://github.com/osy/AMFIExemption)** — a Lilu KEXT with an allowlist of entitlement prefixes; the app still self- or ad-hoc-signs the entitlement. Needs SIP relaxed enough to load a third-party kext.
- **[`Lakr233/amfi-allow`](https://github.com/Lakr233/amfi-allow)** — writes a per-cdhash allowlist into `/Library/Preferences/com.apple.security.coderequirements.plist`, which AMFI itself honours when `csrutil enable --without debug` is set. No instruction patching. Tested on macOS 26/27. Still needs root and SIP-debug off.

Both are narrower than `amfi_get_out_of_my_way`, but still require weakening SIP, so still per-machine and non-distributable.

**4. Rosetta x86_64 helper (no entitlement, but architecturally useless here).**

An x86_64 binary runs under Rosetta 2 with 4 KB pages automatically and needs **no entitlement** — Rosetta sets `PMAP_CREATE_ROSETTA` and the x86 cputype forces 4 KB ([WWDC20 10214](https://developer.apple.com/videos/play/wwdc2020/10214/), [Chromium page-size change](https://chromium.googlesource.com/chromium/src/+/4ebd0722856c86d339a13242bb2f5de77466895a)). But:

- a Rosetta process **cannot execute ARM64 instructions at all** (the cputype is checked at exec; the two properties are the same switch). So the fast ARM64 PPU/SPU JIT can't run there.
- page-size granularity for a shared region is governed by **each process's own map**: a 4 KB Rosetta process can `mprotect` at 4 KB on memory *it* owns, but an ARM64 process mapping the same object still sees 16 KB granularity ([dotnet/runtime #62764](https://github.com/dotnet/runtime/commit/4312756f6d41572072d7995ec18512cd357916dc) had to handle exactly this). The write fault has to be taken **in** the 4 KB process.

So to get 4 KB write-tracking you'd have to run the guest CPU (the threads that write guest memory) inside the Rosetta helper — i.e. emulate Cell by running an x86 build of the PPU/SPU JIT under Rosetta, double emulation. That is far slower than the ARM64 JIT it replaces. Architecturally possible, performance-prohibitive. Not worth pursuing.

**5. Patching `amfid` or the kernel at runtime (don't).**

The classic `amfid` breakpoint/`ldrb`-patch leaves a dirty unsigned page that the code-signing monitor kills when `vm.cs_system_enforcement=1` (read-only at runtime on recent macOS). Dead end without deeper SIP teardown, and firmly outside anything shippable.

### A.5 Bottom line for RPCS3 and this fork

- There is **no** way to ship 4 KB pages to users who run an unsigned, ad-hoc build with no Apple account. Every route needs either a provisioning profile (per-device, expiring) or a machine with SIP/AMFI weakened.
- The "unmanaged" entitlement the prompt referenced is the least-bad *developer* path: no paid membership, but a free Apple ID, a per-device profile, weekly renewal, and it may not currently be exposed in the portal. It is not a distribution path.
- Therefore the design conclusion stands: **software dirty tracking is the only viable mechanism for this fork.** That is the sub-page guard (`ppu_subpage_guard`, off by default today) plus the write-fault stub series (MS-5), and §2.2 of the rearchitecture doc. 4 KB mode stays an optional, documented, dev-only toggle for *your* measurement machine (where route 1 or 2 is acceptable), so you can compare the sub-page guard against a real 4 KB baseline and quantify the overhead for the paper (MS-9).
- Concretely, if you want the 4 KB baseline on your own M5 Pro or the Neo: use route 2 on a scratch boot (SIP off, `amfi_get_out_of_my_way=1`), ad-hoc sign RPCS3 with `com.apple.private.4k-pages`, and add a `posix_spawnattr_set_4k_page_size_np` + `SETEXEC` re-exec at `main()` guarded by `sysconf(_SC_PAGESIZE) != 4096` (the same shape as Wine's `loader/main.c`, [MR 12716](https://list.winehq.org/hyperkitty/list/wine-gitlab%40list.winehq.org/thread/ITJPD4BDKISFU2XRH4DG3RDYEA6YTW5P/)). Guard against a re-exec loop: if the page size is still 16 KB after the spawn, set an env flag and give up, because `set_4k_page_size_np` returns 0 even when the entitlement is missing (the failure only shows up as the EBADMACHO from the spawn, or the SIGKILL).

### A.6 Sources

- Kernel source: `xnu-12377.121.6` — `bsd/kern/mach_loader.c:700-1024, 1060-1090, 2595-2625`, `bsd/kern/kern_exec.c:7003-7005, 7277-7289`, `osfmk/arm64/x86_64_compat.{c,h}`, `osfmk/arm64/machine_task.c:320-350`, `libsyscall/.../posix_spawn.c:2653`, `bsd/sys/spawn.h:68-69`, `bsd/sys/spawn_internal.h:239`.
- Shipping kernel: `/System/Library/Kernels/kernel.release.t6050` (macOS 27.2.1) — disassembly of `_ml_satisfies_x86_64_requirements` at `0xfffffe000758962c`; entitlement strings resolved from `__TEXT`.
- Live probes (M5 Pro, macOS 27.2.1): `/tmp/research/probe4k/probe.c` and the `N.app` (no entitlement → EBADMACHO 88), `P.app` (`com.apple.private.4k-pages` ad-hoc → SIGKILL 137), `U.app` (`-unmanaged` ad-hoc → SIGKILL 137) bundles.
- Wine: `loader/main.c` 4 KB re-exec ([MR 12716](https://list.winehq.org/hyperkitty/list/wine-gitlab%40list.winehq.org/thread/ITJPD4BDKISFU2XRH4DG3RDYEA6YTW5P/)), [Wine-devel announcement](https://list.winehq.org/hyperkitty/list/wine-devel@list.winehq.org/thread/CKG5CEN2BE5VRXZ7O7NX4YUSBH3247WH/), the macOS 27 requirement commit.
- Bypass tooling: [`osy/AMFIExemption`](https://github.com/osy/AMFIExemption), [`Lakr233/amfi-allow`](https://github.com/Lakr233/amfi-allow), [apfs issue #2](https://github.com/ahl/apfs/issues/2) (boot-arg procedure on macOS 26/27).
- Rosetta page size: [WWDC20 10214](https://developer.apple.com/videos/play/wwdc2020/10214/), [Chromium](https://chromium.googlesource.com/chromium/src/+/4ebd0722856c86d339a13242bb2f5de77466895a), [dotnet/runtime #62764](https://github.com/dotnet/runtime/commit/4312756f6d41572072d7995ec18512cd357916dc).
- RPCS3 context: [#19881](https://github.com/RPCS3/rpcs3/issues/19881) (page-fault notifications; maintainer stance on the entitlement).

---

## Appendix B: Portability across Apple Silicon (M1–M5, A-series)

The backend is gated on Metal 4 and the macOS 27 floor, but it must run well on every Apple Silicon GPU that satisfies those, not only the A18 Pro dev target ("the Neo") and the M5 Pro dev host. This appendix is the audit of what adapts to the machine and what is tuned to one.

### B.1 What already adapts correctly (no action)

- **Memory budget** is derived from `recommendedMaxWorkingSetSize()`, never a constant, with pressure thresholds scaled by resolution: `device::memory_load_severity` (`MTLDevice.cpp:1162`) and `device::can_allocate` → `allocation_fits_working_set` (`:1230`). An 8 GB Neo, a 16 GB M1 and a 128 GB M-Max each get a correct budget.
- **Core-count decisions are probed**, not assumed: `device::performance_core_count()` reads `sysctlbyname("hw.perflevel0.physicalcpu")` (`MTLDevice.cpp:219`). It gates `setShouldMaximizeConcurrentCompilation(true)` to P-cores > 2 (`:470`) and caps link workers to 2 only on P-cores ≤ 2 (`MTLGSRender.cpp:488`); a user setting overrides both.
- **Compile-pool size** follows the device's `maximumConcurrentCompilationTaskCount()` (`MTLGSRender.cpp:479`).
- **GPU-family features are probed, not assumed.** Native depth-bounds is used only from `GPUFamilyApple10` (M5/A19) and emulated below — "probed and not assumed" (`MTLEncoderState.cpp:134`, `MTLDevice.cpp:625`). Metal 4 itself is gated on `supportsFamily(GPUFamilyMetal4)` with a clean bail (`MTLDevice.cpp:458`); that family covers Apple7+ (M1/A14 and up), so all M-series are in scope.
- **Residency** calls `requestResidency` unconditionally (`MTLResourceManager.cpp:592`, `MTLPresenter.cpp:79`), which is required on the A18 and a cheap no-op where `commit()` already implies it (M5). Correct everywhere.

### B.2 Cleared concerns (false alarms)

- **The macOS 26-vs-27 gate is not machine-specific.** The floor is 27 because the macOS 26 MTL4 compiler is broken (`MTLAvailability.h:8`), which is true on every Apple Silicon machine. It is a correctness floor, not tuning.
- **The "5.001 s" A18 figure** at `MTLCommandRecorder.cpp:5260` is only a comment explaining why a wait-timeout-vs-hang heuristic exists. The classification uses the wait record (did the event reach its value), not a time threshold, so it is robust across GPUs.

### B.3 Genuinely machine-tuned (tracked as defects)

- **L-11** — `plan_tiles` (`MTLDrawStages.h:118`) sizes interpreter tiles to the A18's ~100 ms per-draw watchdog via a fixed 512K-fragment budget and a 4×4 cap. The only spot where a measured A18 value is baked into a path every machine runs. Interim fix in L-11; real fix is MS-3 feeding `max_steps`.
- **L-12** — fixed heap-block and ring sizes (`MTLResourceManager.h:21`, `MTLCommandRecorder.cpp:4308`, `MTLConstants.h:529`, `MTLTextureCache.h:442`) are tuned to 8 GB and don't scale up, leaving large machines under-provisioned. Not a correctness bug; scale by a device memory tier (fix in L-12, natural home in MS-4's ledger).

### B.4 Forward constraint for the moonshots

- **MS-5 must not hardcode the E-core count.** The shipped code probes P-cores via `hw.perflevel0.physicalcpu`; the SPU executor's worker pool must size off `hw.perflevel1.physicalcpu` (E-cores), which varies widely: M1 = 4E, M1 Pro/Max = 2E, M3 Max = 4E, A18 = 4E. See Appendix D.3.
- **MS-3's `max_steps`** replaces both the fixed interpreter step caps and L-11's pixel budget with a per-program, device-independent bound. See Appendix C.

---

## Appendix C: MS-3 implementation design — the terminating-by-construction shader interpreter

This is the implementation-ready form of §8/§8A MS-3, grounded in the real RSX microcode layout. The goal: move shader termination from runtime step caps (which keep needing fixes — B-2, B-3, H-1, M-9, L-11) to a bound **proved on the CPU** when a program is first seen, so the GPU interpreter runs with no address or step guards.

### C.1 The two instruction sets, from the headers

**Vertex programs** (`RSXVertexProgram.h`) are 128-bit instructions, four `u32` words decoded through `D0`–`D3` unions. Each slot carries one scalar op (`sca_opcode`, `D1.sca_opcode`) and one vector op (`vec_opcode`, `D1.vec_opcode`). The control-flow scalar ops are the whole bounding problem:

- `RSX_SCA_OPCODE_BRA` (0x08) branch, `BRI` (0x09) branch-if-CC, `BRB` (0x11) branch-if-bool-constant.
- `RSX_SCA_OPCODE_CAL` (0x0a) call, `CLI` (0x0b) call-if-CC, `CLB` (0x12) call-if-bool, `RET` (0x0c) return.
- `RSX_SCA_OPCODE_PSH` (0x13) / `POP` (0x14) address-stack push/pop.
- Branch targets come from the instruction-address fields split across `D0.iaddrh2`, `D2.iaddrh`, `D3.iaddrl` (see the `iaddr*` bitfields) and the bool-branch index from `D3.branch_index` / `D3.brb_cond_true`. `D3.end` marks the last instruction.
- The struct already carries `std::set<u32> jump_table` and `bit_set<...> instruction_mask` and an `entry` — the frontend already enumerates reachable instructions, which the validator reuses.

Vertex loops are *not* a structured opcode; they are backward conditional branches (`BRI`/`BRB` to an earlier `iaddr`) plus the CC/address registers. So a vertex bound is a general control-flow-graph problem, not a trip-count read.

**Fragment programs** (`RSXFragmentProgram.h`) have structured control flow: `RSX_FP_OPCODE_LOOP`, `REP`, `RET`, `CAL`, `IFE`, `BRK`. The loop/rep instruction carries the trip count directly — `rep_count : 8`, `init_counter : 8`, `increment : 8` (the bitfields at `RSXFragmentProgram.h:122-129`). So a fragment bound is a read of the trip counts, nested, exactly as `FragmentProgramDecompiler` already walks them (`m_loop_count`, the `EdgeType::LOOP`/`ENDLOOP` handling at `FragmentProgramDecompiler.cpp:1517-1530`). Nested loops with an indexed load are already detected and warned (`:730-742`).

### C.2 Component: the CPU validator

A new `rsx::shader_bound` pass, called once per program at first sight (where `RSXVertexProgram`/`RSXFragmentProgram` are built, beside the existing decompiler invocation). It produces:

```cpp
struct shader_bound
{
    bool  terminates = false;  // false => reject, fall back to compiled path
    u32   max_steps  = 0;      // proven upper bound on interpreted instruction issues
    // compact validated form consumed by the interpreter / emitter (C.4)
    std::vector<bound_inst> code;
};
```

**Fragment bound (easy, exact).** Walk the block graph the decompiler already builds. For each `LOOP`/`REP`, read `rep_count` (times `init_counter`/`increment` for `LOOP`). `max_steps = Σ over blocks (block_length × Π enclosing trip counts)`. `CAL`/`RET` are a bounded call depth (NV40 has a 4-deep call stack); reject recursion. `BRK` only shortens a loop, so it never raises the bound. This is a few hundred lines and reuses the existing CFG.

**Vertex bound (the research piece).** The CFG has arbitrary back-edges, so a trip count isn't given. Three tiers, in order of effort:

1. **Structural reducibility + constant trip counts.** Build the CFG from `jump_table`/`instruction_mask`. Identify natural loops (back-edge to a dominator). A loop is bounded iff its exit condition is a CC/bool register whose controlling value is a *program constant* or an address register with a constant `ARL` init and constant step — exactly the DX9-HLSL compile pattern `cgc` emits for `for` loops, so almost all real vertex loops fit. Compute the trip count from those constants; bound = Σ(block length × Π trip counts) as for fragments.
2. **Irreducible or data-dependent loops → reject to the compiled path.** If a back-edge's condition isn't statically bounded, mark `terminates = false`. The program then takes the normal compiled pipeline (which has its own GPU time bound), not the interpreter. This is safe and conservative: the interpreter only ever runs provably-terminating programs.
3. **(Optional, later) symbolic bound** for the few loops whose count is a simple affine function of a constant. Only if tier 1 rejects programs real games use — measure first.

**Rejection is not failure.** The interpreter is the *fast-compile* path; a rejected program still renders through the compiled path. So the validator's only hard requirement is soundness: never claim a non-terminating program terminates.

### C.3 Component: the guard-free interpreter

Today the interpreter emits runtime guards: `MTL_INTERPRETER_MAX_STEPS 4096u` (`MTLShaderInterpreter.cpp:308`) and the vertex `4352u` cap (H-1, currently dead). Once C.2 proves a bound:

1. The CPU uploads the validated bytecode plus `max_steps` with the program constants (a new field in the interpreter's uniform block).
2. The interpreter loop drops the `++steps > CAP` guard and the branch-target range check entirely on this path, because the CPU proved both. It keeps a single `assert`-style debug-only guard behind `#ifndef NDEBUG` for development, never in release.
3. `max_steps` feeds **M-9/L-11** `plan_tiles` as `cost_per_fragment`, so tiling is driven by the program's real cost and is device-independent (closes the last A18-tuned constant).

This is the step that removes the whole class of "interpreter hang" mitigations.

### C.4 Component: direct MSL emission (bigger, flag-gated)

The compiled path today is GLSL → SPIR-V (glslang) → MSL (SPIRV-Cross) → Metal. From the validated form, emit MSL directly:

1. Lower each `bound_inst` to an MSL statement using the same ALU mapping the existing `VertexProgramDecompiler`/`FragmentProgramDecompiler` already implement (reuse their per-opcode emitters; only the control-flow and the IR source change).
2. Structured fragment loops map to MSL `for`; validated vertex loops map to `for` with the computed trip count; rejected programs never reach here.
3. Ship behind a flag with glslang as the shadow path, compared pixel-equal on the MS-6 replay suite before it becomes default. This removes the retained shader text (B-14), the regeneration race (M-2) and two large dependencies from the hot compile path.
4. AIR emission (step 5 in §8) stays gated on a measurement: only if MSL front-end time exceeds ~10% of compile time.

### C.5 Phasing, risk, acceptance

| Phase | Scope | Risk | Gate to next |
|---|---|---|---|
| C-a | Fragment validator + `max_steps`, feed `plan_tiles` | low (reuses CFG) | bound matches a brute-force count on a corpus |
| C-b | Guard-free interpreter on validated programs | low | replay pixel-equal; no runtime cap on this path |
| C-c | Vertex validator tiers 1–2 | medium (CFG analysis) | reject-rate on a game corpus is low; zero false "terminates" |
| C-d | Direct MSL emission (flag) | high (surface) | replay pixel-equal vs glslang across corpus |

**Acceptance (whole feature).** A looping vertex program renders with no runtime guard; the interpreter source carries no step-cap constant on the validated path; `plan_tiles` depends only on `max_steps`, not pixels; the vertex validator never certifies a non-terminating program (fuzz it).

**Novelty.** A bounded interpreter over a pipeline *with* loops and branches, bounded by a CPU-computed static step count, is past the known art (Dolphin's ubershaders have no loops to bound). This is the piece worth writing up (MS-9).

---

## Appendix D: MS-5 implementation design — the cooperative SPU executor

This is the implementation-ready form of §8/§8A MS-5's SPU half, grounded in the real SPU thread and channel model. It lives on the `cpu-native` branch behind the master switch, and is gated on measurement (D.5) before it's worth building.

### D.1 The current model, from the code

Each SPU context is its own OS thread: `named_thread<spu_thread>`, run through `spu_thread::cpu_task()` (`SPUThread.cpp:1493`). When a context stalls on a channel it does **not** yield to other SPUs — it spins then futex-waits on its own thread:

- Channel reads block in `spu_channel::pop_wait` / `spu_channel_4_t::pop_wait` (`SPUThread.h:347, 429`), which ultimately park on `thread_ctrl::wait_on(state, old)` (e.g. `SPUThread.cpp:4544, 5818, 6334`).
- Mailbox and signal reads spin first: a ~500 µs busy-loop checking `state & cpu_flag::wait` and the PC (`:2056, :2132`) before parking, with an adaptive spin-vs-wait switch (`:4489`, `busy_waiting_switch`).
- Wakeups are `notify_one` on the channel's atomic (`SPUThread.h:273, 285, 340, 403`) or `thread_ctrl::notify`.

So on the Neo's 2P+4E, a SPURS workload with 6+ active SPU contexts has 6+ OS threads oversubscribing 6 cores, each spinning ~500 µs at every channel stall, and the scheduler migrates them across P/E cores. That is the busy-time and migration cost MS-5 targets. The channel stall points are the natural yield points: `RdInMbox` (`ch_in_mbox`), `RdSigNotify1/2` (`ch_snr1/2`), `RdEventStat`, `WrOutMbox` when full, and MFC tag/atomic waits.

### D.2 The design: M workers multiplex N contexts

Replace "one OS thread per SPU" with a cooperative scheduler: `N` guest SPU contexts run on `M` host worker threads (`M` = E-core count, D.3), each context yielding at channel stalls instead of parking a whole thread.

```cpp
namespace spu::coop
{
    enum class run_result { yielded_channel, yielded_timeslice, halted, faulted };

    struct context   // one per guest SPU; owns the spu_thread state, not an OS thread
    {
        spu_thread* spu;
        u32         ls_dirty_epoch;     // for MFC/DMA ordering
        run_result  last;
        // channel the context is blocked on, and the predicate to re-check:
        u32         wait_channel;       // SPU_RdInMbox, SPU_RdSigNotify1, ...
        std::function<bool()> ready;    // true when the channel can make progress
    };

    class scheduler
    {
    public:
        void admit(spu_thread&);        // group start: register a context
        void retire(spu_thread&);       // group stop
        // Called by a worker: run `ctx` until it yields, returns why.
        run_result run_slice(context& ctx, u64 step_budget);
        // A producer (PPU, RSX, another SPU) signalled a channel; wake any
        // context whose `ready` now holds and move it to the run queue.
        void on_channel_signal(spu_thread& target, u32 channel);
    private:
        // ready contexts, FIFO per worker with work-stealing; blocked contexts
        // indexed by (target, channel) for O(1) wake.
    };
}
```

**Yielding instead of parking.** The recompiled/interpreted SPU code already funnels channel reads through `pop_wait`. On the cooperative path, `pop_wait` on an empty channel returns a `yielded_channel` sentinel up to `run_slice` (via the context's `wait_channel`/`ready`) rather than calling `thread_ctrl::wait_on`. The worker then picks the next ready context. No OS thread parks while another SPU has work.

**Waking.** Today's `notify_one` sites (`SPUThread.h:273` etc.) also call `scheduler::on_channel_signal(target, channel)` on the cooperative path, which re-tests the blocked context's `ready` and, if satisfied, moves it to a run queue. A worker parks (real futex) only when *no* context is ready — so the whole SPU subsystem uses at most `M` parked threads, not `N`.

**Timeslice.** `run_slice` also returns `yielded_timeslice` after `step_budget` instructions, so one hot SPU can't starve the others. The budget is large (e.g. 64K instructions) so overhead is amortised.

### D.3 Core-count and QoS (the portability constraint)

Per Appendix B.4, nothing is hardcoded:

- `M` = `sysctlbyname("hw.perflevel1.physicalcpu")` (E-cores), with a floor of 2 and a cap at the active-SPU count. On M1 (4E) `M`=4; on M1 Pro (2E) `M`=2; on the A18 (4E) `M`=4.
- Workers run at `QOS_CLASS_UTILITY` (`pthread_set_qos_class_self_np`), the same class the compile pool already uses (`MTLProgramPipeline.cpp:727`), so the OS schedules them onto E-cores and keeps the two P-cores for PPU and RSX at `USER_INTERACTIVE`/`USER_INITIATED`.
- Raw SPUs (`RawSPUThread`) and isolated/SPURS edge cases that assume a dedicated thread stay on the legacy one-thread-per-SPU path initially; the cooperative scheduler is opt-in per group and widened as it proves out.

### D.4 Correctness hazards and how the design handles them

- **MFC/DMA ordering.** DMA is already asynchronous with tag-group completion; the cooperative switch doesn't change MFC semantics because yields happen at channel boundaries, not mid-DMA. The `ls_dirty_epoch` is only for debug assertions.
- **Atomic reservations (`getllar`/`putllc`).** Reservations are per-context memory state, untouched by which worker runs the context. A yield between a reservation and its conditional store is already possible today (the thread can be descheduled), so the lost-reservation path already exists and is exercised.
- **Priority and yields to lv2.** `spu_thread` honours `cpu_flag::wait`/`check_state` and lv2 scheduling; the cooperative `run_slice` must call `check_state()` at each yield so suspend/stop/debugger still work — this is the same safe point the shipped code already crosses.
- **Determinism for replay (MS-6).** SPU scheduling is already non-deterministic across runs; the cooperative scheduler is no worse, and SPU output feeds RSX through the same channels, so MS-6's image comparison still holds.

### D.5 Measure first (the gate)

Build the instrumentation (MS-5 step 2) before the executor and decide from data:

- SPU busy time vs. stall time per context (extend the existing `spu_log.trace` at `SPUThread.cpp:4502`).
- P↔E migrations per SPU thread (sample `proc_pidinfo`/`thread_selfcounts`).
- Active-SPU concurrency histogram (how many contexts are runnable at once).

The executor is worth building only if the trace shows high oversubscription and migration under SPURS titles on the Neo. If SPU concurrency rarely exceeds core count, the win is small and PPU work (or leaving it alone) is the better use of time.

### D.6 Phasing and acceptance

| Phase | Scope | Gate |
|---|---|---|
| D-a | Instrumentation on the live model | trace shows oversubscription + migration on a SPURS title |
| D-b | Cooperative scheduler, opt-in for one non-isolated group type | that group's titles render pixel-equal on replay |
| D-c | Widen to SPURS groups; work-stealing | fewer migrations, lower SPU busy time on the Neo, no regressions |
| D-d | Tune `M`, timeslice, spin threshold per device tier | frame-time improvement on the Neo measured |

**Acceptance.** On a SPURS-heavy title on the Neo: at most `M` parked SPU worker threads instead of one per SPU; measurably fewer P↔E migrations and lower SPU busy time than the legacy model; identical output on the MS-6 replay suite; the legacy one-thread-per-SPU path still selectable and still correct.

**Novelty.** A cooperative SPU executor that yields at channel boundaries and sizes its worker pool to the asymmetric P/E topology is a scheduling design the desktop-oriented upstream has no reason to build; with D.5's measurements it is a candidate contribution (MS-9).

