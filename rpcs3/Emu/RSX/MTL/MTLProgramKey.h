#pragma once

// The interpreter block key.  It is a Metal-side cache key with no dependency
// on a device, a recorder or the frame resources, so it lives in its own header
// and can be unit-tested on its own.
#include "MTLAvailability.h"

#ifdef RSX_ENABLE_METAL4

#include "util/types.hpp"

#include <cstddef>

namespace mtl
{
	// H-7: the identity of an interpreter instruction block.  The block is copied
	// from live guest ucode and reused for the rest of the frame, so the key must
	// name every field the shader body reads from the block header.  The fields
	// are compared directly instead of being XOR-folded into one word, because a
	// folded key can cancel two distinct programs whose fields share bits.
	//
	// The ucode identity is 128-bit on purpose: `ucode_hash` is the shared
	// rotation-sum checksum, which is cheap but can cancel on distinct programs,
	// and `ucode_fingerprint` is the strong FNV-1a image computed beside it.  Both
	// come from the program metadata, so a draw pays nothing to build the key.
	struct interpreter_block_key
	{
		u64 ucode_hash = 0;
		u64 ucode_fingerprint = 0;
		u32 ucode_length = 0;
		u32 param0 = 0;
		u32 param1 = 0;
		u32 param2 = 0;
		u32 param3 = 0;

		bool operator==(const interpreter_block_key& other) const
		{
			return ucode_hash == other.ucode_hash && ucode_fingerprint == other.ucode_fingerprint &&
				ucode_length == other.ucode_length &&
				param0 == other.param0 && param1 == other.param1 &&
				param2 == other.param2 && param3 == other.param3;
		}
	};

	struct interpreter_block_key_hash
	{
		usz operator()(const interpreter_block_key& key) const
		{
			u64 h = key.ucode_hash ^ (static_cast<u64>(key.ucode_length) * 0x9e3779b97f4a7c15ull);
			h ^= key.ucode_fingerprint * 0xbf58476d1ce4e5b9ull;
			h ^= static_cast<u64>(key.param0) * 0x94d049bb133111ebull;
			h ^= static_cast<u64>(key.param1) * 0xd6e8feb86659fd93ull;
			h ^= static_cast<u64>(key.param2) * 0xa0761d6478bd642full;
			h ^= static_cast<u64>(key.param3) * 0xe7037ed1a0b428dbull;
			return static_cast<usz>(h ^ (h >> 32));
		}
	};
}

#endif // RSX_ENABLE_METAL4
