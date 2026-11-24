// SPDX-License-Identifier: MIT
// Empty-workspace welcome page painting / hit testing (v1.1.0 U1.5).
#include "ui/WelcomeView.hpp"

#include <algorithm>
#include <cmath>

#include "ui/D2DContext.hpp"
#include "ui/FontManager.hpp"
#include "ui/ImageAssets.hpp"
#include "ui/ThemeManager.hpp"

namespace npide::ui {
namespace {

constexpr float kSidePadding = 24.0f;
constexpr float kContentMaxWidth = 780.0f;
constexpr float kContentMinWidth = 240.0f;
constexpr float kLogoSize = 52.0f;
constexpr float kLogoRadius = 14.0f;
constexpr float kLogoTitleGap = 12.0f;
constexpr float kTitleHeight = 34.0f;
constexpr float kSubtitleHeight = 20.0f;
constexpr float kHeaderCardsGap = 24.0f;
constexpr float kCardHeight = 92.0f;
constexpr float kCardGap = 12.0f;
constexpr float kCardMaxWidth = 196.0f;
constexpr float kCardRadius = 10.0f;
constexpr float kRecentSectionGap = 20.0f;
constexpr float kRecentHeaderHeight = 22.0f;
constexpr float kRecentRowHeight = 30.0f;
constexpr float kRecentMaxRows = 8.0f;
constexpr float kHintsGap = 18.0f;
constexpr float kHintsHeight = 20.0f;

struct CardSpec {
    WelcomeView::TargetKind kind;
    const wchar_t* label;
    const wchar_t* shortcut;
    IconId icon;
};

const CardSpec kCards[] = {
    {WelcomeView::TargetKind::NewFile, L"新建文件", L"Ctrl+N", IconId::NewFile},
    {WelcomeView::TargetKind::OpenFile, L"打开文件", L"Ctrl+O", IconId::File},
    {WelcomeView::TargetKind::OpenFolder, L"打开文件夹", L"", IconId::FolderOpen},
    {WelcomeView::TargetKind::Settings, L"设置", L"", IconId::Settings},
};
constexpr int kCardCount = static_cast<int>(sizeof(kCards) / sizeof(kCards[0]));

}  // namespace

void WelcomeView::initialize(FontManager* fonts, ThemeManager* theme, ImageAssets* icons) {
    fonts_ = fonts;
    theme_ = theme;
    icons_ = icons;
    laidOutWidth_ = -1.0f;
    laidOutHeight_ = -1.0f;
}

void WelcomeView::setVisible(bool visible) {
    if (visible_ == visible) return;
    visible_ = visible;
    if (!visible_) {
        hoverTarget_ = -1;
        targets_.clear();
    }
}

void WelcomeView::setRecentFiles(std::vector<std::filesystem::path> recent) {
    recent_.clear();
    const std::size_t limit = static_cast<std::size_t>(kRecentMaxRows);
    recent_.reserve(std::min(limit, recent.size()));
    for (std::size_t i = 0; i < recent.size() && recent_.size() < limit; ++i) {
        recent_.push_back(std::move(recent[i]));
    }
    laidOutRecent_ = static_cast<std::size_t>(-1);
    hoverTarget_ = -1;
}

void WelcomeView::layout() {
    targets_.clear();
    if (!visible_ || bounds_.empty() || !initialized()) return;
    const float contentWidth =
        std::clamp(bounds_.width() - kSidePadding * 2.0f, kContentMinWidth, kContentMaxWidth);
    const float left = bounds_.left + (bounds_.width() - contentWidth) * 0.5f;
    // Responsive card grid: 4 columns on a wide editor, 2 on medium, 1 narrow.
    int columns = 1;
    if (contentWidth >= 560.0f) {
        columns = 4;
    } else if (contentWidth >= 320.0f) {
        columns = 2;
    }
    const int rows = (kCardCount + columns - 1) / columns;
    const float cardWidth =
        columns == 1 ? contentWidth
                     : std::min(kCardMaxWidth,
                                (contentWidth - kCardGap * static_cast<float>(columns - 1)) /
                                    static_cast<float>(columns));
    const float gridWidth = cardWidth * static_cast<float>(columns) +
                            kCardGap * static_cast<float>(columns - 1);
    const float gridLeft = bounds_.left + (bounds_.width() - gridWidth) * 0.5f;
    const float cardsHeight = kCardHeight * static_cast<float>(rows) +
                              kCardGap * static_cast<float>(rows - 1);
    const float recentHeight =
        recent_.empty() ? 0.0f
                        : kRecentSectionGap + kRecentHeaderHeight +
                              kRecentRowHeight * static_cast<float>(recent_.size());
    const float totalHeight = kLogoSize + kLogoTitleGap + kTitleHeight + kSubtitleHeight +
                              kHeaderCardsGap + cardsHeight + recentHeight + kHintsGap +
                              kHintsHeight;
    const float top =
        bounds_.top + std::clamp((bounds_.height() - totalHeight) * 0.33f, 16.0f, 110.0f);

    // Header: brand mark, product name and version subtitle.
    float y = top;
    const RectF logoRect = RectF::FromXYWH(bounds_.left + (bounds_.width() - kLogoSize) * 0.5f,
                                           y, kLogoSize, kLogoSize);
    // The logo rect is painted from the same geometry; keep it out of the target
    // list (decorative only).
    (void)logoRect;
    y += kLogoSize + kLogoTitleGap + kTitleHeight + kSubtitleHeight + kHeaderCardsGap;

    for (int card = 0; card < kCardCount; ++card) {
        const int column = card % columns;
        const int row = card / columns;
        Target target;
        target.kind = kCards[card].kind;
        target.rect = RectF::FromXYWH(gridLeft + static_cast<float>(column) * (cardWidth + kCardGap),
                                      y + static_cast<float>(row) * (kCardHeight + kCardGap),
                                      cardWidth, kCardHeight);
        targets_.push_back(target);
    }
    y += cardsHeight;

    if (!recent_.empty()) {
        y += kRecentSectionGap + kRecentHeaderHeight;
        for (std::size_t i = 0; i < recent_.size(); ++i) {
            Target target;
            target.kind = TargetKind::Recent;
            target.rect = RectF::FromXYWH(left, y, contentWidth, kRecentRowHeight);
            target.index = i;
            targets_.push_back(target);
            y += kRecentRowHeight;
        }
    }
    laidOutWidth_ = bounds_.width();
    laidOutHeight_ = bounds_.height();
    laidOutRecent_ = recent_.size();
}

int WelcomeView::hitTest(PointF point) const {
    for (std::size_t i = 0; i < targets_.size(); ++i) {
        if (targets_[i].rect.contains(point)) return static_cast<int>(i);
    }
    return -1;
}

bool WelcomeView::onMouseMove(PointF point) {
    if (!visible_) return false;
    if (laidOutWidth_ != bounds_.width() || laidOutHeight_ != bounds_.height() ||
        laidOutRecent_ != recent_.size()) {
        layout();
    }
    const int hover = hitTest(point);
    if (hover == hoverTarget_) return false;
    hoverTarget_ = hover;
    return true;
}

bool WelcomeView::onMouseDown(PointF point) {
    if (!visible_) return false;
    if (laidOutWidth_ != bounds_.width() || laidOutHeight_ != bounds_.height() ||
        laidOutRecent_ != recent_.size()) {
        layout();
    }
    const int index = hitTest(point);
    if (index < 0 || index >= static_cast<int>(targets_.size())) return false;
    const Target& target = targets_[static_cast<std::size_t>(index)];
    switch (target.kind) {
        case TargetKind::NewFile:
            if (delegate_.onNewFile) delegate_.onNewFile();
            return true;
        case TargetKind::OpenFile:
            if (delegate_.onOpenFile) delegate_.onOpenFile();
            return true;
        case TargetKind::OpenFolder:
            if (delegate_.onOpenFolder) delegate_.onOpenFolder();
            return true;
        case TargetKind::Settings:
            if (delegate_.onOpenSettings) delegate_.onOpenSettings();
            return true;
        case TargetKind::Recent:
            if (delegate_.onOpenRecent && target.index < recent_.size()) {
                delegate_.onOpenRecent(recent_[target.index]);
            }
            return true;
        case TargetKind::None:
            break;
    }
    return false;
}

void WelcomeView::paint(D2DContext& context) {
    if (!visible_ || bounds_.empty() || !initialized()) return;
    layout();
    const Theme& theme = theme_->theme();
    context.pushClip(bounds_);
    // Clean canvas: hide the empty editor's gutter / current-line decorations.
    context.fillRect(bounds_, theme.code.editorBackground);

    const float top = targets_.empty() ? bounds_.top + 40.0f : targets_.front().rect.top;
    const float headerTop = top - kHeaderCardsGap - kSubtitleHeight - kTitleHeight -
                            kLogoTitleGap - kLogoSize;
    const RectF logoRect = RectF::FromXYWH(bounds_.left + (bounds_.width() - kLogoSize) * 0.5f,
                                           headerTop, kLogoSize, kLogoSize);
    context.fillVerticalGradient(logoRect, theme.accent, theme.accentPressed, true, kLogoRadius);
    const RectF logoIcon = logoRect.inset(12.0f);
    if (icons_ != nullptr) icons_->draw(context, IconId::App, logoIcon, theme.accentForeground);
    IDWriteTextFormat* titleFormat =
        fonts_->font(26.0f, false, DWRITE_FONT_WEIGHT_SEMI_BOLD);
    // U4.4: Chinese-bearing titles are ellipsised rather than hard-clipped when
    // the window is narrower than the +20% CJK width budget.
    context.drawTextEllipsis(L"NotePad-LiteIDE", titleFormat,
                             RectF::FromXYWH(bounds_.left, headerTop + kLogoSize + kLogoTitleGap,
                                             bounds_.width(), kTitleHeight),
                             theme.code.editorForeground, DWRITE_TEXT_ALIGNMENT_CENTER,
                             DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    IDWriteTextFormat* subtitleFormat = fonts_->font(13.0f, false);
    context.drawTextEllipsis(version_, subtitleFormat,
                             RectF::FromXYWH(bounds_.left,
                                             headerTop + kLogoSize + kLogoTitleGap + kTitleHeight,
                                             bounds_.width(), kSubtitleHeight),
                             theme.hint, DWRITE_TEXT_ALIGNMENT_CENTER,
                             DWRITE_PARAGRAPH_ALIGNMENT_CENTER);

    for (std::size_t i = 0; i < targets_.size(); ++i) {
        const Target& target = targets_[static_cast<std::size_t>(i)];
        const bool hovered = static_cast<int>(i) == hoverTarget_;
        if (target.kind == TargetKind::Recent) {
            drawRecentRow(context, theme, target, hovered);
        } else {
            for (int card = 0; card < kCardCount; ++card) {
                if (kCards[card].kind != target.kind) continue;
                drawCard(context, theme, target, kCards[card].label, kCards[card].shortcut,
                         hovered);
                break;
            }
        }
    }
    drawHints(context, theme);
    context.popClip();
}

void WelcomeView::drawCard(D2DContext& context, const Theme& theme, const Target& target,
                           const wchar_t* label, const wchar_t* shortcut, bool hovered) {
    const RectF rect = target.rect;
    context.fillRoundedRect(rect, kCardRadius,
                            hovered ? theme.panelHoverBackground : theme.surfaceElevated);
    context.strokeRoundedRect(rect, kCardRadius,
                              hovered ? theme.accent : theme.controlBorder, hovered ? 1.5f : 1.0f);
    IDWriteTextFormat* labelFormat = fonts_->uiBold();
    IDWriteTextFormat* shortcutFormat = fonts_->uiSmall();
    const float iconSize = 22.0f;
    const RectF iconRect = RectF::FromXYWH(rect.left + 14.0f, rect.top + 14.0f, iconSize, iconSize);
    if (icons_ != nullptr) {
        for (int card = 0; card < kCardCount; ++card) {
            if (kCards[card].kind == target.kind) {
                icons_->draw(context, kCards[card].icon, iconRect,
                             hovered ? theme.accent : theme.accentHover);
                break;
            }
        }
    }
    const RectF labelRect =
        RectF::FromXYWH(rect.left + 12.0f, rect.top + 43.0f, rect.width() - 24.0f, 22.0f);
    context.drawTextEllipsis(label, labelFormat, labelRect, theme.code.editorForeground,
                             DWRITE_TEXT_ALIGNMENT_LEADING);
    if (shortcut != nullptr && shortcut[0] != L'\0') {
        const RectF shortcutRect =
            RectF::FromXYWH(rect.left + 12.0f, rect.top + kCardHeight - 30.0f,
                            rect.width() - 24.0f, 18.0f);
        context.drawTextEllipsis(shortcut, shortcutFormat, shortcutRect, theme.hint,
                                 DWRITE_TEXT_ALIGNMENT_LEADING);
    }
}

void WelcomeView::drawRecentRow(D2DContext& context, const Theme& theme, const Target& target,
                                bool hovered) {
    const RectF rect = target.rect;
    if (hovered) {
        context.fillRoundedRect(rect, 6.0f, theme.popupSelectionBackground);
    }
    const float pad = 8.0f;
    const RectF iconRect = RectF::FromXYWH(rect.left + pad, rect.top + (kRecentRowHeight - 16.0f) * 0.5f,
                                           16.0f, 16.0f);
    if (icons_ != nullptr) {
        icons_->draw(context, IconId::FileCode, iconRect, theme.accentHover);
    }
    const std::filesystem::path& file = recent_[target.index];
    const std::wstring name = file.filename().wstring();
    const std::wstring parent = file.parent_path().wstring();
    const float textLeft = rect.left + pad + 16.0f + 8.0f;
    const float nameWidth = std::max(80.0f, (rect.right - textLeft) * 0.52f);
    context.drawTextEllipsis(name, fonts_->ui(),
                             RectF::FromXYWH(textLeft, rect.top, nameWidth, kRecentRowHeight),
                             theme.code.editorForeground, DWRITE_TEXT_ALIGNMENT_LEADING);
    context.drawTextEllipsis(
        parent, fonts_->uiSmall(),
        RectF::FromXYWH(textLeft + nameWidth + 12.0f, rect.top,
                        std::max(0.0f, rect.right - (textLeft + nameWidth + 12.0f) - pad),
                        kRecentRowHeight),
        theme.hint, DWRITE_TEXT_ALIGNMENT_TRAILING);
}

void WelcomeView::drawHints(D2DContext& context, const Theme& theme) {
    // Hint strip pinned under the content block (still inside the clipped area).
    float bottom = bounds_.top + 20.0f;
    if (!targets_.empty()) bottom = targets_.back().rect.bottom + kHintsGap;
    const RectF hintRect =
        RectF::FromXYWH(bounds_.left, bottom, bounds_.width(), kHintsHeight);
    context.drawTextEllipsis(
        L"Ctrl+N 新建   ·   Ctrl+O 打开文件   ·   Ctrl+P 快速打开   ·   F7 编译",
        fonts_->uiSmall(), hintRect, theme.hint, DWRITE_TEXT_ALIGNMENT_CENTER,
        DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
}

}  // namespace npide::ui
