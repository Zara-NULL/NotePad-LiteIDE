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
#include <string_view>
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
    // v1.4.3 (UI-R12-01 / RAC-96): DIP caret rectangle of the filter field, used
    // by MainWindow to anchor the IME candidate window inside the popup instead of
    // letting the composition window jump back to the editor.
    RectF filterCaretRect() const;
    // First candidate index of the visible window (scroll offset). Read-only,
    // used by the wheel/keyboard scroll regression tests.
    int firstVisibleIndex() const { return scroll_; }

    void paint(D2DContext& context);
    bool handleKeyDown(WPARAM wParam);
    bool handleChar(wchar_t character);
    // T3.1 / UI-R11-01 / BR-100 / RAC-90: IME result strings arrive as UTF-16 and
    // may contain surrogate pairs (emoji, CJK Extension B). This feeds every
    // unit through the same buffering as handleChar(), so the filter always
    // receives valid UTF-8 code points (never half of a surrogate pair).
    bool handleImeText(std::wstring_view text);
    bool handleMouseDown(PointF point);
    bool handleMouseMove(PointF point);
    bool handleMouseWheel(PointF point, float delta);
    bool contains(PointF point) const { return visible_ && bounds_.contains(point); }

    // ---- v1.4.1 UI-R10-02 / BR-92 ------------------------------------------
    // Two-column row budget, extracted as a pure function so the overlap
    // regression is testable without a real window or D2D device.
    // `rowTextLeft` is the label column start; `textRightLimit` is the exclusive
    // right bound text may reach (scrollbar reserve already removed). The label
    // column keeps at least max(kMinLabelWidthFloor, available*ratio) and the
    // detail column can never start left of labelRect.right + kColumnGap, so a
    // 600+ DIP absolute path can no longer overrun the badge / label with a
    // negative X.
    struct RowColumns {
        float labelWidth = 0.0f;
        // 0 means "no detail column"; detailLeft is only meaningful otherwise.
        float detailWidth = 0.0f;
        float detailLeft = 0.0f;
    };
    static RowColumns ComputeRowColumns(float rowTextLeft, float textRightLimit,
                                        float measuredDetailWidth);
    // Backspace drops one whole UTF-8 code point (never half of a CJK glyph).
    static std::string EraseLastCodePoint(const std::string& text);
    // Incremental filter searches both columns (label and detail).
    static bool ItemMatchesFilter(const PopupItem& item, const std::string& filter);
    // v1.4.1 T3.4: compact candidate detail for goToDefinition() — the
    // workspace-relative directory (optional container prefix) with its middle
    // folded by U+2026 when long, instead of the full absolute path.
    static std::string CompactDetailPath(const std::string& fileUtf8,
                                         const std::string& workspaceRootUtf8,
                                         const std::string& container);

    static constexpr float kColumnGap = 12.0f;
    static constexpr float kScrollbarReserve = 8.0f;
    static constexpr float kMinLabelWidthFloor = 140.0f;
    static constexpr float kMinLabelWidthRatio = 0.42f;
    static constexpr float kPopupWidthRatio = 0.52f;
    static constexpr float kPopupMinWidth = 480.0f;
    static constexpr float kPopupMaxWidth = 680.0f;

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
    // High half of a surrogate pair typed through WM_CHAR / WM_IME_COMPOSITION.
    // 0 means "no unfinished pair".
    wchar_t pendingHighSurrogate_ = 0;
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
