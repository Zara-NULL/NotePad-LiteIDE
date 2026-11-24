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
    };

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
    // True when the point lands on a tab or the new-tab button (used by the
    // window hit test to decide between caption drag and client interaction).
    bool isInteractive(PointF point) const;

private:
    RectF tabRect(int index) const;
    RectF closeRect(int index) const;
    RectF newTabRect() const;
    RectF prevPageRect() const;
    RectF nextPageRect() const;
    float tabAreaRight() const;
    float contentWidth() const;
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
    float chromeOpacity_ = 1.0f;
};

}  // namespace npide::ui
