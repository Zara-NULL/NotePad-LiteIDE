// SPDX-License-Identifier: MIT
// Path / file identity validation and traversal guards
// (SB-D04 invalid names, SB-I03 blacklists and NTFS junction cycles).
#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_set>

namespace npide {

struct PathValidation {
    bool valid = false;
    std::string reason;
    std::string normalized;      // absolute normalized form when valid
};

class PathSanitizer {
public:
    // Validates a user-supplied path (CLI, drag & drop, file tree): illegal
    // control characters, reserved device names, NUL truncation, long paths.
    static PathValidation validateOpenPath(std::string_view userPath);

    // Directory names never traversed by index/search (.ssh, .gnupg, node_modules...).
    static bool isBlacklistedDirectory(std::string_view name);
    static bool isSensitiveDirectory(const std::filesystem::path& dir);

    // Normalizes a path for storage in the trust list.
    static std::string normalizeForTrust(const std::filesystem::path& path);

    struct FileIdentity {
        std::uint32_t volumeSerial = 0;
        std::uint64_t fileIndex = 0;
        bool operator==(const FileIdentity&) const = default;
    };

    static std::optional<FileIdentity> fileIdentity(const std::filesystem::path& path);

    // Tracks visited directory identities to break junction/symlink cycles.
    class CycleGuard {
    public:
        // Returns false when this identity was already visited (cycle).
        bool visit(const std::filesystem::path& path);
        void reset();
        std::size_t visitedCount() const { return seen_.size(); }

    private:
        std::unordered_set<std::uint64_t> seen_;
    };
};

// Convenience: true when `path` points into a sensitive user area.
bool IsSensitiveUserArea(const std::filesystem::path& path);

}  // namespace npide
