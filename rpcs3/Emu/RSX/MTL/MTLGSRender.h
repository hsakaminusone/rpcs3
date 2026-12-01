#pragma once

#include "MTLAvailability.h"

#ifdef RSX_ENABLE_METAL4

#include "Emu/RSX/Core/RSXRenderBackend.h"

#include "MTLDrawSubmission.h"
#include "Utilities/Thread.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

// The present source and the CPU-upload scratch images are the only metal-cpp
// types this header names, and it must not reach metal-cpp itself: the UI
// includes it before any metal-cpp include, and gcm_enums.h:1183's
// `using namespace gcm` would then make Objective-C's `Method` ambiguous.
namespace MTL
{
	class Texture;
}

namespace mtl
{
	class device;
	class command_recorder;
	struct present_request;

	// The Metal 4 render backend (docs/research/metal4/08 §2.1; 10 §4.7).  The
	// core owns the frame and draw lifecycle and hands this backend decoded state;
	// the per-cluster work lands in the MTL modules.
	//
	// This header stays free of metal-cpp so the UI can name the renderer:
	// gcm_enums.h:1183 has `using namespace gcm`, which makes Objective-C's
	// `Method` ambiguous in a TU that reaches metal-cpp afterwards.  The backend
	// objects sit behind one opaque type for the same reason.
	class MTLGSRender final : public rsx::render_backend
	{
	public:
		MTLGSRender(rsx::context* ctx, rsx::display_output* display) noexcept;
		~MTLGSRender() override;

		bool is_current_program_interpreted() const override;

		// Device name, in the same shape as Vulkan's "Vulkan | <gpu>".
		std::string logical_id() const override;
		std::string configured_logical_id() const override;

		// The sync hooks (HLD-04 §4).  A release this backend still has in flight
		// must complete before a semaphore acquire reads the guest word.
		void write_barrier(u32 memory_address, u32 memory_range) override;
		bool release_GCM_label(u32 type, u32 address, u32 data) override;
		bool sync_label(u32 address) override;

		// The FIFO desync capture (RR7-FREEZE-FORENSICS.md §8.1).  The shared
		// FIFO gathers the data and calls this; the backend prints it.
		// TODO(excise): level 2; the hook and the print go with the probe work.
		void on_fifo_desync(const rsx::fifo_desync_info& info) override;

	protected:
		bool on_init() override;
		void on_shutdown() override;
		rsx::device_status check_device_status() const override;

		std::unique_ptr<rsx::context_resources> create_context_resources(rsx::context* ctx) override;
		void on_release_context_resources(rsx::context* ctx) override;
		void on_bind_context(rsx::context* ctx) override;
		void on_unbind_context(rsx::context* ctx) override;

		bool on_framebuffer_bound(const rsx::framebuffer_layout& layout) override;
		bool is_framebuffer_bound() const override;

		void begin_draw() override;
		bool end_draw() override;
		void clear() override;
		void emit_geometry(u32 sub_index) override;

		// R3 step 2: the clause's index arrays and vertex streams, resolved before
		// the first encoder opens.  The encode half only consumes the result.
		// Stage the clause before its pass opens.  A hardware-instanced draw encodes
		// only its first subdraw, so it prepares only that one (R3-14).
		void prepare_draw_phase(bool first_subdraw_only = false);
		bool resolve_sampler_state(rsx::flags32_t& invalidated_programs) override;

		bool present_frame(const rsx::display_flip_info_t& info) override;
		void post_present() override;

		bool on_access_violation(rsx::context* ctx, u32 address, bool is_writing) override;
		void on_invalidate_memory_range(rsx::context* ctx, const utils::address_range32& range, rsx::invalidation_cause cause) override;
		void on_unmap_memory_range(const utils::address_range32& range) override;

		void notify_tile_unbound(u32 tile) override;
		bool scaled_image_from_memory(const rsx::blit_src_info& src, const rsx::blit_dst_info& dst, bool interpolate) override;
		void on_semaphore_acquire_wait() override;
		bool on_local_task(rsx::FIFO::state state) override;

		rsx::reports::occlusion_query_provider* occlusion_queries() override;
		void patch_transform_constants(rsx::context* ctx, u32 index, u32 count) override;

	private:
		// The resource layer, the command recorder, the surface store, the pass the
		// attachments belong to, the built-in fill, the presenter and the draw path.
		// Defined in MTLFrameResources.h.
		struct frame_resources;
		struct present_resources;

		// The deferred flush queue.  It is not part of the frame resources, because
		// a request outlives the frame that is open when it arrives, and it is
		// touched by the draw path (posts) and the sync path (drains), so its
		// definition lives in MTLFlushQueue.h.
		struct flush_queue;

		// Open the frame's command buffer on the next ring slot.  Called once per
		// frame, before the first pass, because the ring's slot is only reusable
		// after its previous frame has completed (HLD-04 §3.2).
		void open_frame();

		// Resolve the image that carries the frame's RSX output.  The surface store
		// answers first, then the texture cache, then a CPU upload
		// (GLPresent.cpp:57-139).  `width`/`height` come back as the image's extent.
		void get_present_source(u32 address, u32& width, u32& height, u32 pitch, u32 format, u8 eye,
			MTL::Texture*& image);

		// The presentation half of a flip (R6).  `present_compose` acquires the
		// drawable, runs the upscale and the compose into it, and submits; it always
		// encodes on the present recorder, so it always runs on the present queue
		// (M-10).  `submit_present_request` is what the RSX thread calls; with
		// `metal_present_thread` off it calls `present_compose` inline, so the RSX
		// thread waits for its own composition but the drawable wait never sits in
		// front of an RSX commit.
		bool present_compose(const present_request& request);
		bool submit_present_request(present_request&& request);

		// R6: the present thread.  It is off by default (N39): every flip still waits
		// for its own composition, because the composition reads the overlay
		// manager and the texture cache of the RSX thread, so the extra thread hop
		// has no overlap to win until those reads are double-buffered.  The queue
		// holds two requests, one composing and one waiting, and the flip waits for
		// its own to complete.  With the setting off the request is composed inline.
		// The present half itself is defined in MTLPresentFrame.cpp.
		void present_worker();
		void present_drain();

		// The presenter is display state: the layer's vsync settings are re-applied
		// on the RSX thread while the present thread composes, so both reach it
		// through this pair, which serializes them.
		bool present_acquire(command_recorder& recorder, u32 width, u32 height, MTL::Texture*& target);
		void present_submit(command_recorder& recorder);
		std::mutex m_presenter_mutex;

		// N45: the worker is a named thread so its CPU time and state show up in
		// the debugger and the thread manager, like the other backends' workers.
		struct present_thread_context
		{
			static constexpr auto thread_name = "Metal Present";

			MTLGSRender* renderer = nullptr;

			void operator()()
			{
				renderer->present_worker();
			}
		};

		std::unique_ptr<named_thread<present_thread_context>> m_present_thread;
		std::mutex m_present_mutex;
		std::condition_variable m_present_ready;
		std::condition_variable m_present_space;
		std::condition_variable m_present_idle;
		bool m_present_quit = false;
		std::deque<std::unique_ptr<present_request>> m_present_queue;

		// Handed over, and finished by the present side.  The flip retires the
		// frame's temporaries only once the present of that frame completed, which
		// is the one place the RSX thread waits on the present thread.
		// One entry per subdraw of the clause end_draw is encoding, filled by
		// prepare_draw_phase() and read back by emit_geometry().
		std::vector<prepared_subdraw> m_prepared_subdraws;

		// The N4 emulation bits of the last draw's fragment key.  A draw-state
		// group change does not touch the program cache hint, so a change of these
		// bits has to invalidate the hinted fragment program explicitly (R3-8).
		u32 m_last_emulation_bits = 0;

		u64 m_present_queued = 0;
		std::atomic<u64> m_present_completed{0};

		// F-6: the present queue's last committed timeline value.  The RSX queue
		// waits on it before a frame reuses present-read resources.
		std::atomic<u64> m_present_gpu_value{0};
		// F4: flips dropped because the present side was behind past the bound.
		// A flip that never blocks the RSX thread is worth a stale display frame.
		std::atomic<u64> m_present_dropped{0};


		// Write the bound surfaces into the context's layout identity and tell the
		// caches which ranges the surface store now owns.
		void reconcile_render_targets();

		// Mark every texture unit dirty so the next draw re-resolves it.
		void invalidate_samplers();

		// The texture-view generation the last draw observed (F-2).
		u64 m_sampler_view_generation = 0;

		// L-28: a guest-thread fault sets this immediately, and the next begin_draw
		// applies it, so a resolved sampler never outlives its section while the
		// flush queue is still pending.
		std::atomic<bool> m_samplers_dirty{false};

		// Record the open pass's hazard set and emit the barriers it needs.  The
		// attachment set is the pass's write and the resolved units its read, so a
		// resource the frame already touched becomes a queue barrier (HLD-03 §2.4).
		// `sample_textures` is false for a pass that samples nothing, such as a clear.
		void record_pass_hazards(bool sample_textures);

		std::unique_ptr<device> m_device;
		std::unique_ptr<frame_resources> m_frame_resources;

		// R6: the present side's own ring.  Its recorder, heap and output tier are
		// separate from the draw path's, so the composition of a drawable never
		// shares an open ring slot with the RSX thread.
		std::unique_ptr<present_resources> m_present_resources;
		std::unique_ptr<flush_queue> m_flush_queue;

		// The scratch images of the CPU upload path, one per stereo eye.
		std::array<MTL::Texture*, 2> m_flip_scratch{};

		// The display-format correction target, one per stereo eye.  A title can
		// render the display buffer in a format other than the AV-configured one,
		// and the correction reinterprets the same bytes under the declared pixel
		// format (MTLGSRender.cpp, get_present_source).
		std::array<MTL::Texture*, 2> m_flip_convert{};

		// The presentation average of a multisampled surface, one per stereo eye.
		// The surface's resolve image is the guest sample mosaic; the display shows
		// the hardware-average look, so the present folds the mosaic into this
		// pixel-sized image (T3).
		std::array<MTL::Texture*, 2> m_present_resolve{};

		// The frame's command buffer is open.  A frame opens lazily on its first
		// pass and closes at the flip, which submits it.
		bool m_frame_open = false;

		// A back-end semaphore release wants its label committed soon, but not at
		// the cost of splitting an open pass.  The recorder commits at the next
		// pass boundary, and this deadline covers a parked FIFO that never reaches
		// one (A2).
		std::chrono::steady_clock::time_point m_label_commit_deadline{};

		// A ring allocation that fails drops the draw.  The count is cumulative and
		// the log is once per frame, because a full ring drops every draw that
		// follows it (C9).
		u64 m_draws_skipped = 0;
		u64 m_ring_drops = 0;
		bool m_ring_drop_reported = false;

		// R7: the presented-frame serial the GPU capture compares against, and the
		// once-per-second diagnostics clock.
		u64 m_present_frame_count = 0;

		// L-13: the number of consecutive memory-pressure readings at the device's
		// over-allocation level.  The section sweep runs on the second one, so a
		// scene that sits just above the budget does not re-upload everything every
		// check, and any reading below it resets the count.
		u32 m_fatal_memory_readings = 0;
		std::chrono::steady_clock::time_point m_stats_log_deadline{};
		// R3-26: the interpreter's refusal breakdown has its own once-per-second
		// clock, so a continuing refusal does not print every frame.
		std::chrono::steady_clock::time_point m_refusal_log_deadline{};
		void note_draw_dropped(const char* ring);
	};
}

#endif // RSX_ENABLE_METAL4
