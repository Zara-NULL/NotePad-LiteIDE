// SPDX-License-Identifier: MIT
// Per-document analysis pipeline: viewport tree-sitter highlighting, syntax
// diagnostics, folds, bracket matching, breadcrumbs and outline
// (W3.1 / W3.3 / W4.4 / FR-07 / FR-11 / FR-20 / CON-07 / NFR-03).
#include "intelligence/DocumentAnalyzer.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "core/LanguageId.hpp"
#include "core/PathUtil.hpp"
#include "core/Types.hpp"
#include "editor/TextDocument.hpp"
#include "intelligence/BreadcrumbTracker.hpp"
#include "intelligence/DiagnosticBus.hpp"
#include "intelligence/HighlightMapper.hpp"
#include "intelligence/LanguageRegistry.hpp"
#include "intelligence/SyntaxRuleEngine.hpp"
#include "intelligence/TsEngine.hpp"
#include "security/Limits.hpp"

namespace npide {
namespace {

constexpr Size kDefaultViewportLines = 200;
constexpr std::size_t kMaxSyntaxDiagnostics = 200;
// Lexical folds/outline/breadcrumbs are cheap enough to build eagerly up to this
// size; above it they stay lazy (or are skipped entirely for degraded files).
constexpr Size kEagerStructureBytes = 512 * 1024;
constexpr Size kMaxLazyStructureBytes = 4 * 1024 * 1024;
// Above this size the first analysis frame only parses the viewport window
// (progressive two-frame first paint); the full-document parse completes on the
// next analyze() call, so every frame stays inside the 40 ms AC-03 budget.
constexpr Size kProgressiveFirstFrameBytes = 64 * 1024;

TSPoint advancePoint(std::string_view text, Size from, Size to, TSPoint start) {
    TSPoint point = start;
    const std::size_t begin = std::min(from, text.size());
    const std::size_t end = std::min(to, text.size());
    for (std::size_t i = begin; i < end; ++i) {
        if (text[i] == '\n') {
            ++point.row;
            point.column = 0;
        } else {
            ++point.column;
        }
    }
    return point;
}

// Splits a (possibly multi-line) query capture into per-line styled spans.
void appendStyledSpan(std::vector<StyledSpan>& out, std::string_view text, const TsCaptureSpan& capture,
                      StyleId style, std::uint32_t firstAllowed, std::uint32_t lastAllowed) {
    if (style == StyleId::Plain || capture.startByte >= text.size() || capture.endByte > text.size() ||
        capture.endByte <= capture.startByte) {
        return;
    }
    std::uint32_t row = capture.startRow;
    std::size_t segmentStart = capture.startColumn;
    std::size_t column = capture.startColumn;
    for (std::size_t i = capture.startByte; i < capture.endByte; ++i) {
        if (row > lastAllowed) break;
        if (text[i] == '\n') {
            if (row >= firstAllowed && column > segmentStart) {
                out.push_back(StyledSpan{row, segmentStart, column, style});
            }
            ++row;
            column = 0;
            segmentStart = 0;
        } else {
            ++column;
        }
    }
    if (row >= firstAllowed && row <= lastAllowed && column > segmentStart) {
        out.push_back(StyledSpan{row, segmentStart, column, style});
    }
}

bool isBracketChar(char c) { return c == '(' || c == ')' || c == '[' || c == ']' || c == '{' || c == '}'; }

bool equalsIgnoreCaseAscii(std::string_view left, std::string_view right) noexcept {
    if (left.size() != right.size()) return false;
    for (std::size_t i = 0; i < left.size(); ++i) {
        char a = left[i];
        char b = right[i];
        if (a >= 'A' && a <= 'Z') a = static_cast<char>(a - 'A' + 'a');
        if (b >= 'A' && b <= 'Z') b = static_cast<char>(b - 'A' + 'a');
        if (a != b) return false;
    }
    return true;
}

char matchingCloser(char open) {
    switch (open) {
        case '(':
            return ')';
        case '[':
            return ']';
        case '{':
            return '}';
        default:
            return '\0';
    }
}

bool isCloserOf(char close, char open) { return matchingCloser(open) == close; }

bool isBracketLanguageIdent(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
}

bool isIdentChar(char c) { return isBracketLanguageIdent(c); }

// Lexical bracket scanner used for rainbow brackets. Strings and comments are
// skipped so braces inside string literals never pair.
struct BracketScanner {
    std::string_view text;
    LanguageId language = LanguageId::PlainText;

    bool hashCommentLanguage() const {
        switch (language) {
            case LanguageId::CMake:
            case LanguageId::Python:
            case LanguageId::PowerShell:
            case LanguageId::Yaml:
            case LanguageId::Toml:
            case LanguageId::Shell:
                return true;
            default:
                return false;
        }
    }

    bool shellHashComment(std::size_t index) const {
        // Shell: '#' only starts a comment at the beginning of a word
        // (${VAR#prefix} / foo#bar are not comments).
        if (index == 0) return true;
        const char previous = text[index - 1];
        return previous == '\n' || previous == ' ' || previous == '\t' || previous == ';' ||
               previous == '&' || previous == '(' || previous == '|';
    }

    bool skipLineComment(char c, std::size_t& i) const {
        const bool slashPair = c == '/' && i + 1 < text.size() && text[i + 1] == '/';
        const bool luaComment =
            c == '-' && i + 1 < text.size() && text[i + 1] == '-' && language == LanguageId::Lua;
        bool hashComment = false;
        if (!slashPair && !luaComment && c == '#' && hashCommentLanguage()) {
            if (language == LanguageId::Yaml) {
                // YAML '#' only starts a comment at line start / after space.
                hashComment = i == 0 || text[i - 1] == '\n' || text[i - 1] == ' ' || text[i - 1] == '\t';
            } else if (language == LanguageId::Toml) {
                // TOML: '#' starts a comment anywhere outside a string
                // (`a = 1#note`, `arr = [1, 2]#(`) - TOML-R9-02 / BR-72.
                hashComment = true;
            } else if (language == LanguageId::Shell) {
                hashComment = shellHashComment(i);
            } else {
                hashComment = true;
            }
        }
        if (!slashPair && !hashComment && !luaComment) return false;
        const std::size_t eol = text.find('\n', i);
        i = eol == std::string_view::npos ? text.size() : eol;
        return true;
    }

    bool skipBlockComment(std::size_t& i) const {
        if (i + 1 >= text.size()) return false;
        if (text[i] == '/' && text[i + 1] == '*') {
            const std::size_t close = text.find("*/", i + 2);
            i = close == std::string_view::npos ? text.size() : close + 2;
            return true;
        }
        if (language == LanguageId::PowerShell && text[i] == '<' && text[i + 1] == '#') {
            const std::size_t close = text.find("#>", i + 2);
            i = close == std::string_view::npos ? text.size() : close + 2;
            return true;
        }
        if (language == LanguageId::Lua && i + 2 < text.size() && text[i] == '-' && text[i + 1] == '-' &&
            text[i + 2] == '[') {
            // --[[ ... ]] and levelled variants --[==[ ... ]==] (HL-R7-03).
            std::size_t cursor = i + 3;
            std::size_t level = 0;
            while (cursor < text.size() && text[cursor] == '=') {
                ++level;
                ++cursor;
            }
            if (cursor < text.size() && text[cursor] == '[') {
                std::string closing = "]";
                closing.append(level, '=');
                closing += "]";
                const std::size_t close = text.find(std::string_view(closing), cursor + 1);
                i = close == std::string_view::npos ? text.size() : close + closing.size();
                return true;
            }
        }
        return false;
    }

    // Rust 'a / 'static / '_ are lifetimes; they must not swallow the line.
    bool isRustLifetime(std::size_t quote) const {
        if (quote + 1 >= text.size()) return false;
        const char next = text[quote + 1];
        if (!((next >= 'a' && next <= 'z') || (next >= 'A' && next <= 'Z') || next == '_')) return false;
        std::size_t end = quote + 2;
        while (end < text.size() && ((text[end] >= 'a' && text[end] <= 'z') ||
                                     (text[end] >= 'A' && text[end] <= 'Z') ||
                                     (text[end] >= '0' && text[end] <= '9') || text[end] == '_')) {
            ++end;
        }
        return !(end < text.size() && text[end] == '\'' && end == quote + 2);
    }

    std::size_t scanQuoted(std::size_t quote, bool allowNewline) const {
        const char delimiter = text[quote];
        std::size_t j = quote + 1;
        while (j < text.size()) {
            if (text[j] == '\\' && j + 1 < text.size()) {
                j += 2;
                continue;
            }
            if (text[j] == delimiter) return j + 1;
            if (text[j] == '\n' && !allowNewline) return j;
            ++j;
        }
        return text.size();
    }

    std::size_t scanVerbatim(std::size_t quote) const {
        std::size_t j = quote + 1;
        while (j < text.size()) {
            if (text[j] == '"') {
                if (j + 1 < text.size() && text[j + 1] == '"') {
                    j += 2;
                    continue;
                }
                return j + 1;
            }
            ++j;
        }
        return text.size();
    }

    std::size_t scanLuaLongString(std::size_t start) const {
        std::size_t cursor = start + 1;
        std::size_t level = 0;
        while (cursor < text.size() && text[cursor] == '=') {
            ++level;
            ++cursor;
        }
        if (cursor >= text.size() || text[cursor] != '[') return start + 1;
        std::string closing = "]";
        closing.append(level, '=');
        closing += "]";
        const std::size_t close = text.find(std::string_view(closing), cursor + 1);
        return close == std::string_view::npos ? text.size() : close + closing.size();
    }

    // Shell heredoc: `<<EOF`, `<<-EOF`, `<<'EOF'` run to the delimiter line.
    bool skipHeredoc(std::size_t& i) const {
        if (i + 1 >= text.size() || text[i] != '<' || text[i + 1] != '<') return false;
        std::size_t cursor = i + 2;
        if (cursor < text.size() && text[cursor] == '-') ++cursor;
        while (cursor < text.size() && (text[cursor] == ' ' || text[cursor] == '\t')) ++cursor;
        std::string delimiter;
        if (cursor < text.size() && (text[cursor] == '\'' || text[cursor] == '"')) {
            const char quote = text[cursor];
            ++cursor;
            const std::size_t start = cursor;
            while (cursor < text.size() && text[cursor] != quote && text[cursor] != '\n') ++cursor;
            delimiter = std::string(text.substr(start, cursor - start));
        } else {
            const std::size_t start = cursor;
            while (cursor < text.size() && (isBracketLanguageIdent(text[cursor]) || text[cursor] == '-')) {
                ++cursor;
            }
            delimiter = std::string(text.substr(start, cursor - start));
        }
        if (delimiter.empty()) return false;
        std::size_t lineStart = text.find('\n', cursor);
        if (lineStart == std::string_view::npos) {
            i = text.size();
            return true;
        }
        ++lineStart;
        while (lineStart < text.size()) {
            const std::size_t eol = text.find('\n', lineStart);
            const std::size_t end = eol == std::string_view::npos ? text.size() : eol;
            std::string_view line = text.substr(lineStart, end - lineStart);
            while (!line.empty() && (line.front() == ' ' || line.front() == '\t')) line.remove_prefix(1);
            while (!line.empty() && (line.back() == ' ' || line.back() == '\t' || line.back() == '\r')) {
                line.remove_suffix(1);
            }
            if (line == delimiter) {
                i = end;
                return true;
            }
            if (eol == std::string_view::npos) break;
            lineStart = eol + 1;
        }
        i = text.size();
        return true;
    }

    // TOML 1.0 strings (TOML-R9-01 / BR-71 / RAC-62):
    //   * `'...'` / `'''...'''` are literal: NO backslash escapes, so a path
    //     like `'C:\Users\name\'` ends at the second quote;
    //   * `"..."` / `"""..."""` are basic: `\"` / `\\` are escapes and a
    //     multi-line string may close with a run of 3-5 quotes.
    std::size_t scanTomlBasic(std::size_t quote) const {
        std::size_t j = quote + 1;
        while (j < text.size()) {
            if (text[j] == '\\' && j + 1 < text.size()) {
                j += 2;
                continue;
            }
            if (text[j] == '"') return j + 1;
            if (text[j] == '\n' || text[j] == '\r') return j;
            ++j;
        }
        return text.size();
    }

    std::size_t scanTomlLiteral(std::size_t quote) const {
        // TOML-R10-02 / T0.1: a single-line literal string must stop at the end
        // of the line. `text.find` used to scan the whole document, so an
        // unterminated `'...` swallowed every following line.
        std::size_t j = quote + 1;
        while (j < text.size()) {
            const char c = text[j];
            if (c == '\'') return j + 1;
            if (c == '\n' || c == '\r') return j;  // unterminated literal string: EOL
            ++j;
        }
        return text.size();
    }

    std::size_t scanTomlMultiline(std::size_t quote, bool literal) const {
        std::size_t j = quote + 3;
        while (j < text.size()) {
            const char c = text[j];
            if (!literal && c == '\\' && j + 1 < text.size()) {
                j += 2;
                continue;
            }
            if (c == (literal ? '\'' : '"')) {
                std::size_t run = 0;
                while (j + run < text.size() && text[j + run] == c) ++run;
                if (run >= 3) return j + run;
                j += run;
                continue;
            }
            ++j;
        }
        return text.size();
    }

    bool skipString(std::size_t& i) const {
        const char quote = text[i];
        const bool isCSharp = language == LanguageId::CSharp;
        const bool isPython = language == LanguageId::Python;
        const bool isToml = language == LanguageId::Toml;
        const bool isTemplate =
            (language == LanguageId::JavaScript || language == LanguageId::TypeScript) && quote == '`';

        if (language == LanguageId::Shell && quote == '<' && skipHeredoc(i)) return true;

        if (isCSharp) {
            const auto scanFrom = [&](std::size_t quotePos, bool verbatim) -> bool {
                if (quotePos >= text.size() || text[quotePos] != '"') return false;
                i = verbatim ? scanVerbatim(quotePos) : scanQuoted(quotePos, false);
                return true;
            };
            if (quote == '@' && i + 1 < text.size() && text[i + 1] == '"') return scanFrom(i + 1, true);
            // C# 11 `@$"` (verbatim interpolated) comes BEFORE the `$@"` form;
            // the old order mis-parsed `@$"C:\"` (HL-R7-03).
            if (quote == '@' && i + 2 < text.size() && text[i + 1] == '$' && text[i + 2] == '"') {
                return scanFrom(i + 2, true);
            }
            if (quote == '$') {
                std::size_t dollars = 0;
                while (i + dollars < text.size() && text[i + dollars] == '$') ++dollars;
                const std::size_t after = i + dollars;
                if (after + 2 < text.size() && text[after] == '@' && text[after + 1] == '"') {
                    return scanFrom(after + 1, true);
                }
                if (after + 3 < text.size() && text[after] == '"' && text[after + 1] == '"' &&
                    text[after + 2] == '"') {
                    const std::size_t close = text.find("\"\"\"", after + 3);
                    i = close == std::string_view::npos ? text.size() : close + 3;
                    return true;
                }
                if (after < text.size() && text[after] == '"') return scanFrom(after, false);
                return false;
            }
            if (quote == '"' && i + 2 < text.size() && text[i + 1] == '"' && text[i + 2] == '"') {
                const std::size_t close = text.find("\"\"\"", i + 3);
                i = close == std::string_view::npos ? text.size() : close + 3;
                return true;
            }
        }
        if (isToml && (quote == '"' || quote == '\'') && i + 2 < text.size() &&
            text[i + 1] == quote && text[i + 2] == quote) {
            i = scanTomlMultiline(i, quote == '\'');
            return true;
        }
        if (isPython && (quote == '"' || quote == '\'') && i + 2 < text.size() &&
            text[i + 1] == quote && text[i + 2] == quote) {
            const std::size_t close = text.find(std::string(3, quote), i + 3);
            i = close == std::string_view::npos ? text.size() : close + 3;
            return true;
        }
        if (language == LanguageId::Go && quote == '`') {
            // Go raw string literal: backtick delimited, no escapes (HL-R7-03).
            const std::size_t close = text.find('`', i + 1);
            i = close == std::string_view::npos ? text.size() : close + 1;
            return true;
        }
        if (language == LanguageId::Rust && quote == 'r' && (i == 0 || !isBracketLanguageIdent(text[i - 1]))) {
            // r"..." / r#"..."# / r##"..."##
            std::size_t cursor = i + 1;
            std::size_t hashes = 0;
            while (cursor < text.size() && text[cursor] == '#') {
                ++hashes;
                ++cursor;
            }
            if (cursor < text.size() && text[cursor] == '"') {
                std::string closing = "\"";
                closing.append(hashes, '#');
                const std::size_t close = text.find(std::string_view(closing), cursor + 1);
                i = close == std::string_view::npos ? text.size() : close + closing.size();
                return true;
            }
        }
        if (language == LanguageId::Cpp && quote == 'R' && i + 1 < text.size() && text[i + 1] == '"' &&
            (i == 0 || !isBracketLanguageIdent(text[i - 1]))) {
            const std::size_t open = text.find('(', i + 2);
            if (open != std::string_view::npos && open - (i + 2) <= 16) {
                std::string closing = ")";
                closing.append(text.substr(i + 2, open - i - 2));
                closing += '"';
                const std::size_t close = text.find(std::string_view(closing), open + 1);
                i = close == std::string_view::npos ? text.size() : close + closing.size();
                return true;
            }
        }
        if (language == LanguageId::Lua && quote == '[' && i + 1 < text.size() &&
            (text[i + 1] == '[' || text[i + 1] == '=')) {
            const std::size_t end = scanLuaLongString(i);
            if (end > i + 1) {
                i = end;
                return true;
            }
        }
        if (isTemplate) {
            std::size_t j = i + 1;
            while (j < text.size()) {
                if (text[j] == '\\' && j + 1 < text.size()) {
                    j += 2;
                    continue;
                }
                if (text[j] == '`') {
                    i = j + 1;
                    return true;
                }
                ++j;
            }
            i = text.size();
            return true;
        }
        if (language == LanguageId::Rust && quote == '\'' && isRustLifetime(i)) return false;
        if (quote != '"' && quote != '\'') return false;
        if (isToml) {
            // Literal single-quoted strings never consume backslash escapes.
            i = quote == '\'' ? scanTomlLiteral(i) : scanTomlBasic(i);
            return true;
        }
        i = scanQuoted(i, false);
        return true;
    }
};

// ---------------------------------------------------------------------------
// 64-bit lexical line-state cache (T1.4 / HL-R7-03).
//
// The viewport highlighter is fed a slice that starts at the line where the
// currently open multi-line construct began (`regionStartLine`), so scrolling
// past the opening `/*`, `"""`, `--[[` or heredoc line never loses the colour.
// States are packed into 64 bits: construct kind (0-7), delimiter char (8-15),
// delimiter level (16-23); the opening line lives in a parallel array.
// ---------------------------------------------------------------------------

enum class LineConstruct : std::uint8_t {
    Normal = 0,
    BlockComment,
    LuaLongComment,
    LuaLongString,
    TripleString,
    VerbatimString,
    RawString,
    TemplateString,
    Heredoc,
};

std::uint64_t encodeLineState(LineConstruct kind, char quote = '\0', std::uint8_t level = 0) {
    return static_cast<std::uint64_t>(kind) |
           (static_cast<std::uint64_t>(static_cast<unsigned char>(quote)) << 8) |
           (static_cast<std::uint64_t>(level) << 16);
}

LineConstruct lineStateKind(std::uint64_t state) {
    return static_cast<LineConstruct>(state & 0xFFull);
}

char lineStateQuote(std::uint64_t state) { return static_cast<char>((state >> 8) & 0xFFull); }

std::uint8_t lineStateLevel(std::uint64_t state) {
    return static_cast<std::uint8_t>((state >> 16) & 0xFFull);
}

struct LineStateTraits {
    bool blockComment = false;
    bool luaComments = false;
    bool luaLongBrackets = false;
    bool tripleStrings = false;
    bool csharpStrings = false;
    bool jsTemplate = false;
    bool goRaw = false;
    bool rustRaw = false;
    bool cppRaw = false;
    bool shellHeredoc = false;
    bool slashLine = false;
    bool hashLine = false;
};

LineStateTraits lineStateTraitsFor(LanguageId language) {
    LineStateTraits traits;
    switch (language) {
        case LanguageId::C:
        case LanguageId::Cpp:
            traits.blockComment = true;
            traits.slashLine = true;
            traits.cppRaw = language == LanguageId::Cpp;
            break;
        case LanguageId::CSharp:
            traits.blockComment = true;
            traits.slashLine = true;
            traits.csharpStrings = true;
            break;
        case LanguageId::Rust:
            traits.blockComment = true;
            traits.slashLine = true;
            traits.rustRaw = true;
            break;
        case LanguageId::Go:
            traits.blockComment = true;
            traits.slashLine = true;
            traits.goRaw = true;
            break;
        case LanguageId::JavaScript:
        case LanguageId::TypeScript:
            traits.blockComment = true;
            traits.slashLine = true;
            traits.jsTemplate = true;
            break;
        case LanguageId::Lua:
            traits.luaComments = true;
            traits.luaLongBrackets = true;
            break;
        case LanguageId::Python:
            traits.hashLine = true;
            traits.tripleStrings = true;
            break;
        case LanguageId::Toml:
            traits.hashLine = true;
            traits.tripleStrings = true;
            break;
        case LanguageId::Yaml:
            traits.hashLine = true;
            break;
        case LanguageId::Shell:
            traits.hashLine = true;
            // Shell has no `//` line comments: `https://...` and `${a//b/c}` must
            // not swallow the rest of the line's lexical state (HL-R8-04).
            traits.shellHeredoc = true;
            break;
        default:
            break;
    }
    return traits;
}

class LineStateTracker {
public:
    struct Info {
        LineConstruct kind = LineConstruct::Normal;
        std::uint32_t regionStartLine = 0;
    };

    // Beyond this many lines the cache is disabled (the analyzer is already in
    // degraded mode for large files).
    static constexpr Size kMaxCachedLines = 300000;

    void reset() {
        states_.assign(1, encodeLineState(LineConstruct::Normal));
        regionStarts_.assign(1, 0);
        scannedBytes_ = 0;
        line_ = 0;
        kind_ = LineConstruct::Normal;
        quote_ = '\0';
        level_ = 0;
        regionStartLine_ = 0;
        heredocDelimiter_.clear();
        rawDelimiter_.clear();
        finished_ = false;
    }

    // Scans forward until the state at the beginning of `row` is known.
    void ensureUpTo(std::string_view text, LanguageId language, Size row) {
        if (finished_ || row >= kMaxCachedLines) return;
        if (states_.size() > row) return;
        const LineStateTraits traits = lineStateTraitsFor(language);
        Size i = scannedBytes_;
        const Size size = text.size();
        while (i < size && states_.size() <= row) {
            const char c = text[i];
            if (c == '\n') {
                ++line_;
                states_.push_back(encodeLineState(kind_, quote_, level_));
                regionStarts_.push_back(regionStartLine_);
                ++i;
                continue;
            }
            if (c == '\r') {
                ++i;
                continue;
            }
            switch (kind_) {
                case LineConstruct::BlockComment: {
                    if (c == '*' && i + 1 < size && text[i + 1] == '/') {
                        kind_ = LineConstruct::Normal;
                        i += 2;
                    } else {
                        ++i;
                    }
                    continue;
                }
                case LineConstruct::LuaLongComment:
                case LineConstruct::LuaLongString: {
                    if (c == ']') {
                        Size cursor = i + 1;
                        Size equals = 0;
                        while (cursor < size && text[cursor] == '=') {
                            ++equals;
                            ++cursor;
                        }
                        if (cursor < size && text[cursor] == ']' && equals == level_) {
                            kind_ = LineConstruct::Normal;
                            i = cursor + 1;
                            continue;
                        }
                    }
                    ++i;
                    continue;
                }
                case LineConstruct::TripleString: {
                    // TOML literal `'''...'''` never honours backslash escapes;
                    // basic `"""..."""` does, and both may close with a run of
                    // 3-5 quotes (TOML-R9-01 / RAC-62).
                    const bool literal = language == LanguageId::Toml && quote_ == '\'';
                    if (!literal && c == '\\' && i + 1 < size) {
                        i += 2;
                        continue;
                    }
                    if (c == quote_) {
                        Size run = 0;
                        while (i + run < size && text[i + run] == quote_) ++run;
                        if (run >= 3) {
                            kind_ = LineConstruct::Normal;
                            i += run;
                            continue;
                        }
                        i += run;
                        continue;
                    }
                    ++i;
                    continue;
                }
                case LineConstruct::VerbatimString: {
                    if (c == '"') {
                        if (i + 1 < size && text[i + 1] == '"') {
                            i += 2;
                        } else {
                            kind_ = LineConstruct::Normal;
                            ++i;
                        }
                    } else {
                        ++i;
                    }
                    continue;
                }
                case LineConstruct::TemplateString: {
                    if (c == '\\' && i + 1 < size) {
                        i += 2;
                    } else if (c == '`') {
                        kind_ = LineConstruct::Normal;
                        ++i;
                    } else {
                        ++i;
                    }
                    continue;
                }
                case LineConstruct::RawString: {
                    if (traits.goRaw && c == '`') {
                        kind_ = LineConstruct::Normal;
                        ++i;
                        continue;
                    }
                    if (traits.rustRaw && c == '"') {
                        Size cursor = i + 1;
                        Size hashes = 0;
                        while (cursor < size && text[cursor] == '#') {
                            ++hashes;
                            ++cursor;
                        }
                        if (hashes == level_) {
                            kind_ = LineConstruct::Normal;
                            i = cursor;
                            continue;
                        }
                        ++i;
                        continue;
                    }
                    if (traits.cppRaw && c == ')') {
                        const std::string closing = ")" + rawDelimiter_ + "\"";
                        if (i + closing.size() <= size && text.compare(i, closing.size(), closing) == 0) {
                            kind_ = LineConstruct::Normal;
                            i += closing.size();
                            continue;
                        }
                        ++i;
                        continue;
                    }
                    ++i;
                    continue;
                }
                case LineConstruct::Heredoc: {
                    const Size eol = text.find('\n', i);
                    const Size end = eol == std::string_view::npos ? size : eol;
                    std::string_view body = text.substr(i, end - i);
                    while (!body.empty() && (body.front() == ' ' || body.front() == '\t')) body.remove_prefix(1);
                    while (!body.empty() && (body.back() == ' ' || body.back() == '\t' || body.back() == '\r')) {
                        body.remove_suffix(1);
                    }
                    if (body == heredocDelimiter_) {
                        heredocDelimiter_.clear();
                        kind_ = LineConstruct::Normal;
                        i = end;
                        continue;
                    }
                    i = end == size ? size : end + 1;
                    if (i > scannedBytes_ && end < size) {
                        ++line_;
                        states_.push_back(encodeLineState(kind_, quote_, level_));
                        regionStarts_.push_back(regionStartLine_);
                    }
                    continue;
                }
                case LineConstruct::Normal:
                    break;
            }
            // ---- normal code: detect multi-line construct openers ----------
            const char next = i + 1 < size ? text[i + 1] : '\0';
            if (traits.blockComment && c == '/' && next == '*') {
                kind_ = LineConstruct::BlockComment;
                regionStartLine_ = line_;
                i += 2;
                continue;
            }
            if (traits.luaComments && c == '-' && next == '-') {
                if (traits.luaLongBrackets && i + 2 < size && text[i + 2] == '[') {
                    Size cursor = i + 3;
                    Size equals = 0;
                    while (cursor < size && text[cursor] == '=') {
                        ++equals;
                        ++cursor;
                    }
                    if (cursor < size && text[cursor] == '[') {
                        kind_ = LineConstruct::LuaLongComment;
                        level_ = static_cast<std::uint8_t>(std::min<Size>(equals, 32));
                        regionStartLine_ = line_;
                        i = cursor + 1;
                        continue;
                    }
                }
                const Size eol = text.find('\n', i);
                i = eol == std::string_view::npos ? size : eol;
                continue;
            }
            if (traits.luaLongBrackets && c == '[' && (next == '[' || next == '=')) {
                Size cursor = i + 1;
                Size equals = 0;
                while (cursor < size && text[cursor] == '=') {
                    ++equals;
                    ++cursor;
                }
                if (cursor < size && text[cursor] == '[') {
                    kind_ = LineConstruct::LuaLongString;
                    level_ = static_cast<std::uint8_t>(std::min<Size>(equals, 32));
                    regionStartLine_ = line_;
                    i = cursor + 1;
                    continue;
                }
            }
            if (traits.slashLine && c == '/' && next == '/') {
                const Size eol = text.find('\n', i);
                i = eol == std::string_view::npos ? size : eol;
                continue;
            }
            if (traits.hashLine && c == '#') {
                const Size eol = text.find('\n', i);
                i = eol == std::string_view::npos ? size : eol;
                continue;
            }
            if (traits.csharpStrings) {
                const bool atVerbatim = (c == '@' && next == '"') ||
                                        (c == '@' && next == '$' && i + 2 < size && text[i + 2] == '"') ||
                                        (c == '$' && next == '@' && i + 2 < size && text[i + 2] == '"');
                if (atVerbatim) {
                    kind_ = LineConstruct::VerbatimString;
                    quote_ = '"';
                    regionStartLine_ = line_;
                    i += (c == '@' && next == '"') ? 2 : 3;
                    continue;
                }
                if (c == '$' && i + 3 < size && text[i + 1] == '"' && text[i + 2] == '"' &&
                    text[i + 3] == '"') {
                    kind_ = LineConstruct::TripleString;
                    quote_ = '"';
                    regionStartLine_ = line_;
                    i += 4;
                    continue;
                }
            }
            if ((traits.tripleStrings || traits.csharpStrings) && (c == '"' || c == '\'') &&
                i + 2 < size && text[i + 1] == c && text[i + 2] == c) {
                kind_ = LineConstruct::TripleString;
                quote_ = c;
                regionStartLine_ = line_;
                i += 3;
                continue;
            }
            if (traits.jsTemplate && c == '`') {
                kind_ = LineConstruct::TemplateString;
                regionStartLine_ = line_;
                ++i;
                continue;
            }
            if (traits.goRaw && c == '`') {
                kind_ = LineConstruct::RawString;
                regionStartLine_ = line_;
                ++i;
                continue;
            }
            if (traits.rustRaw && c == 'r' && (i == 0 || !isIdentChar(text[i - 1]))) {
                Size cursor = i + 1;
                Size hashes = 0;
                while (cursor < size && text[cursor] == '#') {
                    ++hashes;
                    ++cursor;
                }
                if (cursor < size && text[cursor] == '"') {
                    kind_ = LineConstruct::RawString;
                    level_ = static_cast<std::uint8_t>(std::min<Size>(hashes, 32));
                    regionStartLine_ = line_;
                    i = cursor + 1;
                    continue;
                }
            }
            if (traits.cppRaw && c == 'R' && next == '"' && (i == 0 || !isIdentChar(text[i - 1]))) {
                const Size open = text.find('(', i + 2);
                if (open != std::string_view::npos && open - (i + 2) <= 16) {
                    rawDelimiter_ = std::string(text.substr(i + 2, open - i - 2));
                    kind_ = LineConstruct::RawString;
                    regionStartLine_ = line_;
                    i = open + 1;
                    continue;
                }
            }
            if (traits.shellHeredoc && c == '<' && next == '<') {
                Size cursor = i + 2;
                if (cursor < size && text[cursor] == '-') ++cursor;
                while (cursor < size && (text[cursor] == ' ' || text[cursor] == '\t')) ++cursor;
                std::string delimiter;
                if (cursor < size && (text[cursor] == '\'' || text[cursor] == '"')) {
                    const char quote = text[cursor];
                    ++cursor;
                    const Size start = cursor;
                    while (cursor < size && text[cursor] != quote && text[cursor] != '\n') ++cursor;
                    delimiter = std::string(text.substr(start, cursor - start));
                } else {
                    const Size start = cursor;
                    while (cursor < size && (isIdentChar(text[cursor]) || text[cursor] == '-')) ++cursor;
                    delimiter = std::string(text.substr(start, cursor - start));
                }
                if (!delimiter.empty()) {
                    heredocDelimiter_ = delimiter;
                    kind_ = LineConstruct::Heredoc;
                    regionStartLine_ = line_;
                    const Size eol = text.find('\n', i);
                    i = eol == std::string_view::npos ? size : eol;
                    continue;
                }
            }
            if (c == '"' || c == '\'') {
                // Single-line literal: skip to the closing quote or end of line.
                const char quote = c;
                // TOML literal `'...'` has no backslash escapes (TOML-R9-01).
                const bool literalQuote = language == LanguageId::Toml && quote == '\'';
                ++i;
                while (i < size && text[i] != '\n') {
                    if (!literalQuote && text[i] == '\\' && i + 1 < size) {
                        i += 2;
                        continue;
                    }
                    if (text[i] == quote) {
                        ++i;
                        break;
                    }
                    ++i;
                }
                continue;
            }
            ++i;
        }
        scannedBytes_ = i;
        if (i >= size) finished_ = true;
    }

    bool has(Size row) const { return row < states_.size(); }

    Info at(Size row) const {
        if (row >= states_.size()) return Info{};
        return Info{lineStateKind(states_[row]),
                    row < regionStarts_.size() ? regionStarts_[row] : 0};
    }

private:
    std::vector<std::uint64_t> states_;
    std::vector<std::uint32_t> regionStarts_;
    Size scannedBytes_ = 0;
    std::uint32_t line_ = 0;
    LineConstruct kind_ = LineConstruct::Normal;
    char quote_ = '\0';
    std::uint8_t level_ = 0;
    std::uint32_t regionStartLine_ = 0;
    std::string heredocDelimiter_;
    std::string rawDelimiter_;
    bool finished_ = false;
};

std::optional<BracketMatch> findBracketMatch(std::string_view text, Size byteOffset, LanguageId language) {    if (text.empty()) return std::nullopt;
    Size candidate = text.size();
    if (byteOffset < text.size() && isBracketChar(text[byteOffset])) {
        candidate = byteOffset;
    } else if (byteOffset > 0 && byteOffset - 1 < text.size() && isBracketChar(text[byteOffset - 1])) {
        candidate = byteOffset - 1;
    }
    if (candidate >= text.size()) return std::nullopt;
    const char target = text[candidate];
    const BracketScanner scanner{text, language};
    if (!isBracketChar(target)) return std::nullopt;

    if (matchingCloser(target) != '\0') {
        std::size_t depth = 0;
        std::size_t i = candidate;
        while (i < text.size()) {
            if (scanner.skipLineComment(text[i], i)) continue;
            if (scanner.skipBlockComment(i)) continue;
            if (scanner.skipString(i)) continue;
            const char c = text[i];
            if (c == target) {
                ++depth;
            } else if (isCloserOf(c, target)) {
                if (--depth == 0) return BracketMatch{candidate, i};
            }
            ++i;
        }
        return std::nullopt;
    }
    std::vector<Size> stack;
    std::size_t i = 0;
    while (i < text.size()) {
        if (scanner.skipLineComment(text[i], i)) continue;
        if (scanner.skipBlockComment(i)) continue;
        if (scanner.skipString(i)) continue;
        const char c = text[i];
        if (matchingCloser(c) != '\0') {
            stack.push_back(i);
        } else if (isBracketChar(c)) {
            if (!stack.empty() && isCloserOf(c, text[stack.back()])) {
                const Size open = stack.back();
                stack.pop_back();
                if (i == candidate) return BracketMatch{open, candidate};
            }
        }
        ++i;
    }
    return std::nullopt;
}

std::vector<std::pair<Size, Size>> viewportBracketPairs(std::string_view slice, Size sliceStart,
                                                        LanguageId language) {
    std::vector<std::pair<Size, Size>> pairs;
    if (slice.empty()) return pairs;
    const BracketScanner scanner{slice, language};
    std::vector<Size> stack;
    std::size_t i = 0;
    while (i < slice.size()) {
        if (scanner.skipLineComment(slice[i], i)) continue;
        if (scanner.skipBlockComment(i)) continue;
        if (scanner.skipString(i)) continue;
        const char c = slice[i];
        if (matchingCloser(c) != '\0') {
            stack.push_back(i);
        } else if (isBracketChar(c)) {
            if (!stack.empty() && isCloserOf(c, slice[stack.back()])) {
                pairs.emplace_back(sliceStart + stack.back(), sliceStart + i);
                stack.pop_back();
            }
        }
        ++i;
    }
    std::sort(pairs.begin(), pairs.end());
    return pairs;
}

std::string analyzeErrorText(std::string_view errorText) {
    std::size_t openCount = 0;
    std::size_t closeCount = 0;
    std::size_t quoteCount = 0;
    for (const char c : errorText) {
        if (c == '(' || c == '[' || c == '{') ++openCount;
        if (c == ')' || c == ']' || c == '}') ++closeCount;
        if (c == '"') ++quoteCount;
    }
    if (openCount > closeCount) return "括号未闭合";
    if ((quoteCount % 2) != 0) return "引号未闭合";
    return "语法错误";
}

std::string missingMessage(std::string_view type) {
    if (type == ";") return "缺少 ';'";
    if (type == "}") return "括号未闭合：缺少 '}'";
    if (type == ")") return "括号未闭合：缺少 ')'";
    if (type == "]") return "括号未闭合：缺少 ']'";
    if (type.empty()) return "语法错误：缺少记号";
    return "缺少 '" + std::string(type) + "'";
}

std::string missingCode(std::string_view type) {
    if (type == ";") return "missing-semicolon";
    if (type == "}" || type == ")" || type == "]") return "unclosed-bracket";
    if (type == "end" || type == "then" || type == "do" || type == "until") return "missing-keyword";
    return "missing-token";
}

std::string_view trimmedLineRight(std::string_view line) {
    while (!line.empty() && (line.back() == ' ' || line.back() == '\t' || line.back() == '\r')) {
        line.remove_suffix(1);
    }
    return line;
}

// Returns the byte offset of the start of row `row` inside `text`.
std::size_t lineStartOffset(std::string_view text, std::size_t row) {
    std::size_t offset = 0;
    std::size_t current = 0;
    while (current < row) {
        const std::size_t eol = text.find('\n', offset);
        if (eol == std::string_view::npos) return text.size();
        offset = eol + 1;
        ++current;
    }
    return offset;
}

std::string_view lineViewAt(std::string_view text, std::size_t row) {
    const std::size_t start = lineStartOffset(text, row);
    if (start >= text.size()) return {};
    const std::size_t eol = text.find('\n', start);
    const std::size_t end = eol == std::string_view::npos ? text.size() : eol;
    return text.substr(start, end - start);
}

bool lineLooksLikeMissingSemicolon(std::string_view line) {
    const std::string_view trimmed = trimmedLineRight(line);
    if (trimmed.empty()) return false;
    const char last = trimmed.back();
    if (last == ';' || last == '{' || last == '}' || last == ':' || last == ',' || last == '\\' ||
        last == '+' || last == '-' || last == '*' || last == '/' || last == '%' || last == '=' ||
        last == '&' || last == '|' || last == '<' || last == '>' || last == '(') {
        return false;
    }
    return true;
}

// Counts Lua block openers/closers with a cheap token scan (strings/comments
// skipped) to turn a generic parser error into a precise "missing end".
int luaBlockBalance(std::string_view text) {
    int balance = 0;
    std::size_t i = 0;
    bool inLongString = false;
    while (i < text.size()) {
        const char c = text[i];
        if (inLongString) {
            if (c == ']' && i + 1 < text.size() && text[i + 1] == ']') {
                inLongString = false;
                i += 2;
            } else {
                ++i;
            }
            continue;
        }
        if (c == '-' && i + 1 < text.size() && text[i + 1] == '-') {
            const std::size_t eol = text.find('\n', i);
            i = eol == std::string_view::npos ? text.size() : eol;
            continue;
        }
        if (c == '"' || c == '\'') {
            const char quote = c;
            ++i;
            while (i < text.size() && text[i] != quote) {
                if (text[i] == '\\') ++i;
                ++i;
            }
            ++i;
            continue;
        }
        if (c == '[' && i + 1 < text.size() && text[i + 1] == '[') {
            inLongString = true;
            i += 2;
            continue;
        }
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_') {
            const std::size_t start = i;
            while (i < text.size()) {
                const char w = text[i];
                if ((w >= 'a' && w <= 'z') || (w >= 'A' && w <= 'Z') || (w >= '0' && w <= '9') || w == '_') {
                    ++i;
                } else {
                    break;
                }
            }
            const std::string_view word = text.substr(start, i - start);
            if (word == "function" || word == "if" || word == "for" || word == "while" || word == "repeat" ||
                word == "do") {
                ++balance;
            } else if (word == "end" || word == "until") {
                --balance;
            }
            continue;
        }
        ++i;
    }
    return balance;
}

// Cheap lexical nesting probe used to decide whether the (O(nodes)) AST depth
// guard is worth running. Genuine bracket bombs reach deep nesting lexically;
// ordinary source files stay far below the threshold and skip the full walk.
int maxBracketNestingDepth(std::string_view text) {
    int depth = 0;
    int maxDepth = 0;
    bool inLineComment = false;
    bool inBlockComment = false;
    bool inString = false;
    char quote = '\0';
    for (std::size_t i = 0; i < text.size(); ++i) {
        const char c = text[i];
        if (inLineComment) {
            if (c == '\n') inLineComment = false;
            continue;
        }
        if (inBlockComment) {
            if (c == '*' && i + 1 < text.size() && text[i + 1] == '/') {
                inBlockComment = false;
                ++i;
            }
            continue;
        }
        if (inString) {
            if (c == '\\' && i + 1 < text.size()) {
                ++i;
            } else if (c == quote) {
                inString = false;
            }
            continue;
        }
        if (c == '/' && i + 1 < text.size()) {
            if (text[i + 1] == '/') {
                inLineComment = true;
                ++i;
                continue;
            }
            if (text[i + 1] == '*') {
                inBlockComment = true;
                ++i;
                continue;
            }
        }
        if (c == '"' || c == '\'') {
            inString = true;
            quote = c;
            continue;
        }
        if (c == '(' || c == '[' || c == '{') {
            ++depth;
            if (depth > maxDepth) maxDepth = depth;
        } else if ((c == ')' || c == ']' || c == '}') && depth > 0) {
            --depth;
        }
    }
    return maxDepth;
}

// Generic brace-block folds for rule-only languages whose lexical scanner has no
// class/function detection (currently CSS: `.selector { ... }`).
std::vector<FoldRegion> braceBlockFolds(std::string_view text) {
    std::vector<FoldRegion> folds;
    Size depth = 0;
    bool haveStart = false;
    Size start = 0;
    Size lineIndex = 0;
    Size offset = 0;
    const Size size = text.size();
    while (offset <= size && offset <= kMaxLazyStructureBytes) {
        const Size eol = text.find('\n', offset);
        const Size end = eol == std::string_view::npos ? size : eol;
        std::string_view line = text.substr(offset, end - offset);
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        for (Size i = 0; i < line.size(); ++i) {
            const char c = line[i];
            if (c == '/' && i + 1 < line.size() && (line[i + 1] == '/' || line[i + 1] == '*')) break;
            if (c == '{') {
                if (depth == 0) {
                    haveStart = true;
                    start = lineIndex;
                }
                ++depth;
            } else if (c == '}') {
                if (depth == 0) continue;
                --depth;
                if (depth == 0 && haveStart) {
                    if (lineIndex > start) folds.push_back(FoldRegion{start, lineIndex});
                    haveStart = false;
                }
            }
        }
        ++lineIndex;
        if (eol == std::string_view::npos) break;
        offset = eol + 1;
    }
    std::sort(folds.begin(), folds.end(), [](const FoldRegion& a, const FoldRegion& b) {
        if (a.startLine != b.startLine) return a.startLine < b.startLine;
        return a.endLine < b.endLine;
    });
    return folds;
}

// HTML/XML: fold an element from its line to the line of its matching close tag.
// Only tags that start a line are considered (the common block-level layout);
// comments/declarations are ignored and unbalanced tags simply produce no fold.
std::vector<FoldRegion> markupTagFolds(std::string_view text) {
    struct OpenTag {
        std::string name;
        Size line = 0;
    };
    std::vector<FoldRegion> folds;
    std::vector<OpenTag> stack;
    Size lineIndex = 0;
    Size offset = 0;
    const Size size = text.size();
    while (offset <= size && offset <= kMaxLazyStructureBytes) {
        const Size eol = text.find('\n', offset);
        const Size end = eol == std::string_view::npos ? size : eol;
        std::string_view line = text.substr(offset, end - offset);
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        Size first = 0;
        while (first < line.size() && (line[first] == ' ' || line[first] == '\t')) ++first;
        const std::string_view trimmed = line.substr(first);
        if (trimmed.size() >= 2 && trimmed.front() == '<' && trimmed[1] != '!' && trimmed[1] != '?') {
            std::size_t cursor = 1;
            const bool closing = trimmed[cursor] == '/';
            if (closing) ++cursor;
            const std::size_t nameStart = cursor;
            while (cursor < trimmed.size() &&
                   ((trimmed[cursor] >= 'A' && trimmed[cursor] <= 'Z') ||
                    (trimmed[cursor] >= 'a' && trimmed[cursor] <= 'z') ||
                    (trimmed[cursor] >= '0' && trimmed[cursor] <= '9') || trimmed[cursor] == '_' ||
                    trimmed[cursor] == '-' || trimmed[cursor] == ':' || trimmed[cursor] == '.')) {
                ++cursor;
            }
            if (cursor > nameStart) {
                const std::string name(trimmed.substr(nameStart, cursor - nameStart));
                const Size closeBracket = trimmed.find('>', cursor);
                if (closing) {
                    for (Size i = stack.size(); i > 0; --i) {
                        if (stack[i - 1].name != name) continue;
                        const Size start = stack[i - 1].line;
                        if (lineIndex > start) folds.push_back(FoldRegion{start, lineIndex});
                        stack.resize(i - 1);
                        break;
                    }
                } else {
                    const bool selfClosing =
                        closeBracket != std::string_view::npos && closeBracket > 0 &&
                        trimmed[closeBracket - 1] == '/';
                    if (!selfClosing) stack.push_back(OpenTag{name, lineIndex});
                }
            }
        }
        ++lineIndex;
        if (eol == std::string_view::npos) break;
        offset = eol + 1;
    }
    std::sort(folds.begin(), folds.end(), [](const FoldRegion& a, const FoldRegion& b) {
        if (a.startLine != b.startLine) return a.startLine < b.startLine;
        return a.endLine < b.endLine;
    });
    return folds;
}

// Dockerfile: each `FROM ...` starts a build stage that folds to the line before
// the next stage.
std::vector<FoldRegion> dockerfileStageFolds(std::string_view text) {
    std::vector<FoldRegion> folds;
    std::vector<Size> stages;
    Size lineIndex = 0;
    Size offset = 0;
    const Size size = text.size();
    while (offset <= size && offset <= kMaxLazyStructureBytes) {
        const Size eol = text.find('\n', offset);
        const Size end = eol == std::string_view::npos ? size : eol;
        std::string_view line = text.substr(offset, end - offset);
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        Size first = 0;
        while (first < line.size() && (line[first] == ' ' || line[first] == '\t')) ++first;
        const std::string_view trimmed = line.substr(first);
        const auto matchesKeyword = [&](std::string_view keyword) {
            return trimmed.size() >= keyword.size() &&
                   equalsIgnoreCaseAscii(trimmed.substr(0, keyword.size()), keyword) &&
                   (trimmed.size() == keyword.size() || trimmed[keyword.size()] == ' ' ||
                    trimmed[keyword.size()] == '\t');
        };
        if (matchesKeyword("FROM")) stages.push_back(lineIndex);
        ++lineIndex;
        if (eol == std::string_view::npos) break;
        offset = eol + 1;
    }
    for (Size i = 0; i < stages.size(); ++i) {
        const Size start = stages[i];
        const Size end = i + 1 < stages.size() ? stages[i + 1] - 1 : (lineIndex > 0 ? lineIndex - 1 : 0);
        if (end > start) folds.push_back(FoldRegion{start, end});
    }
    return folds;
}

// SQL: fold `BEGIN ... END` blocks (PL/SQL, T-SQL, SQLite triggers).
std::vector<FoldRegion> sqlBlockFolds(std::string_view text) {
    std::vector<FoldRegion> folds;
    std::vector<Size> begins;
    Size lineIndex = 0;
    Size offset = 0;
    const Size size = text.size();
    while (offset <= size && offset <= kMaxLazyStructureBytes) {
        const Size eol = text.find('\n', offset);
        const Size end = eol == std::string_view::npos ? size : eol;
        std::string_view line = text.substr(offset, end - offset);
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        Size first = 0;
        while (first < line.size() && (line[first] == ' ' || line[first] == '\t')) ++first;
        const std::string_view trimmed = line.substr(first);
        const auto startsWithWord = [&](std::string_view word) {
            return trimmed.size() >= word.size() &&
                   equalsIgnoreCaseAscii(trimmed.substr(0, word.size()), word) &&
                   (trimmed.size() == word.size() || trimmed[word.size()] == ' ' ||
                    trimmed[word.size()] == '\t' || trimmed[word.size()] == ';');
        };
        if (startsWithWord("BEGIN")) {
            begins.push_back(lineIndex);
        } else if (startsWithWord("END") && !begins.empty()) {
            const Size start = begins.back();
            begins.pop_back();
            if (lineIndex > start) folds.push_back(FoldRegion{start, lineIndex});
        }
        ++lineIndex;
        if (eol == std::string_view::npos) break;
        offset = eol + 1;
    }
    std::sort(folds.begin(), folds.end(), [](const FoldRegion& a, const FoldRegion& b) {
        if (a.startLine != b.startLine) return a.startLine < b.startLine;
        return a.endLine < b.endLine;
    });
    return folds;
}

// Supplemental section folds for rule-only configuration languages whose lexical
// structure scanner has no brace/indent blocks (T2.1 / BR-60): an INI section or
// a Makefile target folds up to the line before the next section/target.
std::vector<FoldRegion> sectionFolds(std::string_view text, LanguageId language) {
    switch (language) {
        case LanguageId::Css:
            return braceBlockFolds(text);
        case LanguageId::Html:
        case LanguageId::Xml:
            return markupTagFolds(text);
        case LanguageId::Dockerfile:
            return dockerfileStageFolds(text);
        case LanguageId::Sql:
            return sqlBlockFolds(text);
        default:
            break;
    }
    std::vector<FoldRegion> folds;
    if (language != LanguageId::Ini && language != LanguageId::Makefile) return folds;
    std::vector<Size> headers;
    Size lineCount = 0;
    Size offset = 0;
    const Size size = text.size();
    while (offset <= size && offset <= kMaxLazyStructureBytes) {
        const Size eol = text.find('\n', offset);
        const Size end = eol == std::string_view::npos ? size : eol;
        std::string_view line = text.substr(offset, end - offset);
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        Size first = 0;
        while (first < line.size() && (line[first] == ' ' || line[first] == '\t')) ++first;
        const std::string_view trimmed = line.substr(first);
        bool header = false;
        if (language == LanguageId::Ini) {
            header = trimmed.size() >= 3 && trimmed.front() == '[' && trimmed.back() == ']';
        } else if (!line.empty() && line.front() != '\t' && !trimmed.empty() && trimmed.front() != '#') {
            const Size colon = trimmed.find(':');
            if (colon != std::string_view::npos && colon > 0) {
                header = true;
                for (Size i = 0; i < colon; ++i) {
                    const char c = trimmed[i];
                    if (c == '=' || c == '/' || c == ' ' || c == '\t' || c == '"' || c == '\'' ||
                        c == ';') {
                        header = false;
                        break;
                    }
                }
            }
        }
        if (header) headers.push_back(lineCount);
        ++lineCount;
        if (eol == std::string_view::npos) break;
        offset = eol + 1;
    }
    for (Size i = 0; i < headers.size(); ++i) {
        const Size start = headers[i];
        const Size end = i + 1 < headers.size() ? headers[i + 1] - 1 : (lineCount > 0 ? lineCount - 1 : 0);
        if (end > start) folds.push_back(FoldRegion{start, end});
    }
    std::sort(folds.begin(), folds.end(), [](const FoldRegion& a, const FoldRegion& b) {
        if (a.startLine != b.startLine) return a.startLine < b.startLine;
        return a.endLine < b.endLine;
    });
    return folds;
}

}  // namespace

struct DocumentAnalyzer::Impl {
    std::shared_ptr<DiagnosticBus> bus;
    AnalyzerOptions options;
    std::shared_ptr<TextDocument> document;

    LanguageId language = LanguageId::PlainText;
    bool languageExplicit = false;

    TsEngine engine;
    TsTree tree;
    std::shared_ptr<const std::string> shadowText;  // text the parse tree was built from
    std::uint64_t shadowRevision = 0;
    std::vector<DocumentChange> pendingChanges;
    bool fullReload = true;
    // Progressive first analysis frame: a viewport-sized tree was parsed and
    // the full-document parse is deferred to the next analyze() call.
    bool fullParsePending = false;

    std::shared_ptr<const std::string> lastText;  // text of the last completed analysis
    std::uint64_t lastAnalyzedRevision = 0;
    bool hasResult = false;
    Size lastFirstLine = 0;
    Size lastLastLine = 0;

    AnalysisResult result;
    BreadcrumbTracker tracker;
    bool trackerValid = false;
    // Lazy query caches: the first analysis frame only builds what the viewport
    // needs; outline/breadcrumbs may still be materialised on first query.
    bool scopesBuilt = false;
    bool foldsBuilt = false;

    // T2.1 (HL-R8-01 / BR-60): folds are published through AnalysisResult::folds
    // right after the analysis completes - the viewport reads the result
    // directly for the gutter arrows and never issues a lazy query. The cache
    // survives incremental edits by a cheap line shift so typing never pays a
    // full-document tree-sitter fold rebuild.
    std::vector<FoldRegion> foldCache;
    bool eagerFoldsPending = false;
    // Line delta / dirty window of the last incremental parse, used to shift the
    // cached fold regions.
    bool foldShiftValid = false;
    Size foldShiftStartLine = 0;
    Size foldShiftOldEndLine = 0;
    std::int32_t foldShiftDelta = 0;

    // T1.4: 64-bit lexical line-state cache. It lets the viewport slice start at
    // the line where the currently open multi-line comment/string began, so
    // scrolling through a 500-line block keeps its colour.
    LineStateTracker lineStates;
    std::uint64_t lineStateRevision = 0;
    bool lineStateRevisionValid = false;

    // T1.5: non-tree-sitter folds/outline/breadcrumbs are built eagerly for
    // documents small enough to stay inside the frame budget instead of only on
    // the first UI query (P1 grammars used to leave these empty).
    std::uint64_t lexicalStructureRevision = 0;
    bool lexicalStructureValid = false;

    bool degraded = false;
    std::string degradationReason;
    bool nestingChecked = false;
    bool lineLengthsChecked = false;

    Size viewportFirst = 0;
    Size viewportLast = 0;
    bool viewportSet = false;

    Size resolveViewportFirst(Size lineCount) const {
        if (lineCount == 0) return 0;
        return viewportSet ? std::min(viewportFirst, lineCount - 1) : 0;
    }

    Size resolveViewportLast(Size lineCount) const {
        if (lineCount == 0) return 0;
        if (viewportSet) return std::min(viewportLast, lineCount - 1);
        return std::min(lineCount - 1, kDefaultViewportLines);
    }

    void resetAnalysis() {
        tree.reset();
        shadowText.reset();
        shadowRevision = 0;
        pendingChanges.clear();
        lastText.reset();
        hasResult = false;
        trackerValid = false;
        scopesBuilt = false;
        foldsBuilt = false;
        tracker.reset();
        degraded = false;
        degradationReason.clear();
        nestingChecked = false;
        lineLengthsChecked = false;
        fullReload = true;
        fullParsePending = false;
        lastAnalyzedRevision = 0;
        lineStates.reset();
        lineStateRevision = 0;
        lineStateRevisionValid = false;
        lexicalStructureRevision = 0;
        lexicalStructureValid = false;
        foldCache.clear();
        eagerFoldsPending = false;
        foldShiftValid = false;
    }

    void detectLanguage() {
        if (languageExplicit || !document) return;
        const LanguageId documentLanguage = document->language();
        if (documentLanguage != LanguageId::PlainText) {
            language = documentLanguage;
            return;
        }
        LanguageId detected = LanguageRegistry::fromPath(path::PathToUtf8(document->path()));
        if (detected == LanguageId::PlainText) {
            // T2.2 (HL-R8-02 / BR-61): extension-less documents are sniffed from
            // their first 4 KB (shebang / XML / HTML / INI / Dockerfile / real
            // Makefile rules). The snapshot is cached per revision, so this stays
            // cheap even when analyze() runs on every paint.
            constexpr Size kSniffBytes = 4 * 1024;
            const std::shared_ptr<const std::string> snapshot = document->snapshot();
            if (snapshot && !snapshot->empty()) {
                const std::string_view prefix(snapshot->data(),
                                              std::min<Size>(snapshot->size(), kSniffBytes));
                detected = LanguageFromContent(prefix);
            }
        }
        language = detected;
    }

    // Prepares the tree-sitter parser/subtree pool with the document's first
    // chunk when the document is bound to the analyzer (opening a tab), so the
    // first analyze() frame does not pay tree-sitter's cold-start cost (AC-03).
    void warmEngine() {
        if (!document) return;
        const std::shared_ptr<const std::string> snapshot = document->snapshot();
        if (!snapshot) {
            engine.warmUp(language);
            return;
        }
        constexpr Size kWarmPrefixBytes = 192 * 1024;
        const Size prefixLength = std::min<Size>(snapshot->size(), kWarmPrefixBytes);
        if (prefixLength == 0) {
            engine.warmUp(language);
            return;
        }
        engine.warmUp(language, std::string_view(snapshot->data(), prefixLength));
    }

    bool isJsonLanguage() const { return language == LanguageId::Json || language == LanguageId::Jsonc; }

    bool buildViewportSlice(Size firstLine, Size lastLine, std::string& slice, Size& sliceStart) const {
        slice.clear();
        sliceStart = 0;
        if (!document) return false;
        const PieceTable& buffer = document->buffer();
        const Size lineCount = buffer.lineCount();
        if (lineCount == 0) return false;
        firstLine = std::min(firstLine, lineCount - 1);
        lastLine = std::min(lastLine, lineCount - 1);
        if (lastLine < firstLine) return false;
        const Size start = buffer.lineStart(firstLine);
        const Size end = buffer.lineRawEnd(lastLine);
        if (end <= start) return false;
        slice = buffer.textRange(start, end - start);
        sliceStart = start;
        return true;
    }

    void invalidateTracker() {
        trackerValid = false;
        scopesBuilt = false;
        foldsBuilt = false;
        lexicalStructureValid = false;
        tracker.reset();
        result.folds.clear();
        result.outline.clear();
        result.breadcrumbs.clear();
    }

    // Returns the earliest line whose lexical state differs from "plain code",
    // i.e. the opening line of the multi-line construct that contains
    // `firstLine`. `firstLine` itself when the viewport starts in normal code.
    Size lexicalResumeLine(std::string_view text, Size firstLine) {
        const std::uint64_t revision = document ? document->revision() : 0;
        if (!lineStateRevisionValid || lineStateRevision != revision) {
            lineStates.reset();
            lineStateRevision = revision;
            lineStateRevisionValid = true;
        }
        lineStates.ensureUpTo(text, language, firstLine);
        if (!lineStates.has(firstLine)) return firstLine;
        const LineStateTracker::Info info = lineStates.at(firstLine);
        if (info.kind == LineConstruct::Normal) return firstLine;
        constexpr Size kMaxResumeLookback = 5000;
        Size resume = info.regionStartLine;
        if (resume > firstLine) resume = firstLine;
        if (firstLine - resume > kMaxResumeLookback) resume = firstLine - kMaxResumeLookback;
        return resume;
    }

    // Eager folds/outline/breadcrumbs for languages whose tree-sitter grammar
    // does not provide scope queries (C#/Go/Python/JS/TS/Rust/YAML/TOML/...).
    void ensureLexicalStructure(std::string_view text) {
        const std::uint64_t revision = document ? document->revision() : 0;
        if (lexicalStructureValid && lexicalStructureRevision == revision) return;
        if (text.size() > kEagerStructureBytes) return;
        tracker.reset();
        tracker.buildLexical(text, language, /*includeFolds=*/true);
        trackerValid = true;
        scopesBuilt = true;
        foldsBuilt = true;
        lexicalStructureRevision = revision;
        lexicalStructureValid = true;
        result.folds = tracker.folds();
        result.outline = tracker.outline();
    }

    // Materialises the scope index (breadcrumbs/outline). JSON uses the O(n)
    // hand-written scanner which also produces folds/diagnostics cheaply.
    bool ensureScopes() {
        if (scopesBuilt) return trackerValid;
        if (!lastText) return false;
        if (isJsonLanguage()) {
            buildJsonTracker(*lastText);
            return true;
        }
        if (!tree.valid()) {
            // Non-Tree-sitter languages (C#/Rust/Go/JS/TS/Python/YAML/TOML):
            // lexical brace/indent/section fallback keeps breadcrumbs & outline.
            if (lastText->size() > kMaxLazyStructureBytes) return false;
            tracker.buildLexical(*lastText, language, /*includeFolds=*/false);
            trackerValid = true;
            scopesBuilt = true;
            return true;
        }
        tracker.build(engine, tree, *lastText, language, /*includeFolds=*/false);
        if (tracker.scopes().empty() && language != LanguageId::PlainText) {
            // P1 grammars are now compiled in but carry no scope query/name
            // mapping for every language, so a valid tree can still produce an
            // empty outline. Fall back to the lexical structure scanner
            // (C#/Go/Python/JS/TS/Rust/YAML/TOML, HL-R7-04).
            tracker.buildLexical(*lastText, language, /*includeFolds=*/false);
        }
        trackerValid = true;
        scopesBuilt = true;
        return true;
    }

    // JSON structure is cheap: build it eagerly during analysis so diagnostics
    // and folds are available from the first frame.
    void buildJsonTracker(std::string_view text) {
        tracker.reset();
        tracker.buildJson(text, language);
        trackerValid = true;
        scopesBuilt = true;
        foldsBuilt = true;
        result.folds = tracker.folds();
        result.outline = tracker.outline();
    }

    // Materialises the fold index on demand (fold gutter). Requires the scope
    // build first because BreadcrumbTracker owns a single state object.
    bool ensureFolds() {
        if (!options.enableFolds) return false;
        if (foldsBuilt) return trackerValid;
        if (!ensureScopes()) return false;
        if (isJsonLanguage()) return true;
        if (!tree.valid()) {
            if (!lastText) return false;
            if (lastText->size() > kMaxLazyStructureBytes) return false;
            tracker.buildLexical(*lastText, language, /*includeFolds=*/true);
            trackerValid = true;
            scopesBuilt = true;
            foldsBuilt = true;
            result.folds = tracker.folds();
            result.outline = tracker.outline();
            return true;
        }
        if (!lastText) return false;
        tracker.buildFolds(engine, tree, *lastText, language);
        if (tracker.folds().empty() && language != LanguageId::PlainText) {
            // Same fallback as ensureScopes(): a valid tree without a folds
            // query must not leave the line-number gutter without regions.
            tracker.buildLexical(*lastText, language, /*includeFolds=*/true);
        }
        foldsBuilt = true;
        result.folds = tracker.folds();
        return true;
    }

    // Publishes the freshly built fold index into the result and remembers it for
    // incremental line shifting (T2.1).
    void publishFolds() {
        result.folds = tracker.folds();
        foldCache = result.folds;
    }

    // Cheap line-drift compensation for the cached fold regions after an
    // incremental edit: regions above/below the dirty window are kept, those after
    // it are shifted by the edit's line delta and regions overlapping the edit are
    // dropped (the lazy query or next full rebuild restores them verbatim).
    std::vector<FoldRegion> shiftedFolds() const {
        std::vector<FoldRegion> shifted;
        shifted.reserve(foldCache.size());
        for (const FoldRegion& region : foldCache) {
            if (region.endLine < foldShiftStartLine) {
                shifted.push_back(region);
            } else if (region.startLine > foldShiftOldEndLine) {
                const std::int64_t start =
                    static_cast<std::int64_t>(region.startLine) + foldShiftDelta;
                const std::int64_t end = static_cast<std::int64_t>(region.endLine) + foldShiftDelta;
                if (start >= 0 && end >= start) {
                    shifted.push_back(FoldRegion{static_cast<Size>(start), static_cast<Size>(end)});
                }
            }
        }
        return shifted;
    }

    // Bracket-bomb guard: a cheap lexical probe skips the full AST depth walk    // for ordinary files (which would otherwise cost an O(nodes) traversal on
    // every first frame). The guard still runs for anything suspicious.
    bool exceedsNesting(const TsTree& candidate, std::string_view text) const {
        if (!candidate.valid()) return false;
        constexpr std::size_t kCheapProbeLimit = 2ull * 1024 * 1024;
        if (text.size() > kCheapProbeLimit) {
            return TsEngine::exceedsMaxDepth(candidate, static_cast<std::uint32_t>(limits::kMaxAstDepth));
        }
        if (maxBracketNestingDepth(text) < 64) return false;
        return TsEngine::exceedsMaxDepth(candidate, static_cast<std::uint32_t>(limits::kMaxAstDepth));
    }

    // Two-layer highlight pipeline (W3.2): the lexical state machine provides
    // full coverage (comments/strings/keywords the vendored queries may not
    // cover), then tree-sitter captures are painted on top of the viewport.
    // `lexSlice` may start ABOVE the viewport (`lexFirstLine`) so a multi-line
    // comment/string that opened off-screen keeps its colour (T1.4).
    std::vector<StyledSpan> treeSitterHighlights(std::string_view text, std::string_view lexSlice,
                                                 Size lexFirstLine, Size lexLineCount, Size firstLine,
                                                 Size lastLine, std::uint32_t startRow,
                                                 std::uint32_t endRow) const {
        std::vector<StyledSpan> base;
        if (!lexSlice.empty() && lexLineCount > 0) {
            std::vector<StyledSpan> lexical =
                HighlightMapper::lexicalHighlights(lexSlice, language, 0, lexLineCount - 1);
            base.reserve(lexical.size());
            for (StyledSpan span : lexical) {
                span.line += lexFirstLine;
                if (span.line < firstLine || span.line > lastLine) continue;
                base.push_back(span);
            }
        }
        std::vector<StyledSpan> treeSpans;
        const std::vector<TsCaptureSpan> captures =
            engine.captures(tree, text, language, TsQueryKind::Highlights, startRow, endRow);
        for (const TsCaptureSpan& capture : captures) {
            const StyleId style = HighlightMapper::styleForCapture(capture.capture);
            appendStyledSpan(treeSpans, text, capture, style, startRow, endRow);
        }
        if (base.empty() && treeSpans.empty()) return {};
        if (treeSpans.empty()) {
            std::sort(base.begin(), base.end(), [](const StyledSpan& a, const StyledSpan& b) {
                if (a.line != b.line) return a.line < b.line;
                return a.startColumn < b.startColumn;
            });
            return base;
        }
        // Merge: tree-sitter spans win; the lexical layer fills the gaps.
        std::vector<StyledSpan> merged = treeSpans;
        std::sort(merged.begin(), merged.end(), [](const StyledSpan& a, const StyledSpan& b) {
            if (a.line != b.line) return a.line < b.line;
            return a.startColumn < b.startColumn;
        });
        for (const StyledSpan& lexical : base) {
            // Subtract every tree-sitter interval of the same line from the
            // lexical span, emitting only the uncovered fragments.
            std::vector<std::pair<Size, Size>> covered;
            for (const StyledSpan& span : treeSpans) {
                if (span.line != lexical.line) continue;
                const Size start = std::max(span.startColumn, lexical.startColumn);
                const Size end = std::min(span.endColumn, lexical.endColumn);
                if (start < end) covered.emplace_back(start, end);
            }
            if (covered.empty()) {
                merged.push_back(lexical);
                continue;
            }
            std::sort(covered.begin(), covered.end());
            Size cursor = lexical.startColumn;
            for (const auto& interval : covered) {
                if (interval.first > cursor) {
                    merged.push_back(StyledSpan{lexical.line, cursor, interval.first, lexical.style});
                }
                cursor = std::max(cursor, interval.second);
            }
            if (cursor < lexical.endColumn) {
                merged.push_back(StyledSpan{lexical.line, cursor, lexical.endColumn, lexical.style});
            }
        }
        std::sort(merged.begin(), merged.end(), [](const StyledSpan& a, const StyledSpan& b) {
            if (a.line != b.line) return a.line < b.line;
            if (a.startColumn != b.startColumn) return a.startColumn < b.startColumn;
            return a.endColumn < b.endColumn;
        });
        return merged;
    }

    // Batch/cmd scripts: the grammar (and CMD itself) treats quote/paren
    // balance specially; report the two error classes that users hit in
    // practice even when the parser recovers (R2.4 / BR-09).
    void appendBatchLexicalDiagnostics(std::string_view text) {
        Size line = 0;
        Size column = 0;
        std::size_t quoteColumn = 0;
        bool inQuote = false;
        bool quoteEscaped = false;
        std::size_t quoteLine = 0;
        std::vector<std::pair<Size, Size>> parenStack;  // (line, column)
        for (std::size_t i = 0; i <= text.size(); ++i) {
            const char c = i < text.size() ? text[i] : '\n';
            if (c == '\r') continue;
            if (c == '\n') {
                if (inQuote && !quoteEscaped) {
                    Diagnostic diagnostic;
                    diagnostic.range = Range{Position{quoteLine, quoteColumn}, Position{quoteLine, quoteColumn + 1}};
                    diagnostic.severity = Severity::Error;
                    diagnostic.message = "未闭合的双引号";
                    diagnostic.source = "tree-sitter";
                    diagnostic.code = "unclosed-quote";
                    result.syntaxDiagnostics.push_back(std::move(diagnostic));
                    inQuote = false;
                }
                ++line;
                column = 0;
                continue;
            }
            if (inQuote) {
                if (quoteEscaped) {
                    quoteEscaped = false;
                } else if (c == '^') {
                    quoteEscaped = true;
                } else if (c == '"') {
                    inQuote = false;
                }
            } else if (c == '"') {
                inQuote = true;
                quoteEscaped = false;
                quoteLine = line;
                quoteColumn = column;
            } else if (c == '(') {
                parenStack.emplace_back(line, column);
            } else if (c == ')' && !parenStack.empty()) {
                parenStack.pop_back();
            } else if (c == ')') {
                Diagnostic diagnostic;
                diagnostic.range = Range{Position{line, column}, Position{line, column + 1}};
                diagnostic.severity = Severity::Error;
                diagnostic.message = "括号不匹配：多余的 ')'";
                diagnostic.source = "tree-sitter";
                diagnostic.code = "unbalanced-parenthesis";
                result.syntaxDiagnostics.push_back(std::move(diagnostic));
            }
            ++column;
        }
        for (const auto& open : parenStack) {
            if (result.syntaxDiagnostics.size() >= kMaxSyntaxDiagnostics) break;
            Diagnostic diagnostic;
            diagnostic.range = Range{Position{open.first, open.second}, Position{open.first, open.second + 1}};
            diagnostic.severity = Severity::Error;
            diagnostic.message = "未闭合的 '('";
            diagnostic.source = "tree-sitter";
            diagnostic.code = "unclosed-parenthesis";
            result.syntaxDiagnostics.push_back(std::move(diagnostic));
        }
    }

    void collectSyntaxDiagnostics(std::string_view text) {
        result.syntaxDiagnostics.clear();
        if (!options.enableSyntaxDiagnostics) return;
        if (isJsonLanguage()) {
            if (trackerValid) result.syntaxDiagnostics = tracker.jsonDiagnostics();
            return;
        }
        if (!tree.valid()) return;
        const int luaBalance = language == LanguageId::Lua ? luaBlockBalance(text) : 0;
        std::vector<TSNode> stack;
        stack.push_back(tree.root());
        std::size_t guard = 0;
        constexpr std::size_t kMaxVisited = 500000;
        while (!stack.empty() && result.syntaxDiagnostics.size() < kMaxSyntaxDiagnostics && guard < kMaxVisited) {
            ++guard;
            const TSNode node = stack.back();
            stack.pop_back();
            if (ts_node_is_null(node)) continue;
            if (ts_node_is_missing(node)) {
                const std::string_view type = ts_node_type(node);
                Diagnostic diagnostic;
                const TSPoint startPoint = ts_node_start_point(node);
                const TSPoint endPoint = ts_node_end_point(node);
                diagnostic.range = Range{Position{startPoint.row, startPoint.column},
                                         Position{endPoint.row, endPoint.column}};
                if (diagnostic.range.start == diagnostic.range.end) {
                    diagnostic.range.end.column = diagnostic.range.start.column + 1;
                }
                diagnostic.severity = Severity::Error;
                diagnostic.message = missingMessage(type);
                diagnostic.source = "tree-sitter";
                diagnostic.code = missingCode(type);
                if (language == LanguageId::Toml &&
                    diagnostic.message.find("';'") != std::string::npos) {
                    // TOML has no statement terminators: never surface the C
                    // "missing ';'" wording (TOML-R9-02 / RAC-63).
                    diagnostic.message = "语法错误：语句不完整";
                    diagnostic.code = "syntax-error";
                }
                result.syntaxDiagnostics.push_back(std::move(diagnostic));
                continue;
            }
            if (ts_node_is_error(node)) {
                Diagnostic diagnostic;
                const TSPoint startPoint = ts_node_start_point(node);
                const TSPoint endPoint = ts_node_end_point(node);
                diagnostic.range = Range{Position{startPoint.row, startPoint.column},
                                         Position{endPoint.row, endPoint.column}};
                diagnostic.message = analyzeErrorText(TsEngine::nodeText(node, text));
                bool specialized = false;
                if ((language == LanguageId::Cpp || language == LanguageId::C) && startPoint.row > 0) {
                    // A parser ERROR that starts a statement right after a line
                    // without a terminator is almost always a missing ';'.
                    const std::string_view previousLine = lineViewAt(text, startPoint.row - 1);
                    if (lineLooksLikeMissingSemicolon(previousLine)) {
                        const std::string_view trimmed = trimmedLineRight(previousLine);
                        diagnostic.range = Range{Position{startPoint.row - 1, trimmed.size()},
                                                 Position{startPoint.row - 1, trimmed.size() + 1}};
                        diagnostic.message = "缺少 ';'";
                        diagnostic.code = "missing-semicolon";
                        specialized = true;
                    }
                }
                if (!specialized && language == LanguageId::Lua && luaBalance > 0) {
                    std::size_t lastLine = 0;
                    Size lastColumn = 0;
                    for (const char c : text) {
                        if (c == '\n') {
                            ++lastLine;
                            lastColumn = 0;
                        } else {
                            ++lastColumn;
                        }
                    }
                    diagnostic.range = Range{Position{lastLine, lastColumn}, Position{lastLine, lastColumn + 1}};
                    diagnostic.message = "缺少 'end'";
                    diagnostic.code = "missing-keyword";
                    specialized = true;
                }
                if (!specialized) {
                    if (diagnostic.message == "语法错误") {
                        const bool statementLanguage =
                            language == LanguageId::C || language == LanguageId::Cpp ||
                            language == LanguageId::CSharp || language == LanguageId::Java ||
                            language == LanguageId::Rust || language == LanguageId::Go ||
                            language == LanguageId::JavaScript ||
                            language == LanguageId::TypeScript;
                        for (const char c : TsEngine::nodeText(node, text)) {
                            if (c == '\n' || c == '\r') break;
                            if (c == '=' || c == '+' || c == '-' || c == '*' || c == '/' || c == '%' ||
                                c == '<' || c == '>' || c == '&' || c == '|' || c == '!') {
                                // Only statement-terminated languages may hint at
                                // a missing semicolon (TOML RAC-63: `key = ` must
                                // not report a C-language ';' error).
                                diagnostic.message = statementLanguage
                                                         ? "语法错误：语句不完整或缺少 ';'"
                                                         : "语法错误：语句不完整";
                                break;
                            }
                        }
                    }
                    diagnostic.code = "syntax-error";
                }
                diagnostic.severity = Severity::Error;
                diagnostic.source = "tree-sitter";
                result.syntaxDiagnostics.push_back(std::move(diagnostic));
                continue;
            }
            if (ts_node_has_error(node)) {
                const std::uint32_t childCount = ts_node_child_count(node);
                for (std::uint32_t i = childCount; i > 0; --i) {
                    const TSNode child = ts_node_child(node, i - 1);
                    if (!ts_node_is_null(child)) {
                        stack.push_back(child);
                    }
                }
            }
        }
        if (language == LanguageId::Batch) appendBatchLexicalDiagnostics(text);
        result.syntaxDiagnostics = DiagnosticBus::deduplicate(result.syntaxDiagnostics);
    }

    void publish(std::string_view fileKey) {
        if (!bus) return;
        bus->replace("tree-sitter", fileKey, result.syntaxDiagnostics);
        bus->notify(fileKey);
    }

    // Fills the result using SyntaxRuleEngine / the local lexical highlighter.
    // `lexSlice` starts at `lexFirstLine`, which may be above the viewport so a
    // multi-line comment/string that opened off-screen keeps its colour (T1.4).
    void applyLexicalAnalysis(std::string_view text, std::string_view lexSlice, Size lexFirstLine,
                              Size lexLineCount, Size firstLine, Size lastLine) {
        result.treeSitterAvailable = TsEngine::grammarAvailable(language);
        result.degraded = degraded;
        result.degradationReason = degraded ? degradationReason : std::string();
        result.language = language;
        result.highlights.clear();
        bool highlighted = false;
        if (SyntaxRuleEngine::hasRules(language)) {
            const Size engineLineCount = lastLine >= firstLine ? lastLine - firstLine + 1 : 0;
            if (engineLineCount > 0) {
                result.highlights =
                    SyntaxRuleEngine::instance().highlight(text, language, firstLine, engineLineCount);
                highlighted = !result.highlights.empty();
            }
        }
        if (!highlighted && !lexSlice.empty() && lexLineCount > 0) {
            std::vector<StyledSpan> lexical =
                HighlightMapper::lexicalHighlights(lexSlice, language, 0, lexLineCount - 1);
            result.highlights.reserve(lexical.size());
            for (StyledSpan span : lexical) {
                span.line += lexFirstLine;
                if (span.line < firstLine || span.line > lastLine) continue;
                result.highlights.push_back(span);
            }
        }
        result.syntaxDiagnostics.clear();
        result.folds.clear();
        result.outline.clear();
        result.breadcrumbs.clear();
        if (!degraded && !isJsonLanguage()) {
            // T1.5: fill folds/outline/breadcrumbs for grammars without scope
            // queries (C#/Go/Python/JS/TS/Rust/YAML/TOML/...) instead of
            // returning an empty structure result.
            ensureLexicalStructure(text);
            if (lexicalStructureValid) {
                if (options.enableFolds) result.folds = tracker.folds();
                if (options.enableBreadcrumbs) {
                    result.outline = tracker.outline();
                    const Size caretOffset = document && document->lineCount() > 0
                                                 ? document->buffer().lineStart(
                                                       std::min(firstLine, document->lineCount() - 1))
                                                 : 0;
                    result.breadcrumbs = tracker.breadcrumbsAt(caretOffset, text);
                }
            }
        }
        // Rule-only section formats (INI sections / Makefile targets) have no
        // brace or indent blocks in the lexical scanner; derive section folds so
        // the gutter still offers folding (T2.1 / BR-60).
        if (options.enableFolds && result.folds.empty()) {
            result.folds = sectionFolds(text, language);
        }
        // Keep the eager fold cache in sync so the next incremental edit can line
        // shift it (T2.1 / BR-60).
        foldCache = result.folds;
    }

    void applyJsonStructure(std::string_view text, Size firstLine, Size lineCount) {
        tracker.reset();
        tracker.buildJson(text, language);
        trackerValid = true;
        scopesBuilt = true;
        foldsBuilt = true;
        result.folds = tracker.folds();
        result.outline = tracker.outline();
        result.syntaxDiagnostics = tracker.jsonDiagnostics();
        const Size lineOffset = document && lineCount > 0
                                    ? document->buffer().lineStart(std::min(firstLine, lineCount - 1))
                                    : 0;
        result.breadcrumbs = tracker.breadcrumbsAt(lineOffset, text);
        foldCache = result.folds;
    }
};

DocumentAnalyzer::DocumentAnalyzer(std::shared_ptr<DiagnosticBus> bus, AnalyzerOptions options)
    : impl_(std::make_unique<Impl>()) {
    impl_->bus = std::move(bus);
    impl_->options = options;
}

DocumentAnalyzer::~DocumentAnalyzer() = default;

void DocumentAnalyzer::setDocument(std::shared_ptr<TextDocument> document) {
    impl_->document = std::move(document);
    impl_->resetAnalysis();
    impl_->detectLanguage();
    impl_->warmEngine();
}

std::shared_ptr<TextDocument> DocumentAnalyzer::document() const { return impl_->document; }

void DocumentAnalyzer::setLanguage(LanguageId language) {
    if (impl_->language == language) {
        impl_->languageExplicit = true;
        return;
    }
    impl_->language = language;
    impl_->languageExplicit = true;
    impl_->resetAnalysis();
    impl_->warmEngine();
}

LanguageId DocumentAnalyzer::language() const { return impl_->language; }

bool DocumentAnalyzer::grammarAvailable() const { return TsEngine::grammarAvailable(impl_->language); }

void DocumentAnalyzer::setViewport(std::size_t firstVisibleLine, std::size_t lastVisibleLine) {
    impl_->viewportFirst = firstVisibleLine;
    impl_->viewportLast = lastVisibleLine;
    impl_->viewportSet = true;
}

void DocumentAnalyzer::notifyChange(const DocumentChange& change) {
    if (change.offset == 0 && change.removedLength == 0 && change.insertedLength == 0) return;
    if (change.insertedLength > limits::kLongLineBytes) impl_->lineLengthsChecked = false;
    impl_->pendingChanges.push_back(change);
    if (impl_->pendingChanges.size() > 64) {
        impl_->fullReload = true;
        impl_->pendingChanges.clear();
    }
}

void DocumentAnalyzer::notifyFullReload() { impl_->resetAnalysis(); }

const AnalysisResult& DocumentAnalyzer::analyze(bool force) {
    Impl& state = *impl_;
    if (!state.document) return state.result;
    TextDocument& doc = *state.document;
    state.detectLanguage();

    const Size lineCount = doc.lineCount();
    const Size firstLine = state.resolveViewportFirst(lineCount);
    const Size lastLine = state.resolveViewportLast(lineCount);
    const std::uint64_t revision = doc.revision();

    const bool sameRevision = state.hasResult && revision == state.lastAnalyzedRevision;
    const bool sameViewport = firstLine == state.lastFirstLine && lastLine == state.lastLastLine;
    if (!force && sameRevision && sameViewport && !state.fullParsePending && !state.eagerFoldsPending) {
        return state.result;
    }

    auto snapshot = doc.snapshot();
    if (!snapshot) {
        state.result = AnalysisResult{};
        return state.result;
    }
    const std::string_view text(*snapshot);
    state.result.revision = revision;
    state.result.language = state.language;
    bool publishNeeded = !state.hasResult;

    std::string slice;
    Size sliceStart = 0;
    const bool hasSlice = state.buildViewportSlice(firstLine, lastLine, slice, sliceStart);
    const Size sliceLineCount = lastLine >= firstLine ? lastLine - firstLine + 1 : 0;
    // T1.4 / HL-R7-03: if the viewport starts inside a multi-line comment or
    // string, extend the lexical slice back to the line that opened it so the
    // segment keeps its colour while scrolling.
    const Size lexFirstLine = state.lexicalResumeLine(text, firstLine);
    std::string lexSlice;
    Size lexSliceStart = 0;
    Size lexLineCount = sliceLineCount;
    bool hasLexSlice = hasSlice;
    if (lexFirstLine == firstLine) {
        lexSlice = slice;
        lexSliceStart = sliceStart;
    } else {
        hasLexSlice = state.buildViewportSlice(lexFirstLine, lastLine, lexSlice, lexSliceStart);
        lexLineCount = lastLine >= lexFirstLine ? lastLine - lexFirstLine + 1 : 0;
    }
    (void)lexSliceStart;

    const auto markDegraded = [&](std::string reason) {
        state.degraded = true;
        state.degradationReason = std::move(reason);
        state.tree.reset();
        state.shadowText.reset();
        state.fullReload = true;
    };
    const auto finishAnalysis = [&]() -> const AnalysisResult& {
        state.lastText = snapshot;
        state.lastAnalyzedRevision = revision;
        state.lastFirstLine = firstLine;
        state.lastLastLine = lastLine;
        state.hasResult = true;
        if (state.bus && publishNeeded) state.publish(doc.displayPath());
        return state.result;
    };
    const auto applyLexical = [&]() {
        state.result = AnalysisResult{};
        state.result.revision = revision;
        state.result.language = state.language;
        state.result.treeSitterAvailable = TsEngine::grammarAvailable(state.language);
        state.result.degraded = state.degraded;
        state.result.degradationReason = state.degraded ? state.degradationReason : std::string();
        state.applyLexicalAnalysis(text, hasLexSlice ? std::string_view(lexSlice) : std::string_view(),
                                   lexFirstLine, lexLineCount, firstLine, lastLine);
        if (hasSlice) {
            state.result.matchingBrackets = viewportBracketPairs(slice, sliceStart, state.language);
        }
        if (state.isJsonLanguage()) state.applyJsonStructure(text, firstLine, lineCount);
    };

    // ---- hard degradation checks (CON-07 / NFR-03 / SB-D03) ----------------
    if (!state.lineLengthsChecked) {
        state.lineLengthsChecked = true;
        if (text.size() > limits::kLargeFileBytes) {
            markDegraded("文件超过 20 MB，已切换纯文本/浅层词法模式");
        } else if (lineCount > limits::kLargeFileLines) {
            markDegraded("文件超过 50 万行，已切换纯文本/浅层词法模式");
        } else {
            Size maxLineLength = 0;
            Size current = 0;
            for (const char c : text) {
                if (c == '\n') {
                    maxLineLength = std::max(maxLineLength, current);
                    current = 0;
                } else {
                    ++current;
                }
            }
            maxLineLength = std::max(maxLineLength, current);
            if (maxLineLength > limits::kLongLineBytes) {
                markDegraded("存在超过 100 KB 的超长行，已禁用高精度语法着色");
            }
        }
    }

    const bool grammar = TsEngine::grammarAvailable(state.language);
    const bool lexicalOnly = state.degraded || !grammar || !state.options.enableTreeSitter ||
                             state.language == LanguageId::Jsonc || state.language == LanguageId::PlainText;
    if (lexicalOnly) {
        applyLexical();
        return finishAnalysis();
    }

    // ---- parse (full or incremental) --------------------------------------
    bool rebuild = false;
    bool incrementalRebuild = false;
    const bool revisionChanged = !state.shadowText || revision != state.shadowRevision;
    if (revisionChanged && state.tree.valid() && state.pendingChanges.empty()) {
        // Changed without a notifyChange() hint: force a clean full parse.
        state.fullReload = true;
        state.tree.reset();
    }

    const auto parseFull = [&](bool allowRetry, double budgetMs) {
        TsTree parsedTree = state.engine.parse(text, state.language, budgetMs, nullptr);
        if (!parsedTree.valid() && allowRetry) {
            // One retry with double the budget; the UI already showed the old
            // frame once (the header contract keeps the previous result).
            parsedTree = state.engine.parse(text, state.language, budgetMs * 2.0, nullptr);
        }
        return parsedTree;
    };

    // Progressive first frame (AC-03): for large documents the first analyze()
    // call parses only the viewport window so the frame stays well below 40 ms;
    // the next analyze() call (next paint, or the first edit) completes the full
    // document parse. Small documents are parsed fully right away.
    bool viewportOnlyParse = false;
    const bool deferredFullParse = state.fullParsePending;
    if (state.fullParsePending) {
        state.fullReload = true;
    } else if (!state.hasResult && !state.tree.valid() && state.pendingChanges.empty() &&
               text.size() > kProgressiveFirstFrameBytes) {
        viewportOnlyParse = true;
    }

    if (viewportOnlyParse) {
        const std::uint32_t progressivePadding = static_cast<std::uint32_t>(state.options.viewportPadding);
        const Size rangeFirst = firstLine > progressivePadding ? firstLine - progressivePadding : 0;
        const Size rangeLast =
            std::min(lineCount == 0 ? 0 : lineCount - 1, lastLine + progressivePadding);
        const Size rangeStartByte = doc.buffer().lineStart(rangeFirst);
        const Size rangeEndByte = doc.buffer().lineRawEnd(rangeLast);
        const Position rangeStart = doc.buffer().positionAt(rangeStartByte);
        const Position rangeEnd = doc.buffer().positionAt(rangeEndByte);
        TSRange range{};
        range.start_point = TSPoint{static_cast<std::uint32_t>(rangeStart.line),
                                    static_cast<std::uint32_t>(rangeStart.column)};
        range.end_point = TSPoint{static_cast<std::uint32_t>(rangeEnd.line),
                                  static_cast<std::uint32_t>(rangeEnd.column)};
        range.start_byte = static_cast<std::uint32_t>(rangeStartByte);
        range.end_byte = static_cast<std::uint32_t>(rangeEndByte);
        TsParseStats viewportStats;
        TsTree viewportTree =
            state.engine.parseRange(text, state.language, range, state.options.frameBudgetMs, &viewportStats);
        if (viewportTree.valid()) {
            state.tree = std::move(viewportTree);
            state.shadowText = snapshot;
            state.shadowRevision = revision;
            state.pendingChanges.clear();
            state.fullParsePending = true;
            rebuild = true;
        } else {
            markDegraded("视口解析失败，已降级为词法高亮");
            state.pendingChanges.clear();
            applyLexical();
            return finishAnalysis();
        }
    } else if (!state.tree.valid() || state.fullReload || deferredFullParse) {
        // The deferred full-document parse gets a larger budget than a normal
        // frame: it is a one-off completion of the progressive first paint and
        // must not be dropped just because the host is momentarily busy.
        const double fullBudget =
            deferredFullParse ? std::max(400.0, state.options.frameBudgetMs * 8.0)
                              : state.options.frameBudgetMs;
        TsTree parsedTree = parseFull(!deferredFullParse, fullBudget);
        if (!parsedTree.valid()) {
            if (state.hasResult && state.fullParsePending) {
                // Deferred full parse did not fit this frame: keep the previous
                // (viewport/lexical) result and retry on the next analyze call.
                state.pendingChanges.clear();
                return state.result;
            }
            markDegraded("语法解析超出单帧预算，已降级为词法高亮");
            state.pendingChanges.clear();
            applyLexical();
            return finishAnalysis();
        }
        if (!state.nestingChecked) {
            state.nestingChecked = true;
            if (state.exceedsNesting(parsedTree, text)) {
                markDegraded("语法嵌套超过 256 层，已中止深层 AST 构建");
                state.pendingChanges.clear();
                applyLexical();
                return finishAnalysis();
            }
        }
        state.tree = std::move(parsedTree);
        state.shadowText = snapshot;
        state.shadowRevision = revision;
        state.pendingChanges.clear();
        state.fullReload = false;
        state.fullParsePending = false;
        rebuild = true;
    } else if (!state.pendingChanges.empty() && state.shadowText) {
        Size dirtyStart = text.size();
        Size dirtyOldEnd = 0;
        for (const DocumentChange& change : state.pendingChanges) {
            dirtyStart = std::min(dirtyStart, change.offset);
            dirtyOldEnd = std::max(dirtyOldEnd, change.offset + change.removedLength);
        }
        const std::string_view oldText(*state.shadowText);
        const std::int64_t delta = static_cast<std::int64_t>(text.size()) - static_cast<std::int64_t>(oldText.size());
        const std::int64_t newEndSigned = static_cast<std::int64_t>(dirtyOldEnd) + delta;
        const bool valid = dirtyStart <= oldText.size() && dirtyOldEnd <= oldText.size() &&
                           dirtyOldEnd >= dirtyStart && newEndSigned >= static_cast<std::int64_t>(dirtyStart) &&
                           newEndSigned <= static_cast<std::int64_t>(text.size());
        if (valid) {
            TSInputEdit edit{};
            edit.start_byte = static_cast<std::uint32_t>(dirtyStart);
            edit.old_end_byte = static_cast<std::uint32_t>(dirtyOldEnd);
            edit.new_end_byte = static_cast<std::uint32_t>(newEndSigned);
            const Position startPosition = doc.buffer().positionAt(dirtyStart);
            edit.start_point = TSPoint{static_cast<std::uint32_t>(startPosition.line),
                                       static_cast<std::uint32_t>(startPosition.column)};
            edit.old_end_point = advancePoint(oldText, dirtyStart, dirtyOldEnd, edit.start_point);
            const Position newEndPosition = doc.buffer().positionAt(static_cast<Size>(newEndSigned));
            edit.new_end_point = TSPoint{static_cast<std::uint32_t>(newEndPosition.line),
                                         static_cast<std::uint32_t>(newEndPosition.column)};
            TsEngine::editTree(state.tree.get(), edit);
            TsTree parsedTree = state.engine.parseIncremental(state.tree, text, state.language,
                                                              state.options.frameBudgetMs, nullptr);
            if (parsedTree.valid()) {
                // Incremental parses can introduce a bracket bomb as well; the
                // cheap lexical probe keeps this check ~0.1 ms for normal edits.
                if (state.exceedsNesting(parsedTree, text)) {
                    state.tree.reset();
                    state.pendingChanges.clear();
                    markDegraded("语法嵌套超过 256 层，已中止深层 AST 构建");
                    applyLexical();
                    return finishAnalysis();
                }
                state.tree = std::move(parsedTree);
                state.shadowText = snapshot;
                state.shadowRevision = revision;
                state.pendingChanges.clear();
                rebuild = true;
                incrementalRebuild = true;
                // Record the edit's line window so the cached fold regions can be
                // shifted instead of rebuilt from scratch (typing stays cheap).
                state.foldShiftValid = true;
                state.foldShiftStartLine = startPosition.line;
                const auto countNewlines = [](std::string_view value) {
                    Size count = 0;
                    for (const char c : value) {
                        if (c == '\n') ++count;
                    }
                    return count;
                };
                const Size oldChangedBytes = dirtyOldEnd - dirtyStart;
                const Size newChangedBytes = static_cast<Size>(newEndSigned) - dirtyStart;
                const Size oldChangedLines = countNewlines(oldText.substr(dirtyStart, oldChangedBytes));
                const Size newChangedLines = countNewlines(std::string_view(text).substr(dirtyStart, newChangedBytes));
                state.foldShiftOldEndLine = state.foldShiftStartLine + oldChangedLines;
                state.foldShiftDelta =
                    static_cast<std::int32_t>(newChangedLines) - static_cast<std::int32_t>(oldChangedLines);
            } else {
                state.tree.reset();
                state.fullReload = true;
                state.pendingChanges.clear();
            }
        } else {
            state.tree.reset();
            state.fullReload = true;
            state.pendingChanges.clear();
        }
    }

    if (!state.tree.valid()) {
        if (state.hasResult) return state.result;  // keep the previous frame
        markDegraded("语法树不可用，已降级为词法高亮");
        applyLexical();
        return finishAnalysis();
    }

    if (rebuild) {
        // Only the syntax diagnostics are produced inside the frame budget;
        // outline/breadcrumbs stay query-driven (AC-03).
        state.invalidateTracker();
        if (state.isJsonLanguage()) {
            // JSON structure (folds/outline/diagnostics) comes from the O(n)
            // scanner, which is cheap enough to keep eager.
            state.buildJsonTracker(text);
        }
        state.collectSyntaxDiagnostics(text);
        publishNeeded = true;
    }

    // ---- fold index publication (T2.1 / HL-R8-01 / BR-60) -----------------
    // The viewport reads AnalysisResult::folds directly for the fold gutter
    // arrows; it never calls foldRegions(), so the fold index can no longer stay
    // lazy-only (that used to leave every Tree-sitter language without arrows).
    if (state.options.enableFolds && state.tree.valid() && !state.fullParsePending) {
        if (incrementalRebuild && state.foldShiftValid && !state.foldCache.empty()) {
            // Typing: shift the cached regions by the edit's line delta (O(folds))
            // instead of paying a full-document fold-query rebuild per keystroke.
            state.result.folds = state.shiftedFolds();
            state.foldCache = state.result.folds;
        } else if (!state.foldsBuilt) {
            // Full (re)parse: build once. Very large documents are spread over two
            // frames so a single paint never blows the AC-03 budget.
            constexpr Size kEagerFoldsBytes = 4 * 1024 * 1024;
            if (text.size() <= kEagerFoldsBytes || state.eagerFoldsPending) {
                state.lastText = snapshot;
                if (state.ensureFolds()) {
                    state.publishFolds();
                }
                state.eagerFoldsPending = false;
            } else {
                state.eagerFoldsPending = true;
            }
        }
    }

    // ---- assemble the analysis result -------------------------------------
    const std::uint32_t padding = static_cast<std::uint32_t>(state.options.viewportPadding);
    const Size paddedFirst = firstLine > padding ? firstLine - padding : 0;
    const Size paddedLast = std::min(lineCount == 0 ? 0 : lineCount - 1, lastLine + padding);
    const std::uint32_t queryStartRow = static_cast<std::uint32_t>(std::min<Size>(paddedFirst, 0xFFFFFFFEull));
    const std::uint32_t queryEndRow = static_cast<std::uint32_t>(std::min<Size>(paddedLast, 0xFFFFFFFEull));

    state.result.revision = revision;
    state.result.language = state.language;
    state.result.treeSitterAvailable = grammar;
    state.result.degraded = false;
    state.result.degradationReason.clear();
    state.result.highlights = state.treeSitterHighlights(
        text, hasLexSlice ? std::string_view(lexSlice) : std::string_view(), lexFirstLine, lexLineCount,
        firstLine, lastLine, queryStartRow, queryEndRow);
    state.result.matchingBrackets =
        hasSlice ? viewportBracketPairs(slice, sliceStart, state.language)
                 : std::vector<std::pair<Size, Size>>{};
    if (state.options.enableFolds && state.foldsBuilt) {
        state.result.folds = state.tracker.folds();
    }
    if (state.options.enableBreadcrumbs && state.scopesBuilt) {
        state.result.outline = state.tracker.outline();
        const Size caretOffset =
            lineCount > 0 ? doc.buffer().lineStart(std::min(firstLine, lineCount - 1)) : 0;
        state.result.breadcrumbs = state.tracker.breadcrumbsAt(caretOffset, text);
    }
    return finishAnalysis();
}

const AnalysisResult& DocumentAnalyzer::lastResult() const { return impl_->result; }

void DocumentAnalyzer::publishSyntaxDiagnostics() {
    if (!impl_->document || !impl_->bus) return;
    impl_->bus->replace("tree-sitter", impl_->document->displayPath(), impl_->result.syntaxDiagnostics);
    impl_->bus->notify(impl_->document->displayPath());
}

std::optional<BracketMatch> DocumentAnalyzer::matchBracket(Size byteOffset) const {
    std::string_view text;
    if (impl_->lastText) {
        text = *impl_->lastText;
    } else if (impl_->document) {
        const auto snapshot = impl_->document->snapshot();
        if (snapshot) text = *snapshot;
    }
    if (text.empty()) return std::nullopt;
    return findBracketMatch(text, byteOffset, impl_->language);
}

std::vector<OutlineNode> DocumentAnalyzer::outline() const {
    if (!impl_->hasResult) const_cast<DocumentAnalyzer*>(this)->analyze();
    if (!impl_->ensureScopes()) return {};
    impl_->result.outline = impl_->tracker.outline();
    return impl_->result.outline;
}

std::vector<BreadcrumbNode> DocumentAnalyzer::breadcrumbsAt(Size byteOffset) {
    if (!impl_->hasResult) analyze();
    if (!impl_->ensureScopes() || !impl_->lastText) return {};
    std::vector<BreadcrumbNode> chain = impl_->tracker.breadcrumbsAt(byteOffset, *impl_->lastText);
    impl_->result.breadcrumbs = chain;
    return chain;
}

std::string DocumentAnalyzer::scopePathAt(Size byteOffset) const {
    if (!impl_->ensureScopes() || !impl_->lastText) return {};
    return impl_->tracker.scopePathAt(byteOffset, *impl_->lastText);
}

std::string DocumentAnalyzer::jsonPathAt(Size byteOffset) const {
    if (!impl_->ensureScopes()) return {};
    return impl_->tracker.jsonPathAt(byteOffset);
}

std::vector<FoldRegion> DocumentAnalyzer::foldRegions() const {
    if (!impl_->hasResult) const_cast<DocumentAnalyzer*>(this)->analyze();
    if (!impl_->ensureFolds()) return {};
    return impl_->result.folds;
}

std::optional<FoldRegion> DocumentAnalyzer::foldRegionAt(Size startLine) const {
    const std::vector<FoldRegion> regions = foldRegions();
    for (const FoldRegion& region : regions) {
        if (region.startLine == startLine) return region;
    }
    return std::nullopt;
}

bool DocumentAnalyzer::degraded() const { return impl_->degraded; }

std::string DocumentAnalyzer::degradationReason() const { return impl_->degradationReason; }

}  // namespace npide
