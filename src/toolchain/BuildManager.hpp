// SPDX-License-Identifier: MIT
// High level build orchestration for F7 / F5 (FR-25/26/27, W5.5-W5.6).
#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "core/Settings.hpp"
#include "core/ThreadPool.hpp"
#include "toolchain/BuildEnvBuilder.hpp"
#include "toolchain/IsolatedBuildRunner.hpp"
#include "toolchain/OutputParser.hpp"
#include "toolchain/ToolchainCache.hpp"
#include "toolchain/ToolchainTypes.hpp"

namespace npide {

struct AppPaths;

struct BuildTarget {
    std::filesystem::path sourceFile;
    std::string toolchainId;                // empty -> auto select by extension
    bool debugBuild = true;
    bool runAfterBuild = false;
    bool forceRebuild = false;
    std::vector<std::string> extraFlags;
    // v1.4.0 (BUILD-R9-01 / BR-74): when hasPreset is true the command line,
    // rebuild fingerprint, output path and run options all come from this
    // structured BuildPreset instead of the legacy bool/extraFlags pair.
    bool hasPreset = false;
    BuildPreset preset;
};

struct BuildState {
    bool building = false;
    bool lastOk = false;
    bool cancelled = false;
    bool timedOut = false;
    int exitCode = 0;
    std::uint64_t durationMs = 0;
    std::filesystem::path outputExecutable;
    std::string toolchainBanner;
    std::vector<BuildDiagnostic> diagnostics;
    std::size_t errorCount = 0;
    std::size_t warningCount = 0;
};

class BuildManager {
public:
    using OutputListener = std::function<void(std::string_view line, bool isStderr)>;
    using DiagnosticListener = std::function<void(const BuildDiagnostic& diagnostic)>;
    using FinishListener = std::function<void(const BuildState& state)>;
    using RunExitListener = std::function<void(int exitCode, bool cancelled)>;

    BuildManager(AppPaths paths, std::shared_ptr<ToolchainCache> cache,
                 std::shared_ptr<BuildEnvBuilder> envBuilder, ThreadPool& pool);
    ~BuildManager();

    BuildManager(const BuildManager&) = delete;
    BuildManager& operator=(const BuildManager&) = delete;

    void setSnapshot(std::shared_ptr<const ToolchainSnapshot> snapshot);
    std::shared_ptr<const ToolchainSnapshot> snapshot() const;

    void setWorkspaceTrusted(bool trusted);
    bool workspaceTrusted() const;

    // Toolchain selection: explicit id > per-extension default > first valid.
    void setActiveToolchainId(std::string id);
    std::string activeToolchainId() const;
    const ToolchainInfo* selectToolchain(const std::filesystem::path& sourceFile) const;

    // FR-28: registers a user-confirmed manual toolchain (the toolchain panel's
    // "browse + explicit high-risk confirmation" flow). The entry is marked
    // `manuallyApproved = true` and may then be executed even when it lives in
    // an L3 location; automatic probing never discovers L3 paths (SB-C01).
    bool addManualToolchain(const ToolchainInfo& toolchain, std::string* error);
    std::vector<ToolchainInfo> manualToolchains() const;

    // F7 / F5. Returns false with `error` when a build is already running or no
    // trusted toolchain is available.
    bool startBuild(const BuildTarget& target, OutputListener onOutput,
                    DiagnosticListener onDiagnostic, FinishListener onFinish,
                    std::string* error);
    // Runs the last successful executable without recompiling (F5 when cached).
    bool runExecutable(const std::filesystem::path& executable, RunExitListener onExit,
                       std::string* error);
    // v1.4.0 (BUILD-R9-01): runs a built executable with preset-provided
    // arguments, additional "KEY=VALUE" environment variables, working
    // directory and subsystem ("Console" creates a new console, "Windows" keeps
    // the GUI process windowless). Empty workingDirectory = executable dir.
    bool runExecutableWithOptions(const std::filesystem::path& executable,
                                  const std::vector<std::string>& arguments,
                                  const std::vector<std::string>& environmentVars,
                                  const std::filesystem::path& workingDirectory,
                                  const std::string& subsystem, RunExitListener onExit,
                                  std::string* error);

    // Convenience for the UI layer: builds a preset-driven BuildTarget.
    static BuildTarget makePresetTarget(const std::filesystem::path& sourceFile,
                                        const BuildPreset& preset, bool runAfterBuild = false);

    void cancel();
    void stopAfter(std::uint32_t graceMs);
    bool busy() const;
    BuildState state() const;

    // True when the cached object/executable is newer than the source and the
    // compile flags did not change (FR-27 skip-rebuild path).
    bool needsRebuild(const BuildTarget& target) const;

    int cpuCount() const;
    std::filesystem::path buildCacheDirectory() const;
    static std::string makeToolchainBanner(const ToolchainInfo& toolchain, bool fromCache,
                                           std::uint64_t loadMicros);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace npide
