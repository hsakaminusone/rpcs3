// The emit half of the Metal 4 draw path: emit_geometry and the encoders it
// drives — the index array and vertex stream of one subdraw, the strip and
// list writers, the pipeline binds and the draw call itself.
//
// This unit runs while the render encoder is open; the prepare half holds
// every guest read that must happen before that.  The renderer shell owns
// the device, the frame lifecycle and the context callbacks, and the draw
// path is the one place that touches the guest command stream, so the two
// are separate units.  The window-scoped diagnostic state the frame lifecycle
// also resets is shared with the present side; the budgets this file fills
// are cleared from there.

// metal-cpp is reached before the renderer header here: that header pulls in
// `using namespace gcm`, which makes Objective-C's `Method` ambiguous in a TU
// that reaches metal-cpp afterwards.
#include "MTLDevice.h"

#include "MTLGSRender.h"

#include "MTLCapture.h"
#include "MTLDiagnosticState.h"
#include "MTLFlushQueue.h"
#include "MTLWindowDiagnostics.h"
#include "MTLDrawStages.h"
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
		// a 16-bit array.  The strip array is widened instead.
		bool strip_topology(rsx::primitive_type primitive)
		{
			return primitive == rsx::primitive_type::line_strip ||
				primitive == rsx::primitive_type::triangle_strip ||
				primitive == rsx::primitive_type::quad_strip;
		}
		// Metal always restarts a strip at the maximum index and has no toggle,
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

				// Rebase while converting.  The guest adds the base and masks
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

		// The bounds of a guest index array without converting it.  The GPU
		// kernel writes the ring, but the vertex upload window is known before the
		// dispatch can be read back, so the CPU computes the same min/max the
		// untouched uploader would.  A restart value is excluded when the host draw
		// keeps it as a restart (a list compacts instead and stays on the CPU).
		std::pair<u32, u32> index_bounds_guest(std::span<const std::byte> src, u32 stride,
			bool restart_enabled, u32 restart_value, u32 empty_min)
		{
			u32 min_index = empty_min;
			u32 max_index = 0;
			const u32 count = static_cast<u32>(src.size() / stride);

			for (u32 i = 0; i < count; ++i)
			{
				u32 value;

				if (stride == 2)
				{
					be_t<u16> raw;
					std::memcpy(&raw, src.data() + i * 2, sizeof(u16));
					value = raw.value();
				}
				else
				{
					be_t<u32> raw;
					std::memcpy(&raw, src.data() + i * 4, sizeof(u32));
					value = raw.value();
				}

				if (restart_enabled && value == restart_value)
				{
					continue;
				}

				min_index = std::min(min_index, value);
				max_index = std::max(max_index, value);
			}

			return { min_index, max_index };
		}
		struct draw_command_visitor
		{
			const rsx::context& ctx;
			byte_ring& index_ring;
			const rsx::vertex_input_layout& layout;
			const bool flat;
			// A ring failure inside a visitor cannot log through the renderer,
			// so it raises this flag and the caller names the ring once.
			bool& ring_dropped;

			// When non-null, a plain indexed draw at or above the threshold
			// is converted by the GPU pre-pass and its request is appended here.
			// The encode fallback (a discarded cache) passes null and converts on
			// the CPU.  A draw below the threshold stays on the CPU because the
			// dispatch would cost more than the conversion it replaces.
			std::vector<index_conversion>* const conversions;
			command_recorder* const recorder;

			static constexpr u32 gpu_index_threshold = 2048;

			// The pre-pass is the only caller.  It stages the index array
			// into the ring once and the cached result is replayed by the encode,
			// so the guest indices are read and converted a single time per draw.
			void* alloc_index_data(u32& offset, u64 size) const
			{
				return index_ring.alloc(size, offset);
			}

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
					void* dst = alloc_index_data(offset, index_count * sizeof(u32));
					if (!dst)
					{
						// The drop is production accounting; only the latch is a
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
					result.index_cpu = static_cast<const u8*>(dst);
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

				// A split clause draws each subrange from its own byte
				// offset, and an odd 16-bit count moves the next subrange to a
				// 2-byte offset.  Metal's 16-bit out-of-bounds guarantee is not
				// documented for an offset that is not 32-bit aligned, so a u16
				// clause with subranges is widened like the strip case.
				const bool widen = type == rsx::index_array_type::u16 &&
					!ctx.register_state->restart_index_enabled() &&
					!expand &&
					(strip_topology(clause.primitive) || !clause.is_single_draw());

				// A u32 strip with restart disabled keeps 0xFFFFFFFF as a real
				// index, but Metal restarts a strip at its maximum index.  A strip
				// that names 0xFFFFFFFF is written as a list instead.  A quad strip
				// cannot be listed from index position alone on this path, so it stays
				// native and the guest's max index restarts it as before.
				//
				// A clause with subranges is converted one subrange at a time and the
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
					void* list_dst = alloc_index_data(list_offset, list_length);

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
					result.index_cpu = static_cast<const u8*>(list_dst);
					result.index_length = list_length;
					result.converted_to_list = true;
					// The converted values already include the base: they are the
					// guest vertex the strip named, masked to 20 bits.  The shader
					// must therefore not add the base a second time.
					// `index_rebase` still makes the shader offset the vertex id by
					// the baked minimum, which is the start of the upload window.
					result.index_rebase = true;
					result.vertex_index_offset = 0;
					return result;
				}

				const u32 type_size = widen ? static_cast<u32>(sizeof(u32)) : ::get_index_type_size(type);
				const u32 length = index_count * type_size;

				// A plain indexed draw converts on the GPU.  The kernel
				// exchanges the guest words into the ring, so the RSX thread only
				// scans the source for the upload window.  Expansion, the strip to
				// list conversion and a list's restart compaction stay on the CPU:
				// each changes the element count and is not a per-element map.  A
				// u16 strip keeps its restart index (Metal cuts a strip at the
				// maximum index), so only a list needs the CPU.
				const bool restart_enabled = ctx.register_state->restart_index_enabled();
				const u32 restart_value = ctx.register_state->restart_index();
				const bool restart_is_active = restart_enabled &&
					!(type == rsx::index_array_type::u16 && restart_value > 0xffffu);
				const u32 source_count = static_cast<u32>(command.raw_index_buffer.size() / ::get_index_type_size(type));

				if (conversions && recorder && recorder->can_convert_indices() &&
					!expand && source_count >= gpu_index_threshold &&
					!(restart_is_active && is_primitive_disjointed(clause.primitive)))
				{
					const auto [guest_address, is_guest] = vm::try_get_addr(command.raw_index_buffer.data());

					if (is_guest && guest_address)
					{
						u32 offset = 0;
						void* dst = alloc_index_data(offset, length);

						if (!dst)
						{
							ring_dropped = true;
							MTL_PROBE_LATCH(2, "draw/skipped ring exhausted index conversion");
							return {};
						}

						const u32 count = std::min(source_count, index_count);
						const u32 dst_stride = widen ? 4u : static_cast<u32>(::get_index_type_size(type));
						const u32 src_stride = static_cast<u32>(::get_index_type_size(type));

						const auto [min_index, max_index] = index_bounds_guest(
							command.raw_index_buffer, src_stride, restart_is_active, restart_value,
							type == rsx::index_array_type::u16 ? 0xffffu : 0xffffffffu);

						vertex_input_state result;
						result.min_index = min_index;
						result.max_index = max_index;
						result.vertex_draw_count = count;
						result.has_index_buffer = true;
						result.index_type = widen ? rsx::index_array_type::u32 : type;
						result.index_offset = offset;
						result.index_cpu = static_cast<const u8*>(dst);
						result.index_length = length;

						if (min_index > max_index || (min_index == max_index && clause.primitive != rsx::primitive_type::points))
						{
							// An empty set: nothing to draw, and no conversion to run.
							result.vertex_draw_count = 0;
							return result;
						}

						conversions->push_back(index_conversion{
							static_cast<u32>(guest_address), count, src_stride, dst_stride, offset,
							restart_is_active, restart_value });

						result.index_rebase = true;
						result.vertex_index_offset = ctx.register_state->vertex_data_base_index();
						return result;
					}
				}
				u32 offset = 0;
				void* dst = alloc_index_data(offset, length);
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
				result.index_cpu = static_cast<const u8*>(dst);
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
					void* dst = alloc_index_data(offset, index_count * sizeof(u32));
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
					result.index_cpu = static_cast<const u8*>(dst);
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

		#if MTL_DEBUG_LOGS
		u32 diagnostic_world_state_lines = 0;
		// TODO(excise): level 5; formats a byte block for the deep dumps.
		std::string dump_bytes(const void* data, usz size)
		{
			if (!data)
			{
				return "(null)";
			}

			static constexpr char digits[] = "0123456789abcdef";
			const u8* bytes = static_cast<const u8*>(data);
			std::string result;
			result.reserve(size * 3);

			for (usz index = 0; index < size; ++index)
			{
				if (index && (index % 4) == 0)
				{
					result += ' ';
				}

				result += digits[bytes[index] >> 4];
				result += digits[bytes[index] & 0x0f];
			}

			return result;
		}

		std::string dump_guest(u32 address, u32 words)
		{
			static constexpr char digits[] = "0123456789abcdef";
			std::string result;
			result.reserve(words * 9);

			// A diagnostic read must not fault: a fault on the RSX thread flushes
			// and invalidates the sections that overlap the page, so reading a live
			// render target here would change the frame it is measuring.  The sudo
			// mapping is the read that bypasses the protection the renderer owns.
			const auto* words_at = vm::get_super_ptr<u32>(address);

			for (u32 index = 0; index < words; ++index)
			{
				const u32 word = static_cast<u32>(words_at[index]);

				for (int shift = 28; shift >= 0; shift -= 4)
				{
					result += digits[(word >> shift) & 0x0f];
				}

				result += ((index % 4) == 3) ? ' ' : ',';
			}

			return result;
		}
		#endif

		// The programmable-blend push constant.  The
		// factor and equation fields pack the RSX enums, RGB in the low half and
		// alpha in the high half (RSXProgrammableBlendPrologue.glsl:7-9,106-108).
		u32 pack_blend_pair(u32 rgb, u32 a)
		{
			return (rgb & 0xffff) | (a << 16);
		}
	}

	#if MTL_DEBUG_LOGS
	// EXCISE-BEGIN literal-provenance allow-control-flow: the provenance arm returns before the fill continues
	// TODO(excise): level 5; MTL_PROBE_VARIANT=literal-provenance.  The fill and the
	// draw are two different moments, and the dark-world work could not say which
	// of them moved.  One record per compiled fragment id is taken at the fill and
	// compared at every draw, so a frame is classified instead of guessed:
	//
	//   stable          the ring block and the live image are the fill's own bytes
	//   image-patched   the guest rewrote the ucode between the fill and the draw
	//   ring-rewritten  something wrote the ring block after the fill (same buffer)
	//   ring-replaced   the ring grew and the fill's buffer is no longer the bound one
	//   offset-mismatch the draw reads a block the fill did not write
	//   no-fill         no fill has been seen for this program
	//
	// `authored` is an eight-bit mask over the last two quads: bit i is set when
	// that 4-byte lane still equals the image captured at compile time
	//.  It is what separates the bytes
	// the guest patched from the bytes the program was compiled with, per lane,
	// without decoding either.  Bounded: 64 ids, 4096 lines.
	struct literal_provenance_record
	{
		u32 id = 0;
		u32 count = 0;
		u32 fill_index = 0;
		MTL::GPUAddress fill_ring = 0;
		u64 fill_time = 0;
		u64 image_hash = 0;
		u32 image_length = 0;
		u32 tail[8] = {};
		u32 authored = 0;
		u32 fills = 0;
		u32 last_class = ~0u;
		u64 last_draw = 0;
	};
	literal_provenance_record* literal_provenance_record_for(u32 id)
	{
		static literal_provenance_record s_records[64] = {};
		static u32 s_count = 0;

		for (u32 i = 0; i < s_count; ++i)
		{
			if (s_records[i].id == id)
			{
				return &s_records[i];
			}
		}

		if (s_count >= 64)
		{
			return nullptr;
		}

		literal_provenance_record* record = &s_records[s_count++];
		record->id = id;
		return record;
	}
	bool literal_provenance_armed()
	{
		static const bool armed = probe::variant("literal-provenance");
		return armed;
	}
	void literal_provenance_fill(u32 id, u32 count, u32 fill_index, MTL::GPUAddress ring,
		const vec4_block* blocks, const u8* image, u32 length, const u32* compiled_tail, u32 compiled_words)
	{
		literal_provenance_record* record = literal_provenance_record_for(id);

		if (!record)
		{
			return;
		}

		record->count = count;
		record->fill_index = fill_index;
		record->fill_ring = ring;
		record->fill_time = probe::now_ns();
		record->image_length = length;
		record->image_hash = image ? probe::fnv1a(image, length) : 0;
		++record->fills;
		record->last_class = ~0u;

		for (u32 i = 0; i < 8; ++i)
		{
			record->tail[i] = (blocks && count >= 2) ? std::bit_cast<u32>(blocks[count - 2 + (i / 4)].v[i % 4]) : 0u;
		}

		// The last eight words of the live image, right-aligned in the same eight
		// slots, so a program that is shorter than eight words compares at the end.
		u32 live_tail[8] = {};
		const u32 live_words = (image && length >= 4) ? std::min<u32>(length / 4, 8) : 0u;

		for (u32 i = 0; i < live_words; ++i)
		{
			std::memcpy(&live_tail[8 - live_words + i], image + length - (live_words - i) * 4, 4);
		}

		record->authored = 0;

		if (live_words && compiled_words == live_words && compiled_tail)
		{
			for (u32 i = 0; i < live_words; ++i)
			{
				if (record->tail[8 - live_words + i] == compiled_tail[i])
				{
					record->authored |= (1u << (8 - live_words + i));
				}
			}
		}
	}
	void literal_provenance_draw(u32 id, u32 count, u32 offset, MTL::GPUAddress ring,
		const vec4_block* ring_base, const u8* live, u32 live_length, u64 draw_id, u32 frame)
	{
		literal_provenance_record* record = literal_provenance_record_for(id);

		if (!record)
		{
			return;
		}

		enum : u32 { class_no_fill, class_offset, class_replaced, class_rewritten, class_patched, class_stable };

		u32 code = class_no_fill;
		u32 words[8] = {};

		if (!record->fills)
		{
			code = class_no_fill;
		}
		else if (offset != record->fill_index || count != record->count)
		{
			code = class_offset;
		}
		else if (ring != record->fill_ring || !ring_base)
		{
			code = class_replaced;
		}
		else
		{
			for (u32 i = 0; i < 8; ++i)
			{
				words[i] = std::bit_cast<u32>(ring_base[offset + record->count - 2 + (i / 4)].v[i % 4]);
			}

			bool rewritten = false;

			for (u32 i = 0; i < 8; ++i)
			{
				rewritten |= (words[i] != record->tail[i]);
			}

			if (rewritten)
			{
				code = class_rewritten;
			}
			else if (live && probe::fnv1a(live, live_length) != record->image_hash)
			{
				code = class_patched;
			}
			else
			{
				code = class_stable;
			}
		}

		// One line per class change, and a refresh every 600 draws so a stable
		// program still appears in the timeline.  A per-draw line would drown the
		// very transition it is there to show.
		if (code == record->last_class && draw_id - record->last_draw < 600)
		{
			return;
		}

		record->last_class = code;
		record->last_draw = draw_id;

		static u64 s_lines = 0;

		if (s_lines++ >= 4096)
		{
			return;
		}

		static const char* const names[] = { "no-fill", "offset-mismatch", "ring-replaced", "ring-rewritten", "image-patched", "stable" };

		MTL_NOTE(5, "Metal 4: literal provenance fp %u draw %llu frame %u class %s fills %u fill %u off %u count %u ring 0x%llx/0x%llx age-us %llu authored %02x ring %08x %08x %08x %08x %08x %08x %08x %08x",
			id, static_cast<unsigned long long>(draw_id), frame,
			(code < std::size(names)) ? names[code] : "?",
			record->fills, record->fill_index, offset, record->count,
			static_cast<unsigned long long>(record->fill_ring), static_cast<unsigned long long>(ring),
			static_cast<unsigned long long>((probe::now_ns() - record->fill_time) / 1000),
			record->authored,
			words[0], words[1], words[2], words[3], words[4], words[5], words[6], words[7]);
	}
	// EXCISE-END literal-provenance
	// EXCISE-BEGIN freeze-fc allow-control-flow: the frozen arm returns before the program is bound
	// TODO(excise): level 5; MTL_PROBE_VARIANT=freeze-fc.  The first fill of a
	// compiled program is kept and replayed into every later fill of the same id,
	// so the guest's per-frame patch of the ucode tail cannot reach the shader.
	// If the strobe stops with this arm, the fill/source side is the defect; if it
	// survives, the bytes the shader reads are not what changes.  Bounded: 64
	// programs, 256 quads each (a program with more constants is replayed partly
	// and says so).
	struct frozen_fragment_constants
	{
		u32 id = 0;
		u32 count = 0;
		u32 replays = 0;
		vec4_block blocks[256] = {};
	};
	frozen_fragment_constants* frozen_fragment_constants_for(u32 id)
	{
		static frozen_fragment_constants s_frozen[64] = {};
		static u32 s_count = 0;

		for (u32 i = 0; i < s_count; ++i)
		{
			if (s_frozen[i].id == id)
			{
				return &s_frozen[i];
			}
		}

		if (s_count >= 64)
		{
			return nullptr;
		}

		frozen_fragment_constants* frozen = &s_frozen[s_count++];
		frozen->id = id;
		return frozen;
	}
	bool freeze_fc_armed()
	{
		static const bool armed = probe::variant("freeze-fc");
		return armed;
	}
	void freeze_fragment_constants(u32 id, u32 count, vec4_block* blocks)
	{
		if (!blocks || !count)
		{
			return;
		}

		frozen_fragment_constants* frozen = frozen_fragment_constants_for(id);

		if (!frozen)
		{
			return;
		}

		if (!frozen->count)
		{
			frozen->count = std::min<u32>(count, 256);
			std::memcpy(frozen->blocks, blocks, frozen->count * sizeof(vec4_block));
			MTL_NOTE(5, "Metal 4: freeze fc fp %u, latched %u of %u quads, tail %08x %08x %08x %08x",
				id, frozen->count, count,
				std::bit_cast<u32>(frozen->blocks[frozen->count - 1].v[0]),
				std::bit_cast<u32>(frozen->blocks[frozen->count - 1].v[1]),
				std::bit_cast<u32>(frozen->blocks[frozen->count - 1].v[2]),
				std::bit_cast<u32>(frozen->blocks[frozen->count - 1].v[3]));
			return;
		}

		const u32 replay = std::min<u32>(count, frozen->count);
		std::memcpy(blocks, frozen->blocks, replay * sizeof(vec4_block));

		if (!frozen->replays++)
		{
			MTL_NOTE(5, "Metal 4: freeze fc fp %u, replayed %u of %u quads, count %u", id, replay, frozen->count, count);
		}
	}
	// EXCISE-END freeze-fc
	// EXCISE-BEGIN freeze-fs-offset allow-control-flow: the frozen arm returns before the offset is applied
	// TODO(excise): level 5; MTL_PROBE_VARIANT=freeze-fs-offset[=<n>].  Every draw
	// reads the fragment-constant block at the same index instead of the one its
	// fill selected.  If the strobe stops, the offset the draw reads is the defect
	// (a stale or racing index); if it survives, the bytes at both blocks agree
	// and the defect is elsewhere.  Default index 0.
	bool freeze_fs_offset_armed()
	{
		static const bool armed = probe::variant("freeze-fs-offset") || !probe::variant_arg("freeze-fs-offset").empty();
		return armed;
	}
	u32 freeze_fs_offset_value()
	{
		static const u32 value = [] {
			const std::string arg = probe::variant_arg("freeze-fs-offset");
			return arg.empty() ? 0u : static_cast<u32>(std::strtoul(arg.c_str(), nullptr, 10));
		}();

		return value;
	}
	// EXCISE-END freeze-fs-offset
	#endif

	vertex_input_state MTLGSRender::build_draw_command(bool& ring_dropped, std::vector<index_conversion>* conversions)
	{
		frame_resources& frame = *m_frame_resources;
		// The pre-pass and the encode must agree on the expansion predicate: flat
		// shading unrolls every rotating topology to a list.
		const bool flat = (m_ctx->program.vertex_program.ctrl & RSX_SHADER_CONTROL_FLAT_SHADING) != 0;

		return std::visit(
			draw_command_visitor{ *m_ctx, frame.constants.index_ring(), frame.vertex_layout, flat, ring_dropped,
				conversions, conversions ? &frame.recorder : nullptr },
			RSX(m_ctx)->GRAPH_frontend().get_draw_command(*m_ctx->register_state));
	}

	MTLGSRender::vertex_upload MTLGSRender::stage_vertex_upload(const vertex_input_state& input, rsx::flags32_t dependencies)
	{
		frame_resources& frame = *m_frame_resources;
		auto& draw_call = m_ctx->register_state->current_draw_clause;

		// The vertex upload.  The stream rings are bound once per frame, so only
		// the ring offsets travel per draw.  The window is the
		// resolve stage's pure decision; the ring allocation
		// below is the only device-facing part.
		const draw::window window = draw::stage_window({
			input.min_index, input.max_index, input.index_rebase, input.converted_to_list,
			m_ctx->register_state->vertex_data_base_index() });
		const u32 vertex_count = window.count;
		const u32 vertex_base = window.base;

		const std::pair<u32, u32> required = RSX(m_ctx)->GRAPH_frontend().calculate_memory_requirements(
			frame.vertex_layout, vertex_base, vertex_count);

		u32 persistent_base = 0;
		u32 volatile_base = 0;
		void* persistent_data = nullptr;
		void* volatile_data = nullptr;

		// A repeated vertex range reuses the converted bytes in the persistent
		// ring.  The cache is only sound when one interleaved block describes the
		// stream and the clause is not an inlined array,
		// and only while the ring generation that holds the offsets is live.
		bool persistent_cached = false;
		u32 cache_address = 0;
		bool cacheable = required.first && !g_cfg.video.disable_vertex_cache &&
			frame.vertex_layout.interleaved_blocks.size() == 1 &&
			draw_call.command != rsx::draw_command::inlined_array;

		if (cacheable)
		{
			const auto& block = *frame.vertex_layout.interleaved_blocks[0];
			cache_address = block.real_offset_address + vertex_base * block.attribute_stride;

			const u32 generation = frame.constants.persistent_stream().generation();
			if (frame.vertex_cache_generation != generation)
			{
				frame.vertex_cache.purge();
				frame.vertex_cache_generation = generation;
			}

			if (const auto* cached = frame.vertex_cache.find_vertex_range(cache_address, required.first))
			{
				persistent_base = cached->offset_in_heap;
				persistent_cached = true;
				m_ctx->stats.vertex_cache_request_count++;
			}
			else
			{
				m_ctx->stats.vertex_cache_miss_count++;
			}
		}

		if (required.first && !persistent_cached)
		{
			persistent_data = frame.constants.persistent_stream().alloc(required.first, persistent_base);

			if (!persistent_data)
			{
				// TODO(excise): level 2; a draw the vertex ring could not hold is
				// dropped silently, which is one way a quad disappears.
				note_draw_dropped("vertex-persistent");
				MTL_PROBE_LATCH(2, "draw/skipped ring exhausted persistent");
				return {};
			}

			if (cacheable)
			{
				frame.vertex_cache.store_range(cache_address, required.first, persistent_base);
			}
		}

		if (required.first || required.second)
		{
			// A release counter for the per-subdraw ring reservation.
			stats::get().env_uploads.fetch_add(1, std::memory_order_relaxed);
		}

		if (required.second)
		{
			volatile_data = frame.constants.volatile_stream().alloc(required.second, volatile_base);

			if (!volatile_data)
			{
				// TODO(excise): level 2; see the persistent site.
				note_draw_dropped("vertex-volatile");
				MTL_PROBE_LATCH(2, "draw/skipped ring exhausted volatile");
				return {};
			}
		}

		// The descriptor pairs are built from the live array offsets, which are
		// this subdraw's now.  The draw parameters carry a copy.
		std::array<s32, 32> layout_data{};
		RSX(m_ctx)->GRAPH_frontend().fill_vertex_layout_state(
			frame.vertex_layout,
			m_ctx->program.vp_metadata,
			vertex_base,
			vertex_count,
			layout_data.data(),
			persistent_base,
			volatile_base);

		// The rings can grow between subdraws, so each subdraw carries the
		// resource id its own reservation was made in.  A retired ring
		// lives until the next begin_frame.
		const u64 persistent_stream_id = frame.constants.persistent_stream().resource_id()._impl;
		const u64 volatile_stream_id = frame.constants.volatile_stream().resource_id()._impl;

		// The transform constants this subdraw reads, uploaded now,
		// while its own registers are live.  The block is latched across draws;
		// only a change, a ring grow or a fresh frame re-uploads it.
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
				return {};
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
		// have grown it and retired the buffer this index was written in.
		const u32 transform_constants_index = frame.transform_constants_index;
		const u64 transform_constants_ring = frame.transform_constants_ring;

		m_ctx->stats.setup_time += m_profiler.duration();

		if (persistent_data || volatile_data)
		{
			// TODO(excise): level 1; block timer.
			MTL_PERF_SCOPE(1, "draw/vertex upload");
			RSX(m_ctx)->GRAPH_frontend().write_vertex_data_to_memory(frame.vertex_layout, vertex_base,
				vertex_count, persistent_data, volatile_data);
		}

		m_ctx->stats.vertex_upload_time += m_profiler.duration();

		vertex_upload out;
		out.ok = true;
		out.vertex_count = vertex_count;
		out.vertex_base = vertex_base;
		out.persistent_bytes = required.first;
		out.volatile_bytes = required.second;
		out.persistent_base = persistent_base;
		out.volatile_base = volatile_base;
		out.persistent_data = persistent_data;
		out.volatile_data = volatile_data;
		out.layout_data = layout_data;
		out.persistent_stream_id = persistent_stream_id;
		out.volatile_stream_id = volatile_stream_id;
		out.transform_constants_index = transform_constants_index;
		out.transform_constants_ring = transform_constants_ring;
		return out;
	}

	void MTLGSRender::encode_subdraw(const subdraw_encode& encode)
	{
		const vertex_input_state& input = *encode.input;
		MTL4::RenderCommandEncoder* const encoder = encode.encoder;
		auto& draw_call = m_ctx->register_state->current_draw_clause;
		frame_resources& frame = *m_frame_resources;
		const bool flat = encode.flat;
		const u64 index_address = encode.index_address;
		const u32 vertex_base = encode.vertex_base;
		const u32 vertex_count = encode.vertex_count;

		// This pass has real vertex/fragment work, so the boundary barrier
		// into it is not dropped and a carried producer need not travel further.
		m_frame_resources->recorder.note_render_work();

		// 7.1 resolve stage: the host topology and the encode mode are a pure
		// decision, so they live beside the flat-rotation predicate and are
		// unit-tested without a device.
		const draw::plan draw_plan = draw::resolve({
			draw_call.primitive, input.converted_to_list, flat,
			draw_call.is_single_draw(), draw_call.is_trivial_instanced_draw, draw_call.pass_count() });
		const MTL::PrimitiveType primitive = get_primitive_type(draw_plan.primitive, flat);

		// A ZCULL query that started or ended between draws takes effect on the
		// encoder that carries the following draws.
		frame.zcull_control.apply(encoder);

		// EXCISE-BEGIN draw-form-probes
		// The submitted geometry and its index form (area I, area N).  A draw
		// with no vertices and a draw with vertices are different signatures, and
		// so are an indexed and a non-indexed draw.
		MTL_PROBE_TOTAL(2, "draw/vertices submitted", input.vertex_draw_count);
		if (input.has_index_buffer)
		{
			MTL_PROBE_LATCH(2, "draw/indexed");
		}
		else
		{
			MTL_PROBE_LATCH(2, "draw/not indexed");
		}

		if (input.vertex_draw_count)
		{
			MTL_PROBE_LATCH(2, "draw/nonempty");
		}
		else
		{
			MTL_PROBE_LATCH(2, "draw/empty");
		}
		MTL_PROBE_HISTOGRAM(2, "draw metal primitive", static_cast<u32>(primitive), "metal primitive type");
		// EXCISE-END draw-form-probes

		// EXCISE-BEGIN fault-witness-draw
		// TODO(excise): level 2; the draw as the command buffer captured it.  The
		// GPU fault arrives asynchronously on the feedback thread, so this is the
		// only record of what the failing slot was asked to execute.  It is taken
		// after the state bind and before the draw is encoded.
		if (probe::at_least(2))
		{
			command_recorder::fault_draw witness;
			witness.index_address = index_address + input.index_offset;
			witness.pipeline_state = reinterpret_cast<u64>(frame.current_pipeline_state);
			witness.draw_id = diagnostic_global_draw_id;
			witness.subdraw = encode.sub_index;
			witness.primitive = static_cast<u32>(draw_call.primitive);
			witness.flags = (input.has_index_buffer ? 1u : 0u) | (input.index_rebase ? 2u : 0u) |
				(frame.interpreter_active ? 4u : 0u);
			witness.index_type = static_cast<u32>(input.index_type);
			witness.index_length = input.index_length;
			witness.index_count = input.vertex_draw_count;
			witness.vertex_base = vertex_base;
			witness.vertex_count = vertex_count;
			witness.min_index = input.min_index;
			witness.max_index = input.max_index;
			witness.persistent_bytes = static_cast<u32>(encode.persistent_bytes);
			witness.volatile_bytes = static_cast<u32>(encode.volatile_bytes);
			witness.color0 = m_ctx->fb.layout.color_addresses[0];
			witness.depth = m_ctx->fb.layout.zeta_address;
			witness.width = m_ctx->fb.layout.width;
			witness.height = m_ctx->fb.layout.height;
			witness.vp_id = frame.current_vp_id;
			witness.fp_id = frame.current_fp_id;
			witness.pipeline_key = frame.current_pipeline_key;
			witness.interpreter = frame.interpreter_active ? 1u : 0u;
			witness.index_ring_base = frame.constants.index_ring().address();
			witness.index_ring_capacity = frame.constants.index_ring().capacity();
			witness.index_offset = input.index_offset;
			witness.index_generation = frame.constants.index_ring().generation();
			frame.recorder.note_fault_draw(witness);
		}
		// EXCISE-END fault-witness-draw

		// A misaligned subrange is copied once per draw; every tile reuses it.
		std::vector<std::pair<u32, MTL::GPUAddress>> aligned_copies; // byte_offset -> copy

		const auto emit_draw = [&]()
		{
			if (input.has_index_buffer)
			{
				const MTL::IndexType index_type = get_index_type(input.index_type);
				// The index ring can grow between subdraws; the address is the one this
				// subdraw's offset belongs to.
				const MTL::GPUAddress index_buffer_address = index_address + input.index_offset;
				const u32 type_size = ::get_index_type_size(input.index_type);

				if (draw_plan.mode == draw::encode_mode::instanced)
				{
					encoder->drawIndexedPrimitives(primitive, input.vertex_draw_count, index_type,
						index_buffer_address, input.index_length, draw_plan.instance_count, 0, 0);
				}
				else if (draw_plan.mode == draw::encode_mode::single)
				{
					encoder->drawIndexedPrimitives(primitive, input.vertex_draw_count, index_type,
						index_buffer_address, input.index_length, 1, 0, 0);
				}
				else
				{
					// One draw per clause subrange: a primitive_restart_barrier inside
					// the clause ends a strip, so the ranges must not join into one
					// draw.
					u32 index_offset = 0;

					for (const auto& range : draw_call.get_subranges())
					{
						const u32 byte_offset = index_offset * type_size;

						// The subrange comes from the guest, so it can name more indices
						// than the index buffer still holds.  The resolve stage clamps it
						// to the bytes that remain.
						const u32 count = draw::clamped_index_count(
							draw_call.primitive, range.count, input.index_length, byte_offset, type_size);

						if (!count)
						{
							break;
						}

						MTL::GPUAddress subrange_address = index_buffer_address + byte_offset;
						const auto span = draw::aligned_subrange(byte_offset, count, type_size, input.index_length);
						u32 subrange_length = span.length;

						// A 16-bit subrange after an odd-count subrange starts at a
						// 2-byte offset (the restart-enabled case the widen path
						// cannot take).  Apple's 16-bit out-of-bounds guarantee is
						// not documented for an offset that is not 32-bit aligned,
						// so copy just this subrange to an aligned ring span.  The
						// allocation may grow the ring and retire the buffer the
						// source bytes live in; that buffer stays valid until the
						// ring recycles, and `index_cpu` names it directly.
						if (span.needs_copy)
						{
							const auto cached = std::find_if(aligned_copies.begin(), aligned_copies.end(),
								[&](const auto& entry) { return entry.first == byte_offset; });

							if (cached != aligned_copies.end())
							{
								subrange_address = cached->second;
							}
							else
							{
								auto& ring = frame.constants.index_ring();
								u32 aligned_offset = 0;
								void* dst = ring.alloc(static_cast<u64>(count) * type_size, aligned_offset, 4);

								if (!dst || !input.index_cpu)
								{
									break;
								}

								std::memcpy(dst, input.index_cpu + byte_offset,
									static_cast<usz>(count) * type_size);
								subrange_address = ring.address() + aligned_offset;
								aligned_copies.emplace_back(byte_offset, subrange_address);
							}
						}

						encoder->drawIndexedPrimitives(primitive, count, index_type, subrange_address,
							subrange_length, 1, 0, 0);
						index_offset += count;
					}
				}
			}
			else if (draw_plan.mode == draw::encode_mode::instanced)
			{
				encoder->drawPrimitives(primitive, 0, input.vertex_draw_count, draw_plan.instance_count, 0);
			}
			else if (draw_plan.mode == draw::encode_mode::single)
			{
				encoder->drawPrimitives(primitive, 0, input.vertex_draw_count, 1, 0);
			}
			else
			{
				// The non-indexed sibling of the subrange split above
				//
				u32 vertex_offset = 0;

				for (const auto& range : draw_call.get_subranges())
				{
					encoder->drawPrimitives(primitive, vertex_offset, range.count, 1, 0);
					vertex_offset += range.count;
				}
			}
		};

		// The cost of one interpreted fragment: the program's weighted
		// instruction count (loop bodies counted per iteration), maintained
		// by the graph engine's per-program analysis.  Two field reads here,
		// no re-analysis on the draw path.
		//
		// A zero means the metadata was never filled for this program, not
		// that the program is free: `plan_tiles` clamps the cost to at least
		// one, and a cost of one makes the tile budget cover any target, which
		// would switch the interpreter's hang guard off for the draw.  Charge
		// the step bound in that case, the same as the worst-case program.
		const u32 instances = std::max<u32>(draw_plan.instance_count, 1);
		const u32 weighted = m_ctx->program.fp_metadata.weighted_instruction_count;
		const u32 tile_cost = weighted
			? static_cast<u32>(std::min<u64>(static_cast<u64>(weighted) * instances, 4096))
			: 4096u;

		const draw::tile_plan tiles = draw::plan_tiles({
			frame.interpreter_active,
			static_cast<u32>(frame.last_scissor.width),
			static_cast<u32>(frame.last_scissor.height),
			tile_cost });

		if (!tiles.active())
		{
			emit_draw();
		}
		else
		{
			const MTL::ScissorRect base = frame.last_scissor;

			for (u32 row = 0; row < tiles.rows; ++row)
			{
				const u32 y0 = base.y + static_cast<u32>(static_cast<u64>(base.height) * row / tiles.rows);
				const u32 y1 = base.y + static_cast<u32>(static_cast<u64>(base.height) * (row + 1) / tiles.rows);

				for (u32 column = 0; column < tiles.columns; ++column)
				{
					const u32 x0 = base.x + static_cast<u32>(static_cast<u64>(base.width) * column / tiles.columns);
					const u32 x1 = base.x + static_cast<u32>(static_cast<u64>(base.width) * (column + 1) / tiles.columns);

					if (x1 <= x0 || y1 <= y0)
					{
						continue;
					}

					encoder->setScissorRect(MTL::ScissorRect{ x0, y0, x1 - x0, y1 - y0 });
					emit_draw();
				}
			}

			// Restore the pass scissor so the encoder-state diff still sees the
			// value the pass applied.
			encoder->setScissorRect(base);
		}

		m_ctx->stats.draw_exec_time += m_profiler.duration();
		m_ctx->stats.draw_calls++;
	}

	// Stage: the fragment literal block.  The relocation table is the
	// compiled program's, not the RSX program's, and the fill reads the live
	// ucode image, so it follows the same latch as Vulkan and OpenGL
	// once per fragment-constants
	// change, not once per draw.  `fragment_constant_count` is reported back
	// because the draw's own traces read the same block.  Returns false when the
	// ring cannot hold the block; the subdraw is then dropped.
	bool MTLGSRender::stage_fragment_constants(draw_parameters* params, [[maybe_unused]] bool trace, usz& fragment_constant_count)
	{
		frame_resources& frame = *m_frame_resources;

		// The fragment literals, when the program has any
		// The relocation table is the compiled
		// program's, not the RSX program's.
		//
		// The fill reads the live ucode image, so it follows the same latch as
		// Vulkan and OpenGL: once per
		// fragment-constants change, not once per draw.  A draw clause revisits a
		// program many times and the block is identical for each visit.
		params->fs_constants_offset = 0;
		fragment_constant_count = frame.compiled_fragment ? frame.compiled_fragment->constant_offsets.size() : 0;
		const bool update_fragment_constants = fragment_constant_count &&
			(!frame.fragment_constants_valid ||
				frame.fragment_constants_ring != frame.constants.fragment_constants_address() ||
				m_ctx->draw_state.dirty.test(rsx::draw_state_t::group::fragment_constants));

		if (update_fragment_constants)
		{
			vec4_block* constants = frame.constants.alloc_fragment_constants(static_cast<u32>(fragment_constant_count));
			if (!constants)
			{
				note_draw_dropped("fragment-constants");
				return false;
			}

			rsx::write_fragment_constants_to_buffer(
				{ reinterpret_cast<f32*>(constants), fragment_constant_count * 4 },
				m_ctx->program.fragment_program,
				frame.compiled_fragment->constant_offsets,
				false);

			frame.fragment_constants_index = frame.constants.fragment_constants_index();
			frame.fragment_constants_ring = frame.constants.fragment_constants_address();
			frame.fragment_constants_valid = true;
			m_ctx->draw_state.dirty.clear(rsx::draw_state_t::group::fragment_constants);

#if MTL_DEBUG_LOGS
			// EXCISE-BEGIN fp-literal-watch allow-control-flow: the watch arm returns before the literal read
			// TODO(excise): level 5; every constant quad the shader will read, at
			// every draw, for the programs whose literal is not uniform (the family
			// that renders the world).  `bswap32-all` proved the trailing pair is
			// family-wide; this asks whether a *non-trailing* constant quad
			// carries the same byte reversal, which the oracle never visits.  One
			// line per changed lane, plus a per-program baseline, so a white->black
			// transition names the exact quad/lane that flipped, and the ring value
			// is reported next to its byte reversal and the guest image word.
			// Bounded by per-change, per-id and total line caps.
			if (fragment_constant_count >= 2 && fragment_constant_count <= 256 && diagnostic_capture_active())
			{
				struct literal_watcher
				{
					u32 id;
					u32 count;
					u32 words[256 * 4];
					u32 samples;
				};

				static literal_watcher s_watchers[32] = {};
				static u32 s_watcher_count = 0;
				static u64 s_watch_lines = 0;
				static u64 s_watch_draws = 0;
				++s_watch_draws;

				const u32 id = frame.compiled_fragment->id;
				const u8* image = static_cast<const u8*>(m_ctx->program.fragment_program.get_data());
				const u32 length = m_ctx->program.fragment_program.ucode_length;
				const u32 count = static_cast<u32>(fragment_constant_count);

				literal_watcher* watcher = nullptr;

				for (u32 i = 0; i < s_watcher_count; ++i)
				{
					if (s_watchers[i].id == id)
					{
						watcher = &s_watchers[i];
						break;
					}
				}

				if (!watcher && s_watcher_count < 32)
				{
					watcher = &s_watchers[s_watcher_count++];
					watcher->id = id;
					watcher->count = 0;
					watcher->samples = 0;
				}

				if (watcher)
				{
					// A count change means the program's constant layout changed;
					// the stored baseline no longer lines up.
					if (watcher->count != count)
					{
						watcher->count = count;
						watcher->samples = 0;
						std::memset(watcher->words, 0, sizeof(watcher->words));
					}

					const bool first = (watcher->samples == 0);
					u32 changed = 0;

					for (u32 q = 0; q < count; ++q)
					{
						const u32 offset = q < frame.compiled_fragment->constant_offsets.size()
							? frame.compiled_fragment->constant_offsets[q] : 0;

						for (u32 lane = 0; lane < 4; ++lane)
						{
							const u32 index = q * 4 + lane;
							const u32 cur = std::bit_cast<u32>(constants[q].v[lane]);
							const u32 old = watcher->words[index];

							if (cur != old)
							{
								if (!first && changed < 8 && s_watch_lines < 4096)
								{
									u32 guest = 0;

									if (image && offset + 16 <= length)
									{
										std::memcpy(&guest, image + offset + lane * 4, 4);
									}

									const u32 alt = std::byteswap(cur);
									MTL_NOTE(5, "Metal 4: literal scan fp %u draw %llu base %u count %u sample %u quad %u lane %u guest %08x ring %08x %.6g alt %08x %.6g",
										id, static_cast<unsigned long long>(s_watch_draws),
										frame.constants.fragment_constants_index(), count,
										watcher->samples, q, lane, guest, cur,
										static_cast<f64>(constants[q].v[lane]), alt,
										static_cast<f64>(std::bit_cast<f32>(alt)));
									++s_watch_lines;
								}

								watcher->words[index] = cur;
								++changed;
							}
						}
					}

					if (first && s_watch_lines++ < 4096)
					{
						MTL_NOTE(5, "Metal 4: literal scan fp %u draw %llu base %u count %u first nonuniform %u ptr %p off %u",
							id, static_cast<unsigned long long>(s_watch_draws),
							frame.constants.fragment_constants_index(), count, changed,
							static_cast<const void*>(image),
							m_ctx->program.fragment_program.offset);
					}

					++watcher->samples;
				}
			}
			// EXCISE-END fp-literal-watch
#endif

#if MTL_DEBUG_LOGS
			// EXCISE-BEGIN fp-ucode-image allow-control-flow: the image arm returns before the block is written
			// TODO(excise): level 5; the image the offset map came from against the
			// image this draw reads.  The fill above hands the *live* RSX program to
			// the shared writer, so a literal the guest has rewritten since the
			// compile is read from guest memory at the compiled offset.  Inside a
			// capture window every distinct live image is reported once, so the
			// image a black frame was filled from is on disk; outside it one line
			// per program stands.  A differing hash is the guest rewriting the
			// program and the tail words are where; an identical hash means the
			// literals are the guest's own bytes and the question moves to the
			// offsets or the decode.  Bounded.
			if (frame.compiled_fragment && frame.compiled_fragment->diagnostic_ucode_length && ::mtl::probe::at_least(5) &&
				(diagnostic_capture_active() || frame.compiled_fragment->diagnostic_ucode_length >= 3000))
			{
				struct image_key
				{
					u32 id;
					u64 hash;
					u32 count;
				};

				static image_key s_keys[64] = {};
				static unsigned s_key_count = 0;
				static unsigned s_window_reports = 0;

				const auto& compiled_image = *frame.compiled_fragment;
				const u32 id = compiled_image.id;
				const u8* live = static_cast<const u8*>(m_ctx->program.fragment_program.get_data());
				const u32 live_length = m_ctx->program.fragment_program.ucode_length;
				const u32 words = std::min<u32>(compiled_image.diagnostic_ucode_length / 4, 16);
				const u64 live_hash = live ? probe::fnv1a(live, live_length) : 0ull;

				image_key* key = nullptr;

				for (unsigned i = 0; i < s_key_count; ++i)
				{
					if (s_keys[i].id == id)
					{
						key = &s_keys[i];
						break;
					}
				}

				if (!key && s_key_count < std::size(s_keys))
				{
					key = &s_keys[s_key_count++];
					*key = { id, 0, 0 };
				}

				const bool fresh = key && key->hash != live_hash && key->count < (diagnostic_capture_active() ? 8u : 1u) &&
					(!diagnostic_capture_active() || s_window_reports < 64);

				if (fresh)
				{
					key->hash = live_hash;
					++key->count;

					if (diagnostic_capture_active())
					{
						++s_window_reports;
					}

					char tail[640];

					// TODO(excise): level 5; the live image, so a diff against the
					// compile-time fp-<id>.ucode.bin is the answer and not a further
					// question.  Bounded per program.
					if (live && live_length)
					{
						char path[512];

						std::snprintf(path, sizeof(path), "%s/fp-%u-live-%u.ucode.bin", probe::dump_directory(), id, key->count);

						if (std::FILE* out = std::fopen(path, "wb"))
						{
							std::fwrite(live, 1, live_length, out);
							std::fclose(out);
						}
					}

					usz tail_length = std::snprintf(tail, sizeof(tail),
						"Metal 4: ucode image fp %u, compile offset %u length %u hash %016llx, live offset %u length %u hash %016llx, same %u, tail compile",
						id, compiled_image.diagnostic_ucode_offset, compiled_image.diagnostic_ucode_length,
						static_cast<unsigned long long>(compiled_image.diagnostic_ucode_hash),
						m_ctx->program.fragment_program.offset, live_length,
						static_cast<unsigned long long>(live_hash),
						(live && compiled_image.diagnostic_ucode_hash == live_hash) ? 1u : 0u);

					for (u32 i = 0; i < words; ++i)
					{
						tail_length += std::snprintf(tail + tail_length, sizeof(tail) - tail_length,
							" %08x", compiled_image.diagnostic_ucode_tail[i]);
					}

					tail_length += std::snprintf(tail + tail_length, sizeof(tail) - tail_length, ", live");

					for (u32 i = 0; i < words; ++i)
					{
						u32 value = 0;
						const u32 byte = live_length - (words - i) * 4;

						if (live && (byte + 4) <= live_length)
						{
							std::memcpy(&value, live + byte, 4);
						}

						tail_length += std::snprintf(tail + tail_length, sizeof(tail) - tail_length, " %08x", value);
					}

					MTL_NOTE(5, "%s", tail);
				}
			}
			// EXCISE-END fp-ucode-image
#endif

			params->fs_constants_offset = frame.constants.fragment_constants_index();

#if MTL_DEBUG_LOGS
			// TODO(excise): level 5; the fragment constants of a bounded prefix.
			if (trace)
			{
				const auto& offsets = frame.compiled_fragment->constant_offsets;
				const auto offset_at = [&](usz index) { return (index < offsets.size()) ? offsets[index] : 0u; };
				const auto value_at = [&](usz index, usz channel) -> f64 {
					return (index < fragment_constant_count) ? static_cast<f64>(constants[index].v[channel]) : 0.0;
				};

				// TODO(excise): level 5; sampled byte dump.
				MTL_NOTE(5, "Metal 4: fragment constants, count %u, index %u, fp id %u, ucode offsets %u %u %u, values [0] %.4f %.4f %.4f %.4f [1] %.4f %.4f %.4f %.4f [2] %.4f %.4f %.4f %.4f",
					static_cast<u32>(fragment_constant_count), params->fs_constants_offset,
					frame.compiled_fragment ? frame.compiled_fragment->id : 0u,
					offset_at(0), offset_at(1), offset_at(2),
					value_at(0, 0), value_at(0, 1), value_at(0, 2), value_at(0, 3),
					value_at(1, 0), value_at(1, 1), value_at(1, 2), value_at(1, 3),
					value_at(2, 0), value_at(2, 1), value_at(2, 2), value_at(2, 3));

				// TODO(excise): level 5; the car's lighting terms are not in [0]..[2]
				// (fp 53 has 59 constants), so a capture window writes the whole file.
				// One block per distinct constant file, because a 59-constant program
				// on every draw would spend the site's line cap before the race
				// window opens.
				if (diagnostic_capture_active())
				{
					static constexpr u32 block_capacity = 512;
					static u64 block_hashes[block_capacity] = {};
					static u32 block_count = 0;

					const u64 block_hash = probe::fnv1a(constants,
						static_cast<usz>(fragment_constant_count) * sizeof(vec4_block));
					bool seen = false;

					for (u32 i = 0; i < block_count; ++i)
					{
						if (block_hashes[i] == block_hash)
						{
							seen = true;
							break;
						}
					}

					if (!seen && block_count < block_capacity)
					{
						block_hashes[block_count++] = block_hash;

						// TODO(excise): level 5; the ucode the ring was filled from,
						// beside the ring the shader reads.  One line per program in a
						// window covers the offset map, the bounds, and the first, second
						// and last two slots from both sides: a word that differs between
						// the two sides is the fill, and a word that matches the ring and
						// is still garbage is the guest data or the offset that named it.
						static constexpr u32 source_capacity = 64;
						static u64 source_ids[source_capacity] = {};
						static u32 source_count = 0;

						const u32 source_id = frame.compiled_fragment ? frame.compiled_fragment->id : 0u;
						bool source_seen = false;

						for (u32 i = 0; i < source_count; ++i)
						{
							if (source_ids[i] == source_id)
							{
								source_seen = true;
								break;
							}
						}

						if (!source_seen && source_count < source_capacity)
						{
							source_ids[source_count++] = source_id;

							const u8* guest = static_cast<const u8*>(m_ctx->program.fragment_program.get_data());
							const u32 guest_length = m_ctx->program.fragment_program.ucode_length;
							u32 out_of_bounds = 0;

							for (const u32 offset : offsets)
							{
								if ((offset + 16) > guest_length)
								{
									++out_of_bounds;
								}
							}

							const auto slot_at = [&](usz index) {
								return index < fragment_constant_count ? static_cast<u32>(index) : static_cast<u32>(fragment_constant_count - 1);
							};
							const auto guest_at = [&](const u8* data, u32 size, u32 offset, u32 word) -> u32 {
								const u32 byte = offset + word * 4;
								u32 value = 0;

								if (data && (byte + 4) <= size)
								{
									std::memcpy(&value, data + byte, 4);
								}

								return value;
							};
							const auto ring_at = [&](u32 index, u32 word) -> u32 {
								u32 value = 0;
								std::memcpy(&value, &constants[index].v[word], 4);
								return value;
							};
							const u32 slots[4] = { slot_at(0), slot_at(fragment_constant_count > 1 ? 1 : 0),
								slot_at(fragment_constant_count > 1 ? fragment_constant_count - 2 : 0), slot_at(fragment_constant_count - 1) };
							char text[768];
							usz length = std::snprintf(text, sizeof(text),
								"Metal 4: fragment constants source fp %u, count %u, guest length %u total length %u program offset %u, map [0] %u [1] %u [last] %u, out of bounds %u",
								source_id, static_cast<u32>(fragment_constant_count), guest_length,
								m_ctx->program.fragment_program.total_length, m_ctx->program.fragment_program.offset,
								offset_at(0), offset_at(1), offset_at(offsets.empty() ? 0 : offsets.size() - 1), out_of_bounds);

							for (u32 slot = 0; slot < 4; ++slot)
							{
								const u32 index = slots[slot];
								length += std::snprintf(text + length, sizeof(text) - length, ", ring[%u] %08x %08x %08x %08x",
									index, ring_at(index, 0), ring_at(index, 1), ring_at(index, 2), ring_at(index, 3));
							}

							for (u32 slot = 0; slot < 4; ++slot)
							{
								const u32 index = slots[slot];
								const u32 at = (index < offsets.size()) ? offsets[index] : 0u;
								length += std::snprintf(text + length, sizeof(text) - length, ", guest[%u] %08x %08x %08x %08x",
									index,
									guest_at(guest, guest_length, at, 0), guest_at(guest, guest_length, at, 1),
									guest_at(guest, guest_length, at, 2), guest_at(guest, guest_length, at, 3));
							}

							MTL_NOTE(5, "%s", text);
						}

						for (usz row = 0; row < fragment_constant_count; row += 4)
						{
							char text[512];
							usz length = std::snprintf(text, sizeof(text), "Metal 4: fragment constants fp %u [%u]",
								frame.compiled_fragment ? frame.compiled_fragment->id : 0u, static_cast<u32>(row));

							for (usz index = row; index < std::min(row + 4, fragment_constant_count); ++index)
							{
								length += std::snprintf(text + length, sizeof(text) - length, " %.4f %.4f %.4f %.4f",
									value_at(index, 0), value_at(index, 1), value_at(index, 2), value_at(index, 3));
							}

							MTL_NOTE(5, "%s", text);
						}
					}
				}
			}
#endif // MTL_DEBUG_LOGS

#if MTL_DEBUG_LOGS
		// EXCISE-BEGIN freeze-fc-variant
		// TODO(excise): level 5; MTL_PROBE_VARIANT=freeze-fc.  Replay the first fill
		// of this program over the one just written, so the guest's per-frame patch
		// cannot reach the shader.  The fill has already logged the live bytes, so
		// the two sides are both in the archive.
		if (frame.compiled_fragment && freeze_fc_armed())
		{
			freeze_fragment_constants(frame.compiled_fragment->id,
				static_cast<u32>(fragment_constant_count), constants);
		}
		// EXCISE-END freeze-fc-variant

		// EXCISE-BEGIN literal-provenance-fill
		// TODO(excise): level 5; MTL_PROBE_VARIANT=literal-provenance.  Snapshot the
		// block the shader will read, its ring identity and the image it came from.
		// The draw compares against this record.
		if (frame.compiled_fragment && literal_provenance_armed())
		{
			literal_provenance_fill(frame.compiled_fragment->id,
				static_cast<u32>(fragment_constant_count),
				frame.fragment_constants_index,
				frame.constants.fragment_constants_address(),
				constants,
				static_cast<const u8*>(m_ctx->program.fragment_program.get_data()),
				m_ctx->program.fragment_program.ucode_length,
				frame.compiled_fragment->diagnostic_ucode_tail,
				std::min<u32>(frame.compiled_fragment->diagnostic_ucode_length / 4, 16));
		}
		// EXCISE-END literal-provenance-fill
#endif // MTL_DEBUG_LOGS
		}

		params->fs_constants_offset = frame.fragment_constants_index;

		return true;
	}

	void MTLGSRender::emit_geometry(u32 sub_index)
	{
		// TODO(excise): level 1; block timer.
		MTL_PERF_SCOPE(1, "draw");
		// TODO(excise): level 1; running total.
		MTL_PERF_COUNT(1, "draw/subdraws", 1);
		m_profiler.start();
		frame_resources& frame = *m_frame_resources;
		MTL4::RenderCommandEncoder* encoder = frame.encoder;
		auto& draw_call = m_ctx->register_state->current_draw_clause;

		// EXCISE-BEGIN encoder-provenance-entry
		// TODO(excise): level 1; the encoder this subdraw starts with.  The bind
		// check below reports a stale encoder too, so this one separates "the draw
		// was handed a stale encoder" from "something in the draw ended it".  One
		// report per run.
		if (probe::at_least(1) && encoder)
		{
			static bool diagnostic_entry_reported = false;

			if (!diagnostic_entry_reported &&
				(encoder != static_cast<MTL4::RenderCommandEncoder*>(frame.recorder.current_encoder()) ||
					frame.encoder_stamp != frame.recorder.encoder_stamp()))
			{
				diagnostic_entry_reported = true;
				rsx_log.error("Metal 4: the draw entered with a stale encoder %p: recorder %p, frame.encoder %p, stamp %u, recorder stamp %u, slot %u, draw %u",
					static_cast<void*>(encoder),
					static_cast<void*>(frame.recorder.current_encoder()),
					static_cast<void*>(frame.encoder),
					frame.encoder_stamp, frame.recorder.encoder_stamp(), frame.recorder.slot(),
					diagnostic_global_draw_id);
				frame.recorder.dump_encoder_events("draw entered with a stale encoder");
			}
		}
		// EXCISE-END encoder-provenance-entry

		// EXCISE-BEGIN encoder-watch-scope
		// TODO(excise): level 1; see command_recorder::watch_encoder().  The scope
		// covers the whole subdraw, so a close anywhere between here and the draw's
		// encode is caught while the draw still holds the pointer.
		struct encoder_watch_scope
		{
			command_recorder& recorder;
			~encoder_watch_scope() { recorder.watch_encoder(nullptr, 0); }
		} diagnostic_encoder_watch{ frame.recorder };

		frame.recorder.watch_encoder(encoder, diagnostic_global_draw_id);
		// EXCISE-END encoder-watch-scope

		// RSX flat shading takes the last vertex of a primitive; Metal's [[flat]]
		// interpolant takes the first, so the visitor unrolls those topologies to a
		// list and the draw must be told the same thing.
		const bool flat = (m_ctx->program.vertex_program.ctrl & RSX_SHADER_CONTROL_FLAT_SHADING) != 0;

		// This subdraw's pipeline dependencies, then its staging, bind and draw,
		// all inside the open pass.  Subdraw 0 reads the live registers
		// (the clause's start state); every later subdraw replays its barriers
		// here, exactly as VK does.
		const rsx::flags32_t vertex_state_mask = rsx::vertex_base_changed | rsx::vertex_arrays_changed;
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

		if ((vertex_state & vertex_state_mask) && !frame.vertex_layout.validate())
		{
			// No vertex inputs are enabled.  Nothing reaches the GPU for this
			// subdraw, but the clause's remaining pipeline dependencies still have
			// to run.  Their guest reads were
			// resolved by the pre-pass.
			while (draw_call.next())
			{
				draw_call.execute_pipeline_dependencies(m_ctx);
			}

			draw_call.end();
			return;
		}

		// The index array and the vertex range of this subdraw: the pre-pass
		// staged them and cached the result, so the page-tracked guest indices
		// are not read again here.
		// The cache is used only when it is valid, names this subdraw, and still
		// names the live ring generation.  A growth during the pre-pass already
		// discards it; re-checking here also covers any staging between the two
		// phases, and keeps a stale offset from being replayed against a fresh
		// buffer.
		vertex_input_state input;

		if (frame.prepared_valid && frame.prepared_generation == frame.constants.index_ring().generation() &&
			sub_index < frame.prepared_inputs.size())
		{
			input = frame.prepared_inputs[sub_index];
		}
		else
		{
			bool index_ring_dropped = false;
			input = build_draw_command(index_ring_dropped);
			input.ring_dropped = index_ring_dropped;
		}

		// The staging may have grown the index ring, so the address is taken
		// after it, while this subdraw's reservation is the current one.
		const MTL::GPUAddress index_address = frame.constants.index_ring().address();

		if (input.ring_dropped)
		{
			note_draw_dropped("index");
		}

		if (input.vertex_draw_count == 0)
		{
			// Fewer vertices than one primitive: nothing to draw.
			return;
		}

		// Stage: the vertex upload, its own stage. The pre-pass
		// already ran it, with no encoder open, so the encode replays that result;
		// it only stages here when the pre-pass cache was discarded (an index-ring
		// growth, or a subdraw the cache does not describe).
		vertex_upload stage;

		if (frame.prepared_valid && frame.prepared_generation == frame.constants.index_ring().generation() &&
			sub_index < m_prepared_staging.size())
		{
			stage = m_prepared_staging[sub_index];
		}
		else
		{
			stage = stage_vertex_upload(input, dependencies);
		}

		if (!stage.ok)
		{
			return;
		}

		const u32 vertex_count = stage.vertex_count;
		const u32 vertex_base = stage.vertex_base;
		const auto required = std::make_pair(stage.persistent_bytes, stage.volatile_bytes);
		const u32 persistent_base = stage.persistent_base;
		const u32 volatile_base = stage.volatile_base;
		void* const persistent_data = stage.persistent_data;
		void* const volatile_data = stage.volatile_data;
		const std::array<s32, 32>& layout_data = stage.layout_data;
		const u64 persistent_stream_id = stage.persistent_stream_id;
		const u64 volatile_stream_id = stage.volatile_stream_id;
		const u32 transform_constants_index = stage.transform_constants_index;
		const u64 transform_constants_ring = stage.transform_constants_ring;

		// TODO(excise): level 1; running total.
		MTL_PERF_COUNT(1, "draw/vertices", input.vertex_draw_count);

#if MTL_DEBUG_LOGS
		// The geometry stream of the run.  Every trace below is a bounded prefix of
		// it and every deep dump is bounded to it (anti-flood rule).  `trace` is a
		// plain bool so the stages take it in a release build as well.
		static u32 diagnostic_geometry = 0;
		static u32 diagnostic_traces = 0;
		const bool trace = (diagnostic_traces < 20) || ((diagnostic_traces % 200) == 0) || diagnostic_capture_active();
		diagnostic_traces++;

		if (diagnostic_geometry < 20)
		{
			MTL_NOTE(3, "Metal 4: geometry %u, subdraw %u, first %u, count %u",
				diagnostic_geometry, sub_index, draw_call.min_index(), draw_call.get_elements_count());
		}

		diagnostic_geometry++;
#else
		const bool trace = false;
#endif // MTL_DEBUG_LOGS

#if MTL_DEBUG_LOGS
		// TODO(excise): level 5; the vertex upload of the first subdraws.
		{
			static u32 diagnostic_uploads = 0;

			if (diagnostic_uploads < 12)
			{
				const f32* stream = (persistent_data && required.first >= 24u) ? static_cast<const f32*>(persistent_data) : nullptr;

				MTL_NOTE(5, "Metal 4: upload %u, persistent %llu bytes base %u, volatile %llu bytes base %u, first %.6f %.6f %.6f %.6f %.6f %.6f",
					diagnostic_uploads,
					static_cast<unsigned long long>(required.first), persistent_base,
					static_cast<unsigned long long>(required.second), volatile_base,
					stream ? static_cast<f64>(stream[0]) : 0.0, stream ? static_cast<f64>(stream[1]) : 0.0,
					stream ? static_cast<f64>(stream[2]) : 0.0, stream ? static_cast<f64>(stream[3]) : 0.0,
					stream ? static_cast<f64>(stream[4]) : 0.0, stream ? static_cast<f64>(stream[5]) : 0.0);
			}

			diagnostic_uploads++;
		}

		// TODO(excise): level 5; the vertex stream of a captured subdraw.  A menu
		// glyph is one quad, so the UVs and the colour of the first vertices are
		// what separate a missing glyph from a quad that samples the wrong one.
		if (diagnostic_capture_active() && diagnostic_capture_vertex_dumps < 16)
		{
			++diagnostic_capture_vertex_dumps;

			char strides[160] = {};
			u32 strides_len = 0;
			u32 block_index = 0;

			for (const auto& info : frame.vertex_layout.interleaved_blocks)
			{
				const u32 remaining = (strides_len < sizeof(strides)) ? static_cast<u32>(sizeof(strides) - strides_len) : 0u;
				if (!remaining)
				{
					break;
				}

				const int written = std::snprintf(strides + strides_len, remaining, " b%u=%u",
					block_index++, static_cast<u32>(info->attribute_stride));
				if (written <= 0)
				{
					break;
				}

				strides_len += static_cast<u32>(written);
			}

			const f32* persistent = (persistent_data && required.first >= sizeof(f32))
				? static_cast<const f32*>(persistent_data) : nullptr;
			const f32* volatile_stream = (volatile_data && required.second >= sizeof(f32))
				? static_cast<const f32*>(volatile_data) : nullptr;
			const u32 persistent_floats = persistent ? std::min<u32>(static_cast<u32>(required.first / sizeof(f32)), 16u) : 0u;
			const u32 volatile_floats = volatile_stream ? std::min<u32>(static_cast<u32>(required.second / sizeof(f32)), 8u) : 0u;

			char values[512];
			usz values_len = std::snprintf(values, sizeof(values), "Metal 4: capture vertices %u, draw %u, subdraw %u, base %u, count %u, persistent %llu, volatile %llu, strides:%s, first",
				diagnostic_capture_vertex_dumps - 1, diagnostic_current_draw, sub_index, vertex_base, vertex_count,
				static_cast<unsigned long long>(required.first), static_cast<unsigned long long>(required.second),
				strides_len ? strides : " none");

			for (u32 index = 0; index < persistent_floats && values_len < sizeof(values); ++index)
			{
				values_len += std::snprintf(values + values_len, sizeof(values) - values_len, " %.3f",
					static_cast<f64>(persistent[index]));
			}

			for (u32 index = 0; index < volatile_floats && values_len < sizeof(values); ++index)
			{
				values_len += std::snprintf(values + values_len, sizeof(values) - values_len, " | %.3f",
					static_cast<f64>(volatile_stream[index]));
			}

			MTL_NOTE(5, "%s", values);
		}

		// TODO(excise): level 5; MTL_PROBE_VARIANT=dump-draw=<id>.  The isolated draw's raw streams dump, bypassing the capture window and the vertex-ring budgets (its own 16 MB per run budget applies).
		if (probe::dump_draw_match(diagnostic_current_draw))
		{
			char path[512];

			if (persistent_data && required.first && probe::dump_draw_take(required.first))
			{
				std::snprintf(path, sizeof(path), "%s/dump-draw-%llu-persistent.bin",
					probe::dump_directory(), static_cast<unsigned long long>(diagnostic_current_draw));

				if (std::FILE* out = std::fopen(path, "wb"))
				{
					std::fwrite(persistent_data, 1, required.first, out);
					std::fclose(out);
					MTL_NOTE(5, "Metal 4: dump-draw persistent %s, %llu bytes", path,
						static_cast<unsigned long long>(required.first));
				}
			}

			if (volatile_data && required.second && probe::dump_draw_take(required.second))
			{
				std::snprintf(path, sizeof(path), "%s/dump-draw-%llu-volatile.bin",
					probe::dump_directory(), static_cast<unsigned long long>(diagnostic_current_draw));

				if (std::FILE* out = std::fopen(path, "wb"))
				{
					std::fwrite(volatile_data, 1, required.second, out);
					std::fclose(out);
					MTL_NOTE(5, "Metal 4: dump-draw volatile %s, %llu bytes", path,
						static_cast<unsigned long long>(required.second));
				}
			}
		}
#endif // MTL_DEBUG_LOGS

		// The ABI blocks of this subdraw.  The rings are per frame
		// slot, so a block is written, never read back.  Only the draw parameters
		// and the push constant that names them change per subdraw; every other
		// block is a function of one draw-state group, so it is latched across
		// draws and subdraws until that group changes.
		auto& dirty = m_ctx->draw_state.dirty;

		draw_parameters* params = frame.constants.alloc_draw_parameters();
		u32* vs_params = frame.constants.alloc_vertex_draw_params();

		if (!params || !vs_params)
		{
			note_draw_dropped("draw-constants");
			return;
		}

		vertex_context* context = nullptr;
		if (!frame.vertex_context_valid ||
			frame.vertex_context_ring != frame.constants.vertex_context_address() ||
			dirty.test(rsx::draw_state_t::group::vertex_env))
		{
			context = frame.constants.alloc_vertex_context();
			if (!context)
			{
				note_draw_dropped("draw-constants");
				return;
			}

			RSX(m_ctx)->GRAPH_frontend().fill_scale_offset_data(context->scale_offset_mat, false);
			RSX(m_ctx)->GRAPH_frontend().fill_user_clip_data(&context->user_clip_configuration_bits);
			context->transform_branch_bits = m_ctx->register_state->transform_branch_bits();
			context->point_size = m_ctx->register_state->point_size() * RSX(m_ctx)->resolution_scaling_config.scale_factor();
			context->z_near = m_ctx->register_state->clip_min();
			context->z_far = m_ctx->register_state->clip_max();

			frame.vertex_context_index = frame.constants.vertex_context_index();
			frame.vertex_context_ring = frame.constants.vertex_context_address();
			frame.vertex_context_valid = true;
			dirty.clear(rsx::draw_state_t::group::vertex_env);
		}

		// The fragment program's control word is the block's only program input,
		// and the interpreter uses the same one, so it is the latch key.  The
		// block also carries the ROP output remap and programmable-blend target
		// mask, which read the surface format and blend registers; those arrive
		// as the blend and fragment_program groups, and are not cleared here
		// because other consumers own their meaning.
		const u32 fragment_ctrl = m_ctx->program.fragment_program.ctrl;
		fragment_context* fragment = nullptr;
		if (!frame.fragment_context_valid ||
			frame.fragment_context_ring != frame.constants.fragment_context_address() ||
			frame.fragment_context_ctrl != fragment_ctrl ||
			dirty.test(rsx::draw_state_t::group::fragment_env) ||
			dirty.test(rsx::draw_state_t::group::blend) ||
			dirty.test(rsx::draw_state_t::group::fragment_program))
		{
			fragment = frame.constants.alloc_fragment_context();
			if (!fragment)
			{
				note_draw_dropped("draw-constants");
				return;
			}

			RSX(m_ctx)->GRAPH_frontend().fill_fragment_state_buffer(fragment, m_ctx->program.fragment_program);

			frame.fragment_context_index = frame.constants.fragment_context_index();
			frame.fragment_context_ring = frame.constants.fragment_context_address();
			frame.fragment_context_ctrl = fragment_ctrl;
			frame.fragment_context_valid = true;
			dirty.clear(rsx::draw_state_t::group::fragment_env);
		}

		// The referenced mask selects the units `write_to` fills, so a program
		// change that moves the mask also invalidates the block.
		const u32 sampler_mask = m_ctx->program.fp_metadata.referenced_textures_mask;
		sampler_info* sampler = nullptr;
		if (!frame.sampler_info_valid ||
			frame.sampler_info_ring != frame.constants.sampler_info_address() ||
			frame.sampler_info_mask != sampler_mask ||
			dirty.test(rsx::draw_state_t::group::fragment_texture_env))
		{
			sampler = frame.constants.alloc_sampler_info();
			if (!sampler)
			{
				note_draw_dropped("draw-constants");
				return;
			}

			m_ctx->program.fragment_program.texture_params.write_to(sampler, sampler_mask);

			// A border colour Metal cannot express in a sampler travels with the unit's
			// texture parameters and the shader returns it.  The clamp fields are
			// free here because a clamped coordinate transform took the hardware path.
			for (u32 i = 0, refs = sampler_mask; refs; refs >>= 1, ++i)
			{
				if (!(refs & 1))
				{
					continue;
				}

				const sampler_state border = capture_fragment_sampler(*m_ctx->register_state, static_cast<u8>(i));
				if (!border.border_axis_mask)
				{
					continue;
				}

				if (m_fs_sampler_descriptors[i] && m_fs_sampler_descriptors[i]->texcoord_xform.clamp)
				{
					continue;
				}

				sampler[i].clamp_min[0] = border.border_value.r;
				sampler[i].clamp_min[1] = border.border_value.g;
				sampler[i].clamp_max[0] = border.border_value.b;
				sampler[i].clamp_max[1] = border.border_value.a;
				sampler[i].control |= border.border_axis_mask;
			}

			frame.sampler_info_index = frame.constants.sampler_info_index();
			frame.sampler_info_ring = frame.constants.sampler_info_address();
			frame.sampler_info_mask = sampler_mask;
			frame.sampler_info_valid = true;
			dirty.clear(rsx::draw_state_t::group::fragment_texture_env);
		}

		// The block beside the pattern carries the two pieces of rasteriser state
		// Metal has no pipeline field for: the depth-bounds range
		// and the guest sample mask.  The capture reports [0,1] whenever the guest
		// test is off, so the shader compare always passes then.
		const bool emulate_depth_range = !!(fragment_ctrl & RSX_SHADER_CONTROL_EMULATE_DEPTH_RANGE);
		const depth_bounds bounds = capture_depth_bounds(m_ctx->draw_state.depth_stencil, emulate_depth_range);
		// The mask is only meaningful on a multisampled target, and the
		// program-key rewrite in prepare applies the same gate.
		const bool sample_mask_emulation =
			m_ctx->draw_state.multisample.msaa_enabled &&
			m_ctx->fb.layout.aa_mode != rsx::surface_antialiasing::center_1_sample &&
			m_ctx->draw_state.multisample.sample_mask != 0xFFFF;
		const u32 sample_mask = sample_mask_emulation ? m_ctx->draw_state.multisample.sample_mask : 0xFFFFu;

		vec4_block* stipple = nullptr;
		if (!frame.stipple_valid ||
			frame.stipple_ring != frame.constants.stipple_address() ||
			frame.stipple_bounds_min != bounds.min ||
			frame.stipple_bounds_max != bounds.max ||
			frame.stipple_sample_mask != sample_mask ||
			dirty.test(rsx::draw_state_t::group::stipple))
		{
			stipple = frame.constants.alloc_stipple();
			if (!stipple)
			{
				note_draw_dropped("draw-constants");
				return;
			}

			std::memcpy(stipple, m_ctx->register_state->polygon_stipple_pattern(), stipple_pattern_block_count * sizeof(vec4_block));

			vec4_block& rasteriser_state = stipple[stipple_pattern_block_count];
			rasteriser_state.v[0] = bounds.min;
			rasteriser_state.v[1] = bounds.max;
			rasteriser_state.v[2] = std::bit_cast<f32>(sample_mask);
			rasteriser_state.v[3] = 0.0f;

			frame.stipple_index = frame.constants.stipple_index();
			frame.stipple_ring = frame.constants.stipple_address();
			frame.stipple_bounds_min = bounds.min;
			frame.stipple_bounds_max = bounds.max;
			frame.stipple_sample_mask = sample_mask;
			frame.stipple_valid = true;
			dirty.clear(rsx::draw_state_t::group::stipple);
		}

#if MTL_DEBUG_LOGS
		// The traces below read the blocks by index; the pointers above are only
		// set when a block was written this draw.
		if (!context)
		{
			context = frame.constants.vertex_context_block(frame.vertex_context_index);
		}
		if (!fragment)
		{
			fragment = frame.constants.fragment_context_block(frame.fragment_context_index);
		}
		if (!sampler)
		{
			sampler = frame.constants.sampler_info_block(frame.sampler_info_index);
		}
		if (!stipple)
		{
			stipple = frame.constants.stipple_block(frame.stipple_index);
		}
#endif // MTL_DEBUG_LOGS

		// The transform constants were uploaded by the prepare phase,
		// while this subdraw's registers were still live, and the block index
		// travels with the subdraw.  The ring address is bound below because a
		// later subdraw may have grown the ring since.
		params->vertex_base_index = input.index_rebase ? input.min_index : 0;
		params->vertex_index_offset = input.vertex_index_offset;
		params->draw_id = 0;
		params->xform_constants_offset = transform_constants_index;
		params->vs_context_offset = frame.vertex_context_index;
		params->fs_context_offset = frame.fragment_context_index;
		params->fs_texture_base_index = frame.sampler_info_index;
		params->fs_stipple_pattern_offset = frame.stipple_index;
		params->reserved = 0;

#if MTL_DEBUG_LOGS
		// TODO(excise): level 5; the transform constants of a bounded prefix.  The
		// block lives in this subdraw's ring, which may be a retired buffer by
		// now, so the values are printed only while the current ring owns it.
		if (trace && transform_constants_ring == frame.constants.vertex_constants_address())
		{
			const vec4_block* block = frame.constants.transform_constants_data() + transform_constants_index;
			const u32 reloc_count = (frame.compiled_vertex && !frame.compiled_vertex->has_indexed_constants)
				? static_cast<u32>(frame.compiled_vertex->constant_ids.size())
				: 0u;

			MTL_NOTE(5, "Metal 4: transform constants, index %u, reloc %u, vp base 0x%x, [0] %.4f %.4f %.4f %.4f [1] %.4f %.4f %.4f %.4f [2] %.4f %.4f %.4f %.4f [3] %.4f %.4f %.4f %.4f",
				transform_constants_index, reloc_count, m_ctx->program.vertex_program.base_address,
				static_cast<f64>(block[0].v[0]), static_cast<f64>(block[0].v[1]), static_cast<f64>(block[0].v[2]), static_cast<f64>(block[0].v[3]),
				static_cast<f64>(block[1].v[0]), static_cast<f64>(block[1].v[1]), static_cast<f64>(block[1].v[2]), static_cast<f64>(block[1].v[3]),
				static_cast<f64>(block[2].v[0]), static_cast<f64>(block[2].v[1]), static_cast<f64>(block[2].v[2]), static_cast<f64>(block[2].v[3]),
				static_cast<f64>(block[3].v[0]), static_cast<f64>(block[3].v[1]), static_cast<f64>(block[3].v[2]), static_cast<f64>(block[3].v[3]));
		}
#endif // MTL_DEBUG_LOGS

		// The literal block was filled by the pre-pass, before the pass
		// opened.  A pre-pass that could not stage it drops the subdraw here.
		usz fragment_constant_count = m_prepared_fragment.count;

		if (m_prepared_fragment.valid)
		{
			params->fs_constants_offset = m_prepared_fragment.offset;
		}
		else if (!stage_fragment_constants(params, trace, fragment_constant_count))
		{
			return;
		}

#if MTL_DEBUG_LOGS
		// EXCISE-BEGIN freeze-fs-offset-variant
		// TODO(excise): level 5; MTL_PROBE_VARIANT=freeze-fs-offset[=<n>].  Force the
		// index every draw reads, so the strobe can be split into "wrong offset" and
		// "right offset, wrong bytes" with one run.
		if (freeze_fs_offset_armed())
		{
			const u32 forced = freeze_fs_offset_value();

			if (params->fs_constants_offset != forced)
			{
				static u64 s_lines = 0;

				if (s_lines++ < 256)
				{
					MTL_NOTE(5, "Metal 4: freeze fs offset frame %u fp %u fill %u -> %u",
						static_cast<u32>(diagnostic_frame_index),
						frame.compiled_fragment ? frame.compiled_fragment->id : 0u,
						params->fs_constants_offset, forced);
				}

				params->fs_constants_offset = forced;
			}
		}
		// EXCISE-END freeze-fs-offset-variant

		// EXCISE-BEGIN literal-provenance-draw
		// TODO(excise): level 5; MTL_PROBE_VARIANT=literal-provenance.  Classify what
		// this draw reads against the fill.  The id is the next global draw id, which
		// the per-draw record below then takes, so the two lines join.
		if (frame.compiled_fragment && literal_provenance_armed())
		{
			literal_provenance_draw(frame.compiled_fragment->id,
				static_cast<u32>(frame.compiled_fragment->constant_offsets.size()),
				params->fs_constants_offset,
				frame.constants.fragment_constants_address(),
				frame.constants.fragment_constants_data(),
				static_cast<const u8*>(m_ctx->program.fragment_program.get_data()),
				m_ctx->program.fragment_program.ucode_length,
				static_cast<u64>(diagnostic_global_draw_id) + 1u,
				static_cast<u32>(diagnostic_frame_index));
		}
		// EXCISE-END literal-provenance-draw
#endif // MTL_DEBUG_LOGS

		// The descriptor pairs were built while this subdraw's array offsets were
		// current, because the fill reads those registers and the clause's later
		// dependencies have since moved them.
		std::memcpy(&params->attrib_data[0][0], layout_data.data(), sizeof(params->attrib_data));

#if MTL_DEBUG_LOGS
		// TODO(excise): level 5; one subdraw as the GPU received it.  The record is
		// written after the descriptor is filled and before the draw is encoded, so
		// it names the exact bytes and state the command buffer captures.  A
		// reconstruction at flip time cannot do this: the ring may grow and the
		// pipeline may be released before the flip.
		if (probe::at_least(5))
		{
			const areau scissor_region = scaled_scissor(m_ctx->draw_state.scissor, m_ctx->fb.layout,
				RSX(m_ctx)->resolution_scaling_config);
			draw_record record;
			record.global_id = ++diagnostic_global_draw_id;
			record.frame_id = static_cast<u32>(diagnostic_frame_index);

			// The ABI field is unread by every shader, so the record's id can
			// travel in the block and a dumped draw-parameter block joins its
			// record without a second index.
			params->draw_id = record.global_id;
			record.subdraw = sub_index;
			record.command = static_cast<u32>(draw_call.command);
			record.primitive = static_cast<u32>(draw_call.primitive);
			record.flags = (input.has_index_buffer ? 1u : 0u) | (input.index_rebase ? 2u : 0u) |
				(frame.interpreter_active ? 4u : 0u) | (required.second ? 8u : 0u);
			record.index_type = static_cast<u32>(input.index_type);
			record.index_count = input.vertex_draw_count;
			record.index_offset = input.index_offset;
			record.index_length = input.index_length;
			record.vertex_count = vertex_count;
			record.vertex_base = vertex_base;
			record.vertex_index_offset = input.vertex_index_offset;
			record.vertex_base_index = params->vertex_base_index;
			record.min_index = input.min_index;
			record.max_index = input.max_index;
			record.persistent_base = persistent_base;
			record.volatile_base = volatile_base;
			record.persistent_bytes = static_cast<u32>(required.first);
			record.volatile_bytes = static_cast<u32>(required.second);
			record.vp_id = frame.current_vp_id;
			record.fp_id = frame.current_fp_id;
			record.pipeline_key = frame.current_pipeline_key;
			record.pipeline_state = reinterpret_cast<u64>(frame.current_pipeline_state);
			record.vertex_desc_hash = static_cast<u32>(probe::fnv1a(params->attrib_data, sizeof(params->attrib_data)));
			record.xform_offset = params->xform_constants_offset;
			record.vs_context_offset = params->vs_context_offset;
			record.fs_context_offset = params->fs_context_offset;
			record.fs_constants_offset = params->fs_constants_offset;
			record.fs_texture_base_index = params->fs_texture_base_index;
			record.fs_stipple_offset = params->fs_stipple_pattern_offset;
			record.blend_values_index = (m_ctx->program.fragment_program.ctrl & (RSX_SHADER_CONTROL_PROGRAMMABLE_BLENDING | RSX_SHADER_CONTROL_LOGIC_OP))
				? frame.constants.blend_values_index() : 0;

			for (u32 target = 0; target < 4; ++target)
			{
				record.color_target[target] = m_ctx->fb.layout.color_addresses[target];
			}

			record.color_format = static_cast<u32>(m_ctx->fb.layout.color_format);
			record.depth_target = m_ctx->fb.layout.zeta_address;
			record.depth_format = static_cast<u32>(m_ctx->fb.layout.depth_format);
			record.width = m_ctx->fb.layout.width;
			record.height = m_ctx->fb.layout.height;

			// EXCISE-BEGIN fp-producer-ledger allow-control-flow: the ledger arm records the producer and returns
			// TODO(excise): level 5; an RSX render target whose memory covers a
			// tracked defect quad is a GPU producer.  Recorded once per distinct
			// target address per thread, so the cost is a compare per draw.
			if (rsx::producer_ledger::enabled())
			{
				thread_local u32 last_color[4] = {};
				thread_local u32 last_depth = 0;

				for (u32 index = 0; index < frame.attachments.color_count() && index < 4; ++index)
				{
					mtl::surface* color = frame.attachments.color(index);

					if (!color)
					{
						continue;
					}

					const auto range = color->get_memory_range();

					if (range.valid() && range.start != last_color[index])
					{
						last_color[index] = range.start;
						rsx::producer_ledger::record_surface(range.start, range.length(), "render-target");
					}
				}

				if (mtl::surface* depth = frame.attachments.depth())
				{
					const auto range = depth->get_memory_range();

					if (range.valid() && range.start != last_depth)
					{
						last_depth = range.start;
						rsx::producer_ledger::record_surface(range.start, range.length(), "depth-target");
					}
				}
			}
			// EXCISE-END fp-producer-ledger
			record.scissor[0] = scissor_region.x1;
			record.scissor[1] = scissor_region.y1;
			record.scissor[2] = scissor_region.width();
			record.scissor[3] = scissor_region.height();

			for (u32 axis = 0; axis < 4; ++axis)
			{
				record.viewport[axis] = frame.current_viewport[axis];
			}

			record.blend_hash = frame.current_blend_hash;
			record.depth_hash = frame.current_depth_hash;
			record.raster_hash = frame.current_raster_hash;

			for (u32 unit = 0; unit < 16; ++unit)
			{
				record.attrib_desc[unit] = params->attrib_data[unit][0];
				record.attrib_offset[unit] = params->attrib_data[unit][1];

				const auto& tex = m_ctx->register_state->fragment_textures[unit];

				if (!tex.enabled())
				{
					continue;
				}

				record.tex_addr[unit] = rsx::get_address(m_ctx, tex.offset(), tex.location());
				record.tex_format[unit] = static_cast<u32>(tex.format());
				record.tex_width[unit] = tex.width();
				record.tex_height[unit] = tex.height();
				record.tex_sampler_hash[unit] = static_cast<u32>(
					probe::fnv1a(&frame.fragment_textures[unit].sampler, sizeof(frame.fragment_textures[unit].sampler)));

				// The sampler registers, packed so a difference is visible in the
				// manifest: a smear is a filter or LOD defect and the identity of
				// the cached object cannot say which.
				record.tex_sampler_flags[unit] =
					(static_cast<u32>(tex.min_filter()) & 0x7) |
					((static_cast<u32>(tex.mag_filter()) & 0x3) << 3) |
					((static_cast<u32>(tex.wrap_s()) & 0x7) << 5) |
					((static_cast<u32>(tex.wrap_t()) & 0x7) << 8) |
					((static_cast<u32>(tex.wrap_r()) & 0x7) << 11) |
					((static_cast<u32>(tex.max_aniso()) & 0xf) << 14);
				record.tex_lod[unit][0] = tex.min_lod();
				record.tex_lod[unit][1] = tex.max_lod();
				record.tex_lod[unit][2] = tex.bias();
				record.tex_mip[unit] = tex.mipmap();
				record.tex_pitch[unit] = tex.pitch();
				record.tex_dimension[unit] = static_cast<u32>(tex.get_extended_texture_dimension());
				record.tex_format_ex[unit] = tex.remap();

				// The table entry the draw is about to write, not the guest's
				// request.  capture.py joins these to the host-sample dump so a
				// sampling fault can be read as "wrong object" or "right object".
				record.texture_id[unit] = frame.fragment_textures[unit].texture._impl;
				record.sampler_id[unit] = frame.fragment_textures[unit].sampler._impl;
			}

			// The hashes are the cheap cross-frame discriminator; the bytes are in
			// the dump, so a hash only has to answer "did this input change".
			record.hash_persistent = (persistent_data && required.first)
				? static_cast<u32>(probe::fnv1a(persistent_data, required.first)) : 0;
			record.hash_volatile = (volatile_data && required.second)
				? static_cast<u32>(probe::fnv1a(volatile_data, required.second)) : 0;

			const void* index_data = frame.constants.index_ring().data();
			record.hash_index = (index_data && input.index_length)
				? static_cast<u32>(probe::fnv1a(static_cast<const u8*>(index_data) + input.index_offset, input.index_length)) : 0;

			const vec4_block* xform = frame.constants.transform_constants_data();
			// Block index 0 is a valid block, so it is not a validity test (the
			// same mistake the fragment-constant sites below had).
			record.hash_xform = xform
				? static_cast<u32>(probe::fnv1a(xform + params->xform_constants_offset, 4 * sizeof(vec4_block))) : 0;

			const usz fragment_constant_count = frame.compiled_fragment ? frame.compiled_fragment->constant_offsets.size() : 0;
			const vec4_block* fragment_constants = frame.constants.fragment_constants_data();
			// `fs_constants_offset`, like every ring index, is 0 for the first block
			// of a slot.  It is not a presence bit: a program whose constants are the
			// first allocation of the frame has offset 0 and is exactly the program
			// that has to be described.  The count is the presence test.
			record.hash_fragment_constants = (fragment_constants && fragment_constant_count)
				? static_cast<u32>(probe::fnv1a(fragment_constants + params->fs_constants_offset, fragment_constant_count * sizeof(vec4_block))) : 0;

			record.hash_sampler = static_cast<u32>(probe::fnv1a(sampler, sampler_info_count * sizeof(sampler_info)));

			// TODO(excise): level 5; the frame's colour-target tally, for every
			// draw.  Bounded by the twelve targets a frame realistically writes.
			if (diagnostic_capture_active() && record.color_target[0])
			{
				diagnostic_target_tally* entry = nullptr;

				for (u32 index = 0; index < diagnostic_frame_target_count; ++index)
				{
					if (diagnostic_frame_targets[index].address == record.color_target[0])
					{
						entry = &diagnostic_frame_targets[index];
						break;
					}
				}

				if (!entry && diagnostic_frame_target_count < 12)
				{
					entry = &diagnostic_frame_targets[diagnostic_frame_target_count++];
					entry->address = record.color_target[0];
					entry->format = record.color_format;
				}

				if (entry)
				{
					++entry->draws;
					entry->world += m_ctx->program.fragment_program.ucode_length >= 3000 ? 1u : 0u;
				}
			}

			// TODO(excise): level 5; the world draw as the GPU ran it.  The tail
			// words are read from fragment_constants_data(), the same
			// StorageModeShared memory the shader fetches, so this line carries the
			// shader's input (including fc[67]/fc[68]), the target, the raster state
			// and the bound texture objects together.  A dark world is then a
			// comparison of this line against the fill and the target readback.
			if (diagnostic_capture_active() && record.fp_id && m_ctx->program.fragment_program.ucode_length >= 3000 &&
				diagnostic_world_state_lines < 16384)
			{
				++diagnostic_world_state_lines;

				u32 tail[8] = {};

				// `fs_constants_offset` is an index, not a presence bit: offset 0 is
				// the first block of the slot and is a legitimate world program.
				if (fragment_constants && fragment_constant_count >= 2)
				{
					const vec4_block* block = fragment_constants + params->fs_constants_offset;
					std::memcpy(&tail[0], &block[fragment_constant_count - 2], 16);
					std::memcpy(&tail[4], &block[fragment_constant_count - 1], 16);
				}

				MTL_NOTE(5, "Metal 4: world draw %u fp %u ucode %u+%u fc count %u index %u base 0x%llx tail %08x %08x %08x %08x / %08x %08x %08x %08x target 0x%x fmt 0x%x %ux%u depth 0x%x fmt 0x%x vp %.2f %.2f %.2f %.2f scissor %u,%u,%u,%u blend 0x%x depth 0x%x raster 0x%x",
					record.global_id, record.fp_id, m_ctx->program.fragment_program.offset,
					m_ctx->program.fragment_program.ucode_length,
					static_cast<u32>(fragment_constant_count), record.fs_constants_offset,
					static_cast<unsigned long long>(frame.constants.fragment_constants_address()),
					tail[0], tail[1], tail[2], tail[3], tail[4], tail[5], tail[6], tail[7],
					record.color_target[0], record.color_format, record.width, record.height,
					record.depth_target, record.depth_format,
					static_cast<f64>(record.viewport[0]), static_cast<f64>(record.viewport[1]),
					static_cast<f64>(record.viewport[2]), static_cast<f64>(record.viewport[3]),
					record.scissor[0], record.scissor[1], record.scissor[2], record.scissor[3],
					record.blend_hash, record.depth_hash, record.raster_hash);

				// TODO(excise): level 5; the same tail as numbers.  The words are
				// the f32 the shader fetches (the buffer is post-fill), so `f` is
				// what the epilogue multiplies by; `want` is the 32-bit reversal of
				// that word, which is the value the guest animates.  Printing both
				// keeps the class of this draw readable without an offline decode.
				MTL_NOTE(5, "Metal 4: world tail %u f %.6g %.6g %.6g %.6g / %.6g %.6g %.6g %.6g want %.6g %.6g %.6g %.6g / %.6g %.6g %.6g %.6g",
					record.global_id,
					static_cast<f64>(std::bit_cast<f32>(tail[0])), static_cast<f64>(std::bit_cast<f32>(tail[1])),
					static_cast<f64>(std::bit_cast<f32>(tail[2])), static_cast<f64>(std::bit_cast<f32>(tail[3])),
					static_cast<f64>(std::bit_cast<f32>(tail[4])), static_cast<f64>(std::bit_cast<f32>(tail[5])),
					static_cast<f64>(std::bit_cast<f32>(tail[6])), static_cast<f64>(std::bit_cast<f32>(tail[7])),
					static_cast<f64>(std::bit_cast<f32>(std::byteswap(tail[0]))), static_cast<f64>(std::bit_cast<f32>(std::byteswap(tail[1]))),
					static_cast<f64>(std::bit_cast<f32>(std::byteswap(tail[2]))), static_cast<f64>(std::bit_cast<f32>(std::byteswap(tail[3]))),
					static_cast<f64>(std::bit_cast<f32>(std::byteswap(tail[4]))), static_cast<f64>(std::bit_cast<f32>(std::byteswap(tail[5]))),
					static_cast<f64>(std::bit_cast<f32>(std::byteswap(tail[6]))), static_cast<f64>(std::bit_cast<f32>(std::byteswap(tail[7]))));

				char textures[640];
				usz used = std::snprintf(textures, sizeof(textures), "Metal 4: world draw %u textures", record.global_id);

				for (u32 unit = 0; unit < 16; ++unit)
				{
					if (record.tex_addr[unit])
					{
						used += std::snprintf(textures + used, sizeof(textures) - used,
							" t%u=0x%x/f0x%x/%ux%u/tid0x%llx",
							unit, record.tex_addr[unit], record.tex_format[unit],
							record.tex_width[unit], record.tex_height[unit],
							static_cast<unsigned long long>(record.texture_id[unit]));
					}
				}

				MTL_NOTE(5, "%s", textures);

				// TODO(excise): level 5; the head of the constant file, which is
				// where a program keeps the light direction, the light colour and
				// the material factors.  A transposed tail is one failure; a zero
				// light vector here is the other, and the two produce the same dark
				// world.  Raw words, so the reader compares them with fill.log
				// without a float round-trip.
				if (fragment_constants && fragment_constant_count)
				{
					const vec4_block* block = fragment_constants + params->fs_constants_offset;
					u32 head[16] = {};
					const u32 quads = fragment_constant_count < 4 ? static_cast<u32>(fragment_constant_count) : 4u;

					std::memcpy(head, block, quads * sizeof(vec4_block));

					MTL_NOTE(5, "Metal 4: world fc %u fp %u quads %u head %08x %08x %08x %08x / %08x %08x %08x %08x / %08x %08x %08x %08x / %08x %08x %08x %08x",
						record.global_id, record.fp_id, quads,
						head[0], head[1], head[2], head[3], head[4], head[5], head[6], head[7],
						head[8], head[9], head[10], head[11], head[12], head[13], head[14], head[15]);
				}

				// TODO(excise): level 5; the blend the world draw actually used.  A
				// blend enabled with a zero-alpha source, or a colour mask that drops
				// a channel, darkens a lit world without a single wrong constant.
				const auto& blend = m_ctx->draw_state.blend;
				const auto& mask = blend.color_mask[0];

				MTL_NOTE(5, "Metal 4: world state %u fp %u write mask %u%u%u%u blend mask 0x%x src %u/%u dst %u/%u eq %u/%u dither %u logic 0x%x ring %s",
					record.global_id, record.fp_id,
					mask.r ? 1u : 0u, mask.g ? 1u : 0u, mask.b ? 1u : 0u, mask.a ? 1u : 0u,
					static_cast<u32>(blend.enable_mask),
					static_cast<u32>(blend.sfactor_rgb), static_cast<u32>(blend.sfactor_a),
					static_cast<u32>(blend.dfactor_rgb), static_cast<u32>(blend.dfactor_a),
					static_cast<u32>(blend.equation_rgb), static_cast<u32>(blend.equation_a),
					blend.dither_enabled ? 1u : 0u,
					blend.logic_op_enabled ? static_cast<u32>(blend.logic_operation) : 0u,
					frame.fragment_constants_ring == frame.constants.fragment_constants_address() ? "same" : "stale");
			}

			frame.constants.record_draw(record);
		}
#endif // MTL_DEBUG_LOGS

#if MTL_DEBUG_LOGS
		// TODO(excise): level 5; the full geometry dump of the first subdraws.
		if (diagnostic_geometry < 9)
		{
			const u32 geometry = diagnostic_geometry - 1;

			// TODO(excise): level 5; sampled byte dump.
			MTL_NOTE(5, "Metal 4: geometry %u, primitive %u, min %u, max %u, base %u, count %u, draw count %u, rebase %u, index buffer %u type %u offset %u length %u, required %u/%u",
				geometry, static_cast<u32>(draw_call.primitive), input.min_index, input.max_index, vertex_base, vertex_count,
				input.vertex_draw_count, input.index_rebase ? 1u : 0u, input.has_index_buffer ? 1u : 0u,
				static_cast<u32>(input.index_type), input.index_offset, input.index_length, required.first, required.second);

			// TODO(excise): level 5; sampled byte dump.
			MTL_NOTE(5, "Metal 4: geometry %u, attribute mask 0x%x, blocks %u, volatile blocks %u, registers %u, branch bits 0x%x, z %.4f..%.4f, point %.3f",
				geometry, frame.vertex_layout.attribute_mask, static_cast<u32>(frame.vertex_layout.interleaved_blocks.size()),
				static_cast<u32>(frame.vertex_layout.volatile_blocks.size()), static_cast<u32>(frame.vertex_layout.referenced_registers.size()),
				context->transform_branch_bits, static_cast<f64>(context->z_near), static_cast<f64>(context->z_far),
				static_cast<f64>(context->point_size));

			// TODO(excise): level 5; sampled byte dump.
			MTL_NOTE(5, "Metal 4: geometry %u, scale offset %.4f %.4f %.4f %.4f | %.4f %.4f %.4f %.4f | %.4f %.4f %.4f %.4f | %.4f %.4f %.4f %.4f",
				geometry,
				static_cast<f64>(context->scale_offset_mat[0]), static_cast<f64>(context->scale_offset_mat[1]),
				static_cast<f64>(context->scale_offset_mat[2]), static_cast<f64>(context->scale_offset_mat[3]),
				static_cast<f64>(context->scale_offset_mat[4]), static_cast<f64>(context->scale_offset_mat[5]),
				static_cast<f64>(context->scale_offset_mat[6]), static_cast<f64>(context->scale_offset_mat[7]),
				static_cast<f64>(context->scale_offset_mat[8]), static_cast<f64>(context->scale_offset_mat[9]),
				static_cast<f64>(context->scale_offset_mat[10]), static_cast<f64>(context->scale_offset_mat[11]),
				static_cast<f64>(context->scale_offset_mat[12]), static_cast<f64>(context->scale_offset_mat[13]),
				static_cast<f64>(context->scale_offset_mat[14]), static_cast<f64>(context->scale_offset_mat[15]));

			for (usz block_index = 0; block_index < frame.vertex_layout.interleaved_blocks.size(); ++block_index)
			{
				const auto& block = *frame.vertex_layout.interleaved_blocks[block_index];

				// TODO(excise): level 5; sampled byte dump.
				MTL_NOTE(5, "Metal 4: geometry %u, block %u, stride %u, base offset %u, location %u, address 0x%x, interleaved %u, single vertex %u, range %u..%u, attributes %u",
					geometry, static_cast<u32>(block_index), static_cast<u32>(block.attribute_stride), block.base_offset,
					static_cast<u32>(block.memory_location), block.real_offset_address, block.interleaved ? 1u : 0u,
					block.single_vertex ? 1u : 0u, block.vertex_range.first, block.vertex_range.second,
					static_cast<u32>(block.locations.size()));

				for (const auto& attribute : block.locations)
				{
					// TODO(excise): level 5; sampled byte dump.
					MTL_NOTE(5, "Metal 4: geometry %u, block %u, attribute %u, modulo %u, frequency %u",
						geometry, static_cast<u32>(block_index), static_cast<u32>(attribute.index),
						attribute.modulo ? 1u : 0u, static_cast<u32>(attribute.frequency));
				}

				const u32 first = block.real_offset_address + (block.single_vertex ? 0 : vertex_base * block.attribute_stride);
				// TODO(excise): level 5; sampled byte dump.
				MTL_NOTE(5, "Metal 4: geometry %u, block %u, guest 0x%x: %s",
					geometry, static_cast<u32>(block_index), first, dump_guest(first, 16).c_str());
			}

			// TODO(excise): level 5; sampled byte dump.
			MTL_NOTE(5, "Metal 4: geometry %u, persistent stream %u bytes at %u: %s",
				geometry, required.first, persistent_base, dump_bytes(persistent_data, std::min<usz>(required.first, 96)).c_str());
			// TODO(excise): level 5; sampled byte dump.
			MTL_NOTE(5, "Metal 4: geometry %u, volatile stream %u bytes at %u: %s",
				geometry, required.second, volatile_base, dump_bytes(volatile_data, std::min<usz>(required.second, 96)).c_str());

			for (u32 index = 0; index < 16; ++index)
			{
				// TODO(excise): level 5; sampled byte dump.
				MTL_NOTE(5, "Metal 4: geometry %u, attribute %u, placement %u, attrib_data %d %d",
					geometry, index, static_cast<u32>(frame.vertex_layout.attribute_placement[index]),
					params->attrib_data[index][0], params->attrib_data[index][1]);
			}

			// TODO(excise): level 5; sampled byte dump.
			MTL_NOTE(5, "Metal 4: geometry %u, pass colors %u size %ux%u, base index %u, index offset %u, xform %u, vs context %u, fs context %u, fs texture base %u",
				geometry, frame.attachments.color_count(), frame.attachments.width(), frame.attachments.height(),
				params->vertex_base_index, params->vertex_index_offset, params->xform_constants_offset,
				params->vs_context_offset, params->fs_context_offset, params->fs_texture_base_index);

			// TODO(excise): level 5; sampled byte dump.
			MTL_NOTE(5, "Metal 4: geometry %u, vertex program base 0x%x output mask 0x%x ctrl 0x%x, fragment ctrl 0x%x ucode %u, compiled vertex %u mask 0x%x, compiled fragment %u mask 0x%x, rop control 0x%x, alpha ref %.4f",
				geometry,
				m_ctx->program.vertex_program.base_address, m_ctx->program.vertex_program.output_mask, m_ctx->program.vertex_program.ctrl,
				m_ctx->program.fragment_program.ctrl, m_ctx->program.fragment_program.ucode_length,
				frame.compiled_vertex ? frame.compiled_vertex->id : 0u,
				frame.compiled_vertex ? frame.compiled_vertex->color_output_mask : 0u,
				frame.compiled_fragment ? frame.compiled_fragment->id : 0u,
				frame.compiled_fragment ? frame.compiled_fragment->color_output_mask : 0u,
				fragment->rop_control, static_cast<f64>(fragment->alpha_ref));
		}
#endif // MTL_DEBUG_LOGS

#if MTL_DEBUG_LOGS
		// TODO(excise): level 3 and level 5; the bound units and the vertex dump of a
		// bounded prefix of the geometry stream.
		if (trace)
		{
			for (u32 unit = 0; unit < 16; ++unit)
			{
				if (!(m_ctx->program.fp_metadata.referenced_textures_mask & (1u << unit)))
				{
					continue;
				}

				const sampler_info& info = sampler[unit];

				// TODO(excise): level 3; per-event trace line.
				MTL_NOTE(3, "Metal 4: unit %u, base %u, scale %.6f %.6f %.6f, bias %.6f %.6f %.6f, clamp %.4f %.4f %.4f %.4f, remap 0x%x, control 0x%x",
					unit, params->fs_texture_base_index,
					static_cast<f64>(info.scale[0]), static_cast<f64>(info.scale[1]), static_cast<f64>(info.scale[2]),
					static_cast<f64>(info.bias[0]), static_cast<f64>(info.bias[1]), static_cast<f64>(info.bias[2]),
					static_cast<f64>(info.clamp_min[0]), static_cast<f64>(info.clamp_min[1]),
					static_cast<f64>(info.clamp_max[0]), static_cast<f64>(info.clamp_max[1]),
					info.remap, info.control);
			}

			// TODO(excise): level 3; per-event trace line.
			MTL_NOTE(3, "Metal 4: fragment context, rop 0x%x, alpha ref %.4f, fog %.4f %.4f mode %u, wpos %.4f %.4f %.4f, fs context %u, vs context %u, xform %u",
				fragment->rop_control, static_cast<f64>(fragment->alpha_ref),
				static_cast<f64>(fragment->fog_param0), static_cast<f64>(fragment->fog_param1), fragment->fog_mode,
				static_cast<f64>(fragment->wpos_scale), static_cast<f64>(fragment->wpos_bias[0]), static_cast<f64>(fragment->wpos_bias[1]),
				params->fs_context_offset, params->vs_context_offset, params->xform_constants_offset);

			const u32 stride = frame.vertex_layout.interleaved_blocks.empty()
				? 0u
				: static_cast<u32>(frame.vertex_layout.interleaved_blocks[0]->attribute_stride);

			if (persistent_data && stride)
			{
				const u8* stream = static_cast<const u8*>(persistent_data);

				for (u32 vertex = 0; vertex < 4; ++vertex)
				{
					const u8* source = stream + static_cast<usz>(vertex) * stride;
					f32 in_pos[4] = {};

					for (u32 channel = 0; channel < 3; ++channel)
					{
						const u32 word = (static_cast<u32>(source[channel * 4 + 0]) << 24)
							| (static_cast<u32>(source[channel * 4 + 1]) << 16)
							| (static_cast<u32>(source[channel * 4 + 2]) << 8)
							| static_cast<u32>(source[channel * 4 + 3]);
						std::memcpy(&in_pos[channel], &word, 4);
					}

					in_pos[3] = 1.0f;

					// TODO(excise): level 5; the components the trace above does not
					// use.  A position format of four components would take its w from
					// the fourth word, so the word is printed next to the forced 1.0.
					const u8* raw = stream + static_cast<usz>(vertex) * stride;
					const auto be_float = [](const u8* source, u32 index) {
						const u32 word = (static_cast<u32>(source[index * 4 + 0]) << 24)
							| (static_cast<u32>(source[index * 4 + 1]) << 16)
							| (static_cast<u32>(source[index * 4 + 2]) << 8)
							| static_cast<u32>(source[index * 4 + 3]);
						f32 value = 0.0f;
						std::memcpy(&value, &word, 4);
						return value;
					};
					const f32 raw3 = (stride >= 16) ? be_float(raw, 3) : 0.0f;
					const f32 raw4 = (stride >= 20) ? be_float(raw, 4) : 0.0f;

					// The generated vertex program scales and offsets the fetched
					// position by the context matrix and applies nothing else
					// (vs-0.metal:363-381), so the trace must do the same.
					f32 clip[4] = {};
					for (u32 column = 0; column < 4; ++column)
					{
						for (u32 row = 0; row < 4; ++row)
						{
							clip[column] += in_pos[row] * context->scale_offset_mat[row * 4 + column];
						}
					}

					const f64 w = static_cast<f64>(clip[3]);

					// TODO(excise): level 5; sampled byte dump.
					MTL_NOTE(5, "Metal 4: vertex %u, guest %.4f %.4f %.4f, clip %.4f %.4f %.4f %.4f, ndc %.4f %.4f %.4f, raw w %.4f tc %.4f",
						vertex,
						static_cast<f64>(in_pos[0]), static_cast<f64>(in_pos[1]), static_cast<f64>(in_pos[2]),
						static_cast<f64>(clip[0]), static_cast<f64>(clip[1]), static_cast<f64>(clip[2]), static_cast<f64>(clip[3]),
						static_cast<f64>(clip[0]) / w, static_cast<f64>(clip[1]) / w, static_cast<f64>(clip[2]) / w,
						static_cast<f64>(raw3), static_cast<f64>(raw4));
				}
			}
		}
#endif // MTL_DEBUG_LOGS

#if MTL_DEBUG_LOGS
		// TODO(excise): level 5; the draw summary of one capture frame.  The
		// fragment-constant count is here because a program that reads no
		// constants cannot explain a lit surface, and that is a question a black
		// frame raises immediately.
		if (diagnostic_capture_active())
		{
			const usz fragment_constant_count = frame.compiled_fragment ? frame.compiled_fragment->constant_offsets.size() : 0;
			const u32 capture_stride = frame.vertex_layout.interleaved_blocks.empty()
				? 0u
				: static_cast<u32>(frame.vertex_layout.interleaved_blocks[0]->attribute_stride);

			MTL_NOTE(5, "Metal 4: capture geometry frame %llu, primitive %u count %u base %u, vp %u fp %u, fp constants %llu fs offset %u, textures dims 0x%x shadow 0x%x redirect 0x%x msaa 0x%x, rop 0x%x alpha %.4f, fog %.4f %.4f mode %u, wpos %.4f %.4f %.4f, attr mask 0x%x blocks %u stride %u",
				static_cast<unsigned long long>(diagnostic_frame_index),
				static_cast<u32>(draw_call.primitive), vertex_count, vertex_base,
				frame.compiled_vertex ? frame.compiled_vertex->id : 0u,
				frame.compiled_fragment ? frame.compiled_fragment->id : 0u,
				static_cast<unsigned long long>(fragment_constant_count), params->fs_constants_offset,
				m_ctx->program.fragment_program.texture_state.texture_dimensions,
				m_ctx->program.fragment_program.texture_state.shadow_textures,
				m_ctx->program.fragment_program.texture_state.redirected_textures,
				m_ctx->program.fragment_program.texture_state.multisampled_textures,
				fragment->rop_control, static_cast<f64>(fragment->alpha_ref),
				static_cast<f64>(fragment->fog_param0), static_cast<f64>(fragment->fog_param1), fragment->fog_mode,
				static_cast<f64>(fragment->wpos_scale), static_cast<f64>(fragment->wpos_bias[0]), static_cast<f64>(fragment->wpos_bias[1]),
				frame.vertex_layout.attribute_mask,
				static_cast<u32>(frame.vertex_layout.interleaved_blocks.size()), capture_stride);

			// TODO(excise): level 5; the vertex description of the captured draw.
			// The vertex trace rebuilds the quad from the host stream and forces a
			// w of 1, so it proves the stream and the matrix; it does not prove the
			// descriptor the GPU decodes.  A descriptor that reads four components
			// where the stream holds three supplies a fetched w the trace hides, and
			// a zero w clips the whole quad.
			MTL_NOTE(5, "Metal 4: capture input frame %llu, indexed %u draw count %u index offset %u length %u rebase %u, vertex base %u count %u, persistent %u volatile %u, required %u/%u, attrib0 %d %d, attrib8 %d %d",
				static_cast<unsigned long long>(diagnostic_frame_index),
				input.has_index_buffer ? 1u : 0u, input.vertex_draw_count,
				input.index_offset, input.index_length, input.index_rebase ? 1u : 0u,
				vertex_base, vertex_count, persistent_base, volatile_base,
				static_cast<u32>(required.first), static_cast<u32>(required.second),
				params->attrib_data[0][0], params->attrib_data[0][1],
				params->attrib_data[8][0], params->attrib_data[8][1]);

			// TODO(excise): level 5; the matrix and clip range that scale the captured
			// draw.  The trace applies the matrix but never prints it, so a degenerate
			// z row cannot be told from a z of zero.
			MTL_NOTE(5, "Metal 4: capture context frame %llu, z %.4f..%.4f, scale offset %.4f %.4f %.4f %.4f | %.4f %.4f %.4f %.4f | %.4f %.4f %.4f %.4f | %.4f %.4f %.4f %.4f",
				static_cast<unsigned long long>(diagnostic_frame_index),
				static_cast<f64>(context->z_near), static_cast<f64>(context->z_far),
				static_cast<f64>(context->scale_offset_mat[0]), static_cast<f64>(context->scale_offset_mat[1]),
				static_cast<f64>(context->scale_offset_mat[2]), static_cast<f64>(context->scale_offset_mat[3]),
				static_cast<f64>(context->scale_offset_mat[4]), static_cast<f64>(context->scale_offset_mat[5]),
				static_cast<f64>(context->scale_offset_mat[6]), static_cast<f64>(context->scale_offset_mat[7]),
				static_cast<f64>(context->scale_offset_mat[8]), static_cast<f64>(context->scale_offset_mat[9]),
				static_cast<f64>(context->scale_offset_mat[10]), static_cast<f64>(context->scale_offset_mat[11]),
				static_cast<f64>(context->scale_offset_mat[12]), static_cast<f64>(context->scale_offset_mat[13]),
				static_cast<f64>(context->scale_offset_mat[14]), static_cast<f64>(context->scale_offset_mat[15]));
		}
#endif // MTL_DEBUG_LOGS

		// The substituted vertex push constant carries the draw-parameter block
		// index.
		*vs_params = frame.constants.draw_parameters_index();

		// The binds of this subdraw.  A block the shader indexes by offset is bound
		// once at the ring base; a block it reads at offset zero is bound at its
		// own block.
		argument_binds binds;
		binds.vertex_context = frame.constants.vertex_context_address();
		// The ring this subdraw's transform block lives in, which is not
		// necessarily the clause's last one if a later subdraw grew it.
		binds.vertex_constants = transform_constants_ring;
		// The rings may have grown since this subdraw was staged.  Bind the buffer
		// this subdraw's offsets were reserved in, not the clause's last one.
		binds.vertex_persistent_stream = MTL::ResourceID{ persistent_stream_id };
		binds.vertex_volatile_stream = MTL::ResourceID{ volatile_stream_id };
		binds.vertex_draw_parameters = frame.constants.draw_parameters_address();
		binds.vertex_draw_params = frame.constants.vertex_draw_params_block_address();
		// The vertex stage always declares the predicate slot, so it always
		// receives a valid word.  Outside a conditional region that word is all
		// ones; inside one it is the newest query's visibility counter.
		binds.conditional_render_predicate = m_conditional_render_predicate
			? m_conditional_render_predicate
			: frame.zcull_control.predicate_default_address();
		binds.instancing_lookup = frame.instancing_lookup;
		binds.instancing_constants = frame.instancing_constants;
		binds.fragment_constants = frame.constants.fragment_constants_address();
		binds.fragment_state = frame.constants.fragment_context_address();
		binds.fragment_texture_params = frame.constants.sampler_info_address();
		binds.fragment_stipple = frame.constants.stipple_address();

		// The units resolved for this clause.
		binds.vertex_textures = frame.vertex_textures;
		binds.fragment_textures = frame.fragment_textures;
		binds.fragment_stencil = frame.fragment_stencil;
		binds.fragment_depth_input = frame.depth_input;

#if MTL_DEBUG_LOGS
		// TODO(excise): level 5; the addresses the table will carry.  A shader that
		// reads zero where the block holds a value is a binding question, and the
		// block values the trace prints above are the CPU's copy until these
		// addresses agree with where it wrote.
		if (diagnostic_capture_active())
		{
			const u64 vc = static_cast<u64>(binds.vertex_constants);
			const u64 fc = static_cast<u64>(binds.fragment_constants);
			const u64 vsc = static_cast<u64>(binds.vertex_context);
			const u64 fsc = static_cast<u64>(binds.fragment_state);

			MTL_NOTE(5, "Metal 4: capture binds frame %llu, vc 0x%llx index %u -> 0x%llx, fc 0x%llx index %u -> 0x%llx, fs ctx 0x%llx index %u -> 0x%llx, vs ctx 0x%llx index %u, draw params 0x%llx index %u",
				static_cast<unsigned long long>(diagnostic_frame_index),
				static_cast<unsigned long long>(vc), params->xform_constants_offset,
				static_cast<unsigned long long>(vc + static_cast<u64>(params->xform_constants_offset) * 16ull),
				static_cast<unsigned long long>(fc), params->fs_constants_offset,
				static_cast<unsigned long long>(fc + static_cast<u64>(params->fs_constants_offset) * 16ull),
				static_cast<unsigned long long>(fsc), params->fs_context_offset,
				static_cast<unsigned long long>(fsc + static_cast<u64>(params->fs_context_offset) * 32ull),
				static_cast<unsigned long long>(vsc), params->vs_context_offset,
				static_cast<unsigned long long>(binds.vertex_draw_parameters), frame.constants.draw_parameters_index());
		}
#endif // MTL_DEBUG_LOGS

		if (m_ctx->program.fragment_program.ctrl & (RSX_SHADER_CONTROL_PROGRAMMABLE_BLENDING | RSX_SHADER_CONTROL_LOGIC_OP))
		{
			blend_values* blend = frame.constants.alloc_blend_values();
			if (!blend)
			{
				note_draw_dropped("blend-values");
				return;
			}

			// The block carries the blend configuration and the logic op, so it is
			// filled when either feature is on; the program reads only the part it
			// emulates.
			blend->reserved = 0;
			blend->blend_eqn = pack_blend_pair(
				static_cast<u32>(m_ctx->register_state->blend_equation_rgb()),
				static_cast<u32>(m_ctx->register_state->blend_equation_a()));
			blend->blend_sfactors = pack_blend_pair(
				static_cast<u32>(m_ctx->register_state->blend_func_sfactor_rgb()),
				static_cast<u32>(m_ctx->register_state->blend_func_sfactor_a()));
			blend->blend_dfactors = pack_blend_pair(
				static_cast<u32>(m_ctx->register_state->blend_func_dfactor_rgb()),
				static_cast<u32>(m_ctx->register_state->blend_func_dfactor_a()));

			std::copy(m_ctx->draw_state.blend.constant_color.begin(), m_ctx->draw_state.blend.constant_color.end(), blend->blend_constants);

			blend->logic_op = static_cast<u32>(m_ctx->register_state->logic_operation());

			binds.fragment_blend = frame.constants.blend_values_block_address();
		}

		// The pre-pass resolved every guest range this subdraw's staging reads
		// (the index array, the vertex stream, the fragment ucode and a
		// pipeline-dependency decode), so the recorder must still own the encoder
		// this draw entered with.  If it does not, a read faulted and the flush
		// ended the pass.  Encoding into an ended encoder faults inside
		// setArgumentTable:atStages: (the ended-encoder vertex fault inside the
		// driver), so the subdraw is
		// dropped.  The rest of the clause cannot use the ended pass either, so
		// the walk stops here; `frame.encoder` is cleared so the next draw opens a
		// fresh pass instead of repeating this check on a stale pointer.
		if (static_cast<MTL4::CommandEncoder*>(encoder) != frame.recorder.current_encoder())
		{
#if MTL_DEBUG_LOGS
			// TODO(excise): level 1; the drop is a correctness event, but the
			// message is only worth one line per run.
			static bool encoder_lost_reported = false;

			if (!encoder_lost_reported)
			{
				encoder_lost_reported = true;
				rsx_log.error("Metal 4: a guest read ended the open pass; the pre-pass missed a range");
			}
#endif // MTL_DEBUG_LOGS

			mtl::stats::get().pass_restarts.fetch_add(1, std::memory_order_relaxed);
			frame.encoder = nullptr;
			draw_call.end();
			return;
		}

		// A re-entered slot that had to take fresh objects has new argument tables,
		// and the binder's record of what it wrote no longer describes them.  A
		// skipped slot would then read null for the rest of the frame.
		if (frame.binder_generation != frame.recorder.table_generation())
		{
			frame.binder.reset();
			frame.interpreter_binder.reset();
			frame.binder_generation = frame.recorder.table_generation();
		}

		// Metal 4 captures the argument table once per draw, when the draw is
		// encoded, so the table is safe to mutate between draws but nothing is
		// captured at setArgumentTable (measured, 2026-10-22).  The binder writes
		// only the slots whose value changed, including a change to zero, and the
		// table is re-bound on every subdraw.
		bool vertex_written [[maybe_unused]] = false;
		bool fragment_written [[maybe_unused]] = false;

		{
			// TODO(excise): level 1; block timer.
			MTL_PERF_SCOPE(1, "draw/argument binds");

			// The interpreter draws from its own tables, so its compact sampler
			// arrays never collide with a regular draw's unit bindings in the shared
			// tables.
			MTL4::ArgumentTable* const vertex_argument_table = frame.interpreter_active
				? frame.recorder.interpreter_vertex_table()
				: frame.recorder.vertex_table();
			MTL4::ArgumentTable* const fragment_argument_table = frame.interpreter_active
				? frame.recorder.interpreter_fragment_table()
				: frame.recorder.fragment_table();

			if (frame.interpreter_active)
			{
				interpreter_bindings interpreter_vertex;
				interpreter_vertex.instructions = frame.interpreter_vertex_instructions;

				interpreter_bindings interpreter_fragment;
				interpreter_fragment.instructions = frame.interpreter_fragment_instructions;

				const interpreter_texture_mapping& mapping = frame.interpreter_mapping;

				if (mapping.is_single())
				{
					// The single-type shader declares a 16-element array and indexes
					// it by the RSX unit.  The compact range is the highest referenced
					// unit plus one, so only the units the body can read are bound
					//
					interpreter_fragment.texture_count = frame.interpreter_texture_count;

					for (u32 unit = 0; unit < frame.interpreter_texture_count; ++unit)
					{
						interpreter_fragment.textures[unit] = frame.fragment_textures[unit];
					}
				}
				else
				{
					// The mixed shader's arrays are packed by dimension.  The compact
					// index of a unit is its type's prefix plus its position in that
					// type, and the binder writes that index into the interpreter's
					// 12..27 texture range.
					u32 count = 0;

					for (u32 unit = 0; unit < 16; ++unit)
					{
						if (!(mapping.referenced_mask & (1u << unit)))
						{
							continue;
						}

						const u32 index = mapping.global_index(unit);
						interpreter_fragment.textures[index] = frame.fragment_textures[unit];
						count = std::max(count, index + 1);
					}

					interpreter_fragment.texture_count = count;
				}

				vertex_written = frame.interpreter_binder.bind_interpreter(
					vertex_argument_table, true, binds, interpreter_vertex);
				fragment_written = frame.interpreter_binder.bind_interpreter(
					fragment_argument_table, false, binds, interpreter_fragment);
			}
			else
			{
				vertex_written = frame.binder.bind(vertex_argument_table, true, binds);
				fragment_written = frame.binder.bind(fragment_argument_table, false, binds);
			}

			// EXCISE-BEGIN encoder-provenance-check
			// TODO(excise): level 1; the encoder this bind is about to name.  The
			// driver faults inside setArgumentTable:atStages: on an encoder that was
			// already ended (an ended-encoder vertex fault inside the driver is
			// exactly the signature this check exists to catch), so
			// the recorder is the authority: a stamp that moved since the pass
			// opened, or a pointer that is not the recorder's, names the transition
			// that ended this encoder.  One report per run.
			if (probe::at_least(1) && encoder &&
				(encoder != static_cast<MTL4::RenderCommandEncoder*>(frame.recorder.current_encoder()) ||
					frame.encoder_stamp != frame.recorder.encoder_stamp()))
			{
				static bool diagnostic_encoder_reported = false;

				if (!diagnostic_encoder_reported)
				{
					diagnostic_encoder_reported = true;
					rsx_log.error("Metal 4: the draw's encoder %p is stale: recorder %p, frame.encoder %p, stamp %u, recorder stamp %u, slot %u, buffer open %u, draw %u",
						static_cast<void*>(encoder),
						static_cast<void*>(frame.recorder.current_encoder()),
						static_cast<void*>(frame.encoder),
						frame.encoder_stamp, frame.recorder.encoder_stamp(), frame.recorder.slot(),
						frame.recorder.buffer_open() ? 1u : 0u, diagnostic_global_draw_id);
					frame.recorder.dump_encoder_events("bind on a stale encoder");
				}
			}
			// EXCISE-END encoder-provenance-check

			// Metal 4 captures a table's contents when the draw is
			// encoded, not at setArgumentTable, so the same table on the same
			// encoder does not need naming again.  A re-entered slot with fresh
			// tables changes the pointer, and a new encoder changes the latch.
			if (frame.table_encoder != encoder || frame.last_vertex_table != vertex_argument_table)
			{
				encoder->setArgumentTable(vertex_argument_table, MTL::RenderStageVertex);
				frame.last_vertex_table = vertex_argument_table;
				// One release counter for the per-subdraw table cost.
				stats::get().table_binds.fetch_add(1, std::memory_order_relaxed);
			}

			if (frame.table_encoder != encoder || frame.last_fragment_table != fragment_argument_table)
			{
				encoder->setArgumentTable(fragment_argument_table, MTL::RenderStageFragment);
				stats::get().table_binds.fetch_add(1, std::memory_order_relaxed);
				frame.last_fragment_table = fragment_argument_table;
			}

			frame.table_encoder = encoder;
		}

		// TODO(excise): level 2; the argument-table bind stream.  A bind runs once per
		// subdraw, so it is counted here and the trace stays a bounded prefix.
		MTL_PROBE_LATCH(2, "draw/bind");
		// TODO(excise): level 2; the binder writes only the slots whose value changed,
		// so a written and a cached table are different signatures (area N).
		if (vertex_written)
		{
			MTL_PROBE_LATCH(2, "bind/vertex table written");
		}
		else
		{
			MTL_PROBE_LATCH(2, "bind/vertex table cached");
		}

		// EXCISE-BEGIN fragment-table-latch
		if (fragment_written)
		{
			MTL_PROBE_LATCH(2, "bind/fragment table written");
		}
		else
		{
			MTL_PROBE_LATCH(2, "bind/fragment table cached");
		}
		// EXCISE-END fragment-table-latch

#if MTL_DEBUG_LOGS
		static u32 diagnostic_binds = 0;
		static u32 diagnostic_vertex_writes = 0;
		static u32 diagnostic_fragment_writes = 0;

		diagnostic_vertex_writes += vertex_written ? 1u : 0u;
		diagnostic_fragment_writes += fragment_written ? 1u : 0u;

		if (diagnostic_binds < 24)
		{
			// TODO(excise): level 3; the first subdraw binds of the run only.
			MTL_NOTE(3, "Metal 4: bind %u, vertex written %u, fragment written %u, vertex texture 0 (0x%llx, 0x%llx), fragment unit 0 (0x%llx, 0x%llx), unit 1 (0x%llx, 0x%llx)",
				diagnostic_binds, vertex_written ? 1u : 0u, fragment_written ? 1u : 0u,
				static_cast<unsigned long long>(binds.vertex_textures[0].texture._impl),
				static_cast<unsigned long long>(binds.vertex_textures[0].sampler._impl),
				static_cast<unsigned long long>(binds.fragment_textures[0].texture._impl),
				static_cast<unsigned long long>(binds.fragment_textures[0].sampler._impl),
				static_cast<unsigned long long>(binds.fragment_textures[1].texture._impl),
				static_cast<unsigned long long>(binds.fragment_textures[1].sampler._impl));

			MTL_NOTE(3, "Metal 4: bind %u, push constant index %u (of %u), draw parameters base 0x%llx, vertex base %u offset %u, xform %u, vs context %u, fs context %u, fs constants %u, fs texture base %u, attrib0 %d %d, attrib8 %d %d",
				diagnostic_binds, *vs_params, frame.constants.draw_parameters_index(),
				static_cast<unsigned long long>(frame.constants.draw_parameters_address()),
				params->vertex_base_index, params->vertex_index_offset, params->xform_constants_offset,
				params->vs_context_offset, params->fs_context_offset, params->fs_constants_offset,
				params->fs_texture_base_index,
				params->attrib_data[0][0], params->attrib_data[0][1],
				params->attrib_data[8][0], params->attrib_data[8][1]);

			for (u32 unit = 0; unit < 4; ++unit)
			{
				const sampler_info& info = sampler[unit];

				MTL_NOTE(3, "Metal 4: bind %u, texture parameters %u, scale %.4f %.4f %.4f, bias %.4f %.4f %.4f, clamp %.4f %.4f %.4f %.4f, remap 0x%x, control 0x%x",
					diagnostic_binds, unit,
					static_cast<f64>(info.scale[0]), static_cast<f64>(info.scale[1]), static_cast<f64>(info.scale[2]),
					static_cast<f64>(info.bias[0]), static_cast<f64>(info.bias[1]), static_cast<f64>(info.bias[2]),
					static_cast<f64>(info.clamp_min[0]), static_cast<f64>(info.clamp_min[1]),
					static_cast<f64>(info.clamp_max[0]), static_cast<f64>(info.clamp_max[1]),
					info.remap, info.control);
			}

			MTL_NOTE(3, "Metal 4: bind %u, vertex writes %u, fragment writes %u (of %u binds)",
				diagnostic_binds, diagnostic_vertex_writes, diagnostic_fragment_writes, diagnostic_binds + 1);
		}

		diagnostic_binds++;
#endif // MTL_DEBUG_LOGS

		m_ctx->stats.setup_time += m_profiler.duration();

		// Stage: resolve the host topology and emit the draw.  The bind
		// above already left the encoder and the tables in the state this stage
		// reads, so the call is the whole tail of the subdraw.
		encode_subdraw({ &input, encoder, flat, index_address, vertex_base, vertex_count,
			required.first, required.second, sub_index });
	}

}

#endif // RSX_ENABLE_METAL4
