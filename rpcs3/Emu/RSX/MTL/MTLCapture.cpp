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

		u32 g_black_count = 0;
		u32 g_feedback_live = 0;
		u32 g_feedback_copy = 0;
		u32 g_feedback_binding_count = 0;
		feedback_binding_table g_feedback_bindings{};

		bool g_tape_frozen = false;
	}

	bool& tape_frozen()
	{
		return g_tape_frozen;
	}

	void tape_freeze()
	{
		if (!probe::tape_depth() || g_tape_frozen)
		{
			return;
		}

		g_tape_frozen = true;
		MTL_NOTE(2, "Metal 4: pixel tape frozen at frame %llu, depth %u",
			static_cast<unsigned long long>(mtl::diagnostic_frame_index), probe::tape_depth());
	}

	u32& black_count()
	{
		return g_black_count;
	}

	u32& feedback_live()
	{
		return g_feedback_live;
	}

	u32& feedback_copy()
	{
		return g_feedback_copy;
	}

	u32& feedback_binding_count()
	{
		return g_feedback_binding_count;
	}

	feedback_binding_table& feedback_bindings()
	{
		return g_feedback_bindings;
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
