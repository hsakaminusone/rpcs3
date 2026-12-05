#pragma once

// The draw path's resolve stage.
//
// Review VI section 7.1 asks the draw encode to be staged: resolve (pure, no
// GPU), stage (ring uploads), bind (encoder state diffing) and encode.  This
// header is the first stage.  It turns the guest clause's primitive and range
// shape into the host topology and encode mode, and it clamps a guest index
// range to the bytes the index buffer still holds.  Nothing here touches a
// device, a command recorder or the ring, so every rule below is unit-tested
// without one.
//
// The encoder and the visitor must agree on the host topology: a flat draw is
// unrolled to a list by the visitor, and a converted strip is already a list.
// Keeping that decision here, next to the flat-rotation predicate, stops the
// two halves drifting apart.

#ifdef RSX_ENABLE_METAL4

#include "Emu/RSX/Common/BufferUtils.h"
#include "Emu/RSX/MTL/MTLDrawSubmission.h"
#include "Emu/RSX/gcm_enums.h"

#include <algorithm>

namespace mtl::draw
{
	enum class encode_mode
	{
		single,    // one draw, one instance
		instanced, // one draw, the clause's pass count
		ranges,    // one draw per guest subrange
	};

	struct plan
	{
		rsx::primitive_type primitive = rsx::primitive_type::points;
		encode_mode mode = encode_mode::single;
		u32 instance_count = 1;
	};

	struct plan_input
	{
		rsx::primitive_type clause_primitive = rsx::primitive_type::points;
		bool converted_to_list = false;
		bool flat = false;
		bool is_single_draw = false;
		bool is_trivial_instanced = false;
		u32 pass_count = 1;
	};

	// D5: a converted strip is drawn as its list topology.  Every other clause
	// keeps its guest topology.
	inline rsx::primitive_type host_primitive(rsx::primitive_type clause_primitive, bool converted_to_list)
	{
		if (!converted_to_list)
		{
			return clause_primitive;
		}

		return clause_primitive == rsx::primitive_type::line_strip
			? rsx::primitive_type::lines
			: rsx::primitive_type::triangles;
	}

	inline plan resolve(const plan_input& in)
	{
		plan out;
		out.primitive = host_primitive(in.clause_primitive, in.converted_to_list);

		// A flat draw is always unrolled to a list, so a guest draw barrier no
		// longer splits it: the visitor expanded each subrange's groups and
		// joined them into one contiguous list.  A converted strip is the same.
		const bool single = in.is_single_draw ||
			(in.flat && rotates_flat(in.clause_primitive)) ||
			in.converted_to_list;

		// The trivial instanced draw is one instanced call, and it takes
		// precedence over the single-draw path in the encode.
		if (in.is_trivial_instanced)
		{
			out.mode = encode_mode::instanced;
			out.instance_count = in.pass_count ? in.pass_count : 1;
			return out;
		}

		out.mode = single ? encode_mode::single : encode_mode::ranges;
		return out;
	}

	// The constrained host index count for one guest subrange.  A guest range
	// can name more indices than the index buffer still holds, and Apple's GPU
	// is not robust to an out-of-bounds 16-bit index read (KosmikKrisp WA13),
	// so the encode clamps the draw to the bytes that remain (C31).  A zero
	// result means the range cannot be encoded, and the caller stops.
	inline u32 clamped_index_count(rsx::primitive_type clause_primitive,
		u32 guest_count, u32 index_length, u32 byte_offset, u32 type_size)
	{
		if (!type_size || byte_offset >= index_length)
		{
			return 0;
		}

		const u32 remaining = (index_length - byte_offset) / type_size;
		return std::min(::get_index_count(clause_primitive, guest_count), remaining);
	}
}

#endif // RSX_ENABLE_METAL4
