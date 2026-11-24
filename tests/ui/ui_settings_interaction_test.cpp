// SPDX-License-Identifier: MIT
// v1.1.1 T3.2 (RAC-27 / FUNC-R5-02 / UI-R5-01) REAL interaction regression:
// the graphical Settings tab must route real mouse-down/up messages to the
// right page, switch, stepper and filtered row - the v1.1.0 P0 bug was that
// clicks never reached it at all.
//
// The tab records its hit regions while painting (single source of truth for
// paint + hit-test), so every case paints with the real FontManager/ThemeManager
// fixture and then synthesises real onMouseDown/onMouseUp calls at the exact
// control rectangles. Layout constants below mirror src/ui/SettingsTab.cpp
// v1.1.1 (kNavWidth/kHeaderHeight/kRowHeight/theme card geometry); a layout
// change fails these tests loudly, which is the intended regression gate.
#include <windows.h>

#include <string>
#include <vector>

#include "catch_amalgamated.hpp"
#include "ui/D2DContext.hpp"
#include "ui/SettingsTab.hpp"
#include "ui/UiWidgetKit.hpp"
#include "ui_interaction_support.hpp"

namespace {

using npide::ui::D2DContext;
using npide::ui::PointF;
using npide::ui::RectF;
using npide::ui::SettingsTab;
using npide::ui::UiWidgetKit;
using namespace npide::ui::test;  // NOLINT(google-build-using-namespace) - test-local helpers

// ---- layout mirror of src/ui/SettingsTab.cpp (v1.1.1) ----------------------
constexpr float kNavWidth = 188.0f;
constexpr float kHeaderHeight = 52.0f;
constexpr float kRowHeight = 44.0f;
constexpr float kThemeCardWidth = 206.0f;
constexpr float kThemeCardHeight = 128.0f;
constexpr float kPadding = 16.0f;

RectF ContentRect(const RectF& area) {
    return RectF::FromXYWH(
        area.left + kNavWidth + kPadding, area.top + kHeaderHeight + kPadding,
        (std::max)(80.0f, area.width() - kNavWidth - kPadding * 3.0f),
        (std::max)(80.0f, area.height() - kHeaderHeight - kPadding * 2.0f));
}

// Appearance page: section(34) -> theme card grid -> surface header(30) -> Mica
// row(44) -> overlay-scrollbar row(44).
float AppearanceRowTop(const RectF& content, std::size_t themeCount, int rowIndex) {
    const float cardRows = static_cast<float>((themeCount + 1) / 2);
    const float micaTop =
        content.top + 34.0f + cardRows * (kThemeCardHeight + 12.0f) + 16.0f + 30.0f;
    return micaTop + static_cast<float>(rowIndex) * kRowHeight;
}

// Editor page: section(34) -> font size slider row -> font family row ->
// Tab-size stepper row.
float EditorStepperRowTop(const RectF& content) {
    return content.top + 34.0f + kRowHeight * 2.0f;
}

RectF StepperRectFor(const RectF& content) {
    return RectF::FromXYWH(content.right - 180.0f, EditorStepperRowTop(content) + 8.0f, 150.0f,
                           kRowHeight - 12.0f);
}

PointF CenterOf(const RectF& rect) { return rect.center(); }

// A real click = the exact message sequence the host forwards: mouse-down then
// mouse-up at the same point.
bool ClickAt(SettingsTab& tab, PointF point) {
    const bool down = tab.onMouseDown(point);
    const bool up = tab.onMouseUp(point);
    return down || up;
}

class SettingsFixture {
public:
    bool initialize(std::string* error) {
        if (!services_.initialize(error)) return false;
        tab_.initialize(&services_.fonts(), &services_.theme(), nullptr);
        // Real D2D context when the session allows it; the paint path records
        // hit regions regardless and every draw helper is null-safe.
        (void)context_.initialize(owner_.hwnd(), nullptr);
        npide::AppSettings settings;
        settings.experimentalMica = false;
        settings.overlayScrollbars = false;
        settings.editor.tabSize = 4;
        settings.editor.fontSize = 12.0f;
        tab_.setSettings(settings, services_.theme().activeThemeName());
        return owner_.valid();
    }

    SettingsTab& tab() { return tab_; }
    D2DContext& context() { return context_; }
    std::size_t themeCount() { return services_.theme().availableThemes().size(); }

private:
    UiFontThemeFixture services_;
    HiddenOwnerWindow owner_;
    D2DContext context_;
    SettingsTab tab_;
};

}  // namespace

TEST_CASE("SettingsTab real mouse clicks switch all four navigation pages",
          "[ui][settings][interaction][v111]") {
    SettingsFixture fixture;
    std::string error;
    REQUIRE(fixture.initialize(&error));
    INFO("fixture error: " << error);

    const RectF area = RectF::FromXYWH(0.0f, 0.0f, 1200.0f, 900.0f);
    fixture.tab().paint(fixture.context(), area);
    REQUIRE(fixture.tab().activePage() == 0);

    for (int pageIndex = 1; pageIndex < 4; ++pageIndex) {
        const RectF navItem = fixture.tab().navItemRect(pageIndex);
        INFO("nav page " << pageIndex << " rect " << navItem.left << "," << navItem.top);
        REQUIRE_FALSE(navItem.empty());
        CHECK(ClickAt(fixture.tab(), CenterOf(navItem)));
        CHECK(fixture.tab().activePage() == pageIndex);
        // Each page needs a repaint before its content controls exist.
        fixture.tab().paint(fixture.context(), area);
    }
    // Back to the first page through a real click on nav item 0.
    CHECK(ClickAt(fixture.tab(), CenterOf(fixture.tab().navItemRect(0))));
    CHECK(fixture.tab().activePage() == 0);
}

TEST_CASE("SettingsTab switches toggle real settings and notify the delegate",
          "[ui][settings][interaction][v111]") {
    SettingsFixture fixture;
    std::string error;
    REQUIRE(fixture.initialize(&error));

    int changeNotifications = 0;
    npide::AppSettings lastNotified;
    SettingsTab::Delegate delegate;
    delegate.onChanged = [&](const npide::AppSettings& settings, const std::string&) {
        ++changeNotifications;
        lastNotified = settings;
    };
    fixture.tab().setDelegate(std::move(delegate));

    const RectF area = RectF::FromXYWH(0.0f, 0.0f, 1200.0f, 900.0f);
    fixture.tab().paint(fixture.context(), area);
    const RectF content = ContentRect(area);
    const std::size_t themeCount = fixture.themeCount();
    REQUIRE(themeCount >= 1);

    // ---- experimental Mica switch -------------------------------------
    const RectF micaRow =
        RectF::FromXYWH(content.left, AppearanceRowTop(content, themeCount, 0), content.width(),
                        kRowHeight);
    const RectF micaSwitch = UiWidgetKit::switchBox(micaRow);
    const bool micaBefore = fixture.tab().settingsForTest().experimentalMica;
    CHECK(ClickAt(fixture.tab(), CenterOf(micaSwitch)));
    CHECK(fixture.tab().settingsForTest().experimentalMica != micaBefore);
    CHECK(changeNotifications >= 1);
    CHECK(lastNotified.experimentalMica == fixture.tab().settingsForTest().experimentalMica);
    // Clicking again flips it back.
    CHECK(ClickAt(fixture.tab(), CenterOf(micaSwitch)));
    CHECK(fixture.tab().settingsForTest().experimentalMica == micaBefore);

    // ---- overlay scrollbar switch (next row) --------------------------
    fixture.tab().paint(fixture.context(), area);
    const RectF overlayRow =
        RectF::FromXYWH(content.left, AppearanceRowTop(content, themeCount, 1), content.width(),
                        kRowHeight);
    const RectF overlaySwitch = UiWidgetKit::switchBox(overlayRow);
    const bool overlayBefore = fixture.tab().settingsForTest().overlayScrollbars;
    CHECK(ClickAt(fixture.tab(), CenterOf(overlaySwitch)));
    CHECK(fixture.tab().settingsForTest().overlayScrollbars != overlayBefore);
}

TEST_CASE("SettingsTab Tab-size stepper responds and clamps to 1..16",
          "[ui][settings][interaction][v111]") {
    SettingsFixture fixture;
    std::string error;
    REQUIRE(fixture.initialize(&error));

    const RectF area = RectF::FromXYWH(0.0f, 0.0f, 1200.0f, 900.0f);
    // Navigate to the Editor page by real clicking nav item 1.
    fixture.tab().paint(fixture.context(), area);
    CHECK(ClickAt(fixture.tab(), CenterOf(fixture.tab().navItemRect(1))));
    REQUIRE(fixture.tab().activePage() == 1);
    fixture.tab().paint(fixture.context(), area);

    const RectF content = ContentRect(area);
    const RectF stepper = StepperRectFor(content);
    const RectF plus = UiWidgetKit::stepperRight(stepper);
    const RectF minus = UiWidgetKit::stepperLeft(stepper);

    const int before = fixture.tab().settingsForTest().editor.tabSize;
    CHECK(ClickAt(fixture.tab(), CenterOf(plus)));
    CHECK(fixture.tab().settingsForTest().editor.tabSize == before + 1);
    CHECK(ClickAt(fixture.tab(), CenterOf(minus)));
    CHECK(fixture.tab().settingsForTest().editor.tabSize == before);

    // Upper clamp: 16 stays 16 no matter how often "+" is clicked.
    npide::AppSettings settings = fixture.tab().settingsForTest();
    settings.editor.tabSize = 16;
    fixture.tab().setSettings(settings, "Notepad Light");
    fixture.tab().paint(fixture.context(), area);
    for (int click = 0; click < 3; ++click) {
        CHECK(ClickAt(fixture.tab(), CenterOf(plus)));
    }
    CHECK(fixture.tab().settingsForTest().editor.tabSize == 16);

    // Lower clamp: 1 stays 1.
    settings.editor.tabSize = 1;
    fixture.tab().setSettings(settings, "Notepad Light");
    fixture.tab().paint(fixture.context(), area);
    for (int click = 0; click < 3; ++click) {
        CHECK(ClickAt(fixture.tab(), CenterOf(minus)));
    }
    CHECK(fixture.tab().settingsForTest().editor.tabSize == 1);
}

TEST_CASE("SettingsTab filtered rows keep accurate hit positions",
          "[ui][settings][interaction][v111]") {
    SettingsFixture fixture;
    std::string error;
    REQUIRE(fixture.initialize(&error));

    const RectF area = RectF::FromXYWH(0.0f, 0.0f, 1200.0f, 900.0f);
    fixture.tab().paint(fixture.context(), area);
    const RectF content = ContentRect(area);
    const std::size_t themeCount = fixture.themeCount();
    const RectF micaRow =
        RectF::FromXYWH(content.left, AppearanceRowTop(content, themeCount, 0), content.width(),
                        kRowHeight);
    const RectF micaSwitch = UiWidgetKit::switchBox(micaRow);

    // v1.1.2 FUNC-R6-09: filtering is COMPACT. No theme card matches "Mica",
    // so the theme section/grid collapses and the Mica row moves directly under
    // the "渲染与表面" header (content.top + 30 DIP).
    fixture.tab().setFilterText("Mica");
    fixture.tab().paint(fixture.context(), area);
    const RectF compactMicaRow = RectF::FromXYWH(content.left, content.top + 30.0f,
                                                 content.width(), kRowHeight);
    const bool before = fixture.tab().settingsForTest().experimentalMica;
    CHECK(ClickAt(fixture.tab(), CenterOf(UiWidgetKit::switchBox(compactMicaRow))));
    CHECK(fixture.tab().settingsForTest().experimentalMica != before);

    // The overlay-scrollbar row is filtered out and occupies no slot: clicking
    // where it would sit (right below the Mica row) must not toggle anything.
    const bool overlayBefore = fixture.tab().settingsForTest().overlayScrollbars;
    const RectF compactOverlayRow = RectF::FromXYWH(content.left, content.top + 30.0f + kRowHeight,
                                                    content.width(), kRowHeight);
    (void)ClickAt(fixture.tab(), CenterOf(UiWidgetKit::switchBox(compactOverlayRow)));
    CHECK(fixture.tab().settingsForTest().overlayScrollbars == overlayBefore);
    const RectF overlayRow =
        RectF::FromXYWH(content.left, AppearanceRowTop(content, themeCount, 1), content.width(),
                        kRowHeight);

    // Clearing the filter restores both rows.
    fixture.tab().setFilterText("");
    fixture.tab().paint(fixture.context(), area);
    CHECK(ClickAt(fixture.tab(), CenterOf(UiWidgetKit::switchBox(overlayRow))));
    CHECK(fixture.tab().settingsForTest().overlayScrollbars != overlayBefore);
}

TEST_CASE("SettingsTab top bar, filter typing and font slider drag respond",
          "[ui][settings][interaction][v111]") {
    SettingsFixture fixture;
    std::string error;
    REQUIRE(fixture.initialize(&error));

    int openConfigClicks = 0;
    int fontChanges = 0;
    SettingsTab::Delegate delegate;
    delegate.onOpenConfigJson = [&] { ++openConfigClicks; };
    delegate.onChanged = [&](const npide::AppSettings&, const std::string&) { ++fontChanges; };
    fixture.tab().setDelegate(std::move(delegate));

    const RectF area = RectF::FromXYWH(0.0f, 0.0f, 1200.0f, 900.0f);
    fixture.tab().paint(fixture.context(), area);

    // ---- top bar: use the real hit regions recorded by paint() -----------
    // v1.1.2: never hard-code chrome geometry - hitRectForTest returns the
    // production hit-test rectangle recorded for that action.
    RectF openConfig{};
    REQUIRE(fixture.tab().hitRectForTest(2 /*ActionOpenConfigJson*/, &openConfig));
    CHECK_FALSE(openConfig.empty());
    CHECK(ClickAt(fixture.tab(), CenterOf(openConfig)));
    CHECK(openConfigClicks == 1);

    // ---- real filter typing: click the real filter hit rect, type "Mica" --
    RectF filterRect{};
    REQUIRE(fixture.tab().hitRectForTest(1 /*ActionFilter*/, &filterRect));
    CHECK_FALSE(filterRect.empty());
    CHECK(ClickAt(fixture.tab(), CenterOf(filterRect)));
    CHECK(fixture.tab().onChar(L'M'));
    CHECK(fixture.tab().onChar(L'i'));
    CHECK(fixture.tab().onChar(L'c'));
    CHECK(fixture.tab().onChar(L'a'));
    // Backspace is routed through onKeyDown(VK_BACK) and re-filters live.
    CHECK(fixture.tab().onKeyDown(VK_BACK));
    CHECK(fixture.tab().onChar(L'a'));
    fixture.tab().paint(fixture.context(), area);

    // v1.1.2 compact filtering: hidden rows no longer keep a layout slot, so
    // take the real Mica hit rect instead of assuming a y offset. The filtered
    // overlay row has no hit at all - proof that filtering is compact.
    RectF compactMicaRow{};
    REQUIRE(fixture.tab().hitRectForTest(502 /*ActionMica*/, &compactMicaRow));
    CHECK_FALSE(compactMicaRow.empty());
    const bool micaBefore = fixture.tab().settingsForTest().experimentalMica;
    CHECK(ClickAt(fixture.tab(), CenterOf(UiWidgetKit::switchBox(compactMicaRow))));
    CHECK(fixture.tab().settingsForTest().experimentalMica != micaBefore);
    const bool overlayBefore = fixture.tab().settingsForTest().overlayScrollbars;
    RectF filteredOverlay{};
    CHECK_FALSE(fixture.tab().hitRectForTest(403 /*ActionOverlayScrollbars*/, &filteredOverlay));
    CHECK(fixture.tab().settingsForTest().overlayScrollbars == overlayBefore);

    // ---- font-size slider: press + drag right updates the setting --------
    fixture.tab().setFilterText("");
    fixture.tab().paint(fixture.context(), area);
    CHECK(ClickAt(fixture.tab(), CenterOf(fixture.tab().navItemRect(1))));
    REQUIRE(fixture.tab().activePage() == 1);
    fixture.tab().paint(fixture.context(), area);

    RectF sliderRow{};
    REQUIRE(fixture.tab().hitRectForTest(400 /*ActionFontSlider*/, &sliderRow));
    CHECK_FALSE(sliderRow.empty());
    const RectF track = UiWidgetKit::sliderTrack(sliderRow);
    const float beforeSize = fixture.tab().settingsForTest().editor.fontSize;
    CHECK(fixture.tab().onMouseDown(PointF{track.left + 4.0f, sliderRow.center().y}));
    const float pressedSize = fixture.tab().settingsForTest().editor.fontSize;
    CHECK(pressedSize <= beforeSize);
    CHECK(fixture.tab().onMouseMove(PointF{track.right - 4.0f, sliderRow.center().y}));
    const float draggedSize = fixture.tab().settingsForTest().editor.fontSize;
    CHECK(draggedSize > pressedSize);
    CHECK(draggedSize >= 8.0f);
    CHECK(draggedSize <= 28.0f);
    CHECK(fixture.tab().onMouseUp(PointF{track.right - 4.0f, sliderRow.center().y}));
    CHECK(fontChanges >= 1);
}

TEST_CASE("SettingsTab wheel scrolling clamps to the content bounds",
          "[ui][settings][interaction][v111]") {
    SettingsFixture fixture;
    std::string error;
    REQUIRE(fixture.initialize(&error));

    // Small viewport guarantees the Appearance page is taller than the viewport.
    const RectF area = RectF::FromXYWH(0.0f, 0.0f, 1000.0f, 420.0f);
    fixture.tab().paint(fixture.context(), area);
    const float maxScroll = fixture.tab().maxScrollForTest();
    INFO("maxScroll=" << maxScroll << " offset=" << fixture.tab().scrollOffsetForTest());
    REQUIRE(maxScroll > 0.0f);
    CHECK(fixture.tab().scrollOffsetForTest() == 0.0f);

    // Wheel down hard: clamped exactly to the maximum scroll offset.
    CHECK(fixture.tab().onMouseWheel(PointF{500.0f, 300.0f}, -1000.0f));
    CHECK(fixture.tab().scrollOffsetForTest() <= maxScroll);
    CHECK(fixture.tab().scrollOffsetForTest() == maxScroll);
    fixture.tab().paint(fixture.context(), area);
    CHECK(fixture.tab().scrollOffsetForTest() == fixture.tab().maxScrollForTest());

    // Wheel up hard: clamped back to zero (never a negative scroll offset).
    CHECK(fixture.tab().onMouseWheel(PointF{500.0f, 300.0f}, 1000.0f));
    CHECK(fixture.tab().scrollOffsetForTest() == 0.0f);
}
