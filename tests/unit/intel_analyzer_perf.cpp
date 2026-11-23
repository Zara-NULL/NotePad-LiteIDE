// SPDX-License-Identifier: MIT
// AC-03 first-frame budget for the full DocumentAnalyzer pipeline (parse +
// viewport highlight + syntax diagnostics + bracket matching) and the lazy
// folds/outline/breadcrumb query path (task perf-1 / NFR-02 / FR-07).
#include "catch_amalgamated.hpp"

#include <chrono>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "core/TextCodec.hpp"
#include "core/Types.hpp"
#include "editor/TextDocument.hpp"
#include "intelligence/DiagnosticBus.hpp"
#include "intelligence/DocumentAnalyzer.hpp"
#include "intel_test_util.hpp"

using namespace npide;

namespace {

using Clock = std::chrono::steady_clock;

double MsSince(Clock::time_point start) {
    return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
}

std::shared_ptr<TextDocument> MakeDocument(const char* displayName, const std::string& text) {
    std::string error;
    auto document = TextDocument::fromText(std::filesystem::path(displayName), text, TextMetadata{}, &error);
    REQUIRE(document != nullptr);
    return document;
}

struct AnalyzeMeasure {
    double firstMs = 0.0;
    double secondFrameMs = 0.0;
    std::size_t spans = 0;
    std::size_t foldsAfterLazy = 0;
    std::size_t outlineAfterLazy = 0;
    std::size_t breadcrumbChain = 0;
    double lazyQueryMs = 0.0;
    std::size_t firstFrameFolds = 0;
    bool spansPresent = false;
    bool degraded = false;
};

AnalyzeMeasure MeasureFirstAnalyze(LanguageId language, const std::string& text, const char* name,
                                   std::size_t probeOffset) {
    AnalyzeMeasure measure;
    auto bus = std::make_shared<DiagnosticBus>();
    AnalyzerOptions options;
    options.enableTreeSitter = true;
    options.viewportPadding = 60;
#if defined(NDEBUG)
    options.frameBudgetMs = 40.0;      // AC-03 production budget
#else
    options.frameBudgetMs = 10000.0;   // /Od tree-sitter is far slower in Debug
#endif
    DocumentAnalyzer analyzer(bus, options);
    auto document = MakeDocument(name, text);
    analyzer.setDocument(document);
    analyzer.setLanguage(language);
    analyzer.setViewport(0, 200);

    const auto firstStart = Clock::now();
    const AnalysisResult& result = analyzer.analyze(true);
    measure.firstMs = MsSince(firstStart);
    measure.spans = result.highlights.size();
    measure.spansPresent = !result.highlights.empty();
    measure.degraded = result.degraded;
    measure.firstFrameFolds = result.folds.size();

    // Progressive first paint: the viewport-sized tree is completed into a full
    // document parse on the next analyze() call (next paint / first edit).
    const auto secondStart = Clock::now();
    analyzer.analyze(true);
    measure.secondFrameMs = MsSince(secondStart);

    // Folds / outline / breadcrumbs must be materialised lazily and correct.
    const auto lazyStart = Clock::now();
    const std::vector<FoldRegion> folds = analyzer.foldRegions();
    const std::vector<OutlineNode> outline = analyzer.outline();
    const std::vector<BreadcrumbNode> chain = analyzer.breadcrumbsAt(probeOffset);
    measure.lazyQueryMs = MsSince(lazyStart);
    measure.foldsAfterLazy = folds.size();
    measure.outlineAfterLazy = outline.size();
    measure.breadcrumbChain = chain.size();
    // Compatibility: AnalysisResult is backfilled by the lazy queries.
    CHECK(analyzer.lastResult().folds.size() == folds.size());
    CHECK(analyzer.lastResult().outline.size() == outline.size());
    return measure;
}

#if defined(NDEBUG)
constexpr double kFirstAnalyzeBudgetMs = 40.0 * npide::test::kPerfScale;
constexpr double kLazyQueryBudgetMs = 600.0 * npide::test::kPerfScale;
#else
// Debug builds compile tree-sitter / grammar sources with /Od and RTC1; the
// Release gate above is the AC-03 requirement value. Debug only prints.
constexpr double kFirstAnalyzeBudgetMs = 3000.0;
constexpr double kLazyQueryBudgetMs = 20000.0;
#endif

}  // namespace

TEST_CASE("DocumentAnalyzer first frame stays inside AC-03 (10k lines)", "[intel][analyzer][perf]") {
    const std::string cpp = npide::test::makeTenThousandLineCpp();
    const std::string lua = npide::test::makeTenThousandLineLua();
    const std::string json = npide::test::makeTenThousandLineJson();

    const std::size_t cppProbe = cpp.find("value = value + 3;");
    REQUIRE(cppProbe != std::string::npos);
    const AnalyzeMeasure cppMeasure = MeasureFirstAnalyze(LanguageId::Cpp, cpp, "bench.cpp", cppProbe);
    INFO("C++ first analyze: " << cppMeasure.firstMs << " ms, spans=" << cppMeasure.spans
                               << ", second frame=" << cppMeasure.secondFrameMs
                               << " ms, firstFrameFolds=" << cppMeasure.firstFrameFolds
                               << ", lazy folds=" << cppMeasure.foldsAfterLazy
                               << ", lazy outline=" << cppMeasure.outlineAfterLazy
                               << ", breadcrumbs=" << cppMeasure.breadcrumbChain
                               << ", lazy query total=" << cppMeasure.lazyQueryMs << " ms");
    CHECK(cppMeasure.spansPresent);
    CHECK_FALSE(cppMeasure.degraded);
    CHECK(cppMeasure.firstMs < kFirstAnalyzeBudgetMs);
    // First frame must not pay for folds (lazy contract).
    CHECK(cppMeasure.firstFrameFolds == 0);
    CHECK(cppMeasure.foldsAfterLazy > 100);
    CHECK(cppMeasure.outlineAfterLazy > 100);
    CHECK(cppMeasure.breadcrumbChain >= 2);
    CHECK(cppMeasure.lazyQueryMs < kLazyQueryBudgetMs);

    const std::size_t luaProbe = lua.find("value = value + 3");
    REQUIRE(luaProbe != std::string::npos);
    const AnalyzeMeasure luaMeasure = MeasureFirstAnalyze(LanguageId::Lua, lua, "bench.lua", luaProbe);
    INFO("Lua first analyze: " << luaMeasure.firstMs << " ms, spans=" << luaMeasure.spans
                               << ", second frame=" << luaMeasure.secondFrameMs
                               << " ms, lazy folds=" << luaMeasure.foldsAfterLazy
                               << ", lazy outline=" << luaMeasure.outlineAfterLazy
                               << ", lazy query total=" << luaMeasure.lazyQueryMs << " ms");
    CHECK(luaMeasure.spansPresent);
    CHECK(luaMeasure.firstMs < kFirstAnalyzeBudgetMs);
    CHECK(luaMeasure.foldsAfterLazy > 100);
    CHECK(luaMeasure.outlineAfterLazy > 100);

    const std::size_t jsonProbe = json.find("\"enabled\"");
    REQUIRE(jsonProbe != std::string::npos);
    const AnalyzeMeasure jsonMeasure = MeasureFirstAnalyze(LanguageId::Json, json, "bench.json", jsonProbe);
    INFO("JSON first analyze: " << jsonMeasure.firstMs << " ms, spans=" << jsonMeasure.spans
                                << ", second frame=" << jsonMeasure.secondFrameMs
                                << " ms, folds=" << jsonMeasure.foldsAfterLazy
                                << ", outline=" << jsonMeasure.outlineAfterLazy
                                << ", lazy query total=" << jsonMeasure.lazyQueryMs << " ms");
    CHECK(jsonMeasure.spansPresent);
    CHECK(jsonMeasure.firstMs < kFirstAnalyzeBudgetMs);
    // JSON structure comes from the cheap hand-written scanner (eager by design).
    CHECK(jsonMeasure.foldsAfterLazy > 0);
    CHECK(jsonMeasure.outlineAfterLazy > 0);
}

TEST_CASE("lazy outline/breadcrumb queries stay correct across edits", "[intel][analyzer][lazy]") {
    std::string text = "namespace demo {\n\nclass Widget {\npublic:\n    int compute(int value) {\n";
    for (int i = 0; i < 40; ++i) {
        text += "        int local_" + std::to_string(i) + " = value + " + std::to_string(i) + ";\n";
    }
    text += "        return local_0;\n    }\n};\n\n}  // namespace demo\n";

    auto bus = std::make_shared<DiagnosticBus>();
    DocumentAnalyzer analyzer(bus, AnalyzerOptions{});
    auto document = MakeDocument("lazy.cpp", text);
    analyzer.setDocument(document);
    analyzer.setLanguage(LanguageId::Cpp);
    analyzer.setViewport(0, 20);
    const AnalysisResult& result = analyzer.analyze(true);
    CHECK(result.highlights.size() > 0);

    const std::size_t bodyOffset = text.find("return local_0;");
    REQUIRE(bodyOffset != std::string::npos);
    const std::vector<BreadcrumbNode> chain = analyzer.breadcrumbsAt(bodyOffset);
    REQUIRE(chain.size() == 3);
    CHECK(chain[0].label == "demo");
    CHECK(chain[1].label == "Widget");
    CHECK(chain[2].label == "compute");
    CHECK(analyzer.scopePathAt(bodyOffset) == "demo::Widget::compute");

    const std::size_t foldsBeforeEdit = analyzer.foldRegions().size();
    CHECK(foldsBeforeEdit > 2);

    // Edit invalidates the lazy caches; next query rebuilds them correctly.
    const std::size_t insertOffset = text.size();
    document->insertText(insertOffset, "\nint extraFunction() { return 1; }\n");
    DocumentChange change;
    change.offset = insertOffset;
    change.removedLength = 0;
    change.insertedLength = 35;  // "\nint extraFunction() { return 1; }\n"
    change.oldRevision = document->revision() - 1;
    change.newRevision = document->revision();
    analyzer.notifyChange(change);
    analyzer.analyze(true);

    const std::vector<OutlineNode> outline = analyzer.outline();
    bool foundExtra = false;
    for (const OutlineNode& node : outline) {
        if (node.label == "extraFunction") foundExtra = true;
    }
    CHECK(foundExtra);
    CHECK(analyzer.foldRegions().size() >= foldsBeforeEdit);
}
