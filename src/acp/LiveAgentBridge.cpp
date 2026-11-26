// SPDX-License-Identifier: MIT
// v1.4.3 (EXT-AGENT-01 / SR-32 / BR-107 / RAC-99): live-GUI external-Agent
// Named Pipe bridge - overlapped owner-only pipe + NDJSON JSON-RPC 2.0 +
// 256-bit session token + atomic discovery manifest + UI-thread dispatch.
//
// No network import exists in this translation unit: the only libraries pulled
// in are system DLLs (bcrypt.dll for BCryptGenRandom, advapi32.dll for SDDL).
// See LiveAgentBridge.hpp for the full design/threading contract.
#include "acp/LiveAgentBridge.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
// System CSPRNG only (RED-11: no network / no third-party crypto DLL).
#include <bcrypt.h>
#include <sddl.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <fstream>
#include <list>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "acp/AcpProtocol.hpp"
#include "acp/AcpWorkspace.hpp"
#include "acp/LiveAgentHost.hpp"
#include "core/Encoding.hpp"
#include "core/PathUtil.hpp"
#include "security/Limits.hpp"
#include "security/ToolchainTrustPolicy.hpp"

#pragma comment(lib, "bcrypt.lib")
#pragma comment(lib, "advapi32.lib")

namespace npide::acp {

namespace fs = std::filesystem;
namespace path = npide::path;

namespace {

// Owner-only DACL: "D:(A;;GA;;;OW)" grants generic-all to the object owner
// (the current logged-on user) and nobody else. Same hardened model as
// app/SingleInstance.cpp (NP-09 / VULN-01).
constexpr wchar_t kOwnerOnlySddl[] = L"D:(A;;GA;;;OW)";
constexpr wchar_t kPipePrefix[] = L"\\\\.\\pipe\\";
constexpr wchar_t kDefaultPipeStem[] = L"NotePadLiteIDE-Agent-v1-";
constexpr std::size_t kPipeBufferBytes = 64u * 1024u;
constexpr std::size_t kManifestReadLimit = 256u * 1024u;
constexpr std::size_t kMaxEditsPerBatch = 10'000;
constexpr std::size_t kMaxMethodNameEcho = 128;
constexpr DWORD kStartReadyTimeoutMs = 5'000;

std::mutex& StatusMutex() {
    static std::mutex mutex;
    return mutex;
}
std::optional<LiveAgentConnectionStatus>& StatusSlot() {
    static std::optional<LiveAgentConnectionStatus> status;
    return status;
}

void PublishStatus(const LiveAgentConnectionStatus& status) {
    std::lock_guard<std::mutex> lock(StatusMutex());
    StatusSlot() = status;
}

void ClearStatus(std::uint32_t pid, std::string_view pipeName) {
    std::lock_guard<std::mutex> lock(StatusMutex());
    if (!StatusSlot().has_value()) return;
    if (StatusSlot()->pid == pid && StatusSlot()->pipeName == pipeName) StatusSlot().reset();
}

PSECURITY_DESCRIPTOR MakeOwnerOnlyDescriptor() {
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    if (::ConvertStringSecurityDescriptorToSecurityDescriptorW(kOwnerOnlySddl, SDDL_REVISION_1,
                                                               &descriptor, nullptr) == FALSE) {
        return nullptr;
    }
    return descriptor;
}

std::string SanitizeForError(std::string_view text) {
    std::string out;
    out.reserve(std::min<std::size_t>(text.size(), 200));
    for (const char ch : text) {
        if (out.size() >= 200) break;
        const unsigned char byte = static_cast<unsigned char>(ch);
        if (byte < 0x20 || byte == 0x7F) {
            out.push_back('?');
        } else if (ch == '"' || ch == '\'' || ch == '\\') {
            out.push_back('_');
        } else {
            out.push_back(ch);
        }
    }
    return out;
}

bool EqualsIgnoreCase(std::string_view left, std::string_view right) {
    if (left.size() != right.size()) return false;
    for (std::size_t index = 0; index < left.size(); ++index) {
        if (std::tolower(static_cast<unsigned char>(left[index])) !=
            std::tolower(static_cast<unsigned char>(right[index]))) {
            return false;
        }
    }
    return true;
}

bool StartsWithIgnoreCase(std::string_view text, std::string_view prefix) {
    return text.size() >= prefix.size() && EqualsIgnoreCase(text.substr(0, prefix.size()), prefix);
}

bool ConstantTimeEquals(std::string_view left, std::string_view right) {
    unsigned char difference = static_cast<unsigned char>(left.size() ^ right.size());
    const std::size_t length = std::max(left.size(), right.size());
    for (std::size_t index = 0; index < length; ++index) {
        const unsigned char a = index < left.size() ? static_cast<unsigned char>(left[index]) : 0;
        const unsigned char b = index < right.size() ? static_cast<unsigned char>(right[index]) : 0;
        difference = static_cast<unsigned char>(difference | (a ^ b));
    }
    return difference == 0;
}

bool GetStringParam(const Json& object, const char* key, std::string* out) {
    if (out == nullptr || !object.is_object()) return false;
    const auto found = object.find(key);
    if (found == object.end() || !found->is_string()) return false;
    *out = found->get<std::string>();
    return true;
}

bool GetBoolParam(const Json& object, const char* key, bool fallback) {
    if (!object.is_object()) return fallback;
    const auto found = object.find(key);
    if (found == object.end() || !found->is_boolean()) return fallback;
    return found->get<bool>();
}

bool GetInt64Param(const Json& object, const char* key, std::int64_t* out) {
    if (out == nullptr || !object.is_object()) return false;
    const auto found = object.find(key);
    if (found == object.end() || !found->is_number_integer()) return false;
    *out = found->get<std::int64_t>();
    return true;
}

// true when the schema-declared integer param is present but has the wrong type
bool HasNonIntegerParam(const Json& object, const char* key) {
    if (!object.is_object()) return false;
    const auto found = object.find(key);
    return found != object.end() && !found->is_null() && !found->is_number_integer();
}

bool IsUncPath(std::string_view utf8) {
    // "\\\\server\\share" is network; "\\\\?\\C:\\" and "\\\\.\\" are local
    // device namespaces created by the path helpers and stay allowed.
    if (utf8.size() < 2 || utf8[0] != '\\' || utf8[1] != '\\') return false;
    if (utf8.size() >= 3 && (utf8[2] == '?' || utf8[2] == '.')) return false;
    return true;
}

void EnsureOwnerOnlyDirectory(const fs::path& directory) {
    std::error_code ec;
    if (directory.empty() || fs::is_directory(directory, ec)) return;
    const fs::path parent = directory.parent_path();
    if (!parent.empty()) fs::create_directories(parent, ec);
    PSECURITY_DESCRIPTOR descriptor = MakeOwnerOnlyDescriptor();
    if (descriptor != nullptr) {
        SECURITY_ATTRIBUTES attributes{};
        attributes.nLength = sizeof(attributes);
        attributes.bInheritHandle = FALSE;
        attributes.lpSecurityDescriptor = descriptor;
        (void)::CreateDirectoryW(directory.c_str(), &attributes);
        ::LocalFree(descriptor);
    }
    if (!fs::is_directory(directory, ec)) fs::create_directories(directory, ec);
}

bool ReadFileBounded(const fs::path& file, std::string* content, std::string* error) {
    std::error_code ec;
    if (!fs::is_regular_file(file, ec) || ec) {
        if (error != nullptr) *error = "file does not exist";
        return false;
    }
    const std::uintmax_t size = fs::file_size(file, ec);
    if (ec) {
        if (error != nullptr) *error = "file size cannot be queried";
        return false;
    }
    if (size == 0 || size > kManifestReadLimit) {
        if (error != nullptr) *error = "file size is outside the accepted range";
        return false;
    }
    std::ifstream input(file, std::ios::binary);
    if (!input.is_open()) {
        if (error != nullptr) *error = "file cannot be opened";
        return false;
    }
    content->assign(static_cast<std::size_t>(size), '\0');
    input.read(content->data(), static_cast<std::streamsize>(content->size()));
    if (!input) {
        if (error != nullptr) *error = "file read failed";
        return false;
    }
    return true;
}

// Overlapped read that is also interruptible by the bridge stop event.
// Returns true on a completed read; sets *stopped when the stop event fired.
bool OverlappedRead(HANDLE pipe, HANDLE event, HANDLE stopEvent, char* buffer,
                    DWORD capacity, DWORD* readBytes, bool* stopped) {
    if (readBytes != nullptr) *readBytes = 0;
    if (stopped != nullptr) *stopped = false;
    ::ResetEvent(event);
    OVERLAPPED overlapped{};
    overlapped.hEvent = event;
    DWORD bytes = 0;
    const BOOL ok = ::ReadFile(pipe, buffer, capacity, &bytes, &overlapped);
    if (ok != FALSE) {
        if (readBytes != nullptr) *readBytes = bytes;
        return true;
    }
    if (::GetLastError() != ERROR_IO_PENDING) return false;
    HANDLE waits[2] = {event, stopEvent};
    const DWORD wait = ::WaitForMultipleObjects(2, waits, FALSE, INFINITE);
    if (wait == WAIT_OBJECT_0 + 1) {
        ::CancelIoEx(pipe, &overlapped);
        DWORD ignored = 0;
        (void)::GetOverlappedResult(pipe, &overlapped, &ignored, FALSE);
        if (stopped != nullptr) *stopped = true;
        return false;
    }
    if (wait != WAIT_OBJECT_0) return false;
    if (::GetOverlappedResult(pipe, &overlapped, &bytes, FALSE) == FALSE) return false;
    if (readBytes != nullptr) *readBytes = bytes;
    return true;
}

// Overlapped write-all for a byte-mode pipe; interruptible by the stop event.
bool OverlappedWriteAll(HANDLE pipe, HANDLE event, HANDLE stopEvent, const char* data,
                        std::size_t size, bool* stopped) {
    if (stopped != nullptr) *stopped = false;
    std::size_t written = 0;
    while (written < size) {
        const DWORD chunk = static_cast<DWORD>(std::min<std::size_t>(size - written, 1u << 20));
        ::ResetEvent(event);
        OVERLAPPED overlapped{};
        overlapped.hEvent = event;
        DWORD transferred = 0;
        const BOOL ok = ::WriteFile(pipe, data + written, chunk, &transferred, &overlapped);
        if (ok == FALSE) {
            if (::GetLastError() != ERROR_IO_PENDING) return false;
            HANDLE waits[2] = {event, stopEvent};
            const DWORD wait = ::WaitForMultipleObjects(2, waits, FALSE, INFINITE);
            if (wait == WAIT_OBJECT_0 + 1) {
                ::CancelIoEx(pipe, &overlapped);
                DWORD ignored = 0;
                (void)::GetOverlappedResult(pipe, &overlapped, &ignored, FALSE);
                if (stopped != nullptr) *stopped = true;
                return false;
            }
            if (wait != WAIT_OBJECT_0) return false;
            if (::GetOverlappedResult(pipe, &overlapped, &transferred, FALSE) == FALSE) {
                return false;
            }
        }
        if (transferred == 0) return false;
        written += transferred;
    }
    return true;
}

}  // namespace

// Per-connection protocol state: the session is only usable after initialize.
struct LiveAgentConnectionState {
    bool initialized = false;
};

// ---------------------------------------------------------------- Impl

struct LiveAgentBridge::Impl {
    LiveAgentHost* host = nullptr;
    LiveAgentBridgeOptions options;
    std::uint32_t pid = 0;

    std::atomic<bool> running{false};
    std::atomic<bool> stopping{false};
    std::atomic<bool> pipeReady{false};
    std::atomic<bool> pipeFailed{false};
    std::string pipeFailureReason;

    std::string token;
    std::string pipeNameUtf8;
    std::wstring pipeNameWide;
    std::string workspaceRoot;
    std::string startedAt;
    fs::path manifestPath;  // <dir>/live-agent-<pid>.json
    fs::path latestPath;    // <dir>/live-agent.json

    HANDLE stopEvent = nullptr;
    HANDLE readyEvent = nullptr;
    HANDLE failedEvent = nullptr;

    std::thread acceptThread;
    struct ConnectionSlot {
        std::thread thread;
        std::shared_ptr<std::atomic<bool>> done;
    };
    std::list<ConnectionSlot> slots;  // owned by the accept thread while it runs
    std::mutex activePipeMutex;
    std::set<HANDLE> activePipes;

    // ---- small helpers ---------------------------------------------------

    void CloseConnectionPipe(HANDLE pipe) {
        if (pipe == nullptr || pipe == INVALID_HANDLE_VALUE) return;
        {
            std::lock_guard<std::mutex> lock(activePipeMutex);
            activePipes.erase(pipe);
        }
        ::CloseHandle(pipe);
    }

    void SetPipeFailure(const std::string& reason) {
        if (!pipeFailureReason.empty()) return;
        pipeFailureReason = SanitizeForError(reason);
        pipeFailed.store(true);
        if (failedEvent != nullptr) ::SetEvent(failedEvent);
    }

    // ---- GUI marshalling (never blocks the UI thread) --------------------

    bool RunHostTask(const std::function<bool(std::string*)>& task, std::string* error) {
        struct State {
            std::mutex mutex;
            std::condition_variable cv;
            bool done = false;
            bool ok = false;
            std::string error;
        };
        auto state = std::make_shared<State>();
        try {
            host->postTask([state, task]() {
                std::string taskError;
                bool ok = false;
                try {
                    ok = task(&taskError);
                } catch (const std::exception& exception) {
                    ok = false;
                    taskError = std::string("GUI host exception: ") + exception.what();
                } catch (...) {
                    ok = false;
                    taskError = "GUI host exception";
                }
                std::lock_guard<std::mutex> lock(state->mutex);
                state->done = true;
                state->ok = ok;
                state->error = std::move(taskError);
                state->cv.notify_all();
            });
        } catch (...) {
            if (error != nullptr) *error = "cannot queue the GUI task";
            return false;
        }
        const auto deadline = std::chrono::steady_clock::now() +
                              std::chrono::milliseconds(limits::kAcpRequestTimeoutMs);
        std::unique_lock<std::mutex> lock(state->mutex);
        while (!state->done) {
            if (stopping.load()) {
                if (error != nullptr) *error = "the live-agent bridge is stopping";
                return false;
            }
            state->cv.wait_for(lock, std::chrono::milliseconds(100));
            if (!state->done && std::chrono::steady_clock::now() >= deadline) {
                if (error != nullptr) *error = "the GUI did not answer within 30 s";
                return false;
            }
        }
        if (error != nullptr) *error = state->error;
        return state->ok;
    }

    bool RunHostJsonTask(const std::function<Json()>& task, Json* value, std::string* error) {
        Json produced;
        const bool ok = RunHostTask(
            [&produced, task](std::string* taskError) {
                try {
                    produced = task();
                } catch (const std::exception& exception) {
                    if (taskError != nullptr) {
                        *taskError = std::string("GUI host exception: ") + exception.what();
                    }
                    return false;
                } catch (...) {
                    if (taskError != nullptr) *taskError = "GUI host exception";
                    return false;
                }
                return true;
            },
            error);
        if (ok && value != nullptr) *value = std::move(produced);
        return ok;
    }

    // ---- error mapping ---------------------------------------------------

    Json HostFailure(const JsonRpcId& id, const std::string& error, const char* fallback) const {
        const std::string message = error.empty() ? std::string(fallback) : error;
        if (IsRevisionConflictError(message)) {
            return MakeError(id, kLiveAgentRevisionConflict, message);
        }
        if (StartsWithIgnoreCase(message, kUntrustedWorkspaceError) ||
            StartsWithIgnoreCase(message, kDirtyBufferError) ||
            message.find("not trusted") != std::string::npos) {
            return MakeError(id, kPermissionDenied, message);
        }
        return MakeError(id, kInternalError, message);
    }

    // Resolves the wire `path` against the host workspace. Returns 0 when OK,
    // otherwise the JSON-RPC application error to answer with.
    int ResolvePathParam(const Json& params, fs::path* resolved, std::string* error) const {
        std::string requested;
        if (!GetStringParam(params, "path", &requested) || requested.empty()) {
            if (error != nullptr) *error = "this method requires a non-empty `path` string";
            return kInvalidParams;
        }
        if (workspaceRoot.empty()) {
            if (error != nullptr) *error = "no trusted workspace is open";
            return kWorkspaceViolation;
        }
        std::string reason;
        if (!ResolveWorkspacePath(fs::path(path::PathFromUtf8(workspaceRoot)), requested, resolved,
                                  &reason)) {
            if (error != nullptr) {
                *error = reason.empty() ? "path is outside the trusted workspace" : reason;
            }
            return kWorkspaceViolation;
        }
        return 0;
    }

    // ---- method handlers -------------------------------------------------

    Json HandleInitialize(const JsonRpcId& id, const Json& params, bool* initialized) const {
        std::string provided;
        if (!GetStringParam(params, "token", &provided) || provided.empty()) {
            return MakeError(id, kWorkspaceViolation, "initialize requires a session token");
        }
        if (!ConstantTimeEquals(provided, token)) {
            return MakeError(id, kWorkspaceViolation, "invalid session token");
        }
        if (initialized != nullptr) *initialized = true;
        Json capabilities = Json::object();
        capabilities["liveEditorOps"] = true;
        capabilities["supportsBackgroundEdit"] = true;
        capabilities["expectedRevisionGuard"] = true;
        capabilities["singleStepUndo"] = true;
        Json result = Json::object();
        result["protocolVersion"] = kLiveAgentProtocolVersion;
        result["capabilities"] = std::move(capabilities);
        result["pid"] = pid;
        result["workspaceRoot"] = workspaceRoot;
        return MakeResult(id, result);
    }

    Json HandleStatus(const JsonRpcId& id) {
        Json value;
        std::string hostError;
        if (!RunHostJsonTask([this]() { return host->statusJson(); }, &value, &hostError)) {
            return HostFailure(id, hostError, "cannot query the IDE status");
        }
        if (!value.is_object()) value = Json::object();
        if (!value.contains("pid")) value["pid"] = pid;
        if (!value.contains("workspaceRoot")) value["workspaceRoot"] = workspaceRoot;
        if (!value.contains("foreground")) value["foreground"] = false;
        if (!value.contains("minimized")) value["minimized"] = false;
        if (!value.contains("openTabs")) value["openTabs"] = Json::array();
        return MakeResult(id, value);
    }

    Json HandleEditorOpen(const JsonRpcId& id, const Json& params) {
        fs::path resolved;
        std::string pathError;
        const int resolveCode = ResolvePathParam(params, &resolved, &pathError);
        if (resolveCode != 0) return MakeError(id, resolveCode, pathError);
        const bool focusTab = GetBoolParam(params, "focusTab", false);
        const bool activateWindow =
            GetBoolParam(params, "activateWindow", false) && options.allowActivateWindow;
        const std::string pathUtf8 = path::PathToUtf8(resolved);
        std::int64_t revision = 0;
        std::string hostError;
        if (!RunHostTask(
                [&](std::string* error) {
                    return host->openFile(pathUtf8, focusTab, activateWindow, &revision, error);
                },
                &hostError)) {
            return HostFailure(id, hostError, "cannot open the file");
        }
        Json result = Json::object();
        result["revision"] = revision;
        result["path"] = pathUtf8;
        result["activated"] = activateWindow;
        return MakeResult(id, result);
    }

    Json HandleEditorRead(const JsonRpcId& id, const Json& params) {
        fs::path resolved;
        std::string pathError;
        const int resolveCode = ResolvePathParam(params, &resolved, &pathError);
        if (resolveCode != 0) return MakeError(id, resolveCode, pathError);
        if (HasNonIntegerParam(params, "startLine") || HasNonIntegerParam(params, "endLine")) {
            return MakeError(id, kInvalidParams, "startLine/endLine must be integer line numbers");
        }
        const std::string pathUtf8 = path::PathToUtf8(resolved);
        std::optional<std::pair<std::string, std::int64_t>> content;
        std::string hostError;
        if (!RunHostTask(
                [&](std::string* error) {
                    content = host->readFile(pathUtf8, error);
                    return content.has_value();
                },
                &hostError)) {
            return HostFailure(id, hostError, "cannot read the file");
        }
        std::int64_t startLine = -1;
        std::int64_t endLine = -1;
        GetInt64Param(params, "startLine", &startLine);
        GetInt64Param(params, "endLine", &endLine);
        const bool windowed = params.contains("startLine") || params.contains("endLine");
        std::string text = windowed ? SliceLines(content->first, startLine, endLine)
                                    : content->first;
        Json result = Json::object();
        result["path"] = pathUtf8;
        result["revision"] = content->second;
        result["text"] = std::move(text);
        return MakeResult(id, result);
    }

    Json HandleEditorApplyEdits(const JsonRpcId& id, const Json& params) {
        fs::path resolved;
        std::string pathError;
        const int resolveCode = ResolvePathParam(params, &resolved, &pathError);
        if (resolveCode != 0) return MakeError(id, resolveCode, pathError);
        const bool force = GetBoolParam(params, "force", false);
        std::int64_t expectedRevision = -1;
        if (params.contains("expectedRevision") && !params["expectedRevision"].is_null()) {
            if (!params["expectedRevision"].is_number_integer()) {
                return MakeError(id, kInvalidParams, "expectedRevision must be an integer");
            }
            expectedRevision = params["expectedRevision"].get<std::int64_t>();
            if (expectedRevision < 0) {
                return MakeError(id, kInvalidParams, "expectedRevision must be >= 0");
            }
        } else if (!force) {
            return MakeError(id, kInvalidParams,
                             "editor/applyEdits requires expectedRevision (or force:true)");
        }
        if (force) expectedRevision = -1;
        const auto editsIt = params.find("edits");
        if (editsIt == params.end() || !editsIt->is_array() || editsIt->empty()) {
            return MakeError(id, kInvalidParams,
                             "editor/applyEdits requires a non-empty edits array");
        }
        if (editsIt->size() > kMaxEditsPerBatch) {
            return MakeError(id, kInvalidParams, "too many edits in one batch");
        }
        std::vector<LiveAgentEdit> edits;
        edits.reserve(editsIt->size());
        std::size_t totalNewTextBytes = 0;
        for (const Json& entry : *editsIt) {
            if (!entry.is_object()) {
                return MakeError(id, kInvalidParams, "each edit must be an object");
            }
            LiveAgentEdit edit;
            if (!GetInt64Param(entry, "startLine", &edit.startLine) ||
                !GetInt64Param(entry, "startColumn", &edit.startColumn) ||
                !GetInt64Param(entry, "endLine", &edit.endLine) ||
                !GetInt64Param(entry, "endColumn", &edit.endColumn) ||
                !GetStringParam(entry, "newText", &edit.newText)) {
                return MakeError(
                    id, kInvalidParams,
                    "each edit requires integer startLine/startColumn/endLine/endColumn and "
                    "a string newText");
            }
            if (edit.startLine < 0 || edit.startColumn < 0 || edit.endLine < 0 ||
                edit.endColumn < 0) {
                return MakeError(id, kInvalidParams, "edit coordinates must be >= 0");
            }
            if (edit.endLine < edit.startLine ||
                (edit.endLine == edit.startLine && edit.endColumn < edit.startColumn)) {
                return MakeError(id, kInvalidParams, "edit end is before its start");
            }
            totalNewTextBytes += edit.newText.size();
            if (totalNewTextBytes > limits::kAcpMaxFileBytes) {
                return MakeError(id, kLimitExceeded,
                                 "the edit payload exceeds the 8 MiB transfer limit");
            }
            edits.push_back(std::move(edit));
        }
        const std::string pathUtf8 = path::PathToUtf8(resolved);
        const std::string displayPath =
            WorkspaceRelativePath(fs::path(path::PathFromUtf8(workspaceRoot)), resolved);
        LiveAgentApplyResult applied;
        std::string hostError;
        if (!RunHostTask(
                [&](std::string* error) {
                    if (!host->applyEdits(pathUtf8, edits, expectedRevision, &applied, error)) {
                        return false;
                    }
                    host->showStatusHint(std::string("外部 Agent 已编辑 ") +
                                         (displayPath.empty() ? pathUtf8 : displayPath));
                    return true;
                },
                &hostError)) {
            return HostFailure(id, hostError, "cannot apply the edits");
        }
        Json result = Json::object();
        result["path"] = pathUtf8;
        result["newRevision"] = applied.newRevision;
        result["dirty"] = applied.dirty;
        return MakeResult(id, result);
    }

    Json HandleEditorSave(const JsonRpcId& id, const Json& params) {
        fs::path resolved;
        std::string pathError;
        const int resolveCode = ResolvePathParam(params, &resolved, &pathError);
        if (resolveCode != 0) return MakeError(id, resolveCode, pathError);
        const std::string pathUtf8 = path::PathToUtf8(resolved);
        std::string hostError;
        if (!RunHostTask([&](std::string* error) { return host->saveFile(pathUtf8, error); },
                         &hostError)) {
            return HostFailure(id, hostError, "cannot save the file");
        }
        Json result = Json::object();
        result["path"] = pathUtf8;
        result["saved"] = true;
        result["dirty"] = false;
        return MakeResult(id, result);
    }

    Json HandleEditorClose(const JsonRpcId& id, const Json& params) {
        fs::path resolved;
        std::string pathError;
        const int resolveCode = ResolvePathParam(params, &resolved, &pathError);
        if (resolveCode != 0) return MakeError(id, resolveCode, pathError);
        const bool force = GetBoolParam(params, "force", false);
        const std::string pathUtf8 = path::PathToUtf8(resolved);
        std::string hostError;
        if (!RunHostTask(
                [&](std::string* error) { return host->closeFile(pathUtf8, force, error); },
                &hostError)) {
            return HostFailure(id, hostError, "cannot close the file");
        }
        Json result = Json::object();
        result["path"] = pathUtf8;
        result["closed"] = true;
        return MakeResult(id, result);
    }

    Json HandleFsReadTextFile(const JsonRpcId& id, const Json& params) {
        fs::path resolved;
        std::string pathError;
        const int resolveCode = ResolvePathParam(params, &resolved, &pathError);
        if (resolveCode != 0) return MakeError(id, resolveCode, pathError);
        if (HasNonIntegerParam(params, "line") || HasNonIntegerParam(params, "limit")) {
            return MakeError(id, kInvalidParams, "line/limit must be integers");
        }
        const std::string pathUtf8 = path::PathToUtf8(resolved);
        std::optional<std::pair<std::string, std::int64_t>> content;
        std::string hostError;
        if (!RunHostTask(
                [&](std::string* error) {
                    content = host->readFile(pathUtf8, error);
                    return content.has_value();
                },
                &hostError)) {
            return HostFailure(id, hostError, "cannot read the file");
        }
        std::int64_t line = 0;
        std::int64_t limit = 0;
        GetInt64Param(params, "line", &line);
        GetInt64Param(params, "limit", &limit);
        const bool windowed = params.contains("line") || params.contains("limit");
        std::string text =
            windowed ? ApplyLineWindow(content->first, line, limit) : content->first;
        Json result = Json::object();
        result["content"] = std::move(text);
        result["revision"] = content->second;
        result["path"] = pathUtf8;
        return MakeResult(id, result);
    }

    Json HandleFsWriteTextFile(const JsonRpcId& id, const Json& params) {
        fs::path resolved;
        std::string pathError;
        const int resolveCode = ResolvePathParam(params, &resolved, &pathError);
        if (resolveCode != 0) return MakeError(id, resolveCode, pathError);
        std::string content;
        if (!GetStringParam(params, "content", &content)) {
            return MakeError(id, kInvalidParams,
                             "fs/write_text_file requires a string `content`");
        }
        if (content.size() > limits::kAcpMaxFileBytes) {
            return MakeError(id, kLimitExceeded,
                             "the content exceeds the 8 MiB transfer limit");
        }
        const std::string pathUtf8 = path::PathToUtf8(resolved);
        const std::string displayPath =
            WorkspaceRelativePath(fs::path(path::PathFromUtf8(workspaceRoot)), resolved);
        // Whole-document replacement in ONE undo transaction: the live buffer
        // wins over the disk copy, so an external write can never be silently
        // overwritten by a stale in-memory buffer (or vice versa).
        std::vector<LiveAgentEdit> edits;
        LiveAgentEdit edit;
        edit.startLine = 0;
        edit.startColumn = 0;
        edit.endLine = kLiveAgentEndOfDocument;
        edit.endColumn = 0;
        edit.newText = std::move(content);
        edits.push_back(std::move(edit));
        LiveAgentApplyResult applied;
        std::string hostError;
        if (!RunHostTask(
                [&](std::string* error) {
                    if (!host->applyEdits(pathUtf8, edits, -1, &applied, error)) return false;
                    host->showStatusHint(std::string("外部 Agent 已写入 ") +
                                         (displayPath.empty() ? pathUtf8 : displayPath));
                    return true;
                },
                &hostError)) {
            return HostFailure(id, hostError, "cannot write the file");
        }
        Json result = Json::object();
        result["path"] = pathUtf8;
        result["revision"] = applied.newRevision;
        result["dirty"] = applied.dirty;
        return MakeResult(id, result);
    }

    // ---- dispatch --------------------------------------------------------

    Json DispatchRequest(LiveAgentConnectionState* state, const JsonRpcMessage& message) {
        const JsonRpcId& id = message.id;
        const std::string& method = message.method;
        const Json& params = message.params;
        if (method == "initialize") {
            return HandleInitialize(id, params, state == nullptr ? nullptr : &state->initialized);
        }
        // -32001 gate: every business method needs a successful token handshake.
        if (state == nullptr || !state->initialized) {
            return MakeError(id, kWorkspaceViolation,
                             "initialize must complete before " +
                                 SanitizeForError(method.substr(0, kMaxMethodNameEcho)));
        }
        if (method == "ide/status") return HandleStatus(id);
        if (method == "editor/open") return HandleEditorOpen(id, params);
        if (method == "editor/read") return HandleEditorRead(id, params);
        if (method == "editor/applyEdits") return HandleEditorApplyEdits(id, params);
        if (method == "editor/save") return HandleEditorSave(id, params);
        if (method == "editor/close") return HandleEditorClose(id, params);
        if (method == "fs/read_text_file") return HandleFsReadTextFile(id, params);
        if (method == "fs/write_text_file") return HandleFsWriteTextFile(id, params);
        return MakeError(id, kMethodNotFound,
                         "method not supported by the live-agent bridge: " +
                             SanitizeForError(method.substr(0, kMaxMethodNameEcho)));
    }

    // Parses one NDJSON line and produces at most one reply frame.
    void HandleFrame(LiveAgentConnectionState* state, const std::string& line,
                     std::string* outFrame) {
        if (outFrame == nullptr) return;
        std::string parseError;
        const std::optional<JsonRpcMessage> parsed = parseLine(line, &parseError);
        if (!parsed.has_value()) {
            int code = kParseError;
            std::string text = parseError;
            if (text.find("neither method") != std::string::npos) {
                code = kInvalidRequest;
            }
            if (text.empty()) text = "malformed JSON-RPC frame";
            *outFrame = encodeFrame(MakeError(JsonRpcId{}, code, SanitizeForError(text)));
            return;
        }
        if (parsed->kind != MessageKind::Request) return;  // notifications/responses ignored
        const Json response = DispatchRequest(state, *parsed);
        if (!response.is_null()) *outFrame = encodeFrame(response);
    }

    // ---- pipe workers ----------------------------------------------------

    void ConnectionWorker(HANDLE pipe, const std::shared_ptr<std::atomic<bool>>& doneFlag) {
        HANDLE event = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (pipe == nullptr || pipe == INVALID_HANDLE_VALUE || event == nullptr) {
            if (event != nullptr) ::CloseHandle(event);
            CloseConnectionPipe(pipe);
            if (doneFlag) doneFlag->store(true);
            return;
        }
        std::vector<char> chunk(kPipeBufferBytes);
        NdjsonFramer framer(limits::kAcpMaxLineBytes);
        std::vector<std::string> lines;
        LiveAgentConnectionState state;
        bool stopped = false;
        while (!stopping.load()) {
            DWORD readBytes = 0;
            if (!OverlappedRead(pipe, event, stopEvent, chunk.data(),
                                static_cast<DWORD>(chunk.size()), &readBytes, &stopped)) {
                break;
            }
            if (readBytes == 0) break;
            lines.clear();
            std::string frameError;
            const bool framerOk =
                framer.feed(std::string_view(chunk.data(), readBytes), &lines, &frameError);
            for (const std::string& line : lines) {
                std::string outFrame;
                HandleFrame(&state, line, &outFrame);
                if (outFrame.empty()) continue;
                if (outFrame.size() > limits::kAcpMaxLineBytes) {
                    outFrame = encodeFrame(MakeError(
                        JsonRpcId{}, kLimitExceeded,
                        "the response exceeds the 4 MiB NDJSON frame limit"));
                }
                if (!OverlappedWriteAll(pipe, event, stopEvent, outFrame.data(),
                                        outFrame.size(), &stopped)) {
                    stopped = true;
                    break;
                }
            }
            if (stopped) break;
            if (!framerOk) {
                const std::string reason =
                    frameError.empty() ? "the NDJSON frame exceeds the 4 MiB limit" : frameError;
                const std::string outFrame = encodeFrame(MakeError(
                    JsonRpcId{}, kLimitExceeded, SanitizeForError(reason)));
                if (!OverlappedWriteAll(pipe, event, stopEvent, outFrame.data(),
                                        outFrame.size(), &stopped)) {
                    break;
                }
            }
        }
        ::CloseHandle(event);
        CloseConnectionPipe(pipe);
        if (doneFlag) doneFlag->store(true);
    }

    void AcceptLoop() {
        PSECURITY_DESCRIPTOR descriptor = MakeOwnerOnlyDescriptor();
        if (descriptor == nullptr) {
            SetPipeFailure("cannot create the owner-only pipe security descriptor");
            return;
        }
        SECURITY_ATTRIBUTES attributes{};
        attributes.nLength = sizeof(attributes);
        attributes.bInheritHandle = FALSE;
        attributes.lpSecurityDescriptor = descriptor;
        const std::size_t configured =
            std::clamp<std::size_t>(options.maxConnections, 1, kLiveAgentMaxConnections);
        const DWORD maxInstances = static_cast<DWORD>(configured);
        int createFailures = 0;
        while (!stopping.load()) {
            // Reap workers that already finished (bounded thread bookkeeping).
            for (auto it = slots.begin(); it != slots.end();) {
                if (it->done != nullptr && it->done->load()) {
                    if (it->thread.joinable()) it->thread.join();
                    it = slots.erase(it);
                } else {
                    ++it;
                }
            }
            if (slots.size() >= configured) {
                ::Sleep(15);
                continue;
            }
            HANDLE pipe = ::CreateNamedPipeW(
                pipeNameWide.c_str(), PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED,
                PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
                maxInstances, static_cast<DWORD>(kPipeBufferBytes),
                static_cast<DWORD>(kPipeBufferBytes), 0, &attributes);
            if (pipe == nullptr || pipe == INVALID_HANDLE_VALUE) {
                if (stopping.load()) break;
                const DWORD error = ::GetLastError();
                ++createFailures;
                if (error == ERROR_ACCESS_DENIED || createFailures >= 40) {
                    SetPipeFailure("cannot create the live-agent named pipe (error " +
                                   std::to_string(error) + ")");
                    break;
                }
                ::Sleep(50);
                continue;
            }
            createFailures = 0;
            {
                std::lock_guard<std::mutex> lock(activePipeMutex);
                activePipes.insert(pipe);
            }
            if (!pipeReady.load()) {
                pipeReady.store(true);
                if (readyEvent != nullptr) ::SetEvent(readyEvent);
            }
            HANDLE event = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
            if (event == nullptr) {
                CloseConnectionPipe(pipe);
                continue;
            }
            OVERLAPPED overlapped{};
            overlapped.hEvent = event;
            const BOOL connected = ::ConnectNamedPipe(pipe, &overlapped);
            const DWORD connectError = connected != FALSE ? ERROR_SUCCESS : ::GetLastError();
            bool accepted = connected != FALSE || connectError == ERROR_PIPE_CONNECTED;
            if (!accepted && connectError == ERROR_IO_PENDING) {
                HANDLE waits[2] = {event, stopEvent};
                const DWORD wait = ::WaitForMultipleObjects(2, waits, FALSE, INFINITE);
                if (wait == WAIT_OBJECT_0) {
                    DWORD transferred = 0;
                    accepted = ::GetOverlappedResult(pipe, &overlapped, &transferred, FALSE) != FALSE;
                } else if (wait == WAIT_OBJECT_0 + 1) {
                    ::CancelIoEx(pipe, &overlapped);
                    DWORD ignored = 0;
                    (void)::GetOverlappedResult(pipe, &overlapped, &ignored, FALSE);
                }
            }
            ::CloseHandle(event);
            if (!accepted || stopping.load()) {
                CloseConnectionPipe(pipe);
                continue;
            }
            auto doneFlag = std::make_shared<std::atomic<bool>>(false);
            slots.emplace_back();
            slots.back().done = doneFlag;
            slots.back().thread =
                std::thread([this, pipe, doneFlag]() { ConnectionWorker(pipe, doneFlag); });
        }
        // Join any remaining worker on the normal path (Stop joins the rest).
        for (auto& slot : slots) {
            if (slot.thread.joinable()) slot.thread.join();
        }
        slots.clear();
        ::LocalFree(descriptor);
    }

    // Removes our own manifest and (only when it still points at us) the
    // latest-pointer live-agent.json. Files owned by a live sibling instance are
    // never touched.
    void RemoveOwnManifests() {
        std::error_code ec;
        if (!manifestPath.empty()) {
            std::filesystem::remove(manifestPath, ec);
            manifestPath.clear();
        }
        if (!latestPath.empty()) {
            std::string readError;
            const std::optional<LiveAgentManifest> latest =
                LiveAgentBridge::ReadManifestFile(latestPath, &readError);
            if (latest.has_value() && latest->pid == pid) {
                std::filesystem::remove(latestPath, ec);
            }
            latestPath.clear();
        }
    }
};

// ---------------------------------------------------------------- public API

LiveAgentBridge::LiveAgentBridge(LiveAgentHost& host, LiveAgentBridgeOptions options)
    : impl_(std::make_unique<Impl>()) {
    impl_->host = &host;
    impl_->options = std::move(options);
    impl_->pid = static_cast<std::uint32_t>(::GetCurrentProcessId());
}

LiveAgentBridge::~LiveAgentBridge() { Stop(); }

const LiveAgentBridgeOptions& LiveAgentBridge::options() const { return impl_->options; }

bool LiveAgentBridge::IsRunning() const { return impl_->running.load(); }

std::string LiveAgentBridge::PipeName() const { return impl_->running.load() ? impl_->pipeNameUtf8 : std::string(); }

std::string LiveAgentBridge::SessionToken() const { return impl_->token; }

std::string LiveAgentBridge::SessionTokenPrefix(std::size_t chars) const {
    const std::string& token = impl_->token;
    return token.substr(0, std::min(chars, token.size()));
}

std::optional<LiveAgentConnectionStatus> LiveAgentBridge::CurrentStatus() {
    std::lock_guard<std::mutex> lock(StatusMutex());
    return StatusSlot();
}

bool LiveAgentBridge::Start(std::string* error) {
    if (error != nullptr) error->clear();
    Impl& impl = *impl_;
    if (impl.running.load()) return true;
    if (impl.host == nullptr) {
        if (error != nullptr) *error = "the live-agent host is not configured";
        return false;
    }
    const auto failWith = [&](std::string message) {
        Stop();
        if (error != nullptr) *error = std::move(message);
        return false;
    };
    if (impl.options.manifestDirectory.empty()) {
        if (error != nullptr) *error = "the live-agent manifest directory is not configured";
        return false;
    }
    // ---- trusted workspace ------------------------------------------------
    std::string workspace = impl.options.workspaceRoot;
    if (workspace.empty()) workspace = impl.host->workspaceRoot();
    if (workspace.empty()) {
        if (error != nullptr) *error = "no trusted workspace is open";
        return false;
    }
    workspace = path::PathToUtf8(path::PathFromUtf8(workspace));
    const std::string canonical = path::CanonicalExisting(workspace);
    if (canonical.empty()) {
        if (error != nullptr) *error = "the workspace root does not exist";
        return false;
    }
    workspace = canonical;
    if (IsUncPath(workspace)) {
        if (error != nullptr) *error = "network (UNC) workspaces are not supported";
        return false;
    }
    const std::shared_ptr<const ToolchainTrustPolicy> policy = impl.host->trustPolicy();
    if (policy != nullptr) {
        for (const fs::path& blocked : policy->context().extraBlockedRoots) {
            const std::string blockedUtf8 = path::PathToUtf8(blocked);
            if (!blockedUtf8.empty() && path::IsUnder(workspace, blockedUtf8)) {
                if (error != nullptr) {
                    *error = "the workspace is on a blocked (removable/network) location";
                }
                return false;
            }
        }
    }
    // ---- CSPRNG session token --------------------------------------------
    std::string tokenError;
    const std::string token = GenerateSessionToken(&tokenError);
    if (token.size() != kLiveAgentTokenHexChars) {
        if (error != nullptr) {
            *error = "cannot generate the session token" +
                     (tokenError.empty() ? std::string() : (": " + tokenError));
        }
        return false;
    }
    // ---- pipe name --------------------------------------------------------
    std::string pipeName;
    if (!impl.options.pipeName.empty()) {
        pipeName = impl.options.pipeName;
        if (pipeName.compare(0, 9, "\\\\.\\pipe\\") != 0) pipeName = "\\\\.\\pipe\\" + pipeName;
    } else {
        pipeName = "\\\\.\\pipe\\" + WideToUtf8(kDefaultPipeStem) + std::to_string(impl.pid);
    }
    // ---- events -----------------------------------------------------------
    impl.stopEvent = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    impl.readyEvent = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    impl.failedEvent = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (impl.stopEvent == nullptr || impl.readyEvent == nullptr || impl.failedEvent == nullptr) {
        return failWith("cannot create the live-agent bridge events");
    }
    impl.stopping.store(false);
    impl.pipeReady.store(false);
    impl.pipeFailed.store(false);
    impl.pipeFailureReason.clear();
    impl.token = token;
    impl.pipeNameUtf8 = pipeName;
    impl.pipeNameWide = Utf8ToWide(pipeName);
    impl.workspaceRoot = workspace;
    impl.startedAt = UtcNowIso8601();
    impl.manifestPath = impl.options.manifestDirectory / ("live-agent-" +
                                                          std::to_string(impl.pid) + ".json");
    impl.latestPath = impl.options.manifestDirectory / "live-agent.json";
    impl.acceptThread = std::thread([&impl]() { impl.AcceptLoop(); });
    HANDLE waits[2] = {impl.readyEvent, impl.failedEvent};
    const DWORD wait = ::WaitForMultipleObjects(2, waits, FALSE, kStartReadyTimeoutMs);
    if (wait != WAIT_OBJECT_0) {
        std::string reason = impl.pipeFailureReason;
        if (reason.empty()) reason = "the named pipe server did not become ready in time";
        return failWith(reason);
    }
    // ---- atomic discovery manifests --------------------------------------
    EnsureOwnerOnlyDirectory(impl.options.manifestDirectory);
    (void)LiveAgentBridge::CleanupDeadManifests(impl.options.manifestDirectory);
    LiveAgentManifest manifest;
    manifest.pid = impl.pid;
    manifest.pipeName = impl.pipeNameUtf8;
    manifest.token = impl.token;
    manifest.workspaceRoot = impl.workspaceRoot;
    manifest.protocolVersion = kLiveAgentProtocolVersion;
    manifest.capabilities = {"liveEditorOps", "supportsBackgroundEdit",
                             "expectedRevisionGuard", "singleStepUndo"};
    manifest.startedAt = impl.startedAt;
    const Json manifestJson = ManifestToJson(manifest);
    std::string manifestError;
    if (!WriteManifestAtomically(impl.manifestPath, manifestJson, &manifestError)) {
        return failWith("cannot write live-agent-" + std::to_string(impl.pid) +
                        ".json: " + manifestError);
    }
    if (!WriteManifestAtomically(impl.latestPath, manifestJson, &manifestError)) {
        return failWith("cannot write live-agent.json: " + manifestError);
    }
    impl.running.store(true);
    LiveAgentConnectionStatus status;
    status.running = true;
    status.pid = impl.pid;
    status.pipeName = impl.pipeNameUtf8;
    status.tokenPrefix = impl.token.substr(0, 8);
    status.workspaceRoot = impl.workspaceRoot;
    status.startedAt = impl.startedAt;
    PublishStatus(status);
    return true;
}

void LiveAgentBridge::Stop() {
    Impl& impl = *impl_;
    impl.stopping.store(true);
    if (impl.stopEvent != nullptr) ::SetEvent(impl.stopEvent);
    if (impl.acceptThread.joinable()) impl.acceptThread.join();
    {
        std::lock_guard<std::mutex> lock(impl.activePipeMutex);
        for (HANDLE pipe : impl.activePipes) ::CancelIoEx(pipe, nullptr);
    }
    for (auto& slot : impl.slots) {
        if (slot.thread.joinable()) slot.thread.join();
    }
    impl.slots.clear();
    {
        std::lock_guard<std::mutex> lock(impl.activePipeMutex);
        for (HANDLE pipe : impl.activePipes) {
            if (pipe != nullptr && pipe != INVALID_HANDLE_VALUE) ::CloseHandle(pipe);
        }
        impl.activePipes.clear();
    }
    impl.running.store(false);
    impl.RemoveOwnManifests();
    ClearStatus(impl.pid, impl.pipeNameUtf8);
    if (impl.stopEvent != nullptr) {
        ::CloseHandle(impl.stopEvent);
        impl.stopEvent = nullptr;
    }
    if (impl.readyEvent != nullptr) {
        ::CloseHandle(impl.readyEvent);
        impl.readyEvent = nullptr;
    }
    if (impl.failedEvent != nullptr) {
        ::CloseHandle(impl.failedEvent);
        impl.failedEvent = nullptr;
    }
    impl.token.clear();
    impl.pipeNameUtf8.clear();
    impl.pipeNameWide.clear();
    impl.workspaceRoot.clear();
    impl.startedAt.clear();
    impl.pipeReady.store(false);
    impl.pipeFailed.store(false);
    impl.pipeFailureReason.clear();
    impl.stopping.store(false);
}

// ---------------------------------------------------------------- pure helpers

std::string LiveAgentBridge::GenerateSessionToken(std::string* error) {
    if (error != nullptr) error->clear();
    unsigned char raw[kLiveAgentTokenBytes]{};
    const NTSTATUS status = ::BCryptGenRandom(nullptr, raw, static_cast<ULONG>(sizeof(raw)),
                                              BCRYPT_USE_SYSTEM_PREFERRED_RNG);
    if (status != 0) {
        if (error != nullptr) {
            *error = "BCryptGenRandom failed (status " + std::to_string(static_cast<long>(status)) +
                     ")";
        }
        return {};
    }
    static constexpr char kHexDigits[] = "0123456789abcdef";
    std::string token(kLiveAgentTokenHexChars, '0');
    for (std::size_t index = 0; index < kLiveAgentTokenBytes; ++index) {
        token[index * 2] = kHexDigits[raw[index] >> 4];
        token[index * 2 + 1] = kHexDigits[raw[index] & 0x0F];
    }
    return token;
}

std::string LiveAgentBridge::UtcNowIso8601() {
    const std::time_t now = std::time(nullptr);
    std::tm utc{};
    if (::gmtime_s(&utc, &now) != 0) return {};
    char buffer[32]{};
    if (::strftime(buffer, sizeof(buffer), "%Y-%m-%dT%H:%M:%SZ", &utc) == 0) return {};
    return buffer;
}

Json LiveAgentBridge::ManifestToJson(const LiveAgentManifest& manifest) {
    Json json = Json::object();
    json["protocolVersion"] = manifest.protocolVersion;
    json["pid"] = manifest.pid;
    json["pipeName"] = manifest.pipeName;
    json["token"] = manifest.token;
    json["workspaceRoot"] = manifest.workspaceRoot;
    json["capabilities"] = manifest.capabilities;
    json["startedAt"] = manifest.startedAt;
    return json;
}

std::optional<LiveAgentManifest> LiveAgentBridge::ManifestFromJson(const Json& json,
                                                                   std::string* error) {
    if (error != nullptr) error->clear();
    if (!json.is_object()) {
        if (error != nullptr) *error = "manifest is not a JSON object";
        return std::nullopt;
    }
    LiveAgentManifest manifest;
    const auto pidIt = json.find("pid");
    if (pidIt == json.end() || !pidIt->is_number_integer()) {
        if (error != nullptr) *error = "manifest.pid is missing or not an integer";
        return std::nullopt;
    }
    const long long pid = pidIt->get<long long>();
    if (pid <= 0 || pid > 0x7FFFFFFF) {
        if (error != nullptr) *error = "manifest.pid is outside the valid range";
        return std::nullopt;
    }
    manifest.pid = static_cast<std::uint32_t>(pid);
    if (!GetStringParam(json, "pipeName", &manifest.pipeName) || manifest.pipeName.empty()) {
        if (error != nullptr) *error = "manifest.pipeName is missing or empty";
        return std::nullopt;
    }
    if (!GetStringParam(json, "token", &manifest.token) || manifest.token.empty()) {
        if (error != nullptr) *error = "manifest.token is missing or empty";
        return std::nullopt;
    }
    GetStringParam(json, "workspaceRoot", &manifest.workspaceRoot);
    GetStringParam(json, "startedAt", &manifest.startedAt);
    if (const auto versionIt = json.find("protocolVersion");
        versionIt != json.end() && versionIt->is_number_integer()) {
        manifest.protocolVersion = versionIt->get<int>();
    }
    if (const auto capabilitiesIt = json.find("capabilities");
        capabilitiesIt != json.end() && capabilitiesIt->is_array()) {
        for (const Json& entry : *capabilitiesIt) {
            if (entry.is_string()) manifest.capabilities.push_back(entry.get<std::string>());
        }
    }
    return manifest;
}

bool LiveAgentBridge::WriteManifestAtomically(const fs::path& target, const Json& json,
                                              std::string* error) {
    if (error != nullptr) error->clear();
    const fs::path directory =
        target.has_parent_path() ? target.parent_path() : fs::path(L".");
    EnsureOwnerOnlyDirectory(directory);
    std::error_code ec;
    if (!fs::is_directory(directory, ec) || ec) {
        if (error != nullptr) *error = "the manifest directory is not available";
        return false;
    }
    static std::atomic<unsigned long> counter{0};
    wchar_t tempName[96]{};
    ::swprintf_s(tempName, L".live-agent-%lu-%lu.tmp",
                 static_cast<unsigned long>(::GetCurrentProcessId()),
                 counter.fetch_add(1) + 1);
    const fs::path tempPath = directory / tempName;
    const std::string bytes = json.dump(2) + "\n";
    PSECURITY_DESCRIPTOR descriptor = MakeOwnerOnlyDescriptor();
    SECURITY_ATTRIBUTES attributes{};
    attributes.nLength = sizeof(attributes);
    attributes.bInheritHandle = FALSE;
    attributes.lpSecurityDescriptor = descriptor;
    HANDLE file = ::CreateFileW(tempPath.c_str(), GENERIC_WRITE, 0,
                                descriptor != nullptr ? &attributes : nullptr, CREATE_ALWAYS,
                                FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH, nullptr);
    if (file == nullptr || file == INVALID_HANDLE_VALUE) {
        if (descriptor != nullptr) ::LocalFree(descriptor);
        if (error != nullptr) *error = "the manifest temp file cannot be created";
        return false;
    }
    DWORD written = 0;
    const BOOL wrote =
        ::WriteFile(file, bytes.data(), static_cast<DWORD>(bytes.size()), &written, nullptr);
    (void)::FlushFileBuffers(file);
    ::CloseHandle(file);
    if (descriptor != nullptr) ::LocalFree(descriptor);
    if (wrote == FALSE || written != bytes.size()) {
        (void)::DeleteFileW(tempPath.c_str());
        if (error != nullptr) *error = "the manifest cannot be written";
        return false;
    }
    if (::MoveFileExW(tempPath.c_str(), target.c_str(),
                      MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) == FALSE) {
        (void)::DeleteFileW(tempPath.c_str());
        if (error != nullptr) *error = "the manifest cannot be replaced atomically";
        return false;
    }
    return true;
}

std::optional<LiveAgentManifest> LiveAgentBridge::ReadManifestFile(const fs::path& pathValue,
                                                                   std::string* error) {
    if (error != nullptr) error->clear();
    std::string text;
    if (!ReadFileBounded(pathValue, &text, error)) return std::nullopt;
    Json parsed;
    try {
        parsed = Json::parse(text);
    } catch (const std::exception&) {
        if (error != nullptr) *error = "manifest is not valid JSON";
        return std::nullopt;
    }
    return ManifestFromJson(parsed, error);
}

bool LiveAgentBridge::IsProcessAlive(std::uint32_t pid) {
    if (pid == 0) return false;
    HANDLE process = ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE,
                                   static_cast<DWORD>(pid));
    if (process == nullptr || process == INVALID_HANDLE_VALUE) {
        // Access denied on a live process is the common case for system PIDs;
        // treat it conservatively as alive so we never delete a live manifest.
        return ::GetLastError() == ERROR_ACCESS_DENIED;
    }
    DWORD exitCode = 0;
    const BOOL ok = ::GetExitCodeProcess(process, &exitCode);
    ::CloseHandle(process);
    return ok != FALSE && exitCode == STILL_ACTIVE;
}

std::size_t LiveAgentBridge::CleanupDeadManifests(const fs::path& directory) {
    std::size_t removed = 0;
    std::error_code ec;
    if (!fs::is_directory(directory, ec) || ec) return 0;
    // Collect first, delete afterwards: mutating the directory while an iterator
    // is live is not portable (the build tree is also walked by other tools).
    std::vector<fs::path> stale;
    for (fs::directory_iterator it(directory, ec), end; !ec && it != end; it.increment(ec)) {
        const fs::path file = it->path();
        const std::string name = path::PathToUtf8(file.filename());
        if (name == "live-agent.json") {
            std::string readError;
            const std::optional<LiveAgentManifest> latest =
                LiveAgentBridge::ReadManifestFile(file, &readError);
            if (!latest.has_value() || !IsProcessAlive(latest->pid)) stale.push_back(file);
            continue;
        }
        constexpr std::string_view kPrefix = "live-agent-";
        constexpr std::string_view kSuffix = ".json";
        if (name.size() <= kPrefix.size() + kSuffix.size() ||
            name.compare(0, kPrefix.size(), kPrefix) != 0 ||
            name.compare(name.size() - kSuffix.size(), kSuffix.size(), kSuffix) != 0) {
            continue;
        }
        const std::string pidText =
            name.substr(kPrefix.size(), name.size() - kPrefix.size() - kSuffix.size());
        std::uint32_t filePid = 0;
        bool validPid = !pidText.empty();
        for (const char ch : pidText) {
            if (ch < '0' || ch > '9') {
                validPid = false;
                break;
            }
            filePid = filePid * 10 + static_cast<std::uint32_t>(ch - '0');
        }
        std::string readError;
        const std::optional<LiveAgentManifest> manifest =
            LiveAgentBridge::ReadManifestFile(file, &readError);
        const std::uint32_t candidate = manifest.has_value() ? manifest->pid : filePid;
        if (!validPid || candidate == 0 || !IsProcessAlive(candidate)) stale.push_back(file);
    }
    for (const fs::path& file : stale) {
        std::error_code removeError;
        if (fs::remove(file, removeError)) ++removed;
    }
    return removed;
}

std::string LiveAgentBridge::SliceLines(std::string_view text, std::int64_t startLine,
                                        std::int64_t endLine) {
    if (text.empty()) return {};
    std::vector<std::size_t> offsets;
    offsets.push_back(0);
    for (std::size_t index = 0; index < text.size(); ++index) {
        if (text[index] == '\n' && index + 1 < text.size()) offsets.push_back(index + 1);
    }
    const std::int64_t lineCount = static_cast<std::int64_t>(offsets.size());
    if (startLine < 0) startLine = 0;
    if (endLine < 0 || endLine >= lineCount) endLine = lineCount - 1;
    if (startLine > endLine || startLine >= lineCount) return {};
    const std::size_t startOffset = offsets[static_cast<std::size_t>(startLine)];
    const std::size_t endOffset = endLine + 1 < lineCount
                                      ? offsets[static_cast<std::size_t>(endLine + 1)]
                                      : text.size();
    if (startOffset >= text.size() || endOffset <= startOffset) return {};
    return std::string(text.substr(startOffset, endOffset - startOffset));
}

bool LiveAgentBridge::IsRevisionConflictError(std::string_view error) {
    return StartsWithIgnoreCase(error, kRevisionConflictPrefix);
}

}  // namespace npide::acp
