#pragma once

#include "MTLAvailability.h"

#ifdef RSX_ENABLE_METAL4

#include "util/types.hpp"

#include <string>

namespace mtl
{
	// Removes "v<N>" folders under `directory` other than `keep`.  Returns how
	// many were removed.  Only folders named "v" followed by digits are touched:
	// enumeration also yields "." and "..", and removing those would delete the
	// directory itself and everything beside it.
	usz prune_pipeline_list_folders(const std::string& directory, const std::string& keep);
}

#endif
