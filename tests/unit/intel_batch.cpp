// SPDX-License-Identifier: MIT
// R2.4 / BR-09 / DEV-03 / RAC-09: Batch (.bat/.cmd) tree-sitter integration.
// Covers language registration, keyword/variable/label highlighting, lexical
// quote/parenthesis diagnostics, label breadcrumbs and folds plus the
// ContextDependencyResolver "-isystem" truncation fix.
#include "catch_amalgamated.hpp"

#include <cstddef>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "core/PathUtil.hpp"
#include "core/TextCodec.hpp"
#include "editor/TextDocument.hpp"
#include "intelligence/ContextDependencyResolver.hpp"
#include "intelligence/DiagnosticBus.hpp"
#include "intelligence/DocumentAnalyzer.hpp"
#include "intelligence/HighlightMapper.hpp"
#include "intelligence/LanguageRegistry.hpp"
#include "intelligence/TsEngine.hpp"
#include "intelligence/Types.hpp"
#include "intel_test_util.hpp"

using namespace npide;

namespace {

namespace fs = std::filesystem;

const char* kBatchSample = R"BAT(@echo off
rem Build helper script
setlocal
set "TARGET=build"
set "COUNT=3"
if "%1"=="clean" goto :clean
if not exist "%TARGET%" mkdir "%TARGET%"
:build
echo Building %TARGET% for %USERNAME%
for %%F in (*.c) do echo found %%F
call :helper one two
goto :eof
:clean
echo Cleaning
del /q "%TARGET%\*"
goto :eof
:helper
echo Helper %~1 %~2
exit /b 0
)BAT";

std::shared_ptr<TextDocument> MakeBatchDocument(std::string_view name, std::string_view text) {
    std::string error;
    auto document = TextDocument::fromText(fs::path(std::string(name)), std::string(text), TextMetadata{},
                                           &error);
    REQUIRE(document != nullptr);
    return document;
}

AnalysisResult AnalyzeBatch(std::string_view text, const std::shared_ptr<TextDocument>& document) {
    auto bus = std::make_shared<DiagnosticBus>();
    AnalyzerOptions options;
    options.enableTreeSitter = true;
    DocumentAnalyzer analyzer(bus, options);
    analyzer.setDocument(document);
    analyzer.setLanguage(LanguageId::Batch);
    const AnalysisResult& result = analyzer.analyze(true);
    // Force the lazy structure queries while the analyzer is alive.
    const std::vector<FoldRegion> folds = analyzer.foldRegions();
    const std::vector<OutlineNode> outline = analyzer.outline();
    (void)folds;
    (void)outline;
    return result;
}

}  // namespace

TEST_CASE("Batch language is registered on the vendored tree-sitter grammar", "[intel][batch]") {
    CHECK(LanguageRegistry::fromPath("build.bat") == LanguageId::Batch);
    CHECK(LanguageRegistry::fromPath("BUILD.CMD") == LanguageId::Batch);
    CHECK(LanguageRegistry::hasTreeSitter(LanguageId::Batch));
    CHECK(std::string_view(LanguageRegistry::grammarToken(LanguageId::Batch)) == "batch");
    CHECK(TsEngine::grammarAvailable(LanguageId::Batch));
    CHECK_FALSE(LanguageRegistry::keywordsFor(LanguageId::Batch).empty());

    // Capture names from third_party/grammars/tree-sitter-batch/queries/highlights.scm.
    CHECK(HighlightMapper::styleForCapture("keyword") == StyleId::Keyword);
    CHECK(HighlightMapper::styleForCapture("set_keyword") == StyleId::Keyword);
    CHECK(HighlightMapper::styleForCapture("if_stmt") == StyleId::Keyword);
    CHECK(HighlightMapper::styleForCapture("comment") == StyleId::Comment);
    CHECK(HighlightMapper::styleForCapture("label") != StyleId::Plain);
    CHECK(HighlightMapper::styleForCapture("variable_name") == StyleId::Variable);
    CHECK(HighlightMapper::styleForCapture("variable_reference") == StyleId::Variable);
    CHECK(HighlightMapper::styleForCapture("command_name") == StyleId::Function);
    CHECK(HighlightMapper::styleForCapture("operator") == StyleId::Operator);
    CHECK(HighlightMapper::styleForCapture("string") == StyleId::String);
    CHECK(HighlightMapper::styleForCapture("integer") == StyleId::Number);
    CHECK(HighlightMapper::styleForCapture("redirect_target") == StyleId::String);

    // The vendored query really emits @label for ":label" lines.
    TsEngine engine;
    TsTree tree = engine.parse(kBatchSample, LanguageId::Batch, 2000.0, nullptr);
    REQUIRE(tree.valid());
    const std::vector<TsCaptureSpan> captures =
        engine.capturesAll(tree, kBatchSample, LanguageId::Batch, TsQueryKind::Highlights);
    bool sawLabelCapture = false;
    for (const TsCaptureSpan& capture : captures) {
        if (capture.capture == "label") sawLabelCapture = true;
    }
    CHECK(sawLabelCapture);
    CHECK_FALSE(captures.empty());
}

TEST_CASE("Batch analyzer highlights keywords, variables and labels", "[intel][batch]") {
    auto document = MakeBatchDocument("npide_test/build.bat", kBatchSample);
    const AnalysisResult result = AnalyzeBatch(kBatchSample, document);

    CHECK(result.treeSitterAvailable);
    CHECK_FALSE(result.degraded);
    REQUIRE_FALSE(result.highlights.empty());

    bool hasKeyword = false;
    bool hasVariable = false;
    bool hasComment = false;
    bool hasFunction = false;
    bool hasLabel = false;
    for (const StyledSpan& span : result.highlights) {
        if (span.endColumn <= span.startColumn) continue;
        switch (span.style) {
            case StyleId::Keyword:
                hasKeyword = true;
                break;
            case StyleId::Variable:
            case StyleId::Parameter:
                hasVariable = true;
                break;
            case StyleId::Comment:
                hasComment = true;
                break;
            case StyleId::Function:
                hasFunction = true;
                break;
            default:
                break;
        }
    }
    // Labels are captured by the vendored query and painted with a non-plain style.
    for (const StyledSpan& span : result.highlights) {
        if (span.style != StyleId::Plain) hasLabel = true;
    }
    CHECK(hasKeyword);
    CHECK(hasVariable);
    CHECK(hasComment);
    CHECK(hasFunction);
    CHECK(hasLabel);
}

TEST_CASE("Batch analyzer reports unclosed quotes and parentheses", "[intel][batch]") {
    auto check = [](std::string_view text, const char* expectedCode) {
        auto document = MakeBatchDocument("npide_test/broken.bat", text);
        const AnalysisResult result = AnalyzeBatch(text, document);
        bool found = false;
        for (const Diagnostic& diagnostic : result.syntaxDiagnostics) {
            if (diagnostic.code == expectedCode) found = true;
        }
        INFO("expected diagnostic: " << expectedCode << ", messages=" << result.syntaxDiagnostics.size());
        CHECK(found);
    };
    check("@echo off\necho \"unterminated\necho done\n", "unclosed-quote");
    check("@echo off\necho (missing\n", "unclosed-parenthesis");
    check("@echo off\necho extra )\n", "unbalanced-parenthesis");

    // A well formed script must not produce these structural errors.
    auto document = MakeBatchDocument("npide_test/ok.bat", kBatchSample);
    const AnalysisResult result = AnalyzeBatch(kBatchSample, document);
    for (const Diagnostic& diagnostic : result.syntaxDiagnostics) {
        CHECK(diagnostic.code != "unclosed-quote");
        CHECK(diagnostic.code != "unclosed-parenthesis");
        CHECK(diagnostic.code != "unbalanced-parenthesis");
    }
}

TEST_CASE("Batch labels provide breadcrumbs, outline and folds", "[intel][batch][breadcrumb]") {
    auto bus = std::make_shared<DiagnosticBus>();
    DocumentAnalyzer analyzer(bus, AnalyzerOptions{});
    auto document = MakeBatchDocument("npide_test/labels.bat", kBatchSample);
    analyzer.setDocument(document);
    analyzer.setLanguage(LanguageId::Batch);
    analyzer.setViewport(0, 200);
    const AnalysisResult& result = analyzer.analyze(true);
    CHECK(result.treeSitterAvailable);

    const std::size_t buildCall = std::string_view(kBatchSample).find("call :helper one two");
    REQUIRE(buildCall != std::string_view::npos);
    const std::vector<BreadcrumbNode> chain = analyzer.breadcrumbsAt(buildCall);
    REQUIRE_FALSE(chain.empty());
    bool hasBuildLabel = false;
    for (const BreadcrumbNode& node : chain) {
        if (node.label == "build") hasBuildLabel = true;
    }
    CHECK(hasBuildLabel);

    const std::vector<OutlineNode> outline = analyzer.outline();
    bool outlineHasClean = false;
    for (const OutlineNode& node : outline) {
        if (node.label == "clean") outlineHasClean = true;
    }
    CHECK(outlineHasClean);

    const std::vector<FoldRegion> folds = analyzer.foldRegions();
    CHECK_FALSE(folds.empty());
    for (const FoldRegion& fold : folds) {
        CHECK(fold.endLine >= fold.startLine);
    }
}

TEST_CASE("ContextDependencyResolver keeps the full -isystem path", "[intel][batch][resolver]") {
    const fs::path database = fs::current_path() / "npide_isystem_compile_commands.json";
    {
        std::ofstream stream(database, std::ios::binary | std::ios::trunc);
        REQUIRE(stream.good());
        stream << R"JSON([
 {"directory":"D:/npide_isystem_proj","file":"main.cpp",
  "arguments":["clang++","-isystem/opt/inc","-isystem=/opt/inc2","-isystem","/opt/inc3","-I","/opt/plain","-c","main.cpp"]}
])JSON";
    }
    ContextDependencyResolver resolver;
    resolver.scanCompileCommands(database);
    DependencyContext context =
        resolver.buildDependencyContext(fs::path("D:/npide_isystem_proj/main.cpp"), "");

    const auto normalized = [](std::string value) {
        for (char& c : value) {
            if (c == '\\') c = '/';
        }
        return value;
    };
    const auto endsWithDirectory = [&context, &normalized](std::string_view expectedSuffix) {
        for (const fs::path& directory : context.includeDirectories) {
            if (normalized(path::PathToUtf8(directory)).ends_with(expectedSuffix)) return true;
        }
        return false;
    };
    std::string includeDirsLog;
    for (const fs::path& directory : context.includeDirectories) {
        includeDirsLog += normalized(path::PathToUtf8(directory)) + " | ";
    }
    INFO("include dirs: " << includeDirsLog);
    CHECK(endsWithDirectory("/opt/inc"));
    CHECK(endsWithDirectory("/opt/inc2"));
    CHECK(endsWithDirectory("/opt/inc3"));
    CHECK(endsWithDirectory("/opt/plain"));

    std::error_code error;
    fs::remove(database, error);
}

TEST_CASE("ContextDependencyResolver virtual luarc forces runtime.plugin empty",
          "[intel][batch][resolver][security]") {
    ContextDependencyResolver resolver;
    const DependencyContext context =
        resolver.buildDependencyContext(fs::path("D:/npide_lua_proj/main.lua"), "print(1)");
    REQUIRE_FALSE(context.virtualLuarc.empty());
    // The generated virtual .luarc.json is the only one forwarded to LuaLS.
    CHECK(context.virtualLuarc.find("runtime.plugin") != std::string::npos);
    CHECK(context.virtualLuarc.find("\"runtime.plugin\": \"\"") != std::string::npos);
    CHECK(context.virtualLuarc.find("evil") == std::string::npos);
}
