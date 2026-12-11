#include "MTLDevice.h"

#ifdef RSX_ENABLE_METAL4

#include "cache_fingerprints.h"

static_assert(sizeof(MTL_GENERATOR_FP) == 13, "MTL_GENERATOR_FP must be twelve hex digits");
static_assert((MTL_GENERATOR_FP[0] >= '0' && MTL_GENERATOR_FP[0] <= '9') ||
	(MTL_GENERATOR_FP[0] >= 'a' && MTL_GENERATOR_FP[0] <= 'f'), "MTL_GENERATOR_FP is not a digest");

#include "MTLInstrumentation.h"
#include "Emu/CacheFlavour.h"

#include "Emu/Memory/vm.h"
#include "Emu/RSX/RSXThread.h"
#include "Emu/RSX/Utils/rsx_utils.h"
#include "Emu/cache_utils.hpp"
#include "Emu/system_config.h"
#include "rpcs3_version.h"
#include "util/fnv_hash.hpp"
#include "util/logs.hpp"
#include "util/vm.hpp"
#include "Utilities/File.h"

#include <dispatch/dispatch.h>

#include <algorithm>
#include <cerrno>
#include <csignal>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <pthread.h>
#include <string>
#include <sys/sysctl.h>
#include <unistd.h>
#include <vector>

namespace mtl
{
	void apply_debug_layer_environment()
	{
		// Called from the launcher before QApplication and the emulator start any
		// thread.  `overwrite` is 0, so a value the user set in their own
		// environment wins.  Metal reads these when the first device is created.
		if (g_cfg.video.debug_output)
		{
			setenv("MTL_DEBUG_LAYER", "1", 0);
			setenv("MTL_DEBUG_LAYER_ERROR_MODE", "nslog", 0);
		}
	}

	std::atomic<bool> g_abandoned_worker{false};

	// The operating system's memory-pressure level: 0 normal, 1 warning,
	// 2 critical.  Written by the dispatch source the device creates, read
	// by the present thread's pressure check.  A process atomic rather than
	// device state, so a handler that runs during teardown touches nothing
	// that is being destroyed.
	std::atomic<u32> g_system_pressure_level{0};

	// The source is its own context, so the handler needs no object pointer.
	void system_pressure_handler(void* context)
	{
		const u64 data = dispatch_source_get_data(static_cast<dispatch_source_t>(context));

		g_system_pressure_level.store(
			(data & DISPATCH_MEMORYPRESSURE_CRITICAL) ? 2u : (data & DISPATCH_MEMORYPRESSURE_WARN) ? 1u : 0u,
			std::memory_order_release);
	}

	u32 msl_math_mode_id()
	{
		// The legacy checkbox pins Safe; otherwise the enum is the input.  The
		// value is part of every archive and shader-cache key, so a settings
		// experiment cannot load a binary built under another mode.
		if (g_cfg.video.disable_msl_fast_math.get())
		{
			return 2;
		}

		switch (g_cfg.video.metal_math_mode.get())
		{
		case metal_math_mode::fast: return 1;
		case metal_math_mode::safe: return 2;
		case metal_math_mode::relaxed:
		default: return 0;
		}
	}

	u32 active_frame_slot_count()
	{
		const u32 configured = g_cfg.video.metal_frames_in_flight.get();
		return configured >= 2 && configured <= frame_slot_count ? configured : frame_slot_count;
	}

	std::string code_generation_key()
	{
		const u32 math = msl_math_mode_id();
		const u32 invariance = g_cfg.video.metal_invariance.get() ? 1u : 0u;

#ifndef NDEBUG
		// A development build changes its emitters between commits, so the
		// commit is part of the key and every build starts cold.
		return fmt::format("g%u-m%u-i%u-%s%s", MTL_GENERATOR_VERSION, math, invariance,
			rpcs3::get_commit_and_hash().second, RPCS3_CACHE_FLAVOUR);
#else
		// A release carries only the inputs a user can change, so an update that
		// does not touch the generator keeps its warm cache.  The flavour tag
		// keeps a dev archive out of a release cache.  The generator
		// fingerprint changes whenever an emitter source changes.
		return fmt::format("g%u-m%u-i%u-%s%s", MTL_GENERATOR_VERSION, math, invariance,
			MTL_GENERATOR_FP, RPCS3_CACHE_FLAVOUR);
#endif
	}

	// The text of a framework error, with the domain and code, because a failure
	// can carry an error object whose description is empty.
	static std::string archive_error_text(NS::Error* error)
	{
		if (!error)
		{
			return "no error object";
		}

		const char* domain = error->domain() ? error->domain()->utf8String() : "?";
		const char* text = error->localizedDescription() ? error->localizedDescription()->utf8String() : "?";
		return fmt::format("%s (%s, code %lld)", text, domain, static_cast<long long>(error->code()));
	}

	// The OS build, not only its major version.  A point release can carry a
	// different Metal compiler, and an archive keyed only on "27" would then load
	// binaries another build produced.
	static std::string macos_build()
	{
		char build[64]{};
		size_t length = sizeof(build);

		if (sysctlbyname("kern.osversion", build, &length, nullptr, 0) != 0 || !build[0])
		{
			return "unknown";
		}

		return std::string(build);
	}

	// Two devices can share a registryID value across boots, and a machine
	// that switches GPUs would then load the other device's archive.  The name is
	// part of the key, hashed because it contains spaces and can be long.
	static u64 device_name_key(MTL::Device* device)
	{
		const char* name = (device && device->name()) ? device->name()->utf8String() : nullptr;
		u64 hash = rpcs3::fnv_seed;

		for (const char* it = name; it && *it; ++it)
		{
			hash = rpcs3::hash64(hash, static_cast<unsigned char>(*it));
		}

		return hash;
	}

	// An archive whose key does not match this device, OS build and code
	// generation can never be loaded, and nothing else prunes it.  A stale
	// archive is not just wasted disk: an old one can hold a pipeline this build
	// no longer generates.
	static void prune_stale_archives(const std::string& directory, const std::string& keep_prefix)
	{
		fs::dir entries(directory);

		if (!entries)
		{
			return;
		}

		std::vector<std::string> stale;

		for (auto&& entry : entries)
		{
			if (entry.is_directory || entry.name.rfind("archive-", 0) != 0)
			{
				continue;
			}

			if (entry.name.rfind(keep_prefix, 0) == 0)
			{
				continue;
			}

			stale.push_back(directory + "/" + entry.name);
		}

		for (const std::string& path : stale)
		{
			fs::remove_file(path);
		}
	}

	u32 macos_major()
	{
		char version[16]{};
		size_t length = sizeof(version);
		if (sysctlbyname("kern.osproductversion", version, &length, nullptr, 0) != 0)
		{
			return 0;
		}

		const auto dot = std::strchr(version, '.');
		const std::string major = dot ? std::string(version, dot - version) : std::string(version);
		const int value = std::atoi(major.c_str());
		return value > 0 ? static_cast<u32>(value) : 0u;
	}

	bool metal4_supported()
	{
		// KosmicKrisp refuses allocations on macOS 26 that can trigger a
		// known kernel panic; the same refusals apply here.  The product
		// floor is macOS 27, so the backend follows it rather than the raw API floor.
		if (__builtin_available(macOS 27.0, *))
		{
			return true;
		}

		rsx_log.error("Metal 4 requires macOS %u or newer on Apple silicon. Host reported: %u", metal4_offer_floor, macos_major());
		return false;
	}

	u32 device::performance_core_count()
	{
		u32 count = 0;
		usz size = sizeof(count);

		if (sysctlbyname("hw.perflevel0.physicalcpu", &count, &size, nullptr, 0) != 0)
		{
			return 0;
		}

		return count;
	}

	std::unique_ptr<device> device::create()
	{
		// init creates many autoreleased framework objects on the RSX thread, which
		// has no pool of its own.
		NS::AutoreleasePool* pool = NS::AutoreleasePool::alloc()->init();
		auto dev = std::unique_ptr<device>(new device());
		const bool ok = dev->init();
		pool->release();

		if (!ok)
		{
			return nullptr;
		}

		return dev;
	}

	device::~device()
	{
		if (m_pressure_source)
		{
			dispatch_source_t source = static_cast<dispatch_source_t>(m_pressure_source);
			dispatch_source_cancel(source);
			dispatch_release(source);
			m_pressure_source = nullptr;
		}

		// The archive writer owns every serializer it was handed, so it must
		// finish before the generations and the device are released.
		stop_flush_worker();

		if (m_removal_observer)
		{
			NS::NotificationCenter::defaultCenter()->removeObserver(m_removal_observer);
			m_removal_observer = nullptr;
		}

		// Release in dependency order: the task options name the archive, the
		// compiler names the serializer, and the guest window is a view of the
		// device's address space.
		auto release = [](auto*& object)
		{
			if (object)
			{
				object->release();
				object = nullptr;
			}
		};

		release(m_task_options);
		release(m_archive);

		// The aliases name the current generation, so only the generations are
		// released.
		m_compiler = nullptr;
		m_serializer = nullptr;

		for (archive_generation& generation : m_generations)
		{
			release(generation.serializer);
			release(generation.compiler);
		}

		m_generations.clear();

		release(m_window.buffer);
		m_window.gpu_address = 0;
		m_window_counted = 0;

		// A replaced queue is released only here, so a feedback block that
		// was delivered from it has finished by the time the device goes.
		for (MTL4::CommandQueue* retired : m_retired_queues)
		{
			release(retired);
		}

		m_retired_queues.clear();

		// A present fallback aliases the RSX queue, so it is released once.
		if (m_present_queue == m_queue)
		{
			m_present_queue = nullptr;
		}

		release(m_present_queue);
		release(m_queue);
		release(m_device);
	}

	MTL4::CommandQueue* device::recreate_queue(bool present)
	{
		if (!m_device)
		{
			return nullptr;
		}

		MTL4::CommandQueue* const queue = m_device->newMTL4CommandQueue();

		if (!queue)
		{
			// The device itself can no longer create a queue, which is the one case
			// that is a real loss.
			rsx_log.error("Metal 4: the replacement command queue could not be created");
			note_lost();
			return nullptr;
		}

		if (present)
		{
			if (m_present_queue && m_present_queue != m_queue)
			{
				m_retired_queues.push_back(m_present_queue);
			}

			m_present_queue = queue;
			return queue;
		}

		if (m_queue)
		{
			m_retired_queues.push_back(m_queue);
		}

		// A present queue that fell back to the RSX queue follows the replacement;
		// otherwise the present side keeps its own queue and is untouched.
		if (m_present_queue == m_queue)
		{
			m_present_queue = queue;
		}

		m_queue = queue;
		return queue;
	}

	// TODO(excise): whole-unit; level 1; one warning for each user setting this backend does not
	// read, and one coverage key for each.  A setting that is on and ignored is a
	// silent difference from the reference backends, so it must be visible.
	void report_ignored_settings()
	{
		struct ignored
		{
			const char* name;
			bool set;
		};

		const ignored settings[] =
		{
			// These name a facility the backend does not have, or a workaround that
			// is already the permanent behaviour.  The rest of the old list is read
			// by shared RSX code (readback, strict rendering, ZCULL sync) or is now
			// wired into the Metal path (disable_msl_fast_math), so warning about it
			// would be false.
			{ "force_high_precision_z_buffer", g_cfg.video.force_high_precision_z_buffer.get() },
			{ "disable_vertex_cache", g_cfg.video.disable_vertex_cache.get() },
		};

		for (u32 index = 0; index < ::size32(settings); ++index)
		{
			if (!settings[index].set)
			{
				continue;
			}

			// TODO(excise): level 1; a setting the backend ignores is a silent
			// behaviour difference, and level 2 classifies which one.
			MTL_WARN(1, "Metal 4: setting %s is ignored by this backend", settings[index].name);
			MTL_PROBE_HISTOGRAM(2, "setting ignored", index, settings[index].name);
		}
	}

	bool device::init()
	{
		if (!metal4_supported())
		{
			return false;
		}

#if MTL_DIAGNOSTICS
		// TODO(excise): level 1; the boot banner and the channel raise.
		probe::apply_log_level();

		// TODO(revert): while a probe level is set, drop the HLE channels the titles
		// under validation flood.  Ridge Racer 7 alone emits ~318k sys_spu/sys_event
		// lines and, at the FMV handoff, a PAMF demuxer spin of ~97k cellDmuxPamf
		// lines in a few seconds, which buries the probe output; an error still
		// prints.  This is a probe-run convenience and not part of the backend, so it
		// goes when the probe work ends.
		if (probe::at_least(1))
		{
			logs::set_level("sys_spu", logs::level::error);
			logs::set_level("sys_event", logs::level::error);
			logs::set_level("cellDmux", logs::level::error);
			logs::set_level("cellDmuxPamf", logs::level::error);
			logs::set_level("cellVdec", logs::level::error);
		}
#endif

		// The debug layer's environment was set by the launcher before any
		// thread existed (apply_debug_layer_environment).  Setting it here raced
		// getenv in every other thread, so it is deliberately not done again.

		m_device = MTL::CreateSystemDefaultDevice();
		if (!m_device)
		{
			rsx_log.error("No usable Metal device was found.");
			return false;
		}

		m_tier_multiplier = ::mtl::memory_tier_multiplier(m_device->recommendedMaxWorkingSetSize());

		// The operating system's own pressure reading, beside the device
		// totals: the budget ratio alone cannot tell a steady scene that
		// fits from a machine that is actually out of memory, and only the
		// second may drive the destructive escalation.
		{
			dispatch_source_t source = dispatch_source_create(DISPATCH_SOURCE_TYPE_MEMORYPRESSURE, 0,
				DISPATCH_MEMORYPRESSURE_CRITICAL | DISPATCH_MEMORYPRESSURE_WARN,
				dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0));

			if (source)
			{
				dispatch_set_context(source, source);
				dispatch_source_set_event_handler_f(source, &system_pressure_handler);
				dispatch_resume(source);
				m_pressure_source = source;
			}
		}

		if (!m_device->supportsFamily(MTL::GPUFamily::GPUFamilyMetal4))
		{
			const std::string gpu_name = m_device->name() ? m_device->name()->utf8String() : "unknown";
			rsx_log.error("Metal 4 is not supported on this GPU: %s", gpu_name);
			return false;
		}

		// Let the compiler keep more than one pipeline in flight.  The default is
		// NO, which serialises library and link work behind the RSX thread's
		// submission rate. On a 1P or 2P machine the compilers would
		// take the only fast cores, so leave the default there and let the pool
		// cap below keep the work small.
		if (const u32 p_cores = performance_core_count(); p_cores > 2)
		{
			m_device->setShouldMaximizeConcurrentCompilation(true);
		}

		// A device removal cannot be recovered by this backend.  The observer only
		// stops new shader submissions; the existing RSX fatal path stops the frame
		// loop.  The handler must not touch any cache or release a compiler object.
		NS::ObserverFunction removal_handler = [this](NS::Notification*)
		{
			note_lost();
		};
		m_removal_observer = NS::NotificationCenter::defaultCenter()->addObserver(
			MTL::DeviceWasRemovedNotification, nullptr, nullptr, removal_handler);

		m_queue = m_device->newMTL4CommandQueue();
		if (!m_queue)
		{
			// Init reports failure; it does not abort the process.  The
			// renderer's on_init translates this into a normal backend failure.
			rsx_log.error("Metal 4: MTL4 command queue creation failed");
			note_lost();
			return false;
		}

		// A second queue for the present side.  A drawable wait is a queue-wide
		// stall, so a present that waits on its drawable must not share the queue
		// the RSX thread commits to.  The present side is ordered behind the frame
		// it composes by a wait on the RSX completion event instead.
		m_present_queue = m_device->newMTL4CommandQueue();
		if (!m_present_queue)
		{
			// A second queue is an optimisation, never a requirement.  Fall
			// back to the RSX queue, where queue order already provides the
			// ordering the present thread's event wait would have given.
			rsx_log.error("Metal 4: MTL4 present queue creation failed; presenting on the RSX queue");
			m_present_queue = m_queue;
		}

		// The driver pipeline cache.  The prefix carries the GPU,
		// the OS version and every input that changes the generated code, because
		// an archive is a device slice and a stale one silently runs old binaries.
		// Each session and each flush writes its own file, so a
		// crash loses at most the pipelines compiled since the last flush.
		if (const std::string cache_root = rpcs3::cache::get_ppu_cache();
			g_cfg.video.metal_pipeline_archive && !g_cfg.video.disable_on_disk_shader_cache && !cache_root.empty())
		{
			// The directory is scanned once, so the pruning below uses the
			// same spelling the files have.
			const std::string archive_directory = cache_root + "shaders_cache/metal";
			const u64 name_key = device_name_key(m_device);
			const std::string build = macos_build();

			const std::string archive_key_prefix = fmt::format("archive-%llx-%llx-%s-%s",
				static_cast<unsigned long long>(m_device->registryID()),
				static_cast<unsigned long long>(name_key), build, code_generation_key());

			m_archive_prefix = archive_directory + "/" + archive_key_prefix + "-";

			// EXCISE-BEGIN archive-diagnostic-suffix
			// TODO(excise): diagnostic.  A switch that changes a shader (the
			// alpha-test compile-out) must not write its
			// programs into the archive a normal run loads, or the change would
			// outlive the diagnostic.  Such a run gets its own prefix.
			std::string diagnostic_suffix;

			if (probe::variant("no-alpha-test"))
			{
				diagnostic_suffix += "-noalpha";
			}

			if (const std::string force = probe::variant_arg("force-fp"); !force.empty())
			{
				// TODO(excise): diagnostic.  The id list is part of the file name,
				// because an archive built while a different id was forced holds
				// that program's unforced pipeline; a name that ignored the list
				// would load it instead of compiling the forced source.
				std::string tag = force;
				std::replace(tag.begin(), tag.end(), ',', '_');
				diagnostic_suffix += "-forcefp" + tag;
			}

			if (const std::string force = probe::variant_arg("force-fp-tex"); !force.empty())
			{
				// TODO(excise): diagnostic; see the id list above.
				std::string tag = force;
				std::replace(tag.begin(), tag.end(), ',', '_');
				diagnostic_suffix += "-forcefpt" + tag;
			}

			if (!diagnostic_suffix.empty())
			{
				m_archive_prefix = archive_directory + "/" + archive_key_prefix + diagnostic_suffix + "-";
			}
			// EXCISE-END archive-diagnostic-suffix

			// The key, not the full name: a diagnostic variant is a suffix on the
			// same key, and pruning with the variant's own name would delete the
			// normal archive a probe run still wants to keep.
			prune_stale_archives(archive_directory, archive_key_prefix);

			// The PID separates two sessions that start in the same second,
			// which the previous one-second stamp could not.  A restart within a
			// second no longer overwrites the earlier session's -0.bin.
			m_session_stamp = fmt::format("%llu-%d", static_cast<unsigned long long>(std::time(nullptr)), static_cast<int>(::getpid()));

			// Two compilers may coexist only on macOS 27 and later, where
			// concurrent compilers no longer corrupt the heap.
			m_rotation_enabled = macos_major() >= 27;
		}

		MTL4::CompilerDescriptor* descriptor = MTL4::CompilerDescriptor::alloc()->init();

		// The serializer is what records the compiled pipelines.  It is created on
		// a cold start too, or nothing would ever be written.
		archive_generation generation;

		if (!m_archive_prefix.empty())
		{
			MTL4::PipelineDataSetSerializerDescriptor* serializer_descriptor = MTL4::PipelineDataSetSerializerDescriptor::alloc()->init();
			// CaptureBinaries alone.  The archive holds binaries, and asking for
			// the descriptors as well makes the flush fail with no error at all
			//
			serializer_descriptor->setConfiguration(MTL4::PipelineDataSetSerializerConfigurationCaptureBinaries);
			generation.serializer = m_device->newPipelineDataSetSerializer(serializer_descriptor);

			if (generation.serializer)
			{
				descriptor->setPipelineDataSetSerializer(generation.serializer);
			}
			else
			{
				rsx_log.error("Metal: the pipeline data set serializer was not created. The driver pipeline cache is off.");
			}
		}

		// One compiler per device: concurrent MTL4Compiler instances corrupt
		// the heap on macOS 26.
		generation.compiler = m_device->newCompiler(descriptor, nullptr);
		if (!generation.compiler)
		{
			rsx_log.error("Metal 4: MTL4 compiler creation failed");
			note_lost();
			return false;
		}

		m_generations.push_back(generation);
		m_compiler = generation.compiler;
		m_serializer = generation.serializer;
		m_next_rotation = std::chrono::steady_clock::now() + std::chrono::minutes(5);

		open_pipeline_archive();

		m_features.metal4_family = true;
		m_features.compiler_ok = true;
		m_features.native_depth_bounds = m_device->supportsFamily(MTL::GPUFamily::GPUFamilyApple10);

		if (!import_guest_window())
		{
			return false;
		}

#if MTL_DIAGNOSTICS
		// TODO(excise): level 2; the session classifier.  The device and the archive
		// state decide whether a run is a cold start or a warm start.
		MTL_PROBE_LATCH(2, "session/device created");
		report_ignored_settings();
#endif

		rsx_log.success("Metal 4 device initialized: %s", m_device->name() ? m_device->name()->utf8String() : "unknown");
		return true;
	}

	bool device::open_pipeline_archive()
	{
		if (m_archive_prefix.empty())
		{
			// TODO(excise): level 2; the on-disk shader cache is off.
			MTL_PROBE_LATCH(2, "session/archive off");
			return false;
		}

		// Load every archive of this device, OS and code generation, newest first,
		// so a crash only loses the last flush.  The session that wrote an
		// archive may have been killed, so nothing beyond the file name is assumed.
		const std::filesystem::path directory = std::filesystem::path(m_archive_prefix).parent_path();
		const std::string file_prefix = std::filesystem::path(m_archive_prefix).filename().string();

		struct archive_file
		{
			std::string path;
			std::filesystem::file_time_type time;
		};

		std::vector<archive_file> files;
		std::error_code error_code;

		// A `.tmp` is only an interrupted write when its session is gone.
		// The session stamp is `<time>-<pid>`, and a second instance writing the
		// same cache directory has a live PID: deleting its in-progress archive
		// would abort that session's flush.
		// A PID is reused, so a lock-free "is the process alive" probe alone
		// would keep a dead run's `.tmp` for as long as some other process holds
		// its number.  The stamp's own time separates two runs that share a PID.
		const std::string current_time = m_session_stamp.substr(0, m_session_stamp.find('-'));
		const long current_pid = static_cast<long>(::getpid());

		const auto session_is_live = [&](const std::string& name)
		{
			std::string rest = name.substr(file_prefix.size());
			const auto time_dash = rest.find('-');

			if (time_dash == std::string::npos)
			{
				return false;
			}

			const std::string session_time = rest.substr(0, time_dash);

			rest.erase(0, time_dash + 1);
			const auto pid_end = rest.find('-');

			if (pid_end == std::string::npos || !pid_end)
			{
				return false;
			}

			const std::string pid_text = rest.substr(0, pid_end);
			long pid = 0;

			for (const char c : pid_text)
			{
				if (c < '0' || c > '9')
				{
					return false;
				}

				pid = pid * 10 + (c - '0');
			}

			if (pid <= 0)
			{
				return false;
			}

			// This process's own PID with another start time is an earlier run
			// that was killed, not a live writer.
			if (pid == current_pid && session_time != current_time)
			{
				return false;
			}

			// Signal 0 probes for existence without delivering anything.  A
			// process of another user returns EPERM, which still means alive.
			return ::kill(static_cast<pid_t>(pid), 0) == 0 || errno == EPERM;
		};

		for (const auto& entry : std::filesystem::directory_iterator(directory, error_code))
		{
			if (!entry.is_regular_file(error_code))
			{
				continue;
			}

			const std::string name = entry.path().filename().string();

			if (name.size() <= file_prefix.size() || name.compare(0, file_prefix.size(), file_prefix) != 0)
			{
				continue;
			}

			// A `.tmp` is a write that a crash interrupted.  It is not a
			// loadable archive; drop it instead of letting the directory grow, but
			// leave a live instance's in-progress flush alone.
			if (entry.path().extension() == ".tmp")
			{
				if (!session_is_live(name))
				{
					std::filesystem::remove(entry.path(), error_code);
				}

				continue;
			}

			if (entry.path().extension() != ".bin")
			{
				continue;
			}

			files.push_back({entry.path().string(), entry.last_write_time(error_code)});
		}

		if (files.empty())
		{
			// TODO(excise): level 2; a cold start, so the archive has no shaders.
			MTL_PROBE_LATCH(2, "session/archive absent");
			return false;
		}

		std::sort(files.begin(), files.end(), [](const archive_file& a, const archive_file& b)
			{
				return a.time > b.time;
			});

		// Keep the newest thirty-two and load every one of them.  There is no
		// compaction here: archives past the window are deleted outright, so a
		// pipeline that only they carry is compiled again rather than recovered.
		// The old comment claimed compaction never lost a pipeline, which this
		// path never did.  Generation zero is never retired, so a session's boot
		// storm stays in its own file and does not need a larger window.
		constexpr usz keep = 32;
		std::vector<MTL4::Archive*> archives;

		// The URL and array objects are autoreleased; the RSX thread has no pool.
		NS::AutoreleasePool* pool = NS::AutoreleasePool::alloc()->init();

		for (usz index = 0; index < files.size(); ++index)
		{
			if (index >= keep)
			{
				std::filesystem::remove(files[index].path, error_code);
				continue;
			}

			NS::Error* error = nullptr;
			MTL4::Archive* archive = m_device->newArchive(
				NS::URL::fileURLWithPath(NS::String::string(files[index].path.c_str(), NS::UTF8StringEncoding)), &error);

			if (!archive)
			{
				// A rejected archive is a cold start, not a failure.
				// TODO(excise): level 2; the archive was rejected.
				MTL_PROBE_LATCH(2, "session/archive rejected");
				rsx_log.error("Metal: the pipeline archive %s was rejected: %s", files[index].path, archive_error_text(error));

				// A file the driver rejects will be rejected on every boot, so
				// it is deleted rather than retried forever.
				std::filesystem::remove(files[index].path, error_code);
				continue;
			}

			archives.push_back(archive);
		}

		if (archives.empty())
		{
			pool->release();
			return false;
		}

		m_task_options = MTL4::CompilerTaskOptions::alloc()->init();
		m_task_options->setLookupArchives(NS::Array::array(
			reinterpret_cast<const NS::Object* const*>(archives.data()), archives.size()));

		// The array retains each archive; drop the +1 that newArchive returned.
		for (MTL4::Archive* archive : archives)
		{
			archive->release();
		}

		// TODO(excise): level 2; a warm start, so the archive supplies shaders.
		MTL_PROBE_LATCH(2, "session/archive loaded");
		rsx_log.notice("Metal: %zu pipeline archive(s) loaded, newest %s", archives.size(), files.front().path);
		pool->release();
		return true;
	}

	bool device::flush_generation(archive_generation& generation)
	{
		if (!generation.serializer || generation.flushed || m_archive_prefix.empty())
		{
			return false;
		}

		// Hand the serializer to the writer.  The path is fixed here, on the
		// RSX thread, so the numbering follows the flush order; the destructive
		// write itself no longer stalls a frame.
		const std::string path = fmt::format("%s%s-%u.bin", m_archive_prefix, m_session_stamp, m_flush_index);

		generation.flushed = true;
		++m_flush_index;

		flush_task task;
		task.serializer = generation.serializer;
		task.path = path;
		generation.serializer = nullptr;

		start_flush_worker();

		{
			std::lock_guard lock(m_flush_mutex);
			m_flush_queue.push_back(std::move(task));
		}

		m_flush_wake.notify_one();
		return true;
	}

	void device::start_flush_worker()
	{
		std::lock_guard lock(m_flush_mutex);

		if (m_flush_worker.joinable())
		{
			return;
		}

		m_flush_stop = false;
		m_flush_worker = std::thread([this]
		{
#ifdef __APPLE__
			// Archive flushes are pure background I/O, so they must not
			// compete with the emulated threads for the performance cores.
			pthread_setname_np("Metal Archive");
			pthread_set_qos_class_self_np(QOS_CLASS_BACKGROUND, 0);
#endif
			for (;;)
			{
				flush_task task;

				{
					std::unique_lock lock(m_flush_mutex);
					m_flush_wake.wait(lock, [this] { return m_flush_stop || !m_flush_queue.empty(); });

					if (m_flush_queue.empty())
					{
						if (m_flush_stop)
						{
							return;
						}

						continue;
					}

					// Flush in submission order.  The pop used to take
					// the newest task, so a backlog drained backwards and the
					// archive a draw waited on could be the last one written.
					task = std::move(m_flush_queue.front());
					m_flush_queue.pop_front();
				}

				run_flush_task(task);
			}
		});
	}

	void device::stop_flush_worker()
	{
		{
			std::lock_guard lock(m_flush_mutex);
			m_flush_stop = true;
		}

		m_flush_wake.notify_all();

		if (m_flush_worker.joinable())
		{
			m_flush_worker.join();
		}
	}

	void device::run_flush_task(flush_task& task)
	{
		if (!task.serializer)
		{
			return;
		}

		// TODO(excise): level 4; block timer.
		MTL_PERF_SCOPE(4, "archive/flush");

		// The flush builds URLs, strings and error objects; the worker has no
		// autorelease pool of its own.
		NS::AutoreleasePool* pool = NS::AutoreleasePool::alloc()->init();

		// Write beside the final name and rename only after the driver has
		// closed the file.  A crash mid-write then leaves a `.tmp` the next boot
		// deletes, not a truncated `.bin` it loads and rejects.
		const std::string temporary = task.path + ".tmp";

		std::error_code error_code;
		std::filesystem::create_directories(std::filesystem::path(task.path).parent_path(), error_code);

		NS::Error* error = nullptr;
		if (!task.serializer->serializeAsArchiveAndFlushToURL(
				NS::URL::fileURLWithPath(NS::String::string(temporary.c_str(), NS::UTF8StringEncoding)), &error))
		{
			// The flush is destructive, so a second call reports "nothing to
			// serialize"; each generation is therefore written once.
			rsx_log.error("Metal: the pipeline archive %s was not written: %s", temporary, archive_error_text(error));
			std::filesystem::remove(temporary, error_code);
			pool->release();
			task.serializer->release();
			return;
		}

		pool->release();

		std::filesystem::rename(temporary, task.path, error_code);

		if (error_code)
		{
			rsx_log.error("Metal: the pipeline archive %s could not be moved into place: %s", task.path, error_code.message());
			std::filesystem::remove(temporary, error_code);
			task.serializer->release();
			return;
		}

		// TODO(excise): level 2; the archive was written.
		MTL_PROBE_LATCH(2, "session/archive written");
		rsx_log.notice("Metal: pipeline archive written to %s", task.path);
		task.serializer->release();
	}

	void device::flush_pipeline_archive()
	{
		// Every generation that has not been retired yet is written, including
		// generation zero, which only reaches the disk here.
		for (archive_generation& generation : m_generations)
		{
			flush_generation(generation);
		}
	}

	void device::maybe_rotate_archive(u64 compiled_pipelines, bool jobs_idle)
	{
		if (!m_rotation_enabled || m_generations.empty())
		{
			return;
		}

		if (!jobs_idle)
		{
			// Only a continuous idle window flushes the boot generation.
			m_idle_since = {};
			return;
		}

		const auto now = std::chrono::steady_clock::now();

		if (!m_boot_archive_flushed)
		{
			if (m_idle_since == std::chrono::steady_clock::time_point{})
			{
				m_idle_since = now;
			}
			else if (now - m_idle_since >= std::chrono::seconds(5))
			{
				// Generation zero stays current: the interpreter and the fixed
				// pipelines cached its pointer at init.  Flushing its serializer in
				// place puts the boot storm on disk without swapping the compiler.
				flush_generation(m_generations.front());
				m_boot_archive_flushed = true;
			}
		}

		const bool count_reached = compiled_pipelines >= m_pipelines_at_rotation + 256;
		const bool time_reached = now >= m_next_rotation;

		if (!count_reached && !time_reached)
		{
			return;
		}

		// A new serializer and compiler record the next window.  Generation zero is
		// never retired: the interpreter and the fixed pipelines hold it for the
		// whole session, so flushing it here would race their compiles.
		archive_generation next;

		if (!m_archive_prefix.empty())
		{
			MTL4::PipelineDataSetSerializerDescriptor* serializer_descriptor = MTL4::PipelineDataSetSerializerDescriptor::alloc()->init();
			serializer_descriptor->setConfiguration(MTL4::PipelineDataSetSerializerConfigurationCaptureBinaries);
			next.serializer = m_device->newPipelineDataSetSerializer(serializer_descriptor);
		}

		MTL4::CompilerDescriptor* descriptor = MTL4::CompilerDescriptor::alloc()->init();

		if (next.serializer)
		{
			descriptor->setPipelineDataSetSerializer(next.serializer);
		}

		next.compiler = m_device->newCompiler(descriptor, nullptr);

		if (!next.compiler)
		{
			rsx_log.error("Metal: archive rotation could not create a compiler; keeping the current one");
			return;
		}

		// Retire the current generation.  It is idle, so no link can still be using
		// its compiler; its serializer is written now, which is the crash-safe
		// window.  The index is captured before the push, because the vector
		// may reallocate and a reference would dangle.
		const u32 retired_index = m_current_generation;
		m_generations.push_back(next);
		m_current_generation = static_cast<u32>(m_generations.size()) - 1;
		m_compiler = next.compiler;
		m_serializer = next.serializer;
		m_pipelines_at_rotation = compiled_pipelines;
		m_next_rotation = std::chrono::steady_clock::now() + std::chrono::minutes(5);

		// Generation zero is the interpreter's; only later generations are
		// retired, flushed and released.  The release bounds the memory a long
		// session would otherwise keep in dead compilers.
		if (retired_index != 0)
		{
			archive_generation& retired = m_generations[retired_index];
			flush_generation(retired);

			if (retired.serializer)
			{
				retired.serializer->release();
				retired.serializer = nullptr;
			}

			if (retired.compiler)
			{
				retired.compiler->release();
				retired.compiler = nullptr;
			}
		}
	}

	bool device::import_guest_window()
	{
		// Import the unprotected mirror, not the guest view: the no-copy
		// import requires every page of the range writable (Metal returns nil otherwise),
		// and the guest view carries protection::no pages — macOS/ARM reserves guest
		// memory PROT_NONE.  The mirror aliases the same guest RAM
		// and is how the renderers reach guest memory (vm::get_super_ptr).
		// The emulator owns the region, so the deallocator must not free it.  Make the
		// imported range read-write first; memory_protect is the mprotect alone, where
		// memory_commit would also prefault it with MADV_WILLNEED.
		//
		// Whether a guest page is mapped is decided from the guest view's page
		// flags (vm::check_addr and the texture cache's write tracking), never
		// from this range's protection.
		// Import local memory only (256 MB).  Main-memory ranges resolve
		// through per-range imports in the resource manager, made on mapping
		// notification or on first use.  Importing the whole 4 GiB address
		// space charges it all against the working-set budget: measured on an
		// A18 Pro, the full window counts 4294967296 bytes, which leaves about
		// a gigabyte under the 95% cap for everything else and the backend
		// starts refusing heaps within minutes.  The mirror is made writable
		// only over imported ranges (here, and at each block import), so the
		// protected guest view keeps its fault-detection pages elsewhere.
		constexpr u32 local_base = rsx::constants::local_mem_base;
		constexpr u64 local_size = 0x1000'0000ull;

		utils::memory_protect(vm::g_sudo_addr + local_base, local_size, utils::protection::rw);

		// The no-copy import may or may not count against currentAllocatedSize.
		// Record both sides once, so a pressure threshold that is off by the
		// import size is visible in the log instead of being inferred.
		const u64 allocated_before = m_device->currentAllocatedSize();
		m_window.buffer = m_device->newBuffer(vm::g_sudo_addr + local_base, local_size, MTL::ResourceStorageModeShared, nullptr);
		if (!m_window.buffer)
		{
			rsx_log.error("Metal 4: guest memory import failed (%llu bytes)", local_size);
			note_lost();
			return false;
		}

#ifndef NDEBUG
		// The import aliases the mirror; a driver that copied the range
		// would leave the GPU reading a stale snapshot while every guest write
		// went to the original pages.
		ensure(m_window.buffer->storageMode() == MTL::StorageModeShared);
		ensure(m_window.buffer->contents() == vm::g_sudo_addr + local_base);
#endif

		const u64 allocated_after = m_device->currentAllocatedSize();

		// The import's share of the driver's total, as the driver reports it.
		m_window_counted = allocated_after > allocated_before ? allocated_after - allocated_before : 0;

		rsx_log.notice("Metal 4: guest window accounting: allocated %llu before, %llu after a %llu byte import (%llu counted)",
			static_cast<unsigned long long>(allocated_before),
			static_cast<unsigned long long>(allocated_after),
			static_cast<unsigned long long>(local_size),
			static_cast<unsigned long long>(m_window_counted));

		m_window.base = local_base;
		m_window.length = local_size;
		m_window.gpu_address = m_window.buffer->gpuAddress();
		return true;
	}

	bool device::system_memory_critical() const
	{
		return g_system_pressure_level.load(std::memory_order_acquire) >= 2;
	}

	rsx::problem_severity device::memory_load_severity(u64 live_bytes) const
	{
		// A user budget of zero means "auto", which is the device's own
		// recommendation; a non-zero budget caps it, so a title can be kept below
		// the size that starts paging.
		const u64 recommended = m_device->recommendedMaxWorkingSetSize();
		const u64 configured = static_cast<u64>(g_cfg.video.metal_memory_budget_mb.get()) * 0x100000;
		const u64 budget = configured ? (recommended ? std::min(configured, recommended) : configured) : recommended;
		// The live spans when the caller has them: the driver total also
		// counts idle heap reservations (which a trim just emptied but the
		// 120-frame release has not taken yet), so the ratio would never fall
		// on those alone.  The import stays in both numbers: it is part of
		// the driver's total and of its working-set limit, and comparing a
		// backend-only numerator against the whole budget would understate
		// the pressure by the full 4 GiB the import accounts for.
		const u64 allocated = live_bytes ? live_bytes + m_window_counted : m_device->currentAllocatedSize();

		if (!budget || !allocated)
		{
			return rsx::problem_severity::low;
		}

		const u64 percentage = (allocated * 100) / budget;

		if (percentage <= 75)
		{
			return rsx::problem_severity::low;
		}

		rsx::problem_severity severity = rsx::problem_severity::moderate;

		if (percentage > 95)
		{
			severity = rsx::problem_severity::fatal;
		}
		else if (percentage > 90)
		{
			severity = rsx::problem_severity::severe;
		}

		// The ratio alone is not the whole answer: enough headroom for the next
		// scale's surfaces means there is no pressure, and a little headroom keeps
		// the basic resources.
		const f32 res_scale = rsx::get_current_renderer()->resolution_scaling_config.scale_factor();
		constexpr u64 _1M = 0x100000;
		const u64 threshold_1 = static_cast<u64>(256 * res_scale * res_scale) * _1M;
		const u64 threshold_2 = static_cast<u64>(64 * res_scale * res_scale) * _1M;
		const u64 remaining = allocated < budget ? budget - allocated : 0;

		if (allocated < budget / 2 || remaining > threshold_1)
		{
			severity = rsx::problem_severity::low;
		}
		else if (remaining > threshold_2)
		{
			severity = rsx::problem_severity::moderate;
		}

		return severity;
	}

	bool device::can_allocate(u64 bytes) const
	{
		if (!m_device)
		{
			return false;
		}

		// The driver total, import included: the 95% cap mirrors the driver's
		// own working-set limit, and the import counts against that limit
		// whether this backend allocated it or not.  Subtracting it here
		// would raise the refusal threshold past the driver's limit and turn
		// graceful refusals into hard out-of-memory commit failures.
		// Measured on an A18 Pro (2026-12-11): the 4 GiB no-copy import is
		// counted in full (4294967296 bytes), leaving about a gigabyte under
		// the cap for everything else.  Counting it is correct; importing
		// only the ranges RSX can reach is the remaining lever.
		return allocation_fits_working_set(m_device->currentAllocatedSize(),
			m_device->recommendedMaxWorkingSetSize(), bytes);
	}

	void device::fill_backend_config(rsx::backend_configuration& cfg) const
	{
		// Metal 4 has no multi-draw command, and nothing in the tree reads this flag
		// today (the VK and GL draw paths consult their own device query), so it
		// records the hardware fact rather than selecting a path.
		cfg.supports_multidraw = false;

		// The host sample count follows the video MSAA setting, so a 1-sample
		// target must not claim hardware MSAA or hardware A2C: the core would
		// then set ROP_MULTISAMPLED and declare a multisample texture against a
		// single-sample surface, and hardware A2C would be a silent no-op.  VK
		// and GL gate the same two flags.
		const bool host_multisampled = g_cfg.video.antialiasing_level != msaa_level::none;
		cfg.supports_hw_msaa = host_multisampled;
		cfg.supports_hw_a2c = host_multisampled;
		cfg.supports_hw_a2c_1spp = false; // unverified at 1 spp; GL disables it too
		cfg.supports_hw_a2one = true;
		cfg.supports_hw_instanced_rendering = true;
		cfg.supports_programmable_blending = true; // framebuffer fetch [[color(n)]]
		cfg.supports_normalized_barycentrics = true;
		// Metal validates `MTLViewport.znear/zfar` to [0,1] and has no unrestricted
		// depth range, so the general clip range is the shader zclip/depth-range
		// transform.
		cfg.supports_extended_depth_range = false;
		cfg.supports_framebufferless_rendering = true;
		// Every encoder in this backend is encoded on the slot's one command buffer
		// and its one queue, so there is no async path to advertise.  VK sets this
		// only when it really owns a second queue.
		cfg.supports_asynchronous_compute = false;

		// Metal has no logic-op state, so the ROP emulates it by reading the
		// destination colour through the framebuffer fetch the programmable-blend
		// path already owns.
		cfg.supports_native_logic_op = false;

		// The range hashes run on every draw and section lookup; Metal's
		// implementation cost is measured, so it takes the full forms.
		cfg.supports_full_range_vertex_fingerprint = true;
		cfg.supports_multilane_section_hash = true;

		// Forced-off on Metal 4 bring-up:
		cfg.supports_hw_renormalization = false;   // Apple silicon is not NV silicon
		cfg.supports_passthrough_dma = false;      // no host-pointer device DMA
		// Metal's [[flat]] interpolant comes from the first vertex, while RSX takes
		// the last; the draw path rotates every primitive group so the two agree
		//.
		cfg.supports_last_provoking_vertex = true;
		// The vertex stage reads the query's visibility counter and discards the
		// primitive when it is zero, so the shared evaluation never has to drain the
		// GPU on the RSX thread.  The predicate slot is always bound (zcull's
		// all-ones word outside a conditional region).
		cfg.supports_hw_conditional_render = true;
		// The guest label is memory the CPU parser reads at the acquire.  A host
		// store at the release is visible to that read immediately, which is what
		// VK and GL do by default (VK:  with the setting off;
		// GL: its host DMA writer).  The GPU write is the opt-in path: it is
		// ordered against the work it releases, but the acquire must then wait
		// for the GPU to land the word, and that wait holds the FIFO reader
		// Honor the setting; do not force the cost on every run.
		cfg.supports_host_gpu_labels = !!g_cfg.video.host_label_synchronization;
	}
} // namespace mtl

#endif // RSX_ENABLE_METAL4
