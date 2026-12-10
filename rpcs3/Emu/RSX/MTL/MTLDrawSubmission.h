// One subdraw's resolved index array and vertex range, and the state the
// encode needs to draw it.
//
// Prepare and emit share one loop shape: the pre-pass resolves every guest
// range the encode will read, and the emit stages, binds and draws each
// subdraw inside the open pass.  The pre-pass stages the index array too, so
// this type is cached per subdraw in the frame resources and replayed by the
// encode.
#pragma once

#ifdef RSX_ENABLE_METAL4

#include "Emu/RSX/Core/RSXVertexTypes.h"
#include "Emu/RSX/gcm_enums.h"

#include <array>
#include <utility>
#include <vector>

namespace mtl
{
	// One draw's guest index array as the conversion kernel reads it.
	// `address` is the guest address of the first element; the recorder copies
	// that range into its upload ring at record time and the kernel reads the
	// copy, so the conversion sees the same bytes the CPU bounds were computed
	// from.  `dst_offset` names the index-ring allocation the draw will bind.
	// It lives here because the renderer header may not reach metal-cpp.
	struct index_conversion
	{
		u32 address = 0;
		u32 count = 0;
		u32 src_stride = 0;
		u32 dst_stride = 0;
		u32 dst_offset = 0;
		bool restart_enabled = false;
		u32 restart_index = 0;
	};

	// The index array and the vertex range of one subdraw.
	struct vertex_input_state
	{
		bool index_rebase = false;
		u32 min_index = 0;
		u32 max_index = 0;
		u32 vertex_draw_count = 0;
		u32 vertex_index_offset = 0;

		// Metal takes the index array as a GPU address argument, not an
		// argument-table entry, so it is a ring offset and a byte length.
		bool has_index_buffer = false;
		rsx::index_array_type index_type = rsx::index_array_type::u32;
		u32 index_offset = 0;
		u32 index_length = 0;
		// The CPU pointer of the ring buffer generation `index_offset` was
		// allocated in.  The ring can grow between subdraws and retire that
		// buffer, so the live `ring.data()` is not necessarily the buffer the
		// offset belongs to; a misaligned-subrange copy reads through this.
		const u8* index_cpu = nullptr;

		// A u32 strip with restart disabled that named 0xFFFFFFFF as a real
		// vertex was converted to an independent list, so the draw is a list and
		// its clause subranges do not apply.
		bool converted_to_list = false;

		// True when the index ring could not hold the staging, so the draw is
		// dropped.  It travels with the cached result so the caller can name the
		// ring after the pre-pass has already returned.
		bool ring_dropped = false;
	};

	// RSX flat shading takes the diffuse/specular colour from the last vertex of
	// each primitive, while Metal's [[flat]] interpolant comes from the first.
	// A point is its own provoking vertex, so only it needs no rotation; every
	// other topology is unrolled into a list.  The visitor expands the guest
	// array and the draw chooses its topology, so the two must agree: this
	// predicate is the one definition both use.
	inline bool rotates_flat(rsx::primitive_type primitive)
	{
		return primitive != rsx::primitive_type::points;
	}
}

#endif // RSX_ENABLE_METAL4
