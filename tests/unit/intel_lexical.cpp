// SPDX-License-Identifier: MIT
// v1.1.2 T1.1-T1.4 lexical regression: C# literals/keywords, Rust lifetimes,
// Python triple strings, JS/TS templates, YAML/TOML keys & comment brackets,
// unique LanguageId mapping and non-Tree-sitter navigation fallback.
#include "catch_amalgamated.hpp"

#include <cstddef>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "core/LanguageId.hpp"
#include "core/PathUtil.hpp"
#include "core/ThreadPool.hpp"
#include "core/TextCodec.hpp"
#include "editor/TextDocument.hpp"
#include "intelligence/DiagnosticBus.hpp"
#include "intelligence/DocumentAnalyzer.hpp"
#include "intelligence/HighlightMapper.hpp"
#include "intelligence/LanguageRegistry.hpp"
#include "intelligence/Types.hpp"
#include "intelligence/WorkspaceSymbolIndex.hpp"
#include "intel_test_util.hpp"

using namespace npide;

namespace {

namespace fs = std::filesystem;

StyleId StyleAt(std::string_view text, LanguageId language, std::string_view needle,
                std::size_t occurrence = 0) {
    std::size_t position = std::string_view::npos;
    std::size_t searchFrom = 0;
    for (std::size_t i = 0; i <= occurrence; ++i) {
        position = text.find(needle, searchFrom);
        if (position == std::string_view::npos) return StyleId::Plain;
        searchFrom = position + 1;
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
    const std::vector<StyledSpan> spans = HighlightMapper::lexicalHighlights(text, language, 0, 100000);
    for (const StyledSpan& span : spans) {
        if (span.line != line) continue;
        if (column >= span.startColumn && column < span.endColumn) return span.style;
    }
    return StyleId::Plain;
}

bool HasSpanCovering(std::string_view text, LanguageId language, std::string_view needle,
                     std::size_t occurrence = 0) {
    std::size_t position = std::string_view::npos;
    std::size_t searchFrom = 0;
    for (std::size_t i = 0; i <= occurrence; ++i) {
        position = text.find(needle, searchFrom);
        if (position == std::string_view::npos) return false;
        searchFrom = position + 1;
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
    for (const StyledSpan& span : HighlightMapper::lexicalHighlights(text, language, 0, 100000)) {
        if (span.line == line && column >= span.startColumn && column < span.endColumn) return true;
    }
    return false;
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
        analyzer.setViewport(0, 400);
        analyzer.analyze(true);
    }
};

}  // namespace

TEST_CASE("C# lexer handles literals, preprocessor and modern keywords", "[intel][lexical][csharp]") {
    // case "ok": must be a string, not a Property (jsonKeys regression).
    const std::string switchText =
        "string s = \"x\";\n"
        "switch (s)\n"
        "{\n"
        "    case \"ok\":\n"
        "        break;\n"
        "}\n";
    CHECK(StyleAt(switchText, LanguageId::CSharp, "\"ok\"") == StyleId::String);
    CHECK(StyleAt(switchText, LanguageId::CSharp, "\"ok\"") != StyleId::Property);

    const std::string ternary = "string label = flag ? \"yes\" : \"no\";\n";
    CHECK(StyleAt(ternary, LanguageId::CSharp, "\"yes\"") == StyleId::String);
    CHECK(StyleAt(ternary, LanguageId::CSharp, "\"no\"") == StyleId::String);

    // Preprocessor directives.
    const std::string region = "#region Usings\nusing System;\n#endregion\n";
    CHECK(StyleAt(region, LanguageId::CSharp, "#region") == StyleId::Preprocessor);
    CHECK(StyleAt(region, LanguageId::CSharp, "#endregion") == StyleId::Preprocessor);

    // Modern/contextual keywords.
    const std::string keywords =
        "var async await record init required partial dynamic yield where nameof when with global "
        "get set scoped file\n";
    for (const char* word :
         {"var", "async", "await", "record", "init", "required", "partial", "dynamic", "yield",
          "where", "nameof", "when", "with", "global", "get", "set", "scoped", "file"}) {
        INFO("keyword: " << word);
        CHECK(StyleAt(keywords, LanguageId::CSharp, word) == StyleId::Keyword);
    }

    // Verbatim string @"C:\dir\" must not swallow the following line.
    const std::string verbatim =
        "var path = @\"C:\\Users\\demo\\Documents\\\";\n"
        "var count = 2;\n";
    CHECK(StyleAt(verbatim, LanguageId::CSharp, "C:\\Users") == StyleId::String);
    CHECK(StyleAt(verbatim, LanguageId::CSharp, "Documents") == StyleId::String);
    CHECK(StyleAt(verbatim, LanguageId::CSharp, "count") != StyleId::String);
    CHECK(StyleAt(verbatim, LanguageId::CSharp, "count") == StyleId::Variable);
    CHECK(StyleAt(verbatim, LanguageId::CSharp, "var", 1) == StyleId::Keyword);

    // Doubled quotes inside verbatim strings, then code continues.
    const std::string doubled = "var q = @\"a\"\"b\";\nint z = 1;\n";
    CHECK(StyleAt(doubled, LanguageId::CSharp, "\"\"b") == StyleId::String);
    CHECK(StyleAt(doubled, LanguageId::CSharp, "z") == StyleId::Variable);

    // C# 11 raw string literal (may contain quotes) and interpolated strings.
    const std::string raw =
        "var r = \"\"\"{\"kind\": \"raw\", \"ok\": true}\"\"\";\n"
        "int after = 3;\n";
    CHECK(StyleAt(raw, LanguageId::CSharp, "kind") == StyleId::String);
    CHECK(StyleAt(raw, LanguageId::CSharp, "after") == StyleId::Variable);

    const std::string interpolated =
        "var s = $\"Hello {name} ({age})\";\n"
        "var t = $@\"C:\\dir\\{name}\";\n"
        "int tail = 4;\n";
    CHECK(StyleAt(interpolated, LanguageId::CSharp, "Hello") == StyleId::String);
    CHECK(StyleAt(interpolated, LanguageId::CSharp, "C:\\dir") == StyleId::String);
    CHECK(StyleAt(interpolated, LanguageId::CSharp, "tail") == StyleId::Variable);
}

TEST_CASE("Rust lifetimes are not character literals in lexer or brackets", "[intel][lexical][rust]") {
    const std::string text =
        "fn foo<'a>(x: &'a str, y: &'static str) -> &'_ str {\n"
        "    let ch = 'x';\n"
        "    x\n"
        "}\n";
    CHECK(StyleAt(text, LanguageId::Rust, "'a") == StyleId::Type);
    CHECK(StyleAt(text, LanguageId::Rust, "'static") == StyleId::Type);
    CHECK(StyleAt(text, LanguageId::Rust, "'_") == StyleId::Type);
    // The character literal stays a string, not a lifetime.
    CHECK(StyleAt(text, LanguageId::Rust, "'x'") == StyleId::String);
    // No span may swallow the line: the 'a span is exactly 2 columns wide.
    bool lifetimeSpanOk = false;
    for (const StyledSpan& span : HighlightMapper::lexicalHighlights(text, LanguageId::Rust, 0, 100)) {
        if (span.line == 0 && span.style == StyleId::Type && span.startColumn == 7) {
            lifetimeSpanOk = span.endColumn - span.startColumn == 2;
        }
    }
    CHECK(lifetimeSpanOk);

    AnalyzerFixture fixture("lifetimes.rs", text, LanguageId::Rust);
    const std::size_t open = text.find('(');
    const std::optional<BracketMatch> match = fixture.analyzer.matchBracket(open);
    REQUIRE(match.has_value());
    CHECK(match->openOffset == open);
    CHECK(text[match->closeOffset] == ')');
}

TEST_CASE("Python triple quotes and JS/TS template literals are multi-line strings",
          "[intel][lexical][python][typescript]") {
    const std::string python =
        "s = \"\"\"doc line one\n"
        "doc line two\"\"\"\n"
        "z = 1\n"
        "q = '''single raw'''\n";
    CHECK(StyleAt(python, LanguageId::Python, "doc line one") == StyleId::String);
    CHECK(StyleAt(python, LanguageId::Python, "doc line two") == StyleId::String);
    CHECK(StyleAt(python, LanguageId::Python, "single raw") == StyleId::String);
    CHECK(StyleAt(python, LanguageId::Python, "z") != StyleId::String);

    const std::string typescript =
        "const s = `hello ${name}`;\n"
        "const n = 1;\n";
    CHECK(StyleAt(typescript, LanguageId::TypeScript, "hello") == StyleId::String);
    CHECK(StyleAt(typescript, LanguageId::TypeScript, "name") == StyleId::String);
    CHECK(StyleAt(typescript, LanguageId::TypeScript, "n") != StyleId::String);

    const std::string javascript = "const j = `multi\nline`;\nlet k = 2;\n";
    CHECK(StyleAt(javascript, LanguageId::JavaScript, "multi") == StyleId::String);
    CHECK(StyleAt(javascript, LanguageId::JavaScript, "line") == StyleId::String);
    CHECK(StyleAt(javascript, LanguageId::JavaScript, "k") != StyleId::String);
}

TEST_CASE("YAML/TOML keys, sections and comment brackets", "[intel][lexical][yaml][toml]") {
    const std::string yaml =
        "# comment line\n"
        "name: value\n"
        "url: http://example.test/#fragment\n"
        "list:\n"
        "  - item\n";
    CHECK(StyleAt(yaml, LanguageId::Yaml, "name") == StyleId::Property);
    CHECK(StyleAt(yaml, LanguageId::Yaml, "# comment") == StyleId::Comment);
    CHECK(StyleAt(yaml, LanguageId::Yaml, "#fragment") != StyleId::Comment);

    const std::string toml =
        "[package]\n"
        "name = \"demo\"\n"
        "\n"
        "[dependencies]\n"
        "serde = \"1.0\"\n";
    // v1.4.0 (TOML-R9-02 / BR-72): the TOML section header style is unified
    // with resources/syntaxes/toml.syntax.json (`type`), not Tag.
    CHECK(StyleAt(toml, LanguageId::Toml, "package") == StyleId::Type);
    CHECK(StyleAt(toml, LanguageId::Toml, "name") == StyleId::Property);
    CHECK(StyleAt(toml, LanguageId::Toml, "dependencies") == StyleId::Type);
    CHECK(StyleAt(toml, LanguageId::Toml, "serde") == StyleId::Property);

    // Bracket scanner skips YAML/TOML comments: the '(' on line 1 must pair
    // with the ')' on line 3, not with the ')' inside the comment.
    const std::string brackets = "(\n# )\n)\n";
    AnalyzerFixture yamlFixture("brackets.yaml", brackets, LanguageId::Yaml);
    const std::optional<BracketMatch> yamlMatch = yamlFixture.analyzer.matchBracket(0);
    REQUIRE(yamlMatch.has_value());
    CHECK(yamlMatch->closeOffset == brackets.size() - 2);

    // Batch '#' is not a comment: the '#' must not be painted as a comment.
    const std::string batch = "echo #tag\n";
    CHECK(StyleAt(batch, LanguageId::Batch, "#tag") != StyleId::Comment);

    // Non-TS navigation fallback also covers YAML keys and TOML sections.
    AnalyzerFixture yamlDocument("config.yaml", yaml, LanguageId::Yaml);
    bool yamlOutline = false;
    for (const OutlineNode& node : yamlDocument.analyzer.outline()) {
        if (node.label == "name" || node.label == "list") yamlOutline = true;
    }
    CHECK(yamlOutline);
    CHECK_FALSE(yamlDocument.analyzer.foldRegions().empty());

    AnalyzerFixture tomlDocument("config.toml", toml, LanguageId::Toml);
    bool tomlOutline = false;
    for (const OutlineNode& node : tomlDocument.analyzer.outline()) {
        if (node.label == "package" || node.label == "dependencies") tomlOutline = true;
    }
    CHECK(tomlOutline);
    CHECK_FALSE(tomlDocument.analyzer.foldRegions().empty());
}

TEST_CASE("Language identity is unique between core and registry", "[intel][lexical][languageid]") {
    struct Case {
        const char* path;
        LanguageId expected;
    };
    const Case cases[] = {
        {"demo.cs", LanguageId::CSharp},
        {"demo.py", LanguageId::Python},
        {"demo.rs", LanguageId::Rust},
        {"demo.ts", LanguageId::TypeScript},
        {"demo.tsx", LanguageId::TypeScript},
        {"demo.cts", LanguageId::TypeScript},
        {"demo.jsx", LanguageId::JavaScript},
        {"demo.mdx", LanguageId::Markdown},
        {"demo.yaml", LanguageId::Yaml},
        {"demo.toml", LanguageId::Toml},
        {"header.h", LanguageId::Cpp},
        {"inline.ipp", LanguageId::Cpp},
        {"inline.inl", LanguageId::Cpp},
        {"CMakeLists.txt", LanguageId::CMake},
        {"CMakeCache.txt", LanguageId::CMake},
        {".clangd", LanguageId::Yaml},
        {".clang-tidy", LanguageId::Yaml},
        {".clang-format", LanguageId::Yaml},
        {".luarc.json", LanguageId::Jsonc},
        {".luacheckrc", LanguageId::Jsonc},
        {"config.json", LanguageId::Json},
    };
    for (const Case& item : cases) {
        INFO("path: " << item.path);
        CHECK(LanguageFromPath(item.path) == item.expected);
        CHECK(LanguageRegistry::fromPath(item.path) == item.expected);
        auto document = MakeDocument(item.path, "// sample\n");
        CHECK(document->language() == item.expected);
    }
    CHECK(LanguageFromExtension("luarc.json") == LanguageId::PlainText);  // extension form
}

TEST_CASE("non-Tree-sitter languages get outline, breadcrumbs, folds and references",
          "[intel][lexical][fallback]") {
    const std::string csharp =
        "namespace Demo;\n"
        "\n"
        "public sealed record Person(string Name, int Age)\n"
        "{\n"
        "    public required string Id { get; init; }\n"
        "}\n"
        "\n"
        "public static class Samples\n"
        "{\n"
        "    public static async Task<int> CountAsync(int[] values)\n"
        "    {\n"
        "        var total = 0;\n"
        "        return total;\n"
        "    }\n"
        "}\n";
    AnalyzerFixture fixture("demo.cs", csharp, LanguageId::CSharp);
    const std::vector<OutlineNode> outline = fixture.analyzer.outline();
    REQUIRE_FALSE(outline.empty());
    bool hasPerson = false;
    bool hasSamples = false;
    bool hasCountAsync = false;
    for (const OutlineNode& node : outline) {
        if (node.label == "Person") hasPerson = true;
        if (node.label == "Samples") hasSamples = true;
        if (node.label == "CountAsync") hasCountAsync = true;
    }
    CHECK(hasPerson);
    CHECK(hasSamples);
    CHECK(hasCountAsync);
    CHECK_FALSE(fixture.analyzer.foldRegions().empty());

    const std::size_t totalOffset = csharp.find("total = 0");
    REQUIRE(totalOffset != std::string::npos);
    const std::vector<BreadcrumbNode> chain = fixture.analyzer.breadcrumbsAt(totalOffset);
    bool chainHasCount = false;
    for (const BreadcrumbNode& node : chain) {
        if (node.label == "CountAsync") chainHasCount = true;
    }
    CHECK(chainHasCount);

    // Workspace symbol index: lexical fallback definitions/outline/references.
    ThreadPool pool(2, "intel-lexical-symbols");
    WorkspaceSymbolIndex index(pool);
    const fs::path file("lexical_demo.cs");
    index.updateFile(file, csharp, LanguageId::CSharp);
    CHECK_FALSE(index.findDefinitions("Person").empty());
    CHECK_FALSE(index.findDefinitions("CountAsync").empty());
    CHECK_FALSE(index.outlineFor(path::PathToUtf8(file)).empty());

    // Python indentation fallback.
    const std::string python =
        "class Foo:\n"
        "    def bar(self):\n"
        "        return 1\n";
    AnalyzerFixture pyFixture("demo.py", python, LanguageId::Python);
    const std::vector<OutlineNode> pyOutline = pyFixture.analyzer.outline();
    bool hasFoo = false;
    bool hasBar = false;
    for (const OutlineNode& node : pyOutline) {
        if (node.label == "Foo") hasFoo = true;
        if (node.label == "bar") hasBar = true;
    }
    CHECK(hasFoo);
    CHECK(hasBar);
    CHECK_FALSE(pyFixture.analyzer.foldRegions().empty());
}
