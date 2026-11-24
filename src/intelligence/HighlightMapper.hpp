// SPDX-License-Identifier: MIT
// Internal: maps tree-sitter capture names to editor StyleIds and provides the
// local lexical fallback highlighter for grammars that are not compiled in
// (or for degraded large/untrusted documents) (W3.2 / FR-07 / CON-07).
#pragma once

#include <string>
#include <string_view>
#include <vector>

#include "core/LanguageId.hpp"
#include "core/Types.hpp"
#include "intelligence/Types.hpp"

namespace npide {

class HighlightMapper {
public:
    HighlightMapper() = delete;

    // Capture name without the leading '@' ("keyword", "type.builtin", ...).
    // Unknown captures fall back to the longest known dotted prefix and then to
    // a heuristic (contains "comment" -> Comment, ...), finally Plain.
    static StyleId styleForCapture(std::string_view capture);

    // Canonical serialized name from Types.hpp ("keyword", "preprocessor", ...).
    static const char* styleName(StyleId style);

    // Lexical, state-machine based highlighting for the requested inclusive
    // line range. Always returns exact UTF-8 byte columns; never allocates a
    // parsed tree. Used when tree-sitter is unavailable or degraded.
    static std::vector<StyledSpan> lexicalHighlights(std::string_view text, LanguageId language,
                                                     Size firstLine, Size lastLine);

    // Same scanner as lexicalHighlights() but never hands a language over to the
    // declarative SyntaxRuleEngine. Callers that already run the rule engine
    // (it overlays this lexical layer for Tree-sitter languages) use this to
    // avoid a recursive rule-engine call (HL-R8-03 / BR-62).
    static std::vector<StyledSpan> lexicalHighlightsNoRules(std::string_view text, LanguageId language,
                                                            Size firstLine, Size lastLine);

    // Single-line convenience (same scanner, one line).
    static std::vector<StyledSpan> lexicalLine(std::string_view line, LanguageId language);

private:
    struct Lexer;
};

}  // namespace npide
