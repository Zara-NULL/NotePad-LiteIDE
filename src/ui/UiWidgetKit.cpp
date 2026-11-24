// SPDX-License-Identifier: MIT
// Settings tab widget kit implementation (pure Direct2D).
#include "ui/UiWidgetKit.hpp"

#include <algorithm>
#include <cmath>

#include "ui/D2DContext.hpp"
#include "ui/FontManager.hpp"
#include "ui/ImageAssets.hpp"
#include "ui/ThemeManager.hpp"

namespace npide::ui {
namespace {

constexpr float kCornerSmall = 4.0f;
constexpr float kCornerCard = 8.0f;
constexpr float kFocusRingWidth = 2.0f;

D2D1_COLOR_F Dim(D2D1_COLOR_F color, float alpha) {
    color.a *= std::clamp(alpha, 0.0f, 1.0f);
    return color;
}

void DrawFocusRing(D2DContext& context, const RectF& rect, D2D1_COLOR_F ring) {
    context.strokeRoundedRect(rect.inset(-1.0f), kCornerSmall + 1.0f, ring, kFocusRingWidth);
}

}  // namespace

void UiWidgetKit::initialize(FontManager* fonts, ThemeManager* theme, ImageAssets* icons) {
    fonts_ = fonts;
    theme_ = theme;
    icons_ = icons;
}

RectF UiWidgetKit::switchBox(const RectF& row) {
    const float width = 36.0f;
    const float height = 20.0f;
    return RectF::FromXYWH(row.right - width - 8.0f, row.center().y - height * 0.5f, width,
                           height);
}

RectF UiWidgetKit::stepperLeft(const RectF& rect) {
    return RectF::FromXYWH(rect.left, rect.top, 26.0f, rect.height());
}

RectF UiWidgetKit::stepperRight(const RectF& rect) {
    return RectF::FromXYWH(rect.right - 26.0f, rect.top, 26.0f, rect.height());
}

RectF UiWidgetKit::sliderTrack(const RectF& rect) {
    return RectF::FromXYWH(rect.left, rect.center().y - 2.0f, rect.width() - 56.0f, 4.0f);
}

float UiWidgetKit::sliderFraction(const RectF& rect, PointF point) {
    const RectF track = sliderTrack(rect);
    if (track.width() <= 0.0f) return 0.0f;
    return std::clamp((point.x - track.left) / track.width(), 0.0f, 1.0f);
}

void UiWidgetKit::drawSectionHeader(D2DContext& context, const RectF& rect,
                                    std::wstring_view title) {
    if (fonts_ == nullptr || theme_ == nullptr) return;
    const Theme& theme = theme_->theme();
    context.drawText(title, fonts_->uiBold(), rect, theme.panelForeground,
                     DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false,
                     true);
}

void UiWidgetKit::drawSwitch(D2DContext& context, const RectF& rect, bool on, bool hovered,
                             bool focused) {
    if (theme_ == nullptr) return;
    const Theme& theme = theme_->theme();
    const D2D1_COLOR_F track = on ? (hovered ? theme.accentHover : theme.accent)
                                  : (hovered ? theme.controlHoverBackground : theme.controlBorder);
    context.fillRoundedRect(rect, rect.height() * 0.5f, track);
    const float thumb = rect.height() - 4.0f;
    const float cx = on ? rect.right - thumb * 0.5f - 2.0f : rect.left + thumb * 0.5f + 2.0f;
    context.fillCircle({cx, rect.center().y}, thumb * 0.5f, theme.controlBackground);
    if (focused) DrawFocusRing(context, rect.inset(-3.0f, -3.0f), theme.focusRing);
}

void UiWidgetKit::drawSlider(D2DContext& context, const RectF& rect, float value, float minimum,
                             float maximum, bool hovered, bool focused) {
    if (theme_ == nullptr) return;
    const Theme& theme = theme_->theme();
    const float fraction =
        maximum > minimum ? std::clamp((value - minimum) / (maximum - minimum), 0.0f, 1.0f) : 0.0f;
    const RectF track = sliderTrack(rect);
    context.fillRoundedRect(track, 2.0f, theme.controlBorder);
    context.fillRoundedRect(RectF::FromXYWH(track.left, track.top, track.width() * fraction,
                                            track.height()),
                            2.0f, theme.accent);
    const float knob = hovered ? 14.0f : 12.0f;
    context.fillCircle({track.left + track.width() * fraction, rect.center().y}, knob * 0.5f,
                       theme.controlBackground);
    context.strokeCircle({track.left + track.width() * fraction, rect.center().y}, knob * 0.5f,
                         theme.accent, 1.5f);
    if (fonts_ != nullptr) {
        char buffer[32]{};
        std::snprintf(buffer, sizeof(buffer), "%.1f", static_cast<double>(value));
        context.drawText(std::string_view(buffer), fonts_->uiSmall(),
                         RectF::FromXYWH(rect.right - 44.0f, rect.top, 44.0f, rect.height()),
                         theme.panelMutedForeground, DWRITE_TEXT_ALIGNMENT_TRAILING,
                         DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true);
    }
    if (focused) DrawFocusRing(context, rect, theme.focusRing);
}

void UiWidgetKit::drawStepper(D2DContext& context, const RectF& rect, std::wstring_view value,
                              bool hoverLeft, bool hoverRight) {
    if (theme_ == nullptr || fonts_ == nullptr) return;
    const Theme& theme = theme_->theme();
    context.fillRoundedRect(rect, kCornerSmall, theme.controlBackground);
    context.strokeRoundedRect(rect, kCornerSmall, theme.controlBorder, 1.0f);
    const RectF left = stepperLeft(rect);
    const RectF right = stepperRight(rect);
    if (hoverLeft) context.fillRoundedRect(left.inset(1.0f), kCornerSmall, theme.controlHoverBackground);
    if (hoverRight) context.fillRoundedRect(right.inset(1.0f), kCornerSmall, theme.controlHoverBackground);
    // UI-R5-01: draw real "-" and "+" vector glyphs instead of misusing the
    // ChevronRight / ChevronUp navigation arrows.
    const D2D1_COLOR_F glyphColor = theme.panelForeground;
    const float centerY = rect.center().y;
    const float half = 5.0f;
    const float leftCenterX = left.center().x;
    const float rightCenterX = right.center().x;
    context.drawLine({leftCenterX - half, centerY}, {leftCenterX + half, centerY}, glyphColor,
                     1.6f);
    context.drawLine({rightCenterX - half, centerY}, {rightCenterX + half, centerY}, glyphColor,
                     1.6f);
    context.drawLine({rightCenterX, centerY - half}, {rightCenterX, centerY + half}, glyphColor,
                     1.6f);
    context.drawText(value, fonts_->uiSmall(), rect, theme.panelForeground,
                     DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true);
}

void UiWidgetKit::drawDropdown(D2DContext& context, const RectF& rect, std::wstring_view value,
                               bool hovered, bool focused) {
    if (theme_ == nullptr || fonts_ == nullptr) return;
    const Theme& theme = theme_->theme();
    context.fillRoundedRect(rect, kCornerSmall,
                            hovered ? theme.controlHoverBackground : theme.controlBackground);
    context.strokeRoundedRect(rect, kCornerSmall, theme.controlBorder, 1.0f);
    context.drawText(value, fonts_->uiSmall(),
                     RectF::FromXYWH(rect.left + 8.0f, rect.top, rect.width() - 30.0f,
                                     rect.height()),
                     theme.panelForeground, DWRITE_TEXT_ALIGNMENT_LEADING,
                     DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true);
    if (icons_ != nullptr) {
        icons_->draw(context, IconId::ChevronDown,
                     RectF::FromXYWH(rect.right - 20.0f, rect.center().y - 6.0f, 12.0f, 12.0f),
                     theme.panelMutedForeground);
    }
    if (focused) DrawFocusRing(context, rect, theme.focusRing);
}

void UiWidgetKit::drawFilterInput(D2DContext& context, const RectF& rect, std::wstring_view text,
                                  std::wstring_view placeholder, bool focused) {
    if (theme_ == nullptr || fonts_ == nullptr) return;
    const Theme& theme = theme_->theme();
    context.fillRoundedRect(rect, kCornerSmall, theme.controlBackground);
    context.strokeRoundedRect(rect, kCornerSmall,
                              focused ? theme.focusRing : theme.controlBorder, focused ? 2.0f : 1.0f);
    if (icons_ != nullptr) {
        icons_->draw(context, IconId::Search,
                     RectF::FromXYWH(rect.left + 7.0f, rect.center().y - 6.0f, 12.0f, 12.0f),
                     theme.panelMutedForeground);
    }
    const std::wstring_view shown = text.empty() ? placeholder : text;
    context.drawText(shown, fonts_->uiSmall(),
                     RectF::FromXYWH(rect.left + 24.0f, rect.top, rect.width() - 28.0f,
                                     rect.height()),
                     text.empty() ? theme.panelMutedForeground : theme.panelForeground,
                     DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false,
                     true);
}

void UiWidgetKit::drawPillButton(D2DContext& context, const RectF& rect, std::wstring_view label,
                                 bool primary, bool hovered, bool focused) {
    if (theme_ == nullptr || fonts_ == nullptr) return;
    const Theme& theme = theme_->theme();
    const D2D1_COLOR_F background =
        primary ? (hovered ? theme.accentHover : theme.accent)
                : (hovered ? theme.controlHoverBackground : theme.controlBackground);
    context.fillRoundedRect(rect, rect.height() * 0.5f, background);
    if (!primary) context.strokeRoundedRect(rect, rect.height() * 0.5f, theme.controlBorder, 1.0f);
    context.drawText(label, fonts_->uiSmall(), rect,
                     primary ? theme.accentForeground : theme.panelForeground,
                     DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true);
    if (focused) DrawFocusRing(context, rect, theme.focusRing);
}

void UiWidgetKit::drawThemeCard(D2DContext& context, const RectF& rect, const Theme& preview,
                                std::wstring_view name, bool selected, bool hovered, bool focused) {
    if (theme_ == nullptr || fonts_ == nullptr) return;
    const Theme& theme = theme_->theme();
    // Preview swatch: mini window (title bar + canvas + accent strip).
    const RectF swatch = RectF::FromXYWH(rect.left + 8.0f, rect.top + 8.0f, rect.width() - 16.0f,
                                         rect.height() - 38.0f);
    context.fillRoundedRect(swatch, 6.0f, preview.windowBackground);
    context.fillRect(RectF::FromXYWH(swatch.left, swatch.top, swatch.width(), 14.0f),
                     preview.titleBarTop);
    context.fillRect(RectF::FromXYWH(swatch.left, swatch.top + 14.0f, swatch.width(),
                                     swatch.height() - 14.0f),
                     preview.code.editorBackground);
    context.fillRect(RectF::FromXYWH(swatch.left + 8.0f, swatch.top + 22.0f,
                                     swatch.width() - 16.0f, 3.0f),
                     preview.code.syntax[static_cast<std::size_t>(StyleId::Keyword)]);
    context.fillRect(RectF::FromXYWH(swatch.left + 8.0f, swatch.top + 30.0f,
                                     swatch.width() - 28.0f, 3.0f),
                     preview.code.syntax[static_cast<std::size_t>(StyleId::String)]);
    context.fillRect(RectF::FromXYWH(swatch.left + 8.0f, swatch.top + 38.0f,
                                     swatch.width() - 20.0f, 3.0f),
                     preview.panelMutedForeground);
    context.fillRect(RectF::FromXYWH(swatch.left, swatch.bottom - 6.0f, swatch.width(), 6.0f),
                     preview.statusBarBackground);
    context.fillRect(RectF::FromXYWH(swatch.left, swatch.bottom - 6.0f, 18.0f, 6.0f),
                     preview.accent);
    context.strokeRoundedRect(rect, kCornerCard,
                              selected ? theme.accent
                                       : (hovered ? theme.controlBorder : theme.panelBorder),
                              selected ? 2.0f : 1.0f);
    context.drawText(name, fonts_->uiSmall(),
                     RectF::FromXYWH(rect.left + 10.0f, rect.bottom - 28.0f, rect.width() - 20.0f,
                                     22.0f),
                     theme.panelForeground, DWRITE_TEXT_ALIGNMENT_LEADING,
                     DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true);
    if (focused) DrawFocusRing(context, rect, theme.focusRing);
}

void UiWidgetKit::drawNavigationItem(D2DContext& context, const RectF& rect,
                                     std::wstring_view label, bool selected, bool hovered) {
    if (theme_ == nullptr || fonts_ == nullptr) return;
    const Theme& theme = theme_->theme();
    if (selected || hovered) {
        context.fillRoundedRect(rect, 6.0f,
                                selected ? theme.panelSelectionBackground
                                         : theme.panelHoverBackground);
    }
    if (selected) {
        context.fillRect(RectF::FromXYWH(rect.left, rect.top + 6.0f, 3.0f, rect.height() - 12.0f),
                         theme.accent);
    }
    context.drawText(label, fonts_->uiSmall(),
                     RectF::FromXYWH(rect.left + 14.0f, rect.top, rect.width() - 22.0f,
                                     rect.height()),
                     selected ? theme.panelTabActiveForeground : theme.panelForeground,
                     DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true);
}

}  // namespace npide::ui
