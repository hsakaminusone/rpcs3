#include "stdafx.h"
#include "MTLCapture.h"

#ifdef RSX_ENABLE_METAL4

#include "MTLBarrier.h"
#include "MTLCommandRecorder.h"
#include "MTLDiagnosticState.h"
#include "MTLInstrumentation.h"
#include "MTLResourceManager.h"
#include "Emu/RSX/Program/ProgramStateCache.h"
#include "util/asm.hpp"
#include "util/logs.hpp"

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <thread>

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

#if MTL_DEBUG_LOGS
		bool g_tape_frozen = false;
#endif // MTL_DEBUG_LOGS

		frame_target_table g_frame_targets{};
		u32 g_frame_target_count = 0;

#if MTL_DEBUG_LOGS
		// The arming flag's companion: set where a window is opened, cleared by the
		// flip that dumps the rings.  The gap between the two is what lets a window
		// armed in the draw path still write the frames before the trigger.
		bool g_dump_pending = false;

		// One window per scene class, not one window per run.  The car and its
		// reflection unit only exist once a scene has a car, so a wall-clock window
		// that fires on the title screen would spend the run's only window before
		// the car is drawn.  The gap stops a window from chaining inside one screen
		// while still allowing car select, the race start and a later race frame to
		// be captured separately.
		constexpr u32 window_limit = 5;
		constexpr u64 window_gap_frames = 1200;
		u32 g_windows = 0;
		u64 g_gap_until = 0;

		// The present-gap watchdog's thread.  The counters it reports are shared
		// state in MTLDiagnosticState.h, stamped by the flip.
		std::thread g_watchdog;
		atomic_t<bool> g_watchdog_stop{false};

		void watchdog_main()
		{
			while (!g_watchdog_stop)
			{
				std::this_thread::sleep_for(std::chrono::milliseconds(250));

				const u64 last = mtl::diagnostic_watchdog_last_flip.load();
				const u64 now = probe::now_ns();

				if (!last || now <= last)
				{
					continue;
				}

				const u64 gap = now - last;

				if (gap < 1'000'000'000ull)
				{
					continue;
				}

				// Report once per gap, at five seconds: a long shader link or a slow
				// load is not a hang, and repeating the line every quarter second
				// would bury the rest of the log.
				if (gap >= 5'000'000'000ull && !mtl::diagnostic_watchdog_gap.exchange(true))
				{
					rsx_log.error("Metal 4: watchdog, no present for %.3f s, present %u, frame %u, slot %u, draw %u",
						static_cast<f64>(gap) / 1e9,
						mtl::diagnostic_watchdog_present.load(),
						mtl::diagnostic_watchdog_frame.load(),
						mtl::diagnostic_watchdog_slot.load(),
						mtl::diagnostic_watchdog_draw.load());
				}
			}
		}
#endif // MTL_DEBUG_LOGS
	}

	frame_target_table& frame_targets()
	{
		return g_frame_targets;
	}

	u32& frame_target_count()
	{
		return g_frame_target_count;
	}

#if MTL_DEBUG_LOGS
	bool freeze_present_armed()
	{
		static const bool armed = probe::variant("freeze-present") ||
			!probe::variant_arg("freeze-present").empty();

		return armed;
	}

	u32 freeze_present_hold_frames()
	{
		static const u32 value = [] {
			const std::string arg = probe::variant_arg("freeze-present");
			const u32 parsed = arg.empty() ? 0u : static_cast<u32>(std::strtoul(arg.c_str(), nullptr, 10));
			return parsed ? parsed : 120u;
		}();

		return value;
	}
#endif // MTL_DEBUG_LOGS

#if MTL_DEBUG_LOGS
	bool& tape_frozen()
	{
		return g_tape_frozen;
	}

#if MTL_DEBUG_LOGS
	bool& dump_pending()
	{
		return g_dump_pending;
	}

	void watchdog_start()
	{
		if (g_watchdog.joinable())
		{
			return;
		}

		g_watchdog_stop = false;
		mtl::diagnostic_watchdog_gap = false;
		mtl::diagnostic_watchdog_last_flip = probe::now_ns();
		g_watchdog = std::thread(watchdog_main);
	}

	void watchdog_finish()
	{
		if (!g_watchdog.joinable())
		{
			return;
		}

		g_watchdog_stop = true;
		g_watchdog.join();
	}

	void watchdog_stamp()
	{
		mtl::diagnostic_watchdog_last_flip = probe::now_ns();
	}
#endif // MTL_DEBUG_LOGS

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
#endif // MTL_DEBUG_LOGS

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

#if MTL_DEBUG_LOGS
	bool active()
	{
		return probe::at_least(5) && mtl::diagnostic_frame_index <= g_last_frame;
	}
#endif // MTL_DEBUG_LOGS

#if MTL_DEBUG_LOGS
	// Every F12 press is a manual sample.  The first press opens the window; a
	// press while it is open *extends* it to `press + capture_frame_count`
	// instead of starting a second dump, so a burst of presses produces one
	// continuous capture with a marker per press and no duplicated snapshot.
	bool arm_window(const char* reason, bool manual)
	{
		if (!probe::at_least(5))
		{
			return false;
		}

		if (!manual && ((g_windows >= window_limit) ||
			(mtl::diagnostic_frame_index <= g_last_frame) ||
			(mtl::diagnostic_frame_index < g_gap_until)))
		{
			return false;
		}

		const u64 first_frame = mtl::diagnostic_frame_index + (manual ? 1u : 0u);
		const u64 last_frame = first_frame + probe::capture_frame_count() - 1;

		if (g_armed)
		{
			// A press inside the window is the user pointing again.  Extend the
			// window, give this press its own sampled-image budget, and leave the
			// ring history alone: it is already being written frame by frame.
			if (last_frame > g_last_frame)
			{
				g_last_frame = last_frame;
			}

			reset_window_budgets();
			g_snapshot_end = mtl::diagnostic_present_index + probe::capture_frame_count();

			MTL_NOTE(2, "Metal 4: probe capture press %s at frame %llu, extended to %llu, %.3f s",
				reason, static_cast<unsigned long long>(mtl::diagnostic_frame_index),
				static_cast<unsigned long long>(g_last_frame), probe::elapsed_seconds());
			return true;
		}

		g_last_frame = last_frame;
		g_gap_until = g_last_frame + window_gap_frames;
		g_armed = true;
		g_dump_pending = true;
		++g_windows;
		rsx::diagnostic_capture_window() = true;
		reset_window_budgets();
		tape_freeze();
		g_snapshot_end = mtl::diagnostic_present_index + probe::capture_frame_count();

		MTL_NOTE(2, "Metal 4: probe capture %u armed by %s at frame %llu, window %llu..%llu, %.3f s",
			g_windows, reason,
			static_cast<unsigned long long>(mtl::diagnostic_frame_index),
			static_cast<unsigned long long>(first_frame),
			static_cast<unsigned long long>(g_last_frame),
			probe::elapsed_seconds());
		return true;
	}
#endif // MTL_DEBUG_LOGS

#if MTL_DEBUG_LOGS
	// The rolling pixel tape (MTL_PROBE_TAPE) and the flush that reads it back.
	// It lives here with the window because the freeze above and the flush below
	// are two halves of one ring: a capture key stops the writes, the flip drains
	// them.
	struct diagnostic_tape_slot
	{
		MTL::Buffer* buffer = nullptr;
		u64 capacity = 0;
		u32 width = 0;
		u32 height = 0;
		u32 row_pitch = 0;
		u32 address = 0;
		u32 draw = 0;
		u32 unit = 0;
		u32 stream = 0;
		u64 frame = 0;
		bool present = false;
		bool copy = false;
		bool valid = false;
	};

	constexpr u32 diagnostic_tape_feedback_streams = 8;
	constexpr u32 diagnostic_tape_streams = 1 + diagnostic_tape_feedback_streams;
	constexpr u64 diagnostic_tape_byte_limit = 512ull * 1024ull * 1024ull;
	// The tape's own allocations are bounded too: a post-chain feedback image is a
	// full 1280x720 or 1408x768 target, and eight streams times the ring depth of
	// those is more than the run should take.  A slot above the bound is skipped
	// with one notice; the present stream and the smaller units still arrive.
	constexpr u64 diagnostic_tape_allocation_limit = 448ull * 1024ull * 1024ull;
	// A taped image larger than this is not part of the game's frame; skipping it
	// keeps a pathological guest extent from sizing a persistent buffer.
	constexpr u32 diagnostic_tape_max_dimension = 2048;
	std::vector<diagnostic_tape_slot> diagnostic_tape;
	bool& diagnostic_tape_frozen = mtl::capture::tape_frozen();
	u64 diagnostic_tape_bytes = 0;
	u64 diagnostic_tape_allocated = 0;
	u32 diagnostic_tape_dumps = 0;
	bool diagnostic_tape_budget_reported = false;
	bool diagnostic_tape_allocation_reported = false;

	diagnostic_tape_slot* diagnostic_tape_slot_for(u64 frame, u32 stream)
	{
		const u32 depth = probe::tape_depth();

		if (!depth || stream >= diagnostic_tape_streams)
		{
			return nullptr;
		}

		if (diagnostic_tape.empty())
		{
			diagnostic_tape.resize(static_cast<usz>(depth) * diagnostic_tape_streams);
		}

		return &diagnostic_tape[static_cast<usz>(frame % depth) * diagnostic_tape_streams + stream];
	}

	bool diagnostic_tape_reserve(diagnostic_tape_slot& slot, u64 length, resource_manager& resources)
	{
		if (slot.buffer && slot.capacity >= length)
		{
			return true;
		}

		// A slot that grows replaces its buffer rather than failing: the present
		// stream starts at the boot resolution and later the game presents at its
		// own, and a feedback stream's first image can be a small scratch target
		// while the post chain's input is a full 1280x720 frame.  The old buffer is
		// deferred, not freed, so a copy already queued into it stays valid.
		const u64 capacity = utils::align(length, 0x1000);

		if (diagnostic_tape_allocated + capacity > diagnostic_tape_allocation_limit)
		{
			if (!diagnostic_tape_allocation_reported)
			{
				diagnostic_tape_allocation_reported = true;
				MTL_NOTE_WITNESS(5, "Metal 4: pixel tape allocation %llu bytes exhausted; later images are skipped",
					static_cast<unsigned long long>(diagnostic_tape_allocation_limit));
			}

			return false;
		}

		MTL::Buffer* buffer = resources.new_buffer(capacity, MTL::StorageModeShared);

		if (!buffer)
		{
			return false;
		}

		resources.make_persistent(buffer);

		if (slot.buffer)
		{
			diagnostic_tape_allocated -= slot.capacity;
			resources.defer_release(slot.buffer);
		}

		slot.buffer = buffer;
		slot.capacity = capacity;
		diagnostic_tape_allocated += capacity;
		return true;
	}

	void diagnostic_tape_copy(command_recorder& recorder, resource_manager& resources, MTL::Texture* image,
		u32 address, u32 draw, u32 unit, u64 frame, u32 stream, bool present, bool copy)
	{
		if (!probe::tape_depth() || !image)
		{
			return;
		}

		const u32 width = static_cast<u32>(image->width());
		const u32 height = static_cast<u32>(image->height());
		const MTL::PixelFormat format = image->pixelFormat();

		// The tape is a byte-for-byte record of the colour targets, so only the
		// four-byte layouts are taped; a packed or compressed image would need its
		// block geometry and is not part of the post chain.
		if (!width || !height || width > diagnostic_tape_max_dimension || height > diagnostic_tape_max_dimension ||
			image->sampleCount() != 1 ||
			(format != MTL::PixelFormat::PixelFormatBGRA8Unorm && format != MTL::PixelFormat::PixelFormatRGBA8Unorm))
		{
			return;
		}

		diagnostic_tape_slot* slot = diagnostic_tape_slot_for(frame, stream);

		if (!slot)
		{
			return;
		}

		const u32 row_pitch = utils::align(width * 4u, 0x100);
		const u64 length = static_cast<u64>(row_pitch) * height;

		if (!diagnostic_tape_reserve(*slot, length, resources))
		{
			return;
		}

		MTL4::ComputeCommandEncoder* encoder = recorder.open_compute();

		if (!encoder)
		{
			return;
		}

		emit_queue_barrier(encoder, barrier_spec{ all_write_stages, MTL::StageBlit, MTL4::VisibilityOptionDevice, true });
		encoder->copyFromTexture(image, 0, 0, MTL::Origin::Make(0, 0, 0), MTL::Size::Make(width, height, 1),
			slot->buffer, 0, row_pitch, row_pitch * height);
		recorder.close_encoder();

		slot->width = width;
		slot->height = height;
		slot->row_pitch = row_pitch;
		slot->address = address;
		slot->draw = draw;
		slot->unit = unit;
		slot->stream = stream;
		slot->frame = frame;
		slot->present = present;
		slot->copy = copy;
		slot->valid = true;
	}


	void diagnostic_tape_flush(command_recorder& recorder)
	{
		if (!diagnostic_tape_frozen)
		{
			return;
		}

		diagnostic_tape_frozen = false;

		// The copies are still queued, so one wait makes every slot readable.
		recorder.flush_for_readback();

		// The two readings below run on the bytes that were just made CPU-visible.
		// They cost nothing on the GPU and are what makes the tape a verdict rather
		// than a pile of files: the present timeline names the flicker frames, and
		// the sample tally says whether a feedback copy held black before its draw.
		const auto slot_bytes = [](const diagnostic_tape_slot& slot) -> const u8*
		{
			return slot.buffer ? static_cast<const u8*>(slot.buffer->contents()) : nullptr;
		};

		const auto count_pixels = [&](const diagnostic_tape_slot& slot, u32& black, u32& dark)
		{
			black = 0;
			dark = 0;

			const u8* bytes = slot_bytes(slot);

			if (!bytes)
			{
				return;
			}

			for (u32 y = 0; y < slot.height; ++y)
			{
				const u8* row = bytes + static_cast<u64>(y) * slot.row_pitch;

				for (u32 x = 0; x < slot.width; ++x)
				{
					const u8* pixel = row + x * 4u;

					if (!pixel[0] && !pixel[1] && !pixel[2])
					{
						++black;
						++dark;
					}
					else if (std::max({ pixel[0], pixel[1], pixel[2] }) <= 16)
					{
						++dark;
					}
				}
			}
		};

		for (diagnostic_tape_slot& slot : diagnostic_tape)
		{
			if (!slot.valid || !slot.buffer || slot.present)
			{
				continue;
			}

			u32 black = 0;
			u32 dark = 0;
			count_pixels(slot, black, dark);

			MTL_NOTE_WITNESS(5, "Metal 4: tape sample frame %llu draw %u unit %u addr 0x%x %ux%u path %s, black %u dark %u of %u",
				static_cast<unsigned long long>(slot.frame), slot.draw, slot.unit, slot.address,
				slot.width, slot.height, slot.copy ? "copy" : "live",
				black, dark, slot.width * slot.height);
		}

		// EXCISE-BEGIN tape-detail allow-control-flow: the tape arm returns before the draw is taped
		// TODO(excise): level 5; per-region detail energy for every taped slot, so
		// the residual blur (H8) is attributed by comparing the world colour target
		// with the present of the same frame.  Energy is the mean absolute luma
		// gradient (horizontal plus vertical), reported for the left/right and
		// top/bottom halves of the slot.  A sharp world target with a low-energy
		// present means the blur is added between them; both low means the world
		// draw itself is soft.  CPU-only on bytes already made visible by the wait
		// above, so no GPU work and no extra copy.
		for (const diagnostic_tape_slot& slot : diagnostic_tape)
		{
			if (!slot.valid || !slot.buffer || slot.width < 2 || slot.height < 2)
			{
				continue;
			}

			const u8* bytes = slot_bytes(slot);

			if (!bytes)
			{
				continue;
			}

			const auto energy = [&](u32 xa, u32 xb, u32 ya, u32 yb) -> f64
			{
				if (xb <= xa + 1 || yb <= ya)
				{
					return 0.0;
				}

				u64 sum = 0;
				u64 count = 0;

				for (u32 y = ya; y < yb; ++y)
				{
					const u8* row = bytes + static_cast<u64>(y) * slot.row_pitch;

					for (u32 x = xa; x + 1 < xb; ++x)
					{
						const u8* p = row + x * 4u;
						const u8* q = row + (x + 1) * 4u;
						sum += static_cast<u64>(std::abs((q[0] + q[1] + q[2]) - (p[0] + p[1] + p[2])));
						++count;
					}
				}

				for (u32 y = ya; y + 1 < yb; ++y)
				{
					const u8* row = bytes + static_cast<u64>(y) * slot.row_pitch;
					const u8* next = row + slot.row_pitch;

					for (u32 x = xa; x < xb; ++x)
					{
						const u8* p = row + x * 4u;
						const u8* q = next + x * 4u;
						sum += static_cast<u64>(std::abs((q[0] + q[1] + q[2]) - (p[0] + p[1] + p[2])));
						++count;
					}
				}

				return count ? static_cast<f64>(sum) / count : 0.0;
			};

			const u32 mid_x = slot.width / 2;
			const u32 mid_y = slot.height / 2;
			const f64 left = energy(0, mid_x, 0, slot.height);
			const f64 right = energy(mid_x, slot.width, 0, slot.height);
			const f64 top = energy(0, slot.width, 0, mid_y);
			const f64 bottom = energy(0, slot.width, mid_y, slot.height);

			MTL_NOTE_WITNESS(5, "Metal 4: tape detail frame %llu draw %u unit %u addr 0x%x %ux%u kind %s %s left %.3f right %.3f top %.3f bottom %.3f",
				static_cast<unsigned long long>(slot.frame), slot.draw, slot.unit, slot.address,
				slot.width, slot.height, slot.present ? "present" : "sample",
				slot.copy ? "copy" : "live", left, right, top, bottom);
		}
		// EXCISE-END tape-detail

		// The present stream in frame order.  A newly-black pixel is the defect's
		// own signature: it is pure #000000 now and was not pure black in the
		// previous presented frame.  The count, the bounding box and the busiest
		// 16x16 cell locate the flicker without a configured rect, and the line is
		// printed for the frames before the key press, which no per-draw probe ever
		// reaches.
		{
			std::vector<const diagnostic_tape_slot*> presents;

			for (const diagnostic_tape_slot& slot : diagnostic_tape)
			{
				if (slot.valid && slot.buffer && slot.present)
				{
					presents.push_back(&slot);
				}
			}

			std::sort(presents.begin(), presents.end(), [](const diagnostic_tape_slot* a, const diagnostic_tape_slot* b)
			{
				return a->frame < b->frame;
			});

			// EXCISE-BEGIN tape-class allow-control-flow: the tape arm returns before the draw is taped
			// TODO(excise): level 5; per-present class verdict.  The strobe's
			// three states are separable on the presented bytes alone (exact
			// black, exact white, transitional) and the class sequence is what
			// scores a run: the oracle succeeds when every present is
			// `mixed`/lit and no `black`/`white` remains.  Sampling is bounded
			// to 4096 pixels per present and the pixels are already CPU-visible
			// after the wait above, so this adds no GPU work.
			for (const diagnostic_tape_slot* slot : presents)
			{
				const u8* bytes = slot_bytes(*slot);

				if (!bytes)
				{
					continue;
				}

				const u64 total = static_cast<u64>(slot->width) * slot->height;
				const u32 stride = static_cast<u32>(std::max<u64>(1, total / 4096));
				u64 sum = 0;
				u32 peak = 0;
				u32 pure_black = 0;
				u32 pure_white = 0;
				u32 dark = 0;
				u32 sampled = 0;

				for (u64 index = 0; index < total; index += stride)
				{
					const u32 x = static_cast<u32>(index % slot->width);
					const u32 y = static_cast<u32>(index / slot->width);
					const u8* pixel = bytes + static_cast<u64>(y) * slot->row_pitch + x * 4u;
					const u32 r = pixel[0];
					const u32 g = pixel[1];
					const u32 b = pixel[2];
					const u32 hi = std::max({ r, g, b });

					sum += r + g + b;
					peak = std::max(peak, hi);
					pure_black += (r | g | b) == 0 ? 1u : 0u;
					pure_white += (r & g & b) == 255 ? 1u : 0u;
					dark += hi <= 16 ? 1u : 0u;
					++sampled;
				}

				if (!sampled)
				{
					continue;
				}

				const f64 mean = static_cast<f64>(sum) / (sampled * 3.0);
				const f64 black_frac = static_cast<f64>(pure_black) / sampled;
				const f64 white_frac = static_cast<f64>(pure_white) / sampled;
				const f64 dark_frac = static_cast<f64>(dark) / sampled;
				const char* class_name = (black_frac >= 0.90) ? "black"
					: (white_frac >= 0.90) ? "white"
					: (dark_frac >= 0.90) ? "dark"
					: "mixed";

				MTL_NOTE_WITNESS(5, "Metal 4: tape class frame %llu addr 0x%x %ux%u path %s %s mean %.1f peak %u black %.3f white %.3f dark %.3f sampled %u",
					static_cast<unsigned long long>(slot->frame), slot->address, slot->width, slot->height,
					slot->copy ? "copy" : "live", class_name, mean, peak,
					black_frac, white_frac, dark_frac, sampled);
			}
			// EXCISE-END tape-class

			for (usz index = 1; index < presents.size(); ++index)
			{
				const diagnostic_tape_slot& now = *presents[index];
				const diagnostic_tape_slot& before = *presents[index - 1];

				if (now.width != before.width || now.height != before.height || now.frame <= before.frame)
				{
					continue;
				}

				const u8* now_bytes = slot_bytes(now);
				const u8* before_bytes = slot_bytes(before);

				if (!now_bytes || !before_bytes)
				{
					continue;
				}

				u32 newly_black = 0;
				u32 newly_dark = 0;
				u32 x0 = now.width;
				u32 y0 = now.height;
				u32 x1 = 0;
				u32 y1 = 0;
				u32 cell_x = 0;
				u32 cell_y = 0;
				u32 cell_count = 0;
				// One counter per 16x16 cell of the whole taped image.  A 2048
				// square is the largest the tape accepts, so 128 by 128 cells covers
				// every slot; sizing this to the old 16 by 16 grid silently ignored
				// everything right of or below x=255.
				const u32 cell_columns = (now.width + 15u) / 16u;
				u32 cells[128 * 128] = {};

				for (u32 y = 0; y < now.height; ++y)
				{
					const u8* now_row = now_bytes + static_cast<u64>(y) * now.row_pitch;
					const u8* before_row = before_bytes + static_cast<u64>(y) * before.row_pitch;

					for (u32 x = 0; x < now.width; ++x)
					{
						const u8* now_pixel = now_row + x * 4u;
						const u8* before_pixel = before_row + x * 4u;

						const bool now_black = !now_pixel[0] && !now_pixel[1] && !now_pixel[2];
						const bool before_black = !before_pixel[0] && !before_pixel[1] && !before_pixel[2];

						const bool now_dark = now_black || std::max({ now_pixel[0], now_pixel[1], now_pixel[2] }) <= 16;
						const bool before_dark = before_black || std::max({ before_pixel[0], before_pixel[1], before_pixel[2] }) <= 16;

						if (!now_black || before_black)
						{
							if (!now_dark || before_dark)
							{
								continue;
							}

							++newly_dark;
							continue;
						}

						++newly_black;
						++newly_dark;

						if (x < x0) x0 = x;
						if (y < y0) y0 = y;
						if (x > x1) x1 = x;
						if (y > y1) y1 = y;

						const u32 cell = (y / 16u) * cell_columns + (x / 16u);
						if (cell < std::size(cells) && ++cells[cell] > cell_count)
						{
							cell_count = cells[cell];
							cell_x = x & ~15u;
							cell_y = y & ~15u;
						}
					}
				}

				if (newly_black || (newly_dark >= 64))
				{
					char bbox[64] = "-";

					if (newly_black)
					{
						std::snprintf(bbox, sizeof(bbox), "%u,%u %ux%u", x0, y0,
							x1 >= x0 ? x1 - x0 + 1 : 0u, y1 >= y0 ? y1 - y0 + 1 : 0u);
					}

					MTL_NOTE_WITNESS(5, "Metal 4: tape present frame %llu vs %llu %ux%u, newly-black %u bbox %s, newly-dark %u, worst cell %u,%u n=%u",
						static_cast<unsigned long long>(now.frame), static_cast<unsigned long long>(before.frame),
						now.width, now.height, newly_black, bbox, newly_dark, cell_x, cell_y, cell_count);
				}
			}
		}

		// Present frames are the flicker timeline and are written first.  A sample
		// stream can be a full-size target, and the disk budget is one pool: if the
		// samples filled it first, a later press would lose the very presents that
		// prove the frame.  The loop therefore makes two passes, present then sample.
		const auto write_slot = [&](diagnostic_tape_slot& slot)
		{
			if (!slot.valid || !slot.buffer)
			{
				return;
			}

			const u8* bytes = slot_bytes(slot);

			if (!bytes)
			{
				slot.valid = false;
				return;
			}

			const u32 row_bytes = slot.width * 4u;
			const u64 file_bytes = static_cast<u64>(row_bytes) * slot.height;

			// The measurement above always runs; only the file write is budgeted, so
			// a full budget still leaves the timeline in the log.
			if (diagnostic_tape_bytes + file_bytes > diagnostic_tape_byte_limit)
			{
				if (!diagnostic_tape_budget_reported)
				{
					diagnostic_tape_budget_reported = true;
					MTL_NOTE_WITNESS(5, "Metal 4: pixel tape budget %llu bytes exhausted; remaining slots are dropped",
						static_cast<unsigned long long>(diagnostic_tape_byte_limit));
				}

				slot.valid = false;
				return;
			}

			char path[1024];
			std::snprintf(path, sizeof(path), "%s/host-tape-f%llu-%s-s%u-d%u-u%u-addr%x-%ux%u.bin",
				probe::dump_directory(), static_cast<unsigned long long>(slot.frame),
				slot.present ? "present" : "sample", slot.stream, slot.draw, slot.unit, slot.address, slot.width, slot.height);

			if (std::FILE* out = std::fopen(path, "wb"))
			{
				for (u32 y = 0; y < slot.height; ++y)
				{
					std::fwrite(bytes + static_cast<u64>(y) * slot.row_pitch, 1, row_bytes, out);
				}

				std::fclose(out);
				diagnostic_tape_bytes += file_bytes;
				++diagnostic_tape_dumps;
			}

			slot.valid = false;
		};

		std::error_code directory_error;
		std::filesystem::create_directories(probe::dump_directory(), directory_error);

		for (diagnostic_tape_slot& slot : diagnostic_tape)
		{
			if (slot.present)
			{
				write_slot(slot);
			}
		}

		for (diagnostic_tape_slot& slot : diagnostic_tape)
		{
			if (!slot.present)
			{
				write_slot(slot);
			}
		}

		MTL_NOTE_WITNESS(5, "Metal 4: pixel tape dumped %u slot(s), %llu bytes total, %llu bytes allocated",
			diagnostic_tape_dumps, static_cast<unsigned long long>(diagnostic_tape_bytes),
			static_cast<unsigned long long>(diagnostic_tape_allocated));
	}
#endif // MTL_DEBUG_LOGS
}

#endif // RSX_ENABLE_METAL4
