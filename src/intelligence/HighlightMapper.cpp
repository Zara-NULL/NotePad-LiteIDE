// SPDX-License-Identifier: MIT
// Capture-name -> StyleId mapping and the local lexical fallback highlighter
// (W3.2 / FR-07 / CON-07).
#include "intelligence/HighlightMapper.hpp"

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

#include "intelligence/LanguageData.hpp"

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
    {"macro", StyleId::Macro},

    {"type", StyleId::Type},
    {"type.builtin", StyleId::Type},
    {"type.parameter", StyleId::Type},
    {"constructor", StyleId::Type},

    {"string", StyleId::String},
    {"string.escape", StyleId::String},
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
            traits.preprocessorHash = language == LanguageId::C || language == LanguageId::Cpp;
            traits.dollarVariables = language == LanguageId::JavaScript ||
                                     language == LanguageId::TypeScript ||
                                     language == LanguageId::CSharp;
            traits.jsonKeys = language == LanguageId::CSharp;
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
        case LanguageId::Python:
        case LanguageId::Yaml:
        case LanguageId::Toml:
            traits.family = Family::Hash;
            traits.lineHash = true;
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

// Emits one styled span; multi-line tokens are split per line so the renderer
// always receives well formed (line, startColumn, endColumn) triples.
void emitSpan(std::vector<StyledSpan>& out, std::string_view text, std::size_t start,
              std::size_t end, std::size_t line, std::size_t column, StyleId style,
              std::size_t firstLine, std::size_t lastLine) {
    if (style == StyleId::Plain || start >= end) return;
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

StyleId classifyIdentifier(std::string_view word, LanguageId language, std::string_view text,
                           std::size_t afterWord) {
    if (langdata::isKeyword(language, word)) return StyleId::Keyword;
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
    bool fenced = false;
    std::size_t i = 0;
    while (i <= text.size()) {
        const std::size_t lineEnd = text.find('\n', i);
        const std::size_t end = lineEnd == std::string_view::npos ? text.size() : lineEnd;
        const std::string_view lineText = text.substr(i, end - i);
        std::size_t contentStart = 0;
        while (contentStart < lineText.size() && isSpace(lineText[contentStart])) ++contentStart;
        if (line >= firstLine && line <= lastLine) {
            const std::string_view trimmed = lineText.substr(contentStart);
            const std::size_t absoluteLineStart = lineStart;
            if (trimmed.size() >= 3 && (trimmed.substr(0, 3) == "```" || trimmed.substr(0, 3) == "~~~")) {
                emitSpan(out, text, absoluteLineStart + contentStart, absoluteLineStart + lineText.size(),
                         line, contentStart, StyleId::Punctuation, firstLine, lastLine);
                fenced = !fenced;
            } else if (fenced) {
                emitSpan(out, text, absoluteLineStart, absoluteLineStart + lineText.size(), line, 0,
                         StyleId::String, firstLine, lastLine);
            } else if (!trimmed.empty() && trimmed.front() == '#') {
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

std::vector<StyledSpan> HighlightMapper::lexicalHighlights(std::string_view text, LanguageId language,
                                                           Size firstLine, Size lastLine) {
    std::vector<StyledSpan> out;
    const LexerTraits traits = traitsFor(language);
    if (traits.family == Family::None || text.empty()) return out;
    if (firstLine > lastLine) return out;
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
            scanLineCommentToEol(i);
            continue;
        }
        if (traits.family == Family::Lua && c == '-' && i + 1 < text.size() && text[i + 1] == '-') {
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
        if (traits.family == Family::Lua && c == '-' && i + 2 < text.size() && text[i + 1] == '-' &&
            text[i + 2] == '[') {
            // --[[ ... ]] block comment
            const std::size_t close = text.find("]]", i + 3);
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

        // ---- strings ------------------------------------------------------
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

}  // namespace npide
