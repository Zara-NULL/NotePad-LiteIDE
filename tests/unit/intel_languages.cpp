// SPDX-License-Identifier: MIT
// v1.2.0 T1.1/T1.2/T1.3 regression: new LanguageId mappings + shebang/content
// detection, vendored P1 Tree-sitter grammars, and the declarative
// SyntaxRuleEngine (rules schema, cross-line state, heredoc/interpolation).
#include "catch_amalgamated.hpp"

#include <algorithm>
#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

#include "core/LanguageId.hpp"
#include "intelligence/HighlightMapper.hpp"
#include "intelligence/LanguageRegistry.hpp"
#include "intelligence/SyntaxRuleEngine.hpp"
#include "intelligence/TsEngine.hpp"
#include "intelligence/Types.hpp"

using namespace npide;

namespace {

StyleId StyleAtSpans(const std::vector<StyledSpan>& spans, std::string_view text,
                     std::string_view needle, std::size_t occurrence = 0) {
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

constexpr const char* kShellRules = R"JSON({
  "schemaVersion": 1,
  "languageId": "shell",
  "name": "Shell",
  "extensions": ["sh"],
  "caseInsensitive": false,
  "lineComment": ["#"],
  "blockComment": [{"start": "/*", "end": "*/"}],
  "strings": [
    {"start": "\"", "end": "\"", "escape": "\\", "multiline": false},
    {"start": "'", "end": "'", "escape": "", "multiline": true}
  ],
  "interpolations": [
    {"start": "${", "end": "}"},
    {"start": "$(", "end": ")"},
    {"start": "$", "end": "", "requireIdentifier": true}
  ],
  "heredoc": {"startRegex": "<<-?\\s*['\"]?([A-Za-z_][A-Za-z0-9_]*)['\"]?", "endRegex": "^\\s*\\1\\s*$"},
  "keywords": ["if", "then", "fi", "for", "do", "done", "echo", "local", "export"],
  "keywordGroups": [{"style": "function", "words": ["printf", "read"]}],
  "numbers": {"style": "number"},
  "decoratorPrefix": "",
  "sectionRules": []
})JSON";

constexpr const char* kIniRules = R"JSON({
  "schemaVersion": 1,
  "languageId": "ini",
  "name": "INI",
  "extensions": ["ini"],
  "caseInsensitive": true,
  "lineComment": [";", "#"],
  "strings": [{"start": "\"", "end": "\"", "escape": "\\", "multiline": false}],
  "keywords": ["true", "false", "on", "off"],
  "numbers": true,
  "sectionRules": [
    {"kind": "ini-section", "regex": "^\\s*\\[.*\\]\\s*$", "style": "type"},
    {"kind": "ini-key", "regex": "^\\s*[A-Za-z0-9_.-]+\\s*=", "style": "property"}
  ]
})JSON";

constexpr const char* kJavaRules = R"JSON({
  "schemaVersion": 1,
  "languageId": "java",
  "name": "Java",
  "extensions": ["java"],
  "lineComment": ["//"],
  "blockComment": {"start": "/*", "end": "*/"},
  "strings": [{"start": "\"", "end": "\"", "escape": "\\", "multiline": false}],
  "keywords": ["class", "void", "public", "static", "if", "else", "return"],
  "keywordGroups": [{"style": "type", "words": ["int", "String"]}],
  "numbers": true,
  "decoratorPrefix": "@"
})JSON";

}  // namespace

TEST_CASE("new languages map extensions, file names and content", "[intel][language][v120]") {
    struct Case {
        const char* path;
        LanguageId expected;
    };
    const Case paths[] = {
        {"script.sh", LanguageId::Shell},
        {"script.bash", LanguageId::Shell},
        {"script.zsh", LanguageId::Shell},
        {"script.fish", LanguageId::Shell},
        {"query.sql", LanguageId::Sql},
        {"index.html", LanguageId::Html},
        {"data.xml", LanguageId::Xml},
        {"app.csproj", LanguageId::Xml},
        {"app.vcxproj", LanguageId::Xml},
        {"main.xaml", LanguageId::Xml},
        {"icon.svg", LanguageId::Xml},
        {"style.css", LanguageId::Css},
        {"Main.java", LanguageId::Java},
        {"config.ini", LanguageId::Ini},
        {".editorconfig", LanguageId::Ini},
        {"Makefile", LanguageId::Makefile},
        {"GNUmakefile", LanguageId::Makefile},
        {"module.mk", LanguageId::Makefile},
        {"Dockerfile", LanguageId::Dockerfile},
        {"Containerfile", LanguageId::Dockerfile},
    };
    for (const Case& item : paths) {
        INFO("path: " << item.path);
        CHECK(LanguageFromPath(item.path) == item.expected);
        CHECK(LanguageRegistry::fromPath(item.path) == item.expected);
    }

    struct ContentCase {
        std::string_view prefix;
        LanguageId expected;
    };
    const ContentCase contents[] = {
        {"#!/bin/bash\nset -e\n", LanguageId::Shell},
        {"#!/usr/bin/env bash\necho hi\n", LanguageId::Shell},
        {"#!/usr/bin/env zsh\n", LanguageId::Shell},
        {"#!/usr/bin/env python3\nprint(1)\n", LanguageId::Python},
        {"#!/usr/bin/env node\nconsole.log(1)\n", LanguageId::JavaScript},
        {"<?xml version=\"1.0\"?>\n<root/>\n", LanguageId::Xml},
        {"<!DOCTYPE html>\n<html></html>\n", LanguageId::Html},
        {"<html><body></body></html>\n", LanguageId::Html},
        {"[core]\nname=demo\n", LanguageId::Ini},
        {"FROM alpine:3.20\nRUN echo hi\n", LanguageId::Dockerfile},
        // v1.3.0 (HL-R8-02 / BR-61): a Makefile needs a real rule + recipe; a
        // bare `all: build` first line is no longer enough (plain `key: value`
        // text must not be misclassified).
        {"all: build\nclean:\n\trm -f out\n", LanguageId::Makefile},
        {"key: value\n", LanguageId::PlainText},
        {"[1,2,3]\n", LanguageId::PlainText},
        {"\tindented first line\n", LanguageId::PlainText},
        {"#!/usr/bin/env pwsh\n", LanguageId::PowerShell},
        {"#!/usr/local/share/tools/python3\n", LanguageId::Python},
    };
    for (const ContentCase& item : contents) {
        INFO("prefix: " << item.prefix);
        CHECK(LanguageFromContent(item.prefix) == item.expected);
    }
    // Cross-check: extension-less paths still fall back to content in callers.
    CHECK(LanguageFromPath("README_NO_EXT") == LanguageId::PlainText);
}

TEST_CASE("registry lists every new language and token", "[intel][language][v120]") {
    const std::vector<LanguageId> all = LanguageRegistry::all();
    CHECK(all.size() == static_cast<std::size_t>(LanguageId::Count));
    const auto contains = [&all](LanguageId language) {
        return std::find(all.begin(), all.end(), language) != all.end();
    };
    for (LanguageId language :
         {LanguageId::Shell, LanguageId::Sql, LanguageId::Html, LanguageId::Xml, LanguageId::Css,
          LanguageId::Java, LanguageId::Ini, LanguageId::Makefile, LanguageId::Dockerfile,
          LanguageId::Python, LanguageId::Go, LanguageId::CSharp, LanguageId::JavaScript,
          LanguageId::TypeScript, LanguageId::Rust, LanguageId::Yaml, LanguageId::Toml}) {
        INFO("language: " << ToString(language));
        CHECK(contains(language));
    }
#if defined(NPIDE_HAS_P1_GRAMMARS)
    for (LanguageId language :
         {LanguageId::Python, LanguageId::Go, LanguageId::CSharp, LanguageId::JavaScript,
          LanguageId::TypeScript, LanguageId::Rust, LanguageId::Yaml, LanguageId::Toml,
          LanguageId::Shell}) {
        INFO("P1 grammar: " << ToString(language));
        CHECK(TsEngine::grammarAvailable(language));
        CHECK(LanguageRegistry::grammarToken(language) != nullptr);
        CHECK(LanguageRegistry::hasTreeSitter(language));
    }
#endif
    for (LanguageId language :
         {LanguageId::Sql, LanguageId::Html, LanguageId::Xml, LanguageId::Css, LanguageId::Java,
          LanguageId::Ini, LanguageId::Makefile, LanguageId::Dockerfile}) {
        CHECK_FALSE(LanguageRegistry::hasTreeSitter(language));
        CHECK(LanguageRegistry::grammarToken(language) == nullptr);
    }
}

#if defined(NPIDE_HAS_P1_GRAMMARS)
TEST_CASE("P1 Tree-sitter grammars parse and capture highlights", "[intel][language][v120][ts]") {
    struct Sample {
        LanguageId language;
        std::string_view text;
    };
    const Sample samples[] = {
        {LanguageId::Python, "def add(a, b):\n    return a + b\n"},
        {LanguageId::Go, "package main\n\nfunc add(a int, b int) int { return a + b }\n"},
        {LanguageId::CSharp, "namespace Demo;\npublic class C { public void M() { } }\n"},
        {LanguageId::JavaScript, "const value = 42;\nfunction hello() { return value; }\n"},
        {LanguageId::TypeScript, "let value: number = 42;\nconst greet = (): string => \"hi\";\n"},
        {LanguageId::Rust, "fn main() { let value = 42; println!(\"{}\", value); }\n"},
        {LanguageId::Yaml, "name: value\nlist:\n  - item\n"},
        {LanguageId::Toml, "[package]\nname = \"demo\"\n"},
        {LanguageId::Shell, "#!/bin/bash\nname=\"world\"\necho \"hello ${name}\"\n"},
    };
    for (const Sample& sample : samples) {
        INFO("language: " << ToString(sample.language));
        TsEngine engine;
        TsTree tree = engine.parse(sample.text, sample.language, 2000.0, nullptr);
        REQUIRE(tree.valid());
        const std::vector<TsCaptureSpan> captures =
            engine.capturesAll(tree, sample.text, sample.language, TsQueryKind::Highlights);
        CHECK_FALSE(captures.empty());
        CHECK_FALSE(HighlightMapper::styleForCapture("keyword") == StyleId::Plain);
    }
}
#endif

TEST_CASE("declarative rule engine highlights Shell keywords, strings and heredocs",
          "[intel][syntaxrules][v120]") {
    SyntaxRuleEngine& engine = SyntaxRuleEngine::instance();
    REQUIRE(engine.loadRulesForTesting(LanguageId::Shell, kShellRules));
    CHECK(SyntaxRuleEngine::hasRules(LanguageId::Shell));
    CHECK(SyntaxRuleEngine::schemaVersion() == "1");

    const std::string text =
        "#!/bin/bash\n"
        "name=\"world\"\n"
        "if [ \"$name\" = \"world\" ]; then\n"
        "    echo \"hello ${name} $(date)\"\n"
        "fi\n"
        "cat <<EOF\n"
        "heredoc line one\n"
        "heredoc line two\n"
        "EOF\n"
        "after=42\n";
    const std::vector<StyledSpan> spans = engine.highlight(text, LanguageId::Shell, 0, 20);
    REQUIRE_FALSE(spans.empty());
    CHECK(StyleAtSpans(spans, text, "if") == StyleId::Keyword);
    CHECK(StyleAtSpans(spans, text, "then") == StyleId::Keyword);
    CHECK(StyleAtSpans(spans, text, "fi") == StyleId::Keyword);
    CHECK(StyleAtSpans(spans, text, "#!", 0) == StyleId::Comment);
    CHECK(StyleAtSpans(spans, text, "printf", 0) == StyleId::Plain);  // not present
    CHECK(StyleAtSpans(spans, text, "hello") == StyleId::String);
    CHECK(StyleAtSpans(spans, text, "heredoc line one") == StyleId::String);
    CHECK(StyleAtSpans(spans, text, "heredoc line two") == StyleId::String);
    // After the heredoc terminator the state must be back to normal.
    CHECK(StyleAtSpans(spans, text, "after") != StyleId::String);
    // Interpolation is coloured inside the string context.
    CHECK(StyleAtSpans(spans, text, "$name") == StyleId::Variable);
    CHECK(StyleAtSpans(spans, text, "$(date)") == StyleId::Variable);
}

TEST_CASE("declarative rule engine handles multi-line comments and sections",
          "[intel][syntaxrules][v120]") {
    SyntaxRuleEngine& engine = SyntaxRuleEngine::instance();
    REQUIRE(engine.loadRulesForTesting(LanguageId::Java, kJavaRules));
    const std::string java =
        "public class Demo {\n"
        "    /* first line\n"
        "       second line */\n"
        "    public static void main(String[] args) {\n"
        "        int value = 42; // trailing\n"
        "        @Override public String toString() { return \"x\"; }\n"
        "    }\n"
        "}\n";
    const std::vector<StyledSpan> javaSpans = engine.highlight(java, LanguageId::Java, 0, 20);
    CHECK(StyleAtSpans(javaSpans, java, "first line") == StyleId::Comment);
    CHECK(StyleAtSpans(javaSpans, java, "second line") == StyleId::Comment);
    CHECK(StyleAtSpans(javaSpans, java, "class") == StyleId::Keyword);
    CHECK(StyleAtSpans(javaSpans, java, "int") == StyleId::Type);
    CHECK(StyleAtSpans(javaSpans, java, "42") == StyleId::Number);
    CHECK(StyleAtSpans(javaSpans, java, "@Override") != StyleId::Plain);

    REQUIRE(engine.loadRulesForTesting(LanguageId::Ini, kIniRules));
    const std::string ini = "; comment\n[core]\nname = demo\nport = 8080\n";
    const std::vector<StyledSpan> iniSpans = engine.highlight(ini, LanguageId::Ini, 0, 10);
    CHECK(StyleAtSpans(iniSpans, ini, "[core]") == StyleId::Type);
    CHECK(StyleAtSpans(iniSpans, ini, "name") == StyleId::Property);
    CHECK(StyleAtSpans(iniSpans, ini, "port") == StyleId::Property);
    CHECK(StyleAtSpans(iniSpans, ini, "8080") == StyleId::Number);
    CHECK(StyleAtSpans(iniSpans, ini, "; comment") == StyleId::Comment);
}

TEST_CASE("lexical fixes for Lua/YAML/Python/Go/C#", "[intel][lexical][v120]") {
    const std::string lua = "local x = 1\n--[[ multi\nline comment ]]\nprint(x)\n";
    const std::vector<StyledSpan> luaSpans = HighlightMapper::lexicalHighlights(lua, LanguageId::Lua, 0, 20);
    CHECK(StyleAtSpans(luaSpans, lua, "multi") == StyleId::Comment);
    CHECK(StyleAtSpans(luaSpans, lua, "line comment") == StyleId::Comment);
    CHECK(StyleAtSpans(luaSpans, lua, "print") != StyleId::Comment);

    const std::string yaml = "url: https://example.test/path\n";
    const std::vector<StyledSpan> yamlSpans = HighlightMapper::lexicalHighlights(yaml, LanguageId::Yaml, 0, 10);
    CHECK(StyleAtSpans(yamlSpans, yaml, "https") != StyleId::Property);
    CHECK(StyleAtSpans(yamlSpans, yaml, "url") == StyleId::Property);

    const std::string python = "@decorator\nrf\"\"\"hello {name}\"\"\"\nvalue = 1\n";
    const std::vector<StyledSpan> pySpans = HighlightMapper::lexicalHighlights(python, LanguageId::Python, 0, 10);
    CHECK(StyleAtSpans(pySpans, python, "hello") == StyleId::String);
    CHECK(StyleAtSpans(pySpans, python, "@decorator") == StyleId::Attribute);
    CHECK(StyleAtSpans(pySpans, python, "value") != StyleId::String);

    const std::string go = "package main\nfunc f() string { return `raw\nstring` }\n";
    const std::vector<StyledSpan> goSpans = HighlightMapper::lexicalHighlights(go, LanguageId::Go, 0, 10);
    CHECK(StyleAtSpans(goSpans, go, "raw") == StyleId::String);
    CHECK(StyleAtSpans(goSpans, go, "string", 1) == StyleId::String);

    const std::string csharp = "var r = $\"\"\"raw {value}\"\"\";\nvar q = 1;\n";
    const std::vector<StyledSpan> csSpans = HighlightMapper::lexicalHighlights(csharp, LanguageId::CSharp, 0, 10);
    CHECK(StyleAtSpans(csSpans, csharp, "raw") == StyleId::String);
    CHECK(StyleAtSpans(csSpans, csharp, "q") != StyleId::String);
}
