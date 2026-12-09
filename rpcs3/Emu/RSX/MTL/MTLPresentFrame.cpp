// R8: the flip.  The present side was the last block of MTLGSRender.cpp; it is
// its own unit because a flip is one thing: resolve the guest display buffer,
// hand a composition request to the present thread, and retire the frame.  The
// capture window, the tape and the witness it reads live in MTLCapture.cpp, so
// this file has no state of its own.
#include "MTLDevice.h"

#include "MTLGSRender.h"

#include "MTLBarrier.h"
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
// path (RSXThread.cpp:43, VKPresent.cpp:16).
extern atomic_t<bool> g_user_asked_for_screenshot;
extern atomic_t<recording_mode> g_recording_mode;

#ifdef RSX_ENABLE_METAL4

namespace mtl
{
	// The capture unit owns the window, the tape and the witness; the flip calls
	// them by their unqualified names, as the draw path does, so this unit is the
	// old block moved and not a rewrite.


	// The freeze-present arm is the flip's own probe: it latches the source the
	// compose would sample, so it moves with the flip.
	namespace
	{
	}

	// Resolve the image that carries the RSX output.  A surface at the display
	// address wins, then a texture the cache already holds, then a copy of the guest
	// bytes.  `width` and `height` come back as the image's own extent.
	void MTLGSRender::get_present_source(u32 address, u32& width, u32& height, u32 pitch, u32 format, u8 eye,
		MTL::Texture*& image)
	{
		auto& resources = *m_frame_resources;

		// The display format is a GCM texture format throughout: the AV configuration
		// reports it that way (rsx_utils.cpp:151), the image lookup and the pixel
		// format below take it that way, and the Vulkan present path hands it to this
		// same overload (VKPresent.cpp:314).  The surface-colour overload rejects it
		// ("Invalid color format 0x85" for CELL_GCM_TEXTURE_A8R8G8B8) and the throw
		// ends the RSX thread.
		const u32 format_bpp = rsx::get_format_block_size_in_bytes(format);

		// The format the display expects for this buffer.  The surface and cache
		// paths below can resolve an image that was rendered in a different format
		// ("some devs are creative", VKPresent.cpp:404-430); the correction brings
		// it to this one before the compose samples it.
		const MTL::PixelFormat expected_format = mtl::get_texture_format(format, resources.resources.supports_bc_texture_compression());
		const u32 pixel_size = get_pixel_size(expected_format);

		// The guest bytes are what the display interprets, so the correction is a
		// bitcast: the same bytes read under the declared pixel format, not a
		// channel conversion.  Vulkan does the same (VKPresent.cpp:412-421).  A
		// pair with different texel sizes cannot be bitcast, and is left alone.
		const auto enforce_display_format = [&](MTL::Texture*& tex)
		{
			if (!tex || tex->pixelFormat() == expected_format)
			{
				return;
			}

			const u32 source_size = get_pixel_size(tex->pixelFormat());

			// PF-15: equal texel sizes mean the same bytes are read under the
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
			// PF-19: the allocation is rounded up to the 8-pixel grid the block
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
				// C-34: a pair whose texels are different sizes cannot be bitcast, but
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
				// PF-15: the conversion runs every flip, so the staging buffer is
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
			// queue form of the edge (HLD-03 §2.1 item 6).
			emit_queue_barrier(encoder, barrier_spec{ all_write_stages, MTL::StageBlit, MTL4::VisibilityOptionDevice, true });

			encoder->copyFromTexture(tex, 0, 0, MTL::Origin::Make(0, 0, 0),
				MTL::Size::Make(convert_width, convert_height, 1),
				staging, 0, row_pitch, row_pitch * convert_height);

			// Metal 4 does not order two commands inside one compute encoder, and
			// the staging buffer is the middle of a texture→buffer→texture chain.
			// Without this edge the second copy can observe rows the first has not
			// written, which blacks both the compose and the F12 source (R3-12).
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
		// (VKPresent.cpp:329), but its present is known-good on this title, so the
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
					// border and the insets must be symmetric (GLPresent.cpp:82).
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
					// (VKRenderTargets.cpp:839).
					target->memory_barrier(resources.recorder, rsx::surface_access::transfer_read);

					if (texture* output = target->get_surface(rsx::surface_access::transfer_read))
					{
						image = output->value();


						// A multisampled surface resolves to its sample mosaic, which
						// holds samples_x*samples_y texels per guest pixel.  The
						// display wants the averaged pixel, so the present folds the
						// mosaic into a pixel-sized image (T3).
						bool averaged = false;

						if (target->samples() > 1 && target->resolve_surface)
						{
							MTL::Texture*& average = m_present_resolve[eye];
							const u32 average_w = target->width();
							const u32 average_h = target->height();

							// M-8: a packed 16-bit format cannot be a shader-write target, so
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

						// N15: after averaging, the image is pixel-sized while the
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

			return;
		}


		if (!pixel_size || !address || !pitch)
		{
			return;
		}

		// The CPU read below bypasses the cache, so any section that still holds
		// the real pixels has to reach guest memory first.  Without this the read
		// sees the bytes from before the last GPU write, which presents as a
		// whole-image black or grey frame (C13; VKPresent.cpp:366-388).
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

		// PF-19: rounded allocation, logical extent.  The copy below still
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
		// repacks each row (GLPresent.cpp:127).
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

		// R3-30: the guest window is big-endian.  Vulkan presents the 32-bit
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
		mtl::command_recorder& recorder, const mtl::present_source& source)
	{
		// A-9: the composition runs after the flip returns, so it may not sample a
		// surface or a flip temporary that the next frame can rewrite.  Copy each
		// eye once, on the RSX recorder, and hand the copies to the request.  They
		// are released through the hand-over's external fence, so they outlive the
		// composition and the RSX thread never waits for it.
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

		// B-5: a matching ring entry is reused only once the previous composition
		// has completed.  While present is still busy the flip falls back to a
		// transient texture, exactly as it did before the ring existed, rather than
		// overwriting an image the present queue is reading.  `leased` keeps the
		// two eyes of one flip from sharing an entry.
		std::array<MTL::Texture*, 3> leased{};

		const auto acquire_snapshot = [&](MTL::Texture* image, bool& transient) -> MTL::Texture*
		{
			transient = false;
			const bool reusable = resources.external_fence_ready();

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

			if (reusable)
			{
				for (const frame_resources::present_snapshot& entry : m_frame_resources->present_snapshots)
				{
					if (entry.image && !is_leased(entry.image) && entry.format == image->pixelFormat() &&
						entry.width == image->width() && entry.height == image->height())
					{
						return lease(entry.image);
					}
				}

				for (frame_resources::present_snapshot& entry : m_frame_resources->present_snapshots)
				{
					if (!entry.image)
					{
						entry.image = make_snapshot(image);

						if (!entry.image)
						{
							return nullptr;
						}

						entry.width = static_cast<u32>(image->width());
						entry.height = static_cast<u32>(image->height());
						entry.format = image->pixelFormat();
						return lease(entry.image);
					}
				}

				// The ring is full and every entry is free.  Replace the oldest; the
				// present gate makes the release safe.
				frame_resources::present_snapshot& entry = m_frame_resources->present_snapshots[m_frame_resources->present_snapshot_cursor];
				m_frame_resources->present_snapshot_cursor = (m_frame_resources->present_snapshot_cursor + 1) %
					static_cast<u32>(m_frame_resources->present_snapshots.size());
				resources.defer_release_present(entry.image);
				entry.image = make_snapshot(image);

				if (!entry.image)
				{
					return nullptr;
				}

				entry.width = static_cast<u32>(image->width());
				entry.height = static_cast<u32>(image->height());
				entry.format = image->pixelFormat();
				return lease(entry.image);
			}

			transient = true;
			return make_snapshot(image);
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
					resources.defer_release_present(snapshot);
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
				resources.defer_release_present(snapshot);
			}

			return snapshot;
		};

		mtl::present_source result = source;

		if (source.image)
		{
			MTL::Texture* const image = copy(source.image);

			if (!image)
			{
				// B-5: present must only ever see a snapshot; returning the live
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
				// B-5: see the first eye above.  A stereo request whose second eye
				// has no snapshot cannot expose either eye's surface.
				rsx_log.error("Metal 4: the second present snapshot could not be created; dropping the composition");
				return {};
			}

			result.image2 = image;
		}

		return result;
	}

	// C7.  The RSX output is the surface at the flip address.  It is composed into
	// the drawable by the output tier and presented through the one submit path the
	// recorder owns (HLD-03 §4.9, HLD-06 §2.4).
	bool MTLGSRender::present_frame(const rsx::display_flip_info_t& info)
	{

		// A flip always owns a frame.  The guest can flip with no draw since the
		// last flip, and the output pass still needs a command buffer, so the frame
		// opens here when it is not already open (VKPresent.cpp:471-493).  A flip
		// never returns with no present, because that is a frozen image
		// (GLPresent.cpp:518-519, VKPresent.cpp:983-988).
		if (!m_frame_resources || !m_device || m_device->lost_flag())
		{
			return false;
		}

		open_frame();

		m_profiler.start();

		// R7: the capture window is one presented frame, so the trace starts before
		// the first encoder is recorded and stops after the submit.
		++m_present_frame_count;


		// §8.6: the device's memory budget is checked periodically, before any pass
		// of this flip opens, so a reclaim never has to restart an encoder.  The
		// severity is the device's own comparison of currentAllocatedSize() against
		// the configured budget or its recommendation (MTLDevice.cpp); moderate
		// pressure drops objects nothing holds, severe pressure also runs the
		// shared section sweep.  The throttle keeps the two driver queries off the
		// per-flip path.
		// N46/N52: every 30 frames, and the section sweep only at the device's
		// over-allocation level.  "fatal" is the severity the device reports once
		// currentAllocatedSize is past its budget, so this is the Metal equivalent
		// of VK's `is_overallocated()` gate.  A severe-but-under-budget reading
		// drops objects nothing holds but does not re-upload every section.
		constexpr u64 memory_check_period_frames = 30;

		if ((m_present_frame_count % memory_check_period_frames) == 0)
		{
			const auto severity = m_device->memory_load_severity();

			if (severity > rsx::problem_severity::low)
			{
				mtl::stats::get().memory_pressure_events.fetch_add(1, std::memory_order_relaxed);

				if (m_frame_resources->textures.handle_memory_pressure(severity))
				{
					// The cache dropped host copies a unit may still have resolved.
					invalidate_samplers();
				}

				if (severity >= rsx::problem_severity::fatal)
				{
					// L-13: "fatal" is a threshold, not an event.  A scene whose steady
					// state sits above the budget would otherwise drop every eligible
					// section every 30 frames and re-upload them all, so the sweep waits
					// for two consecutive readings.  The shared sweep marks each section
					// dirty and drops its host copy; the next draw that samples one
					// uploads it again.  No texture is bound at a flip, so there is no
					// exclusion list.
					if (++m_fatal_memory_readings >= 2 &&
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
		// (VKPresent.cpp:1000-1020).
		const rsx::surface_scaling_config_t active_scaling_config =
		{
			.scale_percent = static_cast<u16>(g_cfg.video.resolution_scale_percent),
			.min_scalable_dimension = static_cast<u16>(g_cfg.video.min_scalable_dimension),
		};

		if (active_scaling_config != RSX(m_ctx)->resolution_scaling_config)
		{
			// A scale change is the most allocation-heavy point of a run, so the
			// caches give memory back first and last (VKPresent.cpp:1013-1041).
			// Metal has no queue flush to push the returns through: the frees are
			// deferred to slot completion by the resource manager, so the request
			// is all this path can make.
			const auto reclaim = [this]()
			{
				const auto severity = m_device->memory_load_severity();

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


		// The recorder waited for this slot when the frame opened, so a capture that
		// slot recorded its previous time round is readable now (HLD-06 §2.7).
		{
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
		// (GLPresent.cpp:164, :173-201).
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
			// (VKPresent.cpp:584-585).
			const u32 guest_width = buffer_width;
			const u32 guest_height = buffer_height;

			if (buffer_width && buffer_height)
			{
				// The source is the surface at the display buffer's guest address,
				// not the display-buffer index (VKPresent.cpp:551).
				const u32 address = rsx::get_address(m_ctx, m_ctx->display_buffers[info.buffer].offset, CELL_GCM_LOCATION_LOCAL);

				get_present_source(address, buffer_width, buffer_height, buffer_pitch, av_format, 0, image);


				if (!image)
				{
					buffer_width = 0;
					buffer_height = 0;
				}
			}

			if (image && avconfig.stereo_enabled) [[unlikely]]
			{
				// The second eye sits below the first, separated by the RSX blanking
				// interval (VKPresent.cpp:565).
				const auto [unused, min_expected_height] = rsx::apply_resolution_scale<true>(
					RSX(m_ctx)->resolution_scaling_config, RSX_SURFACE_DIMENSION_IGNORED, static_cast<u32>(m_ctx->display_buffers[info.buffer].height) + 30);

				if (image->height() < min_expected_height)
				{
					const u32 image_offset = (m_ctx->display_buffers[info.buffer].height + 30) * buffer_pitch + m_ctx->display_buffers[info.buffer].offset;

					// The second eye is its own guest rectangle, so it is resolved
					// from the guest extent and the result replaces the source extent
					// only when it resolved (VKPresent.cpp:586-591).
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
					// the insets are cropped away (VKPresent.cpp:593-599).
					const auto [unused2, scaled_buffer_height] = rsx::apply_resolution_scale<true>(
						RSX(m_ctx)->resolution_scaling_config, RSX_SURFACE_DIMENSION_IGNORED, guest_height);
					buffer_height = std::min<u32>(static_cast<u32>(image->height()) - min_expected_height, scaled_buffer_height);
				}
			}
		}

		present_source source{ image, image2, buffer_width, buffer_height };

		// C-22: the overlay list and the uids that left the active list are RSX
		// core state, and the composition runs on the present thread.  Snapshot
		// both once, here, while the RSX thread owns them: the shared_ptr copies
		// keep an overlay alive after the manager drops it, and both output tiers
		// retire the same uid set (C-38).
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


		// The capture reads the source before the output path scales it
		// (VKPresent.cpp:684).  Only a capture the user asked for happens in a
		// run that is not tracing; the periodic one is instrumentation.
		const bool user_asked_for_screenshot = g_user_asked_for_screenshot.exchange(false);
		const bool user_is_recording = (g_recording_mode != recording_mode::stopped && m_frame->can_consume_frame());

		if (source.image && (user_asked_for_screenshot || user_is_recording))
		{
			resources.output.request_capture(resources.recorder, resources.constants, source, user_asked_for_screenshot,
				g_cfg.video.record_with_overlays.get(), overlay_views);
		}


		// The CPU-reduction limits are re-evaluated on an emu flip only
		// (VKPresent.cpp:586-589, GLPresent.cpp:253-257).
		if (info.emu_flip)
		{
			RSX(m_ctx)->display_ctrl().evaluate_cpu_usage_reduction_limits();

			// PF-8: post the vsync change to the present thread rather than taking
			// the presenter mutex here, which the present thread can hold across a
			// refresh-interval drawable wait.
			resources.present.request_vsync_update();
		}

		// A-9: the composition runs on the present thread after this flip returns,
		// so it may not sample a surface or a flip temporary that the next frame
		// can rewrite.  The snapshot is encoded here, in this frame's commit, and
		// the request's wait value orders the composition behind it.
		//
		// F-6: the snapshot is a deferred release on the RSX timeline, so its one
		// risky moment is the collect that follows this frame's submit below.  That
		// collect tests the completion event, which this very commit has not yet
		// signalled (the signal is queued behind the work), so the snapshot cannot
		// be retired there.  Every later collect runs after the request's hold is
		// taken in submit_present_request, and is gated by it.
		const mtl::present_source handover_source =
			snapshot_present_source(resources.resources, resources.recorder, source);

		const u32 target_width = static_cast<u32>(std::max(0, m_frame->client_width()));
		const u32 target_height = static_cast<u32>(std::max(0, m_frame->client_height()));

		// R6: the drawable, the output pass and the present are the present thread's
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

		// C-22: the composition draws this snapshot instead of reaching into the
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

		// A-9: the debug overlay text is derived from RSX-thread state (the frame
		// statistics, the resolution scaling and the load), so it is built here on
		// the RSX thread.  The present side only reads the overlay manager, under
		// its lock, when it composes.
		if (g_cfg.video.debug_overlay)
		{
			// A-5: the segment's pass accounting.  A segment ends at a readback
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

		// N40: the present side runs on its own queue, so queue order no longer
		// orders it behind this frame's commit.  The request therefore carries the
		// RSX timeline value the composition waits on; a frame that encoded nothing
		// has no value to carry.
		if (scene_submitted)
		{
			request.wait_event = resources.recorder.completion_event();
			request.wait_value = resources.recorder.last_committed_value();
		}
		request.info = info;
		request.target_width = target_width;
		request.target_height = target_height;

		// M-1: the frame that just ended retires its temporaries and trims the
		// surface store before this flip takes the hand-over's present fence.
		// `trim` honours the present fence (F-6), so it must run while the fence
		// still names the previous composition and not the one this flip is about
		// to queue; otherwise the hold this flip takes would make every trim a
		// no-op and invalidated surfaces would never be freed.
		{

			// N38: the RSX-side output tier still needs the retire for the
			// capture-with-overlays renderer.  The present ring's output tier is
			// present-owned and is retired by the present thread after its compose.
			// B-6/C-38: both tiers retire the flip's uid snapshot, so a uid that went
			// dirty after the snapshot stays on the manager's dirty list for the next
			// flip instead of losing this tier's images.
			resources.output.retire_overlays(retired_overlays);

			// C-22: the manager's dispose is RSX core state.  The present worker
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
			// the frame that just ended (GLPresent.cpp:535).
			const bool textures_destroyed = resources.textures.on_frame_end();

			// M-1: drop invalidated surfaces whose last GPU user finished and that
			// have been unused for a few frames, then let the store trim itself
			// under pressure.  Vulkan trims every flip (VKPresent.cpp:199); without
			// this the list only ever grows.
			const bool surfaces_destroyed = resources.cache.trim(resources.recorder, rsx::problem_severity::moderate);

			// PF-8: trim_sections and purge_unreleased_sections can destroy the image
			// a unit resolved before the flip; the unit's registers did not change, so
			// its next draw would bind the destroyed image (VKPresent.cpp:204).  A flip
			// that released nothing leaves the registers valid, so the rebind is
			// skipped.
			if (textures_destroyed || surfaces_destroyed)
			{
				invalidate_samplers();
			}
		}

		const bool result = submit_present_request(std::move(request));

		// R7: the diagnostics overlay's source, once per second at notice level.  A
		// run without the setting pays one clock read per frame and nothing else.
		if (g_cfg.video.metal_diagnostics)
		{
			const auto now = std::chrono::steady_clock::now();

			if (now >= m_stats_log_deadline)
			{
				m_stats_log_deadline = now + std::chrono::seconds(1);
				mtl::stats& counters = mtl::stats::get();
				rsx_log.notice("Metal 4 stats: renders %llu, computes %llu, commits %llu, waits %llu (%llu us), restarts %llu, "
							   "ring drops %llu, skipped compiling %llu, interpreter %llu/%llu, latched %llu, upload %llu B, readback %llu B, "
							   "pressure %llu evictions %llu, freed surfaces %llu, allocated %llu B, "
							   "pool waits %llu, readback commits %llu, hint commits %llu, "
							   "deferred faults %llu, readbacks %llu, unknown formats %llu/%llu",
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
					static_cast<unsigned long long>(counters.unknown_texture_formats.load(std::memory_order_relaxed)));
			}
		}

		// A-5: the segment's pass graph, on the same one-second clock.  The store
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


		// A-9: the hand-over is complete.  The composition reads the request's
		// snapshot and the AV state copied above, so the RSX thread owns nothing it
		// can still change and does not wait for the present side.  The present
		// queue's own admission bound in submit_present_request keeps a stalled
		// present side from growing the queue without limit.

		// R3-35: the capture stops after the composition it is meant to include.
		// Ending it before the hand-over wait above cut the compose out of the
		// capture.


		m_frame_open = false;

		m_ctx->stats.flip_time = m_profiler.duration();

		// Window bookkeeping only; the present itself happened above.  A skipped
		// frame is dropped, not presented late (GLPresent.cpp:174-178).
		m_frame->flip(m_context, info.skip_frame);

		return result;
	}

	bool MTLGSRender::submit_present_request(mtl::present_request&& request)
	{
		// A-9: the composition always runs on the present thread and the present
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
			return false;
		}
		//
		// F4/PF-8: the queue is a ring, not a wait.  A full queue means the present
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
					dropped->release_fence->abandon_external();
				}

				m_present_queue.pop_front();
				m_present_dropped.fetch_add(1, std::memory_order_relaxed);

			}

			// F-6: hold the frame's releases from the moment the request is queued.
			// The composition settles the hold with its own timeline value.
			if (m_frame_resources)
			{
				request.release_fence = &m_frame_resources->resources;
				request.release_fence->hold_external();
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

			// N45: the composition calls into AppKit/CoreAnimation helpers, so it
			// gets an autorelease pool, as the drawable fetch does.
			{
				NS::AutoreleasePool* pool = NS::AutoreleasePool::alloc()->init();
				// N36: the completion counter is published under the same mutex the
				// waiter tests its predicate under, so the increment and the
				// notification cannot land between that test and the block.
				//
				// R3-38: this runs with exceptions disabled, so the composition
				// cannot throw out of the thread: every return path falls through to
				// the publish below.  Keep the publish unconditional rather than
				// wrapping the call in a handler the build does not have.  A
				// composition that faults is a crash, which no catch could recover.
				present_compose(*request);

				// A-9: the present ring's overlay temporary images belong to the
				// composition that just ran, so the present side retires them here
				// rather than the RSX flip touching present-owned state.  C-22: the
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

				// F-6: publish the present queue's timeline value once the composition
				// is committed, so the RSX queue can wait on it before it reuses a
				// resource the composition reads.
				if (m_present_resources)
				{
					const u64 present_value = m_present_resources->recorder.last_committed_value();
					m_present_gpu_value.store(present_value, std::memory_order_release);

					if (request->release_fence)
					{
						request->release_fence->settle_external(
							m_present_resources->recorder.completion_event(),
							m_present_resources->recorder.last_committed_value());
					}
				}
				else if (request->release_fence)
				{
					request->release_fence->abandon_external();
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
		// resource manager waiting on a composition that cannot happen (F-6).
		for (const std::unique_ptr<mtl::present_request>& request : m_present_queue)
		{
			if (request && request->release_fence)
			{
				request->release_fence->abandon_external();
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

		// A-9: the AV state was captured at hand-over, so the present thread never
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

		// N40: the composition may run on its own queue, where queue order alone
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

		// N37: the present ring rotates too.  Without this the constant rings never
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

	// The drawable is acquired even when the present source is missing, so the
	// window shows this flip's black clear and not the previous image
	// (GLPresent.cpp:276-281, VKPresent.cpp:781-802).
	if (!info.skip_frame && target_width && target_height &&
		present_acquire(resources.recorder, target_width, target_height, drawable))
	{


		// The pass writes the drawable it was handed, so the size it covers is the
		// drawable's and not the client area the acquire asked for: a resize leaves
		// the drawables the layer already carries at the old size until they come
		// back round the pool, and a pass that drew past its attachment would be a
		// validation error.  VK measures the swapchain image after the acquire for
		// the same reason (VKPresent.cpp:658-660).
		const u32 present_width = static_cast<u32>(drawable->width());
		const u32 present_height = static_cast<u32>(drawable->height());
		const areau display_area{ 0, 0, present_width, present_height };
		const areau aspect = (g_cfg.video.stretch_to_display_area.get() || !source.width || !source.height)
			? display_area
			: avconfig.aspect_convert_region({ source.width, source.height }, { present_width, present_height });

		// FSR enlarges the guest image to the aspect rectangle before the output
		// pass, exactly as VK and GL run it before calibration or the blit
		// (VKPresent.cpp:855-873, GLPresent.cpp:450-457).  It encodes compute, so
		// it has to run before the drawable's render pass opens.
		const present_source output_source = resources.output.upscale_source(resources.recorder,
			resources.constants, source, aspect);


		MTL4::RenderPassDescriptor* pass = MTL4::RenderPassDescriptor::alloc()->init();
		MTL::RenderPassColorAttachmentDescriptor* attachment = pass->colorAttachments()->object(0);
		attachment->setTexture(drawable);
		// The area outside the aspect rectangle is the letterbox, and it is black
		// (GLPresent.cpp:279).
		attachment->setLoadAction(MTL::LoadActionClear);
					// B-4: the recorder chooses the action at the pass close.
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
			// applies (HLD-03 §2.1 item 6).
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
	}

	// Present submits the frame and presents the drawable it holds, so a frame
	// that acquired one always presents it and the ring advances.
	{
		present_submit(resources.recorder);
	}

		return drawable != nullptr;
	}

	void MTLGSRender::post_present()
	{
	}
}

#endif // RSX_ENABLE_METAL4
