#pragma once

#include "MTLCommandRecorder.h"
#include "MTLHandles.h"

#ifdef RSX_ENABLE_METAL4

#include "Emu/RSX/Common/TextureUtils.h"
#include "Emu/RSX/Utils/rsx_utils.h"

#include <array>
#include <unordered_map>
#include <vector>

namespace mtl
{
	class constants_heap;

	// The built-in scaled copy.  Metal has no 2D engine and Metal 4 has no blit
	// encoder, so a guest transfer that scales, flips or changes width runs as one
	// full-screen draw: the source is sampled with a nearest or linear filter and
	// the destination is the pass's colour attachment.  It is the Metal form of
	// vkCmdBlitImage, and it follows fill_pass for construction, library creation
	// and argument-table use (MTLFill.cpp).
	//
	// The source rectangle reaches the shader as one `blit_values` block, not as
	// setBytes (Metal 4 has none).  The block holds the normalised origin and the
	// *signed* extent, so a flip is a negative extent and the shader has no branch.
	class blit_pass
	{
	public:
		void init(const device& dev, resource_manager& resources);
		void shutdown();

		// Draw `src` onto `dst_area` of `dst`, which becomes the colour attachment
		// of a fresh pass.  The source rectangle arrives in `values` (the normalised
		// origin and signed extent the shader samples), so the pass itself only needs
		// the destination rectangle.  `level`/`slice`/`depth_plane` select the
		// destination subresource: a pass may render a mip level, an array slice or a
		// volume slice directly, so no texture view is needed.  Texels outside
		// `dst_area` are loaded and stored unchanged.
		void scale_image(command_recorder& cmd, MTL::GPUAddress values,
			MTL::Texture* src, MTL::Texture* dst, const areai& dst_area, bool interpolate,
			u32 level = 0, u32 slice = 0, u32 depth_plane = 0);

		// N12: a depth read-back at a host size that differs from the guest grid
		// cannot go through the colour pass (a depth image has no colour view).
		// This is the same full-screen draw with a depth attachment.  Both images
		// are single-sample 2D and carry the same format; a combined depth/stencil
		// format is declined, because the stencil plane has no write here.
		// `src_stencil` is the source's stencil view for a combined depth/stencil
		// image; the pass then writes both attachments.
		bool scale_depth_image(command_recorder& cmd, MTL::GPUAddress values,
			MTL::Texture* src, MTL::Texture* dst, MTL::Texture* src_stencil = nullptr);

		// The frame's resource manager, so an in-place blit can allocate the
		// staging image that breaks the read-write hazard (T5).
		resource_manager* resources() const { return m_resources; }

	private:
		MTL::RenderPipelineState* pipeline(MTL::PixelFormat color_format);
		MTL::RenderPipelineState* depth_pipeline(MTL::PixelFormat depth_format, bool with_stencil);
		MTL::SamplerState* sampler(bool interpolate);

		MTL::Device* m_device = nullptr;
		MTL4::Compiler* m_compiler = nullptr;
		MTL4::CompilerTaskOptions* m_options = nullptr;
		resource_manager* m_resources = nullptr;
		MTL::Library* m_library = nullptr;
		MTL::DepthStencilState* m_depth_off = nullptr;
		MTL::DepthStencilState* m_depth_write = nullptr;
		MTL::DepthStencilState* m_depth_stencil_write = nullptr;
		MTL::SamplerState* m_nearest = nullptr;
		MTL::SamplerState* m_linear = nullptr;
		std::unordered_map<u64, MTL::RenderPipelineState*> m_pipelines;
		std::unordered_map<u64, MTL::RenderPipelineState*> m_depth_pipelines;
	};

	// The value type the shared texture cache holds.  It carries the pass and the
	// frame ring the pass's values come from, so the shared template can call it
	// with nothing but the two images and the rectangles.
	class blitter
	{
	public:
		void bind(blit_pass* pass, constants_heap* constants)
		{
			m_pass = pass;
			m_constants = constants;

			if (pass && pass->resources())
			{
				m_resources = pass->resources();
			}
		}

		// G-15: release the in-place staging images.  They are persistent for the
		// cache's life, so the one owner has to return them before the manager goes.
		void shutdown();

		// The opt-in predicate of the shared upload_scaled_image.  It must not
		// mutate anything, because the caller is deciding whether to run its own
		// CPU fallback.  False means "decline": the transfer stays on the CPU path,
		// which is byte-exact.  `src_surface_bpp`/`dst_surface_bpp` are the guest
		// byte width of the matched surface, or zero when the endpoint is not one.
		// `use_null_region` is the shared code's guest-memory route (a main-memory
		// copy, or a write that overlaps a display buffer): it needs a DMA section,
		// and this backend has none (MTLBlit.cpp).
		bool supports_transfer(const rsx::blit_src_info& src, const rsx::blit_dst_info& dst,
			u8 src_surface_bpp, u8 dst_surface_bpp, bool src_is_depth, bool dst_is_depth,
			bool is_copy_op, bool is_format_convert, bool is_graphics2d,
			bool src_is_tiled, bool dst_is_tiled, bool use_null_region) const;

		// The shared template's blit hook.  `xfer` carries the flips the shared
		// code folded out of the guest descriptor.
		void scale_image(command_recorder& cmd, texture* src, texture* dst,
			areai src_area, areai dst_area, bool interpolate, const rsx::typeless_xfer& xfer) const;

		// The same operation with the images as the cache holds them.  The texture
		// cache uses it for a transfer into a pooled temporary at a mip level, an
		// array slice or a volume slice.
		void scale_image(command_recorder& cmd, MTL::Texture* src, MTL::Texture* dst,
			areai src_area, areai dst_area, bool interpolate,
			u32 level = 0, u32 slice = 0, u32 depth_plane = 0) const;

		// N12: scale a single-sample depth image into a depth image of the guest
		// size, for a read-back above 100% resolution or with host MSAA off.
		bool scale_depth_image(command_recorder& cmd, MTL::Texture* src, MTL::Texture* dst,
			MTL::Texture* src_stencil = nullptr) const;

	private:
		// G-15: the in-place blit's staging image, kept by format and size so a
		// per-flip or per-draw in-place transfer does not add and remove a texture
		// from the residency set every time.  The image is sampled by a view the
		// texture handle caches, so the view survives between uses too.
		struct scratch_image
		{
			std::unique_ptr<texture> image;
			MTL::PixelFormat format = MTL::PixelFormat::PixelFormatInvalid;
			u32 width = 0;
			u32 height = 0;
			u64 serial = 0;
		};

		texture* acquire_scratch(u32 width, u32 height, MTL::PixelFormat format,
			const std::array<MTL::TextureSwizzle, 4>& layout) const;

		blit_pass* m_pass = nullptr;
		constants_heap* m_constants = nullptr;
		resource_manager* m_resources = nullptr;
		// The cache is small on purpose: a title in-place blits a handful of
		// extents, and an entry that stops being used is evicted instead of
		// growing the set.
		static constexpr usz max_scratch_images = 16;
		mutable std::vector<scratch_image> m_scratch_images;
		mutable u64 m_scratch_serial = 0;
	};
}

#endif // RSX_ENABLE_METAL4
