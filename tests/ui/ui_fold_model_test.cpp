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

#include <algorithm>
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
constexpr WPARAM kVkRight = 0x27;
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

// ---------------------------------------------------------------------------
// v1.4.0 T0.1 (CORE-R9-01 / BR-70 / RAC-61): the v1.3.0 render/layout loops
// started from visibleFirstLine(), which already returned a *document* line, and
// then fed `first + i` back into logicalLineForVisual() as a *visual* row. With a
// collapsed block that double mapping clamps every row onto the last display row
// (or trips `top > bounds_.bottom`), so the viewport paints a single line — the
// reported white screen. paint() itself needs a Direct2D target, so these cases
// drive the exact mapping contract every paint loop now uses:
// `visual = visibleFirstVisualLine() + i; doc = docLineForDisplayLine(visual)`.
// ---------------------------------------------------------------------------

namespace {

std::shared_ptr<TextDocument> MakeNumberedDocument(const std::string& name, Size lines) {
    // No trailing EOL: the document then has exactly `lines` lines (a trailing
    // newline would add an empty 241st line and break the fold arithmetic below).
    std::string text;
    text.reserve(lines * 6);
    for (Size i = 0; i < lines; ++i) {
        if (i != 0) text += '\n';
        text += "L" + std::to_string(i);
    }
    return MakeDocument(name, text);
}

}  // namespace

TEST_CASE("Scrolled viewport maps visual rows to document lines exactly once",
          "[ui][fold][scroll][v140]") {
    auto document = MakeNumberedDocument("npide-fold-scroll.cpp", 240);
    REQUIRE(document->lineCount() == 240);
    EditorViewport viewport;
    viewport.initialize(EditorViewportContext{});
    viewport.setDocument(document, nullptr);
    viewport.setBounds(RectF::FromXYWH(0.0f, 0.0f, 800.0f, 400.0f));

    viewport.setFoldRegions(std::vector<FoldRegion>{{10, 40}, {60, 90}, {120, 150}, {180, 210}});
    REQUIRE(viewport.toggleFold(10));
    REQUIRE(viewport.toggleFold(60));
    REQUIRE(viewport.toggleFold(120));
    REQUIRE(viewport.toggleFold(180));
    CHECK(viewport.foldedHiddenLineCount() == 120);
    CHECK(viewport.totalDisplayLineCount() == 120);  // 240 - 4 * 30 hidden

    // Scroll to the very bottom: the row space is now half the document size, so a
    // double-mapped "first + i" row index lands far inside the collapsed layout.
    viewport.setScrollY(1.0e6f);
    const Size totalDisplay = viewport.totalDisplayLineCount();
    REQUIRE(viewport.visibleFirstVisualLine() == 100);
    CHECK(viewport.visibleFirstDocLine() == 220);
    CHECK(viewport.visibleFirstLine() == viewport.visibleFirstDocLine());  // compat alias

    // Walk the viewport rows exactly like paint()/drawGutter()/... do now.
    std::vector<Size> rows;
    for (Size i = 0; i < static_cast<Size>(viewport.visibleLineCount()) + 2; ++i) {
        const Size visual = static_cast<Size>(viewport.visibleFirstVisualLine()) + i;
        if (visual >= totalDisplay) break;
        const Size doc = viewport.docLineForDisplayLine(visual);
        REQUIRE(doc < document->lineCount());
        CHECK_FALSE(viewport.lineHiddenByFold(doc));
        if (!rows.empty()) CHECK(doc > rows.back());
        rows.push_back(doc);
    }
    REQUIRE(rows.size() == 20);  // display rows 100..119
    CHECK(rows.front() == 220);
    CHECK(rows.back() == 239);

    // The v1.3.0 double mapping (`docLineForDisplayLine(visibleFirstDocLine() + i)`)
    // collapses every visible row onto the last display line: one line painted,
    // the rest of the viewport blank.
    std::vector<Size> legacyRows;
    for (Size i = 0; i < rows.size(); ++i) {
        legacyRows.push_back(viewport.docLineForDisplayLine(
            static_cast<Size>(viewport.visibleFirstDocLine()) + i));
    }
    const Size legacyUnique =
        static_cast<Size>(std::unique(legacyRows.begin(), legacyRows.end()) - legacyRows.begin());
    CHECK(legacyUnique == 1);
    CHECK(legacyUnique < rows.size());

    // Every scroll position keeps the two queries consistent and in range.
    for (float y = 0.0f; y <= 2100.0f; y += 140.0f) {
        viewport.setScrollY(y);
        const int visual = viewport.visibleFirstVisualLine();
        CHECK(visual >= 0);
        CHECK(static_cast<Size>(visual) < totalDisplay);
        CHECK(viewport.visibleFirstDocLine() ==
              static_cast<int>(viewport.docLineForDisplayLine(static_cast<Size>(visual))));
        CHECK_FALSE(viewport.lineHiddenByFold(
            static_cast<Size>(viewport.visibleFirstDocLine())));
    }

    std::error_code ec;
    std::filesystem::remove(document->path(), ec);
}

TEST_CASE("Right arrow crosses every folded body instead of dead-locking",
          "[ui][fold][caret][right][v140]") {
    auto document = MakeNumberedDocument("npide-fold-right.cpp", 10);
    REQUIRE(document->lineCount() == 10);
    EditorViewport viewport;
    viewport.initialize(EditorViewportContext{});
    viewport.setDocument(document, nullptr);
    viewport.setBounds(RectF::FromXYWH(0.0f, 0.0f, 800.0f, 400.0f));
    viewport.setFoldRegions(std::vector<FoldRegion>{{1, 3}, {5, 7}});
    REQUIRE(viewport.toggleFold(1));
    REQUIRE(viewport.toggleFold(5));

    // Caret at the end of fold header line 1: right must land on line 4 col 0
    // (lines 2/3 are hidden) instead of being snapped back by sanitizeCaret...
    viewport.setCaretOffset(OffsetOfLine(*document, 1) + 2, false);
    REQUIRE(viewport.caret().position.line == 1);
    CHECK(viewport.handleKeyDown(kVkRight, 0));
    CHECK(viewport.caret().position.line == 4);
    CHECK(viewport.caret().position.column == 0);
    // Keep going right within the visible line, then cross the second fold.
    CHECK(viewport.handleKeyDown(kVkRight, 0));
    CHECK(viewport.caret().position.line == 4);
    CHECK(viewport.caret().position.column == 1);
    CHECK(viewport.handleKeyDown(kVkRight, 0));
    CHECK(viewport.caret().position.column == 2);
    CHECK(viewport.handleKeyDown(kVkRight, 0));
    CHECK(viewport.caret().position.line == 5);  // fold header stays visible
    CHECK(viewport.caret().position.column == 0);
    viewport.setCaretOffset(OffsetOfLine(*document, 5) + 2, false);
    CHECK(viewport.handleKeyDown(kVkRight, 0));
    CHECK(viewport.caret().position.line == 8);
    CHECK(viewport.caret().position.column == 0);

    std::error_code ec;
    std::filesystem::remove(document->path(), ec);
}

TEST_CASE("Right arrow at a fold that reaches the last line does not move",
          "[ui][fold][caret][right][v140]") {
    auto document = MakeNumberedDocument("npide-fold-right-end.cpp", 6);
    EditorViewport viewport;
    viewport.initialize(EditorViewportContext{});
    viewport.setDocument(document, nullptr);
    viewport.setBounds(RectF::FromXYWH(0.0f, 0.0f, 800.0f, 400.0f));
    viewport.setFoldRegions(std::vector<FoldRegion>{{3, 5}});
    REQUIRE(viewport.toggleFold(3));

    viewport.setCaretOffset(OffsetOfLine(*document, 3) + 2, false);
    CHECK(viewport.handleKeyDown(kVkRight, 0));
    CHECK(viewport.caret().position.line == 3);
    CHECK(viewport.caret().position.column == 2);

    std::error_code ec;
    std::filesystem::remove(document->path(), ec);
}

TEST_CASE("Replacing one line with three keeps downstream folds aligned",
          "[ui][fold][drift][replace][v140]") {
    auto document = MakeNumberedDocument("npide-fold-replace.cpp", 12);
    REQUIRE(document->lineCount() == 12);
    EditorViewport viewport;
    viewport.initialize(EditorViewportContext{});
    viewport.setDocument(document, nullptr);
    viewport.setFoldRegions(std::vector<FoldRegion>{{6, 9}});
    REQUIRE(viewport.toggleFold(6));
    REQUIRE(viewport.foldHiddenLineCount(6) == 3);

    // Replace line 1 (one line + its EOL) with three lines: +2 net lines.
    const Size start = document->buffer().lineStart(1);
    const Size rawEnd = document->buffer().lineRawEnd(1);
    document->replaceRange(start, rawEnd - start + 1, "A\nB\nC\n");
    REQUIRE(document->lineCount() == 14);

    // v1.3.0 branched on `removedLines > 0` first and forgot +insertedLines, so
    // this fold used to drift up to [5, 8]; the net delta moves it to [8, 11].
    CHECK_FALSE(viewport.isFoldStartFolded(5));
    CHECK(viewport.isFoldStartFolded(8));
    CHECK(viewport.foldHiddenLineCount(8) == 3);
    CHECK(viewport.foldedHiddenLineCount() == 3);
    CHECK(viewport.totalDisplayLineCount() == 11);  // 14 - 3 hidden
    CHECK(viewport.displayLineForDocLine(8) == 8);  // header row is still visible

    std::error_code ec;
    std::filesystem::remove(document->path(), ec);
}

// ---------------------------------------------------------------------------
// v1.4.1 T4.1 (UI-R10-01 / BR-90 / RAC-81): TextDocument::undo()/redo() used to
// emit an opaque DocumentChange{0,0,0,...,undoRedo=true}. compensateFoldsForChange()
// then treated the restore as "an edit starting on line 0" and shifted *every*
// collapsed region by the net line delta, so folds above the restored edit drifted
// away (and folds inside it were destroyed). The document now reports the exact
// restored byte/line range; these cases pin the fold-anchoring contract:
//   five collapsed regions -> 4 edits above / inside / below them -> every
//   undo/redo step for 200+ operations must keep the same folds visible.
// ---------------------------------------------------------------------------
TEST_CASE("Undo and redo keep five collapsed folds anchored", "[ui][fold][undo][v141]") {
    auto document = MakeNumberedDocument("npide-fold-undo.cpp", 40);
    REQUIRE(document->lineCount() == 40);
    EditorViewport viewport;
    viewport.initialize(EditorViewportContext{});
    viewport.setDocument(document, nullptr);
    viewport.setFoldRegions(std::vector<FoldRegion>{{3, 6}, {10, 13}, {17, 20}, {24, 27}, {31, 34}});
    for (const Size start : {3, 10, 17, 24, 31}) REQUIRE(viewport.toggleFold(start));
    REQUIRE(viewport.foldedStartCount() == 5);
    REQUIRE(viewport.foldedHiddenLineCount() == 15);

    // 1) Two lines inserted above every fold: all five shift down by two.
    document->insertText(document->buffer().lineStart(0), "TOP-A\nTOP-B\n", false);
    REQUIRE(document->lineCount() == 42);
    for (const Size start : {5, 12, 19, 26, 33}) CHECK(viewport.isFoldStartFolded(start));
    CHECK(viewport.foldedHiddenLineCount() == 15);

    // 2) Two lines inserted inside the second fold body (line 14): only that body
    //    grows (+2) while the folds below shift down by two.
    document->insertText(document->buffer().lineStart(14), "IN-A\nIN-B\n", false);
    REQUIRE(document->lineCount() == 44);
    CHECK(viewport.isFoldStartFolded(12));
    CHECK(viewport.foldHiddenLineCount(12) == 5);
    CHECK(viewport.isFoldStartFolded(21));
    CHECK(viewport.foldedHiddenLineCount() == 17);

    // 3) Replace one line inside the fourth fold with two lines (+1 line).
    const Size replaceLine = 29;
    const Size replaceStart = document->buffer().lineStart(replaceLine);
    document->replaceRange(replaceStart,
                           document->buffer().lineRawEnd(replaceLine) - replaceStart,
                           "R-A\nR-B\n");
    REQUIRE(document->lineCount() == 45);
    CHECK(viewport.isFoldStartFolded(28));
    CHECK(viewport.foldHiddenLineCount(28) == 4);

    // 4) One line appended below every fold: no fold moves.
    document->insertText(document->length(), "TAIL\n", false);
    REQUIRE(document->lineCount() == 46);

    struct ExpectedFold {
        Size start;
        Size hidden;
    };
    const auto checkState = [&](const std::vector<ExpectedFold>& expected, Size expectedHidden) {
        REQUIRE(viewport.foldedStartCount() == expected.size());
        for (const ExpectedFold& fold : expected) {
            CHECK(viewport.isFoldStartFolded(fold.start));
            CHECK(viewport.foldHiddenLineCount(fold.start) == fold.hidden);
        }
        CHECK(viewport.foldedHiddenLineCount() == expectedHidden);
    };

    const std::vector<ExpectedFold> editedState{{5, 3}, {12, 5}, {21, 3}, {28, 4}, {36, 3}};
    checkState(editedState, 18);
    CHECK(document->lineCount() == 46);
    CHECK(viewport.totalDisplayLineCount() == 28);

    // Undo step 4 (tail line): folds above it must stay exactly where they are.
    viewport.undo();
    checkState(editedState, 18);
    CHECK(document->lineCount() == 45);
    // Undo step 3 (line replaced by two): the fold around it shrinks, folds below
    // shift up by one, folds above stay put.
    viewport.undo();
    checkState({{5, 3}, {12, 5}, {21, 3}, {28, 3}, {35, 3}}, 17);
    CHECK(document->lineCount() == 44);
    // Undo step 2 (body insertion): the second fold body shrinks back, everything
    // below shifts up by two.
    viewport.undo();
    checkState({{5, 3}, {12, 3}, {19, 3}, {26, 3}, {33, 3}}, 15);
    CHECK(document->lineCount() == 42);
    // Undo step 1 (top insertion): all five folds return to the original lines.
    viewport.undo();
    checkState({{3, 3}, {10, 3}, {17, 3}, {24, 3}, {31, 3}}, 15);
    CHECK(document->lineCount() == 40);

    // Redo everything back to the edited state.
    for (int i = 0; i < 4; ++i) viewport.redo();
    checkState(editedState, 18);
    CHECK(document->lineCount() == 46);

    // 200+ undo/redo operations: every step must round-trip the same folds (the
    // old opaque {0,0,0} change shifted all of them by the line delta each time).
    for (int cycle = 0; cycle < 60; ++cycle) {
        viewport.undo();
        checkState(editedState, 18);
        // Walk the whole edit stack down and back up every cycle.
        for (int step = 0; step < 3; ++step) {
            viewport.undo();
            CHECK(viewport.foldedStartCount() == 5);
            CHECK(viewport.foldedHiddenLineCount() > 0);
            CHECK(viewport.foldedHiddenLineCount() <= document->lineCount());
        }
        for (int step = 0; step < 4; ++step) viewport.redo();
        checkState(editedState, 18);
    }
    for (int step = 0; step < 4; ++step) viewport.undo();
    checkState({{3, 3}, {10, 3}, {17, 3}, {24, 3}, {31, 3}}, 15);
    viewport.undo();  // undo history exhausted: folds stay put
    checkState({{3, 3}, {10, 3}, {17, 3}, {24, 3}, {31, 3}}, 15);
    CHECK(document->lineCount() == 40);

    std::error_code ec;
    std::filesystem::remove(document->path(), ec);
}

TEST_CASE("Fresh analysis without foldable regions drops stale collapsed folds",
          "[ui][fold][analysis][v140]") {
    auto document = MakeNumberedDocument("npide-fold-stale.cpp", 6);
    EditorViewport viewport;
    viewport.initialize(EditorViewportContext{});
    viewport.setDocument(document, nullptr);
    viewport.setFoldRegions(std::vector<FoldRegion>{{1, 3}});
    REQUIRE(viewport.toggleFold(1));
    REQUIRE(viewport.foldedHiddenLineCount() == 2);
    REQUIRE(viewport.totalDisplayLineCount() == 4);

    // syncFoldRegionsFromAnalysis() forwards the new (empty) analysis through
    // setFoldRegions(); the v1.3.0 early return here kept the stale body hidden.
    viewport.setFoldRegions({});
    CHECK(viewport.foldRegions().empty());
    CHECK_FALSE(viewport.isFoldStartFolded(1));
    CHECK(viewport.foldedHiddenLineCount() == 0);
    CHECK(viewport.totalDisplayLineCount() == 6);
    CHECK(viewport.docLineForDisplayLine(1) == 1);

    std::error_code ec;
    std::filesystem::remove(document->path(), ec);
}

// ===========================================================================
// T3.1 / EDIT-R11-01 / BR-100 / RAC-90: undo/redo of a pure insertion.
//
// The v1.4.1 exact-restore remap treated the first restored line as an "erased"
// line even when `removedLength == 0` (pure insertion). A fold anchored on the
// fold-header line therefore collapsed onto the newly inserted line when the
// insertion was redone: "insert two lines at column 0 of the folded header"
// left the fold one/two lines too high (the folded body no longer started on
// the moved header). The fix shifts every old line >= editLine by the full line
// delta for a column-0 pure insertion (and keeps mid-line insertions pinned).
// ===========================================================================
TEST_CASE("Redo of a column-0 pure insertion keeps a fold on the moved header",
          "[ui][fold][undo][r11]") {
    auto document = MakeNumberedDocument("npide-fold-pure-insert-r11.cpp", 40);
    REQUIRE(document->lineCount() == 40);
    EditorViewport viewport;
    viewport.initialize(EditorViewportContext{});
    viewport.setDocument(document, nullptr);
    viewport.setFoldRegions(std::vector<FoldRegion>{{5, 8}, {15, 18}, {25, 28}});
    for (const Size start : {5, 15, 25}) REQUIRE(viewport.toggleFold(start));
    REQUIRE(viewport.foldedStartCount() == 3);

    // Two lines inserted at column 0 of the folded header line 5: the header's
    // content moves down two lines, so the fold start moves to 7.
    const Size insertAt = document->buffer().lineStart(5);
    document->insertText(insertAt, "A\nB\n", false);
    REQUIRE(document->lineCount() == 42);
    CHECK(viewport.isFoldStartFolded(7));
    CHECK(viewport.foldHiddenLineCount(7) == 3);
    CHECK_FALSE(viewport.isFoldStartFolded(5));
    CHECK(viewport.isFoldStartFolded(17));
    CHECK(viewport.isFoldStartFolded(27));

    // Undo removes the pure insertion: every fold returns to its old line.
    viewport.undo();
    REQUIRE(document->lineCount() == 40);
    CHECK(viewport.isFoldStartFolded(5));
    CHECK_FALSE(viewport.isFoldStartFolded(7));
    CHECK(viewport.isFoldStartFolded(15));
    CHECK(viewport.isFoldStartFolded(25));

    // Redo restores the pure insertion: the fold MUST follow the moved header
    // (the bug collapsed it onto the newly inserted line 5).
    viewport.redo();
    REQUIRE(document->lineCount() == 42);
    CHECK(viewport.isFoldStartFolded(7));
    CHECK(viewport.foldHiddenLineCount(7) == 3);
    CHECK_FALSE(viewport.isFoldStartFolded(5));
    CHECK(viewport.isFoldStartFolded(17));
    CHECK(viewport.isFoldStartFolded(27));

    // A mid-line pure insertion does not split the header line: the fold header
    // keeps its document line and only the body grows.
    const Size midInsertAt = document->buffer().lineStart(17) + 1;
    document->insertText(midInsertAt, "X\nY", false);
    REQUIRE(document->lineCount() == 43);
    CHECK(viewport.isFoldStartFolded(17));
    CHECK(viewport.foldHiddenLineCount(17) == 4);
    viewport.undo();
    CHECK(viewport.isFoldStartFolded(17));
    CHECK(viewport.foldHiddenLineCount(17) == 3);
    viewport.redo();
    CHECK(viewport.isFoldStartFolded(17));
    CHECK(viewport.foldHiddenLineCount(17) == 4);
    CHECK(viewport.isFoldStartFolded(28));  // fold below shifted by one more line

    // A column-0 pure insertion at the very top of the document shifts every
    // fold, including one anchored on document line 0.
    viewport.undo();  // undo the mid-line insertion -> folds back at 7/17/27
    document->insertText(0, "TOP\n", false);
    REQUIRE(document->lineCount() == 43);
    CHECK(viewport.isFoldStartFolded(8));
    viewport.undo();
    CHECK(viewport.isFoldStartFolded(7));
    viewport.redo();
    CHECK(viewport.isFoldStartFolded(8));

    std::error_code ec;
    std::filesystem::remove(document->path(), ec);
}
