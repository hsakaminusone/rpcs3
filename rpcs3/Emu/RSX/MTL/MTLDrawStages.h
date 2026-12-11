#pragma once

// The draw path's resolve stage.
//
// Review VI section 7.1 asks the draw encode to be staged: resolve (pure, no
// GPU), stage (ring uploads), bind (encoder state diffing) and encode.  This
// header holds the pure half of the first two: it turns the guest clause's
// primitive and range shape into the host topology and encode mode, clamps a
// guest index range to the bytes the index buffer still holds, and names the
// vertex window the ring upload must cover.  Nothing here touches a device, a
// command recorder or the ring, so every rule below is unit-tested without one.
//
// The encoder and the visitor must agree on the host topology: a flat draw is
// unrolled to a list by the visitor, and a converted strip is already a list.
// Keeping that decision here, next to the flat-rotation predicate, stops the
// two halves drifting apart.

#ifdef RSX_ENABLE_METAL4

#include "Emu/RSX/Common/BufferUtils.h"
#include "Emu/RSX/MTL/MTLDrawSubmission.h"
#include "Emu/RSX/Utils/rsx_utils.h"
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

	// A converted strip is drawn as its list topology.  Every other clause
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

	// A scissor grid that bounds one draw's fragment work.  The driver limits a
	// single submission's execution time, and an interpreter draw over a large
	// upscaled target runs its fragment program across every pixel in one
	// submission.  Re-issuing the same geometry once per tile produces the same
	// image with each submission's fragment count divided by the grid area; the
	// repeated vertex stage is negligible for the full-screen geometry this
	// targets.
	struct tile_plan
	{
		u32 columns = 1;
		u32 rows = 1;

		bool active() const { return columns > 1 || rows > 1; }
	};

	struct tile_input
	{
		bool interpreter = false;
		u32 width = 0;
		u32 height = 0;
		// The most steps one fragment of this program can issue: its weighted
		// instruction count, loop bodies counted per iteration.  The default
		// is the interpreter's whole step bound, which reproduces the fixed
		// pixel budget this replaces.
		u32 cost_per_fragment = 4096;
	};

	// The per-fragment cost a draw charges the planner: the program's weighted
	// step count, N times for N instances because each instance runs the
	// fragment shader, clamped to the interpreter's step bound.  Metadata that
	// was never filled reads as zero, which is not a free program: charge the
	// bound, or a cost of one would make the tile budget cover any target and
	// switch the interpreter's hang guard off for that draw.
	inline u32 tile_cost_for_draw(u32 weighted_steps, u32 instances)
	{
		const u64 weight = weighted_steps ? weighted_steps : 4096u;
		const u64 cost = weight * std::max<u32>(instances, 1);
		return static_cast<u32>(std::clamp<u64>(cost, 1, 4096));
	}

	// Only the interpreter is tiled.  A compiled fragment program is bounded by
	// its own instruction count, so the tiling is driven by the interpreted
	// program's cost, not by which clauses a draw arrived in: a subrange draw
	// can cover the whole target just as a single draw can.
	inline tile_plan plan_tiles(const tile_input& in)
	{
		tile_plan out;

		if (!in.interpreter)
		{
			return out;
		}

		// Bound each tile by executed fragment steps rather than pixels: the
		// interpreter walks a switch per fragment with no scheduling, so a
		// submission's cost is its fragment count times the program's
		// per-fragment step cost.  The budget below is calibrated so a
		// worst-case program (cost at the interpreter's 4096-step bound)
		// keeps the half-million-fragment tiles this plan used before, while
		// a cheap program tiles less and an expensive one more, on any GPU.
		// The cost is clamped to the step bound, so no tile is ever smaller
		// than the old fixed budget's.
		constexpr u64 budget_steps = u64{ 1 } << 31;
		const u64 cost = std::clamp<u64>(in.cost_per_fragment, 1, 4096);
		const u64 tile_pixels = std::max<u64>(budget_steps / cost, 1);
		const u64 area = static_cast<u64>(in.width) * in.height;

		if (area <= tile_pixels)
		{
			return out;
		}

		// A square grid, capped at four per axis so the draw count stays bounded
		// when a large target is also scaled far beyond native.
		const u64 cells = (area + tile_pixels - 1) / tile_pixels;
		u32 side = 1;

		while (static_cast<u64>(side) * side < cells && side < 4)
		{
			++side;
		}

		out.columns = side;
		out.rows = side;
		return out;
	}

	// The vertex upload window for one subdraw: the guest vertices the staged
	// stream must cover.  A converted strip already baked the base into every
	// index, so its window starts at its own minimum; a plain rebased draw adds
	// the guest vertex base first.  The count is the span the guest indices name,
	// not the subrange length, because the upload covers [min, max].
	struct window
	{
		u32 base = 0;
		u32 count = 0;
	};

	struct window_input
	{
		u32 min_index = 0;
		u32 max_index = 0;
		bool index_rebase = false;
		bool converted_to_list = false;
		u32 vertex_data_base_index = 0;
	};

	inline window stage_window(const window_input& in)
	{
		window out;
		// The subtraction is in 32 bits in the guest fields, so a stray
		// 0xFFFFFFFF maximum with restart disabled wrapped to a count of zero or
		// widened the window to ~1M vertices.  Compute in 64 bits and clamp: the
		// draw reads a bounded range rather than guest memory past the stream.
		const u64 span = static_cast<u64>(in.max_index) - static_cast<u64>(in.min_index) + 1u;
		out.count = static_cast<u32>(std::min<u64>(span, 0x100000u));
		out.base = in.min_index;

		// A converted strip's indices already include the base, so adding
		// it again would move the window off the staged data.
		if (in.index_rebase && !in.converted_to_list)
		{
			out.base = rsx::get_index_from_base(out.base, in.vertex_data_base_index);
		}

		return out;
	}

	// The constrained host index count for one guest subrange.  A guest range
	// can name more indices than the index buffer still holds, and Apple's GPU
	// is not robust to an out-of-bounds 16-bit index read,
	// so the encode clamps the draw to the bytes that remain.  A zero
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

	// The span one guest subrange draws from, and whether it must first be
	// copied to a 4-byte-aligned span.  The ring's allocations are at least
	// 4-byte aligned on a page-aligned buffer, so a subrange starting at a
	// 2-byte offset is the unaligned case.  A copied subrange is bounded by
	// the copy itself (`count * type_size`); an uncopied one runs to the end
	// of the uploaded index array.
	struct subrange_span
	{
		bool needs_copy = false;
		u32 length = 0;
	};

	inline subrange_span aligned_subrange(u32 byte_offset, u32 count, u32 type_size, u32 index_length)
	{
		if (!type_size || byte_offset >= index_length)
		{
			return {};
		}

		if ((byte_offset & 3u) != 0)
		{
			return { true, count * type_size };
		}

		return { false, index_length - byte_offset };
	}
}

#endif // RSX_ENABLE_METAL4
