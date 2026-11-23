// SPDX-License-Identifier: MIT
// Shared helpers for the intelligence unit tests (no Catch2 main here).
#pragma once

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <random>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <vector>

#include "core/ThreadPool.hpp"

namespace npide::test {

namespace fs = std::filesystem;

// Debug builds compile tree-sitter's vendored C sources with /Od and RTC1, so
// the wall-clock gates are scaled for Debug; the Release/RelWithDebInfo gate is
// the requirement value (parsed and reported by CI).
// ASan instrumentation slows hot parsers ~4-5x (the Lua grammar measured
// ~6.3x on this host); only the sanitizer build gets the scaled wall-clock
// gates. The non-ASan Release values stay exactly at the requirement budget
// (AC-03 etc.) and are reported by CI.
#if defined(__SANITIZE_ADDRESS__)
inline constexpr double kPerfScale = 8.0;
#else
inline constexpr double kPerfScale = 1.0;
#endif

#if defined(NDEBUG)
inline constexpr double kParseBudgetMs = 40.0 * kPerfScale;
inline constexpr double kIncrementalBudgetMs = 3.0 * kPerfScale;
inline constexpr double kCompletionBudgetMs = 30.0 * kPerfScale;
#else
inline constexpr double kParseBudgetMs = 1200.0 * kPerfScale;
inline constexpr double kIncrementalBudgetMs = 60.0 * kPerfScale;
// Debug /Od completion is ~5-15x slower than Release; this is a build-config
// sanity bound only (the 30 ms requirement is gated by the Release branch).
inline constexpr double kCompletionBudgetMs = 250.0 * kPerfScale;
#endif
inline constexpr double kBreadcrumbBudgetMs = 2.0 * kPerfScale;
inline constexpr double kBreadcrumbDebugBudgetMs = 6.0 * kPerfScale;
#if defined(NDEBUG)
inline constexpr double kIndexBudgetMs = 3000.0 * kPerfScale;
#else
inline constexpr double kIndexBudgetMs = 20000.0 * kPerfScale;
#endif

// Creates a unique directory under the system temp directory (removed on
// destruction). Test-only helper; production code never writes temp files.
class TempDir {
public:
    explicit TempDir(std::string_view tag = "npide_intel") {
        static std::mt19937_64 generator{std::random_device{}()};
        std::error_code error;
        fs::path base = fs::temp_directory_path(error);
        if (error || base.empty()) base = fs::current_path(error);
        for (int attempt = 0; attempt < 32; ++attempt) {
            const fs::path candidate =
                base / (std::string(tag) + "_" + std::to_string(generator()) + "_" + std::to_string(attempt));
            std::error_code createError;
            if (fs::create_directories(candidate, createError) || fs::is_directory(candidate)) {
                path_ = candidate;
                break;
            }
        }
    }
    ~TempDir() {
        std::error_code error;
        if (!path_.empty()) fs::remove_all(path_, error);
    }
    TempDir(const TempDir&) = delete;
    TempDir& operator=(const TempDir&) = delete;

    const fs::path& path() const { return path_; }
    fs::path join(std::string_view relative) const { return path_ / fs::path(std::string(relative)); }

    // Writes `content` to path, creating parent directories.
    static bool writeFile(const fs::path& file, std::string_view content) {
        std::error_code error;
        if (!file.parent_path().empty()) fs::create_directories(file.parent_path(), error);
        std::ofstream stream(file, std::ios::binary | std::ios::trunc);
        if (!stream) return false;
        stream.write(content.data(), static_cast<std::streamsize>(content.size()));
        return stream.good();
    }

private:
    fs::path path_;
};

inline std::string readFile(const fs::path& file) {
    std::ifstream stream(file, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>());
}

inline double elapsedMs(std::chrono::steady_clock::time_point start,
                        std::chrono::steady_clock::time_point end) {
    return std::chrono::duration<double, std::milli>(end - start).count();
}

inline std::string makeTenThousandLineCpp() {
    std::string text = "#include <vector>\n\nnamespace demo {\n\n";
    text.reserve(400 * 1024);
    for (int function = 0; function < 500; ++function) {
        text += "int compute_" + std::to_string(function) + "(int value) {\n";
        for (int line = 0; line < 19; ++line) {
            text += "    value = value + " + std::to_string(line) + ";\n";
        }
        text += "    return value;\n}\n\n";
    }
    text += "}  // namespace demo\n";
    return text;
}

inline std::string makeTenThousandLineLua() {
    std::string text = "local module = {}\n\n";
    text.reserve(300 * 1024);
    for (int function = 0; function < 1000; ++function) {
        text += "function module.compute_" + std::to_string(function) + "(value)\n";
        for (int line = 0; line < 8; ++line) {
            text += "    value = value + " + std::to_string(line) + "\n";
        }
        text += "    return value\nend\n\n";
    }
    text += "return module\n";
    return text;
}

inline std::string makeTenThousandLineJson() {
    // A typical 10,000 line JSON document (~110 KB): a settings object with a
    // 9,990 entry numeric array, one value per line.
    std::string text = "{\n  \"name\": \"demo\",\n  \"values\": [\n";
    text.reserve(160 * 1024);
    for (int index = 0; index < 9990; ++index) {
        text += "    " + std::to_string(index);
        if (index != 9989) text.push_back(',');
        text.push_back('\n');
    }
    text += "  ],\n  \"enabled\": true\n}\n";
    return text;
}

inline void waitForBackground(int timeoutMs, const std::function<bool()>& done) {
    const auto start = std::chrono::steady_clock::now();
    while (!done()) {
        if (elapsedMs(start, std::chrono::steady_clock::now()) > static_cast<double>(timeoutMs)) return;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
}

// Warning free environment lookup for tests (_dupenv_s instead of getenv).
inline std::string environmentValue(const char* name) {
    char* buffer = nullptr;
    std::size_t length = 0;
    if (_dupenv_s(&buffer, &length, name) != 0 || buffer == nullptr) return {};
    std::string value(buffer);
    std::free(buffer);
    return value;
}

}  // namespace npide::test
