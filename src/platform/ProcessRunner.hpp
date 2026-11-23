// SPDX-License-Identifier: MIT
// CreateProcessW based execution with strict quoting (SB-C05) and Windows Job
// Objects (SB-C06). Never goes through cmd.exe / ShellExecute (RED-05).
#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "core/ThreadPool.hpp"

namespace npide {

struct ProcessOptions {
    // Absolute UTF-8 path passed as lpApplicationName.
    std::string executable;
    // UTF-8 arguments; each one is quoted exactly once by the runner.
    std::vector<std::string> arguments;
    // UTF-8 working directory. Never a user source root for probes (SB-C04).
    std::string workingDirectory;
    // Extra environment overrides (UTF-8 key=value) applied over the base block.
    std::vector<std::pair<std::string, std::string>> environment;
    // When false only the minimal system environment is inherited (default).
    bool inheritParentEnvironment = true;
    // When non-empty the child environment is exactly these variables (+system).
    std::vector<std::pair<std::string, std::string>> environmentBlock;
    std::uint32_t timeoutMs = 0;         // 0 = no timeout
    std::uint32_t memoryLimitMb = 0;     // 0 = no explicit job memory cap
    // Security (SB-C06 / SR-06): probes and builds must run inside a Job Object
    // so the whole tree can always be killed. When true, a launch that cannot
    // create/assign the job is refused instead of running unbounded.
    bool requireJobObject = true;
    bool hideWindow = true;
    // For LSP child processes: keep stdin open and writable via writeStdin().
    bool interactiveStdin = false;
    // For running a built console program (F5): give it its own console.
    bool createNewConsole = false;
    bool mergeStderrIntoStdout = false;
    bool captureStdout = true;
    bool captureStderr = true;
    std::string stdinData;
    std::size_t maxCapturedOutputBytes = 16u * 1024u * 1024u;
};

struct ProcessResult {
    bool started = false;
    bool completed = false;
    bool timedOut = false;
    bool cancelled = false;
    std::uint32_t exitCode = 0;
    std::string stdoutBytes;
    std::string stderrBytes;
    std::uint64_t durationMs = 0;
    std::string error;
};

using ProcessOutputCallback = std::function<void(std::string_view chunk, bool isStderr)>;
using ProcessExitCallback = std::function<void(const ProcessResult&)>;

class ProcessRunner {
public:
    // Runs to completion (blocking). Used for short read-only probes.
    static ProcessResult run(const ProcessOptions& options);

    class AsyncJob {
    public:
        virtual ~AsyncJob() = default;
        virtual bool valid() const = 0;
        virtual bool running() const = 0;
        virtual std::uint32_t processId() const = 0;
        // Kills the entire process tree through the Job Object immediately.
        virtual void cancel() = 0;
        // Asks the process to exit gracefully, then kills the job after
        // `graceMs` if it is still alive (used by "stop build").
        virtual void terminateAfter(std::uint32_t graceMs) = 0;
        // Writes bytes to the child stdin (interactiveStdin mode only).
        virtual bool writeStdin(std::string_view bytes) = 0;
        virtual void closeStdin() = 0;
    };

    // Starts a process asynchronously. Output chunks are delivered on the
    // provided pool; the exit callback fires exactly once.
    static std::unique_ptr<AsyncJob> start(const ProcessOptions& options,
                                           ProcessOutputCallback onOutput,
                                           ProcessExitCallback onExit,
                                           ThreadPool& pool);

    // Launches a detached child process (no shell, no inherited handles) for
    // "new window" / "detach tab" commands (BR-06). Absolute paths are required
    // (long paths are normalised to the \\?\ form); arguments are quoted with
    // the same CommandLineToArgvW rules as run()/start(). Process and thread
    // handles are closed immediately: the caller never owns the child.
    static bool launchDetached(const std::string& utf8Executable,
                               const std::vector<std::string>& utf8Arguments,
                               const std::string& utf8WorkingDirectory, std::string* error);

    // Converts raw console bytes (UTF-8 / UTF-16LE / OEM / ANSI) to UTF-8
    // without mojibake (RSK-07).
    static std::string decodeOutput(const std::string& bytes);
};

// --- command line construction (CommandLineToArgvW compatible) ------------
std::wstring quoteWindowsArgument(std::wstring_view argument);
std::wstring buildCommandLine(std::wstring_view executable,
                              const std::vector<std::wstring>& arguments);

// Builds a UTF-16 double-NUL terminated environment block.
// Keys are compared case-insensitively and sorted as Windows requires.
std::vector<wchar_t> buildEnvironmentBlock(
    const std::vector<std::pair<std::string, std::string>>& variables);

// Duplicate of the current process environment as UTF-8 pairs.
std::vector<std::pair<std::string, std::string>> captureCurrentEnvironment();

}  // namespace npide
