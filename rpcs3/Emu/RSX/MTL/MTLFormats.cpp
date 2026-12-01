#include "MTLFormats.h"
#include "MTLInstrumentation.h"

#ifdef RSX_ENABLE_METAL4

#include "Emu/RSX/Common/TextureUtils.h"
#include "Emu/RSX/Utils/color_utils.hpp"

#include "util/endian.hpp"
#include "util/logs.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
#include <mutex>

namespace mtl
{
	// The byte size of one pixel of a Metal colour format the output path carries.
	// Returns 0 for a format the display path does not present.
	u32 get_pixel_size(MTL::PixelFormat format)
	{
		switch (format)
		{
		case MTL::PixelFormat::PixelFormatBGRA8Unorm:
		case MTL::PixelFormat::PixelFormatBGRA8Unorm_sRGB:
		case MTL::PixelFormat::PixelFormatRGBA8Unorm:
		case MTL::PixelFormat::PixelFormatRGBA8Unorm_sRGB:
			return 4;
		default:
			return 0;
		}
	}

	// True when the memory order of a format is blue, green, red, alpha.  The video
	// sink and the screenshot writer take the byte order as a flag.
	bool is_bgra_format(MTL::PixelFormat format)
	{
		return format == MTL::PixelFormat::PixelFormatBGRA8Unorm || format == MTL::PixelFormat::PixelFormatBGRA8Unorm_sRGB;
	}

	namespace
	{
		// The unsupported-format report is bounded: at most one error line per
		// distinct format value in the process, and the set is capped, so a title
		// that feeds the lookup a stream of format guesses cannot flood the log.
		// The coverage latch still counts every event, which is what names the
		// format in the coverage table.  One set covers both surface namespaces
		// (colour and depth), exactly like the texture lookup arms share one.
		void report_unknown_surface_format(u32 surface_format)
		{
			// TODO(excise): level 2; an unsupported surface format reached the lookup.
			MTL_PROBE_LATCH(2, "surface/unknown format");

			static std::mutex guard;
			static std::array<u32, 32> seen{};
			static u32 seen_count = 0;
			static bool full_warned = false;

			std::lock_guard lock(guard);

			for (u32 index = 0; index < seen_count; ++index)
			{
				if (seen[index] == surface_format)
				{
					return; // already reported once for this value
				}
			}

			if (seen_count == seen.size())
			{
				if (!full_warned)
				{
					full_warned = true;
					rsx_log.warning("Metal 4: more than %u distinct unsupported surface formats; later values are counted, not logged", static_cast<u32>(seen.size()));
				}

				return; // the set is full; the coverage latch still counts the event
			}

			seen[seen_count++] = surface_format;
			rsx_log.error("Metal 4: unsupported surface format 0x%x", surface_format);
		}
	}

	MTL::PixelFormat get_surface_color_format(rsx::surface_color_format format)
	{
		switch (format)
		{
		case rsx::surface_color_format::b8:
			return MTL::PixelFormat::PixelFormatR8Unorm;
		case rsx::surface_color_format::g8b8:
			return MTL::PixelFormat::PixelFormatRG8Unorm;
		case rsx::surface_color_format::r5g6b5:
			return MTL::PixelFormat::PixelFormatB5G6R5Unorm;
		case rsx::surface_color_format::x1r5g5b5_z1r5g5b5:
		case rsx::surface_color_format::x1r5g5b5_o1r5g5b5:
			// The A1B5G5R5 border-colour hardware bug forces the RGB swap
			// (HLD-02 §2.7; 04 §2.3).
			return MTL::PixelFormat::PixelFormatBGR5A1Unorm;
		case rsx::surface_color_format::x8r8g8b8_z8r8g8b8:
		case rsx::surface_color_format::x8r8g8b8_o8r8g8b8:
		case rsx::surface_color_format::a8r8g8b8:
			return MTL::PixelFormat::PixelFormatBGRA8Unorm;
		case rsx::surface_color_format::x8b8g8r8_z8b8g8r8:
		case rsx::surface_color_format::x8b8g8r8_o8b8g8r8:
		case rsx::surface_color_format::a8b8g8r8:
			return MTL::PixelFormat::PixelFormatRGBA8Unorm;
		case rsx::surface_color_format::w16z16y16x16:
			return MTL::PixelFormat::PixelFormatRGBA16Float;
		case rsx::surface_color_format::w32z32y32x32:
			return MTL::PixelFormat::PixelFormatRGBA32Float;
		case rsx::surface_color_format::x32:
			return MTL::PixelFormat::PixelFormatR32Float;
		default:
			report_unknown_surface_format(static_cast<u32>(format));
			return MTL::PixelFormat::PixelFormatBGRA8Unorm;
		}
	}

	// The surface analogue of get_texture_component_layout.  The two agree wherever
	// the same guest format uses the same host format, because the host format
	// already carries the guest channels in the guest bit order (GLTexture.cpp
	// get_swizzle_remap).  Only the single-channel, two-channel and float-replicating
	// formats need a map, and the X-byte variants state their alpha.
	std::array<MTL::TextureSwizzle, 4> get_surface_component_layout(rsx::surface_color_format format)
	{
		constexpr std::array<MTL::TextureSwizzle, 4> identity = {
			MTL::TextureSwizzleAlpha, MTL::TextureSwizzleRed, MTL::TextureSwizzleGreen, MTL::TextureSwizzleBlue };

		switch (format)
		{
		case rsx::surface_color_format::b8:
			// R8Unorm: every guest colour reads the one stored channel, alpha is
			// opaque.
			return { MTL::TextureSwizzleOne, MTL::TextureSwizzleRed, MTL::TextureSwizzleRed, MTL::TextureSwizzleRed };
		case rsx::surface_color_format::g8b8:
			// RG8Unorm: host red holds guest blue, host green holds guest green.
			return { MTL::TextureSwizzleGreen, MTL::TextureSwizzleRed, MTL::TextureSwizzleGreen, MTL::TextureSwizzleRed };
		case rsx::surface_color_format::x32:
			// R32Float: one value, replicated into the guest colour.
			return { MTL::TextureSwizzleRed, MTL::TextureSwizzleRed, MTL::TextureSwizzleRed, MTL::TextureSwizzleRed };
		case rsx::surface_color_format::x1r5g5b5_z1r5g5b5:
		case rsx::surface_color_format::x8r8g8b8_z8r8g8b8:
		case rsx::surface_color_format::x8b8g8r8_z8b8g8r8:
			// The X byte carries no alpha, so a guest alpha read is zero.
			return { MTL::TextureSwizzleZero, MTL::TextureSwizzleRed, MTL::TextureSwizzleGreen, MTL::TextureSwizzleBlue };
		case rsx::surface_color_format::x1r5g5b5_o1r5g5b5:
		case rsx::surface_color_format::x8r8g8b8_o8r8g8b8:
		case rsx::surface_color_format::x8b8g8r8_o8b8g8r8:
			// The X byte reads as an opaque alpha.
			return { MTL::TextureSwizzleOne, MTL::TextureSwizzleRed, MTL::TextureSwizzleGreen, MTL::TextureSwizzleBlue };
		case rsx::surface_color_format::r5g6b5:
		case rsx::surface_color_format::a8r8g8b8:
		case rsx::surface_color_format::a8b8g8r8:
		case rsx::surface_color_format::w16z16y16x16:
		case rsx::surface_color_format::w32z32y32x32:
			return identity;
		default:
			report_unknown_surface_format(static_cast<u32>(format));
			return identity;
		}
	}

	MTL::ColorWriteMask to_color_write_mask(u32 clear_mask)
	{
		MTL::ColorWriteMask result = MTL::ColorWriteMaskNone;

		if (clear_mask & RSX_GCM_CLEAR_RED_BIT)
		{
			result |= MTL::ColorWriteMaskRed;
		}

		if (clear_mask & RSX_GCM_CLEAR_GREEN_BIT)
		{
			result |= MTL::ColorWriteMaskGreen;
		}

		if (clear_mask & RSX_GCM_CLEAR_BLUE_BIT)
		{
			result |= MTL::ColorWriteMaskBlue;
		}

		if (clear_mask & RSX_GCM_CLEAR_ALPHA_BIT)
		{
			result |= MTL::ColorWriteMaskAlpha;
		}

		return result;
	}

	MTL::PixelFormat get_surface_depth_format(rsx::surface_depth_format2 format)
	{
		switch (format)
		{
		case rsx::surface_depth_format2::z16_uint:
			return MTL::PixelFormat::PixelFormatDepth16Unorm;
		case rsx::surface_depth_format2::z16_float:
			// A unorm target cannot hold the float range, so the float variant uses
			// a float target (VKFormats.cpp:15-16; GLRenderTargets.cpp:78-79).
			return MTL::PixelFormat::PixelFormatDepth32Float;
		case rsx::surface_depth_format2::z24s8_uint:
		case rsx::surface_depth_format2::z24s8_float:
			return MTL::PixelFormat::PixelFormatDepth32Float_Stencil8;
		default:
			report_unknown_surface_format(static_cast<u32>(format));
			return MTL::PixelFormat::PixelFormatDepth32Float;
		}
	}

	MTL::BlitOption get_depth_plane_option(MTL::PixelFormat format, bool stencil_plane)
	{
		if (format != MTL::PixelFormat::PixelFormatDepth32Float_Stencil8)
		{
			return MTL::BlitOptionNone;
		}

		return stencil_plane ? MTL::BlitOptionStencilFromDepthStencil : MTL::BlitOptionDepthFromDepthStencil;
	}

	MTL::PixelFormat to_srgb(MTL::PixelFormat format)
	{
		switch (format)
		{
		case MTL::PixelFormat::PixelFormatR8Unorm:
			return MTL::PixelFormat::PixelFormatR8Unorm_sRGB;
		case MTL::PixelFormat::PixelFormatRG8Unorm:
			return MTL::PixelFormat::PixelFormatRG8Unorm_sRGB;
		case MTL::PixelFormat::PixelFormatRGBA8Unorm:
			return MTL::PixelFormat::PixelFormatRGBA8Unorm_sRGB;
		case MTL::PixelFormat::PixelFormatBGRA8Unorm:
			return MTL::PixelFormat::PixelFormatBGRA8Unorm_sRGB;
		case MTL::PixelFormat::PixelFormatBC1_RGBA:
			return MTL::PixelFormat::PixelFormatBC1_RGBA_sRGB;
		case MTL::PixelFormat::PixelFormatBC2_RGBA:
			return MTL::PixelFormat::PixelFormatBC2_RGBA_sRGB;
		case MTL::PixelFormat::PixelFormatBC3_RGBA:
			return MTL::PixelFormat::PixelFormatBC3_RGBA_sRGB;
		default:
			return MTL::PixelFormat::PixelFormatInvalid;
		}
	}

	bool guest_format_has_srgb_host(u32 gcm_format)
	{
		return to_srgb(get_texture_format(gcm_format)) != MTL::PixelFormat::PixelFormatInvalid;
	}

	u32 get_texel_size(MTL::PixelFormat format)
	{
		// Only the formats this backend creates are listed.  A compressed block is
		// not a texel, so it stays zero and the caller keeps the current copy path.
		switch (format)
		{
		case MTL::PixelFormat::PixelFormatR8Unorm:
			return 1;
		case MTL::PixelFormat::PixelFormatR16Unorm:
		case MTL::PixelFormat::PixelFormatDepth16Unorm:
		case MTL::PixelFormat::PixelFormatB5G6R5Unorm:
		case MTL::PixelFormat::PixelFormatBGR5A1Unorm:
		case MTL::PixelFormat::PixelFormatA1BGR5Unorm:
		case MTL::PixelFormat::PixelFormatABGR4Unorm:
		case MTL::PixelFormat::PixelFormatRG8Unorm:
		case MTL::PixelFormat::PixelFormatRG8Snorm:
		case MTL::PixelFormat::PixelFormatDepth32Float:
			// The backend uses Depth32Float only for the guest z16_float pack, whose
			// guest texel is two bytes (N9).
			return 2;
		case MTL::PixelFormat::PixelFormatRGBA8Unorm:
		case MTL::PixelFormat::PixelFormatBGRA8Unorm:
		case MTL::PixelFormat::PixelFormatRGBA8Unorm_sRGB:
		case MTL::PixelFormat::PixelFormatBGRA8Unorm_sRGB:
		case MTL::PixelFormat::PixelFormatR32Float:
		case MTL::PixelFormat::PixelFormatRG16Float:
		case MTL::PixelFormat::PixelFormatRG16Unorm:
			return 4;
		case MTL::PixelFormat::PixelFormatRGBA16Float:
			return 8;
		case MTL::PixelFormat::PixelFormatDepth32Float_Stencil8:
			// A guest z24s8 is four bytes; the stencil is a separate plane (T6).
			return 4;
		case MTL::PixelFormat::PixelFormatRGBA32Float:
			return 16;
		default:
			return 0;
		}
	}

	u32 host_texel_size(MTL::PixelFormat format)
	{
		if (format == MTL::PixelFormat::PixelFormatDepth32Float_Stencil8)
		{
			return 8;
		}

		// `get_texel_size` reports the guest texel for Depth32Float, which is two
		// bytes because the backend only uses the format for the z16_float pack
		// (N9).  This helper is about real host bytes, so the depth image is four
		// (R3-23).
		if (format == MTL::PixelFormat::PixelFormatDepth32Float)
		{
			return 4;
		}

		return get_texel_size(format);
	}

	u32 depth_plane_texel_size(MTL::PixelFormat format)
	{
		switch (format)
		{
		case MTL::PixelFormat::PixelFormatDepth16Unorm:
			return 2;
		case MTL::PixelFormat::PixelFormatDepth32Float:
		case MTL::PixelFormat::PixelFormatDepth32Float_Stencil8:
			return 4;
		default:
			return 0;
		}
	}

	u32 guest_endian_element_size(u32 bpp)
	{
		// The guest is big-endian.  A 2-byte surface is one 16-bit word, an
		// 8-byte surface is four 16-bit channels and a 16-byte surface is four
		// 32-bit channels, so the word that must be exchanged follows the
		// channel width rather than the texel width (T2).
		switch (bpp)
		{
		case 1:
			return 0; // one byte: the byte order is the byte itself
		case 2:
		case 8:
			return 2;
		case 4:
		case 16:
			return 4;
		default:
			return 0;
		}
	}

	bool is_depth_format(MTL::PixelFormat format)
	{
		return format == MTL::PixelFormat::PixelFormatDepth16Unorm ||
			format == MTL::PixelFormat::PixelFormatDepth32Float ||
			format == MTL::PixelFormat::PixelFormatDepth32Float_Stencil8;
	}

	bool depth_format_needs_decode(rsx::surface_depth_format2 format)
	{
		switch (format)
		{
		case rsx::surface_depth_format2::z16_uint:
			return false;
		case rsx::surface_depth_format2::z16_float:
		case rsx::surface_depth_format2::z24s8_uint:
		case rsx::surface_depth_format2::z24s8_float:
			return true;
		default:
			return false;
		}
	}

	bool get_depth_texture_decode_format(u32 gcm_format, rsx::surface_depth_format2& format)
	{
		switch (gcm_format)
		{
		case CELL_GCM_TEXTURE_DEPTH16:
		case CELL_GCM_TEXTURE_DEPTH16_FLOAT:
		case CELL_GCM_TEXTURE_DEPTH24_D8:
		case CELL_GCM_TEXTURE_DEPTH24_D8_FLOAT:
			format = rsx::get_compatible_surface_depth_format(rsx::classify_format(gcm_format));
			return true;
		default:
			return false;
		}
	}

	void decode_depth_plane(void* dst, const void* src, u32 width, u32 height, u32 src_pitch, u32 src_bpp, rsx::surface_depth_format2 format, source_order order)
	{
		ensure(depth_format_needs_decode(format) || format == rsx::surface_depth_format2::z16_uint);

		// TODO(excise): level 2; a host depth plane decoded to guest memory, with
		// the guest depth format.  This is the depth readback path.
		MTL_PROBE_LATCH(2, "surface/depth plane decode");
		MTL_PROBE_HISTOGRAM(2, "surface depth plane format", static_cast<u32>(format), "gcm depth format");

		const u8* src_row = static_cast<const u8*>(src);
		u8* dst_row = static_cast<u8*>(dst);

		for (u32 y = 0; y < height; ++y)
		{
			for (u32 x = 0; x < width; ++x)
			{
				// The word is read in the order the caller's source holds it: the
				// guest window is big-endian, an uploader staging buffer is native
				// (N1).
				const u32 word = src_bpp == 4
					? (order == source_order::guest_big_endian
						? static_cast<u32>(read_from_ptr_unsafe<be_t<u32>>(src_row, x * 4))
						: read_from_ptr_unsafe<u32>(src_row, x * 4))
					: (order == source_order::guest_big_endian
						? static_cast<u32>(read_from_ptr_unsafe<be_t<u16>>(src_row, x * 2))
						: static_cast<u32>(read_from_ptr_unsafe<u16>(src_row, x * 2)));
				const f32 value = rsx::get_depth_clear_value(format, src_bpp == 4 ? (word >> 8) : (word & 0xFFFF));
				std::memcpy(dst_row + x * 4, &value, sizeof(value));
			}

			src_row += src_pitch;
			dst_row += width * 4;
		}
	}

	void decode_stencil_plane(void* dst, const void* src, u32 width, u32 height, u32 src_pitch, u32 src_bpp, u32 dst_pitch, source_order order)
	{
		const u8* src_row = static_cast<const u8*>(src);
		u8* dst_row = static_cast<u8*>(dst);

		for (u32 y = 0; y < height; ++y)
		{
			for (u32 x = 0; x < width; ++x)
			{
				// Only the z24s8 packs carry a stencil byte, and both store it in the
				// low byte of the 32-bit word (the float form keeps it in the low
				// mantissa bits, which is the same byte).  The word order follows the
				// caller's source (N1).
				const u32 word = src_bpp != 4 ? 0u
					: (order == source_order::guest_big_endian
						? static_cast<u32>(read_from_ptr_unsafe<be_t<u32>>(src_row, x * 4))
						: read_from_ptr_unsafe<u32>(src_row, x * 4));
				dst_row[x] = static_cast<u8>(word);
			}

			src_row += src_pitch;
			dst_row += dst_pitch;
		}
	}

	namespace
	{
		// The scalar form of pack_e4m12_pack16
		// (Program/GLSLSnippets/E4M12Conversion.glsl:5-12): clamp to the format's
		// maximum, rebias by 2^-111 so a plain float add is not needed, then round the
		// 11 dropped mantissa bits.  The inverse of decode_e4m12.
		u32 encode_e4m12(f32 value)
		{
			constexpr f32 e4m12_max = std::bit_cast<f32>(0x3F7FF800u); // decode_e4m12(0xFFFF)
			constexpr f32 e4m12_rebias = std::bit_cast<f32>(0x08000000u); // 2^-111
			const f32 scaled = std::clamp(value, 0.0f, e4m12_max) * e4m12_rebias;
			return (std::bit_cast<u32>(scaled) + 0x400u) >> 11;
		}

		// The RSX depth pack holds an unsigned depth.  The upload's decode divides by
		// the full range, so the encode rounds to nearest.  The arithmetic is in f64,
		// because a full-range value overflows f32: 0xFFFF + 0.5 rounds to 2^16 and
		// 0xFFFFFF + 0.5 rounds to 2^24, each one over the range, and the z24s8 pack
		// shifts that bit away entirely.  The clamp holds the rounded maximum.
		u32 encode_unorm(f32 value, u32 range)
		{
			const f64 scaled = std::clamp(static_cast<f64>(value), 0.0, 1.0) * static_cast<f64>(range) + 0.5;
			return std::min(static_cast<u32>(scaled), range);
		}
	}

	void encode_depth_plane(void* dst, const void* src, u32 width, u32 height, u32 dst_pitch, u32 dst_bpp,
		rsx::surface_depth_format2 format, const void* stencil_src, u32 stencil_pitch)
	{
		ensure(depth_format_needs_decode(format) || format == rsx::surface_depth_format2::z16_uint);

		// TODO(excise): level 2; a guest depth plane encoded back into a host image,
		// with the guest depth format.  This is the depth write-back path.
		MTL_PROBE_LATCH(2, "surface/depth plane encode");
		MTL_PROBE_HISTOGRAM(2, "surface depth plane format", static_cast<u32>(format), "gcm depth format");

		// The pack's own word size: a z16 pack is one 16-bit word per texel and a z24s8
		// pack is one 32-bit word.  It must match the caller's stride, or the encode
		// would write past every texel.
		const u32 format_bpp = (format == rsx::surface_depth_format2::z16_uint || format == rsx::surface_depth_format2::z16_float) ? 2u : 4u;
		ensure(dst_bpp == format_bpp);

		const u8* src_row = static_cast<const u8*>(src);
		u8* dst_row = static_cast<u8*>(dst);
		const u8* stencil_row = static_cast<const u8*>(stencil_src);

		for (u32 y = 0; y < height; ++y)
		{
			for (u32 x = 0; x < width; ++x)
			{
				f32 value = 0.0f;
				std::memcpy(&value, src_row + x * 4, sizeof(value));

				u32 depth = 0;

				switch (format)
				{
				case rsx::surface_depth_format2::z16_uint:
					depth = encode_unorm(value, 0xFFFF);
					break;
				case rsx::surface_depth_format2::z24s8_uint:
					depth = encode_unorm(value, 0xFFFFFF);
					break;
				case rsx::surface_depth_format2::z16_float:
					depth = encode_e4m12(value);
					break;
				case rsx::surface_depth_format2::z24s8_float:
					// The guest value is a float whose low eight mantissa bits are the
					// stencil byte.
					depth = (std::bit_cast<u32>(value) >> 7) & 0xFFFFFF;
					break;
				default:
					fmt::throw_exception("Unreachable");
				}

				if (dst_bpp == 4)
				{
					const u32 stencil = stencil_row ? stencil_row[x] : 0;
					write_to_ptr_unsafe<be_t<u32>>(dst_row, x * 4, (depth << 8) | stencil);
				}
				else
				{
					write_to_ptr_unsafe<be_t<u16>>(dst_row, x * 2, static_cast<u16>(depth));
				}
			}

			src_row += width * 4;
			dst_row += dst_pitch;
			stencil_row = stencil_row ? stencil_row + stencil_pitch : nullptr;
		}
	}

	packed_word_layout get_packed_word_layout(MTL::PixelFormat format)
	{
		switch (format)
		{
		case MTL::PixelFormat::PixelFormatB5G6R5Unorm:
			return packed_word_layout::r5g6b5;
		case MTL::PixelFormat::PixelFormatBGR5A1Unorm:
			return packed_word_layout::x1r5g5b5;
		case MTL::PixelFormat::PixelFormatA1BGR5Unorm:
			return packed_word_layout::a1bgr5;
		case MTL::PixelFormat::PixelFormatABGR4Unorm:
			return packed_word_layout::abgr4;
		default:
			return packed_word_layout::none;
		}
	}

	u16 packed_word_to_host(u16 value, packed_word_layout layout)
	{
		switch (layout)
		{
		case packed_word_layout::r5g6b5:
			// The guest pack is R[15:11] G[10:5] B[4:0]; B5G6R5Unorm stores
			// B[15:11] G[10:5] R[4:0].  The six green bits keep their place, so the
			// permutation is its own inverse.
			return static_cast<u16>(((value & 0x001Fu) << 11) | (value & 0x07E0u) | ((value >> 11) & 0x001Fu));
		case packed_word_layout::x1r5g5b5:
			// The guest pack is x[15] R[14:10] G[9:5] B[4:0]; BGR5A1Unorm is
			// B[15:11] G[10:6] R[5:1] A[0].  The x1/o1 bit keeps its stored value:
			// the guest alpha read is governed by the surface's component layout.
			return static_cast<u16>(((value >> 15) & 0x0001u) |
				(((value >> 10) & 0x001Fu) << 1) |
				(((value >> 5) & 0x001Fu) << 6) |
				((value & 0x001Fu) << 11));
		case packed_word_layout::a1bgr5:
			// A1R5G5B5 (A[15] R[14:10] G[9:5] B[4:0]) against A1BGR5Unorm
			// (A[15] B[14:10] G[9:5] R[4:0]): only the five-bit red and blue fields
			// trade places.
			return static_cast<u16>((value & 0x8000u) | ((value & 0x001Fu) << 10) |
				(value & 0x03E0u) | ((value >> 10) & 0x001Fu));
		case packed_word_layout::abgr4:
			// A4R4G4B4 (A[15:12] R[11:8] G[7:4] B[3:0]) against ABGR4Unorm
			// (A[15:12] B[11:8] G[7:4] R[3:0]): the red and blue nibbles trade.
			return static_cast<u16>((value & 0xF0F0u) | ((value & 0x000Fu) << 8) | ((value >> 8) & 0x000Fu));
		case packed_word_layout::none:
		default:
			return value;
		}
	}

	u16 packed_word_to_guest(u16 value, packed_word_layout layout)
	{
		switch (layout)
		{
		case packed_word_layout::r5g6b5:
		case packed_word_layout::a1bgr5:
		case packed_word_layout::abgr4:
			// These three permutations are self-inverse.
			return packed_word_to_host(value, layout);
		case packed_word_layout::x1r5g5b5:
			// The inverse of the x1r5g5b5 mapping above: host BGR5A1 fields back to
			// the guest x1R5G5B5 fields.
			return static_cast<u16>(((value & 0x0001u) << 15) |
				(((value >> 1) & 0x001Fu) << 10) |
				(((value >> 6) & 0x001Fu) << 5) |
				((value >> 11) & 0x001Fu));
		case packed_word_layout::none:
		default:
			return value;
		}
	}

	u32 get_colour_byte_reversal_group(MTL::PixelFormat format)
	{
		switch (format)
		{
		case MTL::PixelFormat::PixelFormatR8Unorm:
			return 1;
		case MTL::PixelFormat::PixelFormatR16Unorm:
		case MTL::PixelFormat::PixelFormatRG8Unorm:
		case MTL::PixelFormat::PixelFormatRG8Snorm:
		case MTL::PixelFormat::PixelFormatRG16Unorm:
		case MTL::PixelFormat::PixelFormatRG16Float:
		case MTL::PixelFormat::PixelFormatRGBA16Float:
			return 2;
		case MTL::PixelFormat::PixelFormatBGRA8Unorm:
		case MTL::PixelFormat::PixelFormatBGRA8Unorm_sRGB:
		case MTL::PixelFormat::PixelFormatRGBA8Unorm:
		case MTL::PixelFormat::PixelFormatRGBA8Unorm_sRGB:
		case MTL::PixelFormat::PixelFormatR32Float:
		case MTL::PixelFormat::PixelFormatRGBA32Float:
			return 4;
		default:
			// Packed (the packed_word_layout path owns those), compressed, depth,
			// and any format with no defined reversal.
			return 0;
		}
	}

	namespace
	{
		packed_word_layout get_surface_packed_word_layout(rsx::surface_color_format format)
		{
			switch (format)
			{
			case rsx::surface_color_format::r5g6b5:
				return packed_word_layout::r5g6b5;
			case rsx::surface_color_format::x1r5g5b5_z1r5g5b5:
			case rsx::surface_color_format::x1r5g5b5_o1r5g5b5:
				return packed_word_layout::x1r5g5b5;
			default:
				return packed_word_layout::none;
			}
		}
	}

	bool packed_format_needs_convert(rsx::surface_color_format format)
	{
		return get_surface_packed_word_layout(format) != packed_word_layout::none;
	}

	namespace
	{
		struct colour_layout_info
		{
			bool packed = false;
			packed_word_layout layout = packed_word_layout::none;
			u32 group = 0;
		};

		colour_layout_info classify_colour_layout(MTL::PixelFormat format)
		{
			const packed_word_layout layout = get_packed_word_layout(format);
			if (layout != packed_word_layout::none)
			{
				return { true, layout, 0 };
			}

			return { false, packed_word_layout::none, get_colour_byte_reversal_group(format) };
		}

		typeless_shuffle inverse_packed_shuffle(packed_word_layout layout)
		{
			switch (layout)
			{
			case packed_word_layout::r5g6b5:
				return typeless_shuffle::r5g6b5;
			case packed_word_layout::x1r5g5b5:
				return typeless_shuffle::x1r5g5b5_to_guest;
			case packed_word_layout::a1bgr5:
				return typeless_shuffle::a1bgr5;
			case packed_word_layout::abgr4:
				return typeless_shuffle::abgr4;
			default:
				return typeless_shuffle::none;
			}
		}

		typeless_shuffle forward_packed_shuffle(packed_word_layout layout)
		{
			switch (layout)
			{
			case packed_word_layout::r5g6b5:
				return typeless_shuffle::r5g6b5;
			case packed_word_layout::x1r5g5b5:
				return typeless_shuffle::x1r5g5b5_to_host;
			case packed_word_layout::a1bgr5:
				return typeless_shuffle::a1bgr5;
			case packed_word_layout::abgr4:
				return typeless_shuffle::abgr4;
			default:
				return typeless_shuffle::none;
			}
		}

		// Plain host bytes -> the numeric guest 16-bit words the packed
		// permutations operate on.  The inverse map is the same operation.
		typeless_shuffle plain_to_word_shuffle(u32 group)
		{
			switch (group)
			{
			case 1:
				// Host bytes are the guest bytes.  The guest numeric word is their
				// big-endian value, so reverse each pair.
				return typeless_shuffle::bswap16;
			case 2:
				// Host bytes are already the little-endian guest word.
				return typeless_shuffle::none;
			case 4:
				// Host bytes are the 32-bit guest word reversed.  Two guest 16-bit
				// words occupy one 32-bit group, so exchange its halves.
				return typeless_shuffle::swap_16;
			default:
				return typeless_shuffle::none;
			}
		}
	}

	bool plan_typeless_shuffle(MTL::PixelFormat src, MTL::PixelFormat dst,
		typeless_shuffle& first, typeless_shuffle& second)
	{
		first = typeless_shuffle::none;
		second = typeless_shuffle::none;

		if (src == dst)
		{
			return true;
		}

		const colour_layout_info source = classify_colour_layout(src);
		const colour_layout_info destination = classify_colour_layout(dst);

		if (source.packed && destination.packed)
		{
			// Undo the source's field permutation, then apply the destination's.
			// The two cancel when the layouts match.
			const typeless_shuffle undo = inverse_packed_shuffle(source.layout);
			const typeless_shuffle apply = forward_packed_shuffle(destination.layout);

			if (undo == apply)
			{
				return true;
			}

			first = undo;
			second = apply;
			return true;
		}

		if (source.packed || destination.packed)
		{
			const colour_layout_info& plain = source.packed ? destination : source;

			if (plain.group == 0)
			{
				return false;
			}

			const typeless_shuffle words = plain_to_word_shuffle(plain.group);

			if (source.packed)
			{
				first = inverse_packed_shuffle(source.layout);
				second = words;
			}
			else
			{
				first = words;
				second = forward_packed_shuffle(destination.layout);
			}

			return true;
		}

		if (source.group == 0 || destination.group == 0)
		{
			return false;
		}

		if (source.group == destination.group)
		{
			return true;
		}

		// The composition of two byte reversals.  With groups a and b, the row
		// converts by reversing the smaller unit and then arranging it into the
		// larger, which is one of the three 16/32-bit swaps.
		const u32 low = std::min(source.group, destination.group);
		const u32 high = std::max(source.group, destination.group);

		if (low == 1 && high == 2)
		{
			first = typeless_shuffle::bswap16;
		}
		else if (low == 1 && high == 4)
		{
			first = typeless_shuffle::bswap32;
		}
		else if (low == 2 && high == 4)
		{
			first = typeless_shuffle::swap_16;
		}
		else
		{
			return false;
		}

		return true;
	}

	bool plan_packed_word_shuffle(MTL::PixelFormat colour, u32 mode, bool to_host, typeless_shuffle& op)
	{
		const colour_layout_info layout = classify_colour_layout(colour);

		if (layout.packed)
		{
			op = to_host ? forward_packed_shuffle(layout.layout) : inverse_packed_shuffle(layout.layout);
			return true;
		}

		// Modes 0 and 1 pack the 24-bit depth and 8-bit stencil into one 32-bit
		// guest word, so a plain group-4 colour side (BGRA8, RGBA8, R32F) already
		// holds exactly the words the kernel writes: nothing to shuffle.  Refusing
		// it broke the classic depth-as-ARGB8 alias (R3-6).  Modes 2 and 3 pack a
		// 16-bit word, which only a plain two-byte format carries unchanged.
		op = typeless_shuffle::none;
		return layout.group == (mode <= 1 ? 4u : 2u);
	}

	bool plan_depth_word_shuffle(MTL::PixelFormat colour, u32 mode, bool to_host, typeless_shuffle& op)
	{
		const colour_layout_info layout = classify_colour_layout(colour);

		if (layout.packed)
		{
			return plan_packed_word_shuffle(colour, mode, to_host, op);
		}

		op = typeless_shuffle::none;

		if (mode <= 1)
		{
			const u32 texel = get_texel_size(colour);

			// A four-byte colour texel holds the kernel's 32-bit guest word
			// unchanged.  BGRA8, RGBA8 and R32F are byte-identical, and RG16Unorm
			// names its low 16-bit half first exactly as the guest does (M-5).
			if (texel == 4 && (layout.group == 4 || layout.group == 2))
			{
				return true;
			}

			// A two-byte colour texel splits one word into two: R16Unorm reads the
			// high half first, so the halves exchange; RG8Unorm reads the bytes in
			// guest order, so the whole word reverses.
			if (texel == 2 && layout.group == 2)
			{
				op = typeless_shuffle::swap_16;
				return true;
			}

			if (texel == 2 && layout.group == 1)
			{
				op = typeless_shuffle::bswap32;
				return true;
			}

			return false;
		}

		// Modes 2 and 3 pack a 16-bit word; only a plain two-byte format carries it
		// unchanged.
		return get_texel_size(colour) == 2 && layout.group == 2;
	}

	void decode_packed16_plane(void* dst, const void* src, u32 width, u32 height, u32 src_pitch, rsx::surface_color_format format)
	{
		ensure(packed_format_needs_convert(format));

		// TODO(excise): level 2; a guest packed colour plane decoded to host, with the
		// guest colour format.  This is the packed colour upload path.
		MTL_PROBE_LATCH(2, "surface/packed plane decode");
		MTL_PROBE_HISTOGRAM(2, "surface packed plane format", static_cast<u32>(format), "gcm colour format");

		const u8* src_row = static_cast<const u8*>(src);
		u8* dst_row = static_cast<u8*>(dst);
		const packed_word_layout layout = get_surface_packed_word_layout(format);

		for (u32 y = 0; y < height; ++y)
		{
			for (u32 x = 0; x < width; ++x)
			{
				const u16 value = static_cast<u16>(read_from_ptr_unsafe<be_t<u16>>(src_row, x * 2));
				write_to_ptr_unsafe<u16>(dst_row, x * 2, packed_word_to_host(value, layout));
			}

			src_row += src_pitch;
			dst_row += width * 2;
		}
	}

	void encode_packed16_plane(void* dst, const void* src, u32 width, u32 height, u32 dst_pitch, rsx::surface_color_format format)
	{
		ensure(packed_format_needs_convert(format));

		// TODO(excise): level 2; a host packed colour plane encoded back into the guest
		// pack, with the guest colour format.  This is the packed colour read-back path.
		MTL_PROBE_LATCH(2, "surface/packed plane encode");
		MTL_PROBE_HISTOGRAM(2, "surface packed plane format", static_cast<u32>(format), "gcm colour format");

		const u8* src_row = static_cast<const u8*>(src);
		u8* dst_row = static_cast<u8*>(dst);
		const packed_word_layout layout = get_surface_packed_word_layout(format);

		for (u32 y = 0; y < height; ++y)
		{
			for (u32 x = 0; x < width; ++x)
			{
				const u16 value = read_from_ptr_unsafe<u16>(src_row, x * 2);
				write_to_ptr_unsafe<be_t<u16>>(dst_row, x * 2, packed_word_to_guest(value, layout));
			}

			src_row += width * 2;
			dst_row += dst_pitch;
		}
	}

	void encode_r6g5b5_plane(void* dst, const void* src, u32 width, u32 height, u32 dst_pitch)
	{
		// TODO(excise): level 2; a host BGRA8 texture plane encoded back into the guest
		// r6g5b5 pack.  This is the R6G5B5 texture read-back path (TX20; the packed16
		// counterpart is encode_packed16_plane above).
		MTL_PROBE_LATCH(2, "texture/r6g5b5 plane encode");

		const u8* src_row = static_cast<const u8*>(src);
		u8* dst_row = static_cast<u8*>(dst);

		for (u32 y = 0; y < height; ++y)
		{
			for (u32 x = 0; x < width; ++x)
			{
				const u32 texel = read_from_ptr_unsafe<u32>(src_row, x * 4);
				const u32 b8 = texel & 0xff;
				const u32 g8 = (texel >> 8) & 0xff;
				const u32 r8 = (texel >> 16) & 0xff;

				// The inverse of the upload expand (TextureUtils.cpp convert_rgb655_to_bgra8,
				// which computes r8 as ((r6 * 259) + 33) >> 6 and g8/b8 as ((v * 527) + 23) >> 6):
				// the multiplies have no exact inverse, so each channel keeps only its high
				// bits, the VK-accepted lossy round trip, the same trade the raw pack hosts
				// take on the upload leg.  a8 is ignored; guest r6g5b5 carries no alpha.
				const u16 guest = static_cast<u16>((((r8 & 0xfc) >> 2) << 10) |
					(((g8 & 0xf8) >> 3) << 5) |
					((b8 & 0xf8) >> 3));

				// The staging buffer impersonates the big-endian guest memory, so the guest
				// word is stored with its bytes exchanged against the native u16 (the packed
				// plane reaches the same place through the permute involution).
				write_to_ptr_unsafe<u16>(dst_row, x * 2, static_cast<u16>((guest >> 8) | ((guest & 0xff) << 8)));
			}

			src_row += width * 4;
			dst_row += dst_pitch;
		}
	}

	namespace
	{
		// The unsupported-format report is bounded: at most one error line per
		// distinct format value in the process, and the set is capped, so a title
		// that feeds the lookup a stream of format guesses cannot flood the log.
		// The coverage latch still counts every event, which is what names the
		// format in the coverage table.
		void report_unknown_texture_format(u32 gcm_format)
		{
			// TODO(excise): level 2; an unsupported texture format reached the lookup.
			MTL_PROBE_LATCH(2, "texture/unknown format");

			static std::mutex guard;
			static std::array<u32, 32> seen{};
			static u32 seen_count = 0;
			static bool full_warned = false;

			std::lock_guard lock(guard);

			for (u32 index = 0; index < seen_count; ++index)
			{
				if (seen[index] == gcm_format)
				{
					return; // already reported once for this value
				}
			}

			if (seen_count == seen.size())
			{
				if (!full_warned)
				{
					full_warned = true;
					rsx_log.error("Metal 4: more than %u distinct unsupported texture formats; later values are counted, not logged", static_cast<u32>(seen.size()));
				}

				return; // the set is full; the coverage latch still counts the event
			}

			seen[seen_count++] = gcm_format;
			rsx_log.error("Metal 4: unsupported texture format 0x%x", gcm_format);
		}
	}

	MTL::PixelFormat get_texture_format(u32 gcm_format, bool supports_bc)
	{
		switch (gcm_format)
		{
		case CELL_GCM_TEXTURE_B8:
			return MTL::PixelFormat::PixelFormatR8Unorm;
		case CELL_GCM_TEXTURE_A8R8G8B8:
		case CELL_GCM_TEXTURE_D8R8G8B8:
			return MTL::PixelFormat::PixelFormatBGRA8Unorm;
#if !defined(__APPLE__) || !defined(ARCH_X64)
		// The uploader keeps a packed format packed (TextureUtils.cpp), so the
		// host texture holds the guest bits unchanged.  Vulkan shows the guest bit
		// order directly: it uses R5G6B5, R5G5B5A1, A1R5G5B5 and R4G4B4A4 on this
		// target (VKFormats.cpp:200-205).  Metal names a packed format from the most
		// significant field, so its B5G6R5, BGR5A1, A1BGR5 and ABGR4 carry the same
		// bits in a different channel order.  get_texture_component_layout supplies
		// the permutation that restores the guest channels.
		case CELL_GCM_TEXTURE_R5G6B5:
			return MTL::PixelFormat::PixelFormatB5G6R5Unorm;
		case CELL_GCM_TEXTURE_R5G5B5A1:
			return MTL::PixelFormat::PixelFormatBGR5A1Unorm;
		case CELL_GCM_TEXTURE_A1R5G5B5:
		case CELL_GCM_TEXTURE_D1R5G5B5:
			return MTL::PixelFormat::PixelFormatA1BGR5Unorm;
		case CELL_GCM_TEXTURE_A4R4G4B4:
			return MTL::PixelFormat::PixelFormatABGR4Unorm;
#else
		case CELL_GCM_TEXTURE_R5G6B5:
		case CELL_GCM_TEXTURE_A1R5G5B5:
		case CELL_GCM_TEXTURE_A4R4G4B4:
		case CELL_GCM_TEXTURE_R5G5B5A1:
		case CELL_GCM_TEXTURE_D1R5G5B5:
			// The Intel uploader expands every packed colour format to BGRA8
			// (TextureUtils.cpp).
			return MTL::PixelFormat::PixelFormatBGRA8Unorm;
#endif
		// Six bits of red have no packed Metal host, so every Apple target expands
		// the upload to BGRA8 (TextureUtils.cpp); other targets keep the raw packed path.
		case CELL_GCM_TEXTURE_R6G5B5:
#if defined(__APPLE__)
			return MTL::PixelFormat::PixelFormatBGRA8Unorm;
#else
			// The guest stores six bits of red, which no Metal packed format has.
			return MTL::PixelFormat::PixelFormatB5G6R5Unorm;
#endif
		case CELL_GCM_TEXTURE_G8B8:
		case CELL_GCM_TEXTURE_COMPRESSED_HILO8:
			return MTL::PixelFormat::PixelFormatRG8Unorm;
		case CELL_GCM_TEXTURE_COMPRESSED_HILO_S8:
			return MTL::PixelFormat::PixelFormatRG8Snorm;
		case CELL_GCM_TEXTURE_Y16_X16:
			return MTL::PixelFormat::PixelFormatRG16Unorm;
		case CELL_GCM_TEXTURE_Y16_X16_FLOAT:
			return MTL::PixelFormat::PixelFormatRG16Float;
		case CELL_GCM_TEXTURE_W16_Z16_Y16_X16_FLOAT:
			return MTL::PixelFormat::PixelFormatRGBA16Float;
		case CELL_GCM_TEXTURE_X16:
			return MTL::PixelFormat::PixelFormatR16Unorm;
		case CELL_GCM_TEXTURE_W32_Z32_Y32_X32_FLOAT:
			return MTL::PixelFormat::PixelFormatRGBA32Float;
		case CELL_GCM_TEXTURE_X32_FLOAT:
			return MTL::PixelFormat::PixelFormatR32Float;
		case CELL_GCM_TEXTURE_DEPTH16:
			return MTL::PixelFormat::PixelFormatDepth16Unorm;
		case CELL_GCM_TEXTURE_DEPTH16_FLOAT:
			return MTL::PixelFormat::PixelFormatDepth32Float;
		case CELL_GCM_TEXTURE_DEPTH24_D8:
		case CELL_GCM_TEXTURE_DEPTH24_D8_FLOAT:
			return MTL::PixelFormat::PixelFormatDepth32Float_Stencil8;
		case CELL_GCM_TEXTURE_COMPRESSED_DXT1:
			return supports_bc ? MTL::PixelFormat::PixelFormatBC1_RGBA : MTL::PixelFormat::PixelFormatBGRA8Unorm;
		case CELL_GCM_TEXTURE_COMPRESSED_DXT23:
			return supports_bc ? MTL::PixelFormat::PixelFormatBC2_RGBA : MTL::PixelFormat::PixelFormatBGRA8Unorm;
		case CELL_GCM_TEXTURE_COMPRESSED_DXT45:
			return supports_bc ? MTL::PixelFormat::PixelFormatBC3_RGBA : MTL::PixelFormat::PixelFormatBGRA8Unorm;
		case CELL_GCM_TEXTURE_COMPRESSED_B8R8_G8R8:
		case CELL_GCM_TEXTURE_COMPRESSED_R8B8_R8G8:
			return MTL::PixelFormat::PixelFormatBGRA8Unorm;
		default:
			report_unknown_texture_format(gcm_format);
			return MTL::PixelFormat::PixelFormatBGRA8Unorm;
		}
	}

	std::array<MTL::TextureSwizzle, 4> get_texture_component_layout(u32 gcm_format)
	{
		// A-R-G-B order, so it composes with the RSX remap vector.
		switch (gcm_format)
		{
		case CELL_GCM_TEXTURE_A8R8G8B8:
		case CELL_GCM_TEXTURE_COMPRESSED_DXT1:
		case CELL_GCM_TEXTURE_COMPRESSED_DXT23:
		case CELL_GCM_TEXTURE_COMPRESSED_DXT45:
		case CELL_GCM_TEXTURE_COMPRESSED_B8R8_G8R8:
		case CELL_GCM_TEXTURE_COMPRESSED_R8B8_R8G8:
		case CELL_GCM_TEXTURE_W16_Z16_Y16_X16_FLOAT:
		case CELL_GCM_TEXTURE_W32_Z32_Y32_X32_FLOAT:
			return { MTL::TextureSwizzleAlpha, MTL::TextureSwizzleRed, MTL::TextureSwizzleGreen, MTL::TextureSwizzleBlue };
#if !defined(__APPLE__) || !defined(ARCH_X64)
		// The precision-5 formats.  Metal places the blue field where the guest
		// places red, so the red and blue channels swap on the read.  R5G6B5 has no
		// alpha field, so alpha reads as one.
		case CELL_GCM_TEXTURE_R5G6B5:
			return { MTL::TextureSwizzleOne, MTL::TextureSwizzleBlue, MTL::TextureSwizzleGreen, MTL::TextureSwizzleRed };
		case CELL_GCM_TEXTURE_R5G5B5A1:
		case CELL_GCM_TEXTURE_A1R5G5B5:
			return { MTL::TextureSwizzleAlpha, MTL::TextureSwizzleBlue, MTL::TextureSwizzleGreen, MTL::TextureSwizzleRed };
		case CELL_GCM_TEXTURE_D1R5G5B5:
			// The D bit sits in the alpha field, which the guest does not read as
			// alpha, so alpha is forced opaque.
			return { MTL::TextureSwizzleOne, MTL::TextureSwizzleBlue, MTL::TextureSwizzleGreen, MTL::TextureSwizzleRed };
		case CELL_GCM_TEXTURE_A4R4G4B4:
			// The guest stores A4R4G4B4: A[15:12], R[11:8], G[7:4], B[3:0].
			// Metal's ABGR4 names its fields from the top, so host R holds guest
			// B and host B holds guest R.  That is the same permutation as the
			// precision-5 formats above, not a one-place rotation.  Vulkan's
			// R4G4B4A4_UNORM_PACK16 name lists fields from the bottom, which is
			// why it looks reversed there (T1).
			return { MTL::TextureSwizzleAlpha, MTL::TextureSwizzleBlue, MTL::TextureSwizzleGreen, MTL::TextureSwizzleRed };
#else
		// The Intel uploader expands every packed format to BGRA8, so the guest
		// channels already sit in the A-R-G-B order.
		case CELL_GCM_TEXTURE_R5G6B5:
		case CELL_GCM_TEXTURE_R5G5B5A1:
		case CELL_GCM_TEXTURE_A1R5G5B5:
		case CELL_GCM_TEXTURE_D1R5G5B5:
		case CELL_GCM_TEXTURE_A4R4G4B4:
			return { MTL::TextureSwizzleAlpha, MTL::TextureSwizzleRed, MTL::TextureSwizzleGreen, MTL::TextureSwizzleBlue };
#endif
		// Six bits of red have no packed Metal host, so every Apple target expands
		// the upload to BGRA8: the guest channels already sit in the A-R-G-B order.
		// Other targets keep the packed host and read through the R5G6B5 permutation.
		case CELL_GCM_TEXTURE_R6G5B5:
#if defined(__APPLE__)
			return { MTL::TextureSwizzleAlpha, MTL::TextureSwizzleRed, MTL::TextureSwizzleGreen, MTL::TextureSwizzleBlue };
#else
			return { MTL::TextureSwizzleOne, MTL::TextureSwizzleBlue, MTL::TextureSwizzleGreen, MTL::TextureSwizzleRed };
#endif
		case CELL_GCM_TEXTURE_DEPTH24_D8:
		case CELL_GCM_TEXTURE_DEPTH24_D8_FLOAT:
		case CELL_GCM_TEXTURE_DEPTH16:
		case CELL_GCM_TEXTURE_DEPTH16_FLOAT:
		case CELL_GCM_TEXTURE_X32_FLOAT:
			return { MTL::TextureSwizzleRed, MTL::TextureSwizzleRed, MTL::TextureSwizzleRed, MTL::TextureSwizzleRed };
		case CELL_GCM_TEXTURE_B8:
			return { MTL::TextureSwizzleOne, MTL::TextureSwizzleRed, MTL::TextureSwizzleRed, MTL::TextureSwizzleRed };
		case CELL_GCM_TEXTURE_X16:
			return { MTL::TextureSwizzleRed, MTL::TextureSwizzleOne, MTL::TextureSwizzleRed, MTL::TextureSwizzleOne };
		case CELL_GCM_TEXTURE_G8B8:
		case CELL_GCM_TEXTURE_Y16_X16:
			return { MTL::TextureSwizzleGreen, MTL::TextureSwizzleRed, MTL::TextureSwizzleGreen, MTL::TextureSwizzleRed };
		case CELL_GCM_TEXTURE_Y16_X16_FLOAT:
		case CELL_GCM_TEXTURE_COMPRESSED_HILO8:
		case CELL_GCM_TEXTURE_COMPRESSED_HILO_S8:
			return { MTL::TextureSwizzleRed, MTL::TextureSwizzleGreen, MTL::TextureSwizzleRed, MTL::TextureSwizzleGreen };
		// The D8 bits sit where alpha would, so alpha is forced opaque.  The host
		// keeps the guest byte order, so red, green and blue pass through.
		case CELL_GCM_TEXTURE_D8R8G8B8:
			return { MTL::TextureSwizzleOne, MTL::TextureSwizzleRed, MTL::TextureSwizzleGreen, MTL::TextureSwizzleBlue };
		default:
			report_unknown_texture_format(gcm_format);
			return { MTL::TextureSwizzleAlpha, MTL::TextureSwizzleRed, MTL::TextureSwizzleGreen, MTL::TextureSwizzleBlue };
		}
	}
}

#endif // RSX_ENABLE_METAL4
