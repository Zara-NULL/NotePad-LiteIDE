// SPDX-License-Identifier: MIT
// Zero-shell isolated build execution (FR-26 / SB-C05 / SB-C06).
// CreateProcessW only, explicit Job Object, streaming UTF-8 line callbacks.
#pragma once

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "core/ThreadPool.hpp"
#include "toolchain/BuildEnvBuilder.hpp"
#include "toolchain/ToolchainTypes.hpp"

namespace npide {

struct BuildCommand {
    std::string label;                 // shown in the output panel
    std::filesystem::path executable;  // absolute compiler/linker path
    std::vector<std::string> arguments;
    std::filesystem::path workingDirectory;
    BuildEnvironment environment;
    std::uint32_t timeoutMs = 0;
    std::uint32_t memoryLimitMb = 0;
    bool mergeStderrIntoStdout = false;
};

struct BuildOutputLine {
    std::string text;      // already decoded to UTF-8
    bool isStderr = false;
};

struct BuildOutcome {
    bool started = false;
    bool ok = false;
    bool cancelled = false;
    bool timedOut = false;
    int exitCode = 0;
    std::uint64_t durationMs = 0;
    std::string error;
};

class IsolatedBuildRunner {
public:
    using LineCallback = std::function<void(const BuildOutputLine&)>;
    using FinishCallback = std::function<void(const BuildOutcome&)>;

    explicit IsolatedBuildRunner(ThreadPool& pool);
    ~IsolatedBuildRunner();

    IsolatedBuildRunner(const IsolatedBuildRunner&) = delete;
    IsolatedBuildRunner& operator=(const IsolatedBuildRunner&) = delete;

    bool start(const BuildCommand& command, LineCallback onLine, FinishCallback onFinish,
               std::string* error);
    void cancel();
    // Graceful stop: CTRL_BREAK/terminate then job kill after grace period.
    void stopAfter(std::uint32_t graceMs);
    bool running() const;
    std::uint32_t processId() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace npide
