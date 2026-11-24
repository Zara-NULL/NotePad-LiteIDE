// SPDX-License-Identifier: MIT
// Hover tooltip window implementation (v1.1.0 U4.3).
#include "ui/TooltipPopup.hpp"

#include <algorithm>
#include <cmath>

#include <dwmapi.h>

#include "ui/FontManager.hpp"
#include "ui/ThemeManager.hpp"

#pragma comment(lib, "dwmapi.lib")

namespace npide::ui {
namespace {

constexpr wchar_t kTooltipClass[] = L"NoteIDE.TooltipPopup";
constexpr float kPaddingXDip = 9.0f;
constexpr float kPaddingYDip = 6.0f;
constexpr float kMaxTextWidthDip = 440.0f;
constexpr float kCornerRadiusDip = 6.0f;
// 12 px right / 18 px below the cursor, same convention as shell tooltips.
constexpr LONG kAnchorOffsetX = 12;
constexpr LONG kAnchorOffsetY = 18;
// Public documented DWM attribute (Windows 11): DWMWA_WINDOW_CORNER_PREFERENCE.
constexpr DWORD kDwmWindowCornerPreference = 33;
constexpr int kDwmWindowCornerRound = 2;

}  // namespace

TooltipPopup::~TooltipPopup() {
    killDelayTimer();
    if (hwnd_ != nullptr && ::IsWindow(hwnd_) != FALSE) {
        ::DestroyWindow(hwnd_);
    }
    hwnd_ = nullptr;
}

void TooltipPopup::initialize(FontManager* fonts, ThemeManager* theme) {
    fonts_ = fonts;
    theme_ = theme;
}

void TooltipPopup::ensureClass() {
    if (classRegistered_) return;
    WNDCLASSEXW windowClass{};
    windowClass.cbSize = sizeof(windowClass);
    windowClass.style = CS_DROPSHADOW;
    windowClass.lpfnWndProc = &TooltipPopup::StaticWndProc;
    windowClass.hInstance = ::GetModuleHandleW(nullptr);
    windowClass.hCursor = ::LoadCursorW(nullptr, IDC_ARROW);
    windowClass.lpszClassName = kTooltipClass;
    if (::RegisterClassExW(&windowClass) != 0 || ::GetLastError() == ERROR_CLASS_ALREADY_EXISTS) {
        classRegistered_ = true;
    }
}

bool TooltipPopup::ensureWindow() {
    // Owned windows are destroyed together with their owner (WM_DESTROY clears
    // hwnd_), so a live handle is always bound to the current owner.
    if (hwnd_ != nullptr && ::IsWindow(hwnd_) != FALSE) return true;
    hwnd_ = nullptr;
    contextReady_ = false;
    ensureClass();
    // WS_EX_NOACTIVATE + WS_EX_TRANSPARENT: never steals focus and never eats a
    // click; WS_EX_TOOLWINDOW keeps it out of the taskbar / Alt+Tab.
    hwnd_ = ::CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_TOPMOST | WS_EX_NOACTIVATE |
                                  WS_EX_TRANSPARENT,
                              kTooltipClass, L"", WS_POPUP | WS_CLIPCHILDREN, 0, 0, 10, 10,
                              owner_, nullptr, ::GetModuleHandleW(nullptr), this);
    if (hwnd_ == nullptr) return false;
    const int preference = kDwmWindowCornerRound;
    ::DwmSetWindowAttribute(hwnd_, kDwmWindowCornerPreference, &preference, sizeof(preference));
    return true;
}

void TooltipPopup::killDelayTimer() {
    if (timer_ != 0 && hwnd_ != nullptr) {
        ::KillTimer(hwnd_, kDelayTimerId);
    }
    timer_ = 0;
}

void TooltipPopup::hideInternal() {
    killDelayTimer();
    if (hwnd_ != nullptr && ::IsWindow(hwnd_) != FALSE) {
        ::ShowWindow(hwnd_, SW_HIDE);
    }
    visible_ = false;
    targetText_.clear();
}

void TooltipPopup::hide() {
    if (timer_ == 0 && !visible_ && targetText_.empty()) return;
    hideInternal();
}

void TooltipPopup::updateTarget(HWND owner, POINT screenAnchor, std::wstring text) {
    if (!initialized() || owner == nullptr) {
        hide();
        return;
    }
    if (text.empty()) {
        hide();
        return;
    }
    if (owner == owner_ && text == targetText_) {
        // Same target: keep the pending timer / visible tooltip, only follow the
        // cursor anchor (no timer churn).
        anchor_ = screenAnchor;
        if (visible_) layoutAndPlace();
        return;
    }
    // New target: drop the old one and arm one 450 ms one-shot timer.
    hideInternal();
    owner_ = owner;
    anchor_ = screenAnchor;
    targetText_ = std::move(text);
    if (!ensureWindow()) {
        targetText_.clear();
        return;
    }
    timer_ = ::SetTimer(hwnd_, kDelayTimerId, kDelayMs, nullptr);
}

void TooltipPopup::showNow() {
    if (hwnd_ == nullptr || targetText_.empty() || !initialized()) return;
    IDWriteTextFormat* format = fonts_->uiSmall();
    const float singleLine = fonts_->measureWidth(targetText_, format);
    widthDip_ = std::min(singleLine, kMaxTextWidthDip) + kPaddingXDip * 2.0f;
    heightDip_ = fonts_->measureHeight(targetText_, format, widthDip_ - kPaddingXDip * 2.0f,
                                      true) +
                 kPaddingYDip * 2.0f;
    dpi_ = ::GetDpiForWindow(owner_);
    if (dpi_ == 0) dpi_ = 96;
    if (contextReady_) context_.forceDpi(dpi_);  // cross-monitor DPI refresh
    layoutAndPlace();
    if (hwnd_ != nullptr) {
        ::ShowWindow(hwnd_, SW_SHOWNOACTIVATE);
        visible_ = true;
        ::InvalidateRect(hwnd_, nullptr, FALSE);
    }
}

void TooltipPopup::layoutAndPlace() {
    if (hwnd_ == nullptr) return;
    const float scaleValue = static_cast<float>(dpi_) / 96.0f;
    const int widthPx = std::max(1, static_cast<int>(std::lround(widthDip_ * scaleValue)));
    const int heightPx = std::max(1, static_cast<int>(std::lround(heightDip_ * scaleValue)));
    POINT point{anchor_.x + kAnchorOffsetX, anchor_.y + kAnchorOffsetY};
    MONITORINFO info{};
    info.cbSize = sizeof(info);
    const HMONITOR monitor = ::MonitorFromPoint(anchor_, MONITOR_DEFAULTTONEAREST);
    if (monitor != nullptr && ::GetMonitorInfoW(monitor, &info) != FALSE) {
        const int minX = static_cast<int>(info.rcWork.left) + 2;
        const int maxX = static_cast<int>(info.rcWork.right) - widthPx - 2;
        const int minY = static_cast<int>(info.rcWork.top) + 2;
        const int maxY = static_cast<int>(info.rcWork.bottom) - heightPx - 2;
        point.x = static_cast<LONG>(
            std::clamp(static_cast<int>(point.x), minX, std::max(minX, maxX)));
        point.y = static_cast<LONG>(
            std::clamp(static_cast<int>(point.y), minY, std::max(minY, maxY)));
    }
    ::SetWindowPos(hwnd_, HWND_TOPMOST, point.x, point.y, widthPx, heightPx,
                   SWP_NOACTIVATE | SWP_SHOWWINDOW);
    // The popup window is reused across targets, so the render target must follow
    // every resize or the next tooltip would paint at the previous pixel size.
    if (contextReady_) {
        context_.forceDpi(dpi_);
        context_.onSize(static_cast<UINT>(widthPx), static_cast<UINT>(heightPx));
    }
    if (visible_) ::InvalidateRect(hwnd_, nullptr, FALSE);
}

void TooltipPopup::paint() {
    if (hwnd_ == nullptr || !initialized()) return;
    if (!contextReady_) {
        std::string error;
        if (!context_.initialize(hwnd_, &error)) return;
        context_.forceDpi(dpi_);
        contextReady_ = true;
    }
    if (!context_.beginDraw()) return;
    const Theme& theme = theme_->theme();
    const RectF bounds = RectF::FromXYWH(0.0f, 0.0f, widthDip_, heightDip_);
    context_.clear(theme.surfaceOverlay);
    context_.fillRoundedRect(bounds, kCornerRadiusDip, theme.surfaceOverlay);
    context_.strokeRoundedRect(bounds.inset(0.5f), kCornerRadiusDip, theme.popupBorder, 1.0f);
    context_.drawText(targetText_, fonts_->uiSmall(), bounds.inset(kPaddingXDip, kPaddingYDip),
                      theme.popupForeground, DWRITE_TEXT_ALIGNMENT_LEADING,
                      DWRITE_PARAGRAPH_ALIGNMENT_NEAR, true, true);
    context_.endDraw();
}

LRESULT CALLBACK TooltipPopup::StaticWndProc(HWND hwnd, UINT message, WPARAM wParam,
                                             LPARAM lParam) {
    if (message == WM_NCCREATE) {
        const auto* create = reinterpret_cast<const CREATESTRUCTW*>(lParam);
        auto* self = static_cast<TooltipPopup*>(create->lpCreateParams);
        if (self != nullptr) {
            self->hwnd_ = hwnd;
            ::SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
            return self->proc(hwnd, message, wParam, lParam);
        }
    }
    auto* self = reinterpret_cast<TooltipPopup*>(::GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (self != nullptr) return self->proc(hwnd, message, wParam, lParam);
    return ::DefWindowProcW(hwnd, message, wParam, lParam);
}

LRESULT TooltipPopup::proc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
    switch (message) {
        case WM_NCCREATE:
            return TRUE;
        case WM_PAINT: {
            PAINTSTRUCT paintStruct{};
            ::BeginPaint(hwnd, &paintStruct);
            paint();
            ::EndPaint(hwnd, &paintStruct);
            return 0;
        }
        case WM_ERASEBKGND:
            return TRUE;
        case WM_TIMER:
            if (wParam == kDelayTimerId) {
                killDelayTimer();
                showNow();
                return 0;
            }
            break;
        case WM_MOUSEACTIVATE:
            return MA_NOACTIVATE;
        case WM_NCHITTEST:
            // Click-through: the tooltip must never block the control below it.
            return HTTRANSPARENT;
        case WM_DESTROY:
            killDelayTimer();
            hwnd_ = nullptr;
            visible_ = false;
            contextReady_ = false;
            return 0;
        default:
            break;
    }
    return ::DefWindowProcW(hwnd, message, wParam, lParam);
}

}  // namespace npide::ui
