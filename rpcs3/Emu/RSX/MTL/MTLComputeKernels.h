// The Metal source of the recorder's small compute kernels.
//
// It lives in its own header so the CPU-reference tests can compile the exact
// source the backend uses.  Nothing here is a metal-cpp type: the string is
// passed to MTL4::LibraryDescriptor.
#pragma once

namespace mtl
{
	// One invocation per element, so `dispatchThreads` supplies the exact count
	// and the kernel needs no bound.  Every kernel reads and writes the buffer in
	// place; the element width is chosen by the pipeline that is bound (T2).  A
	// packed host layout keeps the guest word, so these byte and word swaps are
	// the whole typeless-copy permutation.
	//
	// rsx_index_convert (PF-14) is the guest index exchange into the index ring:
	// big-endian to host order, with the u16 -> u32 widening and the restart
	// mapping that upload_untouched() performs on the CPU.  The compaction a
	// disjointed list performs stays on the CPU, so this kernel is a per-element
	// map with no cross-element state.
	inline constexpr const char* swap_msl = R"(#include <metal_stdlib>
using namespace metal;

kernel void rsx_bswap16(device ushort* data [[buffer(0)]], uint i [[thread_position_in_grid]])
{
	const ushort value = data[i];
	data[i] = (value >> 8) | (value << 8);
}

kernel void rsx_bswap32(device uint* data [[buffer(0)]], uint i [[thread_position_in_grid]])
{
	const uint value = data[i];
	data[i] = (value << 24) | ((value & 0x0000ff00u) << 8) | ((value & 0x00ff0000u) >> 8) | (value >> 24);
}

kernel void rsx_swap_16(device uint* data [[buffer(0)]], uint i [[thread_position_in_grid]])
{
	const uint value = data[i];
	data[i] = (value << 16) | (value >> 16);
}

struct rsx_index_convert_params
{
	uint count;
	uint src_stride;
	uint dst_is_wide;
	uint restart_enabled;
	uint restart_value;
	uint reserved0;
	uint reserved1;
	uint reserved2;
};

kernel void rsx_index_convert(device const uchar* src [[buffer(0)]],
	device uchar* dst [[buffer(1)]],
	constant rsx_index_convert_params& p [[buffer(2)]],
	uint i [[thread_position_in_grid]])
{
	if (i >= p.count)
	{
		return;
	}

	uint value;
	if (p.src_stride == 2)
	{
		value = (uint(src[i * 2]) << 8) | uint(src[i * 2 + 1]);
	}
	else
	{
		value = (uint(src[i * 4]) << 24) | (uint(src[i * 4 + 1]) << 16) |
			(uint(src[i * 4 + 2]) << 8) | uint(src[i * 4 + 3]);
	}

	if (p.restart_enabled && value == p.restart_value)
	{
		value = p.dst_is_wide ? 0xFFFFFFFFu : 0xFFFFu;
	}

	if (p.dst_is_wide)
	{
		((device uint*)dst)[i] = value;
	}
	else
	{
		((device ushort*)dst)[i] = ushort(value);
	}
}
)";
}
