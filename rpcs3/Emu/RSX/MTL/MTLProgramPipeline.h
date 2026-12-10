#pragma once

#include "MTLDevice.h"

#ifdef RSX_ENABLE_METAL4

#include "MTLPipeline.h"

#include "../Program/ProgramStateCache.h"
#include "../Program/program_util.h"
#include "../rsx_cache.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace mtl
{
	// The guest ucode -> GLSL step.  The Metal decompiler subclass lands with the
	// shader front-end unit; the traits
	// call this seam so the SPIR-V -> MSL step, the library and the pipeline can
	// land first.  These are the only hop not implemented by this unit.
	//
	// The fragment seam also returns the literal relocation table, which the draw
	// path needs to fill the fragment constant file
	//
	std::string decompile_vertex_program(const RSXVertexProgram& program, std::vector<u16>& constant_ids, bool& has_indexed_constants);
	std::string decompile_fragment_program(const RSXFragmentProgram& program, std::vector<u32>& constant_offsets, u32 id = 0);

	// The library stage of one program.  The shared cache has only a real entry
	// or a null entry; the registry needs the difference between absent, in
	// flight and failed so a second draw does not submit the same MSL again.
	enum class library_state : u8
	{
		absent,
		compiling,
		ready,
		failed
	};

	// The library half of a program: the MTL::Library, the compile state machine
	// and the mutex that guards them.  It is reference counted on its own, so an
	// asynchronous completion handler can hold it without a pointer into a
	// shader_program the cache may drop or replace.  A handler that outlives
	// its program therefore still delivers into valid memory, and the library it
	// delivers is released by the slot's destructor.
	class library_slot
	{
	public:
		library_slot() = default;
		~library_slot();
		library_slot(const library_slot&) = delete;
		library_slot& operator=(const library_slot&) = delete;

		MTL::Library* library() const noexcept
		{
			return m_library;
		}
		const char* error_text() const noexcept
		{
			return m_library_error_text;
		}
		library_state state() const noexcept
		{
			return m_library_state.load(std::memory_order_acquire);
		}

		// Start a compile.  Zero when one is already in flight or the library is
		// settled; otherwise the generation the delivery must carry.
		u64 begin(usz msl_bytes);

		// Deliver the result of the compile started by begin().  Called by the
		// Metal completion handler, and synchronously by the preload path.
		void finish(MTL::Library* library, NS::Error* error, u64 generation);

		// Attach the compiler task that owns the in-flight compile, so the slot can
		// release it when the compile settles.
		void attach(MTL4::CompilerTask* task);

		// Release the task of a finished compile.  Safe to call repeatedly.
		void release_finished_task();

		// Clear a latched failure so the next attempt recompiles.
		void reset_latch();

		// Block until the compile leaves `compiling`.  Returns the state it reached;
		// `compiling` means the wait timed out.
		library_state wait(std::chrono::milliseconds timeout);

	private:
		MTL::Library* m_library = nullptr;
		MTL4::CompilerTask* m_task = nullptr;
		std::mutex m_mutex;
		std::condition_variable m_cv;
		std::atomic<library_state> m_library_state{library_state::absent};
		std::atomic<u64> m_library_generation{0};
		usz m_msl_bytes = 0;
		char m_library_error_text[256]{};
	};

	// One compiled guest shader: the SPIR-V, the MSL and the MTL::Library that
	// owns the entry.  The library is per program id, not per pipeline, because
	// SPIRV-Cross is not free.  The library is created lazily, when
	// the MTL4::Compiler is first available.
	struct shader_program
	{
		std::vector<u32> spv;
		// Mutable: drop_msl_source frees the text once the library exists, and
		// a resubmit regenerates it from spv.  Kept while diagnostics level 5
		// (which dumps the text) is on.
		mutable std::string msl;
		// Mutable for the same reason: regeneration re-derives the mask.
		mutable u32 color_output_mask = 0; // bit i set when the stage writes [[color(i)]]
		bool is_vertex = false;

		// The fragment literal relocation table, in vec4 units
		// Empty for a vertex program, and for a
		// fragment program with no literals.
		std::vector<u32> constant_offsets;

		shader_program() = default;
		virtual ~shader_program();
		shader_program(const shader_program&) = delete;
		shader_program& operator=(const shader_program&) = delete;
		shader_program(shader_program&& other) noexcept;
		shader_program& operator=(shader_program&& other) noexcept;

		// Produce the SPIR-V and MSL from the guest program stored at creation.
		// The translation runs once, on a compiler worker; the draw path only
		// observes the state.  Returns whether the stage translated.
		bool translate() const;

		// True once translation finished successfully.  The reflected colour
		// mask and the constant map are only read after this turns true.
		bool translation_ready() const noexcept
		{
			return m_translation_state.load(std::memory_order_acquire) == 2;
		}

		MTL::Library* library() const noexcept;
		library_state library_compilation_state() const noexcept;
		const char* library_error() const noexcept;

		// The async library state machine.  begin is called under the registry
		// mutex; finish is called by the Metal completion handler.  Each forwards
		// to the slot, which the handler holds for its own lifetime.
		const std::shared_ptr<library_slot>& library_control() const noexcept { return m_library_slot; }

		u64 begin_library_compile() const;
		void finish_library_compile(MTL::Library* library, NS::Error* error, u64 generation) const;
		void attach_library_task(MTL4::CompilerTask* task) const;
		void release_finished_library_task() const;

		// Clear a latched library failure so a soft retry recompiles it.
		void reset_library_latch() const;

		// A job holds its programs without owning them, because the program
		// cache stores them by value.  The count turns a future eviction into a
		// loud assertion instead of a use-after-free in a completion handler.
		void add_job_ref() const { m_job_refs.fetch_add(1, std::memory_order_acq_rel); }
		void release_job_ref() const { m_job_refs.fetch_sub(1, std::memory_order_acq_rel); }

		// Create the library once.  One MTL4::Compiler per device (concurrent
		// compilers corrupt the heap on older macOS).  `ensure_library` waits for an in-flight async compile, so the
		// synchronous preload path remains correct after a draw submitted the same
		// program.  `ensure_library_sync` is the body used by build_pipeline_sync.
		bool ensure_library(MTL4::Compiler* compiler) const;
		bool ensure_library_sync(MTL4::Compiler* compiler) const;

		// Free the generated MSL text once the library exists; spv is kept so a
		// resubmit regenerates it.  No-op unless the slot is ready, and while
		// diagnostics level 5 (which dumps the text) is on.
		void drop_msl_source() const;

		// The MSL to compile: the retained text if it is still held, else text
		// regenerated from the SPIR-V.  Returned by value so a compile never
		// reads the member while another thread drops or rebuilds it.
		std::string msl_for_compile() const;

	private:
		// The stage body.  Runs under m_translation_mutex, once per program.
		virtual bool translate_impl() = 0;

		// Mutable: build_pipeline receives the program by const reference
		// and the library is created there.  Several
		// preload workers reach one program through different pipelines, so the
		// creation must happen once; the slot's own mutex serializes
		// it and is not held across the compiler call.
		mutable std::shared_ptr<library_slot> m_library_slot = std::make_shared<library_slot>();
		mutable std::atomic<u32> m_job_refs{0};
		// 0 pending, 1 in progress, 2 done, 3 failed.  The published store is a
		// release, so the fields the translation wrote are visible to a reader
		// that observes 2.
		mutable std::atomic<u8> m_translation_state{0};
		mutable std::mutex m_translation_mutex;
	};

	// The vertex program also carries the constant relocation table that the
	// shared constant upload consumes.
	struct vertex_program : shader_program, rsx::VertexProgramBase
	{
		// The guest program the translation reads.  Held only until the worker
		// translates it, so the steady state carries the text and no input copy.
		mutable std::optional<RSXVertexProgram> pending;

		bool translate_impl() override;
	};

	struct fragment_program : shader_program
	{
		u32 id = 0;

		// The guest program the translation reads; see vertex_program::pending.
		mutable std::optional<RSXFragmentProgram> pending;

		bool translate_impl() override;

		// EXCISE-BEGIN fp-ucode-image
		// TODO(excise): level 5; the identity of the ucode image the program was
		// compiled from, and the bytes the draw fills the constant ring from.  The
		// draw hands `write_fragment_constants_to_buffer` the *live* RSX program,
		// so the literals it reads are the guest's current bytes at the offsets the
		// compile produced.  A differing hash is the guest rewriting the program
		// after it was compiled and a differing word is where; an identical image
		// means the offsets, not the data, are the question.
		u64 diagnostic_ucode_hash = 0;
		u32 diagnostic_ucode_offset = 0;
		u32 diagnostic_ucode_length = 0;
		u32 diagnostic_ucode_tail[16] = {};
		// EXCISE-END fp-ucode-image
	};

	// The linked object: one MTL::RenderPipelineState.  The two shader_program
	// objects own their libraries, so the pipeline does not.
	struct pipeline
	{
		MTL::RenderPipelineState* state = nullptr;

		pipeline() = default;
		~pipeline();
		pipeline(const pipeline&) = delete;
		pipeline& operator=(const pipeline&) = delete;
	};

	class pipeline_jobs;

	// The extra argument the shared cache forwards to build_pipeline.  The header
	// comment names it ExtraData; the tree passes it
	// as the trailing Args... of get_graphics_pipeline.
	struct shader_context
	{
		MTL4::Compiler* compiler = nullptr;

		// The MTL4 driver pipeline cache lookup, null on a cold start.  The
		// serializer records every pipeline the compiler builds, so the object is
		// absent when the archive is absent.
		MTL4::CompilerTaskOptions* options = nullptr;

		pipeline_jobs* jobs = nullptr;

		std::string vertex_entry;
		std::string fragment_entry;

		// False during preload: only the loader drains.  The draw path leaves it
		// true so a miss submits and then drains at the next begin()/end().
		bool drain_on_submit = true;

		// The device-loss observer flag.  A lost device never submits new work.
		const std::atomic<bool>* device_lost = nullptr;
	};

	// The Metal-side registry of asynchronous shader jobs.  It owns the two
	// compiler stages and the pipeline callback; completion handlers only retain
	// the delivered object and publish a phase.  Submission and publication are
	// serialized by one mutex, while callbacks run after the mutex is released.
	class pipeline_jobs
	{
	public:
		pipeline_jobs();
		~pipeline_jobs();

		// Grow the compile pool to the device's concurrency.  Called once
		// from on_init, after the device exists; the pool never shrinks.
		void set_worker_count(u32 count);

		bool submit(const vertex_program& vertex,
			const fragment_program& fragment,
			const pipeline_properties& properties,
			const shader_context& context,
			std::function<pipeline* (std::unique_ptr<pipeline>&)> callback);

		void advance();
		bool wait_for_idle(std::chrono::milliseconds timeout,
			const std::function<void(u32, u32)>& progress,
			const std::function<bool()>& stop = {});
		bool shutdown();

		// True when no job is queued or in flight.  A rotation may retire a
		// compiler only then, because a job holds the compiler it was submitted
		// to.
		bool idle() const;

		// Pipelines published so far.  The rotation threshold counts them, so a
		// session that compiles slowly still rotates on the time bound.
		u32 published_total() const;

		// Queue one compiler call on the link pool and return immediately.  The
		// interpreter uses this so a first-use miss never blocks the RSX thread
		// The queue is the only ordering between interpreter links and
		// real-pipeline links; the pool's workers call the compiler directly, which
		// relies on the device's concurrent-compilation support.
		bool enqueue_compile(std::function<void()>&& compile);
		bool permanently_failed(u32 vertex_id, u32 fragment_id,
			const pipeline_properties& properties) const;

	private:
		struct key
		{
			u32 vertex_id = 0;
			u32 fragment_id = 0;
			pipeline_properties properties;

			bool operator==(const key& other) const
			{
				return vertex_id == other.vertex_id && fragment_id == other.fragment_id &&
					properties == other.properties;
			}
		};

		struct key_equal
		{
			bool operator()(const key& a, const key& b) const { return a == b; }
		};

		struct key_hash
		{
			// The field-wise mix the Vulkan backend uses (not fnv over the struct
			// bytes): a whole-struct hash smears the enum padding and the bool holes
			// into the key, so two otherwise-identical pipelines compiled from
			// different stack garbage occupy one slot twice.  Every field the
			// descriptor builds from is mixed explicitly; the mixes order matches
			// operator== verbatim, so hash implies equality-capable lookup.
			using base = unsigned long long;

			usz operator()(const key& value) const
			{
				const auto& props = value.properties;

				using seed_t = std::conditional_t<(sizeof(void*) == 8), base, unsigned>;
				seed_t hash = 0xcbf29ce484222325ull;
				const auto mix = [&hash](seed_t part) { hash = (hash ^ part) * 0x100000001b3ull; };

				mix(value.vertex_id);
				mix(value.fragment_id);
				mix(static_cast<seed_t>(props.color_format));
				mix(static_cast<seed_t>(props.attachment_count));
				mix(static_cast<seed_t>(props.sample_count));
				mix(props.alpha_to_coverage ? 1ull : 0ull);
				mix(props.alpha_to_one ? 1ull : 0ull);
				mix(props.raster_enabled ? 1ull : 0ull);
				// The same canonical blend key the PSO equality uses, so a
				// dead factor cannot produce a second identical pipeline.
				const blend_key blend = make_blend_key(props.blend);
				mix(static_cast<seed_t>(blend.enable_mask));
				mix(static_cast<seed_t>(blend.source_rgb));
				mix(static_cast<seed_t>(blend.source_a));
				mix(static_cast<seed_t>(blend.destination_rgb));
				mix(static_cast<seed_t>(blend.destination_a));
				mix(static_cast<seed_t>(blend.equation_rgb));
				mix(static_cast<seed_t>(blend.equation_a));
				mix(blend.logic_op_enabled ? 1ull : 0ull);

				for (const auto& mask : props.write_mask)
				{
					mix(static_cast<seed_t>(mask));
				}

				mix(static_cast<seed_t>(props.input_primitive_topology));
				return static_cast<usz>(hash);
			}
		};

		enum class job_phase : u8
		{
			libraries,
			link,
			link_ready,
			link_failed,
			abandoned
		};

		struct job
		{
			job() = default;
			job(const job&) = delete;
			job& operator=(const job&) = delete;
			job(job&&) = delete;
			job& operator=(job&&) = delete;

			~job()
			{
				if (vertex)
				{
					vertex->release_job_ref();
				}

				if (fragment)
				{
					fragment->release_job_ref();
				}
			}

			key id;
			const vertex_program* vertex = nullptr;
			const fragment_program* fragment = nullptr;
			shader_context context;
			std::function<pipeline* (std::unique_ptr<pipeline>&)> callback;
			std::atomic<job_phase> phase{job_phase::libraries};
			MTL::RenderPipelineState* state = nullptr;
			char error[256]{};
			u8 attempts = 0;
			std::chrono::steady_clock::time_point retry_at{};
			// Which stages already have a translation-plus-library task queued, so
			// the next clause does not queue the same stage again.
			bool library_queued[2] = {};

			void finish_link(MTL::RenderPipelineState* value, NS::Error* error_object);
		};

		bool submit_library(const shader_program& program, MTL4::Compiler* compiler);
		bool submit_link(const std::shared_ptr<job>& work);
		bool enqueue_link(std::function<void()>&& compile);
		void link_worker_main();
		void stop_link_worker();
		void abandon_locked();

		mutable std::mutex m_mutex;
		std::condition_variable m_condition;
		std::unordered_map<key, std::shared_ptr<job>, key_hash, key_equal> m_jobs;
		// Link workers publish completed jobs here, so advance() drains the
		// completed set instead of walking every in-flight job.  Guarded by
		// m_mutex; the RSX thread swaps it at the top of advance().
		std::vector<std::shared_ptr<job>> m_ready;
		std::unordered_map<key, u8, key_hash, key_equal> m_failures;

		// The number of jobs in m_jobs, mirrored outside the lock.  advance()
		// runs once per clause and is almost always empty, so it reads this before
		// taking the mutex and walking the registry.  Only the RSX thread adds or
		// removes jobs, so the value is exact; a stale non-zero reading costs one
		// walk, and a stale zero delays a new job to the next clause, exactly as a
		// submit racing the old unconditional walk did.
		std::atomic<u32> m_attention{0};
		bool m_accepting = true;
		bool m_shutting_down = false;
		bool m_abandoned = false;
		u32 m_submitted = 0;
		u32 m_published = 0;
		const std::atomic<bool>* m_lost_flag = nullptr;

		// Metal 4's completion-handler render-pipeline path is not usable when a
		// pipeline data set serializer is attached: even one task crashes the
		// driver in MTLHashKey.  The synchronous call is safe, so links run on a
		// worker pool.  The RSX thread never waits for a compile, and the queue
		// serializes distribution without a second mutex.  The pool is
		// sized by the device's concurrent-compilation limit.
		std::mutex m_link_mutex;
		std::condition_variable m_link_condition;
		std::deque<std::function<void()>> m_link_queue;
		bool m_link_stop = false;
		// A draw waiting on a link raises the workers to user-initiated for
		// the duration of the wait; an idle pool stays at utility.
		std::atomic<bool> m_link_priority{false};
		std::vector<std::thread> m_link_workers;
	};

	// The program_state_cache backend traits for Metal.  It mirrors the other
	// backends' traits in role, not in structure.
	struct MTLTraits
	{
		using vertex_program_type = vertex_program;
		using fragment_program_type = fragment_program;
		using pipeline_type = pipeline;
		using pipeline_storage_type = std::unique_ptr<pipeline_type>;
		using pipeline_properties = mtl::pipeline_properties;
		using ExtraData = shader_context;
		// RSX ucode -> GLSL -> glslang -> SPIR-V -> SPIRV-Cross -> MSL.  The
		// library is not built here: the device is not available to the cache.
		static void recompile_fragment_program(const RSXFragmentProgram& program, fragment_program_type& data, usz id);
		static void recompile_vertex_program(const RSXVertexProgram& program, vertex_program_type& data, usz id);

		// Mask the write mask by the fragment program's live colour outputs, so an
		// unwritten attachment cannot be written.
		static void validate_pipeline_properties(const vertex_program_type& vertex, const fragment_program_type& fragment, pipeline_properties& properties);

		// Assemble the MTL4::RenderPipelineDescriptor and link it.  The
		// `compile_async` flag and the callback match the shared cache contract
		//
		static pipeline_type* build_pipeline(
			const vertex_program_type& vertex,
			const fragment_program_type& fragment,
			const pipeline_properties& properties,
			bool compile_async,
			std::function<pipeline_type*(pipeline_storage_type&)> callback,
			const ExtraData& extra);

		// The synchronous body.  It is kept for the preload and for a null
		// registry, so the async dispatcher has one fallback that is already tested.
		static pipeline_type* build_pipeline_sync(
			const vertex_program_type& vertex,
			const fragment_program_type& fragment,
			const pipeline_properties& properties,
			std::function<pipeline_type*(pipeline_storage_type&)> callback,
			const ExtraData& extra);
	};

	class program_cache : public program_state_cache<MTLTraits>
	{
	public:
		explicit program_cache(decompiler_callback_t callback)
		{
			notify_pipeline_compiled = callback;
		}

		// The disk payload contract, the vk::program_cache surface
		// The shared set calls these.
		u64 get_hash(const mtl::pipeline_properties& props)
		{
			return rpcs3::hash_struct<mtl::pipeline_properties>(props);
		}

		u64 get_hash(const RSXVertexProgram& prog)
		{
			return program_hash_util::vertex_program_utils::get_vertex_program_ucode_hash(prog);
		}

		u64 get_hash(const RSXFragmentProgram& prog)
		{
			return program_hash_util::fragment_program_utils::get_fragment_program_ucode_hash(prog);
		}

		void set_preload_jobs(pipeline_jobs* jobs)
		{
			m_preload_jobs = jobs;
		}

		// The loader calls this after every cache entry has been submitted.  It is
		// the only drain owner during preload, so cache writes stay single-writer.
		void preload_wait(rsx::shader_loading_dialog_native* dlg);

		template <typename... Args>
		void add_pipeline_entry(RSXVertexProgram& vp, RSXFragmentProgram& fp, mtl::pipeline_properties& props, Args&& ...args)
		{
			get_graphics_pipeline(nullptr, vp, fp, props, true, false, std::forward<Args>(args)...);
		}

		pipeline_jobs* m_preload_jobs = nullptr;

		// Whether the last lookup found no usable pipeline, which is the compile the
		// user is about to wait on.  The shared set owns the flag and the Metal draw
		// path reads it here, as the Vulkan cache does
		//
		bool check_cache_missed() const
		{
			return m_cache_miss_flag;
		}

		void preload_programs(rsx::program_cache_hint_t* cache_hint, const RSXVertexProgram& vp, const RSXFragmentProgram& fp)
		{
			search_vertex_program(cache_hint, vp);
			search_fragment_program(cache_hint, fp);
		}
	};

	// The shared on-disk pipeline set.  The payload is the pipeline
	// key itself: the MSL, the library and the state object are rebuilt from it,
	// so the set survives a Metal toolchain change.  The class string keeps the
	// Metal entries out of the Vulkan and OpenGL directories.
	using shader_cache = rsx::shaders_cache<mtl::pipeline_properties, program_cache>;
}

#endif // RSX_ENABLE_METAL4
