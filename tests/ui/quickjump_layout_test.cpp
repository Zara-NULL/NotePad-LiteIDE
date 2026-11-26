// SPDX-License-Identifier: MIT
// v1.4.1 T3.4 / UI-R10-02 / BR-92 / RAC-83 regression: QuickJumpPopup two-column
// row budget, detail filtering, filtered-size driven height and UTF-8 backspace.
//
// The reported overlap (user screenshot 3) had three causes inside paint():
//   * detailWidth was measured from the *whole* absolute path, which squeezed the
//     label column down to its old 10 DIP floor;
//   * item.detail was drawn at `rowRect.right - detailWidth` (a negative X that
//     starts left of the popup border) with a plain drawText (no clip, no
//     ellipsis), so the grey path covered the badge and the label;
//   * the popup width was a hard-coded 470 DIP.
//
// These tests drive the pure layout helpers extracted from paint() (no window and
// no D2D device are needed) plus the popup model itself (show/handleChar/bounds),
// mirroring the exact geometry the paint pass consumes.
#include <windows.h>

#include <cmath>
#include <string>
#include <utility>
#include <vector>

#include "catch_amalgamated.hpp"

#include "core/Encoding.hpp"
#include "core/Types.hpp"
#include "ui/QuickJumpPopup.hpp"

namespace {

using npide::ui::PointF;
using npide::ui::PopupItem;
using npide::ui::QuickJumpPopup;
using npide::ui::RectF;

// Mirrors paint(): fonts_==nullptr keeps rowHeight() at its 22 DIP fallback, so
// popup heights are deterministic without a D2D/FontManager fixture.
constexpr float kFallbackRowHeight = 22.0f;
constexpr float kModeRowHeight = 26.0f;
constexpr float kFilterHeight = 32.0f;
constexpr float kFooterHeight = 22.0f;

float ExpectedHeight(int rows) {
    return kModeRowHeight + kFilterHeight +
           static_cast<float>(rows) * kFallbackRowHeight + kFooterHeight;
}

PopupItem MakeItem(std::string label, std::string detail = {}) {
    PopupItem item;
    item.label = std::move(label);
    item.detail = std::move(detail);
    item.kind = "function";
    item.position = npide::Position{3, 1};
    return item;
}

std::vector<PopupItem> MakeItems(int count, const std::string& labelPrefix = "item",
                                 const std::string& detailPrefix = "src/unit/file") {
    std::vector<PopupItem> items;
    items.reserve(static_cast<std::size_t>(count));
    for (int i = 0; i < count; ++i) {
        items.push_back(MakeItem(labelPrefix + "_" + std::to_string(i),
                                 detailPrefix + "_" + std::to_string(i) + ".cpp"));
    }
    return items;
}

}  // namespace

TEST_CASE("QuickJump row budget never lets a long detail reach the left column",
          "[quickjump][ui-r10-02]") {
    const float rowTextLeft = 30.0f;
    // Includes zero, a normal directory path, the reported 600+ DIP absolute
    // path and a pathological 2000 DIP one.
    const float measuredDetails[] = {0.0f, 120.0f, 380.0f, 640.0f, 2000.0f};
    const float availableWidths[] = {340.0f, 430.0f, 640.0f, 900.0f};

    for (const float available : availableWidths) {
        const float rightLimit = rowTextLeft + available;
        for (const float measured : measuredDetails) {
            INFO("available=" << available << " measuredDetail=" << measured);
            const QuickJumpPopup::RowColumns columns =
                QuickJumpPopup::ComputeRowColumns(rowTextLeft, rightLimit, measured);
            CHECK(columns.labelWidth >= 0.0f);
            CHECK(columns.detailWidth >= 0.0f);
            // The primary label keeps at least 42% of the available text width
            // (the old code collapsed it to 10 DIP).
            CHECK(columns.labelWidth >= available * 0.42f - 0.01f);
            CHECK(columns.labelWidth <= available + 0.01f);
            if (columns.detailWidth > 0.0f) {
                // Detail starts strictly right of label + 12 DIP gap: no
                // negative X over the badge / file name.
                CHECK(columns.detailLeft >=
                      rowTextLeft + columns.labelWidth + QuickJumpPopup::kColumnGap - 0.01f);
                CHECK(columns.detailLeft > rowTextLeft);
                // And its right edge stays inside the popup text area (the
                // scrollbar safety gutter is already removed from rightLimit).
                CHECK(columns.detailLeft + columns.detailWidth <= rightLimit + 0.01f);
                CHECK(columns.detailWidth <= measured + 0.01f);
            }
        }
    }
}

TEST_CASE("QuickJump 680 DIP popup ellipsizes the 600+ DIP catch2 path without overlap",
          "[quickjump][ui-r10-02]") {
    // Non-scrolling 680 DIP popup: rowRect.right = bounds.right - 2, the text
    // area also reserves the 8 DIP scrollbar gutter and starts 30 DIP after the
    // popup's left edge (2 border + 8 row inset + 8 icon inset + 20 badge gap).
    const float rowTextLeft = 30.0f;
    const float available = 680.0f - 2.0f - QuickJumpPopup::kScrollbarReserve - rowTextLeft;  // 640
    const float rightLimit = rowTextLeft + available;
    // Measured width of "d:\DSh workspace\NotePad-LiteIDE\third_party\catch2\...".
    const float catchPathWidth = 640.0f;

    const QuickJumpPopup::RowColumns columns =
        QuickJumpPopup::ComputeRowColumns(rowTextLeft, rightLimit, catchPathWidth);

    const float minLabel = 640.0f * 0.42f;  // 268.8
    CHECK(minLabel == Catch::Approx(268.8f).margin(0.01f));
    CHECK(columns.labelWidth == Catch::Approx(minLabel).margin(0.02f));
    // detailWidth is clamped to available - minLabelWidth - 12 (359.2) ...
    CHECK(columns.detailWidth == Catch::Approx(640.0f - minLabel - 12.0f).margin(0.02f));
    CHECK(columns.detailWidth < catchPathWidth);  // drawTextEllipsis trims it
    // ... and starts exactly at labelRect.right + 12 DIP, never at a negative X.
    CHECK(columns.detailLeft == Catch::Approx(rowTextLeft + minLabel + 12.0f).margin(0.02f));
    CHECK(columns.detailLeft + columns.detailWidth <= rightLimit + 0.01f);
    CHECK(columns.detailLeft > rowTextLeft);
}

TEST_CASE("QuickJump tiny text area degrades to zero detail width, never negative X",
          "[quickjump][ui-r10-02]") {
    for (const float available : {0.0f, 12.0f, 40.0f, 100.0f, 151.0f}) {
        INFO("available=" << available);
        const float rowTextLeft = 12.0f;
        const QuickJumpPopup::RowColumns columns =
            QuickJumpPopup::ComputeRowColumns(rowTextLeft, rowTextLeft + available, 900.0f);
        CHECK(columns.detailWidth >= 0.0f);
        CHECK(columns.labelWidth >= 0.0f);
        CHECK(columns.detailLeft >= rowTextLeft);
        CHECK(columns.labelWidth <= available + 0.01f);
    }
}

TEST_CASE("QuickJump popup width follows the window and never overhangs a small window",
          "[quickjump][ui-r10-02]") {
    const std::vector<PopupItem> items = MakeItems(20);
    const PointF anchor{20.0f, 20.0f};

    const RectF wide = RectF::FromXYWH(0.0f, 0.0f, 1400.0f, 900.0f);
    QuickJumpPopup widePopup;
    widePopup.show(QuickJumpPopup::Mode::WorkspaceSymbol, items, anchor, wide);
    CHECK(widePopup.bounds().width() == Catch::Approx(680.0f).margin(0.01f));
    CHECK(widePopup.bounds().right <= wide.right - 8.0f + 0.01f);

    const RectF medium = RectF::FromXYWH(0.0f, 0.0f, 900.0f, 700.0f);
    QuickJumpPopup mediumPopup;
    mediumPopup.show(QuickJumpPopup::Mode::WorkspaceSymbol, items, anchor, medium);
    // 0.52 * 900 = 468 -> clamped up to the 480 DIP floor.
    CHECK(mediumPopup.bounds().width() == Catch::Approx(480.0f).margin(0.01f));

    const RectF narrow = RectF::FromXYWH(0.0f, 0.0f, 500.0f, 600.0f);
    QuickJumpPopup narrowPopup;
    narrowPopup.show(QuickJumpPopup::Mode::WorkspaceSymbol, items, anchor, narrow);
    CHECK(narrowPopup.bounds().width() == Catch::Approx(476.0f).margin(0.01f));
    CHECK(narrowPopup.bounds().right <= narrow.right - 8.0f + 0.01f);
    CHECK(narrowPopup.bounds().left >= narrow.left + 8.0f - 0.01f);
}

TEST_CASE("QuickJump popup height shrinks with filtered_ count", "[quickjump][ui-r10-02]") {
    const RectF window = RectF::FromXYWH(0.0f, 0.0f, 1200.0f, 900.0f);
    QuickJumpPopup popup;
    popup.show(QuickJumpPopup::Mode::WorkspaceSymbol, MakeItems(20), PointF{10.0f, 10.0f},
               window);
    const float tall = popup.bounds().height();
    // 10 visible rows cap: 26 + 32 + 10*22 + 22.
    CHECK(tall == Catch::Approx(ExpectedHeight(10)).margin(0.01f));

    // No candidate contains 'z' -> filtered_ empties, popup collapses to one row.
    REQUIRE(popup.handleChar(L'z'));
    const float empty = popup.bounds().height();
    CHECK(empty == Catch::Approx(ExpectedHeight(1)).margin(0.01f));
    CHECK(empty < tall);

    REQUIRE(popup.handleChar(0x08));
    CHECK(popup.filter().empty());
    CHECK(popup.bounds().height() == Catch::Approx(tall).margin(0.01f));
}

TEST_CASE("QuickJump filter also matches the detail column", "[quickjump][ui-r10-02]") {
    const RectF window = RectF::FromXYWH(0.0f, 0.0f, 1200.0f, 900.0f);
    std::vector<PopupItem> items;
    items.push_back(MakeItem("alpha", "net/http/server"));
    items.push_back(MakeItem("beta", "core/util"));
    items.push_back(MakeItem("gamma", "net/socket"));

    QuickJumpPopup popup;
    popup.show(QuickJumpPopup::Mode::WorkspaceSymbol, items, PointF{10.0f, 10.0f}, window);
    CHECK(popup.bounds().height() == Catch::Approx(ExpectedHeight(3)).margin(0.01f));

    // "net" only exists in the detail column of alpha/gamma (labels have none).
    REQUIRE(popup.handleChar(L'n'));
    REQUIRE(popup.handleChar(L'e'));
    REQUIRE(popup.handleChar(L't'));
    CHECK(popup.filter() == "net");
    CHECK(popup.bounds().height() == Catch::Approx(ExpectedHeight(2)).margin(0.01f));

    // Filtering by the label column still works.
    REQUIRE(popup.handleChar(0x08));
    REQUIRE(popup.handleChar(0x08));
    REQUIRE(popup.handleChar(0x08));
    REQUIRE(popup.handleChar(L'b'));
    REQUIRE(popup.handleChar(L'e'));
    REQUIRE(popup.handleChar(L't'));
    CHECK(popup.bounds().height() == Catch::Approx(ExpectedHeight(1)).margin(0.01f));
}

TEST_CASE("QuickJump ItemMatchesFilter searches label and detail",
          "[quickjump][ui-r10-02]") {
    const PopupItem item = MakeItem("QuickJumpPopup.cpp", "src/ui");
    CHECK(QuickJumpPopup::ItemMatchesFilter(item, ""));
    CHECK(QuickJumpPopup::ItemMatchesFilter(item, "popup"));    // label (case-insensitive)
    CHECK(QuickJumpPopup::ItemMatchesFilter(item, "ui"));       // detail
    CHECK(QuickJumpPopup::ItemMatchesFilter(item, "src/ui"));   // detail subsequence
    CHECK_FALSE(QuickJumpPopup::ItemMatchesFilter(item, "zzz"));
}

TEST_CASE("QuickJump candidate detail uses workspace-relative directory",
          "[quickjump][ui-r10-02]") {
    // Workspace-relative directory, Windows separators via path::Normalize.
    CHECK(QuickJumpPopup::CompactDetailPath("D:\\ws\\src\\ui\\QuickJumpPopup.cpp",
                                            "D:\\ws", "") == "src\\ui");
    // File directly under the workspace root -> root folder name.
    CHECK(QuickJumpPopup::CompactDetailPath("D:\\ws\\main.cpp", "D:\\ws", "") == "ws");
    // Outside the workspace -> absolute parent directory fallback.
    CHECK(QuickJumpPopup::CompactDetailPath("C:\\other\\lib\\x.cpp", "D:\\ws", "") ==
          "C:\\other\\lib");
    // Container prefix is optional and never hides the directory.
    CHECK(QuickJumpPopup::CompactDetailPath("D:\\ws\\src\\ui\\a.cpp", "D:\\ws", "MyClass") ==
          "MyClass \xC2\xB7 src\\ui");
    // CJK workspace names survive the relative split (no byte slicing).
    const std::string cjk = QuickJumpPopup::CompactDetailPath("D:\\工作区\\源码\\文件.cpp",
                                                              "D:\\工作区", "");
    CHECK(cjk == "源码");
    CHECK(npide::Utf8IsValid(cjk));
}

TEST_CASE("QuickJump long candidate detail folds its middle with U+2026",
          "[quickjump][ui-r10-02]") {
    const std::string deep =
        "D:\\ws\\third_party\\catch2\\src\\catch2\\internal\\catch_amalgamated_something\\deep";
    const std::string file = "D:\\ws\\third_party\\catch2\\src\\catch2\\internal\\"
                             "catch_amalgamated_something\\deep\\catch_amalgamated.hpp";
    const std::string detail = QuickJumpPopup::CompactDetailPath(file, "D:\\ws", "");
    CHECK(npide::Utf8IsValid(detail));
    CHECK(detail.find("\xE2\x80\xA6") != std::string::npos);  // middle folded
    CHECK(detail.size() < deep.size());                       // shorter than raw dir
    // The tail keeps the deepest folders so two definitions stay distinguishable.
    CHECK(detail.find("deep") != std::string::npos);
}

TEST_CASE("QuickJump wheel and keyboard keep the selected row inside the viewport",
          "[quickjump][ui-r10-02]") {
    const RectF window = RectF::FromXYWH(0.0f, 0.0f, 1200.0f, 900.0f);
    QuickJumpPopup popup;
    popup.show(QuickJumpPopup::Mode::WorkspaceSymbol, MakeItems(20), PointF{10.0f, 10.0f},
               window);
    CHECK(popup.firstVisibleIndex() == 0);

    // The wheel only belongs to the popup while the cursor is inside it, and it
    // scrolls the list (delta -1 = wheel down -> +3 rows in this widget).
    const PointF inside = popup.bounds().center();
    const PointF outside{popup.bounds().right + 60.0f, popup.bounds().bottom + 60.0f};
    CHECK(popup.handleMouseWheel(inside, -1.0f));
    CHECK(popup.firstVisibleIndex() == 3);
    const int afterWheel = popup.firstVisibleIndex();
    CHECK_FALSE(popup.handleMouseWheel(outside, -1.0f));
    CHECK(popup.firstVisibleIndex() == afterWheel);  // background wheel untouched

    // Keyboard navigation auto-scrolls the selection into view.
    for (int i = 0; i < 12; ++i) REQUIRE(popup.handleKeyDown(VK_DOWN));
    CHECK(popup.firstVisibleIndex() >= 3);  // 12 is below the 10-row viewport
    for (int i = 0; i < 12; ++i) REQUIRE(popup.handleKeyDown(VK_UP));
    CHECK(popup.firstVisibleIndex() == 0);

    // Scroll position is clamped, never negative and never past the last page.
    for (int i = 0; i < 40; ++i) (void)popup.handleMouseWheel(inside, -1.0f);
    CHECK(popup.firstVisibleIndex() == 10);  // 20 items - 10 visible rows
    for (int i = 0; i < 40; ++i) (void)popup.handleMouseWheel(inside, 1.0f);
    CHECK(popup.firstVisibleIndex() == 0);
}

TEST_CASE("QuickJump backspace removes whole UTF-8 code points", "[quickjump][ui-r10-02]") {
    const RectF window = RectF::FromXYWH(0.0f, 0.0f, 1000.0f, 800.0f);
    QuickJumpPopup popup;
    popup.show(QuickJumpPopup::Mode::WorkspaceSymbol, MakeItems(2), PointF{10.0f, 10.0f},
               window);

    REQUIRE(popup.handleChar(L'中'));
    REQUIRE(popup.handleChar(L'文'));
    REQUIRE(popup.handleChar(L'x'));
    CHECK(popup.filter() == "中文x");
    CHECK(npide::Utf8IsValid(popup.filter()));

    // One Backspace removes the ASCII 'x' only.
    REQUIRE(popup.handleChar(0x08));
    CHECK(popup.filter() == "中文");

    // The next Backspace must remove the whole CJK glyph, not one of its 3 bytes.
    REQUIRE(popup.handleChar(0x08));
    CHECK(popup.filter() == "中");
    CHECK(npide::Utf8IsValid(popup.filter()));
    CHECK(npide::Utf8CodePointCount(popup.filter()) == 1);

    REQUIRE(popup.handleChar(0x08));
    CHECK(popup.filter().empty());

    // The helper also handles 4-byte scalars (emoji) and is empty-safe.
    const std::string mixed = "a中\xF0\x9F\x98\x80";  // a + CJK + U+1F600
    CHECK(QuickJumpPopup::EraseLastCodePoint(mixed) == "a中");
    const std::string cut = QuickJumpPopup::EraseLastCodePoint("中文");
    CHECK(cut == "中");
    CHECK(npide::Utf8IsValid(cut));
    CHECK(QuickJumpPopup::EraseLastCodePoint("") == "");
    CHECK(QuickJumpPopup::EraseLastCodePoint("ascii") == "asci");
}

// ===========================================================================
// T3.1 / UI-R11-01 / BR-100 / RAC-90: UTF-16 surrogate-pair buffering and IME
// input for the quick-jump filter. WM_CHAR / WM_IME_COMPOSITION deliver one
// UTF-16 unit at a time, so an emoji (U+1F600) or a CJK Extension-B glyph
// (U+20000) was previously encoded as two invalid 3-byte "surrogate" sequences
// and the filter could never match a real candidate.
// ===========================================================================
TEST_CASE("QuickJump combines UTF-16 surrogate pairs typed into the filter",
          "[quickjump][ui-r11-01][surrogate]") {
    const RectF window = RectF::FromXYWH(0.0f, 0.0f, 1000.0f, 800.0f);
    QuickJumpPopup popup;
    popup.show(QuickJumpPopup::Mode::WorkspaceSymbol, MakeItems(2), PointF{10.0f, 10.0f},
               window);

    // U+1F600 (😀) = D83D DE00: the high half is buffered, not encoded alone.
    REQUIRE(popup.handleChar(static_cast<wchar_t>(0xD83D)));
    CHECK(popup.filter().empty());
    REQUIRE(popup.handleChar(static_cast<wchar_t>(0xDE00)));
    CHECK(popup.filter() == "\xF0\x9F\x98\x80");
    CHECK(npide::Utf8IsValid(popup.filter()));
    CHECK(npide::Utf8CodePointCount(popup.filter()) == 1);

    // CJK Extension B U+20000 = D840 DC00 also stays ONE valid scalar.
    REQUIRE(popup.handleChar(static_cast<wchar_t>(0xD840)));
    REQUIRE(popup.handleChar(static_cast<wchar_t>(0xDC00)));
    CHECK(npide::Utf8IsValid(popup.filter()));
    CHECK(npide::Utf8CodePointCount(popup.filter()) == 2);

    // Backspace removes the whole 4-byte scalar (never a partial sequence).
    REQUIRE(popup.handleChar(0x08));
    CHECK(popup.filter() == "\xF0\x9F\x98\x80");
    CHECK(npide::Utf8IsValid(popup.filter()));

    // A stray low surrogate is dropped instead of producing mojibake, and a BMP
    // character abandons an unfinished high surrogate.
    const std::string before = popup.filter();
    REQUIRE(popup.handleChar(static_cast<wchar_t>(0xDE00)));
    CHECK(popup.filter() == before);
    REQUIRE(popup.handleChar(static_cast<wchar_t>(0xD83D)));
    REQUIRE(popup.handleChar(L'中'));
    CHECK(npide::Utf8IsValid(popup.filter()));
    CHECK(popup.filter().find("中") != std::string::npos);
}

TEST_CASE("QuickJump IME result strings commit Chinese and emoji once",
          "[quickjump][ui-r11-01][ime]") {
    const RectF window = RectF::FromXYWH(0.0f, 0.0f, 1000.0f, 800.0f);
    QuickJumpPopup popup;
    popup.show(QuickJumpPopup::Mode::WorkspaceSymbol, MakeItems(2), PointF{10.0f, 10.0f},
               window);

    // "中文😀" as a GCS_RESULTSTR payload (emoji arrives as a surrogate pair).
    REQUIRE(popup.handleImeText(L"中文\xD83D\xDE00"));
    CHECK(popup.filter() == "中文\xF0\x9F\x98\x80");
    CHECK(npide::Utf8IsValid(popup.filter()));
    CHECK(npide::Utf8CodePointCount(popup.filter()) == 3);

    // Backspace removes the emoji scalar, then the CJK glyphs one by one.
    REQUIRE(popup.handleChar(0x08));
    CHECK(popup.filter() == "中文");
    REQUIRE(popup.handleChar(0x08));
    CHECK(popup.filter() == "中");
    CHECK(npide::Utf8IsValid(popup.filter()));

    // Hidden popup ignores IME text; show() resets any buffered half pair.
    popup.hide();
    CHECK_FALSE(popup.handleImeText(L"中文"));
    CHECK(popup.filter().empty());
}

TEST_CASE("QuickJump filter matches Chinese label and detail", "[quickjump][ui-r11-01]") {
    const PopupItem item = MakeItem("打开文件", "工程目录 · 中文路径");
    CHECK(QuickJumpPopup::ItemMatchesFilter(item, "打开"));
    CHECK(QuickJumpPopup::ItemMatchesFilter(item, "文件"));   // label
    CHECK(QuickJumpPopup::ItemMatchesFilter(item, "中文"));   // detail
    CHECK_FALSE(QuickJumpPopup::ItemMatchesFilter(item, "英文"));

    // End to end through the popup: an IME-committed Chinese query narrows the
    // candidate list to the matching row.
    const RectF window = RectF::FromXYWH(0.0f, 0.0f, 1000.0f, 800.0f);
    QuickJumpPopup popup;
    std::string acceptedLabel;
    QuickJumpPopup::Delegate delegate;
    delegate.onAccept = [&acceptedLabel](const PopupItem& item) { acceptedLabel = item.label; };
    popup.setDelegate(std::move(delegate));
    popup.show(QuickJumpPopup::Mode::WorkspaceSymbol,
               std::vector<PopupItem>{MakeItem("打开文件", "src/main.cpp"),
                                      MakeItem("保存文件", "src/file.cpp")},
               PointF{10.0f, 10.0f}, window);
    REQUIRE(popup.handleImeText(L"保存"));
    CHECK(popup.filter() == "保存");
    REQUIRE(popup.handleKeyDown(VK_RETURN));
    CHECK(acceptedLabel == "保存文件");
}

TEST_CASE("QuickJump filter caret rectangle is inside the popup and clamps right",
          "[quickjump][ui-r12-01]") {
    // v1.4.3 (UI-R12-01 / RAC-96): the IME candidate window is anchored at this
    // DIP rectangle. It must stay inside the filter field, and a long query may
    // never push the anchor outside the popup (right clamp at bounds.right - 12).
    const RectF window = RectF::FromXYWH(0.0f, 0.0f, 1000.0f, 800.0f);
    QuickJumpPopup popup;
    popup.show(QuickJumpPopup::Mode::WorkspaceSymbol,
               std::vector<PopupItem>{MakeItem("alpha", "src/a.cpp"),
                                      MakeItem("beta", "src/b.cpp")},
               PointF{40.0f, 40.0f}, window);
    REQUIRE(popup.visible());
    const RectF shortCaret = popup.filterCaretRect();
    CHECK_FALSE(shortCaret.empty());
    CHECK(shortCaret.left > popup.bounds().left);
    CHECK(shortCaret.left < popup.bounds().right);
    CHECK(shortCaret.top > popup.bounds().top);
    CHECK(shortCaret.top < popup.bounds().bottom);

    for (int i = 0; i < 40; ++i) {
        popup.handleChar(L'x');
    }
    const RectF longCaret = popup.filterCaretRect();
    CHECK_FALSE(longCaret.empty());
    CHECK(longCaret.left + longCaret.width() <= popup.bounds().right - 12.0f + 1.0f);
    CHECK(longCaret.top >= shortCaret.top - 1.0f);
    CHECK(longCaret.top <= shortCaret.top + 1.0f);
}
