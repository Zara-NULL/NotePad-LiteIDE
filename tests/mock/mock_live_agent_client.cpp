// SPDX-License-Identifier: MIT
// v1.4.3 (EXT-AGENT-01 / SR-32 / BR-107 / RAC-99): real Named Pipe client used
// to exercise the live-GUI external-Agent interface end to end.
// v1.4.4 (十三次审查 T0.1-T0.3/T1.2 / LIVE-R13-01/02/03/05/06/09 / RAC-100/101/
// 103/104): full-function E2E client for the packaged GUI. Every new mode is
// additive - the original --manifest / --attach / --file sequence is unchanged.
//
// Modes:
//   --self-test
//       Pure helper checks (CSPRNG token shape, manifest round-trip, line
//       slicing, client-side UTF-16 column reference). No bridge/GUI needed.
//
//   --manifest <run/live-agent.json> [--file <workspace-relative>]
//       Documented happy-path sequence: initialize -> ide/status -> editor/open
//       -> editor/read -> editor/applyEdits -> revision conflict -> editor/save
//       -> editor/close -> workspace escape (-32001). Also asserts the
//       LIVE-R13-02 openTabs object contract and activeTab key presence.
//
//   --manifest <...> --attach <NotePadLiteIDE.exe> [--attach-portable] [--pid N]
//       Same sequence, but the NDJSON bytes go through a real
//       `NotePadLiteIDE.exe --acp-attach ...` child process.
//
//   (v1.4.4) --new-file <workspace-relative path> [--content <text>]
//       editor/open(create) -> editor/applyEdits -> editor/save for a path that
//       does NOT exist yet (may include brand-new sub-directories), then verifies
//       the live buffer AND the bytes on disk. Prints `[step] new-file saved OK`.
//
//   (v1.4.4) --fs-overwrite <workspace-relative path> [--content <text> |
//             --content-file <file>]
//       fs/write_text_file whole-document overwrite on the opened file and on a
//       closed file, each followed by editor/save, then verifies the disk holds
//       exactly the new bytes (no old last line left behind).
//       Prints `[step] fs-overwrite OK opened/unopened`.
//
//   (v1.4.4) --status-json
//       Prints the raw ide/status JSON on one line for the script (python) and
//       asserts openTabs entries are objects with uri/path/revision/dirty/
//       languageId and that the activeTab key is present (null allowed).
//
//   (v1.4.4) --dirty-close <workspace-relative path>
//       Makes the buffer dirty, calls editor/close with force=false and asserts
//       the JSON-RPC error is -32000 whose message starts with "dirty buffer",
//       and that the tab (and the on-disk file) is left untouched.
//
//   (v1.4.4) --column-edit <workspace-relative path>
//       Three consecutive applyEdits starting at UTF-16 column 5 of the first
//       line (the script prepares a line with ASCII + CJK + emoji), verifying
//       the read-back bytes exactly and then the saved file on disk.
//
//   (v1.4.4) --untrusted [--file <workspace-relative path>]
//       Expects a structured -32000 "not trusted" refusal for a write (run the
//       GUI against an UNTRUSTED workspace).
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
           "         [--attach-portable] [--pid N] [--file <workspace-relative path>]\n"
           "       npide_mock_live_agent_client --manifest <live-agent.json> "
           "[--attach <exe>]\n"
           "         --new-file <rel> [--content <text>]\n"
           "         --fs-overwrite <rel> [--content <text> | --content-file <file>]\n"
           "         --status-json\n"
           "         --dirty-close <rel>\n"
           "         --column-edit <rel>\n"
           "         --read-over-limit <rel>\n"
           "         --active-tab-null\n"
           "         --untrusted [--file <rel>]\n";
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

    std::optional<Json> callMethod(std::string_view method, Json params = Json::object()) {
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

// Full response (result OR error) for the negative-path modes.
struct CallResult {
    bool responded = false;
    bool ok = false;
    int errorCode = 0;
    std::string errorMessage;
    Json result = Json();
};

CallResult CallMethod(Session* session, std::string_view method, Json params) {
    CallResult outcome;
    if (session == nullptr) return outcome;
    const Json response =
        session->call(RpcRequest(session->nextId++, method, std::move(params))).value_or(Json());
    if (!response.is_object()) return outcome;
    outcome.responded = true;
    if (response.contains("error") && response["error"].is_object()) {
        outcome.errorCode = response["error"].value("code", 0);
        outcome.errorMessage = response["error"].value("message", std::string());
        return outcome;
    }
    if (!response.contains("result")) return outcome;
    outcome.ok = true;
    outcome.result = response["result"];
    return outcome;
}

bool ExpectTrue(bool condition, const char* what) {
    if (!condition) std::cerr << "[fail] " << what << "\n";
    return condition;
}

// ---------------------------------------------------------------- helpers

// Client-side UTF-8 decoder used by the --column-edit reference computation. It
// is intentionally an independent implementation of the host's mapper so the
// test cross-checks the server mapping instead of trusting it.
std::uint32_t DecodeUtf8Client(std::string_view text, std::size_t* index) {
    const auto byte = static_cast<unsigned char>(text[*index]);
    if (byte < 0x80u) {
        ++(*index);
        return byte;
    }
    std::uint32_t codePoint = 0;
    std::size_t extra = 0;
    if ((byte & 0xE0u) == 0xC0u) {
        codePoint = byte & 0x1Fu;
        extra = 1;
    } else if ((byte & 0xF0u) == 0xE0u) {
        codePoint = byte & 0x0Fu;
        extra = 2;
    } else if ((byte & 0xF8u) == 0xF0u) {
        codePoint = byte & 0x07u;
        extra = 3;
    } else {
        ++(*index);
        return 0xFFFDu;
    }
    if (*index + extra >= text.size()) {
        *index = text.size();
        return 0xFFFDu;
    }
    for (std::size_t unit = 1; unit <= extra; ++unit) {
        const auto continuation = static_cast<unsigned char>(text[*index + unit]);
        if ((continuation & 0xC0u) != 0x80u) {
            *index += unit;
            return 0xFFFDu;
        }
        codePoint = (codePoint << 6u) | (continuation & 0x3Fu);
    }
    *index += extra + 1;
    return codePoint;
}

std::size_t Utf16LengthClient(std::string_view text) {
    std::size_t index = 0;
    std::size_t units = 0;
    while (index < text.size()) {
        const std::uint32_t codePoint = DecodeUtf8Client(text, &index);
        units += codePoint > 0xFFFFu ? 2 : 1;
    }
    return units;
}

std::size_t Utf16ColumnToByteClient(std::string_view lineText, std::int64_t column) {
    if (column <= 0) return 0;
    std::size_t byte = 0;
    std::int64_t units = 0;
    while (byte < lineText.size() && units < column) {
        std::size_t cursor = byte;
        const std::uint32_t codePoint = DecodeUtf8Client(lineText, &cursor);
        byte = cursor;
        units += codePoint > 0xFFFFu ? 2 : 1;
    }
    return byte;
}

// Returns the text of 0-based line `line` (EOL bytes excluded).
std::string LineTextAt(std::string_view text, std::size_t line) {
    std::size_t start = 0;
    std::size_t current = 0;
    while (start <= text.size()) {
        std::size_t end = text.find_first_of("\r\n", start);
        if (end == std::string_view::npos) end = text.size();
        if (current == line) return std::string(text.substr(start, end - start));
        if (end >= text.size()) break;
        start = end + 1;
        if (text[end] == '\r' && start < text.size() && text[start] == '\n') ++start;
        ++current;
    }
    return {};
}

std::optional<std::string> ReadFileBytes(const fs::path& path) {
    std::ifstream input(path, std::ios::binary);
    if (!input.is_open()) return std::nullopt;
    return std::string((std::istreambuf_iterator<char>(input)),
                       std::istreambuf_iterator<char>());
}

std::optional<fs::path> ResolveWorkspaceFile(Session* session, const std::string& relative) {
    const std::optional<Json> status = session->callMethod("ide/status");
    if (!status.has_value()) return std::nullopt;
    const std::string root = status->value("workspaceRoot", std::string());
    if (root.empty()) {
        std::cerr << "[error] ide/status reported an empty workspaceRoot\n";
        return std::nullopt;
    }
    return fs::path(npide::path::PathFromUtf8(root)) /
           npide::path::PathFromUtf8(relative);
}

bool InitializeSession(Session* session, const std::string& token) {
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
    return true;
}

bool CloseQuietlyForce(Session* session, const std::string& path) {
    const CallResult closed =
        CallMethod(session, "editor/close", Json{{"path", path}, {"force", true}});
    if (!closed.ok) {
        std::cerr << "[warn] editor/close(force) failed for " << path << ": "
                  << closed.errorCode << " " << closed.errorMessage << "\n";
        return false;
    }
    return true;
}

bool AssertDirtyBufferRefusal(Session* session, const std::string& path) {
    const CallResult closed =
        CallMethod(session, "editor/close", Json{{"path", path}, {"force", false}});
    if (!ExpectTrue(closed.responded, "dirty editor/close responds")) return false;
    if (!ExpectTrue(!closed.ok, "dirty editor/close is refused")) return false;
    char expected[64];
    std::snprintf(expected, sizeof(expected), "%d", kPermissionDenied);
    if (!ExpectTrue(closed.errorCode == kPermissionDenied,
                    "dirty editor/close returns -32000")) {
        std::cerr << "[fail] got code " << closed.errorCode << " (expected " << expected << ")\n";
        return false;
    }
    if (!ExpectTrue(closed.errorMessage.rfind(std::string(kDirtyBufferError), 0) == 0,
                    "dirty editor/close message starts with \"dirty buffer\"")) {
        std::cerr << "[fail] message: " << closed.errorMessage << "\n";
        return false;
    }
    return true;
}

// ===========================================================================
// v1.4.4 E2E modes
// ===========================================================================

bool RunNewFileMode(Session* session, const std::string& token,
                    const std::string& relative, std::string content) {
    if (!InitializeSession(session, token)) return false;
    const std::optional<fs::path> absolute = ResolveWorkspaceFile(session, relative);
    if (!absolute.has_value()) return false;
    std::error_code existsError;
    if (std::filesystem::exists(*absolute, existsError) && !existsError) {
        std::cerr << "[error] --new-file target already exists: " << relative << "\n";
        return false;
    }
    if (content.empty()) content = "# live-agent new file\n第二行 中文 😀\n";

    // 1) editor/open must CREATE the buffer for a non-existent path.
    const CallResult opened = CallMethod(session, "editor/open", Json{{"path", relative}});
    if (!ExpectTrue(opened.ok, "editor/open(create) succeeds for a new path")) {
        std::cerr << "[fail] editor/open(create): " << opened.errorCode << " "
                  << opened.errorMessage << "\n";
        return false;
    }
    const std::int64_t revision = opened.result.value("revision", std::int64_t{0});
    // 2) Write the whole content with the revision-guarded edit primitive.
    Json edits = Json::array();
    edits.push_back(Json{{"startLine", 0},
                         {"startColumn", 0},
                         {"endLine", 0},
                         {"endColumn", 0},
                         {"newText", content}});
    const CallResult applied =
        CallMethod(session, "editor/applyEdits",
                   Json{{"path", relative}, {"expectedRevision", revision}, {"edits", edits}});
    if (!ExpectTrue(applied.ok, "editor/applyEdits on the new buffer succeeds")) {
        std::cerr << "[fail] applyEdits: " << applied.errorCode << " " << applied.errorMessage
                  << "\n";
        return false;
    }
    // 3) editor/save persists it (and must create the missing parents).
    const CallResult saved = CallMethod(session, "editor/save", Json{{"path", relative}});
    if (!ExpectTrue(saved.ok, "editor/save succeeds for the new file")) {
        std::cerr << "[fail] editor/save: " << saved.errorCode << " " << saved.errorMessage
                  << "\n";
        return false;
    }
    // 4) Live buffer and on-disk bytes must both be exactly the content.
    const std::optional<Json> read = session->callMethod("editor/read", Json{{"path", relative}});
    if (!ExpectTrue(read.has_value(), "editor/read of the new file succeeds")) return false;
    if (!ExpectTrue(read->value("text", std::string()) == content,
                    "new file live buffer matches the requested content")) {
        return false;
    }
    const std::optional<std::string> disk = ReadFileBytes(*absolute);
    if (!ExpectTrue(disk.has_value(), "new file exists on disk after save")) return false;
    if (!ExpectTrue(*disk == content, "new file on-disk bytes match the requested content")) {
        return false;
    }
    std::cout << "[step] new-file saved OK (" << relative << ", " << content.size()
              << " bytes, parentDir="
              << (std::filesystem::is_directory(absolute->parent_path()) ? "yes" : "no")
              << ")\n";
    CloseQuietlyForce(session, relative);
    return true;
}

bool RunFsOverwriteMode(Session* session, const std::string& token,
                        const std::string& relative, std::string content) {
    if (!InitializeSession(session, token)) return false;
    const std::optional<fs::path> absolute = ResolveWorkspaceFile(session, relative);
    if (!absolute.has_value()) return false;
    std::error_code existsError;
    if (!std::filesystem::exists(*absolute, existsError) || existsError) {
        std::cerr << "[error] --fs-overwrite target does not exist: " << relative << "\n";
        return false;
    }
    if (content.empty()) content = "fs-overwrite opened\n";

    // ---- (a) file OPENED in the editor -----------------------------------
    const CallResult opened = CallMethod(session, "editor/open", Json{{"path", relative}});
    if (!ExpectTrue(opened.ok, "fs-overwrite: editor/open succeeds")) return false;
    std::string openedContent = content + "opened-pass\n";
    const CallResult written =
        CallMethod(session, "fs/write_text_file",
                   Json{{"path", relative}, {"content", openedContent}});
    if (!ExpectTrue(written.ok, "fs/write_text_file (open file) succeeds")) {
        std::cerr << "[fail] fs/write opened: " << written.errorCode << " "
                  << written.errorMessage << "\n";
        return false;
    }
    const CallResult savedOpened =
        CallMethod(session, "editor/save", Json{{"path", relative}});
    if (!ExpectTrue(savedOpened.ok, "editor/save after fs/write (open file) succeeds")) {
        return false;
    }
    {
        const std::optional<std::string> disk = ReadFileBytes(*absolute);
        if (!ExpectTrue(disk.has_value(), "fs/write opened: disk file readable")) return false;
        if (!ExpectTrue(*disk == openedContent,
                        "fs/write opened: on-disk bytes replaced (no old last line)")) {
            return false;
        }
    }
    if (!CloseQuietlyForce(session, relative)) return false;

    // ---- (b) file NOT open -----------------------------------------------
    // Confirm it is really closed: editor/close already succeeded above, so a
    // fresh fs/write_text_file must auto-open it and still replace everything.
    std::string unopenedContent = content + "unopened-pass\n";
    const CallResult writtenUnopened =
        CallMethod(session, "fs/write_text_file",
                   Json{{"path", relative}, {"content", unopenedContent}});
    if (!ExpectTrue(writtenUnopened.ok, "fs/write_text_file (unopened file) succeeds")) {
        std::cerr << "[fail] fs/write unopened: " << writtenUnopened.errorCode << " "
                  << writtenUnopened.errorMessage << "\n";
        return false;
    }
    const CallResult savedUnopened =
        CallMethod(session, "editor/save", Json{{"path", relative}});
    if (!ExpectTrue(savedUnopened.ok, "editor/save after fs/write (unopened file) succeeds")) {
        return false;
    }
    {
        const std::optional<std::string> disk = ReadFileBytes(*absolute);
        if (!ExpectTrue(disk.has_value(), "fs/write unopened: disk file readable")) return false;
        if (!ExpectTrue(*disk == unopenedContent,
                        "fs/write unopened: on-disk bytes replaced (no old last line)")) {
            return false;
        }
    }
    const std::optional<Json> read =
        session->callMethod("editor/read", Json{{"path", relative}});
    if (!ExpectTrue(read.has_value(), "fs/write unopened: editor/read succeeds")) return false;
    if (!ExpectTrue(read->value("text", std::string()) == unopenedContent,
                    "fs/write unopened: live buffer matches")) {
        return false;
    }
    CloseQuietlyForce(session, relative);
    std::cout << "[step] fs-overwrite OK opened/unopened\n";
    return true;
}

bool RunStatusJsonMode(Session* session, const std::string& token) {
    if (!InitializeSession(session, token)) return false;
    const std::optional<Json> result = session->callMethod("ide/status");
    if (!ExpectTrue(result.has_value(), "ide/status responds")) return false;
    // Raw JSON for the python checker (single line on stdout).
    std::cout << result->dump() << "\n";
    if (!ExpectTrue(result->contains("openTabs"), "ide/status has openTabs")) return false;
    const Json& tabs = result->at("openTabs");
    if (!ExpectTrue(tabs.is_array(), "ide/status openTabs is an array")) return false;
    for (const Json& tab : tabs) {
        if (!ExpectTrue(tab.is_object(), "openTabs entry is an object (not a path string)")) {
            return false;
        }
        for (const char* key : {"uri", "path", "revision", "dirty", "languageId"}) {
            if (!ExpectTrue(tab.contains(key), "openTabs entry has all five keys")) {
                std::cerr << "[fail] missing key: " << key << "\n";
                return false;
            }
        }
        if (!ExpectTrue(tab["uri"].is_string() && tab["path"].is_string() &&
                            tab["revision"].is_number_integer() &&
                            tab["dirty"].is_boolean() && tab["languageId"].is_string(),
                        "openTabs entry types match the documented contract")) {
            return false;
        }
        if (!ExpectTrue(tab["uri"].get<std::string>().rfind("file:///", 0) == 0,
                        "openTabs uri uses the file:/// scheme")) {
            return false;
        }
    }
    // activeTab must be PRESENT: null when the active tab is untitled/absent.
    if (!ExpectTrue(result->contains("activeTab"),
                    "ide/status contains the activeTab key")) {
        return false;
    }
    const Json& active = result->at("activeTab");
    if (!ExpectTrue(active.is_null() || active.is_string(),
                    "activeTab is null or a path string")) {
        return false;
    }
    if (active.is_string()) {
        bool found = false;
        for (const Json& tab : tabs) {
            if (tab.value("path", std::string()) == active.get<std::string>()) {
                found = true;
                break;
            }
        }
        if (!ExpectTrue(found, "activeTab path is one of the openTabs paths")) return false;
    }
    std::cout << "[step] status-json OK (" << tabs.size() << " tabs, activeTab="
              << (active.is_null() ? "null" : active.get<std::string>()) << ")\n";
    return true;
}

bool RunDirtyCloseMode(Session* session, const std::string& token,
                       const std::string& relative) {
    if (!InitializeSession(session, token)) return false;
    const std::optional<fs::path> absolute = ResolveWorkspaceFile(session, relative);
    if (!absolute.has_value()) return false;
    const std::optional<std::string> originalDisk = ReadFileBytes(*absolute);
    if (!ExpectTrue(originalDisk.has_value(), "dirty-close target exists on disk")) return false;

    const CallResult opened = CallMethod(session, "editor/open", Json{{"path", relative}});
    if (!ExpectTrue(opened.ok, "dirty-close: editor/open succeeds")) return false;
    const std::int64_t revision = opened.result.value("revision", std::int64_t{0});

    const std::optional<Json> read =
        session->callMethod("editor/read", Json{{"path", relative}});
    if (!ExpectTrue(read.has_value(), "dirty-close: editor/read succeeds")) return false;
    const std::string original = read->value("text", std::string());
    const std::int64_t line = static_cast<std::int64_t>(
        std::count(original.begin(), original.end(), '\n'));
    const std::string lastLine = LineTextAt(original, static_cast<std::size_t>(line));
    const std::int64_t column = static_cast<std::int64_t>(Utf16LengthClient(lastLine));
    Json edits = Json::array();
    edits.push_back(Json{{"startLine", line},
                         {"startColumn", column},
                         {"endLine", line},
                         {"endColumn", column},
                         {"newText", "\n// dirty-close probe\n"}});
    const CallResult applied =
        CallMethod(session, "editor/applyEdits",
                   Json{{"path", relative}, {"expectedRevision", revision}, {"edits", edits}});
    if (!ExpectTrue(applied.ok, "dirty-close: editor/applyEdits succeeds")) return false;
    if (!ExpectTrue(applied.result.value("dirty", false), "dirty-close: buffer is dirty")) {
        return false;
    }
    if (!AssertDirtyBufferRefusal(session, relative)) return false;
    // The refused close must not have saved anything to disk.
    const std::optional<std::string> afterDisk = ReadFileBytes(*absolute);
    if (!ExpectTrue(afterDisk.has_value() && *afterDisk == *originalDisk,
                    "dirty-close: disk file is untouched by the refused close")) {
        return false;
    }
    // The tab is still open (readable) after the refusal.
    const std::optional<Json> stillOpen =
        session->callMethod("editor/read", Json{{"path", relative}});
    if (!ExpectTrue(stillOpen.has_value(), "dirty-close: tab stays open after refusal")) {
        return false;
    }
    std::cout << "[step] dirty-close -32000 OK\n";
    CloseQuietlyForce(session, relative);  // discard the probe edit
    return true;
}

bool RunColumnEditMode(Session* session, const std::string& token,
                       const std::string& relative) {
    if (!InitializeSession(session, token)) return false;
    const std::optional<fs::path> absolute = ResolveWorkspaceFile(session, relative);
    if (!absolute.has_value()) return false;

    const CallResult opened = CallMethod(session, "editor/open", Json{{"path", relative}});
    if (!ExpectTrue(opened.ok, "column-edit: editor/open succeeds")) return false;
    std::int64_t revision = opened.result.value("revision", std::int64_t{0});
    const std::optional<Json> read =
        session->callMethod("editor/read", Json{{"path", relative}});
    if (!ExpectTrue(read.has_value(), "column-edit: editor/read succeeds")) return false;
    std::string expected = read->value("text", std::string());

    const std::string firstLine = LineTextAt(expected, 0);
    if (!ExpectTrue(Utf16LengthClient(firstLine) >= 12, "column-edit: first line is long enough")) {
        std::cerr << "[fail] prepare a first line with ASCII + CJK + emoji (>= 12 UTF-16 units)\n";
        return false;
    }
    if (!ExpectTrue(Utf16LengthClient(firstLine) != firstLine.size(),
                    "column-edit: first line has non-ASCII")) {
        return false;
    }

    // Three consecutive insertions at UTF-16 columns >= 5: ASCII, CJK, emoji.
    struct Step {
        std::int64_t column;
        const char* text;
    };
    const Step steps[] = {{5, "A"}, {7, "中"}, {11, "😀"}};
    for (const Step& step : steps) {
        const std::string lineText = LineTextAt(expected, 0);
        const std::size_t byteInLine = Utf16ColumnToByteClient(lineText, step.column);
        Json edits = Json::array();
        edits.push_back(Json{{"startLine", 0},
                             {"startColumn", step.column},
                             {"endLine", 0},
                             {"endColumn", step.column},
                             {"newText", step.text}});
        const CallResult applied =
            CallMethod(session, "editor/applyEdits",
                       Json{{"path", relative}, {"expectedRevision", revision}, {"edits", edits}});
        if (!ExpectTrue(applied.ok, "column-edit: editor/applyEdits succeeds")) {
            std::cerr << "[fail] applyEdits: " << applied.errorCode << " "
                      << applied.errorMessage << "\n";
            return false;
        }
        revision = applied.result.value("newRevision", revision);
        expected.insert(static_cast<std::size_t>(byteInLine), step.text);
    }

    // Exact byte comparison against the independently computed reference.
    const std::optional<Json> reread =
        session->callMethod("editor/read", Json{{"path", relative}});
    if (!ExpectTrue(reread.has_value(), "column-edit: editor/read succeeds")) return false;
    const std::string actual = reread->value("text", std::string());
    if (!ExpectTrue(actual == expected,
                    "column-edit: live buffer bytes exactly match the UTF-16 reference")) {
        std::cerr << "[fail] expected " << expected.size() << " bytes, got " << actual.size()
                  << "\n";
        return false;
    }
    const CallResult saved = CallMethod(session, "editor/save", Json{{"path", relative}});
    if (!ExpectTrue(saved.ok, "column-edit: editor/save succeeds")) return false;
    const std::optional<std::string> disk = ReadFileBytes(*absolute);
    if (!ExpectTrue(disk.has_value() && *disk == expected,
                    "column-edit: on-disk bytes exactly match the UTF-16 reference")) {
        return false;
    }
    std::cout << "[step] column-edit OK (3 edits from column 5, " << expected.size()
              << " bytes verified)\n";
    CloseQuietlyForce(session, relative);
    return true;
}

// v1.4.4 (LIVE-R13-09 / RAC-104): a file above the 16 MiB host read ceiling must
// be rejected from its metadata BEFORE any byte is read, i.e. in milliseconds
// rather than after slurping the whole file. The script prepares a >16 MiB file.
bool RunReadOverLimitMode(Session* session, const std::string& token,
                          const std::string& relative) {
    if (!InitializeSession(session, token)) return false;
    if (relative.empty()) {
        std::cerr << "[error] --read-over-limit requires a workspace-relative path\n";
        return false;
    }
    const std::optional<fs::path> absolute = ResolveWorkspaceFile(session, relative);
    if (!absolute.has_value()) return false;
    std::error_code sizeError;
    const std::uintmax_t size = fs::file_size(*absolute, sizeError);
    if (sizeError || size <= 16u * 1024u * 1024u) {
        std::cerr << "[error] --read-over-limit target must be >16 MiB (file_size failed or "
                     "too small)\n";
        return false;
    }
    const auto start = std::chrono::steady_clock::now();
    const CallResult read = CallMethod(session, "editor/read", Json{{"path", relative}});
    const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                               std::chrono::steady_clock::now() - start)
                               .count();
    if (!ExpectTrue(read.responded, "over-limit editor/read responds")) return false;
    if (!ExpectTrue(!read.ok, "over-limit editor/read is rejected")) return false;
    // The host pre-checks std::filesystem::file_size() (16 MiB) and/or the 4 MiB
    // NDJSON frame ceiling; both are valid fast refusals for this probe.
    const bool limitCode = read.errorCode == kLimitExceeded;  // -32002
    const bool limitMessage = read.errorMessage.find("16 MiB") != std::string::npos ||
                              read.errorMessage.find("payload too large") != std::string::npos ||
                              read.errorMessage.find("4 MiB") != std::string::npos;
    if (!ExpectTrue(limitCode || limitMessage,
                    "over-limit read carries a limit error/prefix")) {
        std::cerr << "[fail] code=" << read.errorCode << " message=" << read.errorMessage
                  << "\n";
        return false;
    }
    if (!ExpectTrue(elapsedMs <= 2000, "over-limit read is rejected within 2 s")) {
        std::cerr << "[fail] took " << elapsedMs << " ms\n";
        return false;
    }
    std::cout << "[step] over-limit read rejected fast (" << elapsedMs << "ms, code="
              << read.errorCode << ")\n";
    return true;
}

// v1.4.4 (LIVE-R13-02 / BR-109 / RAC-101): the GUI was started with a folder and
// no file, so the active tab is the empty untitled document and `activeTab` must
// be an explicit JSON null on the wire.
bool RunActiveTabNullMode(Session* session, const std::string& token) {
    if (!InitializeSession(session, token)) return false;
    const std::optional<Json> result = session->callMethod("ide/status");
    if (!ExpectTrue(result.has_value(), "active-tab-null: ide/status responds")) return false;
    if (!ExpectTrue(result->contains("activeTab"), "active-tab-null: activeTab key present")) {
        return false;
    }
    if (!ExpectTrue(result->at("activeTab").is_null(),
                    "active-tab-null: activeTab is null when no bound tab is active")) {
        std::cerr << "[fail] activeTab=" << result->at("activeTab").dump() << "\n";
        return false;
    }
    std::cout << "[step] activeTab null OK\n";
    return true;
}

bool RunUntrustedMode(Session* session, const std::string& token,
                      const std::string& relative) {
    if (!InitializeSession(session, token)) return false;
    const std::string probe = relative.empty() ? "untrusted-probe.md" : relative;
    const CallResult written = CallMethod(
        session, "fs/write_text_file", Json{{"path", probe}, {"content", "should never land"}});
    if (!ExpectTrue(written.responded, "untrusted: fs/write_text_file responds")) return false;
    if (!ExpectTrue(!written.ok, "untrusted: fs/write_text_file is refused")) return false;
    if (!ExpectTrue(written.errorCode == kPermissionDenied,
                    "untrusted: fs/write_text_file returns -32000")) {
        std::cerr << "[fail] got code " << written.errorCode << "\n";
        return false;
    }
    if (!ExpectTrue(written.errorMessage.find("not trusted") != std::string::npos,
                    "untrusted: message mentions the untrusted workspace")) {
        std::cerr << "[fail] message: " << written.errorMessage << "\n";
        return false;
    }
    // editor/open is a read-side entry point and must be refused as well.
    const CallResult opened = CallMethod(session, "editor/open", Json{{"path", probe}});
    if (!ExpectTrue(opened.responded && !opened.ok && opened.errorCode == kPermissionDenied,
                    "untrusted: editor/open returns -32000")) {
        return false;
    }
    std::cout << "[step] untrusted -32000 OK\n";
    return true;
}

// Runs the documented end-to-end sequence on `file` (workspace-relative).
bool RunSequence(Session* session, const std::string& token, const std::string& file,
                 bool keepOpen) {
    if (!InitializeSession(session, token)) return false;

    std::optional<Json> result = session->callMethod("ide/status");
    if (!result.has_value()) return false;
    // LIVE-R13-02: openTabs is an object array with the five documented keys and
    // activeTab is always present (null when the active tab is untitled).
    const Json openTabs = result->value("openTabs", Json::array());
    if (!ExpectTrue(openTabs.is_array(), "ide/status openTabs is an array")) return false;
    for (const Json& tab : openTabs) {
        if (!ExpectTrue(tab.is_object(), "openTabs entry is an object")) return false;
        for (const char* key : {"uri", "path", "revision", "dirty", "languageId"}) {
            if (!ExpectTrue(tab.contains(key), "openTabs entry has the five documented keys")) {
                std::cerr << "[fail] missing key: " << key << "\n";
                return false;
            }
        }
    }
    if (!ExpectTrue(result->contains("activeTab"),
                    "ide/status always contains the activeTab key")) {
        return false;
    }
    std::cout << "[step] ide/status OK (foreground=" << result->value("foreground", false)
              << ", minimized=" << result->value("minimized", false)
              << ", tabs=" << openTabs.size()
              << ", activeTab="
              << (result->at("activeTab").is_null() ? "null" : "path") << ")\n";

    std::string path = file;
    if (path.empty()) {
        // Fall back to the first open tab reported by the live instance.
        if (!openTabs.empty()) path = openTabs.front().value("path", std::string());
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
    // v1.4.4: the client-side UTF-16 reference used by --column-edit.
    const std::string mixed = "abc\xE4\xB8\xAD\xE6\x96\x87" "\xF0\x9F\x98\x80" "def";
    if (!ExpectTrue(Utf16LengthClient(mixed) == 10, "utf16 length reference") ||
        !ExpectTrue(Utf16ColumnToByteClient(mixed, 5) == 9, "utf16 column 5 reference") ||
        !ExpectTrue(Utf16ColumnToByteClient(mixed, 7) == 13, "utf16 column 7 reference") ||
        !ExpectTrue(Utf16ColumnToByteClient(mixed, 10) == 16, "utf16 line-end reference")) {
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
    bool statusJson = false;
    bool untrusted = false;
    bool activeTabNull = false;
    std::string manifestPath;
    std::string attachExe;
    std::string file;
    std::string newFile;
    std::string fsOverwrite;
    std::string dirtyClose;
    std::string columnEdit;
    std::string readOverLimit;
    std::string content;
    std::string contentFile;
    bool keepOpen = false;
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
        } else if (argument == "--new-file" && index + 1 < argc) {
            newFile = argv[++index];
        } else if (argument == "--fs-overwrite" && index + 1 < argc) {
            fsOverwrite = argv[++index];
        } else if (argument == "--dirty-close" && index + 1 < argc) {
            dirtyClose = argv[++index];
        } else if (argument == "--column-edit" && index + 1 < argc) {
            columnEdit = argv[++index];
        } else if (argument == "--read-over-limit" && index + 1 < argc) {
            readOverLimit = argv[++index];
        } else if (argument == "--active-tab-null") {
            activeTabNull = true;
        } else if (argument == "--content" && index + 1 < argc) {
            content = argv[++index];
        } else if (argument == "--content-file" && index + 1 < argc) {
            contentFile = argv[++index];
        } else if (argument == "--status-json") {
            statusJson = true;
        } else if (argument == "--untrusted") {
            untrusted = true;
        } else if (argument == "--keep-open") {
            keepOpen = true;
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

    // --content-file wins over --content; the file content is used verbatim.
    if (!contentFile.empty()) {
        const std::optional<std::string> loaded =
            ReadFileBytes(fs::path(npide::path::PathFromUtf8(contentFile)));
        if (!loaded.has_value()) {
            std::cerr << "[error] cannot read --content-file: " << contentFile << "\n";
            return 2;
        }
        content = *loaded;
    }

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

    bool success = false;
    if (!newFile.empty()) {
        success = RunNewFileMode(&session, manifest->token, newFile, content);
    } else if (!fsOverwrite.empty()) {
        success = RunFsOverwriteMode(&session, manifest->token, fsOverwrite, content);
    } else if (statusJson) {
        success = RunStatusJsonMode(&session, manifest->token);
    } else if (!dirtyClose.empty()) {
        success = RunDirtyCloseMode(&session, manifest->token, dirtyClose);
    } else if (!columnEdit.empty()) {
        success = RunColumnEditMode(&session, manifest->token, columnEdit);
    } else if (!readOverLimit.empty()) {
        success = RunReadOverLimitMode(&session, manifest->token, readOverLimit);
    } else if (activeTabNull) {
        success = RunActiveTabNullMode(&session, manifest->token);
    } else if (untrusted) {
        success = RunUntrustedMode(&session, manifest->token, file);
    } else {
        success = RunSequence(&session, manifest->token, file, keepOpen);
    }
    if (!success) {
        std::cerr << "[fail] live-agent E2E mode failed\n";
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
