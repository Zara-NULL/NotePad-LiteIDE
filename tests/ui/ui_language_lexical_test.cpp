// SPDX-License-Identifier: MIT
// v1.1.2 T3.1 regression (RAC-33/RAC-34 / FUNC-R6-01..03): the lexical
// highlight pipeline must actually colour the 8 non-tree-sitter languages and
// the C#/Rust/TS/YAML/TOML tokenizer edge cases reported by the sixth review.
//
// HighlightMapper::lexicalHighlights() is a public intelligence API, so this
// end-to-end lexical check lives here (npide_test_ui links npide_intel) and is
// not duplicated in tests/unit/intel_*.
#include <algorithm>
#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

#include "catch_amalgamated.hpp"
#include "intelligence/HighlightMapper.hpp"
#include "intelligence/SyntaxRuleEngine.hpp"
#include "intelligence/Types.hpp"

namespace {

using npide::HighlightMapper;
using npide::LanguageId;
using npide::StyleId;
using npide::StyledSpan;

std::vector<StyledSpan> Lex(const std::string& text, LanguageId language) {
    std::size_t lineCount = 1;
    for (const char ch : text) {
        if (ch == '\n') ++lineCount;
    }
    // v1.2.0: tree-sitter-backed languages are coloured by the syntax rule
    // engine (which merges the lexical mapper spans); the mapper alone remains
    // the large-file degradation fallback.
    if (npide::SyntaxRuleEngine::hasRules(language)) {
        return npide::SyntaxRuleEngine::instance().highlight(text, language, 0, lineCount);
    }
    return HighlightMapper::lexicalHighlights(text, language, 0, lineCount);
}

std::vector<std::string_view> Lines(const std::string& text) {
    std::vector<std::string_view> lines;
    std::size_t start = 0;
    for (std::size_t index = 0; index <= text.size(); ++index) {
        if (index == text.size() || text[index] == '\n') {
            std::string_view line(text.data() + start, index - start);
            if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
            lines.push_back(line);
            start = index + 1;
        }
    }
    return lines;
}

std::size_t FindLine(const std::vector<std::string_view>& lines, std::string_view needle) {
    for (std::size_t index = 0; index < lines.size(); ++index) {
        if (lines[index].find(needle) != std::string_view::npos) return index;
    }
    return lines.size();
}

bool HasStyle(const std::vector<StyledSpan>& spans, StyleId style) {
    return std::any_of(spans.begin(), spans.end(),
                       [style](const StyledSpan& span) { return span.style == style; });
}

bool HasNonPlainStyle(const std::vector<StyledSpan>& spans) {
    return std::any_of(spans.begin(), spans.end(),
                       [](const StyledSpan& span) { return span.style != StyleId::Plain; });
}

bool LineHasStyle(const std::vector<StyledSpan>& spans, std::size_t line, StyleId style) {
    return std::any_of(spans.begin(), spans.end(), [line, style](const StyledSpan& span) {
        return span.line == line && span.style == style;
    });
}

bool LineHasAnyStyle(const std::vector<StyledSpan>& spans, std::size_t line,
                     const std::vector<StyleId>& styles) {
    return std::any_of(spans.begin(), spans.end(), [&](const StyledSpan& span) {
        return span.line == line &&
               std::find(styles.begin(), styles.end(), span.style) != styles.end();
    });
}

bool RangeOverlapsStyle(const std::vector<StyledSpan>& spans, std::size_t line,
                        std::size_t startColumn, std::size_t endColumn, StyleId style) {
    for (const StyledSpan& span : spans) {
        if (span.line != line || span.style != style) continue;
        if (span.startColumn < endColumn && span.endColumn > startColumn) return true;
    }
    return false;
}

}  // namespace

TEST_CASE("All eight non-tree-sitter languages produce lexical colours",
          "[ui][language][lexical][v112]") {
    struct Sample {
        LanguageId language;
        const char* text;
    };
    const std::vector<Sample> samples = {
        {LanguageId::CSharp, "class Widget { var count = 1; }\n"},
        {LanguageId::Rust, "fn main() { let value = 1; }\n"},
        {LanguageId::Go, "package main\nfunc main() { var x int = 1 }\n"},
        {LanguageId::JavaScript, "const value = 1; // note\n"},
        {LanguageId::TypeScript, "const value: number = 1;\n"},
        {LanguageId::Python, "def run():\n    return 1\n"},
        {LanguageId::Yaml, "name: value\nlist:\n  - item\n"},
        {LanguageId::Toml, "[section]\nkey = \"value\"\n"},
    };
    for (const Sample& sample : samples) {
        const std::vector<StyledSpan> spans = Lex(sample.text, sample.language);
        INFO("language=" << npide::ToString(sample.language) << " spans=" << spans.size());
        REQUIRE_FALSE(spans.empty());
        CHECK(HasNonPlainStyle(spans));
        CHECK((HasStyle(spans, StyleId::Keyword) || HasStyle(spans, StyleId::Type) ||
               HasStyle(spans, StyleId::Property) || HasStyle(spans, StyleId::String)));
    }
}

TEST_CASE("C# lexical highlighting handles preprocessor, verbatim and case strings",
          "[ui][language][lexical][csharp][v112]") {
    const std::string text =
        "#region Core\n"
        "class Widget { var name = \"x\"; async void Run() { } }\n"
        "string path = @\"C:\\dir\\file\";\n"
        "switch (kind) { case \"ok\": break; }\n";
    const std::vector<std::string_view> lines = Lines(text);
    const std::vector<StyledSpan> spans = Lex(text, LanguageId::CSharp);
    REQUIRE_FALSE(spans.empty());

    // class / var / async / void must be keywords.
    const std::size_t classLine = FindLine(lines, "class Widget");
    REQUIRE(classLine < lines.size());
    CHECK(LineHasStyle(spans, classLine, StyleId::Keyword));

    // #region must be recognised as preprocessor (or at least a keyword), never plain.
    const std::size_t regionLine = FindLine(lines, "#region");
    REQUIRE(regionLine < lines.size());
    CHECK(LineHasAnyStyle(spans, regionLine,
                          {StyleId::Preprocessor, StyleId::Keyword, StyleId::Macro}));

    // @"C:\dir\file" must be one String token on that line and must NOT swallow
    // the following line (the v1.1.2 bug painted the rest of the file as String).
    const std::size_t verbatimLine = FindLine(lines, "@\"C:\\dir");
    REQUIRE(verbatimLine < lines.size());
    CHECK(LineHasStyle(spans, verbatimLine, StyleId::String));
    const std::size_t nextLine = verbatimLine + 1;
    REQUIRE(nextLine < lines.size());
    CHECK(LineHasAnyStyle(spans, nextLine, {StyleId::Keyword, StyleId::Function}));
    // The only String token on the next line is its own short "ok" literal; a
    // swallowed verbatim string would paint the whole line as a String span.
    for (const StyledSpan& span : spans) {
        if (span.line == nextLine && span.style == StyleId::String) {
            CHECK(span.endColumn - span.startColumn <= 8);
        }
    }

    // case "ok": the literal is a String, never a Property (jsonKeys confusion).
    const std::size_t caseLine = FindLine(lines, "case \"ok\"");
    REQUIRE(caseLine < lines.size());
    const std::size_t quote = lines[caseLine].find("\"ok\"");
    REQUIRE(quote != std::string_view::npos);
    CHECK(RangeOverlapsStyle(spans, caseLine, quote, quote + 4, StyleId::String));
    CHECK_FALSE(RangeOverlapsStyle(spans, caseLine, quote, quote + 4, StyleId::Property));
}

TEST_CASE("Rust lifetimes do not turn into strings or swallow lines",
          "[ui][language][lexical][rust][v112]") {
    const std::string text =
        "fn borrow<'a>(value: &'a str) -> &'static str {\n"
        "    let text = \"hello\";\n"
        "    text\n"
        "}\n";
    const std::vector<std::string_view> lines = Lines(text);
    const std::vector<StyledSpan> spans = Lex(text, LanguageId::Rust);
    REQUIRE_FALSE(spans.empty());

    CHECK(LineHasStyle(spans, 0, StyleId::Keyword));  // fn
    // 'a / 'static are lifetimes, not string literals.
    CHECK_FALSE(LineHasStyle(spans, 0, StyleId::String));
    const std::size_t literalLine = FindLine(lines, "\"hello\"");
    REQUIRE(literalLine < lines.size());
    CHECK(LineHasStyle(spans, literalLine, StyleId::String));
    const std::size_t textLine = FindLine(lines, "text\n");
    (void)textLine;
    // No line after the literal may be painted as a String.
    for (std::size_t line = literalLine + 1; line < lines.size(); ++line) {
        CHECK_FALSE(LineHasStyle(spans, line, StyleId::String));
    }
}

TEST_CASE("Python triple-quoted strings and TypeScript template strings are Strings",
          "[ui][language][lexical][v112]") {
    const std::string python =
        "def doc():\n"
        "    \"\"\"first\n"
        "    second\"\"\"\n"
        "    return 1\n";
    const std::vector<StyledSpan> pySpans = Lex(python, LanguageId::Python);
    REQUIRE_FALSE(pySpans.empty());
    const std::vector<std::string_view> pyLines = Lines(python);
    const std::size_t pyDocLine = FindLine(pyLines, "\"\"\"first");
    REQUIRE(pyDocLine < pyLines.size());
    CHECK(LineHasStyle(pySpans, pyDocLine, StyleId::String));
    CHECK(LineHasStyle(pySpans, pyDocLine + 1, StyleId::String));
    CHECK(LineHasStyle(pySpans, pyDocLine + 2, StyleId::Keyword));  // return

    const std::string ts = "const text = `value=${count}`;\n";
    const std::vector<StyledSpan> tsSpans = Lex(ts, LanguageId::TypeScript);
    CHECK(LineHasStyle(tsSpans, 0, StyleId::String));
    const std::string js = "const text = `value=${count}`;\n";
    CHECK(LineHasStyle(Lex(js, LanguageId::JavaScript), 0, StyleId::String));
}

TEST_CASE("YAML and TOML keys/sections are highlighted and # comments respected",
          "[ui][language][lexical][v112]") {
    const std::string yaml =
        "# comment\n"
        "name: value\n"
        "list:\n"
        "  - item\n";
    const std::vector<std::string_view> yamlLines = Lines(yaml);
    const std::vector<StyledSpan> yamlSpans = Lex(yaml, LanguageId::Yaml);
    CHECK(LineHasStyle(yamlSpans, 0, StyleId::Comment));
    const std::size_t yamlKeyLine = FindLine(yamlLines, "name: value");
    REQUIRE(yamlKeyLine < yamlLines.size());
    CHECK(LineHasAnyStyle(yamlSpans, yamlKeyLine, {StyleId::Property, StyleId::Tag,
                                                   StyleId::Keyword, StyleId::Type}));

    const std::string toml =
        "# comment\n"
        "[section]\n"
        "key = \"value\"\n";
    const std::vector<std::string_view> tomlLines = Lines(toml);
    const std::vector<StyledSpan> tomlSpans = Lex(toml, LanguageId::Toml);
    CHECK(LineHasStyle(tomlSpans, 0, StyleId::Comment));
    const std::size_t sectionLine = FindLine(tomlLines, "[section]");
    REQUIRE(sectionLine < tomlLines.size());
    CHECK(LineHasAnyStyle(tomlSpans, sectionLine,
                          {StyleId::Keyword, StyleId::Type, StyleId::Tag, StyleId::Namespace}));
    const std::size_t valueLine = FindLine(tomlLines, "\"value\"");
    REQUIRE(valueLine < tomlLines.size());
    CHECK(LineHasStyle(tomlSpans, valueLine, StyleId::String));
}
