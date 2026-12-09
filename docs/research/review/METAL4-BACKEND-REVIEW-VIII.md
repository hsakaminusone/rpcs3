# Metal 4 Backend Review VIII: status, fix recipes, launch readiness, upstream plan

**Date:** 2026-12-09
**Branches reviewed:** `metal4-dev` at `9c374a2db` ("rsx/metal4: make texture view ids per resource manager (C-23)") and `release/metal4` at `9fa5d3d60` ("metal4: release of 9c374a2db").
**Base:** upstream `RPCS3/rpcs3` `master` at `b42e424bf` (2026-12-07). It is both the current upstream tip and our merge base, so the fork is fully rebased.
**Scope:** the 36 commits `082fa5ddb..9c374a2db` that were written to address REVIEW-VII, plus an upstream scan of the open RPCS3 macOS and Apple-silicon PRs and issues.
**Method:** I read the code and diffs only. Nothing was built or run.

---

## How to read this document

Every finding has one of three labels:

- **VERIFIED.** I re-read the code at `9c374a2db` today and the defect is visible in the lines quoted.
- **AUDIT.** One of the five audit passes reported it. I did not re-read it today. Check it before you fix it (each recipe says what to check).
- **ESTIMATE.** A judgement, not a measurement.

The IDs continue REVIEW-VII's scheme (R, ST, PF, C, G, M, CPU, T, S, H, N, RE, U). New items in this review use these prefixes:

- **B-n:** a bug in the fix commits that must be fixed before any customer build.
- **D-n:** a medium defect (fix before the backend becomes the default).
- **P-n:** a process, release or CI fix.
- **UP-n:** an upstream PR candidate.

Each fix recipe uses the same layout: **What is wrong**, **Where**, **Exact change**, **How to check it**, **Commit message**. Commit as `hsaka -1.0 <340957754+hsakaminusone@users.noreply.github.com>` with `git -c user.name="hsaka -1.0" -c user.email="340957754+hsakaminusone@users.noreply.github.com" commit ...`. After the dev commits land, cut the release with the scrubber's `release` subcommand (fast-forward only).

---

## 0. Summary

### 0.1 Percent done (ESTIMATE)

Items are weighted 1 if done, 0.5 if partial and 0 if not started:

| Scope | Done |
|---|---|
| REVIEW-VII as a whole | about 50% |
| Tier 1 (must-fix before default) | about 65% |
| Tier 2 (Vulkan parity) | about 45% |
| Tier 3 (best in class: PPU regions, MetalFX, frame graph, full test suite) | about 15% |

The weakest areas are verification (almost no tests guard the new work) and measurement: no hardware numbers exist for the stall fix on the A18 Pro, or for the native depth-bounds path on Apple10.

### 0.2 Launch readiness (ESTIMATE)

- **Opt-in beta (release branch, behind the renderer selector):** about **2–3 weeks**. It needs B-1 to B-11 below, the CI compile gate (P-1), and one validation pass on the MacBook Neo (§7.3).
- **Default macOS renderer:** about **2–3 months**. It needs the rest of Tier 1 and Tier 2, real tests (§6), validation-layer CI, and A18 Pro measurements.

### 0.3 Fix first (all VERIFIED unless marked)

1. **B-1** `prune_pipeline_lists` deletes `.` and `..`, which wipes the Metal pipeline lists **and every other backend's pipelines** on every start.
2. **B-2** The fragment interpreter's step guard runs before the jump rewrites, so the fetch after a jump is unguarded.
3. **B-3** The 4096-step cap is defined in shared GLSL without a Metal gate, so Vulkan and OpenGL silently get it.
4. **B-4** `MTL_GENERATOR_VERSION` is still 5 after C-25 changed the emitted shader text, so stale archived shaders are served.
5. **B-5** Sampler-cache eviction releases a sampler the GPU may still be using.
6. **B-6** The present recorder's feedback ring is drained from two threads.
7. **B-7** The C-5 barrier carry tests the wrong encoder.
8. **B-8** The depth-mirror generation is bumped only by draws and clears, so Apple9 (the Neo) can read a stale mirror.
9. **B-9** GPU waits ignore `Emu.IsStopped()`, so stopping the emulator can hang behind an endless G-1 wait.
10. **B-10** `jit_write_guard::enable_execute()` zeroes the nesting depth, which can corrupt an outer scope.
11. **B-11** The WFE `busy_wait` affects every arm64 build. It was measured safe on macOS (1 µs event stream) but oversleeps on Linux, so gate it to Apple.
12. **B-12** CRLF→LF churn on three shared files (about 6,000 noise lines). This is required before any upstream work.
13. **B-13** (new, §2b) No hard allocation cap. Budget is checked every 30 frames; KosmicKrisp saw **kernel panics** from overcommit. Refuse heaps past 95% of `recommendedMaxWorkingSetSize`.
14. **B-14** (new, §2b) Generated MSL text is kept for every program forever; free it after the library is built.
15. **Q-1** (new, §2b) Add a per-frame guest-fault counter before deciding on any write-tracking redesign or the 4 KB-page mode.

---

## 1. Status against REVIEW-VII

### 1.1 Done

- **Release blockers:** R-1 (the release tree no longer references excised members) and R-2 (the GLSL macro). R-3 is covered by the new compile gate, but CI does not run it yet (P-1).
- **Stall and loss:** ST-1 (a lost device never records again) and ST-7 (vertex-loop bound). G-1 (a timeout is no longer a loss), G-3, G-8, G-9, G-12, G-14, G-19, G-20.
- **Correctness:**
  - C-3, C-4 (conditional rendering), C-7, C-10, C-11.
  - C-13, C-14, C-15, C-19, C-26, C-27.
  - C-31 (risk: see D-8), C-33, C-34, C-35 (FIFO PUT wrap).
- **Memory:** M-3, M-8.
- **Performance:** PF-13 to PF-17, PF-5 and K-9 (native depth bounds on Apple10; the Apple9 mirror path stays intact).
- **Hygiene:** H-1 (diagnostics defaults), H-7, RE-1 (release provenance: fast-forward only, with `Dev-Commit`, `Scrub-Manifest` and `Units` trailers).
- **CPU:** CPU-1 (SPU LLVM worker QoS), CPU-2 (QoS restore), CPU-6 (128-byte reservation stride, consistent at every slot-address site), CPU-7 (JIT publish and W^X owner), CPU-13 (affinity hint dropped), CPU-15 (PGO flow), CPU-18.

### 1.2 Partial

| ID | What is missing |
|---|---|
| ST-2 | Guard order (B-2) and the shared cap (B-3) |
| ST-3 | A hang always recreates the queue; there is no keep-the-queue path for a single fragment watchdog kill |
| ST-4 | The offloader branch is in, but `producer_wait` yields instead of waiting on an event |
| ST-5, ST-8 | Partly wired, no tests |
| ST-6 | Tracing only, no fix |
| C-1 | Only the carry edge case is handled, and it has a bug (B-7) |
| C-2 | Depth generation (B-8) |
| C-5 | Carry (B-7) |
| C-8, C-9, C-12, C-17, C-21, C-29 | See the audit reports; C-21 has the two-thread drain (B-6), C-29 the eviction release (B-5) |
| C-25 | Generator version not bumped (B-4) |
| M-1 | Spill chunks have no per-frame cap (D-5) |
| M-2, M-5 | Budget reporting and pressure response are incomplete |
| PF-1 to PF-4, PF-6 to PF-8, PF-10, PF-12 | Partial; PF-4 and PF-10 add cost on VK/GL (D-10) |
| G-4, G-6, G-7 | G-7 introduced B-1 |

### 1.3 Not done (brief)

- **Metal backend:**
  - G-5: shutdown on loss; the drain path is mostly dead code.
  - G-11, G-16, G-17.
  - M-4, M-6, M-7: memory shrinking and budgeting.
  - C-18, C-36.
  - N-9, N-13.
  - S-1 to S-3 and most settings work.
  - H-2: the renderer switch banner.
- **CPU:**
  - CPU-3 (SPU yield replacement), CPU-5, CPU-8.
  - CPU-9 is now moot: upstream merged CASPAL, [#19977](https://github.com/RPCS3/rpcs3/pull/19977).
  - CPU-10, CPU-11, CPU-12 (PPU region translation), CPU-14, CPU-16, CPU-17, CPU-19.
  - The `cond_handle` and `root_info` alignment from CPU-6.
- **Tests:** T-1 to T-19 are almost entirely missing (§6).
- **Release:** there is no `workflow_dispatch` for the release cut, and CI does not run the compile gate (P-1, P-2).

### 1.4 Scorecard (ESTIMATE, 0–10, REVIEW-VII → VIII)

| Dimension | VII | VIII | Why |
|---|---|---|---|
| Correctness | 5 | 6 | Many C-items closed; B-2, B-7 and B-8 remain |
| Robustness | 3 | 5 | Loss and stall chain mostly closed; B-5, B-6, B-9, G-5 remain |
| Performance | 4 | 5 | Upload ring, native depth bounds on Apple10, narrowed barriers |
| Memory | 4 | 4 | M-4, M-6, M-7 untouched; D-5 |
| Maintainability | 3 | 3 | `end_draw` 1,785 lines, `emit_geometry` 1,512, `present_frame` 856 |
| Testability | 4 | 3 | Lots of new code, no new meaningful tests |
| Observability | 6 | 7 | Fault classification, `NS::UnderlyingErrorKey` decoding |
| API conformance | 6 | 7 | Bound pipelines retained, queue recovery, residency |
| Release hygiene | 2 | 4 | Provenance done; compile gate not in CI; 440 internal-ID comments |
| CPU (Apple silicon) | 4 | 6 | QoS, W^X, reservation stride, PGO |

---

## 2. Release-blocking bugs (B-1 to B-12): exact fixes

### B-1. Pipeline-list pruning deletes `.` and `..` (VERIFIED, critical)

**What is wrong.** `fs::dir` on macOS wraps `readdir`, which returns the entries `.` and `..` (`Utilities/File.cpp:2431`; other callers filter them by hand, for example `File.cpp:2845`). Both are directories, and neither equals `"v<version>"`, so both go on the stale list:

- `remove_all(".../pipelines/metal/.")` deletes every Metal pipeline list, including the current one.
- `remove_all(".../pipelines/metal/..")` deletes **all of `shaders_cache/pipelines/`**, which includes the Vulkan and OpenGL pipeline caches.

This runs on every start of the Metal renderer, and the release branch has it too.

**Where.** `rpcs3/Emu/RSX/MTL/MTLGSRender.cpp`, `prune_pipeline_lists()`, lines 103–142:

```128:136:rpcs3/Emu/RSX/MTL/MTLGSRender.cpp
			for (auto&& entry : entries)
			{
				if (!entry.is_directory || entry.name == keep)
				{
					continue;
				}

				stale.push_back(directory + "/" + entry.name);
			}
```

**Exact change.**

1. At the top of the file, make sure `#include <algorithm>` is present (add it next to the other `<...>` includes if it isn't).
2. Replace the loop above with:

```cpp
			for (auto&& entry : entries)
			{
				if (!entry.is_directory || entry.name == "." || entry.name == ".." || entry.name == keep)
				{
					continue;
				}

				// Only folders this backend created ("v" followed by digits) are ours to remove.
				const bool is_version_folder = entry.name.size() > 1 && entry.name[0] == 'v' &&
					std::all_of(entry.name.begin() + 1, entry.name.end(), [](char c) { return c >= '0' && c <= '9'; });

				if (!is_version_folder)
				{
					continue;
				}

				stale.push_back(directory + "/" + entry.name);
			}
```

3. Make it testable. Move the body into a free function in the `mtl` namespace (not the anonymous namespace), declared in `MTLGSRender.h` or a small `MTLPipelineCacheFiles.h`:

```cpp
namespace mtl
{
	// Removes "v<N>" folders under `directory` other than `keep`.  Returns how many were removed.
	usz prune_pipeline_list_folders(const std::string& directory, const std::string& keep);
}
```

   `prune_pipeline_lists()` then only builds `directory` and `keep` and calls it.

**How to check it.** Add a test in `rpcs3/tests/` (next to the existing Metal tests). It should:

- create a temp directory with `v4/`, `v5/`, `v5x/`, `notes/` and a file `v3`;
- call `prune_pipeline_list_folders(tmp, "v5")`;
- assert that only `v4/` is gone, that `tmp` itself still exists, and that a sibling `../vulkan/` folder created next to `tmp` still exists.

Also check by hand: `ls ~/Library/Caches/rpcs3/shaders_cache/pipelines/` before and after a Metal start (the path is under the RPCS3 cache root on your machine) shows `vulkan/` and `metal/v<N>/` survive.

**Customer impact note.** Anyone who ran a build containing G-7 has already lost their pipeline caches once. Nothing can recover them. Mention it in the beta release notes ("first start rebuilds shader caches").

**Commit message.** `rsx/metal4: never prune "." or ".." or non-version folders from the pipeline cache`

---

### B-2. Interpreter step guard runs before the jump rewrites (VERIFIED, high)

**What is wrong.** In the fragment interpreter loop, the bounds check (`ip >= instruction_count`, step cap) runs first. Then the `WITH_FLOW_CTRL` block can change `ip` to `jump_addr` or `loop_start_addr`, and then `fp_instructions[ip]` is read with **no check**. A corrupt or rewritten guest program can therefore read out of bounds or loop without the address check. This is the exact ST-2 defect REVIEW-VII flagged.

**Where.** `rpcs3/Emu/RSX/Program/GLSLInterpreter/FragmentInterpreter.glsl`, lines 742–788:

```754:788:rpcs3/Emu/RSX/Program/GLSLInterpreter/FragmentInterpreter.glsl
		if (uint(ip) >= instruction_count || ++instruction_guard > MTL_INTERPRETER_MAX_STEPS)
		{
			instruction_aborted = true;
			break;
		}

#ifdef WITH_FLOW_CTRL
		if (ip == test_addr)
		{
			ip = jump_addr;
			test_addr = -1;
			jump_addr = -1;
		}

		// NOTE: The ENDIF we jumped to can also be the loop end.
		if (ip == loop_end_addr)
		{
			if (counter > 0)
			{
				counter--;
				ip = loop_start_addr;
			}
			else
			{
				loop_end_addr = -1;
				loop_start_addr = -1;
			}
		}
#endif

		// Decode instruction
		// endian swap + word swap
		inst.words =
			((fp_instructions[ip] << 8) & uvec4(0xFF00FF00)) |
			((fp_instructions[ip] >> 8) & uvec4(0x00FF00FF));
```

**Exact change.** Cut the five-line `if (uint(ip) >= ...) { ... }` block and paste it **after** the `#endif` of the `WITH_FLOW_CTRL` block and **before** the `// Decode instruction` comment. Do the B-3 change at the same time. The result:

```glsl
	while (!inst.end)
	{
		ip += inst_length;
		inst_length = 1;

#ifdef WITH_FLOW_CTRL
		if (ip == test_addr)
		{
			...unchanged...
		}

		// NOTE: The ENDIF we jumped to can also be the loop end.
		if (ip == loop_end_addr)
		{
			...unchanged...
		}
#endif

		// The address check comes after every rewrite of ip, so the fetch below is always in range.
		if (uint(ip) >= instruction_count INTERPRETER_STEP_LIMIT_CHECK)
		{
			instruction_aborted = true;
			break;
		}

		// Decode instruction
		...
```

Move the existing comment block ("The block holds the instruction count ...") along with the check. `INTERPRETER_STEP_LIMIT_CHECK` is defined in B-3.

**Also check** `VertexInterpreter.glsl:464`: `while (current_instruction >= 0 && current_instruction < 544)`. The loop condition is evaluated after every branch assignment, so the address is bounded there. If ST-7 added a step cap to the vertex interpreter, apply the same B-3 gating to it.

**How to check it.**

- Run the `glslang` compile test for the Metal fragment interpreter variants (the existing ST-2 string test is not enough).
- Update the ST-2 string test so it asserts that the generated source contains the `instruction_count` check **after** `loop_start_addr` and **before** `fp_instructions[ip]`. Compare the `find()` positions of the three substrings in the generated string.

**Commit message.** `rsx: bound the fragment interpreter fetch after the flow-control rewrites`

---

### B-3. The 4096 step cap leaks into Vulkan and OpenGL (VERIFIED, high)

**What is wrong.** The shared GLSL defines the cap with a plain `#ifndef`, so every backend gets it. Vulkan and OpenGL now abort any fragment program after 4,096 steps, which is a silent behaviour change in non-Metal code:

```735:737:rpcs3/Emu/RSX/Program/GLSLInterpreter/FragmentInterpreter.glsl
#ifndef MTL_INTERPRETER_MAX_STEPS
#define MTL_INTERPRETER_MAX_STEPS 4096u
#endif
```

`MTLShaderInterpreter.cpp:308` already emits `#define MTL_INTERPRETER_MAX_STEPS 4096u` for Metal, so the default in the shared file isn't needed.

**Exact change** in `FragmentInterpreter.glsl`:

1. Replace lines 735–737 with:

```glsl
#ifdef MTL_INTERPRETER_MAX_STEPS
#define INTERPRETER_STEP_LIMIT_CHECK || ++instruction_guard > MTL_INTERPRETER_MAX_STEPS
#else
#define INTERPRETER_STEP_LIMIT_CHECK
#endif
```

2. Keep `uint instruction_guard = 0u;` (unused on VK/GL; the compiler removes it).
3. The check from B-2 reads `if (uint(ip) >= instruction_count INTERPRETER_STEP_LIMIT_CHECK)`.
4. Update the comment above (line 727 onwards) so it says the cap is set by the backend and only Metal sets it today.

**Alternative** if you dislike the macro: write the two forms of the `if` under `#ifdef MTL_INTERPRETER_MAX_STEPS ... #else ... #endif`.

**How to check it.**

- Generate the VK and GL interpreter source and confirm `instruction_guard >` does **not** appear. This is the first T-1 test (§6).
- Generate the Metal source and confirm it **does** appear.

**Upstream note.** For upstream (UP-2), the cap on Vulkan is the actual fix for [#19925](https://github.com/RPCS3/rpcs3/issues/19925). Send it as its own PR that sets the define in `VKShaderInterpreter.cpp`, so it is an explicit, reviewable choice.

**Commit message.** `rsx: only cap interpreter steps on backends that ask for it`

---

### B-4. `MTL_GENERATOR_VERSION` was not bumped after C-25 (VERIFIED, high)

**What is wrong.** C-25 (`fa28c62e4`, "keep NaN and infinity exact under relaxed math") changed the text the fragment decompiler emits. The pipeline archive and list key comes from `MTL_GENERATOR_VERSION` (`MTLDevice.cpp:79, 85` → `"g%u-m%u-i%u..."`). That is still `5`, so an existing user keeps loading shaders compiled from the old text.

**Where.** `rpcs3/Emu/RSX/MTL/MTLDevice.h:86`:

```86:86:rpcs3/Emu/RSX/MTL/MTLDevice.h
	constexpr u32 MTL_GENERATOR_VERSION = 5;
```

**Exact change.**

1. Change `5` to `6`.
2. Above it, add one line: `// Bump whenever any shader generator (MSL emitter, GLSL decompilers, interpreters) changes its output.`
3. B-2 and B-3 also change the interpreter text. Make all three changes before cutting a release so a single bump covers them; if they land in separate releases, bump again.

**Make it impossible to forget (recommended).** Add a test that hashes the generator output for a fixed set of programs (say 3 fragment and 3 vertex programs from `rpcs3/tests` fixtures plus the two interpreters). It compares the hash against a constant checked into the test, and fails with the message "shader output changed: bump MTL_GENERATOR_VERSION and update kExpectedGeneratorHash". Whoever changes the output must then touch both.

**How to check it.** Start the emulator with an existing cache. The log should show the new `g6-...` key, and old `g5` archives should be ignored. B-1's pruning removes them only if they live in a `v<N>` folder; archives keyed by the `g` string are a separate store, so confirm where `g%u` is used and that stale entries are not loaded.

**Commit message.** `rsx/metal4: bump the generator version for the NaN-exact and interpreter-bound changes`

---

### B-5. Sampler eviction frees a sampler the GPU may still read (VERIFIED, high)

**What is wrong.** The class comment in `MTLResourceManager.h` (around line 271) says it directly: "A Metal 4 command buffer holds no strong reference, so an object must survive until every commit that can reference it has signalled". The sampler cache evicts the least-recently-used sampler once it holds 1,024 and calls `release()` immediately:

```463:478:rpcs3/Emu/RSX/MTL/MTLSamplerState.cpp
		if (m_cache.size() >= max_samplers)
		{
			// C-29: evict the least-recently-used object.  The cache is capped below
			// the device's sampler limit, so a nil build below only happens for a
			// genuinely impossible state.
			const sampler_state& victim = m_order.back();
			const auto victim_it = m_cache.find(victim);

			if (victim_it != m_cache.end())
			{
				victim_it->second.object->release();
				m_cache.erase(victim_it);
			}

			m_order.pop_back();
		}
```

A sampler used earlier in the frame, or in a commit still in flight, can be freed while the GPU samples through it. `MTL::SamplerState` is not an `MTL::Allocation`, so `resource_manager::defer_release` can't take it, and the cache needs its own retire list.

**Exact change.**

1. In `MTLSamplerState.h`, class `sampler_cache`:

```cpp
	class resource_manager;

	class sampler_cache
	{
	public:
		void init(MTL::Device* device, resource_manager* resources) { m_device = device; m_resources = resources; }
		void shutdown();

		MTL::SamplerState* get(const sampler_state& state);

		// Free evicted samplers whose last possible use has completed on the GPU.
		void collect();

	private:
		...existing members...
		resource_manager* m_resources = nullptr;

		struct retired_sampler
		{
			MTL::SamplerState* object = nullptr;
			u64 commit_value = 0;   // the RSX commit that was recording when it was evicted
		};

		std::deque<retired_sampler> m_retired;
	};
```

   Add `#include <deque>`.

2. In `MTLSamplerState.cpp`, `sampler_cache::get`, replace `victim_it->second.object->release();` with:

```cpp
				const u64 value = m_resources ? m_resources->open_commit_value() : 0;

				if (value == 0)
				{
					// No commit is open, so nothing recorded can name this sampler.
					victim_it->second.object->release();
				}
				else
				{
					m_retired.push_back({ victim_it->second.object, value });
				}
```

3. Add `collect()`:

```cpp
	void sampler_cache::collect()
	{
		while (!m_retired.empty() && m_resources && m_resources->rsx_complete(m_retired.front().commit_value))
		{
			m_retired.front().object->release();
			m_retired.pop_front();
		}
	}
```

   Commit values are monotonic, so checking only the front is enough.

4. In `shutdown()`, after releasing `m_cache`, release everything in `m_retired` and clear it. At shutdown the device has idled; if G-5 is not done yet, this is no worse than today.
5. In `MTLGSRender.cpp:492`, change `m_frame_resources->samplers.init(m_device->dev());` to pass the resource manager. Use whatever expression the surrounding code uses for the frame's `resource_manager`, for example `&m_frame_resources->recorder.resources()`.
6. In `MTLGSRender::open_frame()`, right after the two `drain_feedback()` calls (around line 1014; see B-6), add `m_frame_resources->samplers.collect();`.

**Check before coding.** Confirm the present path never binds a sampler from `frame.samplers`. If it does, use the present gate too: also store `resources->present_value()` and require `present_complete()`.

**How to check it.**

- Unit test with a fake `resource_manager`: fill 1,024 states, request one more with `open_commit_value()==7` and `rsx_complete(7)==false`. Assert the victim is not released, then flip `rsx_complete` to true, call `collect()` and assert it is released. Count releases with an `NS::Object` stub, or test the logic through a small template seam.
- In a debug build, run with `MTL_DEBUG_LAYER=1` and `MTL_SHADER_VALIDATION=1` on a scene with many sampler states. No "invalid sampler" errors should appear.

**Commit message.** `rsx/metal4: retire evicted samplers on the completion timeline`

---

### B-6. The present recorder's feedback ring is drained from two threads (VERIFIED, high)

**What is wrong.** `command_recorder::drain_feedback()` is a single-consumer ring reader: it does relaxed load of the tail, then process, then store of the tail (`MTLCommandRecorder.cpp:4802-4814`). The present recorder's ring is drained by:

- the **present thread**, in its own waits (`MTLCommandRecorder.cpp:2549` poll lambda, `:2853`) and before each commit (`:4570`);
- the **RSX thread**, in `MTLGSRender::open_frame()`:

```1011:1019:rpcs3/Emu/RSX/MTL/MTLGSRender.cpp
		// C-21: both recorders' feedback rings are drained here, on the thread that
		// owns them.  A failure is classified and latched before the fault below is
		// read, so a lost device stops the frame at its start and not mid-pass.
		m_frame_resources->recorder.drain_feedback();

		if (m_present_resources)
		{
			m_present_resources->recorder.drain_feedback();
		}
```

Two consumers can process the same record twice. `process_feedback` mutates recorder state (fault latch, slot state, logs) while the other thread is recording.

**Exact change.**

1. Delete the `if (m_present_resources) { ... drain_feedback(); }` block above (lines 1016–1019) and fix the comment to say "the RSX recorder's ring is drained here; the present recorder drains its own ring on the present thread".
2. The RSX thread must still learn about a present-queue loss. Check that the present recorder's loss latch is the shared atomic `m_lost` (the wait backend reads `m_lost->load(...)` at `MTLCommandRecorder.cpp:2544`). If both recorders share that `std::atomic<bool>` from the device (`lost_flag()`), the RSX side sees the loss via `device_lost()` with no drain needed. If they don't share it, make them share `m_device->lost_flag()`.
3. Add a debug owner check so this can't regress. In `command_recorder`, add `std::thread::id m_feedback_owner{};`. In `drain_feedback()`:

```cpp
#ifndef NDEBUG
		const auto self = std::this_thread::get_id();
		if (m_feedback_owner == std::thread::id{}) m_feedback_owner = self;
		ensure(m_feedback_owner == self, "Metal 4: feedback ring drained from two threads");
#endif
```

**How to check it.** In a debug build, run to the first present. The `ensure` must not fire. Then force a present-queue fault (the G-19 fault-injection hook, if present) and confirm the RSX thread stops recording at the next `open_frame`.

**Commit message.** `rsx/metal4: drain each feedback ring only on its owning thread`

---

### B-7. The barrier carry tests the closing encoder instead of the next one (VERIFIED, medium-high)

**What is wrong.** C-5 wants this: Metal drops a barrier whose consumer encoder has no work, so producers must be carried across an empty render pass. The code:

```4535:4542:rpcs3/Emu/RSX/MTL/MTLCommandRecorder.cpp
			const MTL::Stages producers = m_encoder_writes | m_carried_producers;
			emit_producer_barrier(m_encoder,
				barrier_spec{ producers, consumer_stages, MTL4::VisibilityOptionDevice, true });

			// A known render pass may be empty, so keep the set for its close.  A
			// consumer with work, or an unknown successor (already covered by the
			// full StageAll backstop), ends the carry.
			m_carried_producers = (next_is_render_pass && !m_encoder_used) ? producers : 0;
```

`m_encoder_used` describes the encoder **being closed**, but whether to carry depends on whether the **next** pass will have work, which isn't known yet. When the closing encoder had work (`m_encoder_used != 0`), the carry is cleared. If the next render pass is then empty, Metal drops the barrier aimed at it, and the pass after that sees no edge from this encoder's writes.

**Exact change.** Carry this encoder's writes whenever the successor is a render pass. Drop what was carried *into* this encoder once this encoder had work, because the barrier it received already ordered those:

```cpp
			// The next pass may be empty, and Metal drops a barrier into an empty pass,
			// so its close must re-emit this encoder's writes.  What this encoder
			// inherited is already ordered if this encoder did any work.
			const MTL::Stages carry = m_encoder_used ? m_encoder_writes : producers;
			m_carried_producers = next_is_render_pass ? carry : 0;
```

Keep `m_encoder_used = 0;` right after.

**Why this terminates.** A run of non-empty passes carries only the last pass's own writes. A run of empty passes accumulates, but each empty pass has no writes of its own, so the set is bounded by the last non-empty producer's writes.

**How to check it.** Add a unit test with the barrier recording seam the existing barrier tests use (if there is none, add a `std::vector<barrier_spec>* m_barrier_log` debug hook in `emit_producer_barrier`). The sequence is: a render pass that writes the colour attachment, then an empty render pass, then a render pass with a draw. Assert that the barrier emitted at the empty pass's close contains `StageFragment` (the colour write) as producer.

**Commit message.** `rsx/metal4: carry an encoder's writes across an empty successor pass`

---

### B-8. The depth-mirror generation is bumped only by draws and clears (VERIFIED, medium-high on Apple9)

**What is wrong.** On Apple9 (the Neo), depth-bounds testing reads a mirror copy of the depth surface. The mirror is refreshed only when `m_depth_generation` changed (`MTLSurface.h:80-93`). `note_depth_write()` is called in exactly two places, `MTLDrawPrepare.cpp:1382` (draws) and `MTLGSRender.cpp:1545` (clears). Depth can also be written by:

- `surface::initialize_memory`, `MTLSurface.cpp:805`;
- `surface::clear_memory`, `:849`;
- `surface::load_background` (CPU memory → surface upload), `:891`;
- `surface::resolve`, `:1187`, and `surface::unresolve`, `:1230`;
- the inherit/copy path in `MTLSurface.cpp` around line 341 (`on_write(...)`) and the memory-barrier copy around line 613 (`on_write_copy(...)`);
- texture-cache blits that target a depth surface, and the new pitch conversion.

After any of these, the mirror still says "current" and the depth-bounds test reads stale depth.

**Exact change.**

1. In each surface method listed above, at the point where the GPU work that writes the surface has been recorded (just before `return true;` or the end of the function), add:

```cpp
		if (is_depth_surface())
		{
			note_depth_write();
		}
```

   Use whatever predicate the class already has for "this surface is depth/stencil" (`is_depth_surface()` exists on RSX surfaces; otherwise compare the format aspect).
2. Add the same two lines right after the `on_write(...)` call at line ~341 and the `on_write_copy(...)` call at line ~613.
3. For texture-cache blits into a surface: find the Metal blit and copy entry points that take a destination `surface*` (search `rg -n "surface\*.*dst|dst_surface" rpcs3/Emu/RSX/MTL`). Call `note_depth_write()` on the destination when it is depth.
4. Update the comment at `MTLSurface.h:89-93` to "Every GPU write to the depth surface (draw, clear, upload, copy, resolve, blit) must call this".
5. Optional hardening: let `note_depth_write()` be cheap and call it from a single "surface was written" hook if one exists in the Metal surface class, instead of from the call sites.

**How to check it.** A unit test cannot cover this without a device. Add a debug-build assertion instead: when the mirror is refreshed, compute a cheap checksum of the first 4 KB of the surface vs the mirror (debug only) and log a mismatch. Then run the Neo validation (§7.3) with depth-bounds titles.

**Commit message.** `rsx/metal4: bump the depth generation on every depth write, not only draws and clears`

---

### B-9. GPU waits ignore `Emu.IsStopped()` (VERIFIED, medium-high)

**What is wrong.** G-1 made the recorder's wait "keep waiting; only the lost status ends the wait" (comment at `MTLCommandRecorder.cpp:2551-2553`). `wait_for_value` (`MTLTimeline.h:55-83`) exits only on signalled, lost or deadline. With G-1 the deadline keeps being extended, so pressing Stop while the GPU is wedged leaves the RSX thread waiting forever, and the UI hangs on stop. Only `MTLSync.cpp:399` and the preload wait check `Emu.IsStopped()`.

**Exact change.**

1. `MTLTimeline.h`: add `stopped,  // the emulator is stopping` to `wait_status`. Add to `wait_backend`:

```cpp
		// True once the emulator is stopping; the wait gives up.  Optional.
		std::function<bool()> stopped;
```

2. In `wait_for_value`, after the `lost()` check:

```cpp
			if (backend.stopped && backend.stopped())
			{
				return wait_status::stopped;
			}
```

3. In each `wait_backend` the recorder builds (`MTLCommandRecorder.cpp` around 2540; search `const wait_backend backend`), add `[] { return Emu.IsStopped(); }` as the new member. Keep positional order consistent, or switch to designated initialisers.
4. At every caller of `wait_for_value`, treat `stopped` like `lost` for control flow (stop recording, return), but **do not** latch device loss or log an error.
5. In the G-1 loop that re-waits after a timeout, also break out when `Emu.IsStopped()`.

**How to check it.** Unit-test `wait_for_value` with a backend whose `signaled()` never advances and whose `stopped()` returns true after 3 polls. It should return `stopped`. Existing timeline tests show the fake-backend pattern.

**Commit message.** `rsx/metal4: let a stopping emulator end GPU waits`

---

### B-10. `jit_write_guard::enable_execute()` resets the nesting depth (VERIFIED, medium)

**What is wrong.** `Utilities/JIT.h:499-503`:

```499:503:Utilities/JIT.h
	static void enable_execute() noexcept
	{
		depth = 0;
		pthread_jit_write_protect_np(true);
	}
```

If `enable_execute()` is ever called while a `jit_write_guard` scope is live on that thread, the outer scope's destructor does `--depth` from 0 and wraps to `0xFFFFFFFF`. From then on, `depth++ == 0` is never true, so the **next guard never opens the write window**. Every JIT write then faults into the W^X recovery handler, or crashes if the handler doesn't cover that path. CPU-7 moved `enable_execute` out of resolver execution (`c640d0d98`), but nothing enforces it.

**Exact change.**

```cpp
	static void enable_execute() noexcept
	{
		// A guest task starts with no write window.  A live scope here is a bug in the
		// caller; keep its count so its destructor still balances.
		if (depth != 0)
		{
			jit_log.error("jit_write_guard: enable_execute() inside a live write scope (depth=%u)", depth);
		}
		else
		{
			pthread_jit_write_protect_np(true);
		}
	}
```

If `jit_log` isn't visible in `JIT.h`, use `ensure(depth == 0)` in debug builds and skip the reset in release. Also guard the destructor: `if (depth == 0) { ensure(false); return; }` before `--depth`.

**How to check it.** Add a test for macOS arm64 only (`#if defined(__APPLE__) && defined(ARCH_ARM64)`): open a guard, call `enable_execute()`, close the guard, open a guard again, write a byte into a `MAP_JIT` page. It must not fault.

**Commit message.** `jit: do not reset the write-guard depth under a live scope`

---

### B-11. WFE `busy_wait` on every arm64 build (VERIFIED code; MEASURED on macOS; downgraded to low for macOS, still medium for Linux arm64)

> **Update (research pass, same day).** The probe below was run (`/tmp/research/probe4k/wfe_fault.c`, M5 Pro, macOS 27.2.1). A `sevl; wfe; wfe` sequence returns in **under 42 ns median, p99.9 42 ns, worst 0.17 µs on a P-core and 7.4 µs on an E-core at background QoS** (the worst case is preemption, not WFE). XNU's source agrees: `wfe_timeout_configure()` in `osfmk/arm64/machine_routines.c` sets the generic-timer event stream to **1 µs** by default. So on macOS the WFE loop **cannot oversleep**: the hang and latency risk is gone. It is also roughly an ISB spin with extra steps, so it saves little power. **Linux is different.** Its arch-timer event stream defaults to 10 kHz (100 µs), so on Linux arm64 one `wfe` can sleep about 100 µs, compared with the roughly 1 µs that `busy_wait(3000)` intends. **New recommendation:** keep WFE on Apple only and restore ISB elsewhere (the exact change below replaces the full revert). A full revert is still acceptable if you'd rather match upstream exactly.
>
> **Exact change (replaces the revert):**
>
> ```cpp
> 	inline void busy_wait(u64 cycles = 3000)
> 	{
> #ifdef ARCH_ARM64
> 		const u64 stop = get_tsc() + ((cycles / 100) * arm_timer_scale);
> #ifdef __APPLE__
> 		// macOS runs a 1 us WFE event stream, so a WFE never sleeps past the deadline by more than that.
> 		do __asm__ volatile("wfe" ::: "memory");
> 		while (get_tsc() < stop);
> #else
> 		do pause();
> 		while (get_tsc() < stop);
> #endif
> #else
> 		const u64 stop = get_tsc() + cycles;
> 		do pause();
> 		while (get_tsc() < stop);
> #endif
> 	}
> ```
>
> Commit message: `cpu: keep the WFE wait on macOS only; Linux's 100 us event stream oversleeps it`. Steps 1–2 of "To bring WFE back later" below are done; step 3 (`wfet`) is unnecessary on macOS.
>
> The rest of this section is the original text.

**What is wrong.** `f770e0e19` replaced upstream's ISB spin with a WFE loop (`rpcs3/util/asm.hpp:211-230`):

```220:224:rpcs3/util/asm.hpp
		do
		{
			__asm__ volatile("wfe" ::: "memory");
		}
		while (get_tsc() < stop);
```

A `wfe` returns only on an event (`sev`, an exclusive-monitor clear, an interrupt, or the generic-timer event stream if the OS enabled it). The loop checks the timer only **after** a wake, so how long it overshoots depends on whether macOS enables the event stream and at what period. That is unmeasured. There are 49 callers, including RSX, SPU and lock spins, on every arm64 OS (macOS, Linux, Windows on ARM). A too-long sleep turns short spins into latency spikes; a short one is just ISB with extra steps.

**Exact change (beta).** Revert to upstream behaviour:

```cpp
	inline void busy_wait(u64 cycles = 3000)
	{
#ifdef ARCH_ARM64
		const u64 stop = get_tsc() + ((cycles / 100) * arm_timer_scale);
#else
		const u64 stop = get_tsc() + cycles;
#endif
		do pause();
		while (get_tsc() < stop);
	}
```

Do it with `git revert f770e0e19`, and keep the CPU-4 ID in the revert message.

**To bring WFE back later (optional).** Measure first with a standalone program in `/tmp`, not RPCS3:

1. Write `wfe_probe.cpp`. It loops 100,000 times over `t0 = cntvct; wfe; t1 = cntvct;` and records the histogram of `t1-t0` in microseconds (`cntfrq_el0` gives the frequency). Run it on the M5 Pro and the Neo.
2. If the 99th percentile is ≤ 2 µs on both, the event stream is on and WFE is safe for `busy_wait(3000)`.
3. Otherwise, use `wfet` (FEAT_WFxT) when `sysctl hw.optional.arm.FEAT_WFxT` is 1, with the deadline as the operand, and keep ISB elsewhere. Gate it on a runtime flag read once.

**Commit message.** `Revert "cpu: wait with WFE instead of an ISB spin on arm64 (CPU-4)"`

---

### B-12. CRLF→LF churn on three shared files (VERIFIED, process)

**What is wrong.** Scrubber hardening commit `bf0222294` rewrote three upstream files with LF endings. Upstream stores them with CRLF:

| File | CRLF lines upstream | CRLF lines now | `git diff --shortstat` vs upstream |
|---|---|---|---|
| `rpcs3/Emu/RSX/NV47/HW/nv4097.cpp` | 846 | 0 | +868 / −846 |
| `rpcs3/Emu/RSX/Core/RSXGraphEngine.cpp` | 1,468 | 0 | +1,636 / −1,468 |
| `rpcs3/Emu/RSX/NV47/HW/nv308a.cpp` | 165 | 0 | +468 / −165 |

`git diff --stat` shows about 6,000 changed lines, while `git diff -w` shows 500 insertions and 7 deletions of real fork changes across the three. Every upstream merge and every upstream PR touching these files will conflict on every line.

**Exact change.**

1. Convert back to CRLF, keeping content:

```bash
cd /Users/aa77982/PersonalWS/rpcs3
for f in rpcs3/Emu/RSX/NV47/HW/nv4097.cpp rpcs3/Emu/RSX/Core/RSXGraphEngine.cpp rpcs3/Emu/RSX/NV47/HW/nv308a.cpp; do
  python3 - "$f" <<'EOF'
import sys
p = sys.argv[1]
b = open(p, 'rb').read().replace(b'\r\n', b'\n').replace(b'\n', b'\r\n')
open(p, 'wb').write(b)
EOF
done
git diff --stat b42e424bf -- rpcs3/Emu/RSX/NV47/HW/nv4097.cpp rpcs3/Emu/RSX/Core/RSXGraphEngine.cpp rpcs3/Emu/RSX/NV47/HW/nv308a.cpp
```

   The final `--stat` must now show about 500 changed lines, not about 6,000.
2. Find which scrubber code path rewrote them (it read text and wrote with `\n`). In `.metal4-release-scrub.py`, every file write must preserve the original newline style. Read with `open(p, 'rb')` and write bytes, or use `open(p, newline='')` on both read and write. Add a selftest case: a CRLF fixture must stay CRLF after `apply`.
3. Add a scrubber `check` rule: for every file the scrubber touches, if the upstream base version contains `\r\n`, the output must too.

**Commit message.** `rsx: restore CRLF line endings on nv4097, nv308a and RSXGraphEngine`

---

## 2b. Additions from the Apple-silicon research pass (B-13, B-14, Q-1 to Q-7)

These came out of the research behind `APPLE-SILICON-REARCHITECTURE.md`, which looked at KosmicKrisp/Mesa, DXMT, Wine, MetalSharp and XNU. Each item names its source and how it was checked against our code.

### B-13. No hard allocation cap; only a severity signal (VERIFIED, high on 8 GB)

**What is wrong.** `device::memory_load_severity()` (`MTLDevice.cpp:1098-1140`) compares `currentAllocatedSize()` against `recommendedMaxWorkingSetSize()` and the user budget, and returns a severity. Eviction reacts to that severity only **every 30 flips** (`memory_check_period_frames`, `MTLPresentFrame.cpp:~932-945`), through `textures.handle_memory_pressure(severity)`. Nothing stops one allocation from pushing past the limit **between** checks. `heap_pool::create_heap()` (`MTLResourceManager.cpp:133-160`) and `new_transient_texture()` (`:1081-1091`) call `newHeap`/`newTexture` unconditionally. Mesa/KosmicKrisp commit `0db4e290a0a` ("cap allocations at 95% of recommendedMaxWorkingSetSize") was a fix for **kernel panics** (not app crashes) when Apple GPUs overcommit. On an 8 GB Neo, `recommendedMaxWorkingSetSize` is roughly 5–6 GB (log the real value on the Neo), and the 4 GiB guest import takes a large share of the remaining headroom.

**Exact change.**

1. In `MTLDevice.h`, add `bool can_allocate(u64 bytes) const;`.
2. In `MTLDevice.cpp`, next to `memory_load_severity()`:

```cpp
	bool device::can_allocate(u64 bytes) const
	{
		const u64 recommended = m_device->recommendedMaxWorkingSetSize();
		const u64 cap = recommended - recommended / 20; // 95%
		return m_device->currentAllocatedSize() + bytes <= cap;
	}
```

3. In `heap_pool::create_heap(u64 size)`, before `MTL::HeapDescriptor::alloc()`:

```cpp
		if (!m_owner_device->can_allocate(size))
		{
			rsx_log.warning("Metal 4: heap of %llu bytes refused, past 95%% of the working set", size);
			return nullptr;
		}
```

   (`heap_pool` holds `MTL::Device*`; pass the `mtl::device*` into the pool's constructor, or pass the cap check in as a `std::function<bool(u64)>`.)
4. Do the same in `new_transient_texture()` and the dedicated-heap path, using `m_device->heapTextureSizeAndAlign(descriptor).size` as `bytes`.
5. The callers already handle `nullptr` (`heap growth failed` at `:700`, the G-2/G-4 paths). Make the texture-cache caller run one forced eviction (`m_frame_resources->textures.handle_memory_pressure(rsx::problem_severity::fatal)`, the same call the 30-frame check makes) and retry once before giving up. That call must not run with an encoder open (see the §8.6 comment above the check), so do it at the next pass boundary rather than inline if an encoder is open.
6. Test: in `rpcs3_test`, mock nothing. Just assert that `can_allocate(recommendedMaxWorkingSetSize())` is false on the real device.

### B-14. Generated MSL text is kept forever (VERIFIED, low-medium on 8 GB)

**What is wrong.** `shader_program` (`MTLProgramPipeline.h:113-125`) holds `std::vector<u32> spv` **and** `std::string msl` for the program's lifetime. `msl` is only cleared just before it is regenerated (`MTLProgramPipeline.cpp:1298,1345`). Demon's Souls builds thousands of programs, and the MSL text is typically 10–60 KB each, so this is tens of MB of dead text on an 8 GB machine. `m_msl_bytes` already records the size for statistics.

**Exact change.**

1. Where the library slot reaches `library_state::ready` (the completion handler passed to `compile_msl_async`, near `:802-820`), drop the text once the library exists and diagnostics are off:

```cpp
#if MTL_DEBUG_LOGS
		if (!::mtl::probe::at_least(5)) // level 5 dumps the MSL (MTLProgramPipeline.cpp:1330-1334)
#endif
		{
			std::string().swap(program.msl);
		}
```

2. If anything calls `submit_library` again (compiler rotation, generation bump), regenerate first: `if (program.msl.empty()) spv_to_msl(program.spv, is_vertex, program.msl, &program.color_output_mask);`. `spv` is kept for that reason.
3. Verify with the existing `MTL_NOTE` counters: the total MSL bytes held should drop to near zero after warm-up.

### Q-1. Count guest-memory faults per frame (instrumentation, do first, 30 min)

Write tracking uses `mprotect` plus `SIGSEGV`. The probe measured a fault round trip at p50/p99 **5.5/10.9 µs on a P-core and 11.1/24.0 µs on an E-core**. Nobody knows how many faults per frame Demon's Souls takes, and that number decides whether the "software dirty tracking" redesign is worth doing. Add `static atomic_t<u64> g_rsx_faults;` incremented in the RSX branch of the access-violation handler (`rpcs3/Emu/CPU/CPUThread.cpp` / `Thread.cpp` `handle_access_violation`), and print and reset it in the per-second `MTL_NOTE` statistics line. If it's over about 200 per frame on the Neo, faults cost about 2 ms per frame on E-cores.

### Q-2. Strengthen B-2, B-3 and UP-2 with new evidence (doc-only)

- KosmicKrisp issue **#16924**: a `while (true)` loop with a data-dependent `break` **hangs the GPU on M4 under macOS 27**. Our interpreter's dispatch loop is that shape, which is more reason for the step limit in B-3 to be unconditional on Apple GPUs.
- Mesa issue **#16686**: an Adreno GPU hang **caused by RPCS3's own fragment interpreter**. This supports UP-2 (the interpreter bounds fix for #19925) as a cross-vendor bug, not a Metal quirk.

Add both links to the B-2/B-3 "why" paragraphs and to the UP-2 PR description.

### Q-3. Uninitialised private arrays (audit, 15 min)

KosmicKrisp **#16923**: reading a thread-private array element that was never written can **hang** Apple GPUs, not just return garbage. Grep the GLSL that our decompilers emit (`rpcs3/Emu/RSX/Program/*Decompiler*.cpp`, `GLSLCommon.cpp`) for array declarations without an initialiser (`vec4 [a-z_]+\[[0-9]+\];`). Change each to `= vec4[N](vec4(0.))` or a zeroing loop. Check the scalar temporaries `r0..rN` the same way. Arrays matter most (address-register tables, the interpreter's register file).

### Q-4. FB25499479 shift miscompile (audit, low)

Apple's compiler can miscompile `zext(x << c)` when used as an address: it keeps the bits that should have wrapped (Mesa !46565). It only matters where shader code **relies on 32-bit wrap** in an index computation. Guest addresses fit in 32 bits without wrap, so the expected result is "no change". Grep the generated MSL dump for `<< ` inside buffer subscripts on the guest window or vertex fetch, and confirm none intentionally overflow.

### Q-5. NaN constants and math mode (checked, no change needed)

- Mesa !46688 (the compiler canonicalises NaN literals) affected KosmicKrisp's own MSL emitter. SPIRV-Cross emits non-finite constants as `as_type<float>(0x…u)`, and our hand-written helpers do the same (`MTLCommandRecorder.cpp:680,729`). **No action.**
- Mesa #16920 (fast math drops vertices whose position is NaN) applies only to `MathModeFast`. Our default is `MathModeRelaxed` (`system_config.h:187`, `MTLShader.cpp:37-49`), which keeps NaN/Inf semantics. **Action:** add "can drop geometry with NaN positions" to the tooltip for `metal_math_mode::fast`.

### Q-6. Present queue (checked, no change)

KosmicKrisp !45568 moved presentation off the render queue so `waitForDrawable` cannot stall rendering. We already have a separate present queue (`MTLDevice.cpp:440` RSX, `:454` present). **No action.**

### Q-7. 4 KB-page process mode (optional, post-beta, signed builds only)

macOS 26.5+ (and macOS 27, re-confirmed on 27.2.1) lets an entitled process run with 4 KB pages through `posix_spawnattr_set_4k_page_size_np`. The entitlement is `com.apple.developer.cross-architecture-support`, or the free-account `-unmanaged` variant. It needs a provisioning profile embedded in the `.app`, and macOS 27.2 kills standalone binaries that claim the entitlement. This would make guest pages and write-tracking granules match the PS3's 4 KB, so there'd be 4× fewer false-sharing faults and no 16 KB rounding in `vm::page_protect`. Without the entitlement, our probe got `EBADMACHO` (88), so the kernel feature is present and gated. A sketch of the `main()` re-exec is in `APPLE-SILICON-REARCHITECTURE.md` §1. **Not for beta.** Do the E-1 experiment there first. It depends on Q-1 showing that faults matter.

> **Blocked for upstream-style distribution (verified).** Upstream CI signs ad hoc only (`.ci/deploy-mac.sh:69` `codesign --deep -fs - RPCS3.app`, `.ci/deploy-mac-homebrew.sh:63-64`), with no entitlements file and no Apple developer account. The entitlement is restricted, so it is valid only with a provisioning profile, and a profile needs a team. Test on macOS 27.2.1: a tiny `.app` signed ad hoc with `com.apple.developer.cross-architecture-support` is **SIGKILLed at launch (exit 137)**. `codesign` refuses outright to sign the `-unmanaged` variant ad hoc ("Operation not permitted"). So the official RPCS3 build can never use 4 KB pages. The only routes are: (a) a fork that ships under its own paid team; (b) each user re-signing locally with their own free Apple ID and Xcode profile (device-bound and short-lived, not something to ship); (c) SIP off plus `amfi_get_out_of_my_way=1` (developer machines only). **Treat Q-7 as dead for upstream. Spend the effort on Q-1 and on 16 KB-aware write tracking instead** (coalesce faults per 16 KB host page and unprotect the whole host page on the first fault; see `APPLE-SILICON-REARCHITECTURE.md`, software dirty tracking).

---

## 3. Medium defects (D-1 to D-11)

These come from the audit passes. D-1 to D-4 and D-9 were not re-read today (AUDIT). Each recipe says what to confirm first.

### D-1. Queue recovery has no cap, and late feedback can retrigger it (AUDIT)

**What is wrong.** `MTLGSRender::recover_gpu_queue()` (`MTLGSRender.cpp:842`) recreates the queue each time `take_queue_fault()` returns a fault. A title that wedges the GPU every frame recreates queues forever. Feedback from commits on the **old** queue that arrives after recovery is treated as a new fault.

**Exact change.**

1. In `command_recorder`, add `u32 m_queue_epoch = 0;`. Stamp every `feedback_record` with the epoch of the queue the commit went to (add a `u32 epoch` field, set where the record is filled near `MTLCommandRecorder.cpp:4790`). Increment `m_queue_epoch` in recovery.
2. In `process_feedback`, ignore fault classification for records whose `epoch != m_queue_epoch`. Still log them at notice level.
3. In `MTLGSRender`, add `u32 m_queue_recoveries = 0;` and `std::chrono::steady_clock::time_point m_first_recovery{};`. On each recovery, if more than **3 recoveries happen within 10 seconds**, declare the device lost (the same path as `DeviceRemoved`) instead of recovering, and log `"Metal 4: GPU faulted %u times in %u s; stopping"`. That matches the experiment where a queue is ignored after 2–3 hangs.

**Check first.** That recovery really has no cap: search `recover_gpu_queue` and its callers.

### D-2. Recovery zeroes slot state while earlier work may still be in flight (AUDIT)

**Exact change.** Before resetting slot state in `recover_gpu_queue()`, wait on the old queue's completion event for the last committed value (`last_committed_value()`), with a bounded 2-second `wait_for_value`. Skip the wait if the fault was `DeviceRemoved` or `AccessRevoked`. Only then reset slots and release their transients. If the wait times out, leak the slot's transients (push them to a "graveyard" vector freed at shutdown) rather than freeing memory the GPU might touch.

### D-3. A dropped fault record can strand a waiter (AUDIT)

**What is wrong.** If the feedback ring is full, a record is dropped. If it carried the fault that would end a wait, the waiter keeps waiting until G-1's long timeout.

**Exact change.** When the ring is full, do not drop silently. Set an atomic `m_feedback_overflow = true` and also store the most severe error code seen (`std::atomic<u32> m_worst_error`). `drain_feedback()` checks the flag and, if it is set, classifies `m_worst_error` as if it were a record. Raise `feedback_record_count` if it is below 64.

### D-4. Readbacks can "succeed" over data the GPU never wrote (AUDIT)

**What is wrong.** After a fault or a recovery, a readback waiter wakes (the value was "signalled" by recovery or loss handling) and copies the staging buffer even though the producing commit was discarded.

**Exact change.** Each readback records the commit value and queue epoch it waits for. On wake, if `epoch != current epoch` or the device is lost, return failure. The caller then uses the existing "no GPU data" path (keep guest memory as is) and logs once per surface.

### D-5. Upload spill chunks have no per-frame cap (VERIFIED code shape)

**Where.** `MTLCommandRecorder.cpp:4046-4075`: `spill_chunk = 16 MB`. Each overflow allocates a new chunk with `new_buffer(...)`, and nothing limits how many chunks a slot holds.

**Exact change.**

1. Add `static constexpr u64 max_spill_per_slot = 128u << 20;` next to `spill_chunk`, and a `u64 spill_total = 0;` field in `frame_slot`, reset when the slot recycles.
2. Before allocating a new chunk, `if (slot.spill_total + capacity > max_spill_per_slot)`, force a mid-frame submit (the existing "commit now" path) so the slot recycles, or return an empty allocation and let the caller take the CPU fallback. Prefer the submit; check how the ring's "full" path already handles it.
3. Add `slot.spill_total += capacity;` after a successful allocation.

On the Neo's 8 GB, 3 slots × 128 MB is the worst case, and that's acceptable. Today it's unbounded.

### D-6. GPU index conversion reads guest memory at execution time (AUDIT)

**What is wrong.** The min/max index is computed on the CPU at record time, but the compute kernel reads the guest index buffer when it executes. If the guest rewrites the indices in between, the GPU range differs from the CPU's.

**Exact change.** Copy the guest index range into the upload ring at record time (the same `upload_allocation` path other uploads use) and have the kernel read the ring copy. Then the min/max and the kernel see the same bytes. The kernel bindings don't change, only the source buffer and offset.

### D-7. `swap_bytes_batch` can return false after its dispatches ran (AUDIT, partly seen)

**Where.** `MTLCommandRecorder.cpp:401` onwards. There are early `return false` paths after line 21 of the function, which is after some dispatches may have been encoded.

**Exact change.** Validate everything first (pipeline present, every range in bounds, counts), and only then encode. After the first dispatch is encoded, the function must return `true`. Split it into `bool can_swap_bytes_batch(...)` (no side effects) and `void encode_swap_bytes_batch(...)`. Add a test that passes one invalid range among valid ones and asserts nothing is encoded.

### D-8. The depth-only dummy colour target may mismatch the pipeline (AUDIT)

**Where.** `MTLFramebuffer.cpp:244-290`, `ensure_dummy_color`, and the pipeline key for depth-only passes (C-31).

**Exact change.** Pick one format constant, for example `constexpr MTL::PixelFormat k_dummy_color_format = MTL::PixelFormatR8Unorm;`, in `MTLFramebuffer.h`. Use it in both `ensure_dummy_color` (texture descriptor) and wherever the pipeline descriptor sets `colorAttachments[0].pixelFormat` for a depth-only pass. Write mask 0 and blending off. Set its sample count to the pass sample count, which `ensure_dummy_color(cmd, m_sample_count)` already does. Add a debug `ensure()` when binding that the attachment's format equals `k_dummy_color_format`.

### D-9. JIT flush range shrinks when sections are allocated out of order (AUDIT)

**Exact change.** In the CPU-7 publish code (`ad365dfd5`), the icache flush range must be the union `[min(begin), max(end))` of every section written since the last publish, not the last section's range. Track `m_dirty_begin = min(m_dirty_begin, begin); m_dirty_end = max(m_dirty_end, end);`, flush with `sys_icache_invalidate(m_dirty_begin, m_dirty_end - m_dirty_begin)`, then reset to `{UINTPTR_MAX, 0}`.

### D-10. Weak vertex cache and FNV lanes add cost on every backend (VERIFIED commit scope)

**What is wrong.** PF-4 (`d165cd4f9`, `rsx_cache.h`) now hashes the whole vertex range with a serial multiply chain, and PF-10 (`2352e1582`, `texture_cache.cpp`) changes hash-protected sections. Both are shared code, so Vulkan and OpenGL pay too, with no measurement.

**Exact change.** Gate the new behaviour on the Metal renderer until measured: `if (g_cfg.video.renderer == video_renderer::metal4) { new path } else { old path }`, or a template flag the backend sets. Then measure on one CPU-bound title with `Perf overlay` frame times. Keep it only if the Metal win is real.

### D-11. `producer_wait` yields instead of waiting (ST-4 partial, AUDIT)

**Exact change.** Replace the yield loop with a wait on the recorder's completion event for the producer's commit value (`wait_for_value` with the B-9 `stopped` hook and a 2-second deadline per slice). Give up and take the fault path if the device is lost or the emulator stops.

---

## 4. Process, release and CI fixes (P-1 to P-6)

### P-1. Run the compile gate in CI

The scrubber's compile gate only runs when `--compile-commands` is passed, and CI never passes it.

1. In the macOS CI job (`.github/workflows/...` or `.ci/build-mac-arm64.sh`), configure with `-DCMAKE_EXPORT_COMPILE_COMMANDS=ON`.
2. Add a step: `python3 .metal4-release-scrub.py verify --compile-commands build/compile_commands.json`. Use the scrubber's real subcommand and flag names, which are listed by `--help`.
3. Make the job required for any push to `release/metal4`.

### P-2. A `workflow_dispatch` release cut

Add a workflow with `on: workflow_dispatch` and an input `dev_commit`. It checks out `metal4-dev` at that commit, runs `scrub release`, runs P-1's gate, and pushes `release/metal4` fast-forward only. It must fail if the push isn't a fast-forward. It must never use `--force`.

### P-3. Comment hygiene lint from warn to error

The release tree still has 440 internal-ID comments (`ST-2:`, `C-21:` and so on) and 322 `file:line` citations. Make the lint fail on new ones (baseline file with the current list; fail if the count grows). Then burn down the baseline in batches by rewriting each comment to state the constraint without the ID. Upstream PRs (§8) must have zero of these.

### P-4. Delete dead code

`clip_surface_write_range` is used only by its own test. Delete both.

### P-5. Fix or delete the stale implementation doc

`METAL4-REVIEW-IMPLEMENTATION.md` cites lines that no longer exist and marks L1 ("CPU timeout as loss") done, which G-1 reversed. Replace its body with a pointer to this review, or regenerate it from §1.

### P-6. Split the three giant functions (start, don't finish)

`end_draw` (1,785 lines), `emit_geometry` (1,512) and `present_frame` (856). Start with `present_frame`. Extract `acquire_drawable`, `compose_overlays`, `encode_present_pass` and `submit_present` as private member functions, in that order, each a cut-and-paste of a contiguous block with the locals it needs passed by reference. No behaviour change. Review the diff with `git diff --color-moved`.

---
## 5. Order of work for the beta

Do these in order, one commit each. After each, run the existing Metal unit tests (`ctest -R mtl` or whatever target the repo uses) on the M5 Pro.

1. B-1 prune (plus its test).
2. B-12 CRLF (so later diffs on those files are readable).
3. B-2 + B-3 interpreter guard and gating, then B-4 version bump (one bump covers all three).
4. B-5 sampler retire list.
5. B-6 single-thread drain.
6. B-7 carry.
7. B-8 depth generation.
8. B-9 stop-aware waits.
9. B-10 JIT guard depth.
10. B-11 gate WFE to Apple (or revert).
10a. B-13 hard allocation cap, then B-14 free MSL text (§2b).
11. D-1 recovery cap and epoch (the beta needs a bounded failure mode).
12. D-5 spill cap (8 GB machine).
13. P-1 compile gate in CI, then cut `release/metal4` with the scrubber's `release` subcommand.
14. The Neo validation run (§7.3).

D-2, D-3, D-4, D-6 to D-11 and P-2 to P-6 can follow during the beta.

---

## 6. Tests to add (minimum set for the beta)

Each line names the test and what it asserts. Put them next to the existing Metal tests in `rpcs3/tests/`, using the same framework (the existing tests use GoogleTest).

| # | Test | Asserts |
|---|---|---|
| T-B1 | `prune_pipeline_list_folders` | Only `v<N>` folders other than `keep` are removed; `.`/`..` and siblings survive (B-1) |
| T-B2 | Interpreter source order | In generated fragment-interpreter text, `loop_start_addr` rewrite < `instruction_count` check < `fp_instructions[ip]` (B-2) |
| T-1 | Interpreter backend matrix | VK and GL text has no `instruction_guard >`; Metal text does. Compile all three with glslang if it is available in the test build (B-3, R-2) |
| T-B4 | Generator-output hash | Hash of generator output for fixed programs equals the constant; message tells you to bump `MTL_GENERATOR_VERSION` (B-4) |
| T-B5 | Sampler retire | Eviction during an open commit defers the release; `collect()` frees it once complete (B-5) |
| T-B7 | Barrier carry | Writing pass → empty pass → drawing pass: the barrier at the empty pass's close carries the writes (B-7) |
| T-B9 | Stop-aware wait | `wait_for_value` returns `stopped` when `stopped()` flips (B-9) |
| T-B10 | JIT guard nesting | Guard, `enable_execute`, end guard, guard, write `MAP_JIT` page: no fault (B-10, macOS arm64 only) |
| T-C35 | FIFO wrap | PUT behind base and PUT wrapped: the cache span is empty or clamped, never negative (C-35) |
| T-IDX | Index convert above the routing threshold | The existing test uses 24 indices, below the kernel's threshold, so it never runs the kernel. Use ≥ threshold + 1 and only primitive types the kernel handles |
| T-D1 | Recovery cap | Four faults in 10 s declare loss; feedback with an old epoch is ignored (D-1) |

Remove or fix the CI "validation layer" job: today it sets the debug-layer variables but runs tests that never create a device. Either add one device-backed smoke test (create device, queue, an empty command buffer, commit, wait), or delete the variables so CI does not claim coverage it doesn't have.

---

## 7. Launch readiness

### 7.1 Where we are (ESTIMATE)

The original permanent-stall chain (loss deferral, no fault classification, unbounded waits) is largely closed in code. The fixes have not been shown to cure the Demon's Souls spawn hang on the A18 Pro, because nothing has been measured since they landed. The risk profile has also changed. The old risk was "hangs forever". The new risks are:

- data loss (B-1 deletes shader caches);
- GPU use-after-free (B-5);
- cross-thread races (B-6);
- silent shared-code behaviour changes (B-3, D-10, B-11).

All of them are small to fix.

### 7.2 Gates

**Opt-in beta (about 2–3 weeks):**

- B-1 to B-12 fixed, with the T-B tests from §6.
- D-1 and D-5 fixed.
- P-1: CI runs the compile gate and the release is cut from CI-verified commits.
- The Neo validation (§7.3) passes.
- Release notes say: "experimental renderer, first start rebuilds shader caches, Vulkan (KosmicKrisp/MoltenVK) remains the default".

**Default renderer (about 2–3 months):**

- The rest of Tier 1 and Tier 2: G-5, M-4, M-6, M-7, ST-3, ST-4, ST-6, the remaining C-items and the D-items.
- Tests T-1..T-19 (REVIEW-VII §9) at least for loss, ring, barriers, depth mirror and readback.
- Validation-layer CI with a device-backed smoke test.
- Measurements on the A18 Pro (X-9 and X-10 from REVIEW-VII §13): frame time, memory peak under 8 GB, thermals after 30 minutes fanless.
- No High items open in this review.

### 7.3 Neo validation run (do this yourself; I don't run RPCS3)

Use the release build on the MacBook Neo (A18 Pro, 8 GB):

1. Use a clean profile. Copy `~/Library/Application Support/rpcs3` aside, or point to a fresh config dir.
2. Demon's Souls (BLUS30443), renderer Metal 4, defaults otherwise.
3. Cold cache: start the game and load into the Boletarian Palace spawn. **Pass:** no stall longer than 2 s; no "lost device" or queue-recovery lines in `RPCS3.log`.
4. Warm cache: quit and restart. **Pass:** the log shows the pipeline lists loaded, and `shaders_cache/pipelines/vulkan` (if present before) still exists. This is the B-1 check.
5. Play 30 minutes through the first area. Record:
   - average frame time and 1% low with the performance overlay;
   - peak memory in Activity Monitor (**pass:** under 5 GB for RPCS3 on 8 GB);
   - any `Metal 4:` errors in the log.
6. Stop the emulation mid-gameplay. **Pass:** it returns to the game list within 2 s (B-9).
7. Repeat steps 3–5 with "Async Recompiler with Shader Interpreter" (the interpreter path, B-2 and B-3).
8. Save the log and overlay screenshots in `docs/research/validation/neo-<date>/` on `metal4-dev` only, not in release.

---

## 8. Upstream plan for Apple silicon

### 8.1 What upstream looks like today (from `gh`, 2026-12-09)

**Open PRs relevant to macOS and arm64:**

| PR | State | Relevance |
|---|---|---|
| [#19464](https://github.com/RPCS3/rpcs3/pull/19464) "[Mac OS X] Scheduling changes (conform to Apple's guidance for RR vs QoS policies)" by @schm1dtmac | Draft, 0 reviews, updated 2026-11-19 | Same goal as our CPU-1 and CPU-2. The author **explicitly asks for testing on "the MacBook Neo (A18 Pro, 2P 4E)"**. Touches `Utilities/Thread.cpp/.h`, `PPUThread.cpp`, `SPUThread.cpp` |
| [#18847](https://github.com/RPCS3/rpcs3/pull/18847) "AArch64: register Apple M2 Pro/Max and M3 CPU part IDs" | Open | Related to the CPU-11 P/E logging idea; no overlap with our commits |
| [#19661](https://github.com/RPCS3/rpcs3/pull/19661) "PPU LLVM: Fix VSUM2SWS" | Open | Unrelated |

**Recently merged upstream (already in our base `b42e424bf`):**

- [#20125](https://github.com/RPCS3/rpcs3/pull/20125), ARM64 GHC gateway slab to 64 KiB.
- [#20111](https://github.com/RPCS3/rpcs3/pull/20111), `memory_decommit()` race.
- [#20020](https://github.com/RPCS3/rpcs3/pull/20020), aarch64 atomic ordering.
- [#19977](https://github.com/RPCS3/rpcs3/pull/19977), CASPAL for 16-byte RMWs. This makes our CPU-9 / U-13 moot.
- [#20006](https://github.com/RPCS3/rpcs3/pull/20006), SPU AArch64 dispatcher.

**Open issues that connect to our work:**

| Issue | Connection |
|---|---|
| [#19925](https://github.com/RPCS3/rpcs3/issues/19925) Vulkan GPU hang with "Async Recompiler with Shader Interpreter" on cold caches, Demon's Souls, Adreno 830 | Same game and mode as our ST-2 work. Upstream's interpreters have no step bound. Strongest upstream case (UP-2) |
| [#18769](https://github.com/RPCS3/rpcs3/issues/18769) [macOS] [Arm] Hanging SPU compilation threads ("too sleepy") | Possibly related to CPU-1 (SPU LLVM worker QoS). **Hypothesis only**: needs a repro before claiming a fix |
| [#19870](https://github.com/RPCS3/rpcs3/issues/19870) Ni no Kuni too dark: Apple's compiler drops `clamp16` half round trips | **Not** fixed by our C-25 (C-25 changes the NaN/inf paths, not `clamp16`). A bit-exact `clamp16` is new work (UP-7) |
| [#19814](https://github.com/RPCS3/rpcs3/issues/19814), [#19815](https://github.com/RPCS3/rpcs3/issues/19815), [#19869](https://github.com/RPCS3/rpcs3/issues/19869) BioShock / Batman on MoltenVK | Apple-compiler and TBDR behaviour, same class of problems our Metal backend handles; no direct commit to upstream |
| [#19617](https://github.com/RPCS3/rpcs3/issues/19617) emulated conditional rendering culls all draws until the predicate buffer exists | A Vulkan bug; our C-4 handles the same case in Metal. Could be a small Vulkan PR, but not from our code |
| [#19610](https://github.com/RPCS3/rpcs3/issues/19610) ZCULL late-fault deadlock on 16K-page hosts | Open upstream; related to our ST-6 tracing only. Not ready |
| [#19939](https://github.com/RPCS3/rpcs3/issues/19939) SPU LLVM frames bigger than the gateway scratch | Upstream is handling it (#20125 and the patch in the issue); not ours |
| [#18429](https://github.com/RPCS3/rpcs3/issues/18429) ASan stack-buffer-underflow in `atomic_wait_engine::notify_all` on Apple ARM64 | Unknown relation to CPU-7. Only cite it if a trace links them |

**Not upstreamable in pieces:** the Metal 4 backend itself (about 48k lines). Upstream's macOS direction is Vulkan via KosmicKrisp and MoltenVK. Raise Metal as an RFC discussion only after the default-renderer gates in §7.2 are met.

### 8.2 How to cut any upstream PR (same steps every time)

1. Fetch upstream and branch from it. Switch in place; don't create a worktree:

```bash
cd /Users/aa77982/PersonalWS/rpcs3
git stash -u                         # only if the tree is dirty
git fetch https://github.com/RPCS3/rpcs3.git master
git switch -c up/<short-name> FETCH_HEAD
```

2. Bring the change over with `git cherry-pick -x <commit>`, or with `git show <commit> -- <paths> | git apply -3` when only part of a commit belongs.
3. Clean it:
   - Remove every internal ID from comments (`CPU-2:`, `ST-2:`, `C-25:`, `REVIEW...`, `file:line` citations). Rewrite each comment to state only the constraint.
   - Keep CRLF where upstream has CRLF: run `git diff --stat` and confirm the line counts are small.
   - Run `clang-format` only on the lines you changed (`git clang-format FETCH_HEAD`), never on whole files.
4. Build upstream-style on the M5 Pro (the user builds; I don't), and test the claim the PR makes.
5. Commit as `hsaka -1.0 <340957754+hsakaminusone@users.noreply.github.com>`. Push to `origin` (`hsakaminusone/rpcs3`) and open the PR:

```bash
git push -u origin up/<short-name>
gh pr create -R RPCS3/rpcs3 --head hsakaminusone:up/<short-name> --base master \
  --title "<title>" --body-file /tmp/pr-<short-name>.md
```

6. Switch back with `git switch metal4-dev && git stash pop` (if you stashed).

PR body template (`/tmp/pr-<short-name>.md`):

```markdown
## Problem
<one paragraph, user-visible symptom + root cause, link the issue>

## Change
<what the code does now, 3–5 bullets>

## Testing
<hardware (e.g. MacBook Neo A18 Pro / M5 Pro), macOS version, games and settings, before/after numbers or logs>

## Risk
<what other platforms see; why it is safe>
```

### 8.3 Candidates, in order of value and readiness

#### UP-1. Help land [#19464](https://github.com/RPCS3/rpcs3/pull/19464) (QoS scheduling) with Neo data, and offer CPU-1 and CPU-2 into it

- **Why first:** an upstream author is already doing the work and asked for exactly the hardware you have. A review with data is more likely to land than a competing PR.
- **Steps:**
  1. `gh pr checkout 19464 -R RPCS3/rpcs3 --branch up/pr-19464` (switches in place).
  2. Build and run on the Neo: Demon's Souls and one SPURS-heavy title. Record fps and 1% lows with and without the PR, and check whether SPU LLVM compilation finishes (the [#18769](https://github.com/RPCS3/rpcs3/issues/18769) symptom).
  3. Compare the PR's `Utilities/Thread.cpp` against our `febadd0f6` (CPU-2: restore the saved QoS class when a priority scope ends; 41 lines in `Thread.cpp/.h`). If the PR's scoped priority change does not restore the previous QoS class, post a review comment with our restore logic as a suggestion block.
  4. Suggest our `84fe18441` (CPU-1: SPU LLVM compile workers below the interactive class; 7 lines in `SPUCommonRecompiler.cpp`) as an addition, because compile workers at user-interactive starve the SPU threads on 2P+4E.
  5. Post the numbers as a PR comment: `gh pr comment 19464 -R RPCS3/rpcs3 --body-file /tmp/19464-neo.md`.
- **Don't include:** CPU-13 (affinity hint removal) unless the PR author agrees. It is a separate behaviour change.

#### UP-2. Bounded shader interpreters (fixes the hang class in [#19925](https://github.com/RPCS3/rpcs3/issues/19925))

Split into three PRs:

- **UP-2a: fragment interpreter address guard, all backends.** Take only the address check (`uint(ip) >= instruction_count`, placed after the flow-control rewrites as in B-2) and the `instruction_count` uniform plumbing for VK and GL (`VKShaderInterpreter.cpp:414`, `GLShaderInterpreter.cpp:438` in our tree; confirm upstream has or lacks them). No step cap. This is pure memory safety.
- **UP-2b: step cap on Vulkan.** Emit `#define MTL_INTERPRETER_MAX_STEPS 4096u` from `VKShaderInterpreter.cpp`. Rename it `INTERPRETER_MAX_STEPS` for upstream. Explain the trade-off: a pathological program renders wrong instead of hanging the GPU. Ask the #19925 reporter (Adreno 830) to test.
- **UP-2c: compiled vertex program loop bound (ST-7).** Our ST-7 change is in the vertex decompiler path. Find it with `git log -S "while (true)" b42e424bf..metal4-dev -- rpcs3/Emu/RSX/Program/` and port only the shared part.
- **Prerequisites:** B-2 and B-3 fixed on our side first, so the upstream version is the corrected one.

#### UP-3. FIFO PUT-wrap guards (C-35)

- **Commits:** `ec251e1ef` and `4b8bb8b36`, both only `rpcs3/Emu/RSX/RSXFIFO.cpp` (about 25 lines).
- **Steps:** cherry-pick both into one branch and squash. In the PR, describe the failing case: PUT behind the cache base, or PUT wrapped, giving a negative or oversized span. Add a unit test if upstream has a FIFO test target; otherwise describe the trace.
- **Check first:** that upstream `RSXFIFO.cpp` at FETCH_HEAD still has the unguarded subtraction. If upstream rewrote it, drop this.
- **Not Apple-specific,** but cheap and low risk.

#### UP-4. NaN and infinity exactness under relaxed math (C-25)

- **Commit:** `fa28c62e4`, `FragmentProgramDecompiler.cpp` only (28 lines). It replaces `val * 1e35` and the `not(greaterThan(abs(x), 0))` NaN test with bit-level tests, so fast-math compilers (Apple's MSL compiler under MoltenVK and KosmicKrisp, and others) can't fold them.
- **Value:** correctness on any fast-math driver. There's no linked issue yet: find a title where NaN or inf propagation matters, or show the folded output with `spirv-cross` to MSL and Apple's `metal` compiler at `-ffast-math`.
- **Risk:** VK and GL output changes; shader caches rebuild. Upstream bumps its own cache version when the decompiler changes; follow whatever they do.

#### UP-5. JIT write-guard nesting and complete publish (CPU-7)

- **Commits:** `ad365dfd5` (10 files, +240/−128) and `c640d0d98`. Too big as is.
- **Split into:**
  - **UP-5a:** `jit_write_guard` nesting counter plus the B-10 fix, in `Utilities/JIT.h` only.
  - **UP-5b:** publish (icache invalidate) on every code path in `JITASM.cpp` and `JITLLVM.cpp`, with the D-9 union-range fix.
  - **UP-5c:** the PPU resolver change from `c640d0d98`.
- **Evidence needed:** a crash or illegal-instruction trace on Apple silicon fixed by each part. Candidates to check: [#15861](https://github.com/RPCS3/rpcs3/issues/15861) "Illegal instruction crash on Motorstorm" and [#18429](https://github.com/RPCS3/rpcs3/issues/18429). Don't claim them without a repro.

#### UP-6. Game Mode plist keys

- **Change:** in `rpcs3/rpcs3.plist.in`, add after `NSHighResolutionCapable`:

```xml
	<key>LSApplicationCategoryType</key>
	<string>public.app-category.games</string>
	<key>LSSupportsGameMode</key>
	<true/>
```

  Do **not** include our `@RPCS3_METAL_CAPTURE_PLIST@` line.
- **Value:** macOS Game Mode (CPU and GPU priority, lower Bluetooth latency for controllers) when fullscreen.
- **Test:** fullscreen a game. The Game Mode icon appears in the menu bar.

#### UP-7. New work: bit-exact `clamp16` for non-native-half hosts ([#19870](https://github.com/RPCS3/rpcs3/issues/19870))

Not from our existing commits. Apple's compiler removes `unpackHalf2x16(packHalf2x16(x))`. Replace it with integer rounding the compiler can't fold:

```glsl
vec4 clamp16_exact(vec4 x)
{
	// Round f32 to the nearest f16-representable value (ties to even) with integer ops.
	uvec4 u = floatBitsToUint(x);
	uvec4 mag = u & 0x7fffffffu;
	uvec4 sign = u & 0x80000000u;
	// Normal f16 range: drop 13 mantissa bits with round-to-nearest-even.
	uvec4 r = mag + 0x00000fffu + ((mag >> 13) & 1u);
	r &= 0xffffe000u;
	// Overflow to infinity (f16 max is 65504 = 0x477fe000), keep NaN.
	r = mix(r, uvec4(0x7f800000u), greaterThanEqual(r, uvec4(0x47800000u)));
	r = mix(r, mag, greaterThan(mag, uvec4(0x7f800000u)));
	// f16 denormals (below 2^-14 = 0x38800000) flush to zero here; match whatever
	// the existing clamp16 path does for denormals before shipping.
	r = mix(r, uvec4(0u), lessThan(mag, uvec4(0x38800000u)));
	return uintBitsToFloat(r | sign);
}
```

Use it in `FragmentProgramDecompiler.cpp` where `clamp16` is defined for non-native-half hosts (upstream line ~938). Test against the reporter's Ni no Kuni scene on MoltenVK. KosmicKrisp already renders it right, so it's the reference. Verify on a few values on the CPU first: write the same function in C++ and compare it with `_cvtss_sh` or `__fp16` round trips for all 2^32 inputs (it takes seconds).

#### Hold (don't upstream yet)

| Item | Why held | What would unblock it |
|---|---|---|
| CPU-6 128-byte reservation stride (`2feb344cd`, 6 files) | Changes SPU and vm layout on every platform; no numbers | Reservation-miss or `perf` counts on a SPURS title, x86 and arm64, before and after |
| CPU-4 WFE `busy_wait` | B-11: safe on macOS (measured, 1 µs event stream) but Linux's 100 µs event stream oversleeps | Upstream only the `__APPLE__`-gated form, with the probe numbers |
| PF-4 / PF-10 hashing | D-10: costs VK and GL | Frame-time numbers showing no regression on VK |
| CPU-15 PGO CMake flow | Low value upstream; maintainers would need a training workload | An upstream request |
| CPU-13 affinity hint removal | Behaviour change, overlaps #19464 | The #19464 author's agreement |
| ST-6 / [#19610](https://github.com/RPCS3/rpcs3/issues/19610) 16K-page ZCULL | Our side is tracing only | An actual fix |
| Q-7 4 KB-page process mode | **Not possible upstream.** CI signs ad hoc, there's no developer account, and an ad-hoc app that claims the entitlement is killed at launch (tested) | Nothing on RPCS3's side. Only viable for a fork with its own paid team |

---

## 9. REVIEW-VII items still pending (brief)

This is the short list of what remains from REVIEW-VII after the 36 fix commits. Details are in REVIEW-VII under each ID.

- **Stall and loss:**
  - ST-3: keep the queue after a single fragment watchdog kill; today a hang always recreates the queue.
  - ST-4: event wait in `producer_wait` (D-11).
  - ST-5, ST-8: finish and test.
  - ST-6: a real fix, not just tracing.
  - G-5: shutdown on loss.
  - G-11, G-16, G-17.
- **Correctness:**
  - C-1, C-2: B-7 and B-8.
  - C-5, C-8, C-9, C-12, C-17, C-21 (B-6), C-29 (B-5).
  - C-18, C-36.
- **Memory:**
  - M-1: D-5.
  - M-2, M-5: budget reporting and pressure response.
  - M-4, M-6, M-7: shrink pools and caches under pressure, purgeable state for idle heaps, global budget on 8 GB.
- **Performance:**
  - PF-1 (readback path), PF-2, PF-3, PF-6, PF-7, PF-8, PF-12.
  - PF-4 and PF-10 (D-10).
- **Settings and UX:**
  - S-1 to S-3 (renderer-specific settings surface).
  - H-2 (switch banner).
  - N-9, N-13.
- **CPU:**
  - CPU-3: SPU yield replacement (upstream U-10 candidate once measured).
  - CPU-5, CPU-8.
  - CPU-10, CPU-11: P/E logging and SPU worker placement.
  - CPU-12: PPU region translation, the largest single CPU win, Tier 3.
  - CPU-14, CPU-16, CPU-17, CPU-19.
  - The `cond_handle` and `root_info` 128-byte alignment from CPU-6.
- **Tests:** T-1 to T-19 (§6 is the beta subset).
- **Release engineering:** P-1 to P-6 above. The remaining RE items from REVIEW-VII §12 (signing and notarisation flow, crash reporting, symbol upload) are needed before a public default.
- **Experiments:** X-9 to X-16 from REVIEW-VII §13, especially X-9 and X-10 on the A18 Pro (frame time and memory under the fixed stall path).

---

## 10. Source ledger

- **Code verified today:**
  - `MTLGSRender.cpp:103-142` (B-1), `File.cpp:2431` (readdir) and `:2845` (callers filter dot entries).
  - `FragmentInterpreter.glsl:727-788` (B-2, B-3), `MTLShaderInterpreter.cpp:308`, `VertexInterpreter.glsl:464`.
  - `MTLDevice.h:86` and `MTLDevice.cpp:79,85` (B-4).
  - `MTLSamplerState.cpp:451-478`, `MTLSamplerState.h:139-166` and `MTLResourceManager.h:260-300` (B-5).
  - `MTLGSRender.cpp:1011-1019`, `MTLCommandRecorder.cpp:2549, 2853, 4570, 4802-4814` (B-6).
  - `MTLCommandRecorder.cpp:4528-4543` (B-7).
  - `MTLSurface.h:75-93`, `note_depth_write()` call sites in `MTLDrawPrepare.cpp:1382` and `MTLGSRender.cpp:1545`, the surface writers at `MTLSurface.cpp:341, 613, 805, 849, 891, 1187, 1230` (B-8).
  - `MTLTimeline.h:25-83` and `MTLCommandRecorder.cpp:2540-2553` (B-9).
  - `Utilities/JIT.h:462-519` (B-10).
  - `rpcs3/util/asm.hpp:211-230` vs upstream `b42e424bf` (B-11). WFE latency and fault cost measured by `/tmp/research/probe4k/wfe_fault.c`, 4K spawn gate by `/tmp/research/probe4k/probe.c` (macOS 27.2.1, M5 Pro). XNU `wfe_timeout_configure()` (1 µs event stream).
  - `MTLDevice.cpp:1098-1140`, `MTLPresentFrame.cpp:932-945`, `MTLResourceManager.cpp:133-160,1081-1091` (B-13). `MTLProgramPipeline.h:113-125`, `MTLProgramPipeline.cpp:802-820,1298,1330-1345` (B-14). `system_config.h:187`, `MTLShader.cpp:37-49`, `MTLDevice.cpp:440,454` (Q-5, Q-6).
  - External: Mesa/KosmicKrisp `0db4e290a0a` (95% cap), `371ed096596` (concurrent compiler), !46565 / FB25499479, !46688, !45568, issues #16920, #16923, #16924, #16686; Wine `a5c374e572` and `4fd5fe153c` (4K pages, macOS 27 requirement). Clones in `/tmp/research`.
  - CRLF counts on the three files at HEAD vs `b42e424bf` (B-12).
  - `MTLCommandRecorder.cpp:4040-4075` (D-5), `MTLFramebuffer.cpp:244-290` (D-8).
  - Commit file lists for every UP candidate. The `fa28c62e4` diff confirms C-25 does not touch `clamp16`.
- **Audit passes (from the previous session, not re-run):** [stall and loss](f0de0241-539c-4972-88a4-78b5ac8ec971), [barriers and memory](f0d8fb21-00b1-43a8-82f4-14f5b1a18edf), [shader, draw and present](985e1fab-03a8-4fe5-9ecb-ec3e46e39c7d), [CPU and JIT](1fefaa79-e63c-4c75-8575-b091da01204a), [release and tooling](2b125f04-e04e-4032-b24b-de6a8cfbb69b).
- **Upstream data:** `gh pr list`, `gh pr view 19464`, `gh issue list --search ...` and `gh issue view` against `RPCS3/rpcs3` on 2026-12-09. Upstream tip `b42e424bf` equals our merge base.
- **Previous reviews:** REVIEW-VII (`docs/research/review/METAL4-BACKEND-REVIEW-VII.md`, commit `082fa5ddb`) and the earlier REVIEW, PART2, PART3, FINAL, VI and CPU-NATIVE documents it audits.
