// SPDX-License-Identifier: MIT
// v1.4.0 (BR-73 / LSP-R9-03): LSP status & configuration overlay panel.
//
// Owned by the lsp work package: the real diagnostics/config card (per-language
// probe state, block reason, launch error, last sanitized stderr, manual server
// path picker, reset-circuit/restart buttons). MainWindow forwards
// paint/mouse/keyboard to this panel while visible() is true; clicking the
// StatusBar LSP region calls MainWindow::openLspStatusPanel().
//
// The layout/hit-testing logic lives in the window-free LspPanelModel so it can
// be unit-tested in tests/ui without creating a HWND or a D2D device.
#pragma once

#include <windows.h>

#include <memory>
#include <string>
#include <vector>

#include "ui/UiTypes.hpp"

namespace npide::ui {

class MainWindow;
class D2DContext;
class ThemeManager;
struct Theme;
struct UiServices;

// T3.3 / LSP-R10-02: the overlay palette is derived from the ACTIVE
// ThemeManager theme (all 5 built-in themes incl. High Contrast), never from the
// OS dark/light flag. Exposed as a pure function so tests/ui can verify every
// theme without creating an HWND or a D2D device.
struct LspPanelPalette {
    D2D1_COLOR_F scrim = ColorHex(0x000000, 0.28f);
    D2D1_COLOR_F card = ColorHex(0x20242B);
    D2D1_COLOR_F cardBorder = ColorHex(0x3A414C);
    D2D1_COLOR_F foreground = ColorHex(0xE8EAED);
    D2D1_COLOR_F muted = ColorHex(0x9AA3AF);
    D2D1_COLOR_F accent = ColorHex(0x4C9AFF);
    D2D1_COLOR_F accentForeground = ColorHex(0xFFFFFF);
    D2D1_COLOR_F button = ColorHex(0x2C323B);
    D2D1_COLOR_F buttonHover = ColorHex(0x38404B);
    D2D1_COLOR_F buttonBorder = ColorHex(0x3A414C);
    D2D1_COLOR_F danger = ColorHex(0xF87171);
    D2D1_COLOR_F warning = ColorHex(0xFBBF24);
    D2D1_COLOR_F success = ColorHex(0x4ADE80);
};
LspPanelPalette LspPanelPaletteForTheme(const Theme& theme);

// One rendered language row: everything the diagnostics card shows.
struct LspPanelRowModel {
    std::string languageToken;   // "cpp" / "python" / ...
    std::string stateText;       // "就绪" / "启动中" / "失败" / "已熔断" / "未启动"
    std::string serverPath;      // discovered / manual executable (may be empty)
    std::string source;          // "PATH [L2]" / "manifest" / "manual" / ""
    std::string detail;          // block / launch reason (empty when healthy)
    std::string stderrSummary;   // last sanitized server stderr lines
    std::string installHint;     // install suggestion when nothing was found
    bool circuitOpen = false;
    bool manual = false;
    bool discovered = false;
};

// Actions returned by LspPanelModel::hitTest(); row actions add the row index.
enum class LspPanelAction : int {
    None = 0,
    Refresh = 1,
    Close = 2,
    SelectPath = 100,   // + row index
    Restart = 200,      // + row index
    ResetCircuit = 300, // + row index
};

// Pure, D2D-free layout + hit-testing model for the LSP diagnostics card.
class LspPanelModel {
public:
    static constexpr float kRowHeight = 64.0f;
    static constexpr float kButtonHeight = 22.0f;
    static constexpr float kHeaderHeight = 44.0f;
    static constexpr float kFooterHeight = 26.0f;
    static constexpr float kRowGap = 6.0f;
    static constexpr float kCardMaxWidth = 760.0f;
    static constexpr float kCardMinWidth = 520.0f;
    static constexpr float kCardMaxHeight = 560.0f;
    static constexpr float kPadding = 14.0f;

    void setRows(std::vector<LspPanelRowModel> rows);
    const std::vector<LspPanelRowModel>& rows() const { return rows_; }
    bool empty() const { return rows_.empty(); }

    // Lays the card out inside `bounds` (the editor area MainWindow passes to
    // paint()). Recomputes every button/row rectangle; harmless to call often.
    void layout(const RectF& bounds);
    const RectF& cardRect() const { return card_; }
    const RectF& viewportRect() const { return viewport_; }
    const RectF& refreshButtonRect() const { return refreshButton_; }
    const RectF& closeButtonRect() const { return closeButton_; }
    const std::vector<RectF>& rowRects() const { return rowRects_; }
    const std::vector<RectF>& pathRects() const { return pathRects_; }
    const std::vector<RectF>& restartRects() const { return restartRects_; }
    const std::vector<RectF>& resetRects() const { return resetRects_; }

    void setScroll(float scroll);
    void scrollBy(float delta);
    float scroll() const { return scroll_; }
    float maxScroll() const { return maxScroll_; }
    float contentHeight() const { return contentHeight_; }

    // Returns the action under `point`; `rowIndex` receives the row index for
    // row actions (SelectPath/Restart/ResetCircuit) and -1 otherwise. Only
    // rectangles currently inside the scroll viewport are hittable.
    LspPanelAction hitTest(PointF point, int* rowIndex) const;

    // Visible slice of the row list, clipped by the viewport (for painting).
    bool rowVisible(std::size_t index) const;
    RectF rowPaintRect(std::size_t index) const;

private:
    void recomputeRowRects();

    std::vector<LspPanelRowModel> rows_;
    RectF card_{};
    RectF viewport_{};
    RectF refreshButton_{};
    RectF closeButton_{};
    std::vector<RectF> rowRects_;
    std::vector<RectF> pathRects_;
    std::vector<RectF> restartRects_;
    std::vector<RectF> resetRects_;
    float scroll_ = 0.0f;
    float maxScroll_ = 0.0f;
    float contentHeight_ = 0.0f;
};

class LspPanel {
public:
    explicit LspPanel(MainWindow* owner);
    ~LspPanel();

    LspPanel(const LspPanel&) = delete;
    LspPanel& operator=(const LspPanel&) = delete;

    void show();
    void hide();
    bool visible() const { return visible_; }

    // v1.4.0: MainWindow binds its UiServices once when the panel is created
    // (MainWindowLspWiring.cpp), so the panel can read LspManager state and
    // persist a manual server path without any extra accessor on MainWindow.
    // T3.3: the active ThemeManager is passed here as well; the panel palette
    // follows all 5 built-in themes (incl. High Contrast) instead of the OS
    // dark flag.
    void bindServices(UiServices* services, ThemeManager* theme = nullptr);
    // Re-pulls the per-language status snapshot from the LSP manager.
    void refresh();

    void paint(D2DContext& context, const RectF& bounds);
    bool onMouseDown(PointF point, MouseButton button);
    bool onMouseUp(PointF point, MouseButton button);
    bool onMouseMove(PointF point);
    bool onMouseWheel(PointF point, float delta);
    bool onKeyDown(WPARAM virtualKey);
    // v1.4.0: swallow character input while the panel is open so typing never
    // reaches the editor underneath.
    bool onChar(wchar_t character);

    // Exposed for tests (the model is window-free).
    const LspPanelModel& model() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
    MainWindow* owner_ = nullptr;
    bool visible_ = false;
};

}  // namespace npide::ui
