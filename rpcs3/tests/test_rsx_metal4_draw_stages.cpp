#include "stdafx.h"

#include "Emu/RSX/MTL/MTLAvailability.h"

#ifdef RSX_ENABLE_METAL4

#include <gtest/gtest.h>

#include "Emu/RSX/MTL/MTLDrawStages.h"

// The draw path's resolve stage (review VI section 7.1).
//
// These tests pin the decisions that used to sit inline in emit_geometry: the
// host topology, the encode mode, and the subrange clamp.  They are pure, so no
// MTL::Device is opened and the file is compiled only on the Metal 4 backend.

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

#endif // RSX_ENABLE_METAL4
