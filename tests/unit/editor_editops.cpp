// SPDX-License-Identifier: MIT
// TextEditOperations unittest: indentation, comment toggling, line commands,
// bracket pairing, case conversion and line/word ranges.

#include <algorithm>
#include <string>
#include <vector>

#include "catch_amalgamated.hpp"
#include "editor/TextEditOperations.hpp"

using npide::LanguageId;
using npide::Range;
using npide::Position;
using npide::TextEdit;
using npide::tedit::CaseTransformResult;

namespace {

std::string ApplyEdits(std::string text, std::vector<TextEdit> edits) {
    std::sort(edits.begin(), edits.end(), [](const TextEdit& a, const TextEdit& b) {
        return a.offset > b.offset;
    });
    for (const TextEdit& edit : edits) {
        REQUIRE(edit.offset <= text.size());
        REQUIRE(edit.offset + edit.length <= text.size());
        text.replace(edit.offset, edit.length, edit.text);
    }
    return text;
}

npide::tedit::IndentOptions Spaces(int size = 4) {
    npide::tedit::IndentOptions options;
    options.tabSize = size;
    options.insertSpaces = true;
    return options;
}

npide::tedit::IndentOptions Tabs(int size = 4) {
    npide::tedit::IndentOptions options;
    options.tabSize = size;
    options.insertSpaces = false;
    return options;
}

}  // namespace

TEST_CASE("tedit auto indent derives indentation from the previous line",
          "[editor][editops][indent]") {
    CHECK(npide::tedit::autoIndentForNewLine("    if (x) {", LanguageId::Cpp, Spaces()) ==
          "        ");
    CHECK(npide::tedit::autoIndentForNewLine("int x;", LanguageId::Cpp, Spaces()) == "");
    CHECK(npide::tedit::autoIndentForNewLine("\tif (x) {", LanguageId::Cpp, Tabs()) == "\t\t");
    CHECK(npide::tedit::autoIndentForNewLine("    plain text", LanguageId::PlainText, Spaces()) ==
          "    ");
    CHECK(npide::tedit::autoIndentForNewLine("", LanguageId::Cpp, Spaces()) == "");
    CHECK(npide::tedit::autoIndentForNewLine("   ", LanguageId::Cpp, Spaces()) == "   ");
    CHECK(npide::tedit::autoIndentForNewLine("  if x then", LanguageId::Lua, Spaces()) ==
          "      ");
    CHECK(npide::tedit::autoIndentForNewLine("  {", LanguageId::Json, Spaces()) == "      ");
    CHECK(npide::tedit::autoIndentForNewLine("  [", LanguageId::Json, Spaces()) == "      ");
    CHECK(npide::tedit::autoIndentForNewLine("  def f():", LanguageId::Python, Spaces()) ==
          "      ");
}

TEST_CASE("tedit outdentAmount respects spaces and tabs", "[editor][editops][indent]") {
    CHECK(npide::tedit::outdentAmount("    x", Spaces(4)) == 4);
    CHECK(npide::tedit::outdentAmount("        x", Spaces(4)) == 4);
    CHECK(npide::tedit::outdentAmount("  x", Spaces(4)) == 2);
    CHECK(npide::tedit::outdentAmount("\tx", Spaces(4)) == 1);
    CHECK(npide::tedit::outdentAmount("x", Spaces(4)) == 0);
    CHECK(npide::tedit::outdentAmount("", Spaces(4)) == 0);
}

TEST_CASE("tedit indent and outdent line ranges", "[editor][editops][indent]") {
    const std::string text = "a\n    b\nc";
    const std::vector<TextEdit> indentEdits = npide::tedit::indentLines(text, 0, text.size(),
                                                                        Spaces(4));
    REQUIRE(indentEdits.size() == 3);
    CHECK(indentEdits[0].offset == 0);
    CHECK(indentEdits[1].offset == 2);
    CHECK(indentEdits[2].offset == 8);
    CHECK(indentEdits[0].text == "    ");
    CHECK(ApplyEdits(text, indentEdits) == "    a\n        b\n    c");

    const std::vector<TextEdit> tabEdits = npide::tedit::indentLines(text, 0, text.size(),
                                                                     Tabs());
    CHECK(ApplyEdits(text, tabEdits) == "\ta\n\t    b\n\tc");

    const std::vector<TextEdit> outdentEdits =
        npide::tedit::outdentLines("    a\n  b\n\tc", 0, 12, Spaces(4));
    REQUIRE(outdentEdits.size() == 3);
    CHECK(outdentEdits[0].length == 4);
    CHECK(outdentEdits[1].length == 2);
    CHECK(outdentEdits[2].length == 1);
    CHECK(ApplyEdits("    a\n  b\n\tc", outdentEdits) == "a\nb\nc");

    // A single line at the very end of the buffer.
    const std::vector<TextEdit> lastLine = npide::tedit::outdentLines("x\n    y", 3, 3,
                                                                      Spaces(4));
    REQUIRE(lastLine.size() == 1);
    CHECK(lastLine[0].offset == 2);
    CHECK(lastLine[0].length == 4);
}

TEST_CASE("tedit toggle line comment comments and uncomments", "[editor][editops][comment]") {
    const std::string cpp = "int x;\n    int y;\n\nint z;\n";
    const std::vector<TextEdit> commentEdits =
        npide::tedit::toggleLineComment(cpp, 0, cpp.size(), LanguageId::Cpp);
    REQUIRE_FALSE(commentEdits.empty());
    const std::string commented = ApplyEdits(cpp, commentEdits);
    CHECK(commented == "// int x;\n    // int y;\n\n// int z;\n");

    const std::vector<TextEdit> uncommentEdits =
        npide::tedit::toggleLineComment(commented, 0, commented.size(), LanguageId::Cpp);
    const std::string uncommented = ApplyEdits(commented, uncommentEdits);
    CHECK(uncommented == cpp);

    // Lua uses the deterministic "--" token.
    const std::string lua = "print(1)\nprint(2)\n";
    const std::string luaCommented =
        ApplyEdits(lua, npide::tedit::toggleLineComment(lua, 0, lua.size(), LanguageId::Lua));
    CHECK(luaCommented == "-- print(1)\n-- print(2)\n");
    CHECK(ApplyEdits(luaCommented,
                     npide::tedit::toggleLineComment(luaCommented, 0, luaCommented.size(),
                                                     LanguageId::Lua)) == lua);

    // Languages without a line comment token produce no edits.
    CHECK(npide::tedit::toggleLineComment(cpp, 0, cpp.size(), LanguageId::PlainText).empty());
}

TEST_CASE("tedit line duplication and movement", "[editor][editops][lines]") {
    // Duplicate a middle line.
    const std::string text = "a\nb\nc";
    const std::string duplicated = ApplyEdits(text, npide::tedit::duplicateLines(text, 2, 2));
    CHECK(duplicated == "a\nb\nb\nc");

    // Duplicate the final line (no trailing EOL).
    const std::string lastDuplicated = ApplyEdits(text, npide::tedit::duplicateLines(text, 4, 4));
    CHECK(lastDuplicated == "a\nb\nc\nc");

    // Move a line up / down.
    CHECK(ApplyEdits(text, npide::tedit::moveLinesUp(text, 2, 2)) == "b\na\nc");
    CHECK(ApplyEdits(text, npide::tedit::moveLinesDown(text, 0, 0)) == "b\na\nc");
    // Moving the first line up or the last line down is a no-op.
    CHECK(npide::tedit::moveLinesUp(text, 0, 0).empty());
    CHECK(npide::tedit::moveLinesDown(text, 4, 4).empty());

    // Multi-line block move.
    const std::string block = "a\nb\nc\nd";
    CHECK(ApplyEdits(block, npide::tedit::moveLinesUp(block, 4, 5)) == "a\nc\nb\nd");
    CHECK(ApplyEdits(block, npide::tedit::moveLinesDown(block, 0, 1)) == "b\na\nc\nd");

    // Delete lines (middle, last, first, everything).
    CHECK(ApplyEdits(text, npide::tedit::deleteLines(text, 2, 2)) == "a\nc");
    CHECK(ApplyEdits(text, npide::tedit::deleteLines(text, 4, 4)) == "a\nb");
    CHECK(ApplyEdits(text, npide::tedit::deleteLines(text, 0, 0)) == "b\nc");
    const std::vector<TextEdit> all = npide::tedit::deleteLines(text, 0, text.size());
    CHECK(ApplyEdits(text, all).empty());
}

TEST_CASE("tedit bracket helpers", "[editor][editops][brackets]") {
    CHECK(npide::tedit::matchingCloser(U'(') == std::optional<char32_t>(U')'));
    CHECK(npide::tedit::matchingCloser(U'[') == std::optional<char32_t>(U']'));
    CHECK(npide::tedit::matchingCloser(U'{') == std::optional<char32_t>(U'}'));
    CHECK_FALSE(npide::tedit::matchingCloser(U'x').has_value());

    CHECK(npide::tedit::isOpeningBracket(U'('));
    CHECK(npide::tedit::isOpeningBracket(U'{'));
    CHECK_FALSE(npide::tedit::isOpeningBracket(U')'));
    CHECK(npide::tedit::isClosingBracket(U']'));
    CHECK(npide::tedit::isClosingBracket(U'}'));
    CHECK_FALSE(npide::tedit::isClosingBracket(U'['));

    const std::string text = ")x";
    CHECK(npide::tedit::shouldSkipClosingChar(text, 0, U')'));
    CHECK_FALSE(npide::tedit::shouldSkipClosingChar(text, 0, U']'));
    CHECK_FALSE(npide::tedit::shouldSkipClosingChar(text, 2, U')'));
    CHECK(npide::tedit::shouldSkipClosingChar("\"x\"", 0, U'"'));
}

TEST_CASE("tedit case transformation and ranges", "[editor][editops][case]") {
    CaseTransformResult upper = npide::tedit::transformSelectionCase("Hello World", true);
    CHECK(upper.changed);
    CHECK(upper.text == "HELLO WORLD");
    CaseTransformResult lower = npide::tedit::transformSelectionCase("Hello World", false);
    CHECK(lower.changed);
    CHECK(lower.text == "hello world");
    CaseTransformResult unchanged = npide::tedit::transformSelectionCase("12345", true);
    CHECK_FALSE(unchanged.changed);
    CHECK(unchanged.text == "12345");
    // Non-ASCII bytes are preserved untouched (ASCII-only folding).
    CaseTransformResult cjk = npide::tedit::transformSelectionCase("abc\xE6\xB1\x89", true);
    CHECK(cjk.text == "ABC\xE6\xB1\x89");

    const std::string text = "hello_world foo\nsecond line";
    const Range word = npide::tedit::wordRangeAt(text, 2);
    CHECK(word.start == (Position{0, 0}));
    CHECK(word.end == (Position{0, 11}));
    const Range secondWord = npide::tedit::wordRangeAt(text, 13);
    CHECK(secondWord.start == (Position{0, 12}));
    CHECK(secondWord.end == (Position{0, 15}));
    const Range between = npide::tedit::wordRangeAt(text, 11);  // space
    CHECK(between.start == between.end);

    const Range firstLine = npide::tedit::lineRangeAt(text, 3);
    CHECK(firstLine.start == (Position{0, 0}));
    CHECK(firstLine.end == (Position{1, 0}));
    const Range lastLine = npide::tedit::lineRangeAt(text, 20);
    CHECK(lastLine.start == (Position{1, 0}));
    CHECK(lastLine.end == (Position{1, std::string("second line").size()}));
}
