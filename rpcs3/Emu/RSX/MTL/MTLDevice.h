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

// Metal 4 backend port surface (docs/research/metal4/08 §2; HLD-01 §3.1).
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
	// The drawable ring bounds the frame slots (HLD-03 §4.9; HLD-04 §3.2).  The
	// recorder, the resource residency and the per-draw ABI rings all size to it.
	// This is the maximum; the live count is active_frame_slot_count().
	constexpr u32 frame_slot_count = 3;

	// How many of the slots rotate.  The per-slot rings are sized to the maximum
	// either way, so lowering it costs a slot of memory and saves a frame of
	// latency (the "Metal Frames In Flight" setting).  Read only at init: the
	// setting is static and both the recorder and the resource manager latch it
	// (N27).
	u32 active_frame_slot_count();

	// G-19: Metal reads its debug layer from the environment when the first
	// device is created.  The launcher calls this before any thread exists, so
	// the environment is never mutated while another thread may read it.
	void apply_debug_layer_environment();

	struct features
	{
		bool metal4_family = false; // GPUFamilyMetal4 probe result
		bool compiler_ok = false;   // MTL4::Compiler created (W11: one per device)
		// PF-5: the native depth-bounds test exists from GPU family Apple10 (M5 /
		// A19).  On Apple9 the emulated compare keeps its depth mirror; where this
		// is set the bounds are also applied to the encoder, so the draw no longer
		// depends on the mirror for the test itself.
		bool native_depth_bounds = false;
	};

	// The RSX address space is 32-bit, so the guest projection is 4 GiB.
	constexpr u64 guest_address_space = 0x1'0000'0000;

	// The guest XDR projection (HLD-02 §3.1).  One no-copy buffer covers the whole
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
	// later init must not create a second device beside it (L6).
	extern std::atomic<bool> g_abandoned_worker;

	// Bump on any change to the MSL/GLSL the backend emits, so a stale archive is
	// never loaded for a build that generates different code (C14).
	//
	// N49: the math-mode ID is part of the cache key, and ID 1 used to mean
	// "Safe" before it came to mean "Fast".  A version bump is what separates
	// the two, because the IDs themselves cannot be renumbered without another
	// collision.
	// Bump when a shader-control bit or the generated program key changes shape,
	// so a stale shaders_cache/metal cannot keep an incompatible program (R3-10).
	// Bump whenever any shader generator (MSL emitter, GLSL decompilers, interpreters) changes its output.
	constexpr u32 MTL_GENERATOR_VERSION = 6;

	// The part of a cache key that changes the generated code: the generator
	// version, the math mode, and whether vertex position invariance is on.  A
	// development build also folds in its commit, so an emitter change between
	// commits never reuses the previous build's binaries (C14).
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

	// One MTL::Device + one MTL4::CommandQueue + one MTL4::Compiler
	// (HLD-01 §3.4; one compiler per device, KosmicKrisp workaround W11).
	class device
	{
	public:
		// Null on gate or probe failure; callers must treat that as "backend absent".
		static std::unique_ptr<device> create();
		~device();

		// P-5: performance-core count (0 when the host does not report one).  A
		// 2P+4E machine has two fast cores shared by the PPU/SPU threads, so a
		// device-wide compile pool would take both and starve them.
		static u32 performance_core_count();

		MTL::Device* dev() const { return m_device; }
		MTL4::CommandQueue* queue() const { return m_queue; }

		// N40: the present side's queue when it runs on its own thread.  A drawable
		// wait on this queue then stalls only the present side, not the RSX
		// thread's commits, and the present side waits on the RSX completion event
		// for the frame it composes.
		MTL4::CommandQueue* present_queue() const { return m_present_queue; }

		// ST-3: replace a queue the GPU stopped accepting.  An ignored queue fails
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
		// (HLD-07 §4.2).  Safe to call once, at teardown; a no-op when the
		// on-disk shader cache is off or nothing was captured.
		void flush_pipeline_archive();

		// Crash-safe archive rotation (C29).  A crash loses at most the pipelines
		// compiled since the last rotation, because each retired generation is
		// flushed to its own session file.  Called at a frame boundary with the
		// shader-job count and whether the registry is idle; a compiler is never
		// swapped under an in-flight link.  Generation zero is never retired: the
		// interpreter and the fixed pipelines cache its pointer.  M-14: it is
		// flushed in place after the first five seconds of idle, so the boot storm
		// reaches disk during the session rather than only at clean exit.
		void maybe_rotate_archive(u64 compiled_pipelines, bool jobs_idle);

		// The 16-bool contract struct (RSXThread.h:80-98), Metal 4 plan
		// (docs/research/metal4/10 §2.2): 7 free, 4 work-to-land, 4 forced false,
		// 1 reshaped.  Work fields stay false until their sub-system lands.
		void fill_backend_config(rsx::backend_configuration& cfg) const;

		// Device-allocator pressure, in the same severity scale Vulkan derives
		// from its VMM (VKResourceManager.cpp:204).  The resolution-scale change
		// reclaims the caches at these thresholds (VKPresent.cpp:1013-1041), and
		// Metal has no allocator report of its own, so it uses what the device
		// reports: allocated bytes against the recommended working set.
		rsx::problem_severity memory_load_severity() const;

		// True when `bytes` more can be allocated without passing 95% of the
		// recommended working set.  The per-allocation hard cap: the severity
		// above is only sampled periodically, so one allocation must not be
		// able to overcommit between checks.
		bool can_allocate(u64 bytes) const;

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
		// generation only when no job can still use it (C29).
		struct archive_generation
		{
			MTL4::Compiler* compiler = nullptr;
			MTL4::PipelineDataSetSerializer* serializer = nullptr;
			bool flushed = false;
		};

		// Write one generation's captured pipelines to a new session file.  A
		// generation is written once; the flush is destructive.  M-14: the write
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
		// inputs, because an archive is a device slice (06 §2.4; C14).
		std::string m_archive_prefix;
		// This session's stamp, so a flush lands in a new file rather than
		// overwriting an earlier one.
		std::string m_session_stamp;
		u32 m_flush_index = 0;

		MTL::Device* m_device = nullptr;
		MTL4::CommandQueue* m_queue = nullptr;
		MTL4::CommandQueue* m_present_queue = nullptr;
		// ST-3: queues replaced after a GPU fault.  They are released at teardown,
		// not at replacement, because their feedback blocks may still arrive.
		std::vector<MTL4::CommandQueue*> m_retired_queues;
		// The generation new work uses.  Generation zero stays current until the
		// first rotation and is never retired, because the interpreter holds it.
		std::vector<archive_generation> m_generations;
		u32 m_current_generation = 0;
		std::chrono::steady_clock::time_point m_next_rotation{};
		u64 m_pipelines_at_rotation = 0;
		bool m_rotation_enabled = false;

		// M-14: generation zero is flushed in place after the first idle window.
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
		device_lifecycle m_lifecycle;
		std::atomic<bool> m_lost{false};
		NS::Object* m_removal_observer = nullptr;
	};

} // namespace mtl

#endif // RSX_ENABLE_METAL4
