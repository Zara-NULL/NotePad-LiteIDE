// SPDX-License-Identifier: MIT
// Static dependency scanning + virtual LSP project context (FR-17 / FR-19 /
// SB-I04). Nothing here ever runs a compiler, CMake, Lua or Cargo; only text
// files from the project root are parsed in-process.
#include "intelligence/ContextDependencyResolver.hpp"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "core/Encoding.hpp"
#include "core/LanguageId.hpp"
#include "core/PathUtil.hpp"
#include "core/StringUtil.hpp"
#include "intelligence/LanguageRegistry.hpp"
#include "intelligence/ProjectRootSniffer.hpp"
#include "security/Limits.hpp"

#pragma warning(push)
#pragma warning(disable : 4244 4267 4456 4458 4459 4611 4820)
#include <nlohmann/json.hpp>
#pragma warning(pop)

namespace npide {
namespace {

namespace fs = std::filesystem;

constexpr std::size_t kMaxStaticReadBytes = 8ull * 1024 * 1024;

// _wdupenv_s keeps the /W4 /sdl build warning free (no C4996 getenv); the
// value is converted to UTF-8 immediately (SR-07).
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

// UTF-8 path rendered with forward slashes for JSON / LSP payloads. Keeps
// the pre-SR-07 generic_string() shape while guaranteeing UTF-8 output.
std::string utf8GenericPath(const fs::path& value) {
    std::string text = path::PathToUtf8(value);
    for (char& c : text) {
        if (c == '\\') c = '/';
    }
    return text;
}

bool readTextFile(const fs::path& path, std::string* out) {
    std::error_code error;
    const auto size = fs::file_size(path, error);
    if (error || size > kMaxStaticReadBytes) return false;
    std::ifstream stream(path, std::ios::binary);
    if (!stream) return false;
    out->assign(std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>());
    return true;
}

bool isRegularFile(const fs::path& path) {
    std::error_code error;
    return fs::is_regular_file(path, error);
}

bool isDirectory(const fs::path& path) {
    std::error_code error;
    return fs::is_directory(path, error);
}

std::string lowerAscii(std::string_view text) {
    std::string result;
    result.reserve(text.size());
    for (char c : text) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
        result.push_back(c);
    }
    return result;
}

void addUniquePath(std::vector<fs::path>& paths, const fs::path& path) {
    if (path.empty()) return;
    const fs::path normalized = path.lexically_normal();
    const std::string candidate = lowerAscii(path::PathToUtf8(normalized));
    for (const fs::path& existing : paths) {
        if (lowerAscii(path::PathToUtf8(existing)) == candidate) return;
    }
    paths.push_back(normalized);
}

// Splits a CMake argument list respecting quoted strings.
std::vector<std::string> splitCMakeArguments(std::string_view content) {
    std::vector<std::string> arguments;
    std::size_t i = 0;
    while (i < content.size()) {
        while (i < content.size() && (content[i] == ' ' || content[i] == '\t' || content[i] == '\n' ||
                                      content[i] == '\r')) {
            ++i;
        }
        if (i >= content.size()) break;
        std::string token;
        if (content[i] == '"') {
            ++i;
            while (i < content.size() && content[i] != '"') {
                if (content[i] == '\\' && i + 1 < content.size()) ++i;
                token.push_back(content[i]);
                ++i;
            }
            if (i < content.size()) ++i;
        } else {
            while (i < content.size() && content[i] != ' ' && content[i] != '\t' && content[i] != '\n' &&
                   content[i] != '\r') {
                token.push_back(content[i]);
                ++i;
            }
        }
        if (!token.empty()) arguments.push_back(std::move(token));
    }
    return arguments;
}

std::string replaceAll(std::string text, std::string_view from, std::string_view to) {
    return str::ReplaceAll(text, from, to);
}

// Finds `command(` occurrences and returns their argument text.
std::vector<std::string> extractCMakeCommands(const std::string& content, std::string_view command) {
    std::vector<std::string> result;
    const std::string lowered = lowerAscii(content);
    const std::string needle = std::string(command) + "(";
    std::size_t search = 0;
    while (true) {
        const std::size_t found = lowered.find(needle, search);
        if (found == std::string::npos) break;
        const std::size_t open = found + needle.size() - 1;
        std::size_t depth = 0;
        std::size_t i = open;
        bool inQuote = false;
        for (; i < content.size(); ++i) {
            const char c = content[i];
            if (c == '"') {
                inQuote = !inQuote;
            } else if (!inQuote) {
                if (c == '(') {
                    ++depth;
                } else if (c == ')') {
                    --depth;
                    if (depth == 0) break;
                }
            }
        }
        if (i >= content.size()) break;
        result.push_back(content.substr(open + 1, i - open - 1));
        search = i + 1;
    }
    return result;
}

constexpr const char* kIncludeDirectoriesKeywords[] = {
    "include_directories", "target_include_directories",
};

std::string compilerExecutableFor(const std::string& compilerId, LanguageId language) {
    const std::string lowered = lowerAscii(compilerId);
    if (lowered.find("clang") != std::string::npos) {
        return language == LanguageId::C ? "clang.exe" : "clang++.exe";
    }
    if (lowered.find("gcc") != std::string::npos || lowered.find("mingw") != std::string::npos) {
        return language == LanguageId::C ? "gcc.exe" : "g++.exe";
    }
    return "cl.exe";
}

std::vector<std::string> defaultDefines() {
    std::vector<std::string> defines;
    defines.push_back("_WIN32");
    defines.push_back("_MSC_VER=1941");
    return defines;
}

}  // namespace

ContextDependencyResolver::ContextDependencyResolver() {
    // LUA_PATH style search patterns, statically parsed (never executed).
    if (const std::optional<std::string> luaPath = environmentValue("LUA_PATH"); luaPath.has_value()) {
        for (std::string_view entry : str::Split(*luaPath, ';')) {
            std::string_view trimmed = str::Trim(entry);
            if (trimmed.empty()) continue;
            luaSearchPaths_.push_back(fs::path(std::string(trimmed)));
        }
    }
    if (luaSearchPaths_.empty()) {
        luaSearchPaths_.push_back(fs::path("?.lua"));
        luaSearchPaths_.push_back(fs::path("?/init.lua"));
    }
}

void ContextDependencyResolver::setProjectInfo(const ProjectInfo& project) {
    project_ = project;
    projectIncludeDirs_.clear();
    if (project_.found) scanProjectIncludeDirectories(project_.root);
}

void ContextDependencyResolver::setToolchainContext(std::vector<std::filesystem::path> systemIncludeDirs,
                                                    std::vector<std::string> defines, std::string cStandard,
                                                    std::string cppStandard, std::string compilerId) {
    systemIncludeDirs_ = std::move(systemIncludeDirs);
    defines_ = std::move(defines);
    cStandard_ = cStandard.empty() ? "c17" : std::move(cStandard);
    cppStandard_ = cppStandard.empty() ? "c++20" : std::move(cppStandard);
    compilerId_ = std::move(compilerId);
}

void ContextDependencyResolver::setLuaContext(std::vector<std::filesystem::path> luaSearchPaths,
                                              std::string luaVersion) {
    if (!luaSearchPaths.empty()) luaSearchPaths_ = std::move(luaSearchPaths);
    luaVersion_ = std::move(luaVersion);
}

std::vector<IncludeReference> ContextDependencyResolver::scanIncludes(std::string_view text) const {
    std::vector<IncludeReference> result;
    std::size_t offset = 0;
    Size line = 0;
    while (offset <= text.size()) {
        const std::size_t eol = text.find('\n', offset);
        const std::size_t end = eol == std::string_view::npos ? text.size() : eol;
        const std::string_view lineText = text.substr(offset, end - offset);
        std::size_t i = 0;
        while (i < lineText.size() && (lineText[i] == ' ' || lineText[i] == '\t')) ++i;
        if (i < lineText.size() && lineText[i] == '#') {
            std::size_t directiveStart = i + 1;
            while (directiveStart < lineText.size() &&
                   (lineText[directiveStart] == ' ' || lineText[directiveStart] == '\t')) {
                ++directiveStart;
            }
            if (lineText.substr(directiveStart, 7) == "include") {
                std::size_t cursor = directiveStart + 7;
                while (cursor < lineText.size() && (lineText[cursor] == ' ' || lineText[cursor] == '\t')) {
                    ++cursor;
                }
                if (cursor < lineText.size() && (lineText[cursor] == '"' || lineText[cursor] == '<')) {
                    const char opener = lineText[cursor];
                    const char closer = opener == '"' ? '"' : '>';
                    const std::size_t close = lineText.find(closer, cursor + 1);
                    if (close != std::string_view::npos && close > cursor + 1) {
                        IncludeReference reference;
                        reference.text = std::string(lineText.substr(cursor + 1, close - cursor - 1));
                        reference.systemInclude = opener == '<';
                        reference.line = line;
                        reference.column = i;
                        result.push_back(std::move(reference));
                    }
                }
            }
        }
        (void)line;
        if (eol == std::string_view::npos) break;
        offset = eol + 1;
        ++line;
    }
    return result;
}

std::vector<LuaModuleReference> ContextDependencyResolver::scanLuaModules(std::string_view text) const {
    std::vector<LuaModuleReference> result;
    std::size_t offset = 0;
    Size line = 0;
    while (offset <= text.size()) {
        const std::size_t eol = text.find('\n', offset);
        const std::size_t end = eol == std::string_view::npos ? text.size() : eol;
        const std::string_view lineText = text.substr(offset, end - offset);
        const auto extract = [&lineText, &result, line](std::string_view keyword) {
            std::size_t search = 0;
            while (true) {
                const std::size_t found = lineText.find(keyword, search);
                if (found == std::string_view::npos) break;
                std::size_t cursor = found + keyword.size();
                while (cursor < lineText.size() && (lineText[cursor] == ' ' || lineText[cursor] == '\t')) {
                    ++cursor;
                }
                if (cursor < lineText.size() && lineText[cursor] == '(') ++cursor;
                while (cursor < lineText.size() && (lineText[cursor] == ' ' || lineText[cursor] == '\t')) {
                    ++cursor;
                }
                if (cursor < lineText.size() && (lineText[cursor] == '"' || lineText[cursor] == '\'')) {
                    const char quote = lineText[cursor];
                    const std::size_t close = lineText.find(quote, cursor + 1);
                    if (close != std::string_view::npos && close > cursor + 1) {
                        LuaModuleReference reference;
                        reference.moduleName = std::string(lineText.substr(cursor + 1, close - cursor - 1));
                        reference.line = line;
                        result.push_back(std::move(reference));
                    }
                }
                search = found + keyword.size();
            }
        };
        extract("require");
        extract("dofile");
        if (eol == std::string_view::npos) break;
        offset = eol + 1;
        ++line;
    }
    return result;
}

namespace {

bool startsWithAsciiWord(std::string_view text, std::string_view word) {
    if (text.size() < word.size()) return false;
    if (lowerAscii(text.substr(0, word.size())) != lowerAscii(word)) return false;
    if (text.size() == word.size()) return true;
    if (!word.empty() && (word.back() == ' ' || word.back() == '\t')) return true;
    return !(std::isalnum(static_cast<unsigned char>(text[word.size()])) || text[word.size()] == '_');
}

std::string stripQuotes(std::string_view value) {
    std::string_view trimmed = str::Trim(value);
    if (trimmed.size() >= 2 && (trimmed.front() == '"' || trimmed.front() == '\'' || trimmed.front() == '`') &&
        trimmed.back() == trimmed.front()) {
        return std::string(trimmed.substr(1, trimmed.size() - 2));
    }
    return std::string(trimmed);
}

// Extracts the module specifier of a JS/TS import / require / re-export line.
std::string jsModuleSpecifier(std::string_view line) {
    for (const std::string_view marker : {"from", "require", "import"}) {
        Size search = 0;
        while (search < line.size()) {
            const Size found = line.find(marker, search);
            if (found == std::string_view::npos) break;
            if (!startsWithAsciiWord(line.substr(found), marker)) {
                search = found + marker.size();
                continue;
            }
            Size cursor = found + marker.size();
            while (cursor < line.size() && (line[cursor] == ' ' || line[cursor] == '\t' ||
                                            line[cursor] == '(')) {
                ++cursor;
            }
            if (cursor < line.size() && (line[cursor] == '"' || line[cursor] == '\'' || line[cursor] == '`')) {
                const char quote = line[cursor];
                const Size close = line.find(quote, cursor + 1);
                if (close != std::string_view::npos && close > cursor + 1) {
                    return std::string(line.substr(cursor + 1, close - cursor - 1));
                }
            }
            search = found + marker.size();
        }
    }
    return {};
}

}  // namespace

std::vector<std::string> ContextDependencyResolver::scanImports(std::string_view text,
                                                                LanguageId language) const {
    std::vector<std::string> result;
    bool goImportBlock = false;
    std::size_t offset = 0;
    while (offset <= text.size()) {
        const std::size_t eol = text.find('\n', offset);
        const std::size_t end = eol == std::string_view::npos ? text.size() : eol;
        const std::string_view line = str::Trim(text.substr(offset, end - offset));
        if (!line.empty() && line.front() != '/' && line.front() != '*' && line.front() != '-' &&
            line.front() != '#') {
            switch (language) {
                case LanguageId::Python: {
                    if (startsWithAsciiWord(line, "from ")) {
                        const std::string_view rest = str::Trim(line.substr(5));
                        const Size keyword = rest.find(" import");
                        const std::string_view module =
                            keyword == std::string_view::npos ? rest : str::Trim(rest.substr(0, keyword));
                        if (!module.empty()) result.emplace_back(module);
                    } else if (startsWithAsciiWord(line, "import ")) {
                        std::string_view rest = str::Trim(line.substr(7));
                        while (!rest.empty()) {
                            const Size comma = rest.find(',');
                            std::string_view part = comma == std::string_view::npos ? rest : rest.substr(0, comma);
                            const Size alias = part.find(" as ");
                            if (alias != std::string_view::npos) part = part.substr(0, alias);
                            part = str::Trim(part);
                            if (!part.empty()) result.emplace_back(part);
                            if (comma == std::string_view::npos) break;
                            rest = str::Trim(rest.substr(comma + 1));
                        }
                    }
                    break;
                }
                case LanguageId::JavaScript:
                case LanguageId::TypeScript: {
                    const std::string specifier = jsModuleSpecifier(line);
                    if (!specifier.empty()) result.push_back(specifier);
                    break;
                }
                case LanguageId::Go: {
                    if (goImportBlock) {
                        if (line.rfind(')', 0) == 0) {
                            goImportBlock = false;
                        } else {
                            const std::string specifier = stripQuotes(line);
                            if (!specifier.empty()) result.push_back(specifier);
                        }
                    } else if (startsWithAsciiWord(line, "import")) {
                        const std::string_view rest = str::Trim(line.substr(6));
                        if (rest.rfind('(', 0) == 0) {
                            goImportBlock = true;
                        } else {
                            const std::string specifier = stripQuotes(rest);
                            if (!specifier.empty()) result.push_back(specifier);
                        }
                    }
                    break;
                }
                case LanguageId::CSharp: {
                    if (startsWithAsciiWord(line, "using ") && line.find('(') == std::string_view::npos) {
                        std::string_view rest = str::Trim(line.substr(6));
                        if (rest.rfind("static ", 0) == 0) rest = str::Trim(rest.substr(7));
                        const Size assign = rest.find('=');
                        if (assign != std::string_view::npos) rest = str::Trim(rest.substr(assign + 1));
                        while (!rest.empty() && rest.back() == ';') rest.remove_suffix(1);
                        rest = str::Trim(rest);
                        if (!rest.empty() && rest.size() < 256) result.emplace_back(rest);
                    }
                    break;
                }
                case LanguageId::Rust: {
                    if (startsWithAsciiWord(line, "use ") || startsWithAsciiWord(line, "pub use ")) {
                        const Size keyword = line.find("use ");
                        std::string_view rest = str::Trim(line.substr(keyword + 4));
                        const Size brace = rest.find('{');
                        if (brace != std::string_view::npos) rest = str::Trim(rest.substr(0, brace));
                        while (!rest.empty() && (rest.back() == ';' || rest.back() == ':')) rest.remove_suffix(1);
                        if (!rest.empty() && rest.size() < 256) result.emplace_back(rest);
                    } else if (startsWithAsciiWord(line, "mod ") || startsWithAsciiWord(line, "pub mod ")) {
                        const Size keyword = line.find("mod ");
                        std::string_view rest = str::Trim(line.substr(keyword + 4));
                        while (!rest.empty() && rest.back() == ';') rest.remove_suffix(1);
                        if (!rest.empty() && rest.size() < 128) result.emplace_back(rest);
                    }
                    break;
                }
                case LanguageId::Shell: {
                    if (startsWithAsciiWord(line, "source ") || line.rfind(". ", 0) == 0) {
                        const Size keyword = line.rfind(". ", 0) == 0 ? 2 : 7;
                        const std::string value = stripQuotes(line.substr(keyword));
                        if (!value.empty()) result.push_back(value);
                    }
                    break;
                }
                default:
                    break;
            }
        }
        if (eol == std::string_view::npos) break;
        offset = eol + 1;
    }
    return result;
}

std::optional<std::filesystem::path> ContextDependencyResolver::resolveInclude(
    const IncludeReference& reference, const std::filesystem::path& currentFile) const {
    if (reference.text.empty()) return std::nullopt;
    const fs::path relative(reference.text);
    std::vector<fs::path> directories;
    if (!currentFile.empty()) directories.push_back(currentFile.parent_path());
    for (const fs::path& directory : includeDirectoriesFor(currentFile)) directories.push_back(directory);
    for (const fs::path& directory : systemIncludeDirs_) directories.push_back(directory);
    for (const fs::path& directory : directories) {
        if (directory.empty()) continue;
        const fs::path candidate = relative.is_absolute() ? relative : directory / relative;
        if (isRegularFile(candidate)) return candidate.lexically_normal();
    }
    if (relative.is_absolute() && isRegularFile(relative)) return relative.lexically_normal();
    return std::nullopt;
}

std::optional<std::filesystem::path> ContextDependencyResolver::resolveLuaModule(
    std::string_view moduleName) const {
    if (moduleName.empty()) return std::nullopt;
    std::string module(moduleName);
    if (str::EndsWithI(module, ".lua")) module.resize(module.size() - 4);
    std::string relative = module;
    std::replace(relative.begin(), relative.end(), '.', '/');
    std::vector<fs::path> searchRoots;
    if (project_.found) addUniquePath(searchRoots, project_.root);
    for (const fs::path& entry : luaSearchPaths_) {
        const std::string pattern = path::PathToUtf8(entry);
        if (pattern.find('?') == std::string::npos) {
            addUniquePath(searchRoots, entry);
        }
    }
    for (const fs::path& root : searchRoots) {
        const fs::path direct = root / (relative + ".lua");
        if (isRegularFile(direct)) return direct.lexically_normal();
        const fs::path init = root / relative / "init.lua";
        if (isRegularFile(init)) return init.lexically_normal();
    }
    for (const fs::path& entry : luaSearchPaths_) {
        std::string pattern = path::PathToUtf8(entry);
        if (pattern.find('?') == std::string::npos) continue;
        std::string expanded = replaceAll(pattern, "?", relative);
        std::replace(expanded.begin(), expanded.end(), '\\', '/');
        const fs::path candidate(expanded);
        const fs::path absolute = candidate.is_absolute() ? candidate : (project_.found ? project_.root / candidate : candidate);
        if (isRegularFile(absolute)) return absolute.lexically_normal();
    }
    return std::nullopt;
}

std::vector<std::filesystem::path> ContextDependencyResolver::includeDirectoriesFor(
    const std::filesystem::path& currentFile) const {
    std::vector<fs::path> directories;
    if (!currentFile.empty()) addUniquePath(directories, currentFile.parent_path());
    if (project_.found) {
        addUniquePath(directories, project_.root);
        addUniquePath(directories, project_.root / "include");
        addUniquePath(directories, project_.root / "src");
        addUniquePath(directories, project_.root / "inc");
    }
    for (const fs::path& directory : projectIncludeDirs_) addUniquePath(directories, directory);
    return directories;
}

void ContextDependencyResolver::scanProjectIncludeDirectories(const std::filesystem::path& projectRoot) {
    projectIncludeDirs_.clear();
    if (projectRoot.empty() || !isDirectory(projectRoot)) return;
    std::error_code error;
    for (const char* candidate : {"CMakeLists.txt", "compile_commands.json"}) {
        const fs::path path = projectRoot / candidate;
        if (!isRegularFile(path)) continue;
        if (std::string_view(candidate) == "compile_commands.json") {
            scanCompileCommands(path);
            continue;
        }
        std::string content;
        if (!readTextFile(path, &content)) continue;
        for (const char* command : kIncludeDirectoriesKeywords) {
            for (const std::string& argumentsText : extractCMakeCommands(content, command)) {
                for (std::string argument : splitCMakeArguments(argumentsText)) {
                    argument = replaceAll(argument, "${CMAKE_CURRENT_SOURCE_DIR}", utf8GenericPath(projectRoot));
                    argument = replaceAll(argument, "${PROJECT_SOURCE_DIR}", utf8GenericPath(projectRoot));
                    argument = replaceAll(argument, "${CMAKE_SOURCE_DIR}", utf8GenericPath(projectRoot));
                    argument = replaceAll(argument, "${CMAKE_CURRENT_LIST_DIR}", utf8GenericPath(projectRoot));
                    if (argument.empty()) continue;
                    const std::string lowered = lowerAscii(argument);
                    if (lowered == "before" || lowered == "after" || lowered == "system" || lowered == "public" ||
                        lowered == "private" || lowered == "interface" || lowered == "debug" ||
                        lowered == "optimized" || lowered == "general") {
                        continue;
                    }
                    if (argument.find("$<") != std::string::npos || argument.find("${") != std::string::npos) {
                        continue;  // generator expressions / unresolved variables
                    }
                    fs::path directory(argument);
                    if (directory.is_relative()) directory = projectRoot / directory;
                    addUniquePath(projectIncludeDirs_, directory);
                }
            }
        }
    }
    (void)error;
}

void ContextDependencyResolver::scanCompileCommands(const std::filesystem::path& compileCommandsJson) {
    std::string content;
    if (!readTextFile(compileCommandsJson, &content)) return;
    const nlohmann::json document = nlohmann::json::parse(content, nullptr, false);
    if (document.is_discarded() || !document.is_array()) return;
    for (const nlohmann::json& entry : document) {
        if (!entry.is_object()) continue;
        const std::string directory = entry.value("directory", std::string());
        std::vector<std::string> arguments;
        if (entry.contains("arguments") && entry["arguments"].is_array()) {
            for (const nlohmann::json& argument : entry["arguments"]) {
                if (argument.is_string()) arguments.push_back(argument.get<std::string>());
            }
        } else if (entry.contains("command") && entry["command"].is_string()) {
            arguments = splitCMakeArguments(entry["command"].get<std::string>());
        }
        std::vector<std::string> includes;
        for (std::size_t i = 0; i < arguments.size(); ++i) {
            const std::string& argument = arguments[i];
            std::string include;
            if ((argument == "-I" || argument == "/I" || argument == "-isystem" || argument == "-imsvc") &&
                i + 1 < arguments.size()) {
                include = arguments[++i];
            } else if (argument.size() > 2 && (argument.rfind("-I", 0) == 0)) {
                include = argument.substr(2);
            } else if (argument.size() > 2 && (argument.rfind("/I", 0) == 0)) {
                include = argument.substr(2);
            } else if (argument.rfind("-isystem", 0) == 0 && argument.size() > 8) {
                // "-isystem" is 8 characters: support both "-isystem/dir" and
                // "-isystem=/dir" without truncating the first path character
                // (R2.4 / BR-09 / DEV-03).
                include = argument.substr(8);
                if (!include.empty() && include.front() == '=') include.erase(0, 1);
            }
            if (include.empty()) continue;
            fs::path directoryPath(include);
            if (directoryPath.is_relative() && !directory.empty()) directoryPath = fs::path(directory) / directoryPath;
            addUniquePath(projectIncludeDirs_, directoryPath);
        }
    }
}

DocumentDependencyScan ContextDependencyResolver::scanForDocument(
    const std::filesystem::path& file, LanguageId language, std::string_view text) const {
    DocumentDependencyScan scan;
    scan.file = file;
    scan.language = language;
    const fs::path baseDir = file.parent_path();
    const fs::path projectRoot = project_.found ? project_.root : baseDir;

    const auto isFile = [](const fs::path& candidate) {
        std::error_code error;
        return !candidate.empty() && fs::is_regular_file(candidate, error);
    };
    const auto firstExisting = [&isFile](const std::vector<fs::path>& candidates) -> fs::path {
        for (const fs::path& candidate : candidates) {
            if (isFile(candidate)) return candidate.lexically_normal();
        }
        return {};
    };
    const auto weightFor = [&baseDir, &projectRoot](const fs::path& resolved) -> double {
        if (resolved.empty()) return 0.4;
        const fs::path parent = resolved.parent_path().lexically_normal();
        if (parent == baseDir.lexically_normal()) return 1.0;
        const std::string root = lowerAscii(path::PathToUtf8(projectRoot.lexically_normal()));
        std::string candidate = lowerAscii(path::PathToUtf8(resolved.lexically_normal()));
        if (!root.empty() && candidate.rfind(root, 0) == 0) return 0.8;
        return 0.6;
    };
    const auto resolveImport = [&](const std::string& module) -> fs::path {
        if (module.empty() || module.size() > 512) return {};
        std::string relative = module;
        switch (language) {
            case LanguageId::Python: {
                std::replace(relative.begin(), relative.end(), '.', '/');
                return firstExisting({baseDir / (relative + ".py"), projectRoot / (relative + ".py"),
                                      baseDir / relative / "__init__.py",
                                      projectRoot / relative / "__init__.py"});
            }
            case LanguageId::JavaScript:
            case LanguageId::TypeScript: {
                std::vector<fs::path> candidates;
                const bool pathLike = relative.rfind(".", 0) == 0 || relative.rfind("/", 0) == 0;
                const fs::path origin = pathLike ? baseDir : (projectRoot / "node_modules");
                const fs::path target = (origin / relative).lexically_normal();
                for (const char* extension : {"", ".ts", ".tsx", ".js", ".jsx", ".mjs", ".cjs", ".json"}) {
                    candidates.push_back(target.string() + extension);
                }
                for (const char* extension : {".ts", ".tsx", ".js", ".jsx"}) {
                    candidates.push_back(target / (std::string("index") + extension));
                }
                return firstExisting(candidates);
            }
            case LanguageId::Rust: {
                std::string path = relative;
                for (const std::string_view prefix : {"crate::", "self::", "super::"}) {
                    if (path.rfind(prefix, 0) == 0) {
                        path = path.substr(prefix.size());
                        break;
                    }
                }
                std::string converted;
                converted.reserve(path.size());
                for (std::size_t i = 0; i < path.size(); ++i) {
                    if (path[i] == ':' && i + 1 < path.size() && path[i + 1] == ':') {
                        converted.push_back('/');
                        ++i;
                    } else if (path[i] == ':') {
                        continue;
                    } else {
                        converted.push_back(path[i]);
                    }
                }
                return firstExisting({baseDir / (converted + ".rs"), baseDir / converted / "mod.rs",
                                      projectRoot / "src" / (converted + ".rs"),
                                      projectRoot / "src" / converted / "mod.rs"});
            }
            case LanguageId::CSharp: {
                std::string converted = relative;
                std::replace(converted.begin(), converted.end(), '.', '/');
                return firstExisting({baseDir / (converted + ".cs"), projectRoot / (converted + ".cs")});
            }
            case LanguageId::Go:
            case LanguageId::Shell: {
                return firstExisting({baseDir / relative, projectRoot / relative,
                                      baseDir / (relative + ".sh"), baseDir / (relative + ".go")});
            }
            default:
                return {};
        }
    };
    const auto addEdge = [&scan, &weightFor](DependencyEdge edge) {
        edge.weight = weightFor(edge.resolved);
        scan.edges.push_back(std::move(edge));
    };

    scan.includes = language == LanguageId::C || language == LanguageId::Cpp ||
                            language == LanguageId::CSharp || language == LanguageId::Rust
                        ? scanIncludes(text)
                        : std::vector<IncludeReference>{};
    for (const IncludeReference& include : scan.includes) {
        DependencyEdge edge;
        edge.text = include.text;
        edge.systemInclude = include.systemInclude;
        edge.line = include.line;
        edge.column = include.column;
        edge.resolved = resolveInclude(include, file).value_or(fs::path());
        addEdge(std::move(edge));
    }
    if (language == LanguageId::Lua) {
        scan.modules = scanLuaModules(text);
        for (const LuaModuleReference& module : scan.modules) {
            DependencyEdge edge;
            edge.text = module.moduleName;
            edge.line = module.line;
            edge.resolved = resolveLuaModule(module.moduleName).value_or(fs::path());
            addEdge(std::move(edge));
        }
    }
    scan.imports = scanImports(text, language);
    for (const std::string& module : scan.imports) {
        DependencyEdge edge;
        edge.text = module;
        edge.systemInclude = module.find('.') == 0;
        edge.resolved = resolveImport(module);
        addEdge(std::move(edge));
    }
    std::stable_sort(scan.edges.begin(), scan.edges.end(),
                     [](const DependencyEdge& a, const DependencyEdge& b) { return a.weight > b.weight; });
    std::vector<std::string> seen;
    for (const DependencyEdge& edge : scan.edges) {
        if (edge.resolved.empty()) continue;
        const std::string key = lowerAscii(path::PathToUtf8(edge.resolved));
        bool duplicate = false;
        for (const std::string& existing : seen) {
            if (existing == key) {
                duplicate = true;
                break;
            }
        }
        if (duplicate) continue;
        seen.push_back(key);
        scan.dependencyFiles.push_back(edge.resolved);
        if (scan.dependencyFiles.size() >= 512) break;
    }
    scan.context = buildDependencyContext(file, text);
    return scan;
}

std::vector<std::string> ContextDependencyResolver::preferredFilesFor(
    const DocumentDependencyScan& scan) const {
    std::vector<std::string> result;
    result.reserve(scan.dependencyFiles.size());
    for (const fs::path& file : scan.dependencyFiles) {
        result.push_back(path::PathToUtf8(file));
    }
    return result;
}

DependencyContext ContextDependencyResolver::buildDependencyContext(
    const std::filesystem::path& currentFile, std::string_view /*text*/) const {
    DependencyContext context;
    context.projectRoot = project_.found ? project_.root : currentFile.parent_path();
    context.buildSystem = ToString(project_.buildSystem);
    context.cStandard = cStandard_;
    context.cppStandard = cppStandard_;
    context.preprocessorDefines = defines_;
    for (const std::string& define : defaultDefines()) {
        if (std::find(context.preprocessorDefines.begin(), context.preprocessorDefines.end(), define) ==
            context.preprocessorDefines.end()) {
            context.preprocessorDefines.push_back(define);
        }
    }
    context.includeDirectories = includeDirectoriesFor(currentFile);
    for (const fs::path& directory : systemIncludeDirs_) addUniquePath(context.includeDirectories, directory);

    // Virtual compile_commands.json (FR-19): clangd consumes fallbackFlags and
    // the generated JSON is also shown/tested as a virtual document.
    const LanguageId language = LanguageRegistry::fromPath(path::PathToUtf8(currentFile));
    const std::string compiler = compilerExecutableFor(compilerId_, language);
    nlohmann::json arguments = nlohmann::json::array();
    arguments.push_back(compiler);
    arguments.push_back(language == LanguageId::C ? ("-std=" + cStandard_) : ("-std=" + cppStandard_));
    for (const std::string& define : context.preprocessorDefines) arguments.push_back("-D" + define);
    for (const fs::path& directory : context.includeDirectories) arguments.push_back("-I" + utf8GenericPath(directory));
    arguments.push_back("-c");
    arguments.push_back(utf8GenericPath(currentFile));
    nlohmann::json entry = nlohmann::json::object();
    entry["directory"] = utf8GenericPath(context.projectRoot);
    entry["file"] = utf8GenericPath(currentFile);
    entry["arguments"] = std::move(arguments);
    nlohmann::json database = nlohmann::json::array();
    database.push_back(std::move(entry));
    context.virtualCompileCommands = database.dump();

    // Virtual .luarc.json: module search paths for lua-language-server.
    nlohmann::json luaSearchPaths = nlohmann::json::array();
    for (const fs::path& entryPath : luaSearchPaths_) {
        std::string pattern = path::PathToUtf8(entryPath);
        const std::size_t question = pattern.find('?');
        if (question != std::string::npos) pattern = pattern.substr(0, question);
        while (pattern.size() > 1 && (pattern.back() == '/' || pattern.back() == '\\')) pattern.pop_back();
        if (pattern.empty()) continue;
        fs::path directory(pattern);
        if (directory.is_relative() && project_.found) directory = project_.root / directory;
        luaSearchPaths.push_back(utf8GenericPath(directory));
    }
    if (project_.found) {
        bool hasProject = false;
        for (const auto& existing : luaSearchPaths) {
            if (existing.is_string() && existing.get<std::string>() == utf8GenericPath(project_.root)) hasProject = true;
        }
        if (!hasProject) luaSearchPaths.push_back(utf8GenericPath(project_.root));
    }
    nlohmann::json luarc = nlohmann::json::object();
    luarc["runtime.version"] = luaVersion_.empty() ? std::string("Lua 5.4") : luaVersion_;
    // SB-I05 / VULN-05: never allow a workspace-controlled Lua plugin to be
    // loaded by lua-language-server. The untrusted project's own on-disk
    // .luarc.json is never merged here; these overrides are authoritative and
    // are re-applied by LspManager::workspaceConfigurationFor as well.
    luarc["runtime.plugin"] = "";
    luarc["runtime.pluginArgs"] = nlohmann::json::array();
    luarc["workspace.library"] = luaSearchPaths;
    luarc["workspace.checkThirdParty"] = false;
    luarc["diagnostics.globals"] = nlohmann::json::array();
    context.virtualLuarc = luarc.dump(2);
    context.luaSearchPaths.clear();
    for (const auto& path : luaSearchPaths) {
        if (path.is_string()) context.luaSearchPaths.push_back(fs::path(path.get<std::string>()));
    }
    context.luaVersion = luaVersion_;
    return context;
}

}  // namespace npide
