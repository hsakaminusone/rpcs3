# Metal 4 Backend Review X: the IX fix series and an end-to-end workflow trace

**Scope.** This review has two parts:

1. **The fix series.** The 30 commits `0dd919c0a..89f8ce6db` on `metal4-dev`. They implement the REVIEW-IX recipes (H-1 to H-4, M-1 to M-9, L-1 to L-13), plus two new changes: a guest-fault counter (`2a1480c7f`) and a direct depth-attachment read (`4f3a24411`).
2. **The workflow trace.** One frame's whole life through the backend at `89f8ce6db`:
   - device and queue setup, frame-slot recycling, command-buffer pooling and commits;
   - the commit-feedback ring and the GPU fault policy;
   - guest semaphore labels, the ZCULL occlusion queries and texture readbacks;
   - the guest page-fault hand-off;
   - the present hand-over and the present thread;
   - resource lifetimes, and residency across queue recovery.

**Method.** Static review only. Every diff was read against the IX recipe it claims to implement, and every path was followed to its callers and consumers. Nothing was built or run. Line numbers are at `89f8ce6db`.

**Labels.** VERIFIED means read in the code with the full path traced. REASONED means it follows from the code plus documented Metal or hardware behaviour that was not measured here.

## How to read this document

Each finding uses the recipe format: *What is wrong / Where / Why / Exact change / How to check / Commit message*. "Exact change" in §2–§4 is the summary. **§9 has the patch-level fix for every finding**: each file and function touched, the code to add or change, and the order to land it in.

| Section | Contents |
|---|---|
| §0 | Verdict, the common root cause, the fix order |
| §1 | What landed correctly, and which workflow areas were checked and found sound |
| §2 | High-severity findings (X-1 to X-7) |
| §3 | Medium findings (X-8 to X-13) |
| §4 | Low findings and cleanups (X-14 to X-23) |
| §5 | One design that fixes X-1, X-2, X-5, X-6 and X-12 together: the dropped-commit ledger |
| §6 | Tests to add |
| §7 | Workflow map: the path one frame takes, as traced |
| §8 | Source ledger |
| §9 | Detailed fixes: patch-level code for X-1 to X-23, in landing order |

---

## 0. Summary

### 0.1 Verdict

**The fix series is mostly good.** 21 of the 30 commits implement their IX recipe correctly with no defects. All four IX high-priority items are fixed correctly: H-1 (vertex step cap), H-2 (teardown waits), H-3 (STVLX/STVRX partial stores) and H-4 (IBTC removal). The series still introduced or left four bugs:

- a stale pass serial in the new direct depth read (X-4);
- two flaws in hang recovery (X-5, X-6);
- a constant Metal cache fingerprint (X-7).

**The workflow trace found three high-severity problems in the existing design:**

- **A hang the backend "survives" can freeze the game (X-1).** The dropped commit's semaphore-label writes are never delivered, but every wait reports success.
- **A dropped commit's readbacks and occlusion results are reported as valid (X-2).** The guest receives stale bytes and "0 samples visible".
- **Present snapshots leak without bound whenever the present thread falls behind (X-3).** That includes a minimized or hidden window. On the 8 GB MacBook Neo this ends in an out-of-memory kill.

### 0.2 The common root cause

On a single GPU hang, the backend keeps the queue. It then **advances the completion event from the CPU** past the dropped commit, so that no waiter blocks forever (`advance_completion`, `MTLCommandRecorder.cpp:3279-3292`, called from the fault policy at `:5520-5562`). Every consumer of the timeline reads "the event reached V" as "the work of commit V happened":

- slot recycling;
- label waits (`sync_label`);
- texture readbacks (`flush_deferred_readback`);
- ZCULL query readiness (`query_ready`);
- the hang-invalidation record (`take_hang_invalidations`).

After a hang that is false, and nothing records which values were dropped. The code's own comment states the rule the policy then breaks:

```5380:5384:rpcs3/Emu/RSX/MTL/MTLCommandRecorder.cpp
			// A GPU error is a lost device, not a completed commit.  The
			// completion counter must not advance, or the query gate would read a
			// result the GPU never produced.  Metal's own text goes into the reason:
			// the fatal line is the one that reaches the log even when the process is
			// killed before the error line flushes, and a generic reason there hid
```

X-1, X-2, X-5, X-6 and X-12 are all symptoms of this. §5 designs one fix for all five: a ledger of dropped commits that every consumer consults.

### 0.3 Fix first (in this order)

1. **X-7:** add the missing `${}` in `rpcs3/Emu/CMakeLists.txt:148`. One character, and it restores pipeline-cache invalidation.
2. **X-3:** per-flip tickets for present releases. Without this the Neo runs out of memory as soon as the window is hidden.
3. **§5 dropped-commit ledger:** fixes X-1 (label replay), X-2 (readback and ZCULL), X-5 (earliest fault) and X-6 (record eviction).
4. **X-4:** record the depth-write pass after the draw's pass is known.
5. **X-8:** deduplicate same-address labels in a batch.
6. **X-12, X-13:** the timeline-regression race and the present-recovery cascade.
7. **X-9, X-10:** widen the fingerprint inputs, and scope their defines to the files that read them.

### 0.4 Device note

`native_depth_bounds = supportsFamily(Apple10)` (`MTLDevice.cpp:629`), and Apple10 means M5/A19. **The MacBook Neo's A18 Pro is Apple9**, so every depth-bounds-tested draw there takes the emulated path, which X-4 breaks. The M5 Pro dev host uses native depth bounds and will not reproduce that case. Test X-4 on an M1–M4 or A18 machine, or force `native_depth_bounds = false`.

Hangs (X-1, X-2) are also far more likely on the A18 Pro: it has a per-draw GPU watchdog, which REVIEW-IX L-11 tiles the interpreter around, and that watchdog is exactly what the single-hang recovery exists to survive.

---

## 1. Verified correct

### 1.1 The fix series

| IX item | Commit(s) | Notes |
|---|---|---|
| H-1 | `89e7adb3c` | `MTL_INTERPRETER_MAX_VP_STEPS 4352u` defined in `build_vertex_glsl`. `VertexInterpreter.glsl` tests it with `#ifdef`. `MTL_GENERATOR_VERSION` 8, and the hash was re-pinned. |
| H-2 | `4cd5ae811` | `wait_purpose {frame, teardown}` plus `stop_predicate_for` (`MTLCommandRecorder.cpp:39`). Shutdown passes `teardown` and `drain_seconds`. `adopt_queue` still checks `Emu.IsStopped()`, which is correct for recovery. |
| H-3 | `cb9fa8c07` | `emit_partial_vector_store` issues at most one aligned 1/2/4/8-byte store each, plus the full store at offset 0. Traced by hand for offsets 0, 1, 3, 7, 8 and 15. It is branchy, but the guest sees only bytes it stored. |
| H-4 | `6cdeee4d9` | IBTC and `__ibtc_epoch` removed. Object name is now `v12-`. |
| M-1 | `72030b917` | `index_cpu` is set at all five `has_index_buffer = true` sites. `draw::aligned_subrange` clamps to the ring. |
| M-2 | `a2c7766cd` | `msl_for_compile()` returns a local built under `m_translation_mutex`, with no re-entrant lock path. |
| M-3 | `676af1c47` | Memoryless textures are exempt from the cap. See X-17 for the follow-up `89f8ce6db`. |
| M-6 | `fc4f305fe`, `52d83699c` | Backend capability flags. The config is filled at `MTLGSRender.cpp:432`, before its first use at `:443`. |
| M-7 | `a38c8d8f9` | `pending_queue` is adopted on the present thread. Retired queues live until device teardown (`MTLDevice.cpp:305`), so there is no use-after-free. |
| L-1, L-2, L-3 | `ed2d339d4`, `86a4e6e1f`, `25cf508df` | The L-2 record is written under the lock before `m_feedback_overflow.store` (`MTLCommandRecorder.cpp:5153-5163`). |
| L-7, L-8 | `e7dcd7a82` | `RPCS3_CPU_NATIVE_TIER` defaults to OFF. The default build has no references into the tier. |
| L-9 | `8df5cf9f5` | The `dynamic` flag is gone. |
| L-11 / M-9 | `0b016972a`, `842bdab2f` | Cost-based tile gate using `fp_metadata.weighted_instruction_count`. `rep_count` is an upper bound, so the estimate is safe. See X-15. |
| L-12 | `09852c7fd`, `d718515a0` | The tier is latched once in `device::init`. Correct, but see X-16. |
| L-13 | `d5c77dac8` | The coverage map is dropped. See X-14: the epoch left behind has no reader. |
| (new) | `2a1480c7f` | Fault counter. `Thread.h` includes `util/atomic.hpp`, and the counter is read only when diagnostics are on. Nits in X-19. |

### 1.2 Workflow areas checked and found sound

| Area | What was checked |
|---|---|
| Slot lifecycle | `begin_frame` (`MTLCommandRecorder.cpp:3124-3236`) drains feedback, waits for the slot with a bound, and then resets the allocator. A slot that never reported is not recycled: the device is declared lost instead. |
| Command-buffer pool | `next_buffer` (`:3540-3603`) waits for the slot's last commit before resetting the allocator at 64 buffers, while `buffer_open == false`, so every pooled buffer is committed. |
| Commit and feedback | One `MTL4CommitOptions` per commit (`:5039`). The submit record is published *before* `commit()`, so feedback delivered synchronously resolves. The feedback ring is single-producer/single-consumer, and on overflow the most severe fault is kept (`:5136-5164`, `:5227-5252`). The epoch check ignores feedback from a replaced queue (`:5313`). |
| Label deadline | A label staged with no later pass boundary is committed by the core's idle local task (`MTLSync.cpp:314-323`, called from `RSXThread.cpp:813/930`). |
| Present hand-over | The snapshot always takes the hold (`MTLPresentFrame.cpp:711`). Every exit path settles it (`:1949`) or abandons it (`:1810`, `:1832`, `:1956`, `:1997`), so the count is balanced. The composition waits on the RSX value the request carries (`:2034`). The scene is submitted before the request is queued (`:1490-1494`). |
| Residency during recovery | Both recovery paths move the RSX persistent set (`MTLGSRender.cpp:899`, `:963`) and the present set (`MTLPresentFrame.cpp:1899`). |
| Guest page faults | Requests sit in a list, so a node stays valid across the unlock. The DMA-offloader spin observes device loss and emulator stop (`MTLSync.cpp:416-420`). |
| Readback commit-on-map | A speculative copy is committed only when mapped (`MTLTextureCache.cpp:1465-1487`), and the wait targets the copy's own commit. |
| ZCULL | A counter is reused only after both its end value and its last predicate read have passed (`MTLZCULL.cpp:440-474`). Boolean or counting mode is re-emitted per encoder generation (`:234-246`). Tiled interpreter draws accumulate correctly, because the mode is applied once before the tile loop (`MTLDrawEmit.cpp:1418`). |
| Encoder barriers | Every encoder close emits a queue-scope producer barrier, and empty-pass producers are carried forward (`MTLCommandRecorder.cpp:4890-4918`). |

---

## 2. High severity (X-1 to X-7)

### X-1. A hang the backend "survives" drops that commit's semaphore labels, and the game can freeze (VERIFIED code, REASONED impact)

**What is wrong.** Guest semaphore releases are written by the GPU. `release_GCM_label` stages the value (`MTLSync.cpp:185`), and `flush_label_writes` copies the staged batch into guest memory at the **end of the commit** (called from `commit_open_buffer`, `MTLCommandRecorder.cpp:3713`; copies at `:4720-4739`).

When that commit hangs, Metal aborts it, so the copies never run. The fault policy then advances the completion event past the commit (`:5529`), and the queue is kept. So:
- `sync_label` (`:4593-4675`) awaits the slot and reports `waited = true`;
- `on_semaphore_acquire_wait` finds nothing pending (`MTLSync.cpp:74`);
- nothing ever writes the value.

The queue epoch changes only when a queue is replaced (`adopt_queue`, `:3332`), so nothing can tell that the label was lost. A guest PPU thread polling the label, or an RSX semaphore acquire on it, then waits forever.

**Where.** `MTLCommandRecorder.cpp:3696-3744` (commit), `:4527-4579` (staging), `:4593-4675` (wait), `:4688-4767` (flush), `:5520-5562` (fault policy). `MTLGSRender.cpp:1067-1078` (single-hang handling).

**Why.** A dropped commit owes the guest its side effects. The surface writes are handled (by invalidation), but labels are guest-visible state that only the dropped commit was going to write.

**Exact change.** Part of the §5 ledger:
1. In `write_label`, also record `{address, value}` in the slot's label list. `slot.labels` holds the address today; make it `struct staged_label { u32 address; u32 value; u64 commit; }`, with `commit` filled at `commit_open_buffer` for every entry at index ≥ `committed_label_count`.
2. When the ledger records a dropped commit V (hang, ignored or default fault), collect every `staged_label` with `commit == V`, from all slots, in staging order.
3. On the RSX thread, in `begin_frame` right after the queue-fault handling (`MTLGSRender.cpp:1067`), write them from the CPU: `vm::_ref<u32>(address) = value`. The value is already in guest byte order (`MTLSync.cpp:178`). No GPU work remains to order them against: the commit is gone and later commits don't depend on it.
4. Log one line per replay, with the count.

**How to check.**
- Unit test, recorder logic only: stage labels A=1 and B=2 into commit 10, feed a hang for 10, and assert that the replay list is `[(A,1),(B,2)]`.
- Field: force a hang (the interpreter step cap set very high on an Apple9 device), and confirm that the game continues past the recovery instead of stalling on `sync/semaphore waits`.

**Commit message.** `rsx/metal4: replay the label writes of a dropped commit on the CPU`

---

### X-2. Readbacks and occlusion results from a dropped commit are reported as valid (VERIFIED)

**What is wrong.** The same advanced event satisfies two more consumers.

- **Texture readback.** `flush_deferred_readback` rejects a copy only when the queue *epoch* changed or the device is lost (`MTLTextureCache.cpp:1496-1497`). After a single hang the epoch is unchanged, `await_readback_value` returns true, and `map_synchronized` hands the guest the staging buffer (`:1549-1586`). Staging buffers come from a reuse pool (`:1371-1395`), so the bytes can be **a different texture's earlier readback**, written into guest memory as if the GPU had produced them.
- **ZCULL.** `query_ready` is `signaled_value() >= end_value` (`MTLZCULL.cpp:329-340`). The counter was zeroed at query begin (`:307`), so `get_occlusion_query_result` reports 0 samples (`:399-400`). The guest then skips geometry that is visible: objects pop out for a frame or flicker.

**Where.** As above, plus `MTLCommandRecorder.h:315` (`await_readback_value`).

**Exact change.** Part of the §5 ledger. Consult `recorder.dropped(value)`:
- in `flush_deferred_readback`, treat `dropped(m_readback_value)` exactly like `stale`;
- in `zcull::get_occlusion_query_result`, when any commit in `[entry.begin_value, entry.end_value]` was dropped, report `-1` (the "unknown / visible" sentinel the code already uses at `:361`) and release the counter. Store `begin_value = open_commit_value()` in `begin_occlusion_query`.

**How to check.** Unit test: a readback published at commit 10, a hang on 10, then a map must return `nullptr`. A query spanning 9..11 with 10 dropped must report -1.

**Commit message.** `rsx/metal4: fail readbacks and report unknown occlusion for commits a hang dropped`

---

### X-3. Present snapshots leak without bound when the present thread falls behind (VERIFIED code, REASONED trigger)

**What is wrong.** Every resource the present queue reads is released through one global gate. `external_fence_ready()` is true only when **no** composition hold is outstanding *and* the last settled present value has been signalled (`MTLResourceManager.cpp:1339-1354`). Releases from `defer_release_present` are marked `external` and collected only when that gate is open (`:1390-1394`).

Each flip takes a hold in `snapshot_present_source` (`MTLPresentFrame.cpp:711`), and only the composition releases it. The present queue keeps up to two requests plus the one being composed (`:1825-1836`). Whenever the game flips faster than the present thread composes, the hold count never reaches zero. That happens with:
- the frame limiter off, or content above the display's refresh rate;
- a minimized, occluded or hidden window, where the drawable wait blocks (the code lists these cases itself at `:1816-1818`).

The consequences:
1. `ring_reusable` (`:710`) is false on every flip, so every flip allocates a **new full-size private texture** (`acquire_snapshot` → `make_snapshot`, `:714-722`, `:804-805`). With stereo that's two.
2. Each one goes to `defer_release_present` (`:847-849`), whose entries are never collected while the gate is shut.

At 1280×720 that is about 3.7 MB per flip, and about 15 MB per flip at 2× resolution scale. A minimized window running at 60 fps therefore leaks roughly 0.2–0.9 GB per second until the process is killed.

**Where.** `MTLResourceManager.cpp:1292-1354`, `:1356-1411`. `MTLPresentFrame.cpp:697-888`, `:1793-1863`, `:1865-1963`.

**Why.** One counter can't tell "the composition that reads *this* object finished" from "every composition finished". An object read by composition N becomes free once N completes, no matter how many later compositions are outstanding.

**Exact change.** Replace the shared count with per-flip tickets.
1. `u64 resource_manager::hold_external()` returns `++m_external_ticket`. The snapshot stores it in the request (`request.release_ticket`).
2. `defer_release_present(allocation, ticket)` stores the ticket in the entry, in place of the `external` flag.
3. `settle_external(ticket, event, value)` and `abandon_external(ticket)` record completion per ticket. Requests are composed and dropped in queue order, so a small ring of `{ticket, event, value, settled}` entries indexed by `ticket % N` is enough, with N = queue depth + 2.
4. In `collect_releases`, an entry with ticket T is free when ticket T is settled (or abandoned) **and** `event->signaledValue() >= value`.
5. `ring_reusable` becomes "the ticket that last used this ring entry is complete", tested per entry and not globally.
6. Defence in depth: cap outstanding transient snapshots (for example at 4). Past the cap, drop the composition with the existing "could not be created" path (`:865-866`) rather than allocating.

**How to check.**
- Unit test: hold tickets 1, 2 and 3. Release object A under ticket 1 and settle ticket 1 with a signalled value. A must be collected while tickets 2 and 3 are still held.
- Field: run with the frame limiter off and the window minimized for 60 s, and watch `allocated B` in the diagnostics line. It must stay flat.

**Commit message.** `rsx/metal4: release present snapshots per composition ticket, not on a global idle gate`

---

### X-4. The direct depth read sees stale depth, because a depth write is recorded against the previous pass (VERIFIED, high on Apple9 and earlier)

**What is wrong.** `4f3a24411` lets a draw sample the depth attachment directly when no draw in the target pass has written depth (`depth_written_in_pass(target_pass)`, `MTLDrawPrepare.cpp:2470-2471`). The write mark comes from `note_depth_write(frame.recorder.pass_serial())` at the very top of `end_draw`. The pass serial increments only inside `command_recorder::open_pass` (`MTLCommandRecorder.cpp:4052`), and this draw opens its pass about 1150 lines later (`MTLDrawPrepare.cpp:2538`). So a depth-writing draw that **opens** pass P+1 records P.

Then take a later draw in P+1 with depth writes off and emulated depth compare or bounds. It finds `depth_written_in_pass(P+1) == false`, binds the attachment itself, and reads memory. The depth written in P+1 is still in tile memory and isn't stored until the pass ends, so the read returns the depth from before the pass. This is a common pattern: the first draw of a pass lays down depth, and later draws read it for light volumes and soft edges.

**Where.**

```1385:1394:rpcs3/Emu/RSX/MTL/MTLDrawPrepare.cpp
		// A draw that can write depth invalidates the depth-input mirror.
		// The shared write serial only bumps once per framebuffer bind, so it
		// cannot serve as a depth generation.  Bump per depth-writing draw.
		if (m_ctx->draw_state.depth_stencil.depth_write_enabled)
		{
			if (mtl::surface* depth = frame.attachments.depth())
			{
				depth->note_depth_write(frame.recorder.pass_serial());
			}
		}
```

**What was checked and is fine.**
- **Clears.** Both clear paths close their encoder at once (`MTLGSRender.cpp:1668`, `:1727-1728`), and draws open with clear mask 0, which means load action Load (`MTLDrawPrepare.cpp:2538`). So no pass holds an unstored clear when a draw reads it.
- **Cross-pass ordering.** The encoder-close producer barrier covers `StageFragment` (`MTLCommandRecorder.cpp:4890-4911`), so skipping the blit→fragment barrier on the direct path is safe.
- **MSAA.** The mirror is a 1:1 `copyFromTexture` of the same texture type, so binding the attachment directly doesn't change what the shader sees.

**Exact change.** Split the two jobs of `note_depth_write`:

```cpp
// MTLSurface.h
void note_depth_write() { ++m_depth_generation; }
void note_depth_write_in_pass(u32 pass_serial) { m_depth_write_pass = pass_serial; }
```

Keep `depth->note_depth_write()` at `MTLDrawPrepare.cpp:1392`, without the serial. After the encoder is resolved (after the open-or-join block around `:2538-2575`), add:

```cpp
if (m_ctx->draw_state.depth_stencil.depth_write_enabled)
{
	if (mtl::surface* depth = frame.attachments.depth())
	{
		depth->note_depth_write_in_pass(frame.recorder.pass_serial());
	}
}
```

The current draw's own read decision is unaffected, because a draw with depth writes on already takes the mirror path.

**How to check.**
- Unit test: `note_depth_write()` then `note_depth_write_in_pass(5)` gives `depth_written_in_pass(5) == true` and `depth_written_in_pass(4) == false`.
- On an Apple9 device: capture a pass with a depth-writing draw followed by a depth-bounds draw. The bounds draw must bind the mirror, not the attachment.

**Commit message.** `rsx/metal4: mark a depth write against the pass the draw lands in, not the one before it`

---

### X-5. Hang recovery keeps the last faulted commit, not the first (VERIFIED)

**What is wrong.** All three recoverable fault cases store the faulting commit's completion with a plain `store`:

```5529:5547:rpcs3/Emu/RSX/MTL/MTLCommandRecorder.cpp
				advance_completion(completion);
				m_queue_fault_value.store(completion, std::memory_order_release);
				m_queue_fault.store(repeated ? queue_fault::ignored : queue_fault::hang, std::memory_order_release);
				rsx_log.error("%s", reason.c_str());
				break;
			}
			case gpu_fault::wait_timeout:
				...
			case gpu_fault::ignored:
				advance_completion(completion);
				m_queue_fault_value.store(completion, std::memory_order_release);
			m_queue_fault.store(queue_fault::ignored, std::memory_order_release);
```

The `default:` case at `:5558-5560` does the same. After a hang, Metal fails every commit queued behind it with "ignored (prior error)", and each overwrites `m_queue_fault_value` with a later completion. By the time `invalidate_dropped_commit_writes` runs (`MTLGSRender.cpp:828-848`, from the `hang` branch at `:1067` or the `ignored` branch through `recover_gpu_queue` at `:905`), `hung` names the **newest** failed commit. `ranges_to_invalidate` keeps only records with `completion >= hung` (`MTLCommandRecorder.h:268-282`). So the writes of the commit that actually hung, and of every commit after it except the newest, survive as valid half-written surfaces.

The same sequence downgrades `m_queue_fault` from `hang` to `ignored`. That escalation (a queue rebuild) is arguably right, because the queue *is* ignoring work. But the comment at `MTLGSRender.cpp:1060-1064` describes a single hang keeping the queue, so state the intent explicitly.

**Exact change.** Prefer the §5 ledger, which records every dropped value. As a minimal fix, a min-store:

```cpp
void command_recorder::note_fault_value(u64 completion)
{
	u64 seen = m_queue_fault_value.load(std::memory_order_relaxed);
	while ((seen == 0 || completion < seen) &&
		!m_queue_fault_value.compare_exchange_weak(seen, completion,
			std::memory_order_release, std::memory_order_relaxed))
	{
	}
}
```

Replace the three stores with it. Re-indent `:5546` and `:5560`, which are one tab short.

**How to check.** Feed a hang at 10, then ignored at 11 and 12. `take_queue_fault_value()` must return 10.

**Commit message.** `rsx/metal4: keep the earliest faulted commit so recovery erases what the hung commit wrote`

---

### X-6. The hang write record evicts by count, so the hung commit's record can be gone (VERIFIED)

**What is wrong.** `note_surface_write` keys a record by `m_completion_sequence + 1` and keeps at most `m_slots.size() + 1` records (`MTLCommandRecorder.cpp:2712-2727`). The comment assumes one commit per slot, but a slot carries several:
- readback commits (`:3746-3765`, `:3809-3872`);
- label-boundary commits (`:4041`);
- label-wait commits (`:4628`);
- hint and ZCULL commits (`MTLSync.cpp:333`).

With three slots the record holds four commits, while up to about nine can be in flight. When the hung commit's record has been popped, `ranges_to_invalidate` still returns the newer records. The result is non-empty, so the full-invalidation fallback in `invalidate_dropped_commit_writes` (`MTLGSRender.cpp:838-842`) never runs.

There's a second gap. When `take_queue_fault_value()` returns 0 (nothing recorded, or already consumed), `completion >= 0` matches every record. Recovery then invalidates "everything tracked" instead of "everything".

**Exact change.**
1. Prune by completion: at the top of `note_surface_write`, drop front records whose `completion <= m_completion_event->signaledValue()`, and remove the `cap` loop. The deque is then bounded by the commits in flight. Under §5, prune against the ledger's "really completed" value, not the raw event.
2. Make `take_hang_invalidations` return `std::optional<std::vector<...>>`. It is incomplete when `hung_value == 0`, or the deque is empty, or `entries.front().completion > hung_value` (the hung record was pruned while a newer one survived).
3. In `invalidate_dropped_commit_writes`, fall back to `invalidate_range(0..0xFFFFFFFF)` when the result is incomplete, not only when it's empty.

**How to check.**
- Records {12, 13}, hung 10 → incomplete. Records {10, 11}, hung 10 → both ranges. Hung 0 → incomplete.
- Recorder test: 4 slots × 3 commits each, with a hang on the first, must not lose its ranges.

**Commit message.** `rsx/metal4: prune hang write records by completion and fall back to a full erase when the hung commit is untracked`

---

### X-7. The Metal generator fingerprint is a constant string (VERIFIED)

**What is wrong.**

```147:149:rpcs3/Emu/CMakeLists.txt
string(SHA256 MTL_GENERATOR_SHA ${MTL_GENERATOR_SHA})
string(SUBSTRING MTL_GENERATOR_SHA 0 12 MTL_GENERATOR_FP)
target_compile_definitions(rpcs3_emu PRIVATE MTL_GENERATOR_FP="${MTL_GENERATOR_FP}")
```

`string(SUBSTRING <string> ...)` takes a **value**, not a variable name. Without `${}` it substrings the literal text `MTL_GENERATOR_SHA`, so `MTL_GENERATOR_FP` is always `"MTL_GENERATO"`. The PPU line (`:129`) does use `${}`, so only the Metal fingerprint is broken. M-8's purpose (bust the pipeline cache when emitted MSL changes, without a manual bump) is not met; only `MTL_GENERATOR_VERSION` protects the cache. Only **release** builds are affected. Dev builds key the archive on the commit hash instead (`MTLDevice.cpp:96-99`), which is why this hasn't shown up during development. A release that ships a generator change without a version bump keeps serving stale pipelines from users' warm caches.

**Exact change.** `string(SUBSTRING ${MTL_GENERATOR_SHA} 0 12 MTL_GENERATOR_FP)`. In the file that reads it, add `static_assert(sizeof(MTL_GENERATOR_FP) == 13)` and a check that the first character is a hex digit, so a regression fails to compile.

**How to check.** The configured compile commands show 12 hex characters for `MTL_GENERATOR_FP`.

**Commit message.** `cmake: hash the Metal generator sources' digest, not the variable's name`

---

## 3. Medium severity (X-8 to X-13)

### X-8. Two writes to the same semaphore in one label batch race (VERIFIED code, REASONED Metal semantics)

**What is wrong.** A label batch is every label staged since the last commit. Commits are deferred to the next pass boundary or a 150 µs deadline (`MTLSync.cpp:186-195`, `MTLCommandRecorder.cpp:4039-4042`), so one batch can hold several releases of the **same** address. Games commonly bump one progress semaphore per command-list chunk.

`flush_label_writes` encodes the whole batch in one compute encoder behind one barrier, with no ordering between the copies (`:4720-4739`). Metal 4 encoders run commands concurrently unless an intra-encoder barrier separates them. The backend's own debug probe inserts a blit→blit barrier between two copies for exactly this reason (`:4757`). If the older value lands last, the guest waits for a value that was overwritten.

**Exact change.** Deduplicate at staging. In `write_label`, scan `m_pending_labels[0..m_pending_count)` for `address`. If found, overwrite its staged word in place (the offset is `first + i * 4`, using the same arithmetic as `flush_label_writes`) and don't append. `slot.labels` keeps the address once. This also saves copies.

**How to check.** Unit test: stage A=1, then A=2, then flush. Exactly one copy is encoded, and its source word is 2.

**Commit message.** `rsx/metal4: keep only the last staged value per label address in a batch`

### X-9. The fingerprints miss sources that change emitted code (VERIFIED)

**What is wrong.**
- **PPU:** only `Cell/PPUTranslator.cpp` is hashed (`CMakeLists.txt:128-131`). `PPUTranslator.h` and `CPU/CPUTranslator.{h,cpp}` also shape the generated code.
- **Metal:** `MTL_GENERATOR_SOURCES` (`:133-140`) misses `RSX/MTL/MTLFragmentProgram.cpp`, `RSX/MTL/MTLVertexProgram.cpp`, `RSX/MTL/MTLProgramKey.h` (the key layout *is* cache identity), `RSX/Program/GLSLCommon.cpp`, and `RSX/Program/SPIRVCommon.cpp` if MSL goes through SPIR-V.

**Exact change.** Add those files to the two lists. Keep the lists adjacent, with a comment that any file whose edits change emitted code or cache keys belongs here.

**How to check.** Edit a comment in `MTLFragmentProgram.cpp` in a scratch checkout, re-configure, and confirm the fingerprint changes.

**Commit message.** `cmake: fingerprint every source that shapes PPU or Metal emitted code`

### X-10. The fingerprint defines rebuild all of rpcs3_emu on every translator edit (VERIFIED)

**What is wrong.** `target_compile_definitions(rpcs3_emu PRIVATE ..._FP=...)` (`CMakeLists.txt:131`, `:149`) puts the hash on the command line of every translation unit in the library. Together with `CMAKE_CONFIGURE_DEPENDS`, an edit to `PPUTranslator.cpp` or a generator file changes the flags of hundreds of files and recompiles them all.

**Exact change.** Use `configure_file()` to write a generated `cache_fingerprints.h`, included only by the files that read the values. This is preferred, because a header rewritten with unchanged content keeps its timestamp. Alternatively, use `set_source_files_properties(... COMPILE_DEFINITIONS ...)` on those files.

**How to check.** Touch `PPUTranslator.cpp`, run `ninja -n`, and confirm that 2–3 files rebuild, not the whole library.

**Commit message.** `cmake: scope cache fingerprints to the files that read them`

### X-11. The direct depth read depends on undocumented behaviour and on two unenforced invariants (REASONED)

**What is wrong.** Sampling a texture that is also the current pass's depth attachment works on Apple's tile-based GPUs as long as the pass hasn't written it, because memory still holds the value loaded at pass start. This isn't a documented Metal guarantee. The backend's own comment still says the opposite (`MTLSurface.cpp:285-288`: "The pass cannot sample its own depth attachment"). The path also relies on two things nothing enforces: draws always open with clear mask 0, and clears always close their pass.

**Exact change.**
1. Correct the comment: "a pass that has *written* depth cannot sample it".
2. Add an `AUDIT` in `framebuffer::open_pass` that a depth clear never comes from the draw path, and an `AUDIT` in the direct branch that no depth clear is pending.
3. Add a setting or compile switch that forces the mirror path, so one toggle can rule this change in or out when a depth artefact appears.

**How to check.** Run with Metal API Validation and shader validation on an Apple9 device: there must be no diagnostics. A GPU capture with the mirror forced on versus off must produce identical images.

**Commit message.** `rsx/metal4: document and assert the invariants the direct depth read depends on`

### X-12. `advance_completion` can move the completion event backwards (REASONED)

**What is wrong.**

```3288:3291:rpcs3/Emu/RSX/MTL/MTLCommandRecorder.cpp
		if (m_completion_event->signaledValue() < value)
		{
			m_completion_event->setSignaledValue(value);
		}
```

This is a check-then-set on a value the GPU also writes. After a single hang the queue keeps running, and the commits after the hung one still execute their `signalEvent` (`:5080`). If the GPU signals K+1 between the read and the set, the CPU write puts the event back to K.

`MTLSharedEvent.signaledValue` is a plain setter, not a max. Waiters for K+1 then see a value they had already passed: `slot_idle`, `await_value`, the present queue's GPU-side cross-queue wait (`MTLPresentFrame.cpp:2034`) and `rsx_complete`. If no later signal arrives (the RSX thread is idle and waiting on that very value), the wait runs to its timeout and the device is declared lost.

**Exact change.** Right after any CPU `setSignaledValue`, enqueue `m_queue->signalEvent(m_completion_event, m_completion_sequence)`. Once the queue drains it signals the highest committed value, which repairs a lost GPU signal. A forward set needs nothing else. Under §5, CPU-side consumers read `max(event, ledger floor)` and the CPU set is needed only for the present queue's GPU-side wait.

**How to check.** This is hard to hit on purpose. Add a debug assert in `await_value` that the event never reads lower than a value previously observed on this thread.

**Commit message.** `rsx/metal4: re-signal the committed high-water mark after a CPU completion advance`

### X-13. One present-queue fault can escalate to "device lost" (REASONED)

**What is wrong.** `recover_present_queue` runs on the RSX thread. It builds a new queue and only *posts* it (`MTLGSRender.cpp:946-958`). The present thread adopts it at its next request (`MTLPresentFrame.cpp:1888-1900`).

Until then, compositions commit to the dead queue under the **current** present epoch, so their "ignored" feedback arrives as a fresh present fault (`MTLGSRender.cpp:1092-1097`). That triggers another `recreate_queue`, overwrites the pending queue that was never adopted, and spends recovery budget (`:851-871`). A few such cycles inside 10 s declare the device lost after one real fault.

**Exact change.** In the present branch at `:1094`, skip recovery while `m_present_resources->pending_queue.load() != nullptr`. A rebuild is already on its way. Alternatively, bump the present recorder's epoch at request time, so feedback from the dead queue is filtered as stale.

**How to check.** Unit-level: with a rebuilt queue pending, a second `ignored` from the present side must not call `recreate_queue`.

**Commit message.** `rsx/metal4: do not rebuild the present queue again while a rebuild awaits adoption`

---

## 4. Low severity and cleanups (X-14 to X-23)

### X-14. `jit_page` is now dead in the default build (VERIFIED)

After H-4 removed `get_ibtc_epoch`, `jit_page::epoch()` has no production reader. What remains is two writers (`PPUThread.cpp:1217`, `:3990`) and `rpcs3/tests/test_cpu_native_page_index.cpp`. The header still describes a link-cell consumer that doesn't exist, and every PPU invalidation pays an atomic increment that nothing reads.

**Exact change:** move `Utilities/jit_page_index.*`, the two call sites and the test behind `RPCS3_CPU_NATIVE_TIER` (the L-7/L-8 pattern), or delete them.
**Commit message:** `ppu: move the page-invalidation epoch behind the native tier; nothing reads it`

### X-15. Tiled interpreter draws repeat the misaligned index copy per tile, and the tile cost ignores instances (VERIFIED)

`emit_draw()` runs once per tile (`MTLDrawEmit.cpp:1597-1619`, up to 16 tiles). Each run repeats the M-1 index-ring `alloc` plus `memcpy` (`:1539-1553`), which doesn't depend on the tile. Separately, the tile cost (`:1587`) doesn't scale with `instance_count`, although N instances do N times the fragment work.

**Exact change:**
- Compute the aligned subrange copies once before the loop, and pass them into `emit_draw`.
- Multiply the cost by the instance count, clamped to the existing [1, 4096].

**Commit message:** `rsx/metal4: copy misaligned index subranges once per draw and weigh tiles by instances`

### X-16. Memory-tier scaling grows the baseline eagerly (VERIFIED code, REASONED impact)

`09852c7fd` multiplies by the tier:
- the **initial** capacity of five rings: stream, overlay vertex, volatile, index and instruction (`MTLConstants.cpp`);
- the heap block sizes (`MTLResourceManager.cpp`).

At tier 4, every slot starts with 4× rings, and the pool trims in 512 MB steps, because a private block is 512 MB and only an empty block is freed. The tier-4 threshold `> 48 GiB` sits right at a 64 GB Mac's recommended working set (about 48 GiB), so a few hundred megabytes of OS reservation decide the tier.

**Exact change:**
- Scale ring growth **caps**, not initial sizes.
- Cap private blocks at 256 MB.
- Move the tier-4 threshold to `> 40 GiB`.

**Commit message:** `rsx/metal4: scale ring caps rather than initial sizes; cap private heap blocks at 256 MB`

### X-17. `89f8ce6db` guards a case that can't happen yet (VERIFIED)

`allocation_counts_against_cap` in `heap_pool::create_heap` exempts memoryless heaps, but none is ever created. It is harmless. Either keep it and add a unit test, or drop it until MS-2 introduces memoryless heaps.

### X-18. The commit-hygiene scrubbers have gaps (VERIFIED)

- **L-5 (`b3f6b23da`):** the regex `\b(comment|prose|hygiene)\b` misses "comments". Use `\b(comments?|prose|hygiene)\b`, case-insensitive. It checks only `HEAD`; iterate over `git rev-list @{u}..HEAD`, falling back to `origin/metal4..HEAD`. The `release/metal4` squash message never matches, so run the check before squashing.
- **L-6 (`fc83e1f22`, `77590201f`):** the header-superset gate covers `rpcs3/Emu/RSX/` and `rpcs3/Emu/Cell/` only. `Utilities/Thread.h`, edited in this series by `2a1480c7f`, and `Utilities/jit_page_index.h` aren't compiled by it. Add `Utilities/` and `rpcs3/util/`.

### X-19. Fault-counter nits (`2a1480c7f`) (VERIFIED)

- `g_rsx_faults++` is a sequentially consistent read-modify-write on one global cache line, inside the shared fault handler, in every backend. Use a relaxed `fetch_add`. Keep it in Metal-only code, or gate it, to limit divergence from upstream in `Utilities/`.
- The `guest faults %llu/s` window is "since the last line": the deadline is reset to `now + 1s` when the line fires, so it drifts, and a stall reports its whole count as "/s". Divide by the measured elapsed time, or relabel it.

### X-20. `open_pass` calls `pushDebugGroup` on a possibly null encoder (VERIFIED)

`MTLCommandRecorder.cpp:4063-4067` checks `encoder` before `begin_pass` but not before `pushDebugGroup` when `metal_diagnostics` is on. A nil `renderCommandEncoder` (allocation failure, or the window after a loss) then crashes instead of taking the loss path.

**Exact change:** `if (encoder && g_cfg.video.metal_diagnostics)`.

### X-21. A commit that ran unsynchronised gets only a sampler refresh (VERIFIED)

When the OS abandons a cross-queue wait, the dependent commit runs on incomplete data (`MTLCommandRecorder.cpp:5277-5306`, `:5357-5374`). The only consumer is the RSX recorder's count, which triggers `invalidate_samplers()` (`MTLSync.cpp:238-241`). The surfaces that commit wrote stay valid, and the present recorder's count is never read. Since the present queue is the one that waits across queues, the present recorder is where this happens most.

**Exact change:**
- Treat an unsynchronised RSX commit like a dropped one for invalidation: record it in the §5 ledger with the `unsynchronised` kind, and invalidate its writes.
- Read and log the present recorder's count. The consequence there is one mis-composed frame.

### X-22. The present fence's seqlock fields aren't atomic (VERIFIED)

`m_external_event` and `m_external_value` are plain fields, written by the present thread and read by the RSX thread under a seqlock (`MTLResourceManager.cpp:1184-1225`). In C++ that is a data race, even with the sequence check. Make them `std::atomic<...>` and use relaxed loads and stores; the seqlock still provides consistency. X-3's ticket ring replaces this code anyway.

### X-23. Small cleanups (VERIFIED)

- `MTLCommandRecorder.cpp:5380-5384`: the comment says the counter must not advance after an error, but the policy advances it. Rewrite the comment after §5 lands.
- `MTLSurface.cpp:1314`, `:1364`: `resolve()` and `unresolve()` note the surface write before their early returns, which over-invalidates on a hang. Move the note after the checks.
- `MTLGSRender.cpp:539-541`: the comment says the composition may run "inline on the RSX thread". Since M-7 it never does.
- `MTLGSRender.cpp:828`: the anonymous `namespace` opens at column 0 between member functions. Move it to the top of the file.
- Pre-existing: an `rsx_log.error` runs on Metal's dispatch thread, beside a comment that forbids logging there. Route it through the feedback ring, as L-2 does.

---

## 5. Design: the dropped-commit ledger (fixes X-1, X-2, X-5, X-6, X-12)

### 5.1 Problem

The completion event has two jobs today. It is the wake-up signal for waiters, and it is the only record of what the GPU did. A CPU advance after a fault keeps the first job working and silently breaks the second. Every consumer that needs to know "did commit V's work happen" is wrong after a hang.

### 5.2 Shape

The recorder owns a small ledger, written only on the thread that drains feedback (the RSX thread for the RSX recorder):

```cpp
struct dropped_commit { u64 value; gpu_fault kind; };

class commit_ledger
{
public:
	void note_dropped(u64 value, gpu_fault kind);   // from process_feedback, every recoverable case
	bool dropped(u64 value) const;                  // exact membership
	bool any_dropped_in(u64 first, u64 last) const; // for spans such as ZCULL begin..end
	u64  earliest_unconsumed() const;               // replaces m_queue_fault_value (X-5)
	void consume_through(u64 value);                // after recovery has acted
	void prune_below(u64 completed);                // bounded memory
private:
	std::deque<dropped_commit> m_dropped;           // sorted, small: bounded by commits in flight at a fault
};
```

### 5.3 Consumers

| Consumer | Today | With the ledger |
|---|---|---|
| Hang invalidation (`invalidate_dropped_commit_writes`) | One overwritten value (X-5) and a count-evicted record (X-6) | Invalidate the ranges of every dropped value. Fall back to everything when a dropped value has no record. |
| Labels (`sync_label`, X-1) | Report success | Replay the dropped commits' `{address, value}` pairs on the CPU, in order. |
| Readback (`flush_deferred_readback`, X-2) | Epoch check only | `dropped(m_readback_value)` behaves like `stale`. |
| ZCULL (`get_occlusion_query_result`, X-2) | Reports 0 | `any_dropped_in(begin, end)` reports -1. |
| Write-record pruning (X-6) | By count | By `completed`, never past a dropped value that hasn't been consumed. |
| CPU waits (X-12) | Need the CPU to set the event | `max(event, ledger floor)`. The CPU set stays only for the present queue's GPU-side wait, followed by a re-signal. |

### 5.4 Ordering and threading

- `process_feedback` already runs on the owning thread, so the ledger needs no lock.
- The present recorder gets its own ledger, but nothing on the present side consumes one beyond logging, since a present commit has no guest-visible side effects.
- Recovery (`MTLGSRender.cpp:1067`, `:1080`) calls, in order: label replay, then invalidation, then `consume_through`.

### 5.5 Rollout

1. Land the ledger alongside `m_queue_fault_value` and assert that they agree (the ledger's earliest value ≤ the stored value).
2. Switch invalidation over (X-5, X-6).
3. Add label replay (X-1).
4. Switch readback and ZCULL over (X-2).
5. Remove `m_queue_fault_value`.

---

## 6. Tests to add

| Test | Covers |
|---|---|
| `ledger.label_replay_order` (A=1, B=2 in commit 10, hang 10 → replay `[(A,1),(B,2)]`) | X-1 |
| `texture.readback_dropped_commit_fails` | X-2 |
| `zcull.query_spanning_dropped_commit_reports_unknown` | X-2 |
| `resources.present_ticket_releases_independently` | X-3 |
| `surface.depth_write_pass_after_open` | X-4 |
| `recorder.fault_value_keeps_earliest` (hang 10, ignored 11, 12 → 10) | X-5 |
| `recorder.ranges_to_invalidate_incomplete` (front > hung, hung = 0, empty) | X-6 |
| `static_assert` on `MTL_GENERATOR_FP` length and hex-ness | X-7 |
| `recorder.label_batch_dedup` (A=1, A=2 → one copy of 2) | X-8 |
| `gsrender.present_recovery_not_reentered` | X-13 |
| `draw.tile_plan_counts_instances` | X-15 |
| `device.memory_tier_thresholds` at 10.7 / 16 / 36 / 48 / 96 GiB | X-16 |

---

## 7. Workflow map (as traced)

1. **Frame open.** `MTLGSRender::open_frame` → `command_recorder::begin_frame`. That drains feedback, waits for the slot with a bound, records the signalled value in the resource manager, collects releases, garbage-collects heaps, recycles the slot's allocator and rings, and opens the first command buffer.
2. **Queue-fault handling at frame start.** The RSX recorder's `take_queue_fault()` runs: a `hang` invalidates the dropped writes and drops the frame; `ignored` triggers `recover_gpu_queue`. Then the present recorder's fault is checked, and `recover_present_queue` runs if needed (`MTLGSRender.cpp:1059-1101`).
3. **Draw.** `end_draw` (`MTLDrawPrepare.cpp:1361`):
   - the depth-write generation is bumped;
   - vertex and index data are staged into the rings and the upload ring, spilling past the cap;
   - shaders come from the cache or the interpreter;
   - the depth input (mirror or direct) and the sampled textures are resolved;
   - the pass is opened or joined (`open_pass`, whose close emits the producer barrier and the store plan);
   - ZCULL is applied, then `emit_draw` runs per tile.
4. **Labels.** `release_GCM_label` stages the value and requests a commit by a deadline. The batch is flushed at the commit: after the next pass boundary, after the deadline in the local task, or after a guest semaphore wait.
5. **Readbacks.** The copy is encoded and published with the open value. `map_synchronized` commits that copy on demand, waits for its value, and applies the CPU transform.
6. **Guest faults.** On the RSX thread a fault is flushed in place. On a guest thread it is classified, queued and serviced by `on_local_task`; the faulting thread waits only when there is something to flush.
7. **Flip.** `present_frame`:
   - snapshots the present source into the ring or a transient texture (taking the hold);
   - submits the scene, which commits, signals and rotates the slot;
   - builds a `present_request` carrying the RSX wait value;
   - retires overlays and textures and trims the surface store;
   - queues the request, dropping the oldest on overflow.
8. **Present thread.** It adopts any rebuilt queue. It then queues a GPU wait on the RSX value, runs `begin_frame` on the present recorder, acquires a drawable, upscales, composes, presents, publishes the present value and settles the hold.
9. **Completion.** Metal's dispatch thread posts feedback into the single-producer/single-consumer ring. The owning thread classifies faults, and recoverable faults advance the event. Resources are retired when the RSX value is reached, and present-read resources when the external gate opens (X-3).
10. **Teardown.** `present_drain` stops the present thread and abandons the holds of queued requests. `shutdown` drains with `wait_purpose::teardown` (H-2). Retired queues are released at device teardown.

---

## 8. Source ledger

- **Commits reviewed:** `git log 0dd919c0a..89f8ce6db` (30).
- **`MTLCommandRecorder.cpp`:**
  - 2565–2751 (slots, write record), 2753–2912 (waits), 3124–3292 (frame begin, completion advance), 3294–3402 (queue adoption);
  - 3540–3872 (buffers, commits, readback flush), 3874–4086 (commit requests, drawable, pass open), 4383–4767 (upload ring, labels);
  - 4824–4940 (encoder close, barriers), 4941–5106 (commit), 5126–5562 (feedback and fault policy).
- **`MTLCommandRecorder.h`:** 243, 258–282, 315, 372–395, 819, 1035, 1264–1265.
- **`MTLGSRender.cpp`:** 535–561, 828–848, 851–964, 1059–1101, 1605–1730.
- **`MTLSync.cpp`:** 44–153 (semaphore wait, hints, label sync), 161–213 (label release), 219–339 (local task), 344–375, 382–680 (faults).
- **`MTLPresentFrame.cpp`:** 697–888 (snapshot), 893–1791 (flip), 1793–1863 (queue), 1865–1963 (worker), 2005–2196 (compose).
- **`MTLResourceManager.cpp`:** 1154–1440 (lifetimes, external fence, collection).
- **`MTLTextureCache.cpp`:** 1340–1587 (readback).
- **`MTLZCULL.cpp`:** whole file.
- **Other:**
  - `MTLDrawPrepare.cpp`: 1361–1394, 2436–2600.
  - `MTLDrawEmit.cpp`: 1418, 1515–1620.
  - `MTLSurface.cpp`: 268–311.
  - `MTLSurface.h`: 81–110.
  - `MTLFramebuffer.cpp`: 302–500.
  - `MTLDevice.cpp`: 629.
  - `rpcs3/Emu/CMakeLists.txt`: 124–149.
  - `Utilities/Thread.{h,cpp}`.
  - `PPUThread.cpp`: 1217, 3990.

---

## 9. Detailed fixes (patch level)

The patches are written against `89f8ce6db` and follow the file's existing idiom (tabs, `u32`/`u64`, `rsx_log`). Each is a sketch at the level of exact code, not a tested diff. Build and run the §6 tests before landing.

**Landing order.** One commit per row:

| Order | Fix | Depends on |
|---|---|---|
| 1 | §9.1 X-7 (plus X-9, X-10) fingerprints | — |
| 2 | §9.2 X-3 present tickets | — |
| 3 | §9.3 ledger core (X-5, X-6) | — |
| 4 | §9.4 X-1 label replay | §9.3 |
| 5 | §9.5 X-2 readback and ZCULL | §9.3 |
| 6 | §9.6 X-12 re-signal | §9.3 |
| 7 | §9.7 X-4 depth pass mark | — |
| 8 | §9.8 X-8 label dedup | — |
| 9 | §9.9 X-13 present recovery | — |
| 10 | §9.10 X-11 direct-depth invariants | §9.7 |
| 11 | §9.11–§9.20, the low items | — |

### 9.1 X-7, X-9, X-10 — a correct, complete, scoped cache fingerprint

**New file `rpcs3/Emu/cache_fingerprints.h.in`:**

```c
#pragma once

// Generated by CMake from the sources that shape emitted code.  Included only
// by the translation units that build cache keys, so a fingerprint change
// rebuilds those units and nothing else.
#define PPU_TRANSLATOR_FP "@PPU_TRANSLATOR_FP@"
#define MTL_GENERATOR_FP "@MTL_GENERATOR_FP@"
```

**`rpcs3/Emu/CMakeLists.txt`.** Replace lines 124–149 with:

```cmake
# Cache identities derived from every source that shapes emitted code, so a
# change busts the object and pipeline caches without a manual version bump.
function(rpcs3_fingerprint out_var)
    set(digests "")
    foreach(source IN LISTS ARGN)
        file(SHA256 ${source} one)
        string(APPEND digests ${one})
        set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${source})
    endforeach()
    string(SHA256 digest "${digests}")
    string(SUBSTRING "${digest}" 0 12 fp)
    set(${out_var} ${fp} PARENT_SCOPE)
endfunction()

rpcs3_fingerprint(PPU_TRANSLATOR_FP
    ${CMAKE_CURRENT_SOURCE_DIR}/Cell/PPUTranslator.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/Cell/PPUTranslator.h
    ${CMAKE_CURRENT_SOURCE_DIR}/CPU/CPUTranslator.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/CPU/CPUTranslator.h
)

file(GLOB MTL_GENERATOR_GLSL ${CMAKE_CURRENT_SOURCE_DIR}/RSX/Program/GLSLInterpreter/*.glsl)
rpcs3_fingerprint(MTL_GENERATOR_FP
    ${CMAKE_CURRENT_SOURCE_DIR}/RSX/MTL/MTLShaderInterpreter.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/RSX/MTL/MTLShader.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/RSX/MTL/MTLFragmentProgram.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/RSX/MTL/MTLVertexProgram.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/RSX/MTL/MTLProgramKey.h
    ${CMAKE_CURRENT_SOURCE_DIR}/RSX/Program/VertexProgramDecompiler.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/RSX/Program/FragmentProgramDecompiler.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/RSX/Program/GLSLCommon.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/RSX/Program/SPIRVCommon.cpp
    ${MTL_GENERATOR_GLSL}
)

# configure_file leaves the output untouched when its content is unchanged,
# so an edit that does not change a digest rebuilds nothing.
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/cache_fingerprints.h.in
    ${CMAKE_CURRENT_BINARY_DIR}/generated/cache_fingerprints.h @ONLY)
target_include_directories(rpcs3_emu PRIVATE ${CMAKE_CURRENT_BINARY_DIR}/generated)
```

This removes both `target_compile_definitions(... _FP=...)` lines. The function quotes `"${digest}"` everywhere, which is the X-7 fix: the SHA is now passed as a value, not a variable name.

**`rpcs3/Emu/RSX/MTL/MTLDevice.h:89-95`.** Delete the `#ifndef MTL_GENERATOR_FP` fallback. Otherwise it defines the macro before the generated header and the redefinition warns.

**`rpcs3/Emu/RSX/MTL/MTLDevice.cpp`.** After the existing includes:

```cpp
#include "cache_fingerprints.h"

static_assert(sizeof(MTL_GENERATOR_FP) == 13, "MTL_GENERATOR_FP must be twelve hex digits");
static_assert((MTL_GENERATOR_FP[0] >= '0' && MTL_GENERATOR_FP[0] <= '9') ||
	(MTL_GENERATOR_FP[0] >= 'a' && MTL_GENERATOR_FP[0] <= 'f'), "MTL_GENERATOR_FP is not a digest");
```

**`rpcs3/Emu/Cell/PPUThread.cpp:5875-5877`.** Replace the `#ifndef PPU_TRANSLATOR_FP` fallback with `#include "cache_fingerprints.h"` at the top of the file. Keep the fallback only under `#if !__has_include("cache_fingerprints.h")`, for the non-CMake Windows project files.

**Check.**
- `grep MTL_GENERATOR_FP build/rpcs3/Emu/generated/cache_fingerprints.h` shows 12 hex digits.
- Touch `PPUTranslator.cpp` and run `ninja -n`: only `PPUThread.cpp` and the translator itself rebuild.

---

### 9.2 X-3 — present releases gated per composition ticket

**`MTLResourceManager.h`.** Replace the external-fence members and functions (`:351`, `:369-372`, `:398-414`, `pending_release` at `:489-496`):

```cpp
		// A composition's claim on what it samples.  The snapshot takes a
		// ticket, the release of an object the composition reads names it,
		// and the present thread settles it with the composition's timeline
		// value.  An object is free once its own ticket is settled and
		// signalled, however many later compositions are outstanding.
		u64 hold_external();
		void settle_external(u64 ticket, MTL::SharedEvent* event, u64 value);
		void abandon_external(u64 ticket);
		bool external_ticket_complete(u64 ticket) const;
		void defer_release_present(MTL::Allocation* allocation, u64 ticket);

	private:
		struct external_ticket
		{
			u64 ticket = 0;
			bool done = false;
			MTL::SharedEvent* event = nullptr;
			u64 value = 0;
		};

		void prune_external_tickets();

		// Taken on the RSX thread, settled on the present thread, and dropped
		// on either.  Once per flip, so a mutex costs nothing measurable.
		mutable std::mutex m_external_lock;
		std::deque<external_ticket> m_external_tickets;
		u64 m_next_external_ticket = 0;

		struct pending_release
		{
			u64 value = 0;
			MTL::Allocation* allocation = nullptr;
			MTL::SharedEvent* event = nullptr;
			u64 event_value = 0;
			// Non-zero when a composition samples the object: the ticket that
			// composition holds.
			u64 ticket = 0;
		};
```

**`MTLResourceManager.cpp`.** Replace `:1292-1354`, then delete `load_external_fence`, `store_external_fence`, `present_complete` and `present_value`. None has a caller outside the manager; the X-22 data race goes with them.

```cpp
	u64 resource_manager::hold_external()
	{
		std::lock_guard lock(m_external_lock);
		const u64 ticket = ++m_next_external_ticket;
		m_external_tickets.push_back({ ticket, false, nullptr, 0 });
		return ticket;
	}

	void resource_manager::settle_external(u64 ticket, MTL::SharedEvent* event, u64 value)
	{
		std::lock_guard lock(m_external_lock);

		for (external_ticket& entry : m_external_tickets)
		{
			if (entry.ticket == ticket)
			{
				entry.done = true;
				entry.event = event;
				entry.value = value;
				return;
			}
		}
	}

	void resource_manager::abandon_external(u64 ticket)
	{
		// The composition never sampled anything, so the claim ends now.
		settle_external(ticket, nullptr, 0);
	}

	bool resource_manager::external_ticket_complete(u64 ticket) const
	{
		if (!ticket)
		{
			return true;
		}

		std::lock_guard lock(m_external_lock);

		// Tickets below the front were pruned, which happens only once they
		// completed.
		if (m_external_tickets.empty() || ticket < m_external_tickets.front().ticket)
		{
			return true;
		}

		for (const external_ticket& entry : m_external_tickets)
		{
			if (entry.ticket == ticket)
			{
				return entry.done && (!entry.event || entry.event->signaledValue() >= entry.value);
			}
		}

		return true;
	}

	void resource_manager::prune_external_tickets()
	{
		std::lock_guard lock(m_external_lock);

		while (!m_external_tickets.empty())
		{
			const external_ticket& front = m_external_tickets.front();

			if (!front.done || (front.event && front.event->signaledValue() < front.value))
			{
				break;
			}

			m_external_tickets.pop_front();
		}
	}

	void resource_manager::defer_release_present(MTL::Allocation* allocation, u64 ticket)
	{
		if (!allocation)
		{
			return;
		}

		if (!m_open_commit_value && external_ticket_complete(ticket))
		{
			retire(allocation);
			return;
		}

		m_pending_releases.push_back({ m_open_commit_value, allocation, nullptr, 0, ticket });
	}
```

**`collect_releases` (`:1356-1411`).** Replace the external gate:

```cpp
		prune_external_tickets();
		...
			const bool rsx_done = entry.value <= signaled_value;
			const bool present_done = entry.ticket
				? external_ticket_complete(entry.ticket)
				: (!entry.event || entry.event->signaledValue() >= entry.event_value);
```

Remove `const bool external_ready = external_fence_ready();`.

**`MTLPresent.h:90`.** Next to `release_fence`, add `u64 release_ticket = 0;`.

**`MTLFrameResources.h:88-94`.** Add `u64 last_ticket = 0;` to `present_snapshot`.

**`MTLPresentFrame.cpp`, `snapshot_present_source`.** Give it an out-parameter `u64& ticket`, and change:

```cpp
		ticket = resources.hold_external();
		...
			auto reusable = [&](const frame_resources::present_snapshot& entry)
			{
				return entry.image && !is_leased(entry.image) &&
					resources.external_ticket_complete(entry.last_ticket);
			};

			for (frame_resources::present_snapshot& entry : m_frame_resources->present_snapshots)
			{
				if (reusable(entry) && entry.format == image->pixelFormat() &&
					entry.width == image->width() && entry.height == image->height())
				{
					entry.last_ticket = ticket;
					return lease(entry.image);
				}
			}

			for (frame_resources::present_snapshot& entry : m_frame_resources->present_snapshots)
			{
				if (!entry.image || reusable(entry))
				{
					if (entry.image)
					{
						resources.defer_release_present(entry.image, entry.last_ticket);
					}

					entry.image = make_snapshot(image);

					if (!entry.image)
					{
						return nullptr;
					}

					entry.width = static_cast<u32>(image->width());
					entry.height = static_cast<u32>(image->height());
					entry.format = image->pixelFormat();
					entry.last_ticket = ticket;
					return lease(entry.image);
				}
			}

			// Every ring entry is still sampled by an outstanding composition.
			transient = true;
			return make_snapshot(image);
```

Delete `ring_reusable` and `present_snapshot_cursor`. The two transient `defer_release_present(snapshot)` calls (`:829`, `:848`) become `defer_release_present(snapshot, ticket)`.

**`present_frame` (`:1473-1498`).**

```cpp
		u64 handover_ticket = 0;
		const mtl::present_source handover_source =
			snapshot_present_source(resources.resources, resources.recorder, source, handover_ticket);
		...
		request.release_fence = &resources.resources;
		request.release_ticket = handover_ticket;
```

**Every settle and abandon site** passes the ticket:
- `:1810`, `:1832`, `:1956`, `:1998`: `abandon_external(request.release_ticket)` (or `dropped->release_ticket`).
- `:1949`: `settle_external(request->release_ticket, event, value)`.
- `:1852-1856`: `request.release_ticket = request.release_fence->hold_external();`.

**Why it is bounded now.** At most queue depth (2) plus 1 composing plus 1 being built are outstanding. A dropped request is abandoned, so it completes at once, and each transient snapshot is freed when its own composition's value signals.

**Check.** The `resources.present_ticket_releases_independently` test from §6. In the field: frame limiter off, window minimized for 60 s, and the diagnostics line `allocated B` stays flat.

---

### 9.3 Ledger core — X-5 and X-6 (§5 design)

**`MTLCommandRecorder.h`.** Replace `commit_write_record`, `m_commit_writes`, `take_hang_invalidations`, `ranges_to_invalidate`, `take_queue_fault_value` and `m_queue_fault_value` (`:236-282`, `:1035`, `:1041`):

```cpp
		// What one commit owes the guest: the surfaces it writes and the label
		// words it publishes.  Kept until the commit is known to have run, so a
		// dropped commit can be undone (surfaces) or completed (labels).
		struct commit_record
		{
			u64 completion = 0;
			std::vector<utils::address_range32> writes;
			std::vector<std::pair<u32, u32>> labels; // address, word in guest byte order
		};

		enum class drop_kind : u8 { fault, unsynchronised };

		// The commits whose work did not happen (or ran without its edge),
		// although the completion event passed them.  Every consumer that
		// reads a result through the timeline asks this first.
		bool dropped(u64 value) const;
		bool any_dropped_in(u64 first, u64 last) const;

		// The surfaces to erase after a drop: the writes of every tracked commit
		// from the earliest unconsumed drop on.  nullopt when a dropped commit's
		// record was already pruned, or when nothing names the drop, which the
		// caller answers by erasing everything.
		std::optional<std::vector<utils::address_range32>> take_hang_invalidations();

		// The pure core of the above, for the unit tests.
		static std::optional<std::vector<utils::address_range32>> ranges_to_invalidate(
			const std::deque<commit_record>& records, u64 horizon, u64 earliest_drop);

	private:
		commit_record& open_record();
		void prune_records();
		void note_dropped(u64 completion, drop_kind kind);

		std::deque<commit_record> m_commit_records;
		// Every completion below this was pruned from the records.
		u64 m_record_horizon = 1;
		// Drops recovery has not yet acted on (sorted), and a bounded history
		// for the readback and ZCULL queries that arrive later.
		std::vector<u64> m_unconsumed_drops;
		std::deque<u64> m_drop_history;
		static constexpr usz drop_history_capacity = 256;
```

**`MTLCommandRecorder.cpp`.** Replace `note_surface_write` (`:2705-2741`) and `take_hang_invalidations` (`:2743-2751`):

```cpp
	command_recorder::commit_record& command_recorder::open_record()
	{
		const u64 completion = m_completion_sequence + 1;

		if (m_commit_records.empty() || m_commit_records.back().completion != completion)
		{
			prune_records();
			m_commit_records.push_back(commit_record{ completion, {}, {} });
		}

		return m_commit_records.back();
	}

	void command_recorder::prune_records()
	{
		// A record may go once its commit is known to have run.  The event
		// alone does not prove that after a drop, so an unconsumed drop pins
		// its record and every later one.
		const u64 signaled = signaled_value();
		const u64 pin = m_unconsumed_drops.empty() ? ~0ull : m_unconsumed_drops.front();

		while (!m_commit_records.empty() &&
			m_commit_records.front().completion <= signaled &&
			m_commit_records.front().completion < pin)
		{
			m_record_horizon = m_commit_records.front().completion + 1;
			m_commit_records.pop_front();
		}
	}

	void command_recorder::note_surface_write(const utils::address_range32& range)
	{
		if (!range.valid())
		{
			return;
		}

		auto& writes = open_record().writes;

		// One pass can open on the same surface repeatedly within a commit.
		for (const utils::address_range32& known : writes)
		{
			if (known.start == range.start && known.end == range.end)
			{
				return;
			}
		}

		writes.push_back(range);
	}

	std::optional<std::vector<utils::address_range32>> command_recorder::ranges_to_invalidate(
		const std::deque<commit_record>& records, u64 horizon, u64 earliest_drop)
	{
		// No drop named, or the dropped commit's record is gone: the caller
		// erases everything.
		if (!earliest_drop || earliest_drop < horizon)
		{
			return std::nullopt;
		}

		std::vector<utils::address_range32> out;

		for (const commit_record& record : records)
		{
			if (record.completion >= earliest_drop)
			{
				out.insert(out.end(), record.writes.begin(), record.writes.end());
			}
		}

		// Empty here is real: the dropped commits wrote no surface.
		return out;
	}

	std::optional<std::vector<utils::address_range32>> command_recorder::take_hang_invalidations()
	{
		const u64 earliest = m_unconsumed_drops.empty() ? 0 : m_unconsumed_drops.front();
		auto out = ranges_to_invalidate(m_commit_records, m_record_horizon, earliest);
		m_unconsumed_drops.clear();
		prune_records();
		return out;
	}

	void command_recorder::note_dropped(u64 completion, drop_kind kind)
	{
		if (!completion)
		{
			return;
		}

		const auto at = std::lower_bound(m_unconsumed_drops.begin(), m_unconsumed_drops.end(), completion);

		if (at == m_unconsumed_drops.end() || *at != completion)
		{
			m_unconsumed_drops.insert(at, completion);
		}

		m_drop_history.push_back(completion);

		if (m_drop_history.size() > drop_history_capacity)
		{
			m_drop_history.pop_front();
		}

		if (kind == drop_kind::fault)
		{
			replay_dropped_labels(completion); // §9.4
		}
	}

	bool command_recorder::dropped(u64 value) const
	{
		return value && std::find(m_drop_history.begin(), m_drop_history.end(), value) != m_drop_history.end();
	}

	bool command_recorder::any_dropped_in(u64 first, u64 last) const
	{
		return std::any_of(m_drop_history.begin(), m_drop_history.end(),
			[&](u64 value) { return value >= first && value <= last; });
	}
```

**Fault policy (`:5520-5562`).** In the `hang`, `ignored` and `default` cases, replace `m_queue_fault_value.store(completion, ...)` with `note_dropped(completion, drop_kind::fault);`, placed **before** `advance_completion`. Re-indent `:5546` and `:5560`.

**`MTLGSRender.cpp:830-848`:**

```cpp
	void invalidate_dropped_commit_writes(command_recorder& recorder, surface_cache& cache)
	{
		const auto ranges = recorder.take_hang_invalidations();

		if (!ranges)
		{
			cache.invalidate_range(utils::address_range32::start_end(0, 0xFFFFFFFFu));
			return;
		}

		for (const utils::address_range32& range : *ranges)
		{
			cache.invalidate_range(range);
		}
	}
```

**Threading.** `note_dropped` runs inside `process_feedback`, which is already confined to the draining thread (`ensure(m_feedback_owner == self)`, `:5209`). The ledger needs no lock.

**Check.**
- `ranges_to_invalidate({12,13}, horizon 12, drop 10)` → nullopt.
- `({10,11}, 10, 10)` → both ranges.
- `drop 0` → nullopt.
- Hang 10, then ignored 11 and 12 → the earliest unconsumed drop is 10.

---

### 9.4 X-1 — replay a dropped commit's labels

**Capture.** In `flush_label_writes` (`:4722-4739`), inside the copy loop, record the word that is being copied:

```cpp
			u32 word = 0;
			std::memcpy(&word, static_cast<const u8*>(m_label_staging->contents()) +
				m_slot * label_staging_bytes + first + i * sizeof(u32), sizeof(u32));
			open_record().labels.emplace_back(m_pending_labels[i], word);
```

`flush_label_writes` runs inside `commit_open_buffer` before the buffer ends, so `open_record()` names exactly the commit that carries the copies.

**Replay.** This is a new private function, called from `note_dropped` (§9.3). It runs on the draining thread, which is the RSX thread for the RSX recorder:

```cpp
	void command_recorder::replay_dropped_labels(u64 completion)
	{
		const auto found = std::find_if(m_commit_records.begin(), m_commit_records.end(),
			[&](const commit_record& record) { return record.completion == completion; });

		if (found == m_commit_records.end() || found->labels.empty())
		{
			return;
		}

		u32 replayed = 0;

		for (const auto& [address, word] : found->labels)
		{
			// A later commit (or the open buffer) also writes this label, and
			// its newer value must win; the GPU may already have run it.
			const bool superseded = std::any_of(std::next(found), m_commit_records.end(),
				[&](const commit_record& later)
				{
					return std::any_of(later.labels.begin(), later.labels.end(),
						[&](const auto& entry) { return entry.first == address; });
				}) ||
				std::find(m_pending_labels.begin(), m_pending_labels.begin() + m_pending_count, address) !=
					m_pending_labels.begin() + m_pending_count;

			if (superseded)
			{
				continue;
			}

			// The dropped commit was the only writer, and nothing on the GPU is
			// left to order this behind.  The super pointer bypasses the page
			// protection, as the GPU's own write would.
			std::atomic_ref<u32>(*vm::get_super_ptr<u32>(address)).store(word, std::memory_order_release);
			++replayed;
		}

		found->labels.clear();

		if (replayed)
		{
			rsx_log.error("Metal 4: replayed %u label write(s) of the dropped commit %llu on the CPU",
				replayed, static_cast<unsigned long long>(completion));
		}
	}
```

**Ordering.** A dropped commit's own labels are replayed in staging order, so the last write per address wins. Within a single commit this makes X-8's dedup unnecessary, although X-8 is still needed for the GPU path.

**Includes.** Add `#include "Emu/Memory/vm.h"` and `<atomic>` to `MTLCommandRecorder.cpp`.

**Check.**
- `ledger.label_replay_order` from §6.
- Superseded case: stage A=1 in 10 and A=2 in 11, drop 10, and assert that nothing is written.

---

### 9.5 X-2 — fail readbacks and report unknown occlusion for dropped commits

**`MTLCommandRecorder.h`.** `dropped()` and `any_dropped_in()` are public (§9.3).

**`MTLTextureCache.cpp`, `flush_deferred_readback` (`:1489-1546`).** A drop can be classified *during* the wait, so check before it and again after it:

```cpp
			const auto discarded = [&]
			{
				return m_readback_cmd->queue_epoch() != m_readback_epoch ||
					m_readback_cmd->device_lost() ||
					m_readback_cmd->dropped(m_readback_value);
			};

			bool stale = discarded();

			if (!stale)
			{
				ensure_readback_committed();
			}

			const bool waited = !stale && m_readback_cmd->await_readback_value(m_readback_value, "readback");

			// The wait drains feedback, so a hang of this very commit is known now.
			stale = stale || (waited && m_readback_cmd->dropped(m_readback_value));

			if (stale || !waited)
			{
				... existing failure branch, unchanged ...
			}
```

In the failure log, name the cause: `dropped(...)` gets "was dropped by a GPU hang".

**`MTLZCULL.h:88-101`.** Add `u64 begin_value = 0;` to `query_counter`.

**`MTLZCULL.cpp`.**
- `begin_occlusion_query`, after `entry->owned = true;` (`:302`): `entry->begin_value = m_recorder ? m_recorder->open_commit_value() : 0;`
- `get_occlusion_query_result`, before reading `samples` (`:399`):

```cpp
		// A commit inside the query's span was dropped, so the counter misses its
		// draws.  "Unknown" makes the guest run the block; zero would skip
		// visible work.
		if (entry->counted && m_recorder &&
			m_recorder->any_dropped_in(entry->begin_value, entry->end_value))
		{
			query->result = -1;
			release_counter(*entry);
			return;
		}
```

**Check.** `texture.readback_dropped_commit_fails` and `zcull.query_spanning_dropped_commit_reports_unknown` from §6.

---

### 9.6 X-12 — repair a lost GPU signal after a CPU advance

**`MTLCommandRecorder.cpp:3279-3292`:**

```cpp
	void command_recorder::advance_completion(u64 value)
	{
		if (!m_completion_event || !value)
		{
			return;
		}

		if (m_completion_event->signaledValue() < value)
		{
			m_completion_event->setSignaledValue(value);

			// The read and the set are not atomic against the GPU's own signal of
			// a later commit, and the setter is not a max: a signal that landed in
			// between is lost.  Have the queue signal its committed high-water
			// mark again; it runs after everything already committed, so it can
			// only move the event forward.
			if (m_queue && m_completion_sequence > value)
			{
				m_queue->signalEvent(m_completion_event, m_completion_sequence);
			}
		}
	}
```

On a queue that ignores work, the re-signal never executes. That's harmless, because recovery replaces the queue. Apply the same change to the present recorder; it's the same function.

**Debug assert (`await_value`).** Keep a `thread_local u64 s_seen` per recorder. In debug builds, `ensure(signaled >= s_seen)` on each read, then `s_seen = signaled`.

---

### 9.7 X-4 — mark the depth write against the pass the draw lands in

**`MTLSurface.h:100-108`:**

```cpp
		// Every GPU write to the depth surface (draw, clear, upload, copy,
		// resolve, blit) must call this, or the mirror serves stale depth.
		void note_depth_write() { ++m_depth_generation; }

		// A draw's depth write, named by the render pass it was encoded in, so a
		// later draw of that pass knows the attachment no longer matches memory.
		void note_depth_write_in_pass(u32 pass_serial) { m_depth_write_pass = pass_serial; }
```

**`MTLDrawPrepare.cpp:1392`:** `depth->note_depth_write();`

**`MTLDrawPrepare.cpp`.** Immediately after the encoder is known for this draw: after the `open_pass` or join decision and `record_pass_hazards(true)` (around `:2574`), and before the depth-input barrier at `:2594`:

```cpp
		// The pass serial is only final here: a draw that opened a pass above
		// moved it.  A later draw of this pass must not read the attachment
		// directly once this one has written depth into the tile.
		if (m_ctx->draw_state.depth_stencil.depth_write_enabled)
		{
			if (mtl::surface* depth = frame.attachments.depth())
			{
				depth->note_depth_write_in_pass(frame.recorder.pass_serial());
			}
		}
```

The `MTLSurface.cpp:75` initialisation (`m_depth_write_pass = 0`) stays. Serials start at 1.

---

### 9.8 X-8 — one staged word per label address in a batch

**`MTLCommandRecorder.cpp`, `write_label`.** After `next_buffer()` (`:4539-4542`) and before the region-wrap check, so that a duplicate never forces a wrap flush:

```cpp
		frame_slot& slot = m_slots[m_slot];

		// The batch encodes its copies without ordering between them, so two
		// copies to one address could land in either order.  A later release
		// of the same label replaces the staged word instead.
		for (u32 i = 0; i < m_pending_count; ++i)
		{
			if (m_pending_labels[i] == address)
			{
				const u32 first = slot.label_staging_offset - m_pending_count * sizeof(u32);
				std::memcpy(static_cast<u8*>(m_label_staging->contents()) +
					m_slot * label_staging_bytes + first + i * sizeof(u32), &value, sizeof(u32));
				MTL_PROBE_LATCH(2, "sync/label write/coalesced");
				return true;
			}
		}
```

Then remove the second `frame_slot& slot = m_slots[m_slot];` at `:4544`. `slot.labels` already holds the address from the first write, so `sync_label` behaves the same.

**Safety.** Staging words are read by the GPU only when the batch is copied at commit, and the batch is still pending, so overwriting is race-free.

---

### 9.9 X-13 — don't rebuild the present queue twice

**`MTLGSRender.cpp:1090-1101`:**

```cpp
		if (m_present_resources)
		{
			const command_recorder::queue_fault present_fault = m_present_resources->recorder.take_queue_fault();

			if (present_fault == command_recorder::queue_fault::ignored)
			{
				// Compositions committed to the dead queue before the present
				// thread adopts the rebuilt one fail too, under the current
				// epoch.  Rebuilding again would discard the unadopted queue
				// and spend the recovery budget on one fault.
				if (m_present_resources->pending_queue.load(std::memory_order_acquire))
				{
					MTL_PROBE_LATCH(2, "present/recovery already pending");
				}
				else
				{
					recover_present_queue();
				}
			}
			else if (present_fault == command_recorder::queue_fault::hang)
			{
				rsx_log.error("Metal 4: keeping the present queue after a single hang; that composition is dropped");
			}
		}
```

Apply the same guard in `recover_gpu_queue` (`:917-919`) before storing `pending_queue`: if one is already pending, keep it and log.

---

### 9.10 X-11 — state and assert the direct-depth invariants

**`MTLSurface.cpp:285-288`.** Correct the comment:

```cpp
		// Once the pass has its mirror, a depth write inside the pass must
		// not copy it again.  A pass that has written depth cannot sample its
		// attachment (the tile holds the new value, memory the old one), so a
		// fresh copy would only split the pass and read the tile it is about to
		// overwrite.
```

**`MTLDrawPrepare.cpp:2470`.** Gate the direct path on a switch, and audit the invariant:

```cpp
			static const bool force_mirror = std::getenv("MTL_FORCE_DEPTH_MIRROR") != nullptr;

			if (!force_mirror &&
				!m_ctx->draw_state.depth_stencil.depth_write_enabled &&
				!depth_surface->depth_written_in_pass(target_pass))
			{
				// Memory equals the tile only while the pass loaded depth and
				// nothing cleared it in the tile: draws open with mask 0 and
				// clears close their own pass.
				AUDIT(!candidate_join || frame.attachments.depth_load_action() == MTL::LoadActionLoad,
					"direct depth read in a pass that cleared depth");
```

`depth_load_action()` is a new getter on `framebuffer`. It returns the action `open_pass` set at `MTLFramebuffer.cpp:448`, stored in a member when the pass opens. `getenv` follows the existing probe pattern (`MTLCommandRecorder.cpp:3903`). Mark it with the scrub tags the release cut expects.

---

### 9.11 X-14 — move `jit_page` behind the native tier

- **`rpcs3/Emu/Cell/PPUThread.cpp:1217`, `:3990`:** wrap both calls in `#if RPCS3_CPU_NATIVE_TIER` … `#endif`, along with the `#include "Utilities/jit_page_index.h"`.
- **`rpcs3/Emu/CMakeLists.txt` and `Utilities/CMakeLists.txt`:** move `jit_page_index.cpp` into the `RPCS3_CPU_NATIVE_TIER` source list, next to `ppu_region_scan` and `jit_code_space` (the `e7dcd7a82` block at `:121`).
- **`rpcs3/tests/CMakeLists.txt`:** move `test_cpu_native_page_index.cpp` into the native-tier test list.
- **Commit:** `ppu: move the page-invalidation epoch behind the native tier; nothing reads it`.

### 9.12 X-15 — one index copy per draw, and tile cost weighted by instances

**`MTLDrawEmit.cpp`.** Before the tile decision (`:1587`), declare a per-draw cache that `emit_draw` captures by reference:

```cpp
		// A misaligned subrange is copied once per draw; every tile reuses it.
		std::vector<std::pair<u32, MTL::GPUAddress>> aligned_copies; // byte_offset -> copy
```

**In `emit_draw`, at `:1539-1553`:**

```cpp
						if (span.needs_copy)
						{
							const auto cached = std::find_if(aligned_copies.begin(), aligned_copies.end(),
								[&](const auto& entry) { return entry.first == byte_offset; });

							if (cached != aligned_copies.end())
							{
								subrange_address = cached->second;
							}
							else
							{
								... existing alloc + memcpy ...
								subrange_address = ring.address() + aligned_offset;
								aligned_copies.emplace_back(byte_offset, subrange_address);
							}
						}
```

**Cost (`:1587`):**

```cpp
		const u32 instances = std::max<u32>(draw_plan.instance_count, 1);
		const u32 tile_cost = static_cast<u32>(std::min<u64>(
			static_cast<u64>(m_ctx->program.fp_metadata.weighted_instruction_count) * instances, 4096));
```

`plan_tiles` already clamps to [1, 4096]; the `min` keeps the product in `u32`.

### 9.13 X-16 — scale caps, not baselines

- **`MTLConstants.cpp`.** Drop `* tier` from the five initial sizes. The rings grow on demand (`:239-241`):

```cpp
		const u64 stream_bytes = present_profile ? 4096u : stream_capacity;
		const u64 overlay_vertex_bytes = present_profile ? 256u * 1024u : overlay_vertex_capacity;
		...
			set.volatile_stream.init(resources, present_profile ? 4096u : volatile_capacity);
			set.index.init(resources, present_profile ? 4096u : index_capacity);
			set.instructions.init(resources, present_profile ? 4096u : instruction_capacity);
```

- **`MTLResourceManager.cpp:638-639`:**

```cpp
		constexpr u64 max_private_block = 256ull << 20;
		m_shared.init(m_device, MTL::StorageModeShared, present_profile ? present_block_size : shared_block_size * tier, &dev);
		m_private.init(m_device, MTL::StorageModePrivate,
			present_profile ? present_block_size : std::min<u64>(private_block_size * tier, max_private_block), &dev);
```

- **`MTLDevice.h`, `memory_tier_multiplier`:** change `48ull << 30` to `40ull << 30`.
- The upload cap (`MTLCommandRecorder.cpp:4396`), the spill budget (`:4401`) and the readback pool (`d718515a0`) keep their `* tier`: those are caps.

### 9.14 X-17 — pin the memoryless exemption with a test

Add `test_rsx_metal4_device_lifecycle.cpp::memoryless_heap_not_capped`: build a `heap_pool` with the cap at 0 bytes, request a memoryless heap, and expect success. If a test can't create a Metal device, drop the guard instead and record it as an MS-2 prerequisite.

### 9.15 X-18 — scrubber gaps (`.metal4-release-scrub.py`)

**`comment_scope_violations` (`:593-626`).** Check every commit being pushed, not only HEAD:

```python
def comment_scope_violations(root: Path) -> list[tuple[str, str]]:
    base = subprocess.run(["git", "-C", str(root), "rev-parse", "--verify", "-q", "@{u}"],
                          capture_output=True, text=True)
    upstream = base.stdout.strip() if base.returncode == 0 else "origin/metal4"
    revs = subprocess.run(["git", "-C", str(root), "rev-list", f"{upstream}..HEAD"],
                          capture_output=True, text=True)
    commits = revs.stdout.split() if revs.returncode == 0 else ["HEAD"]

    violations: list[tuple[str, str]] = []
    for commit in commits:
        subject = subprocess.run(["git", "-C", str(root), "log", "-1", "--format=%s", commit],
                                 capture_output=True, text=True)
        if subject.returncode or not re.search(r"(?i)\b(comments?|prose|hygiene)\b", subject.stdout):
            continue
        ... the existing body, with "HEAD" replaced by commit and "HEAD^" by f"{commit}^" ...
    return violations
```

Run this before the `release/metal4` squash, because the squash message never matches.

**Header gate (`:2041`, `:2630`).** Widen both prefix tuples:

```python
if rel.startswith(("rpcs3/Emu/RSX/", "rpcs3/Emu/Cell/", "Utilities/", "rpcs3/util/"))
```

### 9.16 X-19 — fault counter

- **`Utilities/Thread.cpp:1611`:** `g_rsx_faults.fetch_add(1, std::memory_order_relaxed);`. If `atomic_t` lacks the overload, use `g_rsx_faults.raw().fetch_add(...)` or make it `std::atomic<u64>`.
- **`MTLPresentFrame.cpp`, stats line.** Keep `m_stats_log_last` beside the deadline, and print the rate:

```cpp
				const f64 elapsed = std::chrono::duration<f64>(now - m_stats_log_last).count();
				m_stats_log_last = now;
				const u64 faults = g_rsx_faults.exchange(0);
				... "guest faults %.0f/s" ..., elapsed > 0.0 ? faults / elapsed : 0.0
```

### 9.17 X-20 — debug group on a null encoder

**`MTLCommandRecorder.cpp:4063`:** `if (encoder && g_cfg.video.metal_diagnostics)`.

### 9.18 X-21 — an unsynchronised RSX commit counts as a drop for invalidation

**`MTLCommandRecorder.cpp`.** At both places that set `recent->unsynchronised` (`:5294`, `:5365`), add:

```cpp
					note_dropped(completion, drop_kind::unsynchronised);

					// Never downgrade a pending hang or ignored fault to this one.
					queue_fault none = queue_fault::none;
					m_queue_fault.compare_exchange_strong(none, queue_fault::unsynchronised, std::memory_order_acq_rel);
```

Use a new `queue_fault::unsynchronised` value. Declare `void replay_dropped_labels(u64 completion);` in the private section with the other ledger helpers (§9.3, §9.4).

**`MTLGSRender.cpp`, in the fault handling at `:1067`:**

```cpp
		if (rsx_fault == command_recorder::queue_fault::unsynchronised)
		{
			// The commit ran, but on data its cross-queue edge did not cover.
			invalidate_dropped_commit_writes(m_frame_resources->recorder, m_frame_resources->cache);
			invalidate_samplers();
		}
```

Delete the separate `take_unsynchronised_commits` path in `MTLSync.cpp:238-241`. In the present-side branch, log the present recorder's count once per run.

### 9.19 X-22 — seqlock fields

This is resolved by §9.2, which deletes the seqlock. If §9.2 is deferred, make `m_external_event` a `std::atomic<MTL::SharedEvent*>` and `m_external_value` a `std::atomic<u64>`, read and written relaxed inside the existing sequence protocol (`MTLResourceManager.h:413-414`, `MTLResourceManager.cpp:1199-1200`, `:1222-1223`).

### 9.20 X-23 — cleanups

- **`MTLCommandRecorder.cpp:5380-5384`:**

```cpp
			// A GPU error is not a completed commit.  The completion event is
			// still advanced past a recoverable one, so no waiter blocks forever,
			// and the drop is recorded in the ledger, which every result reader
			// consults before trusting the timeline (labels, readback, ZCULL,
			// surface invalidation).
```

- **`MTLSurface.cpp:1314`, `:1364`:** move `cmd.note_surface_write(memory_range);` below the early-return checks of `resolve()` and `unresolve()`, so that it runs only when a pass or dispatch is encoded.
- **`MTLGSRender.cpp:539-541`:** "The recorder below is used by the present thread, which runs every composition."
- **`MTLGSRender.cpp:828`:** move the anonymous namespace holding `invalidate_dropped_commit_writes` to the top of the file, after the includes.
- **Dispatch-thread log.** Replace the `rsx_log.error` on Metal's dispatch thread with a field in the feedback record, logged by `process_feedback` on the owning thread (the L-2 pattern).
