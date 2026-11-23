// SPDX-License-Identifier: MIT
// Local completion engine (FR-14): AST identifiers + workspace symbols +
// language keywords + snippets, merged with LSP results by the caller.
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "core/LanguageId.hpp"
#include "intelligence/Types.hpp"

namespace npide {

class WorkspaceSymbolIndex;

enum class CompletionKind : std::uint8_t {
    Keyword = 0,
    Variable,
    Function,
    Method,
    Class,
    Struct,
    Enum,
    EnumMember,
    Macro,
    Module,
    Snippet,
    Constant,
    Property,
    File,
    TypeParameter,
};

const char* ToString(CompletionKind kind);

struct CompletionItem {
    std::string label;
    std::string insertText;
    std::string filterText;
    std::string detail;
    std::string documentation;
    CompletionKind kind = CompletionKind::Keyword;
    int score = 0;
    bool isSnippet = false;
    std::string source;  // "local", "workspace", "lsp", "snippet"
};

class CompletionEngine {
public:
    explicit CompletionEngine(std::shared_ptr<WorkspaceSymbolIndex> index = nullptr);
    ~CompletionEngine();

    void setWorkspaceIndex(std::shared_ptr<WorkspaceSymbolIndex> index);

    // Returns the merged local candidates for the caret position, already
    // fuzzy-filtered by the current prefix and sorted by score.
    std::vector<CompletionItem> complete(std::string_view text, LanguageId language,
                                         Size caretOffset,
                                         std::size_t maxItems = 64) const;

    // Extracts the identifier prefix before the caret (empty when the caret is
    // not after an identifier character).
    static std::string_view prefixAt(std::string_view text, Size caretOffset);

    // Merges local and LSP completion lists with de-duplication + ordering.
    static std::vector<CompletionItem> merge(std::vector<CompletionItem> local,
                                             std::vector<CompletionItem> lsp,
                                             std::size_t maxItems = 64);

    void registerSnippets(LanguageId language, std::vector<CompletionItem> snippets);
    const std::vector<CompletionItem>& snippets(LanguageId language) const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace npide
