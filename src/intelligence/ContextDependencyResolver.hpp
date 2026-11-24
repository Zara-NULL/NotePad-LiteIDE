// SPDX-License-Identifier: MIT
// Cross-file dependency resolution + in-memory LSP project context
// (FR-17 / FR-19 / SB-I04: static parsing only, never executes project files).
#pragma once

#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "core/LanguageId.hpp"
#include "core/Types.hpp"
#include "intelligence/ProjectRootSniffer.hpp"

namespace npide {

struct IncludeReference {
    std::string text;          // raw include argument, e.g. "vector" or "src/foo.hpp"
    bool systemInclude = false; // <...> form
    Size line = 0;
    Size column = 0;
};

struct LuaModuleReference {
    std::string moduleName;    // "utils" / "a.b"
    Size line = 0;
};

struct DependencyContext {
    std::filesystem::path projectRoot;
    std::vector<std::filesystem::path> includeDirectories;
    std::vector<std::string> preprocessorDefines;
    std::string cppStandard = "c++20";
    std::string cStandard = "c17";
    std::vector<std::filesystem::path> luaSearchPaths;
    std::string luaVersion;
    std::string buildSystem;

    // Modelled as Virtual Documents for LSP injection:
    std::string virtualCompileCommands;  // JSON text of compile_commands.json
    std::string virtualLuarc;            // JSON text of a .luarc.json
};

// One resolved (or unresolved) cross-file dependency edge with a ranking
// weight used by F12 / Shift+F12 / completion (v1.2.0 T0.3 / T2.4).
struct DependencyEdge {
    std::string text;                         // raw include / import text
    bool systemInclude = false;               // <...> or a stdlib import
    Size line = 0;
    Size column = 0;
    std::filesystem::path resolved;           // empty when unresolved
    double weight = 0.5;                      // 1.0 same dir, 0.8 project, 0.5 system/unresolved
};

// Result of a single-document dependency sniff. Directly consumable by the UI:
// `context` is injected into LspManager::openDocument, while
// `dependencyFiles` feeds WorkspaceSymbolIndex::setPreferredFiles.
struct DocumentDependencyScan {
    std::filesystem::path file;
    LanguageId language = LanguageId::PlainText;
    std::vector<IncludeReference> includes;
    std::vector<LuaModuleReference> modules;
    std::vector<std::string> imports;      // Python / JS / TS / Go / C# / Rust import tokens
    std::vector<DependencyEdge> edges;     // resolved include/module/import edges
    std::vector<std::filesystem::path> dependencyFiles;  // unique, weight-sorted
    DependencyContext context;

    bool empty() const { return includes.empty() && modules.empty() && imports.empty(); }
};

class ContextDependencyResolver {
public:
    ContextDependencyResolver();

    void setProjectInfo(const ProjectInfo& project);
    void setToolchainContext(std::vector<std::filesystem::path> systemIncludeDirs,
                             std::vector<std::string> defines,
                             std::string cStandard, std::string cppStandard,
                             std::string compilerId);
    void setLuaContext(std::vector<std::filesystem::path> luaSearchPaths,
                       std::string luaVersion);

    // Static scan (SB-I04): only reads text, never invokes a compiler.
    std::vector<IncludeReference> scanIncludes(std::string_view text) const;
    std::vector<LuaModuleReference> scanLuaModules(std::string_view text) const;

    // Multi-language import sniffing: Python `import x` / `from x import y`,
    // JS/TS `import ... from 'x'` / `require('x')`, Go `import "x"`, C#
    // `using X;`, Rust `use ...` / `mod x;`, Shell `source x`. Returns the raw
    // module/namespace strings (never executes anything).
    std::vector<std::string> scanImports(std::string_view text, LanguageId language) const;

    // One-call entry point for the UI (T0.3): scans the document, resolves every
    // dependency against the project/toolchain context, ranks the resolved files
    // and returns the DependencyContext to inject into the LSP manager.
    DocumentDependencyScan scanForDocument(const std::filesystem::path& file, LanguageId language,
                                           std::string_view text) const;

    // Resolved dependency file paths as UTF-8 strings, ordered by weight (for
    // WorkspaceSymbolIndex::setPreferredFiles).
    std::vector<std::string> preferredFilesFor(const DocumentDependencyScan& scan) const;

    // Resolves an include against: current file dir -> project include dirs ->
    // toolchain standard library / SDK include dirs.
    std::optional<std::filesystem::path> resolveInclude(
        const IncludeReference& reference,
        const std::filesystem::path& currentFile) const;
    std::optional<std::filesystem::path> resolveLuaModule(std::string_view moduleName) const;

    std::vector<std::filesystem::path> includeDirectoriesFor(
        const std::filesystem::path& currentFile) const;

    // Synthesizes the virtual compile_commands.json / .luarc.json used by
    // FR-19 to stop false "missing standard library" diagnostics.
    DependencyContext buildDependencyContext(const std::filesystem::path& currentFile,
                                             std::string_view text) const;

    // Reads CMakeLists.txt include_directories()/target_include_directories()
    // and compile_commands.json statically (never runs CMake).
    void scanProjectIncludeDirectories(const std::filesystem::path& projectRoot);
    void scanCompileCommands(const std::filesystem::path& compileCommandsJson);

private:
    ProjectInfo project_;
    std::vector<std::filesystem::path> systemIncludeDirs_;
    std::vector<std::filesystem::path> projectIncludeDirs_;
    std::vector<std::string> defines_;
    std::string cStandard_ = "c17";
    std::string cppStandard_ = "c++20";
    std::string compilerId_;
    std::vector<std::filesystem::path> luaSearchPaths_;
    std::string luaVersion_;
};

}  // namespace npide
