// SPDX-License-Identifier: MIT
// Status bar rendering / hit testing.
#include "ui/StatusBar.hpp"

#include <algorithm>

#include "ui/D2DContext.hpp"
#include "ui/FontManager.hpp"
#include "ui/ImageAssets.hpp"
#include "ui/ThemeManager.hpp"

namespace npide::ui {
namespace {

constexpr float kSegmentPadding = 9.0f;
constexpr float kSeparatorGap = 1.0f;

std::wstring ToWide(std::string_view text) { return D2DContext::Utf8ToWideText(text); }

}  // namespace

void StatusBar::initialize(FontManager* fonts, ThemeManager* theme, ImageAssets* icons) {
    fonts_ = fonts;
    theme_ = theme;
    icons_ = icons;
}

void StatusBar::addRegion(int id, const RectF& rect) {
    regions_.push_back(HitRegion{rect, id, 0});
}

void StatusBar::paint(D2DContext& context) {
    if (bounds_.empty()) return;
    const Theme& theme = theme_->theme();
    regions_.clear();
    context.fillRect(bounds_, theme.statusBarBackground);
    context.drawLine({bounds_.left, bounds_.top + 0.5f}, {bounds_.right, bounds_.top + 0.5f},
                     theme.panelBorder, 1.0f);

    IDWriteTextFormat* format = fonts_->uiSmall();
    const float centerY = bounds_.top + bounds_.height() * 0.5f;
    const float textHeight = fonts_->uiLineHeight();
    const float top = centerY - textHeight * 0.5f;

    const auto drawSegment = [&](float x, std::string_view text, float extraPadding,
                                 int region) -> float {
        const std::wstring wide = ToWide(text);
        const float width = fonts_->measureWidth(wide, format) + kSegmentPadding * 2.0f +
                            extraPadding;
        const RectF rect = RectF::FromXYWH(x, bounds_.top + 2.0f, width, bounds_.height() - 4.0f);
        if (hoverRegion_ == region) {
            context.fillRoundedRect(rect, 4.0f, theme.statusBarHoverBackground);
        }
        context.drawText(wide, format,
                         RectF::FromXYWH(rect.left + kSegmentPadding, top,
                                         std::max(1.0f, rect.width() - kSegmentPadding * 2.0f),
                                         textHeight),
                         theme.statusBarForeground, DWRITE_TEXT_ALIGNMENT_LEADING,
                         DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true);
        addRegion(region, rect);
        return width;
    };

    // ---- left: caret / selection / diagnostics --------------------------
    float x = bounds_.left + 4.0f;
    char buffer[128]{};
    std::snprintf(buffer, sizeof(buffer), "Ln %zu, Col %zu", state_.line, state_.column);
    x += drawSegment(x, buffer, 0.0f, RegionPosition);
    x += kSeparatorGap;
    if (state_.selectionChars > 0) {
        std::snprintf(buffer, sizeof(buffer), "已选 %zu 字符", state_.selectionChars);
        x += drawSegment(x, buffer, 0.0f, RegionSelection);
        x += kSeparatorGap;
    }
    if (state_.errorCount > 0 || state_.warningCount > 0) {
        const RectF badge = RectF::FromXYWH(x + kSegmentPadding, centerY - 5.0f, 10.0f, 10.0f);
        float extra = 14.0f;
        if (state_.errorCount > 0) {
            icons_->drawStatusDot(context, badge, theme.error);
        } else {
            icons_->drawStatusDot(context, badge, theme.warning);
        }
        std::snprintf(buffer, sizeof(buffer), "%d 个错误, %d 个警告", state_.errorCount,
                      state_.warningCount);
        const float width = drawSegment(x, buffer, extra, RegionDiagnostics);
        if (state_.errorCount > 0) {
            icons_->drawStatusDot(context, badge, theme.error);
        } else {
            icons_->drawStatusDot(context, badge, theme.warning);
        }
        x += width + kSeparatorGap;
    }
    if (state_.readOnly) {
        x += drawSegment(x, "只读", 0.0f, RegionMessage);
        x += kSeparatorGap;
    }
    if (state_.degraded) {
        x += drawSegment(x, "大文件保护模式", 0.0f, RegionMessage);
        x += kSeparatorGap;
    }
    if (!state_.trusted) {
        const RectF shield = RectF::FromXYWH(x + 4.0f, centerY - 6.0f, 12.0f, 12.0f);
        icons_->draw(context, IconId::Shield, shield, theme.warning);
        x += drawSegment(x, "受限模式", 16.0f, RegionTrust);
        x += kSeparatorGap;
    }
    if (!message_.empty()) {
        x += drawSegment(x, message_, 0.0f, RegionMessage);
    }

    // ---- right: build / run / toolchain / lsp / language / eol / enc ----
    struct RightSegment {
        std::string text;
        int region;
        float iconWidth;
        IconId icon;
    };
    std::vector<RightSegment> right;
    // Order is left-to-right logically; rendering walks it in reverse so that
    // the build / run buttons end up at the far right edge.
    right.push_back({state_.indent, RegionIndent, 0.0f, IconId::Menu});
    right.push_back({state_.encoding, RegionEncoding, 0.0f, IconId::File});
    right.push_back({state_.lineEnding, RegionLineEnding, 0.0f, IconId::File});
    right.push_back({state_.language, RegionLanguage, 0.0f, IconId::FileCode});
    if (!state_.lspLabel.empty()) {
        right.push_back({state_.lspLabel, RegionLsp, 12.0f, IconId::Check});
    }
    right.push_back({state_.toolchainLabel, RegionToolchain, 16.0f, IconId::Toolchain});
    right.push_back({"运行 F5", RegionRun, 14.0f, IconId::Run});
    right.push_back({state_.building ? "停止" : "编译 F7", RegionBuild, 16.0f,
                     state_.building ? IconId::Stop : IconId::Build});

    const bool narrow = bounds_.width() < 820.0f;
    float rightX = bounds_.right - 4.0f;
    for (auto it = right.rbegin(); it != right.rend(); ++it) {
        if (narrow && (it->region == RegionLsp || it->region == RegionIndent)) continue;
        const std::wstring wide = ToWide(it->text);
        float width = fonts_->measureWidth(wide, format) + kSegmentPadding * 2.0f + it->iconWidth;
        if (it->region == RegionToolchain) width = std::min(width, 260.0f);
        rightX -= width;
        if (rightX < x + 8.0f) break;
        const RectF rect = RectF::FromXYWH(rightX, bounds_.top + 2.0f, width, bounds_.height() - 4.0f);
        const bool hot = hoverRegion_ == it->region;
        const bool accentButton = it->region == RegionBuild || it->region == RegionRun;
        if (hot || accentButton) {
            context.fillRoundedRect(rect.inset(2.0f, 3.0f), 4.0f,
                                    accentButton ? theme.statusBarPillBackground
                                                 : theme.statusBarHoverBackground);
        }
        float textLeft = rect.left + kSegmentPadding;
        if (it->iconWidth > 0.0f) {
            const RectF iconBox =
                RectF::FromXYWH(rect.left + 4.0f, centerY - 6.0f, 12.0f, 12.0f);
            icons_->draw(context, it->icon, iconBox,
                         accentButton ? theme.accent : theme.statusBarForeground);
            textLeft += it->iconWidth - 4.0f;
        }
        const float textWidth = std::max(1.0f, rect.right - textLeft - kSegmentPadding * 0.5f);
        context.drawText(wide, format,
                         RectF::FromXYWH(textLeft, top, textWidth, textHeight),
                         it->region == RegionDiagnostics ? theme.error : theme.statusBarForeground,
                         DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false,
                         true);
        addRegion(it->region, rect);
        rightX -= kSeparatorGap;
    }
}

int StatusBar::regionAt(PointF point) const {
    for (const auto& region : regions_) {
        if (region.rect.contains(point)) return region.id;
    }
    return RegionNone;
}

bool StatusBar::onMouseMove(PointF point) {
    if (!bounds_.contains(point)) {
        const bool changed = hoverRegion_ != RegionNone;
        hoverRegion_ = RegionNone;
        return changed;
    }
    const int region = regionAt(point);
    const bool changed = region != hoverRegion_;
    hoverRegion_ = region;
    return changed;
}

bool StatusBar::onMouseDown(PointF point) {
    if (!bounds_.contains(point)) return false;
    const int region = regionAt(point);
    if (region != RegionNone && delegate_.onRegionClick) delegate_.onRegionClick(region);
    return true;
}

}  // namespace npide::ui
