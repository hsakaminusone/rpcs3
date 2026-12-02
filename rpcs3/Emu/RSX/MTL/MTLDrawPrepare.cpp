// The prepare half of the Metal 4 draw path: end_draw and the per-draw
// prepare it owns — the F6 pre-invalidation of every guest range the draw
// reads, the pipeline key, the draw census and the patch probes.
//
// Split out of MTLDraw.cpp so the prepare phase and the encoder share no
// translation unit: the guest reads here run before a pass opens, and the
// code that opens one cannot silently grow another read.

// The draw path of the Metal 4 backend: the per-draw encode loop (end_draw) and
// the geometry expansion (emit_geometry), with the diagnostic machinery they
// carry.  Split out of MTLGSRender.cpp: the renderer shell there owns the
// device, the frame lifecycle and the context callbacks, and the draw path is
// the one place that touches the guest command stream, so the two halves are
// separate translation units.
//
// The window-scoped diagnostic state the frame lifecycle also resets lives in
// MTLWindowDiagnostics.h; the budgets this file fills are cleared from there.

// metal-cpp must be reached before GSRender.h: gcm_enums.h:1183 has
// `using namespace gcm`, which makes Objective-C's `Method` ambiguous in a TU
// that reaches metal-cpp afterwards.
#include "MTLDevice.h"

#include "MTLGSRender.h"

#include "MTLCapture.h"
#include "MTLDiagnosticState.h"
#include "MTLFlushQueue.h"
#include "MTLWindowDiagnostics.h"
#include "MTLDrawSubmission.h"
#include "MTLFrameCapture.h"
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
#include "MTLInstrumentation.h"
#include "MTLPassPolicy.h"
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

// The two media-capture triggers are owned by the Qt side and the shared report
// path (RSXThread.cpp:43, VKPresent.cpp:16).
extern atomic_t<bool> g_user_asked_for_screenshot;
extern atomic_t<recording_mode> g_recording_mode;


namespace mtl
{
	// The capture unit owns the tape and the window; the draw path addresses
	// them by their unqualified names, so both halves use one ring.
	using namespace mtl::capture;

	namespace
	{
		// EXCISE-BEGIN only-draw-probe
		// TODO(excise): level 5; MTL_PROBE_ONLY_DRAW=<n> or <lo>-<hi>.  Every other
		// draw is counted and dropped before it reaches the encoder, so the target
		// after the run holds exactly the named draws' contribution.  The draw id is
		// the '<n>' of 'draw <n>' in the log, which is also the halo the per-draw
		// records and the pixel probe carry, so a bisect is one binary search by
		// hand.  Reads the environment once; the run that sets it is not a shipping
		// frame.
		struct diagnostic_only_draw_range { bool set = false; u32 lo = 0; u32 hi = ~0u; };
		diagnostic_only_draw_range diagnostic_only_draw()
		{
			static const diagnostic_only_draw_range range = [] {
				diagnostic_only_draw_range result{};
				const char* value = std::getenv("MTL_PROBE_ONLY_DRAW");

				if (value && *value && *value != '0')
				{
					unsigned lo = 0, hi = ~0u;

					if (std::sscanf(value, "%u-%u", &lo, &hi) == 2)
					{
						result.set = true;
						result.lo = lo;
						result.hi = hi;
					}
					else if (std::sscanf(value, "%u", &lo) == 1)
					{
						result.set = true;
						result.lo = lo;
						result.hi = lo;
					}
				}

				return result;
			}();

			return range;
		}
		// EXCISE-END only-draw-probe
		// EXCISE-BEGIN skip-fragment-program
		// TODO(excise): level 5; MTL_PROBE_SKIP_FP=<id>[,<id>...].  The named
		// fragment programs are not encoded: every surface after them keeps the
		// previous pass's output, so the flip still presents a whole image and the
		// window stays usable while one post pass is subtracted.  The draw is
		// dropped before the per-draw record, so a manifest of that frame does not
		// list it.  Default off; the run that sets it is not a shipping frame.
		bool diagnostic_skip_fragment_program(u32 fp_id)
		{
			static const std::vector<u32> ids = [] {
				std::vector<u32> result;
				const char* value = std::getenv("MTL_PROBE_SKIP_FP");

				if (!value || !*value)
				{
					return result;
				}

				const char* cursor = value;

				while (*cursor)
				{
					char* next = nullptr;
					const unsigned long id = std::strtoul(cursor, &next, 10);

					if (next == cursor)
					{
						break;
					}

					if (id)
					{
						result.push_back(static_cast<u32>(id));
					}

					cursor = next;

					if (*cursor == ',')
					{
						++cursor;
					}
				}

				return result;
			}();

			return std::find(ids.begin(), ids.end(), fp_id) != ids.end();
		}
		// EXCISE-END skip-fragment-program
		// TODO(excise): whole-unit; level 5; a field-wise hash of the state the pipeline key
		// carries.  Hashing the struct bytes would read the padding the enums
		// leave behind, and the record exists to be compared across frames.
		u32 hash_blend_state(const blend_state& state)
		{
			u32 hash = 2166136261u;
			const auto mix = [&hash](u32 value) { hash = (hash ^ value) * 16777619u; };

			mix(state.enable_mask);
			mix(static_cast<u32>(state.source_rgb));
			mix(static_cast<u32>(state.source_a));
			mix(static_cast<u32>(state.destination_rgb));
			mix(static_cast<u32>(state.destination_a));
			mix(static_cast<u32>(state.equation_rgb));
			mix(static_cast<u32>(state.equation_a));
			mix(state.alpha_test_enabled ? 1u : 0u);
			mix(static_cast<u32>(state.alpha_func));
			mix(std::bit_cast<u32>(state.alpha_ref));
			mix(state.logic_op_enabled ? 1u : 0u);
			mix(static_cast<u32>(state.logic_operation));
			mix(static_cast<u32>(state.shade_mode));
			return hash;
		}
		// TODO(excise): whole-unit; level 2; only the capture's raster hash reads it.
		u32 hash_raster_state(const raster_state& state)
		{
			u32 hash = 2166136261u;
			const auto mix = [&hash](u32 value) { hash = (hash ^ value) * 16777619u; };

			mix(static_cast<u32>(state.cull_face));
			mix(state.cull_enabled ? 1u : 0u);
			mix(static_cast<u32>(state.front_face));
			mix(static_cast<u32>(state.front_polygon_mode));
			mix(static_cast<u32>(state.back_polygon_mode));
			mix(state.poly_offset_fill ? 1u : 0u);
			mix(std::bit_cast<u32>(state.clip_min));
			mix(std::bit_cast<u32>(state.clip_max));
			mix(std::bit_cast<u32>(state.point_size));
			mix(std::bit_cast<u32>(state.line_width));
			mix(state.line_smooth ? 1u : 0u);
			mix(state.stipple_enabled ? 1u : 0u);
			mix(state.user_clip_control);

			for (u32 word : state.stipple_pattern)
			{
				mix(word);
			}

			return hash;
		}

		#if MTL_DEBUG_LOGS
		// The frame counter the capture window uses.  It advances in open_frame(),
		// the one place every draw frame is opened, so a window covers complete
		// frames rather than an arbitrary run of draws.
		// The window state lives in MTLCapture.cpp so the present path reads the same
		// window the draw path armed.  These are its accessors, not copies: every
		// use site below keeps its name and writes the one variable.
		u64& diagnostic_capture_last_frame = mtl::capture::last_frame();
		bool& diagnostic_capture_armed = mtl::capture::armed();
		u32 diagnostic_world_target_dumps = 0;
		// TODO(excise): level 3; the per-draw state block, sampled for the first draws.
		void dump_draw_state(const rsx::context& ctx, u32 index, const surface_state& surface, const pipeline_properties& properties,
			const framebuffer& attachments, const rsx::framebuffer_layout& layout, const areau& scissor, bool supports_bc)
		{
			const blend_state encoded_blend = capture_blend_state(ctx);
			const raster_state raster = capture_raster_state(ctx);
			const depth_stencil_state depth = capture_depth_stencil_state(ctx.draw_state.depth_stencil);

			// TODO(excise): level 3; per-event trace line.
			MTL_NOTE(3, "Metal 4: draw %u, primitive %u, color target %u, color format %u, depth format %u, aa %u, raster type %u, clip %ux%u, depth enabled %u",
				index, static_cast<u32>(ctx.register_state->current_draw_clause.primitive), static_cast<u32>(surface.color_target),
				static_cast<u32>(surface.color_format), static_cast<u32>(surface.depth_format), static_cast<u32>(surface.antialias),
				static_cast<u32>(surface.raster_type), static_cast<u32>(surface.clip_width), static_cast<u32>(surface.clip_height),
				ctx.draw_state.depth_stencil.depth_test_enabled ? 1u : 0u);

			// TODO(excise): level 3; per-event trace line.
			MTL_NOTE(3, "Metal 4: draw %u, rsx color mask %u%u%u%u, blend enable mask 0x%x, factors src %u/%u dst %u/%u, equations %u/%u, alpha test %u, logic op %u/%u, shade %u",
				index, ctx.draw_state.blend.color_mask[0].r ? 1u : 0u, ctx.draw_state.blend.color_mask[0].g ? 1u : 0u,
				ctx.draw_state.blend.color_mask[0].b ? 1u : 0u, ctx.draw_state.blend.color_mask[0].a ? 1u : 0u,
				ctx.draw_state.blend.enable_mask,
				static_cast<u32>(encoded_blend.source_rgb), static_cast<u32>(encoded_blend.source_a),
				static_cast<u32>(encoded_blend.destination_rgb), static_cast<u32>(encoded_blend.destination_a),
				static_cast<u32>(encoded_blend.equation_rgb), static_cast<u32>(encoded_blend.equation_a),
				encoded_blend.alpha_test_enabled ? 1u : 0u, encoded_blend.logic_op_enabled ? 1u : 0u,
				static_cast<u32>(encoded_blend.logic_operation), static_cast<u32>(encoded_blend.shade_mode));

			// TODO(excise): level 3; per-event trace line.
			MTL_NOTE(3, "Metal 4: draw %u, mapped write mask 0x%x 0x%x 0x%x 0x%x, attachment count %u, samples %u, alpha to coverage %u, alpha to one %u, raster %u, topology %u",
				index, static_cast<u32>(properties.write_mask[0]), static_cast<u32>(properties.write_mask[1]),
				static_cast<u32>(properties.write_mask[2]), static_cast<u32>(properties.write_mask[3]),
				properties.attachment_count, properties.sample_count, properties.alpha_to_coverage ? 1u : 0u,
				properties.alpha_to_one ? 1u : 0u, properties.raster_enabled ? 1u : 0u,
				static_cast<u32>(properties.input_primitive_topology));

			// TODO(excise): level 3; per-event trace line.
			MTL_NOTE(3, "Metal 4: draw %u, mapped blend mask 0x%x src %u/%u dst %u/%u equations %u/%u alpha test %u logic %u/%u shade %u",
				index, properties.blend.enable_mask,
				static_cast<u32>(properties.blend.source_rgb), static_cast<u32>(properties.blend.source_a),
				static_cast<u32>(properties.blend.destination_rgb), static_cast<u32>(properties.blend.destination_a),
				static_cast<u32>(properties.blend.equation_rgb), static_cast<u32>(properties.blend.equation_a),
				properties.blend.alpha_test_enabled ? 1u : 0u, properties.blend.logic_op_enabled ? 1u : 0u,
				static_cast<u32>(properties.blend.logic_operation), static_cast<u32>(properties.blend.shade_mode));

			// TODO(excise): level 3; per-event trace line.
			MTL_NOTE(3, "Metal 4: draw %u, rsx depth test %u func %u write %u, stencil test %u, cull %u/%u, front face %u, polygon %u/%u, clip %.4f..%.4f, point %.3f",
				index, ctx.draw_state.depth_stencil.depth_test_enabled ? 1u : 0u,
				static_cast<u32>(ctx.draw_state.depth_stencil.depth_func), ctx.draw_state.depth_stencil.depth_write_enabled ? 1u : 0u,
				ctx.draw_state.depth_stencil.stencil_test_enabled ? 1u : 0u, raster.cull_enabled ? 1u : 0u,
				static_cast<u32>(raster.cull_face), static_cast<u32>(raster.front_face),
				static_cast<u32>(raster.front_polygon_mode), static_cast<u32>(raster.back_polygon_mode),
				static_cast<f64>(raster.clip_min), static_cast<f64>(raster.clip_max), static_cast<f64>(raster.point_size));

			// TODO(excise): level 3; per-event trace line.
			MTL_NOTE(3, "Metal 4: draw %u, mapped cull %u winding %u fill %u, depth compare %u depth write %u",
				index, static_cast<u32>(capture_cull_mode(raster)), static_cast<u32>(capture_front_face(raster)),
				static_cast<u32>(capture_fill_mode(raster)), static_cast<u32>(depth.depth_compare), depth.depth_write ? 1u : 0u);

			// TODO(excise): level 3; per-event trace line.
			MTL_NOTE(3, "Metal 4: draw %u, scissor %d %d %ux%u, layout color 0x%x 0x%x 0x%x 0x%x pitch %u %u %u %u, zeta 0x%x pitch %u, target %u, aa %u",
				index, scissor.x1, scissor.y1, scissor.width(), scissor.height(),
				layout.color_addresses[0], layout.color_addresses[1], layout.color_addresses[2], layout.color_addresses[3],
				layout.color_pitch[0], layout.color_pitch[1], layout.color_pitch[2], layout.color_pitch[3],
				layout.zeta_address, layout.zeta_pitch, static_cast<u32>(layout.target), static_cast<u32>(layout.aa_mode));

			// TODO(excise): level 3; per-event trace line.
			MTL_NOTE(3, "Metal 4: draw %u, pass colors %u samples %u size %ux%u depth %u, color0 pixel format %u %ux%u samples %u",
				index, attachments.color_count(), attachments.sample_count(), attachments.width(), attachments.height(),
				attachments.has_depth() ? 1u : 0u,
				attachments.color(0) ? static_cast<u32>(attachments.color(0)->pixel_format()) : 0u,
				attachments.color(0) ? attachments.color(0)->width() : 0u,
				attachments.color(0) ? attachments.color(0)->height() : 0u,
				attachments.color(0) ? attachments.color(0)->samples() : 0u);

			// TODO(excise): level 3; per-event trace line.
			MTL_NOTE(3, "Metal 4: draw %u, clear color %.4f %.4f %.4f %.4f, clear depth %.4f stencil %u, clear covers %u",
				index, static_cast<f64>(surface.clear_color.red), static_cast<f64>(surface.clear_color.green),
				static_cast<f64>(surface.clear_color.blue), static_cast<f64>(surface.clear_color.alpha),
				static_cast<f64>(surface.clear_depth), static_cast<u32>(surface.clear_stencil),
				ctx.draw_state.clear.scissor_covers_surface ? 1u : 0u);

			for (u32 unit = 0; unit < 16; ++unit)
			{
				const auto& tex = ctx.register_state->fragment_textures[unit];

				if (!tex.enabled())
				{
					continue;
				}

				const u32 gcm_format = tex.format() & ~(CELL_GCM_TEXTURE_LN | CELL_GCM_TEXTURE_UN);
				const auto swizzle = get_texture_component_layout(gcm_format);

				// TODO(excise): level 3; per-event trace line.
				MTL_NOTE(3, "Metal 4: draw %u, unit %u, format 0x%x, masked 0x%x, host pixel format %u, swizzle A%u R%u G%u B%u, %ux%u, mipmaps %u, dimension %u",
					index, unit, static_cast<u32>(tex.format()), gcm_format,
					static_cast<u32>(get_texture_format(gcm_format, supports_bc)),
					static_cast<u32>(swizzle[0]), static_cast<u32>(swizzle[1]), static_cast<u32>(swizzle[2]), static_cast<u32>(swizzle[3]),
					static_cast<u32>(tex.width()), static_cast<u32>(tex.height()), static_cast<u32>(tex.mipmap()),
					static_cast<u32>(tex.get_extended_texture_dimension()));
			}
		}
		// TODO(excise): level 3; the draw census.  The level-2 histograms count
		// ucode hashes, which are stable but opaque: a hash cannot be turned into
		// the `fp-<id>` artifact or the guest address a capture needs.  The census
		// keys one row by the two programs, the colour target and the sampled
		// addresses, prints the first draw of each row with its unit list, and
		// counts the rest.  It is the map from a scene ("the menu text draw", "the
		// car body") to the ids a capture arms on.  The row is bounded because a
		// scene has tens of distinct draws, not thousands.
		struct diagnostic_census_entry
		{
			u64 key = 0;
			u64 count = 0;
			u32 first_draw = 0;
		};
		constexpr u32 diagnostic_census_limit = 2048;
		diagnostic_census_entry diagnostic_census[diagnostic_census_limit];
		u32 diagnostic_census_count = 0;
		u64 diagnostic_census_draws = 0;
		u64 diagnostic_census_overflow = 0;
		u64 diagnostic_census_mix(u64 hash, u64 value)
		{
			return (hash ^ value) * 1099511628211ull;
		}
		void diagnostic_census_draw(const rsx::context& ctx, u32 draw, u32 vp_id, u64 vp_hash, u32 fp_id, u64 fp_hash,
			bool interpreter, const rsx::framebuffer_layout& layout, const surface_state& surface)
		{
			if (!probe::at_least(3))
			{
				return;
			}

			u64 key = 1469598103934665603ull;
			key = diagnostic_census_mix(key, vp_hash);
			key = diagnostic_census_mix(key, fp_hash);
			key = diagnostic_census_mix(key, layout.color_addresses[0]);
			key = diagnostic_census_mix(key, layout.zeta_address);
			key = diagnostic_census_mix(key, (static_cast<u64>(surface.color_format) << 32) | static_cast<u64>(surface.depth_format));

			for (u32 unit = 0; unit < rsx::limits::fragment_textures_count; ++unit)
			{
				const auto& tex = ctx.register_state->fragment_textures[unit];

				if (!tex.enabled())
				{
					continue;
				}

				key = diagnostic_census_mix(key, rsx::get_address(&ctx, tex.offset(), tex.location()));
				key = diagnostic_census_mix(key, static_cast<u32>(tex.format()));
			}

			++diagnostic_census_draws;

			for (u32 index = 0; index < diagnostic_census_count; ++index)
			{
				if (diagnostic_census[index].key == key)
				{
					++diagnostic_census[index].count;
					return;
				}
			}

			if (diagnostic_census_count >= diagnostic_census_limit)
			{
				++diagnostic_census_overflow;
				return;
			}

			const u32 index = diagnostic_census_count++;
			diagnostic_census[index] = { key, 1, draw };

			// The unit list is only built for a new row: the key above is the
			// whole signature, and formatting it on every draw would put a
			// snprintf in the hot path of a level-3 run.
			char units[512] = {};
			u32 units_len = 0;

			for (u32 unit = 0; unit < rsx::limits::fragment_textures_count; ++unit)
			{
				const auto& tex = ctx.register_state->fragment_textures[unit];

				if (!tex.enabled())
				{
					continue;
				}

				const u32 address = rsx::get_address(&ctx, tex.offset(), tex.location());
				const bool is_target =
					address == layout.color_addresses[0] || address == layout.color_addresses[1] ||
					address == layout.color_addresses[2] || address == layout.color_addresses[3] ||
					address == layout.zeta_address;

				const u32 remaining = (units_len < sizeof(units)) ? static_cast<u32>(sizeof(units) - units_len) : 0u;
				if (!remaining)
				{
					break;
				}

				const int written = std::snprintf(units + units_len, remaining, " u%u=0x%x/%x/%ux%u%s",
					unit, address, static_cast<u32>(tex.format()), static_cast<u32>(tex.width()),
					static_cast<u32>(tex.height()), is_target ? "/target" : "");

				if (written <= 0)
				{
					break;
				}

				units_len += static_cast<u32>(written);

				if (units_len >= sizeof(units) - 64)
				{
					break;
				}
			}

			// TODO(excise): level 3; one line per distinct draw signature.
			MTL_NOTE(3, "Metal 4: census %u, first draw %u, vp %u 0x%llx, fp %u 0x%llx, interpreter %u, target %u, color 0x%x fmt 0x%x %ux%u, depth 0x%x fmt 0x%x, units:%s",
				index, draw, vp_id, static_cast<unsigned long long>(vp_hash),
				fp_id, static_cast<unsigned long long>(fp_hash), interpreter ? 1u : 0u,
				static_cast<u32>(layout.target), layout.color_addresses[0],
				static_cast<u32>(surface.color_format), static_cast<u32>(layout.width), static_cast<u32>(layout.height),
				layout.zeta_address, static_cast<u32>(surface.depth_format), units_len ? units : " none");
		}
		#endif

		// The PSO key of one draw (HLD-05 §3.5).  Every field is a latch the encoder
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
			// point-size output writes [[point_size]] (MTLVertexProgram.cpp:408), and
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
			// VKGSRender.cpp:212-218).  The draw's family decides this, not the class
			// the point-size rule above may have put in the key.
			properties.raster_enabled = !(culls_both_faces(raster) && draw_class == MTL::PrimitiveTopologyClassTriangle);

			for (u32 index = 0; index < properties.attachment_count; ++index)
			{
				properties.write_mask[index] = capture_color_write_mask(ctx.draw_state.blend.color_mask[index]);
			}

			return properties;
		}
		// Defined below with the other capture dumps; the visitor above it calls it.
		// Both the declaration and the calls are capture-only, so the release build
		// carries neither.
#if MTL_DEBUG_LOGS
		void diagnostic_dump_indices(const char* label, const void* data, u32 count, bool wide);
#endif

		// The expansion predicate.  A native primitive reads the guest array
		// directly; the rest go through the shared writer.
		bool expands_primitive(rsx::primitive_type primitive)
		{
			return !::is_primitive_native(primitive);
		}
		// Metal restarts a strip at the largest index value and has no toggle, so a
		// guest strip with restart disabled cannot keep 0xFFFF as a vertex index in
		// a 16-bit array (MTLDrawState.cpp:25).  The strip array is widened instead.
		bool strip_topology(rsx::primitive_type primitive)
		{
			return primitive == rsx::primitive_type::line_strip ||
				primitive == rsx::primitive_type::triangle_strip ||
				primitive == rsx::primitive_type::quad_strip;
		}
		// D5: Metal always restarts a strip at the maximum index and has no toggle,
		// so a u32 strip that uses 0xFFFFFFFF as a real vertex cannot stay a strip.
		bool strip_uses_max_index(std::span<const std::byte> source)
		{
			for (usz at = 0; at + sizeof(u32) <= source.size(); at += sizeof(u32))
			{
				be_t<u32> word;
				std::memcpy(&word, source.data() + at, sizeof(u32));

				if (word.value() == 0xFFFFFFFFu)
				{
					return true;
				}
			}

			return false;
		}
		// Convert a line or triangle strip to an independent list, keeping the
		// winding of every triangle.  The destination is host-endian u32, the same
		// form the shared writer produces.  Quad strips are left to the native path.
		u32 convert_strip_to_list(std::span<std::byte> dst, std::span<const std::byte> src,
			rsx::primitive_type primitive, u32 index_base, u32& min_index, u32& max_index)
		{
			const u32 count = static_cast<u32>(std::min(dst.size() / sizeof(u32), src.size() / sizeof(u32)));
			u32 written = 0;
			bool have_bounds = false;

			const auto read = [&](u32 index) -> u32
			{
				be_t<u32> word;
				std::memcpy(&word, src.data() + index * sizeof(u32), sizeof(u32));

				// N28: rebase while converting.  The guest adds the base and masks
				// to 20 bits before fetching, and the list holds no strip restart,
				// so 0xFFFFFFFF becomes a real (wrapped) vertex instead of the
				// restart value.
				return (word.value() + index_base) & 0xFFFFFu;
			};

			const auto push = [&](u32 value)
			{
				std::memcpy(dst.data() + written * sizeof(u32), &value, sizeof(u32));
				++written;
				min_index = have_bounds ? std::min(min_index, value) : value;
				max_index = have_bounds ? std::max(max_index, value) : value;
				have_bounds = true;
			};

			if (primitive == rsx::primitive_type::line_strip)
			{
				for (u32 index = 0; index + 1 < count; ++index)
				{
					const u32 a = read(index);
					const u32 b = read(index + 1);
					push(a);
					push(b);
				}
			}
			else
			{
				for (u32 index = 0; index + 2 < count; ++index)
				{
					const u32 a = read(index);
					const u32 b = read(index + 1);
					const u32 c = read(index + 2);

					// The guest strip alternates winding, so the odd triangles swap
					// the first two vertices to keep their face orientation.
					if (index & 1)
					{
						push(b);
						push(a);
						push(c);
					}
					else
					{
						push(a);
						push(b);
						push(c);
					}
				}
			}

			return written;
		}
		std::tuple<u32, u32, u32> widen_index_array(std::span<std::byte> dst, std::span<const std::byte> src)
		{
			const u32 count = static_cast<u32>(std::min(dst.size() / sizeof(u32), src.size() / sizeof(u16)));
			u32 min_index = 0;
			u32 max_index = 0;

			for (u32 i = 0; i < count; ++i)
			{
				be_t<u16> raw;
				std::memcpy(&raw, src.data() + i * sizeof(u16), sizeof(u16));

				const u32 index = raw.value();
				std::memcpy(dst.data() + i * sizeof(u32), &index, sizeof(u32));

				min_index = i ? std::min(min_index, index) : index;
				max_index = i ? std::max(max_index, index) : index;
			}

			return { min_index, max_index, count };
		}
		struct draw_command_visitor
		{
			const rsx::context& ctx;
			byte_ring& index_ring;
			const rsx::vertex_input_layout& layout;
			const bool flat;
			// N29: a ring failure inside a visitor cannot log through the renderer,
			// so it raises this flag and the caller names the ring once.
			bool& ring_dropped;

			// The expansion predicate of this draw.  A native primitive reads the
			// guest array directly; the rest go through the shared writer, and
			// flat shading adds every rotating topology to that set.
			bool expands(rsx::primitive_type primitive) const
			{
				return expands_primitive(primitive) || (flat && rotates_flat(primitive));
			}

			vertex_input_state operator()(const rsx::draw_array_command&) const
			{
				const auto& clause = ctx.register_state->current_draw_clause;
				const u32 vertex_count = clause.get_elements_count();
				const u32 min_index = clause.min_index();

				vertex_input_state result;
				result.min_index = min_index;
				result.max_index = (min_index + vertex_count) - 1;
				result.vertex_draw_count = vertex_count;

				if (expands(clause.primitive))
				{
					const u32 index_count = ::get_index_count(clause.primitive, vertex_count, flat);
					if (!index_count)
					{
						// Fewer vertices than one primitive: nothing to draw.
						return {};
					}

					u32 offset = 0;
					void* dst = index_ring.alloc(index_count * sizeof(u32), offset);
					if (!dst)
					{
						// The drop is production accounting (C9); only the latch is a
						// diagnostic.
						ring_dropped = true;
						// TODO(excise): level 2; a draw the ring could not hold is
						// dropped silently, which is one way a quad disappears.
						MTL_PROBE_LATCH(2, "draw/skipped ring exhausted expansion");
						return {};
					}

					u32 written = 0;

					if (flat && !clause.is_single_draw())
					{
						// A guest draw barrier cuts a strip.  The flat output is a
						// list, so each subrange's groups are expanded on their own
						// and the lists are joined; the result is one draw because
						// a list has no strip joins to preserve.
						char* base = static_cast<char*>(dst);

						for (const auto& range : clause.get_subranges())
						{
							written += ::write_index_array_for_non_indexed_non_native_primitive_to_buffer(
								base + written * sizeof(u32), clause.primitive, range.count, true, range.first);
						}
					}
					else
					{
						written = ::write_index_array_for_non_indexed_non_native_primitive_to_buffer(
							static_cast<char*>(dst), clause.primitive, vertex_count, flat);
					}

#if MTL_DEBUG_LOGS
					diagnostic_dump_indices("expansion", dst, written, true);
#endif

#if MTL_DEBUG_LOGS
					// TODO(excise): level 3; the expanded index array of the first draws.
					{
						static u32 diagnostic_expansions = 0;

						if (diagnostic_expansions < 12)
						{
							const u32* expanded = static_cast<const u32*>(dst);
							const auto at = [&](u32 slot) -> u32 { return slot < written ? expanded[slot] : 0u; };

							MTL_NOTE(3, "Metal 4: expansion %u, primitive %u, vertices %u, indices %u, min %u, first %u %u %u %u %u %u",
								diagnostic_expansions, static_cast<u32>(clause.primitive), vertex_count, written, min_index,
								at(0), at(1), at(2), at(3), at(4), at(5));
						}

						diagnostic_expansions++;
					}
#endif // MTL_DEBUG_LOGS

					result.vertex_draw_count = written;
					result.has_index_buffer = true;
					result.index_type = rsx::index_array_type::u32;
					result.index_offset = offset;
					// The declared length is the ring reservation, not the written
					// prefix: the shared subrange draw advances by get_index_count,
					// which can over-count when restart indices are dropped.
					result.index_length = index_count * sizeof(u32);
				}

				return result;
			}

			vertex_input_state operator()(const rsx::draw_indexed_array_command& command) const
			{
				const auto& clause = ctx.register_state->current_draw_clause;
				const rsx::index_array_type type = clause.is_immediate_draw
					? rsx::index_array_type::u32
					: ctx.register_state->index_type();

				const u32 vertex_count = clause.get_elements_count();
				const bool expand = expands(clause.primitive);
				const u32 index_count = expand
					? ::get_index_count(clause.primitive, vertex_count, flat)
					: vertex_count;

				if (!index_count)
				{
					// Fewer vertices than one primitive: nothing to draw.
					return {};
				}

				const bool widen = type == rsx::index_array_type::u16 &&
					!ctx.register_state->restart_index_enabled() &&
					!expand &&
					strip_topology(clause.primitive);

				// D5: a u32 strip with restart disabled keeps 0xFFFFFFFF as a real
				// index, but Metal restarts a strip at its maximum index.  A strip
				// that names 0xFFFFFFFF is written as a list instead.  A quad strip
				// cannot be listed from index position alone on this path, so it stays
				// native and the guest's max index restarts it as before.
				//
				// L6: a clause with subranges is converted one subrange at a time and the
				// lists are joined, the same way the flat path joins its expansions.  A
				// barrier already cut the strip, so no primitive spans two subranges and
				// each list stands on its own.  The reservation is sized from the whole
				// buffer, which is an upper bound: the joined conversion drops at least as
				// many vertices as the subranges do between them.
				const bool convert_strip = !expand && !widen &&
					type == rsx::index_array_type::u32 &&
					!ctx.register_state->restart_index_enabled() &&
					(clause.primitive == rsx::primitive_type::line_strip || clause.primitive == rsx::primitive_type::triangle_strip) &&
					strip_uses_max_index(command.raw_index_buffer);

				if (convert_strip)
				{
					const u32 source_count = static_cast<u32>(command.raw_index_buffer.size() / sizeof(u32));
					const u32 list_count = clause.primitive == rsx::primitive_type::line_strip
						? (source_count > 1 ? 2 * (source_count - 1) : 0u)
						: (source_count > 2 ? 3 * (source_count - 2) : 0u);

					if (!list_count)
					{
						return {};
					}

					const u32 list_length = list_count * sizeof(u32);
					u32 list_offset = 0;
					void* list_dst = index_ring.alloc(list_length, list_offset);

					if (!list_dst)
					{
						ring_dropped = true;
						MTL_PROBE_LATCH(2, "draw/skipped ring exhausted strip list");
						return {};
					}

					const u32 index_base = ctx.register_state->vertex_data_base_index();

					vertex_input_state result;
					u32 cursor = 0;
					bool have_bounds = false;

					const auto convert_range = [&](u32 first_index, u32 element_count)
					{
						const u32 source_offset = first_index * sizeof(u32);

						if (source_offset >= command.raw_index_buffer.size() || cursor >= list_count)
						{
							return;
						}

						const u32 source_bytes = std::min<u32>(
							element_count * sizeof(u32),
							static_cast<u32>(command.raw_index_buffer.size()) - source_offset);

						u32 range_min = 0;
						u32 range_max = 0;
						const u32 written = convert_strip_to_list(
							{ static_cast<std::byte*>(list_dst) + cursor * sizeof(u32), (list_count - cursor) * sizeof(u32) },
							command.raw_index_buffer.subspan(source_offset, source_bytes),
							clause.primitive, index_base, range_min, range_max);

						if (written)
						{
							result.min_index = have_bounds ? std::min(result.min_index, range_min) : range_min;
							result.max_index = have_bounds ? std::max(result.max_index, range_max) : range_max;
							have_bounds = true;
						}

						cursor += written;
					};

					if (clause.is_single_draw())
					{
						convert_range(0, source_count);
					}
					else
					{
						for (const auto& range : clause.get_subranges())
						{
							convert_range(range.first, range.count);
						}
					}

					if (!cursor)
					{
						return {};
					}

					result.vertex_draw_count = cursor;
					result.has_index_buffer = true;
					result.index_type = rsx::index_array_type::u32;
					result.index_offset = list_offset;
					result.index_length = list_length;
					result.converted_to_list = true;
					// The converted values already include the base: they are the
					// guest vertex the strip named, masked to 20 bits.  The shader
					// must therefore not add the base a second time (N28/R3-17).
					// `index_rebase` still makes the shader offset the vertex id by
					// the baked minimum, which is the start of the upload window.
					result.index_rebase = true;
					result.vertex_index_offset = 0;
					return result;
				}

				const u32 type_size = widen ? static_cast<u32>(sizeof(u32)) : ::get_index_type_size(type);
				const u32 length = index_count * type_size;
				u32 offset = 0;
				void* dst = index_ring.alloc(length, offset);
				if (!dst)
				{
					ring_dropped = true;
					// TODO(excise): level 2; see the expansion site.
					MTL_PROBE_LATCH(2, "draw/skipped ring exhausted indexed");
					return {};
				}

				u32 min_index = 0;
				u32 max_index = 0;
				u32 written = index_count;

				const auto expands_lambda = [this](rsx::primitive_type primitive)
				{
					return expands(primitive);
				};

				if (widen)
				{
					std::tie(min_index, max_index, written) = widen_index_array(
						{ static_cast<std::byte*>(dst), length },
						command.raw_index_buffer);
				}
				else if (flat && expand && !clause.is_single_draw())
				{
					// See the non-indexed visitor: a draw barrier cuts a strip, so
					// each subrange's groups are expanded on their own and the
					// lists are joined into the one draw the flat list allows.
					u32 cursor = 0;
					bool have_bounds = false;

					for (const auto& range : clause.get_subranges())
					{
						const u32 source_offset = range.first * type_size;

						if (source_offset >= command.raw_index_buffer.size())
						{
							break;
						}

						const u32 source_bytes = std::min<u32>(
							range.count * type_size,
							static_cast<u32>(command.raw_index_buffer.size()) - source_offset);

						u32 range_min = 0;
						u32 range_max = 0;
						u32 range_written = 0;

						std::tie(range_min, range_max, range_written) = ::write_index_array_data_to_buffer(
							{ static_cast<std::byte*>(dst) + cursor * type_size, length - cursor * type_size },
							command.raw_index_buffer.subspan(source_offset, source_bytes),
							type,
							clause.primitive,
							ctx.register_state->restart_index_enabled(),
							ctx.register_state->restart_index(),
							expands_lambda,
							flat);

						if (range_written)
						{
							min_index = have_bounds ? std::min(min_index, range_min) : range_min;
							max_index = have_bounds ? std::max(max_index, range_max) : range_max;
							have_bounds = true;
						}

						cursor += range_written;
					}

					written = cursor;
				}
				else
				{
					std::tie(min_index, max_index, written) = ::write_index_array_data_to_buffer(
						{ static_cast<std::byte*>(dst), length },
						command.raw_index_buffer,
						type,
						clause.primitive,
						ctx.register_state->restart_index_enabled(),
						ctx.register_state->restart_index(),
						expands_lambda,
						flat);
				}

#if MTL_DEBUG_LOGS
				diagnostic_dump_indices("indexed", dst, written, widen || (type == rsx::index_array_type::u32));

				// TODO(excise): level 3; the written index array of the first draws.
				{
					static u32 diagnostic_indices = 0;

					if (diagnostic_indices < 12)
					{
						const u16* short_indices = static_cast<const u16*>(dst);
						const u32* long_indices = static_cast<const u32*>(dst);
						const bool wide = widen || (type == rsx::index_array_type::u32);

						MTL_NOTE(3, "Metal 4: indices %u, primitive %u, wide %u, count %u, written %u, length %u, min %u max %u, first %u %u %u %u %u %u",
							diagnostic_indices, static_cast<u32>(clause.primitive), wide ? 1u : 0u, index_count, written, length,
							min_index, max_index,
							wide ? long_indices[0] : short_indices[0], wide ? long_indices[1] : short_indices[1],
							wide ? long_indices[2] : short_indices[2], wide ? long_indices[3] : short_indices[3],
							wide ? long_indices[4] : short_indices[4], wide ? long_indices[5] : short_indices[5]);
					}

					diagnostic_indices++;
				}
#endif // MTL_DEBUG_LOGS

				vertex_input_state result;
				result.min_index = min_index;
				result.max_index = max_index;
				result.vertex_draw_count = written;
				result.has_index_buffer = true;
				result.index_type = widen ? rsx::index_array_type::u32 : type;
				result.index_offset = offset;
				result.index_length = length;

				if (min_index > max_index || (min_index == max_index && clause.primitive != rsx::primitive_type::points))
				{
					// An empty set: nothing to draw.
					result.vertex_draw_count = 0;
					return result;
				}

				// The vertex range is offset by the base and the shader is told to
				// offset the vertex id, which the modulo op needs
				// (RSXVertexFetch.glsl:198).
				result.index_rebase = true;
				result.vertex_index_offset = ctx.register_state->vertex_data_base_index();
				return result;
			}

			vertex_input_state operator()(const rsx::draw_inlined_array&) const
			{
				const auto& clause = ctx.register_state->current_draw_clause;
				const u32 stream_length = static_cast<u32>(clause.inline_vertex_array.size());
				const u32 vertex_count = (stream_length * sizeof(u32)) / layout.interleaved_blocks[0]->attribute_stride;

				vertex_input_state result;
				// max_index is the last index, as it is in the other two visitors: the
				// upload derives its vertex count as (max - min) + 1.
				result.max_index = vertex_count ? vertex_count - 1 : 0;
				result.vertex_draw_count = vertex_count;

				if (expands(clause.primitive))
				{
					const u32 index_count = ::get_index_count(clause.primitive, vertex_count, flat);
					if (!index_count)
					{
						// Fewer vertices than one primitive: nothing to draw.
						return {};
					}

					u32 offset = 0;
					void* dst = index_ring.alloc(index_count * sizeof(u32), offset);
					if (!dst)
					{
						ring_dropped = true;
						// TODO(excise): level 2; see the expansion site.
						MTL_PROBE_LATCH(2, "draw/skipped ring exhausted inline");
						return {};
					}

					const u32 written = ::write_index_array_for_non_indexed_non_native_primitive_to_buffer(
						static_cast<char*>(dst), clause.primitive, vertex_count, flat);

#if MTL_DEBUG_LOGS
					diagnostic_dump_indices("inline", dst, written, true);
#endif

					result.vertex_draw_count = written;
					result.has_index_buffer = true;
					result.index_type = rsx::index_array_type::u32;
					result.index_offset = offset;
					// The declared length is the ring reservation, not the written
					// prefix: the shared subrange draw advances by get_index_count,
					// which can over-count when restart indices are dropped.
					result.index_length = index_count * sizeof(u32);
				}

				return result;
			}
		};

		// TODO(excise): level 5; the index array of a captured subdraw.  A menu
		// glyph that drops out is either the atlas or the quad that samples it, and
		// the index list is what separates the two: a wrong glyph index is visible
		// here, a missing glyph is visible in the atlas dump.
		void diagnostic_dump_indices(const char* label, const void* data, u32 count, bool wide)
		{
			if (!diagnostic_capture_active() || !data || !count ||
				diagnostic_capture_index_dumps >= 16)
			{
				return;
			}

			++diagnostic_capture_index_dumps;

			const u32 shown = std::min(count, 12u);
			char text[512];
			usz length = std::snprintf(text, sizeof(text), "Metal 4: capture indices %s, wide %u, count %u, first",
				label, wide ? 1u : 0u, count);

			for (u32 index = 0; index < shown && length < sizeof(text); ++index)
			{
				const u32 value = wide ? static_cast<const u32*>(data)[index]
					: static_cast<u32>(static_cast<const u16*>(data)[index]);
				length += std::snprintf(text + length, sizeof(text) - length, " %u", value);
			}

			if (count > shown && length < sizeof(text))
			{
				length += std::snprintf(text + length, sizeof(text) - length, ", last");

				for (u32 index = std::max(shown, count - 2u); index < count && length < sizeof(text); ++index)
				{
					const u32 value = wide ? static_cast<const u32*>(data)[index]
						: static_cast<u32>(static_cast<const u16*>(data)[index]);
					length += std::snprintf(text + length, sizeof(text) - length, " %u", value);
				}
			}

			MTL_NOTE(5, "%s", text);
		}

	}

	#if MTL_DEBUG_LOGS
	void diagnostic_frame_opened()
	{
		++diagnostic_frame_index;

		// The census keys against the frame the draws of this frame land in.
		probe::census_note_frame(diagnostic_frame_index);

		// A finished window disarms.  The limit is per run and the gap is
		// between windows, so a window that stayed armed would spend the whole
		// run's five windows on the first scene it met (the title screen or the
		// menu), which is the one place the car is never drawn.
		if (diagnostic_capture_armed && diagnostic_frame_index > diagnostic_capture_last_frame)
		{
			diagnostic_capture_armed = false;
			rsx::diagnostic_capture_window() = false;

			// The RCA pack's report: the never-uploaded list, the BC zero-block
			// accounting and the unit-as-target hazard flags, printed once per
			// finished window (the arming frame and the F12 frame land in it).
			char reason[96];
			std::snprintf(reason, sizeof(reason), "capture window closed at frame %llu",
				static_cast<unsigned long long>(diagnostic_frame_index));
			probe::census_print(reason);
		}

		// Each captured frame dumps its own sampled images, so the address list
		// starts empty on every frame of the window (see the declaration).
		if (diagnostic_capture_active())
		{
			diagnostic_reset_frame_state();
		}
	}
	// A fixed screen patch is read back after every draw of a capture window.  A
	// black panel raises three different questions: the draw wrote nothing, it
	// wrote opaque black, or a later draw replaced it.  The alpha byte separates
	// the first case (the clear leaves alpha zero) from the second (an opaque
	// write leaves 255), and a previous probe of the same patch separates the
	// third.  The patch list comes from MTL_PROBE_PIXELS ("x,y,w,h;x,y,w,h").
	struct diagnostic_pixel_rect
	{
		u32 x, y, w, h;
	};
	// One patch's post-draw readback.  `black` counts pure #000000 texels (the
	// defect signature), `opaque` counts texels whose alpha survived, and the
	// two together separate "a draw wrote black" from "nothing has written the
	// region yet".  The per-draw series is the attribution: the draw whose black
	// count jumps is the one that introduced the defect.
	struct diagnostic_patch_observation
	{
		u32 rect = 0;
		u32 x = 0;
		u32 y = 0;
		u32 width = 0;
		u32 height = 0;
		u32 black = 0;
		u32 opaque = 0;
		u32 pixels = 0;
	};
	// TODO(excise): level 5; the per-rect previous reading, so a sudden black
	// jump is the trigger and a steady dark region is not.  The target address
	// is part of the key: the same patch rect is read from different targets
	// inside one frame, and a pass change is not an increase.
	u32 diagnostic_patch_previous_black[8] = {};
	u32 diagnostic_patch_previous_address[8] = {};
	// TODO(excise): level 5; the automatic evidence dumps are bounded, because
	// a continuously corrupt frame would otherwise dump every draw.  Each hit
	// writes the target and the draw's sampled images once.
	u32 diagnostic_black_patch_dumps = 0;
	constexpr u32 diagnostic_black_patch_dump_limit = 32;
	constexpr u32 diagnostic_black_patch_image_limit = 16;
	diagnostic_pixel_rect diagnostic_pixel_rects[8] = {};
	u32 diagnostic_pixel_rect_count = 0;
	u32 diagnostic_pixel_probes = 0;
	bool diagnostic_pixel_rects_read = false;
	// The per-frame black tally and the feedback witness live in MTLCapture.cpp,
	// because the flip resets them and the draw path fills them.  What follows are
	// its accessors, not copies: every use site keeps its name and writes the one
	// variable.
	u32& diagnostic_black_count = mtl::capture::black_count();
	// TODO(excise): level 5; a capture window may open on a frame with thousands of
	// draws (a race-start frame reached 670).  Every probe is a queue round trip,
	// so one window may spend at most this many draws: past it the run spends its
	// time waiting on a queue it has itself stalled (INVESTIGATION-2026-10-22 §10.6).
	// the per-window probe limit (512 draws) widens it for one run when the patch's draw is past
	// the default prefix; the stall is then the run's cost, not a bug.
	const u32 diagnostic_window_probe_limit = probe::pixel_probe_limit();
	u32 diagnostic_window_probes = 0;
	// TODO(excise): level 5; each capture window gets its own host-dump and
	// pixel-probe budget.  A single global budget spent it in the first window.
	// The window is armed in MTLCapture.cpp (the capture key is in the flip), so
	// the budgets it spends live here and the arming clears them through this
	// entry: one owner, and no second copy of a counter.
	void mtl::capture::reset_window_budgets()
	{
		diagnostic_capture_image_count = 0;
		diagnostic_pixel_probes = 0;
		diagnostic_window_probes = 0;
		diagnostic_capture_index_dumps = 0;
		diagnostic_capture_vertex_dumps = 0;
		diagnostic_window_dump_frames = 0;
		diagnostic_frame_dump_images = 0;
		diagnostic_black_patch_dumps = 0;

		for (u32& previous : diagnostic_patch_previous_black)
		{
			previous = 0;
		}

		for (u32& address : diagnostic_patch_previous_address)
		{
			address = 0;
		}
	}
	// TODO(excise): level 5; the sampled-image dedupe is per frame.  The frame
	// that carries the defect is the one whose images have to be dumped, and a
	// per-window list kept the first frame's copy of every address instead.
	// The geometry budgets stay per window: the draw order repeats every frame,
	// so a per-frame reset would only dump the same background subdraws again.
	void diagnostic_reset_frame_state()
	{
		diagnostic_capture_image_count = 0;
		diagnostic_frame_dump_images = 0;
		diagnostic_world_target_dumps = 0;
		diagnostic_frame_target_count = 0;

		// The black-jump baseline is per frame: the first probe of a frame
		// establishes it, so a pass from the previous frame cannot look like a
		// rise and spend an evidence dump.
		for (u32& previous : diagnostic_patch_previous_black)
		{
			previous = 0;
		}

		for (u32& address : diagnostic_patch_previous_address)
		{
			address = 0;
		}
	}
	// TODO(excise): level 3; the census counts at teardown, the busiest row first.
	void diagnostic_census_report()
	{
#if MTL_DEBUG_LOGS
		if (!probe::at_least(3) || !diagnostic_census_count)
		{
			return;
		}

		MTL_NOTE(3, "Metal 4: census total, %u rows, %llu draws, %llu rows over the limit",
			diagnostic_census_count, static_cast<unsigned long long>(diagnostic_census_draws),
			static_cast<unsigned long long>(diagnostic_census_overflow));

		bool reported[diagnostic_census_limit] = {};

		for (u32 rank = 0; rank < 16; ++rank)
		{
			u32 best = diagnostic_census_limit;

			for (u32 index = 0; index < diagnostic_census_count; ++index)
			{
				if (!reported[index] && (best == diagnostic_census_limit ||
					diagnostic_census[index].count > diagnostic_census[best].count))
				{
					best = index;
				}
			}

			if (best == diagnostic_census_limit || !diagnostic_census[best].count)
			{
				break;
			}

			reported[best] = true;

			MTL_NOTE(3, "Metal 4: census top %u, row %u, draws %llu, first draw %u",
				rank, best, static_cast<unsigned long long>(diagnostic_census[best].count),
				diagnostic_census[best].first_draw);
		}
#endif // MTL_DEBUG_LOGS
	}
	void diagnostic_read_pixel_rects()
	{
		diagnostic_pixel_rects_read = true;

		const char* text = std::getenv("MTL_PROBE_PIXELS");

		if (!text)
		{
			return;
		}

		for (const char* cursor = text; *cursor && diagnostic_pixel_rect_count < std::size(diagnostic_pixel_rects);)
		{
			unsigned x = 0, y = 0, w = 0, h = 0;

			if (std::sscanf(cursor, "%u,%u,%u,%u", &x, &y, &w, &h) != 4)
			{
				break;
			}

			diagnostic_pixel_rects[diagnostic_pixel_rect_count++] = { x, y, w, h };

			cursor = std::strchr(cursor, ';');

			if (!cursor)
			{
				break;
			}

			++cursor;
		}

		MTL_NOTE(2, "Metal 4: pixel probe, %u patch(es) configured", diagnostic_pixel_rect_count);
	}
	void probe_frame_pixels(command_recorder& recorder, resource_manager& resources, MTL::Texture* image, u32 serial, u64 fp_hash, u64 vp_hash,
		diagnostic_patch_observation* observations, u32* observation_count)
	{
		if (!image || !diagnostic_pixel_rect_count)
		{
			return;
		}

		const MTL::PixelFormat format = image->pixelFormat();

		// Only a four-byte colour layout puts one pixel in one word.  A packed or
		// compressed target would need its block size, and none occurs here.
		if (format != MTL::PixelFormat::PixelFormatBGRA8Unorm && format != MTL::PixelFormat::PixelFormatRGBA8Unorm)
		{
			return;
		}

		const u32 slice_width = static_cast<u32>(image->width());
		const u32 slice_height = static_cast<u32>(image->height());

		// One readback per draw, not one per patch.  Each flush is a queue wait, so
		// three patches would otherwise stall the frame three times at every draw;
		// all the copies are recorded on one encoder and one wait makes them all
		// CPU-visible.
		struct pending_patch
		{
			u32 index = 0;
			u32 x = 0;
			u32 y = 0;
			u32 width = 0;
			u32 height = 0;
			u32 row_pitch = 0;
			MTL::Buffer* buffer = nullptr;
		};

		pending_patch pending[8] = {};
		u32 pending_count = 0;

		for (u32 index = 0; index < diagnostic_pixel_rect_count; ++index)
		{
			const auto& rect = diagnostic_pixel_rects[index];

			if (!rect.w || !rect.h || rect.x >= slice_width || rect.y >= slice_height)
			{
				continue;
			}

			const u32 width = std::min(rect.w, slice_width - rect.x);
			const u32 height = std::min(rect.h, slice_height - rect.y);
			const u32 row_pitch = utils::align(width * 4u, 0x100);
			const u64 length = static_cast<u64>(row_pitch) * height;

			MTL::Buffer* buffer = resources.new_buffer(utils::align(length, 0x1000), MTL::StorageModeShared);

			if (!buffer)
			{
				break;
			}

			resources.make_persistent(buffer);
			pending[pending_count++] = { index, rect.x, rect.y, width, height, row_pitch, buffer };
		}

		if (!pending_count)
		{
			return;
		}

		MTL4::ComputeCommandEncoder* encoder = recorder.open_compute();

		if (!encoder)
		{
			for (u32 slot = 0; slot < pending_count; ++slot)
			{
				resources.defer_release(pending[slot].buffer);
			}

			return;
		}

		// The draw just closed its encoder, so the patch is the state that draw
		// left behind; one barrier orders that write before every copy below.
		emit_queue_barrier(encoder, barrier_spec{ MTL::StageAll, MTL::StageBlit, MTL4::VisibilityOptionDevice, true });

		for (u32 slot = 0; slot < pending_count; ++slot)
		{
			const pending_patch& patch = pending[slot];
			encoder->copyFromTexture(image, 0, 0, MTL::Origin::Make(patch.x, patch.y, 0),
				MTL::Size::Make(patch.width, patch.height, 1),
				patch.buffer, 0, patch.row_pitch, patch.row_pitch * patch.height);
		}

		recorder.close_encoder();
		recorder.flush_for_readback();

		for (u32 slot = 0; slot < pending_count; ++slot)
		{
			const pending_patch& patch = pending[slot];
			const u32 index = patch.index;
			const u32 width = patch.width;
			const u32 height = patch.height;
			const u32 row_pitch = patch.row_pitch;
			const u8* bytes = static_cast<const u8*>(patch.buffer->contents());

			if (bytes)
			{
				u64 sums[4] = {};
				u32 nonzero[4] = {};
				u8 seen[256] = {};
				u32 distinct = 0;
				u32 first = 0;
				u32 black = 0;
				u32 opaque = 0;

				for (u32 y = 0; y < height; ++y)
				{
					const u8* row = bytes + static_cast<u64>(y) * row_pitch;

					for (u32 x = 0; x < width; ++x)
					{
						const u8* pixel = row + x * 4u;

						// BGRA/RGBA: the first three bytes are colour, the fourth
						// alpha.  The defect is pure #000000, so all three colour
						// bytes are zero; an opaque black pixel also carries alpha.
						if (!pixel[0] && !pixel[1] && !pixel[2])
						{
							++black;
						}

						if (pixel[3])
						{
							++opaque;
						}

						for (u32 channel = 0; channel < 4; ++channel)
						{
							sums[channel] += pixel[channel];
							nonzero[channel] += pixel[channel] ? 1u : 0u;

							if (!seen[pixel[channel]])
							{
								seen[pixel[channel]] = 1;
								++distinct;
							}
						}

						if (!first)
						{
							std::memcpy(&first, pixel, 4);
						}
					}
				}

				const u32 pixels = width * height;

				if (observations && observation_count && *observation_count < 8)
				{
					observations[*observation_count] = { index, patch.x, patch.y, width, height, black, opaque, pixels };
					++*observation_count;
				}

				MTL_NOTE(2, "Metal 4: pixel probe draw %u patch %u %u,%u %ux%u, fp 0x%llx vp 0x%llx, mean b %.1f g %.1f r %.1f a %.1f, nonzero b %u g %u r %u a %u of %u, black %u opaque %u, distinct %u, first 0x%08x",
					serial, index, patch.x, patch.y, width, height, static_cast<unsigned long long>(fp_hash), static_cast<unsigned long long>(vp_hash),
					static_cast<f64>(sums[0]) / pixels, static_cast<f64>(sums[1]) / pixels,
					static_cast<f64>(sums[2]) / pixels, static_cast<f64>(sums[3]) / pixels,
					nonzero[0], nonzero[1], nonzero[2], nonzero[3], pixels, black, opaque, distinct, first);
			}

			resources.defer_release(patch.buffer);
		}
	}
// TODO(excise): level 5; the sampled images of the present readback.
MTL::Texture* diagnostic_sampled_image[8] = {};
u32 diagnostic_sampled_address[8] = {};
u32 diagnostic_sampled_context[8] = {};
u32 diagnostic_sampled_count = 0;
	#endif

	// R3 step 2: the staging of the whole clause, before any encoder opens.
	//
	// The index array and the vertex stream are guest reads.  They used to happen
	// inside emit_geometry, i.e. while the previous subdraw's encoder was still
	// open, and a read that faulted there flushed a section and restarted the
	// pass.  Every range is pre-invalidated in end_draw (F6) so a read cannot
	// fault, but the reads still belong on the clean side of the boundary.
	//
	// The walk runs the clause's pipeline dependencies in subdraw order, exactly
	// as the encode used to, so the register state each subdraw sees is the one
	// it would have seen.  What the encode gets back is the resolved result, not
	// a re-derivation.
	void MTLGSRender::prepare_draw_phase(bool first_subdraw_only)
	{
		// TODO(excise): level 1; block timer.
		MTL_PERF_SCOPE(1, "draw/prepare");

		frame_resources& frame = *m_frame_resources;
		auto& draw_call = m_ctx->register_state->current_draw_clause;

		m_prepared_subdraws.clear();

		const rsx::flags32_t vertex_state_mask = rsx::vertex_base_changed | rsx::vertex_arrays_changed;
		// RSX flat shading takes the last vertex of a primitive.  Metal's [[flat]]
		// interpolant takes the first, so the writer rotates every group to match
		// (METAL4-GAPS-1-4.md §4.2).  Read once so the index writer and the draw's
		// topology cannot disagree.
		const bool flat = (m_ctx->program.vertex_program.ctrl & RSX_SHADER_CONTROL_FLAT_SHADING) != 0;

		m_profiler.start();

		u32 sub_index = 0;

		// A hardware-instanced draw encodes only subdraw 0, so preparing the rest
		// would reserve ring space and advance the guest state for draws that never
		// reach the GPU (R3-14).
		const auto advance_subdraw = [&]() -> bool
		{
			if (first_subdraw_only)
			{
				draw_call.end();
				return false;
			}

			return draw_call.next();
		};

		for (;;)
		{
			mtl::prepared_subdraw prepared{};

			// The vertex state of this subdraw (GLDraw.cpp:730-760).  The full mask is
			// kept: the transform-constant half is not a vertex state, but this walk
			// is the only place it is still the current subdraw's, so it decides which
			// subdraws need their constant file captured below.
			const rsx::flags32_t dependencies = (sub_index == 0) ? 0u : draw_call.execute_pipeline_dependencies(m_ctx);
			const rsx::flags32_t vertex_state = (sub_index == 0)
				? rsx::vertex_arrays_changed
				: (dependencies & vertex_state_mask);

			if (vertex_state & rsx::vertex_arrays_changed)
			{
				RSX(m_ctx)->GRAPH_frontend().analyse_inputs_interleaved(frame.vertex_layout, m_ctx->program.vp_metadata);
			}
			else if (vertex_state & rsx::vertex_base_changed)
			{
				for (auto& info : frame.vertex_layout.interleaved_blocks)
				{
					info->vertex_range.second = 0;
					const u32 vertex_base_offset = m_ctx->register_state->vertex_data_base_offset();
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

			if (vertex_state && !frame.vertex_layout.validate())
			{
				// No vertex inputs are enabled.  Nothing reaches the GPU for this
				// subdraw, but the subdraws already staged keep their work and the
				// clause's remaining pipeline dependencies still have to run
				// (VKDraw.cpp:1026-1034; R3-15).
				while (draw_call.next())
				{
					draw_call.execute_pipeline_dependencies(m_ctx);
				}

				draw_call.end();
				draw_call.begin();
				return;
			}

			// The index array and the vertex range of this subdraw
			// (GLVertexBuffers.cpp:66-150).
			bool index_ring_dropped = false;
			prepared.input = std::visit(
				draw_command_visitor{ *m_ctx, frame.constants.index_ring(), frame.vertex_layout, flat, index_ring_dropped },
				RSX(m_ctx)->GRAPH_frontend().get_draw_command(*m_ctx->register_state));

			// The visitor may have grown the index ring, so the address is taken
			// after it, while this subdraw's reservation is the current one (R3-3).
			prepared.index_address = frame.constants.index_ring().address();

			if (index_ring_dropped)
			{
				note_draw_dropped("index");
			}

			if (prepared.input.vertex_draw_count == 0)
			{
				// Fewer vertices than one primitive: nothing to draw, and the guest's
				// state has still been advanced for the subdraws after it.
				m_prepared_subdraws.push_back(std::move(prepared));
				++sub_index;

				if (!advance_subdraw())
				{
					break;
				}

				continue;
			}

			// The vertex upload.  The stream rings are bound once per frame, so only
			// the ring offsets travel per draw (HLD-05 §3.5).
			prepared.vertex_count = (prepared.input.max_index - prepared.input.min_index) + 1;
			prepared.vertex_base = prepared.input.min_index;

			// A converted strip already baked the base into every index, so its
			// minimum is the guest vertex the upload starts at; adding the base
			// again would move the window off the data (R3-17).
			if (prepared.input.index_rebase && !prepared.input.converted_to_list)
			{
				prepared.vertex_base = rsx::get_index_from_base(prepared.vertex_base, m_ctx->register_state->vertex_data_base_index());
			}

			prepared.required = RSX(m_ctx)->GRAPH_frontend().calculate_memory_requirements(
				frame.vertex_layout, prepared.vertex_base, prepared.vertex_count);

			if (prepared.required.first)
			{
				prepared.persistent_data = frame.constants.persistent_stream().alloc(prepared.required.first, prepared.persistent_base);

				if (!prepared.persistent_data)
				{
					// TODO(excise): level 2; a draw the vertex ring could not hold is
					// dropped silently, which is one way a quad disappears.
					note_draw_dropped("vertex-persistent");
					MTL_PROBE_LATCH(2, "draw/skipped ring exhausted persistent");
					m_prepared_subdraws.push_back(std::move(prepared));
					++sub_index;

					if (!advance_subdraw())
					{
						break;
					}

					continue;
				}
			}

			if (prepared.required.second)
			{
				prepared.volatile_data = frame.constants.volatile_stream().alloc(prepared.required.second, prepared.volatile_base);

				if (!prepared.volatile_data)
				{
					// TODO(excise): level 2; see the persistent site.
					note_draw_dropped("vertex-volatile");
					MTL_PROBE_LATCH(2, "draw/skipped ring exhausted volatile");
					m_prepared_subdraws.push_back(std::move(prepared));
					++sub_index;

					if (!advance_subdraw())
					{
						break;
					}

					continue;
				}
			}

			// The layout this subdraw was staged with, for the encode to restore
			// (MTLDrawSubmission.h, vertex_layout_snapshot).
			{
				prepared.layout.block_count = static_cast<u32>(frame.vertex_layout.interleaved_blocks.size());
				ensure(prepared.layout.block_count <= prepared.layout.blocks.size());

				for (u32 index = 0; index < prepared.layout.block_count; ++index)
				{
					prepared.layout.blocks[index] = *frame.vertex_layout.interleaved_blocks[index];
				}

				prepared.layout.volatile_block_count = static_cast<u32>(frame.vertex_layout.volatile_blocks.size());
				ensure(prepared.layout.volatile_block_count <= prepared.layout.volatile_blocks.size());
				std::copy(frame.vertex_layout.volatile_blocks.begin(), frame.vertex_layout.volatile_blocks.end(),
					prepared.layout.volatile_blocks.begin());
				prepared.layout.referenced_registers = frame.vertex_layout.referenced_registers;
				prepared.layout.attribute_mask = frame.vertex_layout.attribute_mask;
				prepared.layout.attribute_placement = frame.vertex_layout.attribute_placement;
			}

			// The descriptor pairs are built from the live array offsets, which are
			// this subdraw's only until the next decode.  Build them now; emit copies
			// them (R3-2).
			RSX(m_ctx)->GRAPH_frontend().fill_vertex_layout_state(
				frame.vertex_layout,
				m_ctx->program.vp_metadata,
				prepared.vertex_base,
				prepared.vertex_count,
				prepared.layout_data.data(),
				prepared.persistent_base,
				prepared.volatile_base);

			// The rings can grow between subdraws, so each subdraw carries the
			// resource id and the index address its own reservation was made in
			// (R3-3).  A retired ring lives until the next begin_frame.
			prepared.persistent_stream_id = frame.constants.persistent_stream().resource_id()._impl;
			prepared.volatile_stream_id = frame.constants.volatile_stream().resource_id()._impl;

			// QW3/P-2: the transform constants this subdraw reads, uploaded now,
			// while its own registers are live (a later decode in the clause moves
			// them on).  The block is latched across draws; only a change, a ring
			// grow or a fresh frame re-uploads it.
			const bool transform_changed =
				(dependencies & rsx::transform_constants_changed) ||
				m_ctx->draw_state.dirty.test(rsx::draw_state_t::group::transform_constants);

			if (transform_changed ||
				!frame.transform_constants_valid ||
				frame.transform_constants_ring != frame.constants.vertex_constants_address())
			{
				vec4_block* block = frame.constants.alloc_transform_constants();
				if (!block)
				{
					// TODO(excise): level 2; a draw the constant ring could not hold.
					note_draw_dropped("transform-constants");
					m_prepared_subdraws.push_back(std::move(prepared));
					++sub_index;

					if (!advance_subdraw())
					{
						break;
					}

					continue;
				}

				const std::span<const u16> reloc_table = (frame.compiled_vertex && !frame.compiled_vertex->has_indexed_constants)
					? std::span<const u16>(frame.compiled_vertex->constant_ids)
					: std::span<const u16>{};

				RSX(m_ctx)->GRAPH_frontend().fill_vertex_program_constants_data(block, reloc_table);

				frame.transform_constants_index = frame.constants.transform_constants_index();
				frame.transform_constants_ring = frame.constants.vertex_constants_address();
				frame.transform_constants_valid = true;
				m_ctx->draw_state.dirty.clear(rsx::draw_state_t::group::transform_constants);
			}

			// The encode binds this subdraw's own ring, because a later subdraw may
			// have grown it and retired the buffer this index was written in (R3-3).
			prepared.transform_constants_index = frame.transform_constants_index;
			prepared.transform_constants_ring = frame.transform_constants_ring;

			m_ctx->stats.setup_time += m_profiler.duration();

			// R3-1: the vertex copy reads the guest span of every interleaved
			// block.  Those reads used to be resolved by one clause-wide scan in
			// end_draw, from the first subdraw's array offsets and the largest index
			// anywhere in the clause: the later subdraws' spans were missed and the
			// first one was over-resolved, which flushed unrelated sections.  The
			// range `calculate_required_range` returns is exactly the one the copy
			// below will read, and this is the only point where this subdraw's own
			// registers are live, so resolve it here, before the copy and before
			// the pass opens.
			if (prepared.persistent_data)
			{
				u32 resolved = 0;

				// The range is cached on the block (`calculate_required_range`), so the
				// pointer is non-const even though the walk only reads the result.
				for (rsx::interleaved_range_info* block : frame.vertex_layout.interleaved_blocks)
				{
					if (!block->attribute_stride || !block->real_offset_address)
					{
						continue;
					}

					const auto range = block->calculate_required_range(prepared.vertex_base, prepared.vertex_count);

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

					// A masked guest address can name a span that wraps the 32-bit
					// window.  Clamp to the bytes that remain and let the range's own
					// validity decide whether to invalidate at all.
					// L-23: the guest window ends at 4 GiB, not at 0xFFFFFFFF, so the
					// last byte at 0xFFFFFFFF was excluded.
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

				// TODO(excise): level 2; the count proves the prepare resolved a real
				// draw's spans, which separates "no fault" from "no read".
				MTL_PROBE_TOTAL(2, "draw/vertex ranges resolved", resolved);
			}

			if (prepared.persistent_data || prepared.volatile_data)
			{
				// TODO(excise): level 1; block timer.
				MTL_PERF_SCOPE(1, "draw/vertex upload");
				RSX(m_ctx)->GRAPH_frontend().write_vertex_data_to_memory(frame.vertex_layout, prepared.vertex_base,
					prepared.vertex_count, prepared.persistent_data, prepared.volatile_data);
			}

			m_ctx->stats.vertex_upload_time += m_profiler.duration();

			prepared.valid = true;
			m_prepared_subdraws.push_back(std::move(prepared));
			++sub_index;

			if (!advance_subdraw())
			{
				break;
			}
		}

		// The encode loop walks the same clause again; the staging above advanced
		// only the dependency iterators, so the range walk starts from the first
		// subdraw.
		draw_call.begin();
	}


	bool MTLGSRender::end_draw()
	{
		// TODO(excise): level 1; block timer.
		MTL_PERF_SCOPE(1, "frame/end");

		// The core decoded the draw state, resolved the samplers and the programs,
		// and moved the pipeline bits into draw_state.dirty before this hook.  The
		// framebuffer is bound and a skipped draw never reaches here.
		if (!m_frame_resources)
		{
			return false;
		}

		frame_resources& frame = *m_frame_resources;
		auto& draw_call = m_ctx->register_state->current_draw_clause;

		// end_draw owns the draw clause's state machine for this frame: every
		// range-relative query below (the F6 pre-invalidation, the probe
		// diagnostics and emit_geometry) needs the clause begun first.  begin()
		// only resets the iterators; next()/end() still walk the ranges as before.
		draw_call.begin();

		// N14/R3-19: the core's bind_framebuffer fast path returns before calling
		// on_framebuffer_bound when the context and the config are unchanged, so a
		// blit into a bound target can leave `require_unresolve` set without the
		// bind hook observing it.  Test the flag at draw begin, before any pass
		// opens, exactly as VKDraw.cpp:1333-1342 does.  On the common path the
		// barrier is a flag test.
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

		// F6: the CPU reads the index array and the fragment ucode inside
		// emit_geometry, which runs while the render encoder is open.  A read that lands on a protected page flushes a section there,
		// ends the encoder and forces the restart path.  Resolve those guest ranges
		// now, before any pass opens: the texture cache flushes any CPU-written
		// section while the boundary is still clean, and the reads below cannot
		// fault.  The vertex attributes are copied into a ring before the pass
		// opens, so they are not part of this set either.
		{
			const auto pre_invalidate = [&](const void* data, usz size)
			{
				if (!data || !size || !m_frame_resources)
				{
					return;
				}

				const u32 address = static_cast<u32>(vm::get_addr(data));

				if (!address)
				{
					return;
				}

				m_frame_resources->textures.invalidate_range(m_frame_resources->recorder,
					utils::address_range32::start_length(address, static_cast<u32>(std::min<usz>(size, 0xFFFFFFFFu))),
					rsx::invalidation_cause::read);
			};

			std::visit([&](const auto& command)
			{
				using command_type = std::decay_t<decltype(command)>;

				if constexpr (std::is_same_v<command_type, rsx::draw_indexed_array_command>)
				{
					pre_invalidate(command.raw_index_buffer.data(), command.raw_index_buffer.size());
				}
			}, RSX(m_ctx)->GRAPH_frontend().get_draw_command(*m_ctx->register_state));

			// The vertex program's `data` is a host-side copy the core already made,
			// so only the fragment ucode is still a guest read here.
			pre_invalidate(m_ctx->program.fragment_program.get_data(), m_ctx->program.fragment_program.ucode_length);

			// The texture uploads are not part of this set: the core resolves them
			// through resolve_sampler_state() before this call, so their guest reads
			// already happen with no pass open.  The constants are host copies the
			// register decoder maintains (`NV47/HW/context.h:18`), so they are not
			// guest reads either.
		}

		// The core's resolve_scissor already intersected the viewport, clamped to the
		// window and marked the invalid case.
		const areau scissor_region = scaled_scissor(m_ctx->draw_state.scissor, m_ctx->fb.layout,
			RSX(m_ctx)->resolution_scaling_config);

		// EXCISE-BEGIN draw-report-bools
		static bool diagnostic_program_reported = false;
		static bool diagnostic_pipeline_reported = false;
		static bool diagnostic_pass_reported = false;
		// EXCISE-END draw-report-bools

		// The programs of this draw.  The core resolved both, and the texture units
		// resolved before them.
		// EXCISE-BEGIN draw-counter
		static u32 diagnostic_draws = 0;
		// EXCISE-END draw-counter

		// TODO(excise): level 2; the draw stream is counted and classified here.
		MTL_PROBE_LATCH(2, "draw/record");
		MTL_PROBE_HISTOGRAM(2, "draw primitive", static_cast<u32>(draw_call.primitive), "rsx primitive");

#if MTL_DEBUG_LOGS
		// The per-draw trace is the largest trace source of the backend, so it prints
		// for a bounded prefix of the run and never again.  The counters and the
		// histograms above carry the rest of the draw stream (anti-flood rule).
		// TODO(excise): level 3; MTL_PROBE_VARIANT=draws-all raises the detailed
		// cap to 64, and draws-sampled=N logs every Nth draw beyond it, so the
		// recovered stream after the video hole is visible.
		static const u32 diagnostic_draw_trace_limit = probe::variant("draws-all") ? 64u : 16u;
		static const u32 diagnostic_draw_sample = []
		{
			const std::string arg = probe::variant_arg("draws-sampled");
			return arg.empty() ? 0u : static_cast<u32>(std::strtoul(arg.c_str(), nullptr, 10));
		}();
		const bool diagnostic_draw_traced = diagnostic_draws < diagnostic_draw_trace_limit ||
			(diagnostic_draw_sample && diagnostic_draws % diagnostic_draw_sample == 0);

		if (diagnostic_draw_traced)
		{
			char units[512] = {};
			u32 units_len = 0;

			for (u32 unit = 0; unit < frame.fragment_textures.size(); ++unit)
			{
				const auto& tex = m_ctx->register_state->fragment_textures[unit];

				if (!tex.enabled())
				{
					continue;
				}

				const u32 guest_address = rsx::get_address(m_ctx, tex.offset(), tex.location());
				const bool is_target =
					guest_address == m_ctx->fb.layout.color_addresses[0] ||
					guest_address == m_ctx->fb.layout.color_addresses[1] ||
					guest_address == m_ctx->fb.layout.color_addresses[2] ||
					guest_address == m_ctx->fb.layout.color_addresses[3] ||
					guest_address == m_ctx->fb.layout.zeta_address;

				const u32 remaining = (units_len < sizeof(units)) ? static_cast<u32>(sizeof(units) - units_len) : 0u;

				if (!remaining)
				{
					break;
				}

				const int written = std::snprintf(units + units_len, remaining,
					" u%u=0x%x/%x/%ux%u%s", unit, guest_address, static_cast<u32>(tex.format()),
					static_cast<u32>(tex.width()), static_cast<u32>(tex.height()), is_target ? "/target" : "");

				if (written <= 0)
				{
					break;
				}

				units_len += static_cast<u32>(written);

				if (units_len >= sizeof(units) - 64)
				{
					break;
				}
			}

			// TODO(excise): level 3; the first draws of the run.
			MTL_NOTE(3, "Metal 4: draw %u, command %u, primitive %u, inline %u, color 0x%x/0x%x/0x%x/0x%x fmt 0x%x, depth 0x%x fmt 0x%x, %ux%u, aa_mode %u, scissor (%u,%u,%u,%u), samples:%s",
				diagnostic_draws, static_cast<u32>(draw_call.command), static_cast<u32>(draw_call.primitive),
				::size32(draw_call.inline_vertex_array),
				m_ctx->fb.layout.color_addresses[0], m_ctx->fb.layout.color_addresses[1],
				m_ctx->fb.layout.color_addresses[2], m_ctx->fb.layout.color_addresses[3],
				static_cast<u32>(m_ctx->fb.layout.color_format),
				m_ctx->fb.layout.zeta_address, static_cast<u32>(m_ctx->fb.layout.depth_format),
				static_cast<u32>(m_ctx->fb.layout.width), static_cast<u32>(m_ctx->fb.layout.height),
				static_cast<u32>(m_ctx->fb.layout.aa_mode),
				scissor_region.x1, scissor_region.y1, scissor_region.width(), scissor_region.height(),
				units_len ? units : " none");
		}
#endif // MTL_DEBUG_LOGS

		// TODO(excise): level 3; the texture barrier count of the first draw.
		if (diagnostic_draws == 0)
		{
			MTL_NOTE(3, "Metal 4: stats at draw %u, texture barriers %u",
				diagnostic_draws, frame.textures.diagnostic_texture_barriers);
		}

		// EXCISE-BEGIN draw-counter-advance
		diagnostic_draws++;
		diagnostic_current_draw = diagnostic_draws - 1;
		// EXCISE-END draw-counter-advance

#if MTL_DEBUG_LOGS
		// TODO(excise): level 5; the RCA pack's per-draw census: every enabled
		// fragment unit of every draw is noted, so a failing frame always has its
		// upload/sample history.  The dump-tex arm writes the named guest address'
		// full region here as well, bypassing the dedupe keys and the budgets of the
		// sampled-image path (its own budget applies).
		if (probe::at_least(5))
		{
			const auto& fbl = m_ctx->fb.layout;

			for (u32 unit = 0; unit < frame.fragment_textures.size(); ++unit)
			{
				const auto& tex = m_ctx->register_state->fragment_textures[unit];

				if (!tex.enabled())
				{
					continue;
				}

				const u32 guest_address = rsx::get_address(m_ctx, tex.offset(), tex.location());

				if (!guest_address)
				{
					continue;
				}

				if (guest_address == fbl.color_addresses[0] || guest_address == fbl.color_addresses[1] ||
					guest_address == fbl.color_addresses[2] || guest_address == fbl.color_addresses[3] ||
					guest_address == fbl.zeta_address)
				{
					// A unit sampling its own draw's target is the paint/reflection
					// identity-split class.
					probe::census_note_hazard(guest_address);
				}

				probe::census_note_sample(guest_address);

				if (probe::dump_tex_match(guest_address))
				{
					const u32 gcm_format = static_cast<u32>(tex.format()) & ~(CELL_GCM_TEXTURE_LN | CELL_GCM_TEXTURE_UN);
					const u32 block = rsx::get_format_block_size_in_bytes(gcm_format);
					const u32 block_texels = rsx::get_format_block_size_in_texel(gcm_format);

					if (!block || !block_texels)
					{
						continue;
					}

					const u32 width_in_blocks = (static_cast<u32>(tex.width()) + block_texels - 1) / block_texels;
					const u32 height_in_blocks = (static_cast<u32>(tex.height()) + block_texels - 1) / block_texels;
					const u64 length = static_cast<u64>(width_in_blocks) * height_in_blocks * block;

					if (length && probe::dump_tex_take(length))
					{
						char path[512];
						std::snprintf(path, sizeof(path), "%s/dump-tex-draw%u-unit%u-addr%x-fmt%x-%ux%u.bin",
							probe::dump_directory(), diagnostic_current_draw, unit, guest_address, gcm_format,
							static_cast<u32>(tex.width()), static_cast<u32>(tex.height()));

						if (const auto* words = vm::get_super_ptr<u8>(guest_address))
						{
							if (std::FILE* out = std::fopen(path, "wb"))
							{
								std::fwrite(words, 1, length, out);
								std::fclose(out);
								MTL_NOTE(5, "Metal 4: dump-tex draw %u unit %u path %s, %llu bytes",
									diagnostic_current_draw, unit, path, static_cast<unsigned long long>(length));
							}
						}
					}
				}
			}
		}
#endif

		// TODO(excise): level 5; MTL_PROBE_ONLY_DRAW.  The named draws are encoded;
		// every other draw is counted and dropped, so the target after the run
		// holds exactly the named draws' contribution.  The draw id is the one the
		// 'draw <n>' lines and the per-draw records carry.
		if (const auto only_draw = diagnostic_only_draw(); only_draw.set &&
			(diagnostic_current_draw < only_draw.lo || diagnostic_current_draw > only_draw.hi))
		{
			return true;
		}

#if MTL_DEBUG_LOGS
		// TODO(excise): level 3; the texture units of the first draws, with a scan.
		// M-17: only the probe level that asks for the scan pays for it.
		if (probe::at_least(3) && diagnostic_draws < 24)
		{
			for (u32 unit = 0; unit < frame.fragment_textures.size(); ++unit)
			{
				const auto& tex = m_ctx->register_state->fragment_textures[unit];

				if (!tex.enabled())
				{
					continue;
				}

				const u32 guest_address = rsx::get_address(m_ctx, tex.offset(), tex.location());
				u32 nonzero = 0;
				const auto* words_at = vm::get_super_ptr<u32>(guest_address);

				for (u32 word = 0; word < 1024; ++word)
				{
					nonzero += (static_cast<u32>(words_at[word]) != 0u);
				}

				// TODO(excise): level 3; per-event trace line.
				MTL_NOTE(3, "Metal 4: unit %u, address 0x%x, location %u, format 0x%x, %ux%u, nonzero %u/1024",
					unit, guest_address, static_cast<u32>(tex.location()), static_cast<u32>(tex.format()),
					static_cast<u32>(tex.width()), static_cast<u32>(tex.height()), nonzero);
			}
		}

		if (diagnostic_draws % 30 == 0)
		{
			static u32 diagnostic_samples[64] = {};
			static u32 diagnostic_sample_count = 0;

			for (u32 unit = 0; unit < frame.fragment_textures.size() && diagnostic_sample_count < 64; ++unit)
			{
				const auto& tex = m_ctx->register_state->fragment_textures[unit];

				if (!tex.enabled())
				{
					continue;
				}

				const u32 guest_address = rsx::get_address(m_ctx, tex.offset(), tex.location());
				const u32 gcm_format = static_cast<u32>(tex.format()) & ~(CELL_GCM_TEXTURE_LN | CELL_GCM_TEXTURE_UN);
				const u32 block = rsx::get_format_block_size_in_bytes(gcm_format);
				// A compressed format stores a 4x4 block in `block` bytes, so the
				// extent is in blocks and the byte span is block_count * block_size.
				// Multiplying the texel extent by the block size over-reads by 16x.
				const u32 block_texels = rsx::get_format_block_size_in_texel(gcm_format);
				const u32 width_in_blocks = (static_cast<u32>(tex.width()) + block_texels - 1) / block_texels;
				const u32 height_in_blocks = (static_cast<u32>(tex.height()) + block_texels - 1) / block_texels;
				const u32 length = width_in_blocks * height_in_blocks * block;

				if (!guest_address || !block || !length)
				{
					continue;
				}

				if (m_fs_sampler_descriptors[unit] && diagnostic_sampled_count <= 8)
				{
					auto* descriptor = static_cast<texture_cache::sampled_image_descriptor*>(m_fs_sampler_descriptors[unit].get());

					if (descriptor && descriptor->image_handle)
					{
						u32 slot = diagnostic_sampled_count;

						for (u32 i = 0; i < diagnostic_sampled_count; ++i)
						{
							if (diagnostic_sampled_address[i] == guest_address)
							{
								slot = i;
								break;
							}
						}

						if (slot == diagnostic_sampled_count && diagnostic_sampled_count < 8)
						{
							diagnostic_sampled_count++;
						}

						if (slot < 8)
						{
							diagnostic_sampled_address[slot] = guest_address;
							diagnostic_sampled_image[slot] = descriptor->image_handle->value();
							diagnostic_sampled_context[slot] = static_cast<u32>(descriptor->upload_context);
						}
					}
				}

				bool seen = false;

				for (u32 i = 0; i < diagnostic_sample_count; ++i)
				{
					seen = seen || (diagnostic_samples[i] == guest_address);
				}

				if (seen)
				{
					continue;
				}

				diagnostic_samples[diagnostic_sample_count++] = guest_address;

				// M-17: the scan and the byte dump are the expensive half of the
				// diagnostic, so they run only at the level that asks for a dump.
				if (probe::at_least(5))
				{
					// The whole range is scanned, not just its head: a readable head says
					// nothing about the texels the shader actually reads.
					const u32 total_words = length / 4u;
					const u32 stride = std::max<u32>(1u, total_words / 8192u);
					u32 nonzero = 0;
					u32 scanned = 0;
					const auto* words_at = vm::get_super_ptr<u32>(guest_address);

					for (u32 word = 0; word < total_words; word += stride)
					{
						nonzero += (static_cast<u32>(words_at[word]) != 0u);
						scanned++;
					}

					char path[512];
					std::snprintf(path, sizeof(path), "%s/sample-%u-draw%u-addr%x-fmt%x-%ux%u.bin",
						probe::dump_directory(), diagnostic_sample_count, diagnostic_draws, guest_address, gcm_format,
						static_cast<u32>(tex.width()), static_cast<u32>(tex.height()));

					if (std::FILE* out = std::fopen(path, "wb"))
					{
						std::fwrite(vm::get_super_ptr<u8>(guest_address), 1, length, out);
						std::fclose(out);
					}

					// TODO(excise): level 5; sampled byte dump.
					MTL_NOTE(5, "Metal 4: sample %u at draw %u, address 0x%x, format 0x%x, %ux%u, bytes %u, nonzero %u of %u scanned (stride %u)",
						diagnostic_sample_count, diagnostic_draws, guest_address, gcm_format,
						static_cast<u32>(tex.width()), static_cast<u32>(tex.height()), length, nonzero, scanned, stride);
				}

				// The region descriptor uses the effective pitch: a swizzled texture
				// has no guest pitch, and upload_texture substitutes the packed pitch
				// (texture_cache.h:3110-3127).  The width is expressed in block units
				// so the byte span is exact for a compressed format too.
				const bool swizzled = !(tex.format() & CELL_GCM_TEXTURE_LN);
				const u32 packed_pitch = rsx::get_format_packed_pitch(gcm_format,
					static_cast<u16>(tex.width()), !tex.border_type(), swizzled);
				const u32 effective_pitch = swizzled
					? packed_pitch
					: (tex.pitch() ? tex.pitch() : packed_pitch);

				// M-17: a diagnostics scan must not flush or invalidate the surface it
				// describes, so it takes the read-only form of the lookup.
				const auto overlaps = frame.cache.get_merged_texture_memory_region(frame.recorder,
					guest_address, width_in_blocks, height_in_blocks,
					effective_pitch, static_cast<u8>(block), rsx::surface_access::shader_read, false);

				// TODO(excise): level 3; per-event trace line.
				MTL_NOTE(3, "Metal 4: store lookup for 0x%x, bound %u, overlaps %u",
					guest_address, frame.cache.address_is_bound(guest_address) ? 1u : 0u,
					static_cast<u32>(overlaps.size()));

				for (u32 slot = 0; slot < overlaps.size(); ++slot)
				{
					const auto& overlap = overlaps[slot];
					auto* surface = overlap.surface;

					if (!surface)
					{
						continue;
					}

					// The entry the search returned, with the state test that decides
					// whether the sampler is allowed to use it.
					// TODO(excise): level 5; sampled byte dump.
					MTL_NOTE(5, "Metal 4: overlap %u for 0x%x, base 0x%x, %ux%u pitch %u bpp %u, depth %u, clipped %u, reloaded %u, test %u, needs upload %u, write through %u, src %u,%u %ux%u, dst %u,%u %ux%u",
						slot, guest_address, overlap.base_address,
						static_cast<u32>(surface->width()), static_cast<u32>(surface->height()),
						surface->get_rsx_pitch(), surface->get_bpp(),
						overlap.is_depth ? 1u : 0u, overlap.is_clipped ? 1u : 0u, overlap.is_reloaded ? 1u : 0u,
						surface->test() ? 1u : 0u, surface->needs_cpu_upload() ? 1u : 0u, surface->write_through() ? 1u : 0u,
						static_cast<u32>(overlap.src_area.x), static_cast<u32>(overlap.src_area.y),
						static_cast<u32>(overlap.src_area.width), static_cast<u32>(overlap.src_area.height),
						static_cast<u32>(overlap.dst_area.x), static_cast<u32>(overlap.dst_area.y),
						static_cast<u32>(overlap.dst_area.width), static_cast<u32>(overlap.dst_area.height));
				}
			}
		}
#endif // MTL_DEBUG_LOGS

		if (m_ctx->program.vertex_program.data.empty() || !m_ctx->program.fragment_program.ucode_length)
		{
			// TODO(excise): level 2; report the empty program once per run.
			if (!diagnostic_program_reported)
			{
				diagnostic_program_reported = true;
				rsx_log.error("Metal 4: the draw has no program (vertex bytes %u, fragment words %u)",
					static_cast<u32>(m_ctx->program.vertex_program.data.size()), m_ctx->program.fragment_program.ucode_length);
			}

			return false;
		}

		const surface_state surface = capture_surface_state(*m_ctx);
		pipeline_properties properties = capture_pipeline_properties(*m_ctx, surface, m_ctx->program.vertex_program);

		// TODO(excise): level 2; the classified draw state, one row per draw.
		MTL_PROBE_HISTOGRAM(2, "draw topology", static_cast<u32>(properties.input_primitive_topology), "topology");
		MTL_PROBE_HISTOGRAM(2, "draw sample count", properties.sample_count, "samples");
		MTL_PROBE_HISTOGRAM(2, "draw color format", static_cast<u32>(surface.color_format), "gcm color format");
		MTL_PROBE_HISTOGRAM(2, "draw depth format", static_cast<u32>(surface.depth_format), "gcm depth format");
		MTL_PROBE_HISTOGRAM(2, "draw write mask", static_cast<u32>(properties.write_mask[0]), "write mask 0");
		// TODO(excise): level 3; the programs of this draw.  A program changes more
		// often than a format does, so the lookup stays off the level-2 path, which
		// is the performance path.
		MTL_PROBE_HISTOGRAM(3, "draw vertex program", m_ctx->program.vp_metadata.ucode_hash, "vertex ucode hash");
		MTL_PROBE_HISTOGRAM(3, "draw fragment program", m_ctx->program.fp_metadata.ucode_hash, "fragment ucode hash");

#if MTL_DEBUG_LOGS
		// TODO(excise): level 5; a content trigger opens the window before the
		// draw-state block below, so the matching draw itself is described.

		// TODO(excise): level 3; the draw-state block, for the first draws and the
		// capture frame.
		if (diagnostic_draws < 9 || diagnostic_capture_active())
		{
			dump_draw_state(*m_ctx, diagnostic_draws - 1, surface, properties, frame.attachments, m_ctx->fb.layout, scissor_region,
				frame.resources.supports_bc_texture_compression());
		}
#endif // MTL_DEBUG_LOGS

		// The shader mode chooses how a first-use miss is covered.  The interpreter
		// renders the clause through the shared body while the real pipeline links;
		// `interpreter_only` never builds a real program at all
		// (LLD-shader-interpreter.md §10).
		const shader_mode shadermode = g_cfg.video.shadermode.get();
		// §10.2: the Metal Interpreter Mode setting can switch the hybrid cover off
		// without changing the shared Shader Mode; off means the Vulkan "Async (no
		// interpreter)" contract.
		// `interpreter_only` has no real program to fall back to, so the Metal mode
		// only gates the hybrid cover of `async_with_interpreter`.  Gating it here
		// for both would leave an Interpreter Only session with no pipeline at all.
		const bool interpreter_enabled =
			shadermode == shader_mode::interpreter_only ||
			(shadermode == shader_mode::async_with_interpreter &&
				g_cfg.video.metal_interpreter_mode == metal_interpreter_mode::hybrid);
		const bool interpreter_only = shadermode == shader_mode::interpreter_only;

		interpreter_request interpreted_request;
		std::shared_ptr<const interpreter_pipeline> interpreted;

		const pipeline* program = nullptr;
		const vertex_program* compiled_vertex = nullptr;
		const fragment_program* compiled_fragment = nullptr;
		bool use_interpreter = false;

		// The real pipeline is resolved first.  The interpreter is a cover for a
		// real-pipeline miss, so a ready pipeline never pays for a request, a
		// cache probe, or a link (C17; VKDraw.cpp:572-590).
		//
		// A first-use miss yields once while the registry links.  A real build is
		// synchronous only for the two non-async modes and the interpreter-only
		// fallback (which means the interpreter rejected the program or its link
		// failed).
		//
		// The interpreter does not emulate the depth range
		// (MTLShaderInterpreter.cpp, the rejection set), so a program that needs
		// it has no cover for an async first-use miss: the draw would yield and
		// drop a frame's worth of geometry.  Vulkan compiles those programs
		// synchronously for the same reason (VKGSRender.cpp:2045-2047).
		const bool compile_async = shadermode != shader_mode::recompiler &&
		                           !(m_ctx->program.fragment_program.ctrl & RSX_SHADER_CONTROL_EMULATE_DEPTH_RANGE);

		// Metal has no depth-bounds or sample-mask pipeline field, so the fragment
		// stage emulates them.  Both cost hidden-surface removal, so the draw's
		// program key carries a bit for each only when this draw needs it (N4).
		// The copy is the cache key; the shared guest program is left untouched.
		RSXFragmentProgram fragment_key = m_ctx->program.fragment_program;
		if (m_ctx->draw_state.depth_stencil.depth_bounds_test_enabled && frame.attachments.has_depth())
		{
			// M-12: the emulated test reads the *stored* depth from the depth mirror,
			// so the draw needs a depth attachment to mirror.  With none the hardware
			// test leaves the coverage mask untouched, which is what happens here.
			fragment_key.ctrl |= RSX_SHADER_CONTROL_DEPTH_BOUNDS_EMULATION;
		}
		// The guest bit can be set while the bound surface is still single-sample;
		// a mask write on a one-sample target has no effect but still forces the
		// shader variant and costs hidden-surface removal (R3-13).
		if (m_ctx->draw_state.multisample.msaa_enabled &&
			m_ctx->fb.layout.aa_mode != rsx::surface_antialiasing::center_1_sample &&
			m_ctx->draw_state.multisample.sample_mask != 0xFFFF)
		{
			fragment_key.ctrl |= RSX_SHADER_CONTROL_SAMPLE_MASK_EMULATION;
		}

		// The hint returns the previously compiled fragment program without
		// comparing keys, and a draw-state group change does not clear it.  The N4
		// bits are not part of the guest program, so a toggle between draws has to
		// invalidate it here or the old variant is reused (R3-8).
		const u32 emulation_bits = fragment_key.ctrl &
			(RSX_SHADER_CONTROL_DEPTH_BOUNDS_EMULATION | RSX_SHADER_CONTROL_SAMPLE_MASK_EMULATION);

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
			// raised here, exactly as the Vulkan path does it (VKGSRender.cpp:2058-2069).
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

		// N20: what the interpreter said about this request.  `pending` is the only
		// state interpreter-only mode may wait on; a refusal or a failed link is
		// what the synchronous real build covers.
		interpreter_status interpreter_state = interpreter_status::refused;
		bool interpreter_requested = false;
		pipeline_properties interpreter_properties = properties;

		if (interpreter_only || !program || !program->state)
		{
			// Only a miss reaches the interpreter.  `try_get` queues a first-use
			// library or link on the compiler and reports `pending` without
			// waiting, so the RSX thread never stalls here (C17/C26).
			if (interpreter_enabled &&
				frame.interpreter.build_request(*m_ctx, m_ctx->program.vertex_program, m_ctx->program.fragment_program,
					m_ctx->program.vp_metadata, m_ctx->program.fp_metadata, interpreted_request))
			{
				interpreter_requested = true;

				// The interpreter declares only the outputs it writes.  The real
				// pipeline still sees the unmodified mask, so the trim is a copy.
				for (u32 index = interpreted_request.output_count; index < interpreter_properties.write_mask.size(); ++index)
				{
					interpreter_properties.write_mask[index] = MTL::ColorWriteMaskNone;
				}

				interpreter_state = frame.interpreter.try_get(interpreted_request, interpreter_properties, interpreted);

				// TODO(excise): level 2; the source is eligible but its pipeline is
				// not ready yet, so this draw takes the real-pipeline path or the
				// skip.
				if (interpreter_state != interpreter_status::ready)
				{
					MTL_PROBE_LATCH(2, "interpreter/pipeline not ready");
				}
			}
		}

		if (interpreter_only && !(program && program->state) && interpreter_state != interpreter_status::ready)
		{
			// LLD §10.4: interpreter-only keeps the no-skip guarantee.  A pending
			// link is waited for (bounded) so the real shader is not compiled on
			// the RSX thread; only a refused or permanently failed request builds
			// the real pipeline synchronously (N20).
			if (interpreter_requested && interpreter_state == interpreter_status::pending)
			{
				interpreter_state = frame.interpreter.wait(interpreted_request, interpreter_properties,
					interpreted, std::chrono::milliseconds(2000));
			}

			if (interpreter_state != interpreter_status::ready)
			{
				build_real(false);
			}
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
			// TODO(excise): level 2; only the shader-failure probe reads it.
			const bool diagnostic_failed = compiled_vertex && compiled_fragment &&
			                    frame.jobs.permanently_failed(compiled_vertex->id, compiled_fragment->id, properties);

			// TODO(excise): level 2; distinguish an in-flight link from a failed one.
			if (diagnostic_failed)
			{
				MTL_PROBE_LATCH(2, "draw/skipped pipeline failed");
			}
			else
			{
				MTL_PROBE_LATCH(2, "draw/skipped pipeline pending");
			}

			// TODO(excise): level 2; report the failed pipeline once per run.
			if (diagnostic_failed && !diagnostic_pipeline_reported)
			{
				diagnostic_pipeline_reported = true;
				rsx_log.error("Metal 4: the program cache returned no pipeline");
			}

			// The host miss contract yields once; the link is on Metal's compiler
			// threads.  Do not drain here: the next end()/begin() publishes.
			mtl::stats::get().draws_skipped_compiling.fetch_add(1, std::memory_order_relaxed);
			std::this_thread::yield();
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

		// QW2/P-1: the interpreter and the recompiler read the same ABI blocks,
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
		// program for the same reason (ProgramStateCache.h:141).
		if (frame.interpreter_active != use_interpreter ||
			(!use_interpreter && frame.compiled_fragment != compiled_fragment))
		{
			frame.fragment_constants_valid = false;
		}

		frame.interpreter_active = use_interpreter;

		// TODO(excise): level 2; which cover this draw used.  One latch per branch,
		// because a latch registers its name once per call site.
		if (use_interpreter)
		{
			MTL_PROBE_LATCH(2, "draw/interpreter");
			mtl::stats::get().interpreter_draws.fetch_add(1, std::memory_order_relaxed);
		}
		else
		{
			MTL_PROBE_LATCH(2, "draw/recompiler");
		}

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
			// (VKShaderInterpreter.cpp:2255-2293).
			byte_ring& ring = frame.constants.instruction_ring();

			const u64 vertex_key = static_cast<u64>(m_ctx->program.vp_metadata.ucode_hash) ^
				(static_cast<u64>(m_ctx->program.vertex_program.base_address) << 32) ^
				(static_cast<u64>(m_ctx->program.vertex_program.entry) << 16) ^
				static_cast<u64>(m_ctx->program.vertex_program.output_mask) ^
				(static_cast<u64>(m_ctx->program.vp_metadata.ucode_length) << 48) ^
				static_cast<u64>(m_ctx->register_state->two_side_light_en());

			// QW6/P-8: the block a program resolves to is stable within a frame,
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

			const u64 fragment_key = static_cast<u64>(m_ctx->program.fp_metadata.ucode_hash) ^
				(static_cast<u64>(m_ctx->register_state->shader_control()) << 32) ^
				(static_cast<u64>(m_ctx->program.fragment_program.texture_state.texture_dimensions) << 48) ^
				(static_cast<u64>(m_ctx->program.fp_metadata.program_ucode_length) << 24) ^
				(static_cast<u64>(resident) << 40);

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
				const u64 block_size = 16 + m_ctx->program.fp_metadata.program_ucode_length;
				u32 offset = 0;
				void* block = ring.alloc(block_size, offset, 256);

				if (!block)
				{
					note_draw_dropped("interpreter-fragment");
					rsx_log.error("Metal: interpreter fragment instruction ring exhausted");
					return false;
				}

				u32* header = static_cast<u32*>(block);
				header[0] = m_ctx->register_state->shader_control();
				header[1] = m_ctx->program.fragment_program.texture_state.texture_dimensions;
				header[2] = resident;
				header[3] = 0;
				std::memcpy(static_cast<std::byte*>(block) + 16, m_ctx->program.fragment_program.get_data(), m_ctx->program.fp_metadata.program_ucode_length);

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

#if MTL_DEBUG_LOGS
		// TODO(excise): level 3; the census row of this draw.  It needs the
		// compiled ids, which are only known after the pipeline resolves, and it
		// runs before the draw is encoded so its first draw is this one.
		diagnostic_census_draw(*m_ctx, diagnostic_current_draw,
			compiled_vertex ? compiled_vertex->id : ~0u, m_ctx->program.vp_metadata.ucode_hash,
			compiled_fragment ? compiled_fragment->id : ~0u, m_ctx->program.fp_metadata.ucode_hash,
			use_interpreter, m_ctx->fb.layout, surface);
#endif // MTL_DEBUG_LOGS

		// The emulated depth compare and the emulated depth-bounds test (M-12) both
		// read the depth surface, which this pass also holds as its depth attachment.
		// A render pass cannot read its own attachment, so the surface is copied to a
		// mirror in its own encoder first and the shader reads the mirror
		// (REALISATION.md, "The depth/stencil-as-texture cluster").  The bounds test
		// compares that stored value, not the fragment's own depth.
		frame.depth_input = {};
		if (((m_ctx->program.fragment_program.ctrl & RSX_SHADER_CONTROL_EMULATE_DEPTH_COMPARE) ||
			m_ctx->draw_state.depth_stencil.depth_bounds_test_enabled) && frame.attachments.has_depth())
		{
			const MTL::ResourceID mirror = frame.attachments.depth()->mirror_depth(frame.recorder);
			MTL::SamplerState* sampler = frame.samplers.get(stencil_mirror_sampler());
			if (sampler && mirror._impl)
			{
				frame.depth_input = { mirror, sampler->gpuResourceID() };
			}
		}

		// C3: a draw cannot sample an attachment the open encoder is still rendering.
		// Metal has no feedback primitive and a stage barrier cannot make tile memory
		// samplable, so the encoder closes first.  The store plus the recorder's
		// boundary barrier then make the stored image legal input to the fresh pass
		// (H2).  The same-clause copy (L204) covers the case where the cache already
		// resolved the unit to a temporary: that copy closed the encoder itself.
		const auto samples_open_pass = [&]() -> bool
		{
			// C6: the attachment set the layout describes is the one the draw is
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

		// R3 step 2: stage the whole clause before the first encoder opens.  The
		// guest reads of the vertex and index copies, and the layout fill that reads
		// the live array offsets, happen here, while the recorder has no pass this
		// draw could invalidate (R3-14).
		prepare_draw_phase(draw_call.is_trivial_instanced_draw && m_config.supports_hw_instanced_rendering);

		// A copy or upload during texture resolution can have ended the encoder
		// since the top of this function; the pointer is only valid while the
		// recorder still owns it.  A copy, upload, readback, framebuffer change or a
		// re-entered slot closes the encoder behind this pointer, so the recorder is
		// the authority (C1).  The depth mirror above is one such close: it runs in
		// its own encoder.  The prepare phase can fault too, so the check runs after
		// it.
		if (frame.encoder &&
			static_cast<MTL4::CommandEncoder*>(frame.encoder) != frame.recorder.current_encoder())
		{
			frame.encoder = nullptr;
		}

		draw_pass_policy policy;
		policy.encoder_open = frame.encoder != nullptr;
		policy.recorder_owns_encoder = policy.encoder_open;
		policy.pass_key_matches = policy.encoder_open && frame.attachments.can_absorb();
		policy.samples_attachment = policy.encoder_open && samples_open_pass();

		// L-2: the split above only runs for an open encoder, but the contract it
		// enforces applies to the pass this draw is about to open as well.  The
		// shared cache copies a feedback read, so audit builds assert that no
		// referenced unit is one of the draw's own attachments.
		if (!policy.encoder_open)
		{
			AUDIT(!samples_open_pass(), "a draw samples one of its own attachments");
		}

		if (policy.samples_attachment)
		{
			MTL_PROBE_LATCH(1, "recorder/pass split feedback");
			frame.encoder = nullptr;
			policy.encoder_open = false;
			frame.recorder.close_encoder();
		}

		MTL4::RenderCommandEncoder* encoder = nullptr;

		if (policy.absorbs())
		{
			encoder = frame.encoder;
			MTL_PROBE_LATCH(1, "recorder/pass absorbed");
		}
		else
		{
			encoder = frame.attachments.open_pass(frame.recorder, 0, surface);

			if (!encoder)
			{
				// TODO(excise): level 2; report the failed pass once per run.
				if (!diagnostic_pass_reported)
				{
					diagnostic_pass_reported = true;
					rsx_log.error("Metal 4: the pass of the draw could not open");
				}

				// Returning false runs the NOP draw and the shared bookkeeping
				// (VKDraw.cpp:1283-1288).
				return false;
			}

			MTL_PROBE_LATCH(1, "recorder/pass opened");
			frame.encoder = encoder;

			// QW4/P-3/P-4: a new encoder starts from the default state and a null
			// argument table, so the latches must not claim otherwise even if the
			// driver reuses the previous encoder's address.
			frame.state_encoder = nullptr;
			frame.table_encoder = nullptr;
			frame.last_vertex_table = nullptr;
			frame.last_fragment_table = nullptr;

			// EXCISE-BEGIN encoder-provenance-frame-capture
			frame.encoder_stamp = frame.recorder.encoder_stamp();
			// EXCISE-END encoder-provenance-frame-capture

			// The hazard notes describe a pass, not a draw.  Within one encoder the
			// only writes are attachment writes, ordered by the hardware's defined
			// raster order, and a sampled attachment is copied before the pass opens.
			// So the notes are recorded once per pass, and the recorder's boundary
			// barrier orders the few pass transitions (C2/C6).
			record_pass_hazards(true);
		}

		// EXCISE-BEGIN encoder-provenance-draw-trace
		// TODO(excise): level 2; one line per draw, the encoder this draw will name.
		// The bind trap only fires when the recorder and the draw disagree; a fault
		// that happens while they agree still leaves the draw's encoder, its stamp
		// and the policy branch in the last line before the signal.
		{
			static u32 diagnostic_draw_serial = 0;
			++diagnostic_draw_serial;

			MTL_NOTE(2, "Metal 4: draw %u encoder %p stamp %u slot %u frame.encoder %p opened %u absorbed %u",
				diagnostic_draw_serial, static_cast<void*>(encoder), frame.encoder_stamp,
				frame.recorder.slot(), static_cast<void*>(frame.encoder),
				policy.absorbs() ? 0u : 1u, policy.absorbs() ? 1u : 0u);
		}
		// EXCISE-END encoder-provenance-draw-trace

		// The mirror copy ran in the encoder that open_pass closed, so the pass reads
		// the mirror across a queue-scope edge.
		if (frame.depth_input.texture._impl)
		{
			emit_queue_barrier(encoder, barrier_spec{ MTL::StageBlit, MTL::StageFragment, MTL4::VisibilityOptionDevice, true });
		}

		MTL::RenderPipelineState* const pipeline = use_interpreter ? interpreted->state : program->state;

		// QW4/P-3: a draw that joins the open pass re-applies only the state the
		// previous draw did not already leave on this encoder.
		const bool fresh_encoder = (encoder != frame.state_encoder);

		if (fresh_encoder || frame.last_pipeline != pipeline)
		{
			encoder->setRenderPipelineState(pipeline);
			frame.last_pipeline = pipeline;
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
			fresh_encoder ? nullptr : &frame.last_encoder_state,
			fresh_encoder ? nullptr : &frame.last_scissor);

		frame.state_encoder = encoder;
		frame.last_encoder_state = encoder_state;
		frame.last_scissor = scissor;

#if MTL_DEBUG_LOGS
		// EXCISE-BEGIN skip-fragment-program
		// TODO(excise): level 5; see diagnostic_skip_fragment_program.  Dropped
		// after the encoder state is applied and before the draw record is built, so
		// the manifest of the frame describes only the draws that were encoded.
		if (frame.compiled_fragment && diagnostic_skip_fragment_program(frame.compiled_fragment->id))
		{
			MTL_NOTE(5, "Metal 4: skip fragment program %u, draw %u", frame.compiled_fragment->id, diagnostic_current_draw);
			return true;
		}
		// EXCISE-END skip-fragment-program
#endif // MTL_DEBUG_LOGS

		// Capture what a restart of this pass needs.  The subdraw loop reads guest
		// memory (the vertex and index copies, the constants, a pipeline-dependency
		// decode), and a fault on a protected page ends this encoder; see the
		// repair in emit_geometry.
		frame.pass_surface = surface;
		frame.pass_pipeline = pipeline;
		frame.pass_encoder_state = encoder_state;
		frame.pass_scissor = scissor;
		frame.pass_restartable = true;

#if MTL_DEBUG_LOGS
		// TODO(excise): level 5; the clause-level state the per-draw record needs.
		// The pipeline is set once here, and the raster/blend/depth latches are
		// cheap, so the draw path reads them from the frame rather than repeating
		// the lookups per subdraw.
		if (probe::at_least(5))
		{
			frame.current_pipeline_state = use_interpreter ? interpreted->state : program->state;
			frame.current_pipeline_key = static_cast<u32>(m_ctx->program.vp_metadata.ucode_hash ^ (m_ctx->program.fp_metadata.ucode_hash * 0x9e3779b1ull));
			frame.current_vp_id = frame.compiled_vertex ? frame.compiled_vertex->id : 0;
			frame.current_fp_id = frame.compiled_fragment ? frame.compiled_fragment->id : 0;

			const MTL::Viewport viewport = build_viewport(encoder_state.raster_width, encoder_state.raster_height,
				0.0, 1.0);

			frame.current_viewport[0] = static_cast<f32>(viewport.originX);
			frame.current_viewport[1] = static_cast<f32>(viewport.originY);
			frame.current_viewport[2] = static_cast<f32>(viewport.width);
			frame.current_viewport[3] = static_cast<f32>(viewport.height);
			frame.current_blend_hash = hash_blend_state(capture_blend_state(*m_ctx));
			frame.current_depth_hash = static_cast<u32>(hash_depth_stencil_state(capture_depth_stencil_state(m_ctx->draw_state.depth_stencil)));
			frame.current_raster_hash = hash_raster_state(capture_raster_state(*m_ctx));
		}
#endif // MTL_DEBUG_LOGS

#if MTL_DEBUG_LOGS
		// TODO(excise): diagnostic, MTL_PROBE_VARIANT=no-cull / MTL_PROBE_VARIANT=no-depth.  A
		// captured draw whose colour output is forced still writes nothing, and
		// the fragment program, the descriptor and the vertex stream are each
		// proven, so only a raster rejection is left.  Each switch removes one
		// candidate; neither touches a shader, so no archive name carries them.
		// They apply to the capture window only, because the probe is the reader.
		if (diagnostic_capture_active())
		{
			if (probe::variant("no-cull"))
			{
				encoder->setCullMode(MTL::CullModeNone);
			}

			if (probe::variant("no-depth"))
			{
				depth_stencil_state without_depth = encoder_state.depth_stencil;
				without_depth.depth_compare = rsx::comparison_function::always;
				without_depth.depth_write = false;
				apply_depth_stencil_state(encoder, frame.depth_cache, without_depth);
			}
		}
#endif // MTL_DEBUG_LOGS

		// TODO(excise): level 2; the coordinate audit.  The clip size against the
		// attachment, and the raster modes, decide whether geometry lands as the
		// title drew it (area A and area C of the design).
		MTL_PROBE_LATCH(2, encoder_state.clip_width == m_ctx->fb.layout.width &&
			encoder_state.clip_height == m_ctx->fb.layout.height
			? "audit/clip matches target" : "audit/clip mismatches target");
		MTL_PROBE_HISTOGRAM(2, "audit fill mode", static_cast<u32>(encoder_state.fill_mode), "triangle fill mode");
		MTL_PROBE_HISTOGRAM(2, "audit cull mode", static_cast<u32>(encoder_state.cull_mode), "cull mode");
		MTL_PROBE_HISTOGRAM(2, "audit winding", static_cast<u32>(encoder_state.winding), "winding");

#if MTL_DEBUG_LOGS
		// TODO(excise): level 3; the viewport audit of the first draws of the run
		// and of every draw of a capture window.  A captured draw that writes
		// nothing is judged by the viewport, the cull mode and the winding it
		// actually encoded, not by the register the state dump reports.
		static u32 diagnostic_viewports = 0;
		const bool diagnostic_viewport_due = diagnostic_viewports < 8 || diagnostic_capture_active();
		++diagnostic_viewports;

		if (diagnostic_viewport_due)
		{
			const MTL::Viewport viewport = build_viewport(encoder_state.raster_width, encoder_state.raster_height,
				0.0, 1.0);

			MTL_NOTE(3, "Metal 4: viewport %u, origin %.1f %.1f size %.1f %.1f z %.4f %.4f, scissor %u %u %ux%u, clip %ux%u, cull %u winding %u fill %u depthclip %u",
				diagnostic_viewports, viewport.originX, viewport.originY, viewport.width, viewport.height, viewport.znear, viewport.zfar,
				static_cast<u32>(scissor.x), static_cast<u32>(scissor.y), static_cast<u32>(scissor.width), static_cast<u32>(scissor.height),
				static_cast<u32>(encoder_state.clip_width), static_cast<u32>(encoder_state.clip_height),
				static_cast<u32>(encoder_state.cull_mode), static_cast<u32>(encoder_state.winding),
				static_cast<u32>(encoder_state.fill_mode), static_cast<u32>(encoder_state.depth_clip_mode));
		}
#endif // MTL_DEBUG_LOGS

		// The indexed-constant tables of a hardware-instanced draw.  The shared
		// helper replays the clause, so it runs before the subdraw loop
		// (RSXDrawCommands.cpp:743-751).
		frame.draw_dropped = false;

		if (m_ctx->program.vertex_program.ctrl & RSX_SHADER_CONTROL_INSTANCED_CONSTANTS)
		{
			// N29: the shared filler writes through whatever the callback returns,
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
			// (RSXDrawCommands.cpp:752-754).  The compiled program supplies the
			// relocation table, so the instance tables stride like the shader
			// (RSXDrawCommands.cpp:755-756; VKGSRender.cpp:2167-2168).
			RSX(m_ctx)->GRAPH_frontend().fill_constants_instancing_buffer(lookup, constants, frame.compiled_vertex);

			if (frame.draw_dropped)
			{
				// Nothing encodes the missing tables; the scratch write is discarded.
				return false;
			}
		}
		else
		{
			frame.instancing_lookup = 0;
			frame.instancing_constants = 0;
		}

#if MTL_DEBUG_LOGS
		// TODO(excise): level 3; the overlay shortlist.  A draw of at most six
		// vertices whose scissor covers at least half the clip area is a full-screen
		// or panel-scale candidate, which is what an overlay/haze/composite looks
		// like.  The line prints the draw id, the programs, the blend mask, the
		// coverage and every referenced unit with its guest address and host image
		// id, which is the whole hunt for a screen-space draw in one grep.  Log
		// only; nothing about the frame changes.
		// This runs after draw_call.begin(): the clause is post-compile until
		// then (current_range_index == ~0u) and every range-relative query
		// ensures on that, which killed the run at the first draw whenever
		// MTL_PROBE>=3 (L198).
		if (probe::at_least(3))
		{
			const u32 elements = draw_call.get_elements_count();
			const u64 clip_width = std::max(1u, static_cast<u32>(m_ctx->fb.layout.width));
			const u64 clip_height = std::max(1u, static_cast<u32>(m_ctx->fb.layout.height));
			const u64 covered = static_cast<u64>(scissor_region.width()) * scissor_region.height() * 100u / (clip_width * clip_height);

			if (elements <= 6 && covered >= 50)
			{
				static u32 diagnostic_quads_logged = 0;

				if (diagnostic_quads_logged < 128)
				{
					++diagnostic_quads_logged;

					char units[512] = {};
					usz units_len = 0;

					for (u32 unit = 0; unit < frame.fragment_textures.size(); ++unit)
					{
						const auto& tex = m_ctx->register_state->fragment_textures[unit];

						if (!tex.enabled())
						{
							continue;
						}

						const u32 guest_address = rsx::get_address(m_ctx, tex.offset(), tex.location());
						const u64 image = frame.fragment_textures[unit].texture._impl;
						units_len += std::snprintf(units + units_len, units_len < std::size(units) ? std::size(units) - units_len : 0,
							" u%u=0x%x/%ux%u/id0x%llx", unit, guest_address,
							static_cast<u32>(tex.width()), static_cast<u32>(tex.height()),
							static_cast<unsigned long long>(image));

						if (units_len >= std::size(units))
						{
							units_len = std::size(units) - 1;
							break;
						}
					}

					MTL_NOTE(3, "Metal 4: quad %u, draw %u, fp 0x%llx, vp 0x%llx, primitive %u, count %u, blend 0x%02x, coverage %llu%%, scissor (%u,%u,%u,%u), units:%s",
						diagnostic_quads_logged, diagnostic_current_draw,
						static_cast<unsigned long long>(m_ctx->program.fp_metadata.ucode_hash),
						static_cast<unsigned long long>(m_ctx->program.vp_metadata.ucode_hash),
						static_cast<u32>(draw_call.primitive), elements, properties.blend.enable_mask, covered,
						static_cast<u32>(scissor_region.x1), static_cast<u32>(scissor_region.y1),
						static_cast<u32>(scissor_region.width()), static_cast<u32>(scissor_region.height()),
						units_len ? units : " none");
				}
			}
		}
#endif // MTL_DEBUG_LOGS

		// The clause was staged before the pass opened (R3-14); this loop only
		// encodes the prepared subdraws.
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

		// The pass record describes the clause that just ended.  Nothing outside
		// the subdraw loop may reopen it.
		frame.pass_restartable = false;

		// The post-draw instruments (tape, pixel probes, the first-draw dumps) read
		// the attachment after the draw, so they need the pass closed.  They are the
		// only post-draw reason to end a pass: every other draw leaves the encoder
		// open for the next one, which is where the pass count collapses (C1).
#if MTL_DEBUG_LOGS
		// M-17: the first-draw close is a diagnostic too; at the default probe
		// level the pass stays open, so the render path is the shipped one.
		const bool close_for_diagnostics = probe::tape_depth()
			|| diagnostic_capture_active()
			|| (probe::at_least(3) && diagnostic_draws < 24);
#else
		constexpr bool close_for_diagnostics = false;
#endif

		if (close_for_diagnostics)
		{
			frame.encoder = nullptr;
			frame.recorder.close_encoder();
		}

#if MTL_DEBUG_LOGS
		// TODO(excise): level 5; the tape of the images this draw sampled from the
		// bound target.  The bind recorded them and the draw's encoder is closed, so
		// the images are stable and the copy is queued without a readback.
		if (probe::tape_depth())
		{
			for (u32 binding = 0; binding < diagnostic_feedback_binding_count; ++binding)
			{
				const auto& entry = diagnostic_feedback_bindings[binding];
				diagnostic_tape_copy(frame.recorder, frame.resources, entry.image,
					entry.address, entry.draw, entry.unit, diagnostic_frame_index,
					binding + 1, false, entry.copy);
			}
		}

		// TODO(excise): level 5; the frame pixels a capture draw left behind.  The
		// patch is read after the draw, so the alpha byte says whether the draw
		// wrote the patch at all, and a patch that was already the same colour says
		// a later draw owns it.
		if (diagnostic_capture_active() && diagnostic_pixel_probes < 400000 && diagnostic_window_probes < diagnostic_window_probe_limit)
		{
			if (!diagnostic_pixel_rects_read)
			{
				diagnostic_read_pixel_rects();
			}

			if (diagnostic_pixel_rect_count)
			{
				if (auto* target = frame.attachments.color(0))
				{
					// TODO(excise): level 5; the identity of the texture the probe
					// reads.  A patch that stays at the clear value is only evidence
					// if the texture is the one the draw wrote and the one the frame
					// presents.
					if (diagnostic_window_probes == 0)
					{
						MTL_NOTE(5, "Metal 4: pixel probe target frame %llu, address 0x%x, %ux%u, format %u, pass colour attachments %u",
							static_cast<unsigned long long>(diagnostic_frame_index), target->base_addr,
							target->width(), target->height(),
							static_cast<u32>(target->pixel_format()),
							frame.attachments.color_count());
					}

					++diagnostic_pixel_probes;
					++diagnostic_window_probes;

					const u32 probe_serial = diagnostic_draws - 1;
					const u64 probe_fp = static_cast<unsigned long long>(m_ctx->program.fp_metadata.ucode_hash);
					const u64 probe_vp = static_cast<unsigned long long>(m_ctx->program.vp_metadata.ucode_hash);
					diagnostic_patch_observation observations[8] = {};
					u32 observation_count = 0;

					probe_frame_pixels(frame.recorder, frame.resources, target->value(), probe_serial, probe_fp, probe_vp,
						observations, &observation_count);

					// TODO(excise): level 5; the draw that introduces the defect.
					// A sudden rise in the patch's pure-black count is the
					// attribution, and the target plus every sampled image are
					// dumped at that draw, so the black is either in an input or
					// the shader produced it.  The previous reading is keyed by
					// the target address, because one frame reads the patch from
					// several targets and a pass change is not an increase.
					for (u32 observation_index = 0; observation_index < observation_count; ++observation_index)
					{
						const auto& observation = observations[observation_index];
						const u32 rect_index = observation.rect;

						if (rect_index >= std::size(diagnostic_patch_previous_black))
						{
							continue;
						}

						diagnostic_black_count += observation.black;

						const u32 previous = diagnostic_patch_previous_address[rect_index] == target->base_addr
							? diagnostic_patch_previous_black[rect_index] : observation.black;

						diagnostic_patch_previous_black[rect_index] = observation.black;
						diagnostic_patch_previous_address[rect_index] = target->base_addr;

						const bool jump = observation.black >= 64 && observation.black >= previous + 64;

						if (!jump || diagnostic_black_patch_dumps >= diagnostic_black_patch_dump_limit)
						{
							continue;
						}

						++diagnostic_black_patch_dumps;

						MTL_NOTE(2, "Metal 4: black patch draw %u rect %u %u,%u %ux%u, fp 0x%llx vp 0x%llx, black %u -> %u of %u, opaque %u, target 0x%x %ux%u fmt %u",
							probe_serial, rect_index, observation.x, observation.y,
							observation.width, observation.height, probe_fp, probe_vp,
							previous, observation.black, observation.pixels, observation.opaque,
							target->base_addr, target->width(), target->height(),
							static_cast<u32>(target->pixel_format()));

						// The target as the draw left it.
						dump_host_image(frame.recorder, frame.resources, target->value(), "black-target",
							probe_serial, target->base_addr);

						// Every image the draw sampled.  A black region in one of
						// these is the source; a clean set means the shader made it.
						u32 dumped = 0;

						for (u32 unit = 0; unit < m_fs_sampler_descriptors.size() && dumped < diagnostic_black_patch_image_limit; ++unit)
						{
							auto* descriptor = static_cast<texture_cache::sampled_image_descriptor*>(m_fs_sampler_descriptors[unit].get());

							if (!descriptor || !descriptor->image_handle)
							{
								continue;
							}

							MTL::Texture* sampled = descriptor->image_handle->value();

							if (!sampled)
							{
								continue;
							}

							dump_host_image(frame.recorder, frame.resources, sampled, "black-sample",
								probe_serial * 16u + unit, static_cast<u32>(descriptor->ref_address));
							++dumped;
						}
					}
				}
			}
		}
#endif // MTL_DEBUG_LOGS

#if MTL_DEBUG_LOGS
		// TODO(excise): level 5; the target and the resolve readback of a capture
		// frame.  The per-window image budget applies here too, so the deep dumps
		// stay on the frames that already carry the user's sample.
		if (diagnostic_capture_active() && (diagnostic_draws % 200) == 0 && diagnostic_image_dump_allowed())
		{
			if (auto* target = frame.attachments.color(0))
			{
				dump_host_image(frame.recorder, frame.resources, target->value(), "target", diagnostic_draws, target->base_addr);
				diagnostic_image_dumped();

				const u32 guest_address = target->base_addr;
				u32 nonzero = 0;
				const auto* words_at = vm::get_super_ptr<u32>(guest_address);

				for (u32 word = 0; word < 1024; ++word)
				{
					nonzero += (static_cast<u32>(words_at[word]) != 0u);
				}

				// TODO(excise): level 5; sampled byte dump.
				MTL_NOTE(5, "Metal 4: target %u guest bytes, address 0x%x, %ux%u, nonzero %u/1024",
					diagnostic_draws, guest_address, static_cast<u32>(target->value()->width()), static_cast<u32>(target->value()->height()), nonzero);

				// TODO(excise): level 5; sampled byte dump.
				MTL_NOTE(5, "Metal 4: target %u, address 0x%x, resolve surface %s",
					diagnostic_draws, guest_address, target->resolve_surface ? "present" : "absent");

				if (target->resolve_surface)
				{
					dump_host_image(frame.recorder, frame.resources, target->resolve_surface->value(), "resolve", diagnostic_draws, guest_address);
					diagnostic_image_dumped();
				}
			}
		}
#endif // MTL_DEBUG_LOGS

#if MTL_DEBUG_LOGS
		// TODO(excise): level 5; the world draw's own output.  The world family is
		// the one that renders dark, so its target is read back immediately after
		// the draw that wrote it, independent of the 200-draw stride above.
		if (diagnostic_capture_active() && diagnostic_world_target_dumps < 8 &&
			m_ctx->program.fragment_program.ucode_length >= 3000 && diagnostic_image_dump_allowed())
		{
			if (auto* target = frame.attachments.color(0))
			{
				++diagnostic_world_target_dumps;
				dump_host_image(frame.recorder, frame.resources, target->value(), "world-target",
					diagnostic_draws, target->base_addr);
				diagnostic_image_dumped();

				if (target->resolve_surface)
				{
					dump_host_image(frame.recorder, frame.resources, target->resolve_surface->value(),
						"world-resolve", diagnostic_draws, target->base_addr);
					diagnostic_image_dumped();
				}

				MTL_NOTE(5, "Metal 4: world target draw %u fp %u target 0x%x %ux%u fmt 0x%x samples %u resolve %s",
					diagnostic_draws, frame.current_fp_id, target->base_addr,
					target->width(), target->height(), static_cast<u32>(target->pixel_format()),
					target->value()->sampleCount(), target->resolve_surface ? "present" : "absent");
			}
		}
#endif // MTL_DEBUG_LOGS

		// The draw wrote the attachments, so the surfaces now hold the newest pixels
		// for their guest ranges.  A later sample resolves to them only if the store
		// says so: its write tag is what wins the tie against a cached copy
		// (texture_cache.h:2680, VKDraw.cpp:1424).
		frame.cache.on_write(m_ctx->fb.layout.color_write_enabled, m_ctx->fb.layout.zeta_write_enabled);

		return true;
	}
}

#endif // RSX_ENABLE_METAL4
