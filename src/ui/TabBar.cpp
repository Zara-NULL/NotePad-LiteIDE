// SPDX-License-Identifier: MIT
// Tab strip drawing and interaction.
#include "ui/TabBar.hpp"

#include <algorithm>
#include <cmath>

#include "ui/D2DContext.hpp"
#include "ui/FontManager.hpp"
#include "ui/ImageAssets.hpp"
#include "ui/ThemeManager.hpp"

namespace npide::ui {
namespace {

constexpr float kTabMinWidth = 108.0f;
constexpr float kTabMaxWidth = 220.0f;
constexpr float kTabPaddingLeft = 12.0f;
constexpr float kTabPaddingRight = 8.0f;
constexpr float kTabSpacing = 2.0f;
constexpr float kCloseButtonWidth = 24.0f;
constexpr float kNewTabWidth = 34.0f;

}  // namespace

void TabBar::initialize(FontManager* fonts, ThemeManager* theme, ImageAssets* icons) {
    fonts_ = fonts;
    theme_ = theme;
    icons_ = icons;
}

void TabBar::setBounds(const RectF& bounds) { bounds_ = bounds; }

void TabBar::setTabs(std::vector<TabVisualInfo> tabs) {
    tabs_ = std::move(tabs);
    if (tabs_.empty()) {
        hoverIndex_ = -1;
        closeHoverIndex_ = -1;
    }
    if (hoverIndex_ >= static_cast<int>(tabs_.size())) hoverIndex_ = -1;
    if (closeHoverIndex_ >= static_cast<int>(tabs_.size())) closeHoverIndex_ = -1;
}

float TabBar::tabWidth(const TabVisualInfo& tab) const {
    if (fonts_ == nullptr) return kTabMinWidth;
    const float textWidth = fonts_->measureWidth(tab.title, fonts_->uiSmall());
    float width = kTabPaddingLeft + textWidth + 10.0f;
    if (tab.errorCount > 0 || tab.warningCount > 0) width += 16.0f;
    width += kCloseButtonWidth + kTabPaddingRight;
    return std::clamp(width, kTabMinWidth, kTabMaxWidth);
}

RectF TabBar::tabRect(int index) const {
    if (index < 0 || index >= static_cast<int>(tabs_.size())) return {};
    float x = bounds_.left + kTabSpacing - scrollOffset_;
    for (int i = 0; i < index; ++i) {
        x += tabWidth(tabs_[static_cast<std::size_t>(i)]) + kTabSpacing;
    }
    const float width = tabWidth(tabs_[static_cast<std::size_t>(index)]);
    return RectF::FromXYWH(x, bounds_.top + 4.0f, width, bounds_.height() - 4.0f);
}

RectF TabBar::closeRect(int index) const {
    const RectF tab = tabRect(index);
    if (tab.empty()) return {};
    const float size = 18.0f;
    return RectF::FromXYWH(tab.right - kCloseButtonWidth - 2.0f,
                           tab.top + (tab.height() - size) * 0.5f, size, size);
}

RectF TabBar::newTabRect() const {
    float x = bounds_.left + kTabSpacing - scrollOffset_;
    for (const auto& tab : tabs_) x += tabWidth(tab) + kTabSpacing;
    const float size = 28.0f;
    return RectF::FromXYWH(x, bounds_.center().y - size * 0.5f, size, size);
}

int TabBar::hitTest(PointF point) const {
    for (int i = static_cast<int>(tabs_.size()) - 1; i >= 0; --i) {
        if (tabRect(i).contains(point)) return i;
    }
    return -1;
}

bool TabBar::isInteractive(PointF point) const {
    if (!bounds_.contains(point)) return false;
    if (hitTest(point) >= 0) return true;
    return newTabRect().contains(point);
}

void TabBar::ensureIndexVisible(int index) {
    const RectF tab = tabRect(index);
    if (tab.empty()) return;
    if (tab.left < bounds_.left) {
        scrollOffset_ -= (bounds_.left - tab.left) + 4.0f;
    } else if (tab.right > bounds_.right) {
        scrollOffset_ += (tab.right - bounds_.right) + 4.0f;
    }
    if (scrollOffset_ < 0.0f) scrollOffset_ = 0.0f;
}

void TabBar::paint(D2DContext& context) {
    if (bounds_.empty()) return;
    const Theme& theme = theme_->theme();
    // Tab strip background inherits the title bar gradient from the shell; just
    // paint a subtle translucent tint so the Mica-like gradient shows through.
    context.fillRect(bounds_, WithAlpha(theme.tabBarBackground, 0.55f));
    context.pushClip(bounds_);

    for (std::size_t i = 0; i < tabs_.size(); ++i) {
        const TabVisualInfo& tab = tabs_[i];
        const RectF rect = tabRect(static_cast<int>(i));
        if (rect.right < bounds_.left || rect.left > bounds_.right) continue;
        const bool hovered = static_cast<int>(i) == hoverIndex_;
        const bool pressed = static_cast<int>(i) == pressedIndex_ && hovered;
        if (tab.active) {
            context.fillRoundedRect(rect, 8.0f, theme.tabActiveBackground);
            context.fillRect(RectF::FromXYWH(rect.left, rect.bottom - 8.0f, rect.width(), 8.0f),
                             theme.tabActiveBackground);
            context.fillRect(RectF::FromXYWH(rect.left + 8.0f, rect.bottom - 2.0f,
                                             std::max(0.0f, rect.width() - 16.0f), 2.0f),
                             theme.tabAccent);
        } else if (hovered) {
            context.fillRoundedRect(rect.inset(0.0f, 4.0f, 0.0f, 6.0f), 7.0f,
                                    pressed ? theme.tabCloseHoverBackground : theme.tabHoverBackground);
        }

        const D2D1_COLOR_F foreground = tab.active ? theme.tabActiveForeground : theme.tabInactiveForeground;
        float textRight = rect.right - kCloseButtonWidth - kTabPaddingRight * 0.5f;
        if (tab.errorCount > 0 || tab.warningCount > 0) textRight -= 16.0f;
        const RectF textRect = RectF::FromXYWH(rect.left + kTabPaddingLeft, rect.top,
                                               std::max(4.0f, textRight - rect.left - kTabPaddingLeft),
                                               rect.height());
        context.drawText(tab.title, fonts_->uiSmall(), textRect, foreground,
                         DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false,
                         true);
        if (tab.errorCount > 0) {
            const RectF badge = RectF::FromXYWH(textRight + 2.0f, rect.center().y - 4.0f, 8.0f, 8.0f);
            icons_->drawStatusDot(context, badge, theme.badgeError);
        } else if (tab.warningCount > 0) {
            const RectF badge = RectF::FromXYWH(textRight + 2.0f, rect.center().y - 4.0f, 8.0f, 8.0f);
            icons_->drawStatusDot(context, badge, theme.badgeWarning);
        }

        const RectF close = closeRect(static_cast<int>(i));
        if (hovered && closeHoverIndex_ == static_cast<int>(i)) {
            context.fillRoundedRect(close, 4.0f, theme.tabCloseHoverBackground);
        }
        if (tab.modified && closeHoverIndex_ != static_cast<int>(i)) {
            const float dot = 7.0f;
            context.fillCircle({close.center().x, close.center().y}, dot * 0.5f, theme.tabDirtyDot);
        } else {
            const RectF iconBox = RectF::FromXYWH(close.left + 3.0f, close.top + 3.0f,
                                                  close.width() - 6.0f, close.height() - 6.0f);
            icons_->draw(context, IconId::Close, iconBox, foreground);
        }
    }

    const RectF newTab = newTabRect();
    if (newTab.right < bounds_.right) {
        if (newTabHover_) {
            context.fillRoundedRect(newTab, 6.0f, theme.tabHoverBackground);
        }
        icons_->draw(context, IconId::Plus, newTab.inset(6.0f), theme.tabInactiveForeground);
    }
    context.popClip();
}

bool TabBar::onMouseMove(PointF point) {
    if (bounds_.empty()) return false;
    const int hit = hitTest(point);
    int closeHover = -1;
    if (hit >= 0) {
        const RectF close = closeRect(hit);
        if (close.inset(-3.0f).contains(point)) closeHover = hit;
    }
    const bool newTabHover = hit < 0 && newTabRect().contains(point);
    const bool changed =
        hit != hoverIndex_ || closeHover != closeHoverIndex_ || newTabHover != newTabHover_;
    hoverIndex_ = hit;
    closeHoverIndex_ = closeHover;
    newTabHover_ = newTabHover;
    if (dragIndex_ >= 0) {
        dragPoint_ = point;
        if (std::fabs(point.x - dragStart_.x) > 6.0f ||
            std::fabs(point.y - dragStart_.y) > 6.0f) {
            dragMoved_ = true;
        }
        const int target = hit;
        dragTarget_ = target >= 0 ? target : dragIndex_;
    }
    return changed;
}

bool TabBar::onMouseDown(PointF point, MouseButton button) {
    if (bounds_.empty() || !bounds_.contains(point)) return false;
    const int hit = hitTest(point);
    if (button == MouseButton::Middle) {
        if (hit >= 0 && delegate_.onClose) delegate_.onClose(hit);
        return true;
    }
    if (button == MouseButton::Right) {
        if (hit >= 0 && delegate_.onContextMenu) {
            delegate_.onContextMenu(hit, PointF{point.x, point.y});
        }
        return true;
    }
    if (hit >= 0) {
        if (closeHoverIndex_ == hit && delegate_.onClose) {
            delegate_.onClose(hit);
            return true;
        }
        if (delegate_.onActivate) delegate_.onActivate(hit);
        pressedIndex_ = hit;
        dragIndex_ = hit;
        dragTarget_ = hit;
        dragStart_ = point;
        dragPoint_ = point;
        dragMoved_ = false;
        ensureIndexVisible(hit);
        return true;
    }
    if (newTabRect().contains(point)) {
        if (delegate_.onNewTab) delegate_.onNewTab();
        return true;
    }
    return true;
}

bool TabBar::onMouseUp(PointF point, MouseButton button) {
    if (button != MouseButton::Left) return false;
    pressedIndex_ = -1;
    if (dragIndex_ >= 0) {
        const bool outsideStrip = point.y > bounds_.bottom + 18.0f ||
                                  point.y < bounds_.top - 18.0f ||
                                  point.x < bounds_.left - 24.0f ||
                                  point.x > bounds_.right + 80.0f;
        if (dragMoved_ && outsideStrip && delegate_.onDetachTab) {
            POINT screenPoint{};
            ::GetCursorPos(&screenPoint);
            delegate_.onDetachTab(dragIndex_, PointF{static_cast<float>(screenPoint.x),
                                                      static_cast<float>(screenPoint.y)});
        } else if (dragIndex_ >= 0 && dragTarget_ >= 0 && dragTarget_ != dragIndex_ &&
                   delegate_.onReorder) {
            delegate_.onReorder(dragIndex_, dragTarget_);
        }
    }
    dragIndex_ = -1;
    dragTarget_ = -1;
    dragMoved_ = false;
    return false;
}

bool TabBar::onMouseWheel(PointF point, float delta) {
    if (!bounds_.contains(point)) return false;
    scrollOffset_ -= delta * 0.6f;
    if (scrollOffset_ < 0.0f) scrollOffset_ = 0.0f;
    return true;
}

std::wstring TabBar::tooltipForHovered() const {
    if (hoverIndex_ < 0 || hoverIndex_ >= static_cast<int>(tabs_.size())) return {};
    const TabVisualInfo& tab = tabs_[static_cast<std::size_t>(hoverIndex_)];
    if (tab.tooltip.empty()) return {};
    const int length = ::MultiByteToWideChar(CP_UTF8, 0, tab.tooltip.data(),
                                             static_cast<int>(tab.tooltip.size()), nullptr, 0);
    std::wstring wide(static_cast<std::size_t>(std::max(0, length)), L'\0');
    if (length > 0) {
        ::MultiByteToWideChar(CP_UTF8, 0, tab.tooltip.data(), static_cast<int>(tab.tooltip.size()),
                              wide.data(), length);
    }
    return wide;
}

}  // namespace npide::ui
