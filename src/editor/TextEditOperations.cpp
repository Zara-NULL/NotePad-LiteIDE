// SPDX-License-Identifier: MIT
// Text editing command helpers shared by the viewport and the command layer:
// indentation, line duplication/movement, comment toggling, bracket pairing.
// Every function is pure: it inspects a snapshot and returns edits.

#include "editor/TextEditOperations.hpp"

#include <algorithm>
#include <string>
#include <vector>

#include "core/StringUtil.hpp"

namespace npide::tedit {
namespace {

constexpr std::string_view kSpaceIndentUnit = "";

bool IsEolChar(char c) noexcept { return c == '\r' || c == '\n'; }

bool IsWordByte(unsigned char byte) noexcept {
    // Identifier-ish: ASCII letters/digits/underscore plus every non-ASCII
    // byte (UTF-8 identifiers stay one word).
    return (byte >= '0' && byte <= '9') || (byte >= 'A' && byte <= 'Z') ||
           (byte >= 'a' && byte <= 'z') || byte == '_' || byte >= 0x80;
}

std::size_t LineStartOffset(std::string_view text, std::size_t offset) noexcept {
    if (offset > text.size()) offset = text.size();
    std::size_t position = offset;
    while (position > 0) {
        const char previous = text[position - 1];
        if (previous == '\n') break;
        if (previous == '\r' && (position >= text.size() || text[position] != '\n')) break;
        --position;
    }
    return position;
}

std::size_t LineContentEnd(std::string_view text, std::size_t lineStart) noexcept {
    std::size_t position = lineStart;
    while (position < text.size() && !IsEolChar(text[position])) ++position;
    return position;
}

std::size_t LineRawEnd(std::string_view text, std::size_t lineStart) noexcept {
    std::size_t position = LineContentEnd(text, lineStart);
    if (position < text.size()) {
        if (text[position] == '\r' && position + 1 < text.size() && text[position + 1] == '\n') {
            position += 2;
        } else {
            position += 1;
        }
    }
    return position;
}

std::size_t PreviousLineStart(std::string_view text, std::size_t lineStart) noexcept {
    if (lineStart == 0) return std::string_view::npos;
    std::size_t position = lineStart - 1;
    // Skip the EOL token of the previous line.
    if (text[position] == '\n') {
        --position;
        if (position != std::string_view::npos && text[position] == '\r') {
            if (position == 0) return 0;
            --position;
        }
    } else if (text[position] == '\r') {
        if (position == 0) return 0;
        --position;
    }
    while (position > 0 && !IsEolChar(text[position - 1])) --position;
    return position;
}

struct LineSpan {
    std::size_t start = 0;
    std::size_t contentEnd = 0;
    std::size_t rawEnd = 0;
};

LineSpan SpanAt(std::string_view text, std::size_t lineStart) noexcept {
    LineSpan span;
    span.start = lineStart;
    span.contentEnd = LineContentEnd(text, lineStart);
    span.rawEnd = LineRawEnd(text, lineStart);
    return span;
}

// All lines intersecting [rangeStart, rangeEnd). An empty range yields the
// single line that contains rangeStart.
std::vector<LineSpan> LinesInRange(std::string_view text, std::size_t rangeStart,
                                   std::size_t rangeEnd) {
    std::vector<LineSpan> spans;
    if (text.empty()) {
        spans.push_back(LineSpan{0, 0, 0});
        return spans;
    }
    if (rangeStart > rangeEnd) std::swap(rangeStart, rangeEnd);
    rangeStart = std::min(rangeStart, text.size());
    rangeEnd = std::min(rangeEnd, text.size());

    std::size_t position = LineStartOffset(text, rangeStart);
    while (true) {
        const LineSpan span = SpanAt(text, position);
        spans.push_back(span);
        if (span.rawEnd >= rangeEnd || span.rawEnd >= text.size()) break;
        position = span.rawEnd;
    }
    return spans;
}

bool EndsWithEol(std::string_view text) noexcept {
    if (text.empty()) return false;
    return text.back() == '\n' || text.back() == '\r';
}

std::string_view TrailingEol(std::string_view text) noexcept {
    if (text.empty()) return {};
    if (text.back() == '\n') {
        if (text.size() >= 2 && text[text.size() - 2] == '\r') return text.substr(text.size() - 2);
        return text.substr(text.size() - 1);
    }
    if (text.back() == '\r') return text.substr(text.size() - 1);
    return {};
}

std::string PreferEol(std::string_view text) {
    const std::size_t first = text.find_first_of("\r\n");
    if (first != std::string_view::npos) {
        if (text[first] == '\r') {
            if (first + 1 < text.size() && text[first + 1] == '\n') return "\r\n";
            return "\r";
        }
        return "\n";
    }
    return "\n";
}

std::string IndentUnit(const IndentOptions& options) {
    if (!options.insertSpaces) return "\t";
    const int size = std::max(1, options.tabSize);
    return std::string(static_cast<std::size_t>(size), ' ');
}

std::size_t LeadingWhitespaceBytes(std::string_view line) noexcept {
    std::size_t count = 0;
    while (count < line.size() && (line[count] == ' ' || line[count] == '\t')) ++count;
    return count;
}

Position PositionOfOffset(std::string_view text, std::size_t offset) {
    offset = std::min(offset, text.size());
    std::size_t line = 0;
    std::size_t lineStart = 0;
    std::size_t position = 0;
    while (position < offset) {
        const char c = text[position];
        if (c == '\r') {
            if (position + 1 < offset && text[position + 1] == '\n') ++position;
            ++line;
            ++position;
            lineStart = position;
        } else if (c == '\n') {
            ++line;
            ++position;
            lineStart = position;
        } else {
            ++position;
        }
    }
    return Position{line, offset - lineStart};
}

}  // namespace

// ===========================================================================
// Indentation
// ===========================================================================

std::string autoIndentForNewLine(std::string_view lineText, LanguageId language,
                                 const IndentOptions& options) {
    const std::size_t indentBytes = LeadingWhitespaceBytes(lineText);
    const std::string indent(lineText.substr(0, indentBytes));
    const std::string_view trimmed = str::TrimRight(lineText);
    if (trimmed.size() <= indentBytes) return indent;  // blank line: keep same indentation

    const char last = trimmed.back();
    bool increase = false;
    switch (language) {
        case LanguageId::C:
        case LanguageId::Cpp:
        case LanguageId::CSharp:
        case LanguageId::JavaScript:
        case LanguageId::TypeScript:
        case LanguageId::Rust:
        case LanguageId::Go:
            increase = last == '{';
            break;
        case LanguageId::Json:
        case LanguageId::Jsonc:
            increase = last == '{' || last == '[';
            break;
        case LanguageId::Lua:
            increase = last == '{' || str::EndsWith(trimmed, "then") ||
                       str::EndsWith(trimmed, "do") || str::EndsWith(trimmed, "function") ||
                       str::EndsWith(trimmed, "else") || str::EndsWith(trimmed, "repeat") ||
                       str::EndsWith(trimmed, "function(");
            break;
        case LanguageId::Python:
            increase = last == ':';
            break;
        case LanguageId::CMake:
            increase = str::EndsWithI(trimmed, "endif()") || str::EndsWithI(trimmed, "endfunction()")
                           ? false
                           : (str::EndsWithI(trimmed, "if(") || str::EndsWithI(trimmed, "foreach(") ||
                              str::EndsWithI(trimmed, "function(") ||
                              str::EndsWithI(trimmed, "while("));
            break;
        default:
            increase = false;
            break;
    }
    if (!increase) return indent;
    return indent + IndentUnit(options);
}

Size outdentAmount(std::string_view lineText, const IndentOptions& options) {
    if (lineText.empty()) return 0;
    if (lineText.front() == '\t') return 1;
    const std::size_t spaces = LeadingWhitespaceBytes(lineText);
    if (spaces == 0) return 0;
    const std::size_t unit = static_cast<std::size_t>(std::max(1, options.tabSize));
    return std::min(spaces, unit);
}

std::vector<TextEdit> indentLines(std::string_view text, Size rangeStart, Size rangeEnd,
                                  const IndentOptions& options) {
    std::vector<TextEdit> edits;
    const std::string unit = IndentUnit(options);
    for (const LineSpan& span : LinesInRange(text, rangeStart, rangeEnd)) {
        if (span.start > text.size()) continue;
        TextEdit edit;
        edit.offset = span.start;
        edit.length = 0;
        edit.text = unit;
        edits.push_back(std::move(edit));
    }
    return edits;
}

std::vector<TextEdit> outdentLines(std::string_view text, Size rangeStart, Size rangeEnd,
                                   const IndentOptions& options) {
    std::vector<TextEdit> edits;
    for (const LineSpan& span : LinesInRange(text, rangeStart, rangeEnd)) {
        const std::string_view line = text.substr(span.start, span.contentEnd - span.start);
        const Size amount = outdentAmount(line, options);
        if (amount == 0) continue;
        TextEdit edit;
        edit.offset = span.start;
        edit.length = amount;
        edits.push_back(std::move(edit));
    }
    return edits;
}

// ===========================================================================
// Comments
// ===========================================================================

std::vector<TextEdit> toggleLineComment(std::string_view text, Size rangeStart, Size rangeEnd,
                                        LanguageId language) {
    std::vector<TextEdit> edits;
    const std::string_view token = LineCommentToken(language);
    if (token.empty()) return edits;

    const std::vector<LineSpan> spans = LinesInRange(text, rangeStart, rangeEnd);

    bool allCommented = true;
    bool anyContent = false;
    for (const LineSpan& span : spans) {
        const std::string_view line = text.substr(span.start, span.contentEnd - span.start);
        const std::string_view trimmed = str::TrimLeft(line);
        if (trimmed.empty()) continue;
        anyContent = true;
        if (!str::StartsWith(trimmed, token)) {
            allCommented = false;
            break;
        }
    }
    if (!anyContent) return edits;

    for (const LineSpan& span : spans) {
        const std::string_view line = text.substr(span.start, span.contentEnd - span.start);
        const std::size_t indent = LeadingWhitespaceBytes(line);
        if (allCommented) {
            if (line.substr(indent).empty()) continue;
            TextEdit edit;
            edit.offset = span.start + indent;
            edit.length = token.size();
            if (span.start + indent + token.size() < span.contentEnd &&
                text[span.start + indent + token.size()] == ' ') {
                edit.length += 1;
            }
            edits.push_back(std::move(edit));
        } else {
            if (line.substr(indent).empty()) continue;  // never comment blank lines
            TextEdit edit;
            edit.offset = span.start + indent;
            edit.length = 0;
            edit.text.assign(token);
            edit.text += ' ';
            edits.push_back(std::move(edit));
        }
    }
    return edits;
}

// ===========================================================================
// Line commands
// ===========================================================================

std::vector<TextEdit> duplicateLines(std::string_view text, Size rangeStart, Size rangeEnd) {
    if (text.empty()) return {};
    const std::vector<LineSpan> spans = LinesInRange(text, rangeStart, rangeEnd);
    if (spans.empty()) return {};
    const std::size_t blockStart = spans.front().start;
    const std::size_t blockEnd = spans.back().rawEnd;
    const std::string block(text.substr(blockStart, blockEnd - blockStart));
    if (block.empty()) return {};

    TextEdit edit;
    edit.offset = blockEnd;
    edit.length = 0;
    if (blockEnd >= text.size() && !EndsWithEol(block)) {
        // Last line without a trailing EOL: insert EOL + copy at the end.
        edit.text = PreferEol(text) + block;
    } else {
        edit.text = block;
    }
    return {std::move(edit)};
}

std::vector<TextEdit> moveLinesUp(std::string_view text, Size rangeStart, Size rangeEnd) {
    const std::vector<LineSpan> spans = LinesInRange(text, rangeStart, rangeEnd);
    if (spans.empty()) return {};
    const std::size_t blockStart = spans.front().start;
    if (blockStart == 0) return {};
    const std::size_t previousStart = PreviousLineStart(text, blockStart);
    if (previousStart == std::string_view::npos) return {};
    const LineSpan previous = SpanAt(text, previousStart);
    const std::size_t blockEnd = spans.back().rawEnd;

    std::string_view block = text.substr(blockStart, blockEnd - blockStart);
    std::string_view previousText = text.substr(previous.start, previous.rawEnd - previous.start);
    std::string combined;
    if (blockEnd >= text.size() && !EndsWithEol(block)) {
        // The moved block becomes the last line: drop the previous line's EOL.
        std::string_view previousContent = previousText;
        const std::string_view previousEol = TrailingEol(previousContent);
        previousContent.remove_suffix(previousEol.size());
        combined = std::string(block) + std::string(previousContent);
    } else {
        combined = std::string(block) + std::string(previousText);
    }

    TextEdit edit;
    edit.offset = previous.start;
    edit.length = blockEnd - previous.start;
    edit.text = std::move(combined);
    return {std::move(edit)};
}

std::vector<TextEdit> moveLinesDown(std::string_view text, Size rangeStart, Size rangeEnd) {
    const std::vector<LineSpan> spans = LinesInRange(text, rangeStart, rangeEnd);
    if (spans.empty()) return {};
    const std::size_t blockStart = spans.front().start;
    const std::size_t blockEnd = spans.back().rawEnd;
    if (blockEnd >= text.size()) return {};
    const LineSpan next = SpanAt(text, blockEnd);

    const std::string_view block = text.substr(blockStart, blockEnd - blockStart);
    const std::string_view nextText = text.substr(next.start, next.rawEnd - next.start);
    std::string combined;
    if (next.rawEnd >= text.size() && !EndsWithEol(nextText)) {
        // Swap with the final line that has no trailing EOL.
        const std::string_view blockEol = TrailingEol(block);
        std::string_view blockContent = block;
        blockContent.remove_suffix(blockEol.size());
        combined = std::string(nextText) + std::string(blockEol) + std::string(blockContent);
    } else {
        combined = std::string(nextText) + std::string(block);
    }

    TextEdit edit;
    edit.offset = blockStart;
    edit.length = next.rawEnd - blockStart;
    edit.text = std::move(combined);
    return {std::move(edit)};
}

std::vector<TextEdit> deleteLines(std::string_view text, Size rangeStart, Size rangeEnd) {
    const std::vector<LineSpan> spans = LinesInRange(text, rangeStart, rangeEnd);
    if (spans.empty()) return {};
    std::size_t start = spans.front().start;
    const std::size_t end = spans.back().rawEnd;
    const bool lastHasEol = EndsWithEol(text.substr(start, end - start));
    if (end >= text.size() && !lastHasEol) {
        // Removing the last line also removes the preceding EOL so the buffer
        // does not end with a dangling line break.
        if (start > 0) {
            if (text[start - 1] == '\n') {
                --start;
                if (start > 0 && text[start - 1] == '\r') --start;
            } else if (text[start - 1] == '\r') {
                --start;
            }
        }
    }
    if (start == 0 && end >= text.size()) return {TextEdit{0, text.size(), {}}};

    TextEdit edit;
    edit.offset = start;
    edit.length = end - start;
    return {std::move(edit)};
}

// ===========================================================================
// Bracket handling
// ===========================================================================

std::optional<char32_t> matchingCloser(char32_t openingChar) {
    switch (openingChar) {
        case U'(':
            return U')';
        case U'[':
            return U']';
        case U'{':
            return U'}';
        default:
            return std::nullopt;
    }
}

bool isOpeningBracket(char32_t ch) noexcept { return matchingCloser(ch).has_value(); }

bool isClosingBracket(char32_t ch) noexcept {
    return ch == U')' || ch == U']' || ch == U'}';
}

bool shouldSkipClosingChar(std::string_view text, Size offset, char32_t typedChar) {
    if (offset >= text.size()) return false;
    const char next = text[offset];
    if (typedChar == U')' || typedChar == U']' || typedChar == U'}' || typedChar == U'"' ||
        typedChar == U'\'') {
        return typedChar <= 0x7F && static_cast<char>(typedChar) == next;
    }
    return false;
}

// ===========================================================================
// Case transformation / ranges
// ===========================================================================

CaseTransformResult transformSelectionCase(std::string_view selection, bool toUpper) {
    CaseTransformResult result;
    result.text.reserve(selection.size());
    for (const char raw : selection) {
        const auto byte = static_cast<unsigned char>(raw);
        char converted = raw;
        if (toUpper) {
            if (byte >= 'a' && byte <= 'z') converted = static_cast<char>(byte - ('a' - 'A'));
        } else {
            if (byte >= 'A' && byte <= 'Z') converted = static_cast<char>(byte + ('a' - 'A'));
        }
        if (converted != raw) result.changed = true;
        result.text.push_back(converted);
    }
    return result;
}

Range lineRangeAt(std::string_view text, Size offset) {
    // Positions use UTF-8 byte columns (core/Types.hpp contract); the end
    // position points just past the line's EOL, i.e. the next line start.
    if (text.empty()) return Range{Position{0, 0}, Position{0, 0}};
    const std::size_t clamped = std::min(offset, text.size());
    const std::size_t start = LineStartOffset(text, clamped);
    const std::size_t contentEnd = LineContentEnd(text, start);
    const std::size_t rawEnd = LineRawEnd(text, start);
    const Position startPosition = PositionOfOffset(text, start);
    if (rawEnd >= text.size()) {
        return Range{startPosition,
                     Position{startPosition.line, contentEnd - start}};
    }
    return Range{startPosition, Position{startPosition.line + 1, 0}};
}

Range wordRangeAt(std::string_view text, Size offset) {
    if (text.empty()) return Range{Position{0, 0}, Position{0, 0}};
    std::size_t clamped = std::min(offset, text.size());
    if (clamped == text.size() && clamped > 0) --clamped;
    const std::size_t lineStart = LineStartOffset(text, clamped);
    const std::size_t contentEnd = LineContentEnd(text, lineStart);

    if (!IsWordByte(static_cast<unsigned char>(text[clamped]))) {
        return Range{PositionOfOffset(text, clamped), PositionOfOffset(text, clamped)};
    }
    std::size_t start = clamped;
    while (start > lineStart && IsWordByte(static_cast<unsigned char>(text[start - 1]))) --start;
    std::size_t end = clamped;
    while (end < contentEnd && IsWordByte(static_cast<unsigned char>(text[end]))) ++end;
    return Range{PositionOfOffset(text, start), PositionOfOffset(text, end)};
}

}  // namespace npide::tedit
