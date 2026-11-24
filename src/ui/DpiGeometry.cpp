// SPDX-License-Identifier: MIT
// WM_DPICHANGED parameter resolution implementation (VULN-R5-01).
#include "ui/DpiGeometry.hpp"

#include <algorithm>

namespace npide::ui {
namespace {

// Window sizes beyond this are certainly not a real monitor suggestion; they
// only appear when the lParam pointer bits have been misinterpreted.
constexpr LONG kMaxPlausibleWindowSide = 32768;

bool IsPlausibleRect(const RECT& rect) {
    const LONG width = rect.right - rect.left;
    const LONG height = rect.bottom - rect.top;
    if (width <= 0 || height <= 0) return false;
    if (width > kMaxPlausibleWindowSide || height > kMaxPlausibleWindowSide) return false;
    return true;
}

}  // namespace

DpiChangedArgs ResolveDpiChanged(HWND hwnd, WPARAM wParam, LPARAM lParam) {
    DpiChangedArgs args;

    // 1) A real WM_DPICHANGED carries a suggested RECT pointer. Apply it first
    //    so the subsequent GetClientRect reflects the new monitor DPI.
    const RECT* suggested = lParam != 0 ? reinterpret_cast<const RECT*>(lParam) : nullptr;
    if (hwnd != nullptr && suggested != nullptr && IsPlausibleRect(*suggested)) {
        const LONG width = suggested->right - suggested->left;
        const LONG height = suggested->bottom - suggested->top;
        ::SetWindowPos(hwnd, nullptr, suggested->left, suggested->top, width, height,
                       SWP_NOZORDER | SWP_NOACTIVATE);
    }

    // 2) Real client pixel size. Falls back to the current client area when the
    //    message arguments are unusable (or in unit tests without a window).
    unsigned width = 0;
    unsigned height = 0;
    if (hwnd != nullptr) {
        RECT client{};
        if (::GetClientRect(hwnd, &client) != FALSE) {
            width = static_cast<unsigned>(std::max<LONG>(0, client.right - client.left));
            height = static_cast<unsigned>(std::max<LONG>(0, client.bottom - client.top));
        }
    }
    args.width = std::max(1u, std::min(width, static_cast<unsigned>(kMaxPlausibleWindowSide)));
    args.height = std::max(1u, std::min(height, static_cast<unsigned>(kMaxPlausibleWindowSide)));

    // 3) DPI: HIWORD(wParam) for WM_DPICHANGED, GetDpiForWindow fallback, 96 last.
    UINT dpi = HIWORD(wParam);
    if (dpi == 0 && hwnd != nullptr) {
        dpi = ::GetDpiForWindow(hwnd);
    }
    if (dpi == 0) dpi = 96;
    args.dpi = static_cast<float>(dpi);
    return args;
}

}  // namespace npide::ui
