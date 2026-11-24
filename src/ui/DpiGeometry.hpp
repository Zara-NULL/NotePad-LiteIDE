// SPDX-License-Identifier: MIT
// WM_DPICHANGED parameter resolution (v1.1.1 VULN-R5-01 / SR-12).
//
// Win32 delivers WM_DPICHANGED with wParam = MAKEWPARAM(xDpi, yDpi) and
// lParam = a *pointer to a suggested RECT*. Several self-drawn popups used to
// treat the normalised scale factor as a DPI value and the RECT pointer bits as
// pixel dimensions, which shrinks the render target to ~1.5% or requests a
// gigantic allocation (CWE-704 / CWE-400). This helper is the single place that
// translates the message into safe values:
//   1. reposition/resize the window to the suggested rect (public SetWindowPos),
//   2. read the real client pixel size with GetClientRect (never pointer bits),
//   3. take the DPI from HIWORD(wParam), falling back to GetDpiForWindow.
#pragma once

#include <windows.h>

namespace npide::ui {

struct DpiChangedArgs {
    float dpi = 96.0f;   // effective DPI (96 = 100%)
    unsigned width = 1;  // real client width in pixels after the suggested resize
    unsigned height = 1; // real client height in pixels
};

// Handles a WM_DPICHANGED message for `hwnd`. `hwnd` may be null in unit tests
// (then no window is resized and the fallback client size of 1x1 is reported,
// with the DPI still parsed from wParam / 96 fallback).
DpiChangedArgs ResolveDpiChanged(HWND hwnd, WPARAM wParam, LPARAM lParam);

}  // namespace npide::ui
