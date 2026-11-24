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
#include <fstream>
#include <iterator>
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
    switch (language) {
        case LanguageId::C:
        case LanguageId::Cpp:
        case LanguageId::Lua:
        case LanguageId::Rust:
        case LanguageId::Python:
        case LanguageId::Go:
        case LanguageId::CSharp:
        case LanguageId::JavaScript:
        case LanguageId::TypeScript:
        case LanguageId::Shell:
            return true;
        default:
            return false;
    }
}

// The LSP `languageId` sent in textDocument/didOpen (not always the internal
// token: bash-language-server expects "shellscript").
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
        case LanguageId::Python:
            return "python";
        case LanguageId::Go:
            return "go";
        case LanguageId::CSharp:
            return "csharp";
        case LanguageId::JavaScript:
            return "javascript";
        case LanguageId::TypeScript:
            return "typescript";
        case LanguageId::Shell:
            return "shellscript";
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
        case LanguageId::Python:
            return "pyright";
        case LanguageId::Go:
            return "gopls";
        case LanguageId::CSharp:
            return "csharp-ls";
        case LanguageId::JavaScript:
        case LanguageId::TypeScript:
            return "typescript-language-server";
        case LanguageId::Shell:
            return "bash-language-server";
        default:
            return "lsp";
    }
}

LanguageId languageFromToken(std::string_view token) {
    std::string lowered;
    lowered.reserve(token.size());
    for (const char c : token) {
        lowered.push_back(static_cast<char>(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c));
    }
    if (lowered == "c") return LanguageId::C;
    if (lowered == "cpp" || lowered == "c++" || lowered == "cxx") return LanguageId::Cpp;
    if (lowered == "lua") return LanguageId::Lua;
    if (lowered == "rust") return LanguageId::Rust;
    if (lowered == "python" || lowered == "py") return LanguageId::Python;
    if (lowered == "go" || lowered == "golang") return LanguageId::Go;
    if (lowered == "csharp" || lowered == "c-sharp" || lowered == "cs") return LanguageId::CSharp;
    if (lowered == "javascript" || lowered == "js") return LanguageId::JavaScript;
    if (lowered == "typescript" || lowered == "ts") return LanguageId::TypeScript;
    if (lowered == "shell" || lowered == "bash" || lowered == "shellscript" || lowered == "sh") {
        return LanguageId::Shell;
    }
    return LanguageId::PlainText;
}

std::vector<std::string> argumentsFor(LanguageId language) {
    switch (language) {
        case LanguageId::Python:
            return {"--stdio"};
        case LanguageId::CSharp:
            return {"-lsp"};
        case LanguageId::JavaScript:
        case LanguageId::TypeScript:
            return {"--stdio"};
        case LanguageId::Shell:
            return {"start"};
        default:
            return {};
    }
}

// Well-known executable names per language (extends languageTokenFor's server).
std::vector<std::string> executableNamesFor(LanguageId language) {
    switch (language) {
        case LanguageId::C:
        case LanguageId::Cpp:
            return {"clangd.exe", "clangd"};
        case LanguageId::Lua:
            return {"lua-language-server.exe", "lua-language-server"};
        case LanguageId::Rust:
            return {"rust-analyzer.exe", "rust-analyzer"};
        case LanguageId::Python:
            return {"pyright-langserver.exe", "pyright-langserver.cmd", "pyright-langserver",
                    "pylsp.exe", "pylsp.cmd", "pylsp"};
        case LanguageId::Go:
            return {"gopls.exe", "gopls"};
        case LanguageId::CSharp:
            return {"csharp-ls.exe", "csharp-ls.cmd", "csharp-ls", "OmniSharp.exe", "omnisharp.exe"};
        case LanguageId::JavaScript:
        case LanguageId::TypeScript:
            return {"typescript-language-server.cmd", "typescript-language-server.exe",
                    "typescript-language-server"};
        case LanguageId::Shell:
            return {"bash-language-server.cmd", "bash-language-server.exe", "bash-language-server"};
        default:
            return {};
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
                        const ToolchainTrustPolicy& policy,
                        std::vector<std::string> arguments = {}) {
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
    server.arguments = std::move(arguments);
    if (server.arguments.empty()) server.arguments = argumentsFor(language);
    server.available = true;
    server.source = source;
    server.source += verdict.level == TrustLevel::L2User ? " [L2]" : " [L1]";
    servers.push_back(std::move(server));
}

std::vector<fs::path> pathDirectories();

// Probes `resources/lsp/servers.json` (user-extensible manifest, never required).
//
//   {
//     "servers": [
//       { "language": "python", "command": "C:/tools/pyright-langserver.cmd",
//         "args": ["--stdio"] }
//     ]
//   }
//
// Relative commands are resolved against the manifest directory, bare names
// against PATH. Every executable still passes ToolchainTrustPolicy, so a
// manifest can never widen the L1/L2 execution rule (SB-I05).
void addManifestServers(std::vector<DiscoveredLspServer>& servers, const AppPaths& paths,
                        const ToolchainTrustPolicy& policy) {
    std::vector<fs::path> candidates;
    const auto addCandidate = [&candidates](const fs::path& directory) {
        if (directory.empty()) return;
        const fs::path file = directory / "servers.json";
        for (const fs::path& existing : candidates) {
            if (path::EqualI(path::PathToUtf8(existing), path::PathToUtf8(file))) return;
        }
        candidates.push_back(file);
    };
    addCandidate(paths.exeDir / "lsp");
    addCandidate(paths.exeDir / "resources" / "lsp");
    addCandidate(paths.exeDir / ".." / "resources" / "lsp");
    addCandidate(paths.baseDir / "lsp");
    std::string content;
    fs::path manifestPath;
    for (const fs::path& candidate : candidates) {
        std::error_code error;
        if (!fs::is_regular_file(candidate, error)) continue;
        std::ifstream stream(candidate, std::ios::binary);
        if (!stream) continue;
        content.assign(std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>());
        if (!content.empty()) {
            manifestPath = candidate;
            break;
        }
    }
    if (content.empty() || content.size() > 512 * 1024) return;
    const json manifest = json::parse(content, nullptr, false);
    if (manifest.is_discarded() || !manifest.is_object()) return;
    const auto serversIt = manifest.find("servers");
    if (serversIt == manifest.end() || !serversIt->is_array()) return;
    const fs::path manifestDir = manifestPath.parent_path();
    const std::vector<fs::path> pathDirs = pathDirectories();
    for (const json& entry : *serversIt) {
        if (!entry.is_object()) continue;
        const std::string languageToken = entry.value("language", std::string());
        const LanguageId language = languageFromToken(languageToken);
        if (language == LanguageId::PlainText) continue;
        std::string command = entry.value("command", std::string());
        if (command.empty()) command = entry.value("executable", std::string());
        if (command.empty()) continue;
        std::vector<std::string> arguments;
        const auto argumentsIt = entry.find("args");
        if (argumentsIt != entry.end() && argumentsIt->is_array()) {
            for (const json& argument : *argumentsIt) {
                if (argument.is_string()) arguments.push_back(argument.get<std::string>());
            }
        }
        const std::string source = entry.value("source", std::string("manifest"));
        fs::path executable(command);
        if (executable.is_relative() && command.find('/') == std::string::npos &&
            command.find('\\') == std::string::npos) {
            for (const fs::path& directory : pathDirs) {
                const fs::path candidate = directory / executable;
                std::error_code error;
                if (!fs::is_regular_file(candidate, error)) continue;
                executable = candidate;
                break;
            }
        } else if (executable.is_relative()) {
            executable = manifestDir / executable;
        }
        addServerIfTrusted(servers, language, executable, source, policy, std::move(arguments));
    }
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
        config.arguments = server.arguments;
        if (config.arguments.empty()) config.arguments = argumentsFor(language);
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
        // Every supported language: probe its well-known executable names on
        // every trusted PATH directory (L1/L2 filtering happens inside
        // addServerIfTrusted).
        const LanguageId serverLanguages[] = {LanguageId::Cpp,        LanguageId::C,
                                              LanguageId::Lua,        LanguageId::Rust,
                                              LanguageId::Python,     LanguageId::Go,
                                              LanguageId::CSharp,     LanguageId::JavaScript,
                                              LanguageId::TypeScript, LanguageId::Shell};
        for (const LanguageId language : serverLanguages) {
            for (const fs::path& directory : pathDirs) {
                for (const std::string& executableName : executableNamesFor(language)) {
                    addServerIfTrusted(found, language, directory / executableName, "PATH", impl->policy);
                }
            }
        }

        // Per-user toolchain installs: cargo, Go, dotnet tools, npm global and
        // Python Scripts directories.
        if (const std::optional<std::string> profile = environmentValue("USERPROFILE"); profile.has_value()) {
            const fs::path home(*profile);
            addServerIfTrusted(found, LanguageId::Rust, home / ".cargo" / "bin" / "rust-analyzer.exe",
                               "cargo", impl->policy);
            addServerIfTrusted(found, LanguageId::Go, home / "go" / "bin" / "gopls.exe", "go", impl->policy);
            addServerIfTrusted(found, LanguageId::CSharp, home / ".dotnet" / "tools" / "csharp-ls.exe",
                               "dotnet-tools", impl->policy);
            addServerIfTrusted(found, LanguageId::CSharp, home / ".dotnet" / "tools" / "omnisharp.exe",
                               "dotnet-tools", impl->policy);
        }
        if (const std::optional<std::string> appData = environmentValue("APPDATA"); appData.has_value()) {
            const fs::path npmDirectory = fs::path(*appData) / "npm";
            addServerIfTrusted(found, LanguageId::Python, npmDirectory / "pyright-langserver.cmd", "npm",
                               impl->policy);
            addServerIfTrusted(found, LanguageId::Python, npmDirectory / "pylsp.cmd", "npm", impl->policy);
            addServerIfTrusted(found, LanguageId::JavaScript,
                               npmDirectory / "typescript-language-server.cmd", "npm", impl->policy);
            addServerIfTrusted(found, LanguageId::TypeScript,
                               npmDirectory / "typescript-language-server.cmd", "npm", impl->policy);
            addServerIfTrusted(found, LanguageId::Shell, npmDirectory / "bash-language-server.cmd", "npm",
                               impl->policy);
        }
        if (const std::optional<std::string> localAppData = environmentValue("LOCALAPPDATA");
            localAppData.has_value()) {
            const fs::path pythonRoot = fs::path(*localAppData) / "Programs" / "Python";
            std::error_code error;
            if (fs::is_directory(pythonRoot, error)) {
                for (fs::directory_iterator it(pythonRoot, fs::directory_options::skip_permission_denied, error),
                     end;
                     it != end && !error; it.increment(error)) {
                    if (!it->is_directory(error)) continue;
                    const fs::path scripts = it->path() / "Scripts";
                    addServerIfTrusted(found, LanguageId::Python, scripts / "pyright-langserver.exe", "pip",
                                       impl->policy);
                    addServerIfTrusted(found, LanguageId::Python, scripts / "pylsp.exe", "pip", impl->policy);
                }
            }
            const fs::path windowsApps = fs::path(*localAppData) / "Microsoft" / "WindowsApps";
            for (const LanguageId language : {LanguageId::Python, LanguageId::Go, LanguageId::Shell}) {
                for (const std::string& executableName : executableNamesFor(language)) {
                    addServerIfTrusted(found, language, windowsApps / executableName, "WindowsApps",
                                       impl->policy);
                }
            }
        }

        // User-extensible manifest (resources/lsp/servers.json).
        addManifestServers(found, impl->appPaths, impl->policy);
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

std::vector<DiscoveredLspServer> LspManager::discoveredFor(LanguageId language) const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    std::vector<DiscoveredLspServer> result;
    for (const DiscoveredLspServer& server : impl_->servers) {
        if (server.language == language) result.push_back(server);
    }
    return result;
}

bool LspManager::supportsLanguage(LanguageId language) { return isServerLanguage(language); }

std::string LspManager::installHintFor(LanguageId language) {
    switch (language) {
        case LanguageId::C:
        case LanguageId::Cpp:
            return "clangd（LLVM 安装包或 Visual Studio 的 LLVM 文件夹）";
        case LanguageId::Lua:
            return "lua-language-server";
        case LanguageId::Rust:
            return "rust-analyzer（rustup component add rust-analyzer）";
        case LanguageId::Python:
            return "pyright（npm i -g pyright）或 python-lsp-server（pip install python-lsp-server）";
        case LanguageId::Go:
            return "gopls（go install golang.org/x/tools/gopls@latest）";
        case LanguageId::CSharp:
            return "csharp-ls（dotnet tool install -g csharp-ls）或 OmniSharp";
        case LanguageId::JavaScript:
        case LanguageId::TypeScript:
            return "typescript-language-server（npm i -g typescript-language-server typescript）";
        case LanguageId::Shell:
            return "bash-language-server（npm i -g bash-language-server）";
        default:
            return {};
    }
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

void LspManager::requestReferences(const std::filesystem::path& file, Size byteOffset,
                                   bool includeDeclaration,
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
    client->requestReferences(uri, position.line, utf16Column, includeDeclaration,
                              [callback = std::move(callback)](
                                  std::vector<LspLocation> locations) {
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

void LspManager::requestSignatureHelp(const std::filesystem::path& file, Size byteOffset,
                                      std::function<void(SignatureHelp)> callback) {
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
        if (callback) callback(SignatureHelp{});
        return;
    }
    const Position position = document->buffer().positionAt(byteOffset);
    const std::string lineText = document->lineText(position.line);
    const std::size_t utf16Column = Utf8ColumnToUtf16Column(lineText, position.column);
    client->requestSignatureHelp(uri, position.line, utf16Column,
                                 [callback = std::move(callback)](SignatureHelp help) {
                                     if (callback) callback(std::move(help));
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
