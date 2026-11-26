// SPDX-License-Identifier: MIT
// NotePad-LiteIDE - language identity mapping (extension / file name based).
#include "core/LanguageId.hpp"

#include <algorithm>
#include <cctype>
#include <iterator>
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

bool IsAsciiSpace(char c) noexcept {
    return c == ' ' || c == '\t' || c == '\r' || c == '\f' || c == '\v';
}

bool IsAsciiDigit(char c) noexcept { return c >= '0' && c <= '9'; }

// Last path component of an interpreter path ("/usr/local/bin/python3" ->
// "python3"). Both separators are accepted because shebangs are also written on
// Windows (Git Bash / WSL paths).
std::string_view BaseNameOf(std::string_view path) noexcept {
    while (!path.empty() && (path.front() == '"' || path.front() == '\'')) path.remove_prefix(1);
    while (!path.empty() && (path.back() == '"' || path.back() == '\'')) path.remove_suffix(1);
    const std::size_t slash = path.find_last_of("/\\");
    return slash == std::string_view::npos ? path : path.substr(slash + 1);
}

// "python", "python2", "python3", "python3.11" - never "python-config" or an
// unrelated path containing "python".
bool IsPythonInterpreter(std::string_view base) noexcept {
    constexpr std::string_view kPrefix = "python";
    if (base.size() < kPrefix.size() || base.substr(0, kPrefix.size()) != kPrefix) return false;
    for (std::size_t i = kPrefix.size(); i < base.size(); ++i) {
        if (!IsAsciiDigit(base[i]) && base[i] != '.') return false;
    }
    return true;
}

// Parses a `#!` shebang line into the interpreter basename and maps it to the
// language. `env` is unwrapped (`env -S python3`, `env VAR=1 bash`, ...) and only
// the exact program basename is matched so a path that merely contains "sh"
// (e.g. `/usr/local/share/tools/python3`) can never be misread as Shell
// (HL-R8-02 / R8-56).
LanguageId LanguageFromShebang(std::string_view firstLine) {
    std::string_view rest = firstLine.substr(2);
    std::string_view tokens[16];
    std::size_t tokenCount = 0;
    std::size_t cursor = 0;
    while (cursor < rest.size() && tokenCount < std::size(tokens)) {
        while (cursor < rest.size() && IsAsciiSpace(rest[cursor])) ++cursor;
        if (cursor >= rest.size()) break;
        const std::size_t start = cursor;
        while (cursor < rest.size() && !IsAsciiSpace(rest[cursor])) ++cursor;
        tokens[tokenCount++] = rest.substr(start, cursor - start);
    }
    if (tokenCount == 0) return LanguageId::PlainText;

    std::size_t command = 0;
    if (BaseNameOf(tokens[0]) == "env") {
        std::size_t index = 1;
        bool splitString = false;
        while (index < tokenCount) {
            const std::string_view token = tokens[index];
            if (token == "-S" || token == "--split-string") {
                splitString = true;
                ++index;
                break;
            }
            if (token == "-u" || token == "--unset") {
                index += 2;  // option + its argument
                continue;
            }
            if (token.size() > 1 && token.front() == '-') {
                ++index;  // other env flags
                continue;
            }
            // VAR=value assignments (not absolute paths) come before the command.
            if (token.find('=') != std::string_view::npos && !token.empty() &&
                token.front() != '/' && token.front() != '.') {
                ++index;
                continue;
            }
            break;
        }
        if (index >= tokenCount) return LanguageId::PlainText;
        command = index;
        if (splitString) {
            // `env -S "python3 -u"` keeps the whole command string in one token:
            // the interpreter is its first whitespace-separated word.
            std::string_view token = tokens[command];
            while (!token.empty() && (token.front() == '"' || token.front() == '\'')) {
                token.remove_prefix(1);
            }
            const std::size_t space = token.find_first_of(" \t");
            if (space != std::string_view::npos) token = token.substr(0, space);
            if (token.empty()) return LanguageId::PlainText;
            const std::string_view base = BaseNameOf(token);
            if (base == "bash" || base == "sh" || base == "zsh" || base == "fish" || base == "ksh" ||
                base == "dash" || base == "ash") {
                return LanguageId::Shell;
            }
            if (IsPythonInterpreter(base)) return LanguageId::Python;
            if (base == "pwsh" || base == "powershell") return LanguageId::PowerShell;
            if (base == "node" || base == "nodejs" || base == "deno" || base == "bun") {
                return LanguageId::JavaScript;
            }
            return LanguageId::PlainText;
        }
    }

    const std::string_view base = BaseNameOf(tokens[command]);
    if (base == "bash" || base == "sh" || base == "zsh" || base == "fish" || base == "ksh" ||
        base == "dash" || base == "ash") {
        return LanguageId::Shell;
    }
    if (IsPythonInterpreter(base)) return LanguageId::Python;
    if (base == "pwsh" || base == "powershell") return LanguageId::PowerShell;
    if (base == "node" || base == "nodejs" || base == "deno" || base == "bun") {
        return LanguageId::JavaScript;
    }
    return LanguageId::PlainText;
}

// True when the target part of a make rule line is plausible (`all`, `build/obj`,
// `.PHONY`, ...) and is not a variable assignment or a URL-looking token.
bool LooksLikeMakeTarget(std::string_view line) {
    if (line.empty() || line.front() == '\t') return false;
    if (line.front() == '#' || line.front() == ' ') return false;
    // Make variable assignments (`CC = gcc`, `CFLAGS := -O2`) are not rules.
    const std::size_t colon = line.find(':');
    if (colon == std::string_view::npos) return false;
    if (colon == 0) return false;
    const char next = colon + 1 < line.size() ? line[colon + 1] : '\0';
    if (next != '\0' && next != ':' && !IsAsciiSpace(next)) return false;
    for (std::size_t i = 0; i < colon; ++i) {
        const char c = line[i];
        if (c == '=' || c == '#' || c == ';' || c == '"' || c == '\'') return false;
        if (IsAsciiSpace(c)) return false;  // Make targets never contain spaces.
        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || IsAsciiDigit(c) || c == '_' ||
              c == '-' || c == '.' || c == '/' || c == '%' || c == '$' || c == '(' || c == ')' ||
              c == '*' || c == '?' || c == '[' || c == ']' || c == '~' || c == '+')) {
            return false;
        }
    }
    return true;
}

// A genuine Makefile needs at least one rule (target line) followed by a
// tab-indented recipe line. Plain `key: value` text, HTTP headers and YAML
// mappings never satisfy that, so they no longer get misclassified (HL-R8-02).
bool LooksLikeMakefile(std::string_view prefix) {
    bool sawTarget = false;
    std::size_t lineStart = 0;
    while (lineStart <= prefix.size()) {
        std::size_t lineEnd = prefix.find('\n', lineStart);
        if (lineEnd == std::string_view::npos) lineEnd = prefix.size();
        std::string_view line = prefix.substr(lineStart, lineEnd - lineStart);
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        if (!line.empty() && line.front() == '\t') {
            if (sawTarget) return true;  // rule + recipe
        } else if (LooksLikeMakeTarget(line) || line.rfind("include ", 0) == 0 ||
                   line.rfind("include\t", 0) == 0) {
            sawTarget = true;
        }
        if (lineEnd >= prefix.size()) break;
        lineStart = lineEnd + 1;
    }
    return false;
}

// `[1,2,3]`, `["a", "b"]` / `[ ]` are JSON arrays, not INI sections.
bool LooksLikeIniSection(std::string_view line) {
    if (line.size() <= 2 || line.front() != '[' || line.back() != ']') return false;
    const std::string_view body = line.substr(1, line.size() - 2);
    if (body.empty()) return false;
    for (const char c : body) {
        if (c == ',' || c == '"' || c == '\'' || c == '{' || c == '}' || c == ':' || c == '=' ||
            IsAsciiSpace(c)) {
            return false;
        }
    }
    return true;
}

// TOML-R12-01 / BR-104 / RAC-95: one dot-separated segment of a table header.
// A segment is either a bare key (`[A-Za-z0-9_-]+`) or a quoted key. Quoted keys
// must be complete (both delimiters present, at least one payload char) and may
// not contain an unescaped delimiter of the same kind; `["]` and `[']` are
// therefore rejected instead of being read as a 1-char quoted key.
bool ValidTomlKeySegment(std::string_view segment) {
    if (segment.empty()) return false;
    const char front = segment.front();
    if (front == '"') {
        if (segment.size() < 2 || segment.back() != '"') return false;
        bool escaped = false;
        for (std::size_t i = 1; i + 1 < segment.size(); ++i) {
            const char c = segment[i];
            if (escaped) {
                escaped = false;
            } else if (c == '\\') {
                escaped = true;
            } else if (c == '"') {
                return false;  // unescaped inner delimiter ends the key early
            }
        }
        return !escaped;  // dangling `\` means the closing quote was escaped
    }
    if (front == '\'') {
        if (segment.size() < 2 || segment.back() != '\'') return false;
        // A single-line literal key cannot contain a single quote at all.
        for (std::size_t i = 1; i + 1 < segment.size(); ++i) {
            if (segment[i] == '\'') return false;
        }
        return true;
    }
    for (const char c : segment) {
        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || IsAsciiDigit(c) || c == '_' ||
              c == '-')) {
            return false;
        }
    }
    return true;
}

// True for a single-line TOML table header (`[a.b]`, `["quoted key"]`,
// `[[array-of-table]]`). Unlike the INI check this accepts dotted and quoted
// keys while still rejecting JSON-ish arrays (`[1, 2]`).
//
// TOML-R11-01 / BR-99 / RAC-89 (v1.4.2): v1.4.1 only required a leading `[` and
// a trailing `]`, so the *unbalanced* `[[abc]` slipped through: it stripped two
// leading and one trailing bracket and validated the bare key `ab`. An
// array-of-tables header now needs the mirrored closing `]]`, and the body may
// not be a quoted, comma-separated list - that shape is a JSON 2-D string array
// (`[["a", "b"]]`), never a TOML dotted key.
//
// TOML-R12-01 / BR-104 / RAC-95 (v1.4.3): splitting on the first `.` without
// looking at quotes tore `["a.b"]` / `[["a.b"]]` into the invalid pieces `"a`
// and `b"` (legal TOML was rejected) while `["a", "b"]` / `["]` / `[']` passed
// (JSON arrays and malformed keys were accepted). The scan below is a small
// quote-aware state machine: `"..."` (with `\"` escapes) and `'...'` suppress
// both the dot split and the comma rejection, so the former defects are fixed in
// both directions.
bool LooksLikeTomlTableHeader(std::string_view line) {
    if (line.size() <= 2 || line.front() != '[' || line.back() != ']') return false;
    const bool arrayTable = line.size() >= 4 && line[1] == '[';
    if (arrayTable && line[line.size() - 2] != ']') return false;  // `[[abc]` rejected
    const std::size_t open = arrayTable ? 2 : 1;
    const std::size_t close = line.size() - (arrayTable ? 2 : 1);
    if (open >= close) return false;
    const std::string_view body = line.substr(open, close - open);
    if (body.empty()) return false;

    std::size_t segmentStart = 0;
    bool inDoubleQuote = false;
    bool inSingleQuote = false;
    bool escaped = false;
    for (std::size_t i = 0; i < body.size(); ++i) {
        const char c = body[i];
        if (inDoubleQuote) {
            if (escaped) {
                escaped = false;
            } else if (c == '\\') {
                escaped = true;
            } else if (c == '"') {
                inDoubleQuote = false;
            }
            continue;
        }
        if (inSingleQuote) {
            if (c == '\'') inSingleQuote = false;
            continue;
        }
        if (c == '"') {
            inDoubleQuote = true;
            continue;
        }
        if (c == '\'') {
            inSingleQuote = true;
            continue;
        }
        // An unquoted comma means the body is a JSON array (1-D `["a", "b"]` or
        // 2-D `[["a", "b"]]`), never a TOML dotted key.
        if (c == ',') return false;
        // Only an unquoted dot separates key segments, so a dot inside a quoted
        // key (`["a.b"]`, `[[tool.features]]` has none, `['c.d'.e]`) is kept.
        if (c == '.') {
            if (!ValidTomlKeySegment(body.substr(segmentStart, i - segmentStart))) return false;
            segmentStart = i + 1;
        }
    }
    if (inDoubleQuote || inSingleQuote || escaped) return false;
    return ValidTomlKeySegment(body.substr(segmentStart));
}

bool IsTomlBooleanValue(std::string_view value) {
    return value == "true" || value == "false";
}

// Extension-less TOML sniffing (TOML-R9-02 / BR-72 / RAC-63, tightened by
// TOML-R10-02 / BR-81): a `[[table]]`, a known TOML/Cargo section name
// (`[package]`), or a section followed by a quoted/array/inline-table value
// means TOML. A lone `k = "v"` without any `[section]` is NOT enough: the
// R10-02 report showed it hijacked extension-less Dockerfile / Makefile / Shell
// files (`ENV A="1"`, `FLAGS = "x"`, `FOO="bar"`, `[[ -f x ]]`). The caller now
// also runs this *after* the Dockerfile/Makefile detectors.
bool PrefixLooksLikeToml(std::string_view prefix) {
    constexpr std::string_view kKnownTomlTables[] = {
        "package", "dependencies", "dev-dependencies", "build-dependencies", "workspace",
        "features", "profile", "tool", "target", "lib", "bin", "patch", "replace"};
    bool sawSection = false;
    bool sawArrayTable = false;
    bool sawTomlValue = false;
    bool sawKnownTable = false;
    std::size_t lineStart = 0;
    while (lineStart <= prefix.size()) {
        std::size_t lineEnd = prefix.find('\n', lineStart);
        if (lineEnd == std::string_view::npos) lineEnd = prefix.size();
        std::string_view line = prefix.substr(lineStart, lineEnd - lineStart);
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        const std::string_view body = TrimLeadingSpaces(line);
        if (!body.empty() && body.front() != '#') {
            // Both `[table]` and `[[array-of-table]]` must pass the strict
            // header validator (balanced quotes/brackets, no command-line
            // expression such as `[[ -f x ]]`), so shell tests are not TOML.
            if (LooksLikeTomlTableHeader(body)) {
                sawSection = true;
                const bool arrayTable = body.size() >= 4 && body[1] == '[';
                if (arrayTable) sawArrayTable = true;
                const std::size_t open = arrayTable ? 2 : 1;
                const std::size_t close = body.size() - (arrayTable ? 2 : 1);
                const std::string_view inner = body.substr(open, close - open);
                const std::size_t dot = inner.find('.');
                const std::string_view first =
                    inner.substr(0, dot == std::string_view::npos ? inner.size() : dot);
                for (const std::string_view known : kKnownTomlTables) {
                    if (first == known) {
                        sawKnownTable = true;
                        break;
                    }
                }
            } else {
                const std::size_t equals = body.find('=');
                if (equals != std::string_view::npos && equals > 0) {
                    std::string_view value = body.substr(equals + 1);
                    value = TrimLeadingSpaces(value);
                    if (!value.empty()) {
                        const char front = value.front();
                        if (front == '"' || front == '\'' || front == '[' || front == '{' ||
                            IsTomlBooleanValue(value)) {
                            sawTomlValue = true;
                        }
                    }
                }
            }
        }
        if (lineEnd >= prefix.size()) break;
        lineStart = lineEnd + 1;
    }
    // TOML-R10-02 / BR-81: NO section header means "not TOML" (conservative).
    // The old `|| sawTomlValue` fallback classified any extension-less text
    // containing one `key = "value"` line as TOML, shadowing Dockerfile/Makefile
    // /Shell content that legitimately uses that shape. A strict `[[array]]`
    // header (validated above) is still uniquely TOML.
    return sawSection && (sawTomlValue || sawKnownTable || sawArrayTable);
}

// Dockerfile instructions (case-insensitive) that may start a line.
bool DockerInstructionWord(std::string_view word) {
    constexpr std::string_view kInstructions[] = {
        "FROM", "RUN", "CMD", "LABEL", "MAINTAINER", "EXPOSE", "ENV", "ADD", "COPY", "ENTRYPOINT",
        "VOLUME", "USER", "WORKDIR", "ARG", "ONBUILD", "STOPSIGNAL", "HEALTHCHECK", "SHELL"};
    for (const std::string_view candidate : kInstructions) {
        if (EqualsIgnoreCaseAscii(word, candidate)) return true;
    }
    return false;
}

// Validates `FROM <image> [AS <stage>]`: the old code accepted any prose line
// starting with "FROM " (HL-R9-01 / BR-78).
bool ValidDockerFromArguments(std::string_view rest) {
    std::string_view tokens[4];
    std::size_t tokenCount = 0;
    std::size_t cursor = 0;
    while (cursor < rest.size() && tokenCount < std::size(tokens)) {
        while (cursor < rest.size() && (rest[cursor] == ' ' || rest[cursor] == '\t')) ++cursor;
        if (cursor >= rest.size()) break;
        const std::size_t start = cursor;
        while (cursor < rest.size() && rest[cursor] != ' ' && rest[cursor] != '\t') ++cursor;
        tokens[tokenCount++] = rest.substr(start, cursor - start);
    }
    if (tokenCount == 0 || tokenCount > 3) return false;
    const std::string_view image = tokens[0];
    for (const char c : image) {
        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || IsAsciiDigit(c) || c == '.' ||
              c == '_' || c == '-' || c == '/' || c == ':' || c == '@' || c == '$' || c == '(' ||
              c == ')' || c == '{' || c == '}')) {
            return false;
        }
    }
    if (tokenCount == 1) return true;
    if (tokenCount == 3) return EqualsIgnoreCaseAscii(tokens[1], "AS");
    return false;
}

// A Dockerfile needs a valid `FROM <image> [AS stage]` plus at least one
// following instruction line; plain prose starting with FROM/ADD/... no longer
// sniffs as Dockerfile (HL-R9-01 / BR-78).
bool PrefixLooksLikeDockerfile(std::string_view prefix) {
    bool sawFrom = false;
    std::size_t laterInstructions = 0;
    std::size_t lineStart = 0;
    while (lineStart <= prefix.size()) {
        std::size_t lineEnd = prefix.find('\n', lineStart);
        if (lineEnd == std::string_view::npos) lineEnd = prefix.size();
        std::string_view line = prefix.substr(lineStart, lineEnd - lineStart);
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        const std::string_view body = TrimLeadingSpaces(line);
        if (!body.empty() && body.front() != '#') {
            const std::size_t space = body.find_first_of(" \t");
            const std::string_view word = body.substr(0, space == std::string_view::npos ? body.size() : space);
            if (space == std::string_view::npos || !DockerInstructionWord(word)) return false;
            std::string_view rest = body.substr(space);
            while (!rest.empty() && (rest.front() == ' ' || rest.front() == '\t')) rest.remove_prefix(1);
            if (rest.empty()) return false;
            if (EqualsIgnoreCaseAscii(word, "FROM")) {
                if (!ValidDockerFromArguments(rest)) return false;
                sawFrom = true;
            } else if (sawFrom) {
                ++laterInstructions;
            } else if (!EqualsIgnoreCaseAscii(word, "ARG")) {
                // Only ARG may legally precede the first FROM.
                return false;
            }
        }
        if (lineEnd >= prefix.size()) break;
        lineStart = lineEnd + 1;
    }
    return sawFrom && laterInstructions > 0;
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
        return LanguageFromShebang(trimmed);
    }
    if (trimmed.rfind("<?xml", 0) == 0) return LanguageId::Xml;
    if (ContainsIgnoreCase(trimmed.substr(0, 15), "doctype html") || trimmed.rfind("<html", 0) == 0 ||
        ContainsIgnoreCase(trimmed.substr(0, 6), "<html")) {
        return LanguageId::Html;
    }
    // Dockerfile / Makefile are extension-less formats whose content can look
    // like `key = "value"`; run them BEFORE the TOML sniffer so a conservative
    // TOML pass can never hijack them (TOML-R10-02 / BR-81). A Dockerfile needs
    // a valid FROM (optionally preceded by ARG) plus at least one following
    // instruction line; prose like "FROM the docs" no longer sniffs as
    // Dockerfile (HL-R9-01 / BR-78).
    if (PrefixLooksLikeDockerfile(prefix)) return LanguageId::Dockerfile;
    // Makefile detection looks at the whole 4 KB prefix: only a real rule
    // (target line) followed by a tab-indented recipe counts. Neither a lone
    // `key: value` nor a tab-indented first line is enough any more.
    if (LooksLikeMakefile(prefix)) return LanguageId::Makefile;
    // TOML before INI: `[package]` + `name = "demo"` is a Cargo-style TOML
    // document, while a bare INI section + unquoted values stays INI
    // (TOML-R9-02 / BR-72 / RAC-63). Requires a real `[section]` now.
    if (PrefixLooksLikeToml(prefix)) {
        return LanguageId::Toml;
    }
    if (LooksLikeIniSection(trimmed)) {
        return LanguageId::Ini;
    }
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
