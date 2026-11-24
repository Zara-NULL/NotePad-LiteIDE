// SPDX-License-Identifier: MIT
// v1.1.0 U4.3: single reusable hover tooltip.
// A WS_POPUP, rounded, never-activated window painted with the active theme.
// The host feeds the currently hovered target on every mouse move; a 450 ms
// one-shot timer is armed only when the target text changes, so an idle window
// owns zero timers (0% idle CPU rule). Moving off a target hides the tooltip
// immediately (timer killed).
#pragma once

#include <windows.h>

#include <string>

#include "ui/D2DContext.hpp"
#include "ui/UiTypes.hpp"

namespace npide::ui {

class FontManager;
class ThemeManager;

class TooltipPopup {
public:
    static constexpr UINT_PTR kDelayTimerId = 0x51;
    static constexpr UINT kDelayMs = 450;

    TooltipPopup() = default;
    ~TooltipPopup();
    TooltipPopup(const TooltipPopup&) = delete;
    TooltipPopup& operator=(const TooltipPopup&) = delete;

    void initialize(FontManager* fonts, ThemeManager* theme);
    bool initialized() const { return fonts_ != nullptr && theme_ != nullptr; }

    // Target under the cursor: `screenAnchor` is in physical screen pixels.
    // Empty `text` hides at once; same text keeps the existing timer/state.
    void updateTarget(HWND owner, POINT screenAnchor, std::wstring text);
    void hide();
    bool visible() const { return visible_; }

private:
    static LRESULT CALLBACK StaticWndProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam);
    LRESULT proc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam);
    void ensureClass();
    bool ensureWindow();
    void killDelayTimer();
    void showNow();
    void layoutAndPlace();
    void paint();
    void hideInternal();

    FontManager* fonts_ = nullptr;
    ThemeManager* theme_ = nullptr;
    HWND hwnd_ = nullptr;
    HWND owner_ = nullptr;
    POINT anchor_{};
    std::wstring targetText_;
    float widthDip_ = 0.0f;
    float heightDip_ = 0.0f;
    UINT dpi_ = 96;
    UINT_PTR timer_ = 0;
    bool visible_ = false;
    bool classRegistered_ = false;
    D2DContext context_;
    bool contextReady_ = false;
};

}  // namespace npide::ui
