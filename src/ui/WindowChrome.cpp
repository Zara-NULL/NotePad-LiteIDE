// SPDX-License-Identifier: MIT
// Custom window chrome implementation (DWM attributes + NC area handling).
#include "ui/WindowChrome.hpp"

#include <algorithm>

#include "platform/RegistryQuery.hpp"

namespace npide::ui {
namespace {

// DWM attribute ids that are not present in every SDK / Windows 10 build.
#ifndef DWMWA_USE_IMMERSIVE_DARK_MODE
constexpr DWORD kDwmwaUseImmersiveDarkMode = 20;
#else
constexpr DWORD kDwmwaUseImmersiveDarkMode = static_cast<DWORD>(DWMWA_USE_IMMERSIVE_DARK_MODE);
#endif

#ifndef DWMWA_WINDOW_CORNER_PREFERENCE
constexpr DWORD kDwmwaWindowCornerPreference = 33;
#else
constexpr DWORD kDwmwaWindowCornerPreference = static_cast<DWORD>(DWMWA_WINDOW_CORNER_PREFERENCE);
#endif
#ifndef DWMWCP_ROUND
constexpr int kDwmwcpRound = 2;
#else
constexpr int kDwmwcpRound = static_cast<int>(DWMWCP_ROUND);
#endif

#ifndef DWMWA_SYSTEMBACKDROP_TYPE
constexpr DWORD kDwmwaSystemBackdropType = 38;
#else
constexpr DWORD kDwmwaSystemBackdropType = static_cast<DWORD>(DWMWA_SYSTEMBACKDROP_TYPE);
#endif
#ifndef DWMSBT_MAINWINDOW
constexpr int kDwmsbtMainWindow = 2;  // Mica
#else
constexpr int kDwmsbtMainWindow = static_cast<int>(DWMSBT_MAINWINDOW);
#endif

constexpr DWORD kDwmwaMicaEffect = 1029;  // pre-22H2 fallback attribute
constexpr const wchar_t* kPersonalizeKey =
    L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize";

}  // namespace

void WindowChrome::attach(HWND window) { window_ = window; }

bool WindowChrome::applyBackdrop(bool darkTheme) {
    if (window_ == nullptr) return false;
    dark_ = darkTheme;
    BOOL dark = darkTheme ? TRUE : FALSE;
    ::DwmSetWindowAttribute(window_, kDwmwaUseImmersiveDarkMode, &dark, sizeof(dark));
    const int corner = kDwmwcpRound;
    ::DwmSetWindowAttribute(window_, kDwmwaWindowCornerPreference, &corner, sizeof(corner));

    const int backdrop = kDwmsbtMainWindow;
    HRESULT hr = ::DwmSetWindowAttribute(window_, kDwmwaSystemBackdropType, &backdrop,
                                         sizeof(backdrop));
    if (FAILED(hr)) {
        // Windows 10 / older Windows 11 fallback: plain solid chrome.
        micaActive_ = false;
        return false;
    }
    BOOL mica = TRUE;
    ::DwmSetWindowAttribute(window_, kDwmwaMicaEffect, &mica, sizeof(mica));
    micaActive_ = true;
    extendFrame();
    return true;
}

void WindowChrome::setDarkMode(bool dark) {
    if (window_ == nullptr) return;
    dark_ = dark;
    const BOOL value = dark ? TRUE : FALSE;
    ::DwmSetWindowAttribute(window_, kDwmwaUseImmersiveDarkMode, &value, sizeof(value));
}

void WindowChrome::extendFrame(bool fullWindow) {
    if (window_ == nullptr) return;
    const MARGINS margins = fullWindow ? MARGINS{-1, -1, -1, -1} : MARGINS{1, 1, 1, 1};
    ::DwmExtendFrameIntoClientArea(window_, &margins);
}

bool WindowChrome::handleNcCalcSize(HWND window, WPARAM wParam, LPARAM lParam,
                                    LRESULT* result) {
    if (wParam != TRUE) return false;
    auto* params = reinterpret_cast<NCCALCSIZE_PARAMS*>(lParam);
    if (params == nullptr) {
        if (result) *result = 0;
        return true;
    }
    if (!::IsZoomed(window) && !::IsIconic(window)) {
        // Keep the window rect as client rect (no caption), DWM still draws the
        // rounded corners and the shadow from the extended frame.
        if (result) *result = 0;
        return true;
    }
    // Maximized: use the monitor work area so the taskbar stays visible and no
    // pixels spill beyond the screen.
    MONITORINFO monitorInfo{};
    monitorInfo.cbSize = sizeof(monitorInfo);
    const HMONITOR monitor = ::MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST);
    if (monitor != nullptr && ::GetMonitorInfoW(monitor, &monitorInfo)) {
        params->rgrc[0] = monitorInfo.rcWork;
    }
    if (result) *result = 0;
    return true;
}

LRESULT WindowChrome::hitTestBorder(HWND window, POINT screenPoint, bool isMaximized) {
    if (window == nullptr || isMaximized) return HTNOWHERE;
    RECT windowRect{};
    if (!::GetWindowRect(window, &windowRect)) return HTNOWHERE;
    const UINT windowDpi = ::GetDpiForWindow(window);
    const int border = ::MulDiv(resizeBorderDip(), static_cast<int>(windowDpi == 0 ? 96 : windowDpi),
                                96);
    const bool nearLeft = screenPoint.x < windowRect.left + border;
    const bool nearRight = screenPoint.x >= windowRect.right - border;
    const bool nearTop = screenPoint.y < windowRect.top + border;
    const bool nearBottom = screenPoint.y >= windowRect.bottom - border;
    if (nearTop && nearLeft) return HTTOPLEFT;
    if (nearTop && nearRight) return HTTOPRIGHT;
    if (nearBottom && nearLeft) return HTBOTTOMLEFT;
    if (nearBottom && nearRight) return HTBOTTOMRIGHT;
    if (nearLeft) return HTLEFT;
    if (nearRight) return HTRIGHT;
    if (nearTop) return HTTOP;
    if (nearBottom) return HTBOTTOM;
    return HTNOWHERE;
}

void WindowChrome::handleGetMinMaxInfo(HWND window, MINMAXINFO* info) {
    if (window == nullptr || info == nullptr) return;
    MONITORINFO monitorInfo{};
    monitorInfo.cbSize = sizeof(monitorInfo);
    const HMONITOR monitor = ::MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST);
    if (monitor != nullptr && ::GetMonitorInfoW(monitor, &monitorInfo)) {
        info->ptMaxPosition.x = monitorInfo.rcWork.left - monitorInfo.rcMonitor.left;
        info->ptMaxPosition.y = monitorInfo.rcWork.top - monitorInfo.rcMonitor.top;
        info->ptMaxSize.x = monitorInfo.rcWork.right - monitorInfo.rcWork.left;
        info->ptMaxSize.y = monitorInfo.rcWork.bottom - monitorInfo.rcWork.top;
    }
}

bool WindowChrome::systemUsesDarkTheme() {
    const auto value = registry::readDword(reinterpret_cast<void*>(HKEY_CURRENT_USER),
                                           kPersonalizeKey, L"AppsUseLightTheme");
    if (!value.has_value()) return false;
    return *value == 0;
}

}  // namespace npide::ui
