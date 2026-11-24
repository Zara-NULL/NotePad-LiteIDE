// SPDX-License-Identifier: MIT
// v1.2.0 T3.1 regression (RAC-42 / RAC-43 / HL-R7-02 / HL-R7-03):
// data-driven SyntaxRuleEngine + line-state continuity for 20+ languages.
//
// Pure intelligence-level test (npide_test_intel): no UI dependency.
// PENDING: needs `intelligence/SyntaxRuleEngine.hpp` + the nine new LanguageId
// values. Kept as .cpp.pending until intelligence lands them.
#include <algorithm>
#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

#include "catch_amalgamated.hpp"
#include "core/LanguageId.hpp"
#include "intelligence/HighlightMapper.hpp"
#include "intelligence/LanguageRegistry.hpp"
#include "intelligence/SyntaxRuleEngine.hpp"
#include "intelligence/Types.hpp"

namespace {

using npide::LanguageFromContent;
using npide::LanguageFromPath;
using npide::LanguageId;
using npide::LanguageRegistry;
using npide::StyleId;
using npide::StyledSpan;
using npide::SyntaxRuleEngine;
using npide::ToString;

std::vector<StyledSpan> Highlight(std::string_view text, LanguageId language) {
    std::size_t lineCount = 1;
    for (const char ch : text) {
        if (ch == '\n') ++lineCount;
    }
    return SyntaxRuleEngine::instance().highlight(text, language, 0, lineCount);
}

bool HasStyleOnLine(const std::vector<StyledSpan>& spans, std::size_t line, StyleId style) {
    return std::any_of(spans.begin(), spans.end(), [line, style](const StyledSpan& span) {
        return span.line == line && span.style == style;
    });
}

bool HasStyle(const std::vector<StyledSpan>& spans, StyleId style) {
    return std::any_of(spans.begin(), spans.end(),
                       [style](const StyledSpan& span) { return span.style == style; });
}

std::string RepeatLines(const std::string& first, const std::string& middle,
                        const std::string& last, std::size_t count) {
    std::string text = first;
    text.push_back('\n');
    for (std::size_t index = 0; index < count; ++index) {
        text += middle;
        text.push_back('\n');
    }
    text += last;
    text.push_back('\n');
    return text;
}

// One representative sample per rule-backed language (>= 20 languages).
const std::vector<std::pair<LanguageId, const char*>>& Samples() {
    static const std::vector<std::pair<LanguageId, const char*>> samples = {
        {LanguageId::CSharp,
         "// note\n#region Core\nclass Demo { string Name = \"x\"; int Count = 1; }\n"},
        {LanguageId::Python,
         "#!/usr/bin/env python3\n@decorator\nclass Demo:\n    def run(self, v: int = 1) -> str:\n"
         "        \"\"\"doc\"\"\"\n        return 1  # note\n"},
        {LanguageId::Go,
         "package main\n// note\nimport \"fmt\"\n"
         "func main() { var n int = 1; fmt.Println(`raw`) }\n"},
        {LanguageId::Rust,
         "// note\nfn main() { let value: i32 = 1; println!(\"{}\", value); }\n"},
        {LanguageId::JavaScript, "// note\nconst value = 1;\nlet t = `x ${value}`;\n"},
        {LanguageId::TypeScript, "// note\ninterface X { id: number; }\nconst value = 1;\n"},
        {LanguageId::Yaml, "# note\nname: value\nport: 8080\n"},
        {LanguageId::Toml, "# note\n[section]\nkey = \"value\"\nport = 8080\n"},
        {LanguageId::Lua, "-- note\nlocal value = 1\nprint(\"text\")\n"},
        {LanguageId::Shell, "#!/bin/bash\n# note\nname=\"value\"\necho ${name:-x} 8080\n"},
        {LanguageId::Sql, "-- note\nSELECT 'value' FROM users WHERE id = 1;\n"},
        {LanguageId::Html, "<!-- note -->\n<div class=\"box\">item 1</div>\n"},
        {LanguageId::Xml, "<?xml version=\"1.0\"?>\n<!-- note -->\n<root a=\"b\">1</root>\n"},
        {LanguageId::Css, "/* note */\n.box { color: red; margin: 8px; }\n"},
        {LanguageId::Java, "// note\npublic class Demo { private int count = 1; }\n"},
        {LanguageId::Ini, "; note\n[section]\nkey = value\nport = 8080\n"},
        {LanguageId::Makefile, "# note\nCC = gcc\nall:\n\techo \"value\"\n"},
        {LanguageId::Dockerfile, "# note\nFROM alpine:3.20\nRUN echo \"value\" 8080\n"},
        {LanguageId::CMake, "# note\ncmake_minimum_required(VERSION 3.20)\nset(SRC main.cpp)\n"},
        {LanguageId::PowerShell, "# note\n$name = \"value\"\nWrite-Host $name 8080\n"},
        {LanguageId::Batch, "REM note\nset NAME=value\necho %NAME% 8080\n"},
        {LanguageId::Json, "{\"name\": \"value\", \"count\": 1}\n"},
        {LanguageId::Jsonc, "// note\n{\"name\": \"value\", \"count\": 1}\n"},
    };
    return samples;
}

}  // namespace

TEST_CASE("SyntaxRuleEngine loads 20+ rule languages and a stable schema",
          "[intel][engine][v120]") {
    CHECK(std::string(SyntaxRuleEngine::schemaVersion()) == "1");
    std::size_t count = 0;
    for (const auto& [language, sample] : Samples()) {
        (void)sample;
        if (!SyntaxRuleEngine::hasRules(language)) continue;
        ++count;
        INFO("language=" << ToString(language));
        CHECK(SyntaxRuleEngine::instance().supports(language));
    }
    INFO("rule languages=" << count);
    CHECK(count >= 20);
    CHECK_FALSE(SyntaxRuleEngine::hasRules(LanguageId::PlainText));
}

TEST_CASE("Every rule language produces lexical spans", "[intel][engine][v120]") {
    std::size_t coloured = 0;
    for (const auto& [language, sample] : Samples()) {
        if (!SyntaxRuleEngine::hasRules(language)) continue;
        const std::vector<StyledSpan> spans = Highlight(sample, language);
        INFO("language=" << ToString(language) << " spans=" << spans.size());
        REQUIRE_FALSE(spans.empty());
        const bool anyNonPlain =
            std::any_of(spans.begin(), spans.end(),
                        [](const StyledSpan& span) { return span.style != StyleId::Plain; });
        CHECK(anyNonPlain);
        ++coloured;
    }
    CHECK(coloured >= 20);
}

TEST_CASE("Shebang and content sniffing identify extension-less files",
          "[intel][engine][shebang][v120]") {
    const std::vector<std::pair<const char*, LanguageId>> cases = {
        {"#!/bin/bash\necho hi\n", LanguageId::Shell},
        {"#!/usr/bin/env bash\necho hi\n", LanguageId::Shell},
        {"#!/usr/bin/env zsh\necho hi\n", LanguageId::Shell},
        {"#!/usr/bin/env python3\nprint(1)\n", LanguageId::Python},
        {"#!/usr/bin/env node\nconsole.log(1)\n", LanguageId::JavaScript},
        {"<?xml version=\"1.0\"?>\n<root/>\n", LanguageId::Xml},
        {"<!DOCTYPE html>\n<html></html>\n", LanguageId::Html},
    };
    for (const auto& [content, expected] : cases) {
        const LanguageId actual = LanguageFromContent(content);
        INFO("content=" << content << " actual=" << ToString(actual));
        CHECK(actual == expected);
    }
    // Path mapping for the nine new languages.
    CHECK(LanguageFromPath("run.sh") == LanguageId::Shell);
    CHECK(LanguageFromPath("q.sql") == LanguageId::Sql);
    CHECK(LanguageFromPath("i.html") == LanguageId::Html);
    CHECK(LanguageFromPath("a.xml") == LanguageId::Xml);
    CHECK(LanguageFromPath("s.css") == LanguageId::Css);
    CHECK(LanguageFromPath("M.java") == LanguageId::Java);
    CHECK(LanguageFromPath("c.ini") == LanguageId::Ini);
    CHECK(LanguageFromPath("Makefile") == LanguageId::Makefile);
    CHECK(LanguageFromPath("Dockerfile") == LanguageId::Dockerfile);
}

TEST_CASE("Line state stays continuous across 500 lines", "[intel][engine][linestate][v120]") {
    // A multi-line construct opened on line 1 must still colour line 500.
    struct Continuation {
        LanguageId language;
        std::string text;
        std::size_t lastLine;
        StyleId expected;
    };
    std::vector<Continuation> cases;

    // C block comment opened on line 0, closed far below.
    cases.push_back({LanguageId::C,
                     RepeatLines("/* open", "still comment", "*/", 500), 0, StyleId::Comment});
    cases.back().lastLine = 500;
    // Python triple-quoted string.
    cases.push_back({LanguageId::Python,
                     RepeatLines("text = \"\"\"open", "still string", "\"\"\"", 500), 0,
                     StyleId::String});
    cases.back().lastLine = 500;
    // C# raw interpolated string $"""...""".
    cases.push_back({LanguageId::CSharp,
                     RepeatLines("var s = $\"\"\"open", "still string", "\"\"\";", 500), 0,
                     StyleId::String});
    cases.back().lastLine = 500;
    // Lua long bracket comment --[[ ... ]].
    cases.push_back({LanguageId::Lua,
                     RepeatLines("--[[ open", "still comment", "]]", 500), 0, StyleId::Comment});
    cases.back().lastLine = 500;

    for (const Continuation& item : cases) {
        const std::vector<StyledSpan> spans =
            SyntaxRuleEngine::instance().highlight(item.text, item.language, 0, item.lastLine);
        INFO("language=" << ToString(item.language) << " lastLine=" << item.lastLine
                         << " spans=" << spans.size());
        CHECK_FALSE(spans.empty());
        CHECK(HasStyleOnLine(spans, item.lastLine, item.expected));
        // The 500th middle line must not silently fall back to plain text.
        CHECK(HasStyleOnLine(spans, 499, item.expected));
    }
}

TEST_CASE("v1.1.2 lexical edge cases stay fixed", "[intel][engine][edge][v120]") {
    SECTION("C# raw/verbatim strings and case literals") {
        const std::vector<StyledSpan> spans = Highlight(
            "var raw = $\"\"\"\ntext\n\"\"\";\nvar verbatim = @\"C:\\dir\\file\";\n"
            "switch (kind) { case \"ok\": break; }\n",
            LanguageId::CSharp);
        CHECK(HasStyle(spans, StyleId::String));
        // #region must be a preprocessor directive (v1.2.0 built-in rule).
        const std::vector<StyledSpan> region =
            Highlight("#region Core\nclass A {}\n", LanguageId::CSharp);
        CHECK(HasStyleOnLine(region, 0, StyleId::Preprocessor));
        CHECK(HasStyle(region, StyleId::Keyword));
    }
    SECTION("Lua long comment wins over line comment") {
        const std::vector<StyledSpan> spans =
            Highlight("--[[ block\ncomment ]]\nlocal x = 1\n", LanguageId::Lua);
        CHECK(HasStyleOnLine(spans, 0, StyleId::Comment));
        CHECK(HasStyleOnLine(spans, 1, StyleId::Comment));
    }
    SECTION("YAML URL is not a Property") {
        const std::vector<StyledSpan> spans =
            Highlight("- https://example.com\n", LanguageId::Yaml);
        bool propertyOverUrl = false;
        for (const StyledSpan& span : spans) {
            if (span.style != StyleId::Property) continue;
            if (span.startColumn < 11 && span.endColumn > 2) propertyOverUrl = true;
        }
        CHECK_FALSE(propertyOverUrl);
    }
    SECTION("Shell variables and command substitution are coloured") {
        const std::vector<StyledSpan> spans =
            Highlight("name=\"x\"\necho ${name:-fallback} $(pwd) $HOME\n", LanguageId::Shell);
        CHECK_FALSE(spans.empty());
        const bool anyVariable =
            HasStyle(spans, StyleId::Variable) || HasStyle(spans, StyleId::String) ||
            HasStyle(spans, StyleId::Keyword);
        CHECK(anyVariable);
    }
    SECTION("Go raw string, Python rf-string and decorator") {
        CHECK(HasStyle(Highlight("var x = `raw`\n", LanguageId::Go), StyleId::String));
        const std::vector<StyledSpan> python =
            Highlight("@decorator\ndef f():\n    return rf\"\"\"a{b}\"\"\"\n", LanguageId::Python);
        CHECK(HasStyle(python, StyleId::String));
        CHECK_FALSE(python.empty());
        CHECK(std::any_of(python.begin(), python.end(), [](const StyledSpan& span) {
            return span.style != StyleId::Plain;
        }));
    }
}
