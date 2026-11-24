// SPDX-License-Identifier: MIT
// Theme-aware fully self-drawn popup menu (GUI-TAB-02 / U1.2).
// Replaces the native white TrackPopupMenu popups with a WS_POPUP D2D window
// that follows the active light/dark/high-contrast theme. Only documented Win32
// APIs are used (WS_EX_TOOLWINDOW + DwmSetWindowAttribute(DWMWA_WINDOW_CORNER_
// PREFERENCE)); no uxtheme private exports and no hooks (SB-UI-W01).
#pragma once

#include <windows.h>

#include <string>
#include <vector>

#include "ui/D2DContext.hpp"
#include "ui/UiTypes.hpp"

namespace npide::ui {

class FontManager;
class ThemeManager;
class ImageAssets;

struct ThemedMenuItem {
    std::wstring label;
    std::wstring shortcut;
    UINT id = 0;
    bool separator = false;
    bool checked = false;
    bool enabled = true;
};

class ThemedPopupMenu {
public:
    ThemedPopupMenu() = default;
    ~ThemedPopupMenu();
    ThemedPopupMenu(const ThemedPopupMenu&) = delete;
    ThemedPopupMenu& operator=(const ThemedPopupMenu&) = delete;

    void initialize(FontManager* fonts, ThemeManager* theme, ImageAssets* icons);
    bool initialized() const { return fonts_ != nullptr && theme_ != nullptr; }
    // True while show() owns the nested loop (used to protect the owner from
    // releasing the popup's capture for synthetic/replayed button messages).
    bool isOpen() const { return running_; }

    // How the menu was opened (FUNC-R5-01): the closing release of the opening
    // gesture must not be treated as an item click.
    enum class OpenTrigger { LeftClick, RightClick, Keyboard };

    // Shows the menu modally (nested message loop) anchored at `screenAnchor`
    // (physical pixels). `alignBottom` places the menu above the anchor.
    // Returns the selected item id, or 0 when dismissed (Esc/outside click).
    UINT show(HWND owner, std::vector<ThemedMenuItem> items, POINT screenAnchor,
              bool alignBottom, OpenTrigger trigger = OpenTrigger::Keyboard);

    // DEBUG / SCREENSHOT ONLY (`--menu-capture N`): identical window creation,
    // placement and theme painting as show(), but no nested message loop, no
    // mouse capture and no focus steal. The popup is shown modelessly and stays
    // on screen until the owner window is destroyed or the process exits.
    // The normal interactive path never calls this.
    void showForCapture(HWND owner, std::vector<ThemedMenuItem> items, POINT screenAnchor,
                        bool alignBottom);

private:
    // Shared create/measure/position step for show() and showForCapture().
    bool openPopup(HWND owner, std::vector<ThemedMenuItem> items, POINT screenAnchor,
                   bool alignBottom);
    static LRESULT CALLBACK StaticWndProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam);
    LRESULT proc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam);
    void ensureClass();
    void layoutWindow();
    void paint();
    void moveHighlight(int delta);
    void finish(UINT id);
    // v1.3.0 (BR-57 / RAC-52): long item lists (e.g. every installed monospace
    // family) scroll inside a viewport bounded by the monitor work area instead
    // of creating an off-screen-sized window.
    void scrollBy(float deltaDip);
    void ensureRowVisible(int row);
    float rowTopDip(int row) const;
    float contentHeightDip() const { return contentHeightDip_; }
    int hitRow(POINT clientPoint) const;
    int highlightableCount() const;
    int firstEnabledRow() const;

    FontManager* fonts_ = nullptr;
    ThemeManager* theme_ = nullptr;
    ImageAssets* icons_ = nullptr;
    HWND hwnd_ = nullptr;
    HWND owner_ = nullptr;
    std::vector<ThemedMenuItem> items_;
    int hoverRow_ = -1;
    int hoveredItemIndex_ = -1;
    UINT result_ = 0;
    bool running_ = false;
    bool classRegistered_ = false;
    bool ignoreLeftRelease_ = false;
    bool ignoreRightRelease_ = false;
    bool suppressCaptureLost_ = false;
    bool focusGained_ = false;
    int pressedRow_ = -1;
    float widthDip_ = 180.0f;
    float heightDip_ = 0.0f;       // visible viewport height (<= content height)
    float contentHeightDip_ = 0.0f;  // full list height before scrolling
    float scrollDip_ = 0.0f;         // vertical scroll offset inside the list
    float maxVisibleHeightDip_ = 0.0f;
    bool scrollable_ = false;
    POINT originPx_{};
    UINT dpi_ = 96;
    D2DContext context_;
    bool contextReady_ = false;
};

}  // namespace npide::ui
