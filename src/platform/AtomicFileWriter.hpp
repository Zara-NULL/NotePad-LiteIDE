// SPDX-License-Identifier: MIT
// Atomic file replacement: temp file in the same directory -> FlushFileBuffers
// -> MoveFileExW(REPLACE_EXISTING) (SB-D02 / SV-10).
#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

namespace npide {

struct AtomicWriteOptions {
    bool flushToDisk = true;
    bool preserveAttributes = true;   // read-only flag is preserved and re-applied
    bool preserveTimestamps = false;
};

// Writes `bytes` to `target` atomically. On any failure the original file is
// left untouched and a hidden temp file is cleaned up.
bool atomicWriteFile(const std::filesystem::path& target, std::string_view bytes,
                     const AtomicWriteOptions& options, std::string* error);

struct FileInfo {
    bool exists = false;
    std::uint64_t size = 0;
    std::uint64_t lastWriteTime = 0;  // FILETIME as uint64
    FileInfo() = default;
};

std::optional<FileInfo> queryFileInfo(const std::filesystem::path& path);

// Reads raw bytes (used by reload / external change detection).
bool readAllBytes(const std::filesystem::path& path, std::string* out, std::string* error,
                  std::uint64_t maxBytes = 0);

bool ensureDirectory(const std::filesystem::path& directory, std::string* error);

// Creates a unique empty file inside `directory` (used for dirty-marker tests).
bool createEmptyFile(const std::filesystem::path& path, std::string* error);

}  // namespace npide
