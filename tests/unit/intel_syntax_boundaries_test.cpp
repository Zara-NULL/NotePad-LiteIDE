// SPDX-License-Identifier: MIT
// v1.3.0 八次审查 RAC-56 / BR-62 / BR-63 / HL-R8-03 / HL-R8-04:
// SyntaxRuleEngine string-escape / interpolation / heredoc / nested-comment /
// lineStateAt / standalone-gating boundaries plus the HighlightMapper Lua, C#
// raw-string, Markdown-fence and Shell-downgrade fixes.
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <process.h>
#include <string>
#include <string_view>
#include <vector>

#include "catch_amalgamated.hpp"
#include "core/LanguageId.hpp"
#include "intelligence/HighlightMapper.hpp"
#include "intelligence/SyntaxRuleEngine.hpp"
#include "intelligence/TsEngine.hpp"
#include "intelligence/Types.hpp"
#include "intel_test_util.hpp"

namespace {

namespace fs = std::filesystem;

using namespace npide;

// Forces the singleton back to the build-time embedded rule tables (several
// other test cases register in-memory rules; this keeps the boundary cases
// independent of their ordering).
void LoadEmbeddedRules() {
    SyntaxRuleEngine& engine = SyntaxRuleEngine::instance();
    engine.setExternalRulesEnabled(true);
    engine.setResourceDirectory(fs::path());
}

std::size_t LineCount(std::string_view text) {
    std::size_t lines = 1;
    for (const char c : text) {
        if (c == '\n') ++lines;
    }
    return lines;
}

std::vector<StyledSpan> Highlight(std::string_view text, LanguageId language) {
    return SyntaxRuleEngine::instance().highlight(text, language, 0, LineCount(text));
}

std::size_t OffsetOf(std::string_view text, std::string_view needle, std::size_t occurrence = 0) {
    std::size_t position = std::string_view::npos;
    std::size_t from = 0;
    for (std::size_t i = 0; i <= occurrence; ++i) {
        position = text.find(needle, from);
        if (position == std::string_view::npos) return std::string_view::npos;
        from = position + 1;
    }
    return position;
}

void LineColumn(std::string_view text, std::size_t offset, std::size_t& line, std::size_t& column) {
    line = 0;
    column = 0;
    for (std::size_t i = 0; i < offset && i < text.size(); ++i) {
        if (text[i] == '\n') {
            ++line;
            column = 0;
        } else {
            ++column;
        }
    }
}

// Last span covering the byte (matches the renderer's paint order / the engine
// overlay semantics: later spans win).
StyleId StyleAt(const std::vector<StyledSpan>& spans, std::string_view text,
                std::string_view needle, std::size_t occurrence = 0) {
    const std::size_t offset = OffsetOf(text, needle, occurrence);
    if (offset == std::string_view::npos) return StyleId::Plain;
    std::size_t line = 0;
    std::size_t column = 0;
    LineColumn(text, offset, line, column);
    StyleId result = StyleId::Plain;
    for (const StyledSpan& span : spans) {
        if (span.line != line) continue;
        if (column >= span.startColumn && column < span.endColumn) result = span.style;
    }
    return result;
}

bool CoverageHasStyle(const std::vector<StyledSpan>& spans, std::string_view text,
                      std::string_view needle, StyleId style, std::size_t occurrence = 0) {
    const std::size_t offset = OffsetOf(text, needle, occurrence);
    if (offset == std::string_view::npos) return false;
    std::size_t line = 0;
    std::size_t column = 0;
    LineColumn(text, offset, line, column);
    for (const StyledSpan& span : spans) {
        if (span.line != line || span.style != style) continue;
        if (column >= span.startColumn && column < span.endColumn) return true;
    }
    return false;
}

constexpr const char* kCustomHeredocRules = R"JSON({
  "schemaVersion": 1,
  "languageId": "shell",
  "name": "Shell",
  "extensions": ["sh"],
  "lineComment": ["#"],
  "strings": [{"start": "\"", "end": "\"", "escape": "\\"}],
  "interpolations": [{"start": "${", "end": "}"}, {"start": "$", "end": "", "requireIdentifier": true}],
  "heredoc": {"startRegex": "<<-?\\s*['\"]?([A-Za-z_][A-Za-z0-9_]*)['\"]?", "endRegex": "^\\s*\\1\\s*$",
              "style": "comment"},
  "keywords": ["echo"],
  "numbers": true
})JSON";

constexpr const char* kNestedCommentRules = R"JSON({
  "schemaVersion": 1,
  "languageId": "lua",
  "name": "Lua",
  "extensions": ["lua"],
  "lineComment": ["--"],
  "blockComment": [{"start": "/*", "end": "*/", "nested": true}],
  "strings": [{"start": "\"", "end": "\"", "escape": "\\"}],
  "keywords": ["local"],
  "numbers": true
})JSON";

constexpr const char* kFlatCommentRules = R"JSON({
  "schemaVersion": 1,
  "languageId": "lua",
  "name": "Lua",
  "extensions": ["lua"],
  "lineComment": ["--"],
  "blockComment": [{"start": "/*", "end": "*/", "nested": false}],
  "strings": [{"start": "\"", "end": "\"", "escape": "\\"}],
  "keywords": ["local"],
  "numbers": true
})JSON";

// Scratch directory under the workspace (the test host sandbox denies writes to
// the system temp directory for spawned test binaries on this Windows host).
class ScopedWorkspaceDir {
public:
    explicit ScopedWorkspaceDir(std::string_view tag) {
        static unsigned counter = 0;
        std::error_code error;
        const fs::path base = fs::current_path(error);
        if (error) return;
        const fs::path candidate =
            base / (std::string(tag) + "_" + std::to_string(_getpid()) + "_" +
                    std::to_string(counter++));
        std::error_code createError;
        fs::create_directories(candidate, createError);
        if (!createError) path_ = candidate;
    }
    ~ScopedWorkspaceDir() {
        std::error_code error;
        if (!path_.empty()) fs::remove_all(path_, error);
    }
    ScopedWorkspaceDir(const ScopedWorkspaceDir&) = delete;
    ScopedWorkspaceDir& operator=(const ScopedWorkspaceDir&) = delete;

    const fs::path& path() const { return path_; }
    fs::path join(std::string_view name) const { return path_ / fs::path(std::string(name)); }

    static bool writeFile(const fs::path& file, std::string_view content) {
        std::error_code error;
        if (!file.parent_path().empty()) fs::create_directories(file.parent_path(), error);
        std::ofstream stream(file, std::ios::binary | std::ios::trunc);
        if (!stream) return false;
        stream.write(content.data(), static_cast<std::streamsize>(content.size()));
        return stream.good();
    }

private:
    fs::path path_;
};

}  // namespace

TEST_CASE("SyntaxRuleEngine steps over escaped string delimiters byte by byte (RAC-56)",
          "[intel][syntaxrules][boundary][v130]") {
    LoadEmbeddedRules();

    // `"a \"b\""` must not be truncated at the escaped quote: the whole literal
    // stays String and the code after it keeps its own colour.
    const std::string csharp = "var a = \"a \\\"b\\\" c\";\nint tail = 1;\n";
    const std::vector<StyledSpan> csSpans = Highlight(csharp, LanguageId::CSharp);
    INFO("C# spans=" << csSpans.size());
    CHECK(StyleAt(csSpans, csharp, "a \\\"b") == StyleId::String);
    CHECK(StyleAt(csSpans, csharp, "c") == StyleId::String);
    CHECK(StyleAt(csSpans, csharp, "tail") != StyleId::String);
    CHECK(StyleAt(csSpans, csharp, "1") == StyleId::Number);

    // Java (rule-only language): identical escape semantics.
    const std::string java = "class Demo { String s = \"a \\\"b\\\" c\"; int tail = 1; }\n";
    const std::vector<StyledSpan> javaSpans = Highlight(java, LanguageId::Java);
    CHECK(StyleAt(javaSpans, java, "a \\\"b") == StyleId::String);
    CHECK(StyleAt(javaSpans, java, "tail") != StyleId::String);

    // A line-final escape keeps the multi-line literal open instead of closing.
    const std::string multiline = "echo \"abc\\\ndef\"\necho tail\n";
    const std::vector<StyledSpan> shellSpans = Highlight(multiline, LanguageId::Shell);
    CHECK(StyleAt(shellSpans, multiline, "def") == StyleId::String);
    CHECK(StyleAt(shellSpans, multiline, "tail") != StyleId::String);
}

TEST_CASE("SQL doubled single quotes neither truncate nor swallow the line (RAC-56)",
          "[intel][syntaxrules][boundary][v130]") {
    LoadEmbeddedRules();

    const std::string sql = "SELECT 'it''s ok', '' AS empty, 'x' FROM t;\nSELECT 2;\n";
    const std::vector<StyledSpan> spans = Highlight(sql, LanguageId::Sql);
    INFO("SQL spans=" << spans.size());
    CHECK(StyleAt(spans, sql, "it") == StyleId::String);
    CHECK(StyleAt(spans, sql, "s ok") == StyleId::String);
    CHECK(StyleAt(spans, sql, "x") == StyleId::String);
    CHECK(StyleAt(spans, sql, "FROM") == StyleId::Keyword);
    // The second line must stay real code (the old `search += 2` overflow left the
    // scanner in "inside string" state and swallowed everything after `''`).
    CHECK(StyleAt(spans, sql, "2") == StyleId::Number);
    CHECK(StyleAt(spans, sql, "SELECT", 1) == StyleId::Keyword);

    // Empty literal at end of statement, then a normal line.
    const std::string empty = "UPDATE t SET note = '';\nSELECT 1;\n";
    const std::vector<StyledSpan> emptySpans = Highlight(empty, LanguageId::Sql);
    CHECK(StyleAt(emptySpans, empty, "SELECT", 0) == StyleId::Keyword);
    CHECK(StyleAt(emptySpans, empty, "1") == StyleId::Number);
    for (const StyledSpan& span : emptySpans) {
        if (span.line != 1) continue;
        CHECK(span.style != StyleId::String);
    }
}

TEST_CASE("Shell single-quoted literals do not interpolate $VAR (RAC-56)",
          "[intel][syntaxrules][boundary][v130]") {
    LoadEmbeddedRules();

    const std::string text = "echo 'literal $VAR' \"expand $VAR\"\n";
    const std::vector<StyledSpan> spans = Highlight(text, LanguageId::Shell);
    INFO("Shell spans=" << spans.size());
    CHECK(StyleAt(spans, text, "literal") == StyleId::String);
    CHECK_FALSE(CoverageHasStyle(spans, text, "$VAR", StyleId::Variable, 0));
    // Double quotes keep interpolation.
    CHECK(StyleAt(spans, text, "$VAR", 1) == StyleId::Variable);
    CHECK(StyleAt(spans, text, "expand") == StyleId::String);
}

TEST_CASE("Shell heredocs use the rule style, strip <<- tabs and skip <<< (RAC-56)",
          "[intel][syntaxrules][boundary][v130]") {
    LoadEmbeddedRules();

    const std::string quoted = "cat <<'EOF'\nbody $VAR\nEOF\necho tail\n";
    const std::vector<StyledSpan> quotedSpans = Highlight(quoted, LanguageId::Shell);
    CHECK(StyleAt(quotedSpans, quoted, "body") == StyleId::String);
    CHECK(StyleAt(quotedSpans, quoted, "tail") != StyleId::String);

    // `<<-` heredoc: the terminator may carry a leading tab.
    const std::string indented = "cat <<-END\n\tindented body\n\tEND\necho after\n";
    const std::vector<StyledSpan> indentedSpans = Highlight(indented, LanguageId::Shell);
    CHECK(StyleAt(indentedSpans, indented, "indented body") == StyleId::String);
    CHECK(StyleAt(indentedSpans, indented, "after") != StyleId::String);

    // `<<<` is a here-string, not a heredoc: the following line stays normal.
    const std::string hereString = "grep x <<< \"$value\"\necho after\n";
    const std::vector<StyledSpan> hereSpans = Highlight(hereString, LanguageId::Shell);
    CHECK(StyleAt(hereSpans, hereString, "after") != StyleId::String);
    CHECK(SyntaxRuleEngine::instance().lineStateAt(hereString, LanguageId::Shell, 1) == 0);

    // Heredoc body/terminator colour comes from rules.heredoc.style, not a
    // hard-coded StyleId::String.
    REQUIRE(SyntaxRuleEngine::instance().loadRulesForTesting(LanguageId::Shell, kCustomHeredocRules));
    const std::string styled = "cat <<EOF\nbody line\nEOF\necho tail\n";
    const std::vector<StyledSpan> styledSpans = Highlight(styled, LanguageId::Shell);
    CHECK(StyleAt(styledSpans, styled, "body line") == StyleId::Comment);
    CHECK(StyleAt(styledSpans, styled, "tail") != StyleId::Comment);
    LoadEmbeddedRules();
}

TEST_CASE("Block comments honour the nested flag and lineStateAt reports real state (RAC-56)",
          "[intel][syntaxrules][boundary][v130]") {
    SyntaxRuleEngine& engine = SyntaxRuleEngine::instance();

    // Nested block comment: the inner `*/` must not close the outer comment.
    REQUIRE(engine.loadRulesForTesting(LanguageId::Lua, kNestedCommentRules));
    const std::string nested = "/* outer /* inner */ still out */\nlocal x = 1\n";
    const std::vector<StyledSpan> nestedSpans = Highlight(nested, LanguageId::Lua);
    CHECK(StyleAt(nestedSpans, nested, "still out") == StyleId::Comment);
    CHECK(StyleAt(nestedSpans, nested, "x") != StyleId::Comment);

    // Flat comment: the same text closes at the first `*/`.
    REQUIRE(engine.loadRulesForTesting(LanguageId::Lua, kFlatCommentRules));
    const std::vector<StyledSpan> flatSpans = Highlight(nested, LanguageId::Lua);
    CHECK(StyleAt(flatSpans, nested, "still out") != StyleId::Comment);

    // lineStateAt(): Java block comment spanning lines.
    LoadEmbeddedRules();
    const std::string java = "/* open\nstill comment\n*/\nint after = 1;\n";
    CHECK(engine.lineStateAt(java, LanguageId::Java, 0) == 0);
    CHECK(engine.lineStateAt(java, LanguageId::Java, 1) != 0);
    CHECK(engine.lineStateAt(java, LanguageId::Java, 2) != 0);  // starts inside
    CHECK(engine.lineStateAt(java, LanguageId::Java, 3) == 0);

    // lineStateAt(): Shell double-quoted multi-line string.
    const std::string shell = "echo \"open\nstill\nafter\"\necho tail\n";
    CHECK(engine.lineStateAt(shell, LanguageId::Shell, 0) == 0);
    CHECK(engine.lineStateAt(shell, LanguageId::Shell, 1) != 0);
    CHECK(engine.lineStateAt(shell, LanguageId::Shell, 3) == 0);

    // Encoding: the nested depth at the start of line 1 is exposed in bits 32..39.
    REQUIRE(engine.loadRulesForTesting(LanguageId::Lua, kNestedCommentRules));
    const std::string depthText = "/* a /* b\nc */ d\n*/\nlocal x = 1\n";
    const std::uint64_t state = engine.lineStateAt(depthText, LanguageId::Lua, 1);
    CHECK(state != 0);
    CHECK(((state >> 32) & 0xFFull) == 2);
    LoadEmbeddedRules();
}

TEST_CASE("Tree-sitter rule languages do not emit duplicate overlapping spans (RAC-56)",
          "[intel][syntaxrules][boundary][v130]") {
    LoadEmbeddedRules();

    REQUIRE(TsEngine::grammarAvailable(LanguageId::CSharp));
    const std::string csharp =
        "#region Demo\npublic class Demo { string Name = \"x\"; int Count = 1; }\n#endregion\n";
    const std::vector<StyledSpan> spans = Highlight(csharp, LanguageId::CSharp);
    REQUIRE_FALSE(spans.empty());

    // Exact duplicates (the old rule scan + HighlightMapper overlay produced them
    // for Tree-sitter languages) must be collapsed.
    std::size_t duplicates = 0;
    for (std::size_t i = 0; i < spans.size(); ++i) {
        for (std::size_t j = i + 1; j < spans.size(); ++j) {
            if (spans[i].line == spans[j].line && spans[i].startColumn == spans[j].startColumn &&
                spans[i].endColumn == spans[j].endColumn && spans[i].style == spans[j].style) {
                ++duplicates;
            }
        }
    }
    INFO("duplicate span pairs=" << duplicates);
    CHECK(duplicates == 0);
    CHECK(StyleAt(spans, csharp, "\"x\"") == StyleId::String);
    CHECK(StyleAt(spans, csharp, "#region") == StyleId::Preprocessor);
    CHECK(StyleAt(spans, csharp, "Count") != StyleId::String);
}

TEST_CASE("NPIDE_STANDALONE_EMBED_ONLY-style gate blocks external rule directories (RAC-56)",
          "[intel][syntaxrules][boundary][v130]") {
    ScopedWorkspaceDir directory("npide_rules");
    SyntaxRuleEngine& engine = SyntaxRuleEngine::instance();
    REQUIRE(directory.path().empty() == false);
    constexpr const char* kCustomRules = R"JSON({
  "schemaVersion": 1,
  "languageId": "shell",
  "name": "Shell",
  "extensions": ["sh"],
  "lineComment": ["#"],
  "strings": [{"start": "\"", "end": "\"", "escape": "\\"}],
  "keywords": ["zzmarker"],
  "numbers": true
})JSON";
    REQUIRE(ScopedWorkspaceDir::writeFile(directory.join("shell.syntax.json"), kCustomRules));

    // Portable product form: external rule directory wins.
    engine.setExternalRulesEnabled(true);
    engine.setResourceDirectory(directory.path());
    REQUIRE(SyntaxRuleEngine::hasRules(LanguageId::Shell));
    CHECK(StyleAt(Highlight("zzmarker\n", LanguageId::Shell), "zzmarker\n", "zzmarker") ==
          StyleId::Keyword);

    // Strict single-exe product: the external directory is ignored and the
    // embedded table is still used.
    engine.setExternalRulesEnabled(false);
    engine.setResourceDirectory(directory.path());
    CHECK_FALSE(engine.externalRulesEnabled());
    REQUIRE(SyntaxRuleEngine::hasRules(LanguageId::Shell));
    CHECK(StyleAt(Highlight("zzmarker\n", LanguageId::Shell), "zzmarker\n", "zzmarker") !=
          StyleId::Keyword);

    // The NPIDE_SYNTAX_DIR environment override is ignored as well.
    REQUIRE(_putenv_s("NPIDE_SYNTAX_DIR", directory.path().string().c_str()) == 0);
    engine.setResourceDirectory(fs::path());
    CHECK(StyleAt(Highlight("zzmarker\n", LanguageId::Shell), "zzmarker\n", "zzmarker") !=
          StyleId::Keyword);
    engine.setExternalRulesEnabled(true);
    engine.setResourceDirectory(fs::path());
    CHECK(StyleAt(Highlight("zzmarker\n", LanguageId::Shell), "zzmarker\n", "zzmarker") ==
          StyleId::Keyword);
    (void)_putenv_s("NPIDE_SYNTAX_DIR", "");

    // Restore the embedded rules for the remaining cases.
    LoadEmbeddedRules();
}

TEST_CASE("HighlightMapper fixes Lua long comments, C# raw-string EOF and Markdown fences (RAC-56)",
          "[intel][lexical][boundary][v130]") {
    // `--[foo` is a line comment, not an unterminated long comment to EOF.
    const std::string luaTrap = "local x = 1\n--[foo\nprint(x)\n";
    const std::vector<StyledSpan> trapSpans =
        HighlightMapper::lexicalHighlights(luaTrap, LanguageId::Lua, 0, 10);
    CHECK(StyleAt(trapSpans, luaTrap, "--[foo") == StyleId::Comment);
    CHECK(StyleAt(trapSpans, luaTrap, "print") != StyleId::Comment);

    // `--[=[ ... ]=]` pairs the equal-sign count.
    const std::string luaLong = "local a = 1\n--[=[ block\nstill inside\n]=]\nlocal b = 2\n";
    const std::vector<StyledSpan> longSpans =
        HighlightMapper::lexicalHighlights(luaLong, LanguageId::Lua, 0, 10);
    CHECK(StyleAt(longSpans, luaLong, "block") == StyleId::Comment);
    CHECK(StyleAt(longSpans, luaLong, "still inside") == StyleId::Comment);
    CHECK(StyleAt(longSpans, luaLong, "b = 2") != StyleId::Comment);

    // `--[==[ ... ]==]` too.
    const std::string luaDeep = "--[==[ deep\nstill deep\n]==]\nlocal c = 3\n";
    const std::vector<StyledSpan> deepSpans =
        HighlightMapper::lexicalHighlights(luaDeep, LanguageId::Lua, 0, 10);
    CHECK(StyleAt(deepSpans, luaDeep, "still deep") == StyleId::Comment);
    CHECK(StyleAt(deepSpans, luaDeep, "c = 3") != StyleId::Comment);

    // C# raw string that ends the document with exactly three quotes (`i+2`
    // boundary; the old `i+3 < size` missed the final quote).
    const std::string rawEof = "var s = \"\"\"\nraw text\n\"\"\"";
    const std::vector<StyledSpan> eofSpans =
        HighlightMapper::lexicalHighlights(rawEof, LanguageId::CSharp, 0, 10);
    CHECK(StyleAt(eofSpans, rawEof, "raw text") == StyleId::String);
    std::size_t lastLine = 0;
    std::size_t lastColumn = 0;
    LineColumn(rawEof, rawEof.size() - 1, lastLine, lastColumn);
    CHECK(CoverageHasStyle(eofSpans, rawEof, rawEof.substr(rawEof.size() - 3), StyleId::String));

    // 4+ opening quotes: the raw literal still closes on the matching run.
    const std::string raw4 = "var t = \"\"\"\"quote 4\"\"\"\";\nint after = 1;\n";
    const std::vector<StyledSpan> raw4Spans =
        HighlightMapper::lexicalHighlights(raw4, LanguageId::CSharp, 0, 10);
    CHECK(StyleAt(raw4Spans, raw4, "quote 4") == StyleId::String);
    CHECK(StyleAt(raw4Spans, raw4, "after") != StyleId::String);

    // Markdown: a fence opened on line 2 keeps the viewport at line 150 coloured
    // (the old scanner only tracked fences inside the requested range).
    std::string markdown = "# Title\n\n```cpp\n";
    for (int i = 0; i < 200; ++i) {
        markdown += "int value_" + std::to_string(i) + " = " + std::to_string(i) + ";\n";
    }
    markdown += "```\n\n## After\n\nplain text\n";
    const std::vector<StyledSpan> farSpans =
        HighlightMapper::lexicalHighlights(markdown, LanguageId::Markdown, 150, 160);
    bool anyString = false;
    for (const StyledSpan& span : farSpans) {
        if (span.line >= 150 && span.line <= 160 && span.style == StyleId::String) anyString = true;
    }
    CHECK(anyString);
    const std::vector<StyledSpan> afterSpans =
        HighlightMapper::lexicalHighlights(markdown, LanguageId::Markdown, 203, 207);
    bool headingFound = false;
    for (const StyledSpan& span : afterSpans) {
        if (span.line == 205 && span.style == StyleId::Heading) headingFound = true;
        if (span.line == 207) CHECK(span.style != StyleId::String);
    }
    CHECK(headingFound);
}

TEST_CASE("Shell lexical downgrade routes through the rule engine for ${VAR}/$(cmd)/heredocs",
          "[intel][lexical][boundary][v130]") {
    const std::string shell =
        "name=\"x\"\necho ${name:-y} $(pwd)\ncat <<EOF\nheredoc body\nEOF\necho tail\n";
    // HighlightMapper::lexicalHighlights() is the degraded / viewport base-layer
    // entry point; for Shell it must reach the rule engine (HL-R8-04 / BR-63).
    const std::vector<StyledSpan> spans =
        HighlightMapper::lexicalHighlights(shell, LanguageId::Shell, 0, LineCount(shell));
    REQUIRE_FALSE(spans.empty());
    CHECK(StyleAt(spans, shell, "${name:-y}") == StyleId::Variable);
    CHECK(StyleAt(spans, shell, "$(pwd)") == StyleId::Variable);
    CHECK(StyleAt(spans, shell, "heredoc body") == StyleId::String);
    CHECK(StyleAt(spans, shell, "tail") != StyleId::String);
    CHECK(StyleAt(spans, shell, "tail") != StyleId::Comment);
}
