#include "stdafx.h"

#include "Emu/RSX/MTL/MTLAvailability.h"

#ifdef RSX_ENABLE_METAL4

// metal-cpp must be reached before any RSX header that gcm_enums.h makes
// ambiguous (see MTLDrawEmit.cpp).
#include "Emu/RSX/MTL/MTLDevice.h"

#include <gtest/gtest.h>

#include "Emu/RSX/MTL/MTLComputeKernels.h"
#include "Emu/RSX/Common/BufferUtils.h"

#include <array>
#include <cstring>
#include <vector>

// PF-14: the GPU index conversion is checked against the CPU reference for every
// primitive type it may serve.  The kernel is the exact source the recorder
// compiles (MTLComputeKernels.h).  A machine without a Metal device skips.
//
// A primitive that expands or compacts is deliberately absent: the visitor keeps
// those on the CPU because their element count is not a per-element map.

namespace
{
	struct convert_params
	{
		u32 count;
		u32 src_stride;
		u32 dst_is_wide;
		u32 restart_enabled;
		u32 restart_value;
		u32 reserved0;
		u32 reserved1;
		u32 reserved2;
	};

	void put_be(u8* p, u32 value, u32 stride)
	{
		if (stride == 2)
		{
			p[0] = static_cast<u8>(value >> 8);
			p[1] = static_cast<u8>(value);
		}
		else
		{
			p[0] = static_cast<u8>(value >> 24);
			p[1] = static_cast<u8>(value >> 16);
			p[2] = static_cast<u8>(value >> 8);
			p[3] = static_cast<u8>(value);
		}
	}

	struct fixture
	{
		MTL::Device* device = nullptr;
		MTL::CommandQueue* queue = nullptr;
		MTL::Library* library = nullptr;
		MTL::ComputePipelineState* pipeline = nullptr;

		fixture()
		{
			device = MTL::CreateSystemDefaultDevice();
			if (!device)
			{
				return;
			}

			NS::Error* error = nullptr;
			library = device->newLibrary(NS::String::string(mtl::swap_msl, NS::UTF8StringEncoding), nullptr, &error);
			if (!library)
			{
				return;
			}

			MTL::Function* function = library->newFunction(NS::String::string("rsx_index_convert", NS::UTF8StringEncoding));
			if (!function)
			{
				return;
			}

			pipeline = device->newComputePipelineState(function, &error);
			function->release();
			queue = device->newCommandQueue();
		}

		~fixture()
		{
			if (pipeline) pipeline->release();
			if (library) library->release();
			if (queue) queue->release();
			if (device) device->release();
		}

		bool ready() const { return device && queue && pipeline; }
	};

	// One primitive, one element width and one destination width, compared
	// against write_index_array_data_to_buffer.
	void run_case(MTL::Device* device, MTL::CommandQueue* queue, MTL::ComputePipelineState* pipeline,
		rsx::primitive_type primitive, rsx::index_array_type type, bool widen, bool restart_enabled, u32 count = 24)
	{
		const u32 src_stride = ::get_index_type_size(type);
		const u32 dst_stride = widen ? 4u : src_stride;

		std::vector<u8> guest(static_cast<usz>(count) * src_stride);
		const u32 restart_value = src_stride == 2 ? 0xFFFEu : 0xFFFFFFFEu;

		for (u32 i = 0; i < count; ++i)
		{
			u32 index = (i * 7u + 3u) % 19u;

			// Put a restart in the middle of one disjoint group so the mapping is
			// exercised (never the first or last element, which would cut the run).
			if (restart_enabled && i == count / 2)
			{
				index = restart_value;
			}

			put_be(guest.data() + i * src_stride, index, src_stride);
		}

		// CPU reference.  A plain array uses the same entry point the backend
		// calls.  Widening has its own helper in the backend (widen_index_array),
		// which is not exported, so the reference reads the guest words here; it
		// is a per-element exchange with no topology knowledge.
		std::vector<u8> reference(static_cast<usz>(count) * dst_stride);
		const auto expands = [](rsx::primitive_type) { return false; };

		if (widen)
		{
			for (u32 i = 0; i < count; ++i)
			{
				u16 raw = 0;
				std::memcpy(&raw, guest.data() + i * src_stride, sizeof(u16));

				const u32 index = static_cast<u16>((raw >> 8) | (raw << 8));
				std::memcpy(reference.data() + i * sizeof(u32), &index, sizeof(u32));
			}
		}
		else
		{
			const u32 ref_written = std::get<2>(::write_index_array_data_to_buffer(
				std::span<std::byte>(reinterpret_cast<std::byte*>(reference.data()), reference.size()),
				std::span<const std::byte>(reinterpret_cast<const std::byte*>(guest.data()), guest.size()),
				type, primitive, restart_enabled, restart_value, expands, false));

			EXPECT_EQ(ref_written, count) << "primitive " << static_cast<u32>(primitive);
		}

		// GPU conversion.
		MTL::Buffer* src = device->newBuffer(guest.data(), guest.size(), MTL::ResourceStorageModeShared);
		MTL::Buffer* dst = device->newBuffer(reference.size(), MTL::ResourceStorageModeShared);
		ASSERT_NE(src, nullptr);
		ASSERT_NE(dst, nullptr);

		std::memset(dst->contents(), 0xAB, reference.size());

		convert_params params{};
		params.count = count;
		params.src_stride = src_stride;
		params.dst_is_wide = dst_stride == 4 ? 1u : 0u;
		params.restart_enabled = restart_enabled ? 1u : 0u;
		params.restart_value = restart_enabled ? restart_value : 0u;

		MTL::CommandBuffer* buffer = queue->commandBuffer();
		MTL::ComputeCommandEncoder* encoder = buffer->computeCommandEncoder();
		encoder->setComputePipelineState(pipeline);
		encoder->setBuffer(src, 0, 0);
		encoder->setBuffer(dst, 0, 1);
		encoder->setBytes(&params, sizeof(params), 2);
		encoder->dispatchThreads(MTL::Size::Make(count, 1, 1), MTL::Size::Make(64, 1, 1));
		encoder->endEncoding();
		buffer->commit();
		buffer->waitUntilCompleted();

		const u8* actual = static_cast<const u8*>(dst->contents());
		const u8* expected = reference.data();
		bool equal = true;

		for (u32 i = 0; i < count; ++i)
		{
			u32 a = 0;
			u32 e = 0;

			if (dst_stride == 2)
			{
				u16 av = 0;
				u16 ev = 0;
				std::memcpy(&av, actual + i * 2, 2);
				std::memcpy(&ev, expected + i * 2, 2);
				a = av;
				e = ev;
			}
			else
			{
				std::memcpy(&a, actual + i * 4, 4);
				std::memcpy(&e, expected + i * 4, 4);
			}

			if (a != e)
			{
				equal = false;
				EXPECT_EQ(a, e) << "element " << i << " primitive " << static_cast<u32>(primitive)
					<< " type " << static_cast<u32>(type) << " widen " << widen << " restart " << restart_enabled;
				break;
			}
		}

		EXPECT_TRUE(equal) << "primitive " << static_cast<u32>(primitive) << " type " << static_cast<u32>(type)
			<< " widen " << widen << " restart " << restart_enabled;

		src->release();
		dst->release();
	}
}

TEST(MTLIndexConvert, MatchesTheCpuReferencePerPrimitiveType)
{
	fixture f;
	if (!f.ready())
	{
		GTEST_SKIP() << "no Metal device";
	}

	const std::array<rsx::primitive_type, 6> primitives{
		rsx::primitive_type::points,
		rsx::primitive_type::lines,
		rsx::primitive_type::line_strip,
		rsx::primitive_type::triangles,
		rsx::primitive_type::triangle_strip,
		rsx::primitive_type::quad_strip,
	};

	for (const rsx::primitive_type primitive : primitives)
	{
		// A list with restart is compacted on the CPU, so only the strip forms take
		// the restart mapping; the plain case covers every form.
		const bool strip = primitive == rsx::primitive_type::line_strip ||
			primitive == rsx::primitive_type::triangle_strip ||
			primitive == rsx::primitive_type::quad_strip;

		run_case(f.device, f.queue, f.pipeline, primitive, rsx::index_array_type::u16, false, false);
		run_case(f.device, f.queue, f.pipeline, primitive, rsx::index_array_type::u32, false, false);
		run_case(f.device, f.queue, f.pipeline, primitive, rsx::index_array_type::u16, true, false);

		if (strip)
		{
			run_case(f.device, f.queue, f.pipeline, primitive, rsx::index_array_type::u16, false, true);
			run_case(f.device, f.queue, f.pipeline, primitive, rsx::index_array_type::u32, false, true);
		}
	}

	// Above the visitor's GPU routing threshold (2048): the kernel dispatch
	// spans many threadgroups here, which the 24-element cases never reach.
	run_case(f.device, f.queue, f.pipeline, rsx::primitive_type::triangles, rsx::index_array_type::u32, false, false, 4097);
	run_case(f.device, f.queue, f.pipeline, rsx::primitive_type::triangles, rsx::index_array_type::u16, true, false, 4097);
}

#endif // RSX_ENABLE_METAL4
