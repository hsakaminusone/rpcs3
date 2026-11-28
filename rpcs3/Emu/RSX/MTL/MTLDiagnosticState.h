// R8: the diagnostics counters shared by the draw path (MTLGSRender.cpp) and
// the present path (MTLPresentFrame.cpp).  They are inline variables, so both
// units see one definition and a capture window started in one is named the
// same in the other.  They are diagnostics only: a build without them compiles
// the use sites out, and the draw path never branches on them.
#pragma once

#include "MTLDevice.h"

#ifdef RSX_ENABLE_METAL4

#include "MTLCommandRecorder.h"

#include <atomic>

namespace mtl
{
	// The frame counter that names a dump, a ring snapshot and a presented
	// frame.  One counter, because the analysis joins them by this number.
	inline u64 diagnostic_present_index = 0;
	inline u64 diagnostic_frame_index = 0;
	inline u32 diagnostic_current_draw = 0;
	inline u32 diagnostic_global_draw_id = 0;

	// The present-gap watchdog's last stamped state.
	inline std::atomic<bool> diagnostic_watchdog_gap{false};
	inline std::atomic<u32> diagnostic_watchdog_present{0};
	inline std::atomic<u32> diagnostic_watchdog_frame{0};
	inline std::atomic<u32> diagnostic_watchdog_slot{0};
	inline std::atomic<u32> diagnostic_watchdog_draw{0};

	// Declared here and defined with the other capture helpers in
	// MTLGSRender.cpp; the present path dumps the composed image with it.
	void dump_host_image(command_recorder& recorder, resource_manager& resources, MTL::Texture* image,
		const char* label, u32 serial, u32 address);
}

#endif // RSX_ENABLE_METAL4
