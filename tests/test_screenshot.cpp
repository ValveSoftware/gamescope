#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <filesystem>

#include <pixman.h>

#include "steamcompmgr_shared.hpp"

std::atomic<bool> hasRepaint = false;

TEST_CASE("Screenshot format follows AVIF build support", "[screenshot]") {
	gamescope::CScreenshotManager manager;
	manager.TakeScreenshot(true);

	auto info = manager.ProcessPendingScreenshot();
	REQUIRE(info);
#if HAVE_AVIF
	REQUIRE(std::filesystem::path(info->szScreenshotPath).extension() == ".avif");
#else
	REQUIRE(std::filesystem::path(info->szScreenshotPath).extension() == ".png");
#endif
}
