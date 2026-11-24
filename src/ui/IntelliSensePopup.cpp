// SPDX-License-Identifier: MIT
// Completion popup implementation (v1.1.0 GUI-DLG-04).
#include "ui/IntelliSensePopup.hpp"

#include <algorithm>
#include <cstdio>

#include "ui/D2DContext.hpp"
#include "ui/FontManager.hpp"
#include "ui/ImageAssets.hpp"
#include "ui/ThemeManager.hpp"

namespace npide::ui {
namespace {

constexpr float kPopupWidth = 400.0f;
constexpr float kDetailCardWidth = 300.0f;
constexpr float kScrollbarWidth = 4.0f;
constexpr int kMaxRows = 10;

D2D1_COLOR_F KindColor(const Theme& theme, CompletionKind kind) {
    const auto syntax = [&theme](StyleId style) {
        return theme.code.syntax[static_cast<std::size_t>(style)];
    };
    switch (kind) {
        case CompletionKind::Keyword: return syntax(StyleId::Keyword);
        case CompletionKind::Variable: return syntax(StyleId::Variable);
        case CompletionKind::Function:
        case CompletionKind::Method: return syntax(StyleId::Function);
        case CompletionKind::Class:
        case CompletionKind::Struct:
        case CompletionKind::Enum:
        case CompletionKind::TypeParameter: return syntax(StyleId::Type);
        case CompletionKind::EnumMember:
        case CompletionKind::Constant: return syntax(StyleId::Constant);
        case CompletionKind::Macro: return syntax(StyleId::Macro);
        case CompletionKind::Module: return syntax(StyleId::Namespace);
        case CompletionKind::Property: return syntax(StyleId::Property);
        case CompletionKind::Snippet: return theme.accent;
        case CompletionKind::File:
        default: return theme.popupMutedForeground;
    }
}

const char* KindGlyph(CompletionKind kind) {
    switch (kind) {
        case CompletionKind::Keyword: return "K";
        case CompletionKind::Variable: return "v";
        case CompletionKind::Function:
        case CompletionKind::Method: return "f";
        case CompletionKind::Class: return "C";
        case CompletionKind::Struct: return "S";
        case CompletionKind::Enum: return "E";
        case CompletionKind::EnumMember: return "k";
        case CompletionKind::Macro: return "M";
        case CompletionKind::Module: return "N";
        case CompletionKind::Snippet: return "\xE2\x9C\xA6";  // ✦
        case CompletionKind::Constant: return "c";
        case CompletionKind::Property: return "p";
        case CompletionKind::File: return "F";
        case CompletionKind::TypeParameter: return "T";
        default: return "\xE2\x80\xA2";
    }
}

const char* KindName(CompletionKind kind) {
    switch (kind) {
        case CompletionKind::Keyword: return "关键字";
        case CompletionKind::Variable: return "变量";
        case CompletionKind::Function: return "函数";
        case CompletionKind::Method: return "方法";
        case CompletionKind::Class: return "类";
        case CompletionKind::Struct: return "结构体";
        case CompletionKind::Enum: return "枚举";
        case CompletionKind::EnumMember: return "枚举成员";
        case CompletionKind::Macro: return "宏";
        case CompletionKind::Module: return "模块";
        case CompletionKind::Snippet: return "片段";
        case CompletionKind::Constant: return "常量";
        case CompletionKind::Property: return "属性";
        case CompletionKind::File: return "文件";
        case CompletionKind::TypeParameter: return "类型参数";
        default: return "符号";
    }
}

bool StartsWithIgnoreCase(std::string_view text, std::string_view prefix) {
    if (prefix.size() > text.size()) return false;
    for (std::size_t i = 0; i < prefix.size(); ++i) {
        const auto a = static_cast<unsigned char>(text[i]);
        const auto b = static_cast<unsigned char>(prefix[i]);
        const auto lower = [](unsigned char value) {
            return value >= 'A' && value <= 'Z' ? static_cast<unsigned char>(value - 'A' + 'a')
                                                : value;
        };
        if (lower(a) != lower(b)) return false;
    }
    return true;
}

}  // namespace

void IntelliSensePopup::initialize(FontManager* fonts, ThemeManager* theme, ImageAssets* icons) {
    fonts_ = fonts;
    theme_ = theme;
    icons_ = icons;
}

float IntelliSensePopup::rowHeight() const {
    return fonts_ != nullptr ? std::max(22.0f, fonts_->uiLineHeight() + 6.0f) : 22.0f;
}

int IntelliSensePopup::visibleRowCount() const {
    return std::max(1, std::min(kMaxRows, static_cast<int>(items_.size())));
}

void IntelliSensePopup::show(std::vector<CompletionItem> items, const RectF& caretRect,
                             const RectF& windowBounds) {
    caretRect_ = caretRect;
    windowBounds_ = windowBounds;
    items_ = std::move(items);
    if (items_.empty()) {
        hide();
        return;
    }
    visible_ = true;
    selected_ = 0;
    scroll_ = 0;
    hoverRow_ = -1;
    reflow();
}

void IntelliSensePopup::setItems(std::vector<CompletionItem> items) {
    if (items.empty()) {
        hide();
        return;
    }
    const std::string previous = selected_ >= 0 && selected_ < static_cast<int>(items_.size())
                                     ? items_[static_cast<std::size_t>(selected_)].label
                                     : std::string();
    items_ = std::move(items);
    visible_ = true;
    selected_ = 0;
    for (std::size_t i = 0; i < items_.size(); ++i) {
        if (!previous.empty() && items_[i].label == previous) {
            selected_ = static_cast<int>(i);
            break;
        }
    }
    if (scroll_ > selected_) scroll_ = selected_;
    reflow();
}

void IntelliSensePopup::hide() {
    visible_ = false;
    items_.clear();
    selected_ = 0;
    scroll_ = 0;
    detailCardBounds_ = {};
}

void IntelliSensePopup::reflow() {
    const int rows = visibleRowCount();
    const float height = static_cast<float>(rows) * rowHeight() + 4.0f + footerHeight();
    const float width = std::min(kPopupWidth, std::max(220.0f, windowBounds_.width() - 16.0f));
    float left = caretRect_.left;
    float top = caretRect_.bottom + 2.0f;
    if (left + width > windowBounds_.right - 8.0f) left = windowBounds_.right - width - 8.0f;
    if (left < windowBounds_.left + 8.0f) left = windowBounds_.left + 8.0f;
    if (top + height > windowBounds_.bottom - 8.0f) {
        const float above = caretRect_.top - height - 2.0f;
        top = above >= windowBounds_.top + 8.0f ? above : windowBounds_.bottom - height - 8.0f;
    }
    bounds_ = RectF::FromXYWH(left, top, width, height);

    // Side card: prefer the right of the list, flip left, then fall back to
    // below/above the popup - never covering the candidate rows themselves.
    detailCardBounds_ = {};
    if (!detailCardEnabled_) return;
    const CompletionItem* item = selected_ >= 0 && selected_ < static_cast<int>(items_.size())
                                     ? &items_[static_cast<std::size_t>(selected_)]
                                     : nullptr;
    if (item == nullptr || (item->detail.empty() && item->documentation.empty())) return;
    const float cardHeight = std::min(150.0f, 96.0f + fonts_->uiLineHeight() * 2.0f);
    if (bounds_.right + 6.0f + kDetailCardWidth <= windowBounds_.right - 8.0f) {
        detailCardBounds_ =
            RectF::FromXYWH(bounds_.right + 6.0f, bounds_.top, kDetailCardWidth, cardHeight);
    } else if (bounds_.left - 6.0f - kDetailCardWidth >= windowBounds_.left + 8.0f) {
        detailCardBounds_ =
            RectF::FromXYWH(bounds_.left - 6.0f - kDetailCardWidth, bounds_.top, kDetailCardWidth,
                            cardHeight);
    }
}

void IntelliSensePopup::acceptSelected() {
    if (selected_ < 0 || selected_ >= static_cast<int>(items_.size())) {
        hide();
        return;
    }
    const CompletionItem item = items_[static_cast<std::size_t>(selected_)];
    hide();
    if (delegate_.onAccept) delegate_.onAccept(item);
}

RectF IntelliSensePopup::scrollbarTrackRect() const {
    const float top = bounds_.top + 3.0f;
    const float bottom = bounds_.bottom - footerHeight() - 2.0f;
    return RectF::FromXYWH(bounds_.right - kScrollbarWidth - 2.0f, top, kScrollbarWidth,
                           std::max(10.0f, bottom - top));
}

void IntelliSensePopup::drawKindBadge(D2DContext& context, const RectF& box,
                                      CompletionKind kind) {
    const Theme& theme = theme_->theme();
    IconId icon = IconId::Symbol;
    const char* token = "symbol";
    switch (kind) {
        case CompletionKind::Keyword: icon = IconId::Keyword; token = "keyword"; break;
        case CompletionKind::Variable: icon = IconId::Variable; token = "variable"; break;
        case CompletionKind::Function:
        case CompletionKind::Method: icon = IconId::Function; token = "function"; break;
        case CompletionKind::Class: icon = IconId::Class; token = "class"; break;
        case CompletionKind::Struct: icon = IconId::Struct; token = "struct"; break;
        case CompletionKind::Enum: icon = IconId::Struct; token = "type"; break;
        case CompletionKind::EnumMember:
        case CompletionKind::Constant: icon = IconId::Variable; token = "variable"; break;
        case CompletionKind::Macro: icon = IconId::Macro; token = "keyword"; break;
        case CompletionKind::Module: icon = IconId::Namespace; token = "module"; break;
        case CompletionKind::Snippet: icon = IconId::Snippet; token = "snippet"; break;
        case CompletionKind::Property: icon = IconId::Variable; token = "property"; break;
        case CompletionKind::File: icon = IconId::File; token = "file"; break;
        case CompletionKind::TypeParameter: icon = IconId::Class; token = "type"; break;
        default: break;
    }
    icons_->draw(context, icon, box, ImageAssets::symbolKindColor(token, theme.dark));
}

void IntelliSensePopup::drawFooter(D2DContext& context) {
    const Theme& theme = theme_->theme();
    const RectF footer = RectF::FromXYWH(bounds_.left, bounds_.bottom - footerHeight(),
                                         bounds_.width(), footerHeight());
    context.drawLine({footer.left, footer.top + 0.5f}, {footer.right, footer.top + 0.5f},
                     theme.popupBorder, 1.0f);
    context.drawText("Enter 接受   Esc 取消", fonts_->uiSmall(),
                     RectF::FromXYWH(footer.left + 8.0f, footer.top,
                                     std::max(20.0f, footer.width() - 90.0f), footer.height()),
                     theme.popupMutedForeground, DWRITE_TEXT_ALIGNMENT_LEADING,
                     DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true);
    char counter[64]{};
    std::snprintf(counter, sizeof(counter), "%d / %d", selected_ + 1,
                  static_cast<int>(items_.size()));
    context.drawText(std::string_view(counter), fonts_->uiSmall(),
                     RectF::FromXYWH(footer.right - 86.0f, footer.top, 78.0f, footer.height()),
                     theme.popupMutedForeground, DWRITE_TEXT_ALIGNMENT_TRAILING,
                     DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true);
}

void IntelliSensePopup::drawDetailCard(D2DContext& context) {
    if (detailCardBounds_.empty()) return;
    const Theme& theme = theme_->theme();
    const CompletionItem& item = items_[static_cast<std::size_t>(selected_)];
    context.fillRoundedRect(detailCardBounds_.offset(2.0f, 3.0f), 7.0f, theme.popupShadow);
    context.fillRoundedRect(detailCardBounds_, 7.0f, theme.surfaceElevated);
    context.strokeRoundedRect(detailCardBounds_, 7.0f, theme.popupBorder, 1.0f);
    context.strokeRoundedRect(detailCardBounds_.inset(1.0f), 6.0f, theme.strokeInnerBorder, 1.0f);
    context.pushClip(detailCardBounds_);
    const float left = detailCardBounds_.left + 10.0f;
    const float width = detailCardBounds_.width() - 20.0f;
    float top = detailCardBounds_.top + 8.0f;
    // Header: kind badge + kind name + label.
    const RectF badge = RectF::FromXYWH(left, top, 16.0f, 16.0f);
    drawKindBadge(context, badge, item.kind);
    context.drawTextEllipsis(
        std::string(KindName(item.kind)) + "  " + item.label, fonts_->uiBold(),
        RectF::FromXYWH(left + 22.0f, top, width - 22.0f, 16.0f), theme.popupForeground,
        DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    top += 22.0f;
    if (!item.detail.empty()) {
        context.drawTextEllipsis(item.detail, fonts_->mono(fonts_->editorFontSizeDip() * 0.78f),
                                 RectF::FromXYWH(left, top, width, 18.0f),
                                 theme.popupMutedForeground, DWRITE_TEXT_ALIGNMENT_LEADING,
                                 DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        top += 22.0f;
    }
    if (!item.documentation.empty()) {
        context.drawText(item.documentation, fonts_->uiSmall(),
                         RectF::FromXYWH(left, top, width,
                                         std::max(10.0f, detailCardBounds_.bottom - top - 8.0f)),
                         theme.popupMutedForeground, DWRITE_TEXT_ALIGNMENT_LEADING,
                         DWRITE_PARAGRAPH_ALIGNMENT_NEAR, true, true);
    }
    context.popClip();
}

void IntelliSensePopup::paint(D2DContext& context) {
    if (!visible_ || items_.empty() || fonts_ == nullptr) return;
    const Theme& theme = theme_->theme();
    context.fillRoundedRect(bounds_.offset(2.0f, 3.0f), 7.0f, theme.popupShadow);
    context.fillRoundedRect(bounds_, 7.0f, theme.popupBackground);
    context.strokeRoundedRect(bounds_, 7.0f, theme.popupBorder, 1.0f);
    context.pushClip(bounds_);
    const float rowH = rowHeight();
    for (int row = 0; row < visibleRowCount(); ++row) {
        const int index = scroll_ + row;
        if (index >= static_cast<int>(items_.size())) break;
        const CompletionItem& item = items_[static_cast<std::size_t>(index)];
        const float top = bounds_.top + 3.0f + static_cast<float>(row) * rowH;
        const RectF rowRect{bounds_.left + 2.0f, top, bounds_.right - 2.0f, top + rowH};
        if (index == selected_ || index == hoverRow_) {
            context.fillRoundedRect(rowRect.inset(1.0f, 1.0f), 4.0f,
                                    theme.popupSelectionBackground);
        }
        const RectF badge = RectF::FromXYWH(rowRect.left + 6.0f, top + rowH * 0.5f - 7.0f, 14.0f,
                                            14.0f);
        drawKindBadge(context, badge, item.kind);
        const float detailWidth =
            item.detail.empty() ? 0.0f : fonts_->measureWidth(item.detail, fonts_->uiSmall()) + 14.0f;
        const float textLeft = rowRect.left + 26.0f;
        const float labelWidth =
            std::max(10.0f, rowRect.right - textLeft - detailWidth - 12.0f);
        const RectF labelRect = RectF::FromXYWH(textLeft, top, labelWidth, rowH);
        const D2D1_COLOR_F baseColor =
            index == selected_ ? theme.popupSelectionForeground : theme.popupForeground;
        // Typed prefix highlight: only the leading characters that match the
        // identifier already typed before the caret.
        context.pushClip(labelRect);
        if (!typedPrefix_.empty() && StartsWithIgnoreCase(item.label, typedPrefix_)) {
            const std::wstring prefix = D2DContext::Utf8ToWideText(
                std::string_view(item.label).substr(0, typedPrefix_.size()));
            const float prefixWidth = fonts_->measureWidth(prefix, fonts_->uiSmall());
            context.fillRect(RectF::FromXYWH(textLeft - 0.5f, top + 3.0f, prefixWidth + 1.0f,
                                             rowH - 6.0f),
                             WithAlpha(theme.accent, 0.24f));
            context.drawText(prefix, fonts_->uiSmall(),
                             RectF::FromXYWH(textLeft, top, prefixWidth + 2.0f, rowH), theme.accent,
                             DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER,
                             false, true);
            const std::string_view rest =
                std::string_view(item.label).substr(std::min(typedPrefix_.size(), item.label.size()));
            context.drawText(rest, fonts_->uiSmall(),
                             RectF::FromXYWH(textLeft + prefixWidth, top,
                                             std::max(2.0f, labelRect.right - textLeft - prefixWidth),
                                             rowH),
                             baseColor, DWRITE_TEXT_ALIGNMENT_LEADING,
                             DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true);
        } else {
            context.drawText(item.label, fonts_->uiSmall(), labelRect, baseColor,
                             DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER,
                             false, true);
        }
        context.popClip();
        if (!item.detail.empty()) {
            context.drawText(item.detail, fonts_->uiSmall(),
                             RectF::FromXYWH(rowRect.right - detailWidth, top, detailWidth - 10.0f,
                                             rowH),
                             theme.popupMutedForeground, DWRITE_TEXT_ALIGNMENT_TRAILING,
                             DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true);
        }
    }
    // Independent thin scrollbar (right edge, above the footer).
    if (static_cast<int>(items_.size()) > visibleRowCount()) {
        const RectF track = scrollbarTrackRect();
        const float total = static_cast<float>(items_.size());
        const float visible = static_cast<float>(visibleRowCount());
        const float thumbHeight = std::max(18.0f, track.height() * visible / total);
        const float maxScroll = std::max(1.0f, total - visible);
        const float thumbTop =
            track.top + (track.height() - thumbHeight) * std::clamp(
                                                          static_cast<float>(scroll_) / maxScroll,
                                                          0.0f, 1.0f);
        context.fillRoundedRect(RectF::FromXYWH(track.left, thumbTop, track.width(), thumbHeight),
                                track.width() * 0.5f, WithAlpha(theme.scrollbarThumb, 0.9f));
    }
    drawFooter(context);
    context.popClip();
    drawDetailCard(context);
}

bool IntelliSensePopup::handleKeyDown(WPARAM wParam) {
    if (!visible_) return false;
    switch (wParam) {
        case VK_UP:
            selected_ = selected_ > 0 ? selected_ - 1 : 0;
            break;
        case VK_DOWN:
            if (selected_ + 1 < static_cast<int>(items_.size())) ++selected_;
            break;
        case VK_PRIOR:
            selected_ = std::max(0, selected_ - visibleRowCount());
            break;
        case VK_NEXT:
            selected_ = std::min(static_cast<int>(items_.size()) - 1,
                                 selected_ + visibleRowCount());
            break;
        case VK_RETURN:
            acceptSelected();
            return true;
        case VK_TAB:
            acceptSelected();
            return true;
        case VK_ESCAPE:
            hide();
            if (delegate_.onDismiss) delegate_.onDismiss();
            return true;
        default:
            return false;
    }
    if (selected_ < scroll_) scroll_ = selected_;
    if (selected_ >= scroll_ + visibleRowCount()) scroll_ = selected_ - visibleRowCount() + 1;
    reflow();
    return true;
}

bool IntelliSensePopup::handleMouseDown(PointF point) {
    if (!visible_ || !bounds_.contains(point)) return false;
    const float rowH = rowHeight();
    const float listTop = bounds_.top + 3.0f;
    if (point.y >= listTop && point.y < bounds_.bottom - footerHeight()) {
        const int row = static_cast<int>((point.y - listTop) / rowH);
        const int index = scroll_ + row;
        if (index >= 0 && index < static_cast<int>(items_.size())) {
            selected_ = index;
            acceptSelected();
        }
    }
    return true;
}

bool IntelliSensePopup::handleMouseMove(PointF point) {
    if (!visible_) return false;
    int previous = hoverRow_;
    hoverRow_ = -1;
    if (bounds_.contains(point)) {
        const float rowH = rowHeight();
        const float listTop = bounds_.top + 3.0f;
        if (point.y >= listTop && point.y < bounds_.bottom - footerHeight()) {
            const int row = static_cast<int>((point.y - listTop) / rowH);
            const int index = scroll_ + row;
            if (index >= 0 && index < static_cast<int>(items_.size())) hoverRow_ = index;
        }
    }
    return hoverRow_ != previous;
}

bool IntelliSensePopup::handleMouseWheel(PointF point, float delta) {
    if (!visible_ || !bounds_.contains(point)) return false;
    const int maxScroll = std::max(0, static_cast<int>(items_.size()) - visibleRowCount());
    scroll_ = std::clamp(scroll_ - static_cast<int>(delta * 3.0f), 0, maxScroll);
    return true;
}

}  // namespace npide::ui
