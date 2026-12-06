#include <gtest/gtest.h>

#include "Emu/RSX/MTL/MTLPassGraph.h"

// The A-5 pass graph (METAL4-BACKEND-REVIEW-FINAL.md §6 A-5).
//
// The graph answers one question at a pass boundary: does the pass about to
// open overwrite the image the closing pass would store?  Only a clear (or a
// DontCare load) proves it, so the tests below pin both directions: a clear of
// the same subresource elides the store, and every other case keeps it.  The
// graph never touches a Metal device; it is a pure decision over the recorded
// attachment sets, which is what makes the elision exhaustively testable.
#ifdef RSX_ENABLE_METAL4

namespace
{
	using graph = mtl::pass_graph;

	graph::attachment_key key(u64 image, u32 width = 64, u32 height = 64,
		u32 level = 0, u32 slice = 0)
	{
		graph::attachment_key result;
		result.image = image;
		result.level = level;
		result.slice = slice;
		result.width = width;
		result.height = height;
		return result;
	}

	graph::attachment_use use(const graph::attachment_key& image, bool loads, u64 bytes,
		bool resolves = false, bool stores = true, bool transient = false)
	{
		graph::attachment_use result;
		result.key = image;
		result.loads = loads;
		result.stores = stores;
		result.resolves = resolves;
		result.transient = transient;
		result.bytes = bytes;
		return result;
	}

	graph::pass_use color_pass(const graph::attachment_key& image, bool loads, u64 bytes,
		bool resolves = false, bool stores = true, bool transient = false)
	{
		graph::pass_use pass;
		pass.color[0] = use(image, loads, bytes, resolves, stores, transient);
		pass.color_count = 1;
		return pass;
	}

	graph::pass_use depth_stencil_pass(const graph::attachment_key& image,
		bool depth_loads, bool stencil_loads, u64 depth_bytes, u64 stencil_bytes)
	{
		graph::pass_use pass;
		pass.has_depth = true;
		pass.depth = use(image, depth_loads, depth_bytes);
		pass.has_stencil = true;
		pass.stencil = use(image, stencil_loads, stencil_bytes);
		return pass;
	}

	graph::pass_use transient_depth_pass(const graph::attachment_key& image, u64 bytes)
	{
		graph::pass_use pass;
		pass.has_depth = true;
		// The descriptor opens with Unknown (the compiled action is chosen at the
		// close) and never loads.
		pass.depth = use(image, false, bytes, false, true, true);
		return pass;
	}
}

TEST(MTLPassGraph, ElidesColorStoreWhenNextPassClearsTheSameImage)
{
	graph pass_graph;
	pass_graph.begin_segment();

	pass_graph.begin_pass(color_pass(key(1), false, 4096));

	const graph::pass_use next = color_pass(key(1), false, 4096);
	const graph::store_plan plan = pass_graph.plan_boundary(&next);

	EXPECT_FALSE(plan.color_store[0]);
	EXPECT_EQ(plan.elided_bytes, 4096u);
	EXPECT_EQ(pass_graph.elisions(), 1u);
	EXPECT_EQ(pass_graph.elided_store_bytes(), 4096u);
	EXPECT_EQ(pass_graph.store_bytes(), 0u);
}

TEST(MTLPassGraph, KeepsColorStoreWhenNextPassLoadsTheSameImage)
{
	graph pass_graph;
	pass_graph.begin_segment();
	pass_graph.begin_pass(color_pass(key(1), false, 4096));

	const graph::pass_use next = color_pass(key(1), true, 4096);
	const graph::store_plan plan = pass_graph.plan_boundary(&next);

	EXPECT_TRUE(plan.color_store[0]);
	EXPECT_EQ(plan.elided_bytes, 0u);
	EXPECT_EQ(pass_graph.store_bytes(), 4096u);
	EXPECT_EQ(pass_graph.elisions(), 0u);
}

TEST(MTLPassGraph, KeepsStoreWhenTheNextPassNamesADifferentImage)
{
	graph pass_graph;
	pass_graph.begin_segment();
	pass_graph.begin_pass(color_pass(key(1), false, 4096));

	const graph::pass_use next = color_pass(key(2), false, 4096);
	const graph::store_plan plan = pass_graph.plan_boundary(&next);

	EXPECT_TRUE(plan.color_store[0]);
	EXPECT_EQ(pass_graph.store_bytes(), 4096u);
}

TEST(MTLPassGraph, KeepsStoreWhenTheNextPassCoversASmallerExtent)
{
	// A clear covers the next pass's render area only.  The closing pass stored a
	// larger area, so the region outside the smaller clear would be lost.
	graph pass_graph;
	pass_graph.begin_segment();
	pass_graph.begin_pass(color_pass(key(1, 64, 64), false, 4096));

	const graph::pass_use next = color_pass(key(1, 32, 32), false, 1024);
	const graph::store_plan plan = pass_graph.plan_boundary(&next);

	EXPECT_TRUE(plan.color_store[0]);
	EXPECT_EQ(pass_graph.store_bytes(), 4096u);
}

TEST(MTLPassGraph, KeepsStoreWhenThePassCarriesAResolve)
{
	// The resolve is part of the store action, so an overwrite by the next pass
	// cannot replace it.
	graph pass_graph;
	pass_graph.begin_segment();
	pass_graph.begin_pass(color_pass(key(1), false, 4096, true));

	const graph::pass_use next = color_pass(key(1), false, 4096);
	const graph::store_plan plan = pass_graph.plan_boundary(&next);

	EXPECT_TRUE(plan.color_store[0]);
	EXPECT_EQ(pass_graph.store_bytes(), 4096u);
}

TEST(MTLPassGraph, KeepsStoreWhenTheNextPassDoesNotWriteMemory)
{
	// DontCare load with DontCare store touches neither tile nor memory, so the
	// old content survives only if the closing pass stored it.  A later reader
	// would otherwise see the content before the closing pass.
	graph pass_graph;
	pass_graph.begin_segment();
	pass_graph.begin_pass(color_pass(key(1), false, 4096));

	const graph::pass_use next = color_pass(key(1), false, 4096, false, false);
	const graph::store_plan plan = pass_graph.plan_boundary(&next);

	EXPECT_TRUE(plan.color_store[0]);
	EXPECT_EQ(plan.elided_bytes, 0u);
	EXPECT_EQ(pass_graph.store_bytes(), 4096u);
}

TEST(MTLPassGraph, DoesNotAccountAStoreTheDescriptorAlreadyDiscards)
{
	// The pass was opened with StoreActionDontCare, so it writes no tile to
	// memory.  There is no traffic to count and nothing to elide.
	graph pass_graph;
	pass_graph.begin_segment();
	pass_graph.begin_pass(color_pass(key(1), false, 4096, false, false));

	const graph::pass_use next = color_pass(key(1), false, 4096);
	const graph::store_plan plan = pass_graph.plan_boundary(&next);

	EXPECT_TRUE(plan.color_store[0]);
	EXPECT_EQ(plan.elided_bytes, 0u);
	EXPECT_EQ(pass_graph.store_bytes(), 0u);
	EXPECT_EQ(pass_graph.elisions(), 0u);
}

TEST(MTLPassGraph, DepthAndStencilDecideIndependently)
{
	graph pass_graph;
	pass_graph.begin_segment();
	pass_graph.begin_pass(depth_stencil_pass(key(1), false, false, 8192, 2048));

	// The next pass clears depth but loads stencil.
	const graph::pass_use next = depth_stencil_pass(key(1), false, true, 8192, 2048);
	const graph::store_plan plan = pass_graph.plan_boundary(&next);

	EXPECT_FALSE(plan.depth_store);
	EXPECT_TRUE(plan.stencil_store);
	EXPECT_EQ(plan.elided_bytes, 8192u);
	EXPECT_EQ(pass_graph.store_bytes(), 2048u);
}

TEST(MTLPassGraph, KeepsStoreForADifferentDepthSubresource)
{
	graph pass_graph;
	pass_graph.begin_segment();
	pass_graph.begin_pass(depth_stencil_pass(key(1), false, false, 8192, 2048));

	const graph::pass_use next = depth_stencil_pass(key(2), false, false, 8192, 2048);
	const graph::store_plan plan = pass_graph.plan_boundary(&next);

	EXPECT_TRUE(plan.depth_store);
	EXPECT_TRUE(plan.stencil_store);
	EXPECT_EQ(pass_graph.store_bytes(), 8192u + 2048u);
}

TEST(MTLPassGraph, NoNextPassStoresEverything)
{
	// A copy, readback, resolve, submit or frame end has no next render pass, so
	// nothing can prove the store unnecessary.
	graph pass_graph;
	pass_graph.begin_segment();
	pass_graph.begin_pass(depth_stencil_pass(key(1), true, true, 8192, 2048));

	const graph::store_plan plan = pass_graph.plan_boundary(nullptr);

	EXPECT_TRUE(plan.depth_store);
	EXPECT_TRUE(plan.stencil_store);
	EXPECT_EQ(plan.elided_bytes, 0u);
	EXPECT_EQ(pass_graph.store_bytes(), 8192u + 2048u);
}

TEST(MTLPassGraph, LoadAccountingCountsOnlyPassesThatLoad)
{
	graph pass_graph;
	pass_graph.begin_segment();

	pass_graph.begin_pass(color_pass(key(1), true, 4096));
	pass_graph.end_pass();

	pass_graph.begin_pass(color_pass(key(1), false, 4096));
	pass_graph.end_pass();

	EXPECT_EQ(pass_graph.passes(), 2u);
	EXPECT_EQ(pass_graph.load_bytes(), 4096u);
}

TEST(MTLPassGraph, CopyAccountingIsSegmentScoped)
{
	graph pass_graph;
	pass_graph.begin_segment();

	pass_graph.note_copy(1024);
	pass_graph.note_copy(2048);

	EXPECT_EQ(pass_graph.copies(), 2u);
	EXPECT_EQ(pass_graph.copy_bytes(), 3072u);

	pass_graph.begin_segment();

	EXPECT_EQ(pass_graph.copies(), 0u);
	EXPECT_EQ(pass_graph.copy_bytes(), 0u);
	EXPECT_FALSE(pass_graph.pass_open());
}

TEST(MTLPassGraph, AttachedFindsColorAndDepthSubresources)
{
	graph pass_graph;
	pass_graph.begin_segment();

	graph::pass_use pass = color_pass(key(1), true, 4096);
	pass.has_depth = true;
	pass.depth = use(key(2), true, 8192);
	pass_graph.begin_pass(pass);

	EXPECT_TRUE(pass_graph.attached(key(1)));
	EXPECT_TRUE(pass_graph.attached(key(2)));
	EXPECT_FALSE(pass_graph.attached(key(3)));

	pass_graph.end_pass();
	EXPECT_FALSE(pass_graph.attached(key(1)));
}

TEST(MTLPassGraph, EndPassClosesTheOpenPass)
{
	graph pass_graph;
	pass_graph.begin_segment();
	pass_graph.begin_pass(color_pass(key(1), false, 4096));

	EXPECT_TRUE(pass_graph.pass_open());
	pass_graph.end_pass();
	EXPECT_FALSE(pass_graph.pass_open());
}

TEST(MTLPassGraph, TransientDepthCompilesToDontCareAndCountsNoTraffic)
{
	// REVIEW VI §7.5: a memoryless attachment lives only in the pass's tile.
	// Even though the descriptor opens with Unknown, the compiled action is
	// DontCare, and the pass owns no load or store traffic.
	graph pass_graph;
	pass_graph.begin_segment();
	pass_graph.begin_pass(transient_depth_pass(key(1), 16384));

	const graph::store_plan plan = pass_graph.plan_boundary(nullptr);

	EXPECT_FALSE(plan.depth_store);
	EXPECT_EQ(plan.elided_bytes, 0u);
	EXPECT_EQ(pass_graph.store_bytes(), 0u);
	EXPECT_EQ(pass_graph.load_bytes(), 0u);
	EXPECT_EQ(pass_graph.elisions(), 0u);
}

TEST(MTLPassGraph, TransientAttachmentNeverProvesAnOverwrite)
{
	// The next pass's tile-local image has no memory to replace, so it must not
	// let the closing pass drop its store.
	graph pass_graph;
	pass_graph.begin_segment();
	pass_graph.begin_pass(color_pass(key(1), false, 4096));

	const graph::pass_use next = color_pass(key(1), false, 4096, false, true, true);
	const graph::store_plan plan = pass_graph.plan_boundary(&next);

	EXPECT_TRUE(plan.color_store[0]);
	EXPECT_EQ(plan.elided_bytes, 0u);
	EXPECT_EQ(pass_graph.store_bytes(), 4096u);
}

#endif // RSX_ENABLE_METAL4
