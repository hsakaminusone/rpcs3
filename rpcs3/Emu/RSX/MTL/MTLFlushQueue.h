// R8: the deferred flush queue.  A guest write into a range the texture cache
// owns faults on the protected page, and the guest bytes are canonical, so the
// dirty sections must reach guest memory before the faulting instruction is
// retried.  The fault runs on the guest thread and the flush needs an encoder,
// so the faulting thread posts the request, raises the backend interrupt and
// waits (GLGSRender.cpp:1298-1307, :1385-1396).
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

// metal-cpp must be reached before GSRender.h (see MTLGSRender.cpp); the
// renderer's own header carries the class this type nests in.
#include "MTLGSRender.h"
#include "MTLTextureCache.h"

#include <list>
#include <mutex>

namespace mtl
{
	struct MTLGSRender::flush_queue
	{
		struct request
		{
			texture_cache::thrashed_set sections;
			bool invalidate_samplers = false;

			atomic_t<bool> processed = false;
			volatile bool received = false;

			void producer_wait()
			{
				utils::spin_wait(processed, [](bool v) { return v; });
				received = true;
			}
		};

		std::list<request> pending;
		std::mutex guard;
	};
}

#endif // RSX_ENABLE_METAL4
