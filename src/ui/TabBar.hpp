// SPDX-License-Identifier: MIT
// Self-drawn multi-tab strip (NP-01 / UI-03): new tab button, dirty dot,
// close buttons, middle-click close, hover tooltips and drag reordering.
#pragma once

#include <windows.h>

#include <functional>
#include <string>
#include <vector>

#include "ui/UiTypes.hpp"

namespace npide::ui {

class D2DContext;
class FontManager;
class ThemeManager;
class ImageAssets;

struct TabVisualInfo {
    std::string title;
    std::string tooltip;
    bool modified = false;
    int errorCount = 0;
    int warningCount = 0;
    bool active = false;
};

class TabBar {
public:
    struct Delegate {
        std::function<void(int index)> onActivate;
        std::function<void(int index)> onClose;
        std::function<void()> onNewTab;
        std::function<void(int from, int to)> onReorder;
        std::function<void(int index, PointF screenPoint)> onContextMenu;
        // R1.4 / NP-01: dragged a tab out of the strip. The point is in physical
        // screen pixels; the owner decides whether it left the window bounds and
        // whether the tab was handed over to a new window.
        std::function<void(int index, PointF screenPoint)> onDetachTab;
        // v1.3.0 BR-58 / UX-R8-02: the overflow "v" button asks the owner to
        // show the full open-tab list as a themed popup anchored at `anchor`
        // (DIP client space, bottom-left of the button).
        std::function<void(RectF anchor)> onShowAllTabsMenu;
    };

    // v1.3.0 BR-58: fixed right-hand overflow control strip (< > v).
    static constexpr float kOverflowControlsWidth = 58.0f;
    // v1.3.0 BR-58: one mouse-wheel notch scrolls 72 DIP (was 18 DIP).
    static constexpr float kWheelStepDip = 72.0f;

    void initialize(FontManager* fonts, ThemeManager* theme, ImageAssets* icons);
    void setDelegate(Delegate delegate) { delegate_ = std::move(delegate); }
    void setBounds(const RectF& bounds);
    // GUI-TAB-01: window-focused chrome opacity (1.0 focused, 0.65 unfocused).
    void setChromeOpacity(float opacity) { chromeOpacity_ = opacity; }
    const RectF& bounds() const { return bounds_; }

    void setTabs(std::vector<TabVisualInfo> tabs);
    const std::vector<TabVisualInfo>& tabs() const { return tabs_; }
    int hoveredIndex() const { return hoverIndex_; }

    void paint(D2DContext& context);
    bool onMouseMove(PointF point);
    bool onMouseDown(PointF point, MouseButton button);
    bool onMouseUp(PointF point, MouseButton button);
    bool onMouseWheel(PointF point, float delta);

    bool contains(PointF point) const { return bounds_.contains(point); }
    // Screen-space tooltip for the hovered tab (empty when none).
    std::wstring tooltipForHovered() const;
    int hitTest(PointF point) const;
    // True when the point lands on a tab, the new-tab button or one of the
    // overflow controls (used by the window hit test to decide between caption
    // drag and client interaction).
    bool isInteractive(PointF point) const;
    // v1.3.0 BR-58: the point is one of the < > v overflow controls (the host
    // must not force-refresh the strip afterwards or it would undo paging).
    bool isOverflowControl(PointF point) const;
    // A tab drag is in flight (its release must never be swallowed).
    bool hasActiveDrag() const { return dragIndex_ >= 0; }

    // ---- v1.3.0 test-only accessors (tests/ui; no production behaviour) -----
    float scrollOffsetForTest() const { return scrollOffset_; }
    float maxScrollForTest() const;
    float tabAreaRightForTest() const { return tabAreaRight(); }
    float contentWidthForTest() const { return contentWidth(); }
    bool overflowForTest() const { return overflow_; }
    int hoveredIndexForTest() const { return hoverIndex_; }
    RectF prevPageRectForTest() const { return prevPageRect(); }
    RectF nextPageRectForTest() const { return nextPageRect(); }
    RectF allTabsDropdownRectForTest() const { return allTabsDropdownRect(); }
    RectF newTabRectForTest() const { return newTabRect(); }
    RectF tabRectForTest(int index) const { return tabRect(index); }

private:
    RectF tabRect(int index) const;
    RectF closeRect(int index) const;
    RectF newTabRect() const;
    RectF prevPageRect() const;
    RectF nextPageRect() const;
    RectF allTabsDropdownRect() const;
    float tabAreaRight() const;
    float contentWidth() const;
    float maxScroll() const;
    void updateOverflow();
    float tabWidth(const TabVisualInfo& tab) const;
    void ensureIndexVisible(int index);

    FontManager* fonts_ = nullptr;
    ThemeManager* theme_ = nullptr;
    ImageAssets* icons_ = nullptr;
    Delegate delegate_;
    RectF bounds_;
    std::vector<TabVisualInfo> tabs_;
    int hoverIndex_ = -1;
    int closeHoverIndex_ = -1;
    int pressedIndex_ = -1;
    int dragIndex_ = -1;
    int dragTarget_ = -1;
    bool newTabHover_ = false;
    PointF dragPoint_{};
    bool dragMoved_ = false;
    PointF dragStart_{};
    float scrollOffset_ = 0.0f;
    bool overflow_ = false;
    bool prevPageHover_ = false;
    bool nextPageHover_ = false;
    bool allTabsHover_ = false;
    float chromeOpacity_ = 1.0f;
};

}  // namespace npide::ui
