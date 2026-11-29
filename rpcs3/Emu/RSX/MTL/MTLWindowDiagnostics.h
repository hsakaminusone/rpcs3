// The diagnostic state a capture window shares between the draw path and the
// frame lifecycle.  The draw path (MTLDraw.cpp) fills these counters and
// budgets; the flip, the capture arming and the frame open/close read or reset
// them.  The two halves are separate translation units, and neither owns the
// other, so the state has one inline definition here instead of a copy in each.
#pragma once

#ifdef RSX_ENABLE_METAL4

#include "MTLCapture.h"

#include "Emu/RSX/Common/TextureUtils.h"
#include "Emu/RSX/Utils/rsx_utils.h"
#include "util/logs.hpp"

#include <algorithm>

#if MTL_DEBUG_LOGS

namespace mtl
{
	// The guest bytes an RSX texture can sample.  The footprint is the texture's
	// own guest size, across its mip chain, because the guest memory is what a
	// hazard aliases.  The host image the cache binds may be a view, a temporary
	// copy or a differently-sized section; none of that changes which guest
	// bytes the draw reads.
	template <typename Texture>
	utils::address_range32 sampled_guest_range(const rsx::context* ctx, const Texture& texture)
	{
		if (!texture.enabled())
		{
			return {};
		}

		const u32 address = rsx::get_address(ctx, texture.offset(), texture.location());
		const usz size = rsx::get_texture_size(texture);

		if (!address || !size)
		{
			return {};
		}

		// The RSX address space is 32-bit.  A footprint that would run past the
		// end cannot be expressed; the clamped range is still conservative.
		const usz limit = 0x1'0000'0000ull - address;
		return utils::address_range32::start_length(address, static_cast<u32>(std::min(size, limit)));
	}

	// The capture window the draw path measures into lives in MTLCapture.cpp;
	// this is its accessor, not a copy, so the draw path and the flip agree on
	// whether a window is open.
	inline bool diagnostic_capture_active()
	{
		return mtl::capture::active();
	}

	// TODO(excise): level 5; the sampled host images of one capture frame are
	// dumped once each.  The key is the host image itself, not the guest
	// address: one guest address names several host images at once (L172), and
	// an address-only dedupe kept the first of them and silently dropped the
	// rest, which is why the present-chain input image of 0x50110000 1280x720
	// was never dumped.  The budget is per window and per frame, like the
	// address key it replaces.
	// TODO(excise): level 5; the budget is per capture window.
	inline constexpr u32 diagnostic_capture_image_limit = 512;

	// TODO(excise): level 5; the disk budgets of the deep dumps.  One capture
	// window dumps at most this many frames of sampled images (the failing
	// frame is the first captured frame), and a run dumps at most this many
	// image files in total, so one capture window cannot fill a disk.  Compile
	// constants, not switches: a run that wants more opens a shorter window.
	inline constexpr u32 diagnostic_capture_frame_budget = 6;
	inline constexpr u32 diagnostic_capture_run_budget = 8192;

	inline const void* diagnostic_capture_images[diagnostic_capture_image_limit] = {};
	inline u32 diagnostic_capture_image_count = 0;

	// TODO(excise): level 5; the captured subdraws whose index array and vertex
	// stream were dumped.  A window covers whole frames, so these budgets stop
	// one frame from spending the window on its background.  The prepare half
	// spends the index budget, the emit half the vertex one, and the capture
	// arming clears both, so the counters live here.
	inline u32 diagnostic_capture_index_dumps = 0;
	inline u32 diagnostic_capture_vertex_dumps = 0;
	inline u32 diagnostic_window_dump_frames = 0;
	inline u32 diagnostic_frame_dump_images = 0;
	inline u32 diagnostic_run_dump_images = 0;
	inline bool diagnostic_run_dump_budget_reported = false;

	inline bool diagnostic_capture_image_seen(const void* image)
	{
		for (u32 index = 0; index < diagnostic_capture_image_count; ++index)
		{
			if (diagnostic_capture_images[index] == image)
			{
				return true;
			}
		}

		return false;
	}

	// TODO(excise): level 5; the disk budget for the deep image dumps.  A frame
	// that starts dumping runs to its own end (the failing frame is the
	// evidence), but at most diagnostic_capture_frame_budget frames of a window
	// and diagnostic_capture_run_budget images in a run reach the disk.  When
	// the run budget runs out, the remaining samples are counted, not dumped,
	// and the one notice says why.
	inline bool diagnostic_image_dump_allowed()
	{
		if (diagnostic_run_dump_images >= diagnostic_capture_run_budget)
		{
			if (!diagnostic_run_dump_budget_reported)
			{
				diagnostic_run_dump_budget_reported = true;
				MTL_NOTE(2, "Metal 4: capture image budget %u exhausted; remaining samples are counted, not dumped", diagnostic_capture_run_budget);
			}

			return false;
		}

		return diagnostic_frame_dump_images || diagnostic_window_dump_frames < diagnostic_capture_frame_budget;
	}

	inline void diagnostic_image_dumped()
	{
		if (!diagnostic_frame_dump_images)
		{
			++diagnostic_window_dump_frames;
		}

		diagnostic_frame_dump_images++;
		diagnostic_run_dump_images++;
	}

	// TODO(excise): level 5; the colour targets a frame writes, with the draw
	// and world-draw counts per target.  A world that keys to a different target
	// or format than the lit geometry is a per-target defect, and this tally is
	// the frame-level form of the per-draw `world draw` line.  The table lives in
	// MTLCapture.cpp: the flip resets it, the prepare half counts draws in it and
	// the emit half adds the world draws, so it is shared state, not a copy.
	using diagnostic_target_tally = mtl::capture::target_tally;
	inline mtl::capture::frame_target_table& diagnostic_frame_targets = mtl::capture::frame_targets();
	inline u32& diagnostic_frame_target_count = mtl::capture::frame_target_count();

	// TODO(excise): level 5; the feedback witness.  The tally and the binding
	// table live in MTLCapture.cpp, because the flip resets them and the draw
	// path fills them.  These are its accessors, not copies: every use site
	// keeps its name and writes the one table.
	inline mtl::capture::feedback_binding_table& diagnostic_feedback_bindings = mtl::capture::feedback_bindings();
	inline u32& diagnostic_feedback_binding_count = mtl::capture::feedback_binding_count();

	// The frame lifecycle calls into the draw unit, which owns the window
	// budgets and the census they feed.  `mtl::capture::reset_window_budgets`
	// is declared in MTLCapture.h and defined in MTLDraw.cpp, next to the
	// budgets it clears: the window is armed in the flip, so the arming reaches
	// them through that one entry rather than a second copy of a counter.
	void diagnostic_frame_opened();
	void diagnostic_reset_frame_state();
	void diagnostic_census_report();
}

#endif // MTL_DEBUG_LOGS

#endif // RSX_ENABLE_METAL4
