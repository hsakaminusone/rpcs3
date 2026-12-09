#include "MTLStats.h"

#ifdef RSX_ENABLE_METAL4

#include "MTLInstrumentation.h"

#include "Emu/system_config.h"
#include "util/logs.hpp"

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <string>

namespace mtl
{
	// EXCISE-BEGIN mtl-gpu-capture allow-control-flow: the capture arm returns before the frame is encoded
		// One capture per run.  Starting a second capture without stopping the
		// first is an error the manager reports, and a hotkey that fires twice must
		// not spam it.
		std::atomic<bool> g_capture_done{false};
		std::atomic<u64> g_capture_frame{~0ull};

		u64 configured_capture_frame()
		{
			// The environment is read once.  This used to run getenv on every
			// presented frame, which is a shipping hot path for a developer knob.
			static const u64 from_env = []() -> u64
			{
				if (const char* text = std::getenv("RPCS3_MTL_CAPTURE"))
				{
					const unsigned long long value = std::strtoull(text, nullptr, 10);
					return value ? static_cast<u64>(value) : 0;
				}

				return 0;
			}();

							return from_env;
			}

		void capture_begin_frame(u64 frame, MTL::Device* device, MTL4::CommandQueue* queue)
	{
		if (g_capture_done.load(std::memory_order_acquire) || !device || !queue)
		{
			return;
		}

		u64 target = configured_capture_frame();

		// Renderdoc Compatibility arms the capture for the next presented
		// frame: there is no Renderdoc injection on Metal, so the setting
		// captures through the Metal capture manager instead, once.
		if (!target && g_cfg.video.renderdoc_compatiblity.get())
		{
			target = frame;
		}

		if (!target || target != frame)
		{
			return;
		}

		if (g_capture_frame.exchange(frame, std::memory_order_acq_rel) == frame)
		{
			return;
		}

		NS::AutoreleasePool* pool = NS::AutoreleasePool::alloc()->init();

		MTL::CaptureManager* manager = MTL::CaptureManager::sharedCaptureManager();

		MTL::CaptureDescriptor* descriptor = MTL::CaptureDescriptor::alloc()->init();
		descriptor->setCaptureObject(static_cast<NS::Object*>(queue));
		descriptor->setDestination(MTL::CaptureDestinationGPUTraceDocument);

		// startCapture fails if the destination directory does not exist, and the
		// default is a temporary path that is never created by the dumps.
		std::error_code directory_error;
		std::filesystem::create_directories(probe::dump_directory(), directory_error);

		// Built as a path, not as a prefix: dump_directory() has no trailing
		// separator, so the old `%smetal-frame-` wrote the trace beside the dump
		// directory instead of inside it.
		const std::filesystem::path trace_path = std::filesystem::path(probe::dump_directory()) /
		                                         fmt::format("metal-frame-%llu.gputrace", static_cast<unsigned long long>(frame));
		const std::string path = trace_path.string();
		NS::String* path_string = NS::String::string(path.c_str(), NS::UTF8StringEncoding);
		NS::URL* url = NS::URL::fileURLWithPath(path_string);
		descriptor->setOutputURL(url);

		NS::Error* error = nullptr;

		if (!manager->startCapture(descriptor, &error))
		{
			const char* message = (error && error->localizedDescription()) ? error->localizedDescription()->utf8String() : "unknown";
			rsx_log.error("Metal 4: GPU capture could not start: %s", message);
			g_capture_done.store(true, std::memory_order_release);
		}
		else
		{
			rsx_log.notice("Metal 4: GPU capture started for frame %llu, writing %s",
				static_cast<unsigned long long>(frame), path);
		}

		descriptor->release();
		pool->release();
	}

	void capture_end_frame(u64 frame)
	{
		if (g_capture_frame.load(std::memory_order_acquire) != frame)
		{
			return;
		}

		MTL::CaptureManager* manager = MTL::CaptureManager::sharedCaptureManager();

		if (manager->isCapturing())
		{
			manager->stopCapture();
			rsx_log.notice("Metal 4: GPU capture stopped for frame %llu", static_cast<unsigned long long>(frame));
		}

		g_capture_done.store(true, std::memory_order_release);
	}

	bool capture_active()
	{
		return MTL::CaptureManager::sharedCaptureManager()->isCapturing();
	}
	// EXCISE-END mtl-gpu-capture
}

#endif // RSX_ENABLE_METAL4
