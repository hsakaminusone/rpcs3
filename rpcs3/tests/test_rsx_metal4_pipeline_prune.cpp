#include "stdafx.h"

#include "Emu/RSX/MTL/MTLAvailability.h"

#ifdef RSX_ENABLE_METAL4

#include <gtest/gtest.h>

#include "Emu/RSX/MTL/MTLPipelineCacheFiles.h"

#include <chrono>
#include <filesystem>
#include <fstream>

// Pipeline-list pruning must only remove stale "v<N>" folders of this backend.
// Directory enumeration yields "." and ".."; removing either would delete the
// pipeline directory itself and every sibling pipeline cache (including the
// other backends').

namespace
{
	struct prune_fixture
	{
		std::filesystem::path root;
		std::filesystem::path metal;
		std::filesystem::path vulkan;

		prune_fixture()
		{
			root = std::filesystem::temp_directory_path() /
				("rpcs3_pipeline_prune_" +
					std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
			metal = root / "metal";
			vulkan = root / "vulkan";

			std::filesystem::create_directories(metal / "v4");
			std::filesystem::create_directories(metal / "v5");
			std::filesystem::create_directories(metal / "v5x");
			std::filesystem::create_directories(metal / "notes");
			std::filesystem::create_directories(vulkan);
			std::ofstream(metal / "v3") << "not a directory";

			// Content inside the stale folder, so removal has something to delete.
			std::ofstream(metal / "v4" / "list.bin") << "stale";
		}

		~prune_fixture()
		{
			std::error_code ec;
			std::filesystem::remove_all(root, ec);
		}
	};
}

TEST(MTLPipelinePrune, RemovesOnlyStaleVersionFolders)
{
	prune_fixture fix;

	const usz removed = mtl::prune_pipeline_list_folders(fix.metal.string(), "v5");

	EXPECT_EQ(removed, 1u);
	EXPECT_FALSE(std::filesystem::exists(fix.metal / "v4"));
}

TEST(MTLPipelinePrune, KeepsCurrentVersionAndForeignFolders)
{
	prune_fixture fix;

	mtl::prune_pipeline_list_folders(fix.metal.string(), "v5");

	// The directory itself survives ("." and ".." are never removal candidates).
	EXPECT_TRUE(std::filesystem::is_directory(fix.metal));
	// The kept version, a non-numeric suffix folder, an unrelated folder and a
	// regular file named like a version all survive.
	EXPECT_TRUE(std::filesystem::is_directory(fix.metal / "v5"));
	EXPECT_TRUE(std::filesystem::is_directory(fix.metal / "v5x"));
	EXPECT_TRUE(std::filesystem::is_directory(fix.metal / "notes"));
	EXPECT_TRUE(std::filesystem::is_regular_file(fix.metal / "v3"));
	// The sibling backend cache survives.
	EXPECT_TRUE(std::filesystem::is_directory(fix.vulkan));
}

TEST(MTLPipelinePrune, MissingDirectoryRemovesNothing)
{
	EXPECT_EQ(mtl::prune_pipeline_list_folders("/nonexistent/rpcs3/metal", "v5"), 0u);
}

#endif
