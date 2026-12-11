// The per-renderer backend objects.  The definition lives here so the
// draw path and the present path can be separate translation units; it is the
// same `MTLGSRender::frame_resources` the class declares.
#pragma once

#include "MTLGSRender.h"

#ifdef RSX_ENABLE_METAL4

#include "Emu/RSX/rsx_cache.h"

#include "MTLArgumentBinds.h"
#include "MTLBlit.h"
#include "MTLCommandRecorder.h"
#include "MTLConstants.h"
#include "MTLDrawState.h"
#include "MTLEncoderState.h"
#include "MTLFill.h"
#include "MTLFormats.h"
#include "MTLFramebuffer.h"
#include "MTLPassScheduler.h"
#include "MTLPresent.h"
#include "MTLPresenter.h"
#include "MTLProgramKey.h"
#include "MTLProgramPipeline.h"
#include "MTLResourceManager.h"
#include "MTLSamplerState.h"
#include "MTLShader.h"
#include "MTLShaderInterpreter.h"
#include "MTLSurfaceCache.h"
#include "MTLTextureCache.h"
#include "MTLZCULL.h"

namespace mtl
{
	// The backend objects of one renderer instance.  They are built in
	// on_init_thread and torn down in on_exit, in reverse order.
	// The present thread's backend objects.  The output path encodes the
	// drawable in its own command buffer on the same queue, with its own argument
	// tables, so it never shares the RSX thread's recorder or heap: two threads in
	// one ring slot is the race this separation exists to remove.  The presenter itself stays
	// with the frame resources, because the layer is display state and not a
	// per-thread ring.
	struct MTLGSRender::present_resources
	{
		resource_manager resources;
		command_recorder recorder;
		frame_output output;
		constants_heap constants;

		// A rebuilt queue handed over by the RSX thread's recovery path.  The
		// present thread adopts it at the top of its next iteration, because
		// it owns the recorder and the presenter; the RSX thread never
		// re-points them from underneath a composition.
		std::atomic<MTL4::CommandQueue*> pending_queue{ nullptr };
	};

	struct MTLGSRender::frame_resources
	{
		frame_resources()
			: programs([this](const pipeline_properties& properties, const RSXVertexProgram& vp, const RSXFragmentProgram& fp)
			{
				// A pipeline the draw path built joins the on-disk set, so the next
				// boot starts warm.  The preload does not notify, so a
				// load never rewrites what it read.
				if (shaders)
				{
					shaders->store(properties, vp, fp);
				}
			})
		{
		}

		resource_manager resources;
		command_recorder recorder;
		surface_cache cache;
		framebuffer attachments;
		fill_pass fill;
		blit_pass blit;
		blitter scaled_copy;
		presenter present;
		frame_output output;

		// The flip used to allocate and release a full-frame snapshot every
		// frame.  Three entries cover the present queue's depth; an entry is
		// reused only after the previous composition's external fence, so a busy
		// present never reads a texture the next flip overwrites.
		struct present_snapshot
		{
			MTL::Texture* image = nullptr;
			u32 width = 0;
			u32 height = 0;
			MTL::PixelFormat format = MTL::PixelFormat::PixelFormatInvalid;
			// The ticket of the composition that last sampled this entry.
			// The ring slot is reusable once that ticket completes.
			u64 last_ticket = 0;
		};
		std::array<present_snapshot, 3> present_snapshots{};

		// The draw path.
		constants_heap constants;
		depth_stencil_cache depth_cache;
		sampler_cache samplers;
		texture_cache textures;
		program_cache programs;

		// The asynchronous shader registry.  It is declared after the program
		// cache, so the cache is still alive when the registry destroys its jobs,
		// and before the disk set, which is only touched by the drain callback.
		pipeline_jobs jobs;

		// The fallback interpreter's shader and pipeline cache.  It lives beside
		// the real registry because its first-use link is serialized through the
		// same compiler gate.
		interpreter_cache interpreter;

		// The on-disk pipeline set of this title.  It indexes
		// `programs`, so it shares this scope and dies before it.
		std::unique_ptr<shader_cache> shaders;
		rsx::vertex_input_layout vertex_layout;
		argument_binder binder;

		// The vertex stream is already converted in the persistent ring.  A
		// repeated (address, length) reuses that range instead of re-reading and
		// re-converting the guest data.  The cache lives for one frame because the
		// ring restarts at begin_frame; a guest write purges the overlapping
		// entries, and a ring growth purges all of them.
		rsx::vertex_cache::weak_vertex_cache vertex_cache;
		u32 vertex_cache_generation = 0;

		// The pre-pass stages every subdraw's index array and records the
		// result here; the encode replays it instead of converting the guest
		// indices a second time.  The cache is valid only while the index ring
		// keeps the buffer it staged into, because a ring growth starts a fresh
		// buffer and leaves the earlier offsets behind (byte_ring::generation).
		// The generation is carried with the cache and re-checked on every
		// replay: the pre-pass guards its own growth, but nothing guarantees a
		// later staging step cannot grow the ring before the encode reads it.
		std::vector<vertex_input_state> prepared_inputs;
		bool prepared_valid = false;
		u32 prepared_generation = 0;

		// The transform-constant file changes rarely, so it is uploaded only when
		// the shared state flag says so and the block
		// index is remembered between draws.
		u32 transform_constants_index = 0;
		bool transform_constants_valid = false;
		MTL::GPUAddress transform_constants_ring = 0;

		// The fragment constants follow the same contract, for the same reason
		// A draw list revisits a program many times
		// and the literal block is identical for each visit, so the upload is
		// latched instead of repeated per draw.  The ring address is part of the
		// latch because a block index only names the bound buffer while that
		// buffer is still the current one.
		u32 fragment_constants_index = 0;
		bool fragment_constants_valid = false;
		MTL::GPUAddress fragment_constants_ring = 0;

		// The per-subdraw ABI blocks whose contents are a function of a
		// draw-state group, not of the subdraw.  Each latch stores the block index
		// and the ring it was allocated in; the ring address is part of the latch
		// because a ring that grows mid-frame retires the buffer the index names
		//.  Only the draw parameters and the
		// push constant that names them are written per subdraw.
		u32 vertex_context_index = 0;
		bool vertex_context_valid = false;
		MTL::GPUAddress vertex_context_ring = 0;

		u32 fragment_context_index = 0;
		bool fragment_context_valid = false;
		MTL::GPUAddress fragment_context_ring = 0;
		// The fragment program's control word is the only program input of the
		// block, and the interpreter uses the same one, so it is the latch key.
		u32 fragment_context_ctrl = 0;

		u32 sampler_info_index = 0;
		bool sampler_info_valid = false;
		MTL::GPUAddress sampler_info_ring = 0;
		u32 sampler_info_mask = 0;

		u32 stipple_index = 0;
		bool stipple_valid = false;
		MTL::GPUAddress stipple_ring = 0;
		// The rasteriser half of the stipple block changes with depth, multisample
		// and the emulate-depth-range bit, not only with the pattern, so the
		// captured values are part of the latch.
		f32 stipple_bounds_min = 0.0f;
		f32 stipple_bounds_max = 1.0f;
		u32 stipple_sample_mask = 0xFFFF;

		// The indexed-constant tables of the current instanced draw, by address.
		MTL::GPUAddress instancing_lookup = 0;
		MTL::GPUAddress instancing_constants = 0;

		// An instancing table could not be allocated.  The shared filler
		// still writes through a scratch block, and this flag drops the draw
		// before anything is encoded from the missing tables.
		bool draw_dropped = false;

		// The compiled fragment program of the open clause.  emit_geometry needs its
		// literal relocation table.
		const fragment_program* compiled_fragment = nullptr;

		// The compiled vertex program of the open clause.  emit_geometry needs its
		// constant relocation table.
		const vertex_program* compiled_vertex = nullptr;

		// The interpreter state of the open clause.  The mapping and output count
		// come from the linked interpreter pipeline; the instruction addresses are
		// frame-ring blocks uploaded once per draw, before the subdraw loop.
		bool interpreter_active = false;
		interpreter_texture_mapping interpreter_mapping;
		u32 interpreter_output_count = 1;
		// The compact bind range of the open fragment clause: the highest
		// referenced unit plus one.  A single-type shader indexes its array by RSX
		// unit, so this bounds the units it can read.
		u32 interpreter_texture_count = 0;
		MTL::GPUAddress interpreter_vertex_instructions = 0;
		MTL::GPUAddress interpreter_fragment_instructions = 0;
		interpreter_block_key interpreter_vertex_key;
		interpreter_block_key interpreter_fragment_key;
		MTL::GPUAddress interpreter_vertex_address = 0;
		MTL::GPUAddress interpreter_fragment_address = 0;
		argument_binder interpreter_binder;

		// The instruction blocks already uploaded in this frame, by program key.
		// The ring is per slot and reset at begin_frame, so the map is per frame.
		std::unordered_map<interpreter_block_key, MTL::GPUAddress, interpreter_block_key_hash> interpreter_vertex_blocks;
		std::unordered_map<interpreter_block_key, MTL::GPUAddress, interpreter_block_key_hash> interpreter_fragment_blocks;

		// The resolved texture units of the open clause.  The unit resolution runs
		// once per clause in end() and the subdraws only re-bind it, because a
		// subdraw never changes the texture registers.
		std::array<texture_bind, fragment_texture_count> fragment_textures{};
		std::array<texture_bind, vertex_texture_count> vertex_textures{};

		// The sampler resolved for each unit, for both stages.  A unit
		// whose descriptor was not uploaded again samples the same registers
		// through the same view, so the capture and the cache lookup are skipped.
		// The validity is reset per frame and whenever the unit is resampled.
		std::array<MTL::SamplerState*, fragment_texture_count> fragment_sampler_states{};
		std::array<bool, fragment_texture_count> fragment_sampler_valid{};
		std::array<MTL::SamplerState*, vertex_texture_count> vertex_sampler_states{};
		std::array<bool, vertex_texture_count> vertex_sampler_valid{};

		// The depth-as-texture reads of the open clause.  A redirected depth unit
		// reads the stencil view of its surface at [30..45]; the emulated depth
		// compare reads the depth mirror at [50].
		std::array<texture_bind, fragment_texture_count> fragment_stencil{};
		texture_bind depth_input{};
		// True when depth_input is the attachment itself rather than the mirror,
		// so no copy edge precedes the pass.
		bool depth_input_direct = false;

		// The hazard record of the frame and its pass boundaries.
		pass_scheduler scheduler;

		// The occlusion-query counters.  One shared visibility buffer serves every
		// pass of every slot.
		zcull zcull_control;

		// The open pass.  The header is metal-cpp-free, so the encoder lives here.
		MTL4::RenderCommandEncoder* encoder = nullptr;
		// EXCISE-BEGIN encoder-provenance-frame-stamp
		// TODO(excise): level 1; the recorder transition this encoder was opened
		// at, so a later bind can tell an open encoder from one that was closed.
		u32 encoder_stamp = 0;
		// EXCISE-END encoder-provenance-frame-stamp

		// The recorder's argument-table generation the binders below have seen.
		// A re-entered slot that had to take fresh objects has new tables, and a
		// binder that still believes the old ones are written would leave the new
		// tables null for the rest of the frame.
		u32 binder_generation = 0;

		// The pipeline and encoder state the open encoder already carries.
		// A draw that joins the open pass re-applies only what changed; a new
		// encoder resets the latch and receives every field.
		MTL4::RenderCommandEncoder* state_encoder = nullptr;
		MTL::RenderPipelineState* last_pipeline = nullptr;
		encoder_state last_encoder_state{};
		MTL::ScissorRect last_scissor{};

		// The argument tables the open encoder already carries.  Metal 4
		// captures a table's contents when the draw is encoded, so binding the same
		// table again on the same encoder is unnecessary.
		MTL4::ArgumentTable* last_vertex_table = nullptr;
		MTL4::ArgumentTable* last_fragment_table = nullptr;
		MTL4::RenderCommandEncoder* table_encoder = nullptr;

		// EXCISE-BEGIN draw-record-state
		// The state the draw path needs for the per-draw record but that only
		// end() computes.  The pipeline is set once per clause, so emit_geometry
		// cannot ask the program cache for it again without a second lookup.
		MTL::RenderPipelineState* current_pipeline_state = nullptr;
		u32 current_pipeline_key = 0;
		u32 current_vp_id = 0;
		u32 current_fp_id = 0;
		f32 current_viewport[4] = {};
		u32 current_blend_hash = 0;
		u32 current_depth_hash = 0;
		u32 current_raster_hash = 0;
		// EXCISE-END draw-record-state
	};
}

#endif // RSX_ENABLE_METAL4
