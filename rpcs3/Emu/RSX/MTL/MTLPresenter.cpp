#include "MTLDevice.h"

#include "MTLPresenter.h"

#ifdef RSX_ENABLE_METAL4

#include "MTLBarrier.h"
#include "MTLCommandRecorder.h"
#include "MTLMetalLayer.h"

#include "MTLInstrumentation.h"

#include "Emu/system_config.h"

#include "util/logs.hpp"

#include <mach/mach_time.h>
#include <pthread.h>

#include <algorithm>
#include <chrono>

#include <Foundation/NSAutoreleasePool.hpp>
#include <QuartzCore/QuartzCore.hpp>

namespace mtl
{
#if MTL_DEBUG_LOGS
	// TODO(excise): level 3; the wall clock the acquire and present traces stamp.
	static f64 debug_now_seconds()
	{
		static const mach_timebase_info_data_t timebase = [] { mach_timebase_info_data_t value{}; mach_timebase_info(&value); return value; }();

		return static_cast<f64>(mach_absolute_time()) * static_cast<f64>(timebase.numer) / static_cast<f64>(timebase.denom) * 1e-9;
	}
#endif // MTL_DEBUG_LOGS
	presenter::~presenter()
	{
		shutdown();
	}

	bool presenter::init(const device& dev, void* view, MTL4::CommandQueue* queue)
	{
		if (!view || !queue)
		{
			return false;
		}

		m_device = dev.dev();
		m_queue = queue;
		m_view = view;

		// G-14: the drawable set is the second half of the present queue's
		// residency (the RSX manager's set is the first).  It must ride the queue
		// the device presents on, not the RSX queue; the fallback that presents on
		// the RSX queue is the one case where the two are the same object.
		ensure(queue == dev.present_queue());

		// The view's own CAMetalLayer is the layer the display composites, so it is
		// the one to present with, and Qt owns it.  Only a view without one gets a
		// layer here, and only that layer is this backend's to release.
		m_layer = attach_metal_layer(view, m_device, m_owns_layer);

		if (!m_layer)
		{
			return false;
		}

		// The drawable's backing texture belongs to no resource-manager set, so the
		// layer's own read-only set carries it: a drawable that is not resident can
		// fault the GPU when the output pass writes it, and the fault shows up as a
		// commit that never completes (Apple, presenting metal drawables; KK does the
		// same in wsi_metal_layer_make_queue_resident).
		m_drawables = static_cast<MTL::ResidencySet*>(metal_layer_residency_set(m_layer));

		if (m_drawables)
		{
			m_queue->addResidencySet(m_drawables);
			m_drawables->requestResidency();
		}

		// L4: the window state is read on the main thread from here on.
		metal_layer_request_state_refresh(m_view, m_layer);

		// R6/P1: the drawable fetch moves off the RSX thread before the first
		// present, so no flip can wait on the display.  The display link drives
		// acquisition on the display's cadence (A-9).
		m_acquire_stop.store(false, std::memory_order_release);
		m_acquire_thread = std::thread([this] { acquire_worker(); });

		return true;
	}

	void presenter::adopt_queue(MTL4::CommandQueue* queue)
	{
		if (!queue || queue == m_queue)
		{
			return;
		}

		// ST-3: the drawable set lives on the queue that presents, so a replacement
		// queue has to carry it or every drawable becomes a residency miss.
		if (m_drawables)
		{
			if (m_queue)
			{
				m_queue->removeResidencySet(m_drawables);
			}

			queue->addResidencySet(m_drawables);
			m_drawables->requestResidency();
		}

		m_queue = queue;
	}

	void presenter::acquire_worker()
	{
#ifdef __APPLE__
		// PF-9: this thread paces acquisition on the display cadence and must wake
		// ahead of the RSX work that waits on a drawable, so it runs interactive
		// and carries a name a profile can show.
		pthread_setname_np("Metal Acquire");
		pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
#endif
		metal_display_link_run(m_layer, &presenter::deliver_drawable, this, &m_acquire_stop,
			std::max<f64>(1.0, static_cast<f64>(g_cfg.video.vblank_rate.get())));
	}

	void presenter::deliver_drawable(void* ctx, void* drawable)
	{
		static_cast<presenter*>(ctx)->on_delivered_drawable(static_cast<MTL::Drawable*>(drawable));
	}

	void presenter::on_delivered_drawable(MTL::Drawable* drawable)
	{
		// PF-16: an unrequested drawable is returned to the pool at once.  Holding
		// the newest idle drawable while one is being composed and one is on screen
		// leaves only one of three for the next frame, which starves nextDrawable.
		// The RSX flip asks for one just before it waits.
		if (!m_acquire_request.load(std::memory_order_acquire))
		{
			if (drawable)
			{
				drawable->release();
			}

			return;
		}

		std::lock_guard lock(m_acquire_mutex);

		if (m_acquired)
		{
			// The frame that was about to use it was dropped for another reason, or
			// the display ran ahead of the present.  The newest drawable wins.
			m_acquired->release();
		}

		m_acquired = drawable;
		m_acquire_request.store(false, std::memory_order_release);
		m_acquire_cv.notify_all();
	}

	void presenter::stop_acquire()
	{
		if (m_acquire_thread.joinable())
		{
			{
				std::lock_guard lock(m_acquire_mutex);
				m_acquire_stop.store(true, std::memory_order_release);
			}

			m_acquire_cv.notify_all();
			m_acquire_thread.join();
		}

		if (m_acquired)
		{
			m_acquired->release();
			m_acquired = nullptr;
		}
	}

	void presenter::shutdown()
	{
		// Stop the acquire thread before the layer goes away, and release the
		// drawable it may be holding.
		stop_acquire();

		// A drawable of a frame that never presented still holds the reference the
		// acquire took.
		if (m_drawable)
		{
			m_drawable->release();
			m_drawable = nullptr;
		}

		if (m_drawables)
		{
			m_queue->removeResidencySet(m_drawables);
			m_drawables = nullptr;
		}

		if (m_layer)
		{
			detach_metal_layer(m_view, m_layer, m_owns_layer);
			m_layer = nullptr;
		}

		m_view = nullptr;
		m_device = nullptr;
		m_queue = nullptr;
	}

	bool presenter::acquire(command_recorder& recorder, u32 width, u32 height, MTL::Texture*& target)
	{
		// TODO(excise): level 1; block timer.
		MTL_PERF_SCOPE(1, "present/acquire");
		target = nullptr;

		if (!m_layer || !m_queue || !width || !height)
		{
			return false;
		}

		// A drawable belongs to the display, and the display services the layer only
		// while it composites the window.  An invisible window would otherwise take
		// the whole one-second timeout of nextDrawable (CAMetalLayer.h:95-102) on the
		// RSX thread for every flip, which GL avoids by not swapping a window that is
		// not exposed (gl_gs_frame.cpp:151) and VK avoids by letting the surface go
		// out of date.  The frame is dropped instead, and m_frame->flip still runs, so
		// the first flip shows the window and the next acquire finds it visible.
		// Ask the main thread to republish the window state for the next frame.  The
		// read below is the published value, so this frame's decision uses the
		// previous publish and no AppKit state is touched here (L4).
		metal_layer_request_state_refresh(m_view, m_layer);

		if (!metal_layer_visible(m_view))
		{
			// TODO(excise): level 1; running total.
			MTL_PERF_COUNT(1, "present/acquire/not visible", 1);
			return false;
		}

		// The drawable is the client area, so a resize sizes the drawable and the
		// output path scales the RSX image into it (HLD-06 §2.3).
		if (width != m_width || height != m_height)
		{
			// TODO(excise): level 1; block timer.
			MTL_PERF_SCOPE(1, "present/acquire/resize");
			// TODO(excise): level 1; running total.
			MTL_PERF_COUNT(1, "present/acquire/resize events", 1);
			set_metal_layer_drawable(m_layer, width, height, static_cast<u32>(m_format));
			m_width = width;
			m_height = height;
		}

#if MTL_DEBUG_LOGS
		const f64 debug_start = debug_now_seconds();
#endif
		CA::MetalDrawable* drawable = nullptr;

		// PF-16: ask the display link for a drawable only for the wait below.
		m_acquire_request.store(true, std::memory_order_release);

		{
			// TODO(excise): level 1; block timer.
			MTL_PERF_SCOPE(1, "present/acquire/take drawable");

			// R6/P1: the display link delivers a drawable on the display's cadence,
			// so this is a handover, not a wait.  B-7: the bound is one refresh
			// interval, not a fixed 2 ms, so a display-link tick that arrives late
			// still gets its drawable and vsync applies back-pressure instead of
			// dropping the frame.  The published interval falls back to 60 Hz.
			std::unique_lock lock(m_acquire_mutex);
			const f64 refresh_interval = metal_layer_refresh_interval(m_view);
			const auto drawable_handover_timeout = std::chrono::duration_cast<std::chrono::steady_clock::duration>(
				std::chrono::duration<f64>(refresh_interval > 0.0 ? refresh_interval : 1.0 / 60.0));
			m_acquire_cv.wait_for(lock, drawable_handover_timeout, [this] { return m_acquired != nullptr; });

			drawable = static_cast<CA::MetalDrawable*>(m_acquired);
			m_acquired = nullptr;
			lock.unlock();
		}

		// A tick that arrived after the timeout is not a held drawable for the
		// next frame; drop the request so it is released instead.
		m_acquire_request.store(false, std::memory_order_release);

#if MTL_DEBUG_LOGS
		const f64 acquire_ms = (debug_now_seconds() - debug_start) * 1000.0;

		// TODO(excise): level 3; the acquire timing.
		MTL_NOTE(3, "Metal 4: acquire at %.3f took %.3f ms, drawable %p", debug_start, acquire_ms, static_cast<void*>(drawable));

		// TODO(excise): level 4; the acquire-stall probe.  A stall here is the
		// drawable pool pacing the RSX thread.  The bounded probe reports the window
		// state it happened in, so an occlusion is told apart from a pool that ran
		// dry.
		if (::mtl::probe::at_least(4))
		{
			u64 in_flight = 0;
#if MTL_PERF_ENABLED
			in_flight = ::mtl::perf::drawables_in_flight();
#endif
			metal_layer_log_stall(m_view, m_layer, acquire_ms, in_flight, m_present_gap_ms);
			metal_layer_log_state(m_view, m_layer);
		}
#endif // MTL_DEBUG_LOGS

		if (!drawable)
		{
			// The drawable pool is empty.  The frame is dropped, not presented late.
			// TODO(excise): level 1; running total.
			MTL_PERF_COUNT(1, "present/acquire/dropped", 1);
			return false;
		}

		// TODO(excise): level 1; drawable acquired.
		MTL_PERF_NOTE_ACQUIRED(1);
		// TODO(excise): level 1; instantaneous value.
		MTL_PERF_GAUGE(1, "present/drawables in flight", ::mtl::perf::drawables_in_flight());

#if MTL_DIAGNOSTICS
		// TODO(excise): level 1; installs the presented callback of this drawable.
		if (::mtl::probe::at_least(1))
		{
			metal_layer_watch_drawable(drawable);
		}
#endif // MTL_DIAGNOSTICS

		// L4: the main thread applies drawableSize asynchronously, so the first
		// drawable after a resize can still carry the previous extent.  Presenting it
		// would scale the frame to the wrong size (and tear the resize); the drawable
		// returns to the pool unshown and the next frame presents the applied size.
		{
			MTL::Texture* probed = drawable->texture();
			u32 published_width = 0;
			u32 published_height = 0;

			if (probed && metal_layer_published_size(m_layer, published_width, published_height) &&
				(static_cast<u32>(probed->width()) != published_width || static_cast<u32>(probed->height()) != published_height))
			{
				// TODO(excise): level 1; running total.
				MTL_PERF_COUNT(1, "present/acquire/stale drawable", 1);
				drawable->release();
				return false;
			}
		}

		{
			// TODO(excise): level 1; block timer.
			MTL_PERF_SCOPE(1, "present/acquire/set drawable");

			// The recorder waits for the drawable before it encodes and signals it
			// after the commit, so the present never leaves the submit path
			// (HLD-03 §4.9).
			recorder.set_present_drawable(drawable);
		}

		m_drawable = drawable;
		target = drawable->texture();

		if (!target)
		{
			// The drawable carries no texture, so the frame cannot draw into it.  The
			// drawable is still this frame's, and a drawable the queue signalled that
			// never reaches the display leaves the pool for good, so the frame presents
			// it empty.
			return false;
		}

		return true;
	}

	void presenter::update_vsync()
	{
		const vsync_mode mode = g_cfg.video.vsync;
		const bool sync = (mode == vsync_mode::full);

		// Metal has one display-sync state, so only a full sync is a true vsync.
		// The other two modes present as soon as the drawable is ready, and adaptive
		// paces the present to one refresh interval, which is the closest available
		// behaviour to a sync that yields when a frame is late (HLD-06 §2.8).
		m_present_interval = (mode == vsync_mode::adaptive) ? metal_layer_refresh_interval(m_view) : 0.0;

		if (m_sync_applied && sync == m_sync_enabled)
		{
			return;
		}

		set_metal_layer_sync(m_layer, sync);
		m_sync_enabled = sync;
		m_sync_applied = true;
	}

	void presenter::present(command_recorder& recorder)
	{
		// TODO(excise): level 1; block timer.
		MTL_PERF_SCOPE(1, "present/display");

		// PF-8: apply a vsync change the RSX thread posted, under the lock the
		// present thread already holds.
		if (m_vsync_update_requested.exchange(false, std::memory_order_acq_rel))
		{
			update_vsync();
		}

		MTL::Drawable* drawable = m_drawable;
		m_drawable = nullptr;

		{
			// TODO(excise): level 1; block timer.
			MTL_PERF_SCOPE(1, "present/display/submit");
			recorder.submit();
		}

		// TODO(excise): level 3; per-event trace line.
		MTL_NOTE(3, "Metal 4: present at %.3f, drawable %p, paced %d", debug_now_seconds(), static_cast<void*>(drawable), m_present_interval > 0.0 ? 1 : 0);

#if MTL_DIAGNOSTICS
		// The measured interval between presents, sampled here so the next acquire
		// reports a real age and the cadence histogram sees a real value.  It is zero
		// until the second present of the run.
		{
			const u64 now_ns = ::mtl::probe::now_ns();

			if (m_last_present_ns)
			{
				m_present_gap_ms = static_cast<f64>(now_ns - m_last_present_ns) * 1e-6;
			}

			m_last_present_ns = now_ns;
		}

		// TODO(excise): level 2; the present cadence (area D).  The bucket is 0 up to
		// 8 ms, 1 to 17 ms, 2 to 34 ms, 3 to 67 ms and 4 above.
		MTL_PROBE_HISTOGRAM(2, "present cadence",
			m_present_gap_ms <= 8.0 ? 0 : m_present_gap_ms <= 17.0 ? 1 : m_present_gap_ms <= 34.0 ? 2 : m_present_gap_ms <= 67.0 ? 3 : 4,
			"present gap bucket");
#endif // MTL_DIAGNOSTICS

		// EXCISE-BEGIN display-dropped
		if (!drawable)
		{
			// TODO(excise): level 1; running total.
			MTL_PERF_COUNT(1, "present/display/dropped", 1);
		}
		// EXCISE-END display-dropped

		// The present is a framework call on the RSX thread, which runs no pool.
		NS::AutoreleasePool* pool = NS::AutoreleasePool::alloc()->init();

		if (drawable)
		{
			// TODO(excise): level 1; block timer.
			MTL_PERF_SCOPE(1, "present/display/present call");

#if MTL_DIAGNOSTICS
			// TODO(excise): level 4; stamps the drawable before the present.
			if (::mtl::probe::at_least(4))
			{
				metal_layer_note_present(drawable);
			}
#endif // MTL_DIAGNOSTICS

			// PF-8: the display link now carries the guest rate with its
			// preferredFrameRateRange, so it is the one pacing source.  A second
			// paced present on top of it woke the machine twice per frame; the
			// drawable presents as soon as it is ready.
			drawable->present();

			// TODO(excise): level 1; running total.
			MTL_PERF_COUNT(1, "present/presented", 1);
		}

		pool->release();

		// The present has been handed over, so the acquire's reference goes.
		if (drawable)
		{
			// TODO(excise): level 1; block timer.
			MTL_PERF_SCOPE(1, "present/display/release");
			drawable->release();
		}
	}
}

#endif // RSX_ENABLE_METAL4
