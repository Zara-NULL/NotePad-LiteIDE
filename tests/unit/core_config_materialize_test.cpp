// SPDX-License-Identifier: MIT
// Regression tests for the v1.0.3 cold-start materialisation path
// (FUNC-R4-01 / BR-15 / T0.1), recentFiles malformed-JSON hardening
// (VULN-R4-01 / SR-10 / T1.1) and toolchain persistence
// (FUNC-R4-03 / BR-17 / T2.1). The real user profile is never touched.
#include <windows.h>

#include <cstddef>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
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
        std::filesystem::current_path(error) / "npide-test-configmaterialize";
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

}  // namespace

TEST_CASE("materializeConfig writes a full default schema on cold start",
          "[core][config][materialize]") {
    const std::filesystem::path root = MakeScratch();
    REQUIRE_FALSE(root.empty());
    const AppPaths paths = MakePaths(root);
    ConfigStore config(paths);
    std::string error;
    REQUIRE(config.load(&error));
    CHECK_FALSE(config.configFileExists());

    REQUIRE(AppSettings::materializeConfig(config, &error));
    CHECK(error.empty());
    CHECK(config.configFileExists());
    REQUIRE(std::filesystem::exists(paths.configFile));

    const std::string raw = ReadTextFile(paths.configFile);
    REQUIRE_FALSE(raw.empty());
    const nlohmann::json parsed = nlohmann::json::parse(raw, nullptr, false);
    REQUIRE_FALSE(parsed.is_discarded());
    REQUIRE(parsed.is_object());
    // Standard schema keys (T3.1: theme / editor.fontSize and friends).
    REQUIRE(parsed.contains("appearance"));
    CHECK(parsed["appearance"].is_object());
    CHECK(parsed["appearance"].contains("theme"));
    CHECK(parsed["appearance"].contains("codeTheme"));
    REQUIRE(parsed.contains("editor"));
    CHECK(parsed["editor"].contains("fontFamily"));
    CHECK(parsed["editor"].contains("fontSize"));
    CHECK(parsed["editor"].contains("wordWrap"));
    CHECK(parsed["editor"].contains("tabSize"));
    REQUIRE(parsed.contains("app"));
    CHECK(parsed["app"].contains("showBreadcrumb"));
    CHECK(parsed["app"].contains("showFileTree"));
    CHECK(parsed["app"].contains("recentFilesMax"));
    REQUIRE(parsed.contains("toolchain"));
    CHECK(parsed["toolchain"].contains("activeId"));
    CHECK(parsed["toolchain"].contains("manualPaths"));
    CHECK(parsed["toolchain"]["manualPaths"].is_array());
    REQUIRE(parsed.contains("recentFiles"));
    CHECK(parsed["recentFiles"].is_array());

    // Second call must not overwrite the user's file changes.
    ConfigStore user(paths);
    REQUIRE(user.load(&error));
    user.setInt("editor.fontSize", 21);
    user.setString("appearance.theme", "dark");
    REQUIRE(user.save(&error));
    const std::string before = ReadTextFile(paths.configFile);

    ConfigStore again(paths);
    REQUIRE(again.load(&error));
    REQUIRE(AppSettings::materializeConfig(again, &error));
    CHECK(ReadTextFile(paths.configFile) == before);

    ConfigStore verify(paths);
    REQUIRE(verify.load(&error));
    CHECK(verify.getInt("editor.fontSize", 0) == 21);
    CHECK(verify.getString("appearance.theme", "") == "dark");

    // materializeConfig on an already-materialised store is a no-op success.
    CHECK(AppSettings::materializeConfig(verify, &error));
    std::error_code removeError;
    std::filesystem::remove_all(root, removeError);
}

TEST_CASE("saveIfMissing writes once and never overwrites an existing config",
          "[core][config][materialize]") {
    const std::filesystem::path root = MakeScratch();
    REQUIRE_FALSE(root.empty());
    const AppPaths paths = MakePaths(root);
    ConfigStore config(paths);
    std::string error;
    REQUIRE(config.load(&error));
    config.setString("appearance.theme", "light");

    REQUIRE(config.saveIfMissing(&error));
    CHECK(error.empty());
    CHECK(config.configFileExists());
    CHECK_FALSE(config.dirty());

    // A second store with different values must not clobber the file.
    const std::string before = ReadTextFile(paths.configFile);
    ConfigStore other(paths);
    REQUIRE(other.load(&error));
    other.setString("appearance.theme", "dark");
    REQUIRE(other.saveIfMissing(&error));
    CHECK(ReadTextFile(paths.configFile) == before);

    ConfigStore verify(paths);
    REQUIRE(verify.load(&error));
    CHECK(verify.getString("appearance.theme", "") == "light");

    // Unwritable layout: saveIfMissing reports the failure instead of throwing.
    AppPaths blocked = MakePaths(root);
    blocked.baseDir = root / L"blocker";
    blocked.localDir = root / L"blocker";
    blocked.configFile = blocked.baseDir / L"config.json";
    {
        std::ofstream blocker(root / L"blocker", std::ios::binary | std::ios::trunc);
        blocker << "regular file blocks the directory";
    }
    ConfigStore failing(blocked);
    CHECK_FALSE(failing.saveIfMissing(&error));
    CHECK_FALSE(error.empty());
    CHECK_FALSE(failing.configFileExists());

    std::error_code removeError;
    std::filesystem::remove_all(root, removeError);
}

TEST_CASE("recentFiles skips malformed JSON, deduplicates and honours the limit",
          "[core][config][recentfiles]") {
    const std::filesystem::path root = MakeScratch();
    REQUIRE_FALSE(root.empty());
    ConfigStore config(MakePaths(root));
    std::string error;
    REQUIRE(config.load(&error));

    nlohmann::json& document = config.root();
    document = nlohmann::json::object();
    document["recentFiles"] = nlohmann::json::array(
        {123, nullptr, nlohmann::json{{"x", 1}}, "D:\\a.cpp", "", "D:\\b.cpp", "D:\\a.cpp"});
    document["app"] = nlohmann::json{{"recentFilesMax", 15}};

    std::vector<std::string> files = config.recentFiles();
    REQUIRE(files.size() == 2);
    CHECK(files[0] == "D:\\a.cpp");
    CHECK(files[1] == "D:\\b.cpp");

    document["app"]["recentFilesMax"] = 1;
    files = config.recentFiles();
    REQUIRE(files.size() == 1);
    CHECK(files[0] == "D:\\a.cpp");

    document["recentFiles"] = "not-an-array";
    CHECK(config.recentFiles().empty());

    document.erase("recentFiles");
    CHECK(config.recentFiles().empty());

    document["recentFiles"] = nlohmann::json::array({std::string(), nullptr, 42});
    CHECK(config.recentFiles().empty());

    // Save/reload keeps the sanitised view stable.
    document["recentFiles"] = nlohmann::json::array({"C:\\one.cpp", 7, "C:\\one.cpp",
                                                     "C:\\two.cpp"});
    document["app"]["recentFilesMax"] = 15;
    REQUIRE(config.save(&error));
    ConfigStore reloaded(MakePaths(root));
    REQUIRE(reloaded.load(&error));
    const std::vector<std::string> reloadedFiles = reloaded.recentFiles();
    REQUIRE(reloadedFiles.size() == 2);
    CHECK(reloadedFiles[0] == "C:\\one.cpp");
    CHECK(reloadedFiles[1] == "C:\\two.cpp");

    std::error_code removeError;
    std::filesystem::remove_all(root, removeError);
}

TEST_CASE("AppSettings persists toolchain selection and tolerates malformed types",
          "[core][settings][toolchain]") {
    const std::filesystem::path root = MakeScratch();
    REQUIRE_FALSE(root.empty());
    const AppPaths paths = MakePaths(root);
    ConfigStore config(paths);
    std::string error;
    REQUIRE(config.load(&error));

    AppSettings custom;
    custom.theme = ThemeMode::Dark;
    custom.editor.fontSize = 15.5f;
    custom.editor.wordWrap = true;
    custom.showBreadcrumb = false;
    custom.showFileTree = true;
    custom.toolchainActiveId = "vs2026-msvc-x64-0123456789abcdef";
    custom.manualToolchainPaths = {"D:\\Tools\\LLVM\\bin\\clang++.exe",
                                   "C:\\msys64\\mingw64\\bin\\g++.exe"};
    custom.SaveTo(config);
    REQUIRE(config.save(&error));

    const std::string raw = ReadTextFile(paths.configFile);
    const nlohmann::json parsed = nlohmann::json::parse(raw, nullptr, false);
    REQUIRE_FALSE(parsed.is_discarded());
    REQUIRE(parsed.contains("toolchain"));
    CHECK(parsed["toolchain"]["activeId"] == custom.toolchainActiveId);
    REQUIRE(parsed["toolchain"]["manualPaths"].is_array());
    REQUIRE(parsed["toolchain"]["manualPaths"].size() == 2);
    CHECK(parsed["toolchain"]["manualPaths"][0] == custom.manualToolchainPaths[0]);

    ConfigStore reloaded(paths);
    REQUIRE(reloaded.load(&error));
    const AppSettings loaded = AppSettings::FromConfig(reloaded);
    CHECK(loaded.theme == ThemeMode::Dark);
    CHECK(loaded.editor.fontSize == Catch::Approx(15.5f));
    CHECK(loaded.editor.wordWrap);
    CHECK_FALSE(loaded.showBreadcrumb);
    CHECK(loaded.showFileTree);
    CHECK(loaded.toolchainActiveId == custom.toolchainActiveId);
    CHECK(loaded.manualToolchainPaths == custom.manualToolchainPaths);

    // Saving an unchanged settings object keeps the document clean.
    const AppSettings same = AppSettings::FromConfig(reloaded);
    same.SaveTo(reloaded);
    CHECK_FALSE(reloaded.dirty());

    // Malformed toolchain shapes are skipped without throwing.
    nlohmann::json& document = reloaded.root();
    document["toolchain"] = "broken-string";
    AppSettings broken = AppSettings::FromConfig(reloaded);
    CHECK(broken.toolchainActiveId.empty());
    CHECK(broken.manualToolchainPaths.empty());

    document["toolchain"] = nlohmann::json{{"activeId", 123},
                                           {"manualPaths", nlohmann::json::array(
                                                               {123, "D:\\ok\\cl.exe",
                                                                nullptr,
                                                                nlohmann::json{{"x", 1}}, ""})}};
    const AppSettings filtered = AppSettings::FromConfig(reloaded);
    CHECK(filtered.toolchainActiveId.empty());
    REQUIRE(filtered.manualToolchainPaths.size() == 1);
    CHECK(filtered.manualToolchainPaths[0] == "D:\\ok\\cl.exe");
    CHECK_FALSE(filtered.toolchainActiveId == "123");

    // An explicitly empty manual list is still materialised as an array key.
    document["toolchain"] = nlohmann::json::object();
    AppSettings emptyPaths;
    emptyPaths.SaveTo(reloaded);
    CHECK(reloaded.root()["toolchain"].contains("manualPaths"));
    CHECK(reloaded.root()["toolchain"]["manualPaths"].is_array());

    std::error_code removeError;
    std::filesystem::remove_all(root, removeError);
}
