// SPDX-License-Identifier: MIT
// Shared fixtures for the toolchain unit tests.
#pragma once

#include <windows.h>

#include <atomic>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "core/ConfigStore.hpp"

namespace npide::test {

namespace fs = std::filesystem;

inline std::wstring widen(std::string_view text) {
    if (text.empty()) {
        return std::wstring();
    }
    const int length = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()),
                                           nullptr, 0);
    std::wstring wide(static_cast<std::size_t>(length > 0 ? length : 0), L'\0');
    if (length > 0) {
        MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), wide.data(),
                            length);
    }
    return wide;
}

inline std::string narrow(std::wstring_view text) {
    if (text.empty()) {
        return std::string();
    }
    const int length = WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()),
                                           nullptr, 0, nullptr, nullptr);
    std::string bytes(static_cast<std::size_t>(length > 0 ? length : 0), '\0');
    if (length > 0) {
        WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), bytes.data(),
                            length, nullptr, nullptr);
    }
    return bytes;
}

inline std::uint64_t processId() {
    return static_cast<std::uint64_t>(::GetCurrentProcessId());
}

namespace detail {

inline std::filesystem::path environmentPath(const wchar_t* name) {
    std::wstring buffer(32768, L'\0');
    const DWORD length =
        ::GetEnvironmentVariableW(name, buffer.data(), static_cast<DWORD>(buffer.size()));
    if (length == 0 || length >= buffer.size()) {
        return {};
    }
    buffer.resize(length);
    return std::filesystem::path(buffer);
}

// An MSYS/Cygwin shell exports TEMP=/tmp, which the native Win32 APIs (temp
// directory, trust policy, sanitized probe environment) cannot use. Some
// sandboxes additionally deny writes outside the build tree, so every candidate
// root is probe-tested before use; the test executable directory (inside the
// build tree) is the final fallback.
inline std::filesystem::path executableDirectory() {
    std::wstring buffer(32768, L'\0');
    const DWORD length =
        ::GetModuleFileNameW(nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));
    if (length == 0 || length >= buffer.size()) {
        return {};
    }
    buffer.resize(length);
    return std::filesystem::path(buffer).parent_path();
}

inline bool canCreateDirectory(const std::filesystem::path& base) {
    if (base.empty()) {
        return false;
    }
    static std::atomic<unsigned> probeCounter{0};
    std::error_code error;
    std::filesystem::create_directories(base, error);
    error.clear();
    const std::filesystem::path probe =
        base / (L"npide_probe_" + std::to_wstring(processId()) + L"_" +
                std::to_wstring(probeCounter.fetch_add(1)));
    const bool created = std::filesystem::create_directories(probe, error);
    const bool usable = !error && (created || std::filesystem::is_directory(probe));
    std::filesystem::remove_all(probe, error);
    return usable;
}

inline std::filesystem::path testTempBase() {
    static const std::filesystem::path base = [] {
        // Repair a POSIX style TEMP/TMP only when a writable root was found.
        bool needsRepair = true;
        for (const wchar_t* name : {L"TEMP", L"TMP"}) {
            const std::filesystem::path value = environmentPath(name);
            if (!value.empty() && value.is_absolute()) {
                needsRepair = false;
            }
        }
        std::vector<std::filesystem::path> candidates;
        if (const std::filesystem::path explicitRoot = environmentPath(L"NPIDE_TEST_TEMP");
            !explicitRoot.empty()) {
            candidates.push_back(explicitRoot);
        }
        for (const wchar_t* name : {L"TEMP", L"TMP"}) {
            const std::filesystem::path value = environmentPath(name);
            if (!value.empty() && value.is_absolute()) {
                candidates.push_back(value);
            }
        }
        const std::filesystem::path exeDir = executableDirectory();
        if (!exeDir.empty()) {
            candidates.push_back(exeDir / L"_npide_test_tmp");
        }
        std::error_code error;
        const std::filesystem::path current = std::filesystem::current_path(error);
        if (!error) {
            candidates.push_back(current / L"_npide_test_tmp");
        }
        for (const std::filesystem::path& candidate : candidates) {
            if (canCreateDirectory(candidate)) {
                if (needsRepair) {
                    ::SetEnvironmentVariableW(L"TEMP", candidate.c_str());
                    ::SetEnvironmentVariableW(L"TMP", candidate.c_str());
                }
                return candidate;
            }
        }
        return std::filesystem::path();
    }();
    return base;
}

}  // namespace detail

class TempDirectory {
public:
    explicit TempDirectory(std::string_view tag) {
        static std::atomic<unsigned> counter{0};
        const std::wstring name = L"npide_tc_" + widen(tag) + L"_" +
                                  std::to_wstring(processId()) + L"_" +
                                  std::to_wstring(counter.fetch_add(1));
        const std::filesystem::path base = detail::testTempBase();
        if (base.empty()) {
            throw std::runtime_error("no usable test temp directory");
        }
        path_ = base / std::filesystem::path(name);
        std::error_code error;
        std::filesystem::remove_all(path_, error);
        error.clear();
        std::filesystem::create_directories(path_, error);
        if (error || !std::filesystem::is_directory(path_)) {
            throw std::runtime_error("cannot create test temp directory '" + narrow(path_.wstring()) +
                                     "' under '" + narrow(base.wstring()) + "': " + error.message());
        }
    }

    ~TempDirectory() {
        std::error_code error;
        fs::remove_all(path_, error);
    }

    TempDirectory(const TempDirectory&) = delete;
    TempDirectory& operator=(const TempDirectory&) = delete;

    const fs::path& path() const { return path_; }

    fs::path child(std::string_view relative) const {
        fs::path result = path_;
        std::string_view text = relative;
        std::size_t begin = 0;
        while (begin <= text.size()) {
            std::size_t end = text.find_first_of("\\/", begin);
            if (end == std::string_view::npos) {
                end = text.size();
            }
            if (end > begin) {
                result /= widen(text.substr(begin, end - begin));
            }
            begin = end + 1;
        }
        return result;
    }

    fs::path ensureDirectory(std::string_view relative) const {
        const fs::path directory = child(relative);
        std::error_code error;
        fs::create_directories(directory, error);
        return directory;
    }

    fs::path writeFile(std::string_view relative, std::string_view content) const {
        const fs::path file = child(relative);
        std::error_code error;
        fs::create_directories(file.parent_path(), error);
        std::ofstream stream(file, std::ios::binary | std::ios::trunc);
        stream.write(content.data(), static_cast<std::streamsize>(content.size()));
        stream.close();
        return file;
    }

private:
    fs::path path_;
};

// Minimal AppPaths for the toolchain layer (AppPaths::resolve belongs to core).
inline AppPaths makeAppPaths(const fs::path& root) {
    AppPaths paths;
    paths.exeDir = root;
    paths.baseDir = root / L"data";
    paths.localDir = root / L"local";
    paths.cacheDir = paths.localDir / L"cache";
    paths.buildCacheDir = paths.localDir / L"build";
    paths.sessionDir = paths.localDir / L"session";
    paths.draftDir = paths.localDir / L"drafts";
    paths.emptySandboxDir = paths.localDir / L"EmptySandbox";
    paths.configFile = paths.baseDir / L"config.json";
    paths.trustFile = paths.baseDir / L"trust.json";
    paths.themesDir = root / L"themes";
    paths.toolchainCacheFile = paths.cacheDir / L"toolchains.json";
    paths.portable = true;
    std::error_code error;
    for (const fs::path& directory : {paths.baseDir, paths.localDir, paths.cacheDir,
                                      paths.buildCacheDir, paths.emptySandboxDir}) {
        fs::create_directories(directory, error);
    }
    return paths;
}

// Creates a small placeholder file (not a real PE image unless requested).
inline fs::path makePlaceholderFile(const fs::path& file) {
    std::error_code error;
    fs::create_directories(file.parent_path(), error);
    std::ofstream stream(file, std::ios::binary | std::ios::trunc);
    stream << "MZ placeholder for toolchain unit tests";
    return file;
}

}  // namespace npide::test
