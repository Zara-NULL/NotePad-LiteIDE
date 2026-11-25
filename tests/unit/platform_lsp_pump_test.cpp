// SPDX-License-Identifier: MIT
// T2.1 / SR-20 / RAC-64 regression tests for platform/ProcessRunner async
// delivery: the v1.3.0 pump posted every 16 KB ReadFile chunk to the shared
// ThreadPool, so two chunks of the same pipe could be delivered out of order.
// For the LSP client that corrupted every Content-Length frame larger than one
// read chunk (>16 KB responses timed out forever).
//
// The test launches this very test binary as a child (hidden Catch2 test case
// selected with "[lsp-pump-child]") that writes a >1 MB numbered stream to
// stdout. With an 8-thread pool the old code scrambled the order with near
// certainty; the serialized per-pipe pump must deliver the stream strictly in
// read order and must fire the exit callback only after every chunk.
#include "catch_amalgamated.hpp"

#include <windows.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "core/Encoding.hpp"
#include "core/ThreadPool.hpp"
#include "platform/ProcessRunner.hpp"

using namespace npide;

namespace {

constexpr std::size_t kPumpLineCount = 80'000;  // 80k * 13 bytes ~= 1.04 MB
constexpr std::size_t kStderrChunkCount = 512;  // 512 * 4 KB = 2 MB of stderr

std::wstring TestExecutablePath() {
    std::wstring buffer(32768, L'\0');
    const DWORD written =
        ::GetModuleFileNameW(nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));
    if (written == 0 || written >= buffer.size()) return {};
    buffer.resize(static_cast<std::size_t>(written));
    return buffer;
}

bool WriteAllRaw(HANDLE handle, std::string_view bytes) {
    std::size_t written = 0;
    while (written < bytes.size()) {
        DWORD chunk = 0;
        const DWORD request =
            static_cast<DWORD>(std::min<std::size_t>(bytes.size() - written, 64u * 1024u));
        if (::WriteFile(handle, bytes.data() + written, request, &chunk, nullptr) == 0 || chunk == 0) {
            return false;
        }
        written += chunk;
    }
    return true;
}

struct Capture {
    mutable std::mutex mutex;
    std::condition_variable condition;
    std::vector<std::string> chunks;
    std::size_t chunksAtExit = 0;
    ProcessResult result;
    int exitCount = 0;

    void OnOutput(std::string_view chunk, bool isStderr) {
        if (isStderr) return;
        std::lock_guard<std::mutex> lock(mutex);
        chunks.emplace_back(chunk);
    }

    void OnExit(const ProcessResult& finished) {
        {
            std::lock_guard<std::mutex> lock(mutex);
            result = finished;
            chunksAtExit = chunks.size();
            ++exitCount;
        }
        condition.notify_all();
    }

    bool WaitExit(int timeoutMs = 60000) {
        std::unique_lock<std::mutex> lock(mutex);
        return condition.wait_for(lock, std::chrono::milliseconds(timeoutMs),
                                  [this]() { return exitCount > 0; });
    }

    std::string Joined() {
        std::lock_guard<std::mutex> lock(mutex);
        std::string joined;
        for (const std::string& chunk : chunks) joined += chunk;
        return joined;
    }

    std::size_t ChunkCount() {
        std::lock_guard<std::mutex> lock(mutex);
        return chunks.size();
    }
};

// Extracts every "SEQ:NNNNNN" payload in stream order.
std::vector<long long> ExtractSequence(const std::string& stream) {
    std::vector<long long> values;
    std::size_t cursor = 0;
    while (true) {
        const std::size_t found = stream.find("SEQ:", cursor);
        if (found == std::string::npos) break;
        std::size_t index = found + 4;
        long long value = 0;
        bool sawDigit = false;
        while (index < stream.size() && stream[index] >= '0' && stream[index] <= '9') {
            value = value * 10 + (stream[index] - '0');
            ++index;
            sawDigit = true;
        }
        if (sawDigit) values.push_back(value);
        cursor = index;
    }
    return values;
}

ProcessOptions ChildOptions(const char* tag) {
    ProcessOptions options;
    options.executable = WideToUtf8(TestExecutablePath());
    // -o NUL keeps Catch2's banner off the measured stream; the child writes its
    // payload directly with WriteFile(GetStdHandle(STD_OUTPUT_HANDLE)).
    options.arguments = {"-o", "NUL", tag};
    options.hideWindow = true;
    options.captureStderr = true;
    return options;
}

}  // namespace

// ------------------------------------------------------------- child helper
TEST_CASE("process runner ordered pump child", "[.][lsp-pump-child]") {
    HANDLE stdoutHandle = ::GetStdHandle(STD_OUTPUT_HANDLE);
    HANDLE stderrHandle = ::GetStdHandle(STD_ERROR_HANDLE);
    std::string block;
    block.reserve(64 * 1024);
    std::size_t sequence = 0;
    while (sequence < kPumpLineCount) {
        block.clear();
        while (sequence < kPumpLineCount && block.size() + 13 < 32 * 1024) {
            char line[32] = {};
            std::snprintf(line, sizeof(line), "SEQ:%06lld\n", static_cast<long long>(sequence));
            block.append(line);
            ++sequence;
        }
        if (!WriteAllRaw(stdoutHandle, block)) return;
    }
    // Best-effort stderr flood: the bounded stderr queue must never deadlock the
    // reader nor grow without bound.
    const std::string stderrBlock(4096, 'e');
    for (std::size_t i = 0; i < kStderrChunkCount; ++i) {
        if (!WriteAllRaw(stderrHandle, stderrBlock)) break;
    }
}

TEST_CASE("async stdout chunks are delivered strictly in read order", "[core][platform][lsp][order]") {
    ThreadPool pool(8, "lsp-pump-test");
    auto capture = std::make_shared<Capture>();
    const auto options = ChildOptions("[lsp-pump-child]");
    auto job = ProcessRunner::start(
        options,
        [capture](std::string_view chunk, bool isStderr) { capture->OnOutput(chunk, isStderr); },
        [capture](const ProcessResult& result) { capture->OnExit(result); }, pool);
    REQUIRE(job != nullptr);
    REQUIRE(job->valid());
    REQUIRE(capture->WaitExit());
    job.reset();

    REQUIRE(capture->result.completed);
    CHECK(capture->result.exitCode == 0);
    // The stream really was split into multiple 16 KB reads.
    CHECK(capture->ChunkCount() > 20);
    // The exit callback must observe every chunk: all output precedes onExit.
    CHECK(capture->chunksAtExit == capture->ChunkCount());
    const std::vector<long long> sequence = ExtractSequence(capture->Joined());
    INFO("delivered sequence values: " << sequence.size() << ", chunks " << capture->ChunkCount());
    REQUIRE(sequence.size() == kPumpLineCount);
    bool strictlyIncreasing = true;
    for (std::size_t index = 0; index < sequence.size(); ++index) {
        if (sequence[index] != static_cast<long long>(index)) {
            strictlyIncreasing = false;
            INFO("first out-of-order at index " << index << " = " << sequence[index]);
            break;
        }
    }
    CHECK(strictlyIncreasing);
}
