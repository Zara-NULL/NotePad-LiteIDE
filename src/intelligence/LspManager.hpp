// SPDX-License-Identifier: MIT
// Owns one LspClient per language, discovers local servers from trusted paths,
// injects the in-memory project context (FR-19) and translates diagnostics.
#pragma once

#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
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
    std::vector<std::string> arguments;  // e.g. {"--stdio"}, {"start"}, {"-lsp"}
    std::string version;
    bool available = false;
    std::string source;  // "ProgramFiles" / "PATH" / "VS" / "npm" / "go" / "manifest"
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

    // Human readable server suggestion / install hint for the Settings page
    // (empty when the language has no LSP support).
    static std::string installHintFor(LanguageId language);
    static bool supportsLanguage(LanguageId language);

    // Exposes the exact LuaLS settings object that LspManager would send via
    // workspace/didChangeConfiguration / answer to workspace/configuration.
    // Used by the RAC-04 security regression tests; the forced
    // "runtime.plugin": "" override is applied in both trusted and restricted
    // workspaces (SB-I05 / VULN-05).
    static std::string luaWorkspaceConfigurationFor(const DependencyContext& context,
                                                    bool workspaceTrusted);

    bool enabled() const;
    void setEnabled(bool enabled);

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

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace npide
