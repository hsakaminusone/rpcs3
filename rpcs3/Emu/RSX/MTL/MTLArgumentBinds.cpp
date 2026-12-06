#include "MTLArgumentBinds.h"

#ifdef RSX_ENABLE_METAL4

#include "MTLInstrumentation.h"

#include "Emu/RSX/Utils/rsx_utils.h"

namespace mtl
{
	// The counts are repeated in the header so it needs no RSX include; assert they
	// have not drifted from the RSX limits (rsx_utils.h:38-39).
	static_assert(static_cast<u32>(fragment_texture_count) == static_cast<u32>(rsx::limits::fragment_textures_count));
	static_assert(static_cast<u32>(vertex_texture_count) == static_cast<u32>(rsx::limits::vertex_textures_count));

	namespace
	{
	}

	void argument_binder::reset()
	{
		m_bound[0] = {};
		m_bound[1] = {};
		m_has_bound[0] = false;
		m_has_bound[1] = false;
		m_interpreter_instructions = {};
		m_interpreter_textures = {};
		m_interpreter_has_textures = {};
		m_interpreter_depth = {};
		m_interpreter_has_depth = {};
	}

	bool argument_binder::bind(MTL4::ArgumentTable* table, bool vertex_stage, const argument_binds& binds, bool bind_textures)
	{
		if (table == nullptr)
		{
			return false;
		}

		const u32 stage = vertex_stage ? 0u : 1u;
		const argument_binds& previous = m_bound[stage];
		// The first bind for a stage has nothing to compare against, so every slot
		// is written; afterwards only a changed value is written.
		const bool first_bind = !m_has_bound[stage];
		bool changed = false;
		// REVIEW VI §7.7: the scope of the table diffing, so a coverage run can
		// report how many encoder-visible writes a draw actually costs.
		u32 unit_writes = 0;
		u32 slot_writes = 0;

		// A slot is written when the stage has never been bound or the value
		// changed, zero included.  Metal 4 captures the table once per draw, when
		// the draw is encoded, not at setArgumentTable and not when the GPU runs
		// it: a value written after setArgumentTable is seen by a later draw, and a
		// value present before an earlier draw is not.  So an unwritten slot keeps
		// the previous draw's binding.  A cleared slot (a disabled vertex stream, a
		// predicate that is no longer set) must therefore be written as zero.
		const auto address = [&](MTL::GPUAddress value, MTL::GPUAddress old, NS::UInteger index)
		{
			if (first_bind || value != old)
			{
				table->setAddress(value, index);
				changed = true;
				++slot_writes;
			}
		};

		const auto stream = [&](MTL::ResourceID value, MTL::ResourceID old, NS::UInteger index)
		{
			// A null texture is a binding, not "nothing to write".  Writing it on
			// the first bind and on a transition clears a stale stream.
			if (first_bind || value._impl != old._impl)
			{
				table->setTexture(value, index);
				changed = true;
				++slot_writes;
			}
		};

		// A unit's image and its state are two entries, and they take different
		// indices: MSL caps the sampler index at 15 while the RSX ABI puts every unit
		// at 12 or above, so the state takes the unit's position inside the stage's
		// texture range (MTLArgumentBinds.h, texture_sampler_index).  A depth-as-
		// texture entry takes one index and no sampler at all (slot_has_sampler),
		// because its MSL form reads the image directly.  The rule lives in the
		// header so the writer and the table shape cannot disagree.
		const auto unit = [&](const texture_bind& value, const texture_bind& old, NS::UInteger texture_slot)
		{
			// Zero is a binding here.  It clears the slot when a unit becomes
			// disabled, or when a new frame slot starts from the null table
			// (DEVIATIONS-TEXTURE.md, B3).  setTexture(null) and
			// setSamplerState(null) are legal; the local probe checked both.
			if (first_bind || value.texture._impl != old.texture._impl)
			{
				table->setTexture(value.texture, texture_slot);
				changed = true;
				++slot_writes;
				++unit_writes;
			}
			if (slot_has_sampler(texture_slot) && (first_bind || value.sampler._impl != old.sampler._impl))
			{
				table->setSamplerState(value.sampler, texture_sampler_index(texture_slot));
				changed = true;
				++slot_writes;
				++unit_writes;
			}
		};

		if (vertex_stage)
		{
			address(binds.vertex_context, previous.vertex_context, vertex_context_slot);
			address(binds.vertex_constants, previous.vertex_constants, vertex_constants_slot);
			stream(binds.vertex_persistent_stream, previous.vertex_persistent_stream, vertex_buffers_slot);
			stream(binds.vertex_volatile_stream, previous.vertex_volatile_stream, vertex_volatile_slot);
			address(binds.vertex_draw_parameters, previous.vertex_draw_parameters, vertex_draw_parameters_slot);
			address(binds.conditional_render_predicate, previous.conditional_render_predicate, conditional_render_predicate_slot);
			address(binds.instancing_lookup, previous.instancing_lookup, instancing_lut_slot);
			address(binds.instancing_constants, previous.instancing_constants, instancing_constants_slot);
			address(binds.vertex_draw_params, previous.vertex_draw_params, vertex_draw_params_slot);

			if (bind_textures)
			{
				for (u32 index = 0; index < vertex_texture_count; ++index)
				{
					unit(binds.vertex_textures[index], previous.vertex_textures[index], vertex_texture_slot(index));
				}
			}
		}
		else
		{
			address(binds.fragment_constants, previous.fragment_constants, fragment_constants_slot);
			address(binds.fragment_state, previous.fragment_state, fragment_state_slot);
			address(binds.fragment_texture_params, previous.fragment_texture_params, fragment_texture_params_slot);
			address(binds.fragment_stipple, previous.fragment_stipple, fragment_stipple_slot);
			address(binds.fragment_blend, previous.fragment_blend, fragment_blend_slot);

			if (bind_textures)
			{
				for (u32 index = 0; index < fragment_texture_count; ++index)
				{
					unit(binds.fragment_textures[index], previous.fragment_textures[index], texture_slot_base + index);
				}

				// The depth-as-texture inputs take one index each and carry no sampler:
				// their MSL form is a separate texture read with read() (REVIEW-FINDINGS.md
				// A9; MTLFragmentProgram.cpp declares them and reads them that way), so the
				// writer binds the image only.
				for (u32 index = 0; index < fragment_texture_count; ++index)
				{
					unit(binds.fragment_stencil[index], previous.fragment_stencil[index], fragment_stencil_slot_base + index);
				}

				unit(binds.fragment_depth_input, previous.fragment_depth_input, fragment_depth_input_slot);
			}
		}

		m_bound[stage] = binds;
		m_has_bound[stage] = true;

		// TODO(excise): level 2; the per-draw table cost §7.7 removes.
		MTL_PROBE_TOTAL(2, "argtable/slot writes", slot_writes);
		MTL_PROBE_TOTAL(2, "argtable/unit writes", unit_writes);
		MTL_PROBE_TOTAL(2, "argtable/binds", 1);

		// Re-binding is not what makes the write visible: the table is captured per
		// draw at encode time, so the caller's re-bind is redundant but harmless.
		// It is kept because it is one call per changed subdraw.
		return changed;
	}

	bool argument_binder::bind_interpreter(MTL4::ArgumentTable* table, bool vertex_stage,
		const argument_binds& binds, const interpreter_bindings& interpreter)
	{
		if (table == nullptr)
		{
			return false;
		}

		// The interpreter draws into its own tables, so nothing else ever writes
		// the compact range; the two caches stay separate.  `bind` writes only the
		// named slots here: the compact sampler arrays own the texture range, and
		// their unit order is baked into the shader (LLD-shader-interpreter §4.2,
		// §7.1).
		bool changed = bind(table, vertex_stage, binds, false);
		const u32 stage = vertex_stage ? 0u : 1u;

		if (interpreter.instructions && m_interpreter_instructions[stage] != interpreter.instructions)
		{
			table->setAddress(interpreter.instructions, texture_slot_base);
			m_interpreter_instructions[stage] = interpreter.instructions;
			changed = true;
		}

		if (!vertex_stage)
		{
			const bool first = !m_interpreter_has_textures[stage];

			for (u32 index = 0; index < interpreter.texture_count; ++index)
			{
				const texture_bind& value = interpreter.textures[index];
				texture_bind& previous = m_interpreter_textures[stage][index];

				if (first || value.texture._impl != previous.texture._impl)
				{
					table->setTexture(value.texture, texture_slot_base + index);
					changed = true;
				}

				if (first || value.sampler._impl != previous.sampler._impl)
				{
					table->setSamplerState(value.sampler, index);
					changed = true;
				}

				previous = value;
			}

			m_interpreter_has_textures[stage] = true;

			// The samplerless depth input is written here because `bind` skips the
			// unit range (and with it this slot) for the interpreter.  A shader that
			// declares it reads it for the depth-bounds test; a shader that does not
			// is unaffected by a null or stale entry, but it is still cleared so a
			// later draw cannot inherit this draw's mirror.
			const bool first_depth = !m_interpreter_has_depth[stage];
			const texture_bind& depth = binds.fragment_depth_input;
			texture_bind& previous_depth = m_interpreter_depth[stage];

			if (first_depth || depth.texture._impl != previous_depth.texture._impl)
			{
				table->setTexture(depth.texture, fragment_depth_input_slot);
				changed = true;
			}

			previous_depth = depth;
			m_interpreter_has_depth[stage] = true;
		}

		return changed;
	}
}

#endif // RSX_ENABLE_METAL4
