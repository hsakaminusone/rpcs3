#include "stdafx.h"
#include "MTLPipelineCacheFiles.h"

#ifdef RSX_ENABLE_METAL4

#include "Utilities/File.h"

#include <algorithm>
#include <vector>

namespace mtl
{
	usz prune_pipeline_list_folders(const std::string& directory, const std::string& keep)
	{
		fs::dir entries(directory);

		if (!entries)
		{
			return 0;
		}

		std::vector<std::string> stale;

		for (auto&& entry : entries)
		{
			if (!entry.is_directory || entry.name == "." || entry.name == ".." || entry.name == keep)
			{
				continue;
			}

			// Only folders this backend created ("v" followed by digits) are ours to remove.
			const bool is_version_folder = entry.name.size() > 1 && entry.name[0] == 'v' &&
				std::all_of(entry.name.begin() + 1, entry.name.end(), [](char c) { return c >= '0' && c <= '9'; });

			if (!is_version_folder)
			{
				continue;
			}

			stale.push_back(directory + "/" + entry.name);
		}

		usz removed = 0;

		for (const std::string& path : stale)
		{
			if (fs::remove_all(path))
			{
				++removed;
			}
		}

		return removed;
	}
}

#endif
