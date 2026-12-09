#pragma once

#include "MTLDevice.h"
#include "MTLResourceManager.h"

#ifdef RSX_ENABLE_METAL4

#include "util/asm.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <vector>

namespace mtl
{
	// The std430 layouts the Metal shaders declare.  The RSX shader ABI is shared
	// with the other backends, so these mirror the GLSL field for field
	// (RSXDefines2.glsl).  The static assertions are the guard against drift: a
	// mismatch would silently shift every field after it.
	struct vertex_context
	{
		f32 scale_offset_mat[16];
		u32 user_clip_configuration_bits;
		u32 transform_branch_bits;
		f32 point_size;
		f32 z_near;
		f32 z_far;
		f32 reserved[3];
	};
	static_assert(sizeof(vertex_context) == 96);

	struct draw_parameters
	{
		u32 vertex_base_index;
		u32 vertex_index_offset;
		u32 draw_id;
		u32 xform_constants_offset;
		u32 vs_context_offset;
		u32 fs_constants_offset;
		u32 fs_context_offset;
		u32 fs_texture_base_index;
		u32 fs_stipple_pattern_offset;
		u32 reserved;
		s32 attrib_data[16][2];
	};
	static_assert(sizeof(draw_parameters) == 168);

	struct fragment_context
	{
		f32 fog_param0;
		f32 fog_param1;
		u32 rop_control;
		f32 alpha_ref;
		u32 fog_mode;
		f32 wpos_scale;
		f32 wpos_bias[2];
	};
	static_assert(sizeof(fragment_context) == 32);

	// The same layout as rsx::fragment_program_texture_config::TIU_slot, which the
	// shared framework fills.  One slot is one texture unit.
	struct sampler_info
	{
		f32 scale[3];
		f32 bias[3];
		f32 clamp_min[2];
		f32 clamp_max[2];
		u32 remap;
		u32 control;
	};
	static_assert(sizeof(sampler_info) == 48);

	// The programmable-blend push constant.  Bytes
	// 0..3 are the block's reserved word, so blend_eqn is at offset 4.  logic_op
	// carries the guest logic op for the emulation and is unused when the program
	// does not emulate it.  The MSL block ends in a vec4,
	// so its size is 48 bytes; the trailing words keep the stride equal to that,
	// or every block after the first lands at the wrong offset.
	struct alignas(16) blend_values
	{
		u32 reserved;
		u32 blend_eqn;
		u32 blend_sfactors;
		u32 blend_dfactors;
		f32 blend_constants[4];
		u32 logic_op;
		u32 reserved_tail[3];
	};
	static_assert(sizeof(blend_values) == 48);
	// The MSL struct puts its vec4 at byte 16; the C++ block must agree or every
	// block after the first is misaligned.
	static_assert(offsetof(blend_values, blend_constants) == 16);

	// The built-in fill's values.  Bytes 0..15 are the colour and byte
	// 16 is the depth, which is the MSL struct the fill library declares.  A fill
	// reads one block, and a Metal 4 command buffer does not snapshot buffer
	// contents, so every fill takes its own block.
	struct fill_values
	{
		f32 color[4];
		f32 depth;
		f32 reserved[3];
	};
	static_assert(sizeof(fill_values) == 32);

	// The built-in blit's values.  xy is the normalised origin of the
	// source rectangle and zw its normalised extent.  The extent is signed: the
	// shared code folds a flip into the source rectangle, so a reverse copy is a
	// negative extent and needs no branch in the shader.  The struct is float4-sized
	// so every block is 16-byte aligned inside the ring buffer.
	struct blit_values
	{
		f32 src_uv[4];
	};
	static_assert(sizeof(blit_values) == 16);

	// A vec4 element.  The transform-constant file, the fragment constants, the
	// instancing constants and the stipple pattern are all addressed in vec4 units,
	// so the ring's index is the shader's index.
	struct vec4_block
	{
		f32 v[4];
	};
	static_assert(sizeof(vec4_block) == 16);

	// The transform-constant file (fill_vertex_program_constants_data).
	constexpr u32 vertex_constant_count = 468;

	// The polygon-stipple pattern is 128 bytes, read as eight uvec4.
	constexpr u32 stipple_pattern_block_count = 8;

	// Metal has no depth-bounds or sample-mask pipeline state (the depth-bounds
	// range and the guest sample mask have no MTL::RenderPipelineDescriptor
	// field), so the draw appends one block beside the pattern and the fragment
	// stage performs both tests itself.  The block holds the bounds and the mask
	//.
	constexpr u32 stipple_block_count = stipple_pattern_block_count + 1;

	// One texture-unit slot per RSX unit; the shader indexes the block by unit
	//
	constexpr u32 sampler_info_count = 16;

	// One typed ring of per-draw blocks.  A shader indexes a block by
	// its position in an unsized array, so the ring is bound once and only the index
	// travels per draw.  A block type the shader cannot offset (the instancing
	// tables) is bound by address instead, and its caller uses address().
	//
	// Metal 4 command buffers hold no strong reference, and the GPU reads a buffer
	// at execution time, not at encode time.  A ring is therefore per frame slot and
	// is reused only after that slot's frame has completed.
	template <typename T, usz ShaderStride = sizeof(T)>
	class block_ring
	{
		// The shader-side stride is the C++ stride here; a block whose MSL struct
		// is larger (the padded vec4 tail of blend_values) names it explicitly so a
		// future field cannot silently change the stride.
		static_assert(sizeof(T) == ShaderStride, "C++ block and MSL block strides differ");
	public:
		void init(resource_manager& resources, u64 capacity)
		{
			m_resources = &resources;
			m_capacity = capacity;
			m_buffer = resources.new_buffer(capacity * sizeof(T), MTL::StorageModeShared);
			m_count = 0;
		}

		void shutdown()
		{
			if (m_resources)
			{
				for (MTL::Buffer* buffer : m_retired)
				{
					m_resources->defer_release(buffer);
				}

				if (m_buffer)
				{
					m_resources->defer_release(m_buffer);
				}
			}

			m_retired.clear();
			m_buffer = nullptr;
			m_resources = nullptr;
		}

		// Start a frame on this slot.  The slot's previous frame has completed, so
		// the buffers retired during it are unreferenced.
		void begin_frame()
		{
			for (MTL::Buffer* buffer : m_retired)
			{
				m_resources->defer_release(buffer);
			}

			m_retired.clear();
			m_count = 0;
		}

		// Reserve one block of `count` elements (one, for the fixed types).  Null
		// when the ring cannot grow; the caller skips the draw rather than write past
		// the buffer.
		T* alloc(u64 count = 1)
		{
			if (!m_buffer || count == 0)
			{
				return nullptr;
			}

			if (m_count + count > m_capacity)
			{
				// The next buffer must hold the block that did not fit, so it is at
				// least as large as that block.
				const u64 capacity = std::max(m_capacity, count);
				MTL::Buffer* next = m_resources->new_buffer(capacity * sizeof(T), MTL::StorageModeShared);
				if (!next)
				{
					return nullptr;
				}

				// The retired buffer is still referenced by the draws already encoded
				// this frame, so the release is deferred.
				m_retired.push_back(m_buffer);
				m_buffer = next;
				m_capacity = capacity;
				m_count = 0;
				++m_generation;
			}

			T* block = &static_cast<T*>(m_buffer->contents())[m_count];
			m_last = static_cast<u32>(m_count);
			m_count += count;
			return block;
		}

		u32 index() const { return m_last; }
		bool valid() const { return m_buffer != nullptr; }
		MTL::GPUAddress address() const { return m_buffer ? m_buffer->gpuAddress() : 0; }

		// The block a previously returned index names, for a caller that latched
		// the index instead of the pointer.
		T* at(u32 index) { return m_buffer ? static_cast<T*>(m_buffer->contents()) + index : nullptr; }

		// TODO(excise): whole-unit; level 5; the raw ring, so a screenshot can record the exact
		// bytes the GPU read for the frame it photographed.  `used` is in elements.
		const void* data() const { return m_buffer ? m_buffer->contents() : nullptr; }
		u64 used() const { return m_count; }
		u64 capacity() const { return m_capacity; }
		const std::vector<MTL::Buffer*>& retired() const { return m_retired; }

		// The address of one block.  A block the shader reads at offset zero (a
		// substituted push constant) is bound here, not at the ring base.
		MTL::GPUAddress address_of(u32 index) const { return m_buffer ? m_buffer->gpuAddress() + (index * sizeof(T)) : 0; }

		// TODO(excise): whole-unit; level 5; how many times the ring replaced its buffer.  A
		// generation that changed inside one frame means the earlier draws read a
		// retired buffer, so the frame snapshot must carry that generation too.
		u32 generation() const { return m_generation; }

	private:
		resource_manager* m_resources = nullptr;
		MTL::Buffer* m_buffer = nullptr;
		std::vector<MTL::Buffer*> m_retired;
		u64 m_capacity = 0;
		u64 m_count = 0;
		u32 m_last = 0;
		u32 m_generation = 0;
	};

	// The arithmetic of a growable byte ring, kept free of Metal types so a unit
	// test can exercise it.  A block starts on an alignment boundary and consumes
	// its aligned size, so every later block stays aligned.  A block larger than
	// the buffer asks for a replacement buffer that holds it.
	struct ring_block
	{
		u64 offset;
		u64 end;
		u64 capacity;
		bool grow;
	};

	inline ring_block allocate_ring_block(u64 count, u64 size, u64 capacity, u64 alignment)
	{
		ensure(alignment != 0 && (alignment & (alignment - 1)) == 0);
		const u64 aligned_size = utils::align(size, alignment);

		if (count <= capacity && aligned_size <= capacity - count)
		{
			return { count, count + aligned_size, capacity, false };
		}

		return { 0, aligned_size, std::max(capacity, aligned_size), true };
	}

	// One vertex stream.  The shader byte-addresses the stream, so it is bound as an
	// R8Uint texture buffer and read with `texture_buffer<uint>`: one texel is one
	// byte, and the shared GLSL needs no change.  One view spans the
	// whole ring, so a draw's data is a starting offset in `attrib_data`, not a new
	// view.  The view is therefore rebuilt only when
	// the ring grows.
	class stream_ring
	{
	public:
		void init(resource_manager& resources, u64 capacity);
		void shutdown();
		void begin_frame();

		// Reserve `size` bytes and return the byte offset.  Null when the ring cannot
		// grow; the caller skips the draw.
		void* alloc(u64 size, u32& offset);

		bool valid() const { return m_buffer != nullptr && m_view != nullptr; }
		MTL::ResourceID resource_id() const { return m_view ? m_view->gpuResourceID() : MTL::ResourceID{}; }

		// TODO(excise): whole-unit; level 5; see block_ring::data.
		const void* data() const { return m_buffer ? m_buffer->contents() : nullptr; }
		u64 used() const { return m_count; }
		u64 capacity() const { return m_capacity; }
		const std::vector<MTL::Buffer*>& retired() const { return m_retired; }
		u32 generation() const { return m_generation; }

	private:
		resource_manager* m_resources = nullptr;
		MTL::Buffer* m_buffer = nullptr;
		MTL::Texture* m_view = nullptr;
		std::vector<MTL::Buffer*> m_retired;
		std::vector<MTL::Texture*> m_retired_views;
		u64 m_capacity = 0;
		u64 m_count = 0;
		u32 m_generation = 0;
	};

	// A per-frame ring of raw bytes, for the index buffer.  The index buffer is a
	// GPU address argument, not an argument-table entry, so it needs no view
	//
	class byte_ring
	{
	public:
		void init(resource_manager& resources, u64 capacity);
		void shutdown();
		void begin_frame();

		// Reserve `size` bytes and return the byte offset.  Null when the ring
		// cannot grow; the caller skips the draw.  The interpreter's instruction
		// blocks need a stronger alignment than the index data.
		void* alloc(u64 size, u32& offset, u64 alignment = 4);

		bool valid() const { return m_buffer != nullptr; }
		MTL::GPUAddress address() const { return m_buffer ? m_buffer->gpuAddress() : 0; }
		MTL::GPUAddress address_of(u32 offset) const { return address() + offset; }
		// The buffer a reservation names, so a GPU fill can bind it.
		MTL::Buffer* buffer() const { return m_buffer; }

		// TODO(excise): whole-unit; level 5; see block_ring::data.
		const void* data() const { return m_buffer ? m_buffer->contents() : nullptr; }
		u64 used() const { return m_count; }
		u64 capacity() const { return m_capacity; }
		const std::vector<MTL::Buffer*>& retired() const { return m_retired; }
		u32 generation() const { return m_generation; }

	private:
		resource_manager* m_resources = nullptr;
		MTL::Buffer* m_buffer = nullptr;
		std::vector<MTL::Buffer*> m_retired;
		u64 m_capacity = 0;
		u64 m_count = 0;
		u32 m_generation = 0;
	};

	// EXCISE-BEGIN constants-draw-record
	// TODO(excise): whole-unit; level 5; one subdraw as the GPU received it.  The manifest
	// alone cannot attribute a collapsed glyph or a black decal: the draw
	// parameters say where the bytes are, but not what the index range, the
	// pipeline, the vertex descriptor, the sampler or the raster state were.  This
	// record is written at encode time, so it is the state the command buffer
	// captured, not a reconstruction at flip time.
	struct draw_record
	{
		u32 global_id = 0;
		u32 frame_id = 0;
		u32 subdraw = 0;
		u32 command = 0;
		u32 primitive = 0;
		u32 flags = 0;              // bit0 indexed, bit1 rebase, bit2 interpreter, bit3 volatile
		u32 index_type = 0;
		u32 index_count = 0;
		u32 index_offset = 0;
		u32 index_length = 0;
		u32 vertex_count = 0;
		u32 vertex_base = 0;
		u32 vertex_index_offset = 0;
		u32 vertex_base_index = 0;
		u32 min_index = 0;
		u32 max_index = 0;
		u32 persistent_base = 0;
		u32 volatile_base = 0;
		u32 persistent_bytes = 0;
		u32 volatile_bytes = 0;
		u32 vp_id = 0;
		u32 fp_id = 0;
		u32 pipeline_key = 0;
		u64 pipeline_state = 0;
		u32 vertex_desc_hash = 0;
		u32 xform_offset = 0;
		u32 vs_context_offset = 0;
		u32 fs_context_offset = 0;
		u32 fs_constants_offset = 0;
		u32 fs_texture_base_index = 0;
		u32 fs_stipple_offset = 0;
		u32 blend_values_index = 0;
		u32 color_target[4] = {};
		u32 color_format = 0;
		u32 depth_target = 0;
		u32 depth_format = 0;
		u32 width = 0;
		u32 height = 0;
		u32 scissor[4] = {};
		f32 viewport[4] = {};
		u32 blend_hash = 0;
		u32 depth_hash = 0;
		u32 raster_hash = 0;
		s32 attrib_desc[16] = {};
		s32 attrib_offset[16] = {};
		u32 tex_addr[16] = {};
		u32 tex_format[16] = {};
		u32 tex_width[16] = {};
		u32 tex_height[16] = {};
		u32 tex_sampler_hash[16] = {};
		// The sampler state as the RSX registers hold it.  A smear is a filter,
		// wrap or LOD defect, and a ResourceID hash cannot tell which: these are
		// the values the Metal sampler was built from.
		u32 tex_sampler_flags[16] = {};  // min filter | mag filter << 3 | wrap s/t/r << 5 | aniso << 14
		f32 tex_lod[16][3] = {};         // min lod, max lod, bias
		u32 tex_mip[16] = {};
		u32 tex_pitch[16] = {};
		u32 tex_dimension[16] = {};
		u32 tex_format_ex[16] = {};
		u32 hash_persistent = 0;
		u32 hash_volatile = 0;
		u32 hash_index = 0;
		u32 hash_xform = 0;
		u32 hash_fragment_constants = 0;
		u32 hash_sampler = 0;
		// The Metal objects the argument table held at encode time.  A recorded
		// guest address says what the guest asked for; these say what the GPU was
		// actually handed.  Two draws with identical guest state and identical
		// hashes can still bind different images, so this is the one field that
		// separates a binding fault from a read hazard.
		u64 texture_id[16] = {};
		u64 sampler_id[16] = {};
	};
	static_assert(sizeof(draw_record) == 1456, "the capture analysis decodes this layout by offset");
	// EXCISE-END constants-draw-record

	// EXCISE-BEGIN constants-frame-snapshot
	// TODO(excise): whole-unit; level 5; one frame's CPU rings, copied out while the frame is
	// still current.  A frame's rings are reset at the next begin_frame, and the
	// screenshot is written a frame or more after the key press, so the frame the
	// user was looking at is already gone by the time the capture runs.  Keeping a
	// few frames in memory is what lets a capture reach back to it.
	struct frame_snapshot
	{
		// The ring set the shader can read.  The first six are the streams; the
		// rest are the typed block rings.  A glyph's position is decided by the
		// transform constants, which the first capture omitted, so every ring the
		// shader reads is here.
		std::vector<u8> persistent;
		std::vector<u8> volatile_stream;
		std::vector<u8> index;
		std::vector<u8> instructions;
		std::vector<u8> overlay_vertices;
		std::vector<u8> overlay_uniforms;
		std::vector<u8> vertex_context;
		std::vector<u8> draw_parameters;
		std::vector<u8> fragment_context;
		std::vector<u8> sampler_info;
		std::vector<u8> stipple;
		std::vector<u8> blend_values;
		std::vector<u8> fill_values;
		std::vector<u8> blit_values;
		std::vector<u8> vertex_draw_params;
		std::vector<u8> fragment_constants;
		std::vector<u8> transform_constants;
		std::vector<u8> instancing_constants;
		std::vector<u8> instancing_lookup;

		// One record per subdraw, in encode order.
		std::vector<draw_record> draws;

		// The generation of every ring at the flip.  A ring that grew mid-frame
		// retired the buffer the earlier draws read, so the dump is incomplete
		// unless the retired generation is written too.
		static constexpr u32 ring_count = 19;
		u32 ring_generation[ring_count] = {};
		u32 grew_mask = 0;

		// The buffers a ring retired inside this frame.  `id` is the ring index
		// above, so the analysis can pair a draw's generation with the bytes.
		struct retired_ring
		{
			u32 id = 0;
			std::vector<u8> data;
		};
		std::vector<retired_ring> retired;

		u32 present = 0;
		u32 draw_count = 0;
		bool valid = false;
	};
	// EXCISE-END constants-frame-snapshot

	// Every per-draw ABI buffer, one set per frame slot.  The draw
	// path allocates a block, writes it, and passes the index to the shader through
	// the draw-parameters block.  The capacities are the number of draws (or, for
	// the transform constants, the number of changes) one frame can hold.
	class constants_heap
	{
	public:
		static constexpr u32 draw_capacity = 8192;
		static constexpr u32 constant_capacity = 65536;
		static constexpr u32 transform_capacity = 512;
		static constexpr u32 fill_capacity = 1024;
		static constexpr u32 blit_capacity = 512;

		// The vertex streams hold one frame's uploaded attribute data.  The
		// capacities are the usual working set; a ring that overflows chains to a
		// new buffer instead of failing.
		static constexpr u64 stream_capacity = 8u * 1024u * 1024u;
		static constexpr u64 volatile_capacity = 2u * 1024u * 1024u;
		static constexpr u64 index_capacity = 2u * 1024u * 1024u;
		static constexpr u64 instruction_capacity = 4u * 1024u * 1024u;

		// The overlay passes are not RSX draws: their vertices and their uniform
		// block are per-frame CPU data with no RSX slot, so they take their own
		// rings.
		static constexpr u64 overlay_vertex_capacity = 4u * 1024u * 1024u;
		static constexpr u64 overlay_uniform_capacity = 128u * 1024u;

		// Build every ring at draw-path capacities, or, for the present
		// thread's heap, at overlay-only capacities: the present side stages
		// overlay vertices and uniforms and nothing else, so the draw rings
		// it never allocates from would only wire tens of megabytes per slot
		// on an 8 GB machine.  Every ring still grows on demand if a caller
		// ever does allocate from it, so the small profile is a sizing
		// choice, not a functional one.
		void init(resource_manager& resources, u32 frame_count, bool present_profile = false);
		void shutdown();
		void begin_frame(u32 slot);

		vertex_context* alloc_vertex_context() { return m_sets[m_slot].vertex_context.alloc(); }
		draw_parameters* alloc_draw_parameters() { return m_sets[m_slot].draw_parameters.alloc(); }
		fragment_context* alloc_fragment_context() { return m_sets[m_slot].fragment_context.alloc(); }
		sampler_info* alloc_sampler_info() { return m_sets[m_slot].sampler_info.alloc(sampler_info_count); }
		vec4_block* alloc_stipple() { return m_sets[m_slot].stipple.alloc(stipple_block_count); }
		blend_values* alloc_blend_values() { return m_sets[m_slot].blend_values.alloc(); }
		u32* alloc_vertex_draw_params() { return m_sets[m_slot].vertex_draw_params.alloc(); }
		vec4_block* alloc_fragment_constants(u32 vec4_count) { return m_sets[m_slot].fragment_constants.alloc(vec4_count); }
		vec4_block* alloc_transform_constants() { return m_sets[m_slot].transform_constants.alloc(vertex_constant_count); }
		vec4_block* alloc_instancing_constants(u32 vec4_count) { return m_sets[m_slot].instancing_constants.alloc(vec4_count); }
		s32* alloc_instancing_lookup(u32 count) { return m_sets[m_slot].instancing_lookup.alloc(count); }

		// EXCISE-BEGIN constants-ring-data allow-control-flow: the data accessor returns the ring block
		// TODO(excise): whole-unit; level 5; the block a draw's offset names, so the per-draw
		// record can hash the constants the shader actually read.
		const vec4_block* transform_constants_data() const { return static_cast<const vec4_block*>(m_sets[m_slot].transform_constants.data()); }
		const vec4_block* fragment_constants_data() const { return static_cast<const vec4_block*>(m_sets[m_slot].fragment_constants.data()); }
		// EXCISE-END constants-ring-data

		u32 vertex_context_index() const { return m_sets[m_slot].vertex_context.index(); }
		u32 draw_parameters_index() const { return m_sets[m_slot].draw_parameters.index(); }
		u32 fragment_context_index() const { return m_sets[m_slot].fragment_context.index(); }
		u32 sampler_info_index() const { return m_sets[m_slot].sampler_info.index(); }
		u32 stipple_index() const { return m_sets[m_slot].stipple.index(); }

		// The latched blocks of a draw whose state group did not change.
		vertex_context* vertex_context_block(u32 index) { return m_sets[m_slot].vertex_context.at(index); }
		fragment_context* fragment_context_block(u32 index) { return m_sets[m_slot].fragment_context.at(index); }
		sampler_info* sampler_info_block(u32 index) { return m_sets[m_slot].sampler_info.at(index); }
		vec4_block* stipple_block(u32 index) { return m_sets[m_slot].stipple.at(index); }
		// TODO(excise): whole-unit; level 5; only the per-draw capture record prints it.
		u32 blend_values_index() const { return m_sets[m_slot].blend_values.index(); }
		u32 fragment_constants_index() const { return m_sets[m_slot].fragment_constants.index(); }
		u32 transform_constants_index() const { return m_sets[m_slot].transform_constants.index(); }

		// A shader cannot offset these, so they are bound by address.
		MTL::GPUAddress vertex_context_address() const { return m_sets[m_slot].vertex_context.address(); }
		MTL::GPUAddress draw_parameters_address() const { return m_sets[m_slot].draw_parameters.address(); }
		MTL::GPUAddress fragment_context_address() const { return m_sets[m_slot].fragment_context.address(); }
		MTL::GPUAddress sampler_info_address() const { return m_sets[m_slot].sampler_info.address(); }
		MTL::GPUAddress stipple_address() const { return m_sets[m_slot].stipple.address(); }
		MTL::GPUAddress fragment_constants_address() const { return m_sets[m_slot].fragment_constants.address(); }
		MTL::GPUAddress vertex_constants_address() const { return m_sets[m_slot].transform_constants.address(); }
		MTL::GPUAddress instancing_constants_address() const { return m_sets[m_slot].instancing_constants.address(); }
		MTL::GPUAddress instancing_lookup_address() const { return m_sets[m_slot].instancing_lookup.address(); }
		MTL::GPUAddress blend_values_address() const { return m_sets[m_slot].blend_values.address(); }

		// Pack one fill's values and return the address of its block, because the
		// fill shader reads the block at offset zero.
		MTL::GPUAddress alloc_fill_values(const std::array<f32, 4>& color, f32 depth)
		{
			fill_values* values = m_sets[m_slot].fill_values.alloc();
			if (!values)
			{
				return 0;
			}

			std::copy(color.begin(), color.end(), values->color);
			values->depth = depth;
			return m_sets[m_slot].fill_values.address_of(m_sets[m_slot].fill_values.index());
		}

		// Pack one blit's values and return the address of its block.  The blit
		// shader reads the block at offset zero.
		MTL::GPUAddress alloc_blit_values(f32 origin_u, f32 origin_v, f32 extent_u, f32 extent_v)
		{
			blit_values* values = m_sets[m_slot].blit_values.alloc();
			if (!values)
			{
				return 0;
			}

			values->src_uv[0] = origin_u;
			values->src_uv[1] = origin_v;
			values->src_uv[2] = extent_u;
			values->src_uv[3] = extent_v;
			return m_sets[m_slot].blit_values.address_of(m_sets[m_slot].blit_values.index());
		}

		// A substituted push constant is read at offset zero, so it is bound at its
		// own block, not at the ring base.
		MTL::GPUAddress blend_values_block_address() const { return m_sets[m_slot].blend_values.address_of(m_sets[m_slot].blend_values.index()); }
		MTL::GPUAddress vertex_draw_params_block_address() const { return m_sets[m_slot].vertex_draw_params.address_of(m_sets[m_slot].vertex_draw_params.index()); }

		stream_ring& persistent_stream() { return m_streams[m_slot].persistent; }
		stream_ring& volatile_stream() { return m_streams[m_slot].volatile_stream; }
		byte_ring& index_ring() { return m_streams[m_slot].index; }
		byte_ring& instruction_ring() { return m_streams[m_slot].instructions; }
		byte_ring& overlay_vertex_ring() { return m_streams[m_slot].overlay_vertices; }
		byte_ring& overlay_uniform_ring() { return m_streams[m_slot].overlay_uniforms; }

		bool valid() const { return m_sets[m_slot].vertex_context.valid(); }

		// EXCISE-BEGIN constants-history-api
		// TODO(excise): level 5; the frame-ring capture.  A defect confined to a few
		// vertices (a collapsed glyph quad, a smeared decal) is decided by the bytes
		// the GPU read: correct bytes with a wrong image is a read hazard, wrong
		// bytes is an upload fault.  `snapshot_frame` runs on every flip and keeps
		// the last `history_depth` frames, `begin_dump` writes them when the user
		// presses the key, and `continue_dump` writes the frames that follow.
		// Twelve frames is four slot generations: the press lands after the frame
		// the user saw, so the history has to reach back far enough that a press a
		// few frames late still carries the defect.
		static constexpr u32 history_depth = 12;

		// TODO(excise): level 5; one subdraw as the GPU received it.  Written at
		// encode time, because the ring may grow and the pipeline may be released
		// before the flip.
		void record_draw(const draw_record& record);

		void snapshot_frame(u32 present);
		void begin_dump(u32 index);
		void extend_dump(u32 until_present);
		void continue_dump();
		// EXCISE-END constants-history-api

	private:
		// EXCISE-BEGIN constants-capture-generations
		void capture_generations(u32* out) const;
		// EXCISE-END constants-capture-generations

		struct ring_set
		{
			block_ring<vertex_context> vertex_context;
			block_ring<draw_parameters> draw_parameters;
			block_ring<fragment_context> fragment_context;
			block_ring<sampler_info> sampler_info;
			block_ring<vec4_block> stipple;
			block_ring<blend_values, 48> blend_values;
			block_ring<fill_values> fill_values;
			block_ring<blit_values> blit_values;
			block_ring<u32> vertex_draw_params;
			block_ring<vec4_block> fragment_constants;
			block_ring<vec4_block> transform_constants;
			block_ring<vec4_block> instancing_constants;
			block_ring<s32> instancing_lookup;
		};

		struct stream_set
		{
			stream_ring persistent;
			stream_ring volatile_stream;
			byte_ring index;
			byte_ring instructions;
			byte_ring overlay_vertices;
			byte_ring overlay_uniforms;
		};

		std::array<ring_set, frame_slot_count> m_sets;
		std::array<stream_set, frame_slot_count> m_streams;
		u32 m_slot = 0;

		// EXCISE-BEGIN constants-history-state
		// TODO(excise): level 5; the per-draw records of the open frame.  They are
		// cleared with the rings, so a slot's records live exactly as long as the
		// bytes they describe.
		std::array<std::vector<draw_record>, frame_slot_count> m_draws;

		// TODO(excise): level 5; the generation of every ring at begin_frame, so
		// `grew_mask` names the rings that replaced their buffer inside the frame
		// instead of every ring that ever grew.
		std::array<std::array<u32, frame_snapshot::ring_count>, frame_slot_count> m_begin_generation{};

		// TODO(excise): level 5; the frame-ring capture, oldest first.
		std::array<frame_snapshot, history_depth> m_history;
		u32 m_history_pos = 0;
		u32 m_dump_index = 0;
		u32 m_dump_until = 0;
		u32 m_dump_frames = 0;
		bool m_dump_active = false;
		// EXCISE-END constants-history-state
	};
}

#endif // RSX_ENABLE_METAL4
