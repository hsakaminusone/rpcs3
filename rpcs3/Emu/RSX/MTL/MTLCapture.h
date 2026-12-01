// R8: the capture window, shared by the draw path (MTLGSRender.cpp) and the
// present path (MTLPresentFrame.cpp).  A window is armed from the draw path (a
// content, cubemap or video bind) or from the capture key, and it is read in the
// flip, so neither the flag nor the frame it covers can live in one unit alone.
// The state stays private to MTLFrameCapture.cpp; the accessors are the only way
// in, so the tape and the window cannot diverge.
#pragma once

#include "MTLCommandRecorder.h"
#include "MTLDevice.h"
#include "MTLResourceManager.h"

#ifdef RSX_ENABLE_METAL4

namespace mtl::capture
{
	// One unit that sampled a bound render target.  Metal has neither the GL
	// texture barrier nor Vulkan's feedback-loop layout, so the backend copies
	// such a target; the witness records which path a unit took, per frame.
	struct feedback_binding
	{
		MTL::Texture* image = nullptr;
		u32 unit = 0;
		u32 address = 0;
		u32 target = 0;
		u32 draw = 0;
		bool copy = false;
	};

	// The colour targets a frame writes, with its draw and world-draw counts.  A
	// world that keys to a different target or format than the lit geometry is a
	// per-target defect, so the frame keeps this tally rather than one total.
	struct target_tally
	{
		u32 address = 0;
		u32 format = 0;
		u32 draws = 0;
		u32 world = 0;
	};

	constexpr u32 frame_target_capacity = 12;
	using frame_target_table = target_tally[frame_target_capacity];

	frame_target_table& frame_targets();
	u32& frame_target_count();

	// The freeze-present variant arm (`freeze-present[=<frames>]`): latch the
	// present source for a
	// fixed number of presents.  A screen that still alternates while the latched
	// source is constant has the defect after the sample, not in the world.
	bool freeze_present_armed();
	u32 freeze_present_hold_frames();

	constexpr u32 feedback_binding_capacity = 8;
	using feedback_binding_table = feedback_binding[feedback_binding_capacity];

	// The per-frame black total: a single frame can move a defect between
	// patches, so the tally, not one patch's count, is what frames compare on.
	u32& black_count();

	// Units bound live vs copied this frame, and the last few such bindings.
	u32& feedback_live();
	u32& feedback_copy();
	u32& feedback_binding_count();
	feedback_binding_table& feedback_bindings();

	// The last frame the current window covers; 0 when no window is armed.
	u64& last_frame();

	// Arm a capture window.  A window can be opened from the draw path (a
	// content, cubemap or video bind) or from the capture key in the flip, so the
	// policy that limits how many windows a run spends, spaces them apart and
	// extends one on a repeat press lives here, not in either caller.  Returns
	// true when a window is open after the call (armed, or extended).
	bool arm_window(const char* reason, bool manual = false);

	// True when a window was armed but its rings have not been dumped yet.  The
	// dump has to run in the flip, before the current frame's snapshot, so the
	// frames before the trigger are still the history it writes; the flag carries
	// the arming across that gap.
	bool& dump_pending();

	// The per-window probe and dump budgets belong to the draw path (every site
	// that reads them is in MTLGSRender.cpp), but a window can be armed from the
	// flip, so arming has to clear them from here.  MTLGSRender.cpp defines this;
	// there is one copy of the counters.
	void reset_window_budgets();

	// The present-gap watchdog.  A frame that never presents is the one failure
	// the RSX thread cannot report, because it is blocked inside the present, so
	// a side thread stamps the gap and the last state.  It is part of the capture
	// unit because it reads the same window state the flip writes.
	void watchdog_start();
	void watchdog_finish();
	void watchdog_stamp();

	// True between arming and the frame that closes the window.  It is carried
	// across the gap between arming and the flip, so a window armed from the draw
	// path still dumps the rings of the frames before the trigger.
	bool& armed();

	// The present index the ring dump should reach.  Every capture keypress
	// rewrites it, so a press that lands inside the window keeps the per-frame
	// snapshot write going past the first press's window.
	u64& snapshot_end();

	// True while a window covers the current frame.  One level test when the
	// probe is off, which is why it is a function rather than the flag itself.
	bool active();

	// The rolling tape stops writing once frozen, so the frames before a window
	// are still in it when the window is dumped.  Freezing happens where a window
	// or a capture key is armed; flushing happens in the flip.
	bool& tape_frozen();
	void tape_freeze();

	// Append one image to the rolling tape: a GPU copy into a persistent buffer,
	// recorded on the caller's recorder and never read back until the tape is
	// flushed.  `stream` 0 is the present stream, 1..8 the feedback streams.
	void diagnostic_tape_copy(command_recorder& recorder, resource_manager& resources,
		MTL::Texture* image, u32 address, u32 draw, u32 unit, u64 frame, u32 stream,
		bool present, bool copy);

	// Read the frozen ring back once, write it out and disarm it.
	void diagnostic_tape_flush(command_recorder& recorder);
}

#endif // RSX_ENABLE_METAL4
