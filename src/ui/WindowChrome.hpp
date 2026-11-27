// SPDX-License-Identifier: MIT
// Custom window chrome for the main window (UI-01 / UI-04): rounded corners +
// immersive dark title bar, native resize borders on a client-area-only window
// (WM_NCCALCSIZE) and monitor-work-area aware maximization.
//
// v1.4.5 (UX-DROP-MICA-01 / BR-111): the system-backdrop attributes and their
// cached "active" state are gone. The chrome itself is painted opaque by
// Direct2D; the window keeps only the mature dark title-bar hint and the
// Windows 11 corner preference.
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

    // Applies the DWM dark-mode title-bar hint and the Windows 11 rounded
    // corners (silently ignored on Windows 10 builds without those
    // attributes). The chrome body itself is opaque Direct2D output.
    void applyBackdrop(bool darkTheme);
    bool darkMode() const { return dark_; }
    void setDarkMode(bool dark);

    // Removes the standard non-client caption; the client area then covers the
    // whole window and resize borders are handled by hitTestBorder().
    static bool handleNcCalcSize(HWND window, WPARAM wParam, LPARAM lParam, LRESULT* result);

    // Returns HTLEFT / HTTOP / ... / HTCAPTION for caption drag, else HTNOWHERE.
    static LRESULT hitTestBorder(HWND window, POINT screenPoint, bool isMaximized);

    // Maximized windows fill the monitor work area (no gap above the taskbar).
    static void handleGetMinMaxInfo(HWND window, MINMAXINFO* info);

    // Extends the DWM frame by one pixel so the standard shadow and the rounded
    // corners are drawn correctly around the client-area-only window.
    void extendFrame();

    static bool systemUsesDarkTheme();
    // Resize grip width in DIPs.
    static int resizeBorderDip() { return 6; }

private:
    HWND window_ = nullptr;
    bool dark_ = false;
};

}  // namespace npide::ui
