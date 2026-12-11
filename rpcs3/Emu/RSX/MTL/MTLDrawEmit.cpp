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

#include "MTLFlushQueue.h"
#include "MTLDrawStages.h"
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

	namespace
	{
		// Defined below with the other capture dumps; the visitor above it calls it.
		// Both the declaration and the calls are capture-only, so the release build
		// carries neither.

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
						return {};
					}

					const u32 written = ::write_index_array_for_non_indexed_non_native_primitive_to_buffer(
						static_cast<char*>(dst), clause.primitive, vertex_count, flat);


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


		// The programmable-blend push constant.  The
		// factor and equation fields pack the RSX enums, RGB in the low half and
		// alpha in the high half (RSXProgrammableBlendPrologue.glsl:7-9,106-108).
		u32 pack_blend_pair(u32 rgb, u32 a)
		{
			return (rgb & 0xffff) | (a << 16);
		}
	}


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


			params->fs_constants_offset = frame.constants.fragment_constants_index();


		}

		params->fs_constants_offset = frame.fragment_constants_index;

		return true;
	}

	void MTLGSRender::emit_geometry(u32 sub_index)
	{
		m_profiler.start();
		frame_resources& frame = *m_frame_resources;
		MTL4::RenderCommandEncoder* encoder = frame.encoder;
		auto& draw_call = m_ctx->register_state->current_draw_clause;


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


		const bool trace = false;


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


		// The descriptor pairs were built while this subdraw's array offsets were
		// current, because the fill reads those registers and the clause's later
		// dependencies have since moved them.
		std::memcpy(&params->attrib_data[0][0], layout_data.data(), sizeof(params->attrib_data));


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


		m_ctx->stats.setup_time += m_profiler.duration();

		// Stage: resolve the host topology and emit the draw.  The bind
		// above already left the encoder and the tables in the state this stage
		// reads, so the call is the whole tail of the subdraw.
		encode_subdraw({ &input, encoder, flat, index_address, vertex_base, vertex_count,
			required.first, required.second, sub_index });
	}

}

#endif // RSX_ENABLE_METAL4
