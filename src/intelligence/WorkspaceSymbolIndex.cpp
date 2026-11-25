// SPDX-License-Identifier: MIT
// Background workspace symbol index (FR-18 / W4.3 / SB-I03 / SB-D03):
// F12 definitions, Shift+F12 references, Ctrl+T fuzzy search and per-file
// outlines built from tree-sitter scopes plus a language-aware lexical scanner
// (v1.2.0 T2.4: full variable / field / parameter / macro / typedef / header
// prototype collection, exact line/column accounting and comment/string-free
// references with read/write + qualifier metadata).
#include "intelligence/WorkspaceSymbolIndex.hpp"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

#include "core/LanguageId.hpp"
#include "core/PathUtil.hpp"
#include "core/StringUtil.hpp"
#include "core/ThreadPool.hpp"
#include "core/Types.hpp"
#include "intelligence/BreadcrumbTracker.hpp"
#include "intelligence/LanguageData.hpp"
#include "intelligence/LanguageRegistry.hpp"
#include "intelligence/TsEngine.hpp"
#include "security/Limits.hpp"
#include "security/PathSanitizer.hpp"

namespace npide {
namespace {

namespace fs = std::filesystem;

constexpr std::size_t kMaxReferencesPerFile = 4000;
constexpr std::size_t kMaxTotalReferences = 400000;
constexpr std::size_t kBinaryProbeBytes = 4096;
constexpr std::size_t kMaxTokensPerFile = 400000;
constexpr std::size_t kMaxDefinitionsPerFile = 20000;
constexpr std::size_t kMaxSanitizeBytes = 4ull * 1024 * 1024;

bool looksBinary(std::string_view text) {
    const std::size_t limit = std::min(text.size(), kBinaryProbeBytes);
    for (std::size_t i = 0; i < limit; ++i) {
        if (text[i] == '\0') return true;
    }
    return false;
}

bool readTextFile(const fs::path& path, std::string* out) {
    std::error_code error;
    const auto size = fs::file_size(path, error);
    if (error || size > limits::kSymbolIndexMaxFileBytes) return false;
    std::ifstream stream(path, std::ios::binary);
    if (!stream) return false;
    out->assign(std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>());
    return true;
}

bool isIdentStart(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
}

bool isIdentChar(char c) { return isIdentStart(c) || (c >= '0' && c <= '9'); }

bool isDigit(char c) { return c >= '0' && c <= '9'; }

std::string mapScopeKind(std::string_view kind) {
    if (kind == "namespace") return "namespace";
    if (kind == "module") return "module";
    if (kind == "method") return "method";
    if (kind == "function") return "function";
    if (kind == "class") return "class";
    if (kind == "struct" || kind == "union") return "struct";
    if (kind == "enum") return "enum";
    if (kind == "macro") return "macro";
    if (kind == "type") return "type";
    if (kind == "heading") return "heading";
    return std::string(kind);
}

int kindPriority(std::string_view kind) {
    if (kind == "function") return 0;
    if (kind == "method") return 1;
    if (kind == "class") return 2;
    if (kind == "struct") return 3;
    if (kind == "enum") return 4;
    if (kind == "type") return 5;
    if (kind == "macro") return 6;
    return 7;
}

// ---------------------------------------------------------------------------
// Lexical layer: a single forward scan that produces identifier/punctuation
// tokens with exact 0-based line/byte-column positions. Strings and comments
// are consumed (and optionally recorded as masked ranges for the line-oriented
// extractors); they never leak identifiers, which is what removes the false
// comment/string references of XREF-R7-03.
// ---------------------------------------------------------------------------

enum class TokenKind : std::uint8_t { Ident, Number, String, Punct };

struct Token {
    std::string_view text;
    std::uint32_t line = 0;
    std::uint32_t column = 0;
    TokenKind kind = TokenKind::Punct;
    bool directive = false;  // token belongs to a '#' preprocessor directive
    bool keyword = false;
};

struct LexTraits {
    bool slashLine = false;
    bool cBlock = false;
    bool hashLine = false;
    bool hashNeedsSpace = false;
    bool luaComments = false;
    bool luaLongBrackets = false;
    bool pythonStrings = false;
    bool csharpStrings = false;
    bool jsTemplate = false;
    bool goRaw = false;
    bool rustRaw = false;
    bool cppRaw = false;
    bool tomlTriple = false;
    bool powershellBlock = false;
    bool sqlComments = false;    // -- line, /* block */
    bool htmlComments = false;   // <!-- ... -->
    bool semicolonLine = false;  // INI ';' line comment
    bool jsonOnly = false;
};

LexTraits traitsFor(LanguageId language) {
    LexTraits traits;
    switch (language) {
        case LanguageId::C:
        case LanguageId::Cpp:
            traits.slashLine = true;
            traits.cBlock = true;
            traits.cppRaw = language == LanguageId::Cpp;
            break;
        case LanguageId::CSharp:
            traits.slashLine = true;
            traits.cBlock = true;
            traits.csharpStrings = true;
            break;
        case LanguageId::Rust:
            traits.slashLine = true;
            traits.cBlock = true;
            traits.rustRaw = true;
            break;
        case LanguageId::Go:
            traits.slashLine = true;
            traits.cBlock = true;
            traits.goRaw = true;
            break;
        case LanguageId::JavaScript:
        case LanguageId::TypeScript:
            traits.slashLine = true;
            traits.cBlock = true;
            traits.jsTemplate = true;
            break;
        case LanguageId::Lua:
            traits.luaComments = true;
            traits.luaLongBrackets = true;
            break;
        case LanguageId::Python:
            traits.hashLine = true;
            traits.pythonStrings = true;
            break;
        case LanguageId::Yaml:
            traits.hashLine = true;
            traits.hashNeedsSpace = true;
            break;
        case LanguageId::Toml:
            traits.hashLine = true;
            traits.tomlTriple = true;
            break;
        case LanguageId::Json:
            traits.jsonOnly = true;
            break;
        case LanguageId::Jsonc:
            traits.slashLine = true;
            traits.cBlock = true;
            traits.jsonOnly = true;
            break;
        case LanguageId::CMake:
        case LanguageId::Markdown:
            traits.hashLine = true;
            break;
        case LanguageId::PowerShell:
            traits.hashLine = true;
            traits.powershellBlock = true;
            break;
        // ---- T2.7 / BR-65: comment syntax of the remaining code languages ----
        case LanguageId::Shell:
            // POSIX: `#` starts a comment only at the beginning of a word, so it
            // is masked after whitespace but `${path#prefix}` stays code.
            traits.hashLine = true;
            traits.hashNeedsSpace = true;
            break;
        case LanguageId::Sql:
            traits.sqlComments = true;
            break;
        case LanguageId::Html:
        case LanguageId::Xml:
            traits.htmlComments = true;
            break;
        case LanguageId::Ini:
            traits.hashLine = true;
            traits.hashNeedsSpace = true;
            traits.semicolonLine = true;
            break;
        case LanguageId::Makefile:
            traits.hashLine = true;
            break;
        case LanguageId::Dockerfile:
            traits.hashLine = true;
            traits.hashNeedsSpace = true;
            break;
        case LanguageId::Css:
            traits.cBlock = true;
            break;
        default:
            traits.slashLine = true;
            traits.cBlock = true;
            break;
    }
    return traits;
}

bool isPythonStringPrefix(std::string_view word) {
    if (word.empty() || word.size() > 3) return false;
    bool sawLetter = false;
    for (const char c : word) {
        const char lower = (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
        if (lower != 'r' && lower != 'b' && lower != 'f' && lower != 'u') return false;
        sawLetter = true;
    }
    return sawLetter;
}

constexpr std::string_view kPunctuators[] = {
    "<<=", ">>=", "::", "->", "==", "!=", "<=", ">=", "&&", "||", "+=", "-=", "*=", "/=",
    "%=", "&=", "|=", "^=", "<<", ">>", "++", "--", "..=", "..", "=>", "?.", "??=", "??", "**",
    ":=", "!!", "<#", "#>",
};

class Lexer {
public:
    Lexer(std::string_view text, LanguageId language) : text_(text), language_(language), traits_(traitsFor(language)) {}

    // `collectTokens == false` runs the same scan for its masked comment/string
    // ranges only (completion needs no symbol tokens; skipping token creation and
    // the per-identifier keyword lookup keeps the 200 KB completion scan inside
    // its wall-clock budget).
    void run(std::vector<Token>& out, std::vector<std::pair<Size, Size>>* masked,
             bool collectTokens = true) const {
        const Size size = text_.size();
        std::uint32_t line = 0;
        std::uint32_t column = 0;
        bool lineStart = true;
        bool directive = false;
        Size i = 0;
        const auto advance = [&](Size target) -> void {
            const Size limit = std::min(target, size);
            while (i < limit) {
                if (text_[i] == '\n') {
                    ++line;
                    column = 0;
                    lineStart = true;
                    directive = false;
                } else if (text_[i] != '\r') {
                    ++column;
                }
                ++i;
            }
        };
        const auto mask = [masked](Size start, Size end) {
            if (masked != nullptr && end > start) masked->emplace_back(start, end);
        };
        const auto emit = [&out, collectTokens](std::string_view token, std::uint32_t row,
                                                std::uint32_t col, TokenKind kind, bool isDirective) {
            if (!collectTokens) return true;
            if (out.size() >= kMaxTokensPerFile) return false;
            Token tokenRecord;
            tokenRecord.text = token;
            tokenRecord.line = row;
            tokenRecord.column = col;
            tokenRecord.kind = kind;
            tokenRecord.directive = isDirective;
            out.push_back(tokenRecord);
            return true;
        };
        // Scans a single-line quoted literal (`quote`), honouring backslash
        // escapes unless `literalNoEscapes` is set (TOML `'...'`).
        const auto scanSingleLineString = [&](Size start, char quote,
                                              bool literalNoEscapes = false) -> Size {
            Size j = start + 1;
            while (j < size) {
                const char c = text_[j];
                if (!literalNoEscapes && c == '\\' && j + 1 < size) {
                    j += 2;
                    continue;
                }
                if (c == quote) return j + 1;
                if (c == '\n') return j;
                ++j;
            }
            return size;
        };
        // Triple-quoted strings: `'''` is a TOML literal (no escapes), `"""`
        // honours escapes; both accept a 3-5 quote closing run
        // (TOML-R9-01 / BR-71 / RAC-62).
        const auto scanTripleString = [&](Size start, char quote,
                                          bool literalNoEscapes = false) -> Size {
            Size j = start + 3;
            while (j < size) {
                if (!literalNoEscapes && text_[j] == '\\' && j + 1 < size) {
                    j += 2;
                    continue;
                }
                if (text_[j] == quote) {
                    Size run = 0;
                    while (j + run < size && text_[j + run] == quote) ++run;
                    if (run >= 3) return j + run;
                    j += run;
                    continue;
                }
                ++j;
            }
            return size;
        };
        const auto scanBacktick = [&](Size start) -> Size {
            Size j = start + 1;
            while (j < size) {
                if (text_[j] == '\\' && j + 1 < size) {
                    j += 2;
                    continue;
                }
                if (text_[j] == '`') return j + 1;
                ++j;
            }
            return size;
        };
        const auto scanVerbatimCSharp = [&](Size quotePos) -> Size {
            Size j = quotePos + 1;
            while (j < size) {
                if (text_[j] == '"') {
                    if (j + 1 < size && text_[j + 1] == '"') {
                        j += 2;
                        continue;
                    }
                    return j + 1;
                }
                ++j;
            }
            return size;
        };
        const auto scanCSharpRaw = [&](Size firstQuote) -> Size {
            Size quoteCount = 0;
            while (firstQuote + quoteCount < size && text_[firstQuote + quoteCount] == '"') ++quoteCount;
            if (quoteCount < 3) return firstQuote;
            Size j = firstQuote + quoteCount;
            while (j < size) {
                if (text_[j] == '"') {
                    Size run = 0;
                    while (j + run < size && text_[j + run] == '"') ++run;
                    if (run >= quoteCount) return j + run;
                    j += run;
                    continue;
                }
                ++j;
            }
            // Degenerate empty raw literal `""""""`: the opening run is
            // opener + closer, so stop at the run instead of masking the rest
            // of the file (HL-R9-01 / BR-78).
            if (quoteCount >= 6) return firstQuote + quoteCount;
            return size;
        };
        const auto scanLuaLong = [&](Size start) -> Size {
            // `start` points at '['; supports [[ ... ]], [=[ ... ]=], ...
            Size level = 0;
            Size j = start + 1;
            while (j < size && text_[j] == '=') {
                ++level;
                ++j;
            }
            if (j >= size || text_[j] != '[') return start + 1;
            const Size closeStart = j;
            std::string closing = "]";
            closing.append(level, '=');
            closing += "]";
            const Size found = text_.find(std::string_view(closing), closeStart + 1);
            return found == std::string_view::npos ? size : found + closing.size();
        };
        const auto scanRustRaw = [&](Size start) -> Size {
            // `start` points at 'r'; r"..." / r#"..."# / r##"..."##
            Size j = start + 1;
            Size hashes = 0;
            while (j < size && text_[j] == '#') {
                ++hashes;
                ++j;
            }
            if (j >= size || text_[j] != '"') return start + 1;
            std::string closing = "\"";
            closing.append(hashes, '#');
            const Size found = text_.find(std::string_view(closing), j + 1);
            return found == std::string_view::npos ? size : found + closing.size();
        };
        const auto scanCppRaw = [&](Size start) -> Size {
            // R"delim( ... )delim"
            Size j = start + 2;
            const Size open = text_.find('(', j);
            if (open == std::string_view::npos) return size;
            const std::string_view delim = text_.substr(j, open - j);
            std::string closing = ")";
            closing.append(delim);
            closing += '"';
            const Size found = text_.find(std::string_view(closing), open + 1);
            return found == std::string_view::npos ? size : found + closing.size();
        };

        while (i < size) {
            const char c = text_[i];
            if (c == '\r') {
                ++i;
                continue;
            }
            if (c == '\n') {
                ++line;
                column = 0;
                lineStart = true;
                directive = false;
                ++i;
                continue;
            }
            if (c == ' ' || c == '\t') {
                ++i;
                ++column;
                continue;
            }
            const std::uint32_t tokenLine = line;
            const std::uint32_t tokenColumn = column;

            // ---- comments -------------------------------------------------
            if (traits_.luaComments && c == '-' && i + 1 < size && text_[i + 1] == '-') {
                Size end = text_.find('\n', i);
                if (end == std::string_view::npos) end = size;
                // `--[[ ... ]]` / `--[=[ ... ]=]` are long comments, but
                // `--[foo` is just a line comment: the long-bracket scan only
                // wins when it actually consumed a `[[` / `[=[` opener
                // (XREF-R8-03: the old code masked only `--[` and leaked `foo`).
                if (traits_.luaLongBrackets && i + 2 < size && text_[i + 2] == '[') {
                    const Size longEnd = scanLuaLong(i + 2);
                    if (longEnd > i + 3) end = longEnd;
                }
                mask(i, end);
                advance(end);
                continue;
            }
            if (traits_.sqlComments && c == '-' && i + 1 < size && text_[i + 1] == '-') {
                Size end = text_.find('\n', i);
                if (end == std::string_view::npos) end = size;
                mask(i, end);
                advance(end);
                continue;
            }
            if (traits_.sqlComments && c == '/' && i + 1 < size && text_[i + 1] == '*') {
                const Size found = text_.find("*/", i + 2);
                const Size end = found == std::string_view::npos ? size : found + 2;
                mask(i, end);
                advance(end);
                continue;
            }
            if (traits_.htmlComments && c == '<' && i + 3 < size && text_.compare(i, 4, "<!--") == 0) {
                const Size found = text_.find("-->", i + 4);
                const Size end = found == std::string_view::npos ? size : found + 3;
                mask(i, end);
                advance(end);
                continue;
            }
            if (traits_.slashLine && c == '/' && i + 1 < size && text_[i + 1] == '/') {
                Size end = text_.find('\n', i);
                if (end == std::string_view::npos) end = size;
                mask(i, end);
                advance(end);
                continue;
            }
            if (traits_.cBlock && c == '/' && i + 1 < size && text_[i + 1] == '*') {
                const Size found = text_.find("*/", i + 2);
                const Size end = found == std::string_view::npos ? size : found + 2;
                mask(i, end);
                advance(end);
                continue;
            }
            if (traits_.powershellBlock && c == '<' && i + 1 < size && text_[i + 1] == '#') {
                const Size found = text_.find("#>", i + 2);
                const Size end = found == std::string_view::npos ? size : found + 2;
                mask(i, end);
                advance(end);
                continue;
            }
            if (traits_.hashLine && c == '#') {
                bool comment = true;
                if (traits_.hashNeedsSpace && i > 0) {
                    const char previous = text_[i - 1];
                    comment = previous == '\n' || previous == ' ' || previous == '\t' || previous == '\r';
                }
                if (comment) {
                    Size end = text_.find('\n', i);
                    if (end == std::string_view::npos) end = size;
                    mask(i, end);
                    advance(end);
                    continue;
                }
            }
            if (traits_.semicolonLine && c == ';' && lineStart) {
                Size end = text_.find('\n', i);
                if (end == std::string_view::npos) end = size;
                mask(i, end);
                advance(end);
                continue;
            }
            if (!traits_.hashLine && c == '#' && lineStart) {
                directive = true;
                emit(text_.substr(i, 1), tokenLine, tokenColumn, TokenKind::Punct, directive);
                ++i;
                ++column;
                lineStart = false;
                continue;
            }

            // ---- strings --------------------------------------------------
            const bool tripleCapable = traits_.pythonStrings || traits_.tomlTriple ||
                                       (traits_.csharpStrings && c == '"');
            if ((c == '"' || c == '\'') && tripleCapable && i + 2 < size && text_[i + 1] == c &&
                text_[i + 2] == c) {
                if (traits_.csharpStrings && c == '"') {
                    const Size end = scanCSharpRaw(i);
                    if (end > i) {
                        emit(text_.substr(i, end - i), tokenLine, tokenColumn, TokenKind::String, directive);
                        mask(i, end);
                        advance(end);
                        continue;
                    }
                }
                const Size end = scanTripleString(i, c, traits_.tomlTriple && c == '\'');
                emit(text_.substr(i, end - i), tokenLine, tokenColumn, TokenKind::String, directive);
                mask(i, end);
                advance(end);
                continue;
            }
            if (c == '"' || c == '\'') {
                // TOML literal `'...'`: no backslash escapes (TOML-R9-01).
                const Size end = scanSingleLineString(i, c, traits_.tomlTriple && c == '\'');
                emit(text_.substr(i, end - i), tokenLine, tokenColumn, TokenKind::String, directive);
                mask(i, end);
                advance(end);
                lineStart = false;
                continue;
            }
            if (c == '`' && (traits_.jsTemplate || traits_.goRaw)) {
                const Size end = scanBacktick(i);
                emit(text_.substr(i, end - i), tokenLine, tokenColumn, TokenKind::String, directive);
                mask(i, end);
                advance(end);
                lineStart = false;
                continue;
            }
            if (c == '@' && traits_.csharpStrings && i + 1 < size) {
                if (text_[i + 1] == '"') {
                    const Size end = scanVerbatimCSharp(i + 1);
                    emit(text_.substr(i, end - i), tokenLine, tokenColumn, TokenKind::String, directive);
                    mask(i, end);
                    advance(end);
                    lineStart = false;
                    continue;
                }
                if (text_[i + 1] == '$' && i + 2 < size && text_[i + 2] == '"') {
                    const Size end = scanVerbatimCSharp(i + 2);
                    emit(text_.substr(i, end - i), tokenLine, tokenColumn, TokenKind::String, directive);
                    mask(i, end);
                    advance(end);
                    lineStart = false;
                    continue;
                }
            }
            if (c == '$' && traits_.csharpStrings && i + 1 < size) {
                // T2.7 / BR-65: C# 11 raw/interpolated raw strings can carry
                // multiple '$' (`$$"""..."""`). The raw-string branch must be
                // tested BEFORE `$"`, otherwise `$"""` is eaten as a one-line
                // `$"` string (the old order made the raw branch dead code and
                // leaked the raw-string body into the symbol index).
                Size quotePos = i + 1;
                while (quotePos < size && text_[quotePos] == '$') ++quotePos;
                if (quotePos + 2 < size && text_[quotePos] == '"' && text_[quotePos + 1] == '"' &&
                    text_[quotePos + 2] == '"') {
                    const Size end = scanCSharpRaw(quotePos);
                    emit(text_.substr(i, end - i), tokenLine, tokenColumn, TokenKind::String, directive);
                    mask(i, end);
                    advance(end);
                    lineStart = false;
                    continue;
                }
                if (text_[i + 1] == '@' && i + 2 < size && text_[i + 2] == '"') {
                    // $@"..." verbatim interpolated string: `""` escapes a quote.
                    const Size end = scanVerbatimCSharp(i + 2);
                    emit(text_.substr(i, end - i), tokenLine, tokenColumn, TokenKind::String, directive);
                    mask(i, end);
                    advance(end);
                    lineStart = false;
                    continue;
                }
                if (text_[i + 1] == '"') {
                    // $"..." interpolated string: ends at the first unescaped '"'
                    // or at the end of the line (a newline always terminates the
                    // literal, so a missing quote never eats the next line).
                    const Size end = scanSingleLineString(i + 1, '"');
                    emit(text_.substr(i, end - i), tokenLine, tokenColumn, TokenKind::String, directive);
                    mask(i, end);
                    advance(end);
                    lineStart = false;
                    continue;
                }
            }
            if (traits_.luaLongBrackets && c == '[' && i + 1 < size &&
                (text_[i + 1] == '[' || text_[i + 1] == '=')) {
                const Size end = scanLuaLong(i);
                if (end > i + 1) {
                    emit(text_.substr(i, end - i), tokenLine, tokenColumn, TokenKind::String, directive);
                    mask(i, end);
                    advance(end);
                    lineStart = false;
                    continue;
                }
            }

            // ---- identifiers / numbers -----------------------------------
            if (isIdentStart(c)) {
                Size j = i + 1;
                while (j < size && isIdentChar(text_[j])) ++j;
                const std::string_view word = text_.substr(i, j - i);
                // Rust raw strings / C++ raw strings / Python prefixes.
                if (traits_.rustRaw && word == "r" && j < size && (text_[j] == '"' || text_[j] == '#')) {
                    const Size end = scanRustRaw(i);
                    emit(text_.substr(i, end - i), tokenLine, tokenColumn, TokenKind::String, directive);
                    mask(i, end);
                    advance(end);
                    lineStart = false;
                    continue;
                }
                if (traits_.cppRaw && word == "R" && j < size && text_[j] == '"') {
                    const Size end = scanCppRaw(i);
                    emit(text_.substr(i, end - i), tokenLine, tokenColumn, TokenKind::String, directive);
                    mask(i, end);
                    advance(end);
                    lineStart = false;
                    continue;
                }
                if (traits_.pythonStrings && isPythonStringPrefix(word) && j < size &&
                    (text_[j] == '"' || text_[j] == '\'')) {
                    const char quote = text_[j];
                    Size end = j;
                    if (j + 2 < size && text_[j + 1] == quote && text_[j + 2] == quote) {
                        end = scanTripleString(j, quote);
                    } else {
                        end = scanSingleLineString(j, quote);
                    }
                    emit(text_.substr(i, end - i), tokenLine, tokenColumn, TokenKind::String, directive);
                    mask(i, end);
                    advance(end);
                    lineStart = false;
                    continue;
                }
                if (collectTokens) {
                    Token token;
                    token.text = word;
                    token.line = tokenLine;
                    token.column = tokenColumn;
                    token.kind = TokenKind::Ident;
                    token.directive = directive;
                    token.keyword = langdata::isKeyword(language_, word);
                    if (out.size() < kMaxTokensPerFile) out.push_back(token);
                }
                advance(j);
                lineStart = false;
                continue;
            }
            if (isDigit(c)) {
                Size j = i + 1;
                while (j < size && (isIdentChar(text_[j]) || text_[j] == '.' || text_[j] == '\'')) ++j;
                emit(text_.substr(i, j - i), tokenLine, tokenColumn, TokenKind::Number, directive);
                advance(j);
                lineStart = false;
                continue;
            }

            // ---- punctuation ---------------------------------------------
            std::string_view punct = text_.substr(i, 1);
            for (const std::string_view candidate : kPunctuators) {
                if (candidate.size() > 1 && i + candidate.size() <= size &&
                    text_.compare(i, candidate.size(), candidate) == 0) {
                    punct = text_.substr(i, candidate.size());
                    break;
                }
            }
            emit(punct, tokenLine, tokenColumn, TokenKind::Punct, directive);
            advance(i + punct.size());
            lineStart = false;
        }
    }

private:
    std::string_view text_;
    LanguageId language_;
    LexTraits traits_;
};

// ---------------------------------------------------------------------------
// Language families and keyword helpers.
// ---------------------------------------------------------------------------

enum class Family : std::uint8_t { Brace, Python, Lua, Data, Generic };

Family familyFor(LanguageId language) {
    switch (language) {
        case LanguageId::C:
        case LanguageId::Cpp:
        case LanguageId::CSharp:
        case LanguageId::Rust:
        case LanguageId::Go:
        case LanguageId::JavaScript:
        case LanguageId::TypeScript:
            return Family::Brace;
        case LanguageId::Python:
            return Family::Python;
        case LanguageId::Lua:
            return Family::Lua;
        case LanguageId::Json:
        case LanguageId::Jsonc:
        case LanguageId::Yaml:
        case LanguageId::Toml:
        case LanguageId::Markdown:
        case LanguageId::CMake:
        case LanguageId::PowerShell:
        case LanguageId::Batch:
            return Family::Data;
        default:
            return Family::Generic;
    }
}

bool isControlWord(std::string_view word) {
    static const std::unordered_set<std::string_view> kWords = {
        "if",   "else",  "for",   "foreach", "while", "do",     "switch", "case",  "default",
        "try",  "catch", "finally", "throw", "return", "break",  "continue", "goto", "sizeof",
        "alignof", "decltype", "new", "delete", "using", "namespace", "static_cast", "dynamic_cast",
        "const_cast", "reinterpret_cast", "assert", "lock", "fixed", "checked", "unchecked",
        "typeof", "await", "yield", "match", "when", "with", "in", "is", "as", "and", "or",
        "not", "lambda", "print", "raise", "pass", "elif", "unless", "until", "loop", "then",
        "end", "function", "func", "fn", "def", "class", "struct", "union", "enum", "interface",
        "trait", "impl", "mod", "module", "record", "delegate", "event", "operator", "typedef",
        "template", "typename", "concept", "requires", "noexcept", "override", "final", "explicit",
        "virtual", "mutable", "volatile", "register", "thread_local", "import", "export", "from",
    };
    return kWords.count(word) != 0;
}

bool isModifierWord(std::string_view word) {
    static const std::unordered_set<std::string_view> kWords = {
        "const",  "static", "extern",  "inline",  "volatile", "mutable", "register",
        "public", "private", "protected", "internal", "readonly", "sealed", "abstract",
        "partial", "async", "unsafe", "required", "file", "export", "default", "declare",
        "let", "var", "constexpr", "consteval", "constinit", "override", "virtual", "final",
        "ref", "out", "params", "in", "mut", "pub", "crate", "dyn", "impl",
    };
    return kWords.count(word) != 0;
}

bool isBuiltinTypeWord(std::string_view word) {
    static const std::unordered_set<std::string_view> kWords = {
        "void", "bool", "char", "wchar_t", "char8_t", "char16_t", "char32_t", "short", "int",
        "long", "float", "double", "signed", "unsigned", "size_t", "ssize_t", "ptrdiff_t",
        "intptr_t", "uintptr_t", "auto", "std", "string", "wstring", "u8string",
        "int8_t", "int16_t", "int32_t", "int64_t", "uint8_t", "uint16_t", "uint32_t", "uint64_t",
        "byte", "sbyte", "decimal", "object", "dynamic", "nint", "nuint",
        "i8", "i16", "i32", "i64", "i128", "u8", "u16", "u32", "u64", "u128", "usize", "isize",
        "f32", "f64", "str", "String", "Vec", "Option", "Result", "Box",
        "number", "bigint", "boolean", "any", "unknown", "never", "symbol", "undefined",
        "int8", "int16", "uint", "uint8", "uint16", "uint32", "uint64", "float32", "float64",
        "complex64", "complex128", "rune", "error", "complex",
    };
    return kWords.count(word) != 0;
}

struct TypeNames {
    std::unordered_set<std::string> userTypes;

    bool isTypeWord(std::string_view word) const {
        return isBuiltinTypeWord(word) || userTypes.count(std::string(word)) != 0;
    }
};

// ---------------------------------------------------------------------------
// Extraction sink: shared de-duplication across tree-sitter scopes and the
// lexical collectors. Keyed by (name, start line) so overloads survive while
// the same declaration discovered twice collapses.
// ---------------------------------------------------------------------------

struct Extraction {
    std::vector<SymbolRecord> definitions;
    std::vector<SymbolRecord> outline;
    std::vector<std::pair<std::string, SymbolRecord>> references;
};

class DefinitionSink {
public:
    DefinitionSink(std::string file, Extraction* extraction, std::set<std::pair<std::string, std::uint32_t>>* seen)
        : file_(std::move(file)), extraction_(extraction), seen_(seen) {}

    bool add(std::string name, std::string kind, std::string container, std::uint32_t line,
             std::uint32_t column, std::uint32_t endLine = 0, std::string qualifier = {}) {
        if (name.empty() || name.size() > 512) return false;
        if (extraction_->definitions.size() >= kMaxDefinitionsPerFile) return false;
        if (!seen_->insert(std::make_pair(name, line)).second) return false;
        SymbolRecord record;
        record.name = std::move(name);
        record.kind = std::move(kind);
        record.file = file_;
        record.range = Range{Position{line, column}, Position{endLine == 0 ? line : endLine, column}};
        record.container = std::move(container);
        record.qualifier = std::move(qualifier);
        record.declaration = true;
        extraction_->definitions.push_back(std::move(record));
        return true;
    }

    Extraction& extraction() { return *extraction_; }

private:
    std::string file_;
    Extraction* extraction_;
    std::set<std::pair<std::string, std::uint32_t>>* seen_;
};

// ---------------------------------------------------------------------------
// Line-oriented helpers used by the Python / Lua / generic collectors.
// ---------------------------------------------------------------------------

std::string sanitizeText(std::string_view text, const std::vector<std::pair<Size, Size>>& masked) {
    if (text.size() > kMaxSanitizeBytes || masked.empty()) return std::string(text);
    std::string sanitized(text);
    for (const auto& range : masked) {
        const Size start = std::min<Size>(range.first, sanitized.size());
        const Size end = std::min<Size>(range.second, sanitized.size());
        for (Size i = start; i < end; ++i) {
            if (sanitized[i] != '\n' && sanitized[i] != '\r') sanitized[i] = ' ';
        }
    }
    return sanitized;
}

std::string_view trimLeftView(std::string_view value) {
    Size start = 0;
    while (start < value.size() && (value[start] == ' ' || value[start] == '\t')) ++start;
    return value.substr(start);
}

std::string_view trimView(std::string_view value) {
    value = trimLeftView(value);
    while (!value.empty() && (value.back() == ' ' || value.back() == '\t' || value.back() == '\r')) {
        value.remove_suffix(1);
    }
    return value;
}

std::string_view readIdent(std::string_view line, Size& cursor) {
    while (cursor < line.size() && !isIdentStart(line[cursor])) ++cursor;
    const Size start = cursor;
    while (cursor < line.size() && isIdentChar(line[cursor])) ++cursor;
    return line.substr(start, cursor - start);
}

bool startsWithWord(std::string_view line, std::string_view word) {
    if (line.size() < word.size() || line.compare(0, word.size(), word) != 0) return false;
    if (line.size() == word.size()) return true;
    return !isIdentChar(line[word.size()]);
}

// Splits "a, b = 1, 2" / "a: int = 1" style target lists into identifiers.
void collectAssignmentTargets(std::string_view statement, std::vector<std::string_view>* names) {
    names->clear();
    Size cursor = 0;
    while (cursor < statement.size()) {
        const std::string_view name = readIdent(statement, cursor);
        if (name.empty()) break;
        names->push_back(name);
        // Skip a type annotation / attribute chain up to the next top-level ','.
        int depth = 0;
        while (cursor < statement.size()) {
            const char c = statement[cursor];
            if (c == '(' || c == '[' || c == '{') ++depth;
            if (c == ')' || c == ']' || c == '}') --depth;
            if (depth <= 0 && (c == ',' || c == '=' || c == ':')) break;
            if (depth < 0) return;
            ++cursor;
        }
        if (cursor < statement.size() && statement[cursor] == ',') {
            ++cursor;
            continue;
        }
        break;
    }
}

// ---------------------------------------------------------------------------
// Brace-family collector (C / C++ / C# / Rust / Go / JS / TS).
// ---------------------------------------------------------------------------

class BraceCollector {
public:
    struct Frame {
        std::string label;
        std::string kind;
        int braceDepth = 0;
    };

    struct PendingScope {
        std::string label;
        std::string kind;
        bool valid = false;
    };

    BraceCollector(const std::vector<Token>& tokens, LanguageId language, DefinitionSink& sink)
        : tokens_(tokens), language_(language), sink_(sink) {}

    void run() {
        TypeNames types;
        std::vector<Frame> frames;
        PendingScope pending;
        int braceDepth = 0;
        bool expectMacroName = false;
        const std::size_t count = tokens_.size();
        const auto container = [&frames]() -> std::string {
            return frames.empty() ? std::string() : frames.back().label;
        };
        const auto containerKind = [&frames]() -> std::string_view {
            return frames.empty() ? std::string_view() : std::string_view(frames.back().kind);
        };
        const auto isClassLike = [](std::string_view kind) {
            return kind == "class" || kind == "struct" || kind == "union" || kind == "interface" ||
                   kind == "enum" || kind == "type";
        };

        std::size_t i = 0;
        while (i < count) {
            const Token& token = tokens_[i];
            if (token.kind == TokenKind::Punct) {
                if (token.text == "{") {
                    if (pending.valid) {
                        Frame frame;
                        frame.label = pending.label;
                        frame.kind = pending.kind;
                        frame.braceDepth = braceDepth;
                        frames.push_back(std::move(frame));
                        pending.valid = false;
                    }
                    ++braceDepth;
                    ++i;
                    continue;
                }
                if (token.text == "}") {
                    if (braceDepth > 0) --braceDepth;
                    while (!frames.empty() && frames.back().braceDepth >= braceDepth) frames.pop_back();
                    pending.valid = false;
                    ++i;
                    continue;
                }
                if (token.text == ";") pending.valid = false;
                ++i;
                continue;
            }
            if (token.kind != TokenKind::Ident) {
                ++i;
                continue;
            }
            if (token.directive) {
                if (token.text == "define" && i >= 1 && tokens_[i - 1].text == "#") {
                    expectMacroName = true;
                } else if (expectMacroName) {
                    expectMacroName = false;
                    sink_.add(std::string(token.text), "macro", container(), token.line, token.column);
                }
                ++i;
                continue;
            }
            if (expectMacroName) expectMacroName = false;

            if (token.keyword) {
                if (handleKeyword(token, i, types, pending, container())) {
                    ++i;
                    continue;
                }
                ++i;
                continue;
            }

            // ---- function definitions / prototypes ---------------------
            if (i + 1 < count && isPunct(tokens_[i + 1], "(") && looksLikeDeclarator(i)) {
                const std::size_t closeParen = matchParen(i + 1);
                if (closeParen != kNpos) {
                    std::size_t next = closeParen + 1;
                    while (next < count && isQualifierToken(tokens_[next])) ++next;
                    // Go / Rust / C# expression bodies put the return type (or
                    // `-> Type`) between ')' and the body/call boundary.
                    while (next < count) {
                        const Token& candidate = tokens_[next];
                        if (candidate.kind == TokenKind::Ident) {
                            ++next;
                            continue;
                        }
                        if (candidate.kind == TokenKind::Punct &&
                            (candidate.text == "*" || candidate.text == "&" ||
                             candidate.text == "[" || candidate.text == "]" ||
                             candidate.text == "(" || candidate.text == ")" ||
                             candidate.text == "," || candidate.text == "<" ||
                             candidate.text == ">" || candidate.text == "." ||
                             candidate.text == "?" || candidate.text == "!")) {
                            ++next;
                            continue;
                        }
                        break;
                    }
                    const std::string qualifiedContainer = qualifierBefore(i);
                    std::string name(token.text);
                    if (qualifiedContainer.empty() && i >= 1 && tokens_[i - 1].text == "~") name.clear();
                    if (!name.empty() && name.size() <= 512) {
                        bool definition = false;
                        bool declaration = false;
                        if (next < count) {
                            const Token& after = tokens_[next];
                            if (after.text == "{" && after.kind == TokenKind::Punct) {
                                definition = true;
                            } else if (after.text == ";" && after.kind == TokenKind::Punct) {
                                declaration = true;
                            } else if (after.text == "=>" && after.kind == TokenKind::Punct) {
                                definition = true;
                            } else if (after.text == ":" && after.kind == TokenKind::Punct) {
                                std::size_t scan = next + 1;
                                while (scan < count && tokens_[scan].text != "{" && tokens_[scan].text != ";") {
                                    ++scan;
                                }
                                if (scan < count && tokens_[scan].text == "{") definition = true;
                                else if (scan < count) declaration = true;
                            }
                        }
                        if (definition || declaration) {
                            std::string kind = "function";
                            const std::string_view frameKind = containerKind();
                            if (!qualifiedContainer.empty()) {
                                const bool classOwner = types.userTypes.count(qualifiedContainer) != 0 ||
                                                        isClassLike(frameKind);
                                kind = classOwner ? "method" : "function";
                            } else if (isClassLike(frameKind)) {
                                kind = "method";
                            }
                            const std::string owner =
                                !qualifiedContainer.empty() ? qualifiedContainer : container();
                            sink_.add(name, kind, owner, token.line, token.column);
                            addParameters(i + 1, closeParen, name, owner);
                            if (definition) {
                                pending.valid = true;
                                pending.label = name;
                                pending.kind = kind == "method" ? "method" : "function";
                            }
                        }
                    }
                }
                ++i;
                continue;
            }

            // ---- enum members ------------------------------------------
            if (!frames.empty() && frames.back().kind == "enum" && i >= 1 && i + 1 < count) {
                const Token& previous = tokens_[i - 1];
                const bool previousIsBoundary =
                    (previous.kind == TokenKind::Punct &&
                     (previous.text == "{" || previous.text == ","));
                const bool nextIsBoundary =
                    (tokens_[i + 1].kind == TokenKind::Punct &&
                     (tokens_[i + 1].text == "," || tokens_[i + 1].text == "}" ||
                      tokens_[i + 1].text == "="));
                if (previousIsBoundary && nextIsBoundary && !token.keyword) {
                    sink_.add(std::string(token.text), "enum-member", container(), token.line, token.column);
                    ++i;
                    continue;
                }
            }

            // ---- variables / fields / properties -----------------------
            if (handleVariable(token, i, types, frames)) {
                ++i;
                continue;
            }
            ++i;
        }
    }

private:
    static constexpr std::size_t kNpos = static_cast<std::size_t>(-1);

    static bool isPunct(const Token& token, std::string_view text) {
        return token.kind == TokenKind::Punct && token.text == text;
    }

    static bool isQualifierToken(const Token& token) {
        if (token.kind == TokenKind::Ident) {
            return token.text == "const" || token.text == "noexcept" || token.text == "override" ||
                   token.text == "final" || token.text == "volatile" || token.text == "mutable" ||
                   token.text == "constexpr" || token.text == "requires";
        }
        return false;
    }

    bool goLanguage() const { return language_ == LanguageId::Go; }
    bool rustLanguage() const { return language_ == LanguageId::Rust; }

    std::size_t matchParen(std::size_t openParen) const {
        int depth = 0;
        for (std::size_t i = openParen; i < tokens_.size(); ++i) {
            const Token& token = tokens_[i];
            if (token.kind != TokenKind::Punct) continue;
            if (token.text == "(") ++depth;
            if (token.text == ")") {
                --depth;
                if (depth == 0) return i;
            }
        }
        return kNpos;
    }

    std::size_t matchBrace(std::size_t openBrace) const {
        int depth = 0;
        for (std::size_t i = openBrace; i < tokens_.size(); ++i) {
            const Token& token = tokens_[i];
            if (token.kind != TokenKind::Punct) continue;
            if (token.text == "{") ++depth;
            if (token.text == "}") {
                --depth;
                if (depth == 0) return i;
            }
        }
        return kNpos;
    }

    // True when the identifier at `index` is preceded by something that can own
    // a declaration (a type word, a modifier, a pointer/reference marker, or a
    // scope qualifier) rather than a statement boundary or a member access.
    bool looksLikeDeclarator(std::size_t index) const {
        if (index == 0) return false;
        const Token& previous = tokens_[index - 1];
        if (previous.kind == TokenKind::Ident) {
            // `func add(` / `fn f(` / `def f(`: the declaration keyword itself
            // is the "type" position for Go / Rust / Python-style functions.
            if (isControlWord(previous.text) && previous.text != "func" && previous.text != "fn") {
                return false;
            }
            if (previous.keyword && !isBuiltinTypeWord(previous.text) && !isModifierWord(previous.text) &&
                previous.text != "fn" && previous.text != "func" && previous.text != "def" &&
                previous.text != "function" && previous.text != "type") {
                return false;
            }
            return true;
        }
        if (previous.kind == TokenKind::Punct) {
            return previous.text == "*" || previous.text == "&" || previous.text == ">" ||
                   previous.text == ">>" || previous.text == "::";
        }
        return false;
    }

    std::string qualifierBefore(std::size_t index) const {
        if (index < 2) return {};
        const Token& op = tokens_[index - 1];
        if (op.kind != TokenKind::Punct || op.text != "::") return {};
        const Token& qualifier = tokens_[index - 2];
        if (qualifier.kind != TokenKind::Ident) return {};
        return std::string(qualifier.text);
    }

    void addParameters(std::size_t openParen, std::size_t closeParen, const std::string& functionName,
                       const std::string& owner) {
        if (closeParen == kNpos || closeParen <= openParen + 1) return;
        const std::string scopeLabel = owner.empty() ? functionName : (owner + "::" + functionName);
        std::size_t groupStart = openParen + 1;
        int angleDepth = 0;
        std::vector<std::string_view> pendingGoNames;
        for (std::size_t i = openParen + 1; i < closeParen; ++i) {
            const Token& token = tokens_[i];
            if (token.kind == TokenKind::Punct) {
                if (token.text == "<") ++angleDepth;
                if (token.text == ">" && angleDepth > 0) --angleDepth;
            }
            const bool groupEnd = (i + 1 == closeParen) ||
                                  (token.kind == TokenKind::Punct && token.text == "," && angleDepth == 0);
            if (!groupEnd) continue;
            const std::size_t groupEndExclusive =
                (i + 1 == closeParen) ? i + 1 : i;  // ',' is exclusive, the last token inclusive
            addParameterGroup(groupStart, groupEndExclusive, scopeLabel, &pendingGoNames);
            groupStart = i + 1;
        }
    }

    void addParameterGroup(std::size_t first, std::size_t last, const std::string& scopeLabel,
                           std::vector<std::string_view>* pendingGoNames) {
        std::size_t end = last;
        bool sawAssembly = false;
        for (std::size_t i = first; i < last; ++i) {
            const Token& token = tokens_[i];
            if (token.kind == TokenKind::Punct && token.text == "=") {
                end = i;
                break;
            }
            if (token.kind == TokenKind::Punct && (token.text == "{" || token.text == "[")) {
                sawAssembly = true;
            }
        }
        std::vector<std::pair<std::string_view, bool>> idents;  // (text, keyword)
        for (std::size_t i = first; i < end; ++i) {
            const Token& token = tokens_[i];
            if (token.kind != TokenKind::Ident) continue;
            idents.emplace_back(token.text, token.keyword);
        }
        if (idents.empty()) return;
        const std::string_view firstText = idents.front().first;
        if (firstText == "void" || firstText == "..." || sawAssembly) return;
        if (goLanguage()) {
            // Go: `a, b int` groups share the trailing type name.
            if (idents.size() == 1 && !idents.front().second) {
                pendingGoNames->push_back(idents.front().first);
                return;
            }
            if (idents.size() >= 2 && !idents[0].second) {
                for (const std::string_view pendingName : *pendingGoNames) {
                    sink_.add(std::string(pendingName), "parameter", scopeLabel, 0, 0);
                }
                pendingGoNames->clear();
                sink_.add(std::string(idents[0].first), "parameter", scopeLabel, 0, 0);
            }
            return;
        }
        std::string_view name;
        if (rustLanguage()) {
            name = idents.front().first;
        } else {
            // C-family: last non-keyword identifier in the group is the name.
            for (auto it = idents.rbegin(); it != idents.rend(); ++it) {
                if (!it->second) {
                    name = it->first;
                    break;
                }
            }
        }
        if (name.empty() || name == "void" || name == "self" || name == "this" || name == "cls") return;
        if (idents.size() == 1 && (isBuiltinTypeWord(name) || isControlWord(name))) return;
        sink_.add(std::string(name), "parameter", scopeLabel, 0, 0);
    }

    bool handleKeyword(const Token& token, std::size_t index, TypeNames& types, PendingScope& pending,
                       const std::string& container) {
        const std::string_view word = token.text;
        if (word == "typedef") {
            const std::string alias = typedefName(index);
            if (!alias.empty()) {
                types.userTypes.insert(alias);
                sink_.add(alias, "type", container, token.line, token.column);
            }
            return true;
        }
        if (word == "using") {
            if (index + 2 < tokens_.size() && tokens_[index + 1].kind == TokenKind::Ident &&
                tokens_[index + 2].kind == TokenKind::Punct && tokens_[index + 2].text == "=") {
                const std::string alias(tokens_[index + 1].text);
                types.userTypes.insert(alias);
                sink_.add(alias, "type", container, tokens_[index + 1].line, tokens_[index + 1].column);
            }
            return true;
        }
        // Go `type Name struct { ... }` / `type Name interface { ... }` /
        // `type Name otherType`.
        if (word == "type" && goLanguage()) {
            if (index + 1 < tokens_.size() && tokens_[index + 1].kind == TokenKind::Ident) {
                const std::string name(tokens_[index + 1].text);
                std::string kind = "type";
                if (index + 2 < tokens_.size() && tokens_[index + 2].kind == TokenKind::Ident) {
                    if (tokens_[index + 2].text == "struct") kind = "struct";
                    else if (tokens_[index + 2].text == "interface") kind = "interface";
                }
                types.userTypes.insert(name);
                sink_.add(name, kind, container, tokens_[index + 1].line, tokens_[index + 1].column);
                if (kind != "type") {
                    pending.valid = true;
                    pending.label = name;
                    pending.kind = kind;
                }
            }
            return true;
        }
        const char* keywordKind = scopeKeywordKind(word);
        if (keywordKind != nullptr) {
            std::size_t nameIndex = index + 1;
            while (nameIndex < tokens_.size() && tokens_[nameIndex].kind == TokenKind::Ident &&
                   tokens_[nameIndex].keyword && scopeKeywordKind(tokens_[nameIndex].text) != nullptr) {
                ++nameIndex;
            }
            if (nameIndex < tokens_.size() && tokens_[nameIndex].kind == TokenKind::Ident) {
                const std::string name(tokens_[nameIndex].text);
                types.userTypes.insert(name);
                sink_.add(name, keywordKind, container, tokens_[nameIndex].line, tokens_[nameIndex].column);
                pending.valid = true;
                pending.label = name;
                pending.kind = keywordKind;
                return true;
            }
            // Anonymous struct/union with a trailing tag: `typedef struct { } Foo;`
            if (nameIndex < tokens_.size() && isPunct(tokens_[nameIndex], "{")) {
                const std::size_t closeBrace = matchBrace(nameIndex);
                if (closeBrace != kNpos && closeBrace + 1 < tokens_.size() &&
                    tokens_[closeBrace + 1].kind == TokenKind::Ident) {
                    const std::string name(tokens_[closeBrace + 1].text);
                    types.userTypes.insert(name);
                    sink_.add(name, keywordKind, container, tokens_[nameIndex].line, tokens_[nameIndex].column);
                    pending.valid = true;
                    pending.label = name;
                    pending.kind = keywordKind;
                }
            }
            return true;
        }
        return false;
    }

    static const char* scopeKeywordKind(std::string_view word) {
        if (word == "class") return "class";
        if (word == "struct") return "struct";
        if (word == "union") return "union";
        if (word == "enum") return "enum";
        if (word == "interface") return "interface";
        if (word == "namespace") return "namespace";
        if (word == "record") return "class";
        if (word == "trait") return "type";
        if (word == "impl") return "type";
        if (word == "module" || word == "mod") return "module";
        return nullptr;
    }

    std::string typedefName(std::size_t index) const {
        std::size_t end = index + 1;
        int braceDepth = 0;
        std::vector<std::string_view> idents;
        std::string functionPointerName;
        for (; end < tokens_.size(); ++end) {
            const Token& token = tokens_[end];
            if (token.kind == TokenKind::Punct) {
                if (token.text == "{") ++braceDepth;
                if (token.text == "}" && braceDepth > 0) --braceDepth;
                if (token.text == ";" && braceDepth == 0) break;
                if (braceDepth == 0 && token.text == ")" && functionPointerName.empty() && end >= 1 &&
                    tokens_[end - 1].kind == TokenKind::Ident) {
                    // `typedef void (*Callback)(int)` -> identifier before `)`
                    functionPointerName = std::string(tokens_[end - 1].text);
                }
                continue;
            }
            if (token.kind == TokenKind::Ident && braceDepth == 0) idents.push_back(token.text);
        }
        if (!functionPointerName.empty()) return functionPointerName;
        for (auto it = idents.rbegin(); it != idents.rend(); ++it) {
            if (!isBuiltinTypeWord(*it) && !isModifierWord(*it)) return std::string(*it);
        }
        return {};
    }

    bool handleVariable(const Token& token, std::size_t index, const TypeNames& types,
                        const std::vector<Frame>& frames) const {
        if (index + 1 >= tokens_.size()) return false;
        const Token& next = tokens_[index + 1];
        const bool nextPunct = next.kind == TokenKind::Punct;
        const auto frameKind = [&frames]() -> std::string_view {
            return frames.empty() ? std::string_view() : std::string_view(frames.back().kind);
        };
        const auto container = [&frames]() -> std::string {
            return frames.empty() ? std::string() : frames.back().label;
        };
        const auto kindFor = [&frameKind]() -> std::string {
            const std::string_view kind = frameKind();
            if (kind == "class" || kind == "struct" || kind == "union" || kind == "interface") return "field";
            return "variable";
        };

        // Go struct fields: `Name Type`, `Name *Type`, `Name []Type`.
        if (goLanguage() && frameKind() == "struct") {
            if (next.kind == TokenKind::Ident || (nextPunct && (next.text == "*" || next.text == "["))) {
                std::size_t probe = index + 1;
                while (probe < tokens_.size() && tokens_[probe].kind == TokenKind::Punct &&
                       (tokens_[probe].text == "*" || tokens_[probe].text == "[" ||
                        tokens_[probe].text == "]")) {
                    ++probe;
                }
                if (probe < tokens_.size() && tokens_[probe].kind == TokenKind::Ident) {
                    ++probe;
                    if (probe >= tokens_.size() ||
                        (tokens_[probe].kind == TokenKind::Punct &&
                         (tokens_[probe].text == ";" || tokens_[probe].text == "}"))) {
                        return sink_.add(std::string(token.text), "field", container(), token.line,
                                         token.column);
                    }
                }
            }
        }

        // Go `var x T` / `const x = ...`.
        if (goLanguage() && index >= 1 && tokens_[index - 1].kind == TokenKind::Ident) {
            const std::string_view previous = tokens_[index - 1].text;
            if (previous == "var" || previous == "const") {
                return sink_.add(std::string(token.text), kindFor(), container(), token.line, token.column);
            }
        }

        bool nextIsDecl = false;
        if (nextPunct) {
            nextIsDecl = next.text == "=" || next.text == ";" || next.text == "," || next.text == "[" ||
                         next.text == "{" || next.text == ":" || next.text == ":=";
        }
        if (!nextIsDecl) return false;

        bool typeBefore = false;
        if (index >= 1) {
            const Token& previous = tokens_[index - 1];
            if (previous.kind == TokenKind::Ident) {
                if (isControlWord(previous.text)) {
                    typeBefore = false;
                } else if (previous.keyword) {
                    typeBefore = isBuiltinTypeWord(previous.text) || isModifierWord(previous.text);
                } else {
                    typeBefore = true;
                }
            } else if (previous.kind == TokenKind::Punct) {
                typeBefore = previous.text == "*" || previous.text == "&" || previous.text == ">" ||
                             previous.text == ">>" || previous.text == "?" || previous.text == "]" ||
                             previous.text == "!";
            }
        }
        if (!typeBefore && next.text != ":=") return false;
        if (types.isTypeWord(token.text) && next.text != ":=") return false;

        std::string kind = kindFor();
        if (nextPunct && next.text == "{") {
            const std::string_view frame = frameKind();
            kind = (frame == "class" || frame == "struct" || frame == "interface") ? "property" : kind;
        }
        const bool added = sink_.add(std::string(token.text), kind, container(), token.line, token.column);
        if (!added) return true;
        // Multi declarators: `int a = 1, b = 2;`
        if (next.text == "=" || next.text == ";" || next.text == ",") {
            for (std::size_t probe = index + 1; probe + 1 < tokens_.size(); ++probe) {
                const Token& candidate = tokens_[probe];
                if (candidate.kind == TokenKind::Punct &&
                    (candidate.text == ";" || candidate.text == ")" || candidate.text == "{" ||
                     candidate.text == "}")) {
                    break;
                }
                if (candidate.kind != TokenKind::Punct || candidate.text != ",") continue;
                if (tokens_[probe + 1].kind != TokenKind::Ident) break;
                const Token& name = tokens_[probe + 1];
                if (name.keyword || isBuiltinTypeWord(name.text)) break;
                const std::size_t after = probe + 2;
                if (after >= tokens_.size() || tokens_[after].kind != TokenKind::Punct) break;
                if (tokens_[after].text == "=" || tokens_[after].text == ";" ||
                    tokens_[after].text == ",") {
                    sink_.add(std::string(name.text), kind, container(), name.line, name.column);
                }
                break;
            }
        }
        return true;
    }

    const std::vector<Token>& tokens_;
    LanguageId language_;
    DefinitionSink& sink_;
};

// ---------------------------------------------------------------------------
// Python collector (indentation scopes, def/class, assignments, self.x fields).
// ---------------------------------------------------------------------------

Size findAssignment(std::string_view line);

void extractPythonDefinitions(std::string_view code, DefinitionSink& sink) {
    struct Frame {
        std::size_t indent = 0;
        std::string label;
        std::string kind;
        std::size_t definitionIndex = 0;
    };
    std::vector<Frame> stack;
    std::uint32_t lastRow = 0;
    std::uint32_t row = 0;
    Size offset = 0;
    std::unordered_set<std::string> definedVariables;
    const auto finishFrame = [&sink](Frame& frame, std::uint32_t endRow) {
        if (frame.definitionIndex < sink.extraction().definitions.size()) {
            sink.extraction().definitions[frame.definitionIndex].range.end.line = endRow;
        }
    };
    const auto enclosingClass = [&stack]() -> std::string {
        for (auto it = stack.rbegin(); it != stack.rend(); ++it) {
            if (it->kind == "class") return it->label;
        }
        return {};
    };
    const auto addParameters = [&sink, row](std::string_view signature, std::size_t openParen,
                                            std::size_t baseColumn, const std::string& functionName) {
        const Size close = signature.rfind(')');
        if (close == std::string_view::npos || close <= openParen + 1) return;
        const std::string_view params = signature.substr(openParen + 1, close - openParen - 1);
        std::size_t paramStart = 0;
        while (paramStart <= params.size()) {
            Size comma = params.find(',', paramStart);
            if (comma == std::string_view::npos) comma = params.size();
            std::string_view param = trimView(params.substr(paramStart, comma - paramStart));
            while (!param.empty() && (param.front() == '*' || param.front() == '&')) param.remove_prefix(1);
            param = trimView(param);
            Size cursor = 0;
            const std::string_view paramName = readIdent(param, cursor);
            if (!paramName.empty() && paramName != "self" && paramName != "cls" &&
                !isBuiltinTypeWord(paramName)) {
                sink.add(std::string(paramName), "parameter", functionName, row,
                         static_cast<std::uint32_t>(baseColumn + openParen + 1 + paramStart));
            }
            if (comma >= params.size()) break;
            paramStart = comma + 1;
        }
    };
    while (offset <= code.size()) {
        const Size eol = code.find('\n', offset);
        const Size end = eol == std::string_view::npos ? code.size() : eol;
        const std::string_view rawLine = code.substr(offset, end - offset);
        lastRow = row;
        Size indent = 0;
        while (indent < rawLine.size() && (rawLine[indent] == ' ' || rawLine[indent] == '\t')) ++indent;
        const std::string_view line = trimView(rawLine.substr(indent));
        if (!line.empty() && line.front() != '@' && line.front() != '#') {
            while (!stack.empty() && stack.back().indent >= indent) {
                finishFrame(stack.back(), row > 0 ? row - 1 : 0);
                stack.pop_back();
            }
            const auto currentContainer = [&stack]() -> std::string {
                return stack.empty() ? std::string() : stack.back().label;
            };
            bool isDefinition = false;
            std::string_view defName;
            std::size_t defNameColumn = indent;
            std::string_view signature;
            std::size_t signatureOpen = std::string_view::npos;
            if (startsWithWord(line, "def")) {
                Size cursor = 3;
                defName = readIdent(line, cursor);
                defNameColumn = indent + cursor - defName.size();
                signature = line;
                signatureOpen = line.find('(');
            } else if (startsWithWord(line, "async")) {
                Size cursor = 5;
                const std::string_view defWord = readIdent(line, cursor);
                if (defWord == "def") {
                    defName = readIdent(line, cursor);
                    defNameColumn = indent + cursor - defName.size();
                    signature = line;
                    signatureOpen = line.find('(');
                }
            }
            if (!defName.empty()) {
                const std::size_t defIndex = sink.extraction().definitions.size();
                sink.add(std::string(defName), "function", currentContainer(), row,
                         static_cast<std::uint32_t>(defNameColumn));
                if (defIndex < sink.extraction().definitions.size()) {
                    stack.push_back(Frame{indent, std::string(defName), "function", defIndex});
                }
                if (signatureOpen != std::string_view::npos) {
                    addParameters(signature, signatureOpen, indent, std::string(defName));
                }
                isDefinition = true;
            } else if (startsWithWord(line, "class")) {
                Size cursor = 5;
                const std::string_view name = readIdent(line, cursor);
                if (!name.empty()) {
                    const std::size_t defIndex = sink.extraction().definitions.size();
                    sink.add(std::string(name), "class", currentContainer(), row,
                             static_cast<std::uint32_t>(indent));
                    if (defIndex < sink.extraction().definitions.size()) {
                        stack.push_back(Frame{indent, std::string(name), "class", defIndex});
                    }
                    isDefinition = true;
                }
            }
            if (!isDefinition) {
                const bool selfField = line.rfind("self.", 0) == 0 || line.rfind("cls.", 0) == 0;
                if (selfField) {
                    Size cursor = line.find('.') + 1;
                    const std::string_view fieldName = readIdent(line, cursor);
                    if (!fieldName.empty()) {
                        sink.add(std::string(fieldName), "field", enclosingClass(), row,
                                 static_cast<std::uint32_t>(indent + cursor - fieldName.size()));
                    }
                } else if (startsWithWord(line, "return") || startsWithWord(line, "if") ||
                           startsWithWord(line, "elif") || startsWithWord(line, "else") ||
                           startsWithWord(line, "for") || startsWithWord(line, "while") ||
                           startsWithWord(line, "with") || startsWithWord(line, "try") ||
                           startsWithWord(line, "except") || startsWithWord(line, "import") ||
                           startsWithWord(line, "from") || startsWithWord(line, "raise") ||
                           startsWithWord(line, "yield") || startsWithWord(line, "assert") ||
                           startsWithWord(line, "global") || startsWithWord(line, "nonlocal") ||
                           startsWithWord(line, "del") || startsWithWord(line, "pass") ||
                           startsWithWord(line, "break") || startsWithWord(line, "continue") ||
                           startsWithWord(line, "lambda") || startsWithWord(line, "match") ||
                           startsWithWord(line, "case") || startsWithWord(line, "print") ||
                           startsWithWord(line, "await") || startsWithWord(line, "async")) {
                    // statement keyword -- not a declaration
                } else if (const Size assign = findAssignment(line); assign != std::string_view::npos) {
                    std::vector<std::string_view> targets;
                    collectAssignmentTargets(line.substr(0, assign), &targets);
                    const std::string owner = currentContainer();
                    const bool insideClassBody = !stack.empty() && stack.back().kind == "class";
                    const std::string kind = insideClassBody ? "field" : "variable";
                    for (const std::string_view target : targets) {
                        if (target.empty() || isBuiltinTypeWord(target)) continue;
                        const std::string name(target);
                        if (!definedVariables.insert(name).second && kind == "variable") continue;
                        sink.add(name, kind, owner, row,
                                 static_cast<std::uint32_t>(indent + line.find(target)));
                    }
                }
            }
        }
        if (eol == std::string_view::npos) break;
        offset = eol + 1;
        ++row;
    }
    while (!stack.empty()) {
        finishFrame(stack.back(), lastRow);
        stack.pop_back();
    }
}

// Position of a plain assignment '=' in a Python statement (not ==, <=, >=, !=).
Size findAssignment(std::string_view line) {
    for (Size i = 0; i < line.size(); ++i) {
        if (line[i] != '=') continue;
        if (i + 1 < line.size() && line[i + 1] == '=') {
            ++i;
            continue;
        }
        if (i > 0) {
            const char previous = line[i - 1];
            if (previous == '=' || previous == '<' || previous == '>' || previous == '!' || previous == '+'
                || previous == '-' || previous == '*' || previous == '/' || previous == '%' ||
                previous == '&' || previous == '|' || previous == '^' || previous == ':') {
                continue;
            }
        }
        return i;
    }
    return std::string_view::npos;
}

// ---------------------------------------------------------------------------
// Lua collector (`function M:fn`, `function M.fn`, `local x`, `M.x = function`).
// ---------------------------------------------------------------------------

void extractLuaDefinitions(std::string_view code, DefinitionSink& sink) {
    std::uint32_t row = 0;
    Size offset = 0;
    std::unordered_set<std::string> definedVariables;
    while (offset <= code.size()) {
        const Size eol = code.find('\n', offset);
        const Size end = eol == std::string_view::npos ? code.size() : eol;
        const std::string_view rawLine = code.substr(offset, end - offset);
        Size indent = 0;
        while (indent < rawLine.size() && (rawLine[indent] == ' ' || rawLine[indent] == '\t')) ++indent;
        const std::string_view line = trimView(rawLine.substr(indent));
        if (!line.empty() && line.front() != '-') {
            std::string functionName;
            std::string functionOwner;
            const auto parseFunctionHeader = [&](std::string_view header) -> bool {
                const Size open = header.find('(');
                if (open == std::string_view::npos) return false;
                std::string_view qualified = trimView(header.substr(0, open));
                if (qualified.empty()) return false;
                const Size separator = qualified.find_last_of(":.");
                if (separator != std::string_view::npos) {
                    functionOwner = std::string(qualified.substr(0, separator));
                    functionName = std::string(qualified.substr(separator + 1));
                    if (!functionOwner.empty() && functionOwner.back() == ':') functionOwner.pop_back();
                } else {
                    functionName = std::string(qualified);
                }
                if (functionName.empty()) return false;
                const std::uint32_t nameColumn =
                    separator == std::string_view::npos
                        ? static_cast<std::uint32_t>(indent)
                        : static_cast<std::uint32_t>(indent + separator + 1);
                sink.add(functionName, functionOwner.empty() ? "function" : "method", functionOwner, row,
                         nameColumn);
                // Parameters.
                const Size close = header.rfind(')');
                const std::string_view params =
                    close == std::string_view::npos ? std::string_view()
                                                    : header.substr(open + 1, close - open - 1);
                std::size_t paramStart = 0;
                while (paramStart < params.size()) {
                    Size comma = params.find(',', paramStart);
                    if (comma == std::string_view::npos) comma = params.size();
                    std::string_view param = trimView(params.substr(paramStart, comma - paramStart));
                    if (!param.empty() && param != "...") {
                        Size cursor = 0;
                        const std::string_view paramName = readIdent(param, cursor);
                        if (!paramName.empty() && paramName != "self") {
                            sink.add(std::string(paramName), "parameter", functionName, row,
                                     static_cast<std::uint32_t>(indent + open + 1 + paramStart));
                        }
                    }
                    paramStart = comma + 1;
                }
                return true;
            };
            bool handled = false;
            if (startsWithWord(line, "local") && line.size() > 5 && trimView(line.substr(5)).rfind("function", 0) == 0) {
                const std::string_view rest = trimView(trimView(line.substr(5)).substr(8));
                handled = parseFunctionHeader(rest);
            } else if (startsWithWord(line, "function")) {
                handled = parseFunctionHeader(trimView(line.substr(8)));
            } else if (startsWithWord(line, "local") || startsWithWord(line, "global")) {
                const std::size_t prefixLength = startsWithWord(line, "local") ? 5 : 6;
                const std::string_view rest = trimView(line.substr(prefixLength));
                if (const Size assign = findAssignment(rest); assign != std::string_view::npos) {
                    std::vector<std::string_view> targets;
                    collectAssignmentTargets(rest.substr(0, assign), &targets);
                    for (const std::string_view target : targets) {
                        if (target.empty()) continue;
                        const std::string name(target);
                        if (!definedVariables.insert(name).second) continue;
                        sink.add(name, "variable", "", row, static_cast<std::uint32_t>(indent + prefixLength));
                    }
                    handled = true;
                }
            }
            if (!handled) {
                // `M.fn = function(...)` / `M:fn = function(...)`
                if (line.find("= function") != std::string_view::npos) {
                    const Size assign = line.find('=');
                    std::string_view qualified = trimView(line.substr(0, assign));
                    const Size separator = qualified.find_last_of(":.");
                    if (separator != std::string_view::npos) {
                        const std::string_view owner = qualified.substr(0, separator);
                        const std::string_view name = trimView(qualified.substr(separator + 1));
                        if (!name.empty() && !owner.empty()) {
                            sink.add(std::string(name), "method", std::string(owner), row,
                                     static_cast<std::uint32_t>(indent + separator + 1));
                        }
                    }
                } else if (const Size assign = findAssignment(line); assign != std::string_view::npos) {
                    std::string_view target = trimView(line.substr(0, assign));
                    if (!target.empty() && target.find_first_of(":.") == std::string_view::npos &&
                        isIdentStart(target.front())) {
                        const std::string name(target);
                        if (definedVariables.insert(name).second) {
                            sink.add(name, "variable", "", row, static_cast<std::uint32_t>(indent));
                        }
                    }
                }
            }
        }
        if (eol == std::string_view::npos) break;
        offset = eol + 1;
        ++row;
    }
}

// ---------------------------------------------------------------------------
// Generic collector (unknown code languages, e.g. future Shell support):
// `NAME=value`, `export NAME=value`, `function name`, `name() {`.
// ---------------------------------------------------------------------------

void extractGenericDefinitions(std::string_view code, DefinitionSink& sink) {
    std::uint32_t row = 0;
    Size offset = 0;
    std::unordered_set<std::string> definedVariables;
    while (offset <= code.size()) {
        const Size eol = code.find('\n', offset);
        const Size end = eol == std::string_view::npos ? code.size() : eol;
        const std::string_view rawLine = code.substr(offset, end - offset);
        Size indent = 0;
        while (indent < rawLine.size() && (rawLine[indent] == ' ' || rawLine[indent] == '\t')) ++indent;
        std::string_view line = trimView(rawLine.substr(indent));
        if (!line.empty() && line.front() != '#' && line.front() != '-' && line.front() != '/') {
            for (const std::string_view prefix : {"export ", "local ", "readonly ", "declare ", "set "}) {
                if (line.rfind(prefix, 0) == 0) {
                    line = trimView(line.substr(prefix.size()));
                    break;
                }
            }
            if (startsWithWord(line, "function")) {
                Size cursor = 8;
                const std::string_view name = readIdent(line, cursor);
                if (!name.empty()) {
                    sink.add(std::string(name), "function", "", row,
                             static_cast<std::uint32_t>(indent + cursor - name.size()));
                }
            } else if (const Size open = line.find("()"); open != std::string_view::npos) {
                std::string_view name = trimView(line.substr(0, open));
                if (!name.empty() && isIdentStart(name.front()) && name.find(' ') == std::string_view::npos) {
                    sink.add(std::string(name), "function", "", row, static_cast<std::uint32_t>(indent));
                }
            } else if (const Size assign = findAssignment(line); assign != std::string_view::npos) {
                std::string_view target = trimView(line.substr(0, assign));
                if (!target.empty() && isIdentStart(target.front()) &&
                    target.find_first_of(" :.") == std::string_view::npos) {
                    const std::string name(target);
                    if (definedVariables.insert(name).second) {
                        sink.add(name, "variable", "", row, static_cast<std::uint32_t>(indent));
                    }
                }
            }
        }
        if (eol == std::string_view::npos) break;
        offset = eol + 1;
        ++row;
    }
}

// ---------------------------------------------------------------------------
// Reference collector: exact positions, no comment/string/directive hits,
// qualifier (receiver/namespace) and read/write classification, enclosing
// container from the definition ranges.
// ---------------------------------------------------------------------------

struct ScopeInterval {
    std::uint32_t startLine = 0;
    std::uint32_t endLine = 0;
    std::string label;
};

std::string qualifierChain(const std::vector<Token>& tokens, std::size_t index) {
    std::string chain;
    std::size_t cursor = index;
    for (int level = 0; level < 3 && cursor >= 2; ++level) {
        const Token& op = tokens[cursor - 1];
        if (op.kind != TokenKind::Punct) return chain;
        if (op.text != "." && op.text != "->" && op.text != "::" && op.text != ":") return chain;
        const Token& qualifier = tokens[cursor - 2];
        if (qualifier.kind != TokenKind::Ident) return chain;
        if (chain.empty()) {
            chain = std::string(qualifier.text);
        } else {
            chain = std::string(qualifier.text) + (op.text == "->" ? "." : std::string(op.text)) + chain;
        }
        cursor -= 2;
    }
    return chain;
}

void extractReferences(const std::vector<Token>& tokens, LanguageId language,
                       const std::vector<SymbolRecord>& definitions, const std::string& file,
                       Extraction* extraction) {
    std::vector<ScopeInterval> intervals;
    intervals.reserve(definitions.size());
    for (const SymbolRecord& record : definitions) {
        if (record.range.end.line <= record.range.start.line) continue;
        const std::string_view kind(record.kind);
        if (kind != "function" && kind != "method" && kind != "class" && kind != "struct" &&
            kind != "namespace" && kind != "module" && kind != "interface" && kind != "type" &&
            kind != "union" && kind != "enum") {
            continue;
        }
        intervals.push_back(ScopeInterval{static_cast<std::uint32_t>(record.range.start.line),
                                          static_cast<std::uint32_t>(record.range.end.line), record.container.empty()
                                                                                              ? record.name
                                                                                              : record.container});
    }
    std::sort(intervals.begin(), intervals.end(), [](const ScopeInterval& a, const ScopeInterval& b) {
        if (a.startLine != b.startLine) return a.startLine < b.startLine;
        return a.endLine > b.endLine;
    });
    std::vector<ScopeInterval> active;
    std::size_t nextInterval = 0;
    std::uint32_t currentLine = 0;
    bool haveLine = false;
    const auto updateScopes = [&](std::uint32_t line) {
        if (!haveLine || line != currentLine) {
            haveLine = true;
            currentLine = line;
            active.erase(std::remove_if(active.begin(), active.end(),
                                        [line](const ScopeInterval& scope) { return scope.endLine < line; }),
                         active.end());
            while (nextInterval < intervals.size() && intervals[nextInterval].startLine <= line) {
                if (intervals[nextInterval].endLine >= line) {
                    active.push_back(intervals[nextInterval]);
                }
                ++nextInterval;
            }
        }
    };
    for (std::size_t i = 0; i < tokens.size(); ++i) {
        const Token& token = tokens[i];
        if (token.kind != TokenKind::Ident || token.directive) continue;
        if (token.text.size() < 2) continue;
        if (langdata::isKeyword(language, token.text)) continue;
        updateScopes(token.line);
        SymbolRecord record;
        record.name = std::string(token.text);
        record.kind = "reference";
        record.file = file;
        record.range = Range{Position{token.line, token.column},
                             Position{token.line, token.column + token.text.size()}};
        record.qualifier = qualifierChain(tokens, i);
        record.declaration = false;
        if (!active.empty()) record.container = active.back().label;
        bool writeAccess = false;
        if (i + 1 < tokens.size() && tokens[i + 1].kind == TokenKind::Punct) {
            const std::string_view next = tokens[i + 1].text;
            writeAccess = next == "=" || next == "+=" || next == "-=" || next == "*=" || next == "/=" ||
                          next == "%=" || next == "&=" || next == "|=" || next == "^=" ||
                          next == "<<=" || next == ">>=" || next == "??=" || next == "++" ||
                          next == "--";
        }
        if (!writeAccess && i >= 1 && tokens[i - 1].kind == TokenKind::Punct) {
            const std::string_view previous = tokens[i - 1].text;
            writeAccess = previous == "++" || previous == "--";
        }
        record.writeAccess = writeAccess;
        extraction->references.emplace_back(record.name, std::move(record));
        if (extraction->references.size() >= kMaxReferencesPerFile) break;
    }
}

// ---------------------------------------------------------------------------
// Entry point: tree-sitter scopes + lexical collectors + reference scan.
// ---------------------------------------------------------------------------

std::pair<std::string, std::string> splitQualifiedLabel(std::string_view label) {
    const Size separator = label.find_last_of(":.");
    if (separator == std::string_view::npos || separator == 0) return {std::string(label), {}};
    std::size_t ownerEnd = separator;
    if (label[ownerEnd - 1] == ':') --ownerEnd;
    std::string owner(label.substr(0, ownerEnd));
    std::string name(label.substr(separator + 1));
    if (name.empty()) return {std::string(label), {}};
    return {name, owner};
}

void extractSymbols(const std::string& file, const std::string& text, LanguageId language,
                    Extraction* extraction) {
    BreadcrumbTracker tracker;
    bool trackerValid = false;
    if (language == LanguageId::Json || language == LanguageId::Jsonc) {
        tracker.buildJson(text, language);
        trackerValid = true;
    } else {
        TsEngine engine;
        TsParseStats stats;
        TsTree tree = engine.parse(text, language, 40.0, &stats);
        if (tree.valid()) {
            tracker.build(engine, tree, text, language);
            if (tracker.scopes().empty()) {
                // P1 grammars compile in but not every language has a scope
                // query: fall back to the lexical outline (C#/Go/Python/JS/TS/
                // Rust/YAML/TOML, XREF-R7-03).
                tracker.buildLexical(text, language, /*includeFolds=*/true);
            }
            trackerValid = true;
        } else {
            tracker.buildLexical(text, language);
            trackerValid = true;
        }
    }
    const std::string fileKey = file;
    std::set<std::pair<std::string, std::uint32_t>> seen;
    DefinitionSink sink(fileKey, extraction, &seen);

    // 1) Precise lexical definitions first: they carry language-correct kinds
    //    (Go `type X struct` -> struct, parameters, fields, macros, ...).
    const Family family = familyFor(language);
    std::vector<Token> tokens;
    if (family != Family::Data) {
        std::vector<std::pair<Size, Size>> masked;
        Lexer(text, language).run(tokens, &masked);
        if (family == Family::Brace) {
            BraceCollector collector(tokens, language, sink);
            collector.run();
        } else {
            const std::string sanitized = sanitizeText(text, masked);
            if (family == Family::Python) {
                extractPythonDefinitions(sanitized, sink);
            } else if (family == Family::Lua) {
                extractLuaDefinitions(sanitized, sink);
            } else {
                extractGenericDefinitions(sanitized, sink);
            }
        }
    }

    // 2) Tree-sitter / BreadcrumbTracker scopes fill the outline always, and the
    //    definitions only when the precise collector did not already cover the
    //    same declaration.
    if (trackerValid) {
        std::set<std::pair<std::string, std::uint32_t>> outlineSeen;
        for (const BreadcrumbTracker::Scope& scope : tracker.scopes()) {
            SymbolRecord record;
            std::string name = scope.label;
            std::string container;
            if (scope.parent >= 0 && static_cast<std::size_t>(scope.parent) < tracker.scopes().size()) {
                container = tracker.scopes()[static_cast<std::size_t>(scope.parent)].label;
            }
            if (language == LanguageId::Lua) {
                auto split = splitQualifiedLabel(name);
                if (!split.second.empty()) {
                    name = std::move(split.first);
                    container = std::move(split.second);
                }
            }
            if (name.empty()) continue;
            record.name = name;
            record.kind = mapScopeKind(scope.kind);
            record.file = fileKey;
            record.range = Range{Position{scope.startRow, scope.startColumn},
                                 Position{scope.endRow, scope.endColumn}};
            record.container = container;
            record.declaration = true;
            if (outlineSeen.insert(std::make_pair(record.name,
                                                  static_cast<std::uint32_t>(scope.startRow)))
                    .second) {
                extraction->outline.push_back(record);
            }
            if (!seen.insert(std::make_pair(record.name, static_cast<std::uint32_t>(scope.startRow)))
                     .second) {
                continue;
            }
            extraction->definitions.push_back(std::move(record));
        }
    }

    if (family != Family::Data) {
        extractReferences(tokens, language, extraction->definitions, fileKey, extraction);
    }
}

}  // namespace

std::string BlankCommentsAndStrings(std::string_view text, LanguageId language) {
    // T2.7 / BR-65: one lexical source of truth for the reference scan and the
    // completion engine. Comments and string literals are replaced by spaces
    // (newlines preserved) so the identifier scan can never collect a word from
    // a comment or a literal. The traits cover Shell/SQL/HTML/XML/INI/Makefile/
    // Dockerfile and the C# raw/interpolated string boundaries.
    std::vector<Token> tokens;
    std::vector<std::pair<Size, Size>> masked;
    Lexer(text, language).run(tokens, &masked, /*collectTokens=*/false);
    if (masked.empty()) return std::string(text);
    std::string sanitized(text);
    for (const auto& range : masked) {
        const Size start = std::min<Size>(range.first, sanitized.size());
        const Size end = std::min<Size>(range.second, sanitized.size());
        for (Size i = start; i < end; ++i) {
            if (sanitized[i] != '\n' && sanitized[i] != '\r') sanitized[i] = ' ';
        }
    }
    return sanitized;
}

struct WorkspaceSymbolIndex::Impl {
    struct Core {
        explicit Core(ThreadPool& threadPool) : pool(threadPool) {}

        ThreadPool& pool;
        mutable std::mutex mutex;
        std::map<std::string, std::vector<SymbolRecord>> definitions;
        std::map<std::string, std::vector<SymbolRecord>> references;
        std::map<std::string, std::vector<SymbolRecord>> fileOutline;
        std::unordered_set<std::string> preferredFiles;
        std::atomic<bool> building{false};
        std::atomic<bool> cancelled{false};
        std::atomic<int> indexedFiles{0};
        std::atomic<int> symbolCountValue{0};
        std::atomic<std::size_t> referenceCount{0};
        std::string lastError;

        void clearIndex() {
            std::lock_guard<std::mutex> lock(mutex);
            definitions.clear();
            references.clear();
            fileOutline.clear();
            preferredFiles.clear();
            indexedFiles.store(0);
            symbolCountValue.store(0);
            referenceCount.store(0);
        }

        void removeFile(const std::string& file) {
            std::lock_guard<std::mutex> lock(mutex);
            for (auto it = definitions.begin(); it != definitions.end();) {
                std::vector<SymbolRecord>& records = it->second;
                records.erase(std::remove_if(records.begin(), records.end(),
                                             [&file](const SymbolRecord& record) { return record.file == file; }),
                              records.end());
                if (records.empty()) {
                    it = definitions.erase(it);
                } else {
                    ++it;
                }
            }
            for (auto it = references.begin(); it != references.end();) {
                std::vector<SymbolRecord>& records = it->second;
                records.erase(std::remove_if(records.begin(), records.end(),
                                             [&file](const SymbolRecord& record) { return record.file == file; }),
                              records.end());
                if (records.empty()) {
                    it = references.erase(it);
                } else {
                    ++it;
                }
            }
            fileOutline.erase(file);
        }

        void commitExtraction(const std::string& file, Extraction extraction, bool countSymbols) {
            std::lock_guard<std::mutex> lock(mutex);
            for (SymbolRecord& record : extraction.definitions) {
                definitions[record.name].push_back(std::move(record));
            }
            for (auto& entry : extraction.references) {
                if (referenceCount.load() >= kMaxTotalReferences) break;
                references[entry.first].push_back(std::move(entry.second));
                referenceCount.fetch_add(1);
            }
            if (!extraction.outline.empty()) {
                fileOutline[file] = std::move(extraction.outline);
            }
            if (countSymbols) {
                indexedFiles.fetch_add(1);
                symbolCountValue.store(static_cast<int>(definitions.size()));
            }
        }

        void setLastError(std::string message) {
            std::lock_guard<std::mutex> lock(mutex);
            lastError = std::move(message);
        }

        void refreshSymbolCount() {
            std::lock_guard<std::mutex> lock(mutex);
            symbolCountValue.store(static_cast<int>(definitions.size()));
        }

        void indexOneFile(const fs::path& path, bool collectReferences) {
            std::string text;
            if (!readTextFile(path, &text) || looksBinary(text)) return;
            const std::string fileKey = path::PathToUtf8(path);
            const LanguageId language = LanguageRegistry::fromPath(fileKey);
            if (language == LanguageId::PlainText) return;
            Extraction extraction;
            extractSymbols(fileKey, text, language, &extraction);
            if (!collectReferences) extraction.references.clear();
            if (extraction.definitions.empty() && extraction.references.empty()) return;
            commitExtraction(fileKey, std::move(extraction), /*countSymbols=*/true);
        }

        bool shouldCancel() const { return cancelled.load(); }
    };

    explicit Impl(ThreadPool& pool) : threadPool(pool), core(std::make_shared<Core>(pool)) {}

    ThreadPool& threadPool;
    std::shared_ptr<Core> core;
};

WorkspaceSymbolIndex::WorkspaceSymbolIndex(ThreadPool& pool) : impl_(std::make_unique<Impl>(pool)) {}

WorkspaceSymbolIndex::~WorkspaceSymbolIndex() {
    stop();
}

void WorkspaceSymbolIndex::start(const std::filesystem::path& root, bool trusted, ProgressCallback progress,
                                 DoneCallback done) {
    auto core = impl_->core;
    core->cancelled.store(false);
    core->building.store(true);
    core->clearIndex();
    if (!trusted) {
        // SB-I01 restricted mode: only the documents the UI explicitly pushes
        // via updateFile() are indexed; no directory walk happens.
        core->pool.post([core, done]() {
            core->setLastError(std::string());
            core->building.store(false);
            if (done) done();
        });
        return;
    }
    core->pool.post([core, root, progress, done]() {
        PathSanitizer::CycleGuard cycleGuard;
        std::string lastError;
        int processed = 0;
        int total = 0;
        std::vector<fs::path> files;
        bool truncated = false;
        std::error_code error;
        for (fs::recursive_directory_iterator it(root, fs::directory_options::skip_permission_denied, error), end;
             it != end && !error; it.increment(error)) {
            if (core->shouldCancel()) break;
            if (it->is_symlink(error)) {
                it.disable_recursion_pending();
                continue;
            }
            const std::string name = path::PathToUtf8(it->path().filename());
            if (it->is_directory(error)) {
                if (PathSanitizer::isBlacklistedDirectory(name)) {
                    it.disable_recursion_pending();
                    continue;
                }
                if (!cycleGuard.visit(it->path())) {
                    it.disable_recursion_pending();
                    continue;
                }
                continue;
            }
            if (!it->is_regular_file(error)) continue;
            if (LanguageRegistry::fromPath(path::PathToUtf8(it->path())) == LanguageId::PlainText) continue;
            files.push_back(it->path());
            if (files.size() >= limits::kMaxIndexedFiles) {
                truncated = true;
                break;
            }
        }
        total = static_cast<int>(files.size());
        if (progress) progress(0, total);
        for (const fs::path& file : files) {
            if (core->shouldCancel()) break;
            core->indexOneFile(file, true);
            ++processed;
            if (progress && (processed % 25 == 0 || processed == total)) progress(processed, total);
        }
        if (core->shouldCancel()) {
            core->setLastError("cancelled");
        } else if (truncated) {
            core->setLastError("文件数量超过 30,000，索引已截断");
        } else {
            core->setLastError(std::string());
        }
        core->refreshSymbolCount();
        core->building.store(false);
        if (done) done();
    });
}

void WorkspaceSymbolIndex::stop() {
    if (impl_) impl_->core->cancelled.store(true);
}

bool WorkspaceSymbolIndex::building() const { return impl_->core->building.load(); }

void WorkspaceSymbolIndex::clear() { impl_->core->clearIndex(); }

void WorkspaceSymbolIndex::setPreferredFiles(std::vector<std::string> files) {
    std::lock_guard<std::mutex> lock(impl_->core->mutex);
    impl_->core->preferredFiles.clear();
    for (std::string& file : files) {
        std::string normalized = path::Normalize(file);
        for (char& c : normalized) {
            if (c == '/') c = '\\';
        }
        std::string lowered;
        lowered.reserve(normalized.size());
        for (const char c : normalized) lowered.push_back(static_cast<char>(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c));
        impl_->core->preferredFiles.insert(std::move(lowered));
    }
}

std::size_t WorkspaceSymbolIndex::preferredFileCount() const {
    std::lock_guard<std::mutex> lock(impl_->core->mutex);
    return impl_->core->preferredFiles.size();
}

namespace {

bool isPreferred(const std::unordered_set<std::string>& preferred, const std::string& file) {
    if (preferred.empty() || file.empty()) return false;
    std::string lowered;
    lowered.reserve(file.size());
    for (const char c : file) {
        if (c == '/') {
            lowered.push_back('\\');
        } else {
            lowered.push_back(static_cast<char>(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c));
        }
    }
    return preferred.count(lowered) != 0;
}

struct QualifiedQuery {
    std::string base;
    std::string prefix;
    bool hasPrefix = false;
};

QualifiedQuery splitQuery(std::string_view name) {
    QualifiedQuery query;
    const std::string text(name);
    const Size separator = text.find_last_of(":.");
    if (separator == std::string::npos || separator == 0 || separator + 1 >= text.size()) {
        query.base = text;
        return query;
    }
    std::string prefix = text.substr(0, separator);
    if (!prefix.empty() && prefix.back() == ':') prefix.pop_back();
    if (prefix.empty()) {
        query.base = text;
        return query;
    }
    query.base = text.substr(separator + 1);
    query.prefix = std::move(prefix);
    query.hasPrefix = true;
    return query;
}

bool containerMatches(std::string_view container, std::string_view prefix) {
    if (container.empty()) return false;
    if (container == prefix) return true;
    if (str::EndsWithI(container, prefix)) {
        if (container.size() == prefix.size()) return true;
        const char boundary = container[container.size() - prefix.size() - 1];
        return boundary == ':' || boundary == '.' || boundary == '/' || boundary == '\\';
    }
    return false;
}

}  // namespace

void WorkspaceSymbolIndex::updateFile(const std::filesystem::path& file, std::string_view text,
                                      LanguageId language) {
    if (file.empty()) return;
    std::string textCopy(text);
    if (looksBinary(textCopy)) return;
    if (language == LanguageId::PlainText) language = LanguageRegistry::fromPath(path::PathToUtf8(file));
    if (language == LanguageId::PlainText) return;
    const std::string fileKey = path::PathToUtf8(file);
    Extraction extraction;
    extractSymbols(fileKey, textCopy, language, &extraction);
    impl_->core->removeFile(fileKey);
    impl_->core->commitExtraction(fileKey, std::move(extraction), /*countSymbols=*/true);
}

std::vector<SymbolRecord> WorkspaceSymbolIndex::findDefinitions(std::string_view name) const {
    std::lock_guard<std::mutex> lock(impl_->core->mutex);
    std::vector<SymbolRecord> result;
    const QualifiedQuery query = splitQuery(name);
    const auto found = impl_->core->definitions.find(query.base);
    if (found != impl_->core->definitions.end()) {
        for (const SymbolRecord& record : found->second) {
            if (query.hasPrefix && !containerMatches(record.container, query.prefix)) continue;
            result.push_back(record);
        }
        if (result.empty() && query.hasPrefix) result = found->second;
    }
    const auto& preferred = impl_->core->preferredFiles;
    std::sort(result.begin(), result.end(), [&preferred](const SymbolRecord& a, const SymbolRecord& b) {
        const bool preferredA = isPreferred(preferred, a.file);
        const bool preferredB = isPreferred(preferred, b.file);
        if (preferredA != preferredB) return preferredA;
        const int priorityA = kindPriority(a.kind);
        const int priorityB = kindPriority(b.kind);
        if (priorityA != priorityB) return priorityA < priorityB;
        if (a.file != b.file) return a.file < b.file;
        return a.range.start.line < b.range.start.line;
    });
    return result;
}

std::vector<SymbolRecord> WorkspaceSymbolIndex::findReferences(std::string_view name) const {
    std::lock_guard<std::mutex> lock(impl_->core->mutex);
    std::vector<SymbolRecord> result;
    const QualifiedQuery query = splitQuery(name);
    const auto found = impl_->core->references.find(query.base);
    if (found == impl_->core->references.end()) return result;
    for (const SymbolRecord& record : found->second) {
        if (query.hasPrefix) {
            const bool qualifierMatch = record.qualifier.empty() ||
                                        containerMatches(record.qualifier, query.prefix) ||
                                        containerMatches(record.container, query.prefix);
            if (!qualifierMatch) continue;
        }
        result.push_back(record);
    }
    const auto& preferred = impl_->core->preferredFiles;
    std::sort(result.begin(), result.end(), [&preferred](const SymbolRecord& a, const SymbolRecord& b) {
        const bool preferredA = isPreferred(preferred, a.file);
        const bool preferredB = isPreferred(preferred, b.file);
        if (preferredA != preferredB) return preferredA;
        if (a.file != b.file) return a.file < b.file;
        if (a.range.start.line != b.range.start.line) return a.range.start.line < b.range.start.line;
        return a.range.start.column < b.range.start.column;
    });
    if (result.size() > 500) result.resize(500);
    return result;
}

std::vector<SymbolRecord> WorkspaceSymbolIndex::search(std::string_view query, std::size_t maxResults) const {
    struct Scored {
        SymbolRecord record;
        int score = 0;
    };
    std::vector<Scored> scored;
    {
        std::lock_guard<std::mutex> lock(impl_->core->mutex);
        scored.reserve(impl_->core->definitions.size());
        for (const auto& entry : impl_->core->definitions) {
            const std::string_view name = entry.first;
            int score = 0;
            if (query.empty()) {
                score = 100;
            } else {
                const int fuzzy = str::FuzzyMatch(name, query, false);
                if (fuzzy < 0) continue;
                score = fuzzy + 100;
                if (str::StartsWithI(name, query)) score += 300;
                if (name.size() == query.size()) score += 300;
            }
            for (const SymbolRecord& record : entry.second) {
                Scored item;
                item.record = record;
                item.score = score;
                if (isPreferred(impl_->core->preferredFiles, record.file)) item.score += 400;
                scored.push_back(std::move(item));
                if (scored.size() > 20000) break;
            }
        }
    }
    std::sort(scored.begin(), scored.end(), [](const Scored& a, const Scored& b) {
        if (a.score != b.score) return a.score > b.score;
        if (a.record.name != b.record.name) return a.record.name < b.record.name;
        if (a.record.file != b.record.file) return a.record.file < b.record.file;
        return a.record.range.start.line < b.record.range.start.line;
    });
    std::vector<SymbolRecord> result;
    result.reserve(std::min(scored.size(), maxResults));
    for (const Scored& item : scored) {
        result.push_back(item.record);
        if (result.size() >= maxResults) break;
    }
    return result;
}

std::vector<SymbolRecord> WorkspaceSymbolIndex::outlineFor(std::string_view file) const {
    std::lock_guard<std::mutex> lock(impl_->core->mutex);
    const auto found = impl_->core->fileOutline.find(std::string(file));
    if (found == impl_->core->fileOutline.end()) return {};
    std::vector<SymbolRecord> result = found->second;
    std::sort(result.begin(), result.end(), [](const SymbolRecord& a, const SymbolRecord& b) {
        if (a.range.start.line != b.range.start.line) return a.range.start.line < b.range.start.line;
        return a.range.start.column < b.range.start.column;
    });
    return result;
}

std::size_t WorkspaceSymbolIndex::indexedFileCount() const {
    return static_cast<std::size_t>(impl_->core->indexedFiles.load());
}

std::size_t WorkspaceSymbolIndex::symbolCount() const {
    return static_cast<std::size_t>(impl_->core->symbolCountValue.load());
}

std::string WorkspaceSymbolIndex::lastError() const {
    std::lock_guard<std::mutex> lock(impl_->core->mutex);
    return impl_->core->lastError;
}

}  // namespace npide
