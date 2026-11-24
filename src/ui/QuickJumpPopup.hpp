// SPDX-License-Identifier: MIT
// Breadcrumb-driven quick jump popup (FR-22 / W3.4 / v1.1.0 GUI-DLG-03):
// incremental typing filter with fuzzy-match character highlighting, a top
// mode-pill strip (path jump / outline / quick open / workspace symbols),
// semantic symbol badges, a thin internal scrollbar and a keyboard-hint footer.
#pragma once

#include <windows.h>

#include <filesystem>
#include <functional>
#include <string>
#include <utility>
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
        // Appended (existing 2-lambda aggregate initialisers keep compiling):
        // clicking a top mode pill asks the host window to re-open the popup in
        // that mode (the popup itself has no data source).
        std::function<void(Mode)> onModeRequested;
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
    float modeRowHeight() const { return 26.0f; }
    float filterHeight() const { return 32.0f; }
    float footerHeight() const { return 22.0f; }
    RectF modePillRect(int index) const;
    RectF scrollbarTrackRect() const;
    // Fuzzy subsequence highlights of `filter` inside `label` as
    // (highlighted, text) runs (ASCII case-insensitive).
    static std::vector<std::pair<bool, std::string>> highlightRuns(const std::string& label,
                                                                   const std::string& filter);
    void drawSymbolBadge(D2DContext& context, const RectF& box, const PopupItem& item);
    void drawFooter(D2DContext& context);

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
    int hoverPill_ = -1;
    int visibleRows_ = 10;
    bool draggingThumb_ = false;
};

}  // namespace npide::ui
