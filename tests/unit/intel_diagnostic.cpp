// SPDX-License-Identifier: MIT
// Syntax diagnostics: DocumentAnalyzer + DiagnosticBus (FR-11 / FR-13 / W4.4).
#include "catch_amalgamated.hpp"

#include <memory>
#include <string>
#include <vector>

#include "core/TextCodec.hpp"
#include "editor/TextDocument.hpp"
#include "intelligence/DiagnosticBus.hpp"
#include "intelligence/DocumentAnalyzer.hpp"
#include "intel_test_util.hpp"

using namespace npide;

namespace {

AnalyzerOptions testOptions() {
    AnalyzerOptions options;
    options.frameBudgetMs = 1000.0;
    options.viewportPadding = 100;
    return options;
}

std::shared_ptr<TextDocument> makeDocument(const char* path, std::string text) {
    std::string error;
    TextMetadata metadata;
    auto document = TextDocument::fromText(std::filesystem::path(path), std::move(text), metadata, &error);
    REQUIRE(document != nullptr);
    CHECK(error.empty());
    return document;
}

bool hasDiagnostic(const std::vector<Diagnostic>& diagnostics, std::string_view needle) {
    for (const Diagnostic& diagnostic : diagnostics) {
        if (diagnostic.message.find(needle) != std::string::npos) return true;
    }
    return false;
}

}  // namespace

TEST_CASE("missing semicolon is reported precisely in C++", "[intel][diagnostic]") {
    auto bus = std::make_shared<DiagnosticBus>();
    DocumentAnalyzer analyzer(bus, testOptions());
    auto document = makeDocument("D:/npide_test/missing_semicolon.cpp",
                                 "int add(int a, int b) {\n    int sum = a + b\n    return sum;\n}\n");
    analyzer.setDocument(document);
    analyzer.setLanguage(LanguageId::Cpp);
    const AnalysisResult& result = analyzer.analyze(true);
    REQUIRE(result.treeSitterAvailable);
    CHECK_FALSE(result.degraded);
    analyzer.publishSyntaxDiagnostics();

    const std::vector<Diagnostic> busDiagnostics = bus->forFile(document->displayPath());
    REQUIRE_FALSE(busDiagnostics.empty());
    std::string diagnosticDump;
    for (const Diagnostic& diagnostic : busDiagnostics) {
        diagnosticDump += "<" + diagnostic.source + "|" + diagnostic.code + "|line " +
                          std::to_string(diagnostic.range.start.line) + "|" + diagnostic.message + "> ";
    }
    INFO("diagnostics: " << diagnosticDump);
    CHECK(hasDiagnostic(busDiagnostics, "缺少 ';'"));
    bool precise = false;
    for (const Diagnostic& diagnostic : busDiagnostics) {
        if (diagnostic.message.find("缺少 ';'") == std::string::npos) continue;
        CHECK(diagnostic.source == "tree-sitter");
        CHECK(diagnostic.code == "missing-semicolon");
        // The missing ';' belongs to the `int sum = a + b` line (0-based line 1).
        CHECK(diagnostic.range.start.line == 1);
        precise = true;
    }
    CHECK(precise);
    CHECK(bus->errorCount(document->displayPath()) >= 1);
    CHECK(bus->totalErrors() >= 1);
}

TEST_CASE("Lua missing end produces a tree-sitter diagnostic", "[intel][diagnostic]") {
    auto bus = std::make_shared<DiagnosticBus>();
    DocumentAnalyzer analyzer(bus, testOptions());
    auto document = makeDocument("D:/npide_test/missing_end.lua",
                                 "function add(a, b)\n    return a + b\n");
    analyzer.setDocument(document);
    analyzer.setLanguage(LanguageId::Lua);
    const AnalysisResult& result = analyzer.analyze(true);
    REQUIRE(result.treeSitterAvailable);
    analyzer.publishSyntaxDiagnostics();
    const std::vector<Diagnostic> diagnostics = bus->forFile(document->displayPath());
    REQUIRE_FALSE(diagnostics.empty());
    bool hasError = false;
    for (const Diagnostic& diagnostic : diagnostics) {
        if (diagnostic.severity == Severity::Error) hasError = true;
    }
    CHECK(hasError);
}

TEST_CASE("strict JSON reports trailing commas and unclosed braces", "[intel][diagnostic]") {
    auto bus = std::make_shared<DiagnosticBus>();
    DocumentAnalyzer analyzer(bus, testOptions());
    auto document = makeDocument("D:/npide_test/strict.json", "{\n  \"a\": 1,\n}\n");
    analyzer.setDocument(document);
    analyzer.setLanguage(LanguageId::Json);
    analyzer.analyze(true);
    analyzer.publishSyntaxDiagnostics();
    std::vector<Diagnostic> diagnostics = bus->forFile(document->displayPath());
    REQUIRE_FALSE(diagnostics.empty());
    CHECK(hasDiagnostic(diagnostics, "尾随逗号"));
    bool precise = false;
    for (const Diagnostic& diagnostic : diagnostics) {
        if (diagnostic.code != "trailing-comma") continue;
        CHECK(diagnostic.range.start.line == 2);
        CHECK(diagnostic.range.start.column == 0);
        precise = true;
    }
    CHECK(precise);

    auto bus2 = std::make_shared<DiagnosticBus>();
    DocumentAnalyzer unclosedAnalyzer(bus2, testOptions());
    auto unclosedDocument = makeDocument("D:/npide_test/unclosed.json", "{\n  \"a\": [1, 2\n");
    unclosedAnalyzer.setDocument(unclosedDocument);
    unclosedAnalyzer.setLanguage(LanguageId::Json);
    unclosedAnalyzer.analyze(true);
    unclosedAnalyzer.publishSyntaxDiagnostics();
    const std::vector<Diagnostic> unclosedDiagnostics = bus2->forFile(unclosedDocument->displayPath());
    REQUIRE_FALSE(unclosedDiagnostics.empty());
    CHECK(hasDiagnostic(unclosedDiagnostics, "括号未闭合"));
}

TEST_CASE("JSONC tolerates comments and trailing commas", "[intel][diagnostic]") {
    auto bus = std::make_shared<DiagnosticBus>();
    DocumentAnalyzer analyzer(bus, testOptions());
    auto document = makeDocument("D:/npide_test/settings.jsonc",
                                 "{\n  // comment\n  \"a\": 1,\n  \"b\": [1, 2,],\n}\n");
    analyzer.setDocument(document);
    analyzer.setLanguage(LanguageId::Jsonc);
    analyzer.analyze(true);
    analyzer.publishSyntaxDiagnostics();
    const std::vector<Diagnostic> diagnostics = bus->forFile(document->displayPath());
    CHECK(diagnostics.empty());
}

TEST_CASE("diagnostic bus deduplicates and aggregates severities", "[intel][diagnostic]") {
    DiagnosticBus bus;
    Diagnostic error;
    error.range = Range{Position{1, 0}, Position{1, 4}};
    error.severity = Severity::Error;
    error.message = "boom";
    error.source = "tree-sitter";
    Diagnostic duplicate = error;
    Diagnostic warning;
    warning.range = Range{Position{2, 1}, Position{2, 5}};
    warning.severity = Severity::Warning;
    warning.message = "careful";
    warning.source = "clangd";

    bus.replace("tree-sitter", "a.cpp", {error, duplicate});
    bus.replace("clangd", "a.cpp", {warning});
    const std::vector<Diagnostic> diagnostics = bus.forFile("a.cpp");
    CHECK(diagnostics.size() == 2);
    CHECK(bus.errorCount("a.cpp") == 1);
    CHECK(bus.warningCount("a.cpp") == 1);
    CHECK(bus.totalErrors() == 1);
    CHECK(bus.totalWarnings() == 1);
    for (const Diagnostic& diagnostic : diagnostics) CHECK(diagnostic.file == "a.cpp");

    bus.clearFile("a.cpp");
    CHECK(bus.forFile("a.cpp").empty());
    CHECK(bus.totalErrors() == 0);
}
