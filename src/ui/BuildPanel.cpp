// SPDX-License-Identifier: MIT
// Build panel implementation (v1.1.0 GUI-PNL-03/04/05).
#include "ui/BuildPanel.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <string_view>

#include "core/Encoding.hpp"
#include "ui/D2DContext.hpp"
#include "ui/FontManager.hpp"
#include "ui/ImageAssets.hpp"
#include "ui/ThemeManager.hpp"

namespace npide::ui {
namespace {

constexpr std::size_t kMaxOutputLines = 20000;
constexpr float kRowHeight = 20.0f;
constexpr float kProblemRowHeight = 27.0f;
constexpr float kFilterBarHeight = 28.0f;
constexpr float kSearchSummaryHeight = 22.0f;
constexpr float kToolbarButton = 22.0f;
constexpr float kToolbarGap = 2.0f;

// Turns a build output line into a semantic colour.
D2D1_COLOR_F OutputColor(const Theme& theme, const std::string& text, bool isStderr) {
    const auto has = [&text](std::string_view needle) {
        if (needle.empty() || needle.size() > text.size()) return false;
        return std::search(text.begin(), text.end(), needle.begin(), needle.end(),
                           [](char a, char b) {
                               return static_cast<char>(std::tolower(static_cast<unsigned char>(a))) ==
                                      static_cast<char>(std::tolower(static_cast<unsigned char>(b)));
                           }) != text.end();
    };
    if (has("error") || has("错误") || has("失败") || has("fatal")) return theme.badgeError;
    if (has("warning") || has("警告")) return theme.badgeWarning;
    if (has("成功") || has("耗时") || has("完成") || has("succeeded") || has("built")) {
        return theme.info;
    }
    if (isStderr) return theme.badgeWarning;
    return theme.panelForeground;
}

// Removes ANSI/VT100 escape sequences (CSI, OSC, single-char escapes) so the
// compiler's colour output never leaks control bytes into the painted text.
std::string StripAnsiEscapes(std::string_view input) {
    std::string out;
    out.reserve(input.size());
    for (std::size_t i = 0; i < input.size();) {
        const unsigned char ch = static_cast<unsigned char>(input[i]);
        if (ch != 0x1B) {
            out.push_back(input[i]);
            ++i;
            continue;
        }
        ++i;
        if (i >= input.size()) break;
        const char kind = input[i];
        if (kind == '[') {  // CSI: ESC [ params... final
            ++i;
            while (i < input.size()) {
                const unsigned char c = static_cast<unsigned char>(input[i]);
                ++i;
                if (c >= 0x40 && c <= 0x7E) break;  // final byte
            }
        } else if (kind == ']') {  // OSC: ESC ] ... terminated by BEL or ST
            ++i;
            while (i < input.size()) {
                if (input[i] == 0x07) {
                    ++i;
                    break;
                }
                if (input[i] == 0x1B && i + 1 < input.size() && input[i + 1] == '\\') {
                    i += 2;
                    break;
                }
                ++i;
            }
        } else if (kind == 'P' || kind == 'X' || kind == '^' || kind == '_') {
            ++i;
            while (i < input.size()) {
                if (input[i] == 0x1B && i + 1 < input.size() && input[i + 1] == '\\') {
                    i += 2;
                    break;
                }
                ++i;
            }
        } else {
            ++i;  // two-character escape; skip the payload byte
        }
    }
    return out;
}

std::string_view FileNameOf(const std::string& path) {
    const std::size_t slash = path.find_last_of("\\/");
    return slash == std::string::npos ? std::string_view(path)
                                      : std::string_view(path).substr(slash + 1);
}

std::string_view DirectoryOf(const std::string& path) {
    const std::size_t slash = path.find_last_of("\\/");
    if (slash == std::string::npos) return {};
    return std::string_view(path).substr(0, slash);
}

bool EqualsAsciiIgnoreCase(char a, char b) {
    return std::tolower(static_cast<unsigned char>(a)) ==
           std::tolower(static_cast<unsigned char>(b));
}

// Byte offsets of `needle` inside `haystack` (ASCII case folding when asked).
std::vector<std::size_t> FindAllIgnoreCase(std::string_view haystack, std::string_view needle,
                                           bool caseSensitive) {
    std::vector<std::size_t> hits;
    if (needle.empty() || needle.size() > haystack.size()) return hits;
    for (std::size_t i = 0; i + needle.size() <= haystack.size();) {
        bool match = true;
        for (std::size_t k = 0; k < needle.size(); ++k) {
            const char a = haystack[i + k];
            const char b = needle[k];
            if (caseSensitive ? (a != b) : !EqualsAsciiIgnoreCase(a, b)) {
                match = false;
                break;
            }
        }
        if (match) {
            hits.push_back(i);
            i += needle.size();
        } else {
            ++i;
        }
    }
    return hits;
}

}  // namespace

void BuildPanel::initialize(FontManager* fonts, ThemeManager* theme, ImageAssets* icons) {
    fonts_ = fonts;
    theme_ = theme;
    icons_ = icons;
}

float BuildPanel::rowHeight() const { return kRowHeight; }
float BuildPanel::bodyTop() const { return bounds_.top + headerHeight(); }

float BuildPanel::contentTop() const {
    float top = bodyTop();
    if (activeTab_ == Tab::Problems) top += kFilterBarHeight;
    return top;
}

RectF BuildPanel::headerRect() const {
    return RectF::FromXYWH(bounds_.left, bounds_.top, bounds_.width(), headerHeight());
}

RectF BuildPanel::filterBarRect() const {
    return RectF::FromXYWH(bounds_.left, bodyTop(), bounds_.width(), kFilterBarHeight);
}

RectF BuildPanel::summaryRect() const {
    return RectF::FromXYWH(bounds_.left, bounds_.bottom - kSearchSummaryHeight, bounds_.width(),
                           kSearchSummaryHeight);
}

RectF BuildPanel::tabRect(int index) const {
    const char* labels[3] = {"输出", "问题", "搜索结果"};
    float x = bounds_.left + 6.0f;
    for (int i = 0; i < index; ++i) {
        const float width =
            fonts_->measureWidth(std::string_view(labels[i]), fonts_->uiSmall()) + 26.0f +
            (i == 1 ? 30.0f : (i == 2 ? 26.0f : 0.0f));
        x += width;
    }
    const float width = fonts_->measureWidth(std::string_view(labels[index]), fonts_->uiSmall()) +
                        26.0f +
                        (index == 1 ? 30.0f : (index == 2 ? 26.0f : 0.0f));
    return RectF::FromXYWH(x, bounds_.top + 3.0f, width, headerHeight() - 3.0f);
}

RectF BuildPanel::toolbarButtonRect(int slot) const {
    // Slots are counted from the right edge: 0 = close, 1 = maximize,
    // 2 = auto-scroll (output), 3 = copy all (output), 4 = clear (output),
    // 5 = clear-search (search), 6 = stop (output, wider, left of the icons).
    const float y = bounds_.top + (headerHeight() - kToolbarButton) * 0.5f;
    float x = bounds_.right - 6.0f - kToolbarButton;
    for (int i = 0; i < slot; ++i) x -= kToolbarButton + kToolbarGap;
    return RectF::FromXYWH(x, y, kToolbarButton, kToolbarButton);
}

RectF BuildPanel::closeRect() const { return toolbarButtonRect(0); }

RectF BuildPanel::stopRect() const {
    return RectF::FromXYWH(toolbarButtonRect(6).left - 54.0f, bounds_.top + 4.0f, 52.0f,
                           headerHeight() - 8.0f);
}

RectF BuildPanel::filterPillRect(int index) const {
    const RectF bar = filterBarRect();
    const float y = bar.top + 3.0f;
    const float height = bar.height() - 6.0f;
    float x = bar.left + 8.0f;
    char label[48]{};
    for (int i = 0; i < index; ++i) {
        switch (i) {
            case 0: std::snprintf(label, sizeof(label), "全部 %d", problemCount()); break;
            case 1: std::snprintf(label, sizeof(label), "错误 %d", errorCount()); break;
            default: std::snprintf(label, sizeof(label), "警告 %d", warningCount()); break;
        }
        x += fonts_->measureWidth(std::string_view(label), fonts_->uiSmall()) + 28.0f + 6.0f;
    }
    switch (index) {
        case 0: std::snprintf(label, sizeof(label), "全部 %d", problemCount()); break;
        case 1: std::snprintf(label, sizeof(label), "错误 %d", errorCount()); break;
        default: std::snprintf(label, sizeof(label), "警告 %d", warningCount()); break;
    }
    const float width = fonts_->measureWidth(std::string_view(label), fonts_->uiSmall()) + 28.0f;
    return RectF::FromXYWH(x, y, width, height);
}

int BuildPanel::filteredProblemCount() const { return static_cast<int>(problemView_.size()); }

const ProblemRow& BuildPanel::visibleProblem(int index) const {
    return problems_[static_cast<std::size_t>(problemView_[static_cast<std::size_t>(index)])];
}

void BuildPanel::rebuildProblemView() {
    problemView_.clear();
    problemView_.reserve(problems_.size());
    for (std::size_t i = 0; i < problems_.size(); ++i) {
        switch (problemFilter_) {
            case ProblemFilter::Errors:
                if (problems_[i].severity != Severity::Error) continue;
                break;
            case ProblemFilter::Warnings:
                if (problems_[i].severity != Severity::Warning) continue;
                break;
            case ProblemFilter::All:
            default: break;
        }
        problemView_.push_back(static_cast<int>(i));
    }
    if (selectedProblem_ >= static_cast<int>(problemView_.size())) {
        selectedProblem_ = static_cast<int>(problemView_.size()) - 1;
    }
    const float viewHeight = std::max(1.0f, bounds_.bottom - contentTop());
    const float content = static_cast<float>(problemView_.size()) * kProblemRowHeight;
    scrollProblems_ = std::clamp(scrollProblems_, 0.0f, std::max(0.0f, content - viewHeight));
}

void BuildPanel::rebuildSearchView() {
    searchView_.clear();
    searchFileCounts_.clear();
    // Count the match rows belonging to each file header (in arrival order).
    std::string currentFile;
    for (std::size_t i = 0; i < searchResults_.size(); ++i) {
        const SearchResultRow& row = searchResults_[i];
        if (row.fileHeader) {
            currentFile = row.file;
            searchFileCounts_.try_emplace(currentFile, 0);
        } else if (!currentFile.empty()) {
            ++searchFileCounts_[currentFile];
        }
    }
    currentFile.clear();
    bool collapsed = false;
    for (std::size_t i = 0; i < searchResults_.size(); ++i) {
        const SearchResultRow& row = searchResults_[i];
        if (row.fileHeader) {
            currentFile = row.file;
            const auto it = searchCollapsed_.find(currentFile);
            collapsed = it != searchCollapsed_.end() && it->second;
            searchView_.push_back(static_cast<int>(i));
            continue;
        }
        if (collapsed) continue;
        searchView_.push_back(static_cast<int>(i));
    }
    if (selectedSearch_ >= static_cast<int>(searchView_.size())) {
        selectedSearch_ = static_cast<int>(searchView_.size()) - 1;
    }
    const float viewHeight =
        std::max(1.0f, bounds_.bottom - contentTop() - kSearchSummaryHeight);
    const float content = static_cast<float>(searchView_.size()) * rowHeight();
    scrollSearch_ = std::clamp(scrollSearch_, 0.0f, std::max(0.0f, content - viewHeight));
}

void BuildPanel::setTab(Tab tab) {
    if (activeTab_ == tab) return;
    activeTab_ = tab;
    if (tab == Tab::Problems) rebuildProblemView();
    if (tab == Tab::Search) rebuildSearchView();
}

void BuildPanel::appendOutput(std::string line, bool isStderr) {
    if (line.empty()) return;
    if (output_.size() >= kMaxOutputLines) {
        output_.erase(output_.begin(), output_.begin() + 2000);
    }
    std::string cleaned = StripAnsiEscapes(line);
    for (char& ch : cleaned) {
        if (ch == '\0') ch = ' ';
    }
    while (!cleaned.empty() && (cleaned.back() == '\r' || cleaned.back() == '\n')) {
        cleaned.pop_back();
    }
    if (cleaned.empty()) return;
    output_.push_back(OutputLine{std::move(cleaned), isStderr});
    if (outputStickToEnd_) scrollToOutputEnd();
}

void BuildPanel::scrollToOutputEnd() {
    const float viewHeight = std::max(1.0f, bounds_.bottom - contentTop());
    const float contentHeight = static_cast<float>(output_.size()) * rowHeight();
    scrollOutput_ = std::max(0.0f, contentHeight - viewHeight);
    outputStickToEnd_ = true;
}

void BuildPanel::setOutputAutoScroll(bool enabled) {
    outputStickToEnd_ = enabled;
    if (enabled) scrollToOutputEnd();
}

void BuildPanel::copyAllToClipboard() {
    std::string text;
    switch (activeTab_) {
        case Tab::Output:
            for (const auto& line : output_) {
                text += line.text;
                text.push_back('\r');
                text.push_back('\n');
            }
            break;
        case Tab::Problems:
            for (const auto& problem : problems_) {
                if (!problem.raw.empty()) {
                    text += problem.raw;
                } else {
                    text += problem.file + ":" + std::to_string(problem.line) +
                            (problem.column > 0 ? ":" + std::to_string(problem.column) : "") + " " +
                            problem.message;
                }
                text.push_back('\r');
                text.push_back('\n');
            }
            break;
        case Tab::Search:
            for (const auto& row : searchResults_) {
                if (row.fileHeader) {
                    text += row.file;
                } else {
                    text += "  " + std::to_string(row.line) + ": " + row.preview;
                }
                text.push_back('\r');
                text.push_back('\n');
            }
            break;
    }
    if (text.empty()) return;
    const std::wstring wide = Utf8ToWide(text);
    if (!::OpenClipboard(nullptr)) return;
    ::EmptyClipboard();
    const std::size_t bytes = (wide.size() + 1) * sizeof(wchar_t);
    HGLOBAL memory = ::GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (memory != nullptr) {
        void* target = ::GlobalLock(memory);
        if (target != nullptr) {
            std::memcpy(target, wide.c_str(), bytes);
            ::GlobalUnlock(memory);
            if (::SetClipboardData(CF_UNICODETEXT, memory) == nullptr) ::GlobalFree(memory);
        } else {
            ::GlobalFree(memory);
        }
    }
    ::CloseClipboard();
}

void BuildPanel::clearOutput() {
    output_.clear();
    scrollOutput_ = 0.0f;
    outputStickToEnd_ = true;
}

void BuildPanel::setProblems(std::vector<ProblemRow> problems) {
    problems_ = std::move(problems);
    scrollProblems_ = 0.0f;
    selectedProblem_ = -1;
    rebuildProblemView();
}

void BuildPanel::addProblem(ProblemRow problem) {
    problems_.push_back(std::move(problem));
    rebuildProblemView();
}

void BuildPanel::clearProblems() {
    problems_.clear();
    problemView_.clear();
    scrollProblems_ = 0.0f;
    selectedProblem_ = -1;
}

void BuildPanel::setProblemFilter(ProblemFilter filter) {
    if (problemFilter_ == filter) return;
    problemFilter_ = filter;
    selectedProblem_ = -1;
    scrollProblems_ = 0.0f;
    rebuildProblemView();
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
    rebuildSearchView();
}

void BuildPanel::clearSearchResults() {
    searchResults_.clear();
    searchView_.clear();
    searchFileCounts_.clear();
    searchCollapsed_.clear();
    scrollSearch_ = 0.0f;
    selectedSearch_ = -1;
    searching_ = false;
}

void BuildPanel::setSearchQuery(std::string query, bool caseSensitive) {
    searchQuery_ = std::move(query);
    searchCaseSensitive_ = caseSensitive;
}

void BuildPanel::setBuilding(bool building) {
    building_ = building;
    if (building && activeTab_ == Tab::Output) outputStickToEnd_ = true;
}

void BuildPanel::setKeyboardFocus(bool focused) {
    keyboardFocus_ = focused;
    if (focused) {
        if (activeTab_ == Tab::Problems && selectedProblem_ < 0 && !problemView_.empty()) {
            selectedProblem_ = 0;
        }
        if (activeTab_ == Tab::Search && selectedSearch_ < 0 && !searchView_.empty()) {
            selectedSearch_ = 0;
        }
    }
}

bool BuildPanel::handleKeyDown(WPARAM wParam) {
    if (!visible_ || !keyboardFocus_) return false;
    const bool problems = activeTab_ == Tab::Problems;
    const bool search = activeTab_ == Tab::Search;
    if (!problems && !search) return false;
    const float viewHeight =
        problems ? std::max(1.0f, bounds_.bottom - contentTop())
                 : std::max(1.0f, bounds_.bottom - contentTop() - kSearchSummaryHeight);
    const int rowHeightPx = static_cast<int>(problems ? kProblemRowHeight : rowHeight());
    const int page = std::max(1, static_cast<int>(viewHeight / static_cast<float>(rowHeightPx)));
    int* selected = problems ? &selectedProblem_ : &selectedSearch_;
    const int count = problems ? static_cast<int>(problemView_.size())
                               : static_cast<int>(searchView_.size());
    float* scroll = problems ? &scrollProblems_ : &scrollSearch_;
    switch (wParam) {
        case VK_UP:
            *selected = std::max(0, *selected - 1);
            break;
        case VK_DOWN:
            *selected = std::min(count - 1, *selected + 1);
            break;
        case VK_PRIOR:
            *selected = std::max(0, *selected - page);
            break;
        case VK_NEXT:
            *selected = std::min(count - 1, *selected + page);
            break;
        case VK_HOME:
            *selected = 0;
            break;
        case VK_END:
            *selected = count - 1;
            break;
        case VK_RETURN: {
            if (*selected < 0) return true;
            if (problems) {
                const ProblemRow& problem = visibleProblem(*selected);
                jumpTo(problem.file, problem.line, problem.column);
            } else {
                const int index = searchView_[static_cast<std::size_t>(*selected)];
                const SearchResultRow& row = searchResults_[static_cast<std::size_t>(index)];
                if (!row.fileHeader) jumpTo(row.file, row.line, row.column);
            }
            return true;
        }
        default:
            return false;
    }
    if (*selected < 0) return true;
    // Keep the keyboard selection inside the viewport.
    const float top = static_cast<float>(*selected) * static_cast<float>(rowHeightPx);
    if (top < *scroll) *scroll = top;
    if (top + static_cast<float>(rowHeightPx) > *scroll + viewHeight) {
        *scroll = top + static_cast<float>(rowHeightPx) - viewHeight;
    }
    return true;
}

void BuildPanel::jumpTo(const std::string& file, int line, int column) {
    if (delegate_.onOpenLocation) delegate_.onOpenLocation(file, line, column);
}

void BuildPanel::paintToolbarButton(D2DContext& context, int slot, const char* label,
                                   bool active) {
    const Theme& theme = theme_->theme();
    const RectF rect = toolbarButtonRect(slot);
    if (hoverRegion_ == 200 + slot) {
        context.fillRoundedRect(rect, 4.0f, theme.panelHoverBackground);
    }
    if (label != nullptr) {
        context.drawText(label, fonts_->uiSmall(), rect,
                         active ? theme.accent : theme.panelMutedForeground,
                         DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false,
                         true);
    }
    regions_.push_back(HitRegion{rect, 200 + slot, 0});
}

void BuildPanel::paintHeader(D2DContext& context) {
    const Theme& theme = theme_->theme();
    const RectF header = headerRect();
    context.fillRect(header, theme.panelHeaderBackground);

    const char* labels[3] = {"输出", "问题", "搜索结果"};
    for (int i = 0; i < 3; ++i) {
        const RectF rect = tabRect(i);
        const bool active = static_cast<int>(activeTab_) == i;
        if (active) {
            context.fillRoundedRect(rect, 5.0f, theme.panelBackground);
            context.fillRoundedRect(
                RectF::FromXYWH(rect.left + 8.0f, rect.bottom - 2.5f, rect.width() - 16.0f, 2.0f),
                1.0f, theme.accent);
        } else if (hoverRegion_ == 100 + i) {
            context.fillRoundedRect(rect, 5.0f, theme.panelHoverBackground);
        }
        const D2D1_COLOR_F color = active ? theme.panelTabActiveForeground
                                          : theme.panelTabInactiveForeground;
        const float textWidth = fonts_->measureWidth(std::string_view(labels[i]), fonts_->uiSmall());
        context.drawText(std::string_view(labels[i]), fonts_->uiSmall(),
                         RectF::FromXYWH(rect.left + 10.0f, rect.top, textWidth, rect.height()),
                         color, DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER,
                         false, true);
        // Count capsule: problems show severity-coloured dot, search shows the
        // number of matched files (GUI-PNL-04/05).
        int count = 0;
        D2D1_COLOR_F dotColor = theme.panelMutedForeground;
        if (i == 1) {
            count = problemCount();
            dotColor = errorCount() > 0 ? theme.badgeError : theme.badgeWarning;
        } else if (i == 2) {
            count = static_cast<int>(searchFileCounts_.size());
            dotColor = theme.accent;
        }
        if (count > 0) {
            const std::string countText = std::to_string(count);
            const float capsuleWidth =
                fonts_->measureWidth(std::string_view(countText), fonts_->uiSmall()) + 14.0f;
            const RectF capsule = RectF::FromXYWH(rect.right - capsuleWidth - 6.0f,
                                                  rect.top + (rect.height() - 16.0f) * 0.5f,
                                                  capsuleWidth, 16.0f);
            if (i == 0) {
                context.drawText(std::string_view(countText), fonts_->uiSmall(), capsule,
                                 theme.panelMutedForeground, DWRITE_TEXT_ALIGNMENT_CENTER,
                                 DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true);
            } else {
                context.fillRoundedRect(capsule, 8.0f, WithAlpha(dotColor, 0.16f));
                context.fillCircle({capsule.left + 7.0f, capsule.center().y}, 2.5f, dotColor);
                context.drawText(
                    std::string_view(countText), fonts_->uiSmall(),
                    RectF::FromXYWH(capsule.left + 11.0f, capsule.top, capsule.width() - 13.0f,
                                    capsule.height()),
                    active ? theme.panelTabActiveForeground : theme.panelTabInactiveForeground,
                    DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true);
            }
        }
        regions_.push_back(HitRegion{rect, 100 + i, 0});
    }

    // ---- right toolbar ----------------------------------------------------
    paintToolbarButton(context, 0, nullptr, false);
    icons_->draw(context, IconId::Close, toolbarButtonRect(0).inset(4.0f),
                 theme.panelMutedForeground);
    if (hoverRegion_ == 201) {
        context.fillRoundedRect(toolbarButtonRect(1), 4.0f, theme.panelHoverBackground);
    }
    icons_->draw(context, maximized_ ? IconId::Restore : IconId::Maximize,
                 toolbarButtonRect(1).inset(4.0f), theme.panelMutedForeground);
    regions_.push_back(HitRegion{toolbarButtonRect(1), 201, 0});
    if (activeTab_ == Tab::Output) {
        // Toolbar: auto-scroll lock / copy all / clear (ImageAssets vector icons).
        for (const auto& [slot, icon, active] :
             {std::tuple<int, IconId, bool>{2, IconId::Lock, !outputStickToEnd_},
              std::tuple<int, IconId, bool>{3, IconId::Copy, false},
              std::tuple<int, IconId, bool>{4, IconId::Clear, false}}) {
            const RectF rect = toolbarButtonRect(slot);
            if (hoverRegion_ == 200 + slot) {
                context.fillRoundedRect(rect, 4.0f, theme.panelHoverBackground);
            }
            icons_->draw(context, icon, rect.inset(4.0f),
                         active ? theme.accent : theme.panelMutedForeground);
            regions_.push_back(HitRegion{rect, 200 + slot, 0});
        }
        if (building_) {
            const RectF stop = stopRect();
            if (hoverRegion_ == 206) context.fillRoundedRect(stop, 4.0f, theme.panelHoverBackground);
            context.fillRoundedRect(stop, 4.0f, WithAlpha(theme.badgeError, 0.14f));
            icons_->draw(context, IconId::Stop,
                         RectF::FromXYWH(stop.left + 6.0f, stop.top + 5.0f, 12.0f, 12.0f),
                         theme.badgeError);
            context.drawText("停止", fonts_->uiSmall(),
                             RectF::FromXYWH(stop.left + 21.0f, stop.top, stop.width() - 24.0f,
                                             stop.height()),
                             theme.badgeError, DWRITE_TEXT_ALIGNMENT_LEADING,
                             DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true);
            regions_.push_back(HitRegion{stop, 206, 0});
        }
    } else if (activeTab_ == Tab::Search) {
        const RectF rect = toolbarButtonRect(5);
        if (hoverRegion_ == 205) {
            context.fillRoundedRect(rect, 4.0f, theme.panelHoverBackground);
        }
        icons_->draw(context, IconId::Copy, rect.inset(4.0f), theme.panelMutedForeground);
        regions_.push_back(HitRegion{rect, 205, 0});
    }

    // ---- banner / build status badge -------------------------------------
    if (!banner_.empty() || building_) {
        float right = activeTab_ == Tab::Output
                          ? (building_ ? stopRect().left - 8.0f : toolbarButtonRect(4).left - 8.0f)
                          : toolbarButtonRect(1).left - 8.0f;
        const float left = std::min(right - 60.0f, tabRect(2).right + 10.0f);
        if (right - left > 80.0f) {
            const bool hasBanner = !banner_.empty();
            const std::string text =
                hasBanner ? banner_ : (building_ ? "正在构建…" : std::string());
            const RectF badge = RectF::FromXYWH(left, bounds_.top + 8.0f, 16.0f, 16.0f);
            if (building_ && (::GetTickCount64() / 400) % 2 == 0) {
                context.fillCircle(badge.center(), 4.0f, theme.accent);
            } else {
                icons_->draw(context, IconId::Toolchain, badge, theme.panelMutedForeground);
            }
            context.drawTextEllipsis(
                text, fonts_->uiSmall(),
                RectF::FromXYWH(left + 20.0f, bounds_.top, std::max(20.0f, right - left - 24.0f),
                                headerHeight()),
                theme.panelMutedForeground, DWRITE_TEXT_ALIGNMENT_LEADING,
                DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        }
    }
    context.drawLine({bounds_.left, header.bottom - 0.5f}, {bounds_.right, header.bottom - 0.5f},
                     theme.panelBorder, 1.0f);
}

void BuildPanel::paint(D2DContext& context) {
    if (!visible_ || bounds_.empty() || fonts_ == nullptr) return;
    const Theme& theme = theme_->theme();
    context.fillRect(bounds_, theme.panelBackground);
    context.drawLine({bounds_.left, bounds_.top + 0.5f}, {bounds_.right, bounds_.top + 0.5f},
                     theme.panelBorder, 1.0f);
    regions_.clear();
    paintHeader(context);

    switch (activeTab_) {
        case Tab::Output:
            paintOutput(context, RectF{bounds_.left, contentTop(), bounds_.right, bounds_.bottom});
            break;
        case Tab::Problems:
            paintFilters(context);
            paintProblems(context,
                          RectF{bounds_.left, contentTop(), bounds_.right, bounds_.bottom});
            break;
        case Tab::Search:
            paintSearch(context, RectF{bounds_.left, contentTop(), bounds_.right,
                                        bounds_.bottom - kSearchSummaryHeight});
            paintSearchSummary(context);
            break;
    }
}

void BuildPanel::paintOutput(D2DContext& context, const RectF& body) {
    const Theme& theme = theme_->theme();
    scrollOutput_ = std::clamp(
        scrollOutput_, 0.0f,
        std::max(0.0f, static_cast<float>(output_.size()) * rowHeight() - body.height()));
    context.pushClip(body);
    const float rowH = rowHeight();
    const int first = std::max(0, static_cast<int>(scrollOutput_ / rowH));
    const int visibleRows = static_cast<int>(body.height() / rowH) + 2;
    IDWriteTextFormat* mono = fonts_->mono(fonts_->editorFontSizeDip() * 0.86f);
    for (int i = 0; i < visibleRows; ++i) {
        const int index = first + i;
        if (index >= static_cast<int>(output_.size())) break;
        const float top = body.top + static_cast<float>(index) * rowH - scrollOutput_;
        if (top + rowH < body.top || top > body.bottom) continue;
        const OutputLine& line = output_[static_cast<std::size_t>(index)];
        if (index % 2 == 1) {
            context.fillRect(RectF::FromXYWH(body.left, top, body.width(), rowH),
                             WithAlpha(theme.panelForeground, 0.025f));
        }
        context.drawText(line.text, mono,
                         RectF::FromXYWH(body.left + 10.0f, top,
                                         std::max(10.0f, body.width() - 22.0f), rowH),
                         OutputColor(theme, line.text, line.isStderr),
                         DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false,
                         true);
    }
    context.popClip();
    paintScrollbar(context, body, static_cast<float>(output_.size()) * rowH);
}

void BuildPanel::paintFilters(D2DContext& context) {
    const Theme& theme = theme_->theme();
    const RectF bar = filterBarRect();
    context.fillRect(bar, theme.panelBackground);
    for (int i = 0; i < 3; ++i) {
        const RectF pill = filterPillRect(i);
        const bool active = static_cast<int>(problemFilter_) == i;
        if (active) {
            context.fillRoundedRect(pill, pill.height() * 0.5f, theme.accent);
        } else if (hoverRegion_ == 210 + i) {
            context.fillRoundedRect(pill, pill.height() * 0.5f, theme.panelHoverBackground);
        } else {
            context.fillRoundedRect(pill, pill.height() * 0.5f, theme.controlBackground);
            context.strokeRoundedRect(pill, pill.height() * 0.5f, theme.controlBorder, 1.0f);
        }
        struct Pill {
            const char* label;
            int count;
            D2D1_COLOR_F dot;
        };
        char label[48]{};
        int count = 0;
        D2D1_COLOR_F dot = theme.panelMutedForeground;
        switch (i) {
            case 0:
                count = problemCount();
                dot = theme.panelMutedForeground;
                std::snprintf(label, sizeof(label), "全部 %d", count);
                break;
            case 1:
                count = errorCount();
                dot = theme.badgeError;
                std::snprintf(label, sizeof(label), "错误 %d", count);
                break;
            default:
                count = warningCount();
                dot = theme.badgeWarning;
                std::snprintf(label, sizeof(label), "警告 %d", count);
                break;
        }
        const D2D1_COLOR_F textColor = active ? theme.accentForeground : theme.panelForeground;
        context.drawText(std::string_view(label), fonts_->uiSmall(),
                         RectF::FromXYWH(pill.left + 15.0f, pill.top, pill.width() - 17.0f,
                                         pill.height()),
                         textColor, DWRITE_TEXT_ALIGNMENT_LEADING,
                         DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true);
        context.fillCircle({pill.left + 8.0f, pill.center().y}, 2.5f,
                           active ? theme.accentForeground : dot);
        regions_.push_back(HitRegion{pill, 210 + i, 0});
    }
}

void BuildPanel::paintProblems(D2DContext& context, const RectF& body) {
    const Theme& theme = theme_->theme();
    if (problemView_.empty()) {
        const char* message = problems_.empty() ? "没有编译问题" : "没有符合筛选条件的问题";
        context.drawText(message, fonts_->uiSmall(), body, theme.panelMutedForeground,
                         DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false,
                         true);
        return;
    }
    scrollProblems_ = std::clamp(
        scrollProblems_, 0.0f,
        std::max(0.0f, static_cast<float>(problemView_.size()) * kProblemRowHeight - body.height()));
    context.pushClip(body);
    IDWriteTextFormat* mono = fonts_->mono(fonts_->editorFontSizeDip() * 0.82f);
    IDWriteTextFormat* uiSmall = fonts_->uiSmall();
    const float rowH = kProblemRowHeight;
    const int first = std::max(0, static_cast<int>(scrollProblems_ / rowH));
    const int visibleRows = static_cast<int>(body.height() / rowH) + 2;
    for (int i = 0; i < visibleRows; ++i) {
        const int index = first + i;
        if (index >= filteredProblemCount()) break;
        const float top = body.top + static_cast<float>(index) * rowH - scrollProblems_;
        if (top + rowH < body.top || top > body.bottom) continue;
        const ProblemRow& problem = visibleProblem(index);
        const RectF rowRect{body.left, top, body.right - 8.0f, top + rowH};
        const bool selected = keyboardFocus_ && index == selectedProblem_;
        if (selected) {
            context.fillRoundedRect(rowRect.inset(2.0f, 1.0f), 4.0f, theme.panelSelectionBackground);
        } else if (index == hoverRow_) {
            context.fillRoundedRect(rowRect.inset(2.0f, 1.0f), 4.0f, theme.panelHoverBackground);
        }
        const bool error = problem.severity == Severity::Error;
        icons_->draw(context, error ? IconId::Error : IconId::Warning,
                     RectF::FromXYWH(body.left + 8.0f, top + rowH * 0.5f - 6.0f, 12.0f, 12.0f),
                     error ? theme.badgeError : theme.badgeWarning);
        float left = body.left + 26.0f;
        // Monospace error-code capsule.
        if (!problem.code.empty()) {
            const float textWidth = fonts_->measureWidth(problem.code, mono);
            const RectF capsule =
                RectF::FromXYWH(left, top + (rowH - 16.0f) * 0.5f, textWidth + 10.0f, 16.0f);
            context.fillRoundedRect(capsule, 3.0f,
                                    WithAlpha(error ? theme.badgeError : theme.badgeWarning, 0.14f));
            context.drawText(problem.code, mono, capsule,
                             error ? theme.badgeError : theme.badgeWarning,
                             DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER,
                             false, true);
            left = capsule.right + 8.0f;
        }
        // Right-aligned location capsule "file:line:col".
        char location[512]{};
        std::snprintf(location, sizeof(location), "%s:%d:%d", std::string(FileNameOf(problem.file)).c_str(),
                      problem.line, problem.column > 0 ? problem.column : 1);
        const float locationWidth = std::min(260.0f, fonts_->measureWidth(location, mono) + 18.0f);
        const RectF locationCapsule =
            RectF::FromXYWH(rowRect.right - locationWidth - 4.0f, top + (rowH - 16.0f) * 0.5f,
                            locationWidth, 16.0f);
        context.fillRoundedRect(locationCapsule, 3.0f, WithAlpha(theme.panelMutedForeground, 0.10f));
        // UI-R5-02: draw the short, already measured FileNameOf:line:col text so
        // the capsule never truncates the filename behind an absolute path.
        context.drawTextEllipsis(std::string_view(location), mono,
                                 RectF::FromXYWH(locationCapsule.left + 6.0f, locationCapsule.top,
                                                 locationCapsule.width() - 8.0f,
                                                 locationCapsule.height()),
                                 theme.panelMutedForeground, DWRITE_TEXT_ALIGNMENT_TRAILING,
                                 DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        // Summary message.
        const float messageWidth = std::max(20.0f, locationCapsule.left - left - 8.0f);
        context.drawTextEllipsis(problem.message, uiSmall,
                                 RectF::FromXYWH(left, top, messageWidth, rowH),
                                 theme.panelForeground, DWRITE_TEXT_ALIGNMENT_LEADING,
                                 DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        regions_.push_back(HitRegion{rowRect, 300, static_cast<intptr_t>(index)});
    }
    context.popClip();
    paintScrollbar(context, body, static_cast<float>(problemView_.size()) * rowH);
}

void BuildPanel::paintSearch(D2DContext& context, const RectF& body) {
    const Theme& theme = theme_->theme();
    if (searchView_.empty()) {
        context.drawText(searching_ ? "正在搜索…" : "没有搜索结果", fonts_->uiSmall(), body,
                         theme.panelMutedForeground, DWRITE_TEXT_ALIGNMENT_CENTER,
                         DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true);
        return;
    }
    scrollProblems_ = std::clamp(
        scrollProblems_, 0.0f,
        std::max(0.0f, static_cast<float>(problemView_.size()) * kProblemRowHeight - body.height()));
    scrollSearch_ = std::clamp(
        scrollSearch_, 0.0f,
        std::max(0.0f, static_cast<float>(searchView_.size()) * rowHeight() - body.height()));
    context.pushClip(body);
    IDWriteTextFormat* mono = fonts_->mono(fonts_->editorFontSizeDip() * 0.82f);
    IDWriteTextFormat* uiSmall = fonts_->uiSmall();
    const float rowH = rowHeight();
    const int first = std::max(0, static_cast<int>(scrollSearch_ / rowH));
    const int visibleRows = static_cast<int>(body.height() / rowH) + 2;
    for (int i = 0; i < visibleRows; ++i) {
        const int viewIndex = first + i;
        if (viewIndex >= static_cast<int>(searchView_.size())) break;
        const float top = body.top + static_cast<float>(viewIndex) * rowH - scrollSearch_;
        if (top + rowH < body.top || top > body.bottom) continue;
        const SearchResultRow& row =
            searchResults_[static_cast<std::size_t>(searchView_[static_cast<std::size_t>(viewIndex)])];
        const RectF rowRect{body.left, top, body.right - 8.0f, top + rowH};
        if (!row.fileHeader && (keyboardFocus_ && viewIndex == selectedSearch_)) {
            context.fillRoundedRect(rowRect.inset(2.0f, 1.0f), 4.0f, theme.panelSelectionBackground);
        } else if (viewIndex == hoverRow_) {
            context.fillRoundedRect(rowRect.inset(2.0f, 1.0f), 4.0f, theme.panelHoverBackground);
        }
        if (row.fileHeader) {
            // ---- file group header -------------------------------------
            const auto collapsedIt = searchCollapsed_.find(row.file);
            const bool collapsed = collapsedIt != searchCollapsed_.end() && collapsedIt->second;
            const float indent = 8.0f;
            icons_->draw(context, collapsed ? IconId::ChevronRight : IconId::ChevronDown,
                         RectF::FromXYWH(body.left + indent, top + rowH * 0.5f - 5.0f, 10.0f, 10.0f),
                         theme.panelMutedForeground);
            icons_->draw(context, IconId::FileCode,
                         RectF::FromXYWH(body.left + indent + 14.0f, top + rowH * 0.5f - 6.0f,
                                         12.0f, 12.0f),
                         theme.accent);
            const std::string_view fileName = FileNameOf(row.file);
            const float fileNameWidth =
                std::min(fonts_->measureWidth(fileName, uiSmall), body.width() * 0.45f);
            context.drawTextEllipsis(
                fileName, uiSmall,
                RectF::FromXYWH(body.left + indent + 31.0f, top, fileNameWidth + 2.0f, rowH),
                theme.panelForeground, DWRITE_TEXT_ALIGNMENT_LEADING,
                DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            const std::string_view directory = DirectoryOf(row.file);
            const float directoryLeft = body.left + indent + 35.0f + fileNameWidth;
            if (!directory.empty() && directoryLeft < body.right - 90.0f) {
                context.drawTextEllipsis(
                    directory, uiSmall,
                    RectF::FromXYWH(directoryLeft, top, std::max(10.0f, body.right - 90.0f -
                                                                           directoryLeft),
                                    rowH),
                    theme.panelMutedForeground, DWRITE_TEXT_ALIGNMENT_LEADING,
                    DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            }
            // Hit-count capsule.
            const auto countIt = searchFileCounts_.find(row.file);
            const int hits = countIt != searchFileCounts_.end() ? countIt->second : 0;
            if (hits > 0) {
                const std::string hitsText = std::to_string(hits);
                const float width = fonts_->measureWidth(hitsText, uiSmall) + 16.0f;
                const RectF capsule =
                    RectF::FromXYWH(body.right - width - 14.0f, top + (rowH - 16.0f) * 0.5f, width,
                                    16.0f);
                context.fillRoundedRect(capsule, 8.0f, WithAlpha(theme.accent, 0.16f));
                context.drawText(hitsText, uiSmall, capsule, theme.accent,
                                 DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER,
                                 false, true);
            }
        } else {
            // ---- match preview row with keyword highlight --------------
            char prefix[32]{};
            std::snprintf(prefix, sizeof(prefix), "%d", row.line);
            context.drawText(std::string_view(prefix), mono,
                             RectF::FromXYWH(body.left + 34.0f, top, 44.0f, rowH),
                             theme.panelMutedForeground, DWRITE_TEXT_ALIGNMENT_TRAILING,
                             DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true);
            const float previewLeft = body.left + 84.0f;
            const float previewWidth = std::max(10.0f, body.right - previewLeft - 14.0f);
            const RectF previewRect = RectF::FromXYWH(previewLeft, top, previewWidth, rowH);
            context.pushClip(previewRect);
            const std::vector<std::size_t> hits =
                FindAllIgnoreCase(row.preview, searchQuery_, searchCaseSensitive_);
            float x = previewLeft;
            std::size_t consumed = 0;
            for (const std::size_t hit : hits) {
                if (hit < consumed) continue;
                const std::string_view before =
                    std::string_view(row.preview).substr(consumed, hit - consumed);
                const float beforeWidth = fonts_->measureWidth(before, mono);
                if (beforeWidth > 0.0f) {
                    context.drawText(before, mono, RectF::FromXYWH(x, top, beforeWidth + 2.0f, rowH),
                                     theme.panelForeground, DWRITE_TEXT_ALIGNMENT_LEADING,
                                     DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true);
                    x += beforeWidth;
                }
                const std::size_t length = std::min(searchQuery_.size(), row.preview.size() - hit);
                const std::string_view match = std::string_view(row.preview).substr(hit, length);
                const float matchWidth = fonts_->measureWidth(match, mono);
                context.fillRect(RectF::FromXYWH(x - 1.0f, top + 2.0f, matchWidth + 2.0f, rowH - 4.0f),
                                 WithAlpha(theme.code.findMatchBackground, 0.85f));
                context.drawText(match, mono, RectF::FromXYWH(x, top, matchWidth + 2.0f, rowH),
                                 theme.panelForeground, DWRITE_TEXT_ALIGNMENT_LEADING,
                                 DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true);
                x += matchWidth;
                consumed = hit + length;
                if (x > previewRect.right) break;
            }
            if (x <= previewRect.right && consumed < row.preview.size()) {
                const std::string_view rest = std::string_view(row.preview).substr(consumed);
                context.drawText(rest, mono,
                                 RectF::FromXYWH(x, top, std::max(1.0f, previewRect.right - x), rowH),
                                 theme.panelForeground, DWRITE_TEXT_ALIGNMENT_LEADING,
                                 DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true);
            }
            context.popClip();
        }
        regions_.push_back(HitRegion{rowRect, 400, static_cast<intptr_t>(viewIndex)});
    }
    context.popClip();
    paintScrollbar(context, body, static_cast<float>(searchView_.size()) * rowH);
}

void BuildPanel::paintSearchSummary(D2DContext& context) {
    const Theme& theme = theme_->theme();
    const RectF bar = summaryRect();
    context.drawLine({bar.left, bar.top + 0.5f}, {bar.right, bar.top + 0.5f}, theme.panelBorder,
                     1.0f);
    int files = 0;
    int hits = 0;
    for (const auto& row : searchResults_) {
        if (row.fileHeader) {
            ++files;
        } else {
            ++hits;
        }
    }
    char summary[160]{};
    if (searching_) {
        std::snprintf(summary, sizeof(summary), "正在搜索… 已找到 %d 个文件 %d 处匹配", files, hits);
    } else {
        std::snprintf(summary, sizeof(summary), "%d 个文件共 %d 处匹配", files, hits);
    }
    context.drawText(std::string_view(summary), fonts_->uiSmall(), bar, theme.panelMutedForeground,
                     DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true);
}

void BuildPanel::paintScrollbar(D2DContext& context, const RectF& body, float contentHeight) {
    if (contentHeight <= body.height() + 1.0f) return;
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
    const bool hot = hoverRow_ >= 0;
    const float width = hot ? 6.0f : 4.0f;
    context.fillRoundedRect(
        RectF::FromXYWH(body.right - width - 3.0f, thumbTop, width, thumbHeight), width * 0.5f,
        WithAlpha(theme.scrollbarThumb, hot ? 1.0f : 0.65f));
}

bool BuildPanel::onMouseMove(PointF point) {
    if (!contains(point)) {
        const bool changed = hoverRow_ != -1 || hoverRegion_ != 0;
        hoverRow_ = -1;
        hoverRegion_ = 0;
        return changed;
    }
    int previousRegion = hoverRegion_;
    int previousRow = hoverRow_;
    hoverRegion_ = 0;
    hoverRow_ = -1;
    for (const auto& region : regions_) {
        if (!region.rect.contains(point)) continue;
        if (region.id == 300 || region.id == 400) {
            hoverRow_ = static_cast<int>(region.data);
        } else {
            hoverRegion_ = region.id;
        }
        break;
    }
    return hoverRow_ != previousRow || hoverRegion_ != previousRegion;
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
            setTab(static_cast<Tab>(tab));
            return true;
        }
        if (toolbarButtonRect(0).contains(point)) {
            if (delegate_.onCloseRequested) delegate_.onCloseRequested();
            return true;
        }
        if (toolbarButtonRect(1).contains(point)) {
            maximized_ = !maximized_;
            if (delegate_.onToggleMaximizeRequested) delegate_.onToggleMaximizeRequested();
            return true;
        }
        if (activeTab_ == Tab::Output) {
            if (toolbarButtonRect(2).contains(point)) {
                setOutputAutoScroll(!outputStickToEnd_);
                return true;
            }
            if (toolbarButtonRect(3).contains(point)) {
                copyAllToClipboard();
                return true;
            }
            if (toolbarButtonRect(4).contains(point)) {
                if (delegate_.onClearRequested) delegate_.onClearRequested();
                return true;
            }
            if (building_ && stopRect().contains(point)) {
                if (delegate_.onStopRequested) delegate_.onStopRequested();
                return true;
            }
        } else if (activeTab_ == Tab::Search && toolbarButtonRect(5).contains(point)) {
            copyAllToClipboard();
            return true;
        }
        return true;
    }
    if (activeTab_ == Tab::Problems) {
        for (int i = 0; i < 3; ++i) {
            if (filterPillRect(i).contains(point)) {
                setProblemFilter(static_cast<ProblemFilter>(i));
                setKeyboardFocus(true);
                return true;
            }
        }
    }
    setKeyboardFocus(true);
    for (const auto& region : regions_) {
        if (!region.rect.contains(point)) continue;
        if (region.id == 300 && region.data >= 0 && region.data < filteredProblemCount()) {
            selectedProblem_ = static_cast<int>(region.data);
            const ProblemRow& problem = visibleProblem(selectedProblem_);
            jumpTo(problem.file, problem.line, problem.column);
            return true;
        }
        if (region.id == 400 && region.data >= 0 &&
            region.data < static_cast<int>(searchView_.size())) {
            selectedSearch_ = static_cast<int>(region.data);
            const SearchResultRow& row =
                searchResults_[static_cast<std::size_t>(searchView_[static_cast<std::size_t>(
                    region.data)])];
            if (row.fileHeader) {
                bool& collapsed = searchCollapsed_[row.file];
                collapsed = !collapsed;
                rebuildSearchView();
            } else {
                jumpTo(row.file, row.line, row.column);
            }
            return true;
        }
        if (region.id >= 100 && region.id < 103) {
            setTab(static_cast<Tab>(region.id - 100));
            return true;
        }
    }
    return true;
}

bool BuildPanel::onMouseWheel(PointF point, float delta) {
    if (!contains(point)) return false;
    const float bodyHeight = std::max(1.0f, bounds_.bottom - contentTop());
    const auto scroll = [&](float* value, float contentHeight) {
        *value -= delta * 3.0f * rowHeight();
        *value = std::clamp(*value, 0.0f, std::max(0.0f, contentHeight - bodyHeight));
    };
    switch (activeTab_) {
        case Tab::Output:
            scroll(&scrollOutput_, static_cast<float>(output_.size()) * rowHeight());
            outputStickToEnd_ = scrollOutput_ >=
                                std::max(0.0f, static_cast<float>(output_.size()) * rowHeight() -
                                                   bodyHeight) -
                                    1.0f;
            break;
        case Tab::Problems:
            scroll(&scrollProblems_, static_cast<float>(problemView_.size()) * kProblemRowHeight);
            break;
        case Tab::Search:
            scroll(&scrollSearch_,
                   static_cast<float>(searchView_.size()) * rowHeight() +
                       kSearchSummaryHeight);
            break;
    }
    return true;
}

void BuildPanel::populateDebugDemo(Tab tab) {
    visible_ = true;
    activeTab_ = tab;
    if (tab == Tab::Output) {
        clearOutput();
        building_ = true;
        banner_ = "MSVC 19.51 · x64 · L1 官方/系统 · 已启用 vcvars 缓存";
        appendOutput("1>------ 已启动生成: 项目: NotePadLiteIDE, 配置: Debug x64 ------", false);
        appendOutput("1>cl.exe /c /Od /Zi /utf-8 /W4 /std:c++20 src\\ui\\BuildPanel.cpp", false);
        appendOutput("\x1b[31msrc\\ui\\BuildPanel.cpp(412): error C2143: 语法错误: 缺少“;”"
                     "(在“}”的前面)\x1b[0m",
                     false);
        appendOutput("\x1b[33msrc\\ui\\FileTreePanel.cpp(120): warning C4101: “entryCount”: "
                     "未引用的局部变量\x1b[0m",
                     false);
        appendOutput("1>正在生成代码…", false);
        appendOutput("1>已完成生成代码", false);
        appendOutput("1>NotePadLiteIDE.vcxproj -> build\\ui5b\\Debug\\NotePadLiteIDE.exe", false);
        appendOutput("1>生成 成功", false);
        appendOutput("1>耗时 00:00:08.42", false);
        outputStickToEnd_ = true;
        scrollToOutputEnd();
        return;
    }
    if (tab == Tab::Problems) {
        building_ = false;
        clearProblems();
        std::vector<ProblemRow> problems;
        problems.push_back({"D:\\DSh workspace\\NotePad-LiteIDE\\src\\ui\\BuildPanel.cpp", 412, 28,
                            Severity::Error, "C2143", "语法错误: 缺少“;”(在“}”的前面)"});
        problems.push_back({"D:\\DSh workspace\\NotePad-LiteIDE\\src\\ui\\FileTreePanel.cpp", 120, 9,
                            Severity::Warning, "C4101", "“entryCount”: 未引用的局部变量"});
        problems.push_back({"D:\\DSh workspace\\NotePad-LiteIDE\\src\\ui\\StatusBar.cpp", 88, 14,
                            Severity::Warning, "C4996", "“GetVersionExW”: 被声明为已否决"});
        problems.push_back({"D:\\DSh workspace\\NotePad-LiteIDE\\src\\ui\\EditorViewport.cpp", 802, 5,
                            Severity::Error, "C2059", "语法错误: “}”"});
        setProblems(std::move(problems));
        problemFilter_ = ProblemFilter::All;
        rebuildProblemView();
        keyboardFocus_ = true;
        selectedProblem_ = 0;
        return;
    }
    building_ = false;
    clearSearchResults();
    setSearchQuery("drawText", false);
    std::vector<SearchResultRow> rows;
    const char* files[3] = {"D:\\DSh workspace\\NotePad-LiteIDE\\src\\ui\\StatusBar.cpp",
                            "D:\\DSh workspace\\NotePad-LiteIDE\\src\\ui\\QuickJumpPopup.cpp",
                            "D:\\DSh workspace\\NotePad-LiteIDE\\src\\ui\\IntelliSensePopup.cpp"};
    const char* previews[3][3] = {
        {"context.drawText(wide, format,", "context.drawTextEllipsis(ToWide(segment.text), format,",
         "context.drawText(text, fonts_->uiSmall(),"},
        {"context.drawText(display, fonts_->uiSmall(), filterRect.inset(8.0f, 0.0f),",
         "context.drawText(item.label, fonts_->uiSmall(),", "if (item.detail.empty()) return;"},
        {"context.drawText(item.label, fonts_->uiSmall(),", "context.drawText(buffer, fonts_->uiSmall(),",
         "context.drawTextEllipsis(label, fonts_->uiSmall(),"}};
    const int lines[3][3] = {{194, 132, 105}, {120, 167, 178}, {139, 159, 171}};
    for (int f = 0; f < 3; ++f) {
        SearchResultRow header;
        header.file = files[f];
        header.fileHeader = true;
        rows.push_back(header);
        for (int k = 0; k < 3; ++k) {
            SearchResultRow row;
            row.file = files[f];
            row.line = lines[f][k];
            row.column = 9;
            row.preview = previews[f][k];
            rows.push_back(std::move(row));
        }
    }
    setSearchResults(std::move(rows));
    setSearching(false);
    rebuildSearchView();
    keyboardFocus_ = true;
    selectedSearch_ = 1;
}

}  // namespace npide::ui
