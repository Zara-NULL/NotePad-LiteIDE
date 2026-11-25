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
#include "core/ThreadPool.hpp"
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

struct AcpClient::Impl {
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
    long long nextRequestId = 1;

    mutable std::mutex stateMutex;
    bool initialized = false;
    std::string sessionId;
    AcpCapabilities capabilities;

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

    void OnOutput(std::string_view chunk, bool isStderr) {
        if (isStderr) {
            // Agent stderr is a diagnostic channel; never mix it into stdout and
            // never echo credentials (SanitizedLogger redacts).
            Log::warn("acp", "agent stderr: " + Sanitize(chunk.substr(0, 512)));
            return;
        }
        std::vector<std::string> lines;
        std::string error;
        if (!framer.feed(chunk, &lines, &error)) {
            AddProtocolError(error);
            return;
        }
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
            AcpClientCallbacks current = CopyCallbacks();
            if (current.onSessionUpdate) current.onSessionUpdate(message.params);
            return;
        }
        // Unknown notifications are forward compatible: ignore them.
        Log::info("acp", "ignored notification: " + Sanitize(message.method));
    }

    void HandleReverseRequest(const JsonRpcMessage& message) {
        if (message.method == "fs/read_text_file") {
            HandleReadTextFile(message);
        } else if (message.method == "fs/write_text_file") {
            HandleWriteTextFile(message);
        } else if (message.method == "terminal/create") {
            HandleTerminalCreate(message);
        } else if (message.method == "terminal/output") {
            SendResult(message.id, Json{{"output", ""}, {"truncated", false}});
        } else if (message.method == "terminal/release") {
            SendResult(message.id, Json::object());
        } else if (message.method == "session/request_permission") {
            AcpClientCallbacks current = CopyCallbacks();
            if (!current.handlePermissionRequest) {
                SendResult(message.id,
                           Json{{"outcome", Json{{"outcome", "cancelled"}}}});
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
        if (!ResolveWorkspacePath(WorkspaceRoot(), requested, &resolved, &error)) {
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
        SendResult(message.id, Json{{"content", *content}});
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
        if (!ResolveWorkspacePath(WorkspaceRoot(), requested, &resolved, &error)) {
            SendError(message.id, kWorkspaceViolation, error);
            return;
        }
        AcpWriteRequest request;
        request.path = path::PathToUtf8(resolved);
        request.content = content;
        std::error_code ec;
        request.fileExists = std::filesystem::is_regular_file(resolved, ec) && !ec;
        if (request.fileExists) {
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
        AcpClientCallbacks current = CopyCallbacks();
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
        if (terminalCount.load() >= limits::kAcpMaxTerminals) {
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
        if (!ResolveWorkspacePath(WorkspaceRoot(), cwd, &resolvedCwd, &error)) {
            SendError(message.id, kWorkspaceViolation, error);
            return;
        }
        std::error_code ec;
        if (!std::filesystem::is_directory(resolvedCwd, ec) || ec) {
            SendError(message.id, kWorkspaceViolation, "terminal cwd is not a directory");
            return;
        }
        request.cwd = path::PathToUtf8(resolvedCwd);
        AcpClientCallbacks current = CopyCallbacks();
        if (!current.createTerminal) {
            SendError(message.id, kPermissionDenied,
                      "terminal/create requires a trusted ProcessRunner callback");
            return;
        }
        std::string runError;
        if (!current.createTerminal(request, &runError)) {
            SendError(message.id, kPermissionDenied,
                      runError.empty() ? "terminal launch refused" : runError);
            return;
        }
        const int terminal = ++terminalCount;
        SendResult(message.id,
                   Json{{"terminalId", "acp-terminal-" + std::to_string(terminal)}});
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
        id.number = nextRequestId++;
        const std::shared_ptr<Pending> waiting = RegisterPending(id);
        if (!SendFrame(encodeRequest(id, method, params))) {
            ForgetPending(id);
            if (error != nullptr) *error = "agent stdin is not writable";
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
                if (error != nullptr) *error = "agent process exited before replying";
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
    if (!path::IsAbsolute(options.program)) {
        if (error != nullptr) *error = "the agent executable must be an absolute path";
        return false;
    }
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
    if (!IsInsideWorkspace(std::filesystem::path(options.workspaceRoot),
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
    const TrustVerdict verdict =
        options.manuallyApproved
            ? options.trustPolicy->classifyManuallyApproved(options.program)
            : options.trustPolicy->classify(options.program);
    if (!verdict.executionAllowed) {
        if (error != nullptr) {
            *error = std::string("agent executable rejected by the trust policy (") +
                     npide::ToString(verdict.level) + "): " + Sanitize(verdict.reason);
        }
        return false;
    }

    impl.options = options;
    impl.initialized = false;
    impl.sessionId.clear();
    impl.capabilities = AcpCapabilities{};
    impl.nextRequestId = 1;
    impl.terminalCount.store(0);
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
    if (response.result.is_object() && response.result.contains("sessionId") &&
        response.result["sessionId"].is_string()) {
        sessionId = response.result["sessionId"].get<std::string>();
    }
    if (sessionId.empty()) {
        if (error != nullptr) *error = "agent returned no sessionId from session/new";
        return false;
    }
    {
        std::lock_guard<std::mutex> lock(impl.stateMutex);
        impl.sessionId = std::move(sessionId);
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

}  // namespace npide::acp
