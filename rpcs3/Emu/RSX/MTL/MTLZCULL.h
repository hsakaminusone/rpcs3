#pragma once

#include "MTLDevice.h"

#ifdef RSX_ENABLE_METAL4

#include "Emu/RSX/RSXZCULL.h"

#include <array>

namespace mtl
{
	class command_recorder;
	class resource_manager;

	// The Metal 4 ZCULL backend.  It owns one persistent
	// visibility-result buffer and implements the five shared
	// occlusion_query_provider hooks with its counters.
	//
	// A counter is one uint64_t at a fixed offset in the buffer, and a counter is
	// owned by a query for the query's whole life.  Every pass descriptor carries
	// this buffer with VisibilityResultTypeAccumulate, so a counter never resets and
	// the draws of a query accumulate into it across passes, frames and slots.  The
	// RSX query that spans a frame therefore keeps all of its samples.
	//
	// Recording is a state and applying it is lazy.  The shared report machinery
	// calls begin_occlusion_query / end_occlusion_query between draws, when no
	// encoder is open, so those hooks only record the counting mode.  The draw path
	// holds the current encoder and calls apply, which emits the mode on it.
	//
	// Every call site is the RSX thread: the shared report machinery calls the five
	// overrides and the draw path calls apply and on_frame_complete.
	// The state therefore needs no lock.
	class zcull : public rsx::reports::occlusion_query_provider
	{
	public:
		// One counter per live query, and the shared pool holds every query, so the
		// pool is exactly occlusion_query_count counters (16 KiB).
		static constexpr u32 counter_capacity = rsx::reports::occlusion_query_count;

		// Create the visibility buffer and make it persistent.  A Metal 4 command
		// buffer holds no strong reference, so the buffer must stay resident for the
		// application lifetime.  The recorder supplies the completion gate and the
		// bounded flush that a forced read needs.
		void init(const device& dev, resource_manager& resources, command_recorder& recorder);
		void shutdown();

		// The one buffer holds every counter, so every slot returns it.  The
		// backend still passes the open slot, and the parameter is kept so its
		// call site is unchanged.  The pass descriptor must carry this buffer
		// before open_pass, with VisibilityResultTypeAccumulate.
		MTL::Buffer* visibility_buffer(u32 slot) const;

		// The word the vertex stage reads as the conditional-render predicate.
		// A live query's counter is its 64-bit visibility word; the low 32 bits are
		// the count.  Zero when the query has no counter, which makes the caller
		// fall back to the all-ones word and keep the region enabled.
		MTL::GPUAddress predicate_address(const rsx::reports::occlusion_query_info* query);

		// True when the query's counter has not been resolved to guest-visible
		// memory yet.  A draw in the same pass would read its zeroed word and cull
		// itself, so the caller binds the all-ones word instead.
		bool predicate_pending(const rsx::reports::occlusion_query_info* query) const;

		// The all-ones word bound when no conditional region is active, so every
		// vertex shader can declare the predicate slot unconditionally.
		MTL::GPUAddress predicate_default_address() const;

		// Apply the pending counting mode to `encoder`.  The backend calls it once
		// after it opens a pass and once before each draw, so a query that starts or
		// ends between draws lands on the encoder that carries the following draws.
		// It is a no-op when neither the mode nor the encoder changed.
		void apply(MTL4::RenderCommandEncoder* encoder);

		// True when the open commit is the one that will signal a counted query.
		// Such a query's result is not final until that commit is submitted, and
		// the shared hint machinery never repeats the request.
		bool open_query_pending() const;

		// The completion timeline has advanced.  Free the counters whose recorded
		// value it has reached; a counter from an abandoned commit keeps its gate
		// closed, because its command buffer can still write.
		void on_frame_complete();

	private:
		// One RSX query's counter.  `end_value` is the completion gate, captured
		// when the query stopped counting.
		struct query_counter
		{
			u32 index = 0;
			// The completion value the open commit will signal when the query
			// stopped counting.  The gate passes when the timeline reaches it, with
			// no feedback round trip.
			u64 end_value = 0;
			// The open commit's value when counting began.  A drop anywhere in
			// [begin_value, end_value] makes this query's result unknown.
			u64 begin_value = 0;
			// The last commit that could read this counter as a conditional
			// predicate.  Reuse must wait for the later of the two gates.
			u64 last_predicate_value = 0;
			bool owned = false;
			bool counted = false;
			bool gated = false;
		};

		// A counter whose gate had not passed when it was released.  It returns to
		// the pool once the timeline reaches the value that could still write it.
		struct deferred_release
		{
			u32 index = 0;
			u64 value = 0;
		};

		// The five shared hooks.
		void begin_occlusion_query(rsx::reports::occlusion_query_info* query) override;
		void end_occlusion_query(rsx::reports::occlusion_query_info* query) override;
		bool check_occlusion_query_status(rsx::reports::occlusion_query_info* query) override;
		void get_occlusion_query_result(rsx::reports::occlusion_query_info* query) override;
		void discard_occlusion_query(rsx::reports::occlusion_query_info* query) override;

		// The counter a query owns, or null when its handle is not a pool index.
		query_counter* counter(rsx::reports::occlusion_query_info* query);
		// True when the value of a stopped query is final.
		bool query_ready(const query_counter& entry) const;
		// Return a query's counter to the pool, or defer it until its gate passes.
		void release_counter(query_counter& entry);
		// Return one counter index to the free list.  The pool holds every counter,
		// so one release each fills the list exactly; a second release of the same
		// index would write past the array.
		void push_free(u32 index);

		command_recorder* m_recorder = nullptr;
		resource_manager* m_resources = nullptr;
		MTL::Buffer* m_visibility = nullptr;
		MTL::Buffer* m_predicate_default = nullptr;
		std::array<query_counter, counter_capacity> m_counters{};
		std::array<u32, counter_capacity> m_free{};
		u32 m_free_count = 0;
		std::array<deferred_release, counter_capacity> m_deferred{};
		u32 m_deferred_count = 0;

		// The recorded mode.  begin_occlusion_query turns counting on for a query,
		// end_occlusion_query turns it off; apply emits it.
		bool m_counting = false;
		rsx::reports::occlusion_query_info* m_counting_query = nullptr;
		// The exhaustion log fires once, because a full pool can repeat every query.
		bool m_exhaustion_logged = false;

		// The mode last emitted on the current encoder.  Visibility-result mode
		// is encoder state, and a new encoder always starts disabled, so a cache
		// keyed on the recorder's generation never carries a mode across passes
		// while still skipping the per-draw re-emit.
		u32 m_applied_generation = ~0u;
		MTL::VisibilityResultMode m_applied_mode = MTL::VisibilityResultModeDisabled;
		u32 m_applied_offset = 0;
	};
}

#endif // RSX_ENABLE_METAL4
