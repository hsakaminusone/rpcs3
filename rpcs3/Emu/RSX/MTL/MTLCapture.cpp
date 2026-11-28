#include "stdafx.h"
#include "MTLCapture.h"

#ifdef RSX_ENABLE_METAL4

#include "MTLDiagnosticState.h"
#include "MTLInstrumentation.h"

namespace mtl::capture
{
	namespace
	{
		// The window's own state.  File-local, because the accessors below are the
		// only readers: the draw path checks the window, the present path dumps it,
		// and neither writes the other's copy.
		u64 g_last_frame = 0;
		bool g_armed = false;
		u64 g_snapshot_end = 0;
	}

	u64& last_frame()
	{
		return g_last_frame;
	}

	bool& armed()
	{
		return g_armed;
	}

	u64& snapshot_end()
	{
		return g_snapshot_end;
	}

	bool active()
	{
		return probe::at_least(5) && mtl::diagnostic_frame_index <= g_last_frame;
	}
}

#endif // RSX_ENABLE_METAL4
