#include <gtest/gtest.h>

#include "Emu/RSX/MTL/MTLArgumentBinds.h"
#include "Emu/RSX/MTL/MTLVertexState.h"

// The RSX argument-table slot map (REVIEW VI §7.7).
//
// The map is the contract between the shader the cross-compiler emits and the
// table the binder writes: MSL bakes the index into the declaration, so a moved
// value breaks every cached pipeline rather than failing at runtime.  These
// tests pin the numbers and the space invariants without a Metal device.
#ifdef RSX_ENABLE_METAL4

namespace
{
	constexpr u32 last(u32 base, u32 count)
	{
		return base + count - 1;
	}
}

TEST(MTLArgumentBinds, TheNamedSlotsStayAtTheirAbiValues)
{
	EXPECT_EQ(mtl::fragment_constants_slot, 2u);
	EXPECT_EQ(mtl::fragment_state_slot, 3u);
	EXPECT_EQ(mtl::fragment_texture_params_slot, 4u);
	EXPECT_EQ(mtl::vertex_draw_parameters_slot, 7u);
	EXPECT_EQ(mtl::conditional_render_predicate_slot, 8u);
	EXPECT_EQ(mtl::fragment_stipple_slot, 9u);
	EXPECT_EQ(mtl::texture_slot_base, 12u);
	EXPECT_EQ(mtl::vertex_draw_params_slot, 28u);
	EXPECT_EQ(mtl::fragment_blend_slot, 29u);
	EXPECT_EQ(mtl::fragment_stencil_slot_base, 30u);
	EXPECT_EQ(mtl::fragment_subpass_slot_base, 46u);
	EXPECT_EQ(mtl::fragment_depth_input_slot, 50u);
	EXPECT_EQ(mtl::fill_values_slot, 30u);
}

TEST(MTLArgumentBinds, TextureAndSamplerSpacesFitTheirCaps)
{
	// Every texture unit has a sampler at its position inside the stage range, and
	// the last one stays inside the 16-entry sampler space.
	EXPECT_EQ(mtl::texture_sampler_index(mtl::texture_slot_base), 0u);
	EXPECT_EQ(mtl::texture_sampler_index(last(mtl::texture_slot_base, mtl::fragment_texture_count)),
		mtl::fragment_texture_count - 1);
	EXPECT_LT(mtl::texture_sampler_index(last(mtl::texture_slot_base, mtl::fragment_texture_count)),
		mtl::argument_sampler_count);

	// The texture space must cover every index the bind struct can name.
	EXPECT_LT(last(mtl::texture_slot_base, mtl::fragment_texture_count), mtl::argument_texture_count);
	EXPECT_LT(mtl::fragment_depth_input_slot, mtl::argument_texture_count);
	EXPECT_LT(last(mtl::fragment_stencil_slot_base, mtl::fragment_texture_count), mtl::argument_texture_count);

	// The buffer space must cover the highest buffer slot.
	EXPECT_LT(mtl::fill_values_slot, mtl::argument_buffer_count);
}

TEST(MTLArgumentBinds, OnlyTextureUnitsCarryASampler)
{
	for (u32 slot = mtl::texture_slot_base; slot < mtl::texture_slot_base + mtl::fragment_texture_count; ++slot)
	{
		EXPECT_TRUE(mtl::slot_has_sampler(slot)) << slot;
	}

	// The depth-as-texture inputs are plain read() textures, so they take no
	// sampler entry and must stay outside the unit range.
	for (u32 index = 0; index < mtl::fragment_texture_count; ++index)
	{
		EXPECT_FALSE(mtl::slot_has_sampler(mtl::fragment_stencil_slot_base + index));
	}

	EXPECT_FALSE(mtl::slot_has_sampler(mtl::fragment_depth_input_slot));
	EXPECT_FALSE(mtl::slot_has_sampler(mtl::fragment_constants_slot));
	EXPECT_FALSE(mtl::slot_has_sampler(mtl::vertex_draw_params_slot));
}

TEST(MTLArgumentBinds, VertexAndFragmentUnitRangesMatchTheAbi)
{
	EXPECT_EQ(mtl::vertex_texture_slot(0), mtl::texture_slot_base);
	EXPECT_EQ(mtl::vertex_texture_slot(mtl::vertex_texture_count - 1),
		last(mtl::texture_slot_base, mtl::vertex_texture_count));

	// Both stages share the numeric range because each stage owns its table.
	EXPECT_EQ(mtl::texture_slot_base + mtl::fragment_texture_count - 1, 27u);
	EXPECT_EQ(mtl::vertex_texture_slot(mtl::vertex_texture_count - 1), 15u);
}

#endif // RSX_ENABLE_METAL4
