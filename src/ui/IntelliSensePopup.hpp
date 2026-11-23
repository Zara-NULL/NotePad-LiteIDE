// SPDX-License-Identifier: MIT
// Local completion popup (FR-14 / UI-07): fuzzy-filtered candidate list,
// keyboard navigation, edge-clamped placement and WCAG-friendly contrast.
#pragma once

#include <windows.h>

#include <functional>
#include <string>
#include <vector>

#include "intelligence/CompletionEngine.hpp"
#include "ui/UiTypes.hpp"

namespace npide::ui {

class D2DContext;
class FontManager;
class ThemeManager;
class ImageAssets;

class IntelliSensePopup {
public:
    struct Delegate {
        std::function<void(const CompletionItem&)> onAccept;
        std::function<void()> onDismiss;
    };

    void initialize(FontManager* fonts, ThemeManager* theme, ImageAssets* icons);
    void setDelegate(Delegate delegate) { delegate_ = std::move(delegate); }
    void show(std::vector<CompletionItem> items, const RectF& caretRect, const RectF& windowBounds);
    void setItems(std::vector<CompletionItem> items);
    void hide();
    bool visible() const { return visible_; }
    const RectF& bounds() const { return bounds_; }
    std::size_t itemCount() const { return items_.size(); }

    void paint(D2DContext& context);
    bool handleKeyDown(WPARAM wParam);
    bool handleMouseDown(PointF point);
    bool handleMouseMove(PointF point);
    bool handleMouseWheel(PointF point, float delta);
    bool contains(PointF point) const { return visible_ && bounds_.contains(point); }

private:
    void reflow();
    void acceptSelected();
    float rowHeight() const;
    int visibleRowCount() const;

    FontManager* fonts_ = nullptr;
    ThemeManager* theme_ = nullptr;
    ImageAssets* icons_ = nullptr;
    Delegate delegate_;
    bool visible_ = false;
    std::vector<CompletionItem> items_;
    RectF caretRect_{};
    RectF windowBounds_{};
    RectF bounds_{};
    int selected_ = 0;
    int scroll_ = 0;
    int hoverRow_ = -1;
};

}  // namespace npide::ui
