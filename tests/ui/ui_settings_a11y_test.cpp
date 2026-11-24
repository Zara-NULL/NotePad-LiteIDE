// SPDX-License-Identifier: MIT
// v1.1.2 T3.1 regression (RAC-38 / FUNC-R6-07..09 / UI-R6-02): Settings-tab
// accessibility and robustness with REAL input routing:
//   * Tab / Down traverse every recorded hit action (no 0..5 -> 6 -> 0 dead
//     loop; body controls are actually reachable);
//   * right click on the font slider / Tab stepper has no side effect;
//   * pressing the slider and releasing the mouse outside the content rect ends
//     the drag and never "sticks" to later mouse moves;
//   * keyword filtering is case-insensitive and compact (filtered-out rows no
//     longer keep their layout slot);
//   * the font dropdown never overwrites a custom font family;
//   * the Release build preset fires the delegate and updates the preset state.
//
// The tab records hits while painting, so each scenario paints with the real
// FontManager/ThemeManager fixture first. Layout constants mirror
// src/ui/SettingsTab.cpp (v1.1.2).
#include <windows.h>

#include <algorithm>
#include <set>
#include <string>
#include <vector>

#include "catch_amalgamated.hpp"
#include "ui/D2DContext.hpp"
#include "ui/SettingsTab.hpp"
#include "ui/UiTypes.hpp"
#include "ui/UiWidgetKit.hpp"
#include "ui_interaction_support.hpp"

namespace {

using npide::AppSettings;
using npide::ui::D2DContext;
using npide::ui::MouseButton;
using npide::ui::PointF;
using npide::ui::RectF;
using npide::ui::SettingsTab;
using npide::ui::UiWidgetKit;
using namespace npide::ui::test;  // NOLINT(google-build-using-namespace) - test-local helpers

PointF CenterOf(const RectF& rect) { return rect.center(); }

bool ClickLeft(SettingsTab& tab, PointF point) {
    const bool down = tab.onMouseDown(point, MouseButton::Left);
    const bool up = tab.onMouseUp(point);
    return down || up;
}

bool IsChromeAction(int action) {
    return action == 1 /*filter*/ || action == 2 /*open config.json*/ ||
           (action >= 100 && action <= 103) /*navigation*/;
}

class SettingsFixture {
public:
    bool initialize(std::string* error) {
        if (!services_.initialize(error)) return false;
        tab_.initialize(&services_.fonts(), &services_.theme(), nullptr);
        (void)context_.initialize(owner_.hwnd(), nullptr);
        AppSettings settings;
        settings.experimentalMica = false;
        settings.overlayScrollbars = false;
        settings.editor.tabSize = 4;
        settings.editor.fontSize = 12.0f;
        settings.editor.fontFamily = "Cascadia Mono";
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

// Paints the tab and returns the number of recorded hits.
int Paint(SettingsFixture& fixture, const RectF& area) {
    fixture.tab().paint(fixture.context(), area);
    return fixture.tab().visibleHitCountForTest();
}

void NavigateTo(SettingsFixture& fixture, const RectF& area, int page) {
    Paint(fixture, area);
    REQUIRE_FALSE(fixture.tab().navItemRect(page).empty());
    CHECK(ClickLeft(fixture.tab(), CenterOf(fixture.tab().navItemRect(page))));
    REQUIRE(fixture.tab().activePage() == page);
    Paint(fixture, area);
}

}  // namespace

TEST_CASE("SettingsTab Tab and Down traversal reaches every recorded action",
          "[ui][settings][a11y][v112]") {
    SettingsFixture fixture;
    std::string error;
    REQUIRE(fixture.initialize(&error));
    INFO("fixture error: " << error);
    const RectF area = RectF::FromXYWH(0.0f, 0.0f, 1200.0f, 900.0f);
    const int totalHits = Paint(fixture, area);
    REQUIRE(totalHits >= 12);

    SECTION("Tab visits every hit exactly once per cycle and reaches body controls") {
        std::vector<int> sequence;
        sequence.reserve(static_cast<std::size_t>(totalHits));
        bool reachedBody = false;
        for (int press = 0; press < totalHits; ++press) {
            CHECK(fixture.tab().onKeyDown(VK_TAB));
            const int action = fixture.tab().focusActionForTest();
            sequence.push_back(action);
            if (!IsChromeAction(action) && action != 0) reachedBody = true;
        }
        std::set<int> distinct(sequence.begin(), sequence.end());
        INFO("sequence size=" << sequence.size() << " distinct=" << distinct.size()
                              << " totalHits=" << totalHits);
        // The v1.1.0 bug cycled only the 6 chrome hits (0..5 -> 6 -> 0). A full
        // cycle must visit all recorded actions, body controls included.
        CHECK(static_cast<int>(distinct.size()) == totalHits);
        CHECK(reachedBody);
        // Body controls are reachable within the first few presses (not after a
        // dead loop): chrome is 6 hits, the 7th Tab must land on content.
        const std::size_t firstBody =
            static_cast<std::size_t>(std::find_if(sequence.begin(), sequence.end(),
                                                  [](int action) {
                                                      return !IsChromeAction(action) && action != 0;
                                                  }) -
                                     sequence.begin());
        CHECK(firstBody < sequence.size());
        CHECK(firstBody <= 8);
    }

    SECTION("Down on the Editor page also reaches body controls") {
        NavigateTo(fixture, area, 1 /*Editor*/);
        const int hits = fixture.tab().visibleHitCountForTest();
        REQUIRE(hits >= 8);
        bool reachedBody = false;
        for (int press = 0; press < hits; ++press) {
            CHECK(fixture.tab().onKeyDown(VK_DOWN));
            const int action = fixture.tab().focusActionForTest();
            if (!IsChromeAction(action) && action != 0) reachedBody = true;
        }
        CHECK(reachedBody);
        CHECK(fixture.tab().focusActionForTest() != 0);
    }
}

TEST_CASE("SettingsTab right clicks never change slider or stepper values",
          "[ui][settings][a11y][v112]") {
    SettingsFixture fixture;
    std::string error;
    REQUIRE(fixture.initialize(&error));
    const RectF area = RectF::FromXYWH(0.0f, 0.0f, 1200.0f, 900.0f);
    NavigateTo(fixture, area, 1 /*Editor*/);
    RectF sliderRow{};
    REQUIRE(fixture.tab().hitRectForTest(400 /*ActionFontSlider*/, &sliderRow));
    RectF stepper{};
    REQUIRE(fixture.tab().hitRectForTest(401 /*ActionTabStepper*/, &stepper));
    CHECK_FALSE(sliderRow.empty());
    CHECK_FALSE(stepper.empty());

    const float fontBefore = fixture.tab().settingsForTest().editor.fontSize;
    const int tabBefore = fixture.tab().settingsForTest().editor.tabSize;

    // Right click on the slider track: no value change, no drag state. The
    // return value only reports whether the click landed on a hit region; the
    // contract that matters is "no side effect".
    (void)fixture.tab().onMouseDown(CenterOf(sliderRow), MouseButton::Right);
    CHECK_FALSE(fixture.tab().sliderDraggingForTest());
    CHECK(fixture.tab().settingsForTest().editor.fontSize == fontBefore);

    // Right click on both stepper halves: no tab-size change.
    (void)fixture.tab().onMouseDown(CenterOf(UiWidgetKit::stepperLeft(stepper)),
                                    MouseButton::Right);
    (void)fixture.tab().onMouseDown(CenterOf(UiWidgetKit::stepperRight(stepper)),
                                    MouseButton::Right);
    CHECK(fixture.tab().settingsForTest().editor.tabSize == tabBefore);

    // A normal left click still works afterwards (no broken state).
    CHECK(ClickLeft(fixture.tab(), CenterOf(UiWidgetKit::stepperRight(stepper))));
    CHECK(fixture.tab().settingsForTest().editor.tabSize == tabBefore + 1);
}

TEST_CASE("SettingsTab slider drag released outside the content does not stick",
          "[ui][settings][a11y][v112]") {
    SettingsFixture fixture;
    std::string error;
    REQUIRE(fixture.initialize(&error));
    const RectF area = RectF::FromXYWH(0.0f, 0.0f, 1200.0f, 900.0f);
    NavigateTo(fixture, area, 1 /*Editor*/);
    RectF sliderRow{};
    REQUIRE(fixture.tab().hitRectForTest(400 /*ActionFontSlider*/, &sliderRow));
    CHECK_FALSE(sliderRow.empty());
    const RectF track = UiWidgetKit::sliderTrack(sliderRow);

    const float before = fixture.tab().settingsForTest().editor.fontSize;
    CHECK(fixture.tab().onMouseDown(PointF{track.left + 4.0f, sliderRow.center().y},
                                    MouseButton::Left));
    CHECK(fixture.tab().sliderDraggingForTest());
    const float pressed = fixture.tab().settingsForTest().editor.fontSize;
    CHECK(pressed <= before);

    // Drag far outside the content rect (below/right of the whole tab).
    const PointF outside{area.right + 400.0f, area.bottom + 400.0f};
    (void)fixture.tab().onMouseMove(outside);
    const float whileOutside = fixture.tab().settingsForTest().editor.fontSize;
    CHECK(whileOutside >= 8.0f);
    CHECK(whileOutside <= 28.0f);

    CHECK(fixture.tab().onMouseUp(outside));
    CHECK_FALSE(fixture.tab().sliderDraggingForTest());
    const float afterRelease = fixture.tab().settingsForTest().editor.fontSize;

    // Moving the mouse afterwards must not keep dragging the slider.
    (void)fixture.tab().onMouseMove(PointF{track.left + track.width() * 0.2f,
                                           sliderRow.center().y});
    CHECK(fixture.tab().settingsForTest().editor.fontSize == afterRelease);
    CHECK_FALSE(fixture.tab().sliderDraggingForTest());

    // A fresh press still starts a normal drag (state fully released).
    CHECK(fixture.tab().onMouseDown(CenterOf(track), MouseButton::Left));
    CHECK(fixture.tab().sliderDraggingForTest());
    CHECK(fixture.tab().onMouseUp(CenterOf(track)));
    CHECK_FALSE(fixture.tab().sliderDraggingForTest());
}

TEST_CASE("SettingsTab filtering is case-insensitive and compact",
          "[ui][settings][a11y][v112]") {
    SettingsFixture fixture;
    std::string error;
    REQUIRE(fixture.initialize(&error));
    // Small viewport so that filtering must shrink the content height.
    const RectF area = RectF::FromXYWH(0.0f, 0.0f, 1000.0f, 420.0f);
    const int unfilteredHits = Paint(fixture, area);
    const float unfilteredMaxScroll = fixture.tab().maxScrollForTest();
    INFO("unfiltered hits=" << unfilteredHits << " maxScroll=" << unfilteredMaxScroll);
    REQUIRE(unfilteredMaxScroll > 0.0f);  // the Appearance page is taller than the viewport

    // lower-case "mica" must match the upper-case Mica label.
    fixture.tab().setFilterText("mica");
    const int lowerHits = Paint(fixture, area);
    const float lowerMaxScroll = fixture.tab().maxScrollForTest();
    CHECK(lowerHits < unfilteredHits);
    CHECK(lowerHits >= 6);  // chrome hits are always present
    CHECK(lowerMaxScroll == 0.0f);  // compact: hidden rows no longer take space

    // Upper-case "MICA" behaves identically.
    fixture.tab().setFilterText("MICA");
    const int upperHits = Paint(fixture, area);
    CHECK(upperHits == lowerHits);
    CHECK(fixture.tab().maxScrollForTest() == 0.0f);

    // The filtered Mica row is still clickable; its compacted position comes
    // from the real recorded hit region (hidden rows keep no slot).
    RectF micaRow{};
    REQUIRE(fixture.tab().hitRectForTest(502 /*ActionMica*/, &micaRow));
    CHECK_FALSE(micaRow.empty());
    RectF filteredOverlay{};
    CHECK_FALSE(fixture.tab().hitRectForTest(403 /*ActionOverlayScrollbars*/, &filteredOverlay));
    const bool micaBefore = fixture.tab().settingsForTest().experimentalMica;
    CHECK(ClickLeft(fixture.tab(), CenterOf(UiWidgetKit::switchBox(micaRow))));
    CHECK(fixture.tab().settingsForTest().experimentalMica != micaBefore);

    // "LSP" (upper-case) must match the Intelligence page label and "lsp" too.
    fixture.tab().setFilterText("");
    NavigateTo(fixture, RectF::FromXYWH(0.0f, 0.0f, 1200.0f, 900.0f), 2 /*Intelligence*/);
    const int intelligenceHits = fixture.tab().visibleHitCountForTest();
    REQUIRE(intelligenceHits > 6);
    fixture.tab().setFilterText("lsp");
    const int lspLower = Paint(fixture, RectF::FromXYWH(0.0f, 0.0f, 1200.0f, 900.0f));
    fixture.tab().setFilterText("LSP");
    const int lspUpper = Paint(fixture, RectF::FromXYWH(0.0f, 0.0f, 1200.0f, 900.0f));
    INFO("intelligence hits=" << intelligenceHits << " lspLower=" << lspLower
                              << " lspUpper=" << lspUpper);
    CHECK(lspLower == lspUpper);
    CHECK(lspLower >= 7);  // chrome + at least one LSP row
    CHECK(lspLower < intelligenceHits);
}

TEST_CASE("SettingsTab font dropdown never loses a custom font family",
          "[ui][settings][a11y][v112]") {
    SettingsFixture fixture;
    std::string error;
    REQUIRE(fixture.initialize(&error));
    const RectF area = RectF::FromXYWH(0.0f, 0.0f, 1200.0f, 900.0f);

    AppSettings settings = fixture.tab().settingsForTest();
    settings.editor.fontFamily = "My Custom Coding Font";
    fixture.tab().setSettings(settings, "Notepad Light");
    NavigateTo(fixture, area, 1 /*Editor*/);

    // Changing an unrelated setting must not reset the custom family.
    fixture.tab().setFilterText("");
    NavigateTo(fixture, area, 0 /*Appearance*/);
    RectF micaRow{};
    REQUIRE(fixture.tab().hitRectForTest(502 /*ActionMica*/, &micaRow));
    (void)ClickLeft(fixture.tab(), CenterOf(UiWidgetKit::switchBox(micaRow)));
    CHECK(fixture.tab().settingsForTest().editor.fontFamily == "My Custom Coding Font");

    // v1.3.0 BR-57: a mouse click on the dropdown now asks the host for the real
    // enumerated popup (it must never blind-cycle the family), and the request
    // carries the DirectWrite model with the custom family pinned to the top.
    SettingsTab::Delegate delegate;
    int dropdownRequests = 0;
    RectF requestedAnchor{};
    std::vector<std::string> requestedChoices;
    std::string requestedCurrent;
    delegate.onRequestFontDropdown = [&](RectF anchor, const std::vector<std::string>& choices,
                                         const std::string& current) {
        ++dropdownRequests;
        requestedAnchor = anchor;
        requestedChoices = choices;
        requestedCurrent = current;
    };
    fixture.tab().setDelegate(std::move(delegate));
    NavigateTo(fixture, area, 1 /*Editor*/);
    RectF fontRow{};
    REQUIRE(fixture.tab().hitRectForTest(402 /*ActionFontDropdown*/, &fontRow));
    CHECK_FALSE(fontRow.empty());
    CHECK(ClickLeft(fixture.tab(), CenterOf(fontRow)));
    CHECK(dropdownRequests == 1);
    CHECK(requestedCurrent == "My Custom Coding Font");
    CHECK_FALSE(requestedAnchor.empty());
    REQUIRE_FALSE(requestedChoices.empty());
    // The custom family is pinned as the first selectable entry (never dropped).
    CHECK(requestedChoices.front() == "My Custom Coding Font");
    CHECK(fixture.tab().settingsForTest().editor.fontFamily == "My Custom Coding Font");

    // The keyboard Left/Right fallback still walks the same model and always
    // returns to the remembered custom family (accessibility must not regress).
    // The model size depends on the machine's installed monospace fonts, so
    // walk one full cycle plus margin.
    bool returnedToCustom = false;
    const int walkSteps = static_cast<int>(requestedChoices.size()) + 4;
    for (int press = 0; press < walkSteps; ++press) {
        CHECK(fixture.tab().onKeyDown(VK_RIGHT));
        const std::string current = fixture.tab().settingsForTest().editor.fontFamily;
        INFO("press " << press << " fontFamily=" << current);
        CHECK_FALSE(current.empty());
        if (current == "My Custom Coding Font") {
            returnedToCustom = true;
            break;
        }
    }
    CHECK(returnedToCustom);
}

TEST_CASE("SettingsTab Release preset fires the delegate and updates the preset state",
          "[ui][settings][a11y][v112]") {
    SettingsFixture fixture;
    std::string error;
    REQUIRE(fixture.initialize(&error));
    int presetCalls = 0;
    bool lastPresetDebug = true;
    SettingsTab::Delegate delegate;
    delegate.onBuildPresetChanged = [&](bool debug) {
        ++presetCalls;
        lastPresetDebug = debug;
    };
    fixture.tab().setDelegate(std::move(delegate));
    CHECK(fixture.tab().buildDebugPreset());  // default is Debug

    const RectF area = RectF::FromXYWH(0.0f, 0.0f, 1200.0f, 900.0f);
    NavigateTo(fixture, area, 3 /*Toolchain*/);
    RectF releaseButton{};
    REQUIRE(fixture.tab().hitRectForTest(501 /*ActionBuildRelease*/, &releaseButton));
    CHECK_FALSE(releaseButton.empty());
    CHECK(ClickLeft(fixture.tab(), CenterOf(releaseButton)));
    INFO("presetCalls=" << presetCalls << " lastPresetDebug=" << lastPresetDebug);
    CHECK(presetCalls == 1);
    CHECK_FALSE(lastPresetDebug);
    CHECK_FALSE(fixture.tab().buildDebugPreset());
}
