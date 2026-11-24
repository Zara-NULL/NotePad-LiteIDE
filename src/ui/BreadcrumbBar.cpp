// SPDX-License-Identifier: MIT
// Breadcrumb bar layout / painting / hit testing.
#include "ui/BreadcrumbBar.hpp"

#include <algorithm>
#include <cmath>

#include "core/Encoding.hpp"
#include "ui/D2DContext.hpp"
#include "ui/FontManager.hpp"
#include "ui/ImageAssets.hpp"
#include "ui/ThemeManager.hpp"

namespace npide::ui {
namespace {

constexpr float kPadding = 8.0f;
constexpr float kSeparatorWidth = 16.0f;
constexpr float kSegmentPadding = 4.0f;
constexpr float kIconWidth = 16.0f;
constexpr float kIconGap = 2.0f;  // UI-R5-03: icon/text breathing room
constexpr char kEllipsis[] = "\xE2\x80\xA6";

// U1.3: AST symbol segments get a semantic icon + tint (same palette as the
// problems list / outline) before their label.
IconId SymbolIconFor(std::string_view kind) {
    if (kind == "class" || kind == "type") return IconId::Class;
    if (kind == "struct" || kind == "union") return IconId::Struct;
    if (kind == "function" || kind == "method") return IconId::Function;
    if (kind == "variable" || kind == "property" || kind == "field") return IconId::Variable;
    if (kind == "namespace" || kind == "module" || kind == "table") return IconId::Namespace;
    if (kind == "heading" || kind == "label") return IconId::Keyword;
    if (kind == "json-object" || kind == "json-array" || kind == "json-index") {
        return IconId::Symbol;
    }
    return IconId::Symbol;
}

// Fully rounded "pill" for a hovered segment (radius = half the inset height).
float SegmentPillRadius(const RectF& rect) {
    return std::max(2.0f, (rect.height() - 8.0f) * 0.5f);
}

}  // namespace

void BreadcrumbBar::initialize(FontManager* fonts, ThemeManager* theme, ImageAssets* icons) {
    fonts_ = fonts;
    theme_ = theme;
    icons_ = icons;
}

void BreadcrumbBar::setSegments(std::vector<BreadcrumbSegment> pathSegments,
                                std::vector<BreadcrumbSegment> symbolSegments) {
    pathSegments_ = std::move(pathSegments);
    symbolSegments_ = std::move(symbolSegments);
    layout();
}

void BreadcrumbBar::clearSegments() {
    pathSegments_.clear();
    symbolSegments_.clear();
    laidOut_.clear();
    hoverIndex_ = -1;
}

void BreadcrumbBar::layout() {
    laidOut_.clear();
    if (bounds_.empty() || fonts_ == nullptr) return;
    IDWriteTextFormat* format = fonts_->uiSmall();
    const float available = std::max(40.0f, bounds_.width() - kPadding * 2.0f);
    const auto textWidth = [&](std::string_view text) {
        return fonts_->measureWidth(text, format);
    };
    const auto segmentWidth = [&](const BreadcrumbSegment& segment, bool withIcon) {
        // UI-R5-03: unified icon gap + 2 DIP slack so 150%/200% never clips.
        return fonts_->measureWidth(segment.label, format) + kSegmentPadding * 2.0f +
               (withIcon ? kIconWidth + kIconGap : 0.0f) + 2.0f;
    };

    std::vector<BreadcrumbSegment> path;
    std::vector<BreadcrumbSegment> symbols;
    const float separatorSpace = kSeparatorWidth;

    // 1. Keep the deepest symbol segments (innermost scope matters most).
    float symbolWidth = 0.0f;
    for (auto it = symbolSegments_.rbegin(); it != symbolSegments_.rend(); ++it) {
        const float width = separatorSpace + segmentWidth(*it, true);
        if (symbolWidth + width > available * 0.60f) break;
        symbolWidth += width;
        symbols.insert(symbols.begin(), *it);
    }
    const bool symbolsTruncated = symbols.size() < symbolSegments_.size();
    if (symbolsTruncated && !symbols.empty()) {
        symbolWidth += separatorSpace + textWidth(kEllipsis) + kSegmentPadding * 2.0f;
    }

    // 2. Fit path segments into the remaining budget, collapsing the middle.
    const float pathBudget = std::max(60.0f, available - symbolWidth);
    float pathWidth = 0.0f;
    for (std::size_t i = 0; i < pathSegments_.size(); ++i) {
        const bool last = i + 1 == pathSegments_.size();
        const float width = segmentWidth(pathSegments_[i], last) + (i > 0 ? separatorSpace : 0.0f);
        if (pathWidth + width > pathBudget && i > 0) break;
        pathWidth += width;
        path.push_back(pathSegments_[i]);
    }
    if (path.size() < pathSegments_.size() && !path.empty()) {
        std::vector<BreadcrumbSegment> compact;
        compact.push_back(pathSegments_.front());
        compact.push_back(BreadcrumbSegment{kEllipsis, "ellipsis", false, -1});
        compact.push_back(pathSegments_.back());
        float compactWidth = segmentWidth(compact[0], false) + separatorSpace +
                             textWidth(kEllipsis) + kSegmentPadding * 2.0f + separatorSpace +
                             segmentWidth(compact[2], true);
        if (compactWidth <= pathBudget) {
            path = std::move(compact);
        } else {
            path.clear();
            path.push_back(BreadcrumbSegment{kEllipsis, "ellipsis", false, -1});
            path.push_back(pathSegments_.back());
        }
    }

    float x = bounds_.left + kPadding;
    const std::size_t totalPath = path.size();
    for (std::size_t i = 0; i < path.size(); ++i) {
        if (i > 0) x += kSeparatorWidth;
        const bool isLastPath = i + 1 == totalPath;
        const float width = segmentWidth(path[i], isLastPath);
        laidOut_.push_back(
            LaidOutSegment{path[i], RectF::FromXYWH(x, bounds_.top, width, bounds_.height()), false,
                           isLastPath});
        x += width;
    }
    if (symbolsTruncated && !symbols.empty()) {
        x += kSeparatorWidth;
        const float width = textWidth(kEllipsis) + kSegmentPadding * 2.0f;
        laidOut_.push_back(LaidOutSegment{BreadcrumbSegment{kEllipsis, "ellipsis", true, -1},
                                          RectF::FromXYWH(x, bounds_.top, width, bounds_.height()),
                                          true, false});
        x += width;
    }
    for (const auto& symbol : symbols) {
        x += kSeparatorWidth;
        const float width = segmentWidth(symbol, true);
        laidOut_.push_back(
            LaidOutSegment{symbol, RectF::FromXYWH(x, bounds_.top, width, bounds_.height()), true,
                           false});
        x += width;
    }
}

void BreadcrumbBar::paint(D2DContext& context) {
    if (bounds_.empty()) return;
    const Theme& theme = theme_->theme();
    context.fillRect(bounds_, theme.breadcrumbBackground);
    context.drawLine({bounds_.left, bounds_.bottom - 0.5f},
                     {bounds_.right, bounds_.bottom - 0.5f}, theme.panelBorder, 1.0f);
    if (laidOut_.empty()) layout();
    context.pushClip(bounds_);
    for (std::size_t i = 0; i < laidOut_.size(); ++i) {
        const LaidOutSegment& item = laidOut_[i];
        if (i > 0) {
            // R1.5 / UI-DEF-05: vector chevron, no font glyph dependency.
            const RectF chevron = RectF::FromXYWH(item.rect.left - kSeparatorWidth + 2.0f,
                                                  bounds_.center().y - 5.0f, 10.0f, 10.0f);
            icons_->draw(context, IconId::ChevronRight, chevron, theme.breadcrumbSeparator);
        }
        const bool hovered = static_cast<int>(i) == hoverIndex_ && item.isSymbol == hoverSymbol_;
        const bool isEllipsis = item.segment.kind == "ellipsis";
        if (isEllipsis) {
            // Collapsed-middle pill: always visible so the truncation reads as a
            // control instead of a stray glyph.
            context.fillRoundedRect(item.rect.inset(1.0f, 4.0f), SegmentPillRadius(item.rect),
                                    theme.statusBarPillBackground);
        }
        if (hovered) {
            // U1.3: full pill hover background + accent outline.
            const RectF pill = item.rect.inset(1.0f, 3.0f);
            context.fillRoundedRect(pill, SegmentPillRadius(item.rect),
                                    theme.breadcrumbHoverBackground);
            context.strokeRoundedRect(pill, SegmentPillRadius(item.rect),
                                      WithAlpha(theme.focusRing, 0.65f), 1.0f);
        }
        float textLeft = item.rect.left + kSegmentPadding;
        if (item.isSymbol && item.segment.kind != "ellipsis") {
            const IconId symbolIcon = SymbolIconFor(item.segment.kind);
            const D2D1_COLOR_F symbolColor =
                ImageAssets::symbolKindColor(item.segment.kind, theme.dark);
            icons_->draw(context, symbolIcon,
                         RectF::FromXYWH(textLeft, bounds_.center().y - 7.0f, 14.0f, 14.0f),
                         symbolColor);
            textLeft += kIconWidth + 2.0f;
        } else if (item.isLastPath) {
            icons_->draw(context, IconId::FileCode,
                         RectF::FromXYWH(textLeft, bounds_.center().y - 7.0f, 14.0f, 14.0f),
                         theme.breadcrumbForeground);
            textLeft += kIconWidth + 2.0f;
        }
        const D2D1_COLOR_F color =
            isEllipsis ? theme.breadcrumbSeparator
                       : (item.isSymbol ? theme.breadcrumbSymbolForeground
                                        : theme.breadcrumbForeground);
        const float textWidth = std::max(1.0f, item.rect.right - textLeft - kSegmentPadding);
        context.drawText(item.segment.label, fonts_->uiSmall(),
                         RectF::FromXYWH(textLeft, bounds_.top, textWidth, bounds_.height()), color,
                         DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false,
                         true);
        if (hovered && item.segment.index >= 0) {
            icons_->draw(context, IconId::ChevronDown,
                         RectF::FromXYWH(item.rect.right - 11.0f, bounds_.center().y - 4.0f, 8.0f,
                                         8.0f),
                         theme.breadcrumbForeground);
        }
    }
    context.popClip();
}

std::wstring BreadcrumbBar::tooltipTextForHovered() const {
    if (hoverIndex_ < 0 || hoverIndex_ >= static_cast<int>(laidOut_.size())) return {};
    const LaidOutSegment& item = laidOut_[static_cast<std::size_t>(hoverIndex_)];
    if (item.segment.kind == "ellipsis") {
        return L"路径中间部分已折叠，点击可查看完整路径";
    }
    if (!item.isSymbol) return {};
    const std::string& kind = item.segment.kind;
    std::wstring kindLabel;
    if (kind == "class") kindLabel = L"类";
    else if (kind == "struct" || kind == "union") kindLabel = L"结构体";
    else if (kind == "function") kindLabel = L"函数";
    else if (kind == "method") kindLabel = L"方法";
    else if (kind == "namespace") kindLabel = L"命名空间";
    else if (kind == "module") kindLabel = L"模块";
    else if (kind == "variable" || kind == "property" || kind == "field") kindLabel = L"变量";
    else kindLabel = Utf8ToWide(kind);
    std::wstring text = Utf8ToWide(item.segment.label);
    if (!kindLabel.empty()) text += L"（" + kindLabel + L"）";
    return text;
}

int BreadcrumbBar::hitTest(PointF point, bool* isSymbol) const {
    for (int i = static_cast<int>(laidOut_.size()) - 1; i >= 0; --i) {
        const LaidOutSegment& item = laidOut_[static_cast<std::size_t>(i)];
        // The collapsed-middle pill has no click target (index -1) but still
        // needs hover tracking so it can show its U4.3 tooltip.
        if (item.segment.index < 0 && item.segment.kind != "ellipsis") continue;
        if (item.rect.contains(point)) {
            if (isSymbol != nullptr) *isSymbol = item.isSymbol;
            return i;
        }
    }
    return -1;
}

bool BreadcrumbBar::onMouseMove(PointF point) {
    if (laidOut_.empty()) layout();
    bool symbol = false;
    const int hit = bounds_.contains(point) ? hitTest(point, &symbol) : -1;
    const bool changed = hit != hoverIndex_ || symbol != hoverSymbol_;
    hoverIndex_ = hit;
    hoverSymbol_ = symbol;
    return changed;
}

bool BreadcrumbBar::onMouseDown(PointF point) {
    if (laidOut_.empty()) layout();
    bool symbol = false;
    const int hit = hitTest(point, &symbol);
    if (hit < 0) return bounds_.contains(point);
    const BreadcrumbSegment& segment = laidOut_[static_cast<std::size_t>(hit)].segment;
    // Collapsed-middle pill: hover/tooltip only, clicking it does nothing.
    if (segment.index < 0) return true;
    if (symbol) {
        if (delegate_.onSymbolClicked) delegate_.onSymbolClicked(segment.index);
    } else {
        if (delegate_.onPathClicked) delegate_.onPathClicked(segment.index);
    }
    return true;
}

// R1.3 / UI-DEF-03: bar coordinates are client DIPs; screen/menu APIs need
// physical pixels, so scale by dpi/96 before ClientToScreen.
POINT DipRectToScreen(HWND owner, const RectF& rect) {
    POINT point{};
    UINT dpi = 96;
    if (owner != nullptr) {
        dpi = ::GetDpiForWindow(owner);
        if (dpi == 0) dpi = 96;
    }
    const float scaleValue = static_cast<float>(dpi) / 96.0f;
    point.x = static_cast<LONG>(std::lround(rect.left * scaleValue));
    point.y = static_cast<LONG>(std::lround(rect.bottom * scaleValue));
    if (owner != nullptr) ::ClientToScreen(owner, &point);
    return point;
}

POINT BreadcrumbBar::pathAnchor(HWND owner, int pathIndex) const {
    for (const auto& item : laidOut_) {
        if (!item.isSymbol && item.segment.index == pathIndex) {
            return DipRectToScreen(owner, item.rect);
        }
    }
    return DipRectToScreen(owner, bounds_);
}

POINT BreadcrumbBar::symbolAnchor(HWND owner, int symbolIndex) const {
    for (const auto& item : laidOut_) {
        if (item.isSymbol && item.segment.index == symbolIndex) {
            return DipRectToScreen(owner, item.rect);
        }
    }
    return DipRectToScreen(owner, bounds_);
}

}  // namespace npide::ui
