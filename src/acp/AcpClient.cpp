// SPDX-License-Identifier: MIT
// v1.4.0 (SR-22 / ACP-R9-01): ACP client (mode A) implementation.
#include "acp/AcpClient.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include "acp/AcpProtocol.hpp"
#include "acp/AcpWorkspace.hpp"
#include "core/Log.hpp"
#include "core/PathUtil.hpp"
#include "core/Settings.hpp"
#include "core/ThreadPool.hpp"
#include "platform/BatchShimResolver.hpp"
#include "platform/ProcessRunner.hpp"
#include "security/PathSanitizer.hpp"
#include "security/SanitizedLogger.hpp"
#include "security/ToolchainTrustPolicy.hpp"

namespace npide::acp {
namespace {

constexpr std::size_t kMaxProtocolErrors = 64;

std::string Sanitize(std::string_view text) { return SanitizedLogger::sanitize(text); }

std::optional<std::string> ReadFileBounded(const std::filesystem::path& path,
                                           std::size_t maxBytes, std::string* error) {
    std::ifstream input(path, std::ios::binary);
    if (!input.is_open()) {
        if (error != nullptr) *error = "file cannot be read";
        return std::nullopt;
    }
    std::string content;
    content.resize(maxBytes + 1);
    input.read(content.data(), static_cast<std::streamsize>(content.size()));
    const std::streamsize read = input.gcount();
    if (read < 0) {
        if (error != nullptr) *error = "file read failed";
        return std::nullopt;
    }
    content.resize(static_cast<std::size_t>(read));
    if (content.size() > maxBytes) {
        if (error != nullptr) *error = "file exceeds the ACP transfer limit";
        return std::nullopt;
    }
    return content;
}

}  // namespace

struct AcpClient::Impl : public std::enable_shared_from_this<AcpClient::Impl> {
    struct Pending {
        std::mutex mutex;
        std::condition_variable cv;
        bool done = false;
        std::optional<JsonRpcMessage> response;  // std::nullopt => agent exited
    };

    // Job / transport lifetime.
    std::mutex jobMutex;
    std::unique_ptr<ProcessRunner::AsyncJob> job;
    std::unique_ptr<ThreadPool> pool;
    NdjsonFramer framer;

    // Per-client immutable options (set by start()).
    AcpClientOptions options;

    // Callbacks can be replaced while the transport thread is running.
    std::mutex callbacksMutex;
    AcpClientCallbacks callbacks;

    // Request/response correlation.
    mutable std::mutex pendingMutex;
    std::unordered_map<std::string, std::shared_ptr<Pending>> pending;
    std::atomic<long long> nextRequestId{1};

    // T2.3: bounded output ring buffer per live terminal.
    struct TerminalState {
        std::mutex mutex;
        std::condition_variable cv;
        std::string output;
        std::size_t outputLimit = 0;
        bool exited = false;
        bool truncated = false;
        int exitCode = 0;
    };
    mutable std::mutex terminalsMutex;
    std::unordered_map<std::string, std::shared_ptr<TerminalState>> terminals;
    int nextTerminalId = 0;
    std::atomic<int> reverseInFlight{0};

    // T2.4: session/update stream bound from security/Limits.hpp.
    std::atomic<std::size_t> sessionUpdates{0};
    std::atomic<bool> sessionUpdateLimitReported{false};

    // T2.4: crash circuit (kAcpCrashCircuitThreshold within the window).
    mutable std::mutex crashMutex;
    std::vector<std::chrono::steady_clock::time_point> crashTimes;

    mutable std::mutex stateMutex;
    bool initialized = false;
    std::string sessionId;
    AcpCapabilities capabilities;
    // v1.4.2 (ACP-R11-02 / BR-99): raw session/new result extras, retained for
    // the panel model (model menu / agent name) instead of being dropped.
    std::string agentInfoJson;
    std::string configOptionsJson;

    // v1.4.2 (ACP-R11-01 / SR-27): bounded, sanitized stderr tail so a process
    // that dies during initialize still leaves a diagnosable first cause.
    static constexpr std::size_t kStderrTailBytes = 2048;
    mutable std::mutex stderrMutex;
    std::string stderrTail;
    mutable std::mutex exitMutex;
    std::optional<int> lastExitCode;

    std::atomic<bool> running{false};
    std::atomic<bool> ready{false};
    std::atomic<int> terminalCount{0};

    mutable std::mutex errorsMutex;
    std::vector<std::string> protocolErrors;

    AcpClientCallbacks CopyCallbacks() {
        std::lock_guard<std::mutex> lock(callbacksMutex);
        return callbacks;
    }

    void AddProtocolError(std::string message) {
        message = Sanitize(message);
        {
            std::lock_guard<std::mutex> lock(errorsMutex);
            if (protocolErrors.size() >= kMaxProtocolErrors) protocolErrors.erase(protocolErrors.begin());
            protocolErrors.push_back(message);
        }
        AcpClientCallbacks current = CopyCallbacks();
        if (current.onProtocolError) current.onProtocolError(message);
        Log::warn("acp", "client protocol error: " + message);
    }

    bool SendFrame(const std::string& frame) {
        std::lock_guard<std::mutex> lock(jobMutex);
        if (job == nullptr) return false;
        return job->writeStdin(frame);
    }

    void SendResult(const JsonRpcId& id, const Json& result) {
        (void)SendFrame(encodeResult(id, result));
    }

    void SendError(const JsonRpcId& id, int code, std::string_view message) {
        (void)SendFrame(encodeError(id, code, message));
    }

    // ---- inbound pump (single ordered transport thread) ------------------

    // v1.4.2 (ACP-R11-01 / SR-27): keep a bounded, sanitized stderr tail. Only
    // the last kStderrTailBytes are retained (never a truncated UTF-8 lead byte)
    // so a chatty agent cannot grow memory and the exit diagnostics stay
    // readable. Thread-safe: written from the transport pool, read from the UI.
    void AppendStderr(std::string_view chunk) {
        std::string sanitized = Sanitize(chunk);
        std::lock_guard<std::mutex> lock(stderrMutex);
        stderrTail.append(sanitized);
        if (stderrTail.size() > kStderrTailBytes) {
            std::size_t start = stderrTail.size() - kStderrTailBytes;
            while (start < stderrTail.size() &&
                   (static_cast<unsigned char>(stderrTail[start]) & 0xC0) == 0x80) {
                ++start;
            }
            stderrTail.erase(0, start);
        }
    }

    std::string StderrTail() const {
        std::lock_guard<std::mutex> lock(stderrMutex);
        return stderrTail;
    }

    // First meaningful stderr line (bounded), used for the one-line root cause.
    std::string FirstStderrLine() const {
        const std::string tail = StderrTail();
        std::size_t begin = 0;
        while (begin < tail.size() &&
               (tail[begin] == '\r' || tail[begin] == '\n' || tail[begin] == ' ' ||
                tail[begin] == '\t')) {
            ++begin;
        }
        std::size_t end = begin;
        while (end < tail.size() && tail[end] != '\r' && tail[end] != '\n') ++end;
        constexpr std::size_t kMaxLineBytes = 400;
        if (end - begin > kMaxLineBytes) end = begin + kMaxLineBytes;
        return tail.substr(begin, end - begin);
    }

    // "; exit code 1; stderr: ..." appended to a pre-reply failure, or "".
    std::string ExitDiagnostics() const {
        std::string diagnostics;
        {
            std::lock_guard<std::mutex> lock(exitMutex);
            if (lastExitCode.has_value()) {
                diagnostics = " (exit code " + std::to_string(*lastExitCode) + ")";
            }
        }
        const std::string cause = FirstStderrLine();
        if (!cause.empty()) diagnostics += "; stderr: " + cause;
        return diagnostics;
    }

    void OnOutput(std::string_view chunk, bool isStderr) {
        if (isStderr) {
            // Agent stderr is a diagnostic channel; never mix it into stdout and
            // never echo credentials (SanitizedLogger redacts).
            Log::warn("acp", "agent stderr: " + Sanitize(chunk.substr(0, 512)));
            AppendStderr(chunk);
            return;
        }
        std::vector<std::string> lines;
        std::string error;
        const bool framerOk = framer.feed(chunk, &lines, &error);
        if (!framerOk) AddProtocolError(error);
        // T2.4: complete frames after an over-limit one must still be handled.
        for (std::string& line : lines) HandleLine(std::move(line));
    }

    void HandleLine(std::string line) {
        std::string error;
        const std::optional<JsonRpcMessage> message = parseLine(line, &error);
        if (!message.has_value()) {
            AddProtocolError("malformed frame: " + error);
            return;
        }
        switch (message->kind) {
            case MessageKind::Response:
            case MessageKind::ErrorResponse:
                HandleResponse(*message);
                break;
            case MessageKind::Notification:
                HandleNotification(*message);
                break;
            case MessageKind::Request:
                HandleReverseRequest(*message);
                break;
            case MessageKind::Invalid:
            default:
                AddProtocolError("invalid JSON-RPC message");
                break;
        }
    }

    void HandleResponse(const JsonRpcMessage& message) {
        std::shared_ptr<Pending> waiting;
        {
            std::lock_guard<std::mutex> lock(pendingMutex);
            const auto found = pending.find(message.id.Key());
            if (found != pending.end()) {
                waiting = found->second;
                pending.erase(found);
            }
        }
        if (!waiting) {
            AddProtocolError("response for unknown request id");
            return;
        }
        {
            std::lock_guard<std::mutex> lock(waiting->mutex);
            waiting->done = true;
            waiting->response = message;
        }
        waiting->cv.notify_all();
    }

    void HandleNotification(const JsonRpcMessage& message) {
        if (message.method == "session/update") {
            // T2.4: kAcpMaxSessionUpdates bounds an unbounded stream; the first
            // overflow is surfaced as a protocol error, further chunks drop fast.
            // v1.4.2 (ACP-R11-02 / BR-99): a configured AcpSettings
            // maxSessionUpdates (> 0) lowers the bound for this launch.
            const std::size_t limit =
                options.maxSessionUpdates > 0 ? options.maxSessionUpdates
                                              : limits::kAcpMaxSessionUpdates;
            if (sessionUpdates.fetch_add(1) + 1 > limit) {
                if (!sessionUpdateLimitReported.exchange(true)) {
                    AddProtocolError("session/update stream exceeded maxSessionUpdates (limit " +
                                     std::to_string(limit) + ")");
                }
                return;
            }
            AcpClientCallbacks current = CopyCallbacks();
            if (current.onSessionUpdate) current.onSessionUpdate(message.params);
            return;
        }
        // Unknown notifications are forward compatible: ignore them.
        Log::info("acp", "ignored notification: " + Sanitize(message.method));
    }

    // T2.3: reverse requests that may block on the user (approval card), on
    // ProcessRunner (terminal) or on the host document lock are dispatched to a
    // short-lived worker so the single NDJSON receive thread keeps streaming
    // session/update notifications and can still answer session/cancel.
    void HandleReverseRequest(const JsonRpcMessage& message) {
        const bool blocking = message.method == "fs/write_text_file" ||
                              message.method == "session/request_permission" ||
                              message.method == "terminal/create" ||
                              message.method == "terminal/wait_for_exit";
        if (!blocking) {
            HandleReverseRequestNow(message);
            return;
        }
        // Bounded fan-out: a hostile agent cannot spawn unbounded blocked hosts.
        if (reverseInFlight.fetch_add(1) >= 3) {
            reverseInFlight.fetch_sub(1);
            SendError(message.id, kLimitExceeded, "too many concurrent ACP reverse requests");
            return;
        }
        std::shared_ptr<Impl> self = shared_from_this();
        std::thread([self, message]() {
            self->HandleReverseRequestNow(message);
            self->reverseInFlight.fetch_sub(1);
        }).detach();
    }

    bool ReadOnlyMode() const { return options.permissionMode == "readOnly"; }

    void HandleReverseRequestNow(const JsonRpcMessage& message) {
        if (message.method == "fs/read_text_file") {
            HandleReadTextFile(message);
        } else if (message.method == "fs/write_text_file") {
            if (ReadOnlyMode()) {
                SendError(message.id, kPermissionDenied,
                          "the session permission mode only allows read-only analysis");
                return;
            }
            HandleWriteTextFile(message);
        } else if (message.method == "terminal/create") {
            if (ReadOnlyMode()) {
                SendError(message.id, kPermissionDenied,
                          "the session permission mode only allows read-only analysis");
                return;
            }
            HandleTerminalCreate(message);
        } else if (message.method == "terminal/output") {
            HandleTerminalOutput(message);
        } else if (message.method == "terminal/wait_for_exit") {
            HandleTerminalWaitForExit(message);
        } else if (message.method == "terminal/kill") {
            HandleTerminalKill(message);
        } else if (message.method == "terminal/release") {
            HandleTerminalRelease(message);
        } else if (message.method == "session/request_permission") {
            AcpClientCallbacks current = CopyCallbacks();
            if (!current.handlePermissionRequest) {
                // Unwired host: explicit cancellation (never a silent approval).
                SendResult(message.id, Json{{"outcome", Json{{"outcome", "cancelled"}}}});
                return;
            }
            Json outcome = current.handlePermissionRequest(message.params);
            SendResult(message.id, outcome);
        } else {
            SendError(message.id, kMethodNotFound,
                      "method not supported by the NotePad-LiteIDE ACP client: " +
                          message.method);
        }
    }

    std::string TerminalId(const JsonRpcMessage& message) const {
        if (!message.params.contains("terminalId") ||
            !message.params["terminalId"].is_string()) {
            return {};
        }
        return message.params["terminalId"].get<std::string>();
    }

    std::shared_ptr<TerminalState> FindTerminal(const std::string& id) const {
        std::lock_guard<std::mutex> lock(terminalsMutex);
        const auto found = terminals.find(id);
        return found == terminals.end() ? nullptr : found->second;
    }

    void HandleTerminalOutput(const JsonRpcMessage& message) {
        const std::string id = TerminalId(message);
        const std::shared_ptr<TerminalState> state = FindTerminal(id);
        if (!state) {
            SendError(message.id, kInvalidParams, "unknown ACP terminal id");
            return;
        }
        std::lock_guard<std::mutex> lock(state->mutex);
        SendResult(message.id,
                   Json{{"output", state->output}, {"truncated", state->truncated}});
    }

    void HandleTerminalWaitForExit(const JsonRpcMessage& message) {
        const std::string id = TerminalId(message);
        const std::shared_ptr<TerminalState> state = FindTerminal(id);
        if (!state) {
            SendError(message.id, kInvalidParams, "unknown ACP terminal id");
            return;
        }
        std::unique_lock<std::mutex> lock(state->mutex);
        // Bounded wait: the receive thread never blocks here (worker thread).
        state->cv.wait_for(lock, std::chrono::milliseconds(options.requestTimeoutMs),
                           [&state]() { return state->exited; });
        if (!state->exited) {
            SendError(message.id, kLimitExceeded, "terminal is still running");
            return;
        }
        SendResult(message.id, Json{{"exitCode", state->exitCode}});
    }

    void HandleTerminalKill(const JsonRpcMessage& message) {
        const std::string id = TerminalId(message);
        const std::shared_ptr<TerminalState> state = FindTerminal(id);
        if (!state) {
            SendError(message.id, kInvalidParams, "unknown ACP terminal id");
            return;
        }
        AcpClientCallbacks current = CopyCallbacks();
        if (current.killTerminal && !current.killTerminal(id)) {
            SendError(message.id, kPermissionDenied, "the host could not kill the terminal");
            return;
        }
        {
            std::lock_guard<std::mutex> lock(state->mutex);
            state->exited = true;
            state->cv.notify_all();
        }
        SendResult(message.id, Json::object());
    }

    void HandleTerminalRelease(const JsonRpcMessage& message) {
        const std::string id = TerminalId(message);
        {
            std::lock_guard<std::mutex> lock(terminalsMutex);
            terminals.erase(id);
        }
        // T2.3 / RAC-75: releasing always frees a terminal slot, so more than
        // kAcpMaxTerminals sequential create/release rounds never lock up.
        SendResult(message.id, Json::object());
    }

    std::string WorkspaceRoot() const {
        return options.workspaceRoot.empty() ? options.workingDirectory : options.workspaceRoot;
    }

    void HandleReadTextFile(const JsonRpcMessage& message) {
        const std::string requested =
            message.params.contains("path") && message.params["path"].is_string()
                ? message.params["path"].get<std::string>()
                : std::string();
        std::filesystem::path resolved;
        std::string error;
        if (!ResolveWorkspacePath(npide::path::PathFromUtf8(WorkspaceRoot()), requested, &resolved,
                                  &error)) {
            SendError(message.id, kWorkspaceViolation, error);
            return;
        }
        AcpClientCallbacks current = CopyCallbacks();
        if (!current.readTextFile) {
            SendError(message.id, kPermissionDenied, "host does not expose fs/read_text_file");
            return;
        }
        std::string callbackError;
        const std::optional<std::string> content =
            current.readTextFile(path::PathToUtf8(resolved), &callbackError);
        if (!content.has_value()) {
            SendError(message.id, kPermissionDenied,
                      callbackError.empty() ? "file read was refused" : callbackError);
            return;
        }
        if (content->size() > limits::kAcpMaxFileBytes) {
            SendError(message.id, kLimitExceeded, "file exceeds the ACP transfer limit");
            return;
        }
        // v1.4.1 (T2.3): optional ACP `line` (1-based) / `limit` window, shared
        // with AcpServer through the single pure helper.
        std::int64_t lineStart = 0;
        std::int64_t lineLimit = 0;
        if (message.params.contains("line") && message.params["line"].is_number_integer()) {
            lineStart = message.params["line"].get<std::int64_t>();
        }
        if (message.params.contains("limit") && message.params["limit"].is_number_integer()) {
            lineLimit = message.params["limit"].get<std::int64_t>();
        }
        SendResult(message.id,
                   Json{{"content", ApplyLineWindow(*content, lineStart, lineLimit)}});
    }

    void HandleWriteTextFile(const JsonRpcMessage& message) {
        const std::string requested =
            message.params.contains("path") && message.params["path"].is_string()
                ? message.params["path"].get<std::string>()
                : std::string();
        const std::string content =
            message.params.contains("content") && message.params["content"].is_string()
                ? message.params["content"].get<std::string>()
                : std::string();
        if (content.size() > limits::kAcpMaxFileBytes) {
            SendError(message.id, kLimitExceeded, "write payload exceeds the ACP limit");
            return;
        }
        std::filesystem::path resolved;
        std::string error;
        if (!ResolveWorkspacePath(npide::path::PathFromUtf8(WorkspaceRoot()), requested, &resolved,
                                  &error)) {
            SendError(message.id, kWorkspaceViolation, error);
            return;
        }
        AcpClientCallbacks current = CopyCallbacks();
        AcpWriteRequest request;
        request.path = path::PathToUtf8(resolved);
        request.content = content;
        std::error_code ec;
        request.fileExists = std::filesystem::is_regular_file(resolved, ec) && !ec;
        if (request.fileExists) {
            // v1.4.1 (T2.3): the permission card must diff against the editor's
            // live buffer (unsaved edits included), not the stale disk copy.
            if (current.readTextFile) {
                std::string liveError;
                const std::optional<std::string> live =
                    current.readTextFile(request.path, &liveError);
                if (live.has_value() && live->size() <= limits::kAcpMaxFileBytes) {
                    request.oldContent = *live;
                }
            }
            if (request.oldContent.empty()) {
                std::string readError;
                const std::optional<std::string> existing =
                    ReadFileBounded(resolved, limits::kAcpMaxFileBytes, &readError);
                if (!existing.has_value()) {
                    SendError(message.id, kLimitExceeded,
                              readError.empty() ? "existing file is too large" : readError);
                    return;
                }
                request.oldContent = *existing;
            }
        }
        if (!current.requestWritePermission) {
            // SR-22: a missing permission UI is a hard deny, never an implicit
            // write (RED-10: no silent modification without user confirmation).
            SendError(message.id, kPermissionDenied,
                      "fs/write_text_file requires explicit user approval");
            return;
        }
        const AcpPermissionDecision decision = current.requestWritePermission(request);
        if (!decision.approved) {
            SendError(message.id, kPermissionDenied,
                      decision.error.empty() ? "user denied the write" : decision.error);
            return;
        }
        SendResult(message.id, Json::object());
    }

    void HandleTerminalCreate(const JsonRpcMessage& message) {
        std::size_t liveCount = 0;
        {
            std::lock_guard<std::mutex> lock(terminalsMutex);
            liveCount = terminals.size();
        }
        if (liveCount >= static_cast<std::size_t>(limits::kAcpMaxTerminals)) {
            SendError(message.id, kLimitExceeded, "too many live ACP terminals");
            return;
        }
        AcpTerminalRequest request;
        if (message.params.contains("command")) {
            if (message.params["command"].is_string()) {
                request.command = message.params["command"].get<std::string>();
            } else if (message.params["command"].is_array()) {
                bool first = true;
                for (const Json& part : message.params["command"]) {
                    if (!part.is_string()) continue;
                    if (first) {
                        request.command = part.get<std::string>();
                        first = false;
                    } else {
                        request.arguments.push_back(part.get<std::string>());
                    }
                }
            }
        }
        // v1.4.1 (T2.3): ACP `args` array must be forwarded, not ignored.
        if (message.params.contains("args") && message.params["args"].is_array()) {
            for (const Json& part : message.params["args"]) {
                if (part.is_string()) request.arguments.push_back(part.get<std::string>());
            }
        }
        if (request.command.empty()) {
            SendError(message.id, kInvalidParams, "terminal/create requires a command");
            return;
        }
        const std::string cwd =
            message.params.contains("cwd") && message.params["cwd"].is_string()
                ? message.params["cwd"].get<std::string>()
                : options.workingDirectory;
        std::filesystem::path resolvedCwd;
        std::string error;
        if (!ResolveWorkspacePath(npide::path::PathFromUtf8(WorkspaceRoot()), cwd, &resolvedCwd,
                                  &error)) {
            SendError(message.id, kWorkspaceViolation, error);
            return;
        }
        std::error_code ec;
        if (!std::filesystem::is_directory(resolvedCwd, ec) || ec) {
            SendError(message.id, kWorkspaceViolation, "terminal cwd is not a directory");
            return;
        }
        request.cwd = path::PathToUtf8(resolvedCwd);
        // Bounded output ring buffer: 256 KiB default, clamped to 1 MiB.
        std::size_t outputLimit = 256u * 1024u;
        if (message.params.contains("outputByteLimit") &&
            message.params["outputByteLimit"].is_number_unsigned()) {
            outputLimit = static_cast<std::size_t>(
                message.params["outputByteLimit"].get<std::uint64_t>());
            outputLimit = std::clamp<std::size_t>(outputLimit, 1024u, 1024u * 1024u);
        }
        request.outputByteLimit = outputLimit;
        {
            std::lock_guard<std::mutex> lock(terminalsMutex);
            request.terminalId =
                "acp-terminal-" + std::to_string(++nextTerminalId);
        }
        AcpClientCallbacks current = CopyCallbacks();
        if (!current.createTerminal) {
            SendError(message.id, kPermissionDenied,
                      "terminal/create requires a trusted ProcessRunner callback");
            return;
        }
        auto state = std::make_shared<TerminalState>();
        state->outputLimit = outputLimit;
        std::string runError;
        if (!current.createTerminal(request, &runError)) {
            SendError(message.id, kPermissionDenied,
                      runError.empty() ? "terminal launch refused" : runError);
            return;
        }
        {
            std::lock_guard<std::mutex> lock(state->mutex);
            state->output.assign(request.output);
            if (state->output.size() > state->outputLimit) {
                state->output.erase(0, state->output.size() - state->outputLimit);
                state->truncated = true;
            }
            // The host contract is synchronous ProcessRunner execution: once
            // createTerminal returned true the command has finished.
            state->exited = true;
            state->exitCode = request.exitCode;
        }
        {
            std::lock_guard<std::mutex> lock(terminalsMutex);
            terminals.emplace(request.terminalId, state);
        }
        ++terminalCount;
        SendResult(message.id, Json{{"terminalId", request.terminalId}});
    }

    // ---- outbound requests ----------------------------------------------

    std::shared_ptr<Pending> RegisterPending(const JsonRpcId& id) {
        auto waiting = std::make_shared<Pending>();
        std::lock_guard<std::mutex> lock(pendingMutex);
        pending.emplace(id.Key(), waiting);
        return waiting;
    }

    void ForgetPending(const JsonRpcId& id) {
        std::lock_guard<std::mutex> lock(pendingMutex);
        pending.erase(id.Key());
    }

    bool SendRequest(std::string_view method, const Json& params, std::uint32_t timeoutMs,
                     JsonRpcMessage* response, std::string* error) {
        JsonRpcId id;
        id.hasValue = true;
        id.isString = false;
        id.number = nextRequestId.fetch_add(1);
        const std::shared_ptr<Pending> waiting = RegisterPending(id);
        if (!SendFrame(encodeRequest(id, method, params))) {
            ForgetPending(id);
            if (error != nullptr) {
                *error = "agent stdin is not writable" +
                         (running.load() ? std::string() : ExitDiagnostics());
            }
            return false;
        }
        std::unique_lock<std::mutex> lock(waiting->mutex);
        const bool signalled = waiting->cv.wait_for(
            lock, std::chrono::milliseconds(timeoutMs),
            [&waiting, this]() { return waiting->done || !running.load(); });
        lock.unlock();
        ForgetPending(id);
        if (!waiting->done || !waiting->response.has_value()) {
            if (signalled && !running.load()) {
                // v1.4.2 (ACP-R11-01 / SR-27): the generic pre-reply message is
                // useless against an EPERM/permission failure; append the exit
                // code and the sanitized stderr first cause.
                if (error != nullptr) {
                    *error = "agent process exited before replying" + ExitDiagnostics();
                }
            } else if (!waiting->done) {
                if (error != nullptr) *error = "timed out waiting for the agent reply";
            } else {
                if (error != nullptr) *error = "agent reply was empty";
            }
            return false;
        }
        if (waiting->response->kind == MessageKind::ErrorResponse) {
            if (error != nullptr) {
                *error = waiting->response->errorMessage.empty()
                             ? "agent returned an error"
                             : waiting->response->errorMessage;
            }
            return false;
        }
        if (response != nullptr) *response = *waiting->response;
        return true;
    }

    // ---- lifecycle ------------------------------------------------------

    void OnExit(const ProcessResult& result) {
        running.store(false);
        ready.store(false);
        {
            // v1.4.2 (ACP-R11-01 / SR-27): retain the final exit code so the UI
            // can report it even after onExit's transient status is replaced.
            std::lock_guard<std::mutex> lock(exitMutex);
            lastExitCode = static_cast<int>(result.exitCode);
        }
        // T2.4: abnormal exits feed the crash circuit; a user cancel or a clean
        // exit (0) must not block the next launch.
        if (!result.cancelled && result.exitCode != 0) {
            std::lock_guard<std::mutex> lock(crashMutex);
            crashTimes.push_back(std::chrono::steady_clock::now());
        }
        // Wake every waiter so a protocol wait cannot outlive the child.
        {
            std::vector<std::shared_ptr<Pending>> waiters;
            {
                std::lock_guard<std::mutex> lock(pendingMutex);
                waiters.reserve(pending.size());
                for (const auto& entry : pending) waiters.push_back(entry.second);
            }
            for (const auto& waiter : waiters) {
                {
                    std::lock_guard<std::mutex> lock(waiter->mutex);
                    waiter->done = true;
                    waiter->response.reset();
                }
                waiter->cv.notify_all();
            }
        }
        Log::info("acp", "agent exited with code " + std::to_string(result.exitCode));
        AcpClientCallbacks current = CopyCallbacks();
        if (current.onExit) current.onExit(static_cast<int>(result.exitCode), result.cancelled);
    }
};

AcpClient::AcpClient() : impl_(std::make_shared<Impl>()) {}

AcpClient::~AcpClient() { stop(); }

bool AcpClient::start(const AcpClientOptions& requestedOptions, std::string* error) {
    if (error != nullptr) error->clear();
    Impl& impl = *impl_;
    if (impl.running.load() || impl.job != nullptr) {
        if (error != nullptr) *error = "an ACP agent is already running";
        return false;
    }
    AcpClientOptions options = requestedOptions;
    if (options.program.empty()) {
        if (error != nullptr) *error = "no agent executable configured";
        return false;
    }
    // T2.4 crash circuit: refuse to relaunch an agent that keeps dying inside
    // kAcpCrashCircuitWindowMs (persisted per AcpClient instance).
    {
        std::lock_guard<std::mutex> lock(impl.crashMutex);
        const auto now = std::chrono::steady_clock::now();
        const auto window = std::chrono::milliseconds(limits::kAcpCrashCircuitWindowMs);
        impl.crashTimes.erase(
            std::remove_if(impl.crashTimes.begin(), impl.crashTimes.end(),
                           [&now, window](const std::chrono::steady_clock::time_point& t) {
                               return now - t > window;
                           }),
            impl.crashTimes.end());
        if (impl.crashTimes.size() >=
            static_cast<std::size_t>(limits::kAcpCrashCircuitThreshold)) {
            if (error != nullptr) {
                *error = "ACP agent crash circuit is open: repeated abnormal exits; "
                         "wait for the cooldown or check the agent installation";
            }
            return false;
        }
    }
    // T2.2 / SR-24: a bare command name is resolved on the trusted PATH only
    // (never the current directory / workspace / TEMP), then a `.cmd`/`.bat`
    // npm shim is statically converted to `node.exe <entry.js>` (RED-05: the
    // shim is never executed and cmd.exe/ShellExecute is never used).
    std::string programUtf8 = options.program;
    if (!path::IsAbsolute(programUtf8)) {
        std::filesystem::path resolvedCommand;
        std::string resolveError;
        if (!BatchShimResolver::ResolveCommandOnPath(programUtf8, &resolvedCommand,
                                                     &resolveError)) {
            if (error != nullptr) {
                *error = resolveError.empty() ? "the agent program is not on PATH"
                                              : resolveError;
            }
            return false;
        }
        programUtf8 = path::PathToUtf8(resolvedCommand);
    }
    std::string entryUtf8;
    if (BatchShimResolver::IsBatchFile(path::PathFromUtf8(programUtf8))) {
        std::string shimError;
        const std::optional<BatchShimLaunch> launch = BatchShimResolver::ResolveBatchShim(
            path::PathFromUtf8(programUtf8), options.arguments, &shimError);
        if (!launch.has_value()) {
            if (error != nullptr) {
                *error = "the agent batch shim cannot be launched safely: " +
                         (shimError.empty() ? std::string("unresolved node entry") : shimError);
            }
            return false;
        }
        programUtf8 = path::PathToUtf8(launch->program);
        entryUtf8 = path::PathToUtf8(launch->entryScript);
        options.arguments = launch->arguments;
    }
    options.program = programUtf8;
    const PathValidation programValidation = PathSanitizer::validateOpenPath(options.program);
    if (!programValidation.valid) {
        if (error != nullptr) *error = "invalid agent executable path: " + programValidation.reason;
        return false;
    }
    std::error_code fileError;
    if (!std::filesystem::is_regular_file(std::filesystem::path(npide::path::PathFromUtf8(
                                              programValidation.normalized)),
                                          fileError) ||
        fileError) {
        if (error != nullptr) *error = "the agent executable does not exist";
        return false;
    }
    // RED-04: the statically extracted Node entry script is a second launch
    // component; it must pass PathSanitizer on its own.
    if (!entryUtf8.empty()) {
        const PathValidation entryValidation = PathSanitizer::validateOpenPath(entryUtf8);
        if (!entryValidation.valid) {
            if (error != nullptr) {
                *error = "invalid agent entry script: " + entryValidation.reason;
            }
            return false;
        }
        std::error_code entryError;
        if (!std::filesystem::is_regular_file(
                std::filesystem::path(npide::path::PathFromUtf8(entryValidation.normalized)),
                entryError) ||
            entryError) {
            if (error != nullptr) *error = "the agent entry script does not exist";
            return false;
        }
    }
    if (options.workingDirectory.empty()) {
        if (error != nullptr) *error = "no trusted working directory configured";
        return false;
    }
    if (options.workspaceRoot.empty()) options.workspaceRoot = options.workingDirectory;
    const PathValidation workDirValidation =
        PathSanitizer::validateOpenPath(options.workingDirectory);
    if (!workDirValidation.valid) {
        if (error != nullptr) *error = "invalid working directory: " + workDirValidation.reason;
        return false;
    }
    std::error_code directoryError;
    if (!std::filesystem::is_directory(
            std::filesystem::path(npide::path::PathFromUtf8(workDirValidation.normalized)),
            directoryError) ||
        directoryError) {
        if (error != nullptr) *error = "the agent working directory does not exist";
        return false;
    }
    if (!IsInsideWorkspace(std::filesystem::path(npide::path::PathFromUtf8(options.workspaceRoot)),
                           std::filesystem::path(npide::path::PathFromUtf8(
                               workDirValidation.normalized)))) {
        if (error != nullptr) {
            *error = "the agent working directory must be inside the trusted workspace";
        }
        return false;
    }
    // RED-04 / SB-C01: never spawn an agent that the trust policy did not
    // classify as executable. There is deliberately no "skip trust" flag; the
    // L3 escape hatch is the explicit manual approval path.
    if (options.trustPolicy == nullptr) {
        if (error != nullptr) *error = "a ToolchainTrustPolicy verdict is required to launch an ACP agent";
        return false;
    }
    const auto classifyPath = [&options](const std::string& candidate) {
        return options.manuallyApproved
                   ? options.trustPolicy->classifyManuallyApproved(candidate)
                   : options.trustPolicy->classify(candidate);
    };
    const TrustVerdict verdict = classifyPath(options.program);
    if (!verdict.executionAllowed) {
        if (error != nullptr) {
            *error = std::string("agent executable rejected by the trust policy (") +
                     npide::ToString(verdict.level) + "): " + Sanitize(verdict.reason);
        }
        return false;
    }
    // v1.4.1 (T2.2): the Node entry script is launched by node.exe just like an
    // executable, so it is trust-classified separately.
    if (!entryUtf8.empty()) {
        const TrustVerdict entryVerdict = classifyPath(entryUtf8);
        if (!entryVerdict.executionAllowed) {
            if (error != nullptr) {
                *error = std::string("agent entry script rejected by the trust policy (") +
                         npide::ToString(entryVerdict.level) + "): " +
                         Sanitize(entryVerdict.reason);
            }
            return false;
        }
    }

    impl.options = options;
    impl.initialized = false;
    impl.sessionId.clear();
    impl.capabilities = AcpCapabilities{};
    {
        std::lock_guard<std::mutex> lock(impl.stateMutex);
        impl.agentInfoJson.clear();
        impl.configOptionsJson.clear();
    }
    {
        std::lock_guard<std::mutex> lock(impl.stderrMutex);
        impl.stderrTail.clear();
    }
    {
        std::lock_guard<std::mutex> lock(impl.exitMutex);
        impl.lastExitCode.reset();
    }
    impl.nextRequestId.store(1);
    impl.terminalCount.store(0);
    impl.sessionUpdates.store(0);
    impl.sessionUpdateLimitReported.store(false);
    impl.reverseInFlight.store(0);
    {
        std::lock_guard<std::mutex> lock(impl.terminalsMutex);
        impl.terminals.clear();
    }
    impl.framer.reset();
    {
        std::lock_guard<std::mutex> lock(impl.errorsMutex);
        impl.protocolErrors.clear();
    }

    ProcessOptions processOptions;
    processOptions.executable = programValidation.normalized;
    processOptions.arguments = options.arguments;
    processOptions.workingDirectory = workDirValidation.normalized;
    processOptions.inheritParentEnvironment = true;
    processOptions.interactiveStdin = true;
    processOptions.captureStdout = true;
    processOptions.captureStderr = true;
    processOptions.hideWindow = true;
    processOptions.requireJobObject = true;
    processOptions.memoryLimitMb = options.memoryLimitMb;
    processOptions.timeoutMs = 0;  // lifecycle is bounded per protocol request
    // v1.4.2 (ACP-R11-01 / BR-94): per-profile environment overrides. The
    // AcpProfileSettings policy is re-applied here (defence in depth): the pairs
    // are applied *over* the inherited parent block, so the child keeps the
    // normal system environment while a functional switch such as
    // ELECTRON_RUN_AS_NODE=1 reaches an Electron-as-Node agent. Forbidden keys
    // (PATH / SystemRoot / COMSPEC / PATHEXT / OS / USERPROFILE ...) are dropped
    // again, never forwarded. No shell is involved (RED-05 unchanged).
    if (!options.environment.empty()) {
        std::vector<std::string> requested;
        requested.reserve(options.environment.size());
        for (const std::pair<std::string, std::string>& variable : options.environment) {
            requested.push_back(variable.first + "=" + variable.second);
        }
        for (const std::string& entry : AcpProfileSettings::SanitizeEnv(requested)) {
            const std::size_t equals = entry.find('=');
            if (equals == std::string::npos) continue;
            processOptions.environment.emplace_back(entry.substr(0, equals),
                                                    entry.substr(equals + 1));
        }
    }

    // One transport thread: ProcessRunner delivers chunks in pipe order and a
    // single-worker pool serializes them even on the pre-T2.1 pump.
    impl.pool = std::make_unique<ThreadPool>(1, "npide-acp-client");
    std::weak_ptr<Impl> weak = impl_;
    ProcessOutputCallback onOutput = [weak](std::string_view chunk, bool isStderr) {
        if (const std::shared_ptr<Impl> self = weak.lock()) self->OnOutput(chunk, isStderr);
    };
    ProcessExitCallback onExit = [weak](const ProcessResult& result) {
        if (const std::shared_ptr<Impl> self = weak.lock()) self->OnExit(result);
    };
    std::unique_ptr<ProcessRunner::AsyncJob> job =
        ProcessRunner::start(processOptions, std::move(onOutput), std::move(onExit), *impl.pool);
    if (!job) {
        impl.pool->shutdown(true);
        impl.pool.reset();
        if (error != nullptr) *error = "failed to launch the ACP agent process";
        return false;
    }
    {
        std::lock_guard<std::mutex> lock(impl.jobMutex);
        impl.job = std::move(job);
    }
    impl.running.store(true);
    impl.ready.store(false);
    return true;
}

void AcpClient::stop() {
    if (!impl_) return;
    Impl& impl = *impl_;
    if (impl.job == nullptr && impl.pool == nullptr) {
        impl.running.store(false);
        impl.ready.store(false);
        return;
    }
    {
        std::lock_guard<std::mutex> lock(impl.jobMutex);
        if (impl.job != nullptr) impl.job->closeStdin();
    }
    for (int attempt = 0; attempt < 300 && impl.running.load(); ++attempt) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    {
        std::lock_guard<std::mutex> lock(impl.jobMutex);
        if (impl.job != nullptr) {
            impl.job->cancel();
            impl.job.reset();
        }
    }
    if (impl.pool != nullptr) {
        impl.pool->shutdown(true);
        impl.pool.reset();
    }
    impl.running.store(false);
    impl.ready.store(false);
    {
        std::lock_guard<std::mutex> lock(impl.terminalsMutex);
        impl.terminals.clear();
    }
    impl.terminalCount.store(0);
}

bool AcpClient::running() const { return impl_ && impl_->running.load(); }

bool AcpClient::ready() const { return impl_ && impl_->ready.load(); }

std::string AcpClient::sessionId() const {
    if (!impl_) return {};
    std::lock_guard<std::mutex> lock(impl_->stateMutex);
    return impl_->sessionId;
}

AcpCapabilities AcpClient::capabilities() const {
    if (!impl_) return {};
    std::lock_guard<std::mutex> lock(impl_->stateMutex);
    return impl_->capabilities;
}

void AcpClient::setCallbacks(AcpClientCallbacks callbacks) {
    if (!impl_) return;
    std::lock_guard<std::mutex> lock(impl_->callbacksMutex);
    impl_->callbacks = std::move(callbacks);
}

bool AcpClient::initialize(std::string* error) {
    if (error != nullptr) error->clear();
    if (!running()) {
        if (error != nullptr) *error = "the ACP agent is not running";
        return false;
    }
    Impl& impl = *impl_;
    Json params = Json::object();
    params["protocolVersion"] = 1;
    params["clientCapabilities"] = Json{{"fs", Json{{"readTextFile", true},
                                                    {"writeTextFile", true}}},
                                        {"terminal", true}};
    JsonRpcMessage response;
    std::string requestError;
    if (!impl.SendRequest("initialize", params, impl.options.initializeTimeoutMs, &response,
                          &requestError)) {
        if (error != nullptr) *error = requestError;
        return false;
    }
    AcpCapabilities capabilities;
    // The Agent declares its own capabilities in initialize.result. The fs /
    // terminal capabilities are the ones we advertised above (the agent may use
    // them); we expose them so the UI can show what mode A offers.
    capabilities.fsRead = true;
    capabilities.fsWrite = true;
    capabilities.terminal = true;
    {
        std::lock_guard<std::mutex> lock(impl.stateMutex);
        impl.capabilities = capabilities;
        impl.initialized = true;
    }
    return true;
}

bool AcpClient::newSession(std::string* error) {
    if (error != nullptr) error->clear();
    if (!running()) {
        if (error != nullptr) *error = "the ACP agent is not running";
        return false;
    }
    Impl& impl = *impl_;
    {
        std::lock_guard<std::mutex> lock(impl.stateMutex);
        if (!impl.initialized) {
            if (error != nullptr) *error = "initialize must complete before session/new";
            return false;
        }
    }
    Json params = Json::object();
    params["cwd"] = impl.options.workingDirectory;
    params["mcpServers"] = Json::array();
    JsonRpcMessage response;
    std::string requestError;
    if (!impl.SendRequest("session/new", params, impl.options.requestTimeoutMs, &response,
                          &requestError)) {
        if (error != nullptr) *error = requestError;
        return false;
    }
    std::string sessionId;
    std::string agentInfoJson;
    std::string configOptionsJson;
    if (response.result.is_object()) {
        if (response.result.contains("sessionId") && response.result["sessionId"].is_string()) {
            sessionId = response.result["sessionId"].get<std::string>();
        }
        // v1.4.2 (ACP-R11-02 / BR-99): retain the model catalogue / agent
        // identity instead of discarding the rest of the session/new result.
        if (const auto it = response.result.find("agentInfo");
            it != response.result.end() && !it->is_null()) {
            agentInfoJson = it->dump();
        }
        if (const auto it = response.result.find("configOptions");
            it != response.result.end() && !it->is_null()) {
            configOptionsJson = it->dump();
        }
    }
    if (sessionId.empty()) {
        if (error != nullptr) *error = "agent returned no sessionId from session/new";
        return false;
    }
    {
        std::lock_guard<std::mutex> lock(impl.stateMutex);
        impl.sessionId = std::move(sessionId);
        impl.agentInfoJson = std::move(agentInfoJson);
        impl.configOptionsJson = std::move(configOptionsJson);
    }
    impl.ready.store(true);
    return true;
}

bool AcpClient::prompt(std::string_view text, std::string* error) {
    if (error != nullptr) error->clear();
    if (!running()) {
        if (error != nullptr) *error = "the ACP agent is not running";
        return false;
    }
    Impl& impl = *impl_;
    std::string sessionId;
    {
        std::lock_guard<std::mutex> lock(impl.stateMutex);
        sessionId = impl.sessionId;
    }
    if (sessionId.empty()) {
        if (error != nullptr) *error = "session/new must complete before session/prompt";
        return false;
    }
    Json promptBlocks = Json::array();
    promptBlocks.push_back(Json{{"type", "text"}, {"text", std::string(text)}});
    Json params = Json::object();
    params["sessionId"] = sessionId;
    params["prompt"] = std::move(promptBlocks);
    JsonRpcMessage response;
    std::string requestError;
    if (!impl.SendRequest("session/prompt", params, impl.options.promptTimeoutMs, &response,
                          &requestError)) {
        if (error != nullptr) *error = requestError;
        return false;
    }
    return true;
}

bool AcpClient::cancelPrompt(std::string* error) {
    if (error != nullptr) error->clear();
    Impl& impl = *impl_;
    const std::string activeSession = this->sessionId();
    if (activeSession.empty()) {
        if (error != nullptr) *error = "no active ACP session";
        return false;
    }
    if (!impl.SendFrame(
            encodeNotification("session/cancel", Json{{"sessionId", activeSession}}))) {
        if (error != nullptr) *error = "agent stdin is not writable";
        return false;
    }
    return true;
}

std::vector<std::string> AcpClient::recentProtocolErrors() const {
    if (!impl_) return {};
    std::lock_guard<std::mutex> lock(impl_->errorsMutex);
    return impl_->protocolErrors;
}

std::string AcpClient::recentStderr() const {
    if (!impl_) return {};
    std::lock_guard<std::mutex> lock(impl_->stderrMutex);
    return impl_->stderrTail;
}

std::optional<int> AcpClient::lastExitCode() const {
    if (!impl_) return std::nullopt;
    std::lock_guard<std::mutex> lock(impl_->exitMutex);
    return impl_->lastExitCode;
}

std::string AcpClient::agentInfoJson() const {
    if (!impl_) return {};
    std::lock_guard<std::mutex> lock(impl_->stateMutex);
    return impl_->agentInfoJson;
}

std::string AcpClient::configOptionsJson() const {
    if (!impl_) return {};
    std::lock_guard<std::mutex> lock(impl_->stateMutex);
    return impl_->configOptionsJson;
}

std::size_t AcpClient::crashCount() const {
    if (!impl_) return 0;
    std::lock_guard<std::mutex> lock(impl_->crashMutex);
    const auto now = std::chrono::steady_clock::now();
    const auto window = std::chrono::milliseconds(limits::kAcpCrashCircuitWindowMs);
    impl_->crashTimes.erase(
        std::remove_if(impl_->crashTimes.begin(), impl_->crashTimes.end(),
                       [&now, window](const std::chrono::steady_clock::time_point& t) {
                           return now - t > window;
                       }),
        impl_->crashTimes.end());
    return impl_->crashTimes.size();
}

}  // namespace npide::acp
