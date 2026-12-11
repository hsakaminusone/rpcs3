#include "stdafx.h"

#include "Emu/RSX/MTL/MTLAvailability.h"

#ifdef RSX_ENABLE_METAL4

#include <gtest/gtest.h>

#include "Emu/RSX/MTL/MTLDrawStages.h"

// The pure half of the draw path.
//
// These tests pin the decisions that used to sit inline in emit_geometry: the
// host topology, the encode mode, the subrange clamp, the vertex upload window
// and the fragment tile grid.  They are pure, so no MTL::Device is opened and
// the file is compiled only on the Metal 4 backend.

namespace
{
	mtl::draw::plan_input input(rsx::primitive_type primitive)
	{
		mtl::draw::plan_input in;
		in.clause_primitive = primitive;
		return in;
	}
}

TEST(MTLDrawStages, ConvertedStripUsesTheListTopology)
{
	mtl::draw::plan_input in = input(rsx::primitive_type::line_strip);
	in.converted_to_list = true;
	EXPECT_EQ(mtl::draw::resolve(in).primitive, rsx::primitive_type::lines);

	in = input(rsx::primitive_type::triangle_strip);
	in.converted_to_list = true;
	EXPECT_EQ(mtl::draw::resolve(in).primitive, rsx::primitive_type::triangles);
}

TEST(MTLDrawStages, UnconvertedStripKeepsItsTopology)
{
	mtl::draw::plan_input in = input(rsx::primitive_type::line_strip);
	in.converted_to_list = false;
	EXPECT_EQ(mtl::draw::resolve(in).primitive, rsx::primitive_type::line_strip);
}

TEST(MTLDrawStages, ConvertedStripIsASingleDraw)
{
	// The visitor joined the expanded groups into one list, so the clause's
	// subranges no longer apply.
	mtl::draw::plan_input in = input(rsx::primitive_type::triangle_strip);
	in.converted_to_list = true;
	in.is_single_draw = false;
	EXPECT_EQ(mtl::draw::resolve(in).mode, mtl::draw::encode_mode::single);
}

TEST(MTLDrawStages, FlatNonPointIsUnrolledToASingleDraw)
{
	mtl::draw::plan_input in = input(rsx::primitive_type::triangle_strip);
	in.flat = true;
	EXPECT_EQ(mtl::draw::resolve(in).mode, mtl::draw::encode_mode::single);
}

TEST(MTLDrawStages, FlatPointsStaysSplit)
{
	// A point is its own provoking vertex, so the flat expansion does not
	// unroll it and the clause subranges still hold.
	mtl::draw::plan_input in = input(rsx::primitive_type::points);
	in.flat = true;
	in.is_single_draw = false;
	EXPECT_EQ(mtl::draw::resolve(in).mode, mtl::draw::encode_mode::ranges);
}

TEST(MTLDrawStages, SingleDrawCommandIsASingleDraw)
{
	mtl::draw::plan_input in = input(rsx::primitive_type::triangles);
	in.is_single_draw = true;
	EXPECT_EQ(mtl::draw::resolve(in).mode, mtl::draw::encode_mode::single);
}

TEST(MTLDrawStages, TrivialInstancedWinsAndCarriesThePassCount)
{
	mtl::draw::plan_input in = input(rsx::primitive_type::triangles);
	in.is_trivial_instanced = true;
	in.is_single_draw = true;
	in.pass_count = 3;

	const mtl::draw::plan plan = mtl::draw::resolve(in);
	EXPECT_EQ(plan.mode, mtl::draw::encode_mode::instanced);
	EXPECT_EQ(plan.instance_count, 3u);
}

TEST(MTLDrawStages, InstancedWithNoPassCountDrawsOnce)
{
	mtl::draw::plan_input in = input(rsx::primitive_type::triangles);
	in.is_trivial_instanced = true;
	in.pass_count = 0;
	EXPECT_EQ(mtl::draw::resolve(in).instance_count, 1u);
}

TEST(MTLDrawStages, ClampUsesTheExpandedHostCount)
{
	// A triangle fan of six guest indices expands to 3*(6-2) = 12 host indices.
	EXPECT_EQ(mtl::draw::clamped_index_count(rsx::primitive_type::triangle_fan, 6, 64, 0, 2), 12u);

	// Native triangles pass through.
	EXPECT_EQ(mtl::draw::clamped_index_count(rsx::primitive_type::triangles, 6, 64, 0, 4), 6u);
}

TEST(MTLDrawStages, ClampStopsAtTheIndexBufferEnd)
{
	// 20 bytes of 16-bit indices leave ten indices; the expanded count is 12.
	EXPECT_EQ(mtl::draw::clamped_index_count(rsx::primitive_type::triangle_fan, 6, 20, 0, 2), 10u);

	// The next range starts at the end, so it cannot be encoded.
	EXPECT_EQ(mtl::draw::clamped_index_count(rsx::primitive_type::triangles, 3, 20, 20, 2), 0u);
	EXPECT_EQ(mtl::draw::clamped_index_count(rsx::primitive_type::triangles, 3, 20, 22, 2), 0u);
}

TEST(MTLDrawStages, ClampRejectsAZeroStride)
{
	EXPECT_EQ(mtl::draw::clamped_index_count(rsx::primitive_type::triangles, 3, 20, 0, 0), 0u);
}

TEST(MTLDrawStages, ClampHandlesALineLoopExpansion)
{
	// A line loop of four indices expands to five host indices.
	EXPECT_EQ(mtl::draw::clamped_index_count(rsx::primitive_type::line_loop, 4, 64, 0, 4), 5u);
}

TEST(MTLDrawStages, WindowCoversTheGuestIndexSpan)
{
	// The upload covers [min, max], not the subrange length.
	mtl::draw::window_input in;
	in.min_index = 5;
	in.max_index = 9;

	const mtl::draw::window window = mtl::draw::stage_window(in);
	EXPECT_EQ(window.base, 5u);
	EXPECT_EQ(window.count, 5u);
}

TEST(MTLDrawStages, WindowAddsTheVertexBaseForARebasedDraw)
{
	mtl::draw::window_input in;
	in.min_index = 5;
	in.max_index = 9;
	in.index_rebase = true;
	in.vertex_data_base_index = 100;

	const mtl::draw::window window = mtl::draw::stage_window(in);
	EXPECT_EQ(window.base, 105u);
	EXPECT_EQ(window.count, 5u);
}

TEST(MTLDrawStages, ConvertedStripKeepsItsBakedBase)
{
	// R3-17: a converted strip already baked the base into every index, so the
	// window must not add it again.
	mtl::draw::window_input in;
	in.min_index = 5;
	in.max_index = 9;
	in.index_rebase = true;
	in.converted_to_list = true;
	in.vertex_data_base_index = 100;

	const mtl::draw::window window = mtl::draw::stage_window(in);
	EXPECT_EQ(window.base, 5u);
	EXPECT_EQ(window.count, 5u);
}

TEST(MTLDrawStages, WindowWrapsAtTheGuestIndexMask)
{
	// The RSX adds and masks the base; the window keeps that wrap.
	mtl::draw::window_input in;
	in.min_index = 0x000FFFFFu;
	in.max_index = 0x000FFFFFu;
	in.index_rebase = true;
	in.vertex_data_base_index = 2;

	const mtl::draw::window window = mtl::draw::stage_window(in);
	EXPECT_EQ(window.base, 1u);
	EXPECT_EQ(window.count, 1u);
}

TEST(MTLDrawStages, CompiledDrawIsNeverTiled)
{
	mtl::draw::tile_input in;
	in.interpreter = false;
	in.width = 3840;
	in.height = 2160;

	EXPECT_FALSE(mtl::draw::plan_tiles(in).active());
}

TEST(MTLDrawStages, RangedDrawTilesByCost)
{
	// Tiling no longer depends on how the clause was split: a subrange draw
	// can cover the whole target, so cost alone decides.
	mtl::draw::tile_input in;
	in.interpreter = true;
	in.width = 3840;
	in.height = 2160;

	EXPECT_TRUE(mtl::draw::plan_tiles(in).active());
}

TEST(MTLDrawStages, TileCostCountsInstances)
{
	// N instances run the fragment shader N times, so they weigh N times in
	// the budget.
	EXPECT_EQ(mtl::draw::tile_cost_for_draw(64, 1), 64u);
	EXPECT_EQ(mtl::draw::tile_cost_for_draw(64, 4), 256u);

	// The clamp is the interpreter's step bound, as for any other cost.
	EXPECT_EQ(mtl::draw::tile_cost_for_draw(4096, 8), 4096u);

	// Metadata that was never filled is not a free program: charging the bound
	// keeps the hang guard armed instead of tiling nothing.
	EXPECT_EQ(mtl::draw::tile_cost_for_draw(0, 1), 4096u);
	EXPECT_EQ(mtl::draw::tile_cost_for_draw(0, 16), 4096u);

	// A zero instance count still runs one instance.
	EXPECT_EQ(mtl::draw::tile_cost_for_draw(128, 0), 128u);
}

TEST(MTLDrawStages, CheapProgramIsNotTiledAtLargeSizes)
{
	mtl::draw::tile_input in;
	in.interpreter = true;
	in.width = 3840;
	in.height = 2160;
	in.cost_per_fragment = 4;

	EXPECT_FALSE(mtl::draw::plan_tiles(in).active());
}

TEST(MTLDrawStages, ExpensiveProgramTilesWhereAPixelBudgetWouldNot)
{
	// 720p is under the old half-million-fragment budget only twice over; at
	// the worst-case cost it still splits, because steps are the budget.
	mtl::draw::tile_input in;
	in.interpreter = true;
	in.width = 1280;
	in.height = 720;
	in.cost_per_fragment = 4096;

	const mtl::draw::tile_plan plan = mtl::draw::plan_tiles(in);
	ASSERT_TRUE(plan.active());

	const u64 tile_steps = (1280u / plan.columns) * (720u / plan.rows) * in.cost_per_fragment;
	EXPECT_LE(tile_steps, u64{ 1 } << 31);
}

TEST(MTLDrawStages, SmallInterpreterDrawIsNotTiled)
{
	mtl::draw::tile_input in;
	in.interpreter = true;
	in.width = 512;
	in.height = 512;

	EXPECT_FALSE(mtl::draw::plan_tiles(in).active());
}

TEST(MTLDrawStages, FullScreenInterpreterDrawIsTiled)
{
	mtl::draw::tile_input in;
	in.interpreter = true;
	in.width = 1280;
	in.height = 720;

	const mtl::draw::tile_plan plan = mtl::draw::plan_tiles(in);
	ASSERT_TRUE(plan.active());

	// Every tile must stay inside the half-million-fragment budget.
	const u64 tile_area = (1280u / plan.columns) * (720u / plan.rows);
	EXPECT_LE(tile_area, 1u << 19);
}

TEST(MTLDrawStages, TileGridIsCappedAtFourPerAxis)
{
	mtl::draw::tile_input in;
	in.interpreter = true;
	in.width = 7680;
	in.height = 4320;

	const mtl::draw::tile_plan plan = mtl::draw::plan_tiles(in);
	EXPECT_EQ(plan.columns, 4u);
	EXPECT_EQ(plan.rows, 4u);
}

TEST(MTLDrawStages, AlignedSubrangeRunsToTheBufferEnd)
{
	const auto span = mtl::draw::aligned_subrange(8, 5, 2, 20);
	EXPECT_FALSE(span.needs_copy);
	EXPECT_EQ(span.length, 12u);
}

TEST(MTLDrawStages, MisalignedSubrangeIsBoundedByItsCopy)
{
	// A 2-byte offset takes the copy path, and the draw's bound is the copy's
	// own length, not the remainder of the original buffer.
	const auto span = mtl::draw::aligned_subrange(2, 5, 2, 20);
	EXPECT_TRUE(span.needs_copy);
	EXPECT_EQ(span.length, 10u);
}

TEST(MTLDrawStages, SubrangePastTheBufferIsEmpty)
{
	const auto span = mtl::draw::aligned_subrange(20, 5, 2, 20);
	EXPECT_FALSE(span.needs_copy);
	EXPECT_EQ(span.length, 0u);
}

#endif // RSX_ENABLE_METAL4
