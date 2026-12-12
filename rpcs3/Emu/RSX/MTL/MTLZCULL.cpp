#include "MTLZCULL.h"

#ifdef RSX_ENABLE_METAL4

#include "MTLCommandRecorder.h"
#include "MTLInstrumentation.h"
#include "MTLResourceManager.h"

#include "Emu/RSX/RSXThread.h"
#include "Emu/system_config.h"

#include "util/logs.hpp"

#include <algorithm>

namespace mtl
{
	namespace
	{
		// One visibility counter is a uint64_t sample count.
		constexpr u32 counter_stride = sizeof(u64);
	}

	zcull::query_counter* zcull::counter(rsx::reports::occlusion_query_info* query)
	{
		if (query->slot_index >= counter_capacity)
		{
			return nullptr;
		}

		return &m_counters[query->slot_index];
	}

	void zcull::init(const device& /*dev*/, resource_manager& resources, command_recorder& recorder)
	{
		m_recorder = &recorder;
		m_resources = &resources;
		m_visibility = resources.new_buffer(counter_capacity * counter_stride, MTL::StorageModeShared);

		if (m_visibility)
		{
			resources.make_persistent(m_visibility);
		}

		// One all-ones word, so a shader that always declares the predicate
		// slot has a valid binding outside a conditional region.
		m_predicate_default = resources.new_buffer(sizeof(u32), MTL::StorageModeShared);
		if (m_predicate_default)
		{
			*static_cast<u32*>(m_predicate_default->contents()) = 0xFFFFFFFFu;
			resources.make_persistent(m_predicate_default);
		}

		for (u32 index = 0; index < counter_capacity; ++index)
		{
			m_free[index] = index;
		}
		m_free_count = counter_capacity;

		m_counters = {};
		m_deferred = {};
		m_deferred_count = 0;
		m_counting = false;
		m_counting_query = nullptr;
		m_exhaustion_logged = false;
	}

	void zcull::shutdown()
	{
		if (m_visibility && m_resources)
		{
			m_resources->defer_release(m_visibility);
		}

		if (m_predicate_default && m_resources)
		{
			m_resources->defer_release(m_predicate_default);
		}

		m_visibility = nullptr;
		m_predicate_default = nullptr;
		m_resources = nullptr;
		m_recorder = nullptr;
		m_counters = {};
		m_deferred = {};
		m_deferred_count = 0;
		m_free_count = 0;
		m_counting = false;
		m_counting_query = nullptr;
		m_exhaustion_logged = false;
	}

	MTL::Buffer* zcull::visibility_buffer(u32 /*slot*/) const
	{
		return m_visibility;
	}

	MTL::GPUAddress zcull::predicate_address(const rsx::reports::occlusion_query_info* query)
	{
		if (!query || !m_visibility || query->slot_index >= counter_capacity)
		{
			return 0;
		}

		query_counter& entry = m_counters[query->slot_index];
		if (!entry.owned || entry.index >= counter_capacity)
		{
			return 0;
		}

		// The draw that binds this counter can still be in the open commit,
		// so the index may not be reused until that commit has also completed.
		if (m_recorder)
		{
			entry.last_predicate_value = std::max(entry.last_predicate_value, m_recorder->open_commit_value());
		}

		// The counter is a uint64_t; the predicate shader reads its low word, and
		// the count never exceeds it in practice.
		return m_visibility->gpuAddress() + static_cast<u64>(entry.index) * sizeof(u64);
	}

	MTL::GPUAddress zcull::predicate_default_address() const
	{
		return m_predicate_default ? m_predicate_default->gpuAddress() : 0;
	}

	bool zcull::predicate_pending(const rsx::reports::occlusion_query_info* query) const
	{
		if (!query || !m_recorder || query->slot_index >= counter_capacity)
		{
			return false;
		}

		const query_counter& entry = m_counters[query->slot_index];
		if (!entry.owned || !entry.gated)
		{
			return false;
		}

		// The counter becomes readable once the commit that carries its last draw
		// is submitted.  While that value is still the open one, a same-pass or
		// same-commit predicate would see the zero written at query begin.
		return entry.end_value >= m_recorder->open_commit_value();
	}

	bool zcull::open_query_pending() const
	{
		if (!m_recorder)
		{
			return false;
		}

		const u64 open_value = m_recorder->open_commit_value();

		for (const query_counter& entry : m_counters)
		{
			if (entry.owned && entry.counted && entry.gated && entry.end_value == open_value)
			{
				return true;
			}
		}

		return false;
	}

	void zcull::on_frame_complete()
	{
		if (!m_recorder)
		{
			return;
		}

		// One monotone timeline orders every commit, so a counter whose value it
		// has reached can no longer be written.  A commit that never signalled
		// keeps its gate closed, which is the safe outcome.
		const u64 signaled = m_recorder->signaled_value();

		for (u32 index = 0; index < m_deferred_count;)
		{
			const deferred_release& pending = m_deferred[index];
			if (!pending.value || signaled >= pending.value)
			{
				push_free(pending.index);
				m_deferred[index] = m_deferred[--m_deferred_count];
				continue;
			}

			index++;
		}
	}

	void zcull::apply(MTL4::RenderCommandEncoder* encoder)
	{
		if (!encoder)
		{
			return;
		}

		// Resolve the recorded mode against the buffer.  While counting is on but
		// the pool gave the query no counter, there is nothing to count into, so the
		// mode falls back to Disabled.
		bool counting = m_counting;
		u32 offset = 0;
		query_counter* entry = (counting && m_counting_query) ? counter(m_counting_query) : nullptr;

		if (counting && (!entry || !entry->owned))
		{
			// The query has no counter (the pool was full).  Emit Disabled and do not
			// read a counter that was never allocated.
			counting = false;
		}
		else if (counting)
		{
			offset = entry->index * counter_stride;
		}

		// The mode is encoder state and does not cross encoders.  Every pass opens a
		// new render encoder, and Metal can give that encoder the address of one
		// that ended, so a cache keyed on the pointer is unsound: it can suppress
		// the mode for a whole pass whose draws then count nothing.  The
		// recorder's encoder generation changes on every open and close, so a cache
		// keyed on it can skip the per-draw re-emit without that risk.
		//
		// Boolean mode stops counting at the first passing fragment, which is all
		// the guest needs when precise_zpass_count is off; the shared write path
		// collapses any non-zero count to 0xFFFF in that case.
		MTL::VisibilityResultMode mode = MTL::VisibilityResultModeDisabled;
		if (counting)
		{
			mode = g_cfg.video.precise_zpass_count ? MTL::VisibilityResultModeCounting : MTL::VisibilityResultModeBoolean;
		}

		if (m_recorder)
		{
			const u32 generation = m_recorder->encoder_generation();

			if (generation == m_applied_generation && mode == m_applied_mode && offset == m_applied_offset)
			{
				return;
			}

			m_applied_generation = generation;
			m_applied_mode = mode;
			m_applied_offset = offset;
		}

		encoder->setVisibilityResultMode(mode, offset);

		if (counting)
		{
			// This encoder's frame can now write the counter, so its reuse must wait
			// for the counter's completion gate.
			entry->counted = true;
		}
	}

	void zcull::begin_occlusion_query(rsx::reports::occlusion_query_info* query)
	{
		query->result = 0;

		// TODO(excise): level 2; the ZCULL query stream (area I).
		MTL_PROBE_LATCH(2, "zcull/query began");

		// Record counting on for this query.  apply emits it on the open encoder.
		m_counting = true;
		m_counting_query = query;

		query_counter* entry = counter(query);
		if (!entry || !m_visibility)
		{
			// TODO(excise): level 2; a query with no counter is a different signature.
			MTL_PROBE_LATCH(2, "zcull/query refused");
			return;
		}

		entry->owned = false;

		if (m_free_count == 0)
		{
			// Every counter is live.  The query gets none, apply emits Disabled, and
			// get_result reports zero, which is the VK and GL answer for a query with
			// no counter.  Log once, because the pool is sized for every live
			// query and exhaustion means the deferred window is leaking.
			MTL_PROBE_LATCH(2, "zcull/counters exhausted");

			if (!m_exhaustion_logged)
			{
				m_exhaustion_logged = true;
				rsx_log.error("Metal 4: the occlusion counter pool is exhausted, a query reports no pixels");
			}

			return;
		}

		const u32 index = m_free[--m_free_count];

		entry->index = index;
		entry->end_value = 0;
		entry->begin_value = m_recorder ? m_recorder->open_commit_value() : 0;
		entry->counted = false;
		entry->gated = false;
		entry->owned = true;

		// Every pass carries VisibilityResultTypeAccumulate, so Metal never resets
		// the counter.  Clear it here.  The counter was free, so no in-flight frame
		// writes it.
		static_cast<u64*>(m_visibility->contents())[index] = 0;
	}

	void zcull::end_occlusion_query(rsx::reports::occlusion_query_info* query)
	{
		// Record counting off.  apply emits it on the open encoder before the next
		// draw.
		m_counting = false;
		m_counting_query = nullptr;

		query_counter* entry = counter(query);
		if (!entry || !entry->owned)
		{
			return;
		}

		// The query stops counting in the current frame, so the open commit is the
		// last that can hold a write for it.  Its value is the gate.
		entry->end_value = m_recorder ? m_recorder->open_commit_value() : 0;
		entry->gated = true;
	}

	bool zcull::query_ready(const query_counter& entry) const
	{
		if (!entry.gated)
		{
			return false;
		}

		// The completion event is the timeline.  The counters were encoded
		// before the open commit, so that commit's value covers them, and the event
		// proves it without waiting for a feedback delivery.
		return entry.end_value && m_recorder && m_recorder->signaled_value() >= entry.end_value;
	}

	bool zcull::check_occlusion_query_status(rsx::reports::occlusion_query_info* query)
	{
		const query_counter* entry = counter(query);
		if (!entry || !entry->owned)
		{
			// No counter: nothing to wait for.  get_result reports the sentinel.
			return true;
		}

		return query_ready(*entry);
	}

	void zcull::get_occlusion_query_result(rsx::reports::occlusion_query_info* query)
	{
		query_counter* entry = counter(query);
		if (!entry || !m_visibility)
		{
			// The handle is not a pool index.  -1 is the base class's "unknown /
			// fully visible" sentinel.
			query->result = -1;
			return;
		}

		if (!entry->owned)
		{
			// The query had draws but the pool gave it no counter.  Report zero, as
			// VK and GL do; -1 would run a block the guest expects to skip.
			query->result = 0;
			return;
		}

		// A forced read bypasses check_occlusion_query_status,
		// so the read itself must make the value final.  The flush commits the open
		// command buffer and waits for its feedback with a bound; it is the same
		// primitive the texture readback uses.
		if (entry->counted && !query_ready(*entry) && m_recorder)
		{
			m_recorder->flush_for_readback();

			if (!query_ready(*entry))
			{
				// A partial count is worse than a wait.  The guest consumes the
				// value to decide whether to run a whole block, so an unfinished
				// counter can drop visible work.  Wait for the timeline the counter is
				// gated on, exactly as a texture read-back does; the wait is bounded
				// by the recorder's own loss policy and returns false only when the
				// device is gone.
				if (!m_recorder->await_readback_value(entry->end_value, "ZPASS readback"))
				{
					rsx_log.error("Metal 4: the ZPASS readback never became final; reporting the unknown sentinel");
					query->result = -1;
					release_counter(*entry);
					return;
				}
			}
		}

		// The timeline value can be signalled before the commit's own feedback
		// record arrives, and the drop that matters here is only known from that
		// record.  Confirm first, so a counter from a dropped commit is never
		// reported as a real count.
		if (entry->counted && m_recorder &&
			!m_recorder->await_confirmation(entry->end_value, "ZPASS readback"))
		{
			rsx_log.error("Metal 4: the ZPASS readback never saw its commit's feedback; reporting the unknown sentinel");
			query->result = -1;
			release_counter(*entry);
			return;
		}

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

		const u64 samples = static_cast<u64*>(m_visibility->contents())[entry->index];
		query->result = static_cast<u32>(std::min<u64>(samples, 0xFFFF'FFFFu));
		release_counter(*entry);
	}

	void zcull::discard_occlusion_query(rsx::reports::occlusion_query_info* query)
	{
		query_counter* entry = counter(query);
		if (!entry || !entry->owned)
		{
			return;
		}

		release_counter(*entry);
	}

	void zcull::push_free(u32 index)
	{
		if (m_free_count < counter_capacity)
		{
			m_free[m_free_count++] = index;
			return;
		}

		// Every released counter is logged, and a full list means the index was
		// released twice; dropping it keeps the pool consistent.
		rsx_log.error("Metal 4: ZCULL counter %u released with the free list full", index);
	}

	void zcull::release_counter(query_counter& entry)
	{
		entry.owned = false;

		if (!entry.counted)
		{
			// Nothing ever counted into it, so no frame can write it.
			push_free(entry.index);
			entry.last_predicate_value = 0;
			return;
		}

		// C-4: a counter is safe to reuse only after every commit that could
		// write it (the query's end) and every commit that could read it as a
		// predicate has completed.  Gating on the write alone let a later
		// predicate read a counter that a new query had already zeroed.
		const u64 gate = std::max(entry.end_value, entry.last_predicate_value);

		if (gate && m_recorder && m_recorder->signaled_value() >= gate)
		{
			// The gate already passed, so the value is final and the index is safe.
			push_free(entry.index);
			entry.last_predicate_value = 0;
			return;
		}

		// The gate has not passed.  Defer the free until the timeline reaches the
		// commit that can still write or read the counter, so a reuse cannot
		// corrupt either use.
		deferred_release pending;
		pending.index = entry.index;
		pending.value = gate;

		if (!pending.value && m_recorder)
		{
			// A discard of an active query recorded no end.  The open commit is the
			// last that can hold a write for it.
			pending.value = m_recorder->open_commit_value();
		}

		entry.last_predicate_value = 0;

		// The deferred list is sized for every counter, and a release only
		// queues a counter that is not already deferred, so the push must fit.
		ensure(m_deferred_count < counter_capacity);
		m_deferred[m_deferred_count++] = pending;
	}
}

#endif // RSX_ENABLE_METAL4
