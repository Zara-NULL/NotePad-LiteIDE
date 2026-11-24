// SPDX-License-Identifier: MIT
// Self-drawn theme-aware popup menu implementation (GUI-TAB-02).
#include "ui/ThemedPopupMenu.hpp"

#include <windowsx.h>

#include <dwmapi.h>

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <cmath>

#include "ui/FontManager.hpp"
#include "ui/ImageAssets.hpp"
#include "ui/ThemeManager.hpp"

#pragma comment(lib, "dwmapi.lib")

namespace npide::ui {
namespace {

constexpr wchar_t kPopupClass[] = L"NoteIDE.ThemedPopupMenu";
constexpr float kRowHeightDip = 26.0f;
constexpr float kSeparatorHeightDip = 9.0f;
constexpr float kPaddingDip = 6.0f;
constexpr float kCheckColumnDip = 22.0f;
constexpr float kShortcutGapDip = 24.0f;
constexpr float kCornerRadiusDip = 8.0f;
constexpr float kMinWidthDip = 156.0f;
constexpr float kMaxWidthDip = 420.0f;
// Public documented DWM attribute (Windows 11): DWMWA_WINDOW_CORNER_PREFERENCE.
constexpr DWORD kDwmWindowCornerPreference = 33;
constexpr int kDwmWindowCornerRound = 2;

}  // namespace

ThemedPopupMenu::~ThemedPopupMenu() = default;

void ThemedPopupMenu::initialize(FontManager* fonts, ThemeManager* theme, ImageAssets* icons) {
    fonts_ = fonts;
    theme_ = theme;
    icons_ = icons;
}

void ThemedPopupMenu::ensureClass() {
    if (classRegistered_) return;
    WNDCLASSEXW windowClass{};
    windowClass.cbSize = sizeof(windowClass);
    windowClass.style = CS_DROPSHADOW;
    windowClass.lpfnWndProc = &ThemedPopupMenu::StaticWndProc;
    windowClass.hInstance = ::GetModuleHandleW(nullptr);
    windowClass.hCursor = ::LoadCursorW(nullptr, IDC_ARROW);
    windowClass.lpszClassName = kPopupClass;
    if (::RegisterClassExW(&windowClass) != 0 || ::GetLastError() == ERROR_CLASS_ALREADY_EXISTS) {
        classRegistered_ = true;
    }
}

int ThemedPopupMenu::firstEnabledRow() const {
    for (std::size_t i = 0; i < items_.size(); ++i) {
        if (!items_[i].separator && items_[i].enabled) return static_cast<int>(i);
    }
    return -1;
}

int ThemedPopupMenu::highlightableCount() const {
    int count = 0;
    for (const auto& item : items_) {
        if (!item.separator) ++count;
    }
    return count;
}

void ThemedPopupMenu::moveHighlight(int delta) {
    if (items_.empty()) return;
    const int count = static_cast<int>(items_.size());
    int index = hoverRow_ < 0 ? (delta > 0 ? -1 : count) : hoverRow_;
    for (int step = 0; step < count; ++step) {
        index += delta;
        if (index < 0) index = count - 1;
        if (index >= count) index = 0;
        if (!items_[static_cast<std::size_t>(index)].separator &&
            items_[static_cast<std::size_t>(index)].enabled) {
            hoverRow_ = index;
            ensureRowVisible(index);
            ::InvalidateRect(hwnd_, nullptr, FALSE);
            return;
        }
    }
}

int ThemedPopupMenu::hitRow(POINT clientPoint) const {
    if (clientPoint.x < 0 || clientPoint.y < 0) return -1;
    RECT clientRect{};
    if (hwnd_ != nullptr && ::GetClientRect(hwnd_, &clientRect) != FALSE) {
        if (clientPoint.x >= clientRect.right || clientPoint.y >= clientRect.bottom) return -1;
    }
    const float scaleValue = static_cast<float>(dpi_) / 96.0f;
    // v1.3.0 (RAC-52): translate the viewport point into list coordinates.
    const float y = static_cast<float>(clientPoint.y) / scaleValue + scrollDip_;
    float top = kPaddingDip;
    for (std::size_t i = 0; i < items_.size(); ++i) {
        const float rowHeight = items_[i].separator ? kSeparatorHeightDip : kRowHeightDip;
        if (y >= top && y < top + rowHeight) {
            return items_[i].separator ? -1 : static_cast<int>(i);
        }
        top += rowHeight;
    }
    return -1;
}

void ThemedPopupMenu::layoutWindow() {
    if (hwnd_ == nullptr) return;
    const float scaleValue = static_cast<float>(dpi_) / 96.0f;
    const int widthPx = std::max(1, static_cast<int>(std::lround(widthDip_ * scaleValue)));
    const int heightPx = std::max(1, static_cast<int>(std::lround(heightDip_ * scaleValue)));
    int x = originPx_.x;
    int y = originPx_.y;
    MONITORINFO info{};
    info.cbSize = sizeof(info);
    const HMONITOR monitor = ::MonitorFromPoint(originPx_, MONITOR_DEFAULTTONEAREST);
    if (monitor != nullptr && ::GetMonitorInfoW(monitor, &info) != FALSE) {
        // v1.3.0 (RAC-52): a menu can be wider/taller than the work area (e.g. the
        // installed-font list). Guard both bounds explicitly - std::clamp with
        // low > high is undefined behaviour and used to fail-fast the process.
        const int lowX = static_cast<int>(info.rcWork.left) + 2;
        const int highX = static_cast<int>(info.rcWork.right) - widthPx - 2;
        x = highX < lowX ? lowX : std::clamp(x, lowX, highX);
        const int lowY = static_cast<int>(info.rcWork.top) + 2;
        const int highY = static_cast<int>(info.rcWork.bottom) - heightPx - 2;
        y = highY < lowY ? lowY : std::clamp(y, lowY, highY);
    }
    ::SetWindowPos(hwnd_, HWND_TOPMOST, x, y, widthPx, heightPx, SWP_NOACTIVATE);
}

void ThemedPopupMenu::paint() {
    if (hwnd_ == nullptr) return;
    if (!contextReady_) {
        std::string error;
        if (!context_.initialize(hwnd_, &error)) return;
        context_.forceDpi(dpi_);
        contextReady_ = true;
    }
    if (!context_.beginDraw()) return;
    const Theme& theme = theme_->theme();
    const float scaleValue = static_cast<float>(dpi_) / 96.0f;
    const float width = widthDip_;
    const float height = heightDip_;
    context_.clear(theme.surfaceElevated);
    const RectF bounds = RectF::FromXYWH(0.0f, 0.0f, width, height);
    context_.fillRoundedRect(bounds, kCornerRadiusDip, theme.surfaceElevated);
    context_.strokeRoundedRect(bounds.inset(0.5f), kCornerRadiusDip, theme.popupBorder, 1.0f);
    (void)scaleValue;
    // v1.3.0 (RAC-52): draw the sliced viewport of a scrollable list.
    float top = kPaddingDip - scrollDip_;
    const float viewportBottom = height;
    for (std::size_t i = 0; i < items_.size(); ++i) {
        const ThemedMenuItem& item = items_[i];
        if (item.separator) {
            const float y = top + kSeparatorHeightDip * 0.5f;
            if (y >= -kSeparatorHeightDip && y <= viewportBottom + kSeparatorHeightDip) {
                context_.drawLine({kPaddingDip, y}, {width - kPaddingDip, y},
                                  theme.popupBorder, 1.0f);
            }
            top += kSeparatorHeightDip;
            continue;
        }
        if (top + kRowHeightDip <= 0.0f || top >= viewportBottom) {
            top += kRowHeightDip;  // row fully outside the viewport: skip drawing
            continue;
        }
        const RectF row = RectF::FromXYWH(kPaddingDip, top, width - kPaddingDip * 2.0f,
                                          kRowHeightDip);
        const bool hovered = static_cast<int>(i) == hoverRow_ && item.enabled;
        if (hovered) {
            context_.fillRoundedRect(row.inset(0.0f, 1.0f), 4.0f, theme.popupSelectionBackground);
        }
        const D2D1_COLOR_F foreground =
            item.enabled ? (hovered ? theme.popupSelectionForeground : theme.popupForeground)
                         : WithAlpha(theme.popupMutedForeground, 0.55f);
        if (item.checked) {
            const RectF checkBox = RectF::FromXYWH(row.left + 5.0f, row.center().y - 6.0f, 12.0f,
                                                   12.0f);
            if (icons_ != nullptr) {
                icons_->draw(context_, IconId::Check, checkBox,
                             item.enabled ? theme.accent : WithAlpha(theme.accent, 0.55f));
            } else {
                context_.fillCircle(checkBox.center(), 3.0f, theme.accent);
            }
        }
        const float labelLeft = row.left + kCheckColumnDip;
        float labelRight = row.right - kPaddingDip;
        if (!item.shortcut.empty()) {
            const float shortcutWidth = fonts_->measureWidth(item.shortcut, fonts_->uiSmall());
            labelRight -= shortcutWidth + kShortcutGapDip;
            context_.drawText(
                item.shortcut, fonts_->uiSmall(),
                RectF::FromXYWH(row.right - kPaddingDip - shortcutWidth, top, shortcutWidth,
                                kRowHeightDip),
                item.enabled ? theme.popupMutedForeground
                             : WithAlpha(theme.popupMutedForeground, 0.45f),
                DWRITE_TEXT_ALIGNMENT_TRAILING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true);
        }
        context_.drawText(item.label, fonts_->uiSmall(),
                          RectF::FromXYWH(labelLeft, top, std::max(8.0f, labelRight - labelLeft),
                                          kRowHeightDip),
                          foreground, DWRITE_TEXT_ALIGNMENT_LEADING,
                          DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true);
        top += kRowHeightDip;
    }
    if (scrollable_ && contentHeightDip_ > heightDip_ + 0.5f) {
        // Thin scroll indicator so the user sees the list continues.
        const float trackTop = kPaddingDip;
        const float trackBottom = heightDip_ - kPaddingDip;
        const float trackHeight = std::max(1.0f, trackBottom - trackTop);
        const float thumbHeight =
            std::max(18.0f, trackHeight * (heightDip_ / contentHeightDip_));
        const float maxScroll = contentHeightDip_ - heightDip_;
        const float ratio = maxScroll > 0.0f ? std::min(1.0f, scrollDip_ / maxScroll) : 0.0f;
        const float thumbTop = trackTop + (trackHeight - thumbHeight) * ratio;
        const float indicatorX = width - kPaddingDip * 0.5f - 1.5f;
        context_.fillRoundedRect(
            RectF::FromXYWH(indicatorX, thumbTop, 3.0f, thumbHeight), 1.5f,
            WithAlpha(theme.popupMutedForeground, 0.55f));
    }
    context_.endDraw();
}

void ThemedPopupMenu::finish(UINT id) {
    result_ = id;
    running_ = false;
    if (hwnd_ != nullptr) {
        ::ReleaseCapture();
        ::ShowWindow(hwnd_, SW_HIDE);
    }
}

float ThemedPopupMenu::rowTopDip(int row) const {
    float top = kPaddingDip;
    const int clamped = std::clamp(row, 0, static_cast<int>(items_.size()) - 1);
    for (int index = 0; index < clamped; ++index) {
        top += items_[static_cast<std::size_t>(index)].separator ? kSeparatorHeightDip
                                                                  : kRowHeightDip;
    }
    return top;
}

void ThemedPopupMenu::ensureRowVisible(int row) {
    if (!scrollable_ || row < 0 || row >= static_cast<int>(items_.size())) return;
    const float rowTop = rowTopDip(row);
    const float rowHeight = items_[static_cast<std::size_t>(row)].separator
                                ? kSeparatorHeightDip
                                : kRowHeightDip;
    const float maxScroll = std::max(0.0f, contentHeightDip_ - heightDip_);
    if (rowTop < scrollDip_ + kPaddingDip) {
        scrollDip_ = std::max(0.0f, rowTop - kPaddingDip);
    } else if (rowTop + rowHeight > scrollDip_ + heightDip_ - kPaddingDip) {
        scrollDip_ = std::min(maxScroll, rowTop + rowHeight + kPaddingDip - heightDip_);
    }
    scrollDip_ = std::clamp(scrollDip_, 0.0f, maxScroll);
}

void ThemedPopupMenu::scrollBy(float deltaDip) {
    if (!scrollable_) return;
    const float maxScroll = std::max(0.0f, contentHeightDip_ - heightDip_);
    const float next = std::clamp(scrollDip_ + deltaDip, 0.0f, maxScroll);
    if (std::fabs(next - scrollDip_) < 0.01f) return;
    scrollDip_ = next;
    ::InvalidateRect(hwnd_, nullptr, FALSE);
}

bool ThemedPopupMenu::openPopup(HWND owner, std::vector<ThemedMenuItem> items,
                                POINT screenAnchor, bool alignBottom) {
    if (!initialized() || owner == nullptr || items.empty()) return false;
    ensureClass();
    items_ = std::move(items);
    owner_ = owner;
    result_ = 0;
    hoverRow_ = firstEnabledRow();
    running_ = false;
    pressedRow_ = -1;
    focusGained_ = false;
    suppressCaptureLost_ = false;
    ignoreLeftRelease_ = false;
    ignoreRightRelease_ = false;
    dpi_ = ::GetDpiForWindow(owner);
    if (dpi_ == 0) dpi_ = 96;
    const float scaleValue = static_cast<float>(dpi_) / 96.0f;

    // Measure the widest label / shortcut pair.
    float labelWidth = 0.0f;
    float shortcutWidth = 0.0f;
    float height = kPaddingDip * 2.0f;
    for (const auto& item : items_) {
        if (item.separator) {
            height += kSeparatorHeightDip;
            continue;
        }
        height += kRowHeightDip;
        labelWidth = std::max(labelWidth, fonts_->measureWidth(item.label, fonts_->uiSmall()));
        if (!item.shortcut.empty()) {
            shortcutWidth =
                std::max(shortcutWidth, fonts_->measureWidth(item.shortcut, fonts_->uiSmall()) +
                                            kShortcutGapDip);
        }
    }
    widthDip_ = std::clamp(kCheckColumnDip + labelWidth + shortcutWidth + kPaddingDip * 3.0f,
                           kMinWidthDip, kMaxWidthDip);
    // v1.3.0 (BR-57 / RAC-52): long lists (every installed monospace family) must
    // scroll inside the monitor work area. Before this, the popup window was
    // created taller than the screen and layoutWindow() hit an inverted
    // std::clamp (undefined behaviour -> process fail-fast on the font dropdown).
    contentHeightDip_ = height;
    scrollDip_ = 0.0f;
    float workHeightDip = 0.0f;
    MONITORINFO monitorInfo{};
    monitorInfo.cbSize = sizeof(monitorInfo);
    const HMONITOR monitor = ::MonitorFromPoint(screenAnchor, MONITOR_DEFAULTTONEAREST);
    if (monitor != nullptr && ::GetMonitorInfoW(monitor, &monitorInfo) != FALSE) {
        workHeightDip =
            static_cast<float>(monitorInfo.rcWork.bottom - monitorInfo.rcWork.top) / scaleValue;
    }
    maxVisibleHeightDip_ = workHeightDip > 0.0f ? workHeightDip - 16.0f : height;
    // Debug/screenshot hook (documented in README §5.1): force a short viewport so
    // the scrolling behaviour of long menus can be captured and asserted on a
    // large monitor, where the natural cap would never engage.
    wchar_t heightOverride[32] = {};
    if (::GetEnvironmentVariableW(L"NPIDE_POPUP_MAX_HEIGHT_DIP", heightOverride,
                                  static_cast<DWORD>(std::size(heightOverride))) > 0) {
        const int requested = ::_wtoi(heightOverride);
        if (requested > 0) {
            maxVisibleHeightDip_ = std::min(maxVisibleHeightDip_, static_cast<float>(requested));
        }
    }
    heightDip_ = std::min(height, std::max(kRowHeightDip * 2.0f, maxVisibleHeightDip_));
    scrollable_ = heightDip_ + 0.5f < contentHeightDip_;
    const int heightPx = static_cast<int>(std::lround(heightDip_ * scaleValue));
    originPx_ = screenAnchor;
    if (alignBottom) originPx_.y = screenAnchor.y - heightPx;

    hwnd_ = ::CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_TOPMOST, kPopupClass, L"",
                              WS_POPUP | WS_CLIPCHILDREN | WS_CLIPSIBLINGS, 0, 0, 10, 10, owner,
                              nullptr, ::GetModuleHandleW(nullptr), this);
    if (hwnd_ == nullptr) {
        items_.clear();
        return false;
    }
    const int preference = kDwmWindowCornerRound;
    ::DwmSetWindowAttribute(hwnd_, kDwmWindowCornerPreference, &preference, sizeof(preference));
    // v1.2.0: the popup's own window can report a different effective DPI than
    // its owner (DPI-virtualized owner / mixed-monitor layout). Rendering the
    // content with the popup DPI while sizing with the owner DPI clipped the
    // last menu rows (e.g. 转到定义 / 预览定义 / 查找所有引用). Measure the
    // height against the popup's own DPI so every row stays reachable.
    const UINT popupDpi = ::GetDpiForWindow(hwnd_);
    if (popupDpi != 0 && popupDpi != dpi_) {
        dpi_ = popupDpi;
        const float popupScale = static_cast<float>(dpi_) / 96.0f;
        const int correctedHeightPx =
            static_cast<int>(std::lround(heightDip_ * popupScale));
        originPx_ = screenAnchor;
        if (alignBottom) originPx_.y = screenAnchor.y - correctedHeightPx;
    }
    layoutWindow();
    return true;
}

UINT ThemedPopupMenu::show(HWND owner, std::vector<ThemedMenuItem> items, POINT screenAnchor,
                           bool alignBottom, OpenTrigger trigger) {
    if (!openPopup(owner, std::move(items), screenAnchor, alignBottom)) return 0;
    running_ = true;
    // FUNC-R5-01: ignore only the release that belongs to the opening gesture.
    ignoreLeftRelease_ = trigger == OpenTrigger::LeftClick;
    ignoreRightRelease_ = trigger == OpenTrigger::RightClick;
    // FUNC-R6-06: trust the physical button state as well (synthetic/replayed
    // clicks and mixed keyboard+mouse gestures must not close instantly).
    if ((::GetKeyState(VK_LBUTTON) & 0x8000) != 0) ignoreLeftRelease_ = true;
    if ((::GetKeyState(VK_RBUTTON) & 0x8000) != 0) ignoreRightRelease_ = true;
    // The host may still own the mouse capture (it opened us from its own mouse
    // handler). Release it first so the popup can take over cleanly.
    if (::GetCapture() != nullptr) ::ReleaseCapture();
    ::ShowWindow(hwnd_, SW_SHOWNOACTIVATE);
    // SetFocus synchronously notifies the previous capture owner with
    // WM_CAPTURECHANGED; a popup must never treat that bookkeeping message as
    // "capture lost" and destroy itself before the loop even starts.
    suppressCaptureLost_ = true;
    ::SetFocus(hwnd_);
    ::SetCapture(hwnd_);
    suppressCaptureLost_ = false;
    if (::GetCapture() != hwnd_) ::SetCapture(hwnd_);  // robustness retry
    ::InvalidateRect(hwnd_, nullptr, FALSE);

    while (running_) {
        MSG message{};
        if (!::PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
            ::WaitMessage();
            continue;
        }
        if (message.message == WM_QUIT) {
            running_ = false;
            ::PostQuitMessage(static_cast<int>(message.wParam));
            break;
        }
        ::TranslateMessage(&message);
        ::DispatchMessageW(&message);
        // The owner may be destroyed by a timer/message while the nested loop
        // is running (e.g. --smoke); never keep a popup on a dead owner.
        if (owner_ == nullptr || ::IsWindow(owner_) == 0) {
            running_ = false;
        }
    }
    if (hwnd_ != nullptr) ::DestroyWindow(hwnd_);
    hwnd_ = nullptr;
    context_.shutdown();
    contextReady_ = false;
    items_.clear();
    return result_;
}

void ThemedPopupMenu::showForCapture(HWND owner, std::vector<ThemedMenuItem> items,
                                     POINT screenAnchor, bool alignBottom) {
    // --menu-capture debug path: no nested loop, no capture/focus. The owned
    // WS_POPUP window is destroyed together with `owner` (or at process exit).
    if (!openPopup(owner, std::move(items), screenAnchor, alignBottom)) return;
    ::ShowWindow(hwnd_, SW_SHOWNOACTIVATE);
    ::InvalidateRect(hwnd_, nullptr, FALSE);
    ::UpdateWindow(hwnd_);
}

LRESULT CALLBACK ThemedPopupMenu::StaticWndProc(HWND hwnd, UINT message, WPARAM wParam,
                                                LPARAM lParam) {
    if (message == WM_NCCREATE) {
        const auto* create = reinterpret_cast<const CREATESTRUCTW*>(lParam);
        auto* self = static_cast<ThemedPopupMenu*>(create->lpCreateParams);
        if (self != nullptr) {
            self->hwnd_ = hwnd;
            ::SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
            return self->proc(hwnd, message, wParam, lParam);
        }
    }
    auto* self = reinterpret_cast<ThemedPopupMenu*>(::GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (self != nullptr) return self->proc(hwnd, message, wParam, lParam);
    return ::DefWindowProcW(hwnd, message, wParam, lParam);
}

LRESULT ThemedPopupMenu::proc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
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
        case WM_MOUSEMOVE: {
            POINT point{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
            const int row = hitRow(point);
            if (row != hoverRow_) {
                hoverRow_ = row;
                ::InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        }
        case WM_LBUTTONDOWN: {
            POINT point{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
            RECT clientRect{};
            ::GetClientRect(hwnd, &clientRect);
            if (point.x < 0 || point.y < 0 || point.x >= clientRect.right ||
                point.y >= clientRect.bottom) {
                finish(0);
                return 0;
            }
            pressedRow_ = hitRow(point);
            if (pressedRow_ >= 0) {
                hoverRow_ = pressedRow_;
                ::InvalidateRect(hwnd, nullptr, FALSE);
            }
            ::SetCapture(hwnd);
            return 0;
        }
        case WM_RBUTTONDOWN: {
            POINT point{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
            RECT clientRect{};
            ::GetClientRect(hwnd, &clientRect);
            if (point.x < 0 || point.y < 0 || point.x >= clientRect.right ||
                point.y >= clientRect.bottom) {
                finish(0);
            }
            return 0;
        }
        case WM_LBUTTONUP: {
            if (ignoreLeftRelease_) {
                ignoreLeftRelease_ = false;
                return 0;
            }
            POINT point{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
            RECT clientRect{};
            ::GetClientRect(hwnd, &clientRect);
            if (point.x < 0 || point.y < 0 || point.x >= clientRect.right ||
                point.y >= clientRect.bottom) {
                finish(0);
                return 0;
            }
            const int row = hitRow(point);
            if (row < 0) {
                // Separator / icon gutter: keep the menu open (FUNC-R6-06).
                pressedRow_ = -1;
                return 0;
            }
            if (!items_[static_cast<std::size_t>(row)].enabled) {
                // Disabled entry: no action, menu stays open.
                pressedRow_ = -1;
                return 0;
            }
            if (row == pressedRow_) {
                finish(items_[static_cast<std::size_t>(row)].id);
            } else {
                finish(0);
            }
            pressedRow_ = -1;
            return 0;
        }
        case WM_RBUTTONUP: {
            if (ignoreRightRelease_) {
                ignoreRightRelease_ = false;
                return 0;
            }
            finish(0);
            return 0;
        }
        case WM_KEYDOWN:
            switch (wParam) {
                case VK_UP:
                    moveHighlight(-1);
                    return 0;
                case VK_DOWN:
                    moveHighlight(1);
                    return 0;
                case VK_LEFT:
                case VK_RIGHT:
                case VK_HOME: {
                    hoverRow_ = firstEnabledRow();
                    ensureRowVisible(hoverRow_);
                    ::InvalidateRect(hwnd, nullptr, FALSE);
                    return 0;
                }
                case VK_END: {
                    for (int i = static_cast<int>(items_.size()) - 1; i >= 0; --i) {
                        if (!items_[static_cast<std::size_t>(i)].separator &&
                            items_[static_cast<std::size_t>(i)].enabled) {
                            hoverRow_ = i;
                            break;
                        }
                    }
                    ensureRowVisible(hoverRow_);
                    ::InvalidateRect(hwnd, nullptr, FALSE);
                    return 0;
                }
                case VK_RETURN:
                    if (hoverRow_ >= 0 && hoverRow_ < static_cast<int>(items_.size()) &&
                        items_[static_cast<std::size_t>(hoverRow_)].enabled) {
                        finish(items_[static_cast<std::size_t>(hoverRow_)].id);
                    } else {
                        finish(0);
                    }
                    return 0;
                case VK_ESCAPE:
                    finish(0);
                    return 0;
                default:
                    break;
            }
            return 0;
        case WM_MOUSEWHEEL: {
            // v1.3.0 (RAC-52): the wheel scrolls long lists (installed monospace
            // fonts, very long "all tabs" menus) instead of doing nothing.
            const int delta = GET_WHEEL_DELTA_WPARAM(wParam);
            scrollBy(-static_cast<float>(delta) / static_cast<float>(WHEEL_DELTA) *
                     kRowHeightDip * 3.0f);
            return 0;
        }
        case WM_SETFOCUS:
            focusGained_ = true;
            return 0;
        case WM_KILLFOCUS:
            // Focus bookkeeping during popup setup must not close the menu; the
            // menu is dismissed by outside clicks / capture loss / Esc instead.
            return 0;
        case WM_CAPTURECHANGED:
            if (running_ && !suppressCaptureLost_ && ::GetCapture() != hwnd) finish(0);
            return 0;
        case WM_NCHITTEST:
            return HTCLIENT;
        case WM_DESTROY:
            hwnd_ = nullptr;
            return 0;
        default:
            break;
    }
    return ::DefWindowProcW(hwnd, message, wParam, lParam);
}

}  // namespace npide::ui
