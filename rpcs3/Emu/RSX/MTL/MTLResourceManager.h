#pragma once

#include "MTLDevice.h"

#include <mutex>

#ifdef RSX_ENABLE_METAL4

#include <array>
#include <functional>
#include <map>
#include <span>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace mtl
{
	// The pool sizes follow the heap suballocator's measured working set.
	constexpr u64 shared_block_size = 32u * 1024u * 1024u;
	constexpr u64 private_block_size = 128u * 1024u * 1024u;

	class residency_manager;

	// The import block covering [address, address+size): the base rounded down
	// to the granularity and the end rounded up, clamped to the guest space.
	// The end stays 64-bit until clamped, so a mapping at the top of the 4 GiB
	// space cannot wrap to a negative length.  Returns {base, length}.
	inline std::pair<u32, u32> guest_import_range(u32 address, u64 size, u32 granularity, u64 space)
	{
		const u32 base = address & ~(granularity - 1);
		const u64 end = std::min<u64>((static_cast<u64>(address) + size + granularity - 1) & ~static_cast<u64>(granularity - 1), space);
		return { base, static_cast<u32>(end - base) };
	}

	// One placement heap class and its free list.  A sub-allocation is
	// an offset into a heap.  A heap never moves, so the offset stays valid for the
	// life of the allocation.
	class heap_pool
	{
	public:
		void init(MTL::Device* raw_device, MTL::StorageMode storage, u64 block_size, const device* owner = nullptr);
		void shutdown();

		// Called when the working-set cap refuses a heap, so the owner can run
		// one forced eviction at the next pass boundary and retry.
		void set_refusal_callback(std::function<void()> callback);

		// The pool publishes every heap it creates to the persistent residency set.
		// A heap outlives all of its sub-allocations, so heap residency covers each
		// of them for its whole life.
		void set_residency(residency_manager* residency);

		// Return the heap that holds the span, or nullptr when the pool cannot grow.
		// The block index names the allocations's span list, so the release does not
		// have to search the pool for the heap.
		MTL::Heap* allocate(u64 size, u64 alignment, u64& offset, u32& block_index);
		void free(u32 block_index, u64 offset, u64 size);

		// Release the dedicated heaps that became empty.  Called at a point where
		// the GPU can no longer reference them.
		void garbage_collect();

		// The renderer's frame serial, so a pooled block empty for long enough
		// can be released.  Called once per frame on the RSX thread.
		void set_frame(u64 frame) { m_frame = frame; }

		// Live bytes in this pool: heap capacity minus free spans, over the
		// heaps that exist.  Released pooled blocks and retired dedicated
		// heaps contribute nothing, so the metric falls when a trim frees
		// spans even though their reservations are still committed.
		u64 live_span_bytes() const;

		// One heap's live bytes from its capacity and free spans.  Alignment
		// gaps the suballocator skipped count as live, which is the safe
		// direction for a pressure metric.
		static u64 live_span_of(u64 capacity, std::span<const std::pair<u64, u64>> free_spans)
		{
			u64 free_bytes = 0;

			for (const auto& span : free_spans)
			{
				free_bytes += span.second;
			}

			return capacity > free_bytes ? capacity - free_bytes : 0;
		}

	private:
		struct block
		{
			MTL::Heap* heap = nullptr;
			// (offset, size) spans, offset-sorted.
			std::vector<std::pair<u64, u64>> free_spans;
			// A dedicated heap holds exactly one span, so it can be retired as soon
			// as that span is free; a pooled block always stays.
			bool dedicated = false;
			// The driver may round a dedicated heap's size.  The empty test
			// compares against the size that was requested, not heap->size(), or a
			// rounded heap never retires and its span joins the first-fit scan.
			u64 requested_size = 0;
			// The largest free span in this block.  A request larger than
			// this cannot fit, so the scan skips the block without walking every
			// span.  Kept exact on free (a freed span can only grow the maximum)
			// and recomputed after an allocation consumes part of the best span.
			u64 largest_free = 0;
			// The frame at which this pooled block became completely free.
			// Zero means it is not empty.  A block empty for 120 frames is released
			// so the heap reservation (and currentAllocatedSize) can fall.
			u64 empty_since = 0;
		};

		MTL::Heap* create_heap(u64 size);

		MTL::Device* m_device = nullptr;
		const device* m_owner_device = nullptr;
		std::function<void()> m_on_refused;
		MTL::StorageMode m_storage = MTL::StorageModeShared;
		u64 m_block_size = 0;
		std::vector<block> m_blocks;
		std::vector<MTL::Heap*> m_empty_heaps;
		residency_manager* m_residency = nullptr;
		u64 m_frame = 0;
	};

	// Explicit residency.  A Metal 4 command buffer holds no strong
	// reference to its resources, so every reachable allocation must be resident in
	// a set that was committed and attached to the queue before the commit.
	//
	// Residency here follows resource lifetime, not frame lifetime.  The backend's
	// resources are all cache-owned and outlive the frame that creates them, and a
	// set that drops an allocation which is still reachable leaves the GPU reading
	// zeros in silence.  Every heap and every direct allocation is
	// therefore made persistent at creation and removed only when it is released.
	class residency_manager
	{
	public:
		void init(MTL::Device* device, MTL4::CommandQueue* queue);
		void shutdown();

		// A second queue (the present side's) that reaches the same allocations
		// needs the same set attached, or its commits can see evicted heaps.
		void attach(MTL4::CommandQueue* queue);

		// The present queue carries this set as well as the layer's drawable
		// set.  Metal has no query for the sets a queue holds, so the attachment is
		// tracked here and the renderer asserts it rather than trusting the call
		// order (a later change that moves the attach would otherwise be silent).
		bool attached_to(const MTL4::CommandQueue* queue) const;

		// A replaced queue inherits the set, so the heaps that were resident
		// on the old queue stay resident on the new one.  The dead queue is detached
		// first: it will never submit again, and a set attached to it is a leak.
		void replace_queue(MTL4::CommandQueue* old_queue, MTL4::CommandQueue* new_queue);

		void make_persistent(MTL::Allocation* allocation);
		// Publish what make_persistent added since the last commit.  The additions
		// are batched, and the flush runs before a command buffer is committed, so
		// nothing the buffer references reaches the GPU unpublished.
		void flush();
		// Drop one allocation from the set when its owner is released.  A set that
		// keeps an allocation forever retains a heap span that a later allocation
		// can reuse.
		void remove(MTL::Allocation* allocation);
		bool is_persistent(MTL::Allocation* allocation) const;

	private:
		MTL::Device* m_device = nullptr;
		MTL4::CommandQueue* m_queue = nullptr;
		MTL::ResidencySet* m_persistent = nullptr;
		std::vector<MTL4::CommandQueue*> m_extra_queues;
		std::unordered_set<MTL::Allocation*> m_published;
		// Removals wait for the next flush so a frame's releases are one commit,
		// not one per allocation.  The set retains what it names, so the
		// owner can be released before the removal reaches it.
		std::vector<MTL::Allocation*> m_removals;
		bool m_dirty = false;
		// A set that was committed but never requested leaves its heaps out
		// of residency until something else requests it.  Request after each commit
		// that added allocations.
		bool m_request_pending = false;
	};

	class resource_manager;

	// Window bridges the guest mapping thread to the live resource layer.  The
	// owner is set by on_init and cleared before the layer is destroyed, so a late
	// notification cannot reach a freed manager.
	void set_guest_mapping_owner(resource_manager* owner);
	void note_guest_mapping_range(u32 address, u32 size);

	// The resource layer.  A buffer or a texture is
	// sub-allocated from the placement heap for its storage class.  Guest memory is
	// never a texture source, so surfaces and textures are copies.
	class resource_manager
	{
	public:
		// `queue` is the queue the resources are committed on.  The present side has
		// its own, so its residency set must be attached to that queue.
		// `present_profile` sizes the pools for the present thread: its
		// allocations are overlay buffers and flip snapshots, so 8 MB blocks
		// replace the draw path's 32/128 MB reservations.  Sharing the draw
		// pools instead would put two threads into one suballocator.
		void init(const device& dev, u32 frame_count, MTL4::CommandQueue* queue = nullptr, bool present_profile = false);
		void shutdown();

		// True once since the last call when the working-set cap refused an
		// allocation.  The present boundary consumes it to run one forced
		// eviction (never mid-encoder) so the allocation can retry.
		bool take_allocation_refused();

		// Attach this manager's residency set to another queue.
		void attach_residency(MTL4::CommandQueue* queue);

		// Whether the set is attached to `queue`.
		bool residency_attached_to(const MTL4::CommandQueue* queue) const
		{
			return m_residency.attached_to(queue);
		}

		// Move the persistent residency set onto a replacement queue.
		void replace_residency_queue(MTL4::CommandQueue* old_queue, MTL4::CommandQueue* new_queue)
		{
			m_residency.replace_queue(old_queue, new_queue);
		}

		MTL::Buffer* new_buffer(u64 length, MTL::StorageMode storage);
		MTL::Texture* new_texture(MTL::TextureDescriptor* descriptor, MTL::StorageMode storage);

		// The heap span a texture with this descriptor will occupy, without
		// allocating it.  Pool accounting uses it so the byte cap counts the
		// driver's own size (tile padding, compressed blocks, mip tails)
		// instead of a per-pixel guess that is wrong in both directions.
		u64 texture_bytes(MTL::TextureDescriptor* descriptor) const
		{
			return m_device ? m_device->heapTextureSizeAndAlign(descriptor).size : 0;
		}

		// Retirements since the renderer last drained them.  The ring used to
		// be process-global, shared by the draw and present managers; it is per
		// manager now, because a view retired by the present side was never sampled
		// by a draw unit.  Both ends of a ring run on their manager's thread.
		static constexpr u32 retired_view_capacity = 64;
		std::array<std::atomic<u64>, retired_view_capacity> retired_view_ids{};
		std::atomic<u32> retired_view_count{0};
		std::atomic<bool> retired_view_overflow{false};

		// The id source is per manager too, so nothing about a manager's
		// handles is shared with the other one.
		u64 next_view_id() { return m_view_serial.fetch_add(1, std::memory_order_relaxed) + 1; }

		// A transient attachment that lives only in the tile of the render pass
		// that uses it.  Metal gives a memoryless image no heap
		// span and no backing store, so it must be created directly rather than
		// sub-allocated, and it cannot be read, resolved, or copied.  The caller
		// owns the image and returns it through `defer_release`.
		MTL::Texture* new_transient_texture(MTL::TextureDescriptor* descriptor);

		// The pool-size multiplier for the owning device's memory tier.
		u32 memory_tier_multiplier() const { return m_owner_device ? m_owner_device->memory_tier_multiplier() : 1; }

		// The one no-copy buffer over the guest block.  A guest address
		// is the offset into it, so a load needs no staging copy.
		MTL::Buffer* guest_buffer() const { return m_guest; }

		// Window.  The application-lifetime import keeps the physical page that
		// existed when it was made, so a guest range that is mapped later (shm-backed
		// 64 KB / 1 MB areas, mmapper shared memory) needs its own no-copy import.
		// `note_guest_mapping` only queues the range, so it is safe on the guest's
		// mapping thread; the import is created on the RSX thread by the next
		// resolution.  A range no import covers resolves to the window, exactly as
		// before, so the common path is unchanged.
		void note_guest_mapping(u32 address, u32 size);

		// The buffer backing `[address, address + length)`, with `offset` relative to
		// it.  A block import is used only when it covers the whole range; a partial
		// cover would read the wrong physical pages past its end.
		MTL::Buffer* guest_buffer_for(u32 address, u64 length, u32& offset);

		// A CPU pointer into the same backing for the surface decoders, or null when
		// the range is not inside the window.
		const u8* guest_contents_for(u32 address, u64 length);

		// A label is the only GPU write into guest memory.  A no-copy import is
		// fixed at creation, so a page the CPU maps after the application-lifetime
		// import keeps the GPU on the old physical page.  A label page gets
		// its own import, created after the page exists and cached for the process;
		// the RSX reports and device blocks are mapped once.  Null means the address
		// is not inside the guest window.
		MTL::Buffer* label_buffer(u32 address, u32& offset);

		// The host sample count for a guest AA mode.  Metal's support is per device,
		// and a count the device rejects cannot be replaced by a different one:
		// the resolve mosaic and the native pitch are laid out from the guest
		// samples_x/samples_y, so 2x folded up to 4x would write four samples into
		// a two-cell mosaic.  Such a surface therefore renders at 1x and the
		// caller reports the lost antialiasing once.
		u8 supported_sample_count(u8 count) const;

		// A DXT texture is BC on a device that supports it and expanded BGRA8 on a
		// device that does not.  The uploader and the format table must agree, or the
		// texture descriptor names a format the device cannot allocate.
		bool supports_bc_texture_compression() const { return m_supports_bc; }

		void make_persistent(MTL::Allocation* allocation);

		// Publish the allocations whose make_persistent has not reached the set yet.
		void flush_residency();

		// The frame that is recording.  The serial is only an age for the trim
		// policy; it is not a lifetime gate.
		void on_frame_begin(u32 index);
		void on_commit_complete(u64 signaled_value);

		// The frame clock.  A surface is stamped with the commit values its last
		// use can still be referenced by, so the trim age and the lifetime gate are
		// separate quantities.
		u64 frame_serial() const { return m_frame_serial; }

		// One completion timeline per queue.  The RSX recorder owns the first
		// event and the present recorder the second; each commit takes the next
		// value and the queue signals it when that commit's work has run.  A
		// surface or a deferred release stamped with a value is safe once the
		// matching event has reached it.
		void set_rsx_event(MTL::SharedEvent* event) { m_rsx_event = event; }
		u64 open_commit_value() const { return m_open_commit_value; }
		bool rsx_complete(u64 value) const;
		bool present_complete(u64 value) const;
		u64 present_value() const { return load_external_fence().value; }

		// Deferred release.  A Metal 4 command buffer holds no strong
		// reference, so an object must survive until every commit that can reference
		// it has signalled.  The release is stamped with the value of the commit
		// that is recording and freed when the completion timeline reaches it.
		// There is no slot list and no second rule: an object retired while no
		// commit is open cannot be named by one that was already recorded, so it is
		// freed at once.
		//
		// An object another queue reads may also name that queue's event and
		// the value its last use will signal.  The release then waits for both
		// timelines, which is the single cross-queue lifetime mechanism.
		void defer_release(MTL::Allocation* allocation, MTL::SharedEvent* event = nullptr, u64 event_value = 0);

		// A snapshot the present queue samples must survive the present
		// timeline as well as the RSX one.  Only these releases take the present
		// gate; a surface, a ring block or a retired view does not.  The gate
		// is the shared hold: the reading composition's value is unknown when
		// the release is made, so the object retires once no hold is
		// outstanding and the settled fence has been signalled.
		void defer_release_present(MTL::Allocation* allocation);

		// The value the commit that is recording will signal.  Zero means the
		// recorder has not opened a frame, so nothing in flight can reference an
		// object created now.
		void set_open_commit_value(u64 value) { m_open_commit_value = value; }

		// A second fence for objects the present queue reads.  The RSX timeline
		// alone cannot say when the present queue has finished a composition, and a
		// release collected by an RSX commit that does not write the object would
		// otherwise free it under the composition.
		//
		// `hold_external` marks the hand-over before the request is queued, so no
		// release slips out between the queue push and the composition's commit.
		// `settle_external` installs the present timeline value the composition
		// signals; collection resumes only once both that event and the RSX
		// timeline have reached their values.  A dropped request abandons its hold
		// without a value, because nothing reads its resources.
		void hold_external();
		void settle_external(MTL::SharedEvent* event, u64 value);
		void abandon_external();
		bool external_fence_ready() const;

		// Drop the present timeline once the present recorder has drained.  The
		// event belongs to that recorder and is released with it, so a later
		// collect must not read it.
		void clear_external_fence()
		{
			store_external_fence(nullptr, 0);
		}

		// Release every queued object whose stamp the completion timeline has
		// reached.  Called by the recorder after a commit and at a frame begin.
		// A present-gated entry additionally waits for the shared hold to
		// clear and the settled present fence to be signalled.
		void collect_releases(u64 signaled_value);

		void garbage_collect();

		// Live span bytes across both pools: dedicated heaps included, the
		// no-copy guest window (never pooled) excluded.  This is the number
		// a trim can actually move, unlike the driver total that also counts
		// idle heap reservations.
		u64 live_span_bytes() const { return m_shared.live_span_bytes() + m_private.live_span_bytes(); }

	private:
		// The external fence. The event and its value are one tuple.  Storing
		// them as two atomics let a reader pair the new event with the old value,
		// which can report a fence reached before the composition has finished.  A
		// seqlock keeps the pair consistent: the odd sequence marks a write in
		// progress and the reader retries on a changed sequence.
		struct external_fence
		{
			MTL::SharedEvent* event = nullptr;
			u64 value = 0;
		};

		external_fence load_external_fence() const;
		void store_external_fence(MTL::SharedEvent* event, u64 value);

		std::atomic<u32> m_external_holds{0};
		std::atomic<u32> m_external_sequence{0};
		MTL::SharedEvent* m_external_event = nullptr;
		u64 m_external_value = 0;

		// Ids are only unique within one manager.
		std::atomic<u64> m_view_serial{0};

		// The heap span of one allocation, so a release returns it to its pool.  The
		// block index is the pool's own list entry, which outlives the allocation.
		struct allocation_span
		{
			heap_pool* pool = nullptr;
			u32 block = 0;
			u64 offset = 0;
			u64 size = 0;
		};

		void track(MTL::Allocation* allocation, heap_pool& pool, u32 block, u64 offset, u64 size);
		// Return the span to its pool, drop the residency entry and release the
		// object.  The one place a diagnostic or retired allocation leaves.
		void retire(MTL::Allocation* allocation);
		void check_residency(MTL::Heap* heap);

		MTL::Device* m_device = nullptr;
		const device* m_owner_device = nullptr;
		std::atomic<bool> m_allocation_refused{false};
		MTL::Buffer* m_guest = nullptr;
		bool m_supports_bc = true;
		residency_manager m_residency;
		heap_pool m_shared;
		heap_pool m_private;
		// One import per guest page that carries a label write (label_buffer).
		struct label_page
		{
			u32 base = 0;
			MTL::Buffer* buffer = nullptr;
		};
		std::vector<label_page> m_label_pages;

		// Window: a guest range that was mapped after the window import, and the
		// no-copy import that now backs it.  Created lazily on the RSX thread because
		// the mapping notification runs on a guest thread and the residency set is
		// RSX-thread state.
		struct guest_block
		{
			u32 base = 0;
			u32 size = 0;
			MTL::Buffer* buffer = nullptr;
			// The use stamp for the LRU eviction when the import cap is
			// reached.  Insertion order is not use order: a long-lived mesh block
			// can be read every frame while a one-shot block inserted later is
			// already dead.
			u64 last_used = 0;
		};
		std::mutex m_mapping_lock;
		std::vector<std::pair<u32, u32>> m_pending_mappings;
		std::vector<guest_block> m_guest_blocks;
		// Page (4 KB) -> index into m_guest_blocks.  Resolution runs for every
		// DMA buffer and every label write, and a linear scan of up to 1024
		// imports is not a lookup.  The vector keeps ownership and the LRU
		// stamps; this index only accelerates the common case.
		std::unordered_map<u32, u32> m_guest_pages;
		u64 m_guest_use_clock = 0;
		void process_pending_mappings();
		void rebuild_guest_pages();
		void index_guest_block(u32 index);
		// The import covering `address` for `length` bytes, or null.  Updates the
		// block's LRU stamp on a hit.
		guest_block* find_guest_block(u32 address, u64 length);
		// (length, options) -> heapBufferSizeAndAlign, which is a driver call on the
		// allocation path but depends only on these two values.
		std::map<std::pair<u64, u64>, MTL::SizeAndAlign> m_buffer_size_align;
		std::unordered_map<MTL::Allocation*, allocation_span> m_spans;

		// The commit-value queue.  Each entry names the completion value the
		// object was last visible to, and, when it crosses queues, the second
		// event/value that must also be reached.
		struct pending_release
		{
			u64 value = 0;
			MTL::Allocation* allocation = nullptr;
			MTL::SharedEvent* event = nullptr;
			u64 event_value = 0;
			bool external = false;
		};
		std::vector<pending_release> m_pending_releases;
		u64 m_open_commit_value = 0;
		// The RSX completion event and the last value observed on it.  The event is
		// the live answer; the cached value lets the contract be tested without a
		// device and keeps a release collectable after the recorder has gone.
		MTL::SharedEvent* m_rsx_event = nullptr;
		u64 m_rsx_signaled = 0;
		// One monotonic serial per recorded frame.  Only the trim age reads it.
		u64 m_frame_serial = 0;
	};

	// A private placement heap holds GPU-only resources; a shared one holds the
	// resources the CPU writes.
	MTL::ResourceOptions storage_options(MTL::StorageMode storage);
}

#endif // RSX_ENABLE_METAL4
