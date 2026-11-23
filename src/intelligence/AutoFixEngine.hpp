// SPDX-License-Identifier: MIT
// Safe micro-corrections (L0) and diagnostic-driven Quick Fixes (L1)
// (FR-12 / SB-D01 / RED-10). Pure functions over an immutable text snapshot.
#pragma once

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "core/LanguageId.hpp"
#include "core/Types.hpp"
#include "intelligence/Types.hpp"

namespace npide {

struct AutoFixSettings {
    bool autoCloseBrackets = true;      // L0
    bool skipClosingChar = true;        // L0
    bool smartIndent = true;            // L0
    bool trimTrailingWhitespaceOnSave = false;
    int tabSize = 4;
    bool insertSpaces = true;
    bool completeLuaBlocks = true;      // then/do/end alignment
};

// L0 result: a set of edits that must be applied as one undo group.
struct MicroEdit {
    std::vector<TextEdit> edits;
    std::optional<Caret> caretAfter;
    bool coalesceWithTyping = true;
};

struct QuickFix {
    std::string id;
    std::string title;
    std::string kind;             // "quickfix" | "refactor"
    std::vector<TextEdit> edits;
    bool requiresPreview = false; // SB-D01: destructive fixes need confirmation
    Severity severity = Severity::Error;
    std::string source;           // diagnostic source this fix belongs to
};

class AutoFixEngine {
public:
    explicit AutoFixEngine(AutoFixSettings settings = {});
    void setSettings(const AutoFixSettings& settings);
    const AutoFixSettings& settings() const;

    // `text` is the snapshot *before* the typed character.
    std::optional<MicroEdit> onCharacterTyped(std::string_view text, Size caretOffset,
                                              char32_t typedChar, LanguageId language) const;
    std::optional<MicroEdit> onBackspace(std::string_view text, Size caretOffset,
                                         LanguageId language) const;
    std::optional<MicroEdit> onEnter(std::string_view text, Size caretOffset,
                                     LanguageId language) const;

    // Diagnostic driven fixes (L1: user triggers, undoable, preview for
    // multi-line rewrites).
    std::vector<QuickFix> quickFixesFor(std::string_view text, LanguageId language,
                                        const std::vector<Diagnostic>& diagnostics,
                                        Size caretOffset) const;

    // Trailing whitespace cleanup for save (opt-in, SB-D01 L0).
    std::vector<TextEdit> trailingWhitespaceEdits(std::string_view text) const;

    // JSONC helper: removes trailing commas / fixes an unclosed brace.
    std::vector<QuickFix> jsonFixes(std::string_view text,
                                    const std::vector<Diagnostic>& diagnostics) const;

private:
    AutoFixSettings settings_;
};

}  // namespace npide
