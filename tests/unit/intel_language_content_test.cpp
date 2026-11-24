// SPDX-License-Identifier: MIT
// v1.3.0 八次审查 T2.2 / BR-61 / HL-R8-02: extension-less documents are upgraded
// by content sniffing on the analysis path (the UI load path additionally
// persists the sniffed language with TextDocument::setLanguage()).
#include "catch_amalgamated.hpp"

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
#include "intelligence/Types.hpp"

using namespace npide;

namespace {

namespace fs = std::filesystem;

std::shared_ptr<TextDocument> MakeDocument(const char* displayName, const std::string& text) {
    std::string error;
    auto document = TextDocument::fromText(fs::path(displayName), text, TextMetadata{}, &error);
    REQUIRE(document != nullptr);
    return document;
}

struct SniffFixture {
    std::shared_ptr<DiagnosticBus> bus = std::make_shared<DiagnosticBus>();
    DocumentAnalyzer analyzer{bus, AnalyzerOptions{}};
    std::shared_ptr<TextDocument> document;

    SniffFixture(const char* name, const std::string& text) {
        document = MakeDocument(name, text);
        analyzer.setDocument(document);
        analyzer.setViewport(0, 100);
    }
};

bool HasStyle(const std::vector<StyledSpan>& spans, StyleId style) {
    for (const StyledSpan& span : spans) {
        if (span.style == style) return true;
    }
    return false;
}

}  // namespace

TEST_CASE("extension-less documents are analysed with the sniffed language (RAC-56)",
          "[intel][language][content][v130]") {
    struct Case {
        const char* name;
        const char* text;
        LanguageId expected;
        StyleId expectedStyle;
    };
    const Case cases[] = {
        {"no_extension_script", "#!/usr/bin/env python3\ndef run():\n    return 1\n",
         LanguageId::Python, StyleId::Keyword},
        {"another_script", "#!/bin/bash\nif true; then\n    echo hi\nfi\n", LanguageId::Shell,
         StyleId::Keyword},
        {"pwsh_script", "#!/usr/bin/env pwsh\n$name = \"x\"\nWrite-Host $name\n",
         LanguageId::PowerShell, StyleId::Variable},
        {"path_with_sh", "#!/usr/local/share/tools/python3\nimport os\n", LanguageId::Python,
         StyleId::Keyword},
    };
    for (const Case& item : cases) {
        INFO("document=" << item.name);
        SniffFixture fixture(item.name, item.text);
        const AnalysisResult& result = fixture.analyzer.analyze(true);
        CHECK(fixture.analyzer.language() == item.expected);
        CHECK(result.language == item.expected);
        CHECK(HasStyle(result.highlights, item.expectedStyle));

        // Re-analysis keeps the sniffed identity (no flicker back to PlainText).
        const AnalysisResult& again = fixture.analyzer.analyze(true);
        CHECK(fixture.analyzer.language() == item.expected);
        CHECK(again.language == item.expected);
    }
}

TEST_CASE("non-code extension-less content stays PlainText after sniffing (RAC-56)",
          "[intel][language][content][v130]") {
    const char* plainCases[] = {"[1,2,3]\n", "key: value\n", "\tindented first line\n"};
    for (const char* text : plainCases) {
        INFO("text=" << text);
        SniffFixture fixture("plain_no_extension", text);
        const AnalysisResult& result = fixture.analyzer.analyze(true);
        CHECK(fixture.analyzer.language() == LanguageId::PlainText);
        CHECK(result.language == LanguageId::PlainText);
    }
}

TEST_CASE("an extension-less document upgrades when its first line becomes a shebang (RAC-56)",
          "[intel][language][content][v130]") {
    SniffFixture fixture("draft_script", "echo hello\n");
    const AnalysisResult& before = fixture.analyzer.analyze(true);
    CHECK(fixture.analyzer.language() == LanguageId::PlainText);
    CHECK(before.language == LanguageId::PlainText);

    // The user types a shebang at the top: the next analysis must pick it up.
    const std::string shebang = "#!/usr/bin/env bash\n";
    fixture.document->insertText(0, shebang);
    fixture.analyzer.notifyFullReload();
    const AnalysisResult& after = fixture.analyzer.analyze(true);
    CHECK(fixture.analyzer.language() == LanguageId::Shell);
    CHECK(after.language == LanguageId::Shell);
    CHECK_FALSE(after.highlights.empty());
}

TEST_CASE("a real Makefile recipe in an extension-less file is recognised (RAC-56)",
          "[intel][language][content][v130]") {
    SniffFixture fixture("build_rules", "CC = gcc\n\nall: app\n\t$(CC) -o app main.c\n");
    const AnalysisResult& result = fixture.analyzer.analyze(true);
    CHECK(fixture.analyzer.language() == LanguageId::Makefile);
    CHECK(result.language == LanguageId::Makefile);
    CHECK_FALSE(result.highlights.empty());
}
