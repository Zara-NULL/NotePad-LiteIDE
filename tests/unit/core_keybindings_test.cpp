// SPDX-License-Identifier: MIT
// v1.3.0 (BR-59 / RAC-54 / UX-R8-03): AppSettings::keybindings persistence.
//
// The core layer only stores the "stable command id -> canonical chord" map and
// round-trips it through config.json; the UI layer validates it through
// CommandController. These tests cover:
//   * atomic save/load round-trip through a scratch config.json,
//   * the schema field is materialised once and stays clean (no dirty churn),
//   * malformed entries are ignored instead of throwing / clobbering,
//   * clearing the map (restore defaults) removes stale persisted entries,
//   * an existing user config is never overwritten by cold-start materialise.
#include <windows.h>

#include <cstddef>
#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>
#include <unordered_map>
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
        std::filesystem::current_path(error) / "npide-test-corekeybindings";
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

// Reload the on-disk config from scratch (fresh ConfigStore instance).
bool ReloadSettings(const AppPaths& paths, AppSettings* settings) {
    ConfigStore store(paths);
    std::string error;
    if (!store.load(&error)) return false;
    *settings = AppSettings::FromConfig(store);
    return true;
}

}  // namespace

TEST_CASE("keybindings round-trip through config.json atomically",
          "[core][settings][keybindings][v130]") {
    const std::filesystem::path root = MakeScratch();
    REQUIRE_FALSE(root.empty());
    const AppPaths paths = MakePaths(root);
    AppSettings settings;
    settings.keybindings = {
        {"editor.toggle_word_wrap", "Alt+Z"},
        {"editor.redo", "Ctrl+Shift+Z"},
        {"navigation.peek_definition", "Alt+F12"},
        {"editor.zoom_out", ""},  // explicit unbind
    };

    ConfigStore config(paths);
    std::string error;
    REQUIRE(config.load(&error));
    settings.SaveTo(config);
    REQUIRE(config.dirty());
    REQUIRE(config.saveIfDirty(&error));
    CHECK_FALSE(config.dirty());
    REQUIRE(std::filesystem::exists(paths.configFile));

    // The on-disk schema is a plain string->string object.
    const std::string raw = ReadTextFile(paths.configFile);
    const nlohmann::json parsed = nlohmann::json::parse(raw, nullptr, false);
    REQUIRE_FALSE(parsed.is_discarded());
    REQUIRE(parsed.contains("keybindings"));
    REQUIRE(parsed["keybindings"].is_object());
    CHECK(parsed["keybindings"]["editor.toggle_word_wrap"] == "Alt+Z");
    CHECK(parsed["keybindings"]["editor.redo"] == "Ctrl+Shift+Z");
    CHECK(parsed["keybindings"]["editor.zoom_out"] == "");

    // Fresh process -> same map (restart survives).
    AppSettings reloaded;
    REQUIRE(ReloadSettings(paths, &reloaded));
    CHECK(reloaded.keybindings == settings.keybindings);
    CHECK(reloaded.keybindings.size() == 4);
}

TEST_CASE("keybindings schema field is materialised once and stays clean",
          "[core][settings][keybindings][v130]") {
    const std::filesystem::path root = MakeScratch();
    REQUIRE_FALSE(root.empty());
    const AppPaths paths = MakePaths(root);
    ConfigStore config(paths);
    std::string error;
    REQUIRE(config.load(&error));

    // Cold start with no overrides: the keybindings object is added once.
    const AppSettings defaults = AppSettings::FromConfig(config);
    CHECK(defaults.keybindings.empty());
    defaults.SaveTo(config);
    REQUIRE(config.dirty());
    const auto& rootJson = config.root();
    REQUIRE(rootJson.contains("keybindings"));
    CHECK(rootJson["keybindings"].is_object());
    CHECK(rootJson["keybindings"].empty());
    REQUIRE(config.saveIfDirty(&error));

    // A subsequent save with the same (empty) map must not dirty the config.
    ConfigStore clean(paths);
    REQUIRE(clean.load(&error));
    AppSettings same = AppSettings::FromConfig(clean);
    same.SaveTo(clean);
    CHECK_FALSE(clean.dirty());

    // Persisting overrides ...
    same.keybindings = {{"editor.toggle_word_wrap", "Alt+W"}};
    same.SaveTo(clean);
    CHECK(clean.dirty());
    REQUIRE(clean.saveIfDirty(&error));
    const auto& afterWrite = clean.root();
    CHECK(afterWrite["keybindings"]["editor.toggle_word_wrap"] == "Alt+W");

    // ... and restoring defaults ("恢复默认") clears the stale entry.
    same.keybindings.clear();
    same.SaveTo(clean);
    CHECK(clean.dirty());
    REQUIRE(clean.saveIfDirty(&error));
    AppSettings restored;
    REQUIRE(ReloadSettings(paths, &restored));
    CHECK(restored.keybindings.empty());
    const nlohmann::json disk = nlohmann::json::parse(ReadTextFile(paths.configFile), nullptr,
                                                      false);
    REQUIRE_FALSE(disk.is_discarded());
    REQUIRE(disk.contains("keybindings"));
    CHECK(disk["keybindings"].is_object());
    CHECK(disk["keybindings"].empty());
}

TEST_CASE("malformed keybindings entries are ignored without throwing",
          "[core][settings][keybindings][v130]") {
    const std::filesystem::path root = MakeScratch();
    REQUIRE_FALSE(root.empty());
    const AppPaths paths = MakePaths(root);
    std::error_code filesystemError;
    std::filesystem::create_directories(paths.baseDir, filesystemError);
    REQUIRE_FALSE(filesystemError);
    {
        std::ofstream stream(paths.configFile, std::ios::binary | std::ios::trunc);
        stream << R"({
            "keybindings": {
                "editor.toggle_word_wrap": "Alt+Z",
                "editor.redo": 42,
                "editor.undo": null,
                "": "Ctrl+N",
                " navigation.peek_definition ": " Alt+F12 ",
                "editor.cut": {"nested": true}
            }
        })";
    }
    ConfigStore config(paths);
    std::string error;
    REQUIRE(config.load(&error));
    const AppSettings settings = AppSettings::FromConfig(config);
    CHECK(settings.keybindings.size() == 2);
    CHECK(settings.keybindings.at("editor.toggle_word_wrap") == "Alt+Z");
    CHECK(settings.keybindings.at("navigation.peek_definition") == "Alt+F12");

    // A malformed container type keeps the defaults instead of throwing.
    {
        std::ofstream stream(paths.configFile, std::ios::binary | std::ios::trunc);
        stream << R"({"keybindings": ["not", "an", "object"]})";
    }
    ConfigStore broken(paths);
    REQUIRE(broken.load(&error));
    const AppSettings brokenSettings = AppSettings::FromConfig(broken);
    CHECK(brokenSettings.keybindings.empty());
}

TEST_CASE("materializeConfig keeps an existing user keybindings map",
          "[core][settings][keybindings][v130]") {
    const std::filesystem::path root = MakeScratch();
    REQUIRE_FALSE(root.empty());
    const AppPaths paths = MakePaths(root);
    ConfigStore config(paths);
    std::string error;
    REQUIRE(config.load(&error));
    AppSettings user = AppSettings::FromConfig(config);
    user.keybindings = {{"editor.toggle_word_wrap", "Ctrl+Alt+W"}};
    user.SaveTo(config);
    REQUIRE(config.saveIfDirty(&error));
    const std::string before = ReadTextFile(paths.configFile);

    ConfigStore again(paths);
    REQUIRE(again.load(&error));
    REQUIRE(AppSettings::materializeConfig(again, &error));
    CHECK(ReadTextFile(paths.configFile) == before);

    AppSettings verified;
    REQUIRE(ReloadSettings(paths, &verified));
    CHECK(verified.keybindings.at("editor.toggle_word_wrap") == "Ctrl+Alt+W");
}
