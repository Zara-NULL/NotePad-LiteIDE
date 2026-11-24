// SPDX-License-Identifier: MIT
// v1.1.2 T3.1 regression (RAC-36 / FUNC-R6-06): the status-bar built-in popups
// (encoding / line ending / language) and keyboard-opened menus must keep their
// real nested message loop semantics:
//   * OpenTrigger::LeftClick -> the mouse release that belongs to the opening
//     gesture must be ignored (the menu must NOT close on mouse-up);
//   * OpenTrigger::Keyboard -> the first left click on a row selects it;
//   * clicking a separator row or a disabled row keeps the menu open, and a
//     later click on an enabled row still returns its command id.
//
// Real `ThemedPopupMenu::show()` + PostMessageW only: showForCapture is not used.
#include <windows.h>

#include <chrono>
#include <cmath>
#include <functional>
#include <string>
#include <thread>
#include <vector>

#include "catch_amalgamated.hpp"
#include "ui/ThemedPopupMenu.hpp"
#include "ui_interaction_support.hpp"

namespace {

using npide::ui::ThemedMenuItem;
using npide::ui::ThemedPopupMenu;
using namespace npide::ui::test;  // NOLINT(google-build-using-namespace) - test-local helpers

constexpr UINT kFirst = 101;
constexpr UINT kSecond = 102;
constexpr UINT kThird = 103;

// ThemedPopupMenu layout (mirrors ThemedPopupMenu.cpp): padding 6 DIP, row
// 26 DIP, separator 9 DIP.
constexpr double kPaddingDip = 6.0;
constexpr double kRowHeightDip = 26.0;
constexpr double kSeparatorHeightDip = 9.0;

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

// Items: [A 101][separator][B 102][separator][C 103]
std::vector<ThemedMenuItem> StatusBarItems() {
    return {Command(L"UTF-8", kFirst), Separator(), Command(L"UTF-16 LE", kSecond), Separator(),
            Command(L"GB18030", kThird)};
}

// Items used for the disabled-row case: [A 101][separator][B 102 disabled][separator][C 103]
std::vector<ThemedMenuItem> ItemsWithDisabledRow() {
    return {Command(L"UTF-8", kFirst), Separator(),
            Command(L"UTF-16 LE (disabled)", kSecond, false), Separator(),
            Command(L"GB18030", kThird)};
}

struct Outcome {
    UINT id = 0;
    double elapsedMs = 0.0;
    bool found = false;
    bool safetyValve = false;
    bool aliveAfterOpeningRelease = false;
    bool aliveAfterSeparator = false;
    bool aliveAfterDisabled = false;
};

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
    const double centerY = top + height * 0.5;
    return MAKELPARAM(client.right / 2, static_cast<int>(std::lround(centerY * scale)));
}

// Synchronous click delivery: the worker thread returns only after the popup
// proc handled the message, so assertions cannot be disturbed by unrelated
// physical mouse input while the popup owns the capture.
void PostClick(HWND popup, const std::vector<ThemedMenuItem>& items, std::size_t rowIndex) {
    const LPARAM point = PointAtRowCenter(popup, items, rowIndex);
    ::SendMessageW(popup, WM_MOUSEMOVE, 0, point);
    ::SendMessageW(popup, WM_LBUTTONDOWN, MK_LBUTTON, point);
    ::SendMessageW(popup, WM_LBUTTONUP, 0, point);
}

void SendKey(HWND popup, WPARAM key) { ::SendMessageW(popup, WM_KEYDOWN, key, 0); }

Outcome ShowStatusBarMenu(ThemedPopupMenu& menu, HWND owner,
                          const std::vector<ThemedMenuItem>& items,
                          ThemedPopupMenu::OpenTrigger trigger,
                          const std::function<void(HWND, Outcome&)>& driver) {
    Outcome outcome;
    const DWORD mainThreadId = ::GetCurrentThreadId();
    std::thread worker([&outcome, mainThreadId, &items, &driver] {
        const HWND popup = FindThemedPopupWindow(std::chrono::seconds(3));
        if (popup == nullptr) {
            outcome.safetyValve = true;
            PostThreadQuit(mainThreadId);
            return;
        }
        outcome.found = true;
        // Watchdog: a lost click/key can never hang the suite (Esc after 1.5 s).
        PopupWatchdog watchdog(popup, mainThreadId);
        // Ensure the nested loop is fully running before injecting input.
        std::this_thread::sleep_for(std::chrono::milliseconds(60));
        (void)items;
        driver(popup, outcome);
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

}  // namespace

TEST_CASE("Status bar LeftClick menu ignores the opening mouse release",
          "[ui][popup][statusbar][v112]") {
    UiFontThemeFixture services;
    std::string error;
    REQUIRE(services.initialize(&error));
    HiddenOwnerWindow owner;
    REQUIRE(owner.valid());
    const std::vector<ThemedMenuItem> items = StatusBarItems();

    SECTION("release that opened the menu does not dismiss it; keyboard then selects") {
        ThemedPopupMenu menu;
        menu.initialize(&services.fonts(), &services.theme(), nullptr);
        REQUIRE(menu.initialized());
        const Outcome outcome = ShowStatusBarMenu(
            menu, owner.hwnd(), items, ThemedPopupMenu::OpenTrigger::LeftClick,
            [&items](HWND popup, Outcome& result) {
                // The opening gesture release arrives right after show() starts.
                const LPARAM openingRelease = PointAtRowCenter(popup, items, 0);
                ::SendMessageW(popup, WM_LBUTTONUP, 0, openingRelease);
                result.aliveAfterOpeningRelease = ::IsWindow(popup) != FALSE;
                // Now a real keyboard selection on the still-open menu.
                SendKey(popup, VK_RETURN);
            });
        INFO("found=" << outcome.found << " elapsed=" << outcome.elapsedMs
                      << " id=" << outcome.id
                      << " aliveAfterRelease=" << outcome.aliveAfterOpeningRelease);
        REQUIRE(outcome.found);
        CHECK(outcome.aliveAfterOpeningRelease);  // no instant close on mouse-up
        CHECK(outcome.elapsedMs > 30.0);
        CHECK(outcome.id == kFirst);
    }

    SECTION("a real second left click on a row selects it") {
        ThemedPopupMenu menu;
        menu.initialize(&services.fonts(), &services.theme(), nullptr);
        REQUIRE(menu.initialized());
        const Outcome outcome = ShowStatusBarMenu(
            menu, owner.hwnd(), items, ThemedPopupMenu::OpenTrigger::LeftClick,
            [&items](HWND popup, Outcome& result) {
                const LPARAM openingRelease = PointAtRowCenter(popup, items, 0);
                ::SendMessageW(popup, WM_LBUTTONUP, 0, openingRelease);
                result.aliveAfterOpeningRelease = ::IsWindow(popup) != FALSE;
                PostClick(popup, items, 2);  // second command row
            });
        INFO("elapsed=" << outcome.elapsedMs << " id=" << outcome.id);
        REQUIRE(outcome.found);
        CHECK(outcome.aliveAfterOpeningRelease);
        CHECK(outcome.elapsedMs > 30.0);
        CHECK(outcome.id == kSecond);
    }
}

TEST_CASE("Keyboard-opened status bar menu accepts its first left click",
          "[ui][popup][statusbar][v112]") {
    UiFontThemeFixture services;
    std::string error;
    REQUIRE(services.initialize(&error));
    HiddenOwnerWindow owner;
    REQUIRE(owner.valid());
    ThemedPopupMenu menu;
    menu.initialize(&services.fonts(), &services.theme(), nullptr);
    REQUIRE(menu.initialized());
    const std::vector<ThemedMenuItem> items = StatusBarItems();

    const Outcome outcome = ShowStatusBarMenu(
        menu, owner.hwnd(), items, ThemedPopupMenu::OpenTrigger::Keyboard,
        [&items](HWND popup, Outcome&) { PostClick(popup, items, 2); });
    INFO("elapsed=" << outcome.elapsedMs << " id=" << outcome.id);
    REQUIRE(outcome.found);
    CHECK(outcome.elapsedMs > 30.0);
    CHECK(outcome.id == kSecond);  // first click is not swallowed
}

TEST_CASE("Separator and disabled rows keep the status bar menu open",
          "[ui][popup][statusbar][v112]") {
    UiFontThemeFixture services;
    std::string error;
    REQUIRE(services.initialize(&error));
    HiddenOwnerWindow owner;
    REQUIRE(owner.valid());
    ThemedPopupMenu menu;
    menu.initialize(&services.fonts(), &services.theme(), nullptr);
    REQUIRE(menu.initialized());
    const std::vector<ThemedMenuItem> items = ItemsWithDisabledRow();

    const Outcome outcome = ShowStatusBarMenu(
        menu, owner.hwnd(), items, ThemedPopupMenu::OpenTrigger::Keyboard,
        [&items](HWND popup, Outcome& result) {
            // 1) separator row [1]
            PostClick(popup, items, 1);
            result.aliveAfterSeparator = ::IsWindow(popup) != FALSE;
            // 2) disabled row [2]
            PostClick(popup, items, 2);
            result.aliveAfterDisabled = ::IsWindow(popup) != FALSE;
            // 3) a real enabled row [4] still works afterwards
            PostClick(popup, items, 4);
        });
    INFO("elapsed=" << outcome.elapsedMs << " id=" << outcome.id
                    << " aliveAfterSeparator=" << outcome.aliveAfterSeparator
                    << " aliveAfterDisabled=" << outcome.aliveAfterDisabled);
    REQUIRE(outcome.found);
    CHECK(outcome.aliveAfterSeparator);  // separator click must not dismiss
    CHECK(outcome.aliveAfterDisabled);   // disabled row click must not dismiss
    CHECK(outcome.elapsedMs > 30.0);
    CHECK(outcome.id == kThird);
}
