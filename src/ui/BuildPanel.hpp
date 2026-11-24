// SPDX-License-Identifier: MIT
// Bottom build panel (W5.6 / v1.1.0 GUI-PNL-03/04/05): streaming compiler
// output with ANSI stripping and semantic line colours, problem list with
// severity filter pills and keyboard navigation, and workspace search results
// grouped per file with keyword highlights and a match summary.
#pragma once

#include <windows.h>

#include <functional>
#include <string>
#include <unordered_map>
#include <vector>

#include "core/Types.hpp"
#include "ui/UiTypes.hpp"

namespace npide::ui {

class D2DContext;
class FontManager;
class ThemeManager;
class ImageAssets;

struct ProblemRow {
    std::string file;
    int line = 0;    // 1-based
    int column = 0;  // 1-based, 0 = unknown
    Severity severity = Severity::Error;
    std::string code;
    std::string message;
    std::string raw;
};

struct SearchResultRow {
    std::string file;
    int line = 0;
    int column = 0;
    std::string preview;
    bool fileHeader = false;
};

class BuildPanel {
public:
    enum class Tab : int { Output = 0, Problems = 1, Search = 2 };
    // Problem filter pills (GUI-PNL-04).
    enum class ProblemFilter : int { All = 0, Errors = 1, Warnings = 2 };

    struct Delegate {
        std::function<void(const std::string& file, int line, int column)> onOpenLocation;
        std::function<void()> onStopRequested;
        std::function<void()> onCloseRequested;
        std::function<void()> onClearRequested;
        // v1.1.0 additions (appended; existing aggregate initialisers such as
        // MainWindow's {open, stop, close, clear} keep compiling).
        std::function<void()> onToggleMaximizeRequested;
    };

    void initialize(FontManager* fonts, ThemeManager* theme, ImageAssets* icons);
    void setDelegate(Delegate delegate) { delegate_ = std::move(delegate); }
    void setBounds(const RectF& bounds) { bounds_ = bounds; }
    const RectF& bounds() const { return bounds_; }
    void setVisible(bool visible) { visible_ = visible; }
    bool visible() const { return visible_; }
    float preferredHeight() const { return 236.0f; }

    void setTab(Tab tab);
    Tab activeTab() const { return activeTab_; }

    void appendOutput(std::string line, bool isStderr);
    void clearOutput();
    void setBanner(std::string bannerText) { banner_ = std::move(bannerText); }
    const std::string& banner() const { return banner_; }
    // Copy every visible output line to the clipboard (toolbar 复制全部).
    void copyAllToClipboard();
    void setOutputAutoScroll(bool enabled);
    bool outputAutoScroll() const { return outputStickToEnd_; }

    void setProblems(std::vector<ProblemRow> problems);
    void addProblem(ProblemRow problem);
    void clearProblems();
    const std::vector<ProblemRow>& problems() const { return problems_; }
    int errorCount() const;
    int warningCount() const;
    int problemCount() const { return static_cast<int>(problems_.size()); }
    void setProblemFilter(ProblemFilter filter);
    ProblemFilter problemFilter() const { return problemFilter_; }

    void setSearchResults(std::vector<SearchResultRow> results);
    const std::vector<SearchResultRow>& searchResults() const { return searchResults_; }
    void clearSearchResults();
    void setSearching(bool searching) { searching_ = searching; }
    bool searching() const { return searching_; }
    // Keyword used for per-line highlight in the search tab (GUI-PNL-05).
    void setSearchQuery(std::string query, bool caseSensitive = false);

    void setBuilding(bool building);
    bool building() const { return building_; }

    // ---- keyboard (GUI-PNL-04 ↑/↓/Enter) -----------------------------------
    // The panel only consumes keys while it owns the keyboard focus (set on
    // body click); MainWindow routes WM_KEYDOWN here when hasKeyboardFocus().
    void setKeyboardFocus(bool focused);
    bool hasKeyboardFocus() const { return keyboardFocus_; }
    bool handleKeyDown(WPARAM wParam);

    // Delegate-free maximise toggle state (visual state for the toolbar icon;
    // the host window performs the actual relayout through the delegate).
    bool maximized() const { return maximized_; }
    void setMaximized(bool maximized) { maximized_ = maximized; }

    // Screenshot / self-test helper: fills the panel with representative demo
    // content so visual verification can capture all three sub-tabs. Never
    // called on the normal interactive path.
    void populateDebugDemo(Tab tab);

    void paint(D2DContext& context);
    bool onMouseMove(PointF point);
    bool onMouseDown(PointF point, MouseButton button);
    bool onMouseWheel(PointF point, float delta);
    bool contains(PointF point) const { return visible_ && bounds_.contains(point); }
    void scrollToOutputEnd();

private:
    struct OutputLine {
        std::string text;
        bool isStderr = false;
    };

    RectF headerRect() const;
    RectF tabRect(int index) const;
    RectF filterBarRect() const;
    RectF filterPillRect(int index) const;
    RectF summaryRect() const;
    RectF closeRect() const;
    RectF stopRect() const;
    RectF toolbarButtonRect(int slot) const;
    float rowHeight() const;
    float headerHeight() const { return 32.0f; }
    float bodyTop() const;
    float contentTop() const;
    int hitTab(PointF point) const;
    int filteredProblemCount() const;
    const ProblemRow& visibleProblem(int index) const;
    void rebuildProblemView();
    void rebuildSearchView();
    void paintHeader(D2DContext& context);
    void paintOutput(D2DContext& context, const RectF& body);
    void paintProblems(D2DContext& context, const RectF& body);
    void paintSearch(D2DContext& context, const RectF& body);
    void paintFilters(D2DContext& context);
    void paintSearchSummary(D2DContext& context);
    void paintScrollbar(D2DContext& context, const RectF& body, float contentHeight);
    void paintToolbarButton(D2DContext& context, int slot, const char* label, bool active);
    void jumpTo(const std::string& file, int line, int column);

    FontManager* fonts_ = nullptr;
    ThemeManager* theme_ = nullptr;
    ImageAssets* icons_ = nullptr;
    Delegate delegate_;
    RectF bounds_;
    bool visible_ = false;
    Tab activeTab_ = Tab::Output;
    bool building_ = false;
    bool searching_ = false;
    bool maximized_ = false;
    bool keyboardFocus_ = false;
    std::string banner_;
    std::vector<OutputLine> output_;
    std::vector<ProblemRow> problems_;
    std::vector<SearchResultRow> searchResults_;
    std::vector<HitRegion> regions_;
    float scrollOutput_ = 0.0f;
    float scrollProblems_ = 0.0f;
    float scrollSearch_ = 0.0f;
    bool outputStickToEnd_ = true;
    int hoverRow_ = -1;
    int hoverRegion_ = 0;
    // Problem filter / selection.
    ProblemFilter problemFilter_ = ProblemFilter::All;
    std::vector<int> problemView_;  // indices into problems_ after filtering
    int selectedProblem_ = -1;      // index into problemView_
    // Search group state.
    std::vector<int> searchView_;   // indices into searchResults_ currently shown
    std::unordered_map<std::string, int> searchFileCounts_;
    std::unordered_map<std::string, bool> searchCollapsed_;
    int selectedSearch_ = -1;       // index into searchView_
    std::string searchQuery_;
    bool searchCaseSensitive_ = false;
};

}  // namespace npide::ui
