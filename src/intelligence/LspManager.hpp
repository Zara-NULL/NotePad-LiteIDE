// SPDX-License-Identifier: MIT
// Owns one LspClient per language, discovers local servers from trusted paths,
// injects the in-memory project context (FR-19) and translates diagnostics.
#pragma once

#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "core/LanguageId.hpp"
#include "core/ThreadPool.hpp"
#include "intelligence/CompletionEngine.hpp"
#include "intelligence/ContextDependencyResolver.hpp"
#include "intelligence/LspTypes.hpp"

namespace npide {

struct AppPaths;
class DiagnosticBus;
class TextDocument;

struct DiscoveredLspServer {
    LanguageId language = LanguageId::PlainText;
    std::string languageToken;
    std::filesystem::path executable;
    std::vector<std::string> arguments;  // e.g. {"--stdio"}, {"start"}, {}
    // T2.6 / SR-18: true when servers.json declared an "args" array (even an
    // empty one). An explicit `"args": []` must launch the server bare and is
    // never replaced by the language default (`-lsp` / `--stdio`).
    bool hasExplicitArgs = false;
    std::string version;
    bool available = false;
    std::string source;  // "ProgramFiles" / "PATH" / "VS" / "npm" / "go" / "manifest"
    // T2.2 / SR-21: discovery priority. 0 = automatic probing, 1 = servers.json
    // (external or embedded) entry. Manual user picks live in a separate map and
    // always outrank both: 用户手动 > servers.json > 自动探测.
    int priority = 0;
};

// T2.3 / BR-73: one row of the LSP diagnostics panel. Purely data - the panel
// renders it, so the whole status model is unit-testable without a window.
struct LspServerStatus {
    LanguageId language = LanguageId::PlainText;
    std::string languageToken;
    LspServerState state = LspServerState::Stopped;
    std::string statusText;      // live client status ("就绪（clangd）" / "启动中…")
    std::string executable;      // discovered / manual server path (UTF-8, may be empty)
    std::string source;          // "PATH [L2]" / "manifest" / "manual" / empty
    std::string launchError;     // last sanitized failure reason for this language
    std::string stderrSummary;   // last sanitized server stderr lines
    std::string installHint;     // how to install a server for this language
    bool circuitOpen = false;
    bool discovered = false;
    bool manual = false;
};

// T2.6 follow-up / RAC-58: the launch plan LspManager will really use. On
// Windows an npm-installed LSP server lands as a `.cmd` shim that
// CreateProcessW cannot execute directly (RED-05 forbids cmd.exe /
// ShellExecute). ResolveBatchShim() statically parses the shim into a direct
// `node.exe <entry.js> [args...]` launch; the shim is never executed.
struct LaunchSpec {
    std::filesystem::path program;           // abs; never .cmd/.bat after resolve
    std::vector<std::string> arguments;      // entry script first, then server args
    std::filesystem::path workingDirectory;  // shim directory (original cwd semantics)
};

class LspManager {
public:
    LspManager(ThreadPool& pool, const AppPaths& paths, std::shared_ptr<DiagnosticBus> bus);
    ~LspManager();

    LspManager(const LspManager&) = delete;
    LspManager& operator=(const LspManager&) = delete;

    // Scans trusted locations for clangd / lua-language-server / rust-analyzer /
    // pyright|pylsp (Python) / gopls (Go) / csharp-ls|omnisharp (C#) /
    // typescript-language-server (JS/TS) / bash-language-server (Shell) plus any
    // user-provided resources/lsp/servers.json manifest entries. L1 system
    // installs and L2 user installs go through ToolchainTrustPolicy unchanged;
    // a restricted workspace still never auto-launches the L2 servers.
    void discoverAsync(std::function<void(std::vector<DiscoveredLspServer>)> callback);
    std::vector<DiscoveredLspServer> discovered() const;
    std::vector<DiscoveredLspServer> discoveredFor(LanguageId language) const;
    void addManualServer(LanguageId language, const std::filesystem::path& executable);
    // T2.3 / BR-73: manual pick with an explicit argument list (the diagnostics
    // panel uses the 2-argument form; tests and advanced users may pass args,
    // e.g. a server that needs `--stdio`). Non-empty arguments are treated as
    // an explicit list and are never replaced by the language default.
    void addManualServer(LanguageId language, const std::filesystem::path& executable,
                         std::vector<std::string> arguments);

    // Human readable server suggestion / install hint for the Settings page
    // (empty when the language has no LSP support).
    static std::string installHintFor(LanguageId language);
    static bool supportsLanguage(LanguageId language);

    // T2.6 / SR-18: probes `directory` for the LSP executable `name` in the
    // Windows order name -> name.exe -> name.cmd. An extension-less match is
    // only accepted when it is a real PE image (MZ), so npm's extension-less
    // `pyright-langserver` sh shim never shadows the launchable `.cmd`/`.exe`.
    // Returns an empty path when nothing matches. Exposed for the RAC-58 tests.
    static std::filesystem::path probeExecutableIn(const std::filesystem::path& directory,
                                                   std::string_view name);

    // T2.6 / SR-18: exact `initializationOptions` JSON for a language. Only
    // C/C++ receive clangd compile flags (`fallbackFlags`); Python/Go/C#/JS/TS/
    // Shell/Lua/Rust get an empty object. Exposed for the RAC-58 tests.
    static std::string initializationOptionsJsonFor(const DependencyContext& context,
                                                    LanguageId language);

    // T2.2 / SR-21: the servers.json payload embedded into the binary at build
    // time (cmake/GenerateLspManifest.cmake). Exposed so the embedded-manifest
    // fallback is testable without a resources/ directory on disk.
    static std::string_view embeddedServersJson();

    // T2.2 / SR-21: 用户手动 > servers.json(priority 1) > 自动探测(0) selection
    // over a discovered-server list. Returns servers.size() when none matches.
    // Exposed for the priority regression test.
    static std::size_t selectPreferredServerIndex(const std::vector<DiscoveredLspServer>& servers,
                                                  LanguageId language);

    // T2.6 follow-up / RAC-58: resolve an npm/pip batch shim (`.cmd`/`.bat`,
    // <= 64 KB, UTF-8 or GBK best-effort decode) into a direct node launch.
    // Only a static text parse is performed: the single existing `.js`/`.mjs`/
    // `.cjs` entry referenced by `%dp0%`/`%~dp0`/absolute path is extracted and
    // node.exe is resolved from the shim directory or PATH. Fail-closed:
    // nullopt for non-batch files, unreadable/oversized shims, zero or more than
    // one existing entry, or when no non-batch node.exe can be found.
    static std::optional<LaunchSpec> ResolveBatchShim(const std::filesystem::path& shimPath,
                                                      const std::vector<std::string>& arguments = {});

    // The final launch plan for an executable: native executables pass through
    // unchanged, `.cmd`/`.bat` MUST resolve through ResolveBatchShim(). There is
    // deliberately no cmd.exe fallback, and the returned `program` is never a
    // batch file (asserted for every discovered server by the RAC-58 tests).
    static std::optional<LaunchSpec> PlanLaunch(const std::filesystem::path& executable,
                                                const std::vector<std::string>& arguments = {});

    // Exposes the exact LuaLS settings object that LspManager would send via
    // workspace/didChangeConfiguration / answer to workspace/configuration.
    // Used by the RAC-04 security regression tests; the forced
    // "runtime.plugin": "" override is applied in both trusted and restricted
    // workspaces (SB-I05 / VULN-05).
    static std::string luaWorkspaceConfigurationFor(const DependencyContext& context,
                                                    bool workspaceTrusted);

    bool enabled() const;
    void setEnabled(bool enabled);

    // LSP-R10-02 / T3.3: refresh the built-in ToolchainTrustPolicy with the live
    // workspace root(s). Called from MainWindow::openFolder()/folder switch so a
    // server installed inside the (trusted) workspace is no longer classified L3
    // by a stale empty-root context. Passing an empty list resets to "no root".
    void setWorkspaceRoots(const std::vector<std::filesystem::path>& roots);

    void openDocument(std::shared_ptr<TextDocument> document, LanguageId language,
                      const DependencyContext& context, bool workspaceTrusted);
    void closeDocument(const std::filesystem::path& file);
    void notifyDocumentChanged(const std::filesystem::path& file);

    // Merged async requests (empty callback result when no server is ready).
    void requestCompletion(const std::filesystem::path& file, Size byteOffset,
                           std::function<void(std::vector<CompletionItem>)> callback);
    void requestDefinition(const std::filesystem::path& file, Size byteOffset,
                           std::function<void(std::vector<LspLocation>)> callback);
    // Shift+F12 across the whole project when an LSP server is running
    // (T2.3 / XREF-R7-02). Callback receives an empty list when no server is
    // ready; the caller merges the local WorkspaceSymbolIndex results.
    void requestReferences(const std::filesystem::path& file, Size byteOffset,
                           bool includeDeclaration,
                           std::function<void(std::vector<LspLocation>)> callback);
    void requestHover(const std::filesystem::path& file, Size byteOffset,
                      std::function<void(LspHover)> callback);
    void requestCodeActions(const std::filesystem::path& file, Range range,
                            std::function<void(std::vector<LspCodeAction>)> callback);
    void requestSemanticTokens(const std::filesystem::path& file,
                               std::function<void(std::vector<LspSemanticToken>)> callback);
    // T2.1 / T0.4: parameter signature help, polled by the editor while typing
    // inside '(' or after ','. Callback receives an invalid SignatureHelp when
    // no server is ready (never blocks the UI thread).
    void requestSignatureHelp(const std::filesystem::path& file, Size byteOffset,
                              std::function<void(SignatureHelp)> callback);

    LspServerState state(LanguageId language) const;
    std::string statusText() const;
    void shutdown();

    // ---- T2.3 / BR-73 observability + manual recovery -------------------
    // Per-language status rows for the LSP diagnostics panel (MainWindow's
    // RegionLsp click -> LspPanel): discovery state, block/launch reason, last
    // sanitized stderr and the live client state.
    std::vector<LspServerStatus> statusSnapshot() const;
    // Last fail-closed launch diagnostic (sanitized; empty when healthy).
    std::string launchError() const;
    // Optional UI invalidation hook, called from client state transitions
    // (Ready / Failed / CircuitOpen / Stopped). May be invoked from a worker
    // thread - the UI must marshal it back (queueUiTask).
    void setStatusChangedCallback(std::function<void()> callback);
    // Stop + relaunch the server for `language` and replay every open document.
    // Used by the panel's "重启" button; also the recovery path after a crash.
    bool restart(LanguageId language);
    // Clears the crash circuit breaker for one language (panel "重置熔断").
    void resetCircuit(LanguageId language);
    // document sync: textDocument/didSave (Ctrl+S / Save As call sites).
    void saveDocument(const std::filesystem::path& file);

private:
    struct Impl;
    std::shared_ptr<Impl> impl_;
};

}  // namespace npide
