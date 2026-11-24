// SPDX-License-Identifier: MIT
// Internal: AST / JSON structure scope tracker backing the breadcrumb bar,
// per-file outline, folding regions and JSON structure diagnostics
// (W3.3 / FR-20 / FR-21 / FR-22).
#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "core/LanguageId.hpp"
#include "core/Types.hpp"
#include "intelligence/Types.hpp"

namespace npide {

class TsEngine;
class TsTree;

class BreadcrumbTracker {
public:
    struct Scope {
        std::string label;
        std::string kind;  // namespace/class/struct/union/enum/type/function/method/
                           // module/heading/json-object/json-array/json-index/json-value
        Size startByte = 0;
        Size endByte = 0;
        std::uint32_t startRow = 0;
        std::uint32_t startColumn = 0;
        std::uint32_t endRow = 0;
        std::uint32_t endColumn = 0;
        std::int32_t parent = -1;
        bool arrayIndex = false;   // JSON: scope represents `[i]`
        std::uint32_t index = 0;   // JSON array index
        std::uint32_t level = 0;   // markdown heading level
    };

    BreadcrumbTracker();
    ~BreadcrumbTracker();
    BreadcrumbTracker(const BreadcrumbTracker&) = delete;
    BreadcrumbTracker& operator=(const BreadcrumbTracker&) = delete;

    void reset();

    // AST based scopes (C / C++ / Lua / CMake / PowerShell / Markdown) plus the
    // line-oriented Batch/cmd label structure. The
    // engine must outlive the call only; results are copied. `includeFolds`
    // false builds only the scope index (fast path for breadcrumbs/outline);
    // folds can be built lazily later via buildFolds().
    void build(const TsEngine& engine, const TsTree& tree, std::string_view text, LanguageId language,
               bool includeFolds = true);
    // Lazily completes the fold index for a build(..., includeFolds=false).
    void buildFolds(const TsEngine& engine, const TsTree& tree, std::string_view text,
                    LanguageId language);

    // Hand-written JSON / JSONC structure scanner. `text` is not retained.
    void buildJson(std::string_view text, LanguageId language);

    // Lexical fallback for languages without a Tree-sitter grammar (C#, Rust,
    // Go, JavaScript, TypeScript, Python, YAML, TOML): brace/indent blocks,
    // class/function declarations, [sections] and top-level keys (T1.4).
    void buildLexical(std::string_view text, LanguageId language, bool includeFolds = true);

    bool built() const;
    bool foldsBuilt() const;
    bool jsonMode() const;
    LanguageId language() const;

    const std::vector<Scope>& scopes() const;
    const std::vector<FoldRegion>& folds() const;
    const std::vector<Diagnostic>& jsonDiagnostics() const;

    // Deepest chain of scopes containing `byteOffset`, outermost first.
    std::vector<BreadcrumbNode> breadcrumbsAt(Size byteOffset, std::string_view text) const;
    std::vector<OutlineNode> outline() const;
    // "Ns::Class::method" for C/C++, "module.func" for Lua.
    std::string scopePathAt(Size byteOffset, std::string_view text) const;
    // "root.compiler.msvc[0].includePath" (empty when not in JSON mode).
    std::string jsonPathAt(Size byteOffset) const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace npide
