// The guest's synchronisation with the GPU.  Labels, semaphores, the local
// task and the page-fault path all answer one question -- what does the guest
// have to wait for, and what invalidates when it writes guest memory -- and they
// share the frame's commit and flush state, so they are one unit.
#include "MTLDevice.h"

#include "MTLGSRender.h"

#include "MTLCapture.h"
#include "MTLCommandRecorder.h"
#include "MTLDiagnosticState.h"
#include "MTLFlushQueue.h"
#include "MTLFrameResources.h"
#include "MTLInstrumentation.h"
#include "MTLResourceManager.h"
#include "MTLStats.h"
#include "MTLSurfaceCache.h"
#include "MTLTextureCache.h"

#include "Emu/Memory/vm.h"
#include "Emu/Memory/vm_locking.h"
#include "Emu/RSX/NV47/HW/context_accessors.define.h"
#include "Emu/RSX/RSXOffload.h"
#include "Emu/RSX/RSXThread.h"
#include "Emu/RSX/Utils/rsx_utils.h"
#include "Emu/system_config.h"
#include "Emu/System.h"
#include "util/logs.hpp"

#include <algorithm>
#include <execinfo.h>
#include <string>
#include <vector>

#ifdef RSX_ENABLE_METAL4

namespace mtl
{
	using namespace mtl::capture;

	// A mid-frame wait must submit: the guest can wait on a label that only the
	// GPU can release, and the GPU cannot progress on a frame that has not been
	// committed.
	void MTLGSRender::on_semaphore_acquire_wait()
	{
		// TODO(excise): level 1; block timer.
		MTL_PERF_SCOPE(1, "sync/semaphore wait");

		// This path is a guest spin, so it fires millions of times a session.  It is
		// counted and classified and it never prints a line: a trace line here
		// produced three quarters of one measured log (anti-flood rule).
#if MTL_PERF_ENABLED
		// TODO(excise): level 2; the wait count and the flush depth at the wait.
		{
			const u32 pending_flushes = m_flush_queue ? static_cast<u32>(m_flush_queue->pending.size()) : 0u;

			MTL_PROBE_TOTAL(2, "sync/semaphore waits", 1);
			// The key is the flush depth, capped at four: key 4 means four or more.
			MTL_PROBE_HISTOGRAM(2, "sync/semaphore wait flush depth", pending_flushes < 4 ? pending_flushes : 4, "pending flushes");
			if (m_frame_open)
			{
				MTL_PROBE_LATCH(2, "sync/semaphore wait/frame open");
			}
			else
			{
				MTL_PROBE_LATCH(2, "sync/semaphore wait/frame closed");
			}
		}
#endif // MTL_PERF_ENABLED

		// A guest waiting on a label waits on a write that is still being recorded, so
		// the frame commits here.  The commit does not wait: the guest's own wait is
		// the wait, and the slot comes back on the next encoder.
		if (m_frame_open && (m_frame_resources->recorder.label_writes_pending() || m_frame_resources->recorder.commit_requested()))
		{
			// TODO(excise): level 2; a guest wait that made the frame commit.
			MTL_PROBE_LATCH(2, "sync/semaphore wait/label commit");
			m_frame_resources->recorder.commit_pending_labels();
		}

		// A pending flush request, or an emu flip the guest is waiting on, runs the
		// local task here.  The
		// wait does not submit or close the frame: the frame stays open until its
		// flip presents it, because a flip that finds the frame closed is a frozen
		// image.
		if ((m_flush_queue && !m_flush_queue->pending.empty()) ||
			RSX(m_ctx)->display_ctrl().has_flip_request(rsx::thread::flip_request::emu_requested))
		{
			RSX(m_ctx)->do_local_task(rsx::FIFO::state::lock_wait);
		}
	}

	// The FIFO announces a result the guest is about to read.  Vulkan turns
	// the same hint into a flush request so the later blocking read does not pay
	// for the whole submission.  Metal has one serial
	// queue, so the equivalent is to commit the buffer now, without waiting: the
	// copy runs while the RSX thread keeps encoding, and the read then waits on a
	// commit that is already in flight.
	void MTLGSRender::on_sync_hint(rsx::FIFO::interrupt_hint hint, rsx::reports::sync_hint_payload_t payload)
	{
		// Without an open frame there is no encoding to overlap, and the read path
		// commits on its own.
		if (!m_frame_open || !m_frame_resources)
		{
			return;
		}

		// A hint can arrive every draw, but the request it makes is idempotent and
		// deferred to the next pass boundary, so repeated hints share the one
		// pending commit instead of paying a pass split each.  A hint that no pass
		// intervenes in is serviced by the local task.
		switch (hint)
		{
		case rsx::FIFO::interrupt_hint::conditional_render_eval:
			// The Metal backend owns its occlusion queries (occlusion_queries()
			// returns its own provider), so the shared ZCULL control the urgency
			// test reads is null here and cannot be consulted.
			break;
		case rsx::FIFO::interrupt_hint::zcull_sync:
			// The shared ZCULL control raises its sync tag before it calls the
			// backend, so it never sends this hint again for the same report.
			// Dropping it would leave the guest polling a value whose commit was
			// never requested; Vulkan flushes unconditionally here too.
			break;
		default:
			return;
		}

		(void)payload;

		// A hint has no CPU waiter, so it must not force an immediate
		// commit.  A one-millisecond deadline coalesces every hint of the next few
		// draws into one commit at the next pass boundary or the next local task,
		// and still bounds how long a guest poll of the value can go unanswered.
		constexpr auto hint_commit_deadline = std::chrono::milliseconds(1);
		mtl::stats::get().hint_commits.fetch_add(1, std::memory_order_relaxed);
		m_frame_resources->recorder.request_commit(std::chrono::steady_clock::now() + hint_commit_deadline);
	}

	// Wait for the GPU to write a guest label.  The recorder owns the label
	// addresses and the commits that carry them, so this is a wait on a value and
	// never a queue round trip.
	bool MTLGSRender::sync_label(u32 address)
	{
		// The recorder owns the label addresses and the commits that carry them.
		// Without frame resources there is no GPU label write to wait for.
		if (!m_frame_resources)
		{
			return false;
		}

		return m_frame_resources->recorder.sync_label(address);
	}

	// A back-end semaphore release publishes to guest memory.  Metal has no host
	// GPU label path, so the CPU write must follow the GPU work it releases.  The
	// current slot commits and returns; its later commit proves every earlier
	// commit complete because the queue is serialized.
	// Without this wait the guest can recycle the FIFO while the GPU still reads
	// it, and the RSX thread then dies with a dead FIFO queue.
	bool MTLGSRender::release_GCM_label(u32 type, u32 address, u32 data)
	{
		// TODO(excise): level 1; block timer.
		MTL_PERF_SCOPE(1, "sync/label release");

		if (!m_frame_resources)
		{
			return false;
		}

		// A label is the only signal the GPU gives the guest, so the GPU performs the
		// write, in stream order.  A CPU write cannot be ordered against the work the
		// release hands back, and making the RSX thread wait for the GPU at every
		// release keeps the frame rate at the GPU's rate.
		open_frame();

		// The guest word is big-endian, so the copy moves the bytes a CPU store would
		//
		const u32 value = std::bit_cast<u32, be_t<u32>>(data);

		// TODO(excise): level 2; the boot producer waits on this word.
		MTL_NOTE(2, "sync/label release type=0x%x addr=0x%x value=0x%x open=%d\n",
			type, address, value, m_frame_open ? 1 : 0);

		if (m_frame_open && m_frame_resources->recorder.write_label(address, value))
		{
			// Any label type can be waited on by the guest without an RSX acquire,
			// not only the back-end release, so every staged write asks for a
			// commit.  Committing here would close the open pass (tile store,
			// then reload of every attachment), so the commit is deferred to the
			// next pass boundary.  The deadline covers a parked FIFO that never
			// reaches one and lives with the request in the timeline.
			constexpr auto label_commit_deadline_us = std::chrono::microseconds(150);
			m_frame_resources->recorder.request_commit(std::chrono::steady_clock::now() + label_commit_deadline_us);
			return true;
		}

		// The GPU cannot reach the address, so the caller stores it after the GPU has
		// stopped reading the range.
		if (m_frame_open)
		{
			m_frame_resources->recorder.flush_for_readback();
		}
		else if (!m_frame_resources->recorder.wait_idle())
		{
			rsx_log.error("Metal 4: a label release found GPU work in flight after the feedback timeout");
		}

		// TODO(excise): level 2; the label releases that still drain the GPU.
		MTL_PROBE_LATCH(2, "sync/label release drained");

		return false;
	}

	// The flush runs here, on the RSX thread, because it needs an encoder and the
	// fault that asked for it runs on a guest thread.
	// A request is released by the faulting thread once it has consumed its result,
	// so the list keeps the requests that are still in flight.
	bool MTLGSRender::on_local_task(rsx::FIFO::state)
	{
		// TODO(excise): level 1; block timer.
		MTL_PERF_SCOPE(1, "local task");

		// The DMA offloader faulted and is waiting for the RSX thread.  Flush
		// its range before any other queued work, then release the handshake.
		if (m_offloader_deadlock.load(std::memory_order_acquire))
		{
			// TODO(excise): level 1; the offloader handshake cleared.
			MTL_PERF_SCOPE(1, "local task/offloader fault");
			on_invalidate_memory_range(m_offloader_fault_ctx, m_offloader_fault_range, m_offloader_fault_cause);
			m_offloader_deadlock.store(false, std::memory_order_release);
		}

		// A commit whose cross-queue wait the system abandoned ran on
		// incomplete data.  Nothing can be rolled back, so every resolved unit is
		// re-resolved on the next draw instead of keeping an image the commit
		// filled without its edge.
		if (m_frame_resources && m_frame_resources->recorder.take_unsynchronised_commits())
		{
			invalidate_samplers();
		}

		if (m_flush_queue && m_frame_resources)
		{
			// TODO(excise): level 1; block timer.
			MTL_PERF_SCOPE(1, "local task/drain queue");

			std::lock_guard lock(m_flush_queue->guard);

			// A request leaves the queue once its owner has stopped waiting and the
			// RSX thread has serviced it.  A request with no flush work is never
			// waited on, so its `received` is set at the post; the `processed` term
			// keeps it until the loop below has applied its sampler flags.
			m_flush_queue->pending.remove_if([](const flush_queue::request& q) { return q.received.load() && q.processed.load(); });
			// TODO(excise): level 1; instantaneous value.
			MTL_PERF_GAUGE(1, "local task/pending requests", m_flush_queue->pending.size());

			for (flush_queue::request& request : m_flush_queue->pending)
			{
				if (request.processed.load())
				{
					continue;
				}

				// The request may have arrived between two frames, and the recorder
				// has no command buffer open while the ring slot is idle.
				{
					// TODO(excise): level 1; block timer.
					MTL_PERF_SCOPE(1, "local task/drain/open frame");
					open_frame();
				}

				// The frame may have refused to open: a lost device, a hang the
				// queue survived, or a slot that never completed.  The recorder has
				// no command buffer of this frame's then, so a flush recorded now
				// would be reset by the next begin_frame without ever committing,
				// and the faulting thread would be told its bytes are in memory and
				// retry an access over data the GPU still owns.  Release the
				// request as abandoned so the waiter takes its fault path.
				if (!m_frame_open)
				{
					rsx_log.error("Metal 4: a texture flush could not open a frame; the request is abandoned, guest memory is left as the GPU has it");
					request.processed.store(static_cast<u32>(flush_queue::request_status::abandoned));
					request.processed.notify_all();
					continue;
				}

				{
					// TODO(excise): level 1; block timer.
					MTL_PERF_SCOPE(1, "local task/drain/flush all");
					m_frame_resources->textures.flush_all(m_frame_resources->recorder, request.sections);
				}

				// TODO(excise): level 1; running total.
				MTL_PERF_COUNT(1, "local task/requests serviced", 1);

				if (request.invalidate_samplers)
				{
					// A cached image became invalid, so every unit re-resolves on its
					// next draw.  The flags are the RSX thread's
					// to write, because the faulting thread cannot touch them.
					invalidate_samplers();
					// TODO(excise): level 1; running total.
					MTL_PERF_COUNT(1, "local task/sampler invalidations", 1);
				}

				// Wake the faulting thread at once: it blocks on this flag, and
				// the page it faulted on is writable again now.
				request.processed.store(static_cast<u32>(flush_queue::request_status::serviced));
				request.processed.notify_all();
			}
		}

		// A label whose write never reached a pass boundary because the FIFO parked
		// must still become visible: the guest is waiting on it.  The deadline
		// travels with the request, so there is no backend-side clock to consult.
		if (m_frame_open && m_frame_resources &&
			m_frame_resources->recorder.commit_due(std::chrono::steady_clock::now()))
		{
			// TODO(excise): level 2; a parked FIFO that forced a label commit.
			MTL_PROBE_LATCH(2, "sync/label commit deadline");
			m_frame_resources->recorder.commit_pending_labels();
		}

		// A ZCULL report is the same kind of out-of-band dependency: the shared
		// control does not re-send its hint, and the result becomes final only when
		// the commit that counts the query is submitted.  With the FIFO idle no pass
		// boundary will do it, so commit here just as the label deadline does.
		if (m_frame_open && m_frame_resources && RSX(m_ctx)->is_fifo_idle(m_ctx) &&
			m_frame_resources->zcull_control.open_query_pending())
		{
			MTL_PROBE_LATCH(2, "sync/zcull commit backstop");
			m_frame_resources->recorder.commit_open_no_wait("zcull backstop");
		}

		// The thread owns the flips, the invalidations and the native-UI path; the
		// backend only drains its deferred work.
		return true;
	}

	// A guest write to a range a surface owns invalidates that surface, because
	// the guest bytes are canonical and the host copy is now stale
	//
	void MTLGSRender::write_barrier(u32 memory_address, u32 memory_range)
	{
		// TODO(excise): level 1; block timer.
		MTL_PERF_SCOPE(1, "sync/write barrier");
		if (!m_frame_resources)
		{
			return;
		}

		// TODO(excise): level 2; the write-barrier stream and a coarse size bucket
		// (area J).  The bucket is 0 for a range up to 256 bytes, 1 to 4 KiB, 2 to
		// 64 KiB and 3 above.
		MTL_PROBE_LATCH(2, "sync/write barrier");
		MTL_PROBE_HISTOGRAM(2, "sync/write barrier size",
			memory_range <= 256 ? 0 : memory_range <= 4096 ? 1 : memory_range <= 65536 ? 2 : 3, "barrier range bucket");

#if MTL_DEBUG_LOGS
		static u32 diagnostic_barriers = 0;

		// TODO(excise): level 3; the first write barriers of the run.
		if (diagnostic_barriers++ < 16)
		{
			MTL_NOTE(3, "Metal 4: write_barrier 0x%x + 0x%x", memory_address, memory_range);
		}
#endif // MTL_DEBUG_LOGS

		m_frame_resources->cache.invalidate_range(utils::address_range32::start_length(memory_address, memory_range));

		// The guest bytes behind a cached vertex range changed, so the
		// converted copy is stale.
		m_frame_resources->vertex_cache.purge_range(memory_address, memory_range);
	}

	// A guest access to a locked page invalidates the sections that overlap it
	// A fault on a guest thread is recorded and queued for
	// the RSX thread, which owns the encoders.  A fault on the RSX thread itself
	// cannot be queued for that thread, so it flushes in place
	//
	bool MTLGSRender::on_access_violation(rsx::context* ctx, u32 address, bool is_writing)
	{
		// TODO(excise): level 1; block timer.
		MTL_PERF_SCOPE(1, "fault");

		// The frame resources are published atomically, so a guest thread
		// sees either the caches the renderer built or nothing at all.  Reading the
		// unique_ptr from this thread would race the RSX thread's teardown.
		frame_resources* const frame = m_frame_published.load(std::memory_order_acquire);

		if (ctx != m_ctx || !frame)
		{
			return false;
		}

		// The DMA offloader can fault into a page this renderer protected
		// while the RSX thread is waiting on the offloader.  It cannot encode a
		// flush and it cannot wait for a local task that only runs once the RSX
		// thread is free, so it stores the fault and lets the RSX thread service it
		//
		if (g_fxo->get<rsx::dma_manager>().is_current_thread())
		{
			ensure(!m_offloader_deadlock.load(std::memory_order_relaxed));

			m_offloader_fault_ctx = ctx;
			m_offloader_fault_range = g_fxo->get<rsx::dma_manager>().get_fault_range(is_writing);
			m_offloader_fault_cause = is_writing ? rsx::invalidation_cause::write : rsx::invalidation_cause::read;

			g_fxo->get<rsx::dma_manager>().set_mem_fault_flag();
			m_offloader_deadlock.store(true, std::memory_order_release);
			RSX(m_ctx)->raise_backend_interrupt();

			// Wait for the RSX thread to clear the handshake.  A lost device stops
			// servicing it, so observe the loss rather than spin through shutdown.
			while (m_offloader_deadlock.load(std::memory_order_acquire) &&
				!m_device->lost_flag().load(std::memory_order_relaxed) && !Emu.IsStopped())
			{
				utils::pause();
			}

			g_fxo->get<rsx::dma_manager>().clear_mem_fault_flag();
			return true;
		}

		// TODO: the RSX thread faults on this page while it owns it, every frame,
		// and the access that reaches a protected page is still to be found.  A
		// wait for this thread stalls the whole run ("Thread [rsx::thread] is too
		// sleepy"), so the flush runs in place until the access is known.
		const bool can_flush = RSX(m_ctx)->is_current_thread();

		// EXCISE-BEGIN fault-thread-trace
		// Both branches are diagnostics: the RSX-thread branch only traces and
		// counts, so the whole if/else must go together or the else is left
		// without its if.
		if (can_flush)
		{
			// A fault on the RSX thread is not an error; it means a CPU read
			// reached a page this renderer protected.  It is handled in place, so it
			// stays at trace instead of writing a notice line for every frame.
			MTL_NOTE(3, "Metal 4: access violation 0x%x, writing %u, on the RSX thread", address, is_writing ? 1u : 0u);
			// TODO(excise): level 1; running total.
			MTL_PERF_COUNT(1, "fault/on RSX thread", 1);
		}
		else
		{
			// TODO(excise): level 3; per-event trace line.
			MTL_NOTE(3, "Metal 4: access violation 0x%x, writing %u", address, is_writing ? 1u : 0u);
			// TODO(excise): level 1; running total.
			MTL_PERF_COUNT(1, "fault/on guest thread", 1);
		}
		// EXCISE-END fault-thread-trace

		const rsx::invalidation_cause cause = is_writing
			? (can_flush ? rsx::invalidation_cause::write : rsx::invalidation_cause::deferred_write)
			: (can_flush ? rsx::invalidation_cause::read : rsx::invalidation_cause::deferred_read);

		if (!can_flush)
		{
			// The count that says whether the deferred path is the normal
			// path or the exception.  The RSX thread's own in-place fault is not
			// deferred and is counted by the trace instead.
			stats::get().deferred_faults.fetch_add(1, std::memory_order_relaxed);
		}

		// EXCISE-BEGIN fault-kind-counters
		if (can_flush)
		{
			if (is_writing)
			{
				// TODO(excise): level 1; running total.
				MTL_PERF_COUNT(1, "fault/direct write", 1);
			}
			else
			{
				// TODO(excise): level 1; running total.
				MTL_PERF_COUNT(1, "fault/direct read", 1);
			}
		}
		else
		{
			if (is_writing)
			{
				// TODO(excise): level 1; running total.
				MTL_PERF_COUNT(1, "fault/deferred write", 1);
			}
			else
			{
				// TODO(excise): level 1; running total.
				MTL_PERF_COUNT(1, "fault/deferred read", 1);
			}
		}
		// EXCISE-END fault-kind-counters

		{
			// TODO(excise): level 1; block timer.
			MTL_PERF_SCOPE(1, "fault/mm flush");
			rsx::mm_flush(address);
		}

		auto result = [&] {
			// TODO(excise): level 1; block timer.
			MTL_PERF_SCOPE(1, "fault/invalidate address");

			if (!can_flush)
			{
				// A guest thread never encodes.  The deferred causes only
				// classify the sections; the RSX thread flushes them from the queued
				// request below, so this thread cannot split or open a pass.
				return frame->textures.invalidate_address_deferred(address, cause);
			}

			return frame->textures.invalidate_address(frame->recorder, address, cause);
		}();

		if (!result.violation_handled)
		{
			// The fault is not the texture cache's; the thread then asks ZCULL.
			// TODO(excise): level 1; running total.
			MTL_PERF_COUNT(1, "fault/unhandled", 1);
			return false;
		}

		// TODO(excise): level 1; running total.
		MTL_PERF_COUNT(1, "fault/handled", 1);

		// EXCISE-BEGIN fault-census
		// The deferred faults are the readback storm's input; note the
		// address so the census says whether they concentrate on one target.
		if (!can_flush && probe::at_least(5))
		{
			probe::census_note_fault(address);

			// The first 32 deferred faults carry the shape of the section set,
			// because the address count alone cannot say whether a fault walks a
			// texture alias or re-faults one page it should have re-locked.
			static std::atomic<u32> traced{0};
			const u32 index = traced.fetch_add(1, std::memory_order_relaxed);

			if (index < 32)
			{
				rsx_log.notice("Metal 4: deferred fault %u addr 0x%x writing %u read %u deferred %u range 0x%x+0x%x flush %zu unprotect %zu",
					index, address, is_writing ? 1u : 0u, result.cause.is_read() ? 1u : 0u,
					result.cause.deferred_flush() ? 1u : 0u,
					result.fault_range.start, result.fault_range.length(),
					result.sections_to_flush.size(), result.sections_to_unprotect.size());

				for (const auto* section : result.sections_to_flush)
				{
					rsx_log.notice("Metal 4:   section 0x%x+0x%x class %u context %u flushable %u locked %u",
						section->get_section_base(), section->get_section_size(),
						static_cast<u32>(section->get_format_class()), static_cast<u32>(section->get_context()),
						section->is_flushable() ? 1u : 0u, section->is_locked() ? 1u : 0u);
				}
			}
		}
		// EXCISE-END fault-census
		// TODO(excise): level 1; running total.
		MTL_PERF_COUNT(1, "fault/flushable sections", result.num_flushable);
		// TODO(excise): level 1; running total.
		MTL_PERF_COUNT(1, "fault/sections to flush", result.sections_to_flush.size());
		// TODO(excise): level 1; running total.
		MTL_PERF_COUNT(1, "fault/sections to unprotect", result.sections_to_unprotect.size());

		// EXCISE-BEGIN fault-rsx-thread-trace
		// The RSX thread faulting on a page it owns is traced in place,
		// because the remaining question is which access reaches it.  Bounded to
		// the first 32 occurrences; each carries the call chain so the CPU copy,
		// hash read or vertex window is named rather than guessed.
		if (can_flush)
		{
			static std::atomic<u32> traced{0};
			const u32 index = traced.fetch_add(1, std::memory_order_relaxed);

			if (index < 32)
			{
				void* frames[8]{};
				const int depth = backtrace(frames, static_cast<int>(std::size(frames)));

				rsx_log.notice("Metal 4: RSX-thread fault %u addr 0x%x writing %u, range 0x%x+0x%x, flush %zu, unprotect %zu",
					index, address, is_writing ? 1u : 0u,
					result.fault_range.start, result.fault_range.length(),
					result.sections_to_flush.size(), result.sections_to_unprotect.size());

				for (int i = 2; i < depth && i < 5; ++i)
				{
					rsx_log.notice("Metal 4:   fault frame %p", frames[i]);
				}

				for (const auto* section : result.sections_to_flush)
				{
					rsx_log.notice("Metal 4:   section 0x%x+0x%x context %u flushable %u locked %u",
						section->get_section_base(), section->get_section_size(),
						static_cast<u32>(section->get_context()), section->is_flushable() ? 1u : 0u,
						section->is_locked() ? 1u : 0u);
				}
			}
		}
		// EXCISE-END fault-rsx-thread-trace

		if (can_flush)
		{
			// The flush ran on this call, so nothing is left to wait for, and the
			// flags below are this thread's to write in any case.
			if (result.invalidate_samplers)
			{
				invalidate_samplers();
			}

			return true;
		}

		const bool should_invalidate_samplers = result.invalidate_samplers;

		// A resolved sampler can outlive the section that backed it, so the
		// invalidation is published now, on the faulting thread, and consumed at the
		// next draw.  The queued request still carries the flush; this only removes
		// the wait for it.
		if (should_invalidate_samplers)
		{
			m_samplers_dirty.store(true, std::memory_order_release);
		}

		// The deferred path keeps sections_to_flush only when the RSX thread has to
		// write them back; every other handled fault unprotects in place, so an empty
		// set means the page is already writable and the faulting instruction can be
		// retried at once.
		const bool flush_pending = !result.sections_to_flush.empty();

		flush_queue::request* request = nullptr;
		{
			// TODO(excise): level 1; block timer.
			MTL_PERF_SCOPE(1, "fault/enqueue");
			std::lock_guard lock(m_flush_queue->guard);

			auto& queued = m_flush_queue->pending.emplace_back();
			queued.sections = std::move(result);
			queued.invalidate_samplers = should_invalidate_samplers;
			queued.received.store(!flush_pending);
			request = &queued;

			// TODO(excise): level 1; instantaneous value.
			MTL_PERF_GAUGE(1, "fault/queue depth", m_flush_queue->pending.size());
		}

		RSX(m_ctx)->raise_backend_interrupt();
		vm::temporary_unlock();

		if (flush_pending)
		{
			// The page keeps its protection until the flush reaches guest memory, so
			// the faulting instruction must not be retried before the request
			// completes.
			// TODO(excise): level 1; block timer.
			MTL_PERF_SCOPE(1, "fault/producer wait");

			if (!request->producer_wait(m_device->lost_flag()))
			{
				// The flush never ran (lost device, emulator stop, or a frame that
				// could not open).  The guest bytes are not in memory and the page
				// is still owned by the GPU, so this fault was not handled: say so
				// instead of retrying into it.
				rsx_log.error("Metal 4: a deferred texture flush was not serviced; the access is not retried");
				return false;
			}
		}
		// EXCISE-BEGIN fault-not-waited
		else
		{
			// Nothing is written back, so the request carries only the sampler flags,
			// which the RSX thread reads on its next pass.  This thread does not wait:
			// the wait would be a whole frame of the guest thread at a frame rate the
			// RSX thread already paces.
			// TODO(excise): level 1; running total.
			MTL_PERF_COUNT(1, "fault/not waited", 1);
		}
		// EXCISE-END fault-not-waited

		return true;
	}

}

#endif // RSX_ENABLE_METAL4