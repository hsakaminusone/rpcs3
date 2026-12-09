#pragma once

#include "MTLDevice.h"

#ifdef RSX_ENABLE_METAL4

#include <atomic>
#include <condition_variable>
#include <mutex>
#include <thread>

namespace mtl
{
	class command_recorder;

	// C7.  Owns the present of the Metal 4 backend (HLD-03 §4.9, HLD-04 §4.1,
	// HLD-06 §2.1): acquire a drawable, hand its texture to the caller as the render
	// target, and present it after the one submit path commits.  The layer belongs to
	// the view's owner when the view already carries one, so the presenter keeps only
	// the drawable and the residency set it needs.
	//
	// The presenter does not own the frame's output.  The output passes draw into
	// the drawable the presenter returns, so the presenter holds no RSX state.
	class presenter
	{
	public:
		~presenter();

		// `view` is the Qt NSView (GSFrameBase::handle).  False when the view is
		// unusable, which is not fatal: the frame then runs without a present.
		// `queue` is the queue the recorder that submits this present uses.  It is
		// always the device's present queue (N40/A-9), so the drawable is signalled
		// by the present recorder and never by the RSX queue.
		bool init(const device& dev, void* view, MTL4::CommandQueue* queue);

		// ST-3: move to a replacement presentation queue, carrying the drawable
		// residency set with it.
		void adopt_queue(MTL4::CommandQueue* queue);
		void shutdown();

		// Stop the display-link thread and release the drawables it holds, without
		// touching the device, the queue or the layer.  A lost device cannot remove
		// the residency set or detach the layer, but the acquire thread must still
		// stop or it keeps taking drawables from a layer the leaked renderer owned.
		void stop_acquire();

		bool valid() const { return m_layer != nullptr; }

		// Acquire the frame's drawable, sized to the client area, and return its
		// texture as the render target.  False when no drawable is available or the
		// window is not on screen, which means the frame is dropped: the display
		// services only a window it composites, and waiting on one it does not would
		// block the present side for the layer's whole acquire timeout.
		// The drawable is delivered by the display link (A-9), so this call never
		// waits on the display: it takes the drawable that is ready.
		// False when none is ready yet, which drops the frame.
		bool acquire(command_recorder& recorder, u32 width, u32 height, MTL::Texture*& target);

		// Submit the frame and present the acquired drawable.  This is the only way a
		// frame ends, because a drawable the queue signalled must reach the display or
		// the layer keeps it for good, so every acquired drawable is presented.
		void present(command_recorder& recorder);

		// Apply the vsync setting to the layer and to the present.  Metal has no swap
		// interval and the setting changes at run time, so it is re-read on an emu
		// flip (VKPresent.cpp:438, GLPresent.cpp:256).
		void update_vsync();

		// PF-8: the RSX thread asks for the update instead of taking the presenter
		// mutex, which the present thread can hold across a refresh interval while
		// it waits for a drawable.  The present thread applies it under the lock it
		// already takes.
		void request_vsync_update() { m_vsync_update_requested.store(true, std::memory_order_release); }

	private:
		MTL::Device* m_device = nullptr;
		MTL4::CommandQueue* m_queue = nullptr;
		void* m_view = nullptr;
		void* m_layer = nullptr;
		// True when this backend attached the layer, which is the case only for a view
		// that Qt gave no layer.  A layer Qt owns stays with the view.
		bool m_owns_layer = false;
		// The layer's residency set, which carries the drawable textures.  It is
		// attached to the queue so a drawable is resident before the output pass
		// writes it.
		MTL::ResidencySet* m_drawables = nullptr;
		MTL::Drawable* m_drawable = nullptr;
		u32 m_width = 0;
		u32 m_height = 0;
		MTL::PixelFormat m_format = MTL::PixelFormatBGRA8Unorm;

		// The display-sync state the layer carries, and the interval the present
		// paces to.  The interval is non-zero only for a mode that paces.
		bool m_sync_enabled = true;
		bool m_sync_applied = false;
		f64 m_present_interval = 0.0;
		// PF-8: the vsync mailbox.  Set on the RSX thread, drained by the present
		// thread under the presenter lock it already holds.
		std::atomic<bool> m_vsync_update_requested{true};

		// The measured interval between the last two presents, and the stamp of the
		// last present.  The acquire-stall record reports the measured interval: the
		// pacing interval above is zero in most modes, so it cannot carry that fact.
		// Both are diagnostic; a build without diagnostics compiles them out of use.
		[[maybe_unused]] f64 m_present_gap_ms = 0.0;
		[[maybe_unused]] u64 m_last_present_ns = 0;

		// R6/P1: the drawable fetch.  A display link on this thread delivers a
		// drawable on the display's cadence (A-9), so the RSX thread never waits on
		// the display and acquisition is paced rather than timeout-driven.  One
		// drawable is held for the next frame; a later update replaces an unconsumed
		// one, so a stalled present cannot build a queue of drawables.
		std::thread m_acquire_thread;
		std::mutex m_acquire_mutex;
		std::condition_variable m_acquire_cv;
		std::atomic<bool> m_acquire_stop{false};
		// PF-16: the display link keeps a delivered drawable only while the flip
		// is waiting for one; otherwise it is returned to the pool immediately.
		std::atomic<bool> m_acquire_request{false};
		MTL::Drawable* m_acquired = nullptr;

		void acquire_worker();
		static void deliver_drawable(void* ctx, void* drawable);
		void on_delivered_drawable(MTL::Drawable* drawable);
	};
}

#endif // RSX_ENABLE_METAL4
