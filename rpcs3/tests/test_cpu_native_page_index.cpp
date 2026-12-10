#include <gtest/gtest.h>

#include "Utilities/jit_page_index.h"

// The invalidation epoch: a cached link may only be trusted across an epoch
// that has not moved, so every invalidation has to bump it exactly once.
namespace
{
	constexpr u32 guest_page = 0x1000;

	struct page_index_test : ::testing::Test
	{
		void SetUp() override { jit_page::reset(); }
		void TearDown() override { jit_page::reset(); }
	};
}

TEST_F(page_index_test, InvalidationBumpsTheEpochOnce)
{
	const u64 before = jit_page::epoch();
	const u64 after = jit_page::note_invalidated(0x100000, guest_page * 2);

	EXPECT_GT(after, before);
	EXPECT_EQ(after, jit_page::epoch());
	EXPECT_EQ(jit_page::note_invalidated(0x100000, 4), after + 1);
}

// A module removal is not confined to a range: the code about to be freed can
// be the target of any cached link, so the epoch has to move for all of them.
TEST_F(page_index_test, InvalidatingEverythingBumpsTheEpoch)
{
	const u64 before = jit_page::epoch();

	EXPECT_EQ(jit_page::note_invalidated_all(), before + 1);
	EXPECT_EQ(jit_page::epoch(), before + 1);
}

TEST_F(page_index_test, ResetRestartsTheEpoch)
{
	jit_page::note_invalidated(0x100000, guest_page);

	jit_page::reset();

	EXPECT_EQ(jit_page::epoch(), 1u);
}
