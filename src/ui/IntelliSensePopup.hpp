// SPDX-License-Identifier: MIT
// Local completion popup (FR-14 / UI-07 / v1.1.0 GUI-DLG-04): completion-kind
// coloured badges, typed-prefix highlight, footer counter (no longer
// overlapping the last row), thin internal scrollbar and a non-obstructing
// signature/documentation side card.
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
    // Identifier prefix already typed before the caret, used to highlight the
    // matched prefix inside each candidate label.
    void setTypedPrefix(std::string prefix) { typedPrefix_ = std::move(prefix); }
    const std::string& typedPrefix() const { return typedPrefix_; }
    // Large-file read-only protection disables the rich detail card.
    void setDetailCardEnabled(bool enabled) { detailCardEnabled_ = enabled; }
    bool detailCardEnabled() const { return detailCardEnabled_; }
    // Geometry of the side card (empty when hidden) - exposed for tests.
    const RectF& detailCardBounds() const { return detailCardBounds_; }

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
    float footerHeight() const { return 20.0f; }
    int visibleRowCount() const;
    RectF scrollbarTrackRect() const;
    void drawKindBadge(D2DContext& context, const RectF& box, CompletionKind kind);
    void drawDetailCard(D2DContext& context);
    void drawFooter(D2DContext& context);

    FontManager* fonts_ = nullptr;
    ThemeManager* theme_ = nullptr;
    ImageAssets* icons_ = nullptr;
    Delegate delegate_;
    bool visible_ = false;
    bool detailCardEnabled_ = true;
    std::vector<CompletionItem> items_;
    RectF caretRect_{};
    RectF windowBounds_{};
    RectF bounds_{};
    RectF detailCardBounds_{};
    std::string typedPrefix_;
    int selected_ = 0;
    int scroll_ = 0;
    int hoverRow_ = -1;
};

}  // namespace npide::ui
