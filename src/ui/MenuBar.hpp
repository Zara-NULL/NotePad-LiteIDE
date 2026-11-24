// SPDX-License-Identifier: MIT
// Top menu bar: drawn labels with native Win32 popup menus (Fluent spacing,
// check marks and accelerator text come from CommandController).
#pragma once

#include <windows.h>

#include <functional>
#include <string>
#include <vector>

#include "ui/CommandController.hpp"
#include "ui/ThemedPopupMenu.hpp"
#include "ui/UiTypes.hpp"

namespace npide::ui {

class D2DContext;
class FontManager;
class ThemeManager;
class ImageAssets;

struct MenuItemDef {
    Command command = Command::None;
    std::wstring label;
    bool separator = false;
};

struct MenuDefinition {
    std::wstring title;
    std::vector<MenuItemDef> items;
};

class MenuBar {
public:
    struct Delegate {
        std::function<bool(Command)> isChecked;
        std::function<bool(Command)> isEnabled;
        std::function<void(Command)> onCommand;
    };

    void initialize(FontManager* fonts, ThemeManager* theme);
    // Optional icons for the self-drawn popup check marks.
    void setIconAssets(ImageAssets* icons) { icons_ = icons; }
    // When true the menu strip paints a translucent background so the DWM Mica
    // material shows through (composition renderer only).
    void setTranslucent(bool translucent) { translucent_ = translucent; }
    void setDelegate(Delegate delegate) { delegate_ = std::move(delegate); }
    void setBounds(const RectF& bounds) { bounds_ = bounds; }
    const RectF& bounds() const { return bounds_; }
    void setMenus(std::vector<MenuDefinition> menus) { menus_ = std::move(menus); }
    const std::vector<MenuDefinition>& menus() const { return menus_; }

    void paint(D2DContext& context);
    bool onMouseMove(PointF point);
    bool onMouseDown(PointF point);
    bool contains(PointF point) const { return bounds_.contains(point); }

    // Opens the popup for `index`; commands are dispatched through the delegate.
    void openMenu(HWND owner, int index,
                  ThemedPopupMenu::OpenTrigger trigger =
                      ThemedPopupMenu::OpenTrigger::LeftClick);
    // SCREENSHOT ONLY (`--menu-capture N`): builds the same item list but shows
    // the popup modelessly (no nested loop, no command dispatch).
    void openMenuForCapture(HWND owner, int index);
    int hoveredIndex() const { return hoverIndex_; }
    // Menu label index under a client-space DIP point (-1 when none).
    int menuIndexAt(PointF point) const;
    void setHoveredIndex(int index) { hoverIndex_ = index; }
    // Screen-space position for the popup anchor of a menu label.
    POINT screenAnchor(HWND owner, int index) const;

private:
    float labelWidth(std::size_t index) const;
    RectF labelRect(std::size_t index) const;
    int hitTest(PointF point) const;
    // Shared item construction for openMenu() / openMenuForCapture().
    std::vector<ThemedMenuItem> buildMenuItems(int index) const;

    FontManager* fonts_ = nullptr;
    ThemeManager* theme_ = nullptr;
    ImageAssets* icons_ = nullptr;
    ThemedPopupMenu popup_;
    Delegate delegate_;
    RectF bounds_;
    std::vector<MenuDefinition> menus_;
    int hoverIndex_ = -1;
    int openIndex_ = -1;
    bool translucent_ = false;
    mutable float padding_ = 11.0f;
};

}  // namespace npide::ui
