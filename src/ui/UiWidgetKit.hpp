// SPDX-License-Identifier: MIT
// Lightweight immediate-mode D2D widget kit for the Settings tab (GUI-TAB-04).
// Every primitive is drawn by us (no Win32 controls, no external UI framework);
// hover / pressed / focused states are passed in by the caller so the tab can
// route mouse and keyboard input explicitly (GUI-UX-05 focus rings).
#pragma once

#include <windows.h>

#include <string>
#include <string_view>

#include "ui/UiTypes.hpp"

namespace npide::ui {

class D2DContext;
class FontManager;
class ThemeManager;
class ImageAssets;
struct Theme;

class UiWidgetKit {
public:
    void initialize(FontManager* fonts, ThemeManager* theme, ImageAssets* icons);

    void drawSectionHeader(D2DContext& context, const RectF& rect, std::wstring_view title);
    void drawSwitch(D2DContext& context, const RectF& rect, bool on, bool hovered, bool focused);
    void drawSlider(D2DContext& context, const RectF& rect, float value, float minimum,
                    float maximum, bool hovered, bool focused);
    void drawStepper(D2DContext& context, const RectF& rect, std::wstring_view value,
                     bool hoverLeft, bool hoverRight);
    void drawDropdown(D2DContext& context, const RectF& rect, std::wstring_view value,
                      bool hovered, bool focused);
    void drawFilterInput(D2DContext& context, const RectF& rect, std::wstring_view text,
                         std::wstring_view placeholder, bool focused);
    void drawPillButton(D2DContext& context, const RectF& rect, std::wstring_view label,
                        bool primary, bool hovered, bool focused);
    void drawThemeCard(D2DContext& context, const RectF& rect, const Theme& preview,
                       std::wstring_view name, bool selected, bool hovered, bool focused);
    void drawNavigationItem(D2DContext& context, const RectF& rect, std::wstring_view label,
                            bool selected, bool hovered);

    // Geometry helpers shared between drawing and hit-testing.
    static RectF switchBox(const RectF& row);
    static RectF stepperLeft(const RectF& rect);
    static RectF stepperRight(const RectF& rect);
    static RectF sliderTrack(const RectF& rect);
    static float sliderFraction(const RectF& rect, PointF point);

    FontManager* fonts() const { return fonts_; }
    ThemeManager* theme() const { return theme_; }
    ImageAssets* icons() const { return icons_; }

private:
    FontManager* fonts_ = nullptr;
    ThemeManager* theme_ = nullptr;
    ImageAssets* icons_ = nullptr;
};

}  // namespace npide::ui
