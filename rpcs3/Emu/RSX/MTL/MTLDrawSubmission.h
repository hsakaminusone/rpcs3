// One subdraw as the prepare phase resolved it, and the state the encode phase
// needs to draw it.  R3 step 2 exists because the index array and the vertex
// stream are guest reads: they happen in MTLDrawPrepare.cpp before any encoder
// opens, and MTLDrawEmit.cpp only binds and draws.  The snapshot is what carries
// the result across; nothing here is re-derived at encode time.
#pragma once

#ifdef RSX_ENABLE_METAL4

#include "Emu/RSX/Core/RSXVertexTypes.h"
#include "Emu/RSX/gcm_enums.h"

#include <array>
#include <utility>
#include <vector>

namespace mtl
{
	// The index array and the vertex range of one subdraw (GLVertexBuffers.cpp:66-150).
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

		// D5: a u32 strip with restart disabled that named 0xFFFFFFFF as a real
		// vertex was converted to an independent list, so the draw is a list and
		// its clause subranges do not apply.
		bool converted_to_list = false;
	};

	// RSX flat shading takes the diffuse/specular colour from the last vertex of
	// each primitive, while Metal's [[flat]] interpolant comes from the first.
	// A point is its own provoking vertex, so only it needs no rotation; every
	// other topology is unrolled into a list (Common/BufferUtils.cpp,
	// expand_indexed_flat; METAL4-GAPS-1-4.md §4.2).  The visitor and the draw's
	// topology choice must agree, so the predicate has one definition.
	inline bool rotates_flat(rsx::primitive_type primitive)
	{
		return primitive != rsx::primitive_type::points;
	}

	// The vertex layout as the prepare phase resolved it.
	//
	// `execute_pipeline_dependencies` decodes the guest's vertex base and array
	// offsets into the registers, and the layout is analysed from those.  When
	// the whole clause is prepared before it is encoded, the registers hold the
	// last subdraw's values by the time the first one is encoded, so each subdraw
	// carries the resolution it was staged with and the encode restores it.  The
	// capture is shallow by necessity: `interleaved_blocks` names entries in the
	// layout's own storage, so the restore allocates fresh blocks and copies the
	// values into them.
	struct vertex_layout_snapshot
	{
		std::array<rsx::interleaved_range_info, 16> blocks{};
		u32 block_count = 0;
		// At most one volatile block per referenced attribute (RSXDrawCommands.cpp:92),
		// so the snapshot never needs the heap (P-5).
		std::array<std::pair<u8, u32>, 16> volatile_blocks{};
		u32 volatile_block_count = 0;
		rsx::simple_array<u8> referenced_registers;
		u16 attribute_mask = 0;
		std::array<rsx::attribute_buffer_placement, 16> attribute_placement{};
	};

	// Everything the encode phase reads for one subdraw.  A subdraw whose
	// buffers could not be prepared is `valid == false` and is not encoded; the
	// guest's state was still advanced for it by the prepare walk, so the
	// subdraws after it see the registers they would have seen.
	struct prepared_subdraw
	{
		vertex_input_state input;
		bool valid = false;

		u32 vertex_base = 0;
		u32 vertex_count = 0;

		// The stream rings can grow in the middle of a clause: prepare allocates
		// every subdraw before emit binds any of them, so a later allocation can
		// retire the buffer an earlier subdraw's offsets were taken in.  The
		// resource id and the index GPU address are therefore captured per
		// subdraw, when its own reservation was made, and the retired buffer stays
		// alive until the next begin_frame (R3-3).
		u32 persistent_base = 0;
		u32 volatile_base = 0;
		u64 persistent_stream_id = 0;
		u64 volatile_stream_id = 0;
		u64 index_address = 0;
		std::pair<u32, u32> required{};
		void* persistent_data = nullptr;
		void* volatile_data = nullptr;

		// The 16 descriptor pairs `fill_vertex_layout_state` writes.  The fill
		// reads the live vertex-array offsets, so it has to run while this
		// subdraw's dependencies are still current; emit copies the result
		// (R3-2).
		std::array<s32, 32> layout_data{};

		// The state this subdraw's encode must see, captured while its own
		// dependencies were current (RSXDrawCommands.h, copy_transform_constants).
		vertex_layout_snapshot layout;

		// QW3/P-2: the transform-constant block this subdraw reads, uploaded
		// while its own registers were live.  A later subdraw can grow the ring
		// and retire the buffer, so the ring address travels with the index and
		// the encode binds that buffer instead of the clause's last one.
		u32 transform_constants_index = 0;
		u64 transform_constants_ring = 0;
	};
}

#endif // RSX_ENABLE_METAL4
