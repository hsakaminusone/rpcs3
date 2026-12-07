#include "MTLSurface.h"
#include "MTLInstrumentation.h"
#include "MTLStats.h"

#ifdef RSX_ENABLE_METAL4

#include "MTLBarrier.h"
#include "MTLBlit.h"

#include "Emu/RSX/Common/TextureUtils.h"

#include "util/logs.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
#include <vector>

namespace mtl
{
	// A content transfer fills a surface in its own encoder.  The heaps are untracked
	// and Metal 4 encoders may overlap, so the transfer must complete before the
	// encoder that next samples or loads the surface (HLD-03 §3.2).  The producer
	// form is the one a render pass can encode: its own tile store follows the
	// barrier, so the consumer form would leave the window the resolve path already
	// closes this way (REVIEW-FINDINGS.md, B6).
	static void emit_content_barrier(MTL4::CommandEncoder* encoder, [[maybe_unused]] const surface& target, [[maybe_unused]] const char* reason)
	{
		// TODO(excise): level 2; a surface content transfer crossed a queue edge.
		MTL_PROBE_LATCH(2, "sync/barrier content transfer");
		// TODO(excise): level 3; which surface a content transfer filled.  A smear
		// on a surface is either the transfer itself or a consumer that reads it
		// too early, and only the address and the extent tell the two apart.
		MTL_NOTE(3, "Metal 4: content transfer %s, address 0x%x, %ux%u, pitch %u, bpp %u",
			reason, target.base_addr, target.width(), target.height(), target.rsx_pitch, target.get_bpp());
		emit_producer_barrier(encoder, barrier_spec{ MTL::StageAll, MTL::StageAll });
	}

	texture* surface::get_surface(rsx::surface_access access_type)
	{
		if (sample_count() == 1 || !access_type.is_transfer())
		{
			return this;
		}

		// A transfer access reads the resolved data, because the multisample image is
		// not a transfer source (texture_cache_helpers.h:752-761).
		return resolve_surface.get();
	}

	void surface::create(u32 address, u16 width, u16 height, u16 pitch, rsx::surface_antialiasing antialias, const rsx::surface_scaling_config_t& scaling, MTL::PixelFormat format, u8 bpp, bool depth)
	{
		// TODO(excise): level 1; block timer.
		MTL_PERF_SCOPE(1, "surface/create");
		m_depth = depth;
		surface_width = width;
		surface_height = height;
		set_resolution_scaling_config(scaling);

		// The cached views belong to the previous image.  A reused surface object
		// can be re-created at a new extent, and a view of the old image would keep
		// serving the old layout (T3).
		m_depth_mirror.reset();
		m_stencil_view.reset();
		m_resolve_stencil_view.reset();

		// The guest AA mode is always reported, so get_spp() stays the guest sample
		// count (surface_store.h:646).  The host sample count follows the video
		// configuration.
		set_aa_mode(antialias);

		const u8 requested_samples = (g_cfg.video.antialiasing_level == msaa_level::_auto) ? rsx::get_format_sample_count(antialias) : 1;
		const u8 host_samples = m_resources->supported_sample_count(requested_samples);
		sample_layout = (host_samples > 1) ? rsx::surface_sample_layout::ps3 : rsx::surface_sample_layout::null;

		// The guest row and the Metal row are two different numbers (HLD-02 §2.3).
		// native_pitch is the exploded row, because get_bpp() divides it by the
		// sampled width (surface_utils.h:256).
		rsx_pitch = pitch;
		native_pitch = static_cast<u32>(width) * bpp * samples_x;
		queue_tag(address);

		const auto [scaled_w, scaled_h] = rsx::apply_resolution_scale<true>(scaling, width, height);

		MTL::TextureDescriptor* descriptor = MTL::TextureDescriptor::alloc()->init();
		descriptor->setTextureType(host_samples > 1 ? MTL::TextureType2DMultisample : MTL::TextureType2D);
		descriptor->setPixelFormat(format);
		descriptor->setWidth(scaled_w);
		descriptor->setHeight(scaled_h);
		descriptor->setSampleCount(host_samples);
		// Apple disables lossless compression when PixelFormatView is set (C20), so
		// the bit is granted only to the images that actually change their component
		// layout: the stencil half of a combined depth-stencil surface
		// (MTLSurface.cpp, stencil_view).  The channel-swizzle view (MTLHandles.cpp,
		// get_view) keeps the pixel format, and an sRGB view is not a layout change
		// in Apple's classification, so neither needs it (R3-39).
		MTL::TextureUsage usage = MTL::TextureUsageRenderTarget | MTL::TextureUsageShaderRead;

		if (m_depth && rsx::is_depth_stencil_format(get_surface_depth_format()))
		{
			usage |= MTL::TextureUsagePixelFormatView;
		}

		descriptor->setUsage(usage);
		assign(m_resources->new_texture(descriptor, MTL::StorageModePrivate));

		// The resolved image persists and stays samplable (HLD-02 §2.2).  It is the
		// guest sample mosaic, not an average: width*samples_x by height*samples_y,
		// single-sample (T3).
		if (host_samples > 1)
		{
			descriptor->setTextureType(MTL::TextureType2D);
			descriptor->setSampleCount(1);
			descriptor->setWidth(scaled_w * samples_x);
			descriptor->setHeight(scaled_h * samples_y);

			// A colour mosaic is written by a compute kernel, a depth mosaic by a
			// render pass; both are read back by shader code.  Only the stencil half
			// of a combined depth mosaic needs a view that changes the component
			// layout; a colour mosaic's sRGB view does not (R3-39).
			MTL::TextureUsage resolve_usage = MTL::TextureUsageRenderTarget | MTL::TextureUsageShaderRead;

			if (!depth && get_packed_word_layout(descriptor->pixelFormat()) == packed_word_layout::none)
			{
				// M-8: a packed mosaic is written by the colour render pass, so it
				// needs no ShaderWrite.  Granting it disabled lossless compression
				// for no benefit.
				resolve_usage |= MTL::TextureUsageShaderWrite;
			}
			else if (rsx::is_depth_stencil_format(get_surface_depth_format()))
			{
				resolve_usage |= MTL::TextureUsagePixelFormatView;
			}

			descriptor->setUsage(resolve_usage);
			resolve_surface = std::make_unique<texture>(m_resources);
			resolve_surface->assign(m_resources->new_texture(descriptor, MTL::StorageModePrivate));
		}

		descriptor->release();

		// Guest memory holds the contents until a draw writes the surface (HLD-02 §2.1).
		memory_usage_flags = rsx::surface_usage_flags::attachment;
		state_flags = rsx::surface_state_flags::erase_bkgnd;
	}

	void surface::create_color(u32 address, rsx::surface_color_format format, u16 width, u16 height, u16 pitch, rsx::surface_antialiasing antialias, const rsx::surface_scaling_config_t& scaling)
	{
		set_format(format);
		create(address, width, height, pitch, antialias, scaling, mtl::get_surface_color_format(format), rsx::get_format_block_size_in_bytes(format), false);

		// The guest channel meaning of the format, so a sampled surface returns the
		// channels the guest wrote (DEVIATIONS-SURFACE.md, S7).  The resolve image
		// carries the same format and therefore the same map.
		const std::array<MTL::TextureSwizzle, 4> layout = mtl::get_surface_component_layout(format);
		set_native_component_layout(layout);

		if (resolve_surface)
		{
			resolve_surface->set_native_component_layout(layout);
		}
	}

	void surface::create_depth(u32 address, rsx::surface_depth_format2 format, u16 width, u16 height, u16 pitch, rsx::surface_antialiasing antialias, const rsx::surface_scaling_config_t& scaling)
	{
		set_format(format);
		create(address, width, height, pitch, antialias, scaling, mtl::get_surface_depth_format(format), rsx::get_format_block_size_in_bytes(format), true);
	}

	texture* surface::depth_mirror()
	{
		if (!m_depth)
		{
			return nullptr;
		}

		if (m_depth_mirror)
		{
			return m_depth_mirror.get();
		}

		// The copy that fills the mirror must match the source format and sample
		// count, so the mirror repeats both, and the read is a shader read with no
		// sampler.
		MTL::TextureDescriptor* descriptor = MTL::TextureDescriptor::alloc()->init();
		descriptor->setTextureType(sample_count() > 1 ? MTL::TextureType2DMultisample : MTL::TextureType2D);
		descriptor->setPixelFormat(pixel_format());
		descriptor->setWidth(width());
		descriptor->setHeight(height());
		descriptor->setSampleCount(sample_count());
		descriptor->setUsage(MTL::TextureUsageShaderRead);

		m_depth_mirror = std::make_unique<texture>(m_resources);
		m_depth_mirror->assign(m_resources->new_texture(descriptor, MTL::StorageModePrivate));
		descriptor->release();
		m_depth_mirror_serial = ~0ull;
		m_depth_mirror_id = {};

		return m_depth_mirror.get();
	}

	texture* surface::stencil_view()
	{
		// Only the combined float-stencil format has a castable stencil view.
		if (!m_depth || pixel_format() != MTL::PixelFormat::PixelFormatDepth32Float_Stencil8)
		{
			return nullptr;
		}

		if (m_stencil_view)
		{
			return m_stencil_view.get();
		}

		m_stencil_view = std::make_unique<texture>(m_resources);
		m_stencil_view->assign(value()->newTextureView(MTL::PixelFormat::PixelFormatX32_Stencil8));

		return m_stencil_view.get();
	}

	texture* surface::resolve_stencil_view()
	{
		if (!m_depth || !resolve_surface ||
			pixel_format() != MTL::PixelFormat::PixelFormatDepth32Float_Stencil8)
		{
			return nullptr;
		}

		if (m_resolve_stencil_view)
		{
			return m_resolve_stencil_view.get();
		}

		m_resolve_stencil_view = std::make_unique<texture>(m_resources);
		m_resolve_stencil_view->assign(resolve_surface->value()->newTextureView(MTL::PixelFormat::PixelFormatX32_Stencil8));

		return m_resolve_stencil_view.get();
	}

	MTL::ResourceID surface::mirror_depth(command_recorder& cmd)
	{
		texture* mirror = depth_mirror();
		if (!mirror)
		{
			return {};
		}

		// The mirror is only stale when something wrote the depth surface since
		// the copy.  Several draws in one pass share one mirror; a depth-writing
		// draw or a clear bumps the generation and the next depth-bounds draw
		// copies again (C-2).
		if (m_depth_mirror_serial == m_depth_generation && m_depth_mirror_id._impl)
		{
			return m_depth_mirror_id;
		}

		MTL4::ComputeCommandEncoder* encoder = cmd.open_compute();
		if (!encoder)
		{
			return {};
		}

		// The copy reads the surface the previous pass wrote, and this pass reads the
		// mirror, so both edges cross an encoder and are queue-scope.
		emit_queue_barrier(encoder, barrier_spec{ MTL::StageAll, MTL::StageBlit, MTL4::VisibilityOptionDevice, true });
		encoder->copyFromTexture(value(), 0, 0,
			MTL::Origin::Make(0, 0, 0), MTL::Size::Make(width(), height(), 1),
			mirror->value(), 0, 0, MTL::Origin::Make(0, 0, 0));

		m_depth_mirror_serial = m_depth_generation;
		m_depth_mirror_id = mirror->resource_id();
		return m_depth_mirror_id;
	}

	void surface::memory_barrier(command_recorder& cmd, rsx::surface_access access_type)
	{
		// Metal resources are always visible to the GPU and nothing is spilled,
		// so a reference is not an access.  Content initialisation belongs to the
		// access that needs it: the draw's write barrier, the clear's barrier for
		// an attachment the clear does not define, and the transfer/read barrier
		// for a sample or a copy.  This is the same position GL and Vulkan take
		// (GLRenderTargets.cpp:487-493, VKRenderTargets.cpp:948-958); doing the
		// load or clear here initialised every attachment at bind, including the
		// ones a full clear was about to overwrite (P-15).
		if (access_type == rsx::surface_access::gpu_reference)
		{
			return;
		}

		// A surface that is still flagged ready may have had its guest backing
		// rewritten behind our back (CPU writes, a texture upload, or another
		// surface aliasing the range).  The shared store can only tell us that
		// through force_data_load; the read-buffers configuration asks for the
		// same test for every attachment.  VK/GL fold both into this check
		// (VKRenderTargets.cpp:960-974, GLRenderTargets.cpp:498-507); without it
		// the host image keeps serving contents the guest no longer holds.
		const bool read_buffers_config = is_depth_surface()
			? !!g_cfg.video.read_depth_buffer
			: !!g_cfg.video.read_color_buffers;
		const bool should_read_buffers =
			(state_flags & rsx::surface_state_flags::force_data_load) || read_buffers_config;

		if (should_read_buffers &&
			last_use_tag &&
			state_flags == rsx::surface_state_flags::ready &&
			!test())
		{
			state_flags |= rsx::surface_state_flags::erase_bkgnd;
		}

		if (old_contents.empty())
		{
			if (state_flags & rsx::surface_state_flags::erase_bkgnd)
			{
				initialize_memory(cmd, access_type);
				on_write(rsx::get_shared_tag(), static_cast<rsx::surface_state_flags>(msaa_flags));
			}

			// The guest reads the mosaic, so a surface a pass wrote is resolved on
			// demand.  A shader write consumes the other direction: a CPU-loaded
			// surface is scattered into the multisampled image before the draw.
			if (msaa_flags & rsx::surface_state_flags::require_resolve)
			{
				if (access_type.is_transfer())
				{
					resolve(cmd);
				}
			}
			else if (msaa_flags & rsx::surface_state_flags::require_unresolve)
			{
				if (access_type == rsx::surface_access::shader_write)
				{
					unresolve(cmd);
				}
			}

			return;
		}

		flush_old_contents(cmd, access_type);
	}

	void surface::flush_old_contents(command_recorder& cmd, rsx::surface_access access)
	{
		// TODO(excise): level 1; block timer.
		MTL_PERF_SCOPE(1, "surface/flush old");
		// TODO(excise): level 2; the surface write-back stream (area G).
		MTL_PROBE_LATCH(2, "surface/flush old");
		texture* target = get_surface(rsx::surface_access::transfer_read);
		const u32 first = prepare_rw_barrier_for_transfer(this);

		// The destination mosaic may be missing the writes of earlier passes.  A
		// partial copy leaves the rest of it in place, so it must be brought
		// forward first (VKRenderTargets.cpp:1099-1104).
		if (msaa_flags & rsx::surface_state_flags::require_resolve)
		{
			resolve(cmd);
		}

		// The sample rects are the guest layout the copies operate on (T3).
		const auto to_samples = [](surface* object, areai& rect)
		{
			if (object->sample_count() > 1)
			{
				object->transform_pixels_to_samples(rect);
			}
		};

		// An intact destination accepts every incoming source; otherwise a source
		// that no longer holds its own data must not be blended in
		// (VKRenderTargets.cpp:1049-1054).
		const bool accept_all = last_use_tag && test();

		// The background is installed at most once, whether the predicate pass
		// asks for it or a covering copy is refused at encode time (R3-18).
		bool initialised = false;

		// The transfers land on top of the background, so it is initialised first,
		// unless one of them supplies every texel (VKRenderTargets.cpp:1073-1087).
		// Only a source the recorder can actually copy may suppress the background:
		// a refused copy leaves heap garbage, which is the blocks-and-rectangles
		// regression (N5).
		if (state_flags & rsx::surface_state_flags::erase_bkgnd)
		{
			bool covered = false;

			for (u32 index = first; index < old_contents.size() && !covered; ++index)
			{
				auto& region = old_contents[index];
				surface* source = static_cast<surface*>(region.source);
				if (!source || !source->value() || (!accept_all && !source->test()))
				{
					continue;
				}

				region.init_transfer(this);
				areai src = region.src_rect();
				areai dst = region.dst_rect();
				to_samples(source, src);
				to_samples(this, dst);
				covered = (dst.x1 == 0 && dst.y1 == 0 &&
					static_cast<u32>(dst.x2) == target->value()->width() &&
					static_cast<u32>(dst.y2) == target->value()->height());

				if (covered)
				{
					command_recorder::typeless_region src_region{};
					src_region.image = source->get_surface(rsx::surface_access::transfer_read)->value();
					src_region.rect = src;
					src_region.depth = source->is_depth_surface();
					src_region.depth_format = source->get_surface_depth_format();

					command_recorder::typeless_region dst_region{};
					dst_region.image = target->value();
					dst_region.rect = dst;
					dst_region.depth = m_depth;
					dst_region.depth_format = get_surface_depth_format();

					covered = cmd.can_copy_typeless(src_region, dst_region) ||
						can_scale_typeless(cmd, source, src_region, dst_region);
				}
			}

			if (covered)
			{
				state_flags &= ~rsx::surface_state_flags::erase_bkgnd;
				msaa_flags = rsx::surface_state_flags::ready;
			}
			else
			{
				// L-22: the initialisation follows the access that asked for the
				// barrier.  Forcing memory_write skipped the resolve image for a
				// predicate-pass read, which left stale samples in it.
				initialize_memory(cmd, access);
				initialised = true;
			}
		}

		// The sources must be resolved before the copy encoder opens: a depth
		// resolve is its own render pass and would close the encoder the copies
		// share (T3).
		for (u32 index = first; index < old_contents.size(); ++index)
		{
			surface* source = static_cast<surface*>(old_contents[index].source);

			if (source && source->value() && (accept_all || source->test()))
			{
				source->memory_barrier(cmd, rsx::surface_access::transfer_read);
			}
		}

		MTL4::ComputeCommandEncoder* encoder = cmd.open_compute();
		if (!encoder)
		{
			return;
		}

		// The copies read source surfaces an earlier pass wrote, so that edge crosses
		// an encoder too.  It is the queue-scope form every other copy in the backend
		// takes (mirror_depth, copy_transfer_regions_impl).
		emit_queue_barrier(encoder, barrier_spec{ MTL::StageAll, MTL::StageBlit | MTL::StageDispatch, MTL4::VisibilityOptionDevice, true });

		u64 newest_tag = 0;
		bool optimize_copy = true;
		bool copied = false;
		bool refused_cover = false;
		// L-12: a refused covering copy leaves the destination undefined even when
		// some other copy succeeded, so the cover's own outcome is tracked.
		bool covered = false;

		for (u32 index = first; index < old_contents.size(); ++index)
		{
			auto& region = old_contents[index];
			surface* source = static_cast<surface*>(region.source);

			if (!source || !source->value() || (!accept_all && !source->test()))
			{
				continue;
			}

			// The source mosaic has to hold the data before it is read; it was
			// resolved above, before the copy encoder opened (T3).
			region.init_transfer(this);
			areai src = region.src_rect();
			areai dst = region.dst_rect();
			to_samples(source, src);
			to_samples(this, dst);

			const bool covers = (dst.x1 == 0 && dst.y1 == 0 &&
				static_cast<u32>(dst.x2) == target->value()->width() &&
				static_cast<u32>(dst.y2) == target->value()->height());

			// The two surfaces can hold the same guest bytes under different host
			// formats: a depth target later read as colour, or a colour target
			// aliasing a depth surface.  One typeless route covers every case
			// (T6).
			command_recorder::typeless_region src_region{};
			src_region.image = source->get_surface(rsx::surface_access::transfer_read)->value();
			src_region.rect = src;
			src_region.depth = source->is_depth_surface();
			src_region.depth_format = source->get_surface_depth_format();

			command_recorder::typeless_region dst_region{};
			dst_region.image = target->value();
			dst_region.rect = dst;
			dst_region.depth = m_depth;
			dst_region.depth_format = get_surface_depth_format();

			// Only a copy that ran counts.  A refusal leaves the destination
			// uninitialised, so it must not inherit the tag or the stencil flags,
			// and the background has to cover it (N5).
			const bool ok = cmd.copy_typeless(cmd, src_region, dst_region) ||
				scaled_typeless_copy(cmd, source, src_region, dst_region);

			if (!ok)
			{
				refused_cover |= covers;
				continue;
			}

			if (covers)
			{
				// A covering copy defines the whole image, stencil included
				// (VKRenderTargets.cpp:1078-1080).
				covered = true;
				stencil_init_flags = source->stencil_init_flags;
			}

			copied = true;
			optimize_copy = optimize_copy && !covers;
			newest_tag = source->last_use_tag;
		}

		// The predicate pass above believed a covering source would supply the
		// image, but its copy was refused at encode time.  The target still holds
		// placement-heap garbage, so clear it rather than mark it valid (N5).  A
		// partial copy does not rescue the region the cover would have written,
		// so only a covering copy that succeeded suppresses the clear (L-12).
		if (refused_cover && !covered)
		{
			// The background is only missing when the predicate pass did not
			// install it; clearing twice would discard a valid image (R3-18).
			if (!initialised)
			{
				state_flags |= rsx::surface_state_flags::erase_bkgnd;
				clear_rw_barrier();
				initialize_memory(cmd, access);
				initialised = true;
			}

			newest_tag = 0;
		}

		// The copies landed in the target image, and the next encoder samples or
		// loads it, so they must complete first.  `scaled_typeless_copy` renders
		// through `scale_image`, and `initialize_memory` can clear through a render
		// pass, so either may have ended the compute encoder opened above.  The
		// recorder is the authority: reopen one for the producer barrier instead of
		// using the stale pointer (R3-4).
		if (copied)
		{
			// L-25: only a copy that is still in the open compute encoder needs the
			// producer barrier.  `scale_image` renders through a pass, which closed
			// the encoder and carries the barrier itself, so opening an encoder that
			// holds nothing but the barrier would add a pass for no ordering.
			if ((encoder = cmd.current_compute()))
			{
				emit_content_barrier(encoder, *this, "copy in");
			}
		}

		if (!newest_tag) [[unlikely]]
		{
			// No source held valid data, so the contents are undefined
			// (VKRenderTargets.cpp:1118-1125).  A clear already performed above
			// is the same definition, so it is not repeated (R3-18).
			if (!initialised)
			{
				clear_rw_barrier();
				state_flags |= rsx::surface_state_flags::erase_bkgnd;
				initialize_memory(cmd, access);
				initialised = true;
			}

			ensure(state_flags == rsx::surface_state_flags::ready);
		}

		on_write_copy(newest_tag, optimize_copy);

		// The copy filled the mosaic, so the multisampled image must be scattered
		// from it before the draw that follows (VKRenderTargets.cpp:1140-1144).
		if (access == rsx::surface_access::shader_write)
		{
			unresolve(cmd);
		}
	}

	bool surface::can_scale_typeless(command_recorder& cmd, const surface* source,
		const command_recorder::typeless_region& src, const command_recorder::typeless_region& dst) const
	{
		if (!m_blitter || !source || !src.image || !dst.image)
		{
			return false;
		}

		// The depth pass scales two whole images, so a depth route needs a region
		// that covers both of them (M-5).
		const auto covers = [](const command_recorder::typeless_region& region)
		{
			return region.rect.x1 == 0 && region.rect.y1 == 0 &&
				static_cast<u32>(region.rect.x2) == region.image->width() &&
				static_cast<u32>(region.rect.y2) == region.image->height();
		};

		// Same host format: the scaler is the whole copy.  A depth image goes
		// through the depth pass instead of the colour scaler (M-5).
		if (src.image->pixelFormat() == dst.image->pixelFormat())
		{
			if (!is_depth_format(src.image->pixelFormat()))
			{
				return true;
			}

			if (!covers(src) || !covers(dst))
			{
				return false;
			}

			// A combined destination exports the source stencil; only a combined
			// guest depth format has a plane to export.
			return dst.image->pixelFormat() != MTL::PixelFormat::PixelFormatDepth32Float_Stencil8 ||
				rsx::is_depth_stencil_format(source->get_surface_depth_format());
		}

		// A different format needs the conversion into a destination-format
		// temporary first, so the route exists only when that typeless copy does.
		// Promising it otherwise would clear the target in the predicate pass and
		// then refuse the copy (R3-18).
		command_recorder::typeless_region converted = dst;
		converted.rect = areai{0, 0, dst.rect.x2 - dst.rect.x1, dst.rect.y2 - dst.rect.y1};

		if (is_depth_format(dst.image->pixelFormat()) && (!covers(src) || !covers(dst)))
		{
			return false;
		}

		return cmd.can_copy_typeless(src, converted);
	}

	bool surface::scaled_typeless_copy(command_recorder& cmd, surface* source,
		const command_recorder::typeless_region& src, const command_recorder::typeless_region& dst)
	{
		if (!m_blitter || !source || !src.image || !dst.image)
		{
			return false;
		}

		texture* target = get_surface(rsx::surface_access::transfer_read);

		if (!target || !target->value())
		{
			return false;
		}

		const s32 src_w = src.rect.x2 - src.rect.x1;
		const s32 src_h = src.rect.y2 - src.rect.y1;
		const s32 dst_w = dst.rect.x2 - dst.rect.x1;
		const s32 dst_h = dst.rect.y2 - dst.rect.y1;

		if (src_w <= 0 || src_h <= 0 || dst_w <= 0 || dst_h <= 0)
		{
			return false;
		}

		const auto covers = [](const command_recorder::typeless_region& region)
		{
			return region.rect.x1 == 0 && region.rect.y1 == 0 &&
				static_cast<u32>(region.rect.x2) == region.image->width() &&
				static_cast<u32>(region.rect.y2) == region.image->height();
		};

		// Same host format: the scaler is the whole copy.  This is the common
		// resolution-scale and MSAA-to-single-sample inheritance.  A depth image
		// cannot be a colour attachment, so it uses the depth pass and, for a
		// combined format, exports the source's stencil plane too (M-5).
		if (src.image->pixelFormat() == dst.image->pixelFormat())
		{
			if (is_depth_format(src.image->pixelFormat()))
			{
				if (!covers(src) || !covers(dst))
				{
					return false;
				}

				MTL::Texture* stencil = nullptr;

				if (texture* view = source->stencil_view(); view)
				{
					stencil = view->value();
				}

				return m_blitter->scale_depth_image(cmd, src.image, dst.image, stencil);
			}

			m_blitter->scale_image(cmd, src.image, dst.image, src.rect, dst.rect, false);
			return true;
		}

		const MTL::PixelFormat dst_format = dst.image->pixelFormat();

		// Different formats: convert the source into a temporary in the destination
		// format at the destination's guest size, then scale that into the target.
		// The conversion is the same typeless route, so a depth↔colour source works
		// and a texel-width change is the equal-byte-row copy (N5, N6).
		MTL::TextureDescriptor* descriptor = MTL::TextureDescriptor::texture2DDescriptor(
			dst_format, static_cast<NS::UInteger>(dst_w), static_cast<NS::UInteger>(dst_h), false);
		descriptor->setUsage(MTL::TextureUsageShaderRead | MTL::TextureUsageRenderTarget);
		MTL::Texture* image = cmd.resources().new_texture(descriptor, MTL::StorageModePrivate);
		descriptor->release();

		if (!image)
		{
			return false;
		}

		texture temporary(&cmd.resources());
		temporary.assign(image);

		command_recorder::typeless_region converted{};
		converted.image = image;
		converted.rect = areai{0, 0, dst_w, dst_h};
		converted.depth = is_depth_format(dst_format);

		if (converted.depth)
		{
			converted.depth_format = get_surface_depth_format();
		}

		if (!cmd.copy_typeless(cmd, src, converted))
		{
			return false;
		}

		if (converted.depth)
		{
			// The temporary now holds the destination depth encoding; scale it into
			// the host image with the depth pass, exporting its stencil plane when
			// the format is combined (M-5).  The pass scales whole images, so a
			// partial inheritance cannot take this route.
			if (!covers(src) || !covers(dst))
			{
				return false;
			}

			MTL::Texture* stencil = nullptr;

			if (dst_format == MTL::PixelFormat::PixelFormatDepth32Float_Stencil8)
			{
				stencil = image->newTextureView(
					MTL::PixelFormat::PixelFormatX32_Stencil8, MTL::TextureType2D,
					NS::Range::Make(0, 1), NS::Range::Make(0, 1),
					MTL::TextureSwizzleChannels::Make(MTL::TextureSwizzleRed,
						MTL::TextureSwizzleGreen, MTL::TextureSwizzleBlue, MTL::TextureSwizzleAlpha));
			}

			const bool scaled_ok = m_blitter->scale_depth_image(cmd, image, dst.image, stencil);

			if (stencil)
			{
				cmd.resources().defer_release(stencil);
			}

			return scaled_ok;
		}

		m_blitter->scale_image(cmd, image, dst.image, converted.rect, dst.rect, false);
		return true;
	}

	void surface::initialize_memory(command_recorder& cmd, rsx::surface_access access)
	{
		// TODO(excise): level 1; block timer.
		MTL_PERF_SCOPE(1, "surface/init memory");
		if (needs_cpu_upload())
		{
			// C-15: a load that could not read or decode the guest range used to
			// fall through, and this function then marked the surface ready over
			// whatever the freshly allocated image held.  Clear to the format
			// default instead, so a failed load serves defined contents.
			if (!load_background(cmd))
			{
				rsx_log.warning("Metal 4: background load for 0x%x failed; clearing the surface", base_addr);
				clear_memory(cmd, this);

				if (sample_count() > 1 && access.is_transfer_or_read())
				{
					clear_memory(cmd, resolve_surface.get());
				}

				msaa_flags = rsx::surface_state_flags::ready;
			}
		}
		else
		{
			// Default-initialise without loading: a fresh image holds undefined
			// contents and the read-buffers configuration is off
			// (VKRenderTargets.cpp:817-828).
			clear_memory(cmd, this);

			if (sample_count() > 1 && access.is_transfer_or_read())
			{
				// Only the resolve target matters when it is read
				// (VKRenderTargets.cpp:820-825).
				clear_memory(cmd, resolve_surface.get());
			}

			// A clear defines every sample (VKRenderTargets.cpp:829) (N13).
			msaa_flags = rsx::surface_state_flags::ready;
		}

		state_flags = rsx::surface_state_flags::ready;
	}

	void surface::clear_memory(command_recorder& cmd, texture* target)
	{
		MTL4::RenderPassDescriptor* descriptor = MTL4::RenderPassDescriptor::alloc()->init();
		descriptor->setRenderTargetWidth(target->value()->width());
		descriptor->setRenderTargetHeight(target->value()->height());

		if (is_depth_surface())
		{
			MTL::RenderPassDepthAttachmentDescriptor* depth = descriptor->depthAttachment();
			depth->setTexture(target->value());
			depth->setLoadAction(MTL::LoadActionClear);
			// B-4: the recorder chooses the action at the pass close.
			depth->setStoreAction(MTL::StoreActionUnknown);
			depth->setClearDepth(1.0);

			if (rsx::is_depth_stencil_format(get_surface_depth_format()))
			{
				MTL::RenderPassStencilAttachmentDescriptor* stencil = descriptor->stencilAttachment();
				stencil->setTexture(target->value());
				stencil->setLoadAction(MTL::LoadActionClear);
				stencil->setStoreAction(MTL::StoreActionUnknown);
				stencil->setClearStencil(0xFF);
			}
		}
		else
		{
			MTL::RenderPassColorAttachmentDescriptor* color = descriptor->colorAttachments()->object(0);
			color->setTexture(target->value());
			color->setLoadAction(MTL::LoadActionClear);
			color->setStoreAction(MTL::StoreActionUnknown);
			color->setClearColor(MTL::ClearColor::Make(0.0, 0.0, 0.0, 1.0));
		}

		// The clear lands in the attachment, and the next encoder samples or loads it.
		if (MTL4::RenderCommandEncoder* encoder = cmd.open_pass(descriptor))
		{
			emit_content_barrier(encoder, *this, "clear");
		}

		descriptor->release();
	}

	bool surface::load_background(command_recorder& cmd)
	{
		// TODO(excise): level 1; block timer.
		MTL_PERF_SCOPE(1, "surface/load background");
		MTL4::ComputeCommandEncoder* encoder = cmd.open_compute();
		if (!encoder)
		{
			return false;
		}

		texture* target = get_surface(rsx::surface_access::transfer_read);

		// A multisampled surface uploads into its sample mosaic, not into the
		// multisampled image: the guest bytes are the mosaic (T3).  The guest grid
		// is the sample grid even when host MSAA is off, so the upload goes into a
		// guest-sized temporary and the scaler moves it into the host image (N12).
		const u32 guest_w = get_surface_width<rsx::surface_metrics::samples>();
		const u32 guest_h = get_surface_height<rsx::surface_metrics::samples>();
		u32 target_w = guest_w;
		u32 target_h = guest_h;

		texture* upload = target;
		std::unique_ptr<texture> scaled;

		if (target->width() != guest_w || target->height() != guest_h)
		{
			if (m_blitter)
			{
				// The guest bytes are a guest-grid image whatever the host scale or
				// MSAA setting is.  Upload into a guest-sized temporary and scale it
				// into the host image; a depth temporary goes through the depth pass
				// (N12/F-4).
				MTL::TextureDescriptor* descriptor = MTL::TextureDescriptor::texture2DDescriptor(
					target->pixel_format(), guest_w, guest_h, false);
				descriptor->setUsage(MTL::TextureUsageShaderRead | MTL::TextureUsageRenderTarget);
				MTL::Texture* image = m_resources->new_texture(descriptor, MTL::StorageModePrivate);
				descriptor->release();

				if (image)
				{
					scaled = std::make_unique<texture>(m_resources);
					scaled->assign(image);
					upload = scaled.get();
					target_w = guest_w;
					target_h = guest_h;
				}
				else
				{
					// F-4: without the temporary the host grid may exceed the guest
					// range the decode reads from.  A decode that would read past the
					// guest bytes is replaced by a clear, which is defined and cheap.
					target_w = static_cast<u32>(upload->value()->width());
					target_h = static_cast<u32>(upload->value()->height());

					if (target_w > guest_w || target_h > guest_h)
					{
						return false;
					}
				}
			}
			else
			{
				// A cache with no blitter keeps the host grid, but never a grid larger
				// than the guest image: the decode's source rows are guest rows.
				target_w = std::min(static_cast<u32>(upload->value()->width()), guest_w);
				target_h = std::min(static_cast<u32>(upload->value()->height()), guest_h);
			}
		}

		const rsx::surface_depth_format2 depth_format = get_surface_depth_format();

		if (m_depth && depth_format_needs_decode(depth_format))
		{
			const u32 plane_pitch = target_w * 4;
			const command_recorder::upload_allocation staging =
				cmd.alloc_upload(static_cast<u64>(plane_pitch) * target_h, 4);
			if (!staging.data)
			{
				rsx_log.error("Metal 4: the depth background staging buffer could not be created");
				return false;
			}

			const u64 guest_bytes = static_cast<u64>(rsx_pitch) * target_h;
			const u8* guest = m_resources->guest_contents_for(base_addr, guest_bytes);

			if (!guest)
			{
				// A range no import and no window covers cannot be decoded.
				return false;
			}

			decode_depth_plane(staging.data, guest,
				target_w, target_h, rsx_pitch, get_bpp(), depth_format, source_order::guest_big_endian);

			encoder->copyFromBuffer(staging.buffer, staging.offset, plane_pitch, static_cast<u64>(plane_pitch) * target_h,
				MTL::Size::Make(target_w, target_h, 1),
				upload->value(), 0, 0, MTL::Origin::Make(0, 0, 0),
				get_depth_plane_option(upload->value()->pixelFormat(), false));

			if (rsx::is_depth_stencil_format(depth_format))
			{
				// The stencil plane is a separate aspect, so it is a second upload
				// (T7).  Both are blits in this encoder, and Metal 4 tracks no
				// hazards, so the depth copy is ordered before the stencil copy.
				const u32 stencil_pitch = target_w;
				const command_recorder::upload_allocation stencil_staging =
					cmd.alloc_upload(static_cast<u64>(stencil_pitch) * target_h, 4);
				if (!stencil_staging.data)
				{
					rsx_log.error("Metal 4: the stencil background staging buffer could not be created");
					return false;
				}

				const u8* guest_stencil = m_resources->guest_contents_for(base_addr, guest_bytes);

				if (!guest_stencil)
				{
					return false;
				}

				decode_stencil_plane(stencil_staging.data, guest_stencil,
					target_w, target_h, rsx_pitch, get_bpp(), stencil_pitch, source_order::guest_big_endian);

				if (!emit_barrier(encoder, barrier_spec{MTL::StageBlit, MTL::StageBlit, MTL4::VisibilityOptionDevice, false}))
				{
					rsx_log.error("Metal 4: the stencil background barrier was refused");
					return false;
				}

				encoder->copyFromBuffer(stencil_staging.buffer, stencil_staging.offset, stencil_pitch, static_cast<u64>(stencil_pitch) * target_h,
					MTL::Size::Make(target_w, target_h, 1),
					upload->value(), 0, 0, MTL::Origin::Make(0, 0, 0),
					get_depth_plane_option(upload->value()->pixelFormat(), true));

				stencil_init_flags |= (1 << 9);
			}
		}
		else if (!m_depth && packed_format_needs_convert(get_surface_color_format()))
		{
			// The host stores blue in the high field, so the image
			// cannot take the guest bytes as-is (and the x1/o1 bit would move).  The decode
			// is the inverse of the depth upload above: decode into a shared staging
			// buffer, then fill the image from it.
			const u32 plane_pitch = target_w * 2;
			const command_recorder::upload_allocation staging =
				cmd.alloc_upload(static_cast<u64>(plane_pitch) * target_h, 4);

			if (!staging.data)
			{
				rsx_log.error("Metal 4: the packed colour background staging buffer could not be created");
				return false;
			}

			const u8* guest = m_resources->guest_contents_for(base_addr, static_cast<u64>(rsx_pitch) * target_h);

			if (!guest)
			{
				return false;
			}

			decode_packed16_plane(staging.data, guest,
				target_w, target_h, rsx_pitch, get_surface_color_format());

			encoder->copyFromBuffer(staging.buffer, staging.offset, plane_pitch, static_cast<u64>(plane_pitch) * target_h,
				MTL::Size::Make(target_w, target_h, 1),
				upload->value(), 0, 0, MTL::Origin::Make(0, 0, 0));
		}
		else
		{
			// T2: the guest word is exchanged only when the surface format's own
			// swap flag says so, exactly as VK does.  A depth surface is always
			// stored big-endian by the guest.  The word width still follows the
			// channel width, not the texel width.
			const bool needs_swap = m_depth || rsx::get_compatible_gcm_format(get_surface_color_format()).second;
			const u32 element_size = needs_swap ? guest_endian_element_size(get_bpp()) : 0;

			if (element_size)
			{
				// The guest window is big-endian and holds the surface planes back
				// to back.  A GPU swap in the staging buffer avoids dispatching on
				// guest memory, and avoids touching the window from the CPU (T2).
				const u64 staging_size = static_cast<u64>(rsx_pitch) * target_h;
				const command_recorder::upload_allocation staging = cmd.alloc_upload(staging_size, 4);

				if (!staging.data)
				{
					rsx_log.error("Metal 4: the surface background staging buffer could not be created");
					return false;
				}

				// C-16: the exchange path is chosen before the fill is encoded.  The
				// GPU copy would otherwise be in flight when the CPU path discovered
				// the kernel was unavailable and wrote the same bytes.
				if (cmd.can_swap_bytes(element_size))
				{
					// R1-window: a range that was mapped after the window import resolves
					// to its own import; the common case is still the window.
					u32 source_offset = base_addr;
					MTL::Buffer* source = m_resources->guest_buffer_for(base_addr, staging_size, source_offset);
					encoder->copyFromBuffer(source, source_offset, staging.buffer, staging.offset, staging_size);

					if (!cmd.swap_bytes(encoder, staging.buffer, staging.offset, staging_size, element_size))
					{
						rsx_log.error("Metal 4: the surface background byte exchange was refused after the fill was encoded");
						return false;
					}
				}
				else
				{
					const u8* guest = m_resources->guest_contents_for(base_addr, staging_size);

					if (!guest)
					{
						return false;
					}

					std::memcpy(staging.data, guest, staging_size);
					swap_guest_words(staging.data, staging_size, element_size);
				}

				encoder->copyFromBuffer(staging.buffer, staging.offset, rsx_pitch, staging_size,
					MTL::Size::Make(target_w, target_h, 1),
					upload->value(), 0, 0, MTL::Origin::Make(0, 0, 0));
			}
			else
			{
				// The guest address is the offset into the guest window (HLD-02 §3.5),
				// unless a later mapping gave the range its own import (R1-window).
				const u64 guest_size = static_cast<u64>(rsx_pitch) * target_h;
				u32 source_offset = base_addr;
				MTL::Buffer* source = m_resources->guest_buffer_for(base_addr, guest_size, source_offset);
				encoder->copyFromBuffer(source, source_offset,
					rsx_pitch, guest_size,
					MTL::Size::Make(target_w, target_h, 1),
					upload->value(), 0, 0, MTL::Origin::Make(0, 0, 0));
			}
		}

		if (sample_count() > 1)
		{
			// The upload defines every sample, so it replaces any stale resolve
			// request instead of adding to it (N13).
			msaa_flags = rsx::surface_state_flags::require_unresolve;
		}

		// The guest-sized upload is complete; move it into the host image when the
		// two differ (N12/F-4).  The depth path also needs the temporary's stencil
		// view so the pass can export both planes.
		if (scaled)
		{
			if (m_depth)
			{
				MTL::Texture* stencil_view = nullptr;

				if (rsx::is_depth_stencil_format(depth_format))
				{
					stencil_view = scaled->value()->newTextureView(
						MTL::PixelFormat::PixelFormatX32_Stencil8, MTL::TextureType2D,
						NS::Range::Make(0, 1), NS::Range::Make(0, 1),
						MTL::TextureSwizzleChannels::Make(MTL::TextureSwizzleRed,
							MTL::TextureSwizzleGreen, MTL::TextureSwizzleBlue, MTL::TextureSwizzleAlpha));
				}

				const bool scaled_ok = m_blitter->scale_depth_image(cmd, scaled->value(), target->value(), stencil_view);

				if (stencil_view)
				{
					cmd.resources().defer_release(stencil_view);
				}

				if (!scaled_ok)
				{
					// The temporary holds the only complete copy; the host image cannot
					// take it, so clear it rather than leave scaled garbage behind.
					return false;
				}
			}
			else
			{
				m_blitter->scale_image(cmd, scaled->value(), target->value(),
					areai{0, 0, static_cast<s32>(guest_w), static_cast<s32>(guest_h)},
					areai{0, 0, static_cast<s32>(target->width()), static_cast<s32>(target->height())},
					false);
			}

			encoder = nullptr;
		}
		else
		{
			// The background copy is the surface's first content, and the next
			// encoder samples or loads it.
			emit_content_barrier(encoder, *this, "background");
		}
		return true;
	}

	bool surface::resolve(command_recorder& cmd)
	{
		// TODO(excise): level 1; block timer.
		MTL_PERF_SCOPE(1, "surface/resolve");
		if (sample_count() == 1 || !resolve_surface || !(msaa_flags & rsx::surface_state_flags::require_resolve))
		{
			return false;
		}

		// TODO(excise): level 2; a multisampled surface resolved (area G).
		MTL_PROBE_LATCH(2, "surface/resolve");
		MTL_PROBE_HISTOGRAM(2, "surface resolve samples", sample_count(), "sample count");

		// The guest layout is a sample mosaic, so the resolve scatters the
		// multisampled image instead of averaging it (T3).
		if (m_depth)
		{
			const bool combined = rsx::is_depth_stencil_format(get_surface_depth_format());
			texture* stencil = combined ? stencil_view() : nullptr;

			if (combined && !stencil)
			{
				return false;
			}

			if (!cmd.resolve_depth_stencil(value(), resolve_surface->value(),
				stencil ? stencil->value() : nullptr, samples_x, samples_y, combined))
			{
				return false;
			}
		}
		else
		{
			if (!cmd.resolve_color(value(), resolve_surface->value()))
			{
				return false;
			}
		}

		msaa_flags &= ~rsx::surface_state_flags::require_resolve;
		return true;
	}

	bool surface::unresolve(command_recorder& cmd)
	{
		if (sample_count() == 1 || !resolve_surface || !(msaa_flags & rsx::surface_state_flags::require_unresolve))
		{
			return false;
		}

		// A multisample image cannot be a compute destination, so the mosaic is
		// scattered back with one invocation per sample (T3).
		if (m_depth)
		{
			const bool combined = rsx::is_depth_stencil_format(get_surface_depth_format());
			texture* stencil = combined ? resolve_stencil_view() : nullptr;

			if (combined && !stencil)
			{
				return false;
			}

			if (!cmd.unresolve_depth_stencil(value(), resolve_surface->value(),
				stencil ? stencil->value() : nullptr, sample_count(), samples_x, samples_y, combined))
			{
				return false;
			}
		}
		else
		{
			if (!cmd.unresolve_color(value(), resolve_surface->value(), sample_count(), samples_x, samples_y))
			{
				return false;
			}
		}

		msaa_flags &= ~rsx::surface_state_flags::require_unresolve;
		return true;
	}

	surface_write_range clip_surface_write_range(u32 src_offset, u32 write_length, u32 pitch, u32 height)
	{
		surface_write_range range{};

		if (!write_length || !pitch || !height)
		{
			return range;
		}

		const u64 begin = src_offset;
		const u64 end = begin + write_length;
		const u64 first_row = std::min<u64>(begin / pitch, height);
		const u64 last_row = std::min<u64>((end + pitch - 1) / pitch, height);

		if (first_row >= last_row)
		{
			return range;
		}

		range.first_row = static_cast<u32>(first_row);
		range.rows = static_cast<u32>(last_row - first_row);
		range.row_offset = static_cast<u32>(begin - first_row * pitch);

		const u64 span = static_cast<u64>(range.rows) * pitch;
		range.bytes = static_cast<u32>(std::min<u64>(write_length, span - range.row_offset));
		return range;
	}

	// Nearest-neighbour resample of one row between planes of different widths.
	// The scaled read-back and the format decodes both land here.
	static void resample_plane_row(u8* dst, const u8* src, u32 dst_width, u32 src_width, u32 bytes_per_pixel)
	{
		if (dst_width == src_width)
		{
			std::memcpy(dst, src, static_cast<usz>(dst_width) * bytes_per_pixel);
			return;
		}

		for (u32 x = 0; x < dst_width; ++x)
		{
			const u32 source_x = static_cast<u32>(static_cast<u64>(x) * src_width / dst_width);
			std::memcpy(dst + static_cast<usz>(x) * bytes_per_pixel,
				src + static_cast<usz>(source_x) * bytes_per_pixel, bytes_per_pixel);
		}
	}

	// The guest asks for a *byte range* of the surface in guest row layout
	// (surface_store.h:995-1014): src_offset, dst_offset and write_length are
	// arbitrary bytes, so a range can start and end inside a row.  Mirror Vulkan
	// (VKRenderTargets.h:635-698): materialise the rows the range touches at the
	// guest pitch, then move exactly write_length bytes.  A row rectangle would
	// drop a partial row and shift a range whose destination is not row aligned.
	void surface::write_to_memory(command_recorder& cmd, MTL::Buffer* target, u32 dst_offset, u32 src_offset, u32 write_length)
	{
		// R7: guest bytes this readback writes.
		stats::get().readback_bytes.fetch_add(write_length, std::memory_order_relaxed);
		// TODO(excise): level 1; block timer.
		MTL_PERF_SCOPE(1, "surface/write to memory");
		// TODO(excise): level 2; a surface written back to guest memory (area G, H).
		MTL_PROBE_LATCH(2, "surface/write back");

		if (!target || !write_length || !rsx_pitch || !surface_width || !surface_height)
		{
			return;
		}

		// The guest rows are the sample mosaic rows, not the pixel rows (T3).
		const u32 guest_w = get_surface_width<rsx::surface_metrics::samples>();
		const u32 guest_h = get_surface_height<rsx::surface_metrics::samples>();

		const surface_write_range range = clip_surface_write_range(src_offset, write_length, rsx_pitch, guest_h);

		if (!range.rows)
		{
			return;
		}

		const u64 first_row = range.first_row;
		const u32 row_offset = range.row_offset;
		u32 rows = range.rows;

		MTL4::ComputeCommandEncoder* encoder = cmd.open_compute();
		if (!encoder)
		{
			return;
		}

		MTL::Texture* source = get_surface(rsx::surface_access::transfer_read)->value();
		if (!source)
		{
			return;
		}

		const u32 host_width = static_cast<u32>(source->width());
		const u32 host_height = static_cast<u32>(source->height());
		const bool scaled = host_width != guest_w || host_height != guest_h;

		// The host rows those guest rows read.  Unscaled, one guest row is one
		// host row; scaled, a guest row samples the nearest host row.
		const u32 host_first = scaled ? std::min<u32>(static_cast<u32>(static_cast<u64>(first_row) * host_height / guest_h), host_height - 1) : static_cast<u32>(first_row);
		const u64 guest_end_row = first_row + rows;
		const u32 host_last = scaled ? std::min<u32>(host_height, static_cast<u32>((guest_end_row * host_height + guest_h - 1) / guest_h)) : std::min<u32>(static_cast<u32>(guest_end_row), host_height);

		if (host_first >= host_last)
		{
			return;
		}

		const u64 span = static_cast<u64>(rows) * rsx_pitch;
		const u32 bytes = static_cast<u32>(std::min<u64>(range.bytes, span - row_offset));

		if (!bytes)
		{
			return;
		}

		const u32 host_rows = host_last - host_first;
		const u32 bpp = get_bpp();
		if (!bpp)
		{
			return;
		}

		const MTL::PixelFormat format = source->pixelFormat();
		const rsx::surface_depth_format2 depth_format = get_surface_depth_format();
		const rsx::surface_color_format color_format = get_surface_color_format();
		const bool depth_decode = m_depth && depth_format_needs_decode(depth_format);
		const bool packed_convert = !m_depth && packed_format_needs_convert(color_format);

		// The host row a guest row samples, relative to host_first.
		const auto host_row_offset = [&](u32 guest_row)
		{
			return scaled ? static_cast<u32>(static_cast<u64>(guest_row) * host_height / guest_h) - host_first : guest_row - static_cast<u32>(first_row);
		};

		// Fetch the host rows of one plane into a shared buffer, at a row pitch a
		// buffer destination takes.  The copy is asynchronous; every path below
		// waits once before the CPU touches it.
		const auto fetch_host_rows = [&](u32 bytes_per_pixel, MTL::BlitOption option, u32& row_pitch)
			-> command_recorder::upload_allocation
		{
			row_pitch = (host_width * bytes_per_pixel + 3u) & ~3u;

			// MR2: the rows are read back from the ring.  The block stays valid
			// until the slot is recycled, so the CPU may read it after the flush.
			const command_recorder::upload_allocation plane =
				cmd.alloc_upload(static_cast<u64>(row_pitch) * host_rows, 4);
			if (!plane.data)
			{
				return {};
			}

			encoder->copyFromTexture(source, 0, 0,
				MTL::Origin::Make(0, host_first, 0),
				MTL::Size::Make(host_width, host_rows, 1),
				plane.buffer, plane.offset, row_pitch, row_pitch * host_rows,
				option);
			return plane;
		};

		// T2: swap only when this surface format's guest words are big-endian, as
		// the shared format table says.  Depth is always swapped.  C-16: the path
		// is chosen before the fill is encoded, so a device without the exchange
		// kernel takes the CPU conversion below instead of staging through a GPU
		// copy whose words it would then have to reverse in place.
		const bool needs_swap = m_depth || rsx::get_compatible_gcm_format(color_format).second;
		const u32 element_size = needs_swap ? guest_endian_element_size(bpp) : 0;
		const bool gpu_exchange = !element_size || cmd.can_swap_bytes(element_size);

		if (!depth_decode && !packed_convert && !scaled && gpu_exchange)
		{
			// Unscaled colour: the guest row is the host row and the guest pitch is
			// the blit row pitch, so the GPU can fill the staging buffer directly.
			const command_recorder::upload_allocation scratch = cmd.alloc_upload(span, 4);
			if (!scratch.data)
			{
				rsx_log.error("Metal 4: the surface read-back staging buffer could not be created");
				return;
			}

			encoder->copyFromTexture(source, 0, 0,
				MTL::Origin::Make(0, host_first, 0),
				MTL::Size::Make(guest_w, rows, 1),
				scratch.buffer, scratch.offset, rsx_pitch, rsx_pitch * rows);

			// This texture copy and the buffer copy below share one encoder.
			// Without an encoder-scope edge the buffer copy may observe rows the
			// texture copy has not written yet (S1).
			emit_barrier(encoder, barrier_spec{ MTL::StageBlit, MTL::StageBlit, MTL4::VisibilityOptionDevice, false });

			if (element_size)
			{
				if (!cmd.swap_bytes(encoder, scratch.buffer, scratch.offset, span, element_size))
				{
					// The kernel was available at the query and refused at the encode.
					// Exchange the staged bytes on the CPU after one bounded wait, as
					// the unaligned path below does.
					cmd.flush_for_readback();
					swap_guest_words(static_cast<u8*>(scratch.data) + row_offset, bytes, element_size);

					if (u8* const dst = static_cast<u8*>(target->contents()))
					{
						std::memcpy(dst + dst_offset, static_cast<u8*>(scratch.data) + row_offset, bytes);
					}

					return;
				}
			}

			// A buffer-to-buffer blit needs four-byte aligned offsets and length.
			// When the guest range is aligned the copy stays in the command stream
			// exactly where it used to be, with no extra drain; otherwise the CPU
			// takes the bytes after one bounded wait.
			if (!((dst_offset | row_offset | bytes) & 3u))
			{
				encoder->copyFromBuffer(scratch.buffer, scratch.offset + row_offset, target, dst_offset, bytes);
				return;
			}

			cmd.flush_for_readback();

			if (u8* const dst = static_cast<u8*>(target->contents()))
			{
				std::memcpy(dst + dst_offset, static_cast<u8*>(scratch.data) + row_offset, bytes);
			}

			return;
		}

		// The guest bytes of the requested rows, in guest row layout.  The last
		// memcpy takes the requested subrange out of it.
		std::vector<u8> staging(static_cast<usz>(span));

		if (depth_decode)
		{
			u32 depth_pitch = 0;
			const command_recorder::upload_allocation plane = fetch_host_rows(4, get_depth_plane_option(format, false), depth_pitch);
			if (!plane.data)
			{
				rsx_log.error("Metal 4: the depth read-back staging buffer could not be created");
				return;
			}

			const bool combined = rsx::is_depth_stencil_format(depth_format);
			u32 stencil_pitch = 0;
			const command_recorder::upload_allocation stencil = combined
				? fetch_host_rows(1, get_depth_plane_option(format, true), stencil_pitch)
				: command_recorder::upload_allocation{};
			if (combined && !stencil.data)
			{
				rsx_log.error("Metal 4: the stencil read-back staging buffer could not be created");
				return;
			}

			cmd.flush_for_readback();

			std::vector<u8> depth_row(static_cast<usz>(guest_w) * 4);
			std::vector<u8> stencil_row(combined ? guest_w : 0);

			for (u32 y = 0; y < rows; ++y)
			{
				const u32 source_row = host_row_offset(static_cast<u32>(first_row) + y);
				const u8* const plane_row = static_cast<const u8*>(plane.data)
					+ static_cast<usz>(source_row) * depth_pitch;
				resample_plane_row(depth_row.data(), plane_row, guest_w, host_width, 4);

				if (combined)
				{
					const u8* const stencil_plane_row = static_cast<const u8*>(stencil.data)
						+ static_cast<usz>(source_row) * stencil_pitch;
					resample_plane_row(stencil_row.data(), stencil_plane_row, guest_w, host_width, 1);
				}

				encode_depth_plane(staging.data() + static_cast<usz>(y) * rsx_pitch, depth_row.data(),
					guest_w, 1, rsx_pitch, bpp, depth_format,
					combined ? stencil_row.data() : nullptr, guest_w);
			}

		}
		else if (packed_convert)
		{
			u32 packed_pitch = 0;
			const command_recorder::upload_allocation plane = fetch_host_rows(2, MTL::BlitOptionNone, packed_pitch);
			if (!plane.data)
			{
				rsx_log.error("Metal 4: the packed colour read-back staging buffer could not be created");
				return;
			}

			cmd.flush_for_readback();

			std::vector<u8> packed_row(static_cast<usz>(guest_w) * 2);

			for (u32 y = 0; y < rows; ++y)
			{
				const u32 source_row = host_row_offset(static_cast<u32>(first_row) + y);
				resample_plane_row(packed_row.data(),
					static_cast<const u8*>(plane.data) + static_cast<usz>(source_row) * packed_pitch,
					guest_w, host_width, 2);
				encode_packed16_plane(staging.data() + static_cast<usz>(y) * rsx_pitch, packed_row.data(),
					guest_w, 1, rsx_pitch, color_format);
			}
		}
		else
		{
			// Scaled colour: a guest row samples the nearest host row.
			u32 scaled_pitch = 0;
			const command_recorder::upload_allocation plane = fetch_host_rows(bpp, MTL::BlitOptionNone, scaled_pitch);
			if (!plane.data)
			{
				rsx_log.error("Metal 4: the scaled read-back staging buffer could not be created");
				return;
			}

			cmd.flush_for_readback();

			for (u32 y = 0; y < rows; ++y)
			{
				const u32 source_row = host_row_offset(static_cast<u32>(first_row) + y);
				resample_plane_row(staging.data() + static_cast<usz>(y) * rsx_pitch,
					static_cast<const u8*>(plane.data) + static_cast<usz>(source_row) * scaled_pitch,
					guest_w, host_width, bpp);

				// N11/R3-28: the guest words of a scaled read-back are big-endian
				// too, and depth is always big-endian.  The unscaled branch above
				// swaps on the GPU, but this branch builds each row on the CPU, so
				// the exchange happens here with the same condition.
				if (m_depth || rsx::get_compatible_gcm_format(color_format).second)
				{
					if (const u32 element_size = guest_endian_element_size(bpp))
					{
						u8* const row = staging.data() + static_cast<usz>(y) * rsx_pitch;
						const u32 elements = guest_w * bpp / element_size;

						if (element_size == 4)
						{
							for (u32 x = 0; x < elements; ++x)
							{
								auto* p = reinterpret_cast<u32*>(row + x * 4);
								*p = std::byteswap(*p);
							}
						}
						else
						{
							for (u32 x = 0; x < elements; ++x)
							{
								auto* p = reinterpret_cast<u16*>(row + x * 2);
								*p = std::byteswap(*p);
							}
						}
					}
				}
			}
		}

		if (u8* const dst = static_cast<u8*>(target->contents()))
		{
			std::memcpy(dst + dst_offset, staging.data() + row_offset, bytes);
		}

	}

}

#endif // RSX_ENABLE_METAL4
