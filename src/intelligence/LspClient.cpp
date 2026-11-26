// SPDX-License-Identifier: MIT
// Minimal JSON-RPC 2.0 / LSP client over anonymous stdio pipes
// (FR-08 / FR-13 / FR-18 / FR-19 / SB-I05 / RSK-05).
// Security: only trusted L1/L2 executables are launched (LspManager filters),
// the child is started through ProcessRunner (CreateProcessW + Job Object,
// minimal environment, hidden window, cwd = server directory, never the user
// workspace), stdin/stdout pipes only - this class never opens a network
// socket and has no listening code path.
#include "intelligence/LspClient.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "core/ConfigStore.hpp"
#include "core/Encoding.hpp"
#include "core/Log.hpp"
#include "core/PathUtil.hpp"
#include "core/StringUtil.hpp"
#include "core/ThreadPool.hpp"
#include "intelligence/LspProtocol.hpp"
#include "intelligence/LspTypes.hpp"
#include "platform/ProcessRunner.hpp"
#include "security/Limits.hpp"
#include "security/SanitizedLogger.hpp"

#pragma warning(push)
#pragma warning(disable : 4244 4267 4456 4458 4459 4611 4820)
#include <nlohmann/json.hpp>
#pragma warning(pop)

namespace npide {
namespace {

namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;
using json = nlohmann::json;

constexpr int kLspContentModified = -32801;
constexpr int kLspMethodNotFound = -32601;

// LSP 3.17 standard semantic token types / modifiers. Advertising the complete
// standard legend is mandatory for servers that only return tokens for legend
// entries the client declared; the previous empty array silently disabled
// semantic colouring (XREF-R8-02 / T2.6).
constexpr const char* kSemanticTokenTypes[] = {
    "namespace", "type",      "class",       "enum",      "interface", "struct",
    "typeParameter", "parameter", "variable", "property",  "enumMember", "event",
    "function",  "method",    "macro",       "keyword",   "modifier",   "comment",
    "string",    "number",    "regexp",      "operator",  "decorator"};
constexpr const char* kSemanticTokenModifiers[] = {
    "declaration", "definition", "readonly",   "static",     "deprecated",
    "abstract",    "async",      "modification", "documentation", "defaultLibrary"};

json stringArray(const char* const* values, std::size_t count) {
    json array = json::array();
    for (std::size_t i = 0; i < count; ++i) array.push_back(values[i]);
    return array;
}

std::string pathToUtf8(const fs::path& value) {
    return path::PathToUtf8(value);
}

json positionJson(std::size_t line, std::size_t character) {
    json value = json::object();
    value["line"] = line;
    value["character"] = character;
    return value;
}

json rangeJson(const LspRange& range) {
    json value = json::object();
    value["start"] = positionJson(range.start.line, range.start.character);
    value["end"] = positionJson(range.end.line, range.end.character);
    return value;
}

// T2.2 / SR-21 (LSP-R9-02): the v1.3.0 list stripped PATHEXT/COMSPEC/HOME from
// every server child, so rust-analyzer could not find its rustup toolchain and
// gopls / csharp-ls / pyright / clangd failed on missing profile variables.
// Keep the full documented core environment for LSP children.
std::vector<std::string> minimalEnvironmentKeys() {
    return {"PATH",
            "PATHEXT",
            "COMSPEC",
            "SystemRoot",
            "windir",
            "SystemDrive",
            "OS",
            "TEMP",
            "TMP",
            "USERPROFILE",
            "USERNAME",
            "HOMEDRIVE",
            "HOMEPATH",
            "HOME",
            "APPDATA",
            "LOCALAPPDATA",
            "ProgramData",
            "ProgramFiles",
            "ProgramFiles(x86)",
            "ProgramW6432",
            "NUMBER_OF_PROCESSORS",
            "PROCESSOR_ARCHITECTURE",
            "PROCESSOR_IDENTIFIER",
            // Language / package-manager toolchain anchors (RAC-65).
            "CARGO_HOME",
            "RUSTUP_HOME",
            "GOPATH",
            "GOROOT",
            "DOTNET_ROOT",
            "DOTNET_CLI_HOME",
            "NUGET_PACKAGES",
            "VIRTUAL_ENV",
            "CONDA_PREFIX",
            "PYTHONPATH",
            "PYTHONHOME",
            "NODE_PATH",
            "NVM_HOME",
            "NVM_SYMLINK",
            "MSYS2_ROOT",
            "LUA_PATH",
            "LUA_CPATH"};
}

std::vector<std::pair<std::string, std::string>> minimalEnvironment() {
    std::vector<std::pair<std::string, std::string>> result;
    const std::vector<std::string> keys = minimalEnvironmentKeys();
    for (const auto& entry : captureCurrentEnvironment()) {
        for (const std::string& key : keys) {
            if (str::EqualsI(entry.first, key)) {
                result.push_back(entry);
                break;
            }
        }
    }
    return result;
}

}  // namespace

const char* ToString(LspServerState state) {
    switch (state) {
        case LspServerState::Stopped:
            return "stopped";
        case LspServerState::Starting:
            return "starting";
        case LspServerState::Ready:
            return "ready";
        case LspServerState::Failed:
            return "failed";
        case LspServerState::CircuitOpen:
            return "circuit-open";
        default:
            return "stopped";
    }
}

struct LspClient::Impl {
    explicit Impl(ThreadPool& threadPool) : pool(threadPool) {}

    ThreadPool& pool;
    LspServerConfig config;
    std::unique_ptr<ProcessRunner::AsyncJob> job;

    mutable std::mutex writeMutex;
    // ProcessRunner may deliver stdout chunks from several pool threads; the
    // FrameDecoder owns a std::string and is not thread safe, so append+decode
    // must be serialised (ASan container-overflow / data race fix).
    mutable std::mutex decoderMutex;
    lsp::FrameDecoder decoder;

    std::atomic<LspServerState> state{LspServerState::Stopped};
    mutable std::mutex statusMutex;
    std::string status = "未启动";

    // T2.1 / LSP-R11-01 / SR-28 / RAC-88: one guard owns both the child
    // generation (bumped by start() and stop()) and the `stopping` flag, so the
    // bump happens before the new session starts accepting exits. Async
    // ProcessRunner callbacks carry the generation they were created for; a late
    // exit/output from a previous child is then classified as stale and can
    // never mis-report a crash or inflate the breaker of the new session.
    lsp::ProcessGeneration generations;
    std::atomic<bool> circuitOpen{false};
    mutable std::mutex crashMutex;
    std::vector<Clock::time_point> crashTimes;

    std::atomic<int> nextId{1};
    // LSP-R12-01 / SR-30 / RAC-96: the ProcessRunner read thread may deliver the
    // `initialize` response as soon as it starts, so this id must be published
    // with store() BEFORE the child is started and only read with load() from
    // handleResponse(). A plain `int` written after start() was a write/read race
    // (the reader could compare a stale 0 and drop the handshake response).
    std::atomic<int> initializeId{0};
    mutable std::mutex pendingMutex;
    std::map<int, RawResponseCallback> pending;

    mutable std::mutex docsMutex;
    std::map<std::string, std::string> documents;  // uri -> latest UTF-8 text
    // T2.3 / BR-73: the exact set of uris whose didOpen reached the wire. The
    // 400 ms external-change poll re-enters openDocument repeatedly while the
    // server warms up; without this set every poll re-sent didOpen and made
    // servers rebuild their state / re-publish diagnostics in a loop.
    std::set<std::string> openedOnWire;  // guarded by docsMutex

    // T2.3 / BR-73 (LSP-R9-03): stderr is no longer discarded. A capped ring
    // buffer keeps the newest sanitized lines for the diagnostics panel, and
    // only the first few lines are forwarded to the redacting logger so a
    // chatty server cannot flood the log inside one process.
    mutable std::mutex stderrMutex;
    std::string stderrTail;
    std::size_t stderrLoggedBytes = 0;
    std::size_t stderrDroppedBytes = 0;

    void recordStderr(std::string_view chunk) {
        std::string tail;
        std::size_t forwardBytes = 0;
        {
            std::lock_guard<std::mutex> lock(stderrMutex);
            stderrTail.append(chunk);
            constexpr std::size_t kTailLimit = 4096;
            if (stderrTail.size() > kTailLimit) {
                const std::size_t drop = stderrTail.size() - kTailLimit;
                stderrTail.erase(0, drop);
                stderrDroppedBytes += drop;
            }
            constexpr std::size_t kLogForwardLimit = 8 * 1024;
            if (stderrLoggedBytes < kLogForwardLimit) {
                forwardBytes = std::min(kLogForwardLimit - stderrLoggedBytes, chunk.size());
                stderrLoggedBytes += forwardBytes;
                tail.assign(chunk.substr(0, forwardBytes));
            }
        }
        if (forwardBytes == 0) return;
        std::string line;
        line.reserve(tail.size());
        for (const char c : tail) {
            if (c == '\r') continue;
            line.push_back(c == '\n' ? ' ' : c);
        }
        if (line.empty()) return;
        Log::warn("lsp", "server stderr: " + SanitizedLogger::sanitize(line));
    }

    std::string stderrSummary() const {
        std::lock_guard<std::mutex> lock(stderrMutex);
        return stderrTail;
    }

    // didOpen / didChange arriving while the initialize handshake is still in
    // flight must be delayed: per LSP spec no document notification may be sent
    // before `initialized`. They are replayed once the server becomes Ready.
    struct PendingOpen {
        std::string languageId;
        std::string text;
        int version = 0;
    };
    std::map<std::string, PendingOpen> pendingOpens;  // guarded by docsMutex

    mutable std::mutex callbackMutex;
    DiagnosticsCallback diagnosticsCallback;
    StateCallback stateCallback;

    std::mutex legendMutex;
    std::vector<std::string> semanticTokenLegend;

    void setState(LspServerState newState, std::string message) {
        state.store(newState);
        StateCallback callback;
        {
            std::lock_guard<std::mutex> lock(statusMutex);
            status = std::move(message);
        }
        {
            std::lock_guard<std::mutex> lock(callbackMutex);
            callback = stateCallback;
        }
        if (callback) callback(newState, statusText());
    }

    std::string statusText() const {
        std::lock_guard<std::mutex> lock(statusMutex);
        return status;
    }

    void storeDocument(const std::string& uri, std::string_view text) {
        std::lock_guard<std::mutex> lock(docsMutex);
        documents[uri] = std::string(text);
    }

    std::string documentText(const std::string& uri) const {
        std::lock_guard<std::mutex> lock(docsMutex);
        const auto found = documents.find(uri);
        return found == documents.end() ? std::string() : found->second;
    }

    void sendDidOpen(const std::string& uri, const PendingOpen& open) {
        {
            // T2.3: remember the wire-open so repeated warm-up polls never send
            // a second didOpen for the same uri.
            std::lock_guard<std::mutex> lock(docsMutex);
            openedOnWire.insert(uri);
        }
        json params = json::object();
        json document = json::object();
        document["uri"] = uri;
        document["languageId"] = open.languageId;
        document["version"] = open.version;
        document["text"] = open.text;
        params["textDocument"] = std::move(document);
        send(lsp::makeNotification("textDocument/didOpen", params.dump()));
    }

    void queueOpen(const std::string& uri, std::string languageId, std::string_view text, int version) {
        std::lock_guard<std::mutex> lock(docsMutex);
        PendingOpen& open = pendingOpens[uri];
        open.languageId = std::move(languageId);
        open.text = std::string(text);
        open.version = version;
    }

    // Replays queued didOpen notifications once the initialize handshake has
    // completed (called from the Ready transition, before user requests).
    void flushPendingOpens() {
        std::map<std::string, PendingOpen> queued;
        {
            std::lock_guard<std::mutex> lock(docsMutex);
            queued.swap(pendingOpens);
        }
        for (const auto& entry : queued) sendDidOpen(entry.first, entry.second);
    }

    bool send(const std::string& jsonText) {
        std::lock_guard<std::mutex> lock(writeMutex);
        if (!job || !job->valid()) return false;
        return job->writeStdin(lsp::encodeFrame(jsonText));
    }

    void requestRaw(const std::string& method, const std::string& paramsJson, RawResponseCallback callback) {
        // Requests are only valid after `initialize` completed; queueing them
        // would violate the protocol, so fail them fast instead of hanging.
        if (state.load() != LspServerState::Ready) {
            if (callback) callback(std::string(), false);
            return;
        }
        const int id = nextId.fetch_add(1);
        {
            std::lock_guard<std::mutex> lock(pendingMutex);
            pending[id] = std::move(callback);
        }
        if (!send(lsp::makeRequest(id, method, paramsJson))) {
            RawResponseCallback failed;
            {
                std::lock_guard<std::mutex> lock(pendingMutex);
                const auto found = pending.find(id);
                if (found != pending.end()) {
                    failed = std::move(found->second);
                    pending.erase(found);
                }
            }
            if (failed) failed(std::string(), false);
        }
    }

    void failPending() {
        std::map<int, RawResponseCallback> callbacks;
        {
            std::lock_guard<std::mutex> lock(pendingMutex);
            callbacks.swap(pending);
        }
        for (auto& entry : callbacks) {
            if (entry.second) entry.second(std::string(), false);
        }
    }

    void handleResponse(const lsp::Message& message) {
        RawResponseCallback callback;
        {
            std::lock_guard<std::mutex> lock(pendingMutex);
            const auto found = pending.find(message.id);
            if (found != pending.end()) {
                callback = std::move(found->second);
                pending.erase(found);
            }
        }
        const bool ok = message.kind == lsp::MessageKind::Response;
        // LSP-R12-01: acquire-read of the id that start() stored before spawning
        // the read thread; never touch the member non-atomically here.
        if (message.id == initializeId.load(std::memory_order_acquire)) {
            const LspServerState current = state.load();
            if (current == LspServerState::Failed || current == LspServerState::Stopped ||
                current == LspServerState::CircuitOpen) {
                // The process already died / was stopped: a late initialize
                // response must not resurrect the client.
                return;
            }
            if (!ok) {
                setState(LspServerState::Failed, "LSP initialize 失败：" + message.errorMessage);
                failPending();
                return;
            }
            const std::vector<std::string> legend = lsp::parseSemanticTokenLegend(message.result);
            {
                std::lock_guard<std::mutex> lock(legendMutex);
                semanticTokenLegend = legend;
            }
            // T2.6 / SR-18: complete the whole handshake on the wire BEFORE the
            // client is published as Ready. The old order (Ready -> initialized
            // -> flushPendingOpens) let requests / didOpen race in between and
            // violated the LSP "no document notification before initialized"
            // rule.
            send(lsp::makeNotification("initialized", "{}"));
            json settings = json::object();
            if (!config.workspaceConfigurationJson.empty()) {
                json parsed = json::parse(config.workspaceConfigurationJson, nullptr, false);
                if (!parsed.is_discarded()) settings = std::move(parsed);
            }
            json didChangeConfiguration = json::object();
            didChangeConfiguration["settings"] = settings;
            send(lsp::makeNotification("workspace/didChangeConfiguration", didChangeConfiguration.dump()));
            // Replay every didOpen queued while Starting. The final empty check
            // and the Ready store share docsMutex, so a concurrent didOpen is
            // either flushed first or observes Ready and sends directly.
            for (;;) {
                flushPendingOpens();
                std::lock_guard<std::mutex> lock(docsMutex);
                if (!pendingOpens.empty()) continue;
                state.store(LspServerState::Ready);
                break;
            }
            setState(LspServerState::Ready, std::string("就绪（") + config.languageToken + "）");
            return;
        }
        if (callback) callback(ok ? message.result : std::string(), ok);
    }

    void handleServerRequest(const lsp::Message& message) {
        if (message.method == "workspace/configuration") {
            json settings = json::object();
            if (!config.workspaceConfigurationJson.empty()) {
                json parsed = json::parse(config.workspaceConfigurationJson, nullptr, false);
                if (!parsed.is_discarded()) settings = std::move(parsed);
            }
            std::size_t items = 1;
            const json params = json::parse(message.params, nullptr, false);
            if (!params.is_discarded() && params.is_object() && params.contains("items") &&
                params["items"].is_array()) {
                items = params["items"].size();
            }
            json values = json::array();
            for (std::size_t i = 0; i < items; ++i) values.push_back(settings);
            send(lsp::makeResultForRequest(message, values.dump()));
            return;
        }
        if (message.method == "workspace/workspaceFolders") {
            // T2.1 / SR-20: answer with the real workspace folders instead of a
            // hard-coded `null`. The v1.3.0 client advertised
            // `workspace.workspaceFolders = true` and then always returned null,
            // so servers that indexed per folder refused to open the project.
            json folders = json::array();
            if (!config.rootUri.empty()) {
                json folder = json::object();
                folder["uri"] = config.rootUri;
                folder["name"] = "workspace";
                folders.push_back(std::move(folder));
            }
            if (folders.empty()) {
                send(lsp::makeResultForRequest(message, "null"));
            } else {
                send(lsp::makeResultForRequest(message, folders.dump()));
            }
            return;
        }
        if (message.method == "client/registerCapability" || message.method == "client/unregisterCapability" ||
            message.method == "window/workDoneProgress/create" ||
            message.method == "window/showMessageRequest" ||
            message.method == "workspace/codeLens/refresh" ||
            message.method == "workspace/inlayHint/refresh" ||
            message.method == "workspace/semanticTokens/refresh") {
            send(lsp::makeResultForRequest(message, "null"));
            return;
        }
        // T2.1: echo the request id type (integer incl. 0 / string).
        send(lsp::makeErrorForRequest(message, kLspMethodNotFound, "method not supported"));
    }

    void handleNotification(const lsp::Message& message) {
        if (message.method == "textDocument/publishDiagnostics") {
            std::string uri;
            std::vector<LspDiagnostic> diagnostics;
            lsp::parseDiagnosticsParams(message.params, &uri, &diagnostics);
            DiagnosticsCallback callback;
            {
                std::lock_guard<std::mutex> lock(callbackMutex);
                callback = diagnosticsCallback;
            }
            if (callback && !uri.empty()) callback(uri, std::move(diagnostics));
        }
    }

    void handleMessage(const std::string& body) {
        const lsp::Message message = lsp::parseMessage(body);
        switch (message.kind) {
            case lsp::MessageKind::Response:
            case lsp::MessageKind::ErrorResponse:
                handleResponse(message);
                break;
            case lsp::MessageKind::ServerRequest:
                handleServerRequest(message);
                break;
            case lsp::MessageKind::Notification:
                handleNotification(message);
                break;
            default:
                break;
        }
    }

    void onOutput(std::string_view chunk, bool isStderr) {
        // T2.3 / BR-73: stderr used to be dropped with `if (isStderr) return;`.
        // It is now sanitized into a capped ring buffer + the redacting logger so
        // "LSP 未连接" always has a diagnosable cause in the panel.
        if (isStderr) {
            recordStderr(chunk);
            return;
        }
        // Serialise the complete decode loop: concurrent DeliverChunk callbacks
        // used to mutate the same std::string from multiple pool threads.
        // handleMessage only posts callbacks / writes stdin (writeMutex), so it
        // cannot re-enter onOutput or take decoderMutex again.
        std::lock_guard<std::mutex> lock(decoderMutex);
        decoder.append(chunk);
        std::string body;
        while (decoder.next(body)) {
            handleMessage(body);
        }
    }

    void onExit(const ProcessResult& result, bool deliberateStop) {
        // T2.1 / LSP-R11-01: a deliberately cancelled child is never a crash.
        // The generation check in the pool callback already dropped stale exits;
        // this guard makes sure a cancellation that races the restart (or an
        // exit that arrives after `stopping` was optimistically cleared) still
        // publishes Stopped instead of Failed / CircuitOpen.
        if (deliberateStop || result.cancelled || generations.stopping()) {
            setState(LspServerState::Stopped, "已停止");
            failPending();
            {
                std::lock_guard<std::mutex> lock(docsMutex);
                documents.clear();
                pendingOpens.clear();
                openedOnWire.clear();
            }
            return;
        }
        int crashes = 0;
        {
            std::lock_guard<std::mutex> lock(crashMutex);
            const auto now = Clock::now();
            crashTimes.erase(std::remove_if(crashTimes.begin(), crashTimes.end(),
                                            [now](const Clock::time_point& time) {
                                                return now - time > std::chrono::milliseconds(
                                                                         limits::kLspCrashCircuitWindowMs);
                                            }),
                             crashTimes.end());
            crashTimes.push_back(now);
            crashes = static_cast<int>(crashTimes.size());
        }
        failPending();
        // T2.3 / BR-73: a dead server has no open documents any more. Clearing
        // both maps is what allows the manager to reopen every tab and lets a
        // restarted client start from a clean wire state.
        {
            std::lock_guard<std::mutex> lock(docsMutex);
            documents.clear();
            pendingOpens.clear();
            openedOnWire.clear();
        }
        if (crashes >= limits::kLspCrashCircuitThreshold) {
            circuitOpen.store(true);
            setState(LspServerState::CircuitOpen,
                     "LSP 在 60 秒内异常退出 " + std::to_string(crashes) + " 次，已熔断停止拉起");
            return;
        }
        std::string reason = "LSP 进程退出";
        if (!result.error.empty()) reason += "：" + result.error;
        setState(LspServerState::Failed, reason);
    }
};

LspClient::LspClient(ThreadPool& pool) : impl_(std::make_shared<Impl>(pool)) {}

LspClient::~LspClient() { stop(); }

bool LspClient::start(const LspServerConfig& config, std::string* error) {
    if (impl_->circuitOpen.load()) {
        // RSK-05: once 3 crashes were observed in the 60 s window the breaker
        // stays open; the caller must fall back to the local Tree-sitter path.
        if (error != nullptr) {
            *error = "LSP 已熔断（60 秒内异常退出 3 次），拒绝再次拉起";
        }
        impl_->setState(LspServerState::CircuitOpen, impl_->statusText());
        return false;
    }
    if (impl_->job) stop();
    if (config.executable.empty()) {
        if (error != nullptr) *error = "LSP 可执行文件为空";
        return false;
    }
    std::error_code fileError;
    if (!fs::is_regular_file(config.executable, fileError)) {
        if (error != nullptr) *error = "LSP 可执行文件不存在：" + pathToUtf8(config.executable);
        return false;
    }
    impl_->config = config;
    // T2.1 / LSP-R11-01 / SR-28: bump the generation BEFORE re-arming the
    // session. The v1.4.1 order (clear `stopping` here, bump ~35 lines later)
    // left a window in which a late exit from the previous child passed the
    // generation check and was counted as a crash of this new session.
    const std::uint64_t generation = impl_->generations.begin();
    {
        // LSP-R12-01 / SR-30 / RAC-96: the decoder is shared with onOutput(),
        // which ProcessRunner may call from pool threads. Reset it under the same
        // decoderMutex so a late callback can never observe a torn FrameDecoder.
        std::lock_guard<std::mutex> lock(impl_->decoderMutex);
        impl_->decoder.reset();
    }
    {
        // A fresh child process has no open documents: never replay the previous
        // session's didOpen bookkeeping into the new process.
        std::lock_guard<std::mutex> lock(impl_->docsMutex);
        impl_->documents.clear();
        impl_->pendingOpens.clear();
        impl_->openedOnWire.clear();
    }

    ProcessOptions options;
    options.executable = pathToUtf8(config.executable);
    options.arguments = config.arguments;
    // T2.6 follow-up / RAC-58: a resolved npm shim passes the shim directory so
    // the child keeps the original working-directory semantics.
    const fs::path workingDirectory =
        config.workingDirectory.empty() ? config.executable.parent_path() : config.workingDirectory;
    options.workingDirectory = workingDirectory.empty() ? std::string() : pathToUtf8(workingDirectory);
    options.environmentBlock = minimalEnvironment();
    options.inheritParentEnvironment = false;
    options.hideWindow = true;
    options.interactiveStdin = true;
    options.captureStdout = true;
    options.captureStderr = true;
    options.mergeStderrIntoStdout = false;
    options.timeoutMs = 0;
    options.memoryLimitMb =
        config.memoryLimitMb == 0 ? limits::kLspMemorySoftLimitMb : static_cast<std::uint32_t>(config.memoryLimitMb);

    impl_->setState(LspServerState::Starting, "启动中：" + config.languageToken);
    // LSP-R10-01 / T0.2 + T2.1 / LSP-R11-01: the callbacks below capture a
    // weak_ptr + the generation `begin()` allocated above instead of a raw
    // Impl*, so (a) destroying the client is never a use-after-free and (b) an
    // exit that arrives after a restart is classified as stale.
    // LSP-R12-01 / SR-30 / RAC-96: allocate and publish the initialize request id
    // BEFORE ProcessRunner::start() spawns the reader thread. The previous order
    // wrote the plain int after start(), racing with handleResponse() on the
    // thread pool (a stale/missing id dropped the handshake response).
    const int initializeId = impl_->nextId.fetch_add(1);
    impl_->initializeId.store(initializeId, std::memory_order_release);
    const std::weak_ptr<Impl> weakImpl = impl_;
    impl_->job = ProcessRunner::start(
        options,
        [weakImpl, generation](std::string_view chunk, bool isStderr) {
            const std::shared_ptr<Impl> impl = weakImpl.lock();
            if (!impl) return;
            if (impl->generations.current() != generation) return;
            impl->onOutput(chunk, isStderr);
        },
        [weakImpl, generation](const ProcessResult& result) {
            const std::shared_ptr<Impl> impl = weakImpl.lock();
            if (!impl) return;
            // T2.1 / SR-28: a late exit from a previous generation must not
            // touch the current session's documents, pending requests or
            // breaker state; a cancelled current child is a deliberate stop.
            const auto disposition =
                impl->generations.classifyExit(generation, result.cancelled);
            if (disposition == lsp::ProcessGeneration::ExitDisposition::Stale) return;
            impl->onExit(result,
                         disposition == lsp::ProcessGeneration::ExitDisposition::Stopped);
        },
        impl_->pool);
    if (!impl_->job || !impl_->job->valid()) {
        impl_->job.reset();
        impl_->setState(LspServerState::Failed, "LSP 进程启动失败");
        if (error != nullptr) *error = "LSP 进程启动失败";
        return false;
    }

    if (!impl_->send(lsp::makeRequest(initializeId, "initialize",
                                      makeInitializeParamsJson(config)))) {
        stop();
        if (error != nullptr) *error = "无法写入 LSP 进程 stdin";
        return false;
    }
    return true;
}

std::string LspClient::makeInitializeParamsJson(const LspServerConfig& config) {
    json initializationOptions = json::object();
    if (!config.initializationOptionsJson.empty()) {
        json parsed = json::parse(config.initializationOptionsJson, nullptr, false);
        if (!parsed.is_discarded()) initializationOptions = std::move(parsed);
    }
    json params = json::object();
    params["processId"] = nullptr;
    json clientInfo = json::object();
    clientInfo["name"] = "NotePad-LiteIDE";
    clientInfo["version"] = NPIDE_VERSION_STRING;
    params["clientInfo"] = std::move(clientInfo);
    // T2.1 / SR-20: a single file opened outside any project MUST send a legal
    // `rootUri: null`. The v1.3.0 LspManager built "file:///" from an empty
    // path, which every server rejected as an invalid project root.
    if (config.rootUri.empty()) {
        params["rootUri"] = nullptr;
    } else {
        params["rootUri"] = config.rootUri;
    }
    params["initializationOptions"] = std::move(initializationOptions);
    params["trace"] = "off";
    if (config.rootUri.empty()) {
        // No workspace folder to announce (per spec: WorkspaceFolder[] | null).
        params["workspaceFolders"] = nullptr;
    } else {
        json workspaceFolders = json::array();
        json folder = json::object();
        folder["uri"] = config.rootUri;
        folder["name"] = "workspace";
        workspaceFolders.push_back(std::move(folder));
        params["workspaceFolders"] = std::move(workspaceFolders);
    }

    json capabilities = json::object();
    json textDocument = json::object();
    json synchronization = json::object();
    synchronization["dynamicRegistration"] = false;
    synchronization["didSave"] = true;
    synchronization["willSave"] = false;
    textDocument["synchronization"] = std::move(synchronization);
    json completion = json::object();
    json completionItem = json::object();
    completionItem["snippetSupport"] = true;
    completionItem["documentationFormat"] = json::array({"markdown", "plaintext"});
    completion["completionItem"] = std::move(completionItem);
    textDocument["completion"] = std::move(completion);
    json hover = json::object();
    hover["contentFormat"] = json::array({"markdown", "plaintext"});
    textDocument["hover"] = std::move(hover);
    textDocument["definition"] = json::object();
    textDocument["signatureHelp"] = json::object();
    json codeAction = json::object();
    codeAction["codeActionLiteralSupport"] =
        json::object({{"codeActionKind", json::object({{"valueSet", json::array()}})}});
    textDocument["codeAction"] = std::move(codeAction);
    json semanticTokens = json::object();
    semanticTokens["requests"] = json::object({{"full", true}});
    // T2.6 / SR-18: advertise the complete standard legend instead of empty
    // arrays, otherwise compatible servers return no tokens at all.
    semanticTokens["tokenTypes"] =
        stringArray(kSemanticTokenTypes, std::size(kSemanticTokenTypes));
    semanticTokens["tokenModifiers"] =
        stringArray(kSemanticTokenModifiers, std::size(kSemanticTokenModifiers));
    semanticTokens["formats"] = json::array({"relative"});
    textDocument["semanticTokens"] = std::move(semanticTokens);
    json publishDiagnostics = json::object();
    publishDiagnostics["relatedInformation"] = true;
    textDocument["publishDiagnostics"] = std::move(publishDiagnostics);
    capabilities["textDocument"] = std::move(textDocument);
    json workspace = json::object();
    workspace["configuration"] = true;
    workspace["workspaceFolders"] = true;
    capabilities["workspace"] = std::move(workspace);
    params["capabilities"] = std::move(capabilities);
    return params.dump();
}

void LspClient::stop() {
    // T2.1 / LSP-R11-01 / SR-28 / RAC-88: retire the generation before the child
    // is killed/joined. Any exit callback still queued on the pool is then
    // classified as stale instead of marking the session Failed (the state is
    // published below by stop() itself).
    impl_->generations.retire();
    if (impl_->job) {
        // Ask the server to exit on stdin EOF, then immediately terminate the
        // whole Job Object tree. Never wait for a natural exit (LuaLS spawns a
        // Lua interpreter child; a busy server would otherwise survive stop).
        impl_->job->closeStdin();
        impl_->job->cancel();
        impl_->job.reset();  // joins reader threads before touching the decoder
    }
    {
        std::lock_guard<std::mutex> lock(impl_->decoderMutex);
        impl_->decoder.reset();
    }
    impl_->failPending();
    {
        std::lock_guard<std::mutex> lock(impl_->docsMutex);
        impl_->pendingOpens.clear();
    }
    impl_->setState(LspServerState::Stopped, "已停止");
}

LspServerState LspClient::state() const { return impl_->state.load(); }

std::string LspClient::statusText() const { return impl_->statusText(); }

bool LspClient::ready() const { return impl_->state.load() == LspServerState::Ready; }

void LspClient::setDiagnosticsCallback(DiagnosticsCallback callback) {
    std::lock_guard<std::mutex> lock(impl_->callbackMutex);
    impl_->diagnosticsCallback = std::move(callback);
}

void LspClient::setStateCallback(StateCallback callback) {
    std::lock_guard<std::mutex> lock(impl_->callbackMutex);
    impl_->stateCallback = std::move(callback);
}

void LspClient::didOpen(const std::string& uri, const std::string& languageId, std::string_view text,
                        int version) {
    impl_->storeDocument(uri, text);
    {
        // The state check and the queue insert are atomic w.r.t. the Ready
        // publication (handleResponse holds docsMutex when it flips Ready), so
        // a didOpen can never be queued after the final flush.
        std::lock_guard<std::mutex> lock(impl_->docsMutex);
        if (impl_->state.load() != LspServerState::Ready) {
            Impl::PendingOpen& open = impl_->pendingOpens[uri];
            open.languageId = languageId;
            open.text = std::string(text);
            open.version = version;
            return;
        }
        // T2.3 / BR-73: idempotent didOpen. The 400 ms warm-up poll calls
        // openDocument repeatedly; a duplicate didOpen would reset the server
        // document state and re-run the full diagnostics pass every time.
        if (impl_->openedOnWire.count(uri) != 0) return;
    }
    Impl::PendingOpen open;
    open.languageId = languageId;
    open.text = std::string(text);
    open.version = version;
    impl_->sendDidOpen(uri, open);
}

void LspClient::didChange(const std::string& uri, std::string_view text, int version) {
    impl_->storeDocument(uri, text);
    {
        std::lock_guard<std::mutex> lock(impl_->docsMutex);
        if (impl_->state.load() != LspServerState::Ready) {
            // T2.3: while Starting, coalesce every edit into the queued didOpen
            // (one full-text didOpen on Ready) instead of losing the changes.
            const auto found = impl_->pendingOpens.find(uri);
            if (found != impl_->pendingOpens.end()) {
                found->second.text = std::string(text);
                found->second.version = version;
            }
            return;
        }
        if (impl_->openedOnWire.count(uri) == 0) return;
    }
    json params = json::object();
    json identifier = json::object();
    identifier["uri"] = uri;
    identifier["version"] = version;
    params["textDocument"] = std::move(identifier);
    json changes = json::array();
    json change = json::object();
    change["text"] = std::string(text);
    changes.push_back(std::move(change));
    params["contentChanges"] = std::move(changes);
    impl_->send(lsp::makeNotification("textDocument/didChange", params.dump()));
}

void LspClient::didClose(const std::string& uri) {
    bool wasOpen = false;
    {
        std::lock_guard<std::mutex> lock(impl_->docsMutex);
        wasOpen = impl_->openedOnWire.erase(uri) != 0;
        impl_->documents.erase(uri);
        impl_->pendingOpens.erase(uri);
    }
    if (!wasOpen || impl_->state.load() != LspServerState::Ready) return;
    json params = json::object();
    json document = json::object();
    document["uri"] = uri;
    params["textDocument"] = std::move(document);
    impl_->send(lsp::makeNotification("textDocument/didClose", params.dump()));
}

void LspClient::didSave(const std::string& uri) {
    // T2.3 / BR-73: didSave is a real document-sync event now (Ctrl+S must
    // trigger a fresh diagnostics pass). Only valid for a document the server
    // actually knows about and only after Ready.
    {
        std::lock_guard<std::mutex> lock(impl_->docsMutex);
        if (impl_->state.load() != LspServerState::Ready) return;
        if (impl_->openedOnWire.count(uri) == 0) return;
    }
    json params = json::object();
    json document = json::object();
    document["uri"] = uri;
    params["textDocument"] = std::move(document);
    impl_->send(lsp::makeNotification("textDocument/didSave", params.dump()));
}

void LspClient::resetCircuit() {
    impl_->circuitOpen.store(false);
    {
        std::lock_guard<std::mutex> lock(impl_->crashMutex);
        impl_->crashTimes.clear();
    }
    if (impl_->state.load() == LspServerState::CircuitOpen) {
        impl_->setState(LspServerState::Stopped, "熔断已重置");
    }
}

std::string LspClient::recentStderr() const { return impl_->stderrSummary(); }

void LspClient::requestCompletion(const std::string& uri, std::size_t line, std::size_t utf16Char,
                                  CompletionCallback callback) {
    json params = json::object();
    json document = json::object();
    document["uri"] = uri;
    params["textDocument"] = std::move(document);
    params["position"] = positionJson(line, utf16Char);
    params["context"] = json::object({{"triggerKind", 1}});
    impl_->requestRaw("textDocument/completion", params.dump(),
                      [callback = std::move(callback)](const std::string& result, bool ok) {
                          if (callback) callback(ok ? lsp::parseCompletionResult(result) : std::vector<LspCompletionEntry>{});
                      });
}

void LspClient::requestDefinition(const std::string& uri, std::size_t line, std::size_t utf16Char,
                                  LocationsCallback callback) {
    json params = json::object();
    json document = json::object();
    document["uri"] = uri;
    params["textDocument"] = std::move(document);
    params["position"] = positionJson(line, utf16Char);
    impl_->requestRaw("textDocument/definition", params.dump(),
                      [callback = std::move(callback)](const std::string& result, bool ok) {
                          if (callback) callback(ok ? lsp::parseLocations(result) : std::vector<LspLocation>{});
                      });
}

void LspClient::requestReferences(const std::string& uri, std::size_t line, std::size_t utf16Char,
                                  bool includeDeclaration, LocationsCallback callback) {
    json params = json::object();
    json document = json::object();
    document["uri"] = uri;
    params["textDocument"] = std::move(document);
    params["position"] = positionJson(line, utf16Char);
    json context = json::object();
    context["includeDeclaration"] = includeDeclaration;
    params["context"] = std::move(context);
    impl_->requestRaw("textDocument/references", params.dump(),
                      [callback = std::move(callback)](const std::string& result, bool ok) {
                          if (callback) callback(ok ? lsp::parseLocations(result)
                                                    : std::vector<LspLocation>{});
                      });
}

void LspClient::requestHover(const std::string& uri, std::size_t line, std::size_t utf16Char,
                             HoverCallback callback) {
    json params = json::object();
    json document = json::object();
    document["uri"] = uri;
    params["textDocument"] = std::move(document);
    params["position"] = positionJson(line, utf16Char);
    impl_->requestRaw("textDocument/hover", params.dump(),
                      [callback = std::move(callback)](const std::string& result, bool ok) {
                          if (callback) callback(ok ? lsp::parseHover(result) : LspHover{});
                      });
}

void LspClient::requestSignatureHelp(const std::string& uri, std::size_t line, std::size_t utf16Char,
                                     SignatureCallback callback) {
    json params = json::object();
    json document = json::object();
    document["uri"] = uri;
    params["textDocument"] = std::move(document);
    params["position"] = positionJson(line, utf16Char);
    impl_->requestRaw("textDocument/signatureHelp", params.dump(),
                      [callback = std::move(callback)](const std::string& result, bool ok) {
                          if (callback) callback(ok ? lsp::parseSignatureHelp(result) : SignatureHelp{});
                      });
}

void LspClient::requestCodeActions(const std::string& uri, const LspRange& range,
                                   const std::vector<LspDiagnostic>& diagnostics,
                                   CodeActionsCallback callback) {
    json params = json::object();
    json document = json::object();
    document["uri"] = uri;
    params["textDocument"] = std::move(document);
    params["range"] = rangeJson(range);
    json context = json::object();
    json diagnosticsJson = json::array();
    for (const LspDiagnostic& diagnostic : diagnostics) {
        json item = json::object();
        item["range"] = rangeJson(diagnostic.range);
        item["severity"] = diagnostic.severity;
        item["message"] = diagnostic.message;
        if (!diagnostic.source.empty()) item["source"] = diagnostic.source;
        if (!diagnostic.code.empty()) item["code"] = diagnostic.code;
        diagnosticsJson.push_back(std::move(item));
    }
    context["diagnostics"] = std::move(diagnosticsJson);
    params["context"] = std::move(context);
    const std::string documentText = impl_->documentText(uri);
    impl_->requestRaw(
        "textDocument/codeAction", params.dump(),
        [callback = std::move(callback), documentText](const std::string& result, bool ok) {
            std::vector<LspCodeAction> actions;
            if (ok) {
                std::vector<std::size_t> lineStarts;
                lineStarts.push_back(0);
                for (std::size_t i = 0; i < documentText.size(); ++i) {
                    if (documentText[i] == '\n') lineStarts.push_back(i + 1);
                }
                const auto positionToOffset = [&documentText, &lineStarts](const LspPosition& position,
                                                                           std::size_t* offset) {
                    if (position.line >= lineStarts.size()) return false;
                    const std::size_t lineStart = lineStarts[position.line];
                    std::size_t lineEnd = documentText.find('\n', lineStart);
                    if (lineEnd == std::string::npos) lineEnd = documentText.size();
                    const std::string_view lineText = std::string_view(documentText).substr(lineStart, lineEnd - lineStart);
                    *offset = lineStart + Utf16ColumnToUtf8Column(lineText, position.character);
                    return true;
                };
                for (const lsp::ProtocolCodeAction& action : lsp::parseCodeActions(result)) {
                    LspCodeAction converted;
                    converted.title = action.title;
                    converted.kind = action.kind;
                    converted.isPreferred = action.isPreferred;
                    for (const auto& change : action.edits) {
                        std::vector<TextEdit> edits;
                        for (const lsp::ProtocolTextEdit& edit : change.second) {
                            std::size_t start = 0;
                            std::size_t end = 0;
                            if (!positionToOffset(edit.range.start, &start)) continue;
                            if (!positionToOffset(edit.range.end, &end)) continue;
                            if (end < start) std::swap(start, end);
                            TextEdit textEdit;
                            textEdit.offset = start;
                            textEdit.length = end - start;
                            textEdit.text = edit.newText;
                            edits.push_back(std::move(textEdit));
                        }
                        if (!edits.empty()) converted.edits.emplace_back(change.first, std::move(edits));
                    }
                    actions.push_back(std::move(converted));
                }
            }
            if (callback) callback(std::move(actions));
        });
}

void LspClient::requestSemanticTokens(const std::string& uri, SemanticTokensCallback callback) {
    json params = json::object();
    json document = json::object();
    document["uri"] = uri;
    params["textDocument"] = std::move(document);
    std::vector<std::string> legend;
    {
        std::lock_guard<std::mutex> lock(impl_->legendMutex);
        legend = impl_->semanticTokenLegend;
    }
    impl_->requestRaw("textDocument/semanticTokens/full", params.dump(),
                      [callback = std::move(callback), legend](const std::string& result, bool ok) {
                          if (callback) {
                              callback(ok ? lsp::parseSemanticTokens(result, legend)
                                          : std::vector<LspSemanticToken>{});
                          }
                      });
}

void LspClient::request(const std::string& method, const std::string& paramsJson,
                        RawResponseCallback callback) {
    impl_->requestRaw(method, paramsJson, std::move(callback));
}

int LspClient::crashCount() const {
    std::lock_guard<std::mutex> lock(impl_->crashMutex);
    return static_cast<int>(impl_->crashTimes.size());
}

bool LspClient::circuitOpen() const { return impl_->circuitOpen.load(); }

}  // namespace npide
