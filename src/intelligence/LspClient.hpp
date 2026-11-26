// SPDX-License-Identifier: MIT
// Minimal JSON-RPC 2.0 / LSP client over anonymous stdio pipes (FR-08/13/18/19).
// Security: trusted L1/L2 executable only, Job Object, crash circuit breaker
// (SB-I05 / RSK-05), and it never listens on a network port.
#pragma once

#include <atomic>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "core/ThreadPool.hpp"
#include "intelligence/LspTypes.hpp"
#include "intelligence/Types.hpp"

namespace npide {

namespace lsp {

// T2.1 / LSP-R11-01 / SR-28 / RAC-88: monotonic generation guard shared by the
// synchronous session API (`start()` / `stop()`) and the asynchronous
// ProcessRunner callbacks.
//
// The v1.4.1 client cleared `stopping` first and only bumped the generation 35
// lines later, so a late exit delivered by a child that had already been
// replaced could still pass the generation check and be counted as a crash of
// the *new* session (Failed state + inflated circuit-breaker counters). This
// guard makes the ordering explicit and unit-testable:
//   * `begin()` bumps the generation BEFORE the new child may deliver an exit;
//   * `retire()` bumps it again while a stop is in flight;
//   * `classifyExit()` drops every exit whose generation is not current, and a
//     deliberately cancelled child is never classified as a crash.
class ProcessGeneration {
public:
    enum class ExitDisposition {
        Stale,    // delivered by an older child generation: ignore completely
        Stopped,  // current child, but stopped / cancelled on purpose
        Crashed,  // current child exited unexpectedly: counts toward the breaker
    };

    // Called by start(): the generation is bumped before `stopping` is cleared,
    // so the re-armed session can never accept an exit from the retired child.
    std::uint64_t begin() {
        const std::uint64_t next = generation_.fetch_add(1, std::memory_order_acq_rel) + 1;
        stopping_.store(false, std::memory_order_release);
        return next;
    }

    // Called by stop(): retire the child before it is killed/joined so queued
    // exits are already stale when they reach the pool callback.
    void retire() {
        generation_.fetch_add(1, std::memory_order_acq_rel);
        stopping_.store(true, std::memory_order_release);
    }

    std::uint64_t current() const { return generation_.load(std::memory_order_acquire); }
    bool stopping() const { return stopping_.load(std::memory_order_acquire); }

    ExitDisposition classifyExit(std::uint64_t callbackGeneration, bool cancelled) const {
        if (callbackGeneration != generation_.load(std::memory_order_acquire)) {
            return ExitDisposition::Stale;
        }
        if (cancelled || stopping_.load(std::memory_order_acquire)) {
            return ExitDisposition::Stopped;
        }
        return ExitDisposition::Crashed;
    }

private:
    std::atomic<std::uint64_t> generation_{0};
    std::atomic<bool> stopping_{false};
};

}  // namespace lsp

struct LspServerConfig {
    std::string languageToken;                // "cpp", "lua", ...
    std::filesystem::path executable;         // absolute, must be L1/L2
    std::vector<std::string> arguments;
    std::string rootUri;                      // file:///...
    std::string initializationOptionsJson;    // JSON object as text (FR-19)
    std::string workspaceConfigurationJson;   // settings object
    // T2.6 follow-up / RAC-58: working directory for the child process. Empty
    // means "the executable's own directory"; an npm `.cmd` shim resolved to
    // `node.exe` passes the shim directory here to keep the shim's cwd
    // semantics.
    std::filesystem::path workingDirectory;
    // T2.2 / SR-21: hard Job Object commit cap. 0 = limits::kLspMemorySoftLimitMb
    // (now 4096 MB); Roslyn/V8 servers need more than the old 1536 MB cap.
    std::size_t memoryLimitMb = 4096;
    bool trustedWorkspace = false;
};

class LspClient {
public:
    using DiagnosticsCallback = std::function<void(const std::string& uri,
                                                   std::vector<LspDiagnostic>)>;
    using CompletionCallback = std::function<void(std::vector<LspCompletionEntry>)>;
    using LocationsCallback = std::function<void(std::vector<LspLocation>)>;
    using HoverCallback = std::function<void(LspHover)>;
    using SignatureCallback = std::function<void(SignatureHelp)>;
    using CodeActionsCallback = std::function<void(std::vector<LspCodeAction>)>;
    using SemanticTokensCallback = std::function<void(std::vector<LspSemanticToken>)>;
    using StateCallback = std::function<void(LspServerState, const std::string& message)>;

    explicit LspClient(ThreadPool& pool);
    ~LspClient();

    LspClient(const LspClient&) = delete;
    LspClient& operator=(const LspClient&) = delete;

    bool start(const LspServerConfig& config, std::string* error);
    void stop();

    // T2.6 / SR-18: the exact JSON body of the `initialize` request, including
    // the client capabilities. Exposed for the RAC-58 tests: the
    // semanticTokens capability must advertise the full standard tokenTypes /
    // tokenModifiers legend (an empty array made servers skip semantic tokens).
    static std::string makeInitializeParamsJson(const LspServerConfig& config);

    LspServerState state() const;
    std::string statusText() const;
    bool ready() const;

    void setDiagnosticsCallback(DiagnosticsCallback callback);
    void setStateCallback(StateCallback callback);

    // ---- document sync ---------------------------------------------------
    void didOpen(const std::string& uri, const std::string& languageId,
                 std::string_view text, int version);
    void didChange(const std::string& uri, std::string_view text, int version);
    void didClose(const std::string& uri);
    void didSave(const std::string& uri);

    // ---- requests --------------------------------------------------------
    void requestCompletion(const std::string& uri, std::size_t line, std::size_t utf16Char,
                           CompletionCallback callback);
    void requestDefinition(const std::string& uri, std::size_t line, std::size_t utf16Char,
                           LocationsCallback callback);
    void requestHover(const std::string& uri, std::size_t line, std::size_t utf16Char,
                      HoverCallback callback);
    void requestReferences(const std::string& uri, std::size_t line, std::size_t utf16Char,
                           bool includeDeclaration, LocationsCallback callback);
    void requestSignatureHelp(const std::string& uri, std::size_t line,
                              std::size_t utf16Char, SignatureCallback callback);
    void requestCodeActions(const std::string& uri, const LspRange& range,
                            const std::vector<LspDiagnostic>& diagnostics,
                            CodeActionsCallback callback);
    void requestSemanticTokens(const std::string& uri, SemanticTokensCallback callback);

    // Raw request helper (advanced features / tests).
    using RawResponseCallback = std::function<void(const std::string& jsonResult, bool ok)>;
    void request(const std::string& method, const std::string& paramsJson,
                 RawResponseCallback callback);

    int crashCount() const;
    bool circuitOpen() const;

    // T2.2 / SR-21: resets the crash circuit breaker so the user can retry the
    // server from the LSP diagnostics panel ("重置熔断/重启").
    void resetCircuit();

    // T2.3 / BR-73: last sanitized stderr lines of the running server (newest
    // last, capped to a few KB). Surfaced by the LSP diagnostics panel instead
    // of silently discarding every stderr byte.
    std::string recentStderr() const;

private:
    struct Impl;
    // LSP-R10-01 / T0.2: the ProcessRunner output/exit callbacks are delivered
    // asynchronously on the thread pool and may outlive `stop()` or even this
    // object. A `unique_ptr` let them capture a raw `Impl*` and use-after-free.
    // The callbacks capture a `std::weak_ptr<Impl>` instead, so a late exit is
    // either safely observed or dropped once the generation/owner is gone.
    std::shared_ptr<Impl> impl_;
};

}  // namespace npide
