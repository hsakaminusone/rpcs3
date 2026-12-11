#pragma once

#include "MTLAvailability.h"

#ifdef RSX_ENABLE_METAL4

#include "Emu/RSX/Core/RSXRenderBackend.h"

#include "MTLDrawSubmission.h"
#include "MTLTimeline.h"
#include "Utilities/Thread.h"

#include <array>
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
// includes it before any metal-cpp include, and 's
// `using namespace gcm` would then make Objective-C's `Method` ambiguous.
namespace MTL
{
	class Texture;
	class Buffer;
}

namespace MTL4
{
	class CommandQueue;
	class RenderCommandEncoder;
}

namespace mtl
{
	class device;
	class command_recorder;
	class resource_manager;
	struct draw_parameters;
	struct present_request;
	struct present_source;

	// The Metal 4 render backend.  The
	// core owns the frame and draw lifecycle and hands this backend decoded state;
	// the per-cluster work lands in the MTL modules.
	//
	// This header stays free of metal-cpp so the UI can name the renderer:
	//  has `using namespace gcm`, which makes Objective-C's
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

		// The sync hooks.  A release this backend still has in flight
		// must complete before a semaphore acquire reads the guest word.
		void write_barrier(u32 memory_address, u32 memory_range) override;
		bool release_GCM_label(u32 type, u32 address, u32 data) override;
		bool sync_label(u32 address) override;

		// The FIFO desync capture.  The shared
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

		// The vertex-stage predicate address of the active conditional region,
		// or zero outside one.  The draw binds either it or zcull's all-ones word.
		void on_begin_conditional_rendering(const std::vector<rsx::reports::occlusion_query_info*>& sources) override;
		void on_end_conditional_rendering() override;
		void clear() override;
		void emit_geometry(u32 sub_index) override;

		// Resolve every guest range the clause's encode will read, before the
		// first encoder opens.  The pre-pass walks the clause's pipeline
		// dependencies with no copies, so the reads that happen inside the open
		// pass cannot fault.  A hardware-instanced draw encodes only its first
		// subdraw, so it resolves only that one.
		void prepare_draw_phase(bool first_subdraw_only = false);

		// Run the index/vertex visitor over the current draw command
		// and stage the index array into the ring.  The pre-pass is the normal
		// caller and caches the result for the encode; the encode calls it only
		// when the cache was discarded by an index-ring growth.  Both callers
		// must see the same layout and the same flat-shading predicate.
		vertex_input_state build_draw_command(bool& ring_dropped, std::vector<index_conversion>* conversions = nullptr);

		// Encode the pre-pass that fills the index ring from the guest
		// window.  False when nothing could be encoded, so the caller discards the
		// cached staging and converts on the CPU in the encode.
		bool encode_index_conversions(const std::vector<index_conversion>& conversions);
		bool resolve_sampler_state(rsx::flags32_t& invalidated_programs) override;

		bool present_frame(const rsx::display_flip_info_t& info) override;
		void post_present() override;

		bool on_access_violation(rsx::context* ctx, u32 address, bool is_writing) override;
		void on_invalidate_memory_range(rsx::context* ctx, const utils::address_range32& range, rsx::invalidation_cause cause) override;
		void on_unmap_memory_range(const utils::address_range32& range) override;

		void notify_tile_unbound(u32 tile) override;
		bool scaled_image_from_memory(const rsx::blit_src_info& src, const rsx::blit_dst_info& dst, bool interpolate) override;
		void on_semaphore_acquire_wait() override;
		void on_sync_hint(rsx::FIFO::interrupt_hint hint, rsx::reports::sync_hint_payload_t payload) override;
		bool on_local_task(rsx::FIFO::state state) override;

		rsx::reports::occlusion_query_provider* occlusion_queries() override;
		void patch_transform_constants(rsx::context* ctx, u32 index, u32 count) override;

	private:
		// The resource layer, the command recorder, the surface store, the pass the
		// attachments belong to, the built-in fill, the presenter and the draw path.
		struct frame_resources;
		struct present_resources;

		// The deferred flush queue.  It is not part of the frame resources, because
		// a request outlives the frame that is open when it arrives, and it is
		// touched by the draw path (posts) and the sync path (drains), so its
		// definition is kept apart from the frame resources.
		struct flush_queue;

		// Stage: the vertex upload.  It turns the subdraw's guest window into
		// the persistent/volatile ring reservations and the interleaved layout the
		// bind consumes.  The output is a plain struct so the encode can keep its
		// own local names and the stage can be tested or replaced on its own.
		struct vertex_upload
		{
			bool ok = false;
			u32 vertex_count = 0;
			u32 vertex_base = 0;
			u32 persistent_bytes = 0;
			u32 volatile_bytes = 0;
			u32 persistent_base = 0;
			u32 volatile_base = 0;
			void* persistent_data = nullptr;
			void* volatile_data = nullptr;
			std::array<s32, 32> layout_data{};
			u64 persistent_stream_id = 0;
			u64 volatile_stream_id = 0;
			u32 transform_constants_index = 0;
			u64 transform_constants_ring = 0;
		};

		// Stage one subdraw's vertices into the frame's rings.  The guest reads
		// were already resolved by prepare_draw_phase, so this only reserves ring
		// space and writes the converted stream.  `dependencies` is the subdraw's
		// pipeline-dependency mask; it decides whether the transform-constant
		// block is re-uploaded.
		vertex_upload stage_vertex_upload(const vertex_input_state& input, rsx::flags32_t dependencies);

		// Stage: the fragment literal block.  Fills the program's constant
		// offsets into the frame ring once per change and points the draw at the
		// block.  Reports the count the draw's own traces read back, and returns
		// false when the ring cannot hold the block so the subdraw is dropped.
		bool stage_fragment_constants(draw_parameters* params, [[maybe_unused]] bool trace, usz& fragment_constant_count);

		// Stage: the encode.  Everything the draw needs is already in the
		// encoder and the argument tables, so this stage only resolves the host
		// topology and emits the draw(s).  It is the tail of the old
		// emit_geometry, with its inputs named instead of captured.
		struct subdraw_encode
		{
			const vertex_input_state* input = nullptr;
			MTL4::RenderCommandEncoder* encoder = nullptr;
			bool flat = false;
			u64 index_address = 0;
			u32 vertex_base = 0;
			u32 vertex_count = 0;
			u32 persistent_bytes = 0;
			u32 volatile_bytes = 0;
			u32 sub_index = 0;
		};

		void encode_subdraw(const subdraw_encode& encode);

		// Open the frame's command buffer on the next ring slot.  Called once per
		// frame, before the first pass, because the ring's slot is only reusable
		// after its previous frame has completed.
		void open_frame();

		// Rebuild the queue a GPU fault made unusable, without touching the
		// device, and drop the frame's recorded work with the queue that held it.
		// Only the device's own loss signals end the renderer.
		void recover_gpu_queue();
		void recover_present_queue();

		// More than three queue recoveries inside ten seconds declares the
		// device lost instead of rebuilding queues forever.  True when the
		// budget just exhausted (loss already declared by the helper).
		bool queue_recovery_exhausted();
		recovery_budget m_queue_recovery_budget;

		// Resolve the image that carries the frame's RSX output.  The surface store
		// answers first, then the texture cache, then a CPU upload
		// `width`/`height` come back as the image's extent.
		void get_present_source(u32 address, u32& width, u32& height, u32 pitch, u32 format, u8 eye,
			MTL::Texture*& image);

		// Copy the resolved source into textures that belong to the
		// request.  The composition then reads pixels no later frame can rewrite,
		// so the flip never waits for it.  Takes the hand-over hold before
		// deferring any snapshot release; the caller settles it through the
		// request's release fence.
		present_source snapshot_present_source(resource_manager& resources, command_recorder& recorder,
			const present_source& source, u64& ticket);

		// The presentation half of a flip.  `present_compose` acquires the
		// drawable, runs the upscale and the compose into it, and submits; it always
		// encodes on the present recorder, so it always runs on the present queue
		// `submit_present_request` queues the request for the present
		// thread; the RSX thread never encodes a drawable.
		bool present_compose(const present_request& request);
		bool submit_present_request(present_request&& request);

		// The composition always runs on the present thread, on the present
		// queue.  The queue holds two requests, one composing and one waiting; a
		// full queue is the back pressure, so the RSX thread never waits on the
		// display.  The request carries a source snapshot and the AV state the
		// compose reads, so the RSX thread owns nothing the present side touches.
		// The present half itself is defined with the flip.
		void present_worker();
		void present_drain();

		// The presenter is display state: the layer's vsync settings are re-applied
		// on the RSX thread while the present thread composes, so both reach it
		// through this pair, which serializes them.
		bool present_acquire(command_recorder& recorder, u32 width, u32 height, MTL::Texture*& target);
		void present_submit(command_recorder& recorder);
		std::mutex m_presenter_mutex;

		// The worker is a named thread so its CPU time and state show up in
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
		bool m_present_quit = false;
		std::deque<std::unique_ptr<present_request>> m_present_queue;

		// The emulation bits of the last draw's fragment key.  A draw-state
		// group change does not touch the program cache hint, so a change of these
		// bits has to invalidate the hinted fragment program explicitly.
		u32 m_last_emulation_bits = 0;

		// The present queue's last committed timeline value.  The RSX queue
		// waits on it before a frame reuses present-read resources.
		std::atomic<u64> m_present_gpu_value{0};
		// Flips dropped because the present side was behind past the bound.
		// A flip that never blocks the RSX thread is worth a stale display frame.
		std::atomic<u64> m_present_dropped{0};

		// The overlay uids the present worker retired for its own output
		// tier.  The overlay manager is RSX core state, so its dispose runs on the
		// RSX thread; the worker hands the uids back here and the next flip drains
		// them.
		std::mutex m_overlay_dispose_mutex;
		std::vector<u32> m_overlay_dispose;

		// Write the bound surfaces into the context's layout identity and tell the
		// caches which ranges the surface store now owns.
		void reconcile_render_targets();

		// Mark every texture unit dirty so the next draw re-resolves it.
		void invalidate_samplers();

		// Dirty only the units whose resolved view was retired since the last
		// draw.  The ids are stable and never reused, so a unit whose view
		// is gone is never confused with a new view at the same address.
		void apply_retired_texture_views();
		std::array<u64, rsx::limits::fragment_textures_count> m_fs_sampler_view_ids{};
		std::array<u64, rsx::limits::vertex_textures_count> m_vs_sampler_view_ids{};

		// A guest-thread fault sets this immediately, and the next begin_draw
		// applies it, so a resolved sampler never outlives its section while the
		// flush queue is still pending.
		std::atomic<bool> m_samplers_dirty{false};

		// Record the open pass's hazard set and emit the barriers it needs.  The
		// attachment set is the pass's write and the resolved units its read, so a
		// resource the frame already touched becomes a queue barrier.
		// `sample_textures` is false for a pass that samples nothing, such as a clear.
		void record_pass_hazards(bool sample_textures);

		std::unique_ptr<device> m_device;
		std::unique_ptr<frame_resources> m_frame_resources;
		// A guest thread faults on the RSX thread's pages and needs the
		// texture cache, but it must never read the unique_ptr while the RSX thread
		// tears it down.  The published pointer is the guest side's only handle.
		std::atomic<frame_resources*> m_frame_published{nullptr};

		// The per-subdraw staging the pre-pass performed before this draw
		// opened its pass.  Indexed exactly like `prepared_inputs` and valid under
		// the same generation, so the encode replays the ring offsets instead of
		// filling them with the render encoder open.
		std::vector<vertex_upload> m_prepared_staging;

		// The fragment literal block of the clause, staged in the pre-pass.
		// It is one block for every subdraw, so it is staged once.
		struct prepared_fragment_constants
		{
			u32 offset = 0;
			usz count = 0;
			bool valid = false;
		};
		prepared_fragment_constants m_prepared_fragment;

		// The counter the vertex stage reads while a conditional region is
		// active.  Zero selects zcull's all-ones word.
		u64 m_conditional_render_predicate = 0;

		// The present side's own ring.  Its recorder, heap and output tier are
		// separate from the draw path's, so the composition of a drawable never
		// shares an open ring slot with the RSX thread.
		std::unique_ptr<present_resources> m_present_resources;
		std::unique_ptr<flush_queue> m_flush_queue;

		// The DMA offloader can fault on a page it is about to write.  It
		// cannot encode a flush itself and the RSX thread may be waiting on it, so
		// the fault is stored here and the RSX thread services it at the next local
		// task.  `m_offloader_deadlock` is the handshake: set by the offloader, the
		// RSX thread clears it once the range is invalidated.
		rsx::context* m_offloader_fault_ctx = nullptr;
		utils::address_range32 m_offloader_fault_range{};
		rsx::invalidation_cause m_offloader_fault_cause = rsx::invalidation_cause::read;
		std::atomic<bool> m_offloader_deadlock{false};

		// The scratch images of the CPU upload path, one per stereo eye.
		std::array<MTL::Texture*, 2> m_flip_scratch{};

		// The display-format correction target, one per stereo eye.  A title can
		// render the display buffer in a format other than the AV-configured one,
		// and the correction reinterprets the same bytes under the declared pixel
		// format.
		std::array<MTL::Texture*, 2> m_flip_convert{};

		// The display-format conversion's staging buffer, one per stereo
		// eye.  It is allocated once and only grows; the flip used to allocate and
		// release a fresh shared buffer every frame.
		std::array<MTL::Buffer*, 2> m_flip_staging{};
		std::array<u64, 2> m_flip_staging_capacity{};

		// A bitcast of the same bytes under the display's pixel format is a
		// texture view, not a buffer round trip.  The cache is keyed by the source
		// image and format and validated through the view's parent, so a reused
		// address cannot alias a stale view.  Small and per-eye, because a title
		// alternates between a handful of present sources.
		struct present_view
		{
			MTL::Texture* source = nullptr;
			u32 format = 0;
			MTL::Texture* view = nullptr;
		};
		std::array<std::vector<present_view>, 2> m_flip_views;

		// The presentation average of a multisampled surface, one per stereo eye.
		// The surface's resolve image is the guest sample mosaic; the display shows
		// the hardware-average look, so the present folds the mosaic into this
		// pixel-sized image.
		std::array<MTL::Texture*, 2> m_present_resolve{};

		// The frame's command buffer is open.  A frame opens lazily on its first
		// pass and closes at the flip, which submits it.
		bool m_frame_open = false;

		// A ring allocation that fails drops the draw.  The count is cumulative and
		// the log is once per frame, because a full ring drops every draw that
		// follows it.
		u64 m_draws_skipped = 0;
		u64 m_ring_drops = 0;
		bool m_ring_drop_reported = false;

		// The presented-frame serial the GPU capture compares against, and the
		// once-per-second diagnostics clock.
		u64 m_present_frame_count = 0;

		// The number of consecutive memory-pressure readings at the device's
		// over-allocation level.  The section sweep runs on the second one, so a
		// scene that sits just above the budget does not re-upload everything every
		// check, and any reading below it resets the count.
		u32 m_fatal_memory_readings = 0;
		std::chrono::steady_clock::time_point m_stats_log_deadline{};
		std::chrono::steady_clock::time_point m_stats_log_last{};
		// The interpreter's refusal breakdown has its own once-per-second
		// clock, so a continuing refusal does not print every frame.
		std::chrono::steady_clock::time_point m_refusal_log_deadline{};

		// The composition tickets of the full-size snapshots the ring could not
		// provide.  Each is read-only for its composition, so it is free once
		// that ticket completes; the list is pruned when one is needed.  Past
		// the cap the flip is dropped instead of allocating yet another one.
		std::vector<u64> m_transient_snapshot_tickets;
		static constexpr usz max_transient_snapshots = 4;
		void note_draw_dropped(const char* ring);

		// A lost device is replaced, not shut down: the old renderer is leaked, so
		// nothing will ever unprotect the guest pages it locked, service the flush
		// requests that wait on it, or stop the display-link thread.  This returns
		// the CPU-visible state to the new renderer before the leak.
		void release_cpu_state_on_loss();

		// Publish a rebuilt present queue for the present thread to adopt.
		void hand_over_present_queue(MTL4::CommandQueue* queue);
	};
}

#endif // RSX_ENABLE_METAL4
