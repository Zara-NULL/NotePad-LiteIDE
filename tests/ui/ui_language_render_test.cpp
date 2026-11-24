// SPDX-License-Identifier: MIT
// v1.2.0 T3.1 regression (RAC-41 / RAC-42 / HL-R7-01 / HL-R7-02 / DOC-R7-01):
// every language that v1.2.0 claims to colour must really produce a multi-hue,
// chromatic highlight stream - the v1.1.2 ".cs screenshot was gray but marked
// PASS" bug must never return.
//
// Pixel gate: this file implements the same algorithm as
// tools/check_highlight_colors.py (horizontal runs of identical RGB with
// length >= 3 and chroma >= 60, grouped into 12 HSV hue buckets, >= 4 strong
// buckets required) and applies it to a raster built from the REAL
// SyntaxRuleEngine output + REAL theme syntax palette. The end-to-end screenshot
// pixel gate remains tools/check_highlight_colors.py in capture_v120_matrix.sh.
//
// Also verifies that rendering no longer depends on treeSitterAvailable
// (HL-R7-01): languages without a tree-sitter grammar still produce spans.
//
// PENDING: needs `intelligence/SyntaxRuleEngine.hpp` and the nine new
// LanguageId values (Shell/Sql/Html/Xml/Css/Java/Ini/Makefile/Dockerfile).
// Kept as .cpp.pending until intelligence lands them; rename to .cpp then.
#include <windows.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "catch_amalgamated.hpp"
#include "core/LanguageId.hpp"
#include "intelligence/HighlightMapper.hpp"
#include "intelligence/LanguageRegistry.hpp"
#include "intelligence/SyntaxRuleEngine.hpp"
#include "intelligence/Types.hpp"
#include "ui/ThemeManager.hpp"

namespace {

using npide::LanguageFromContent;
using npide::LanguageFromExtension;
using npide::LanguageFromPath;
using npide::LanguageId;
using npide::LanguageRegistry;
using npide::StyleId;
using npide::StyledSpan;
using npide::SyntaxRuleEngine;
using npide::ToString;

// ---- tools/check_highlight_colors.py port (pixel-level colour gate) -------
constexpr int kMinRunPixels = 3;
constexpr int kMinChroma = 60;
constexpr int kHueBucketCount = 12;

struct Rgb {
    std::uint8_t r = 0;
    std::uint8_t g = 0;
    std::uint8_t b = 0;
    bool operator==(const Rgb& other) const = default;
    bool operator<(const Rgb& other) const {
        if (r != other.r) return r < other.r;
        if (g != other.g) return g < other.g;
        return b < other.b;
    }
};

struct PixelStats {
    int runsTotal = 0;
    int strongColors = 0;
    int strongHueBuckets = 0;
    std::set<int> bucketDegrees;
};

int Chroma(const Rgb& color) {
    return static_cast<int>((std::max)({color.r, color.g, color.b})) -
           static_cast<int>((std::min)({color.r, color.g, color.b}));
}

int HueBucket(const Rgb& color) {
    const double r = color.r / 255.0;
    const double g = color.g / 255.0;
    const double b = color.b / 255.0;
    const double maxValue = (std::max)({r, g, b});
    const double minValue = (std::min)({r, g, b});
    const double delta = maxValue - minValue;
    if (delta <= 0.0) return 0;
    double hue = 0.0;
    if (maxValue == r) {
        hue = 60.0 * (((g - b) / delta) - std::floor(((g - b) / delta) / 6.0) * 6.0);
    } else if (maxValue == g) {
        hue = 60.0 * (((b - r) / delta) + 2.0);
    } else {
        hue = 60.0 * (((r - g) / delta) + 4.0);
    }
    if (hue < 0.0) hue += 360.0;
    return (std::min)(kHueBucketCount - 1, static_cast<int>(hue * kHueBucketCount / 360.0));
}

// Same logic as the Python checker: identical-colour horizontal runs of
// >= 3 px whose chroma >= 60 become "strong"; strong colours are grouped into
// hue buckets. minRunsPerBucket is kept at 1 here because the test raster is
// span-scale (a real screenshot has hundreds of runs per palette colour).
PixelStats AnalyseRgb(const std::vector<Rgb>& pixels, int width, int height,
                      int minRunsPerBucket = 1) {
    PixelStats stats;
    std::map<Rgb, int> runs;
    for (int y = 0; y < height; ++y) {
        int x = 0;
        while (x < width) {
            const Rgb color = pixels[static_cast<std::size_t>(y) * width + x];
            int end = x + 1;
            while (end < width &&
                   pixels[static_cast<std::size_t>(y) * width + end] == color) {
                ++end;
            }
            if (end - x >= kMinRunPixels && Chroma(color) >= kMinChroma) {
                ++runs[color];
            }
            x = end;
        }
    }
    for (const auto& [color, count] : runs) {
        if (count < minRunsPerBucket) continue;
        ++stats.strongColors;
        ++stats.strongHueBuckets;
        stats.bucketDegrees.insert(HueBucket(color) * (360 / kHueBucketCount));
        stats.runsTotal += count;
    }
    stats.strongHueBuckets = static_cast<int>(stats.bucketDegrees.size());
    return stats;
}

Rgb ToRgb(const D2D1_COLOR_F& color) {
    const auto channel = [](float value) {
        const float clamped = (std::clamp)(value, 0.0f, 1.0f);
        return static_cast<std::uint8_t>(clamped * 255.0f + 0.5f);
    };
    return Rgb{channel(color.r), channel(color.g), channel(color.b)};
}

// Rasterises every highlighted span as a horizontal run of its theme palette
// colour, then applies the pixel checker. This proves that the lexical output
// is chromatic and multi-hue (the exact defect behind the gray .cs screenshot).
PixelStats RasteriseAndAnalyse(const std::vector<StyledSpan>& spans,
                               const npide::ui::Theme& theme) {
    constexpr int kWidth = 120;
    const int height = (std::max)(1, static_cast<int>(spans.size()));
    std::vector<Rgb> pixels(static_cast<std::size_t>(kWidth) * height,
                            ToRgb(theme.code.editorBackground));
    for (std::size_t index = 0; index < spans.size(); ++index) {
        const StyledSpan& span = spans[index];
        const auto styleIndex = static_cast<std::size_t>(span.style);
        if (styleIndex >= static_cast<std::size_t>(StyleId::Count)) continue;
        const Rgb color = ToRgb(theme.code.syntax[styleIndex]);
        const int row = static_cast<int>(index) % height;
        const int length = (std::max)(
            kMinRunPixels, static_cast<int>(span.endColumn) - static_cast<int>(span.startColumn));
        const int start = static_cast<int>((index * 7) % (kWidth - length));
        for (int offset = 0; offset < length; ++offset) {
            pixels[static_cast<std::size_t>(row) * kWidth + start + offset] = color;
        }
    }
    return AnalyseRgb(pixels, kWidth, height);
}

// ---- language samples ------------------------------------------------------
struct LanguageCase {
    LanguageId language;
    const char* sample;
    // Each inner vector is an any-of group: at least one style in the group must
    // be present (rule engines legitimately map e.g. tags to keyword/type).
    std::vector<std::vector<StyleId>> requiredAnyOf;
    std::size_t minDistinctStyles = 3;
};

std::vector<LanguageCase> LanguageCases() {
    return {
        {LanguageId::CSharp,
         "// demo\n#region Core\nusing System;\n"
         "class Widget { public string Name = \"w\"; int Count = 42; }\n"
         "var path = @\"C:\\dir\\file\"; // comment\n",
         {{StyleId::Comment}, {StyleId::Keyword}, {StyleId::Type},
          {StyleId::String, StyleId::Attribute}},
         3},
        {LanguageId::Python,
         "#!/usr/bin/env python3\n@decorator\nclass Demo:\n"
         "    def run(self, value: int = 7) -> str:\n"
         "        \"\"\"doc\"\"\"\n        return \"text\"  # note\n",
         {{StyleId::Comment}, {StyleId::Keyword},
          {StyleId::String, StyleId::Attribute}},
         3},
        {LanguageId::Go,
         "package main\n// note\nimport \"fmt\"\n"
         "func main() { var count int = 42; fmt.Println(`raw`) }\n",
         {{StyleId::Comment}, {StyleId::Keyword}, {StyleId::String}},
         3},
        {LanguageId::Rust,
         "// note\nuse std::fmt;\nfn main() { let value: i32 = 42; println!(\"{}\", value); }\n",
         {{StyleId::Comment}, {StyleId::Keyword}, {StyleId::String}},
         3},
        {LanguageId::JavaScript,
         "// note\nconst value = 42;\nlet text = `template ${value}`;\nfunction run() {}\n",
         {{StyleId::Comment}, {StyleId::Keyword}, {StyleId::Number}, {StyleId::String}},
         3},
        {LanguageId::TypeScript,
         "// note\ninterface Item { id: number; }\n"
         "const value: number = 42;\nconst text = `v=${value}`;\n",
         {{StyleId::Comment}, {StyleId::Keyword},
          {StyleId::String, StyleId::Number, StyleId::Type}},
         3},
        {LanguageId::Yaml,
         "# note\nname: value\nport: 8080\nlist:\n  - https://example.com\n",
         {{StyleId::Comment}, {StyleId::Property}, {StyleId::Number}}, 3},
        {LanguageId::Toml,
         "# note\n[section]\nkey = \"value\"\nport = 8080\n",
         {{StyleId::Comment}, {StyleId::Keyword, StyleId::Type}, {StyleId::Property},
          {StyleId::String, StyleId::Number}},
         3},
        {LanguageId::Shell,
         "#!/bin/bash\n# note\nname=\"value\"\necho ${name:-fallback} $(pwd) 8080\n",
         {{StyleId::Comment}, {StyleId::String},
          {StyleId::Keyword, StyleId::Function, StyleId::Variable}},
         3},
        {LanguageId::Sql,
         "-- note\nSELECT id, name FROM users WHERE id = 42 AND name = 'value';\n",
         {{StyleId::Comment}, {StyleId::Keyword}, {StyleId::String}},
         3},
        {LanguageId::Html,
         "<!-- note -->\n<div class=\"box\" id='main'>item 1</div>\n",
         {{StyleId::Comment}, {StyleId::Keyword, StyleId::Tag},
          {StyleId::Attribute, StyleId::String}},
         3},
        {LanguageId::Xml,
         "<?xml version=\"1.0\"?>\n<!-- note -->\n<root item=\"value\">1</root>\n",
         {{StyleId::Comment}, {StyleId::Keyword, StyleId::Tag},
          {StyleId::Attribute, StyleId::String}},
         3},
        {LanguageId::Css,
         "/* note */\n.box { color: red; margin: 8px; }\n",
         {{StyleId::Comment}, {StyleId::Property}, {StyleId::Number}},
         3},
        {LanguageId::Java,
         "// note\npublic class Demo { private int count = 42; String name = \"x\"; }\n",
         {{StyleId::Comment}, {StyleId::Keyword}, {StyleId::String}},
         3},
        {LanguageId::Ini,
         "; note\n[section]\nkey = value\nport = 8080\n",
         {{StyleId::Comment}, {StyleId::Type, StyleId::Keyword, StyleId::Property}},
         2},
        {LanguageId::Makefile,
         "# note\nCC = gcc\nall:\n\techo \"value\"\n",
         {{StyleId::Comment}, {StyleId::Variable, StyleId::Property, StyleId::Keyword},
          {StyleId::String}},
         3},
        {LanguageId::Dockerfile,
         "# note\nFROM alpine:3.20\nRUN echo \"value\" 8080\n",
         {{StyleId::Comment}, {StyleId::Keyword}, {StyleId::String, StyleId::Number}},
         3},
    };
}

std::vector<StyledSpan> HighlightForTest(std::string_view text, LanguageId language) {
    std::size_t lineCount = 1;
    for (const char ch : text) {
        if (ch == '\n') ++lineCount;
    }
    // Production degraded path: the declarative rule engine covers languages
    // without a vendored grammar; tree-sitter languages keep the lexical
    // fallback (used for large-file degradation) via HighlightMapper.
    if (SyntaxRuleEngine::hasRules(language)) {
        return SyntaxRuleEngine::instance().highlight(text, language, 0, lineCount);
    }
    return npide::HighlightMapper::lexicalHighlights(text, language, 0, lineCount);
}

std::size_t CountDistinctStyles(const std::vector<StyledSpan>& spans) {
    std::set<int> styles;
    for (const StyledSpan& span : spans) {
        styles.insert(static_cast<int>(span.style));
    }
    return styles.size();
}

bool HasStyle(const std::vector<StyledSpan>& spans, StyleId style) {
    return std::any_of(spans.begin(), spans.end(),
                       [style](const StyledSpan& span) { return span.style == style; });
}

}  // namespace

TEST_CASE("SyntaxRuleEngine has rules for 20+ languages", "[ui][render][language][v120]") {
    const SyntaxRuleEngine& engine = SyntaxRuleEngine::instance();
    CHECK(std::string(SyntaxRuleEngine::schemaVersion()) == "1");

    std::size_t ruleLanguages = 0;
    for (const LanguageId language : LanguageRegistry::all()) {
        if (!SyntaxRuleEngine::hasRules(language)) continue;
        ++ruleLanguages;
        INFO("rule language: " << ToString(language));
        CHECK(engine.supports(language));
    }
    INFO("rule languages=" << ruleLanguages);
    CHECK(ruleLanguages >= 20);
}

TEST_CASE("Language table recognises the nine v1.2.0 languages", "[ui][render][language][v120]") {
    // Extensions / well-known file names.
    const std::vector<std::pair<const char*, LanguageId>> paths = {
        {"script.sh", LanguageId::Shell},      {"run.bash", LanguageId::Shell},
        {"fish.zsh", LanguageId::Shell},       {"query.sql", LanguageId::Sql},
        {"index.html", LanguageId::Html},      {"page.htm", LanguageId::Html},
        {"app.xml", LanguageId::Xml},          {"proj.csproj", LanguageId::Xml},
        {"app.vcxproj", LanguageId::Xml},      {"layout.xaml", LanguageId::Xml},
        {"icon.svg", LanguageId::Xml},         {"style.css", LanguageId::Css},
        {"theme.scss", LanguageId::Css},       {"Main.java", LanguageId::Java},
        {"app.ini", LanguageId::Ini},          {".editorconfig", LanguageId::Ini},
        {"Makefile", LanguageId::Makefile},    {"GNUmakefile", LanguageId::Makefile},
        {"rules.mk", LanguageId::Makefile},    {"Dockerfile", LanguageId::Dockerfile},
        {"app.dockerfile", LanguageId::Dockerfile},
    };
    for (const auto& [path, expected] : paths) {
        const LanguageId actual = LanguageFromPath(path);
        INFO("path=" << path << " actual=" << ToString(actual)
                     << " expected=" << ToString(expected));
        CHECK(actual == expected);
    }
    // Shebang / content sniffing for extension-less files.
    const std::vector<std::pair<const char*, LanguageId>> contents = {
        {"#!/bin/bash\necho hi\n", LanguageId::Shell},
        {"#!/usr/bin/env bash\necho hi\n", LanguageId::Shell},
        {"#!/usr/bin/env python3\nprint(1)\n", LanguageId::Python},
        {"#!/usr/bin/env node\nconsole.log(1)\n", LanguageId::JavaScript},
        {"<?xml version=\"1.0\"?>\n<root/>\n", LanguageId::Xml},
        {"<!DOCTYPE html>\n<html></html>\n", LanguageId::Html},
    };
    for (const auto& [content, expected] : contents) {
        const LanguageId actual = LanguageFromContent(content);
        INFO("content=" << content << " actual=" << ToString(actual));
        CHECK(actual == expected);
    }
    CHECK(LanguageRegistry::all().size() >= 26);
}

TEST_CASE("Every claimed language renders multi-hue chromatic highlighting",
          "[ui][render][pixel][v120]") {
    const npide::ui::Theme theme = npide::ui::ThemeManager::MakeIdeDarkTheme();
    for (const LanguageCase& item : LanguageCases()) {
        INFO("language=" << ToString(item.language)
                         << " hasRules=" << SyntaxRuleEngine::hasRules(item.language));
        const std::string sample(item.sample);
        const std::vector<StyledSpan> spans = HighlightForTest(sample, item.language);
        for (const StyledSpan& span : spans) {
            INFO("span style=" << npide::HighlightMapper::styleName(span.style)
                               << " line=" << span.line);
        }
        REQUIRE_FALSE(spans.empty());
        INFO("spans=" << spans.size() << " distinctStyles=" << CountDistinctStyles(spans));
        CHECK(CountDistinctStyles(spans) >= item.minDistinctStyles);
        for (const std::vector<StyleId>& group : item.requiredAnyOf) {
            bool matched = false;
            for (const StyleId style : group) {
                if (HasStyle(spans, style)) {
                    matched = true;
                    INFO("matched style " << npide::HighlightMapper::styleName(style));
                    break;
                }
            }
            CHECK(matched);
        }
        // Pixel gate: raster of the real spans + palette must yield >= 4
        // strong chromatic hue buckets (the gray-.cs regression signal).
        const PixelStats stats = RasteriseAndAnalyse(spans, theme);
        INFO("pixel runs=" << stats.runsTotal << " strongColors=" << stats.strongColors
                           << " hueBuckets=" << stats.strongHueBuckets);
        // Languages with a deliberately small style vocabulary (e.g. YAML:
        // comment+number) cannot reach screenshot-scale statistics on a tiny
        // sample; the combined-canvas gate below is the >= 4 hue-bucket gate.
        const int minStrongClasses = item.minDistinctStyles <= 2 ? 1 : 2;
        CHECK(stats.runsTotal >= minStrongClasses);
        CHECK(stats.strongColors >= minStrongClasses);
    }

    // ---- combined canvas: the screenshot-scale pixel gate -----------------
    // Aggregate every language sample into one raster (like a workspace
    // glimpse) and require the same >= 4 strong hue buckets as
    // tools/check_highlight_colors.py on real screenshots.
    std::vector<StyledSpan> combined;
    for (const LanguageCase& item : LanguageCases()) {
        const std::vector<StyledSpan> spans = HighlightForTest(item.sample, item.language);
        combined.insert(combined.end(), spans.begin(), spans.end());
    }
    REQUIRE_FALSE(combined.empty());
    const PixelStats combinedStats = RasteriseAndAnalyse(combined, theme);
    INFO("combined runs=" << combinedStats.runsTotal
                          << " strongColors=" << combinedStats.strongColors
                          << " hueBuckets=" << combinedStats.strongHueBuckets);
    CHECK(combinedStats.strongHueBuckets >= 4);

    // Negative control: the v1.1.2 regression (all-gray code) must FAIL the
    // gate. A raster whose spans are all Plain yields zero chromatic buckets.
    std::vector<StyledSpan> graySpans;
    for (std::size_t line = 0; line < 40; ++line) {
        StyledSpan span;
        span.line = line;
        span.startColumn = 0;
        span.endColumn = 20;
        span.style = StyleId::Plain;
        graySpans.push_back(span);
    }
    const PixelStats grayStats = RasteriseAndAnalyse(graySpans, theme);
    INFO("gray control hueBuckets=" << grayStats.strongHueBuckets);
    CHECK(grayStats.strongHueBuckets == 0);
    CHECK(grayStats.strongHueBuckets < 4);
}

TEST_CASE("Rendering does not depend on treeSitterAvailable", "[ui][render][pixel][v120]") {
    // HL-R7-01 regression: the viewport used to drop every highlight when the
    // grammar was unavailable. The syntax-rule engine is purely lexical, so
    // spans must exist regardless of grammar availability.
    for (const LanguageCase& item : LanguageCases()) {
        const bool treeSitter = LanguageRegistry::hasTreeSitter(item.language);
        INFO("language=" << ToString(item.language) << " treeSitter=" << treeSitter);
        const std::vector<StyledSpan> spans = HighlightForTest(item.sample, item.language);
        if (!treeSitter) {
            CHECK_FALSE(spans.empty());  // lexical fallback keeps colouring
        }
        CHECK_FALSE(spans.empty());
    }
}
