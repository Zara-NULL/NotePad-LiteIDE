// SPDX-License-Identifier: MIT
// v1.2.0 T3.1 regression (RAC-47 / UI-R7-01 / UI-R7-02):
//   * keyboard shortcuts: Alt+Up / Alt+Down / Alt+Z / F12 / Shift+F12 are
//     registered business accelerators while Alt+F4 / Alt+Space / Alt+Tab stay
//     with DefWindowProc (the MainWindow WM_SYSKEYDOWN fix must not swallow the
//     OS shortcuts); F10 is the menu-bar key and is not a CommandController
//     business chord;
//   * the status-bar selectors open their popup with OpenTrigger::LeftClick:
//     the mouse-up that opened the menu must not dismiss it, a keyboard
//     selection then works, and a keyboard-opened menu accepts its first click;
//   * Settings-tab right clicks have no side effects and a slider drag released
//     outside the content area never sticks.
//
// Real `ThemedPopupMenu::show()` nested-loop messages are used (showForCapture
// is forbidden). A PopupWatchdog guarantees the popup can never hang the suite.
#include <windows.h>

#include <chrono>
#include <string>
#include <thread>
#include <vector>

#include "catch_amalgamated.hpp"
#include "ui/CommandController.hpp"
#include "ui/MainWindow.hpp"
#include "ui/D2DContext.hpp"
#include "ui/SettingsTab.hpp"
#include "ui/ThemedPopupMenu.hpp"
#include "ui/UiTypes.hpp"
#include "ui/UiWidgetKit.hpp"
#include "ui_interaction_support.hpp"

namespace {

using npide::ui::Command;
using npide::ui::CommandController;
using npide::ui::D2DContext;
using npide::ui::KeyChord;
using npide::ui::MouseButton;
using npide::ui::PointF;
using npide::ui::RectF;
using npide::ui::SettingsTab;
using npide::ui::ThemedMenuItem;
using npide::ui::ThemedPopupMenu;
using npide::ui::UiWidgetKit;
using namespace npide::ui::test;  // NOLINT(google-build-using-namespace) - test-local helpers

KeyChord Chord(UINT key, bool ctrl = false, bool shift = false, bool alt = false) {
    KeyChord chord;
    chord.virtualKey = key;
    chord.ctrl = ctrl;
    chord.shift = shift;
    chord.alt = alt;
    return chord;
}

ThemedMenuItem Command(const wchar_t* label, UINT id, bool enabled = true) {
    ThemedMenuItem item;
    item.label = label;
    item.id = id;
    item.enabled = enabled;
    return item;
}

ThemedMenuItem Separator() {
    ThemedMenuItem item;
    item.separator = true;
    return item;
}

// Status-bar like selector: [UTF-8][sep][UTF-16 LE][sep][GB18030]
std::vector<ThemedMenuItem> StatusBarItems() {
    return {Command(L"UTF-8", 101), Separator(), Command(L"UTF-16 LE", 102), Separator(),
            Command(L"GB18030", 103)};
}

constexpr double kPaddingDip = 6.0;
constexpr double kRowHeightDip = 26.0;
constexpr double kSeparatorHeightDip = 9.0;

LPARAM PointAtRowCenter(HWND popup, const std::vector<ThemedMenuItem>& items,
                        std::size_t rowIndex) {
    const UINT dpi = ::GetDpiForWindow(popup);
    const double scale = (dpi == 0 ? 96.0 : static_cast<double>(dpi)) / 96.0;
    RECT client{};
    ::GetClientRect(popup, &client);
    double top = kPaddingDip;
    for (std::size_t index = 0; index < items.size() && index < rowIndex; ++index) {
        top += items[index].separator ? kSeparatorHeightDip : kRowHeightDip;
    }
    const double height = items[rowIndex].separator ? kSeparatorHeightDip : kRowHeightDip;
    return MAKELPARAM(client.right / 2,
                      static_cast<int>((top + height * 0.5) * scale));
}

struct MenuOutcome {
    UINT id = 0;
    double elapsedMs = 0.0;
    bool found = false;
    bool safetyValve = false;
    bool aliveAfterOpeningRelease = false;
};

MenuOutcome ShowMenu(ThemedPopupMenu& menu, HWND owner,
                     const std::vector<ThemedMenuItem>& items,
                     ThemedPopupMenu::OpenTrigger trigger,
                     const std::function<void(HWND)>& driver) {
    MenuOutcome outcome;
    const DWORD mainThreadId = ::GetCurrentThreadId();
    std::thread worker([&] {
        const HWND popup = FindThemedPopupWindow(std::chrono::seconds(3));
        if (popup == nullptr) {
            outcome.safetyValve = true;
            PostThreadQuit(mainThreadId);
            return;
        }
        outcome.found = true;
        PopupWatchdog watchdog(popup, mainThreadId);
        std::this_thread::sleep_for(std::chrono::milliseconds(60));
        driver(popup);
        watchdog.Disarm();
    });
    const auto start = std::chrono::steady_clock::now();
    outcome.id = menu.show(owner, items, POINT{140, 140}, false, trigger);
    outcome.elapsedMs =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start)
            .count();
    worker.join();
    if (outcome.safetyValve) DrainThreadMessages();
    return outcome;
}

void SendKey(HWND popup, WPARAM key) { ::SendMessageW(popup, WM_KEYDOWN, key, 0); }

void SendClick(HWND popup, LPARAM point) {
    ::SendMessageW(popup, WM_MOUSEMOVE, 0, point);
    ::SendMessageW(popup, WM_LBUTTONDOWN, MK_LBUTTON, point);
    ::SendMessageW(popup, WM_LBUTTONUP, 0, point);
}

// ---- settings fixture (same real services as ui_settings_*_test.cpp) ------
class SettingsFixture {
public:
    bool initialize(std::string* error) {
        if (!services_.initialize(error)) return false;
        tab_.initialize(&services_.fonts(), &services_.theme(), nullptr);
        (void)context_.initialize(owner_.hwnd(), nullptr);
        npide::AppSettings settings;
        settings.editor.tabSize = 4;
        settings.editor.fontSize = 12.0f;
        settings.editor.fontFamily = "Cascadia Mono";
        tab_.setSettings(settings, services_.theme().activeThemeName());
        return owner_.valid();
    }
    SettingsTab& tab() { return tab_; }
    D2DContext& context() { return context_; }

private:
    UiFontThemeFixture services_;
    HiddenOwnerWindow owner_;
    D2DContext context_;
    SettingsTab tab_;
};

}  // namespace

TEST_CASE("Default shortcut table keeps business Alt chords and OS Alt chords apart",
          "[ui][hotkeys][shortcuts][v120]") {
    CommandController controller;
    controller.installDefaultShortcuts();

    // Alt business keys must be real accelerators (UI-R7-02 regression).
    CHECK(controller.lookupShortcut(Chord(VK_UP, false, false, true)) == Command::MoveLineUp);
    CHECK(controller.lookupShortcut(Chord(VK_DOWN, false, false, true)) == Command::MoveLineDown);
    CHECK(controller.lookupShortcut(Chord('Z', false, false, true)) == Command::ToggleWordWrap);
    CHECK(controller.lookupShortcut(Chord(VK_F12, false, false, false)) ==
          Command::GoToDefinition);
    CHECK(controller.lookupShortcut(Chord(VK_F12, false, true, false)) ==
          Command::FindReferences);

    // The WM_SYSKEYDOWN handler must let DefWindowProc own these OS shortcuts;
    // they may never be bound to a business command (Alt+F4 closes the window).
    CHECK(controller.lookupShortcut(Chord(VK_F4, false, false, true)) == Command::None);
    CHECK(controller.lookupShortcut(Chord(VK_SPACE, false, false, true)) == Command::None);
    CHECK(controller.lookupShortcut(Chord(VK_TAB, false, false, true)) == Command::None);
    // F10 (menu bar key) is routed by MainWindow, not a CommandController chord.
    CHECK(controller.lookupShortcut(Chord(VK_F10, false, false, false)) == Command::None);
    // Every registered Alt chord is a business command that is really bound.
    for (const npide::ui::ShortcutEntry& entry : controller.shortcuts()) {
        if (!entry.chord.alt) continue;
        INFO("alt chord vk=" << entry.chord.virtualKey);
        CHECK(entry.command != Command::None);
        CHECK(entry.chord.virtualKey != VK_F4);
    }
}

TEST_CASE("WM_SYSKEYDOWN routing keeps OS Alt shortcuts and business Alt keys apart",
          "[ui][hotkeys][syskey][v120]") {
    // MainWindow::RouteSystemKeyForTest is the pure classifier used by
    // WM_SYSKEYDOWN (v1.2.0 UI-R7-02 fix): true => DefWindowProc (OS), false =>
    // application command router.
    using npide::ui::MainWindow;

    // True OS system shortcuts (Alt+F4 closes the window, Alt+Space system menu,
    // Alt+Tab task switcher).
    CHECK(MainWindow::RouteSystemKeyForTest(VK_F4, true));
    CHECK(MainWindow::RouteSystemKeyForTest(VK_SPACE, true));
    CHECK(MainWindow::RouteSystemKeyForTest(VK_TAB, true));

    // Business Alt keys must reach the command router (Alt+Up/Down/Z).
    CHECK_FALSE(MainWindow::RouteSystemKeyForTest(VK_UP, true));
    CHECK_FALSE(MainWindow::RouteSystemKeyForTest(VK_DOWN, true));
    CHECK_FALSE(MainWindow::RouteSystemKeyForTest('Z', true));
    // F10 opens the menu bar from the keyboard (not an OS shortcut).
    CHECK_FALSE(MainWindow::RouteSystemKeyForTest(VK_F10, false));
    CHECK_FALSE(MainWindow::RouteSystemKeyForTest(VK_F10, true));
    // A plain (non-Alt) F4 is a normal application key.
    CHECK_FALSE(MainWindow::RouteSystemKeyForTest(VK_F4, false));
}

TEST_CASE("Status bar LeftClick popup ignores the opening release", "[ui][hotkeys][popup][v120]") {
    UiFontThemeFixture services;
    std::string error;
    REQUIRE(services.initialize(&error));
    HiddenOwnerWindow owner;
    REQUIRE(owner.valid());
    ThemedPopupMenu menu;
    menu.initialize(&services.fonts(), &services.theme(), nullptr);
    REQUIRE(menu.initialized());
    const std::vector<ThemedMenuItem> items = StatusBarItems();

    const MenuOutcome outcome =
        ShowMenu(menu, owner.hwnd(), items, ThemedPopupMenu::OpenTrigger::LeftClick,
                 [&items](HWND popup) {
                     ::SendMessageW(popup, WM_LBUTTONUP, 0, PointAtRowCenter(popup, items, 0));
                     // The opening release must not dismiss the menu; then a real
                     // keyboard selection picks the first command.
                     SendKey(popup, VK_RETURN);
                 });
    INFO("found=" << outcome.found << " elapsed=" << outcome.elapsedMs << " id=" << outcome.id);
    REQUIRE(outcome.found);
    CHECK(outcome.elapsedMs > 30.0);
    CHECK(outcome.id == 101);
}

TEST_CASE("Keyboard-opened popup accepts its first left click", "[ui][hotkeys][popup][v120]") {
    UiFontThemeFixture services;
    std::string error;
    REQUIRE(services.initialize(&error));
    HiddenOwnerWindow owner;
    REQUIRE(owner.valid());
    ThemedPopupMenu menu;
    menu.initialize(&services.fonts(), &services.theme(), nullptr);
    REQUIRE(menu.initialized());
    const std::vector<ThemedMenuItem> items = StatusBarItems();

    const MenuOutcome outcome =
        ShowMenu(menu, owner.hwnd(), items, ThemedPopupMenu::OpenTrigger::Keyboard,
                 [&items](HWND popup) { SendClick(popup, PointAtRowCenter(popup, items, 2)); });
    INFO("elapsed=" << outcome.elapsedMs << " id=" << outcome.id);
    REQUIRE(outcome.found);
    CHECK(outcome.id == 102);  // first click is not swallowed; separator skipped
}

TEST_CASE("SettingsTab right clicks and out-of-bounds releases have no side effects",
          "[ui][hotkeys][settings][v120]") {
    SettingsFixture fixture;
    std::string error;
    REQUIRE(fixture.initialize(&error));
    const RectF area = RectF::FromXYWH(0.0f, 0.0f, 1200.0f, 900.0f);
    // Editor page holds the font-size slider and the Tab-size stepper.
    fixture.tab().paint(fixture.context(), area);
    REQUIRE_FALSE(fixture.tab().navItemRect(1).empty());
    CHECK(fixture.tab().onMouseDown(fixture.tab().navItemRect(1).center(), MouseButton::Left));
    CHECK(fixture.tab().onMouseUp(fixture.tab().navItemRect(1).center()));
    fixture.tab().paint(fixture.context(), area);
    REQUIRE(fixture.tab().activePage() == 1);

    RectF sliderRow{};
    REQUIRE(fixture.tab().hitRectForTest(400 /*ActionFontSlider*/, &sliderRow));
    RectF stepper{};
    REQUIRE(fixture.tab().hitRectForTest(401 /*ActionTabStepper*/, &stepper));

    const float fontBefore = fixture.tab().settingsForTest().editor.fontSize;
    const int tabBefore = fixture.tab().settingsForTest().editor.tabSize;

    // Right click on the slider / stepper: no drag state, no value change.
    (void)fixture.tab().onMouseDown(sliderRow.center(), MouseButton::Right);
    CHECK_FALSE(fixture.tab().sliderDraggingForTest());
    CHECK(fixture.tab().settingsForTest().editor.fontSize == fontBefore);
    (void)fixture.tab().onMouseDown(UiWidgetKit::stepperLeft(stepper).center(),
                                    MouseButton::Right);
    (void)fixture.tab().onMouseDown(UiWidgetKit::stepperRight(stepper).center(),
                                    MouseButton::Right);
    CHECK(fixture.tab().settingsForTest().editor.tabSize == tabBefore);

    // Press the slider, drag far outside the content area, release: no stickiness.
    const RectF track = UiWidgetKit::sliderTrack(sliderRow);
    CHECK(fixture.tab().onMouseDown(PointF{track.left + 4.0f, sliderRow.center().y},
                                    MouseButton::Left));
    CHECK(fixture.tab().sliderDraggingForTest());
    const PointF outside{area.right + 500.0f, area.bottom + 500.0f};
    (void)fixture.tab().onMouseMove(outside);
    CHECK(fixture.tab().onMouseUp(outside));
    CHECK_FALSE(fixture.tab().sliderDraggingForTest());
    const float released = fixture.tab().settingsForTest().editor.fontSize;
    (void)fixture.tab().onMouseMove(PointF{track.left + track.width() * 0.1f,
                                           sliderRow.center().y});
    CHECK(fixture.tab().settingsForTest().editor.fontSize == released);
    CHECK(released >= 8.0f);
    CHECK(released <= 28.0f);
}
