// SPDX-License-Identifier: MIT
// v1.3.0 T2.1 (HL-R8-01 / BR-60 / RAC-55): head-less EditorViewport code-fold
// model regression.
//
// The direct-2D paint path needs a render target, so these cases drive exactly the
// UI model that paint() consumes:
//   * the foldable regions the host receives from
//     DocumentAnalyzer::AnalysisResult::folds (constructed synthetically here,
//     because the grammar-side fold generation is owned by the intel-lex work
//     package; the viewport only consumes the public FoldRegion struct);
//   * display <-> document line mapping that skips collapsed bodies;
//   * arrow-click state toggling (toggleFold is the state machine behind it);
//   * caret up/down/page stepping across hidden bodies;
//   * line-number drift compensation while the buffer is edited above, inside
//     and around a collapsed region;
//   * caret re-anchoring when it ends up inside a hidden body.
#include <windows.h>

#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <system_error>
#include <vector>

#include "catch_amalgamated.hpp"
#include "core/Types.hpp"
#include "editor/TextDocument.hpp"
#include "intelligence/Types.hpp"
#include "ui/EditorViewport.hpp"

namespace {

using npide::FoldRegion;
using npide::Position;
using npide::Size;
using npide::TextDocument;
using npide::ui::EditorViewport;
using npide::ui::EditorViewportContext;
using npide::ui::RectF;

constexpr WPARAM kVkUp = 0x26;
constexpr WPARAM kVkDown = 0x28;
constexpr WPARAM kVkNext = 0x22;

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

std::shared_ptr<TextDocument> MakeDocument(const std::string& name, const std::string& text) {
    return LoadDocument(MakeFixture(name, text));
}

Size OffsetOfLine(TextDocument& document, Size line) {
    return document.buffer().offsetAt(Position{line, 0});
}

}  // namespace

TEST_CASE("Fold layout hides collapsed bodies and maps display rows",
          "[ui][fold][v130]") {
    const std::filesystem::path file = MakeFixture("npide-fold-map.cpp",
                                                   "L0\nL1\nL2\nL3\nL4\nL5");
    auto document = LoadDocument(file);
    REQUIRE(document->lineCount() == 6);
    EditorViewport viewport;
    viewport.initialize(EditorViewportContext{});
    viewport.setDocument(document, nullptr);

    // Constructed AnalysisResult::folds equivalent (two foldable blocks).
    viewport.setFoldRegions(std::vector<FoldRegion>{{1, 3}, {4, 5}});
    CHECK(viewport.foldRegions().size() == 2);
    CHECK(viewport.hasFoldableRegion(1));
    CHECK(viewport.hasFoldableRegion(4));
    CHECK_FALSE(viewport.hasFoldableRegion(2));
    CHECK_FALSE(viewport.isFoldStartFolded(1));
    CHECK(viewport.foldedHiddenLineCount() == 0);
    CHECK(viewport.totalDisplayLineCount() == 6);
    CHECK(viewport.displayLineForDocLine(3) == 3);
    CHECK(viewport.docLineForDisplayLine(3) == 3);

    // Collapse block 1..3 (body lines 2 and 3 disappear).
    CHECK(viewport.toggleFold(1));
    CHECK(viewport.isFoldStartFolded(1));
    CHECK(viewport.foldHiddenLineCount(1) == 2);
    CHECK(viewport.foldedHiddenLineCount() == 2);
    CHECK(viewport.lineHiddenByFold(2));
    CHECK(viewport.lineHiddenByFold(3));
    CHECK_FALSE(viewport.lineHiddenByFold(1));
    CHECK_FALSE(viewport.lineHiddenByFold(4));
    CHECK(viewport.displayLineForDocLine(2) == static_cast<Size>(-1));
    CHECK(viewport.displayLineForDocLine(4) == 2);
    CHECK(viewport.docLineForDisplayLine(2) == 4);
    CHECK(viewport.totalDisplayLineCount() == 4);

    // Collapse the second block too: only L0, L1 and L4 remain.
    CHECK(viewport.toggleFold(4));
    CHECK(viewport.foldedHiddenLineCount() == 3);
    CHECK(viewport.totalDisplayLineCount() == 3);
    CHECK(viewport.docLineForDisplayLine(0) == 0);
    CHECK(viewport.docLineForDisplayLine(1) == 1);
    CHECK(viewport.docLineForDisplayLine(2) == 4);

    // Toggling an unknown line is a no-op; expanding restores the full layout.
    CHECK_FALSE(viewport.toggleFold(3));
    viewport.unfoldAll();
    CHECK(viewport.foldedStartCount() == 0);
    CHECK(viewport.foldedHiddenLineCount() == 0);
    CHECK(viewport.totalDisplayLineCount() == 6);

    std::error_code ec;
    std::filesystem::remove(file, ec);
}

TEST_CASE("Collapsed regions refresh their end line from new analysis output",
          "[ui][fold][v130]") {
    const std::filesystem::path file =
        MakeFixture("npide-fold-refresh.cpp", "L0\nL1\nL2\nL3\nL4\nL5");
    auto document = LoadDocument(file);
    EditorViewport viewport;
    viewport.initialize(EditorViewportContext{});
    viewport.setDocument(document, nullptr);

    viewport.setFoldRegions(std::vector<FoldRegion>{{1, 3}});
    REQUIRE(viewport.toggleFold(1));
    CHECK(viewport.foldHiddenLineCount(1) == 2);

    // The next analysis pass reports a larger block for the same start line.
    viewport.setFoldRegions(std::vector<FoldRegion>{{1, 4}});
    CHECK(viewport.isFoldStartFolded(1));
    CHECK(viewport.foldHiddenLineCount(1) == 3);
    CHECK(viewport.foldedHiddenLineCount() == 3);
    CHECK(viewport.totalDisplayLineCount() == 3);

    std::error_code ec;
    std::filesystem::remove(file, ec);
}

TEST_CASE("Caret stepping skips lines hidden by a collapsed region",
          "[ui][fold][caret][v130]") {
    const std::filesystem::path file =
        MakeFixture("npide-fold-caret.cpp", "L0\nL1\nL2\nL3\nL4\nL5");
    auto document = LoadDocument(file);
    EditorViewport viewport;
    viewport.initialize(EditorViewportContext{});
    viewport.setDocument(document, nullptr);
    viewport.setBounds(RectF::FromXYWH(0.0f, 0.0f, 800.0f, 100.0f));

    viewport.setFoldRegions(std::vector<FoldRegion>{{1, 3}});
    REQUIRE(viewport.toggleFold(1));

    viewport.setCaretOffset(OffsetOfLine(*document, 4), false);
    REQUIRE(viewport.caret().position.line == 4);

    // Up from L4 must land on the fold header L1 (L2/L3 are hidden).
    CHECK(viewport.handleKeyDown(kVkUp, 0));
    CHECK(viewport.caret().position.line == 1);
    // Down from the header must jump over the whole hidden body to L4.
    CHECK(viewport.handleKeyDown(kVkDown, 0));
    CHECK(viewport.caret().position.line == 4);
    // PageDown from the header also skips the folded body.
    viewport.setCaretOffset(OffsetOfLine(*document, 1), false);
    CHECK(viewport.handleKeyDown(kVkNext, 0));
    CHECK(viewport.caret().position.line == 5);

    std::error_code ec;
    std::filesystem::remove(file, ec);
}

TEST_CASE("Collapsed regions survive line insertions and deletions (drift)",
          "[ui][fold][drift][v130]") {
    const std::filesystem::path file = MakeFixture(
        "npide-fold-drift.cpp", "L0\nL1\nL2\nL3\nL4\nL5\nL6\nL7");
    auto document = LoadDocument(file);
    REQUIRE(document->lineCount() == 8);
    EditorViewport viewport;
    viewport.initialize(EditorViewportContext{});
    viewport.setDocument(document, nullptr);

    viewport.setFoldRegions(std::vector<FoldRegion>{{2, 5}});
    REQUIRE(viewport.toggleFold(2));
    REQUIRE(viewport.foldHiddenLineCount(2) == 3);

    // 1) Insert a whole line above the region: start/end shift down by one.
    document->insertText(0, "NEW\n", false);
    REQUIRE(document->lineCount() == 9);
    CHECK(viewport.isFoldStartFolded(3));
    CHECK_FALSE(viewport.isFoldStartFolded(2));
    CHECK(viewport.foldHiddenLineCount(3) == 3);
    CHECK(viewport.foldedHiddenLineCount() == 3);
    CHECK(viewport.totalDisplayLineCount() == 6);

    // 2) Insert a line inside the hidden body: the body grows, start pinned.
    document->insertText(OffsetOfLine(*document, 4), "X\n", false);
    REQUIRE(document->lineCount() == 10);
    CHECK(viewport.isFoldStartFolded(3));
    CHECK(viewport.foldHiddenLineCount(3) == 4);
    CHECK(viewport.foldedHiddenLineCount() == 4);

    // 3) Delete the line above the region again: start/end shift back up.
    document->eraseRange(0, 4, false);
    REQUIRE(document->lineCount() == 9);
    CHECK(viewport.isFoldStartFolded(2));
    CHECK(viewport.foldHiddenLineCount(2) == 4);
    CHECK(viewport.foldedHiddenLineCount() == 4);
    CHECK(viewport.totalDisplayLineCount() == 5);

    // 4) Deleting the fold header line keeps the collapsed region anchored to the
    //    document line space (start/end shift by the removed line)...
    const Size headerStart = OffsetOfLine(*document, 2);
    document->eraseRange(headerStart,
                         document->buffer().lineRawEnd(2) - headerStart + 1, false);
    REQUIRE(document->lineCount() == 8);
    CHECK(viewport.isFoldStartFolded(2));
    CHECK(viewport.foldHiddenLineCount(2) == 3);
    CHECK(viewport.foldedHiddenLineCount() == 3);

    // ...and the next analysis pass that no longer reports a fold at that start
    // line drops the stale collapsed state instead of hiding unrelated code.
    viewport.setFoldRegions(std::vector<FoldRegion>{{4, 6}});
    CHECK_FALSE(viewport.isFoldStartFolded(2));
    CHECK(viewport.foldedHiddenLineCount() == 0);
    CHECK(viewport.totalDisplayLineCount() == 8);

    std::error_code ec;
    std::filesystem::remove(file, ec);
}

TEST_CASE("Caret inside a hidden body is re-anchored to the fold header",
          "[ui][fold][caret][v130]") {
    const std::filesystem::path file =
        MakeFixture("npide-fold-sanitize.cpp", "L0\nL1\nL2\nL3\nL4\nL5");
    auto document = LoadDocument(file);
    EditorViewport viewport;
    viewport.initialize(EditorViewportContext{});
    viewport.setDocument(document, nullptr);

    viewport.setFoldRegions(std::vector<FoldRegion>{{1, 4}});
    REQUIRE(viewport.toggleFold(1));

    // Placing the caret on a hidden line snaps it to the end of the header line.
    viewport.setCaretOffset(OffsetOfLine(*document, 3), false);
    CHECK(viewport.caret().position.line == 1);
    CHECK(viewport.caret().position.column == 2);  // "L1"

    std::error_code ec;
    std::filesystem::remove(file, ec);
}
