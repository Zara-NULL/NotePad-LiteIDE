// SPDX-License-Identifier: MIT
// Quick jump popup implementation (v1.1.0 GUI-DLG-03).
#include "ui/QuickJumpPopup.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>

#include "core/Encoding.hpp"
#include "core/StringUtil.hpp"
#include "ui/D2DContext.hpp"
#include "ui/FontManager.hpp"
#include "ui/ImageAssets.hpp"
#include "ui/ThemeManager.hpp"

namespace npide::ui {
namespace {

constexpr float kPopupWidth = 470.0f;
constexpr float kMaxVisibleRows = 10.0f;
constexpr float kScrollbarWidth = 4.0f;

D2D1_COLOR_F SymbolColor(const Theme& theme, std::string_view kind) {
    const auto syntax = [&theme](StyleId style) {
        return theme.code.syntax[static_cast<std::size_t>(style)];
    };
    if (kind == "class" || kind == "struct" || kind == "enum" || kind == "type" ||
        kind == "interface") {
        return syntax(StyleId::Type);
    }
    if (kind == "function" || kind == "method" || kind == "constructor") {
        return syntax(StyleId::Function);
    }
    if (kind == "variable" || kind == "field" || kind == "property" || kind == "parameter") {
        return syntax(StyleId::Variable);
    }
    if (kind == "constant" || kind == "enumMember") return syntax(StyleId::Constant);
    if (kind == "namespace" || kind == "module") return syntax(StyleId::Namespace);
    if (kind == "keyword") return syntax(StyleId::Keyword);
    return theme.popupMutedForeground;
}

// One-character glyph for the semantic badge (A adds dedicated Class /
// Function / Variable icons in ImageAssets; this local glyph keeps the popup
// self-contained until those land).
const char* SymbolGlyph(std::string_view kind) {
    if (kind == "class" || kind == "struct" || kind == "interface") return "C";
    if (kind == "enum") return "E";
    if (kind == "type") return "T";
    if (kind == "function" || kind == "method" || kind == "constructor") return "f";
    if (kind == "variable" || kind == "field" || kind == "property" ||
        kind == "parameter") {
        return "v";
    }
    if (kind == "constant" || kind == "enumMember") return "k";
    if (kind == "namespace" || kind == "module") return "N";
    if (kind == "keyword") return "K";
    if (kind == "snippet") return "S";
    return "\xE2\x80\xA2";  // bullet
}

const char* ModeLabel(QuickJumpPopup::Mode mode) {
    switch (mode) {
        case QuickJumpPopup::Mode::PathJump: return "路径跳转";
        case QuickJumpPopup::Mode::Outline: return "文档大纲";
        case QuickJumpPopup::Mode::QuickOpen: return "快速打开";
        case QuickJumpPopup::Mode::WorkspaceSymbol:
        default: return "工作区符号";
    }
}

}  // namespace

void QuickJumpPopup::initialize(FontManager* fonts, ThemeManager* theme, ImageAssets* icons) {
    fonts_ = fonts;
    theme_ = theme;
    icons_ = icons;
}

float QuickJumpPopup::rowHeight() const {
    return fonts_ != nullptr ? std::max(22.0f, fonts_->uiLineHeight() + 6.0f) : 22.0f;
}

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
    hoverPill_ = -1;
    draggingThumb_ = false;
    visible_ = true;
    reflow();
    refilter();
}

void QuickJumpPopup::hide() {
    visible_ = false;
    items_.clear();
    filtered_.clear();
    filter_.clear();
    draggingThumb_ = false;
}

void QuickJumpPopup::reflow() {
    visibleRows_ = std::max(1, std::min(static_cast<int>(kMaxVisibleRows),
                                       static_cast<int>(items_.size())));
    const float height = modeRowHeight() + filterHeight() +
                         static_cast<float>(visibleRows_) * rowHeight() + footerHeight();
    const float width = std::min(kPopupWidth, std::max(220.0f, windowBounds_.width() - 24.0f));
    float left = anchor_.x;
    float top = anchor_.y + 2.0f;
    if (left + width > windowBounds_.right - 8.0f) left = windowBounds_.right - width - 8.0f;
    if (left < windowBounds_.left + 8.0f) left = windowBounds_.left + 8.0f;
    // Flip above the anchor when there is not enough space below.
    const float spaceBelow = windowBounds_.bottom - (anchor_.y + 6.0f);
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

RectF QuickJumpPopup::modePillRect(int index) const {
    float x = bounds_.left + 8.0f;
    const float top = bounds_.top + 3.0f;
    const float height = modeRowHeight() - 6.0f;
    for (int i = 0; i < index; ++i) {
        x += fonts_->measureWidth(std::string_view(ModeLabel(static_cast<Mode>(i))),
                                  fonts_->uiSmall()) +
             18.0f + 3.0f;
    }
    const float width = fonts_->measureWidth(
                            std::string_view(ModeLabel(static_cast<Mode>(index))),
                            fonts_->uiSmall()) +
                        18.0f;
    return RectF::FromXYWH(x, top, width, height);
}

RectF QuickJumpPopup::scrollbarTrackRect() const {
    const float top = bounds_.top + modeRowHeight() + filterHeight() + 2.0f;
    const float bottom = bounds_.bottom - footerHeight() - 2.0f;
    return RectF::FromXYWH(bounds_.right - kScrollbarWidth - 3.0f, top, kScrollbarWidth,
                           std::max(10.0f, bottom - top));
}

std::vector<std::pair<bool, std::string>> QuickJumpPopup::highlightRuns(
    const std::string& label, const std::string& filter) {
    std::vector<std::pair<bool, std::string>> runs;
    if (label.empty()) return runs;
    if (filter.empty()) {
        runs.emplace_back(false, label);
        return runs;
    }
    std::size_t fi = 0;
    bool currentHighlight = false;
    std::string current;
    for (const char raw : label) {
        bool highlight = false;
        if (fi < filter.size() &&
            std::tolower(static_cast<unsigned char>(raw)) ==
                std::tolower(static_cast<unsigned char>(filter[fi]))) {
            highlight = true;
            ++fi;
        }
        if (current.empty()) {
            currentHighlight = highlight;
            current.push_back(raw);
        } else if (highlight == currentHighlight) {
            current.push_back(raw);
        } else {
            runs.emplace_back(currentHighlight, current);
            current.assign(1, raw);
            currentHighlight = highlight;
        }
    }
    if (!current.empty()) runs.emplace_back(currentHighlight, current);
    return runs;
}

void QuickJumpPopup::drawSymbolBadge(D2DContext& context, const RectF& box,
                                     const PopupItem& item) {
    const Theme& theme = theme_->theme();
    IconId icon = IconId::Symbol;
    if (item.kind == "class") {
        icon = IconId::Class;
    } else if (item.kind == "struct") {
        icon = IconId::Struct;
    } else if (item.kind == "function" || item.kind == "method" || item.kind == "constructor") {
        icon = IconId::Function;
    } else if (item.kind == "variable" || item.kind == "field" || item.kind == "property" ||
               item.kind == "parameter" || item.kind == "constant") {
        icon = IconId::Variable;
    } else if (item.kind == "namespace" || item.kind == "module") {
        icon = IconId::Namespace;
    } else if (item.kind == "keyword") {
        icon = IconId::Keyword;
    } else if (item.kind == "snippet") {
        icon = IconId::Snippet;
    } else if (item.kind == "macro") {
        icon = IconId::Macro;
    } else if (item.kind == "enum") {
        icon = IconId::Struct;
    }
    icons_->draw(context, icon, box, ImageAssets::symbolKindColor(item.kind, theme.dark));
}

void QuickJumpPopup::drawFooter(D2DContext& context) {
    const Theme& theme = theme_->theme();
    const RectF footer = RectF::FromXYWH(bounds_.left, bounds_.bottom - footerHeight(),
                                         bounds_.width(), footerHeight());
    context.drawLine({footer.left, footer.top + 0.5f}, {footer.right, footer.top + 0.5f},
                     theme.popupBorder, 1.0f);
    char count[64]{};
    std::snprintf(count, sizeof(count), "%d 项", static_cast<int>(filtered_.size()));
    context.drawText(std::string_view(count), fonts_->uiSmall(),
                     RectF::FromXYWH(footer.left + 10.0f, footer.top, 80.0f, footer.height()),
                     theme.popupMutedForeground, DWRITE_TEXT_ALIGNMENT_LEADING,
                     DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true);
    context.drawText("\xE2\x86\x91\xE2\x86\x93 \xE9\x80\x89\xE6\x8B\xA9    Enter \xE7\xA1\xAE\xE8\xAE\xA4"
                     "    Esc \xE5\x8F\x96\xE6\xB6\x88",
                     fonts_->uiSmall(),
                     RectF::FromXYWH(footer.left + 90.0f, footer.top,
                                     std::max(20.0f, footer.width() - 100.0f), footer.height()),
                     theme.popupMutedForeground, DWRITE_TEXT_ALIGNMENT_TRAILING,
                     DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true);
}

void QuickJumpPopup::paint(D2DContext& context) {
    if (!visible_ || bounds_.empty() || fonts_ == nullptr) return;
    const Theme& theme = theme_->theme();
    context.fillRoundedRect(bounds_.offset(2.0f, 3.0f), 8.0f, theme.popupShadow);
    context.fillRoundedRect(bounds_, 8.0f, theme.popupBackground);
    context.strokeRoundedRect(bounds_, 8.0f, theme.popupBorder, 1.0f);
    context.pushClip(bounds_);

    // ---- mode pill strip --------------------------------------------------
    for (int i = 0; i < 4; ++i) {
        const RectF pill = modePillRect(i);
        const bool active = static_cast<int>(mode_) == i;
        if (active) {
            context.fillRoundedRect(pill, pill.height() * 0.5f, theme.accent);
        } else if (hoverPill_ == i) {
            context.fillRoundedRect(pill, pill.height() * 0.5f, theme.popupSelectionBackground);
        } else {
            context.fillRoundedRect(pill, pill.height() * 0.5f, WithAlpha(theme.popupMutedForeground, 0.10f));
        }
        context.drawText(std::string_view(ModeLabel(static_cast<Mode>(i))), fonts_->uiSmall(), pill,
                         active ? theme.accentForeground : theme.popupMutedForeground,
                         DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false,
                         true);
    }

    // ---- filter field with magnifier -------------------------------------
    const RectF filterRect{bounds_.left + 8.0f, bounds_.top + modeRowHeight(), bounds_.right - 10.0f,
                           bounds_.top + modeRowHeight() + filterHeight() - 2.0f};
    context.fillRoundedRect(filterRect, 5.0f, theme.controlBackground);
    context.strokeRoundedRect(filterRect, 5.0f, WithAlpha(theme.accent, 0.55f), 1.0f);
    icons_->draw(context, IconId::Search,
                 RectF::FromXYWH(filterRect.left + 8.0f, filterRect.center().y - 6.0f, 12.0f,
                                 12.0f),
                 theme.popupMutedForeground);
    const std::string display = filter_.empty() ? "输入以过滤…" : filter_;
    const float textLeft = filterRect.left + 26.0f;
    context.drawText(display, fonts_->uiSmall(),
                     RectF::FromXYWH(textLeft, filterRect.top,
                                     std::max(10.0f, filterRect.width() - 32.0f),
                                     filterRect.height()),
                     filter_.empty() ? theme.popupMutedForeground : theme.popupForeground,
                     DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false,
                     true);
    if (!filter_.empty()) {
        const float width = fonts_->measureWidth(filter_, fonts_->uiSmall());
        const float caretX = std::min(filterRect.right - 6.0f, textLeft + width);
        context.drawLine({caretX, filterRect.top + 7.0f}, {caretX, filterRect.bottom - 7.0f},
                         theme.accent, 1.2f);
    }

    // ---- item list ---------------------------------------------------------
    const float rowH = rowHeight();
    const float listTop = bounds_.top + modeRowHeight() + filterHeight() - 2.0f;
    const float listBottom = bounds_.bottom - footerHeight();
    if (filtered_.empty()) {
        context.drawText("没有匹配项", fonts_->uiSmall(),
                         RectF::FromXYWH(bounds_.left, listTop, bounds_.width(), rowH * 2.0f),
                         theme.popupMutedForeground, DWRITE_TEXT_ALIGNMENT_CENTER,
                         DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true);
    }
    context.pushClip(RectF{bounds_.left + 1.0f, listTop, bounds_.right - 1.0f, listBottom});
    for (int i = 0; i < visibleRows_; ++i) {
        const int index = scroll_ + i;
        if (index >= static_cast<int>(filtered_.size())) break;
        const PopupItem& item = items_[filtered_[static_cast<std::size_t>(index)]];
        const float rowTop = listTop + static_cast<float>(i) * rowH;
        const RectF rowRect{bounds_.left + 2.0f, rowTop, bounds_.right - 2.0f, rowTop + rowH};
        if (index == selected_ || index == hoverRow_) {
            context.fillRoundedRect(rowRect.inset(1.0f, 1.0f), 4.0f,
                                    theme.popupSelectionBackground);
        }
        const float iconLeft = rowRect.left + 8.0f;
        const RectF badge = RectF::FromXYWH(iconLeft, rowTop + rowH * 0.5f - 7.0f, 14.0f, 14.0f);
        if (item.isDirectory) {
            icons_->draw(context, IconId::Folder, badge, theme.popupMutedForeground);
        } else if (item.kind.empty()) {
            icons_->draw(context, IconId::File, badge, theme.popupMutedForeground);
        } else {
            drawSymbolBadge(context, badge, item);
        }
        const float rowTextLeft = iconLeft + 20.0f;
        const float detailWidth = item.detail.empty()
                                      ? 0.0f
                                      : fonts_->measureWidth(item.detail, fonts_->uiSmall()) + 16.0f;
        const float labelWidth = std::max(10.0f, rowRect.right - rowTextLeft - detailWidth - 8.0f);
        const RectF labelRect = RectF::FromXYWH(rowTextLeft, rowTop, labelWidth, rowH);
        context.pushClip(labelRect);
        float x = rowTextLeft;
        const D2D1_COLOR_F baseColor = index == selected_ ? theme.popupSelectionForeground
                                                          : theme.popupForeground;
        for (const auto& [highlighted, text] : highlightRuns(item.label, filter_)) {
            const float width = fonts_->measureWidth(text, fonts_->uiSmall());
            if (highlighted) {
                context.fillRect(RectF::FromXYWH(x - 0.5f, rowTop + 3.0f, width + 1.0f,
                                                 rowH - 6.0f),
                                 WithAlpha(theme.accent, 0.26f));
                context.drawText(text, fonts_->uiSmall(), RectF::FromXYWH(x, rowTop, width + 2.0f, rowH),
                                 theme.accent, DWRITE_TEXT_ALIGNMENT_LEADING,
                                 DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true);
            } else {
                context.drawText(text, fonts_->uiSmall(), RectF::FromXYWH(x, rowTop, width + 2.0f, rowH),
                                 baseColor, DWRITE_TEXT_ALIGNMENT_LEADING,
                                 DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true);
            }
            x += width;
            if (x > labelRect.right) break;
        }
        context.popClip();
        if (!item.detail.empty()) {
            context.drawText(item.detail, fonts_->uiSmall(),
                             RectF::FromXYWH(rowRect.right - detailWidth, rowTop, detailWidth - 10.0f,
                                             rowH),
                             theme.popupMutedForeground, DWRITE_TEXT_ALIGNMENT_TRAILING,
                             DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true);
        }
    }
    context.popClip();

    // ---- thin scrollbar ----------------------------------------------------
    if (static_cast<int>(filtered_.size()) > visibleRows_) {
        const RectF track = scrollbarTrackRect();
        const float total = static_cast<float>(filtered_.size());
        const float visible = static_cast<float>(visibleRows_);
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
        default:
            return false;
    }
    if (selected_ < scroll_) scroll_ = selected_;
    if (selected_ >= scroll_ + visibleRows_) scroll_ = selected_ - visibleRows_ + 1;
    return true;
}

bool QuickJumpPopup::handleChar(wchar_t character) {
    if (!visible_) return false;
    if (character == 0x08) {
        if (!filter_.empty()) {
            filter_.pop_back();
            refilter();
        }
        return true;
    }
    if (character < 0x20) return false;
    std::string utf8;
    AppendUtf8(utf8, static_cast<char32_t>(character));
    filter_ += utf8;
    selected_ = 0;
    scroll_ = 0;
    refilter();
    return true;
}

bool QuickJumpPopup::handleMouseDown(PointF point) {
    if (!visible_ || !bounds_.contains(point)) return false;
    for (int i = 0; i < 4; ++i) {
        if (modePillRect(i).contains(point)) {
            const Mode requested = static_cast<Mode>(i);
            if (requested != mode_) {
                hide();
                if (delegate_.onModeRequested) delegate_.onModeRequested(requested);
            }
            return true;
        }
    }
    const float listTop = bounds_.top + modeRowHeight() + filterHeight() - 2.0f;
    const float rowH = rowHeight();
    if (point.y >= listTop && point.y < bounds_.bottom - footerHeight()) {
        const int row = static_cast<int>((point.y - listTop) / rowH);
        const int index = scroll_ + row;
        if (index >= 0 && index < static_cast<int>(filtered_.size())) {
            selected_ = index;
            acceptSelected();
            return true;
        }
    }
    return true;
}

bool QuickJumpPopup::handleMouseMove(PointF point) {
    if (!visible_) return false;
    int previousPill = hoverPill_;
    int previousRow = hoverRow_;
    hoverPill_ = -1;
    hoverRow_ = -1;
    if (bounds_.contains(point)) {
        for (int i = 0; i < 4; ++i) {
            if (modePillRect(i).contains(point)) {
                hoverPill_ = i;
                break;
            }
        }
        if (hoverPill_ < 0) {
            const float listTop = bounds_.top + modeRowHeight() + filterHeight() - 2.0f;
            if (point.y >= listTop && point.y < bounds_.bottom - footerHeight()) {
                const int row = static_cast<int>((point.y - listTop) / rowHeight());
                const int index = scroll_ + row;
                if (index >= 0 && index < static_cast<int>(filtered_.size())) hoverRow_ = index;
            }
        }
    }
    return hoverPill_ != previousPill || hoverRow_ != previousRow;
}

bool QuickJumpPopup::handleMouseWheel(PointF point, float delta) {
    if (!visible_ || !bounds_.contains(point)) return false;
    const int maxScroll = std::max(0, static_cast<int>(filtered_.size()) - visibleRows_);
    scroll_ = std::clamp(scroll_ - static_cast<int>(delta * 3.0f), 0, maxScroll);
    return true;
}

}  // namespace npide::ui
