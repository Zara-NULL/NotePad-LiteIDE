// SPDX-License-Identifier: MIT
// Unit tests for AppPaths::resolveWithFallback: graceful startup degradation
// when %APPDATA% / %LOCALAPPDATA% / exe directory are not writable (restricted
// sandbox launch). All paths are redirected into a workspace-local scratch
// directory via process-private environment variables; the real user profile is
// never touched.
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

using namespace npide;

namespace {

// Removes the scratch tree on destruction; declared before the environment
// guards so it runs last (declaration order is reversed at scope exit).
class ScratchDirectory {
public:
    ScratchDirectory() {
        std::error_code error;
        root_ = std::filesystem::current_path(error) / "npide-test-configfallback";
        if (error) {
            root_.clear();
            return;
        }
        std::filesystem::remove_all(root_, error);
        error.clear();
        std::filesystem::create_directories(root_, error);
        if (error) {
            root_.clear();
        }
    }
    ~ScratchDirectory() {
        std::error_code error;
        if (!root_.empty()) {
            std::filesystem::remove_all(root_, error);
        }
    }
    ScratchDirectory(const ScratchDirectory&) = delete;
    ScratchDirectory& operator=(const ScratchDirectory&) = delete;

    const std::filesystem::path& path() const noexcept { return root_; }

private:
    std::filesystem::path root_;
};

class EnvironmentVariableGuard {
public:
    explicit EnvironmentVariableGuard(const wchar_t* name) : name_(name) {
        const DWORD required = ::GetEnvironmentVariableW(name, nullptr, 0);
        if (required != 0) {
            std::wstring buffer(static_cast<std::size_t>(required), L'\0');
            const DWORD written =
                ::GetEnvironmentVariableW(name, buffer.data(), static_cast<DWORD>(buffer.size()));
            if (written != 0 && written < required) {
                buffer.resize(static_cast<std::size_t>(written));
                existed_ = true;
                value_ = buffer;
            }
        }
    }
    ~EnvironmentVariableGuard() {
        ::SetEnvironmentVariableW(name_.c_str(), existed_ ? value_.c_str() : nullptr);
    }
    EnvironmentVariableGuard(const EnvironmentVariableGuard&) = delete;
    EnvironmentVariableGuard& operator=(const EnvironmentVariableGuard&) = delete;

    void set(const std::filesystem::path& value) {
        ::SetEnvironmentVariableW(name_.c_str(), value.c_str());
    }

private:
    std::wstring name_;
    std::wstring value_;
    bool existed_ = false;
};

void CreateRegularFile(const std::filesystem::path& path) {
    std::ofstream stream(path, std::ios::binary | std::ios::trunc);
    stream << "this regular file intentionally blocks its child path";
}

void ExpectWritableLayout(const AppPaths& paths) {
    CHECK(std::filesystem::is_directory(paths.baseDir));
    CHECK(std::filesystem::is_directory(paths.sessionDir));
    CHECK(std::filesystem::is_directory(paths.draftDir));
    CHECK(std::filesystem::is_directory(paths.cacheDir));
    CHECK(std::filesystem::is_directory(paths.buildCacheDir));

    ConfigStore config(paths);
    std::string error;
    REQUIRE(config.load(&error));
    config.setInt("editor.fontSize", 15);
    config.setString("appearance.theme", "dark");
    REQUIRE(config.save(&error));
    ConfigStore reloaded(paths);
    REQUIRE(reloaded.load(&error));
    CHECK(reloaded.getInt("editor.fontSize", 0) == 15);
    CHECK(reloaded.getString("appearance.theme", "") == "dark");
}

}  // namespace

TEST_CASE("resolveWithFallback keeps the standard layout when writable",
          "[core][config][fallback]") {
    const ScratchDirectory scratch;
    REQUIRE_FALSE(scratch.path().empty());
    const std::filesystem::path& root = scratch.path();

    EnvironmentVariableGuard appData(L"APPDATA");
    EnvironmentVariableGuard localAppData(L"LOCALAPPDATA");
    EnvironmentVariableGuard temp(L"TEMP");
    EnvironmentVariableGuard tmp(L"TMP");
    appData.set(root / L"roaming");
    localAppData.set(root / L"local");
    temp.set(root / L"temp");
    tmp.set(root / L"temp");
    std::error_code error;
    std::filesystem::create_directories(root / L"exe", error);
    REQUIRE_FALSE(error);

    std::string reason = "not-reset";
    const AppPaths paths = AppPaths::resolveWithFallback(root / L"exe", &reason);
    CHECK(reason.empty());
    CHECK_FALSE(paths.portable);
    CHECK(paths.baseDir == root / L"roaming" / L"NotePad-LiteIDE");
    CHECK(paths.localDir == root / L"local" / L"NotePad-LiteIDE");
    ExpectWritableLayout(paths);
}

TEST_CASE("resolveWithFallback uses exe-side userdata when AppData is denied",
          "[core][config][fallback]") {
    const ScratchDirectory scratch;
    REQUIRE_FALSE(scratch.path().empty());
    const std::filesystem::path& root = scratch.path();

    EnvironmentVariableGuard appData(L"APPDATA");
    EnvironmentVariableGuard localAppData(L"LOCALAPPDATA");
    EnvironmentVariableGuard temp(L"TEMP");
    EnvironmentVariableGuard tmp(L"TMP");
    // A regular file cannot act as a parent directory -> every create under it
    // fails with a Win32 path error, emulating a denied AppData root.
    CreateRegularFile(root / L"blocked");
    appData.set(root / L"blocked" / L"roaming");
    localAppData.set(root / L"blocked" / L"local");
    temp.set(root / L"temp");
    tmp.set(root / L"temp");
    std::error_code error;
    std::filesystem::create_directories(root / L"exe", error);
    std::filesystem::create_directories(root / L"temp", error);
    REQUIRE_FALSE(error);

    std::string reason;
    const AppPaths paths = AppPaths::resolveWithFallback(root / L"exe", &reason);
    CHECK(paths.portable);
    CHECK(paths.baseDir == root / L"exe" / L"userdata");
    CHECK(paths.localDir == paths.baseDir);
    CHECK(reason.find("portable") != std::string::npos);
    CHECK(reason.rfind("roaming-appdata-denied", 0) == 0);
    ExpectWritableLayout(paths);
}

TEST_CASE("resolveWithFallback uses TEMP when exe-side userdata is denied too",
          "[core][config][fallback]") {
    const ScratchDirectory scratch;
    REQUIRE_FALSE(scratch.path().empty());
    const std::filesystem::path& root = scratch.path();

    EnvironmentVariableGuard appData(L"APPDATA");
    EnvironmentVariableGuard localAppData(L"LOCALAPPDATA");
    EnvironmentVariableGuard temp(L"TEMP");
    EnvironmentVariableGuard tmp(L"TMP");
    CreateRegularFile(root / L"blocked");
    appData.set(root / L"blocked" / L"roaming");
    localAppData.set(root / L"blocked" / L"local");
    temp.set(root / L"temp");
    tmp.set(root / L"temp");
    std::error_code error;
    std::filesystem::create_directories(root / L"temp", error);
    REQUIRE_FALSE(error);

    std::string reason;
    const AppPaths paths =
        AppPaths::resolveWithFallback(root / L"blocked" / L"exe", &reason);
    CHECK_FALSE(paths.portable);
    CHECK(paths.baseDir.parent_path().lexically_normal() ==
          (root / L"temp").lexically_normal());
    CHECK(paths.baseDir.filename().wstring().rfind(L"NotePad-LiteIDE-", 0) == 0);
    CHECK(reason.find("temp") != std::string::npos);
    ExpectWritableLayout(paths);
}

TEST_CASE("resolveWithFallback reports failure when no location is writable",
          "[core][config][fallback]") {
    const ScratchDirectory scratch;
    REQUIRE_FALSE(scratch.path().empty());
    const std::filesystem::path& root = scratch.path();

    EnvironmentVariableGuard appData(L"APPDATA");
    EnvironmentVariableGuard localAppData(L"LOCALAPPDATA");
    EnvironmentVariableGuard temp(L"TEMP");
    EnvironmentVariableGuard tmp(L"TMP");
    CreateRegularFile(root / L"blocked");
    appData.set(root / L"blocked" / L"roaming");
    localAppData.set(root / L"blocked" / L"local");
    temp.set(root / L"blocked" / L"temp");
    tmp.set(root / L"blocked" / L"temp");

    std::string reason;
    const AppPaths paths =
        AppPaths::resolveWithFallback(root / L"blocked" / L"exe", &reason);
    CHECK_FALSE(paths.portable);
    CHECK(reason.find("failed") != std::string::npos);
    CHECK(paths.baseDir == root / L"blocked" / L"roaming" / L"NotePad-LiteIDE");
    std::string error;
    CHECK_FALSE(paths.ensureDirectories(&error));
    CHECK_FALSE(error.empty());
}

TEST_CASE("ensureDirectories reports the full path and Win32 error code",
          "[core][config][fallback][errors]") {
    const ScratchDirectory scratch;
    REQUIRE_FALSE(scratch.path().empty());
    const std::filesystem::path& root = scratch.path();
    CreateRegularFile(root / L"blocked.bin");

    AppPaths paths;
    paths.baseDir = root / L"blocked.bin" / L"config";
    paths.localDir = paths.baseDir;
    paths.configFile = paths.baseDir / L"config.json";
    paths.trustFile = paths.baseDir / L"trust.json";

    std::string error;
    CHECK_FALSE(paths.ensureDirectories(&error));
    CHECK(error.find("cannot create directory") != std::string::npos);
    CHECK(error.find("config") != std::string::npos);
    const bool hasWin32Code =
        error.find("0x") != std::string::npos || error.find("code") != std::string::npos;
    CHECK(hasWin32Code);
}

TEST_CASE("resolveWithFallback forcePortable overrides portable.flag detection",
          "[core][config][fallback][portable]") {
    const ScratchDirectory scratch;
    REQUIRE_FALSE(scratch.path().empty());
    const std::filesystem::path& root = scratch.path();

    EnvironmentVariableGuard appData(L"APPDATA");
    EnvironmentVariableGuard localAppData(L"LOCALAPPDATA");
    EnvironmentVariableGuard temp(L"TEMP");
    EnvironmentVariableGuard tmp(L"TMP");
    appData.set(root / L"roaming");
    localAppData.set(root / L"local");
    temp.set(root / L"temp");
    tmp.set(root / L"temp");
    std::error_code error;
    std::filesystem::create_directories(root / L"exe", error);
    REQUIRE_FALSE(error);

    // CLI --portable without portable.flag: exeDir/userdata wins.
    std::string reason = "not-reset";
    const AppPaths forced = AppPaths::resolveWithFallback(root / L"exe", &reason, true);
    CHECK(reason == "cli-forced-portable");
    CHECK(forced.portable);
    CHECK(forced.baseDir == root / L"exe" / L"userdata");
    CHECK(forced.localDir == root / L"exe" / L"userdata");
    ExpectWritableLayout(forced);

    // Same directory without the flag and without forcePortable: AppData layout.
    std::string standardReason = "not-reset";
    const AppPaths standard = AppPaths::resolveWithFallback(root / L"exe", &standardReason, false);
    CHECK(standardReason.empty());
    CHECK_FALSE(standard.portable);
    CHECK(standard.baseDir == root / L"roaming" / L"NotePad-LiteIDE");
    CHECK(standard.localDir == root / L"local" / L"NotePad-LiteIDE");

    // An existing portable.flag keeps driving the non-forced resolution.
    {
        std::ofstream flag(root / L"exe" / L"portable.flag", std::ios::binary | std::ios::trunc);
        flag << "portable";
    }
    std::string flagReason = "not-reset";
    const AppPaths flagged = AppPaths::resolveWithFallback(root / L"exe", &flagReason);
    CHECK(flagReason.empty());
    CHECK(flagged.portable);
    CHECK(flagged.baseDir == root / L"exe" / L"userdata");

    // %TEMP% must already exist for std::filesystem::temp_directory_path().
    std::filesystem::create_directories(root / L"temp", error);
    REQUIRE_FALSE(error);
    // Forced portable on an unusable exeDir degrades to %TEMP%, never AppData.
    {
        std::ofstream blocker(root / L"exe2", std::ios::binary | std::ios::trunc);
        blocker << "regular file cannot act as the executable directory";
    }
    std::string forcedFailReason = "not-reset";
    const AppPaths forcedFail =
        AppPaths::resolveWithFallback(root / L"exe2", &forcedFailReason, true);
    CHECK(forcedFailReason == "cli-forced-portable->temp");
    CHECK_FALSE(forcedFail.portable);
    const std::filesystem::path expectedTemp =
        root / L"temp" / (std::wstring(L"NotePad-LiteIDE") + L"-" +
                          std::to_wstring(::GetCurrentProcessId()));
    CHECK(forcedFail.baseDir == expectedTemp);
}
