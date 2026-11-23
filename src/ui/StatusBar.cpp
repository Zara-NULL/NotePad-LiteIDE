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

    // ---- right side: RAC-16 priority ----
    // Run/build pills keep the far-right slots, the toolchain capsule is never
    // dropped on narrow layouts (it gets an ellipsis and a compact minimum
    // width), and only the low-priority segments (LSP/language/EOL/encoding/
    // indent) may be sacrificed to make room. Left-side caret/diagnostics/trust
    // information is reserved up front so nothing overlaps.
    struct RightSegment {
        std::string text;
        int region;
        float iconWidth;
        IconId icon;
    };
    const auto segmentWidth = [&](const RightSegment& segment) -> float {
        return fonts_->measureWidth(ToWide(segment.text), format) + kSegmentPadding * 2.0f +
               segment.iconWidth;
    };

    // Exact width needed by the left-side information.
    char lnBuffer[96]{};
    std::snprintf(lnBuffer, sizeof(lnBuffer), "Ln %zu, Col %zu", state_.line, state_.column);
    float leftNeed = 4.0f + fonts_->measureWidth(ToWide(lnBuffer), format) +
                     kSegmentPadding * 2.0f + kSeparatorGap;
    if (state_.errorCount > 0 || state_.warningCount > 0) {
        char diagBuffer[96]{};
        std::snprintf(diagBuffer, sizeof(diagBuffer), "%d 个错误, %d 个警告", state_.errorCount,
                      state_.warningCount);
        leftNeed += fonts_->measureWidth(ToWide(diagBuffer), format) + kSegmentPadding * 2.0f +
                    14.0f + 4.0f + kSeparatorGap;
    }
    if (state_.readOnly) {
        leftNeed += fonts_->measureWidth(L"只读", format) + kSegmentPadding * 2.0f +
                    kSeparatorGap;
    }
    if (state_.degraded) {
        // Large-file protection indicator is critical information: keep room
        // for it instead of letting the right-hand segments starve it.
        leftNeed += fonts_->measureWidth(L"大文件保护模式", format) + kSegmentPadding * 2.0f +
                    kSeparatorGap;
    }
    if (!state_.trusted) {
        leftNeed += 16.0f + fonts_->measureWidth(L"受限模式", format) +
                    kSegmentPadding * 2.0f + kSeparatorGap;
    }
    const float leftReserve = std::min(leftNeed + 6.0f, bounds_.width() * 0.58f);
    const bool narrow = bounds_.width() < 820.0f;

    const RightSegment buildNormal{state_.building ? "停止" : "编译 F7", RegionBuild, 16.0f,
                                   state_.building ? IconId::Stop : IconId::Build};
    const RightSegment runNormal{"运行 F5", RegionRun, 14.0f, IconId::Run};
    // Narrow layouts may shorten the two pills so the toolchain capsule can keep
    // its >=96 DIP minimum (RAC-16) instead of vanishing.
    const RightSegment buildCompact{state_.building ? "停止" : "编译", RegionBuild, 16.0f,
                                    state_.building ? IconId::Stop : IconId::Build};
    const RightSegment runCompact{"运行", RegionRun, 14.0f, IconId::Run};
    const float normalButtons = segmentWidth(buildNormal) + segmentWidth(runNormal) +
                                kSeparatorGap * 2.0f + 4.0f;
    const float compactButtons = segmentWidth(buildCompact) + segmentWidth(runCompact) +
                                 kSeparatorGap * 2.0f + 4.0f;
    const float playArea = bounds_.width() - 4.0f - leftReserve;
    const bool compactPills = narrow && playArea - normalButtons < 96.0f &&
                              playArea - compactButtons >= 36.0f;
    const RightSegment& buildSegment = compactPills ? buildCompact : buildNormal;
    const RightSegment& runSegment = compactPills ? runCompact : runNormal;

    float rightX = bounds_.right - 4.0f;
    const auto drawRightSegment = [&](const RightSegment& segment, float width) {
        if (width <= 1.0f) return;
        rightX -= width;
        const RectF rect =
            RectF::FromXYWH(rightX, bounds_.top + 2.0f, width, bounds_.height() - 4.0f);
        const bool hot = hoverRegion_ == segment.region;
        const bool accentButton = segment.region == RegionBuild || segment.region == RegionRun;
        if (hot || accentButton) {
            context.fillRoundedRect(rect.inset(2.0f, 3.0f), 4.0f,
                                    accentButton ? theme.statusBarPillBackground
                                                 : theme.statusBarHoverBackground);
        }
        float textLeft = rect.left + kSegmentPadding;
        if (segment.iconWidth > 0.0f) {
            const RectF iconBox = RectF::FromXYWH(rect.left + 4.0f, centerY - 6.0f, 12.0f, 12.0f);
            icons_->draw(context, segment.icon, iconBox,
                         accentButton ? theme.accent : theme.statusBarForeground);
            textLeft += segment.iconWidth - 4.0f;
        }
        const float textWidth = std::max(1.0f, rect.right - textLeft - kSegmentPadding * 0.5f);
        if (segment.region == RegionToolchain) {
            // RAC-16: always ellipsised ("MSVC 19.51…" / "…") instead of a hard cut.
            context.drawTextEllipsis(ToWide(segment.text), format,
                                     RectF::FromXYWH(textLeft, top, textWidth, textHeight),
                                     theme.statusBarForeground,
                                     DWRITE_TEXT_ALIGNMENT_LEADING,
                                     DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        } else {
            context.drawText(ToWide(segment.text), format,
                             RectF::FromXYWH(textLeft, top, textWidth, textHeight),
                             theme.statusBarForeground, DWRITE_TEXT_ALIGNMENT_LEADING,
                             DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true);
        }
        addRegion(segment.region, rect);
        rightX -= kSeparatorGap;
    };

    // 1) Run / build pills always keep the far-right slots.
    drawRightSegment(buildSegment, segmentWidth(buildSegment));
    drawRightSegment(runSegment, segmentWidth(runSegment));

    // 2) Toolchain capsule: keep it visible with an ellipsis; add an extra 4 DIP
    //    so the gap to the Run pill is >=8 DIP.
    rightX -= 4.0f;
    const RightSegment toolchainSegment{state_.toolchainLabel, RegionToolchain, 16.0f,
                                        IconId::Toolchain};
    const float toolchainWanted = std::min(segmentWidth(toolchainSegment), 280.0f);
    const float toolchainAvailable = rightX - (bounds_.left + leftReserve);
    if (toolchainWanted > 1.0f) {
        const float toolchainWidth = std::min(toolchainWanted, toolchainAvailable);
        if (toolchainWidth >= 36.0f) drawRightSegment(toolchainSegment, toolchainWidth);
    }

    // 3) Only the optional segments are sacrificed when space runs out.
    std::vector<RightSegment> optional;
    if (!state_.lspLabel.empty()) {
        optional.push_back({state_.lspLabel, RegionLsp, 12.0f, IconId::Check});
    }
    optional.push_back({state_.language, RegionLanguage, 0.0f, IconId::FileCode});
    optional.push_back({state_.lineEnding, RegionLineEnding, 0.0f, IconId::File});
    optional.push_back({state_.encoding, RegionEncoding, 0.0f, IconId::File});
    optional.push_back({state_.indent, RegionIndent, 0.0f, IconId::Menu});
    for (const auto& segment : optional) {
        if (narrow && segment.region == RegionIndent) continue;
        const float width = segmentWidth(segment);
        if (rightX - width < bounds_.left + leftReserve) continue;
        drawRightSegment(segment, width);
    }
    const float leftLimit = std::max(bounds_.left + 8.0f, rightX - kSeparatorGap);

    // ---- left side: caret / selection / diagnostics / trust / transient ----
    context.pushClip(RectF{bounds_.left, bounds_.top, leftLimit, bounds_.bottom});
    const auto drawLeft = [&](float x, const std::string& text, float extraWidth,
                              int region) -> float {
        const std::wstring wide = ToWide(text);
        const float width =
            fonts_->measureWidth(wide, format) + kSegmentPadding * 2.0f + extraWidth;
        if (x + width > leftLimit) return 0.0f;
        const RectF rect = RectF::FromXYWH(x, bounds_.top + 2.0f, width, bounds_.height() - 4.0f);
        if (hoverRegion_ == region) context.fillRoundedRect(rect, 4.0f, theme.statusBarHoverBackground);
        // UI-NEW-02: leave room for the leading badge/shield glyph and keep a
        // >=4 DIP gap before the first character, so icons never overprint text.
        const float iconReserve = extraWidth > 0.0f ? extraWidth + 4.0f : 0.0f;
        const float textLeft = rect.left + kSegmentPadding + iconReserve;
        context.drawText(wide, format,
                         RectF::FromXYWH(textLeft, top,
                                         std::max(1.0f, rect.right - textLeft -
                                                            kSegmentPadding * 0.5f),
                                         textHeight),
                         theme.statusBarForeground, DWRITE_TEXT_ALIGNMENT_LEADING,
                         DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true);
        addRegion(region, rect);
        return width;
    };
    float x = bounds_.left + 4.0f;
    char buffer[160]{};
    std::snprintf(buffer, sizeof(buffer), "Ln %zu, Col %zu", state_.line, state_.column);
    float drawn = drawLeft(x, buffer, 0.0f, RegionPosition);
    if (drawn > 0.0f) x += drawn + kSeparatorGap;
    if (state_.selectionChars > 0) {
        std::snprintf(buffer, sizeof(buffer), "已选 %zu 字符", state_.selectionChars);
        drawn = drawLeft(x, buffer, 0.0f, RegionSelection);
        if (drawn > 0.0f) x += drawn + kSeparatorGap;
    }
    if ((state_.errorCount > 0 || state_.warningCount > 0) && x + 24.0f < leftLimit) {
        const RectF badge = RectF::FromXYWH(x + kSegmentPadding, centerY - 5.0f, 10.0f, 10.0f);
        std::snprintf(buffer, sizeof(buffer), "%d 个错误, %d 个警告", state_.errorCount,
                      state_.warningCount);
        drawn = drawLeft(x, buffer, 14.0f, RegionDiagnostics);
        if (drawn > 0.0f) {
            icons_->drawStatusDot(context, badge,
                                  state_.errorCount > 0 ? theme.error : theme.warning);
            x += drawn + kSeparatorGap;
        }
    }
    if (state_.readOnly) {
        drawn = drawLeft(x, "只读", 0.0f, RegionMessage);
        if (drawn > 0.0f) x += drawn + kSeparatorGap;
    }
    if (state_.degraded) {
        drawn = drawLeft(x, "大文件保护模式", 0.0f, RegionMessage);
        if (drawn > 0.0f) x += drawn + kSeparatorGap;
    }
    if (!state_.trusted) {
        drawn = drawLeft(x, "受限模式", 12.0f, RegionTrust);
        if (drawn > 0.0f) {
            icons_->draw(context, IconId::Shield,
                         RectF::FromXYWH(x + 4.0f, centerY - 6.0f, 12.0f, 12.0f),
                         theme.warning);
            x += drawn + kSeparatorGap;
        }
    }
    if (!message_.empty() && x + 90.0f < leftLimit) {
        drawLeft(x, message_, 0.0f, RegionMessage);
    }
    context.popClip();
}

bool StatusBar::regionRect(int region, RectF* out) const {
    if (out == nullptr) return false;
    for (const auto& entry : regions_) {
        if (entry.id == region) {
            *out = entry.rect;
            return true;
        }
    }
    return false;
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
