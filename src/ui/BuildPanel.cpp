// SPDX-License-Identifier: MIT
// Build panel implementation.
#include "ui/BuildPanel.hpp"

#include <algorithm>
#include <cstdio>

#include "ui/D2DContext.hpp"
#include "ui/FontManager.hpp"
#include "ui/ImageAssets.hpp"
#include "ui/ThemeManager.hpp"

namespace npide::ui {
namespace {

constexpr float kHeaderHeight = 30.0f;
constexpr float kRowHeight = 20.0f;
constexpr std::size_t kMaxOutputLines = 20000;
constexpr float kTabPadding = 12.0f;

}  // namespace

void BuildPanel::initialize(FontManager* fonts, ThemeManager* theme, ImageAssets* icons) {
    fonts_ = fonts;
    theme_ = theme;
    icons_ = icons;
}

float BuildPanel::rowHeight() const { return kRowHeight; }
float BuildPanel::bodyTop() const { return bounds_.top + kHeaderHeight; }

RectF BuildPanel::headerRect() const {
    return RectF::FromXYWH(bounds_.left, bounds_.top, bounds_.width(), kHeaderHeight);
}

RectF BuildPanel::tabRect(int index) const {
    float x = bounds_.left + 4.0f;
    for (int i = 0; i < index; ++i) {
        const char* texts[3] = {"输出", "问题", "搜索结果"};
        const float width = fonts_->measureWidth(std::string_view(texts[i]), fonts_->uiSmall()) +
                            kTabPadding * 2.0f + (i == 1 ? 26.0f : 0.0f);
        x += width;
    }
    const char* texts[3] = {"输出", "问题", "搜索结果"};
    const float width = fonts_->measureWidth(std::string_view(texts[index]), fonts_->uiSmall()) +
                        kTabPadding * 2.0f + (index == 1 ? 26.0f : 0.0f);
    return RectF::FromXYWH(x, bounds_.top + 2.0f, width, kHeaderHeight - 2.0f);
}

RectF BuildPanel::closeRect() const {
    return RectF::FromXYWH(bounds_.right - 26.0f, bounds_.top + 6.0f, 18.0f, 18.0f);
}

RectF BuildPanel::stopRect() const {
    return RectF::FromXYWH(bounds_.right - 92.0f, bounds_.top + 4.0f, 60.0f, 22.0f);
}

void BuildPanel::appendOutput(std::string line, bool isStderr) {
    if (line.empty()) return;
    if (output_.size() >= kMaxOutputLines) {
        output_.erase(output_.begin(), output_.begin() + 2000);
    }
    std::string cleaned = std::move(line);
    for (char& ch : cleaned) {
        if (ch == '\0') ch = ' ';
    }
    while (!cleaned.empty() && (cleaned.back() == '\r' || cleaned.back() == '\n')) {
        cleaned.pop_back();
    }
    output_.push_back(OutputLine{std::move(cleaned), isStderr});
    if (outputStickToEnd_) scrollToOutputEnd();
}

void BuildPanel::scrollToOutputEnd() {
    const float viewHeight = std::max(1.0f, bounds_.bottom - bodyTop());
    const float contentHeight = static_cast<float>(output_.size()) * rowHeight();
    scrollOutput_ = std::max(0.0f, contentHeight - viewHeight);
    outputStickToEnd_ = true;
}

void BuildPanel::clearOutput() {
    output_.clear();
    scrollOutput_ = 0.0f;
    outputStickToEnd_ = true;
}

void BuildPanel::setProblems(std::vector<ProblemRow> problems) {
    problems_ = std::move(problems);
    scrollProblems_ = 0.0f;
}

void BuildPanel::addProblem(ProblemRow problem) { problems_.push_back(std::move(problem)); }

void BuildPanel::clearProblems() {
    problems_.clear();
    scrollProblems_ = 0.0f;
}

int BuildPanel::errorCount() const {
    int count = 0;
    for (const auto& problem : problems_) {
        if (problem.severity == Severity::Error) ++count;
    }
    return count;
}

int BuildPanel::warningCount() const {
    int count = 0;
    for (const auto& problem : problems_) {
        if (problem.severity == Severity::Warning) ++count;
    }
    return count;
}

void BuildPanel::setSearchResults(std::vector<SearchResultRow> results) {
    searchResults_ = std::move(results);
    scrollSearch_ = 0.0f;
}

void BuildPanel::clearSearchResults() {
    searchResults_.clear();
    scrollSearch_ = 0.0f;
    searching_ = false;
}

void BuildPanel::jumpTo(const std::string& file, int line, int column) {
    if (delegate_.onOpenLocation) delegate_.onOpenLocation(file, line, column);
}

void BuildPanel::paint(D2DContext& context) {
    if (!visible_ || bounds_.empty() || fonts_ == nullptr) return;
    const Theme& theme = theme_->theme();
    context.fillRect(bounds_, theme.panelBackground);
    context.drawLine({bounds_.left, bounds_.top + 0.5f}, {bounds_.right, bounds_.top + 0.5f},
                     theme.panelBorder, 1.0f);
    const RectF header = headerRect();
    context.fillRect(header, theme.panelHeaderBackground);
    regions_.clear();

    const char* labels[3] = {"输出", "问题", "搜索结果"};
    for (int i = 0; i < 3; ++i) {
        const RectF rect = tabRect(i);
        const bool active = static_cast<int>(activeTab_) == i;
        if (active) {
            context.fillRect(RectF::FromXYWH(rect.left, rect.top, rect.width(), rect.height()),
                             theme.panelBackground);
            context.fillRect(RectF::FromXYWH(rect.left + 6.0f, rect.top, rect.width() - 12.0f,
                                             2.0f),
                             theme.accent);
        }
        std::string label = labels[i];
        if (i == 1) label += " (" + std::to_string(problems_.size()) + ")";
        const D2D1_COLOR_F color = active ? theme.panelTabActiveForeground
                                          : theme.panelTabInactiveForeground;
        context.drawText(label, fonts_->uiSmall(), rect, color, DWRITE_TEXT_ALIGNMENT_CENTER,
                         DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true);
        regions_.push_back(HitRegion{rect, 100 + i, 0});
    }
    if (building_) {
        const RectF stop = stopRect();
        context.fillRoundedRect(stop, 4.0f, theme.controlBackground);
        icons_->draw(context, IconId::Stop,
                     RectF::FromXYWH(stop.left + 6.0f, stop.top + 4.0f, 12.0f, 12.0f),
                     theme.badgeError);
        context.drawText("停止", fonts_->uiSmall(),
                         RectF::FromXYWH(stop.left + 22.0f, stop.top, stop.width() - 24.0f,
                                         stop.height()),
                         theme.panelForeground, DWRITE_TEXT_ALIGNMENT_LEADING,
                         DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true);
        regions_.push_back(HitRegion{stop, 200, 0});
    }
    icons_->draw(context, IconId::Close, closeRect(), theme.panelMutedForeground);
    regions_.push_back(HitRegion{closeRect(), 201, 0});
    if (!banner_.empty()) {
        context.drawText(banner_, fonts_->uiSmall(),
                         RectF::FromXYWH(bounds_.left + 300.0f, bounds_.top,
                                         std::max(20.0f, bounds_.width() - 420.0f), kHeaderHeight),
                         theme.panelMutedForeground, DWRITE_TEXT_ALIGNMENT_LEADING,
                         DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true);
    }
    context.drawLine({bounds_.left, header.bottom - 0.5f}, {bounds_.right, header.bottom - 0.5f},
                     theme.panelBorder, 1.0f);

    const RectF body{bounds_.left, bodyTop(), bounds_.right, bounds_.bottom};
    switch (activeTab_) {
        case Tab::Output:
            paintOutput(context, body);
            break;
        case Tab::Problems:
            paintProblems(context, body);
            break;
        case Tab::Search:
            paintSearch(context, body);
            break;
    }
}

void BuildPanel::paintOutput(D2DContext& context, const RectF& body) {
    const Theme& theme = theme_->theme();
    context.pushClip(body);
    const float rowH = rowHeight();
    const int first = std::max(0, static_cast<int>(scrollOutput_ / rowH));
    const int visibleRows = static_cast<int>(body.height() / rowH) + 2;
    for (int i = 0; i < visibleRows; ++i) {
        const int index = first + i;
        if (index >= static_cast<int>(output_.size())) break;
        const float top = body.top + static_cast<float>(index) * rowH - scrollOutput_;
        if (top + rowH < body.top || top > body.bottom) continue;
        const OutputLine& line = output_[static_cast<std::size_t>(index)];
        const D2D1_COLOR_F color =
            line.isStderr ? theme.badgeWarning : theme.panelForeground;
        context.drawText(line.text, fonts_->mono(fonts_->editorFontSizeDip() * 0.86f),
                         RectF::FromXYWH(body.left + 10.0f, top, std::max(10.0f, body.width() - 20.0f),
                                         rowH),
                         color, DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER,
                         false, true);
    }
    context.popClip();
    paintScrollbar(context, body, static_cast<float>(output_.size()) * rowH);
}

void BuildPanel::paintProblems(D2DContext& context, const RectF& body) {
    const Theme& theme = theme_->theme();
    if (problems_.empty()) {
        context.drawText("没有编译问题", fonts_->uiSmall(), body, theme.panelMutedForeground,
                         DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false,
                         true);
        return;
    }
    context.pushClip(body);
    const float rowH = rowHeight() * 1.25f;
    const int first = std::max(0, static_cast<int>(scrollProblems_ / rowH));
    const int visibleRows = static_cast<int>(body.height() / rowH) + 2;
    for (int i = 0; i < visibleRows; ++i) {
        const int index = first + i;
        if (index >= static_cast<int>(problems_.size())) break;
        const float top = body.top + static_cast<float>(index) * rowH - scrollProblems_;
        if (top + rowH < body.top || top > body.bottom) continue;
        const ProblemRow& problem = problems_[static_cast<std::size_t>(index)];
        const RectF rowRect{body.left, top, body.right - 10.0f, top + rowH};
        if (index == hoverRow_) context.fillRect(rowRect, theme.panelHoverBackground);
        const RectF iconBox = RectF::FromXYWH(body.left + 8.0f, top + rowH * 0.5f - 6.0f, 12.0f,
                                              12.0f);
        icons_->draw(context, problem.severity == Severity::Error ? IconId::Error : IconId::Warning,
                     iconBox,
                     problem.severity == Severity::Error ? theme.badgeError : theme.badgeWarning);
        char location[512]{};
        std::snprintf(location, sizeof(location), "%s:%d", problem.file.c_str(), problem.line);
        context.drawText(location, fonts_->uiSmall(),
                         RectF::FromXYWH(body.left + 26.0f, top, 330.0f, rowH),
                         theme.panelMutedForeground, DWRITE_TEXT_ALIGNMENT_LEADING,
                         DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true);
        std::string message = problem.message;
        if (!problem.code.empty()) message = "[" + problem.code + "] " + message;
        context.drawText(message, fonts_->uiSmall(),
                         RectF::FromXYWH(body.left + 360.0f, top,
                                         std::max(20.0f, body.width() - 380.0f), rowH),
                         theme.panelForeground, DWRITE_TEXT_ALIGNMENT_LEADING,
                         DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true);
        regions_.push_back(HitRegion{rowRect, 300, static_cast<intptr_t>(index)});
    }
    context.popClip();
    paintScrollbar(context, body, static_cast<float>(problems_.size()) * rowH);
}

void BuildPanel::paintSearch(D2DContext& context, const RectF& body) {
    const Theme& theme = theme_->theme();
    if (searchResults_.empty()) {
        context.drawText(searching_ ? "正在搜索…" : "没有搜索结果", fonts_->uiSmall(), body,
                         theme.panelMutedForeground, DWRITE_TEXT_ALIGNMENT_CENTER,
                         DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true);
        return;
    }
    context.pushClip(body);
    const float rowH = rowHeight();
    const int first = std::max(0, static_cast<int>(scrollSearch_ / rowH));
    const int visibleRows = static_cast<int>(body.height() / rowH) + 2;
    for (int i = 0; i < visibleRows; ++i) {
        const int index = first + i;
        if (index >= static_cast<int>(searchResults_.size())) break;
        const float top = body.top + static_cast<float>(index) * rowH - scrollSearch_;
        if (top + rowH < body.top || top > body.bottom) continue;
        const SearchResultRow& row = searchResults_[static_cast<std::size_t>(index)];
        const RectF rowRect{body.left, top, body.right - 10.0f, top + rowH};
        if (index == hoverRow_) context.fillRect(rowRect, theme.panelHoverBackground);
        if (row.fileHeader) {
            context.fillRect(rowRect, theme.panelHeaderBackground);
            context.drawText(row.file, fonts_->uiSmall(),
                             RectF::FromXYWH(body.left + 8.0f, top,
                                             std::max(20.0f, body.width() - 20.0f), rowH),
                             theme.panelForeground, DWRITE_TEXT_ALIGNMENT_LEADING,
                             DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true);
        } else {
            char prefix[64]{};
            std::snprintf(prefix, sizeof(prefix), "  %d:", row.line);
            context.drawText(prefix, fonts_->mono(fonts_->editorFontSizeDip() * 0.82f),
                             RectF::FromXYWH(body.left + 16.0f, top, 80.0f, rowH),
                             theme.panelMutedForeground, DWRITE_TEXT_ALIGNMENT_LEADING,
                             DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true);
            context.drawText(row.preview, fonts_->mono(fonts_->editorFontSizeDip() * 0.82f),
                             RectF::FromXYWH(body.left + 96.0f, top,
                                             std::max(20.0f, body.width() - 116.0f), rowH),
                             theme.panelForeground, DWRITE_TEXT_ALIGNMENT_LEADING,
                             DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true);
            regions_.push_back(HitRegion{rowRect, 400, static_cast<intptr_t>(index)});
        }
    }
    context.popClip();
    paintScrollbar(context, body, static_cast<float>(searchResults_.size()) * rowH);
}

void BuildPanel::paintScrollbar(D2DContext& context, const RectF& body, float contentHeight) {
    if (contentHeight <= body.height()) return;
    const Theme& theme = theme_->theme();
    float scroll = 0.0f;
    switch (activeTab_) {
        case Tab::Output: scroll = scrollOutput_; break;
        case Tab::Problems: scroll = scrollProblems_; break;
        case Tab::Search: scroll = scrollSearch_; break;
    }
    const float thumbHeight = std::max(20.0f, body.height() * body.height() / contentHeight);
    const float maxScroll = std::max(1.0f, contentHeight - body.height());
    const float thumbTop =
        body.top + (body.height() - thumbHeight) * std::clamp(scroll / maxScroll, 0.0f, 1.0f);
    context.fillRoundedRect(RectF::FromXYWH(body.right - 7.0f, thumbTop, 4.0f, thumbHeight), 2.0f,
                            theme.scrollbarThumb);
}

bool BuildPanel::onMouseMove(PointF point) {
    if (!contains(point)) {
        hoverRow_ = -1;
        return false;
    }
    const int previous = hoverRow_;
    hoverRow_ = -1;
    for (const auto& region : regions_) {
        if (region.rect.contains(point) && region.id == 300) {
            hoverRow_ = static_cast<int>(region.data);
            break;
        }
    }
    return hoverRow_ != previous;
}

int BuildPanel::hitTab(PointF point) const {
    for (int i = 0; i < 3; ++i) {
        if (tabRect(i).contains(point)) return i;
    }
    return -1;
}

bool BuildPanel::onMouseDown(PointF point, MouseButton button) {
    if (!contains(point)) return false;
    if (button != MouseButton::Left) return true;
    if (headerRect().contains(point)) {
        const int tab = hitTab(point);
        if (tab >= 0) {
            activeTab_ = static_cast<Tab>(tab);
            return true;
        }
        if (closeRect().contains(point)) {
            if (delegate_.onCloseRequested) delegate_.onCloseRequested();
            return true;
        }
        if (building_ && stopRect().contains(point)) {
            if (delegate_.onStopRequested) delegate_.onStopRequested();
            return true;
        }
        return true;
    }
    for (const auto& region : regions_) {
        if (!region.rect.contains(point)) continue;
        if (region.id == 300 && region.data >= 0 &&
            region.data < static_cast<intptr_t>(problems_.size())) {
            const ProblemRow& problem = problems_[static_cast<std::size_t>(region.data)];
            jumpTo(problem.file, problem.line, problem.column);
            return true;
        }
        if (region.id == 400 && region.data >= 0 &&
            region.data < static_cast<intptr_t>(searchResults_.size())) {
            const SearchResultRow& row = searchResults_[static_cast<std::size_t>(region.data)];
            if (!row.fileHeader) jumpTo(row.file, row.line, row.column);
            return true;
        }
    }
    return true;
}

bool BuildPanel::onMouseWheel(PointF point, float delta) {
    if (!contains(point)) return false;
    const float bodyHeight = std::max(1.0f, bounds_.bottom - bodyTop());
    const auto scroll = [&](float* value, float contentHeight) {
        *value -= delta * 3.0f * rowHeight();
        *value = std::clamp(*value, 0.0f, std::max(0.0f, contentHeight - bodyHeight));
    };
    switch (activeTab_) {
        case Tab::Output:
            scroll(&scrollOutput_, static_cast<float>(output_.size()) * rowHeight());
            outputStickToEnd_ = false;
            if (scrollOutput_ <= 0.0f) outputStickToEnd_ = true;
            break;
        case Tab::Problems:
            scroll(&scrollProblems_, static_cast<float>(problems_.size()) * rowHeight() * 1.25f);
            break;
        case Tab::Search:
            scroll(&scrollSearch_, static_cast<float>(searchResults_.size()) * rowHeight());
            break;
    }
    return true;
}

}  // namespace npide::ui
