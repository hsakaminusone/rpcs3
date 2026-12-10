#pragma once

#include <vector>

#include "util/types.hpp"

// Code-space reuse (§8.5.1).
//
// Not wired into the recompiler, and unsafe to wire until a quiescent-state
// scheme proves no PPU thread is currently executing inside the old chunk:
// the epoch below tracks cached links, not a running thread.  This file
// builds only behind the native-tier switch.
//
// With per-page invalidation a recompiled block needs a home, and unmapping one
// per recompile is both slow and hostile to the instruction cache. Compiled code
// is therefore allocated in fixed chunks and a chunk is reused in place, never
// unmapped, until the module is unloaded.
//
// A chunk may only be reused when nothing can still be executing in it. That is
// what the epoch from the page index is for: the epoch is global and every code
// change bumps it, so a chunk that was last written before the caller's epoch has
// had every link into it invalidated by that bump.  That is the whole guarantee:
// it covers the links, not just the chunk's own last writer.
//
// Reuse preserves no code.  The caller must publish every byte it writes into a
// reused chunk (write, then the icache flush at the publish point) exactly as it
// does for a fresh one.
namespace jit_code_space
{
	constexpr usz chunk_size = 64 * 1024;

	// Register a chunk as belonging to this space. Its initial epoch is 0, so it
	// is immediately reusable by any caller.  Registering the same base twice is
	// rejected: the second slot would never be released and would leak its
	// liveness to every later acquire.
	void add(u8* base);

	// Take a free chunk whose last writer is older than `epoch`, oldest first.
	// Returns nullptr when every chunk is live or too new; the caller then
	// allocates a new chunk and registers it.  `epoch` must be the page index's
	// current epoch, taken after the invalidation that freed the code.
	u8* acquire(u64 epoch);

	// Return a chunk, stamped with the epoch the caller observed when it stopped
	// using it.
	void release(u8* base, u64 epoch);

	usz live_count();
	usz free_count();

	// Forget every chunk. Used by the module unload path and by tests.
	void reset();
}
