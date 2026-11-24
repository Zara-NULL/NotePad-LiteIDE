// SPDX-License-Identifier: MIT
// NotePad-LiteIDE - language identity mapping (extension / file name based).
#include "core/LanguageId.hpp"

#include <algorithm>
#include <cctype>
#include <string>
#include <string_view>
#include <vector>

namespace npide {

namespace {

struct ExtensionEntry {
    std::string_view extension;  // without leading dot, lower case
    LanguageId language;
};

// Keep this table deterministic: the first matching entry wins.
constexpr ExtensionEntry kExtensions[] = {
    {"c", LanguageId::C},
    // Headers are treated as C++ (the project itself and C++ grammar both rely
    // on this; C headers still highlight with the C++ grammar).
    {"h", LanguageId::Cpp},
    {"cc", LanguageId::Cpp},
    {"cpp", LanguageId::Cpp},
    {"cxx", LanguageId::Cpp},
    {"c++", LanguageId::Cpp},
    {"hpp", LanguageId::Cpp},
    {"hxx", LanguageId::Cpp},
    {"hh", LanguageId::Cpp},
    {"h++", LanguageId::Cpp},
    {"ipp", LanguageId::Cpp},
    {"inl", LanguageId::Cpp},
    {"ixx", LanguageId::Cpp},
    {"lua", LanguageId::Lua},
    {"json", LanguageId::Json},
    {"jsonc", LanguageId::Jsonc},
    {"md", LanguageId::Markdown},
    {"markdown", LanguageId::Markdown},
    {"mdx", LanguageId::Markdown},
    {"cmake", LanguageId::CMake},
    {"ps1", LanguageId::PowerShell},
    {"psm1", LanguageId::PowerShell},
    {"psd1", LanguageId::PowerShell},
    {"bat", LanguageId::Batch},
    {"cmd", LanguageId::Batch},
    {"rs", LanguageId::Rust},
    {"go", LanguageId::Go},
    {"cs", LanguageId::CSharp},
    {"js", LanguageId::JavaScript},
    {"mjs", LanguageId::JavaScript},
    {"cjs", LanguageId::JavaScript},
    {"jsx", LanguageId::JavaScript},
    {"ts", LanguageId::TypeScript},
    {"tsx", LanguageId::TypeScript},
    {"mts", LanguageId::TypeScript},
    {"cts", LanguageId::TypeScript},
    {"yaml", LanguageId::Yaml},
    {"yml", LanguageId::Yaml},
    {"toml", LanguageId::Toml},
    {"py", LanguageId::Python},
    {"pyw", LanguageId::Python},
    {"pyi", LanguageId::Python},
    {"sh", LanguageId::Shell},
    {"bash", LanguageId::Shell},
    {"zsh", LanguageId::Shell},
    {"fish", LanguageId::Shell},
    {"ksh", LanguageId::Shell},
    {"sql", LanguageId::Sql},
    {"html", LanguageId::Html},
    {"htm", LanguageId::Html},
    {"xhtml", LanguageId::Html},
    {"xml", LanguageId::Xml},
    {"csproj", LanguageId::Xml},
    {"vcxproj", LanguageId::Xml},
    {"xaml", LanguageId::Xml},
    {"svg", LanguageId::Xml},
    {"css", LanguageId::Css},
    {"scss", LanguageId::Css},
    {"less", LanguageId::Css},
    {"java", LanguageId::Java},
    {"ini", LanguageId::Ini},
    {"cfg", LanguageId::Ini},
    {"conf", LanguageId::Ini},
    {"properties", LanguageId::Ini},
    {"mk", LanguageId::Makefile},
    {"make", LanguageId::Makefile},
    {"dockerfile", LanguageId::Dockerfile},
    {"txt", LanguageId::PlainText},
    {"log", LanguageId::PlainText},
};

char LowerAscii(char value) noexcept {
    if (value >= 'A' && value <= 'Z') {
        return static_cast<char>(value - 'A' + 'a');
    }
    return value;
}

std::string LowerCopy(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    for (char value : text) {
        out.push_back(LowerAscii(value));
    }
    return out;
}

bool EqualsIgnoreCaseAscii(std::string_view left, std::string_view right) noexcept {
    if (left.size() != right.size()) {
        return false;
    }
    for (std::size_t index = 0; index < left.size(); ++index) {
        if (LowerAscii(left[index]) != LowerAscii(right[index])) {
            return false;
        }
    }
    return true;
}

std::string_view FileNameOf(std::string_view path) noexcept {
    const std::size_t slash = path.find_last_of("\\/");
    if (slash == std::string_view::npos) {
        return path;
    }
    return path.substr(slash + 1);
}

}  // namespace

const char* ToString(LanguageId id) {
    switch (id) {
        case LanguageId::PlainText:
            return "plaintext";
        case LanguageId::C:
            return "c";
        case LanguageId::Cpp:
            return "cpp";
        case LanguageId::Lua:
            return "lua";
        case LanguageId::Json:
            return "json";
        case LanguageId::Jsonc:
            return "jsonc";
        case LanguageId::Markdown:
            return "markdown";
        case LanguageId::CMake:
            return "cmake";
        case LanguageId::PowerShell:
            return "powershell";
        case LanguageId::Batch:
            return "batch";
        case LanguageId::Rust:
            return "rust";
        case LanguageId::Go:
            return "go";
        case LanguageId::CSharp:
            return "csharp";
        case LanguageId::JavaScript:
            return "javascript";
        case LanguageId::TypeScript:
            return "typescript";
        case LanguageId::Yaml:
            return "yaml";
        case LanguageId::Toml:
            return "toml";
        case LanguageId::Python:
            return "python";
        case LanguageId::Shell:
            return "shell";
        case LanguageId::Sql:
            return "sql";
        case LanguageId::Html:
            return "html";
        case LanguageId::Xml:
            return "xml";
        case LanguageId::Css:
            return "css";
        case LanguageId::Java:
            return "java";
        case LanguageId::Ini:
            return "ini";
        case LanguageId::Makefile:
            return "makefile";
        case LanguageId::Dockerfile:
            return "dockerfile";
        case LanguageId::Count:
            break;
    }
    return "plaintext";
}

const char* DisplayName(LanguageId id) {
    switch (id) {
        case LanguageId::PlainText:
            return "Plain Text";
        case LanguageId::C:
            return "C";
        case LanguageId::Cpp:
            return "C++";
        case LanguageId::Lua:
            return "Lua";
        case LanguageId::Json:
            return "JSON";
        case LanguageId::Jsonc:
            return "JSON with Comments";
        case LanguageId::Markdown:
            return "Markdown";
        case LanguageId::CMake:
            return "CMake";
        case LanguageId::PowerShell:
            return "PowerShell";
        case LanguageId::Batch:
            return "Batch";
        case LanguageId::Rust:
            return "Rust";
        case LanguageId::Go:
            return "Go";
        case LanguageId::CSharp:
            return "C#";
        case LanguageId::JavaScript:
            return "JavaScript";
        case LanguageId::TypeScript:
            return "TypeScript";
        case LanguageId::Yaml:
            return "YAML";
        case LanguageId::Toml:
            return "TOML";
        case LanguageId::Python:
            return "Python";
        case LanguageId::Shell:
            return "Shell";
        case LanguageId::Sql:
            return "SQL";
        case LanguageId::Html:
            return "HTML";
        case LanguageId::Xml:
            return "XML";
        case LanguageId::Css:
            return "CSS";
        case LanguageId::Java:
            return "Java";
        case LanguageId::Ini:
            return "INI";
        case LanguageId::Makefile:
            return "Makefile";
        case LanguageId::Dockerfile:
            return "Dockerfile";
        case LanguageId::Count:
            break;
    }
    return "Plain Text";
}

LanguageId LanguageFromExtension(std::string_view extension) {
    std::string_view trimmed = extension;
    while (!trimmed.empty() && (trimmed.front() == ' ' || trimmed.front() == '\t')) {
        trimmed.remove_prefix(1);
    }
    while (!trimmed.empty() && (trimmed.back() == ' ' || trimmed.back() == '\t' ||
                                trimmed.back() == '.')) {
        trimmed.remove_suffix(1);
    }
    if (!trimmed.empty() && trimmed.front() == '.') {
        trimmed.remove_prefix(1);
    }
    if (trimmed.empty()) {
        return LanguageId::PlainText;
    }
    const std::string lowered = LowerCopy(trimmed);
    for (const ExtensionEntry& entry : kExtensions) {
        if (entry.extension == lowered) {
            return entry.language;
        }
    }
    return LanguageId::PlainText;
}

LanguageId LanguageFromPath(std::string_view path) {
    const std::string_view fileName = FileNameOf(path);
    if (EqualsIgnoreCaseAscii(fileName, "CMakeLists.txt") ||
        EqualsIgnoreCaseAscii(fileName, "CMakeCache.txt")) {
        return LanguageId::CMake;
    }
    // .luarc.json / .luacheckrc are JSON-with-comments configuration files, not
    // Lua sources (FUNC-R6-04).
    if (EqualsIgnoreCaseAscii(fileName, ".luarc.json") ||
        EqualsIgnoreCaseAscii(fileName, ".luacheckrc")) {
        return LanguageId::Jsonc;
    }
    if (EqualsIgnoreCaseAscii(fileName, ".clangd") ||
        EqualsIgnoreCaseAscii(fileName, ".clang-format") ||
        EqualsIgnoreCaseAscii(fileName, ".clang-tidy")) {
        return LanguageId::Yaml;  // YAML-ish config files
    }
    // Extension-less build/deploy files (T1.2).
    if (EqualsIgnoreCaseAscii(fileName, "Makefile") || EqualsIgnoreCaseAscii(fileName, "makefile") ||
        EqualsIgnoreCaseAscii(fileName, "GNUmakefile") || EqualsIgnoreCaseAscii(fileName, "BSDmakefile")) {
        return LanguageId::Makefile;
    }
    if (EqualsIgnoreCaseAscii(fileName, "Dockerfile") || EqualsIgnoreCaseAscii(fileName, "dockerfile") ||
        EqualsIgnoreCaseAscii(fileName, "Containerfile")) {
        return LanguageId::Dockerfile;
    }
    if (EqualsIgnoreCaseAscii(fileName, ".editorconfig")) {
        return LanguageId::Ini;
    }
    if (EqualsIgnoreCaseAscii(fileName, ".profile") || EqualsIgnoreCaseAscii(fileName, ".bashrc") ||
        EqualsIgnoreCaseAscii(fileName, ".zshrc") || EqualsIgnoreCaseAscii(fileName, ".bash_profile")) {
        return LanguageId::Shell;
    }
    const std::size_t dot = fileName.find_last_of('.');
    if (dot == std::string_view::npos || dot == 0) {
        return LanguageId::PlainText;
    }
    return LanguageFromExtension(fileName.substr(dot));
}

namespace {

std::string_view FirstLineOf(std::string_view prefix) {
    const std::size_t end = prefix.find_first_of("\r\n");
    return prefix.substr(0, end == std::string_view::npos ? prefix.size() : end);
}

bool ContainsIgnoreCase(std::string_view text, std::string_view word) {
    if (word.empty() || word.size() > text.size()) return false;
    for (std::size_t i = 0; i + word.size() <= text.size(); ++i) {
        if (EqualsIgnoreCaseAscii(text.substr(i, word.size()), word)) return true;
    }
    return false;
}

std::string_view TrimLeadingSpaces(std::string_view text) {
    while (!text.empty() && (text.front() == ' ' || text.front() == '\t')) text.remove_prefix(1);
    return text;
}

}  // namespace

LanguageId LanguageFromContent(std::string_view prefix) {
    if (prefix.empty()) return LanguageId::PlainText;
    if (prefix.size() >= 3 && static_cast<unsigned char>(prefix[0]) == 0xEF &&
        static_cast<unsigned char>(prefix[1]) == 0xBB && static_cast<unsigned char>(prefix[2]) == 0xBF) {
        prefix.remove_prefix(3);
    }
    const std::string_view first = FirstLineOf(prefix);
    const std::string_view trimmed = TrimLeadingSpaces(first);
    if (trimmed.rfind("#!", 0) == 0) {
        if (ContainsIgnoreCase(first, "bash") || ContainsIgnoreCase(first, "zsh") ||
            ContainsIgnoreCase(first, "ksh") || ContainsIgnoreCase(first, "fish") ||
            ContainsIgnoreCase(first, "sh")) {
            return LanguageId::Shell;
        }
        if (ContainsIgnoreCase(first, "python")) return LanguageId::Python;
        if (ContainsIgnoreCase(first, "node") || ContainsIgnoreCase(first, "deno") ||
            ContainsIgnoreCase(first, "bun")) {
            return LanguageId::JavaScript;
        }
        return LanguageId::PlainText;
    }
    if (trimmed.rfind("<?xml", 0) == 0) return LanguageId::Xml;
    if (ContainsIgnoreCase(trimmed.substr(0, 15), "doctype html") || trimmed.rfind("<html", 0) == 0 ||
        ContainsIgnoreCase(trimmed.substr(0, 6), "<html")) {
        return LanguageId::Html;
    }
    if (trimmed.size() > 2 && trimmed.front() == '[' && trimmed.back() == ']' &&
        trimmed.find(' ') == std::string_view::npos) {
        return LanguageId::Ini;
    }
    for (const char* instruction : {"FROM ", "RUN ", "COPY ", "ADD ", "ENTRYPOINT ", "CMD ", "WORKDIR ",
                                    "ENV ", "ARG ", "EXPOSE ", "VOLUME ", "USER ", "LABEL "}) {
        if (trimmed.rfind(instruction, 0) == 0) return LanguageId::Dockerfile;
    }
    if (!trimmed.empty() && trimmed.back() == ':' && trimmed.find(' ') == std::string_view::npos) {
        return LanguageId::Makefile;
    }
    // `target: prerequisites` (e.g. "all: build") is Makefile syntax.
    const std::size_t colon = trimmed.find(':');
    if (colon != std::string_view::npos && colon + 1 < trimmed.size() &&
        (trimmed[colon + 1] == ' ' || trimmed[colon + 1] == '\t')) {
        bool targetOnly = colon > 0;
        for (std::size_t i = 0; i < colon; ++i) {
            const char c = trimmed[i];
            if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
                  c == '_' || c == '-' || c == '.' || c == '/' || c == '%')) {
                targetOnly = false;
                break;
            }
        }
        if (targetOnly) return LanguageId::Makefile;
    }
    if (!first.empty() && first.front() == '\t') return LanguageId::Makefile;
    return LanguageId::PlainText;
}

std::string_view LineCommentToken(LanguageId id) {
    switch (id) {
        case LanguageId::C:
        case LanguageId::Cpp:
        case LanguageId::Rust:
        case LanguageId::Go:
        case LanguageId::CSharp:
        case LanguageId::JavaScript:
        case LanguageId::TypeScript:
            return "//";
        case LanguageId::Lua:
            return "--";
        case LanguageId::Jsonc:
            return "//";
        case LanguageId::CMake:
        case LanguageId::Python:
        case LanguageId::Yaml:
        case LanguageId::Toml:
        case LanguageId::Shell:
        case LanguageId::Ini:
        case LanguageId::Makefile:
        case LanguageId::Dockerfile:
            return "#";
        case LanguageId::Sql:
            return "--";
        case LanguageId::Html:
        case LanguageId::Xml:
            return "<!--";
        case LanguageId::Css:
            return "/*";
        case LanguageId::Java:
            return "//";
        case LanguageId::PowerShell:
            return "#";
        case LanguageId::Batch:
            return "REM ";
        case LanguageId::Markdown:
            return "<!--";
        case LanguageId::Json:
        case LanguageId::PlainText:
        case LanguageId::Count:
            return {};
    }
    return {};
}

bool IsCodeLanguage(LanguageId id) noexcept {
    switch (id) {
        case LanguageId::PlainText:
        case LanguageId::Markdown:
        case LanguageId::Count:
            return false;
        default:
            return true;
    }
}

}  // namespace npide
