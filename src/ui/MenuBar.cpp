// SPDX-License-Identifier: MIT
// Menu bar rendering and native popup menus.
#include "ui/MenuBar.hpp"

#include <algorithm>

#include "ui/D2DContext.hpp"
#include "ui/FontManager.hpp"
#include "ui/ThemeManager.hpp"

namespace npide::ui {
namespace {

constexpr float kMenuPadding = 11.0f;

}  // namespace

void MenuBar::initialize(FontManager* fonts, ThemeManager* theme) {
    fonts_ = fonts;
    theme_ = theme;
}

float MenuBar::labelWidth(std::size_t index) const {
    if (fonts_ == nullptr || index >= menus_.size()) return 0.0f;
    return fonts_->measureWidth(menus_[index].title, fonts_->uiSmall()) + padding_ * 2.0f;
}

RectF MenuBar::labelRect(std::size_t index) const {
    float x = bounds_.left + 8.0f;
    for (std::size_t i = 0; i < index && i < menus_.size(); ++i) x += labelWidth(i);
    return RectF::FromXYWH(x, bounds_.top, labelWidth(index), bounds_.height());
}

int MenuBar::hitTest(PointF point) const {
    for (std::size_t i = 0; i < menus_.size(); ++i) {
        if (labelRect(i).contains(point)) return static_cast<int>(i);
    }
    return -1;
}

void MenuBar::paint(D2DContext& context) {
    if (bounds_.empty()) return;
    // RAC-07: on very narrow effective widths (200% DPI simulation) shrink the
    // label padding so all menus stay reachable instead of being clipped.
    if (fonts_ != nullptr) {
        constexpr float kCandidatePaddings[] = {11.0f, 8.0f, 6.0f, 4.0f, 2.0f};
        float chosen = kCandidatePaddings[0];
        for (const float candidate : kCandidatePaddings) {
            float total = 8.0f;
            for (const auto& menu : menus_) {
                total += fonts_->measureWidth(menu.title, fonts_->uiSmall()) + candidate * 2.0f;
            }
            chosen = candidate;
            if (total <= bounds_.width() - 4.0f) break;
        }
        padding_ = chosen;
    }
    const Theme& theme = theme_->theme();
    context.fillRect(bounds_, translucent_ ? WithAlpha(theme.menuBarBackground, 0.45f)
                                           : theme.menuBarBackground);
    context.drawLine({bounds_.left, bounds_.bottom - 0.5f},
                     {bounds_.right, bounds_.bottom - 0.5f}, theme.menuSeparator, 1.0f);
    for (std::size_t i = 0; i < menus_.size(); ++i) {
        const RectF rect = labelRect(i);
        if (rect.right > bounds_.right) break;
        const bool hovered = static_cast<int>(i) == hoverIndex_ || static_cast<int>(i) == openIndex_;
        if (hovered) context.fillRoundedRect(rect.inset(2.0f, 3.0f), 4.0f, theme.menuHoverBackground);
        context.drawText(menus_[i].title, fonts_->uiSmall(), rect, theme.menuForeground,
                         DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false,
                         true);
    }
}

int MenuBar::menuIndexAt(PointF point) const {
    if (!bounds_.contains(point)) return -1;
    return hitTest(point);
}

bool MenuBar::onMouseMove(PointF point) {
    if (bounds_.empty()) return false;
    const int hit = hitTest(point);
    const bool changed = hit != hoverIndex_;
    hoverIndex_ = hit;
    return changed;
}

bool MenuBar::onMouseDown(PointF point) {
    if (!bounds_.contains(point)) return false;
    const int hit = hitTest(point);
    hoverIndex_ = hit;
    return true;
}

POINT MenuBar::screenAnchor(HWND owner, int index) const {
    POINT point{};
    if (index >= 0 && index < static_cast<int>(menus_.size())) {
        const RectF rect = labelRect(static_cast<std::size_t>(index));
        point.x = static_cast<LONG>(rect.left);
        point.y = static_cast<LONG>(rect.bottom);
        ::ClientToScreen(owner, &point);
    }
    return point;
}

void MenuBar::openMenu(HWND owner, int index) {
    if (owner == nullptr || index < 0 || index >= static_cast<int>(menus_.size())) return;
    const MenuDefinition& definition = menus_[static_cast<std::size_t>(index)];
    HMENU menu = ::CreatePopupMenu();
    if (menu == nullptr) return;
    for (const auto& item : definition.items) {
        if (item.separator) {
            ::AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
            continue;
        }
        UINT flags = MF_STRING;
        if (delegate_.isChecked && delegate_.isChecked(item.command)) flags |= MF_CHECKED;
        if (delegate_.isEnabled && !delegate_.isEnabled(item.command)) flags |= MF_GRAYED;
        std::wstring label = item.label;
        if (label.empty()) label = CommandController::DisplayName(item.command);
        ::AppendMenuW(menu, flags, static_cast<UINT_PTR>(item.command), label.c_str());
    }
    const POINT anchor = screenAnchor(owner, index);
    openIndex_ = index;
    const int selected = ::TrackPopupMenuEx(
        menu, TPM_LEFTALIGN | TPM_TOPALIGN | TPM_RETURNCMD | TPM_RIGHTBUTTON, anchor.x, anchor.y,
        owner, nullptr);
    ::DestroyMenu(menu);
    openIndex_ = -1;
    if (selected != 0 && delegate_.onCommand) {
        delegate_.onCommand(static_cast<Command>(selected));
    }
}

}  // namespace npide::ui
