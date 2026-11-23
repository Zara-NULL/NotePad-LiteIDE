// SPDX-License-Identifier: MIT
// L0 safe micro-corrections and L1 diagnostic driven Quick Fixes
// (FR-12 / SB-D01 / RED-10). Every fix is emitted as TextEdit list so the
// caller can apply it as ONE undo group; destructive rewrites carry
// requiresPreview = true.
#include "intelligence/AutoFixEngine.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "core/LanguageId.hpp"
#include "core/Types.hpp"
#include "intelligence/Types.hpp"

#pragma warning(push)
#pragma warning(disable : 4244 4267 4456 4458 4459 4611 4820)
#include <nlohmann/json.hpp>
#pragma warning(pop)

namespace npide {
namespace {

bool isWordChar(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
}

bool isSpaceChar(char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\f' || c == '\v'; }

bool isAutoCloseLanguage(LanguageId language) {
    switch (language) {
        case LanguageId::C:
        case LanguageId::Cpp:
        case LanguageId::Lua:
        case LanguageId::Json:
        case LanguageId::Jsonc:
        case LanguageId::CMake:
        case LanguageId::PowerShell:
        case LanguageId::Rust:
        case LanguageId::Go:
        case LanguageId::CSharp:
        case LanguageId::JavaScript:
        case LanguageId::TypeScript:
        case LanguageId::Python:
            return true;
        default:
            return false;
    }
}

bool isBraceLanguage(LanguageId language) {
    return language == LanguageId::C || language == LanguageId::Cpp || language == LanguageId::Rust ||
           language == LanguageId::Go || language == LanguageId::CSharp || language == LanguageId::JavaScript ||
           language == LanguageId::TypeScript || language == LanguageId::Json ||
           language == LanguageId::Jsonc;
}

char32_t closerFor(char32_t opening) {
    switch (opening) {
        case U'(':
            return U')';
        case U'[':
            return U']';
        case U'{':
            return U'}';
        case U'"':
            return U'"';
        case U'\'':
            return U'\'';
        default:
            return 0;
    }
}

bool isOpeningChar(char32_t ch) {
    return ch == U'(' || ch == U'[' || ch == U'{' || ch == U'"' || ch == U'\'';
}

Caret caretAtOffset(std::string_view text, Size offset) {
    Caret caret;
    Position position;
    const Size limit = std::min(offset, text.size());
    for (Size i = 0; i < limit; ++i) {
        if (text[i] == '\n') {
            ++position.line;
            position.column = 0;
        } else {
            ++position.column;
        }
    }
    caret.position = position;
    caret.anchor = position;
    return caret;
}

Size lineStartOf(std::string_view text, Size offset) {
    Size position = std::min(offset, text.size());
    while (position > 0 && text[position - 1] != '\n') --position;
    return position;
}

Size lineEndOf(std::string_view text, Size offset) {
    Size position = std::min(offset, text.size());
    while (position < text.size() && text[position] != '\n' && text[position] != '\r') ++position;
    return position;
}

std::string leadingWhitespace(std::string_view line) {
    std::string result;
    for (const char c : line) {
        if (c == ' ' || c == '\t') {
            result.push_back(c);
        } else {
            break;
        }
    }
    return result;
}

std::string indentUnit(int tabSize, bool insertSpaces) {
    if (tabSize <= 0) tabSize = 4;
    if (!insertSpaces) return "\t";
    return std::string(static_cast<std::size_t>(tabSize), ' ');
}

bool endsWithWord(std::string_view text, std::string_view word) {
    if (text.size() < word.size()) return false;
    if (text.substr(text.size() - word.size()) != word) return false;
    if (text.size() == word.size()) return true;
    return !isWordChar(text[text.size() - word.size() - 1]);
}

bool startsWithWord(std::string_view text, std::string_view word) {
    if (text.size() < word.size()) return false;
    if (text.substr(0, word.size()) != word) return false;
    if (text.size() == word.size()) return true;
    return !isWordChar(text[word.size()]);
}

std::string_view trimmedRight(std::string_view text) {
    while (!text.empty() && (isSpaceChar(text.back()) || text.back() == '\n')) text.remove_suffix(1);
    return text;
}

// Lua block opener detection on the current line.
bool luaLineOpensBlock(std::string_view line) {
    const std::string_view trimmed = trimmedRight(line);
    if (trimmed.empty()) return false;
    for (const std::string_view word : {"then", "do", "repeat", "else"}) {
        if (endsWithWord(trimmed, word)) return true;
    }
    std::size_t start = trimmed.find_first_not_of(" \t");
    if (start == std::string_view::npos) start = 0;
    const std::string_view body = trimmed.substr(start);
    if (startsWithWord(body, "function") || startsWithWord(body, "local")) {
        if (body.find("function") != std::string_view::npos) return true;
    }
    return false;
}

bool luaLineClosesBlock(std::string_view line) {
    std::string_view body = line;
    while (!body.empty() && (body.front() == ' ' || body.front() == '\t')) body.remove_prefix(1);
    for (const std::string_view word : {"end", "else", "elseif", "until"}) {
        if (startsWithWord(body, word)) return true;
    }
    return false;
}

// Rewrites the current line's leading whitespace to `indent` for "end" style
// alignment after a newline.
struct IndentResult {
    std::string indent;
    bool outdented = false;
};

IndentResult computeNewIndent(std::string_view text, Size lineStart, Size caret, LanguageId language,
                              const AutoFixSettings& settings) {
    const std::string unit = indentUnit(settings.tabSize, settings.insertSpaces);
    const std::string_view line = text.substr(lineStart, std::min(caret, text.size()) - lineStart);
    IndentResult result;
    result.indent = leadingWhitespace(line);
    const std::string_view body = trimmedRight(line);
    std::string_view trimmedBody = body;
    while (!trimmedBody.empty() && (trimmedBody.front() == ' ' || trimmedBody.front() == '\t')) {
        trimmedBody.remove_prefix(1);
    }
    if (language == LanguageId::Lua) {
        if (settings.completeLuaBlocks && luaLineOpensBlock(line)) {
            result.indent += unit;
        } else if (settings.completeLuaBlocks && luaLineClosesBlock(trimmedBody)) {
            if (result.indent.size() >= unit.size()) {
                result.indent.resize(result.indent.size() - unit.size());
                result.outdented = true;
            }
        }
        return result;
    }
    if (isBraceLanguage(language)) {
        if (!trimmedBody.empty() && trimmedBody.back() == '{') {
            result.indent += unit;
        } else if (!trimmedBody.empty() && trimmedBody.front() == '}') {
            if (result.indent.size() >= unit.size()) {
                result.indent.resize(result.indent.size() - unit.size());
                result.outdented = true;
            }
        }
        return result;
    }
    if (language == LanguageId::CMake || language == LanguageId::PowerShell) {
        const std::string_view lower = trimmedBody;
        for (const std::string_view word : {"if", "function", "foreach", "while", "macro", "switch"}) {
            if (startsWithWord(lower, word)) {
                result.indent += unit;
                return result;
            }
        }
        for (const std::string_view word : {"endif", "endfunction", "endforeach", "endwhile", "endmacro",
                                            "endswitch"}) {
            if (startsWithWord(lower, word) && result.indent.size() >= unit.size()) {
                result.indent.resize(result.indent.size() - unit.size());
                result.outdented = true;
                return result;
            }
        }
    }
    return result;
}

Size documentEndForInsert(std::string_view text) { return text.size(); }

}  // namespace

AutoFixEngine::AutoFixEngine(AutoFixSettings settings)
    : settings_(settings) {}

void AutoFixEngine::setSettings(const AutoFixSettings& settings) { settings_ = settings; }

const AutoFixSettings& AutoFixEngine::settings() const { return settings_; }

std::optional<MicroEdit> AutoFixEngine::onCharacterTyped(std::string_view text, Size caretOffset,
                                                         char32_t typedChar,
                                                         LanguageId language) const {
    if (!settings_.autoCloseBrackets || !isAutoCloseLanguage(language)) return std::nullopt;
    if (typedChar > 0x7F || caretOffset > text.size()) return std::nullopt;
    // Never touch IME composition / CJK input: only ASCII structural chars.
    const char typed = static_cast<char>(typedChar);

    if (settings_.skipClosingChar && (typed == ')' || typed == ']' || typed == '}' || typed == '"' ||
                                      typed == '\'')) {
        if (caretOffset < text.size() && text[caretOffset] == typed) {
            MicroEdit edit;
            edit.caretAfter = caretAtOffset(text, caretOffset + 1);
            edit.coalesceWithTyping = false;
            return edit;
        }
        if (typed == '"' || typed == '\'') return std::nullopt;
        return std::nullopt;
    }

    if (!isOpeningChar(typedChar)) return std::nullopt;
    if (typed == '{' && !isBraceLanguage(language) && language != LanguageId::Lua) return std::nullopt;
    if (typed == '\'' && caretOffset > 0 && isWordChar(text[caretOffset - 1])) return std::nullopt;
    if (typed == '"' && caretOffset > 0 && text[caretOffset - 1] == '\\') return std::nullopt;

    const char32_t closer = closerFor(typedChar);
    if (closer == 0) return std::nullopt;
    const std::string replacement = std::string(1, typed) + std::string(1, static_cast<char>(closer));
    MicroEdit edit;
    edit.edits.push_back(TextEdit{caretOffset, 0, replacement});
    Caret caret = caretAtOffset(text, caretOffset);
    caret.position.column += 1;  // the typed ASCII character widens the line
    caret.anchor = caret.position;
    edit.caretAfter = caret;
    return edit;
}

std::optional<MicroEdit> AutoFixEngine::onBackspace(std::string_view text, Size caretOffset,
                                                    LanguageId language) const {
    if (!settings_.autoCloseBrackets || !isAutoCloseLanguage(language)) return std::nullopt;
    if (caretOffset == 0 || caretOffset >= text.size()) return std::nullopt;
    const char previous = text[caretOffset - 1];
    const char current = text[caretOffset];
    if (closerFor(static_cast<char32_t>(previous)) != static_cast<char32_t>(current)) return std::nullopt;
    MicroEdit edit;
    edit.edits.push_back(TextEdit{caretOffset - 1, 2, std::string()});
    edit.caretAfter = caretAtOffset(text, caretOffset - 1);
    return edit;
}

std::optional<MicroEdit> AutoFixEngine::onEnter(std::string_view text, Size caretOffset,
                                                LanguageId language) const {
    if (!settings_.smartIndent || caretOffset > text.size()) return std::nullopt;
    if (!isAutoCloseLanguage(language) && language != LanguageId::Markdown) return std::nullopt;
    const Size lineStart = lineStartOf(text, caretOffset);
    IndentResult indent = computeNewIndent(text, lineStart, caretOffset, language, settings_);

    MicroEdit edit;
    // When the cursor sits at the end of an opening line whose only remaining
    // token is a closing brace, open the block and put the brace on its own
    // correctly indented line.
    Size next = caretOffset;
    while (next < text.size() && (text[next] == ' ' || text[next] == '\t')) ++next;
    const Size lineEnd = lineEndOf(text, lineStart);
    const bool beforeClosingBrace = next < text.size() && text[next] == '}' && isBraceLanguage(language) &&
                                    (lineEnd == 0 || next + 1 == lineEnd);
    if (beforeClosingBrace) {
        const std::string baseIndent = leadingWhitespace(text.substr(lineStart, caretOffset - lineStart));
        const std::string insertion = "\n" + indent.indent + "\n" + baseIndent;
        edit.edits.push_back(TextEdit{caretOffset, 0, insertion});
        Caret after = caretAtOffset(text, caretOffset);
        after.position.line = after.position.line + 1;
        after.position.column = indent.indent.size();
        after.anchor = after.position;
        edit.caretAfter = after;
        return edit;
    }
    const std::string insertion = "\n" + indent.indent;
    edit.edits.push_back(TextEdit{caretOffset, 0, insertion});
    const Caret base = caretAtOffset(text, caretOffset);
    Caret after = base;
    after.position.line = base.position.line + 1;
    after.position.column = indent.indent.size();
    after.anchor = after.position;
    edit.caretAfter = after;
    return edit;
}

std::vector<QuickFix> AutoFixEngine::quickFixesFor(std::string_view text, LanguageId language,
                                                   const std::vector<Diagnostic>& diagnostics,
                                                   Size caretOffset) const {
    std::vector<QuickFix> fixes;
    const bool isJson = language == LanguageId::Json || language == LanguageId::Jsonc;
    bool hasMissingSemicolon = false;
    bool hasMissingEnd = false;
    bool hasUnclosedBracket = false;
    for (const Diagnostic& diagnostic : diagnostics) {
        if (diagnostic.severity != Severity::Error) continue;
        const std::string_view message = diagnostic.message;
        if (diagnostic.code == "missing-semicolon" || message.find("缺少 ';'") != std::string_view::npos) {
            hasMissingSemicolon = true;
        }
        if (diagnostic.code == "missing-keyword" ||
            (message.find("缺少 'end'") != std::string_view::npos)) {
            hasMissingEnd = true;
        }
        if (diagnostic.code == "unclosed-bracket" || message.find("括号未闭合") != std::string_view::npos) {
            hasUnclosedBracket = true;
        }
    }
    if (isJson) {
        std::vector<QuickFix> jsonQuickFixes = jsonFixes(text, diagnostics);
        for (QuickFix& fix : jsonQuickFixes) fixes.push_back(std::move(fix));
        (void)caretOffset;
        return fixes;
    }
    if (hasMissingSemicolon && (language == LanguageId::Cpp || language == LanguageId::C ||
                                language == LanguageId::Rust || language == LanguageId::CSharp)) {
        // Insert ';' at the end of every affected line.
        std::vector<TextEdit> edits;
        for (const Diagnostic& diagnostic : diagnostics) {
            const bool relevant = diagnostic.code == "missing-semicolon" ||
                                  diagnostic.message.find("缺少 ';'") != std::string_view::npos;
            if (!relevant) continue;
            Size offset = 0;
            const Size line = diagnostic.range.start.line;
            for (Size i = 0; i < line && offset < text.size(); ++i) {
                const Size eol = text.find('\n', offset);
                if (eol == std::string_view::npos) {
                    offset = text.size();
                    break;
                }
                offset = eol + 1;
            }
            const Size lineEnd = lineEndOf(text, offset);
            Size insert = lineEnd;
            while (insert > offset && (text[insert - 1] == ' ' || text[insert - 1] == '\t')) --insert;
            if (insert > offset && text[insert - 1] != ';') {
                edits.push_back(TextEdit{insert, 0, ";"});
            }
        }
        if (!edits.empty()) {
            QuickFix fix;
            fix.id = "insert-semicolon";
            fix.title = "插入缺失的 ';'";
            fix.kind = "quickfix";
            fix.edits = std::move(edits);
            fix.requiresPreview = false;
            fix.severity = Severity::Error;
            fix.source = "tree-sitter";
            fixes.push_back(std::move(fix));
        }
    }
    if (hasMissingEnd && language == LanguageId::Lua) {
        QuickFix fix;
        fix.id = "insert-end";
        fix.title = "补全缺失的 'end'";
        fix.kind = "quickfix";
        std::string insertion;
        if (text.empty() || text.back() == '\n') {
            insertion = "end\n";
        } else {
            insertion = "\nend\n";
        }
        fix.edits.push_back(TextEdit{documentEndForInsert(text), 0, insertion});
        fix.requiresPreview = false;
        fix.severity = Severity::Error;
        fix.source = "tree-sitter";
        fixes.push_back(std::move(fix));
    }
    if (hasUnclosedBracket && (language == LanguageId::Cpp || language == LanguageId::C)) {
        std::vector<char> stack;
        bool inString = false;
        char quote = '\0';
        bool inLineComment = false;
        bool inBlockComment = false;
        const std::string_view source = text;
        for (Size i = 0; i < source.size(); ++i) {
            const char c = source[i];
            if (inLineComment) {
                if (c == '\n') inLineComment = false;
                continue;
            }
            if (inBlockComment) {
                if (c == '*' && i + 1 < source.size() && source[i + 1] == '/') {
                    inBlockComment = false;
                    ++i;
                }
                continue;
            }
            if (inString) {
                if (c == '\\') {
                    ++i;
                } else if (c == quote) {
                    inString = false;
                }
                continue;
            }
            if (c == '/' && i + 1 < source.size() && source[i + 1] == '/') {
                inLineComment = true;
                ++i;
                continue;
            }
            if (c == '/' && i + 1 < source.size() && source[i + 1] == '*') {
                inBlockComment = true;
                ++i;
                continue;
            }
            if (c == '"' || c == '\'') {
                inString = true;
                quote = c;
                continue;
            }
            if (c == '(' || c == '[' || c == '{') {
                stack.push_back(c);
            } else if ((c == ')' || c == ']' || c == '}') && !stack.empty()) {
                const char open = stack.back();
                if ((open == '(' && c == ')') || (open == '[' && c == ']') || (open == '{' && c == '}')) {
                    stack.pop_back();
                }
            }
        }
        if (!stack.empty()) {
            std::string closers;
            for (auto it = stack.rbegin(); it != stack.rend(); ++it) {
                if (*it == '(') closers.push_back(')');
                if (*it == '[') closers.push_back(']');
                if (*it == '{') closers.push_back('}');
            }
            QuickFix fix;
            fix.id = "close-brackets";
            fix.title = "补全未闭合的括号";
            fix.kind = "quickfix";
            const std::string insertion = (text.empty() || text.back() == '\n') ? closers + "\n" : "\n" + closers + "\n";
            fix.edits.push_back(TextEdit{documentEndForInsert(text), 0, insertion});
            fix.requiresPreview = false;
            fix.severity = Severity::Error;
            fix.source = "tree-sitter";
            fixes.push_back(std::move(fix));
        }
    }
    return fixes;
}

std::vector<TextEdit> AutoFixEngine::trailingWhitespaceEdits(std::string_view text) const {
    std::vector<TextEdit> edits;
    Size lineStart = 0;
    while (lineStart <= text.size()) {
        const Size eol = text.find('\n', lineStart);
        const Size lineEnd = eol == std::string_view::npos ? text.size() : eol;
        Size trimmed = lineEnd;
        while (trimmed > lineStart && (text[trimmed - 1] == ' ' || text[trimmed - 1] == '\t')) --trimmed;
        if (trimmed < lineEnd) {
            edits.push_back(TextEdit{trimmed, lineEnd - trimmed, std::string()});
        }
        if (eol == std::string_view::npos) break;
        lineStart = eol + 1;
    }
    return edits;
}

std::vector<QuickFix> AutoFixEngine::jsonFixes(std::string_view text,
                                               const std::vector<Diagnostic>& diagnostics) const {
    std::vector<QuickFix> fixes;
    (void)diagnostics;
    // 1. Trailing commas: ',' followed by whitespace and '}' / ']'.
    std::vector<TextEdit> commaEdits;
    bool inString = false;
    for (Size i = 0; i < text.size(); ++i) {
        const char c = text[i];
        if (inString) {
            if (c == '\\') {
                ++i;
            } else if (c == '"') {
                inString = false;
            }
            continue;
        }
        if (c == '"') {
            inString = true;
            continue;
        }
        if (c != ',') continue;
        Size next = i + 1;
        while (next < text.size() && (isSpaceChar(text[next]) || text[next] == '\n')) ++next;
        if (next < text.size() && (text[next] == '}' || text[next] == ']')) {
            commaEdits.push_back(TextEdit{i, 1, std::string()});
        }
    }
    if (!commaEdits.empty()) {
        QuickFix fix;
        fix.id = "json-remove-trailing-comma";
        fix.title = "移除 JSON 尾随逗号";
        fix.kind = "quickfix";
        fix.edits = std::move(commaEdits);
        fix.requiresPreview = false;
        fix.severity = Severity::Error;
        fix.source = "tree-sitter";
        fixes.push_back(std::move(fix));
    }

    // 2. Unclosed braces / brackets: append the missing closers.
    std::vector<char> stack;
    char quote = '\0';
    bool stringMode = false;
    for (Size i = 0; i < text.size(); ++i) {
        const char c = text[i];
        if (stringMode) {
            if (c == '\\') {
                ++i;
            } else if (c == quote) {
                stringMode = false;
            }
            continue;
        }
        if (c == '"' || c == '\'') {
            stringMode = true;
            quote = c;
            continue;
        }
        if (c == '{' || c == '[') {
            stack.push_back(c);
        } else if ((c == '}' || c == ']') && !stack.empty()) {
            const char open = stack.back();
            if ((open == '{' && c == '}') || (open == '[' && c == ']')) stack.pop_back();
        }
    }
    if (!stack.empty()) {
        std::string closers;
        for (auto it = stack.rbegin(); it != stack.rend(); ++it) closers.push_back(*it == '{' ? '}' : ']');
        QuickFix fix;
        fix.id = "json-close-brackets";
        fix.title = "补全未闭合的 JSON 括号";
        fix.kind = "quickfix";
        fix.edits.push_back(TextEdit{text.size(), 0, "\n" + closers + "\n"});
        fix.requiresPreview = false;
        fix.severity = Severity::Error;
        fix.source = "tree-sitter";
        fixes.push_back(std::move(fix));
    }

    // 3. Unterminated strings: append the quote at the end of the offending line.
    std::vector<TextEdit> quoteEdits;
    {
        Size lineStart = 0;
        while (lineStart <= text.size()) {
            const Size eol = text.find('\n', lineStart);
            const Size lineEnd = eol == std::string_view::npos ? text.size() : eol;
            char currentQuote = '\0';
            bool open = false;
            for (Size i = lineStart; i < lineEnd; ++i) {
                const char c = text[i];
                if (open) {
                    if (c == '\\') {
                        ++i;
                    } else if (c == currentQuote) {
                        open = false;
                    }
                } else if (c == '"') {
                    open = true;
                    currentQuote = c;
                }
            }
            if (open && lineEnd > lineStart) {
                quoteEdits.push_back(TextEdit{lineEnd, 0, std::string(1, currentQuote)});
            }
            if (eol == std::string_view::npos) break;
            lineStart = eol + 1;
        }
    }
    if (!quoteEdits.empty()) {
        QuickFix fix;
        fix.id = "json-close-string";
        fix.title = "补全未闭合的 JSON 字符串";
        fix.kind = "quickfix";
        fix.edits = std::move(quoteEdits);
        fix.requiresPreview = false;
        fix.severity = Severity::Error;
        fix.source = "tree-sitter";
        fixes.push_back(std::move(fix));
    }

    // 4. Structural formatting is a destructive multi-line rewrite: requires preview.
    if (!text.empty()) {
        nlohmann::json parsed = nlohmann::json::parse(text, nullptr, false);
        if (!parsed.is_discarded()) {
            const std::string formatted = parsed.dump(2) + "\n";
            if (formatted != text) {
                QuickFix fix;
                fix.id = "json-format";
                fix.title = "格式化 JSON（预览后应用）";
                fix.kind = "refactor";
                fix.edits.push_back(TextEdit{0, text.size(), formatted});
                fix.requiresPreview = true;
                fix.severity = Severity::Information;
                fix.source = "tree-sitter";
                fixes.push_back(std::move(fix));
            }
        }
    }
    return fixes;
}

}  // namespace npide
