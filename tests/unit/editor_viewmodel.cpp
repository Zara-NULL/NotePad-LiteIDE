// SPDX-License-Identifier: MIT
// ViewModel unittest (W2.3): scroll geometry on a 12k line document, wrapping
// with CJK double-width estimation, tab expansion, caret visibility and hit
// testing.

#include <windows.h>

#include <string>

#include "catch_amalgamated.hpp"
#include "editor/TextDocument.hpp"
#include "editor/ViewModel.hpp"
#include "editor_test_support.hpp"

using npide::Caret;
using npide::Position;
using npide::TextDocument;
using npide::ViewMetrics;
using npide::ViewModel;
using npide::test::RepeatLines;

namespace {

constexpr float kLineHeight = 18.0f;
constexpr float kCharWidth = 8.0f;
constexpr float kGutter = 60.0f;
constexpr float kPadding = 8.0f;

std::string MakeCjkLine(int count) {
    std::string text;
    text.reserve(static_cast<std::size_t>(count) * 3);
    for (int i = 0; i < count; ++i) {
        text += "\xE6\xB1\x89";  // U+6C49 CJK ideograph (3 bytes, 2 columns)
    }
    return text;
}

}  // namespace

TEST_CASE("ViewModel scroll geometry on a 12000 line document",
          "[editor][viewmodel][geometry]") {
    std::string bigText = RepeatLines(12000, "line content");
    bigText.pop_back();  // no trailing EOL => exactly 12000 logical lines
    const std::shared_ptr<TextDocument> document =
        TextDocument::createUntitled("big.txt", std::move(bigText));
    REQUIRE(document != nullptr);
    REQUIRE(document->lineCount() == 12000);

    ViewModel view;
    view.setDocument(document);
    CHECK(view.document() == document);
    CHECK(view.visualLineCount() == 12000);
    CHECK(view.totalContentHeight() == 12000.0f * kLineHeight);

    view.setViewportSize(1000.0f, 600.0f);
    CHECK(view.viewportWidth() == 1000.0f);
    CHECK(view.viewportHeight() == 600.0f);
    CHECK(view.textAreaWidth() == 1000.0f - kGutter - kPadding);

    // Scrolling by pixels / lines.
    view.setScrollY(0.0f);
    CHECK(view.scrollY() == 0.0f);
    CHECK(view.firstVisibleVisualLine() == 0);
    view.setScrollY(kLineHeight * 100.0f);
    CHECK(view.firstVisibleVisualLine() == 100);
    CHECK(view.visibleVisualLineCount() == 34);  // 600/18 ceil + partial rows
    view.scrollByLines(10.0f);
    CHECK(view.scrollY() == kLineHeight * 110.0f);
    view.scrollByPixels(-kLineHeight * 5.0f);
    CHECK(view.scrollY() == kLineHeight * 105.0f);

    // Clamping at both ends.
    view.setScrollY(-1000.0f);
    CHECK(view.scrollY() == 0.0f);
    view.setScrollY(1.0e9f);
    CHECK(view.scrollY() == view.totalContentHeight() - 600.0f);
    CHECK(view.viewportHeight() == 600.0f);

    // Line geometry.
    view.setScrollY(0.0f);
    CHECK(view.lineTop(100) == kLineHeight * 100.0f);
    CHECK(view.visualLineTop(100) == kLineHeight * 100.0f);
    CHECK(view.visualIndexOf(700, 2) == 700);
    const npide::VisualLine visual = view.visualLineAt(700);
    CHECK(visual.logicalLine == 700);
    CHECK(visual.startColumn == 0);
    CHECK(visual.endColumn == std::string("line content").size());
    CHECK_FALSE(visual.wrapped);

    // scrollToLine + centering.
    view.scrollToLine(500);
    CHECK(view.scrollY() == 500.0f * kLineHeight);
    view.scrollToLine(500, true);
    CHECK(view.scrollY() == 500.0f * kLineHeight - (600.0f - kLineHeight) * 0.5f);

    // Caret visibility keeps the caret inside the viewport.
    Caret caret;
    caret.position = Position{11999, 3};
    caret.anchor = caret.position;
    view.setCaret(caret);
    view.ensureCaretsVisible();
    CHECK(view.scrollY() == view.totalContentHeight() - 600.0f);
    caret.position = Position{0, 0};
    caret.anchor = caret.position;
    view.setCaret(caret);
    view.ensureCaretsVisible();
    CHECK(view.scrollY() == 0.0f);

    // Content width drives the horizontal scrollbar.
    view.setWordWrap(false);
    CHECK(view.maxContentWidth() == 12.0f * kCharWidth);

    // Metrics changes invalidate the geometry.
    ViewMetrics metrics;
    metrics.lineHeight = 20.0f;
    metrics.charWidth = kCharWidth;
    metrics.gutterWidth = kGutter;
    metrics.paddingLeft = kPadding;
    view.setMetrics(metrics);
    CHECK(view.totalContentHeight() == 12000.0f * 20.0f);
}

TEST_CASE("ViewModel wraps long ASCII lines greedily", "[editor][viewmodel][wrap]") {
    const std::string text(100, 'a');
    const std::shared_ptr<TextDocument> document = TextDocument::createUntitled("wrap.txt", text);
    ViewModel view;
    view.setDocument(document);
    view.setViewportSize(400.0f, 600.0f);  // text area = 332 px => 41 columns
    view.setWordWrap(true);
    CHECK(view.wordWrap());
    CHECK(view.textAreaWidth() == 332.0f);

    const std::vector<npide::VisualLine> segments = view.wrapSegments(0);
    REQUIRE(segments.size() == 3);
    CHECK(segments[0].startColumn == 0);
    CHECK(segments[0].endColumn == 41);
    CHECK(segments[0].wrapped);
    CHECK(segments[1].startColumn == 41);
    CHECK(segments[1].endColumn == 82);
    CHECK(segments[2].startColumn == 82);
    CHECK(segments[2].endColumn == 100);
    CHECK_FALSE(segments[2].wrapped);

    CHECK(view.visualLineCount() == 3);
    CHECK(view.visualLineAt(0).endColumn == 41);
    CHECK(view.visualLineAt(1).startColumn == 41);
    CHECK(view.visualLineAt(2).endColumn == 100);
    CHECK(view.visualIndexOf(0, 0) == 0);
    CHECK(view.visualIndexOf(0, 40) == 0);
    CHECK(view.visualIndexOf(0, 41) == 1);
    CHECK(view.visualIndexOf(0, 82) == 2);
    CHECK(view.visualIndexOf(0, 100) == 2);

    // A second (short) logical line adds one visual line after the wrapped one.
    document->insertText(100, "\nbb");
    CHECK(view.visualLineCount() == 4);
    CHECK(view.lineTop(1) == 3.0f * kLineHeight);
    CHECK(view.visualLineAt(3).logicalLine == 1);
    CHECK(view.wrapSegments(1).size() == 1);
}

TEST_CASE("ViewModel estimates CJK characters as double width",
          "[editor][viewmodel][wrap][cjk]") {
    const std::string line = MakeCjkLine(30);
    REQUIRE(line.size() == 90);
    const std::shared_ptr<TextDocument> document = TextDocument::createUntitled("cjk.txt", line);
    ViewModel view;
    view.setDocument(document);
    view.setViewportSize(400.0f, 600.0f);  // 332 px => 20 double-width glyphs
    view.setWordWrap(true);

    const std::vector<npide::VisualLine> segments = view.wrapSegments(0);
    REQUIRE(segments.size() == 2);
    CHECK(segments[0].endColumn == 60);  // 20 chars * 3 bytes
    CHECK(segments[0].wrapped);
    CHECK(segments[1].startColumn == 60);
    CHECK(segments[1].endColumn == 90);

    // columnX reflects the double-width advance.
    CHECK(view.columnX(0, 3) == 2.0f * kCharWidth);
    CHECK(view.columnX(0, 6) == 4.0f * kCharWidth);
    // Hit testing lands on a UTF-8 character boundary.
    const Position hit = view.positionAtPoint(kGutter + kPadding + 2.0f * kCharWidth + 1.0f, 0.0f);
    CHECK(hit.line == 0);
    CHECK(hit.column == 3);
}

TEST_CASE("ViewModel expands tabs for column geometry", "[editor][viewmodel][tabs]") {
    const std::shared_ptr<TextDocument> document =
        TextDocument::createUntitled("tabs.txt", "a\tb");
    ViewModel view;
    view.setDocument(document);
    view.setViewportSize(800.0f, 600.0f);
    CHECK(view.tabSize() == 4);

    CHECK(view.columnX(0, 0) == 0.0f);
    CHECK(view.columnX(0, 1) == kCharWidth);
    CHECK(view.columnX(0, 2) == 4.0f * kCharWidth);  // tab advances to the next 4-column stop
    CHECK(view.columnX(0, 3) == 5.0f * kCharWidth);

    CHECK(view.columnAtX(0, 0.0f) == 0);
    CHECK(view.columnAtX(0, 7.5f) == 0);
    CHECK(view.columnAtX(0, kCharWidth) == 1);
    CHECK(view.columnAtX(0, 2.0f * kCharWidth) == 1);
    CHECK(view.columnAtX(0, 4.0f * kCharWidth) == 2);
    CHECK(view.columnAtX(0, 4.5f * kCharWidth) == 2);
    CHECK(view.columnAtX(0, 1000.0f) == 3);

    view.setTabSize(8);
    CHECK(view.tabSize() == 8);
    CHECK(view.columnX(0, 2) == 8.0f * kCharWidth);
    view.setTabSize(1);
    CHECK(view.columnX(0, 2) == 2.0f * kCharWidth);
}

TEST_CASE("ViewModel hit testing maps points to logical positions",
          "[editor][viewmodel][hit-test]") {
    const std::shared_ptr<TextDocument> document =
        TextDocument::createUntitled("points.txt", "abcdef\nghijkl\n");
    ViewModel view;
    view.setDocument(document);
    view.setViewportSize(800.0f, 600.0f);

    CHECK(view.positionAtPoint(0.0f, 0.0f) == (Position{0, 0}));
    CHECK(view.positionAtPoint(kGutter + kPadding, 0.0f) == (Position{0, 0}));
    CHECK(view.positionAtPoint(kGutter + kPadding + kCharWidth * 0.5f, 0.0f) == (Position{0, 0}));
    CHECK(view.positionAtPoint(kGutter + kPadding + kCharWidth * 1.5f, 0.0f) == (Position{0, 1}));
    CHECK(view.positionAtPoint(kGutter + kPadding + kCharWidth * 5.9f, 0.0f) == (Position{0, 5}));
    CHECK(view.positionAtPoint(kGutter + kPadding, kLineHeight) == (Position{1, 0}));
    CHECK(view.positionAtPoint(kGutter + kPadding + kCharWidth * 2.5f, kLineHeight * 1.5f) ==
          (Position{1, 2}));
    // Below the last line clamps to the last visual line.
    const Position clamped = view.positionAtPoint(kGutter + kPadding, 10000.0f);
    CHECK(clamped.line == view.visualLineAt(view.visualLineCount() - 1).logicalLine);
}

TEST_CASE("ViewModel handles an empty document and layout invalidation",
          "[editor][viewmodel]") {
    ViewModel view;
    CHECK(view.visualLineCount() == 1);
    CHECK(view.visualLineAt(0).logicalLine == 0);
    CHECK(view.wrapSegments(0).size() == 1);
    CHECK(view.totalContentHeight() == kLineHeight);
    CHECK(view.positionAtPoint(0.0f, 0.0f) == (Position{0, 0}));

    const std::shared_ptr<TextDocument> document = TextDocument::createUntitled("empty", "");
    view.setDocument(document);
    view.setViewportSize(400.0f, 300.0f);
    view.setScrollY(100.0f);
    CHECK(view.scrollY() == 0.0f);  // clamped: content fits the viewport

    document->insertText(0, "one\ntwo\nthree\n");
    view.invalidateLayout();
    CHECK(view.visualLineCount() == 4);
    view.setWordWrap(true);
    CHECK(view.visualLineCount() == 4);
    CHECK(view.wrapSegments(0).size() == 1);

    view.setDocument(nullptr);
    CHECK(view.document() == nullptr);
    CHECK(view.visualLineCount() == 1);
}
