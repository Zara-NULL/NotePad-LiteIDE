// SPDX-License-Identifier: MIT
// Declarative O(n) syntax rule engine for languages without a vendored
// Tree-sitter grammar (v1.2.0 T1.3 / HL-R7-02). Rules are JSON files under
// resources/syntaxes/<languageId>.syntax.json, embedded at build time so the
// standalone single-exe build needs no external files; a portable build may
// override individual files from <exeDir>/syntaxes/ or NPIDE_SYNTAX_DIR.
//
// Schema (v1, see docs message / resources/syntaxes/*.syntax.json):
// {
//   "schemaVersion": 1, "languageId": "shell", "name": "Shell",
//   "extensions": ["sh"], "caseInsensitive": false,
//   "lineComment": ["#"],
//   "blockComment": [{"start": "/*", "end": "*/", "nested": false}],
//   "strings": [{"start": "\"", "end": "\"", "escape": "\\", "multiline": false,
//                "prefixes": ["r", "f"], "style": "string"}],
//   "interpolations": [{"start": "${", "end": "}"}, {"start": "$", "end": ""}],
//   "heredoc": {"startRegex": "<<-?\\s*['\"]?(\\w+)['\"]?", "endRegex": "^\\s*\\1\\s*$"},
//   "keywords": ["if", "then"],
//   "keywordGroups": [{"style": "type", "words": ["int"]}],
//   "numbers": {"regex": "...", "style": "number"},
//   "decoratorPrefix": "@",
//   "sectionRules": [{"kind": "ini-section", "regex": "^\\s*\\[.*\\]\\s*$", "style": "type"}],
//   "keyStyle": "property", "nestedBlocks": false
// }
#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string_view>
#include <vector>

#include "core/LanguageId.hpp"
#include "core/Types.hpp"
#include "intelligence/Types.hpp"

namespace npide {

class SyntaxRuleEngine {
public:
    // Process-wide, thread-safe singleton with lazily loaded embedded rules.
    static SyntaxRuleEngine& instance();

    // True when a rule file exists for the language (or was overridden/added).
    static bool hasRules(LanguageId language);
    static std::string_view schemaVersion();

    bool supports(LanguageId language) const;

    // Highlights `text` for [firstLine, firstLine+lineCount) (line numbers in the
    // returned spans already include `firstLine`, matching HighlightMapper).
    // The engine always scans from line 0 so multi-line comments, strings and
    // heredocs keep their state when a viewport starts in the middle of a block.
    std::vector<StyledSpan> highlight(std::string_view text, LanguageId language, Size firstLine,
                                      Size lineCount) const;

    // Optional read-only indirection for callers maintaining their own caches;
    // 0 means "no special state at the start of the line".
    std::uint64_t lineStateAt(std::string_view text, LanguageId language, Size line) const;

    // Portable override directory (`<dir>/<languageId>.syntax.json` wins over
    // the embedded copy). Empty disables the override. Also honours the
    // NPIDE_SYNTAX_DIR environment variable on first use.
    void setResourceDirectory(std::filesystem::path directory);
    std::filesystem::path resourceDirectory() const;

    // Test/embedding hook: register an in-memory rule document. Useful for unit
    // tests and for hosts that ship rules from another resource container.
    bool loadRulesForTesting(LanguageId language, std::string_view json);

private:
    SyntaxRuleEngine();
    ~SyntaxRuleEngine();
    SyntaxRuleEngine(const SyntaxRuleEngine&) = delete;
    SyntaxRuleEngine& operator=(const SyntaxRuleEngine&) = delete;

    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace npide
