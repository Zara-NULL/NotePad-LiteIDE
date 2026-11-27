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
#include <aclapi.h>
#include <sddl.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <charconv>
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

// v1.4.4 (LIVE-R13-07 / SR-34 / RAC-103): owner-only *protected* DACL
// "D:P(A;;GA;;;OW)" grants generic-all to the object owner (the current
// logged-on user) and nobody else; the `P` protection bit stops every parent
// directory ACE from being inherited into the pipe/manifest/run directory.
// Same hardened model as app/SingleInstance.cpp (NP-09 / VULN-01).
constexpr wchar_t kOwnerOnlySddl[] = L"D:P(A;;GA;;;OW)";
constexpr wchar_t kPipePrefix[] = L"\\\\.\\pipe\\";
constexpr wchar_t kDefaultPipeStem[] = L"NotePadLiteIDE-Agent-v1-";
constexpr std::size_t kPipeBufferBytes = 64u * 1024u;
constexpr std::size_t kManifestReadLimit = 256u * 1024u;
constexpr std::size_t kMaxEditsPerBatch = 10'000;
constexpr std::size_t kMaxMethodNameEcho = 128;
constexpr DWORD kStartReadyTimeoutMs = 5'000;

// Re-exported bounds (security/Limits.hpp is the single source of truth for the
// production limits; these two stay separate so a request-frame regression can
// never silently widen the response cap).
static_assert(kLiveAgentMaxRequestFrameBytes == limits::kAcpMaxLineBytes,
              "the request-frame cap must match security/Limits.hpp kAcpMaxLineBytes");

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

// v1.4.4 (LIVE-R13-11 / SR-35 / RAC-104): constant-time comparison over the
// *full width* of the length difference. The old code stored the size_t length
// XOR in an `unsigned char`, so two lengths whose XOR low byte was 0 (e.g. 64 vs
// 320 bytes = 256 apart) collapsed to "equal" and a token with 256 trailing NULs
// was accepted. The accumulator is a size_t and every byte is folded in.
bool ConstantTimeEquals(std::string_view left, std::string_view right) {
    std::size_t difference = left.size() ^ right.size();
    const std::size_t length = std::max(left.size(), right.size());
    for (std::size_t index = 0; index < length; ++index) {
        const unsigned char a = index < left.size() ? static_cast<unsigned char>(left[index]) : 0;
        const unsigned char b = index < right.size() ? static_cast<unsigned char>(right[index]) : 0;
        difference |= static_cast<std::size_t>(a ^ b);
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

// Applies the protected owner-only DACL to an existing file/directory. Returns
// false when the security descriptor cannot be built or the ACL cannot be written
// - callers MUST fail closed instead of passing a nullptr SECURITY_ATTRIBUTES
// (that was the LIVE-R13-07 Fail-Open that exposed the plaintext session token).
bool ApplyOwnerOnlyAcl(const fs::path& path) {
    if (path.empty()) return false;
    PSECURITY_DESCRIPTOR descriptor = MakeOwnerOnlyDescriptor();
    if (descriptor == nullptr) return false;
    BOOL daclPresent = FALSE;
    BOOL daclDefaulted = FALSE;
    PACL dacl = nullptr;
    bool ok = ::GetSecurityDescriptorDacl(descriptor, &daclPresent, &dacl, &daclDefaulted) != FALSE &&
              daclPresent != FALSE && dacl != nullptr;
    if (ok) {
        const DWORD status = ::SetNamedSecurityInfoW(
            const_cast<LPWSTR>(path.c_str()), SE_FILE_OBJECT,
            DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION, nullptr, nullptr,
            dacl, nullptr);
        ok = status == ERROR_SUCCESS;
    }
    ::LocalFree(descriptor);
    return ok;
}

// Creates (or repairs) the manifest directory so it is protected owner-only.
// v1.4.4 (LIVE-R13-07): returns false instead of Fail-Opening with a nullptr
// DACL; a pre-existing world-readable `run/` directory is repaired in place and
// a failed repair aborts Start().
bool EnsureOwnerOnlyDirectory(const fs::path& directory, std::string* error) {
    if (directory.empty()) {
        if (error != nullptr) *error = "the manifest directory is not configured";
        return false;
    }
    std::error_code ec;
    fs::create_directories(directory, ec);
    if (!fs::is_directory(directory, ec) || ec) {
        if (error != nullptr) *error = "the manifest directory cannot be created";
        return false;
    }
    if (!ApplyOwnerOnlyAcl(directory)) {
        if (error != nullptr) *error = "the manifest directory ACL cannot be secured";
        return false;
    }
    return true;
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
    //
    // v1.4.4 (LIVE-R13-04 / SR-33 / RAC-102): every posted UI lambda captures
    // ONLY (a) immutable input values by value, (b) the host pointer by value
    // and (c) a `std::shared_ptr<HostTaskState<T>>` result carrier. No lambda may
    // reference a stack local of the connection worker any more, so a timed-out
    // request (or Stop()) can return and unwind its stack frame while the GUI
    // still sits on the queued task: the late task then only touches heap state
    // that it co-owns and, if `abandoned` was set, it is dropped without calling
    // the host at all.
    struct NoHostValue {};

    template <typename T>
    struct HostTaskState {
        T value{};
        std::mutex mutex;
        std::condition_variable cv;
        std::atomic<bool> done{false};
        std::atomic<bool> ok{false};
        // Set by the waiting worker when it times out / the bridge stops, i.e.
        // before its stack frame goes away. The UI callback checks it first.
        std::atomic<bool> abandoned{false};
        std::string error;  // guarded by mutex so it is read after `done`
    };

    template <typename T>
    bool RunHostTask(const std::shared_ptr<HostTaskState<T>>& state,
                     std::function<bool(std::string*)> task, std::string* error) {
        if (state == nullptr) {
            if (error != nullptr) *error = "internal host-task state is missing";
            return false;
        }
        try {
            host->postTask([state, task]() {
                if (state->abandoned.load(std::memory_order_acquire)) {
                    // The worker already timed out or the bridge already stopped:
                    // never call the host and never touch a returned stack frame.
                    return;
                }
                std::string taskError;
                bool taskOk = false;
                try {
                    taskOk = task(&taskError);
                } catch (const std::exception& exception) {
                    taskOk = false;
                    taskError = std::string("GUI host exception: ") + exception.what();
                } catch (...) {
                    taskOk = false;
                    taskError = "GUI host exception";
                }
                {
                    std::lock_guard<std::mutex> lock(state->mutex);
                    state->error = std::move(taskError);
                }
                state->ok.store(taskOk, std::memory_order_release);
                state->done.store(true, std::memory_order_release);
                state->cv.notify_all();
            });
        } catch (...) {
            state->abandoned.store(true, std::memory_order_release);
            if (error != nullptr) *error = "cannot queue the GUI task";
            return false;
        }
        const std::uint32_t timeoutMs =
            options.requestTimeoutMs == 0 ? limits::kAcpRequestTimeoutMs : options.requestTimeoutMs;
        const auto deadline =
            std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
        // NOTE: exactly ONE lock of `state->mutex` per call. A second
        // `lock_guard` on the already-held non-recursive mutex aborts the MSVC
        // Debug CRT ("abort() has been called") - so the result is read while
        // this unique_lock is still held and the scope ends right after.
        std::unique_lock<std::mutex> lock(state->mutex);
        while (!state->done.load(std::memory_order_acquire)) {
            if (stopping.load(std::memory_order_acquire)) {
                state->abandoned.store(true, std::memory_order_release);
                if (error != nullptr) *error = "the live-agent bridge is stopping";
                return false;
            }
            state->cv.wait_for(lock, std::chrono::milliseconds(100));
            if (!state->done.load(std::memory_order_acquire) &&
                std::chrono::steady_clock::now() >= deadline) {
                state->abandoned.store(true, std::memory_order_release);
                if (error != nullptr) {
                    *error = "the GUI did not answer within " + std::to_string(timeoutMs) +
                             " ms";
                }
                return false;
            }
        }
        if (error != nullptr) *error = state->error;
        return state->ok.load(std::memory_order_acquire);
    }

    // `ide/status` returns a JSON document produced on the UI thread. The result
    // travels through the same abandoned-guarded shared state; the former
    // `[&produced]` reference capture is gone with it.
    bool RunHostJsonTask(const std::function<Json()>& task, Json* value, std::string* error) {
        struct JsonHostValue {
            Json json;
        };
        auto state = std::make_shared<HostTaskState<JsonHostValue>>();
        const bool ok = RunHostTask<JsonHostValue>(
            state,
            [state, task](std::string* taskError) {
                try {
                    state->value.json = task();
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
        if (ok && value != nullptr) *value = std::move(state->value.json);
        return ok;
    }

    // ---- error mapping ---------------------------------------------------

    Json HostFailure(const JsonRpcId& id, const std::string& error, const char* fallback) const {
        const std::string message = error.empty() ? std::string(fallback) : error;
        if (IsRevisionConflictError(message)) {
            return MakeError(id, kLiveAgentRevisionConflict, message);
        }
        // v1.4.4 (LIVE-R13-09 / host-contract coordination): the host rejects a
        // read result that cannot fit one 4 MiB NDJSON frame with
        // kPayloadTooLargeError; answer -32002 (limit exceeded) with the request
        // id instead of mapping it to a generic -32603.
        if (StartsWithIgnoreCase(message, kPayloadTooLargeError)) {
            return MakeError(id, kLimitExceeded, message);
        }
        if (StartsWithIgnoreCase(message, kUntrustedWorkspaceError) ||
            StartsWithIgnoreCase(message, kDirtyBufferError) ||
            message.find("not trusted") != std::string::npos) {
            return MakeError(id, kPermissionDenied, message);
        }
        // v1.4.5 (T1.1 / SR-36 / RAC-108): the host re-checks the workspace
        // boundary immediately before a write (anti-TOCTOU). A late junction must
        // still be answered as a workspace violation (-32001), never -32603.
        if (message.find("path escapes the workspace root") != std::string::npos ||
            message.find("path resolves outside the workspace root") != std::string::npos ||
            message.find("path cannot be resolved inside the workspace root") !=
                std::string::npos) {
            return MakeError(id, kWorkspaceViolation, message);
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
        // LIVE-R13-04: capture the host pointer by value (never `this`/`[&]`), so
        // a late UI task cannot reach a returned stack frame or the Impl object.
        if (!RunHostJsonTask([host = host]() { return host->statusJson(); }, &value, &hostError)) {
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
        struct OpenHostValue {
            std::int64_t revision = 0;
        };
        auto state = std::make_shared<HostTaskState<OpenHostValue>>();
        std::string hostError;
        if (!RunHostTask<OpenHostValue>(
                state,
                [host = host, pathUtf8, focusTab, activateWindow, state](std::string* error) {
                    return host->openFile(pathUtf8, focusTab, activateWindow,
                                          &state->value.revision, error);
                },
                &hostError)) {
            return HostFailure(id, hostError, "cannot open the file");
        }
        const std::int64_t revision = state->value.revision;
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
        struct ReadHostValue {
            std::optional<std::pair<std::string, std::int64_t>> content;
        };
        auto state = std::make_shared<HostTaskState<ReadHostValue>>();
        std::string hostError;
        if (!RunHostTask<ReadHostValue>(
                state,
                [host = host, pathUtf8, state](std::string* error) {
                    state->value.content = host->readFile(pathUtf8, error);
                    return state->value.content.has_value();
                },
                &hostError)) {
            return HostFailure(id, hostError, "cannot read the file");
        }
        std::optional<std::pair<std::string, std::int64_t>> content =
            std::move(state->value.content);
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
        struct ApplyHostValue {
            LiveAgentApplyResult applied;
        };
        auto state = std::make_shared<HostTaskState<ApplyHostValue>>();
        std::string hostError;
        // LIVE-R13-04: `edits` is moved into the lambda's value capture and the
        // result is written into the shared state - a timed-out UI task owns
        // everything it touches and the worker stack frame is irrelevant.
        // v1.4.5 (LIVE-R14-05 / BR-113 / RAC-110-⑤): no status-bar call here.
        // The host's own applyEdits() already publishes the ONE complete hint
        // ("外部 Agent 已编辑 <file>（可 Ctrl+Z 单步撤销）") through the dedicated
        // 8 s agent slot; this second hint used to overwrite it immediately.
        if (!RunHostTask<ApplyHostValue>(
                state,
                [host = host, pathUtf8, edits = std::move(edits), expectedRevision,
                 state](std::string* error) {
                    if (!host->applyEdits(pathUtf8, edits, expectedRevision,
                                          &state->value.applied, error)) {
                        return false;
                    }
                    return true;
                },
                &hostError)) {
            return HostFailure(id, hostError, "cannot apply the edits");
        }
        const LiveAgentApplyResult applied = state->value.applied;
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
        auto state = std::make_shared<HostTaskState<NoHostValue>>();
        std::string hostError;
        if (!RunHostTask<NoHostValue>(
                state,
                [host = host, pathUtf8](std::string* error) {
                    return host->saveFile(pathUtf8, error);
                },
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
        auto state = std::make_shared<HostTaskState<NoHostValue>>();
        std::string hostError;
        if (!RunHostTask<NoHostValue>(
                state,
                [host = host, pathUtf8, force](std::string* error) {
                    return host->closeFile(pathUtf8, force, error);
                },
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
        struct ReadHostValue {
            std::optional<std::pair<std::string, std::int64_t>> content;
        };
        auto state = std::make_shared<HostTaskState<ReadHostValue>>();
        std::string hostError;
        if (!RunHostTask<ReadHostValue>(
                state,
                [host = host, pathUtf8, state](std::string* error) {
                    state->value.content = host->readFile(pathUtf8, error);
                    return state->value.content.has_value();
                },
                &hostError)) {
            return HostFailure(id, hostError, "cannot read the file");
        }
        std::optional<std::pair<std::string, std::int64_t>> content =
            std::move(state->value.content);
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
        struct ApplyHostValue {
            LiveAgentApplyResult applied;
        };
        auto state = std::make_shared<HostTaskState<ApplyHostValue>>();
        std::string hostError;
        // v1.4.5 (LIVE-R14-05 / BR-113 / RAC-110-⑤): same as editor/applyEdits -
        // the host publishes the one complete Ctrl+Z hint; do not overwrite it.
        if (!RunHostTask<ApplyHostValue>(
                state,
                [host = host, pathUtf8, edits = std::move(edits),
                 state](std::string* error) {
                    return host->applyEdits(pathUtf8, edits, -1, &state->value.applied,
                                            error);
                },
                &hostError)) {
            return HostFailure(id, hostError, "cannot write the file");
        }
        const LiveAgentApplyResult applied = state->value.applied;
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

    // Parses one NDJSON line and produces at most one reply frame. `outRequestId`
    // receives the id of the originating request: the response-cap handler in
    // ConnectionWorker reuses it so an over-limit response error keeps `id`
    // (LIVE-R13-09 - it used to be emitted as `"id": null`).
    void HandleFrame(LiveAgentConnectionState* state, const std::string& line,
                     std::string* outFrame, JsonRpcId* outRequestId) {
        if (outFrame == nullptr) return;
        if (outRequestId != nullptr) *outRequestId = JsonRpcId{};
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
        if (outRequestId != nullptr) *outRequestId = parsed->id;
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
        NdjsonFramer framer(kLiveAgentMaxRequestFrameBytes);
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
                JsonRpcId requestId;
                HandleFrame(&state, line, &outFrame, &requestId);
                if (outFrame.empty()) continue;
                if (outFrame.size() > kLiveAgentMaxResponseBytes) {
                    // LIVE-R13-09: the response-cap rejection still carries the
                    // original request id, and the connection keeps serving the
                    // remaining frames of the batch.
                    outFrame = encodeFrame(MakeError(
                        requestId, kLimitExceeded,
                        "the response exceeds the 4 MiB NDJSON response limit"));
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
            // LIVE-R13-07: the *first* instance is created with
            // FILE_FLAG_FIRST_PIPE_INSTANCE, so a pre-created squatter pipe with
            // our name makes Start() fail closed (ERROR_ACCESS_DENIED) instead of
            // silently attaching our token to an attacker-owned server. Further
            // instances of our own multi-instance pipe must omit the flag.
            DWORD pipeOpenMode = PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED;
            if (!pipeReady.load()) pipeOpenMode |= FILE_FLAG_FIRST_PIPE_INSTANCE;
            HANDLE pipe = ::CreateNamedPipeW(
                pipeNameWide.c_str(), pipeOpenMode,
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

    // True when `file` is a readable manifest that belongs to THIS bridge
    // instance (same pid AND same 256-bit session token). Used before deleting
    // anything: LIVE-R13-11 closed the TOCTOU/foreign-deletion hole where
    // Stop() unconditionally deleted live-agent-<pid>.json.
    bool ManifestBelongsToThisInstance(const fs::path& file) const {
        std::string readError;
        const std::optional<LiveAgentManifest> manifest =
            LiveAgentBridge::ReadManifestFile(file, &readError);
        if (!manifest.has_value()) return false;
        return manifest->pid == pid && ConstantTimeEquals(manifest->token, token);
    }

    // Removes our own manifest and (only when it still points at us) the
    // latest-pointer live-agent.json. Files owned by a live sibling instance (or
    // tampered/copied manifests) are never touched. Idempotent: the paths are
    // cleared after the first call, so a second Stop() is a no-op.
    void RemoveOwnManifests() {
        std::error_code ec;
        if (!manifestPath.empty()) {
            if (ManifestBelongsToThisInstance(manifestPath)) {
                std::filesystem::remove(manifestPath, ec);
            }
            manifestPath.clear();
        }
        if (!latestPath.empty()) {
            if (ManifestBelongsToThisInstance(latestPath)) {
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
    // v1.4.4 (LIVE-R13-10 re-entrancy): never assign over a joinable
    // `std::thread` member - that is undefined/terminating on the debug CRT. A
    // half-finished previous attempt is fully stopped first, which makes
    // Start()/Stop() safe to call in any order.
    if (impl.acceptThread.joinable()) {
        Stop();
    }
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
    // v1.4.4 (LIVE-R13-04): capture the Impl object by pointer value - the
    // thread only runs while this object lives (Stop()/the destructor join it).
    impl.acceptThread = std::thread([implPtr = &impl]() { implPtr->AcceptLoop(); });
    HANDLE waits[2] = {impl.readyEvent, impl.failedEvent};
    const DWORD wait = ::WaitForMultipleObjects(2, waits, FALSE, kStartReadyTimeoutMs);
    if (wait != WAIT_OBJECT_0) {
        std::string reason = impl.pipeFailureReason;
        if (reason.empty()) reason = "the named pipe server did not become ready in time";
        return failWith(reason);
    }
    // ---- atomic discovery manifests --------------------------------------
    // LIVE-R13-07: the run directory must carry the protected owner-only DACL
    // (repairing a pre-existing weak one); a DACL we cannot set is a hard
    // Start() failure - there is no nullptr Fail-Open fallback any more.
    std::string directoryError;
    if (!EnsureOwnerOnlyDirectory(impl.options.manifestDirectory, &directoryError)) {
        return failWith(directoryError.empty() ? "cannot secure the manifest directory"
                                               : directoryError);
    }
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
    // v1.4.5 (LIVE-R14-05 / BR-113): wipe the session token from the heap before
    // releasing its (possibly reused) storage - clear() alone leaves the secret
    // behind in the freed allocator block. Same pattern as GenerateSessionToken.
    if (!impl.token.empty()) {
        ::SecureZeroMemory(impl.token.data(), impl.token.size());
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
    // LIVE-R13-11: the raw CSPRNG bytes must not linger on the stack.
    ::SecureZeroMemory(raw, sizeof(raw));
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
    // LIVE-R13-07: Fail-Open is forbidden. A directory whose protected
    // owner-only DACL cannot be (re)applied is a hard failure, and a missing
    // security descriptor aborts instead of creating a default-ACL file that
    // would leak the plaintext session token to other local users.
    std::string directoryError;
    if (!EnsureOwnerOnlyDirectory(directory, &directoryError)) {
        if (error != nullptr) {
            *error = directoryError.empty() ? "the manifest directory is not secure"
                                            : directoryError;
        }
        return false;
    }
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
    if (descriptor == nullptr) {
        if (error != nullptr) *error = "the owner-only manifest DACL cannot be created";
        return false;
    }
    SECURITY_ATTRIBUTES attributes{};
    attributes.nLength = sizeof(attributes);
    attributes.bInheritHandle = FALSE;
    attributes.lpSecurityDescriptor = descriptor;
    HANDLE file = ::CreateFileW(tempPath.c_str(), GENERIC_WRITE, 0, &attributes, CREATE_ALWAYS,
                                FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH, nullptr);
    ::LocalFree(descriptor);
    if (file == nullptr || file == INVALID_HANDLE_VALUE) {
        if (error != nullptr) *error = "the manifest temp file cannot be created";
        return false;
    }
    DWORD written = 0;
    const BOOL wrote =
        ::WriteFile(file, bytes.data(), static_cast<DWORD>(bytes.size()), &written, nullptr);
    (void)::FlushFileBuffers(file);
    ::CloseHandle(file);
    if (wrote == FALSE || written != bytes.size()) {
        (void)::DeleteFileW(tempPath.c_str());
        if (error != nullptr) *error = "the manifest cannot be written";
        return false;
    }
    // Verify (not assume) that the freshly created file carries the protected
    // owner-only DACL before it is published under the real name.
    if (!ApplyOwnerOnlyAcl(tempPath)) {
        (void)::DeleteFileW(tempPath.c_str());
        if (error != nullptr) *error = "the manifest file ACL cannot be secured";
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
        // v1.4.5 (LIVE-R14-05 / BR-113): parse with std::from_chars instead of a
        // hand-rolled `pid = pid * 10 + digit` loop, which silently wrapped beyond
        // UINT32_MAX (a manifest named live-agent-<2^32 + a live PID>.json used to
        // wrap onto that live PID and survive cleanup). Overflow / trailing
        // garbage / zero are rejected explicitly and the file is treated as stale.
        std::uint32_t filePid = 0;
        bool validPid = !pidText.empty();
        if (validPid) {
            const char* const begin = pidText.data();
            const char* const end = begin + pidText.size();
            const std::from_chars_result parsed = std::from_chars(begin, end, filePid);
            if (parsed.ec != std::errc() || parsed.ptr != end || filePid == 0) {
                validPid = false;
            }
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
