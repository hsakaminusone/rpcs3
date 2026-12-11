// metal-cpp is reached before the renderer header here: that header pulls in
// `using namespace gcm`, which makes Objective-C's `Method` ambiguous in a TU
// that reaches metal-cpp afterwards.
#include "MTLDevice.h"

#include "MTLGSRender.h"

#include "MTLFlushQueue.h"
#include "MTLFrameResources.h"

#ifdef RSX_ENABLE_METAL4

#include "MTLArgumentBinds.h"
#include "MTLBlit.h"
#include "MTLCommandRecorder.h"
#include "MTLConstants.h"
#include "MTLDrawState.h"
#include "MTLEncoderState.h"
#include "MTLFill.h"
#include "MTLFormats.h"
#include "MTLFramebuffer.h"
#include "MTLPassScheduler.h"
#include "MTLPipelineCacheFiles.h"
#include "MTLPresent.h"
#include "MTLPresenter.h"
#include "MTLProgramPipeline.h"
#include "MTLResourceManager.h"
#include "MTLSamplerState.h"
#include "MTLShader.h"
#include "MTLShaderInterpreter.h"
#include "MTLStats.h"
#include "MTLSurfaceCache.h"
#include "MTLSurfaceState.h"
#include "MTLTextureCache.h"
#include "MTLZCULL.h"

#include "Emu/cache_utils.hpp"
#include "Utilities/File.h"

#include "Emu/Memory/vm.h"
#include "Emu/Memory/vm_locking.h"
#include "util/fixed_typemap.hpp"
#include "Emu/system_config.h"
#include "Emu/RSX/Common/BufferUtils.h"
#include "Emu/RSX/Common/TextureUtils.h"
#include "Emu/RSX/Common/io_buffer.h"
#include "Emu/RSX/Core/RSXDrawCommands.h"
#include "Emu/RSX/Core/RSXProducerOrigin.h"
#include "Emu/RSX/Core/RSXRendererFactory.h"
#include "Emu/RSX/NV47/HW/context_accessors.define.h"
#include "Emu/RSX/GSFrameBase.h"
#include "Emu/RSX/Overlays/Shaders/shader_loading_dialog_native.h"
#include "Emu/RSX/Overlays/overlay_compile_notification.h"
#include "Emu/RSX/Overlays/overlay_debug_overlay.h"
#include "Emu/RSX/Program/program_util.h"
#include "Emu/RSX/Program/SPIRVCommon.h"
#include "Emu/RSX/RSXThread.h"
#include "Emu/RSX/RSXOffload.h"
#include "Emu/RSX/rsx_methods.h"
#include "Emu/RSX/Utils/rsx_utils.h"
#include "util/asm.hpp"
#include "util/video_provider.h"
#include "util/logs.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <list>
#include <mutex>
#include <string>
#include <thread>
#include <tuple>
#include <unordered_map>
#include <vector>

// The two media-capture triggers are owned by the Qt side and the shared report
// path.
extern atomic_t<bool> g_user_asked_for_screenshot;
extern atomic_t<recording_mode> g_recording_mode;

namespace mtl
{
	// The capture unit owns the tape and the window; the renderer calls them by
	// their unqualified names, so the ring has one implementation and the draw
	// path and the flip address the same buffers.

	namespace
	{
		// Erase the surfaces the dropped commits wrote.  Falls back to the whole
		// address space when a dropped commit's record is gone, which is the safe
		// answer for a write path the tracker missed.
		void invalidate_dropped_commit_writes(command_recorder& recorder, surface_cache& cache)
		{
			const auto ranges = recorder.take_hang_invalidations();

			if (!ranges)
			{
				cache.invalidate_range(utils::address_range32::start_end(0, 0xFFFFFFFFu));
				return;
			}

			for (const utils::address_range32& range : *ranges)
			{
				cache.invalidate_range(range);
			}
		}

		// A pipeline list belongs to one layout version, and the folder of an
		// older version is never read again.  Remove those before the load walks
		// the directory, so a version bump reclaims the space it superseded.
		void prune_pipeline_lists()
		{
			if (g_cfg.video.disable_on_disk_shader_cache)
			{
				return;
			}

			const std::string cache_root = rpcs3::cache::get_ppu_cache();

			if (cache_root.empty())
			{
				return;
			}

			const std::string directory = cache_root + "shaders_cache/pipelines/metal";
			const std::string keep = fmt::format("v%u", MTL_PIPELINE_LIST_VERSION);

			prune_pipeline_list_folders(directory, keep);
		}


	}

	MTLGSRender::MTLGSRender(rsx::context* ctx, rsx::display_output* display) noexcept
		: render_backend(ctx, display)
	{
		// The guest shaders are compiled from GLSL, so the glslang context belongs
		// to the renderer instance and comes up before the first one is compiled
		// Without it every shader parses against zero limits.
		spirv::initialize_compiler_context();

		// bind_context returns early for the initial context, so the backend binds
		// it explicitly.
		on_bind_context(m_ctx);
	}

	// Out of line so the unique_ptr teardown sees the complete types
	//.
	MTLGSRender::~MTLGSRender()
	{
		// The cached present views are owned here, not by the resource
		// manager, so they are handed to its timeline on the way out.  A closed
		// command buffer may still name one; a culled view would otherwise die
		// with the renderer while the GPU reads it.
		for (auto& views : m_flip_views)
		{
			for (present_view& entry : views)
			{
				if (!entry.view)
				{
					continue;
				}

				if (m_frame_resources)
				{
					m_frame_resources->resources.defer_release(entry.view);
				}
				else
				{
					entry.view->release();
				}
			}

			views.clear();
		}

		spirv::finalize_compiler_context();
	}

	bool MTLGSRender::on_init()
	{

		if (g_abandoned_worker.load(std::memory_order_acquire))
		{
			// A previous session's link worker could not be stopped and still owns
			// a compiler.  Creating a second one beside it is undefined on this
			// driver, so the backend refuses to start.  The core turns the
			// false return into a stopped RSX thread and a UI-visible error instead
			// of terminating the process.
			rsx_log.error("Metal 4 cannot start after an abandoned shader worker; restart RPCS3");
			return false;
		}

		m_device = device::create();
		if (!m_device)
		{
			rsx_log.error("Metal 4: no device is available");
			return false;
		}

		// The DMA offloader can fault into a page this renderer protected,
		// and its fault is serviced by the RSX thread.  The manager is shared with
		// the other backends; VK registers it for the same reason.
		g_fxo->need<rsx::dma_manager>();

		// The 16-bool backend contract.
		m_device->fill_backend_config(m_config);

		// Which side writes the guest label decides whether an acquire can park
		// the FIFO reader on a GPU wait.
		rsx_log.notice("Metal 4: guest labels are written by the %s",
			m_config.supports_host_gpu_labels ? "GPU (host label synchronization)" : "CPU (host store)");

		// The resource layer and the recorder come up with the device, because the
		// guest window joins the persistent residency set and the ring is sized once
		//
		m_frame_resources = std::make_unique<frame_resources>();
		m_frame_resources->vertex_cache.set_full_range_hash(m_config.supports_full_range_vertex_fingerprint);
		m_flush_queue = std::make_unique<flush_queue>();
		// Published only once the caches the guest fault path needs exist.
		m_frame_published.store(m_frame_resources.get(), std::memory_order_release);
		m_frame_resources->resources.init(*m_device, active_frame_slot_count());

		// Window: a guest range mapped after the window import gets a fresh
		// no-copy import.  The guest's mapping thread only queues the range.
		mtl::set_guest_mapping_owner(&m_frame_resources->resources);
		RSX(m_ctx)->set_guest_memory_mapped_handler([](u32 address, u32 size)
		{
			mtl::note_guest_mapping_range(address, size);
		});
		m_frame_resources->textures.set_bc_texture_support(m_frame_resources->resources.supports_bc_texture_compression());
		m_frame_resources->textures.set_memory_tier_multiplier(m_device->memory_tier_multiplier());
		if (!m_frame_resources->recorder.init(*m_device, m_frame_resources->resources))
		{
			rsx_log.error("Metal 4: the frame command recorder could not be initialized");
			return false;
		}


		m_frame_resources->fill.init(*m_device, m_frame_resources->resources);
		m_frame_resources->blit.init(*m_device, m_frame_resources->resources);
		m_frame_resources->constants.init(m_frame_resources->resources, frame_slot_count);
		m_frame_resources->depth_cache.init(m_device->dev());
		m_frame_resources->samplers.init(m_device->dev(), &m_frame_resources->resources);

		// The device reports how many compilations it can run at once.  The
		// user's Shader Compiler Threads setting overrides it when non-zero, which
		// is the same contract VK and GL use.  setShouldMaximizeConcurrentCompilation
		// is already set in device::create().
		{
			const u32 device_tasks = static_cast<u32>(m_device->dev()->maximumConcurrentCompilationTaskCount());
			const u32 configured = g_cfg.video.shader_compiler_threads_count.get();
			u32 workers = configured ? configured : device_tasks;

			// On a machine with at most two performance cores the device's
			// recommendation describes the E-cores too; two link workers already
			// saturate the fast ones.  An explicit user setting still wins.
			if (!configured)
			{
				if (const u32 p_cores = device::performance_core_count(); p_cores && p_cores <= 2)
				{
					workers = std::min(workers, 2u);
				}
			}

			m_frame_resources->jobs.set_worker_count(workers);
		}

		// Every transfer route (the 2D engine here, and the cache's own subresource
		// copies) uses this one blitter and its pipeline cache.
		m_frame_resources->textures.set_blitter(&m_frame_resources->blit, &m_frame_resources->constants);

		// The surface store scales an inheritance through the same engine when its
		// formats or sizes differ.
		m_frame_resources->scaled_copy.bind(&m_frame_resources->blit, &m_frame_resources->constants);
		m_frame_resources->recorder.set_blitter(&m_frame_resources->scaled_copy);

		// The occlusion counters, and every pass carries their buffer
		//.  occlusion_queries() hands them to the thread.
		m_frame_resources->zcull_control.init(*m_device, m_frame_resources->resources, m_frame_resources->recorder);
		m_frame_resources->attachments.set_visibility_buffer(m_frame_resources->zcull_control.visibility_buffer(0));

		// A frame without a native view is legal: the presenter stays invalid and
		// the frame runs without a present.
		if (GSFrameBase* frame = m_frame)
		{
			// The layer's queue is always the present queue.  The drawable
			// wait then never sits in front of an RSX commit, whether the composition
			// is encoded inline on the RSX thread or by the present thread; the two
			// timelines are ordered by the request's wait and by the external release
			// fence.  `present_queue()` falls back to the RSX queue when the
			// device has no second queue, so this is safe in every configuration.
			MTL4::CommandQueue* const present_queue = m_device->present_queue();
			m_frame_resources->present.init(*m_device, frame->handle(), present_queue);
		}

		// The output tier compiles its passes once, with the device.
		if (!m_frame_resources->output.init(*m_device, m_frame_resources->resources))
		{
			rsx_log.error("Metal 4: the output pass could not be initialized");
			return false;
		}

		// The present thread's own recorder, heap and output tier.  The
		// composition of a drawable is encoded into this ring, on the same queue,
		// so the RSX thread's slot is never touched by the present side.
		m_present_resources = std::make_unique<present_resources>();
		// The present side's arena and residency live on the present queue
		// in every configuration, so a drawable wait there cannot stall an RSX
		// commit.  The recorder below is used by the present thread, which runs
		// every composition.
		MTL4::CommandQueue* const present_queue = m_device->present_queue();
		// The present profile: 8 MB blocks for overlays and flip snapshots
		// instead of a second copy of the draw path's 32/128 MB arena.
		m_present_resources->resources.init(*m_device, active_frame_slot_count(), present_queue, true);

		if (!m_present_resources->recorder.init(*m_device, m_present_resources->resources, present_queue))
		{
			rsx_log.error("Metal 4: the present command recorder could not be initialized");
			return false;
		}


		// The composition samples the RSX surfaces, which live in the RSX
		// arena.  The present queue therefore needs that residency set too, or a
		// commit that reads a surface can find its heap evicted.  This holds for the
		// inline composition as well as the present thread.
		m_frame_resources->resources.attach_residency(m_device->present_queue());

		// Metal exposes no query for the sets a queue carries, so the
		// manager tracks its own attachment.  Assert the attach above actually ran
		// on the queue the presenter uses; a present commit that samples a surface
		// whose heap is not resident faults in silence.
		ensure(m_frame_resources->resources.residency_attached_to(m_device->present_queue()));

		// The present side stages overlays only: give its heap the small
		// profile instead of wiring a second copy of the draw rings.
		m_present_resources->constants.init(m_present_resources->resources, frame_slot_count, true);

		if (!m_present_resources->output.init(*m_device, m_present_resources->resources))
		{
			rsx_log.error("Metal 4: the present output pass could not be initialized");
			return false;
		}

		// The composition always runs on the present thread, which encodes
		// on the present queue.  It starts after the ring above exists.
		{
			// The launch-retainer constructor creates the named thread in the
			// stand-by state; the default constructor starts it at once and the
			// assignment below would then assert.  The context's renderer must be
			// set before the thread runs.
			m_present_thread = std::make_unique<named_thread<present_thread_context>>(stx::launch_retainer{});
			m_present_thread->renderer = this;
			*m_present_thread = thread_state::created;
		}

		// The pipeline list is keyed on its own layout version, and a folder
		// for an older layout is never read again.  Remove those now; they are
		// whole pipeline sets, not a handful of files.
		prune_pipeline_lists();

		// A warm start: the pipeline set of a previous run is rebuilt here, off the
		// draw path, so a draw never waits for a link.  The list is
		// versioned by its own layout, not by the generated-code key: it holds guest
		// pipeline descriptions, and a fast-math or invariance change must not throw
		// it away.  The load reports its progress through the same overlay
		// dialog as the other backends; a run with no
		// overlay manager hides the frame instead, because the load draws nothing of
		// its own.
		m_frame_resources->shaders = std::make_unique<shader_cache>(m_frame_resources->programs, "metal",
			fmt::format("v%u", mtl::MTL_PIPELINE_LIST_VERSION));
		const shader_context context{ m_device->compiler(), m_device->pipeline_task_options(),
			&m_frame_resources->jobs, msl_entry_point, msl_entry_point, false, &m_device->lost_flag() };
		m_frame_resources->programs.set_preload_jobs(&m_frame_resources->jobs);
		m_frame_resources->interpreter.init(m_device->compiler(), m_device->pipeline_task_options(),
			&m_frame_resources->jobs, &m_device->lost_flag());

		if (!RSX(m_ctx)->overlay_manager())
		{
			GSFrameBase* frame = m_frame;

			if (frame)
			{
				frame->hide();
			}

			m_frame_resources->shaders->load(nullptr, context);

			if (frame)
			{
				frame->show();
			}
		}
		else
		{
			rsx::shader_loading_dialog_native dlg(RSX(m_ctx));
			m_frame_resources->shaders->load(&dlg, context);
		}

		create_frame_context();

		// The caches were built without a context; bind this one now.  bind_context
		// skips the initial context, so the explicit call is the only one.
		on_bind_context(m_ctx);


		return true;
	}

	void MTLGSRender::on_shutdown()
	{
		// The guest fault path's handle is withdrawn before anything it can
		// reach is released, so a late fault fails cleanly instead of racing the
		// teardown of the caches behind it.
		m_frame_published.store(nullptr, std::memory_order_release);

		// The present thread stops first, because every teardown path below --
		// including the ones that leak the backend on a device loss -- leaves the
		// rings and the layer's residency set behind it.
		present_drain();

		// The tables are printed one last time, because a bounded run ends in a
		// signal and its periodic report is the only other chance to see them.

		if (m_frame_resources)
		{
			const bool device_lost = m_device && m_device->lost_flag().load(std::memory_order_acquire);

			// One teardown, one budget.  A lost device is drained as well --
			// its completion handlers still run -- and leaked only when a ring really
			// is still in flight.  Leaking every time the device is lost is what made
			// a restart cost hundreds of MB.
			auto leak_backend = [this](const char* reason)
			{
				rsx_log.error("Metal 4: %s; leaking the GPU objects rather than freeing memory the queue may still read", reason);
				release_cpu_state_on_loss();
				rsx::mm_flush();
				m_present_resources.release();
				m_frame_resources.release();
				m_device.release();
				destroy_frame_context();
			};

			const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
			auto budget = [&]() -> u32
			{
				const auto left = std::chrono::duration_cast<std::chrono::seconds>(
					deadline - std::chrono::steady_clock::now()).count();
				return static_cast<u32>(std::max<s64>(left, 1));
			};

			// The compiler is the first owner that can outlive the renderer.  A
			// timeout here leaves the frame resources and the device alive; the
			// completion handler may still hold a program address.
			if (!m_frame_resources->jobs.shutdown())
			{

				// The present ring is independent of the shader registry, so it
				// can still be drained here.  Leaving it open alongside the leaked
				// device would keep its completion event and buffers alive too.
				if (m_present_resources)
				{
					m_present_resources->recorder.shutdown(budget());
				}

				leak_backend("shader jobs did not drain");
				return;
			}

			if (device_lost)
			{
				// A removed device has no compiler, so the archive cannot be written,
				// but its rings and heaps are still releasable once the completion
				// handlers have run.
				rsx_log.error("Metal: device removed; draining its completion handlers before releasing it");
			}

			// The ring drains first: a frame that is still in flight refers to the
			// drawable's residency set, so dropping the layer's set before the drain
			// can fault the GPU and lose the very commit feedback the drain waits for.
			// The present ring drains before the layer's residency set is
			// dropped, for the same reason as the frame ring below.
			if (m_present_resources && !m_present_resources->recorder.shutdown(budget()))
			{
				leak_backend("present work still in flight at shutdown");
				return;
			}

			// The present ring drained, so the RSX side must stop reading its
			// timeline before the recorder releases the event.
			m_frame_resources->resources.clear_external_tickets();

			if (!m_frame_resources->recorder.shutdown(budget()))
			{
				// The drain failed, so the recorder's allocators, buffers and
				// every ring they read may still run.  Freeing any of it is
				// undefined; leak the backend instead.
				leak_backend("GPU work still in flight at shutdown");
				return;
			}
			// The GPU has drained at this point, so the interpreter's pipeline
			// states and libraries can go with the frame resources.
			m_frame_resources->interpreter.shutdown();
			m_frame_resources->present.shutdown();
			m_frame_resources->output.shutdown();

			// A failed on_init can leave the present ring absent.
			if (m_present_resources)
			{
				m_present_resources->output.shutdown();
				m_present_resources->constants.shutdown();
				// The present ring's heaps and its persistent residency set are
				// attached to the queue, so they have to go too, not just the output
				// tier and the constants.
				m_present_resources->resources.shutdown();
				m_present_resources.reset();
			}

			// The persistent present scratch is owned by the renderer, not the
			// resource manager, so it returns to the deferred list before the heaps
			// go.
			for (MTL::Texture*& average : m_present_resolve)
			{
				if (average)
				{
					m_frame_resources->resources.defer_release(average);
					average = nullptr;
				}
			}

			m_frame_resources->zcull_control.shutdown();
			m_frame_resources->textures.destroy();
			m_frame_resources->samplers.shutdown();
			m_frame_resources->depth_cache.shutdown();
			m_frame_resources->constants.shutdown();
			m_frame_resources->blit.shutdown();
			m_frame_resources->fill.shutdown();
			// The mapping hook must not outlive the layer it reaches.
			rsx::thread* thread = RSX(m_ctx);

			if (thread)
			{
				thread->set_guest_memory_mapped_handler({});
			}

			mtl::set_guest_mapping_owner(nullptr);
			m_frame_resources->resources.shutdown();
			m_frame_resources.reset();
		}

		if (m_device && !m_device->lost_flag().load(std::memory_order_acquire))
		{
			// The compiled pipelines are written last, when no new one can join
			// A removed device has no compiler left to read them.
			m_device->flush_pipeline_archive();
		}

		m_device.reset();
		destroy_frame_context();

		// The deferred mprotect requests must land before the renderer is
		// replaced, or the guest keeps faulting on pages no backend owns.
		rsx::mm_flush();
	}


bool MTLGSRender::queue_recovery_exhausted()
	{
		if (!m_queue_recovery_budget.note(std::chrono::steady_clock::now()))
		{
			return false;
		}

		rsx_log.error("Metal 4: GPU faulted %u times in %u s; stopping",
			m_queue_recovery_budget.count(), 10u);

		// The same loss path as a removed device: latch through the recorder,
		// which publishes the shared device loss flag, then CPU teardown.
		if (m_frame_resources)
		{
			m_frame_resources->recorder.declare_device_lost("queue recovery budget exhausted");
		}

		release_cpu_state_on_loss();
		rsx::mm_flush();
		return true;
	}

	void MTLGSRender::recover_gpu_queue()
	{
		if (queue_recovery_exhausted())
		{
			return;
		}

		MTL4::CommandQueue* const old_queue = m_device->queue();
		MTL4::CommandQueue* const queue = m_device->recreate_queue(false);

		if (!queue)
		{
			// The device could not create a queue at all, so the loss path has
			// already latched and this is teardown, not recovery.
			release_cpu_state_on_loss();
			rsx::mm_flush();
			return;
		}

		rsx_log.error("Metal 4: the RSX queue stopped accepting submissions; rebuilt it (old %p, new %p)",
			static_cast<void*>(old_queue), static_cast<void*>(queue));

		frame_resources& frame = *m_frame_resources;

		// The residency set carries every heap the frame suballocates, so it has to
		// move with the queue or each new allocation faults on first use.
		frame.resources.replace_residency_queue(old_queue, queue);

		// The dropped commit's writes are gone, and a surface it half-wrote would
		// otherwise be read as complete.  Erase only the ranges the dropped
		// commits wrote; surfaces from completed commits keep their contents.
		// This runs before adopt_queue, which clears the tracking.
		invalidate_dropped_commit_writes(frame.recorder, frame.cache);

		// Drops the encoders and command buffers the dead queue will never run.
		frame.recorder.adopt_queue(queue);

		// When the present queue fell back to the RSX queue, the replacement
		// is the present queue too.  The presenter, the present ring and the
		// present manager's own residency set all name the old object, so they
		// move with it or the next flip commits to a dead queue.  The present
		// thread owns its recorder and the presenter, so the adoption is
		// handed over and happens there, never from this thread.
		if (m_device->present_queue() == queue && m_present_resources)
		{
			hand_over_present_queue(queue);
		}

		frame.attachments.reset();

		// The frame was never opened on the new queue, and the present side may hold
		// a snapshot of the dropped frame.
		m_frame_open = false;
	}

	void MTLGSRender::recover_present_queue()
	{
		MTL4::CommandQueue* const old_queue = m_device->present_queue();

		if (old_queue == m_device->queue())
		{
			// The present queue fell back to the RSX queue, so one failure takes
			// both aliases.  Rebuilding only the present side would leave the RSX
			// thread committing to the dead queue.
			recover_gpu_queue();
			return;
		}

		if (queue_recovery_exhausted())
		{
			return;
		}

		MTL4::CommandQueue* const queue = m_device->recreate_queue(true);

		if (!queue || !m_present_resources)
		{
			return;
		}

		rsx_log.error("Metal 4: the present queue stopped accepting submissions; rebuilt it (old %p, new %p)",
			static_cast<void*>(old_queue), static_cast<void*>(queue));

		// The present thread owns its recorder and the presenter, so their
		// adoption is handed over to it; this thread only stores the queue.
		hand_over_present_queue(queue);

		// The RSX manager's persistent set is attached to the present queue
		// as well (the composition samples the RSX surfaces), so it has to move
		// too, not only the present manager's own set.
		m_frame_resources->resources.replace_residency_queue(old_queue, queue);
	}

	// Hand a rebuilt present queue to the thread that owns the present
	// recorder.  One slot is enough because a handover only happens after a
	// queue was replaced.  If one is already pending, keep it: the present
	// thread has not adopted yet, and replacing it would discard a queue the
	// device already counts as current.  Say so out loud rather than leaking
	// the extra rebuild silently.
	void MTLGSRender::hand_over_present_queue(MTL4::CommandQueue* queue)
	{
		MTL4::CommandQueue* expected = nullptr;

		if (!m_present_resources->pending_queue.compare_exchange_strong(expected, queue, std::memory_order_acq_rel))
		{
			rsx_log.error("Metal 4: rebuilt present queue %p not handed over; queue %p is already pending adoption",
				static_cast<void*>(queue), static_cast<void*>(expected));
		}
	}

	void MTLGSRender::release_cpu_state_on_loss()
	{
		// This is the CPU-only teardown stage of the loss lifecycle.  The
		// transition is what lets every subsystem assert that no GPU call below
		// may use the device; the work itself is the same as before.
		if (m_device)
		{
			m_device->lifecycle().begin_drain();
		}

		// The guest pages a texture section locked are still write-protected on
		// the CPU.  The next guest write would fault into a renderer that no
		// longer knows the section, which takes the emulator down.  Unlock them
		// here; this releases the matching surface lock too.
		// A rebuilt queue waiting for the present thread must not be adopted
		// onto a device that is being torn down; the present thread would
		// commit to a queue whose device is losing its objects.
		if (m_present_resources)
		{
			m_present_resources->pending_queue.store(nullptr, std::memory_order_release);
		}

		if (m_frame_resources)
		{
			m_frame_resources->textures.unprotect_all_cpu();

			// The display-link thread takes drawables from the layer the leaked
			// renderer owned and would keep doing so after the renderer is
			// replaced.  Stop it without removing the residency set or detaching
			// the layer: the device is dead and those calls need a live queue.
			m_frame_resources->present.stop_acquire();
		}

		// A guest thread inside producer_wait spins until its request is marked
		// processed.  The queue is leaked with the renderer, so no local task will
		// ever do it; wake every waiter now and let the retried access find the
		// pages writable.
		if (m_flush_queue)
		{
			std::lock_guard lock(m_flush_queue->guard);

			for (flush_queue::request& request : m_flush_queue->pending)
			{
				request.processed.store(1);
				request.processed.notify_all();
			}
		}

		// The CPU state is released; the renderer is now replaceable.
		if (m_device)
		{
			m_device->lifecycle().note_replaced();
		}
	}

	void MTLGSRender::note_draw_dropped(const char* ring)
	{
		++m_draws_skipped;
		++m_ring_drops;
		mtl::stats::get().draws_skipped.fetch_add(1, std::memory_order_relaxed);
		mtl::stats::get().ring_drops.fetch_add(1, std::memory_order_relaxed);

		// A ring that cannot grow drops every draw until the frame ends, so one
		// line per frame names the first failure and the total stays in the
		// counter for the overlay.
		if (!m_ring_drop_reported)
		{
			m_ring_drop_reported = true;
			const u32 slot = m_frame_resources ? m_frame_resources->recorder.slot() : 0;
			rsx_log.error("Metal 4: %s ring exhausted on slot %u, draw dropped (%llu so far)",
				ring, slot, static_cast<unsigned long long>(m_ring_drops));
		}
	}

	void MTLGSRender::open_frame()
	{
		if (m_frame_open || !m_frame_resources)
		{
			return;
		}

		// A lost device never records again.  Without this, every draw
		// calls open_frame, which waits another timeout on the dead slot.
		if (m_frame_resources->recorder.device_lost())
		{
			return;
		}

		// The RSX recorder's feedback ring is drained here, on the thread that
		// owns it; the present recorder drains its own ring on the present
		// thread.  A failure is classified and latched before the fault below is
		// read, so a lost device stops the frame at its start and not mid-pass.
		// A present-queue loss reaches this thread through the shared device
		// loss flag, with no drain needed.
		m_frame_resources->recorder.drain_feedback();

		// Evicted samplers whose last recording commit has completed can go now.
		m_frame_resources->samplers.collect();

		// A GPU fault that the queue can survive is handled here, on the
		// thread that owns the queue and the surface cache, before any new work
		// is recorded.  A single hang kills one commit but leaves the queue
		// accepting work, so it is kept and the frame dropped; only the
		// escalated fault, where the queue now ignores every commit, rebuilds
		// the queue.
		const command_recorder::queue_fault rsx_fault = m_frame_resources->recorder.take_queue_fault();

		if (rsx_fault == command_recorder::queue_fault::hang)
		{
			rsx_log.error("Metal 4: keeping the RSX queue after a single hang; the frame is dropped");

			// The dropped commit's writes are gone, and a surface it
			// half-wrote would otherwise be read as complete.  Erase only
			// the ranges that commit wrote; surfaces completed earlier
			// keep the contents no other copy holds.
			invalidate_dropped_commit_writes(m_frame_resources->recorder, m_frame_resources->cache);
			m_frame_resources->attachments.reset();
			return;
		}

		if (rsx_fault == command_recorder::queue_fault::ignored)
		{
			recover_gpu_queue();

			if (m_frame_resources->recorder.device_lost())
			{
				return;
			}
		}

		if (rsx_fault == command_recorder::queue_fault::unsynchronised)
		{
			// The commit ran, but on data its cross-queue edge did not cover.
			invalidate_dropped_commit_writes(m_frame_resources->recorder, m_frame_resources->cache);
			invalidate_samplers();
		}

		if (m_present_resources)
		{
			const command_recorder::queue_fault present_fault = m_present_resources->recorder.take_queue_fault();

			if (present_fault == command_recorder::queue_fault::ignored)
			{
				// Compositions committed to the dead queue before the present
				// thread adopts the rebuilt one fail too, under the current
				// epoch.  Rebuilding again would discard the unadopted queue
				// and spend the recovery budget on one fault.
				if (!m_present_resources->pending_queue.load(std::memory_order_acquire))
				{
					recover_present_queue();
				}
			}
			else if (present_fault == command_recorder::queue_fault::hang)
			{
				rsx_log.error("Metal 4: keeping the present queue after a single hang; that composition is dropped");
			}

			// The present queue is the cross-queue waiter, so an abandoned wait
			// lands here most often.  Its consequence is one mis-composed
			// frame; log the count once per run.
			static bool present_unsynchronised_logged = false;

			if (!present_unsynchronised_logged && m_present_resources->recorder.take_unsynchronised_commits())
			{
				present_unsynchronised_logged = true;
				rsx_log.error("Metal 4: a present commit ran unsynchronised after an abandoned cross-queue wait");
			}
		}

		// The present side runs on its own queue, so the RSX queue must
		// not reach the resources the previous composition still reads.  Wait for
		// the last submitted present commit before any RSX commit of this frame;
		// the wait is GPU-side, so it never blocks the CPU, and it is already
		// satisfied in the steady state.
		if (m_present_resources)
		{
			const u64 present_value = m_present_gpu_value.load(std::memory_order_acquire);
			m_frame_resources->recorder.wait_for_event(
				m_present_resources->recorder.completion_event(),
				present_value);
		}

		// The ring's slot is only reusable after its previous frame has completed,
		// so begin_frame waits on the commit feedback before it resets the
		// allocator.  A timeout is device loss: recording stops and
		// the query gate never treats the abandoned work as done.
		const bool reported = m_frame_resources->recorder.begin_frame();

		if (!reported)
		{
			// The slot did not complete.  Recording stops; the core observes
			// the device loss through check_device_status().
			return;
		}

		// A new frame may grow the rings that the previous one exhausted.
		m_ring_drop_reported = false;

		const u32 slot = m_frame_resources->recorder.slot();
		m_frame_resources->output.on_slot_complete(slot);
		m_frame_resources->zcull_control.on_frame_complete();
		m_frame_resources->constants.begin_frame(m_frame_resources->recorder.slot());
		// The persistent ring restarts its cursor with the new frame, so the
		// offsets of the previous frame no longer name the data they staged.
		m_frame_resources->vertex_cache.purge();
		m_frame_resources->vertex_cache_generation = m_frame_resources->constants.persistent_stream().generation();
		m_frame_resources->scheduler.begin_frame();
		m_frame_resources->binder.reset();
		m_frame_resources->interpreter_binder.reset();
		m_frame_resources->binder_generation = m_frame_resources->recorder.table_generation();
		m_frame_resources->interpreter.begin_frame();
		m_frame_resources->interpreter_active = false;
		m_frame_resources->interpreter_vertex_key = {};
		m_frame_resources->interpreter_fragment_key = {};
		m_frame_resources->interpreter_vertex_address = 0;
		m_frame_resources->interpreter_fragment_address = 0;
		m_frame_resources->interpreter_vertex_blocks.clear();
		m_frame_resources->interpreter_fragment_blocks.clear();
		m_frame_resources->transform_constants_valid = false;
		m_frame_resources->fragment_constants_valid = false;
		// The rings restarted, so a latched index no longer names a block
		// this frame wrote.
		m_frame_resources->vertex_context_valid = false;
		m_frame_resources->fragment_context_valid = false;
		m_frame_resources->sampler_info_valid = false;
		m_frame_resources->stipple_valid = false;
		m_frame_resources->fragment_sampler_valid.fill(false);
		m_frame_resources->vertex_sampler_valid.fill(false);
		// The pre-pass stages into this frame's index ring.
		m_frame_resources->prepared_inputs.clear();
		m_frame_resources->prepared_valid = false;
		m_frame_open = true;

		// A rotation happens only here: the frame boundary is the one point where
		// no draw is mid-encode.  A retired generation is flushed to its own file,
		// so a crash loses at most the pipelines compiled since the previous
		// boundary. The call is unconditional; the device resets its
		// idle window when the registry is busy, so only a continuous idle period
		// can flush the boot generation.
		if (m_device)
		{
			m_device->maybe_rotate_archive(m_frame_resources->jobs.published_total(), m_frame_resources->jobs.idle());
		}

	}

	void MTLGSRender::on_begin_conditional_rendering(const std::vector<rsx::reports::occlusion_query_info*>& sources)
	{
		// The shared sync hint names the newest query first, and the CPU
		// fallback reads that one.  Bind its visibility counter as the vertex
		// predicate; the shader discards the whole region when the count is zero.
		// No counter (pool exhausted) keeps the region enabled, the conservative
		// answer, and never reads an unbound argument.
		//
		// Two cases must not read the live counter.  Several sources would
		// otherwise use only the newest one, and a counter whose last draw is
		// still in the open commit has not resolved, so its word is the zero
		// written at query begin.  Both bind the all-ones word and keep the
		// region enabled; a wrong cull loses geometry, a missed cull does not.
		m_conditional_render_predicate = 0;

		if (!m_frame_resources || sources.empty())
		{
			return;
		}

		if (sources.size() > 1 || m_frame_resources->zcull_control.predicate_pending(sources.front()))
		{
			m_conditional_render_predicate = m_frame_resources->zcull_control.predicate_default_address();
			return;
		}

		m_conditional_render_predicate = m_frame_resources->zcull_control.predicate_address(sources.front());
	}

	void MTLGSRender::on_end_conditional_rendering()
	{
		m_conditional_render_predicate = 0;
	}

	void MTLGSRender::begin_draw()
	{
		if (!m_frame_resources)
		{
			return;
		}

		// A view retired since the previous draw may be the image a unit resolved.
		// The unit's registers need not change, so dirty the units that named it
		//
		apply_retired_texture_views();

		// A fault on a guest thread sets the flag at once, so the invalidation
		// is applied here rather than after the flush queue reaches the RSX thread.
		// A fault that never gets a flush still loses the resolved sampler.
		if (m_samplers_dirty.exchange(false, std::memory_order_acq_rel))
		{
			invalidate_samplers();
		}

		// Publish a link that completed since the previous clause.  This is the only
		// drain point inside the draw loop, and it does not wait.
		m_frame_resources->jobs.advance();
		open_frame();
	}

	bool MTLGSRender::on_framebuffer_bound(const rsx::framebuffer_layout& layout)
	{
		if (!m_frame_resources)
		{
			return false;
		}

		open_frame();

		// No frame means no recorder buffer: binding attachments would
		// record loads into a buffer the next begin_frame resets without
		// committing, and the surfaces would be marked ready over images nothing
		// filled.  The draw path already refuses to open a pass in that state.
		if (!m_frame_open)
		{
			return false;
		}

		// The core calls this hook even when the layout did not change,
		// and a blit into a bound target can set require_unresolve without changing
		// the registers.  end_draw tests that flag on every draw before the pass
		// opens; this hook owns the barriers for the surfaces the bind below just
		// loaded, and returns early when the bound set is still current.
		if (layout.ignore_change && m_frame_resources->attachments.valid())
		{
			return true;
		}

		m_frame_resources->attachments.bind(m_frame_resources->recorder, m_frame_resources->cache,
			m_ctx->fb.layout, RSX(m_ctx)->resolution_scaling_config);

		// The bind may have loaded a CPU-backed multisampled surface into its sample
		// mosaic.  The draw writes the multisampled image, so it has to be scattered
		// from the mosaic first.  The barrier is a flag test
		// on the common path.
		for (u32 index = 0; index < m_frame_resources->attachments.color_count(); ++index)
		{
			if (surface* color = m_frame_resources->attachments.color(index))
			{
				color->write_barrier(m_frame_resources->recorder);
			}
		}

		if (surface* depth = m_frame_resources->attachments.depth())
		{
			depth->write_barrier(m_frame_resources->recorder);
		}

		reconcile_render_targets();


		return m_frame_resources->attachments.valid();
	}

	bool MTLGSRender::is_framebuffer_bound() const
	{
		return m_frame_resources && m_frame_resources->attachments.valid();
	}

	void MTLGSRender::reconcile_render_targets()
	{
		frame_resources& frame = *m_frame_resources;
		surface_cache& store = frame.cache;
		texture_cache& textures = frame.textures;
		command_recorder& cmd = frame.recorder;

		const u8 color_bpp = rsx::get_format_block_size_in_bytes(m_ctx->fb.layout.color_format);
		const u8 samples = rsx::get_format_sample_count(m_ctx->fb.layout.aa_mode);

		// A range that stops being a target is written back or dropped before the
		// record of it is replaced, because the cache no longer knows the address
		// afterwards.
		for (u32 index = 0; index < rsx::limits::color_buffers_count; ++index)
		{
			if (m_ctx->fb.surface_info[index].pitch && g_cfg.video.write_color_buffers)
			{
				const auto stale_range = m_ctx->fb.surface_info[index].get_memory_range();
				textures.set_memory_read_flags(stale_range, rsx::memory_read_flags::flush_once);
				textures.flush_if_cache_miss_likely(cmd, stale_range);
			}

			m_ctx->fb.surface_info[index].address = 0;
			m_ctx->fb.surface_info[index].pitch = 0;
			m_ctx->fb.surface_info[index].width = m_ctx->fb.layout.width;
			m_ctx->fb.surface_info[index].height = m_ctx->fb.layout.height;
			m_ctx->fb.surface_info[index].color_format = m_ctx->fb.layout.color_format;
			m_ctx->fb.surface_info[index].bpp = color_bpp;
			m_ctx->fb.surface_info[index].samples = samples;
		}

		if (m_ctx->fb.depth_surface_info.pitch && g_cfg.video.write_depth_buffer)
		{
			const auto stale_range = m_ctx->fb.depth_surface_info.get_memory_range();
			textures.set_memory_read_flags(stale_range, rsx::memory_read_flags::flush_once);
			textures.flush_if_cache_miss_likely(cmd, stale_range);
		}

		m_ctx->fb.depth_surface_info.address = 0;
		m_ctx->fb.depth_surface_info.pitch = 0;
		m_ctx->fb.depth_surface_info.width = m_ctx->fb.layout.width;
		m_ctx->fb.depth_surface_info.height = m_ctx->fb.layout.height;
		m_ctx->fb.depth_surface_info.depth_format = m_ctx->fb.layout.depth_format;
		m_ctx->fb.depth_surface_info.bpp = rsx::get_format_block_size_in_bytes(m_ctx->fb.layout.depth_format);
		m_ctx->fb.depth_surface_info.samples = samples;

		// The surfaces the bind superseded or orphaned are released first, so a
		// release cannot drop a lock the bound-target pass below takes
		//
		for (surface* replaced : store.superseded_surfaces)
		{
			textures.discard_framebuffer_memory_region(cmd, replaced->get_memory_range());
		}

		store.superseded_surfaces.clear();

		for (auto& orphan : store.orphaned_surfaces)
		{
			surface* target = orphan.second;
			const auto range = target->get_memory_range();
			bool write_back = target->is_depth_surface()
				? !!g_cfg.video.write_depth_buffer
				: !!g_cfg.video.write_color_buffers;

			// An orphan that is already locked keeps its lock; locking it again
			// would protect a range its current owner does not own
			//
			if (write_back && !target->is_locked())
			{
				write_back = false;
			}

			if (write_back)
			{
				textures.lock_memory_region(cmd, target, range, false,
					target->get_surface_width<rsx::surface_metrics::pixels>(),
					target->get_surface_height<rsx::surface_metrics::pixels>(),
					target->get_rsx_pitch(), target);
			}
			else
			{
				textures.commit_framebuffer_memory_region(cmd, range);
			}
		}

		store.orphaned_surfaces.clear();

		for (u8 index : rsx::utility::get_rtt_indexes(m_ctx->fb.layout.target))
		{
			surface* target = store.m_bound_render_targets[index].second;
			if (!target)
			{
				continue;
			}

			m_ctx->fb.surface_info[index].address = m_ctx->fb.layout.color_addresses[index];
			m_ctx->fb.surface_info[index].pitch = m_ctx->fb.layout.actual_color_pitch[index];

			// A target with no address or no pitch has no guest range to lock
			//
			if (!m_ctx->fb.surface_info[index].address || !m_ctx->fb.surface_info[index].pitch)
			{
				continue;
			}

			ensure(target->get_rsx_pitch() == m_ctx->fb.layout.actual_color_pitch[index]);

			const auto range = m_ctx->fb.surface_info[index].get_memory_range(m_ctx->fb.layout.aa_factors);

			// A cached view of this range, and every scaled or cropped view derived
			// from it, is stale the moment the range becomes an attachment.
			textures.notify_surface_changed(range);

			if (g_cfg.video.write_color_buffers)
			{
				// The section becomes the guest-side backing of the surface, so the
				// write-back at flip has somewhere to land.
				textures.lock_memory_region(cmd, target, range, true,
					m_ctx->fb.surface_info[index].width, m_ctx->fb.surface_info[index].height,
					m_ctx->fb.surface_info[index].pitch, target);
			}
			else
			{
				// The guest copy is never updated, so drop the cached section: the
				// sample must resolve to the surface instead.
				textures.commit_framebuffer_memory_region(cmd, range);
			}
		}


		if (surface* depth = store.m_bound_depth_stencil.second)
		{
			m_ctx->fb.depth_surface_info.address = m_ctx->fb.layout.zeta_address;
			m_ctx->fb.depth_surface_info.pitch = m_ctx->fb.layout.actual_zeta_pitch;

			// A depth target with no address or no pitch has no guest range to lock
			//
			if (m_ctx->fb.depth_surface_info.address && m_ctx->fb.depth_surface_info.pitch)
			{
				ensure(depth->get_rsx_pitch() == m_ctx->fb.layout.actual_zeta_pitch);

				const auto range = m_ctx->fb.depth_surface_info.get_memory_range(m_ctx->fb.layout.aa_factors);
				textures.notify_surface_changed(range);

				if (g_cfg.video.write_depth_buffer)
				{
					textures.lock_memory_region(cmd, depth, range, true,
						m_ctx->fb.depth_surface_info.width, m_ctx->fb.depth_surface_info.height,
						m_ctx->fb.depth_surface_info.pitch, depth);
				}
				else
				{
					textures.commit_framebuffer_memory_region(cmd, range);
				}
			}
		}
	}

	void MTLGSRender::clear()
	{
		if (!m_frame_resources)
		{
			return;
		}

		// The core has already checked the frame skip, dropped the stencil bit for a
		// zero write mask, decoded draw_state.clear and bound the framebuffer.
		const rsx::clear_state& clear = m_ctx->draw_state.clear;
		const rsx::flags32_t mask = clear.mask;
		if (!mask)
		{
			return;
		}

		surface_state state = capture_surface_state(*m_ctx);

		// The colour fields are only decoded when a colour clear is possible; for a
		// float target the core deliberately zeroes the mask and leaves them stale.
		const bool write_color = clear.color_mask != 0;
		if (write_color)
		{
			state.clear_color = MTL::ClearColor::Make(
				clear.color_r / 255.f, clear.color_g / 255.f,
				clear.color_b / 255.f, clear.color_a / 255.f);
			state.clear_colormask = clear.color_mask;
			state.clear_color_fast = clear.color_mask_full;
		}

		const bool write_depth = (mask & RSX_GCM_CLEAR_DEPTH_BIT) != 0;
		const bool write_stencil = (mask & RSX_GCM_CLEAR_STENCIL_BIT) != 0;
		if (write_depth)
		{
			// Format-decoded by the core; no host encoding is applied.
			state.clear_depth = clear.depth_value;
		}
		if (write_stencil)
		{
			state.clear_stencil = clear.stencil_value;
		}

		// A stencil write mask below 0xff makes the stencil clear a partial write,
		// which MTLLoadActionClear cannot express.  The fill then writes the
		// reference through the mask.
		const bool partial_stencil = write_stencil && clear.stencil_write_mask != 0xff;
		state.clear_stencil_fast = !partial_stencil;

		// A clear writes the attachments, so the store marks them newest for the same
		// reason a draw does: a later sample of the range must resolve to the surface
		// and not to the value the clear replaced.
		m_frame_resources->cache.on_write({ write_color, write_color, write_color, write_color }, write_depth || write_stencil);

		// A depth clear changes the stored depth, so the depth-input mirror
		// must be refilled before the next emulated depth/bounds test.
		if (write_depth)
		{
			if (surface* depth = m_frame_resources->attachments.depth())
			{
				depth->note_depth_write();
			}
		}

		framebuffer& attachments = m_frame_resources->attachments;

		// The bind-time reference barrier no longer initialises content, so
		// a clear that does not define an attachment's whole surface initialises
		// it here.  A whole-attachment clear is a load action and defines every
		// attachment it names; a scissored fill leaves the area outside the
		// scissor in place, and a mixed clear loads the attachment it does not
		// name.  This mirrors -1658.
		const bool whole_attachment =
			clear.scissor_covers_surface && (!write_color || clear.color_mask_full) && !partial_stencil;

		const bool clear_color_fast = whole_attachment && write_color;
		const bool clear_depth_fast = whole_attachment && write_depth;

		if (!clear_color_fast)
		{
			for (u32 index = 0; index < attachments.color_count(); ++index)
			{
				if (mtl::surface* color = attachments.color(index))
				{
					color->write_barrier(m_frame_resources->recorder);
				}
			}
		}

		if (!clear_depth_fast)
		{
			if (mtl::surface* depth = attachments.depth())
			{
				depth->write_barrier(m_frame_resources->recorder);
			}
		}

		if (whole_attachment)
		{

			// The clear is the whole attachment, so it is a load action and needs no
			// draw.  The pass is opened so the clear is
			// recorded, then closed.
			m_frame_resources->encoder = attachments.open_pass(m_frame_resources->recorder, mask, state);
			record_pass_hazards(false);
			m_frame_resources->encoder = nullptr;
			m_frame_resources->recorder.close_encoder();
			return;
		}


		// Metal has no scissored clear, so a partial clear is a full-screen fill
		// confined by the scissor.  The core's resolve_scissor
		// already clamped the region and cleared rtt_config_valid when it is invalid.
		const areau region = scaled_scissor(m_ctx->draw_state.scissor, m_ctx->fb.layout,
			RSX(m_ctx)->resolution_scaling_config);

		MTL4::RenderCommandEncoder* encoder = attachments.open_pass(m_frame_resources->recorder, 0, state);
		if (!encoder)
		{
			return;
		}

		m_frame_resources->encoder = encoder;
		record_pass_hazards(false);

		u16 x = static_cast<u16>(region.x1);
		u16 y = static_cast<u16>(region.y1);
		u16 width = static_cast<u16>(region.width());
		u16 height = static_cast<u16>(region.height());

		std::tie(x, y, width, height) = rsx::clip_region<u16>(attachments.width(), attachments.height(), x, y, width, height, true);

		const MTL::ScissorRect scissor = build_scissor_rect(x, y, static_cast<u32>(x) + width,
			static_cast<u32>(y) + height, attachments.width(), attachments.height());
		encoder->setScissorRect(scissor);

		const std::array<f32, 4> color = {
			static_cast<f32>(state.clear_color.red),
			static_cast<f32>(state.clear_color.green),
			static_cast<f32>(state.clear_color.blue),
			static_cast<f32>(state.clear_color.alpha) };
		const MTL::PixelFormat color_format = attachments.color_count() != 0 ? attachments.color(0)->pixel_format() : MTL::PixelFormatInvalid;

		// Every fill takes its own value block, because a Metal 4 command buffer does
		// not snapshot buffer contents.
		if (const MTL::GPUAddress values = m_frame_resources->constants.alloc_fill_values(color, state.clear_depth))
		{
			const fill_stencil stencil = write_stencil
				? fill_stencil{ clear.stencil_value, clear.stencil_write_mask }
				: fill_stencil{};
			m_frame_resources->fill.fill(m_frame_resources->recorder.fragment_table(), encoder, values, color_format,
				attachments.sample_count(), to_color_write_mask(clear.color_mask), write_depth, stencil);
		}

		m_frame_resources->encoder = nullptr;
		m_frame_resources->recorder.close_encoder();
	}


	bool MTLGSRender::resolve_sampler_state(rsx::flags32_t& invalidated_programs)
	{
		m_profiler.start();
		frame_resources& frame = *m_frame_resources;

		// The stencil half of a redirected depth unit samples through its own
		// sampler, shared by every unit of the clause.
		MTL::SamplerState* stencil_sampler = frame.samplers.get(stencil_mirror_sampler());
		frame.fragment_stencil = {};


		// A unit the program does not reference is never sampled, so it is skipped
		// The cache resolves the guest range to an image and
		// the sampler is a separate object, because MSL has no combined image
		// sampler.
		for (u32 textures_ref = m_ctx->program.fp_metadata.referenced_textures_mask, i = 0; textures_ref; textures_ref >>= 1, ++i)
		{
			if (!(textures_ref & 1))
			{
				continue;
			}

			if (!m_fs_sampler_descriptors[i])
			{
				m_fs_sampler_descriptors[i] = std::make_unique<texture_cache::sampled_image_descriptor>();
			}

			auto* descriptor = static_cast<texture_cache::sampled_image_descriptor*>(m_fs_sampler_descriptors[i].get());
			const auto& tex = m_ctx->register_state->fragment_textures[i];

			// A disabled unit must not keep the image of the previous draw.  The
			// argument writer clears the table slot when the bind becomes null.
			if (!tex.enabled())
			{
				frame.fragment_textures[i] = {};
				frame.fragment_stencil[i] = {};
				m_fs_sampler_view_ids[i] = 0;
				continue;
			}

			const rsx::format_class previous_class = descriptor->format_class;
			// The core clears the referenced mask after this hook returns true; do
			// not consume the bit here.
			const bool dirty = m_ctx->textures.fragment_textures_dirty & (1u << i);
			bool resampled = false;

			if (dirty || frame.textures.test_if_descriptor_expired(frame.recorder, frame.cache, descriptor, tex))
			{
				*descriptor = frame.textures.upload_texture(frame.recorder, tex, frame.cache);
				resampled = true;


			}

			if (!descriptor->validate())
			{
				frame.fragment_textures[i] = {};
				m_fs_sampler_view_ids[i] = 0;
				continue;
			}

			descriptor->format_ex = tex.format_ex();

			if (descriptor->format_class != previous_class)
			{
				// The host image changed class under the program's feet.  The core
				// propagates the flag into graphics_state.
				invalidated_programs |= rsx::fragment_program_state_dirty;
			}

			bool deferred = false;

			// The resolve may substitute the sRGB view of a gamma texture and
			// rewrite the descriptor's format to match, so the sampler is captured
			// after it and reads the word the shader control will be built from
			// A unit that resolves to nothing binds no image and needs no
			// sampler object.
			texture* image = frame.textures.resolve_texture_image(frame.recorder, descriptor, deferred);

			// A unit that was not uploaded again samples the same
			// registers through the same format, so its resolved sampler is
			// reused instead of re-capturing and looking it up per draw.
			MTL::SamplerState* sampler_object = nullptr;

			if (image)
			{
				if (!resampled && frame.fragment_sampler_valid[i])
				{
					sampler_object = frame.fragment_sampler_states[i];
				}
				else
				{
					// A clamped coordinate transform already keeps the coordinate
					// inside the subresource, so the hardware border is never reached
					// and the clamp fields carry the region, not a border colour.
					sampler_state sampler_capture = capture_fragment_sampler(
						*m_ctx->register_state, static_cast<u8>(i), &descriptor->format_ex);
					if (descriptor->texcoord_xform.clamp)
					{
						sampler_capture.border_axis_mask = 0;
					}

					// The guest mip count describes a chain the host did not
					// build.  A source that is not an ordinary shader read - a render
					// target read back as a texture, or the temporary a deferred
					// request resolves into - is one level, so the LOD range and the
					// bias are zeroed instead of clamped to a chain that does not
					// exist.
					if (descriptor->upload_context != rsx::texture_upload_context::shader_read)
					{
						sampler_capture.min_lod = 0.0f;
						sampler_capture.max_lod = 0.0f;
						sampler_capture.lod_bias = 0.0f;
					}

					sampler_object = frame.samplers.get(sampler_capture);
					frame.fragment_sampler_states[i] = sampler_object;
					frame.fragment_sampler_valid[i] = true;
				}
			}

			// The resolved image may be a swizzled or format view whose id the
			// retirement ring names directly.
			m_fs_sampler_view_ids[i] = image ? image->view_id() : 0;
			frame.fragment_textures[i] = texture_cache::make_texture_bind(image, sampler_object);


			// The transfer that filled an uploaded image is a write, and the
			// scheduler orders only the edges it holds a write record for, so the
			// read this draw makes needs that record.
			if (((resampled && descriptor->upload_context == rsx::texture_upload_context::shader_read) || deferred) &&
				frame.fragment_textures[i].texture._impl)
			{
				frame.scheduler.note_write(frame.fragment_textures[i].texture,
					sampled_guest_range(m_ctx, m_ctx->register_state->fragment_textures[i]),
					access_stages(rsx::surface_access::transfer_write, false));
			}

			// A redirected depth unit also reads the stencil half of its surface,
			// through a castable view.  The view is the surface
			// itself when the surface carries no stencil, and the slot then stays
			// unbound.
			if ((m_ctx->program.fragment_program.texture_state.redirected_textures & (1u << i)) &&
				stencil_sampler && descriptor->image_handle)
			{
				if (texture* stencil = descriptor->image_handle->stencil_view())
				{
					frame.fragment_stencil[i] = { stencil->resource_id(), stencil_sampler->gpuResourceID() };
				}
			}
		}

		for (u32 textures_ref = m_ctx->program.vp_metadata.referenced_textures_mask, i = 0; textures_ref; textures_ref >>= 1, ++i)
		{
			if (!(textures_ref & 1))
			{
				continue;
			}

			if (!m_vs_sampler_descriptors[i])
			{
				m_vs_sampler_descriptors[i] = std::make_unique<texture_cache::sampled_image_descriptor>();
			}

			auto* descriptor = static_cast<texture_cache::sampled_image_descriptor*>(m_vs_sampler_descriptors[i].get());
			const auto& tex = m_ctx->register_state->vertex_textures[i];

			// A disabled unit binds null, not the image from the previous draw.
			if (!tex.enabled())
			{
				frame.vertex_textures[i] = {};
				m_vs_sampler_view_ids[i] = 0;
				continue;
			}

			const bool dirty = m_ctx->textures.vertex_textures_dirty & (1u << i);
			bool resampled = false;

			if (dirty || frame.textures.test_if_descriptor_expired(frame.recorder, frame.cache, descriptor, tex))
			{
				*descriptor = frame.textures.upload_texture(frame.recorder, tex, frame.cache);
				resampled = true;


			}

			if (!descriptor->validate())
			{
				frame.vertex_textures[i] = {};
				m_vs_sampler_view_ids[i] = 0;
				continue;
			}

			bool deferred = false;
			texture* image = frame.textures.resolve_texture_image(frame.recorder, descriptor, deferred);
			m_vs_sampler_view_ids[i] = image ? image->view_id() : 0;

			// The vertex half mirrors the fragment cache.  A unit whose
			// descriptor was not uploaded again samples the same registers, so its
			// resolved sampler is reused instead of captured and looked up per
			// draw.  The frame boundary clears the validity.
			MTL::SamplerState* sampler_object = nullptr;

			if (image)
			{
				if (!resampled && frame.vertex_sampler_valid[i])
				{
					sampler_object = frame.vertex_sampler_states[i];
				}
				else
				{
					sampler_object = frame.samplers.get(
						capture_vertex_sampler(*m_ctx->register_state, static_cast<u8>(i)));
					frame.vertex_sampler_states[i] = sampler_object;
					frame.vertex_sampler_valid[i] = true;
				}
			}

			frame.vertex_textures[i] = texture_cache::make_texture_bind(image, sampler_object);


			if (((resampled && descriptor->upload_context == rsx::texture_upload_context::shader_read) || deferred) &&
				frame.vertex_textures[i].texture._impl)
			{
				frame.scheduler.note_write(frame.vertex_textures[i].texture,
					sampled_guest_range(m_ctx, m_ctx->register_state->vertex_textures[i]),
					access_stages(rsx::surface_access::transfer_write, false));
			}
		}

		// The core adds textures_upload_time after this hook returns true.

		// A unit that cannot be resolved binds null; that is not a reason to skip
		// the draw or the program resolution that follows.
		return true;
	}

	void MTLGSRender::record_pass_hazards(bool sample_textures)
	{
		frame_resources& frame = *m_frame_resources;
		pass_scheduler& scheduler = frame.scheduler;

		scheduler.begin_pass();

		// The read set is the units the programs reference, not the whole resolved
		// array: an unreferenced unit still holds the previous clause's image, and a
		// barrier for it would consume a write record the frame still needs.
		if (sample_textures)
		{
			for (u32 referenced = m_ctx->program.fp_metadata.referenced_textures_mask, i = 0; referenced; referenced >>= 1, ++i)
			{
				if ((referenced & 1) && frame.fragment_textures[i].texture._impl)
				{
					scheduler.note_read(frame.fragment_textures[i].texture,
						sampled_guest_range(m_ctx, m_ctx->register_state->fragment_textures[i]),
						access_stages(rsx::surface_access::shader_read, false));
				}
			}

			for (u32 referenced = m_ctx->program.vp_metadata.referenced_textures_mask, i = 0; referenced; referenced >>= 1, ++i)
			{
				if ((referenced & 1) && frame.vertex_textures[i].texture._impl)
				{
					scheduler.note_read(frame.vertex_textures[i].texture,
						sampled_guest_range(m_ctx, m_ctx->register_state->vertex_textures[i]),
						access_stages(rsx::surface_access::shader_read, true));
				}
			}
		}

		// The attachment set is the pass's write set.  The store is a tile-stage
		// operation on Apple silicon (StoreActionStore), so the note names the
		// fragment and tile stages — a fragment-only producer never claims to
		// order the flush of the tile the pass wrote.
		for (u32 index = 0; index < frame.attachments.color_count(); ++index)
		{
			surface* color = frame.attachments.color(index);
			scheduler.note_write(color->resource_id(), color->get_memory_range(),
				access_stages(rsx::surface_access::shader_write, false) | MTL::StageTile);

			// A multisampled attachment resolves into its resolve target when the
			// pass ends, and the resolve target is the image a later draw samples
			// The resolve is a tile-stage write of this pass, and
			// the scheduler orders only the writes it holds a record for, so the
			// read of the resolved image needs this one.
			if (texture* resolve = color->resolve_surface.get())
			{
				// The resolve target is a private image the cache does not key by
				// guest address, but it is the surface's resolved image, so a later
				// sample of the surface range must be ordered behind it.  The write
				// therefore carries the surface's footprint, not a range of its own.
				scheduler.note_write(resolve->resource_id(), color->get_memory_range(), MTL::StageTile);
			}
		}

		if (frame.attachments.has_depth())
		{
			scheduler.note_write(frame.attachments.depth()->resource_id(), frame.attachments.depth()->get_memory_range(),
				access_stages(rsx::surface_access::shader_write, false) | MTL::StageTile);

			// A multisampled depth attachment resolves into its resolve target in
			// the resolve pass, which is a tile-stage write of that pass — the same
			// note the colour branch carries for its resolve target.
			if (texture* depth_resolve = frame.attachments.depth()->resolve_surface.get())
			{
				scheduler.note_write(depth_resolve->resource_id(), frame.attachments.depth()->get_memory_range(), MTL::StageTile);
			}

			// A redirected depth unit also reads the stencil half of its surface
			// through a castable view.  The view is a
			// separate Metal texture with no neighbour the scheduler can see, so the
			// read is noted here against the depth surface's footprint — the stencil
			// bytes live in the same guest range.  Coverage duplicates the mirror
			// barrier for the mirror image, and extends it to the attachment write.
			for (u32 unit = 0; unit < frame.fragment_stencil.size(); ++unit)
			{
				if (frame.fragment_stencil[unit].texture._impl)
				{
					scheduler.note_read(frame.fragment_stencil[unit].texture, frame.attachments.depth()->get_memory_range(), MTL::StageFragment);
				}
			}
		}

		// A cyclic reference the cache met while it resolved this clause: the surface
		// is a render target and a sampled input at once, and only a pass boundary
		// orders that pair.
		if (frame.textures.consume_texture_barrier_request())
		{
			scheduler.request_texture_barrier();
		}

		// The carried edges of the pass that split, then this pass's own.
		scheduler.emit_split_barriers(frame.encoder);
		scheduler.flush(frame.encoder);
	}

	// The draw execution.  One RSX draw clause is a sequence of
	// subdraws: the pipeline, the pass and the encoder state are per clause, and
	// the vertex streams and the ABI blocks are per subdraw.  end() runs before
	// rsx::thread::end(), which owns the post-execute cleanup.
	rsx::device_status MTLGSRender::check_device_status() const
	{
		return (m_device && m_device->lost_flag().load(std::memory_order_acquire))
			? rsx::device_status::lost
			: rsx::device_status::ok;
	}

	std::unique_ptr<rsx::context_resources> MTLGSRender::create_context_resources(rsx::context*)
	{
		// The Metal caches are device-scoped and owned by the backend, so a context
		// carries no resources of its own.
		return std::make_unique<rsx::context_resources>();
	}

	void MTLGSRender::on_release_context_resources(rsx::context*)
	{
	}

	void MTLGSRender::on_bind_context(rsx::context* ctx)
	{
		if (!m_frame_resources)
		{
			return;
		}

		// The caches are shared by every context, so the bound one moves with the
		// switch.  The attachments belong to the previous context's layout.
		m_frame_resources->vertex_layout.set_context(ctx);
		m_frame_resources->cache.set_context(ctx);
		m_frame_resources->textures.set_context(ctx);
		m_frame_resources->attachments.reset();


		// The emulation-bit tracker describes the bound context.  A
		// different context starts with its own value, or the first draw would
		// compare against the previous context's bits and reuse its variant.
		m_last_emulation_bits = 0;
	}

	void MTLGSRender::on_unbind_context(rsx::context*)
	{
		if (m_frame_resources)
		{
			m_frame_resources->attachments.reset();
		}
	}

	rsx::reports::occlusion_query_provider* MTLGSRender::occlusion_queries()
	{
		return m_frame_resources ? &m_frame_resources->zcull_control : nullptr;
	}

	void MTLGSRender::patch_transform_constants(rsx::context* ctx, u32, u32)
	{
		if (ctx != m_ctx)
		{
			return;
		}

		// The group is the upload trigger; emit_geometry reads it before each draw.
		m_ctx->draw_state.dirty.set(rsx::draw_state_t::group::transform_constants);
	}

	bool MTLGSRender::is_current_program_interpreted() const
	{
		return m_frame_resources && m_frame_resources->interpreter_active;
	}

	std::string MTLGSRender::logical_id() const
	{
		if (!m_device || !m_device->dev() || !m_device->dev()->name())
		{
			return "Metal | NULL";
		}

		return "Metal | " + std::string(m_device->dev()->name()->utf8String());
	}

	std::string MTLGSRender::configured_logical_id() const
	{
		if (rsx::resolve_render_backend_type(g_cfg.video.renderer) != video_renderer::metal)
		{
			return "";
		}

		return logical_id();
	}

	// The FIFO desync capture.  The shared FIFO
	// gathers the data; the backend prints it, through the probe facility so the
	// bulk text stays out of the shared log and the run's cost is nil at level 0.

	bool MTLGSRender::scaled_image_from_memory([[maybe_unused]] const rsx::blit_src_info& src, [[maybe_unused]] const rsx::blit_dst_info& dst, [[maybe_unused]] bool interpolate)
	{


		// The shared code runs the whole transfer on the GPU when Metal can express
		// it exactly: it resolves both endpoints against the surface store, protects
		// the destination, orders the copy after the draws that wrote the source and
		// reports the written range.
		// When it cannot, it declines before touching the cache, and the tags below
		// keep the CPU fallback coherent.
		if (m_frame_resources &&
			m_frame_resources->textures.blit(src, dst, interpolate, m_frame_resources->cache, m_frame_resources->recorder))
		{
			// A render target write is not a texture-cache invalidation, so every
			// unit re-resolves and picks up the surface the transfer just wrote
			//
			invalidate_samplers();
			return true;
		}


		// The CPU copy reads and writes guest memory directly,
		// bypassing the cache's protection.  Materialize the source sections first,
		// then drop the destination sections: otherwise the next sampler reads the
		// stale host copy of the destination (the black Xevious panel was this
		// path).
		if (m_frame_resources && src.rsx_address && src.pitch && src.height)
		{
			const u32 src_length = src.pitch * static_cast<u32>(src.height);
			m_frame_resources->textures.invalidate_range(m_frame_resources->recorder,
				utils::address_range32::start_length(src.rsx_address, src_length),
				rsx::invalidation_cause::read);
		}

		if (m_frame_resources && dst.rsx_address && dst.pitch && dst.clip_height)
		{
			const u32 dst_length = dst.pitch * static_cast<u32>(dst.clip_height);
			m_frame_resources->textures.invalidate_range(m_frame_resources->recorder,
				utils::address_range32::start_length(dst.rsx_address, dst_length),
				rsx::invalidation_cause::write);
		}

		return false;
	}

	// The guest unmapped a range, so every host copy of it is invalid
	//
	void MTLGSRender::on_invalidate_memory_range(rsx::context* ctx, const utils::address_range32& range, rsx::invalidation_cause cause)
	{
		if (ctx != m_ctx || !m_frame_resources)
		{
			return;
		}


		const auto data = m_frame_resources->textures.invalidate_range(m_frame_resources->recorder, range, cause);

		if (cause == rsx::invalidation_cause::unmap && data.violation_handled)
		{
			m_frame_resources->textures.purge_unreleased_sections();
		}

		// A section this call invalidated can be the image a unit resolved on an
		// earlier draw.  The unit's registers did not change, so the cached binding
		// would keep the destroyed image.
		if (data.invalidate_samplers || (cause == rsx::invalidation_cause::unmap && data.violation_handled))
		{
			invalidate_samplers();
		}
	}

	// A tile is unbound when the guest re-tiles memory, so every cached section
	// may have been re-laid-out underneath it.  The units re-resolve on their
	// next draw.
	void MTLGSRender::notify_tile_unbound(u32 /*tile*/)
	{

		invalidate_samplers();
	}

	void MTLGSRender::invalidate_samplers()
	{
		m_ctx->textures.fragment_textures_dirty = (1u << rsx::limits::fragment_textures_count) - 1;
		m_ctx->textures.vertex_textures_dirty = (1u << rsx::limits::vertex_textures_count) - 1;
	}

	void MTLGSRender::apply_retired_texture_views()
	{
		// The ring belongs to the draw side's own resource manager.
		if (!m_frame_resources)
		{
			return;
		}

		mtl::resource_manager& resources = m_frame_resources->resources;
		const u32 count = resources.retired_view_count.exchange(0, std::memory_order_acq_rel);

		if (!count)
		{
			// A previous overflow was already applied with the entries that fit.
			resources.retired_view_overflow.store(false, std::memory_order_relaxed);
			return;
		}

		if (count > mtl::resource_manager::retired_view_capacity ||
			resources.retired_view_overflow.exchange(false, std::memory_order_acq_rel))
		{
			// More retirements than the ring can name: fall back to the old
			// behaviour for this draw rather than miss a unit.
			invalidate_samplers();
			return;
		}

		for (u32 slot = 0; slot < count; ++slot)
		{
			const u64 id = resources.retired_view_ids[slot].load(std::memory_order_acquire);

			for (u32 i = 0; i < rsx::limits::fragment_textures_count; ++i)
			{
				if (m_fs_sampler_view_ids[i] == id)
				{
					m_ctx->textures.fragment_textures_dirty |= 1u << i;
					m_fs_sampler_view_ids[i] = 0;
				}
			}

			for (u32 i = 0; i < rsx::limits::vertex_textures_count; ++i)
			{
				if (m_vs_sampler_view_ids[i] == id)
				{
					m_ctx->textures.vertex_textures_dirty |= 1u << i;
					m_vs_sampler_view_ids[i] = 0;
				}
			}
		}
	}

	void MTLGSRender::on_unmap_memory_range(const utils::address_range32&)
	{
		// The purge lives in on_invalidate_memory_range, where the thread delivers
		// an unmap cause.  Metal has no DMA-side unmap.
	}
}

#endif // RSX_ENABLE_METAL4
