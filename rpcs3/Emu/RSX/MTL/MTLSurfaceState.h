#pragma once

#include "MTLFormats.h"

#ifdef RSX_ENABLE_METAL4

#include <array>

namespace rsx
{
	struct context;
}

namespace mtl
{
	// One RSX surface identity: a guest address and a guest
	// pitch.  The address is the guest-side identity, not a Metal field.  The
	// pitch is the guest bytes-per-row, distinct from the texture row
	// stride.
	struct surface_attachment
	{
		u32 address = 0;
		u32 pitch = 0;
	};

	// The latched `surface` cluster state.  These registers are the
	// operands that build the attachment set.  The MTL::Texture, the aliasing and
	// the residency belong to the surface store, not here.
	struct surface_state
	{
		rsx::surface_color_format color_format{};
		rsx::surface_depth_format2 depth_format{};
		rsx::surface_antialiasing antialias{};
		rsx::surface_raster_type raster_type{};

		rsx::surface_target color_target{};
		u32 color_target_mask = 0;
		std::array<surface_attachment, 4> color{};
		surface_attachment zeta{};

		u16 clip_width = 0;
		u16 clip_height = 0;

		// The clear values are assigned by the backend's clear() from the decoded
		// draw_state.clear; the region is draw_state.scissor.
		MTL::ClearColor clear_color{};
		// The colour channels the clear actually writes for this format, and whether
		// one MTLLoadActionClear can express them.
		u32 clear_colormask = 0;
		bool clear_color_fast = false;
		f32 clear_depth = 1.0f;
		u8 clear_stencil = 0;
		// A stencil write mask below 0xff makes the stencil clear a partial write, so
		// the pass cannot express it as MTLLoadActionClear and the fill runs instead
		//
		bool clear_stencil_fast = true;

		// Extent.  The surface clip is authoritative; the SET_SURFACE_FORMAT log2
		// fields are not.
		u16 width() const { return clip_width; }
		u16 height() const { return clip_height; }

		u8 sample_count() const;
		u32 color_attachment_count() const;
		bool has_stencil() const;

		// Least guest pitch that holds the surface (invariant 2).  The layout step
		// uses it to correct or to drop a depth surface.
		u32 minimum_color_pitch() const;
		u32 minimum_zeta_pitch() const;
	};

	// Read the core-decoded framebuffer layout.  The window offset and the actual
	// pitch are already applied there, so no register arithmetic happens here.
	surface_state capture_surface_state(const rsx::context& ctx);

	// Set the format, the extent and the sample count on a texture descriptor
	// The caller sets the storage mode and the usage; this fills only the
	// surface's own fields.
	void fill_texture_descriptor(MTL::TextureDescriptor* descriptor, const surface_state& state, bool depth);
}

#endif // RSX_ENABLE_METAL4
