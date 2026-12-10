#include "stdafx.h"

#include "Emu/RSX/MTL/MTLAvailability.h"

#ifdef RSX_ENABLE_METAL4

#include "Emu/RSX/MTL/MTLShader.h"
#include "Emu/RSX/MTL/MTLShaderInterpreter.h"
#include "Emu/RSX/MTL/MTLProgramKey.h"
#include "Emu/RSX/MTL/MTLProgramPipeline.h"
#include "Emu/RSX/Program/GLSLCommon.h"
#include "Emu/RSX/Program/ProgramStateCache.h"
#include "Emu/RSX/Program/ShaderInterpreter.h"
#include "Emu/RSX/Program/SPIRVCommon.h"

#include <gtest/gtest.h>

#include <thread>
#include <vector>

namespace
{
	std::string compile_to_msl(const std::string& glsl, bool is_vertex)
	{
		static const bool initialized = []
		{
			spirv::initialize_compiler_context();
			return true;
		}();
		(void)initialized;

		std::vector<u32> spv;
		std::string source = glsl;

		EXPECT_TRUE(spirv::compile_glsl_to_spv(spv, source,
			is_vertex ? glsl::glsl_vertex_program : glsl::glsl_fragment_program, glsl::glsl_rules_vulkan));

		std::string msl;
		EXPECT_TRUE(mtl::spv_to_msl(spv, is_vertex, msl, nullptr, mtl::rsx_push_slot));
		return msl;
	}
}

TEST(MTLInterpreter, FragmentLoopIsBounded)
{
	// ST-2: the loop must terminate on a guest branch cycle, must not read the
	// literal past the block, and must discard after the loop rather than from
	// inside it (an in-loop discard disables early-Z for every interpreted draw).
	mtl::interpreter_fragment_key key;
	key.options = program_common::interpreter::COMPILER_OPT_ENABLE_TEXTURES;
	key.output_count = 1;
	key.mapping = mtl::interpreter_texture_mapping::from_mask(0x0001, 0x1);

	const std::string glsl = mtl::interpreter_cache::build_fragment_source(key);

	EXPECT_NE(glsl.find("#define MTL_INTERPRETER_MAX_STEPS 4096u"), std::string::npos);
	EXPECT_NE(glsl.find("++instruction_guard > MTL_INTERPRETER_MAX_STEPS"), std::string::npos);
	EXPECT_NE(glsl.find("instruction_aborted = true;"), std::string::npos);
	EXPECT_NE(glsl.find("if (instruction_aborted)"), std::string::npos);

	// The address check must come after every rewrite of ip (the flow-control
	// jumps) and before the fetch, or a jump to an out-of-range target reads
	// fp_instructions unchecked.
	const usz rewrite = glsl.find("ip = loop_start_addr;");
	const usz check_pos = glsl.find("if (uint(ip) >= instruction_count");
	const usz fetch = glsl.find("fp_instructions[ip]");
	ASSERT_NE(rewrite, std::string::npos);
	ASSERT_NE(check_pos, std::string::npos);
	ASSERT_NE(fetch, std::string::npos);
	EXPECT_LT(rewrite, check_pos);
	EXPECT_LT(check_pos, fetch);
	// The literal read is guarded, so a program without a trailing literal cannot
	// read the next allocation.
	EXPECT_NE(glsl.find("uint(ip) + 1u < instruction_count"), std::string::npos);

	const std::string msl = compile_to_msl(glsl, false);
	EXPECT_FALSE(msl.empty());
}

TEST(MTLInterpreter, StepCapIsMetalOnly)
{
	// The step cap is opt-in: only a backend that defines
	// MTL_INTERPRETER_MAX_STEPS gets it (today only Metal does, because an
	// unbounded interpreter loop hangs the GPU).  Vulkan and OpenGL compile the
	// same shared body with their own define sets and must not silently gain
	// the cap, so the shared body carries no default for the macro and the
	// guard increment appears only inside the macro definition that expands
	// to nothing without it.
	const std::string shared = program_common::interpreter::get_fragment_interpreter();

	EXPECT_EQ(shared.find("#ifndef MTL_INTERPRETER_MAX_STEPS"), std::string::npos);
	EXPECT_NE(shared.find("#define INTERPRETER_STEP_LIMIT_CHECK"), std::string::npos);

	for (usz pos = shared.find("instruction_guard >"); pos != std::string::npos;
		pos = shared.find("instruction_guard >", pos + 1))
	{
		const usz line_begin = shared.rfind('\n', pos) + 1;
		const std::string line = shared.substr(line_begin, shared.find('\n', pos) - line_begin);
		EXPECT_NE(line.find("#define INTERPRETER_STEP_LIMIT_CHECK"), std::string::npos)
			<< "step-cap text outside the opt-in macro definition: " << line;
	}

	// Metal sets the cap, so its generated source carries both the define and
	// the guard arm.
	mtl::interpreter_fragment_key key;
	key.options = program_common::interpreter::COMPILER_OPT_ENABLE_TEXTURES;
	key.output_count = 1;
	key.mapping = mtl::interpreter_texture_mapping::from_mask(0x0001, 0x1);

	const std::string glsl = mtl::interpreter_cache::build_fragment_source(key);

	EXPECT_NE(glsl.find("#define MTL_INTERPRETER_MAX_STEPS 4096u"), std::string::npos);
	EXPECT_NE(glsl.find("++instruction_guard > MTL_INTERPRETER_MAX_STEPS"), std::string::npos);
}

TEST(MTLInterpreter, VertexStepCapIsMetalOnly)
{
	// The vertex cap is opt-in through its own macro, because the vertex budget
	// (544 instructions, each reachable eight times) differs from the fragment
	// one.  Only Metal defines it; the shared body compiles unchanged for
	// Vulkan and OpenGL.
	const std::string shared = program_common::interpreter::get_vertex_interpreter();
	EXPECT_NE(shared.find("#ifdef MTL_INTERPRETER_MAX_VP_STEPS"), std::string::npos);
	EXPECT_EQ(shared.find("#define MTL_INTERPRETER_MAX_VP_STEPS"), std::string::npos);

	const std::string glsl = mtl::interpreter_cache::build_vertex_source(0);
	EXPECT_NE(glsl.find("#define MTL_INTERPRETER_MAX_VP_STEPS 4352u"), std::string::npos);
	EXPECT_NE(glsl.find("vp_steps > MTL_INTERPRETER_MAX_VP_STEPS"), std::string::npos);

	const std::string msl = compile_to_msl(glsl, true);
	EXPECT_FALSE(msl.empty());
}

TEST(MTLInterpreter, FragmentSourceWithoutRasteriserControlsOmitsThem)
{
	// A discard or a [[sample_mask]] write disables hidden-surface removal and
	// early-Z, so an ordinary interpreter draw must not emit either.
	mtl::interpreter_fragment_key key;
	key.options = program_common::interpreter::COMPILER_OPT_ENABLE_TEXTURES;
	key.output_count = 1;
	key.mapping = mtl::interpreter_texture_mapping::from_mask(0x0001, 0x1);

	const std::string glsl = mtl::interpreter_cache::build_fragment_source(key);

	// The shared body is text, so its #ifdef arms are always present; what must
	// be absent is the define that selects them.
	EXPECT_EQ(glsl.find("#define MTL_RASTERISER_STATE"), std::string::npos);
	EXPECT_EQ(glsl.find("#define MTL_DEPTH_BOUNDS"), std::string::npos);
	EXPECT_EQ(glsl.find("#define MTL_SAMPLE_MASK"), std::string::npos);
}

TEST(MTLInterpreter, DepthBoundsReadsTheStoredDepth)
{
	mtl::interpreter_fragment_key key;
	key.options = program_common::interpreter::COMPILER_OPT_ENABLE_TEXTURES;
	key.output_count = 1;
	key.controls = mtl::interpreter_depth_bounds;
	key.mapping = mtl::interpreter_texture_mapping::from_mask(0x0001, 0x1);

	const std::string glsl = mtl::interpreter_cache::build_fragment_source(key);

	// M-12: the test compares the depth stored at the fragment coordinates, which
	// is the samplerless mirror the draw binds at fragment_depth_input_slot.
	EXPECT_NE(glsl.find("#define MTL_RASTERISER_STATE"), std::string::npos);
	EXPECT_NE(glsl.find("#define MTL_DEPTH_BOUNDS"), std::string::npos);
	EXPECT_EQ(glsl.find("#define MTL_SAMPLE_MASK"), std::string::npos);
	EXPECT_NE(glsl.find("texelFetch(frag_depth"), std::string::npos);

	const std::string msl = compile_to_msl(glsl, false);
	EXPECT_NE(msl.find("frag_depth"), std::string::npos);
}

TEST(MTLInterpreter, SampleMaskWritesTheGuestMask)
{
	mtl::interpreter_fragment_key key;
	key.options = program_common::interpreter::COMPILER_OPT_ENABLE_TEXTURES;
	key.output_count = 1;
	key.controls = mtl::interpreter_sample_mask;
	key.mapping = mtl::interpreter_texture_mapping::from_mask(0x0001, 0x1);

	const std::string glsl = mtl::interpreter_cache::build_fragment_source(key);

	EXPECT_NE(glsl.find("#define MTL_RASTERISER_STATE"), std::string::npos);
	EXPECT_NE(glsl.find("#define MTL_SAMPLE_MASK"), std::string::npos);
	// The sample mask does not need the depth mirror.
	EXPECT_EQ(glsl.find("#define MTL_DEPTH_BOUNDS"), std::string::npos);

	const std::string msl = compile_to_msl(glsl, false);
	EXPECT_NE(msl.find("sample_mask"), std::string::npos);
}

TEST(MTLInterpreter, DepthBoundsAndSampleMaskShareTheStateBlock)
{
	mtl::interpreter_fragment_key key;
	key.options = program_common::interpreter::COMPILER_OPT_ENABLE_TEXTURES;
	key.output_count = 1;
	key.controls = mtl::interpreter_depth_bounds | mtl::interpreter_sample_mask;
	key.mapping = mtl::interpreter_texture_mapping::from_mask(0x0001, 0x1);

	const std::string glsl = mtl::interpreter_cache::build_fragment_source(key);

	EXPECT_NE(glsl.find("#define MTL_DEPTH_BOUNDS"), std::string::npos);
	EXPECT_NE(glsl.find("#define MTL_SAMPLE_MASK"), std::string::npos);
	EXPECT_NE(glsl.find("gl_SampleMask[0]"), std::string::npos);

	compile_to_msl(glsl, false);
}

TEST(MTLInterpreter, DepthCompareReadsTheStoredDepth)
{
	mtl::interpreter_fragment_key key;
	key.options = program_common::interpreter::COMPILER_OPT_ENABLE_TEXTURES;
	key.output_count = 1;
	key.controls = mtl::interpreter_depth_compare;
	key.mapping = mtl::interpreter_texture_mapping::from_mask(0x0001, 0x1);

	const std::string glsl = mtl::interpreter_cache::build_fragment_source(key);

	// The emulated compare is not a discard, so it must not carry the rasteriser
	// state block (which would disable early-Z), but it does read the same
	// samplerless depth mirror as the bounds test.
	EXPECT_NE(glsl.find("#define MTL_DEPTH_COMPARE"), std::string::npos);
	EXPECT_EQ(glsl.find("#define MTL_RASTERISER_STATE"), std::string::npos);
	EXPECT_EQ(glsl.find("#define MTL_DEPTH_BOUNDS"), std::string::npos);
	EXPECT_NE(glsl.find("texelFetch(frag_depth"), std::string::npos);

	compile_to_msl(glsl, false);
}

TEST(MTLInterpreter, DepthCompareAndDepthBoundsShareTheMirror)
{
	mtl::interpreter_fragment_key key;
	key.options = program_common::interpreter::COMPILER_OPT_ENABLE_TEXTURES;
	key.output_count = 1;
	key.controls = mtl::interpreter_depth_bounds | mtl::interpreter_depth_compare;
	key.mapping = mtl::interpreter_texture_mapping::from_mask(0x0001, 0x1);

	const std::string glsl = mtl::interpreter_cache::build_fragment_source(key);

	// Both tests fetch the same surface, so the mirror must be declared once.
	const std::string declaration = "uniform texture2D frag_depth";
	const auto first = glsl.find(declaration);
	ASSERT_NE(first, std::string::npos);
	EXPECT_EQ(glsl.find(declaration, first + declaration.size()), std::string::npos);

	EXPECT_NE(glsl.find("#define MTL_DEPTH_BOUNDS"), std::string::npos);
	EXPECT_NE(glsl.find("#define MTL_DEPTH_COMPARE"), std::string::npos);

	compile_to_msl(glsl, false);
}

TEST(MTLInterpreter, DepthComparePrecedesDepthExport)
{
	// The compiled path writes the depth export after the ROP epilogue, so an
	// exported depth overrides the compare result.  The interpreter must keep the
	// same order or the two paths disagree when both bits are present.
	mtl::interpreter_fragment_key key;
	key.options = program_common::interpreter::COMPILER_OPT_ENABLE_DEPTH_EXPORT;
	key.output_count = 1;
	key.controls = mtl::interpreter_depth_compare;
	key.mapping = mtl::interpreter_texture_mapping::from_mask(0x0001, 0x1);

	const std::string glsl = mtl::interpreter_cache::build_fragment_source(key);

	const auto compare = glsl.find("MTL_DEPTH_COMPARE");
	const auto export_write = glsl.find("#ifdef WITH_DEPTH_EXPORT");
	ASSERT_NE(compare, std::string::npos);
	ASSERT_NE(export_write, std::string::npos);

	// Locate the compare's own block, not the define at the top of the source.
	const auto compare_block = glsl.find("mtl_depth_compare_source");
	ASSERT_NE(compare_block, std::string::npos);
	EXPECT_LT(compare_block, export_write);

	compile_to_msl(glsl, false);
}

TEST(MTLInterpreter, SingleTypeMappingCanonicalises)
{
	const mtl::interpreter_texture_mapping mapping = mtl::interpreter_texture_mapping::from_mask(0x0003, 0x5);

	// Two 2D units: the shader indexes a 16-element array by RSX unit, so the
	// mask and the dimensions must not enter the key.
	EXPECT_TRUE(mapping.is_single());
	EXPECT_EQ(mapping.single_type, 1u);
	EXPECT_EQ(mapping.total, 16u);
	EXPECT_EQ(mapping.referenced_mask, 0u);
	EXPECT_EQ(mapping.dimensions, 0u);
	EXPECT_EQ(mapping.array_size[1], 16u);
	EXPECT_EQ(mapping.unit_index[7], 7u);
}

TEST(MTLInterpreter, MixedTypeMappingPacksByDimension)
{
	// Units 0..3 are 1D, 2D, cube and 3D.
	const mtl::interpreter_texture_mapping mapping = mtl::interpreter_texture_mapping::from_mask(0x000F, 0xE4);

	EXPECT_FALSE(mapping.is_single());
	EXPECT_EQ(mapping.total, 4u);
	EXPECT_EQ(mapping.array_size[0], 1u);
	EXPECT_EQ(mapping.array_size[1], 1u);
	EXPECT_EQ(mapping.array_size[2], 1u);
	EXPECT_EQ(mapping.array_size[3], 1u);
	EXPECT_EQ(mapping.array_base[0], 0u);
	EXPECT_EQ(mapping.array_base[1], 1u);
	EXPECT_EQ(mapping.array_base[2], 2u);
	EXPECT_EQ(mapping.array_base[3], 3u);

	for (u32 unit = 0; unit < 4; ++unit)
	{
		EXPECT_EQ(mapping.global_index(unit), unit);
	}
}

TEST(MTLInterpreter, RegeneratedMslIsSafeUnderConcurrency)
{
	// After the retained text is dropped, several threads can ask for the
	// text to compile at once.  Regeneration builds a local under the
	// translation lock, so every caller sees the same complete text and no
	// thread writes the shared member.  (Run under ThreadSanitizer this
	// stays clean; the member-write version raced here.)
	mtl::interpreter_fragment_key key;
	key.options = program_common::interpreter::COMPILER_OPT_ENABLE_TEXTURES;
	key.output_count = 1;
	key.mapping = mtl::interpreter_texture_mapping::from_mask(0x0001, 0x1);

	std::vector<u32> spv;
	std::string source = mtl::interpreter_cache::build_fragment_source(key);
	static const bool initialized = []
	{
		spirv::initialize_compiler_context();
		return true;
	}();
	(void)initialized;
	ASSERT_TRUE(spirv::compile_glsl_to_spv(spv, source,
		glsl::glsl_fragment_program, glsl::glsl_rules_vulkan));
	ASSERT_FALSE(spv.empty());

	mtl::fragment_program program;
	program.is_vertex = false;
	program.spv = spv;
	program.msl.clear();

	const std::string want = program.msl_for_compile();
	ASSERT_FALSE(want.empty());
	EXPECT_EQ(program.msl_for_compile(), want);

	std::atomic<u32> mismatches{ 0 };
	std::vector<std::thread> workers;

	for (u32 t = 0; t < 8; ++t)
	{
		workers.emplace_back([&]
		{
			for (u32 i = 0; i < 16; ++i)
			{
				if (program.msl_for_compile() != want)
				{
					mismatches.fetch_add(1, std::memory_order_relaxed);
				}
			}
		});
	}

	for (std::thread& worker : workers)
	{
		worker.join();
	}

	EXPECT_EQ(mismatches.load(std::memory_order_relaxed), 0u);
}

TEST(MTLInterpreter, VertexSourceCompiles)
{
	const std::string msl = compile_to_msl(mtl::interpreter_cache::build_vertex_source(0), true);
	EXPECT_NE(msl.find("main0"), std::string::npos);
}

TEST(MTLInterpreter, SingleTypeFragmentSourceCompiles)
{
	mtl::interpreter_fragment_key key;
	key.options = program_common::interpreter::COMPILER_OPT_ENABLE_TEXTURES |
		program_common::interpreter::COMPILER_OPT_ENABLE_F32_EXPORT |
		program_common::interpreter::COMPILER_OPT_ENABLE_DEPTH_EXPORT |
		program_common::interpreter::COMPILER_OPT_ENABLE_FLOW_CTRL |
		program_common::interpreter::COMPILER_OPT_ENABLE_PACKING |
		program_common::interpreter::COMPILER_OPT_ENABLE_KIL |
		program_common::interpreter::COMPILER_OPT_ENABLE_STIPPLING |
		program_common::interpreter::COMPILER_OPT_ENABLE_ROP_REMAP;
	key.output_count = 4;
	key.mapping = mtl::interpreter_texture_mapping::from_mask(0x0003, 0x5);

	const std::string msl = compile_to_msl(mtl::interpreter_cache::build_fragment_source(key), false);

	// SPIRV-Cross splits a combined image sampler into a texture array and a
	// sampler array (REVIEW-FINDINGS.md A9); the canonical single-dimension
	// program indexes both by RSX unit over all 16 slots.
	EXPECT_NE(msl.find("array<texture2d<float>, 16> sampler2D_array"), std::string::npos);
	EXPECT_NE(msl.find("array<sampler, 16> sampler2D_arraySmplr"), std::string::npos);
}

TEST(MTLInterpreter, MixedTypeFragmentSourceCompiles)
{
	mtl::interpreter_fragment_key key;
	key.options = program_common::interpreter::COMPILER_OPT_ENABLE_TEXTURES |
		program_common::interpreter::COMPILER_OPT_ENABLE_F32_EXPORT |
		program_common::interpreter::COMPILER_OPT_ENABLE_DEPTH_EXPORT |
		program_common::interpreter::COMPILER_OPT_ENABLE_FLOW_CTRL |
		program_common::interpreter::COMPILER_OPT_ENABLE_PACKING |
		program_common::interpreter::COMPILER_OPT_ENABLE_KIL |
		program_common::interpreter::COMPILER_OPT_ENABLE_STIPPLING |
		program_common::interpreter::COMPILER_OPT_ENABLE_ROP_REMAP;
	key.output_count = 4;
	key.mapping = mtl::interpreter_texture_mapping::from_mask(0x000F, 0xE4);

	const std::string msl = compile_to_msl(mtl::interpreter_cache::build_fragment_source(key), false);

	// One compact array per referenced dimension, sized to the referenced units.
	EXPECT_NE(msl.find("array<texture1d<float>, 1> sampler1D_array"), std::string::npos);
	EXPECT_NE(msl.find("array<texture2d<float>, 1> sampler2D_array"), std::string::npos);
	EXPECT_NE(msl.find("array<texturecube<float>, 1> samplerCube_array"), std::string::npos);
	EXPECT_NE(msl.find("array<texture3d<float>, 1> sampler3D_array"), std::string::npos);
}

TEST(MTLInterpreter, AlphaKillIsDeferredToMain)
{
	mtl::interpreter_fragment_key key;
	key.options = program_common::interpreter::COMPILER_OPT_ENABLE_TEXTURES |
	              program_common::interpreter::COMPILER_OPT_ENABLE_KIL;
	key.output_count = 1;
	key.mapping = mtl::interpreter_texture_mapping::from_mask(0x0001, 0x1);

	const std::string glsl = mtl::interpreter_cache::build_fragment_source(key);

	// The fetch records the kill and main discards after the outputs are written,
	// because Apple silicon executes a discarded fragment's stores (C18).
	EXPECT_NE(glsl.find("RSX_ALPHAKILL_BIT"), std::string::npos);
	EXPECT_NE(glsl.find("interpreter_alpha_kill = true"), std::string::npos);
	EXPECT_NE(glsl.find("if (interpreter_alpha_kill)"), std::string::npos);

	const std::string msl = compile_to_msl(glsl, false);
	EXPECT_NE(msl.find("discard_fragment"), std::string::npos);
}

TEST(MTLInterpreter, ProgramFingerprintSeparatesSingleByteChanges)
{
	// The shared rotation-sum hash can cancel on distinct images; the fingerprint
	// that completes the 128-bit key must not.
	std::array<u32, 8> a{};
	std::array<u32, 8> b{};
	b[3] = 0x00000001u;

	EXPECT_EQ(program_hash_util::ucode_fingerprint(a.data(), sizeof(a)),
		program_hash_util::ucode_fingerprint(a.data(), sizeof(a)));
	EXPECT_NE(program_hash_util::ucode_fingerprint(a.data(), sizeof(a)),
		program_hash_util::ucode_fingerprint(b.data(), sizeof(b)));
}

TEST(MTLInterpreter, ProgramFingerprintIsLengthSensitive)
{
	std::array<u32, 8> image{};
	image[0] = 0x12345678u;

	EXPECT_NE(program_hash_util::ucode_fingerprint(image.data(), 4),
		program_hash_util::ucode_fingerprint(image.data(), 8));
}

TEST(MTLInterpreter, BlockKeySeparatesTheFingerprint)
{
	// H-7: two keys that differ only in the strong half of the ucode identity are
	// different programs, and the hash must not fold them together.
	mtl::interpreter_block_key a;
	a.ucode_hash = 0x1111;
	a.ucode_fingerprint = 0xaaaa;
	a.ucode_length = 64;

	mtl::interpreter_block_key b = a;
	b.ucode_fingerprint = 0xbbbb;

	EXPECT_FALSE(a == b);
	EXPECT_NE(mtl::interpreter_block_key_hash{}(a), mtl::interpreter_block_key_hash{}(b));

	mtl::interpreter_block_key c = a;
	EXPECT_TRUE(a == c);
	EXPECT_EQ(mtl::interpreter_block_key_hash{}(a), mtl::interpreter_block_key_hash{}(c));
}

TEST(MTLInterpreter, BlockKeySeparatesEveryHeaderField)
{
	// Every field the body reads from the block header must break equality on its
	// own, so a stale block can never be selected by a shared bit pattern.
	mtl::interpreter_block_key base;
	base.ucode_hash = 1;
	base.ucode_fingerprint = 2;
	base.ucode_length = 3;
	base.param0 = 4;
	base.param1 = 5;
	base.param2 = 6;
	base.param3 = 7;

	const std::array<mtl::interpreter_block_key, 7> variants = [&]
	{
		std::array<mtl::interpreter_block_key, 7> out{};
		out[0] = base; out[0].ucode_hash += 1;
		out[1] = base; out[1].ucode_fingerprint += 1;
		out[2] = base; out[2].ucode_length += 1;
		out[3] = base; out[3].param0 += 1;
		out[4] = base; out[4].param1 += 1;
		out[5] = base; out[5].param2 += 1;
		out[6] = base; out[6].param3 += 1;
		return out;
	}();

	for (const auto& variant : variants)
	{
		EXPECT_FALSE(base == variant);
	}
}

TEST(MTLInterpreter, GeneratorOutputHashPinsTheGeneratorVersion)
{
	// The pipeline archive key carries MTL_GENERATOR_VERSION.  If any
	// generator's output changes without a bump, stale archived shaders are
	// served silently, so the combined output of the generators is pinned
	// here: a mismatch means the output changed and the version must move.
	constexpr u64 kExpectedGeneratorHash = 3304567243098625086ull;

	const auto fnv1a = [](u64 hash, std::string_view text)
	{
		for (const char c : text)
		{
			hash ^= static_cast<unsigned char>(c);
			hash *= 1099511628211ull;
		}

		return hash;
	};

	mtl::interpreter_fragment_key key;
	key.options = program_common::interpreter::COMPILER_OPT_ENABLE_TEXTURES;
	key.output_count = 1;
	key.mapping = mtl::interpreter_texture_mapping::from_mask(0x0001, 0x1);

	u64 hash = 1469598103934665603ull;
	hash = fnv1a(hash, mtl::interpreter_cache::build_fragment_source(key));
	hash = fnv1a(hash, mtl::interpreter_cache::build_vertex_source(0));
	hash = fnv1a(hash, program_common::interpreter::get_fragment_interpreter());
	hash = fnv1a(hash, program_common::interpreter::get_vertex_interpreter());

	EXPECT_EQ(hash, kExpectedGeneratorHash)
		<< "shader output changed: bump MTL_GENERATOR_VERSION and update kExpectedGeneratorHash";
}

#endif // RSX_ENABLE_METAL4
