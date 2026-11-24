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
