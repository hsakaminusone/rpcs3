#pragma once

#include "util/types.hpp"
#include "MTLAvailability.h"
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

// Metal 4 backend port surface.
#ifdef RSX_ENABLE_METAL4

#include "Metal/Metal.hpp"
#include "MTLDeviceLifecycle.h"

namespace rsx
{
	struct backend_configuration;
	enum class problem_severity : u8;
}

namespace mtl
{
	// The drawable ring bounds the frame slots.  The
	// recorder, the resource residency and the per-draw ABI rings all size to it.
	// This is the maximum; the live count is active_frame_slot_count().
	constexpr u32 frame_slot_count = 3;

	// How many of the slots rotate.  The per-slot rings are sized to the maximum
	// either way, so lowering it costs a slot of memory and saves a frame of
	// latency (the "Metal Frames In Flight" setting).  Read only at init: the
	// setting is static and both the recorder and the resource manager latch it
	// 
	u32 active_frame_slot_count();

	// Metal reads its debug layer from the environment when the first
	// device is created.  The launcher calls this before any thread exists, so
	// the environment is never mutated while another thread may read it.
	void apply_debug_layer_environment();

	struct features
	{
		bool metal4_family = false; // GPUFamilyMetal4 probe result
		bool compiler_ok = false;   // a compiler exists for this device (exactly one)
		// The native depth-bounds test exists from GPU family Apple10 (M5 /
		// A19).  On Apple9 the emulated compare keeps its depth mirror; where this
		// is set the bounds are also applied to the encoder, so the draw no longer
		// depends on the mirror for the test itself.
		bool native_depth_bounds = false;
	};

	// The RSX address space is 32-bit, so the guest projection is 4 GiB.
	constexpr u64 guest_address_space = 0x1'0000'0000;

	// The guest XDR projection.  One no-copy buffer covers the whole
	// guest address space, so a guest address is a buffer offset.  The buffer is the
	// unprotected mirror (vm::g_sudo_addr): the no-copy import requires every page
	// writable, and the protected guest view is not.
	struct guest_window
	{
		MTL::Buffer* buffer = nullptr;
		MTL::GPUAddress gpu_address = 0;

		bool valid() const { return buffer != nullptr; }
	};

	// Set when a shader-job shutdown timed out and the link worker could not be
	// stopped.  The worker still holds a compiler and program addresses, so a
	// later init must not create a second device beside it.
	extern std::atomic<bool> g_abandoned_worker;

	// Bump on any change to the MSL/GLSL the backend emits, so a stale archive is
	// never loaded for a build that generates different code.
	//
	// The math-mode ID is part of the cache key, and ID 1 used to mean
	// "Safe" before it came to mean "Fast".  A version bump is what separates
	// the two, because the IDs themselves cannot be renumbered without another
	// collision.
	// Bump when a shader-control bit or the generated program key changes shape,
	// so a stale shaders_cache/metal cannot keep an incompatible program.
	// Bump whenever any shader generator (MSL emitter, GLSL decompilers, interpreters) changes its output.
	constexpr u32 MTL_GENERATOR_VERSION = 8;

	// Source fingerprint of the generators, supplied by the build.  Parts of
	// the key below that content hashes cannot see (the version literal above
	// is bumped by hand) need this so a generator change always busts the
	// archive, including in release builds that carry no commit hash.
#ifndef MTL_GENERATOR_FP
#define MTL_GENERATOR_FP "nogeneratedfp"
#endif

	// The part of a cache key that changes the generated code: the generator
	// version, the math mode, and whether vertex position invariance is on.  A
	// development build also folds in its commit, so an emitter change between
	// commits never reuses the previous build's binaries.
	std::string code_generation_key();

	// The hard allocation cap: 95% of the recommended working set.  Past it the
	// driver can overcommit the GPU address space into a kernel panic instead of
	// an allocation failure (the KosmicKrisp cap), so new heaps are refused
	// before the periodic severity check would next run.
	inline bool allocation_fits_working_set(u64 allocated, u64 recommended, u64 bytes)
	{
		const u64 cap = recommended - recommended / 20; // 95%
		return allocated + bytes <= cap;
	}

	// Whether an allocation of this storage mode counts against the cap.
	// Memoryless storage lives in tile memory with no backing allocation, so
	// refusing it would free nothing.
	inline bool allocation_counts_against_cap(MTL::StorageMode mode)
	{
		return mode != MTL::StorageMode::StorageModeMemoryless;
	}

	// The pool-size multiplier for a device's recommended working set.  The
	// small tier (the 8 GB class) keeps today's sizes exactly; larger tiers
	// scale the heap blocks, spill budget and readback pool up with the
	// machine.  Every scaled size stays under the allocation cap above.
	inline u32 memory_tier_multiplier(u64 working_set_bytes)
	{
		if (working_set_bytes > (48ull << 30))
		{
			return 4;
		}

		if (working_set_bytes > (12ull << 30))
		{
			return 2;
		}

		return 1;
	}

	// Whether a trim freed less than five percent of what the cache held.
	// A trim that frees that little twice in a row is not converging, which
	// is the state the fatal escalation exists for.
	inline bool trim_freed_little(u64 freed, u64 before)
	{
		return before == 0 || freed * 20 < before;
	}

	// Whether fatal pressure may escalate to a destructive sweep: the trim
	// has already failed to converge twice, and the operating system itself
	// reports critical pressure.  Either condition alone keeps the ordinary
	// trim cadence, because a steady scene above budget would otherwise
	// re-upload its sections every check.
	inline bool pressure_escalation_warranted(u32 low_yield_fatal_trims, bool system_critical)
	{
		return low_yield_fatal_trims >= 2 && system_critical;
	}

	// One MTL::Device + one MTL4::CommandQueue + one MTL4::Compiler
	//
	class device
	{
	public:
		// Null on gate or probe failure; callers must treat that as "backend absent".
		static std::unique_ptr<device> create();
		~device();

		// Performance-core count (0 when the host does not report one).  A
		// 2P+4E machine has two fast cores shared by the PPU/SPU threads, so a
		// device-wide compile pool would take both and starve them.
		static u32 performance_core_count();

		MTL::Device* dev() const { return m_device; }
		MTL4::CommandQueue* queue() const { return m_queue; }

		// The present side's queue when it runs on its own thread.  A drawable
		// wait on this queue then stalls only the present side, not the RSX
		// thread's commits, and the present side waits on the RSX completion event
		// for the frame it composes.
		MTL4::CommandQueue* present_queue() const { return m_present_queue; }

		// Replace a queue the GPU stopped accepting.  An ignored queue fails
		// every later commit in microseconds while a fresh one in the same process
		// works, so the backend recovers by rebuilding the queue, never the device.
		// The old queue is kept until teardown because Metal may still reference it
		// from feedback already in flight.  Null means the device itself is gone.
		MTL4::CommandQueue* recreate_queue(bool present);
		MTL4::Compiler* compiler() const { return m_compiler; }
		MTL4::CompilerTaskOptions* pipeline_task_options() const { return m_task_options; }
		const features& f() const { return m_features; }
		const guest_window& window() const { return m_window; }
		std::atomic<bool>& lost_flag()
		{
			return m_lost;
		}
		const std::atomic<bool>& lost_flag() const { return m_lost; }

		// The explicit loss lifecycle (review VI section 7.3).  `lost_flag` stays
		// the hot single-word query every subsystem already uses; this records the
		// teardown stages beside it so the CPU-only path is asserted rather than
		// inferred from which branch of on_shutdown ran.
		device_lifecycle& lifecycle() { return m_lifecycle; }
		const device_lifecycle& lifecycle() const { return m_lifecycle; }

		// Write the captured pipelines to the archive of this device and OS
		// Safe to call once, at teardown; a no-op when the
		// on-disk shader cache is off or nothing was captured.
		void flush_pipeline_archive();

		// Crash-safe archive rotation.  A crash loses at most the pipelines
		// compiled since the last rotation, because each retired generation is
		// flushed to its own session file.  Called at a frame boundary with the
		// shader-job count and whether the registry is idle; a compiler is never
		// swapped under an in-flight link.  Generation zero is never retired: the
		// interpreter and the fixed pipelines cache its pointer. It is
		// flushed in place after the first five seconds of idle, so the boot storm
		// reaches disk during the session rather than only at clean exit.
		void maybe_rotate_archive(u64 compiled_pipelines, bool jobs_idle);

		// The 16-bool contract struct, Metal 4 plan
		// 7 free, 4 work-to-land, 4 forced false,
		// 1 reshaped.  Work fields stay false until their sub-system lands.
		void fill_backend_config(rsx::backend_configuration& cfg) const;

		// Device-allocator pressure, in the same severity scale Vulkan derives
		// from its VMM.  The resolution-scale change
		// reclaims the caches at these thresholds, and
		// Metal has no allocator report of its own, so it uses what the device
		// reports: allocated bytes against the recommended working set.
		// When `live_bytes` is non-zero it replaces the driver total: the
		// pool managers' live spans exclude heap reservations nobody is
		// using and the no-copy guest import, both of which inflate the
		// driver total without being memory a trim can return.
		rsx::problem_severity memory_load_severity(u64 live_bytes = 0) const;

		// True when the operating system's own memory-pressure source last
		// reported the critical level.
		bool system_memory_critical() const;

		// True when `bytes` more can be allocated without passing 95% of the
		// recommended working set.  The per-allocation hard cap: the severity
		// above is only sampled periodically, so one allocation must not be
		// able to overcommit between checks.
		bool can_allocate(u64 bytes) const;

		// The pool-size multiplier for this device's memory tier (see
		// memory_tier_multiplier).  Latched at init from the recommended
		// working set; 1 until the device exists.
		u32 memory_tier_multiplier() const { return m_tier_multiplier; }

	private:
		device() = default;
		bool init();
		bool open_pipeline_archive();
		bool import_guest_window();

		// Mark the device unusable and record it once.  Every loss site goes
		// through here so `lost_flag` and the lifecycle cannot disagree.
		void note_lost() noexcept
		{
			m_lifecycle.note_loss();
			m_lost.store(true, std::memory_order_release);
		}

		// One compiler and the serializer it records into.  A rotation retires a
		// generation only when no job can still use it.
		struct archive_generation
		{
			MTL4::Compiler* compiler = nullptr;
			MTL4::PipelineDataSetSerializer* serializer = nullptr;
			bool flushed = false;
		};

		// Write one generation's captured pipelines to a new session file.  A
		// generation is written once; the flush is destructive. The write
		// itself runs on a worker, so the RSX thread never waits for the driver to
		// finish a boot-storm file.
		struct flush_task
		{
			MTL4::PipelineDataSetSerializer* serializer = nullptr;
			std::string path;
		};
		bool flush_generation(archive_generation& generation);
		void start_flush_worker();
		void stop_flush_worker();
		static void run_flush_task(flush_task& task);

		// The archive directory entry prefix, empty when the on-disk shader cache
		// is off or the PPU cache has no root.  Keyed by GPU, OS and generator
		// inputs, because an archive is a device slice.
		std::string m_archive_prefix;
		// This session's stamp, so a flush lands in a new file rather than
		// overwriting an earlier one.
		std::string m_session_stamp;
		u32 m_flush_index = 0;

		MTL::Device* m_device = nullptr;
		MTL4::CommandQueue* m_queue = nullptr;
		MTL4::CommandQueue* m_present_queue = nullptr;
		// Queues replaced after a GPU fault.  They are released at teardown,
		// not at replacement, because their feedback blocks may still arrive.
		std::vector<MTL4::CommandQueue*> m_retired_queues;
		// The generation new work uses.  Generation zero stays current until the
		// first rotation and is never retired, because the interpreter holds it.
		std::vector<archive_generation> m_generations;
		u32 m_current_generation = 0;
		std::chrono::steady_clock::time_point m_next_rotation{};
		u64 m_pipelines_at_rotation = 0;
		bool m_rotation_enabled = false;

		// Generation zero is flushed in place after the first idle window.
		// `m_idle_since` is reset whenever the registry is busy.
		std::chrono::steady_clock::time_point m_idle_since{};
		bool m_boot_archive_flushed = false;

		// The archive writer.  Every task owns its serializer; the device only
		// keeps the path inputs until the task is built.
		std::thread m_flush_worker;
		std::mutex m_flush_mutex;
		std::condition_variable m_flush_wake;
		std::deque<flush_task> m_flush_queue;
		bool m_flush_stop = false;

		// Aliases of the current generation, kept so the hot accessors stay one
		// load.  They are reassigned only on the RSX thread.
		MTL4::Compiler* m_compiler = nullptr;
		MTL4::PipelineDataSetSerializer* m_serializer = nullptr;

		MTL4::Archive* m_archive = nullptr;
		MTL4::CompilerTaskOptions* m_task_options = nullptr;
		features m_features{};
		guest_window m_window{};

		// How much of the driver's currentAllocatedSize() the no-copy guest import
		// accounts for, measured when the import was made.  The driver may count it
		// or may not, and an allocator that assumes either way is off by the whole
		// 4 GiB address space: too much and every heap is refused on a small part,
		// too little and a trim is asked for memory it can never recover.  Measured
		// rather than assumed, and subtracted wherever the total stands in for
		// "bytes this backend allocated".
		u64 m_window_counted = 0;
		u32 m_tier_multiplier = 1;

		// The driver total with the no-copy import removed: what this backend can
		// actually reclaim.
		u64 accounted_bytes() const
		{
			const u64 total = m_device ? m_device->currentAllocatedSize() : 0;
			return total > m_window_counted ? total - m_window_counted : 0;
		}
		device_lifecycle m_lifecycle;
		std::atomic<bool> m_lost{false};
		NS::Object* m_removal_observer = nullptr;
		// The operating-system memory-pressure source, held opaque so the
		// header needs no dispatch header.  Its handler writes a process
		// atomic, never this object, so teardown cannot race it.
		void* m_pressure_source = nullptr;
	};

} // namespace mtl

#endif // RSX_ENABLE_METAL4
