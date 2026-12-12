#pragma once

#include "MTLDevice.h"
#include "MTLResourceManager.h"
#include "MTLFormats.h"

#ifdef RSX_ENABLE_METAL4

#include "MTLArgumentBinds.h"
#include "Emu/RSX/Utils/rsx_utils.h"
#include "MTLPassGraph.h"
#include "MTLTimeline.h"

#include <array>
#include <atomic>
#include <chrono>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace mtl
{
	class command_recorder;
	class blitter;
	struct index_conversion;

	// An access set must name the resource a view aliases.  A stencil or
	// format view is a separate MTL::Texture object, so its raw pointer never
	// matches the image the other command touched; parentTexture() names the
	// owning image for both. RootResource() is the storage owner (a heap
	// for a heap-allocated texture), which would merge every image in one heap.
	inline const void* root_texture_resource(const MTL::Texture* texture)
	{
		if (!texture)
		{
			return nullptr;
		}

		if (MTL::Texture* parent = texture->parentTexture())
		{
			return parent;
		}

		return texture;
	}

	// The commit feedback blocks outlive the recorder: Metal keeps a block until
	// the queue delivers its feedback, which can be after shutdown.  The block
	// therefore captures this owner by value and reaches the recorder only
	// through the pointer it guards.
	struct feedback_owner
	{
		std::mutex lock;
		command_recorder* recorder = nullptr;
		std::atomic<u32> in_flight{0};
	};

	// One frame slot: one allocator, a bounded pool of command buffers, and one
	// argument table per stage.  A mid-frame commit (read-back,
	// label release) ends the open buffer and continues in the next one, so the
	// allocator is reset only when the slot is recycled, never while its buffers
	// may still run.
	struct frame_slot
	{
		MTL4::CommandAllocator* allocator = nullptr;
		// The pool is bounded by `max_slot_command_buffers`.  A title that
		// commits more than that in one frame awaits its own completion and resets
		// the allocator, rather than growing an unbounded pool.  The cap is 64
		// because the pool's wait drains the newest buffer and thus
		// the whole slot; with speculative read-backs no longer committing and
		// hints coalescing, a frame that still reaches 64 is pathological.
		std::vector<MTL4::CommandBuffer*> buffers;
		// The object the next buffer uses.  Every entry below it has been
		// allocated at least once; a reset reuses them from zero.
		u32 buffer_index = 0;
		MTL4::ArgumentTable* vertex_table = nullptr;
		MTL4::ArgumentTable* fragment_table = nullptr;
		// The interpreter draws from its own tables so its compact texture and
		// sampler bindings never collide with a regular draw's bindings in the
		// shared tables.
		MTL4::ArgumentTable* interpreter_vertex_table = nullptr;
		MTL4::ArgumentTable* interpreter_fragment_table = nullptr;
		// The blit pass binds a source texture, its sampler and its values through a
		// table of its own.  argument_binder only tracks its own writes, so a table
		// shared with a draw would let a stale bind of the blit's sampler survive
		// into the next draw's slot.
		MTL4::ArgumentTable* blit_table = nullptr;
		// The completion-event value this slot's last commit reaches when the GPU
		// has finished it.  Zero means the slot is idle.  The queue signals in
		// commit order, so one monotone value covers every slot.  Only the
		// RSX thread writes or reads it; the event's own value is the cross-thread
		// signal the wait polls.
		u64 completion_value = 0;
		// The bytes of the slot's label-staging region that its command buffers
		// already reference.  The region is reset only when no command buffer of the
		// slot can still run, because the GPU reads the staged words at execution
		// time, not at encode time.
		u32 label_staging_offset = 0;
		// The bytes of the slot's resolve-parameter region that its command buffers
		// already reference.  Reset with the slot, like the label region.
		u32 resolve_params_offset = 0;
		// The slot's upload ring.  CPU-written staging for texture uploads,
		// clears and conversions is carved from one shared buffer with a bump
		// allocator.  The offset only moves forward until the slot is recycled
		// after its last commit, so a block the GPU still reads is never
		// overwritten.  A frame that outgrows the buffer gets a larger one, and the
		// old one is released on the timeline.
		MTL::Buffer* upload_buffer = nullptr;
		u64 upload_capacity = 0;
		u64 upload_offset = 0;
		// The largest bump the slot needed since the last shrink check,
		// and how many completed frames that check has waited.  A spawn-time
		// streaming spike must not leave a three-slot oversized ring for the
		// session.
		u64 upload_high_water = 0;
		u32 upload_idle_frames = 0;
		// Bytes this slot uploaded in the current frame.  A mid-frame ring
		// growth used to reset the offset, so the high-water mark only saw the
		// bytes written after the swap and the shrink then cut a ring the next
		// heavy frame immediately regrew.
		u64 frame_upload_bytes = 0;
		// A single upload larger than the ring cap lives here until the slot is
		// recycled; it is not allowed to grow the ring without bound.
		std::vector<MTL::Buffer*> transient_uploads;
		// The ring is capped.  An upload that does not fit the remaining ring
		// space is bumped out of a spill chunk instead of doubling the ring past
		// the cap, so one heavy frame cannot leave a 390 MB ring behind it.
		MTL::Buffer* spill_buffer = nullptr;
		u64 spill_capacity = 0;
		u64 spill_offset = 0;
		// Chunk capacities allocated this slot turn, current chunk included.
		// Capped per slot so one heavy frame cannot allocate spill without
		// bound; reset when the slot recycles and releases the chunks.
		u64 spill_total = 0;
		// Refused uploads this slot turn.  Only the first refusal logs; the
		// rest are this count, reported when the slot recycles.
		u32 spill_refusals = 0;
		// An MTL4 encoder does not retain the pipeline state it is set to.
		// The program cache and the interpreter cache may evict or replace a
		// pipeline while the frame's command buffers are still recorded, so the
		// slot holds its own reference to every pipeline a draw binds until the
		// slot's last commit has completed.  `last_retained` deduplicates the
		// common case of consecutive draws sharing one pipeline.
		std::vector<NS::Object*> retained_pipelines;
		NS::Object* last_retained = nullptr;
		// True when the slot's command buffer has been begun since its last end.
		bool buffer_open = false;
		// The number of label addresses in `labels` that belong to a command
		// buffer already committed.  The rest are still staged or encoded in the
		// open buffer, so an acquire on one must commit it first.
		u32 committed_label_count = 0;
		// The addresses whose label writes are in this slot's command buffer (or
		// its last commit, until that commit reports back).  A guest acquire on one
		// of them must wait for this slot before it reads the old guest word.
		std::vector<u32> labels;
		// TODO(excise): level 4; the CPU commit time used by the feedback timings.
		// It is written on the RSX thread and read on the driver's feedback
		// callback thread, so it is atomic like the generation beside it.
		std::atomic<f64> diagnostic_commit_time{0.0};

		// EXCISE-BEGIN fault-witness-summary
		// TODO(excise): level 2; the workload summary of the command buffer that
		// is currently open.  The per-draw ring can wrap before a hang is
		// reported, so the summary is what still names the heaviest draw of the
		// hung commit.  It is reset by every commit.
		u32 buffer_draws = 0;
		u32 buffer_interpreter_draws = 0;
		u32 buffer_heaviest_draw = 0;
		u32 buffer_heaviest_vertices = 0;
		u32 buffer_heaviest_instances = 0;
		u32 buffer_heaviest_span = 0;
		u32 buffer_heaviest_vp = 0;
		u32 buffer_heaviest_fp = 0;
		// EXCISE-END fault-witness-summary
	};

	// The command recorder.  It is the single chokepoint
	// for the frame's encoder stream: one open encoder at a time, one way to open a
	// pass, one way to submit.  Encoding stays on the RSX thread.
	class command_recorder
	{
	public:
		~command_recorder();

		// Prepare the ring.  False when a persistent object could not be created;
		// the caller reports the failure and the core stops the RSX thread cleanly
		// 
		// `queue` defaults to the device's RSX queue.  The present side passes its
		// own queue, so the drawable wait it issues never stalls RSX commits.
		bool init(device& dev, resource_manager& resources, MTL4::CommandQueue* queue = nullptr);
		// False when the frame ring did not drain.  The caller then leaks the
		// backend rather than freeing objects the GPU may still read.
		// The wait is bounded and the budget is the caller's.  The renderer
		// gives the whole teardown one deadline instead of every ring spending a
		// full timeout of its own, so a closed window never waits tens of seconds.
		bool shutdown(u32 timeout_seconds = 10);

		// True once a commit timed out or a feedback reported an error.  The core
		// stops issuing draws and the UI can report the loss.
		//
		// The device's shared flag is checked too.  The present thread has
		// its own recorder, so a loss it saw would otherwise leave the RSX
		// recorder submitting to a dead queue.
		bool device_lost() const
		{
			// One flag.  The lifecycle owns the state; `m_lost` is the hot
			// boolean view that is only ever published alongside a lifecycle
			// transition (device::note_lost or mark_device_lost below).
			return m_lost && m_lost->load(std::memory_order_acquire);
		}

		// Latch device loss from the renderer (the queue-recovery budget in
		// MTLGSRender, which owns the recovery policy but not the loss latch).
		void declare_device_lost(const char* why)
		{
			mark_device_lost(why, 0, loss_source::gpu_feedback);
		}

		// A GPU fault the queue can survive.  A hang kills one commit and the
		// queue accepts work again, so the renderer keeps it and drops the
		// frame; a repeated hang arrives classified as ignored, because the
		// queue now fails every later commit in microseconds and has to be
		// recreated.  Neither is a lost device.  The fault is raised from the
		// feedback thread and consumed on the RSX thread, which owns the queue
		// and the surface cache.
		enum class queue_fault : u8 { none, hang, ignored, unsynchronised };

		queue_fault take_queue_fault()
		{
			return m_queue_fault.exchange(queue_fault::none, std::memory_order_acq_rel);
		}

		// What one commit owes the guest: the surfaces it writes and the label
		// words it publishes.  Kept until the commit is known to have run, so a
		// dropped commit can be undone (surfaces) or completed (labels).
		struct commit_record
		{
			u64 completion = 0;
			std::vector<utils::address_range32> writes;
			std::vector<std::pair<u32, u32>> labels; // address, word in guest byte order
			// Set once this commit's feedback record has been processed.  The
			// completion event alone only proves the GPU ran the commit; a fault
			// still has to deliver its record before its drop is known, and a
			// later commit's signal can pass this value first.  A record is not
			// pruned and a result is not trusted until this is set.
			bool confirmed = false;
		};

		// The commits whose work did not happen (or ran without its edge),
		// although the completion event passed them.  Every consumer that
		// reads a result through the timeline asks this first.
		bool dropped(u64 value) const;
		bool any_dropped_in(u64 first, u64 last) const;

		// Drain feedback until the timeline observation at `value` is trustworthy.
		// A commit signal can outrun its own feedback record, so a caller that
		// reads a result after waiting must also wait for that record.  False when
		// the device is lost, the emulator stops, or the record does not arrive
		// within the bound.
		bool await_confirmation(u64 value, const char* what);

		// Note that the open commit writes the guest surface range.  Called on
		// the recording thread when a pass opens on a surface or a blit/copy
		// writes one.
		void note_surface_write(const utils::address_range32& range);

		// The surfaces to erase after a drop: the writes of every tracked commit
		// from the earliest unconsumed drop on.  nullopt when a dropped commit's
		// record was already pruned, or when nothing names the drop, which the
		// caller answers by erasing everything.
		std::optional<std::vector<utils::address_range32>> take_hang_invalidations();

		// The pure core of the above, for the unit tests.
		static std::optional<std::vector<utils::address_range32>> ranges_to_invalidate(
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

		// The label words of a dropped commit that the CPU must write, in
		// staging order: every word of `completion`'s record whose address is
		// not also written by a later record or by the batch still being
		// staged, where the newer value wins because the GPU may have run it.
		// Pure, so the replay order and the superseded rule are testable
		// without a device.
		static std::vector<std::pair<u32, u32>> labels_to_replay(
			const std::deque<commit_record>& records, u64 completion, std::span<const u32> pending)
		{
			std::vector<std::pair<u32, u32>> out;

			const auto found = std::find_if(records.begin(), records.end(),
				[&](const commit_record& record) { return record.completion == completion; });

			if (found == records.end())
			{
				return out;
			}

			for (const auto& [address, word] : found->labels)
			{
				const bool superseded = std::any_of(std::next(found), records.end(),
					[&](const commit_record& later)
					{
						return std::any_of(later.labels.begin(), later.labels.end(),
							[&](const auto& entry) { return entry.first == address; });
					}) ||
					std::find(pending.begin(), pending.end(), address) != pending.end();

				if (!superseded)
				{
					out.emplace_back(address, word);
				}
			}

			return out;
		}

		// Process the commit feedback Metal's dispatch thread has published.
		// The handler copies one record per commit into a lock-free single-
		// producer ring; this consumes it on the thread that owns the recorder,
		// where the fault witness, the device-loss latch and the log may run.  It
		// is called before every wait slice and before every
		// commit, so a fault ends an in-flight wait instead of leaving the RSX
		// thread to its timeout.
		void drain_feedback();

		// Swap in a fresh queue and drop everything recorded against the old one.
		// The caller has already advanced the completion timeline past the failed
		// commit, so no waiter is blocked on work the dead queue will never run.
		void adopt_queue(MTL4::CommandQueue* queue);

		// Wait for the slot to come back from the GPU, recycle its frame resources,
		// then open the slot's command buffer.  Returns false when the
		// previous commit of this slot did not report its feedback: the slot then
		// holds fresh objects and its previous work is abandoned, so a consumer that
		// tracks the slot must not treat that work as complete.
		bool begin_frame();
		void submit();

		// The completion timeline, for gates that do not need a feedback.  The
		// open value is the value the commit that is recording will signal, and
		// `signaled_value` is what the GPU has actually reached.  A query encoded
		// in the open buffer is final once the signalled value reaches the open
		// value, which is one wait on the event rather than a feedback round trip.
		u64 open_commit_value() const { return m_completion_sequence + 1; }

		// Wait for one completion value without exposing the recorder's poll
		// loop to a cached section.
		bool await_readback_value(u64 value, const char* what) { return await_value(value, what); }

		// A commit whose cross-queue wait the system abandoned.  The count
		// is drained by the renderer, which then treats the sampled outputs as
		// dirty.
		u32 take_unsynchronised_commits() { return m_unsynchronised_commits.exchange(0, std::memory_order_acq_rel); }
		u64 signaled_value() const { return (m_completion_event ? m_completion_event->signaledValue() : 0); }

		// The timeline a consumer on another queue waits on.  The value is the
		// last commit this recorder made, so a present on its own queue reaches the
		// frame's writes before it reads the source or signals the drawable.
		MTL::SharedEvent* completion_event() const { return m_completion_event; }
		u64 last_committed_value() const { return m_completion_sequence; }

		// The epoch of the queue the open buffer is recording against.
		// Bumped when adopt_queue replaces the queue, so work recorded
		// before a recovery can be told apart from work recorded after it.
		u32 queue_epoch() const { return m_queue_epoch.load(std::memory_order_relaxed); }

		// The queue the open buffer records against.  Read by the owning
		// thread when a replacement queue is adopted.
		MTL4::CommandQueue* queue() const { return m_queue; }

		// Queue a wait for `event` to reach `value` before this queue's later
		// commits execute.  The present side calls it at the start of a composition;
		// a no-op event or value means there is nothing to order against.
		void wait_for_event(MTL::Event* event, u64 value);

		// Wait for every committed slot to report its feedback.  A CPU-visible
		// memory write outside a frame uses this before it publishes the value.
		bool wait_idle();

		// A CPU readback must observe the copy it encoded, and a Metal 4 command
		// buffer is the unit of submission, so the frame commits early and waits for
		// the slot to come back.  The slot is re-entered, because the frame owns
		// exactly one slot, and the present drawable is left for the frame's own
		// submit.
		void flush_for_readback();

		// Ask for the work encoded so far to be submitted without waiting.
		// A guest sync hint says a blocking read is coming, so the commit starts
		// the copy while the RSX thread keeps encoding; the read later waits on a
		// commit that is already in flight instead of one it has just made
		// `due` is the point past which a parked FIFO can
		// no longer wait for a pass boundary; the earliest request wins.
		void request_commit(std::chrono::steady_clock::time_point due = {});

		// Write `value` (the guest word, in memory order) to `address` on the GPU, at
		// the current point in the command stream.  The write is recorded, not
		// submitted, so the caller never waits for the GPU to reach it.  False when
		// the address is not in the guest window; the caller then stores it on the
		// CPU after a drain.  A label is the only signal the GPU gives the guest, so
		// a CPU store cannot be ordered against the work it releases.
		bool write_label(u32 address, u32 value);

		// True while a label write is recorded in a command buffer that has not been
		// submitted: a guest that waits for it would wait for ever.
		bool label_writes_pending() const { return m_pending_count != 0; }

		// True while a commit is outstanding because a label write or a sync hint
		// asked for one.  The boundary commit clears it, so the acquire path asks
		// this to decide whether it must commit before re-reading its word.
		bool commit_requested() const { return m_label_dependencies.pending(); }

		// True when the local task must commit the open buffer now: an
		// outstanding request has reached its deadline (or carries none, which
		// means the next opportunity), or a staged label write was never
		// scheduled at all.  This replaces the recorder-side deadline flags.
		bool commit_due(std::chrono::steady_clock::time_point now) const
		{
			if (m_label_dependencies.pending())
			{
				return m_label_dependencies.overdue(now);
			}

			return m_pending_count != 0;
		}

		// Submit the frame's recorded work so the pending label writes become
		// visible, and leave the slot to be re-entered by the next command.  A guest
		// waiting on a label needs this; it does not wait for the GPU, the guest's
		// own wait is the wait.
		void commit_pending_labels();

		// Submit the open buffer without waiting.  A label commit one is the
		// common path; this entry is for a dependency the recorder does not own,
		// such as a ZCULL report whose hint must not be dropped.
		u64 commit_open_no_wait(const char* what) { return commit_open_buffer(what); }

		// End the open buffer at a read-back copy and return the value that
		// will signal it.  A Metal 4 completion covers a whole command buffer, so
		// a copy that shares its buffer with later draws makes the guest's map
		// wait for those draws too.  Committing here bounds the wait to the copy
		// and the work that produced its source.  The RSX thread does not wait:
		// only the map that needs the bytes does.
		u64 commit_readback_copy();

		// A semaphore acquire read the pre-release word, and a label write to
		// `address` is still recorded or in flight.  Commit the batch and wait for
		// the slot that carries it, then return true so the caller re-reads the
		// word.  False when no write to this address is pending, which is the
		// common case and costs one scan of the per-slot address lists.
		bool sync_label(u32 address);

		// The recorder reads the pass's attachment set back from the
		// descriptor, so the graph has one source of truth and every render pass
		// (framebuffer, resolve, conversion, present) is recorded the same way.
		MTL4::RenderCommandEncoder* open_pass(const MTL4::RenderPassDescriptor* descriptor, MTL4::RenderEncoderOptions options = MTL4::RenderEncoderOptionNone);
		MTL4::ComputeCommandEncoder* open_compute();

		// The same encoder, for a copy that writes `target`.  Commands inside
		// one compute encoder may run concurrently, so a reused encoder needs an
		// ordering edge only when the new write can overlap an earlier one.  The
		// recorder keeps the write set of the open encoder; a disjoint target
		// skips the Blit|Dispatch -> Blit|Dispatch barrier, an overlap (or an
		// unknown target, via the no-argument overload) keeps it.
		//
		// `read` is a resource the same command reads.  It keeps the edge when an
		// earlier command in this encoder wrote it: a read is never reordered
		// against a write it depends on, even when the write offsets are disjoint.
		MTL4::ComputeCommandEncoder* open_compute(const void* target, u64 offset = 0, u64 size = ~0ull,
			const void* read = nullptr);

		// Carve `size` bytes of CPU-written staging from the slot's upload
		// ring.  The block stays valid until the slot is recycled, so it may be
		// referenced by every command buffer of the frame.  Empty on failure.
		struct upload_allocation
		{
			MTL::Buffer* buffer = nullptr;
			u64 offset = 0;
			void* data = nullptr;
		};

		// What an upload-ring allocation is for.  The per-tag byte counters
		// turn the upload attribution from inference into measurement: a
		// frame that moves 190 MB shows which of the four streams carried it.
		enum class upload_tag : u8
		{
			texture,   // guest texture uploads and their depth planes
			surface,   // surface background reloads (load_background)
			clear,     // clear_texture staging fills
			convert,   // typeless/depth/index conversion working buffers
			count
		};
		upload_allocation alloc_upload(u64 size, u64 alignment = 16, upload_tag tag = upload_tag::convert);

		// The compute encoder that is already open, or null.  A caller that
		// only wants to emit a producer barrier uses this instead of open_compute(),
		// so a copy that already crossed an encoder boundary does not pay for an
		// encoder that carries nothing but the barrier.
		MTL4::ComputeCommandEncoder* current_compute() const { return m_compute_encoder; }

		// Byte-swap `size` bytes of `buffer` at `offset` in place, one guest element
		// of `element_size` (2 or 4) at a time.  The copies around it are blits in
		// the same compute encoder, and Metal 4 tracks no hazards, so the dispatch
		// is fenced on both sides with an encoder-scope edge.  Returns false
		// when nothing was dispatched (no encoder, no shuffle kernel), so a caller
		// that relies on the exchange can fall back instead of publishing guest-
		// order bytes as host-order.
		bool swap_bytes(MTL4::ComputeCommandEncoder* encoder, MTL::Buffer* buffer, u64 offset, u64 size, u32 element_size);

		// The same exchange for several disjoint ranges, fenced once.  An
		// upload of N subresources used to dispatch N swaps, each with its own
		// Blit -> Dispatch -> Blit edges.  The ranges are disjoint and the
		// dispatches write different bytes, so one pair of edges covers them.
		struct swap_range
		{
			u64 offset = 0;
			u64 size = 0;
			u32 element_size = 0;
		};
		bool swap_bytes_batch(MTL4::ComputeCommandEncoder* encoder, MTL::Buffer* buffer,
			std::span<const swap_range> ranges);

		// Whether a batch exchange can run at all on this buffer: every
		// non-empty range names a supported element size whose kernel exists
		// here, and every range lies wholly inside a buffer of
		// `buffer_length` bytes.  Pure and side-effect free, so a caller can
		// ask before choosing between the GPU exchange and its CPU fallback.
		// The pipeline-presence flags are the caller's device facts, passed in
		// so the range rules are testable without a device.
		static bool swap_batch_valid(u64 buffer_length, bool has_bswap16, bool has_bswap32,
			std::span<const swap_range> ranges);

		// The buffer form of the question above, answered from this device.
		bool can_swap_bytes_batch(MTL::Buffer* buffer, std::span<const swap_range> ranges) const;

		// Encode a batch exchange that was accepted: adjacent same-size ranges
		// merge into one dispatch, fenced once on each side.  This returns
		// nothing because after the first dispatch there is no failure left to
		// report.  Reporting one anyway would send the caller down its CPU
		// fallback and exchange the same bytes a second time, undoing the
		// first exchange.
		void encode_swap_bytes_batch(MTL4::ComputeCommandEncoder* encoder, MTL::Buffer* buffer,
			std::span<const swap_range> ranges);

		// Whether swap_bytes can run at all on this device.  A caller that
		// has not encoded its fill yet asks first, because encoding the GPU copy
		// and then discovering the kernel is refused would leave the CPU path
		// racing that copy.
		bool can_swap_bytes(u32 element_size) const;

		// Whether the packed-to-depth kernel exists on this device.
		bool can_decode_depth_upload() const { return m_pack_to_depth != nullptr; }

		// Decode a host-order packed depth staging span into depth and
		// stencil plane buffers with the conversion kernel, in the encoder
		// the caller opened.  The packed span must already hold host-order
		// guest words (the batch exchange or its CPU fallback ran first).
		// A null stencil plane with stride zero skips the stencil write.
		// The caller copies the planes into the destination image.  False
		// when the parameter allocation failed before anything was encoded,
		// so the caller can still decode on the CPU.
		bool decode_depth_upload(MTL4::ComputeCommandEncoder* encoder,
			MTL::Buffer* packed, u64 packed_offset, u32 pack_stride,
			MTL::Buffer* depth_plane, u64 depth_offset, u32 depth_stride,
			MTL::Buffer* stencil_plane, u64 stencil_offset, u32 stencil_stride,
			u32 width, u32 height, rsx::surface_depth_format2 format);

		// Whether the depth-to-pack kernel exists on this device.
		bool can_encode_depth_readback() const { return m_depth_to_pack != nullptr; }

		// Encode depth and stencil plane buffers into a host-order packed
		// span with the conversion kernel, in the caller's encoder.  This
		// is the inverse of decode_depth_upload: the caller exchanges the
		// packed words to guest order afterwards (or defers the exchange
		// to its map).  A null stencil plane skips the stencil write.
		// False when the parameter allocation failed before anything was
		// encoded, so the caller can still encode on the CPU.
		bool encode_depth_readback(MTL4::ComputeCommandEncoder* encoder,
			MTL::Buffer* depth_plane, u64 depth_offset, u32 depth_stride,
			MTL::Buffer* stencil_plane, u64 stencil_offset, u32 stencil_stride,
			MTL::Buffer* packed, u64 packed_offset, u32 pack_stride,
			u32 width, u32 height, rsx::surface_depth_format2 format);

		// One draw's guest index array as the conversion kernel reads it (the
		// draw-submission type, named here so the renderer header can too).
		// Exchange `request.count` guest elements into `dst` at `dst_offset`,
		// big-endian to host order, widening u16 to u32 when asked.  Returns false
		// when the source range cannot be clamped inside its buffer or the
		// pipeline is unavailable; the caller then converts on the CPU.
		bool convert_indices(MTL4::ComputeCommandEncoder* encoder, MTL::Buffer* dst, const index_conversion& request);

		// Whether the conversion kernel exists on this device.
		bool can_convert_indices() const { return m_index_convert != nullptr; }

		// Run the two-pass colour shuffle the planner chose over `size` bytes
		// of `buffer`, with `producer` and
		// `consumer` naming the stages around it.  The passes and the edges are
		// skipped when the plan is empty, so the call still emits the producer ->
		// consumer edge the caller needs.  False when a pipeline is unavailable or
		// a barrier is refused.
		bool apply_typeless_shuffle(MTL4::ComputeCommandEncoder* encoder, MTL::Buffer* buffer,
			u64 offset, u64 size, typeless_shuffle first, typeless_shuffle second,
			MTL::Stages producer, MTL::Stages consumer);
		MTL::ComputePipelineState* shuffle_pipeline(typeless_shuffle op) const;
		static u32 shuffle_element_size(typeless_shuffle op);
		void dispatch_shuffle(MTL4::ComputeCommandEncoder* encoder, typeless_shuffle op,
			MTL::Buffer* buffer, u64 offset, u64 size);

		// One side of a typeless copy.  `depth` names the guest depth encoding,
		// because a D32F_S8 image cannot tell z24s8_uint from z24s8_float.
		struct typeless_region
		{
			MTL::Texture* image = nullptr;
			areai rect{};
			u32 level = 0;
			u32 slice = 0;
			// The texel coordinate inside a 3D image.  A texture-cache copy can
			// target a depth slice above zero, so the destination origin needs it
			// 
			u32 z = 0;
			bool depth = false;
			rsx::surface_depth_format2 depth_format = rsx::surface_depth_format2::z24s8_uint;
		};

		// Copy `src` into `dst` when the two images describe the same guest bytes
		// under different formats: same format is a texture copy, two colour
		// formats stage through a buffer, and depth ↔ colour is a compute
		// conversion.  Returns false when no bit-preserving route exists.
		bool copy_typeless(command_recorder& cmd, const typeless_region& src, const typeless_region& dst);

		// The decision half of copy_typeless: the same checks with nothing encoded.
		// Surface inheritance asks this before it decides whether a covering source
		// initialises the destination at all.
		bool can_copy_typeless(const typeless_region& src, const typeless_region& dst) const;

		// The built-in scaled copy the surface store uses for an inheritance whose
		// formats or sizes differ.  The renderer binds it once; null declines
		// the scaled route and the surface initialises instead.
		void set_blitter(blitter* engine) { m_scaled_copy = engine; }
		blitter* get_blitter() const { return m_scaled_copy; }


		// Resolve a multisampled colour image into the guest sample mosaic.
		// The mosaic is width*samples_x by height*samples_y; the compute kernel
		// scatters each guest sample to its slot, so the guest bytes stay canonical.
		bool resolve_color(MTL::Texture* multisampled, MTL::Texture* mosaic);

		// Resolve depth (and stencil, for a combined format) into the mosaic.  The
		// multisampled stencil view is read as a uint texture; `combined` adds the
		// stencil attachment and the [[stencil]] output.
		bool resolve_depth_stencil(MTL::Texture* multisampled, MTL::Texture* mosaic,
			MTL::Texture* multisampled_stencil, u8 grid_x, u8 grid_y, bool combined);

		// Scatter the mosaic back into the multisampled colour image.  A compute
		// kernel cannot write a multisample texture, so this is a per-sample pass.
		bool unresolve_color(MTL::Texture* multisampled, MTL::Texture* mosaic,
			u8 host_samples, u8 grid_x, u8 grid_y);

		// Scatter the mosaic depth (and stencil) back into the multisampled image.
		bool unresolve_depth_stencil(MTL::Texture* multisampled, MTL::Texture* mosaic,
			MTL::Texture* mosaic_stencil, u8 host_samples, u8 grid_x, u8 grid_y, bool combined);

		// Average the mosaic over the guest grid into a pixel-sized image.  The
		// present path uses it to keep the hardware-average look without a
		// pixel-sized resolve target in the surface itself.
		void average_mosaic(MTL::Texture* mosaic, MTL::Texture* output);

		// End the open encoder, if any.  Every encoder ends with a producer-scope
		// ALL->ALL barrier: Metal 4 tracks no hazards, so the encoder boundary is
		// the one place the backend can guarantee that a later encoder observes
		// everything an earlier one wrote.  This is the recorder's contract, not the
		// scheduler's; the scheduler is an optimiser and may not weaken it
		//
		void close_encoder();

		// The encoder currently open on the recorder, or null.  A caller that keeps
		// an encoder across draws must compare its own pointer with this: a copy,
		// upload, readback or re-entered slot closes the encoder behind its back.
		MTL4::CommandEncoder* current_encoder() const { return m_encoder; }

		// A monotonically increasing value bumped whenever the open encoder
		// changes.  A recycled encoder pointer is not a fresh encoder, so state
		// that a new encoder resets (visibility-result mode, for one) is keyed on
		// this instead of the pointer.
		u32 encoder_generation() const { return m_encoder_generation; }

		// A serial for render passes, bumped whenever a render encoder opens.
		// The depth mirror is refreshed once per pass: a pass that writes depth and
		// then needs the mirror again must not split itself on every draw.
		u32 pass_serial() const { return m_pass_serial; }

		// EXCISE-BEGIN encoder-provenance allow-control-flow: the provenance arm returns before the encoder is opened
		// TODO(excise): level 1; the encoder state machine's transitions.  A fault
		// inside the driver on setArgumentTable is an encoder that was already
		// ended, so a caller compares the stamp it captured with this one and, on a
		// difference, asks for the history: it names the transition that ended the
		// encoder and the site that asked for it.
		u32 encoder_stamp() const { return m_encoder_stamp; }
		void dump_encoder_events(const char* why) const;
		// EXCISE-END encoder-provenance

		// EXCISE-BEGIN fault-witness
		// TODO(excise): level 2; the last draws and encoder opens, kept so a GPU
		// fault can name the work the failing submit contained.  A Metal GPU fault
		// is asynchronous: the feedback thread reports it long after the RSX thread
		// encoded the command buffer, so the RSX thread's "last draw" is not the
		// faulting draw.  Each entry carries the slot and the command-buffer index
		// it was encoded into; the lost-device report dumps the entries of the
		// failed slot, which is the only set that can contain the fault.
		//
		// The ring is bounded (one entry per draw, no allocation) and only written
		// when the probe asked for it.  It is read on the feedback thread, so the
		// dump takes the lock the writer holds for one entry.
		struct fault_draw
		{
			u64 serial = 0;
			u64 index_address = 0;
			u64 pipeline_state = 0;
			u64 submit_value = 0;
			u32 slot = 0;
			u32 buffer = 0;
			u32 draw_id = 0;
			u32 subdraw = 0;
			u32 primitive = 0;
			u32 flags = 0;
			u32 index_type = 0;
			u32 index_length = 0;
			u32 index_count = 0;
			u32 vertex_base = 0;
			u32 vertex_count = 0;
			u32 instance_count = 0;
			u32 min_index = 0;
			u32 max_index = 0;
			u32 persistent_bytes = 0;
			u32 volatile_bytes = 0;
			u32 color0 = 0;
			u32 depth = 0;
			u32 width = 0;
			u32 height = 0;
			u32 vp_id = 0;
			u32 fp_id = 0;
			u32 pipeline_key = 0;
			u32 interpreter = 0;
			// The ring the index address names.  If the address is outside
			// [base, base + capacity) the draw read past the buffer, which is a
			// GPU fault with no shader involved.
			u64 index_ring_base = 0;
			u64 index_ring_capacity = 0;
			u32 index_offset = 0;
			u32 index_generation = 0;
		};

		// One encoder open or submit.  `kind` is 0 for a pass, 1 for a compute,
		// 2 for a readback and 3 for a submit.
		struct fault_command
		{
			u64 serial = 0;
			u64 a = 0;
			u64 b = 0;
			u64 c = 0;
			u64 d = 0;
			u64 submit_value = 0;
			u32 slot = 0;
			u32 buffer = 0;
			u32 kind = 0;
		};

		void note_fault_draw(const fault_draw& draw);
		void note_fault_command(u32 kind, u64 a, u64 b, u64 c, u64 d);
		void dump_fault_witness(u32 failed_slot) const;
		// The draws encoded into one completion value, and the submit ring with
		// each commit's age and pending state.  A GPU timeout is asynchronous: the
		// hung commit is the oldest value above the event's signalled value, and
		// these two dumps name it without depending on the per-draw ring having
		// survived the wait.
		void dump_fault_witness_for_value(u64 value) const;
		void dump_recent_submits(const char* why) const;
		// A cross-queue timeout is reported by the recorder that waits, while the
		// hung work belongs to another queue.  When one recorder sees the loss it
		// dumps every other live recorder's pending submits and their encoded
		// work, so a present-queue timeout still names the RSX commit and draw.
		// `waited_value` is dumped even when the peer's timeline has since passed
		// it: the failed commit waited on that exact value, so its draws are the
		// ones to inspect even though the post-error event may read past it.
		void dump_peer_witnesses(const char* why, u64 waited_value = 0);
		// Dump the RSX-side hang witness exactly once, from whichever wait or
		// frame boundary noticed the loss first.
		void dump_hang_witness(const char* why);
		// The recorder identity in a lost-device report, so the present recorder's
		// empty compose passes are not mistaken for the scene recorder's work.
		void set_debug_name(const char* name) { m_debug_name = name; }
		// EXCISE-END fault-witness

		// EXCISE-BEGIN encoder-watch allow-control-flow: the watch arm returns before the encoder is opened
		// TODO(excise): level 1; the encoder the draw is encoding into.  If the
		// recorder closes it while the draw still holds it, that close *is* the
		// defect, so the trap takes the stack at the close rather than inferring it
		// from a pointer that is already stale.  One scope per draw, four reports.
		void watch_encoder(MTL4::CommandEncoder* encoder, u64 draw);
		void dump_stack(const char* why, void* const* frames, u32 count) const;
		bool buffer_open() const { return m_slots[m_slot].buffer_open; }
		// EXCISE-END encoder-watch

		// The lifetime of the argument table objects.  A re-entered slot that had to
		// take fresh objects has new tables, and a writer that caches what it wrote
		// into the old ones must start over: an unchanged slot would otherwise stay
		// unbound and read null.  The generation changes only when a table is
		// replaced, never on the ordinary slot rotation (which resets the writers
		// at the frame boundary).
		u32 table_generation() const { return m_table_generation; }

		// The render encoder received at least one draw.  The boundary
		// barrier for an encoder with no work is dropped by Metal, so its producer
		// stages must travel to the next consumer instead.
		void note_render_work() { m_encoder_used |= MTL::StageVertex | MTL::StageFragment; }

		// Keep a bound pipeline state alive until this slot's commits have
		// completed.  The recorder owns the reference, so a cache eviction cannot
		// free an object a recorded draw still names.
		void retain_pipeline(NS::Object* pipeline);

		MTL4::ArgumentTable* vertex_table() const { return m_slots[m_slot].vertex_table; }
		MTL4::ArgumentTable* fragment_table() const { return m_slots[m_slot].fragment_table; }
		MTL4::ArgumentTable* interpreter_vertex_table() const { return m_slots[m_slot].interpreter_vertex_table; }
		MTL4::ArgumentTable* interpreter_fragment_table() const { return m_slots[m_slot].interpreter_fragment_table; }
		MTL4::ArgumentTable* blit_table() const { return m_slots[m_slot].blit_table; }

		// The open slot, so the per-frame rings size and reset with it.
		u32 slot() const { return m_slot; }

		// The segment's pass accounting, read by the diagnostics overlay.
		const pass_graph& graph() const { return m_pass_graph; }

		// The drawable this frame presents.  The recorder waits for it before
		// it encodes and signals it after the commit, so a present stays on the one
		// submit path.  Null drops the present.
		void set_present_drawable(MTL::Drawable* drawable);

		// EXCISE-BEGIN fault-witness-present-source
		// The image this present commit samples and the timeline value that filled
		// it.  Recorded only so a failed present names the resource it read.
		void note_present_source(MTL::Texture* image, u64 value);
		// EXCISE-END fault-witness-present-source

		// The resource layer, for the traits that allocate a surface.
		resource_manager& resources() const { return *m_resources; }

	private:
		// A label batch is staged per frame slot; the GPU reads the staged words when
		// the command buffer runs, so a region is only rewritten once its slot has
		// completed every commit that references it.
		static constexpr u32 label_staging_capacity = 4096;
		static constexpr u32 label_staging_bytes = label_staging_capacity * sizeof(u32);

		// The resolve kernels read a 16-byte parameter block.  The blocks come
		// from a region of one shared buffer per frame slot, bump-allocated and
		// reset with the slot, for the same reason the label words are staged per
		// slot: the GPU reads them when the command buffer runs, not when it is
		// encoded, so the region is only rewritten once its slot has completed.
		// 4 KiB is 256 resolves in one frame, far past any real one; a frame that
		// spends it falls back to a fresh buffer rather than stalling.
		static constexpr u32 resolve_params_bytes = 4096;

		// The per-slot command-buffer pool.  Sixteen commits in one frame is
		// already far past a normal frame (a mid-frame commit exists for a label
		// acquire or a read-back), so the cap bounds a pathological title without
		// making a normal one wait.
		static constexpr u32 max_slot_command_buffers = 64;

		void release_slot(frame_slot& slot);
		// A resolve parameter block, either from the slot's region or, when the
		// region is spent, from a buffer released with the commit that reads it.
		struct resolve_params_block
		{
			MTL::Buffer* buffer = nullptr;
			void* contents = nullptr;
			u64 address = 0;
		};
		resolve_params_block alloc_resolve_params();
		bool allocate_slot(frame_slot& slot);
		u64 commit_slot(frame_slot& slot, u32 index, MTL4::CommandBuffer* buffer, const char* what);

		// True when the slot's last commit has reached the GPU.  One atomic load,
		// so a wait that is already satisfied costs the same as a test.
		bool slot_idle(const frame_slot& slot) const;
		bool ring_idle() const;

		// Poll the completion event until `value` is reached.  False on timeout.
		// The feedback handler is not on this path: the event is the GPU's own
		// signal, and a condition variable would add a lock and a wake-up to a
		// check that is almost always already true.
		//
		// A CPU timeout is not a loss, so the wait keeps going and reports the
		// long wait.  `max_timeouts` bounds it where teardown must return (zero
		// means wait until the value is signalled or the lifecycle reports a loss).
		// Why the caller waits.  A teardown wait runs during the stop and must
		// finish its drain, bounded only by its own deadline.
		bool await_value(u64 value, const char* what, u32 timeout_seconds = 10, u32 max_timeouts = 0,
			wait_purpose purpose = wait_purpose::frame);
		bool await_slot(const frame_slot& slot, const char* what);

		// Begin the slot's next command buffer.  This normally never waits: the
		// allocator keeps handing out buffers until the slot's pool is full, and
		// only then does the slot await its own completion and reset.
		bool next_buffer();

		// End the open command buffer, commit it and return the completion value
		// the queue will signal.  Zero when nothing was open.  The caller decides
		// whether to await the value; a label commit does not.
		u64 commit_open_buffer(const char* what);

		// Wait for the slot's last commit and reset its allocator and buffer pool.
		// Called when the slot is recycled at the frame boundary.
		bool recycle_slot(const char* what);

		// Latch device loss.  Recording stops; nothing in flight is freed.
		// `waited_value` is the cross-queue value the failing commit waited on,
		// when the reporter knows it, so the peer dump prints that commit's work.
		// A CPU timeout while the present fence is pending may be a slow drawable
		// rather than a fault, so it is deferred once; GPU feedback is
		// authoritative and is never deferred.
		void mark_device_lost(const char* why, u64 waited_value, loss_source source);

		// EXCISE-BEGIN submit-watchdog-decl
		// Report a submit that has not completed within the probe watchdog.  This
		// is a check, not a wait: diagnostics must not serialize the submit path
		// Called at each commit and frame begin, so a hang is attributed
		// to the oldest in-flight submit the next time the RSX thread reaches one of
		// those points.
		void check_submit_watchdog();
		// EXCISE-END submit-watchdog-decl

		// Open the compute encoder that carries copies, closing an open pass.  A
		// consecutive copy reuses it, so a batch costs one encoder.
		// `target` is the resource the next command writes, or null when the
		// caller cannot name one (the barrier is then unconditional).  `read` is a
		// resource the same command reads; it forces the edge when an earlier
		// command in this encoder wrote it.
		MTL4::ComputeCommandEncoder* open_copy_encoder(const void* target, u64 offset, u64 size,
			const void* read = nullptr);

		// The writes the open compute encoder has issued, in command order.
		// A resource is identified by its object pointer; a texture is one
		// whole-resource range.  The set is bounded, and an overflow makes every
		// later check conservative.
		struct copy_write
		{
			const void* resource = nullptr;
			u64 offset = 0;
			u64 size = 0;
			// The stages that wrote this range.  The write table is keyed on
			// the root resource, so an intra-encoder edge can name just the stages
			// that produced the range a later command touches instead of blocking
			// both blits and dispatches.  A range noted by more than one command
			// keeps the union.
			MTL::Stages stages = MTL::StageBlit | MTL::StageDispatch;
		};

		bool copy_writes_overlap(const void* resource, u64 offset, u64 size) const;
		void note_copy_write(const void* resource, u64 offset, u64 size,
			MTL::Stages stages = MTL::StageBlit | MTL::StageDispatch);

		// The stages of the earlier writes that overlap this range.  The
		// union is what a consumer has to wait for; a missing entry or an
		// overflowed table returns both copy stages, which is the safe answer.
		MTL::Stages copy_write_stages(const void* resource, u64 offset, u64 size) const;

		// A write to a resource an earlier command in the same encoder read
		// needs the edge too.  Reads are tracked separately and both sets are
		// keyed on the root resource, so a stencil or format view matches its
		// parent image.
		bool copy_reads_overlap(const void* resource, u64 offset, u64 size) const;
		void note_copy_read(const void* resource, u64 offset, u64 size);

		// Emit the pending label writes into one compute encoder.  One queue barrier
		// orders the whole batch after the work encoded ahead of it.
		void flush_label_writes();

		// Resolve a guest label address to the buffer the GPU can write through.
		// A null result means the address is not reachable, so the caller must
		// take its CPU path rather than stage a write that cannot land.
		MTL::Buffer* resolve_label_target(u32 address, u32& offset);

		// Publish the allocations the resource manager made persistent since the last
		// commit.  Residency additions are batched, and this is the one place that
		// has to make sure they are in the set before the buffer is committed.
		void publish_residency();

		// Build the guest-endian byte-swap kernels.  They live with the
		// recorder because every upload and read-back path needs them, and the
		// recorder already owns the compiler and the shared blit argument table.
		void build_swap_pipelines();

		// Build the depth ↔ z24s8 conversion kernels.
		void build_convert_pipelines();

		// Build the MSAA resolve/unresolve kernels and pipelines.
		void build_resolve_pipelines();

		// The resolve pass needs the guest grid, which is not derivable from the
		// render target alone, so it travels in a small constant buffer.
		struct resolve_params
		{
			u32 grid_x;
			u32 grid_y;
			u32 pad0;
			u32 pad1;
		};

		enum class resolve_kind : u32
		{
			resolve_color,
			present_average,
			// A single-sample colour render pass.  The packed 16-bit formats
			// are render targets but not shader-writable textures, so their resolve
			// cannot run as a compute kernel.
			resolve_color_render,
			unresolve_color,
			resolve_depth,
			resolve_depth_stencil,
			unresolve_depth,
			unresolve_depth_stencil,
		};

		MTL::RenderPipelineState* resolve_render_pipeline(resolve_kind kind, MTL::PixelFormat format, u8 samples);
		MTL::ComputePipelineState* resolve_compute_pipeline(resolve_kind kind);

		MTL::Device* m_device = nullptr;
		// The task options carry the archive serializer, so pipelines built
		// through this recorder are archived like the draw pipelines.
		MTL4::CompilerTaskOptions* m_task_options = nullptr;
		MTL4::CommandQueue* m_queue = nullptr;
		MTL4::Compiler* m_compiler = nullptr;
		resource_manager* m_resources = nullptr;
		MTL::Library* m_swap_library = nullptr;
		MTL::ComputePipelineState* m_bswap16 = nullptr;
		MTL::ComputePipelineState* m_bswap32 = nullptr;
		MTL::ComputePipelineState* m_swap_16 = nullptr;
		// The guest index array exchange into the index ring.
		MTL::ComputePipelineState* m_index_convert = nullptr;
		MTL::Library* m_convert_library = nullptr;
		MTL::ComputePipelineState* m_depth_to_pack = nullptr;
		MTL::ComputePipelineState* m_pack_to_depth = nullptr;
		// One line per (source format, destination format, reason) refusal, so a
		// broken scene does not log a refusal per copy per frame.
		std::unordered_set<u64> m_typeless_refusals;
		// The blit engine the surface store scales an inheritance through.
		blitter* m_scaled_copy = nullptr;
		MTL::Library* m_resolve_library = nullptr;
		MTL::ComputePipelineState* m_resolve_color_state = nullptr;
		MTL::ComputePipelineState* m_present_average_state = nullptr;
		MTL::DepthStencilState* m_resolve_depth_state = nullptr;
		std::unordered_map<u64, MTL::RenderPipelineState*> m_resolve_pipelines;
		std::array<frame_slot, frame_slot_count> m_slots{};
		// Latched at init from "Metal Frames In Flight".  The setting is
		// static in the UI, but a config reload must never remap slots mid-run.
		u32 m_frames_in_flight = frame_slot_count;
		// The GPU completion timeline.  Every commit takes the next value and the
		// queue signals it once that commit's work has run, so a slot is complete
		// when `signaledValue` reaches its value (metal-cpp;
		// KK signals the same way in ).
		MTL::SharedEvent* m_completion_event = nullptr;
		// The last completion value this recorder committed.  The RSX thread
		// advances it, and the feedback/loss path reads it from another thread, so
		// it is atomic like the submit ring beside it.
		std::atomic<u64> m_completion_sequence{0};

		// The fault the feedback thread classified, and the instant of the
		// previous hang.  A queue that hangs twice inside the window is treated as
		// ignored, because the driver's own escalation is what makes a hung queue
		// reject everything (measured: after two to three hangs a queue commits in
		// microseconds and runs nothing).
		std::atomic<queue_fault> m_queue_fault{queue_fault::none};
		std::atomic<u64> m_last_hang_ns{0};

		commit_record& open_record();
		void prune_records();
		void note_dropped(u64 completion);
		void replay_dropped_labels(u64 completion);

		// Mark the commit's feedback processed.  Called by the feedback drain on
		// the recorder's owning thread, after a fault has been recorded.
		void confirm_record(u64 completion);

		// Confirm every record up to `completion`.  Used after the ring drain
		// for a successful feedback record the ring had to drop: the drain has
		// already classified every fault at or below that point.
		void confirm_through(u64 completion);

		// True when every commit up to and including `value` has had its feedback
		// processed, so no drop at or before it can still be missing from the
		// ledger.
		bool confirmation_reached(u64 value) const;

		std::deque<commit_record> m_commit_records;
		// Every completion below this was pruned from the records.
		u64 m_record_horizon = 1;
		// Drops recovery has not yet acted on (sorted), and a bounded history
		// for the readback and ZCULL queries that arrive later.
		std::vector<u64> m_unconsumed_drops;
		std::deque<u64> m_drop_history;
		static constexpr usz drop_history_capacity = 256;

		// Advance the completion event past a commit the GPU dropped, so a waiter
		// on that value is released instead of waiting for ever.  Called from the
		// feedback thread; the event is monotone, so a larger value is the only
		// write it accepts.
		void advance_completion(u64 value);

		// The last submits, kept so a lost device can name them.  A trace line per
		// submit is capped per call site, so a long run silences exactly the
		// submits a hang happens in; a hang in the last run lost its census that
		// way.  The ring costs one store per commit and is dumped only on the
		// failure path, which is the one moment the identity is needed.
		//
		// The writer is the RSX thread and the reader can be the feedback thread, so
		// every field is atomic.  `value` is published last with release ordering:
		// a reader that sees a value sees the fields written before it, and no field
		// access is a data race even while the ring wraps.
		struct recent_submit
		{
			std::atomic<u64> value{0};
			std::atomic<u64> upload{0};
			std::atomic<u64> capacity{0};
			std::atomic<u64> submitted_ns{0};
			std::atomic<u32> index{0};
			std::atomic<u32> buffer{0};
			std::atomic<u32> stamps{0};
			std::atomic<u32> labels{0};
			std::atomic<const char*> what{nullptr};
			// EXCISE-BEGIN fault-witness-summary-fields
			// TODO(excise): level 2; the commit's workload, so a hung submit is
			// named by its heaviest draw even after the per-draw ring wrapped.
			std::atomic<u32> draws{0};
			std::atomic<u32> interpreter_draws{0};
			std::atomic<u32> heaviest_draw{0};
			std::atomic<u32> heaviest_vertices{0};
			std::atomic<u32> heaviest_instances{0};
			std::atomic<u32> heaviest_span{0};
			std::atomic<u32> heaviest_vp{0};
			std::atomic<u32> heaviest_fp{0};
			// EXCISE-END fault-witness-summary-fields
			// The cross-queue wait this commit carried, when it is the first commit
			// after a wait_for_event().  `*_issue` is the signalled value when the
			// wait was queued; `*_commit` is the value when the commit was made.
			// GPU start/end come from the feedback: a commit that never started
			// has start 0, which separates a bad wait from hung work of its own.
			std::atomic<u64> wait_value{0};
			std::atomic<u64> wait_signaled_issue{0};
			std::atomic<u64> wait_signaled_commit{0};
			std::atomic<MTL::SharedEvent*> wait_event{nullptr};
			// The system abandons a cross-queue wait after about four
			// seconds, and the dependent commit then runs without the edge.  This
			// is set when the feedback shows that happened, so the RSX thread can
			// treat the commit's outputs as unsynchronised.
			std::atomic<u32> unsynchronised{0};
			// EXCISE-BEGIN fault-witness-drawable-wait
			// The present queue queues a drawable wait after the event wait.  If the
			// failure is the drawable wait, the event value above is innocent; the
			// record must say whether this commit carried one.
			std::atomic<u64> drawable{0};
			std::atomic<u64> drawable_id{0};
			std::atomic<u32> drawable_wait{0};
			// EXCISE-END fault-witness-drawable-wait
			// EXCISE-BEGIN fault-witness-present-source
			// The texture this commit samples and the RSX value that filled it.
			// A present commit that reads a snapshot still being written, or the
			// same snapshot as another in-flight present, is a resource fault and
			// not a wait fault.
			std::atomic<u64> source{0};
			std::atomic<u64> source_value{0};
			// EXCISE-END fault-witness-present-source
			// EXCISE-BEGIN fault-witness-error-time
			// The waited event's value when Metal reported the error, and the
			// steady-clock instant.  The dump's own `now` is read much later, so it
			// cannot tell a wait that was never satisfied from a commit that faulted
			// after its wait resolved.
			std::atomic<u64> signaled_at_error{0};
			std::atomic<u64> error_ns{0};
			// EXCISE-END fault-witness-error-time
			std::atomic<f64> gpu_start{0.0};
			std::atomic<f64> gpu_end{0.0};
			std::atomic<u32> failed{0};
		};
		static constexpr u32 recent_submit_count = 32;
		recent_submit m_recent_submits[recent_submit_count]{};
		std::atomic<u32> m_recent_submit_cursor{0};
		// The submit record for one completion value.  A feedback that fails is
		// delivered while commit_slot is still inside m_queue->commit(), before
		// the completion counter advances, so the record is published before the
		// commit and found by value rather than by the ring cursor.
		recent_submit* find_recent_submit(u64 value);

		// One commit feedback, published by Metal's dispatch thread and
		// consumed by the recorder's own thread.  The producer writes every field
		// and then publishes `head` with release ordering, so a record the
		// consumer observes is complete; the consumer returns entries with
		// `tail`, which the producer tests before it reuses one.  One producer and
		// one consumer, and each recorder commits from a single thread, so the
		// ring needs no lock and no per-field atomics.
		struct feedback_record
		{
			u32 index = 0;
			// The queue epoch the commit went to, captured at submit time.
			// Feedback from an older epoch is a late report from a queue
			// recovery already replaced, not a new fault.
			u32 epoch = 0;
			// 0 for success, or gpu_fault when the
			// commit reported an error.
			u32 fault = 0;
			u64 value = 0;
			s64 code = 0;
			f64 gpu_start = 0.0;
			f64 gpu_end = 0.0;
			char message[192]{};
			char underlying[192]{};
			const char* what = nullptr;
		};
		static constexpr u32 feedback_record_count = 64;
		feedback_record m_feedback_records[feedback_record_count]{};
		std::atomic<u32> m_feedback_head{0};
		std::atomic<u32> m_feedback_tail{0};
		// The ring is single-consumer: the first thread to drain it owns it, and
		// a second drainer would process records twice.  Debug builds assert the
		// owner (set in drain_feedback).
		std::thread::id m_feedback_owner{};
		// Bumped by adopt_queue, so feedback from commits on the previous
		// queue reads as stale instead of retriggering recovery.  Atomic
		// because the feedback thread and the adopting thread can differ.
		std::atomic<u32> m_queue_epoch{ 0 };

		// A record dropped because the ring was full is not lost silently: the
		// most severe dropped fault is kept as one locked record, so
		// drain_feedback classifies it as if its record had arrived and a
		// dropped fault cannot strand a waiter until the long timeout.  The
		// record is the whole state on purpose.  A separate "dropped" flag had
		// to be cleared before the record was read, so an overflow landing in
		// between left the flag set over an empty record and the next drain
		// classified nothing.
		struct overflow_record
		{
			bool present = false;
			u32 fault = 0; // gpu_fault
			u32 index = 0;
			u32 epoch = 0;
			u64 completion = 0;
			s64 code = 0;
			// The highest completion whose successful feedback was dropped
			// with the record.  Successes carry no failure to classify, so a
			// watermark confirms them after the ring has been drained; without
			// it those commits would stay unconfirmed and the record queue would
			// grow without bound.
			u64 success_completion = 0;
		};

		std::mutex m_overflow_lock;
		overflow_record m_overflow; // guarded by m_overflow_lock
		// Overflow drops counted on the dispatch thread, where logging is
		// forbidden; the draining thread reports the total.
		std::atomic<u32> m_overflow_reports{0};

		// Slot objects whose last wait on the replaced queue timed out: the
		// old queue may still touch them, so they are not released on the
		// timeline.  adopt_queue moves them here instead of freeing them,
		// and shutdown releases them once the recorder has drained.
		std::vector<MTL::Buffer*> m_graveyard_buffers;
		std::vector<NS::Object*> m_graveyard_retained;

		void post_feedback(u32 index, MTL4::CommitFeedback* feedback, const char* what, u64 completion, u32 epoch);
		void process_feedback(const feedback_record& record);

		// EXCISE-BEGIN fault-witness-state
		// TODO(excise): level 2; see note_fault_draw()/note_fault_command().  The
		// rings are written on the RSX thread and read on the feedback thread when
		// a commit fails, so the dump takes the same lock the writer holds for one
		// entry.  One entry per draw costs a struct copy; the ring is only written
		// when the probe asked for it.
		// The rings are per slot.  The failing commit is the most recent one on
		// its slot, and the other slots keep encoding while the error is reported,
		// so a shared ring would evict the failing slot's draws before the dump.
		static constexpr u32 fault_draw_capacity = 1024;
		static constexpr u32 fault_command_capacity = 48;
		fault_draw m_fault_draws[frame_slot_count][fault_draw_capacity]{};
		fault_command m_fault_commands[frame_slot_count][fault_command_capacity]{};
		u32 m_fault_draw_count[frame_slot_count]{};
		u32 m_fault_command_count[frame_slot_count]{};
		u64 m_fault_serial = 0;
		mutable std::mutex m_fault_lock;
		// Dumped once per loss: the present queue's timeout and the RSX thread's
		// slot wait both notice the same loss, and the first one wins.
		std::atomic<bool> m_hang_dumped{false};
		// EXCISE-END fault-witness-state

		// The recorder's name in every message that reports a failed commit, so
		// it is production, not witness state.
		const char* m_debug_name = "?";

		// Commits whose wait the system abandoned (see recent_submit).  The
		// detection is diagnostic, but the count is production: the renderer drains
		// it and treats the sampled outputs as dirty.
		std::atomic<u32> m_unsynchronised_commits{0};

		// EXCISE-BEGIN fault-witness-wait-target
		// TODO(excise): level 2; the last cross-queue event wait this recorder
		// issued.  A present commit that times out was waiting on the RSX timeline,
		// so this names the value the RSX queue never reached.  The waited event's
		// own progress is printed by its owning recorder, which knows its type.
		std::atomic<u64> m_last_wait_value{0};
		// The wait the next commit carries.  A recorder issues at most one cross-
		// queue wait before the commit that depends on it; the commit records and
		// clears these so the witness names the exact commit and value.
		std::atomic<MTL::SharedEvent*> m_pending_wait_event{nullptr};
		std::atomic<u64> m_pending_wait_value{0};
		std::atomic<u64> m_pending_wait_signaled{0};
		std::atomic<u64> m_pending_drawable{0};
		std::atomic<u64> m_pending_drawable_id{0};
		std::atomic<u32> m_pending_drawable_wait{0};
		// EXCISE-END fault-witness-wait-target
		// EXCISE-BEGIN fault-witness-present-source
		std::atomic<u64> m_pending_source{0};
		std::atomic<u64> m_pending_source_value{0};
		// EXCISE-END fault-witness-present-source
		MTL::Buffer* m_label_staging = nullptr;
		// The per-slot resolve-parameter regions.  One buffer, one region per
		// slot, so a block written for one frame slot is never rewritten while that
		// slot is in flight.
		MTL::Buffer* m_resolve_params = nullptr;
		// TODO(excise): level 2; one word per slot, the GPU's own copy of the last
		// label it wrote.  It separates "the copy did not land" from "the guest
		// consumed the word".  The pointer stays declared in every build; only its
		// allocation and its uses are gated, so the header does not depend on the
		// instrumentation macros.
		MTL::Buffer* m_label_probe = nullptr;
		std::array<u32, label_staging_capacity> m_pending_labels{};
		u32 m_pending_count = 0;
		// A back-end release asked for the labels to be committed at the next pass
		// boundary instead of splitting the open pass.  The dependency is
		// the value that commit will signal, with the release deadline carried
		// by the entry; the boundary commit clears the queue.
		dependency_timeline m_label_dependencies;
		// EXCISE-BEGIN label-verify
		// TODO(excise): level 2; the last GPU label write, verified after feedback.
		u32 m_diag_label_address = 0;
		u32 m_diag_label_value = 0;
		// EXCISE-END label-verify
		u32 m_slot = 0;
		// Bumped by allocate_slot() when a slot has to take fresh argument tables.
		// See table_generation().
		u32 m_table_generation = 0;
		MTL4::CommandEncoder* m_encoder = nullptr;
		u32 m_encoder_generation = 0;
		u32 m_pass_serial = 0;
		MTL4::ComputeCommandEncoder* m_compute_encoder = nullptr;

		// The segment's pass graph and the pass that will open next.  The
		// pointer is only valid for the duration of open_pass(); close_encoder()
		// consumes it and resets it.
		pass_graph m_pass_graph;
		const pass_graph::pass_use* m_pending_next_pass = nullptr;
		MTL4::RenderCommandEncoder* m_pass_encoder = nullptr;
		void apply_store_plan(MTL4::RenderCommandEncoder* encoder, const pass_graph::store_plan& plan,
			const pass_graph::pass_use& pass);
		// Read the attachment set back from a descriptor.  Internal passes
		// (resolve, conversion, present) build their own descriptors, so this is
		// what lets the graph record every render pass, not only the framebuffer's.
		static pass_graph::pass_use describe_pass(const MTL4::RenderPassDescriptor* descriptor);

		// The encoder-end barrier is the correctness backstop.  The producer
		// side is the stages this encoder wrote, and the consumer side stays
		// StageAll: narrowing the producer side alone is always safe, narrowing
		// the consumer side is only safe once the successor is known.
		MTL::Stages m_encoder_writes = MTL::StageAll;
		// The stages this encoder actually received work for.  A render pass
		// with no draw, or a compute encoder that only carried a barrier, has no
		// work for its declared stages, and Metal then drops the boundary barrier
		// for those stages.  The producer set is carried to the next real consumer.
		MTL::Stages m_encoder_used = 0;
		MTL::Stages m_carried_producers = 0;

		// The copy write set of the open compute encoder (open_copy_encoder).
		static constexpr usz copy_write_capacity = 64;
		std::array<copy_write, copy_write_capacity> m_copy_writes{};
		usz m_copy_write_count = 0;
		bool m_copy_writes_overflow = false;
		std::array<copy_write, copy_write_capacity> m_copy_reads{};
		usz m_copy_read_count = 0;
		bool m_copy_reads_overflow = false;

		// The pass carries a debug group when the diagnostics overlay is on, so
		// a GPU capture or the Xcode pass viewer names the RSX pass.
		bool m_debug_group_open = false;

		// EXCISE-BEGIN encoder-provenance-state
		// TODO(excise): level 1; see encoder_stamp().  The stamp counts every
		// transition; the ring keeps the recent ones, so the history is bounded
		// whether or not it is ever printed.
		enum class encoder_event : u32
		{
			begin_frame, open_pass, open_compute, close_encoder,
			reenter_slot, allocate_slot, release_slot, submit, readback,
		};

		struct encoder_event_record
		{
			u32 stamp = 0;
			encoder_event event = encoder_event::begin_frame;
			MTL4::CommandEncoder* encoder = nullptr;
			void* caller = nullptr;
			u32 slot = 0;
		};

		static constexpr u32 encoder_event_capacity = 24;
		encoder_event_record m_encoder_events[encoder_event_capacity] = {};
		u32 m_encoder_event_count = 0;
		u32 m_encoder_stamp = 0;

		// The jump table in the class body needs both types.
		static const char* encoder_event_name(encoder_event event);

		// A transition.  The caller is the return address of the transition's site,
		// which is what identifies the path that ended an encoder.  The ring is only
		// written when the probe asked for it; the stamp always advances.
		void note_encoder_event(encoder_event event, MTL4::CommandEncoder* encoder, void* caller);
		// EXCISE-END encoder-provenance-state

		// EXCISE-BEGIN encoder-watch-state
		// TODO(excise): level 1; see watch_encoder().
		static constexpr u32 encoder_watch_depth = 24;
		MTL4::CommandEncoder* m_watched_encoder = nullptr;
		u64 m_watched_draw = 0;
		u32 m_watch_reports = 0;
		u32 m_watch_depth = 0;
		void* m_watch_stack[encoder_watch_depth] = {};
		// EXCISE-END encoder-watch-state

		// Set when the slot could not be recycled: every commit of the slot is
		// abandoned and the slot holds fresh objects.  The next command uses them
		// instead of waiting for a completion that will never arrive.
		// The loss state lives in device_lifecycle; this recorder keeps no
		// second latch, only the device's published view (m_lost).
		// The device's own loss flag, so check_device_status() sees the same state.
		std::atomic<bool>* m_lost = nullptr; // Feedback blocks capture this owner, not `this`.
		// The device's loss lifecycle, beside the flag it mirrors (review VI 7.3).
		device_lifecycle* m_lifecycle = nullptr;
		std::shared_ptr<feedback_owner> m_feedback;
		MTL::Drawable* m_drawable = nullptr;
	};
}

#endif // RSX_ENABLE_METAL4
