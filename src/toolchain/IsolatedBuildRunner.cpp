// SPDX-License-Identifier: MIT
// Zero-shell isolated build execution (FR-26 / SB-C05 / SB-C06).
// The platform ProcessRunner owns CreateProcessW + the Job Object; this layer
// only splits the raw pipe bytes into decoded UTF-8 lines and guarantees that
// the finish callback is delivered exactly once.
#include "core/ConfigStore.hpp"  // must precede IsolatedBuildRunner.hpp (AppPaths is a member)
#include "toolchain/IsolatedBuildRunner.hpp"

#include <atomic>
#include <chrono>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "platform/ProcessRunner.hpp"
#include "toolchain/OutputParser.hpp"
#include "toolchain/ProbeUtil.hpp"

namespace npide {

namespace {

constexpr std::size_t kMaxPartialLineBytes = 1u * 1024u * 1024u;

struct RunnerState {
    mutable std::mutex mutex;
    std::unique_ptr<ProcessRunner::AsyncJob> job;
    std::vector<std::unique_ptr<ProcessRunner::AsyncJob>> retired;
    std::string stdoutRemainder;
    std::string stderrRemainder;
    IsolatedBuildRunner::LineCallback onLine;
    IsolatedBuildRunner::FinishCallback onFinish;
    std::atomic<bool> running{false};
    std::atomic<bool> finishDelivered{false};
    std::atomic<std::uint32_t> processId{0};
    std::atomic<bool> started{false};
    std::chrono::steady_clock::time_point began{};

    void deliverLine(const std::string& rawLine, bool isStderr) {
        if (rawLine.empty()) {
            return;
        }
        IsolatedBuildRunner::LineCallback callback;
        {
            std::lock_guard<std::mutex> lock(mutex);
            callback = onLine;
        }
        if (!callback) {
            return;
        }
        const std::string decoded = OutputParser::decodeLine(rawLine);
        if (decoded.empty()) {
            return;
        }
        BuildOutputLine line;
        line.text = decoded;
        line.isStderr = isStderr;
        try {
            callback(line);
        } catch (...) {
        }
    }

    void consumeChunk(std::string_view chunk, bool isStderr) {
        std::vector<std::string> lines;
        std::string overflow;
        {
            std::lock_guard<std::mutex> lock(mutex);
            std::string& remainder = isStderr ? stderrRemainder : stdoutRemainder;
            remainder.append(chunk.data(), chunk.size());
            std::size_t newline = remainder.find('\n');
            while (newline != std::string::npos) {
                std::string line = remainder.substr(0, newline);
                remainder.erase(0, newline + 1);
                if (!line.empty() && line.back() == '\r') {
                    line.pop_back();
                }
                lines.push_back(std::move(line));
                newline = remainder.find('\n');
            }
            if (remainder.size() > kMaxPartialLineBytes) {
                overflow.swap(remainder);
                remainder.clear();
            }
        }
        for (const std::string& line : lines) {
            deliverLine(line, isStderr);
        }
        if (!overflow.empty()) {
            deliverLine(overflow, isStderr);
        }
    }

    void flushRemainders() {
        std::string stdoutLine;
        std::string stderrLine;
        {
            std::lock_guard<std::mutex> lock(mutex);
            stdoutLine.swap(stdoutRemainder);
            stderrLine.swap(stderrRemainder);
        }
        if (!stdoutLine.empty() && stdoutLine.back() == '\r') {
            stdoutLine.pop_back();
        }
        if (!stderrLine.empty() && stderrLine.back() == '\r') {
            stderrLine.pop_back();
        }
        deliverLine(stdoutLine, false);
        deliverLine(stderrLine, true);
    }

    void finish(const ProcessResult& result, bool cancelled) {
        flushRemainders();
        if (finishDelivered.exchange(true)) {
            return;
        }
        running.store(false);
        IsolatedBuildRunner::FinishCallback callback;
        {
            std::lock_guard<std::mutex> lock(mutex);
            callback = onFinish;
        }
        if (!callback) {
            return;
        }
        BuildOutcome outcome;
        outcome.started = started.load();
        outcome.ok = result.started && result.completed && !result.timedOut && !cancelled &&
                     !result.cancelled && result.exitCode == 0;
        outcome.cancelled = cancelled || result.cancelled;
        outcome.timedOut = result.timedOut;
        outcome.exitCode = static_cast<int>(result.exitCode);
        const auto now = std::chrono::steady_clock::now();
        outcome.durationMs = static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(now - began).count());
        if (!result.error.empty()) {
            outcome.error = result.error;
        }
        try {
            callback(outcome);
        } catch (...) {
        }
    }
};

}  // namespace

struct IsolatedBuildRunner::Impl {
    ThreadPool* pool = nullptr;
    std::shared_ptr<RunnerState> state;
};

IsolatedBuildRunner::IsolatedBuildRunner(ThreadPool& pool) : impl_(std::make_unique<Impl>()) {
    impl_->pool = &pool;
    impl_->state = std::make_shared<RunnerState>();
}

IsolatedBuildRunner::~IsolatedBuildRunner() {
    if (impl_ && impl_->state) {
        cancel();
    }
}

bool IsolatedBuildRunner::start(const BuildCommand& command, LineCallback onLine,
                                FinishCallback onFinish, std::string* error) {
    const std::shared_ptr<RunnerState> state = impl_->state;
    bool expected = false;
    if (!state->running.compare_exchange_strong(expected, true)) {
        if (error != nullptr) {
            *error = "已有构建任务正在运行";
        }
        return false;
    }
    if (impl_->pool == nullptr) {
        state->running.store(false);
        if (error != nullptr) {
            *error = "线程池不可用";
        }
        return false;
    }
    if (command.executable.empty() || !probe::isRegularExecutable(command.executable)) {
        state->running.store(false);
        if (error != nullptr) {
            *error = "构建可执行文件不存在: " + probe::narrow(command.executable.wstring());
        }
        return false;
    }
    {
        std::lock_guard<std::mutex> lock(state->mutex);
        state->onLine = std::move(onLine);
        state->onFinish = std::move(onFinish);
        state->stdoutRemainder.clear();
        state->stderrRemainder.clear();
        state->finishDelivered.store(false);
        state->started.store(false);
    }
    ProcessOptions options;
    options.executable = probe::narrow(command.executable.wstring());
    options.arguments = command.arguments;
    std::filesystem::path workingDirectory = command.workingDirectory;
    if (workingDirectory.empty()) {
        workingDirectory = command.executable.parent_path();
    }
    options.workingDirectory = probe::narrow(workingDirectory.wstring());
    options.environmentBlock = command.environment.variables;
    options.inheritParentEnvironment = false;
    options.timeoutMs = command.timeoutMs;
    options.memoryLimitMb = command.memoryLimitMb;
    options.hideWindow = true;
    options.captureStdout = true;
    options.captureStderr = true;
    options.mergeStderrIntoStdout = command.mergeStderrIntoStdout;
    state->began = std::chrono::steady_clock::now();
    state->started.store(true);
    ProcessOutputCallback onOutput = [state](std::string_view chunk, bool isStderr) {
        try {
            state->consumeChunk(chunk, isStderr);
        } catch (...) {
        }
    };
    ProcessExitCallback onExit = [state](const ProcessResult& result) {
        try {
            state->finish(result, result.cancelled);
        } catch (...) {
            state->running.store(false);
        }
    };
    std::unique_ptr<ProcessRunner::AsyncJob> job =
        ProcessRunner::start(options, std::move(onOutput), std::move(onExit), *impl_->pool);
    if (!job || !job->valid()) {
        state->running.store(false);
        if (error != nullptr) {
            *error = "CreateProcessW 启动失败";
        }
        return false;
    }
    state->processId.store(job->processId());
    {
        std::lock_guard<std::mutex> lock(state->mutex);
        if (state->job) {
            // Keep finished jobs alive until the runner is destroyed so that a
            // callback still running on a pool thread never sees a freed job.
            state->retired.push_back(std::move(state->job));
        }
        state->job = std::move(job);
    }
    return true;
}

void IsolatedBuildRunner::cancel() {
    const std::shared_ptr<RunnerState> state = impl_ ? impl_->state : nullptr;
    if (!state) {
        return;
    }
    ProcessRunner::AsyncJob* job = nullptr;
    {
        std::lock_guard<std::mutex> lock(state->mutex);
        job = state->job.get();
    }
    if (job != nullptr) {
        job->cancel();
    }
}

void IsolatedBuildRunner::stopAfter(std::uint32_t graceMs) {
    const std::shared_ptr<RunnerState> state = impl_ ? impl_->state : nullptr;
    if (!state) {
        return;
    }
    ProcessRunner::AsyncJob* job = nullptr;
    {
        std::lock_guard<std::mutex> lock(state->mutex);
        job = state->job.get();
    }
    if (job != nullptr) {
        job->terminateAfter(graceMs);
    }
}

bool IsolatedBuildRunner::running() const {
    const std::shared_ptr<RunnerState> state = impl_ ? impl_->state : nullptr;
    return state ? state->running.load() : false;
}

std::uint32_t IsolatedBuildRunner::processId() const {
    const std::shared_ptr<RunnerState> state = impl_ ? impl_->state : nullptr;
    return state ? state->processId.load() : 0;
}

}  // namespace npide
