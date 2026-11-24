// SPDX-License-Identifier: MIT
// Status bar rendering / hit testing (v1.1.0 GUI-UX-02): hairline grouped
// segments with right padding, trust safety dot in front of the toolchain
// capsule, smooth build pulse (only while building), filled Run pill vs
// outlined Build pill.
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
constexpr float kRightPadding = 8.0f;
constexpr float kDotSize = 8.0f;

std::wstring ToWide(std::string_view text) { return D2DContext::Utf8ToWideText(text); }

D2D1_COLOR_F TrustDotColor(const Theme& theme, int trust) {
    switch (trust) {
        case 1: return theme.badgeL1;
        case 2: return theme.badgeL2;
        case 3: return theme.badgeL3;
        default: return theme.statusBarForeground;
    }
}

// Fallback when the host has not yet filled StatusState::toolchainTrust: the
// "仅 L3" capsule text is an unambiguous L3-only signal.
int TrustFromLabel(const StatusState& state) {
    if (state.toolchainTrust != 0) return state.toolchainTrust;
    if (state.toolchainLabel.find("仅 L3") != std::string::npos) return 3;
    return 0;
}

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
    if (bounds_.empty() || fonts_ == nullptr) return;
    const Theme& theme = theme_->theme();
    regions_.clear();
    context.fillRect(bounds_, theme.statusBarBackground);
    context.drawLine({bounds_.left, bounds_.top + 0.5f}, {bounds_.right, bounds_.top + 0.5f},
                     theme.panelBorder, 1.0f);

    IDWriteTextFormat* format = fonts_->uiSmall();
    const float centerY = bounds_.top + bounds_.height() * 0.5f;
    const float textHeight = fonts_->uiLineHeight();
    const float top = centerY - textHeight * 0.5f;

    // ---- right side: RAC-16 priority ------------------------------------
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
        leftNeed += fonts_->measureWidth(L"只读", format) + kSegmentPadding * 2.0f + kSeparatorGap;
    }
    if (state_.degraded) {
        // Large-file protection indicator is critical information: keep room
        // for it instead of letting the right-hand segments starve it.
        leftNeed += fonts_->measureWidth(L"大文件保护模式", format) + kSegmentPadding * 2.0f +
                    kSeparatorGap;
    }
    if (!state_.trusted) {
        leftNeed += 16.0f + fonts_->measureWidth(L"受限模式", format) + kSegmentPadding * 2.0f +
                    kSeparatorGap;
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

    float rightX = bounds_.right - kRightPadding;
    const auto drawRightSegment = [&](const RightSegment& segment, float width) {
        if (width <= 1.0f) return;
        rightX -= width;
        const RectF rect =
            RectF::FromXYWH(rightX, bounds_.top + 2.0f, width, bounds_.height() - 4.0f);
        const bool hot = hoverRegion_ == segment.region;
        const bool isRun = segment.region == RegionRun;
        const bool isBuild = segment.region == RegionBuild;
        if (isRun) {
            // Run (F5) is the primary action: accent-filled pill.
            context.fillRoundedRect(rect.inset(1.0f, 3.0f), 5.0f,
                                    hot ? WithAlpha(theme.accent, 0.85f) : theme.accent);
        } else if (isBuild) {
            // Build (F7) stays an outlined pill; while building it turns red.
            if (hoverRegion_ == RegionBuild) {
                context.fillRoundedRect(rect.inset(1.0f, 3.0f), 5.0f, theme.statusBarHoverBackground);
            }
            context.strokeRoundedRect(rect.inset(1.0f, 3.0f), 5.0f,
                                      state_.building ? theme.badgeError
                                                      : WithAlpha(theme.accent, 0.75f),
                                      1.0f);
        } else if (hot) {
            context.fillRoundedRect(rect.inset(1.0f, 3.0f), 4.0f, theme.statusBarHoverBackground);
        }
        float textLeft = rect.left + kSegmentPadding;
        if (segment.region == RegionToolchain) {
            // Safety dot: L1 green / L2 blue / L3 amber before the capsule text.
            const int trust = TrustFromLabel(state_);
            const D2D1_COLOR_F dot = TrustDotColor(theme, trust);
            context.fillCircle({rect.left + 6.0f, centerY}, kDotSize * 0.5f, dot);
            if (trust == 3) {
                context.strokeCircle({rect.left + 6.0f, centerY}, kDotSize * 0.5f + 1.5f,
                                     WithAlpha(theme.badgeL3, 0.55f), 1.0f);
            }
            textLeft = rect.left + 14.0f;
        } else if (segment.iconWidth > 0.0f) {
            const RectF iconBox = RectF::FromXYWH(rect.left + 4.0f, centerY - 6.0f, 12.0f, 12.0f);
            D2D1_COLOR_F iconColor = theme.statusBarForeground;
            if (isRun) iconColor = theme.accentForeground;
            if (isBuild) iconColor = state_.building ? theme.badgeError : theme.accent;
            icons_->draw(context, segment.icon, iconBox, iconColor);
            textLeft += segment.iconWidth - 4.0f;
        }
        const D2D1_COLOR_F textColor =
            isRun ? theme.accentForeground
                  : (isBuild ? (state_.building ? theme.badgeError : theme.accent)
                             : theme.statusBarForeground);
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
                             RectF::FromXYWH(textLeft, top, textWidth, textHeight), textColor,
                             DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER,
                             false, true);
        }
        addRegion(segment.region, rect);
        rightX -= kSeparatorGap;
    };

    // 1) Run / build pills always keep the far-right slots.
    drawRightSegment(buildSegment, segmentWidth(buildSegment));
    drawRightSegment(runSegment, segmentWidth(runSegment));

    // 2) Toolchain capsule: keep it visible with an ellipsis.
    rightX -= 4.0f;
    const RightSegment toolchainSegment{state_.toolchainLabel, RegionToolchain, 16.0f,
                                        IconId::Toolchain};
    const float toolchainWanted =
        std::min(segmentWidth(toolchainSegment) + 4.0f, 280.0f);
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
        if (hoverRegion_ == region) {
            context.fillRoundedRect(rect, 4.0f, theme.statusBarHoverBackground);
        }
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
    // Hairline group separators between left-hand information groups.
    const auto drawSeparator = [&](float x) {
        if (x <= bounds_.left + 2.0f || x >= leftLimit - 2.0f) return;
        context.drawLine({x, bounds_.top + 5.0f}, {x, bounds_.bottom - 5.0f},
                         WithAlpha(theme.panelBorder, 0.85f), 1.0f);
    };
    float x = bounds_.left + 4.0f;
    char buffer[160]{};
    std::snprintf(buffer, sizeof(buffer), "Ln %zu, Col %zu", state_.line, state_.column);
    float drawn = drawLeft(x, buffer, 0.0f, RegionPosition);
    if (drawn > 0.0f) {
        x += drawn + kSeparatorGap;
        drawSeparator(x);
        x += kSeparatorGap + 1.0f;
    }
    if (state_.selectionChars > 0) {
        std::snprintf(buffer, sizeof(buffer), "已选 %zu 字符", state_.selectionChars);
        drawn = drawLeft(x, buffer, 0.0f, RegionSelection);
        if (drawn > 0.0f) {
            x += drawn + kSeparatorGap;
            drawSeparator(x);
            x += kSeparatorGap + 1.0f;
        }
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
            drawSeparator(x);
            x += kSeparatorGap + 1.0f;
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

    // ---- build progress pulse (only while building) ----------------------
    // A soft accent highlight travels along the bottom hairline; the host
    // window only has to repaint while needsAnimation() is true.
    if (state_.building) {
        const float barY = bounds_.bottom - 2.5f;
        context.fillRect(RectF::FromXYWH(bounds_.left, barY, bounds_.width(), 2.5f),
                         WithAlpha(theme.accent, 0.12f));
        const float pulseWidth = std::max(80.0f, bounds_.width() * 0.22f);
        const double phase = static_cast<double>(::GetTickCount64() % 2400) / 2400.0;
        const float travel = bounds_.width() + pulseWidth;
        const float start =
            bounds_.left - pulseWidth + static_cast<float>(phase) * travel;
        context.fillRect(RectF::FromXYWH(start, barY, pulseWidth, 2.5f),
                         WithAlpha(theme.accent, 0.75f));
    }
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
