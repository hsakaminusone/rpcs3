// R8: the capture readback helpers, split out of MTLGSRender.cpp.  A dump copies
// one host image into a shared buffer, hashes the bytes and writes them to the
// dump directory, so it needs the recorder, the resource manager and the probe
// state and nothing that belongs to the renderer.
#include "MTLFrameCapture.h"

#include "MTLBarrier.h"
#include "MTLDiagnosticState.h"
#include "MTLCommandRecorder.h"
#include "MTLInstrumentation.h"
#include "MTLResourceManager.h"
#include "Emu/RSX/Utils/rsx_utils.h"
#include "util/asm.hpp"

#include <algorithm>
#include <cstdio>
#include <filesystem>

#ifdef RSX_ENABLE_METAL4

namespace mtl
{
	namespace
	{
	// TODO(excise): level 5; the bytes per pixel of one host format.
	u32 diagnostic_pixel_size(MTL::PixelFormat format)
	{
		switch (format)
		{
		case MTL::PixelFormat::PixelFormatRGBA8Unorm:
		case MTL::PixelFormat::PixelFormatRGBA8Unorm_sRGB:
		case MTL::PixelFormat::PixelFormatBGRA8Unorm:
		case MTL::PixelFormat::PixelFormatBGRA8Unorm_sRGB:
		case MTL::PixelFormat::PixelFormatRGB10A2Unorm:
		case MTL::PixelFormat::PixelFormatBGR10A2Unorm:
		case MTL::PixelFormat::PixelFormatRGBA32Uint:
		case MTL::PixelFormat::PixelFormatRGBA32Float:
			return 4;
		case MTL::PixelFormat::PixelFormatB5G6R5Unorm:
		case MTL::PixelFormat::PixelFormatA1BGR5Unorm:
		case MTL::PixelFormat::PixelFormatBGR5A1Unorm:
		case MTL::PixelFormat::PixelFormatR16Unorm:
		case MTL::PixelFormat::PixelFormatR16Float:
		case MTL::PixelFormat::PixelFormatRG8Unorm:
		case MTL::PixelFormat::PixelFormatRG16Unorm:
		case MTL::PixelFormat::PixelFormatRG16Float:
			return 2;
		case MTL::PixelFormat::PixelFormatR8Unorm:
			return 1;
		default:
			return 0;
		}
	}

	// TODO(excise): level 5; the block size of one host compressed format.  A
	// compressed readback is sized in blocks, not in pixels, so it cannot use the
	// scalar path above.
	u32 diagnostic_block_size(MTL::PixelFormat format, u32& edge)
	{
		switch (format)
		{
		case MTL::PixelFormat::PixelFormatBC1_RGBA:
		case MTL::PixelFormat::PixelFormatBC1_RGBA_sRGB:
			edge = 4;
			return 8;
		case MTL::PixelFormat::PixelFormatBC2_RGBA:
		case MTL::PixelFormat::PixelFormatBC2_RGBA_sRGB:
		case MTL::PixelFormat::PixelFormatBC3_RGBA:
		case MTL::PixelFormat::PixelFormatBC3_RGBA_sRGB:
			edge = 4;
			return 16;
		default:
			edge = 0;
			return 0;
		}
	}

	}

	void dump_host_image(command_recorder& recorder, resource_manager& resources, MTL::Texture* image,
		const char* label, u32 serial, u32 address)
	{
		if (!image || !probe::at_least(5))
		{
			return;
		}

		const u32 width = static_cast<u32>(image->width());
		const u32 height = static_cast<u32>(image->height());
		const MTL::PixelFormat format = image->pixelFormat();
		const u32 pixel_size = diagnostic_pixel_size(format);
		u32 block_edge = 0;
		const u32 block_size = pixel_size ? 0u : diagnostic_block_size(format, block_edge);

		if (!width || !height || (!pixel_size && !block_size) || width > 4096 || height > 4096)
		{
			// TODO(excise): level 5; sampled byte dump.
			MTL_NOTE(5, "Metal 4: host image %s %u skipped, %ux%u format 0x%x",
				label, serial, width, height, static_cast<u32>(format));
			return;
		}

		// A blit needs an aligned row, so the rows are padded and the hash runs over
		// the row bytes only.  Padding is not initialised, and hashing it would make
		// an unchanged image look changed.  A compressed image is sized in blocks,
		// but the copy size stays in pixels because that is Metal's convention.
		const u32 row_units = pixel_size ? width : (width + block_edge - 1) / block_edge;
		const u32 row_bytes = row_units * (pixel_size ? pixel_size : block_size);
		const u32 row_count = pixel_size ? height : (height + block_edge - 1) / block_edge;
		const u32 row_pitch = utils::align(row_bytes, 0x100);
		const u64 length = static_cast<u64>(row_pitch) * row_count;

		// The user presses F12 several times in one run (menu, then two or three
		// times in the race), so the deep dumps are bounded by bytes, not only by
		// file count.  A little over a gigabyte of image files plus the tape's own
		// half-gigabyte keeps a four-window run well inside the free space on the
		// machine while still writing the frames that matter.
		constexpr u64 diagnostic_image_byte_budget = 10ull * 1024ull * 1024ull * 1024ull;
		static u64 diagnostic_image_bytes = 0;
		static bool diagnostic_image_byte_budget_reported = false;

		if (diagnostic_image_bytes + length > diagnostic_image_byte_budget)
		{
			if (!diagnostic_image_byte_budget_reported)
			{
				diagnostic_image_byte_budget_reported = true;
				MTL_NOTE(2, "Metal 4: capture image byte budget %llu exhausted; later images are counted, not dumped",
					static_cast<unsigned long long>(diagnostic_image_byte_budget));
			}

			return;
		}

		MTL::Buffer* buffer = resources.new_buffer(utils::align(length, 0x1000), MTL::StorageModeShared);

		if (!buffer)
		{
			return;
		}

		resources.make_persistent(buffer);

		MTL4::ComputeCommandEncoder* encoder = recorder.open_compute();

		if (!encoder)
		{
			resources.defer_release(buffer);
			return;
		}

		emit_queue_barrier(encoder, barrier_spec{ all_write_stages, MTL::StageBlit, MTL4::VisibilityOptionDevice, true });
		encoder->copyFromTexture(image, 0, 0, MTL::Origin::Make(0, 0, 0), MTL::Size::Make(width, height, 1),
			buffer, 0, row_pitch, row_pitch * row_count);
		recorder.close_encoder();

		// The copy must be observable, so the frame commits early and waits.
		recorder.flush_for_readback();

		const u8* bytes = static_cast<const u8*>(buffer->contents());
		u64 hash = 1469598103934665603ull;
		u32 nonzero = 0;
		u32 words = 0;
		u32 distinct = 0;
		u32 first[4] = {};

		if (bytes)
		{
			words = row_bytes / 4u;

			for (u32 y = 0; y < row_count; ++y)
			{
				const u8* row = bytes + static_cast<u64>(y) * row_pitch;
				const u32* data = reinterpret_cast<const u32*>(row);

				for (u32 i = 0; i < words; ++i)
				{
					nonzero += data[i] ? 1u : 0u;
					hash = (hash ^ data[i]) * 1099511628211ull;
				}

				if (!y)
				{
					for (u32 i = 0; i < 4 && i < words; ++i)
					{
						first[i] = data[i];
					}
				}
			}

			// The distinct byte count separates a flat image from one with content.
			// A flat image is what a stale, zeroed, or never-refreshed copy looks
			// like, and that is the question this readback exists to answer.
			u8 seen_bytes[256] = {};

			for (u32 y = 0; y < row_count; ++y)
			{
				const u8* row = bytes + static_cast<u64>(y) * row_pitch;

				for (u32 i = 0; i < row_bytes; ++i)
				{
					if (!seen_bytes[row[i]])
					{
						seen_bytes[row[i]] = 1;
						distinct++;
					}
				}
			}

			char path[512];
			std::snprintf(path, sizeof(path), "%s/host-%s-%u-addr%x-%ux%u-fmt%x.bin",
				probe::dump_directory(), label, serial, address, width, height, static_cast<u32>(format));

			std::error_code error;
			std::filesystem::create_directories(probe::dump_directory(), error);

			if (std::FILE* out = std::fopen(path, "wb"))
			{
				const usz written = std::fwrite(bytes, 1, length, out);
				std::fclose(out);
				diagnostic_image_bytes += written;

				// EXCISE-BEGIN dump-truncation-note
				// The dump is evidence; a silent truncation is worse than none.  Say
				// so per file so a corrupt capture is never mistaken for a good one.
				if (written != length)
				{
					MTL_NOTE(2, "Metal 4: dump %s truncated at %llu of %u bytes (disk full?)", path,
						static_cast<unsigned long long>(written), length);
				}
				// EXCISE-END dump-truncation-note
			}
		}

		// TODO(excise): level 5; sampled byte dump.
		MTL_NOTE(5, "Metal 4: host image %s %u, address 0x%x, %ux%u format 0x%x, image %p, block %u/%u, rows %u, row bytes %u, hash 0x%llx, nonzero %u of %u words, distinct bytes %u, row 0 %08x %08x %08x %08x",
			label, serial, address, width, height, static_cast<u32>(format), static_cast<const void*>(image),
			block_edge, block_size, row_count, row_bytes,
			static_cast<unsigned long long>(hash), nonzero, words * row_count, distinct, first[0], first[1], first[2], first[3]);

		resources.defer_release(buffer);
	}
}

#endif // RSX_ENABLE_METAL4
