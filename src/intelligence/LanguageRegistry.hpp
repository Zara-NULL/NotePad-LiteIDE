// SPDX-License-Identifier: MIT
// Language registry: extension mapping + tree-sitter grammar availability.
#pragma once

#include <string>
#include <string_view>
#include <vector>

#include "core/LanguageId.hpp"

namespace npide {

struct LanguageDefinition {
    LanguageId id = LanguageId::PlainText;
    const char* name = "Plain Text";   // display name
    const char* token = "text";        // stable id used in settings / JSON
    bool treeSitter = false;           // grammar compiled into this binary
    bool jsonComments = false;         // JSONC tolerance
};

class LanguageRegistry {
public:
    static const LanguageDefinition& get(LanguageId id);
    static LanguageId fromExtension(std::string_view extension);
    static LanguageId fromPath(std::string_view path);
    static std::vector<LanguageId> all();
    static bool hasTreeSitter(LanguageId id);
    // Newline separated keyword list, used by the local completion engine.
    static std::string keywordsFor(LanguageId id);
    // Stable tree-sitter / query token ("c", "cpp", "lua", "json", "cmake",
    // "markdown", "powershell"); nullptr when the language has no grammar.
    static const char* grammarToken(LanguageId id);
};

}  // namespace npide
