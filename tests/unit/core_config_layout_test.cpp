// SPDX-License-Identifier: MIT
// v1.1.0 GUI layout settings (UQ-03 / GUI-NFR-02): sidebar width, panel height,
// overlay scrollbars and the experimental Mica switch. This file also locks the
// ConfigStore::save() contract the SettingsTab relies on: save() serialises the
// whole in-memory root_, so unknown keys (customNote, unknownSection) and
// recentFiles survive an AppSettings::SaveTo() round trip untouched.
#include <windows.h>

#include <cstddef>
#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>
#include <vector>

#include "catch_amalgamated.hpp"
#include "core/ConfigStore.hpp"
#include "core/Encoding.hpp"
#include "core/Settings.hpp"

using namespace npide;

namespace {

std::filesystem::path MakeScratch() {
    std::error_code error;
    const std::filesystem::path root =
        std::filesystem::current_path(error) / "npide-test-configlayout";
    if (error) {
        return {};
    }
    std::filesystem::remove_all(root, error);
    error.clear();
    std::filesystem::create_directories(root, error);
    return error ? std::filesystem::path{} : root;
}

AppPaths MakePaths(const std::filesystem::path& root) {
    AppPaths paths;
    paths.exeDir = root / L"exe";
    paths.baseDir = root / L"exe" / L"userdata";
    paths.localDir = root / L"exe" / L"userdata";
    paths.configFile = paths.baseDir / L"config.json";
    paths.trustFile = paths.baseDir / L"trust.json";
    paths.sessionDir = paths.localDir / L"sessions";
    paths.draftDir = paths.localDir / L"drafts";
    paths.cacheDir = paths.localDir / L"cache";
    paths.buildCacheDir = paths.cacheDir / L"build";
    paths.emptySandboxDir = paths.localDir / L"empty";
    paths.toolchainCacheFile = paths.cacheDir / L"toolchain-cache.json";
    paths.themesDir = paths.exeDir / L"themes";
    return paths;
}

std::string ReadTextFile(const std::filesystem::path& file) {
    std::ifstream stream(file, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(stream),
                       std::istreambuf_iterator<char>());
}

void WriteTextFile(const std::filesystem::path& file, std::string_view bytes) {
    std::filesystem::path parent = file.parent_path();
    std::error_code error;
    if (!parent.empty()) {
        std::filesystem::create_directories(parent, error);
    }
    std::ofstream stream(file, std::ios::binary | std::ios::trunc);
    stream.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
}

}  // namespace

TEST_CASE("layout settings round trip with defaults",
          "[core][settings][layout][v110]") {
    const std::filesystem::path root = MakeScratch();
    REQUIRE_FALSE(root.empty());
    const AppPaths paths = MakePaths(root);
    ConfigStore config(paths);
    std::string error;
    REQUIRE(config.load(&error));

    const AppSettings defaults = AppSettings::FromConfig(config);
    CHECK(defaults.sidebarWidth == Catch::Approx(250.0f));
    CHECK(defaults.panelHeight == Catch::Approx(220.0f));
    CHECK(defaults.overlayScrollbars);
    CHECK_FALSE(defaults.experimentalMica);

    AppSettings custom;
    custom.sidebarWidth = 321.5f;
    custom.panelHeight = 456.0f;
    custom.overlayScrollbars = false;
    custom.experimentalMica = true;
    custom.SaveTo(config);
    CHECK(config.dirty());
    REQUIRE(config.save(&error));

    const nlohmann::json raw =
        nlohmann::json::parse(ReadTextFile(paths.configFile), nullptr, false);
    REQUIRE_FALSE(raw.is_discarded());
    REQUIRE(raw.contains("layout"));
    CHECK(raw["layout"]["sidebarWidth"].get<double>() == Catch::Approx(321.5));
    CHECK(raw["layout"]["panelHeight"].get<double>() == Catch::Approx(456.0));
    CHECK(raw["editor"]["overlayScrollbars"].get<bool>() == false);
    CHECK(raw["appearance"]["experimentalMica"].get<bool>() == true);

    ConfigStore reloaded(paths);
    REQUIRE(reloaded.load(&error));
    const AppSettings loaded = AppSettings::FromConfig(reloaded);
    CHECK(loaded.sidebarWidth == Catch::Approx(321.5f));
    CHECK(loaded.panelHeight == Catch::Approx(456.0f));
    CHECK_FALSE(loaded.overlayScrollbars);
    CHECK(loaded.experimentalMica);

    // Saving an unchanged snapshot must not dirty the document.
    const AppSettings same = AppSettings::FromConfig(reloaded);
    same.SaveTo(reloaded);
    CHECK_FALSE(reloaded.dirty());

    std::error_code removeError;
    std::filesystem::remove_all(root, removeError);
}

TEST_CASE("layout settings are clamped and tolerate malformed types",
          "[core][settings][layout][v110]") {
    const std::filesystem::path root = MakeScratch();
    REQUIRE_FALSE(root.empty());
    const AppPaths paths = MakePaths(root);
    ConfigStore config(paths);
    std::string error;
    REQUIRE(config.load(&error));

    // Out-of-range numbers are clamped on read.
    nlohmann::json& document = config.root();
    document["layout"]["sidebarWidth"] = 9999;
    document["layout"]["panelHeight"] = -42;
    document["editor"]["overlayScrollbars"] = "definitely-not-a-bool";
    document["appearance"]["experimentalMica"] = nullptr;
    AppSettings clamped = AppSettings::FromConfig(config);
    CHECK(clamped.sidebarWidth == Catch::Approx(460.0f));
    CHECK(clamped.panelHeight == Catch::Approx(110.0f));
    CHECK(clamped.overlayScrollbars);          // malformed -> default
    CHECK_FALSE(clamped.experimentalMica);     // null -> default

    // Numeric strings are accepted (type tolerance of ConfigStore::getDouble).
    document["layout"]["sidebarWidth"] = "300.5";
    document["layout"]["panelHeight"] = "170";
    const AppSettings numeric = AppSettings::FromConfig(config);
    CHECK(numeric.sidebarWidth == Catch::Approx(300.5f));
    CHECK(numeric.panelHeight == Catch::Approx(170.0f));

    // Objects fall back to the default; booleans are coerced numerically
    // (true -> 1.0) and then clamped to the layout minimum.
    document["layout"]["sidebarWidth"] = nlohmann::json{{"value", 300}};
    document["layout"]["panelHeight"] = true;
    const AppSettings fallback = AppSettings::FromConfig(config);
    CHECK(fallback.sidebarWidth == Catch::Approx(250.0f));
    CHECK(fallback.panelHeight == Catch::Approx(110.0f));

    // Out-of-range values are clamped again on write.
    AppSettings out;
    out.sidebarWidth = -10.0f;
    out.panelHeight = 5000.0f;
    out.SaveTo(config);
    REQUIRE(config.save(&error));
    const nlohmann::json raw =
        nlohmann::json::parse(ReadTextFile(paths.configFile), nullptr, false);
    REQUIRE_FALSE(raw.is_discarded());
    CHECK(raw["layout"]["sidebarWidth"].get<double>() == Catch::Approx(200.0));
    CHECK(raw["layout"]["panelHeight"].get<double>() == Catch::Approx(2000.0));

    ConfigStore reloaded(paths);
    REQUIRE(reloaded.load(&error));
    const AppSettings persisted = AppSettings::FromConfig(reloaded);
    CHECK(persisted.sidebarWidth == Catch::Approx(200.0f));
    CHECK(persisted.panelHeight == Catch::Approx(2000.0f));

    std::error_code removeError;
    std::filesystem::remove_all(root, removeError);
}

TEST_CASE("SaveTo preserves unknown keys and recentFiles",
          "[core][settings][layout][v110][unknownkeys]") {
    const std::filesystem::path root = MakeScratch();
    REQUIRE_FALSE(root.empty());
    const AppPaths paths = MakePaths(root);
    const std::string fixture =
        "{\n"
        "  \"customNote\": \"keep-me\",\n"
        "  \"unknownSection\": {\"nested\": [1, 2, {\"x\": true}], \"flag\": false},\n"
        "  \"recentFiles\": [\"D:\\\\a.cpp\", \"D:\\\\b.cpp\"],\n"
        "  \"layout\": {\"sidebarWidth\": 300.0, \"panelHeight\": 220.0},\n"
        "  \"editor\": {\"fontSize\": 20.0, \"overlayScrollbars\": true},\n"
        "  \"appearance\": {\"theme\": \"dark\", \"experimentalMica\": false}\n"
        "}\n";
    WriteTextFile(paths.configFile, fixture);

    ConfigStore config(paths);
    std::string error;
    REQUIRE(config.load(&error));
    const AppSettings loaded = AppSettings::FromConfig(config);
    CHECK(loaded.sidebarWidth == Catch::Approx(300.0f));
    CHECK(loaded.panelHeight == Catch::Approx(220.0f));
    CHECK(loaded.editor.fontSize == Catch::Approx(20.0f));
    CHECK(loaded.theme == ThemeMode::Dark);
    CHECK(loaded.overlayScrollbars);

    // SettingsTab-style write: only the touched fields change.
    AppSettings updated = loaded;
    updated.sidebarWidth = 400.0f;
    updated.overlayScrollbars = false;
    updated.experimentalMica = true;
    updated.SaveTo(config);
    REQUIRE(config.save(&error));

    const nlohmann::json raw =
        nlohmann::json::parse(ReadTextFile(paths.configFile), nullptr, false);
    REQUIRE_FALSE(raw.is_discarded());
    CHECK(raw["customNote"].get<std::string>() == "keep-me");
    const nlohmann::json expectedUnknown = nlohmann::json::parse(
        "{\"nested\":[1,2,{\"x\":true}],\"flag\":false}", nullptr, false);
    REQUIRE_FALSE(expectedUnknown.is_discarded());
    CHECK(raw["unknownSection"] == expectedUnknown);
    REQUIRE(raw["recentFiles"].is_array());
    REQUIRE(raw["recentFiles"].size() == 2);
    CHECK(raw["recentFiles"][0].get<std::string>() == "D:\\a.cpp");
    CHECK(raw["recentFiles"][1].get<std::string>() == "D:\\b.cpp");
    CHECK(raw["layout"]["sidebarWidth"].get<double>() == Catch::Approx(400.0));
    CHECK(raw["layout"]["panelHeight"].get<double>() == Catch::Approx(220.0));
    CHECK(raw["editor"]["fontSize"].get<double>() == Catch::Approx(20.0));
    CHECK(raw["appearance"]["theme"].get<std::string>() == "dark");

    ConfigStore reloaded(paths);
    REQUIRE(reloaded.load(&error));
    CHECK(reloaded.root()["customNote"] == "keep-me");
    CHECK(reloaded.root()["unknownSection"] == expectedUnknown);
    const std::vector<std::string> recent = reloaded.recentFiles();
    REQUIRE(recent.size() == 2);
    CHECK(recent[0] == "D:\\a.cpp");
    CHECK(recent[1] == "D:\\b.cpp");
    const AppSettings roundTripped = AppSettings::FromConfig(reloaded);
    CHECK(roundTripped.sidebarWidth == Catch::Approx(400.0f));
    CHECK_FALSE(roundTripped.overlayScrollbars);
    CHECK(roundTripped.experimentalMica);

    std::error_code removeError;
    std::filesystem::remove_all(root, removeError);
}
