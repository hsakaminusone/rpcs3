#include "stdafx.h"
#include "ProgramStateCache.h"
#include "ProgramStateCache512.h"
#include "Emu/system_config.h"
#include "Emu/RSX/Core/RSXDriverState.h"
#include "Emu/RSX/RSXThread.h"
// EXCISE-BEGIN fp-literal-write-watch-include
#include "Emu/RSX/Core/RSXProgramWriteWatch.h"
// EXCISE-END fp-literal-write-watch-include
#include "util/sysinfo.hpp"

#include <bit>
#include <cmath>
#include <stack>

#if defined(ARCH_X64)
#include "emmintrin.h"
#endif

#ifdef ARCH_ARM64
#ifndef _MSC_VER
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wstrict-aliasing"
#pragma GCC diagnostic ignored "-Wold-style-cast"
#endif
#include "Emu/CPU/sse2neon.h"
#ifndef _MSC_VER
#pragma GCC diagnostic pop
#endif
#endif

using namespace program_hash_util;


usz vertex_program_utils::get_vertex_program_ucode_hash(const RSXVertexProgram &program)
{
 	// Checksum as hash with rotated data
 	const void* instbuffer = program.data.data();
 	u32 instIndex = 0;
 	usz acc0 = 0;
 	usz acc1 = 0;

 	do
 	{
 		if (program.instruction_mask[instIndex])
 		{
 			const auto inst = v128::loadu(instbuffer, instIndex);
 			const usz tmp0 = std::rotr(inst._u64[0], instIndex * 2);
 			acc0 += tmp0;
 			const usz tmp1 = std::rotr(inst._u64[1], (instIndex * 2) + 1);
 			acc1 += tmp1;
 		}

 		instIndex++;
 	} while (instIndex < (program.data.size() / 4));
	return acc0 + acc1;
 }

vertex_program_utils::vertex_program_metadata vertex_program_utils::analyse_vertex_program(const u32* data, u32 entry, RSXVertexProgram& dst_prog)
{
	vertex_program_utils::vertex_program_metadata result{};
	//u32 last_instruction_address = 0;
	//u32 first_instruction_address = entry;

	bit_set<rsx::max_vertex_program_instructions> instructions_to_patch;
	std::pair<u32, u32> instruction_range{ umax, 0 };
	bool has_branch_instruction = false;
	std::stack<u32, std::vector<u32>> call_stack;

	D3 d3{};
	D2 d2{};
	D1 d1{};
	D0 d0{};

	auto walk_function = [&](auto&& self, u32 start, bool fast_exit) -> void
	{
		u32 current_instruction = start;
		std::set<u32> conditional_targets;

		while (true)
		{
			ensure(current_instruction < rsx::max_vertex_program_instructions);

			if (result.instruction_mask[current_instruction])
			{
				if (!fast_exit)
				{
					// This can be harmless if a dangling RET was encountered before.
					// This can also be legal in case of BRB...BRI loops since BRIs are conditional. Might just be a loop with exit cond.
					rsx_log.warning("vp_analyser: Possible infinite loop detected");
				}

				// There is never any reason to continue scanning after self-intersecting on the control-flow tree.
				break;
			}

			const auto instruction = v128::loadu(&data[current_instruction * 4]);
			d1.HEX = instruction._u32[1];
			d2.HEX = instruction._u32[2];
			d3.HEX = instruction._u32[3];

			// Touch current instruction
			result.instruction_mask.set(current_instruction, true);
			instruction_range.first = std::min(current_instruction, instruction_range.first);
			instruction_range.second = std::max(current_instruction, instruction_range.second);

			// Whether to check if the current instruction references an input stream
			auto input_attribute_ref = [&]()
			{
				if (!d1.input_src)
				{
					// It is possible to reference ATTR0, but this is mandatory anyway. No need to explicitly test for it
					return;
				}

				const auto ref_mask = (1u << d1.input_src);
				if ((result.referenced_inputs_mask & ref_mask) == 0)
				{
					// Type is encoded in the first 2 bits of each block
					const auto src0 = d2.src0l & 0x3;
					const auto src1 = d2.src1  & 0x3;
					const auto src2 = d3.src2l & 0x3;

					if ((src0 == RSX_VP_REGISTER_TYPE_INPUT) ||
						(src1 == RSX_VP_REGISTER_TYPE_INPUT) ||
						(src2 == RSX_VP_REGISTER_TYPE_INPUT))
					{
						result.referenced_inputs_mask |= ref_mask;
					}
				}
			};

			auto branch_to = [&](const u32 target)
			{
				input_attribute_ref();
				current_instruction = target;
			};

			// Basic vec op analysis, must be done before flow analysis
			switch (d1.vec_opcode)
			{
			case RSX_VEC_OPCODE_NOP:
			{
				break;
			}
			case RSX_VEC_OPCODE_TXL:
			{
				result.referenced_textures_mask |= (1 << d2.tex_num);
				[[ fallthrough ]];
			}
			default:
			{
				input_attribute_ref();
				break;
			}
			}

			bool static_jump = false;
			bool function_call = true;

			switch (d1.sca_opcode)
			{
			case RSX_SCA_OPCODE_NOP:
			{
				break;
			}
			case RSX_SCA_OPCODE_BRI:
			{
				d0.HEX = instruction._u32[0];
				static_jump = (d0.cond == 0x7);
				[[fallthrough]];
			}
			case RSX_SCA_OPCODE_BRB:
			{
				function_call = false;
				[[fallthrough]];
			}
			case RSX_SCA_OPCODE_CAL:
			case RSX_SCA_OPCODE_CLI:
			case RSX_SCA_OPCODE_CLB:
			{
				// Need to patch the jump address to be consistent wherever the program is located
				instructions_to_patch.set(current_instruction, true);
				has_branch_instruction = true;

				d0.HEX = instruction._u32[0];
				const u32 jump_address = (d0.iaddrh2 << 9) | (d2.iaddrh << 3) | d3.iaddrl;

				if (function_call)
				{
					call_stack.push(current_instruction + 1);
					branch_to(jump_address);
					continue;
				}
				else if (static_jump)
				{
					// NOTE: This will skip potential jump target blocks between current->target
					branch_to(jump_address);
					continue;
				}
				else
				{
					// Set possible end address and proceed as usual
					conditional_targets.emplace(jump_address);
					instruction_range.second = std::max(jump_address, instruction_range.second);
				}

				break;
			}
			case RSX_SCA_OPCODE_RET:
			{
				if (call_stack.empty())
				{
					rsx_log.error("vp_analyser: RET found outside subroutine call");
				}
				else
				{
					branch_to(call_stack.top());
					call_stack.pop();
					continue;
				}

				break;
			}
			default:
			{
				input_attribute_ref();
				break;
			}
			}

			// Check exit conditions...
			if (d3.end)
			{
				// We have seen an end of instructions marker.
				// Multiple exits may exist, usually skipped over by branching. Do not exit on end unless there is no branching.
				if (!has_branch_instruction || fast_exit || current_instruction >= instruction_range.second)
				{
					// Conditions:
					// 1. No branching so far. This will always be the exit.
					// 2. Fast exit flag is set. This happens when walking through subroutines.
					// 3. We've gone beyond the known instruction range. In this scenario, this is the furthest end marker seen so far. It has to be reached by some earlier branch.
					break;
				}
			}
			else if ((current_instruction + 1) == rsx::max_vertex_program_instructions)
			{
				// No more instructions to read.
				break;
			}

			current_instruction++;
		}

		for (const u32 target : conditional_targets)
		{
			if (!result.instruction_mask[target])
			{
				self(self, target, true);
			}
		}
	};

	if (g_cfg.video.debug_program_analyser)
	{
		fs::file dump(fs::get_cache_dir() + "shaderlog/vp_analyser.bin", fs::rewrite);
		dump.write(&entry, 4);
		dump.write(data, rsx::max_vertex_program_instructions * 16);
		dump.close();
	}

	walk_function(walk_function, entry, false);

	const u32 instruction_count = (instruction_range.second - instruction_range.first + 1);
	result.ucode_length = instruction_count * 16;

	dst_prog.base_address = instruction_range.first;
	dst_prog.entry = entry;
	dst_prog.data.resize(instruction_count * 4);
	dst_prog.instruction_mask = (result.instruction_mask >> instruction_range.first);

	if (!has_branch_instruction)
	{
		ensure(instruction_range.first == entry);
		std::memcpy(dst_prog.data.data(), data + (instruction_range.first * 4), result.ucode_length);
	}
	else
	{
		for (u32 i = instruction_range.first, count = 0; i <= instruction_range.second; ++i, ++count)
		{
			const u32* instruction = &data[i * 4];
			u32* dst = &dst_prog.data[count * 4];

			if (result.instruction_mask[i])
			{
				v128::storeu(v128::loadu(instruction), dst);

				if (instructions_to_patch[i])
				{
					d0.HEX = dst[0];
					d2.HEX = dst[2];
					d3.HEX = dst[3];

					u32 address = (d0.iaddrh2 << 9) | (d2.iaddrh << 3) | d3.iaddrl;
					address -= instruction_range.first;

					d0.iaddrh2 = (address >> 9) & 0x1;
					d2.iaddrh = (address >> 3) & 0x3F;
					d3.iaddrl = (address & 0x7);
					dst[0] = d0.HEX;
					dst[2] = d2.HEX;
					dst[3] = d3.HEX;

					dst_prog.jump_table.emplace(address);
				}
			}
			else
			{
				v128::storeu({}, dst);
			}
		}

		// Typical ubershaders have the dispatch at the top with subroutines following. However...
		// some games have the dispatch block at the end and the subroutines above them.
		// We need to simulate a jump-to-entry in this situation
		// Normally this condition is handled by the conditional_targets walk, but sometimes this doesn't work due to cyclic branches
		if (instruction_range.first < dst_prog.entry)
		{
			// Is there a subroutine that jumps into the entry? If not, add to jump table
			const auto target = dst_prog.entry - instruction_range.first;
			dst_prog.jump_table.insert(target);
		}

		// Verification
		for (const u32 target : dst_prog.jump_table)
		{
			if (!dst_prog.instruction_mask[target])
			{
				rsx_log.error("vp_analyser: Failed, branch target 0x%x was not resolved", target);
			}
		}
	}

	result.referenced_inputs_mask |= 1u; // VPOS is always enabled, else no rendering can happen
	// The metadata carries the hash once, at analysis time, so a consumer that
	// needs it per draw never has to re-hash the ucode.
	result.ucode_hash = get_vertex_program_ucode_hash(dst_prog);
	return result;
}

usz vertex_program_storage_hash::operator()(const RSXVertexProgram &program) const
{
#ifdef ARCH_X64
	usz ucode_hash;

		if (utils::has_avx512_icl())
		{
			ucode_hash = get_vertex_program_ucode_hash_512(program);
		}
		else
		{
			ucode_hash = vertex_program_utils::get_vertex_program_ucode_hash(program);
		}
#else
	const usz ucode_hash = vertex_program_utils::get_vertex_program_ucode_hash(program);
#endif
	const u32 state_params[] =
	{
		program.ctrl,
		program.output_mask,
		program.texture_state.texture_dimensions,
		program.texture_state.multisampled_textures,
	};
	const usz metadata_hash = rpcs3::hash_array(state_params);
	return rpcs3::hash64(ucode_hash, metadata_hash);
}


bool vertex_program_compare::operator()(const RSXVertexProgram &binary1, const RSXVertexProgram &binary2) const
{
	if (!compare_properties(binary1, binary2))
	{
		return false;
	}

	if (binary1.data.size() != binary2.data.size() ||
		binary1.jump_table != binary2.jump_table)
	{
		return false;
	}

#ifdef ARCH_X64
	if (utils::has_avx512_icl())
	{
		return vertex_program_compare_512(binary1, binary2);
	}
#endif

	const void* instBuffer1 = binary1.data.data();
	const void* instBuffer2 = binary2.data.data();
	usz instIndex = 0;
	while (instIndex < (binary1.data.size() / 4))
	{
		if (binary1.instruction_mask[instIndex])
		{
			const auto inst1 = v128::loadu(instBuffer1, instIndex);
			const auto inst2 = v128::loadu(instBuffer2, instIndex);
			if (inst1._u ^ inst2._u)
			{
				return false;
			}
		}

		instIndex++;
	}

	return true;
}

bool vertex_program_compare::compare_properties(const RSXVertexProgram& binary1, const RSXVertexProgram& binary2)
{
	return binary1.output_mask == binary2.output_mask &&
		binary1.ctrl == binary2.ctrl &&
		binary1.texture_state == binary2.texture_state;
}

bool fragment_program_utils::is_any_src_constant(v128 sourceOperand)
{
	const u64 masked = sourceOperand._u64[1] & 0x30000000300;
	return (sourceOperand._u32[1] & 0x300) == 0x200 || (static_cast<u32>(masked) == 0x200 || static_cast<u32>(masked >> 32) == 0x200);
}

usz fragment_program_utils::get_fragment_program_ucode_size(const void* ptr)
{
	const auto instBuffer = ptr;
	usz instIndex = 0;
	while (true)
	{
		const v128 inst = v128::loadu(instBuffer, instIndex);
		const bool end = (inst._u32[0] >> 8) & 0x1;
		const bool is_flow_control = !!(inst._u32[2] & 0x800000);

		if (!is_flow_control && is_any_src_constant(inst))
		{
			instIndex += 2;
			if (end)
				return instIndex * 4 * 4;
			continue;
		}
		instIndex++;
		if (end)
			return (instIndex)* 4 * 4;
	}
}

fragment_program_utils::fragment_program_metadata fragment_program_utils::analyse_fragment_program(const void* ptr)
{
	fragment_program_utils::fragment_program_metadata result{};
	result.program_start_offset = -1;
	const auto instBuffer = ptr;
	s32 index = 0;

	// Find the start of the program
	while (true)
	{
		const auto inst = v128::loadu(instBuffer, index);

		// NOTE: We don't need to check opcode_hi here. 0x40=BRK which doesn't matter outside flow-control.
		const u32 opcode = (inst._u32[0] >> 16) & 0x3F;
		if (opcode)
		{
			// We found the start of the program, don't advance the index
			result.program_start_offset = index * 16;
			break;
		}

		if ((inst._u32[0] >> 8) & 0x1)
		{
			result.program_start_offset = index * 16;
			result.program_ucode_length = 16;
			result.is_nop_shader = true;
			result.ucode_hash = get_fragment_program_ucode_hash(
				static_cast<const u8*>(instBuffer) + result.program_start_offset,
				result.program_ucode_length);
			return result;
		}

		index++;
	}

	while (true)
	{
		const auto inst = v128::loadu(instBuffer, index);
		const auto d0 = OPDEST::from_be32(inst._u32[0]);
		const auto opcode_hi = (inst._u32[2] >> 23u) & 0x1u; // SRC1::from_be32(inst._u32[2]).opcode_hi
		const auto opcode = static_cast<rsx::assembler::FP_opcode>(d0.opcode | (opcode_hi << 6));

		switch (opcode)
		{
		case RSX_FP_OPCODE_TEX:
		case RSX_FP_OPCODE_TEXBEM:
		case RSX_FP_OPCODE_TXP:
		case RSX_FP_OPCODE_TXPBEM:
		case RSX_FP_OPCODE_TXD:
		case RSX_FP_OPCODE_TXB:
		case RSX_FP_OPCODE_TXL:
			result.referenced_textures_mask |= (1 << d0.tex_num);
			result.bx2_texture_reads_mask |= ((d0.exp_tex ? 1u : 0u) << d0.tex_num);
			break;
		case RSX_FP_OPCODE_PK4:
		case RSX_FP_OPCODE_UP4:
		case RSX_FP_OPCODE_PK2:
		case RSX_FP_OPCODE_UP2:
		case RSX_FP_OPCODE_PKB:
		case RSX_FP_OPCODE_UPB:
		case RSX_FP_OPCODE_PK16:
		case RSX_FP_OPCODE_UP16:
		case RSX_FP_OPCODE_PKG:
		case RSX_FP_OPCODE_UPG:
			result.has_pack_instructions = true;
			break;
		case RSX_FP_OPCODE_BRK:
		case RSX_FP_OPCODE_CAL:
		case RSX_FP_OPCODE_IFE:
		case RSX_FP_OPCODE_LOOP:
		case RSX_FP_OPCODE_REP:
		case RSX_FP_OPCODE_RET:
			// NOTE: Jump instructions are not yet proved to work outside of loops and if/else blocks
			// Otherwise we would need to follow the execution chain
			result.has_branch_instructions = true;
			break;
		default:
			break;
		}

		if (!opcode_hi && is_any_src_constant(inst))
		{
			// Instruction references constant, skip one slot occupied by data
			// NOTE: Data slots are not skipped by flow-control instructions
			index++;
			result.program_constants_buffer_length += 16;
		}

		index++;

		if ((inst._u32[0] >> 8) & 0x1)
		{
			break;
		}
	}

	result.program_ucode_length = (index - (result.program_start_offset / 16)) * 16;
	result.ucode_hash = get_fragment_program_ucode_hash(
		static_cast<const u8*>(instBuffer) + result.program_start_offset,
		result.program_ucode_length);
	return result;
}

usz fragment_program_utils::get_fragment_program_ucode_hash(const void* instbuffer, u32 ucode_length)
{
#ifdef ARCH_X64
	if (ucode_length >= 128 && utils::has_avx512_icl())
	{
		return get_fragment_program_ucode_hash_512(instbuffer, ucode_length);
	}
#endif

	// Checksum as hash with rotated data
	usz acc0 = 0;
	usz acc1 = 0;
	for (int instIndex = 0; instIndex < static_cast<int>(ucode_length / 16); instIndex++)
	{
		const auto inst = v128::loadu(instbuffer, instIndex);
		const usz tmp0 = std::rotr(inst._u64[0], instIndex * 2);
		acc0 += tmp0;
		const usz tmp1 = std::rotr(inst._u64[1], (instIndex * 2) + 1);
		acc1 += tmp1;

		// Skip constants
		if (const auto is_flow_control = !!(inst._u32[2] & 0x800000);
			!is_flow_control && fragment_program_utils::is_any_src_constant(inst))
		{
			instIndex++;
		}
	}
	return acc0 + acc1;
}

usz fragment_program_utils::get_fragment_program_ucode_hash(const RSXFragmentProgram& program)
{
	return get_fragment_program_ucode_hash(program.get_data(), program.ucode_length);
}

usz fragment_program_storage_hash::operator()(const RSXFragmentProgram& program) const
{
	const usz ucode_hash = fragment_program_utils::get_fragment_program_ucode_hash(program);
	const u32 state_params[] =
	{
		program.ctrl,
		program.two_sided_lighting ? 1u : 0u,
		program.texture_state.texture_dimensions,
		program.texture_state.shadow_textures,
		program.texture_state.redirected_textures,
		program.texture_state.multisampled_textures,
		program.texcoord_control_mask,
		program.mrt_buffers_count
	};
	const usz metadata_hash = rpcs3::hash_array(state_params);
	return rpcs3::hash64(ucode_hash, metadata_hash);
}

bool fragment_program_compare::operator()(const RSXFragmentProgram& binary1, const RSXFragmentProgram& binary2) const
{
	if (!compare_properties(binary1, binary2))
	{
		return false;
	}

	const void* instBuffer1 = binary1.get_data();
	const void* instBuffer2 = binary2.get_data();
#ifdef ARCH_X64
	if (binary1.ucode_length >= 128 && utils::has_avx512_icl())
	{
		const auto inst1 = v128::loadu(instBuffer1, 0);
		const auto inst2 = v128::loadu(instBuffer2, 0);
		if (inst1._u ^ inst2._u)
		{
			return false;
		}
		return compare_fragment_program_ucode_512(instBuffer1, instBuffer2, binary1.ucode_length / 16);
	}
#endif
	for (usz instIndex = 0; instIndex < (binary1.ucode_length / 16); instIndex++)
	{
		const auto inst1 = v128::loadu(instBuffer1, instIndex);
		const auto inst2 = v128::loadu(instBuffer2, instIndex);

		if (inst1._u ^ inst2._u)
		{
			return false;
		}

		// Skip constants
		if (const auto is_flow_control = !!(inst1._u32[2] & 0x800000);
			!is_flow_control && fragment_program_utils::is_any_src_constant(inst1))
		{
			instIndex++;
		}
	}
	
	return true;
}

bool fragment_program_compare::compare_properties(const RSXFragmentProgram& binary1, const RSXFragmentProgram& binary2)
{
	return binary1.ucode_length == binary2.ucode_length &&
		binary1.ctrl == binary2.ctrl &&
		binary1.texture_state == binary2.texture_state &&
		binary1.texcoord_control_mask == binary2.texcoord_control_mask &&
		binary1.two_sided_lighting == binary2.two_sided_lighting &&
		binary1.mrt_buffers_count == binary2.mrt_buffers_count;
}

namespace rsx
{
#if defined(ARCH_X64) || defined(ARCH_ARM64)
	template <bool SanitizeNan = false>
	void write_fragment_constants_to_buffer_sse2(const std::span<f32>& buffer, const RSXFragmentProgram& rsx_prog, const std::vector<u32>& offsets_cache)
	{
		f32* dst = buffer.data();
		for (u32 offset_in_fragment_program : offsets_cache)
		{
			const char* data = static_cast<const char*>(rsx_prog.get_data()) + offset_in_fragment_program;

			const __m128i vector = _mm_loadu_si128(reinterpret_cast<const __m128i*>(data));
			const __m128i shuffled_vector = _mm_or_si128(_mm_slli_epi16(vector, 8), _mm_srli_epi16(vector, 8));

			if constexpr (SanitizeNan)
			{
				// Zero NaNs as a host driver workaround, realhw keeps NaN and Inf as is
				const auto masked = _mm_and_si128(shuffled_vector, _mm_set1_epi32(0x7fffffff));
				const auto valid = _mm_cmplt_epi32(masked, _mm_set1_epi32(0x7f800001));
				const auto result = _mm_and_si128(shuffled_vector, valid);
				_mm_stream_si128(utils::bless<__m128i>(dst), result);
			}
			else
			{
				_mm_stream_si128(utils::bless<__m128i>(dst), shuffled_vector);
			}

			dst += 4;
		}
	}
#else
	static inline void write_fragment_constants_to_buffer_fallback(const std::span<f32>& buffer, const RSXFragmentProgram& rsx_prog, const std::vector<u32>& offsets_cache, bool sanitize)
	{
		f32* dst = buffer.data();

		for (usz offset_in_fragment_program : offsets_cache)
		{
			const char* data = static_cast<const char*>(rsx_prog.get_data()) + offset_in_fragment_program;

			for (u32 i = 0; i < 4; i++)
			{
				const u32 value = reinterpret_cast<const u32*>(data)[i];
				const u32 shuffled = ((value >> 8) & 0xff00ff) | ((value << 8) & 0xff00ff00);

				if (sanitize && (shuffled & 0x7fffffff) > 0x7f800000)
				{
					dst[i] = 0.f;
				}
				else
				{
					dst[i] = std::bit_cast<f32>(shuffled);
				}
			}

			dst += 4;
		}
	}
#endif

	void write_fragment_constants_to_buffer(const std::span<f32>& buffer, const RSXFragmentProgram& rsx_prog, const std::vector<u32>& offsets_cache, bool sanitize)
	{
#if defined(ARCH_X64) || defined(ARCH_ARM64)
		auto write_fn = sanitize
			? write_fragment_constants_to_buffer_sse2<true>
			: write_fragment_constants_to_buffer_sse2<false>;
		write_fn(buffer, rsx_prog, offsets_cache);
#else
		write_fragment_constants_to_buffer_fallback(buffer, rsx_prog, offsets_cache, sanitize);
#endif

		// EXCISE-BEGIN fp-literal-fixsrc
		// TODO(excise): level 5; the fill-side provenance join.  The fill reads
		// its literals from the program image in guest memory and get_data() is
		// a host pointer into that image, so vm::get_addr recovers the exact EA
		// of every quad.  One line per (program, image address) makes a delivered
		// word joinable to the store that produced it by address instead of by
		// matching a value that changes every frame.  Bounded to 512 images.
		static const char* const src_path = std::getenv("RSX_FP_LITERAL_FIX_LOG");

		if (src_path)
		{
			struct src_entry
			{
				u32 offset;
				u32 ea;
			};

			static src_entry s_src_seen[512] = {};
			static u32 s_src_count = 0;

			const u8* image = static_cast<const u8*>(rsx_prog.get_data());
			const u32 image_ea = image ? static_cast<u32>(vm::get_addr(image)) : 0;
			bool known = !image_ea;

			for (u32 i = 0; i < s_src_count && !known; ++i)
			{
				known = s_src_seen[i].offset == rsx_prog.offset && s_src_seen[i].ea == image_ea;
			}

			if (!known && s_src_count < 512)
			{
				s_src_seen[s_src_count++] = { rsx_prog.offset, image_ea };

				if (std::FILE* out = std::fopen(src_path, "a"))
				{
					std::fprintf(out, "fixsrc fp %u ea %08x len %u quads %u\n",
						rsx_prog.offset, image_ea, rsx_prog.ucode_length,
						static_cast<u32>(offsets_cache.size()));
					std::fclose(out);
				}
			}
		}
		// EXCISE-END fp-literal-fixsrc

		// EXCISE-BEGIN fp-literal-reverse-variant
		// TODO(excise): level 5; the functional oracle for the trailing literal
		// block.  A lane whose value as the fill produced it is not a plausible
		// float, but whose 32-bit byte reversal is, is replaced by the reversal.
		// The test is the diagnosis: the authored lanes of the same quad (2 and
		// 1) are plausible and are never touched, so a correct image cannot come
		// from damaging them.  No shipping path reads the environment variable.
		unsigned s_reversed = 0;

		static const char* const mode = std::getenv("RSX_FP_LITERAL_FIX");

		if (mode)
		{
			const bool reverse = std::strcmp(mode, "bswap32") == 0;
			const bool halves = std::strcmp(mode, "halves") == 0;
			// TODO(excise): level 5; the unconditional form, for the strobe
			// oracle.  The gated form above only replaces a lane whose delivered
			// value is not a plausible float, and `|v| > 1e6` misses the tiny
			// values (sub-1e-6) that produce most black presents.  This form
			// corrects the two animated lanes (0 and 2) of the trailing pair
			// whatever their magnitude, and leaves the authored lanes (1 and 3)
			// alone, so a lit world cannot come from damaging a correct lane.
			const bool forced_all = std::strcmp(mode, "bswap32-all") == 0;
			// TODO(excise): level 5; `bswap32-any` is the same functional oracle
			// with the trailing-pair restriction removed.  A lane is reversed
			// when it is not plausible but its byte reversal is, and its quad
			// carries at least one plausible lane (proof the quad otherwise
			// arrived in the fill's own `T` convention).  This reaches a stray
			// word in a non-trailing quad - the candidate for the residual
			// ground flicker (H7) that `bswap32-all` cannot see.
			const bool forced_any = std::strcmp(mode, "bswap32-any") == 0;
			const bool forced_reverse = forced_all || forced_any;

			const auto plausible_lane = [](f32 v) -> bool
			{
				return std::isfinite(v) && (v == 0.0f || (std::abs(v) >= 1.0e-6f && std::abs(v) <= 1.0e6f));
			};

			if ((reverse || halves || forced_reverse) && offsets_cache.size() >= 2)
			{
				// `bswap32-all` only visits the trailing pair; `bswap32-any`
				// visits every constant quad.
				const usz first = forced_any ? 0 : offsets_cache.size() - 2;

				for (usz i = first; i < offsets_cache.size(); ++i)
				{
					// TODO(excise): level 5; the world-shape guard.  The two
					// trailing quads of every image in this family are
					// `[W, 2.0, W, 1.0]`; the authored lanes 1 and 3 are the
					// signature, so a program that merely happens to be long
					// is never rewritten.  Read from the image and decode with
					// the fill's own convention, so this does not depend on a
					// non-temporal store being visible through a later load.
					if (forced_all)
					{
						const u8* guard_data = static_cast<const u8*>(rsx_prog.get_data());

						if (!guard_data || offsets_cache[i] + 16 > rsx_prog.ucode_length)
						{
							continue;
						}

						u32 guard_words[4] = {};
						std::memcpy(guard_words, guard_data + offsets_cache[i], 16);

						const auto as_t = [](u32 w) -> f32
						{
							return std::bit_cast<f32>(((w & 0x00ff00ffu) << 8) | ((w & 0xff00ff00u) >> 8));
						};

						if (as_t(guard_words[1]) != 2.0f || as_t(guard_words[3]) != 1.0f)
						{
							continue;
						}
					}

					// TODO(excise): level 5; the `bswap32-any` quad guard.
					// Reverse nothing in a quad whose lanes are all implausible
					// under `T`: with no plausible lane there is no evidence the
					// quad arrived in `T` at all, and a fully half-swapped quad
					// (the census's `c2`) is a different defect.  Counting on the
					// buffer, not the image, keeps the test independent of the
					// patcher's store visibility.
					u32 quad_plausible = 0;

					if (forced_any)
					{
						for (unsigned lane = 0; lane < 4; ++lane)
						{
							quad_plausible += plausible_lane(buffer[i * 4 + lane]) ? 1u : 0u;
						}

						if (quad_plausible == 0)
						{
							continue;
						}
					}

					for (unsigned lane = 0; lane < 4; ++lane)
					{
						if (forced_all && lane != 0 && lane != 2)
						{
							continue;
						}

						f32& slot = buffer[i * 4 + lane];
						const u32 raw = std::bit_cast<u32>(slot);
						const u32 alt = (halves && !forced_reverse)
							? ((raw << 16) | (raw >> 16))
							: std::byteswap(raw);
						const f32 candidate = std::bit_cast<f32>(alt);

						// TODO(excise): level 5; the plausibility gate.  `broken`
						// now covers both failure classes seen on the strobe:
						// positive/negative huge (>1e6) and tiny (<1e-6, the
						// majority of black presents).  A value already inside
						// the gameplay band is left alone, which is why the five
						// accidental in-band fills are not corrupted.
						const bool broken = !plausible_lane(slot);
						const bool sane = plausible_lane(candidate);
						const bool forced = forced_reverse && alt != raw && sane && broken;

						if (!forced && (!broken || !sane || alt == raw))
						{
							continue;
						}

						// EXCISE-BEGIN fp-producer-ledger
						// TODO(excise): level 5; register the lane the fill found
						// out of band.  `quad_ea` is the guest image address, so
						// the ledger seeds the quad and the origin report can
						// search for it.
						{
							const u8* image = static_cast<const u8*>(rsx_prog.get_data());
							const u32 quad_ea = image ? static_cast<u32>(vm::get_addr(image)) + offsets_cache[i] : 0;
							const u32 guest_word = ((raw & 0x00ff00ffu) << 8) | ((raw & 0xff00ff00u) >> 8);
							rsx::producer_ledger::note_defect(quad_ea + lane * 4, guest_word, "fill");
						}
						// EXCISE-END fp-producer-ledger

						static const char* const path = std::getenv("RSX_FP_LITERAL_FIX_LOG");

						if (path)
						{
							if (std::FILE* out = std::fopen(path, "a"))
							{
								const u8* image = static_cast<const u8*>(rsx_prog.get_data());
								const u32 quad_ea = image ? static_cast<u32>(vm::get_addr(image)) + offsets_cache[i] : 0;
								const u32 guest_word = ((raw & 0x00ff00ffu) << 8) | ((raw & 0xff00ff00u) >> 8);
								std::fprintf(out, "fix fp off %u ea %08x quad %u lane %u %08x %08x g %08x %g -> %g\n",
									rsx_prog.offset, quad_ea, static_cast<u32>(i), lane, raw, alt, guest_word,
									static_cast<f64>(slot), static_cast<f64>(candidate));
								std::fclose(out);
							}
						}

						slot = candidate;
						++s_reversed;
					}
				}
			}
		}
		// EXCISE-END fp-literal-reverse-variant

		// EXCISE-BEGIN fp-literal-stray
		// TODO(excise): level 5; the per-lane stray census.  `bswap32-all` proved
		// the trailing-pair literal is family-wide (F24); this asks whether the
		// *same* byte reversal lurks in any other constant quad, which the oracle
		// never visits and `literal watch` never reads.  A lane is a candidate
		// when it is implausible as the fill produced it but plausible under
		// `bswap32`, and its quad has at least one plausible lane (so the quad
		// otherwise arrived in the fill's `T` convention) and is not wholly
		// implausible.  Deduplicated by fp+quad+lane+alt and capped, so a run
		// logs each distinct stray once.  Independent of RSX_FP_LITERAL_FIX: it
		// reads the buffer before the oracle (below) would change it.
		static const char* const stray_path = std::getenv("RSX_FP_STRAY_LOG");

		if (stray_path)
		{
			const auto plausible_lane = [](f32 v) -> bool
			{
				return std::isfinite(v) && (v == 0.0f || (std::abs(v) >= 1.0e-6f && std::abs(v) <= 1.0e6f));
			};

			struct stray_key
			{
				u32 fp;
				u32 quad;
				u32 lane;
				u32 alt;
			};

			static stray_key s_seen[512] = {};
			static u32 s_seen_count = 0;
			static u32 s_stray_lines = 0;
			static u32 s_stray_fills = 0;

			if (rsx::diagnostic_capture_window() && s_stray_lines < 4096 && s_stray_fills++ < 8192)
			{
				++s_stray_fills;

				for (usz i = 0; i < offsets_cache.size() && s_stray_lines < 4096; ++i)
				{
					f32 lanes[4] = {};

					for (unsigned lane = 0; lane < 4; ++lane)
					{
						lanes[lane] = buffer[i * 4 + lane];
					}

					u32 quad_plausible = 0;

					for (unsigned lane = 0; lane < 4; ++lane)
					{
						quad_plausible += plausible_lane(lanes[lane]) ? 1u : 0u;
					}

					if (quad_plausible == 0 || quad_plausible == 4)
					{
						continue;
					}

					for (unsigned lane = 0; lane < 4 && s_stray_lines < 4096; ++lane)
					{
						const f32 value = lanes[lane];
						const u32 raw = std::bit_cast<u32>(value);
						const u32 alt = std::byteswap(raw);
						const f32 candidate = std::bit_cast<f32>(alt);

						if (plausible_lane(value) || !plausible_lane(candidate))
						{
							continue;
						}

						bool seen = false;

						for (u32 k = 0; k < s_seen_count && k < 512; ++k)
						{
							if (s_seen[k].fp == rsx_prog.offset && s_seen[k].quad == static_cast<u32>(i) &&
								s_seen[k].lane == lane && s_seen[k].alt == alt)
							{
								seen = true;
								break;
							}
						}

						if (seen)
						{
							continue;
						}

						if (s_seen_count < 512)
						{
							s_seen[s_seen_count++] = { rsx_prog.offset, static_cast<u32>(i), lane, alt };
						}

												if (std::FILE* out = std::fopen(stray_path, "a"))
						{
							std::fprintf(out, "stray fp %u quad %u lane %u raw %08x alt %08x t %g b %g qp %u of %u\n",
								rsx_prog.offset, static_cast<u32>(i), lane, raw, alt,
								static_cast<f64>(value), static_cast<f64>(candidate),
								quad_plausible, static_cast<u32>(offsets_cache.size()));
							std::fclose(out);
							++s_stray_lines;
						}
					}
				}
			}
		}
		// EXCISE-END fp-literal-stray

		// EXCISE-BEGIN fp-literal-fill
		// TODO(excise): level 5; the fill itself, backend-agnostic, so the same
		// draw can be compared across Metal, Vulkan and OpenGL.  It reports where
		// the offsets came from, which image they were read from (hash), and the
		// last four quads both as guest words and as the floats the shader gets.
		// If another backend hands the shader a different number for the same
		// draw, the difference is in that backend; if it hands it the same number,
		// the number is the guest's and the question moves upstream.  Bounded.
		static const char* const path = std::getenv("RSX_FP_LITERAL_LOG");

		if (path)
		{
			static unsigned s_reports = 0;
			static u64 s_last_hash = 0;

			const u8* image = static_cast<const u8*>(rsx_prog.get_data());
			const u32 length = rsx_prog.ucode_length;
			u64 hash = 0xcbf29ce484222325ull;

			for (u32 i = 0; image && i < length; ++i)
			{
				hash = (hash ^ image[i]) * 0x100000001b3ull;
			}

			// TODO(excise): level 5; every program with at least two constant
			// quads, not only the two largest.  ds22 showed that ~30 more
			// programs carry the same stray `[W,2,W,1]` word, so the length
			// gate was hiding most of the family.  Consecutive identical images
			// are folded so the log is one line per patched frame.
			const bool world_family = offsets_cache.size() >= 2;

			if (world_family && rsx::diagnostic_capture_window() && hash != s_last_hash && s_reports++ < 4096)
			{
				s_last_hash = hash;

				// TODO(excise): level 5; dump the ring of writes that landed in this
				// image's range, so the write that produced the reversed literal is
				// attributed even if it predates the program's first prefetch.  The
				// scan is a 16 K-record walk, so it stays on the two large world
				// images; the shorter variants are covered by `literal watch`.
				if (length >= 3000)
				{
					rsx::program_write_watch::dump_range(image, length, "fill-world");
				}

				// EXCISE-BEGIN fp-literal-fill-fifo
				// TODO(excise): level 5; the FIFO cursor at the fill, so the
				// patch that wrote the image can be ordered against the bind and
				// matched to the writer line without a FIFO dump.
				u32 fifo_pos = 0;
				u64 fifo_put = 0;

				if (auto* rsxthr = rsx::get_current_renderer(); rsxthr && rsxthr->fifo_ctrl)
				{
					fifo_pos = rsxthr->fifo_ctrl->get_pos();
					fifo_put = rsxthr->ctrl->put;
				}
				// EXCISE-END fp-literal-fill-fifo

				char line[1024];
				usz used = std::snprintf(line, sizeof(line), "fill fp off %u len %u hash %016llx count %u sanitize %u img %llx fifo %u put %llx fix %u",
					rsx_prog.offset, length, static_cast<unsigned long long>(hash),
					static_cast<u32>(offsets_cache.size()), sanitize ? 1u : 0u,
					static_cast<unsigned long long>(reinterpret_cast<u64>(image)),
					fifo_pos, static_cast<unsigned long long>(fifo_put), s_reversed);

				const usz first = offsets_cache.size() > 4 ? offsets_cache.size() - 4 : 0;

				for (usz i = first; i < offsets_cache.size() && used < sizeof(line); ++i)
				{
					u32 words[4] = {};

					if (image && offsets_cache[i] + 16 <= length)
					{
						std::memcpy(words, image + offsets_cache[i], 16);
					}

					used += std::snprintf(line + used, sizeof(line) - used, " | [%u] @%u %08x %08x %08x %08x -> %.6g %.6g %.6g %.6g",
						static_cast<u32>(i), offsets_cache[i], words[0], words[1], words[2], words[3],
						static_cast<f64>(buffer[i * 4 + 0]), static_cast<f64>(buffer[i * 4 + 1]),
						static_cast<f64>(buffer[i * 4 + 2]), static_cast<f64>(buffer[i * 4 + 3]));
				}

				// TODO(excise): level 5; the convention census.  Every quad of the
				// image is decoded under both conventions it could have arrived
				// with: `T` (the fill's, which the static lanes need) and the
				// 16-bit half swap (which the animated lane needs).  A quad whose
				// four lanes are plausible only under the half swap is a quad that
				// arrived in the other convention.  Counted, not dumped, so one
				// line per fill; up to eight such quads are named.
				const auto plausible = [](f32 v) -> bool
				{
					return std::isfinite(v) && (v == 0.0f || (std::abs(v) >= 1.0e-6f && std::abs(v) <= 1.0e6f));
				};

				u32 conv_t = 0;
				u32 conv_half = 0;
				u32 conv_both = 0;
				u32 conv_c2 = 0;
				u32 conv_neither = 0;
				u32 mixed_quads[8] = {};
				u32 mixed_count = 0;

				for (usz q = 0; image && q < offsets_cache.size(); ++q)
				{
					if (offsets_cache[q] + 16 > length)
					{
						continue;
					}

					u32 words[4] = {};
					std::memcpy(words, image + offsets_cache[q], 16);

					u32 as_t = 0;
					u32 as_half = 0;

					for (unsigned lane = 0; lane < 4; ++lane)
					{
						const u32 w = words[lane];
						const u32 t = ((w & 0x00ff00ffu) << 8) | ((w & 0xff00ff00u) >> 8);
						const u32 h = (w << 16) | (w >> 16);

						as_t += plausible(std::bit_cast<f32>(t)) ? 1u : 0u;
						as_half += plausible(std::bit_cast<f32>(h)) ? 1u : 0u;
					}

					conv_t += as_t;
					conv_half += as_half;

					if (as_t == 4)
					{
						++conv_both;
					}
					else if (as_half == 4)
					{
						++conv_c2;
						if (mixed_count < 8)
						{
							mixed_quads[mixed_count++] = static_cast<u32>(q);
						}
					}
					else
					{
						++conv_neither;
					}
				}

				// TODO(excise): level 5; the tail's own ring scan.  The whole
				// image scan is truncated at 64 records and the tail is the last
				// thing written, so this asks for the two trailing quads
				// specifically.  Bounded to the large world images, like the
				// whole-image scan above.
				if (length >= 3000 && offsets_cache.size() >= 2 && image)
				{
					rsx::program_write_watch::dump_range(image + offsets_cache[offsets_cache.size() - 2], 32, "fill-tail");
				}

				if (std::FILE* out = std::fopen(path, "a"))
				{
					std::fprintf(out, "%s\n", line);
					std::fprintf(out, "conv fp %u quads %u lanesT %u lanesH %u both %u c2 %u neither %u",
						rsx_prog.offset, static_cast<u32>(offsets_cache.size()),
						conv_t, conv_half, conv_both, conv_c2, conv_neither);

					for (u32 m = 0; m < mixed_count; ++m)
					{
						std::fprintf(out, " c2q%u", mixed_quads[m]);
					}

					std::fprintf(out, "\n");

					// TODO(excise): level 5; the transposed lanes of the trailing
					// pair, printed as the number the shader gets, the number the
					// guest meant, and the guest word, so the next run needs no
					// offline decode.
					unsigned xfp_printed = 0;

					for (usz i = offsets_cache.size() - 2; i < offsets_cache.size() && xfp_printed < 8; ++i)
					{
						if (!image || offsets_cache[i] + 16 > length)
						{
							continue;
						}

						u32 words[4] = {};
						std::memcpy(words, image + offsets_cache[i], 16);

						for (unsigned lane = 0; lane < 4 && xfp_printed < 8; ++lane)
						{
							const f32 read_value = buffer[i * 4 + lane];
							const u32 want_bits = (words[lane] << 16) | (words[lane] >> 16);
							const f32 want_value = std::bit_cast<f32>(want_bits);

							if (plausible(read_value) || !plausible(want_value))
							{
								continue;
							}

							std::fprintf(out, "xfp fp %u quad %u lane %u raw %08x read %.6g want %.6g\n",
								rsx_prog.offset, static_cast<u32>(i), lane, words[lane],
								static_cast<f64>(read_value), static_cast<f64>(want_value));
							++xfp_printed;
						}
					}

					std::fclose(out);
				}
			}
		}
		// EXCISE-END fp-literal-fill
	}

	void program_cache_hint_t::invalidate(u32 flags)
	{
		if (flags & rsx::vertex_program_dirty)
		{
			m_cached_vertex_program = nullptr;
		}

		if (flags & rsx::fragment_program_dirty)
		{
			m_cached_fragment_program = nullptr;
		}
	}

	void program_cache_hint_t::invalidate_vertex_program(const RSXVertexProgram& p)
	{
		if (!m_cached_vertex_program)
		{
			return;
		}

		if (!vertex_program_compare::compare_properties(m_cached_vp_properties, p))
		{
			m_cached_vertex_program = nullptr;
		}
	}

	void program_cache_hint_t::invalidate_fragment_program(const RSXFragmentProgram& p)
	{
		if (!m_cached_fragment_program)
		{
			return;
		}

		if (!fragment_program_compare::compare_properties(m_cached_fp_properties, p))
		{
			m_cached_fragment_program = nullptr;
		}
	}

	void program_cache_hint_t::cache_vertex_program(program_cache_hint_t* cache, const RSXVertexProgram& ref, void* vertex_program)
	{
		if (!cache)
		{
			return;
		}

		cache->m_cached_vertex_program = vertex_program;
		cache->m_cached_vp_properties.output_mask = ref.output_mask;
		cache->m_cached_vp_properties.ctrl = ref.ctrl;
		cache->m_cached_vp_properties.texture_state = ref.texture_state;
	}

	void program_cache_hint_t::cache_fragment_program(program_cache_hint_t* cache, const RSXFragmentProgram& ref, void* fragment_program)
	{
		if (!cache)
		{
			return;
		}

		cache->m_cached_fragment_program = fragment_program;
		cache->m_cached_fp_properties.ucode_length = ref.ucode_length;
		cache->m_cached_fp_properties.ctrl = ref.ctrl;
		cache->m_cached_fp_properties.texture_state = ref.texture_state;
		cache->m_cached_fp_properties.texcoord_control_mask = ref.texcoord_control_mask;
		cache->m_cached_fp_properties.two_sided_lighting = ref.two_sided_lighting;
		cache->m_cached_fp_properties.mrt_buffers_count = ref.mrt_buffers_count;
	}

}
