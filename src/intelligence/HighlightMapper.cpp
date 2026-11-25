// SPDX-License-Identifier: MIT
// Capture-name -> StyleId mapping and the local lexical fallback highlighter
// (W3.2 / FR-07 / CON-07).
#include "intelligence/HighlightMapper.hpp"

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

#include "intelligence/LanguageData.hpp"
#include "intelligence/SyntaxRuleEngine.hpp"
#include "intelligence/TsEngine.hpp"

namespace npide {
namespace {

struct CaptureStyleEntry {
    std::string_view capture;
    StyleId style;
};

// Capture names emitted by the vendored highlight queries (see
// third_party/grammars/*/queries/highlights.scm) plus the conventional
// nvim-treesitter names the theme token map may contain.
constexpr CaptureStyleEntry kCaptureStyles[] = {
    {"comment", StyleId::Comment},
    {"comment.documentation", StyleId::Comment},
    {"error", StyleId::Error},
    {"invalid", StyleId::Invalid},

    {"keyword", StyleId::Keyword},
    {"keyword.return", StyleId::Keyword},
    {"keyword.conditional", StyleId::Keyword},
    {"keyword.repeat", StyleId::Keyword},
    {"keyword.function", StyleId::Keyword},
    {"keyword.operator", StyleId::Keyword},
    {"keyword.modifier", StyleId::Keyword},
    {"keyword.declaration", StyleId::Keyword},
    {"conditional", StyleId::Keyword},
    {"repeat", StyleId::Keyword},
    {"keyword.directive", StyleId::Preprocessor},
    {"preproc", StyleId::Preprocessor},
    {"preprocessor", StyleId::Preprocessor},
    {"parameter", StyleId::Parameter},

    {"function", StyleId::Function},
    {"function.call", StyleId::Function},
    {"function.builtin", StyleId::Function},
    {"function.macro", StyleId::Function},
    {"function.special", StyleId::Function},
    {"method", StyleId::Function},
    {"method.call", StyleId::Function},
    {"function.method", StyleId::Function},
    {"embedded", StyleId::Variable},
    {"macro", StyleId::Macro},

    {"type", StyleId::Type},
    {"type.builtin", StyleId::Type},
    {"type.parameter", StyleId::Type},
    {"constructor", StyleId::Type},

    {"string", StyleId::String},
    {"string.escape", StyleId::String},
    {"string.special", StyleId::String},
    {"string.special.key", StyleId::String},
    {"escape", StyleId::String},
    {"number", StyleId::Number},
    {"integer", StyleId::Number},
    {"float", StyleId::Number},
    {"boolean", StyleId::Constant},
    {"constant", StyleId::Constant},
    {"constant.builtin", StyleId::Constant},

    {"variable", StyleId::Variable},
    {"variable.builtin", StyleId::Variable},
    {"variable.member", StyleId::Variable},
    {"variable.parameter", StyleId::Parameter},
    {"property", StyleId::Property},
    {"property.definition", StyleId::Property},
    {"field", StyleId::Property},
    {"label", StyleId::Variable},
    {"attribute", StyleId::Attribute},
    {"tag", StyleId::Tag},
    {"namespace", StyleId::Namespace},
    {"module", StyleId::Namespace},

    // Batch / cmd scripts (tree-sitter-batch, R2.4 / BR-09). The vendored
    // queries/highlights.scm emits these capture names.
    {"echo_off", StyleId::Keyword},
    {"set_keyword", StyleId::Keyword},
    {"setlocal_stmt", StyleId::Keyword},
    {"endlocal_stmt", StyleId::Keyword},
    {"exit_stmt", StyleId::Keyword},
    {"if_stmt", StyleId::Keyword},
    {"for_stmt", StyleId::Keyword},
    {"goto_stmt", StyleId::Keyword},
    {"call_stmt", StyleId::Keyword},
    {"comparison_op", StyleId::Operator},
    {"redirect_op", StyleId::Operator},
    {"fd_redirect", StyleId::Operator},
    {"command_name", StyleId::Function},
    {"for_variable", StyleId::Parameter},
    {"set_option", StyleId::Constant},
    {"for_options", StyleId::Constant},
    {"command_option", StyleId::Constant},
    {"assignment_literal", StyleId::String},
    {"arithmetic_expression", StyleId::String},
    {"for_set_literal", StyleId::String},
    {"argument_value", StyleId::String},
    {"redirect_target", StyleId::String},
    {"variable_name", StyleId::Variable},
    {"variable_reference", StyleId::Variable},

    {"operator", StyleId::Operator},
    {"delimiter", StyleId::Punctuation},
    {"punctuation", StyleId::Punctuation},
    {"punctuation.bracket", StyleId::Punctuation},
    {"punctuation.delimiter", StyleId::Punctuation},
    {"punctuation.special", StyleId::Punctuation},

    {"heading", StyleId::Heading},
    {"text.title", StyleId::Heading},
    {"text.literal", StyleId::String},
    {"text.emphasis", StyleId::Emphasis},
    {"text.strong", StyleId::Emphasis},
    {"text.uri", StyleId::Link},
    {"text.reference", StyleId::Link},
    {"link", StyleId::Link},
    {"emphasis", StyleId::Emphasis},

    // Highlight-inert captures (predicate helpers, injection markers, folds).
    {"none", StyleId::Plain},
    {"spell", StyleId::Plain},
    {"nospell", StyleId::Plain},
    {"fold", StyleId::Plain},
    {"fold.start", StyleId::Plain},
    {"fold.end", StyleId::Plain},
    {"indent.auto", StyleId::Plain},
    {"indent.begin", StyleId::Plain},
    {"indent.end", StyleId::Plain},
    {"indent.branch", StyleId::Plain},
    {"injection.content", StyleId::Plain},
    {"injection.language", StyleId::Plain},
    {"local.definition", StyleId::Plain},
    {"local.reference", StyleId::Plain},
    {"local.scope", StyleId::Plain},
    {"definition.class", StyleId::Plain},
    {"definition.function", StyleId::Plain},
    {"definition.method", StyleId::Plain},
    {"definition.type", StyleId::Plain},
    {"name", StyleId::Plain},
    {"reference.call", StyleId::Plain},
    {"array", StyleId::Plain},
    {"assignvalue", StyleId::Plain},
    {"cache", StyleId::Plain},
};

bool asciiIsUpper(char c) { return c >= 'A' && c <= 'Z'; }
bool asciiIsLower(char c) { return c >= 'a' && c <= 'z'; }
bool asciiIsDigit(char c) { return c >= '0' && c <= '9'; }
bool asciiIsAlnum(char c) { return asciiIsUpper(c) || asciiIsLower(c) || asciiIsDigit(c); }
bool isIdentStart(char c) { return asciiIsUpper(c) || asciiIsLower(c) || c == '_' || c == '$'; }
bool isIdentChar(char c) { return isIdentStart(c) || asciiIsDigit(c); }

bool isSpace(char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\f' || c == '\v'; }

enum class Family {
    None,
    CLike,
    Lua,
    Hash,
    Json,
    Markdown,
    PowerShell,
    Batch,
    Yaml,
    Toml,
};

struct LexerTraits {
    Family family = Family::None;
    bool lineSlashSlash = false;
    bool blockCStyle = false;
    bool lineHash = false;
    bool blockAngle = false;     // PowerShell <# #>
    bool luaLongBrackets = false;
    bool preprocessorHash = false;
    bool dollarVariables = false;
    bool remComments = false;
    bool jsonKeys = false;
    bool csharpStrings = false;        // @"..." / """...""" / $"..." / $@"..." / @$"..."
    bool pythonTripleStrings = false;  // """...""" / '''...'''
    bool jsTemplateStrings = false;    // `...${...}...`
    bool rustLifetimes = false;        // 'a / 'static are lifetimes, not char literals
    bool yamlKeys = false;             // key: / - key:
    bool tomlKeys = false;             // key = / [section]
    bool tomlStrings = false;          // TOML 1.0 strings ('...' no escapes, """..."""/'''...''')
    bool yamlTomlHash = false;         // '#' is only a comment at line start / after space
    bool pythonPrefixes = false;       // r/f/b/u""" prefixes
    bool pythonDecorators = false;     // @decorator
    bool goRawStrings = false;         // `raw` strings
};

LexerTraits traitsFor(LanguageId language) {
    LexerTraits traits;
    switch (language) {
        case LanguageId::C:
        case LanguageId::Cpp:
        case LanguageId::Rust:
        case LanguageId::Go:
        case LanguageId::CSharp:
        case LanguageId::JavaScript:
        case LanguageId::TypeScript:
            traits.family = Family::CLike;
            traits.lineSlashSlash = true;
            traits.blockCStyle = true;
            // C# 预处理指令 (#region/#if/#nullable/#pragma) 与 C/C++ 一样以行首 # 开始。
            traits.preprocessorHash = language == LanguageId::C || language == LanguageId::Cpp ||
                                      language == LanguageId::CSharp;
            traits.dollarVariables = language == LanguageId::JavaScript ||
                                     language == LanguageId::TypeScript ||
                                     language == LanguageId::CSharp;
            traits.csharpStrings = language == LanguageId::CSharp;
            traits.rustLifetimes = language == LanguageId::Rust;
            traits.goRawStrings = language == LanguageId::Go;
            traits.jsTemplateStrings =
                language == LanguageId::JavaScript || language == LanguageId::TypeScript;
            break;
        case LanguageId::Json:
            traits.family = Family::Json;
            traits.jsonKeys = true;
            break;
        case LanguageId::Jsonc:
            traits.family = Family::Json;
            traits.lineSlashSlash = true;
            traits.blockCStyle = true;
            traits.jsonKeys = true;
            break;
        case LanguageId::Lua:
            traits.family = Family::Lua;
            traits.luaLongBrackets = true;
            break;
        case LanguageId::CMake:
            traits.family = Family::Hash;
            traits.lineHash = true;
            break;
        case LanguageId::PowerShell:
            traits.family = Family::PowerShell;
            traits.lineHash = true;
            traits.blockAngle = true;
            traits.dollarVariables = true;
            break;
        case LanguageId::Batch:
            traits.family = Family::Batch;
            traits.remComments = true;
            break;
        case LanguageId::Shell:
            traits.family = Family::Hash;
            traits.lineHash = true;
            traits.dollarVariables = true;
            break;
        case LanguageId::Java:
            traits.family = Family::CLike;
            traits.lineSlashSlash = true;
            traits.blockCStyle = true;
            break;
        case LanguageId::Css:
            traits.family = Family::CLike;
            traits.blockCStyle = true;
            break;
        case LanguageId::Python:
            traits.family = Family::Hash;
            traits.lineHash = true;
            traits.pythonTripleStrings = true;
            traits.pythonPrefixes = true;
            traits.pythonDecorators = true;
            break;
        case LanguageId::Yaml:
            traits.family = Family::Yaml;
            traits.lineHash = true;
            traits.yamlKeys = true;
            traits.yamlTomlHash = true;
            break;
        case LanguageId::Toml:
            traits.family = Family::Toml;
            traits.lineHash = true;
            traits.tomlKeys = true;
            traits.tomlStrings = true;
            // TOML '#' is a comment anywhere outside a string (`a = 1#note`),
            // unlike YAML where it needs leading whitespace (TOML-R9-02 / BR-72).
            traits.yamlTomlHash = false;
            break;
        case LanguageId::Markdown:
            traits.family = Family::Markdown;
            break;
        case LanguageId::PlainText:
        case LanguageId::Count:
        default:
            traits.family = Family::None;
            break;
    }
    return traits;
}

// ---------------------------------------------------------------------------
// Language specific string literal scanners (T1.1 / T1.2, v1.1.2).
// ---------------------------------------------------------------------------

// Rust: 'a / 'static / '_ are lifetime parameters, not char literals.
bool isRustLifetime(std::string_view text, std::size_t quote) {
    if (quote + 1 >= text.size()) return false;
    const char next = text[quote + 1];
    if (!(asciiIsLower(next) || asciiIsUpper(next) || next == '_')) return false;
    std::size_t end = quote + 2;
    while (end < text.size() && (asciiIsAlnum(text[end]) || text[end] == '_')) ++end;
    // A one-character char literal ('a') has its closing quote right after it.
    return !(end < text.size() && text[end] == '\'' && end == quote + 2);
}

// C# verbatim string @"..." (and $@"..." body): backslash is literal, "" escapes
// a quote, newlines are allowed.
std::size_t scanVerbatimString(std::string_view text, std::size_t quote) {
    std::size_t end = quote + 1;
    while (end < text.size()) {
        if (text[end] == '"') {
            if (end + 1 < text.size() && text[end + 1] == '"') {
                end += 2;
                continue;
            }
            return end + 1;
        }
        ++end;
    }
    return text.size();
}

// C# raw string literal """...""" (3+ quotes, content may span lines). The
// opening run length is the delimiter length; a matching closing run of the same
// length terminates it, with a 3-quote fallback for the degenerate
// `""""""`-style empty literal (HL-R8-04 / BR-63).
std::size_t scanRawString(std::string_view text, std::size_t quote) {
    std::size_t opening = 0;
    while (quote + opening < text.size() && text[quote + opening] == '"') ++opening;
    if (opening < 3) opening = 3;
    const std::size_t searchFrom = quote + opening;
    for (std::size_t delimiter = opening; delimiter >= 3; --delimiter) {
        const std::string closeToken(delimiter, '"');
        const std::size_t close = text.find(closeToken, searchFrom);
        if (close != std::string_view::npos) return close + delimiter;
        if (delimiter == 3) break;
    }
    // Degenerate empty raw literal `""""""` (6+ opening quotes with no matching
    // closing run): the opening run itself is opener + closer. Treat the whole
    // run as the literal instead of swallowing the rest of the document
    // (HL-R9-01 / BR-78).
    if (opening >= 6) return quote + opening;
    return text.size();
}

// Generic quoted literal: backslash escapes, optionally allowing newlines
// (Python triple quotes are handled separately; JS templates too).
std::size_t scanQuoted(std::string_view text, std::size_t quote, bool allowNewline) {
    const char delimiter = text[quote];
    std::size_t end = quote + 1;
    while (end < text.size()) {
        const char sc = text[end];
        if (sc == '\\' && end + 1 < text.size()) {
            end += 2;
            continue;
        }
        if (sc == delimiter) return end + 1;
        if (sc == '\n' && !allowNewline) return end;
        ++end;
    }
    return text.size();
}

// Python triple quoted string ("""...""" / '''...''').
std::size_t scanTripleQuoted(std::string_view text, std::size_t quote) {
    const std::size_t close = text.find(std::string(3, text[quote]), quote + 3);
    return close == std::string_view::npos ? text.size() : close + 3;
}

// ---------------------------------------------------------------------------
// TOML 1.0 string scanners (TOML-R9-01 / BR-71 / RAC-62).
//
// * `'...'` and `'''...'''` are literal strings: a backslash is ALWAYS plain
//   text, so `'C:\Users\name\'` ends exactly at the second quote and never eats
//   the rest of the line or the document.
// * `"..."` / `"""..."""` are basic strings and do honour `\"` / `\\`.
// * A multi-line literal/basic string may close with 3-5 quotes; the extra
//   quotes (beyond the opening delimiter length) are content.
// ---------------------------------------------------------------------------
std::size_t scanTomlBasicString(std::string_view text, std::size_t quote) {
    std::size_t end = quote + 1;
    while (end < text.size()) {
        const char c = text[end];
        if (c == '\\' && end + 1 < text.size()) {
            end += 2;
            continue;
        }
        if (c == '"') return end + 1;
        if (c == '\n' || c == '\r') return end;  // unterminated basic string: EOL
        ++end;
    }
    return text.size();
}

std::size_t scanTomlLiteralString(std::string_view text, std::size_t quote) {
    // TOML-R10-02 / T0.1: a single-line literal string can never cross a line
    // terminator. The old `text.find('\'', quote+1)` scanned the whole document
    // and made an unterminated `'...` swallow every following line.
    std::size_t end = quote + 1;
    while (end < text.size()) {
        const char c = text[end];
        if (c == '\'') return end + 1;
        if (c == '\n' || c == '\r') return end;  // unterminated literal string: EOL
        ++end;
    }
    return text.size();
}

std::size_t scanTomlMultilineLiteral(std::string_view text, std::size_t quote) {
    std::size_t end = quote + 3;
    while (end < text.size()) {
        if (text[end] != '\'') {
            ++end;
            continue;
        }
        std::size_t run = 0;
        while (end + run < text.size() && text[end + run] == '\'') ++run;
        if (run >= 3) return end + run;  // 3-5 closing quotes, no escapes
        end += run;
    }
    return text.size();
}

std::size_t scanTomlMultilineBasic(std::string_view text, std::size_t quote) {
    std::size_t end = quote + 3;
    while (end < text.size()) {
        const char c = text[end];
        if (c == '\\' && end + 1 < text.size()) {
            end += 2;
            continue;
        }
        if (c != '"') {
            ++end;
            continue;
        }
        std::size_t run = 0;
        while (end + run < text.size() && text[end + run] == '"') ++run;
        if (run >= 3) return end + run;  // 3-5 closing quotes
        end += run;
    }
    return text.size();
}

// JavaScript / TypeScript template literal `...${expr}...`.
std::size_t scanTemplateLiteral(std::string_view text, std::size_t backtick) {
    std::size_t end = backtick + 1;
    while (end < text.size()) {
        const char sc = text[end];
        if (sc == '\\' && end + 1 < text.size()) {
            end += 2;
            continue;
        }
        if (sc == '`') return end + 1;
        ++end;
    }
    return text.size();
}

// Emits one styled span; multi-line tokens are split per line so the renderer
// always receives well formed (line, startColumn, endColumn) triples.
void emitSpan(std::vector<StyledSpan>& out, std::string_view text, std::size_t start,
              std::size_t end, std::size_t line, std::size_t column, StyleId style,
              std::size_t firstLine, std::size_t lastLine) {
    if (style == StyleId::Plain || start >= end) return;
    // TOML-R10-01 / T0.1: defensive upper-bound clamp. A scanner bug must never
    // turn into an out-of-bounds `text[i]` read in the span splitter (the old
    // `scanTomlTemporal()` leaked `std::string_view::npos` = SIZE_MAX here).
    if (start >= text.size()) return;
    if (end > text.size()) end = text.size();
    if (start >= end) return;
    std::size_t segmentStart = column;
    std::size_t currentLine = line;
    std::size_t currentColumn = column;
    for (std::size_t i = start; i < end; ++i) {
        if (currentLine > lastLine) return;
        if (text[i] == '\n') {
            if (currentLine >= firstLine && currentColumn > segmentStart) {
                out.push_back(StyledSpan{currentLine, segmentStart, currentColumn, style});
            }
            ++currentLine;
            currentColumn = 0;
            segmentStart = 0;
        } else {
            ++currentColumn;
        }
    }
    if (currentLine >= firstLine && currentLine <= lastLine && currentColumn > segmentStart) {
        out.push_back(StyledSpan{currentLine, segmentStart, currentColumn, style});
    }
}

std::size_t skipSpace(std::string_view text, std::size_t offset) {
    while (offset < text.size() && isSpace(text[offset])) ++offset;
    return offset;
}

// ---------------------------------------------------------------------------
// TOML key / value recognition helpers (TOML-R9-02 / BR-72 / RAC-63).
// ---------------------------------------------------------------------------

bool isTomlBareKeyChar(char c) { return asciiIsAlnum(c) || c == '_' || c == '-'; }

struct TomlKeyScan {
    bool ok = false;
    std::size_t keyEnd = 0;   // just past the last key character
    std::size_t equals = 0;   // offset of the '=' separator
};

// Parses `bare|"quoted"|'literal'` segments joined with `.` and confirms the
// next non-space character is '='. Used both for `a.b.c = 1` (all three levels
// property) and for inline-table keys (`{ foo-bar = 1 }`).
TomlKeyScan scanTomlKey(std::string_view text, std::size_t start, std::size_t lineEnd) {
    TomlKeyScan scan;
    std::size_t p = start;
    while (p < lineEnd) {
        if (text[p] == '"' || text[p] == '\'') {
            const char quote = text[p];
            std::size_t s = p + 1;
            bool closed = false;
            while (s < lineEnd) {
                if (quote == '"' && text[s] == '\\' && s + 1 < lineEnd) {
                    s += 2;
                    continue;
                }
                if (text[s] == quote) {
                    closed = true;
                    ++s;
                    break;
                }
                ++s;
            }
            if (!closed) return scan;
            p = s;
        } else {
            const std::size_t segmentStart = p;
            while (p < lineEnd && isTomlBareKeyChar(text[p])) ++p;
            if (p == segmentStart) return scan;
        }
        scan.keyEnd = p;
        std::size_t after = p;
        while (after < lineEnd && isSpace(text[after])) ++after;
        if (after < lineEnd && text[after] == '.' && after + 1 < lineEnd) {
            p = after + 1;
            while (p < lineEnd && isSpace(text[p])) ++p;
            continue;
        }
        if (after < lineEnd && text[after] == '=' &&
            (after + 1 >= lineEnd || text[after + 1] != '=')) {
            scan.ok = true;
            scan.equals = after;
        }
        return scan;
    }
    return scan;
}

// A TOML key only starts the line (after indentation), an inline table (`{`),
// or another inline-table entry (`,`). This never turns a bare value into a key.
bool isTomlKeyPosition(std::string_view text, std::size_t start, std::size_t lineStart) {
    std::size_t back = start;
    while (back > lineStart && isSpace(text[back - 1])) --back;
    if (back == lineStart) return true;
    const char previous = text[back - 1];
    return previous == '{' || previous == ',';
}

// Scans a `[table]` / `[[array]]` header at `start` (points at the first '[').
// Quoted keys may themselves contain ']' (`["a]b"]`). Returns the offset past
// the closing bracket(s), or npos when the line is not a TOML header.
std::size_t scanTomlTableHeader(std::string_view text, std::size_t start, std::size_t lineEnd) {
    std::size_t p = start + 1;
    const bool arrayTable = p < lineEnd && text[p] == '[';
    if (arrayTable) ++p;
    bool sawSegment = false;
    while (true) {
        while (p < lineEnd && isSpace(text[p])) ++p;
        if (p >= lineEnd) return std::string_view::npos;
        if (text[p] == '"' || text[p] == '\'') {
            const char quote = text[p];
            std::size_t s = p + 1;
            bool closed = false;
            while (s < lineEnd) {
                if (quote == '"' && text[s] == '\\' && s + 1 < lineEnd) {
                    s += 2;
                    continue;
                }
                if (text[s] == quote) {
                    closed = true;
                    ++s;
                    break;
                }
                ++s;
            }
            if (!closed) return std::string_view::npos;
            p = s;
        } else {
            const std::size_t segmentStart = p;
            while (p < lineEnd && isTomlBareKeyChar(text[p])) ++p;
            if (p == segmentStart) return std::string_view::npos;
        }
        sawSegment = true;
        while (p < lineEnd && isSpace(text[p])) ++p;
        if (p < lineEnd && text[p] == '.') {
            ++p;
            continue;
        }
        break;
    }
    if (!sawSegment) return std::string_view::npos;
    if (arrayTable) {
        if (p + 1 < lineEnd && text[p] == ']' && text[p + 1] == ']') return p + 2;
        return std::string_view::npos;
    }
    if (p < lineEnd && text[p] == ']') return p + 1;
    return std::string_view::npos;
}

std::size_t matchDigits(std::string_view text, std::size_t start, std::size_t end, std::size_t count) {
    if (start + count > end) return std::string_view::npos;
    for (std::size_t i = 0; i < count; ++i) {
        if (!asciiIsDigit(text[start + i])) return std::string_view::npos;
    }
    return start + count;
}

// Scans an ISO-8601 TOML date / time / date-time
// (`2026-01-01T00:00:00Z`, `2026-01-01 00:00:00.123+08:00`, `07:32:00`) and
// returns its exclusive end offset (0 when the token is not temporal).
std::size_t scanTomlTemporal(std::string_view text, std::size_t start, std::size_t end) {
    const auto scanTime = [&](std::size_t p) -> std::size_t {
        p = matchDigits(text, p, end, 2);
        if (p == std::string_view::npos || p >= end || text[p] != ':') return std::string_view::npos;
        p = matchDigits(text, p + 1, end, 2);
        if (p == std::string_view::npos || p >= end || text[p] != ':') return std::string_view::npos;
        p = matchDigits(text, p + 1, end, 2);
        if (p == std::string_view::npos) return std::string_view::npos;
        if (p < end && text[p] == '.') {
            std::size_t fraction = p + 1;
            while (fraction < end && asciiIsDigit(text[fraction])) ++fraction;
            if (fraction > p + 1) p = fraction;
        }
        return p;
    };
    const auto scanOffset = [&](std::size_t p) -> std::size_t {
        if (p < end && (text[p] == 'Z' || text[p] == 'z')) return p + 1;
        if (p < end && (text[p] == '+' || text[p] == '-')) {
            std::size_t cursor = matchDigits(text, p + 1, end, 2);
            if (cursor == std::string_view::npos || cursor >= end || text[cursor] != ':') {
                return std::string_view::npos;
            }
            cursor = matchDigits(text, cursor + 1, end, 2);
            return cursor;
        }
        return p;
    };
    // Local time only: `07:32:00`.
    if (start + 2 < end && asciiIsDigit(text[start]) && text[start + 2] == ':') {
        // TOML-R10-01 / T0.1: `scanTime` returns npos for an invalid clock
        // (`12:xx`, `07:3`) and npos is SIZE_MAX. Returning it made the caller
        // emit a span with end=SIZE_MAX and read past the buffer. A non-temporal
        // prefix must return 0 ("no temporal token here").
        const std::size_t timeEnd = scanTime(start);
        return timeEnd == std::string_view::npos ? 0 : timeEnd;
    }
    // Local date: `YYYY-MM-DD` (+ optional time and offset).
    if (start + 4 <= end && asciiIsDigit(text[start]) && asciiIsDigit(text[start + 1]) &&
        asciiIsDigit(text[start + 2]) && asciiIsDigit(text[start + 3])) {
        std::size_t p = start + 4;
        if (p >= end || text[p] != '-') return 0;
        p = matchDigits(text, p + 1, end, 2);
        if (p == std::string_view::npos || p >= end || text[p] != '-') return 0;
        p = matchDigits(text, p + 1, end, 2);
        if (p == std::string_view::npos) return 0;
        if (p < end && (text[p] == 'T' || text[p] == 't' || text[p] == ' ')) {
            const std::size_t timeEnd = scanTime(p + 1);
            if (timeEnd != std::string_view::npos) {
                const std::size_t offsetEnd = scanOffset(timeEnd);
                if (offsetEnd != std::string_view::npos) return offsetEnd;
            }
        }
        return p;
    }
    return 0;
}

bool matchesTomlSpecialFloat(std::string_view text, std::size_t start, std::size_t end) {
    const std::string_view rest = text.substr(start, end - start);
    return rest.size() >= 3 && (rest.substr(0, 3) == "inf" || rest.substr(0, 3) == "nan") &&
           (rest.size() == 3 || !isTomlBareKeyChar(rest[3]));
}

StyleId classifyIdentifier(std::string_view word, LanguageId language, std::string_view text,
                           std::size_t afterWord) {
    if (langdata::isKeyword(language, word)) return StyleId::Keyword;
    // TOML special floats are numbers, never identifiers (TOML-R9-02 / RAC-63).
    if (language == LanguageId::Toml && (word == "inf" || word == "nan")) return StyleId::Number;
    if (language == LanguageId::PlainText) return StyleId::Plain;
    bool allUpper = word.size() > 1;
    for (char c : word) {
        if (!(asciiIsUpper(c) || asciiIsDigit(c) || c == '_')) {
            allUpper = false;
            break;
        }
    }
    if (allUpper) return StyleId::Constant;
    const std::size_t next = skipSpace(text, afterWord);
    if (next < text.size() && text[next] == '(') return StyleId::Function;
    if (asciiIsUpper(word.front())) return StyleId::Type;
    return StyleId::Variable;
}

bool isOperatorChar(char c) {
    switch (c) {
        case '+':
        case '-':
        case '*':
        case '/':
        case '%':
        case '=':
        case '!':
        case '&':
        case '|':
        case '^':
        case '~':
        case '<':
        case '>':
        case '?':
        case ':':
            return true;
        default:
            return false;
    }
}

bool isBracketChar(char c) {
    return c == '(' || c == ')' || c == '[' || c == ']' || c == '{' || c == '}';
}

void highlightMarkdown(std::string_view text, std::size_t firstLine, std::size_t lastLine,
                       std::vector<StyledSpan>& out) {
    std::size_t line = 0;
    std::size_t lineStart = 0;
    // Document-level fence state: it must be tracked from line 0 even when the
    // viewport starts after the opening fence, otherwise scrolling past the
    // first line of a long code block loses the "inside fence" colour
    // (HL-R8-04 / BR-63). `fenceChar` distinguishes ``` from ~~~ fences.
    bool fenced = false;
    char fenceChar = '\0';
    std::size_t i = 0;
    while (i <= text.size()) {
        const std::size_t lineEnd = text.find('\n', i);
        const std::size_t end = lineEnd == std::string_view::npos ? text.size() : lineEnd;
        const std::string_view lineText = text.substr(i, end - i);
        std::size_t contentStart = 0;
        while (contentStart < lineText.size() && isSpace(lineText[contentStart])) ++contentStart;
        const std::string_view trimmed = lineText.substr(contentStart);
        const bool isFenceLine =
            trimmed.size() >= 3 && ((trimmed.substr(0, 3) == "```") || (trimmed.substr(0, 3) == "~~~"));
        const bool inRange = line >= firstLine && line <= lastLine;
        const std::size_t absoluteLineStart = lineStart;
        if (isFenceLine) {
            if (inRange) {
                emitSpan(out, text, absoluteLineStart + contentStart,
                         absoluteLineStart + lineText.size(), line, contentStart,
                         StyleId::Punctuation, firstLine, lastLine);
            }
            const char marker = trimmed[0];
            if (!fenced) {
                fenced = true;
                fenceChar = marker;
            } else if (fenceChar == marker) {
                fenced = false;
                fenceChar = '\0';
            }
        } else if (fenced) {
            if (inRange) {
                emitSpan(out, text, absoluteLineStart, absoluteLineStart + lineText.size(), line, 0,
                         StyleId::String, firstLine, lastLine);
            }
        } else if (inRange) {
            if (!trimmed.empty() && trimmed.front() == '#') {
                std::size_t hashes = 0;
                while (hashes < trimmed.size() && trimmed[hashes] == '#') ++hashes;
                if (hashes <= 6 && (hashes == trimmed.size() || trimmed[hashes] == ' ')) {
                    emitSpan(out, text, absoluteLineStart, absoluteLineStart + lineText.size(), line, 0,
                             StyleId::Heading, firstLine, lastLine);
                }
            } else {
                // Inline code, strong/emphasis and links (best effort, single line).
                std::size_t k = 0;
                while (k < lineText.size()) {
                    const char c = lineText[k];
                    if (c == '`') {
                        const std::size_t close = lineText.find('`', k + 1);
                        if (close != std::string_view::npos) {
                            emitSpan(out, text, absoluteLineStart + k, absoluteLineStart + close + 1, line, k,
                                     StyleId::String, firstLine, lastLine);
                            k = close + 1;
                            continue;
                        }
                    }
                    if (c == '*' && k + 1 < lineText.size() && lineText[k + 1] == '*') {
                        const std::size_t close = lineText.find("**", k + 2);
                        if (close != std::string_view::npos) {
                            emitSpan(out, text, absoluteLineStart + k, absoluteLineStart + close + 2, line, k,
                                     StyleId::Emphasis, firstLine, lastLine);
                            k = close + 2;
                            continue;
                        }
                    }
                    if (c == '[') {
                        const std::size_t closeBracket = lineText.find(']', k + 1);
                        if (closeBracket != std::string_view::npos && closeBracket + 1 < lineText.size() &&
                            lineText[closeBracket + 1] == '(') {
                            const std::size_t closeParen = lineText.find(')', closeBracket + 2);
                            if (closeParen != std::string_view::npos) {
                                emitSpan(out, text, absoluteLineStart + k,
                                         absoluteLineStart + closeParen + 1, line, k, StyleId::Link, firstLine,
                                         lastLine);
                                k = closeParen + 1;
                                continue;
                            }
                        }
                    }
                    ++k;
                }
            }
        }
        ++line;
        if (lineEnd == std::string_view::npos) break;
        i = lineEnd + 1;
        lineStart = i;
    }
}

}  // namespace

StyleId HighlightMapper::styleForCapture(std::string_view capture) {
    if (!capture.empty() && capture.front() == '@') capture.remove_prefix(1);
    if (capture.empty()) return StyleId::Plain;
    // Private helper captures (e.g. @_function in the CMake query) exist only to
    // feed predicates and must never be painted.
    if (capture.front() == '_') return StyleId::Plain;
    for (const CaptureStyleEntry& entry : kCaptureStyles) {
        if (entry.capture == capture) return entry.style;
    }
    std::string_view candidate = capture;
    while (true) {
        const std::size_t dot = candidate.find_last_of('.');
        if (dot == std::string_view::npos || dot == 0) break;
        candidate = candidate.substr(0, dot);
        for (const CaptureStyleEntry& entry : kCaptureStyles) {
            if (entry.capture == candidate) return entry.style;
        }
    }
    return StyleId::Plain;
}

const char* HighlightMapper::styleName(StyleId style) {
    return ToString(style);
}

std::vector<StyledSpan> HighlightMapper::lexicalLine(std::string_view line, LanguageId language) {
    return lexicalHighlights(line, language, 0, 0);
}

// Core lexical scanner (never routes to the rule engine, so it is safe for the
// rule engine to use it as its multi-line overlay without recursion).
namespace {

std::vector<StyledSpan> scanLexicalText(std::string_view text, LanguageId language, Size firstLine,
                                        Size lastLine) {
    std::vector<StyledSpan> out;
    const LexerTraits traits = traitsFor(language);
    if (text.empty()) return out;
    if (firstLine > lastLine) return out;
    if (traits.family == Family::None) return out;
    if (traits.family == Family::Markdown) {
        highlightMarkdown(text, firstLine, lastLine, out);
        return out;
    }

    // Fast-forward to the first requested line.
    std::size_t i = 0;
    std::size_t line = 0;
    std::size_t lineStart = 0;
    while (line < firstLine && i < text.size()) {
        if (text[i] == '\n') {
            ++line;
            lineStart = i + 1;
        }
        ++i;
    }
    if (line < firstLine) return out;

    const auto scanLineCommentToEol = [&](std::size_t start) {
        const std::size_t eol = text.find('\n', start);
        const std::size_t end = eol == std::string_view::npos ? text.size() : eol;
        emitSpan(out, text, start, end, line, start - lineStart, StyleId::Comment, firstLine, lastLine);
        i = end;
    };

    while (i < text.size()) {
        if (line > lastLine) break;
        const char c = text[i];

        if (c == '\n') {
            ++i;
            ++line;
            lineStart = i;
            continue;
        }
        if (isSpace(c)) {
            ++i;
            continue;
        }

        // ---- comments ----------------------------------------------------
        if (traits.remComments) {
            const std::size_t remain = text.size() - i;
            const std::string_view rest = text.substr(i, remain > 3 ? 3 : remain);
            if (rest.size() >= 3 && (rest.substr(0, 3) == "REM" || rest.substr(0, 3) == "rem") &&
                (i + 3 >= text.size() || isSpace(text[i + 3]))) {
                scanLineCommentToEol(i);
                continue;
            }
            if (c == ':' && i + 1 < text.size() && text[i + 1] == ':') {
                scanLineCommentToEol(i);
                continue;
            }
        }
        if (traits.lineSlashSlash && c == '/' && i + 1 < text.size() && text[i + 1] == '/') {
            scanLineCommentToEol(i);
            continue;
        }
        if (traits.lineHash && c == '#') {
            // YAML / TOML: '#' starts a comment only at line start or after
            // whitespace (e.g. a URL fragment inside a scalar is not a comment).
            if (!traits.yamlTomlHash || i == lineStart || i == 0 || text[i - 1] == ' ' ||
                text[i - 1] == '\t' || text[i - 1] == '\n') {
                scanLineCommentToEol(i);
                continue;
            }
        }
        if (traits.family == Family::Lua && c == '-' && i + 1 < text.size() && text[i + 1] == '-') {
            // Lua long comment: `--` + `[` + N '=' + `[` ... `]` + N '=' + `]`.
            // The equal-sign count must be paired exactly: `--[=[ ... ]=]` closes
            // on `]=]`; a bare `--[foo` is a normal line comment (HL-R8-04 / BR-63).
            std::size_t equals = 0;
            std::size_t open = i + 2;
            bool longComment = false;
            if (open < text.size() && text[open] == '[') {
                ++open;
                while (open < text.size() && text[open] == '=') {
                    ++equals;
                    ++open;
                }
                longComment = open < text.size() && text[open] == '[';
                if (longComment) ++open;
            }
            if (longComment) {
                std::string closeToken = "]";
                closeToken.append(equals, '=');
                closeToken.push_back(']');
                const std::size_t close = text.find(closeToken, open);
                const std::size_t end =
                    close == std::string_view::npos ? text.size() : close + closeToken.size();
                emitSpan(out, text, i, end, line, i - lineStart, StyleId::Comment, firstLine, lastLine);
                for (std::size_t k = i; k < end; ++k) {
                    if (text[k] == '\n') {
                        ++line;
                        lineStart = k + 1;
                    }
                }
                i = end;
                continue;
            }
            scanLineCommentToEol(i);
            continue;
        }
        if (traits.blockCStyle && c == '/' && i + 1 < text.size() && text[i + 1] == '*') {
            const std::size_t close = text.find("*/", i + 2);
            const std::size_t end = close == std::string_view::npos ? text.size() : close + 2;
            emitSpan(out, text, i, end, line, i - lineStart, StyleId::Comment, firstLine, lastLine);
            for (std::size_t k = i; k < end; ++k) {
                if (text[k] == '\n') {
                    ++line;
                    lineStart = k + 1;
                }
            }
            i = end;
            continue;
        }
        if (traits.blockAngle && c == '<' && i + 1 < text.size() && text[i + 1] == '#') {
            const std::size_t close = text.find("#>", i + 2);
            const std::size_t end = close == std::string_view::npos ? text.size() : close + 2;
            emitSpan(out, text, i, end, line, i - lineStart, StyleId::Comment, firstLine, lastLine);
            for (std::size_t k = i; k < end; ++k) {
                if (text[k] == '\n') {
                    ++line;
                    lineStart = k + 1;
                }
            }
            i = end;
            continue;
        }

        // ---- preprocessor -------------------------------------------------
        if (traits.preprocessorHash && c == '#') {
            // Only treat '#' as a directive when nothing but whitespace precedes it.
            bool lineLeading = true;
            std::size_t back = lineStart;
            while (back < i) {
                if (!isSpace(text[back])) {
                    lineLeading = false;
                    break;
                }
                ++back;
            }
            if (lineLeading) {
                std::size_t end = i + 1;
                while (end < text.size() && (isIdentChar(text[end]) || text[end] == '#')) ++end;
                emitSpan(out, text, i, end, line, i - lineStart, StyleId::Preprocessor, firstLine, lastLine);
                i = end;
                continue;
            }
        }

        // ---- TOML sections and keys ---------------------------------------
        // Must run before the generic string scanner: a quoted key
        // (`["a]b"]`, `"a.b" = 2`) is header/key text, not a string literal,
        // and dotted keys must paint every level (TOML-R9-01/02, RAC-62/63).
        if (traits.tomlKeys) {
            const std::size_t lineEndPos = text.find('\n', i);
            const std::size_t lineEnd =
                lineEndPos == std::string_view::npos ? text.size() : lineEndPos;
            bool atLineStart = true;
            for (std::size_t k = lineStart; k < i; ++k) {
                if (!isSpace(text[k])) {
                    atLineStart = false;
                    break;
                }
            }
            if (atLineStart && c == '[') {
                const std::size_t headerEnd = scanTomlTableHeader(text, i, lineEnd);
                if (headerEnd != std::string_view::npos) {
                    // Unified section style with toml.syntax.json (`type`).
                    emitSpan(out, text, i, headerEnd, line, i - lineStart, StyleId::Type, firstLine,
                             lastLine);
                    i = headerEnd;
                    continue;
                }
            }
            if (isTomlKeyPosition(text, i, lineStart)) {
                const TomlKeyScan key = scanTomlKey(text, i, lineEnd);
                if (key.ok && key.keyEnd > i) {
                    emitSpan(out, text, i, key.keyEnd, line, i - lineStart, StyleId::Property,
                             firstLine, lastLine);
                    i = key.keyEnd;
                    continue;
                }
            }
        }

        // ---- strings ------------------------------------------------------
        // C# 逐字/原始/插值字符串（T1.1）以及 Python 三引号、JS/TS 模板串、
        // Rust 生命周期（T1.2）必须先于通用单/双引号扫描处理。
        if (traits.csharpStrings) {
            const auto consume = [&](std::size_t end, StyleId style) {
                emitSpan(out, text, i, end, line, i - lineStart, style, firstLine, lastLine);
                for (std::size_t k = i; k < end; ++k) {
                    if (text[k] == '\n') {
                        ++line;
                        lineStart = k + 1;
                    }
                }
                i = end;
            };
            if (i + 2 < text.size() && text[i] == '$' && text[i + 1] == '@' && text[i + 2] == '"') {
                consume(scanVerbatimString(text, i + 2), StyleId::String);
                continue;
            }
            if (i + 2 < text.size() && text[i] == '@' && text[i + 1] == '$' && text[i + 2] == '"') {
                consume(scanVerbatimString(text, i + 2), StyleId::String);
                continue;
            }
            if (i + 1 < text.size() && text[i] == '@' && text[i + 1] == '"') {
                consume(scanVerbatimString(text, i + 1), StyleId::String);
                continue;
            }
            // `$...` interpolated / raw strings. Dollar-sigil count is arbitrary
            // (`$"""..."""`, `$$"""..."""`) and the raw delimiter may be 3+ quotes:
            // this must run before the generic quoted scanner (HL-R8-04 / BR-63).
            std::size_t dollars = 0;
            while (i + dollars < text.size() && text[i + dollars] == '$') ++dollars;
            if (dollars > 0) {
                std::size_t quoteIndex = i + dollars;
                if (quoteIndex < text.size() && text[quoteIndex] == '@') ++quoteIndex;
                if (quoteIndex < text.size() && text[quoteIndex] == '"') {
                    std::size_t run = 0;
                    while (quoteIndex + run < text.size() && text[quoteIndex + run] == '"') ++run;
                    if (run >= 3) {
                        consume(scanRawString(text, quoteIndex), StyleId::String);
                    } else {
                        consume(scanQuoted(text, quoteIndex, false), StyleId::String);
                    }
                    continue;
                }
            }
            // Plain raw string: the `i + 2 < size` bound recognises a literal that
            // ends the document with exactly three quotes (the old `i + 3 < size`
            // missed the last character, HL-R8-04).
            if (i + 2 < text.size() && text[i] == '"' && text[i + 1] == '"' && text[i + 2] == '"') {
                consume(scanRawString(text, i), StyleId::String);
                continue;
            }
        }
        // Python string prefixes (r/f/b/u, rf/fr/br) before the quote.
        if (traits.pythonPrefixes && ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'))) {
            std::size_t prefixEnd = i;
            while (prefixEnd < text.size() && prefixEnd - i < 2 &&
                   (text[prefixEnd] == 'r' || text[prefixEnd] == 'R' || text[prefixEnd] == 'f' ||
                    text[prefixEnd] == 'F' || text[prefixEnd] == 'b' || text[prefixEnd] == 'B' ||
                    text[prefixEnd] == 'u' || text[prefixEnd] == 'U')) {
                ++prefixEnd;
            }
            if (prefixEnd > i && prefixEnd < text.size() &&
                (text[prefixEnd] == '"' || text[prefixEnd] == '\'')) {
                const char quote = text[prefixEnd];
                const bool triple = prefixEnd + 2 < text.size() && text[prefixEnd + 1] == quote &&
                                    text[prefixEnd + 2] == quote;
                std::size_t end = prefixEnd;
                if (triple) {
                    end = scanTripleQuoted(text, prefixEnd);
                } else {
                    end = scanQuoted(text, prefixEnd, false);
                }
                emitSpan(out, text, i, end, line, i - lineStart, StyleId::String, firstLine, lastLine);
                for (std::size_t k = i; k < end; ++k) {
                    if (text[k] == '\n') {
                        ++line;
                        lineStart = k + 1;
                    }
                }
                i = end;
                continue;
            }
        }
        if (traits.pythonTripleStrings && (c == '"' || c == '\'') && i + 2 < text.size() &&
            text[i + 1] == c && text[i + 2] == c) {
            const std::size_t end = scanTripleQuoted(text, i);
            emitSpan(out, text, i, end, line, i - lineStart, StyleId::String, firstLine, lastLine);
            for (std::size_t k = i; k < end; ++k) {
                if (text[k] == '\n') {
                    ++line;
                    lineStart = k + 1;
                }
            }
            i = end;
            continue;
        }
        if (traits.jsTemplateStrings && c == '`') {
            const std::size_t end = scanTemplateLiteral(text, i);
            emitSpan(out, text, i, end, line, i - lineStart, StyleId::String, firstLine, lastLine);
            for (std::size_t k = i; k < end; ++k) {
                if (text[k] == '\n') {
                    ++line;
                    lineStart = k + 1;
                }
            }
            i = end;
            continue;
        }
        if (traits.rustLifetimes && c == '\'' && isRustLifetime(text, i)) {
            std::size_t end = i + 2;
            while (end < text.size() && (asciiIsAlnum(text[end]) || text[end] == '_')) ++end;
            emitSpan(out, text, i, end, line, i - lineStart, StyleId::Type, firstLine, lastLine);
            i = end;
            continue;
        }
        if (traits.goRawStrings && c == '`') {
            std::size_t end = i + 1;
            while (end < text.size() && text[end] != '`') ++end;
            if (end < text.size()) ++end;
            emitSpan(out, text, i, end, line, i - lineStart, StyleId::String, firstLine, lastLine);
            for (std::size_t k = i; k < end; ++k) {
                if (text[k] == '\n') {
                    ++line;
                    lineStart = k + 1;
                }
            }
            i = end;
            continue;
        }
        // TOML strings: literal `'...'`/`'''...'''` never honour backslash
        // escapes; basic `"..."`/`"""..."""` do. Multi-line strings accept the
        // 3-5 quote closing run (TOML-R9-01 / BR-71 / RAC-62).
        if (traits.tomlStrings && (c == '"' || c == '\'')) {
            const bool triple = i + 2 < text.size() && text[i + 1] == c && text[i + 2] == c;
            std::size_t stringEnd = 0;
            if (triple) {
                stringEnd = c == '"' ? scanTomlMultilineBasic(text, i) : scanTomlMultilineLiteral(text, i);
            } else {
                stringEnd = c == '"' ? scanTomlBasicString(text, i) : scanTomlLiteralString(text, i);
            }
            emitSpan(out, text, i, stringEnd, line, i - lineStart, StyleId::String, firstLine, lastLine);
            for (std::size_t k = i; k < stringEnd; ++k) {
                if (text[k] == '\n') {
                    ++line;
                    lineStart = k + 1;
                }
            }
            i = stringEnd;
            continue;
        }
        if (c == '"' || c == '\'') {
            const char quote = c;
            std::size_t end = i + 1;
            bool closed = false;
            while (end < text.size()) {
                const char sc = text[end];
                if (sc == '\\' && end + 1 < text.size()) {
                    end += 2;
                    continue;
                }
                if (sc == quote) {
                    end += 1;
                    closed = true;
                    break;
                }
                if (sc == '\n') break;  // unterminated: stop at EOL
                ++end;
            }
            (void)closed;
            StyleId style = StyleId::String;
            if (traits.jsonKeys) {
                std::size_t next = skipSpace(text, end);
                if (next < text.size() && text[next] == ':') style = StyleId::Property;
            }
            emitSpan(out, text, i, end, line, i - lineStart, style, firstLine, lastLine);
            i = end;
            continue;
        }
        if (traits.luaLongBrackets && c == '[' && i + 1 < text.size() &&
            (text[i + 1] == '[' || text[i + 1] == '=')) {
            // [[ ... ]] / [==[ ... ]==]
            std::size_t equals = 0;
            std::size_t open = i + 1;
            while (open < text.size() && text[open] == '=') {
                ++equals;
                ++open;
            }
            if (open < text.size() && text[open] == '[') {
                std::string closeToken = "]";
                closeToken.append(equals, '=');
                closeToken.push_back(']');
                const std::size_t close = text.find(closeToken, open + 1);
                const std::size_t end = close == std::string_view::npos ? text.size() : close + closeToken.size();
                emitSpan(out, text, i, end, line, i - lineStart, StyleId::String, firstLine, lastLine);
                for (std::size_t k = i; k < end; ++k) {
                    if (text[k] == '\n') {
                        ++line;
                        lineStart = k + 1;
                    }
                }
                i = end;
                continue;
            }
        }

        // Python decorators (@decorator / @module.decorator).
        if (traits.pythonDecorators && c == '@' && (i == lineStart || isSpace(text[i - 1])) &&
            i + 1 < text.size() && (asciiIsUpper(text[i + 1]) || asciiIsLower(text[i + 1]) ||
                                    text[i + 1] == '_')) {
            std::size_t end = i + 1;
            while (end < text.size()) {
                const char dc = text[end];
                if (asciiIsAlnum(dc) || dc == '_' || dc == '.') {
                    ++end;
                    continue;
                }
                break;
            }
            emitSpan(out, text, i, end, line, i - lineStart, StyleId::Attribute, firstLine, lastLine);
            i = end;
            continue;
        }

        // ---- TOML temporal values / special floats -----------------------
        // ISO-8601 date/times must not be shredded into number fragments and
        // `inf`/`nan`/`+inf`/`-nan` are numbers, not variables (TOML-R9-02).
        if (traits.tomlStrings) {
            const std::size_t lineEndPos = text.find('\n', i);
            const std::size_t lineEnd =
                lineEndPos == std::string_view::npos ? text.size() : lineEndPos;
            if (asciiIsDigit(c)) {
                const std::size_t temporalEnd = scanTomlTemporal(text, i, lineEnd);
                // TOML-R10-01 / T0.1: never trust the scanner alone - a npos
                // (SIZE_MAX) end must not reach emitSpan(), and the token may
                // never leave the current line.
                if (temporalEnd != std::string_view::npos && temporalEnd > i &&
                    temporalEnd <= lineEnd) {
                    emitSpan(out, text, i, temporalEnd, line, i - lineStart, StyleId::String,
                             firstLine, lastLine);
                    i = temporalEnd;
                    continue;
                }
            }
            if (c == '+' || c == '-') {
                if (matchesTomlSpecialFloat(text, i + 1, lineEnd)) {
                    emitSpan(out, text, i, i + 4, line, i - lineStart, StyleId::Number, firstLine,
                             lastLine);
                    i += 4;
                    continue;
                }
            } else if (matchesTomlSpecialFloat(text, i, lineEnd)) {
                emitSpan(out, text, i, i + 3, line, i - lineStart, StyleId::Number, firstLine,
                         lastLine);
                i += 3;
                continue;
            }
        }

        // ---- YAML keys & sections ----------------------------------------
        if (traits.yamlKeys) {
            bool atLineStart = true;
            for (std::size_t k = lineStart; k < i; ++k) {
                if (!isSpace(text[k])) {
                    atLineStart = false;
                    break;
                }
            }
            if (atLineStart) {
                const std::size_t lineEndPos = text.find('\n', i);
                const std::size_t lineEnd = lineEndPos == std::string_view::npos ? text.size() : lineEndPos;
                std::size_t keyStart = i;
                if (c == '-') keyStart = skipSpace(text, i + 1);
                const std::size_t separatorPos = text.find(':', keyStart);
                bool separatorBoundaryOk = true;
                if (separatorPos != std::string_view::npos && separatorPos < lineEnd) {
                    // YAML only allows `key: value` / `key:`; `https://x` is not a key.
                    const std::size_t after = separatorPos + 1;
                    separatorBoundaryOk = after >= lineEnd || isSpace(text[after]);
                }
                if (separatorBoundaryOk && keyStart < lineEnd && separatorPos != std::string_view::npos &&
                    separatorPos < lineEnd) {
                    std::size_t keyEnd = separatorPos;
                    while (keyEnd > keyStart && isSpace(text[keyEnd - 1])) --keyEnd;
                    if (keyEnd > keyStart) {
                        bool plainKey = true;
                        for (std::size_t k = keyStart; k < keyEnd; ++k) {
                            const char kc = text[k];
                            if (!(asciiIsAlnum(kc) || kc == '_' || kc == '-' || kc == '.' || kc == '"' ||
                                  kc == '\'' || kc == ' ' || kc == '/')) {
                                plainKey = false;
                                break;
                            }
                        }
                        if (plainKey) {
                            emitSpan(out, text, keyStart, keyEnd, line, keyStart - lineStart,
                                     StyleId::Property, firstLine, lastLine);
                            i = keyEnd;
                            continue;
                        }
                    }
                }
            }
        }

        // ---- numbers ------------------------------------------------------
        if (asciiIsDigit(c)) {
            std::size_t end = i + 1;
            while (end < text.size()) {
                const char nc = text[end];
                if (asciiIsAlnum(nc) || nc == '_' || nc == '.') {
                    ++end;
                    continue;
                }
                if ((nc == '+' || nc == '-') && end > i &&
                    (text[end - 1] == 'e' || text[end - 1] == 'E') &&
                    !(i + 1 < end && (text[i + 1] == 'x' || text[i + 1] == 'X'))) {
                    ++end;
                    continue;
                }
                break;
            }
            emitSpan(out, text, i, end, line, i - lineStart, StyleId::Number, firstLine, lastLine);
            i = end;
            continue;
        }

        // ---- variables (PowerShell / JS / C#) ----------------------------
        if (traits.dollarVariables && c == '$' && i + 1 < text.size() && isIdentStart(text[i + 1])) {
            std::size_t end = i + 2;
            while (end < text.size() && isIdentChar(text[end])) ++end;
            emitSpan(out, text, i, end, line, i - lineStart, StyleId::Variable, firstLine, lastLine);
            i = end;
            continue;
        }

        // ---- identifiers --------------------------------------------------
        if (isIdentStart(c)) {
            std::size_t end = i + 1;
            while (end < text.size() && isIdentChar(text[end])) ++end;
            const std::string_view word = text.substr(i, end - i);
            emitSpan(out, text, i, end, line, i - lineStart,
                     classifyIdentifier(word, language, text, end), firstLine, lastLine);
            i = end;
            continue;
        }

        // ---- punctuation / operators -------------------------------------
        if (isBracketChar(c) || c == ';' || c == ',' || c == '.') {
            emitSpan(out, text, i, i + 1, line, i - lineStart, StyleId::Punctuation, firstLine, lastLine);
            ++i;
            continue;
        }
        if (isOperatorChar(c)) {
            std::size_t end = i + 1;
            while (end < text.size() && end - i < 3 && isOperatorChar(text[end])) ++end;
            emitSpan(out, text, i, end, line, i - lineStart, StyleId::Operator, firstLine, lastLine);
            i = end;
            continue;
        }
        ++i;
    }
    return out;
}

}  // namespace

std::vector<StyledSpan> HighlightMapper::lexicalHighlights(std::string_view text, LanguageId language,
                                                           Size firstLine, Size lastLine) {
    // Languages without a Tree-sitter grammar may still have declarative rules
    // (resources/syntaxes/<id>.syntax.json) - route them to the rule engine.
    // Shell keeps its Tree-sitter grammar for the main path but its lexical
    // fallback (degraded/large files, viewport base layer) must also honour
    // ${VAR} / $(cmd) / heredocs, so it is routed to the rule engine as well
    // (HL-R8-04 / BR-63).
    if (SyntaxRuleEngine::hasRules(language) &&
        (!TsEngine::grammarAvailable(language) || language == LanguageId::Shell)) {
        const Size lineCount = lastLine >= firstLine ? lastLine - firstLine + 1 : 0;
        return SyntaxRuleEngine::instance().highlight(text, language, firstLine, lineCount);
    }
    return scanLexicalText(text, language, firstLine, lastLine);
}

std::vector<StyledSpan> HighlightMapper::lexicalHighlightsNoRules(std::string_view text,
                                                                  LanguageId language, Size firstLine,
                                                                  Size lastLine) {
    return scanLexicalText(text, language, firstLine, lastLine);
}

}  // namespace npide
