# RPCS3 on Apple silicon: redesign options for the MacBook Neo (A18 Pro, 8 GB)

**Date:** 2026-12-09
**Target:** MacBook Neo: A18 Pro, 2 P-cores + 4 E-cores, 5-core Apple9 GPU, 8 GB LPDDR5X at 60 GB/s, fanless, macOS 27.
**Dev host for the probes:** M5 Pro, macOS 27.2.1 (26B131).
**Inputs:**
- RPCS3 `metal4-dev` at `9c374a2db` and upstream `b42e424bf`.
- Six projects cloned into `/tmp/research`: Wine, Mesa (KosmicKrisp), DXMT, MetalSharp-Wine, MoltenVK, muvm. FEX was cloned but not analysed.
- Their commits, issues and PRs/MRs.
- Apple and XNU sources, Cell architecture docs.
- Three standalone probes I ran in `/tmp/research/probe4k`.

Labels:
- **MEASURED:** I ran it today.
- **SOURCE:** read in code, commits or official docs.
- **ESTIMATE:** a judgement.
- **HYPOTHESIS:** needs an experiment before anyone builds on it.

---

## 0. Answer in one page

Yes, there are a few structural changes that matter much more on Apple silicon than the incremental fixes in REVIEW-VIII. In order of value per effort for the Neo:

1. **Run RPCS3 as a 4 KiB-page process (new in macOS 26.5).** Apple's restricted `com.apple.developer.cross-architecture-support` entitlement lets a process re-exec itself with 4 KiB pages and still run native arm64 code. Wine did exactly this in November 2026 (`a5c374e572`). PS3 memory semantics, RSX write tracking and the texture cache are all 4 KiB-shaped. On 16 KiB pages RPCS3 pays in false write faults, partial-page bookkeeping, a class of 16K-only deadlocks ([#19610](https://github.com/RPCS3/rpcs3/issues/19610)), decommit races ([#20111](https://github.com/RPCS3/rpcs3/pull/20111)) and up to 4× more resident memory in sparse tables. That memory matters on 8 GB. It's about 50 lines of code plus a signing pipeline. Without the entitlement the exec fails: MEASURED on this Mac, `posix_spawn` returns `EBADMACHO`. **Not possible for upstream RPCS3** (ad-hoc signing, no developer account; see §2.1). That makes item 2 the realistic path.
2. **Stop paying for write faults where software can track writes.** MEASURED today: a write-fault round trip costs **5.5 µs median on a P-core and 11 µs on an E-core**, plus 1–2 µs per `mprotect`. 1,000 faults in a 33 ms frame burn 5–11 ms. SPU DMA and RSX DMA are already software paths and can mark dirty pages directly. Only PPU stores would need a JIT-emitted check, about 2 instructions per store. Measure faults per frame in Demon's Souls first.
3. **Compile RSX shaders straight to AIR (Metal's LLVM IR) instead of MSL text.** DXMT and MetalSharp measured the MSL front-end at **10–35× slower** than direct conversion: 1.72 s vs 0.05–0.09 s for a large shader. RPCS3 already embeds LLVM. This is the biggest cold-cache stutter win, and it also cuts memory: KosmicKrisp found 21.5 GB of shader *text* resident in one game.
4. **Use the zero-copy guest window for more than readbacks.** Our backend already imports all 4 GiB of guest memory as one no-copy `MTLBuffer` (G-21 in `MTLDevice.cpp:~1060`). Vertex, index and constant data, and linear textures, can be read in place instead of copied through the upload ring. Each copy costs bandwidth on a 60 GB/s bus shared by CPU and GPU.
5. **A CPU model sized for 2 fast cores.** The PS3 has 1 PPE with 2 hardware threads and 6 usable SPEs. RPCS3 runs each SPU as its own host thread, plus PPU threads, RSX, the RSX offloader, audio and LLVM workers, on 6 cores of which only 2 are fast. The redesign:
   - keep the critical path (PPU main, RSX, the hottest SPU) on P-cores;
   - run the other SPUs as cooperatively scheduled contexts on the E-cores;
   - replace spin and yield waits with event-driven waits.

   This is the biggest rewrite and the least certain. Prototype it after items 1–4.
6. **Memory as a first-class budget on 8 GB.** Cap Metal allocations below `recommendedMaxWorkingSetSize`; KosmicKrisp hit **kernel panics** when Metal ran out of device memory (`0db4e290a0a`). Gate LLVM compile concurrency on memory pressure, free shader text after compile, and make clean texture copies purgeable.
7. **TBDR-aware RSX rendering:**
   - stitch consecutive passes that load and store the same targets (KosmicKrisp !46515);
   - use framebuffer fetch for feedback loops and RSX blend/logic modes;
   - present on its own queue (KosmicKrisp !45568, −7% frame time);
   - render at 1× and upscale with MetalFX spatial on the Neo's 5-core GPU.

Not recommended now:

- **Running the JIT inside a Hypervisor.framework VM.** macOS 26 added 4 KiB stage-2 granules, but the 4 KiB process mode gives the page size without a VM. Asahi measured about 20% overhead for its VM route.
- **Hardware TSO for performance.** PowerPC and Cell are weakly ordered, so x86-style TSO buys nothing for speed. Its one use is as a debug switch that hides ordering bugs.

### Effort and payoff (ESTIMATE)

| # | Change | Neo payoff | Effort | Risk | Upstreamable? |
|---|---|---|---|---|---|
| 1 | 4 KiB-page process | High (correctness, memory, fewer faults) | S code + M signing | Distribution needs the entitlement | **No**: upstream signs ad hoc, and ad-hoc apps that claim the entitlement are killed (tested). Paid-team forks only |
| 2 | Software dirty tracking | Medium–High (depends on fault count) | M–L | PPU store overhead | Partly (SPU/RSX DMA marking first) |
| 3 | Direct AIR shaders | High for stutter and memory | L | AIR is undocumented and version-coupled | No (Metal backend only) |
| 4 | Zero-copy guest reads | Medium (bandwidth, memory) | M | Guest overwrites data before the GPU reads it | No |
| 5 | CPU threading model | Potentially highest on 2P+4E | XL | Timing-sensitive games | Long-term, with upstream buy-in |
| 6 | Memory budget manager | High on 8 GB (prevents swap and panics) | M | Low | Partly |
| 7 | TBDR render passes, MetalFX, present queue | Medium | M | Low–medium | No |

---

## 1. What we learned from other projects (SOURCE)

### 1.1 Wine (gitlab.winehq.org, cloned)

Brendan Shanks (CodeWeavers) landed the full macOS arm64 platform work in 2026:

| Commit | Date | What |
|---|---|---|
| `a5c374e572` | 2026-11-17 | "ntdll: On ARM64 macOS, exec the loader in 4k page mode": `posix_spawnattr_set_4k_page_size_np()` + `POSIX_SPAWN_SETEXEC` |
| `c76ef55eb5` | 2026-11-17 | Reserve the low 8 GB with PAGEZERO (new linker flag `-Wl,-x86_64_layout_emulation`, Xcode 26.4) |
| `e973273c0c` | 2026-11-17 | Sign with `com.apple.developer.cross-architecture-support` at build time |
| `3803d16659`, `8f5129a095` | 2026-07/10 | Wrap the loader in an `.app` with an embedded provisioning profile (required) |
| `f858e69b2c` | 2026-05-14 | "custom x18 ABI": `os_set_custom_x18_abi_enabled()` (macOS 26.5) makes x18 a normal register in app code |
| `4fd5fe153c` | 2026-11-13 | ARM64 Wine now requires macOS 27 |

From Brendan's wine-devel post (2026-08-07):

- macOS 26.5 adds 4K-page spawn, adjustable PAGEZERO and per-thread hardware TSO (`thread_set_x86_64_compat`, not inherited by new threads).
- All of them need `com.apple.developer.cross-architecture-support`, which paid accounts get. `...-unmanaged` is the free-account variant.
- The provisioning profile must sit in an `.app` bundle next to the binary.

MetalSharp-Wine adds that on macOS 27.2 release builds a standalone executable claiming the entitlement is killed at launch. The per-process page size is one byte in the VM map (`vm_map+0x2C`, per a Sep 2026 r/emulators reverse-engineering post). Unentitled processes only get 4K pages as x86_64 under Rosetta. That post's claim that arm64 and 4K are mutually exclusive is **wrong for entitled processes**: Wine's arm64 loader runs native arm64 code at 4K.

**MEASURED on this Mac:**
- An unentitled process: `posix_spawnattr_set_4k_page_size_np()` returns 0, but `posix_spawn` fails with errno 88, `EBADMACHO`.
- `mprotect` of a single 4 KiB page fails (`-1`).
- `getpagesize()` is 16384.

### 1.2 Mesa KosmicKrisp (cloned; 195 commits in `src/kosmickrisp` since June 2026)

**Status (Khronos, 2026-11-25):**
- Vulkan 1.4 conformant (Sep 2026) and the recommended Vulkan path on macOS 26+.
- MoltenVK is deprecated (it keeps working).
- Performance roughly tripled since 1.3 conformance and is now slightly ahead of MoltenVK on GFXBench Aztec.
- Officially supports the **A18 Pro (MacBook Neo)**.

Commits and MRs relevant to us:

| Item | Lesson for RPCS3 |
|---|---|
| `0db4e290a0a` "Avoid kernel panic due to out of device memory in Metal" | Cap allocations at 95% of `recommendedMaxWorkingSetSize`. On 8 GB this is a must |
| `8ede4ccb730` | The budget is the recommended working set, using standard logic |
| `0cd84d45c60` | Encode live at record time; replay only on resubmit. Submit stops paying encode cost |
| `d26e8493907` | Defer submit to encoder close, no speculative empty encoders, intra-encoder barriers when only compute is open |
| `2768560fc3f`, `e06eb32f0e6` | Barrier rework with explicit visibility (same direction as our C-1/C-5) |
| `68831ccfb65` | Framebuffer fetch; don't break render passes for barriers unless depth/stencil or MSAA |
| `7193e63ef56` | Dynamic store actions (Metal 4) |
| !46515 (open) | **Stitch consecutive load/store passes with suspend/resume encoders.** On TBDR each pass round-trips tile memory. Directly applicable to RSX surface switching |
| !45568 | **Separate present queue: −7% frame time**, because `waitForDrawable` blocks the app queue (tested with shadPS4) |
| `94295fda67e`, `4a1ee1bd329` | Host-pointer import: buffers yes, images only linear, no `MTLHeap` import |
| `371ed096596` | Multiple concurrent `MTL4Compiler` instances crash the driver; keep one per device |
| `bdc3a6afe1a` | Fast math for everything. #16920 then found that **fast math drops vertices that divide by zero (NaN)** |
| !46688 | MSL `NAN` literals are canonicalised, which breaks `0xffffffff` sentinels; emit bit patterns (same class as our C-25) |
| !46565 | **Apple compiler bug FB25499479**: `zext(shl i32 x, c)` used as an address keeps the shifted-out bits, so loads return 0 and stores are dropped silently |
| #16923 | GPU hang on macOS 27 when a shader reads a never-written private array |
| #16924 | **GPU hang on M4 / macOS 27 from a `while (true)` loop.** The same failure class as our ST-2 interpreter bound |
| `c711e118b13` | Memory-model workaround for M3+ on macOS 26 |
| `5ecabeae837`, `55e128478ec` | Native depth bounds only on M5+; elsewhere it is faked (we mirror on Apple9) |
| #16987 | 21.5 GB of shader text resident (kept for the pipeline's whole life, copied twice, oversized buffers) |
| #16580 | Restarting a render pass for every unrolled draw made one game 4× slower |

RPCS3-related Mesa issues are all on other drivers (Turnip, PanVK, radeonsi). [mesa#16686](https://gitlab.freedesktop.org/mesa/mesa/-/issues/16686) is Adreno hanging on RPCS3's shader interpreter, which matches RPCS3 [#19925](https://github.com/RPCS3/rpcs3/issues/19925).

### 1.3 DXMT (cloned)

- **v0.80** (Apr 2026): `MTLFence`-based sync, intra-pass barriers, timestamp queries. The license changes from MIT to LGPL after v0.80, so v0.80 is the last MIT release.
- **`src/airconv`:** converts DXBC/DXIL straight to AIR (`air64-apple-macosx15.0.0`) with its own `MetallibWriter`, then `newLibraryWithData`. **No MSL text step.**
- **#161:** on Tahoe, Metal is extremely slow (1.2 s stalls) on memory Wine maps `VPROT_EXEC`. Lesson: **never let GPU-visible memory be executable.** RPCS3's guest window is RW-only, and its exec map is separate; keep it that way.
- **#260 and #204** (ring allocator growth, quadratic constant-buffer updates): the same failure shapes as our upload-ring items (M-1, D-5).
- Placed buffers must lie in one VM region. This matches Apple's `bytesNoCopy` rule.

### 1.4 MetalSharp-Wine (cloned)

- Ships Wine 12 as native arm64 with FEX, Mullion (a DXMT fork) and WineMetalGL.
- Runs **every process with 4K pages** in the signed bundle. Without the entitlement the kernel kills a 4K exec.
- `METAL-SHADER-CONVERTER-PLAN.md`, God of War Ragnarök on M4:

| Measure | Value |
|---|---|
| Pipeline creation total | 977 s |
| Of which Metal compiles | 828 s (85%) |
| MSL source compiles | 5,184, 492 s total |
| Worst freeze | 28.4 s |
| Largest shader: MSL compile | 1.72 s |
| Same shader: direct converter (Apple's MSC or airconv) | 0.05–0.09 s |

  The back-end compile at pipeline creation remains in both cases.
- No hardware TSO; x86 memory ordering is emulated in software with LRCPC/LSE, with 0 violations.

### 1.5 MoltenVK (cloned)

Deprecated by Khronos in favour of KosmicKrisp. Recent fixes are residency of imported buffers and textures (`b805c266`, `a17d4d53`), subpass barriers, and Apple-specific discard and store scoping.

Open issues that touch RSX-style workloads:
- #2896: `precise` is slow.
- #2863: a shared pipeline cache serialises compiles across threads.
- #2882: out-of-bounds robust reads return other memory for sub-ranges.

### 1.6 Asahi Linux (progress report 7.3, Nov 2026; muvm cloned)

- FEX and Wine ARM64EC are mature.
- **muvm (a 4K-page microVM) costs about 20% performance** and has I/O and input limits.
- Asahi says macOS "has us completely licked" because XNU maps 4K per process.
- Google's P3S per-process page-size patches are experimental and not shipping.
- M3 GPU: first triangle only.

Lesson: the VM route for 4K pages is the expensive one, and macOS has the cheap one.

### 1.7 Rosetta 2 (Apple docs, Project Champollion, dougallj)

- Translates the whole text segment ahead of time, one-to-one, keeping x86 state canonical at instruction boundaries.
- Translation speed and code locality matter more than deep optimisation.
- Hardware TSO.
- macOS 27 is the last general Rosetta release; from macOS 28 it remains only for old games.

Lessons:
- RPCS3's PPU AOT precompile is already the Rosetta shape. Its weakness is LLVM's compile time and memory (§2.5).
- RPCS3's official arm64 builds don't depend on Rosetta, but anyone running the x86_64 build on Apple silicon will lose it after macOS 27.

### 1.8 D3DMetal / GPTK

Closed source. GPTK 3 added MetalFX-backed DLSS, sparse resources and frame interpolation. GPTK 4 adds full Metal 4 in the evaluation environment, command-line Metal tools and agent skills. Lesson for us: MetalFX spatial and temporal are the expected tools for low-end GPUs. Temporal needs motion vectors RSX doesn't provide, so the Neo gets **spatial**.

### 1.9 RPCS3 upstream stance (gh)

[#19369](https://github.com/RPCS3/rpcs3/issues/19369) asked about upstreaming ARMSX3's arm64 optimisations: NEON byte-swap, NEON primitive restart (6.8×), FIFO fast paths, arm64 wait-loop fixes, icache maintenance. Lead dev kd-11 answered that RPCS3 is still in its "RE and hardware correctness phase" and is planning large rewrites, so optimisation PRs may be thrown out.

**Implication:**
- Big Apple-specific redesigns (items 3–5, 7) belong in our fork.
- Items 1, 2 (the DMA-marking part) and 6 are the ones with a realistic upstream path, because they are about correctness and robustness on 16K-page hosts.

---

## 2. Redesigns in detail

### 2.1 Run as a 4 KiB-page process

> **Not available to upstream RPCS3 (verified 2026-12-09).** RPCS3's macOS CI signs ad hoc (`.ci/deploy-mac.sh:69`, `codesign --deep -fs - RPCS3.app`) and the project has no Apple developer account. On macOS 27.2.1 an ad-hoc `.app` claiming `com.apple.developer.cross-architecture-support` is SIGKILLed at launch (exit 137), and `codesign` won't sign the `-unmanaged` variant ad hoc at all. Without the entitlement, `posix_spawn` with 4K returns `EBADMACHO`. What follows applies only to a fork distributed under its own paid team, or to developer machines with AMFI disabled. For upstream, use §2.2 and make write tracking 16 KiB-aware: fault once per host page, then mark all four guest pages dirty.

**Why it matters for RPCS3 specifically:**

- The guest page table is 4 KiB-granular (`vm::g_pages` has `0x100000000 / 4096` entries in `vm.cpp:94`). RSX texture and surface write tracking and ZCULL report pages assume 4 KiB.
- On 16 KiB host pages one host protection covers four guest pages. A store to page A faults for a texture on page B, and RPCS3 needs partial-page counters (REVIEW-VII U-9) and special cases.
- The 16K-only deadlock class: in [#19610](https://github.com/RPCS3/rpcs3/issues/19610), report pages share a host page with RSX labels.
- Sparse reservations commit 4× more per touch: the 8 GiB PPU exec table (`g_exec_addr`, `vm.cpp:2340`), the reservation tables and the stat map. On 8 GB this is real resident memory.
- Fewer faults overall (§2.2), because a write only faults on the page that is actually watched.

**What to build:**

1. At startup, if `vm_page_size != 4096` and the binary has the entitlement, re-exec self:

```cpp
#if defined(__APPLE__) && defined(ARCH_ARM64)
	if (getpagesize() != 4096 && !getenv("RPCS3_NO_4K"))
	{
		posix_spawnattr_t attr;
		posix_spawnattr_init(&attr);
		posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETEXEC);
		if (__builtin_available(macOS 26.5, *))
			posix_spawnattr_set_4k_page_size_np(&attr);
		posix_spawn(nullptr, exe_path, nullptr, &attr, argv, *_NSGetEnviron());
		// Only reached if the exec failed (no entitlement): continue on 16K pages.
		posix_spawnattr_destroy(&attr);
	}
#endif
```

   Put it at the very top of `main()` in `rpcs3/main.cpp`, before Qt, LLVM or any thread starts. Log the page size it ended up with.

2. Signing:
   - Create an App ID for `net.rpcs3.rpcs3` (or the fork's ID) with "Cross-Architecture Support".
   - Make a provisioning profile and embed it as `RPCS3.app/Contents/embedded.provisionprofile`.
   - Add `com.apple.developer.cross-architecture-support` to the existing entitlements (`allow-jit` and so on).
   - Follow Wine's `e973273c0c` and `3803d16659` for the makefile side.
3. Keep the 16K code paths. Unsigned and self-built copies stay on 16K, so the 16K fixes must stay correct.

**Verify (in order):**

| Step | What to check |
|---|---|
| a | The `/tmp/research/probe4k/probe` program, signed with the entitlement and profile in an `.app`, prints `child-4k getpagesize=4096`, `mprotect(4K) -> 0` and `MAP_JIT` succeeds |
| b | Metal works in the 4K process: device creation, a draw, `newBuffer(bytesNoCopy)` with 4K-aligned pointers (MetalSharp's D3D path already runs Metal in 4K processes) |
| c | RPCS3 boots Demon's Souls at 4K. Compare RSS after 10 minutes and faults per frame (§2.2) against 16K |
| d | Distribution: does a Developer ID–signed, notarised build with this entitlement launch on a **second** Mac that isn't a registered device? (an open question in the "pear" audit; Wine and CrossOver will answer it in practice) |

### 2.2 Software dirty tracking instead of write faults

**MEASURED** on the M5 Pro with `/tmp/research/probe4k/wfe_fault.c`:

| Operation | P-core p50 / p99 | E-core (background QoS) p50 / p99 |
|---|---|---|
| `mprotect(RO)` one page | 1.17 / 3.96 µs | 2.25 / 6.96 µs |
| Write fault, handler `mprotect(RW)`, retry | 5.46 / 10.88 µs | 11.08 / 23.96 µs |

Expect the Neo's E-cores to be slower than the M5 Pro's.

**Design:**

- **SPU DMA (MFC put), RSX DMA and blits** are emulated in software already. Make them mark a per-4K-page dirty byte map (`u8 g_dirty[1 << 20]`) and bump the page's write generation **instead of** relying on the host fault. This part is easy and needs no JIT change.
- **PPU stores:** emit `ldrb wT, [x_dirtymap, x_addr, lsr #12]` then `cbnz wT, slow` before stores whose target can't be proven unwatched. "Watched" pages have a non-zero byte, and the slow path records the write and clears the byte. Most stores go to stack and heap pages that are never watched; LLVM can drop the check when the address is r1-relative (stack).
- Keep `mprotect` only for pages the PPU writes rarely: a hybrid, picked per page by fault count.

**First measure:** count faults per frame in Demon's Souls on the Neo, both on 16K and on 4K. Add a counter in the signal handler (`Utilities/Thread.cpp`, the SIGSEGV/SIGBUS handler at `:2776`) and log it once per second. Under about 100/frame (≈1 ms), skip the PPU part.

### 2.3 Direct AIR shader compilation for RSX programs

**Today:** RSX ucode goes to GLSL-like MSL text, then the MSL front-end, then AIR, then the back-end at pipeline creation. Archives help warm runs, but cold runs and new areas stutter (the Demon's Souls spawn).

**Design:**

- Emit RSX fragment and vertex programs as LLVM IR with AIR intrinsics, using the LLVM RPCS3 already links for PPU/SPU.
- Write a metallib with a small writer (port DXMT v0.80's `metallib_writer.hpp` and AIR builder, which are MIT) and load it with `newLibraryWithData`.
- Keep MSL as the fallback and as the reference for differential testing: render both paths and compare images in a debug mode.

**Expected:** 10–35× faster front-end compile, from the DXMT and MetalSharp numbers above. Less resident text, too: free the MSL string after compile, which is a small change even without AIR.

**Risk:** AIR is undocumented and changes with OS versions. DXMT tracks it (`air64-apple-macosx15.0.0`). Pin the AIR version per OS and fall back to MSL if `newLibraryWithData` fails.

**Measure first:**
- Log per-pipeline MSL compile time and count on a cold Demon's Souls boot on the Neo.
- If cold-boot compile time is under about 10 s in total, defer this.

### 2.4 Read guest memory in place (zero-copy)

**Today:**
- The backend already imports the guest address space as one no-copy `MTLBuffer` (`MTLDevice.cpp:~1068-1090`, G-21: the mirror is made RW for the GPU).
- Most vertex, index and constant data still goes through the upload ring (memcpy into shared buffers), and textures are decoded into private textures.

**Design:**

- **Vertex and index data:** bind the guest window with an offset and fetch with byte-swap in the vertex shader. RPCS3 already decodes vertex attributes in shaders, so only the source buffer changes.
- **Hazard:** the guest can overwrite a vertex buffer after the draw is recorded but before the GPU runs it. Real RSX consumes almost immediately; we batch.
  - Use the in-place path only when the range's write generation (§2.2) hasn't changed since recording, checked at submit.
  - Otherwise copy, as today.
  - For streaming buffers, which the guest rewrites every frame, keep copying.
- **Linear textures:** `newTexture(descriptor, offset, bytesPerRow)` on the guest-window buffer for linear, non-swizzled formats that Metal can read directly. KosmicKrisp's `94295fda67e` confirms only linear images can alias host memory.
- **Constraints** (Apple docs, DXMT, the Wine "refused wrap" commit):
  - one VM region;
  - RW mapping, because read-only CPU pages are read-only in the GPU MMU;
  - never executable.

**Gain (ESTIMATE):** a few hundred MB/s to GB/s less copy traffic on a 60 GB/s bus, and smaller upload rings (memory). Measure upload-ring bytes per frame first; the backend's perf counters should have it.

### 2.5 CPU model for 2 P-cores + 4 E-cores

**Hardware (SOURCE):**
- P-cores: 4.05 GHz, 16 MB shared L2.
- E-cores: 2.42 GHz, 4 MB shared L2.
- 24 MB SLC.

**Guest:** a PPE with 2 hardware threads, plus 6 game-usable SPEs that synchronise through 128-byte lock lines (`getllar` / `putllc` reservations, CBEA §7.8).

**Problems on the Neo:**

- **Oversubscription.** 6 SPU threads + PPU threads + RSX + RSX offloader + audio + LLVM workers + UI on 6 cores. An SPU holding a SPURS lock gets preempted, and everyone else spins.
- **Two fast cores.** The PPU main thread and RSX are latency-critical and need them; SPU work mostly doesn't.
- **Waits:** SPUThread has about 73 wait and yield sites. Polling burns E-core time and heat, and the Neo is fanless.

**Design (phased):**

1. **Placement only (small):** QoS user-interactive for the PPU main and RSX threads; SPU threads one notch lower; LLVM workers utility (our CPU-1 and CPU-2, and upstream draft [#19464](https://github.com/RPCS3/rpcs3/pull/19464)). Measure where threads land with `powermetrics --samplers cpu_power` and Instruments' CPU counters.
2. **Event-driven reservation waits (medium):** a SPU spinning on `getllar` waits on the host cache line instead.
   - Do `ldaxr` on the reservation line, then `wfe`. Another core's store to that line clears the exclusive monitor and wakes the waiter.
   - **MEASURED:** a `wfe` on this Mac returns in under 42 ns median (worst 7 µs on an E-core). XNU's source configures a 1 µs WFE event stream by default (`wfe_timeout_configure` in `osfmk/arm64/machine_routines.c`). So WFE can't oversleep. That **retires most of REVIEW-VIII B-11's risk**, but also means WFE saves little power. The monitor-based wake is what would help.
   - Apple's exclusive reservation granule size is HYPOTHESIS: probe it with two threads before relying on it.
3. **Cooperative SPU executor (large):** run the less-critical SPU contexts as fibers on 2–4 E-core workers. Switch at blocking channel reads, reservation waits and DMA waits; the state is 128 × 16-byte registers plus control, and the LS stays in place.
   - This removes OS preemption inside SPURS critical sections and lets the hottest SPU own an E-core.
   - Prototype on one SPURS-heavy title before committing. It changes timing and could break games that depend on true parallelism.
4. **Tiered JIT (large):**
   - The arm64 SPU path has only LLVM (slow to compile; the "too sleepy" hangs in [#18769](https://github.com/RPCS3/rpcs3/issues/18769)) or the interpreter. The ASMJIT SPU recompiler is x86-only.
   - An arm64 baseline SPU JIT (asmjit now has an a64 backend) with LLVM as the background optimising tier at utility QoS would cut first-run stutter.
   - The same Rosetta lesson applies to PPU: fast one-to-one translation first, heavy optimisation later and only for hot code.
   - Upstream value is high (Linux, Windows and Android arm64 too) if upstream agrees on direction.

**Other macOS 26.5 CPU features (SOURCE, low priority):**
- **Custom x18 ABI** (`os_set_custom_x18_abi_enabled`): one more general register for JIT code between host calls. Small gain; consider it only once register pressure is profiled.
- **Per-thread TSO** (`thread_set_x86_64_compat`, entitlement): no speed value for PowerPC, but useful as a **debug switch**. If a bug vanishes with TSO on, it is a memory-ordering bug in RPCS3's arm64 code (compare [#20020](https://github.com/RPCS3/rpcs3/pull/20020)).

### 2.6 Memory budget manager for 8 GB

A single owner of the process's memory budget:

| Consumer | Today (ESTIMATE) | Rule |
|---|---|---|
| Guest RAM (256 MB main + 256 MB local) | Fixed | Fixed |
| Sparse tables (exec map, reservations, page info) | 16K commit granularity | 4K pages (§2.1) cut this |
| Metal heaps (surfaces, textures, rings) | Grows | Hard cap at 95% of `recommendedMaxWorkingSetSize` (KosmicKrisp panic lesson), a user cap below that, evict LRU clean textures first, make clean copies purgeable |
| Shader text and pipelines | Kept | Free MSL after compile (KosmicKrisp #16987); cap in-flight compiles by memory |
| LLVM PPU/SPU compiles | Workers × hundreds of MB peak | Gate concurrency on `DISPATCH_SOURCE_TYPE_MEMORYPRESSURE` and free memory; 1 worker under pressure |
| JIT caches | Loaded | Load lazily; keep cold modules on disk |

Respond to the memory-pressure dispatch source. On "warning", drop clean texture copies and shrink rings. On "critical", also pause background compiles.

### 2.7 TBDR-aware RSX rendering

- **Pass stitching:** RSX games switch render targets constantly. Merging consecutive passes with the same attachments, using Metal 4 suspend/resume encoders as in KosmicKrisp !46515, avoids tile-memory round trips. Note KosmicKrisp's caveat: vertex work in a resuming encoder isn't ordered by queue barriers, so take a fence first.
- **Framebuffer fetch** for blend and logic ops Metal lacks, and for sampling the current render target (feedback loops like [#19869](https://github.com/RPCS3/rpcs3/issues/19869)) without breaking the pass.
- **Memoryless** depth and MSAA attachments when the surface cache proves they aren't read later.
- **Present queue separate from the RSX queue** (KosmicKrisp !45568). Check whether our present recorder's queue already does this end to end, including `waitForDrawable` placement.
- **MetalFX spatial:** render at native 720p and upscale to the panel. On a 5-core GPU this beats 2× internal resolution.

### 2.8 Things to import from other projects now (cheap)

| Item | Source | Action in our backend |
|---|---|---|
| Allocation cap at 95% of the recommended working set | KosmicKrisp `0db4e290a0a` | Enforce in the resource manager; the budget code exists (`MTLDevice.cpp:~1103`), check it is a hard cap |
| `while (true)` / unbounded loops hang Apple GPUs on macOS 27 | KosmicKrisp #16924 | Confirms ST-2/ST-7; finish B-2 and B-3 |
| Never-written private arrays can hang | KosmicKrisp #16923 | Zero-initialise temporaries in generated MSL |
| FB25499479 32-bit shift address miscompile | KosmicKrisp !46565 | Mask shifted offsets in generated address math |
| NaN literal canonicalisation | KosmicKrisp !46688 | Emit `as_type<float>(0x...)` for NaN constants |
| Fast math drops NaN-position vertices | KosmicKrisp #16920 | Keep positions out of fast math or sanitise |
| One `MTL4Compiler` at a time | KosmicKrisp `371ed096596` | We rotate compilers only when idle (`MTLDevice.cpp:~990-1013`); keep that invariant documented |
| GPU memory never executable | DXMT #161 | Keep the guest window RW-only |

---

## 3. Experiments, in order

1. **E-1, 4K process:**
   - Sign `/tmp/research/probe4k/probe` inside an `.app` with the entitlement and a profile, and confirm 4K, independent 4K `mprotect` and working `MAP_JIT`.
   - Then run Metal in it (device, one draw, `bytesNoCopy`).
2. **E-2, faults per frame:** add the counter (§2.2) and run Demon's Souls on the Neo, 16K vs 4K.
3. **E-3, shader compile cost:** log per-pipeline MSL compile time and count on a cold Demon's Souls boot on the Neo.
4. **E-4, upload bytes per frame:** read from the backend's perf counters.
5. **E-5, thread placement:** run `powermetrics` and the Instruments CPU Counters template during gameplay. Which threads run on P-cores, and how much time goes to spin and yield?
6. **E-6, exclusive-monitor wake:** two threads, `ldaxr` and `wfe` on one, a store from the other. Measure wake latency and the reservation granule.
7. **E-7, memory:** RSS and Metal `currentAllocatedSize` over 30 minutes; a `memory_pressure` simulation.

The probes used for the MEASURED numbers are in `/tmp/research/probe4k/`:
- `probe.c`: 4K spawn, 4K `mprotect`, `MAP_JIT`.
- `wfe_fault.c`: WFE sleep, ISB cost, fault round trip.

---

## 4. Sources

- **Wine commits:** `a5c374e572`, `c76ef55eb5`, `e973273c0c`, `3803d16659`, `8f5129a095`, `f858e69b2c`, `4fd5fe153c`, `920240e73e`, `321d527d84` (clone in `/tmp/research/wine`).
- **Brendan Shanks, "Wine on ARM64 macOS":** wine-devel, 2026-08-07.
- **Mesa KosmicKrisp:** commits listed in §1.2; issues #16923, #16924, #16920, #16987, #16580; MRs !46515, !45568, !46565, !46688 ([gitlab.freedesktop.org/mesa/mesa](https://gitlab.freedesktop.org/mesa/mesa)). Khronos blog "From Portability to Conformance" (2026-11-25); LunarG XDC 2026 update.
- **DXMT:** v0.80 release notes, #161, #151, #260, #204; `src/airconv`.
- **MetalSharp-Wine:** `docs/STATUS.md`, `docs/FEATURES.md`, `docs/METAL-SHADER-CONVERTER-PLAN.md`, `docs/PERFORMANCE.md`.
- **MoltenVK:** commits `b805c266`, `a17d4d53`, `9c66f04e`; issues #2896, #2863, #2882.
- **Asahi Linux:** Progress Report 7.3 (2026-11); muvm #256.
- **Rosetta 2:** Apple Platform Security guide; Project Champollion parts 1–2; dougallj, "Why is Rosetta 2 fast?"; Apple developer news w5ngl9k2 (Rosetta timeline).
- **Hypervisor:** `hv_vm_config_set_ipa_granule` (macOS 26 SDK diff); QEMU HVF patch (2026-04).
- **XNU:** `osfmk/arm64/machine_routines.c` (`wfe_timeout_configure`, 1 µs event stream), `osfmk/arm64/cpu.c`.
- **Cell:** CBEA v1.02 §7.8 (MFC atomic commands, 128-byte reservation granule).
- **A18 Pro:** Apple MacBook Neo tech specs; die-shot analysis (P-core L2 16 MB, E-core L2 4 MB, SLC 24 MB, 64-bit LPDDR5X-7500).
- **RPCS3:** [#19369](https://github.com/RPCS3/rpcs3/issues/19369) (ARMSX3 and upstream stance), [#19464](https://github.com/RPCS3/rpcs3/pull/19464), [#19610](https://github.com/RPCS3/rpcs3/issues/19610), [#18769](https://github.com/RPCS3/rpcs3/issues/18769), [#19925](https://github.com/RPCS3/rpcs3/issues/19925), [#20111](https://github.com/RPCS3/rpcs3/pull/20111), [#20020](https://github.com/RPCS3/rpcs3/pull/20020).
