// SPDX-License-Identifier: MIT
// Text editing command helpers shared by the viewport and the command layer:
// indentation, line duplication/movement, comment toggling, bracket pairing.
// Every function is pure: it inspects a snapshot and returns edits.
#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "core/LanguageId.hpp"
#include "core/Types.hpp"

namespace npide::tedit {

struct IndentOptions {
    int tabSize = 4;
    bool insertSpaces = true;
};

// Indentation action for a new line, derived from the previous line.
std::string autoIndentForNewLine(std::string_view lineText, LanguageId language,
                                 const IndentOptions& options);
// Outdent step for a line's leading whitespace (for "smart backspace").
Size outdentAmount(std::string_view lineText, const IndentOptions& options);

std::vector<TextEdit> indentLines(std::string_view text, Size rangeStart, Size rangeEnd,
                                  const IndentOptions& options);
std::vector<TextEdit> outdentLines(std::string_view text, Size rangeStart, Size rangeEnd,
                                   const IndentOptions& options);

std::vector<TextEdit> toggleLineComment(std::string_view text, Size rangeStart,
                                        Size rangeEnd, LanguageId language);

std::vector<TextEdit> duplicateLines(std::string_view text, Size rangeStart, Size rangeEnd);
std::vector<TextEdit> moveLinesUp(std::string_view text, Size rangeStart, Size rangeEnd);
std::vector<TextEdit> moveLinesDown(std::string_view text, Size rangeStart, Size rangeEnd);
std::vector<TextEdit> deleteLines(std::string_view text, Size rangeStart, Size rangeEnd);

// Returns the closing character for an opening one, if any.
std::optional<char32_t> matchingCloser(char32_t openingChar);
bool isOpeningBracket(char32_t ch) noexcept;
bool isClosingBracket(char32_t ch) noexcept;
// True when the character to the right of `offset` should be skipped over.
bool shouldSkipClosingChar(std::string_view text, Size offset, char32_t typedChar);

struct CaseTransformResult {
    std::string text;
    bool changed = false;
};
CaseTransformResult transformSelectionCase(std::string_view selection, bool toUpper);

// Byte range of the line containing `offset` (including EOL).
Range lineRangeAt(std::string_view text, Size offset);
// Byte range of the "word" (identifier-ish) around `offset`.
Range wordRangeAt(std::string_view text, Size offset);

}  // namespace npide::tedit
