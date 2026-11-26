// SPDX-License-Identifier: MIT
// v1.3.0 T2.7 (XREF-R8-03 / BR-65 / RAC-58): snippet multi-placeholder session
// regression. The v1.2.0 viewport called endSnippetSession() on the first typed
// character, so "${2:right}" became unreachable after rewriting "${1:left}".
// These cases verify that typing inside the active placeholder:
//   * keeps the session active,
//   * stretches the active slot and shifts every later slot / the final caret by
//     the edit delta,
//   * still lets Tab advance to the next placeholder and Esc end the session,
//   * ends the session when the caret leaves every placeholder range.
#include <windows.h>

#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <system_error>

#include "catch_amalgamated.hpp"
#include "editor/TextDocument.hpp"
#include "ui/EditorViewport.hpp"

namespace {

using npide::Size;
using npide::TextDocument;
using npide::ui::EditorViewport;
using npide::ui::EditorViewportContext;

constexpr WPARAM kVkTab = 0x09;
constexpr WPARAM kVkEscape = 0x1B;
constexpr WPARAM kVkBack = 0x08;
constexpr WPARAM kVkDelete = 0x2E;

std::filesystem::path MakeFixture(const std::string& name, const std::string& text) {
    const std::filesystem::path file = std::filesystem::current_path() / name;
    std::ofstream output(file, std::ios::out | std::ios::binary | std::ios::trunc);
    REQUIRE(output.is_open());
    output << text;
    output.close();
    return file;
}

std::shared_ptr<TextDocument> LoadDocument(const std::filesystem::path& file) {
    std::string error;
    std::shared_ptr<TextDocument> document = TextDocument::load(file, &error);
    REQUIRE(document != nullptr);
    return document;
}

}  // namespace

TEST_CASE("Typing in the active snippet placeholder keeps the session alive",
          "[ui][snippet][v130]") {
    const std::filesystem::path file = MakeFixture("npide-snippet-live.cpp", "\n");
    auto document = LoadDocument(file);
    EditorViewport viewport;
    viewport.initialize(EditorViewportContext{});
    viewport.setDocument(document, nullptr);
    viewport.setCaretOffset(0, false);

    viewport.insertCompletion("add(${1:left}, ${2:right})$0");
    REQUIRE(viewport.snippetSessionActive());
    REQUIRE(viewport.document()->buffer().text().find("add(left, right)") != std::string::npos);
    REQUIRE(viewport.selectedText() == "left");
    REQUIRE(viewport.snippetSlotCount() == 2);
    CHECK(viewport.snippetSlotStart(0) == 4);
    CHECK(viewport.snippetSlotEnd(0) == 8);   // "left"
    CHECK(viewport.snippetSlotStart(1) == 10);
    CHECK(viewport.snippetSlotEnd(1) == 15);  // "right"
    CHECK(viewport.snippetFinalCaret() == 16);

    // Replace the selected placeholder "left" with a single character.
    CHECK(viewport.handleChar(L'L'));
    CHECK(viewport.snippetSessionActive());
    CHECK(viewport.document()->buffer().text().find("add(L, right)") != std::string::npos);
    CHECK(viewport.caretOffset() == 5);
    CHECK(viewport.snippetSlotStart(0) == 4);
    CHECK(viewport.snippetSlotEnd(0) == 5);
    // Later placeholder shifted left by the net edit delta (-3).
    CHECK(viewport.snippetSlotStart(1) == 7);
    CHECK(viewport.snippetSlotEnd(1) == 12);
    CHECK(viewport.snippetFinalCaret() == 13);

    // Tab must still reach the second placeholder and select it.
    CHECK(viewport.handleKeyDown(kVkTab, 0));
    CHECK(viewport.snippetNextSlot() == 2);
    CHECK(viewport.selectedText() == "right");

    // Rewriting the second placeholder stretches it and shifts the final caret.
    CHECK(viewport.handleChar(L'R'));
    CHECK(viewport.snippetSessionActive());
    CHECK(viewport.document()->buffer().text().find("add(L, R)") != std::string::npos);
    CHECK(viewport.snippetSlotStart(1) == 7);
    CHECK(viewport.snippetSlotEnd(1) == 8);
    CHECK(viewport.snippetFinalCaret() == 9);

    // Tab past the last placeholder ends the session at $0.
    CHECK(viewport.handleKeyDown(kVkTab, 0));
    CHECK_FALSE(viewport.snippetSessionActive());
    CHECK(viewport.caretOffset() == 9);

    std::error_code ec;
    std::filesystem::remove(file, ec);
}

TEST_CASE("Caret inside the placeholder keeps typing in it; Esc ends the session",
          "[ui][snippet][v130]") {
    const std::filesystem::path file = MakeFixture("npide-snippet-escape.cpp", "\n");
    auto document = LoadDocument(file);
    EditorViewport viewport;
    viewport.initialize(EditorViewportContext{});
    viewport.setDocument(document, nullptr);
    viewport.setCaretOffset(0, false);

    viewport.insertCompletion("main(${1:arg})$0");
    REQUIRE(viewport.snippetSessionActive());
    // Caret placed inside the placeholder (not selecting the whole slot).
    viewport.setCaretOffset(viewport.snippetSlotStart(0) + 1, false);
    CHECK(viewport.handleChar(L'X'));
    CHECK(viewport.snippetSessionActive());
    CHECK(viewport.document()->buffer().text().find("main(aXrg)") != std::string::npos);
    CHECK(viewport.snippetSlotStart(0) == 5);
    CHECK(viewport.snippetSlotEnd(0) == 9);

    // Esc closes the session.
    CHECK(viewport.handleKeyDown(kVkEscape, 0));
    CHECK_FALSE(viewport.snippetSessionActive());

    std::error_code ec;
    std::filesystem::remove(file, ec);
}

TEST_CASE("Typing after the caret leaves every placeholder ends the session",
          "[ui][snippet][v130]") {
    const std::filesystem::path file = MakeFixture("npide-snippet-outside.cpp", "\n");
    auto document = LoadDocument(file);
    EditorViewport viewport;
    viewport.initialize(EditorViewportContext{});
    viewport.setDocument(document, nullptr);
    viewport.setCaretOffset(0, false);

    viewport.insertCompletion("call(${1:x})$0");
    REQUIRE(viewport.snippetSessionActive());
    // Jump to the document end (outside all placeholder ranges) and type.
    viewport.setCaretOffset(viewport.document()->length(), false);
    CHECK(viewport.handleChar(L'Z'));
    CHECK_FALSE(viewport.snippetSessionActive());

    std::error_code ec;
    std::filesystem::remove(file, ec);
}

// ---------------------------------------------------------------------------
// v1.4.0 T4.7 (HL-R9-01 / BR-78 / RAC-69): Backspace / Delete inside a live
// placeholder used to call endSnippetSession() unconditionally, so the following
// tabstops became unreachable. The session must survive, the slot must shrink and
// its offsets stay exact for typing / undo / redo / paste (which all route
// through the same document-change offset mapper).
// ---------------------------------------------------------------------------

TEST_CASE("Backspace inside a placeholder shrinks the slot and keeps the session",
          "[ui][snippet][backspace][v140]") {
    const std::filesystem::path file = MakeFixture("npide-snippet-backspace.cpp", "\n");
    auto document = LoadDocument(file);
    EditorViewport viewport;
    viewport.initialize(EditorViewportContext{});
    viewport.setDocument(document, nullptr);
    viewport.setCaretOffset(0, false);

    viewport.insertCompletion("add(${1:left}, ${2:right})$0");
    REQUIRE(viewport.snippetSessionActive());
    CHECK(viewport.selectedText() == "left");

    // In-place typing inside the placeholder: "left" -> "lZeft".
    viewport.setCaretOffset(viewport.snippetSlotStart(0) + 1, false);
    CHECK(viewport.handleChar(L'Z'));
    REQUIRE(viewport.document()->buffer().text().find("add(lZeft, right)") != std::string::npos);
    CHECK(viewport.snippetSlotStart(0) == 4);
    CHECK(viewport.snippetSlotEnd(0) == 9);
    CHECK(viewport.snippetSlotStart(1) == 11);

    // Backspace must shrink the slot, keep the session alive and fix later slots.
    CHECK(viewport.handleKeyDown(kVkBack, 0));
    CHECK(viewport.snippetSessionActive());
    CHECK(viewport.document()->buffer().text().find("add(left, right)") != std::string::npos);
    CHECK(viewport.snippetSlotStart(0) == 4);
    CHECK(viewport.snippetSlotEnd(0) == 8);
    CHECK(viewport.snippetSlotStart(1) == 10);
    CHECK(viewport.snippetSlotEnd(1) == 15);
    CHECK(viewport.snippetFinalCaret() == 16);
    CHECK(viewport.caretOffset() == 5);

    // Tab still reaches the second placeholder.
    CHECK(viewport.handleKeyDown(kVkTab, 0));
    CHECK(viewport.snippetNextSlot() == 2);
    CHECK(viewport.selectedText() == "right");

    std::error_code ec;
    std::filesystem::remove(file, ec);
}

TEST_CASE("Delete inside a placeholder shrinks the slot and Tab still advances",
          "[ui][snippet][delete][v140]") {
    const std::filesystem::path file = MakeFixture("npide-snippet-delete.cpp", "\n");
    auto document = LoadDocument(file);
    EditorViewport viewport;
    viewport.initialize(EditorViewportContext{});
    viewport.setDocument(document, nullptr);
    viewport.setCaretOffset(0, false);

    viewport.insertCompletion("call(${1:xy})$0");
    REQUIRE(viewport.snippetSessionActive());
    REQUIRE(viewport.snippetSlotCount() == 1);
    CHECK(viewport.snippetSlotStart(0) == 5);
    CHECK(viewport.snippetSlotEnd(0) == 7);

    viewport.setCaretOffset(viewport.snippetSlotStart(0), false);
    CHECK(viewport.handleKeyDown(kVkDelete, 0));
    CHECK(viewport.snippetSessionActive());
    CHECK(viewport.document()->buffer().text().find("call(y)") != std::string::npos);
    CHECK(viewport.snippetSlotStart(0) == 5);
    CHECK(viewport.snippetSlotEnd(0) == 6);
    CHECK(viewport.snippetFinalCaret() == 7);

    // Typing still lands in the (shrunk) placeholder, then Tab ends at $0.
    CHECK(viewport.handleChar(L'Y'));
    CHECK(viewport.snippetSessionActive());
    CHECK(viewport.document()->buffer().text().find("call(Yy)") != std::string::npos);
    CHECK(viewport.handleKeyDown(kVkTab, 0));
    CHECK_FALSE(viewport.snippetSessionActive());
    CHECK(viewport.caretOffset() == 8);

    std::error_code ec;
    std::filesystem::remove(file, ec);
}

TEST_CASE("Undo and redo keep snippet placeholder offsets in sync",
          "[ui][snippet][undo][v140]") {
    const std::filesystem::path file = MakeFixture("npide-snippet-undo.cpp", "\n");
    auto document = LoadDocument(file);
    EditorViewport viewport;
    viewport.initialize(EditorViewportContext{});
    viewport.setDocument(document, nullptr);
    viewport.setCaretOffset(0, false);

    viewport.insertCompletion("add(${1:left}, ${2:right})$0");
    REQUIRE(viewport.snippetSessionActive());
    viewport.setCaretOffset(viewport.snippetSlotStart(0) + 1, false);
    CHECK(viewport.handleChar(L'Z'));
    REQUIRE(viewport.snippetSlotEnd(0) == 9);

    viewport.undo();
    CHECK(viewport.snippetSessionActive());
    CHECK(viewport.document()->buffer().text().find("add(left, right)") != std::string::npos);
    CHECK(viewport.snippetSlotStart(0) == 4);
    CHECK(viewport.snippetSlotEnd(0) == 8);
    CHECK(viewport.snippetSlotStart(1) == 10);
    CHECK(viewport.snippetSlotEnd(1) == 15);
    CHECK(viewport.snippetFinalCaret() == 16);

    viewport.redo();
    CHECK(viewport.snippetSessionActive());
    CHECK(viewport.document()->buffer().text().find("add(lZeft, right)") != std::string::npos);
    CHECK(viewport.snippetSlotEnd(0) == 9);
    CHECK(viewport.snippetSlotStart(1) == 11);

    // Tab still reaches the next placeholder after undo/redo churn.
    viewport.undo();
    CHECK(viewport.handleKeyDown(kVkTab, 0));
    CHECK(viewport.snippetNextSlot() == 2);
    CHECK(viewport.selectedText() == "right");

    std::error_code ec;
    std::filesystem::remove(file, ec);
}

// ---------------------------------------------------------------------------
// v1.4.1 T4.1 (UI-R10-01 / BR-90 / RAC-81): undoing the whole snippet insertion
// used to keep snippet_.active == true with every slot collapsed to [pos, pos),
// so the next Tab jumped into that degenerate ghost slot instead of indenting.
// The session must end (slots cleared) as soon as the inserted block is gone.
// ---------------------------------------------------------------------------

TEST_CASE("Undoing the whole snippet insertion closes the ghost session",
          "[ui][snippet][undo][v141]") {
    const std::filesystem::path file = MakeFixture("npide-snippet-ghost.cpp", "\n");
    auto document = LoadDocument(file);
    EditorViewport viewport;
    viewport.initialize(EditorViewportContext{});
    viewport.setDocument(document, nullptr);
    viewport.setCaretOffset(0, false);

    viewport.insertCompletion("add(${1:left}, ${2:right})$0");
    REQUIRE(viewport.snippetSessionActive());
    REQUIRE(viewport.snippetSlotCount() == 2);
    REQUIRE(viewport.document()->buffer().text() == "add(left, right)\n");

    // One undo removes the complete insertion (it is a single undo transaction).
    viewport.undo();
    CHECK(viewport.document()->buffer().text() == "\n");
    CHECK_FALSE(viewport.snippetSessionActive());
    CHECK(viewport.snippetSlotCount() == 0);

    // Redo restores the text but the stale session must stay closed.
    viewport.redo();
    CHECK(viewport.document()->buffer().text() == "add(left, right)\n");
    CHECK_FALSE(viewport.snippetSessionActive());
    CHECK(viewport.snippetSlotCount() == 0);
    viewport.undo();
    CHECK(viewport.document()->buffer().text() == "\n");

    // Tab must indent, not jump into the [pos, pos) ghost placeholder.
    const Size before = viewport.document()->length();
    CHECK(viewport.handleKeyDown(kVkTab, 0));
    CHECK_FALSE(viewport.snippetSessionActive());
    CHECK(viewport.document()->length() > before);
    CHECK(viewport.caretOffset() > 0);

    std::error_code ec;
    std::filesystem::remove(file, ec);
}

TEST_CASE("Undoing a snippet inserted into an empty document closes it",
          "[ui][snippet][undo][empty][v141]") {
    const std::filesystem::path file = MakeFixture("npide-snippet-ghost-empty.cpp", "");
    auto document = LoadDocument(file);
    REQUIRE(document->length() == 0);
    EditorViewport viewport;
    viewport.initialize(EditorViewportContext{});
    viewport.setDocument(document, nullptr);
    viewport.setCaretOffset(0, false);

    viewport.insertCompletion("main(${1:arg})$0");
    REQUIRE(viewport.snippetSessionActive());
    REQUIRE(viewport.document()->length() > 0);

    // The document falls back to the empty pre-insertion buffer.
    viewport.undo();
    CHECK(document->length() == 0);
    CHECK_FALSE(viewport.snippetSessionActive());
    CHECK(viewport.snippetSlotCount() == 0);
    // Tab in an empty document still inserts indentation.
    CHECK(viewport.handleKeyDown(kVkTab, 0));
    CHECK(viewport.document()->length() > 0);

    std::error_code ec;
    std::filesystem::remove(file, ec);
}

TEST_CASE("Replacement edits route through the snippet offset mapper",
          "[ui][snippet][paste][v140]") {
    const std::filesystem::path file = MakeFixture("npide-snippet-paste.cpp", "\n");
    auto document = LoadDocument(file);
    EditorViewport viewport;
    viewport.initialize(EditorViewportContext{});
    viewport.setDocument(document, nullptr);
    viewport.setCaretOffset(0, false);

    viewport.insertCompletion("main(${1:arg})$0");
    REQUIRE(viewport.snippetSessionActive());
    CHECK(viewport.snippetSlotStart(0) == 5);
    CHECK(viewport.snippetSlotEnd(0) == 8);

    // pasteClipboard() delegates to replaceSelection(); this exercises the same
    // buffer insertion path while the session is live.
    viewport.setCaretOffset(viewport.snippetSlotStart(0), false);
    viewport.replaceSelection("AB", true);
    CHECK(viewport.snippetSessionActive());
    CHECK(viewport.document()->buffer().text().find("main(ABarg)") != std::string::npos);
    CHECK(viewport.snippetSlotStart(0) == 5);
    CHECK(viewport.snippetSlotEnd(0) == 10);
    CHECK(viewport.snippetFinalCaret() == 11);

    std::error_code ec;
    std::filesystem::remove(file, ec);
}

// ===========================================================================
// T3.1 / EDIT-R11-01 / BR-100 / RAC-90: a snippet whose placeholders have no
// default text inserts only its plain text, so every slot is the legal empty
// range [pos, pos). The v1.4.1 Tab handler treated "no slot with width" as a
// stale session and ended it on the very first Tab, so $2/$0 were unreachable
// for `foo($1, $2)$0`.
// ===========================================================================
TEST_CASE("Empty placeholders in foo($1, $2)$0 advance on every Tab",
          "[ui][snippet][r11]") {
    const std::filesystem::path file = MakeFixture("npide-snippet-empty-r11.cpp", "\n");
    auto document = LoadDocument(file);
    EditorViewport viewport;
    viewport.initialize(EditorViewportContext{});
    viewport.setDocument(document, nullptr);
    viewport.setCaretOffset(0, false);

    viewport.insertCompletion("foo($1, $2)$0");
    REQUIRE(viewport.snippetSessionActive());
    REQUIRE(viewport.document()->buffer().text().find("foo(, )") != std::string::npos);
    REQUIRE(viewport.snippetSlotCount() == 2);
    // Both placeholders are legal but empty [pos, pos) ranges.
    CHECK(viewport.snippetSlotStart(0) == 4);
    CHECK(viewport.snippetSlotEnd(0) == 4);
    CHECK(viewport.snippetSlotStart(1) == 6);
    CHECK(viewport.snippetSlotEnd(1) == 6);
    CHECK(viewport.snippetFinalCaret() == 7);
    CHECK(viewport.caretOffset() == 4);       // $1 is focused first
    CHECK(viewport.selectedText().empty());

    // Tab #1 must reach the second empty placeholder instead of ending the
    // session (the reported "first Tab aborts" defect).
    CHECK(viewport.handleKeyDown(kVkTab, 0));
    CHECK(viewport.snippetSessionActive());
    CHECK(viewport.snippetNextSlot() == 2);
    CHECK(viewport.caretOffset() == 6);

    // Typing into the empty slot keeps the session alive and makes it live.
    CHECK(viewport.handleChar(L'x'));
    CHECK(viewport.snippetSessionActive());
    CHECK(viewport.document()->buffer().text().find("foo(, x)") != std::string::npos);
    CHECK(viewport.snippetSlotStart(1) == 6);
    CHECK(viewport.snippetSlotEnd(1) == 7);
    CHECK(viewport.snippetFinalCaret() == 8);

    // Tab #2 -> $0: the session ends exactly at the final caret.
    CHECK(viewport.handleKeyDown(kVkTab, 0));
    CHECK_FALSE(viewport.snippetSessionActive());
    CHECK(viewport.caretOffset() == 8);

    std::error_code ec;
    std::filesystem::remove(file, ec);
}

// The stale-session guard still closes a snippet whose whole insertion was
// undone (all slots collapsed AND the inserted block is gone), so undoing does
// not leave a ghost session that hijacks the following Tab.
TEST_CASE("Undoing foo($1, $2)$0 closes the session before the next Tab",
          "[ui][snippet][r11][undo]") {
    const std::filesystem::path file = MakeFixture("npide-snippet-empty-undo-r11.cpp", "\n");
    auto document = LoadDocument(file);
    EditorViewport viewport;
    viewport.initialize(EditorViewportContext{});
    viewport.setDocument(document, nullptr);
    viewport.setCaretOffset(0, false);

    viewport.insertCompletion("foo($1, $2)$0");
    REQUIRE(viewport.snippetSessionActive());
    // The next Tab reaches $2 (empty placeholder) - the session survives.
    CHECK(viewport.handleKeyDown(kVkTab, 0));
    CHECK(viewport.snippetSessionActive());
    // Undo the whole insertion: every slot collapses and the inserted block is
    // gone, so the session must close instead of jumping into a ghost slot.
    viewport.undo();
    CHECK_FALSE(viewport.snippetSessionActive());
    CHECK(viewport.document()->buffer().text().find("foo(, )") == std::string::npos);

    std::error_code ec;
    std::filesystem::remove(file, ec);
}
