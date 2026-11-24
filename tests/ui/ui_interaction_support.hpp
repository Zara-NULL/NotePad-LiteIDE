// SPDX-License-Identifier: MIT
// v1.1.1 T3.2 shared helpers for REAL interaction regression tests
// (hidden owner windows, popup discovery, thread-safe message posting and
// DWrite/theme fixtures). Tests/ui only - no production code lives here.
#pragma once

#include <windows.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <filesystem>
#include <mutex>
#include <string>
#include <system_error>
#include <thread>

#include <dwrite.h>
#include <wrl/client.h>

#include "core/Settings.hpp"
#include "ui/FontManager.hpp"
#include "ui/ThemeManager.hpp"

namespace npide::ui::test {

// Class name used by the self-drawn popup menu (mirrors ThemedPopupMenu.cpp).
inline constexpr wchar_t kThemedPopupClass[] = L"NoteIDE.ThemedPopupMenu";

// Hidden top-level owner window with a plain DefWindowProc message handler.
class HiddenOwnerWindow {
public:
    HiddenOwnerWindow() {
        static std::once_flag classFlag;
        std::call_once(classFlag, [] {
            WNDCLASSEXW windowClass{};
            windowClass.cbSize = sizeof(windowClass);
            windowClass.lpfnWndProc = ::DefWindowProcW;
            windowClass.hInstance = ::GetModuleHandleW(nullptr);
            windowClass.lpszClassName = kHiddenOwnerClass;
            ::RegisterClassExW(&windowClass);
        });
        hwnd_ = ::CreateWindowExW(0, kHiddenOwnerClass, L"NPide UI test owner", WS_OVERLAPPED,
                                  0, 0, 640, 480, nullptr, nullptr, ::GetModuleHandleW(nullptr),
                                  nullptr);
        // The owner stays hidden, but it must be the thread's active window.
        // A test process started from CI has no active window at all, so the
        // self-drawn popup's SetFocus/SetCapture would be immediately followed
        // by WM_KILLFOCUS and the menu would (correctly) dismiss itself. The
        // real app always opens menus from an active main window; reproducing
        // that activation state keeps the REAL message path while remaining
        // invisible to the user.
        if (hwnd_ != nullptr) ::SetActiveWindow(hwnd_);
    }
    ~HiddenOwnerWindow() {
        if (hwnd_ != nullptr) {
            ::DestroyWindow(hwnd_);
            hwnd_ = nullptr;
        }
    }
    HiddenOwnerWindow(const HiddenOwnerWindow&) = delete;
    HiddenOwnerWindow& operator=(const HiddenOwnerWindow&) = delete;

    HWND hwnd() const { return hwnd_; }
    bool valid() const { return hwnd_ != nullptr; }

private:
    inline static constexpr wchar_t kHiddenOwnerClass[] = L"NPideUiTestHiddenOwner";
    HWND hwnd_ = nullptr;
};

// Polls for the self-drawn popup window of THIS process (never another test's
// window) until `timeoutMs` elapses. Returns nullptr on timeout.
inline HWND FindThemedPopupWindow(std::chrono::milliseconds timeout) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        HWND popup = ::FindWindowW(kThemedPopupClass, nullptr);
        if (popup != nullptr && ::IsWindow(popup) != FALSE) {
            DWORD processId = 0;
            ::GetWindowThreadProcessId(popup, &processId);
            if (processId == ::GetCurrentProcessId()) return popup;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return nullptr;
}

// Posts WM_QUIT to a thread as a deadlock safety valve when a popup window was
// not found (keeps a broken implementation from hanging CTest forever).
inline void PostThreadQuit(DWORD threadId) {
    if (threadId != 0) ::PostThreadMessageW(threadId, WM_QUIT, 7, 0);
}

// Drains any stray WM_QUIT left behind by the safety valve.
inline void DrainThreadMessages() {
    MSG message{};
    while (::PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE) != FALSE) {
    }
}

// Deadlock escape hatch for popup tests: once the popup window has appeared, if
// the nested show() loop is still running after `timeout`, deliver VK_ESCAPE
// (and, as a last resort, a thread quit) so a broken popup can never hang CTest.
// `Disarm()` is called right after the driver injected its input and wakes the
// watchdog immediately, so healthy cases pay no extra latency.
class PopupWatchdog {
public:
    PopupWatchdog(HWND popup, DWORD mainThreadId,
                  std::chrono::milliseconds timeout = std::chrono::milliseconds(1500))
        : popup_(popup), mainThreadId_(mainThreadId) {
        thread_ = std::thread([this, timeout] {
            std::unique_lock<std::mutex> lock(mutex_);
            if (condition_.wait_for(lock, timeout, [this] { return done_; })) return;
            lock.unlock();
            if (popup_ == nullptr || ::IsWindow(popup_) == FALSE) return;
            ::PostMessageW(popup_, WM_KEYDOWN, VK_ESCAPE, 0);
            std::this_thread::sleep_for(std::chrono::milliseconds(300));
            if (::IsWindow(popup_) != FALSE) PostThreadQuit(mainThreadId_);
        });
    }
    PopupWatchdog(const PopupWatchdog&) = delete;
    PopupWatchdog& operator=(const PopupWatchdog&) = delete;
    ~PopupWatchdog() { Disarm(); }

    void Disarm() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            done_ = true;
        }
        condition_.notify_all();
        if (thread_.joinable()) thread_.join();
    }

private:
    HWND popup_ = nullptr;
    DWORD mainThreadId_ = 0;
    std::mutex mutex_;
    std::condition_variable condition_;
    bool done_ = false;
    std::thread thread_;
};

// Real DWrite factory + FontManager + ThemeManager fixture (no D2D window is
// required: the popup creates its own D2D context on the first paint).
class UiFontThemeFixture {
public:
    bool initialize(std::string* error) {
        if (error != nullptr) error->clear();
        Microsoft::WRL::ComPtr<IDWriteFactory> factory;
        const HRESULT created = ::DWriteCreateFactory(
            DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
            reinterpret_cast<IUnknown**>(factory.GetAddressOf()));
        if (FAILED(created) || factory == nullptr) {
            if (error != nullptr) *error = "DWriteCreateFactory failed";
            return false;
        }
        EditorSettings editorSettings;
        if (!fonts_.initialize(factory.Get(), editorSettings, 1.0f)) {
            if (error != nullptr) *error = "FontManager::initialize failed";
            return false;
        }
        themesDirectory_ = std::filesystem::current_path() / "npide-ui6-themes-fixture";
        std::error_code ec;
        std::filesystem::create_directories(themesDirectory_, ec);
        themesReady_ = theme_.initialize(themesDirectory_, error);
        return themesReady_;
    }

    ~UiFontThemeFixture() {
        std::error_code ec;
        if (!themesDirectory_.empty()) std::filesystem::remove_all(themesDirectory_, ec);
    }

    FontManager& fonts() { return fonts_; }
    ThemeManager& theme() { return theme_; }

private:
    FontManager fonts_;
    ThemeManager theme_;
    std::filesystem::path themesDirectory_;
    bool themesReady_ = false;
};

}  // namespace npide::ui::test
