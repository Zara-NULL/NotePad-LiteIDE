// SPDX-License-Identifier: MIT
// v1.3.0 T1.2 / BR-58 / RAC-53 regression: TabBar overflow rework.
//
// The v1.2.0 defects (VULN-NPIDE-007 §4.3 / UX-R8-02) were:
//   * isInteractive() missed prev/nextPageRect() -> clicking < > was seen by
//     WM_NCHITTEST as HTCAPTION and dragged the whole window;
//   * hitTest() had no tabAreaRight() clamp -> clicking the buttons could close
//     the tab painted underneath;
//   * maxScroll missed the 38 DIP paging strip -> the last tab and "+" could
//     never be scrolled fully into view;
//   * onMouseMove() did not repaint on button hover; setTabs() neither updated
//     overflow_ nor revealed the active tab; the wheel moved only 18 DIP and
//     there was no "v" all-tabs dropdown.
//
// This test drives the widget model through its public query surface: real
// FontManager/ThemeManager/ImageAssets fixtures + a real (hidden) D2D target, so
// paint() executes the production clipping/control-strip code, while every
// geometry assertion is read back from the same production helpers the paint
// pass uses (no layout constants are duplicated here).
#include <windows.h>

#include <algorithm>
#include <string>
#include <vector>

#include "catch_amalgamated.hpp"
#include "ui/D2DContext.hpp"
#include "ui/ImageAssets.hpp"
#include "ui/TabBar.hpp"
#include "ui/UiTypes.hpp"
#include "ui_interaction_support.hpp"

namespace {

using npide::ui::D2DContext;
using npide::ui::ImageAssets;
using npide::ui::MouseButton;
using npide::ui::PointF;
using npide::ui::RectF;
using npide::ui::TabBar;
using npide::ui::TabVisualInfo;
using namespace npide::ui::test;  // NOLINT(google-build-using-namespace)

constexpr float kStripWidth = 800.0f;
constexpr float kStripHeight = 34.0f;

std::vector<TabVisualInfo> MakeTabs(int count, int active) {
    std::vector<TabVisualInfo> tabs;
    tabs.reserve(static_cast<std::size_t>(count));
    for (int index = 0; index < count; ++index) {
        TabVisualInfo info;
        info.title = "file_" + std::to_string(index) + ".cpp";
        info.tooltip = info.title;
        info.active = index == active;
        tabs.push_back(std::move(info));
    }
    return tabs;
}

class TabBarFixture {
public:
    bool initialize(std::string* error) {
        if (!services_.initialize(error)) return false;
        if (!context_.initialize(owner_.hwnd(), error)) return false;
        icons_.initialize(&context_);
        bar_.initialize(&services_.fonts(), &services_.theme(), &icons_);
        bar_.setBounds(RectF::FromXYWH(0.0f, 0.0f, kStripWidth, kStripHeight));
        return true;
    }
    TabBar& bar() { return bar_; }
    D2DContext& context() { return context_; }

private:
    UiFontThemeFixture services_;
    HiddenOwnerWindow owner_;
    D2DContext context_;
    ImageAssets icons_;
    TabBar bar_;
};

}  // namespace

TEST_CASE("TabBar overflow scrolls the last tab and + fully into view",
          "[ui][tabbar][overflow][v130]") {
    TabBarFixture fixture;
    std::string error;
    REQUIRE(fixture.initialize(&error));
    INFO("fixture error: " << error);
    TabBar& bar = fixture.bar();
    bar.setTabs(MakeTabs(25, 0));
    REQUIRE(bar.overflowForTest());

    // BR-58: maxScroll must subtract the whole right-hand control strip
    // (tabAreaRight = right - 58 DIP) and allow the last tab + "+" to scroll out.
    const float expectedMaxScroll =
        bar.contentWidthForTest() + 2.0f - (bar.tabAreaRightForTest() - bar.bounds().left - 4.0f);
    REQUIRE(bar.maxScrollForTest() > 0.0f);
    CHECK(bar.maxScrollForTest() == Catch::Approx(expectedMaxScroll).margin(0.01f));
    CHECK(bar.scrollOffsetForTest() == Catch::Approx(0.0f));

    // BR-58: one wheel notch = 72 DIP (the v1.2.0 bug scrolled 18 DIP/notch).
    const PointF center = bar.bounds().center();
    REQUIRE(bar.onMouseWheel(center, -1.0f));
    CHECK(bar.scrollOffsetForTest() == Catch::Approx(TabBar::kWheelStepDip).margin(0.01f));
    CHECK(bar.scrollOffsetForTest() == Catch::Approx(72.0f).margin(0.01f));

    // Scroll to the very end; both the final tab and the "+" button must be
    // inside the scrollable tab area, immediately left of the control strip.
    for (int notch = 0; notch < 64 && bar.scrollOffsetForTest() < bar.maxScrollForTest();
         ++notch) {
        REQUIRE(bar.onMouseWheel(center, -1.0f));
    }
    CHECK(bar.scrollOffsetForTest() == Catch::Approx(bar.maxScrollForTest()).margin(0.01f));
    const RectF lastTab = bar.tabRectForTest(24);
    const RectF newTab = bar.newTabRectForTest();
    CHECK_FALSE(lastTab.empty());
    CHECK_FALSE(newTab.empty());
    CHECK(lastTab.right <= bar.tabAreaRightForTest() + 0.01f);
    CHECK(newTab.right <= bar.tabAreaRightForTest() + 0.01f);
    CHECK(newTab.right > bar.bounds().left);
    CHECK(newTab.left >= lastTab.right - 0.01f);  // "+" sits right after the last tab
    // "+" is clickable and no tab hides underneath it.
    CHECK(bar.hitTest(newTab.center()) == -1);
    CHECK(bar.isInteractive(newTab.center()));

    // Production paint path (clipping + opaque control strip) must not crash.
    bar.paint(fixture.context());
}

TEST_CASE("TabBar overflow controls are interactive and never fall through",
          "[ui][tabbar][overflow][v130]") {
    TabBarFixture fixture;
    std::string error;
    REQUIRE(fixture.initialize(&error));
    INFO("fixture error: " << error);
    TabBar& bar = fixture.bar();
    bar.setTabs(MakeTabs(25, 3));
    REQUIRE(bar.overflowForTest());

    const RectF prev = bar.prevPageRectForTest();
    const RectF next = bar.nextPageRectForTest();
    const RectF allTabs = bar.allTabsDropdownRectForTest();
    REQUIRE_FALSE(prev.empty());
    REQUIRE_FALSE(next.empty());
    REQUIRE_FALSE(allTabs.empty());
    // The three buttons fully cover the fixed 58 DIP strip on the right.
    CHECK(prev.left == Catch::Approx(bar.bounds().right - TabBar::kOverflowControlsWidth)
                          .margin(0.01f));
    CHECK(allTabs.right == Catch::Approx(bar.bounds().right).margin(0.01f));
    CHECK(prev.right <= next.left);
    CHECK(next.right <= allTabs.left);

    // BR-58: all three buttons report interactive (prevents HTCAPTION drag) and
    // none of them resolves to a tab underneath (prevents accidental close).
    for (const RectF& button : {prev, next, allTabs}) {
        CHECK(bar.isInteractive(button.center()));
        CHECK(bar.hitTest(button.center()) == -1);
    }

    // A tab painted under the control strip must not be reachable through it.
    int hiddenTab = -1;
    for (int index = 0; index < 25; ++index) {
        const RectF rect = bar.tabRectForTest(index);
        if (rect.right > bar.tabAreaRightForTest() && rect.left < bar.bounds().right) {
            hiddenTab = index;
            break;
        }
    }
    REQUIRE(hiddenTab >= 0);
    const RectF hiddenRect = bar.tabRectForTest(hiddenTab);
    const PointF underControls{(std::max)(hiddenRect.left, prev.left) + 2.0f,
                               bar.bounds().center().y};
    CHECK(underControls.x > bar.tabAreaRightForTest());
    CHECK(bar.hitTest(underControls) == -1);
    CHECK(bar.isInteractive(underControls));

    // BR-58: hovering a control repaints exactly once per state change.
    CHECK(bar.onMouseMove(prev.center()));
    CHECK_FALSE(bar.onMouseMove(prev.center()));
    CHECK(bar.onMouseMove(next.center()));
    CHECK(bar.onMouseMove(allTabs.center()));
    CHECK_FALSE(bar.onMouseMove(allTabs.center()));

    // BR-58: the "v" button asks the host for the all-tabs popup at its rect.
    int menuRequests = 0;
    RectF requestedAnchor{};
    TabBar::Delegate delegate;
    delegate.onShowAllTabsMenu = [&](RectF anchor) {
        ++menuRequests;
        requestedAnchor = anchor;
    };
    bar.setDelegate(std::move(delegate));
    CHECK(bar.onMouseDown(allTabs.center(), MouseButton::Left));
    CHECK(menuRequests == 1);
    CHECK(requestedAnchor.left == Catch::Approx(allTabs.left).margin(0.01f));
    CHECK(requestedAnchor.bottom == Catch::Approx(allTabs.bottom).margin(0.01f));
}

TEST_CASE("TabBar non-overflow strip has no dead control area",
          "[ui][tabbar][overflow][v130]") {
    TabBarFixture fixture;
    std::string error;
    REQUIRE(fixture.initialize(&error));
    INFO("fixture error: " << error);
    TabBar& bar = fixture.bar();
    bar.setTabs(MakeTabs(2, 1));
    CHECK_FALSE(bar.overflowForTest());
    CHECK(bar.maxScrollForTest() == Catch::Approx(0.0f));
    CHECK(bar.tabAreaRightForTest() == Catch::Approx(bar.bounds().right).margin(0.01f));

    // Empty space right of the tabs is not interactive and never hits a tab.
    const PointF emptySpace{bar.bounds().right - 2.0f, bar.bounds().center().y};
    CHECK(bar.hitTest(emptySpace) == -1);
    CHECK_FALSE(bar.isInteractive(emptySpace));
    // Wheel on a non-overflowing strip is a no-op but stays captured.
    CHECK(bar.onMouseWheel(emptySpace, -1.0f));
    CHECK(bar.scrollOffsetForTest() == Catch::Approx(0.0f));
    // Points outside the strip never resolve to a tab.
    CHECK(bar.hitTest(PointF{-5.0f, bar.bounds().center().y}) == -1);
    CHECK(bar.hitTest(PointF{bar.bounds().center().x, bar.bounds().bottom + 5.0f}) == -1);
}

TEST_CASE("TabBar setTabs reveals the active tab and clamps stale scroll",
          "[ui][tabbar][overflow][v130]") {
    TabBarFixture fixture;
    std::string error;
    REQUIRE(fixture.initialize(&error));
    INFO("fixture error: " << error);
    TabBar& bar = fixture.bar();

    // Activating a tab that is far right must auto-scroll it into view
    // (new tab / Ctrl+Tab paths end in setTabs()).
    bar.setTabs(MakeTabs(25, 20));
    REQUIRE(bar.overflowForTest());
    CHECK(bar.scrollOffsetForTest() > 0.0f);
    const RectF activeTab = bar.tabRectForTest(20);
    CHECK(activeTab.left >= bar.bounds().left - 0.01f);
    CHECK(activeTab.right <= bar.tabAreaRightForTest() + 0.01f);

    // Switching back to the first tab returns the strip to the origin.
    bar.setTabs(MakeTabs(25, 0));
    CHECK(bar.scrollOffsetForTest() == Catch::Approx(0.0f));
    CHECK(bar.tabRectForTest(0).left >= bar.bounds().left - 0.01f);

    // Shrinking back below the overflow threshold resets the offset so the
    // strip never stays scrolled into empty space.
    bar.setTabs(MakeTabs(25, 24));
    CHECK(bar.scrollOffsetForTest() > 0.0f);
    bar.setTabs(MakeTabs(2, 0));
    CHECK_FALSE(bar.overflowForTest());
    CHECK(bar.scrollOffsetForTest() == Catch::Approx(0.0f));
    CHECK(bar.tabAreaRightForTest() == Catch::Approx(bar.bounds().right).margin(0.01f));
}

// ---------------------------------------------------------------------------
// v1.4.0 九次审查 UI-R9-02 / BR-76 / RAC-69 regression
// ---------------------------------------------------------------------------

TEST_CASE("TabBar setBounds recomputes overflow and clamps a stale scrollOffset",
          "[ui][tabbar][overflow][v140]") {
    TabBarFixture fixture;
    std::string error;
    REQUIRE(fixture.initialize(&error));
    INFO("fixture error: " << error);
    TabBar& bar = fixture.bar();
    bar.setTabs(MakeTabs(25, 0));
    REQUIRE(bar.overflowForTest());

    // Scroll to the very end, then widen the strip: the v1.3.0 setBounds() only
    // stored the rect, so the strip kept its old offset and painted an empty
    // band on the right after a window resize.
    for (int notch = 0; notch < 64 && bar.scrollOffsetForTest() < bar.maxScrollForTest();
         ++notch) {
        REQUIRE(bar.onMouseWheel(bar.bounds().center(), -1.0f));
    }
    REQUIRE(bar.scrollOffsetForTest() > 0.0f);
    bar.setBounds(RectF::FromXYWH(0.0f, 0.0f, 4000.0f, kStripHeight));
    CHECK_FALSE(bar.overflowForTest());
    CHECK(bar.scrollOffsetForTest() == Catch::Approx(0.0f));
    CHECK(bar.maxScrollForTest() == Catch::Approx(0.0f));
    CHECK(bar.tabAreaRightForTest() == Catch::Approx(bar.bounds().right).margin(0.01f));
    // The first tab is visible again (no right-hand hole).
    CHECK(bar.tabRectForTest(0).left >= bar.bounds().left - 0.01f);

    // Growing while still overflowing clamps to the *new* maxScroll().
    bar.setBounds(RectF::FromXYWH(0.0f, 0.0f, 1200.0f, kStripHeight));
    REQUIRE(bar.overflowForTest());
    for (int notch = 0; notch < 64 && bar.scrollOffsetForTest() < bar.maxScrollForTest();
         ++notch) {
        REQUIRE(bar.onMouseWheel(bar.bounds().center(), -1.0f));
    }
    REQUIRE(bar.scrollOffsetForTest() ==
            Catch::Approx(bar.maxScrollForTest()).margin(0.01f));
    bar.setBounds(RectF::FromXYWH(0.0f, 0.0f, 1400.0f, kStripHeight));
    REQUIRE(bar.overflowForTest());
    CHECK(bar.scrollOffsetForTest() <= bar.maxScrollForTest() + 0.01f);
    CHECK(bar.scrollOffsetForTest() ==
          Catch::Approx(bar.maxScrollForTest()).margin(0.01f));
    // Full paint pass still succeeds after the resizes.
    bar.paint(fixture.context());
}

TEST_CASE("TabBar overflow right-hand band is fully interactive including the 2 DIP gap",
          "[ui][tabbar][overflow][v140]") {
    TabBarFixture fixture;
    std::string error;
    REQUIRE(fixture.initialize(&error));
    INFO("fixture error: " << error);
    TabBar& bar = fixture.bar();
    bar.setTabs(MakeTabs(25, 0));
    REQUIRE(bar.overflowForTest());
    const RectF prev = bar.prevPageRectForTest();
    const RectF next = bar.nextPageRectForTest();
    const RectF allTabs = bar.allTabsDropdownRectForTest();
    REQUIRE_FALSE(prev.empty());
    REQUIRE_FALSE(next.empty());
    REQUIRE_FALSE(allTabs.empty());

    // The 2 DIP separator gap between ">" and "v" used to be a dead strip:
    // WM_NCHITTEST treated it as HTCAPTION and a click there dragged the window.
    const float gapLeft = next.right;
    const float gapRight = allTabs.left;
    REQUIRE(gapRight - gapLeft == Catch::Approx(2.0f).margin(0.01f));
    const float centerY = bar.bounds().center().y;
    CHECK(bar.isInteractive(PointF{gapLeft + 0.5f, centerY}));
    CHECK(bar.isInteractive(PointF{(gapLeft + gapRight) * 0.5f, centerY}));
    CHECK(bar.isInteractive(PointF{gapRight - 0.5f, centerY}));

    // Every point of the fixed control band is interactive (no dead pixels at
    // the strip edges either).
    const float bandLeft = bar.tabAreaRightForTest();
    const float bandRight = bar.bounds().right;
    CHECK(bandLeft == Catch::Approx(bandRight - TabBar::kOverflowControlsWidth).margin(0.01f));
    for (float x = bandLeft + 0.25f; x < bandRight; x += 1.0f) {
        CHECK(bar.isInteractive(PointF{x, centerY}));
    }
    CHECK(bar.isInteractive(PointF{bandRight - 0.25f, centerY}));
    // Points outside the strip are still not interactive.
    CHECK_FALSE(bar.isInteractive(PointF{bandLeft, bar.bounds().top - 4.0f}));
}

TEST_CASE("TabBar clears residual hover when the pointer leaves the strip",
          "[ui][tabbar][overflow][v140]") {
    TabBarFixture fixture;
    std::string error;
    REQUIRE(fixture.initialize(&error));
    INFO("fixture error: " << error);
    TabBar& bar = fixture.bar();
    bar.setTabs(MakeTabs(25, 0));
    REQUIRE(bar.overflowForTest());
    const RectF firstTab = bar.tabRectForTest(0);
    REQUIRE(bar.onMouseMove(firstTab.center()));
    CHECK(bar.hoveredIndex() == 0);

    // The host keeps forwarding moves; a move below the strip must clear every
    // hover flag instead of leaving the last tab/control lit.
    CHECK(bar.onMouseMove(PointF{firstTab.center().x, bar.bounds().bottom + 40.0f}));
    CHECK(bar.hoveredIndex() == -1);
    CHECK_FALSE(bar.onMouseMove(PointF{firstTab.center().x, bar.bounds().bottom + 40.0f}));
    // Same for the right-hand control band.
    CHECK(bar.onMouseMove(bar.allTabsDropdownRectForTest().center()));
    CHECK(bar.onMouseMove(PointF{-40.0f, bar.bounds().center().y}));
    CHECK(bar.hoveredIndex() == -1);
}

TEST_CASE("TabBar vertical drag out of the strip reaches onDetachTab",
          "[ui][tabbar][overflow][v140]") {
    TabBarFixture fixture;
    std::string error;
    REQUIRE(fixture.initialize(&error));
    INFO("fixture error: " << error);
    TabBar& bar = fixture.bar();
    bar.setTabs(MakeTabs(5, 0));
    REQUIRE_FALSE(bar.overflowForTest());

    int detachedIndex = -1;
    TabBar::Delegate delegate;
    delegate.onDetachTab = [&detachedIndex](int index, PointF) { detachedIndex = index; };
    bar.setDelegate(std::move(delegate));

    const RectF tab = bar.tabRectForTest(2);
    REQUIRE(bar.onMouseDown(tab.center(), MouseButton::Left));
    REQUIRE(bar.hasActiveDrag());
    // Pull straight down out of the strip: the forwarded out-of-bounds move must
    // accumulate dragMoved_ (v1.3.0 returned early because MainWindow only
    // forwarded in-bounds moves, so a vertical detach could never trigger).
    bar.onMouseMove(PointF{tab.center().x, bar.bounds().bottom + 6.0f});
    bar.onMouseMove(PointF{tab.center().x, bar.bounds().bottom + 60.0f});
    bar.onMouseUp(PointF{tab.center().x, bar.bounds().bottom + 60.0f}, MouseButton::Left);
    CHECK(detachedIndex == 2);
    CHECK_FALSE(bar.hasActiveDrag());
}
