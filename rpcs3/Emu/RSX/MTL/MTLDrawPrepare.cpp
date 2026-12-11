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
	using namespace mtl::capture;

	namespace
	{
		// EXCISE-BEGIN only-draw-probe allow-control-flow: the probe drops every other draw and returns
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
		// EXCISE-BEGIN skip-fragment-program allow-control-flow: an early skip drops the named program before the draw is encoded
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
			mix(state.line_smooth ? 1u : 0u);
			mix(state.stipple_enabled ? 1u : 0u);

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
		// The window state lives in the capture unit so the present path reads the same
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

	#if MTL_DEBUG_LOGS
	void diagnostic_frame_opened()
	{
		++diagnostic_frame_index;

		// The census keys against the frame the draws of this frame land in.
		probe::census_note_frame(diagnostic_frame_index);

		// The fault census is only useful as a rate, so it prints on the
		// probe's 300-frame cadence as well as when a capture window closes.  The
		// print itself is level-5 gated, so a normal diagnostic run stays quiet.
		if (diagnostic_frame_index % MTL_PROBE_INTERVAL == 0)
		{
			char reason[96];
			std::snprintf(reason, sizeof(reason), "periodic window at frame %llu",
				static_cast<unsigned long long>(diagnostic_frame_index));
			probe::census_print(reason);
		}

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
	// The per-frame black tally and the feedback witness live in the capture unit,
	// because the flip resets them and the draw path fills them.  What follows are
	// its accessors, not copies: every use site keeps its name and writes the one
	// variable.
	u32& diagnostic_black_count = mtl::capture::black_count();
	// TODO(excise): level 5; a capture window may open on a frame with thousands of
	// draws (a race-start frame reached 670).  Every probe is a queue round trip,
	// so one window may spend at most this many draws: past it the run spends its
	// time waiting on a queue it has itself stalled.
	// the per-window probe limit (512 draws) widens it for one run when the patch's draw is past
	// the default prefix; the stall is then the run's cost, not a bug.
	const u32 diagnostic_window_probe_limit = probe::pixel_probe_limit();
	u32 diagnostic_window_probes = 0;
	// TODO(excise): level 5; each capture window gets its own host-dump and
	// pixel-probe budget.  A single global budget spent it in the first window.
	// The window is armed in the capture unit (the capture key is in the flip), so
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
		emit_queue_barrier(encoder, barrier_spec{ all_write_stages, MTL::StageBlit, MTL4::VisibilityOptionDevice, true });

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
		// TODO(excise): level 1; block timer.
		MTL_PERF_SCOPE(1, "draw/prepare");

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

			// TODO(excise): level 2; the count proves the pre-pass resolved a real
			// draw's spans, which separates "no fault" from "no read".
			MTL_PROBE_TOTAL(2, "draw/vertex ranges resolved", resolved);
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
		// TODO(excise): level 1; block timer.
		MTL_PERF_SCOPE(1, "frame/end");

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
		// Only the probe level that asks for the scan pays for it.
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

				// The scan and the byte dump are the expensive half of the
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
				// The width is expressed in block units
				// so the byte span is exact for a compressed format too.
				const bool swizzled = !(tex.format() & CELL_GCM_TEXTURE_LN);
				const u32 packed_pitch = rsx::get_format_packed_pitch(gcm_format,
					static_cast<u16>(tex.width()), !tex.border_type(), swizzled);
				const u32 effective_pitch = swizzled
					? packed_pitch
					: (tex.pitch() ? tex.pitch() : packed_pitch);

				// A diagnostics scan must not flush or invalidate the surface it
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

				// TODO(excise): level 2; the source is eligible but its pipeline is
				// not ready yet, so this draw takes the real-pipeline path or the
				// skip.
				if (interpreter_state != interpreter_status::ready)
				{
					MTL_PROBE_LATCH(2, "interpreter/pipeline not ready");
				}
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
			// TODO(excise): level 2; a refusal the async link will cover.
			MTL_PROBE_LATCH(2, "draw/skipped interpreter refusal");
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
					MTL_PROBE_LATCH(2, "interpreter/reanalyse mutated fragment ucode");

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

#if MTL_DEBUG_LOGS
		// TODO(excise): level 3; the census row of this draw.  It needs the
		// compiled ids, which are only known after the pipeline resolves, and it
		// runs before the draw is encoded so its first draw is this one.
		diagnostic_census_draw(*m_ctx, diagnostic_current_draw,
			compiled_vertex ? compiled_vertex->id : ~0u, m_ctx->program.vp_metadata.ucode_hash,
			compiled_fragment ? compiled_fragment->id : ~0u, m_ctx->program.fp_metadata.ucode_hash,
			use_interpreter, m_ctx->fb.layout, surface);
#endif // MTL_DEBUG_LOGS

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
				// EXCISE-BEGIN force-depth-mirror allow-control-flow: the preset reads the switch; release keeps the direct read
				return std::getenv("MTL_FORCE_DEPTH_MIRROR") != nullptr;
				// EXCISE-END force-depth-mirror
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
				//
				return false;
			}

			MTL_PROBE_LATCH(1, "recorder/pass opened");
			frame.encoder = encoder;

			// A new encoder starts from the default state and a null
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

#if MTL_DEBUG_LOGS
		// EXCISE-BEGIN skip-fragment-program allow-control-flow: an early skip drops the named program before the draw is encoded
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

		// The subdraw loop stages and encodes each subdraw inside this pass.
		// Every guest range it reads was resolved by the pre-pass above, so the
		// encoder cannot be ended from under it.  A defensive check in
		// emit_geometry drops a subdraw if one ever is.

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
		// MTL_PROBE>=3.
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
#if MTL_DEBUG_LOGS
		// The first-draw close is a diagnostic too; at the default probe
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
		//
		frame.cache.on_write(m_ctx->fb.layout.color_write_enabled, m_ctx->fb.layout.zeta_write_enabled);

		return true;
	}
}

#endif // RSX_ENABLE_METAL4
