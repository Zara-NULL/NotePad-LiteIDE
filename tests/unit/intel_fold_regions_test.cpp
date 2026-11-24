// SPDX-License-Identifier: MIT
// v1.3.0 八次审查 RAC-55 / BR-60 / HL-R8-01: DocumentAnalyzer::analyze() must
// publish fold regions through AnalysisResult::folds for every Tree-sitter
// language (and the lexical/rule-only languages with block structure) so the
// viewport gutter can draw fold arrows without any lazy query.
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
#include "intelligence/LanguageRegistry.hpp"
#include "intelligence/Types.hpp"

using namespace npide;

namespace {

namespace fs = std::filesystem;

struct FoldSample {
    LanguageId language;
    const char* name;
    const char* text;
};

std::shared_ptr<TextDocument> MakeDocument(const char* displayName, const std::string& text) {
    std::string error;
    auto document = TextDocument::fromText(fs::path(displayName), text, TextMetadata{}, &error);
    REQUIRE(document != nullptr);
    return document;
}

struct FoldFixture {
    std::shared_ptr<DiagnosticBus> bus = std::make_shared<DiagnosticBus>();
    DocumentAnalyzer analyzer{bus, AnalyzerOptions{}};
    std::shared_ptr<TextDocument> document;

    FoldFixture(const char* name, const std::string& text, LanguageId language) {
        document = MakeDocument(name, text);
        analyzer.setDocument(document);
        analyzer.setLanguage(language);
        analyzer.setViewport(0, 200);
    }
};

void CheckFoldsValid(const std::vector<FoldRegion>& folds, std::size_t lineCount,
                     const char* languageName) {
    for (const FoldRegion& fold : folds) {
        INFO("language=" << languageName << " fold=" << fold.startLine << ".." << fold.endLine);
        CHECK(fold.endLine > fold.startLine);
        CHECK(fold.endLine < lineCount);
    }
}

std::size_t LineCountOf(std::string_view text) {
    // Upper bound: every '\n' may start another logical line.
    std::size_t lines = 1;
    for (const char c : text) {
        if (c == '\n') ++lines;
    }
    return lines;
}

}  // namespace

TEST_CASE("analyze() publishes folds for every Tree-sitter language (RAC-55 / BR-60)",
          "[intel][folds][v130]") {
    const FoldSample samples[] = {
        {LanguageId::Cpp, "fold.cpp",
         "#include <vector>\n\nnamespace demo {\n\nint add(int a, int b) {\n    return a + b;\n}\n\n"
         "int sub(int a, int b) {\n    return a - b;\n}\n\n}  // namespace demo\n"},
        {LanguageId::C, "fold.c",
         "int add(int a, int b) {\n    if (a > 0) {\n        return a + b;\n    }\n    return b;\n}\n"},
        {LanguageId::Lua, "fold.lua",
         "local module = {}\n\nfunction module.add(a, b)\n    if a then\n        return a + b\n    end\n"
         "    return b\nend\n\nreturn module\n"},
        {LanguageId::Json, "fold.json",
         "{\n  \"name\": \"demo\",\n  \"nested\": {\n    \"enabled\": true\n  },\n"
         "  \"values\": [\n    1,\n    2\n  ]\n}\n"},
        {LanguageId::Jsonc, "fold.jsonc",
         "// config\n{\n  \"nested\": {\n    \"enabled\": true\n  }\n}\n"},
        {LanguageId::Markdown, "fold.md",
         "# Title\n\nintro line\n\n## Section\n\nbody text\n\n### Sub\n\nsub text\n\n## Section 2\n\n"
         "more text\n"},
        {LanguageId::CMake, "fold.cmake",
         "function(add_target name)\n  set(SRC main.cpp)\n  if(WIN32)\n    set(SRC ${SRC} win.cpp)\n"
         "  endif()\nendfunction()\n"},
        {LanguageId::PowerShell, "fold.ps1",
         "function Get-Thing {\n    $value = 1\n    if ($value -gt 0) {\n        return $value\n    }\n"
         "    return 0\n}\n"},
        {LanguageId::Batch, "fold.bat",
         "@echo off\n:start\necho hello\ngoto :end\n:end\nexit /b 0\n"},
#if defined(NPIDE_HAS_P1_GRAMMARS)
        {LanguageId::Rust, "fold.rs",
         "fn add(a: i32, b: i32) -> i32 {\n    if a > 0 {\n        return a + b;\n    }\n    b\n}\n"},
        {LanguageId::Go, "fold.go",
         "package main\n\nfunc add(a int, b int) int {\n    if a > 0 {\n        return a + b\n    }\n"
         "    return b\n}\n"},
        {LanguageId::CSharp, "fold.cs",
         "public class Demo {\n    public int Add(int a, int b) {\n        if (a > 0) {\n"
         "            return a + b;\n        }\n        return b;\n    }\n}\n"},
        {LanguageId::JavaScript, "fold.js",
         "function add(a, b) {\n    if (a > 0) {\n        return a + b;\n    }\n    return b;\n}\n"},
        {LanguageId::TypeScript, "fold.ts",
         "function add(a: number, b: number): number {\n    if (a > 0) {\n        return a + b;\n"
         "    }\n    return b;\n}\n"},
        {LanguageId::Yaml, "fold.yaml",
         "server:\n  host: localhost\n  tls:\n    enabled: true\n    port: 8443\nlogging:\n  level: info\n"},
        {LanguageId::Toml, "fold.toml",
         "[package]\nname = \"demo\"\nversion = \"1.0\"\n\n[dependencies]\nserde = \"1.0\"\ntokio = \"1\"\n"},
        {LanguageId::Python, "fold.py",
         "class Demo:\n    def add(self, a, b):\n        if a > 0:\n            return a + b\n"
         "        return b\n\n    def sub(self, a, b):\n        return a - b\n"},
        {LanguageId::Shell, "fold.sh",
         "greet() {\n    echo \"hello\"\n    if [ -n \"$1\" ]; then\n        echo \"$1\"\n    fi\n}\n"
         "greet world\n"},
#endif
    };

    for (const FoldSample& sample : samples) {
        INFO("language=" << ToString(sample.language));
        FoldFixture fixture(sample.name, sample.text, sample.language);
        const AnalysisResult& result = fixture.analyzer.analyze(true);
        INFO("language=" << ToString(sample.language) << " result.folds=" << result.folds.size());
        CHECK_FALSE(result.folds.empty());
        CheckFoldsValid(result.folds, LineCountOf(sample.text), ToString(sample.language));
        // lastResult() must expose the same index without a lazy query.
        CHECK(fixture.analyzer.lastResult().folds.size() == result.folds.size());
    }
}

TEST_CASE("analyze() publishes section folds for rule-only INI/Makefile documents",
          "[intel][folds][v130]") {
    struct Sample {
        LanguageId language;
        const char* name;
        const char* text;
    };
    const Sample samples[] = {
        {LanguageId::Ini, "fold.ini",
         "; comment\n[core]\nname = demo\nport = 8080\n\n[logging]\nlevel = info\nfile = app.log\n"},
        {LanguageId::Makefile, "fold.mk",
         "CC = gcc\n\nall: build\n\t$(CC) -o app main.c\n\nclean:\n\trm -f app\n"},
        {LanguageId::Java, "Fold.java",
         "public class Demo {\n    public int add(int a, int b) {\n        return a + b;\n    }\n}\n"},
        {LanguageId::Css, "fold.css",
         ".box {\n    color: red;\n    margin: 8px;\n}\n"},
        {LanguageId::Html, "fold.html",
         "<!DOCTYPE html>\n<html>\n<head>\n<title>demo</title>\n</head>\n<body>\n<p>hello</p>\n"
         "</body>\n</html>\n"},
        {LanguageId::Xml, "fold.xml",
         "<?xml version=\"1.0\"?>\n<root>\n  <item>\n    <name>demo</name>\n  </item>\n</root>\n"},
        {LanguageId::Dockerfile, "Dockerfile",
         "FROM alpine:3.20\nRUN apk add build-base\n\nFROM scratch\nCOPY --from=0 /app /app\n"},
        {LanguageId::Sql, "fold.sql",
         "BEGIN;\n  CREATE TABLE t (id INT);\n  INSERT INTO t VALUES (1);\nEND;\n"},
    };
    for (const Sample& sample : samples) {
        INFO("language=" << ToString(sample.language));
        FoldFixture fixture(sample.name, sample.text, sample.language);
        const AnalysisResult& result = fixture.analyzer.analyze(true);
        INFO("language=" << ToString(sample.language) << " result.folds=" << result.folds.size());
        CHECK_FALSE(result.folds.empty());
        CheckFoldsValid(result.folds, LineCountOf(sample.text), ToString(sample.language));
    }
}

TEST_CASE("fold index stays published across incremental edits (RAC-55)",
          "[intel][folds][v130]") {
    std::string text =
        "int add(int a, int b) {\n    return a + b;\n}\n\nint sub(int a, int b) {\n"
        "    return a - b;\n}\n";
    FoldFixture fixture("incremental.cpp", text, LanguageId::Cpp);
    const AnalysisResult& first = fixture.analyzer.analyze(true);
    REQUIRE_FALSE(first.folds.empty());
    const std::size_t foldsBefore = first.folds.size();

    // Type one line into the first function body.
    const std::size_t insertOffset = text.find("    return a + b;");
    REQUIRE(insertOffset != std::string::npos);
    const std::string inserted = "    int local = 1;\n";
    fixture.document->insertText(insertOffset, inserted);
    DocumentChange change;
    change.offset = insertOffset;
    change.removedLength = 0;
    change.insertedLength = inserted.size();
    change.oldRevision = fixture.document->revision() - 1;
    change.newRevision = fixture.document->revision();
    fixture.analyzer.notifyChange(change);
    const auto incrementalStart = std::chrono::steady_clock::now();
    const AnalysisResult& second = fixture.analyzer.analyze(true);
    const double incrementalMs = std::chrono::duration<double, std::milli>(
                                     std::chrono::steady_clock::now() - incrementalStart)
                                     .count();
    INFO("incremental analyze after one typed line: " << incrementalMs << " ms");
#if defined(NDEBUG)
    CHECK(incrementalMs < 200.0);
#else
    // Debug /Od is far slower; this is only a sanity bound, not the Release gate.
    CHECK(incrementalMs < 3000.0);
#endif
    CHECK_FALSE(second.folds.empty());
    CHECK(second.folds.size() <= foldsBefore + 1);

    // The lazy query path rebuilds the exact index again and back-fills the result.
    const std::vector<FoldRegion> exact = fixture.analyzer.foldRegions();
    CHECK_FALSE(exact.empty());
    CHECK(fixture.analyzer.lastResult().folds.size() == exact.size());
}

TEST_CASE("folds are not published when the analyzer disables them",
          "[intel][folds][v130]") {
    AnalyzerOptions options;
    options.enableFolds = false;
    auto bus = std::make_shared<DiagnosticBus>();
    DocumentAnalyzer analyzer(bus, options);
    std::string text = "int add(int a, int b) {\n    return a + b;\n}\n";
    auto document = MakeDocument("nofold.cpp", text);
    analyzer.setDocument(document);
    analyzer.setLanguage(LanguageId::Cpp);
    analyzer.setViewport(0, 50);
    const AnalysisResult& result = analyzer.analyze(true);
    CHECK(result.folds.empty());
}
