#pragma once

#include "MTLDevice.h"

#ifdef RSX_ENABLE_METAL4

#include "../Common/simple_array.hpp"
#include "Emu/RSX/RSXThread.h"
#include "MTLOverlays.h"
#include "MTLUpscaler.h"

#include <array>
#include <memory>
#include <vector>

class GSFrameBase;

namespace rsx::overlays
{
	class display_manager;
	struct overlay;
}

namespace mtl
{
	class command_recorder;
	class constants_heap;
	class resource_manager;

	// The overlay list a composition draws, captured on the RSX thread.  A
	// shared_ptr copy keeps an overlay alive after the manager drops it, so the
	// present thread never dereferences an object the RSX thread is editing.
	using overlay_list = std::vector<std::shared_ptr<rsx::overlays::overlay>>;

	// The frame's RSX output.  `image2` is the second eye of a
	// stereo frame and stays null otherwise.
	struct present_source
	{
		MTL::Texture* image = nullptr;
		MTL::Texture* image2 = nullptr;
		u32 width = 0;
		u32 height = 0;
	};

	// One flip's presentation work, handed from the RSX thread to the present
	// thread.  It is the flip's snapshot: the source it resolved, the frame's
	// statistics, the client area it measured and the AV state the compose reads.
	// Everything the output pass derives (the drawable's extent, the aspect
	// rectangle, the upscaled source) is derived on the presenting side, because
	// it describes the drawable that side acquires and not the frame that was
	// submitted.
	struct present_request
	{
		// The source is the hand-over snapshot, not the live surface: the flip
		// copies the pixels the composition will sample, so the RSX thread can
		// rewrite the surface as soon as the flip returns.
		present_source source;
		rsx::display_flip_info_t info;
		u32 target_width = 0;
		u32 target_height = 0;

		// The AV state the composition needs, captured at hand-over so the
		// present thread never reads the RSX thread's avconf while it changes.
		f32 gamma = 1.0f;
		bool limited_range = false;
		bool stereo = false;
		u8 aspect = 0;
		u32 video_width = 0;
		u32 video_height = 0;
		u32 video_state = 0;

		// The overlays to draw and the uids that left the active list
		// before this flip, both snapshotted on the RSX thread when the request is
		// queued.  The composition therefore reads no RSX core state, and both
		// output tiers retire the same uid set.
		overlay_list overlays;
		std::vector<u32> retire_overlays;

		// The RSX completion this composition must wait for when it runs on
		// its own queue.  The value is the flip's last commit, so every write to
		// `source` is visible before the present reads it.  Null when the frame
		// encoded nothing.
		MTL::Event* wait_event = nullptr;
		u64 wait_value = 0;

		// The RSX resource manager that owns the source backing and the flip
		// temporaries.  The worker settles this composition's ticket on it
		// with the present commit before it publishes the composition, so a
		// release in flight waits for both timelines.  Null when the flip
		// encoded nothing.
		resource_manager* release_fence = nullptr;
		// The ticket this composition holds on that manager.  Settled or
		// abandoned by the worker; releases naming it retire independently
		// of every other outstanding hold.
		u64 release_ticket = 0;

		// The diagnostics indices of the flip.  They are captured here because the
		// flip increments them on the RSX thread and the composition reads them on
		// the present thread.
		u64 present_index = 0;
		u64 frame_index = 0;
	};


	// The output tier of the present.  It owns the scale, calibration
	// and UI passes, plus the frame capture, and it holds no RSX state: the flip
	// gives it the source and the two rectangles.  A frame is one render pass on the
	// drawable, so every output draw encodes into the pass the caller opened.
	class frame_output
	{
	public:
		bool init(const device& dev, resource_manager& resources);
		void shutdown();

		// Compose `source` into the open pass.  `aspect` is the source's aspect-fit
		// rectangle inside the drawable and `display_area` is the client area the
		// overlays lay out in.
		void compose(MTL4::RenderCommandEncoder* encoder, constants_heap& constants, MTL::Texture* target,
			const present_source& source, const areau& aspect, const areau& display_area,
			f32 gamma, bool limited_range, bool stereo, const overlay_list& overlays);

		// Run the FSR 1 upscale when the user asked for it and return the source the
		// compose should draw, or `source` unchanged.  The result is the aspect
		// rectangle's own size, so the compose samples it one-to-one.  It encodes a
		// compute pass, so it runs before the drawable's render pass opens
		//
		present_source upscale_source(command_recorder& recorder, constants_heap& constants,
			const present_source& source, const areau& aspect);

		// Encode the readback of `source` into the current frame.  Metal 4 does not
		// stop the CPU at the encode, so the bytes are delivered once the slot that
		// wrote them has completed.
		void request_capture(command_recorder& recorder, constants_heap& constants,
			const present_source& source, bool screenshot, bool with_overlays,
			const overlay_list& overlays);

		// The slot's previous frame has completed, so its capture is readable.
		void on_slot_complete(u32 slot);

		// Hand the slot's completed capture to the frame.  False when it holds none.
		bool deliver(u32 slot, GSFrameBase& frame);

		// Drop the temporary images of the overlays whose uids left the active list
		// before the flip this frame composed.  A frame calls this once, after it
		// submitted its output.
		void retire_overlays(const std::vector<u32>& uids);

	private:
		// One pending capture per frame slot, so a readback never races the frame
		// that wrote it and a screenshot costs the RSX thread no GPU wait.
		struct capture
		{
			MTL::Buffer* buffer = nullptr;
			u32 width = 0;
			u32 height = 0;
			bool is_bgra = false;
			bool screenshot = false;
			bool ready = false;
		};

		// The image a capture with overlays composites into before the readback.
		// It is a member because it survives the frame that made it.
		MTL::Texture* m_capture_target = nullptr;

		resource_manager* m_resources = nullptr;
		const device* m_device = nullptr;

		std::array<capture, frame_slot_count> m_captures{};

		present_scale_pass m_scale;
		present_scale_pass m_nearest;
		video_out_calibration_pass m_calibration;
		ui_overlay_renderer m_ui;

		// FSR is initialized on first use, like the VK/GL upscalers, so a failure
		// in this optional pass cannot fail presentation.
		bool m_fsr_init_attempted = false;
		fsr_upscale_pass m_fsr;
	};
}

#endif // RSX_ENABLE_METAL4
