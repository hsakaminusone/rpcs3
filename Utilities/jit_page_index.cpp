#include "jit_page_index.h"

namespace jit_page
{
namespace
{
	atomic_t<u64> g_epoch{ 1 };
}

u64 epoch() noexcept
{
	return g_epoch;
}

u64 note_invalidated(u32 /*addr*/, u32 /*size*/)
{
	return ++g_epoch;
}

u64 note_invalidated_all()
{
	return ++g_epoch;
}

void reset()
{
	g_epoch = 1;
}
} // namespace jit_page
