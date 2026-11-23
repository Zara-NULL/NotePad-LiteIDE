// SPDX-License-Identifier: MIT
// Inline find / replace bar (FR-04 / W2.6): case / whole-word / regex toggles,
// match counter, next / previous navigation, replace one / replace all.
#pragma once

#include <windows.h>

#include <functional>
#include <string>
#include <string_view>
#include <vector>

#include "editor/SearchEngine.hpp"
#include "ui/UiTypes.hpp"

namespace npide::ui {

class D2DContext;
class FontManager;
class ThemeManager;
class ImageAssets;

class FindReplaceBar {
public:
    struct Delegate {
        std::function<void()> onClose;
        std::function<void(std::string_view pattern, const SearchOptions& options)> onPatternChanged;
        std::function<void(bool forward)> onFindNext;
        std::function<void(std::string_view replacement)> onReplaceOne;
        std::function<void(std::string_view replacement)> onReplaceAll;
    };

    void initialize(FontManager* fonts, ThemeManager* theme, ImageAssets* icons);
    void setDelegate(Delegate delegate) { delegate_ = std::move(delegate); }
    void setBounds(const RectF& bounds) { bounds_ = bounds; }
    const RectF& bounds() const { return bounds_; }
    void show(bool replaceMode);
    void hide();
    bool visible() const { return visible_; }
    bool replaceMode() const { return replaceMode_; }

    const std::string& pattern() const { return pattern_; }
    const std::string& replacement() const { return replacement_; }
    const SearchOptions& options() const { return options_; }
    void setOptions(const SearchOptions& options) { options_ = options; }
    void setStatus(std::string status) { status_ = std::move(status); }
    void setPattern(std::string pattern);
    void focusField(int field) { field_ = field; }
    int focusedField() const { return field_; }
    void selectAllInFocusedField();
    float preferredHeight() const;
    RectF preferredBounds(const RectF& editorBounds) const;

    void paint(D2DContext& context);
    bool handleKeyDown(WPARAM wParam);
    bool handleChar(wchar_t character);
    bool handleMouseDown(PointF point);
    bool handleMouseMove(PointF point);
    bool contains(PointF point) const { return visible_ && bounds_.contains(point); }

private:
    enum Field : int { FieldPattern = 0, FieldReplacement = 1 };
    enum RegionId : int {
        RegionClose = 1,
        RegionCase = 2,
        RegionWholeWord = 3,
        RegionRegex = 4,
        RegionPrevious = 5,
        RegionNext = 6,
        RegionReplaceOne = 7,
        RegionReplaceAll = 8,
        RegionPatternField = 20,
        RegionReplacementField = 21,
    };

    void notifyPattern();
    std::string* activeText();
    std::size_t* activeCaret();
    float rowHeight() const;

    FontManager* fonts_ = nullptr;
    ThemeManager* theme_ = nullptr;
    ImageAssets* icons_ = nullptr;
    Delegate delegate_;
    RectF bounds_;
    bool visible_ = false;
    bool replaceMode_ = false;
    int field_ = FieldPattern;
    std::string pattern_;
    std::string replacement_;
    std::size_t caretPattern_ = 0;
    std::size_t caretReplacement_ = 0;
    bool selectPattern_ = false;
    bool selectReplacement_ = false;
    SearchOptions options_;
    std::string status_;
    std::vector<HitRegion> regions_;
    int hoverRegion_ = 0;
};

}  // namespace npide::ui
