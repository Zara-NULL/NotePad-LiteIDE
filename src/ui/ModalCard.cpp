// SPDX-License-Identifier: MIT
// Self-drawn modal card implementation (v1.1.0 GUI-DLG-05).
#include "ui/ModalCard.hpp"

#include <dwmapi.h>
#include <imm.h>
#include <windowsx.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string_view>

#include "core/Encoding.hpp"
#include "core/Settings.hpp"
#include "core/StringUtil.hpp"
#include "ui/D2DContext.hpp"
#include "ui/DpiGeometry.hpp"
#include "ui/FontManager.hpp"
#include "ui/ImageAssets.hpp"
#include "ui/ThemeManager.hpp"

#pragma comment(lib, "dwmapi.lib")
#pragma comment(lib, "imm32.lib")

namespace npide::ui {
namespace {

constexpr wchar_t kCardClass[] = L"NoteIDE.ModalCard";
constexpr float kPadding = 20.0f;
constexpr float kTitleGap = 8.0f;
constexpr float kSectionGap = 12.0f;
constexpr float kButtonHeight = 30.0f;
constexpr float kButtonGap = 8.0f;
constexpr float kInputHeight = 32.0f;
constexpr float kFooterHeight = 18.0f;
constexpr float kMinCardWidth = 340.0f;
constexpr float kMaxBodyHeight = 460.0f;

struct CardVisuals {
    FontManager* fonts = nullptr;
    ThemeManager* theme = nullptr;
    ImageAssets* icons = nullptr;
};

CardVisuals& Injected() {
    static CardVisuals visuals;
    return visuals;
}

std::string& LastInputStorage() {
    static std::string input;
    return input;
}

std::wstring Wide(std::string_view text) { return Utf8ToWide(text); }

struct CardLineLayout {
    const ModalLine* line = nullptr;
    RectF rect;
    float height = 20.0f;
};

struct CardState {
    HWND hwnd = nullptr;
    HWND owner = nullptr;
    const ModalCardSpec* spec = nullptr;
    D2DContext d2d;
    std::unique_ptr<FontManager> ownedFonts;
    std::unique_ptr<ThemeManager> ownedTheme;
    std::unique_ptr<ImageAssets> ownedIcons;
    FontManager* fonts = nullptr;
    ThemeManager* theme = nullptr;
    ImageAssets* icons = nullptr;
    UINT dpi = 96;
    float scale = 1.0f;
    RectF cardRect{};  // local coordinates: left/top are always 0
    float positionX = 0.0f;  // screen DIP position of the card
    float positionY = 0.0f;
    RectF bodyRect{};
    RectF inputRect{};
    RectF footerRect{};
    std::vector<CardLineLayout> lines;
    std::vector<RectF> buttonRects;
    RectF scrollTrack{};
    float contentHeight = 0.0f;
    float scrollY = 0.0f;
    int focused = -1;  // -1 = input field, >= 0 = button index
    int hovered = -2;  // -2 = none, -1 = input, >= 0 = button, -3 = scrollbar
    std::string input;
    std::size_t caret = 0;
    bool selectAll = false;
    std::wstring composition;
    bool running = true;
    bool draggingScroll = false;
    float dragOriginY = 0.0f;
    float dragStartScroll = 0.0f;
    int result = 0;
    float lineHeightNormal = 20.0f;
};

std::size_t PrevUtf8(std::string_view text, std::size_t position) {
    if (position == 0) return 0;
    --position;
    while (position > 0 && (static_cast<unsigned char>(text[position]) & 0xC0) == 0x80) --position;
    return position;
}

std::size_t NextUtf8(std::string_view text, std::size_t position) {
    if (position >= text.size()) return text.size();
    ++position;
    while (position < text.size() && (static_cast<unsigned char>(text[position]) & 0xC0) == 0x80) {
        ++position;
    }
    return position;
}

bool IsRemovalLine(const std::string& text) { return text.rfind("- ", 0) == 0; }
bool IsAdditionLine(const std::string& text) { return text.rfind("+ ", 0) == 0; }

IDWriteTextFormat* FormatFor(CardState& state, ModalLineStyle style) {
    switch (style) {
        case ModalLineStyle::Heading: return state.fonts->uiBold();
        case ModalLineStyle::Mono:
        case ModalLineStyle::Removal:
        case ModalLineStyle::Addition:
            return state.fonts->mono(state.fonts->editorFontSizeDip() * 0.84f);
        case ModalLineStyle::Muted:
        case ModalLineStyle::Error:
        case ModalLineStyle::Success:
        case ModalLineStyle::Normal:
        default: return state.fonts->uiSmall();
    }
}

D2D1_COLOR_F ColorFor(const Theme& theme, ModalLineStyle style) {
    switch (style) {
        case ModalLineStyle::Heading: return theme.popupForeground;
        case ModalLineStyle::Muted: return theme.popupMutedForeground;
        case ModalLineStyle::Error: return theme.badgeError;
        case ModalLineStyle::Success: return theme.badgeL1;
        case ModalLineStyle::Removal: return theme.badgeError;
        case ModalLineStyle::Addition: return theme.badgeL1;
        case ModalLineStyle::Mono:
        case ModalLineStyle::Normal:
        default: return theme.popupForeground;
    }
}

float LineHeightFor(CardState& state, ModalLineStyle style) {
    switch (style) {
        case ModalLineStyle::Heading: return state.fonts->uiLineHeight() * 1.35f + 4.0f;
        case ModalLineStyle::Mono:
        case ModalLineStyle::Removal:
        case ModalLineStyle::Addition:
            return state.fonts->editorLineHeight() * 0.92f + 2.0f;
        default: return state.fonts->uiLineHeight() * 1.1f + 3.0f;
    }
}

int CancelButtonIndex(const CardState& state) {
    for (std::size_t i = 0; i < state.spec->buttons.size(); ++i) {
        if (state.spec->buttons[i].cancel) return static_cast<int>(i);
    }
    return -1;
}

int DefaultButtonIndex(const CardState& state) {
    for (std::size_t i = 0; i < state.spec->buttons.size(); ++i) {
        if (state.spec->buttons[i].defaultFocus) return static_cast<int>(i);
    }
    for (std::size_t i = 0; i < state.spec->buttons.size(); ++i) {
        if (state.spec->buttons[i].primary) return static_cast<int>(i);
    }
    const int cancel = CancelButtonIndex(state);
    return cancel >= 0 ? cancel : static_cast<int>(state.spec->buttons.size()) - 1;
}

void Finish(CardState& state, int buttonId) {
    state.result = buttonId;
    state.running = false;
    if (state.hwnd != nullptr) ::DestroyWindow(state.hwnd);
}

void CancelCard(CardState& state) {
    const int cancel = CancelButtonIndex(state);
    Finish(state, cancel >= 0 ? state.spec->buttons[static_cast<std::size_t>(cancel)].id : 0);
}

void LayoutCard(CardState& state) {
    if (state.spec == nullptr || state.fonts == nullptr) return;
    const ModalCardSpec& spec = *state.spec;
    const UINT dpi = state.dpi;
    state.scale = static_cast<float>(dpi) / 96.0f;
    // Determine available work area of the monitor the owner sits on.
    RECT work{};
    if (state.owner != nullptr) {
        MONITORINFO info{};
        info.cbSize = sizeof(info);
        HMONITOR monitor = ::MonitorFromWindow(state.owner, MONITOR_DEFAULTTONEAREST);
        if (monitor != nullptr && ::GetMonitorInfoW(monitor, &info)) work = info.rcWork;
    }
    if (work.right <= work.left || work.bottom <= work.top) {
        ::SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
    }
    const float workWidth = static_cast<float>(work.right - work.left) / state.scale;
    const float workHeight = static_cast<float>(work.bottom - work.top) / state.scale;
    const float width = std::clamp(spec.width, kMinCardWidth, std::max(kMinCardWidth, workWidth - 40.0f));
    const float textWidth = width - kPadding * 2.0f;

    // Title height.
    float titleHeight = state.fonts->uiLineHeight() * 1.45f + 6.0f;

    // Body measurement (with hard line cap to keep the UI thread safe).
    state.lines.clear();
    float contentHeight = 0.0f;
    const std::size_t lineCount = std::min(spec.lines.size(), spec.maxLines);
    for (std::size_t i = 0; i < lineCount; ++i) {
        CardLineLayout layout;
        layout.line = &spec.lines[i];
        IDWriteTextFormat* format = FormatFor(state, spec.lines[i].style);
        const float measured =
            state.d2d.measureText(spec.lines[i].text, format, textWidth, true).height;
        layout.height = std::max(LineHeightFor(state, spec.lines[i].style), measured + 1.0f);
        contentHeight += layout.height;
        state.lines.push_back(layout);
    }
    if (spec.lines.size() > lineCount) {
        CardLineLayout layout;
        layout.line = nullptr;
        layout.height = state.fonts->uiLineHeight() * 1.2f;
        state.lines.push_back(layout);
        contentHeight += layout.height;
    }
    state.contentHeight = contentHeight;
    const float bodyHeight =
        std::min(contentHeight, std::min(kMaxBodyHeight, std::max(60.0f, workHeight * 0.55f)));
    const bool scrollable = contentHeight > bodyHeight + 0.5f;
    const float inputHeight = spec.hasInput ? (kInputHeight + 10.0f) : 0.0f;

    // Buttons: measure labels.
    state.buttonRects.clear();
    float buttonsWidth = 0.0f;
    for (const auto& button : spec.buttons) {
        const float buttonWidth =
            std::max(96.0f, state.fonts->measureWidth(Wide(button.label), state.fonts->ui()) + 30.0f);
        buttonsWidth += buttonWidth + kButtonGap;
        state.buttonRects.push_back(RectF::FromSize(buttonWidth, kButtonHeight));
    }
    if (!state.buttonRects.empty()) buttonsWidth -= kButtonGap;
    const float footerHeight = spec.footerHint.empty() ? 0.0f : (kFooterHeight + 4.0f);
    const float cardHeight = kPadding + titleHeight + kTitleGap + bodyHeight + inputHeight +
                             (state.buttonRects.empty() ? 0.0f : kSectionGap + kButtonHeight) +
                             footerHeight + kPadding;

    state.positionX = static_cast<float>(work.left) / state.scale +
                      std::max(0.0f, (workWidth - width) * 0.5f);
    state.positionY = static_cast<float>(work.top) / state.scale +
                      std::max(0.0f, (workHeight - cardHeight) * 0.5f);
    state.cardRect = RectF::FromSize(width, cardHeight);

    float y = kPadding;
    y += titleHeight;
    if (y > kPadding + titleHeight - 0.1f) y += kTitleGap;
    state.bodyRect = RectF::FromXYWH(kPadding, y, textWidth, bodyHeight);
    y += bodyHeight;
    if (spec.hasInput) {
        state.inputRect = RectF::FromXYWH(kPadding + 4.0f, y + 5.0f, textWidth - 8.0f, kInputHeight);
        y += inputHeight;
    }
    if (!state.buttonRects.empty()) {
        y += kSectionGap;
        // Right-aligned buttons.
        float x = width - kPadding - buttonsWidth;
        for (auto& rect : state.buttonRects) {
            rect = RectF::FromXYWH(x, y, rect.width(), rect.height());
            x += rect.width() + kButtonGap;
        }
        y += kButtonHeight;
    }
    state.footerRect = RectF::FromXYWH(kPadding, y + 2.0f, textWidth, kFooterHeight);
    if (scrollable) {
        state.scrollTrack = RectF::FromXYWH(width - kPadding + 2.0f, state.bodyRect.top, 4.0f,
                                            bodyHeight);
    } else {
        state.scrollTrack = {};
        state.scrollY = 0.0f;
    }
}

void ClampScroll(CardState& state) {
    const float viewHeight = state.bodyRect.height();
    state.scrollY =
        std::clamp(state.scrollY, 0.0f, std::max(0.0f, state.contentHeight - viewHeight));
}

void SetCursorForPoint(CardState& state, PointF point) {
    if (!state.inputRect.empty() && state.inputRect.contains(point)) {
        ::SetCursor(::LoadCursorW(nullptr, IDC_IBEAM));
    } else {
        ::SetCursor(::LoadCursorW(nullptr, IDC_ARROW));
    }
}

void SetImeCompositionWindow(CardState& state) {
    if (!state.spec->hasInput) return;
    HIMC context = ::ImmGetContext(state.hwnd);
    if (context == nullptr) return;
    COMPOSITIONFORM form{};
    form.dwStyle = CFS_POINT;
    // Caret position in physical client pixels.
    const std::wstring prefix = Utf8ToWide(
        std::string_view(state.input).substr(0, std::min(state.caret, state.input.size())));
    const float textX =
        state.inputRect.left + 10.0f + state.fonts->measureWidth(prefix, state.fonts->ui());
    form.ptCurrentPos.x = static_cast<LONG>(textX * state.scale);
    form.ptCurrentPos.y =
        static_cast<LONG>((state.inputRect.bottom - 8.0f) * state.scale);
    ::ImmSetCompositionWindow(context, &form);
    ::ImmReleaseContext(state.hwnd, context);
}

void InsertInput(CardState& state, std::string_view utf8) {
    if (!state.spec->hasInput) return;
    if (utf8.empty()) return;
    if (state.selectAll) {
        state.input.clear();
        state.caret = 0;
        state.selectAll = false;
    }
    if (state.input.size() + utf8.size() >
        static_cast<std::size_t>(std::max(1, state.spec->inputMaxLength))) {
        return;
    }
    state.caret = std::min(state.caret, state.input.size());
    state.input.insert(state.caret, utf8);
    state.caret += utf8.size();
    ::InvalidateRect(state.hwnd, nullptr, FALSE);
}

std::wstring ReadClipboardText(HWND hwnd) {
    std::wstring text;
    if (!::OpenClipboard(hwnd)) return text;
    HANDLE data = ::GetClipboardData(CF_UNICODETEXT);
    if (data != nullptr) {
        const auto* wide = static_cast<const wchar_t*>(::GlobalLock(data));
        if (wide != nullptr) {
            text.assign(wide);
            ::GlobalUnlock(data);
        }
    }
    ::CloseClipboard();
    return text;
}

void PaintCard(CardState& state) {
    if (!state.d2d.valid() || state.fonts == nullptr || state.theme == nullptr) return;
    const Theme& theme = state.theme->theme();
    D2DContext& ctx = state.d2d;
    if (!ctx.beginDraw()) return;
    ctx.clear(theme.surfaceOverlay);
    // Card surface: rounded, inner hairline, outer border.
    ctx.fillRoundedRect(state.cardRect, 10.0f, theme.surfaceElevated);
    ctx.strokeRoundedRect(state.cardRect, 10.0f, theme.popupBorder, 1.0f);
    ctx.strokeRoundedRect(state.cardRect.inset(1.0f), 9.0f, theme.strokeInnerBorder, 1.0f);

    const RectF titleRect =
        RectF::FromXYWH(kPadding, kPadding, state.cardRect.width() - kPadding * 2.0f,
                        state.fonts->uiLineHeight() * 1.4f);
    ctx.drawText(state.spec->title, state.fonts->uiBold(), titleRect, theme.popupForeground,
                 DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true);

    // ---- body --------------------------------------------------------------
    ctx.pushClip(state.bodyRect);
    float y = state.bodyRect.top - state.scrollY;
    const float contentWidth = state.bodyRect.width();
    for (const auto& layout : state.lines) {
        if (layout.line == nullptr) {
            ctx.drawText("…（内容过长，已截断）", state.fonts->uiSmall(),
                         RectF::FromXYWH(state.bodyRect.left, y, contentWidth, layout.height),
                         theme.popupMutedForeground, DWRITE_TEXT_ALIGNMENT_LEADING,
                         DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true);
            y += layout.height;
            continue;
        }
        const ModalLine& line = *layout.line;
        if (y + layout.height < state.bodyRect.top || y > state.bodyRect.bottom) {
            y += layout.height;
            continue;
        }
        const RectF rowRect =
            RectF::FromXYWH(state.bodyRect.left, y, contentWidth, layout.height);
        if (line.style == ModalLineStyle::Removal || line.style == ModalLineStyle::Addition) {
            ctx.fillRoundedRect(rowRect, 3.0f,
                                WithAlpha(ColorFor(theme, line.style), 0.12f));
        }
        ctx.drawText(line.text, FormatFor(state, line.style), rowRect,
                     ColorFor(theme, line.style), DWRITE_TEXT_ALIGNMENT_LEADING,
                     DWRITE_PARAGRAPH_ALIGNMENT_CENTER, true, true);
        y += layout.height;
    }
    ctx.popClip();

    // Scrollbar.
    if (!state.scrollTrack.empty()) {
        ctx.fillRoundedRect(state.scrollTrack, 2.0f, WithAlpha(theme.scrollbarTrack, 0.6f));
        const float viewHeight = state.bodyRect.height();
        const float thumbHeight =
            std::max(18.0f, state.scrollTrack.height() * viewHeight / state.contentHeight);
        const float maxScroll = std::max(1.0f, state.contentHeight - viewHeight);
        const float thumbTop =
            state.scrollTrack.top + (state.scrollTrack.height() - thumbHeight) *
                                        std::clamp(state.scrollY / maxScroll, 0.0f, 1.0f);
        ctx.fillRoundedRect(
            RectF::FromXYWH(state.scrollTrack.left, thumbTop, state.scrollTrack.width(),
                            thumbHeight),
            2.0f, theme.scrollbarThumb);
    }

    // ---- input ------------------------------------------------------------
    if (state.spec->hasInput) {
        const bool focused = state.focused == -1;
        if (focused) {
            ctx.strokeRoundedRect(state.inputRect.inset(-2.0f), 7.0f,
                                  WithAlpha(theme.focusRing, 0.4f), 2.0f);
        }
        ctx.fillRoundedRect(state.inputRect, 5.0f, theme.controlBackground);
        ctx.strokeRoundedRect(state.inputRect, 5.0f,
                              focused ? theme.focusRing : theme.popupBorder, 1.0f);
        const float textLeft = state.inputRect.left + 10.0f;
        const float textWidth = state.inputRect.width() - 20.0f;
        if (state.input.empty() && state.composition.empty() &&
            !state.spec->inputPlaceholder.empty()) {
            ctx.drawText(state.spec->inputPlaceholder, state.fonts->ui(),
                         RectF::FromXYWH(textLeft, state.inputRect.top, textWidth,
                                         state.inputRect.height()),
                         theme.popupMutedForeground, DWRITE_TEXT_ALIGNMENT_LEADING,
                         DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true);
        }
        const std::wstring wide = Utf8ToWide(state.input);
        if (state.selectAll && !wide.empty()) {
            ctx.fillRect(RectF::FromXYWH(textLeft, state.inputRect.top + 5.0f,
                                         state.fonts->measureWidth(wide, state.fonts->ui()),
                                         state.inputRect.height() - 10.0f),
                         WithAlpha(theme.accent, 0.24f));
        }
        const std::wstring prefix = Utf8ToWide(
            std::string_view(state.input).substr(0, std::min(state.caret, state.input.size())));
        const float caretX = textLeft + state.fonts->measureWidth(prefix, state.fonts->ui());
        ctx.drawText(wide, state.fonts->ui(),
                     RectF::FromXYWH(textLeft, state.inputRect.top, textWidth,
                                     state.inputRect.height()),
                     theme.popupForeground, DWRITE_TEXT_ALIGNMENT_LEADING,
                     DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true);
        if (!state.composition.empty()) {
            const float compositionWidth =
                state.fonts->measureWidth(state.composition, state.fonts->ui());
            ctx.drawText(state.composition, state.fonts->ui(),
                         RectF::FromXYWH(caretX, state.inputRect.top, std::max(10.0f, textWidth),
                                         state.inputRect.height()),
                         theme.popupForeground, DWRITE_TEXT_ALIGNMENT_LEADING,
                         DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, false);
            ctx.drawLine({caretX, state.inputRect.bottom - 7.0f},
                         {caretX + compositionWidth, state.inputRect.bottom - 7.0f},
                         theme.code.imeUnderline, 1.0f);
        }
        if (focused && !state.selectAll) {
            ctx.drawLine({caretX, state.inputRect.top + 7.0f},
                         {caretX, state.inputRect.bottom - 7.0f}, theme.code.caret, 1.4f);
        }
    }

    // ---- footer hint -------------------------------------------------------
    if (!state.spec->footerHint.empty()) {
        ctx.drawText(state.spec->footerHint, state.fonts->uiSmall(), state.footerRect,
                     theme.popupMutedForeground, DWRITE_TEXT_ALIGNMENT_LEADING,
                     DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true);
    }

    // ---- buttons -----------------------------------------------------------
    for (std::size_t i = 0; i < state.spec->buttons.size() && i < state.buttonRects.size(); ++i) {
        const ModalButton& button = state.spec->buttons[i];
        const RectF rect = state.buttonRects[i].offset(state.cardRect.left, state.cardRect.top);
        const bool focused = state.focused == static_cast<int>(i);
        const bool hovered = state.hovered == static_cast<int>(i);
        if (button.primary) {
            ctx.fillRoundedRect(rect, 5.0f, hovered ? theme.accentHover : theme.accent);
            ctx.drawText(button.label, state.fonts->ui(), rect, theme.accentForeground,
                         DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false,
                         true);
        } else {
            ctx.fillRoundedRect(rect, 5.0f,
                                hovered ? theme.controlHoverBackground : theme.controlBackground);
            ctx.strokeRoundedRect(rect, 5.0f, theme.controlBorder, 1.0f);
            ctx.drawText(button.label, state.fonts->ui(), rect, theme.popupForeground,
                         DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false,
                         true);
        }
        if (focused) {
            ctx.strokeRoundedRect(rect.inset(-2.0f), 7.0f, theme.focusRing, 2.0f);
        }
    }

    if (!state.d2d.endDraw()) {
        ::InvalidateRect(state.hwnd, nullptr, FALSE);
    }
}

void ApplyLayoutToWindow(CardState& state, bool reflow) {
    if (reflow) LayoutCard(state);
    if (state.hwnd == nullptr) return;
    const int widthPx = static_cast<int>(std::lround(state.cardRect.width() * state.scale));
    const int heightPx = static_cast<int>(std::lround(state.cardRect.height() * state.scale));
    const int x = static_cast<int>(std::lround(state.positionX * state.scale));
    const int y = static_cast<int>(std::lround(state.positionY * state.scale));
    ::SetWindowPos(state.hwnd, HWND_TOP, x, y, widthPx, heightPx, SWP_NOACTIVATE);
}

void HandleButtonDown(CardState& state, PointF point) {
    if (!state.inputRect.empty() && state.inputRect.contains(point)) {
        state.focused = -1;
        state.caret = state.input.size();
        // Approximate caret placement by click X.
        const float textLeft = state.inputRect.left + 10.0f;
        const std::wstring wide = Utf8ToWide(state.input);
        if (point.x <= textLeft) {
            state.caret = 0;
        } else {
            // Walk code points and find the closest boundary.
            std::size_t offset = 0;
            std::size_t best = 0;
            float bestDistance = 1.0e9f;
            do {
                const std::wstring prefix = Utf8ToWide(state.input.substr(0, offset));
                const float width = state.fonts->measureWidth(prefix, state.fonts->ui());
                const float distance = std::fabs(textLeft + width - point.x);
                if (distance < bestDistance) {
                    bestDistance = distance;
                    best = offset;
                }
                if (offset >= state.input.size()) break;
                offset = NextUtf8(state.input, offset);
            } while (offset <= state.input.size());
            state.caret = best;
            (void)wide;
        }
        state.selectAll = false;
        SetImeCompositionWindow(state);
        ::InvalidateRect(state.hwnd, nullptr, FALSE);
        return;
    }
    for (std::size_t i = 0; i < state.buttonRects.size(); ++i) {
        const RectF rect = state.buttonRects[i].offset(state.cardRect.left, state.cardRect.top);
        if (!rect.contains(point)) continue;
        Finish(state, state.spec->buttons[i].id);
        return;
    }
    if (!state.scrollTrack.empty() && state.scrollTrack.contains(point)) {
        state.draggingScroll = true;
        state.dragOriginY = point.y;
        state.dragStartScroll = state.scrollY;
        ::SetCapture(state.hwnd);
    }
}

LRESULT CALLBACK CardProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
    auto* state = reinterpret_cast<CardState*>(::GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    switch (message) {
        case WM_NCCREATE: {
            const auto* create = reinterpret_cast<const CREATESTRUCTW*>(lParam);
            state = static_cast<CardState*>(create->lpCreateParams);
            if (state != nullptr) {
                state->hwnd = hwnd;
                ::SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(state));
            }
            return TRUE;
        }
        case WM_CREATE: {
            if (state == nullptr) break;
            std::string error;
            state->d2d.initialize(hwnd, &error);
            state->dpi = ::GetDpiForWindow(hwnd);
            if (state->dpi == 0) state->dpi = 96;
            state->scale = static_cast<float>(state->dpi) / 96.0f;
            const CardVisuals& injected = Injected();
            if (injected.fonts != nullptr && injected.theme != nullptr && injected.icons != nullptr) {
                state->fonts = injected.fonts;
                state->theme = injected.theme;
                state->icons = injected.icons;
            } else {
                state->ownedFonts = std::make_unique<FontManager>();
                state->ownedFonts->initialize(state->d2d.dwriteFactory(), EditorSettings{},
                                              state->scale);
                state->ownedIcons = std::make_unique<ImageAssets>();
                state->ownedIcons->initialize(&state->d2d);
                state->ownedTheme = std::make_unique<ThemeManager>();
                state->ownedTheme->initialize({}, nullptr);
                // Light/dark follows the user's system setting.
                state->ownedTheme->setMode(ThemeMode::System);
                state->fonts = state->ownedFonts.get();
                state->icons = state->ownedIcons.get();
                state->theme = state->ownedTheme.get();
            }
            if (state->spec->hasInput) {
                state->input = state->spec->inputInitial;
                state->caret = state->input.size();
                state->selectAll = true;
                state->focused = -1;
            } else {
                const int cancel = CancelButtonIndex(*state);
                state->focused = cancel >= 0 ? cancel : DefaultButtonIndex(*state);
            }
            ApplyLayoutToWindow(*state, true);
            return 0;
        }
        case WM_SIZE: {
            if (state != nullptr && state->d2d.valid()) {
                state->d2d.onSize(static_cast<UINT>(LOWORD(lParam)),
                                  static_cast<UINT>(HIWORD(lParam)));
                LayoutCard(*state);
                ::InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        }
        case WM_DPICHANGED: {
            if (state != nullptr) {
                // VULN-R5-01: helper resizes to the suggested RECT, then reads
                // the real client pixels and parses the true DPI.
                const DpiChangedArgs dpiArgs = ResolveDpiChanged(hwnd, wParam, lParam);
                state->dpi = static_cast<UINT>(dpiArgs.dpi + 0.5f);
                state->scale = dpiArgs.dpi / 96.0f;
                if (state->ownedFonts) state->ownedFonts->setDpiScale(state->scale);
                if (state->d2d.valid()) {
                    state->d2d.onDpiChanged(dpiArgs.dpi, dpiArgs.width, dpiArgs.height);
                }
                // Re-centre the card at the new scale on the new monitor.
                ApplyLayoutToWindow(*state, true);
                ::InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        }
        case WM_ERASEBKGND:
            return 1;
        case WM_PAINT: {
            PAINTSTRUCT paint{};
            ::BeginPaint(hwnd, &paint);
            if (state != nullptr) PaintCard(*state);
            ::EndPaint(hwnd, &paint);
            return 0;
        }
        case WM_SETCURSOR:
            if (state != nullptr) {
                POINT cursor{};
                ::GetCursorPos(&cursor);
                ::ScreenToClient(hwnd, &cursor);
                SetCursorForPoint(*state,
                                  PointF{static_cast<float>(cursor.x) / state->scale,
                                         static_cast<float>(cursor.y) / state->scale});
                return TRUE;
            }
            break;
        case WM_MOUSEMOVE: {
            if (state == nullptr) break;
            const PointF point{static_cast<float>(GET_X_LPARAM(lParam)) / state->scale,
                               static_cast<float>(GET_Y_LPARAM(lParam)) / state->scale};
            if (state->draggingScroll) {
                const float viewHeight = state->bodyRect.height();
                const float maxScroll = std::max(1.0f, state->contentHeight - viewHeight);
                const float trackHeight =
                    std::max(1.0f, state->scrollTrack.height() - 18.0f);
                state->scrollY = std::clamp(
                    state->dragStartScroll + (point.y - state->dragOriginY) * maxScroll / trackHeight,
                    0.0f, maxScroll);
                ::InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }
            int hovered = -2;
            if (!state->inputRect.empty() && state->inputRect.contains(point)) {
                hovered = -1;
            } else {
                for (std::size_t i = 0; i < state->buttonRects.size(); ++i) {
                    if (state->buttonRects[i]
                            .offset(state->cardRect.left, state->cardRect.top)
                            .contains(point)) {
                        hovered = static_cast<int>(i);
                        break;
                    }
                }
            }
            if (hovered != state->hovered) {
                state->hovered = hovered;
                ::InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        }
        case WM_LBUTTONUP: {
            if (state != nullptr && state->draggingScroll) {
                state->draggingScroll = false;
                ::ReleaseCapture();
            }
            return 0;
        }
        case WM_LBUTTONDOWN: {
            if (state == nullptr) break;
            ::SetFocus(hwnd);
            HandleButtonDown(*state, PointF{static_cast<float>(GET_X_LPARAM(lParam)) / state->scale,
                                            static_cast<float>(GET_Y_LPARAM(lParam)) / state->scale});
            ::InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        case WM_MOUSEWHEEL: {
            if (state == nullptr) break;
            const int delta = GET_WHEEL_DELTA_WPARAM(wParam);
            state->scrollY -= static_cast<float>(delta) / WHEEL_DELTA * 48.0f;
            ClampScroll(*state);
            ::InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        case WM_KEYDOWN: {
            if (state == nullptr) break;
            const int key = static_cast<int>(wParam);
            const bool shift = (::GetKeyState(VK_SHIFT) & 0x8000) != 0;
            const bool ctrl = (::GetKeyState(VK_CONTROL) & 0x8000) != 0;
            if (key == VK_ESCAPE) {
                CancelCard(*state);
                return 0;
            }
            if (key == VK_TAB) {
                const int total = static_cast<int>(state->spec->buttons.size()) +
                                  (state->spec->hasInput ? 1 : 0);
                if (total <= 0) return 0;
                int index = state->focused == -1 ? 0 : state->focused + 1;
                if (shift) index = state->focused <= -1 ? total - 1 : state->focused - 1;
                if (index < 0) index = total - 1;
                if (index >= total) index = 0;
                if (state->spec->hasInput) {
                    state->focused = index - 1;  // 0 -> input (-1), rest -> button
                } else {
                    state->focused = index;
                }
                ::InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }
            if (state->focused == -1 && state->spec->hasInput) {
                switch (key) {
                    case VK_BACK:
                        if (state->selectAll) {
                            state->input.clear();
                            state->caret = 0;
                            state->selectAll = false;
                        } else if (state->caret > 0) {
                            const std::size_t previous = PrevUtf8(state->input, state->caret);
                            state->input.erase(previous, state->caret - previous);
                            state->caret = previous;
                        }
                        ::InvalidateRect(hwnd, nullptr, FALSE);
                        return 0;
                    case VK_DELETE:
                        if (state->selectAll) {
                            state->input.clear();
                            state->caret = 0;
                            state->selectAll = false;
                        } else if (state->caret < state->input.size()) {
                            const std::size_t next = NextUtf8(state->input, state->caret);
                            state->input.erase(state->caret, next - state->caret);
                        }
                        ::InvalidateRect(hwnd, nullptr, FALSE);
                        return 0;
                    case VK_LEFT:
                        if (state->selectAll) {
                            state->selectAll = false;
                        } else {
                            state->caret = PrevUtf8(state->input, state->caret);
                        }
                        SetImeCompositionWindow(*state);
                        ::InvalidateRect(hwnd, nullptr, FALSE);
                        return 0;
                    case VK_RIGHT:
                        if (state->selectAll) {
                            state->selectAll = false;
                        } else {
                            state->caret = NextUtf8(state->input, state->caret);
                        }
                        SetImeCompositionWindow(*state);
                        ::InvalidateRect(hwnd, nullptr, FALSE);
                        return 0;
                    case VK_HOME:
                        state->caret = 0;
                        state->selectAll = false;
                        ::InvalidateRect(hwnd, nullptr, FALSE);
                        return 0;
                    case VK_END:
                        state->caret = state->input.size();
                        state->selectAll = false;
                        ::InvalidateRect(hwnd, nullptr, FALSE);
                        return 0;
                    case 'A':
                        if (ctrl) {
                            state->selectAll = true;
                            ::InvalidateRect(hwnd, nullptr, FALSE);
                            return 0;
                        }
                        break;
                    case 'V':
                        if (ctrl) {
                            const std::wstring clipboard = ReadClipboardText(hwnd);
                            if (!clipboard.empty()) InsertInput(*state, Utf16ToUtf8(clipboard));
                            return 0;
                        }
                        break;
                    case 'X':
                        if (ctrl) {
                            state->input.clear();
                            state->caret = 0;
                            state->selectAll = false;
                            ::InvalidateRect(hwnd, nullptr, FALSE);
                            return 0;
                        }
                        break;
                    case VK_UP:
                    case VK_DOWN:
                        break;
                    default:
                        break;
                }
            }
            if (key == VK_UP || key == VK_DOWN) {
                state->scrollY += key == VK_UP ? -40.0f : 40.0f;
                ClampScroll(*state);
                ::InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }
            if (key == VK_LEFT || key == VK_RIGHT) {
                const int total = static_cast<int>(state->spec->buttons.size());
                if (total > 0 && state->focused >= 0) {
                    state->focused = (state->focused + (key == VK_LEFT ? -1 : 1) + total) % total;
                    ::InvalidateRect(hwnd, nullptr, FALSE);
                }
                return 0;
            }
            if (key == VK_RETURN) {
                const int defaultIndex = DefaultButtonIndex(*state);
                if (defaultIndex >= 0 &&
                    defaultIndex < static_cast<int>(state->spec->buttons.size())) {
                    Finish(*state, state->spec->buttons[static_cast<std::size_t>(defaultIndex)].id);
                }
                return 0;
            }
            return 0;
        }
        case WM_CHAR: {
            if (state == nullptr) break;
            const wchar_t character = static_cast<wchar_t>(wParam);
            if (character < 0x20 || character == 0x7F) return 0;
            std::string utf8;
            AppendUtf8(utf8, static_cast<char32_t>(character));
            InsertInput(*state, utf8);
            return 0;
        }
        case WM_IME_STARTCOMPOSITION: {
            if (state == nullptr) break;
            state->composition.clear();
            SetImeCompositionWindow(*state);
            return 0;
        }
        case WM_IME_COMPOSITION: {
            if (state == nullptr) break;
            HIMC context = ::ImmGetContext(hwnd);
            if (context != nullptr) {
                if ((lParam & GCS_RESULTSTR) != 0) {
                    const LONG bytes = ::ImmGetCompositionStringW(context, GCS_RESULTSTR, nullptr, 0);
                    if (bytes > 0) {
                        std::wstring wide(static_cast<std::size_t>(bytes) / sizeof(wchar_t), L'\0');
                        ::ImmGetCompositionStringW(context, GCS_RESULTSTR, wide.data(),
                                                   static_cast<DWORD>(bytes));
                        InsertInput(*state, Utf16ToUtf8(wide));
                    }
                    state->composition.clear();
                }
                if ((lParam & GCS_COMPSTR) != 0) {
                    const LONG bytes = ::ImmGetCompositionStringW(context, GCS_COMPSTR, nullptr, 0);
                    if (bytes > 0) {
                        std::wstring wide(static_cast<std::size_t>(bytes) / sizeof(wchar_t), L'\0');
                        ::ImmGetCompositionStringW(context, GCS_COMPSTR, wide.data(),
                                                   static_cast<DWORD>(bytes));
                        state->composition = wide;
                    } else {
                        state->composition.clear();
                    }
                }
                ::ImmReleaseContext(hwnd, context);
            }
            ::InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        case WM_IME_ENDCOMPOSITION:
            if (state != nullptr) state->composition.clear();
            return 0;
        case WM_IME_SETCONTEXT:
            // Do not discard the composition window (default handler would).
            return ::DefWindowProcW(hwnd, message, wParam, lParam);
        case WM_CLOSE:
            if (state != nullptr) CancelCard(*state);
            return 0;
        case WM_DESTROY:
            if (state != nullptr) state->running = false;
            return 0;
        default:
            break;
    }
    return ::DefWindowProcW(hwnd, message, wParam, lParam);
}

void RegisterCardClass() {
    static bool registered = false;
    if (registered) return;
    WNDCLASSEXW windowClass{};
    windowClass.cbSize = sizeof(windowClass);
    windowClass.style = CS_DROPSHADOW;
    windowClass.lpfnWndProc = &CardProc;
    windowClass.hInstance = ::GetModuleHandleW(nullptr);
    windowClass.hCursor = ::LoadCursorW(nullptr, IDC_ARROW);
    windowClass.lpszClassName = kCardClass;
    if (::RegisterClassExW(&windowClass) == 0 &&
        ::GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
        return;
    }
    registered = true;
}

}  // namespace

int ModalCard::show(HWND owner, const ModalCardSpec& spec) {
    RegisterCardClass();
    CardState state;
    state.owner = owner;
    state.spec = &spec;
    HINSTANCE instance = ::GetModuleHandleW(nullptr);
    HWND window = ::CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_TOPMOST, kCardClass,
                                    L"NotePad-LiteIDE", WS_POPUP, 0, 0, 200, 200, owner,
                                    nullptr, instance, &state);
    if (window == nullptr) return 0;
    // Rounded corners via the documented DWM attribute (best effort).
    const int cornerPreference = 2;  // DWMWCP_ROUND
    ::DwmSetWindowAttribute(window, 33 /*DWMWA_WINDOW_CORNER_PREFERENCE*/, &cornerPreference,
                            sizeof(cornerPreference));
    if (owner != nullptr) ::EnableWindow(owner, FALSE);
    ::ShowWindow(window, SW_SHOW);
    ::SetForegroundWindow(window);
    ::SetFocus(window);
    MSG message{};
    while (state.running && ::IsWindow(window)) {
        const BOOL result = ::GetMessageW(&message, nullptr, 0, 0);
        if (result <= 0) break;
        ::TranslateMessage(&message);
        ::DispatchMessageW(&message);
    }
    if (::IsWindow(window)) ::DestroyWindow(window);
    if (owner != nullptr) {
        ::EnableWindow(owner, TRUE);
        ::SetActiveWindow(owner);
    }
    LastInputStorage() = spec.hasInput ? state.input : std::string();
    return state.result;
}

void ModalCard::setVisuals(FontManager* fonts, ThemeManager* theme, ImageAssets* icons) {
    Injected().fonts = fonts;
    Injected().theme = theme;
    Injected().icons = icons;
}

std::string ModalCard::lastInput() { return LastInputStorage(); }

}  // namespace npide::ui
