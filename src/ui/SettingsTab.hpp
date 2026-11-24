// SPDX-License-Identifier: MIT
// Embedded graphical Settings tab (GUI-TAB-04 / U1.4): four pages rendered
// with the D2D widget kit, keyword filtering, atomic config persistence and
// live apply. It is a virtual tab owned by MainWindow (no TextDocument).
#pragma once

#include <windows.h>

#include <functional>
#include <string>
#include <vector>

#include "core/Settings.hpp"
#include "ui/UiTypes.hpp"
#include "ui/UiWidgetKit.hpp"

namespace npide::ui {

class D2DContext;
class FontManager;
class ThemeManager;
class ImageAssets;

class SettingsTab {
public:
    enum class Page : int { Appearance = 0, Editor = 1, Intelligence = 2, Toolchain = 3 };

    struct Delegate {
        // Called for every control change: apply + atomically persist.
        std::function<void(const AppSettings&, const std::string& themeName)> onChanged;
        // "打开 config.json 源码" button.
        std::function<void()> onOpenConfigJson;
    };

    void initialize(FontManager* fonts, ThemeManager* theme, ImageAssets* icons);
    void setDelegate(Delegate delegate) { delegate_ = std::move(delegate); }
    void setSettings(const AppSettings& settings, std::string themeName);
    const AppSettings& settings() const { return settings_; }

    void paint(D2DContext& context, const RectF& area);
    bool onMouseMove(PointF point);
    bool onMouseDown(PointF point);
    bool onMouseUp(PointF point);
    bool onMouseWheel(PointF point, float delta);
    bool onKeyDown(WPARAM key);
    bool onChar(wchar_t character);

private:
    struct Hit {
        RectF rect;
        int action = 0;
    };

    void rebuildHits(const RectF& area);
    void drawAppearance(D2DContext& context, const RectF& content);
    void drawEditor(D2DContext& context, const RectF& content);
    void drawIntelligence(D2DContext& context, const RectF& content);
    void drawToolchain(D2DContext& context, const RectF& content);
    bool rowVisible(std::wstring_view label) const;
    void addHit(const RectF& rect, int action);
    void notifyChanged();
    void activate(int action);
    void adjust(int action, int delta);
    bool hitAt(PointF point, int* action) const;
    void moveFocus(int delta);
    void layoutChrome(const RectF& area);

    FontManager* fonts_ = nullptr;
    ThemeManager* theme_ = nullptr;
    ImageAssets* icons_ = nullptr;
    Delegate delegate_;
    AppSettings settings_;
    std::string themeName_;
    std::wstring filter_;
    bool filterFocused_ = false;
    Page page_ = Page::Appearance;
    float scrollOffset_ = 0.0f;
    PointF hoverPoint_{-1.0f, -1.0f};
    int hoverAction_ = 0;
    int pressedAction_ = 0;
    int focusAction_ = 0;
    std::vector<Hit> hits_;
    UiWidgetKit kit_;
    RectF area_{};
    RectF navRect_{};
    RectF filterRect_{};
    RectF contentRect_{};
};

}  // namespace npide::ui
