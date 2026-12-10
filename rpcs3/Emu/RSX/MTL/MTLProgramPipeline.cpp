#include "MTLProgramPipeline.h"

#ifdef RSX_ENABLE_METAL4

#include "MTLShader.h"
#include "MTLFragmentProgram.h"
#include "MTLVertexProgram.h"

#include "MTLInstrumentation.h"
#include "MTLStats.h"

#include "Emu/System.h"

#include "../Program/GLSLTypes.h"
#include "../Program/SPIRVCommon.h"

#include "util/logs.hpp"
#include "Utilities/File.h"

#ifdef __APPLE__
#include <pthread.h>
#endif

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace mtl
{
#if MTL_DEBUG_LOGS
	// TODO(excise): level 5; writes the GLSL and the MSL of one program.
	void diagnostic_dump_program(const char* stage, u32 id, const std::string& glsl, const std::string& msl)
	{
		// TODO(excise): level 5; the car programs (fp 51/53, vp 2/4) sit above the
		// old 32-program prefix, so the car shader was never written.  The bound is
		// the dump budget, not the interesting ids.
		if (id >= 512)
		{
			return;
		}

		std::error_code error;
		std::filesystem::create_directories(probe::dump_directory(), error);
		const std::string base = std::string(probe::dump_directory()) + "/" + stage + "-" + std::to_string(id);

		std::ofstream(base + ".glsl") << glsl;
		std::ofstream(base + ".metal") << msl;

		// TODO(excise): level 5; the constant slots the compiled shader actually
		// reads.  A fill that writes fc[67]/fc[68] is only a cause if the MSL reads
		// them, and a shader that reads a different slot is the Metal-side fault.
		bool slots[256] = {};
		u32 references = 0;

		for (usz at = msl.find("fc["); at != std::string::npos; at = msl.find("fc[", at + 3))
		{
			usz cursor = at + 3;
			u32 index = 0;
			bool digits = false;

			while (cursor < msl.size() && msl[cursor] >= '0' && msl[cursor] <= '9')
			{
				index = index * 10 + static_cast<u32>(msl[cursor] - '0');
				++cursor;
				digits = true;
			}

			if (digits)
			{
				++references;

				if (index < std::size(slots))
				{
					slots[index] = true;
				}
			}
		}

		char list[320];
		usz used = std::snprintf(list, sizeof(list), "Metal 4: msl constants %s id %u, fc refs %u, slots",
			stage, id, references);

		for (u32 index = 0; index < std::size(slots) && used < sizeof(list); ++index)
		{
			if (slots[index])
			{
				used += std::snprintf(list + used, sizeof(list) - used, " %u", index);
			}
		}

		MTL_NOTE(5, "%s", list);

		// TODO(excise): level 5; the argument-table index each MSL buffer is
		// declared at.  The backend binds `fc` at slot 2; a
		// compiled shader that declares the constant file somewhere else would
		// read a different buffer, which is exactly the Metal-only fault this run
		// has to be able to see.
		char buffers[420];
		usz buffer_used = std::snprintf(buffers, sizeof(buffers), "Metal 4: msl buffers %s id %u:", stage, id);

		for (usz at = msl.find("[[buffer("); at != std::string::npos && buffer_used + 56 < sizeof(buffers);
			at = msl.find("[[buffer(", at + 9))
		{
			const usz start = at > 40 ? at - 40 : 0;
			const usz span = std::min<usz>(at - start + 14, sizeof(buffers) - buffer_used - 2);
			buffer_used += std::snprintf(buffers + buffer_used, sizeof(buffers) - buffer_used, " |%.*s",
				static_cast<int>(span), msl.data() + start);
		}

		MTL_NOTE(5, "%s", buffers);
	}

	// TODO(excise): level 5; the ucode and the constant map of one fragment
	// program.  The draw fills the constant ring from this file, so the pair is
	// the other half of every "the shader read the wrong value" question: a slot
	// that the map calls a constant and the ucode holds data at is a value the
	// guest really supplied, and a slot that lands on an instruction word or past
	// the program is an offset the decompiler named wrongly.
	void diagnostic_dump_fragment_constants(const RSXFragmentProgram& program, u32 id, const std::vector<u32>& offsets)
	{
		// TODO(excise): level 5; the same budget as the GLSL/MSL dump.
		if (id >= 512)
		{
			return;
		}

		const u8* data = static_cast<const u8*>(program.get_data());
		const u32 length = program.ucode_length;

		if (!data || !length)
		{
			return;
		}

		std::error_code error;
		std::filesystem::create_directories(probe::dump_directory(), error);
		const std::string base = std::string(probe::dump_directory()) + "/fp-" + std::to_string(id);

		std::ofstream(base + ".ucode.bin", std::ios::binary).write(reinterpret_cast<const char*>(data), length);

		std::ofstream map(base + ".const.txt");
		map << "fp " << id << " ucode_length " << length << " total_length " << program.total_length
			<< " program_offset " << program.offset << " constants " << offsets.size() << "\n";

		for (usz index = 0; index < offsets.size() && index < 256; ++index)
		{
			const u32 at = offsets[index];
			const bool in_bounds = (at + 16) <= length;

			map << "[" << index << "] offset " << at << (in_bounds ? "" : " OUT-OF-BOUNDS");

			for (u32 word = 0; word < 4; ++word)
			{
				u32 value = 0;
				const u32 byte = at + word * 4;

				if (byte + 4 <= length)
				{
					std::memcpy(&value, data + byte, 4);
				}

				char text[16];
				std::snprintf(text, sizeof(text), " %08x", value);
				map << text;
			}

			map << "\n";
		}
	}
#endif // MTL_DEBUG_LOGS

	// The user-facing "Log shader programs" setting.  Vulkan and OpenGL write the
	// generated source beside the cache, and the two shader stages share the naming
	// there.  Metal has one
	// extra hop, so the GLSL the decompiler produced and the MSL it became are both
	// written; the pair is what makes a translation defect reproducible.
	void write_program_log(const char* stage, u32 id, const std::string& glsl, const std::string& msl)
	{
		if (!g_cfg.video.log_programs)
		{
			return;
		}

		const std::string base = fs::get_cache_dir() + "shaderlog/" + stage + "Program" + std::to_string(id);
		fs::write_file(base + ".glsl", fs::rewrite, glsl);
		fs::write_file(base + ".metal", fs::rewrite, msl);
	}

	// The RSX ucode -> GLSL hop.  The decompiler subclasses hold the GLSL dialect;
	// the SPIR-V, MSL and library hops stay in this unit.
	std::string decompile_vertex_program(const RSXVertexProgram& program, std::vector<u16>& constant_ids, bool& has_indexed_constants)
	{
		return decompile_vertex_glsl(program, &constant_ids, &has_indexed_constants);
	}

	std::string decompile_fragment_program(const RSXFragmentProgram& program, std::vector<u32>& constant_offsets, u32 id)
	{
		return decompile_fragment_glsl(program, &constant_offsets, id);
	}

	namespace
	{
		void copy_error_text(char (&destination)[256], NS::Error* error)
		{
			destination[0] = '\0';
			const char* message = (error && error->localizedDescription()) ? error->localizedDescription()->utf8String() : nullptr;
			if (!message)
			{
				return;
			}

			std::strncpy(destination, message, 255);
			destination[255] = '\0';
		}

		// A soft failure is one a retry can clear: a driver hiccup, a transient
		// archive miss or a resource limit.  A deterministic MSL syntax or
		// validation error cannot, so it latches at once.
		//
		// The old test treated any "error: " fragment as hard, but every real
		// compiler diagnostic carries that prefix, so genuine transient failures
		// latched on the first attempt and the retry path was dead.  The test is
		// inverted: name the transient conditions explicitly, and treat a
		// diagnostic that names none of them as hard.
		bool is_transient_compile_error(std::string_view error)
		{
			for (const char* marker : {"internal error", "out of memory", "out of resources",
					 "resource limit", "timeout", "timed out", "interrupted", "device removed",
					 "resource busy", "archive", "not available", "try again"})
			{
				if (error.find(marker) != std::string_view::npos)
				{
					return true;
				}
			}

			return false;
		}

		bool is_hard_compile_error(std::string_view error)
		{
			if (error.empty())
			{
				// No diagnostic at all: nothing says the failure is deterministic, so
				// let the bounded retry decide.
				return false;
			}

			return !is_transient_compile_error(error);
		}

		// The link worker serializes the descriptor on its own thread.  Keep every
		// descriptor alive until the synchronous compiler call has returned.
		struct link_compile_owner
		{
			MTL4::LibraryFunctionDescriptor* vertex_function = nullptr;
			MTL4::LibraryFunctionDescriptor* fragment_function = nullptr;
			MTL4::RenderPipelineDescriptor* descriptor = nullptr;
			MTL4::CompilerTaskOptions* options = nullptr;

			~link_compile_owner()
			{
				if (descriptor)
				{
					descriptor->release();
				}

				if (vertex_function)
				{
					vertex_function->release();
				}

				if (fragment_function)
				{
					fragment_function->release();
				}

				if (options)
				{
					options->release();
				}
			}
		};
	}

	library_slot::~library_slot()
	{
		// A live compile owns the library and the task.  The idle path must have
		// drained it; on the timeout path the cache is deliberately leaked.  A
		// handler that outlived its program reaches this with the state settled,
		// which is why the slot, not the program, holds the objects.
		if (m_library_state.load(std::memory_order_acquire) != library_state::compiling)
		{
			if (m_library)
			{
				m_library->release();
			}

			if (m_task)
			{
				m_task->release();
			}
		}
	}

	u64 library_slot::begin(usz msl_bytes)
	{
		std::lock_guard lock(m_mutex);
		if (m_library_state.load(std::memory_order_acquire) != library_state::absent)
		{
			return 0;
		}

		m_msl_bytes = msl_bytes;
		m_library_state.store(library_state::compiling, std::memory_order_release);
		return m_library_generation.fetch_add(1, std::memory_order_acq_rel) + 1;
	}

	void library_slot::finish(MTL::Library* library, NS::Error* error, u64 generation)
	{
		std::lock_guard lock(m_mutex);
		if (m_library_generation.load(std::memory_order_acquire) != generation)
		{
			// A later compile superseded this one while it ran.  The delivered
			// object is retained by the handler and must not become the slot's
			// library.
			if (library)
			{
				library->release();
			}
			return;
		}

		if (m_library_state.load(std::memory_order_acquire) != library_state::compiling)
		{
			// A duplicate delivery (for example, an immediate failure callback
			// followed by the null-task path) must not replace a ready library.
			if (library)
			{
				library->release();
			}
			return;
		}

		copy_error_text(m_library_error_text, error);
		if (library)
		{
			m_library = library;
		}
		else
		{
			rsx_log.error("Metal: library creation failed for msl bytes %zu: %s", m_msl_bytes,
				m_library_error_text[0] ? m_library_error_text : "unknown");
		}

		m_library_state.store(library ? library_state::ready : library_state::failed, std::memory_order_release);
		m_cv.notify_all();
	}

	void library_slot::reset_latch()
	{
		// A soft link failure must not latch the library forever: the next attempt
		// has to resubmit the compile instead of reading `failed` and returning
		// immediately.  A library that is ready or in flight is untouched.
		std::lock_guard lock(m_mutex);
		if (m_library_state.load(std::memory_order_acquire) != library_state::failed)
		{
			return;
		}

		m_library_state.store(library_state::absent, std::memory_order_release);
		m_library_error_text[0] = '\0';

		// The failed compile's task is finished.  It must be released here: the
		// retry submits a new task, and attach refuses a second one while the
		// stale pointer is held, which would leave the library stuck in
		// `compiling` with no completion handler coming.
		if (m_task)
		{
			m_task->release();
			m_task = nullptr;
		}
	}

	void library_slot::attach(MTL4::CompilerTask* task)
	{
		if (!task)
		{
			return;
		}

		std::lock_guard lock(m_mutex);
		if (m_library_state.load(std::memory_order_acquire) == library_state::compiling && !m_task)
		{
			m_task = task;
			return;
		}

		// The handler already ran, or a task was already attached.  The task is
		// finished or redundant; release it on this thread.
		task->release();
	}

	void library_slot::release_finished_task()
	{
		std::lock_guard lock(m_mutex);
		if (m_task && m_library_state.load(std::memory_order_acquire) != library_state::compiling)
		{
			m_task->release();
			m_task = nullptr;
		}
	}

	library_state library_slot::wait(std::chrono::milliseconds timeout)
	{
		std::unique_lock lock(m_mutex);
		m_cv.wait_for(lock, timeout, [this]
			{
				return m_library_state.load(std::memory_order_acquire) != library_state::compiling;
			});
		return m_library_state.load(std::memory_order_acquire);
	}

	shader_program::~shader_program()
	{
		// The cache owns programs by value, so a job cannot keep one alive.
		// This assertion is the contract: no eviction or cache teardown may run
		// while a compile job still names the program.
		ensure(m_job_refs.load(std::memory_order_acquire) == 0);
	}

	shader_program::shader_program(shader_program&& other) noexcept
		: spv(std::move(other.spv)), msl(std::move(other.msl)), color_output_mask(other.color_output_mask), constant_offsets(std::move(other.constant_offsets)), m_library_slot(std::move(other.m_library_slot)), m_translation_state(other.m_translation_state.load(std::memory_order_acquire))
	{
	}

	shader_program& shader_program::operator=(shader_program&& other) noexcept
	{
		if (this == &other)
		{
			return *this;
		}

		// The slot is replaced rather than mutated.  A handler still in flight
		// holds the old slot through its own shared_ptr, so its delivery lands in
		// memory that outlives this assignment, and the old slot releases
		// the library it receives.
		spv = std::move(other.spv);
		msl = std::move(other.msl);
		color_output_mask = other.color_output_mask;
		constant_offsets = std::move(other.constant_offsets);
		m_library_slot = std::move(other.m_library_slot);
		m_translation_state.store(other.m_translation_state.load(std::memory_order_acquire), std::memory_order_release);
		return *this;
	}

	bool shader_program::translate() const
	{
		u8 state = m_translation_state.load(std::memory_order_acquire);

		if (state == 2)
		{
			return true;
		}

		if (state == 3)
		{
			return false;
		}

		// Two pipelines can name one stage, so the second worker waits for the
		// first instead of translating the same ucode twice.
		std::lock_guard lock(m_translation_mutex);

		state = m_translation_state.load(std::memory_order_acquire);

		if (state == 2)
		{
			return true;
		}

		if (state == 3)
		{
			return false;
		}

		m_translation_state.store(1, std::memory_order_release);
		// The translation writes the reflection and the text, which are
		// logically part of the const view, so the const entry point owns the
		// mutation and the state machine serializes it.
		const bool translated = const_cast<shader_program*>(this)->translate_impl();
		m_translation_state.store(translated ? 2 : 3, std::memory_order_release);
		return translated;
	}

	MTL::Library* shader_program::library() const noexcept
	{
		return m_library_slot->library();
	}

	library_state shader_program::library_compilation_state() const noexcept
	{
		return m_library_slot->state();
	}

	const char* shader_program::library_error() const noexcept
	{
		return m_library_slot->error_text();
	}

	u64 shader_program::begin_library_compile() const
	{
		std::lock_guard lock(m_translation_mutex);
		return m_library_slot->begin(msl.size());
	}

	void shader_program::finish_library_compile(MTL::Library* library, NS::Error* error, u64 generation) const
	{
		m_library_slot->finish(library, error, generation);
	}

	void shader_program::reset_library_latch() const
	{
		m_library_slot->reset_latch();
	}

	void shader_program::attach_library_task(MTL4::CompilerTask* task) const
	{
		m_library_slot->attach(task);
	}

	void shader_program::release_finished_library_task() const
	{
		m_library_slot->release_finished_task();
	}

	bool shader_program::ensure_library(MTL4::Compiler* compiler) const
	{
		return ensure_library_sync(compiler);
	}

	void shader_program::drop_msl_source() const
	{
		if (m_library_slot->state() != library_state::ready)
		{
			return;
		}

#if MTL_DEBUG_LOGS
		if (::mtl::probe::at_least(5)) // level 5 dumps the MSL
		{
			return;
		}
#endif
		std::lock_guard lock(m_translation_mutex);
		std::string().swap(msl);
	}

	std::string shader_program::msl_for_compile() const
	{
		std::lock_guard lock(m_translation_mutex);

		if (!msl.empty() || spv.empty())
		{
			return msl;
		}

		std::string text;
		u32 mask = 0;
		spv_to_msl(spv, is_vertex, text, &mask);
		return text;
	}

	bool shader_program::ensure_library_sync(MTL4::Compiler* compiler) const
	{
		// TODO(excise): level 1; block timer.
		MTL_PERF_SCOPE(1, "program/library");

		// A local reference keeps the slot alive across the waits below even if a
		// cache replacement drops the last reference to this program.
		const std::shared_ptr<library_slot> slot = m_library_slot;

		// Ready first: the MSL text may already have been dropped, and an empty
		// text must not read as a missing library.
		if (slot->state() == library_state::ready)
		{
			drop_msl_source();
			// TODO(excise): level 2; the library cache served this program.
			MTL_PROBE_LATCH(2, "cache/pipeline hit");
			return true;
		}

		if (!compiler)
		{
			return false;
		}

		if (slot->state() == library_state::failed)
		{
			return false;
		}

		if (slot->state() == library_state::compiling)
		{
			// A draw submitted this program; the synchronous preload path may
			// reach it before the handler.  Wait is bounded, and the caller then
			// skips the draw if the compile did not finish.
			const library_state settled = slot->wait(std::chrono::seconds(10));

			if (settled == library_state::compiling)
			{
				rsx_log.error("Metal: timed out waiting for the async library compile");
				return false;
			}

			if (settled == library_state::ready)
			{
				drop_msl_source();
			}

			return settled == library_state::ready;
		}

		// A synchronous build has no worker to translate for it, but a draw may
		// already have queued the same stage; translate() then waits for it
		// rather than translating the ucode twice.
		if (!translate())
		{
			return false;
		}

		const std::string text = msl_for_compile();

		if (text.empty())
		{
			return false;
		}

		const u64 generation = slot->begin(text.size());

		if (!generation)
		{
			return false;
		}

		// TODO(excise): level 2; the library cache missed this program.
		MTL_PROBE_LATCH(2, "cache/pipeline miss");
		// TODO(excise): level 3; the library build attempt.
		MTL_NOTE(3, "program/library build, msl bytes %zu", text.size());
		// TODO(excise): level 2; the hash of one shader, for the cache question.
		MTL_PROBE_LATCH(2, "shader hash");
		// TODO(excise): level 2; which shader hash the title built.
		MTL_PROBE_HISTOGRAM(2, "shader hash", ::mtl::probe::fnv1a(text.data(), text.size()), "msl");

		NS::Error* error = nullptr;
		MTL::Library* library = compile_msl(compiler, text, &error);
		slot->finish(library, error, generation);

		if (library)
		{
			drop_msl_source();
		}

		return library != nullptr;
	}

	void pipeline_jobs::job::finish_link(MTL::RenderPipelineState* value, NS::Error* error_object)
	{
		if (value)
		{
			value->retain();
		}
		state = value;
		copy_error_text(error, error_object);
		phase.store(value ? job_phase::link_ready : job_phase::link_failed, std::memory_order_release);
	}

	pipeline_jobs::pipeline_jobs()
	{
		// One worker until the device reports its concurrency.  The on_init
		// path calls set_worker_count() with the device's recommendation.
		m_link_workers.emplace_back([this] { link_worker_main(); });
	}

	void pipeline_jobs::set_worker_count(u32 count)
	{
		// The compiler is concurrency-safe on macOS 27.  The pool is
		// sized by the device's maximumConcurrentCompilationTaskCount(), or by the
		// user's Shader Compiler Threads setting when it is non-zero.  Shrinking is
		// not implemented: the pool is started once per session and its threads
		// exit with the registry, so growing it is the only case that matters.
		count = std::clamp<u32>(count, 1, 16);

		std::lock_guard lock(m_link_mutex);
		if (m_link_stop)
		{
			return;
		}

		const usz before = m_link_workers.size();

		while (m_link_workers.size() < count)
		{
			m_link_workers.emplace_back([this] { link_worker_main(); });
		}

		// The concurrency assumption is worth one line per session.  A device
		// that recommends fewer tasks than the pool has threads means the pool is
		// not the limiter; a pool that never grew past one says the device
		// recommendation was missing.
		if (m_link_workers.size() != before)
		{
			rsx_log.notice("Metal 4: shader compiler pool has %u worker(s) (requested %u)",
				static_cast<u32>(m_link_workers.size()), count);
		}
	}

	void pipeline_jobs::link_worker_main()
	{
#ifdef __APPLE__
		// A link is background work and competes with the emulated PPU/SPU threads
		// for the few performance cores, so it runs at utility QoS rather than the
		// thread's inherited interactive class.
		pthread_setname_np("Metal Link");
		pthread_set_qos_class_self_np(QOS_CLASS_UTILITY, 0);
#endif

		while (true)
		{
			std::function<void()> compile;
			{
				std::unique_lock lock(m_link_mutex);
				m_link_condition.wait(lock, [this]
					{
						return m_link_stop || !m_link_queue.empty();
					});

				if (m_link_queue.empty())
				{
					if (m_link_stop)
					{
						return;
					}

					continue;
				}

				compile = std::move(m_link_queue.front());
				m_link_queue.pop_front();
			}

#ifdef __APPLE__
			// A draw is waiting for this link, so run it at user-initiated
			// while work is outstanding; the idle pool returns to utility.
			pthread_set_qos_class_self_np(QOS_CLASS_USER_INITIATED, 0);
#endif

			{
				compile();
			}

			// Drop the priority once nothing is queued: a link that no draw is
			// waiting on is background work.
			{
				std::lock_guard lock(m_link_mutex);
				if (m_link_queue.empty())
				{
					m_link_priority.store(false, std::memory_order_release);
#ifdef __APPLE__
					pthread_set_qos_class_self_np(QOS_CLASS_UTILITY, 0);
#endif
				}
			}

			m_condition.notify_all();
		}
	}

	void pipeline_jobs::stop_link_worker()
	{
		{
			std::lock_guard lock(m_link_mutex);
			if (m_link_workers.empty())
			{
				// No worker is left, so a previous timing-out shutdown no
				// longer blocks a later renderer start.
				g_abandoned_worker.store(false, std::memory_order_release);
				return;
			}

			m_link_stop = true;
			m_link_queue.clear();
		}

		m_link_condition.notify_all();

		for (std::thread& worker : m_link_workers)
		{
			if (worker.joinable())
			{
				worker.join();
			}
		}

		m_link_workers.clear();

		// The worker has exited, so it no longer holds the compiler that
		// made the abandoned flag necessary.  Without this the flag outlived the
		// condition it described and every later renderer restart died.
		g_abandoned_worker.store(false, std::memory_order_release);
	}

	pipeline_jobs::~pipeline_jobs()
	{
		stop_link_worker();

		bool abandoned = false;
		{
			std::lock_guard lock(m_mutex);
			if (!m_jobs.empty())
			{
				m_abandoned = true;
				for (auto& entry : m_jobs)
				{
					entry.second->phase.store(job_phase::abandoned, std::memory_order_release);
				}

				m_jobs.clear();
				m_attention.store(0, std::memory_order_release);
				abandoned = true;
			}
		}

		if (abandoned)
		{
			// The jobs were destroyed; callbacks already hold shared_ptr records if a
			// handler is still in flight.  Delivered objects are leaked deliberately.
			rsx_log.error("Metal: pipeline registry destroyed with unfinished shader jobs");
		}
	}

	bool pipeline_jobs::submit(const vertex_program& vertex, const fragment_program& fragment,
		const pipeline_properties& properties, const shader_context& context,
		std::function<pipeline* (std::unique_ptr<pipeline>&)> callback)
	{
		std::lock_guard lock(m_mutex);

		if (!m_accepting || m_shutting_down || (context.device_lost && context.device_lost->load(std::memory_order_acquire)))
		{
			return false;
		}

		const key id{ vertex.id, fragment.id, properties };

		if (m_failures.find(id) != m_failures.end() || m_jobs.find(id) != m_jobs.end())
		{
			return false;
		}

		auto work = std::make_shared<job>();
		work->id = id;
		work->vertex = &vertex;
		work->fragment = &fragment;
		vertex.add_job_ref();
		fragment.add_job_ref();
		work->context = context;
		work->callback = std::move(callback);
		m_lost_flag = context.device_lost;
		m_jobs.emplace(id, std::move(work));
		m_attention.store(static_cast<u32>(m_jobs.size()), std::memory_order_release);
		m_link_priority.store(true, std::memory_order_release);
		m_submitted++;
		return true;
	}

	bool pipeline_jobs::permanently_failed(u32 vertex_id, u32 fragment_id, const pipeline_properties& properties) const
	{
		std::lock_guard lock(m_mutex);
		const key id{ vertex_id, fragment_id, properties };
		return m_failures.find(id) != m_failures.end();
	}

	bool pipeline_jobs::submit_library(const shader_program& program, MTL4::Compiler* compiler)
	{
		// The completion handler holds the slot, not the program, so a program the
		// cache drops while the compile runs cannot leave the handler with a
		// dangling pointer.
		const std::shared_ptr<library_slot> slot = program.library_control();

		if (!slot || slot->state() != library_state::absent)
		{
			return false;
		}

		// The worker translates the guest program first; only then is there text
		// to compile.  A failed translation latches the slot so the job publishes
		// the failure instead of queueing it again on every clause.
		if (!program.translate())
		{
			const u64 failed_generation = slot->begin(0);
			if (failed_generation)
			{
				slot->finish(nullptr, nullptr, failed_generation);
			}
			return false;
		}

		// A resubmit after the text was dropped regenerates it from spv, as a
		// local the compile owns.
		const std::string text = program.msl_for_compile();

		if (text.empty())
		{
			return false;
		}

		const u64 generation = slot->begin(text.size());
		if (!generation)
		{
			return false;
		}

		MTL::NewLibraryCompletionHandlerFunction handler =
			[slot, generation](MTL::Library* library, NS::Error* error)
		{
			NS::AutoreleasePool* pool = NS::AutoreleasePool::alloc()->init();
			if (library)
			{
				library->retain();
			}
			slot->finish(library, error, generation);
			pool->release();
		};

		MTL4::CompilerTask* task = compile_msl_async(compiler, text, std::move(handler));
		slot->attach(task);

		if (!task)
		{
			// The handler may already have delivered a failure.  Only synthesize
			// one when the state is still compiling.
			if (slot->state() == library_state::compiling)
			{
				slot->finish(nullptr, nullptr, generation);
			}
			return false;
		}

		return true;
	}

	bool pipeline_jobs::enqueue_link(std::function<void()>&& compile)
	{
		{
			std::lock_guard lock(m_link_mutex);
			if (m_link_stop)
			{
				return false;
			}

			m_link_queue.push_back(std::move(compile));
			m_link_priority.store(true, std::memory_order_release);
		}

		m_link_condition.notify_all();
		return true;
	}

	bool pipeline_jobs::enqueue_compile(std::function<void()>&& compile)
	{
		if (!compile)
		{
			return false;
		}

		return enqueue_link(std::move(compile));
	}

	bool pipeline_jobs::submit_link(const std::shared_ptr<job>& work)
	{
		const vertex_program& vertex = *work->vertex;
		const fragment_program& fragment = *work->fragment;

		if (!work->context.compiler || !vertex.library() || !fragment.library())
		{
			std::strncpy(work->error, "library unavailable", sizeof(work->error) - 1);
			work->phase.store(job_phase::link_failed, std::memory_order_release);
			return false;
		}

		work->phase.store(job_phase::link, std::memory_order_release);

		NS::AutoreleasePool* pool = NS::AutoreleasePool::alloc()->init();

		auto owner = std::make_shared<link_compile_owner>();

		owner->vertex_function = MTL4::LibraryFunctionDescriptor::alloc()->init();
		owner->vertex_function->setLibrary(vertex.library());
		owner->vertex_function->setName(NS::String::string(work->context.vertex_entry.c_str(), NS::UTF8StringEncoding));

		owner->fragment_function = MTL4::LibraryFunctionDescriptor::alloc()->init();
		owner->fragment_function->setLibrary(fragment.library());
		owner->fragment_function->setName(NS::String::string(work->context.fragment_entry.c_str(), NS::UTF8StringEncoding));

		owner->descriptor = MTL4::RenderPipelineDescriptor::alloc()->init();
		owner->descriptor->setVertexFunctionDescriptor(owner->vertex_function);
		owner->descriptor->setFragmentFunctionDescriptor(owner->fragment_function);

		// The translation has finished by now, so the descriptor can drop the
		// write masks of attachments the fragment program never writes.  The
		// cache key keeps the guest mask, which the draw path forms before the
		// worker has the reflection.
		pipeline_properties effective = work->id.properties;
		for (u32 index = 0; index < effective.write_mask.size(); ++index)
		{
			if ((work->fragment->color_output_mask & (1u << index)) == 0)
			{
				effective.write_mask[index] = MTL::ColorWriteMaskNone;
			}
		}

		apply_pipeline_properties(owner->descriptor, effective);

		owner->options = nullptr;
		if (work->context.options)
		{
			// Task options are mutable, non-Sendable objects.  The compiler can
			// serialize a task after the call returns, so sharing the device's one
			// options object across links is a data race.  Give every link its own
			// snapshot and keep it alive until the compiler call has returned.
			owner->options = MTL4::CompilerTaskOptions::alloc()->init();
			if (NS::Array* archives = work->context.options->lookupArchives())
			{
				owner->options->setLookupArchives(archives);
			}
		}

		pool->release();

		const bool queued = enqueue_link([this, work, owner]
		{
			NS::AutoreleasePool* compile_pool = NS::AutoreleasePool::alloc()->init();

			NS::Error* error = nullptr;
			MTL::RenderPipelineState* state = work->context.compiler->newRenderPipelineState(
				owner->descriptor, owner->options, &error);

			// The synchronous call returns +1.  finish_link retains the state for
			// the pipeline; drop the compiler's reference afterwards.
			work->finish_link(state, error);
			if (state)
			{
				state->release();

				// Publish the completed link through the ready queue.  advance()
				// does not have to walk the in-flight set to discover it.
				std::lock_guard lock(m_mutex);
				if (!m_shutting_down && !m_abandoned)
				{
					m_ready.push_back(work);
				}
			}

			compile_pool->release();
		});

		if (!queued)
		{
			std::strncpy(work->error, "link worker stopped", sizeof(work->error) - 1);
			work->phase.store(job_phase::link_failed, std::memory_order_release);
			return false;
		}

		return true;
	}

	void pipeline_jobs::abandon_locked()
	{
		m_abandoned = true;
		for (auto& entry : m_jobs)
		{
			entry.second->phase.store(job_phase::abandoned, std::memory_order_release);
		}
		m_jobs.clear();
		m_ready.clear();
		m_attention.store(0, std::memory_order_release);
	}

	void pipeline_jobs::advance()
	{
		// The registry is empty on almost every clause, so do not take the
		// mutex just to discover that.  The counter is only a hint; the locked
		// empty check below is still the authority.
		if (m_attention.load(std::memory_order_acquire) == 0)
		{
			return;
		}

		std::vector<std::shared_ptr<job>> publish;
		{
			std::lock_guard lock(m_mutex);

			// Completed jobs first.  They are still in m_jobs for ownership,
			// but the walk below skips their phase; the erase after publication
			// removes them.
			if (!m_ready.empty())
			{
				publish.insert(publish.end(), m_ready.begin(), m_ready.end());
				m_ready.clear();
			}

			if (m_jobs.empty())
			{
				m_attention.store(0, std::memory_order_release);
				return;
			}

			if (m_lost_flag && m_lost_flag->load(std::memory_order_acquire))
			{
				abandon_locked();
				return;
			}

			const auto now = std::chrono::steady_clock::now();

			for (auto& entry : m_jobs)
			{
				const auto& work = entry.second;
				job_phase phase = work->phase.load(std::memory_order_acquire);

				if (phase == job_phase::libraries)
				{
					const shader_program* programs[2] = { work->vertex, work->fragment };
					bool ready = true;

					for (u32 index = 0; index < 2; ++index)
					{
						const shader_program* program = programs[index];
						const library_state state = program->library_compilation_state();

						if (state == library_state::failed)
						{
							std::strncpy(work->error, program->library_error()[0] ? program->library_error() : "library compilation failed",
								sizeof(work->error) - 1);
							work->phase.store(job_phase::link_failed, std::memory_order_release);
							ready = false;
							break;
						}

						if (state == library_state::absent && !work->library_queued[index])
						{
							work->library_queued[index] = true;

							// The guest program is still untranslated here.  Both the
							// translation and the library start are compiler work, so
							// they run on the link pool while the draw path keeps
							// recording.  The job holds the programs it names.
							if (!enqueue_link([this, work, program, compiler = work->context.compiler]
							{
								NS::AutoreleasePool* pool = NS::AutoreleasePool::alloc()->init();
								submit_library(*program, compiler);
								pool->release();
							}))
							{
								std::strncpy(work->error, "library worker stopped", sizeof(work->error) - 1);
								work->phase.store(job_phase::link_failed, std::memory_order_release);
								ready = false;
								break;
							}
						}

						if (program->library_compilation_state() != library_state::ready)
						{
							ready = false;
						}
						else
						{
							program->drop_msl_source();
						}
					}

					if (ready && work->phase.load(std::memory_order_acquire) == job_phase::libraries)
					{
						submit_link(work);
					}
				}
				else if (phase == job_phase::link_failed)
				{
					const bool libraries_done =
						work->vertex->library_compilation_state() != library_state::compiling &&
						work->fragment->library_compilation_state() != library_state::compiling;

					// The link stage cannot reliably tell a transient driver
					// failure from a deterministic descriptor error, because both
					// arrive as a non-empty diagnostic and a real compiler message
					// carries no transient marker.  Classifying on the text therefore
					// latched soft failures on the first pass.  The bounded
					// retry is the classifier: every link failure is retried until
					// the budget is spent, so a soft failure recovers and a genuinely
					// deterministic error costs three bounded attempts instead of a
					// permanent latch.
					if (work->attempts < 3 && libraries_done && now >= work->retry_at)
					{
						// The delay is 50, 100 and 200 ms: the exponent is the attempt
						// that has already failed, not the one about to start.
						work->retry_at = now + std::chrono::milliseconds(50) * (1u << work->attempts);
						work->attempts++;
						work->error[0] = '\0';

						// A failure may have come from a library, so clear both
						// latches and restart the job at the library phase.  Without
						// this the retry sees `failed` and gives up immediately.
						work->vertex->reset_library_latch();
						work->fragment->reset_library_latch();
						// The reset stages must be queued again, or the job would
						// wait for a task nobody starts.
						work->library_queued[0] = false;
						work->library_queued[1] = false;
						work->phase.store(job_phase::libraries, std::memory_order_release);
					}
					else if (work->attempts >= 3 && libraries_done)
					{
						// Only an exhausted retry budget is a publishable
						// failure.  A failure before its backoff has elapsed stays in
						// link_failed and is retried when retry_at arrives; publishing
						// it here is what latched the failure forever.
						// Keep the job in the registry so teardown cannot destroy the
						// program under a live completion handler.
						publish.push_back(work);
					}
				}
				else if (phase == job_phase::link_ready)
				{
					// Already in m_ready; publishing it here would double-publish.
					continue;
				}
			}

			for (const auto& work : publish)
			{
				m_jobs.erase(work->id);
			}

			m_attention.store(static_cast<u32>(m_jobs.size()), std::memory_order_release);
		}

		for (const auto& work : publish)
		{
			const job_phase phase = work->phase.load(std::memory_order_acquire);

			if (phase == job_phase::link_ready && work->state)
			{
				std::unique_ptr<pipeline> storage = std::make_unique<pipeline>();
				storage->state = work->state;
				work->state = nullptr;
				work->callback(storage);
				// TODO(excise): level 2; one asynchronous link completed.
				MTL_PROBE_LATCH(2, "program/async link ready");
			}
			else
			{
				{
					std::lock_guard lock(m_mutex);
					m_failures[work->id] = 1;
				}

				// A latched pipeline is geometry that never appears; the overlay
				// prints this count next to the interpreter refusals.
				stats::get().latched_failures.fetch_add(1, std::memory_order_relaxed);

				rsx_log.error("Metal: asynchronous pipeline failed (vp %u, fp %u): %s",
					work->id.vertex_id, work->id.fragment_id,
					work->error[0] ? work->error : "unknown");
				// TODO(excise): level 2; one asynchronous link failed.
				MTL_PROBE_LATCH(2, "program/async failed");
			}

			if (work->vertex)
			{
				work->vertex->release_finished_library_task();
			}

			if (work->fragment)
			{
				work->fragment->release_finished_library_task();
			}

			std::lock_guard lock(m_mutex);
			m_published++;
		}
	}

	bool pipeline_jobs::wait_for_idle(std::chrono::milliseconds timeout,
		const std::function<void(u32, u32)>& progress,
		const std::function<bool()>& stop)
	{
		const auto deadline = std::chrono::steady_clock::now() + timeout;

		while (true)
		{
			advance();

			if (stop && stop())
			{
				return false;
			}

			u32 done = 0;
			u32 total = 0;
			bool empty = false;
			bool abandoned = false;
			{
				std::lock_guard lock(m_mutex);
				done = m_published;
				total = m_submitted;
				empty = m_jobs.empty();
				abandoned = m_abandoned;
			}

			if (progress)
			{
				progress(done, total);
			}

			if (abandoned)
			{
				return false;
			}

			if (empty)
			{
				return true;
			}

			if (std::chrono::steady_clock::now() >= deadline)
			{
				return false;
			}

			std::unique_lock lock(m_mutex);
			m_condition.wait_for(lock, std::chrono::milliseconds(10));
		}
	}

	bool pipeline_jobs::idle() const
	{
		std::lock_guard lock(m_mutex);
		return m_jobs.empty();
	}

	u32 pipeline_jobs::published_total() const
	{
		std::lock_guard lock(m_mutex);
		return m_published;
	}

	bool pipeline_jobs::shutdown()
	{
		{
			std::lock_guard lock(m_mutex);
			m_accepting = false;
			m_shutting_down = true;
		}

		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);

		while (true)
		{
			advance();

			bool empty = false;
			{
				std::lock_guard lock(m_mutex);
				empty = m_jobs.empty();
			}

			if (empty)
			{
				stop_link_worker();
				return !m_abandoned;
			}

			if (std::chrono::steady_clock::now() >= deadline)
			{
				break;
			}

			std::unique_lock lock(m_mutex);
			m_condition.wait_for(lock, std::chrono::milliseconds(10));
		}

		u32 remaining = 0;
		{
			std::lock_guard lock(m_mutex);
			remaining = static_cast<u32>(m_jobs.size());
			abandon_locked();
			// TODO(excise): level 1; the compiler did not drain at teardown.
			MTL_PROBE_LATCH(1, "session/archive skipped after abort");
		}
		// The link worker was not stopped, so it still holds this device's compiler
		// and program addresses.  A later init must not create a second compiler
		// beside it.
		g_abandoned_worker.store(true, std::memory_order_release);
		rsx_log.error("Metal: %u shader jobs did not finish before teardown; the device is left alive", remaining);
		return false;
	}

	void program_cache::preload_wait(rsx::shader_loading_dialog_native* dlg)
	{
		if (!m_preload_jobs)
		{
			return;
		}

		// The dialog's second bar is the asynchronous stage.  The first bar shows
		// how many archive entries were unpacked; this one shows how many pipeline
		// jobs were published.
		auto progress = [dlg](u32 done, u32 total)
		{
			if (!dlg)
			{
				return;
			}

			dlg->set_limit(1, total);
			dlg->set_value(1, done);
			dlg->update_msg(1, fmt::format("Compiling Metal pipeline %u of %u", done, total));
		};

		// A single stuck driver call must not hold the loading screen forever.
		// The draw path can still submit later, and teardown abandons the rest.
		if (!m_preload_jobs->wait_for_idle(std::chrono::minutes(10), progress, [] { return Emu.IsStopped(); }))
		{
			// TODO(excise): level 1; the preload did not drain.
			MTL_PROBE_LATCH(1, "preload/aborted");
		}
	}

	pipeline::~pipeline()
	{
		if (state)
		{
			state->release();
		}
	}

	void MTLTraits::recompile_vertex_program(const RSXVertexProgram& program, vertex_program_type& data, usz id)
	{
		data.id = static_cast<u32>(id);
		data.is_vertex = true;
		data.spv.clear();
		data.msl.clear();
		data.color_output_mask = 0;
		data.constant_ids.clear();
		data.has_indexed_constants = false;

		// The cache miss only copies the guest program.  The worker that builds
		// the pipeline translates it, so the RSX thread never decompiles,
		// glslangs or cross-compiles.
		data.pending = program;
	}

	bool vertex_program::translate_impl()
	{
		// TODO(excise): level 1; block timer.
		MTL_PERF_SCOPE(1, "program/compile vertex");

		if (!pending)
		{
			return false;
		}

		// Vulkan-rule GLSL: glslang needs it to reach SPIR-V.
		std::string glsl = decompile_vertex_program(*pending, constant_ids, has_indexed_constants);
		if (glsl.empty())
		{
			rsx_log.error("Metal: the vertex decompile produced no GLSL (vp id %u)", id);
			pending.reset();
			return false;
		}

		if (!spirv::compile_glsl_to_spv(spv, glsl, ::glsl::glsl_vertex_program, ::glsl::glsl_rules_vulkan))
		{
			rsx_log.error("Metal: vertex SPIR-V compilation failed (vp id %u)", id);
			spv.clear();
			pending.reset();
			return false;
		}

		if (!spv_to_msl(spv, true, msl, &color_output_mask))
		{
			rsx_log.error("Metal: vertex MSL translation failed (vp id %u)", id);
			spv.clear();
			pending.reset();
			return false;
		}

		write_program_log("Vertex", id, glsl, msl);

		// TODO(excise): level 3; the vertex build reached the MSL stage.
		MTL_NOTE(3, "program/compile vertex, vp id %u, msl bytes %zu", id, msl.size());
		// TODO(excise): level 2; the vertex build ran.
		MTL_PROBE_LATCH(2, "shader/vertex build");

#if MTL_DEBUG_LOGS
		// TODO(excise): level 5; writes the vertex GLSL and MSL.
		if (::mtl::probe::at_least(5))
		{
			diagnostic_dump_program("vs", id, glsl, msl);
		}
#endif

		pending.reset();
		return true;
	}

	void MTLTraits::recompile_fragment_program(const RSXFragmentProgram& program, fragment_program_type& data, usz id)
	{
		data.id = static_cast<u32>(id);
		data.is_vertex = false;
		data.spv.clear();
		data.msl.clear();
		data.color_output_mask = 0;
		data.constant_offsets.clear();

		// The cache miss only copies the guest program; see the vertex sibling.
		data.pending = RSXFragmentProgram::clone(program);
	}

	bool fragment_program::translate_impl()
	{
		// TODO(excise): level 1; block timer.
		MTL_PERF_SCOPE(1, "program/compile fragment");

		if (!pending)
		{
			return false;
		}

		std::string glsl = decompile_fragment_program(*pending, constant_offsets, id);
		if (glsl.empty())
		{
			rsx_log.error("Metal: the fragment decompile produced no GLSL (fp id %u)", id);
			pending.reset();
			return false;
		}

#if MTL_DEBUG_LOGS
		// EXCISE-BEGIN fp-ucode-image
		// TODO(excise): level 5; freeze the identity of the image that produced the
		// offset map, so the draw can say whether the literals it reads are the same
		// bytes.  Bounded: the last 16 dwords, which is where a fragment program's
		// trailing literals live, plus the hash of the whole program.
		{
			const u32 length = pending->ucode_length;
			const u8* base = static_cast<const u8*>(pending->get_data());
			const u32 words = std::min<u32>(length / 4, 16);

			diagnostic_ucode_hash = base ? probe::fnv1a(base, length) : 0;
			diagnostic_ucode_offset = pending->offset;
			diagnostic_ucode_length = length;

			for (u32 i = 0; i < words; ++i)
			{
				std::memcpy(&diagnostic_ucode_tail[i], base + length - (words - i) * 4, 4);
			}
		}
		// EXCISE-END fp-ucode-image
#endif

#if MTL_DEBUG_LOGS
		// TODO(excise): level 5; the GLSL before the compile, so a program that
		// fails validation still leaves the source that failed.
		if (::mtl::probe::at_least(5))
		{
			std::error_code dump_error;
			std::filesystem::create_directories(probe::dump_directory(), dump_error);
			std::ofstream(std::string(probe::dump_directory()) + "/fp-" + std::to_string(id) + ".pre.glsl") << glsl;
		}
#endif

		if (!spirv::compile_glsl_to_spv(spv, glsl, ::glsl::glsl_fragment_program, ::glsl::glsl_rules_vulkan))
		{
			rsx_log.error("Metal: fragment SPIR-V compilation failed (fp id %u)", id);
			spv.clear();
			pending.reset();
			return false;
		}

		if (!spv_to_msl(spv, false, msl, &color_output_mask))
		{
			rsx_log.error("Metal: fragment MSL translation failed (fp id %u)", id);
			spv.clear();
			pending.reset();
			return false;
		}

		write_program_log("Fragment", id, glsl, msl);

		// TODO(excise): level 3; the fragment build reached the MSL stage.
		MTL_NOTE(3, "program/compile fragment, fp id %u, msl bytes %zu", id, msl.size());
		// TODO(excise): level 2; the fragment build ran.
		MTL_PROBE_LATCH(2, "shader/fragment build");

		// TODO(excise): level 5; the MSL source of the first fragments, as one block.
		if (id < 4)
		{
			MTL_NOTE_DUMP(5, msl.c_str());
		}

#if MTL_DEBUG_LOGS
		// TODO(excise): level 5; writes the fragment GLSL and MSL.
		if (::mtl::probe::at_least(5))
		{
			diagnostic_dump_program("fp", id, glsl, msl);

			// TODO(excise): level 5; the ucode the constant map indexes.
			diagnostic_dump_fragment_constants(*pending, id, constant_offsets);
		}
#endif

		pending.reset();
		return true;
	}

	void MTLTraits::validate_pipeline_properties(const vertex_program_type&, const fragment_program_type& fragment, pipeline_properties& properties)
	{
		// A program without a finished translation carries no reflection, so its
		// properties are left alone and the descriptor is trimmed from the mask
		// once the worker has it.  A zero mask on a translated program is not
		// the same thing: it is a program with no colour output, and it must
		// clear every write mask so an unwritten attachment cannot be written.
		if (!fragment.translation_ready())
		{
			return;
		}

		// Mask each write mask by the fragment program's live colour outputs (the
		// VKTraits intent, -41).
		const u32 attachment_count = static_cast<u32>(properties.write_mask.size());

		// EXCISE-BEGIN pipeline-validate-trace
		static atomic_t<u32> diagnostic_validate = 0;
		if (diagnostic_validate++ < 12)
		{
			// TODO(excise): level 3; per-event trace line.
			MTL_NOTE(3, "Metal 4: validate fp id %u, reflected output mask 0x%x, write mask before 0x%x 0x%x 0x%x 0x%x",
				fragment.id, fragment.color_output_mask,
				static_cast<u32>(properties.write_mask[0]), static_cast<u32>(properties.write_mask[1]),
				static_cast<u32>(properties.write_mask[2]), static_cast<u32>(properties.write_mask[3]));
		}
		// EXCISE-END pipeline-validate-trace

		for (u32 index = 0; index < attachment_count; ++index)
		{
			if ((fragment.color_output_mask & (1u << index)) == 0)
			{
				properties.write_mask[index] = MTL::ColorWriteMaskNone;
			}
		}

		// EXCISE-BEGIN pipeline-validate-after
		if (diagnostic_validate <= 12)
		{
			// TODO(excise): level 3; per-event trace line.
			MTL_NOTE(3, "Metal 4: validate fp id %u, write mask after 0x%x 0x%x 0x%x 0x%x, attachment count %u",
				fragment.id, static_cast<u32>(properties.write_mask[0]), static_cast<u32>(properties.write_mask[1]),
				static_cast<u32>(properties.write_mask[2]), static_cast<u32>(properties.write_mask[3]),
				properties.attachment_count);
		}
		// EXCISE-END pipeline-validate-after
	}

	MTLTraits::pipeline_type* MTLTraits::build_pipeline(
		const vertex_program_type& vertex,
		const fragment_program_type& fragment,
		const pipeline_properties& properties,
		bool compile_async,
		std::function<pipeline_type*(pipeline_storage_type&)> callback,
		const ExtraData& extra)
	{
		// TODO(excise): level 1; block timer for the submission only.
		MTL_PERF_SCOPE(1, "program/pipeline");

		if (!compile_async || !extra.jobs)
		{
			// The device maximizes concurrent compilation, so a synchronous build
			// may run beside the link worker's compiler call.  The link
			// worker's queue serializes only its own calls; the interpreter's
			// links go through that queue as well.
			return build_pipeline_sync(vertex, fragment, properties, std::move(callback), extra);
		}

		if (extra.jobs->permanently_failed(vertex.id, fragment.id, properties))
		{
			return nullptr;
		}

		if (!extra.jobs->submit(vertex, fragment, properties, extra, std::move(callback)))
		{
			return nullptr;
		}

		// TODO(excise): level 2; one asynchronous job was submitted.
		MTL_PROBE_LATCH(2, "program/async submitted");

		if (extra.drain_on_submit)
		{
			extra.jobs->advance();
		}

		return nullptr;
	}

	MTLTraits::pipeline_type* MTLTraits::build_pipeline_sync(
		const vertex_program_type& vertex,
		const fragment_program_type& fragment,
		const pipeline_properties& properties,
		std::function<pipeline_type*(pipeline_storage_type&)> callback,
		const ExtraData& extra)
	{
		if (!extra.compiler)
		{
			rsx_log.error("Metal: no MTL4 compiler for the pipeline build");
			return nullptr;
		}

		// The synchronous preload path also creates NS objects on a thread that has
		// no autorelease pool.
		NS::AutoreleasePool* pool = NS::AutoreleasePool::alloc()->init();

		// The library is per program id and is created once.
		if (!vertex.ensure_library(extra.compiler) || !fragment.ensure_library(extra.compiler))
		{
			rsx_log.error("Metal: shader library creation failed");
			pool->release();
			return nullptr;
		}

		MTL4::LibraryFunctionDescriptor* vertex_function = MTL4::LibraryFunctionDescriptor::alloc()->init();
		vertex_function->setLibrary(vertex.library());
		vertex_function->setName(NS::String::string(extra.vertex_entry.c_str(), NS::UTF8StringEncoding));

		MTL4::LibraryFunctionDescriptor* fragment_function = MTL4::LibraryFunctionDescriptor::alloc()->init();
		fragment_function->setLibrary(fragment.library());
		fragment_function->setName(NS::String::string(extra.fragment_entry.c_str(), NS::UTF8StringEncoding));

		MTL4::RenderPipelineDescriptor* descriptor = MTL4::RenderPipelineDescriptor::alloc()->init();
		descriptor->setVertexFunctionDescriptor(vertex_function);
		descriptor->setFragmentFunctionDescriptor(fragment_function);

		// The synchronous build translated the fragment above, so its
		// reflection is available to trim the attachments it never writes.
		pipeline_properties effective = properties;
		for (u32 index = 0; index < effective.write_mask.size(); ++index)
		{
			if ((fragment.color_output_mask & (1u << index)) == 0)
			{
				effective.write_mask[index] = MTL::ColorWriteMaskNone;
			}
		}

		// The landed state applier fills the PSO-relevant subset.
		apply_pipeline_properties(descriptor, effective);

		NS::Error* error = nullptr;
		MTL::RenderPipelineState* state = extra.compiler->newRenderPipelineState(descriptor, extra.options, &error);

		vertex_function->release();
		fragment_function->release();
		descriptor->release();

		if (!state)
		{
			const char* message = (error && error->localizedDescription()) ? error->localizedDescription()->utf8String() : "unknown";
			rsx_log.error("Metal: render pipeline creation failed: %s", message);
			pool->release();
			return nullptr;
		}

		pipeline_storage_type result = std::make_unique<pipeline>();
		result->state = state;
		pipeline_type* compiled = callback(result);
		pool->release();
		return compiled;
	}
}

#endif // RSX_ENABLE_METAL4
