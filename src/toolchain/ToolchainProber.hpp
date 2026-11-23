// SPDX-License-Identifier: MIT
// Concurrent multi-source host toolchain discovery (FR-23 / W5.1-W5.3).
// All probe processes are read-only, timeout-bound and run from an empty
// sandbox directory with a minimal environment (SB-C02/SB-C04).
#pragma once

#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "core/ThreadPool.hpp"
#include "toolchain/ToolchainTypes.hpp"

namespace npide {

struct AppPaths;
class ToolchainCache;
class ToolchainTrustPolicy;

struct ProbeReport {
    ToolchainSnapshot snapshot;
    std::uint64_t elapsedMs = 0;
    std::vector<std::string> warnings;
};

class ToolchainProber {
public:
    ToolchainProber(AppPaths paths, std::shared_ptr<ToolchainTrustPolicy> trustPolicy,
                    ThreadPool& pool);
    ~ToolchainProber();

    ToolchainProber(const ToolchainProber&) = delete;
    ToolchainProber& operator=(const ToolchainProber&) = delete;

    using DoneCallback = std::function<void(const ProbeReport&)>;

    // Full probe (first run or manual refresh). Runs on the pool.
    void probeAsync(DoneCallback done);

    // Loads the cached snapshot if still valid; otherwise returns nullptr.
    std::shared_ptr<const ToolchainSnapshot> loadCached();

    // Cached snapshot currently held in memory.
    std::shared_ptr<const ToolchainSnapshot> snapshot() const;

    // Individual probers (public for unit tests).
    static void probeMsvc(std::vector<ToolchainInfo>* out, std::vector<std::string>* warnings,
                          const ToolchainTrustPolicy& policy, const AppPaths& paths);
    static void probeClangAndGcc(std::vector<ToolchainInfo>* out,
                                 std::vector<std::string>* warnings,
                                 const ToolchainTrustPolicy& policy, const AppPaths& paths);
    static void probeBuildTools(std::vector<ToolchainInfo>* out,
                                std::vector<std::string>* warnings,
                                const ToolchainTrustPolicy& policy, const AppPaths& paths);

    // Deduplicates and sorts a raw toolchain list deterministically.
    static std::vector<ToolchainInfo> normalize(std::vector<ToolchainInfo> toolchains);

    bool probing() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace npide
