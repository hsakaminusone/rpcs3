#include "stdafx.h"

#include "Emu/RSX/MTL/MTLAvailability.h"

#ifdef RSX_ENABLE_METAL4

#include <gtest/gtest.h>

#include "Emu/RSX/MTL/MTLDevice.h"
#include "Emu/RSX/MTL/MTLDeviceLifecycle.h"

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

#endif // RSX_ENABLE_METAL4
