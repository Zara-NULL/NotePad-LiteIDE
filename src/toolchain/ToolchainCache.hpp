// SPDX-License-Identifier: MIT
// Persisted toolchain snapshot + captured MSVC environment (FR-24 / SB-C07).
#pragma once

#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <string>

#include "toolchain/ToolchainTypes.hpp"

namespace npide {

struct AppPaths;

struct CacheValidation {
    bool valid = false;
    std::string reason;
};

class ToolchainCache {
public:
    explicit ToolchainCache(AppPaths paths);

    // Snapshot load/save (JSON, atomic write).
    std::optional<ToolchainSnapshot> load(std::string* error,
                                          CacheValidation* validation = nullptr);
    bool save(const ToolchainSnapshot& snapshot, std::string* error);
    // Quick fingerprint validation (SB-C07: < 0.5 ms per executable).
    static CacheValidation validate(const ToolchainSnapshot& snapshot);

    // MSVC environment snapshots captured once via vcvars in a sandbox.
    bool saveEnvironmentSnapshot(const std::string& toolchainId,
                                 const std::map<std::string, std::string>& environment,
                                 const std::string& fingerprint, std::string* error);
    std::optional<std::map<std::string, std::string>> loadEnvironmentSnapshot(
        const std::string& toolchainId, const std::string& fingerprint);

    // Statistics for the toolchain panel / benchmarks.
    std::uint64_t lastLoadMicroseconds() const;
    void setLastLoadMicroseconds(std::uint64_t micros);
    std::filesystem::path snapshotPath() const;
    std::filesystem::path environmentPath() const;

    void invalidate();

private:
    AppPaths paths_;
    std::uint64_t lastLoadMicros_ = 0;
};

}  // namespace npide
