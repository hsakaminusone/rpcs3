#include "stdafx.h"
#include <gtest/gtest.h>

#if defined(__APPLE__) && defined(ARCH_ARM64)

#include "Utilities/JIT.h"

#include <sys/mman.h>
#include <unistd.h>

// The write window is per-thread state toggled by pthread_jit_write_protect_np.
// enable_execute() must not reset the nesting count under a live scope, or the
// outer scope's decrement wraps and later guards never open the window again
// (every JIT write then faults).  Debug builds trap that caller bug with an
// ensure in enable_execute, so this test runs in release-config builds, where
// the count is kept and the window survives.
#ifdef NDEBUG

TEST(JitWriteGuard, EnableExecuteInsideLiveScopeKeepsNesting)
{
	const long page_size = ::sysconf(_SC_PAGESIZE);
	ASSERT_GT(page_size, 0);

	void* page = ::mmap(nullptr, static_cast<usz>(page_size), PROT_READ | PROT_WRITE,
		MAP_PRIVATE | MAP_ANONYMOUS | MAP_JIT, -1, 0);
	ASSERT_NE(page, MAP_FAILED);

	{
		jit_write_guard outer;
		jit_write_guard::enable_execute();
	}

	{
		jit_write_guard next;
		auto* byte = static_cast<u8*>(page);
		*byte = 0x42;
		EXPECT_EQ(*byte, 0x42);
	}

	EXPECT_EQ(::munmap(page, static_cast<usz>(page_size)), 0);
}

#endif
#endif
