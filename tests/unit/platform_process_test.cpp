// SPDX-License-Identifier: MIT
// Unit tests for platform/ProcessRunner: CommandLineToArgvW quoting, the
// double-NUL UTF-16 environment block, console decoding, Job Object process
// tree killing, interactive stdin and async output streaming (SB-C05 / SB-C06).
//
// Child helpers are implemented as a hidden Catch2 test case and re-launched
// through the runner itself: the child process behaviour is selected with the
// NPIDE_TEST_CHILD_MODE environment variable, so no shell is ever involved.
#include <windows.h>

#include <shellapi.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <ostream>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "catch_amalgamated.hpp"
#include "core/Encoding.hpp"
#include "core/PathUtil.hpp"
#include "core/StringUtil.hpp"
#include "core/ThreadPool.hpp"
#include "platform/ProcessRunner.hpp"

using namespace npide;

namespace {

std::wstring TestExecutablePath() {
    std::wstring buffer(32768, L'\0');
    const DWORD written =
        ::GetModuleFileNameW(nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));
    if (written == 0 || written >= buffer.size()) {
        return {};
    }
    buffer.resize(static_cast<std::size_t>(written));
    return buffer;
}

std::string GetEnvironmentUtf8(const wchar_t* name) {
    const DWORD required = ::GetEnvironmentVariableW(name, nullptr, 0);
    if (required == 0) {
        return {};
    }
    std::wstring buffer(static_cast<std::size_t>(required), L'\0');
    const DWORD written = ::GetEnvironmentVariableW(name, buffer.data(), required);
    if (written == 0 || written >= required) {
        return {};
    }
    buffer.resize(static_cast<std::size_t>(written));
    return WideToUtf8(buffer);
}

std::filesystem::path MakeTempDirectory(const char* prefix) {
    const auto make = [&prefix](const std::filesystem::path& root) -> std::filesystem::path {
        std::error_code error;
        std::filesystem::path directory = root / (std::string("npide-test-") + prefix);
        std::filesystem::remove_all(directory, error);
        error.clear();
        std::filesystem::create_directories(directory, error);
        if (error) {
            return {};
        }
        // Prove writability: sandboxed test runs may restrict some roots.
        std::ofstream probe(directory / "probe.tmp", std::ios::binary | std::ios::trunc);
        if (!probe.good()) {
            std::filesystem::remove_all(directory, error);
            return {};
        }
        probe.close();
        std::filesystem::remove(directory / "probe.tmp", error);
        error.clear();
        return directory;
    };
    std::error_code error;
    const std::filesystem::path current = std::filesystem::current_path(error);
    if (!error) {
        const std::filesystem::path local = make(current);
        if (!local.empty()) {
            return local;
        }
    }
    const std::filesystem::path fallback = std::filesystem::temp_directory_path(error);
    if (error) {
        return {};
    }
    return make(fallback);
}

void WaitUntil(const std::function<bool()>& predicate, int timeoutMs = 8000) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    while (std::chrono::steady_clock::now() < deadline) {
        if (predicate()) {
            return;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
}

bool WaitProcessDead(unsigned long processId, int timeoutMs = 5000) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    while (std::chrono::steady_clock::now() < deadline) {
        HANDLE process =
            ::OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, processId);
        if (process == nullptr) {
            return true;
        }
        const DWORD wait = ::WaitForSingleObject(process, 100);
        ::CloseHandle(process);
        if (wait == WAIT_OBJECT_0) {
            return true;
        }
    }
    return false;
}

ProcessOptions ChildOptions(const char* mode) {
    ProcessOptions options;
    options.executable = WideToUtf8(TestExecutablePath());
    options.arguments = {"[process-child]"};
    options.environment = {{"NPIDE_TEST_CHILD_MODE", mode}};
    options.hideWindow = true;
    return options;
}

struct AsyncCapture {
    std::mutex mutex;
    std::condition_variable condition;
    std::vector<std::string> chunks;
    std::size_t stderrChunks = 0;
    ProcessResult result;
    int exitCount = 0;

    void OnOutput(std::string_view chunk, bool isStderr) {
        std::lock_guard<std::mutex> lock(mutex);
        if (isStderr) {
            ++stderrChunks;
        } else {
            chunks.emplace_back(chunk);
        }
    }

    void OnExit(const ProcessResult& finished) {
        {
            std::lock_guard<std::mutex> lock(mutex);
            result = finished;
            ++exitCount;
        }
        condition.notify_all();
    }

    bool WaitExit(int timeoutMs = 8000) {
        std::unique_lock<std::mutex> lock(mutex);
        return condition.wait_for(lock, std::chrono::milliseconds(timeoutMs),
                                  [this]() { return exitCount > 0; });
    }

    int ExitCount() const { return exitCount; }

    std::size_t ChunkCount() {
        std::lock_guard<std::mutex> lock(mutex);
        return chunks.size();
    }

    std::string JoinedChunks() {
        std::lock_guard<std::mutex> lock(mutex);
        std::string joined;
        for (const std::string& chunk : chunks) {
            joined += chunk;
        }
        return joined;
    }
};

// Prevents a late pool callback from touching freed test state.
using CapturePtr = std::shared_ptr<AsyncCapture>;

struct JobPort {
    std::unique_ptr<ProcessRunner::AsyncJob> job;
    CapturePtr capture;
};

JobPort StartJob(ThreadPool& pool, const ProcessOptions& options) {
    JobPort port;
    port.capture = std::make_shared<AsyncCapture>();
    const CapturePtr capture = port.capture;
    port.job = ProcessRunner::start(
        options,
        [capture](std::string_view chunk, bool isStderr) {
            capture->OnOutput(chunk, isStderr);
        },
        [capture](const ProcessResult& result) { capture->OnExit(result); }, pool);
    return port;
}

}  // namespace

// --------------------------------------------------------------- child helper

TEST_CASE("process runner child helper", "[.][process-child]") {
    const std::string mode = GetEnvironmentUtf8(L"NPIDE_TEST_CHILD_MODE");
    if (mode.empty()) {
        SUCCEED("helper not launched as a child");
        return;
    }
    if (mode == "sleep") {
        std::this_thread::sleep_for(std::chrono::seconds(10));
    } else if (mode == "echo") {
        std::fputs("child-echo\n", stdout);
        std::fflush(stdout);
    } else if (mode == "stderr") {
        std::fputs("child-stderr\n", stderr);
        std::fflush(stderr);
    } else if (mode == "spam") {
        for (int index = 0; index < 8; ++index) {
            std::fprintf(stdout, "chunk-%d\n", index);
            std::fflush(stdout);
            std::this_thread::sleep_for(std::chrono::milliseconds(15));
        }
    } else if (mode == "stdin") {
        std::string data;
        char buffer[4096];
        std::size_t read = 0;
        while ((read = std::fread(buffer, 1, sizeof(buffer), stdin)) > 0) {
            data.append(buffer, read);
        }
        std::fputs("STDIN:", stdout);
        std::fwrite(data.data(), 1, data.size(), stdout);
        std::fflush(stdout);
    } else if (mode == "cwd") {
        std::wstring buffer(32768, L'\0');
        const DWORD written = ::GetCurrentDirectoryW(static_cast<DWORD>(buffer.size()),
                                                     buffer.data());
        if (written > 0) {
            buffer.resize(static_cast<std::size_t>(written));
        }
        const std::string current = WideToUtf8(buffer);
        std::fprintf(stdout, "CWD:%s\n", current.c_str());
        std::fflush(stdout);
    } else if (mode == "env") {
        const std::string marker = GetEnvironmentUtf8(L"NPIDE_TEST_MARKER");
        std::fprintf(stdout, "MARKER:%s\n", marker.empty() ? "<missing>" : marker.c_str());
        std::fflush(stdout);
    } else if (mode == "tree" || mode == "tree-sleep") {
        if (mode == "tree") {
            // Spawn a grandchild with the same hidden test; it inherits the Job
            // Object from this process, so killing the job must kill both.
            const std::string pidFile = GetEnvironmentUtf8(L"NPIDE_TEST_CHILD_FILE");
            const std::wstring executable = TestExecutablePath();
            std::wstring commandLine = buildCommandLine(executable, {L"[process-child]"});
            std::vector<std::pair<std::string, std::string>> environment =
                captureCurrentEnvironment();
            environment.emplace_back("NPIDE_TEST_CHILD_MODE", "tree-sleep");
            environment.emplace_back("NPIDE_TEST_CHILD_FILE", pidFile);
            std::vector<wchar_t> block = buildEnvironmentBlock(environment);
            STARTUPINFOW startup{};
            startup.cb = sizeof(startup);
            PROCESS_INFORMATION processInfo{};
            const BOOL created = ::CreateProcessW(
                executable.c_str(), commandLine.data(), nullptr, nullptr, FALSE,
                CREATE_UNICODE_ENVIRONMENT | CREATE_NO_WINDOW, block.data(), nullptr, &startup,
                &processInfo);
            if (created != FALSE) {
                if (!pidFile.empty()) {
                    std::ofstream stream(std::filesystem::path(Utf8ToWide(pidFile)),
                                         std::ios::binary | std::ios::trunc);
                    stream << processInfo.dwProcessId;
                }
                ::CloseHandle(processInfo.hThread);
                ::CloseHandle(processInfo.hProcess);
            }
        }
        std::this_thread::sleep_for(std::chrono::seconds(10));
    }
    SUCCEED("child helper finished");
}

// -------------------------------------------------------- quoting / env block

TEST_CASE("buildCommandLine round trips through CommandLineToArgvW",
          "[platform][process][quoting]") {
    const std::vector<std::wstring> arguments = {
        L"plain",        L"with space",   L"tab\there",     L"quote\"inside",
        L"trailing\\\\", L"\\",           L"\\\"",          L"a\\\"b",
        L"\x4E2D\x6587 \x53C2\x6570", L"test & calc.exe", L"%TEMP%",
        L"",             L"-nologo",      L"a b c",         L"ends with space ",
        L"x\\y\\z",      L"\"quoted\"",
    };
    const std::wstring executable = L"C:\\Program Files\\NotePad-LiteIDE\\NotePadLiteIDE.exe";
    const std::wstring commandLine = buildCommandLine(executable, arguments);
    int argc = 0;
    LPWSTR* argv = ::CommandLineToArgvW(commandLine.c_str(), &argc);
    REQUIRE(argv != nullptr);
    REQUIRE(argc == static_cast<int>(arguments.size()) + 1);
    CHECK(std::wstring(argv[0]) == executable);
    for (std::size_t index = 0; index < arguments.size(); ++index) {
        INFO("argument index " << index);
        CHECK(std::wstring(argv[index + 1]) == arguments[index]);
    }
    ::LocalFree(argv);

    CHECK(quoteWindowsArgument(L"") == L"\"\"");
    CHECK(quoteWindowsArgument(L"simple") == L"simple");
    CHECK(quoteWindowsArgument(L"with space") == L"\"with space\"");
}

TEST_CASE("buildEnvironmentBlock is a sorted double NUL UTF-16 block",
          "[platform][process][environment]") {
    const std::vector<std::pair<std::string, std::string>> variables = {
        {"B", "2"},
        {"A", "1"},
        {"a", "override"},
        {"", "skipped"},
        {"SystemRoot", "C:\\Windows"},
    };
    const std::vector<wchar_t> block = buildEnvironmentBlock(variables);
    REQUIRE(block.size() >= 2);
    CHECK(block[block.size() - 1] == L'\0');
    CHECK(block[block.size() - 2] == L'\0');
    std::vector<std::pair<std::wstring, std::wstring>> parsed;
    std::size_t index = 0;
    while (index < block.size() && block[index] != L'\0') {
        std::wstring entry;
        while (index < block.size() && block[index] != L'\0') {
            entry.push_back(block[index]);
            ++index;
        }
        ++index;  // skip NUL
        const std::size_t separator = entry.find(L'=');
        REQUIRE(separator != std::wstring::npos);
        parsed.emplace_back(entry.substr(0, separator), entry.substr(separator + 1));
    }
    REQUIRE(parsed.size() == 3);  // A/a deduped, empty key skipped
    // Case insensitive sort order, uppercase first letter comparison.
    for (std::size_t position = 1; position < parsed.size(); ++position) {
        CHECK(str::ToLowerAscii(WideToUtf8(parsed[position - 1].first)) <=
              str::ToLowerAscii(WideToUtf8(parsed[position].first)));
    }
    CHECK(parsed[0].first == L"A");
    CHECK(parsed[0].second == L"override");
    CHECK(parsed[1].first == L"B");
    CHECK(parsed[2].first == L"SystemRoot");

    const std::vector<wchar_t> empty = buildEnvironmentBlock({});
    REQUIRE(empty.size() == 2);
    CHECK(empty[0] == L'\0');
    CHECK(empty[1] == L'\0');

    const std::vector<std::pair<std::string, std::string>> hidden = {
        {"PATH", "x"},
        {"=C:", "C:\\"},
    };
    const std::vector<wchar_t> hiddenBlock = buildEnvironmentBlock(hidden);
    REQUIRE(hiddenBlock.size() > 2);
    CHECK(std::wstring(hiddenBlock.data()) == L"=C:=C:\\");
}

TEST_CASE("captureCurrentEnvironment returns the process environment",
          "[platform][process][environment]") {
    const std::vector<std::pair<std::string, std::string>> environment =
        captureCurrentEnvironment();
    CHECK(environment.size() >= 5);
    bool foundPath = false;
    bool foundSystemRoot = false;
    for (const auto& entry : environment) {
        if (str::EqualsI(entry.first, "PATH")) {
            foundPath = true;
        }
        if (str::EqualsI(entry.first, "SystemRoot")) {
            foundSystemRoot = true;
            CHECK_FALSE(entry.second.empty());
        }
    }
    CHECK(foundPath);
    CHECK(foundSystemRoot);
}

// ------------------------------------------------------------- output decode

TEST_CASE("decodeOutput handles UTF-8, UTF-16 and ANSI console bytes",
          "[platform][process][decode]") {
    CHECK(ProcessRunner::decodeOutput("").empty());
    CHECK(ProcessRunner::decodeOutput("plain ascii output") == "plain ascii output");
    CHECK(ProcessRunner::decodeOutput("caf\xC3\xA9 \xE4\xB8\xAD\xE6\x96\x87") ==
          "caf\xC3\xA9 \xE4\xB8\xAD\xE6\x96\x87");

    const std::wstring utf16Text = L"\x4E2D\x6587 output \xD83D\xDE00";
    std::string utf16Le("\xFF\xFE", 2);
    for (const wchar_t value : utf16Text) {
        utf16Le.push_back(static_cast<char>(value & 0xFF));
        utf16Le.push_back(static_cast<char>((value >> 8) & 0xFF));
    }
    CHECK(ProcessRunner::decodeOutput(utf16Le) ==
          "\xE4\xB8\xAD\xE6\x96\x87 output \xF0\x9F\x98\x80");

    std::string utf16Be("\xFE\xFF", 2);
    for (const wchar_t value : utf16Text) {
        utf16Be.push_back(static_cast<char>((value >> 8) & 0xFF));
        utf16Be.push_back(static_cast<char>(value & 0xFF));
    }
    CHECK(ProcessRunner::decodeOutput(utf16Be) ==
          "\xE4\xB8\xAD\xE6\x96\x87 output \xF0\x9F\x98\x80");

    // UTF-16LE without BOM uses the zero byte pattern.
    std::string utf16NoBom;
    for (const wchar_t value : std::wstring(L"hello utf16")) {
        utf16NoBom.push_back(static_cast<char>(value & 0xFF));
        utf16NoBom.push_back(static_cast<char>((value >> 8) & 0xFF));
    }
    CHECK(ProcessRunner::decodeOutput(utf16NoBom) == "hello utf16");

    // ANSI (active code page) fallback: encode a representative string with
    // the host code page and verify the runner decodes it back.
    const std::wstring ansiSource = L"caf\u00E9";
    const int wideLength = static_cast<int>(ansiSource.size());
    const int required = ::WideCharToMultiByte(::GetACP(), 0, ansiSource.c_str(), wideLength,
                                               nullptr, 0, nullptr, nullptr);
    REQUIRE(required > 0);
    std::string ansiBytes(static_cast<std::size_t>(required), '\0');
    const int written = ::WideCharToMultiByte(::GetACP(), 0, ansiSource.c_str(), wideLength,
                                              ansiBytes.data(), required, nullptr, nullptr);
    REQUIRE(written == required);
    CHECK(ProcessRunner::decodeOutput(ansiBytes) == "caf\xC3\xA9");

    // Garbage bytes never throw and never come back empty.
    const std::string garbage("\x81\x82\x83", 3);
    CHECK_FALSE(ProcessRunner::decodeOutput(garbage).empty());
}

// ------------------------------------------------------------------- run()

TEST_CASE("ProcessRunner::run captures stdout and validates executables",
          "[platform][process][run]") {
    ProcessOptions options = ChildOptions("echo");
    const ProcessResult result = ProcessRunner::run(options);
    CHECK(result.started);
    CHECK(result.completed);
    CHECK_FALSE(result.timedOut);
    CHECK(result.exitCode == 0);
    CHECK(result.error.empty());
    CHECK(result.stderrBytes.empty());
    CHECK(ProcessRunner::decodeOutput(result.stdoutBytes).find("child-echo") !=
          std::string::npos);
    CHECK(result.durationMs < 30000);

    ProcessOptions relative = ChildOptions("echo");
    relative.executable = "relative.exe";
    const ProcessResult relativeResult = ProcessRunner::run(relative);
    CHECK_FALSE(relativeResult.started);
    CHECK(relativeResult.error.find("absolute") != std::string::npos);

    ProcessOptions missing = ChildOptions("echo");
    missing.executable = "C:\\__npide_missing_executable__.exe";
    const ProcessResult missingResult = ProcessRunner::run(missing);
    CHECK_FALSE(missingResult.started);
    CHECK_FALSE(missingResult.error.empty());

    ProcessOptions noArguments = ChildOptions("echo");
    noArguments.executable.clear();
    CHECK_FALSE(ProcessRunner::run(noArguments).started);
}

TEST_CASE("ProcessRunner::run captures stderr separately or merged",
          "[platform][process][run]") {
    ProcessOptions separate = ChildOptions("stderr");
    const ProcessResult result = ProcessRunner::run(separate);
    CHECK(result.started);
    CHECK(result.completed);
    CHECK(ProcessRunner::decodeOutput(result.stderrBytes).find("child-stderr") !=
          std::string::npos);
    CHECK(ProcessRunner::decodeOutput(result.stdoutBytes).find("child-stderr") ==
          std::string::npos);

    ProcessOptions merged = ChildOptions("stderr");
    merged.mergeStderrIntoStdout = true;
    const ProcessResult mergedResult = ProcessRunner::run(merged);
    CHECK(mergedResult.started);
    CHECK(mergedResult.completed);
    CHECK(mergedResult.stderrBytes.empty());
    CHECK(ProcessRunner::decodeOutput(mergedResult.stdoutBytes).find("child-stderr") !=
          std::string::npos);
}

TEST_CASE("ProcessRunner::run honours stdin and working directory",
          "[platform][process][run]") {
    ProcessOptions stdinOptions = ChildOptions("stdin");
    stdinOptions.stdinData = "hello-stdin";
    const ProcessResult stdinResult = ProcessRunner::run(stdinOptions);
    CHECK(stdinResult.started);
    CHECK(stdinResult.completed);
    CHECK(ProcessRunner::decodeOutput(stdinResult.stdoutBytes)
              .find("STDIN:hello-stdin") != std::string::npos);

    const std::filesystem::path base = MakeTempDirectory("procrun");
    REQUIRE_FALSE(base.empty());
    ProcessOptions cwdOptions = ChildOptions("cwd");
    cwdOptions.workingDirectory = WideToUtf8(base.native());
    const ProcessResult cwdResult = ProcessRunner::run(cwdOptions);
    CHECK(cwdResult.started);
    CHECK(cwdResult.completed);
    const std::string output = ProcessRunner::decodeOutput(cwdResult.stdoutBytes);
    const std::size_t marker = output.find("CWD:");
    REQUIRE(marker != std::string::npos);
    std::string reported = output.substr(marker + 4);
    const std::size_t newline = reported.find_first_of("\r\n");
    if (newline != std::string::npos) {
        reported.resize(newline);
    }
    CHECK(str::EqualsI(path::Normalize(reported), path::Normalize(WideToUtf8(base.native()))));
    std::error_code removeError;
    std::filesystem::remove_all(base, removeError);
}

TEST_CASE("ProcessRunner::run enforces the timeout by killing the child",
          "[platform][process][run][timeout]") {
    ProcessOptions options = ChildOptions("sleep");
    options.timeoutMs = 500;
    const auto start = std::chrono::steady_clock::now();
    const ProcessResult result = ProcessRunner::run(options);
    const double elapsedMs =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start)
            .count();
    CHECK(result.started);
    CHECK(result.timedOut);
    CHECK_FALSE(result.completed);
    CHECK(elapsedMs < 5000.0);
}

TEST_CASE("ProcessRunner::run applies environment overrides and minimal env",
          "[platform][process][run][environment]") {
    ProcessOptions options = ChildOptions("env");
    options.environment.emplace_back("NPIDE_TEST_MARKER", "value-42");
    const ProcessResult result = ProcessRunner::run(options);
    CHECK(result.started);
    CHECK(result.completed);
    CHECK(ProcessRunner::decodeOutput(result.stdoutBytes).find("MARKER:value-42") !=
          std::string::npos);

    ProcessOptions minimal = ChildOptions("env");
    minimal.inheritParentEnvironment = false;
    minimal.environment.emplace_back("NPIDE_TEST_MARKER", "minimal-42");
    // The child may itself be an ASan-instrumented test binary: keep the
    // parent PATH so its runtime DLL stays resolvable in the minimal-env case.
    const std::string parentPath = GetEnvironmentUtf8(L"PATH");
    if (!parentPath.empty()) {
        minimal.environment.emplace_back("PATH", parentPath);
    }
    const ProcessResult minimalResult = ProcessRunner::run(minimal);
    CHECK(minimalResult.started);
    CHECK(minimalResult.completed);
    CHECK(ProcessRunner::decodeOutput(minimalResult.stdoutBytes)
              .find("MARKER:minimal-42") != std::string::npos);
}

TEST_CASE("ProcessRunner::run can launch without pipes in a new console",
          "[platform][process][run][console]") {
    ProcessOptions options = ChildOptions("echo");
    options.captureStdout = false;
    options.captureStderr = false;
    options.createNewConsole = true;
    options.hideWindow = false;
    const ProcessResult result = ProcessRunner::run(options);
    CHECK(result.started);
    CHECK(result.completed);
    CHECK(result.exitCode == 0);
    CHECK(result.stdoutBytes.empty());
}

// ----------------------------------------------------------------- async jobs

TEST_CASE("AsyncJob streams output and fires the exit callback exactly once",
          "[platform][process][async]") {
    ThreadPool pool(4, "proc");
    JobPort port = StartJob(pool, ChildOptions("spam"));
    REQUIRE(port.job != nullptr);
    CHECK(port.job->valid());
    CHECK(port.job->running());
    CHECK(port.job->processId() != 0);

    REQUIRE(port.capture->WaitExit(15000));
    CHECK_FALSE(port.job->running());
    WaitUntil([&port]() { return port.capture->ChunkCount() >= 1; }, 3000);
    const std::size_t chunkCount = port.capture->ChunkCount();
    CHECK(chunkCount >= 1);
    const std::string joined = port.capture->JoinedChunks();
    CHECK(ProcessRunner::decodeOutput(joined).find("chunk-0") != std::string::npos);
    {
        std::lock_guard<std::mutex> lock(port.capture->mutex);
        CHECK(port.capture->result.started);
        CHECK(port.capture->result.completed);
        CHECK(port.capture->result.exitCode == 0);
        CHECK(port.capture->result.stderrBytes.empty());
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    CHECK(port.capture->ExitCount() == 1);
    port.job.reset();
}

TEST_CASE("AsyncJob supports interactive stdin", "[platform][process][async]") {
    ThreadPool pool(4, "procstdin");
    ProcessOptions options = ChildOptions("stdin");
    options.interactiveStdin = true;
    JobPort port = StartJob(pool, options);
    REQUIRE(port.job != nullptr);
    REQUIRE(port.job->writeStdin("hello-interactive"));
    port.job->closeStdin();
    CHECK_FALSE(port.job->writeStdin("after-close"));
    REQUIRE(port.capture->WaitExit(15000));
    CHECK(port.capture->ExitCount() == 1);
    std::string output;
    {
        std::lock_guard<std::mutex> lock(port.capture->mutex);
        output = ProcessRunner::decodeOutput(port.capture->result.stdoutBytes);
        CHECK(port.capture->result.completed);
        CHECK(port.capture->result.exitCode == 0);
    }
    CHECK(output.find("STDIN:hello-interactive") != std::string::npos);
    port.job.reset();
}

TEST_CASE("AsyncJob timeout terminates the child", "[platform][process][async]") {
    ThreadPool pool(2, "proctimeout");
    ProcessOptions options = ChildOptions("sleep");
    options.timeoutMs = 600;
    JobPort port = StartJob(pool, options);
    REQUIRE(port.job != nullptr);
    REQUIRE(port.capture->WaitExit(15000));
    CHECK_FALSE(port.job->running());
    std::lock_guard<std::mutex> lock(port.capture->mutex);
    CHECK(port.capture->result.timedOut);
    CHECK_FALSE(port.capture->result.completed);
    CHECK(port.capture->exitCount == 1);
    port.job.reset();
}

TEST_CASE("AsyncJob cancel kills the whole process tree", "[platform][process][async][job]") {
    const std::filesystem::path base = MakeTempDirectory("proctree");
    REQUIRE_FALSE(base.empty());
    const std::filesystem::path pidFile = base / L"grandchild.pid";

    ThreadPool pool(4, "proctree");
    ProcessOptions options = ChildOptions("tree");
    options.environment.emplace_back("NPIDE_TEST_CHILD_FILE", WideToUtf8(pidFile.native()));
    JobPort port = StartJob(pool, options);
    REQUIRE(port.job != nullptr);

    std::string pidText;
    WaitUntil(
        [&pidFile, &pidText]() {
            std::ifstream stream(pidFile, std::ios::binary);
            if (!stream.good()) {
                return false;
            }
            std::string content((std::istreambuf_iterator<char>(stream)),
                                std::istreambuf_iterator<char>());
            if (content.empty()) {
                return false;
            }
            pidText = content;
            return true;
        },
        15000);
    REQUIRE_FALSE(pidText.empty());
    long long parsedPid = 0;
    REQUIRE(str::ParseInt(pidText, parsedPid));
    REQUIRE(parsedPid > 0);
    const auto grandchildPid = static_cast<unsigned long>(parsedPid);

    // While the tree runs, the grandchild is alive.
    HANDLE grandchild =
        ::OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, grandchildPid);
    REQUIRE(grandchild != nullptr);
    CHECK(::WaitForSingleObject(grandchild, 0) == WAIT_TIMEOUT);
    ::CloseHandle(grandchild);
    CHECK(port.job->running());

    port.job->cancel();
    REQUIRE(port.capture->WaitExit(15000));
    CHECK_FALSE(port.job->running());
    CHECK(port.capture->ExitCount() == 1);
    CHECK(WaitProcessDead(grandchildPid, 5000));
    port.job.reset();

    std::error_code removeError;
    std::filesystem::remove_all(base, removeError);
}

TEST_CASE("AsyncJob terminateAfter gives a grace period then kills",
          "[platform][process][async]") {
    ThreadPool pool(2, "procgrace");
    JobPort port = StartJob(pool, ChildOptions("sleep"));
    REQUIRE(port.job != nullptr);
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    CHECK(port.job->running());
    const unsigned long pid = port.job->processId();
    port.job->terminateAfter(400);
    REQUIRE(port.capture->WaitExit(15000));
    CHECK_FALSE(port.job->running());
    CHECK(port.capture->ExitCount() == 1);
    CHECK(WaitProcessDead(pid, 5000));
    port.job.reset();
}

TEST_CASE("Destroying an AsyncJob never leaks a running child",
          "[platform][process][async]") {
    ThreadPool pool(2, "procorphan");
    unsigned long pid = 0;
    {
        JobPort port = StartJob(pool, ChildOptions("sleep"));
        REQUIRE(port.job != nullptr);
        pid = port.job->processId();
        CHECK(port.job->running());
        // No explicit cancel: the destructor must terminate the child.
    }
    CHECK(WaitProcessDead(pid, 8000));
}

TEST_CASE("ProcessRunner enforces Job Object containment", "[platform][process][job][sr-06]") {
    ThreadPool pool(2, "jobcheck");
    ProcessOptions options = ChildOptions("sleep");
    options.timeoutMs = 5000;
    JobPort port = StartJob(pool, options);
    REQUIRE(port.job != nullptr);
    const unsigned long childPid = port.job->processId();
    REQUIRE(childPid != 0);
    HANDLE child = ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, childPid);
    REQUIRE(child != nullptr);
    BOOL inAnyJob = FALSE;
    REQUIRE(::IsProcessInJob(child, nullptr, &inAnyJob) != FALSE);
    ::CloseHandle(child);
    // requireJobObject defaults to true, so the child must live in our job and
    // be killable through it. CHECK(cancel) below proves the job is effective.
    CHECK(inAnyJob);
    port.job->cancel();
    REQUIRE(port.capture->WaitExit(15000));
    CHECK(port.capture->ExitCount() == 1);
    port.job.reset();

    // Explicit opt-out is still allowed for callers that accept unbounded runs.
    ProcessOptions downgraded = ChildOptions("echo");
    downgraded.requireJobObject = false;
    const ProcessResult downgradedResult = ProcessRunner::run(downgraded);
    CHECK(downgradedResult.started);
    CHECK(downgradedResult.completed);
    CHECK(downgradedResult.exitCode == 0);
}

TEST_CASE("ProcessRunner concurrent pipe launches have no EOF deadlock or handle leak",
          "[platform][process][concurrency][sr-06]") {
    constexpr int kThreads = 8;
    constexpr int kRounds = 50;
    // Warm-up so lazily created CRT / loader handles are not counted as leaks.
    REQUIRE(ProcessRunner::run(ChildOptions("echo")).completed);
    DWORD baselineHandles = 0;
    REQUIRE(::GetProcessHandleCount(::GetCurrentProcess(), &baselineHandles) != FALSE);

    std::atomic<int> failures{0};
    std::atomic<int> completed{0};
    std::vector<std::thread> workers;
    workers.reserve(kThreads);
    for (int threadIndex = 0; threadIndex < kThreads; ++threadIndex) {
        workers.emplace_back([&failures, &completed]() {
            for (int round = 0; round < kRounds; ++round) {
                ProcessOptions options = ChildOptions("echo");
                // A leaked pipe write end would never see EOF; the timeout turns
                // that deadlock into an assertion failure instead of a hang.
                options.timeoutMs = 30000;
                const ProcessResult result = ProcessRunner::run(options);
                if (!result.started || !result.completed || result.timedOut ||
                    result.exitCode != 0 ||
                    ProcessRunner::decodeOutput(result.stdoutBytes).find("child-echo") ==
                        std::string::npos) {
                    failures.fetch_add(1);
                } else {
                    completed.fetch_add(1);
                }
            }
        });
    }
    for (std::thread& worker : workers) {
        worker.join();
    }
    CHECK(failures.load() == 0);
    CHECK(completed.load() == kThreads * kRounds);
    DWORD afterHandles = 0;
    REQUIRE(::GetProcessHandleCount(::GetCurrentProcess(), &afterHandles) != FALSE);
    INFO("handles before=" << baselineHandles << " after=" << afterHandles);
    CHECK(afterHandles <= baselineHandles + 16);
}

TEST_CASE("launchDetached validates absolute executable paths",
          "[platform][process][detached][br-06]") {
    std::string error;
    CHECK_FALSE(ProcessRunner::launchDetached("relative.exe", {}, "", &error));
    CHECK_FALSE(error.empty());
    error.clear();
    CHECK_FALSE(ProcessRunner::launchDetached("C:\\__npide_missing_window__.exe", {}, "",
                                              &error));
    CHECK_FALSE(error.empty());
    error.clear();
    CHECK_FALSE(ProcessRunner::launchDetached("", {}, "", &error));
    CHECK_FALSE(error.empty());
    error.clear();
    // Long-path form of a real executable must pass validation; the actual
    // detached window is exercised by the UI layer (no console smoke here).
    const std::string longExecutable = path::ToLongPath(WideToUtf8(TestExecutablePath()));
    CHECK(path::IsAbsolute(longExecutable));
}
