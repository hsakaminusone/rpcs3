#pragma once

#include "util/types.hpp"
#include "util/atomic.hpp"

// The invalidation epoch for compiled guest code.
//
// A reader that observes the same epoch twice knows that nothing it cached in
// between was invalidated, which is what a cached link needs before it can be
// trusted.  Every guest code change and every module release bumps the epoch
// exactly once.  There is deliberately no per-page coverage here: invalidation
// is whole-module today, so a coverage map would be maintained overhead with
// no reader.  The epoch is a plain counter read without a lock.
//
// No reader exists at the moment: the indirect-branch cache that compared
// epoch() on every hit was removed because the table load it fronted was
// already a single load.  The counter is kept, and still bumped on every
// invalidation, because the per-block link cache that replaces it is the only
// way a cached host entry can be trusted across a module release, and it will
// validate against this.  Until then a bump costs one atomic increment.
namespace jit_page
{
	// Record that guest code changed.  Bumps the epoch once.  Returns the
	// epoch after the bump.  The range does not narrow the invalidation:
	// whole modules are dropped, so the epoch is the whole mechanism.
	u64 note_invalidated(u32 addr, u32 size);

	// Bump the epoch for an invalidation that is not confined to a range, such
	// as a compiled module being released.  The epoch is global, so this
	// invalidates every cached link, which is what a module removal needs:
	// the code a link points into is about to be freed.  Returns the epoch
	// after the bump.
	u64 note_invalidated_all();

	// Current epoch.  Every invalidation bumps it exactly once.
	u64 epoch() noexcept;

	// Reset the epoch.  Used by the emulator reset path and by tests.
	void reset();
}
