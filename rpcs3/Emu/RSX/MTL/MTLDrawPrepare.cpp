// The prepare half of the Metal 4 draw path: end_draw and the per-draw
// prepare it owns — the pre-invalidation of every guest range the draw reads,
// the pipeline key, the draw census and the patch probes.
//
// Separate from the encode half so the prepare phase and the encoder share
// no translation unit: the guest reads here run before a pass opens, and the
// code that opens one cannot silently grow another read.  The renderer shell
// owns the device, the frame lifecycle and the context callbacks; the draw
// path is the one place that touches the guest command stream.
//
// The window-scoped diagnostic state the frame lifecycle also resets is shared
// with the present side; the budgets this file fills are cleared from there.

// metal-cpp is reached before the renderer header here: that header pulls in
// `using namespace gcm`, which makes Objective-C's `Method` ambiguous in a TU
// that reaches metal-cpp afterwards.
#include "MTLDevice.h"

#include "MTLGSRender.h"

#include "MTLFlushQueue.h"
#include "MTLDrawSubmission.h"
#include "MTLFrameResources.h"

#ifdef RSX_ENABLE_METAL4

#include "MTLArgumentBinds.h"
#include "MTLBlit.h"
#include "MTLCommandRecorder.h"
#include "MTLConstants.h"
#include "MTLDrawState.h"
#include "MTLEncoderState.h"
#include "MTLFill.h"
#include "MTLFormats.h"
#include "MTLFramebuffer.h"
#include "MTLPassGraph.h"
#include "MTLPassScheduler.h"
#include "MTLPresent.h"
#include "MTLPresenter.h"
#include "MTLProgramPipeline.h"
#include "MTLResourceManager.h"
#include "MTLSamplerState.h"
#include "MTLShader.h"
#include "MTLShaderInterpreter.h"
#include "MTLStats.h"
#include "MTLSurfaceCache.h"
#include "MTLSurfaceState.h"
#include "MTLTextureCache.h"
#include "MTLZCULL.h"

#include "Emu/Memory/vm.h"
#include "Emu/Memory/vm_locking.h"
#include "Emu/system_config.h"
#include "Emu/RSX/Common/BufferUtils.h"
#include "Emu/RSX/Common/TextureUtils.h"
#include "Emu/RSX/Common/io_buffer.h"
#include "Emu/RSX/Core/RSXDrawCommands.h"
#include "Emu/RSX/Core/RSXProducerOrigin.h"
#include "Emu/RSX/Core/RSXRendererFactory.h"
#include "Emu/RSX/NV47/HW/context_accessors.define.h"
#include "Emu/RSX/GSFrameBase.h"
#include "Emu/RSX/Overlays/Shaders/shader_loading_dialog_native.h"
#include "Emu/RSX/Overlays/overlay_compile_notification.h"
#include "Emu/RSX/Overlays/overlay_debug_overlay.h"
#include "Emu/RSX/Program/program_util.h"
#include "Emu/RSX/Program/SPIRVCommon.h"
#include "Emu/RSX/RSXThread.h"
#include "Emu/RSX/rsx_methods.h"
#include "Emu/RSX/Utils/rsx_utils.h"
#include "util/asm.hpp"
#include "util/video_provider.h"
#include "util/logs.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <list>
#include <mutex>
#include <string>
#include <thread>
#include <tuple>
#include <unordered_map>
#include <vector>
#include "Utilities/Thread.h"

// The two media-capture triggers are owned by the Qt side and the shared report
// path.
extern atomic_t<bool> g_user_asked_for_screenshot;
extern atomic_t<recording_mode> g_recording_mode;


namespace mtl
{
	// The capture unit owns the tape and the window; the draw path addresses
	// them by their unqualified names, so both halves use one ring.

	namespace
	{


		// The PSO key of one draw.  Every field is a latch the encoder
		// state does not carry, so the key holds exactly the pipeline's inputs.
		pipeline_properties capture_pipeline_properties(const rsx::context& ctx, const surface_state& surface, const RSXVertexProgram& vertex)
		{
			blend_state blend = capture_blend_state(ctx);
			const raster_state raster = capture_raster_state(ctx);
			const anti_aliasing_state aa = capture_anti_aliasing_state(ctx.draw_state.multisample);

			// The guest drives the compose epilogue with the programmable-blend
			// descriptor bits (signed equations, forced blending); the epilogue blends
			// in the fragment shader through the framebuffer fetch.  The fixed-function
			// blend unit must not run on top of it — VK drops the FF blend here for the
			// same reason (RSX forces PB for any draw with a signed equation).  The
			// RSX bytes are otherwise unchanged; this only clears the FF enable mask.
			if (ctx.program.fragment_program.ctrl & RSX_SHADER_CONTROL_PROGRAMMABLE_BLENDING)
			{
				blend.enable_mask = 0;
			}

			pipeline_properties properties;
			properties.color_format = surface.color_format;
			properties.attachment_count = static_cast<u8>(surface.color_attachment_count());
			properties.sample_count = surface.sample_count();
			properties.alpha_to_coverage = aa.alpha_to_coverage;
			properties.alpha_to_one = aa.alpha_to_one;
			properties.blend = blend;

			// The class names the draw's primitive family, which the encoder's draw
			// call restates.  A vertex program whose output mask declares the
			// point-size output writes [[point_size]], and
			// the Metal compiler accepts that output with the point or the unspecified
			// class only: "Vertex shader writes point size but inputPrimitiveTopology
			// is MTLPrimitiveTopologyClassTriangle" (measured on the target device).
			// The RSX ignores the output of a non-point primitive, so such a draw
			// takes the class that constrains nothing; a point draw keeps the point
			// class, which is the class the output belongs to.
			const MTL::PrimitiveTopologyClass draw_class = get_primitive_topology_class(ctx.register_state->current_draw_clause.primitive);
			properties.input_primitive_topology = draw_class;

			if (draw_class != MTL::PrimitiveTopologyClassPoint &&
				(vertex.output_mask & CELL_GCM_ATTRIB_OUTPUT_MASK_POINTSIZE))
			{
				properties.input_primitive_topology = MTL::PrimitiveTopologyClassUnspecified;
			}

			// The RSX culls triangles only and Metal has no cull-both mode, so a
			// triangle-class cull-both draw drops the rasteriser while a point or
			// line draw keeps it (VK_CULL_MODE_FRONT_AND_BACK spares them too;
			// -218).  The draw's family decides this, not the class
			// the point-size rule above may have put in the key.
			properties.raster_enabled = !(culls_both_faces(raster) && draw_class == MTL::PrimitiveTopologyClassTriangle);

			for (u32 index = 0; index < properties.attachment_count; ++index)
			{
				properties.write_mask[index] = capture_color_write_mask(ctx.draw_state.blend.color_mask[index]);
			}

			// A depth-only pass binds a transient dummy colour target so the
			// fragment stage's sample-mask write takes effect, and the
			// pipeline must declare that same attachment: one attachment in
			// the dummy format (the eight-bit guest format maps to it), with
			// no colour writes and no blending.  Without the declaration the
			// pass and the pipeline disagree on attachment zero.
			if (properties.attachment_count == 0 && surface.zeta.address != 0)
			{
				properties.attachment_count = 1;
				properties.color_format = rsx::surface_color_format::b8;
				properties.write_mask[0] = MTL::ColorWriteMaskNone;
				properties.blend.enable_mask &= ~1u;
			}

			return properties;
		}
	}


	// The pre-pass.  Every guest range the clause's encode will read is
	// resolved here, before this draw opens its own pass.  A previous draw's
	// encoder may still be open; a flush here ends it, and the encoder-mismatch
	// check in end_draw then opens a fresh pass.  That is the intended cost of a
	// real flush, not a miss.
	//
	// The encode stages each subdraw inside the open pass, so the
	// index array, the vertex stream, the transform-constant source and the
	// fragment ucode are read with an encoder open.  A read that hits a page the
	// texture cache protects flushes the section behind it, and the flush ends
	// the encoder.  The
	// draw would then encode into an ended encoder.  Resolving the same ranges
	// first makes the encode's reads fault-free (`pass_restarts == 0`).
	//
	// The ranges are computed with the same walk the encode uses. The
	// index array is staged into the ring and cached here, so the encode does
	// not read or convert the guest indices a second time.
	//
	// The walk mutates the registers the clause's later subdraws decode, so a
	// multi-subdraw clause saves and restores them.  A single-subdraw clause
	// reads the live registers directly and leaves them alone.
	bool MTLGSRender::encode_index_conversions(const std::vector<index_conversion>& conversions)
	{
		if (conversions.empty())
		{
			return true;
		}

		frame_resources& frame = *m_frame_resources;
		MTL::Buffer* ring = frame.constants.index_ring().buffer();

		if (!ring)
		{
			return false;
		}

		// One command, not a pass split: no render encoder is open here, and the
		// ranges are the disjoint reservations the visitor made.  The render pass
		// that follows is a new encoder, so its open carries the Dispatch -> Vertex
		// edge (close_encoder's producer barrier).
		MTL4::ComputeCommandEncoder* encoder = frame.recorder.open_compute();

		if (!encoder)
		{
			return false;
		}

		for (const index_conversion& conversion : conversions)
		{
			if (!frame.recorder.convert_indices(encoder, ring, conversion))
			{
				return false;
			}
		}

		return true;
	}

	void MTLGSRender::prepare_draw_phase(bool first_subdraw_only)
	{

		frame_resources& frame = *m_frame_resources;
		auto& draw_call = m_ctx->register_state->current_draw_clause;
		rsx::rsx_state& state = *m_ctx->register_state;

		const rsx::flags32_t vertex_state_mask = rsx::vertex_base_changed | rsx::vertex_arrays_changed;

		m_profiler.start();

		// The staging of this clause runs here, before the draw opens its
		// pass, so the ring fills cannot force a tile store and reload in the
		// middle of a render pass.  The encode replays what this walk staged.
		m_prepared_staging.clear();
		m_prepared_fragment = {};

		// A host pointer that is not guest memory (the immediate element buffer)
		// has no guest range to resolve.
		const auto pre_invalidate = [&](const void* data, usz size)
		{
			if (!data || !size)
			{
				return;
			}

			const auto [guest_address, is_guest] = vm::try_get_addr(data);

			if (!is_guest || !guest_address)
			{
				return;
			}

			const u32 address = static_cast<u32>(guest_address);

			// A masked guest address can name a span that wraps the 32-bit window.
			// Clamp to the bytes that remain.
			// The guest window ends at 4 GiB, not at 0xFFFFFFFF, so the last
			// byte at 0xFFFFFFFF was excluded.
			const u64 length = std::min<u64>(size, 0x1'0000'0000ull - address);

			if (!length)
			{
				return;
			}

			m_frame_resources->textures.invalidate_range(m_frame_resources->recorder,
				utils::address_range32::start_length(address, static_cast<u32>(length)),
				rsx::invalidation_cause::read);
		};

		// The fragment ucode is a host pointer into the guest image, and the
		// encode's constant fill reads it.  The vertex
		// program's `data` is a host-side copy the core already made, so only the
		// fragment image is still a guest read here.
		pre_invalidate(m_ctx->program.fragment_program.get_data(), m_ctx->program.fragment_program.ucode_length);

		// A deferred transform-constant update is replayed from the FIFO source by
		// `execute_pipeline_dependencies`.  That replay runs in this pre-pass for a
		// multi-subdraw clause and in the hardware-instanced fill for a single one,
		// both with an encoder open, so the source span is resolved here first.
		if (draw_call.has_transform_constant_update())
		{
			draw_call.for_each_transform_constant_source([&](u32 source, u64 size)
			{
				const u32 address = RSX(m_ctx)->fifo_ctrl->translate_address(source);

				if (address == umax)
				{
					return;
				}

				const u64 length = std::min<u64>(size, 0x1'0000'0000ull - address);

				if (!length)
				{
					return;
				}

				m_frame_resources->textures.invalidate_range(m_frame_resources->recorder,
					utils::address_range32::start_length(address, static_cast<u32>(length)),
					rsx::invalidation_cause::read);
			});
		}

		// The fragment literal block is the same block for every subdraw of
		// the clause, and it is a CPU fill into the frame ring.  Staging it here
		// keeps the fill out of the open pass; the encode only reads the offset.
		{
			draw_parameters scratch{};
			usz count = 0;
			m_prepared_fragment.valid = stage_fragment_constants(&scratch, false, count);
			m_prepared_fragment.offset = scratch.fs_constants_offset;
			m_prepared_fragment.count = count;
		}

		// The vertex state of this subdraw.  The encode runs
		// the same update from the same registers.
		const auto update_layout = [&](rsx::flags32_t vertex_state)
		{
			if (vertex_state & rsx::vertex_arrays_changed)
			{
				RSX(m_ctx)->GRAPH_frontend().analyse_inputs_interleaved(frame.vertex_layout, m_ctx->program.vp_metadata);
			}
			else if (vertex_state & rsx::vertex_base_changed)
			{
				for (auto& info : frame.vertex_layout.interleaved_blocks)
				{
					info->vertex_range.second = 0;
					const u32 vertex_base_offset = state.vertex_data_base_offset();
					info->real_offset_address = rsx::get_address(m_ctx, rsx::get_vertex_offset_from_base(vertex_base_offset, info->base_offset), info->memory_location);
				}
			}
			else
			{
				for (auto& info : frame.vertex_layout.interleaved_blocks)
				{
					info->vertex_range.second = 0;
				}
			}
		};

		// Stage this subdraw's index array once, here, and cache the result
		// for the encode.  The guest indices are read and converted a single time
		// per draw; the encode replays the ring offset instead of converting them
		// again.  The bounds the visitor computes are still needed before the pass
		// opens, so this also resolves the vertex spans.
		const u32 index_generation = frame.constants.index_ring().generation();
		frame.prepared_inputs.clear();
		std::vector<index_conversion> index_conversions;

		const auto resolve_subdraw = [&](rsx::flags32_t dependencies)
		{
			if (!frame.vertex_layout.validate())
			{
				// Keep the cache index aligned with the subdraw's position; the
				// encode takes the same early return.
				frame.prepared_inputs.push_back({});
				m_prepared_staging.push_back({});
				return;
			}

			const auto command = RSX(m_ctx)->GRAPH_frontend().get_draw_command(state);

			std::visit([&](const auto& draw_command)
			{
				using command_type = std::decay_t<decltype(draw_command)>;

				if constexpr (std::is_same_v<command_type, rsx::draw_indexed_array_command>)
				{
					pre_invalidate(draw_command.raw_index_buffer.data(), draw_command.raw_index_buffer.size());
				}
			}, command);

			bool index_ring_dropped = false;
			vertex_input_state input = build_draw_command(index_ring_dropped, &index_conversions);
			input.ring_dropped = index_ring_dropped;
			frame.prepared_inputs.push_back(input);

			// This subdraw's vertex ring fill (and the transform-constant
			// block it depends on) runs now, with no encoder open.  A subdraw with
			// no vertices still pushes an empty entry so the encode's index stays
			// aligned.
			m_prepared_staging.push_back(input.vertex_draw_count ? stage_vertex_upload(input, dependencies) : vertex_upload{});

			if (input.vertex_draw_count == 0)
			{
				return;
			}

			// The vertex upload.  A converted strip already baked the base into
			// every index, so its minimum is the guest vertex the upload starts at;
			// adding the base again would move the window off the data.
			u32 vertex_base = input.min_index;
			const u32 vertex_count = (input.max_index - input.min_index) + 1;

			if (input.index_rebase && !input.converted_to_list)
			{
				vertex_base = rsx::get_index_from_base(vertex_base, state.vertex_data_base_index());
			}

			u32 resolved = 0;

			// The range is cached on the block (`calculate_required_range`), so the
			// pointer is non-const even though the walk only reads the result.
			for (rsx::interleaved_range_info* block : frame.vertex_layout.interleaved_blocks)
			{
				// Address 0 is a valid guest address, so it is not a "disabled"
				// sentinel: the encode's writer reads it too.
				if (!block->attribute_stride)
				{
					continue;
				}

				const auto range = block->calculate_required_range(vertex_base, vertex_count);

				if (!range.second)
				{
					continue;
				}

				const u64 first_byte = static_cast<u64>(range.first) * block->attribute_stride;
				const u64 copy_bytes = static_cast<u64>(range.second) * block->attribute_stride;
				const u64 start_address = static_cast<u64>(block->real_offset_address) + first_byte;

				if (start_address > 0xFFFFFFFFull)
				{
					continue;
				}

				const u32 address = static_cast<u32>(start_address);
				const u64 length = std::min<u64>(copy_bytes, 0x1'0000'0000ull - address);

				if (!length)
				{
					continue;
				}

				const utils::address_range32 span =
					utils::address_range32::start_length(address, static_cast<u32>(length));

				if (!span.valid())
				{
					continue;
				}

				m_frame_resources->textures.invalidate_range(m_frame_resources->recorder, span,
					rsx::invalidation_cause::read);

				++resolved;
			}

		};

		// A hardware-instanced draw encodes only subdraw 0, and a single-subdraw
		// clause has no later registers to walk, so the live state is resolved
		// directly and left untouched.
		if (!first_subdraw_only && draw_call.pass_count() > 1)
		{
			// Save the registers the dependency walk mutates.  `latch` is scratch:
			// the FIFO's next decode overwrites it before anything reads it.
			u32 saved_base_index = state.registers[NV4097_SET_VERTEX_DATA_BASE_INDEX];
			u32 saved_base_offset = state.registers[NV4097_SET_VERTEX_DATA_BASE_OFFSET];
			// Both are filled before they are read: every array offset below, and
			// the constant file only when the clause carried an update.  Leaving
			// them uninitialized avoids zeroing 8 KB per draw.
			std::array<u32, 16> saved_array_offsets;
			std::array<u32, 512 * 4> saved_constants;
			u32 saved_constant_load = state.registers[NV4097_SET_TRANSFORM_CONSTANT_LOAD];

			for (u32 index = 0; index < 16; ++index)
			{
				saved_array_offsets[index] = state.registers[NV4097_SET_VERTEX_DATA_ARRAY_OFFSET + index];
			}

			// The walk decodes a transform-constant update from guest memory into
			// the live file; the encode's first subdraw still needs the file the
			// clause started with.
			const bool saved_file = draw_call.has_transform_constant_update();

			if (saved_file)
			{
				std::copy_n(&state.transform_constants[0][0], saved_constants.size(), saved_constants.begin());
			}

			u32 sub_index = 0;

			for (;;)
			{
				const rsx::flags32_t dependencies = (sub_index == 0)
					? 0u
					: draw_call.execute_pipeline_dependencies(m_ctx);
				const rsx::flags32_t vertex_state = (sub_index == 0)
					? rsx::vertex_arrays_changed
					: (dependencies & vertex_state_mask);

				update_layout(vertex_state);
				resolve_subdraw(dependencies);

				++sub_index;

				if (!draw_call.next())
				{
					break;
				}
			}

			state.decode(NV4097_SET_VERTEX_DATA_BASE_INDEX, saved_base_index);
			state.decode(NV4097_SET_VERTEX_DATA_BASE_OFFSET, saved_base_offset);

			for (u32 index = 0; index < 16; ++index)
			{
				state.decode(NV4097_SET_VERTEX_DATA_ARRAY_OFFSET + index, saved_array_offsets[index]);
			}

			state.decode(NV4097_SET_TRANSFORM_CONSTANT_LOAD, saved_constant_load);

			if (saved_file)
			{
				std::copy_n(saved_constants.begin(), saved_constants.size(), &state.transform_constants[0][0]);
			}

			// The encode loop walks the clause from the first subdraw.
			draw_call.begin();
		}
		else
		{
			update_layout(rsx::vertex_arrays_changed);
			resolve_subdraw(0u);
		}

		// A ring growth starts a fresh buffer and leaves every earlier
		// offset naming the retired one.  The encode cannot replay a mixture of
		// generations, so the whole cache is discarded and re-staged there.
		const bool generation_held = frame.constants.index_ring().generation() == index_generation;

		// The GPU pre-pass that fills the ring runs while no render pass is
		// open.  A conversion that cannot be encoded discards the cache, so the
		// encode re-stages the same draws on the CPU instead of binding stale ring
		// bytes.
		if (generation_held && encode_index_conversions(index_conversions))
		{
			frame.prepared_generation = index_generation;
			frame.prepared_valid = true;
		}
		else
		{
			frame.prepared_inputs.clear();
			m_prepared_staging.clear();
			frame.prepared_valid = false;
		}

		m_ctx->stats.setup_time += m_profiler.duration();
	}

	bool MTLGSRender::end_draw()
	{

		// The core decoded the draw state, resolved the samplers and the programs,
		// and moved the pipeline bits into draw_state.dirty before this hook.  The
		// framebuffer is bound and a skipped draw never reaches here.
		if (!m_frame_resources)
		{
			return false;
		}

		// If begin_frame failed to recycle the slot (a lost device or a
		// present fence that never settled) the frame was never opened, and a
		// draw must not encode into command buffers that were not reset.
		if (!m_frame_open)
		{
			return false;
		}

		frame_resources& frame = *m_frame_resources;
		auto& draw_call = m_ctx->register_state->current_draw_clause;

		// A draw that can write depth invalidates the depth-input mirror.
		// The shared write serial only bumps once per framebuffer bind, so it
		// cannot serve as a depth generation.  Bump per depth-writing draw.
		if (m_ctx->draw_state.depth_stencil.depth_write_enabled)
		{
			if (mtl::surface* depth = frame.attachments.depth())
			{
				depth->note_depth_write();
			}
		}

		// end_draw owns the draw clause's state machine for this frame: every
		// range-relative query below (the pre-invalidation, the probe
		// diagnostics and emit_geometry) needs the clause begun first.  begin()
		// only resets the iterators; next()/end() still walk the ranges as before.
		draw_call.begin();

		// The core's bind_framebuffer fast path returns before calling
		// on_framebuffer_bound when the context and the config are unchanged, so a
		// blit into a bound target can leave `require_unresolve` set without the
		// bind hook observing it.  Test the flag at draw begin, before any pass
		// opens.  On the common path the barrier is a flag test.
		if (frame.attachments.valid())
		{
			for (u32 index = 0; index < frame.attachments.color_count(); ++index)
			{
				if (mtl::surface* color = frame.attachments.color(index))
				{
					color->write_barrier(frame.recorder);
				}
			}

			if (mtl::surface* depth = frame.attachments.depth())
			{
				depth->write_barrier(frame.recorder);
			}
		}

		// The recorder can have ended the encoder since the previous draw: an
		// upload, a resolve, a readback, a present, or a slot re-entry.  The cached
		// pointer is only valid while it still names the recorder's encoder.
		if (frame.encoder && static_cast<MTL4::CommandEncoder*>(frame.encoder) != frame.recorder.current_encoder())
		{
			frame.encoder = nullptr;
		}

		// The pre-pass below resolves every guest range the encode reads, so
		// nothing in this function needs the index/ucode pre-invalidation any more.
		// It runs before any pass this draw owns opens, and the texture cache
		// flushes a CPU-written section while the boundary is still clean.

		// The core's resolve_scissor already intersected the viewport, clamped to the
		// window and marked the invalid case.
		const areau scissor_region = scaled_scissor(m_ctx->draw_state.scissor, m_ctx->fb.layout,
			RSX(m_ctx)->resolution_scaling_config);


		// The programs of this draw.  The core resolved both, and the texture units
		// resolved before them.


		if (m_ctx->program.vertex_program.data.empty() || !m_ctx->program.fragment_program.ucode_length)
		{

			return false;
		}

		const surface_state surface = capture_surface_state(*m_ctx);
		pipeline_properties properties = capture_pipeline_properties(*m_ctx, surface, m_ctx->program.vertex_program);


		// The shader mode chooses how a first-use miss is covered.  The interpreter
		// renders the clause through the shared body while the real pipeline links;
		// `interpreter_only` never builds a real program at all
		//
		const shader_mode shadermode = g_cfg.video.shadermode.get();
		// The shared Shader Mode is the only switch.  `async_with_interpreter`
		// always covers its first-use miss with the interpreter; the Metal-only
		// "Interpreter Mode" setting that used to gate this duplicated it and is
		// gone.
		const bool interpreter_enabled =
			shadermode == shader_mode::interpreter_only ||
			shadermode == shader_mode::async_with_interpreter;
		const bool interpreter_only = shadermode == shader_mode::interpreter_only;


		interpreter_request interpreted_request;
		std::shared_ptr<const interpreter_pipeline> interpreted;

		const pipeline* program = nullptr;
		const vertex_program* compiled_vertex = nullptr;
		const fragment_program* compiled_fragment = nullptr;
		bool use_interpreter = false;

		// The real pipeline is resolved first.  The interpreter is a cover for a
		// real-pipeline miss, so a ready pipeline never pays for a request, a
		// cache probe, or a link.
		//
		// A first-use miss yields once while the registry links.  A real build is
		// synchronous only for the two non-async modes and the interpreter-only
		// fallback (which means the interpreter rejected the program or its link
		// failed).
		//
		// The interpreter does not emulate the depth range
		//, so a program that needs
		// it has no cover for an async first-use miss: the draw would yield and
		// drop a frame's worth of geometry.  Vulkan compiles those programs
		// synchronously for the same reason.
		// Depth-range emulation is no longer a reason to compile on the RSX
		// thread.  The interpreter refuses it, so an async miss skips the draw for
		// the frame or two the link takes, exactly as plain async does.
		const bool compile_async = shadermode != shader_mode::recompiler;

		// Metal has no depth-bounds pipeline field before GPU family Apple10, so
		// the fragment stage emulates the test there; from Apple10 the encoder has
		// the native setter and the emulation (and its depth mirror) is skipped
		// The sample mask has no native form at all and is always
		// emulated.  Both cost hidden-surface removal, so the draw's program key
		// carries a bit for each only when this draw needs it.  The copy is
		// the cache key; the shared guest program is left untouched.
		RSXFragmentProgram fragment_key = m_ctx->program.fragment_program;
		if (!m_device->f().native_depth_bounds &&
			m_ctx->draw_state.depth_stencil.depth_bounds_test_enabled && frame.attachments.has_depth())
		{
			// The emulated test reads the *stored* depth from the depth mirror,
			// so the draw needs a depth attachment to mirror.  With none the hardware
			// test leaves the coverage mask untouched, which is what happens here.
			fragment_key.ctrl |= RSX_SHADER_CONTROL_DEPTH_BOUNDS_EMULATION;

			// The mirror repeats the attachment's type and sample count, so a
			// multisampled depth buffer needs the multisampled declaration and the
			// per-sample fetch.  The promotion is the one the graph engine already
			// applies to the emulated depth compare; without it this variant would
			// declare a plain texture2D over a multisample image and read sample
			// zero for every fragment.
			if (frame.attachments.sample_count() > 1)
			{
				fragment_key.ctrl |= RSX_SHADER_CONTROL_ROP_MULTISAMPLED;
			}
		}
		// The guest bit can be set while the bound surface is still single-sample;
		// a mask write on a one-sample target has no effect but still forces the
		// shader variant and costs hidden-surface removal.
		if (m_ctx->draw_state.multisample.msaa_enabled &&
			m_ctx->fb.layout.aa_mode != rsx::surface_antialiasing::center_1_sample &&
			m_ctx->draw_state.multisample.sample_mask != 0xFFFF)
		{
			fragment_key.ctrl |= RSX_SHADER_CONTROL_SAMPLE_MASK_EMULATION;
		}

		// The hint returns the previously compiled fragment program without
		// comparing keys, and a draw-state group change does not clear it.  The
		// emulation bits are not part of the guest program, so a toggle between
		// draws has to invalidate it here or the old variant is reused.
		// The multisampled promotion is added here rather than by the core, so
		// it is part of what the hint must notice changing between draws.
		const u32 emulation_bits = fragment_key.ctrl &
			(RSX_SHADER_CONTROL_DEPTH_BOUNDS_EMULATION | RSX_SHADER_CONTROL_SAMPLE_MASK_EMULATION |
				RSX_SHADER_CONTROL_ROP_MULTISAMPLED);

		if (emulation_bits != m_last_emulation_bits)
		{
			m_ctx->program.cache_hint.invalidate(rsx::fragment_program_dirty);
			m_last_emulation_bits = emulation_bits;
		}

		const auto build_real = [&](bool allow_async)
		{
			const auto data = frame.programs.get_graphics_pipeline(
				&m_ctx->program.cache_hint,
				m_ctx->program.vertex_program,
				fragment_key,
				properties,
				allow_async,
				true,
				shader_context{m_device->compiler(), m_device->pipeline_task_options(), &frame.jobs,
					msl_entry_point, msl_entry_point, true, &m_device->lost_flag()});

			program = std::get<0>(data);
			compiled_vertex = std::get<1>(data);
			compiled_fragment = std::get<2>(data);

			// A miss is the compile the user is about to wait on, so the HUD hint is
			// raised here, exactly as the Vulkan path does it.
			if (frame.programs.check_cache_missed() && g_cfg.misc.show_shader_compilation_hint &&
				RSX(m_ctx)->overlay_manager())
			{
				rsx::overlays::show_shader_compile_notification();
			}
		};

		if (!interpreter_only)
		{
			build_real(compile_async);
		}

		// What the interpreter said about this request.  `pending` is the only
		// state interpreter-only mode may wait on; a refusal or a failed link is
		// what the synchronous real build covers.
		interpreter_status interpreter_state = interpreter_status::refused;
		pipeline_properties interpreter_properties = properties;

		if (interpreter_only || !program || !program->state)
		{
			// Only a miss reaches the interpreter.  `try_get` queues a first-use
			// library or link on the compiler and reports `pending` without
			// waiting, so the RSX thread never stalls here.
			if (interpreter_enabled &&
				frame.interpreter.build_request(*m_ctx, m_ctx->program.vertex_program, fragment_key,
					m_ctx->program.vp_metadata, m_ctx->program.fp_metadata, interpreted_request))
			{
				// The interpreter declares only the outputs it writes.  The real
				// pipeline still sees the unmodified mask, so the trim is a copy.
				for (u32 index = interpreted_request.output_count; index < interpreter_properties.write_mask.size(); ++index)
				{
					interpreter_properties.write_mask[index] = MTL::ColorWriteMaskNone;
				}

				interpreter_state = frame.interpreter.try_get(interpreted_request, interpreter_properties, interpreted);

			}
		}

		// The RSX thread never waits for an interpreter link.  A link that is
		// still in flight leaves `interpreted` null, and the miss is covered by the
		// asynchronous real compile that the cache miss already queued: the draw is
		// skipped for this frame and drawn once the link publishes.  The 16 ms
		// bound this replaces still stalled the FIFO reader at spawn, when every
		// draw of a heavy frame is a first-use miss.
		if (interpreter_only && !(program && program->state) && interpreter_state != interpreter_status::ready)
		{
			// Interpreter-only has no real pipeline to fall back to, so it
			// keeps its no-skip guarantee with the one synchronous build the mode
			// exists to avoid in the other modes.
			build_real(false);
		}

		// A program the interpreter refused must not be compiled on the RSX
		// thread.  The async job was already queued by the cache miss, so skip
		// this draw and let end()/begin() publish the link, which is plain
		// async's contract.  Interpreter-only keeps its no-skip guarantee below.
		if (!interpreter_only && interpreter_enabled && !interpreted && !(program && program->state))
		{
			mtl::stats::get().draws_skipped_compiling.fetch_add(1, std::memory_order_relaxed);
			switch_thread();
			return false;
		}

		if (interpreted && !(program && program->state))
		{
			use_interpreter = true;
		}
		else if (program && program->state)
		{
			// The real pipeline won.
		}
		else
		{


			// The host miss contract yields once; the link is on Metal's compiler
			// threads.  Do not drain here: the next end()/begin() publishes.
			mtl::stats::get().draws_skipped_compiling.fetch_add(1, std::memory_order_relaxed);
			switch_thread();
			return false;
		}

		// A transform-constant file is relocated against the compiled vertex
		// program.  Switching to the interpreter (or to a different compiled
		// program) invalidates that relocation, so the next upload is full.
		if (frame.interpreter_active != use_interpreter ||
			(!use_interpreter && frame.compiled_vertex != compiled_vertex))
		{
			frame.transform_constants_valid = false;
		}

		// The interpreter and the recompiler read the same ABI blocks,
		// but a toggle is the one point where the latch keys are not obviously
		// comparable, so the next draw refills them.
		if (frame.interpreter_active != use_interpreter)
		{
			frame.vertex_context_valid = false;
			frame.fragment_context_valid = false;
			frame.sampler_info_valid = false;
			frame.stipple_valid = false;
		}

		// The fragment constants are relocated against the compiled fragment
		// program for the same reason.
		if (frame.interpreter_active != use_interpreter ||
			(!use_interpreter && frame.compiled_fragment != compiled_fragment))
		{
			frame.fragment_constants_valid = false;
		}

		frame.interpreter_active = use_interpreter;


		if (use_interpreter)
		{
			frame.compiled_vertex = nullptr;
			frame.compiled_fragment = nullptr;
			frame.interpreter_mapping = interpreted->mapping;
			frame.interpreter_output_count = interpreted->output_count;
			frame.interpreter_texture_count = 0;
			for (u32 unit = 0; unit < rsx::limits::fragment_textures_count; ++unit)
			{
				if (m_ctx->program.fp_metadata.referenced_textures_mask & (1u << unit))
				{
					frame.interpreter_texture_count = unit + 1;
				}
			}

			// The instruction blocks of this clause.  A block is 16 header bytes
			// followed by the guest ucode; the header carries the guest addresses
			// and the per-clause state the body switches on
			//
			byte_ring& ring = frame.constants.instruction_ring();

			interpreter_block_key vertex_key;
			vertex_key.ucode_hash = m_ctx->program.vp_metadata.ucode_hash;
			vertex_key.ucode_fingerprint = m_ctx->program.vp_metadata.ucode_fingerprint;
			vertex_key.ucode_length = m_ctx->program.vp_metadata.ucode_length;
			vertex_key.param0 = m_ctx->program.vertex_program.base_address;
			vertex_key.param1 = m_ctx->program.vertex_program.entry;
			vertex_key.param2 = m_ctx->program.vertex_program.output_mask;
			vertex_key.param3 = m_ctx->register_state->two_side_light_en() ? 1u : 0u;

			// The block a program resolves to is stable within a frame,
			// so a repeated draw skips the hashed lookup.  The latch is reset at
			// begin_frame with the per-frame ring.
			if (frame.interpreter_vertex_key == vertex_key && frame.interpreter_vertex_address)
			{
				frame.interpreter_vertex_instructions = frame.interpreter_vertex_address;
			}
			else if (auto found = frame.interpreter_vertex_blocks.find(vertex_key); found != frame.interpreter_vertex_blocks.end())
			{
				frame.interpreter_vertex_instructions = found->second;
				frame.interpreter_vertex_key = vertex_key;
				frame.interpreter_vertex_address = frame.interpreter_vertex_instructions;
			}
			else
			{
				const u64 block_size = 16 + m_ctx->program.vp_metadata.ucode_length;
				u32 offset = 0;
				void* block = ring.alloc(block_size, offset, 256);

				if (!block)
				{
					note_draw_dropped("interpreter-vertex");
					rsx_log.error("Metal: interpreter vertex instruction ring exhausted");
					return false;
				}

				u32* header = static_cast<u32*>(block);
				header[0] = m_ctx->program.vertex_program.base_address;
				header[1] = m_ctx->program.vertex_program.entry;
				header[2] = m_ctx->program.vertex_program.output_mask;
				header[3] = m_ctx->register_state->two_side_light_en() ? 1u : 0u;
				std::memcpy(static_cast<std::byte*>(block) + 16, m_ctx->program.vertex_program.data.data(), m_ctx->program.vp_metadata.ucode_length);

				frame.interpreter_vertex_instructions = ring.address_of(offset);
				frame.interpreter_vertex_blocks.emplace(vertex_key, frame.interpreter_vertex_instructions);
				frame.interpreter_vertex_key = vertex_key;
				frame.interpreter_vertex_address = frame.interpreter_vertex_instructions;
			}

			// The body switches sampling on the resident mask, so it is part of
			// the block and of the key that selects it.
			u32 resident = 0;

			for (u32 unit = 0; unit < 16; ++unit)
			{
				if ((m_ctx->program.fp_metadata.referenced_textures_mask & (1u << unit)) &&
					frame.fragment_textures[unit].texture._impl)
				{
					resident |= 1u << unit;
				}
			}

			interpreter_block_key fragment_key;
			fragment_key.ucode_hash = m_ctx->program.fp_metadata.ucode_hash;
			fragment_key.ucode_fingerprint = m_ctx->program.fp_metadata.ucode_fingerprint;
			fragment_key.ucode_length = m_ctx->program.fp_metadata.program_ucode_length;
			fragment_key.param0 = m_ctx->register_state->shader_control();
			fragment_key.param1 = m_ctx->program.fragment_program.texture_state.texture_dimensions;
			fragment_key.param2 = resident;

			if (frame.interpreter_fragment_key == fragment_key && frame.interpreter_fragment_address)
			{
				frame.interpreter_fragment_instructions = frame.interpreter_fragment_address;
			}
			else if (auto found = frame.interpreter_fragment_blocks.find(fragment_key); found != frame.interpreter_fragment_blocks.end())
			{
				frame.interpreter_fragment_instructions = found->second;
				frame.interpreter_fragment_key = fragment_key;
				frame.interpreter_fragment_address = frame.interpreter_fragment_instructions;
			}
			else
			{
				// The ucode is copied once, and every step after that reads the
				// copy.  Hashing the live guest image and then copying it read the same
				// bytes twice, so a guest write between the two staged a block the key
				// did not describe, and the draw was dropped until the cache
				// re-prefetched.
				const auto& fragment = m_ctx->program.fragment_program;

				const u64 block_size = 16 + m_ctx->program.fp_metadata.program_ucode_length;
				u32 offset = 0;
				void* block = ring.alloc(block_size, offset, 256);

				if (!block)
				{
					note_draw_dropped("interpreter-fragment");
					rsx_log.error("Metal: interpreter fragment instruction ring exhausted");
					return false;
				}

				auto* image = static_cast<std::byte*>(block) + 16;
				std::memcpy(image, fragment.get_data(), m_ctx->program.fp_metadata.program_ucode_length);

				// The identity of the staged copy.  Both halves of the 128-bit key are
				// checked: a rewrite that preserves the weak rotation-sum still changes
				// the fingerprint.  A mismatch means the guest rewrote the program
				// after the cache measured it, so the block is described by the copy's
				// own metadata instead of the stale key.
				u32 staged_length = m_ctx->program.fp_metadata.program_ucode_length;
				usz staged_hash = program_hash_util::fragment_program_utils::get_fragment_program_ucode_hash(image, staged_length);
				usz staged_fingerprint = program_hash_util::ucode_fingerprint(image, staged_length);

				if (staged_hash != m_ctx->program.fp_metadata.ucode_hash ||
					staged_fingerprint != m_ctx->program.fp_metadata.ucode_fingerprint)
				{

					const auto staged = program_hash_util::fragment_program_utils::analyse_fragment_program(image);

					if (staged.program_ucode_length > block_size - 16)
					{
						// The rewrite is longer than the block the ring reserved.
						note_draw_dropped("interpreter-fragment-mutated");
						frame.interpreter_active = false;
						return false;
					}

					staged_length = staged.program_ucode_length;
					staged_hash = staged.ucode_hash;
					staged_fingerprint = staged.ucode_fingerprint;

					fragment_key.ucode_hash = staged_hash;
					fragment_key.ucode_fingerprint = staged_fingerprint;
					fragment_key.ucode_length = staged_length;
				}

				u32* header = static_cast<u32*>(block);
				header[0] = m_ctx->register_state->shader_control();
				header[1] = fragment.texture_state.texture_dimensions;
				header[2] = resident;
				header[3] = staged_length / 16;

				frame.interpreter_fragment_instructions = ring.address_of(offset);
				frame.interpreter_fragment_blocks.emplace(fragment_key, frame.interpreter_fragment_instructions);
				frame.interpreter_fragment_key = fragment_key;
				frame.interpreter_fragment_address = frame.interpreter_fragment_instructions;
			}
		}
		else
		{
			frame.compiled_vertex = compiled_vertex;
			frame.compiled_fragment = compiled_fragment;
		}


		// A draw cannot sample an attachment the open encoder is still rendering.
		// Metal has no feedback primitive and a stage barrier cannot make tile memory
		// samplable, so the encoder closes first.  The store plus the recorder's
		// boundary barrier then make the stored image legal input to the fresh pass
		// The same-clause copy covers the case where the cache already
		// resolved the unit to a temporary: that copy closed the encoder itself.
		const auto samples_open_pass = [&]() -> bool
		{
			// The attachment set the layout describes is the one the draw is
			// about to bind, even when the cache has not materialised a surface for
			// it yet.  Test the sampled guest range against those addresses as well,
			// so a target that appears only at bind time cannot be sampled inside
			// the pass.
			const auto layout_conflict = [&](const utils::address_range32& range)
			{
				if (!range.valid())
				{
					return false;
				}

				for (u32 index = 0; index < rsx::limits::color_buffers_count; ++index)
				{
					if (!m_ctx->fb.layout.color_addresses[index] || !m_ctx->fb.layout.actual_color_pitch[index])
					{
						continue;
					}

					const auto target = utils::address_range32::start_length(m_ctx->fb.layout.color_addresses[index],
						m_ctx->fb.layout.actual_color_pitch[index] * m_ctx->fb.layout.height);

					if (range.overlaps(target))
					{
						return true;
					}
				}

				if (m_ctx->fb.layout.zeta_address && m_ctx->fb.layout.actual_zeta_pitch)
				{
					const auto target = utils::address_range32::start_length(m_ctx->fb.layout.zeta_address,
						m_ctx->fb.layout.actual_zeta_pitch * m_ctx->fb.layout.height);

					if (range.overlaps(target))
					{
						return true;
					}
				}

				return false;
			};

			const auto conflicts = [&](MTL::ResourceID resource, const utils::address_range32& range)
			{
				if (layout_conflict(range))
				{
					return true;
				}
				for (u32 index = 0; index < frame.attachments.color_count(); ++index)
				{
					mtl::surface* color = frame.attachments.color(index);

					if (!color)
					{
						continue;
					}

					if (color->resource_id()._impl == resource._impl ||
						(range.valid() && range.overlaps(color->get_memory_range())))
					{
						return true;
					}
				}

				if (mtl::surface* depth = frame.attachments.depth())
				{
					if (depth->resource_id()._impl == resource._impl ||
						(range.valid() && range.overlaps(depth->get_memory_range())))
					{
						return true;
					}
				}

				return false;
			};

			for (u32 referenced = m_ctx->program.fp_metadata.referenced_textures_mask, i = 0; referenced; referenced >>= 1, ++i)
			{
				if ((referenced & 1) && frame.fragment_textures[i].texture._impl &&
					conflicts(frame.fragment_textures[i].texture,
						sampled_guest_range(m_ctx, m_ctx->register_state->fragment_textures[i])))
				{
					return true;
				}
			}

			for (u32 referenced = m_ctx->program.vp_metadata.referenced_textures_mask, i = 0; referenced; referenced >>= 1, ++i)
			{
				if ((referenced & 1) && frame.vertex_textures[i].texture._impl &&
					conflicts(frame.vertex_textures[i].texture,
						sampled_guest_range(m_ctx, m_ctx->register_state->vertex_textures[i])))
				{
					return true;
				}
			}

			return false;
		};

		// Resolve every guest range the encode will read, before the first
		// encoder opens.  The pre-pass walks the clause's dependencies with no
		// copies, so the reads inside the pass cannot fault.  A
		// hardware-instanced draw resolves only its first subdraw.
		prepare_draw_phase(draw_call.is_trivial_instanced_draw && m_config.supports_hw_instanced_rendering);

		// A copy or upload during texture resolution can have ended the encoder
		// since the top of this function; the pointer is only valid while the
		// recorder still owns it.  A copy, upload, readback, framebuffer change or a
		// re-entered slot closes the encoder behind this pointer, so the recorder is
		// the authority.  The depth mirror above is one such close: it runs in
		// its own encoder.  The pre-pass can fault too, so the check runs after
		// it.
		if (frame.encoder &&
			static_cast<MTL4::CommandEncoder*>(frame.encoder) != frame.recorder.current_encoder())
		{
			frame.encoder = nullptr;
		}

		// The emulated depth compare and the emulated depth-bounds test both
		// read the depth surface, which this pass also holds as its depth
		// attachment.  A pass that never stores depth can bind that attachment
		// as the sampled image; once the pass writes, the stored value moves
		// under the shader and the surface is copied to a mirror in its own
		// encoder instead.  The bounds test compares that stored value, not the
		// fragment's own depth.
		//
		// The copy runs before this draw's pass opens and is keyed on the
		// pass, so a depth-writing draw inside a pass does not split it again.  A
		// copy on a draw that could have joined the open pass closes that pass and
		// makes this draw open the next one, which is why the target serial is the
		// next pass in that case.
		frame.depth_input = {};
		frame.depth_input_direct = false;
		if (((m_ctx->program.fragment_program.ctrl & RSX_SHADER_CONTROL_EMULATE_DEPTH_COMPARE) ||
			(m_ctx->draw_state.depth_stencil.depth_bounds_test_enabled && !m_device->f().native_depth_bounds)) &&
			frame.attachments.has_depth())
		{
			mtl::surface* depth_surface = frame.attachments.depth();
			const u32 current_pass = frame.recorder.pass_serial();
			const bool encoder_owned =
				frame.encoder && static_cast<MTL4::CommandEncoder*>(frame.encoder) == frame.recorder.current_encoder();
			const bool candidate_join = encoder_owned && frame.attachments.can_absorb() && !samples_open_pass();

			// The pass this draw lands in: the open one when it can absorb it,
			// otherwise the one the draw opens.
			const u32 target_pass = candidate_join ? current_pass : current_pass + 1;

			// A pass that has not stored depth keeps the attachment itself as the
			// sampled image.  Its value stays put for as long as the pass does not
			// write, so the read needs no copy and costs no pass split.
			const auto force_depth_mirror = []()
			{
				return false;
			};

			if (!force_depth_mirror() &&
				!m_ctx->draw_state.depth_stencil.depth_write_enabled &&
				!depth_surface->depth_written_in_pass(target_pass))
			{
				// Memory equals the tile only while the pass loaded depth and
				// nothing cleared it in the tile: draws open with mask 0 and
				// clears close their own pass, so this holds for a pass this
				// draw opened as well as one it joined.
				AUDIT(frame.attachments.depth_load_action() == MTL::LoadAction::LoadActionLoad,
					"direct depth read in a pass that cleared depth");
				// The read is a `texelFetch`, so no sampler is needed.  Requiring
				// one could leave slot 50 unbound while the shader still emitted the
				// fetch, which reads unit 0 or zero.
				MTL::SamplerState* sampler = frame.samplers.get(stencil_mirror_sampler());
				frame.depth_input = { depth_surface->resource_id(), sampler ? sampler->gpuResourceID() : MTL::ResourceID{} };
				frame.depth_input_direct = true;
			}
			else
			{
				const bool will_copy = !depth_surface->depth_mirror_is_current() &&
					!(depth_surface->depth_mirror_pass() == current_pass && depth_surface->depth_mirror_ready());
				// A copy closes the current encoder, so the pass that follows is
				// the next serial; a draw that joins the open pass keeps the
				// current one.
				const u32 mirror_pass = (candidate_join && !will_copy) ? current_pass : current_pass + 1;

				const MTL::ResourceID mirror = depth_surface->mirror_depth(frame.recorder, mirror_pass);

				if (mirror._impl)
				{
					MTL::SamplerState* sampler = frame.samplers.get(stencil_mirror_sampler());
					frame.depth_input = { mirror, sampler ? sampler->gpuResourceID() : MTL::ResourceID{} };
				}

				// The copy ran in its own encoder, so the open pass (if any) is gone.
				if (frame.encoder &&
					static_cast<MTL4::CommandEncoder*>(frame.encoder) != frame.recorder.current_encoder())
				{
					frame.encoder = nullptr;
				}
			}
		}

		pass_graph::batch_key policy;
		policy.encoder_open = frame.encoder != nullptr;
		policy.recorder_owns_encoder = policy.encoder_open;
		policy.pass_key_matches = policy.encoder_open && frame.attachments.can_absorb();
		policy.samples_attachment = policy.encoder_open && samples_open_pass();

		// The split above only runs for an open encoder, but the contract it
		// enforces applies to the pass this draw is about to open as well.  The
		// shared cache copies a feedback read, so audit builds assert that no
		// referenced unit is one of the draw's own attachments.
		if (!policy.encoder_open)
		{
			AUDIT(!samples_open_pass(), "a draw samples one of its own attachments");
		}

		if (policy.samples_attachment)
		{
			frame.encoder = nullptr;
			policy.encoder_open = false;
			frame.recorder.close_encoder();
		}

		MTL4::RenderCommandEncoder* encoder = nullptr;

		if (policy.absorbs())
		{
			encoder = frame.encoder;
		}
		else
		{
			encoder = frame.attachments.open_pass(frame.recorder, 0, surface);

			if (!encoder)
			{

				// Returning false runs the NOP draw and the shared bookkeeping
				//
				return false;
			}

			frame.encoder = encoder;

			// A new encoder starts from the default state and a null
			// argument table, so the latches must not claim otherwise even if the
			// driver reuses the previous encoder's address.
			frame.state_encoder = nullptr;
			frame.table_encoder = nullptr;
			frame.last_vertex_table = nullptr;
			frame.last_fragment_table = nullptr;


			// The hazard notes describe a pass, not a draw.  Within one encoder the
			// only writes are attachment writes, ordered by the hardware's defined
			// raster order, and a sampled attachment is copied before the pass opens.
			// So the notes are recorded once per pass, and the recorder's boundary
			// barrier orders the few pass transitions.
			record_pass_hazards(true);
		}

		// The pass serial is only final here: a draw that opened a pass above
		// moved it.  A later draw of this pass must not read the attachment
		// directly once this one has written depth into the tile.
		if (m_ctx->draw_state.depth_stencil.depth_write_enabled)
		{
			if (mtl::surface* depth = frame.attachments.depth())
			{
				depth->note_depth_write_in_pass(frame.recorder.pass_serial());
			}
		}


		// The mirror copy ran in the encoder that open_pass closed, so the pass reads
		// the mirror across a queue-scope edge.  An attachment read has no copy in
		// front of it and needs no such edge.
		if (frame.depth_input.texture._impl && !frame.depth_input_direct)
		{
			emit_queue_barrier(encoder, barrier_spec{ MTL::StageBlit, MTL::StageFragment, MTL4::VisibilityOptionDevice, true });
		}

		MTL::RenderPipelineState* const pipeline = use_interpreter ? interpreted->state : program->state;

		// A draw that joins the open pass re-applies only the state the
		// previous draw did not already leave on this encoder.
		const bool fresh_encoder = (encoder != frame.state_encoder);

		if (fresh_encoder || frame.last_pipeline != pipeline)
		{
			encoder->setRenderPipelineState(pipeline);
			frame.last_pipeline = pipeline;

			// An MTL4 encoder holds no reference to the pipeline it is set
			// to, and the cache that owns this state may evict or replace it while
			// this frame's command buffers are still recorded.  The slot retains it
			// until its last commit completes.
			frame.recorder.retain_pipeline(pipeline);
		}

		auto encoder_state = capture_encoder_state(*m_ctx, !!(m_ctx->program.fragment_program.ctrl & RSX_SHADER_CONTROL_EMULATE_DEPTH_RANGE), &RSX(m_ctx)->resolution_scaling_config);

		// A framebufferless draw has no depth buffer, so there is nothing to test:
		// the fragment passes, which is what a backend whose pass has no depth
		// attachment does implicitly.  The scratch attachment holds undefined
		// content, so leaving the guest's compare (and bounds) in place would reject
		// fragments at random and the occlusion count — the only effect of such a
		// draw — would be wrong.
		if (frame.attachments.empty_pass())
		{
			encoder_state.depth_stencil = {};
			encoder_state.depth_bounds_min = 0.0f;
			encoder_state.depth_bounds_max = 1.0f;
		}

		MTL::ScissorRect scissor = build_scissor_rect(scissor_region.x1, scissor_region.y1, scissor_region.x1 + scissor_region.width(), scissor_region.y1 + scissor_region.height(), encoder_state.raster_width, encoder_state.raster_height);
		apply_encoder_state(encoder, encoder_state, scissor, frame.depth_cache,
			m_device->f().native_depth_bounds,
			fresh_encoder ? nullptr : &frame.last_encoder_state,
			fresh_encoder ? nullptr : &frame.last_scissor);

		frame.state_encoder = encoder;
		frame.last_encoder_state = encoder_state;
		frame.last_scissor = scissor;


		// The subdraw loop stages and encodes each subdraw inside this pass.
		// Every guest range it reads was resolved by the pre-pass above, so the
		// encoder cannot be ended from under it.  A defensive check in
		// emit_geometry drops a subdraw if one ever is.


		// The indexed-constant tables of a hardware-instanced draw.  The shared
		// helper replays the clause, so it runs before the subdraw loop
		//
		frame.draw_dropped = false;

		if (m_ctx->program.vertex_program.ctrl & RSX_SHADER_CONTROL_INSTANCED_CONSTANTS)
		{
			// The filler replays every subdraw to build the indexed tables, and
			// that replay leaves the base/array offsets and the transform-constant
			// file at the last subdraw.  The instanced draw encodes subdraw 0 from
			// the clause-start state, so save that state and restore it after.
			rsx::rsx_state& state = *m_ctx->register_state;
			const bool restore_constant_file = draw_call.has_transform_constant_update();
			const u32 saved_base_index = state.registers[NV4097_SET_VERTEX_DATA_BASE_INDEX];
			const u32 saved_base_offset = state.registers[NV4097_SET_VERTEX_DATA_BASE_OFFSET];
			const u32 saved_constant_load = state.registers[NV4097_SET_TRANSFORM_CONSTANT_LOAD];
			// Both are filled before they are read: every array offset below, and
			// the constant file only when the clause carried an update.  Leaving
			// them uninitialized avoids zeroing 8 KB per draw.
			std::array<u32, 16> saved_array_offsets;
			std::array<u32, 512 * 4> saved_constants;

			for (u32 index = 0; index < 16; ++index)
			{
				saved_array_offsets[index] = state.registers[NV4097_SET_VERTEX_DATA_ARRAY_OFFSET + index];
			}

			if (restore_constant_file)
			{
				std::copy_n(&state.transform_constants[0][0], saved_constants.size(), saved_constants.begin());
			}

			// The shared filler writes through whatever the callback returns,
			// so a failed allocation must still hand it `size` writable bytes.
			// The write goes to a scratch block and the draw is dropped below.
			thread_local std::vector<std::byte> lookup_scratch;
			thread_local std::vector<std::byte> constants_scratch;

			rsx::io_buffer lookup([&](usz size) -> std::tuple<void*, usz>
			{
				s32* block = frame.constants.alloc_instancing_lookup(static_cast<u32>(size / sizeof(s32)));

				if (!block)
				{
					note_draw_dropped("instancing");
					frame.draw_dropped = true;
					lookup_scratch.resize(size);
					return { lookup_scratch.data(), size };
				}

				frame.instancing_lookup = frame.constants.instancing_lookup_address();
				return { block, size };
			});

			rsx::io_buffer constants([&](usz size) -> std::tuple<void*, usz>
			{
				vec4_block* block = frame.constants.alloc_instancing_constants(static_cast<u32>(size / sizeof(vec4_block)));

				if (!block)
				{
					note_draw_dropped("instancing");
					frame.draw_dropped = true;
					constants_scratch.resize(size);
					return { constants_scratch.data(), size };
				}

				frame.instancing_constants = frame.constants.instancing_constants_address();
				return { block, size };
			});

			// A null program asks for a full re-upload, which is always correct
			// The compiled program supplies the
			// relocation table, so the instance tables stride like the shader
			//
			RSX(m_ctx)->GRAPH_frontend().fill_constants_instancing_buffer(lookup, constants, frame.compiled_vertex);

			state.decode(NV4097_SET_VERTEX_DATA_BASE_INDEX, saved_base_index);
			state.decode(NV4097_SET_VERTEX_DATA_BASE_OFFSET, saved_base_offset);
			state.decode(NV4097_SET_TRANSFORM_CONSTANT_LOAD, saved_constant_load);

			for (u32 index = 0; index < 16; ++index)
			{
				state.decode(NV4097_SET_VERTEX_DATA_ARRAY_OFFSET + index, saved_array_offsets[index]);
			}

			if (restore_constant_file)
			{
				std::copy_n(saved_constants.begin(), saved_constants.size(), &state.transform_constants[0][0]);
			}

			if (frame.draw_dropped)
			{
				// Nothing encodes the missing tables; the scratch write is discarded.
				return false;
			}

			// The filler consumed the clause; the encode loop starts at subdraw 0.
			draw_call.begin();
		}
		else
		{
			frame.instancing_lookup = 0;
			frame.instancing_constants = 0;
		}


		// One loop.  emit_geometry runs this subdraw's pipeline dependencies,
		// stages its index array and vertex stream, binds and draws, all inside
		// the pass.  A clause with no vertex inputs consumes its remaining
		// dependencies itself and drops the subdraws.
		//
		// The counter is process-wide, so the audit compares against the value
		// this draw started with.  A reset would hide the history the overlay
		// reports.
		const u64 restarts_before = mtl::stats::get().pass_restarts.load(std::memory_order_relaxed);

		u32 sub_index = 0;
		do
		{
			emit_geometry(sub_index++);

			if (draw_call.is_trivial_instanced_draw && m_config.supports_hw_instanced_rendering)
			{
				draw_call.end();
			}
		}
		while (draw_call.next());

		// The pre-pass resolved every guest range, so nothing inside the pass can
		// have ended the encoder and forced a restart.  A non-zero delta means a
		// range was missed.
		AUDIT(mtl::stats::get().pass_restarts.load(std::memory_order_relaxed) == restarts_before,
			"a guest read ended the open pass; the pre-pass missed a range");

		// The post-draw instruments (tape, pixel probes, the first-draw dumps) read
		// the attachment after the draw, so they need the pass closed.  They are the
		// only post-draw reason to end a pass: every other draw leaves the encoder
		// open for the next one, which is where the pass count collapses.
		constexpr bool close_for_diagnostics = false;

		if (close_for_diagnostics)
		{
			frame.encoder = nullptr;
			frame.recorder.close_encoder();
		}


		// The draw wrote the attachments, so the surfaces now hold the newest pixels
		// for their guest ranges.  A later sample resolves to them only if the store
		// says so: its write tag is what wins the tie against a cached copy
		//
		frame.cache.on_write(m_ctx->fb.layout.color_write_enabled, m_ctx->fb.layout.zeta_write_enabled);

		return true;
	}
}

#endif // RSX_ENABLE_METAL4
