// SPDX-License-Identifier: MIT
// v1.1.1 T3.2 (RAC-26 / FUNC-R5-01) REAL interaction regression:
// ThemedPopupMenu::show() must be driven through its real nested message loop
// with REAL Win32 messages (PostMessage from a worker thread) - showForCapture
// is explicitly forbidden here because it skipped the loop that used to
// self-destruct before the first frame.
//
// Coverage:
//   1. keyboard navigation across a separator returns the exact command id and
//      the call lasts > 30 ms (proves the loop was alive, not self-destroyed);
//   2. VK_ESCAPE dismisses an opened menu (returns 0, > 30 ms);
//   3. right click outside the popup client area returns no command id.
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
};

// Calls the REAL ThemedPopupMenu::show() on the main thread while a worker
// thread discovers the popup window and posts real Win32 messages to it.
ShowOutcome ShowWithDriver(ThemedPopupMenu& menu, HWND owner,
                           const std::vector<ThemedMenuItem>& items,
                           const std::function<void(HWND)>& driver) {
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
        // Give the nested loop plenty of time to start: any implementation that
        // destroys itself before the loop leaves this call returning too early.
        std::this_thread::sleep_for(std::chrono::milliseconds(80));
        driver(popup);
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

void PostKey(HWND popup, WPARAM key) {
    ::PostMessageW(popup, WM_KEYDOWN, key, 0);
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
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
            menu, owner.hwnd(), SampleItems(), [](HWND popup) {
                PostKey(popup, VK_DOWN);
                PostKey(popup, VK_DOWN);
                PostKey(popup, VK_RETURN);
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
            ShowWithDriver(secondMenu, owner.hwnd(), SampleItems(), [](HWND popup) {
                PostKey(popup, VK_DOWN);
                PostKey(popup, VK_RETURN);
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
                       [](HWND popup) { ::PostMessageW(popup, WM_KEYDOWN, VK_ESCAPE, 0); });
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

    // Row geometry mirrors ThemedPopupMenu.cpp: padding 6, row 26, separator 9.
    // SampleItems(): row0=A(102) [6,32), separator [32,41), row1=B(102) [41,67),
    // separator [67,76), row2=C [76,102).
    constexpr double kRowHeightDip = 26.0;
    constexpr double kSeparatorHeightDip = 9.0;
    constexpr double kPaddingDip = 6.0;

    SECTION("left click on the second command row returns its id") {
        const ShowOutcome outcome = ShowWithDriver(
            menu, owner.hwnd(), SampleItems(), [](HWND popup) {
                const UINT dpi = ::GetDpiForWindow(popup);
                const double scale = (dpi == 0 ? 96.0 : static_cast<double>(dpi)) / 96.0;
                RECT client{};
                ::GetClientRect(popup, &client);
                const double secondRowCenterDip =
                    kPaddingDip + kRowHeightDip + kSeparatorHeightDip + kRowHeightDip / 2.0;
                const LPARAM point =
                    MAKELPARAM(client.right / 2, static_cast<int>(secondRowCenterDip * scale));
                std::this_thread::sleep_for(std::chrono::milliseconds(60));
                ::PostMessageW(popup, WM_MOUSEMOVE, 0, point);
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
                ::PostMessageW(popup, WM_LBUTTONDOWN, MK_LBUTTON, point);
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
                ::PostMessageW(popup, WM_LBUTTONUP, 0, point);
            });
        INFO("found=" << outcome.windowFound << " elapsedMs=" << outcome.elapsedMs
                      << " id=" << outcome.id);
        REQUIRE(outcome.windowFound);
        CHECK(outcome.elapsedMs > 30.0);
        CHECK(outcome.id == kSecondCommand);
    }

    SECTION("left click on a separator row returns no command id") {
        ThemedPopupMenu separatorMenu;
        separatorMenu.initialize(&services.fonts(), &services.theme(), nullptr);
        const ShowOutcome outcome = ShowWithDriver(
            separatorMenu, owner.hwnd(), SampleItems(), [](HWND popup) {
                const UINT dpi = ::GetDpiForWindow(popup);
                const double scale = (dpi == 0 ? 96.0 : static_cast<double>(dpi)) / 96.0;
                RECT client{};
                ::GetClientRect(popup, &client);
                const double separatorCenterDip =
                    kPaddingDip + kRowHeightDip + kSeparatorHeightDip / 2.0;
                const LPARAM point =
                    MAKELPARAM(client.right / 2, static_cast<int>(separatorCenterDip * scale));
                std::this_thread::sleep_for(std::chrono::milliseconds(60));
                ::PostMessageW(popup, WM_LBUTTONDOWN, MK_LBUTTON, point);
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
                ::PostMessageW(popup, WM_LBUTTONUP, 0, point);
            });
        INFO("elapsedMs=" << outcome.elapsedMs << " id=" << outcome.id);
        REQUIRE(outcome.windowFound);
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

    const ShowOutcome outcome = ShowWithDriver(
        menu, owner.hwnd(), SampleItems(), [](HWND popup) {
            RECT clientRect{};
            ::GetClientRect(popup, &clientRect);
            // Out-of-bounds: far right of the client area, first row height.
            const LPARAM outside = MAKELPARAM(clientRect.right + 50, clientRect.top + 10);
            ::PostMessageW(popup, WM_RBUTTONDOWN, MK_RBUTTON, outside);
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            ::PostMessageW(popup, WM_RBUTTONUP, 0, outside);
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
