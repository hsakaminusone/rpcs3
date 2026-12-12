#include "MTLCommandRecorder.h"
#include "MTLDrawSubmission.h"
#include "MTLComputeKernels.h"

#ifdef RSX_ENABLE_METAL4

#include "MTLFormats.h"
#include "MTLInstrumentation.h"
#include "MTLBarrier.h"
#include "MTLStats.h"
#include "MTLDepthStencil.h"

#include "Emu/Memory/vm.h"
#include "Emu/RSX/Common/TextureUtils.h"
#include "Emu/System.h"
#include "Emu/system_config.h"
#include "Emu/RSX/Host/MM.h"
#include "util/asm.hpp"
#include "util/logs.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <execinfo.h>
#include <mach/mach_time.h>
#include <string>
#include <thread>

namespace mtl
{
	// The bound on the commit-feedback wait.  Vulkan bounds the same wait with
	// FRAME_PRESENT_TIMEOUT, ten seconds.
	static constexpr u32 recorder_feedback_timeout = 10;

	std::function<bool()> stop_predicate_for(wait_purpose purpose)
	{
		if (purpose == wait_purpose::frame)
		{
			return [] { return Emu.IsStopped(); };
		}

		return {};
	}

	// The upload ring doubles under a heavy frame, and a 2x growth to
	// the measured ~390 MB costs 16-64 ms of commit CPU when the new buffer is
	// published.  A dev run can pre-size every slot's ring instead, which
	// separates "growth is the stall" from the rest of the upload volume.  The
	// setting is an environment variable because it is a measurement switch, not
	// a shipping option; zero keeps the adaptive ring.
	static u64 upload_ring_presize()
	{
		// EXCISE-BEGIN upload-ring-presize allow-control-flow: the preset returns a ring size; release keeps the adaptive zero
		if (const char* env = std::getenv("MTL_UPLOAD_RING_PRESIZE_MB"); env && *env)
		{
			const u64 mb = std::strtoull(env, nullptr, 10);
			return utils::align<u64>(mb * 0x100000, 0x1000);
		}
		// EXCISE-END upload-ring-presize

		return 0;
	}

	// A queue fault is not one condition.  An ignored queue fails every
	// later commit in microseconds while a fresh queue works; a hang is one bad
	// commit; a revoked/removed device or an allocation failure is final.  The
	// top-level error code alone cannot tell a hang from an ignored queue: both
	// arrive as a timeout, so the underlying error is read too.
	enum class gpu_fault : u8 { none, other, wait_timeout, hang, ignored, access_revoked, removed, oom };

	static gpu_fault classify_gpu_fault(NS::Error* error, std::string& detail)
	{
		if (!error)
		{
			return gpu_fault::none;
		}

		const auto top = static_cast<MTL4::CommandQueueError>(error->code());

		if (top == MTL4::CommandQueueErrorAccessRevoked) return gpu_fault::access_revoked;
		if (top == MTL4::CommandQueueErrorDeviceRemoved) return gpu_fault::removed;
		if (top == MTL4::CommandQueueErrorOutOfMemory) return gpu_fault::oom;

		if (NS::Dictionary* info = error->userInfo())
		{
			if (auto* underlying = static_cast<NS::Error*>(info->object(NS::UnderlyingErrorKey)))
			{
				if (auto* text = underlying->localizedDescription())
				{
					detail = text->utf8String() ? text->utf8String() : "";
				}

				// macOS reports an ignored queue as underlying domain code 5 with
				// "...SubmissionsIgnored", and a hang as "...Hang".  Match the text
				// as well as the code so the classification survives a code change.
				if (underlying->code() == 5 || detail.find("SubmissionsIgnored") != std::string::npos)
				{
					return gpu_fault::ignored;
				}

				if (underlying->code() == 8 || detail.find("OutOfMemory") != std::string::npos)
				{
					return gpu_fault::oom;
				}

				if (detail.find("Hang") != std::string::npos)
				{
					return gpu_fault::hang;
				}
			}
		}

		return top == MTL4::CommandQueueErrorTimeout ? gpu_fault::hang : gpu_fault::other;
	}

	// How much a dropped fault matters, for keeping the worst one when the
	// feedback ring overflows.  The enum order is not a severity order:
	// "other" is the least informative fault, not the worst.
	static u32 gpu_fault_severity(gpu_fault fault)
	{
		switch (fault)
		{
		case gpu_fault::none: return 0;
		case gpu_fault::other: return 1;
		case gpu_fault::wait_timeout: return 2;
		case gpu_fault::hang: return 3;
		case gpu_fault::ignored: return 4;
		case gpu_fault::oom: return 5;
		case gpu_fault::access_revoked: return 6;
		case gpu_fault::removed: return 7;
		}

		return 0;
	}

#if MTL_DIAGNOSTICS
	// TODO(excise): level 1; the wall clock the commit feedback is measured against.
	// The level-1 feedback gauges need it, so it sits under the wider switch.
	static f64 debug_now_seconds()
	{
		static const mach_timebase_info_data_t timebase = [] { mach_timebase_info_data_t value{}; mach_timebase_info(&value); return value; }();

		return static_cast<f64>(mach_absolute_time()) * static_cast<f64>(timebase.numer) / static_cast<f64>(timebase.denom) * 1e-9;
	}
#endif // MTL_DIAGNOSTICS

	// EXCISE-BEGIN fault-witness-peers allow-control-flow: the dump returns after the peer witnesses
	// TODO(excise): level 2; the live recorders, so a loss reported by one queue
	// can dump the work held by another.  Registration happens after a recorder's
	// Metal objects exist and removal before they are released; a dump holds this
	// lock, so it never touches a recorder that is shutting down.
	namespace
	{
		std::mutex g_recorder_registry_lock;
		command_recorder* g_recorder_registry[8]{};
	}

	static void register_recorder(command_recorder* recorder)
	{
		std::lock_guard lock(g_recorder_registry_lock);

		for (command_recorder*& entry : g_recorder_registry)
		{
			if (!entry)
			{
				entry = recorder;
				return;
			}
		}
	}

	static void unregister_recorder(command_recorder* recorder)
	{
		std::lock_guard lock(g_recorder_registry_lock);

		for (command_recorder*& entry : g_recorder_registry)
		{
			if (entry == recorder)
			{
				entry = nullptr;
			}
		}
	}
	// EXCISE-END fault-witness-peers

	bool command_recorder::init(device& dev, resource_manager& resources, MTL4::CommandQueue* queue)
	{
		m_device = dev.dev();
		m_queue = queue ? queue : dev.queue();
		m_compiler = dev.compiler();
		m_task_options = dev.pipeline_task_options();
		m_resources = &resources;
		m_lost = &dev.lost_flag();
		m_lifecycle = &dev.lifecycle();
		m_feedback = std::make_shared<feedback_owner>();
		m_feedback->recorder = this;

		// Releases can arrive before the first begin_frame (an upload or a
		// scaled image opened from memory).  The next commit, the first one, signals
		// sequence 1, so stamp those releases with it instead of retiring them while
		// the command buffer that names them is still being recorded.
		m_resources->set_open_commit_value(1);

		// Latch the rotation length once.  Reading the setting per commit
		// would let a mid-session change map two frames onto one slot while the
		// other slot's GPU work is still in flight.
		m_frames_in_flight = active_frame_slot_count();

		// One timeline for every commit.  The queue signals it after the commit's
		// work, so the CPU can read completion without the feedback handler's lock
		// A device that cannot create a
		// shared event cannot report completion at all, which is a backend fault.
		m_completion_event = m_device->newSharedEvent();
		if (!m_completion_event)
		{
			rsx_log.error("Metal 4: the completion event could not be created");
			return false;
		}

		// The surface store and the release queue test this timeline directly.
		resources.set_rsx_event(m_completion_event);

		for (frame_slot& slot : m_slots)
		{
			if (!allocate_slot(slot))
			{
				rsx_log.error("Metal 4: the command-recorder ring could not be created");
				return false;
			}

			// The A/B ring.  A failed pre-size is not fatal; the ring then
			// grows adaptively exactly as before.
			if (const u64 presize = upload_ring_presize())
			{
				slot.upload_buffer = resources.new_buffer(presize, MTL::StorageModeShared);
				if (slot.upload_buffer)
				{
					slot.upload_capacity = presize;
				}
				else
				{
					rsx_log.warning("Metal 4: the presized upload ring could not be created; using the adaptive ring");
				}
			}
		}

		m_label_staging = resources.new_buffer(static_cast<u64>(frame_slot_count) * label_staging_bytes, MTL::StorageModeShared);
		if (!m_label_staging)
		{
			rsx_log.error("Metal 4: the label staging buffer could not be allocated");
			return false;
		}

		// Optional.  A frame that cannot allocate the region falls back to a
		// fresh buffer per resolve, which is correct, just slower.
		m_resolve_params = resources.new_buffer(static_cast<u64>(frame_slot_count) * resolve_params_bytes, MTL::StorageModeShared);
		if (!m_resolve_params)
		{
			rsx_log.warning("Metal 4: the resolve parameter region could not be allocated");
		}

#if MTL_DEBUG_LOGS
		// EXCISE-BEGIN label-probe-buffer
		// TODO(excise): level 2; probe word per slot.
		m_label_probe = resources.new_buffer(static_cast<u64>(frame_slot_count) * sizeof(u32), MTL::StorageModeShared);
		if (!m_label_probe)
		{
			// The probe is diagnostic only; losing it must not stop the backend.
			rsx_log.warning("Metal 4: the label probe buffer could not be allocated; the probe is disabled");
		}
		// EXCISE-END label-probe-buffer
#endif // MTL_DEBUG_LOGS

		build_swap_pipelines();
		build_convert_pipelines();
		build_resolve_pipelines();

		// EXCISE-BEGIN fault-witness-peer-register
		register_recorder(this);
		// EXCISE-END fault-witness-peer-register
		return true;
	}

	void command_recorder::build_swap_pipelines()
	{
		if (!m_compiler)
		{
			return;
		}

		MTL4::LibraryDescriptor* library_descriptor = MTL4::LibraryDescriptor::alloc()->init();
		library_descriptor->setSource(NS::String::string(swap_msl, NS::UTF8StringEncoding));

		// The swap kernel is pure integer arithmetic, but it shares the compiler
		// with nothing that needs fast math, so Safe keeps it exact.
		MTL::CompileOptions* options = MTL::CompileOptions::alloc()->init();
		options->setMathMode(MTL::MathModeSafe);
		library_descriptor->setOptions(options);

		NS::Error* error = nullptr;
		m_swap_library = m_compiler->newLibrary(library_descriptor, &error);
		options->release();
		library_descriptor->release();

		if (!m_swap_library)
		{
			const char* message = (error && error->localizedDescription()) ? error->localizedDescription()->utf8String() : "unknown";
			rsx_log.error("Metal: byte-swap library creation failed: %s", message);
			return;
		}

		const auto make_pipeline = [this](const char* name) -> MTL::ComputePipelineState*
		{
			MTL4::LibraryFunctionDescriptor* function = MTL4::LibraryFunctionDescriptor::alloc()->init();
			function->setLibrary(m_swap_library);
			function->setName(NS::String::string(name, NS::UTF8StringEncoding));

			MTL4::ComputePipelineDescriptor* descriptor = MTL4::ComputePipelineDescriptor::alloc()->init();
			descriptor->setComputeFunctionDescriptor(function);

			NS::Error* pipeline_error = nullptr;
			MTL::ComputePipelineState* state = m_compiler->newComputePipelineState(descriptor, nullptr, &pipeline_error);

			function->release();
			descriptor->release();

			if (!state)
			{
				const char* message = (pipeline_error && pipeline_error->localizedDescription()) ? pipeline_error->localizedDescription()->utf8String() : "unknown";
				rsx_log.error("Metal: byte-swap pipeline creation failed for %s: %s", name, message);
			}

			return state;
		};

		m_bswap16 = make_pipeline("rsx_bswap16");
		m_bswap32 = make_pipeline("rsx_bswap32");
		m_swap_16 = make_pipeline("rsx_swap_16");
		m_index_convert = make_pipeline("rsx_index_convert");
	}

	MTL::ComputePipelineState* command_recorder::shuffle_pipeline(typeless_shuffle op) const
	{
		switch (op)
		{
		case typeless_shuffle::bswap16: return m_bswap16;
		case typeless_shuffle::bswap32: return m_bswap32;
		case typeless_shuffle::swap_16: return m_swap_16;
		case typeless_shuffle::none:
		default: return nullptr;
		}
	}

	u32 command_recorder::shuffle_element_size(typeless_shuffle op)
	{
		// The packed permutations and the 16-bit byte swap work on one word; the
		// 32-bit swap and the half exchange work on one pair of words.
		return (op == typeless_shuffle::bswap32 || op == typeless_shuffle::swap_16) ? 4u : 2u;
	}

	void command_recorder::dispatch_shuffle(MTL4::ComputeCommandEncoder* encoder, typeless_shuffle op,
		MTL::Buffer* buffer, u64 offset, u64 size)
	{
		MTL::ComputePipelineState* state = shuffle_pipeline(op);
		const u32 element_size = shuffle_element_size(op);
		const u64 elements = size / element_size;

		if (!state || !elements)
		{
			return;
		}

		blit_table()->setAddress(buffer->gpuAddress() + offset, 0);
		encoder->setComputePipelineState(state);
		encoder->setArgumentTable(blit_table());
		encoder->dispatchThreads(MTL::Size::Make(elements, 1, 1), MTL::Size::Make(64, 1, 1));
	}

	bool command_recorder::apply_typeless_shuffle(MTL4::ComputeCommandEncoder* encoder, MTL::Buffer* buffer,
		u64 offset, u64 size, typeless_shuffle first, typeless_shuffle second,
		MTL::Stages producer, MTL::Stages consumer)
	{
		if (!encoder || !buffer || !size)
		{
			return false;
		}

		// The range is guest-derived.  A dispatch past the end of the buffer
		// writes into whatever neighbours it in the heap, so it is clamped to the
		// allocation here rather than trusted.
		if (offset >= buffer->length())
		{
			return false;
		}

		size = std::min<u64>(size, buffer->length() - offset);

		const bool has_first = first != typeless_shuffle::none;
		const bool has_second = second != typeless_shuffle::none;

		if ((has_first && !shuffle_pipeline(first)) || (has_second && !shuffle_pipeline(second)))
		{
			return false;
		}

		// Metal 4 tracks no hazards, so every stage edge across the passes is
		// explicit.  The edges are encoder-scope: the producer is in this
		// encoder (a blit or a dispatch), not a closed pass.
		if (!emit_barrier(encoder, barrier_spec{producer, MTL::StageDispatch, MTL4::VisibilityOptionDevice, false}))
		{
			return false;
		}

		if (has_first)
		{
			dispatch_shuffle(encoder, first, buffer, offset, size);
		}

		if (has_second)
		{
			if (has_first &&
				!emit_barrier(encoder, barrier_spec{MTL::StageDispatch, MTL::StageDispatch, MTL4::VisibilityOptionDevice, false}))
			{
				return false;
			}

			dispatch_shuffle(encoder, second, buffer, offset, size);
		}

		return emit_barrier(encoder, barrier_spec{MTL::StageDispatch, consumer, MTL4::VisibilityOptionDevice, false});
	}

	bool command_recorder::swap_batch_valid(u64 buffer_length, bool has_bswap16, bool has_bswap32,
		std::span<const swap_range> ranges)
	{
		for (const swap_range& range : ranges)
		{
			if (!range.size)
			{
				continue;
			}

			if (range.element_size != 2 && range.element_size != 4)
			{
				return false;
			}

			if ((range.element_size == 2 && !has_bswap16) || (range.element_size == 4 && !has_bswap32))
			{
				return false;
			}

			// The whole range must lie inside the buffer.  Spelled as a
			// subtraction so a guest-derived offset near the wrap point
			// cannot overflow into looking in bounds.
			if (range.offset > buffer_length || range.size > buffer_length - range.offset)
			{
				return false;
			}
		}

		return true;
	}

	bool command_recorder::can_swap_bytes_batch(MTL::Buffer* buffer, std::span<const swap_range> ranges) const
	{
		if (!buffer)
		{
			return false;
		}

		return swap_batch_valid(buffer->length(),
			shuffle_pipeline(typeless_shuffle::bswap16) != nullptr,
			shuffle_pipeline(typeless_shuffle::bswap32) != nullptr,
			ranges);
	}

	void command_recorder::encode_swap_bytes_batch(MTL4::ComputeCommandEncoder* encoder, MTL::Buffer* buffer,
		std::span<const swap_range> ranges)
	{
		// Adjacent ranges of the same element size are one dispatch.  The
		// uploader carves the staging block level by level, so the common upload is
		// one contiguous span and this turns N dispatches into one.
		std::vector<swap_range> merged;
		merged.reserve(ranges.size());

		for (const swap_range& range : ranges)
		{
			if (!range.size)
			{
				continue;
			}

			if (!merged.empty())
			{
				swap_range& last = merged.back();

				if (last.element_size == range.element_size && last.offset + last.size == range.offset)
				{
					last.size += range.size;
					continue;
				}
			}

			merged.push_back(range);
		}

		if (merged.empty())
		{
			return;
		}

		// One pair of edges fences the whole batch: the dispatches write disjoint
		// bytes, so they may overlap each other, and every later blit reads
		// host-order bytes.  Both edges are blit/dispatch pairs inside one
		// encoder, which the barrier emitter always accepts; the results are
		// not reported because the dispatches between them are already
		// encoded and there is no failure left to act on.
		static_cast<void>(emit_barrier(encoder, barrier_spec{ MTL::StageBlit, MTL::StageDispatch, MTL4::VisibilityOptionDevice, false }));

		for (const swap_range& range : merged)
		{
			const typeless_shuffle op =
				(range.element_size == 2) ? typeless_shuffle::bswap16 : typeless_shuffle::bswap32;
			dispatch_shuffle(encoder, op, buffer, range.offset, range.size);
		}

		// The dispatches wrote their ranges, so the command after the batch
		// waits on the dispatch stage alone.
		for (const swap_range& range : merged)
		{
			note_copy_write(buffer, range.offset, range.size, MTL::StageDispatch);
		}

		static_cast<void>(emit_barrier(encoder, barrier_spec{ MTL::StageDispatch, MTL::StageBlit, MTL4::VisibilityOptionDevice, false }));
	}

	bool command_recorder::swap_bytes_batch(MTL4::ComputeCommandEncoder* encoder, MTL::Buffer* buffer,
		std::span<const swap_range> ranges)
	{
		if (!encoder || !buffer)
		{
			return false;
		}

		if (ranges.empty())
		{
			return true;
		}

		// Every range is guest-derived, so the whole batch is validated before
		// the first dispatch.  Once encoding starts it cannot fail, so the
		// caller never falls back to exchanging already-exchanged bytes.
		if (!can_swap_bytes_batch(buffer, ranges))
		{
			return false;
		}

		encode_swap_bytes_batch(encoder, buffer, ranges);
		return true;
	}
	bool command_recorder::can_swap_bytes(u32 element_size) const
	{
		if (element_size != 2 && element_size != 4)
		{
			return false;
		}

		return shuffle_pipeline((element_size == 2) ? typeless_shuffle::bswap16 : typeless_shuffle::bswap32) != nullptr;
	}

	bool command_recorder::swap_bytes(MTL4::ComputeCommandEncoder* encoder, MTL::Buffer* buffer, u64 offset, u64 size, u32 element_size)
	{
		if (!encoder || !buffer || !size || (element_size != 2 && element_size != 4))
		{
			return false;
		}

		const typeless_shuffle op = (element_size == 2) ? typeless_shuffle::bswap16 : typeless_shuffle::bswap32;
		return apply_typeless_shuffle(encoder, buffer, offset, size, op, typeless_shuffle::none,
			MTL::StageBlit, MTL::StageBlit);
	}

	namespace
	{
		// The CPU mirror of rsx_index_convert_params in swap_msl.  All fields are
		// u32 so the Metal constant layout is exactly this struct.
		struct index_convert_params_cpu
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
	}

	bool command_recorder::convert_indices(MTL4::ComputeCommandEncoder* encoder, MTL::Buffer* dst, const index_conversion& request)
	{
		if (!encoder || !dst || !m_index_convert || !request.count)
		{
			return false;
		}

		if ((request.src_stride != 2 && request.src_stride != 4) ||
			(request.dst_stride != 2 && request.dst_stride != 4) ||
			request.dst_stride < request.src_stride)
		{
			return false;
		}

		const u64 src_bytes = static_cast<u64>(request.count) * request.src_stride;
		const u64 dst_bytes = static_cast<u64>(request.count) * request.dst_stride;

		u32 src_offset = 0;
		MTL::Buffer* src = m_resources->guest_buffer_for(request.address, src_bytes, src_offset);

		if (!src)
		{
			return false;
		}

		// Both ranges are guest-derived, so each is clamped to the buffer
		// that actually backs it before the dispatch is encoded.
		if (src_offset >= src->length() || src_bytes > src->length() - src_offset)
		{
			return false;
		}

		if (request.dst_offset >= dst->length() || dst_bytes > dst->length() - request.dst_offset)
		{
			return false;
		}

		const upload_allocation params_block = alloc_upload(sizeof(index_convert_params_cpu), 16);

		if (!params_block.data)
		{
			return false;
		}

		auto* params = static_cast<index_convert_params_cpu*>(params_block.data);
		params->count = request.count;
		params->src_stride = request.src_stride;
		params->dst_is_wide = request.dst_stride == 4 ? 1u : 0u;
		params->restart_enabled = request.restart_enabled ? 1u : 0u;
		params->restart_value = request.restart_index;
		params->reserved0 = 0;
		params->reserved1 = 0;
		params->reserved2 = 0;

		// The kernel runs after everything recorded so far, but the CPU
		// min/max it must agree with was computed from the guest bytes at
		// record time.  Copy the guest range into the upload ring now and
		// bind the copy, so a guest rewrite between recording and execution
		// cannot make the kernel convert different indices than the bounds
		// describe.  The range was clamped above, so the copy stays inside
		// the backing that validation accepted.
		const upload_allocation src_block = alloc_upload(src_bytes, 16);

		if (!src_block.data)
		{
			return false;
		}

		std::memcpy(src_block.data, vm::_ptr<const u8>(request.address), static_cast<usz>(src_bytes));

		blit_table()->setAddress(src_block.buffer->gpuAddress() + src_block.offset, 0);
		blit_table()->setAddress(dst->gpuAddress() + request.dst_offset, 1);
		blit_table()->setAddress(params_block.buffer->gpuAddress() + params_block.offset, 2);
		encoder->setComputePipelineState(m_index_convert);
		encoder->setArgumentTable(blit_table());
		encoder->dispatchThreads(MTL::Size::Make(request.count, 1, 1), MTL::Size::Make(64, 1, 1));

		return true;
	}

	namespace
	{
		// The depth planes and the packed guest words are all buffers, so the
		// conversion needs no texture binding and the same argument table slot
		// layout serves both directions.  `mode` names the guest depth encoding
		// 0 z24s8_uint, 1 z24s8_float, 2 z16_uint, 3 z16_float.
		struct convert_params
		{
			u32 width;
			u32 height;
			u32 depth_stride;
			u32 pack_stride;
			u32 stencil_stride;
			u32 mode;
			u32 reserved0;
			u32 reserved1;
		};
		static_assert(sizeof(convert_params) == 32);

		constexpr const char* convert_msl = R"(#include <metal_stdlib>
using namespace metal;

struct rsx_convert_params
{
	uint width;
	uint height;
	uint depth_stride;
	uint pack_stride;
	uint stencil_stride;
	uint mode;
	uint reserved0;
	uint reserved1;
};

kernel void rsx_depth_to_pack(device const uchar* depth [[buffer(0)]],
	device const uchar* stencil [[buffer(1)]],
	device uchar* packed [[buffer(2)]],
	constant rsx_convert_params& p [[buffer(3)]],
	uint2 gid [[thread_position_in_grid]])
{
	if (gid.x >= p.width || gid.y >= p.height)
	{
		return;
	}

	uint s = 0;
	if (p.stencil_stride != 0)
	{
		s = stencil[gid.y * p.stencil_stride + gid.x];
	}

	const uint depth_offset = gid.y * p.depth_stride;
	const uint pack_offset = gid.y * p.pack_stride;

	if (p.mode <= 1)
	{
		const device float* d = (const device float*)(depth + depth_offset);
		const float v = d[gid.x];
		uint depth24;

		if (p.mode == 0)
		{
			// Round to nearest, not with a float add: in fp32 the spacing above 2^23
			// is 1.0, so 16777215.0f + 0.5f ties and rounds to 16777216, which the
			// shift below turns into 0 (N7).
			const float scaled = clamp(v, 0.0f, 1.0f) * 16777215.0f;
			depth24 = min(uint(scaled) + uint(fract(scaled) >= 0.5f), 0x00FFFFFFu);
		}
		else
		{
			depth24 = (as_type<uint>(v) >> 7) & 0x00FFFFFFu;
		}

		((device uint*)(packed + pack_offset))[gid.x] = (depth24 << 8) | s;
	}
	else if (p.mode == 2)
	{
		const device ushort* d = (const device ushort*)(depth + depth_offset);
		((device ushort*)(packed + pack_offset))[gid.x] = d[gid.x];
	}
	else
	{
		const device float* d = (const device float*)(depth + depth_offset);
		const float v = d[gid.x];
		const float scaled = clamp(v, 0.0f, as_type<float>(0x3F7FF800u)) * as_type<float>(0x08000000u);
		const ushort raw = ushort((as_type<uint>(scaled) + 0x400u) >> 11);
		((device ushort*)(packed + pack_offset))[gid.x] = raw;
	}
}

kernel void rsx_pack_to_depth(device const uchar* packed [[buffer(0)]],
	device uchar* depth [[buffer(1)]],
	device uchar* stencil [[buffer(2)]],
	constant rsx_convert_params& p [[buffer(3)]],
	uint2 gid [[thread_position_in_grid]])
{
	if (gid.x >= p.width || gid.y >= p.height)
	{
		return;
	}

	const uint pack_offset = gid.y * p.pack_stride;
	const uint depth_offset = gid.y * p.depth_stride;

	if (p.mode <= 1)
	{
		const uint word = ((const device uint*)(packed + pack_offset))[gid.x];
		const uint depth24 = (word >> 8) & 0x00FFFFFFu;
		float v;

		if (p.mode == 0)
		{
			v = float(depth24) / 16777215.0f;
		}
		else
		{
			v = as_type<float>(depth24 << 7);
		}

		((device float*)(depth + depth_offset))[gid.x] = v;

		if (p.stencil_stride != 0)
		{
			stencil[gid.y * p.stencil_stride + gid.x] = uchar(word & 0xFFu);
		}
	}
	else if (p.mode == 2)
	{
		((device ushort*)(depth + depth_offset))[gid.x] = ((const device ushort*)(packed + pack_offset))[gid.x];
	}
	else
	{
		const uint raw = ((const device ushort*)(packed + pack_offset))[gid.x];
		const float v = as_type<float>((raw << 11) & 0x07FFF800u) * as_type<float>(0x77000000u);
		((device float*)(depth + depth_offset))[gid.x] = v;
	}
}
)";
	} // namespace

	void command_recorder::build_convert_pipelines()
	{
		if (!m_compiler)
		{
			return;
		}

		MTL4::LibraryDescriptor* library_descriptor = MTL4::LibraryDescriptor::alloc()->init();
		library_descriptor->setSource(NS::String::string(convert_msl, NS::UTF8StringEncoding));

		// The depth pack must round-trip the far plane exactly; a fast-math rewrite
		// of the divide in the reverse kernel can fail that.
		MTL::CompileOptions* options = MTL::CompileOptions::alloc()->init();
		options->setMathMode(MTL::MathModeSafe);
		library_descriptor->setOptions(options);

		NS::Error* error = nullptr;
		m_convert_library = m_compiler->newLibrary(library_descriptor, &error);
		options->release();
		library_descriptor->release();

		if (!m_convert_library)
		{
			const char* message = (error && error->localizedDescription()) ? error->localizedDescription()->utf8String() : "unknown";
			rsx_log.error("Metal: depth conversion library creation failed: %s", message);
			return;
		}

		const auto make_pipeline = [this](const char* name) -> MTL::ComputePipelineState*
		{
			MTL4::LibraryFunctionDescriptor* function = MTL4::LibraryFunctionDescriptor::alloc()->init();
			function->setLibrary(m_convert_library);
			function->setName(NS::String::string(name, NS::UTF8StringEncoding));

			MTL4::ComputePipelineDescriptor* descriptor = MTL4::ComputePipelineDescriptor::alloc()->init();
			descriptor->setComputeFunctionDescriptor(function);

			NS::Error* pipeline_error = nullptr;
			MTL::ComputePipelineState* state = m_compiler->newComputePipelineState(descriptor, nullptr, &pipeline_error);

			function->release();
			descriptor->release();

			if (!state)
			{
				const char* message = (pipeline_error && pipeline_error->localizedDescription()) ? pipeline_error->localizedDescription()->utf8String() : "unknown";
				rsx_log.error("Metal: depth conversion pipeline creation failed for %s: %s", name, message);
			}

			return state;
		};

		m_depth_to_pack = make_pipeline("rsx_depth_to_pack");
		m_pack_to_depth = make_pipeline("rsx_pack_to_depth");
	}

	namespace
	{
		// The RSX sample mosaic.  A colour resolve scatters the multisampled
		// image into the guest sample grid with a compute kernel; a depth/stencil
		// resolve is a render pass because a depth attachment is the only way to
		// write depth.  The reverse direction is always a per-sample render pass:
		// a multisample texture is read-only in a kernel.  The grid travels in a
		// constant buffer for the passes; the kernels derive it from the texture
		// extents.
		constexpr const char* resolve_msl = R"(#include <metal_stdlib>
using namespace metal;

struct rsx_resolve_params
{
    uint grid_x;
    uint grid_y;
    uint pad0;
    uint pad1;
};

kernel void rsx_resolve_color(
    texture2d_ms<float, access::read> multisampled [[texture(0)]],
    texture2d<float, access::write> resolve [[texture(1)]],
    uint2 gid [[thread_position_in_grid]])
{
    const uint2 resolve_size = uint2(resolve.get_width(), resolve.get_height());

    if (any(gid >= resolve_size))
    {
        return;
    }

    const uint2 aa_size = uint2(multisampled.get_width(), multisampled.get_height());
    const uint2 grid = max(resolve_size / aa_size, uint2(1));
    const uint2 aa_coord = gid / grid;
    const uint2 sample_loc = gid % grid;
    const uint sample_index = sample_loc.x + sample_loc.y * grid.x;

    resolve.write(multisampled.read(aa_coord, sample_index), gid);
}

kernel void rsx_present_average(
    texture2d<float, access::read> mosaic [[texture(0)]],
    texture2d<float, access::write> output [[texture(1)]],
    uint2 gid [[thread_position_in_grid]])
{
    const uint2 output_size = uint2(output.get_width(), output.get_height());

    if (any(gid >= output_size))
    {
        return;
    }

    const uint2 mosaic_size = uint2(mosaic.get_width(), mosaic.get_height());
    const uint2 grid = max(mosaic_size / output_size, uint2(1));
    float4 sum = float4(0.0);

    for (uint y = 0; y < grid.y; ++y)
    {
        for (uint x = 0; x < grid.x; ++x)
        {
            sum += mosaic.read(gid * grid + uint2(x, y));
        }
    }

    output.write(sum / float(grid.x * grid.y), gid);
}

vertex float4 rsx_resolve_vertex(uint vertex_id [[vertex_id]])
{
    const float2 corner = float2((vertex_id << 1) & 2, vertex_id & 2);
    return float4(corner * 2.0 - 1.0, 0.0, 1.0);
}

struct rsx_unresolve_color_output
{
    float4 color [[color(0)]];
};

fragment rsx_unresolve_color_output rsx_unresolve_color(
    texture2d<float, access::read> resolve [[texture(0)]],
    constant rsx_resolve_params& params [[buffer(0)]],
    uint sample_id [[sample_id]],
    float4 position [[position]])
{
    const uint2 pixel = uint2(position.xy);
    const uint grid_total = params.grid_x * params.grid_y;
    const uint slot = sample_id % grid_total;
    const uint2 coord = pixel * uint2(params.grid_x, params.grid_y) + uint2(slot % params.grid_x, slot / params.grid_x);

    rsx_unresolve_color_output out;
    out.color = resolve.read(coord);
    return out;
}

struct rsx_resolve_color_output
{
    float4 color [[color(0)]];
};

// N16: the packed 16-bit colour formats are not writeable textures, so the
// per-sample resolve into their mosaic cannot be a compute kernel.  This is the
// same mapping as rsx_resolve_color, expressed as a colour render pass.
fragment rsx_resolve_color_output rsx_resolve_color_render(
    texture2d_ms<float, access::read> multisampled [[texture(0)]],
    constant rsx_resolve_params& params [[buffer(0)]],
    float4 position [[position]])
{
    const uint2 out_coord = uint2(position.xy);
    const uint2 aa_coord = out_coord / uint2(params.grid_x, params.grid_y);
    const uint2 sample_loc = out_coord % uint2(params.grid_x, params.grid_y);
    const uint sample_index = sample_loc.x + sample_loc.y * params.grid_x;

    rsx_resolve_color_output out;
    out.color = multisampled.read(aa_coord, sample_index);
    return out;
}

struct rsx_resolve_depth_output
{
    float depth [[depth(any)]];
};

fragment rsx_resolve_depth_output rsx_resolve_depth(
    depth2d_ms<float, access::read> multisampled [[texture(0)]],
    constant rsx_resolve_params& params [[buffer(0)]],
    float4 position [[position]])
{
    const uint2 out_coord = uint2(position.xy);
    const uint2 aa_coord = out_coord / uint2(params.grid_x, params.grid_y);
    const uint2 sample_loc = out_coord % uint2(params.grid_x, params.grid_y);
    const uint sample_index = sample_loc.x + sample_loc.y * params.grid_x;

    rsx_resolve_depth_output out;
    out.depth = multisampled.read(aa_coord, sample_index);
    return out;
}

struct rsx_resolve_depth_stencil_output
{
    float depth [[depth(any)]];
    uint stencil [[stencil]];
};

fragment rsx_resolve_depth_stencil_output rsx_resolve_depth_stencil(
    depth2d_ms<float, access::read> multisampled [[texture(0)]],
    texture2d_ms<uint, access::read> stencil [[texture(1)]],
    constant rsx_resolve_params& params [[buffer(0)]],
    float4 position [[position]])
{
    const uint2 out_coord = uint2(position.xy);
    const uint2 aa_coord = out_coord / uint2(params.grid_x, params.grid_y);
    const uint2 sample_loc = out_coord % uint2(params.grid_x, params.grid_y);
    const uint sample_index = sample_loc.x + sample_loc.y * params.grid_x;

    rsx_resolve_depth_stencil_output out;
    out.depth = multisampled.read(aa_coord, sample_index);
    out.stencil = stencil.read(aa_coord, sample_index).r;
    return out;
}

struct rsx_unresolve_depth_output
{
    float depth [[depth(any)]];
};

fragment rsx_unresolve_depth_output rsx_unresolve_depth(
    depth2d<float, access::read> resolve [[texture(0)]],
    constant rsx_resolve_params& params [[buffer(0)]],
    uint sample_id [[sample_id]],
    float4 position [[position]])
{
    const uint2 pixel = uint2(position.xy);
    const uint grid_total = params.grid_x * params.grid_y;
    const uint slot = sample_id % grid_total;
    const uint2 coord = pixel * uint2(params.grid_x, params.grid_y) + uint2(slot % params.grid_x, slot / params.grid_x);

    rsx_unresolve_depth_output out;
    out.depth = resolve.read(coord);
    return out;
}

struct rsx_unresolve_depth_stencil_output
{
    float depth [[depth(any)]];
    uint stencil [[stencil]];
};

fragment rsx_unresolve_depth_stencil_output rsx_unresolve_depth_stencil(
    depth2d<float, access::read> resolve [[texture(0)]],
    texture2d<uint, access::read> stencil [[texture(1)]],
    constant rsx_resolve_params& params [[buffer(0)]],
    uint sample_id [[sample_id]],
    float4 position [[position]])
{
    const uint2 pixel = uint2(position.xy);
    const uint grid_total = params.grid_x * params.grid_y;
    const uint slot = sample_id % grid_total;
    const uint2 coord = pixel * uint2(params.grid_x, params.grid_y) + uint2(slot % params.grid_x, slot / params.grid_x);

    rsx_unresolve_depth_stencil_output out;
    out.depth = resolve.read(coord);
    out.stencil = stencil.read(coord).r;
    return out;
}
)";
	} // namespace

	void command_recorder::build_resolve_pipelines()
	{
		if (!m_compiler)
		{
			return;
		}

		MTL4::LibraryDescriptor* library_descriptor = MTL4::LibraryDescriptor::alloc()->init();
		library_descriptor->setSource(NS::String::string(resolve_msl, NS::UTF8StringEncoding));

		NS::Error* error = nullptr;
		m_resolve_library = m_compiler->newLibrary(library_descriptor, &error);
		library_descriptor->release();

		if (!m_resolve_library)
		{
			const char* message = (error && error->localizedDescription()) ? error->localizedDescription()->utf8String() : "unknown";
			rsx_log.error("Metal: MSAA resolve library creation failed: %s", message);
			return;
		}

		const auto make_compute = [this](const char* name) -> MTL::ComputePipelineState*
		{
			MTL4::LibraryFunctionDescriptor* function = MTL4::LibraryFunctionDescriptor::alloc()->init();
			function->setLibrary(m_resolve_library);
			function->setName(NS::String::string(name, NS::UTF8StringEncoding));

			MTL4::ComputePipelineDescriptor* descriptor = MTL4::ComputePipelineDescriptor::alloc()->init();
			descriptor->setComputeFunctionDescriptor(function);

			NS::Error* pipeline_error = nullptr;
			MTL::ComputePipelineState* state = m_compiler->newComputePipelineState(descriptor, nullptr, &pipeline_error);

			function->release();
			descriptor->release();

			if (!state)
			{
				const char* message = (pipeline_error && pipeline_error->localizedDescription()) ? pipeline_error->localizedDescription()->utf8String() : "unknown";
				rsx_log.error("Metal: MSAA resolve pipeline creation failed for %s: %s", name, message);
			}

			return state;
		};

		m_resolve_color_state = make_compute("rsx_resolve_color");
		m_present_average_state = make_compute("rsx_present_average");

		// The resolve pass writes depth unconditionally and stencil with a replace,
		// so the shader's [[stencil]] value is the reference the replace stores.
		depth_stencil_state state;
		state.depth_compare = rsx::comparison_function::always;
		state.depth_write = true;
		state.front = {rsx::comparison_function::always, rsx::stencil_op::keep, rsx::stencil_op::keep,
			rsx::stencil_op::replace, 0xff, 0xff};
		state.back = state.front;
		m_resolve_depth_state = create_depth_stencil_state(m_device, state);

		if (!m_resolve_depth_state)
		{
			rsx_log.error("Metal: MSAA resolve depth-stencil state creation failed");
		}

		// The resolve pipelines used to compile lazily on the RSX thread at
		// the first draw that needed one.  The formats a title resolves with are
		// known here, so build them during init instead.
		const MTL::PixelFormat colour_formats[] = {
			MTL::PixelFormat::PixelFormatBGRA8Unorm,
			MTL::PixelFormat::PixelFormatRGBA16Float,
		};
		const MTL::PixelFormat depth_formats[] = {
			MTL::PixelFormat::PixelFormatDepth32Float,
		};

		for (const u8 samples : { u8(2), u8(4) })
		{
			for (const MTL::PixelFormat format : colour_formats)
			{
				resolve_render_pipeline(resolve_kind::unresolve_color, format, samples);
			}

			resolve_render_pipeline(resolve_kind::resolve_depth,
				MTL::PixelFormat::PixelFormatDepth32Float_Stencil8, 1);
			resolve_render_pipeline(resolve_kind::resolve_depth_stencil,
				MTL::PixelFormat::PixelFormatDepth32Float_Stencil8, 1);
			resolve_render_pipeline(resolve_kind::unresolve_depth,
				MTL::PixelFormat::PixelFormatDepth32Float_Stencil8, samples);
			resolve_render_pipeline(resolve_kind::unresolve_depth_stencil,
				MTL::PixelFormat::PixelFormatDepth32Float_Stencil8, samples);
		}

		for (const MTL::PixelFormat format : depth_formats)
		{
			resolve_render_pipeline(resolve_kind::resolve_depth, format, 1);
			resolve_render_pipeline(resolve_kind::unresolve_depth, format, 2);
			resolve_render_pipeline(resolve_kind::unresolve_depth, format, 4);
		}

		// The packed colour formats resolve through a render pass, because a
		// packed texture is not shader-writable.  Prebuild their pipelines with the
		// rest, so the first such resolve does not compile on the RSX thread.
		const MTL::PixelFormat packed_formats[] = {
			MTL::PixelFormat::PixelFormatB5G6R5Unorm,
			MTL::PixelFormat::PixelFormatBGR5A1Unorm,
			MTL::PixelFormat::PixelFormatA1BGR5Unorm,
			MTL::PixelFormat::PixelFormatABGR4Unorm,
		};

		for (const MTL::PixelFormat format : packed_formats)
		{
			resolve_render_pipeline(resolve_kind::resolve_color_render, format, 1);
		}
	}

	MTL::ComputePipelineState* command_recorder::resolve_compute_pipeline(resolve_kind kind)
	{
		switch (kind)
		{
		case resolve_kind::resolve_color:
			return m_resolve_color_state;
		case resolve_kind::present_average:
			return m_present_average_state;
		default:
			return nullptr;
		}
	}

	MTL::RenderPipelineState* command_recorder::resolve_render_pipeline(resolve_kind kind, MTL::PixelFormat format, u8 samples)
	{
		const u64 key = (static_cast<u64>(kind) << 48) | (static_cast<u64>(format) << 8) | samples;

		if (const auto it = m_resolve_pipelines.find(key); it != m_resolve_pipelines.end())
		{
			return it->second;
		}

		const char* fragment_name = nullptr;

		switch (kind)
		{
		case resolve_kind::resolve_color_render:
			fragment_name = "rsx_resolve_color_render";
			break;
		case resolve_kind::unresolve_color:
			fragment_name = "rsx_unresolve_color";
			break;
		case resolve_kind::resolve_depth:
			fragment_name = "rsx_resolve_depth";
			break;
		case resolve_kind::resolve_depth_stencil:
			fragment_name = "rsx_resolve_depth_stencil";
			break;
		case resolve_kind::unresolve_depth:
			fragment_name = "rsx_unresolve_depth";
			break;
		case resolve_kind::unresolve_depth_stencil:
			fragment_name = "rsx_unresolve_depth_stencil";
			break;
		default:
			return nullptr;
		}

		MTL4::LibraryFunctionDescriptor* vertex_function = MTL4::LibraryFunctionDescriptor::alloc()->init();
		vertex_function->setLibrary(m_resolve_library);
		vertex_function->setName(NS::String::string("rsx_resolve_vertex", NS::UTF8StringEncoding));

		MTL4::LibraryFunctionDescriptor* fragment_function = MTL4::LibraryFunctionDescriptor::alloc()->init();
		fragment_function->setLibrary(m_resolve_library);
		fragment_function->setName(NS::String::string(fragment_name, NS::UTF8StringEncoding));

		MTL4::RenderPipelineDescriptor* descriptor = MTL4::RenderPipelineDescriptor::alloc()->init();
		descriptor->setVertexFunctionDescriptor(vertex_function);
		descriptor->setFragmentFunctionDescriptor(fragment_function);
		descriptor->setRasterSampleCount(samples);

		if (kind == resolve_kind::unresolve_color || kind == resolve_kind::resolve_color_render)
		{
			descriptor->colorAttachments()->object(0)->setPixelFormat(format);
		}

		NS::Error* error = nullptr;
		MTL::RenderPipelineState* state = m_compiler->newRenderPipelineState(descriptor, m_task_options, &error);

		vertex_function->release();
		fragment_function->release();
		descriptor->release();

		if (!state)
		{
			const char* message = (error && error->localizedDescription()) ? error->localizedDescription()->utf8String() : "unknown";
			rsx_log.error("Metal: MSAA resolve pipeline creation failed for %s: %s", fragment_name, message);
			return nullptr;
		}

		m_resolve_pipelines.emplace(key, state);
		return state;
	}

	command_recorder::resolve_params_block command_recorder::alloc_resolve_params()
	{
		resolve_params_block block;
		frame_slot& slot = m_slots[m_slot];
		const u64 size = utils::align<u64>(sizeof(resolve_params), 16);

		if (m_resolve_params && static_cast<u64>(slot.resolve_params_offset) + size <= resolve_params_bytes)
		{
			// The slot has completed every commit that read its region, so the next
			// 16 bytes are free to write.  The GPU reads the block at execution
			// time, which is why the region is per slot and reset with it.
			const u64 offset = static_cast<u64>(m_slot) * resolve_params_bytes + slot.resolve_params_offset;
			slot.resolve_params_offset += static_cast<u32>(size);
			block.buffer = m_resolve_params;
			block.contents = static_cast<u8*>(m_resolve_params->contents()) + offset;
			block.address = m_resolve_params->gpuAddress() + offset;
			return block;
		}

		// The region is spent (or was never allocated). The overflow block
		// comes from the slot's upload ring, so it lives exactly as long as the
		// commit that reads it and costs no separate allocation.
		const upload_allocation overflow = alloc_upload(size, 16);
		if (overflow.data)
		{
			block.buffer = overflow.buffer;
			block.contents = overflow.data;
			block.address = overflow.buffer->gpuAddress() + overflow.offset;
		}

		return block;
	}

	bool command_recorder::resolve_color(MTL::Texture* multisampled, MTL::Texture* mosaic)
	{
		if (!multisampled || !mosaic)
		{
			return false;
		}

		// A packed 16-bit colour texture is a render target (confirmed on this
		// device under API validation) but not a shader-writeable texture, so the
		// compute resolve below cannot write its mosaic.  The render pass writes the
		// same per-sample mapping through the colour attachment.
		if (get_packed_word_layout(mosaic->pixelFormat()) != packed_word_layout::none)
		{
			MTL::RenderPipelineState* state = resolve_render_pipeline(
				resolve_kind::resolve_color_render, mosaic->pixelFormat(), 1);

			if (!state)
			{
				return false;
			}

			const resolve_params_block block = alloc_resolve_params();
			if (!block.buffer)
			{
				rsx_log.error("Metal 4: the MSAA packed colour resolve constant buffer could not be created");
				return false;
			}

			auto* params = static_cast<resolve_params*>(block.contents);
			params->grid_x = std::max<u32>(static_cast<u32>(mosaic->width() / multisampled->width()), 1);
			params->grid_y = std::max<u32>(static_cast<u32>(mosaic->height() / multisampled->height()), 1);
			params->pad0 = 0;
			params->pad1 = 0;

			MTL4::RenderPassDescriptor* descriptor = MTL4::RenderPassDescriptor::alloc()->init();
			descriptor->setRenderTargetWidth(mosaic->width());
			descriptor->setRenderTargetHeight(mosaic->height());

			MTL::RenderPassColorAttachmentDescriptor* color = descriptor->colorAttachments()->object(0);
			color->setTexture(mosaic);
			color->setLoadAction(MTL::LoadActionDontCare);
			// The store action is chosen at the close, when the next pass is
			// known.  Metal forbids changing a known action after encoder creation.
			color->setStoreAction(MTL::StoreActionUnknown);

			MTL4::RenderCommandEncoder* encoder = open_pass(descriptor);
			descriptor->release();

			if (!encoder)
			{
				return false;
			}

			blit_table()->setTexture(multisampled->gpuResourceID(), 0);
			blit_table()->setAddress(block.address, 0);
			encoder->setRenderPipelineState(state);
			encoder->setArgumentTable(blit_table(), MTL::RenderStageFragment);
			encoder->setCullMode(MTL::CullModeNone);
			encoder->setTriangleFillMode(MTL::TriangleFillModeFill);
			encoder->drawPrimitives(MTL::PrimitiveTypeTriangle, 0, 3);

			return true;
		}

		if (!m_resolve_color_state)
		{
			return false;
		}

		MTL4::ComputeCommandEncoder* encoder = open_compute();
		if (!encoder)
		{
			return false;
		}

		// The multisampled image was written by an earlier encoder, so the dispatch
		// reads it through the encoder boundary the open closed.  The dispatch's own
		// write is fenced for a copy that follows in this encoder.
		emit_barrier(encoder, barrier_spec{all_write_stages, MTL::StageDispatch, MTL4::VisibilityOptionDevice, true});

		blit_table()->setTexture(multisampled->gpuResourceID(), 0);
		blit_table()->setTexture(mosaic->gpuResourceID(), 1);
		encoder->setComputePipelineState(m_resolve_color_state);
		encoder->setArgumentTable(blit_table());
		encoder->dispatchThreads(
			MTL::Size::Make(static_cast<NS::UInteger>(mosaic->width()), static_cast<NS::UInteger>(mosaic->height()), 1),
			MTL::Size::Make(8, 8, 1));

		emit_barrier(encoder, barrier_spec{MTL::StageDispatch, MTL::StageBlit, MTL4::VisibilityOptionDevice, false});

		return true;
	}

	void command_recorder::average_mosaic(MTL::Texture* mosaic, MTL::Texture* output)
	{
		if (!mosaic || !output || !m_present_average_state)
		{
			return;
		}

		MTL4::ComputeCommandEncoder* encoder = open_compute();
		if (!encoder)
		{
			return;
		}

		emit_barrier(encoder, barrier_spec{all_write_stages, MTL::StageDispatch, MTL4::VisibilityOptionDevice, true});

		blit_table()->setTexture(mosaic->gpuResourceID(), 0);
		blit_table()->setTexture(output->gpuResourceID(), 1);
		encoder->setComputePipelineState(m_present_average_state);
		encoder->setArgumentTable(blit_table());
		encoder->dispatchThreads(
			MTL::Size::Make(static_cast<NS::UInteger>(output->width()), static_cast<NS::UInteger>(output->height()), 1),
			MTL::Size::Make(8, 8, 1));

		emit_barrier(encoder, barrier_spec{MTL::StageDispatch, MTL::StageBlit, MTL4::VisibilityOptionDevice, false});
	}

	bool command_recorder::resolve_depth_stencil(MTL::Texture* multisampled, MTL::Texture* mosaic,
		MTL::Texture* multisampled_stencil, u8 grid_x, u8 grid_y, bool combined)
	{
		if (!multisampled || !mosaic || (combined && !multisampled_stencil))
		{
			return false;
		}

		const resolve_kind kind = combined ? resolve_kind::resolve_depth_stencil : resolve_kind::resolve_depth;
		MTL::RenderPipelineState* state = resolve_render_pipeline(kind, mosaic->pixelFormat(), 1);

		if (!state || !m_resolve_depth_state)
		{
			return false;
		}

		const resolve_params_block block = alloc_resolve_params();
		if (!block.buffer)
		{
			rsx_log.error("Metal 4: the MSAA depth resolve constant buffer could not be created");
			return false;
		}

		auto* params = static_cast<resolve_params*>(block.contents);
		params->grid_x = grid_x;
		params->grid_y = grid_y;
		params->pad0 = 0;
		params->pad1 = 0;

		MTL4::RenderPassDescriptor* descriptor = MTL4::RenderPassDescriptor::alloc()->init();
		descriptor->setRenderTargetWidth(mosaic->width());
		descriptor->setRenderTargetHeight(mosaic->height());

		MTL::RenderPassDepthAttachmentDescriptor* depth = descriptor->depthAttachment();
		depth->setTexture(mosaic);
		depth->setLoadAction(MTL::LoadActionDontCare);
		// Chosen at the close; depth and stencil stay both Unknown until then.
		depth->setStoreAction(MTL::StoreActionUnknown);

		if (combined)
		{
			MTL::RenderPassStencilAttachmentDescriptor* stencil = descriptor->stencilAttachment();
			stencil->setTexture(mosaic);
			stencil->setLoadAction(MTL::LoadActionDontCare);
			stencil->setStoreAction(MTL::StoreActionUnknown);
		}

		MTL4::RenderCommandEncoder* encoder = open_pass(descriptor);
		descriptor->release();

		if (!encoder)
		{
			return false;
		}

		{
			blit_table()->setTexture(multisampled->gpuResourceID(), 0);

			if (combined)
			{
				blit_table()->setTexture(multisampled_stencil->gpuResourceID(), 1);
			}

			blit_table()->setAddress(block.address, 0);
			encoder->setRenderPipelineState(state);
			encoder->setArgumentTable(blit_table(), MTL::RenderStageFragment);
			encoder->setDepthStencilState(m_resolve_depth_state);
			encoder->setCullMode(MTL::CullModeNone);
			encoder->setTriangleFillMode(MTL::TriangleFillModeFill);
			encoder->drawPrimitives(MTL::PrimitiveTypeTriangle, 0, 3);
		}


		return true;
	}

	bool command_recorder::unresolve_color(MTL::Texture* multisampled, MTL::Texture* mosaic,
		u8 host_samples, u8 grid_x, u8 grid_y)
	{
		if (!multisampled || !mosaic)
		{
			return false;
		}

		MTL::RenderPipelineState* state = resolve_render_pipeline(resolve_kind::unresolve_color, multisampled->pixelFormat(), host_samples);

		if (!state)
		{
			return false;
		}

		const resolve_params_block block = alloc_resolve_params();
		if (!block.buffer)
		{
			rsx_log.error("Metal 4: the MSAA colour unresolve constant buffer could not be created");
			return false;
		}

		auto* params = static_cast<resolve_params*>(block.contents);
		params->grid_x = grid_x;
		params->grid_y = grid_y;
		params->pad0 = 0;
		params->pad1 = 0;

		MTL4::RenderPassDescriptor* descriptor = MTL4::RenderPassDescriptor::alloc()->init();
		descriptor->setRenderTargetWidth(multisampled->width());
		descriptor->setRenderTargetHeight(multisampled->height());

		MTL::RenderPassColorAttachmentDescriptor* color = descriptor->colorAttachments()->object(0);
		color->setTexture(multisampled);
		color->setLoadAction(MTL::LoadActionDontCare);
		// The recorder chooses the action at the pass close.
		color->setStoreAction(MTL::StoreActionUnknown);

		MTL4::RenderCommandEncoder* encoder = open_pass(descriptor);
		descriptor->release();

		if (!encoder)
		{
			return false;
		}

		{
			blit_table()->setTexture(mosaic->gpuResourceID(), 0);
			blit_table()->setAddress(block.address, 0);
			encoder->setRenderPipelineState(state);
			encoder->setArgumentTable(blit_table(), MTL::RenderStageFragment);
			encoder->setCullMode(MTL::CullModeNone);
			encoder->setTriangleFillMode(MTL::TriangleFillModeFill);
			encoder->drawPrimitives(MTL::PrimitiveTypeTriangle, 0, 3);
		}


		return true;
	}

	bool command_recorder::unresolve_depth_stencil(MTL::Texture* multisampled, MTL::Texture* mosaic,
		MTL::Texture* mosaic_stencil, u8 host_samples, u8 grid_x, u8 grid_y, bool combined)
	{
		if (!multisampled || !mosaic || (combined && !mosaic_stencil))
		{
			return false;
		}

		const resolve_kind kind = combined ? resolve_kind::unresolve_depth_stencil : resolve_kind::unresolve_depth;
		MTL::RenderPipelineState* state = resolve_render_pipeline(kind, multisampled->pixelFormat(), host_samples);

		if (!state || !m_resolve_depth_state)
		{
			return false;
		}

		const resolve_params_block block = alloc_resolve_params();
		if (!block.buffer)
		{
			rsx_log.error("Metal 4: the MSAA depth unresolve constant buffer could not be created");
			return false;
		}

		auto* params = static_cast<resolve_params*>(block.contents);
		params->grid_x = grid_x;
		params->grid_y = grid_y;
		params->pad0 = 0;
		params->pad1 = 0;

		MTL4::RenderPassDescriptor* descriptor = MTL4::RenderPassDescriptor::alloc()->init();
		descriptor->setRenderTargetWidth(multisampled->width());
		descriptor->setRenderTargetHeight(multisampled->height());

		MTL::RenderPassDepthAttachmentDescriptor* depth = descriptor->depthAttachment();
		depth->setTexture(multisampled);
		depth->setLoadAction(MTL::LoadActionDontCare);
		// Chosen at the close; depth and stencil stay both Unknown until then.
		depth->setStoreAction(MTL::StoreActionUnknown);

		if (combined)
		{
			MTL::RenderPassStencilAttachmentDescriptor* stencil = descriptor->stencilAttachment();
			stencil->setTexture(multisampled);
			stencil->setLoadAction(MTL::LoadActionDontCare);
			stencil->setStoreAction(MTL::StoreActionUnknown);
		}

		MTL4::RenderCommandEncoder* encoder = open_pass(descriptor);
		descriptor->release();

		if (!encoder)
		{
			return false;
		}

		{
			blit_table()->setTexture(mosaic->gpuResourceID(), 0);

			if (combined)
			{
				blit_table()->setTexture(mosaic_stencil->gpuResourceID(), 1);
			}

			blit_table()->setAddress(block.address, 0);
			encoder->setRenderPipelineState(state);
			encoder->setArgumentTable(blit_table(), MTL::RenderStageFragment);
			encoder->setDepthStencilState(m_resolve_depth_state);
			encoder->setCullMode(MTL::CullModeNone);
			encoder->setTriangleFillMode(MTL::TriangleFillModeFill);
			encoder->drawPrimitives(MTL::PrimitiveTypeTriangle, 0, 3);
		}


		return true;
	}

	namespace
	{
		// The kernel mode of a guest depth pack, and the Metal plane the
		// pack occupies.  Zero is "no conversion".
		u32 depth_conversion_mode(rsx::surface_depth_format2 format)
		{
			switch (format)
			{
			case rsx::surface_depth_format2::z24s8_uint: return 0;
			case rsx::surface_depth_format2::z24s8_float: return 1;
			case rsx::surface_depth_format2::z16_uint: return 2;
			case rsx::surface_depth_format2::z16_float: return 3;
			default: return UINT32_MAX;
			}
		}
	}

	bool command_recorder::can_copy_typeless(const typeless_region& src, const typeless_region& dst) const
	{
		if (!src.image || !dst.image)
		{
			return false;
		}

		const s32 src_w = src.rect.x2 - src.rect.x1;
		const s32 src_h = src.rect.y2 - src.rect.y1;
		const s32 dst_w = dst.rect.x2 - dst.rect.x1;
		const s32 dst_h = dst.rect.y2 - dst.rect.y1;

		if (src_w <= 0 || src_h <= 0 || dst_w <= 0 || dst_h <= 0)
		{
			return false;
		}

		const MTL::PixelFormat src_format = src.image->pixelFormat();
		const MTL::PixelFormat dst_format = dst.image->pixelFormat();

		if (src_format == dst_format)
		{
			// An unequal rectangle is a scale, which the scaled inheritance route
			// handles, not this one.
			return src_w == dst_w && src_h == dst_h;
		}

		const bool src_is_depth = is_depth_format(src_format);
		const bool dst_is_depth = is_depth_format(dst_format);

		if (!src_is_depth && !dst_is_depth)
		{
			const u32 src_texel = get_texel_size(src_format);
			const u32 dst_texel = get_texel_size(dst_format);
			// The two sides must name the same guest bytes per row, not the same
			// texel width.  A 4-byte source viewed as a 2-byte texture is half as
			// wide, which is still a copy.
			if (!src_texel || !dst_texel || src_h != dst_h ||
				static_cast<u64>(static_cast<u32>(src_w)) * src_texel !=
					static_cast<u64>(static_cast<u32>(dst_w)) * dst_texel)
			{
				return false;
			}

			// The host formats may store the guest bits in different orders.
			// A pair with no defined shuffle must not be raw-copied.
			typeless_shuffle first = typeless_shuffle::none;
			typeless_shuffle second = typeless_shuffle::none;
			return plan_typeless_shuffle(src_format, dst_format, first, second);
		}

		if (src_is_depth && dst_is_depth)
		{
			// A depth format change needs the pack kernel through a temporary, which
			// the scaled inheritance route owns.
			return false;
		}

		const typeless_region& depth_side = src_is_depth ? src : dst;
		const typeless_region& colour_side = src_is_depth ? dst : src;
		const u32 mode = depth_conversion_mode(depth_side.depth_format);

		if (mode == UINT32_MAX)
		{
			return false;
		}

		const u32 guest_texel = mode <= 1 ? 4u : 2u;
		const u32 colour_texel = get_texel_size(colour_side.image->pixelFormat());

		// The two sides must name the same guest bytes per row, not the same texel
		// count: modes 0 and 1 write one 32-bit word per depth texel, which a
		// two-byte colour format reads as two texels.
		const s32 depth_w = depth_side.rect.x2 - depth_side.rect.x1;
		const s32 depth_h = depth_side.rect.y2 - depth_side.rect.y1;
		const s32 colour_w = colour_side.rect.x2 - colour_side.rect.x1;
		const s32 colour_h = colour_side.rect.y2 - colour_side.rect.y1;

		if (!colour_texel || depth_w <= 0 || depth_h <= 0 || colour_w <= 0 || colour_h <= 0 ||
			depth_h != colour_h ||
			static_cast<u64>(colour_w) * colour_texel != static_cast<u64>(depth_w) * guest_texel)
		{
			return false;
		}

		// The conversion reads the depth plane in the layout its mode names.
		const MTL::PixelFormat depth_pixel = depth_side.image->pixelFormat();

		if (mode <= 1 && depth_pixel != MTL::PixelFormat::PixelFormatDepth32Float_Stencil8)
		{
			return false;
		}

		if (mode == 2 && depth_pixel != MTL::PixelFormat::PixelFormatDepth16Unorm)
		{
			return false;
		}

		if (mode == 3 && depth_pixel != MTL::PixelFormat::PixelFormatDepth32Float)
		{
			return false;
		}

		// The colour side may be a packed 16-bit format, a plain format
		// that carries the word unchanged, or a two-byte format that splits it.
		typeless_shuffle word_shuffle = typeless_shuffle::none;
		return plan_depth_word_shuffle(colour_side.image->pixelFormat(), mode, true, word_shuffle);
	}

	bool command_recorder::copy_typeless(command_recorder& cmd, const typeless_region& src, const typeless_region& dst)
	{
		if (!can_copy_typeless(src, dst))
		{
			// One line per (source, destination, reason) keeps a broken scene's log
			// readable where a per-copy line would flood it.
			const u64 key = (static_cast<u64>(src.image ? src.image->pixelFormat() : MTL::PixelFormat::PixelFormatInvalid) << 32) |
				static_cast<u32>(dst.image ? dst.image->pixelFormat() : MTL::PixelFormat::PixelFormatInvalid);
			if (m_typeless_refusals.insert(key).second)
			{
				rsx_log.error("Metal 4: typeless copy between formats %u and %u has no bit-preserving route",
					static_cast<u32>(src.image ? src.image->pixelFormat() : MTL::PixelFormat::PixelFormatInvalid),
					static_cast<u32>(dst.image ? dst.image->pixelFormat() : MTL::PixelFormat::PixelFormatInvalid));
			}
			return false;
		}

		const s32 src_w = src.rect.x2 - src.rect.x1;
		const s32 src_h = src.rect.y2 - src.rect.y1;
		const s32 dst_w = dst.rect.x2 - dst.rect.x1;
		const s32 dst_h = dst.rect.y2 - dst.rect.y1;

		// The conversion writes `dst` and reads `src`.  The read keeps the
		// edge when an earlier command in this encoder wrote `src` (a resolve
		// chain), so a same-encoder copy never runs ahead of the write it needs.
		MTL4::ComputeCommandEncoder* encoder = cmd.open_compute(root_texture_resource(dst.image), 0, ~0ull,
			root_texture_resource(src.image));
		if (!encoder)
		{
			return false;
		}

		const MTL::PixelFormat src_format = src.image->pixelFormat();
		const MTL::PixelFormat dst_format = dst.image->pixelFormat();
		const MTL::Origin src_origin = MTL::Origin::Make(src.rect.x1, src.rect.y1, src.z);
		const MTL::Origin dst_origin = MTL::Origin::Make(dst.rect.x1, dst.rect.y1, dst.z);
		const MTL::Size extent = MTL::Size::Make(src_w, src_h, 1);

		if (src_format == dst_format)
		{
			encoder->copyFromTexture(src.image, src.slice, src.level, src_origin, extent,
				dst.image, dst.slice, dst.level, dst_origin);
			return true;
		}

		const bool src_is_depth = is_depth_format(src_format);
		const bool dst_is_depth = is_depth_format(dst_format);

		if (!src_is_depth && !dst_is_depth)
		{
			const u32 src_texel = get_texel_size(src_format);

			typeless_shuffle first = typeless_shuffle::none;
			typeless_shuffle second = typeless_shuffle::none;

			if (!plan_typeless_shuffle(src_format, dst_format, first, second))
			{
				// can_copy_typeless already proved this, so a change here is a bug.
				rsx_log.error("Metal 4: a typeless colour copy reached the encoder without a shuffle plan");
				return false;
			}

			const u32 row_bytes = utils::align(static_cast<u32>(src_w) * src_texel, 256u);
			const u64 image_bytes = static_cast<u64>(row_bytes) * src_h;
			const upload_allocation staging = cmd.alloc_upload(image_bytes, 256);

			if (!staging.data)
			{
				rsx_log.error("Metal 4: a typeless colour copy staging allocation failed");
				return false;
			}

			encoder->copyFromTexture(src.image, src.slice, src.level, src_origin, extent,
				staging.buffer, staging.offset, row_bytes, image_bytes);

			// The staging row is in the source host layout; convert it to the
			// destination host layout before the second copy.
			if (!apply_typeless_shuffle(encoder, staging.buffer, staging.offset, image_bytes, first, second,
				MTL::StageBlit, MTL::StageBlit))
			{
				rsx_log.error("Metal 4: a typeless colour copy shuffle was refused");
				return false;
			}

			// The row holds the same guest byte count on both sides, so the
			// destination extent reads its own texel width out of it at this pitch.
			encoder->copyFromBuffer(staging.buffer, staging.offset, row_bytes, image_bytes,
				MTL::Size::Make(dst_w, dst_h, 1),
				dst.image, dst.slice, dst.level, dst_origin);

			return true;
		}

		const typeless_region& depth_side = src_is_depth ? src : dst;
		const typeless_region& colour_side = src_is_depth ? dst : src;

		const u32 mode = depth_conversion_mode(depth_side.depth_format);
		const u32 guest_texel = mode <= 1 ? 4u : 2u;

		MTL::ComputePipelineState* pipeline = src_is_depth ? m_depth_to_pack : m_pack_to_depth;

		if (!pipeline)
		{
			rsx_log.error("Metal 4: the depth conversion pipeline is unavailable");
			return false;
		}

		// The kernel runs over the depth grid.  The colour side may have twice as
		// many texels of half the width, so its extent is separate.
		const u32 width = static_cast<u32>(depth_side.rect.x2 - depth_side.rect.x1);
		const u32 height = static_cast<u32>(depth_side.rect.y2 - depth_side.rect.y1);
		const u32 colour_width = static_cast<u32>(colour_side.rect.x2 - colour_side.rect.x1);
		const MTL::Size depth_extent = MTL::Size::Make(width, height, 1);
		const MTL::Size colour_extent = MTL::Size::Make(colour_width, height, 1);
		const u32 depth_row = utils::align(width * depth_plane_texel_size(depth_side.image->pixelFormat()), 256u);
		const u32 pack_row = utils::align(width * guest_texel, 256u);
		const bool stencil = rsx::is_depth_stencil_format(depth_side.depth_format) &&
			depth_side.image->pixelFormat() == MTL::PixelFormat::PixelFormatDepth32Float_Stencil8;
		const u32 stencil_row = utils::align(width, 256u);

		const u64 depth_bytes = static_cast<u64>(depth_row) * height;
		const u64 pack_bytes = static_cast<u64>(pack_row) * height;
		const u64 stencil_bytes = stencil ? static_cast<u64>(stencil_row) * height : 0;

		// The conversion's working set comes from the slot's upload ring.
		const upload_allocation depth_block = cmd.alloc_upload(depth_bytes, 256);
		const upload_allocation pack_block = cmd.alloc_upload(pack_bytes, 256);
		const upload_allocation stencil_block = stencil ? cmd.alloc_upload(stencil_bytes, 256) : upload_allocation{};
		const upload_allocation params_block = cmd.alloc_upload(sizeof(convert_params), 16);

		if (!depth_block.data || !pack_block.data || !params_block.data || (stencil && !stencil_block.data))
		{
			rsx_log.error("Metal 4: a depth conversion staging allocation failed");
			return false;
		}

		auto* params = static_cast<convert_params*>(params_block.data);
		params->width = width;
		params->height = height;
		params->depth_stride = depth_row;
		params->pack_stride = pack_row;
		params->stencil_stride = stencil ? stencil_row : 0;
		params->mode = mode;
		params->reserved0 = 0;
		params->reserved1 = 0;

		// The depth kernel reads and writes guest words.  A packed or
		// narrower colour format stores a permuted or split word on the host side,
		// so convert it as it crosses the pack buffer.
		typeless_shuffle packed_to_host = typeless_shuffle::none;
		typeless_shuffle packed_to_guest = typeless_shuffle::none;

		if (!plan_depth_word_shuffle(colour_side.image->pixelFormat(), mode, true, packed_to_host) ||
			!plan_depth_word_shuffle(colour_side.image->pixelFormat(), mode, false, packed_to_guest))
		{
			rsx_log.error("Metal 4: a depth conversion reached the encoder without a word plan");
			return false;
		}

		const MTL::BlitOption depth_option = get_depth_plane_option(depth_side.image->pixelFormat(), false);
		const MTL::BlitOption stencil_option = get_depth_plane_option(depth_side.image->pixelFormat(), true);
		const MTL::Size dispatch_size = MTL::Size::Make(width, height, 1);

		if (src_is_depth)
		{
			encoder->copyFromTexture(depth_side.image, depth_side.slice, depth_side.level, src_origin, depth_extent,
				depth_block.buffer, depth_block.offset, depth_row, depth_bytes, depth_option);

			if (stencil)
			{
				if (!emit_barrier(encoder, barrier_spec{MTL::StageBlit, MTL::StageBlit, MTL4::VisibilityOptionDevice, false}))
				{
					rsx_log.error("Metal 4: a depth conversion barrier was refused");
					return false;
				}

				encoder->copyFromTexture(depth_side.image, depth_side.slice, depth_side.level, src_origin, depth_extent,
					stencil_block.buffer, stencil_block.offset, stencil_row, stencil_bytes, stencil_option);
			}

			emit_barrier(encoder, barrier_spec{MTL::StageBlit, MTL::StageDispatch, MTL4::VisibilityOptionDevice, false});

			blit_table()->setAddress(depth_block.buffer->gpuAddress() + depth_block.offset, 0);
			blit_table()->setAddress(stencil_block.buffer ? stencil_block.buffer->gpuAddress() + stencil_block.offset : depth_block.buffer->gpuAddress() + depth_block.offset, 1);
			blit_table()->setAddress(pack_block.buffer->gpuAddress() + pack_block.offset, 2);
			blit_table()->setAddress(params_block.buffer->gpuAddress() + params_block.offset, 3);
			encoder->setComputePipelineState(pipeline);
			encoder->setArgumentTable(blit_table());
			encoder->dispatchThreads(dispatch_size, MTL::Size::Make(16, 16, 1));

			// The pack kernel wrote guest words; the colour texture wants the
			// host packed word.
			if (!apply_typeless_shuffle(encoder, pack_block.buffer, pack_block.offset, pack_bytes, packed_to_host,
				typeless_shuffle::none, MTL::StageDispatch, MTL::StageBlit))
			{
				rsx_log.error("Metal 4: a depth conversion packed-word shuffle was refused");
				return false;
			}

			encoder->copyFromBuffer(pack_block.buffer, pack_block.offset, pack_row, pack_bytes, colour_extent,
				dst.image, dst.slice, dst.level, dst_origin);
		}
		else
		{
			encoder->copyFromTexture(colour_side.image, colour_side.slice, colour_side.level, src_origin, colour_extent,
				pack_block.buffer, pack_block.offset, pack_row, pack_bytes);

			// The colour texture gave the host packed word; the pack kernel
			// wants the guest word.
			if (!apply_typeless_shuffle(encoder, pack_block.buffer, pack_block.offset, pack_bytes, packed_to_guest,
				typeless_shuffle::none, MTL::StageBlit, MTL::StageDispatch))
			{
				rsx_log.error("Metal 4: a depth conversion packed-word shuffle was refused");
				return false;
			}

			blit_table()->setAddress(pack_block.buffer->gpuAddress() + pack_block.offset, 0);
			blit_table()->setAddress(depth_block.buffer->gpuAddress() + depth_block.offset, 1);
			blit_table()->setAddress(stencil_block.buffer ? stencil_block.buffer->gpuAddress() + stencil_block.offset : depth_block.buffer->gpuAddress() + depth_block.offset, 2);
			blit_table()->setAddress(params_block.buffer->gpuAddress() + params_block.offset, 3);
			encoder->setComputePipelineState(pipeline);
			encoder->setArgumentTable(blit_table());
			encoder->dispatchThreads(dispatch_size, MTL::Size::Make(16, 16, 1));

			emit_barrier(encoder, barrier_spec{MTL::StageDispatch, MTL::StageBlit, MTL4::VisibilityOptionDevice, false});

			encoder->copyFromBuffer(depth_block.buffer, depth_block.offset, depth_row, depth_bytes, depth_extent,
				dst.image, dst.slice, dst.level, dst_origin, depth_option);

			if (stencil)
			{
				if (!emit_barrier(encoder, barrier_spec{MTL::StageBlit, MTL::StageBlit, MTL4::VisibilityOptionDevice, false}))
				{
					rsx_log.error("Metal 4: a depth conversion barrier was refused");
					return false;
				}

				encoder->copyFromBuffer(stencil_block.buffer, stencil_block.offset, stencil_row, stencil_bytes, depth_extent,
					dst.image, dst.slice, dst.level, dst_origin, stencil_option);
			}
		}

		return true;
	}

	bool command_recorder::decode_depth_upload(MTL4::ComputeCommandEncoder* encoder,
		MTL::Buffer* packed, u64 packed_offset, u32 pack_stride,
		MTL::Buffer* depth_plane, u64 depth_offset, u32 depth_stride,
		MTL::Buffer* stencil_plane, u64 stencil_offset, u32 stencil_stride,
		u32 width, u32 height, rsx::surface_depth_format2 format)
	{
		const u32 mode = depth_conversion_mode(format);

		if (mode == UINT32_MAX || !m_pack_to_depth || !encoder || !packed || !depth_plane)
		{
			return false;
		}

		const upload_allocation params_block = alloc_upload(sizeof(convert_params), 16);

		if (!params_block.data)
		{
			return false;
		}

		auto* params = static_cast<convert_params*>(params_block.data);
		params->width = width;
		params->height = height;
		params->depth_stride = depth_stride;
		params->pack_stride = pack_stride;
		params->stencil_stride = stencil_plane ? stencil_stride : 0;
		params->mode = mode;
		params->reserved0 = 0;
		params->reserved1 = 0;

		// The exchange dispatch that put the packed span in host order ran
		// in this encoder, so the decode dispatch is fenced from it, and the
		// plane copies the caller encodes next are fenced from the decode.
		emit_barrier(encoder, barrier_spec{MTL::StageDispatch, MTL::StageDispatch, MTL4::VisibilityOptionDevice, false});

		blit_table()->setAddress(packed->gpuAddress() + packed_offset, 0);
		blit_table()->setAddress(depth_plane->gpuAddress() + depth_offset, 1);
		blit_table()->setAddress(stencil_plane ? stencil_plane->gpuAddress() + stencil_offset : depth_plane->gpuAddress() + depth_offset, 2);
		blit_table()->setAddress(params_block.buffer->gpuAddress() + params_block.offset, 3);
		encoder->setComputePipelineState(m_pack_to_depth);
		encoder->setArgumentTable(blit_table());
		encoder->dispatchThreads(MTL::Size::Make(width, height, 1), MTL::Size::Make(16, 16, 1));

		emit_barrier(encoder, barrier_spec{MTL::StageDispatch, MTL::StageBlit, MTL4::VisibilityOptionDevice, false});
		return true;
	}

	bool command_recorder::encode_depth_readback(MTL4::ComputeCommandEncoder* encoder,
		MTL::Buffer* depth_plane, u64 depth_offset, u32 depth_stride,
		MTL::Buffer* stencil_plane, u64 stencil_offset, u32 stencil_stride,
		MTL::Buffer* packed, u64 packed_offset, u32 pack_stride,
		u32 width, u32 height, rsx::surface_depth_format2 format)
	{
		const u32 mode = depth_conversion_mode(format);

		if (mode == UINT32_MAX || !m_depth_to_pack || !encoder || !depth_plane || !packed)
		{
			return false;
		}

		const upload_allocation params_block = alloc_upload(sizeof(convert_params), 16);

		if (!params_block.data)
		{
			return false;
		}

		auto* params = static_cast<convert_params*>(params_block.data);
		params->width = width;
		params->height = height;
		params->depth_stride = depth_stride;
		params->pack_stride = pack_stride;
		params->stencil_stride = stencil_plane ? stencil_stride : 0;
		params->mode = mode;
		params->reserved0 = 0;
		params->reserved1 = 0;

		// The plane copies are blits in this encoder, so the encode dispatch
		// is fenced from them.  The caller's word exchange fences again.
		emit_barrier(encoder, barrier_spec{MTL::StageBlit, MTL::StageDispatch, MTL4::VisibilityOptionDevice, false});

		blit_table()->setAddress(depth_plane->gpuAddress() + depth_offset, 0);
		blit_table()->setAddress(stencil_plane ? stencil_plane->gpuAddress() + stencil_offset : depth_plane->gpuAddress() + depth_offset, 1);
		blit_table()->setAddress(packed->gpuAddress() + packed_offset, 2);
		blit_table()->setAddress(params_block.buffer->gpuAddress() + params_block.offset, 3);
		encoder->setComputePipelineState(m_depth_to_pack);
		encoder->setArgumentTable(blit_table());
		encoder->dispatchThreads(MTL::Size::Make(width, height, 1), MTL::Size::Make(16, 16, 1));

		emit_barrier(encoder, barrier_spec{MTL::StageDispatch, MTL::StageBlit, MTL4::VisibilityOptionDevice, false});

		return true;
	}

	// EXCISE-BEGIN encoder-provenance-impl allow-control-flow: the provenance arm returns after stamping the encoder
	// TODO(excise): level 1; see encoder_stamp().
	const char* command_recorder::encoder_event_name(encoder_event event)
	{
		switch (event)
		{
		case encoder_event::begin_frame: return "begin-frame";
		case encoder_event::open_pass: return "open-pass";
		case encoder_event::open_compute: return "open-compute";
		case encoder_event::close_encoder: return "close-encoder";
		case encoder_event::reenter_slot: return "reenter-slot";
		case encoder_event::allocate_slot: return "allocate-slot";
		case encoder_event::release_slot: return "release-slot";
		case encoder_event::submit: return "submit";
		case encoder_event::readback: return "readback";
		}

		return "?";
	}

	void command_recorder::note_encoder_event(encoder_event event, MTL4::CommandEncoder* encoder, void* caller)
	{
		++m_encoder_stamp;

		if (!probe::at_least(1))
		{
			return;
		}

		encoder_event_record& record = m_encoder_events[m_encoder_event_count % encoder_event_capacity];
		++m_encoder_event_count;
		record.stamp = m_encoder_stamp;
		record.event = event;
		record.encoder = encoder;
		record.caller = caller;
		record.slot = m_slot;
	}

	void command_recorder::dump_encoder_events(const char* why) const
	{
		const u32 count = std::min<u32>(m_encoder_event_count, encoder_event_capacity);

		rsx_log.error("Metal 4: encoder history (%s): stamp %u, slot %u, %u event(s) kept",
			why, m_encoder_stamp, m_slot, count);

		for (u32 index = 0; index < count; ++index)
		{
			const encoder_event_record& record =
				m_encoder_events[(m_encoder_event_count - count + index) % encoder_event_capacity];

			rsx_log.error("  stamp %u: %s encoder %p slot %u caller %p",
				record.stamp, encoder_event_name(record.event),
				static_cast<void*>(record.encoder), record.slot, record.caller);
		}
	}
	// EXCISE-END encoder-provenance-impl

	// EXCISE-BEGIN fault-witness-impl allow-control-flow: the witness returns once the dump is written
	// TODO(excise): level 2; see note_fault_draw().  A GPU fault is delivered on
	// the feedback thread after the failing commit has been submitted, so the
	// RSX thread's "last draw" is unrelated work.  The witness is stamped with the
	// slot and the command-buffer index at encode time; the dump prints only the
	// entries the failed slot's commit could contain.
	void command_recorder::note_fault_draw(const fault_draw& draw)
	{
		if (!probe::at_least(2))
		{
			return;
		}

		std::lock_guard lock(m_fault_lock);

		fault_draw& entry = m_fault_draws[m_slot][m_fault_draw_count[m_slot] % fault_draw_capacity];
		entry = draw;
		entry.serial = ++m_fault_serial;
		entry.slot = m_slot;

		const frame_slot& slot = m_slots[m_slot];
		entry.buffer = slot.buffer_index ? slot.buffer_index - 1 : 0;
		entry.submit_value = m_completion_sequence + (slot.buffer_open ? 1 : 0);
		++m_fault_draw_count[m_slot];

		// The per-commit summary outlives the draw ring.  A draw is "heaviest" by
		// the vertices it asks the GPU to run; the span and instance count are
		// reported beside it because a huge indexed range and a huge instance
		// count are different hangs.
		frame_slot& open = m_slots[m_slot];
		++open.buffer_draws;
		open.buffer_interpreter_draws += draw.interpreter ? 1u : 0u;

		const u32 span = (draw.max_index >= draw.min_index) ? (draw.max_index - draw.min_index + 1u) : 0u;

		if (draw.index_count >= open.buffer_heaviest_vertices)
		{
			open.buffer_heaviest_draw = draw.draw_id;
			open.buffer_heaviest_vertices = draw.index_count;
			open.buffer_heaviest_instances = draw.instance_count;
			open.buffer_heaviest_span = span;
			open.buffer_heaviest_vp = draw.vp_id;
			open.buffer_heaviest_fp = draw.fp_id;
		}
	}

	void command_recorder::note_fault_command(u32 kind, u64 a, u64 b, u64 c, u64 d)
	{
		if (!probe::at_least(2))
		{
			return;
		}

		std::lock_guard lock(m_fault_lock);

		fault_command& entry = m_fault_commands[m_slot][m_fault_command_count[m_slot] % fault_command_capacity];
		entry.serial = ++m_fault_serial;
		entry.slot = m_slot;

		const frame_slot& slot = m_slots[m_slot];
		entry.buffer = slot.buffer_index ? slot.buffer_index - 1 : 0;
		entry.submit_value = m_completion_sequence + (slot.buffer_open ? 1 : 0);
		entry.kind = kind;
		entry.a = a;
		entry.b = b;
		entry.c = c;
		entry.d = d;
		++m_fault_command_count[m_slot];
	}

	namespace
	{
		// One draw line, shared by the slot dump and the per-submit dump.  The
		// INDEX-OUT-OF-RANGE flag is a direct GPU-fault indicator: the draw read
		// past the index ring the backend staged.
		void log_fault_draw_line(const command_recorder::fault_draw& d)
		{
			const bool index_out_of_range = d.index_address < d.index_ring_base ||
				d.index_address + d.index_length > d.index_ring_base + d.index_ring_capacity;

			rsx_log.error("  draw %llu: slot %u buffer %u submit %llu id %u/%u prim %u flags 0x%x "
				"idx 0x%llx len %u count %u inst %u type %u vtx %u+%u range [%u..%u] "
				"pipeline %u/0x%llx vp %u fp %u interp %u "
				"rt 0x%x z 0x%x %ux%u bytes %u/%u "
				"ring [0x%llx..0x%llx) off %u gen %u%s",
				static_cast<unsigned long long>(d.serial), d.slot, d.buffer,
				static_cast<unsigned long long>(d.submit_value), d.draw_id, d.subdraw,
				d.primitive, d.flags,
				static_cast<unsigned long long>(d.index_address), d.index_length, d.index_count,
				d.instance_count, d.index_type, d.vertex_base, d.vertex_count, d.min_index, d.max_index,
				d.pipeline_key, static_cast<unsigned long long>(d.pipeline_state),
				d.vp_id, d.fp_id, d.interpreter,
				d.color0, d.depth, d.width, d.height, d.persistent_bytes, d.volatile_bytes,
				static_cast<unsigned long long>(d.index_ring_base),
				static_cast<unsigned long long>(d.index_ring_base + d.index_ring_capacity),
				d.index_offset, d.index_generation,
				index_out_of_range ? " INDEX-OUT-OF-RANGE" : "");
		}
	}

	void command_recorder::dump_fault_witness(u32 failed_slot) const
	{
		if (!probe::at_least(2))
		{
			return;
		}

		std::lock_guard lock(m_fault_lock);

		if (failed_slot >= frame_slot_count)
		{
			return;
		}

		const u32 draws = std::min<u32>(m_fault_draw_count[failed_slot], fault_draw_capacity);
		const u32 commands = std::min<u32>(m_fault_command_count[failed_slot], fault_command_capacity);

		rsx_log.error("Metal 4: %s recorder fault witness for slot %u: %u draw(s), %u command(s) kept, serial %llu",
			m_debug_name, failed_slot, draws, commands, static_cast<unsigned long long>(m_fault_serial));

		for (u32 i = 0; i < commands; ++i)
		{
			const fault_command& c = m_fault_commands[failed_slot][(m_fault_command_count[failed_slot] - commands + i) % fault_command_capacity];

			rsx_log.error("  cmd %llu: slot %u buffer %u kind %u submit %llu a 0x%llx b 0x%llx c 0x%llx d 0x%llx",
				static_cast<unsigned long long>(c.serial), c.slot, c.buffer, c.kind,
				static_cast<unsigned long long>(c.submit_value),
				static_cast<unsigned long long>(c.a), static_cast<unsigned long long>(c.b),
				static_cast<unsigned long long>(c.c), static_cast<unsigned long long>(c.d));
		}

		for (u32 i = 0; i < draws; ++i)
		{
			log_fault_draw_line(m_fault_draws[failed_slot][(m_fault_draw_count[failed_slot] - draws + i) % fault_draw_capacity]);
		}
	}

	void command_recorder::dump_fault_witness_for_value(u64 value) const
	{
		if (!probe::at_least(2) || !value)
		{
			return;
		}

		std::lock_guard lock(m_fault_lock);

		bool printed = false;

		for (u32 slot = 0; slot < frame_slot_count; ++slot)
		{
			const u32 commands = std::min<u32>(m_fault_command_count[slot], fault_command_capacity);

			for (u32 i = 0; i < commands; ++i)
			{
				const fault_command& c = m_fault_commands[slot][(m_fault_command_count[slot] - commands + i) % fault_command_capacity];

				if (c.submit_value != value)
				{
					continue;
				}

				if (!printed)
				{
					rsx_log.error("Metal 4: %s recorder work encoded into submit %llu:", m_debug_name, static_cast<unsigned long long>(value));
					printed = true;
				}

				rsx_log.error("  cmd %llu: slot %u buffer %u kind %u submit %llu a 0x%llx b 0x%llx c 0x%llx d 0x%llx",
					static_cast<unsigned long long>(c.serial), c.slot, c.buffer, c.kind,
					static_cast<unsigned long long>(c.submit_value),
					static_cast<unsigned long long>(c.a), static_cast<unsigned long long>(c.b),
					static_cast<unsigned long long>(c.c), static_cast<unsigned long long>(c.d));
			}

			const u32 draws = std::min<u32>(m_fault_draw_count[slot], fault_draw_capacity);

			for (u32 i = 0; i < draws; ++i)
			{
				const fault_draw& d = m_fault_draws[slot][(m_fault_draw_count[slot] - draws + i) % fault_draw_capacity];

				if (d.submit_value != value)
				{
					continue;
				}

				if (!printed)
				{
					rsx_log.error("Metal 4: %s recorder work encoded into submit %llu:", m_debug_name, static_cast<unsigned long long>(value));
					printed = true;
				}

				log_fault_draw_line(d);
			}
		}

		if (!printed)
		{
			rsx_log.error("Metal 4: %s recorder has no retained work for submit %llu (the draw ring wrapped)",
				m_debug_name, static_cast<unsigned long long>(value));
		}
	}

	void command_recorder::dump_recent_submits(const char* why) const
	{
		if (!probe::at_least(2))
		{
			return;
		}

		const u64 signaled = m_completion_event ? m_completion_event->signaledValue() : 0;
		const u32 cursor = m_recent_submit_cursor.load(std::memory_order_acquire);
		const u64 now_ns = static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
			std::chrono::steady_clock::now().time_since_epoch()).count());

		rsx_log.error("Metal 4: %s recorder submit history (%s): last commit %llu, gpu signalled %llu",
			m_debug_name, why, static_cast<unsigned long long>(m_completion_sequence),
			static_cast<unsigned long long>(signaled));

		u32 pending = 0;

		for (u32 i = 0; i < recent_submit_count; ++i)
		{
			const recent_submit& r = m_recent_submits[(cursor + i) % recent_submit_count];
			const u64 value = r.value.load(std::memory_order_acquire);

			if (!value)
			{
				continue;
			}

			const u64 submitted = r.submitted_ns.load(std::memory_order_relaxed);
			const f64 age_ms = (submitted && now_ns >= submitted) ? static_cast<f64>(now_ns - submitted) * 1e-6 : 0.0;
			const bool done = value <= signaled;
			const bool failed = r.failed.load(std::memory_order_relaxed) != 0;

			if (!done)
			{
				++pending;
			}

			const char* const what = r.what.load(std::memory_order_relaxed);
			MTL::SharedEvent* const wait_event = r.wait_event.load(std::memory_order_relaxed);
			const u64 wait_now = wait_event ? wait_event->signaledValue() : 0;
			const char* const state = failed ? "FAILED " : (done ? "done   " : "PENDING");

			rsx_log.error("  submit %llu (%s) %s age %8.1f ms: slot %u buffer %u stamps %u labels %u upload %llu/%llu "
				"draws %u interp %u heaviest id %u vtx %u inst %u span %u vp %u fp %u "
				"wait %llu issue/commit/now %llu/%llu/%llu dw %u drw %llu dwi %llu gpu %.3f..%.3f",
				static_cast<unsigned long long>(value), what ? what : "?", state,
				age_ms, r.index.load(std::memory_order_relaxed), r.buffer.load(std::memory_order_relaxed),
				r.stamps.load(std::memory_order_relaxed), r.labels.load(std::memory_order_relaxed),
				static_cast<unsigned long long>(r.upload.load(std::memory_order_relaxed)),
				static_cast<unsigned long long>(r.capacity.load(std::memory_order_relaxed)),
				r.draws.load(std::memory_order_relaxed), r.interpreter_draws.load(std::memory_order_relaxed),
				r.heaviest_draw.load(std::memory_order_relaxed), r.heaviest_vertices.load(std::memory_order_relaxed),
				r.heaviest_instances.load(std::memory_order_relaxed), r.heaviest_span.load(std::memory_order_relaxed),
				r.heaviest_vp.load(std::memory_order_relaxed), r.heaviest_fp.load(std::memory_order_relaxed),
				static_cast<unsigned long long>(r.wait_value.load(std::memory_order_relaxed)),
				static_cast<unsigned long long>(r.wait_signaled_issue.load(std::memory_order_relaxed)),
				static_cast<unsigned long long>(r.wait_signaled_commit.load(std::memory_order_relaxed)),
				static_cast<unsigned long long>(wait_now),
				r.drawable_wait.load(std::memory_order_relaxed),
				static_cast<unsigned long long>(r.drawable.load(std::memory_order_relaxed)),
				static_cast<unsigned long long>(r.drawable_id.load(std::memory_order_relaxed)),
				r.gpu_start.load(std::memory_order_relaxed), r.gpu_end.load(std::memory_order_relaxed));
		}

		rsx_log.error("Metal 4: %s recorder: %u submit(s) pending above signalled %llu",
			m_debug_name, pending, static_cast<unsigned long long>(signaled));
	}

	void command_recorder::dump_peer_witnesses(const char* why, u64 waited_value)
	{
		if (!probe::at_least(2))
		{
			return;
		}

		std::lock_guard lock(g_recorder_registry_lock);

		for (command_recorder* peer : g_recorder_registry)
		{
			if (!peer || peer == this)
			{
				continue;
			}

			// Only the peer's pending submits and their encoded work are printed.
			// Its live frame cursor belongs to its own thread, so its
			// `dump_hang_witness` (which names the open slot) is not called here.
			rsx_log.error("Metal 4: peer %s recorder witness (reported by %s: %s)",
				peer->m_debug_name, m_debug_name, why);

			peer->dump_recent_submits(why);

			const u64 signaled = peer->m_completion_event ? peer->m_completion_event->signaledValue() : 0;
			const u32 cursor = peer->m_recent_submit_cursor.load(std::memory_order_acquire);

			for (u32 i = 0; i < recent_submit_count; ++i)
			{
				const u64 value = peer->m_recent_submits[(cursor + i) % recent_submit_count].value.load(std::memory_order_acquire);

				if (value && value > signaled)
				{
					peer->dump_fault_witness_for_value(value);
				}
			}

			// The failed commit's wait target is dumped even when the peer's event has
			// since passed it.  Teardown can signal a dead queue's event, so the
			// post-error "signalled" value must not suppress the only work that can
			// explain the wait.
			if (waited_value)
			{
				peer->dump_fault_witness_for_value(waited_value);
			}

			// The peer's own wait/boundary dump is now redundant.
			peer->m_hang_dumped.store(true, std::memory_order_release);
		}
	}

	void command_recorder::dump_hang_witness(const char* why)
	{
		if (!probe::at_least(2))
		{
			return;
		}

		if (m_hang_dumped.exchange(true, std::memory_order_acq_rel))
		{
			return;
		}

		const u64 signaled = m_completion_event ? m_completion_event->signaledValue() : 0;
		const frame_slot& slot = m_slots[m_slot];

		rsx_log.error("Metal 4: %s recorder hang witness (%s): current slot %u, open buffer %u, open %u",
			m_debug_name, why, m_slot, slot.buffer_index ? slot.buffer_index - 1 : 0, slot.buffer_open ? 1u : 0u);

		dump_fault_witness(m_slot);
		dump_recent_submits(why);

		// The pending commits are the only candidates for the hang; print the work
		// encoded into each of them.
		const u32 cursor = m_recent_submit_cursor.load(std::memory_order_acquire);

		for (u32 i = 0; i < recent_submit_count; ++i)
		{
			const u64 value = m_recent_submits[(cursor + i) % recent_submit_count].value.load(std::memory_order_acquire);

			if (value && value > signaled)
			{
				dump_fault_witness_for_value(value);
			}
		}
	}
	// EXCISE-END fault-witness-impl

	// EXCISE-BEGIN encoder-watch-impl allow-control-flow: the watch returns before the encoder operation
	// TODO(excise): level 1; see watch_encoder().
	void command_recorder::watch_encoder(MTL4::CommandEncoder* encoder, u64 draw)
	{
		if (!probe::at_least(1))
		{
			return;
		}

		m_watched_encoder = encoder;
		m_watched_draw = draw;
		m_watch_depth = 0;
	}

	void command_recorder::dump_stack(const char* why, void* const* frames, u32 count) const
	{
		rsx_log.error("Metal 4: %s: %u frame(s), innermost first", why, count);

		for (u32 index = 0; index < count; ++index)
		{
			Dl_info info{};
			dladdr(frames[index], &info);

			rsx_log.error("  #%u pc %p base %p image %s", index, frames[index],
				info.dli_fbase, info.dli_fname ? info.dli_fname : "?");
		}
	}
	// EXCISE-END encoder-watch-impl

	// Drop the Metal objects of one slot.  A committed command buffer and its
	// allocator are retained by the queue until their work completes, so releasing
	// this reference is safe even when the commit never reported back; resetting
	// the allocator is not.
	void command_recorder::release_slot(frame_slot& slot)
	{
		if (slot.upload_buffer)
		{
			m_resources->defer_release(slot.upload_buffer);
			slot.upload_buffer = nullptr;
			slot.upload_capacity = 0;
			slot.upload_offset = 0;
			slot.frame_upload_bytes = 0;
		}

		// A slot abandoned with live spill or transient chunks must not leak
		// them; every one is retired on the timeline like the ring.
		for (MTL::Buffer* transient : slot.transient_uploads)
		{
			m_resources->defer_release(transient);
		}

		slot.transient_uploads.clear();

		if (slot.spill_refusals > 1)
		{
			rsx_log.warning("Metal 4: slot refused %u uploads past the spill budget last cycle", slot.spill_refusals);
		}
		slot.spill_refusals = 0;

		if (slot.spill_buffer)
		{
			m_resources->defer_release(slot.spill_buffer);
			slot.spill_buffer = nullptr;
			slot.spill_capacity = 0;
			slot.spill_offset = 0;
			slot.spill_total = 0;
		}

		// EXCISE-BEGIN encoder-provenance-release-slot
		note_encoder_event(encoder_event::release_slot, m_encoder, __builtin_return_address(0));
		// EXCISE-END encoder-provenance-release-slot

		// The slot is being abandoned or rebuilt, so its label addresses no longer
		// describe anything the GPU can still write.
		slot.labels.clear();

		if (slot.interpreter_fragment_table)
		{
			slot.interpreter_fragment_table->release();
			slot.interpreter_fragment_table = nullptr;
		}

		if (slot.blit_table)
		{
			slot.blit_table->release();
			slot.blit_table = nullptr;
		}

		if (slot.interpreter_vertex_table)
		{
			slot.interpreter_vertex_table->release();
			slot.interpreter_vertex_table = nullptr;
		}

		if (slot.fragment_table)
		{
			slot.fragment_table->release();
			slot.fragment_table = nullptr;
		}

		if (slot.vertex_table)
		{
			slot.vertex_table->release();
			slot.vertex_table = nullptr;
		}

		for (MTL4::CommandBuffer*& buffer : slot.buffers)
		{
			if (buffer)
			{
				buffer->release();
				buffer = nullptr;
			}
		}

		slot.buffer_index = 0;
		slot.buffer_open = false;
		slot.committed_label_count = 0;

		if (slot.allocator)
		{
			slot.allocator->release();
			slot.allocator = nullptr;
		}
	}

	// Build the Metal objects of one slot.  The slots are built here and rebuilt
	// when a commit never reports its feedback.
	bool command_recorder::allocate_slot(frame_slot& slot)
	{
		release_slot(slot);

		// The slot now holds fresh table objects, so every writer that caches what
		// it wrote must start over (see table_generation()).
		++m_table_generation;

		MTL4::ArgumentTableDescriptor* descriptor = MTL4::ArgumentTableDescriptor::alloc()->init();
		descriptor->setMaxBufferBindCount(argument_buffer_count);
		descriptor->setMaxTextureBindCount(argument_texture_count);
		descriptor->setMaxSamplerStateBindCount(argument_sampler_count);
		// An unbound slot reads a deterministic null.
		descriptor->setInitializeBindings(true);

		slot.allocator = m_device->newCommandAllocator();
		slot.vertex_table = m_device->newArgumentTable(descriptor, nullptr);
		slot.fragment_table = m_device->newArgumentTable(descriptor, nullptr);
		slot.interpreter_vertex_table = m_device->newArgumentTable(descriptor, nullptr);
		slot.interpreter_fragment_table = m_device->newArgumentTable(descriptor, nullptr);
		slot.blit_table = m_device->newArgumentTable(descriptor, nullptr);

		descriptor->release();

		if (!slot.allocator || !slot.vertex_table || !slot.fragment_table ||
			!slot.interpreter_vertex_table || !slot.interpreter_fragment_table || !slot.blit_table)
		{
			// Hand the partial slot back so on_shutdown releases exactly what was
			// created.  The caller turns this into a failed init.
			release_slot(slot);
			return false;
		}

		// EXCISE-BEGIN encoder-provenance-allocate-slot
		note_encoder_event(encoder_event::allocate_slot, nullptr, __builtin_return_address(0));
		// EXCISE-END encoder-provenance-allocate-slot
		return true;
	}

	bool command_recorder::slot_idle(const frame_slot& slot) const
	{
		return !slot.completion_value || !m_completion_event ||
			slot.completion_value <= m_completion_event->signaledValue();
	}

	command_recorder::commit_record& command_recorder::open_record()
	{
		const u64 completion = m_completion_sequence + 1;

		if (m_commit_records.empty() || m_commit_records.back().completion != completion)
		{
			prune_records();
			m_commit_records.push_back(commit_record{ completion, {}, {} });
		}

		return m_commit_records.back();
	}

	void command_recorder::prune_records()
	{
		// A record may go once its commit is known to have run and its feedback
		// has been processed.  The event alone does not prove either after a
		// drop: a later commit can signal past an earlier failure, so the
		// failure's record must stay until it has been classified.
		const u64 signaled = signaled_value();
		const u64 pin = m_unconsumed_drops.empty() ? ~0ull : m_unconsumed_drops.front();

		while (!m_commit_records.empty() &&
			m_commit_records.front().confirmed &&
			m_commit_records.front().completion <= signaled &&
			m_commit_records.front().completion < pin)
		{
			m_record_horizon = m_commit_records.front().completion + 1;
			m_commit_records.pop_front();
		}
	}

	void command_recorder::confirm_record(u64 completion)
	{
		if (!completion)
		{
			return;
		}

		// Feedback is normally delivered in commit order, so the record it names
		// is the oldest one.  Fall back to a scan only for the out-of-order case.
		if (!m_commit_records.empty() && m_commit_records.front().completion == completion)
		{
			m_commit_records.front().confirmed = true;
		}
		else
		{
			const auto found = std::find_if(m_commit_records.begin(), m_commit_records.end(),
				[&](const commit_record& record) { return record.completion == completion; });

			if (found != m_commit_records.end())
			{
				found->confirmed = true;
			}
		}

		// A later commit than this one cannot be confirmed before it, so a
		// confirmed record lets the front of the queue go.
		prune_records();
	}

	void command_recorder::confirm_through(u64 completion)
	{
		if (!completion)
		{
			return;
		}

		for (commit_record& record : m_commit_records)
		{
			if (record.completion > completion)
			{
				break;
			}

			record.confirmed = true;
		}

		prune_records();
	}

	bool command_recorder::confirmation_reached(u64 value) const
	{
		if (!value)
		{
			return true;
		}

		for (const commit_record& record : m_commit_records)
		{
			if (record.completion > value)
			{
				break;
			}

			if (!record.confirmed)
			{
				return false;
			}
		}

		// Every record below the horizon was confirmed when it was pruned, so a
		// value that the horizon has passed needs no further proof.
		return true;
	}

	bool command_recorder::await_confirmation(u64 value, const char* what)
	{
		if (confirmation_reached(value))
		{
			return true;
		}

		// The completion signal and the feedback record are delivered by
		// different paths, so the signal can win by a scheduling delay.  Poll the
		// ring briefly instead of adding a lock and a wake-up to the dispatch
		// thread's producer side.  A record that has not arrived after two
		// seconds means the feedback path itself is stuck; the caller must not
		// trust the result.
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);

		for (u32 spin = 0;; ++spin)
		{
			drain_feedback();

			if (confirmation_reached(value))
			{
				return true;
			}

			if (device_lost() || Emu.IsStopped())
			{
				return false;
			}

			const auto now = std::chrono::steady_clock::now();

			if (now >= deadline)
			{
				rsx_log.error("Metal 4: %s never saw the feedback for completion %llu; the result is not trusted",
					what, static_cast<unsigned long long>(value));
				return false;
			}

			if (spin < 64)
			{
				std::this_thread::yield();
			}
			else
			{
				std::this_thread::sleep_for(std::chrono::milliseconds(1));
			}
		}
	}

	void command_recorder::note_surface_write(const utils::address_range32& range)
	{
		if (!range.valid())
		{
			return;
		}

		auto& writes = open_record().writes;

		// One pass can open on the same surface repeatedly within a commit.
		for (const utils::address_range32& known : writes)
		{
			if (known.start == range.start && known.end == range.end)
			{
				return;
			}
		}

		writes.push_back(range);
	}

	std::optional<std::vector<utils::address_range32>> command_recorder::take_hang_invalidations()
	{
		const u64 earliest = m_unconsumed_drops.empty() ? 0 : m_unconsumed_drops.front();
		auto out = ranges_to_invalidate(m_commit_records, m_record_horizon, earliest);
		m_unconsumed_drops.clear();
		prune_records();
		return out;
	}

	void command_recorder::note_dropped(u64 completion)
	{
		if (!completion)
		{
			return;
		}

		const auto at = std::lower_bound(m_unconsumed_drops.begin(), m_unconsumed_drops.end(), completion);

		if (at == m_unconsumed_drops.end() || *at != completion)
		{
			m_unconsumed_drops.insert(at, completion);
		}

		m_drop_history.push_back(completion);

		if (m_drop_history.size() > drop_history_capacity)
		{
			m_drop_history.pop_front();
		}

		// A dropped commit owes its labels whether the GPU faulted or ran it
		// without the edge it waited for.  The replay is idempotent and skips an
		// address a later commit or the staged batch already owns, so it is safe
		// even when the unsynchronised commit happened to publish the word.
		replay_dropped_labels(completion);
	}

	void command_recorder::replay_dropped_labels(u64 completion)
	{
		const auto found = std::find_if(m_commit_records.begin(), m_commit_records.end(),
			[&](const commit_record& record) { return record.completion == completion; });

		if (found == m_commit_records.end() || found->labels.empty())
		{
			return;
		}

		const auto replay = labels_to_replay(m_commit_records, completion,
			std::span<const u32>(m_pending_labels.begin(), m_pending_count));

		for (const auto& [address, word] : replay)
		{
			// The dropped commit was the only writer, and nothing on the GPU is
			// left to order this behind.  The super pointer bypasses the page
			// protection, as the GPU's own write would.  A label outside the
			// guest window has no super pointer to write through; it would have
			// faulted on the GPU too, so it is skipped rather than dereferenced.
			u8* const target = vm::get_super_ptr<u8>(address);

			if (!target)
			{
				continue;
			}

			std::atomic_ref<u32>(*reinterpret_cast<u32*>(target)).store(word, std::memory_order_release);
		}

		found->labels.clear();

		if (!replay.empty())
		{
			rsx_log.error("Metal 4: replayed %u label write(s) of the dropped commit %llu on the CPU",
				static_cast<u32>(replay.size()), static_cast<unsigned long long>(completion));
		}
	}

	bool command_recorder::dropped(u64 value) const
	{
		return value && std::find(m_drop_history.begin(), m_drop_history.end(), value) != m_drop_history.end();
	}

	bool command_recorder::any_dropped_in(u64 first, u64 last) const
	{
		return std::any_of(m_drop_history.begin(), m_drop_history.end(),
			[&](u64 value) { return value >= first && value <= last; });
	}

	bool command_recorder::await_value(u64 value, const char* what, u32 timeout_seconds, u32 max_timeouts, wait_purpose purpose)
	{
#ifndef NDEBUG
		// The event must never move backwards on this thread: a CPU advance
		// racing the GPU's own signal used to lose the later signal.  Track
		// the highest value this thread has observed per recorder.
		thread_local std::unordered_map<const command_recorder*, u64> seen_signaled;
		const auto observe_signaled = [&](u64 v)
		{
			u64& seen = seen_signaled[this];
			ensure(v >= seen, "Metal 4: completion event moved backwards");
			seen = v;
			return v;
		};
#else
		const auto observe_signaled = [](u64 v) { return v; };
#endif

		if (!value || !m_completion_event || observe_signaled(static_cast<u64>(m_completion_event->signaledValue())) >= value)
		{
			return true;
		}

		// A lost device will never signal again, so the wait reports the
		// failure at once instead of spending the timeout on a value the timeline
		// cannot reach.  The caller already reports the loss.
		if (device_lost())
		{
			return false;
		}

		// The wait is bounded per slice, because a signal that never arrives must
		// not stop the RSX thread.  The policy -- loss check, deadline, and the
		// sliced event wait -- is the shared timeline's, so there is one place to
		// reason about it and the same rules serve every caller.
		// The only place the RSX thread waits on the GPU, so the wait count and
		// the time spent here are the submission cost a profile should show.
		stats& counters = stats::get();
		counters.gpu_waits.fetch_add(1, std::memory_order_relaxed);
		const auto wait_start = std::chrono::steady_clock::now();

		std::function<bool()> stopped = stop_predicate_for(purpose);

		const wait_backend backend
		{
			[this, &observe_signaled] { return observe_signaled(static_cast<u64>(m_completion_event->signaledValue())); },
			[this](u64 target, u64 timeout_ms) { m_completion_event->waitUntilSignaledValue(target, timeout_ms); },
			[this] { return m_lost && m_lost->load(std::memory_order_acquire); },
			std::move(stopped),
			[] { return std::chrono::steady_clock::now(); },
			// A fault that arrives while this thread waits is processed here,
			// between the two-millisecond slices, so the loss it latches ends the
			// wait instead of the timeout doing it.
			[this] { drain_feedback(); },
		};

		// A timeout is a late commit, not a dead device.  Keep waiting, report
		// it as a long wait, and escalate the warning at 10, 30 and 60 seconds.
		// Only a lost device or a stopping emulator ends the wait.
		constexpr u32 escalation_seconds[] = { 10, 30, 60 };
		u32 escalations = 0;
		u32 timeouts = 0;

		for (;;)
		{
			// A failed commit may never signal its value; its feedback is what
			// advances the event and records the drop.  Draining here keeps a
			// wait from running to the timeout for a value the GPU cannot reach,
			// and lets a label or read-back drop be replayed while it waits.
			drain_feedback();

			switch (wait_for_value(backend, value, timeout_seconds))
			{
			case wait_status::signaled:
				break;
			case wait_status::lost:
			{
				// The present queue or the driver can declare the loss while this
				// recorder is the one holding the scene work.  A dead timeline will
				// never signal, so stop the doomed wait.  This is production behaviour,
				// not diagnostics: a release build must not wait the full timeout for a
				// value that can never arrive.
				rsx_log.error("Metal 4: %s wait stopped at value %llu (event %llu): the device is lost",
					what, static_cast<unsigned long long>(value),
					static_cast<unsigned long long>(m_completion_event->signaledValue()));
				// EXCISE-BEGIN fault-witness-wait-dump
				dump_hang_witness(what);
				// EXCISE-END fault-witness-wait-dump
				return false;
			}
			case wait_status::stopped:
			{
				// The emulator is stopping: end the wait like a loss for control
				// flow, but no device loss was declared and none is reported.
				return false;
			}
			case wait_status::timeout:
			{
				counters.long_waits.fetch_add(1, std::memory_order_relaxed);
				++timeouts;

				const f64 elapsed = std::chrono::duration<f64>(std::chrono::steady_clock::now() - wait_start).count();
				const u32 limit = static_cast<u32>(std::min<f64>(elapsed, 3600.0));

				while (escalations < std::size(escalation_seconds) && limit >= escalation_seconds[escalations])
				{
					rsx_log.warning("Metal 4: %s has waited %u s for completion value %llu (event %llu); still waiting",
						what, escalation_seconds[escalations], static_cast<unsigned long long>(value),
						static_cast<unsigned long long>(m_completion_event->signaledValue()));
					++escalations;
				}

				// A stopping emulator ends the re-wait too, without a loss report.
				if (purpose == wait_purpose::frame && Emu.IsStopped())
				{
					return false;
				}

				if (max_timeouts && timeouts >= max_timeouts)
				{
					rsx_log.error("Metal 4: %s waited %u s for completion value %llu, the event is at %llu",
						what, std::max<u32>(timeout_seconds, 1u) * timeouts, value, m_completion_event->signaledValue());
					// EXCISE-BEGIN fault-witness-wait-timeout
					dump_hang_witness(what);
					// EXCISE-END fault-witness-wait-timeout
					return false;
				}

				continue;
			}
			}

			break;
		}

		counters.wait_microseconds.fetch_add(static_cast<u64>(std::chrono::duration_cast<std::chrono::microseconds>(
			std::chrono::steady_clock::now() - wait_start).count()), std::memory_order_relaxed);
		return true;
	}

	bool command_recorder::await_slot(const frame_slot& slot, const char* what)
	{
		return await_value(slot.completion_value, what);
	}

	bool command_recorder::wait_idle()
	{
		// TODO(excise): level 1; block timer.
		MTL_PERF_SCOPE(1, "recorder/wait idle");

		u64 target = 0;

		for (const frame_slot& slot : m_slots)
		{
			target = std::max(target, slot.completion_value);
		}

		return await_value(target, "wait idle");
	}

	command_recorder::~command_recorder()
	{
		// The loss branch of shutdown skips command_recorder::shutdown(), and a
		// present feedback block can arrive seconds later.  Null the recorder under
		// the same lock the handler takes, so a late block skips it instead of
		// dereferencing freed memory.  A handler that is already running holds the
		// lock, so this waits for it to finish, which is bounded by one callback.
		if (m_feedback)
		{
			std::lock_guard lock(m_feedback->lock);
			m_feedback->recorder = nullptr;
			m_feedback.reset();
		}

		// EXCISE-BEGIN fault-witness-dtor-unregister
		// A recorder that is destroyed outside shutdown (the device-lost path
		// leaves the present side to its owner) must leave the peer registry, or
		// a later loss dumps a freed recorder.
		unregister_recorder(this);
		// EXCISE-END fault-witness-dtor-unregister
	}

	bool command_recorder::shutdown(u32 timeout_seconds)
	{
#ifndef NDEBUG
		// The present recorder is drained by the present thread while it runs;
		// teardown drains it from the thread that calls shutdown().  That
		// handoff is legal only because the present thread was joined first
		// (present_drain() precedes this call), so reseat the drain owner.
		m_feedback_owner = std::this_thread::get_id();
#endif

		// EXCISE-BEGIN fault-witness-peer-unregister
		// Remove the recorder before any Metal object can be released: a peer that
		// reports a loss while this one shuts down must not read the event below.
		unregister_recorder(this);
		// EXCISE-END fault-witness-peer-unregister

		// Drain the ring before the objects go away.  The wait is
		// bounded: a commit whose signal never arrives must not hold the shutdown
		// for ever, because the window close that owns this call would never return.
		// Unlike a renderer wait, this one may give up after the deadline.
		u64 target = 0;

		for (const frame_slot& slot : m_slots)
		{
			target = std::max(target, slot.completion_value);
		}

		const u32 drain_seconds = std::max<u32>(timeout_seconds, 1);
		const bool idle = await_value(target, "shutdown", drain_seconds, 1, wait_purpose::teardown);

		if (!idle)
		{
			u32 in_flight = 0;

			for (const frame_slot& slot : m_slots)
			{
				in_flight += slot_idle(slot) ? 0u : 1u;
			}

			rsx_log.error("Metal 4: the frame ring did not drain in %u s, %u slot(s) still in flight; their objects are leaked rather than released",
				drain_seconds, in_flight);
		}

		// Releasing a slot whose GPU work is unfinished frees memory the queue may
		// still read.  The process is closing, so leaking
		// the objects is the safe choice.
		if (idle)
		{
			for (frame_slot& slot : m_slots)
			{
				release_slot(slot);
			}

			// Objects a replaced queue may still have named, retired by
			// adopt_queue; the recorder is drained, so they can finally go.
			for (MTL::Buffer* buffer : m_graveyard_buffers)
			{
				buffer->release();
			}

			m_graveyard_buffers.clear();

			for (NS::Object* object : m_graveyard_retained)
			{
				object->release();
			}

			m_graveyard_retained.clear();

			// The staging buffer is read by the GPU, so it goes with the slots.
			if (m_label_staging)
			{
				m_resources->defer_release(m_label_staging);
				m_label_staging = nullptr;
			}

			if (m_resolve_params)
			{
				m_resources->defer_release(m_resolve_params);
				m_resolve_params = nullptr;
			}

			// The queue would signal a released event on a late commit.
			if (m_completion_event)
			{
				// The surface store and the release queue must stop reading the
				// timeline before the event is released.
				m_resources->set_rsx_event(nullptr);
				m_completion_event->release();
				m_completion_event = nullptr;
			}
		}

		if (m_bswap16)
		{
			m_bswap16->release();
			m_bswap16 = nullptr;
		}

		if (m_bswap32)
		{
			m_bswap32->release();
			m_bswap32 = nullptr;
		}

		for (MTL::ComputePipelineState** state : { &m_swap_16, &m_index_convert })
		{
			if (*state)
			{
				(*state)->release();
				*state = nullptr;
			}
		}

		if (m_swap_library)
		{
			m_swap_library->release();
			m_swap_library = nullptr;
		}

		if (m_depth_to_pack)
		{
			m_depth_to_pack->release();
			m_depth_to_pack = nullptr;
		}

		if (m_pack_to_depth)
		{
			m_pack_to_depth->release();
			m_pack_to_depth = nullptr;
		}

		if (m_convert_library)
		{
			m_convert_library->release();
			m_convert_library = nullptr;
		}

		for (auto& [key, state] : m_resolve_pipelines)
		{
			if (state)
			{
				state->release();
			}
		}

		m_resolve_pipelines.clear();

		if (m_resolve_color_state)
		{
			m_resolve_color_state->release();
			m_resolve_color_state = nullptr;
		}

		if (m_present_average_state)
		{
			m_present_average_state->release();
			m_present_average_state = nullptr;
		}

		if (m_resolve_depth_state)
		{
			m_resolve_depth_state->release();
			m_resolve_depth_state = nullptr;
		}

		if (m_resolve_library)
		{
			m_resolve_library->release();
			m_resolve_library = nullptr;
		}

		// Feedback blocks can arrive after this point.  Wait for the ones already
		// running, then null the recorder so a late block skips it instead of
		// dereferencing freed state.
		if (m_feedback)
		{
			const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(recorder_feedback_timeout);
			u32 spins = 0;

			while (m_feedback->in_flight.load(std::memory_order_acquire))
			{
				if (++spins < 256)
				{
					utils::pause();
					continue;
				}

				if (std::chrono::steady_clock::now() >= deadline)
				{
					rsx_log.error("Metal 4: commit feedback blocks did not drain; the recorder stays reachable");
					break;
				}

				std::this_thread::sleep_for(std::chrono::microseconds(50));
			}

			std::lock_guard lock(m_feedback->lock);
			m_feedback->recorder = nullptr;
			m_feedback.reset();
		}

		m_device = nullptr;
		m_queue = nullptr;
		m_compiler = nullptr;
		m_resources = nullptr;
		m_lost = nullptr;
		m_lifecycle = nullptr;
		return idle;
	}

	bool command_recorder::begin_frame()
	{
		// TODO(excise): level 1; block timer.
		MTL_PERF_SCOPE(1, "recorder/begin frame");
		// Act on any feedback that arrived since the last drain before the
		// slot test, so a failed commit is classed as such here and the frame ring
		// stops on the thread that owns it.
		drain_feedback();
		frame_slot& slot = m_slots[m_slot];

		// The slot returns only after its last commit.  The wait is
		// bounded, because a feedback that never arrives must not stop the RSX
		// thread ( bounds the same wait with
		// FRAME_PRESENT_TIMEOUT).
		bool reported = true;
		{
			// TODO(excise): level 1; block timer.
			MTL_PERF_SCOPE(1, "recorder/begin frame/wait feedback");

			if (!slot_idle(slot))
			{
				// TODO(excise): level 4; deep-probe line.
				MTL_NOTE(4, "Metal 4: slot %u is in flight, begin_frame waits for its completion", m_slot);
				reported = await_slot(slot, "begin frame");
			}
		}

		if (!reported)
		{
			// A slot whose commit never reported is not recycled.  Its
			// allocator, the command buffers it handed out and every ring they read
			// may still be in use, so resetting or freeing them is undefined.  The
			// only safe action is to stop recording and report the loss; the core
			// then stops issuing draws.
			// EXCISE-BEGIN fault-witness-begin-frame
			dump_hang_witness("begin frame slot wait");
			// EXCISE-END fault-witness-begin-frame
			mark_device_lost("a frame slot did not complete", 0, loss_source::cpu_timeout);
			return false;
		}

		// The frame clock must observe the completion before it is advanced to the
		// new frame: the surface reuse test needs the value the GPU has reached,
		// not the one the slot is about to record.
		const u64 signaled = m_completion_event ? m_completion_event->signaledValue() : 0;
		// A frame boundary retires every resource, so the segment's store
		// elisions do not carry across it.
		m_pass_graph.begin_segment();
		m_resources->on_commit_complete(signaled);
		m_resources->on_frame_begin(m_slot);

		// Retire what the timeline has already passed, and stamp later releases
		// with the value this frame's next commit will signal.
		m_resources->collect_releases(signaled);

		// EXCISE-BEGIN submit-watchdog-begin-frame
		// Attribute a hang even when the RSX thread does not reach another commit.
		check_submit_watchdog();
		// EXCISE-END submit-watchdog-begin-frame

		m_resources->set_open_commit_value(m_completion_sequence + 1);

		// Every heap in the empty list got there through a release that the
		// timeline already passed (or through a release recorded before the first
		// commit), so it is safe to reclaim now.  Waiting for the whole ring to go
		// idle left the list uncollected for most of a session.
		{
			// TODO(excise): level 1; block timer.
			MTL_PERF_SCOPE(1, "recorder/begin frame/gc");

			m_resources->garbage_collect();
		}

		{
			// TODO(excise): level 1; block timer.
			MTL_PERF_SCOPE(1, "recorder/begin frame/allocator");

			// Every command buffer of the slot has completed, so the allocator can
			// be reset and its buffers reused.  A slot is recycled once per frame;
			// a mid-frame commit reuses the allocator without this reset.
			if (!recycle_slot("begin frame"))
			{
				return false;
			}

			if (!next_buffer())
			{
				return false;
			}

			m_pending_count = 0;
			m_encoder = nullptr;
			++m_encoder_generation;
			m_compute_encoder = nullptr;
			// EXCISE-BEGIN encoder-provenance-begin-frame
			note_encoder_event(encoder_event::begin_frame, nullptr, __builtin_return_address(0));
			// EXCISE-END encoder-provenance-begin-frame
		}

#if MTL_PERF_ENABLED
		u32 in_flight = 0;

		for (const frame_slot& other : m_slots)
		{
			in_flight += slot_idle(other) ? 0u : 1u;
		}

		// TODO(excise): level 1; instantaneous value.
		MTL_PERF_GAUGE(1, "recorder/ring in flight", in_flight);
#endif // MTL_PERF_ENABLED

		return true;
	}

	void command_recorder::wait_for_event(MTL::Event* event, u64 value)
	{
		if (!m_queue || !event || !value)
		{
			return;
		}

		// EXCISE-BEGIN fault-witness-wait-target
		// TODO(excise): level 2; the value a timeout names.  The present queue waits
		// on the RSX recorder's event; if that commit times out, this is the value
		// the RSX queue never reached.  The next commit records both when the wait
		// was issued and when that commit was made, so a later witness can tell
		// "already satisfied at hand-over" from "never reached".
		auto* const shared_event = static_cast<MTL::SharedEvent*>(event);
		m_last_wait_value.store(value, std::memory_order_relaxed);
		m_pending_wait_event.store(shared_event, std::memory_order_relaxed);
		m_pending_wait_value.store(value, std::memory_order_relaxed);
		m_pending_wait_signaled.store(shared_event->signaledValue(), std::memory_order_relaxed);
		// EXCISE-END fault-witness-wait-target
		m_queue->wait(event, value);
	}

	void command_recorder::retain_pipeline(NS::Object* pipeline)
	{
		if (!pipeline)
		{
			return;
		}

		frame_slot& slot = m_slots[m_slot];

		if (slot.last_retained == pipeline)
		{
			return;
		}

		pipeline->retain();
		slot.retained_pipelines.push_back(pipeline);
		slot.last_retained = pipeline;
	}

	void command_recorder::advance_completion(u64 value)
	{
		if (!m_completion_event || !value)
		{
			return;
		}

		// The event is monotone and shared with the present queue's waits, so only
		// a forward step is legal and only a dropped commit needs one.
		if (m_completion_event->signaledValue() < value)
		{
			m_completion_event->setSignaledValue(value);

			// The read and the set are not atomic against the GPU's own signal of
			// a later commit, and the setter is not a max: a signal that landed in
			// between is lost.  Have the queue signal its committed high-water
			// mark again; it runs after everything already committed, so it can
			// only move the event forward.
			if (m_queue && m_completion_sequence > value)
			{
				m_queue->signalEvent(m_completion_event, m_completion_sequence);
			}
		}
	}

	void command_recorder::adopt_queue(MTL4::CommandQueue* queue)
	{
		if (!queue || queue == m_queue)
		{
			return;
		}

		// The slots are about to be reset for the new queue, but the old one
		// may still be running their last commits: resetting the upload
		// offsets would hand the GPU's buffers back for reuse underneath it.
		// Wait, bounded, for the last committed value first.  A lost device
		// (a removed or revoked queue latches the loss, and recovery is never
		// entered for one) cannot signal, so the wait is skipped then.
		bool old_work_done = true;

		if (m_completion_event && !device_lost())
		{
			const u64 last = last_committed_value();

			if (last)
			{
				const wait_backend backend
				{
					[this] { return static_cast<u64>(m_completion_event->signaledValue()); },
					[this](u64 target, u64 timeout_ms) { m_completion_event->waitUntilSignaledValue(target, timeout_ms); },
					[this] { return device_lost(); },
					[] { return Emu.IsStopped(); },
					[] { return std::chrono::steady_clock::now(); },
					{},
				};

				old_work_done = wait_for_value(backend, last, 2) == wait_status::signaled;
			}
		}

		m_queue = queue;

		// Late feedback from the old queue now reads as a previous epoch.
		m_queue_epoch.fetch_add(1, std::memory_order_release);

		// Records tracked against the old queue's commits can never complete
		// there; the recovery path consumed the drops before adopting, so
		// nothing remains to track.
		m_commit_records.clear();
		m_unconsumed_drops.clear();

		// Every encoder and command buffer of this frame belongs to the old queue,
		// which will never run them.  They are dropped rather than closed: a
		// close would emit barriers and store plans into a submission that cannot
		// happen.  The slot's command buffers stay allocated; the next begin_frame
		// resets the allocator that owns them.
		m_encoder = nullptr;
		m_compute_encoder = nullptr;
		m_pass_encoder = nullptr;
		m_pending_next_pass = nullptr;
		m_encoder_writes = MTL::StageAll;
		m_encoder_used = 0;
		m_carried_producers = 0;
		m_copy_write_count = 0;
		m_copy_read_count = 0;
		m_copy_writes_overflow = false;
		m_copy_reads_overflow = false;
		m_debug_group_open = false;
		m_pending_count = 0;
		m_pass_graph.begin_segment();

		for (frame_slot& slot : m_slots)
		{
			if (!old_work_done)
			{
				// The old queue never confirmed it stopped reading this slot.
				// Leak its transient objects to the graveyard (freed at
				// shutdown) rather than freeing memory the GPU may touch;
				// clearing the lists keeps a later recycle from releasing
				// them a second time.  spill_total deliberately stays: the
				// chunks are still held, so this slot's spill cap must keep
				// counting them until the slot recycles.
				m_graveyard_buffers.insert(m_graveyard_buffers.end(),
					slot.transient_uploads.begin(), slot.transient_uploads.end());
				slot.transient_uploads.clear();

				if (slot.spill_buffer)
				{
					m_graveyard_buffers.push_back(slot.spill_buffer);
					slot.spill_buffer = nullptr;
					slot.spill_capacity = 0;
					slot.spill_offset = 0;
				}

				m_graveyard_retained.insert(m_graveyard_retained.end(),
					slot.retained_pipelines.begin(), slot.retained_pipelines.end());
				slot.retained_pipelines.clear();
				slot.last_retained = nullptr;

				rsx_log.warning("Metal 4: %s queue replaced before its last commit signalled; "
					"slot transients retired to the graveyard until shutdown", m_debug_name);
			}

			// The failed commit never ran and every older one is on the dead queue.
			slot.completion_value = 0;
			slot.buffer_index = 0;
			slot.upload_offset = 0;
			slot.upload_idle_frames = 0;
			slot.labels.clear();
		}

		m_last_hang_ns.store(0, std::memory_order_relaxed);
	}

	void command_recorder::mark_device_lost(const char* why, u64 waited_value, loss_source source)
	{
		// A CPU wait that times out is a late commit, not a lost device.  A
		// stuck drawable, a closed lid or a thermally throttled frame makes the
		// present queue late; await_value() keeps waiting and reports the long
		// wait.  Only Metal signals -- GPU feedback or the removal notification --
		// may latch the loss.  GPU feedback is authoritative and is still
		// never deferred.
		if (classify_loss(source, true, 0) == loss_action::wait)
		{
			rsx_log.warning("Metal 4: %s is late, not lost; the wait continues", why);
			return;
		}

		// Report through the device's lifecycle, which is the only owner of
		// the loss state.  The edge trigger lives there, so the fatal log is still
		// written exactly once even when several subsystems see the same loss.
		if (!m_lifecycle || m_lifecycle->note_loss())
		{
			if (m_lost)
			{
				m_lost->store(true, std::memory_order_release);
			}

			rsx_log.fatal("Metal 4: %s; the device is treated as lost", why);

			// The submits that were in flight, oldest first.  A GPU hang has no
			// identity of its own, so this is what tells the last few submissions
			// apart: the hung one is the newest that never reported back, and the
			// pass and ring counts beside it say whether it was busy or idle.
			// Every field is atomic, so a reader on the feedback thread races no
			// writer; `value` is published last with release ordering, so an entry
			// that reads as live has its fields settled.
			// The cursor names the next slot to write, so it is also the oldest
			// entry: walking from it yields the ring in submission order.
			const u32 cursor = m_recent_submit_cursor.load(std::memory_order_acquire);
			const u64 signaled_now = m_completion_event ? m_completion_event->signaledValue() : 0;
			const u64 now_ns = static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
				std::chrono::steady_clock::now().time_since_epoch()).count());

			// EXCISE-BEGIN fault-witness-lost-name
			rsx_log.error("Metal 4: %s recorder lost: last commit %llu, gpu signalled %llu",
				m_debug_name, static_cast<unsigned long long>(m_completion_sequence),
				static_cast<unsigned long long>(signaled_now));
			// EXCISE-END fault-witness-lost-name

			for (u32 i = 0; i < recent_submit_count; ++i)
			{
				const recent_submit& recent = m_recent_submits[(cursor + i) % recent_submit_count];
				const u64 value = recent.value.load(std::memory_order_acquire);

				if (!value)
				{
					continue;
				}

				const char* const what = recent.what.load(std::memory_order_relaxed);
				const u64 submitted = recent.submitted_ns.load(std::memory_order_relaxed);
				const f64 age_ms = (submitted && now_ns >= submitted) ? static_cast<f64>(now_ns - submitted) * 1e-6 : 0.0;

				rsx_log.error("Metal 4: submit %llu (%s) %s age %.1f ms, slot %u, buffer %u, stamps %u, labels %u, upload %llu of %llu",
					static_cast<unsigned long long>(value), what ? what : "?",
					value <= signaled_now ? "done" : "PENDING", age_ms,
					recent.index.load(std::memory_order_relaxed),
					recent.buffer.load(std::memory_order_relaxed),
					recent.stamps.load(std::memory_order_relaxed),
					recent.labels.load(std::memory_order_relaxed),
					static_cast<unsigned long long>(recent.upload.load(std::memory_order_relaxed)),
					static_cast<unsigned long long>(recent.capacity.load(std::memory_order_relaxed)));
			}
		}

		// EXCISE-BEGIN fault-witness-hang
		// The failing commit may belong to another recorder: the present queue
		// reports a timeout while it waits on the RSX timeline, whose recorder is
		// the one holding the scene draws.  Each recorder dumps its own witness when
		// it first learns of the loss, and the recorder that saw it dumps its peers.
		dump_hang_witness(why);
		dump_peer_witnesses(why, waited_value);
		// EXCISE-END fault-witness-hang

		if (m_lost)
		{
			m_lost->store(true, std::memory_order_release);
		}

		// 7.3: record the same loss in the device's lifecycle.  The state machine
		// is edge-triggered, so the first reporter owns the single transition and
		// later reporters (the present queue, a peer recorder) are no-ops.
		if (m_lifecycle)
		{
			m_lifecycle->note_loss();
		}
	}

	// EXCISE-BEGIN submit-watchdog-impl allow-control-flow: the watchdog checks and returns without marking a loss
	void command_recorder::check_submit_watchdog()
	{
		// A diagnostic may not change the path it measures, so this is a
		// check of the completion event, never a wait on it.  A zero setting
		// disables it (the driver's own timeout still applies).
		const u32 watchdog = probe::watchdog_ms();
		if (!watchdog || device_lost() || !m_completion_event)
		{
			return;
		}

		const u64 signaled = m_completion_event->signaledValue();
		const u64 now_ns = static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
			std::chrono::steady_clock::now().time_since_epoch()).count());
		const u64 limit_ns = static_cast<u64>(watchdog) * 1'000'000ull;

		// The ring is in submission order from the cursor, so the first entry that
		// has not completed is the oldest in flight.  If it is not yet late, no
		// later entry can be either.
		const u32 cursor = m_recent_submit_cursor.load(std::memory_order_acquire);

		for (u32 i = 0; i < recent_submit_count; ++i)
		{
			const recent_submit& recent = m_recent_submits[(cursor + i) % recent_submit_count];
			const u64 value = recent.value.load(std::memory_order_acquire);

			if (!value || value <= signaled)
			{
				continue;
			}

			const u64 submitted_ns = recent.submitted_ns.load(std::memory_order_relaxed);
			if (submitted_ns && now_ns >= submitted_ns && (now_ns - submitted_ns) >= limit_ns)
			{
				mark_device_lost("a submit did not complete within the probe watchdog", 0, loss_source::watchdog);
			}

			return;
		}
	}
	// EXCISE-END submit-watchdog-impl

	bool command_recorder::next_buffer()
	{
		frame_slot& slot = m_slots[m_slot];

		if (device_lost())
		{
			return false;
		}

		if (slot.buffer_open)
		{
			return true;
		}

		// The pool is bounded.  A slot that has committed every pooled
		// buffer awaits its own completion, resets the allocator and starts over at
		// the first buffer.  The wait is safe here: `buffer_open` is false, so every
		// pooled buffer is committed and the completion value covers all of them.
		// The label staging region is not reset: the caller may be in the middle of
		// flushing a staged batch, and the region is recycled only by the frame
		// boundary or a read-back.
		if (slot.buffer_index >= max_slot_command_buffers)
		{
			// This is a full slot drain, so it is a counter, not a hidden
			// cost.  The cap is high enough that reaching it means the frame really
			// did commit 64 times.
			stats::get().pool_waits.fetch_add(1, std::memory_order_relaxed);

			if (!await_value(slot.completion_value, "command buffer pool"))
			{
				mark_device_lost("a command-buffer pool reset did not complete", 0, loss_source::cpu_timeout);
				return false;
			}

			slot.allocator->reset();
			slot.buffer_index = 0;
		}

		const u32 index = slot.buffer_index;

		if (index >= slot.buffers.size())
		{
			slot.buffers.push_back(nullptr);
		}

		if (!slot.buffers[index])
		{
			slot.buffers[index] = m_device->newCommandBuffer();

			if (!slot.buffers[index])
			{
				// A missing command buffer is an allocation failure the caller
				// already handles as device loss; throwing here killed the process
				// before the core could report it.
				rsx_log.error("Metal 4: command buffer allocation failed");
				return false;
			}
		}

		slot.buffers[index]->beginCommandBuffer(slot.allocator);
		++slot.buffer_index;
		slot.buffer_open = true;
		return true;
	}

	bool command_recorder::recycle_slot(const char* what)
	{
		frame_slot& slot = m_slots[m_slot];

		if (!slot_idle(slot) && !await_slot(slot, what))
		{
			mark_device_lost("a frame slot did not complete", 0, loss_source::cpu_timeout);
			return false;
		}

		slot.allocator->reset();
		slot.buffer_index = 0;
		slot.buffer_open = false;
		slot.label_staging_offset = 0;
		slot.resolve_params_offset = 0;

		// Shrink the ring to the high-water mark of the last few frames.
		// The slot is idle, so the old buffer can be released on the timeline.
		// The frame total, not the live offset, is what a mid-frame growth
		// would otherwise undercount.
		slot.upload_high_water = std::max(slot.upload_high_water, slot.frame_upload_bytes);
		slot.frame_upload_bytes = 0;

		if (++slot.upload_idle_frames >= 4 && slot.upload_buffer && !upload_ring_presize())
		{
			constexpr u64 initial_capacity = 1u << 20;
			const u64 target = utils::align<u64>(std::max<u64>(initial_capacity, slot.upload_high_water * 2), 0x1000);

			if (slot.upload_capacity > target * 2)
			{
				if (MTL::Buffer* shrunk = m_resources->new_buffer(target, MTL::StorageModeShared))
				{
					m_resources->defer_release(slot.upload_buffer);
					slot.upload_buffer = shrunk;
					slot.upload_capacity = target;
				}
			}

			slot.upload_idle_frames = 0;
			slot.upload_high_water = 0;
		}

		for (MTL::Buffer* transient : slot.transient_uploads)
		{
			m_resources->defer_release(transient);
		}

		slot.transient_uploads.clear();

		// The spill chunk is retired with the slot that referenced it.
		if (slot.spill_refusals > 1)
		{
			rsx_log.warning("Metal 4: slot refused %u uploads past the spill budget last cycle", slot.spill_refusals);
		}
		slot.spill_refusals = 0;

		if (slot.spill_buffer)
		{
			m_resources->defer_release(slot.spill_buffer);
			slot.spill_buffer = nullptr;
			slot.spill_capacity = 0;
			slot.spill_offset = 0;
			slot.spill_total = 0;
		}

		slot.upload_offset = 0;

		// The slot's last commit has completed, so no command buffer it
		// handed out can still name a retained pipeline.
		for (NS::Object* pipeline : slot.retained_pipelines)
		{
			pipeline->release();
		}

		slot.retained_pipelines.clear();
		slot.last_retained = nullptr;
		slot.labels.clear();
		slot.committed_label_count = 0;
		// EXCISE-BEGIN fault-witness-summary-reset
		slot.buffer_draws = 0;
		slot.buffer_interpreter_draws = 0;
		slot.buffer_heaviest_draw = 0;
		slot.buffer_heaviest_vertices = 0;
		slot.buffer_heaviest_instances = 0;
		slot.buffer_heaviest_span = 0;
		slot.buffer_heaviest_vp = 0;
		slot.buffer_heaviest_fp = 0;
		// EXCISE-END fault-witness-summary-reset
		return true;
	}

	u64 command_recorder::commit_open_buffer(const char* what)
	{
		// TODO(excise): level 1; block timer.
		MTL_PERF_SCOPE(1, "recorder/commit buffer");

		if (device_lost())
		{
			return 0;
		}

		frame_slot& slot = m_slots[m_slot];

		// Whatever the caller deferred is carried by this commit.
		m_label_dependencies.clear();

		// A label recorded after the last pass belongs to this commit, and a copy
		// opened for it must be closed before the buffer ends.
		flush_label_writes();
		close_encoder();

		if (!slot.buffer_open)
		{
			return 0;
		}

		// The GPU is about to read guest memory that the CPU may still have a
		// deferred mprotect for, so apply the queue before the commit.  It is a
		// no-op when the queue is empty, and Vulkan does the same before it submits
		//
		rsx::mm_flush();
		publish_residency();

		{
			// TODO(excise): level 1; block timer.
			MTL_PERF_SCOPE(1, "recorder/commit buffer/end");
			slot.buffers[slot.buffer_index - 1]->endCommandBuffer();
			slot.buffer_open = false;
		}

		const u64 value = commit_slot(slot, m_slot, slot.buffers[slot.buffer_index - 1], what);

		// Every label staged so far is carried by this commit, so a later acquire
		// on one of them needs this value rather than the open buffer.
		slot.committed_label_count = static_cast<u32>(slot.labels.size());

		// TODO(excise): level 4; deep-probe line.
		MTL_NOTE(4, "Metal 4: %s committed slot %u at value %llu", what, m_slot, value);
		return value;
	}

	u64 command_recorder::commit_readback_copy()
	{
		// The copy is the boundary.  `commit_open_buffer` closes the compute
		// encoder the copy used and ends the buffer, so the value names a unit
		// that contains the copy and nothing this frame encodes afterwards.  The
		// map then waits for that value instead of a later, larger commit.
		const u64 value = commit_open_buffer("readback");

		if (value)
		{
			stats::get().readback_commits.fetch_add(1, std::memory_order_relaxed);
			// A read materialised the attachments that the copy reads, so a store
			// elision from the segment that just ended cannot apply to the next
			// one.  `flush_for_readback` applies the same rule after its
			// blocking wait; here the map performs the wait.
			m_pass_graph.begin_segment();
		}

		return value;
	}

	void command_recorder::submit()
	{
		// TODO(excise): level 1; block timer.
		MTL_PERF_SCOPE(1, "recorder/submit");

		const u32 index = m_slot;
		frame_slot& slot = m_slots[index];

		// A label recorded after the last pass belongs to this commit, and the
		// commit's value covers every chunk committed earlier in the frame.
		const u64 submitted = commit_open_buffer("submit");

		// EXCISE-BEGIN fault-witness-submit
		note_fault_command(3, submitted, static_cast<u64>(index), 0, 0);
		// EXCISE-END fault-witness-submit

#if MTL_DIAGNOSTICS
		// TODO(excise): level 1; the commit stamp the feedback lag is measured from.
		slot.diagnostic_commit_time.store(debug_now_seconds(), std::memory_order_relaxed);
#endif
		// TODO(excise): level 4; deep-probe line.
		MTL_NOTE(4, "Metal 4: slot %u submitted at %.3f, %s %p", m_slot, slot.diagnostic_commit_time.load(std::memory_order_relaxed), m_drawable ? "with drawable" : "no drawable", static_cast<const void*>(m_drawable));

		// The drawable is signalled only after the commit that fills it, so the
		// present is ordered behind the frame.
		if (m_drawable)
		{
			// TODO(excise): level 1; block timer.
			MTL_PERF_SCOPE(1, "recorder/submit/signal drawable");
			m_queue->signalDrawable(m_drawable);
			m_drawable = nullptr;
		}

		// The rotation length was latched at init; the per-slot rings stay
		// sized to the maximum.
		m_slot = (m_slot + 1) % m_frames_in_flight;

		// EXCISE-BEGIN encoder-provenance-submit
		note_encoder_event(encoder_event::submit, nullptr, __builtin_return_address(0));
		// EXCISE-END encoder-provenance-submit
	}

	void command_recorder::flush_for_readback()
	{
		// TODO(excise): level 1; block timer.
		MTL_PERF_SCOPE(1, "recorder/readback wait");

		// A readback must observe the copy it encoded.  The commit ends the open
		// buffer and returns the value the queue will signal; earlier chunks of
		// the slot are ordered before it.  When nothing is open (a local task
		// outside a frame) the last commit is the one to await.
		const u64 value = commit_open_buffer("readback");
		frame_slot& slot = m_slots[m_slot];
		const u64 target = value ? value : slot.completion_value;

		// EXCISE-BEGIN encoder-provenance-readback
		note_encoder_event(encoder_event::readback, nullptr, __builtin_return_address(0));
		// EXCISE-END encoder-provenance-readback
		// EXCISE-BEGIN fault-witness-readback
		note_fault_command(2, target, 0, 0, 0);
		// EXCISE-END fault-witness-readback

		if (!await_value(target, "read-back"))
		{
			mark_device_lost("a read-back commit did not complete", 0, loss_source::cpu_timeout);
			return;
		}

		// The readback materialised the attachments, so the elisions of the
		// segment that just ended cannot apply to the next one.
		m_pass_graph.begin_segment();

		// The completion proves every commit that referenced the slot's label
		// staging region done, so the region can be reused and its addresses
		// retired.
		slot.label_staging_offset = 0;
		slot.labels.clear();
		slot.committed_label_count = 0;

#if MTL_DEBUG_LOGS
		// TODO(excise): level 2; the GPU write must be visible in the guest window.
		if (m_diag_label_address)
		{
			const u8* guest = m_resources->guest_contents_for(m_diag_label_address, sizeof(u32));
			u32 actual = 0;

			if (guest)
			{
				actual = *reinterpret_cast<const u32*>(guest);
			}

			MTL_NOTE(2, "sync/label verify addr=0x%x expected=0x%x sudo=0x%x guest=0x%x gpu=0x%x\n",
				m_diag_label_address, m_diag_label_value, actual, vm::_ref<u32>(m_diag_label_address),
				(m_label_probe && m_label_probe->length() >= (m_slot + 1) * sizeof(u32))
					? *reinterpret_cast<const u32*>(static_cast<const u8*>(m_label_probe->contents()) + m_slot * sizeof(u32))
					: 0);
			m_diag_label_address = 0;
		}
#endif // MTL_DEBUG_LOGS

		// The next encoder begins the slot's next buffer lazily; a readback does
		// not reset the allocator or reopen one eagerly.
		m_encoder = nullptr;
		++m_encoder_generation;
		m_compute_encoder = nullptr;
	}

	void command_recorder::request_commit(std::chrono::steady_clock::time_point due)
	{
		// The commit must not split the pass that is open: the draw's attachment
		// state would name a closed encoder, and every hint would pay a tile store
		// and a reload.  Deferring to the next pass boundary reuses the path a
		// label commit already takes there, and a read that no pass intervenes in
		// commits on its own, so the result is unchanged.  Registering the same
		// request again only tightens its deadline.
		MTL_PROBE_LATCH(2, "sync/commit requested");
		m_label_dependencies.request_commit(open_commit_value(), due);
	}

	void command_recorder::set_present_drawable(MTL::Drawable* drawable)
	{
		// EXCISE-BEGIN fault-witness-drawable-wait
		m_pending_drawable.store(reinterpret_cast<u64>(drawable), std::memory_order_relaxed);
		m_pending_drawable_id.store(drawable ? static_cast<u64>(drawable->drawableID()) : 0, std::memory_order_relaxed);
		m_pending_drawable_wait.store(drawable ? 1u : 0u, std::memory_order_relaxed);
		// EXCISE-END fault-witness-drawable-wait

		// The wait must precede the encoding, because the drawable's texture is the
		// copy destination.
		if (drawable)
		{
			// EXCISE-BEGIN skip-drawable-wait allow-control-flow: the switch returns before the drawable wait
			// TODO(excise): level 5; MTL_PROBE_SKIP_DRAWABLE_WAIT=1.  An A/B run that
			// leaves the event wait in place and drops only the drawable wait, so a
			// present timeout can be attributed to one of the two queued waits.  The
			// run that sets it is not a shipping frame.
			if (probe::at_least(1) && std::getenv("MTL_PROBE_SKIP_DRAWABLE_WAIT"))
			{
				MTL_PROBE_LATCH(1, "present/drawable wait skipped");
			}
			else
			// EXCISE-END skip-drawable-wait
			{
				// TODO(excise): level 1; block timer.
				MTL_PERF_SCOPE(1, "recorder/present drawable wait");
				m_queue->wait(drawable);
			}
		}

		m_drawable = drawable;
	}

	// EXCISE-BEGIN fault-witness-present-source
	void command_recorder::note_present_source(MTL::Texture* image, u64 value)
	{
		m_pending_source.store(reinterpret_cast<u64>(image), std::memory_order_relaxed);
		m_pending_source_value.store(value, std::memory_order_relaxed);
	}
	// EXCISE-END fault-witness-present-source

	pass_graph::pass_use command_recorder::describe_pass(const MTL4::RenderPassDescriptor* descriptor)
	{
		pass_graph::pass_use use{};

		if (!descriptor)
		{
			return use;
		}

		// The render area is what a store writes and what a later clear covers.
		// The texture may be larger, so the key carries the area, not the image.
		const u32 width = static_cast<u32>(std::max<NS::UInteger>(descriptor->renderTargetWidth(), 1));
		const u32 height = static_cast<u32>(std::max<NS::UInteger>(descriptor->renderTargetHeight(), 1));

		MTL::RenderPassColorAttachmentDescriptorArray* colors = descriptor->colorAttachments();

		for (u32 index = 0; colors && index < pass_graph::color_capacity; ++index)
		{
			MTL::RenderPassColorAttachmentDescriptor* attachment = colors->object(index);
			MTL::Texture* texture = attachment ? attachment->texture() : nullptr;

			if (!texture)
			{
				continue;
			}

			pass_graph::attachment_use& entry = use.color[use.color_count++];
			entry.index = index;
			entry.key.image = reinterpret_cast<u64>(texture);
			entry.key.level = static_cast<u32>(attachment->level());
			entry.key.slice = static_cast<u32>(attachment->slice());
			entry.key.depth_plane = static_cast<u32>(attachment->depthPlane());
			entry.key.width = width;
			entry.key.height = height;
			entry.loads = attachment->loadAction() == MTL::LoadActionLoad;
			entry.stores = attachment->storeAction() != MTL::StoreActionDontCare;
			entry.resolves = attachment->resolveTexture() != nullptr;
			entry.transient = texture->storageMode() == MTL::StorageModeMemoryless;
			entry.bytes = static_cast<u64>(width) * height *
				static_cast<u64>(std::max<NS::UInteger>(texture->sampleCount(), 1)) *
				pass_graph::texel_size(static_cast<u64>(texture->pixelFormat()));
		}

		MTL::RenderPassDepthAttachmentDescriptor* depth = descriptor->depthAttachment();
		MTL::Texture* depth_texture = depth ? depth->texture() : nullptr;

		if (depth_texture)
		{
			use.has_depth = true;
			use.depth.key.image = reinterpret_cast<u64>(depth_texture);
			use.depth.key.level = static_cast<u32>(depth->level());
			use.depth.key.slice = static_cast<u32>(depth->slice());
			use.depth.key.depth_plane = static_cast<u32>(depth->depthPlane());
			use.depth.key.width = width;
			use.depth.key.height = height;
			use.depth.loads = depth->loadAction() == MTL::LoadActionLoad;
			use.depth.stores = depth->storeAction() != MTL::StoreActionDontCare;
			use.depth.resolves = depth->resolveTexture() != nullptr;
			use.depth.transient = depth_texture->storageMode() == MTL::StorageModeMemoryless;
			use.depth.bytes = static_cast<u64>(width) * height *
				static_cast<u64>(std::max<NS::UInteger>(depth_texture->sampleCount(), 1)) *
				pass_graph::texel_size(static_cast<u64>(depth_texture->pixelFormat()));
		}

		MTL::RenderPassStencilAttachmentDescriptor* stencil = descriptor->stencilAttachment();
		MTL::Texture* stencil_texture = stencil ? stencil->texture() : nullptr;

		if (stencil_texture)
		{
			use.has_stencil = true;
			use.stencil.key.image = reinterpret_cast<u64>(stencil_texture);
			use.stencil.key.level = static_cast<u32>(stencil->level());
			use.stencil.key.slice = static_cast<u32>(stencil->slice());
			use.stencil.key.depth_plane = static_cast<u32>(stencil->depthPlane());
			use.stencil.key.width = width;
			use.stencil.key.height = height;
			use.stencil.loads = stencil->loadAction() == MTL::LoadActionLoad;
			use.stencil.stores = stencil->storeAction() != MTL::StoreActionDontCare;
			use.stencil.resolves = stencil->resolveTexture() != nullptr;
			use.stencil.transient = stencil_texture->storageMode() == MTL::StorageModeMemoryless;
			use.stencil.bytes = static_cast<u64>(width) * height *
				static_cast<u64>(std::max<NS::UInteger>(stencil_texture->sampleCount(), 1));
		}

		return use;
	}

	MTL4::RenderCommandEncoder* command_recorder::open_pass(const MTL4::RenderPassDescriptor* descriptor, MTL4::RenderEncoderOptions options)
	{
		// TODO(excise): level 1; block timer.
		MTL_PERF_SCOPE(1, "recorder/open pass");

		// The pass boundary is the natural place for a label batch: no open pass is
		// split, and the writes are ordered before the pass's load actions.
		// Labels are batched into the commit, not flushed at every pass
		// boundary.  A label's queue barrier already orders it behind all prior
		// work, so encoding it later preserves the release and saves the copy
		// encoder (and the pass split it caused).  The commit path still flushes.

		// Describe the pass that is about to open.  The pass that closes at
		// this boundary learns whether its attachments are overwritten without a
		// read, so its store can be elided.  Reading the descriptor here, rather
		// than accepting a caller-built set, is what makes internal resolve and
		// conversion passes part of the same graph.
		const pass_graph::pass_use next = describe_pass(descriptor);
		m_pending_next_pass = &next;
		close_encoder();
		m_pending_next_pass = nullptr;

		// A back-end release asked for its label at the next boundary instead of
		// splitting the pass it arrived in.  The pass is closed now, so this
		// commit costs nothing extra.
		if (m_label_dependencies.pending())
		{
			commit_open_buffer("label boundary");
		}

		if (!next_buffer())
		{
			return nullptr;
		}

		MTL4::RenderCommandEncoder* encoder = m_slots[m_slot].buffers[m_slots[m_slot].buffer_index - 1]->renderCommandEncoder(descriptor, options);
		m_encoder = encoder;
		++m_encoder_generation;
		++m_pass_serial;
		m_pass_encoder = encoder;
		stats::get().render_encoders.fetch_add(1, std::memory_order_relaxed);
		// This pass is now the one the next boundary plans for.  A pass with
		// no attachment (a resolve with a DontCare target, or a conversion) is
		// still recorded, so the next boundary sees the exact command order.
		if (encoder)
		{
			m_pass_graph.begin_pass(next);
		}

		if (encoder && g_cfg.video.metal_diagnostics)
		{
			// A constant CFString, so this needs no autorelease pool on the RSX
			// thread and owns nothing to release.
			encoder->pushDebugGroup(MTLSTR("RSX pass"));
			m_debug_group_open = true;
		}
		// A pass writes its attachments through the fragment/tile stages, and a
		// vertex-stage image write is still a pass write.
		m_encoder_writes = MTL::StageVertex | MTL::StageFragment | MTL::StageTile;
		m_encoder_used = 0;
		// EXCISE-BEGIN encoder-provenance-open-pass
		note_encoder_event(encoder_event::open_pass, encoder, __builtin_return_address(0));
		// EXCISE-END encoder-provenance-open-pass
		// EXCISE-BEGIN fault-witness-pass
		note_fault_command(0,
			next.color_count ? next.color[0].key.image : 0,
			next.has_depth ? next.depth.key.image : 0,
			(static_cast<u64>(next.color_count) << 32) | (next.has_depth ? 1u : 0u),
			(static_cast<u64>(next.color[0].key.width) << 32) | next.color[0].key.height);
		// EXCISE-END fault-witness-pass
		return encoder;
	}

	MTL4::ComputeCommandEncoder* command_recorder::open_compute()
	{
		// TODO(excise): level 1; block timer.
		MTL_PERF_SCOPE(1, "recorder/open compute");

		// Labels stay batched for the commit; this encoder is the caller's
		// copy and does not need to carry them.
		return open_copy_encoder(nullptr, 0, 0);
	}

	MTL4::ComputeCommandEncoder* command_recorder::open_compute(const void* target, u64 offset, u64 size,
		const void* read)
	{
		// TODO(excise): level 1; block timer.
		MTL_PERF_SCOPE(1, "recorder/open compute");

		// Labels stay batched for the commit.
		return open_copy_encoder(target, offset, size, read);
	}

	bool command_recorder::copy_writes_overlap(const void* resource, u64 offset, u64 size) const
	{
		if (!resource || m_copy_writes_overflow)
		{
			return true;
		}

		const bool whole = (size == ~0ull);
		const u64 end = whole ? ~0ull : offset + size;

		if (end < offset)
		{
			return true;
		}

		for (usz index = 0; index < m_copy_write_count; ++index)
		{
			const copy_write& write = m_copy_writes[index];

			if (write.resource != resource)
			{
				continue;
			}

			const bool write_whole = (write.size == ~0ull);
			const u64 write_end = write_whole ? ~0ull : write.offset + write.size;

			if (write_end < write.offset || (offset < write_end && write.offset < end))
			{
				return true;
			}
		}

		return false;
	}

	void command_recorder::note_copy_write(const void* resource, u64 offset, u64 size, MTL::Stages stages)
	{
		if (!resource)
		{
			// An unnamed write cannot be compared with a later one, so the set is
			// unusable from here on and every reuse keeps its barrier.
			m_copy_writes_overflow = true;
			return;
		}

		// The same range can be written more than once in an encoder (an
		// open then a dispatch over the same buffer).  Its producers are the union,
		// so the later edge waits for everything that wrote it.
		for (usz index = 0; index < m_copy_write_count; ++index)
		{
			copy_write& write = m_copy_writes[index];

			if (write.resource == resource && write.offset == offset && write.size == size)
			{
				write.stages |= stages;
				return;
			}
		}

		if (m_copy_write_count >= copy_write_capacity)
		{
			m_copy_writes_overflow = true;
			return;
		}

		m_copy_writes[m_copy_write_count++] = { resource, offset, size, stages };
	}

	MTL::Stages command_recorder::copy_write_stages(const void* resource, u64 offset, u64 size) const
	{
		if (!resource || m_copy_writes_overflow)
		{
			return MTL::StageBlit | MTL::StageDispatch;
		}

		const bool whole = (size == ~0ull);
		const u64 end = whole ? ~0ull : offset + size;

		if (end < offset)
		{
			return MTL::StageBlit | MTL::StageDispatch;
		}

		MTL::Stages stages = static_cast<MTL::Stages>(0);

		for (usz index = 0; index < m_copy_write_count; ++index)
		{
			const copy_write& write = m_copy_writes[index];

			if (write.resource != resource)
			{
				continue;
			}

			const bool write_whole = (write.size == ~0ull);
			const u64 write_end = write_whole ? ~0ull : write.offset + write.size;

			if (write_end < write.offset || (offset < write_end && write.offset < end) || write_whole)
			{
				stages |= write.stages;
			}
		}

		return stages ? stages : (MTL::StageBlit | MTL::StageDispatch);
	}

	bool command_recorder::copy_reads_overlap(const void* resource, u64 offset, u64 size) const
	{
		if (!resource || m_copy_reads_overflow)
		{
			return true;
		}

		const bool whole = (size == ~0ull);
		const u64 end = whole ? ~0ull : offset + size;

		if (end < offset)
		{
			return true;
		}

		for (usz index = 0; index < m_copy_read_count; ++index)
		{
			const copy_write& read = m_copy_reads[index];

			if (read.resource != resource)
			{
				continue;
			}

			const bool read_whole = (read.size == ~0ull);
			const u64 read_end = read_whole ? ~0ull : read.offset + read.size;

			if (read_end < read.offset || (offset < read_end && read.offset < end))
			{
				return true;
			}
		}

		return false;
	}

	void command_recorder::note_copy_read(const void* resource, u64 offset, u64 size)
	{
		if (!resource)
		{
			m_copy_reads_overflow = true;
			return;
		}

		if (m_copy_read_count >= copy_write_capacity)
		{
			m_copy_reads_overflow = true;
			return;
		}

		m_copy_reads[m_copy_read_count++] = { resource, offset, size };
	}

	MTL4::ComputeCommandEncoder* command_recorder::open_copy_encoder(const void* target, u64 offset, u64 size,
		const void* read)
	{
		// A compute encoder is reused for consecutive copies, so a texture upload
		// of N units costs one encoder rather than N.
		if (m_compute_encoder)
		{
			// Metal 4 rule: commands inside one compute encoder may run
			// concurrently.  barrierAfterQueueStages only waits for earlier
			// encoders, and barrierAfterStages only blocks later ones, so neither
			// orders two copies that share this encoder.  A clear followed by an
			// upload would otherwise race and publish a partially written image
			// that changes from frame to frame.
			//
			// When the caller names the resource this command writes, the edge
			// is only needed if that write overlaps one already issued in this
			// encoder.  Uploads of different textures are disjoint, which is the
			// common batch.  A command that also reads a resource keeps the edge
			// when an earlier command wrote that resource, because a read must never
			// be reordered ahead of the write it depends on (a resolve chain that
			// copies A->B then B->C).
			const bool write_hit = !target || copy_writes_overlap(target, offset, size) ||
				copy_reads_overlap(target, offset, size);
			const bool read_hit = read && copy_writes_overlap(read, 0, ~0ull);

			if (write_hit || read_hit)
			{
				// The earlier writes name their own producer stages, so an
				// encoder that only blitted does not wait for a dispatch stage its
				// write never used, and vice versa.
				MTL::Stages producers = static_cast<MTL::Stages>(0);

				if (write_hit)
				{
					producers |= copy_write_stages(target, offset, size);
				}

				if (read_hit)
				{
					producers |= copy_write_stages(read, 0, ~0ull);
				}

				if (!producers)
				{
					producers = MTL::StageBlit | MTL::StageDispatch;
				}

				m_compute_encoder->barrierAfterEncoderStages(
					producers,
					MTL::StageBlit | MTL::StageDispatch,
					MTL4::VisibilityOptionDevice);

				// The edge orders every earlier access, so both sets restart at this
				// command.
				m_copy_write_count = 0;
				m_copy_writes_overflow = false;
				m_copy_read_count = 0;
				m_copy_reads_overflow = false;
			}

			note_copy_write(target, offset, size);

			if (read)
			{
				note_copy_read(read, 0, ~0ull);
			}
			// A copy is a segment command the graph accounts for, so the
			// overlay can compare the copy traffic with the attachment traffic.
			m_pass_graph.note_copy(size == ~0ull ? 0 : size);
			// EXCISE-BEGIN fault-witness-copy
			note_fault_command(1, reinterpret_cast<u64>(target), offset, size, reinterpret_cast<u64>(read));
			// EXCISE-END fault-witness-copy
			return m_compute_encoder;
		}

		if (!next_buffer())
		{
			return nullptr;
		}

		close_encoder();

		MTL4::ComputeCommandEncoder* encoder = m_slots[m_slot].buffers[m_slots[m_slot].buffer_index - 1]->computeCommandEncoder();
		m_encoder = encoder;
		++m_encoder_generation;
		m_compute_encoder = encoder;
		stats::get().compute_encoders.fetch_add(1, std::memory_order_relaxed);
		m_encoder_writes = MTL::StageBlit | MTL::StageDispatch;
		// A compute encoder is opened to carry a copy or a dispatch, so its work is
		// always present; this also means a carried producer reaches a real
		// consumer instead of being dropped on it.
		m_encoder_used = MTL::StageBlit | MTL::StageDispatch;

		// A fresh encoder carries no reads or writes.
		m_copy_write_count = 0;
		m_copy_read_count = 0;
		m_copy_writes_overflow = false;
		m_copy_reads_overflow = false;
		note_copy_write(target, offset, size);

		if (read)
		{
			note_copy_read(read, 0, ~0ull);
		}
		// Account the copy in the open segment.
		m_pass_graph.note_copy(size == ~0ull ? 0 : size);

		// EXCISE-BEGIN encoder-provenance-open-compute
		note_encoder_event(encoder_event::open_compute, encoder, __builtin_return_address(0));
		// EXCISE-END encoder-provenance-open-compute
		// EXCISE-BEGIN fault-witness-copy
		note_fault_command(1, reinterpret_cast<u64>(target), offset, size, reinterpret_cast<u64>(read));
		// EXCISE-END fault-witness-copy
		return encoder;
	}

	command_recorder::upload_allocation command_recorder::alloc_upload(u64 size, u64 alignment, upload_tag tag)
	{
		upload_allocation result{};

		if (!size || device_lost())
		{
			return result;
		}

		// The ring starts small and doubles; a frame that uploads more grows once
		// rather than paying a heap search per upload.
		static constexpr u64 initial_capacity = 1u << 20;
		const u32 tier = m_resources ? m_resources->memory_tier_multiplier() : 1;
		const u64 max_capacity = (64u << 20) * tier;
		static constexpr u64 spill_chunk = 16u << 20;
		// Per-slot spill budget: three slots at 128 MB worst case is acceptable
		// on an 8 GB machine; unbounded chunks are not.  Larger memory tiers
		// scale the budget with the machine (still under the working-set cap).
		const u64 max_spill_per_slot = (128u << 20) * tier;

		frame_slot& slot = m_slots[m_slot];
		const u64 align = std::max<u64>(alignment ? alignment : 1u, 1u);
		u64 offset = utils::align<u64>(slot.upload_offset, align);

		// Bump out of a spill chunk.  The chunk is reused until full and then
		// retired to the slot's transient list, so a frame that uploads more than
		// the ring cap pays one bounded allocation per 16 MB instead of one per
		// upload and never grows the per-slot ring past the cap.
		const auto spill_alloc = [&](u64 needed) -> upload_allocation
		{
			upload_allocation spilled{};
			u64 spill_offset = utils::align<u64>(slot.spill_offset, align);

			if (!slot.spill_buffer || spill_offset + needed < spill_offset ||
				spill_offset + needed > slot.spill_capacity)
			{
				const u64 capacity = utils::align<u64>(std::max<u64>(spill_chunk, needed), 0x1000);

				// Past the per-slot budget the allocation fails empty and the
				// caller takes its fallback.  A mid-frame submit to recycle the
				// slot is not safe here: uploads are staged while encoders that
				// reference earlier allocations are still open.
				if (capacity > max_spill_per_slot || slot.spill_total > max_spill_per_slot - capacity)
				{
					if (slot.spill_refusals++ == 0)
					{
						rsx_log.error("Metal 4: upload spill refused: %llu bytes needs a %llu byte chunk past the %llu byte per-slot spill budget (further refusals this cycle are counted, not logged)",
							static_cast<unsigned long long>(needed), static_cast<unsigned long long>(capacity),
							static_cast<unsigned long long>(max_spill_per_slot));
					}
					return spilled;
				}

				MTL::Buffer* buffer = m_resources->new_buffer(capacity, MTL::StorageModeShared);

				if (!buffer)
				{
					rsx_log.error("Metal 4: the %llu byte upload spill buffer could not be created",
						static_cast<unsigned long long>(capacity));
					return spilled;
				}

				slot.spill_total += capacity;

				// The previous chunk may still be read by this slot's command
				// buffers, so it joins the transient list released at recycle.
				if (slot.spill_buffer)
				{
					slot.transient_uploads.push_back(slot.spill_buffer);
				}

				slot.spill_buffer = buffer;
				slot.spill_capacity = capacity;
				slot.spill_offset = 0;
				spill_offset = 0;
			}

			slot.spill_offset = spill_offset + needed;
			slot.frame_upload_bytes += needed;
			stats::get().upload_tag_bytes[static_cast<usz>(tag)].fetch_add(needed, std::memory_order_relaxed);
			spilled.buffer = slot.spill_buffer;
			spilled.offset = spill_offset;
			spilled.data = static_cast<u8*>(slot.spill_buffer->contents()) + spill_offset;

			return spilled;
		};

		// A one-off upload larger than the cap gets its own buffer instead
		// of growing all three slots to that spike's size.
		if (size + align > max_capacity)
		{
			return spill_alloc(size);
		}

		if (!slot.upload_buffer || offset + size < offset || offset + size > slot.upload_capacity)
		{
			// The ring is capped.  When the remaining space cannot hold this
			// upload, use the spill chunk rather than doubling the ring.
			if (slot.upload_buffer && slot.upload_offset && offset + size > max_capacity)
			{
				return spill_alloc(size);
			}

			u64 capacity = std::max<u64>({ size + align, initial_capacity, slot.upload_capacity * 2 });
			capacity = utils::align<u64>(std::min<u64>(capacity, max_capacity), 0x1000);

			MTL::Buffer* buffer = m_resources->new_buffer(capacity, MTL::StorageModeShared);

			if (!buffer)
			{
				rsx_log.error("Metal 4: the %llu byte upload ring could not be created",
					static_cast<unsigned long long>(capacity));
				return result;
			}

			// The old buffer may still be referenced by this slot's command
			// buffers; the release waits for the next commit, which covers them.
			if (slot.upload_buffer)
			{
				m_resources->defer_release(slot.upload_buffer);
			}

			slot.upload_buffer = buffer;
			slot.upload_capacity = capacity;
			slot.upload_offset = 0;
			offset = 0;
		}

		void* data = static_cast<u8*>(slot.upload_buffer->contents()) + offset;

		if (!data)
		{
			return result;
		}

		slot.upload_offset = offset + size;
		slot.frame_upload_bytes += size;
		stats::get().upload_tag_bytes[static_cast<usz>(tag)].fetch_add(size, std::memory_order_relaxed);
		result.buffer = slot.upload_buffer;
		result.offset = offset;
		result.data = data;
		return result;
	}

	MTL::Buffer* command_recorder::resolve_label_target(u32 address, u32& offset)
	{
		// The per-page import is made after the CPU mapped the page, so a block
		// import is preferred and a page the guest has not committed falls back
		// to the window import.  Either way the answer is known before a label
		// is accepted for the GPU.
		if (MTL::Buffer* buffer = m_resources->label_buffer(address, offset))
		{
			return buffer;
		}

		return m_resources->guest_buffer_for(address, sizeof(u32), offset);
	}

	bool command_recorder::write_label(u32 address, u32 value)
	{
		MTL::Buffer* guest = m_resources->guest_buffer();

		// The guest window covers local memory; main-memory labels resolve
		// through their per-page imports, and a local-memory label through the
		// window.  A label outside the guest address space, or in a page that
		// cannot be reached, cannot be written by the GPU, so the caller stores
		// it on the CPU instead.
		if (!guest || (address & 3) || address > guest_address_space - sizeof(u32))
		{
			return false;
		}

		u32 resolved_offset = 0;

		if (!resolve_label_target(address, resolved_offset))
		{
			return false;
		}

		if (!next_buffer())
		{
			return false;
		}

		frame_slot& slot = m_slots[m_slot];

		// The batch encodes its copies without ordering between them, so two
		// copies to one address could land in either order.  A later release
		// of the same label replaces the staged word instead.
		for (u32 i = 0; i < m_pending_count; ++i)
		{
			if (m_pending_labels[i] == address)
			{
				const u32 first = slot.label_staging_offset - m_pending_count * sizeof(u32);
				std::memcpy(static_cast<u8*>(m_label_staging->contents()) +
					m_slot * label_staging_bytes + first + i * sizeof(u32), &value, sizeof(u32));
				MTL_PROBE_LATCH(2, "sync/label write/coalesced");
				return true;
			}
		}

		if (slot.label_staging_offset + sizeof(u32) > label_staging_bytes)
		{
			// The region is rewritten only once every commit that reads it has
			// completed, so the slot commits and waits once.  The read-back resets
			// the staging offset and the label list.
			// TODO(excise): level 2; a frame that spends its whole label region.
			MTL_PROBE_LATCH(2, "sync/label write/region wrap");

			flush_for_readback();

			if (device_lost())
			{
				return false;
			}
		}

		const u32 offset = m_slot * label_staging_bytes + slot.label_staging_offset;
		std::memcpy(static_cast<u8*>(m_label_staging->contents()) + offset, &value, sizeof(u32));
		m_pending_labels[m_pending_count++] = address;
		slot.labels.push_back(address);
		slot.label_staging_offset += sizeof(u32);

#if MTL_DEBUG_LOGS
		// EXCISE-BEGIN label-verify-write
		// TODO(excise): level 2; the last label is verified in guest memory after feedback.
		m_diag_label_address = address;
		m_diag_label_value = value;
		// EXCISE-END label-verify-write
#endif // MTL_DEBUG_LOGS

		// TODO(excise): level 2; the labels the GPU writes instead of the CPU.
		MTL_PROBE_LATCH(2, "sync/label write/gpu");
		return true;
	}

	void command_recorder::commit_pending_labels()
	{
		// TODO(excise): level 1; block timer.
		MTL_PERF_SCOPE(1, "recorder/commit labels");

		// The GPU writes the labels when it runs this commit.  The guest is the one
		// waiting, so the RSX thread does not: the next encoder begins a fresh
		// buffer from the same allocator, and `sync_label` awaits the value this
		// commit returns.
		commit_open_buffer("label commit");
	}

	bool command_recorder::sync_label(u32 address)
	{
		bool waited = false;

		for (u32 index = 0; index < frame_slot_count; ++index)
		{
			frame_slot& slot = m_slots[index];

			bool has_address = false;
			bool uncommitted = false;

			for (u32 i = 0; i < slot.labels.size(); ++i)
			{
				if (slot.labels[i] != address)
				{
					continue;
				}

				has_address = true;
				uncommitted |= (i >= slot.committed_label_count);
			}

			if (!has_address)
			{
				continue;
			}

			if (index == m_slot && uncommitted)
			{
				// The label is in the open buffer: still staged, or flushed at a
				// pass boundary.  It has not reached the GPU, so commit the buffer
				// and await the value this commit returns.
				// TODO(excise): level 2; a guest acquire waited on a GPU label.
				MTL_PROBE_LATCH(2, "sync/label wait");

				const u64 value = commit_open_buffer("label wait");
				const u64 target = value ? value : slot.completion_value;

				if (!await_value(target, "label wait"))
				{
					mark_device_lost("a label commit did not complete", 0, loss_source::cpu_timeout);
				}
				else if (await_confirmation(target, "label wait"))
				{
					waited = true;
				}
			}
			else if (!slot_idle(slot))
			{
				// The label is in a committed buffer of this slot (or an earlier
				// slot).  A later commit of the slot proves it visible.
				// TODO(excise): level 2; a guest acquire waited on an earlier slot.
				MTL_PROBE_LATCH(2, "sync/label wait");

				if (!await_slot(slot, "label wait"))
				{
					mark_device_lost("a label commit did not complete", 0, loss_source::cpu_timeout);
				}
				else if (await_confirmation(slot.completion_value, "label wait"))
				{
					// A dropped commit had its labels replayed by the drain this
					// confirmation ran, so the guest word is now current.
					waited = true;
				}
			}

			// Every committed label of the slot is now visible: the wait above was
			// for the slot's last commit, which the serialized queue orders after
			// them all.  A label staged in the current slot's open buffer has not
			// been committed yet, so that slot keeps it.
			if (index == m_slot)
			{
				const u32 committed = std::min<u32>(slot.committed_label_count,
					static_cast<u32>(slot.labels.size()));
				slot.labels.erase(slot.labels.begin(), slot.labels.begin() + committed);
			}
			else
			{
				slot.labels.clear();
			}

			slot.committed_label_count = 0;
		}

		return waited;
	}

	void command_recorder::publish_residency()
	{
		// A buffer that names an allocation the set has not published reads zeros in
		// silence, so the set is committed before the buffer is.
		if (m_resources)
		{
			m_resources->flush_residency();
		}
	}

	void command_recorder::flush_label_writes()
	{
		if (!m_pending_count)
		{
			return;
		}

		// TODO(excise): level 1; block timer.
		MTL_PERF_SCOPE(1, "recorder/flush labels");

		// The encoder opens first: opening it can begin a new command buffer, and
		// the batch that survives that is the one this copy must encode.
		// The label batch writes guest memory, whose resource this side does not
		// name, so the barrier stays unconditional.
		MTL4::ComputeCommandEncoder* encoder = open_copy_encoder(nullptr, 0, 0);

		if (!encoder)
		{
			// The device is lost; no label can reach the guest from here.
			m_pending_count = 0;
			return;
		}

		frame_slot& slot = m_slots[m_slot];
		const u32 first = slot.label_staging_offset - m_pending_count * sizeof(u32);

		// TODO(excise): level 2; the staged source must hold the guest word.
		MTL_NOTE(2, "sync/label source addr=0x%x value=0x%x\n", m_pending_labels[0],
			*reinterpret_cast<const u32*>(static_cast<const u8*>(m_label_staging->contents()) + m_slot * label_staging_bytes + first));

		// A label is a release, so the write must not run before the work encoded
		// ahead of it.  One queue-scope barrier covers the whole batch.
		emit_queue_barrier(encoder, barrier_spec{ all_write_stages, MTL::StageBlit, MTL4::VisibilityOptionDevice, true });

		for (u32 i = 0; i < m_pending_count; ++i)
		{
			// A label page has its own import, made after the CPU mapped the page,
			// because a block import keeps the GPU on the physical page that
			// existed when it was created.  An unreadable address has no import
			// to write through; the recorded word below still lets the CPU
			// replay deliver it if this commit is dropped.
			u32 dst_offset = 0;
			MTL::Buffer* dst = resolve_label_target(m_pending_labels[i], dst_offset);

			u32 word = 0;
			std::memcpy(&word, static_cast<const u8*>(m_label_staging->contents()) +
				m_slot * label_staging_bytes + first + i * sizeof(u32), sizeof(u32));
			open_record().labels.emplace_back(m_pending_labels[i], word);

			if (!dst)
			{
				// The address was resolved when the label was staged, so this is
				// a page that moved or went away before the batch was emitted.
				// The recorded word still lets a drop replay it; losing it on a
				// commit that runs would leave the guest waiting for ever, so say
				// so instead of skipping silently.
				rsx_log.error("Metal 4: the staged label at 0x%x can no longer be resolved; the guest word may not be written",
					m_pending_labels[i]);
				continue;
			}

			encoder->copyFromBuffer(m_label_staging, m_slot * label_staging_bytes + first + i * sizeof(u32),
				dst, dst_offset, sizeof(u32));
		}

#if MTL_DEBUG_LOGS
		// TODO(excise): level 2; read the last label back inside the same command
		// buffer, so the word is what the GPU saw rather than what the guest left.
		if (m_diag_label_address && m_label_probe)
		{
			// TODO(excise): level 2; proves the readback was encoded at all.
			MTL_PROBE_LATCH(2, "sync/label probe copy");
			u32 probe_offset = 0;
			MTL::Buffer* probe_source = m_resources->label_buffer(m_diag_label_address, probe_offset);

			if (!probe_source)
			{
				probe_source = m_resources->guest_buffer_for(m_diag_label_address, sizeof(u32), probe_offset);
			}

			emit_queue_barrier(encoder, barrier_spec{ MTL::StageBlit, MTL::StageBlit, MTL4::VisibilityOptionDevice, true });

			if (probe_source)
			{
				encoder->copyFromBuffer(probe_source, probe_offset,
					m_label_probe, m_slot * sizeof(u32), sizeof(u32));
			}
		}
#endif // MTL_DEBUG_LOGS

		// TODO(excise): level 2; the labels in one batch.
		MTL_PROBE_TOTAL(2, "sync/label batch", m_pending_count);

		m_pending_count = 0;
	}

	// Apply the store plan the graph chose for the pass that is closing.  A
	// false entry is a demonstrated overwrite, so its tile never has to be
	// written; every true entry keeps the descriptor's Store (and any resolve it
	// carries).  Called before endEncoding(), the last point Metal 4 accepts a
	// store action.
	void command_recorder::apply_store_plan(MTL4::RenderCommandEncoder* encoder, const pass_graph::store_plan& plan,
		const pass_graph::pass_use& pass)
	{
		if (!encoder)
		{
			return;
		}

		// Every pass opens with StoreActionUnknown, so the action must be set
		// here for every attachment, not only for the elided ones.  A false plan
		// entry is a demonstrated overwrite (DontCare); a true entry restores the
		// store the descriptor intended, and a resolve keeps its resolve action.
		// A transient (memoryless) attachment always compiles to DontCare: it has
		// no memory to store, and the empty plan of a stale-graph close must not
		// turn it into a store either.
		auto action_for = [](bool keep, bool resolves)
		{
			if (!keep)
			{
				return MTL::StoreActionDontCare;
			}

			return resolves ? MTL::StoreActionStoreAndMultisampleResolve : MTL::StoreActionStore;
		};

		for (u32 index = 0; index < pass.color_count; ++index)
		{
			const pass_graph::attachment_use& use = pass.color[index];

			// A descriptor that already declares DontCare cannot be changed: Metal
			// treats a non-Unknown store action as final.
			if (!use.stores)
			{
				continue;
			}

			encoder->setColorStoreAction(action_for(plan.color_store[index] && !use.transient, use.resolves), use.index);
		}

		if (pass.has_depth && pass.depth.stores)
		{
			encoder->setDepthStoreAction(action_for(plan.depth_store && !pass.depth.transient, pass.depth.resolves));
		}

		if (pass.has_stencil && pass.stencil.stores)
		{
			encoder->setStencilStoreAction(action_for(plan.stencil_store && !pass.stencil.transient, pass.stencil.resolves));
		}
	}

	void command_recorder::close_encoder()
	{
		// TODO(excise): level 1; block timer.
		MTL_PERF_SCOPE(1, "recorder/close encoder");
		if (m_encoder)
		{
			// The pass about to end chooses its store actions here, while the
			// encoder is still open.  `m_pending_next_pass` is the pass that asked
			// for this boundary; null (a copy, readback, submit or frame end) keeps
			// every store.  The graph only elides a store it can prove the next pass
			// overwrites without reading.  The encoder is checked against the one
			// the graph recorded, so a stale graph can never retarget a compute
			// encoder.
			if (m_pass_graph.pass_open())
			{
				if (m_encoder == static_cast<MTL4::CommandEncoder*>(m_pass_encoder))
				{
					const pass_graph::store_plan plan = m_pass_graph.plan_boundary(m_pending_next_pass);
					apply_store_plan(m_pass_encoder, plan, m_pass_graph.open_pass_use());
				}
				else if (m_pass_encoder)
				{
					// The pass opened Unknown, so it must still be told to store
					// everything even when the graph cannot prove an overwrite.
					apply_store_plan(m_pass_encoder, pass_graph::store_plan{}, m_pass_graph.open_pass_use());
				}

				m_pass_graph.end_pass();
			}

			m_pass_encoder = nullptr;
			const bool next_is_render_pass = m_pending_next_pass != nullptr;
			m_pending_next_pass = nullptr;

#if MTL_DEBUG_LOGS
			// EXCISE-BEGIN encoder-provenance-close-encoder
			note_encoder_event(encoder_event::close_encoder, m_encoder, __builtin_return_address(0));
			// TODO(excise): level 3; one line per close, so the log carries the same
			// pointer the draw trace does and the two can be joined without the ring.
			MTL_NOTE(3, "Metal 4: close encoder %p slot %u stamp %u in flight %u",
				static_cast<void*>(m_encoder), m_slot, m_encoder_stamp,
				m_slots[m_slot].buffer_open ? 1u : 0u);
			// EXCISE-END encoder-provenance-close-encoder
#endif // MTL_DEBUG_LOGS

#if MTL_DEBUG_LOGS
			// EXCISE-BEGIN encoder-watch-trap
			// TODO(excise): level 1; the draw still holds this encoder, so ending it
			// here is the fault the run reproduces.  The stack is taken now, while
			// the culprit is on it.  Bounded to four reports.
			if (m_watched_encoder && m_encoder == m_watched_encoder)
			{
				m_watch_depth = static_cast<u32>(backtrace(m_watch_stack, static_cast<int>(encoder_watch_depth)));
				++m_watch_reports;

				if (m_watch_reports <= 4)
				{
					rsx_log.error("Metal 4: the draw's encoder %p was closed while the draw was open (draw %llu, slot %u, stamp %u, reports %u)",
						static_cast<void*>(m_encoder), m_watched_draw, m_slot, m_encoder_stamp, m_watch_reports);
					dump_encoder_events("encoder closed inside the draw");
					dump_stack("close inside the draw", m_watch_stack, m_watch_depth);
				}
			}
			// EXCISE-END encoder-watch-trap
#endif // MTL_DEBUG_LOGS

			// The encoder boundary is the backstop the rest of the backend relies on:
			// Metal 4 tracks no hazards, so once this encoder ends, nothing else in the
			// backend is obliged to reconstruct what it wrote.  StageAll includes the
			// tile stage, so a stored attachment is ordered even when the producer was
			// a render pass's tile flush.  The producer side names only the
			// stages this encoder actually wrote.
			//
			// The consumer can only be narrowed when the successor is known.
			// A submit, readback, label commit or compute open sets no pending pass,
			// and the render pass in the next command buffer or frame would then have
			// no edge at all.  Unknown therefore takes the full backstop; a known
			// render pass takes vertex, fragment and the tile load/store stage.
			const MTL::Stages consumer_stages = next_is_render_pass
				? (MTL::StageVertex | MTL::StageFragment | MTL::StageTile)
				: MTL::StageAll;
			// Metal drops a barrier for a consumer stage with no work.  If this
			// encoder recorded no draw or copy, carry its producer set (and anything
			// already carried) to the next boundary.  The next consumer then sees an
			// edge even when this encoder was an empty pass between two dispatches.
			const MTL::Stages producers = m_encoder_writes | m_carried_producers;
			emit_producer_barrier(m_encoder,
				barrier_spec{ producers, consumer_stages, MTL4::VisibilityOptionDevice, true });

			// The next pass may be empty, and Metal drops a barrier into an empty pass,
			// so its close must re-emit this encoder's writes.  An inherited producer
			// is ordered only if this encoder ran the same stage, so the stage mask
			// travels, not a bool: a blit encoder does not order what a draw wrote.
			m_carried_producers = carried_producers_after_close(m_encoder_writes, m_carried_producers,
				m_encoder_used, next_is_render_pass);
			m_encoder_used = 0;

			if (m_debug_group_open)
			{
				m_encoder->popDebugGroup();
				m_debug_group_open = false;
			}

			m_encoder->endEncoding();
			m_encoder = nullptr;
			++m_encoder_generation;
		}

		m_compute_encoder = nullptr;
		m_copy_write_count = 0;
		m_copy_writes_overflow = false;
		m_copy_read_count = 0;
		m_copy_reads_overflow = false;
		m_pending_next_pass = nullptr;
		m_pass_encoder = nullptr;
	}

	u64 command_recorder::commit_slot(frame_slot& slot, u32 index, MTL4::CommandBuffer* buffer, const char* what)
	{
		stats::get().commits.fetch_add(1, std::memory_order_relaxed);
		// The feedback ring is drained on this thread, so a commit does not
		// run ahead of a failure the previous one already reported.
		drain_feedback();
		// Every commit owns a record even when it carried no surface write and
		// no label: its confirmation is what proves the absence of a drop at
		// that value, and a commit with nothing else to track would otherwise
		// have no ledger entry to confirm.
		open_record();
		// TODO(excise): level 1; block timer.
		MTL_PERF_SCOPE(1, "recorder/commit slot");
		// A commit takes its own options, and Metal keeps them until the feedback is
		// delivered, so one instance serves one commit (Apple, MTL4CommitOptions and
		// MTL4CommandQueue::commit; KK builds one per submit in kk_queue_commit).  A
		// reused instance delivers feedback for its first commit alone, which leaves
		// the slot in flight and stops the frame ring.
		//
		// The submit record is published before the commit, not after it.  Metal can
		// deliver a failed commit's feedback from inside m_queue->commit(), while
		// the completion counter still holds the previous value and the old code had
		// not written the record yet.  That is why a failed present commit appeared
		// as "0 pending" and its wait target's work was never dumped.
		const u64 completion = m_completion_sequence + 1;
		// EXCISE-BEGIN fault-witness-wait-commit
		const u64 wait_value = m_pending_wait_value.exchange(0, std::memory_order_relaxed);
		auto* const wait_event = m_pending_wait_event.exchange(nullptr, std::memory_order_relaxed);
		const u64 wait_signaled_issue = m_pending_wait_signaled.exchange(0, std::memory_order_relaxed);
		const u64 wait_signaled_commit = wait_event ? wait_event->signaledValue() : 0;
		// EXCISE-END fault-witness-wait-commit
		// EXCISE-BEGIN fault-witness-drawable-wait
		const u64 drawable = m_pending_drawable.exchange(0, std::memory_order_relaxed);
		const u64 drawable_id = m_pending_drawable_id.exchange(0, std::memory_order_relaxed);
		const u32 drawable_wait = m_pending_drawable_wait.exchange(0, std::memory_order_relaxed);
		// EXCISE-END fault-witness-drawable-wait
		// EXCISE-BEGIN fault-witness-present-source
		const u64 source = m_pending_source.exchange(0, std::memory_order_relaxed);
		const u64 source_value = m_pending_source_value.exchange(0, std::memory_order_relaxed);
		// EXCISE-END fault-witness-present-source

		{
			const u32 cursor = m_recent_submit_cursor.load(std::memory_order_relaxed);
			recent_submit& recent = m_recent_submits[cursor];

			recent.upload.store(slot.upload_offset, std::memory_order_relaxed);
			recent.capacity.store(slot.upload_capacity, std::memory_order_relaxed);
			recent.submitted_ns.store(static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
				std::chrono::steady_clock::now().time_since_epoch()).count()), std::memory_order_relaxed);
			recent.index.store(index, std::memory_order_relaxed);
			recent.buffer.store(slot.buffer_index, std::memory_order_relaxed);
			// EXCISE-BEGIN encoder-provenance-stamp
			recent.stamps.store(m_encoder_stamp, std::memory_order_relaxed);
			// EXCISE-END encoder-provenance-stamp
			recent.labels.store(static_cast<u32>(slot.labels.size()), std::memory_order_relaxed);
			// EXCISE-BEGIN fault-witness-summary-commit
			// The commit's own workload, copied before the next buffer resets it.
			recent.draws.store(slot.buffer_draws, std::memory_order_relaxed);
			recent.interpreter_draws.store(slot.buffer_interpreter_draws, std::memory_order_relaxed);
			recent.heaviest_draw.store(slot.buffer_heaviest_draw, std::memory_order_relaxed);
			recent.heaviest_vertices.store(slot.buffer_heaviest_vertices, std::memory_order_relaxed);
			recent.heaviest_instances.store(slot.buffer_heaviest_instances, std::memory_order_relaxed);
			recent.heaviest_span.store(slot.buffer_heaviest_span, std::memory_order_relaxed);
			recent.heaviest_vp.store(slot.buffer_heaviest_vp, std::memory_order_relaxed);
			recent.heaviest_fp.store(slot.buffer_heaviest_fp, std::memory_order_relaxed);
			slot.buffer_draws = 0;
			slot.buffer_interpreter_draws = 0;
			slot.buffer_heaviest_draw = 0;
			slot.buffer_heaviest_vertices = 0;
			slot.buffer_heaviest_instances = 0;
			slot.buffer_heaviest_span = 0;
			slot.buffer_heaviest_vp = 0;
			slot.buffer_heaviest_fp = 0;
			// EXCISE-END fault-witness-summary-commit
			// EXCISE-BEGIN fault-witness-wait-commit
			recent.wait_value.store(wait_value, std::memory_order_relaxed);
			recent.wait_signaled_issue.store(wait_signaled_issue, std::memory_order_relaxed);
			recent.wait_signaled_commit.store(wait_signaled_commit, std::memory_order_relaxed);
			recent.wait_event.store(wait_event, std::memory_order_relaxed);
			// EXCISE-END fault-witness-wait-commit
			// EXCISE-BEGIN fault-witness-drawable-wait
			recent.drawable.store(drawable, std::memory_order_relaxed);
			recent.drawable_id.store(drawable_id, std::memory_order_relaxed);
			recent.drawable_wait.store(drawable_wait, std::memory_order_relaxed);
			// EXCISE-END fault-witness-drawable-wait
			// EXCISE-BEGIN fault-witness-present-source
			recent.source.store(source, std::memory_order_relaxed);
			recent.source_value.store(source_value, std::memory_order_relaxed);
			// EXCISE-END fault-witness-present-source
			recent.gpu_start.store(0.0, std::memory_order_relaxed);
			recent.gpu_end.store(0.0, std::memory_order_relaxed);
			recent.failed.store(0, std::memory_order_relaxed);
			recent.what.store(what, std::memory_order_relaxed);
			recent.value.store(completion, std::memory_order_release);

			m_recent_submit_cursor.store((cursor + 1u) % recent_submit_count, std::memory_order_release);
		}

		MTL4::CommitOptions* options = nullptr;

		{
			// TODO(excise): level 1; block timer.
			MTL_PERF_SCOPE(1, "recorder/commit slot/options");
			options = MTL4::CommitOptions::alloc()->init();

			// The block captures the owner, not the recorder, so it can outlive
			// shutdown without dereferencing freed state.
			std::shared_ptr<feedback_owner> owner = m_feedback;

			if (owner)
			{
				owner->in_flight.fetch_add(1, std::memory_order_acq_rel);
				options->addFeedbackHandler([owner, index, what, completion, epoch = m_queue_epoch.load(std::memory_order_relaxed)](MTL4::CommitFeedback* feedback)
					{
						{
							std::lock_guard lock(owner->lock);

							if (owner->recorder)
							{
								owner->recorder->post_feedback(index, feedback, what, completion, epoch);
							}
						}

						owner->in_flight.fetch_sub(1, std::memory_order_acq_rel);
					});
			}
		}

		const MTL4::CommandBuffer* buffers[] = {buffer};

		{
			// TODO(excise): level 1; block timer.
			MTL_PERF_SCOPE(1, "recorder/commit slot/queue commit");
			m_queue->commit(buffers, 1, options);
		}

		options->release();

		// The queue signals the event after this commit's work, so one monotone
		// value per commit tells the CPU when the slot has run.  This is the only
		// completion point the waits use; the feedback handler stays for the
		// commit-diagnostic counters and the query gate.
		++m_completion_sequence;
		slot.completion_value = completion;
		m_queue->signalEvent(m_completion_event, completion);

		// TODO(excise): level 3; the submit trace.  It is a trace, not the failure
		// record: the ring above is what survives a long run.
		MTL_NOTE(3, "Metal 4: submit %llu at slot %u, buffer %u, stamps %u, labels %u, upload %llu of %llu",
			static_cast<unsigned long long>(completion), index, slot.buffer_index, m_encoder_stamp,
			static_cast<u32>(slot.labels.size()),
			static_cast<unsigned long long>(slot.upload_offset),
			static_cast<unsigned long long>(slot.upload_capacity));

		// EXCISE-BEGIN submit-watchdog-commit
		// A probe-only watchdog: a check of the oldest in-flight submit, never a
		// wait on this one, so turning it on does not serialize the submit path
		// The next commit or frame begin reports a hang that outlives the
		// budget, and the ring above names what was in flight.
		check_submit_watchdog();
		// EXCISE-END submit-watchdog-commit

		// A new commit becomes the open one, and anything the timeline has
		// already passed is retired here rather than at the next frame begin.
		m_resources->set_open_commit_value(m_completion_sequence + 1);
		m_resources->collect_releases(m_completion_event->signaledValue());

		// TODO(excise): level 1; running total.
		MTL_PERF_COUNT(1, "recorder/commits", 1);
		return completion;
	}

	command_recorder::recent_submit* command_recorder::find_recent_submit(u64 value)
	{
		for (recent_submit& recent : m_recent_submits)
		{
			if (recent.value.load(std::memory_order_acquire) == value)
			{
				return &recent;
			}
		}

		return nullptr;
	}

	// The producer half.  Metal's dispatch thread may not touch RSX state
	// (the submit ring, the witness rings, the queue latch, the log), so it copies
	// the feedback into the lock-free ring and returns.  The error classification
	// and its underlying text are read here, while the error object is still
	// valid; everything else happens on the thread that drains the ring.
	void command_recorder::post_feedback(u32 index, MTL4::CommitFeedback* feedback, const char* what, u64 completion, u32 epoch)
	{
		// TODO(excise): level 1; running total.
		MTL_PERF_COUNT(1, "recorder/feedback events", 1);
		// TODO(excise): level 2; the commit feedback arrived (area M session classifier).
		MTL_PROBE_LATCH(2, "frame/feedback delivered");

		const u32 head = m_feedback_head.load(std::memory_order_relaxed);
		const u32 next = (head + 1) % feedback_record_count;

		if (next == m_feedback_tail.load(std::memory_order_acquire))
		{
			// The RSX thread has not drained a whole ring.  A dropped success
			// record still owes its confirmation, and a dropped fault record
			// can be the one that advances completion and ends a wait: losing
			// it silently would strand that waiter until the long timeout.
			// Remember the most severe dropped fault, and the highest dropped
			// success; drain_feedback classifies the fault and confirms the
			// success as if its record had arrived.
			m_overflow_reports.fetch_add(1, std::memory_order_relaxed);

			NS::Error* const error = feedback->error();
			std::string detail;
			const gpu_fault fault = error ? classify_gpu_fault(error, detail) : gpu_fault::none;

			if (fault != gpu_fault::none)
			{
				std::lock_guard lock(m_overflow_lock);

				if (!m_overflow.present ||
					gpu_fault_severity(fault) > gpu_fault_severity(static_cast<gpu_fault>(m_overflow.fault)))
				{
					m_overflow = { true, static_cast<u32>(fault), index, epoch, completion, error->code(), 0 };
				}
			}
			else
			{
				// A successful commit whose feedback record did not fit.  There
				// is no failure to classify, but its confirmation is still owed
				// to the ledger.
				std::lock_guard lock(m_overflow_lock);
				m_overflow.success_completion = std::max(m_overflow.success_completion, completion);
			}

			return;
		}

		feedback_record& record = m_feedback_records[head];
		record.index = index;
		record.epoch = epoch;
		record.value = completion;
		record.what = what;
		record.gpu_start = feedback->GPUStartTime();
		record.gpu_end = feedback->GPUEndTime();
		record.fault = 0;
		record.code = 0;
		record.message[0] = '\0';
		record.underlying[0] = '\0';

		if (NS::Error* const error = feedback->error())
		{
			std::string detail;
			record.fault = static_cast<u32>(classify_gpu_fault(error, detail));
			record.code = error->code();

			if (NS::String* const description = error->localizedDescription())
			{
				std::snprintf(record.message, sizeof(record.message), "%s",
					description->utf8String() ? description->utf8String() : "no description");
			}
			else
			{
				std::snprintf(record.message, sizeof(record.message), "no description");
			}

			std::snprintf(record.underlying, sizeof(record.underlying), "%s", detail.c_str());
		}

		m_feedback_head.store(next, std::memory_order_release);
	}

	void command_recorder::drain_feedback()
	{
#ifndef NDEBUG
		const auto self = std::this_thread::get_id();
		if (m_feedback_owner == std::thread::id{})
		{
			m_feedback_owner = self;
		}
		ensure(m_feedback_owner == self, "Metal 4: feedback ring drained from two threads");
#endif

		u32 tail = m_feedback_tail.load(std::memory_order_relaxed);
		u32 head = m_feedback_head.load(std::memory_order_acquire);

		while (tail != head)
		{
			process_feedback(m_feedback_records[tail]);
			tail = (tail + 1) % feedback_record_count;
			m_feedback_tail.store(tail, std::memory_order_release);
			head = m_feedback_head.load(std::memory_order_acquire);
		}

		// Faults dropped while the ring was full never got a record.  Classify
		// the worst of them now, under the epoch it was submitted in, so the
		// usual stale-epoch guard still applies and a waiter on its commit is
		// released instead of waiting out the long timeout.
		//
		// The record is the only state.  A separate "something was dropped"
		// flag would be cleared before this read, so an overflow landing between
		// the two would have its record consumed by this drain and its flag left
		// set over an empty record: the next drain would then classify nothing,
		// which is the stranding this exists to prevent.
		overflow_record dropped_src;

		{
			std::lock_guard lock(m_overflow_lock);
			dropped_src = m_overflow;
			m_overflow = {};
		}

		{
			if (dropped_src.present && dropped_src.fault != static_cast<u32>(gpu_fault::none))
			{
				feedback_record dropped{};
				dropped.index = dropped_src.index;
				dropped.epoch = dropped_src.epoch;
				dropped.fault = dropped_src.fault;
				dropped.value = dropped_src.completion;
				dropped.code = dropped_src.code;
				dropped.what = "dropped-feedback";
				std::snprintf(dropped.message, sizeof(dropped.message), "%s",
					"feedback ring overflowed and this fault record was dropped; classified from the worst dropped error");

				rsx_log.error("Metal 4: %s recorder classifying the worst fault dropped by a feedback ring overflow", m_debug_name);
				process_feedback(dropped);
			}
		}

		// Successful records dropped by the same overflow owe only their
		// confirmation.  The ring above is drained first, so every fault at or
		// below the watermark has already been classified.
		if (dropped_src.success_completion)
		{
			confirm_through(dropped_src.success_completion);
		}

		if (const u32 dropped = m_overflow_reports.exchange(0, std::memory_order_relaxed))
		{
			rsx_log.error("Metal 4: %s recorder feedback ring overflowed; %u commit feedback record(s) dropped",
				m_debug_name, dropped);
		}
	}

	void command_recorder::process_feedback(const feedback_record& record)
	{
		// TODO(excise): level 1; block timer.
		MTL_PERF_SCOPE(1, "recorder/feedback");

		const u32 index = record.index;
		const char* const what = record.what;
		const u64 completion = record.value;
		const f64 gpu_start = record.gpu_start;
		const f64 gpu_end = record.gpu_end;

		// The record is published before the commit, so this also resolves a
		// feedback delivered synchronously from inside m_queue->commit().  The GPU
		// timing is stored on it either way: a start of zero means the commit never
		// began, which separates a wait that was never satisfied from work of its
		// own that ran too long.
		recent_submit* const recent = find_recent_submit(completion);

		if (recent)
		{
			recent->gpu_start.store(gpu_start, std::memory_order_relaxed);
			recent->gpu_end.store(gpu_end, std::memory_order_relaxed);

			// The system abandons a cross-queue wait after about four
			// seconds.  The dependent commit then starts with the waited timeline
			// still behind it and runs on incomplete data, with no error.  Detect
			// it from the feedback and flag the commit, so its outputs are treated
			// as dirty instead of silently wrong.
			const u64 wait = recent->wait_value.load(std::memory_order_relaxed);
			MTL::SharedEvent* const event = recent->wait_event.load(std::memory_order_relaxed);
			const u64 submitted_ns = recent->submitted_ns.load(std::memory_order_relaxed);
			const f64 start = gpu_start;

			if (wait && event && submitted_ns && start > 0.0)
			{
				const f64 submitted = static_cast<f64>(submitted_ns) * 1e-9;

				if (start - submitted >= 3.9 && event->signaledValue() < wait)
				{
					recent->unsynchronised.store(1, std::memory_order_relaxed);
					note_dropped(completion);

					// Never downgrade a pending hang or ignored fault to this one.
					queue_fault none = queue_fault::none;
					m_queue_fault.compare_exchange_strong(none, queue_fault::unsynchronised, std::memory_order_acq_rel);

					const u32 count = m_unsynchronised_commits.fetch_add(1, std::memory_order_acq_rel) + 1;

					// One line per run: this is a driver/OS escalation, not a
					// per-commit event.
					if (count == 1)
					{
						rsx_log.error("Metal 4: a cross-queue wait was abandoned after %.1f s (waiting for %llu, event at %llu); the dependent commit ran unsynchronised",
							start - submitted, static_cast<unsigned long long>(wait),
							static_cast<unsigned long long>(event->signaledValue()));
					}
				}
			}
		}

		if (record.fault)
		{
			// Feedback from a queue a recovery already replaced must not
			// classify as a new fault or retrigger recovery.
			if (!feedback_from_current_epoch(record.epoch, m_queue_epoch.load(std::memory_order_relaxed)))
			{
				rsx_log.notice("Metal 4: ignoring fault feedback from queue epoch %u (current %u) for the %s commit on slot %u",
					record.epoch, m_queue_epoch.load(std::memory_order_relaxed), what && *what ? what : "unnamed", index);
				return;
			}

			if (recent)
			{
				recent->failed.store(1, std::memory_order_relaxed);
				// EXCISE-BEGIN fault-witness-error-time
				// Snapshot the waited event at the instant the error arrived.  The
				// dump is read long afterwards, so its `now` cannot say whether the
				// wait was satisfied while the commit was already faulting.
				if (MTL::SharedEvent* const event = recent->wait_event.load(std::memory_order_relaxed))
				{
					recent->signaled_at_error.store(event->signaledValue(), std::memory_order_relaxed);
				}

				recent->error_ns.store(static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
					std::chrono::steady_clock::now().time_since_epoch()).count()), std::memory_order_relaxed);
				// EXCISE-END fault-witness-error-time
			}

			// TODO(excise): level 2; the commit failed (area F, Metal faults).
			MTL_PROBE_LATCH(2, "fault/commit failed");

			const char* const message = record.message;
			const NS::Integer code = record.code;

			// The fault was classified on the feedback thread, while the error
			// object was valid; the classification and its underlying text travel in
			// the mailbox.  A GPU fault is never deferred.
			const std::string underlying_detail = record.underlying;
			gpu_fault fault = static_cast<gpu_fault>(record.fault);

			// A cross-queue wait that outlives the driver's patience fails the
			// dependent commit with the same timeout a hang reports, so the code
			// alone cannot tell them apart.  The wait record can: if this commit was
			// waiting for a value the event has still not reached, the driver gave up
			// on the edge, and what ran was unsynchronised work rather than hung
			// work.  Measured on an A18 Pro, the error arrives at 5.001 s, so a
			// merely slow present would otherwise be reported as a GPU hang and
			// rebuild the queue.
			if (fault == gpu_fault::hang && recent)
			{
				const u64 wait = recent->wait_value.load(std::memory_order_relaxed);
				MTL::SharedEvent* const waited = recent->wait_event.load(std::memory_order_relaxed);

				if (wait && waited && waited->signaledValue() < wait)
				{
					fault = gpu_fault::wait_timeout;
					recent->unsynchronised.store(1, std::memory_order_relaxed);
					note_dropped(completion);

					// Never downgrade a pending hang or ignored fault to this one.
					queue_fault none = queue_fault::none;
					m_queue_fault.compare_exchange_strong(none, queue_fault::unsynchronised, std::memory_order_acq_rel);

					const u32 count = m_unsynchronised_commits.fetch_add(1, std::memory_order_acq_rel) + 1;

					if (count == 1)
					{
						rsx_log.error("Metal 4: a cross-queue wait timed out (waiting for %llu, event at %llu); the dependent commit is unsynchronised, not hung",
							static_cast<unsigned long long>(wait),
							static_cast<unsigned long long>(waited->signaledValue()));
					}
				}
			}

			static constexpr const char* fault_names[] = { "none", "other", "wait-timeout", "hang", "ignored", "revoked", "removed", "oom" };
			const char* fault_name = fault_names[static_cast<u32>(fault)];

			// A GPU error is not a completed commit.  The completion event is
			// still advanced past a recoverable one, so no waiter blocks forever,
			// and the drop is recorded in the ledger, which every result reader
			// consults before trusting the timeline (labels, readback, ZCULL,
			// surface invalidation).  Metal's own text goes into the reason:
			// the fatal line is the one that reaches the log even when the process is
			// killed before the error line flushes, and a generic reason there hid
			// the cause of a stall entirely.  The submitter is named for the same
			// reason: without it a hang is an anonymous commit.
			std::string reason = "the ";
			reason += (what && *what) ? what : "unnamed";
			reason += " commit on slot " + std::to_string(index);
			// EXCISE-BEGIN fault-witness-reason-name
			reason += " of the ";
			reason += m_debug_name;
			reason += " recorder";
			// EXCISE-END fault-witness-reason-name
			reason += " reported a GPU error (code " + std::to_string(static_cast<long long>(code)) + "): ";
			reason += message;

			// The classification and the underlying error, so an ignored
			// queue is distinguishable from a hang in the fatal line.
			reason += " [fault ";
			reason += fault_name;
			reason += "]";

			if (!underlying_detail.empty())
			{
				reason += " [underlying: ";
				reason += underlying_detail;
				reason += "]";
			}

			// MTL4CommandQueueErrorTimeout is 1.  A timeout is
			// not a bad resource: the commit ran past the system's GPU time limit,
			// which on a present queue that waits on another queue means the waited
			// timeline never advanced.
			if (code == 1)
			{
				reason += " [timeout: the GPU did not finish this commit within the system limit]";
			}

			u64 loss_wait_value = 0;
			// EXCISE-BEGIN fault-witness-wait-target-report
			// The exact wait this commit carried, and the waited event's progress
			// when the wait was issued, when the commit was made, and when the error
			// arrived.  The three values distinguish a stale wait from one that was
			// still ahead at commit, which the old single "last wait" line could not.
			//
			// `loss_wait_value` is declared outside the range: the loss call
			// below is production and still takes the value as its witness argument,
			// which is zero in a release build.
			loss_wait_value = m_last_wait_value.load(std::memory_order_relaxed);

			if (recent)
			{
				loss_wait_value = recent->wait_value.load(std::memory_order_relaxed);
				MTL::SharedEvent* const event = recent->wait_event.load(std::memory_order_relaxed);
				const u64 issue = recent->wait_signaled_issue.load(std::memory_order_relaxed);
				const u64 commit = recent->wait_signaled_commit.load(std::memory_order_relaxed);
				const u64 now = event ? event->signaledValue() : 0;

				reason += " [commit " + std::to_string(static_cast<unsigned long long>(completion));

				if (loss_wait_value)
				{
					reason += " waited for " + std::to_string(static_cast<unsigned long long>(loss_wait_value));
					reason += ", waited event issue/commit/now " + std::to_string(static_cast<unsigned long long>(issue));
					reason += "/" + std::to_string(static_cast<unsigned long long>(commit));
					reason += "/" + std::to_string(static_cast<unsigned long long>(now));
					reason += (commit >= loss_wait_value) ? " (already reached at commit)" : " (still ahead at commit)";
				}

				// EXCISE-BEGIN fault-witness-drawable-wait
				const u32 drawable_wait = recent->drawable_wait.load(std::memory_order_relaxed);

				if (drawable_wait)
				{
					reason += ", drawable " + std::to_string(static_cast<unsigned long long>(recent->drawable.load(std::memory_order_relaxed)));
					reason += " id " + std::to_string(static_cast<unsigned long long>(recent->drawable_id.load(std::memory_order_relaxed)));
					reason += " wait queued";
				}
				// EXCISE-END fault-witness-drawable-wait

				// EXCISE-BEGIN fault-witness-present-source
				const u64 source = recent->source.load(std::memory_order_relaxed);

				if (source)
				{
					reason += ", source " + std::to_string(static_cast<unsigned long long>(source));
					reason += " filled by " + std::to_string(static_cast<unsigned long long>(recent->source_value.load(std::memory_order_relaxed)));
				}
				// EXCISE-END fault-witness-present-source

				// EXCISE-BEGIN fault-witness-error-time
				const u64 signaled_at_error = recent->signaled_at_error.load(std::memory_order_relaxed);

				if (signaled_at_error)
				{
					reason += ", waited event at error " + std::to_string(static_cast<unsigned long long>(signaled_at_error));
				}
				// EXCISE-END fault-witness-error-time

				const f64 gpu_start = recent->gpu_start.load(std::memory_order_relaxed);
				const f64 gpu_end = recent->gpu_end.load(std::memory_order_relaxed);
				reason += ", gpu ";

				if (gpu_start > 0.0)
				{
					reason += "started at " + std::to_string(gpu_start);
					reason += (gpu_end > gpu_start) ? ", finished" : ", did not finish";
				}
				else
				{
					reason += "never started";
				}

				reason += "]";
			}
			else if (loss_wait_value)
			{
				reason += " [no submit record for the failed commit; last cross-queue wait for value " +
					std::to_string(static_cast<unsigned long long>(loss_wait_value)) + "]";
			}
			// EXCISE-END fault-witness-wait-target-report

			// The failed commit is the only place the fault can be, so its slot
			// selects the draws and encoder opens the witness keeps.
			// EXCISE-BEGIN fault-witness-dump
			dump_fault_witness(index);
			// EXCISE-END fault-witness-dump

			// The fault policy.  A hang kills one commit; a second hang inside
			// the window is the driver's own escalation, and after two or three of
			// them a queue rejects every commit in microseconds.  An ignored queue
			// therefore has to be replaced, not the device.  A revoked or removed
			// device, and an allocation failure, are final.  In every recoverable
			// case the completion event is advanced past the dropped commit, because
			// the dead queue never signals it and every waiter would block for ever.
			bool latch = false;

			switch (fault)
			{
			case gpu_fault::hang:
			{
				const u64 now_ns = static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
					std::chrono::steady_clock::now().time_since_epoch()).count());
				const u64 previous = m_last_hang_ns.exchange(now_ns, std::memory_order_acq_rel);
				constexpr u64 repeat_window_ns = 5'000'000'000ull;
				const bool repeated = hang_is_a_repeat(previous, now_ns, repeat_window_ns);

				note_dropped(completion);
				advance_completion(completion);
				m_queue_fault.store(repeated ? queue_fault::ignored : queue_fault::hang, std::memory_order_release);
				rsx_log.error("%s", reason.c_str());
				break;
			}
			case gpu_fault::wait_timeout:
				// The queue is healthy; the wait expired, not the GPU.  Advance the
				// completion past the dropped commit because it never signalled, and
				// leave the queue and its hang window alone: this is the unsynchronised
				// case already recorded on the submit, not a fault to recover from.
				advance_completion(completion);
				rsx_log.error("%s", reason.c_str());
				break;
			case gpu_fault::ignored:
				note_dropped(completion);
				advance_completion(completion);
				m_queue_fault.store(queue_fault::ignored, std::memory_order_release);
				rsx_log.error("%s", reason.c_str());
				break;
			case gpu_fault::access_revoked:
			case gpu_fault::removed:
			case gpu_fault::oom:
				rsx_log.error("%s", reason.c_str());
				latch = true;
				break;
			default:
				// An unclassified error is still a dropped commit and still leaves a
				// waiter behind, so it takes the recoverable path.
				note_dropped(completion);
				advance_completion(completion);
				m_queue_fault.store(queue_fault::ignored, std::memory_order_release);
				rsx_log.error("%s", reason.c_str());
				break;
			}

			if (latch)
			{
				mark_device_lost(reason.c_str(), loss_wait_value, loss_source::gpu_feedback);
			}

			// The error report has been fully applied: the drop, its labels and
			// its completion advance are all in the ledger before any waiter is
			// allowed to trust this value.
			confirm_record(completion);
			return;
		}

		// EXCISE-BEGIN feedback-lag
		if (gpu_end > 0.0)
		{
			// TODO(excise): level 1; instantaneous value.
			MTL_PERF_GAUGE(1, "recorder/feedback lag us", (debug_now_seconds() - gpu_end) * 1e6);
		}
		// EXCISE-END feedback-lag

		// TODO(excise): temporary diagnostic; the frame's GPU execution and the time
		// it queued behind earlier frames tell a GPU-bound frame from a display-bound
		// one, which the present rows alone cannot.
		if (gpu_end > gpu_start && gpu_start > 0.0)
		{
			// TODO(excise): level 1; instantaneous value.
			MTL_PERF_GAUGE(1, "frame/gpu us", (gpu_end - gpu_start) * 1e6);
			// The commit stamp is written by this thread before the commit, so it is
			// read once here and not taken as a plain value on another thread.
			const f64 committed = m_slots[index].diagnostic_commit_time.load(std::memory_order_relaxed);
			// TODO(excise): level 1; instantaneous value.
			MTL_PERF_GAUGE(1, "frame/gpu wait us", (gpu_start - committed) * 1e6);
		}

		// TODO(excise): level 4; deep-probe line.
		MTL_NOTE(4, "Metal 4: feedback for slot %u: gpu %.3f..%.3f, commit %.3f, start lag %.3f, delivery lag %.3f",
			index, gpu_start, gpu_end,
			m_slots[index].diagnostic_commit_time.load(std::memory_order_relaxed),
			gpu_start - m_slots[index].diagnostic_commit_time.load(std::memory_order_relaxed),
			debug_now_seconds() - gpu_end);

		// The feedback is the error and timing channel; completion is the timeline
		// value the queue signals.  This success record also confirms the commit,
		// so a waiter that only saw the event may now trust the ledger.
		confirm_record(completion);
	}

	bool command_recorder::ring_idle() const
	{
		for (const frame_slot& slot : m_slots)
		{
			if (!slot_idle(slot))
			{
				return false;
			}
		}

		return true;
	}
}

#endif // RSX_ENABLE_METAL4
