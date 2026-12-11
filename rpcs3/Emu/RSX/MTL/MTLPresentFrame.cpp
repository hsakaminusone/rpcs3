// The flip: resolve the guest display buffer, hand a composition request to
// the present thread, and retire the frame.  The capture window, the tape and
// the witness it reads live in the capture unit, so this file has no state of
// its own.
#include "MTLDevice.h"

#include "MTLGSRender.h"

#include "MTLBarrier.h"
#include "MTLCapture.h"
#include "MTLDiagnosticState.h"
#include "MTLFrameCapture.h"
#include "MTLFrameResources.h"
#include "MTLPresent.h"
#include "MTLProgramPipeline.h"
#include "MTLStats.h"
#include "MTLSurfaceCache.h"
#include "MTLTextureCache.h"

#include "Emu/RSX/Core/RSXProducerOrigin.h"
#include "Emu/RSX/GSFrameBase.h"
#include "Emu/RSX/NV47/HW/context_accessors.define.h"
#include "Emu/RSX/Overlays/overlay_debug_overlay.h"
#include "Emu/RSX/Overlays/overlay_manager.h"
#include "Emu/RSX/RSXThread.h"
#include "Emu/RSX/Utils/rsx_utils.h"
#include "Emu/system_config.h"
#include "util/logs.hpp"
#include "util/video_provider.h"

#include <algorithm>
#include <bit>
#include <chrono>
#include <cstdio>
#include <mutex>
#include <string>

#include <Foundation/NSAutoreleasePool.hpp>

// The two media-capture triggers are owned by the Qt side and the shared report
// path.
extern atomic_t<bool> g_user_asked_for_screenshot;
extern atomic_t<recording_mode> g_recording_mode;

#ifdef RSX_ENABLE_METAL4

namespace mtl
{
	// The capture unit owns the window, the tape and the witness; the flip calls
	// them by their unqualified names, as the draw path does, so this unit is the
	// old block moved and not a rewrite.
	using namespace mtl::capture;

#if MTL_DEBUG_LOGS
	namespace
	{
		bool diagnostic_capture_active()
		{
			return mtl::capture::active();
		}

		bool& diagnostic_capture_armed = mtl::capture::armed();
		u64& diagnostic_snapshot_extend_present = mtl::capture::snapshot_end();
		u32& diagnostic_black_count = mtl::capture::black_count();
		u32& diagnostic_feedback_live = mtl::capture::feedback_live();
		u32& diagnostic_feedback_copy = mtl::capture::feedback_copy();
		u32& diagnostic_feedback_binding_count = mtl::capture::feedback_binding_count();
		mtl::capture::frame_target_table& diagnostic_frame_targets = mtl::capture::frame_targets();
		u32& diagnostic_frame_target_count = mtl::capture::frame_target_count();
	}
#endif // MTL_DEBUG_LOGS

	// The freeze-present arm is the flip's own probe: it latches the source the
	// compose would sample, so it moves with the flip.
	namespace
	{
		// EXCISE-BEGIN freeze-present allow-control-flow: the frozen arm returns the latched source
		// TODO(excise): level 5; MTL_PROBE_VARIANT=freeze-present[=<frames>].  A capture
		// window latches the present source into a private texture and the compose and
		// upscaler then draw that copy for the next <frames> presents (default 120, two
		// seconds at 60 Hz).  The world keeps rendering; only what reaches the screen is
		// held.  If the screen still alternates while the source is constant, the
		// defect is in the output chain; if it becomes a steady image, the world
		// source is what alternates.  The automatic present/upscaled dumps are skipped
		// while the arm is on, because they would show the live source and contradict
		// the screen the run is judging.
		present_source freeze_present_source(resource_manager& resources, command_recorder& recorder,
			const present_source& source, bool capture_opened)
		{
			static MTL::Texture* s_held = nullptr;
			static u32 s_width = 0;
			static u32 s_height = 0;
			static MTL::PixelFormat s_format = MTL::PixelFormat::PixelFormatInvalid;
			static u32 s_remaining = 0;
			static u64 s_latches = 0;

			if (!source.image || !source.width || !source.height)
			{
				return source;
			}

			if (!s_remaining && !capture_opened)
			{
				return source;
			}

			if (!s_held || s_width != source.width || s_height != source.height ||
				s_format != source.image->pixelFormat())
			{
				if (s_held)
				{
					resources.defer_release(s_held);
					s_held = nullptr;
				}

				MTL::TextureDescriptor* descriptor = MTL::TextureDescriptor::alloc()->init();
				descriptor->setTextureType(MTL::TextureType2D);
				descriptor->setPixelFormat(source.image->pixelFormat());
				descriptor->setWidth(source.width);
				descriptor->setHeight(source.height);
				descriptor->setUsage(MTL::TextureUsageShaderRead | MTL::TextureUsageRenderTarget);
				s_held = resources.new_texture(descriptor, MTL::StorageModePrivate);
				descriptor->release();

				if (!s_held)
				{
					s_remaining = 0;
					return source;
				}

				resources.make_persistent(s_held);
				s_width = source.width;
				s_height = source.height;
				s_format = source.image->pixelFormat();
			}

			if (!s_remaining)
			{
				// Latch this frame's source; the hold begins with the identical copy.
				MTL4::ComputeCommandEncoder* encoder = recorder.open_compute();

				if (!encoder)
				{
					return source;
				}

				emit_queue_barrier(encoder, barrier_spec{ all_write_stages, MTL::StageBlit, MTL4::VisibilityOptionDevice, true });
				encoder->copyFromTexture(source.image, 0, 0, MTL::Origin::Make(0, 0, 0),
					MTL::Size::Make(source.width, source.height, 1),
					s_held, 0, 0, MTL::Origin::Make(0, 0, 0));
				recorder.close_encoder();

				s_remaining = freeze_present_hold_frames();
				++s_latches;

				MTL_NOTE(5, "Metal 4: freeze present latch %llu, frame %llu, %ux%u fmt 0x%x, holding %u presents",
					static_cast<unsigned long long>(s_latches),
					static_cast<unsigned long long>(diagnostic_frame_index),
					source.width, source.height, static_cast<u32>(s_format), s_remaining);
			}
			else
			{
				--s_remaining;
			}

			present_source held = source;
			held.image = s_held;
			return held;
		}
		// EXCISE-END freeze-present
	}

	// Resolve the image that carries the RSX output.  A surface at the display
	// address wins, then a texture the cache already holds, then a copy of the guest
	// bytes.  `width` and `height` come back as the image's own extent.
	void MTLGSRender::get_present_source(u32 address, u32& width, u32& height, u32 pitch, u32 format, u8 eye,
		MTL::Texture*& image)
	{
		// TODO(excise): level 1; block timer.
		MTL_PERF_SCOPE(1, "present/source");
		auto& resources = *m_frame_resources;

		// The display format is a GCM texture format throughout: the AV configuration
		// reports it that way, the image lookup and the pixel
		// format below take it that way, and the Vulkan present path hands it to this
		// same overload.  The surface-colour overload rejects it
		// ("Invalid color format 0x85" for CELL_GCM_TEXTURE_A8R8G8B8) and the throw
		// ends the RSX thread.
		const u32 format_bpp = rsx::get_format_block_size_in_bytes(format);

		// The format the display expects for this buffer.  The surface and cache
		// paths below can resolve an image that was rendered in a different format
		// the correction brings
		// it to this one before the compose samples it.
		const MTL::PixelFormat expected_format = mtl::get_texture_format(format, resources.resources.supports_bc_texture_compression());
		const u32 pixel_size = get_pixel_size(expected_format);

		// The guest bytes are what the display interprets, so the correction is a
		// bitcast: the same bytes read under the declared pixel format, not a
		// channel conversion.  Vulkan does the same.  A
		// pair with different texel sizes cannot be bitcast, and is left alone.
		const auto enforce_display_format = [&](MTL::Texture*& tex)
		{
			if (!tex || tex->pixelFormat() == expected_format)
			{
				return;
			}

			const u32 source_size = get_pixel_size(tex->pixelFormat());

			// Equal texel sizes mean the same bytes are read under the
			// display's pixel format.  When the image can carry that format as a
			// view (sRGB <-> linear and the other view-compatible pairs), a cached
			// texture view replaces the texture -> buffer -> texture copy that used
			// to run every flip.
			if (source_size == pixel_size &&
				(tex->usage() & MTL::TextureUsagePixelFormatView) &&
				tex->textureType() == MTL::TextureType2D)
			{
				const u8 cache_eye = eye < m_flip_views.size() ? eye : 0;
				auto& views = m_flip_views[cache_eye];
				const u32 wanted = static_cast<u32>(expected_format);

				for (const present_view& entry : views)
				{
					if (entry.source == tex && entry.format == wanted && entry.view &&
						entry.view->parentTexture() == tex)
					{
						tex = entry.view;
						return;
					}
				}

				MTL::Texture* view = tex->newTextureView(expected_format);

				if (view)
				{
					// The cache is tiny: a title alternates between a handful of
					// present sources.  Eviction defers the release so a closed
					// command buffer that sampled the view finishes first.
					if (views.size() >= 8)
					{
						resources.resources.defer_release(views.front().view);
						views.erase(views.begin());
					}

					views.push_back({ tex, wanted, view });
					tex = view;
					return;
				}

				// A refused view falls through to the shared staging path.
			}

			const u32 convert_width = static_cast<u32>(tex->width());
			const u32 convert_height = static_cast<u32>(tex->height());
			// The allocation is rounded up to the 8-pixel grid the block
			// formats need, while the logical extent above stays the copy's rect.
			const u32 convert_alloc_width = utils::align<u32>(convert_width, 8);
			const u32 convert_alloc_height = utils::align<u32>(convert_height, 8);
			MTL::Texture*& convert = m_flip_convert[eye];

			// The conversion image, in the format the display expects, at the
			// source's own size.  Both routes below fill it.
			const auto ensure_convert = [&]() -> MTL::Texture*
			{
				if (convert && convert->width() == convert_alloc_width && convert->height() == convert_alloc_height &&
					convert->pixelFormat() == expected_format)
				{
					return convert;
				}

				if (convert)
				{
					resources.resources.defer_release(convert);
					convert = nullptr;
				}

				MTL::TextureDescriptor* descriptor = MTL::TextureDescriptor::alloc()->init();
				descriptor->setTextureType(MTL::TextureType2D);
				descriptor->setPixelFormat(expected_format);
				descriptor->setWidth(convert_alloc_width);
				descriptor->setHeight(convert_alloc_height);
				descriptor->setUsage(MTL::TextureUsageShaderRead | MTL::TextureUsageRenderTarget);
				convert = resources.resources.new_texture(descriptor, MTL::StorageModePrivate);
				descriptor->release();

				if (!convert)
				{
					return nullptr;
				}

				resources.resources.make_persistent(convert);
				return convert;
			};

			if (!source_size || source_size != pixel_size)
			{
				// A pair whose texels are different sizes cannot be bitcast, but
				// the guest bytes are still the display's bytes.  When a
				// bit-preserving route exists (a 16-bit colour word read under the
				// display's 16-bit format, and so on), the copy kernel reinterprets
				// them into the conversion image instead of the frame being dropped.
				if (MTL::Texture* target = ensure_convert())
				{
					const areai full_rect = { 0, 0, static_cast<s32>(convert_width), static_cast<s32>(convert_height) };
					const command_recorder::typeless_region source_region{ tex, full_rect, 0, 0, 0, false };
					const command_recorder::typeless_region target_region{ target, full_rect, 0, 0, 0, false };

					if (resources.recorder.copy_typeless(resources.recorder, source_region, target_region))
					{
						tex = target;
						return;
					}
				}

				// One report per run: a format pair the display can neither bitcast
				// nor reinterpret is a guest/driver condition, not a per-frame event.
				static bool bitcast_refused_reported = false;

				if (!bitcast_refused_reported)
				{
					bitcast_refused_reported = true;
					rsx_log.error("Metal 4: display format 0x%x cannot be bitcast from the present source (source %u bytes, expected %u)",
						format, source_size, pixel_size);
				}

				return;
			}

			if (!ensure_convert())
			{
				return;
			}

			// A texture-to-texture copy would need two pixel formats Metal treats as
			// compatible, which an arbitrary pair is not.  The bytes go through a
			// buffer instead, which is a plain memory copy on both sides.
			const u32 row_pitch = utils::align<u32>(convert_width * pixel_size, 256);
			const u64 staging_bytes = static_cast<u64>(row_pitch) * convert_height;
			const u8 staging_eye = eye < m_flip_staging.size() ? eye : 0;

			if (!m_flip_staging[staging_eye] || m_flip_staging_capacity[staging_eye] < staging_bytes)
			{
				// The conversion runs every flip, so the staging buffer is
				// owned by the renderer and grows in place instead of being allocated
				// and returned every frame.  The RSX queue is serialized, so the next
				// flip's copy cannot overtake this one's read.
				if (MTL::Buffer* previous = m_flip_staging[staging_eye])
				{
					resources.resources.defer_release(previous);
					m_flip_staging[staging_eye] = nullptr;
					m_flip_staging_capacity[staging_eye] = 0;
				}

				MTL::Buffer* buffer = resources.resources.new_buffer(staging_bytes, MTL::StorageModeShared);

				if (!buffer)
				{
					return;
				}

				resources.resources.make_persistent(buffer);
				m_flip_staging[staging_eye] = buffer;
				m_flip_staging_capacity[staging_eye] = staging_bytes;
			}

			MTL::Buffer* staging = m_flip_staging[staging_eye];

			MTL4::ComputeCommandEncoder* encoder = resources.recorder.open_compute();

			if (!encoder)
			{
				resources.resources.defer_release(staging);
				return;
			}

			// The source was written by this frame's encoders, so the read takes the
			// queue form of the edge.
			emit_queue_barrier(encoder, barrier_spec{ all_write_stages, MTL::StageBlit, MTL4::VisibilityOptionDevice, true });

			encoder->copyFromTexture(tex, 0, 0, MTL::Origin::Make(0, 0, 0),
				MTL::Size::Make(convert_width, convert_height, 1),
				staging, 0, row_pitch, row_pitch * convert_height);

			// Metal 4 does not order two commands inside one compute encoder, and
			// the staging buffer is the middle of a texture→buffer→texture chain.
			// Without this edge the second copy can observe rows the first has not
			// written, which blacks both the compose and the F12 source.
			emit_barrier(encoder, barrier_spec{ MTL::StageBlit, MTL::StageBlit, MTL4::VisibilityOptionDevice, false });

			encoder->copyFromBuffer(staging, 0, row_pitch, row_pitch * convert_height,
				MTL::Size::Make(convert_width, convert_height, 1),
				convert, 0, 0, MTL::Origin::Make(0, 0, 0));

			resources.recorder.close_encoder();

			tex = convert;
		};

		const auto overlap_info = resources.cache.get_merged_texture_memory_region(
			resources.recorder, address, width, height, pitch, format_bpp, rsx::surface_access::transfer_read);

		// The guest can alias a colour range and a depth range.  The overlap list is
		// ordered by recency, so its last entry may be a depth target that merely
		// shares the address; presenting it would show depth bits through the
		// display-format path.  A present reads colour only, so take the newest
		// section that is not a depth target.  VK takes back() unconditionally
		// but its present is known-good on this title, so the
		// guard stays on the Metal side.
		const auto section_it = std::find_if(overlap_info.rbegin(), overlap_info.rend(),
			[](const auto& section) { return section.surface && !section.surface->is_depth_surface(); });

		if (section_it != overlap_info.rend())
		{
			const auto& section = *section_it;
			surface* target = section.surface;

			if (section.base_address >= address)
			{
				const u32 surface_width = target->get_surface_width<rsx::surface_metrics::samples>();
				const u32 surface_height = target->get_surface_height<rsx::surface_metrics::samples>();
				bool viable = false;

				if (section.base_address == address)
				{
					// The surface either fills the buffer or crops into it.
					viable = (surface_width >= width && surface_height >= height);
				}
				else
				{
					// The surface sits inside the buffer, so the buffer carries a
					// border and the insets must be symmetric.
					const u32 inset_offset = section.base_address - address;
					const u32 inset_y = inset_offset / pitch;
					const u32 inset_x = (inset_offset % pitch) / format_bpp;

					viable = ((surface_width + inset_x + inset_x) == width &&
						(surface_height + inset_y + inset_y) == height);
				}

				if (viable)
				{
					// A transfer access resolves a multisampled surface, so the
					// present always reads one sample per pixel
					//
					target->memory_barrier(resources.recorder, rsx::surface_access::transfer_read);

					if (texture* output = target->get_surface(rsx::surface_access::transfer_read))
					{
						image = output->value();

						// TODO(excise): level 3; per-event trace line.
						MTL_NOTE(3, "Metal 4: present source from the surface, address 0x%x, %ux%u", address, width, height);

						// A multisampled surface resolves to its sample mosaic, which
						// holds samples_x*samples_y texels per guest pixel.  The
						// display wants the averaged pixel, so the present folds the
						// mosaic into a pixel-sized image.
						bool averaged = false;

						if (target->samples() > 1 && target->resolve_surface)
						{
							MTL::Texture*& average = m_present_resolve[eye];
							const u32 average_w = target->width();
							const u32 average_h = target->height();

							// A packed 16-bit format cannot be a shader-write target, so
							// the average lands in RGBA8 and the output pass samples that.
							// The packed bits are decoded to float by the read, so the stored
							// colour is unchanged; only the container differs.
							MTL::PixelFormat average_format = image->pixelFormat();

							if (get_packed_word_layout(average_format) != packed_word_layout::none)
							{
								average_format = MTL::PixelFormat::PixelFormatRGBA8Unorm;
							}

							if (!average || average->width() != average_w || average->height() != average_h ||
								average->pixelFormat() != average_format)
							{
								if (average)
								{
									resources.resources.defer_release(average);
									average = nullptr;
								}

								MTL::TextureDescriptor* descriptor = MTL::TextureDescriptor::alloc()->init();
								descriptor->setTextureType(MTL::TextureType2D);
								descriptor->setPixelFormat(average_format);
								descriptor->setWidth(average_w);
								descriptor->setHeight(average_h);
								descriptor->setUsage(MTL::TextureUsageShaderRead | MTL::TextureUsageShaderWrite);
								average = resources.resources.new_texture(descriptor, MTL::StorageModePrivate);
								descriptor->release();

								if (average)
								{
									resources.resources.make_persistent(average);
								}
							}

							if (average)
							{
								resources.recorder.average_mosaic(image, average);
								image = average;
								averaged = true;
							}
						}

						// After averaging, the image is pixel-sized while the
						// surface metrics are still sample-sized.  Divide first, or the
						// source rectangle runs off the image.
						const u32 mosaic_w = averaged ? surface_width / target->samples_x : surface_width;
						const u32 mosaic_h = averaged ? surface_height / target->samples_y : surface_height;

						std::tie(width, height) = rsx::apply_resolution_scale<true>(
							RSX(m_ctx)->resolution_scaling_config, std::min(mosaic_w, width), std::min(mosaic_h, height));
						enforce_display_format(image);
						return;
					}
				}
			}
		}
		else if (auto* cached = resources.textures.find_texture_from_dimensions<true>(address, format);
			cached && cached->get_raw_texture() && cached->get_raw_texture()->width() >= width &&
			cached->get_raw_texture()->height() >= height)
		{
			// The frame was drawn offscreen or in software and blitted to display.
			image = cached->get_raw_texture()->value();
			enforce_display_format(image);

			// TODO(excise): level 3; per-event trace line.
			MTL_NOTE(3, "Metal 4: present source from the texture cache, address 0x%x", address);
			return;
		}

		// TODO(excise): level 3; per-event trace line.
		MTL_NOTE(3, "Metal 4: flip image was not in the cache, uploading the surface from the CPU (address 0x%x, format 0x%x)", address, format);

		if (!pixel_size || !address || !pitch)
		{
			return;
		}

		// The CPU read below bypasses the cache, so any section that still holds
		// the real pixels has to reach guest memory first.  Without this the read
		// sees the bytes from before the last GPU write, which presents as a
		// whole-image black or grey frame.
		{
			const auto read_range = utils::address_range32::start_length(address, pitch * height);
			constexpr u32 lookup_mask =
				rsx::texture_upload_context::blit_engine_dst |
				rsx::texture_upload_context::framebuffer_storage;
			const auto overlapping = resources.textures.find_texture_from_range<true>(read_range, 0, lookup_mask);
			bool flushed = false;

			for (auto* section : overlapping)
			{
				if (!section->is_synchronized())
				{
					section->copy_texture(resources.recorder, true);
					flushed = true;
				}
			}

			if (flushed)
			{
				resources.recorder.flush_for_readback();
			}

			resources.textures.invalidate_range(resources.recorder, read_range, rsx::invalidation_cause::read);
		}

		const u32 row_bytes = width * pixel_size;
		const u64 length = static_cast<u64>(row_bytes) * height;

		MTL::Texture*& scratch = m_flip_scratch[eye];

		// Rounded allocation, logical extent.  The copy below still
		// addresses `width` by `height`; the padding is never read.
		const u32 scratch_alloc_width = utils::align<u32>(width, 8);
		const u32 scratch_alloc_height = utils::align<u32>(height, 8);

		if (!scratch || scratch->width() != scratch_alloc_width || scratch->height() != scratch_alloc_height ||
			scratch->pixelFormat() != expected_format)
		{
			if (scratch)
			{
				m_frame_resources->resources.defer_release(scratch);
				scratch = nullptr;
			}

			MTL::TextureDescriptor* descriptor = MTL::TextureDescriptor::alloc()->init();
			descriptor->setTextureType(MTL::TextureType2D);
			descriptor->setPixelFormat(expected_format);
			descriptor->setWidth(scratch_alloc_width);
			descriptor->setHeight(scratch_alloc_height);
			descriptor->setUsage(MTL::TextureUsageShaderRead | MTL::TextureUsageRenderTarget);
			scratch = m_frame_resources->resources.new_texture(descriptor, MTL::StorageModePrivate);
			descriptor->release();

			if (!scratch)
			{
				return;
			}

			m_frame_resources->resources.make_persistent(scratch);
		}

		// The guest pitch may not be the host row length, so the staging copy
		// repacks each row.
		MTL::Buffer* staging = m_frame_resources->resources.new_buffer(utils::align(length, 0x1000), MTL::StorageModeShared);

		if (!staging)
		{
			return;
		}

		// Read through the unprotected mirror, the same view the guest window
		// import exposes to the GPU (vm::get_super_ptr).
		const u8* guest = vm::get_super_ptr<const u8>(address);
		u8* host = static_cast<u8*>(staging->contents());

		if (!guest || !host)
		{
			m_frame_resources->resources.defer_release(staging);
			return;
		}

		const u32 copy_bytes = std::min(row_bytes, pitch);

		// The guest window is big-endian.  Vulkan presents the 32-bit
		// formats through be_t<u32> and the FP16 ones word by word, so the CPU
		// fallback has to exchange the same units; a raw memcpy handed BGRA8 the
		// byte-reversed colour.
		const u32 swap_size = (pixel_size == 8) ? 2u : ((pixel_size == 2) ? 2u : ((pixel_size == 4) ? 4u : 1u));

		for (u32 row = 0; row < height; ++row)
		{
			const u64 offset = static_cast<u64>(row) * row_bytes;
			std::memcpy(host + offset, guest + (static_cast<u64>(row) * pitch), copy_bytes);

			if (swap_size > 1)
			{
				u8* const row_data = host + offset;
				const u32 swapped_bytes = copy_bytes & ~(swap_size - 1);

				if (swap_size == 4)
				{
					for (u32 byte = 0; byte < swapped_bytes; byte += 4)
					{
						u32 word = 0;
						std::memcpy(&word, row_data + byte, 4);
						word = std::byteswap(word);
						std::memcpy(row_data + byte, &word, 4);
					}
				}
				else
				{
					for (u32 byte = 0; byte < swapped_bytes; byte += 2)
					{
						u16 word = 0;
						std::memcpy(&word, row_data + byte, 2);
						word = std::byteswap(word);
						std::memcpy(row_data + byte, &word, 2);
					}
				}
			}

			if (copy_bytes < row_bytes)
			{
				// A guest pitch shorter than the host row leaves a tail that the
				// staging buffer never receives; it is carried to the display, so
				// it is cleared rather than left as whatever the heap held.
				std::memset(host + offset + copy_bytes, 0, row_bytes - copy_bytes);
			}
		}

		MTL4::ComputeCommandEncoder* encoder = m_frame_resources->recorder.open_compute();

		if (!encoder)
		{
			m_frame_resources->resources.defer_release(staging);
			return;
		}

		encoder->copyFromBuffer(staging, 0, row_bytes, row_bytes * height, MTL::Size::Make(width, height, 1),
			scratch, 0, 0, MTL::Origin::Make(0, 0, 0));

		m_frame_resources->recorder.close_encoder();
		m_frame_resources->resources.defer_release(staging);

		image = scratch;
	}

	mtl::present_source MTLGSRender::snapshot_present_source(mtl::resource_manager& resources,
		mtl::command_recorder& recorder, const mtl::present_source& source, u64& ticket)
	{
		// The composition runs after the flip returns, so it may not sample a
		// surface or a flip temporary that the next frame can rewrite.  Copy each
		// eye once, on the RSX recorder, and hand the copies to the request.  They
		// are released through the hand-over ticket, so they outlive the
		// composition and the RSX thread never waits for it.
		//
		// The ticket is taken here, before any snapshot release is deferred and
		// before this flip's submit collect runs, and the caller settles it
		// through the request.
		ticket = resources.hold_external();
		const auto make_snapshot = [&](MTL::Texture* image) -> MTL::Texture*
		{
			MTL::TextureDescriptor* descriptor = MTL::TextureDescriptor::alloc()->init();
			descriptor->setTextureType(MTL::TextureType2D);
			descriptor->setPixelFormat(image->pixelFormat());
			descriptor->setWidth(image->width());
			descriptor->setHeight(image->height());
			descriptor->setUsage(MTL::TextureUsageShaderRead);
			MTL::Texture* snapshot = resources.new_texture(descriptor, MTL::StorageModePrivate);
			descriptor->release();
			return snapshot;
		};

		// A matching ring entry is reused only once the previous composition
		// has completed.  While present is still busy the flip falls back to a
		// transient texture, exactly as it did before the ring existed, rather than
		// overwriting an image the present queue is reading.  `leased` keeps the
		// two eyes of one flip from sharing an entry.
		std::array<MTL::Texture*, 3> leased{};

		const auto acquire_snapshot = [&](MTL::Texture* image, bool& transient) -> MTL::Texture*
		{
			transient = false;

			auto lease = [&](MTL::Texture* snapshot) -> MTL::Texture*
			{
				for (MTL::Texture*& used : leased)
				{
					if (!used)
					{
						used = snapshot;
						break;
					}
				}

				return snapshot;
			};

			auto is_leased = [&](MTL::Texture* snapshot)
			{
				return std::find(leased.begin(), leased.end(), snapshot) != leased.end();
			};

			const auto reusable = [&](const frame_resources::present_snapshot& entry)
			{
				return entry.image && !is_leased(entry.image) &&
					resources.external_ticket_complete(entry.last_ticket);
			};

			for (frame_resources::present_snapshot& entry : m_frame_resources->present_snapshots)
			{
				if (reusable(entry) && entry.format == image->pixelFormat() &&
					entry.width == image->width() && entry.height == image->height())
				{
					entry.last_ticket = ticket;
					return lease(entry.image);
				}
			}

			for (frame_resources::present_snapshot& entry : m_frame_resources->present_snapshots)
			{
				if (!entry.image || reusable(entry))
				{
					if (entry.image)
					{
						resources.defer_release_present(entry.image, entry.last_ticket);
					}

					entry.image = make_snapshot(image);

					if (!entry.image)
					{
						return nullptr;
					}

					entry.width = static_cast<u32>(image->width());
					entry.height = static_cast<u32>(image->height());
					entry.format = image->pixelFormat();
					entry.last_ticket = ticket;
					return lease(entry.image);
				}
			}

			// Every ring entry is still sampled by an outstanding composition.
			// A few such extras are fine while the present thread catches up;
			// past that it is not keeping up, and one more full-size texture
			// only deepens the backlog, so the flip is dropped through the same
			// path as a texture that could not be created.
			std::erase_if(m_transient_snapshot_tickets,
				[&](u64 pending_ticket) { return resources.external_ticket_complete(pending_ticket); });

			if (m_transient_snapshot_tickets.size() >= max_transient_snapshots)
			{
				MTL_PROBE_LATCH(2, "present/snapshot backlog");
				return nullptr;
			}

			transient = true;
			MTL::Texture* const made = make_snapshot(image);

			if (made)
			{
				m_transient_snapshot_tickets.push_back(ticket);
			}

			return made;
		};

		const auto copy = [&](MTL::Texture* image) -> MTL::Texture*
		{
			if (!image)
			{
				return nullptr;
			}

			bool transient = false;
			MTL::Texture* snapshot = acquire_snapshot(image, transient);

			if (!snapshot)
			{
				return nullptr;
			}

			MTL4::ComputeCommandEncoder* encoder = recorder.open_compute();

			if (!encoder)
			{
				if (transient)
				{
					resources.defer_release_present(snapshot, ticket);
				}

				return nullptr;
			}

			// The source was written by an earlier encoder of this frame, so the
			// copy takes the queue form of the edge.  The composition waits on the
			// request's value, which orders it behind the commit carrying this copy.
			emit_queue_barrier(encoder, barrier_spec{ all_write_stages, MTL::StageBlit, MTL4::VisibilityOptionDevice, true });

			encoder->copyFromTexture(image, 0, 0, MTL::Origin::Make(0, 0, 0),
				MTL::Size::Make(image->width(), image->height(), 1),
				snapshot, 0, 0, MTL::Origin::Make(0, 0, 0));

			// A ring-owned snapshot stays in the ring; only the fallback copy is
			// released through the present timeline.
			if (transient)
			{
				resources.defer_release_present(snapshot, ticket);
			}

			return snapshot;
		};

		mtl::present_source result = source;

		if (source.image)
		{
			MTL::Texture* const image = copy(source.image);

			if (!image)
			{
				// Present must only ever see a snapshot; returning the live
				// surface would let the surface trim free it while the present queue
				// reads it.  An allocation failure drops this composition instead.
				rsx_log.error("Metal 4: the present snapshot could not be created; dropping the composition");
				return {};
			}

			result.image = image;
		}

		if (source.image2)
		{
			MTL::Texture* const image = copy(source.image2);

			if (!image)
			{
				// See the first eye above.  A stereo request whose second eye
				// has no snapshot cannot expose either eye's surface.
				rsx_log.error("Metal 4: the second present snapshot could not be created; dropping the composition");
				return {};
			}

			result.image2 = image;
		}

		return result;
	}

	// The RSX output is the surface at the flip address.  It is composed into
	// the drawable by the output tier and presented through the one submit path the
	// recorder owns.
	bool MTLGSRender::present_frame(const rsx::display_flip_info_t& info)
	{
		// TODO(excise): level 1; block timer.
		MTL_PERF_SCOPE(1, "present/flip");

		// A flip always owns a frame.  The guest can flip with no draw since the
		// last flip, and the output pass still needs a command buffer, so the frame
		// opens here when it is not already open.  A flip
		// never returns with no present, because that is a frozen image
		//
		if (!m_frame_resources || !m_device || m_device->lost_flag())
		{
			// TODO(excise): level 1; running total.
			MTL_PERF_COUNT(1, "present/flip/no frame resources", 1);
			return false;
		}

		open_frame();

		// A frame that did not open has no command buffer of its own: every
		// encoder this flip would record is reset by the next begin_frame without
		// being committed.  Report the flip as not presented, which is the same
		// answer the checks above give for a device that cannot present.
		if (!m_frame_open)
		{
			MTL_PERF_COUNT(1, "present/flip/frame did not open", 1);
			return false;
		}

		m_profiler.start();

		// The capture window is one presented frame, so the trace starts before
		// the first encoder is recorded and stops after the submit.
		++m_present_frame_count;

#if MTL_DEBUG_LOGS
		// The flip counter the capture and the watchdog join on.  f6ec238bc
		// removed the increment, so every diagnostic named present 0.
		++mtl::diagnostic_present_index;
#endif

		// TODO(excise): level 1; the GPUTrace capture window of this flip.
		mtl::capture_begin_frame(m_present_frame_count, m_device->dev(), m_device->queue());

		// The device's memory budget is checked periodically, before any pass
		// of this flip opens, so a reclaim never has to restart an encoder.  The
		// severity is the device's own comparison of currentAllocatedSize() against
		// the configured budget or its recommendation; moderate
		// pressure drops objects nothing holds, severe pressure also runs the
		// shared section sweep.  The throttle keeps the two driver queries off the
		// per-flip path.
		// Every 30 frames, and the section sweep only at the device's
		// over-allocation level.  "fatal" is the severity the device reports once
		// currentAllocatedSize is past its budget, so this is the Metal equivalent
		// of VK's `is_overallocated()` gate.  A severe-but-under-budget reading
		// drops objects nothing holds but does not re-upload every section.
		constexpr u64 memory_check_period_frames = 30;

		// A cap refusal between checks runs one forced eviction here, at the
		// pass boundary, so the retry can reuse the freed spans.  It never runs
		// inline at the allocation site, where an encoder may be open.
		const bool allocation_refused = m_frame_resources->resources.take_allocation_refused() ||
			(m_present_resources && m_present_resources->resources.take_allocation_refused());

		if (allocation_refused || (m_present_frame_count % memory_check_period_frames) == 0)
		{
			// Live spans, not the driver total: reservations a trim just
			// emptied still count in the total until the idle release, so
			// the ratio would stay fatal no matter what the trim freed.
			const u64 live_bytes = m_frame_resources->resources.live_span_bytes() +
				(m_present_resources ? m_present_resources->resources.live_span_bytes() : 0);
			const auto severity = allocation_refused ? rsx::problem_severity::fatal : m_device->memory_load_severity(live_bytes);

			if (severity > rsx::problem_severity::low)
			{
				mtl::stats::get().memory_pressure_events.fetch_add(1, std::memory_order_relaxed);

				const u64 textures_before = m_frame_resources->textures.memory_in_use();

				if (m_frame_resources->textures.handle_memory_pressure(severity))
				{
					// The cache dropped host copies a unit may still have resolved.
					invalidate_samplers();
				}

				if (severity >= rsx::problem_severity::fatal)
				{
					// "fatal" is a threshold, not an event.  A scene whose steady
					// state sits above the budget would otherwise drop every eligible
					// section every 30 frames and re-upload them all.  The sweep is
					// destructive (it marks each section dirty and drops its host
					// copy, so the next draw uploads it again), so it escalates only
					// when the trim has twice freed less than five percent and the
					// operating system itself reports critical pressure.  No texture
					// is bound at a flip, so there is no exclusion list.
					const u64 textures_after = m_frame_resources->textures.memory_in_use();
					const u64 freed = textures_after < textures_before ? textures_before - textures_after : 0;

					if (mtl::trim_freed_little(freed, textures_before))
					{
						++m_fatal_memory_readings;
					}
					else
					{
						m_fatal_memory_readings = 0;
					}

					if (mtl::pressure_escalation_warranted(m_fatal_memory_readings, m_device->system_memory_critical()) &&
						m_frame_resources->textures.evict_unused({}))
					{
						mtl::stats::get().section_evictions.fetch_add(1, std::memory_order_relaxed);
						invalidate_samplers();
					}
				}
				else
				{
					m_fatal_memory_readings = 0;
				}

				if (m_frame_resources->cache.handle_memory_pressure(m_frame_resources->recorder, severity))
				{
					invalidate_samplers();
				}
			}
		}

		// The resolution scale is a live setting.  A change clones the resident
		// surfaces at the next flip, before the output pass reads them
		//
		const rsx::surface_scaling_config_t active_scaling_config =
		{
			.scale_percent = static_cast<u16>(g_cfg.video.resolution_scale_percent),
			.min_scalable_dimension = static_cast<u16>(g_cfg.video.min_scalable_dimension),
		};

		if (active_scaling_config != RSX(m_ctx)->resolution_scaling_config)
		{
			// A scale change is the most allocation-heavy point of a run, so the
			// caches give memory back first and last.
			// Metal has no queue flush to push the returns through: the frees are
			// deferred to slot completion by the resource manager, so the request
			// is all this path can make.
			const auto reclaim = [this]()
			{
				const u64 live_bytes = m_frame_resources->resources.live_span_bytes() +
					(m_present_resources ? m_present_resources->resources.live_span_bytes() : 0);
				const auto severity = m_device->memory_load_severity(live_bytes);

				if (severity > rsx::problem_severity::low)
				{
					m_frame_resources->cache.handle_memory_pressure(m_frame_resources->recorder, severity);
				}
			};

			reclaim();
			m_frame_resources->cache.sync_scaling_config(m_frame_resources->recorder, active_scaling_config);
			RSX(m_ctx)->resolution_scaling_config = active_scaling_config;
			reclaim();
		}

		auto& resources = *m_frame_resources;
		const u32 slot = resources.recorder.slot();

#if MTL_DEBUG_LOGS
		// TODO(excise): level 1; the state the watchdog stamps while the RSX
		// thread is blocked inside this flip.  A hang is otherwise a silent log.
		diagnostic_watchdog_present = diagnostic_present_index;
		diagnostic_watchdog_frame = static_cast<u32>(diagnostic_frame_index);
		diagnostic_watchdog_slot = slot;
		diagnostic_watchdog_draw = diagnostic_global_draw_id;

		// A gap that the watchdog reported is over.  The frames before it are
		// still the newest history entries, because the blocked flip never took
		// its snapshot, so the hang's inputs are the ones the dump writes.
		if (diagnostic_watchdog_gap.exchange(false))
		{
			rsx_log.notice("Metal 4: watchdog recovery, present %u, frame %u", diagnostic_present_index, diagnostic_watchdog_frame.load());
		}
#endif

		// TODO(excise): level 2; the flip stream and its correlation key.  The flip
		// index below is the frame correlation id: it joins the flip, the acquire and
		// the display stamp of one frame.
		if (info.skip_frame)
		{
			MTL_PROBE_LATCH(2, "present/flip skipped");
		}
		else
		{
			MTL_PROBE_LATCH(2, "present/flip delivered");
		}
		MTL_PROBE_HISTOGRAM(2, "present flip buffer", static_cast<u32>(info.buffer), "display buffer index");

#if MTL_DEBUG_LOGS
		// TODO(excise): level 3; the first flips of the run.
		static u32 diagnostic_flips = 0;

		if (diagnostic_flips < 16)
		{
			MTL_NOTE(3, "Metal 4: flip %u, buffer %u, skip %u",
				diagnostic_flips, static_cast<u32>(info.buffer), info.skip_frame ? 1u : 0u);
		}

		diagnostic_flips++;
#endif // MTL_DEBUG_LOGS

		// The recorder waited for this slot when the frame opened, so a capture that
		// slot recorded its previous time round is readable now.
		{
			// TODO(excise): level 1; block timer.
			MTL_PERF_SCOPE(1, "present/flip/deliver");
			resources.output.deliver(slot, *m_frame);
		}

		const auto& avconfig = g_fxo->get<rsx::avconf>();

		u32 buffer_width = 0;
		u32 buffer_height = 0;
		u32 buffer_pitch = 0;
		u32 av_format = CELL_GCM_TEXTURE_A8R8G8B8;
		MTL::Texture* image = nullptr;
		MTL::Texture* image2 = nullptr;

		// A skipped frame is dropped, not presented late, and the display buffer's
		// declared extent decides whether a present is attempted
		//
		if (!info.skip_frame && info.buffer < m_ctx->display_buffers_count)
		{
			buffer_width = m_ctx->display_buffers[info.buffer].width;
			buffer_height = m_ctx->display_buffers[info.buffer].height;
			buffer_pitch = m_ctx->display_buffers[info.buffer].pitch;

			if (!buffer_width)
			{
				buffer_width = avconfig.resolution_x;
				buffer_height = avconfig.resolution_y;
			}

			if (avconfig.state)
			{
				av_format = avconfig.get_compatible_gcm_format();

				if (!buffer_pitch)
				{
					buffer_pitch = buffer_width * avconfig.get_bpp();
				}

				const size2u video_frame_size = avconfig.video_frame_size();
				buffer_width = std::min(buffer_width, video_frame_size.width);
				buffer_height = std::min(buffer_height, video_frame_size.height);
			}
			else if (!buffer_pitch)
			{
				buffer_pitch = buffer_width * 4;
			}

			// The stereo second eye is resolved from the same guest rectangle the
			// first eye started from, and get_present_source converts the extent to
			// the host space in place, so the guest values are recorded first
			//
			const u32 guest_width = buffer_width;
			const u32 guest_height = buffer_height;

			if (buffer_width && buffer_height)
			{
				// The source is the surface at the display buffer's guest address,
				// not the display-buffer index.
				const u32 address = rsx::get_address(m_ctx, m_ctx->display_buffers[info.buffer].offset, CELL_GCM_LOCATION_LOCAL);

				get_present_source(address, buffer_width, buffer_height, buffer_pitch, av_format, 0, image);

				// EXCISE-BEGIN present-census
				// TODO(excise): level 3; every five seconds the presented stream, its
				// last source and one bounded thumbnail.  This is the instrument that
				// names what the game shows after the video hole (card / movie / menu),
				// which no log or dump of the 20261112-200536 run answered.
				{
					static u64 diagnostic_census_last_ns = 0;
					static u32 diagnostic_census_presents = 0;
					static u32 diagnostic_census_draws = 0;
					static u32 diagnostic_census_dumps = 0;

					if (!diagnostic_census_last_ns)
					{
						diagnostic_census_last_ns = probe::now_ns();
						diagnostic_census_draws = diagnostic_current_draw;
					}

					++diagnostic_census_presents;
					const u64 now = probe::now_ns();

					if (now - diagnostic_census_last_ns >= 5'000'000'000ull)
					{
						const u32 draws = diagnostic_current_draw >= diagnostic_census_draws
							? diagnostic_current_draw - diagnostic_census_draws
							: diagnostic_current_draw;

						MTL_NOTE(3, "Metal 4: present census presents %u draws %u last address 0x%x %ux%u image %s",
							diagnostic_census_presents, draws, address, buffer_width, buffer_height,
							image ? "resolved" : "none");

						if (image && diagnostic_census_dumps < 48)
						{
							dump_host_image(resources.recorder, resources.resources, image, "census",
								static_cast<u32>(now / 1'000'000'000ull), address);
							++diagnostic_census_dumps;
						}

						diagnostic_census_last_ns = now;
						diagnostic_census_presents = 0;
						diagnostic_census_draws = diagnostic_current_draw;
					}
				}
				// EXCISE-END present-census

				// EXCISE-BEGIN present-trace
				static u32 diagnostic_presents = 0;
				// TODO(excise): level 5; the present-source dump budget, per run.
				// A bare run reaches 5-6 presents at this cap; the sparse and
				// capture-window branches would otherwise dump every present.
				constexpr u32 diagnostic_present_dump_budget = 2048;
				static u32 diagnostic_present_dumps = 0;
				// EXCISE-END present-trace

				// TODO(excise): level 2; the present branch.  The source resolves here
				// or it does not, and the two outcomes are different defects.
				if (image)
				{
					MTL_PROBE_LATCH(2, "present/source resolved");
				}
				else
				{
					MTL_PROBE_LATCH(2, "present/source missing");
				}
				// TODO(excise): level 2; the output format of the present.
				MTL_PROBE_HISTOGRAM(2, "present format", static_cast<u32>(av_format), "rsx av format");

				// TODO(excise): level 3; the first presents of the run.
				if (diagnostic_presents < 12)
				{
					MTL_NOTE(3, "Metal 4: present %u, display index %u, address 0x%x, %ux%u, pitch %u, image %s",
						diagnostic_presents, info.buffer, address, buffer_width, buffer_height, buffer_pitch,
						image ? "resolved" : "none");
				}

				// TODO(excise): level 3; the present counter.
				diagnostic_presents++;

#if MTL_DEBUG_LOGS
				// TODO(excise): level 5; the rolling tape's presented frame.  The
				// copy is recorded, not read, so it does not stall the present; F12
				// freezes the ring and one readback at that present writes it.
				if (probe::tape_depth())
				{
					diagnostic_tape_copy(resources.recorder, resources.resources, image,
						address, diagnostic_current_draw, 0, diagnostic_frame_index,
						0, true, false);
				}

				// TODO(excise): level 5; the per-frame witness, present in the log
				// before the key press.  A `live` count for a bound-target sample is
				// the unsafe Metal binding; `copy` is the fixed path.  The per-draw
				// `feedback witness` line above names each binding; this line is the
				// frame's tally and is not bound by the generic site cap, so it still
				// prints when the race is reached.
				if (probe::at_least(5) && (diagnostic_feedback_live || diagnostic_feedback_copy))
				{
					MTL_NOTE_WITNESS(5, "Metal 4: frame witness %llu present %u draw %u, feedback live %u copy %u, black %u",
						static_cast<unsigned long long>(diagnostic_frame_index), diagnostic_present_index,
						diagnostic_current_draw, diagnostic_feedback_live, diagnostic_feedback_copy,
						diagnostic_black_count);
				}

				// The witness and the black tally are per frame, so the count starts
				// over at the present that ends this frame.
				diagnostic_black_count = 0;
				diagnostic_feedback_live = 0;
				diagnostic_feedback_copy = 0;
				diagnostic_feedback_binding_count = 0;
#endif // MTL_DEBUG_LOGS

#if MTL_DEBUG_LOGS
				// TODO(excise): level 5; every presented frame of a capture window.
				// The window is the user's manual sample, and the per-frame present
				// image is what makes the dump a timeline instead of a single still.
				const bool window_present = diagnostic_capture_active();

				if (image && window_present && diagnostic_present_dumps < diagnostic_present_dump_budget &&
					!freeze_present_armed())
				{
					dump_host_image(resources.recorder, resources.resources, image, "present", diagnostic_present_index, address);
					++diagnostic_present_dumps;
				}

				// TODO(excise): level 5; the frame's targets, with their draw and
				// world-draw counts and the source the present path samples.  This
				// is the join between the per-draw `world draw` lines and the
				// presented image: same target, different target, or a format that
				// only the world family writes.
				if (window_present)
				{
					char tally[384];
					usz tally_used = std::snprintf(tally, sizeof(tally), "Metal 4: frame targets frame %llu source 0x%x",
						static_cast<unsigned long long>(diagnostic_frame_index), address);

					for (u32 index = 0; index < diagnostic_frame_target_count && tally_used < sizeof(tally) - 40; ++index)
					{
						tally_used += std::snprintf(tally + tally_used, sizeof(tally) - tally_used,
							" 0x%x/f0x%x/%u/%u",
							diagnostic_frame_targets[index].address, diagnostic_frame_targets[index].format,
							diagnostic_frame_targets[index].draws, diagnostic_frame_targets[index].world);
					}

					MTL_NOTE(5, "%s", tally);
				}
#endif // MTL_DEBUG_LOGS

				if (!image)
				{
					buffer_width = 0;
					buffer_height = 0;
				}
			}

			if (image && avconfig.stereo_enabled) [[unlikely]]
			{
				// The second eye sits below the first, separated by the RSX blanking
				// interval.
				const auto [unused, min_expected_height] = rsx::apply_resolution_scale<true>(
					RSX(m_ctx)->resolution_scaling_config, RSX_SURFACE_DIMENSION_IGNORED, static_cast<u32>(m_ctx->display_buffers[info.buffer].height) + 30);

				if (image->height() < min_expected_height)
				{
					const u32 image_offset = (m_ctx->display_buffers[info.buffer].height + 30) * buffer_pitch + m_ctx->display_buffers[info.buffer].offset;

					// The second eye is its own guest rectangle, so it is resolved
					// from the guest extent and the result replaces the source extent
					// only when it resolved.
					u32 eye_width = guest_width;
					u32 eye_height = guest_height;
					get_present_source(rsx::get_address(m_ctx, image_offset, CELL_GCM_LOCATION_LOCAL), eye_width, eye_height, buffer_pitch, av_format, 1, image2);

					if (image2)
					{
						buffer_width = eye_width;
						buffer_height = eye_height;
					}
				}
				else
				{
					// The first eye already contains both eyes with the blanking
					// interval between them, so the reported height covers one eye and
					// the insets are cropped away.
					const auto [unused2, scaled_buffer_height] = rsx::apply_resolution_scale<true>(
						RSX(m_ctx)->resolution_scaling_config, RSX_SURFACE_DIMENSION_IGNORED, guest_height);
					buffer_height = std::min<u32>(static_cast<u32>(image->height()) - min_expected_height, scaled_buffer_height);
				}
			}
		}

		present_source source{ image, image2, buffer_width, buffer_height };

		// The overlay list and the uids that left the active list are RSX
		// core state, and the composition runs on the present thread.  Snapshot
		// both once, here, while the RSX thread owns them: the shared_ptr copies
		// keep an overlay alive after the manager drops it, and both output tiers
		// retire the same uid set.
		mtl::overlay_list overlay_views;
		std::vector<u32> retired_overlays;

		if (rsx::overlays::display_manager* const manager = RSX(m_ctx)->overlay_manager())
		{
			manager->lock_shared();

			overlay_views.assign(manager->get_views().begin(), manager->get_views().end());

			for (const auto& view : manager->get_dirty())
			{
				retired_overlays.push_back(view->uid);
			}

			manager->unlock_shared();
		}

#if MTL_DEBUG_LOGS
		// TODO(excise): level 5; MTL_PROBE_VARIANT=freeze-present[=<frames>].  A
		// capture window latches the current source and the output chain then draws
		// that copy for <frames> presents.  The live source keeps rendering; only
		// what reaches the screen is held.  The `screenshot` dump above and the
		// `present` dump are skipped while the arm is on so the archive does not
		// show a live frame the user was not looking at.
		if (freeze_present_armed())
		{
			source = freeze_present_source(resources.resources, resources.recorder, source, diagnostic_capture_active());
		}
#endif

		// The capture reads the source before the output path scales it
		// Only a capture the user asked for happens in a
		// run that is not tracing; the periodic one is instrumentation.
#if MTL_DEBUG_LOGS
		// A bounded periodic capture runs beside the user's request, so a session
		// with no key press still yields frames to compare (anti-flood rule).
		const bool screenshot_requested = g_user_asked_for_screenshot.exchange(false);
		const bool user_asked_for_screenshot = screenshot_requested;

		// TODO(excise): level 5; the user's key press is the detector for a
		// transient defect.  The frame they photographed is already encoded, so
		// the window starts at the next frame; a defect that lasts longer than one
		// frame is then captured with its own unit state and sampled images, which
		// a clock-armed window would only reach by luck.
		if (screenshot_requested)
		{
			mtl::capture::arm_window("screenshot", true);

			// EXCISE-BEGIN fp-producer-ledger
			// TODO(excise): level 5; F12 also harvests the producer ledger for
			// four seconds and schedules the static-vs-runtime origin report.
			rsx::producer_ledger::arm(0);
			rsx::producer_origin::scan_async();
			// EXCISE-END fp-producer-ledger
		}
#else
		const bool user_asked_for_screenshot = g_user_asked_for_screenshot.exchange(false);
#endif
		const bool user_is_recording = (g_recording_mode != recording_mode::stopped && m_frame->can_consume_frame());

		if (source.image && (user_asked_for_screenshot || user_is_recording))
		{
			// TODO(excise): level 1; block timer.
			MTL_PERF_SCOPE(1, "present/flip/capture");
			resources.output.request_capture(resources.recorder, resources.constants, source, user_asked_for_screenshot,
				g_cfg.video.record_with_overlays.get(), overlay_views);
		}

#if MTL_DEBUG_LOGS
		// TODO(excise): level 5; the surface the user's capture read.  The
		// periodic present dump does not reach the photographed frame, so without
		// this the screenshot can only be compared with a later, clean frame.
		// The dump runs after the capture is encoded, so it cannot perturb it.
		if (screenshot_requested && source.image)
		{
			const u32 shot = diagnostic_present_index;
			MTL_NOTE(5, "Metal 4: screenshot surface %u, %ux%u", shot,
				static_cast<u32>(source.image->width()), static_cast<u32>(source.image->height()));
			dump_host_image(resources.recorder, resources.resources, source.image, "shot", shot, 0);

			// The ring dump itself runs once, in the common pending path below,
			// so a screenshot and an automatic trigger share the same ordering:
			// the history before the current snapshot, then the forward burst.
		}

		// TODO(excise): level 5; the frozen tape.  The readback runs after the
		// screenshot dump so both see the same submitted stream; the slots before
		// the press are the frames the user was actually looking at.
		diagnostic_tape_flush(resources.recorder);
#endif

		// The CPU-reduction limits are re-evaluated on an emu flip only
		//
		if (info.emu_flip)
		{
			RSX(m_ctx)->display_ctrl().evaluate_cpu_usage_reduction_limits();

			// Post the vsync change to the present thread rather than taking
			// the presenter mutex here, which the present thread can hold across a
			// refresh-interval drawable wait.
			resources.present.request_vsync_update();
		}

		// The composition runs on the present thread after this flip returns,
		// so it may not sample a surface or a flip temporary that the next frame
		// can rewrite.  The snapshot is encoded here, in this frame's commit, and
		// the request's wait value orders the composition behind it.
		//
		// The snapshot took its ticket before its releases were deferred, so
		// the collect that follows this frame's submit below -- and every
		// later one -- leaves ticketed releases until the composition settles
		// the ticket.  The request carries the ticket so the worker settles
		// exactly the claim the snapshot took.
		u64 handover_ticket = 0;
		const mtl::present_source handover_source =
			snapshot_present_source(resources.resources, resources.recorder, source, handover_ticket);

		const u32 target_width = static_cast<u32>(std::max(0, m_frame->client_width()));
		const u32 target_height = static_cast<u32>(std::max(0, m_frame->client_height()));

		// The drawable, the output pass and the present are the present thread's
		// work.  The flip hands it one request and returns, so nothing here waits on
		// the display or on the queue.
		//
		// The scene is its own submission now: the present side opens a second
		// command buffer for the drawable, and it is ordered behind this one by
		// queue order, so this one has to be committed before the request is
		// queued.  A frame with no pass never opened its command buffer, and a
		// submit of nothing is not a commit the queue can order behind.
		const bool scene_submitted = m_frame_open;

		if (m_frame_open)
		{
			resources.recorder.submit();
			m_frame_open = false;
		}

		mtl::present_request request{};
		request.source = handover_source;
		request.release_fence = &resources.resources;
		request.release_ticket = handover_ticket;

		// The composition draws this snapshot instead of reaching into the
		// RSX overlay manager from the present thread.
		request.overlays = std::move(overlay_views);
		request.retire_overlays = retired_overlays;

		// The compose reads the AV state on the present thread.  Capture it here,
		// while the RSX thread still owns it, instead of reading avconf from the
		// present side after the hand-over.
		request.gamma = avconfig.gamma;
		request.limited_range = !g_cfg.video.full_rgb_range_output.get();
		request.stereo = avconfig.stereo_enabled;
		request.aspect = avconfig.aspect;
		request.video_width = avconfig.resolution_x;
		request.video_height = avconfig.resolution_y;
		request.video_state = avconfig.state.load();

		// The debug overlay text is derived from RSX-thread state (the frame
		// statistics, the resolution scaling and the load), so it is built here on
		// the RSX thread.  The present side only reads the overlay manager, under
		// its lock, when it composes.
		if (g_cfg.video.debug_overlay)
		{
			// The segment's pass accounting.  A segment ends at a readback
			// or a frame boundary, so this is the work since the last of either.
			const mtl::pass_graph& graph = resources.recorder.graph();

			rsx::overlays::set_debug_overlay_text(fmt::format(
				"Internal Resolution:      %s\n"
				"RSX Load:                 %3u%%\n"
				"draw calls: %17u\n"
				"submits: %20u\n"
				"draw call setup: %12lldus\n"
				"vertex upload time: %9lldus\n"
				"texture upload time: %8lldus\n"
				"draw call execution: %8lldus\n"
				"submit and flip: %12lldus\n"
				"ring drops: %17llu\n"
				"draws skipped: %14llu\n"
				"pass restarts: %14llu\n"
				"interpreter draws: %10llu\n"
				"guest import evictions: %6llu\n"
				"pass graph: %u passes, %u copies\n"
				"attach load/store/elided KB: %llu/%llu/%llu\n"
				"Program cache lookup ellision: %u/%u",
				info.stats.framebuffer_stats.to_string(RSX(m_ctx)->resolution_scaling_config, !m_config.supports_hw_msaa),
				RSX(m_ctx)->get_load(), info.stats.draw_calls, info.stats.submit_count,
				static_cast<long long>(info.stats.setup_time),
				static_cast<long long>(info.stats.vertex_upload_time),
				static_cast<long long>(info.stats.textures_upload_time),
				static_cast<long long>(info.stats.draw_exec_time),
				static_cast<long long>(info.stats.flip_time),
				static_cast<unsigned long long>(m_ring_drops),
				static_cast<unsigned long long>(m_draws_skipped),
				static_cast<unsigned long long>(mtl::stats::get().pass_restarts.load(std::memory_order_relaxed)),
				static_cast<unsigned long long>(mtl::stats::get().interpreter_draws.load(std::memory_order_relaxed)),
				static_cast<unsigned long long>(mtl::stats::get().guest_import_evictions.load(std::memory_order_relaxed)),
				graph.passes(), graph.copies(),
				static_cast<unsigned long long>(graph.load_bytes() / 1024),
				static_cast<unsigned long long>(graph.store_bytes() / 1024),
				static_cast<unsigned long long>(graph.elided_store_bytes() / 1024),
				info.stats.program_cache_lookups_ellided, info.stats.program_cache_lookups_total));
		}

		// The present side runs on its own queue, so queue order no longer
		// orders it behind this frame's commit.  The request therefore carries the
		// RSX timeline value the composition waits on; a frame that encoded nothing
		// has no value to carry.
		if (scene_submitted)
		{
			request.wait_event = resources.recorder.completion_event();
			request.wait_value = resources.recorder.last_committed_value();
		}
#if MTL_DEBUG_LOGS
		request.present_index = diagnostic_present_index;
		request.frame_index = diagnostic_frame_index;
#endif
		request.info = info;
		request.target_width = target_width;
		request.target_height = target_height;

		// The frame that just ended retires its temporaries and trims the
		// surface store before this flip takes the hand-over's present fence.
		// `trim` honours the present fence, so it must run while the fence
		// still names the previous composition and not the one this flip is about
		// to queue; otherwise the hold this flip takes would make every trim a
		// no-op and invalidated surfaces would never be freed.
		{
			// TODO(excise): level 1; block timer.
			MTL_PERF_SCOPE(1, "present/flip/retire");

			// The RSX-side output tier still needs the retire for the
			// capture-with-overlays renderer.  The present ring's output tier is
			// present-owned and is retired by the present thread after its compose.
			// Both tiers retire the flip's uid snapshot, so a uid that went
			// dirty after the snapshot stays on the manager's dirty list for the next
			// flip instead of losing this tier's images.
			resources.output.retire_overlays(retired_overlays);

			// The manager's dispose is RSX core state.  The present worker
			// publishes the uids it retired, so the dispose runs here, on the thread
			// that owns the manager, and not on the present thread.
			if (rsx::overlays::display_manager* const manager = RSX(m_ctx)->overlay_manager())
			{
				std::vector<u32> disposed;

				{
					std::lock_guard lock(m_overlay_dispose_mutex);
					disposed.swap(m_overlay_dispose);
				}

				if (!disposed.empty())
				{
					manager->dispose(disposed);
				}
			}

			// The cache retires the temporary subresources and the predictor state of
			// the frame that just ended.
			const bool textures_destroyed = resources.textures.on_frame_end();

			// Drop invalidated surfaces whose last GPU user finished and that
			// have been unused for a few frames, then let the store trim itself
			// under pressure.  Vulkan trims every flip; without
			// this the list only ever grows.
			const bool surfaces_destroyed = resources.cache.trim(resources.recorder, rsx::problem_severity::moderate);

			// Trim_sections and purge_unreleased_sections can destroy the image
			// a unit resolved before the flip; the unit's registers did not change, so
			// its next draw would bind the destroyed image.  A flip
			// that released nothing leaves the registers valid, so the rebind is
			// skipped.
			if (textures_destroyed || surfaces_destroyed)
			{
				invalidate_samplers();
			}
		}

		const bool result = submit_present_request(std::move(request));

		// The diagnostics overlay's source, once per second at notice level.  A
		// run without the setting pays one clock read per frame and nothing else.
		if (g_cfg.video.metal_diagnostics)
		{
			const auto now = std::chrono::steady_clock::now();

			if (now >= m_stats_log_deadline)
			{
				m_stats_log_deadline = now + std::chrono::seconds(1);

				// The fault rate is per measured elapsed second, not per
				// nominal second: the deadline drifts with frame timing, and
				// a stall would otherwise report its whole count as "/s".
				const f64 fault_elapsed = std::chrono::duration<f64>(now - m_stats_log_last).count();
				m_stats_log_last = now;
				const u64 guest_faults = g_rsx_faults.exchange(0, std::memory_order_relaxed);
				const f64 guest_fault_rate = fault_elapsed > 0.0 ? guest_faults / fault_elapsed : 0.0;

				mtl::stats& counters = mtl::stats::get();
				rsx_log.notice("Metal 4 stats: renders %llu, computes %llu, commits %llu, waits %llu (%llu us), restarts %llu, "
							   "ring drops %llu, skipped compiling %llu, interpreter %llu/%llu, latched %llu, upload %llu B (tex %llu surf %llu clear %llu conv %llu), readback %llu B, "
							   "pressure %llu evictions %llu, freed surfaces %llu, allocated %llu B, "
							   "pool waits %llu, readback commits %llu, hint commits %llu, "
							   "deferred faults %llu, readbacks %llu, unknown formats %llu/%llu, guest faults %.0f/s",
					static_cast<unsigned long long>(counters.render_encoders.load(std::memory_order_relaxed)),
					static_cast<unsigned long long>(counters.compute_encoders.load(std::memory_order_relaxed)),
					static_cast<unsigned long long>(counters.commits.load(std::memory_order_relaxed)),
					static_cast<unsigned long long>(counters.gpu_waits.load(std::memory_order_relaxed)),
					static_cast<unsigned long long>(counters.wait_microseconds.load(std::memory_order_relaxed)),
					static_cast<unsigned long long>(counters.pass_restarts.load(std::memory_order_relaxed)),
					static_cast<unsigned long long>(counters.ring_drops.load(std::memory_order_relaxed)),
					static_cast<unsigned long long>(counters.draws_skipped_compiling.load(std::memory_order_relaxed)),
					static_cast<unsigned long long>(counters.interpreter_draws.load(std::memory_order_relaxed)),
					static_cast<unsigned long long>(counters.interpreter_refusals.load(std::memory_order_relaxed)),
					static_cast<unsigned long long>(counters.latched_failures.load(std::memory_order_relaxed)),
					static_cast<unsigned long long>(counters.upload_bytes.load(std::memory_order_relaxed)),
					static_cast<unsigned long long>(counters.upload_tag_bytes[0].load(std::memory_order_relaxed)),
					static_cast<unsigned long long>(counters.upload_tag_bytes[1].load(std::memory_order_relaxed)),
					static_cast<unsigned long long>(counters.upload_tag_bytes[2].load(std::memory_order_relaxed)),
					static_cast<unsigned long long>(counters.upload_tag_bytes[3].load(std::memory_order_relaxed)),
					static_cast<unsigned long long>(counters.readback_bytes.load(std::memory_order_relaxed)),
					static_cast<unsigned long long>(counters.memory_pressure_events.load(std::memory_order_relaxed)),
					static_cast<unsigned long long>(counters.section_evictions.load(std::memory_order_relaxed)),
					static_cast<unsigned long long>(counters.surfaces_freed.load(std::memory_order_relaxed)),
					static_cast<unsigned long long>(m_device->dev()->currentAllocatedSize()),
					static_cast<unsigned long long>(counters.pool_waits.load(std::memory_order_relaxed)),
					static_cast<unsigned long long>(counters.readback_commits.load(std::memory_order_relaxed)),
					static_cast<unsigned long long>(counters.hint_commits.load(std::memory_order_relaxed)),
					static_cast<unsigned long long>(counters.deferred_faults.load(std::memory_order_relaxed)),
					static_cast<unsigned long long>(counters.readbacks.load(std::memory_order_relaxed)),
					static_cast<unsigned long long>(counters.unknown_surface_formats.load(std::memory_order_relaxed)),
					static_cast<unsigned long long>(counters.unknown_texture_formats.load(std::memory_order_relaxed)),
					guest_fault_rate);
			}
		}

		// The segment's pass graph, on the same one-second clock.  The store
		// bytes are what the tile traffic actually was; the elided bytes are what
		// the next pass's clear made unnecessary.
		if (g_cfg.video.metal_diagnostics && m_frame_resources)
		{
			const mtl::pass_graph& graph = m_frame_resources->recorder.graph();
			rsx_log.notice("Metal 4 pass graph: passes %u, copies %u, load %llu B, store %llu B, "
						   "elided %llu B (%u elisions), copy %llu B",
				graph.passes(), graph.copies(),
				static_cast<unsigned long long>(graph.load_bytes()),
				static_cast<unsigned long long>(graph.store_bytes()),
				static_cast<unsigned long long>(graph.elided_store_bytes()),
				graph.elisions(),
				static_cast<unsigned long long>(graph.copy_bytes()));
		}

		// EXCISE-BEGIN interpreter-refusal-breakdown
		// TODO(excise): level 2; the refusal-reason breakdown.  The single total says
		// the interpreter is being skipped; the breakdown says whether a title is
		// held back by a texture state the ubershader does not model.  It prints
		// on its own one-second clock, not per frame, and the release scrub
		// removes it.
		if (g_cfg.video.metal_diagnostics && m_frame_resources)
		{
			const auto now = std::chrono::steady_clock::now();

			if (now >= m_refusal_log_deadline)
			{
				const auto refusals = m_frame_resources->interpreter.refusal_counts();
				u64 refused = 0;

				for (const u64 count : refusals)
				{
					refused += count;
				}

				if (refused)
				{
					m_refusal_log_deadline = now + std::chrono::seconds(1);
					rsx_log.notice("Metal 4 interpreter: refused vertex textures %llu, fragment control %llu, "
						"texture state %llu, no output %llu, alpha never %llu",
						static_cast<unsigned long long>(refusals[0]), static_cast<unsigned long long>(refusals[1]),
						static_cast<unsigned long long>(refusals[2]), static_cast<unsigned long long>(refusals[3]),
						static_cast<unsigned long long>(refusals[4]));
				}
			}
		}
		// EXCISE-END interpreter-refusal-breakdown

#if MTL_DEBUG_LOGS
		// TODO(excise): level 1; the watchdog's clock.  It advances after the
		// present, so a stall inside the acquire or the submit is the gap it sees.
		mtl::capture::watchdog_stamp();
#endif

		// The hand-over is complete.  The composition reads the request's
		// snapshot and the AV state copied above, so the RSX thread owns nothing it
		// can still change and does not wait for the present side.  The present
		// queue's own admission bound in submit_present_request keeps a stalled
		// present side from growing the queue without limit.

		// The capture stops after the composition it is meant to include.
		// Ending it before the hand-over wait above cut the compose out of the
		// capture.
		// TODO(excise): level 1; end the GPUTrace capture window of this flip.
		mtl::capture_end_frame(m_present_frame_count);

#if MTL_DEBUG_LOGS
		// TODO(excise): level 5; the rings of the frame that just presented.  The
		// recorder has submitted, but the heap still holds this frame's slot until
		// the next open_frame, so the bytes the GPU read are still here.  The ring
		// keeps twelve frames, which is what lets the next key press reach back to
		// the frame the user was looking at; the forward burst then covers the
		// frames that follow it.
		//
		// The dump starts before this frame's snapshot: the twelve entries it
		// writes as m12..m1 are then the frames before the trigger, and
		// `continue_dump` writes the trigger frame itself as p1.  A trigger that
		// armed in the draw path reaches here through the pending flag.
		if (mtl::capture::dump_pending())
		{
			mtl::capture::dump_pending() = false;
			resources.constants.begin_dump(diagnostic_present_index);
		}

		if (diagnostic_capture_armed)
		{
			resources.constants.extend_dump(static_cast<u32>(diagnostic_snapshot_extend_present));
		}

		resources.constants.snapshot_frame(diagnostic_present_index);
		resources.constants.continue_dump();
#endif

		m_frame_open = false;

		m_ctx->stats.flip_time = m_profiler.duration();
		// TODO(excise): level 1; frame boundary.
		MTL_PERF_FRAME(1);

		// Window bookkeeping only; the present itself happened above.  A skipped
		// frame is dropped, not presented late.
		m_frame->flip(m_context, info.skip_frame);

		return result;
	}

	bool MTLGSRender::submit_present_request(mtl::present_request&& request)
	{
		// The composition always runs on the present thread and the present
		// queue.  The RSX thread only queues the request, so the drawable wait can
		// never sit in front of an RSX commit.
		//
		// The queue is the back pressure: two requests, one composing and one
		// waiting.  A full queue means the present side is behind, and the RSX
		// thread waits here rather than on the display.
		//
		// A backend whose present thread did not come up has no composition path;
		// dropping the flip is the only safe outcome, because the request holds a
		// release fence that nothing would settle.
		if (!m_present_thread)
		{
			if (request.release_fence)
			{
				request.release_fence->abandon_external(request.release_ticket);
			}

			return false;
		}
		//
		// The queue is a ring, not a wait.  A full queue means the present
		// side is behind (a hidden layer, a stalled drawable, a lost device), and the
		// RSX thread must not block on it: the oldest queued flip is dropped and the
		// newest composition wins.  The dropped flip is a display frame the user does
		// not see; the emulated frame itself was already delivered and its buffer
		// accounting is unchanged.
		{
			std::unique_lock lock(m_present_mutex);

			if (!m_present_quit && m_present_queue.size() >= 2)
			{
				// The dropped composition never reads its source, so its fence hold is
				// abandoned without a value; leaving it held would stall releases.
				if (mtl::present_request* const dropped = m_present_queue.front().get();
					dropped && dropped->release_fence)
				{
					dropped->release_fence->abandon_external(dropped->release_ticket);
				}

				m_present_queue.pop_front();
				m_present_dropped.fetch_add(1, std::memory_order_relaxed);

				// EXCISE-BEGIN present-drop-notice
				// One notice per run: a present side that is this far behind is a
				// finding, and one line per dropped flip would be a log storm.
				if (m_present_dropped.load(std::memory_order_relaxed) == 1)
				{
					MTL_NOTE(2, "Metal 4: the present queue overflowed; the oldest queued flip is dropped");
				}
				// EXCISE-END present-drop-notice
			}

			// The snapshot already holds the hand-over (its ring decision
			// needs the pre-hold fence); only a request that arrives
			// without one takes it here.  The composition settles the hold
			// with its own timeline value.
			if (m_frame_resources && !request.release_fence)
			{
				request.release_fence = &m_frame_resources->resources;
				request.release_ticket = request.release_fence->hold_external();
			}

			m_present_queue.push_back(std::make_unique<mtl::present_request>(std::move(request)));
		}

		m_present_ready.notify_one();
		return true;
	}

	void MTLGSRender::present_worker()
	{
		std::unique_lock lock(m_present_mutex);

		while (true)
		{
			m_present_ready.wait(lock, [this] { return m_present_quit || !m_present_queue.empty(); });

			if (m_present_queue.empty())
			{
				// The quit was asked for and the queue is drained.
				break;
			}

			std::unique_ptr<mtl::present_request> request = std::move(m_present_queue.front());
			m_present_queue.pop_front();
			m_present_space.notify_one();
			lock.unlock();

			// Adopt a rebuilt queue handed over by the RSX thread's recovery.
			// This thread owns the present recorder, so the swap happens here,
			// between compositions, where no commit is in flight on it.
			if (m_present_resources)
			{
				if (MTL4::CommandQueue* const rebuilt = m_present_resources->pending_queue.exchange(nullptr, std::memory_order_acq_rel))
				{
					MTL4::CommandQueue* const previous = m_present_resources->recorder.queue();
					m_present_resources->recorder.adopt_queue(rebuilt);

					{
						std::lock_guard presenter_lock(m_presenter_mutex);
						m_frame_resources->present.adopt_queue(rebuilt);
					}

					m_present_resources->resources.replace_residency_queue(previous, rebuilt);
				}
			}

			// The composition calls into AppKit/CoreAnimation helpers, so it
			// gets an autorelease pool, as the drawable fetch does.
			{
				NS::AutoreleasePool* pool = NS::AutoreleasePool::alloc()->init();
				// The completion counter is published under the same mutex the
				// waiter tests its predicate under, so the increment and the
				// notification cannot land between that test and the block.
				//
				// This runs with exceptions disabled, so the composition
				// cannot throw out of the thread: every return path falls through to
				// the publish below.  Keep the publish unconditional rather than
				// wrapping the call in a handler the build does not have.  A
				// composition that faults is a crash, which no catch could recover.
				present_compose(*request);

				// The present ring's overlay temporary images belong to the
				// composition that just ran, so the present side retires them here
				// rather than the RSX flip touching present-owned state. The
				// uids come from the request's snapshot, and the manager's dispose is
				// handed back to the RSX thread, so this thread reads no RSX state.
				if (m_present_resources)
				{
					m_present_resources->output.retire_overlays(request->retire_overlays);

					if (!request->retire_overlays.empty())
					{
						std::lock_guard lock(m_overlay_dispose_mutex);
						m_overlay_dispose.insert(m_overlay_dispose.end(),
							request->retire_overlays.begin(), request->retire_overlays.end());
					}
				}

				// Publish the present queue's timeline value once the composition
				// is committed, so the RSX queue can wait on it before it reuses a
				// resource the composition reads.
				if (m_present_resources)
				{
					const u64 present_value = m_present_resources->recorder.last_committed_value();
					m_present_gpu_value.store(present_value, std::memory_order_release);
					// EXCISE-BEGIN present-publish-note
					// TODO(excise): level 2; the value the RSX queue will wait on next.
					MTL_NOTE(2, "Metal 4: present published value %llu", static_cast<unsigned long long>(present_value));
					// EXCISE-END present-publish-note

					if (request->release_fence)
					{
						request->release_fence->settle_external(request->release_ticket,
							m_present_resources->recorder.completion_event(),
							m_present_resources->recorder.last_committed_value());
					}
				}
				else if (request->release_fence)
				{
					request->release_fence->abandon_external(request->release_ticket);
				}

				pool->release();
			}
			lock.lock();
		}
	}

	bool MTLGSRender::present_acquire(command_recorder& recorder, u32 width, u32 height, MTL::Texture*& target)
	{
		std::lock_guard lock(m_presenter_mutex);
		return m_frame_resources->present.acquire(recorder, width, height, target);
	}

	void MTLGSRender::present_submit(command_recorder& recorder)
	{
		std::lock_guard lock(m_presenter_mutex);
		m_frame_resources->present.present(recorder);
	}

	void MTLGSRender::present_drain()
	{
		{
			std::lock_guard lock(m_present_mutex);
			m_present_quit = true;
		}

		m_present_ready.notify_all();

		// The named thread's destructor aborts and joins; the queue is empty after
		// present_worker sees the quit, so the total it finished equals the total
		// handed over.
		m_present_thread.reset();

		// A request the quit left unqueued still holds the RSX release fence.  It
		// will never be composed, so abandon the hold rather than leave the
		// resource manager waiting on a composition that cannot happen.
		for (const std::unique_ptr<mtl::present_request>& request : m_present_queue)
		{
			if (request && request->release_fence)
			{
				request->release_fence->abandon_external(request->release_ticket);
			}
		}

		m_present_queue.clear();
	}

	bool MTLGSRender::present_compose(const mtl::present_request& request)
	{
		auto& resources = *m_present_resources;
		const present_source& source = request.source;
		const rsx::display_flip_info_t& info = request.info;
		const u32 target_width = request.target_width;
		const u32 target_height = request.target_height;

		// The AV state was captured at hand-over, so the present thread never
		// reads the RSX thread's avconf.  The local copy answers the aspect fit the
		// same way avconf::aspect_convert_region does.
		rsx::avconf avconfig{};
		avconfig.stereo_enabled = request.stereo;
		avconfig.aspect = request.aspect;
		avconfig.resolution_x = request.video_width;
		avconfig.resolution_y = request.video_height;
		avconfig.state = request.video_state;

		// The diagnostics indices of this flip, which the composition reads
		// instead of the RSX thread's counters.
		// TODO(excise): level 5; the flip indices the dump lines below carry.
		[[maybe_unused]] const u64 diagnostic_present_index = request.present_index;
		// TODO(excise): level 5; the frame index the dump lines below carry.
		[[maybe_unused]] const u64 diagnostic_frame_index = request.frame_index;

		// The composition may run on its own queue, where queue order alone
		// does not order it behind the frame's commit.  Wait on the RSX timeline
		// value the request carries before the present encoder reads the source or
		// writes the drawable; on the shared queue the wait is already satisfied.
		resources.recorder.wait_for_event(request.wait_event, request.wait_value);

		// A frame that encoded no draw still needs an open ring slot for the
		// drawable's clear.
		if (!resources.recorder.begin_frame())
		{
			return false;
		}

		// The present ring rotates too.  Without this the constant rings never
		// rewind and every overflow retires a buffer that is only released at the
		// next begin_frame, so overlays, FSR and scaling leaked per flip.
		const u32 present_slot = resources.recorder.slot();
		resources.constants.begin_frame(present_slot);
		resources.output.on_slot_complete(present_slot);

		// The request is the flip's snapshot: the source it resolved, the frame's
		// statistics and the client area it measured.  Everything else below is
		// derived here, because it belongs to the moment the drawable is acquired
		// and not to the moment the flip was submitted.

	MTL::Texture* drawable = nullptr;
	// EXCISE-BEGIN fault-witness-present-source
	MTL::Texture* diagnostic_composed_source = nullptr;
	// EXCISE-END fault-witness-present-source

	// The drawable is acquired even when the present source is missing, so the
	// window shows this flip's black clear and not the previous image
	//
	if (!info.skip_frame && target_width && target_height &&
		present_acquire(resources.recorder, target_width, target_height, drawable))
	{
		// TODO(excise): level 1; block timer.
		MTL_PERF_SCOPE(1, "present/flip/compose");

		// TODO(excise): level 2; the present audit.  A fault on this thread names
		// no resource, so the snapshot the composition is about to read is written
		// down first: the last line before a fault then names the image set (and
		// the timeline value it waited for) that the fault happened on.
		MTL_NOTE(2, "Metal 4: present compose %llu (frame %llu), drawable %p %ux%u, source %p %ux%u, wait %llu",
			static_cast<unsigned long long>(diagnostic_present_index),
			static_cast<unsigned long long>(diagnostic_frame_index),
			static_cast<void*>(drawable), static_cast<u32>(drawable->width()), static_cast<u32>(drawable->height()),
			static_cast<void*>(source.image), source.width, source.height,
			static_cast<unsigned long long>(request.wait_value));

		// The pass writes the drawable it was handed, so the size it covers is the
		// drawable's and not the client area the acquire asked for: a resize leaves
		// the drawables the layer already carries at the old size until they come
		// back round the pool, and a pass that drew past its attachment would be a
		// validation error.  VK measures the swapchain image after the acquire for
		// the same reason.
		const u32 present_width = static_cast<u32>(drawable->width());
		const u32 present_height = static_cast<u32>(drawable->height());
		const areau display_area{ 0, 0, present_width, present_height };
		const areau aspect = (g_cfg.video.stretch_to_display_area.get() || !source.width || !source.height)
			? display_area
			: avconfig.aspect_convert_region({ source.width, source.height }, { present_width, present_height });

		// FSR enlarges the guest image to the aspect rectangle before the output
		// pass, exactly as VK and GL run it before calibration or the blit
		// It encodes compute, so
		// it has to run before the drawable's render pass opens.
		const present_source output_source = resources.output.upscale_source(resources.recorder,
			resources.constants, source, aspect);
		// EXCISE-BEGIN fault-witness-present-source
		diagnostic_composed_source = output_source.image;
		// EXCISE-END fault-witness-present-source

#if MTL_DEBUG_LOGS
		// TODO(excise): level 5; the post-chain middle.  `present-<n>` is the
		// source before the upscaler and the F12 screenshot is the drawable after
		// the compose; this is the image the upscaler produced.  A world that is
		// lit in the source but dark here convicts the upscaler, one that is dark
		// in both is the world shading, and one that is lit here but dark on
		// screen convicts the compose.
		if (diagnostic_capture_active() && output_source.image && output_source.image != source.image &&
			!freeze_present_armed())
		{
			dump_host_image(resources.recorder, resources.resources, output_source.image,
				"upscaled", diagnostic_present_index, 0);
		}

		// TODO(excise): level 5; the three formats of the output chain.  A
		// world that is lit in the source but dark after the upscaler or the
		// compose is a colour-space or range fault in the Metal output path,
		// and the pixel format is where that starts.
		{
			static u32 s_format_lines = 0;

			if (diagnostic_capture_active() && s_format_lines++ < 128)
			{
				MTL_NOTE(5, "Metal 4: present format frame %llu source %ux%u fmt 0x%x, upscaled %ux%u fmt 0x%x, drawable %ux%u fmt 0x%x",
					static_cast<unsigned long long>(diagnostic_frame_index),
					source.width, source.height,
					source.image ? static_cast<u32>(source.image->pixelFormat()) : 0u,
					output_source.width, output_source.height,
					output_source.image ? static_cast<u32>(output_source.image->pixelFormat()) : 0u,
					present_width, present_height, static_cast<u32>(drawable->pixelFormat()));
			}
		}
#endif

		MTL4::RenderPassDescriptor* pass = MTL4::RenderPassDescriptor::alloc()->init();
		MTL::RenderPassColorAttachmentDescriptor* attachment = pass->colorAttachments()->object(0);
		attachment->setTexture(drawable);
		// The area outside the aspect rectangle is the letterbox, and it is black
		//
		attachment->setLoadAction(MTL::LoadActionClear);
					// The recorder chooses the action at the pass close.
			attachment->setStoreAction(MTL::StoreActionUnknown);
		attachment->setClearColor(MTL::ClearColor::Make(0.0, 0.0, 0.0, 1.0));
		// The drawable is the pass's only attachment.  Metal sizes a pass from
		// its attachments, but the fault record and the validation layer read the
		// explicit render-target size, and a descriptor that leaves it at its
		// default reports 1x1 for a full-screen compose.
		pass->setRenderTargetWidth(present_width);
		pass->setRenderTargetHeight(present_height);

		if (MTL4::RenderCommandEncoder* encoder = resources.recorder.open_pass(pass))
		{
			// The output tier samples images that the frame's earlier encoders
			// wrote, and it is not an RSX pass, so the scheduler does not hold
			// this edge.  The read is a later encoder, so the queue form
			// applies.
			emit_queue_barrier(encoder, barrier_spec{ all_write_stages, MTL::StageFragment, MTL4::VisibilityOptionDevice, true });

			resources.output.compose(encoder, resources.constants, drawable, output_source, aspect, display_area,
				request.gamma, request.limited_range, request.stereo, request.overlays);
		}
		else
		{
			// The output pass could not open, so the drawable stays empty.  It is
			// still presented, because a drawable the queue signalled must reach
			// the display or the layer keeps it.
			rsx_log.error("Metal 4: the output pass could not open, so the frame presents empty");
		}

		pass->release();
		// TODO(excise): level 1; running total.
		MTL_PERF_COUNT(1, "present/flip/composed", 1);
	}
	// EXCISE-BEGIN flip-no-acquire
	else
	{
		// TODO(excise): level 1; running total.
		MTL_PERF_COUNT(1, "present/flip/no acquire", 1);
	}
	// EXCISE-END flip-no-acquire

	// Present submits the frame and presents the drawable it holds, so a frame
	// that acquired one always presents it and the ring advances.
	{
		// TODO(excise): level 1; block timer.
		MTL_PERF_SCOPE(1, "present/flip/present");
		// EXCISE-BEGIN fault-witness-present-source
		resources.recorder.note_present_source(diagnostic_composed_source, request.wait_value);
		// EXCISE-END fault-witness-present-source
		present_submit(resources.recorder);
	}

		return drawable != nullptr;
	}

	void MTLGSRender::post_present()
	{
	}
}

#endif // RSX_ENABLE_METAL4
