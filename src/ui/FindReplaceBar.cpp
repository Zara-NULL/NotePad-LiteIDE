// SPDX-License-Identifier: MIT
// Inline find / replace bar implementation.
#include "ui/FindReplaceBar.hpp"

#include <algorithm>
#include <cctype>

#include "core/Encoding.hpp"
#include "core/StringUtil.hpp"
#include "ui/D2DContext.hpp"
#include "ui/FontManager.hpp"
#include "ui/ImageAssets.hpp"
#include "ui/ThemeManager.hpp"

namespace npide::ui {
namespace {

constexpr float kBarWidth = 470.0f;
constexpr float kRowHeight = 32.0f;
constexpr float kPadding = 8.0f;
constexpr float kButtonSize = 24.0f;

}  // namespace

void FindReplaceBar::initialize(FontManager* fonts, ThemeManager* theme, ImageAssets* icons) {
    fonts_ = fonts;
    theme_ = theme;
    icons_ = icons;
}

float FindReplaceBar::rowHeight() const { return kRowHeight; }

float FindReplaceBar::preferredHeight() const {
    return replaceMode_ ? kRowHeight * 2.0f + 8.0f : kRowHeight + 8.0f;
}

RectF FindReplaceBar::preferredBounds(const RectF& editorBounds) const {
    const float width = std::min(kBarWidth, std::max(260.0f, editorBounds.width() - 24.0f));
    const float height = preferredHeight();
    const float left = editorBounds.right - width - 18.0f;
    const float top = editorBounds.top + 8.0f;
    return RectF::FromXYWH(left, top, width, height);
}

void FindReplaceBar::show(bool replaceMode) {
    visible_ = true;
    replaceMode_ = replaceMode;
    field_ = FieldPattern;
    selectPattern_ = true;
    if (replaceMode_) selectReplacement_ = false;
}

void FindReplaceBar::hide() {
    visible_ = false;
    selectPattern_ = false;
    selectReplacement_ = false;
}

void FindReplaceBar::setPattern(std::string pattern) {
    pattern_ = std::move(pattern);
    caretPattern_ = pattern_.size();
    selectPattern_ = true;
    notifyPattern();
}

void FindReplaceBar::notifyPattern() {
    if (delegate_.onPatternChanged) delegate_.onPatternChanged(pattern_, options_);
}

void FindReplaceBar::selectAllInFocusedField() {
    if (field_ == FieldPattern) {
        selectPattern_ = true;
    } else {
        selectReplacement_ = true;
    }
}

std::string* FindReplaceBar::activeText() {
    return field_ == FieldPattern ? &pattern_ : &replacement_;
}

std::size_t* FindReplaceBar::activeCaret() {
    return field_ == FieldPattern ? &caretPattern_ : &caretReplacement_;
}

void FindReplaceBar::paint(D2DContext& context) {
    if (!visible_ || bounds_.empty() || fonts_ == nullptr) return;
    const Theme& theme = theme_->theme();
    regions_.clear();
    context.fillRoundedRect(bounds_.offset(1.0f, 2.0f), 6.0f, theme.popupShadow);
    context.fillRoundedRect(bounds_, 6.0f, theme.popupBackground);
    context.strokeRoundedRect(bounds_, 6.0f, theme.popupBorder, 1.0f);
    context.pushClip(bounds_);

    const float rowH = rowHeight();
    const float rowTop = bounds_.top + 4.0f;
    // ---- pattern field ---------------------------------------------------
    const float fieldWidth = bounds_.width() - 244.0f;
    const RectF patternField{bounds_.left + kPadding, rowTop, bounds_.left + kPadding + fieldWidth,
                             rowTop + rowH - 4.0f};
    const bool patternFocused = field_ == FieldPattern;
    context.fillRoundedRect(patternField, 4.0f,
                            patternFocused ? theme.controlBackground : theme.popupBackground);
    if (patternFocused) context.strokeRoundedRect(patternField, 4.0f, theme.accent, 1.0f);
    context.drawText("查找", fonts_->uiSmall(),
                     RectF::FromXYWH(patternField.left + 6.0f, patternField.top, 34.0f,
                                     patternField.height()),
                     theme.popupMutedForeground, DWRITE_TEXT_ALIGNMENT_LEADING,
                     DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true);
    const float patternTextLeft = patternField.left + 42.0f;
    if (pattern_.empty()) {
        context.drawText("输入内容", fonts_->uiSmall(),
                         RectF::FromXYWH(patternTextLeft, patternField.top,
                                         patternField.width() - 48.0f, patternField.height()),
                         theme.popupMutedForeground, DWRITE_TEXT_ALIGNMENT_LEADING,
                         DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true);
    }
    context.drawText(pattern_, fonts_->uiSmall(),
                     RectF::FromXYWH(patternTextLeft, patternField.top,
                                     std::max(10.0f, patternField.width() - 48.0f),
                                     patternField.height()),
                     theme.popupForeground, DWRITE_TEXT_ALIGNMENT_LEADING,
                     DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true);
    if (selectPattern_ && !pattern_.empty()) {
        context.fillRect(RectF::FromXYWH(patternTextLeft, patternField.top + 4.0f,
                                         fonts_->measureWidth(pattern_, fonts_->uiSmall()),
                                         patternField.height() - 8.0f),
                         WithAlpha(theme.accent, 0.22f));
    } else if (patternFocused) {
        const std::wstring prefix = Utf8ToWide(
            std::string_view(pattern_).substr(0, std::min(caretPattern_, pattern_.size())));
        const float caretX = patternTextLeft + fonts_->measureWidth(prefix, fonts_->uiSmall());
        context.drawLine({caretX, patternField.top + 6.0f}, {caretX, patternField.bottom - 6.0f},
                         theme.accent, 1.25f);
    }
    regions_.push_back(HitRegion{patternField, RegionPatternField, 0});

    // ---- toggles ----------------------------------------------------------
    float buttonX = patternField.right + 8.0f;
    const auto toggle = [&](int region, const char* label, bool on) {
        const RectF rect = RectF::FromXYWH(buttonX, patternField.top + 2.0f, kButtonSize,
                                           kButtonSize);
        const bool hover = hoverRegion_ == region;
        if (on) {
            context.fillRoundedRect(rect, 4.0f, theme.accent);
        } else if (hover) {
            context.fillRoundedRect(rect, 4.0f, theme.popupSelectionBackground);
        }
        context.drawText(std::string_view(label), fonts_->mono(fonts_->editorFontSizeDip() * 0.72f),
                         rect, on ? theme.accentForeground : theme.popupForeground,
                         DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false,
                         true);
        regions_.push_back(HitRegion{rect, region, 0});
        buttonX += kButtonSize + 2.0f;
    };
    toggle(RegionCase, "Aa", options_.caseSensitive);
    toggle(RegionWholeWord, "W", options_.wholeWord);
    toggle(RegionRegex, ".*", options_.regex);
    buttonX += 6.0f;
    if (!status_.empty()) {
        context.drawText(status_, fonts_->uiSmall(),
                         RectF::FromXYWH(buttonX, patternField.top, 58.0f, patternField.height()),
                         theme.popupMutedForeground, DWRITE_TEXT_ALIGNMENT_LEADING,
                         DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true);
    }
    buttonX += 56.0f;
    const RectF previous = RectF::FromXYWH(buttonX, patternField.top + 2.0f, kButtonSize,
                                           kButtonSize);
    const RectF next = previous.offset(kButtonSize + 2.0f, 0.0f);
    for (const auto& [rect, region, icon] :
         {std::tuple<RectF, int, IconId>{previous, RegionPrevious, IconId::ChevronDown},
          std::tuple<RectF, int, IconId>{next, RegionNext, IconId::ChevronDown}}) {
        if (hoverRegion_ == region) context.fillRoundedRect(rect, 4.0f, theme.popupSelectionBackground);
        if (region == RegionPrevious) {
            context.fillRect(RectF::FromXYWH(rect.left, rect.top, rect.width(), rect.height()),
                             theme.popupBackground);
            icons_->draw(context, IconId::ChevronDown, rect.inset(5.0f), theme.popupForeground);
            // Rotated chevron is approximated by a small caret drawn with lines.
            context.drawLine({rect.center().x - 5.0f, rect.center().y - 2.0f},
                             {rect.center().x, rect.center().y - 6.0f}, theme.popupForeground, 1.5f);
            context.drawLine({rect.center().x + 5.0f, rect.center().y - 2.0f},
                             {rect.center().x, rect.center().y - 6.0f}, theme.popupForeground, 1.5f);
        } else {
            icons_->draw(context, icon, rect.inset(5.0f), theme.popupForeground);
        }
        regions_.push_back(HitRegion{rect, region, 0});
    }
    const RectF close = RectF::FromXYWH(bounds_.right - kButtonSize - 8.0f, patternField.top + 2.0f,
                                        kButtonSize, kButtonSize);
    if (hoverRegion_ == RegionClose) context.fillRoundedRect(close, 4.0f, theme.popupSelectionBackground);
    icons_->draw(context, IconId::Close, close.inset(5.0f), theme.popupForeground);
    regions_.push_back(HitRegion{close, RegionClose, 0});

    // ---- replacement row ---------------------------------------------------
    if (replaceMode_) {
        const float secondTop = rowTop + rowH;
        const RectF replaceField{bounds_.left + kPadding, secondTop,
                                 bounds_.left + kPadding + fieldWidth, secondTop + rowH - 4.0f};
        const bool replaceFocused = field_ == FieldReplacement;
        context.fillRoundedRect(replaceField, 4.0f,
                                replaceFocused ? theme.controlBackground : theme.popupBackground);
        if (replaceFocused) context.strokeRoundedRect(replaceField, 4.0f, theme.accent, 1.0f);
        context.drawText("替换", fonts_->uiSmall(),
                         RectF::FromXYWH(replaceField.left + 6.0f, replaceField.top, 34.0f,
                                         replaceField.height()),
                         theme.popupMutedForeground, DWRITE_TEXT_ALIGNMENT_LEADING,
                         DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true);
        const float replaceTextLeft = replaceField.left + 42.0f;
        if (replacement_.empty()) {
            context.drawText("替换为", fonts_->uiSmall(),
                             RectF::FromXYWH(replaceTextLeft, replaceField.top,
                                             replaceField.width() - 48.0f, replaceField.height()),
                             theme.popupMutedForeground, DWRITE_TEXT_ALIGNMENT_LEADING,
                             DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true);
        }
        context.drawText(replacement_, fonts_->uiSmall(),
                         RectF::FromXYWH(replaceTextLeft, replaceField.top,
                                         std::max(10.0f, replaceField.width() - 48.0f),
                                         replaceField.height()),
                         theme.popupForeground, DWRITE_TEXT_ALIGNMENT_LEADING,
                         DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true);
        if (replaceFocused) {
            const std::wstring prefix =
                Utf8ToWide(std::string_view(replacement_)
                               .substr(0, std::min(caretReplacement_, replacement_.size())));
            const float caretX =
                replaceTextLeft + fonts_->measureWidth(prefix, fonts_->uiSmall());
            context.drawLine({caretX, replaceField.top + 6.0f},
                             {caretX, replaceField.bottom - 6.0f}, theme.accent, 1.25f);
        }
        regions_.push_back(HitRegion{replaceField, RegionReplacementField, 0});
        const RectF replaceOne = RectF::FromXYWH(replaceField.right + 8.0f,
                                                 replaceField.top + 2.0f, 64.0f, kButtonSize);
        const RectF replaceAll = replaceOne.offset(68.0f, 0.0f);
        for (const auto& [rect, region, label] :
             {std::tuple<RectF, int, const char*>{replaceOne, RegionReplaceOne, "替换"},
              std::tuple<RectF, int, const char*>{replaceAll, RegionReplaceAll, "全部"}}) {
            if (hoverRegion_ == region) {
                context.fillRoundedRect(rect, 4.0f, theme.popupSelectionBackground);
            }
            context.drawText(std::string_view(label), fonts_->uiSmall(), rect,
                             theme.popupForeground, DWRITE_TEXT_ALIGNMENT_CENTER,
                             DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true);
            regions_.push_back(HitRegion{rect, region, 0});
        }
    }
    context.popClip();
}

bool FindReplaceBar::handleKeyDown(WPARAM wParam) {
    if (!visible_) return false;
    const bool shift = (::GetKeyState(VK_SHIFT) & 0x8000) != 0;
    std::string* text = activeText();
    std::size_t* caret = activeCaret();
    switch (wParam) {
        case VK_ESCAPE:
            hide();
            if (delegate_.onClose) delegate_.onClose();
            return true;
        case VK_RETURN:
            if (replaceMode_ && field_ == FieldReplacement) {
                if (delegate_.onReplaceOne) delegate_.onReplaceOne(replacement_);
            } else if (delegate_.onFindNext) {
                delegate_.onFindNext(!shift);
            }
            return true;
        case VK_TAB:
            if (replaceMode_) {
                field_ = field_ == FieldPattern ? FieldReplacement : FieldPattern;
                if (field_ == FieldPattern) selectPattern_ = true;
                return true;
            }
            return false;
        case VK_BACK:
            if (selectPattern_ && field_ == FieldPattern) {
                pattern_.clear();
                caretPattern_ = 0;
                selectPattern_ = false;
                notifyPattern();
            } else if (selectReplacement_ && field_ == FieldReplacement) {
                replacement_.clear();
                caretReplacement_ = 0;
                selectReplacement_ = false;
            } else if (*caret > 0) {
                *text = text->substr(0, *caret - 1) + text->substr(*caret);
                --(*caret);
                if (field_ == FieldPattern) notifyPattern();
            }
            return true;
        case VK_DELETE:
            if (*caret < text->size()) {
                *text = text->substr(0, *caret) + text->substr(*caret + 1);
                if (field_ == FieldPattern) notifyPattern();
            }
            return true;
        case VK_LEFT:
            if (*caret > 0) --(*caret);
            selectPattern_ = false;
            selectReplacement_ = false;
            return true;
        case VK_RIGHT:
            if (*caret < text->size()) ++(*caret);
            selectPattern_ = false;
            selectReplacement_ = false;
            return true;
        case VK_HOME:
            *caret = 0;
            selectPattern_ = false;
            selectReplacement_ = false;
            return true;
        case VK_END:
            *caret = text->size();
            selectPattern_ = false;
            selectReplacement_ = false;
            return true;
        case 'A':
            if ((::GetKeyState(VK_CONTROL) & 0x8000) != 0) {
                selectAllInFocusedField();
                return true;
            }
            return false;
        default:
            return false;
    }
}

bool FindReplaceBar::handleChar(wchar_t character) {
    if (!visible_) return false;
    if (character < 0x20) return false;
    std::string* text = activeText();
    std::size_t* caret = activeCaret();
    if (character == '\t') return false;
    if (field_ == FieldPattern && selectPattern_) {
        pattern_.clear();
        caretPattern_ = 0;
        selectPattern_ = false;
        text = &pattern_;
        caret = &caretPattern_;
    }
    if (field_ == FieldReplacement && selectReplacement_) {
        replacement_.clear();
        caretReplacement_ = 0;
        selectReplacement_ = false;
        text = &replacement_;
        caret = &caretReplacement_;
    }
    std::string utf8;
    AppendUtf8(utf8, static_cast<char32_t>(character));
    *caret = std::min(*caret, text->size());
    *text = text->substr(0, *caret) + utf8 + text->substr(*caret);
    *caret += utf8.size();
    if (field_ == FieldPattern) notifyPattern();
    return true;
}

bool FindReplaceBar::handleMouseDown(PointF point) {
    if (!visible_) return false;
    if (!bounds_.contains(point)) return false;
    for (const auto& region : regions_) {
        if (!region.rect.contains(point)) continue;
        switch (region.id) {
            case RegionClose:
                hide();
                if (delegate_.onClose) delegate_.onClose();
                return true;
            case RegionCase:
                options_.caseSensitive = !options_.caseSensitive;
                notifyPattern();
                return true;
            case RegionWholeWord:
                options_.wholeWord = !options_.wholeWord;
                notifyPattern();
                return true;
            case RegionRegex:
                options_.regex = !options_.regex;
                notifyPattern();
                return true;
            case RegionPrevious:
                if (delegate_.onFindNext) delegate_.onFindNext(false);
                return true;
            case RegionNext:
                if (delegate_.onFindNext) delegate_.onFindNext(true);
                return true;
            case RegionReplaceOne:
                if (delegate_.onReplaceOne) delegate_.onReplaceOne(replacement_);
                return true;
            case RegionReplaceAll:
                if (delegate_.onReplaceAll) delegate_.onReplaceAll(replacement_);
                return true;
            case RegionPatternField:
                field_ = FieldPattern;
                selectPattern_ = false;
                return true;
            case RegionReplacementField:
                field_ = FieldReplacement;
                selectReplacement_ = false;
                return true;
            default:
                break;
        }
    }
    return true;
}

bool FindReplaceBar::handleMouseMove(PointF point) {
    if (!visible_) return false;
    int hover = 0;
    if (bounds_.contains(point)) {
        for (const auto& region : regions_) {
            if (region.rect.contains(point)) {
                hover = region.id;
                break;
            }
        }
    }
    const bool changed = hover != hoverRegion_;
    hoverRegion_ = hover;
    return changed;
}

}  // namespace npide::ui
