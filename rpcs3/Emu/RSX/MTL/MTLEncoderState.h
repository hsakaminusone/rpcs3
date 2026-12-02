#pragma once

#include "MTLBlendState.h"
#include "MTLDepthStencil.h"
#include "MTLRasterState.h"
#include "MTLSurfaceState.h"

#ifdef RSX_ENABLE_METAL4

#include <array>

namespace mtl
{
	// The per-draw encoder state (HLD-05 §3.5, corrected for the Metal 4 object
	// model).  Metal 4 keeps every field here on MTL4::RenderCommandEncoder, so none
	// of it enters a cached object (CONFLICTS.md C7).
	//
	// HLD-05 §3.5 lists cull mode and front face as pipeline fields.  That is wrong
	// for Metal 4: MTL4::RenderPipelineDescriptor has no setCullMode, no
	// setFrontFacingWinding, no setTriangleFillMode and no depth/stencil attachment
	// format setters (unlike the older MTL::RenderPipelineDescriptor).  All of those
	// are encoder state in Metal 4, and this unit owns exactly that dynamic set:
	// setCullMode, setFrontFacingWinding, setTriangleFillMode, setDepthClipMode,
	// setDepthBias, setViewport, setScissorRect, setStencilReferenceValues and
	// setBlendColor.
	struct encoder_state
	{
		MTL::CullMode cull_mode = MTL::CullModeNone;
		MTL::Winding winding = MTL::WindingClockwise;
		MTL::TriangleFillMode fill_mode = MTL::TriangleFillModeFill;

		MTL::DepthClipMode depth_clip_mode = MTL::DepthClipModeClip;
		f32 depth_bias = 0.0f;
		f32 depth_slope_scale = 0.0f;

		// N47/M-13: the bias unit differs only for a fixed-point guest target
		// stored on the float Depth32Float the backend allocates.  A guest float
		// target already has that unit, so only the fixed-point format scales the
		// constant term by the compat setting (GLDraw.cpp:263-279,
		// VKDraw.cpp:222-236).
		bool depth_bias_guest_fixed = false;

		// NV4097_SET_DEPTH_BOUNDS (MTLDepthStencil.h).  Dynamic encoder state, like
		// the clip mode.
		f32 depth_bounds_min = 0.0f;
		f32 depth_bounds_max = 1.0f;

		u8 stencil_front = 0;
		u8 stencil_back = 0;

		// The viewport depth range.  False when the range leaves [0,1]: the viewport
		// depth range is clamped, so the vertex shader owns those values
		// (LLD-raster invariant 4).
		bool has_clip_range = false;
		f64 znear = 0.0;
		f64 zfar = 1.0;

		std::array<f32, 4> blend_color{};

		// The attachment extent, which sets the viewport rectangle
		// (LLD-raster §3.1, invariant 1).  clip_width/height are guest pixels;
		// raster_width/height are the same extent after resolution scaling, which
		// is what the attachments and therefore the viewport actually are
		// (VKGSRender.cpp:1312-1326).
		u16 clip_width = 0;
		u16 clip_height = 0;
		u16 raster_width = 0;
		u16 raster_height = 0;

		// The depth-stencil latch.  Metal 4 reaches depth state only through
		// setDepthStencilState, so the latch is the key of a cached object and the
		// cache, not the encoder, owns the compare function and the write flag
		// (CONFLICTS.md C7).
		depth_stencil_state depth_stencil{};
	};

	// The per-draw encoder state.  Two captures are equal when every field the
	// encoder setters consume is equal, so the draw path can skip the setters the
	// previous draw already applied to the same encoder (QW4/P-3).
	bool operator==(const encoder_state& a, const encoder_state& b);

	// Capture the per-draw encoder state from the core-decoded draw state.  It
	// composes the latches in MTLRasterState, MTLDepthStencil and MTLBlendState; it
	// does not re-read the register file.  `emulate_depth_range` is the draw's
	// RSX_SHADER_CONTROL_EMULATE_DEPTH_RANGE, which only the caller holds.
	encoder_state capture_encoder_state(const rsx::context& ctx, bool emulate_depth_range,
		const rsx::surface_scaling_config_t* scaling = nullptr);

	// Apply the state to the open encoder.  The scissor is the caller's: it comes
	// from graph_engine::resolve_scissor, which owns the viewport-rect intersection,
	// the window clamp and the invalid case (MTLRasterState.h).  `previous` is the
	// state the same encoder already carries; when it is non-null only the changed
	// fields are re-applied (QW4/P-3).
	void apply_encoder_state(MTL4::RenderCommandEncoder* encoder, const encoder_state& state, const MTL::ScissorRect& scissor, depth_stencil_cache& depth_cache,
		const encoder_state* previous = nullptr, const MTL::ScissorRect* previous_scissor = nullptr);
}

#endif // RSX_ENABLE_METAL4
