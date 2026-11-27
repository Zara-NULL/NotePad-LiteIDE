// SPDX-License-Identifier: MIT
// Tab strip drawing and interaction.
//
// v1.3.0 BR-58 / UX-R8-02 overflow rework:
//   * tab cards and the "new tab" button are clipped to tabAreaRight();
//   * a fixed right-hand control strip (58 DIP) paints an opaque
//     theme.tabBarBackground under < > and the new "v" all-tabs dropdown;
//   * hitTest()/isInteractive() include the three buttons so WM_NCHITTEST can
//     no longer turn a paging click into a window drag, and a click can never
//     fall through to a tab hidden below the controls;
//   * maxScroll() subtracts the control strip width, the wheel scrolls 72 DIP
//     per notch and setTabs() clamps the offset + reveals the active tab.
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
constexpr float kPageButtonWidth = 18.0f;
constexpr float kOverflowButtonGap = 2.0f;
constexpr float kFileTypeIconWidth = 13.0f;
constexpr float kActiveTopRadius = 8.0f;

D2D1_COLOR_F DimColor(D2D1_COLOR_F color, float opacity) {
    color.a *= std::clamp(opacity, 0.0f, 1.0f);
    return color;
}

}  // namespace

void TabBar::initialize(FontManager* fonts, ThemeManager* theme, ImageAssets* icons) {
    fonts_ = fonts;
    theme_ = theme;
    icons_ = icons;
}

void TabBar::setBounds(const RectF& bounds) {
    bounds_ = bounds;
    // v1.4.0 (UI-R9-02 / BR-76): enlarging the window can remove the overflow
    // condition or shrink maxScroll(), so the bounds change must recompute the
    // overflow state and clamp a stale scrollOffset_ back into range. Without
    // this the strip stayed scrolled into the empty band on the right after a
    // window resize.
    updateOverflow();
    scrollOffset_ = std::clamp(scrollOffset_, 0.0f, maxScroll());
}

void TabBar::setTabs(std::vector<TabVisualInfo> tabs) {
    tabs_ = std::move(tabs);
    if (tabs_.empty()) {
        hoverIndex_ = -1;
        closeHoverIndex_ = -1;
    }
    if (hoverIndex_ >= static_cast<int>(tabs_.size())) hoverIndex_ = -1;
    if (closeHoverIndex_ >= static_cast<int>(tabs_.size())) closeHoverIndex_ = -1;
    // v1.3.0 BR-58: overflow state, scroll bounds and active-tab reveal are all
    // refreshed here, so activate()/new tab/Ctrl+Tab (every path ends in
    // updateTabStrip() -> setTabs()) always bring the active page into view.
    updateOverflow();
    scrollOffset_ = std::clamp(scrollOffset_, 0.0f, maxScroll());
    if (tabs_.empty()) return;
    for (int index = 0; index < static_cast<int>(tabs_.size()); ++index) {
        if (tabs_[static_cast<std::size_t>(index)].active) {
            ensureIndexVisible(index);
            break;
        }
    }
}

float TabBar::tabWidth(const TabVisualInfo& tab) const {
    if (fonts_ == nullptr) return kTabMinWidth;
    const float textWidth = fonts_->measureWidth(tab.title, fonts_->uiSmall()) +
                            kFileTypeIconWidth;
    float width = kTabPaddingLeft + textWidth + 10.0f;
    if (tab.errorCount > 0 || tab.warningCount > 0) width += 16.0f;
    width += kCloseButtonWidth + kTabPaddingRight;
    return std::clamp(width, kTabMinWidth, kTabMaxWidth);
}

float TabBar::contentWidth() const {
    float width = kTabSpacing;
    for (const auto& tab : tabs_) width += tabWidth(tab) + kTabSpacing;
    width += kNewTabWidth;
    return width;
}

float TabBar::tabAreaRight() const {
    return overflow_ ? bounds_.right - kOverflowControlsWidth : bounds_.right;
}

void TabBar::updateOverflow() {
    const bool overflow = !bounds_.empty() && contentWidth() > bounds_.width() - 4.0f;
    if (overflow == overflow_) return;
    overflow_ = overflow;
    if (!overflow_) {
        scrollOffset_ = 0.0f;
        prevPageHover_ = false;
        nextPageHover_ = false;
        allTabsHover_ = false;
    }
}

float TabBar::maxScroll() const {
    if (!overflow_) return 0.0f;
    // v1.3.0 BR-58: the right-hand control strip is never part of the scrollable
    // tab area, so the last tab and the "+" button can both scroll fully out.
    const float visibleWidth = tabAreaRight() - bounds_.left - 4.0f;
    return std::max(0.0f, contentWidth() + kTabSpacing - visibleWidth);
}

float TabBar::maxScrollForTest() const { return maxScroll(); }

RectF TabBar::prevPageRect() const {
    return RectF::FromXYWH(bounds_.right - kOverflowControlsWidth, bounds_.top + 6.0f,
                           kPageButtonWidth, bounds_.height() - 12.0f);
}

RectF TabBar::nextPageRect() const {
    return RectF::FromXYWH(bounds_.right - kPageButtonWidth * 2.0f - kOverflowButtonGap,
                           bounds_.top + 6.0f, kPageButtonWidth, bounds_.height() - 12.0f);
}

RectF TabBar::allTabsDropdownRect() const {
    return RectF::FromXYWH(bounds_.right - kPageButtonWidth, bounds_.top + 6.0f,
                           kPageButtonWidth, bounds_.height() - 12.0f);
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
    // v1.3.0 BR-58: nothing inside the overflow control strip or outside the
    // strip may ever resolve to a tab (prevents clicking < > from closing the
    // tab that happens to be painted underneath).
    if (!bounds_.contains(point)) return -1;
    if (point.x > tabAreaRight()) return -1;
    for (int i = static_cast<int>(tabs_.size()) - 1; i >= 0; --i) {
        if (tabRect(i).contains(point)) return i;
    }
    return -1;
}

bool TabBar::isInteractive(PointF point) const {
    if (!bounds_.contains(point)) return false;
    // v1.4.0 (UI-R9-02 / BR-76): once the strip overflows, the whole right-hand
    // control band is interactive - including the 2 DIP gap between the < >
    // buttons and the "v" dropdown. Only testing the three button rects left a
    // 2 DIP dead strip where WM_NCHITTEST fell back to HTCAPTION and dragged the
    // whole window on a click aimed at the controls.
    if (overflow_ && point.x >= tabAreaRight()) return true;
    // v1.3.0 BR-58: the overflow controls are client controls, not caption area
    // (otherwise WM_NCHITTEST turns a paging click into a whole-window drag).
    if (overflow_) {
        if (prevPageRect().contains(point) || nextPageRect().contains(point) ||
            allTabsDropdownRect().contains(point)) {
            return true;
        }
    }
    if (hitTest(point) >= 0) return true;
    if (point.x > tabAreaRight()) return false;
    return newTabRect().contains(point);
}

bool TabBar::isOverflowControl(PointF point) const {
    if (!overflow_ || !bounds_.contains(point)) return false;
    return prevPageRect().contains(point) || nextPageRect().contains(point) ||
           allTabsDropdownRect().contains(point);
}

void TabBar::ensureIndexVisible(int index) {
    updateOverflow();
    if (index < 0) return;
    const RectF tab = tabRect(index);
    if (tab.empty()) return;
    if (tab.left < bounds_.left) {
        scrollOffset_ -= (bounds_.left - tab.left) + 4.0f;
    } else if (tab.right > tabAreaRight()) {
        scrollOffset_ += (tab.right - tabAreaRight()) + 4.0f;
    }
    scrollOffset_ = std::clamp(scrollOffset_, 0.0f, maxScroll());
}

void TabBar::paint(D2DContext& context) {
    if (bounds_.empty()) return;
    const Theme& theme = theme_->theme();
    // v1.4.5 (UX-DROP-MICA-01 / BR-111): the tab strip is an opaque band in the
    // active theme (the old 55% alpha tint only existed to let the removed
    // backdrop show through the shell).
    updateOverflow();
    const float dim = chromeOpacity_;
    context.fillRect(bounds_, DimColor(theme.tabBarBackground, dim));
    context.pushClip(bounds_);

    const float areaRight = tabAreaRight();
    const RectF tabClip =
        RectF::FromXYWH(bounds_.left, bounds_.top, std::max(0.0f, areaRight - bounds_.left),
                        bounds_.height());
    // v1.3.0 BR-58: tabs and the "+" button live strictly inside the tab area;
    // the right-hand control strip never overlaps their text.
    context.pushClip(tabClip);
    for (std::size_t i = 0; i < tabs_.size(); ++i) {
        const TabVisualInfo& tab = tabs_[i];
        const RectF rect = tabRect(static_cast<int>(i));
        if (rect.right < bounds_.left || rect.left > areaRight) continue;
        const bool hovered = static_cast<int>(i) == hoverIndex_;
        const bool pressed = static_cast<int>(i) == pressedIndex_ && hovered;
        if (tab.active) {
            // Win11-style top-rounded card that melts into the work surface.
            const D2D1_COLOR_F tabFill = DimColor(theme.tabActiveBackground, dim);
            context.fillRoundedRect(rect, kActiveTopRadius, tabFill);
            context.fillRect(RectF::FromXYWH(rect.left, rect.bottom - kActiveTopRadius,
                                             rect.width(), kActiveTopRadius),
                             tabFill);
            // Inner top highlight + accent underline spanning the whole card.
            context.drawLine({rect.left + kActiveTopRadius, rect.top + 0.5f},
                             {rect.right - kActiveTopRadius, rect.top + 0.5f},
                             DimColor(theme.strokeInnerBorder, dim), 1.0f);
            context.fillRect(RectF::FromXYWH(rect.left, rect.bottom - 2.0f, rect.width(), 2.0f),
                             DimColor(theme.tabAccent, dim));
        } else if (hovered) {
            context.fillRoundedRect(rect.inset(0.0f, 4.0f, 0.0f, 6.0f), 7.0f,
                                    DimColor(pressed ? theme.tabCloseHoverBackground
                                                     : theme.tabHoverBackground,
                                             dim));
        } else if (i > 0 && !tabs_[i - 1].active) {
            // Half-height soft separator between two inactive tabs.
            const float separatorX = rect.left - kTabSpacing * 0.5f;
            const float half = rect.height() * 0.5f;
            context.drawLine({separatorX, rect.center().y - half * 0.5f},
                             {separatorX, rect.center().y + half * 0.5f},
                             DimColor(theme.tabBorder, 0.7f * dim), 1.0f);
        }

        const D2D1_COLOR_F foreground = DimColor(
            tab.active ? theme.tabActiveForeground : theme.tabInactiveForeground, dim);
        // Colored per-file-type micro icon (GUI-TAB-01) before the title.
        const D2D1_COLOR_F typeColor =
            DimColor(icons_->fileTypeColor(tab.title, theme.dark), tab.active ? dim : dim * 0.9f);
        icons_->draw(context, IconId::FileCode,
                     RectF::FromXYWH(rect.left + kTabPaddingLeft, rect.center().y - 6.0f, 12.0f,
                                     12.0f),
                     typeColor);
        float textRight = rect.right - kCloseButtonWidth - kTabPaddingRight * 0.5f;
        if (tab.errorCount > 0 || tab.warningCount > 0) textRight -= 16.0f;
        const RectF textRect =
            RectF::FromXYWH(rect.left + kTabPaddingLeft + kFileTypeIconWidth, rect.top,
                            std::max(4.0f, textRight - rect.left - kTabPaddingLeft -
                                               kFileTypeIconWidth),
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
            context.fillRoundedRect(close, 4.0f, DimColor(theme.tabCloseHoverBackground, dim));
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

    // "+" button: part of the scrollable strip (clipped), so a fully scrolled
    // strip reveals it right next to the overflow controls instead of hiding it.
    const RectF newTab = newTabRect();
    if (newTab.right > bounds_.left && newTab.left < areaRight) {
        if (newTabHover_) {
            context.fillRoundedRect(newTab, 6.0f, DimColor(theme.tabHoverBackground, dim));
        }
        icons_->draw(context, IconId::Plus, newTab.inset(6.0f),
                     DimColor(theme.tabInactiveForeground, dim));
    }
    // GUI-TAB-01: drag insertion caret.
    if (dragIndex_ >= 0 && dragMoved_ && dragTarget_ >= 0 &&
        dragTarget_ < static_cast<int>(tabs_.size())) {
        const RectF target = tabRect(dragTarget_);
        if (!target.empty()) {
            const float x = dragTarget_ > dragIndex_ ? target.right : target.left;
            context.fillRect(RectF::FromXYWH(x - 1.0f, target.top + 4.0f, 2.0f,
                                             target.height() - 8.0f),
                             DimColor(theme.tabAccent, dim));
        }
    }
    context.popClip();

    // v1.3.0 BR-58: fixed overflow control strip. An opaque tab-bar background
    // is laid down first so < > v never visually bleed into a tab underneath.
    if (overflow_) {
        const RectF controlStrip =
            RectF::FromXYWH(areaRight, bounds_.top, bounds_.right - areaRight, bounds_.height());
        D2D1_COLOR_F stripFill = theme.tabBarBackground;
        stripFill.a = 1.0f;  // deliberately opaque: the strip must occlude tabs
        context.fillRect(controlStrip, stripFill);

        const RectF prev = prevPageRect();
        const RectF next = nextPageRect();
        const RectF allTabs = allTabsDropdownRect();
        const RectF buttons[3] = {prev, next, allTabs};
        const bool hovered[3] = {prevPageHover_, nextPageHover_, allTabsHover_};
        for (int which = 0; which < 3; ++which) {
            const RectF& button = buttons[which];
            if (hovered[which]) {
                context.fillRoundedRect(button, 4.0f, DimColor(theme.tabHoverBackground, dim));
            }
            const float cx = button.center().x;
            const float cy = button.center().y;
            const D2D1_COLOR_F iconColor = DimColor(
                hovered[which] ? theme.tabActiveForeground : theme.tabInactiveForeground, dim);
            if (which == 0) {
                context.drawLine({cx + 2.0f, cy - 4.0f}, {cx - 2.0f, cy}, iconColor, 1.4f);
                context.drawLine({cx - 2.0f, cy}, {cx + 2.0f, cy + 4.0f}, iconColor, 1.4f);
            } else if (which == 1) {
                context.drawLine({cx - 2.0f, cy - 4.0f}, {cx + 2.0f, cy}, iconColor, 1.4f);
                context.drawLine({cx + 2.0f, cy}, {cx - 2.0f, cy + 4.0f}, iconColor, 1.4f);
            } else {
                // "v": down chevron over a list line = all open tabs dropdown.
                context.drawLine({cx - 3.0f, cy - 3.0f}, {cx, cy}, iconColor, 1.4f);
                context.drawLine({cx, cy}, {cx + 3.0f, cy - 3.0f}, iconColor, 1.4f);
                context.drawLine({cx - 3.0f, cy + 3.0f}, {cx + 3.0f, cy + 3.0f}, iconColor, 1.2f);
            }
        }
    }
    context.popClip();
}

bool TabBar::onMouseMove(PointF point) {
    if (bounds_.empty()) return false;
    if (!bounds_.contains(point)) {
        // v1.4.0 (UI-R9-02 / BR-76): the host keeps forwarding moves while a tab
        // drag is in flight or after the pointer left the strip, so every residual
        // hover highlight is cleared here. A dragged tab keeps accumulating
        // dragMoved_ outside the bounds, which is what lets a vertical pull out of
        // the strip reach onDetachTab() (MainWindow only ever saw in-bounds moves
        // before this fix).
        const bool changed = hoverIndex_ != -1 || closeHoverIndex_ != -1 || newTabHover_ ||
                             prevPageHover_ || nextPageHover_ || allTabsHover_;
        hoverIndex_ = -1;
        closeHoverIndex_ = -1;
        newTabHover_ = false;
        prevPageHover_ = false;
        nextPageHover_ = false;
        allTabsHover_ = false;
        if (dragIndex_ >= 0) {
            dragPoint_ = point;
            if (std::fabs(point.x - dragStart_.x) > 6.0f ||
                std::fabs(point.y - dragStart_.y) > 6.0f) {
                dragMoved_ = true;
            }
            dragTarget_ = dragIndex_;
        }
        return changed;
    }
    const int hit = hitTest(point);
    int closeHover = -1;
    if (hit >= 0) {
        const RectF close = closeRect(hit);
        if (close.inset(-3.0f).contains(point)) closeHover = hit;
    }
    const bool prevHover = overflow_ && prevPageRect().contains(point);
    const bool nextHover = overflow_ && nextPageRect().contains(point);
    const bool allTabsHover = overflow_ && allTabsDropdownRect().contains(point);
    const bool controlsChanged = prevHover != prevPageHover_ || nextHover != nextPageHover_ ||
                                 allTabsHover != allTabsHover_;
    prevPageHover_ = prevHover;
    nextPageHover_ = nextHover;
    allTabsHover_ = allTabsHover;
    const bool newTabHover = hit < 0 && !prevHover && !nextHover && !allTabsHover &&
                             point.x <= tabAreaRight() && newTabRect().contains(point);
    const bool changed = hit != hoverIndex_ || closeHover != closeHoverIndex_ ||
                         newTabHover != newTabHover_ || controlsChanged;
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
    if (button == MouseButton::Left && overflow_) {
        if (prevPageRect().contains(point)) {
            scrollOffset_ = std::max(0.0f, scrollOffset_ - 140.0f);
            return true;
        }
        if (nextPageRect().contains(point)) {
            scrollOffset_ = std::min(maxScroll(), scrollOffset_ + 140.0f);
            return true;
        }
        if (allTabsDropdownRect().contains(point)) {
            if (delegate_.onShowAllTabsMenu) {
                delegate_.onShowAllTabsMenu(allTabsDropdownRect());
            }
            return true;
        }
    }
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
    if (point.x <= tabAreaRight() && newTabRect().contains(point)) {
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
    updateOverflow();
    // v1.3.0 BR-58: one notch = 72 DIP (was 18 DIP: ~10 notches per tab).
    scrollOffset_ = std::clamp(scrollOffset_ - delta * kWheelStepDip, 0.0f, maxScroll());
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
