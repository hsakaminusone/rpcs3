#include "MTLTextureCache.h"
#include "MTLBarrier.h"
#include "MTLInstrumentation.h"
#include "MTLStats.h"

#ifdef RSX_ENABLE_METAL4

#include "util/asm.hpp"
#include "util/logs.hpp"
#include "Emu/RSX/Utils/algorithm.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <vector>

namespace mtl
{
	void texture_cache::set_blitter(blit_pass* pass, constants_heap* constants)
	{
		// The read-back is a member call, so it uses this cache's own blitter.
		// The old thread-local pointer left a caller on another thread with no
		// scaler and a silent crop.
		m_blitter.bind(pass, constants);
	}

	// A clear writes the guest's fill word into a staging buffer and copies the
	// level whole, so the row padding carries the fill too.  A byte memset cannot
	// express an arbitrary word, so the fill is word-wise with a short tail (a
	// level byte size is not always a multiple of four).
	static void fill_staging_words(void* output, u64 size, u32 word)
	{
		u8* out = static_cast<u8*>(output);

		for (u64 index = 0; index < size;)
		{
			const u32 chunk = static_cast<u32>(std::min<u64>(size - index, sizeof(word)));
			std::memcpy(out + index, &word, chunk);
			index += chunk;
		}
	}

	texture_extent normalize_texture_extent(MTL::TextureType type, u16 width, u16 height, u16 depth, u8 mipmaps)
	{
		texture_extent extent;
		extent.width = std::max<u16>(width, 1);
		extent.height = std::max<u16>(height, 1);
		extent.depth = (type == MTL::TextureType3D) ? std::max<u16>(depth, 1) : 1;

		if (type == MTL::TextureType1D)
		{
			// A 1-D Metal texture has exactly one row; the guest's height field
			// carries no meaning for it.
			extent.height = 1;
		}

		if (type == MTL::TextureTypeCube)
		{
			// The RSX reads the face size from the width field and a cube face is
			// square, so the height follows.
			extent.height = extent.width;
		}

		const u32 largest = std::max<u32>(extent.width, std::max<u32>(extent.height, extent.depth));
		const u32 levels = rsx::floor_log2(largest) + 1;
		extent.mipmaps = static_cast<u8>(std::clamp<u32>(std::max<u32>(mipmaps, 1), 1, levels));
		return extent;
	}

	texture_level_extent get_texture_level_extent(MTL::TextureType type, u32 width, u32 height, u32 depth, u32 level, u32 block_size, bool compressed)
	{
		// A mip level halves in each direction down to one texel, and a 3-D level
		// also halves in depth.  The clear path used the base depth for every level
		// and overran the last slices of a volume.
		const u32 shift = std::min<u32>(level, 15);
		const u32 level_width = std::max<u32>(1u, width >> shift);
		const u32 level_height = std::max<u32>(1u, height >> shift);
		const u32 level_depth = (type == MTL::TextureType3D) ? std::max<u32>(1u, depth >> shift) : 1u;

		texture_level_extent extent;
		extent.width = level_width;
		extent.height = level_height;
		extent.depth = level_depth;

		if (!compressed)
		{
			extent.row_bytes = level_width * block_size;
			extent.rows = level_height;
			return extent;
		}

		// Every DXT format is four by four.  A level smaller than one block is
		// still stored as one whole block, so the block count is the ceiling and
		// never zero.
		constexpr u32 block_edge = 4;
		const u32 blocks_x = std::max<u32>(1u, (level_width + block_edge - 1) / block_edge);
		const u32 blocks_y = std::max<u32>(1u, (level_height + block_edge - 1) / block_edge);
		extent.row_bytes = blocks_x * block_size;
		extent.rows = blocks_y;
		return extent;
	}

	texture_readback_region get_texture_readback_region(u32 width, u32 height, u32 pitch, u32 block_size, bool compressed, u32 byte_offset, u32 tail)
	{
		texture_readback_region region;
		region.width = width;
		region.height = height;

		// A compressed guest row is a row of blocks, so both the row index and the
		// x byte offset are block indices; multiply by the block edge to reach the
		// texel origin Metal takes.
		const u32 block_edge = compressed ? 4u : 1u;

		if (byte_offset && pitch)
		{
			region.y = (byte_offset / pitch) * block_edge;
			region.x = ((byte_offset % pitch) / block_size) * block_edge;
			region.width = (width > region.x) ? width - region.x : 0;
			region.height = (height > region.y) ? height - region.y : 0;

			// The staging buffer keeps the guest layout from the section base, so
			// the destination is the raw byte offset, not the texel origin.
			region.byte_offset = byte_offset;
		}

		if (tail && pitch)
		{
			const u32 rows = (tail / pitch) * block_edge;
			region.height = (region.height > rows) ? region.height - rows : 0;
		}

		return region;
	}

	void texture_cache::upload_texture_data(command_recorder& cmd, texture* dst, u32 gcm_format, bool is_swizzled, const std::vector<rsx::subresource_layout>& layouts) const
	{
		// TODO(excise): level 1; block timer.
		MTL_PERF_SCOPE(1, "texture/upload");
		rsx::texture_uploader_capabilities caps
		{
			// The guest words are copied into staging untouched and exchanged
			// on the GPU (swap_bytes) before the blit reads them, so the CPU no
			// longer walks every uploaded byte.  A format the uploader has to decode
			// or expand itself is unaffected: those paths break out before the plain
			// copy and never report `require_swap`.
			.supports_byteswap = true,
			.supports_vtc_decoding = false,
			.supports_hw_deswizzle = false,
			.supports_zero_copy = false,
			.supports_dxt = cmd.resources().supports_bc_texture_compression(),
			.alignment = 4
		};

		// This command writes only `dst`, so a batch of uploads to different
		// textures does not need the intra-encoder edge between them.
		MTL4::ComputeCommandEncoder* encoder = cmd.open_compute(root_texture_resource(dst->value()));
		if (!encoder)
		{
			return;
		}

		// The uploader decodes one subresource per call, so every level has the
		// same decoded row shape; only the extent changes.  Size them all first and
		// carve one staging buffer: per level, a separate allocation also costs a
		// heap search, a residency commit and a free-list splice.
		const bool decoded_dxt = !caps.supports_dxt &&
			(gcm_format == CELL_GCM_TEXTURE_COMPRESSED_DXT1 ||
			 gcm_format == CELL_GCM_TEXTURE_COMPRESSED_DXT23 ||
			 gcm_format == CELL_GCM_TEXTURE_COMPRESSED_DXT45);

		// On Apple the uploader expands the packed R6G5B5 upload to one BGRA8
		// texel per guest texel (Metal does not hold the format); the staging
		// buffer must cover the expanded rows.
#if defined(__APPLE__)
		const bool expanded_r6g5b5 = gcm_format == CELL_GCM_TEXTURE_R6G5B5;
#else
		const bool expanded_r6g5b5 = false;
#endif
		const bool expanded_blocks = decoded_dxt || expanded_r6g5b5 ||
			gcm_format == CELL_GCM_TEXTURE_COMPRESSED_B8R8_G8R8 ||
			gcm_format == CELL_GCM_TEXTURE_COMPRESSED_R8B8_R8G8;

		struct upload_span
		{
			u64 offset = 0;
			u32 size = 0;
			u32 row_pitch = 0;
			u32 rows = 0;
			u32 image_rows = 0;
			// The element width the GPU exchanges after the uploader wrote
			// the guest words, or zero when the bytes are already host order.
			u32 swap_element_size = 0;
		};

		// The depth packs are decoded from the guest words the uploader
		// leaves in place.  When the conversion kernel exists the staging
		// words join the GPU exchange like every other span and the kernel
		// decodes them into the planes; without it they stay guest-ordered
		// for the CPU decode.
		rsx::surface_depth_format2 depth_decode_format{};
		const bool depth_decoded = get_depth_texture_decode_format(gcm_format, depth_decode_format) &&
			depth_format_needs_decode(depth_decode_format);
		const bool gpu_depth_decode = depth_decoded && cmd.can_decode_depth_upload();

		std::vector<upload_span> spans(layouts.size());
		u64 total_size = 0;

		for (usz index = 0; index < layouts.size(); ++index)
		{
			const rsx::subresource_layout& layout = layouts[index];
			upload_span& span = spans[index];

			if (layout.level >= dst->value()->mipmapLevelCount())
			{
				rsx_log.error("Metal 4: invalid subresource definition for the output texture. Mip level does not exist.");
				continue;
			}

			if (expanded_blocks)
			{
				// The decode path emits one BGRA texel per guest texel.  A DXT block
				// is four by four, so its compressed row is much shorter than the
				// expanded row the uploader writes.
				span.row_pitch = utils::align<u32>(layout.width_in_texel * 4, 4);
				span.image_rows = layout.height_in_texel;
			}
			else
			{
				span.row_pitch = utils::align<u32>(layout.width_in_block * rsx::get_format_block_size_in_bytes(gcm_format), 4);
				span.image_rows = layout.height_in_block;
			}

			// `rows` spans the whole volume for the allocation; a 3D copy advances
			// its source by one image (one slice), not by the volume.
			span.rows = span.image_rows * layout.depth;
			span.size = span.row_pitch * span.rows;

			if (!span.size)
			{
				continue;
			}

			span.offset = total_size;
			total_size = utils::align<u64>(total_size + span.size, 16);
		}

		// The guest bytes this upload reads.
		stats::get().upload_bytes.fetch_add(total_size, std::memory_order_relaxed);

		if (!total_size)
		{
			return;
		}

		// One block from the slot's upload ring, not a fresh buffer per
		// upload.  The block lives until the slot is recycled.
		const command_recorder::upload_allocation staging = cmd.alloc_upload(total_size, 16, command_recorder::upload_tag::texture);
		if (!staging.data)
		{
			// A failed allocation skips the upload rather than faulting: the
			// destination keeps what it held, which is what the clear path does.
			rsx_log.error("Metal 4: the %llu byte upload staging buffer could not be created",
				static_cast<unsigned long long>(total_size));
			return;
		}

		u8* const staging_base = static_cast<u8*>(staging.data);
		if (!staging_base)
		{
			rsx_log.error("Metal 4: the upload staging buffer has no CPU address");
			return;
		}

		for (usz index = 0; index < layouts.size(); ++index)
		{
			const rsx::subresource_layout& layout = layouts[index];
			const upload_span& span = spans[index];

			if (!span.size)
			{
				continue;
			}

			// The uploader writes the whole subresource, so every level starts at its
			// own carved offset and the copies below can run asynchronously.
			u8* const staging_data = staging_base + span.offset;
			rsx::io_buffer io_buf(staging_data, span.size);
			const rsx::texture_memory_info info = rsx::upload_texture_subresource(io_buf, layout, gcm_format, is_swizzled, caps);

			// A plain copy of guest words needs the exchange the CPU used to
			// do.  The uploader reports it exactly for that path, and a decoded or
			// expanded format reports none.
			if (info.require_swap && (gpu_depth_decode || !depth_decoded))
			{
				spans[index].swap_element_size = static_cast<u32>(info.element_size);
			}

#if MTL_DEBUG_LOGS
			// TODO(excise): level 5; the guest bytes and the converted bytes of the
			// uploads.  A swizzled compressed upload looks identical in the host
			// image whether the guest layout was interpreted or not, so the raw and
			// the staging bytes have to be captured together.
			if (probe::at_least(5))
			{
				static u32 diagnostic_uploads = 0;
				static u32 diagnostic_dumps = 0;
				static u64 diagnostic_dump_bytes = 0;
				static u64 diagnostic_keys[512] = {};
				static u32 diagnostic_key_count = 0;

				const u32 address = static_cast<u32>(reinterpret_cast<uintptr_t>(layout.data.data()));
				const u64 key = (static_cast<u64>(address) << 32) ^
					(static_cast<u64>(gcm_format) << 24) ^
					(static_cast<u64>(layout.width_in_texel) << 12) ^
					(static_cast<u64>(layout.height_in_texel) << 4) ^
					(static_cast<u64>(layout.level) << 1) ^
					static_cast<u64>(layout.layer);

				bool seen = false;
				for (u32 index = 0; index < diagnostic_key_count; ++index)
				{
					seen |= diagnostic_keys[index] == key;
				}

				const usz raw_size = layout.data.size();
				const usz scan_size = std::min<usz>({ raw_size, static_cast<usz>(span.size), 1024u * 1024u });
				const u8* raw = layout.data.data();
				const u8* converted = static_cast<const u8*>(staging_data);
				u32 raw_nonzero = 0;
				u32 converted_nonzero = 0;
				u32 raw_distinct = 0;
				u32 converted_distinct = 0;
				u32 raw_first[4] = {};
				u32 converted_first[4] = {};

				for (usz index = 0; index < scan_size; index += sizeof(u32))
				{
					if (!raw)
					{
						break;
					}

					u32 word = 0;
					std::memcpy(&word, raw + index, std::min<usz>(sizeof(word), scan_size - index));
					raw_nonzero += word ? 1u : 0u;
					if (index < 16)
					{
						raw_first[index / 4] = word;
					}
				}

				for (usz index = 0; index < scan_size; index += sizeof(u32))
				{
					if (!converted)
					{
						break;
					}

					u32 word = 0;
					std::memcpy(&word, converted + index, std::min<usz>(sizeof(word), scan_size - index));
					converted_nonzero += word ? 1u : 0u;
					if (index < 16)
					{
						converted_first[index / 4] = word;
					}
				}

				if (raw)
				{
					u8 seen_bytes[256] = {};
					for (usz index = 0; index < raw_size && index < 1024u * 1024u; ++index)
					{
						if (!seen_bytes[raw[index]])
						{
							seen_bytes[raw[index]] = 1;
							raw_distinct++;
						}
					}
				}

				if (converted)
				{
					u8 seen_bytes[256] = {};
					for (u32 index = 0; index < span.size; ++index)
					{
						if (!seen_bytes[converted[index]])
						{
							seen_bytes[converted[index]] = 1;
							converted_distinct++;
						}
					}
				}

				MTL_NOTE(5, "Metal 4: upload %u, address 0x%x fmt 0x%x swizzled %u level %u layer %u, tex %ux%u block %ux%u depth %u pitch %u span.rows %u span.size %u raw %llu, guest %u/%llu nonzero distinct %u first %08x %08x %08x %08x, staging %u/%u nonzero distinct %u first %08x %08x %08x %08x",
					diagnostic_uploads++, address, gcm_format, is_swizzled ? 1u : 0u, layout.level, layout.layer,
					static_cast<u32>(layout.width_in_texel), static_cast<u32>(layout.height_in_texel),
					static_cast<u32>(layout.width_in_block), static_cast<u32>(layout.height_in_block),
					static_cast<u32>(layout.depth), span.row_pitch, span.rows, span.size,
					static_cast<unsigned long long>(raw_size),
					raw_nonzero, static_cast<unsigned long long>(std::max<usz>(raw_size, 1) / 4u), raw_distinct,
					raw_first[0], raw_first[1], raw_first[2], raw_first[3],
					converted_nonzero, span.size ? span.size / 4u : 0u, converted_distinct,
					converted_first[0], converted_first[1], converted_first[2], converted_first[3]);

				if (!seen && diagnostic_key_count < 512 && layout.level == 0)
				{
					diagnostic_keys[diagnostic_key_count++] = key;

					if (diagnostic_dumps < 512 && diagnostic_dump_bytes + raw_size + span.size <= 256u * 1024u * 1024u)
					{
						const u32 index = diagnostic_dumps++;
						const usz raw_write_size = std::min<usz>(raw_size, 16u * 1024u * 1024u);
						diagnostic_dump_bytes += raw_size + span.size;
						char path[512];

						std::snprintf(path, sizeof(path), "%s/guest-%u-addr%x-fmt%x-sw%u-%ux%u-sz%llu.bin",
							probe::dump_directory(), index, address, gcm_format, is_swizzled ? 1u : 0u,
							static_cast<u32>(layout.width_in_texel), static_cast<u32>(layout.height_in_texel),
							static_cast<unsigned long long>(raw_size));
						if (std::FILE* out = std::fopen(path, "wb"))
						{
							if (raw)
							{
								std::fwrite(raw, 1, raw_write_size, out);
							}
							std::fclose(out);
						}

						std::snprintf(path, sizeof(path), "%s/conv-%u-addr%x-fmt%x-sw%u-%ux%u-sz%u.bin",
							probe::dump_directory(), index, address, gcm_format, is_swizzled ? 1u : 0u,
							static_cast<u32>(layout.width_in_texel), static_cast<u32>(layout.height_in_texel), span.size);
						if (std::FILE* out = std::fopen(path, "wb"))
						{
							if (converted)
							{
								std::fwrite(converted, 1, span.size, out);
							}
							std::fclose(out);
						}
					}
				}

				// TODO(excise): level 5; the census and the dump-tex arm.  The
				// census counts BC flat-zero blocks on every DXT upload (the shape of a
				// never-initialised allocation at the sample), and the arm writes the
				// named address' level-0 bytes, bypassing the dedupe keys and the run
				// budgets above (its own budget applies).
				const bool compressed_dxt =
					gcm_format == CELL_GCM_TEXTURE_COMPRESSED_DXT1 ||
					gcm_format == CELL_GCM_TEXTURE_COMPRESSED_DXT23 ||
					gcm_format == CELL_GCM_TEXTURE_COMPRESSED_DXT45;
				const u32 census_block_bytes = (gcm_format == CELL_GCM_TEXTURE_COMPRESSED_DXT1) ? 8u : 16u;
				const u64 census_blocks = compressed_dxt ? (span.size / census_block_bytes) : 0ull;
				const u64 census_zero = compressed_dxt ? probe::bc_zero_block_scan(converted, span.size, census_block_bytes) : 0ull;

				probe::census_note_upload(address, span.size, gcm_format, census_blocks, census_zero, census_block_bytes);

				if (layout.level == 0 && probe::dump_tex_match(address))
				{
					const std::size_t dump_raw = std::min<std::size_t>(raw_size, 16u * 1024u * 1024u);
					char path[512];

					if (raw && probe::dump_tex_take(static_cast<u64>(dump_raw)))
					{
						std::snprintf(path, sizeof(path), "%s/dump-tex-addr%x-raw.bin", probe::dump_directory(), address);

						if (std::FILE* out = std::fopen(path, "wb"))
						{
							std::fwrite(raw, 1, dump_raw, out);
							std::fclose(out);
							MTL_NOTE(5, "Metal 4: dump-tex raw %s, %llu bytes", path, static_cast<unsigned long long>(dump_raw));
						}
					}

					if (converted && probe::dump_tex_take(static_cast<u64>(span.size)))
					{
						std::snprintf(path, sizeof(path), "%s/dump-tex-addr%x-conv.bin", probe::dump_directory(), address);

						if (std::FILE* out = std::fopen(path, "wb"))
						{
							std::fwrite(converted, 1, span.size, out);
							std::fclose(out);
							MTL_NOTE(5, "Metal 4: dump-tex converted %s, %u bytes", path, span.size);
						}
					}
				}
			}
#endif // MTL_DEBUG_LOGS
		}

		// Collect the exchanges of every plain subresource and run them as
		// one fenced batch.  The uploader has already written the guest words into
		// the staging block, which is disjoint per subresource, so no swap depends
		// on another and the copies below all read host-order bytes.
		std::vector<command_recorder::swap_range> swap_ranges;

		for (const upload_span& span : spans)
		{
			if (!span.size || !span.swap_element_size)
			{
				continue;
			}

			swap_ranges.push_back({ staging.offset + span.offset, span.size, span.swap_element_size });
		}

		if (!swap_ranges.empty() && !cmd.swap_bytes_batch(encoder, staging.buffer, swap_ranges))
		{
			// No kernel or a refused edge: exchange on the CPU before any copy
			// publishes guest-order bytes as host-order.
			for (const upload_span& span : spans)
			{
				if (span.size && span.swap_element_size)
				{
					swap_guest_words(staging_base + span.offset, span.size, span.swap_element_size);
				}
			}
		}

		// Encode the copies only after the whole batch is in place.
		for (usz index = 0; index < layouts.size(); ++index)
		{
			const rsx::subresource_layout& layout = layouts[index];
			const upload_span& span = spans[index];

			if (!span.size)
			{
				continue;
			}

			u8* const staging_data = staging_base + span.offset;

			const MTL::TextureType type = dst->value()->textureType();
			const NS::UInteger slice = (type == MTL::TextureTypeCube || type == MTL::TextureType2DArray) ? layout.layer : 0;
			const NS::UInteger z = (type == MTL::TextureType3D) ? layout.layer : 0;

			if (depth_decoded)
			{
				const u32 plane_pitch = layout.width_in_texel * 4;
				const u32 plane_rows = layout.height_in_texel * layout.depth;
				const command_recorder::upload_allocation plane =
					cmd.alloc_upload(static_cast<u64>(plane_pitch) * plane_rows, 16, command_recorder::upload_tag::texture);
				if (!plane.data)
				{
					// A failed allocation skips the remaining uploads rather than
					// faulting on a null CPU address.
					rsx_log.error("Metal 4: the %llu byte depth upload plane buffer could not be created",
						static_cast<unsigned long long>(plane_pitch) * plane_rows);

					// Earlier layouts may already have written the destination.
					if (surface* dst_surface = dynamic_cast<surface*>(dst); dst_surface)
					{
						cmd.note_surface_write(dst_surface->memory_range);
						if (dst_surface->is_depth_surface())
						{
							dst_surface->note_depth_write();
						}
					}

					return;
				}

				const bool want_stencil = rsx::is_depth_stencil_format(depth_decode_format);
				const u32 stencil_pitch = utils::align<u32>(layout.width_in_texel, 4);

				// The stencil plane is a separate resource that the depth copy
				// does not touch.  VK scatters the pack's stencil bytes into it;
				// without that the uploaded texture keeps whatever its
				// allocation held, which a later blit or read-back would expose.
				const command_recorder::upload_allocation stencil =
					want_stencil ? cmd.alloc_upload(static_cast<u64>(stencil_pitch) * plane_rows, 16, command_recorder::upload_tag::texture)
						: command_recorder::upload_allocation{};

				if (want_stencil && !stencil.data)
				{
					rsx_log.error("Metal 4: the %llu byte stencil upload plane buffer could not be created",
						static_cast<unsigned long long>(stencil_pitch) * plane_rows);
				}

				bool gpu_decoded = false;

				if (gpu_depth_decode)
				{
					// The exchange above put the staging words in host order,
					// which is what the kernel reads.  A refused batch fell
					// back to the CPU exchange over the same bytes, so the
					// kernel input is host order either way.
					gpu_decoded = cmd.decode_depth_upload(encoder,
						staging.buffer, staging.offset + span.offset, span.row_pitch,
						plane.buffer, plane.offset, plane_pitch,
						stencil.data ? stencil.buffer : nullptr, stencil.offset, stencil_pitch,
						layout.width_in_texel, plane_rows, depth_decode_format);
				}

				if (!gpu_decoded)
				{
					// Without the GPU route the staging holds the guest words
					// unchanged, so the decode reads big-endian.  With it (the
					// kernel was refused after the exchange ran) the words are
					// already host order and the decode reads them natively.
					const source_order order = gpu_depth_decode ? source_order::host_native : source_order::guest_big_endian;

					decode_depth_plane(plane.data, staging_data,
						layout.width_in_texel, plane_rows, span.row_pitch,
						rsx::get_format_block_size_in_bytes(gcm_format), depth_decode_format, order);

					if (stencil.data)
					{
						decode_stencil_plane(stencil.data, staging_data,
							layout.width_in_texel, plane_rows, span.row_pitch,
							rsx::get_format_block_size_in_bytes(gcm_format), stencil_pitch, order);
					}
				}

				encoder->copyFromBuffer(plane.buffer, plane.offset, plane_pitch, plane_pitch * layout.height_in_texel,
					MTL::Size::Make(layout.width_in_texel, layout.height_in_texel, layout.depth),
					dst->value(), slice, layout.level, MTL::Origin::Make(0, 0, z),
					get_depth_plane_option(dst->value()->pixelFormat(), false));

				if (stencil.data)
				{
					encoder->copyFromBuffer(stencil.buffer, stencil.offset, stencil_pitch, stencil_pitch * layout.height_in_texel,
						MTL::Size::Make(layout.width_in_texel, layout.height_in_texel, layout.depth),
						dst->value(), slice, layout.level, MTL::Origin::Make(0, 0, z),
						get_depth_plane_option(dst->value()->pixelFormat(), true));
				}
			}
			else
			{
				// The exchange of every subresource ran as one batch above.
				encoder->copyFromBuffer(staging.buffer, staging.offset + span.offset,
					span.row_pitch, span.row_pitch * span.image_rows,
					MTL::Size::Make(layout.width_in_texel, layout.height_in_texel, layout.depth),
					dst->value(), slice, layout.level, MTL::Origin::Make(0, 0, z));
			}
		}

		// A destination that is a depth surface changed under its mirror.
		if (surface* dst_surface = dynamic_cast<surface*>(dst); dst_surface)
		{
			cmd.note_surface_write(dst_surface->memory_range);
			if (dst_surface->is_depth_surface())
			{
				dst_surface->note_depth_write();
			}
		}
	}

	void texture_cache::clear_texture(command_recorder& cmd, const texture* image, u32 gcm_format, u8 first_level, u8 level_count, u32 fill_word) const
	{
		if (!image || !level_count)
		{
			return;
		}

		const bool compressed =
			gcm_format == CELL_GCM_TEXTURE_COMPRESSED_DXT1 ||
			gcm_format == CELL_GCM_TEXTURE_COMPRESSED_DXT23 ||
			gcm_format == CELL_GCM_TEXTURE_COMPRESSED_DXT45;

		const u32 block_size = rsx::get_format_block_size_in_bytes(gcm_format);
		const MTL::TextureType type = image->value()->textureType();

		// The host image defines the region a clear may touch.  The guest fields
		// can describe a cube's six faces or a mip chain the host clamped, so a
		// clear driven by them can address past a level or outside the allocation.
		const u32 base_width = static_cast<u32>(image->value()->width());
		const u32 base_height = static_cast<u32>(image->value()->height());
		const u32 base_depth = (type == MTL::TextureType3D) ? static_cast<u32>(image->value()->depth()) : 1u;

		// The clear writes only `image`; consecutive clears of different
		// images are disjoint.
		MTL4::ComputeCommandEncoder* encoder = cmd.open_compute(root_texture_resource(image->value()));
		if (!encoder)
		{
			return;
		}

		for (u32 level = first_level; level < first_level + level_count; ++level)
		{
			if (level >= image->value()->mipmapLevelCount())
			{
				break;
			}

			// The level is a quarter of the previous one in each direction, and a
			// compressed level holds four by four blocks.  A level below one block
			// still occupies a whole block, and a 3-D level shrinks in depth too.
			const texture_level_extent extent = get_texture_level_extent(
				type, base_width, base_height, base_depth, level, block_size, compressed);

			if (!extent.row_bytes || !extent.rows)
			{
				continue;
			}

			const u64 size = static_cast<u64>(extent.row_bytes) * extent.rows * extent.depth;

			// A shared buffer's contents are undefined too, so the fill is
			// explicit rather than an assumption about the allocator. The
			// block comes from the slot's upload ring. A zero clear is a
			// GPU fill, so the common case does not memset the ring on the CPU;
			// only a non-zero poison pattern still needs the word loop.
			const command_recorder::upload_allocation staging = cmd.alloc_upload(size, 4, command_recorder::upload_tag::clear);
			if (!staging.data)
			{
				return;
			}

			if (fill_word == 0)
			{
				encoder->fillBuffer(staging.buffer, NS::Range::Make(staging.offset, size), 0);
			}
			else
			{
				fill_staging_words(staging.data, size, fill_word);
			}

			// A cube keeps its six faces in the slice dimension.  A 3-D volume
			// carries its depth in the copy size.  Only the cube repeats the copy.
			const u32 slices = (type == MTL::TextureTypeCube) ? 6u : 1u;

			for (u32 slice = 0; slice < slices; ++slice)
			{
				encoder->copyFromBuffer(staging.buffer, staging.offset, extent.row_bytes, extent.row_bytes * extent.rows,
					MTL::Size::Make(extent.width, extent.height, extent.depth),
					image->value(), slice, level, MTL::Origin::Make(0, 0, 0));
			}
		}

		// The reused image may hold tile content of the pass that wrote it, and the copies above are blits:
		// the producer-side queue edge makes this encoder's writes visible to everything after it, matching
		// the resolve path and clear_memory/load_background.  On untracked heaps there
		// is no other edge before the next sample of this image.
		emit_producer_barrier(encoder, barrier_spec{ all_write_stages, MTL::StageAll, MTL4::VisibilityOptionDevice });
	}

	void cached_texture_section::copy_texture(command_recorder& cmd, bool miss)
	{
		// TODO(excise): level 1; block timer.
		MTL_PERF_SCOPE(1, "texture/readback copy");
		ensure(exists());

		// A retry starts a new synchronization; only the empty branch below may
		// retire this one without a copy.
		flush_skipped = false;

		// TODO(excise): level 2; a host image read back to guest memory, with the
		// guest format.  A depth guest format here is the depth-plane path.  One
		// latch per branch, because a latch registers its name once per call site.
		if (miss)
		{
			MTL_PROBE_LATCH(2, "texture/readback on miss");
		}
		else
		{
			MTL_PROBE_LATCH(2, "texture/readback on flush");
		}

		MTL_PROBE_HISTOGRAM(2, "texture readback format", static_cast<u32>(gcm_format), "gcm readback format");
		MTL_PROBE_HISTOGRAM(2, "texture readback context", static_cast<u32>(context), "readback context");

		if (!miss) [[likely]]
		{
			baseclass::on_speculative_flush();
		}
		else
		{
			baseclass::on_miss();
		}

		texture* target = vram_texture;
		u32 readback_width = width;
		u32 readback_height = height;

		if (context == rsx::texture_upload_context::framebuffer_storage)
		{
			auto* surf = static_cast<surface*>(vram_texture);

			{
				// TODO(excise): level 1; block timer.
				MTL_PERF_SCOPE(1, "texture/readback copy/barrier");
				surf->memory_barrier(cmd, rsx::surface_access::transfer_read);
			}

			// The guest layout is always the sample mosaic.  When host MSAA is
			// off the image is pixel-sized and when the resolution scale is not 100%
			// it is scaled; either way the copy must not take a crop of it.
			readback_width = width * surf->samples_x;
			readback_height = height * surf->samples_y;

			target = surf->get_surface(rsx::surface_access::transfer_read);
		}

		// The read-back region is the guest grid.  If the host image does not have
		// that shape, a scaled copy into a pooled temporary gives the read-back an
		// image it can address.  A depth image cannot be
		// a colour attachment, so a scaled depth read-back keeps the old crop.
		if (target->width() != readback_width || target->height() != readback_height)
		{
			// The degradation to a clamped partial copy is announced once per
			// shape, and the clamp below names the actual rectangle.  A silent
			// partial read-back looked like a game bug in the capture.
			const auto note_scaled_failure = [&](const char* why)
			{
				const u64 key = (static_cast<u64>(static_cast<u32>(target->pixel_format())) << 32) |
					((static_cast<u64>(readback_width) & 0xffffu) << 16) |
					(static_cast<u64>(readback_height) & 0xffffu);

				if (m_scaled_copy_failures.insert(key).second)
				{
					rsx_log.error("Metal 4: a scaled read-back from %ux%u to %ux%u could not be made (%s); clamping",
						target->width(), target->height(), readback_width, readback_height, why);
				}
			};

			if (!is_depth_format(target->pixel_format()) && cmd.get_blitter())
			{
				if (texture* helper = static_cast<mtl::texture_cache*>(m_tex_cache)->acquire_readback_helper(cmd, target->pixel_format(), readback_width, readback_height))
				{
					cmd.get_blitter()->scale_image(cmd, target->value(), helper->value(),
						areai{0, 0, static_cast<s32>(target->width()), static_cast<s32>(target->height())},
						areai{0, 0, static_cast<s32>(readback_width), static_cast<s32>(readback_height)},
						true);

					target = helper;
				}
				else
				{
					note_scaled_failure("no helper image");
				}
			}
			else if (cmd.get_blitter())
			{
				// The depth image cannot be a colour attachment, so its
				// scaled copy runs as a depth pass into a pooled image of the guest
				// size.  A combined format also needs the source's stencil view, which
				// the pass exports to the destination stencil attachment.
				const bool combined = target->pixel_format() == MTL::PixelFormat::PixelFormatDepth32Float_Stencil8;
				MTL::Texture* stencil_source = nullptr;

				if (combined && context == rsx::texture_upload_context::framebuffer_storage)
				{
					if (auto* surf = static_cast<surface*>(vram_texture); surf && surf->stencil_view())
					{
						stencil_source = surf->stencil_view()->value();
					}
				}

				if (!combined || stencil_source)
				{
					if (texture* helper = static_cast<mtl::texture_cache*>(m_tex_cache)->acquire_readback_helper(cmd, target->pixel_format(), readback_width, readback_height))
					{
						if (cmd.get_blitter()->scale_depth_image(cmd, target->value(), helper->value(), stencil_source))
						{
							target = helper;
						}
						else
						{
							note_scaled_failure("the depth scaler refused");
						}
					}
					else
					{
						note_scaled_failure("no helper image");
					}
				}
				else
				{
					rsx_log.error("Metal 4: a combined depth read-back has no stencil view to scale");
				}
			}
			else
			{
				rsx_log.error("Metal 4: a depth read-back at a size other than the guest size has no scaler");
			}
		}

		const bool compressed =
			gcm_format == CELL_GCM_TEXTURE_COMPRESSED_DXT1 ||
			gcm_format == CELL_GCM_TEXTURE_COMPRESSED_DXT23 ||
			gcm_format == CELL_GCM_TEXTURE_COMPRESSED_DXT45;
		const u32 block_size = rsx::get_format_block_size_in_bytes(gcm_format);

		const auto valid_range = get_confirmed_range();
		u32 transfer_offset = 0;
		u32 transfer_tail = 0;
		if (const auto section_range = get_section_range(); section_range != valid_range)
		{
			transfer_offset = valid_range.start - get_section_base();
			transfer_tail = section_range.end - valid_range.end;
		}

		const texture_readback_region region = get_texture_readback_region(
			readback_width, readback_height, rsx_pitch, block_size, compressed, transfer_offset, transfer_tail);
		u32 transfer_width = region.width;
		u32 transfer_height = region.height;
		u32 transfer_x = region.x;
		u32 transfer_y = region.y;

		// A host image that is smaller than the guest grid (an unscaled
		// temporary, a declined depth scale, a failed allocation) must not be read
		// past its extent: copyFromTexture is undefined outside the texture.  Clamp
		// the rectangle and zero the staging rows below, so the guest sees a safe
		// partial copy instead of an API violation.
		{
			const u32 source_width = static_cast<u32>(target->width());
			const u32 source_height = static_cast<u32>(target->height());
			const u32 clamped_x = std::min(transfer_x, source_width);
			const u32 clamped_y = std::min(transfer_y, source_height);
			const u32 clamped_w = std::min(transfer_width, source_width - clamped_x);
			const u32 clamped_h = std::min(transfer_height, source_height - clamped_y);

			if (clamped_x != transfer_x || clamped_y != transfer_y ||
				clamped_w != transfer_width || clamped_h != transfer_height)
			{
				rsx_log.warning("Metal 4: read-back rectangle %ux%u at %u,%u exceeds the %ux%u host image; clamping",
					transfer_width, transfer_height, transfer_x, transfer_y, source_width, source_height);
				transfer_x = clamped_x;
				transfer_y = clamped_y;
				transfer_width = clamped_w;
				transfer_height = clamped_h;
			}
		}

		// A trimmed region can be empty: the section's confirmed range may not
		// intersect the rectangle at all.  There is nothing to copy to guest memory,
		// and asserting here aborts a title that simply flushed an empty section
		// The synchronization is still complete, so mark it as such and
		// tell flush() that this is a no-copy retirement; leaving synchronized
		// false made flush_set() call flush() and its ensure() aborted the RSX
		// thread.
		if (!transfer_width || !transfer_height)
		{
			synchronized = true;
			flush_skipped = true;
			sync_timestamp = rsx::get_shared_tag();
			return;
		}

		// A second read-back can arrive before the first is mapped.  Complete
		// the pending one before this call can move or reuse its staging plane or
		// its transformed-copy plane; otherwise the first copy's destination is
		// freed while it is still pending.
		bool readback_completed = true;

		if (m_readback_cmd || m_readback_encode != readback_encode::none)
		{
			readback_completed = flush_deferred_readback();
		}

		const u32 staging_size = std::max<u32>(rsx_pitch * readback_height, static_cast<u32>(get_section_size()));
		if (!m_staging || m_staging->value()->length() < staging_size)
		{
			// TODO(excise): level 1; block timer.
			MTL_PERF_SCOPE(1, "texture/readback copy/staging");
			// The completed buffer returns to the pool for the next section
			// that needs its size; a timed-out copy can still write it, so
			// that one takes the timeline release instead.
			release_readback_buffers(readback_completed);
			m_staging = acquire_readback_staging(cmd, staging_size);
			if (!m_staging || !m_staging->value())
			{
				// assign() only stores the pointer; every later use dereferences it.
				rsx_log.error("Metal 4: the %llu byte read-back staging buffer could not be created",
					static_cast<unsigned long long>(staging_size));
				m_staging.reset();
				return;
			}
			// TODO(excise): level 1; running total.
			MTL_PERF_COUNT(1, "texture/readback staging bytes", staging_size);
		}

		real_pitch = rsx_pitch;

		MTL4::ComputeCommandEncoder* encoder = cmd.open_compute();
		if (!encoder)
		{
			return;
		}

		// The staging buffer keeps the guest row pitch, so the base imp_flush is a
		// straight memcpy.
		const u32 dst_offset = region.byte_offset;

		// Zero what this copy does not write before it runs.  A clamped copy
		// leaves the right-hand columns (and any short rows) at a defined value
		// rather than at whatever the pooled staging buffer held.
		//
		// Only the complement of the copied rectangle is cleared.  A full-row
		// copy used to memset the whole guest span for bytes it then overwrote.
		if (void* staging = m_staging->value()->contents())
		{
			const u64 length = m_staging->value()->length();
			const u64 pitch = rsx_pitch;
			const u64 rows = readback_height;

			const auto zero = [&](u64 offset, u64 bytes)
			{
				if (offset < length && bytes)
				{
					std::memset(static_cast<u8*>(staging) + offset, 0, std::min<u64>(bytes, length - offset));
				}
			};

			if (dst_offset < length)
			{
				// Rows above and below the copied rectangle.
				zero(dst_offset, std::min<u64>(static_cast<u64>(transfer_y) * pitch, pitch * rows));
				zero(dst_offset + static_cast<u64>(transfer_y + transfer_height) * pitch,
					static_cast<u64>(rows > transfer_y + transfer_height ? rows - (transfer_y + transfer_height) : 0) * pitch);

				// The left and right margins of the copied rows.
				const u64 covered_from = static_cast<u64>(transfer_x) * block_size;
				const u64 covered_to = static_cast<u64>(transfer_x + transfer_width) * block_size;

				if (covered_from || covered_to < pitch)
				{
					for (u32 row = 0; row < transfer_height; ++row)
					{
						const u64 row_start = dst_offset + static_cast<u64>(transfer_y + row) * pitch;
						zero(row_start, std::min<u64>(covered_from, pitch));
						zero(row_start + std::min<u64>(covered_to, pitch), pitch - std::min<u64>(covered_to, pitch));
					}
				}
			}
		}

		MTL::Texture* source = target->value();
		const MTL::PixelFormat format = source->pixelFormat();

		// The guest depth pack is not the Metal depth plane.  z16_uint happens
		// to share the word, but z16_float and both
		// z24s8 forms need the upload decode inverted.  The plane copy is staged and
		// waited for, then the CPU encodes it into the guest-pitch staging row.
		rsx::surface_depth_format2 depth_format{};
		bool is_depth_section = false;

		if (context == rsx::texture_upload_context::framebuffer_storage)
		{
			depth_format = static_cast<surface*>(vram_texture)->get_surface_depth_format();
			is_depth_section = true;
		}
		else
		{
			is_depth_section = get_depth_texture_decode_format(gcm_format, depth_format);
		}

		if (is_depth_section && is_depth_texture() && depth_format_needs_decode(depth_format))
		{
			const u32 bpp = rsx::get_format_block_size_in_bytes(gcm_format);
			const u32 plane_pitch = transfer_width * 4;
			const u32 plane_rows = transfer_height;
			const u32 stencil_pitch = (transfer_width + 3u) & ~3u;
			const bool combined = rsx::is_depth_stencil_format(depth_format);
			const u64 depth_bytes = static_cast<u64>(plane_pitch) * plane_rows;
			const u64 stencil_bytes = combined ? static_cast<u64>(stencil_pitch) * plane_rows : 0;
			buffer* plane = readback_plane(cmd, depth_bytes + stencil_bytes);

			if (!plane)
			{
				rsx_log.error("Metal 4: the depth read-back staging buffer could not be created");
				return;
			}

			encoder->copyFromTexture(source, 0, 0,
				MTL::Origin::Make(transfer_x, transfer_y, 0),
				MTL::Size::Make(transfer_width, transfer_height, 1),
				plane->value(), 0, plane_pitch, plane_pitch * plane_rows,
				get_depth_plane_option(format, false));

			if (combined)
			{
				encoder->copyFromTexture(source, 0, 0,
					MTL::Origin::Make(transfer_x, transfer_y, 0),
					MTL::Size::Make(transfer_width, transfer_height, 1),
					plane->value(), depth_bytes, stencil_pitch, stencil_pitch * plane_rows,
					get_depth_plane_option(format, true));
			}

			// The kernel encodes the planes into the staging pack in this
			// encoder, and the word exchange after it restores guest order.
			// The element alignment the exchange needs must hold up front,
			// or the CPU encode below stays in charge.
			const u32 element_size = guest_endian_element_size(bpp);
			const u64 pack_length = static_cast<u64>(rsx_pitch) * transfer_height;
			const bool exchange_aligned = element_size == 0 ||
				((dst_offset % element_size) == 0 && (pack_length % element_size) == 0);

			if (exchange_aligned && cmd.can_encode_depth_readback() &&
				cmd.encode_depth_readback(encoder,
					plane->value(), 0, plane_pitch,
					combined ? plane->value() : nullptr, depth_bytes, stencil_pitch,
					m_staging->value(), dst_offset, rsx_pitch,
					transfer_width, transfer_height, depth_format))
			{
				if (element_size)
				{
					if (cmd.swap_bytes(encoder, m_staging->value(), dst_offset, pack_length, element_size))
					{
						m_deferred_swap_element = 0;
					}
					else
					{
						// The GPU exchange is unavailable; the read-back wait
						// makes the kernel's words valid and the CPU exchange
						// at the map restores guest order.
						m_deferred_swap_offset = dst_offset;
						m_deferred_swap_length = pack_length;
						m_deferred_swap_element = element_size;
					}
				}

				publish_readback(cmd);

				// TODO(excise): level 1; running total.
				MTL_PERF_COUNT(1, "texture/readback bytes", pack_length);

				synchronized = true;
				sync_timestamp = rsx::get_shared_tag();
				return;
			}

			publish_readback(cmd);
			m_readback_encode = readback_encode::depth;
			m_readback_encode_dst = dst_offset;
			m_readback_encode_width = transfer_width;
			m_readback_encode_height = transfer_height;
			m_readback_encode_pitch = rsx_pitch;
			m_readback_encode_format = static_cast<u32>(depth_format);
			m_readback_encode_bpp = bpp;
			m_readback_stencil_offset = combined ? static_cast<u32>(depth_bytes) : 0;
			m_readback_stencil_pitch = combined ? stencil_pitch : 0;

			// TODO(excise): level 1; running total.
			MTL_PERF_COUNT(1, "texture/readback bytes", static_cast<u64>(rsx_pitch) * transfer_height);

			synchronized = true;
			sync_timestamp = rsx::get_shared_tag();
			return;
		}

		// A framebuffer-storage section is the surface itself; a packed colour surface
		// stores blue in the high field of the Metal packed word, so the raw row copy
		// misaligns the guest pack, so the encode below is its colour counterpart
		// of the depth decode.
		if (context == rsx::texture_upload_context::framebuffer_storage)
		{
			if (auto* surf = static_cast<surface*>(vram_texture); surf && !surf->is_depth_surface())
			{
				const rsx::surface_color_format color_format = surf->get_surface_color_format();

				if (packed_format_needs_convert(color_format))
				{
					const u32 plane_pitch = transfer_width * 2;
					const u32 plane_rows = transfer_height;
					buffer* plane = readback_plane(cmd, static_cast<u64>(plane_pitch) * plane_rows);

					if (!plane)
					{
						rsx_log.error("Metal 4: the packed colour read-back staging buffer could not be created");
						return;
					}

					encoder->copyFromTexture(source, 0, 0,
						MTL::Origin::Make(transfer_x, transfer_y, 0),
						MTL::Size::Make(transfer_width, transfer_height, 1),
						plane->value(), 0, plane_pitch, plane_pitch * plane_rows);

					publish_readback(cmd);
					m_readback_encode = readback_encode::packed16;
					m_readback_encode_dst = dst_offset;
					m_readback_encode_width = transfer_width;
					m_readback_encode_height = transfer_height;
					m_readback_encode_pitch = rsx_pitch;
					m_readback_encode_format = static_cast<u32>(color_format);

					// TODO(excise): level 1; running total.
					MTL_PERF_COUNT(1, "texture/readback bytes", static_cast<u64>(rsx_pitch) * transfer_height);

					synchronized = true;
					sync_timestamp = rsx::get_shared_tag();
					return;
				}
			}
		}

		// An R6G5B5 texture read back leaving a shader_read section takes the same
		// boundary as the packed colour surface: the Apple upload expands the guest
		// pack to BGRA8, so the host image holds one expanded texel per guest
		// texel and the raw row copy returns bytes the guest cannot read.  The encode
		// narrows the plane back into the guest pack; this is the texture arm of
		// the packed16 pair (the surface arm is the framebuffer_storage branch
		// above).  Every other format keeps the raw path: the packed 16-bit texture
		// hosts stay packed on Apple, with the host word layout noted at
		// get_texture_format.
#if defined(__APPLE__)
		if (context == rsx::texture_upload_context::shader_read && gcm_format == CELL_GCM_TEXTURE_R6G5B5)
		{
			const u32 plane_pitch = transfer_width * 4;
			const u32 plane_rows = transfer_height;
			buffer* plane = readback_plane(cmd, static_cast<u64>(plane_pitch) * plane_rows);

			if (!plane)
			{
				rsx_log.error("Metal 4: the r6g5b5 read-back staging buffer could not be created");
				return;
			}

			encoder->copyFromTexture(source, 0, 0,
				MTL::Origin::Make(transfer_x, transfer_y, 0),
				MTL::Size::Make(transfer_width, transfer_height, 1),
				plane->value(), 0, plane_pitch, plane_pitch * plane_rows);

			publish_readback(cmd);
			m_readback_encode = readback_encode::r6g5b5;
			m_readback_encode_dst = dst_offset;
			m_readback_encode_width = transfer_width;
			m_readback_encode_height = transfer_height;
			m_readback_encode_pitch = rsx_pitch;

			// TODO(excise): level 1; running total.
			MTL_PERF_COUNT(1, "texture/readback bytes", static_cast<u64>(rsx_pitch) * transfer_height);

			synchronized = true;
			sync_timestamp = rsx::get_shared_tag();
			return;
		}
#endif

		{
			// TODO(excise): level 1; block timer.
			MTL_PERF_SCOPE(1, "texture/readback copy/encode");

			if (format == MTL::PixelFormat::PixelFormatDepth32Float_Stencil8)
			{
				encoder->copyFromTexture(source, 0, 0,
					MTL::Origin::Make(transfer_x, transfer_y, 0),
					MTL::Size::Make(transfer_width, transfer_height, 1),
					m_staging->value(), dst_offset, rsx_pitch, rsx_pitch * transfer_height,
					get_depth_plane_option(format, false));
			}
			else
			{
				encoder->copyFromTexture(source, 0, 0,
					MTL::Origin::Make(transfer_x, transfer_y, 0),
					MTL::Size::Make(transfer_width, transfer_height, 1),
					m_staging->value(), dst_offset, rsx_pitch, rsx_pitch * transfer_height);

				// The raw copy moved the host words unchanged.  A surface whose
				// guest layout is big-endian needs the word exchange the upload and
				// write-back already do, or a flushed-then-reloaded surface comes
				// back with reversed channels.  The depth and packed-16 branches above
				// encode the guest order themselves and never reach this one.
				if (pack_unpack_swap_bytes)
				{
					if (const u32 element_size = guest_endian_element_size(
						rsx::get_format_block_size_in_bytes(get_gcm_format())))
					{
						const u64 length = static_cast<u64>(rsx_pitch) * transfer_height;

						if ((dst_offset % element_size) || (length % element_size))
						{
							rsx_log.error("Metal 4: a byte-swapped read-back is not element-aligned");
						}
						else if (cmd.swap_bytes(encoder, m_staging->value(), dst_offset, length, element_size))
						{
							m_deferred_swap_element = 0;
						}
						else
						{
							// The GPU exchange is unavailable; the wait in
							// map_synchronized makes the bytes valid, and the CPU
							// restores the guest order there.
							m_deferred_swap_offset = dst_offset;
							m_deferred_swap_length = length;
							m_deferred_swap_element = element_size;
						}
					}
				}
			}
		}

		// TODO(excise): level 1; running total.
		MTL_PERF_COUNT(1, "texture/readback bytes", static_cast<u64>(rsx_pitch) * transfer_height);

		publish_readback(cmd);

		synchronized = true;
		sync_timestamp = rsx::get_shared_tag();
	}

	buffer* cached_texture_section::readback_plane(command_recorder& cmd, u64 bytes)
	{
		// A second read-back can arrive before the first is mapped.  Apply the
		// first one now, so neither reusing nor replacing the plane can free a
		// buffer its copy is still reading.
		bool completed = true;

		if (m_readback_encode != readback_encode::none)
		{
			completed = flush_deferred_readback();
		}

		if (m_readback_plane && m_readback_plane_capacity >= bytes)
		{
			return m_readback_plane.get();
		}

		// Borrow the replacement from the pool (the freed plane itself is a
		// candidate when it fits under a later request).  A plane whose copy
		// timed out can still be written, so it takes the timeline release.
		if (m_readback_plane)
		{
			if (completed && m_tex_cache)
			{
				static_cast<mtl::texture_cache*>(m_tex_cache)->release_readback_buffer(std::move(m_readback_plane));
			}
			else
			{
				m_readback_plane.reset();
			}

			m_readback_plane_capacity = 0;
		}

		m_readback_plane = acquire_readback_staging(cmd, bytes);

		if (!m_readback_plane || !m_readback_plane->value())
		{
			m_readback_plane.reset();
			m_readback_plane_capacity = 0;
			return nullptr;
		}

		m_readback_plane_capacity = m_readback_plane->value()->length();
		return m_readback_plane.get();
	}

	void cached_texture_section::release_readback_buffers(bool completed)
	{
		mtl::texture_cache* cache = completed && m_tex_cache
			? static_cast<mtl::texture_cache*>(m_tex_cache) : nullptr;

		if (cache)
		{
			cache->release_readback_buffer(std::move(m_readback_plane));
			cache->release_readback_buffer(std::move(m_staging));
		}
		else
		{
			m_readback_plane.reset();
			m_staging.reset();
		}

		m_readback_plane_capacity = 0;
	}

	std::unique_ptr<buffer> cached_texture_section::acquire_readback_staging(command_recorder& cmd, u64 bytes)
	{
		if (m_tex_cache)
		{
			return static_cast<mtl::texture_cache*>(m_tex_cache)->acquire_readback_buffer(cmd, bytes);
		}

		auto staging = std::make_unique<buffer>(&cmd.resources());
		staging->assign(cmd.resources().new_buffer(bytes, MTL::StorageModeShared));
		return staging;
	}

	std::unique_ptr<buffer> texture_cache::acquire_readback_buffer(command_recorder& cmd, u64 bytes)
	{
		std::vector<u64> lengths;
		lengths.reserve(m_readback_buffer_pool.size());

		for (const auto& entry : m_readback_buffer_pool)
		{
			lengths.push_back(entry && entry->value() ? entry->value()->length() : 0);
		}

		const usz pick = readback_pool_pick(lengths, bytes);

		if (pick < m_readback_buffer_pool.size())
		{
			std::unique_ptr<buffer> result = std::move(m_readback_buffer_pool[pick]);
			m_readback_buffer_pool[pick] = std::move(m_readback_buffer_pool.back());
			m_readback_buffer_pool.pop_back();
			m_readback_pool_bytes -= lengths[pick];
			return result;
		}

		auto result = std::make_unique<buffer>(&cmd.resources());
		result->assign(cmd.resources().new_buffer(bytes, MTL::StorageModeShared));
		return result;
	}

	void texture_cache::release_readback_buffer(std::unique_ptr<buffer> staging)
	{
		if (!staging || !staging->value() || !m_readback_pool_alive)
		{
			return;
		}

		const u64 length = staging->value()->length();

		if (m_readback_pool_bytes + length > m_max_readback_pool_bytes)
		{
			// Past the cap the buffer is released here; its handle defers the
			// GPU-visible release to the completion timeline.
			return;
		}

		m_readback_pool_bytes += length;
		m_readback_buffer_pool.push_back(std::move(staging));
	}

	void cached_texture_section::apply_deferred_encode()
	{
		if (m_readback_encode == readback_encode::none)
		{
			return;
		}

		ensure(m_staging && m_readback_plane);

		u8* const dst = static_cast<u8*>(m_staging->value()->contents()) + m_readback_encode_dst;
		const u8* const plane = static_cast<const u8*>(m_readback_plane->value()->contents());

		switch (m_readback_encode)
		{
		case readback_encode::depth:
			encode_depth_plane(dst, plane, m_readback_encode_width, m_readback_encode_height,
				m_readback_encode_pitch, m_readback_encode_bpp,
				static_cast<rsx::surface_depth_format2>(m_readback_encode_format),
				m_readback_stencil_offset ? plane + m_readback_stencil_offset : nullptr,
				m_readback_stencil_pitch);
			break;
		case readback_encode::packed16:
			encode_packed16_plane(dst, plane, m_readback_encode_width, m_readback_encode_height,
				m_readback_encode_pitch, static_cast<rsx::surface_color_format>(m_readback_encode_format));
			break;
		case readback_encode::r6g5b5:
			encode_r6g5b5_plane(dst, plane, m_readback_encode_width, m_readback_encode_height,
				m_readback_encode_pitch);
			break;
		case readback_encode::none:
			break;
		}

		m_readback_encode = readback_encode::none;
	}

	void cached_texture_section::publish_readback(command_recorder& cmd)
	{
		// Record the value the open buffer will signal when it is committed,
		// but do not commit.  A read-back nobody maps is speculative and must not
		// split the frame; `ensure_readback_committed` commits at the map.
		m_readback_cmd = &cmd;
		m_readback_value = cmd.open_commit_value();
		m_readback_epoch = cmd.queue_epoch();
		m_readback_stale_logged = false;
		m_readback_committed = false;
	}

	void cached_texture_section::ensure_readback_committed()
	{
		if (!m_readback_cmd || m_readback_committed)
		{
			return;
		}

		// The copy is still in the open buffer when the value that buffer will
		// signal is the one recorded at publish time.  A larger value means an
		// earlier commit already carried the copy, so the recorded value is the
		// right one to wait for and no new commit is needed.
		if (m_readback_cmd->open_commit_value() == m_readback_value)
		{
			const u64 value = m_readback_cmd->commit_readback_copy();

			if (value)
			{
				m_readback_value = value;
			}
		}

		m_readback_committed = true;
	}

	bool cached_texture_section::flush_deferred_readback()
	{
		if (m_readback_cmd)
		{
			// A queue recovery since the copy was recorded discarded it, and
			// advanced the completion event past its value to release its
			// waiters: waiting would report success over a staging plane the
			// GPU never wrote.  The epoch check is what tells the two apart.
			// A dropped commit (a hang the queue survived) leaves the epoch
			// unchanged but its copy never ran, so it discards the same way.
			const auto discarded = [&]
			{
				return m_readback_cmd->queue_epoch() != m_readback_epoch ||
					m_readback_cmd->device_lost() ||
					m_readback_cmd->dropped(m_readback_value);
			};

			bool stale = discarded();

			// A speculative copy was recorded but never committed; commit it
			// now, then wait for the copy and the work before it, never the draws
			// encoded after it.  A value that a later commit already passes is a
			// read of the event and costs nothing.
			if (!stale)
			{
				ensure_readback_committed();
			}

			const bool waited = !stale && m_readback_cmd->await_readback_value(m_readback_value, "readback");

			// The event only proves the commit ran; its own feedback record
			// still has to arrive before the absence of a drop at this value is
			// known.  Reading the staging plane before that could publish bytes a
			// dropped commit never wrote.
			const bool confirmed = !waited || m_readback_cmd->await_confirmation(m_readback_value, "readback");

			// The wait drains feedback, so a hang of this very commit is known now.
			stale = stale || (waited && (m_readback_cmd->dropped(m_readback_value) || !confirmed));

			if (stale || !waited)
			{
				// A timeout or a lost/dropped device leaves the staging plane
				// undefined.  Applying the CPU transform or handing the bytes to
				// the guest would publish stale memory, so drop the transaction
				// and report the failure to the caller.
				if (m_readback_cmd->dropped(m_readback_value))
				{
					rsx_log.error("Metal 4: read-back for 0x%x was dropped by a GPU hang; guest memory left unchanged",
						get_section_base());
				}
				else if (!confirmed)
				{
					rsx_log.error("Metal 4: read-back for 0x%x never saw its commit's feedback; guest memory left unchanged",
						get_section_base());
				}
				else if (stale)
				{
					if (!m_readback_stale_logged)
					{
						m_readback_stale_logged = true;
						rsx_log.error("Metal 4: read-back for 0x%x was recorded on a replaced queue epoch %u (current %u); guest memory left unchanged",
							get_section_base(), m_readback_epoch, m_readback_cmd->queue_epoch());
					}
				}
				else
				{
					rsx_log.error("Metal 4: read-back for 0x%x timed out; guest memory left unchanged",
						get_section_base());
				}
				// The deferred CPU transform must not run against a plane the GPU
				// never filled.
				m_readback_encode = readback_encode::none;
				m_readback_cmd = nullptr;
				m_readback_value = 0;
				m_readback_epoch = 0;
				m_readback_committed = false;
				return false;
			}

			m_readback_cmd = nullptr;
			m_readback_value = 0;
			m_readback_epoch = 0;
			m_readback_committed = false;
		}

		apply_deferred_encode();
		return true;
	}

	void* cached_texture_section::map_synchronized(u32 offset, u32 size)
	{
		// TODO(excise): level 1; block timer.
		MTL_PERF_SCOPE(1, "texture/readback wait");
		ensure(m_staging);
		ensure(offset + size <= m_staging->value()->length());

		// The guest read-backs per frame.  This is the site a title's
		// exposure probe reaches, so the counter names the reader directly.
		stats::get().readbacks.fetch_add(1, std::memory_order_relaxed);

		if (m_readback_cmd || m_readback_encode != readback_encode::none)
		{
			// TODO(excise): level 1; block timer.
			MTL_PERF_SCOPE(1, "texture/readback wait/flush");

			// The copy was committed as its own unit when it was encoded, so
			// this waits for that value alone.  A copy whose commit is already in
			// flight costs a usually-already-signalled wait, not a new full-buffer
			// commit and a wait for later draws.  The deferred CPU transform then
			// runs against the plane the copy filled.
			if (!flush_deferred_readback())
			{
				// Never publish a staging plane the GPU did not fill.
				return nullptr;
			}
		}

		if (m_deferred_swap_element)
		{
			// Fallback: the GPU could not exchange the words, and the wait
			// above makes the bytes valid, so the CPU restores guest order now.
			swap_guest_words(static_cast<u8*>(m_staging->value()->contents()) + m_deferred_swap_offset,
				m_deferred_swap_length, m_deferred_swap_element);
			m_deferred_swap_element = 0;
		}

		return static_cast<u8*>(m_staging->value()->contents()) + offset;
	}

	texture* texture_cache::acquire_readback_helper(command_recorder& cmd, MTL::PixelFormat format, u32 width, u32 height)
	{
		for (readback_helper& helper : m_readback_helpers)
		{
			if (helper.format == format && helper.width == width && helper.height == height)
			{
				return helper.image.get();
			}
		}

		// A render target is laid out in 8-pixel tiles, so an extent that
		// is not a multiple of 8 wastes a partial tile per row.  The helper is
		// only ever a copy source, addressed by explicit rectangles of the guest
		// size, so the allocation can be padded; the logical extent stays in the
		// pool entry and the copy rectangles.
		const u32 alloc_width = utils::align<u32>(width, 8);
		const u32 alloc_height = utils::align<u32>(height, 8);

		MTL::TextureDescriptor* descriptor = MTL::TextureDescriptor::texture2DDescriptor(format, alloc_width, alloc_height, false);
		descriptor->setUsage(MTL::TextureUsageShaderRead | MTL::TextureUsageRenderTarget);
		MTL::Texture* image = cmd.resources().new_texture(descriptor, MTL::StorageModePrivate);
		descriptor->release();

		if (!image)
		{
			return nullptr;
		}

		// The pool only exists to stop a per-read-back allocation.  Four shapes
		// cover the guest grid at the common scale factors; anything older is
		// released through the resource timeline, which is safe even if a command
		// buffer still names it.
		if (m_readback_helpers.size() >= 4)
		{
			m_readback_helpers.erase(m_readback_helpers.begin());
		}

		auto helper = std::make_unique<texture>(&cmd.resources());
		helper->assign(image);
		texture* result = helper.get();
		m_readback_helpers.push_back({ std::move(helper), format, width, height });
		return result;
	}

	texture* texture_cache::create_temporary_subresource_impl(command_recorder& cmd, texture* src, MTL::PixelFormat format, MTL::TextureType dst_type,
		u32 gcm_format, u16 width, u16 height, u16 depth, u8 mipmaps, const rsx::texture_channel_remap_t& remap, const copy_region_descriptor* copy)
	{
		// TODO(excise): level 1; block timer.
		MTL_PERF_SCOPE(1, "texture/temp subresource");
		if (format == MTL::PixelFormat::PixelFormatInvalid)
		{
			format = get_texture_format(gcm_format, cmd.resources().supports_bc_texture_compression());
		}

		temporary_texture* dst = nullptr;
		const u64 match_key = encode_properties(format, dst_type, width, height, depth, mipmaps);

		// The shapes of a frame are few, so the index bucket is short; the
		// point is that a lookup no longer walks the whole pool.
		const auto candidates = m_temporary_index.equal_range(match_key);

		for (auto it = candidates.first; it != candidates.second; ++it)
		{
			if (!it->second->has_refs())
			{
				dst = it->second;
				break;
			}
		}

		if (!dst)
		{
			auto data = std::make_unique<temporary_texture>(&cmd.resources());

			MTL::TextureDescriptor* descriptor = make_descriptor(format, dst_type, width, height, depth, mipmaps);
			data->bytes = cmd.resources().texture_bytes(descriptor);
			data->assign(cmd.resources().new_texture(descriptor, MTL::StorageModePrivate));
			descriptor->release();

			if (!data->value())
			{
				data->bytes = 0;
			}

			data->set_format_class(rsx::classify_format(gcm_format));
			data->set_guest_format(gcm_format);
			dst = data.get();
			dst->properties_encoding = match_key;
			m_temporary_surfaces.emplace_back(std::move(data));
			m_temporary_index.emplace(match_key, dst);
		}

		dst->add_ref();

		if (copy)
		{
			rsx::simple_array<copy_region_descriptor> region = { *copy };
			copy_transfer_regions_impl(cmd, dst, region);
		}

		if (!src || src->pixel_format() != format)
		{
			// A data cast was done, so apply the base component map.
			dst->set_native_component_layout(get_component_mapping(gcm_format, rsx::component_order::default_));
		}
		else
		{
			dst->set_native_component_layout(src->get_native_component_layout());
		}

		return dst->get_view(remap);
	}

	void texture_cache::copy_transfer_regions_impl(command_recorder& cmd, texture* dst_image, const rsx::simple_array<copy_region_descriptor>& sources) const
	{
		// TODO(excise): level 1; block timer.
		MTL_PERF_SCOPE(1, "texture/transfer");

		// A scaled region runs as a render pass, and a pass ends the
		// compute encoder this function copies through, so the encoder is taken per
		// region rather than held across the loop (open_compute reuses it until
		// something closes it).
		MTL4::ComputeCommandEncoder* encoder = cmd.open_compute();
		if (!encoder)
		{
			return;
		}

		// The destination is a pooled temporary, so an earlier draw of this frame may
		// still be sampling the image this copy overwrites.  The heaps are untracked,
		// so nothing orders that pair on its own, and both halves cross an encoder:
		// the edge is queue-scope, the same form every other copy in this backend
		// takes.
		emit_queue_barrier(encoder, barrier_spec{ all_write_stages, MTL::StageBlit, MTL4::VisibilityOptionDevice, true });

		const bool dst_3d = dst_image->value()->textureType() == MTL::TextureType3D;

		// The destination format and texel width are the same for every region.
		const MTL::PixelFormat dst_format = dst_image->pixel_format();
		const u32 dst_texel = get_texel_size(dst_format);

		for (const auto& slice : sources)
		{
			if (!slice.src)
			{
				continue;
			}

			const MTL::PixelFormat src_format = slice.src->pixel_format();
			const u32 src_texel = get_texel_size(src_format);

			auto src_x = slice.src_x;
			auto src_y = slice.src_y;
			auto src_w = slice.src_w;
			auto src_h = slice.src_h;

			// Some regions are described in the destination's texel grid, because the
			// code that generated them worked off the destination (the shared
			// cache's coordinate transform).  Convert to the source's own grid,
			// exactly as VK does.
			rsx::flags32_t transform = slice.xform;
			if (transform == rsx::surface_transform::coordinate_transform && src_texel && dst_texel)
			{
				src_x = static_cast<u16>((src_x * dst_texel) / src_texel);
				src_w = utils::aligned_div<u16>(static_cast<u16>(src_w * dst_texel), static_cast<u16>(src_texel));
				transform &= ~(rsx::surface_transform::coordinate_transform);
			}

			if (transform != rsx::surface_transform::identity)
			{
				// A swizzled or sign-flipped region is not laid out the way a copy
				// reads it; the caller has to materialize it first (as in VK).
				rsx_log.error("Metal 4: texture copy with an unsupported surface transform");
				continue;
			}

			const NS::UInteger dst_slice = dst_3d ? 0 : slice.dst_z;
			const NS::UInteger dst_z = dst_3d ? slice.dst_z : 0;

			if (src_format != dst_format)
			{
				// Metal's texture copy needs one pixel format on both sides.  A
				// typeless copy is a bit copy (or a depth conversion), so the
				// recorder picks the route: buffer round trip for two colour
				// formats, a compute conversion for depth ↔ colour.  A
				// block-compressed format has no per-texel width, so it cannot
				// take either route.
				const auto depth_format_of = [](texture* image, MTL::PixelFormat format)
				{
					if (is_depth_format(format))
					{
						if (auto* surf = dynamic_cast<surface*>(image))
						{
							return surf->get_surface_depth_format();
						}

						// A non-surface depth texture carries its guest format
						// from the section that created it.  The pixel format alone
						// cannot tell z24s8_uint from z24s8_float.
						if (rsx::surface_depth_format2 decoded{};
							image && get_depth_texture_decode_format(image->get_guest_format(), decoded))
						{
							return decoded;
						}

						switch (format)
						{
						case MTL::PixelFormat::PixelFormatDepth16Unorm:
							return rsx::surface_depth_format2::z16_uint;
						case MTL::PixelFormat::PixelFormatDepth32Float:
							return rsx::surface_depth_format2::z16_float;
						default:
							return rsx::surface_depth_format2::z24s8_uint;
						}
					}

					return rsx::surface_depth_format2::z24s8_uint;
				};

				command_recorder::typeless_region src_region{};
				src_region.image = slice.src->value();
				src_region.rect = areai{static_cast<s32>(src_x), static_cast<s32>(src_y),
					static_cast<s32>(src_x + src_w), static_cast<s32>(src_y + src_h)};
				src_region.depth = is_depth_format(src_format);
				src_region.depth_format = depth_format_of(slice.src, src_format);

				command_recorder::typeless_region dst_region{};
				dst_region.image = dst_image->value();
				dst_region.rect = areai{static_cast<s32>(slice.dst_x), static_cast<s32>(slice.dst_y),
					static_cast<s32>(slice.dst_x + slice.dst_w), static_cast<s32>(slice.dst_y + slice.dst_h)};
				dst_region.level = slice.level;
				dst_region.slice = static_cast<u32>(dst_slice);
				dst_region.z = static_cast<u32>(dst_z);
				dst_region.depth = is_depth_format(dst_format);
				dst_region.depth_format = depth_format_of(dst_image, dst_format);

				// The call site checks the result.  A refusal is recovered
				// only when both sides are plain colour images, where the scaler can
				// resample instead.  Any other refusal leaves the pooled temporary
				// holding whatever an earlier user left there, so it is logged and the
				// region is skipped rather than used as if it were converted.
				if (!cmd.copy_typeless(cmd, src_region, dst_region))
				{
					// A resample preserves neither the format nor the bit
					// pattern, so it is only a recovery for two images of the same
					// format class.  A cross-class replacement changes the data.
					if (src_texel && dst_texel && !is_depth_format(src_format) && !is_depth_format(dst_format) &&
						slice.src->format_class() == dst_image->format_class())
					{
						m_blitter.scale_image(cmd, slice.src->value(), dst_image->value(),
							areai{ static_cast<s32>(src_x), static_cast<s32>(src_y),
								static_cast<s32>(src_x + src_w), static_cast<s32>(src_y + src_h) },
							areai{ static_cast<s32>(slice.dst_x), static_cast<s32>(slice.dst_y),
								static_cast<s32>(slice.dst_x + slice.dst_w), static_cast<s32>(slice.dst_y + slice.dst_h) },
							false, slice.level, static_cast<u32>(dst_slice), static_cast<u32>(dst_z));
						encoder = nullptr;
					}
					else
					{
						// The pooled temporary still holds its previous user's
						// pixels.  Clearing the destination is defined and keeps the
						// stale image from being sampled as if it were the conversion.
						clear_texture(cmd, dst_image, dst_image->get_guest_format(),
							static_cast<u8>(slice.level), 1);

						const u64 refusal_key = (static_cast<u64>(src_format) << 32) | static_cast<u32>(dst_format);

						if (m_scale_refusals.insert(refusal_key).second)
						{
							rsx_log.error("Metal 4: a texture typeless copy between formats %u and %u was refused",
								static_cast<u32>(src_format), static_cast<u32>(dst_format));
						}
					}
				}
				continue;
			}

			if (src_w == slice.dst_w && src_h == slice.dst_h) [[likely]]
			{
				if (!encoder && !(encoder = cmd.open_compute()))
				{
					// Earlier regions may already have written the destination.
					if (surface* dst_surface = dynamic_cast<surface*>(dst_image); dst_surface)
					{
						cmd.note_surface_write(dst_surface->memory_range);
						if (dst_surface->is_depth_surface())
						{
							dst_surface->note_depth_write();
						}
					}

					return;
				}

				encoder->copyFromTexture(slice.src->value(), 0, 0,
					MTL::Origin::Make(src_x, src_y, 0),
					MTL::Size::Make(src_w, src_h, 1),
					dst_image->value(), dst_slice, slice.level,
					MTL::Origin::Make(slice.dst_x, slice.dst_y, dst_z));
				continue;
			}

			// A resample of the same format: the region is larger or smaller than
			// its destination (resolution scaling upscales into the temporary).  VK
			// runs vkCmdBlitImage with a nearest filter here,
			// and the built-in blitter is its Metal form.  The pass closes the
			// compute encoder, so the pointer is dropped and taken again above.
			if (!src_texel || !dst_texel)
			{
				// A block-compressed format is neither sampled as float nor a colour
				// attachment, so a resample of it has no route here.
				rsx_log.error("Metal 4: scaled texture copy of format %u is not supported",
					static_cast<u32>(src_format));
				continue;
			}

			if (is_depth_format(src_format))
			{
				// A depth image cannot be a colour attachment, so the
				// resample runs as the depth pass.  That pass scales two whole
				// images, so only a region that covers both is exact.
				MTL::Texture* source_image = slice.src->value();
				MTL::Texture* target_image = dst_image->value();
				const bool covers =
					src_x == 0 && src_y == 0 &&
					slice.dst_x == 0 && slice.dst_y == 0 &&
					static_cast<u32>(src_x + src_w) == source_image->width() &&
					static_cast<u32>(src_y + src_h) == source_image->height() &&
					static_cast<u32>(slice.dst_x + slice.dst_w) == target_image->width() &&
					static_cast<u32>(slice.dst_y + slice.dst_h) == target_image->height();

				MTL::Texture* stencil = nullptr;

				if (auto* source_surface = dynamic_cast<surface*>(slice.src))
				{
					if (texture* view = source_surface->stencil_view())
					{
						stencil = view->value();
					}
				}

				const bool combined = target_image->pixelFormat() == MTL::PixelFormat::PixelFormatDepth32Float_Stencil8;

				if (!covers || combined != (stencil != nullptr) ||
					!m_blitter.scale_depth_image(cmd, source_image, target_image, stencil))
				{
					rsx_log.error("Metal 4: scaled texture copy of depth format %u was declined",
						static_cast<u32>(src_format));
				}

				encoder = nullptr;
				continue;
			}

			m_blitter.scale_image(cmd, slice.src->value(), dst_image->value(),
				areai{ static_cast<s32>(src_x), static_cast<s32>(src_y),
					static_cast<s32>(src_x + src_w), static_cast<s32>(src_y + src_h) },
				areai{ static_cast<s32>(slice.dst_x), static_cast<s32>(slice.dst_y),
					static_cast<s32>(slice.dst_x + slice.dst_w), static_cast<s32>(slice.dst_y + slice.dst_h) },
				false, slice.level, static_cast<u32>(dst_slice), static_cast<u32>(dst_z));

			encoder = nullptr;
		}

		// A destination that is a depth surface changed under its mirror.
		if (surface* dst_surface = dynamic_cast<surface*>(dst_image); dst_surface)
		{
			cmd.note_surface_write(dst_surface->memory_range);
			if (dst_surface->is_depth_surface())
			{
				dst_surface->note_depth_write();
			}
		}
	}

	texture_bind texture_cache::make_texture_bind(const texture* image, MTL::SamplerState* sampler)
	{
		if (!image || !sampler)
		{
			return {};
		}

		return { image->resource_id(), sampler->gpuResourceID() };
	}

	texture* texture_cache::resolve_texture_image(command_recorder& cmd, rsx::sampled_image_descriptor_base* descriptor,
		bool& deferred)
	{
		// TODO(excise): level 1; block timer.
		MTL_PERF_SCOPE(1, "texture/bind");
		deferred = false;

		if (!descriptor)
		{
			return nullptr;
		}

		auto* desc = static_cast<sampled_image_descriptor*>(descriptor);

		// TODO(excise): level 2; how each unit's image was classified.  The
		// texture that renders as a lit surface and the one that renders as an
		// emissive decal differ here, so this is the family that separates them.
		MTL_PROBE_HISTOGRAM(2, "texture bind context", static_cast<u32>(desc->upload_context), "upload context");
		MTL_PROBE_HISTOGRAM(2, "texture bind dimension", static_cast<u32>(desc->image_type), "bind dimension");
		MTL_PROBE_HISTOGRAM(2, "texture bind format class", static_cast<u32>(desc->format_class), "format class");

		// TODO(excise): level 2; the sample count of the image a unit samples.  It
		// says whether a surface read binds the multisampled image or its resolve
		// target, which is the path a resolved image takes to a shader.
		MTL_PROBE_HISTOGRAM(2, "texture bind samples", desc->samples, "sample count");

		// EXCISE-BEGIN bind-cyclic-latch
		if (desc->is_cyclic_reference)
		{
			// TODO(excise): level 2; the section is both a render target and a
			// sampled input, the case that needs an explicit pass boundary.
			MTL_PROBE_LATCH(2, "texture/bind cyclic");
		}
		// EXCISE-END bind-cyclic-latch

		texture* image = desc->image_handle;

		if (!image)
		{
			// TODO(excise): level 2; which deferred materialisation the unit took.
			MTL_PROBE_HISTOGRAM(2, "texture bind deferred op", static_cast<u32>(desc->external_subresource_desc.op), "deferred op");

			if (desc->external_subresource_desc.op == rsx::deferred_request_command::nop)
			{
				// TODO(excise): level 2; the unit is referenced but has no image.
				MTL_PROBE_LATCH(2, "texture/bind null");
				return nullptr;
			}

			// The descriptor is legal without an image when it carries a deferred
			// copy or gather.
			// Materialize it before the render pass opens; the copy encoder is a
			// queue-form producer, and the caller records its write below.
			image = create_temporary_subresource(cmd, desc->external_subresource_desc);
			if (!image)
			{
				// TODO(excise): level 2; a legal descriptor produced no image.
				MTL_PROBE_LATCH(2, "texture/bind dropped");
				return nullptr;
			}

			// TODO(excise): level 2; a deferred copy or gather ran at bind.
			MTL_PROBE_LATCH(2, "texture/bind deferred");
			deferred = true;

			// TODO(excise): level 5; the materialised image is about to be sampled,
			// so this is the last point before the pass where its content can be
			// read back.  The gather is the car's reflection unit, the one surface
			// whose image the capture window never had at bind time.
			if (probe::at_least(5) || probe::tape_depth())
			{
				probe::deferred_dump = { image->value(), desc->ref_address,
					static_cast<u32>(desc->external_subresource_desc.op) };
			}
		}

		// A gamma texture can fetch through an sRGB view, so the hardware expands
		// the value and the shader does not.
		// The decision lives in format_ex: the shader's control word is built from
		// it after this resolve, and texture_bind has no room for a flag.  The
		// caller captures its sampler from the same format afterwards.
		if (desc->upload_context == rsx::texture_upload_context::shader_read &&
			desc->format_ex.hw_SRGB_possible() && !g_cfg.video.disable_hardware_texel_remapping.get())
		{
			const MTL::PixelFormat srgb_format = to_srgb(image->pixel_format());

			if (srgb_format != MTL::PixelFormat::PixelFormatInvalid && srgb_format != image->pixel_format())
			{
				if (texture* view = image->get_format_view(srgb_format); view && view->value())
				{
					image = view;
					desc->format_ex.texel_remap_control &= ~rsx::texture_control_bits::GAMMA_CTRL_MASK;
					desc->format_ex.host_features |= rsx::RSX_HOST_FORMAT_FEATURE_SRGB;
				}
			}
		}

		return image;
	}
}

#endif // RSX_ENABLE_METAL4
