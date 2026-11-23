// SPDX-License-Identifier: MIT
// LSP manager: discovery of trusted local language servers, per-language client
// lifecycle, virtual project context injection and diagnostics translation
// (FR-08 / FR-13 / FR-18 / FR-19 / SB-I05 / Q-03).
#include "intelligence/LspManager.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "core/ConfigStore.hpp"
#include "core/Encoding.hpp"
#include "core/LanguageId.hpp"
#include "core/PathUtil.hpp"
#include "core/ThreadPool.hpp"
#include "core/Types.hpp"
#include "editor/TextDocument.hpp"
#include "intelligence/CompletionEngine.hpp"
#include "intelligence/ContextDependencyResolver.hpp"
#include "intelligence/DiagnosticBus.hpp"
#include "intelligence/LanguageRegistry.hpp"
#include "intelligence/LspClient.hpp"
#include "intelligence/LspTypes.hpp"
#include "security/Limits.hpp"
#include "security/ToolchainTrustPolicy.hpp"

#pragma warning(push)
#pragma warning(disable : 4244 4267 4456 4458 4459 4611 4820)
#include <nlohmann/json.hpp>
#pragma warning(pop)

namespace npide {
namespace {

namespace fs = std::filesystem;
using json = nlohmann::json;

// _wdupenv_s keeps the /W4 /sdl build warning free (no C4996 getenv); the
// value is converted to UTF-8 immediately so non-ASCII PATH survives (SR-07).
std::optional<std::string> environmentValue(const char* name) {
    wchar_t* buffer = nullptr;
    std::size_t length = 0;
    const std::wstring wideName = Utf8ToWide(name);
    if (_wdupenv_s(&buffer, &length, wideName.c_str()) != 0 || buffer == nullptr) return std::nullopt;
    const std::wstring value(buffer);
    std::free(buffer);
    if (value.empty()) return std::nullopt;
    return WideToUtf8(value);
}

std::string pathToUtf8(const fs::path& value) {
    return path::PathToUtf8(value);
}

bool isServerLanguage(LanguageId language) {
    return language == LanguageId::C || language == LanguageId::Cpp || language == LanguageId::Lua ||
           language == LanguageId::Rust;
}

std::string languageTokenFor(LanguageId language) {
    switch (language) {
        case LanguageId::C:
            return "c";
        case LanguageId::Cpp:
            return "cpp";
        case LanguageId::Lua:
            return "lua";
        case LanguageId::Rust:
            return "rust";
        default:
            return "text";
    }
}

const char* serverNameFor(LanguageId language) {
    switch (language) {
        case LanguageId::C:
        case LanguageId::Cpp:
            return "clangd";
        case LanguageId::Lua:
            return "lua-language-server";
        case LanguageId::Rust:
            return "rust-analyzer";
        default:
            return "lsp";
    }
}

std::string initializationOptionsFor(const DependencyContext& context, LanguageId language) {
    if (language == LanguageId::Lua || language == LanguageId::Rust) return "{}";
    json options = json::object();
    json flags = json::array();
    if (language == LanguageId::C) {
        if (!context.cStandard.empty()) flags.push_back("-std=" + context.cStandard);
    } else if (!context.cppStandard.empty()) {
        flags.push_back("-std=" + context.cppStandard);
    }
    for (const std::string& define : context.preprocessorDefines) flags.push_back("-D" + define);
    for (const fs::path& directory : context.includeDirectories) {
        flags.push_back("-I" + path::PathToUtf8(directory));
    }
    options["fallbackFlags"] = std::move(flags);
    return options.dump();
}

// SB-I05 / VULN-05: settings that make lua-language-server load and execute
// additional Lua code from the workspace. They must never be forwarded from a
// project-owned virtual .luarc.json; the generated configuration always forces
// them to a safe value.
bool isExecutableLuaSetting(std::string_view key) {
    return key == "runtime.plugin" || key == "runtime.pluginArgs" || key == "runtime.path" ||
           key.rfind("runtime.plugin.", 0) == 0;
}

std::string workspaceConfigurationFor(const DependencyContext& context, LanguageId language,
                                      bool workspaceTrusted) {
    if (language != LanguageId::Lua) return "{}";
    json settings = json::object();
    json luaSettings = json::object();
    const json luarc = json::parse(context.virtualLuarc, nullptr, false);
    if (!luarc.is_discarded() && luarc.is_object()) {
        for (auto it = luarc.begin(); it != luarc.end(); ++it) {
            // Restricted/trusted alike: never forward executable extension
            // points from the project configuration (SB-I05 / RED-07).
            if (isExecutableLuaSetting(it.key())) continue;
            luaSettings[it.key()] = it.value();
        }
    }
    // Force the documented override in every form clients may inspect:
    // - LuaLS settings section: "Lua": { "runtime.plugin": "" }
    // - nested form:             "Lua": { "runtime": { "plugin": "" } }
    // - dotted top-level form:   "Lua.runtime.plugin": ""
    luaSettings["runtime.plugin"] = "";
    luaSettings["runtime"]["plugin"] = "";
    if (!workspaceTrusted) {
        luaSettings["workspace.useGitIgnore"] = true;
    }
    settings["Lua"] = std::move(luaSettings);
    settings["Lua.runtime.plugin"] = "";
    return settings.dump();
}

Diagnostic lspDiagnosticToDiagnostic(const LspDiagnostic& source, const TextDocument& document,
                                     const std::string& serverName, const std::string& file) {
    Diagnostic diagnostic;
    const auto columnFor = [&document](std::size_t line, std::size_t utf16Column) -> std::size_t {
        if (line >= document.lineCount()) return 0;
        const std::string lineText = document.lineText(line);
        return Utf16ColumnToUtf8Column(lineText, utf16Column);
    };
    diagnostic.range = Range{Position{source.range.start.line, columnFor(source.range.start.line, source.range.start.character)},
                             Position{source.range.end.line, columnFor(source.range.end.line, source.range.end.character)}};
    switch (source.severity) {
        case 1:
            diagnostic.severity = Severity::Error;
            break;
        case 2:
            diagnostic.severity = Severity::Warning;
            break;
        case 3:
            diagnostic.severity = Severity::Information;
            break;
        default:
            diagnostic.severity = Severity::Hint;
            break;
    }
    diagnostic.message = source.message;
    diagnostic.source = serverName;
    diagnostic.code = source.code;
    diagnostic.file = file;
    return diagnostic;
}

CompletionKind completionKindFromName(std::string_view name) {
    if (name == "function" || name == "method" || name == "constructor") return CompletionKind::Function;
    if (name == "class" || name == "interface") return CompletionKind::Class;
    if (name == "struct") return CompletionKind::Struct;
    if (name == "enum") return CompletionKind::Enum;
    if (name == "enumMember") return CompletionKind::EnumMember;
    if (name == "constant") return CompletionKind::Constant;
    if (name == "variable" || name == "value") return CompletionKind::Variable;
    if (name == "field" || name == "property") return CompletionKind::Property;
    if (name == "module" || name == "folder") return CompletionKind::Module;
    if (name == "file") return CompletionKind::File;
    if (name == "snippet") return CompletionKind::Snippet;
    if (name == "keyword") return CompletionKind::Keyword;
    if (name == "typeParameter") return CompletionKind::TypeParameter;
    return CompletionKind::Variable;
}

void addServerIfTrusted(std::vector<DiscoveredLspServer>& servers, LanguageId language,
                        const fs::path& executable, const std::string& source,
                        const ToolchainTrustPolicy& policy) {
    std::error_code error;
    if (!fs::is_regular_file(executable, error)) return;
    const TrustVerdict verdict = policy.classify(executable);
    // Q-03 / SR-05: L1 system installs and ACL-safe L2 user installs (Scoop,
    // Cargo, safe user PATH) are auto-discovered. L2 still requires an opened
    // trusted workspace before it is launched (ensureClient), and is tagged so
    // the UI can show its trust domain.
    if (!verdict.autoProbeAllowed) return;
    if (verdict.level != TrustLevel::L1System && verdict.level != TrustLevel::L2User) return;
    for (const DiscoveredLspServer& existing : servers) {
        if (existing.language == language && path::EqualI(path::PathToUtf8(existing.executable),
                                                          path::PathToUtf8(executable))) {
            return;
        }
    }
    DiscoveredLspServer server;
    server.language = language;
    server.languageToken = languageTokenFor(language);
    server.executable = executable.lexically_normal();
    server.available = true;
    server.source = source;
    server.source += verdict.level == TrustLevel::L2User ? " [L2]" : " [L1]";
    servers.push_back(std::move(server));
}

std::vector<fs::path> pathDirectories() {
    std::vector<fs::path> directories;
    if (const std::optional<std::string> pathValue = environmentValue("PATH"); pathValue.has_value()) {
        std::string_view value(*pathValue);
        while (!value.empty()) {
            const std::size_t separator = value.find(';');
            const std::string_view entry = separator == std::string_view::npos ? value : value.substr(0, separator);
            if (!entry.empty()) directories.push_back(path::PathFromUtf8(entry));
            if (separator == std::string_view::npos) break;
            value.remove_prefix(separator + 1);
        }
    }
    return directories;
}

}  // namespace

struct LspManager::Impl {
    struct OpenDocument {
        std::weak_ptr<TextDocument> document;
        LanguageId language = LanguageId::PlainText;
        std::string uri;
    };

    Impl(ThreadPool& threadPool, const AppPaths& paths, std::shared_ptr<DiagnosticBus> bus)
        : pool(threadPool), appPaths(paths), diagnosticsBus(std::move(bus)),
          policy(ToolchainTrustPolicy::buildContext(paths, {})) {}

    ThreadPool& pool;
    AppPaths appPaths;
    std::shared_ptr<DiagnosticBus> diagnosticsBus;
    ToolchainTrustPolicy policy;

    mutable std::mutex mutex;
    bool enabledValue = true;
    std::map<LanguageId, std::unique_ptr<LspClient>> clients;
    std::vector<DiscoveredLspServer> servers;
    std::map<LanguageId, DiscoveredLspServer> manualServers;
    std::map<std::string, OpenDocument> openDocuments;

    LspClient* clientFor(LanguageId language) const {
        const auto found = clients.find(language);
        if (found == clients.end()) return nullptr;
        return found->second.get();
    }

    std::shared_ptr<TextDocument> documentForPath(const std::string& file) const {
        const auto found = openDocuments.find(path::Normalize(file));
        if (found == openDocuments.end()) return nullptr;
        return found->second.document.lock();
    }

    std::shared_ptr<TextDocument> documentForUri(const std::string& uri) const {
        const std::string file = path::UriToPath(uri);
        for (const auto& entry : openDocuments) {
            if (path::EqualI(entry.first, file)) return entry.second.document.lock();
        }
        return nullptr;
    }

    void handleDiagnostics(LanguageId language, const std::string& uri,
                           std::vector<LspDiagnostic> serverDiagnostics) {
        if (!diagnosticsBus) return;
        const std::shared_ptr<TextDocument> document = documentForUri(uri);
        if (!document) return;
        const std::string file = document->displayPath();
        const std::string serverName = serverNameFor(language);
        std::vector<Diagnostic> converted;
        converted.reserve(serverDiagnostics.size());
        for (const LspDiagnostic& diagnostic : serverDiagnostics) {
            converted.push_back(lspDiagnosticToDiagnostic(diagnostic, *document, serverName, file));
        }
        diagnosticsBus->replace(serverName, file, std::move(converted));
        diagnosticsBus->notify(file);
    }

    bool ensureClient(LanguageId language, const DependencyContext& context, bool workspaceTrusted) {
        const auto existing = clients.find(language);
        if (existing != clients.end()) {
            if (existing->second->circuitOpen()) return false;
            if (existing->second->ready() || existing->second->state() == LspServerState::Starting) return true;
            existing->second->stop();
            clients.erase(existing);
        }
        DiscoveredLspServer server;
        bool found = false;
        const auto manual = manualServers.find(language);
        if (manual != manualServers.end() && manual->second.available) {
            server = manual->second;
            found = true;
        } else {
            for (const DiscoveredLspServer& candidate : servers) {
                if (candidate.language == language && candidate.available) {
                    server = candidate;
                    found = true;
                    break;
                }
            }
        }
        if (!found) return false;
        TrustVerdict verdict = policy.classify(server.executable);
        if (manual != manualServers.end()) {
            verdict = policy.classifyManuallyApproved(server.executable);
        } else if (verdict.level == TrustLevel::L2User) {
            if (!workspaceTrusted) return false;
            verdict.executionAllowed = true;
        }
        if (!verdict.executionAllowed) return false;

        LspServerConfig config;
        config.languageToken = languageTokenFor(language);
        config.executable = server.executable;
        config.rootUri = path::PathToUri(context.projectRoot.empty() ? fs::path() : context.projectRoot);
        config.initializationOptionsJson = initializationOptionsFor(context, language);
        config.workspaceConfigurationJson = workspaceConfigurationFor(context, language, workspaceTrusted);
        config.memoryLimitMb = limits::kLspMemorySoftLimitMb;
        config.trustedWorkspace = workspaceTrusted;
        auto client = std::make_unique<LspClient>(pool);
        LspClient* rawClient = client.get();
        const LanguageId clientLanguage = language;
        client->setDiagnosticsCallback(
            [this, rawClient, clientLanguage](const std::string& uri, std::vector<LspDiagnostic> serverDiagnostics) {
                (void)rawClient;
                handleDiagnostics(clientLanguage, uri, std::move(serverDiagnostics));
            });
        client->setStateCallback([this, clientLanguage](LspServerState, const std::string&) {
            (void)this;
            (void)clientLanguage;
        });
        std::string error;
        if (!client->start(config, &error)) {
            return false;
        }
        clients[language] = std::move(client);
        return true;
    }

    void openInServer(LanguageId language, const std::shared_ptr<TextDocument>& document,
                      const DependencyContext& context) {
        LspClient* client = clientFor(language);
        if (client == nullptr || document->path().empty()) return;
        const std::string uri = path::PathToUri(document->path());
        const auto snapshot = document->snapshot();
        if (!snapshot) return;
        OpenDocument entry;
        entry.document = document;
        entry.language = language;
        entry.uri = uri;
        openDocuments[path::Normalize(path::PathToUtf8(document->path()))] = entry;
        client->didOpen(uri, languageTokenFor(language), *snapshot, static_cast<int>(document->revision()));
        (void)context;
    }

    std::string statusText() const {
        std::lock_guard<std::mutex> lock(mutex);
        if (clients.empty()) return "LSP 未连接";
        std::string status;
        for (const auto& entry : clients) {
            if (!status.empty()) status += " · ";
            status += languageTokenFor(entry.first);
            status += "=";
            status += entry.second->statusText();
        }
        return status;
    }
};

LspManager::LspManager(ThreadPool& pool, const AppPaths& paths, std::shared_ptr<DiagnosticBus> bus)
    : impl_(std::make_unique<Impl>(pool, paths, std::move(bus))) {}

LspManager::~LspManager() { shutdown(); }

void LspManager::discoverAsync(std::function<void(std::vector<DiscoveredLspServer>)> callback) {
    auto* impl = impl_.get();
    impl->pool.post([impl, callback = std::move(callback)]() {
        std::vector<DiscoveredLspServer> found;
        const std::vector<fs::path> pathDirs = pathDirectories();
        std::vector<fs::path> programFiles;
        if (const std::optional<std::string> value = environmentValue("ProgramFiles"); value.has_value()) {
            programFiles.emplace_back(*value);
        }
        if (const std::optional<std::string> value = environmentValue("ProgramFiles(x86)"); value.has_value()) {
            programFiles.emplace_back(*value);
        }

        // clangd: Program Files\LLVM\bin, Visual Studio LLVM folders, PATH.
        for (const fs::path& root : programFiles) {
            addServerIfTrusted(found, LanguageId::Cpp, root / "LLVM" / "bin" / "clangd.exe", "ProgramFiles",
                               impl->policy);
            addServerIfTrusted(found, LanguageId::C, root / "LLVM" / "bin" / "clangd.exe", "ProgramFiles",
                               impl->policy);
            std::error_code error;
            const fs::path visualStudio = root / "Microsoft Visual Studio";
            if (!fs::is_directory(visualStudio, error)) continue;
            for (fs::recursive_directory_iterator it(visualStudio, fs::directory_options::skip_permission_denied,
                                                     error),
                 end;
                 it != end && !error; it.increment(error)) {
                if (!it->is_directory(error)) continue;
                const std::string name = path::PathToUtf8(it->path().filename());
                if (name != "Llvm" && name != "LLVM") continue;
                addServerIfTrusted(found, LanguageId::Cpp, it->path() / "x64" / "bin" / "clangd.exe", "VS",
                                   impl->policy);
                addServerIfTrusted(found, LanguageId::C, it->path() / "x64" / "bin" / "clangd.exe", "VS",
                                   impl->policy);
                addServerIfTrusted(found, LanguageId::Cpp, it->path() / "bin" / "clangd.exe", "VS", impl->policy);
                it.disable_recursion_pending();
            }
        }
        for (const fs::path& directory : pathDirs) {
            addServerIfTrusted(found, LanguageId::Cpp, directory / "clangd.exe", "PATH", impl->policy);
            addServerIfTrusted(found, LanguageId::C, directory / "clangd.exe", "PATH", impl->policy);
            addServerIfTrusted(found, LanguageId::Lua, directory / "lua-language-server.exe", "PATH",
                               impl->policy);
            addServerIfTrusted(found, LanguageId::Rust, directory / "rust-analyzer.exe", "PATH", impl->policy);
        }
        if (const std::optional<std::string> profile = environmentValue("USERPROFILE"); profile.has_value()) {
            addServerIfTrusted(found, LanguageId::Rust,
                               fs::path(*profile) / ".cargo" / "bin" / "rust-analyzer.exe", "PATH",
                               impl->policy);
        }
        {
            std::lock_guard<std::mutex> lock(impl->mutex);
            impl->servers = found;
        }
        if (callback) callback(std::move(found));
    });
}

std::vector<DiscoveredLspServer> LspManager::discovered() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->servers;
}

void LspManager::addManualServer(LanguageId language, const std::filesystem::path& executable) {
    DiscoveredLspServer server;
    server.language = language;
    server.languageToken = languageTokenFor(language);
    server.executable = executable;
    std::error_code error;
    server.available = fs::is_regular_file(executable, error);
    server.source = "manual";
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->manualServers[language] = std::move(server);
}

std::string LspManager::luaWorkspaceConfigurationFor(const DependencyContext& context,
                                                     bool workspaceTrusted) {
    return workspaceConfigurationFor(context, LanguageId::Lua, workspaceTrusted);
}

bool LspManager::enabled() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->enabledValue;
}

void LspManager::setEnabled(bool enabled) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->enabledValue = enabled;
}

void LspManager::openDocument(std::shared_ptr<TextDocument> document, LanguageId language,
                              const DependencyContext& context, bool workspaceTrusted) {
    if (!document || !isServerLanguage(language)) return;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        if (!impl_->enabledValue) return;
    }
    const std::string file = document->path().empty() ? std::string()
                                                      : path::Normalize(path::PathToUtf8(document->path()));
    if (file.empty()) return;
    std::lock_guard<std::mutex> lock(impl_->mutex);
    const auto existing = impl_->openDocuments.find(file);
    if (existing != impl_->openDocuments.end() && existing->second.language == language) {
        impl_->openInServer(language, document, context);
        return;
    }
    if (!impl_->ensureClient(language, context, workspaceTrusted)) return;
    impl_->openInServer(language, document, context);
}

void LspManager::closeDocument(const std::filesystem::path& file) {
    const std::string key = path::Normalize(path::PathToUtf8(file));
    std::lock_guard<std::mutex> lock(impl_->mutex);
    const auto found = impl_->openDocuments.find(key);
    if (found == impl_->openDocuments.end()) return;
    if (LspClient* client = impl_->clientFor(found->second.language)) client->didClose(found->second.uri);
    impl_->openDocuments.erase(found);
}

void LspManager::notifyDocumentChanged(const std::filesystem::path& file) {
    const std::string key = path::Normalize(path::PathToUtf8(file));
    std::lock_guard<std::mutex> lock(impl_->mutex);
    const auto found = impl_->openDocuments.find(key);
    if (found == impl_->openDocuments.end()) return;
    const std::shared_ptr<TextDocument> document = found->second.document.lock();
    if (!document) return;
    LspClient* client = impl_->clientFor(found->second.language);
    if (client == nullptr || !client->ready()) return;
    const auto snapshot = document->snapshot();
    if (!snapshot) return;
    client->didChange(found->second.uri, *snapshot, static_cast<int>(document->revision()));
}

void LspManager::requestCompletion(const std::filesystem::path& file, Size byteOffset,
                                   std::function<void(std::vector<CompletionItem>)> callback) {
    std::shared_ptr<TextDocument> document;
    LspClient* client = nullptr;
    std::string uri;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        document = impl_->documentForPath(path::PathToUtf8(file));
        const auto found = impl_->openDocuments.find(path::Normalize(path::PathToUtf8(file)));
        if (found != impl_->openDocuments.end()) {
            client = impl_->clientFor(found->second.language);
            uri = found->second.uri;
        }
    }
    if (!document || client == nullptr || !client->ready()) {
        if (callback) callback({});
        return;
    }
    const Position position = document->buffer().positionAt(byteOffset);
    const std::string lineText = document->lineText(position.line);
    const std::size_t utf16Column = Utf8ColumnToUtf16Column(lineText, position.column);
    client->requestCompletion(
        uri, position.line, utf16Column,
        [callback = std::move(callback)](std::vector<LspCompletionEntry> entries) {
            std::vector<CompletionItem> items;
            items.reserve(entries.size());
            int rank = 0;
            for (LspCompletionEntry& entry : entries) {
                CompletionItem item;
                item.label = entry.label;
                item.insertText = entry.insertText.empty() ? entry.label : entry.insertText;
                item.filterText = entry.label;
                item.detail = entry.detail;
                item.documentation = entry.documentation;
                item.kind = completionKindFromName(entry.kind);
                item.isSnippet = entry.isSnippet;
                item.score = 2000 - rank++;
                item.source = "lsp";
                items.push_back(std::move(item));
            }
            if (callback) callback(std::move(items));
        });
}

void LspManager::requestDefinition(const std::filesystem::path& file, Size byteOffset,
                                   std::function<void(std::vector<LspLocation>)> callback) {
    std::shared_ptr<TextDocument> document;
    LspClient* client = nullptr;
    std::string uri;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        document = impl_->documentForPath(path::PathToUtf8(file));
        const auto found = impl_->openDocuments.find(path::Normalize(path::PathToUtf8(file)));
        if (found != impl_->openDocuments.end()) {
            client = impl_->clientFor(found->second.language);
            uri = found->second.uri;
        }
    }
    if (!document || client == nullptr || !client->ready()) {
        if (callback) callback({});
        return;
    }
    const Position position = document->buffer().positionAt(byteOffset);
    const std::string lineText = document->lineText(position.line);
    const std::size_t utf16Column = Utf8ColumnToUtf16Column(lineText, position.column);
    client->requestDefinition(uri, position.line, utf16Column,
                              [callback = std::move(callback)](std::vector<LspLocation> locations) {
                                  if (callback) callback(std::move(locations));
                              });
}

void LspManager::requestHover(const std::filesystem::path& file, Size byteOffset,
                              std::function<void(LspHover)> callback) {
    std::shared_ptr<TextDocument> document;
    LspClient* client = nullptr;
    std::string uri;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        document = impl_->documentForPath(path::PathToUtf8(file));
        const auto found = impl_->openDocuments.find(path::Normalize(path::PathToUtf8(file)));
        if (found != impl_->openDocuments.end()) {
            client = impl_->clientFor(found->second.language);
            uri = found->second.uri;
        }
    }
    if (!document || client == nullptr || !client->ready()) {
        if (callback) callback(LspHover{});
        return;
    }
    const Position position = document->buffer().positionAt(byteOffset);
    const std::string lineText = document->lineText(position.line);
    const std::size_t utf16Column = Utf8ColumnToUtf16Column(lineText, position.column);
    client->requestHover(uri, position.line, utf16Column,
                         [callback = std::move(callback)](LspHover hover) {
                             if (callback) callback(std::move(hover));
                         });
}

void LspManager::requestCodeActions(const std::filesystem::path& file, Range range,
                                    std::function<void(std::vector<LspCodeAction>)> callback) {
    std::shared_ptr<TextDocument> document;
    LspClient* client = nullptr;
    std::string uri;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        document = impl_->documentForPath(path::PathToUtf8(file));
        const auto found = impl_->openDocuments.find(path::Normalize(path::PathToUtf8(file)));
        if (found != impl_->openDocuments.end()) {
            client = impl_->clientFor(found->second.language);
            uri = found->second.uri;
        }
    }
    if (!document || client == nullptr || !client->ready()) {
        if (callback) callback({});
        return;
    }
    const auto toLspRange = [&document](const Range& source) {
        LspRange converted;
        const std::string startLine = document->lineText(source.start.line);
        const std::string endLine = document->lineText(source.end.line);
        converted.start.line = source.start.line;
        converted.start.character = Utf8ColumnToUtf16Column(startLine, source.start.column);
        converted.end.line = source.end.line;
        converted.end.character = Utf8ColumnToUtf16Column(endLine, source.end.column);
        return converted;
    };
    client->requestCodeActions(uri, toLspRange(range), {},
                               [callback = std::move(callback)](std::vector<LspCodeAction> actions) {
                                   if (callback) callback(std::move(actions));
                               });
}

void LspManager::requestSemanticTokens(const std::filesystem::path& file,
                                       std::function<void(std::vector<LspSemanticToken>)> callback) {
    LspClient* client = nullptr;
    std::string uri;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        const auto found = impl_->openDocuments.find(path::Normalize(path::PathToUtf8(file)));
        if (found != impl_->openDocuments.end()) {
            client = impl_->clientFor(found->second.language);
            uri = found->second.uri;
        }
    }
    if (client == nullptr || !client->ready()) {
        if (callback) callback({});
        return;
    }
    client->requestSemanticTokens(uri, [callback = std::move(callback)](std::vector<LspSemanticToken> tokens) {
        if (callback) callback(std::move(tokens));
    });
}

LspServerState LspManager::state(LanguageId language) const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    LspClient* client = impl_->clientFor(language);
    return client == nullptr ? LspServerState::Stopped : client->state();
}

std::string LspManager::statusText() const { return impl_->statusText(); }

void LspManager::shutdown() {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    for (auto& entry : impl_->clients) entry.second->stop();
    impl_->clients.clear();
    impl_->openDocuments.clear();
}

}  // namespace npide
