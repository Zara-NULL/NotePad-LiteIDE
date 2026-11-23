// SPDX-License-Identifier: MIT
// Internal: tree-sitter incremental parsing engine (W3.1 / FR-07 / CON-07).
//
// - one TSParser per language, created lazily
// - the previous TSTree is kept and adjusted with ts_tree_edit so re-parsing
//   is truly incremental (only the edited subtree is re-lexed)
// - TSInput reads the caller's snapshot string directly (zero extra copies)
// - a per-frame time budget + ts_parser_set_cancellation_flag stops runaway
//   parses; deep nesting is detected and reported so callers can degrade
// - highlight / tag / fold queries are shared process-wide (immutable)
#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "core/LanguageId.hpp"
#include "core/Types.hpp"

#include "tree_sitter/api.h"

namespace npide {

enum class TsQueryKind : std::uint8_t {
    Highlights = 0,
    Tags,
    Folds,
};

// One query capture resolved to document coordinates.
struct TsCaptureSpan {
    Size startByte = 0;
    Size endByte = 0;
    std::uint32_t startRow = 0;
    std::uint32_t startColumn = 0;
    std::uint32_t endRow = 0;
    std::uint32_t endColumn = 0;
    std::string_view capture;  // interned by the query, valid for process lifetime
};

// All captures of one pattern match (used by the breadcrumb/symbol queries
// where the @scope node and its @name are captured together).
struct TsMatchSpan {
    std::vector<TsCaptureSpan> captures;
};

struct TsParseStats {
    bool started = false;      // grammar available and parse attempted
    bool timedOut = false;     // frame budget exceeded
    bool cancelled = false;    // cancellation flag was raised
    bool noGrammar = false;    // language has no compiled grammar
    bool failed = false;       // parser returned no tree for another reason
    double elapsedMs = 0.0;
};

// RAII owner for TSTree* (SB-D05: no naked TSTree leaks).
class TsTree {
public:
    TsTree() = default;
    explicit TsTree(TSTree* tree) noexcept : tree_(tree) {}
    ~TsTree() { reset(); }

    TsTree(TsTree&& other) noexcept : tree_(other.tree_) { other.tree_ = nullptr; }
    TsTree& operator=(TsTree&& other) noexcept {
        if (this != &other) {
            reset();
            tree_ = other.tree_;
            other.tree_ = nullptr;
        }
        return *this;
    }
    TsTree(const TsTree&) = delete;
    TsTree& operator=(const TsTree&) = delete;

    void reset() noexcept {
        if (tree_ != nullptr) {
            ts_tree_delete(tree_);
            tree_ = nullptr;
        }
    }
    bool valid() const noexcept { return tree_ != nullptr; }
    TSTree* get() const noexcept { return tree_; }
    TSNode root() const noexcept { return tree_ != nullptr ? ts_tree_root_node(tree_) : TSNode{}; }
    const TSLanguage* language() const noexcept {
        return tree_ != nullptr ? ts_tree_language(tree_) : nullptr;
    }

private:
    TSTree* tree_ = nullptr;
};

// Not thread-safe: one engine belongs to one analysis thread. Workspace
// indexing creates one engine per worker task (queries stay shared).
class TsEngine {
public:
    TsEngine();
    ~TsEngine();
    TsEngine(const TsEngine&) = delete;
    TsEngine& operator=(const TsEngine&) = delete;

    static bool grammarAvailable(LanguageId language);
    // "c" / "cpp" / "lua" / "json" / "cmake" / "markdown" / "powershell" / "batch".
    static const char* grammarToken(LanguageId language);

    // Test/diagnostic seam for R3.3: number of TSQueries compiled so far
    // process-wide. grammarAvailable()/hasTreeSitter() must not increase it.
    static std::size_t compiledQueryCount() noexcept;

    // Raises the parser cancellation flag (a subsequent/ongoing parse aborts).
    // Only scoped for the owning thread; used as a last-resort DoS guard.
    void cancelCurrentParse() noexcept;

    static void editTree(TSTree* tree, const TSInputEdit& edit) noexcept;

    // Full parse of `text`; `text` may live on the caller stack and is read
    // through TSInput directly, it is never copied by the engine.
    TsTree parse(std::string_view text, LanguageId language, double budgetMs,
                 TsParseStats* stats = nullptr);

    // Initialises parser/allocator/query caches with a tiny representative
    // snippet so the first real (large document) parse is not the very first
    // tree-sitter call in the process. Callers invoke this when a document is
    // bound to the analyzer, outside the first-frame budget (AC-03).
    // `documentPrefix` (optional) is parsed instead of the synthetic snippet:
    // using the real file's first chunk warms the subtree pool with the actual
    // node shape mix, which is the single biggest win for the first frame.
    void warmUp(LanguageId language, std::string_view documentPrefix = {});

    // Incremental parse. `previous` must already have been adjusted with
    // editTree(); ownership stays with the caller and the old tree may be
    // deleted as soon as this returns.
    TsTree parseIncremental(const TsTree& previous, std::string_view text, LanguageId language,
                            double budgetMs, TsParseStats* stats = nullptr);

    // Parses only the given absolute range of the document (tree ranges still
    // match the whole document). Used for the progressive first analysis frame:
    // a viewport-sized parse is several times cheaper than a full-file parse and
    // keeps the first frame inside AC-03; the full parse completes on the next
    // analyze() call.
    TsTree parseRange(std::string_view text, LanguageId language, const TSRange& range,
                      double budgetMs, TsParseStats* stats = nullptr);

    // Runs a highlight / tags / folds query restricted to the inclusive row
    // range. Pass endRow == UINT32_MAX for the whole tree.
    std::vector<TsCaptureSpan> captures(const TsTree& tree, std::string_view text,
                                        LanguageId language, TsQueryKind kind,
                                        std::uint32_t startRow, std::uint32_t endRow) const;
    std::vector<TsCaptureSpan> capturesAll(const TsTree& tree, std::string_view text,
                                           LanguageId language, TsQueryKind kind) const;

    // Runs an ad-hoc query (module owned cache key + source). Matches are
    // returned as capture groups so a @scope node can be paired with its @name.
    std::vector<TsMatchSpan> queryMatches(const TsTree& tree, std::string_view text,
                                          LanguageId language, std::string_view cacheKey,
                                          std::string_view querySource, std::uint32_t startRow,
                                          std::uint32_t endRow) const;

    // Iterative depth probe (never recurses, bounded work). True when the AST
    // nests deeper than `maxDepth` levels.
    static bool exceedsMaxDepth(const TsTree& tree, std::uint32_t maxDepth);

    // UTF-8 text of a node range (caller keeps `text` alive).
    static std::string_view nodeText(TSNode node, std::string_view text) noexcept;

private:
    TSParser* parserFor(LanguageId language);
    void destroyParsers() noexcept;

    std::map<int, TSParser*> parsers_;
    std::size_t cancellationFlag_ = 0;
};

}  // namespace npide
