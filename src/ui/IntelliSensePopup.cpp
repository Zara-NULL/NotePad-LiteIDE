// SPDX-License-Identifier: MIT
// Completion popup implementation.
#include "ui/IntelliSensePopup.hpp"

#include <algorithm>

#include "ui/D2DContext.hpp"
#include "ui/FontManager.hpp"
#include "ui/ImageAssets.hpp"
#include "ui/ThemeManager.hpp"

namespace npide::ui {
namespace {

constexpr float kPopupWidth = 380.0f;
constexpr int kMaxRows = 10;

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
}

void IntelliSensePopup::reflow() {
    const int rows = visibleRowCount();
    const float height = static_cast<float>(rows) * rowHeight() + 6.0f;
    const float width = std::min(kPopupWidth, std::max(200.0f, windowBounds_.width() - 16.0f));
    float left = caretRect_.left;
    float top = caretRect_.bottom + 2.0f;
    if (left + width > windowBounds_.right - 8.0f) left = windowBounds_.right - width - 8.0f;
    if (left < windowBounds_.left + 8.0f) left = windowBounds_.left + 8.0f;
    if (top + height > windowBounds_.bottom - 8.0f) {
        const float above = caretRect_.top - height - 2.0f;
        top = above >= windowBounds_.top + 8.0f ? above : windowBounds_.bottom - height - 8.0f;
    }
    bounds_ = RectF::FromXYWH(left, top, width, height);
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

void IntelliSensePopup::paint(D2DContext& context) {
    if (!visible_ || items_.empty() || fonts_ == nullptr) return;
    const Theme& theme = theme_->theme();
    context.fillRoundedRect(bounds_.offset(2.0f, 3.0f), 6.0f, theme.popupShadow);
    context.fillRoundedRect(bounds_, 6.0f, theme.popupBackground);
    context.strokeRoundedRect(bounds_, 6.0f, theme.popupBorder, 1.0f);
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
        IconId icon = IconId::Symbol;
        switch (item.kind) {
            case CompletionKind::Keyword: icon = IconId::FileCode; break;
            case CompletionKind::Function:
            case CompletionKind::Method: icon = IconId::Symbol; break;
            case CompletionKind::Snippet: icon = IconId::Lightbulb; break;
            case CompletionKind::Class:
            case CompletionKind::Struct:
            case CompletionKind::Enum: icon = IconId::Folder; break;
            case CompletionKind::Module: icon = IconId::Folder; break;
            default: icon = IconId::File; break;
        }
        icons_->draw(context, icon,
                     RectF::FromXYWH(rowRect.left + 8.0f, top + rowH * 0.5f - 6.0f, 12.0f, 12.0f),
                     theme.popupMutedForeground);
        const float detailWidth =
            item.detail.empty() ? 0.0f : fonts_->measureWidth(item.detail, fonts_->uiSmall()) + 14.0f;
        const float textLeft = rowRect.left + 26.0f;
        context.drawText(item.label, fonts_->uiSmall(),
                         RectF::FromXYWH(textLeft, top,
                                         std::max(10.0f, rowRect.right - textLeft - detailWidth),
                                         rowH),
                         index == selected_ ? theme.popupSelectionForeground : theme.popupForeground,
                         DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false,
                         true);
        if (!item.detail.empty()) {
            context.drawText(item.detail, fonts_->uiSmall(),
                             RectF::FromXYWH(rowRect.right - detailWidth, top, detailWidth - 8.0f,
                                             rowH),
                             theme.popupMutedForeground, DWRITE_TEXT_ALIGNMENT_TRAILING,
                             DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true);
        }
    }
    if (items_.size() > static_cast<std::size_t>(kMaxRows)) {
        // Small overflow indicator.
        char buffer[64]{};
        std::snprintf(buffer, sizeof(buffer), "%zu/%zu", static_cast<std::size_t>(selected_ + 1),
                      items_.size());
        context.drawText(buffer, fonts_->uiSmall(),
                         RectF::FromXYWH(bounds_.right - 60.0f, bounds_.bottom - 14.0f, 54.0f,
                                         12.0f),
                         theme.popupMutedForeground, DWRITE_TEXT_ALIGNMENT_TRAILING,
                         DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true);
    }
    context.popClip();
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
    return true;
}

bool IntelliSensePopup::handleMouseDown(PointF point) {
    if (!visible_) return false;
    if (!bounds_.contains(point)) {
        hide();
        if (delegate_.onDismiss) delegate_.onDismiss();
        return true;
    }
    const int row = static_cast<int>((point.y - bounds_.top - 3.0f) / rowHeight());
    const int index = scroll_ + row;
    if (index >= 0 && index < static_cast<int>(items_.size())) {
        selected_ = index;
        acceptSelected();
    }
    return true;
}

bool IntelliSensePopup::handleMouseMove(PointF point) {
    if (!visible_) return false;
    if (!bounds_.contains(point)) {
        hoverRow_ = -1;
        return true;
    }
    const int row = static_cast<int>((point.y - bounds_.top - 3.0f) / rowHeight());
    const int index = scroll_ + row;
    hoverRow_ = index >= 0 && index < static_cast<int>(items_.size()) ? index : -1;
    return true;
}

bool IntelliSensePopup::handleMouseWheel(PointF point, float delta) {
    if (!visible_ || !bounds_.contains(point)) return false;
    scroll_ = std::clamp(scroll_ - static_cast<int>(delta * 3.0f), 0,
                         std::max(0, static_cast<int>(items_.size()) - visibleRowCount()));
    return true;
}

}  // namespace npide::ui
