#pragma once

#include "MTLDevice.h"

#ifdef RSX_ENABLE_METAL4

#include <atomic>

namespace mtl
{
	// R7: the backend's own counters.  They are deliberately plain atomics: the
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
		std::atomic<u64> gpu_waits{0};
		std::atomic<u64> wait_microseconds{0};
		std::atomic<u64> pass_restarts{0};
		std::atomic<u64> draws_skipped{0};
		std::atomic<u64> ring_drops{0};
		std::atomic<u64> draws_skipped_compiling{0};
		std::atomic<u64> interpreter_draws{0};
		std::atomic<u64> interpreter_refusals{0};
		std::atomic<u64> latched_failures{0};
		std::atomic<u64> upload_bytes{0};
		std::atomic<u64> readback_bytes{0};
		std::atomic<u64> memory_pressure_events{0};
		std::atomic<u64> section_evictions{0};
		std::atomic<u64> surfaces_freed{0};
		// L-29: guest mapping imports dropped by the LRU cap.  A non-zero value
		// means a title mapped more concurrent ranges than the cap, and the reads
		// that fall back to the window may see the stale-page limitation.
		std::atomic<u64> guest_import_evictions{0};

		static stats& get()
		{
			static stats instance;
			return instance;
		}

		void reset()
		{
			for (std::atomic<u64>* counter : {&render_encoders, &compute_encoders, &commits, &gpu_waits,
					 &wait_microseconds, &pass_restarts, &draws_skipped, &ring_drops, &draws_skipped_compiling,
					 &interpreter_draws, &interpreter_refusals, &latched_failures, &upload_bytes, &readback_bytes,
					 &memory_pressure_events, &section_evictions, &surfaces_freed, &guest_import_evictions})
			{
				counter->store(0, std::memory_order_relaxed);
			}
		}
	};

	// GPU capture (R7).  `frame` is compared with the frame counter; a matching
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
