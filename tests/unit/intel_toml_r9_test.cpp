// SPDX-License-Identifier: MIT
// v1.4.0 九次审查 RAC-62 / RAC-63 / BR-71 / BR-72 / BR-78 / T1.1 / T1.2:
// TOML 1.0 full-chain regression (Tree-sitter query captures, three-quote and
// literal-string semantics in every scanner, `#` comments without whitespace,
// quoted headers, inline tables, ISO-8601 values, inf/nan, table folds, C
// diagnostic suppression) plus the C# 6-quote, SyntaxRuleEngine concurrency and
// Shell if/fi fold tails.
#include "catch_amalgamated.hpp"

#include <atomic>
#include <cstddef>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "core/LanguageId.hpp"
#include "core/TextCodec.hpp"
#include "editor/TextDocument.hpp"
#include "intelligence/BreadcrumbTracker.hpp"
#include "intelligence/DiagnosticBus.hpp"
#include "intelligence/DocumentAnalyzer.hpp"
#include "intelligence/HighlightMapper.hpp"
#include "intelligence/SyntaxRuleEngine.hpp"
#include "intelligence/Types.hpp"
#include "intelligence/WorkspaceSymbolIndex.hpp"
#include "intel_test_util.hpp"

using namespace npide;

namespace {

namespace fs = std::filesystem;

std::size_t LineCount(std::string_view text) {
    std::size_t lines = 1;
    for (const char c : text) {
        if (c == '\n') ++lines;
    }
    return lines;
}

// Last span covering the byte wins, matching the renderer/overlay semantics.
StyleId StyleAt(const std::vector<StyledSpan>& spans, std::string_view text, std::string_view needle,
                std::size_t occurrence = 0) {
    std::size_t position = std::string_view::npos;
    std::size_t from = 0;
    for (std::size_t i = 0; i <= occurrence; ++i) {
        position = text.find(needle, from);
        if (position == std::string_view::npos) return StyleId::Plain;
        from = position + 1;
    }
    std::size_t line = 0;
    std::size_t column = 0;
    for (std::size_t i = 0; i < position; ++i) {
        if (text[i] == '\n') {
            ++line;
            column = 0;
        } else {
            ++column;
        }
    }
    StyleId result = StyleId::Plain;
    for (const StyledSpan& span : spans) {
        if (span.line != line) continue;
        if (column >= span.startColumn && column < span.endColumn) result = span.style;
    }
    return result;
}

std::vector<StyledSpan> Lexical(std::string_view text, LanguageId language) {
    return HighlightMapper::lexicalHighlights(text, language, 0, 1000);
}

StyleId LexStyleAt(std::string_view text, LanguageId language, std::string_view needle,
                   std::size_t occurrence = 0) {
    return StyleAt(Lexical(text, language), text, needle, occurrence);
}

std::shared_ptr<TextDocument> MakeDocument(const fs::path& path, const std::string& text) {
    std::string error;
    auto document = TextDocument::fromText(path, text, TextMetadata{}, &error);
    REQUIRE(document != nullptr);
    return document;
}

struct AnalyzerFixture {
    std::shared_ptr<DiagnosticBus> bus = std::make_shared<DiagnosticBus>();
    DocumentAnalyzer analyzer{bus, AnalyzerOptions{}};
    std::shared_ptr<TextDocument> document;

    AnalyzerFixture(const fs::path& path, const std::string& text, LanguageId language) {
        document = MakeDocument(path, text);
        analyzer.setDocument(document);
        analyzer.setLanguage(language);
        analyzer.setViewport(0, 1000);
        analyzer.analyze(true);
    }
};

bool HasFoldStartingAt(const std::vector<FoldRegion>& folds, Size line) {
    for (const FoldRegion& fold : folds) {
        if (fold.startLine == line) return true;
    }
    return false;
}

}  // namespace

// ---------------------------------------------------------------------------
// T1.1 / RAC-62: Tree-sitter query must paint only the key nodes.
// ---------------------------------------------------------------------------
TEST_CASE("TOML tree-sitter captures keys only, never the whole pair (RAC-62)",
          "[intel][toml][query][v140]") {
    const std::string text =
        "a.b.c = 1\n"
        "\"a.b\" = 2\n"
        "arr = [1, 2]\n"
        "[table]\n"
        "name = \"demo\"\n"
        "[\"a]b\"]\n"
        "key2 = 2\n"
        "special = inf\n"
        "created = 2026-01-01T00:00:00Z\n";
    AnalyzerFixture fixture("query.toml", text, LanguageId::Toml);
    const AnalysisResult& result = fixture.analyzer.analyze(true);
    INFO("treeSitterAvailable=" << result.treeSitterAvailable
                               << " highlights=" << result.highlights.size());
    REQUIRE(result.treeSitterAvailable);

    // Dotted key: every level shares the property colour.
    CHECK(StyleAt(result.highlights, text, "a") == StyleId::Property);
    CHECK(StyleAt(result.highlights, text, "b") == StyleId::Property);
    CHECK(StyleAt(result.highlights, text, "c") == StyleId::Property);
    // The `=` separator and the value are NOT swallowed by @property.
    CHECK(StyleAt(result.highlights, text, "=") != StyleId::Property);
    CHECK(StyleAt(result.highlights, text, "1") != StyleId::Property);
    // Quoted key is key text (property), the value stays a number.
    CHECK(StyleAt(result.highlights, text, "a.b") == StyleId::Property);
    CHECK(StyleAt(result.highlights, text, "2") != StyleId::Property);
    // Section header uses the unified Type style; its pair keys stay Property.
    CHECK(StyleAt(result.highlights, text, "table") == StyleId::Type);
    CHECK(StyleAt(result.highlights, text, "name") == StyleId::Property);
    CHECK(StyleAt(result.highlights, text, "demo") == StyleId::String);
    // Quoted header with an embedded ']' is still a Type header.
    CHECK(StyleAt(result.highlights, text, "a]b") == StyleId::Type);
    CHECK(StyleAt(result.highlights, text, "key2") == StyleId::Property);
    // Special floats and ISO-8601 date-times are recognised by the grammar.
    CHECK(StyleAt(result.highlights, text, "inf") == StyleId::Number);
    CHECK(StyleAt(result.highlights, text, "2026-01-01T00:00:00Z") == StyleId::String);
}

// ---------------------------------------------------------------------------
// T1.1 / RAC-62: `'...'` and `'''...'''` never honour backslash escapes.
// ---------------------------------------------------------------------------
TEST_CASE("TOML literal strings stop at the second quote (RAC-62)",
          "[intel][toml][lexical][v140]") {
    const std::string singleQuote =
        "path = 'C:\\Users\\name\\'\n"
        "next = 1\n";
    CHECK(LexStyleAt(singleQuote, LanguageId::Toml, "Users") == StyleId::String);
    CHECK(LexStyleAt(singleQuote, LanguageId::Toml, "next") != StyleId::String);
    CHECK(LexStyleAt(singleQuote, LanguageId::Toml, "1") == StyleId::Number);

    const std::string tripleQuote =
        "text = '''C:\\foo\\'''\n"
        "after = 2\n";
    CHECK(LexStyleAt(tripleQuote, LanguageId::Toml, "foo") == StyleId::String);
    CHECK(LexStyleAt(tripleQuote, LanguageId::Toml, "after") != StyleId::String);
    CHECK(LexStyleAt(tripleQuote, LanguageId::Toml, "2") == StyleId::Number);

    // Basic single-line string still honours the escape pair.
    const std::string basic =
        "path = \"C:\\\\dir\\\\\"\n"
        "after = 3\n";
    CHECK(LexStyleAt(basic, LanguageId::Toml, "dir") == StyleId::String);
    CHECK(LexStyleAt(basic, LanguageId::Toml, "after") != StyleId::String);
}

// ---------------------------------------------------------------------------
// T1.1 / RAC-62: `"""..."""` escapes plus 4-5 quote closers.
// ---------------------------------------------------------------------------
TEST_CASE("TOML multi-line basic strings honour escapes and 4-5 quote closers (RAC-62)",
          "[intel][toml][lexical][v140]") {
    const std::string escaped =
        "basic = \"\"\"line1 \\\"\\\"\\\" line2\"\"\"\n"
        "after = 4\n";
    CHECK(LexStyleAt(escaped, LanguageId::Toml, "line1") == StyleId::String);
    CHECK(LexStyleAt(escaped, LanguageId::Toml, "line2") == StyleId::String);
    CHECK(LexStyleAt(escaped, LanguageId::Toml, "after") != StyleId::String);

    const std::string fourQuotes =
        "four = \"\"\"content\"\"\"\"\n"
        "after = 5\n";
    CHECK(LexStyleAt(fourQuotes, LanguageId::Toml, "content") == StyleId::String);
    CHECK(LexStyleAt(fourQuotes, LanguageId::Toml, "after") != StyleId::String);

    const std::string fiveQuotes =
        "five = \"\"\"content\"\"\"\"\"\n"
        "after = 6\n";
    CHECK(LexStyleAt(fiveQuotes, LanguageId::Toml, "content") == StyleId::String);
    CHECK(LexStyleAt(fiveQuotes, LanguageId::Toml, "after") != StyleId::String);

    // Multi-line literal literal body is one string and the next line is code.
    const std::string multilineLiteral =
        "text = '''\n"
        "[not-a-table]\n"
        "'''\n"
        "after = 7\n";
    CHECK(LexStyleAt(multilineLiteral, LanguageId::Toml, "not-a-table") == StyleId::String);
    CHECK(LexStyleAt(multilineLiteral, LanguageId::Toml, "after") != StyleId::String);

    // RAC-62 exact scenario: escaped triple quotes inside a multi-line basic
    // string closed by a 4-quote run.
    const std::string escapedFour =
        "combo = \"\"\"line1 \\\"\\\"\\\" line2\"\"\"\"\n"
        "after = 8\n";
    CHECK(LexStyleAt(escapedFour, LanguageId::Toml, "line1") == StyleId::String);
    CHECK(LexStyleAt(escapedFour, LanguageId::Toml, "line2") == StyleId::String);
    CHECK(LexStyleAt(escapedFour, LanguageId::Toml, "after") != StyleId::String);
}

// ---------------------------------------------------------------------------
// T1.2 / RAC-63: `#` without whitespace, quoted headers, inline tables, dates,
// inf/nan and array-vs-section disambiguation.
// ---------------------------------------------------------------------------
TEST_CASE("TOML comments, quoted keys, dates and special floats lex precisely (RAC-63)",
          "[intel][toml][lexical][v140]") {
    const std::string comments =
        "a = 1#note\n"
        "arr = [1, 2]#(\n";
    CHECK(LexStyleAt(comments, LanguageId::Toml, "note") == StyleId::Comment);
    CHECK(LexStyleAt(comments, LanguageId::Toml, "#(") == StyleId::Comment);
    CHECK(LexStyleAt(comments, LanguageId::Toml, "1") == StyleId::Number);

    const std::string quotedHeader =
        "[\"a]b\"]\n"
        "key = 1\n";
    CHECK(LexStyleAt(quotedHeader, LanguageId::Toml, "a]b") == StyleId::Type);
    CHECK(LexStyleAt(quotedHeader, LanguageId::Toml, "key") == StyleId::Property);

    const std::string dotted = "a.b.c = 1\n";
    CHECK(LexStyleAt(dotted, LanguageId::Toml, "a") == StyleId::Property);
    CHECK(LexStyleAt(dotted, LanguageId::Toml, "b") == StyleId::Property);
    CHECK(LexStyleAt(dotted, LanguageId::Toml, "c") == StyleId::Property);
    CHECK(LexStyleAt(dotted, LanguageId::Toml, "1") == StyleId::Number);

    const std::string inlineTable =
        "point = { foo-bar = 1 }\n"
        "after = 2\n";
    CHECK(LexStyleAt(inlineTable, LanguageId::Toml, "foo-bar") == StyleId::Property);
    CHECK(LexStyleAt(inlineTable, LanguageId::Toml, "1") == StyleId::Number);
    CHECK(LexStyleAt(inlineTable, LanguageId::Toml, "after") == StyleId::Property);

    const std::string temporal =
        "created = 2026-01-01T00:00:00Z\n"
        "midnight = 07:32:00\n"
        "after = 3\n";
    CHECK(LexStyleAt(temporal, LanguageId::Toml, "2026-01-01T00:00:00Z") == StyleId::String);
    CHECK(LexStyleAt(temporal, LanguageId::Toml, "07:32:00") == StyleId::String);
    CHECK(LexStyleAt(temporal, LanguageId::Toml, "after") == StyleId::Property);

    const std::string specialFloats =
        "a = inf\n"
        "b = nan\n"
        "c = +inf\n"
        "d = -nan\n"
        "after = 4\n";
    CHECK(LexStyleAt(specialFloats, LanguageId::Toml, "inf") == StyleId::Number);
    CHECK(LexStyleAt(specialFloats, LanguageId::Toml, "nan") == StyleId::Number);
    CHECK(LexStyleAt(specialFloats, LanguageId::Toml, "+inf") == StyleId::Number);
    CHECK(LexStyleAt(specialFloats, LanguageId::Toml, "-nan") == StyleId::Number);
    CHECK(LexStyleAt(specialFloats, LanguageId::Toml, "after") == StyleId::Property);

    // Array rows starting with '[' must not become fake section headers.
    const std::string nestedArrays =
        "arr = [\n"
        "  [1, 2],\n"
        "  [3, 4]\n"
        "]\n";
    CHECK(LexStyleAt(nestedArrays, LanguageId::Toml, "[1, 2]") != StyleId::Type);
    CHECK(LexStyleAt(nestedArrays, LanguageId::Toml, "[3, 4]") != StyleId::Type);
}

// ---------------------------------------------------------------------------
// T1.2 / RAC-63: `[table]` produces real folds and hierarchical breadcrumbs.
// ---------------------------------------------------------------------------
TEST_CASE("TOML table headers fold and nest breadcrumbs (RAC-63)",
          "[intel][toml][fold][breadcrumb][v140]") {
    const std::string text =
        "[package]\n"
        "name = \"demo\"\n"
        "version = \"1.0\"\n"
        "\n"
        "[dependencies]\n"
        "serde = \"1.0\"\n"
        "tokio = \"1\"\n"
        "\n"
        "[lists]\n"
        "arr = [\n"
        "  [1, 2],\n"
        "  [3, 4],\n"
        "]\n"
        "[[features]]\n"
        "name = \"highlighting\"\n"
        "enabled = true\n";
    AnalyzerFixture fixture("fold.toml", text, LanguageId::Toml);
    const AnalysisResult& result = fixture.analyzer.analyze(true);
    const std::size_t lines = LineCount(text);
    INFO("folds=" << result.folds.size());
    REQUIRE_FALSE(result.folds.empty());
    for (const FoldRegion& fold : result.folds) {
        CHECK(fold.startLine < fold.endLine);
        CHECK(fold.endLine < lines);
    }
    // [package] folds down to its last key (line 2).
    bool packageFold = false;
    for (const FoldRegion& fold : result.folds) {
        if (fold.startLine == 0 && fold.endLine >= 2) packageFold = true;
    }
    CHECK(packageFold);
    // [lists] folds through its multi-line array (line 12).
    CHECK(HasFoldStartingAt(result.folds, 8));
    // Array-of-tables `[[features]]` is foldable too (line 13).
    CHECK(HasFoldStartingAt(result.folds, 13));

    // Breadcrumbs are hierarchical: package > name.
    const std::size_t nameOffset = text.find("name =");
    REQUIRE(nameOffset != std::string::npos);
    const std::vector<BreadcrumbNode> chain = fixture.analyzer.breadcrumbsAt(nameOffset);
    bool sawPackage = false;
    bool sawName = false;
    for (const BreadcrumbNode& node : chain) {
        if (node.label == "package") sawPackage = true;
        if (node.label == "name") sawName = true;
    }
    CHECK(sawPackage);
    CHECK(sawName);

    // Multi-line strings must not create phantom tables.
    const std::string withString =
        "[strings]\n"
        "text = \"\"\"\n"
        "[not-a-table]\n"
        "\"\"\"\n"
        "after = 1\n";
    AnalyzerFixture stringFixture("fold2.toml", withString, LanguageId::Toml);
    stringFixture.analyzer.analyze(true);
    bool phantom = false;
    for (const OutlineNode& node : stringFixture.analyzer.outline()) {
        if (node.label == "not-a-table") phantom = true;
    }
    CHECK_FALSE(phantom);
}

// ---------------------------------------------------------------------------
// T1.2 / RAC-63: incomplete TOML never reports the C `missing ';'` wording.
// ---------------------------------------------------------------------------
TEST_CASE("TOML diagnostics never report a C semicolon (RAC-63)",
          "[intel][toml][diagnostic][v140]") {
    const std::string text =
        "key = \n"
        "other = 1\n";
    AnalyzerFixture fixture("broken.toml", text, LanguageId::Toml);
    const AnalysisResult& result = fixture.analyzer.analyze(true);
    INFO("treeSitterAvailable=" << result.treeSitterAvailable
                               << " diagnostics=" << result.syntaxDiagnostics.size());
    for (const Diagnostic& diagnostic : result.syntaxDiagnostics) {
        INFO("diagnostic=" << diagnostic.message);
        CHECK(diagnostic.message.find("';'") == std::string::npos);
        CHECK(diagnostic.code != "missing-semicolon");
    }
}

// ---------------------------------------------------------------------------
// T1.1: WorkspaceSymbolIndex masking (completions/references) must share the
// exact same literal-string and `#` semantics.
// ---------------------------------------------------------------------------
TEST_CASE("workspace masking honours TOML literals and comments (RAC-62/RAC-63)",
          "[intel][toml][masking][v140]") {
    const std::string text =
        "path = 'C:\\Users\\name\\'\n"
        "value = 1#note\n"
        "next = 2\n";
    const std::string masked = BlankCommentsAndStrings(text, LanguageId::Toml);
    CHECK(masked.find("Users") == std::string::npos);
    CHECK(masked.find("note") == std::string::npos);
    CHECK(masked.find("next") != std::string::npos);
    CHECK(masked.find("value") != std::string::npos);

    const std::string triple =
        "text = '''C:\\foo\\'''\n"
        "after = 1\n";
    const std::string maskedTriple = BlankCommentsAndStrings(triple, LanguageId::Toml);
    CHECK(maskedTriple.find("foo") == std::string::npos);
    CHECK(maskedTriple.find("after") != std::string::npos);
}

// ---------------------------------------------------------------------------
// T1.1/T1.2: declarative toml.syntax.json rules (degraded / non-Tree-sitter
// path) must keep the same semantics: 4-5 quote closes, literal no-escape,
// section vs array, and the `=` separator must not become Property.
// ---------------------------------------------------------------------------
TEST_CASE("TOML declarative syntax rules match the lexical semantics (RAC-62/63)",
          "[intel][toml][rules][v140]") {
    SyntaxRuleEngine& engine = SyntaxRuleEngine::instance();
    engine.setExternalRulesEnabled(true);
    engine.setResourceDirectory(fs::path());
    const std::string text =
        "# note\n"
        "[section] # tail\n"
        "name = \"value\"\n"
        "arr = [1, 2]\n"
        "path = 'C:\\dir\\'\n"
        "after = 1\n";
    const std::vector<StyledSpan> spans =
        engine.highlight(text, LanguageId::Toml, 0, LineCount(text));
    REQUIRE_FALSE(spans.empty());
    CHECK(StyleAt(spans, text, "section") == StyleId::Type);
    CHECK(StyleAt(spans, text, "tail") == StyleId::Comment);
    CHECK(StyleAt(spans, text, "name") == StyleId::Property);
    CHECK(StyleAt(spans, text, "=") != StyleId::Property);
    CHECK(StyleAt(spans, text, "[1, 2]") != StyleId::Type);
    CHECK(StyleAt(spans, text, "dir") == StyleId::String);
    CHECK(StyleAt(spans, text, "after") == StyleId::Property);

    const std::string triple =
        "text = '''\n"
        "line one\n"
        "'''\n"
        "after = 2\n";
    const std::vector<StyledSpan> tripleSpans =
        engine.highlight(triple, LanguageId::Toml, 0, LineCount(triple));
    CHECK(StyleAt(tripleSpans, triple, "line one") == StyleId::String);
    CHECK(StyleAt(tripleSpans, triple, "after") == StyleId::Property);
}

// ---------------------------------------------------------------------------
// T1.1: BracketScanner must not swallow a line because of a literal `\`.
// ---------------------------------------------------------------------------
TEST_CASE("TOML bracket pairs survive literal backslashes (RAC-62)",
          "[intel][toml][bracket][v140]") {
    const std::string text =
        "path = 'C:\\dir\\'\n"
        "arr = [1, 2]\n";
    AnalyzerFixture fixture("brackets.toml", text, LanguageId::Toml);
    fixture.analyzer.analyze(true);
    const std::size_t open = text.find('[');
    const std::size_t close = text.find(']');
    REQUIRE(open != std::string::npos);
    REQUIRE(close != std::string::npos);
    const std::optional<BracketMatch> match = fixture.analyzer.matchBracket(open);
    REQUIRE(match.has_value());
    CHECK(match->closeOffset == close);
}

// ---------------------------------------------------------------------------
// T4.7 / BR-78: C# 6 quote empty raw string does not swallow the rest of the file.
// ---------------------------------------------------------------------------
TEST_CASE("C# six-quote empty raw string does not swallow the document (BR-78)",
          "[intel][csharp][lexical][v140]") {
    const std::string text =
        "var empty = \"\"\"\"\"\";\n"
        "int after = 1;\n";
    const std::vector<StyledSpan> spans = Lexical(text, LanguageId::CSharp);
    CHECK(StyleAt(spans, text, "empty") != StyleId::String);
    CHECK(StyleAt(spans, text, "after") != StyleId::String);
    CHECK(StyleAt(spans, text, "1") == StyleId::Number);

    const std::string masked = BlankCommentsAndStrings(text, LanguageId::CSharp);
    CHECK(masked.find("after") != std::string::npos);
    CHECK(masked.find("1") != std::string::npos);
}

// ---------------------------------------------------------------------------
// T4.7 / BR-78: SyntaxRuleEngine concurrent reload must not dangle.
// ---------------------------------------------------------------------------
TEST_CASE("SyntaxRuleEngine highlight survives concurrent rule reload (BR-78)",
          "[intel][engine][concurrency][v140]") {
    SyntaxRuleEngine& engine = SyntaxRuleEngine::instance();
    engine.setExternalRulesEnabled(true);
    engine.setResourceDirectory(fs::path());
    std::atomic<bool> stop{false};
    std::atomic<int> emptyResults{0};
    std::vector<std::thread> readers;
    readers.reserve(4);
    for (int i = 0; i < 4; ++i) {
        readers.emplace_back([&engine, &stop, &emptyResults]() {
            while (!stop.load(std::memory_order_relaxed)) {
                const std::vector<StyledSpan> spans =
                    engine.highlight("name = \"value\"\nport = 8080\n", LanguageId::Toml, 0, 2);
                if (spans.empty()) emptyResults.fetch_add(1, std::memory_order_relaxed);
            }
        });
    }
    for (int i = 0; i < 20; ++i) {
        // Drops and reloads every rule set while the readers scan.
        engine.setResourceDirectory(fs::path());
    }
    stop.store(true, std::memory_order_relaxed);
    for (std::thread& reader : readers) reader.join();
    CHECK(emptyResults.load() == 0);
    // The embedded rules are still usable after the churn.
    engine.setResourceDirectory(fs::path());
    const std::vector<StyledSpan> spans = engine.highlight("name = \"value\"\n", LanguageId::Toml, 0, 1);
    CHECK_FALSE(spans.empty());
}

// ---------------------------------------------------------------------------
// T0.1 / TOML-R10-01 / RAC-71: malformed `HH:MM` prefixes must not leak
// `std::string_view::npos` (SIZE_MAX) into `emitSpan()` and read out of bounds.
// The whole lexical pass is also exercised with a viewport range so the
// renderer-facing path is covered.
// ---------------------------------------------------------------------------
TEST_CASE("malformed TOML temporal prefixes never read out of bounds (RAC-71)",
          "[intel][toml][lexical][r10][oob]") {
    const std::string text =
        "a = 12:xx\n"
        "b = 07:3\n"
        "c = 1:\n"
        "d = 12:34:\n"
        "valid = 07:32:00\n"
        "after = 33\n";
    // Must not crash / must not be flagged by ASan. The malformed tokens stay
    // unstyled, the valid local time is still a String and the next line parses.
    const std::vector<StyledSpan> spans = Lexical(text, LanguageId::Toml);
    CHECK(StyleAt(spans, text, "07:32:00") == StyleId::String);
    CHECK(StyleAt(spans, text, "after") == StyleId::Property);
    CHECK(StyleAt(spans, text, "33") == StyleId::Number);
    for (const StyledSpan& span : spans) {
        INFO("span line=" << span.line << " [" << span.startColumn << "," << span.endColumn
                          << ")");
        CHECK(span.line < LineCount(text));
    }

    // Input ending exactly on a malformed prefix (end-of-document boundary).
    const std::string eofText = "x = 12:";
    const std::vector<StyledSpan> eofSpans = Lexical(eofText, LanguageId::Toml);
    for (const StyledSpan& span : eofSpans) {
        CHECK(span.line < LineCount(eofText));
        CHECK(span.startColumn <= span.endColumn);
    }

    // The analyzer path (Tree-sitter + lexical fallback) must survive as well.
    AnalyzerFixture fixture("temporal.toml", text, LanguageId::Toml);
    const AnalysisResult& result = fixture.analyzer.analyze(true);
    CHECK(StyleAt(result.highlights, text, "after") == StyleId::Property);
    for (const StyledSpan& span : result.highlights) {
        CHECK(span.line < LineCount(text));
    }
}

// ---------------------------------------------------------------------------
// T0.1 / TOML-R10-02 / RAC-80: an unterminated single-line string stops at EOL
// instead of swallowing every following line (both scanners).
// ---------------------------------------------------------------------------
TEST_CASE("unterminated TOML single-line strings stop at end of line (RAC-80)",
          "[intel][toml][lexical][r10][string]") {
    const std::string literal =
        "name = 'unterminated\n"
        "next = 1\n"
        "third = 2\n";
    CHECK(StyleAt(Lexical(literal, LanguageId::Toml), literal, "next") == StyleId::Property);
    CHECK(StyleAt(Lexical(literal, LanguageId::Toml), literal, "1") == StyleId::Number);
    CHECK(StyleAt(Lexical(literal, LanguageId::Toml), literal, "\n") != StyleId::String);

    const std::string basic =
        "name = \"unterminated\n"
        "next = 1\n";
    CHECK(StyleAt(Lexical(basic, LanguageId::Toml), basic, "next") == StyleId::Property);
    CHECK(StyleAt(Lexical(basic, LanguageId::Toml), basic, "1") == StyleId::Number);

    // CRLF input: `\r` also terminates a single-line literal.
    const std::string crlf =
        "name = 'unterminated\r\n"
        "next = 1\r\n";
    CHECK(StyleAt(Lexical(crlf, LanguageId::Toml), crlf, "next") == StyleId::Property);

    // Analyzer masking uses its own scanner: line 2 must stay visible.
    AnalyzerFixture fixture("unterminated.toml", literal, LanguageId::Toml);
    const AnalysisResult& result = fixture.analyzer.analyze(true);
    CHECK(StyleAt(result.highlights, literal, "next") == StyleId::Property);
    CHECK(StyleAt(result.highlights, literal, "2") == StyleId::Number);
}

// ---------------------------------------------------------------------------
// T0.3 / TOML-R10-02 / BR-81 / RAC-80: parent table folds cover child tables,
// header trailing comments parse, and quoted keys may contain '='.
// ---------------------------------------------------------------------------
TEST_CASE("TOML parent folds cover child tables and comment headers (BR-81/RAC-80)",
          "[intel][toml][fold][breadcrumb][r10]") {
    const std::string text =
        "[a]\n"
        "top = \"v\"\n"
        "[a.b]\n"
        "deep = 1\n"
        "[a.b.c]\n"
        "deeper = 2\n"
        "[other] # trailing comment\n"
        "quoted = 1\n"
        "\"a=b\" = 2\n"
        "last = 3\n";
    AnalyzerFixture fixture("nested.toml", text, LanguageId::Toml);
    const AnalysisResult& result = fixture.analyzer.analyze(true);
    const std::size_t lines = LineCount(text);
    INFO("folds=" << result.folds.size());
    REQUIRE_FALSE(result.folds.empty());
    for (const FoldRegion& fold : result.folds) {
        CHECK(fold.startLine < fold.endLine);
        CHECK(fold.endLine < lines);
    }
    // `[a]` (row 0) collapses together with `[a.b]` / `[a.b.c]` (last row 5).
    bool aCoversChildren = false;
    for (const FoldRegion& fold : result.folds) {
        if (fold.startLine == 0 && fold.endLine >= 5) aCoversChildren = true;
    }
    CHECK(aCoversChildren);
    bool abCoversChild = false;
    for (const FoldRegion& fold : result.folds) {
        if (fold.startLine == 2 && fold.endLine >= 5) abCoversChild = true;
    }
    CHECK(abCoversChild);
    // `[other] # trailing comment` must still be a real, foldable section.
    CHECK(HasFoldStartingAt(result.folds, 6));

    // Quoted key containing '=' is one breadcrumb segment: other > a=b.
    const std::size_t quotedOffset = text.find("\"a=b\"");
    REQUIRE(quotedOffset != std::string::npos);
    const std::vector<BreadcrumbNode> chain = fixture.analyzer.breadcrumbsAt(quotedOffset);
    bool sawOther = false;
    bool sawQuotedKey = false;
    for (const BreadcrumbNode& node : chain) {
        if (node.label == "other") sawOther = true;
        if (node.label == "a=b") sawQuotedKey = true;
    }
    CHECK(sawOther);
    CHECK(sawQuotedKey);
}

// ---------------------------------------------------------------------------
// T4.7 / BR-78: Shell if/fi folds.
// ---------------------------------------------------------------------------
TEST_CASE("Shell if/fi blocks are foldable (BR-78)",
          "[intel][shell][fold][v140]") {
    const std::string text =
        "if [ -f build/app ]; then\n"
        "  echo yes\n"
        "else\n"
        "  echo no\n"
        "fi\n"
        "echo done\n";
    AnalyzerFixture fixture("fold.sh", text, LanguageId::Shell);
    const AnalysisResult& result = fixture.analyzer.analyze(true);
    INFO("folds=" << result.folds.size());
    REQUIRE_FALSE(result.folds.empty());
    CHECK(HasFoldStartingAt(result.folds, 0));
    bool coversFi = false;
    for (const FoldRegion& fold : result.folds) {
        if (fold.startLine == 0 && fold.endLine >= 4) coversFi = true;
    }
    CHECK(coversFi);
}
