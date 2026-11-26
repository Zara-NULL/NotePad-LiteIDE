// SPDX-License-Identifier: MIT
// Quick jump popup implementation (v1.1.0 GUI-DLG-03).
#include "ui/QuickJumpPopup.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>

#include "core/Encoding.hpp"
#include "core/PathUtil.hpp"
#include "core/StringUtil.hpp"
#include "ui/D2DContext.hpp"
#include "ui/FontManager.hpp"
#include "ui/ImageAssets.hpp"
#include "ui/ThemeManager.hpp"

namespace npide::ui {
namespace {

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

// v1.4.1 (BR-92): keeps at most `maxCodePoints` scalars and folds the middle
// with U+2026, always cutting on UTF-8 code point boundaries so CJK path parts
// never become mojibake.
std::string MiddleEllipsisUtf8(const std::string& text, std::size_t maxCodePoints) {
    if (npide::Utf8CodePointCount(text) <= maxCodePoints) return text;
    const std::size_t headCount = maxCodePoints / 2;
    const std::size_t tailCount = maxCodePoints - headCount - 1;
    std::size_t headEnd = 0;
    for (std::size_t i = 0; i < headCount && headEnd < text.size(); ++i) {
        headEnd = npide::Utf8NextCodePoint(text, headEnd);
    }
    std::size_t tailBegin = text.size();
    for (std::size_t i = 0; i < tailCount && tailBegin > 0; ++i) {
        tailBegin = npide::Utf8PrevCodePoint(text, tailBegin);
    }
    return text.substr(0, headEnd) + "\xE2\x80\xA6" + text.substr(tailBegin);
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
    pendingHighSurrogate_ = 0;
    draggingThumb_ = false;
    visible_ = true;
    // refilter() ends with reflow(), and reflow() sizes the popup from
    // filtered_ (UI-R10-02): filtering first avoids a wrong initial height.
    refilter();
}

void QuickJumpPopup::hide() {
    visible_ = false;
    items_.clear();
    filtered_.clear();
    filter_.clear();
    pendingHighSurrogate_ = 0;
    draggingThumb_ = false;
}

void QuickJumpPopup::reflow() {
    // UI-R10-02: the popup grows/shrinks with the *filtered* candidate count.
    const std::size_t visible = std::min<std::size_t>(
        static_cast<std::size_t>(kMaxVisibleRows), std::max<std::size_t>(1, filtered_.size()));
    visibleRows_ = static_cast<int>(visible);
    const float height = modeRowHeight() + filterHeight() +
                         static_cast<float>(visibleRows_) * rowHeight() + footerHeight();
    // UI-R10-02 / BR-92: adapt the popup width to the window on wide displays,
    // but never exceed the work area on a narrow one.
    const float targetWidth =
        std::clamp(windowBounds_.width() * kPopupWidthRatio, kPopupMinWidth, kPopupMaxWidth);
    const float width = std::min(targetWidth, std::max(220.0f, windowBounds_.width() - 24.0f));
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

QuickJumpPopup::RowColumns QuickJumpPopup::ComputeRowColumns(float rowTextLeft,
                                                             float textRightLimit,
                                                             float measuredDetailWidth) {
    RowColumns columns;
    const float available = std::max(0.0f, textRightLimit - rowTextLeft);
    if (available <= 0.0f || measuredDetailWidth <= 0.0f) {
        // Without a detail column the label owns the whole row.
        columns.labelWidth = available;
        columns.detailLeft = rowTextLeft + available;
        return columns;
    }
    // Left column keeps a floor so the file name stays readable...
    const float minLabelWidth = std::max(kMinLabelWidthFloor, available * kMinLabelWidthRatio);
    // ...so the right column may never consume more than the leftover budget.
    // Both terms are clamped at 0, which makes a negative X impossible.
    const float maxDetailWidth = std::max(0.0f, available - minLabelWidth - kColumnGap);
    columns.detailWidth = std::min(measuredDetailWidth, maxDetailWidth);
    const float gap = columns.detailWidth > 0.0f ? kColumnGap : 0.0f;
    columns.labelWidth = std::max(0.0f, available - columns.detailWidth - gap);
    columns.detailLeft = rowTextLeft + columns.labelWidth + gap;
    return columns;
}

std::string QuickJumpPopup::EraseLastCodePoint(const std::string& text) {
    if (text.empty()) return text;
    // Walk back a whole UTF-8 sequence (1-4 bytes); never split a CJK glyph.
    const std::size_t start = Utf8PrevCodePoint(text, text.size());
    std::string trimmed = text;
    trimmed.erase(start);
    return trimmed;
}

bool QuickJumpPopup::ItemMatchesFilter(const PopupItem& item, const std::string& filter) {
    if (filter.empty()) return true;
    return str::FuzzyMatch(item.label, filter, false) >= 0 ||
           str::FuzzyMatch(item.detail, filter, false) >= 0;
}

std::string QuickJumpPopup::CompactDetailPath(const std::string& fileUtf8,
                                              const std::string& workspaceRootUtf8,
                                              const std::string& container) {
    constexpr std::size_t kMaxDetailCodePoints = 48;
    std::string directory;
    if (!fileUtf8.empty() && !workspaceRootUtf8.empty() &&
        npide::path::IsUnder(fileUtf8, workspaceRootUtf8)) {
        const std::string root = npide::path::Normalize(workspaceRootUtf8);
        const std::string file = npide::path::Normalize(fileUtf8);
        if (file.size() > root.size()) {
            std::string relative = file.substr(root.size());
            while (!relative.empty() &&
                   (relative.front() == '\\' || relative.front() == '/')) {
                relative.erase(relative.begin());
            }
            directory = npide::path::Parent(relative);
            if (directory == ".") directory.clear();
        }
        if (directory.empty()) directory = npide::path::FileName(root);
    }
    // Outside the workspace (or unknown root): fall back to the absolute dir.
    if (directory.empty()) directory = npide::path::Parent(fileUtf8);
    std::string detail = MiddleEllipsisUtf8(directory, kMaxDetailCodePoints);
    if (!container.empty()) {
        detail = detail.empty() ? container : container + " \xC2\xB7 " + detail;
    }
    return detail;
}

void QuickJumpPopup::refilter() {
    filtered_.clear();
    for (std::size_t i = 0; i < items_.size(); ++i) {
        if (ItemMatchesFilter(items_[i], filter_)) filtered_.push_back(i);
    }
    if (filtered_.empty()) {
        selected_ = 0;
    } else if (selected_ >= static_cast<int>(filtered_.size())) {
        selected_ = static_cast<int>(filtered_.size()) - 1;
    }
    // reflow() refreshes visibleRows_ from filtered_; only then clamp scroll_ so
    // it can never point past the new list (no negative / out-of-range index).
    reflow();
    scroll_ = std::clamp(scroll_, 0,
                         std::max(0, static_cast<int>(filtered_.size()) - visibleRows_));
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

RectF QuickJumpPopup::filterCaretRect() const {
    // Mirrors paint()'s filter field geometry: text starts 22 DIP inside the
    // field (magnifier + padding), the caret x follows the measured filter text.
    if (bounds_.empty()) return RectF{};
    const float fieldTop = bounds_.top + modeRowHeight();
    const float fieldLeft = bounds_.left + 8.0f;
    const float fieldHeight = filterHeight() - 2.0f;
    const float textLeft = fieldLeft + 22.0f;
    const float textWidth =
        fonts_ != nullptr && !filter_.empty() ? fonts_->measureWidth(filter_, fonts_->uiSmall()) : 0.0f;
    const float caretX =
        std::min(textLeft + textWidth, bounds_.right - 12.0f);
    return RectF::FromXYWH(caretX, fieldTop + fieldHeight * 0.5f - 8.0f, 2.0f, 16.0f);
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
        // The popup now shrinks to one row when nothing matches (UI-R10-02), so
        // keep the placeholder inside that single row instead of a 2-row box.
        context.drawText("没有匹配项", fonts_->uiSmall(),
                         RectF::FromXYWH(bounds_.left, listTop, bounds_.width(), rowH),
                         theme.popupMutedForeground, DWRITE_TEXT_ALIGNMENT_CENTER,
                         DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true);
    }
    context.pushClip(RectF{bounds_.left + 1.0f, listTop, bounds_.right - 1.0f, listBottom});
    // UI-R10-02: when the list scrolls, keep an 8 DIP safety gutter on the right
    // so long detail paths never run under the thumb / outside the frame.
    const bool scrollbarVisible = static_cast<int>(filtered_.size()) > visibleRows_;
    for (int i = 0; i < visibleRows_; ++i) {
        const int index = scroll_ + i;
        if (index < 0 || index >= static_cast<int>(filtered_.size())) break;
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
        // UI-R10-02: budget both columns before drawing. The detail width is
        // clamped by the leftover after the 42% label floor, so the old
        // `rowRect.right - detailWidth` (negative X) path is gone for good.
        const float measuredDetailWidth =
            item.detail.empty() ? 0.0f : fonts_->measureWidth(item.detail, fonts_->uiSmall());
        const RowColumns columns = ComputeRowColumns(
            rowTextLeft, rowRect.right - kScrollbarReserve, measuredDetailWidth);
        const RectF labelRect = RectF::FromXYWH(rowTextLeft, rowTop, columns.labelWidth, rowH);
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
        if (!item.detail.empty() && columns.detailWidth > 0.5f) {
            const RectF detailRect =
                RectF::FromXYWH(columns.detailLeft, rowTop, columns.detailWidth, rowH);
            // Strict clipping + trailing ellipsis: the detail text can never
            // bleed leftwards over the badge/label or outside the popup.
            context.pushClip(detailRect);
            context.drawTextEllipsis(item.detail, fonts_->uiSmall(), detailRect,
                                     theme.popupMutedForeground, DWRITE_TEXT_ALIGNMENT_LEADING,
                                     DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            context.popClip();
        }
    }
    context.popClip();

    // ---- thin scrollbar ----------------------------------------------------
    if (scrollbarVisible) {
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
            selected_ = std::min(std::max(0, static_cast<int>(filtered_.size()) - 1),
                                 selected_ + page);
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
    // Keep the highlighted row visible (also guards against a stale scroll_ when
    // the filtered list shrank below the viewport).
    if (selected_ < scroll_) scroll_ = selected_;
    if (selected_ >= scroll_ + visibleRows_) scroll_ = selected_ - visibleRows_ + 1;
    scroll_ = std::max(0, std::min(scroll_, std::max(0, static_cast<int>(filtered_.size()) -
                                                            visibleRows_)));
    return true;
}

bool QuickJumpPopup::handleChar(wchar_t character) {
    if (!visible_) return false;
    if (character == 0x08) {
        pendingHighSurrogate_ = 0;
        if (!filter_.empty()) {
            // UI-R10-02: drop one whole code point (UTF-8), not one byte.
            filter_ = EraseLastCodePoint(filter_);
            refilter();
        }
        return true;
    }
    // T3.1 / UI-R11-01 / BR-100: a wchar_t is one UTF-16 unit. Previously a
    // surrogate pair was encoded unit-by-unit, so an emoji / CJK Extension-B
    // glyph became two invalid UTF-8 sequences (U+D83D/U+DE00 as 3-byte
    // "surrogate" bytes) and the filter never matched a real candidate.
    const std::uint32_t unit = static_cast<std::uint32_t>(character);
    char32_t code = static_cast<char32_t>(character);
    if (unit >= 0xD800u && unit <= 0xDBFFu) {
        pendingHighSurrogate_ = character;
        return true;  // wait for the low half
    }
    if (unit >= 0xDC00u && unit <= 0xDFFFu) {
        if (pendingHighSurrogate_ == 0) return true;  // stray low half: drop it
        const std::uint32_t high = static_cast<std::uint32_t>(pendingHighSurrogate_);
        pendingHighSurrogate_ = 0;
        code = static_cast<char32_t>(0x10000u + ((high - 0xD800u) << 10) + (unit - 0xDC00u));
    } else {
        pendingHighSurrogate_ = 0;  // a BMP scalar abandons an unfinished pair
    }
    if (code < 0x20 || code == 0x7F) return false;
    std::string utf8;
    AppendUtf8(utf8, code);
    filter_ += utf8;
    selected_ = 0;
    scroll_ = 0;
    refilter();
    return true;
}

bool QuickJumpPopup::handleImeText(std::wstring_view text) {
    if (!visible_ || text.empty()) return false;
    bool handled = false;
    for (const wchar_t unit : text) {
        // handleChar() buffers a high surrogate and combines it with the next
        // low surrogate, so a composed emoji / CJK Ext-B glyph is committed as
        // one valid UTF-8 scalar.
        handled = handleChar(unit) || handled;
    }
    return handled;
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
