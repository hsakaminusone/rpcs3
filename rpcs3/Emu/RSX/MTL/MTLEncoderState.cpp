#include "MTLEncoderState.h"

#ifdef RSX_ENABLE_METAL4

#include "Emu/RSX/Core/RSXContext.h"
#include "Emu/RSX/Utils/rsx_utils.h"
#include "Emu/system_config.h"

#include <tuple>

namespace mtl
{
	encoder_state capture_encoder_state(const rsx::context& ctx, bool emulate_depth_range,
		const rsx::surface_scaling_config_t* scaling)
	{
		// One latch per cluster; the helpers consume it instead of re-reading the
		// register file.
		const raster_state raster = capture_raster_state(ctx);
		const surface_state surface = capture_surface_state(ctx);

		encoder_state state;
		state.cull_mode = capture_cull_mode(raster);
		state.winding = capture_front_face(raster);
		state.fill_mode = capture_fill_mode(raster);

		state.depth_clip_mode = capture_depth_clip_mode(ctx.draw_state.depth_stencil);

		// The helper writes both out-params; keep the defaults when the offset is
		// off (LLD-raster §3.4, invariant 6).
		f32 depth_bias = 0.0f;
		f32 depth_slope_scale = 0.0f;
		if (capture_depth_bias(raster, depth_bias, depth_slope_scale))
		{
			state.depth_bias = depth_bias;
			state.depth_slope_scale = depth_slope_scale;
		}

		const stencil_references references = capture_stencil_references(ctx.draw_state.depth_stencil);
		state.stencil_front = references.front;
		state.stencil_back = references.back;

		const depth_bounds bounds = capture_depth_bounds(ctx.draw_state.depth_stencil, emulate_depth_range);
		state.depth_bounds_min = bounds.min;
		state.depth_bounds_max = bounds.max;

		// The guest clip range is recorded for the state dump only.  The shader
		// already emits window z, so the viewport stays [0, 1] (C19).
		state.has_clip_range = capture_clip_range(raster, state.znear, state.zfar);

		// The decoded constant is only valid while blending is enabled; the value is
		// unused otherwise and already defaults to zero.
		state.blend_color = ctx.draw_state.blend.constant_color;

		state.clip_width = surface.clip_width;
		state.clip_height = surface.clip_height;

		state.raster_width = surface.clip_width;
		state.raster_height = surface.clip_height;
		if (scaling)
		{
			std::tie(state.raster_width, state.raster_height) =
				rsx::apply_resolution_scale<true>(*scaling, surface.clip_width, surface.clip_height);
		}

		state.depth_stencil = capture_depth_stencil_state(ctx.draw_state.depth_stencil);

		// N47/M-13: the fixed-point z24s8 guest format has a constant bias unit,
		// while the backend stores it as Depth32Float_Stencil8 whose bias unit is
		// an ulp.  That is the format the compat scale exists for.
		state.depth_bias_guest_fixed = ctx.fb.layout.depth_format == rsx::surface_depth_format2::z24s8_uint;

		return state;
	}

	bool operator==(const encoder_state& a, const encoder_state& b)
	{
		return a.cull_mode == b.cull_mode &&
			a.winding == b.winding &&
			a.fill_mode == b.fill_mode &&
			a.depth_clip_mode == b.depth_clip_mode &&
			a.depth_bias == b.depth_bias &&
			a.depth_slope_scale == b.depth_slope_scale &&
			a.depth_bias_guest_fixed == b.depth_bias_guest_fixed &&
			a.depth_bounds_min == b.depth_bounds_min &&
			a.depth_bounds_max == b.depth_bounds_max &&
			a.stencil_front == b.stencil_front &&
			a.stencil_back == b.stencil_back &&
			a.blend_color == b.blend_color &&
			a.clip_width == b.clip_width &&
			a.clip_height == b.clip_height &&
			a.raster_width == b.raster_width &&
			a.raster_height == b.raster_height &&
			a.depth_stencil == b.depth_stencil;
	}

	void apply_encoder_state(MTL4::RenderCommandEncoder* encoder, const encoder_state& state, const MTL::ScissorRect& scissor, depth_stencil_cache& depth_cache,
		const encoder_state* previous, const MTL::ScissorRect* previous_scissor)
	{
		if (encoder == nullptr)
		{
			return;
		}

		// QW4/P-3: when the encoder already carries the previous draw's state, only
		// the fields that changed are re-applied.  A fresh encoder passes null and
		// gets every field.
		const bool full = previous == nullptr;
		const auto changed = [&](auto member) { return full || (state.*member) != (previous->*member); };

		if (full || !(state.depth_stencil == previous->depth_stencil))
		{
			apply_depth_stencil_state(encoder, depth_cache, state.depth_stencil);
		}

		if (changed(&encoder_state::cull_mode))
		{
			encoder->setCullMode(state.cull_mode);
		}

		if (changed(&encoder_state::winding))
		{
			encoder->setFrontFacingWinding(state.winding);
		}

		if (changed(&encoder_state::fill_mode))
		{
			encoder->setTriangleFillMode(state.fill_mode);
		}

		if (changed(&encoder_state::depth_clip_mode))
		{
			encoder->setDepthClipMode(state.depth_clip_mode);
		}

		// The RSX depth-bounds test has no usable native path on this driver.  The
		// encoder setter reaches -[AGXG17FamilyRenderContext_mtlnext
		// setDepthTestMinBound:maxBound:] and traps there (EXC_BREAKPOINT, SIGTRAP;
		// crash report 2026-10-18 01:07, frame 0), which is the design's position:
		// LLD-depth-rop §3.4 maps the test to a fragment-shader discard fed by
		// fragment constants and §4 records the drop as the bring-up fallback, the
		// same fallback the VK path takes on a device without support
		// (VKPipelineCompiler.cpp:118-125).  The captured bounds stay in the state,
		// unread until that epilogue lands.

		// The RSX has no depth-bias clamp term (LLD-raster §3.4).  A depth-stencil
		// target is stored as Depth32Float, whose bias unit is one ulp at the
		// primitive's maximum depth rather than D24's constant step, so a title that
		// z-fights can scale the guest factor here (D3).
		//
		// N47/M-13: only the constant term has a different unit, and only on the
		// fixed-point guest target.  Scaling the slope factor as well, or scaling
		// for a target the setting does not describe, changed offsets on every
		// format (GLDraw.cpp:263-279, VKDraw.cpp:222-236).
		if (full || state.depth_bias != previous->depth_bias ||
			state.depth_slope_scale != previous->depth_slope_scale ||
			state.depth_bias_guest_fixed != previous->depth_bias_guest_fixed)
		{
			const f32 bias_scale = state.depth_bias_guest_fixed ? g_cfg.video.metal_depth_bias_scale.get() : 1.0f;
			encoder->setDepthBias(state.depth_bias * bias_scale, state.depth_slope_scale, 0.0f);
		}

		if (full || state.stencil_front != previous->stencil_front || state.stencil_back != previous->stencil_back)
		{
			encoder->setStencilReferenceValues(state.stencil_front, state.stencil_back);
		}

		if (full || state.blend_color != previous->blend_color)
		{
			encoder->setBlendColor(state.blend_color[0], state.blend_color[1], state.blend_color[2], state.blend_color[3]);
		}

		// The viewport rectangle is the surface clip scaled to the attachment
		// extent; the RSX viewport transform lives in the vertex env
		// (LLD-raster §3.1, invariant 1), and the rectangle carries the one
		// clip-space Y flip (invariant 2).
		// The vertex shader already applied the RSX z transform
		// (_EMULATE_ZCLIP_XFORM_*), so gl_Position carries window z.  Applying the
		// guest clip range again on the viewport would transform it twice; Metal
		// has no unrestricted depth range, so the viewport is always [0, 1] (C19).
		if (full || state.raster_width != previous->raster_width || state.raster_height != previous->raster_height)
		{
			constexpr f64 znear = 0.0;
			constexpr f64 zfar = 1.0;
			encoder->setViewport(build_viewport(state.raster_width, state.raster_height, znear, zfar));
		}

		if (full || previous_scissor == nullptr ||
			scissor.x != previous_scissor->x || scissor.y != previous_scissor->y ||
			scissor.width != previous_scissor->width || scissor.height != previous_scissor->height)
		{
			encoder->setScissorRect(scissor);
		}
	}
}

#endif // RSX_ENABLE_METAL4
