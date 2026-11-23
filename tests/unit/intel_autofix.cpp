// SPDX-License-Identifier: MIT
// L0 micro-corrections + L1 Quick Fix tests, including single-undo semantics
// (FR-12 / SB-D01 / RED-10).
#include "catch_amalgamated.hpp"

#include <memory>
#include <string>
#include <vector>

#include "core/TextCodec.hpp"
#include "core/Types.hpp"
#include "editor/TextDocument.hpp"
#include "intelligence/AutoFixEngine.hpp"

using namespace npide;

namespace {

Diagnostic makeDiagnostic(std::string message, std::string code, std::size_t line) {
    Diagnostic diagnostic;
    diagnostic.range = Range{Position{line, 0}, Position{line, 4}};
    diagnostic.severity = Severity::Error;
    diagnostic.message = std::move(message);
    diagnostic.source = "tree-sitter";
    diagnostic.code = std::move(code);
    return diagnostic;
}

const QuickFix* findFix(const std::vector<QuickFix>& fixes, std::string_view id) {
    for (const QuickFix& fix : fixes) {
        if (fix.id == id) return &fix;
    }
    return nullptr;
}

}  // namespace

TEST_CASE("L0 auto-closes brackets and skips existing closers", "[intel][autofix]") {
    AutoFixEngine engine;
    auto edit = engine.onCharacterTyped("int value = ", 12, U'(', LanguageId::Cpp);
    REQUIRE(edit.has_value());
    REQUIRE(edit->edits.size() == 1);
    CHECK(edit->edits[0].text == "()");
    CHECK(edit->edits[0].offset == 12);
    REQUIRE(edit->caretAfter.has_value());
    CHECK(edit->caretAfter->position.column == 13);

    const std::string text = "call()";
    auto skipped = engine.onCharacterTyped(text, 5, U')', LanguageId::Cpp);
    REQUIRE(skipped.has_value());
    CHECK(skipped->edits.empty());
    REQUIRE(skipped->caretAfter.has_value());
    CHECK(skipped->caretAfter->position.column == 6);

    // Braces are not auto-closed for plain text.
    CHECK_FALSE(engine.onCharacterTyped("hello ", 6, U'{', LanguageId::PlainText).has_value());
}

TEST_CASE("L0 backspace deletes an empty bracket pair", "[intel][autofix]") {
    AutoFixEngine engine;
    auto edit = engine.onBackspace("call()", 5, LanguageId::Cpp);
    REQUIRE(edit.has_value());
    REQUIRE(edit->edits.size() == 1);
    CHECK(edit->edits[0].offset == 4);
    CHECK(edit->edits[0].length == 2);
    REQUIRE(edit->caretAfter.has_value());
    CHECK(edit->caretAfter->position.column == 4);
    CHECK_FALSE(engine.onBackspace("call", 4, LanguageId::Cpp).has_value());
}

TEST_CASE("L0 enter applies smart indentation for C++ and Lua blocks", "[intel][autofix]") {
    AutoFixEngine engine;
    auto cppEdit = engine.onEnter("int main() {", 12, LanguageId::Cpp);
    REQUIRE(cppEdit.has_value());
    REQUIRE(cppEdit->edits.size() == 1);
    CHECK(cppEdit->edits[0].text == "\n    ");
    REQUIRE(cppEdit->caretAfter.has_value());
    CHECK(cppEdit->caretAfter->position.line == 1);
    CHECK(cppEdit->caretAfter->position.column == 4);

    // Pressing enter right before '}' opens a correctly indented block.
    auto closingEdit = engine.onEnter("int main() {}", 12, LanguageId::Cpp);
    REQUIRE(closingEdit.has_value());
    REQUIRE(closingEdit->edits.size() == 1);
    CHECK(closingEdit->edits[0].text == "\n    \n");

    auto luaEdit = engine.onEnter("if ready then", 13, LanguageId::Lua);
    REQUIRE(luaEdit.has_value());
    CHECK(luaEdit->edits[0].text == "\n    ");

    auto luaEnd = engine.onEnter("    end", 7, LanguageId::Lua);
    REQUIRE(luaEnd.has_value());
    CHECK(luaEnd->edits[0].text == "\n");
}

TEST_CASE("trailing whitespace cleanup emits one edit per dirty line", "[intel][autofix]") {
    AutoFixEngine engine;
    const std::string text = "int a = 1;   \nint b = 2;\t\nint c = 3;\n";
    const std::vector<TextEdit> edits = engine.trailingWhitespaceEdits(text);
    REQUIRE(edits.size() == 2);
    CHECK(edits[0].offset == 10);
    CHECK(edits[0].length == 3);
    CHECK(std::string(text).substr(edits[1].offset, edits[1].length) == "\t");
}

TEST_CASE("Quick Fix inserts a missing semicolon and is undoable as one group", "[intel][autofix]") {
    AutoFixEngine engine;
    const std::string text = "int add(int a, int b) {\n    int sum = a + b\n    return sum;\n}\n";
    const std::vector<Diagnostic> diagnostics{
        makeDiagnostic("缺少 ';'", "missing-semicolon", 1)};
    const std::vector<QuickFix> fixes = engine.quickFixesFor(text, LanguageId::Cpp, diagnostics, 0);
    const QuickFix* fix = findFix(fixes, "insert-semicolon");
    REQUIRE(fix != nullptr);
    REQUIRE(fix->edits.size() == 1);
    CHECK(fix->edits[0].text == ";");
    CHECK(fix->edits[0].offset == text.find("int sum") + std::string("int sum = a + b").size());
    CHECK_FALSE(fix->requiresPreview);

    std::string error;
    auto document = TextDocument::createUntitled("fix.cpp", text);
    REQUIRE(document != nullptr);
    document->applyEdits(fix->edits);
    const std::string edited = document->buffer().text();
    CHECK(edited != text);
    CHECK(edited.find("int sum = a + b;") != std::string::npos);
    REQUIRE(document->canUndo());
    document->undo();
    CHECK(document->buffer().text() == text);
}

TEST_CASE("Quick Fix completes a missing Lua end", "[intel][autofix]") {
    AutoFixEngine engine;
    const std::string text = "function add(a, b)\n    return a + b\n";
    const std::vector<Diagnostic> diagnostics{makeDiagnostic("缺少 'end'", "missing-keyword", 2)};
    const std::vector<QuickFix> fixes = engine.quickFixesFor(text, LanguageId::Lua, diagnostics, 0);
    const QuickFix* fix = findFix(fixes, "insert-end");
    REQUIRE(fix != nullptr);
    REQUIRE(fix->edits.size() == 1);
    CHECK(fix->edits[0].text.find("end") != std::string::npos);
    CHECK_FALSE(fix->requiresPreview);

    std::string error;
    auto document = TextDocument::createUntitled("fix.lua", text);
    document->applyEdits(fix->edits);
    CHECK(document->buffer().text().find("end") != std::string::npos);
    document->undo();
    CHECK(document->buffer().text() == text);
}

TEST_CASE("JSON fixes remove trailing commas and close unclosed braces", "[intel][autofix]") {
    AutoFixEngine engine;
    const std::string text = "{\n  \"a\": 1,\n}\n";
    const std::vector<QuickFix> fixes = engine.jsonFixes(text, {});
    const QuickFix* trailing = findFix(fixes, "json-remove-trailing-comma");
    REQUIRE(trailing != nullptr);
    REQUIRE(trailing->edits.size() == 1);
    CHECK(trailing->edits[0].offset == text.find(','));
    CHECK(trailing->edits[0].length == 1);
    CHECK_FALSE(trailing->requiresPreview);

    const std::string unclosed = "{\n  \"a\": 1";
    const std::vector<QuickFix> unclosedFixes = engine.jsonFixes(unclosed, {});
    const QuickFix* closeFix = findFix(unclosedFixes, "json-close-brackets");
    REQUIRE(closeFix != nullptr);
    CHECK(closeFix->edits[0].text.find('}') != std::string::npos);

    // Structural formatting is destructive: it must require a preview.
    const std::string compact = "{\"a\":1,\"b\":[2,3]}";
    const std::vector<QuickFix> formatFixes = engine.jsonFixes(compact, {});
    const QuickFix* formatFix = findFix(formatFixes, "json-format");
    REQUIRE(formatFix != nullptr);
    CHECK(formatFix->requiresPreview);
    CHECK_FALSE(formatFix->edits.empty());
}

TEST_CASE("Quick Fixes are derived from the supplied diagnostics only", "[intel][autofix]") {
    AutoFixEngine engine;
    const std::string clean = "int main() { return 0; }\n";
    CHECK(engine.quickFixesFor(clean, LanguageId::Cpp, {}, 0).empty());
}
