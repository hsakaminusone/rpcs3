#pragma once

#include "MTLCommandRecorder.h"
#include "MTLFormats.h"
#include "MTLHandles.h"

#ifdef RSX_ENABLE_METAL4

#include "Emu/RSX/Common/surface_utils.h"

namespace mtl
{
	class blitter;
	// The guest rows a surface write-back touches (surface_store.h:995-1014).  The
	// shared code hands the backend a byte range, so the first and last row can be
	// partial and the offset inside the first row is arbitrary.
	struct surface_write_range
	{
		u32 first_row = 0;
		u32 rows = 0;
		u32 row_offset = 0;
		u32 bytes = 0;
	};

	// Clip a byte range of the surface to the rows it covers.  rows == 0 means
	// the range lies outside the surface and there is nothing to copy.
	surface_write_range clip_surface_write_range(u32 src_offset, u32 write_length, u32 pitch, u32 height);

	// One RSX surface (HLD-02 §3.2).  The surface *is* the image handle, because the
	// generic store recovers a surface from an image pointer (surface_store.h:391).
	// The guest bytes stay canonical, so this object is the Metal projection of a
	// guest range (HLD-02 §2.1).
	class surface : public texture, public rsx::render_target_descriptor<texture*>
	{
	public:
		explicit surface(resource_manager& resources, blitter* engine = nullptr) : texture(&resources), m_blitter(engine) {}

		texture* get_surface(rsx::surface_access access_type) override;
		bool is_depth_surface() const override { return m_depth; }

		u8 samples() const { return static_cast<u8>(sample_count()); }
		rsx::format_class format_class() const override { return rsx::classify_format(get_gcm_format()); }

		// The scaled extent test the store uses to match an existing surface
		// (surface_store.h:498).
		bool matches_dimensions(u16 width_, u16 height_) const
		{
			const auto [scaled_w, scaled_h] = rsx::apply_resolution_scale<true>(resolution_scaling_config, width_, height_);
			return scaled_w == width() && scaled_h == height();
		}

		// Make the contents valid for the access that follows (surface_store.h:1114).
		// Encoder boundaries and barriers belong to the pass scheduler (HLD-03 §2.4),
		// so this function moves the data only.
		void memory_barrier(command_recorder& cmd, rsx::surface_access access_type);
		void read_barrier(command_recorder& cmd) { memory_barrier(cmd, rsx::surface_access::shader_read); }
		void write_barrier(command_recorder& cmd) { memory_barrier(cmd, rsx::surface_access::shader_write); }

		void create_color(u32 address, rsx::surface_color_format format, u16 width, u16 height, u16 pitch, rsx::surface_antialiasing antialias, const rsx::surface_scaling_config_t& scaling);
		void create_depth(u32 address, rsx::surface_depth_format2 format, u16 width, u16 height, u16 pitch, rsx::surface_antialiasing antialias, const rsx::surface_scaling_config_t& scaling);

		// The depth-input mirror (REALISATION.md, "The depth/stencil-as-texture
		// cluster").  A render pass cannot read the texture it holds as its depth
		// attachment, so the emulated depth compare samples a copy.  The mirror
		// shares the depth surface's format, extent and sample count, and is made on
		// first use because most depth surfaces never need it.
		texture* depth_mirror();

		// The depth generation the mirror was filled from, and the mirror's id.
		// A mirror that already holds the current write skips the copy and the
		// pass split it opens (P-6).
		//
		// C-2: the shared write_serial is not a depth generation.  surface_store
		// returns early once write_tag >= cache_tag, so only the first write after
		// a framebuffer bind bumps it; a later draw that writes depth with the
		// same bound framebuffer would leave the mirror stale.  This counter is
		// bumped by every GPU write that can change the stored depth (see
		// note_depth_write()).
		u64 m_depth_mirror_serial = ~0ull;
		MTL::ResourceID m_depth_mirror_id{};
		u64 m_depth_generation = 0;
		// PF-5: the render pass the mirror was filled for.  A depth write inside
		// the pass bumps the generation, but the pass cannot read its own
		// attachment, so the mirror is not copied again until the next pass.
		u32 m_depth_mirror_pass = ~0u;

		// True when the mirror already holds the current depth generation.
		bool depth_mirror_is_current() const { return m_depth_mirror_serial == m_depth_generation && m_depth_mirror_id._impl; }
		bool depth_mirror_ready() const { return m_depth_mirror_id._impl != 0; }
		u32 depth_mirror_pass() const { return m_depth_mirror_pass; }

		// Every GPU write to the depth surface (draw, clear, upload, copy,
		// resolve, blit) must call this, or the mirror serves stale depth.
		void note_depth_write() { ++m_depth_generation; }

		// Copy the depth surface into its mirror and return the mirror's resource
		// id.  `pass_serial` is the render pass the mirror will serve; a second
		// request for the same pass returns the existing copy instead of splitting
		// the pass again.  The copy runs in its own encoder, so both edges are
		// queue-scope: the depth surface the previous pass wrote, and the mirror
		// this pass reads.
		MTL::ResourceID mirror_depth(command_recorder& cmd, u32 pass_serial);

		// The stencil read of a redirected depth unit is a castable texture view, not
		// a copy (REALISATION.md, "The depth/stencil-as-texture cluster").  The view
		// is `X32_Stencil8`, which is the only castable stencil format: a
		// `Stencil8` view of `Depth32Float_Stencil8` aborts the process, so it is
		// never requested.  Returns null when the surface carries no stencil.
		texture* stencil_view() override;

		// The stencil half of the resolve mosaic, the view the depth unresolve reads
		// (T3).  Same format rules as stencil_view().
		texture* resolve_stencil_view();

		// An invalidated surface is recycled through the shared store's
		// invalidated_resources list.  A Metal 4 command buffer holds no strong
		// reference to the textures it renders into or samples, so a refcount of
		// zero does not mean the GPU is done with the image.  Remember the commit
		// value of the RSX queue that could still reference it, and let the store
		// reuse it once that timeline has reached it (A-3).
		//
		// §7.4: the present timeline is deliberately not stamped here.  Present
		// composes a snapshot, never a live surface (B-5), so a surface has no
		// present use to wait for; the snapshot release carries its own present
		// fence.  Keeping a present value on the surface only made every
		// invalidation wait for the last composition for no correctness gain.
		void stamp_invalidated()
		{
			if (m_resources)
			{
				frame_tag = m_resources->frame_serial();
				rsx_value = m_resources->open_commit_value();
			}
		}

		bool is_reusable_now() const
		{
			return !m_resources || m_resources->rsx_complete(rsx_value);
		}

		// The frame the surface was invalidated in.  Only the trim age reads it.
		u64 frame_tag = 0;
		// The RSX commit value of the last use.  Zero means no recorded work
		// could reference the surface.
		u64 rsx_value = 0;

	private:
		void create(u32 address, u16 width, u16 height, u16 pitch, rsx::surface_antialiasing antialias, const rsx::surface_scaling_config_t& scaling, MTL::PixelFormat format, u8 bpp, bool depth);

		void flush_old_contents(command_recorder& cmd, rsx::surface_access access);
		void initialize_memory(command_recorder& cmd, rsx::surface_access access);
		bool scaled_typeless_copy(command_recorder& cmd, surface* source, const command_recorder::typeless_region& src,
			const command_recorder::typeless_region& dst);
		bool can_scale_typeless(command_recorder& cmd, const surface* source,
			const command_recorder::typeless_region& src, const command_recorder::typeless_region& dst) const;
		void clear_memory(command_recorder& cmd, texture* target);
		bool load_background(command_recorder& cmd);
		bool resolve(command_recorder& cmd);
		bool unresolve(command_recorder& cmd);

		blitter* m_blitter = nullptr;

		bool m_depth = false;
		std::unique_ptr<texture> m_depth_mirror;
		std::unique_ptr<texture> m_stencil_view;
		std::unique_ptr<texture> m_resolve_stencil_view;
	};
}

#endif // RSX_ENABLE_METAL4
