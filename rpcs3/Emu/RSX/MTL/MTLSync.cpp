// R8: the guest's synchronisation with the GPU.  Labels, semaphores, the local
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
#include "Emu/RSX/RSXThread.h"
#include "Emu/RSX/Utils/rsx_utils.h"
#include "Emu/system_config.h"
#include "util/logs.hpp"

#include <algorithm>
#include <string>
#include <vector>

#ifdef RSX_ENABLE_METAL4

namespace mtl
{
	using namespace mtl::capture;

	// A mid-frame wait must submit: the guest can wait on a label that only the
	// GPU can release, and the GPU cannot progress on a frame that has not been
	// committed (HLD-04 §4.3).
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
		// the wait, and the slot comes back on the next encoder (HLD-04 §4.3).
		if (m_frame_open && (m_frame_resources->recorder.label_writes_pending() || m_frame_resources->recorder.label_commit_due()))
		{
			// TODO(excise): level 2; a guest wait that made the frame commit.
			MTL_PROBE_LATCH(2, "sync/semaphore wait/label commit");
			m_frame_resources->recorder.commit_pending_labels();
		}

		// A pending flush request, or an emu flip the guest is waiting on, runs the
		// local task here (GLGSRender.cpp:1328-1335, VKGSRender.cpp:1136-1144).  The
		// wait does not submit or close the frame: the frame stays open until its
		// flip presents it, because a flip that finds the frame closed is a frozen
		// image (GLPresent.cpp:518-519, VKPresent.cpp:983-988).
		if ((m_flush_queue && !m_flush_queue->pending.empty()) ||
			RSX(m_ctx)->display_ctrl().has_flip_request(rsx::thread::flip_request::emu_requested))
		{
			RSX(m_ctx)->do_local_task(rsx::FIFO::state::lock_wait);
		}
	}

	// P-11: the FIFO announces a result the guest is about to read.  Vulkan turns
	// the same hint into a flush request so the later blocking read does not pay
	// for the whole submission (VKGSRender.cpp:1839-1870).  Metal has one serial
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

		// A commit is not free: it ends the open buffer and splits the open pass, so
		// a hint earns one only when the guest is really about to read the result
		// and not more often than every 50 ms.  Vulkan applies the same limit to
		// the conditional-render hint (VKGSRender.cpp:1857-1874).
		switch (hint)
		{
		case rsx::FIFO::interrupt_hint::conditional_render_eval:
		{
			// The Metal backend owns its occlusion queries (occlusion_queries()
			// returns its own provider), so the shared ZCULL control the urgency
			// test reads is null here and cannot be consulted.
			const auto now = get_system_time();

			if (now - m_last_sync_hint_commit < sync_hint_commit_interval_us)
			{
				return;
			}

			m_last_sync_hint_commit = now;
			break;
		}
		case rsx::FIFO::interrupt_hint::zcull_sync:
			// The shared ZCULL control raises its sync tag before it calls the
			// backend, so it never sends this hint again for the same report.
			// Dropping it would leave the guest polling a value whose commit was
			// never requested (S-3); Vulkan flushes unconditionally here too.
			break;
		default:
			return;
		}

		(void)payload;
		m_frame_resources->recorder.commit_for_sync_hint();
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
	// commit complete because the queue is serialized (MTLCommandRecorder Q4).
	// Without this wait the guest can recycle the FIFO while the GPU still reads
	// it, and the RSX thread then dies with a dead FIFO queue (LOG-FINDINGS L11).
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
		// release keeps the frame rate at the GPU's rate (L38, L129).
		open_frame();

		// The guest word is big-endian, so the copy moves the bytes a CPU store would
		// (VKGSRender.cpp:1726).
		const u32 value = std::bit_cast<u32, be_t<u32>>(data);

		// TODO(excise): level 2; the boot producer waits on this word.
		MTL_NOTE(2, "sync/label release type=0x%x addr=0x%x value=0x%x open=%d\n",
			type, address, value, m_frame_open ? 1 : 0);

		if (m_frame_open && m_frame_resources->recorder.write_label(address, value))
		{
			// Any label type can be waited on by the guest without an RSX acquire,
			// not only the back-end release, so every staged write asks for a
			// commit (S-4).  Committing here would close the open pass (tile store,
			// then reload of every attachment), so the commit is deferred to the
			// next pass boundary.  The deadline covers a parked FIFO that never
			// reaches one (A2).
			constexpr auto label_commit_deadline_us = std::chrono::microseconds(150);
			m_frame_resources->recorder.request_label_commit();
			m_label_commit_deadline = std::chrono::steady_clock::now() + label_commit_deadline_us;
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
	// fault that asked for it runs on a guest thread (GLGSRender.cpp:1329-1350).
	// A request is released by the faulting thread once it has consumed its result,
	// so the list keeps the requests that are still in flight.
	bool MTLGSRender::on_local_task(rsx::FIFO::state)
	{
		// TODO(excise): level 1; block timer.
		MTL_PERF_SCOPE(1, "local task");
		if (m_flush_queue && m_frame_resources)
		{
			// TODO(excise): level 1; block timer.
			MTL_PERF_SCOPE(1, "local task/drain queue");

			std::lock_guard lock(m_flush_queue->guard);

			// A request leaves the queue once its owner has stopped waiting and the
			// RSX thread has serviced it.  A request with no flush work is never
			// waited on, so its `received` is set at the post; the `processed` term
			// keeps it until the loop below has applied its sampler flags.
			m_flush_queue->pending.remove_if([](const flush_queue::request& q) { return q.received && q.processed; });
			// TODO(excise): level 1; instantaneous value.
			MTL_PERF_GAUGE(1, "local task/pending requests", m_flush_queue->pending.size());

			for (flush_queue::request& request : m_flush_queue->pending)
			{
				if (request.processed)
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
					// next draw (VKGSRender.cpp:1028).  The flags are the RSX thread's
					// to write, because the faulting thread cannot touch them.
					invalidate_samplers();
					// TODO(excise): level 1; running total.
					MTL_PERF_COUNT(1, "local task/sampler invalidations", 1);
				}

				request.processed = true;
			}
		}

		// A label whose write never reached a pass boundary because the FIFO parked
		// must still become visible: the guest is waiting on it (A2).
		if (m_frame_open && m_frame_resources &&
			(m_frame_resources->recorder.label_commit_due() || m_frame_resources->recorder.label_writes_pending()) &&
			std::chrono::steady_clock::now() >= m_label_commit_deadline)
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
	// (VKGSRender.cpp:1483).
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

		// P-7: the guest bytes behind a cached vertex range changed, so the
		// converted copy is stale.
		m_frame_resources->vertex_cache.purge_range(memory_address, memory_range);
	}

	// A guest access to a locked page invalidates the sections that overlap it
	// (VKGSRender.cpp:1277).  A fault on a guest thread is recorded and queued for
	// the RSX thread, which owns the encoders.  A fault on the RSX thread itself
	// cannot be queued for that thread, so it flushes in place
	// (GLGSRender.cpp:1281).
	bool MTLGSRender::on_access_violation(rsx::context* ctx, u32 address, bool is_writing)
	{
		// TODO(excise): level 1; block timer.
		MTL_PERF_SCOPE(1, "fault");
		if (ctx != m_ctx || !m_frame_resources)
		{
			return false;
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
			// B-13: a fault on the RSX thread is not an error; it means a CPU read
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
			return m_frame_resources->textures.invalidate_address(m_frame_resources->recorder, address, cause);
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
		// TODO(excise): level 1; running total.
		MTL_PERF_COUNT(1, "fault/flushable sections", result.num_flushable);
		// TODO(excise): level 1; running total.
		MTL_PERF_COUNT(1, "fault/sections to flush", result.sections_to_flush.size());
		// TODO(excise): level 1; running total.
		MTL_PERF_COUNT(1, "fault/sections to unprotect", result.sections_to_unprotect.size());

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

		// L-28: a resolved sampler can outlive the section that backed it, so the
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
		// retried at once (texture_cache.h:1329-1351).
		const bool flush_pending = !result.sections_to_flush.empty();

		flush_queue::request* request = nullptr;
		{
			// TODO(excise): level 1; block timer.
			MTL_PERF_SCOPE(1, "fault/enqueue");
			std::lock_guard lock(m_flush_queue->guard);

			auto& queued = m_flush_queue->pending.emplace_back();
			queued.sections = std::move(result);
			queued.invalidate_samplers = should_invalidate_samplers;
			queued.received = !flush_pending;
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
			// completes (GLGSRender.cpp:1298-1307).
			// TODO(excise): level 1; block timer.
			MTL_PERF_SCOPE(1, "fault/producer wait");
			request->producer_wait();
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