// SPDX-License-Identifier: MIT
// Quick jump popup implementation.
#include "ui/QuickJumpPopup.hpp"

#include <algorithm>

#include "core/Encoding.hpp"
#include "core/StringUtil.hpp"
#include "ui/D2DContext.hpp"
#include "ui/FontManager.hpp"
#include "ui/ImageAssets.hpp"
#include "ui/ThemeManager.hpp"

namespace npide::ui {
namespace {

constexpr float kPopupWidth = 440.0f;
constexpr float kFilterHeight = 30.0f;
constexpr float kMaxVisibleRows = 10.0f;

}  // namespace

void QuickJumpPopup::initialize(FontManager* fonts, ThemeManager* theme, ImageAssets* icons) {
    fonts_ = fonts;
    theme_ = theme;
    icons_ = icons;
}

float QuickJumpPopup::rowHeight() const {
    return fonts_ != nullptr ? std::max(22.0f, fonts_->uiLineHeight() + 6.0f) : 22.0f;
}

float QuickJumpPopup::filterHeight() const { return kFilterHeight; }

void QuickJumpPopup::show(Mode mode, std::vector<PopupItem> items, PointF anchor,
                          const RectF& windowBounds, std::string initialFilter) {
    mode_ = mode;
    items_ = std::move(items);
    anchor_ = anchor;
    windowBounds_ = windowBounds;
    filter_ = std::move(initialFilter);
    selected_ = 0;
    scroll_ = 0;
    hoverRow_ = -1;
    visible_ = true;
    reflow();
    refilter();
}

void QuickJumpPopup::hide() {
    visible_ = false;
    items_.clear();
    filtered_.clear();
    filter_.clear();
}

void QuickJumpPopup::reflow() {
    visibleRows_ = std::max(1, std::min(static_cast<int>(kMaxVisibleRows),
                                       static_cast<int>(items_.size())));
    const float height = filterHeight() + static_cast<float>(visibleRows_) * rowHeight();
    const float width = std::min(kPopupWidth, std::max(200.0f, windowBounds_.width() - 24.0f));
    float left = anchor_.x;
    float top = anchor_.y + 2.0f;
    if (left + width > windowBounds_.right - 8.0f) left = windowBounds_.right - width - 8.0f;
    if (left < windowBounds_.left + 8.0f) left = windowBounds_.left + 8.0f;
    // Flip above the anchor when there is not enough space below.
    float spaceBelow = windowBounds_.bottom - (anchor_.y + 6.0f);
    if (spaceBelow < height + 12.0f) {
        const float above = anchor_.y - height - 4.0f;
        top = above > windowBounds_.top + 4.0f ? above : windowBounds_.top + 4.0f;
    }
    if (top + height > windowBounds_.bottom - 4.0f) top = windowBounds_.bottom - height - 4.0f;
    bounds_ = RectF::FromXYWH(left, top, width, height);
}

void QuickJumpPopup::refilter() {
    filtered_.clear();
    for (std::size_t i = 0; i < items_.size(); ++i) {
        if (filter_.empty()) {
            filtered_.push_back(i);
            continue;
        }
        const int score = str::FuzzyMatch(items_[i].label, filter_, false);
        if (score >= 0) filtered_.push_back(i);
    }
    if (selected_ >= static_cast<int>(filtered_.size())) {
        selected_ = std::max(0, static_cast<int>(filtered_.size()) - 1);
    }
    scroll_ = std::clamp(scroll_, 0, std::max(0, static_cast<int>(filtered_.size()) - visibleRows_));
    reflow();
}

const PopupItem* QuickJumpPopup::selectedItem() const {
    if (!visible_ || selected_ < 0 || selected_ >= static_cast<int>(filtered_.size())) return nullptr;
    return &items_[filtered_[static_cast<std::size_t>(selected_)]];
}

void QuickJumpPopup::acceptSelected() {
    const PopupItem* item = selectedItem();
    if (item == nullptr) {
        hide();
        return;
    }
    PopupItem copy = *item;
    hide();
    if (delegate_.onAccept) delegate_.onAccept(copy);
}

void QuickJumpPopup::paint(D2DContext& context) {
    if (!visible_ || bounds_.empty() || fonts_ == nullptr) return;
    const Theme& theme = theme_->theme();
    context.fillRoundedRect(bounds_.offset(2.0f, 3.0f), 8.0f, theme.popupShadow);
    context.fillRoundedRect(bounds_, 8.0f, theme.popupBackground);
    context.strokeRoundedRect(bounds_, 8.0f, theme.popupBorder, 1.0f);
    context.pushClip(bounds_);
    const RectF filterRect{bounds_.left + 10.0f, bounds_.top + 4.0f, bounds_.right - 14.0f,
                           bounds_.top + filterHeight()};
    context.fillRoundedRect(filterRect, 4.0f, theme.controlBackground);
    const std::string display = filter_.empty() ? "输入以过滤…" : filter_;
    context.drawText(display, fonts_->uiSmall(), filterRect.inset(8.0f, 0.0f),
                     filter_.empty() ? theme.popupMutedForeground : theme.popupForeground,
                     DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true);
    if (!filter_.empty()) {
        const float width = fonts_->measureWidth(filter_, fonts_->uiSmall());
        const float caretX = std::min(filterRect.right - 6.0f, filterRect.left + 8.0f + width);
        context.drawLine({caretX, filterRect.top + 7.0f}, {caretX, filterRect.bottom - 7.0f},
                         theme.accent, 1.0f);
    }
    const float rowH = rowHeight();
    const float top = bounds_.top + filterHeight();
    if (filtered_.empty()) {
        context.drawText("没有匹配项", fonts_->uiSmall(),
                         RectF::FromXYWH(bounds_.left, top, bounds_.width(), rowH * 2.0f),
                         theme.popupMutedForeground, DWRITE_TEXT_ALIGNMENT_CENTER,
                         DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true);
    }
    context.pushClip(RectF{bounds_.left + 1.0f, top, bounds_.right - 1.0f,
                           bounds_.bottom - 1.0f});
    for (int i = 0; i < visibleRows_; ++i) {
        const int index = scroll_ + i;
        if (index >= static_cast<int>(filtered_.size())) break;
        const PopupItem& item = items_[filtered_[static_cast<std::size_t>(index)]];
        const float rowTop = top + static_cast<float>(i) * rowH;
        const RectF rowRect{bounds_.left + 2.0f, rowTop, bounds_.right - 2.0f, rowTop + rowH};
        if (index == selected_ || index == hoverRow_) {
            context.fillRoundedRect(rowRect.inset(1.0f, 1.0f), 4.0f,
                                    theme.popupSelectionBackground);
        }
        const float iconX = rowRect.left + 8.0f;
        IconId icon = IconId::File;
        if (item.isDirectory) {
            icon = IconId::Folder;
        } else if (item.kind == "function" || item.kind == "method") {
            icon = IconId::Symbol;
        } else if (item.kind == "class" || item.kind == "struct" || item.kind == "namespace") {
            icon = IconId::Folder;
        } else if (!item.kind.empty()) {
            icon = IconId::FileCode;
        }
        icons_->draw(context, icon,
                     RectF::FromXYWH(iconX, rowTop + rowH * 0.5f - 6.0f, 12.0f, 12.0f),
                     theme.popupMutedForeground);
        const float textLeft = iconX + 18.0f;
        const float detailWidth = item.detail.empty()
                                      ? 0.0f
                                      : fonts_->measureWidth(item.detail, fonts_->uiSmall()) + 16.0f;
        context.drawText(item.label, fonts_->uiSmall(),
                         RectF::FromXYWH(textLeft, rowTop,
                                         std::max(10.0f, rowRect.right - textLeft - detailWidth - 8.0f),
                                         rowH),
                         index == selected_ ? theme.popupSelectionForeground : theme.popupForeground,
                         DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false,
                         true);
        if (!item.detail.empty()) {
            context.drawText(item.detail, fonts_->uiSmall(),
                             RectF::FromXYWH(rowRect.right - detailWidth, rowTop, detailWidth - 8.0f,
                                             rowH),
                             theme.popupMutedForeground, DWRITE_TEXT_ALIGNMENT_TRAILING,
                             DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true);
        }
    }
    context.popClip();
    context.popClip();
}

bool QuickJumpPopup::handleKeyDown(WPARAM wParam) {
    if (!visible_) return false;
    const int page = std::max(1, visibleRows_);
    switch (wParam) {
        case VK_UP:
            selected_ = selected_ > 0 ? selected_ - 1 : 0;
            break;
        case VK_DOWN:
            if (selected_ + 1 < static_cast<int>(filtered_.size())) ++selected_;
            break;
        case VK_PRIOR:
            selected_ = std::max(0, selected_ - page);
            break;
        case VK_NEXT:
            selected_ = std::min(static_cast<int>(filtered_.size()) - 1, selected_ + page);
            break;
        case VK_RETURN:
            acceptSelected();
            return true;
        case VK_ESCAPE:
            hide();
            if (delegate_.onDismiss) delegate_.onDismiss();
            return true;
        case VK_BACK:
            if (!filter_.empty()) {
                filter_.pop_back();
                selected_ = 0;
                refilter();
            } else {
                hide();
                if (delegate_.onDismiss) delegate_.onDismiss();
            }
            return true;
        default:
            return false;
    }
    if (selected_ < scroll_) scroll_ = selected_;
    if (selected_ >= scroll_ + visibleRows_) scroll_ = selected_ - visibleRows_ + 1;
    return true;
}

bool QuickJumpPopup::handleChar(wchar_t character) {
    if (!visible_) return false;
    if (character < 0x20) return false;
    std::string utf8;
    AppendUtf8(utf8, static_cast<char32_t>(character));
    filter_ += utf8;
    selected_ = 0;
    refilter();
    return true;
}

bool QuickJumpPopup::handleMouseDown(PointF point) {
    if (!visible_) return false;
    if (!bounds_.contains(point)) {
        hide();
        if (delegate_.onDismiss) delegate_.onDismiss();
        return true;
    }
    if (point.y >= bounds_.top + filterHeight()) {
        const int row = static_cast<int>((point.y - bounds_.top - filterHeight()) / rowHeight());
        const int index = scroll_ + row;
        if (index >= 0 && index < static_cast<int>(filtered_.size())) {
            selected_ = index;
            acceptSelected();
        }
    }
    return true;
}

bool QuickJumpPopup::handleMouseMove(PointF point) {
    if (!visible_) return false;
    if (point.y >= bounds_.top + filterHeight() && bounds_.contains(point)) {
        const int row = static_cast<int>((point.y - bounds_.top - filterHeight()) / rowHeight());
        const int index = scroll_ + row;
        hoverRow_ = index >= 0 && index < static_cast<int>(filtered_.size()) ? index : -1;
    } else {
        hoverRow_ = -1;
    }
    return true;
}

bool QuickJumpPopup::handleMouseWheel(PointF point, float delta) {
    if (!visible_ || !bounds_.contains(point)) return false;
    scroll_ = std::clamp(scroll_ - static_cast<int>(delta * 3.0f), 0,
                         std::max(0, static_cast<int>(filtered_.size()) - visibleRows_));
    return true;
}

}  // namespace npide::ui
