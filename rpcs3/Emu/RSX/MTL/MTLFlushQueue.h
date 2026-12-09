// The deferred flush queue.  A guest write into a range the texture cache
// owns faults on the protected page, and the guest bytes are canonical, so the
// dirty sections must reach guest memory before the faulting instruction is
// retried.  The fault runs on the guest thread and the flush needs an encoder,
// so the faulting thread posts the request, raises the backend interrupt and
// waits.
//
// The wait is not an optimisation: the page keeps its protection until the flush
// completes, so a request that is never drained leaves the guest faulting on the
// same instruction forever.
//
// The type is a nested type of the renderer (it is private to the backend), but
// its definition has to be visible to both units that touch it: the draw path
// posts a request, the sync path drains it.
#pragma once

#include "MTLDevice.h"

#ifdef RSX_ENABLE_METAL4

// metal-cpp is reached before the renderer header here; that header carries
// the class this type nests in.
#include "MTLGSRender.h"
#include "MTLTextureCache.h"

#include "Emu/System.h"
#include "MTLTimeline.h"

#include <chrono>
#include <list>
#include <mutex>
#include <thread>

namespace mtl
{
	struct MTLGSRender::flush_queue
	{
		struct request
		{
			texture_cache::thrashed_set sections;
			bool invalidate_samplers = false;

			// Both flags cross threads, so both are atomic; `received` is read
			// under the queue lock and was a data race as a plain volatile.
			// `processed` is a word rather than a bool so the wait engine can
			// block on it and wake the instant the RSX thread services the
			// request: the engine's wait needs a 4-byte value.
			atomic_t<u32> processed = 0;
			atomic_t<bool> received = false;

			// Wait for the RSX thread to service the flush.  The common case
			// completes within microseconds, so spin briefly first; after that
			// block on the serviced flag through the shared bounded wait, in
			// two-second slices.  A lost device never services the request, and
			// a stopping emulator must not leave the guest thread asleep, so
			// either ends the wait and the caller takes its fault path instead
			// of retrying into a page that stays protected.
			bool producer_wait(const std::atomic<bool>& lost)
			{
				for (u32 spin = 0; spin < 4096 && !processed.load(); ++spin)
				{
					if (lost.load(std::memory_order_relaxed) || Emu.IsStopped())
					{
						return false;
					}

					utils::pause();
				}

				if (!processed.load())
				{
					const wait_backend backend
					{
						[this] { return processed.load() ? 1u : 0u; },
						[this](u64, u64 timeout_ms)
						{
							processed.wait(0, atomic_wait_timeout{timeout_ms * 1'000'000});
						},
						[&lost] { return lost.load(std::memory_order_relaxed); },
						[] { return Emu.IsStopped(); },
						[] { return std::chrono::steady_clock::now(); },
						nullptr
					};

					while (true)
					{
						switch (wait_for_value(backend, 1, 2))
						{
						case wait_status::signaled:
							break;

						case wait_status::lost:
						case wait_status::stopped:
							return false;

						case wait_status::timeout:
							// Only loss or emulator stop ends the wait; a merely
							// slow service renews the slice.
							continue;
						}

						break;
					}
				}

				received.store(true);
				return true;
			}
		};

		std::list<request> pending;
		std::mutex guard;
	};
}

#endif // RSX_ENABLE_METAL4
