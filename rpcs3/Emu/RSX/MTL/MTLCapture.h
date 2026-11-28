// R8: the capture window, shared by the draw path (MTLGSRender.cpp) and the
// present path (MTLPresentFrame.cpp).  A window is armed from the draw path (a
// content, cubemap or video bind) or from the capture key, and it is read in the
// flip, so neither the flag nor the frame it covers can live in one unit alone.
// The state stays private to MTLFrameCapture.cpp; the accessors are the only way
// in, so the tape and the window cannot diverge.
#pragma once

#include "MTLDevice.h"

#ifdef RSX_ENABLE_METAL4

namespace mtl::capture
{
	// The last frame the current window covers; 0 when no window is armed.
	u64& last_frame();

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
}

#endif // RSX_ENABLE_METAL4
