#include "MTLResourceManager.h"
#include "MTLInstrumentation.h"
#include "MTLStats.h"

#ifdef RSX_ENABLE_METAL4

#include "Emu/Memory/vm.h"
#include "util/logs.hpp"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <thread>
#include <vector>

namespace mtl
{
	// The owner is swapped under a lock and the call happens under the same lock,
	// so a notification that races with shutdown cannot reach a manager that is
	// being destroyed.  The call only queues a range, so the lock is not held
	// across real work.
	static std::mutex g_guest_mapping_mutex;
	static resource_manager* g_guest_mapping_owner = nullptr;

	void set_guest_mapping_owner(resource_manager* owner)
	{
		std::lock_guard lock(g_guest_mapping_mutex);
		g_guest_mapping_owner = owner;
	}

	void note_guest_mapping_range(u32 address, u32 size)
	{
		std::lock_guard lock(g_guest_mapping_mutex);

		if (g_guest_mapping_owner)
		{
			g_guest_mapping_owner->note_guest_mapping(address, size);
		}
	}

	MTL::ResourceOptions storage_options(MTL::StorageMode storage)
	{
		return storage == MTL::StorageModePrivate ? MTL::ResourceStorageModePrivate : MTL::ResourceStorageModeShared;
	}

	void heap_pool::init(MTL::Device* raw_device, MTL::StorageMode storage, u64 block_size, const device* owner)
	{
		m_device = raw_device;
		m_owner_device = owner;
		m_storage = storage;
		m_block_size = block_size;
	}

	void heap_pool::set_refusal_callback(std::function<void()> callback)
	{
		m_on_refused = std::move(callback);
	}

	void heap_pool::shutdown()
	{
		garbage_collect();

		for (const block& entry : m_blocks)
		{
			if (entry.heap)
			{
				entry.heap->release();
			}
		}

		m_blocks.clear();
		m_device = nullptr;
	}

	u64 heap_pool::live_span_bytes() const
	{
		u64 live = 0;

		for (const block& entry : m_blocks)
		{
			if (entry.heap)
			{
				live += live_span_of(entry.heap->size(), entry.free_spans);
			}
		}

		return live;
	}

	void heap_pool::garbage_collect()
	{
		// Release a pooled block that has been completely free for 120 frames.
		// It is a reservation, not live data, so releasing it is what lets the
		// device's allocated size fall after a scene change.  The block entry stays
		// behind so the block indices already handed out keep naming their span,
		// and a later allocation reuses the entry.
		constexpr u64 idle_release_frames = 120;

		for (block& entry : m_blocks)
		{
			if (entry.dedicated || !entry.heap || !entry.empty_since ||
				m_frame < entry.empty_since + idle_release_frames)
			{
				continue;
			}

			if (m_residency)
			{
				m_residency->remove(entry.heap);
			}

			entry.heap->release();
			entry.heap = nullptr;
			entry.free_spans.clear();
			entry.largest_free = 0;
			entry.empty_since = 0;
		}

		if (m_residency)
		{
			m_residency->flush();
		}

		if (m_empty_heaps.empty())
		{
			return;
		}

		// The removal reaches the set before the object goes, so the set never names
		// a released heap.
		if (m_residency)
		{
			for (MTL::Heap* heap : m_empty_heaps)
			{
				m_residency->remove(heap);
			}

			m_residency->flush();
		}

		for (MTL::Heap* heap : m_empty_heaps)
		{
			heap->release();
		}

		m_empty_heaps.clear();
	}

	void heap_pool::set_residency(residency_manager* residency)
	{
		m_residency = residency;
	}

	MTL::Heap* heap_pool::create_heap(u64 size)
	{
		// Refuse past 95% of the recommended working set.  Sub-allocations
		// inside existing heaps do not grow the committed size and stay allowed;
		// only growing the committed set hits this cap.
		if (m_owner_device && !m_owner_device->can_allocate(size))
		{
			rsx_log.warning("Metal 4: heap of %llu bytes refused, past 95%% of the working set", size);

			if (m_on_refused)
			{
				m_on_refused();
			}

			return nullptr;
		}

		MTL::HeapDescriptor* descriptor = MTL::HeapDescriptor::alloc()->init();
		descriptor->setType(MTL::HeapTypePlacement);
		descriptor->setStorageMode(m_storage);
		// The pass scheduler inserts the barriers, so a heap does not track hazards.
		// TODO(excise): a diagnostic that hands the ordering back to the driver.  A
		// tracked heap delays every access to a sub-allocation until the conflicting
		// access completes, so a run with this on answers one question: is a visual
		// defect a missing edge (the defect goes) or content (the defect stays)?  It
		// changes what the backend emits, so the boot states it.
		descriptor->setHazardTrackingMode(probe::variant("heaps")
			? MTL::HazardTrackingModeTracked
			: MTL::HazardTrackingModeUntracked);
		descriptor->setSize(size);

		MTL::Heap* heap = m_device->newHeap(descriptor);
		descriptor->release();

		// A sub-allocation is reachable only through its heap, so the heap is the
		// unit of residency.  It is released at shutdown, after the set is gone.
		if (heap && m_residency)
		{
			m_residency->make_persistent(heap);
		}

		return heap;
	}

	MTL::Heap* heap_pool::allocate(u64 size, u64 alignment, u64& offset, u32& block_index)
	{
		// A request over half a block gets a dedicated heap, so it cannot
		// fragment the pool.
		if (size * 2 > m_block_size)
		{
			// An empty dedicated heap of the same size class already completed
			// its last user, so reuse it before growing the pool again.
			// The driver may report a rounded size, so a heap up to twice the
			// request is as good as an exact match.
			MTL::Heap* dedicated = nullptr;

			for (auto it = m_empty_heaps.begin(); it != m_empty_heaps.end(); ++it)
			{
				const u64 actual = (*it)->size();

				if (actual >= size && actual <= size * 2)
				{
					dedicated = *it;
					m_empty_heaps.erase(it);
					break;
				}
			}

			if (!dedicated)
			{
				dedicated = create_heap(size);
			}

			if (!dedicated)
			{
				return nullptr;
			}

			offset = 0;

			// A retired dedicated heap leaves its entry behind so the block indices
			// already handed out stay valid; the entry is reused here.
			for (usz index = 0; index < m_blocks.size(); ++index)
			{
				block& entry = m_blocks[index];

				if (!entry.heap && entry.dedicated)
				{
					entry.heap = dedicated;
					entry.free_spans.clear();
					entry.largest_free = 0;
					entry.requested_size = size;
					block_index = static_cast<u32>(index);
					return dedicated;
				}
			}

			block_index = static_cast<u32>(m_blocks.size());
			block& created = m_blocks.emplace_back();
			created.heap = dedicated;
			created.dedicated = true;
			created.requested_size = size;
			return dedicated;
		}

		for (usz index = 0; index < m_blocks.size(); ++index)
		{
			block& entry = m_blocks[index];

			// A block whose largest free span cannot hold the request cannot
			// satisfy it, so the span walk is skipped.
			if (!entry.heap || entry.largest_free < size + alignment)
			{
				continue;
			}

			for (auto span = entry.free_spans.begin(); span != entry.free_spans.end(); ++span)
			{
				const u64 aligned = (span->first + alignment - 1) & ~(alignment - 1);
				const u64 padding = aligned - span->first;
				if (span->second < padding + size)
				{
					continue;
				}

				const u64 remaining = span->second - padding - size;

				if (padding > 0)
				{
					span->second = padding;

					// A request that ends exactly at the span's end leaves no
					// tail.  Inserting a zero-length span made every such allocation
					// add an entry the scan then had to skip.
					if (remaining > 0)
					{
						entry.free_spans.insert(span + 1, { aligned + size, remaining });
					}
				}
				else if (remaining > 0)
				{
					span->first = aligned + size;
					span->second = remaining;
				}
				else
				{
					entry.free_spans.erase(span);
				}

				offset = aligned;
				block_index = static_cast<u32>(index);
				entry.empty_since = 0;

				// The best span may have shrunk.  Recompute the block's
				// maximum so the skip above stays exact.
				u64 largest = 0;
				for (const auto& remaining_span : entry.free_spans)
				{
					largest = std::max(largest, remaining_span.second);
				}
				entry.largest_free = largest;

				return entry.heap;
			}
		}

		MTL::Heap* heap = create_heap(m_block_size);
		if (!heap)
		{
			return nullptr;
		}

		// Offset zero is aligned, and the request is at most half a block.  A
		// pooled entry a previous idle release emptied is reused so the block
		// table does not grow without bound.
		block* reused = nullptr;

		for (block& entry : m_blocks)
		{
			if (!entry.heap && !entry.dedicated)
			{
				reused = &entry;
				break;
			}
		}

		block& entry = reused ? *reused : m_blocks.emplace_back();
		block_index = static_cast<u32>(reused ? static_cast<usz>(reused - m_blocks.data()) : m_blocks.size() - 1);
		entry.heap = heap;
		entry.dedicated = false;
		entry.requested_size = 0;
		entry.empty_since = 0;

		// The pooled path only takes requests up to half a block, so the
		// tail is never empty; the guard keeps a future change to that rule from
		// reintroducing a zero-length span.
		if (m_block_size > size)
		{
			entry.free_spans.push_back({ size, m_block_size - size });
			entry.largest_free = m_block_size - size;
		}

		offset = 0;
		return heap;
	}

	void heap_pool::free(u32 block_index, u64 offset, u64 size)
	{
		// The index is the one the allocation recorded.  A block is only dropped at
		// shutdown, so it still names the same heap.
		if (static_cast<usz>(block_index) >= m_blocks.size())
		{
			return;
		}

		block& entry = m_blocks[block_index];

		if (!entry.heap)
		{
			// The dedicated heap has already been retired.
			return;
		}

		std::vector<std::pair<u64, u64>>& spans = entry.free_spans;
		const auto at = std::lower_bound(spans.begin(), spans.end(), offset,
			[](const std::pair<u64, u64>& span, u64 value) { return span.first < value; });

		auto span = spans.insert(at, { offset, size });

		// Join the next span, then the previous one.
		if (span + 1 != spans.end() && span->first + span->second == (span + 1)->first)
		{
			span->second += (span + 1)->second;
			spans.erase(span + 1);
		}

		if (span != spans.begin())
		{
			auto previous = span - 1;
			if (previous->first + previous->second == span->first)
			{
				previous->second += span->second;
				spans.erase(span);
			}
		}

		// A freed span can only raise the block's maximum free span.
		u64 largest = entry.largest_free;
		for (const auto& candidate : spans)
		{
			largest = std::max(largest, candidate.second);
		}
		entry.largest_free = largest;

		// A pooled block that is now one whole free span has been empty since
		// this frame, and is released after the grace period.
		if (!entry.dedicated)
		{
			entry.empty_since = (entry.largest_free >= m_block_size) ? m_frame : 0;
		}

		// A dedicated heap holds one span, so a free that returns the whole heap
		// leaves it empty.  It is retired once the ring reaches a safe point; the
		// entry stays behind so the block indices already handed out keep naming
		// their heap.
		// Compare the span against the request that created the heap.  A
		// driver that rounds heap->size() up would otherwise leave the heap live
		// forever.
		const u64 expected = entry.requested_size ? entry.requested_size : entry.heap->size();

		if (entry.dedicated && spans.size() == 1 && spans[0].first == 0 && spans[0].second == expected)
		{
			m_empty_heaps.push_back(entry.heap);
			entry.heap = nullptr;
			spans.clear();
			entry.largest_free = 0;
		}
	}

	namespace
	{
		MTL::ResidencySet* create_residency_set(MTL::Device* device, u32 capacity)
		{
			MTL::ResidencySetDescriptor* descriptor = MTL::ResidencySetDescriptor::alloc()->init();
			descriptor->setInitialCapacity(capacity);

			MTL::ResidencySet* set = device->newResidencySet(descriptor, nullptr);
			descriptor->release();
			return set;
		}
	}

	void residency_manager::init(MTL::Device* device, MTL4::CommandQueue* queue)
	{
		m_device = device;
		m_queue = queue;

		// The set is attached before any heap exists, so no allocation can become
		// reachable before the set that covers it.
		m_persistent = create_residency_set(device, 256);
		m_queue->addResidencySet(m_persistent);
	}

	void residency_manager::attach(MTL4::CommandQueue* queue)
	{
		if (!queue || !m_persistent || queue == m_queue)
		{
			return;
		}

		for (const MTL4::CommandQueue* attached : m_extra_queues)
		{
			if (attached == queue)
			{
				return;
			}
		}

		queue->addResidencySet(m_persistent);
		m_extra_queues.push_back(queue);
	}

	bool residency_manager::attached_to(const MTL4::CommandQueue* queue) const
	{
		if (!queue)
		{
			return false;
		}

		if (queue == m_queue)
		{
			return true;
		}

		return std::find(m_extra_queues.begin(), m_extra_queues.end(), queue) != m_extra_queues.end();
	}

	void residency_manager::replace_queue(MTL4::CommandQueue* old_queue, MTL4::CommandQueue* new_queue)
	{
		if (!new_queue || !m_persistent || !old_queue || old_queue == new_queue)
		{
			return;
		}

		if (m_queue == old_queue)
		{
			m_queue = new_queue;
		}
		else
		{
			const auto found = std::find(m_extra_queues.begin(), m_extra_queues.end(), old_queue);

			if (found == m_extra_queues.end())
			{
				return;
			}

			*found = new_queue;
		}

		old_queue->removeResidencySet(m_persistent);
		new_queue->addResidencySet(m_persistent);

		// The set's contents are unchanged; only the queue that carries it moved.
		m_request_pending = true;
	}

	void residency_manager::shutdown()
	{
		if (!m_queue)
		{
			return;
		}

		if (m_persistent)
		{
			// The set goes before its allocations are released.
			for (MTL4::CommandQueue* queue : m_extra_queues)
			{
				queue->removeResidencySet(m_persistent);
			}

			m_extra_queues.clear();
			m_queue->removeResidencySet(m_persistent);
			m_persistent->release();
			m_persistent = nullptr;
		}

		m_published.clear();
		m_dirty = false;
		m_device = nullptr;
		m_queue = nullptr;
	}

	void residency_manager::make_persistent(MTL::Allocation* allocation)
	{
		if (!allocation || !m_persistent)
		{
			return;
		}

		// A removal queued for this pointer would evict the allocation that
		// is being re-added, and a GPU write through the new owner would then be
		// dropped.  The address is live again, so cancel the pending removal.
		std::erase(m_removals, allocation);

		// The commit is deferred: a run of heap creations is one driver call, and the
		// flush before the next command buffer commit publishes them all.
		m_persistent->addAllocation(allocation);
		m_published.insert(allocation);
		m_dirty = true;
		m_request_pending = true;
	}

	void residency_manager::flush()
	{
		if (!m_persistent || (!m_dirty && m_removals.empty()))
		{
			return;
		}

		// Additions and removals travel in one commit, so a frame that releases a
		// heap and allocates another costs one driver call.
		for (MTL::Allocation* allocation : m_removals)
		{
			m_persistent->removeAllocation(allocation);
		}

		m_removals.clear();
		m_persistent->commit();
		m_dirty = false;

		// Commit only stages the change; requestResidency is what makes the
		// driver account for it.  KosmicKrisp requests on every submit for this
		// reason.  A set with no new allocations keeps its existing residency.
		if (m_request_pending)
		{
			m_persistent->requestResidency();
			m_request_pending = false;
		}
	}

	void residency_manager::remove(MTL::Allocation* allocation)
	{
		if (!allocation || !m_persistent)
		{
			return;
		}

		// Only a published allocation is in the set, and a repeated removal must not
		// touch the set again.
		if (m_published.erase(allocation) == 0)
		{
			return;
		}

		// The set retains what it names, so the owner may be released before the
		// removal reaches the set at the next flush.
		m_removals.push_back(allocation);
		m_dirty = true;
	}

	bool residency_manager::is_persistent(MTL::Allocation* allocation) const
	{
		return m_published.count(allocation) != 0;
	}

	void resource_manager::init(const device& dev, u32 /*frame_count*/, MTL4::CommandQueue* queue, bool present_profile)
	{
		m_device = dev.dev();
		m_owner_device = &dev;
		m_guest = dev.window().buffer;
		m_supports_bc = m_device->supportsBCTextureCompression();

		// TODO(excise): level 2; the compression capability decides the DXT path.
		MTL_NOTE(2, "Metal 4: BC texture compression is %s", m_supports_bc ? "available" : "unavailable");

		// The present side's working set is overlays and flip snapshots, so
		// its blocks are a sixteenth of the draw path's private reservation;
		// anything larger than half a block takes a dedicated heap either
		// way, and idle blocks release after the same grace period.
		constexpr u64 present_block_size = 8u * 1024u * 1024u;
		m_shared.init(m_device, MTL::StorageModeShared, present_profile ? present_block_size : shared_block_size, &dev);
		m_private.init(m_device, MTL::StorageModePrivate, present_profile ? present_block_size : private_block_size, &dev);
		m_residency.init(m_device, queue ? queue : dev.queue());

		// Every heap the pools create is published to the persistent set, so heap
		// residency covers each sub-allocation for its whole life.
		m_shared.set_residency(&m_residency);
		m_private.set_residency(&m_residency);

		const auto note_refused = [this] { m_allocation_refused.store(true, std::memory_order_release); };
		m_shared.set_refusal_callback(note_refused);
		m_private.set_refusal_callback(note_refused);

		// The guest window is an application-lifetime resource, and every buffer
		// binding refers to it.
		m_residency.make_persistent(dev.window().buffer);
	}

	bool resource_manager::take_allocation_refused()
	{
		return m_allocation_refused.exchange(false, std::memory_order_acq_rel);
	}

	void resource_manager::attach_residency(MTL4::CommandQueue* queue)
	{
		m_residency.attach(queue);
	}

	void resource_manager::shutdown()
	{
		// Every release made while a commit was open is stamped with that
		// commit and waits for the timeline, which no longer advances at shutdown.
		// The recorder drained before this call, so nothing in flight can still
		// reference these allocations; retire them directly or the heaps are
		// released while placement resources retain them and the whole backend
		// leaks per boot.
		for (const pending_release& entry : m_pending_releases)
		{
			retire(entry.allocation);
		}

		m_pending_releases.clear();
		m_open_commit_value = 0;

		garbage_collect();

		// The label imports leave the residency set before their memory goes.
		for (label_page& page : m_label_pages)
		{
			m_residency.remove(page.buffer);
			page.buffer->release();
		}

		m_label_pages.clear();

		// Window: the per-block imports leave the set the same way.
		for (guest_block& block : m_guest_blocks)
		{
			m_residency.remove(block.buffer);
			block.buffer->release();
		}

		m_guest_blocks.clear();
		m_guest_pages.clear();

		{
			std::lock_guard lock(m_mapping_lock);
			m_pending_mappings.clear();
		}

		m_residency.shutdown();
		m_shared.shutdown();
		m_private.shutdown();
		m_device = nullptr;
	}

	MTL::Buffer* resource_manager::new_buffer(u64 length, MTL::StorageMode storage)
	{
		// TODO(excise): level 1; block timer.
		MTL_PERF_SCOPE(1, "resource/new buffer");
		// TODO(excise): level 2; the buffer lifetime and a coarse size bucket (area G).
		MTL_PROBE_LATCH(2, "resource/buffer created");
		MTL_PROBE_HISTOGRAM(2, "resource buffer size",
			length <= 4096 ? 0 : length <= 65536 ? 1 : length <= 1048576 ? 2 : 3, "buffer size bucket");
		const MTL::ResourceOptions options = storage_options(storage);

		// The answer depends only on the length and the storage options, and the
		// pool asks for the same handful of sizes repeatedly (rings, staging, the
		// per-frame blocks), so the driver call is memoised.
		const auto memo_key = std::pair<u64, u64>(length, static_cast<u64>(options));
		MTL::SizeAndAlign required{};
		const auto memo = m_buffer_size_align.find(memo_key);

		if (memo != m_buffer_size_align.end())
		{
			required = memo->second;
		}
		else
		{
			required = m_device->heapBufferSizeAndAlign(length, options);

			if (m_buffer_size_align.size() < 1024)
			{
				m_buffer_size_align.emplace(memo_key, required);
			}
		}

		heap_pool& pool = (storage == MTL::StorageModePrivate) ? m_private : m_shared;

		u64 offset = 0;
		u32 block = 0;
		MTL::Heap* heap = pool.allocate(required.size, required.align, offset, block);
		if (!heap)
		{
			rsx_log.error("Metal 4: heap growth failed for a %llu byte buffer", length);
			return nullptr;
		}

		MTL::Buffer* buffer = heap->newBuffer(length, options, offset);
		if (!buffer)
		{
			pool.free(block, offset, required.size);
			rsx_log.error("Metal 4: buffer allocation failed for %llu bytes", length);
			return nullptr;
		}

		track(buffer, pool, block, offset, required.size);
#ifndef NDEBUG
		// The invariant is structural, so it belongs to a build that can assert it
		// rather than to the allocation path.
		check_residency(heap);
#endif

		// TODO(excise): level 5; MTL_PROBE_VARIANT=poison.  A shared buffer is CPU
		// reachable, so a never-written allocation is filled here with the word of
		// its own creation index, and the log line carries the word; the GPU-side
		// allocations are filled in the texture cache instead.  A buffer whose
		// supposedly dead region keeps the fill was never written, which is the
		// other half of the unwritten-resource question.
		if (probe::variant("poison") && storage == MTL::StorageModeShared)
		{
			static std::atomic<u32> diagnostic_buffer_index{0};
			const u32 index = diagnostic_buffer_index.fetch_add(1, std::memory_order_relaxed);
			const u32 word = probe::poison_word(index + 1u);

			if (void* bytes = buffer->contents())
			{
				probe::fill_words(bytes, length, word);

				static std::atomic<u32> diagnostic_buffer_logs{0};
				if (diagnostic_buffer_logs.fetch_add(1, std::memory_order_relaxed) < 64)
				{
					MTL_NOTE(2, "Metal 4: poison buffer %u, %llu bytes, word 0x%08x",
						index + 1u, static_cast<unsigned long long>(length), word);
				}
			}
		}
		return buffer;
	}

	MTL::Buffer* resource_manager::label_buffer(u32 address, u32& offset)
	{
		// A block import made after the last mapping notification already covers a
		// remapped page, so it is preferred over the per-page cache.  The label
		// path used to miss this: the page cache could hold an import from
		// before the remap.
		process_pending_mappings();

		if (guest_block* block = find_guest_block(address, sizeof(u32)))
		{
			offset = address - block->base;
			return block->buffer;
		}

		// The host page is the unit of a guest mapping, so it is the unit of the
		// import.  A page re-mapped after this call would keep the GPU on the old
		// physical page, which is why the import is made here, after the page exists,
		// rather than with the application-lifetime window.
		constexpr u32 page_size = 0x10000;
		const u32 base = address & ~(page_size - 1);

		// The label address is guest-driven.  A label in the last page, or in
		// an unmapped page, must fall back to the caller's guest_buffer() path
		// instead of aborting the release build or importing a page that is not
		// committed.
		if (static_cast<u64>(base) + page_size > guest_address_space || !vm::check_addr(address, vm::page_readable, sizeof(u32)))
		{
			rsx_log.error("Metal 4: the label address 0x%x is not a mapped guest page", address);
			return nullptr;
		}

		for (const label_page& page : m_label_pages)
		{
			if (page.base == base)
			{
				offset = address - base;
				return page.buffer;
			}
		}

		MTL::Buffer* buffer = m_device->newBuffer(vm::g_sudo_addr + base, page_size,
			MTL::ResourceStorageModeShared, nullptr);
		if (!buffer)
		{
			rsx_log.error("Metal 4: the label import at 0x%x could not be created", base);
			return nullptr;
		}

		m_residency.make_persistent(buffer);
		m_label_pages.push_back({ base, buffer });
		offset = address - base;
		return buffer;
	}

	void resource_manager::note_guest_mapping(u32 address, u32 size)
	{
		// Runs on the guest's mapping thread.  The import and the residency set are
		// the RSX thread's, so this only queues the range.
		if (!size || address >= guest_address_space)
		{
			return;
		}

		const u64 end = std::min<u64>(static_cast<u64>(address) + size, guest_address_space);
		const u32 length = static_cast<u32>(end - address);

		if (!length)
		{
			return;
		}

		std::lock_guard lock(m_mapping_lock);

		// A range that is already queued carries nothing new: the import that the
		// queue creates covers it.  This keeps a guest that maps the same block
		// twice from rebuilding the import twice.
		for (const auto& [pending_address, pending_size] : m_pending_mappings)
		{
			if (pending_address <= address && address + length <= pending_address + pending_size)
			{
				return;
			}
		}

		m_pending_mappings.emplace_back(address, length);
	}

	void resource_manager::process_pending_mappings()
	{
		std::vector<std::pair<u32, u32>> pending;

		{
			std::lock_guard lock(m_mapping_lock);
			pending.swap(m_pending_mappings);
		}

		// The import granularity is 64 KB, coarser than the 16 KB host page.
		// A single import therefore covers a few host pages and cannot fault on a
		// range the guest has not committed; the check below still validates it.
		constexpr u32 guest_import_granularity = 0x10000;

		for (const auto& [address, size] : pending)
		{
			const u32 base = address & ~(guest_import_granularity - 1);

			// The guest has a 4 GiB address space, so the end must stay 64-bit
			// until it is known to fit.  Clamping to a u32 first made a top-of-space
			// mapping wrap and the range was dropped for good.
			const u64 end64 = std::min<u64>((static_cast<u64>(address) + size + guest_import_granularity - 1) & ~static_cast<u64>(guest_import_granularity - 1),
				static_cast<u64>(guest_address_space));
			const u64 end = end64;
			const u32 length = static_cast<u32>(end64 - base);

			if (!length)
			{
				continue;
			}

			// A no-copy import may only cover memory the guest has mapped.  A
			// 4 KB notification rounds out to a 64 KB block that can include
			// uncommitted pages, and an import over those would fault when the
			// GPU touched it.
			if (!vm::check_addr(base, vm::page_readable, length))
			{
				continue;
			}

			// A newer mapping replaces every older block it overlaps, because the
			// physical page under it is now the new one.
			for (guest_block& block : m_guest_blocks)
			{
				if (static_cast<u64>(block.base) < end && static_cast<u64>(base) < static_cast<u64>(block.base) + block.size)
				{
					// Deferred, not immediate: a state object of this frame (a DMA
					// buffer object, a cached texture) can still name this import, and
					// the GPU work that reads it may be in flight in another slot.
					// Releasing here would be a use-after-free.
					//
					// The set entry is removed when the deferred release runs;
					// removing it here can strip residency from the command buffer
					// that is being committed right now.
					defer_release(block.buffer);
					block.buffer = nullptr;
				}
			}

			// A cached label page inside the replaced range names the old physical
			// page too, so it leaves with the block import.
			for (auto it = m_label_pages.begin(); it != m_label_pages.end();)
			{
				if (static_cast<u64>(it->base) < end && static_cast<u64>(base) < static_cast<u64>(it->base) + 0x10000)
				{
					defer_release(it->buffer);
					it = m_label_pages.erase(it);
				}
				else
				{
					++it;
				}
			}

			m_guest_blocks.erase(std::remove_if(m_guest_blocks.begin(), m_guest_blocks.end(),
				[](const guest_block& block) { return block.buffer == nullptr; }), m_guest_blocks.end());
			rebuild_guest_pages();

			MTL::Buffer* buffer = m_device->newBuffer(vm::g_sudo_addr + base, length,
				MTL::ResourceStorageModeShared, nullptr);

			if (!buffer)
			{
				// A failed import is not fatal: the window still resolves the range,
				// and the surface cache keeps the copy it already had.
				MTL_NOTE(2, "Metal 4: the mapping import at 0x%x (%u bytes) could not be created", base, length);
				continue;
			}

			m_residency.make_persistent(buffer);
			m_guest_blocks.push_back({ base, length, buffer, ++m_guest_use_clock });
			index_guest_block(static_cast<u32>(m_guest_blocks.size() - 1));

			// A guest can map a very large number of small blocks, and every one
			// would stay resident for the session.  The window still resolves an
			// evicted range (an evicted range can still name a stale page), so the
			// least recently used import is dropped instead of growing the set
			// without bound. Use order, not insertion order, keeps the
			// blocks the title reads every frame; the eviction is counted so a
			// title that needs more than the cap is visible.
			constexpr usz max_guest_imports = 1024;

			while (m_guest_blocks.size() > max_guest_imports)
			{
				const auto victim = std::min_element(m_guest_blocks.begin(), m_guest_blocks.end(),
					[](const guest_block& a, const guest_block& b) { return a.last_used < b.last_used; });

				// Same lifetime rule as the replacement above: the evicted import
				// may still be referenced by this frame's state.
				defer_release(victim->buffer);
				m_guest_blocks.erase(victim);
				rebuild_guest_pages();
				stats::get().guest_import_evictions.fetch_add(1, std::memory_order_relaxed);
			}

			MTL_NOTE(3, "Metal 4: mapping import 0x%x-0x%x", base, base + length);
		}
	}

	void resource_manager::rebuild_guest_pages()
	{
		m_guest_pages.clear();

		for (u32 index = 0; index < m_guest_blocks.size(); ++index)
		{
			index_guest_block(index);
		}
	}

	void resource_manager::index_guest_block(u32 index)
	{
		const guest_block& block = m_guest_blocks[index];
		const u64 end = static_cast<u64>(block.base) + block.size;

		for (u64 page = block.base & ~0xfffull; page < end; page += 0x1000)
		{
			m_guest_pages[static_cast<u32>(page >> 12)] = index;
		}
	}

	resource_manager::guest_block* resource_manager::find_guest_block(u32 address, u64 length)
	{
		// The common case: one import covers the whole range and its first page
		// names it.  A later import overwrites the page entry, matching the old
		// reverse-order scan.
		if (const auto it = m_guest_pages.find(address >> 12); it != m_guest_pages.end())
		{
			guest_block& block = m_guest_blocks[it->second];

			if (address >= block.base && static_cast<u64>(address) + length <= static_cast<u64>(block.base) + block.size)
			{
				block.last_used = ++m_guest_use_clock;
				return &block;
			}
		}

		// A range can span two imports, or start in one that does not cover it.
		// The reverse scan preserves the previous choice in that rare case.
		for (auto it = m_guest_blocks.rbegin(); it != m_guest_blocks.rend(); ++it)
		{
			if (address >= it->base && static_cast<u64>(address) + length <= static_cast<u64>(it->base) + it->size)
			{
				it->last_used = ++m_guest_use_clock;
				return &*it;
			}
		}

		return nullptr;
	}

	MTL::Buffer* resource_manager::guest_buffer_for(u32 address, u64 length, u32& offset)
	{
		process_pending_mappings();

		if (guest_block* block = find_guest_block(address, length))
		{
			offset = address - block->base;
			return block->buffer;
		}

		offset = address;
		return m_guest;
	}

	const u8* resource_manager::guest_contents_for(u32 address, u64 length)
	{
		u32 offset = 0;
		MTL::Buffer* buffer = guest_buffer_for(address, length, offset);

		if (!buffer)
		{
			return nullptr;
		}

		return static_cast<const u8*>(buffer->contents()) + offset;
	}

	u8 resource_manager::supported_sample_count(u8 count) const
	{
		// A rejected count cannot be folded to another one.  The resolve
		// mosaic, the native pitch and the guest sample report are laid out from
		// the guest samples_x/samples_y, so a host count that differs writes the
		// wrong number of samples into that grid.  The surface renders at 1x and
		// reports the lost antialiasing once instead.
		if (count <= 1)
		{
			return 1;
		}

		return m_device->supportsTextureSampleCount(count) ? count : 1;
	}

	MTL::Texture* resource_manager::new_texture(MTL::TextureDescriptor* descriptor, MTL::StorageMode storage)
	{
		// TODO(excise): level 1; block timer.
		MTL_PERF_SCOPE(1, "resource/new texture");
		// TODO(excise): level 2; the texture lifetime and its pixel format (area G).
		MTL_PROBE_LATCH(2, "resource/texture created");
		MTL_PROBE_HISTOGRAM(2, "resource texture format", static_cast<u32>(descriptor->pixelFormat()), "metal pixel format");
		descriptor->setStorageMode(storage);

		const MTL::SizeAndAlign required = m_device->heapTextureSizeAndAlign(descriptor);

		heap_pool& pool = (storage == MTL::StorageModePrivate) ? m_private : m_shared;

		u64 offset = 0;
		u32 block = 0;
		MTL::Heap* heap = pool.allocate(required.size, required.align, offset, block);
		if (!heap)
		{
			rsx_log.error("Metal 4: heap growth failed for a texture");
			return nullptr;
		}

		MTL::Texture* texture = heap->newTexture(descriptor, offset);
		if (!texture)
		{
			pool.free(block, offset, required.size);
			rsx_log.error("Metal 4: texture allocation failed");
			return nullptr;
		}

		track(texture, pool, block, offset, required.size);
#ifndef NDEBUG
		check_residency(heap);
#endif
		return texture;
	}

	MTL::Texture* resource_manager::new_transient_texture(MTL::TextureDescriptor* descriptor)
	{
		// TODO(excise): level 1; block timer.
		MTL_PERF_SCOPE(1, "resource/new transient texture");
		// Tile memory has no heap span, so the image is created on
		// the device and never enters a pool.  It has no contents outside the pass
		// that attaches it, which is why only a render target with DontCare load
		// and DontCare store may use it.
		descriptor->setStorageMode(MTL::StorageModeMemoryless);

		const u64 bytes = m_device->heapTextureSizeAndAlign(descriptor).size;

		if (m_owner_device && !m_owner_device->can_allocate(bytes))
		{
			rsx_log.warning("Metal 4: transient texture of %llu bytes refused, past 95%% of the working set", bytes);
			m_allocation_refused.store(true, std::memory_order_release);
			return nullptr;
		}

		MTL::Texture* texture = m_device->newTexture(descriptor);
		if (!texture)
		{
			rsx_log.error("Metal 4: transient texture allocation failed");
		}

		return texture;
	}

	void resource_manager::make_persistent(MTL::Allocation* allocation)
	{
		m_residency.make_persistent(allocation);
	}

	void resource_manager::flush_residency()
	{
		m_residency.flush();
	}

	void resource_manager::on_frame_begin(u32 /*index*/)
	{
		++m_frame_serial;
	}

	void resource_manager::on_commit_complete(u64 signaled_value)
	{
		m_rsx_signaled = std::max(m_rsx_signaled, signaled_value);
	}

	bool resource_manager::rsx_complete(u64 value) const
	{
		if (!value)
		{
			return true;
		}

		if (m_rsx_event)
		{
			return m_rsx_event->signaledValue() >= value;
		}

		return value <= m_rsx_signaled;
	}

	resource_manager::external_fence resource_manager::load_external_fence() const
	{
		// A seqlock read.  The writer increments to an odd value before the
		// pair changes and to an even one after, so a reader that sees the same
		// even value on both sides has a consistent tuple.
		external_fence result;

		for (u32 spin = 0;; ++spin)
		{
			const u32 before = m_external_sequence.load(std::memory_order_acquire);
			if (before & 1u)
			{
				continue;
			}

			result.event = m_external_event;
			result.value = m_external_value;

			std::atomic_thread_fence(std::memory_order_acquire);
			const u32 after = m_external_sequence.load(std::memory_order_relaxed);

			if (before == after)
			{
				return result;
			}

			if ((spin & 0x3ffu) == 0x3ffu)
			{
				std::this_thread::yield();
			}
		}
	}

	void resource_manager::store_external_fence(MTL::SharedEvent* event, u64 value)
	{
		const u32 sequence = m_external_sequence.load(std::memory_order_relaxed);
		m_external_sequence.store(sequence + 1, std::memory_order_release);
		std::atomic_thread_fence(std::memory_order_release);
		m_external_event = event;
		m_external_value = value;
		m_external_sequence.store(sequence + 2, std::memory_order_release);
	}

	bool resource_manager::present_complete(u64 value) const
	{
		if (!value)
		{
			return true;
		}

		const external_fence fence = load_external_fence();

		if (fence.event)
		{
			return fence.event->signaledValue() >= value;
		}

		return value <= fence.value;
	}

	void resource_manager::check_residency(MTL::Heap* heap)
	{
		// TODO(excise): level 1; block timer.
		MTL_PERF_SCOPE(1, "resource/residency");
		if (m_residency.is_persistent(heap))
		{
			return;
		}

		// A sub-allocation of an unpublished heap reads zeros in silence: Metal
		// raises no validation error and no GPU fault.  Report it here,
		// where the cause is, rather than at the draw that shows the symptom.
		static bool reported = false;
		if (!reported)
		{
			reported = true;
			rsx_log.error("Metal 4: heap %p is not in the persistent residency set, so its allocations read zeros",
				static_cast<const void*>(heap));
		}
	}

	void resource_manager::track(MTL::Allocation* allocation, heap_pool& pool, u32 block, u64 offset, u64 size)
	{
		m_spans.emplace(allocation, allocation_span{ &pool, block, offset, size });
	}

	void resource_manager::defer_release(MTL::Allocation* allocation, MTL::SharedEvent* event, u64 event_value)
	{
		if (!allocation)
		{
			return;
		}

		// The recording commit can still reference the object, and every earlier
		// commit has a smaller value, so "the timeline reached this value" is the
		// first safe moment (one queue, monotone values).
		if (m_open_commit_value)
		{
			m_pending_releases.push_back({ m_open_commit_value, allocation, event, event_value, false });
			return;
		}

		// No commit is open, so no recorded buffer was ever given this object.  The
		// old rule deferred it to the next slot rotation; that was a workaround for
		// a missing stamp, not a lifetime requirement.
		retire(allocation);
	}

	void resource_manager::defer_release_present(MTL::Allocation* allocation)
	{
		if (!allocation)
		{
			return;
		}

		// Only a queued (or running) composition can still read the object
		// without its value being known.  With no hold outstanding, every present
		// timeline value that could name it is already published, so the release
		// takes that fence as its present stamp and is collected as soon as the
		// RSX timeline reaches its own value.  The old rule waited for the *next*
		// presentation to finish, so a continuous present kept every snapshot
		// pinned.
		if (m_external_holds.load(std::memory_order_acquire) == 0)
		{
			const external_fence fence = load_external_fence();

			if (!m_open_commit_value && !fence.value)
			{
				// Nothing can name it: no RSX commit is open and no present value
				// has ever been published.
				retire(allocation);
				return;
			}

			// The present value is the stamp, not the event: collect() reads the
			// published fence and never keeps a pointer to an event the present
			// recorder owns.
			m_pending_releases.push_back({ m_open_commit_value, allocation, nullptr, fence.value, fence.value != 0 });
			return;
		}

		// A composition is queued or running and will signal a value that is not
		// known yet, so the entry keeps the external gate until that value is
		// published.  This is the only case that needs it.
		m_pending_releases.push_back({ m_open_commit_value, allocation, nullptr, 0, true });
	}

	void resource_manager::hold_external()
	{
		m_external_holds.fetch_add(1, std::memory_order_acq_rel);
	}

	void resource_manager::settle_external(MTL::SharedEvent* event, u64 value)
	{
		store_external_fence(event, value);

		// The composition is committed; its timeline value is what the collects
		// below test.  A failed composition commits nothing, so the value it
		// reports is already reached.
		m_external_holds.fetch_sub(1, std::memory_order_acq_rel);
	}

	void resource_manager::abandon_external()
	{
		m_external_holds.fetch_sub(1, std::memory_order_acq_rel);
	}

	bool resource_manager::external_fence_ready() const
	{
		if (m_external_holds.load(std::memory_order_acquire) != 0)
		{
			return false;
		}

		const external_fence fence = load_external_fence();

		if (fence.event)
		{
			return fence.event->signaledValue() >= fence.value;
		}

		return true;
	}

	void resource_manager::collect_releases(u64 signaled_value)
	{
		// The RSX timeline is the primary gate, and the value is remembered
		// even when no release is queued, so a surface can be tested against it
		// without touching the event.
		m_rsx_signaled = std::max(m_rsx_signaled, signaled_value);

		if (!signaled_value || m_pending_releases.empty())
		{
			return;
		}

		// Only a release the present queue samples takes the external gate.
		// A surface, a ring block or a retired view is owned by the RSX timeline,
		// so a busy present queue must not hold all of them.
		const bool external_ready = external_fence_ready();

		// The timeline is monotone and one queue orders every commit, so an entry
		// whose value the event has reached can reference nothing in flight.
		usz keep = 0;

		for (usz index = 0; index < m_pending_releases.size(); ++index)
		{
			pending_release& entry = m_pending_releases[index];

			const bool rsx_done = entry.value <= signaled_value;
			bool present_done;

			if (!entry.external)
			{
				present_done = !entry.event || entry.event->signaledValue() >= entry.event_value;
			}
			else if (entry.event_value)
			{
				// The release carries the present value current when it was
				// queued, so it leaves as soon as that composition finished and does
				// not wait for a later one.  A cleared fence means the present
				// recorder has drained, so nothing can read the object any more.
				const external_fence fence = load_external_fence();
				present_done = !fence.event || fence.event->signaledValue() >= entry.event_value;
			}
			else
			{
				// A composition was queued when the release was made and its value
				// was not known yet, so the shared hold is the only correct gate.
				present_done = external_ready;
			}

			if (rsx_done && present_done)
			{
				retire(entry.allocation);
				continue;
			}

			if (keep != index)
			{
				m_pending_releases[keep] = entry;
			}

			++keep;
		}

		m_pending_releases.resize(keep);
	}

	void resource_manager::garbage_collect()
	{
		// TODO(excise): level 1; block timer.
		MTL_PERF_SCOPE(1, "resource/gc");

		// A dedicated heap whose only span was freed above is retired here, at a
		// point where nothing in flight can still reach it.
		m_shared.set_frame(m_frame_serial);
		m_private.set_frame(m_frame_serial);
		m_shared.garbage_collect();
		m_private.garbage_collect();
	}

	void resource_manager::retire(MTL::Allocation* allocation)
	{
		if (const auto found = m_spans.find(allocation); found != m_spans.end())
		{
			const allocation_span& span = found->second;
			span.pool->free(span.block, span.offset, span.size);
			m_spans.erase(found);
		}

		// The object is about to be released, so the set must stop naming it;
		// otherwise a later allocation that reuses its span is covered by a stale
		// entry.
		m_residency.remove(allocation);
		allocation->release();
	}
}

#endif // RSX_ENABLE_METAL4
