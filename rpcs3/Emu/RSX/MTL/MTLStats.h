#pragma once

#include "MTLDevice.h"

#ifdef RSX_ENABLE_METAL4

#include <array>
#include <atomic>

namespace mtl
{
	// The backend's own counters.  They are deliberately plain atomics: the
	// RSX thread increments and reads them, the diagnostics log prints them once
	// per second, and the performance overlay can show them without a lock.
	//
	// A counter is only added when a single site owns it, so a value means the
	// same thing in every run.  Counters that would need a hot-path branch to
	// update are not here: the encoder and commit counts already carry that
	// information.
	struct stats
	{
		std::atomic<u64> render_encoders{0};
		std::atomic<u64> compute_encoders{0};
		std::atomic<u64> commits{0};
		// Where the commits came from.  A pool wait means the slot hit the
		// command-buffer cap mid-frame; a readback commit splits the frame for a
		// copy a guest read waits on; a hint commit is the deadline-coalesced
		// request a ZCULL sync raises.
		std::atomic<u64> pool_waits{0};
		std::atomic<u64> readback_commits{0};
		std::atomic<u64> hint_commits{0};
		// Guest faults serviced by the deferred path (the fault could not
		// flush on the faulting thread) and texture read-backs a guest read
		// waited on.  A read-back count that grows without a new target means the
		// same section is being re-read every frame.
		std::atomic<u64> deferred_faults{0};
		std::atomic<u64> readbacks{0};
		std::atomic<u64> gpu_waits{0};
		// A bounded wait slice expired while the timeline could still advance.
		// A growing count is a slow GPU or a stuck drawable, not a lost device.
		std::atomic<u64> long_waits{0};
		std::atomic<u64> wait_microseconds{0};
		std::atomic<u64> pass_restarts{0};
		std::atomic<u64> draws_skipped{0};
		std::atomic<u64> ring_drops{0};
		std::atomic<u64> draws_skipped_compiling{0};
		std::atomic<u64> interpreter_draws{0};
		std::atomic<u64> interpreter_refusals{0};
		std::atomic<u64> latched_failures{0};
		std::atomic<u64> upload_bytes{0};
		// Upload-ring bytes by allocation tag ([texture, surface, clear,
		// convert]).  The split is what attributes a heavy frame.
		std::array<std::atomic<u64>, 4> upload_tag_bytes{};
		std::atomic<u64> readback_bytes{0};
		// The per-draw CPU work a release build can count without the
		// diagnostics: ring fills, encoder-state applications and argument-table
		// binds.  These are the three costs the target names.
		std::atomic<u64> env_uploads{0};
		std::atomic<u64> state_sets{0};
		std::atomic<u64> table_binds{0};
		std::atomic<u64> memory_pressure_events{0};
		std::atomic<u64> section_evictions{0};
		std::atomic<u64> surfaces_freed{0};
		// Guest mapping imports dropped by the LRU cap.  A non-zero value
		// means a title mapped more concurrent ranges than the cap, and the reads
		// that fall back to the window may see the stale-page limitation.
		std::atomic<u64> guest_import_evictions{0};
		// Format-table misses.  They are recoverable (the lookup substitutes
		// BGRA8), so the log line is bounded and the count is what tells a release
		// run that a title is sampling a layout the backend does not know.
		std::atomic<u64> unknown_surface_formats{0};
		std::atomic<u64> unknown_texture_formats{0};

		static stats& get()
		{
			static stats instance;
			return instance;
		}

		void reset()
		{
			for (std::atomic<u64>* counter : {&render_encoders, &compute_encoders, &commits, &gpu_waits,
					 &long_waits,
					 &wait_microseconds, &pass_restarts, &draws_skipped, &ring_drops, &draws_skipped_compiling,
					 &interpreter_draws, &interpreter_refusals, &latched_failures, &upload_bytes, &readback_bytes,
					 &memory_pressure_events, &section_evictions, &surfaces_freed, &guest_import_evictions,
					 &unknown_surface_formats, &unknown_texture_formats,
					 &env_uploads, &state_sets, &table_binds,
					 &pool_waits, &readback_commits, &hint_commits, &deferred_faults, &readbacks})
			{
				counter->store(0, std::memory_order_relaxed);
			}

			for (auto& counter : upload_tag_bytes)
			{
				counter.store(0, std::memory_order_relaxed);
			}
		}
	};

	// GPU capture.  `frame` is compared with the frame counter; a matching
	// frame is captured into a GPUTrace document under the cache directory when
	// Metal Capture is enabled in the app's Info.plist.  Zero disables it.
	// `RPCS3_MTL_CAPTURE=<frame>` overrides the setting so a capture can be taken
	// without editing the configuration.
	// EXCISE-BEGIN mtl-gpu-capture
	void capture_begin_frame(u64 frame, MTL::Device* device, MTL4::CommandQueue* queue);
	void capture_end_frame(u64 frame);
	bool capture_active();
	// EXCISE-END mtl-gpu-capture
}

#endif // RSX_ENABLE_METAL4
