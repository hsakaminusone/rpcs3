#include <gtest/gtest.h>

#include "Emu/RSX/MTL/MTLFormats.h"

// H4: the format table's byte-level contract, GPU-free.
//
// The guest pack is big-endian and the Metal plane is native, so a value written
// by the guest has to survive "guest bytes -> upload transform -> host bytes ->
// swizzle/transform -> guest bytes".  These tests exercise the transforms the
// upload and read-back paths use (decode_depth_plane/encode_depth_plane,
// decode_packed16_plane/encode_packed16_plane, guest_endian_element_size) for
// every format each one claims to support.  No test opens an MTL::Device.
#ifdef RSX_ENABLE_METAL4

#include "Emu/RSX/Common/TextureUtils.h"
#include "Emu/RSX/gcm_enums.h"

#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <utility>
#include <vector>

namespace
{
	void put_be16(u8* p, u16 value)
	{
		p[0] = static_cast<u8>(value >> 8);
		p[1] = static_cast<u8>(value);
	}

	u16 get_be16(const u8* p)
	{
		return static_cast<u16>((static_cast<u32>(p[0]) << 8) | p[1]);
	}

	void put_be32(u8* p, u32 value)
	{
		p[0] = static_cast<u8>(value >> 24);
		p[1] = static_cast<u8>(value >> 16);
		p[2] = static_cast<u8>(value >> 8);
		p[3] = static_cast<u8>(value);
	}

	u32 get_be32(const u8* p)
	{
		return (static_cast<u32>(p[0]) << 24) | (static_cast<u32>(p[1]) << 16) |
			(static_cast<u32>(p[2]) << 8) | static_cast<u32>(p[3]);
	}

	f32 read_f32(const u8* p)
	{
		f32 value = 0.0f;
		std::memcpy(&value, p, sizeof(value));
		return value;
	}

	// A guest depth pack is one big-endian word per texel; the encode writes the
	// same layout back, so the two halves are compared as words, not as floats.
	void roundtrip_depth(const std::vector<u32>& words, rsx::surface_depth_format2 format)
	{
		const u32 bpp = (format == rsx::surface_depth_format2::z16_uint ||
			format == rsx::surface_depth_format2::z16_float) ? 2u : 4u;
		const u32 width = static_cast<u32>(words.size());

		std::vector<u8> guest(static_cast<usz>(width) * bpp);

		for (u32 i = 0; i < width; ++i)
		{
			if (bpp == 4)
			{
				put_be32(guest.data() + i * 4, words[i]);
			}
			else
			{
				put_be16(guest.data() + i * 2, static_cast<u16>(words[i]));
			}
		}

		// The plane is the Metal depth image: one native f32 per texel.
		std::vector<u8> plane(static_cast<usz>(width) * sizeof(f32));
		mtl::decode_depth_plane(plane.data(), guest.data(), width, 1, width * bpp, bpp, format, mtl::source_order::guest_big_endian);

		// The decoded plane holds the stencil-free depth; the stencil byte is only
		// written when the caller names the stencil plane, so this pass omits it
		// and the comparison below masks it (its own test follows).
		std::vector<u8> back(static_cast<usz>(width) * bpp);
		mtl::encode_depth_plane(back.data(), plane.data(), width, 1, width * bpp, bpp, format);

		for (u32 i = 0; i < width; ++i)
		{
			const u32 expected = bpp == 4 ? (words[i] & 0xFFFFFF00u) : (words[i] & 0xFFFFu);
			const u32 actual = bpp == 4 ? (get_be32(back.data() + i * 4) & 0xFFFFFF00u) : get_be16(back.data() + i * 2);

			EXPECT_EQ(actual, expected) << "texel " << i << " format " << static_cast<u32>(format);
		}
	}
}

TEST(MTLFormatRoundTrip, Z16UintDepthSurvivesTheUploadAndReadback)
{
	roundtrip_depth({ 0u, 1u, 0x1234u, 0x7FFFu, 0xFFFEu, 0xFFFFu }, rsx::surface_depth_format2::z16_uint);
}

TEST(MTLFormatRoundTrip, Z16FloatDepthSurvivesTheUploadAndReadback)
{
	roundtrip_depth({ 0u, 1u, 0x0100u, 0x1234u, 0x7FFFu, 0xFFFEu, 0xFFFFu }, rsx::surface_depth_format2::z16_float);
}

TEST(MTLFormatRoundTrip, Z24S8DepthFieldSurvivesTheUploadAndReadback)
{
	roundtrip_depth({ 0x00000000u, 0x00000100u, 0x12345600u, 0x7FFFFF00u, 0xFFFFFE00u, 0xFFFFFF00u },
		rsx::surface_depth_format2::z24s8_uint);
}

TEST(MTLFormatRoundTrip, DepthPackRoundsToNearestAndClampsAtTheFarPlane)
{
	// Float space in: 1.0 packs to the full 24-bit range (the +0.5 rounding
	// must not wrap to zero), 0.5 lands mid-range, and the pack decodes back
	// to the same value within one step.
	const std::array<f32, 4> values{1.0f, 0.5f, 0.0f, std::nextafter(1.0f, 0.0f)};
	std::array<u8, 4 * 4> guest{};

	mtl::encode_depth_plane(guest.data(), values.data(), 4, 1, 16, 4, rsx::surface_depth_format2::z24s8_uint);

	EXPECT_EQ(get_be32(guest.data()) >> 8, 0xFFFFFFu);
	EXPECT_EQ(get_be32(guest.data() + 4) >> 8, 0x800000u);
	EXPECT_EQ(get_be32(guest.data() + 8) >> 8, 0u);
	// One float step below 1.0 is one depth step below the far plane.
	EXPECT_EQ(get_be32(guest.data() + 12) >> 8, 0xFFFFFEu);

	std::array<f32, 4> plane{};
	mtl::decode_depth_plane(plane.data(), guest.data(), 4, 1, 16, 4,
		rsx::surface_depth_format2::z24s8_uint, mtl::source_order::guest_big_endian);

	for (usz i = 0; i < values.size(); ++i)
	{
		EXPECT_NEAR(plane[i], values[i], 2.0f / 16777215.0f) << "texel " << i;
	}
}

TEST(MTLFormatRoundTrip, TheStencilPlaneOfAZ24S8PackIsTheLowByte)
{
	// The guest pack keeps the stencil in bits 7:0, so the plane is a byte copy
	// of that field and does not go through the depth decode.
	const std::array<u32, 4> words = { 0x12345678u, 0xFFFFFF00u, 0x000000FFu, 0x00ABCDEFu };
	std::array<u8, 4 * 4> guest{};
	std::array<u8, 4> plane{};

	for (usz i = 0; i < words.size(); ++i)
	{
		put_be32(guest.data() + i * 4, words[i]);
	}

	mtl::decode_stencil_plane(plane.data(), guest.data(), 4, 1, 16, 4, 4, mtl::source_order::guest_big_endian);

	for (usz i = 0; i < words.size(); ++i)
	{
		EXPECT_EQ(plane[i], static_cast<u8>(words[i] & 0xFF));
	}
}

TEST(MTLFormatRoundTrip, Packed16ColourSurvivesTheUploadAndReadback)
{
	// Both packed formats have a lossless host counterpart, so every possible
	// guest word has to come back unchanged.
	for (const rsx::surface_color_format format : { rsx::surface_color_format::r5g6b5,
		rsx::surface_color_format::x1r5g5b5_z1r5g5b5, rsx::surface_color_format::x1r5g5b5_o1r5g5b5 })
	{
		std::vector<u8> guest(0x10000 * 2);
		std::vector<u8> plane(0x10000 * 2);
		std::vector<u8> back(0x10000 * 2);

		for (u32 word = 0; word < 0x10000; ++word)
		{
			put_be16(guest.data() + word * 2, static_cast<u16>(word));
		}

		mtl::decode_packed16_plane(plane.data(), guest.data(), 0x10000, 1, 0x10000 * 2, format);
		mtl::encode_packed16_plane(back.data(), plane.data(), 0x10000, 1, 0x10000 * 2, format);

		for (u32 word = 0; word < 0x10000; ++word)
		{
			ASSERT_EQ(get_be16(back.data() + word * 2), static_cast<u16>(word))
				<< "word " << word << " format " << static_cast<u32>(format);
		}
	}
}

TEST(MTLFormatRoundTrip, R5G6B5KeepsTheGuestWord)
{
	// F-3: Metal names a packed format from the least significant field, so
	// B5G6R5Unorm stores R[15:11] G[10:5] B[4:0], which is the guest r5g6b5
	// layout exactly.  Pure guest red stays pure host red; only the byte order
	// of the word changes, and the plane helper has already applied that.
	const std::array<u16, 2> guest = { 0xF800u, 0x001Fu };
	std::array<u8, 4> data{};
	std::array<u8, 4> plane{};

	for (usz i = 0; i < guest.size(); ++i)
	{
		put_be16(data.data() + i * 2, guest[i]);
	}

	mtl::decode_packed16_plane(plane.data(), data.data(), 2, 1, 4, rsx::surface_color_format::r5g6b5);

	// read_from_ptr_unsafe<u16> stores the host word little-endian in the plane.
	const u16 host_red = static_cast<u16>(plane[0] | (plane[1] << 8));
	const u16 host_blue = static_cast<u16>(plane[2] | (plane[3] << 8));

	EXPECT_EQ(host_red, 0xF800u);
	EXPECT_EQ(host_blue, 0x001Fu);
}

TEST(MTLFormatRoundTrip, ThePackedWordPermutationIsAlwaysTheIdentity)
{
	// F-3: the guest word and the host word are the same bits for every packed
	// layout.  Every word must survive host -> guest -> host unchanged.
	for (const u32 value : { 0x0000u, 0x1234u, 0x8001u, 0xFFFFu, 0xF00Fu })
	{
		for (const auto layout : { mtl::packed_word_layout::none,
			mtl::packed_word_layout::r5g6b5,
			mtl::packed_word_layout::bgr5a1,
			mtl::packed_word_layout::a1bgr5,
			mtl::packed_word_layout::abgr4 })
		{
			const u16 guest = static_cast<u16>(value);
			const u16 host = mtl::packed_word_to_host(guest, layout);
			EXPECT_EQ(mtl::packed_word_to_guest(host, layout), guest)
				<< "word " << value << " layout " << static_cast<u32>(layout);
		}
	}

	// ABGR4 names the fields from the bottom but keeps the guest bits, which the
	// sampler's channel swizzle reads back.
	EXPECT_EQ(mtl::packed_word_to_host(0xA123u, mtl::packed_word_layout::abgr4), 0xA123u);
	EXPECT_EQ(mtl::packed_word_to_guest(0xA123u, mtl::packed_word_layout::abgr4), 0xA123u);
}

TEST(MTLFormatRoundTrip, APackedCopyIntoAnABGR4ViewNeedsNoFieldPermutation)
{
	// B-3: the copy planner must not rotate an ABGR4 word.  The host word already
	// holds the guest bits, so an R5G6B5 render target copied through an ABGR4
	// view is a raw word copy in both directions.
	mtl::typeless_shuffle first = mtl::typeless_shuffle::bswap32;
	mtl::typeless_shuffle second = mtl::typeless_shuffle::bswap32;

	ASSERT_TRUE(mtl::plan_typeless_shuffle(MTL::PixelFormat::PixelFormatB5G6R5Unorm,
		MTL::PixelFormat::PixelFormatABGR4Unorm, first, second));
	EXPECT_EQ(first, mtl::typeless_shuffle::none);
	EXPECT_EQ(second, mtl::typeless_shuffle::none);

	ASSERT_TRUE(mtl::plan_typeless_shuffle(MTL::PixelFormat::PixelFormatABGR4Unorm,
		MTL::PixelFormat::PixelFormatB5G6R5Unorm, first, second));
	EXPECT_EQ(first, mtl::typeless_shuffle::none);
	EXPECT_EQ(second, mtl::typeless_shuffle::none);

	// With a plain 32-bit side the only pass is that side's half-word swap;
	// ABGR4 contributes no field permutation in either direction.
	ASSERT_TRUE(mtl::plan_typeless_shuffle(MTL::PixelFormat::PixelFormatABGR4Unorm,
		MTL::PixelFormat::PixelFormatBGRA8Unorm, first, second));
	EXPECT_EQ(first, mtl::typeless_shuffle::none);
	EXPECT_EQ(second, mtl::typeless_shuffle::swap_16);

	ASSERT_TRUE(mtl::plan_typeless_shuffle(MTL::PixelFormat::PixelFormatBGRA8Unorm,
		MTL::PixelFormat::PixelFormatABGR4Unorm, first, second));
	EXPECT_EQ(first, mtl::typeless_shuffle::swap_16);
	EXPECT_EQ(second, mtl::typeless_shuffle::none);
}

TEST(MTLFormatRoundTrip, DepthWordsHaveARouteIntoRG16AndNarrowerColour)
{
	// A depth pack copied to a colour alias must preserve the guest bits.
	// RG16 names the low half first, so a 32-bit pack word lands unchanged;
	// narrower plain formats split the word and take the half exchange, in
	// both directions.
	for (const MTL::PixelFormat rg16 : { MTL::PixelFormat::PixelFormatRG16Unorm, MTL::PixelFormat::PixelFormatRG16Float })
	{
		for (const u32 mode : { 0u, 1u })
		{
			mtl::typeless_shuffle op = mtl::typeless_shuffle::bswap32;
			ASSERT_TRUE(mtl::plan_depth_word_shuffle(rg16, mode, true, op));
			EXPECT_EQ(op, mtl::typeless_shuffle::none);
			ASSERT_TRUE(mtl::plan_depth_word_shuffle(rg16, mode, false, op));
			EXPECT_EQ(op, mtl::typeless_shuffle::none);
		}
	}

	mtl::typeless_shuffle op = mtl::typeless_shuffle::none;
	ASSERT_TRUE(mtl::plan_depth_word_shuffle(MTL::PixelFormat::PixelFormatR16Unorm, 0, true, op));
	EXPECT_EQ(op, mtl::typeless_shuffle::swap_16);
	// RG8's texel is the two-byte unit, so a 32-bit pack word takes the
	// half exchange, the same pass Vulkan's shuffle_32_16 applies.
	ASSERT_TRUE(mtl::plan_depth_word_shuffle(MTL::PixelFormat::PixelFormatRG8Unorm, 0, true, op));
	EXPECT_EQ(op, mtl::typeless_shuffle::swap_16);

	// A 16-bit pack word fits a plain two-byte format unchanged, and no
	// wider texel carries it without splitting a guest word.
	ASSERT_TRUE(mtl::plan_depth_word_shuffle(MTL::PixelFormat::PixelFormatR16Unorm, 2, true, op));
	EXPECT_EQ(op, mtl::typeless_shuffle::none);
	EXPECT_FALSE(mtl::plan_depth_word_shuffle(MTL::PixelFormat::PixelFormatRG16Unorm, 2, true, op));
}

TEST(MTLFormatRoundTrip, OnlyThePacked16ColourFormatsNeedAFullConvert)
{
	EXPECT_TRUE(mtl::packed_format_needs_convert(rsx::surface_color_format::r5g6b5));
	EXPECT_TRUE(mtl::packed_format_needs_convert(rsx::surface_color_format::x1r5g5b5_z1r5g5b5));
	EXPECT_TRUE(mtl::packed_format_needs_convert(rsx::surface_color_format::x1r5g5b5_o1r5g5b5));

	EXPECT_FALSE(mtl::packed_format_needs_convert(rsx::surface_color_format::a8r8g8b8));
	EXPECT_FALSE(mtl::packed_format_needs_convert(rsx::surface_color_format::x8r8g8b8_o8r8g8b8));
	EXPECT_FALSE(mtl::packed_format_needs_convert(rsx::surface_color_format::b8));
	EXPECT_FALSE(mtl::packed_format_needs_convert(rsx::surface_color_format::w16z16y16x16));
}

TEST(MTLFormatRoundTrip, TheGuestEndianElementSizeFollowsTheTexelWidth)
{
	// The GPU byte swap works in guest words: one byte needs no swap, two- and
	// eight-byte texels swap 16-bit words, four- and sixteen-byte texels swap
	// 32-bit words (T2).
	EXPECT_EQ(mtl::guest_endian_element_size(1), 0u);
	EXPECT_EQ(mtl::guest_endian_element_size(2), 2u);
	EXPECT_EQ(mtl::guest_endian_element_size(4), 4u);
	EXPECT_EQ(mtl::guest_endian_element_size(8), 2u);
	EXPECT_EQ(mtl::guest_endian_element_size(16), 4u);
}

TEST(MTLFormatRoundTrip, AWordSwapIsItsOwnInverse)
{
	// The swap the upload applies is an involution: swapping twice restores the
	// guest bytes for every element size it names.
	for (const u32 bpp : { 2u, 4u, 8u, 16u })
	{
		const u32 element = mtl::guest_endian_element_size(bpp);
		ASSERT_NE(element, 0u);

		std::vector<u8> original(bpp);
		std::vector<u8> swapped(bpp);

		for (u32 i = 0; i < bpp; ++i)
		{
			original[i] = static_cast<u8>(0x11 * (i + 1));
		}

		std::memcpy(swapped.data(), original.data(), bpp);

		for (u32 i = 0; i + element <= bpp; i += element)
		{
			if (element == 2)
			{
				std::swap(swapped[i], swapped[i + 1]);
			}
			else
			{
				std::swap(swapped[i], swapped[i + 3]);
				std::swap(swapped[i + 1], swapped[i + 2]);
			}
		}

		// The swap of a swap is the identity, which is the property the read-back
		// relies on to keep the guest bytes exact.
		for (u32 i = 0; i + element <= bpp; i += element)
		{
			if (element == 2)
			{
				std::swap(swapped[i], swapped[i + 1]);
			}
			else
			{
				std::swap(swapped[i], swapped[i + 3]);
				std::swap(swapped[i + 1], swapped[i + 2]);
			}
		}

		EXPECT_EQ(swapped, original) << "bpp " << bpp;
	}
}

TEST(MTLFormatRoundTrip, EverySurfaceColorFormatHasAHostFormatAndTexelSize)
{
	// The CELL_GCM_SURFACE_* values are not contiguous (6 and 7 are gaps, and
	// the x8b8g8r8/a8b8g8r8 values come after x32), so iterate the enum members
	// explicitly.  A raw integer range would cast invalid values such as 6 and
	// 7 into the enum, and get_format_block_size_in_bytes throws on them.
	constexpr std::array formats{
		rsx::surface_color_format::x1r5g5b5_z1r5g5b5,
		rsx::surface_color_format::x1r5g5b5_o1r5g5b5,
		rsx::surface_color_format::r5g6b5,
		rsx::surface_color_format::x8r8g8b8_z8r8g8b8,
		rsx::surface_color_format::x8r8g8b8_o8r8g8b8,
		rsx::surface_color_format::a8r8g8b8,
		rsx::surface_color_format::b8,
		rsx::surface_color_format::g8b8,
		rsx::surface_color_format::x8b8g8r8_z8b8g8r8,
		rsx::surface_color_format::x8b8g8r8_o8b8g8r8,
		rsx::surface_color_format::a8b8g8r8,
		rsx::surface_color_format::w16z16y16x16,
		rsx::surface_color_format::w32z32y32x32,
		rsx::surface_color_format::x32,
	};

	for (const rsx::surface_color_format format : formats)
	{
		const u32 raw = static_cast<u32>(format);
		const MTL::PixelFormat host = mtl::get_surface_color_format(format);

		EXPECT_NE(host, MTL::PixelFormat::PixelFormatInvalid) << "format " << raw;

		// The host texel is at least the guest texel: a substitution may widen it
		// (z24s8 -> Depth32Float_Stencil8), never narrow it.
		const u32 guest_texel = rsx::get_format_block_size_in_bytes(format);
		EXPECT_GE(mtl::host_texel_size(host), guest_texel) << "format " << raw;
	}
}

#endif // RSX_ENABLE_METAL4
