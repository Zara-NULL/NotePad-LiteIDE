// SPDX-License-Identifier: MIT
// Bottom build panel (W5.6): streaming compiler output, problem list with
// click-to-jump and workspace search results, plus build banner / stop button.
#pragma once

#include <windows.h>

#include <functional>
#include <string>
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

    struct Delegate {
        std::function<void(const std::string& file, int line, int column)> onOpenLocation;
        std::function<void()> onStopRequested;
        std::function<void()> onCloseRequested;
        std::function<void()> onClearRequested;
    };

    void initialize(FontManager* fonts, ThemeManager* theme, ImageAssets* icons);
    void setDelegate(Delegate delegate) { delegate_ = std::move(delegate); }
    void setBounds(const RectF& bounds) { bounds_ = bounds; }
    const RectF& bounds() const { return bounds_; }
    void setVisible(bool visible) { visible_ = visible; }
    bool visible() const { return visible_; }
    float preferredHeight() const { return 236.0f; }

    void setTab(Tab tab) { activeTab_ = tab; }
    Tab activeTab() const { return activeTab_; }

    void appendOutput(std::string line, bool isStderr);
    void clearOutput();
    void setBanner(std::string bannerText) { banner_ = std::move(bannerText); }
    const std::string& banner() const { return banner_; }

    void setProblems(std::vector<ProblemRow> problems);
    void addProblem(ProblemRow problem);
    void clearProblems();
    const std::vector<ProblemRow>& problems() const { return problems_; }
    int errorCount() const;
    int warningCount() const;
    int problemCount() const { return static_cast<int>(problems_.size()); }

    void setSearchResults(std::vector<SearchResultRow> results);
    const std::vector<SearchResultRow>& searchResults() const { return searchResults_; }
    void clearSearchResults();
    void setSearching(bool searching) { searching_ = searching; }
    bool searching() const { return searching_; }

    void setBuilding(bool building) { building_ = building; }
    bool building() const { return building_; }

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
    RectF closeRect() const;
    RectF stopRect() const;
    float rowHeight() const;
    float bodyTop() const;
    int hitTab(PointF point) const;
    void paintOutput(D2DContext& context, const RectF& body);
    void paintProblems(D2DContext& context, const RectF& body);
    void paintSearch(D2DContext& context, const RectF& body);
    void paintScrollbar(D2DContext& context, const RectF& body, float contentHeight);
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
};

}  // namespace npide::ui
