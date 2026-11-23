// SPDX-License-Identifier: MIT
// Unit tests for core/ConfigStore and core/SessionManager: Q-04 path
// resolution, atomic JSON persistence, corrupt recovery and draft WAL.
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>

#include "catch_amalgamated.hpp"
#include "core/ConfigStore.hpp"
#include "core/Encoding.hpp"
#include "core/SessionManager.hpp"

using namespace npide;

namespace {

std::filesystem::path MakeTempDirectory(const char* prefix) {
    const auto make = [&prefix](const std::filesystem::path& root) -> std::filesystem::path {
        std::error_code error;
        std::filesystem::path directory = root / (std::string("npide-test-") + prefix);
        std::filesystem::remove_all(directory, error);
        error.clear();
        std::filesystem::create_directories(directory, error);
        if (error) {
            return {};
        }
        // Prove writability: sandboxed test runs may restrict some roots.
        std::ofstream probe(directory / "probe.tmp", std::ios::binary | std::ios::trunc);
        if (!probe.good()) {
            std::filesystem::remove_all(directory, error);
            return {};
        }
        probe.close();
        std::filesystem::remove(directory / "probe.tmp", error);
        error.clear();
        return directory;
    };
    std::error_code error;
    const std::filesystem::path current = std::filesystem::current_path(error);
    if (!error) {
        const std::filesystem::path local = make(current);
        if (!local.empty()) {
            return local;
        }
    }
    const std::filesystem::path fallback = std::filesystem::temp_directory_path(error);
    if (error) {
        return {};
    }
    return make(fallback);
}

void WriteRawFile(const std::filesystem::path& path, std::string_view bytes) {
    std::ofstream stream(path, std::ios::binary | std::ios::trunc);
    stream.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
}

std::string ReadRawFile(const std::filesystem::path& path) {
    std::ifstream stream(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>());
}

AppPaths MakeTestPaths(const std::filesystem::path& base) {
    AppPaths paths;
    paths.exeDir = base / L"exe";
    paths.baseDir = base / L"config";
    paths.localDir = base / L"local";
    paths.configFile = paths.baseDir / L"config.json";
    paths.trustFile = paths.baseDir / L"trust.json";
    paths.sessionDir = paths.localDir / L"session";
    paths.draftDir = paths.localDir / L"drafts";
    paths.cacheDir = paths.localDir / L"cache";
    paths.buildCacheDir = paths.cacheDir / L"build";
    paths.emptySandboxDir = paths.localDir / L"EmptySandbox";
    paths.toolchainCacheFile = paths.cacheDir / L"toolchain-cache.json";
    paths.themesDir = paths.exeDir / L"themes";
    paths.portable = false;
    return paths;
}


}  // namespace

TEST_CASE("AppPaths resolves portable.flag and AppData layouts", "[core][storage][paths]") {
    const std::filesystem::path portableRoot = MakeTempDirectory("portable");
    REQUIRE_FALSE(portableRoot.empty());
    {
        std::ofstream stream(portableRoot / L"portable.flag", std::ios::binary);
        stream << "";
    }
    const AppPaths portable = AppPaths::resolve(portableRoot);
    CHECK(portable.portable);
    CHECK(portable.baseDir == portableRoot / L"userdata");
    CHECK(portable.localDir == portableRoot / L"userdata");
    CHECK(portable.configFile == portable.baseDir / L"config.json");
    CHECK(portable.sessionDir == portable.localDir / L"session");
    CHECK(portable.draftDir == portable.localDir / L"drafts");
    CHECK_FALSE(portable.themesDir.empty());

    const std::filesystem::path regularRoot = MakeTempDirectory("regular");
    REQUIRE_FALSE(regularRoot.empty());
    const AppPaths regular = AppPaths::resolve(regularRoot);
    CHECK_FALSE(regular.portable);
    CHECK(regular.baseDir.filename() == L"NotePad-LiteIDE");
    CHECK(regular.localDir.filename() == L"NotePad-LiteIDE");
    CHECK_FALSE(regular.baseDir == regular.localDir);
    CHECK(regular.configFile.filename() == L"config.json");
    CHECK(regular.toolchainCacheFile.filename() == L"toolchain-cache.json");

    std::error_code error;
    std::filesystem::remove_all(portableRoot, error);
    std::filesystem::remove_all(regularRoot, error);
}

TEST_CASE("AppPaths ensureDirectories creates the full layout", "[core][storage][paths]") {
    const std::filesystem::path base = MakeTempDirectory("ensure");
    REQUIRE_FALSE(base.empty());
    const AppPaths paths = MakeTestPaths(base);
    std::string error;
    REQUIRE(paths.ensureDirectories(&error));
    CHECK(error.empty());
    CHECK(std::filesystem::is_directory(paths.baseDir));
    CHECK(std::filesystem::is_directory(paths.localDir));
    CHECK(std::filesystem::is_directory(paths.sessionDir));
    CHECK(std::filesystem::is_directory(paths.draftDir));
    CHECK(std::filesystem::is_directory(paths.cacheDir));
    CHECK(std::filesystem::is_directory(paths.buildCacheDir));
    CHECK(std::filesystem::is_directory(paths.emptySandboxDir));
    CHECK(paths.ensureDirectories(nullptr));
    std::error_code removeError;
    std::filesystem::remove_all(base, removeError);
}

TEST_CASE("ConfigStore round trip with typed dotted keys", "[core][storage][config]") {
    const std::filesystem::path base = MakeTempDirectory("config");
    REQUIRE_FALSE(base.empty());
    const AppPaths paths = MakeTestPaths(base);
    ConfigStore config(paths);
    std::string error;
    REQUIRE(config.load(&error));
    CHECK_FALSE(config.hadCorruption());
    CHECK_FALSE(config.dirty());
    CHECK(config.getInt("editor.fontSize", -1) == -1);
    CHECK(config.getString("appearance.theme", "system") == "system");
    CHECK(config.getBool("editor.wordWrap", false) == false);
    CHECK(config.getDouble("editor.scrollSensitivity", 1.0) == 1.0);

    config.setInt("editor.fontSize", 14);
    config.setBool("editor.wordWrap", true);
    config.setDouble("editor.scrollSensitivity", 1.5);
    config.setString("appearance.theme", "dark");
    config.setString("editor.fontFamily", "Cascadia Mono");
    CHECK(config.dirty());
    REQUIRE(config.save(&error));
    CHECK(error.empty());
    CHECK_FALSE(config.dirty());
    REQUIRE(std::filesystem::exists(paths.configFile));
    const std::string raw = ReadRawFile(paths.configFile);
    REQUIRE_FALSE(raw.empty());
    CHECK(nlohmann::json::accept(raw));

    ConfigStore reloaded(paths);
    REQUIRE(reloaded.load(&error));
    CHECK(reloaded.getInt("editor.fontSize", 0) == 14);
    CHECK(reloaded.getBool("editor.wordWrap", false));
    CHECK(reloaded.getDouble("editor.scrollSensitivity", 0.0) == 1.5);
    CHECK(reloaded.getString("appearance.theme", "") == "dark");

    // Wrong types fall back instead of throwing.
    reloaded.setString("editor.fontSize", "12");
    CHECK(reloaded.getInt("editor.fontSize", -5) == 12);
    reloaded.setInt("editor.wordWrap", 1);
    CHECK(reloaded.getBool("editor.wordWrap", false));
    CHECK(reloaded.getString("missing.key", "fallback") == "fallback");
    CHECK(reloaded.getInt("missing.key", 7) == 7);

    reloaded.setInt("newSection.deep.value", 99);
    REQUIRE(reloaded.save(&error));
    ConfigStore third(paths);
    REQUIRE(third.load(&error));
    CHECK(third.getInt("newSection.deep.value", 0) == 99);

    std::error_code removeError;
    std::filesystem::remove_all(base, removeError);
}

TEST_CASE("Corrupt config is backed up and defaults restored", "[core][storage][config]") {
    const std::filesystem::path base = MakeTempDirectory("corrupt");
    REQUIRE_FALSE(base.empty());
    const AppPaths paths = MakeTestPaths(base);
    std::string error;
    REQUIRE(paths.ensureDirectories(&error));
    const std::string corruptText = "{ this is not valid json ";
    WriteRawFile(paths.configFile, corruptText);

    ConfigStore config(paths);
    REQUIRE(config.load(&error));
    CHECK(config.hadCorruption());
    CHECK_FALSE(error.empty());
    CHECK(config.dirty());
    CHECK(config.getInt("editor.fontSize", 12) == 12);
    const std::filesystem::path backup = config.corruptBackupPath();
    CHECK_FALSE(backup.empty());
    REQUIRE(std::filesystem::exists(backup));
    CHECK(ReadRawFile(backup) == corruptText);

    // Saving after recovery writes a clean document.
    REQUIRE(config.saveIfDirty(&error));
    CHECK_FALSE(config.dirty());
    CHECK(nlohmann::json::accept(ReadRawFile(paths.configFile)));

    // A JSON array (not an object) is also treated as corruption.
    WriteRawFile(paths.configFile, "[1,2,3]");
    ConfigStore arrayConfig(paths);
    REQUIRE(arrayConfig.load(&error));
    CHECK(arrayConfig.hadCorruption());
    CHECK(arrayConfig.getInt("editor.fontSize", 12) == 12);

    std::error_code removeError;
    std::filesystem::remove_all(base, removeError);
}

TEST_CASE("ConfigStore is thread safe for concurrent setters", "[core][storage][config]") {
    const std::filesystem::path base = MakeTempDirectory("threadconfig");
    REQUIRE_FALSE(base.empty());
    const AppPaths paths = MakeTestPaths(base);
    ConfigStore config(paths);
    std::string error;
    REQUIRE(config.load(&error));
    constexpr int kThreads = 4;
    constexpr int kPerThread = 100;
    std::vector<std::thread> threads;
    threads.reserve(kThreads);
    for (int threadIndex = 0; threadIndex < kThreads; ++threadIndex) {
        threads.emplace_back([&config, threadIndex]() {
            for (int index = 0; index < kPerThread; ++index) {
                config.setInt("worker." + std::to_string(threadIndex) + ".value", index);
                config.setBool("worker.shared.flag", (index % 2) == 0);
            }
        });
    }
    for (std::thread& thread : threads) {
        thread.join();
    }
    REQUIRE(config.save(&error));
    CHECK(nlohmann::json::accept(ReadRawFile(paths.configFile)));
    ConfigStore reloaded(paths);
    REQUIRE(reloaded.load(&error));
    for (int threadIndex = 0; threadIndex < kThreads; ++threadIndex) {
        CHECK(reloaded.getInt("worker." + std::to_string(threadIndex) + ".value", -1) ==
              kPerThread - 1);
    }
    std::error_code removeError;
    std::filesystem::remove_all(base, removeError);
}

TEST_CASE("SessionManager persists window state atomically", "[core][storage][session]") {
    const std::filesystem::path base = MakeTempDirectory("session");
    REQUIRE_FALSE(base.empty());
    const AppPaths paths = MakeTestPaths(base);
    SessionManager manager(paths);
    std::string error;

    CHECK_FALSE(SessionManager::loadSession(paths, &error).has_value());

    SessionState state;
    state.workspaceRoot = "C:\\projects\\demo";
    state.activeTab = 1;
    state.lastOpenedFile = "C:\\projects\\demo\\src\\main.cpp";
    SessionTabState first;
    first.filePath = "C:\\projects\\demo\\src\\main.cpp";
    first.draftId = "draft_1-Ab";
    first.displayName = "main.cpp";
    first.caret = Position{12, 4};
    first.anchor = Position{10, 0};
    first.scrollLine = 7;
    first.modified = true;
    first.encoding = "UTF-8";
    first.lineEnding = "CRLF";
    SessionTabState second;
    second.draftId = "untitled-2";
    second.displayName = "Untitled-2";
    second.modified = false;
    second.encoding = "UTF-16 LE";
    second.lineEnding = "LF";
    state.tabs = {first, second};
    state.valid = true;
    manager.setState(state);
    REQUIRE(manager.saveSession(&error));
    CHECK(std::filesystem::exists(paths.sessionDir / L"session.json"));

    const SessionState copy = manager.state();
    CHECK(copy.tabs.size() == 2);
    CHECK(copy.activeTab == 1);

    const std::optional<SessionState> loaded = SessionManager::loadSession(paths, &error);
    REQUIRE(loaded.has_value());
    CHECK(loaded->valid);
    CHECK(loaded->workspaceRoot == state.workspaceRoot);
    CHECK(loaded->activeTab == state.activeTab);
    CHECK(loaded->lastOpenedFile == state.lastOpenedFile);
    REQUIRE(loaded->tabs.size() == 2);
    CHECK(loaded->tabs[0].filePath == first.filePath);
    CHECK(loaded->tabs[0].draftId == first.draftId);
    CHECK(loaded->tabs[0].displayName == first.displayName);
    CHECK(loaded->tabs[0].caret == first.caret);
    CHECK(loaded->tabs[0].anchor == first.anchor);
    CHECK(loaded->tabs[0].scrollLine == first.scrollLine);
    CHECK(loaded->tabs[0].modified);
    CHECK(loaded->tabs[0].encoding == first.encoding);
    CHECK(loaded->tabs[0].lineEnding == first.lineEnding);
    CHECK(loaded->tabs[1].draftId == second.draftId);

    // Corrupt session JSON is rejected, not silently accepted.
    WriteRawFile(paths.sessionDir / L"session.json", "{ broken");
    const std::optional<SessionState> broken = SessionManager::loadSession(paths, &error);
    CHECK_FALSE(broken.has_value());
    CHECK_FALSE(error.empty());

    manager.clearSession();
    CHECK_FALSE(SessionManager::loadSession(paths, nullptr).has_value());

    std::error_code removeError;
    std::filesystem::remove_all(base, removeError);
}

TEST_CASE("Session draft WAL validates ids and cleans orphans", "[core][storage][draft]") {
    const std::filesystem::path base = MakeTempDirectory("draft");
    REQUIRE_FALSE(base.empty());
    const AppPaths paths = MakeTestPaths(base);
    SessionManager manager(paths);
    std::string error;

    REQUIRE(manager.writeDraft("draft_A-1", "hello draft", &error));
    CHECK(error.empty());
    const std::optional<std::string> readBack = manager.readDraft("draft_A-1");
    REQUIRE(readBack.has_value());
    CHECK(*readBack == "hello draft");

    CHECK_FALSE(manager.writeDraft("", "x", &error));
    CHECK_FALSE(manager.writeDraft("a/b", "x", &error));
    CHECK_FALSE(manager.writeDraft("../escape", "x", &error));
    CHECK_FALSE(manager.writeDraft("has space", "x", &error));
    CHECK_FALSE(manager.writeDraft("has.dot", "x", &error));
    CHECK_FALSE(manager.writeDraft(std::string(65, 'a'), "x", &error));
    CHECK_FALSE(manager.readDraft("a/b").has_value());
    manager.removeDraft("a/b");  // invalid id is a no-op

    manager.removeDraft("draft_A-1");
    CHECK_FALSE(manager.readDraft("draft_A-1").has_value());

    REQUIRE(manager.writeDraft("keep", "keep me", &error));
    REQUIRE(manager.writeDraft("orphan1", "old", &error));
    REQUIRE(manager.writeDraft("orphan2", "old", &error));
    {
        std::ofstream stray(paths.draftDir / L"stray.txt", std::ios::binary | std::ios::trunc);
        stray << "not a draft";
    }
    manager.cleanOrphanDrafts({"keep"});
    CHECK(manager.readDraft("keep").has_value());
    CHECK_FALSE(manager.readDraft("orphan1").has_value());
    CHECK_FALSE(manager.readDraft("orphan2").has_value());
    CHECK(std::filesystem::exists(paths.draftDir / L"stray.txt"));

    std::error_code removeError;
    std::filesystem::remove_all(base, removeError);
}
