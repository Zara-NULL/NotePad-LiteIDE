// SPDX-License-Identifier: MIT
// Custom window chrome for the Mica main window (UI-01 / UI-04):
// DWM Mica backdrop + rounded corners + immersive dark title bar, native
// resize borders on a client-area-only window (WM_NCCALCSIZE) and
// monitor-work-area aware maximization.
#pragma once

#include <windows.h>

#include <dwmapi.h>

#include <cstdint>

namespace npide::ui {

class WindowChrome {
public:
    WindowChrome() = default;

    void attach(HWND window);
    HWND window() const { return window_; }

    // Applies Windows 11 Mica (falling back silently on Windows 10) and the
    // DWM dark-mode title bar hint. Returns true when Mica was accepted.
    bool applyBackdrop(bool darkTheme);
    bool micaActive() const { return micaActive_; }
    bool darkMode() const { return dark_; }
    void setDarkMode(bool dark);

    // Removes the standard non-client caption; the client area then covers the
    // whole window and resize borders are handled by hitTestBorder().
    static bool handleNcCalcSize(HWND window, WPARAM wParam, LPARAM lParam, LRESULT* result);

    // Returns HTLEFT / HTTOP / ... / HTCAPTION for caption drag, else HTNOWHERE.
    static LRESULT hitTestBorder(HWND window, POINT screenPoint, bool isMaximized);

    // Maximized windows fill the monitor work area (no gap above the taskbar).
    static void handleGetMinMaxInfo(HWND window, MINMAXINFO* info);

    // Extends the DWM frame so shadows / rounded corners are drawn correctly.
    // fullWindow=true is used by the composition (Mica) path so the system
    // backdrop is visible across the whole client area.
    void extendFrame(bool fullWindow = false);

    static bool systemUsesDarkTheme();
    // Resize grip width in DIPs.
    static int resizeBorderDip() { return 6; }

private:
    HWND window_ = nullptr;
    bool micaActive_ = false;
    bool dark_ = false;
};

}  // namespace npide::ui
