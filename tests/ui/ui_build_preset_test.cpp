// SPDX-License-Identifier: MIT
// v1.3.0 T3.2 / BR-67 / RAC-59(3) regression: Debug/Release build preset is
// synchronised by the Settings-tab callback AND persisted.
//
// The v1.2.0 defect (VULN-NPIDE-007 §4.13 / UI-R8-02): the Settings-tab
// `onBuildPresetChanged` delegate only flipped MainWindow::buildDebugPreset_
// plus a toast; it never refreshed customBuildFlags_ / the toolchain dialog and
// never called saveSettings(), so a restart silently reverted the preset.
//
// The persistent half is exercised here through the exact production helpers
// MainWindow::saveSettings() / MainWindow::initialize() use, with a temporary
// config.json path (no GUI window and no user profile are touched).
#include <windows.h>

#include <filesystem>
#include <string>
#include <system_error>

#include "catch_amalgamated.hpp"
#include "core/ConfigStore.hpp"
#include "ui/MainWindow.hpp"

namespace {

using npide::AppPaths;
using npide::ConfigStore;
using npide::ui::MainWindow;

std::filesystem::path MakeTempDirectory(const std::string& name) {
    // Keep the fixture inside the test working directory: the CI sandbox may
    // deny writes below %TEMP%, and the build tree is always writable.
    std::error_code error;
    const std::filesystem::path base =
        std::filesystem::current_path() / ("npide-build-preset-" + name);
    std::filesystem::remove_all(base, error);
    std::filesystem::create_directories(base, error);
    return base;
}

AppPaths PathsFor(const std::filesystem::path& directory) {
    AppPaths paths;
    paths.exeDir = directory;
    paths.baseDir = directory;
    paths.localDir = directory;
    paths.configFile = directory / "config.json";
    paths.trustFile = directory / "trust.json";
    paths.sessionDir = directory / "session";
    paths.draftDir = directory / "drafts";
    paths.cacheDir = directory / "cache";
    paths.buildCacheDir = directory / "build-cache";
    paths.emptySandboxDir = directory / "sandbox";
    paths.toolchainCacheFile = directory / "toolchain-cache.json";
    paths.themesDir = directory / "themes";
    return paths;
}

}  // namespace

TEST_CASE("Build preset resolves to the requested flags", "[ui][preset][v130]") {
    const MainWindow::BuildPresetState debug =
        MainWindow::ResolveBuildPreset(true, "/Zi /Od /DDEBUG");
    CHECK(debug.debug);
    CHECK(debug.customFlags == "/Zi /Od /DDEBUG");

    const MainWindow::BuildPresetState release =
        MainWindow::ResolveBuildPreset(false, "/O2 /DNDEBUG");
    CHECK_FALSE(release.debug);
    CHECK(release.customFlags == "/O2 /DNDEBUG");
}

TEST_CASE("Build preset survives a config.json save/reload round trip",
          "[ui][preset][v130]") {
    const std::filesystem::path directory = MakeTempDirectory("roundtrip");
    const AppPaths paths = PathsFor(directory);

    const MainWindow::BuildPresetState chosen =
        MainWindow::ResolveBuildPreset(false, "/O2 /GL /DNDEBUG");
    {
        ConfigStore config(paths);
        // saveSettings() calls exactly this pair: AppSettings::SaveTo (shared
        // schema) + PersistBuildPreset (the two v1.3.0 build keys).
        npide::AppSettings settings;
        settings.SaveTo(config);
        MainWindow::PersistBuildPreset(config, chosen);
        std::string error;
        REQUIRE(config.save(&error));
        INFO("save error: " << error);
    }

    // Simulate the next application start: a fresh ConfigStore over the same
    // file, loaded through MainWindow::initialize()'s LoadBuildPreset path.
    ConfigStore reloaded(paths);
    std::string error;
    REQUIRE(reloaded.load(&error));
    INFO("load error: " << error);
    const MainWindow::BuildPresetState restored = MainWindow::LoadBuildPreset(reloaded);
    CHECK_FALSE(restored.debug);
    CHECK(restored.customFlags == "/O2 /GL /DNDEBUG");

    // The keys really live in config.json (not just in memory).
    CHECK(reloaded.getString("build.customFlags", "") == "/O2 /GL /DNDEBUG");
    CHECK_FALSE(reloaded.getBool("build.debugPreset", true));
}

TEST_CASE("Missing build preset keys fall back to the Debug default",
          "[ui][preset][v130]") {
    const std::filesystem::path directory = MakeTempDirectory("defaults");
    const AppPaths paths = PathsFor(directory);
    ConfigStore config(paths);
    const MainWindow::BuildPresetState defaults = MainWindow::LoadBuildPreset(config);
    CHECK(defaults.debug);  // v1.2.0/v1.3.0 shipped preset default
    CHECK(defaults.customFlags.empty());
}
