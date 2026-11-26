// SPDX-License-Identifier: MIT
// v1.4.3 (EXT-AGENT-01 / SR-32 / BR-107 / RAC-99): real Named Pipe client used
// to exercise the live-GUI external-Agent interface end to end.
//
// Modes:
//   --self-test
//       Pure helper checks (CSPRNG token shape, manifest round-trip, line
//       slicing). No bridge or GUI needed; registered as a ctest smoke test.
//
//   --manifest <run/live-agent.json> [--file <workspace-relative>]
//       Reads the owner-only discovery manifest, validates the 256-bit token,
//       connects to `\\.\pipe\NotePadLiteIDE-Agent-v1-<pid>` and runs the
//       documented sequence: initialize -> ide/status -> editor/open ->
//       editor/read -> editor/applyEdits -> editor/save -> editor/close.
//
//   --manifest <...> --attach <NotePadLiteIDE.exe> [--attach-portable] [--pid N]
//       Same sequence, but the NDJSON bytes go through a real
//       `NotePadLiteIDE.exe --acp-attach ...` child process spawned with
//       redirected stdin/stdout - proving the transparent stdio bridge.
//
// Prints one `[step] OK ...` line per successful step and exits 0; any protocol
// error is printed with the JSON-RPC code and the tool exits 1 (2 = usage /
// discovery problem). No network import (RED-11).
#include <windows.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "acp/AcpProtocol.hpp"
#include "acp/LiveAgentBridge.hpp"
#include "core/Encoding.hpp"
#include "core/PathUtil.hpp"

namespace fs = std::filesystem;
using namespace npide::acp;
using npide::path::PathToUtf8;

namespace {

int PrintUsage() {
    std::cerr
        << "usage: npide_mock_live_agent_client [--self-test]\n"
           "       npide_mock_live_agent_client --manifest <live-agent.json> [--pid N]\n"
           "         [--file <workspace-relative path>] [--keep-open]\n"
           "       npide_mock_live_agent_client --manifest <live-agent.json> "
           "--attach <NotePadLiteIDE.exe>\n"
           "         [--attach-portable] [--pid N] [--file <workspace-relative path>]\n";
    return 2;
}

std::optional<Json> ParseLineJson(const std::string& line) {
    try {
        return Json::parse(line);
    } catch (...) {
        return std::nullopt;
    }
}

Json RpcRequest(std::int64_t id, std::string_view method,
                Json params = Json::object()) {
    JsonRpcId jsonRpcId;
    jsonRpcId.hasValue = true;
    jsonRpcId.number = id;
    return MakeRequest(jsonRpcId, method, params);
}

// ---------------------------------------------------------------- channels

// Transport abstraction: a direct Named Pipe or an --acp-attach child process.
class Channel {
public:
    virtual ~Channel() = default;
    virtual bool send(const Json& message) = 0;
    virtual std::optional<Json> receive(int timeoutMs) = 0;
};

class PipeChannel : public Channel {
public:
    explicit PipeChannel(const std::wstring& pipeName) : pipeName_(pipeName) {
        for (int attempt = 0; attempt < 100; ++attempt) {
            pipe_ = ::CreateFileW(pipeName.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                                  OPEN_EXISTING, 0, nullptr);
            if (pipe_ != INVALID_HANDLE_VALUE && pipe_ != nullptr) break;
            ::Sleep(20);
        }
    }
    ~PipeChannel() override {
        if (pipe_ != INVALID_HANDLE_VALUE && pipe_ != nullptr) ::CloseHandle(pipe_);
    }
    bool valid() const { return pipe_ != INVALID_HANDLE_VALUE && pipe_ != nullptr; }

    bool send(const Json& message) override {
        const std::string frame = encodeFrame(message);
        std::size_t written = 0;
        while (written < frame.size()) {
            const DWORD chunk = static_cast<DWORD>(
                std::min<std::size_t>(frame.size() - written, 64u * 1024u));
            DWORD transferred = 0;
            if (::WriteFile(pipe_, frame.data() + written, chunk, &transferred, nullptr) == FALSE ||
                transferred == 0) {
                return false;
            }
            written += transferred;
        }
        return true;
    }

    std::optional<Json> receive(int timeoutMs) override {
        const auto deadline =
            std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
        for (;;) {
            const std::size_t newline = buffer_.find('\n');
            if (newline != std::string::npos) {
                std::string line = buffer_.substr(0, newline);
                buffer_.erase(0, newline + 1);
                if (!line.empty() && line.back() == '\r') line.pop_back();
                if (!line.empty()) return ParseLineJson(line);
                continue;
            }
            if (std::chrono::steady_clock::now() >= deadline) return std::nullopt;
            DWORD available = 0;
            if (::PeekNamedPipe(pipe_, nullptr, 0, nullptr, &available, nullptr) == FALSE) {
                return std::nullopt;
            }
            if (available == 0) {
                ::Sleep(3);
                continue;
            }
            char chunk[8192];
            DWORD read = 0;
            if (::ReadFile(pipe_, chunk, static_cast<DWORD>(sizeof(chunk)), &read, nullptr) ==
                    FALSE ||
                read == 0) {
                return std::nullopt;
            }
            buffer_.append(chunk, read);
        }
    }

private:
    HANDLE pipe_ = INVALID_HANDLE_VALUE;
    std::wstring pipeName_;
    std::string buffer_;
};

class AttachChannel : public Channel {
public:
    AttachChannel(const fs::path& executable, const std::wstring& arguments) {
        SECURITY_ATTRIBUTES attributes{};
        attributes.nLength = sizeof(attributes);
        attributes.bInheritHandle = TRUE;
        HANDLE stdinRead = nullptr, stdinWrite = nullptr;
        HANDLE stdoutRead = nullptr, stdoutWrite = nullptr;
        if (::CreatePipe(&stdinRead, &stdinWrite, &attributes, 0) == FALSE ||
            ::CreatePipe(&stdoutRead, &stdoutWrite, &attributes, 0) == FALSE) {
            return;
        }
        ::SetHandleInformation(stdinWrite, HANDLE_FLAG_INHERIT, 0);
        ::SetHandleInformation(stdoutRead, HANDLE_FLAG_INHERIT, 0);
        STARTUPINFOW startup{};
        startup.cb = sizeof(startup);
        startup.dwFlags = STARTF_USESTDHANDLES;
        startup.hStdInput = stdinRead;
        startup.hStdOutput = stdoutWrite;
        startup.hStdError = ::GetStdHandle(STD_ERROR_HANDLE);
        PROCESS_INFORMATION info{};
        std::wstring commandLine = L"\"" + executable.wstring() + L"\" " + arguments;
        const BOOL ok = ::CreateProcessW(executable.c_str(), commandLine.data(), nullptr,
                                         nullptr, TRUE, CREATE_NO_WINDOW, nullptr, nullptr,
                                         &startup, &info);
        ::CloseHandle(stdinRead);
        ::CloseHandle(stdoutWrite);
        if (ok == FALSE) {
            ::CloseHandle(stdinWrite);
            ::CloseHandle(stdoutRead);
            return;
        }
        ::CloseHandle(info.hThread);
        process_ = info.hProcess;
        stdinWrite_ = stdinWrite;
        stdoutRead_ = stdoutRead;
    }
    ~AttachChannel() override {
        if (stdinWrite_ != nullptr) ::CloseHandle(stdinWrite_);
        if (stdoutRead_ != nullptr) ::CloseHandle(stdoutRead_);
        if (process_ != nullptr) ::CloseHandle(process_);
    }
    bool valid() const { return process_ != nullptr; }

    bool send(const Json& message) override {
        const std::string frame = encodeFrame(message);
        std::size_t written = 0;
        while (written < frame.size()) {
            const DWORD chunk = static_cast<DWORD>(
                std::min<std::size_t>(frame.size() - written, 64u * 1024u));
            DWORD transferred = 0;
            if (::WriteFile(stdinWrite_, frame.data() + written, chunk, &transferred, nullptr) ==
                    FALSE ||
                transferred == 0) {
                return false;
            }
            written += transferred;
        }
        return true;
    }

    std::optional<Json> receive(int timeoutMs) override {
        const auto deadline =
            std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
        for (;;) {
            const std::size_t newline = buffer_.find('\n');
            if (newline != std::string::npos) {
                std::string line = buffer_.substr(0, newline);
                buffer_.erase(0, newline + 1);
                if (!line.empty() && line.back() == '\r') line.pop_back();
                if (!line.empty()) return ParseLineJson(line);
                continue;
            }
            if (std::chrono::steady_clock::now() >= deadline) return std::nullopt;
            DWORD available = 0;
            if (::PeekNamedPipe(stdoutRead_, nullptr, 0, nullptr, &available, nullptr) == FALSE) {
                return std::nullopt;
            }
            if (available == 0) {
                ::Sleep(3);
                continue;
            }
            char chunk[8192];
            DWORD read = 0;
            if (::ReadFile(stdoutRead_, chunk, static_cast<DWORD>(sizeof(chunk)), &read,
                           nullptr) == FALSE ||
                read == 0) {
                return std::nullopt;
            }
            buffer_.append(chunk, read);
        }
    }

    bool closeStdinAndWait(int timeoutMs, DWORD* exitCode) {
        if (stdinWrite_ != nullptr) {
            ::CloseHandle(stdinWrite_);
            stdinWrite_ = nullptr;
        }
        if (process_ == nullptr) return false;
        if (::WaitForSingleObject(process_, static_cast<DWORD>(timeoutMs)) != WAIT_OBJECT_0) {
            return false;
        }
        if (exitCode != nullptr) *exitCode = 1;
        return ::GetExitCodeProcess(process_, exitCode) != FALSE;
    }

private:
    HANDLE process_ = nullptr;
    HANDLE stdinWrite_ = nullptr;
    HANDLE stdoutRead_ = nullptr;
    std::string buffer_;
};

// ---------------------------------------------------------------- protocol

struct Session {
    Channel* channel = nullptr;
    int nextId = 100;

    std::optional<Json> call(const Json& request, int timeoutMs = 15000) {
        if (channel == nullptr || !channel->send(request)) return std::nullopt;
        return channel->receive(timeoutMs);
    }

    std::optional<Json> callMethod(std::string_view method,
                                   Json params = Json::object()) {
        const Json response = call(RpcRequest(nextId++, method, std::move(params))).value_or(Json());
        if (!response.is_object()) {
            std::cerr << "[error] no response for " << method << "\n";
            return std::nullopt;
        }
        if (response.contains("error")) {
            std::cerr << "[error] " << method << " -> "
                      << response["error"].value("code", 0) << ": "
                      << response["error"].value("message", std::string()) << "\n";
            return std::nullopt;
        }
        if (!response.contains("result")) {
            std::cerr << "[error] " << method << " returned no result\n";
            return std::nullopt;
        }
        return response["result"];
    }
};

bool ExpectTrue(bool condition, const char* what) {
    if (!condition) std::cerr << "[fail] " << what << "\n";
    return condition;
}

// Runs the documented end-to-end sequence on `file` (workspace-relative).
bool RunSequence(Session* session, const std::string& token, const std::string& file,
                 bool keepOpen) {
    std::optional<Json> result = session->callMethod("initialize", Json{{"token", token}});
    if (!result.has_value()) return false;
    if (!ExpectTrue(result->value("protocolVersion", 0) == kLiveAgentProtocolVersion,
                    "initialize protocolVersion")) {
        return false;
    }
    const Json capabilities = result->value("capabilities", Json::object());
    if (!ExpectTrue(capabilities.value("liveEditorOps", false), "capability liveEditorOps") ||
        !ExpectTrue(capabilities.value("expectedRevisionGuard", false),
                    "capability expectedRevisionGuard") ||
        !ExpectTrue(capabilities.value("supportsBackgroundEdit", false),
                    "capability supportsBackgroundEdit")) {
        return false;
    }
    std::cout << "[step] initialize OK (pid=" << result->value("pid", 0) << ")\n";

    result = session->callMethod("ide/status");
    if (!result.has_value()) return false;
    std::cout << "[step] ide/status OK (foreground=" << result->value("foreground", false)
              << ", minimized=" << result->value("minimized", false)
              << ", tabs=" << (result->contains("openTabs") ? result->at("openTabs").size() : 0)
              << ")\n";

    std::string path = file;
    if (path.empty()) {
        // Fall back to the first open tab reported by the live instance.
        if (result->contains("openTabs") && result->at("openTabs").is_array() &&
            !result->at("openTabs").empty()) {
            const Json& tab = result->at("openTabs").front();
            path = tab.value("path", std::string());
        }
    }
    if (path.empty()) {
        std::cerr << "[error] no --file given and the live instance has no open tab\n";
        return false;
    }

    result = session->callMethod("editor/open", Json{{"path", path}});
    if (!result.has_value()) return false;
    const std::int64_t revision = result->value("revision", std::int64_t{0});
    std::cout << "[step] editor/open OK (revision=" << revision << ")\n";

    result = session->callMethod("editor/read", Json{{"path", path}});
    if (!result.has_value()) return false;
    const std::string original = result->value("text", std::string());
    std::cout << "[step] editor/read OK (" << original.size() << " bytes)\n";

    // Append a marker through the revision-guarded edit primitive (one undo
    // transaction). Positions are computed from the live buffer.
    std::int64_t line = 0;
    std::int64_t column = 0;
    for (const char ch : original) {
        if (ch == '\n') {
            ++line;
            column = 0;
        } else {
            ++column;
        }
    }
    const std::string marker = "\n// live-agent e2e\n";
    Json edits = Json::array();
    edits.push_back(Json{{"startLine", line},
                         {"startColumn", column},
                         {"endLine", line},
                         {"endColumn", column},
                         {"newText", marker}});
    result = session->callMethod("editor/applyEdits",
                                 Json{{"path", path},
                                      {"expectedRevision", revision},
                                      {"edits", edits}});
    if (!result.has_value()) return false;
    const std::int64_t newRevision = result->value("newRevision", std::int64_t{0});
    if (!ExpectTrue(newRevision == revision + 1, "applyEdits newRevision increments")) return false;
    std::cout << "[step] editor/applyEdits OK (newRevision=" << newRevision
              << ", dirty=" << result->value("dirty", false) << ")\n";

    // A deliberately stale revision must be rejected with -32010.
    const Json stale = session->call(RpcRequest(900, "editor/applyEdits",
                                                Json{{"path", path},
                                                     {"expectedRevision", revision},
                                                     {"edits", edits}}))
                           .value_or(Json());
    if (!ExpectTrue(stale.is_object() && stale.contains("error") &&
                        stale["error"].value("code", 0) == kLiveAgentRevisionConflict,
                    "stale expectedRevision rejected with -32010")) {
        return false;
    }
    std::cout << "[step] expectedRevision conflict rejected (-32010) OK\n";

    result = session->callMethod("editor/save", Json{{"path", path}});
    if (!result.has_value()) return false;
    std::cout << "[step] editor/save OK\n";

    if (!keepOpen) {
        result = session->callMethod("editor/close",
                                     Json{{"path", path}, {"force", true}});
        if (!result.has_value()) return false;
        std::cout << "[step] editor/close OK\n";
    }

    // Negative path gate: a parent escape must be rejected with -32001.
    const Json escape = session->call(RpcRequest(901, "fs/read_text_file",
                                                 Json{{"path", "../outside.txt"}}))
                            .value_or(Json());
    if (!ExpectTrue(escape.is_object() && escape.contains("error") &&
                        escape["error"].value("code", 0) == kWorkspaceViolation,
                    "workspace escape rejected with -32001")) {
        return false;
    }
    std::cout << "[step] workspace escape rejected (-32001) OK\n";
    return true;
}

// ---------------------------------------------------------------- self-test

int RunSelfTest() {
    std::string error;
    const std::string token = LiveAgentBridge::GenerateSessionToken(&error);
    if (!ExpectTrue(error.empty(), "token error is empty")) return 1;
    if (!ExpectTrue(token.size() == kLiveAgentTokenHexChars, "token is 64 hex chars")) return 1;
    for (const char ch : token) {
        if (!ExpectTrue(std::isxdigit(static_cast<unsigned char>(ch)) != 0,
                        "token is hexadecimal")) {
            return 1;
        }
    }
    const std::string other = LiveAgentBridge::GenerateSessionToken(&error);
    if (!ExpectTrue(!token.empty() && token != other, "tokens are unique")) return 1;

    LiveAgentManifest manifest;
    manifest.pid = static_cast<std::uint32_t>(::GetCurrentProcessId());
    manifest.pipeName = "\\\\.\\pipe\\mock-live-agent";
    manifest.token = token;
    manifest.workspaceRoot = "C:/mock-workspace";
    manifest.capabilities = {"liveEditorOps", "supportsBackgroundEdit",
                             "expectedRevisionGuard"};
    manifest.startedAt = LiveAgentBridge::UtcNowIso8601();
    const std::optional<LiveAgentManifest> decoded =
        LiveAgentBridge::ManifestFromJson(LiveAgentBridge::ManifestToJson(manifest), &error);
    if (!decoded.has_value()) {
        std::cerr << "[fail] manifest round-trip: " << error << "\n";
        return 1;
    }
    if (!ExpectTrue(decoded->token == manifest.token, "manifest token round-trip") ||
        !ExpectTrue(decoded->pid == manifest.pid, "manifest pid round-trip") ||
        !ExpectTrue(decoded->protocolVersion == kLiveAgentProtocolVersion,
                    "manifest protocolVersion")) {
        return 1;
    }
    if (!ExpectTrue(LiveAgentBridge::SliceLines("a\nb\nc", 1, 1) == "b\n",
                    "SliceLines single line") ||
        !ExpectTrue(LiveAgentBridge::SliceLines("a\nb\nc", 1, 2) == "b\nc",
                    "SliceLines range") ||
        !ExpectTrue(LiveAgentBridge::SliceLines("a", 0, 0) == "a", "SliceLines single line doc")) {
        return 1;
    }
    if (!ExpectTrue(LiveAgentBridge::IsRevisionConflictError("revision conflict: x"),
                    "revision conflict helper")) {
        return 1;
    }
    std::cout << "mock_live_agent_client self-test OK\n";
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    std::ios::sync_with_stdio(false);
    bool selfTest = false;
    bool attachPortable = false;
    std::string manifestPath;
    std::string attachExe;
    std::string file;
    int pid = 0;
    for (int index = 1; index < argc; ++index) {
        const std::string argument = argv[index];
        if (argument == "--self-test") {
            selfTest = true;
        } else if (argument == "--manifest" && index + 1 < argc) {
            manifestPath = argv[++index];
        } else if (argument == "--attach" && index + 1 < argc) {
            attachExe = argv[++index];
        } else if (argument == "--attach-portable") {
            attachPortable = true;
        } else if (argument == "--file" && index + 1 < argc) {
            file = argv[++index];
        } else if (argument == "--pid" && index + 1 < argc) {
            pid = std::atoi(argv[++index]);
        } else if (argument == "--help" || argument == "-h") {
            return PrintUsage();
        } else {
            std::cerr << "unknown argument: " << argument << "\n";
            return PrintUsage();
        }
    }
    if (selfTest) return RunSelfTest();
    if (manifestPath.empty()) return PrintUsage();

    std::string error;
    const std::optional<LiveAgentManifest> manifest =
        LiveAgentBridge::ReadManifestFile(fs::path(manifestPath), &error);
    if (!manifest.has_value()) {
        std::cerr << "[error] cannot read manifest: " << error << "\n";
        return 2;
    }
    if (pid > 0 && manifest->pid != static_cast<std::uint32_t>(pid)) {
        std::cerr << "[error] manifest pid does not match --pid\n";
        return 2;
    }
    if (!LiveAgentBridge::IsProcessAlive(manifest->pid)) {
        std::cerr << "[error] target IDE process " << manifest->pid << " is not alive\n";
        return 2;
    }
    if (manifest->token.size() != kLiveAgentTokenHexChars) {
        std::cerr << "[error] manifest token length is not 256-bit\n";
        return 2;
    }
    if (manifest->pipeName.compare(0, 9, "\\\\.\\pipe\\") != 0) {
        std::cerr << "[error] manifest pipeName is outside the \\\\.\\pipe\\ namespace\n";
        return 2;
    }

    std::unique_ptr<Channel> channel;
    if (!attachExe.empty()) {
        if (!fs::exists(fs::path(attachExe))) {
            std::cerr << "[error] --attach executable does not exist\n";
            return 2;
        }
        std::wstring arguments = L"--acp-attach";
        if (attachPortable) arguments += L" --portable";
        if (pid > 0) arguments += L" --pid " + std::to_wstring(pid);
        auto attach = std::make_unique<AttachChannel>(fs::path(attachExe), arguments);
        if (!attach->valid()) {
            std::cerr << "[error] cannot spawn --acp-attach child\n";
            return 1;
        }
        channel = std::move(attach);
        std::cout << "[info] using --acp-attach child bridge\n";
    } else {
        auto pipe = std::make_unique<PipeChannel>(npide::Utf8ToWide(manifest->pipeName));
        if (!pipe->valid()) {
            std::cerr << "[error] cannot connect to the live-agent pipe\n";
            return 2;
        }
        channel = std::move(pipe);
        std::cout << "[info] connected to " << manifest->pipeName << "\n";
    }

    Session session;
    session.channel = channel.get();
    if (!RunSequence(&session, manifest->token, file, false)) {
        std::cerr << "[fail] live-agent E2E sequence failed\n";
        return 1;
    }
    if (auto* attach = dynamic_cast<AttachChannel*>(channel.get()); attach != nullptr) {
        DWORD exitCode = 1;
        if (!attach->closeStdinAndWait(20000, &exitCode)) {
            std::cerr << "[fail] --acp-attach child did not exit after stdin EOF\n";
            return 1;
        }
        if (!ExpectTrue(exitCode == 0, "--acp-attach child exit code is 0")) return 1;
        std::cout << "[step] --acp-attach child exited cleanly (0)\n";
    }
    std::cout << "mock_live_agent_client E2E OK\n";
    return 0;
}
