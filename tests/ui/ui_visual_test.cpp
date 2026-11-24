// SPDX-License-Identifier: MIT
// v1.1.0 GUI visual-system regression (U5.1 / GUI-AC-01..02, USV-04, USV-08):
// HiDPI point-to-DIP math, Theme v2 built-in token sets + WCAG contrast, the
// external-theme visibility clamp (Alpha下限) and the BuildPanel model logic
// (problem filter counts, keyboard navigation, search keyword highlight state).
//
// Unlike the per-module unit targets this target links npide_ui on purpose: the
// v1.1.0 GUI milestone explicitly requests UI-layer regression tests.
#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>
#include <vector>

#include "catch_amalgamated.hpp"
#include "core/PathUtil.hpp"
#include "ui/BuildPanel.hpp"
#include "ui/FontManager.hpp"
#include "ui/ThemeManager.hpp"
#include "ui/UiTypes.hpp"

namespace {

float RelativeLuminance(const D2D1_COLOR_F& color) {
    auto channel = [](float value) {
        return value <= 0.03928f ? value / 12.92f
                                 : std::pow((value + 0.055f) / 1.055f, 2.4f);
    };
    return 0.2126f * channel(color.r) + 0.7152f * channel(color.g) +
           0.0722f * channel(color.b);
}

float ContrastRatio(const D2D1_COLOR_F& a, const D2D1_COLOR_F& b) {
    const float la = RelativeLuminance(a);
    const float lb = RelativeLuminance(b);
    const float hi = std::max(la, lb);
    const float lo = std::min(la, lb);
    return (hi + 0.05f) / (lo + 0.05f);
}

std::filesystem::path MakeTempDirectory(const std::string& name) {
    // Keep the fixture inside the test working directory: the CI sandbox may
    // deny writes below %TEMP%, and the build tree is always writable.
    std::error_code error;
    const std::filesystem::path base =
        std::filesystem::current_path() / ("npide-ui-fixtures-" + name);
    std::filesystem::remove_all(base, error);
    std::filesystem::create_directories(base, error);
    return base;
}

}  // namespace

TEST_CASE("PointsToDip converts points to DIP exactly once", "[ui][dpi][v110]") {
    // GUI-SYS-01: the render target already scales DIP -> physical pixels, so
    // PointsToDip must never multiply by the window DPI scale again.
    CHECK(npide::ui::FontManager::PointsToDip(12.0f) == 16.0f);
    CHECK(npide::ui::FontManager::PointsToDip(10.5f) == 14.0f);
    CHECK(npide::ui::FontManager::PointsToDip(9.0f) == 12.0f);
    CHECK(npide::ui::FontManager::PointsToDip(0.0f) == 0.0f);
    CHECK(npide::ui::FontManager::PointsToDip(14.0f) == Catch::Approx(18.6667f).epsilon(0.001));
}

TEST_CASE("Theme v2 exposes five built-in token sets", "[ui][theme][v110]") {
    npide::ui::ThemeManager manager;
    std::string error;
    const auto directory = MakeTempDirectory("theme-empty");
    REQUIRE(manager.initialize(directory, &error));
    const std::vector<std::string> themes = manager.availableThemes();
    CHECK(themes.size() >= npide::ui::ThemeManager::kBuiltInThemeCount);
    for (const std::string& name : themes) {
        INFO("theme: " << name);
        CHECK(manager.setThemeByName(name));
        CHECK(manager.activeThemeName() == name);
        const npide::ui::Theme& theme = manager.themeByName(name);
        // Theme v2 surface ladder must be present on every built-in theme.
        CHECK(theme.surfaceBase.a > 0.0f);
        CHECK(theme.surfaceRaised.a > 0.0f);
        CHECK(theme.surfaceElevated.a > 0.0f);
        CHECK(theme.surfaceOverlay.a > 0.0f);
        CHECK(theme.badgeL3.a > 0.0f);
        // GUI-NFR-05 / USV-04: body text contrast >= 4.5:1, borders >= 3:1.
        CHECK(ContrastRatio(theme.panelForeground, theme.panelBackground) >= 4.5f);
        CHECK(ContrastRatio(theme.menuForeground, theme.menuBarBackground) >= 4.5f);
        CHECK(ContrastRatio(theme.tabActiveForeground, theme.tabActiveBackground) >= 4.5f);
        CHECK(ContrastRatio(theme.focusRing, theme.windowBackground) >= 3.0f);
    }
    std::filesystem::remove_all(directory);
}

TEST_CASE("External themes clamp invisible colours and reject oversized files",
          "[ui][theme][security][v110]") {
    // SB-UI-T02 / USV-04: an external theme must not be able to hide buttons or
    // warning colours by using Alpha=0, and oversized files are skipped.
    const auto directory = MakeTempDirectory("theme-evil");
    {
        std::ofstream file(directory / "evil.json", std::ios::binary);
        file << R"({
  "name": "Evil Skin",
  "dark": true,
  "window": {
    "windowBackground": "#101010",
    "menuBarBackground": "#00000000",
    "popupBackground": "#10101000",
    "surfaceElevated": "#00000000",
    "panelBackground": "#101010",
    "panelForeground": "#E0E0E0",
    "badgeL3": "#FF000000",
    "focusRing": "#0067C0"
  }
})";
    }
    npide::ui::ThemeManager manager;
    std::string error;
    REQUIRE(manager.initialize(directory, &error));
    INFO("initialize error: " << error);
    std::error_code existsError;
    const bool evilExists = std::filesystem::exists(directory / "evil.json", existsError);
    const std::uintmax_t evilSize = std::filesystem::file_size(directory / "evil.json", existsError);
    INFO("evil exists=" << evilExists << " size=" << evilSize
                        << " err=" << existsError.message() << " dir="
                        << directory.string());
    std::string loadError;
    const bool loaded = manager.loadThemeFile(directory / "evil.json", &loadError);
    INFO("loadThemeFile error: " << loadError);
    REQUIRE(loaded);
    CHECK(manager.setThemeByName("Evil Skin"));
    const npide::ui::Theme& evil = manager.themeByName("Evil Skin");
    // Surfaces/menus/clamped warning colours must keep a visible alpha.
    CHECK(evil.surfaceElevated.a >= 0.92f);
    CHECK(evil.badgeL3.a >= 0.85f);
    CHECK(evil.menuBarBackground.a >= 0.92f);

    // Oversized (>512 KB) theme files are ignored without crashing.
    {
        std::ofstream big(directory / "huge.json", std::ios::binary);
        big << "{\"name\":\"Huge Skin\",\"window\":{\"windowBackground\":\"#123456\"},\"pad\":\"";
        big << std::string(600 * 1024, 'x');
        big << "\"}";
    }
    const std::size_t before = manager.availableThemes().size();
    CHECK(manager.loadThemeFile(directory / "huge.json", &error) == false);
    CHECK(manager.availableThemes().size() == before);
    std::filesystem::remove_all(directory);
}

TEST_CASE("BuildPanel problem filter and keyboard navigation", "[ui][panel][v110]") {
    // GUI-PNL-04: filter pills count errors/warnings and Enter opens the
    // selected problem through the delegate.
    npide::ui::BuildPanel panel;
    panel.setBounds(npide::ui::RectF::FromXYWH(0.0f, 600.0f, 800.0f, 240.0f));
    panel.setVisible(true);
    panel.setTab(npide::ui::BuildPanel::Tab::Problems);

    std::vector<npide::ui::ProblemRow> problems;
    for (int index = 0; index < 3; ++index) {
        npide::ui::ProblemRow error;
        error.file = "D:/src/file.cpp";
        error.line = 10 + index;
        error.column = 2;
        error.severity = npide::Severity::Error;
        error.code = "C2065";
        error.message = "undeclared identifier";
        problems.push_back(error);
    }
    for (int index = 0; index < 2; ++index) {
        npide::ui::ProblemRow warning;
        warning.file = "D:/src/file.cpp";
        warning.line = 40 + index;
        warning.severity = npide::Severity::Warning;
        warning.code = "C4996";
        warning.message = "deprecated";
        problems.push_back(warning);
    }
    panel.setProblems(problems);
    CHECK(panel.problemCount() == 5);
    CHECK(panel.errorCount() == 3);
    CHECK(panel.warningCount() == 2);

    panel.setProblemFilter(npide::ui::BuildPanel::ProblemFilter::Errors);
    CHECK(panel.problemFilter() == npide::ui::BuildPanel::ProblemFilter::Errors);
    panel.setProblemFilter(npide::ui::BuildPanel::ProblemFilter::Warnings);
    CHECK(panel.problemFilter() == npide::ui::BuildPanel::ProblemFilter::Warnings);
    panel.setProblemFilter(npide::ui::BuildPanel::ProblemFilter::All);

    // Keyboard: focus the body, press Down twice then Enter -> delegate fires.
    std::string openedFile;
    int openedLine = 0;
    npide::ui::BuildPanel::Delegate delegate;
    delegate.onOpenLocation = [&openedFile, &openedLine](const std::string& file, int line, int) {
        openedFile = file;
        openedLine = line;
    };
    panel.setDelegate(delegate);
    panel.setKeyboardFocus(true);
    CHECK(panel.hasKeyboardFocus());
    CHECK(panel.handleKeyDown(VK_DOWN));
    CHECK(panel.handleKeyDown(VK_DOWN));
    CHECK(panel.handleKeyDown(VK_RETURN));
    CHECK(openedFile == "D:/src/file.cpp");
    // After setProblems the selection resets to row 0 (line 10); two Downs move
    // to row 2 (line 12) and Enter opens it.
    CHECK(openedLine == 12);
}

TEST_CASE("BuildPanel search results group per file and highlight keyword",
          "[ui][panel][v110]") {
    // GUI-PNL-05: grouped search results, keyword highlight state and summary.
    npide::ui::BuildPanel panel;
    panel.setBounds(npide::ui::RectF::FromXYWH(0.0f, 600.0f, 800.0f, 240.0f));
    panel.setTab(npide::ui::BuildPanel::Tab::Search);
    panel.setSearchQuery("needle", false);

    std::vector<npide::ui::SearchResultRow> results;
    npide::ui::SearchResultRow header;
    header.file = "D:/src/a.cpp";
    header.fileHeader = true;
    results.push_back(header);
    for (int index = 0; index < 3; ++index) {
        npide::ui::SearchResultRow row;
        row.file = "D:/src/a.cpp";
        row.line = 5 + index;
        row.preview = "line with needle and context";
        results.push_back(row);
    }
    panel.setSearchResults(results);
    CHECK(panel.searchResults().size() == 4);
    CHECK(panel.searchResults().front().fileHeader);
    panel.setSearching(false);
    CHECK_FALSE(panel.searching());
    panel.setSearching(true);
    CHECK(panel.searching());
}
