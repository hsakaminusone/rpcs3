#include "stdafx.h"

#include "Emu/RSX/MTL/MTLAvailability.h"

#ifdef RSX_ENABLE_METAL4

#include <gtest/gtest.h>

#include "Emu/RSX/MTL/MTLDevice.h"
#include "Emu/RSX/MTL/MTLDeviceLifecycle.h"
#include "Emu/RSX/MTL/MTLResourceManager.h"

#include <atomic>
#include <thread>
#include <vector>

// The device-loss lifecycle (review VI section 7.3).
//
// These tests pin the transition table the teardown path relies on: a loss is
// reported once, the CPU-only drain starts from a running or lost device, the
// replacement completes only a drain that started, and nothing moves backwards
// except an explicit reset.

TEST(MTLDeviceLifecycle, StartsRunning)
{
	mtl::device_lifecycle lifecycle;
	EXPECT_EQ(lifecycle.get(), mtl::device_state::running);
	EXPECT_TRUE(lifecycle.running());
	EXPECT_FALSE(lifecycle.lost());
	EXPECT_FALSE(lifecycle.draining());
	EXPECT_FALSE(lifecycle.replaced());
}

TEST(MTLDeviceLifecycle, NoteLossIsEdgeTriggered)
{
	mtl::device_lifecycle lifecycle;
	EXPECT_TRUE(lifecycle.note_loss());
	EXPECT_EQ(lifecycle.get(), mtl::device_state::lost);
	EXPECT_FALSE(lifecycle.running());
	EXPECT_TRUE(lifecycle.lost());

	// A second reporter (the present queue, a peer recorder) must not re-log.
	EXPECT_FALSE(lifecycle.note_loss());
	EXPECT_EQ(lifecycle.get(), mtl::device_state::lost);
}

TEST(MTLDeviceLifecycle, BeginDrainFromRunning)
{
	// A teardown that abandons a device whose queue will not drain still owes its
	// subsystems the same CPU-only promise, so running -> draining is legal.
	mtl::device_lifecycle lifecycle;
	EXPECT_TRUE(lifecycle.begin_drain());
	EXPECT_EQ(lifecycle.get(), mtl::device_state::draining);
	EXPECT_TRUE(lifecycle.lost());
}

TEST(MTLDeviceLifecycle, BeginDrainFromLost)
{
	mtl::device_lifecycle lifecycle;
	ASSERT_TRUE(lifecycle.note_loss());
	EXPECT_TRUE(lifecycle.begin_drain());
	EXPECT_EQ(lifecycle.get(), mtl::device_state::draining);
}

TEST(MTLDeviceLifecycle, BeginDrainIsRefusedOnce)
{
	mtl::device_lifecycle lifecycle;
	ASSERT_TRUE(lifecycle.begin_drain());
	EXPECT_FALSE(lifecycle.begin_drain());
	EXPECT_EQ(lifecycle.get(), mtl::device_state::draining);
}

TEST(MTLDeviceLifecycle, ReplacementRequiresADrain)
{
	mtl::device_lifecycle lifecycle;
	EXPECT_FALSE(lifecycle.note_replaced());
	ASSERT_TRUE(lifecycle.note_loss());
	EXPECT_FALSE(lifecycle.note_replaced());
	EXPECT_EQ(lifecycle.get(), mtl::device_state::lost);
}

TEST(MTLDeviceLifecycle, ReplacementCompletesTheDrain)
{
	mtl::device_lifecycle lifecycle;
	ASSERT_TRUE(lifecycle.note_loss());
	ASSERT_TRUE(lifecycle.begin_drain());
	EXPECT_TRUE(lifecycle.note_replaced());
	EXPECT_EQ(lifecycle.get(), mtl::device_state::replaced);
	EXPECT_TRUE(lifecycle.lost());

	// Idempotent.
	EXPECT_FALSE(lifecycle.note_replaced());
}

TEST(MTLDeviceLifecycle, LossAfterDrainDoesNotMoveBackwards)
{
	mtl::device_lifecycle lifecycle;
	ASSERT_TRUE(lifecycle.begin_drain());
	EXPECT_FALSE(lifecycle.note_loss());
	EXPECT_EQ(lifecycle.get(), mtl::device_state::draining);

	ASSERT_TRUE(lifecycle.note_replaced());
	EXPECT_FALSE(lifecycle.note_loss());
	EXPECT_EQ(lifecycle.get(), mtl::device_state::replaced);
}

TEST(MTLDeviceLifecycle, ResetReturnsToRunning)
{
	mtl::device_lifecycle lifecycle;
	ASSERT_TRUE(lifecycle.note_loss());
	ASSERT_TRUE(lifecycle.begin_drain());
	ASSERT_TRUE(lifecycle.note_replaced());

	lifecycle.reset();
	EXPECT_EQ(lifecycle.get(), mtl::device_state::running);

	// A fresh device can be reported lost again.
	EXPECT_TRUE(lifecycle.note_loss());
}

TEST(MTLDeviceLifecycle, ConcurrentLossHasOneWinner)
{
	// The removal notification is not delivered on the RSX thread, so several
	// threads can report the same loss.  Exactly one must own the transition.
	mtl::device_lifecycle lifecycle;
	std::atomic<u32> winners{0};
	std::vector<std::thread> threads;

	for (u32 i = 0; i < 8; ++i)
	{
		threads.emplace_back([&lifecycle, &winners]
		{
			if (lifecycle.note_loss())
			{
				++winners;
			}
		});
	}

	for (std::thread& thread : threads)
	{
		thread.join();
	}

	EXPECT_EQ(winners.load(), 1u);
	EXPECT_EQ(lifecycle.get(), mtl::device_state::lost);
}

TEST(MTLDeviceLifecycle, FeedbackIsNeverDeferred)
{
	// ST-1: a GPU error is authoritative even while the present fence is pending.
	EXPECT_EQ(mtl::classify_loss(mtl::loss_source::gpu_feedback, false, 0), mtl::loss_action::latch);
	EXPECT_EQ(mtl::classify_loss(mtl::loss_source::gpu_feedback, true, 0), mtl::loss_action::latch);
	EXPECT_EQ(mtl::classify_loss(mtl::loss_source::device_removed, false, 0), mtl::loss_action::latch);
	EXPECT_EQ(mtl::classify_loss(mtl::loss_source::watchdog, false, 0), mtl::loss_action::latch);
}

TEST(MTLDeviceLifecycle, CpuTimeoutIsNeverALoss)
{
	// G-1: a CPU wait that times out is a late commit, not a dead device.  The
	// renderer keeps waiting whatever the present fence is doing.
	EXPECT_EQ(mtl::classify_loss(mtl::loss_source::cpu_timeout, false, 0), mtl::loss_action::wait);
	EXPECT_EQ(mtl::classify_loss(mtl::loss_source::cpu_timeout, false, 1), mtl::loss_action::wait);
	EXPECT_EQ(mtl::classify_loss(mtl::loss_source::cpu_timeout, true, 0), mtl::loss_action::wait);
}

TEST(MTLDeviceAllocation, PresentTicketReleasesIndependently)
{
	mtl::resource_manager resources;

	const u64 first = resources.hold_external();
	const u64 second = resources.hold_external();
	const u64 third = resources.hold_external();

	EXPECT_FALSE(resources.external_ticket_complete(first));
	EXPECT_FALSE(resources.external_ticket_complete(second));
	EXPECT_FALSE(resources.external_ticket_complete(third));

	// Settling the first composition completes only its own ticket, however
	// many later compositions are still outstanding.
	resources.settle_external(first, nullptr, 0);
	EXPECT_TRUE(resources.external_ticket_complete(first));
	EXPECT_FALSE(resources.external_ticket_complete(second));
	EXPECT_FALSE(resources.external_ticket_complete(third));

	resources.abandon_external(second);
	EXPECT_TRUE(resources.external_ticket_complete(second));
	EXPECT_FALSE(resources.external_ticket_complete(third));
}

TEST(MTLDeviceAllocation, MemoryTierScalesWithWorkingSet)
{
	// The small tier keeps today's pool sizes exactly; larger machines scale up.
	EXPECT_EQ(mtl::memory_tier_multiplier(8ull << 30), 1u);
	EXPECT_EQ(mtl::memory_tier_multiplier(12ull << 30), 1u);
	EXPECT_EQ(mtl::memory_tier_multiplier(16ull << 30), 2u);
	EXPECT_EQ(mtl::memory_tier_multiplier(36ull << 30), 2u);
	EXPECT_EQ(mtl::memory_tier_multiplier(40ull << 30), 2u);
	EXPECT_EQ(mtl::memory_tier_multiplier(48ull << 30), 4u);
	EXPECT_EQ(mtl::memory_tier_multiplier(96ull << 30), 4u);
}

TEST(MTLDeviceAllocation, FullWorkingSetDoesNotFit)
{
	// B-13: the cap is 95% of the real device's recommended working set, so the
	// whole recommendation can never fit under it on top of what is allocated.
	MTL::Device* raw = MTL::CreateSystemDefaultDevice();

	if (!raw)
	{
		GTEST_SKIP() << "no Metal device on this host";
	}

	const u64 recommended = raw->recommendedMaxWorkingSetSize();
	const u64 allocated = raw->currentAllocatedSize();
	ASSERT_GT(recommended, 0u);

	EXPECT_FALSE(mtl::allocation_fits_working_set(allocated, recommended, recommended));
	EXPECT_TRUE(mtl::allocation_fits_working_set(0, recommended, recommended - recommended / 20));
	EXPECT_FALSE(mtl::allocation_fits_working_set(0, recommended, recommended - recommended / 20 + 1));

	raw->release();
}

TEST(MTLGuestImport, RangeRoundsOutwardAndClampsToTheGuestSpace)
{
	constexpr u32 gran = 0x10000;
	constexpr u64 space = 0x1'0000'0000ull;

	// One aligned block in, one block out.
	EXPECT_EQ(mtl::guest_import_range(0x20000, 0x10000, gran, space), std::make_pair(0x20000u, 0x10000u));

	// An unaligned start and a size crossing a block edge cover both blocks.
	EXPECT_EQ(mtl::guest_import_range(0x21000, 0x10000, gran, space), std::make_pair(0x20000u, 0x20000u));

	// A mapping ending exactly at the top of the guest space keeps a
	// non-zero length instead of wrapping.
	const auto top = mtl::guest_import_range(0xFFFF0000u, 0x10000, gran, space);
	EXPECT_EQ(top.first, 0xFFFF0000u);
	EXPECT_EQ(top.second, 0x10000u);

	// A size running past the top clamps at the space end.
	const auto past = mtl::guest_import_range(0xFFFFF000u, 0x20000, gran, space);
	EXPECT_EQ(past.first, 0xFFFF0000u);
	EXPECT_EQ(past.second, 0x10000u);

	// An empty range at an aligned address imports nothing.
	EXPECT_EQ(mtl::guest_import_range(0x20000, 0, gran, space).second, 0u);
}

TEST(MTLDeviceLifecycle, DeviceQueueAndEmptyCommitSmoke)
{
	// The validation-layer CI job runs this binary with the Metal debug
	// layer enabled; creating a device, a queue and an empty committed
	// buffer is the minimum that makes that coverage real.  A host without
	// a Metal device skips rather than fails.
	MTL::Device* raw = MTL::CreateSystemDefaultDevice();

	if (!raw)
	{
		GTEST_SKIP() << "no Metal device on this host";
	}

	MTL::CommandQueue* queue = raw->newCommandQueue();
	ASSERT_NE(queue, nullptr);

	MTL::CommandBuffer* buffer = queue->commandBuffer();
	ASSERT_NE(buffer, nullptr);
	buffer->commit();
	buffer->waitUntilCompleted();
	EXPECT_EQ(buffer->status(), MTL::CommandBufferStatusCompleted);

	buffer->release();
	queue->release();
	raw->release();
}

TEST(MTLHeapPool, CoalescesFreedSpansAndRetiresDedicatedHeaps)
{
	MTL::Device* raw = MTL::CreateSystemDefaultDevice();

	if (!raw)
	{
		GTEST_SKIP() << "no Metal device on this host";
	}

	mtl::heap_pool pool;
	pool.init(raw, MTL::StorageModeShared, 1u << 20);

	u64 off_a = 0, off_b = 0, off_c = 0;
	u32 blk_a = 0, blk_b = 0, blk_c = 0;

	ASSERT_NE(pool.allocate(256u << 10, 16, off_a, blk_a), nullptr);
	ASSERT_NE(pool.allocate(256u << 10, 16, off_b, blk_b), nullptr);
	EXPECT_EQ(blk_b, blk_a);
	EXPECT_EQ(off_a, 0u);
	EXPECT_EQ(off_b, 256u << 10);

	// The freed span coalesces back into the block: the next fitting
	// allocation reuses its start instead of growing a new block.
	pool.free(blk_a, off_a, 256u << 10);
	ASSERT_NE(pool.allocate(128u << 10, 16, off_c, blk_c), nullptr);
	EXPECT_EQ(blk_c, blk_a);
	EXPECT_EQ(off_c, 0u);
	EXPECT_GT(pool.live_span_bytes(), 0u);

	pool.free(blk_b, off_b, 256u << 10);
	pool.free(blk_c, off_c, 128u << 10);
	EXPECT_EQ(pool.live_span_bytes(), 0u);

	// Over half a block takes a dedicated heap; freeing its only span
	// retires it at the next garbage collection instead of leaking it into
	// the first-fit scan, even when the driver rounds the heap size.
	u64 off_d = 0;
	u32 blk_d = 0;
	ASSERT_NE(pool.allocate(768u << 10, 16, off_d, blk_d), nullptr);
	EXPECT_EQ(off_d, 0u);
	EXPECT_NE(blk_d, blk_a);
	EXPECT_GT(pool.live_span_bytes(), 0u);

	pool.free(blk_d, off_d, 768u << 10);
	EXPECT_EQ(pool.live_span_bytes(), 0u);
	pool.garbage_collect();

	// The cycle repeats cleanly after the retire.
	u64 off_e = 0;
	u32 blk_e = 0;
	ASSERT_NE(pool.allocate(768u << 10, 16, off_e, blk_e), nullptr);
	pool.free(blk_e, off_e, 768u << 10);
	pool.garbage_collect();

	pool.shutdown();
	raw->release();
}

#endif // RSX_ENABLE_METAL4
