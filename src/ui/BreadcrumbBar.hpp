// SPDX-License-Identifier: MIT
// Single-line breadcrumb bar (FR-20 / FR-21): relative path segments followed
// by AST symbol segments, middle path collapse with an ellipsis when narrow.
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

struct BreadcrumbSegment {
    std::string label;
    std::string kind;      // file / folder / root / class / function / json-object ...
    bool isSymbol = false;
    int index = 0;
};

class BreadcrumbBar {
public:
    struct Delegate {
        std::function<void(int pathIndex)> onPathClicked;
        std::function<void(int symbolIndex)> onSymbolClicked;
        std::function<void()> onPathRootClicked;
    };

    void initialize(FontManager* fonts, ThemeManager* theme, ImageAssets* icons);
    void setDelegate(Delegate delegate) { delegate_ = std::move(delegate); }
    void setBounds(const RectF& bounds) { bounds_ = bounds; }
    const RectF& bounds() const { return bounds_; }
    void setSegments(std::vector<BreadcrumbSegment> pathSegments,
                     std::vector<BreadcrumbSegment> symbolSegments);
    void clearSegments();
    bool empty() const { return pathSegments_.empty() && symbolSegments_.empty(); }

    void paint(D2DContext& context);
    bool onMouseMove(PointF point);
    bool onMouseDown(PointF point);
    bool contains(PointF point) const { return bounds_.contains(point); }

    // Screen-space anchor for the popup under a path segment.
    POINT pathAnchor(HWND owner, int pathIndex) const;
    POINT symbolAnchor(HWND owner, int symbolIndex) const;
    // U4.3: hover tooltip text for the segment under the cursor (empty when the
    // hovered segment does not need one; ellipsis explains the collapsed middle).
    std::wstring tooltipTextForHovered() const;

private:
    struct LaidOutSegment {
        BreadcrumbSegment segment;
        RectF rect;
        bool isSymbol = false;
        bool isLastPath = false;
    };
    void layout();
    int hitTest(PointF point, bool* isSymbol) const;

    FontManager* fonts_ = nullptr;
    ThemeManager* theme_ = nullptr;
    ImageAssets* icons_ = nullptr;
    Delegate delegate_;
    RectF bounds_;
    std::vector<BreadcrumbSegment> pathSegments_;
    std::vector<BreadcrumbSegment> symbolSegments_;
    std::vector<LaidOutSegment> laidOut_;
    int hoverIndex_ = -1;
    bool hoverSymbol_ = false;
};

}  // namespace npide::ui
