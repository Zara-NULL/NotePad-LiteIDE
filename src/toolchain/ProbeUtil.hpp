// SPDX-License-Identifier: MIT
// Internal toolchain helper layer: read-only metadata inspection, bounded
// read-only probe execution (SB-C02/SB-C04) and version parsing. This header
// is private to src/toolchain; it is not a stable public interface.
#pragma once

#include <cstdint>
#include <filesystem>
#include <future>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace npide {
struct AppPaths;
}

namespace npide::probe {

namespace fs = std::filesystem;

// ---------------------------------------------------------------------------
// Fingerprints (SB-C07): "v1;sz=<size>;mt=<filetime hex>;ver=<version>".
// The size + mtime prefix is what ToolchainCache re-checks through a single
// GetFileAttributesExW call per executable (< 0.5 ms).
// ---------------------------------------------------------------------------
struct FingerprintParts {
    bool ok = false;
    std::uint64_t size = 0;
    std::uint64_t lastWrite = 0;  // FILETIME as uint64
    std::string version;
};

std::string makeFingerprint(std::uint64_t size, std::uint64_t lastWrite,
                            std::string_view version);
FingerprintParts parseFingerprint(std::string_view fingerprint);
FingerprintParts fileFingerprintParts(const fs::path& file);
std::string computeFingerprint(const fs::path& file);

// ---------------------------------------------------------------------------
// File version resource (VS_FIXEDFILEINFO). The compiler is never executed to
// learn its version: cl.exe FileVersion is 19.51.36260 while the VC tools
// directory says 14.51.36231, so the resource is the only accurate source.
// ---------------------------------------------------------------------------
struct FileVersion {
    bool ok = false;
    std::uint16_t major = 0;
    std::uint16_t minor = 0;
    std::uint16_t patch = 0;
    std::uint16_t build = 0;
    std::string text;  // "19.51.36260" (trailing ".0" trimmed)
};

FileVersion readFileVersion(const fs::path& executable);

// ---------------------------------------------------------------------------
// Read-only filesystem helpers (never recursive beyond one level).
// ---------------------------------------------------------------------------
bool fileExists(const fs::path& path);
bool directoryExists(const fs::path& path);
bool isRegularExecutable(const fs::path& path);
std::vector<fs::path> listSubdirectories(const fs::path& parent);
// Returns <parent>/<name> when it exists and is a file.
std::optional<fs::path> childFile(const fs::path& parent, std::string_view name);
fs::path highestVersionSubdirectory(const fs::path& parent);

enum class PeArch : std::uint8_t { Unknown = 0, X86, X64, Arm64 };
PeArch detectPeArch(const fs::path& binary);

// ---------------------------------------------------------------------------
// Version / text helpers.
// ---------------------------------------------------------------------------
std::vector<long long> parseVersionComponents(std::string_view text);
std::string extractVersion(std::string_view text);      // first d.d[.d[.d]]
std::string lastVersionInText(std::string_view text);   // last standalone d.d[.d]
int compareVersions(std::string_view a, std::string_view b);
std::string firstLine(std::string_view text);
std::string trimCopy(std::string_view text);
std::string lowerAscii(std::string_view text);
bool equalsAsciiI(std::string_view a, std::string_view b);
bool containsAsciiI(std::string_view text, std::string_view needle);

// ---------------------------------------------------------------------------
// Hashing / encoding helpers.
// ---------------------------------------------------------------------------
std::uint64_t fnv1a64(std::string_view data, std::uint64_t seed = 0xcbf29ce484222325ull);
std::string hex64(std::uint64_t value);
std::wstring widen(std::string_view text);
std::string narrow(std::wstring_view text);
std::string absolutePathString(const fs::path& path);
bool pathEqualsI(const fs::path& a, const fs::path& b);

// ---------------------------------------------------------------------------
// Bounded read-only probe execution. CreateProcessW only (through the platform
// ProcessRunner): empty sandbox CWD, minimal environment, hidden window and a
// hard timeout. Nothing is ever executed through cmd.exe / powershell.
// ---------------------------------------------------------------------------
struct ProbeRunResult {
    bool started = false;
    bool timedOut = false;
    bool ok = false;
    std::uint32_t exitCode = 0;
    std::string output;  // stdout + stderr, already decoded to UTF-8
    std::string error;
};

ProbeRunResult runReadOnlyProbe(const AppPaths& paths, const fs::path& executable,
                                const std::vector<std::string>& arguments,
                                std::uint32_t timeoutMs);

// Environment access (read-only, never mutated: CON-06).
std::optional<std::string> environmentVariable(std::string_view name);
std::vector<fs::path> pathDirectoriesFromEnvironment();

// ---------------------------------------------------------------------------
// Bounded fan-out helper: runs `fn` for every item with at most `maxParallel`
// concurrent calls and returns results in input order.
// ---------------------------------------------------------------------------
template <typename Item, typename Fn>
auto parallelMap(const std::vector<Item>& items, std::size_t maxParallel, Fn fn)
    -> std::vector<std::invoke_result_t<Fn, const Item&>> {
    using Result = std::invoke_result_t<Fn, const Item&>;
    std::vector<Result> results;
    results.reserve(items.size());
    const std::size_t width = maxParallel == 0 ? 1 : maxParallel;
    for (std::size_t begin = 0; begin < items.size(); begin += width) {
        const std::size_t end = begin + width < items.size() ? begin + width : items.size();
        std::vector<std::future<Result>> futures;
        futures.reserve(end - begin);
        for (std::size_t index = begin; index < end; ++index) {
            futures.push_back(std::async(std::launch::async,
                                         [&fn, &items, index]() { return fn(items[index]); }));
        }
        for (auto& future : futures) {
            results.push_back(future.get());
        }
    }
    return results;
}

}  // namespace npide::probe
