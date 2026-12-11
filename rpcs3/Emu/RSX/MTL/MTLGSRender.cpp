// metal-cpp is reached before the renderer header here: that header pulls in
// `using namespace gcm`, which makes Objective-C's `Method` ambiguous in a TU
// that reaches metal-cpp afterwards.
#include "MTLDevice.h"

#include "MTLGSRender.h"

#include "MTLCapture.h"
#include "MTLDiagnosticState.h"
#include "MTLFlushQueue.h"
#include "MTLFrameCapture.h"
#include "MTLFrameResources.h"
#include "MTLWindowDiagnostics.h"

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
#include "MTLInstrumentation.h"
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
	using namespace mtl::capture;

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

#if MTL_DEBUG_LOGS

		// The window's arming policy, the pending flag and the present-gap
		// watchdog live in the capture unit: a window can be armed from the draw
		// path or from the capture key in the flip, and the dump runs in the flip,
		// so neither half can own them alone.

		// The present index the ring dump should reach.  Every F12 press rewrites
		// it, so a press that lands inside the window keeps the per-frame snapshot
		// write going past the first press's window.
		u64& diagnostic_snapshot_extend_present = mtl::capture::snapshot_end();

		// TODO(excise): level 5; the bisection of the black-texture report.  With
		// MTL_PROBE_VARIANT=replace-textures=red every referenced fragment unit is
		// replaced by a one-texel red image of the unit's own type.  A surface that
		// turns red
		// proves the slot, the sampler and the shader's coordinate path are all
		// right and the image that was bound is wrong; a surface that stays black
		// proves the shader is not sampling what the binder writes.  One run decides
		// the side, and it is visible on screen without reading a log.
		//
		// A one-texel image removes UV and LOD together, so it cannot separate a
		// wrong coordinate from a wrong mip.  Two patterned modes add that split:
		// "uv" is a red/green coordinate gradient, and "checker" colours each
		// four-by-four block by its block index.  A splotch that becomes the wrong
		// pattern is a UV or LOD fault; one that stays black is after the sample.
		enum class replacement_mode
		{
			off,
			red,
			uv,
			checker
		};

		replacement_mode diagnostic_replace_mode()
		{
			static const replacement_mode mode = [] {
				const std::string value = probe::variant_arg("replace-textures");

				if (value == "red" || value == "1")
				{
					return replacement_mode::red;
				}

				if (value == "uv" || value == "2")
				{
					return replacement_mode::uv;
				}

				if (value == "checker" || value == "3")
				{
					return replacement_mode::checker;
				}

				return replacement_mode::off;
			}();

			return mode;
		}

		bool diagnostic_replace_textures()
		{
			return diagnostic_replace_mode() != replacement_mode::off;
		}

		// TODO(excise): level 5; MTL_PROBE_VARIANT=replace-units=0,3 narrows the
		// red replacement to the listed fragment units.  The whole-unit pass
		// proved the sampler path works but cannot say which unit a black surface
		// comes from; this one can, without a rebuild between attempts.
		bool diagnostic_replace_unit(u32 unit)
		{
			static const std::string list = probe::variant_arg("replace-units");

			if (list.empty())
			{
				return true;
			}

			const std::string token = std::to_string(unit);
			usz start = 0;

			while (start <= list.size())
			{
				const usz end = list.find(',', start);
				const usz length = (end == std::string::npos ? list.size() : end) - start;

				if (length == token.size() && list.compare(start, length, token) == 0)
				{
					return true;
				}

				if (end == std::string::npos)
				{
					break;
				}

				start = end + 1;
			}

			return false;
		}

		MTL::ResourceID diagnostic_replacement_texture(resource_manager& resources, rsx::texture_dimension_extended dimension)
		{
			// One cached image per replacement mode and texture kind.  The cache is
			// a diagnostic: a persistent image is deliberately never released, so
			// the cache outlives every bind of the run.
			constexpr u32 mode_count = 3;
			constexpr u32 kind_count = 3;
			static MTL::Texture* cache[mode_count][kind_count] = {};

			const replacement_mode mode = diagnostic_replace_mode();

			if (mode == replacement_mode::off)
			{
				return {};
			}

			u32 kind = 0;
			MTL::TextureType type = MTL::TextureType2D;

			switch (dimension)
			{
			case rsx::texture_dimension_extended::texture_dimension_cubemap:
				kind = 1;
				type = MTL::TextureTypeCube;
				break;
			case rsx::texture_dimension_extended::texture_dimension_3d:
				kind = 2;
				type = MTL::TextureType3D;
				break;
			default:
				break;
			}

			MTL::Texture*& slot = cache[static_cast<u32>(mode) - 1][kind];

			if (slot)
			{
				return slot->gpuResourceID();
			}

			const bool cube = (type == MTL::TextureTypeCube);
			// The gradient needs enough steps to read as a gradient; the checker
			// needs four-texel blocks and a block index small enough to colour.
			const u32 width = (mode == replacement_mode::red) ? 1u : (mode == replacement_mode::uv) ? 256u : 64u;
			const u32 height = width;

			MTL::TextureDescriptor* descriptor = MTL::TextureDescriptor::alloc()->init();
			descriptor->setTextureType(type);
			descriptor->setPixelFormat(MTL::PixelFormat::PixelFormatRGBA8Unorm);
			descriptor->setWidth(width);
			descriptor->setHeight(height);
			descriptor->setDepth(1);
			descriptor->setMipmapLevelCount(1);
			descriptor->setSampleCount(1);
			descriptor->setArrayLength(1);
			descriptor->setStorageMode(MTL::StorageModeShared);
			descriptor->setUsage(MTL::TextureUsageShaderRead);

			std::vector<u8> pixels(static_cast<usz>(width) * height * 4);

			for (u32 y = 0; y < height; ++y)
			{
				for (u32 x = 0; x < width; ++x)
				{
					usz offset = (static_cast<usz>(y) * width + x) * 4;

					switch (mode)
					{
					case replacement_mode::red:
						pixels[offset + 0] = 255;
						pixels[offset + 1] = 0;
						pixels[offset + 2] = 0;
						break;
					case replacement_mode::uv:
						pixels[offset + 0] = static_cast<u8>(x * 255 / (width - 1));
						pixels[offset + 1] = static_cast<u8>(y * 255 / (height - 1));
						pixels[offset + 2] = ((x ^ y) & 0x10) ? 64 : 192;
						break;
					case replacement_mode::checker:
					{
						// A four-by-four block carries its own index in red and
						// green and a parity in blue.  A wrong coordinate lands on
						// the wrong block, so the colour changes with the error.
						const u32 block_x = x / 4;
						const u32 block_y = y / 4;
						const u32 index = block_x + block_y * (width / 4);
						pixels[offset + 0] = static_cast<u8>(index * 37);
						pixels[offset + 1] = static_cast<u8>(index * 101);
						pixels[offset + 2] = ((block_x + block_y) & 1) ? 255 : 32;
						break;
					}
					case replacement_mode::off:
						break;
					}

					pixels[offset + 3] = 255;
				}
			}

			slot = resources.new_texture(descriptor, MTL::StorageModeShared);
			descriptor->release();

			if (!slot)
			{
				return {};
			}

			resources.make_persistent(slot);

			const MTL::Region region = MTL::Region::Make2D(0, 0, width, height);
			const usz row_bytes = static_cast<usz>(width) * 4;

			if (cube)
			{
				for (u32 face = 0; face < 6; ++face)
				{
					slot->replaceRegion(region, 0, face, pixels.data(), row_bytes, row_bytes * height);
				}
			}
			else
			{
				slot->replaceRegion(region, 0, pixels.data(), row_bytes);
			}

			return slot->gpuResourceID();
		}

#endif // MTL_DEBUG_LOGS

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
		// TODO(excise): level 1; block timer.
		MTL_PERF_SCOPE(1, "init");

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

		// EXCISE-BEGIN fault-witness-name
		// A loss report must say which recorder it came from: the present queue's
		// timeout is the canary, and the RSX recorder is the one holding the scene.
		m_frame_resources->recorder.set_debug_name("RSX");
		// EXCISE-END fault-witness-name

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

		// EXCISE-BEGIN fault-witness-name-present
		m_present_resources->recorder.set_debug_name("present");
		// EXCISE-END fault-witness-name-present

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

#if MTL_DEBUG_LOGS
		// TODO(excise): level 1; start the present-gap watchdog once the backend
		// is fully constructed, so it never observes a half-initialised frame.
		if (probe::at_least(1))
		{
			mtl::capture::watchdog_start();
		}
#endif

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
		// TODO(excise): level 1; the final aggregate report.
		MTL_PERF_REPORT(1);
#if MTL_DEBUG_LOGS
		// TODO(excise): level 1; the watchdog stops before the frame resources it
		// samples are destroyed.
		mtl::capture::watchdog_finish();
		// TODO(excise): level 3; the final draw census.
		diagnostic_census_report();
		// TODO(excise): level 5; the RCA pack's final table (uploads, samples,
		// never-uploaded list, BC zero-block accounting, hazards).
		probe::census_print("renderer teardown");
#endif
		// TODO(excise): level 2; the final coverage table.
		MTL_PROBE_DUMP(2);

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
				// TODO(excise): level 1; the shader registry did not drain.
				MTL_PROBE_LATCH(1, "session/archive skipped after abort");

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
				// TODO(excise): level 1; the device disappeared during the session.
				MTL_PROBE_LATCH(1, "device/removed at teardown");
				rsx_log.error("Metal: device removed; draining its completion handlers before releasing it");
			}

			// The ring drains first: a frame that is still in flight refers to the
			// drawable's residency set, so dropping the layer's set before the drain
			// can fault the GPU and lose the very commit feedback the drain waits for.
			// The present ring drains before the layer's residency set is
			// dropped, for the same reason as the frame ring below.
			if (m_present_resources && !m_present_resources->recorder.shutdown(budget()))
			{
				MTL_PROBE_LATCH(1, "session/present ring did not drain");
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
				MTL_PROBE_LATCH(1, "session/ring did not drain");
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
		// TODO(excise): level 1; block timer.
		MTL_PERF_SCOPE(1, "frame/open");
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
				if (m_present_resources->pending_queue.load(std::memory_order_acquire))
				{
					MTL_PROBE_LATCH(2, "present/recovery already pending");
				}
				else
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
			// EXCISE-BEGIN frame-open-present-wait-note
			// TODO(excise): level 2; the cross-queue value this frame waits on.
			MTL_NOTE(2, "Metal 4: frame open waits for present value %llu", static_cast<unsigned long long>(present_value));
			// EXCISE-END frame-open-present-wait-note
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

#if MTL_DEBUG_LOGS
		diagnostic_frame_opened();

		// TODO(excise): level 5; the serialisation switch.  The backend overlaps
		// frames, so a defect can come from a later frame writing what an earlier
		// one still reads.  Waiting here means no other frame is in flight while
		// this one encodes: a defect that survives is in the data, not the overlap.
		if (probe::variant("serialise") && !m_frame_resources->recorder.wait_idle())
		{
			rsx_log.error("Metal 4: the serialising probe could not drain the GPU after opening a frame");
		}
#endif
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
		// TODO(excise): level 1; block timer.
		MTL_PERF_SCOPE(1, "frame/begin");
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
		// TODO(excise): level 1; block timer.
		MTL_PERF_SCOPE(1, "framebuffer/bind");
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

		// TODO(excise): level 2; the framebuffer bind stream and its formats.  A
		// bind runs near once per draw, so it is counted and classified here.
		MTL_PROBE_LATCH(2, "framebuffer/bind");
		MTL_PROBE_HISTOGRAM(2, "framebuffer color format", static_cast<u32>(m_ctx->fb.layout.color_format), "gcm color format");
		MTL_PROBE_HISTOGRAM(2, "framebuffer depth format", static_cast<u32>(m_ctx->fb.layout.depth_format), "gcm depth format");
		MTL_PROBE_HISTOGRAM(2, "framebuffer aa mode", static_cast<u32>(m_ctx->fb.layout.aa_mode), "aa mode");

#if MTL_DEBUG_LOGS
		// TODO(excise): level 3; the first binds of the run only.
		static u32 diagnostic_binds = 0;
		const bool diagnostic_bind_trace = diagnostic_binds++ < 8;

		if (diagnostic_bind_trace)
		{
			MTL_NOTE(3, "Metal 4: bind context %u, color 0x%x/0x%x/0x%x/0x%x fmt 0x%x pitch %u, depth 0x%x fmt 0x%x pitch %u, %ux%u, aa_mode %u",
				static_cast<u32>(m_ctx->fb.current_context),
				m_ctx->fb.layout.color_addresses[0], m_ctx->fb.layout.color_addresses[1],
				m_ctx->fb.layout.color_addresses[2], m_ctx->fb.layout.color_addresses[3],
				static_cast<u32>(m_ctx->fb.layout.color_format), m_ctx->fb.layout.actual_color_pitch[0],
				m_ctx->fb.layout.zeta_address, static_cast<u32>(m_ctx->fb.layout.depth_format),
				m_ctx->fb.layout.actual_zeta_pitch,
				static_cast<u32>(m_ctx->fb.layout.width), static_cast<u32>(m_ctx->fb.layout.height),
				static_cast<u32>(m_ctx->fb.layout.aa_mode));
		}
#endif // MTL_DEBUG_LOGS

		return m_frame_resources->attachments.valid();
	}

	bool MTLGSRender::is_framebuffer_bound() const
	{
		return m_frame_resources && m_frame_resources->attachments.valid();
	}

	void MTLGSRender::reconcile_render_targets()
	{
		// TODO(excise): level 1; block timer.
		MTL_PERF_SCOPE(1, "framebuffer/reconcile");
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

		// TODO(excise): level 2; the render-target store stream and its turnover.  A
		// store runs near once per draw, so it is counted and classified here.
		MTL_PROBE_LATCH(2, "framebuffer/store");
		MTL_PROBE_HISTOGRAM(2, "store orphans", static_cast<u32>(store.orphaned_surfaces.size()), "orphaned surfaces");
		MTL_PROBE_HISTOGRAM(2, "store superseded", static_cast<u32>(store.superseded_surfaces.size()), "superseded surfaces");

#if MTL_DEBUG_LOGS
		// TODO(excise): level 3; the first stores of the run only.
		static u32 diagnostic_stores = 0;

		if (diagnostic_stores++ < 8)
		{
			char held[256] = {};
			u32 held_len = 0;

			for (u32 i = 0; i < 4; ++i)
			{
				const auto& bound = store.m_bound_render_targets[i];

				if (!bound.second)
				{
					continue;
				}

				const u32 remaining = (held_len < sizeof(held)) ? static_cast<u32>(sizeof(held) - held_len) : 0u;

				if (!remaining)
				{
					break;
				}

				const int written = std::snprintf(held + held_len, remaining, " c%u=0x%x/%ux%u/p%u", i,
					bound.first, static_cast<u32>(bound.second->width()), static_cast<u32>(bound.second->height()),
					bound.second->get_rsx_pitch());

				if (written <= 0)
				{
					break;
				}

				held_len += static_cast<u32>(written);

				if (held_len >= sizeof(held) - 48)
				{
					break;
				}
			}

			MTL_NOTE(3, "Metal 4: store holds%s, depth 0x%x, orphans %u, superseded %u",
				held_len ? held : " nothing", store.m_bound_depth_stencil.first,
				static_cast<u32>(store.orphaned_surfaces.size()), static_cast<u32>(store.superseded_surfaces.size()));
		}
#endif // MTL_DEBUG_LOGS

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
		// TODO(excise): level 1; block timer.
		MTL_PERF_SCOPE(1, "clear");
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
			// TODO(excise): level 2; which clear path ran.  The whole-attachment
			// clear is a load action; the other path is a scissored fill.
			MTL_PROBE_LATCH(2, "clear/whole load action");

			// The clear is the whole attachment, so it is a load action and needs no
			// draw.  The pass is opened so the clear is
			// recorded, then closed.
			m_frame_resources->encoder = attachments.open_pass(m_frame_resources->recorder, mask, state);
			record_pass_hazards(false);
			m_frame_resources->encoder = nullptr;
			m_frame_resources->recorder.close_encoder();
			return;
		}

		// TODO(excise): level 2; a scissored fill, and whether it asked for a full
		// colour clear.  That combination used to open the pass with a load action
		// and wipe everything outside the scissor, so the count names the defect.
		MTL_PROBE_LATCH(2, "clear/scissored fill");
		// EXCISE-BEGIN clear-full-latch
		if (clear.color_mask_full)
		{
			MTL_PROBE_LATCH(2, "clear/scissored fill full color");
		}
		// EXCISE-END clear-full-latch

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

#if MTL_DEBUG_LOGS

	// TODO(excise): level 5; the feedback witness.  A unit that samples a bound
	// render target is the only place Metal can differ from GL and Vulkan: GL
	// makes it legal with glTextureBarrier and Vulkan with the feedback-loop
	// layout, and Metal has neither, so it copies.  The witness records, per
	// frame, how many such units were bound live and how many were copied, plus
	// the last few (unit, address, path) triples.  A run after the fix must show
	// live 0 for the post chain; a live count that is still nonzero names the
	// unit the copy did not reach.
	using diagnostic_feedback_binding = mtl::capture::feedback_binding;

	u32& diagnostic_feedback_live = mtl::capture::feedback_live();
	u32& diagnostic_feedback_copy = mtl::capture::feedback_copy();

	// TODO(excise): level 5; the rolling pixel tape (MTL_PROBE_TAPE).  Each frame
	// owns one present stream and up to eight feedback streams.  A stream's
	// buffer is persistent shared memory; a frame copies into it with the GPU and
	// never reads it back, so the tape does not serialise the frame it watches.
	// F12 freezes the ring and the next present reads it once.

#endif // MTL_DEBUG_LOGS

	bool MTLGSRender::resolve_sampler_state(rsx::flags32_t& invalidated_programs)
	{
		// TODO(excise): level 1; block timer.
		MTL_PERF_SCOPE(1, "textures/resolve");
		m_profiler.start();
		frame_resources& frame = *m_frame_resources;

		// The stencil half of a redirected depth unit samples through its own
		// sampler, shared by every unit of the clause.
		MTL::SamplerState* stencil_sampler = frame.samplers.get(stencil_mirror_sampler());
		frame.fragment_stencil = {};

#if MTL_DEBUG_LOGS
		// Each resolve is one draw's unit set.  The draw loop consumes the
		// feedback witness this resolve produced, not the previous draw's.
		diagnostic_feedback_binding_count = 0;

		// The per-unit trace runs near once per draw per unit, so a bounded prefix of
		// the run carries it and the counters carry the rest (anti-flood rule).
		static u32 diagnostic_unit_traces = 0;
#endif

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
				// TODO(excise): level 2; a referenced unit was disabled.
				MTL_PROBE_LATCH(2, "texture/disabled");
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

				// TODO(excise): level 2; the format of an uploaded fragment texture.
				// An upload is far rarer than a draw, so the key is stable enough.
				MTL_PROBE_HISTOGRAM(2, "texture format",
					static_cast<u32>(tex.format()) & ~(CELL_GCM_TEXTURE_LN | CELL_GCM_TEXTURE_UN), "gcm texture format");

				// TODO(excise): level 2; the host format the guest format resolved to,
				// and the context the upload came from.  A blit-engine upload is the
				// FMV/video path, which is one of the reported black screens.
				MTL_PROBE_HISTOGRAM(2, "texture host format",
					static_cast<u32>(mtl::get_texture_format(
						static_cast<u32>(tex.format()) & ~(CELL_GCM_TEXTURE_LN | CELL_GCM_TEXTURE_UN),
						frame.resources.supports_bc_texture_compression())),
					"metal texture format");
				MTL_PROBE_HISTOGRAM(2, "texture upload context",
					static_cast<u32>(descriptor->upload_context), "upload context");

#if MTL_DEBUG_LOGS
				// TODO(excise): level 3; the first uploads of the run only.
				if (diagnostic_unit_traces++ < 16)
				{
					MTL_NOTE(3, "Metal 4: resolve fragment unit %u, address 0x%x, format 0x%x, %ux%u, dirty %u, class %u, ctx %u",
						i, rsx::get_address(m_ctx, tex.offset(), tex.location()), static_cast<u32>(tex.format()),
						static_cast<u32>(tex.width()), static_cast<u32>(tex.height()), dirty ? 1u : 0u,
						static_cast<u32>(descriptor->format_class), static_cast<u32>(descriptor->upload_context));
				}
#endif // MTL_DEBUG_LOGS
			}

			if (!descriptor->validate())
			{
				// TODO(excise): level 2; a bound fragment texture that failed to
				// resolve, so the draw samples a null slot.
				MTL_PROBE_LATCH(2, "texture/bind null fragment");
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
					// TODO(excise): level 2; the sampler that did not need a capture.
					MTL_PROBE_LATCH(2, "sampler/reused fragment");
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
					// TODO(excise): level 2; a capture is the per-draw resolve the diffing removes.
					MTL_PROBE_LATCH(2, "sampler/captured fragment");
				}
			}

			// The resolved image may be a swizzled or format view whose id the
			// retirement ring names directly.
			m_fs_sampler_view_ids[i] = image ? image->view_id() : 0;
			frame.fragment_textures[i] = texture_cache::make_texture_bind(image, sampler_object);

#if MTL_DEBUG_LOGS
			// TODO(excise): level 5; the feedback witness.  The shared cache sets
			// `is_feedback_loop_read` when the unit samples the bound target, so this
			// line separates "the draw read a live attachment" from "the cache
			// copied it first" without guessing from the address.  A run after the
			// fix must show `copy` for the post chain; a surviving `live` names the
			// unit the copy did not reach.
			if (probe::at_least(5) && descriptor->is_feedback_loop_read)
			{
				// A copy descriptor carries no live view; the expired-feedback
				// rebuild above also clears it.  Deriving the path from the handle
				// therefore survives that rebuild, where the old
				// `is_cyclic_reference` test mislabelled the rebuilt copy as live.
				const bool copied = !descriptor->image_handle;

				if (copied)
				{
					++diagnostic_feedback_copy;
				}
				else
				{
					++diagnostic_feedback_live;
				}

				if (diagnostic_feedback_binding_count < std::size(diagnostic_feedback_bindings))
				{
					diagnostic_feedback_binding& binding = diagnostic_feedback_bindings[diagnostic_feedback_binding_count++];
					binding.image = descriptor->image_handle
						? descriptor->image_handle->value()
						: static_cast<MTL::Texture*>(probe::deferred_dump.image);
					binding.unit = i;
					binding.address = descriptor->ref_address;
					binding.target = 0;
					binding.draw = diagnostic_current_draw;
					binding.copy = copied;
				}

				MTL_NOTE_WITNESS(5, "Metal 4: feedback witness frame %llu draw %u unit %u addr 0x%x samples %u path %s",
					static_cast<unsigned long long>(diagnostic_frame_index), diagnostic_current_draw, i,
					descriptor->ref_address, descriptor->samples, copied ? "copy" : "live");
			}
#endif // MTL_DEBUG_LOGS

			// TODO(excise): level 5; the red-image bisection.  The whole branch is
			// the replacement experiment, so it goes with the probe.
			if (diagnostic_replace_textures() && diagnostic_replace_unit(i))
			{
				frame.fragment_textures[i].texture = diagnostic_replacement_texture(
					frame.resources, tex.get_extended_texture_dimension());
			}

			// TODO(excise): level 2; the sampled unit, counted rather than printed.
			if (resampled)
			{
				MTL_PROBE_LATCH(2, "texture/resolved");
			}
			else
			{
				MTL_PROBE_LATCH(2, "texture/retained");
			}

#if MTL_DEBUG_LOGS
			// TODO(excise): level 5; a deferred gather is materialised inside the
			// bind and released after the pass, so the host dump reads it here, in
			// the draw loop that owns the recorder.  One dump per address, like the
			// sampled units below.
			if (probe::deferred_dump.image)
			{
				if (diagnostic_capture_active() && probe::deferred_dump.address &&
					!diagnostic_capture_image_seen(probe::deferred_dump.image) &&
					diagnostic_capture_image_count < diagnostic_capture_image_limit &&
					diagnostic_image_dump_allowed())
				{
					diagnostic_capture_images[diagnostic_capture_image_count++] = probe::deferred_dump.image;
					diagnostic_image_dumped();

					MTL_NOTE(5, "Metal 4: deferred unit %u, op %u, address 0x%x, image %p",
						i, probe::deferred_dump.op, probe::deferred_dump.address, probe::deferred_dump.image);

					dump_host_image(frame.recorder, frame.resources,
						static_cast<MTL::Texture*>(probe::deferred_dump.image), "deferred",
						static_cast<u32>(diagnostic_frame_index * 100u + i), probe::deferred_dump.address);
				}

				probe::deferred_dump.image = nullptr;
			}
#endif // MTL_DEBUG_LOGS

#if MTL_DEBUG_LOGS
			// TODO(excise): level 5; one capture frame reaches the race units that
			// the bounded prefix of the whole run never reaches.
			if (diagnostic_capture_active())
			{
				const u32 guest_address = rsx::get_address(m_ctx, tex.offset(), tex.location());
				const auto& params = m_ctx->program.fragment_program.texture_params[i];
				const sampler_state state = capture_fragment_sampler(
					*m_ctx->register_state, static_cast<u8>(i), &descriptor->format_ex);

				MTL_NOTE(5, "Metal 4: capture frame %llu unit %u, guest 0x%x ref 0x%x, raw 0x%x gcm 0x%x %ux%u pitch %u mips %u, ctx %u class %u, image %p %ux%u fmt 0x%x, sampler wrap %u/%u/%u filter %u/%u unnorm %u lod %.3f..%.3f bias %.3f aniso %u border %u compare %u/%u nearest %u, params scale %.4f %.4f %.4f bias %.4f %.4f %.4f clamp %.4f %.4f %.4f %.4f remap 0x%x control 0x%x",
					static_cast<unsigned long long>(diagnostic_frame_index), i, guest_address, descriptor->ref_address,
					static_cast<u32>(tex.format()),
					static_cast<u32>(tex.format()) & ~(CELL_GCM_TEXTURE_LN | CELL_GCM_TEXTURE_UN),
					static_cast<u32>(tex.width()), static_cast<u32>(tex.height()), tex.pitch(),
					static_cast<u32>(tex.get_exact_mipmap_count()),
					static_cast<u32>(descriptor->upload_context), static_cast<u32>(descriptor->format_class),
					static_cast<const void*>(descriptor->image_handle),
					descriptor->image_handle ? descriptor->image_handle->width() : 0u,
					descriptor->image_handle ? descriptor->image_handle->height() : 0u,
					descriptor->image_handle ? static_cast<u32>(descriptor->image_handle->pixel_format()) : 0u,
					static_cast<u32>(state.wrap_s), static_cast<u32>(state.wrap_t), static_cast<u32>(state.wrap_r),
					static_cast<u32>(state.min_filter), static_cast<u32>(state.mag_filter),
					state.unnormalized_coords ? 1u : 0u,
					static_cast<f64>(state.min_lod), static_cast<f64>(state.max_lod), static_cast<f64>(state.lod_bias),
					state.max_aniso, static_cast<u32>(state.border_color),
					state.depth_compare ? 1u : 0u, static_cast<u32>(state.compare), state.force_nearest ? 1u : 0u,
					static_cast<f64>(params.scale[0]), static_cast<f64>(params.scale[1]), static_cast<f64>(params.scale[2]),
					static_cast<f64>(params.bias[0]), static_cast<f64>(params.bias[1]), static_cast<f64>(params.bias[2]),
					static_cast<f64>(params.clamp_min[0]), static_cast<f64>(params.clamp_min[1]),
					static_cast<f64>(params.clamp_max[0]), static_cast<f64>(params.clamp_max[1]),
					params.remap, params.control);

				const u32 capture_address = descriptor->ref_address ? descriptor->ref_address : guest_address;

				if (descriptor->image_handle && !diagnostic_capture_image_seen(static_cast<const void*>(descriptor->image_handle->value())) &&
					diagnostic_capture_image_count < diagnostic_capture_image_limit &&
					diagnostic_image_dump_allowed())
				{
					diagnostic_capture_images[diagnostic_capture_image_count++] = static_cast<const void*>(descriptor->image_handle->value());
					diagnostic_image_dumped();
					dump_host_image(frame.recorder, frame.resources, descriptor->image_handle->value(),
						"sample", static_cast<u32>(diagnostic_frame_index * 100u + i), capture_address);
				}

				// TODO(excise): level 5; the swizzle that is applied, not the one
				// the format declares.  The unit line above prints
				// get_texture_component_layout(), which is the guest format's channel
				// order; the shader samples the channels of the texture the table
				// binds, so the composed view map is the fact that decides it.
				if (descriptor->image_handle)
				{
					const rsx::texture_channel_remap_t remap = tex.decoded_remap();
					const auto applied = apply_swizzle_remap(
						descriptor->image_handle->get_native_component_layout(), remap);

					constexpr std::array<MTL::TextureSwizzle, 4> identity_layout =
					{
						MTL::TextureSwizzleAlpha, MTL::TextureSwizzleRed,
						MTL::TextureSwizzleGreen, MTL::TextureSwizzleBlue
					};

					MTL_NOTE(5, "Metal 4: capture frame %llu unit %u applied swizzle A%u R%u G%u B%u, %s, remap 0x%x",
						static_cast<unsigned long long>(diagnostic_frame_index), i,
						static_cast<u32>(applied[0]), static_cast<u32>(applied[1]),
						static_cast<u32>(applied[2]), static_cast<u32>(applied[3]),
						applied == identity_layout ? "identity, the base texture is bound" : "remapped, a swizzled view is bound",
						static_cast<u32>(remap.encoded));

					// TODO(excise): level 5; the swizzle that is actually bound.
					// image_handle is the view the table binds, and a view carries the
					// default identity layout, so the line above reads the view's map and
					// not the root's.  Print the root's map and the channels Metal holds,
					// which is what the sampler applies.
					const texture* root = descriptor->image_handle->image();
					const auto root_layout = root->get_native_component_layout();
					const MTL::TextureSwizzleChannels bound =
						descriptor->image_handle->value()->swizzle();

					MTL_NOTE(5, "Metal 4: capture frame %llu unit %u root layout A%u R%u G%u B%u, bound R%u G%u B%u A%u, view %u, fmt 0x%x",
						static_cast<unsigned long long>(diagnostic_frame_index), i,
						static_cast<u32>(root_layout[0]), static_cast<u32>(root_layout[1]),
						static_cast<u32>(root_layout[2]), static_cast<u32>(root_layout[3]),
						static_cast<u32>(bound.red), static_cast<u32>(bound.green),
						static_cast<u32>(bound.blue), static_cast<u32>(bound.alpha),
						(descriptor->image_handle == root) ? 0u : 1u,
						static_cast<u32>(descriptor->image_handle->pixel_format()));
				}
			}

			// TODO(excise): level 3; the first sampled units of the run only.
			if (diagnostic_unit_traces++ < 16)
			{
				MTL_NOTE(3, "Metal 4: fragment unit %u reads 0x%x, gcm 0x%x, %ux%u, pitch %u, ctx %u, class %u, ref 0x%x, %s, image %p %ux%u fmt 0x%x",
					i, rsx::get_address(m_ctx, tex.offset(), tex.location()),
					static_cast<u32>(tex.format()) & ~(CELL_GCM_TEXTURE_LN | CELL_GCM_TEXTURE_UN),
					static_cast<u32>(tex.width()), static_cast<u32>(tex.height()), tex.pitch(),
					static_cast<u32>(descriptor->upload_context), static_cast<u32>(descriptor->format_class),
					descriptor->ref_address, resampled ? "resolved" : "retained",
					static_cast<const void*>(descriptor->image_handle),
					descriptor->image_handle ? descriptor->image_handle->width() : 0u,
					descriptor->image_handle ? descriptor->image_handle->height() : 0u,
					descriptor->image_handle ? static_cast<u32>(descriptor->image_handle->pixel_format()) : 0u);
			}
#endif // MTL_DEBUG_LOGS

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
				// TODO(excise): level 2; a referenced unit was disabled.
				MTL_PROBE_LATCH(2, "texture/disabled");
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

				// TODO(excise): level 2; the guest and host formats of an uploaded
				// vertex texture, and the upload context.
				MTL_PROBE_HISTOGRAM(2, "texture format",
					static_cast<u32>(tex.format()) & ~(CELL_GCM_TEXTURE_LN | CELL_GCM_TEXTURE_UN), "gcm texture format");
				MTL_PROBE_HISTOGRAM(2, "texture host format",
					static_cast<u32>(mtl::get_texture_format(
						static_cast<u32>(tex.format()) & ~(CELL_GCM_TEXTURE_LN | CELL_GCM_TEXTURE_UN),
						frame.resources.supports_bc_texture_compression())),
					"metal texture format");
				MTL_PROBE_HISTOGRAM(2, "texture upload context",
					static_cast<u32>(descriptor->upload_context), "upload context");

				// TODO(excise): level 3; per-event trace line.
				MTL_NOTE(3, "Metal 4: resolve vertex unit %u, address 0x%x, format 0x%x, %ux%u, dirty %u, ctx %u",
					i, rsx::get_address(m_ctx, tex.offset(), tex.location()), static_cast<u32>(tex.format()),
					static_cast<u32>(tex.width()), static_cast<u32>(tex.height()), dirty ? 1u : 0u,
					static_cast<u32>(descriptor->upload_context));
			}

			if (!descriptor->validate())
			{
				// TODO(excise): level 2; a bound vertex texture that failed to
				// resolve, so the draw samples a null slot.
				MTL_PROBE_LATCH(2, "texture/bind null vertex");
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
					// TODO(excise): level 2; the sampler that did not need a capture.
					MTL_PROBE_LATCH(2, "sampler/reused vertex");
				}
				else
				{
					sampler_object = frame.samplers.get(
						capture_vertex_sampler(*m_ctx->register_state, static_cast<u8>(i)));
					frame.vertex_sampler_states[i] = sampler_object;
					frame.vertex_sampler_valid[i] = true;
					// TODO(excise): level 2; a capture is the per-draw resolve the diffing removes.
					MTL_PROBE_LATCH(2, "sampler/captured vertex");
				}
			}

			frame.vertex_textures[i] = texture_cache::make_texture_bind(image, sampler_object);

			// TODO(excise): level 3; per-event trace line.
			MTL_NOTE(3, "Metal 4: vertex unit %u reads 0x%x, gcm 0x%x, %ux%u, ctx %u, class %u, %s, image %p",
				i, rsx::get_address(m_ctx, tex.offset(), tex.location()),
				static_cast<u32>(tex.format()) & ~(CELL_GCM_TEXTURE_LN | CELL_GCM_TEXTURE_UN),
				static_cast<u32>(tex.width()), static_cast<u32>(tex.height()),
				static_cast<u32>(descriptor->upload_context), static_cast<u32>(descriptor->format_class),
				resampled ? "resolved" : "retained", static_cast<const void*>(descriptor->image_handle));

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
		// TODO(excise): level 1; block timer.
		MTL_PERF_SCOPE(1, "pass/hazards");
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
				// TODO(excise): level 2; the resolve-target write of a pass (area J).
				MTL_PROBE_LATCH(2, "surface/resolve target write");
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
	// TODO(excise): whole-unit; level 2; the hook and the print go with the probe work.
	void MTLGSRender::on_fifo_desync(const rsx::fifo_desync_info& info)
	{
		if (!mtl::probe::at_least(2))
		{
			return;
		}

		// The method index the offending word would name, and whether the method
		// table knows it.  A word that names an undefined method is a data word
		// that the host took for a command, and the index says which
		// register range the host was walking when it went wrong.
		const u32 reg = (info.last_command & 0xffff) >> 2;

		std::string words;
		if (info.words_valid)
		{
			for (u32 index = 0; index < 8; ++index)
			{
				words += fmt::format(" %08x", info.words[index]);
			}
		}
		else
		{
			words = " <unmapped>";
		}

		// The commands the host dispatched before the error.  The one that precedes
		// the corruption is the command whose argument block was mis-counted, and
		// a bulk write is the only command that carries a variable-length data
		// block.  The list is not filtered by the jump target: the target can be a
		// wild address, and the interesting range is the restore point onwards.
		std::string history;
		u32 printed = 0;

		for (u32 index = 0; index < info.history_count; ++index)
		{
			const rsx::dispatch_entry& entry = info.history[index];

			history += fmt::format(" [reg 0x%x value 0x%x cmd 0x%x at 0x%x]", entry.reg, entry.value, entry.cmd, entry.position);
			printed++;
		}

		MTL_NOTE(2, "Metal 4: FIFO desync capture: get=0x%x put=0x%x get_guest=0x%x restore_point=0x%x code_start=0x%x ret_addr=0x%x last_label=0x%x/0x%x label_in_ring=%u label_offset=0x%x cmd=0x%x method_index=0x%x method_known=%u words:%s",
			info.get, info.put, info.get_guest, info.restore_point, info.code_start, info.ret_addr,
			info.last_label_address, info.last_label_value, info.label_in_ring ? 1u : 0u, info.label_offset,
			info.last_command, reg, info.last_command_method_known ? 1u : 0u, words.c_str());

		MTL_NOTE(2, "Metal 4: FIFO desync capture: %u dispatched commands:%s",
			printed, history.c_str());

		// TODO(excise): level 2; the cache snapshot against the ring at the same
		// offsets.  The host parses out of the cache copy, so a cached word that
		// differs from the ring word at the same position is a stale read: the
		// guest rewrote that part of the ring after the snapshot was taken.
		{
			std::string cache;
			std::string live;

			for (u32 index = 0; index < 16; ++index)
			{
				cache += info.cache_words_valid[index] ? fmt::format(" %08x", info.cache_words[index]) : std::string(" --------");

				// The ring dump starts at GET - 0x3fc and ends at GET, so only the
				// positions up to GET have a live word to compare with.
				if (index <= 8)
				{
					live += fmt::format(" %08x", info.words_before[8 - index]);
				}
				else
				{
					live += " --------";
				}
			}

			MTL_NOTE(2, "Metal 4: FIFO desync cache: addr=0x%x size=0x%x next=0x%x %08x:%s",
				info.cache_addr, info.cache_size, info.next_cmd_entry, info.get - 32, cache.c_str());
			MTL_NOTE(2, "Metal 4: FIFO desync ring  %08x:%s", info.get - 32, live.c_str());
		}

		// TODO(excise): level 2; the ring words that lead up to the failing one,
		// oldest line first.  A command whose argument count ran long leaves its
		// header in this window, so the header can be decoded against the stream
		// the guest actually wrote.
		if (info.words_before_valid)
		{
			for (u32 line = 0; line < 8; ++line)
			{
				const u32 first = 255 - line * 32;
				std::string row = fmt::format("Metal 4: FIFO desync ring 0x%x:", info.get - first * 4);

				for (u32 step = 0; step < 32; ++step)
				{
					row += fmt::format(" %08x", info.words_before[first - step]);
				}

				MTL_NOTE(2, "%s", row.c_str());
			}
		}
	}

	bool MTLGSRender::scaled_image_from_memory([[maybe_unused]] const rsx::blit_src_info& src, [[maybe_unused]] const rsx::blit_dst_info& dst, [[maybe_unused]] bool interpolate)
	{
		// TODO(excise): level 1; block timer.
		MTL_PERF_SCOPE(1, "blit/scaled image");

		// TODO(excise): level 2; the transfer stream and its formats (area H).
		if (interpolate)
		{
			MTL_PROBE_LATCH(2, "transfer/interpolated");
		}
		else
		{
			MTL_PROBE_LATCH(2, "transfer/direct");
		}
		MTL_PROBE_HISTOGRAM(2, "transfer source format", static_cast<u32>(src.format), "gcm source format");
		MTL_PROBE_HISTOGRAM(2, "transfer destination format", static_cast<u32>(dst.format), "gcm destination format");

#if MTL_DEBUG_LOGS
		// TODO(excise): level 3; the first transfers of the run.
		static u32 diagnostic_transfers = 0;

		if (diagnostic_transfers < 16)
		{
			MTL_NOTE(3, "Metal 4: blit %u, src 0x%x %ux%u pitch %u bpp %u fmt %u dma 0x%x, dst 0x%x %ux%u pitch %u bpp %u fmt %u dma 0x%x, clip %ux%u, scale %.2f/%.2f, inter %u",
				diagnostic_transfers, src.rsx_address, src.width, src.height, src.pitch, src.bpp,
				static_cast<u32>(src.format), src.dma,
				dst.rsx_address, dst.width, dst.height, dst.pitch, dst.bpp,
				static_cast<u32>(dst.format), dst.dma,
				dst.clip_width, dst.clip_height, static_cast<f64>(dst.scale_x), static_cast<f64>(dst.scale_y),
				interpolate ? 1u : 0u);
		}

		diagnostic_transfers++;
#endif // MTL_DEBUG_LOGS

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
			MTL_PROBE_LATCH(2, "transfer/gpu blit");
			return true;
		}

		MTL_PROBE_LATCH(2, "transfer/cpu fallback");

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
		// TODO(excise): level 1; block timer.
		MTL_PERF_SCOPE(1, "invalidate range");
		if (ctx != m_ctx || !m_frame_resources)
		{
			return;
		}

		// TODO(excise): level 3; per-event trace line.
		MTL_NOTE(3, "Metal 4: invalidate memory range");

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
		// TODO(excise): level 1; block timer.
		MTL_PERF_SCOPE(1, "tile unbound");
		// TODO(excise): level 3; per-event trace line.
		MTL_NOTE(3, "Metal 4: tile unbound, every unit re-resolves");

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
