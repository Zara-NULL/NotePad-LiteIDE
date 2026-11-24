// SPDX-License-Identifier: MIT
// Inline find / replace bar implementation (v1.1.0 GUI-DLG-02).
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

constexpr float kBarWidth = 520.0f;
constexpr float kRowHeight = 32.0f;
constexpr float kPadding = 8.0f;
constexpr float kButtonSize = 24.0f;
constexpr float kToggleGap = 2.0f;
constexpr float kGroupGap = 6.0f;

}  // namespace

void FindReplaceBar::initialize(FontManager* fonts, ThemeManager* theme, ImageAssets* icons) {
    fonts_ = fonts;
    theme_ = theme;
    icons_ = icons;
}

float FindReplaceBar::rowHeight() const { return kRowHeight; }

float FindReplaceBar::preferredHeight() const {
    const bool twoRows = replaceMode_ && replaceRowExpanded_;
    return twoRows ? kRowHeight * 2.0f + 8.0f : kRowHeight + 8.0f;
}

RectF FindReplaceBar::preferredBounds(const RectF& editorBounds) const {
    const float width = std::min(kBarWidth, std::max(300.0f, editorBounds.width() - 24.0f));
    const float height = preferredHeight();
    const float left = editorBounds.right - width - 18.0f;
    const float top = editorBounds.top + 8.0f;
    return RectF::FromXYWH(left, top, width, height);
}

void FindReplaceBar::show(bool replaceMode) {
    visible_ = true;
    replaceMode_ = replaceMode;
    replaceRowExpanded_ = true;
    field_ = FieldPattern;
    selectPattern_ = true;
    if (replaceMode_) selectReplacement_ = false;
}

void FindReplaceBar::hide() {
    visible_ = false;
    selectPattern_ = false;
    selectReplacement_ = false;
}

void FindReplaceBar::setReplaceRowExpanded(bool expanded) {
    replaceRowExpanded_ = expanded;
    adjustBoundsToHeight();
}

void FindReplaceBar::adjustBoundsToHeight() {
    if (bounds_.empty()) return;
    bounds_ = RectF::FromXYWH(bounds_.left, bounds_.top, bounds_.width(), preferredHeight());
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

bool FindReplaceBar::hasNoResult() const {
    if (status_.empty()) return false;
    if (status_.rfind("0/0", 0) == 0) return true;
    return status_.find("无结果") != std::string::npos ||
           status_.find("没有匹配") != std::string::npos;
}

void FindReplaceBar::drawField(D2DContext& context, const RectF& rect, const char* label,
                               const std::string& text, const std::string& placeholder,
                               bool focused, std::size_t caret, bool selected, int region) {
    const Theme& theme = theme_->theme();
    // Soft focus ring (2 DIP accent halo) then the rounded field body.
    if (focused) {
        context.strokeRoundedRect(rect.inset(-2.0f), 7.0f, WithAlpha(theme.accent, 0.35f), 2.0f);
    }
    context.fillRoundedRect(rect, 5.0f,
                            focused ? theme.controlBackground : WithAlpha(theme.popupBackground, 0.6f));
    context.strokeRoundedRect(rect, 5.0f, focused ? theme.accent : theme.popupBorder, 1.0f);
    context.drawText(label, fonts_->uiSmall(),
                     RectF::FromXYWH(rect.left + 7.0f, rect.top, 34.0f, rect.height()),
                     focused ? theme.accent : theme.popupMutedForeground,
                     DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false,
                     true);
    const float textLeft = rect.left + 40.0f;
    const float textWidth = std::max(10.0f, rect.width() - 46.0f);
    if (text.empty() && !placeholder.empty()) {
        context.drawText(placeholder, fonts_->uiSmall(),
                         RectF::FromXYWH(textLeft, rect.top, textWidth, rect.height()),
                         theme.popupMutedForeground, DWRITE_TEXT_ALIGNMENT_LEADING,
                         DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true);
    }
    context.drawText(text, fonts_->uiSmall(),
                     RectF::FromXYWH(textLeft, rect.top, textWidth, rect.height()),
                     theme.popupForeground, DWRITE_TEXT_ALIGNMENT_LEADING,
                     DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true);
    if (selected && !text.empty()) {
        context.fillRect(RectF::FromXYWH(textLeft, rect.top + 4.0f,
                                         fonts_->measureWidth(text, fonts_->uiSmall()),
                                         rect.height() - 8.0f),
                         WithAlpha(theme.accent, 0.22f));
    } else if (focused) {
        const std::wstring prefix =
            Utf8ToWide(std::string_view(text).substr(0, std::min(caret, text.size())));
        const float caretX = textLeft + fonts_->measureWidth(prefix, fonts_->uiSmall());
        context.drawLine({caretX, rect.top + 5.0f}, {caretX, rect.bottom - 5.0f}, theme.accent,
                         1.3f);
    }
    regions_.push_back(HitRegion{rect, region, 0});
}

void FindReplaceBar::paint(D2DContext& context) {
    if (!visible_ || bounds_.empty() || fonts_ == nullptr) return;
    const Theme& theme = theme_->theme();
    regions_.clear();
    context.fillRoundedRect(bounds_.offset(1.0f, 2.0f), 8.0f, theme.popupShadow);
    context.fillRoundedRect(bounds_, 8.0f, theme.popupBackground);
    context.strokeRoundedRect(bounds_, 8.0f, theme.popupBorder, 1.0f);
    context.pushClip(bounds_);

    const float rowH = rowHeight();
    const float rowTop = bounds_.top + 4.0f;
    const float fieldHeight = rowH - 6.0f;
    const float contentLeft = bounds_.left + (replaceMode_ ? 24.0f : kPadding);
    const float closeLeft = bounds_.right - kPadding - kButtonSize;

    // ---- right-side navigation group (close / next / previous) ----------
    const RectF close = RectF::FromXYWH(closeLeft, rowTop + 1.0f, kButtonSize, kButtonSize);
    if (hoverRegion_ == RegionClose) {
        context.fillRoundedRect(close, 5.0f, theme.popupSelectionBackground);
    }
    icons_->draw(context, IconId::Close, close.inset(6.0f), theme.popupForeground);
    regions_.push_back(HitRegion{close, RegionClose, 0});
    const RectF next = RectF::FromXYWH(close.left - kButtonSize - kToggleGap, rowTop + 1.0f,
                                       kButtonSize, kButtonSize);
    const RectF previous = RectF::FromXYWH(next.left - kButtonSize - kToggleGap, rowTop + 1.0f,
                                           kButtonSize, kButtonSize);
    if (hoverRegion_ == RegionNext) {
        context.fillRoundedRect(next, 5.0f, theme.popupSelectionBackground);
    }
    icons_->draw(context, IconId::ChevronDown, next.inset(6.0f), theme.popupForeground);
    regions_.push_back(HitRegion{next, RegionNext, 0});
    if (hoverRegion_ == RegionPrevious) {
        context.fillRoundedRect(previous, 5.0f, theme.popupSelectionBackground);
    }
    icons_->draw(context, IconId::ChevronUp, previous.inset(6.0f), theme.popupForeground);
    regions_.push_back(HitRegion{previous, RegionPrevious, 0});

    // ---- status pill (red "无结果" when zero matches) --------------------
    float rightCursor = previous.left - kGroupGap;
    if (!status_.empty()) {
        const bool noResult = hasNoResult();
        const bool warning = status_ == "文件过大" || status_ == "正则错误";
        if (noResult || warning) {
            const float width = fonts_->measureWidth(status_, fonts_->uiSmall()) + 18.0f;
            const RectF pill = RectF::FromXYWH(rightCursor - width, rowTop + 2.0f, width,
                                               fieldHeight - 2.0f);
            const D2D1_COLOR_F color = noResult ? theme.badgeError : theme.badgeWarning;
            context.fillRoundedRect(pill, pill.height() * 0.5f, WithAlpha(color, 0.16f));
            context.drawText(status_, fonts_->uiSmall(), pill, color,
                             DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER,
                             false, true);
            rightCursor = pill.left - kGroupGap;
        } else {
            const float width = fonts_->measureWidth(status_, fonts_->uiSmall()) + 6.0f;
            context.drawText(status_, fonts_->uiSmall(),
                             RectF::FromXYWH(rightCursor - width, rowTop, width, fieldHeight),
                             theme.popupMutedForeground, DWRITE_TEXT_ALIGNMENT_TRAILING,
                             DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true);
            rightCursor -= width + kGroupGap;
        }
    }

    // ---- option toggles (Aa / W / .*) ------------------------------------
    struct Toggle {
        int region;
        const char* label;
        bool on;
    };
    const Toggle toggles[3] = {{RegionCase, "Aa", options_.caseSensitive},
                               {RegionWholeWord, "W", options_.wholeWord},
                               {RegionRegex, ".*", options_.regex}};
    float toggleX = rightCursor;
    for (int i = 2; i >= 0; --i) {
        toggleX -= kButtonSize;
        const RectF rect = RectF::FromXYWH(toggleX, rowTop + 2.0f, kButtonSize, kButtonSize);
        if (toggles[i].on) {
            context.fillRoundedRect(rect, 5.0f, theme.accent);
        } else if (hoverRegion_ == toggles[i].region) {
            context.fillRoundedRect(rect, 5.0f, theme.popupSelectionBackground);
        } else {
            context.strokeRoundedRect(rect, 5.0f, theme.controlBorder, 1.0f);
        }
        context.drawText(std::string_view(toggles[i].label),
                         fonts_->mono(fonts_->editorFontSizeDip() * 0.7f), rect,
                         toggles[i].on ? theme.accentForeground : theme.popupForeground,
                         DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false,
                         true);
        regions_.push_back(HitRegion{rect, toggles[i].region, 0});
        toggleX -= kToggleGap;
    }

    // ---- pattern field ---------------------------------------------------
    const RectF patternField = RectF::FromXYWH(contentLeft, rowTop, std::max(40.0f,
                                                                            toggleX - contentLeft -
                                                                                kGroupGap),
                                               fieldHeight);
    drawField(context, patternField, "查找", pattern_, "输入内容", field_ == FieldPattern,
              caretPattern_, selectPattern_, RegionPatternField);

    // ---- replacement row --------------------------------------------------
    if (replaceMode_) {
        // Collapse toggle triangle at the left edge (spans both rows).
        const RectF toggleBox =
            RectF::FromXYWH(bounds_.left + 6.0f, rowTop + (fieldHeight - 16.0f) * 0.5f, 14.0f, 16.0f);
        if (hoverRegion_ == RegionReplaceToggle) {
            context.fillRoundedRect(toggleBox, 4.0f, theme.popupSelectionBackground);
        }
        icons_->draw(context,
                     replaceRowExpanded_ ? IconId::ChevronDown : IconId::ChevronRight,
                     toggleBox.inset(1.0f), theme.popupMutedForeground);
        regions_.push_back(HitRegion{toggleBox, RegionReplaceToggle, 0});
        if (replaceRowExpanded_) {
            const float secondTop = rowTop + rowH;
            const RectF replaceField = RectF::FromXYWH(
                contentLeft, secondTop,
                std::max(60.0f, bounds_.right - kPadding - 150.0f - contentLeft), fieldHeight);
            drawField(context, replaceField, "替换", replacement_, "替换为",
                      field_ == FieldReplacement, caretReplacement_, selectReplacement_,
                      RegionReplacementField);
            // Preserve-case pill "AB".
            const RectF preserve =
                RectF::FromXYWH(replaceField.right + kGroupGap, secondTop + 2.0f, 34.0f,
                                fieldHeight - 4.0f);
            if (options_.preserveCase) {
                context.fillRoundedRect(preserve, 5.0f, theme.accent);
            } else if (hoverRegion_ == RegionPreserveCase) {
                context.fillRoundedRect(preserve, 5.0f, theme.popupSelectionBackground);
            } else {
                context.strokeRoundedRect(preserve, 5.0f, theme.controlBorder, 1.0f);
            }
            context.drawText("AB", fonts_->mono(fonts_->editorFontSizeDip() * 0.7f), preserve,
                             options_.preserveCase ? theme.accentForeground : theme.popupForeground,
                             DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER,
                             false, true);
            regions_.push_back(HitRegion{preserve, RegionPreserveCase, 0});
            const RectF replaceOne =
                RectF::FromXYWH(preserve.right + kGroupGap, secondTop + 2.0f, 56.0f,
                                fieldHeight - 4.0f);
            const RectF replaceAll = RectF::FromXYWH(replaceOne.right + kGroupGap, replaceOne.top,
                                                     46.0f, replaceOne.height());
            for (const auto& [rect, region, label] :
                 {std::tuple<RectF, int, const char*>{replaceOne, RegionReplaceOne, "替换"},
                  std::tuple<RectF, int, const char*>{replaceAll, RegionReplaceAll, "全部"}}) {
                if (hoverRegion_ == region) {
                    context.fillRoundedRect(rect, 5.0f, theme.popupSelectionBackground);
                }
                context.drawText(std::string_view(label), fonts_->uiSmall(), rect,
                                 theme.popupForeground, DWRITE_TEXT_ALIGNMENT_CENTER,
                                 DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true);
                regions_.push_back(HitRegion{rect, region, 0});
            }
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
            if (replaceMode_ && replaceRowExpanded_ && field_ == FieldReplacement) {
                if (delegate_.onReplaceOne) delegate_.onReplaceOne(replacement_);
            } else if (delegate_.onFindNext) {
                delegate_.onFindNext(!shift);
            }
            return true;
        case VK_TAB:
            if (replaceMode_ && replaceRowExpanded_) {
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
            case RegionPreserveCase:
                options_.preserveCase = !options_.preserveCase;
                notifyPattern();
                return true;
            case RegionReplaceToggle:
                setReplaceRowExpanded(!replaceRowExpanded_);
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
