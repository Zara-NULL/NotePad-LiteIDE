// SPDX-License-Identifier: MIT
// v1.1.2 T3.1 regression (RAC-37 / RAC-39 / UI-R6-01 / UI-R6-03 / FUNC-R6-04):
//   * all five built-in themes and the three v2 JSON themes keep >= 4.5:1
//     contrast for all 23 code.syntax[] tokens against code.editorBackground
//     (High Contrast must reach >= 7.0:1 - WCAG AAA);
//   * the three v2 theme JSON files expose complete "code" + "syntax" sections
//     with all 23 syntax keys (copy-and-recolour custom skin workflow);
//   * loadThemeFile() with a "bad skin" that only darkens editorBackground must
//     auto-brighten the inherited syntax palette back to >= 4.5:1.
//
// Tests are read-only with respect to src/ and resources/: the bad skin is
// written to a temporary file below the test working directory.
#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

#include "catch_amalgamated.hpp"
#include "intelligence/Types.hpp"
#include "ui/ThemeManager.hpp"

namespace {

using npide::StyleId;
using npide::ui::Theme;
using npide::ui::ThemeManager;

constexpr float kBodyContrast = 4.5f;
constexpr float kHighContrast = 7.0f;
constexpr std::size_t kSyntaxTokenCount = static_cast<std::size_t>(StyleId::Count);

float RelativeLuminance(const D2D1_COLOR_F& color) {
    const auto channel = [](float value) {
        return value <= 0.03928f ? value / 12.92f
                                 : std::pow((value + 0.055f) / 1.055f, 2.4f);
    };
    return 0.2126f * channel(color.r) + 0.7152f * channel(color.g) + 0.0722f * channel(color.b);
}

float ContrastRatio(const D2D1_COLOR_F& a, const D2D1_COLOR_F& b) {
    const float first = RelativeLuminance(a);
    const float second = RelativeLuminance(b);
    const float hi = (std::max)(first, second);
    const float lo = (std::min)(first, second);
    return (hi + 0.05f) / (lo + 0.05f);
}

std::filesystem::path RepoRoot() {
    // __FILE__ is the absolute source path (CMake uses absolute sources), so its
    // grandparent is the repository root even when tests run from build/.
    std::filesystem::path path(__FILE__);
    std::error_code ec;
    path = std::filesystem::weakly_canonical(path, ec).parent_path();  // tests/ui
    path = path.parent_path();                                          // tests
    return path.parent_path();                                          // repo root
}

std::filesystem::path ThemesDirectory() { return RepoRoot() / "resources" / "themes"; }

float ThresholdFor(const Theme& theme) {
    return theme.name.find("High Contrast") != std::string::npos ? kHighContrast
                                                                 : kBodyContrast;
}

void CheckSyntaxContrast(const Theme& theme, const char* label) {
    const float threshold = ThresholdFor(theme);
    INFO("theme " << label << " (" << theme.name << ") editorBackground="
                  << theme.code.editorBackground.r << "," << theme.code.editorBackground.g
                  << "," << theme.code.editorBackground.b << " threshold=" << threshold);
    for (std::size_t index = 0; index < kSyntaxTokenCount; ++index) {
        const StyleId style = static_cast<StyleId>(index);
        const D2D1_COLOR_F color = theme.code.syntax[index];
        INFO("style " << npide::ToString(style) << " alpha=" << color.a);
        REQUIRE(color.a > 0.0f);  // every syntax token must be populated
        const float ratio = ContrastRatio(color, theme.code.editorBackground);
        INFO("style " << npide::ToString(style) << " contrast=" << ratio);
        CHECK(ratio >= threshold);
    }
}

const std::vector<std::string>& SyntaxKeyNames() {
    static const std::vector<std::string> names = [] {
        std::vector<std::string> list;
        for (std::size_t index = 0; index < kSyntaxTokenCount; ++index) {
            list.emplace_back(npide::ToString(static_cast<StyleId>(index)));
        }
        return list;
    }();
    return names;
}

nlohmann::json ReadJsonFile(const std::filesystem::path& file) {
    std::ifstream input(file, std::ios::in | std::ios::binary);
    REQUIRE(input.is_open());
    nlohmann::json document;
    input >> document;
    return document;
}

}  // namespace

TEST_CASE("Built-in and v2 themes keep 23 syntax tokens readable", "[ui][theme][contrast][v112]") {
    // The readability backstop runs in ThemeManager::initialize(), so the five
    // built-in themes are exercised through the manager (the raw Make* factories
    // are pre-backstop token tables by design).
    ThemeManager manager;
    std::string error;
    REQUIRE(manager.initialize(ThemesDirectory(), &error));
    INFO("initialize error: " << error);
    const std::vector<std::string> builtInNames = {"Notepad Light", "IDE Dark",
                                                   "Soft Slate Dark", "Warm Paper Light",
                                                   "High Contrast"};
    REQUIRE(builtInNames.size() == ThemeManager::kBuiltInThemeCount);
    for (const std::string& name : builtInNames) {
        INFO("built-in theme: " << name);
        const Theme theme = manager.themeByName(name);
        CHECK(theme.name == name);
        CheckSyntaxContrast(theme, "built-in");
    }

    // The High Contrast theme must really be the WCAG-AAA black canvas one.
    const Theme highContrast = manager.themeByName("High Contrast");
    CHECK(highContrast.dark);
    CHECK(highContrast.code.editorBackground.r <= 0.05f);
    CHECK(highContrast.code.editorBackground.g <= 0.05f);
    CHECK(highContrast.code.editorBackground.b <= 0.05f);
}

TEST_CASE("v2 theme JSON files expose complete code and syntax sections",
          "[ui][theme][json][v112]") {
    const std::filesystem::path themes = ThemesDirectory();
    const std::vector<std::string> files = {"soft-slate-dark.json", "warm-paper-light.json",
                                            "high-contrast.json"};
    const std::vector<std::string> syntaxKeys = SyntaxKeyNames();
    REQUIRE(syntaxKeys.size() == 23);

    for (const std::string& fileName : files) {
        const std::filesystem::path file = themes / fileName;
        INFO("theme file: " << file.string());
        REQUIRE(std::filesystem::is_regular_file(file));
        const nlohmann::json document = ReadJsonFile(file);
        REQUIRE(document.contains("name"));
        REQUIRE(document.contains("code"));
        REQUIRE(document["code"].is_object());
        REQUIRE(document["code"].contains("editorBackground"));
        CHECK(document["code"]["editorBackground"].is_string());
        REQUIRE(document.contains("syntax"));
        REQUIRE(document["syntax"].is_object());
        // Every one of the 23 canonical style names must be customisable.
        for (const std::string& styleName : syntaxKeys) {
            INFO("missing syntax key: " << styleName);
            CHECK(document["syntax"].contains(styleName));
            if (document["syntax"].contains(styleName)) {
                CHECK(document["syntax"][styleName].is_string());
                const std::string value = document["syntax"][styleName].get<std::string>();
                CHECK(value.find('#') == 0);  // "#RRGGBB" / "#AARRGGBB"
            }
        }
    }
}

TEST_CASE("v2 JSON themes load through the manager with readable syntax colours",
          "[ui][theme][json][contrast][v112]") {
    ThemeManager manager;
    std::string error;
    REQUIRE(manager.initialize(ThemesDirectory(), &error));
    INFO("initialize error: " << error);

    const std::vector<std::string> names = {"Soft Slate Dark", "Warm Paper Light",
                                            "High Contrast"};
    for (const std::string& name : names) {
        INFO("v2 theme: " << name);
        REQUIRE(manager.setThemeByName(name));
        const Theme theme = manager.themeByName(name);
        CHECK(theme.name == name);
        CHECK(theme.dark == (name != "Warm Paper Light"));
        CheckSyntaxContrast(theme, "v2-json");
    }
}

TEST_CASE("A bad custom skin with a dark editor background auto-brightens syntax",
          "[ui][theme][contrast][v112]") {
    const std::filesystem::path baseFile = ThemesDirectory() / "notepad-light.json";
    REQUIRE(std::filesystem::is_regular_file(baseFile));
    nlohmann::json document = ReadJsonFile(baseFile);

    // Malicious/naive customisation: copy the light theme, keep its dark syntax
    // palette but paint a near-black editor background. The contrast fix must
    // brighten the syntax colours instead of leaving invisible code.
    document["name"] = "Bad Dark Skin Test";
    document["dark"] = true;
    document["code"]["editorBackground"] = "#101010";
    document["code"]["editorForeground"] = "#101010";
    document.erase("syntax");

    std::error_code ec;
    const std::filesystem::path temp =
        std::filesystem::current_path() / "npide-ui7-bad-skin.json";
    {
        std::ofstream output(temp, std::ios::out | std::ios::binary | std::ios::trunc);
        REQUIRE(output.is_open());
        output << document.dump(2);
    }

    ThemeManager manager;
    std::string error;
    REQUIRE(manager.initialize(ThemesDirectory(), &error));
    REQUIRE(manager.loadThemeFile(temp, &error));
    INFO("loadThemeFile error: " << error);

    REQUIRE(manager.setThemeByName("Bad Dark Skin Test"));
    const Theme theme = manager.themeByName("Bad Dark Skin Test");
    // The bad background really is dark (the test would be meaningless otherwise).
    CHECK(theme.code.editorBackground.r <= 0.1f);
    CHECK(theme.code.editorBackground.g <= 0.1f);
    CHECK(theme.code.editorBackground.b <= 0.1f);
    CheckSyntaxContrast(theme, "bad-skin");

    std::filesystem::remove(temp, ec);
}

TEST_CASE("clampThemeVisibility floors the code canvas and caret alpha",
          "[ui][theme][contrast][v130]") {
    // v1.3.0 BR-67 / UI-R8-02: an external theme JSON that zeroes the code
    // canvas alpha must never make the editor window "invisible". The clamp is
    // a public static helper so this regression needs no D2D target.
    Theme theme;
    theme.code.editorBackground.a = 0.0f;
    theme.code.gutterBackground.a = 0.0f;
    theme.code.gutterForeground.a = 0.0f;
    theme.code.caret.a = 0.0f;
    theme.code.editorForeground.a = 0.0f;
    theme.code.syntax[0].a = 0.0f;

    ThemeManager::clampThemeVisibility(&theme);
    CHECK(theme.code.editorBackground.a >= 0.92f);
    CHECK(theme.code.gutterBackground.a >= 0.80f);
    CHECK(theme.code.gutterForeground.a >= 0.85f);
    CHECK(theme.code.caret.a >= 0.85f);
    CHECK(theme.code.editorForeground.a >= 0.92f);
    CHECK(theme.code.syntax[0].a >= 0.85f);

    // Valid alpha values are preserved (the clamp is a floor, not a rewrite).
    Theme intact;
    const float editorAlpha = intact.code.editorBackground.a;
    const float caretAlpha = intact.code.caret.a;
    ThemeManager::clampThemeVisibility(&intact);
    CHECK(intact.code.editorBackground.a == Catch::Approx(editorAlpha));
    CHECK(intact.code.caret.a == Catch::Approx(caretAlpha));
    CHECK(intact.code.gutterBackground.a == Catch::Approx(1.0f));
}
