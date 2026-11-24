// SPDX-License-Identifier: MIT
// Per-document incremental analyzer: tree-sitter highlighting, syntax
// diagnostics, folds, brackets, breadcrumbs, outline (W3.1 / W3.3 / W4.4).
#pragma once

#include <cstddef>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "core/LanguageId.hpp"
#include "core/Types.hpp"
#include "intelligence/Types.hpp"

namespace npide {

class DiagnosticBus;
class TextDocument;

struct AnalyzerOptions {
    bool enableTreeSitter = true;
    bool enableBreadcrumbs = true;
    bool enableSyntaxDiagnostics = true;
    bool enableFolds = true;
    std::size_t viewportPadding = 60;
    double frameBudgetMs = 40.0;
};

class DocumentAnalyzer {
public:
    explicit DocumentAnalyzer(std::shared_ptr<DiagnosticBus> bus = nullptr,
                              AnalyzerOptions options = {});
    ~DocumentAnalyzer();

    DocumentAnalyzer(const DocumentAnalyzer&) = delete;
    DocumentAnalyzer& operator=(const DocumentAnalyzer&) = delete;

    void setDocument(std::shared_ptr<TextDocument> document);
    std::shared_ptr<TextDocument> document() const;

    void setLanguage(LanguageId language);
    LanguageId language() const;
    bool grammarAvailable() const;

    void setViewport(std::size_t firstVisibleLine, std::size_t lastVisibleLine);

    // Incremental analysis; safe to call every frame. Returns the state to
    // render. When the frame budget is exceeded the previous result is
    // returned and work continues on the next call.
    const AnalysisResult& analyze(bool force = false);
    const AnalysisResult& lastResult() const;

    // Fast path: notify of an edit so tree-sitter applies an incremental edit.
    void notifyChange(const DocumentChange& change);
    void notifyFullReload();

    // ---- queries (call after analyze()) --------------------------------
    std::optional<BracketMatch> matchBracket(Size byteOffset) const;
    std::vector<OutlineNode> outline() const;
    std::vector<BreadcrumbNode> breadcrumbsAt(Size byteOffset);
    std::string scopePathAt(Size byteOffset) const;   // "Ns::Class::method"
    std::string jsonPathAt(Size byteOffset) const;    // "root.compiler.msvc[0]"

    // Node ranges for folding (start/end lines).
    std::vector<FoldRegion> foldRegions() const;

    // T1.5: the fold region that starts on `startLine` (line-number gutter click
    // target), or nullopt when that line has no foldable block.
    std::optional<FoldRegion> foldRegionAt(Size startLine) const;

    // Publishes syntax ERROR/MISSING nodes into the shared diagnostic bus.
    void publishSyntaxDiagnostics();

    bool degraded() const;
    std::string degradationReason() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace npide
