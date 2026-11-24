// SPDX-License-Identifier: MIT
// v1.1.2 regression (FUNC-R5-01 / RAC-26, kept from T3.2 v1.1.1 and hardened):
// ThemedPopupMenu::show() must be driven through its real nested message loop
// with REAL Win32 messages. showForCapture is explicitly forbidden here because
// it skipped the loop that used to self-destruct before the first frame.
//
// v1.1.2 hardening: inputs are delivered with synchronous SendMessage from the
// worker thread instead of PostMessage+sleep. Delivery is then ordered and the
// assertions cannot be disturbed by unrelated physical mouse input (the popup
// owns the mouse capture, so any desktop click would otherwise be routed here).
//
// Covered:
//   1. keyboard traversal across separators returns the exact command id and
//      the call lasts > 30 ms (proves the loop was alive, not self-destroyed);
//   2. VK_ESCAPE dismisses an opened menu (returns 0, > 30 ms);
//   3. a real left click on a row returns that command id;
//   4. a click on a separator keeps the menu open (FUNC-R6-06) and Esc then
//      dismisses it without a command id;
//   5. a right click outside the client area returns no command id.
#include <windows.h>

#include <chrono>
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

constexpr UINT kFirstCommand = 101;
constexpr UINT kSecondCommand = 102;
constexpr UINT kThirdCommand = 103;

ThemedMenuItem Command(const wchar_t* label, UINT id) {
    ThemedMenuItem item;
    item.label = label;
    item.id = id;
    item.enabled = true;
    return item;
}

ThemedMenuItem Separator() {
    ThemedMenuItem item;
    item.separator = true;
    return item;
}

// Items: [ 打开 101 ][ separator ][ 保存 102 ][ separator ][ 退出 103 ]
std::vector<ThemedMenuItem> SampleItems() {
    return {Command(L"打开文件", kFirstCommand), Separator(), Command(L"保存文件", kSecondCommand),
            Separator(), Command(L"退出", kThirdCommand)};
}

struct ShowOutcome {
    UINT id = 0;
    double elapsedMs = 0.0;
    bool windowFound = false;
    bool safetyValveUsed = false;
    bool aliveAfterSeparatorClick = false;
};

// Calls the REAL ThemedPopupMenu::show() on the main thread while a worker
// thread discovers the popup window and injects real Win32 messages.
ShowOutcome ShowWithDriver(ThemedPopupMenu& menu, HWND owner,
                           const std::vector<ThemedMenuItem>& items,
                           const std::function<void(HWND, ShowOutcome&)>& driver) {
    const DWORD mainThreadId = ::GetCurrentThreadId();
    ShowOutcome outcome;
    std::thread worker([&outcome, mainThreadId, driver] {
        const HWND popup = FindThemedPopupWindow(std::chrono::seconds(3));
        if (popup == nullptr) {
            // Deadlock safety valve: never let a broken popup hang CTest.
            outcome.safetyValveUsed = true;
            PostThreadQuit(mainThreadId);
            return;
        }
        outcome.windowFound = true;
        // Watchdog: even if the injected click/key is lost (wrong geometry,
        // semantic change, desktop input noise) the menu is dismissed with Esc
        // after 1.5 s, so the test can never hang CTest.
        PopupWatchdog watchdog(popup, mainThreadId);
        // Give the nested loop plenty of time to start: any implementation that
        // destroys itself before the loop leaves this call returning too early.
        std::this_thread::sleep_for(std::chrono::milliseconds(80));
        driver(popup, outcome);
        watchdog.Disarm();
    });

    const auto start = std::chrono::steady_clock::now();
    outcome.id = menu.show(owner, items, POINT{120, 120}, false);
    const auto finish = std::chrono::steady_clock::now();
    outcome.elapsedMs =
        std::chrono::duration<double, std::milli>(finish - start).count();
    worker.join();
    if (outcome.safetyValveUsed) DrainThreadMessages();
    return outcome;
}

// Synchronous key delivery: returns after the popup proc handled the key, which
// keeps multi-key sequences deterministic under desktop input noise.
void SendKey(HWND popup, WPARAM key) { ::SendMessageW(popup, WM_KEYDOWN, key, 0); }

void SendLeftClick(HWND popup, LPARAM point) {
    ::SendMessageW(popup, WM_MOUSEMOVE, 0, point);
    ::SendMessageW(popup, WM_LBUTTONDOWN, MK_LBUTTON, point);
    ::SendMessageW(popup, WM_LBUTTONUP, 0, point);
}

void SendRightClick(HWND popup, LPARAM point) {
    ::SendMessageW(popup, WM_MOUSEMOVE, 0, point);
    ::SendMessageW(popup, WM_RBUTTONDOWN, MK_RBUTTON, point);
    ::SendMessageW(popup, WM_RBUTTONUP, 0, point);
}

// Popup layout mirrors ThemedPopupMenu.cpp: padding 6, row 26, separator 9 DIP.
constexpr double kRowHeightDip = 26.0;
constexpr double kSeparatorHeightDip = 9.0;
constexpr double kPaddingDip = 6.0;

LPARAM PointAtDip(HWND popup, double centerYDip) {
    const UINT dpi = ::GetDpiForWindow(popup);
    const double scale = (dpi == 0 ? 96.0 : static_cast<double>(dpi)) / 96.0;
    RECT client{};
    ::GetClientRect(popup, &client);
    return MAKELPARAM(client.right / 2, static_cast<int>(centerYDip * scale));
}

}  // namespace

TEST_CASE("ThemedPopupMenu::show keeps a live loop and returns keyboard commands",
          "[ui][popup][interaction][race]") {
    UiFontThemeFixture services;
    std::string error;
    REQUIRE(services.initialize(&error));
    INFO("fixture error: " << error);

    HiddenOwnerWindow owner;
    REQUIRE(owner.valid());

    ThemedPopupMenu menu;
    menu.initialize(&services.fonts(), &services.theme(), nullptr);
    REQUIRE(menu.initialized());

    SECTION("two VK_DOWN presses cross both separators and VK_RETURN returns 103") {
        const ShowOutcome outcome = ShowWithDriver(
            menu, owner.hwnd(), SampleItems(), [](HWND popup, ShowOutcome&) {
                SendKey(popup, VK_DOWN);
                SendKey(popup, VK_DOWN);
                SendKey(popup, VK_RETURN);
            });
        INFO("popup found=" << outcome.windowFound << " elapsedMs=" << outcome.elapsedMs);
        REQUIRE(outcome.windowFound);
        // The loop must have survived the SetFocus/SetCapture setup window.
        CHECK(outcome.elapsedMs > 30.0);
        // highlight starts on the first command; two VK_DOWN steps skip the two
        // separator rows and land on the third command ("退出" = 103).
        CHECK(outcome.id == kThirdCommand);
        CHECK(outcome.id != 0);
        CHECK(outcome.id != kFirstCommand);
        CHECK(outcome.id != kSecondCommand);
    }

    SECTION("one VK_DOWN + VK_RETURN returns the second selectable command") {
        ThemedPopupMenu secondMenu;
        secondMenu.initialize(&services.fonts(), &services.theme(), nullptr);
        const ShowOutcome outcome =
            ShowWithDriver(secondMenu, owner.hwnd(), SampleItems(), [](HWND popup, ShowOutcome&) {
                SendKey(popup, VK_DOWN);
                SendKey(popup, VK_RETURN);
            });
        INFO("elapsedMs=" << outcome.elapsedMs);
        REQUIRE(outcome.windowFound);
        CHECK(outcome.elapsedMs > 30.0);
        CHECK(outcome.id == kSecondCommand);  // separator was skipped
    }
}

TEST_CASE("ThemedPopupMenu::show stays alive until VK_ESCAPE dismisses it",
          "[ui][popup][interaction][race]") {
    // FUNC-R5-01 self-destruction regression: before the fix the popup died
    // during SetFocus/SetCapture in the very first message iteration. A menu
    // that survives > 30 ms and then honours VK_ESCAPE is healthy.
    UiFontThemeFixture services;
    std::string error;
    REQUIRE(services.initialize(&error));
    HiddenOwnerWindow owner;
    REQUIRE(owner.valid());

    ThemedPopupMenu menu;
    menu.initialize(&services.fonts(), &services.theme(), nullptr);
    REQUIRE(menu.initialized());

    const ShowOutcome outcome =
        ShowWithDriver(menu, owner.hwnd(), SampleItems(),
                       [](HWND popup, ShowOutcome&) { SendKey(popup, VK_ESCAPE); });
    INFO("found=" << outcome.windowFound << " elapsedMs=" << outcome.elapsedMs);
    REQUIRE(outcome.windowFound);
    CHECK(outcome.elapsedMs > 30.0);
    CHECK(outcome.id == 0);
}

TEST_CASE("ThemedPopupMenu::show returns the clicked command id",
          "[ui][popup][interaction][race]") {
    // RAC-26 ①/②: a real left click on a valid row must return exactly that
    // command id (the v1.1.0 bug made the whole menu vanish on the first click).
    UiFontThemeFixture services;
    std::string error;
    REQUIRE(services.initialize(&error));
    HiddenOwnerWindow owner;
    REQUIRE(owner.valid());

    ThemedPopupMenu menu;
    menu.initialize(&services.fonts(), &services.theme(), nullptr);
    REQUIRE(menu.initialized());

    SECTION("left click on the second command row returns its id") {
        const ShowOutcome outcome = ShowWithDriver(
            menu, owner.hwnd(), SampleItems(), [](HWND popup, ShowOutcome&) {
                const double secondRowCenterDip =
                    kPaddingDip + kRowHeightDip + kSeparatorHeightDip + kRowHeightDip / 2.0;
                std::this_thread::sleep_for(std::chrono::milliseconds(60));
                SendLeftClick(popup, PointAtDip(popup, secondRowCenterDip));
            });
        INFO("found=" << outcome.windowFound << " elapsedMs=" << outcome.elapsedMs
                      << " id=" << outcome.id);
        REQUIRE(outcome.windowFound);
        CHECK(outcome.elapsedMs > 30.0);
        CHECK(outcome.id == kSecondCommand);
    }

    SECTION("left click on a separator keeps the menu open, Esc then returns 0") {
        ThemedPopupMenu separatorMenu;
        separatorMenu.initialize(&services.fonts(), &services.theme(), nullptr);
        const ShowOutcome outcome = ShowWithDriver(
            separatorMenu, owner.hwnd(), SampleItems(), [](HWND popup, ShowOutcome& result) {
                const double separatorCenterDip =
                    kPaddingDip + kRowHeightDip + kSeparatorHeightDip / 2.0;
                std::this_thread::sleep_for(std::chrono::milliseconds(60));
                SendLeftClick(popup, PointAtDip(popup, separatorCenterDip));
                // FUNC-R6-06: a separator click must not dismiss the menu.
                result.aliveAfterSeparatorClick = ::IsWindow(popup) != FALSE;
                SendKey(popup, VK_ESCAPE);
            });
        INFO("elapsedMs=" << outcome.elapsedMs << " id=" << outcome.id
                          << " aliveAfterSeparator=" << outcome.aliveAfterSeparatorClick);
        REQUIRE(outcome.windowFound);
        CHECK(outcome.aliveAfterSeparatorClick);
        CHECK(outcome.elapsedMs > 30.0);
        CHECK(outcome.id == 0);
        CHECK(outcome.id != kFirstCommand);
        CHECK(outcome.id != kSecondCommand);
        CHECK(outcome.id != kThirdCommand);
    }
}

TEST_CASE("ThemedPopupMenu::show ignores right clicks outside the client area",
          "[ui][popup][interaction][race]") {
    UiFontThemeFixture services;
    std::string error;
    REQUIRE(services.initialize(&error));
    HiddenOwnerWindow owner;
    REQUIRE(owner.valid());

    ThemedPopupMenu menu;
    menu.initialize(&services.fonts(), &services.theme(), nullptr);
    REQUIRE(menu.initialized());

    const ShowOutcome outcome =
        ShowWithDriver(menu, owner.hwnd(), SampleItems(), [](HWND popup, ShowOutcome&) {
            RECT clientRect{};
            ::GetClientRect(popup, &clientRect);
            // Let the nested loop settle before injecting input (same 60 ms
            // delay as the other mouse cases) so the elapsed-time assertion is
            // deterministic instead of racing popup creation.
            std::this_thread::sleep_for(std::chrono::milliseconds(60));
            // Out-of-bounds: far right of the client area, first row height.
            const LPARAM outside = MAKELPARAM(clientRect.right + 50, clientRect.top + 10);
            SendRightClick(popup, outside);
        });
    INFO("found=" << outcome.windowFound << " elapsedMs=" << outcome.elapsedMs
                  << " id=" << outcome.id);
    REQUIRE(outcome.windowFound);
    CHECK(outcome.elapsedMs > 30.0);
    CHECK(outcome.id == 0);
    // Never report one of the real commands for an out-of-bounds click.
    CHECK(outcome.id != kFirstCommand);
    CHECK(outcome.id != kSecondCommand);
    CHECK(outcome.id != kThirdCommand);
}
