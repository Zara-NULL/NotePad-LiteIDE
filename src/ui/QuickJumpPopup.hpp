// SPDX-License-Identifier: MIT
// Breadcrumb-driven quick jump popup (FR-22 / W3.4): sibling file list with
// incremental typing filter, outline tree list and quick-open mode.
#pragma once

#include <windows.h>

#include <filesystem>
#include <functional>
#include <string>
#include <vector>

#include "core/Types.hpp"
#include "ui/UiTypes.hpp"

namespace npide::ui {

class D2DContext;
class FontManager;
class ThemeManager;
class ImageAssets;

struct PopupItem {
    std::string label;
    std::string detail;
    std::string kind;
    std::filesystem::path file;
    Position position;
    Range range;
    bool isDirectory = false;
};

class QuickJumpPopup {
public:
    enum class Mode { PathJump = 0, Outline = 1, QuickOpen = 2, WorkspaceSymbol = 3 };

    struct Delegate {
        std::function<void(const PopupItem&)> onAccept;
        std::function<void()> onDismiss;
    };

    void initialize(FontManager* fonts, ThemeManager* theme, ImageAssets* icons);
    void setDelegate(Delegate delegate) { delegate_ = std::move(delegate); }
    void show(Mode mode, std::vector<PopupItem> items, PointF anchor, const RectF& windowBounds,
              std::string initialFilter = {});
    void hide();
    bool visible() const { return visible_; }
    Mode mode() const { return mode_; }
    const RectF& bounds() const { return bounds_; }
    const std::string& filter() const { return filter_; }

    void paint(D2DContext& context);
    bool handleKeyDown(WPARAM wParam);
    bool handleChar(wchar_t character);
    bool handleMouseDown(PointF point);
    bool handleMouseMove(PointF point);
    bool handleMouseWheel(PointF point, float delta);
    bool contains(PointF point) const { return visible_ && bounds_.contains(point); }

private:
    void reflow();
    void refilter();
    void acceptSelected();
    const PopupItem* selectedItem() const;
    float rowHeight() const;
    float filterHeight() const;

    FontManager* fonts_ = nullptr;
    ThemeManager* theme_ = nullptr;
    ImageAssets* icons_ = nullptr;
    Delegate delegate_;
    bool visible_ = false;
    Mode mode_ = Mode::PathJump;
    std::vector<PopupItem> items_;
    std::vector<std::size_t> filtered_;
    std::string filter_;
    PointF anchor_{};
    RectF windowBounds_{};
    RectF bounds_{};
    int selected_ = 0;
    int scroll_ = 0;
    int hoverRow_ = -1;
    int visibleRows_ = 10;
};

}  // namespace npide::ui
