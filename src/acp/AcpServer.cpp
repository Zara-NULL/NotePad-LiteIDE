// SPDX-License-Identifier: MIT
// v1.4.0 (SR-22 / ACP-R9-01): ACP server (mode B, `--acp-server`) implementation.
#include "acp/AcpServer.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <istream>
#include <memory>
#include <mutex>
#include <optional>
#include <ostream>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include "acp/AcpProtocol.hpp"
#include "acp/AcpWorkspace.hpp"
#include "core/LanguageId.hpp"
#include "core/Log.hpp"
#include "core/PathUtil.hpp"
#include "core/ThreadPool.hpp"
#include "core/Types.hpp"
#include "editor/TextDocument.hpp"
#include "intelligence/DiagnosticBus.hpp"
#include "intelligence/DocumentAnalyzer.hpp"
#include "intelligence/LanguageRegistry.hpp"
#include "intelligence/WorkspaceSymbolIndex.hpp"
#include "security/Limits.hpp"
#include "security/SanitizedLogger.hpp"

namespace npide::acp {
namespace {

std::string Sanitize(std::string_view text) { return SanitizedLogger::sanitize(text); }

const char* SeverityName(Severity severity) {
    switch (severity) {
        case Severity::Error:
            return "error";
        case Severity::Warning:
            return "warning";
        case Severity::Information:
            return "information";
        case Severity::Hint:
            return "hint";
    }
    return "error";
}

std::optional<std::string> ReadFileBounded(const std::filesystem::path& path,
                                           std::size_t maxBytes, std::string* error) {
    std::error_code ec;
    const std::uintmax_t size = std::filesystem::file_size(path, ec);
    if (ec) {
        if (error != nullptr) *error = "file does not exist or cannot be read";
        return std::nullopt;
    }
    if (size > maxBytes) {
        if (error != nullptr) *error = "file exceeds the ACP transfer limit";
        return std::nullopt;
    }
    std::ifstream input(path, std::ios::binary);
    if (!input.is_open()) {
        if (error != nullptr) *error = "file cannot be opened";
        return std::nullopt;
    }
    std::string content(static_cast<std::size_t>(size), '\0');
    if (!content.empty()) {
        input.read(content.data(), static_cast<std::streamsize>(content.size()));
        if (!input) {
            if (error != nullptr) *error = "file read failed";
            return std::nullopt;
        }
    }
    return content;
}

// v1.4.1 (ACP-R10-03 / T2.4 / RAC-76): atomic replacement. The content is
// written to a sibling temp file and swapped in with MoveFileExW, so a crash or
// a concurrent reader never observes a half-written / truncated file (the
// editor's own save path has the same guarantee).
bool WriteFile(const std::filesystem::path& path, std::string_view content,
               std::string* error) {
    std::error_code ec;
    if (std::filesystem::exists(path, ec) && std::filesystem::is_directory(path, ec)) {
        if (error != nullptr) *error = "target path is a directory";
        return false;
    }
    static std::atomic<unsigned long> counter{0};
    const std::filesystem::path directory =
        path.has_parent_path() ? path.parent_path() : std::filesystem::path(L".");
    wchar_t tempName[64] = {};
    ::swprintf_s(tempName, L".npide-acp-%lu-%lu.tmp",
                 ::GetCurrentProcessId(), counter.fetch_add(1) + 1);
    const std::filesystem::path tempPath = directory / tempName;
    {
        std::ofstream output(tempPath, std::ios::binary | std::ios::trunc);
        if (!output.is_open()) {
            if (error != nullptr) *error = "target file cannot be created";
            return false;
        }
        output.write(content.data(), static_cast<std::streamsize>(content.size()));
        output.flush();
        if (!output) {
            output.close();
            std::error_code removeError;
            std::filesystem::remove(tempPath, removeError);
            if (error != nullptr) *error = "file write failed";
            return false;
        }
    }
    if (!::MoveFileExW(tempPath.c_str(), path.c_str(),
                       MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        std::error_code removeError;
        std::filesystem::remove(tempPath, removeError);
        if (error != nullptr) *error = "file replacement failed";
        return false;
    }
    return true;
}

// JSON-RPC params validation helpers.
bool GetString(const Json& params, const char* key, std::string* out) {
    if (out == nullptr || !params.is_object()) return false;
    const auto found = params.find(key);
    if (found == params.end() || !found->is_string()) return false;
    *out = found->get<std::string>();
    return true;
}

Json PositionJson(const Position& position) {
    return Json{{"line", position.line}, {"character", position.column}};
}

Json RangeJson(const Range& range) {
    return Json{{"start", PositionJson(range.start)}, {"end", PositionJson(range.end)}};
}

}  // namespace

struct AcpServer::Impl {
    AcpServerOptions options;
    std::mutex mutex;
    bool initialized = false;
    long long nextSession = 1;
    std::unordered_map<std::string, std::string> sessions;  // sessionId -> cwd

    // Lazy workspace symbol index (only created when an agent asks for symbols).
    std::mutex indexMutex;
    std::condition_variable indexCv;
    std::unique_ptr<ThreadPool> indexPool;
    std::unique_ptr<WorkspaceSymbolIndex> index;
    bool indexStarted = false;
    bool indexDone = false;

    const std::string& WorkspaceRootUtf8() const { return options.workspaceDirectory; }

    bool EnsureWorkspaceRoot(std::string* error) const {
        if (options.workspaceDirectory.empty()) {
            if (error != nullptr) *error = "no workspace directory was selected (--acp-workspace)";
            return false;
        }
        std::error_code ec;
        if (!std::filesystem::is_directory(npide::path::PathFromUtf8(options.workspaceDirectory),
                                           ec) ||
            ec) {
            if (error != nullptr) *error = "the ACP workspace directory does not exist";
            return false;
        }
        return true;
    }

    // ---- method handlers ------------------------------------------------

    Json HandleInitialize(const Json& /*params*/) {
        initialized = true;
        Json capabilities = Json::object();
        capabilities["loadSession"] = false;
        capabilities["promptCapabilities"] = Json{
            {"image", false}, {"audio", false}, {"embeddedContext", false}};
        Json result = Json::object();
        result["protocolVersion"] = 1;
        result["agentCapabilities"] = std::move(capabilities);
        result["authMethods"] = Json::array();
        result["_meta"] = Json{{"ide", "NotePad-LiteIDE"},
                               {"workspace", Sanitize(options.workspaceDirectory)}};
        return result;
    }

    Json HandleSessionNew(const Json& params, std::string* error) {
        std::string cwd;
        if (GetString(params, "cwd", &cwd) && !cwd.empty()) {
            std::filesystem::path resolvedCwd;
            if (!ResolveWorkspacePath(npide::path::PathFromUtf8(WorkspaceRootUtf8()), cwd, &resolvedCwd, error)) {
                return Json();
            }
            std::error_code ec;
            if (!std::filesystem::is_directory(resolvedCwd, ec) || ec) {
                if (error != nullptr) *error = "session cwd is not a directory";
                return Json();
            }
        } else {
            cwd = options.workspaceDirectory;
        }
        const std::string sessionId = "npide-session-" + std::to_string(nextSession++);
        sessions.emplace(sessionId, cwd);
        return Json{{"sessionId", sessionId}};
    }

    Json HandleSessionPrompt(const Json& params, std::string* error) {
        std::string sessionId;
        if (!GetString(params, "sessionId", &sessionId) || sessionId.empty()) {
            if (error != nullptr) *error = "session/prompt requires a sessionId";
            return Json();
        }
        if (sessions.find(sessionId) == sessions.end()) {
            if (error != nullptr) *error = "unknown ACP session";
            return Json();
        }
        // The IDE is not a code-generating agent: mode B exposes editor/workspace
        // capabilities as tools, so a prompt completes immediately.
        return Json{{"stopReason", "end_turn"}};
    }

    Json HandleReadTextFile(const Json& params, std::string* error) {
        std::string requested;
        if (!GetString(params, "path", &requested) || requested.empty()) {
            if (error != nullptr) *error = "fs/read_text_file requires a path";
            return Json();
        }
        std::filesystem::path resolved;
        if (!ResolveWorkspacePath(npide::path::PathFromUtf8(WorkspaceRootUtf8()), requested, &resolved, error)) {
            return Json();
        }
        std::error_code ec;
        if (!std::filesystem::is_regular_file(resolved, ec) || ec) {
            if (error != nullptr) *error = "file does not exist inside the workspace";
            return Json();
        }
        const std::optional<std::string> content =
            ReadFileBounded(resolved, limits::kAcpMaxFileBytes, error);
        if (!content.has_value()) return Json();
        // ACP optional `line` (1-based) / `limit` line window: the same pure
        // helper is used by AcpClient (T2.3 / SR-25).
        std::int64_t lineStart = 0;
        std::int64_t lineLimit = 0;
        if (params.contains("line") && params["line"].is_number_integer()) {
            lineStart = params["line"].get<std::int64_t>();
        }
        if (params.contains("limit") && params["limit"].is_number_integer()) {
            lineLimit = params["limit"].get<std::int64_t>();
        }
        return Json{{"content", ApplyLineWindow(*content, lineStart, lineLimit)}};
    }

    Json HandleWriteTextFile(const Json& params, std::string* error) {
        if (!options.workspaceTrusted) {
            if (error != nullptr) *error = "workspace is not trusted: writes are refused";
            return Json();
        }
        std::string requested;
        if (!GetString(params, "path", &requested) || requested.empty()) {
            if (error != nullptr) *error = "fs/write_text_file requires a path";
            return Json();
        }
        std::string content;
        if (!GetString(params, "content", &content)) {
            if (error != nullptr) *error = "fs/write_text_file requires string content";
            return Json();
        }
        if (content.size() > limits::kAcpMaxFileBytes) {
            if (error != nullptr) *error = "write payload exceeds the ACP limit";
            return Json();
        }
        std::filesystem::path resolved;
        if (!ResolveWorkspacePath(npide::path::PathFromUtf8(WorkspaceRootUtf8()), requested, &resolved, error)) {
            return Json();
        }
        if (!WriteFile(resolved, content, error)) return Json();
        return Json::object();
    }

    Json HandleDiagnostics(const Json& params, std::string* error) {
        std::string requested;
        if (!GetString(params, "path", &requested) || requested.empty()) {
            if (error != nullptr) *error = "workspace/diagnostics requires a path";
            return Json();
        }
        std::filesystem::path resolved;
        if (!ResolveWorkspacePath(npide::path::PathFromUtf8(WorkspaceRootUtf8()), requested, &resolved, error)) {
            return Json();
        }
        std::error_code ec;
        if (!std::filesystem::is_regular_file(resolved, ec) || ec) {
            if (error != nullptr) *error = "file does not exist inside the workspace";
            return Json();
        }
        const std::optional<std::string> content =
            ReadFileBounded(resolved, limits::kAcpMaxFileBytes, error);
        if (!content.has_value()) return Json();

        std::string loadError;
        std::shared_ptr<TextDocument> document = TextDocument::fromText(
            resolved, *content, TextMetadata{}, &loadError);
        if (!document) {
            if (error != nullptr) *error = "file could not be decoded: " + loadError;
            return Json();
        }
        auto bus = std::make_shared<DiagnosticBus>();
        DocumentAnalyzer analyzer(bus, AnalyzerOptions{});
        analyzer.setDocument(document);
        analyzer.setLanguage(LanguageRegistry::fromPath(npide::path::PathToUtf8(resolved)));
        analyzer.setViewport(0, 1'000'000);
        const AnalysisResult& result = analyzer.analyze(true);
        Json diagnostics = Json::array();
        for (const Diagnostic& diagnostic : result.syntaxDiagnostics) {
            Json item = Json::object();
            item["range"] = RangeJson(diagnostic.range);
            item["severity"] = SeverityName(diagnostic.severity);
            item["message"] = diagnostic.message;
            item["source"] = diagnostic.source.empty() ? "tree-sitter"
                                                       : diagnostic.source;
            if (!diagnostic.code.empty()) item["code"] = diagnostic.code;
            diagnostics.push_back(std::move(item));
        }
        return Json{{"diagnostics", std::move(diagnostics)},
                    {"degraded", result.degraded}};
    }

    bool EnsureSymbolIndex(std::string* error) {
        std::unique_lock<std::mutex> lock(indexMutex);
        if (!indexStarted) {
            indexPool = std::make_unique<ThreadPool>(2, "npide-acp-index");
            index = std::make_unique<WorkspaceSymbolIndex>(*indexPool);
            indexStarted = true;
            indexDone = false;
            index->start(npide::path::PathFromUtf8(options.workspaceDirectory),
                         options.workspaceTrusted,
                         {},
                         [this]() {
                             std::lock_guard<std::mutex> doneLock(indexMutex);
                             indexDone = true;
                             indexCv.notify_all();
                         });
        }
        const auto deadline =
            std::chrono::steady_clock::now() +
            std::chrono::milliseconds(options.symbolIndexTimeoutMs);
        if (!indexCv.wait_until(lock, deadline, [this]() { return indexDone; })) {
            if (error != nullptr) *error = "workspace symbol index is still building";
            return false;
        }
        return true;
    }

    Json HandleSymbols(const Json& params, std::string* error) {
        std::string query;
        (void)GetString(params, "query", &query);
        std::size_t maxResults = 100;
        if (params.contains("maxResults") && params["maxResults"].is_number_unsigned()) {
            maxResults = std::min<std::size_t>(500, params["maxResults"].get<std::size_t>());
        }
        if (!EnsureSymbolIndex(error)) return Json();
        std::vector<SymbolRecord> records;
        {
            std::lock_guard<std::mutex> lock(indexMutex);
            if (!index) {
                if (error != nullptr) *error = "workspace symbol index is unavailable";
                return Json();
            }
            records = index->search(query, maxResults);
        }
        Json symbols = Json::array();
        for (const SymbolRecord& record : records) {
            Json item = Json::object();
            item["name"] = record.name;
            item["kind"] = record.kind;
            item["location"] = Json{{"uri", npide::path::PathToUri(
                                                npide::path::PathFromUtf8(record.file))},
                                   {"range", RangeJson(record.range)}};
            if (!record.container.empty()) item["containerName"] = record.container;
            symbols.push_back(std::move(item));
        }
        return Json{{"symbols", std::move(symbols)}};
    }

    Json HandleBuild(const Json& params, std::string* error) {
        if (!options.workspaceTrusted || !options.allowBuild) {
            if (error != nullptr) {
                *error = "build is not allowed: the workspace is not trusted for builds";
            }
            return Json();
        }
        if (!options.buildRunner) {
            if (error != nullptr) *error = "no trusted build runner is available";
            return Json();
        }
        return options.buildRunner(params, error);
    }

    Json HandleTerminalCreate(const Json& params, std::string* error) {
        if (!options.workspaceTrusted || !options.allowTerminal) {
            if (error != nullptr) {
                *error = "terminal/create is not allowed for this workspace";
            }
            return Json();
        }
        if (!options.terminalRunner) {
            if (error != nullptr) *error = "no trusted terminal runner is available";
            return Json();
        }
        // Validate cwd before handing anything to ProcessRunner.
        std::string cwd;
        if (GetString(params, "cwd", &cwd) && !cwd.empty()) {
            std::filesystem::path resolvedCwd;
            if (!ResolveWorkspacePath(npide::path::PathFromUtf8(WorkspaceRootUtf8()), cwd, &resolvedCwd, error)) {
                return Json();
            }
            std::error_code ec;
            if (!std::filesystem::is_directory(resolvedCwd, ec) || ec) {
                if (error != nullptr) *error = "terminal cwd is not a directory";
                return Json();
            }
        }
        return options.terminalRunner(params, error);
    }
};

AcpServer::AcpServer(AcpServerOptions options)
    : impl_(std::make_unique<Impl>()) {
    impl_->options = std::move(options);
}

AcpServer::~AcpServer() {
    if (!impl_) return;
    {
        std::lock_guard<std::mutex> lock(impl_->indexMutex);
        if (impl_->index) impl_->index->stop();
    }
    if (impl_->indexPool) {
        impl_->indexPool->shutdown(true);
        impl_->indexPool.reset();
    }
}

const AcpServerOptions& AcpServer::options() const { return impl_->options; }

bool AcpServer::ResolvePath(std::string_view requested, std::filesystem::path* resolved,
                            std::string* error) const {
    return ResolveWorkspacePath(npide::path::PathFromUtf8(impl_->options.workspaceDirectory),
                                requested, resolved, error);
}

bool AcpServer::workspaceTrusted() const { return impl_->options.workspaceTrusted; }

std::string AcpServer::workspaceRelativePath(const std::filesystem::path& path) const {
    return WorkspaceRelativePath(npide::path::PathFromUtf8(impl_->options.workspaceDirectory),
                                 path);
}

std::size_t AcpServer::sessionCount() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->sessions.size();
}

bool AcpServer::handleMessage(const Json& message, Json* response, std::string* error) {
    if (error != nullptr) error->clear();
    if (response != nullptr) *response = Json();
    if (!message.is_object()) {
        if (response != nullptr) {
            *response = MakeError(JsonRpcId{}, kInvalidRequest, "JSON-RPC payload must be an object");
        }
        return true;
    }
    const auto methodIt = message.find("method");
    if (methodIt == message.end() || !methodIt->is_string()) {
        // Response from the peer (the IDE sends very few of those); nothing to do.
        return true;
    }
    const std::string method = methodIt->get<std::string>();
    const auto idIt = message.find("id");
    JsonRpcId id;
    if (idIt != message.end()) {
        id = JsonRpcId::FromJson(*idIt);
        if (!id.hasValue) {
            if (response != nullptr) {
                *response = MakeError(JsonRpcId{}, kInvalidRequest, "invalid JSON-RPC id");
            }
            return true;
        }
    }
    const bool isRequest = idIt != message.end();
    const Json params =
        message.contains("params") && message["params"].is_object() ? message["params"]
                                                                   : Json::object();

    // Notifications: session/cancel ends a prompt, everything else is ignored.
    if (!isRequest) {
        if (method == "session/cancel") {
            std::lock_guard<std::mutex> lock(impl_->mutex);
            // Nothing to cancel: mode B prompt completion is synchronous.
        }
        return true;
    }

    // Security gate: the workspace root must exist for every capability method.
    if (method != "initialize" && method != "authenticate" && method != "session/new") {
        std::string wsError;
        if (!impl_->EnsureWorkspaceRoot(&wsError)) {
            if (response != nullptr) {
                *response = MakeError(id, kWorkspaceViolation, wsError);
            }
            return true;
        }
    }

    // v1.4.2 (ACP-R11-02 / SR-28 / BR-99): protocol phase gate. Every capability
    // method (session/new, session/prompt, fs/*, workspace/*, terminal/*) now
    // requires a completed `initialize`; an unnegotiated caller is rejected with
    // a JSON-RPC error instead of reaching the workspace tools.
    if (method != "initialize" && method != "authenticate") {
        bool initialized = false;
        {
            std::lock_guard<std::mutex> lock(impl_->mutex);
            initialized = impl_->initialized;
        }
        if (!initialized) {
            if (response != nullptr) {
                *response = MakeError(id, kInvalidRequest,
                                      "initialize must complete before " + Sanitize(method));
            }
            return true;
        }
    }

    std::string handlerError;
    Json result;
    int errorCode = kInternalError;
    bool ok = true;
    if (method == "initialize") {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        result = impl_->HandleInitialize(params);
    } else if (method == "authenticate") {
        result = Json::object();
    } else if (method == "session/new") {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        result = impl_->HandleSessionNew(params, &handlerError);
        ok = !result.is_null();
        errorCode = kInvalidParams;
    } else if (method == "session/prompt") {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        result = impl_->HandleSessionPrompt(params, &handlerError);
        ok = !result.is_null();
        errorCode = kInvalidParams;
    } else if (method == "fs/read_text_file") {
        result = impl_->HandleReadTextFile(params, &handlerError);
        ok = !result.is_null();
        errorCode = kInvalidParams;
    } else if (method == "fs/write_text_file") {
        result = impl_->HandleWriteTextFile(params, &handlerError);
        ok = !result.is_null();
        errorCode = impl_->options.workspaceTrusted ? kInvalidParams : kPermissionDenied;
    } else if (method == "workspace/diagnostics") {
        result = impl_->HandleDiagnostics(params, &handlerError);
        ok = !result.is_null();
        errorCode = kInvalidParams;
    } else if (method == "workspace/symbols") {
        result = impl_->HandleSymbols(params, &handlerError);
        ok = !result.is_null();
        errorCode = kInternalError;
    } else if (method == "workspace/build") {
        result = impl_->HandleBuild(params, &handlerError);
        ok = !result.is_null();
        errorCode = kPermissionDenied;
    } else if (method == "terminal/create") {
        result = impl_->HandleTerminalCreate(params, &handlerError);
        ok = !result.is_null();
        errorCode = kPermissionDenied;
    } else {
        if (response != nullptr) {
            *response = MakeError(id, kMethodNotFound,
                                  "method not supported by NotePad-LiteIDE --acp-server: " +
                                      Sanitize(method));
        }
        return true;
    }
    if (!ok) {
        if (error != nullptr) *error = handlerError;
        if (response != nullptr) {
            const bool workspaceIssue =
                handlerError.find("escapes") != std::string::npos ||
                handlerError.find("sensitive") != std::string::npos ||
                handlerError.find("outside") != std::string::npos ||
                handlerError.find("resolves") != std::string::npos ||
                handlerError.find("inside the workspace") != std::string::npos ||
                handlerError.find("reserved") != std::string::npos ||
                handlerError.find("empty path") != std::string::npos ||
                handlerError.find("invalid path") != std::string::npos ||
                handlerError.find("control character") != std::string::npos ||
                handlerError.find("too long") != std::string::npos;
            *response = MakeError(id, workspaceIssue ? kWorkspaceViolation : errorCode,
                                  handlerError.empty() ? "request failed" : handlerError);
        }
        return true;
    }
    if (response != nullptr) *response = MakeResult(id, result);
    return true;
}

std::string AcpServer::handleLine(std::string_view line, std::string* error) {
    if (error != nullptr) error->clear();
    std::string parseError;
    const std::optional<JsonRpcMessage> message = parseLine(line, &parseError);
    if (!message.has_value()) {
        return encodeError(JsonRpcId{}, kParseError,
                           parseError.empty() ? "malformed NDJSON frame" : parseError);
    }
    std::string objectError;
    const std::optional<Json> object = parseJson(line, &objectError);
    if (!object.has_value()) {
        return encodeError(JsonRpcId{}, kParseError,
                           objectError.empty() ? "malformed NDJSON frame" : objectError);
    }
    Json response;
    if (!handleMessage(*object, &response, error)) {
        return encodeError(JsonRpcId{}, kInternalError, "internal ACP server failure");
    }
    if (response.is_null() || response.empty()) return {};
    return encodeFrame(response);
}

// ---------------------------------------------------------------- stdio loop

int runAcpServerLoop(const AcpServerOptions& options, std::istream& input,
                     std::ostream& output) {
    AcpServer server(options);
    std::string line;
    std::string error;
    while (std::getline(input, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty()) continue;
        if (line.size() > maxLineBytes()) {
            output << encodeError(JsonRpcId{}, kLimitExceeded,
                                  "NDJSON line exceeds the ACP limit");
            output.flush();
            continue;
        }
        const std::string reply = server.handleLine(line, &error);
        if (!reply.empty()) {
            output << reply;
            output.flush();
        }
        if (!error.empty()) {
            // Diagnostics go to the log file, never to stdout.
            Log::warn("acp", "server request failed: " + Sanitize(error));
        }
    }
    return 0;
}

int runAcpServer(const AcpServerOptions& options) {
    AcpServer server(options);
    NdjsonFramer framer;
    std::vector<char> buffer(64 * 1024);
    for (;;) {
        const std::size_t read = std::fread(buffer.data(), 1, buffer.size(), stdin);
        if (read == 0) {
            if (std::feof(stdin)) break;
            if (std::ferror(stdin)) break;
            continue;
        }
        std::vector<std::string> lines;
        std::string frameError;
        // An over-limit frame is reported, but complete frames that followed it
        // in the same chunk are still dispatched (T2.4: never drop the tail).
        const bool framerOk = framer.feed(std::string_view(buffer.data(), read), &lines,
                                          &frameError);
        if (!framerOk) {
            const std::string reply = encodeError(JsonRpcId{}, kLimitExceeded, frameError);
            std::fwrite(reply.data(), 1, reply.size(), stdout);
            std::fflush(stdout);
        }
        std::string handlerError;
        for (const std::string& line : lines) {
            const std::string reply = server.handleLine(line, &handlerError);
            if (!reply.empty()) {
                std::fwrite(reply.data(), 1, reply.size(), stdout);
                std::fflush(stdout);
            }
            if (!handlerError.empty()) {
                Log::warn("acp", "server request failed: " + Sanitize(handlerError));
            }
        }
        if (std::ferror(stdin)) break;
    }
    return 0;
}

}  // namespace npide::acp
