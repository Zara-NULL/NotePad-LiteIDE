// SPDX-License-Identifier: MIT
// v1.2.0 A2 (ui-xref) editor-viewport reference-perception regression
// (XREF-R7-01 / RAC-44, XREF-R7-05 / RAC-48):
//   * same-symbol read/write highlight data (T2.1 (1));
//   * dual-source hover card / signature card / Alt+F12 peek overlay state
//     (T2.1 (2), T2.2 (1)(2));
//   * inline CodeLens entries (T2.2 (2));
//   * semantic-token overlay spans (T0.4);
//   * ${1:arg} multi-tabstop snippet insertion + Tab / Esc navigation (T2.5).
//
// The viewport is exercised head-less: no D2D target is created, only the
// pure state machine that paint() consumes. This target links npide_ui on
// purpose (see tests/CMakeLists.txt for npide_test_ui).
#include <windows.h>

#include <cstddef>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <system_error>
#include <vector>

#include "catch_amalgamated.hpp"
#include "core/Encoding.hpp"
#include "core/LanguageId.hpp"
#include "editor/TextDocument.hpp"
#include "ui/EditorViewport.hpp"

namespace {

using npide::Size;
using npide::TextDocument;
using npide::ui::CodeLensEntry;
using npide::ui::EditorViewport;
using npide::ui::EditorViewportContext;
using npide::ui::PeekPreview;
using npide::ui::SignatureCard;
using npide::ui::SymbolHoverCard;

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

struct LoadedEditor {
    std::shared_ptr<TextDocument> document;
    EditorViewport viewport;
};

std::shared_ptr<TextDocument> LoadDocument(const std::filesystem::path& file) {
    std::string error;
    std::shared_ptr<TextDocument> document = TextDocument::load(file, &error);
    REQUIRE(document != nullptr);
    return document;
}

}  // namespace

TEST_CASE("Same-symbol highlight distinguishes read and write occurrences",
          "[ui][xref][highlight][v120]") {
    const std::filesystem::path file = MakeFixture(
        "npide-xref-highlight.cpp",
        "int total = 0;\n"
        "void bump() {\n"
        "    total = total + 1;\n"
        "    int copy = total;\n"
        "}\n");
    EditorViewport viewport;
    viewport.initialize(EditorViewportContext{});
    const std::shared_ptr<TextDocument> document = LoadDocument(file);
    viewport.setDocument(document, nullptr);

    // Caret on `total` of the declaration on line 1 (offset 4).
    viewport.setCaretOffset(4, false);
    CHECK(viewport.wordAtCaret() == "total");
    viewport.refreshSymbolHighlights();
    CHECK(viewport.symbolHighlightWord() == "total");
    // 4 occurrences: declaration write, assignment write, read in `total + 1`,
    // read in `int copy = total`.
    REQUIRE(viewport.symbolHighlightCount() == 4);
    std::size_t writes = 0;
    for (Size i = 0; i < viewport.symbolHighlightCount(); ++i) {
        if (viewport.symbolHighlightIsWrite(i)) ++writes;
    }
    CHECK(writes == 2);

    // Moving the caret off an identifier (end of file) drops the highlights.
    viewport.setCaretOffset(viewport.document()->length(), false);
    viewport.refreshSymbolHighlights();
    CHECK(viewport.symbolHighlightCount() == 0);
    std::error_code ec;
    std::filesystem::remove(file, ec);
}

TEST_CASE("Hover card / signature card / peek overlay state machine",
          "[ui][xref][cards][v120]") {
    EditorViewport viewport;
    viewport.initialize(EditorViewportContext{});
    const std::filesystem::path file = MakeFixture(
        "npide-xref-cards.cpp",
        "int add(int left, int right);\n");
    viewport.setDocument(LoadDocument(file), nullptr);

    SymbolHoverCard card;
    card.visible = true;
    card.title = "int add(int left, int right)";
    card.kind = "add · function";
    card.detail = "demo.h:1";
    card.footer = "3 处引用 · Ctrl+Click 跳转";
    viewport.setSymbolHoverCard(card);
    CHECK(viewport.symbolHoverCardVisible());
    CHECK(viewport.symbolHoverCard().title.find("add") != std::string::npos);

    SignatureCard signature;
    signature.visible = true;
    signature.header = "int add(int left, int right)";
    signature.parameters = {"int left", "int right"};
    signature.activeParameter = 1;
    signature.source = "静态原型";
    viewport.showSignatureCard(signature);
    CHECK(viewport.signatureCardVisible());
    CHECK(viewport.signatureCard().activeParameter == 1);

    PeekPreview peek;
    peek.visible = true;
    peek.title = "demo.h:1";
    peek.lines = {"    1 | int add(int left, int right);"};
    peek.highlightLine = 0;
    viewport.showPeekPreview(peek);
    CHECK(viewport.peekVisible());
    CHECK(viewport.peekPreview().highlightLine == 0);

    // Escape-equivalent host hook closes Peek first, then the others.
    CHECK(viewport.dismissTransientOverlays());
    CHECK_FALSE(viewport.peekVisible());
    CHECK_FALSE(viewport.signatureCardVisible());
    CHECK_FALSE(viewport.symbolHoverCardVisible());
    CHECK_FALSE(viewport.dismissTransientOverlays());

    std::error_code ec;
    std::filesystem::remove(file, ec);
}

TEST_CASE("CodeLens entries and semantic-token overlay are host-driven state",
          "[ui][xref][lens][v120]") {
    EditorViewport viewport;
    viewport.initialize(EditorViewportContext{});
    const std::filesystem::path file = MakeFixture(
        "npide-xref-lens.cpp",
        "int add(int left, int right) { return left + right; }\n");
    viewport.setDocument(LoadDocument(file), nullptr);

    std::vector<CodeLensEntry> lens;
    CodeLensEntry entry;
    entry.line = 0;
    entry.offset = 4;
    entry.text = "7 refs";
    lens.push_back(entry);
    viewport.setCodeLensEntries(std::move(lens));
    REQUIRE(viewport.codeLensEntries().size() == 1);
    CHECK(viewport.codeLensEntries().front().text == "7 refs");

    std::vector<EditorViewport::SemanticOverlaySpan> spans;
    EditorViewport::SemanticOverlaySpan span;
    span.line = 0;
    span.startColumn = 4;
    span.endColumn = 7;
    span.style = 3;  // StyleId::Function
    spans.push_back(span);
    viewport.setSemanticOverlay(std::move(spans));
    CHECK(viewport.semanticOverlaySpanCount() == 1);
    viewport.clearSemanticOverlay();
    CHECK(viewport.semanticOverlaySpanCount() == 0);

    std::error_code ec;
    std::filesystem::remove(file, ec);
}

TEST_CASE("Snippet placeholders insert defaults and Tab advances tabstops",
          "[ui][xref][snippet][v120]") {
    EditorViewport viewport;
    viewport.initialize(EditorViewportContext{});
    const std::filesystem::path file = MakeFixture("npide-xref-snippet.cpp", "\n");
    viewport.setDocument(LoadDocument(file), nullptr);
    viewport.setCaretOffset(0, false);

    // ${1:arg1} / ${2:arg2} defaults are materialised as real text and $0 is the
    // final caret position (previously the raw markers were printed into code).
    viewport.insertCompletion("add(${1:left}, ${2:right})$0");
    const std::string inserted = viewport.document()->buffer().text();
    CHECK(inserted.find("${1:") == std::string::npos);
    CHECK(inserted.find("$0") == std::string::npos);
    CHECK(inserted.find("add(left, right)") != std::string::npos);
    CHECK(viewport.snippetSessionActive());
    // First tabstop `left` is selected.
    CHECK(viewport.selectedText() == "left");
    // Tab -> `right`.
    CHECK(viewport.handleKeyDown(kVkTab, 0));
    CHECK(viewport.selectedText() == "right");
    // Tab past the last tabstop ends the session at the $0 caret.
    CHECK(viewport.handleKeyDown(kVkTab, 0));
    CHECK_FALSE(viewport.snippetSessionActive());
    // Escape on an inactive session is not consumed by the viewport.
    CHECK_FALSE(viewport.handleKeyDown(kVkEscape, 0));

    std::error_code ec;
    std::filesystem::remove(file, ec);
}

TEST_CASE("Plain completion without placeholders keeps the legacy caret rule",
          "[ui][xref][snippet][v120]") {
    EditorViewport viewport;
    viewport.initialize(EditorViewportContext{});
    const std::filesystem::path file = MakeFixture("npide-xref-snippet2.cpp", "\n");
    viewport.setDocument(LoadDocument(file), nullptr);
    viewport.setCaretOffset(0, false);
    viewport.insertCompletion("printf");
    CHECK(viewport.document()->buffer().text().find("printf") != std::string::npos);
    CHECK_FALSE(viewport.snippetSessionActive());

    std::error_code ec;
    std::filesystem::remove(file, ec);
}
