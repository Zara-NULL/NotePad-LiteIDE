// SPDX-License-Identifier: MIT
// Theme engine implementation: built-in palettes + JSON overrides + system mode.
#include "ui/ThemeManager.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <exception>
#include <fstream>
#include <sstream>
#include <string>

#include <nlohmann/json.hpp>

#include "core/PathUtil.hpp"
#include "platform/RegistryQuery.hpp"

namespace npide::ui {
namespace {

constexpr std::size_t kStyleCount = static_cast<std::size_t>(StyleId::Count);
constexpr const wchar_t* kPersonalizeKey =
    L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize";

const char* const kStyleNames[kStyleCount] = {
    "plain",       "keyword",  "type",       "function",  "string",   "number",
    "comment",     "operator", "punctuation", "preprocessor", "constant", "variable",
    "parameter",   "property", "macro",      "namespace", "tag",      "attribute",
    "heading",     "emphasis", "link",       "error",     "invalid"};

D2D1_COLOR_F JColor(const nlohmann::json& object, const char* key, D2D1_COLOR_F fallback) {
    if (!object.is_object()) return fallback;
    const auto it = object.find(key);
    if (it == object.end() || !it->is_string()) return fallback;
    return ParseColor(it->get<std::string>(), fallback);
}

void ApplyWindowTokens(const nlohmann::json& object, Theme* theme) {
    if (!object.is_object()) return;
    Theme& t = *theme;
    // Theme v2 elevation ladder + semantic tokens (GUI-SYS-02). v1 theme files
    // simply omit these keys and keep the built-in defaults.
    t.surfaceBase = JColor(object, "surfaceBase", t.surfaceBase);
    t.surfaceRaised = JColor(object, "surfaceRaised", t.surfaceRaised);
    t.surfaceElevated = JColor(object, "surfaceElevated", t.surfaceElevated);
    t.surfaceOverlay = JColor(object, "surfaceOverlay", t.surfaceOverlay);
    t.strokeInnerBorder = JColor(object, "strokeInnerBorder", t.strokeInnerBorder);
    t.focusRing = JColor(object, "focusRing", t.focusRing);
    t.badgeL1 = JColor(object, "badgeL1", t.badgeL1);
    t.badgeL2 = JColor(object, "badgeL2", t.badgeL2);
    t.badgeL3 = JColor(object, "badgeL3", t.badgeL3);
    t.bannerInfoBackground = JColor(object, "bannerInfoBackground", t.bannerInfoBackground);
    t.bannerInfoForeground = JColor(object, "bannerInfoForeground", t.bannerInfoForeground);
    t.bannerInfoAccent = JColor(object, "bannerInfoAccent", t.bannerInfoAccent);
    t.windowBackground = JColor(object, "windowBackground", t.windowBackground);
    t.windowBorder = JColor(object, "windowBorder", t.windowBorder);
    t.titleBarTop = JColor(object, "titleBarTop", t.titleBarTop);
    t.titleBarBottom = JColor(object, "titleBarBottom", t.titleBarBottom);
    t.titleBarForeground = JColor(object, "titleBarForeground", t.titleBarForeground);
    t.captionButtonHover = JColor(object, "captionButtonHover", t.captionButtonHover);
    t.captionButtonPressed = JColor(object, "captionButtonPressed", t.captionButtonPressed);
    t.closeButtonHover = JColor(object, "closeButtonHover", t.closeButtonHover);
    t.closeButtonPressed = JColor(object, "closeButtonPressed", t.closeButtonPressed);
    t.closeButtonForegroundHover =
        JColor(object, "closeButtonForegroundHover", t.closeButtonForegroundHover);
    t.tabBarBackground = JColor(object, "tabBarBackground", t.tabBarBackground);
    t.tabActiveBackground = JColor(object, "tabActiveBackground", t.tabActiveBackground);
    t.tabInactiveBackground = JColor(object, "tabInactiveBackground", t.tabInactiveBackground);
    t.tabHoverBackground = JColor(object, "tabHoverBackground", t.tabHoverBackground);
    t.tabActiveForeground = JColor(object, "tabActiveForeground", t.tabActiveForeground);
    t.tabInactiveForeground = JColor(object, "tabInactiveForeground", t.tabInactiveForeground);
    t.tabAccent = JColor(object, "tabAccent", t.tabAccent);
    t.tabDirtyDot = JColor(object, "tabDirtyDot", t.tabDirtyDot);
    t.tabBorder = JColor(object, "tabBorder", t.tabBorder);
    t.tabCloseHoverBackground = JColor(object, "tabCloseHoverBackground", t.tabCloseHoverBackground);
    t.menuBarBackground = JColor(object, "menuBarBackground", t.menuBarBackground);
    t.menuForeground = JColor(object, "menuForeground", t.menuForeground);
    t.menuHoverBackground = JColor(object, "menuHoverBackground", t.menuHoverBackground);
    t.menuSeparator = JColor(object, "menuSeparator", t.menuSeparator);
    t.panelBackground = JColor(object, "panelBackground", t.panelBackground);
    t.panelHeaderBackground = JColor(object, "panelHeaderBackground", t.panelHeaderBackground);
    t.panelBorder = JColor(object, "panelBorder", t.panelBorder);
    t.panelForeground = JColor(object, "panelForeground", t.panelForeground);
    t.panelMutedForeground = JColor(object, "panelMutedForeground", t.panelMutedForeground);
    t.panelSelectionBackground =
        JColor(object, "panelSelectionBackground", t.panelSelectionBackground);
    t.panelHoverBackground = JColor(object, "panelHoverBackground", t.panelHoverBackground);
    t.panelTabActiveForeground =
        JColor(object, "panelTabActiveForeground", t.panelTabActiveForeground);
    t.panelTabInactiveForeground =
        JColor(object, "panelTabInactiveForeground", t.panelTabInactiveForeground);
    t.badgeError = JColor(object, "badgeError", t.badgeError);
    t.badgeWarning = JColor(object, "badgeWarning", t.badgeWarning);
    t.popupBackground = JColor(object, "popupBackground", t.popupBackground);
    t.popupBorder = JColor(object, "popupBorder", t.popupBorder);
    t.popupForeground = JColor(object, "popupForeground", t.popupForeground);
    t.popupMutedForeground = JColor(object, "popupMutedForeground", t.popupMutedForeground);
    t.popupSelectionBackground =
        JColor(object, "popupSelectionBackground", t.popupSelectionBackground);
    t.popupSelectionForeground =
        JColor(object, "popupSelectionForeground", t.popupSelectionForeground);
    t.popupShadow = JColor(object, "popupShadow", t.popupShadow);
    t.bannerBackground = JColor(object, "bannerBackground", t.bannerBackground);
    t.bannerForeground = JColor(object, "bannerForeground", t.bannerForeground);
    t.bannerAccent = JColor(object, "bannerAccent", t.bannerAccent);
    t.bannerButtonBackground = JColor(object, "bannerButtonBackground", t.bannerButtonBackground);
    t.bannerButtonForeground = JColor(object, "bannerButtonForeground", t.bannerButtonForeground);
    t.accent = JColor(object, "accent", t.accent);
    t.accentHover = JColor(object, "accentHover", t.accentHover);
    t.accentPressed = JColor(object, "accentPressed", t.accentPressed);
    t.accentForeground = JColor(object, "accentForeground", t.accentForeground);
    t.controlBackground = JColor(object, "controlBackground", t.controlBackground);
    t.controlHoverBackground = JColor(object, "controlHoverBackground", t.controlHoverBackground);
    t.controlBorder = JColor(object, "controlBorder", t.controlBorder);
    t.statusBarBackground = JColor(object, "statusBarBackground", t.statusBarBackground);
    t.statusBarForeground = JColor(object, "statusBarForeground", t.statusBarForeground);
    t.statusBarHoverBackground =
        JColor(object, "statusBarHoverBackground", t.statusBarHoverBackground);
    t.statusBarPillBackground = JColor(object, "statusBarPillBackground", t.statusBarPillBackground);
    t.breadcrumbBackground = JColor(object, "breadcrumbBackground", t.breadcrumbBackground);
    t.breadcrumbForeground = JColor(object, "breadcrumbForeground", t.breadcrumbForeground);
    t.breadcrumbHoverBackground =
        JColor(object, "breadcrumbHoverBackground", t.breadcrumbHoverBackground);
    t.breadcrumbSeparator = JColor(object, "breadcrumbSeparator", t.breadcrumbSeparator);
    t.breadcrumbSymbolForeground =
        JColor(object, "breadcrumbSymbolForeground", t.breadcrumbSymbolForeground);
    t.error = JColor(object, "error", t.error);
    t.warning = JColor(object, "warning", t.warning);
    t.info = JColor(object, "info", t.info);
    t.hint = JColor(object, "hint", t.hint);
    t.squiggleError = JColor(object, "squiggleError", t.squiggleError);
    t.squiggleWarning = JColor(object, "squiggleWarning", t.squiggleWarning);
    t.scrollbarThumb = JColor(object, "scrollbarThumb", t.scrollbarThumb);
    t.scrollbarThumbHover = JColor(object, "scrollbarThumbHover", t.scrollbarThumbHover);
    t.scrollbarTrack = JColor(object, "scrollbarTrack", t.scrollbarTrack);
}

void ApplyCodeTokens(const nlohmann::json& object, CodeThemeTokens* tokens) {
    if (!object.is_object()) return;
    CodeThemeTokens& t = *tokens;
    t.editorBackground = JColor(object, "editorBackground", t.editorBackground);
    t.editorForeground = JColor(object, "editorForeground", t.editorForeground);
    t.gutterBackground = JColor(object, "gutterBackground", t.gutterBackground);
    t.gutterForeground = JColor(object, "gutterForeground", t.gutterForeground);
    t.gutterActiveForeground =
        JColor(object, "gutterActiveForeground", t.gutterActiveForeground);
    t.currentLineBackground = JColor(object, "currentLineBackground", t.currentLineBackground);
    t.selectionBackground = JColor(object, "selectionBackground", t.selectionBackground);
    t.selectionInactiveBackground =
        JColor(object, "selectionInactiveBackground", t.selectionInactiveBackground);
    t.caret = JColor(object, "caret", t.caret);
    t.indentGuide = JColor(object, "indentGuide", t.indentGuide);
    t.bracketMatchBackground =
        JColor(object, "bracketMatchBackground", t.bracketMatchBackground);
    t.findMatchBackground = JColor(object, "findMatchBackground", t.findMatchBackground);
    t.findCurrentMatchBackground =
        JColor(object, "findCurrentMatchBackground", t.findCurrentMatchBackground);
    t.imeUnderline = JColor(object, "imeUnderline", t.imeUnderline);
}

void ApplySyntaxTokens(const nlohmann::json& object, CodeThemeTokens* tokens) {
    if (!object.is_object()) return;
    for (std::size_t i = 0; i < kStyleCount; ++i) {
        const char* key = kStyleNames[i];
        if (key == nullptr) continue;
        tokens->syntax[i] = JColor(object, key, tokens->syntax[i]);
    }
}

std::string LowerCopy(std::string_view text) {
    std::string out(text);
    for (char& ch : out) {
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    }
    return out;
}

// SB-UI-T02 / USV-04: colour utilities used to keep external themes visible.
float LinearChannel(float value) {
    const float c = std::clamp(value, 0.0f, 1.0f);
    return c <= 0.04045f ? c / 12.92f : std::pow((c + 0.055f) / 1.055f, 2.4f);
}

float RelativeLuminance(const D2D1_COLOR_F& color) {
    return 0.2126f * LinearChannel(color.r) + 0.7152f * LinearChannel(color.g) +
           0.0722f * LinearChannel(color.b);
}

float ContrastRatio(const D2D1_COLOR_F& a, const D2D1_COLOR_F& b) {
    const float la = RelativeLuminance(a) + 0.05f;
    const float lb = RelativeLuminance(b) + 0.05f;
    return la > lb ? la / lb : lb / la;
}

void ClampMinAlpha(D2D1_COLOR_F* color, float minimum) {
    if (color->a < minimum) color->a = minimum;
}

void NudgeForegroundForContrast(D2D1_COLOR_F* foreground, const D2D1_COLOR_F& background,
                                float minimumRatio) {
    if (ContrastRatio(*foreground, background) >= minimumRatio) return;
    const bool darkBackground = RelativeLuminance(background) < 0.5f;
    D2D1_COLOR_F candidate = *foreground;
    for (int step = 1; step <= 10; ++step) {
        const float mix = static_cast<float>(step) / 10.0f;
        candidate.r = foreground->r + ((darkBackground ? 1.0f : 0.0f) - foreground->r) * mix;
        candidate.g = foreground->g + ((darkBackground ? 1.0f : 0.0f) - foreground->g) * mix;
        candidate.b = foreground->b + ((darkBackground ? 1.0f : 0.0f) - foreground->b) * mix;
        candidate.a = 1.0f;
        if (ContrastRatio(candidate, background) >= minimumRatio) {
            *foreground = candidate;
            return;
        }
    }
    *foreground = candidate;
}

constexpr std::size_t kMaxThemeFileBytes = 512u * 1024u;   // SB-UI-T03
constexpr std::size_t kMaxThemeFilesPerDirectory = 32u;    // SB-UI-T03

bool ReadThemeFileBytes(const std::filesystem::path& file, std::string* out, std::string* error) {
    std::error_code sizeError;
    const std::uintmax_t size = std::filesystem::file_size(file, sizeError);
    if (sizeError || size > kMaxThemeFileBytes) {
        if (error) {
            *error = "theme file rejected (too large or unreadable): " +
                     npide::path::PathToUtf8(file);
        }
        return false;
    }
    std::ifstream stream(file, std::ios::binary);
    if (!stream) {
        if (error) *error = "cannot open theme file: " + npide::path::PathToUtf8(file);
        return false;
    }
    std::ostringstream buffer;
    buffer << stream.rdbuf();
    *out = buffer.str();
    if (out->size() > kMaxThemeFileBytes) {
        if (error) *error = "theme file rejected (too large)";
        out->clear();
        return false;
    }
    return true;
}

}  // namespace

Theme ThemeManager::MakeNotepadLightTheme() {
    Theme t;
    t.name = "Notepad Light";
    t.dark = false;
    t.builtIn = true;
    CodeThemeTokens& code = t.code;
    code.editorBackground = ColorHex(0xFFFFFF);
    code.editorForeground = ColorHex(0x1B1B1B);
    code.gutterBackground = ColorHex(0xFFFFFF);
    code.gutterForeground = ColorHex(0x9A9A9A);
    code.gutterActiveForeground = ColorHex(0x1B1B1B);
    code.currentLineBackground = ColorHex(0xF5F7FA);
    code.selectionBackground = ColorHex(0xADD6FF);
    code.selectionInactiveBackground = ColorHex(0xE4E4E4);
    code.caret = ColorHex(0x1B1B1B);
    code.indentGuide = ColorHex(0xE8E8E8);
    code.bracketMatchBackground = ColorHex(0xDCEBFF);
    code.findMatchBackground = ColorHex(0xFFE9A8);
    code.findCurrentMatchBackground = ColorHex(0xFFC400);
    code.imeUnderline = ColorHex(0x005A9E);
    const D2D1_COLOR_F syntax[kStyleCount] = {
        ColorHex(0x1B1B1B),  // Plain
        ColorHex(0x0000FF),  // Keyword
        ColorHex(0x267F99),  // Type
        ColorHex(0x795E26),  // Function
        ColorHex(0xA31515),  // String
        ColorHex(0x098658),  // Number
        ColorHex(0x008000),  // Comment
        ColorHex(0x1B1B1B),  // Operator
        ColorHex(0x1B1B1B),  // Punctuation
        ColorHex(0x808080),  // Preprocessor
        ColorHex(0x0070C1),  // Constant
        ColorHex(0x001080),  // Variable
        ColorHex(0x001080),  // Parameter
        ColorHex(0x001080),  // Property
        ColorHex(0x795E26),  // Macro
        ColorHex(0x267F99),  // Namespace
        ColorHex(0x800000),  // Tag
        ColorHex(0xFF0000),  // Attribute
        ColorHex(0x0000FF),  // Heading
        ColorHex(0x1B1B1B),  // Emphasis
        ColorHex(0x0067C0),  // Link
        ColorHex(0xE13B2E),  // Error
        ColorHex(0xE13B2E),  // Invalid
    };
    for (std::size_t i = 0; i < kStyleCount; ++i) code.syntax[i] = syntax[i];
    // RAC-37 / UI-R6-01 / SR-13: the raw palette of this built-in theme is
    // normalised so every syntax token / code foreground is readable on
    // its own canvas (>= 4.5:1; High Contrast already exceeds 7:1 and is
    // left untouched by the "only raise" backstop). Keep the call here so
    // Make*Theme() is the single source of truth for JSON export and tests.
    ensureThemeContrast(&t);
    return t;
}

void ThemeManager::clampThemeVisibility(Theme* theme) {
    if (theme == nullptr) return;
    Theme& t = *theme;
    D2D1_COLOR_F* const surfaces[] = {&t.surfaceBase,  &t.surfaceRaised, &t.surfaceElevated,
                                      &t.surfaceOverlay, &t.panelBackground, &t.panelHeaderBackground,
                                      &t.popupBackground, &t.menuBarBackground, &t.tabActiveBackground,
                                      &t.controlBackground, &t.bannerBackground,
                                      &t.bannerInfoBackground, &t.bannerButtonBackground};
    for (D2D1_COLOR_F* color : surfaces) ClampMinAlpha(color, 0.92f);  // SB-UI-T02
    D2D1_COLOR_F* const warnings[] = {&t.error,    &t.warning,   &t.badgeError,
                                      &t.badgeWarning, &t.badgeL1, &t.badgeL2,
                                      &t.badgeL3, &t.squiggleError, &t.squiggleWarning,
                                      &t.bannerAccent, &t.bannerInfoAccent};
    for (D2D1_COLOR_F* color : warnings) ClampMinAlpha(color, 0.85f);  // SB-UI-T02
    // UI-R7-03 / SB-UI-T02: an external skin could keep high-contrast RGB values
    // but set the code foreground / syntax alpha to 0 (invisible text bypassing
    // the surface clamps above). Re-brighten the code canvas alpha channels:
    // normal tokens >= 0.92, warning/error tokens >= 0.85.
    ClampMinAlpha(&t.code.editorForeground, 0.92f);
    // v1.3.0 BR-67 / UI-R8-02: an external JSON that zeroes the code canvas
    // (editor/gutter backgrounds, gutter text or caret alpha) must not make the
    // editor appear "invisible" - clamp those channels too. Backgrounds keep a
    // near-opaque floor so the work surface never disappears.
    ClampMinAlpha(&t.code.editorBackground, 0.92f);
    ClampMinAlpha(&t.code.gutterBackground, 0.80f);
    ClampMinAlpha(&t.code.gutterForeground, 0.85f);
    // v1.4.0 (UI-R9-03 / BR-77 / T4.6): the active-line gutter number is drawn
    // on top of gutterBackground too; an external skin that zeroed its alpha
    // made the active line number invisible. Same floor as gutterForeground.
    ClampMinAlpha(&t.code.gutterActiveForeground, 0.85f);
    ClampMinAlpha(&t.code.caret, 0.85f);
    for (std::size_t index = 0; index < kStyleCount; ++index) {
        const bool warningToken = index == static_cast<std::size_t>(StyleId::Error) ||
                                  index == static_cast<std::size_t>(StyleId::Invalid) ||
                                  index == static_cast<std::size_t>(StyleId::Attribute);
        ClampMinAlpha(&t.code.syntax[index], warningToken ? 0.85f : 0.92f);
    }
}

void ThemeManager::ensureThemeContrast(Theme* theme) {
    if (theme == nullptr) return;
    Theme& t = *theme;
    constexpr float kBodyText = 4.5f;
    NudgeForegroundForContrast(&t.popupForeground, t.popupBackground, kBodyText);
    NudgeForegroundForContrast(&t.panelForeground, t.panelBackground, kBodyText);
    NudgeForegroundForContrast(&t.menuForeground, t.menuBarBackground, kBodyText);
    NudgeForegroundForContrast(&t.titleBarForeground, t.titleBarBottom, kBodyText);
    NudgeForegroundForContrast(&t.statusBarForeground, t.statusBarBackground, kBodyText);
    NudgeForegroundForContrast(&t.breadcrumbForeground, t.breadcrumbBackground, kBodyText);
    NudgeForegroundForContrast(&t.bannerForeground, t.bannerBackground, kBodyText);
    NudgeForegroundForContrast(&t.bannerInfoForeground, t.bannerInfoBackground, kBodyText);
    NudgeForegroundForContrast(&t.bannerButtonForeground, t.bannerButtonBackground, kBodyText);
    NudgeForegroundForContrast(&t.accentForeground, t.accent, 3.0f);
    NudgeForegroundForContrast(&t.tabActiveForeground, t.tabActiveBackground, kBodyText);
    NudgeForegroundForContrast(&t.tabInactiveForeground, t.tabBarBackground, 3.0f);
    // Control border must stay visible against its own fill (>= 3.0:1).
    if (ContrastRatio(t.controlBorder, t.controlBackground) < 3.0f) {
        NudgeForegroundForContrast(&t.controlBorder, t.controlBackground, 3.0f);
    }
    // UI-R6-01 / SR-13: the code canvas is themed independently from the
    // window, so an external skin may pair a dark editorBackground with an
    // inherited light-scheme syntax palette. Keep every syntax token, the
    // editor foreground and the gutter text >= 4.5:1 against the canvas.
    constexpr float kCodeText = 4.5f;
    NudgeForegroundForContrast(&t.code.editorForeground, t.code.editorBackground, kCodeText);
    NudgeForegroundForContrast(&t.code.gutterForeground, t.code.editorBackground, kCodeText);
    for (auto& syntaxColor : t.code.syntax) {
        NudgeForegroundForContrast(&syntaxColor, t.code.editorBackground, kCodeText);
    }
}

Theme ThemeManager::MakeSoftSlateDarkTheme() {
    Theme t = MakeIdeDarkTheme();
    t.name = "Soft Slate Dark";
    t.dark = true;
    t.builtIn = true;
    t.surfaceBase = ColorHex(0x22262B);
    t.surfaceRaised = ColorHex(0x282D33);
    t.surfaceElevated = ColorHex(0x2F353C);
    t.surfaceOverlay = ColorHex(0x363D45);
    t.strokeInnerBorder = ColorRGBA(0x14FFFFFF);
    t.focusRing = ColorHex(0x7CB8F2);
    t.windowBackground = ColorHex(0x22262B);
    t.windowBorder = ColorHex(0x1A1E22);
    t.titleBarTop = ColorHex(0x272C32);
    t.titleBarBottom = ColorHex(0x22262B);
    t.titleBarForeground = ColorHex(0xE4E8EC);
    t.tabBarBackground = ColorHex(0x22262B);
    t.tabActiveBackground = ColorHex(0x2F353C);
    t.tabHoverBackground = ColorHex(0x2A3036);
    t.tabActiveForeground = ColorHex(0xE8ECEF);
    t.tabInactiveForeground = ColorHex(0x98A2AC);
    t.tabAccent = ColorHex(0x7CB8F2);
    t.tabDirtyDot = ColorHex(0x7CB8F2);
    t.tabBorder = ColorHex(0x1A1E22);
    t.tabCloseHoverBackground = ColorHex(0x3B434C);
    t.menuBarBackground = ColorHex(0x22262B);
    t.menuForeground = ColorHex(0xE4E8EC);
    t.menuHoverBackground = ColorHex(0x333A42);
    t.menuSeparator = ColorHex(0x3B434C);
    t.panelBackground = ColorHex(0x1F2328);
    t.panelHeaderBackground = ColorHex(0x272C32);
    t.panelBorder = ColorHex(0x353C44);
    t.panelForeground = ColorHex(0xD2D8DE);
    t.panelMutedForeground = ColorHex(0x98A2AC);
    t.panelHoverBackground = ColorHex(0x2C3238);
    t.panelSelectionBackground = ColorHex(0x28445C);
    t.popupBackground = ColorHex(0x2B3138);
    t.popupBorder = ColorHex(0x424A53);
    t.popupForeground = ColorHex(0xE8ECEF);
    t.popupMutedForeground = ColorHex(0x98A2AC);
    t.popupSelectionBackground = ColorHex(0x34506B);
    t.popupSelectionForeground = ColorHex(0xFFFFFF);
    t.popupShadow = ColorRGBA(0x80000000);
    t.bannerBackground = ColorHex(0x2B261A);
    t.bannerForeground = ColorHex(0xF2E6C8);
    t.bannerAccent = ColorHex(0xE0A94A);
    t.bannerButtonBackground = ColorHex(0x3A3320);
    t.bannerButtonForeground = ColorHex(0xF2D9A0);
    t.bannerInfoBackground = ColorHex(0x17242F);
    t.bannerInfoForeground = ColorHex(0xD8E6F2);
    t.bannerInfoAccent = ColorHex(0x7CB8F2);
    t.accent = ColorHex(0x7CB8F2);
    t.accentHover = ColorHex(0x95C8F7);
    t.accentPressed = ColorHex(0x5FA3E0);
    t.accentForeground = ColorHex(0x14202A);
    t.controlBackground = ColorHex(0x2F353C);
    t.controlHoverBackground = ColorHex(0x3A424B);
    t.controlBorder = ColorHex(0x56606B);
    t.badgeL1 = ColorHex(0x7BC97B);
    t.badgeL2 = ColorHex(0x7CB8F2);
    t.badgeL3 = ColorHex(0xE0A94A);
    t.statusBarBackground = ColorHex(0x1B1F23);
    t.statusBarForeground = ColorHex(0xC2C9D1);
    t.statusBarHoverBackground = ColorHex(0x2C3238);
    t.statusBarPillBackground = ColorHex(0x2F353C);
    t.breadcrumbBackground = ColorHex(0x1F2328);
    t.breadcrumbForeground = ColorHex(0xAAB4BE);
    t.breadcrumbHoverBackground = ColorHex(0x2C3238);
    t.breadcrumbSeparator = ColorHex(0x6E7882);
    t.breadcrumbSymbolForeground = ColorHex(0x7CB8F2);
    t.error = ColorHex(0xF29B8F);
    t.warning = ColorHex(0xD9BB6E);
    t.info = ColorHex(0x7CB8F2);
    t.hint = ColorHex(0x98A2AC);
    t.squiggleError = ColorHex(0xF29B8F);
    t.squiggleWarning = ColorHex(0xD9BB6E);
    t.scrollbarThumb = ColorHex(0x4A525B);
    t.scrollbarThumbHover = ColorHex(0x626C77);
    t.scrollbarTrack = ColorHex(0x1F2328);
    CodeThemeTokens& code = t.code;
    code.editorBackground = ColorHex(0x1F2328);
    code.editorForeground = ColorHex(0xD2D8DE);
    code.gutterBackground = ColorHex(0x1F2328);
    code.gutterForeground = ColorHex(0x6E7882);
    code.gutterActiveForeground = ColorHex(0xD2D8DE);
    code.currentLineBackground = ColorHex(0x282D33);
    code.selectionBackground = ColorHex(0x2F4C63);
    code.selectionInactiveBackground = ColorHex(0x353C44);
    code.caret = ColorHex(0xE0E6EB);
    code.indentGuide = ColorHex(0x353C44);
    code.bracketMatchBackground = ColorHex(0x3A4650);
    code.findMatchBackground = ColorHex(0x5A4A1E);
    code.findCurrentMatchBackground = ColorHex(0x8A6A24);
    code.imeUnderline = ColorHex(0x7CB8F2);
    // RAC-37 / UI-R6-01 / SR-13: the raw palette of this built-in theme is
    // normalised so every syntax token / code foreground is readable on
    // its own canvas (>= 4.5:1; High Contrast already exceeds 7:1 and is
    // left untouched by the "only raise" backstop). Keep the call here so
    // Make*Theme() is the single source of truth for JSON export and tests.
    ensureThemeContrast(&t);
    return t;
}

Theme ThemeManager::MakeWarmPaperLightTheme() {
    Theme t = MakeNotepadLightTheme();
    t.name = "Warm Paper Light";
    t.dark = false;
    t.builtIn = true;
    t.surfaceBase = ColorHex(0xF6F1E7);
    t.surfaceRaised = ColorHex(0xFBF7EF);
    t.surfaceElevated = ColorHex(0xFFFDF8);
    t.surfaceOverlay = ColorHex(0xFFFFFF);
    t.strokeInnerBorder = ColorRGBA(0x14000000);
    t.focusRing = ColorHex(0x8A5200);
    t.windowBackground = ColorHex(0xF6F1E7);
    t.windowBorder = ColorHex(0xE4DCCB);
    t.titleBarTop = ColorHex(0xFBF7EF);
    t.titleBarBottom = ColorHex(0xF4EEE2);
    t.titleBarForeground = ColorHex(0x2B2418);
    t.captionButtonHover = ColorHex(0xEDE5D6);
    t.captionButtonPressed = ColorHex(0xE2D8C6);
    t.tabBarBackground = ColorHex(0xF6F1E7);
    t.tabActiveBackground = ColorHex(0xFFFDF8);
    t.tabHoverBackground = ColorHex(0xEDE5D6);
    t.tabActiveForeground = ColorHex(0x2B2418);
    t.tabInactiveForeground = ColorHex(0x6B6152);
    t.tabAccent = ColorHex(0x8A5200);
    t.tabDirtyDot = ColorHex(0x8A5200);
    t.tabBorder = ColorHex(0xE4DCCB);
    t.tabCloseHoverBackground = ColorHex(0xE2D8C6);
    t.menuBarBackground = ColorHex(0xF6F1E7);
    t.menuForeground = ColorHex(0x2B2418);
    t.menuHoverBackground = ColorHex(0xEDE5D6);
    t.menuSeparator = ColorHex(0xDCD3C2);
    t.panelBackground = ColorHex(0xFBF7EF);
    t.panelHeaderBackground = ColorHex(0xF2ECDF);
    t.panelBorder = ColorHex(0xE0D7C5);
    t.panelForeground = ColorHex(0x2B2418);
    t.panelMutedForeground = ColorHex(0x6B6152);
    t.panelHoverBackground = ColorHex(0xF0E9DB);
    t.panelSelectionBackground = ColorHex(0xF2E2C4);
    t.popupBackground = ColorHex(0xFFFDF8);
    t.popupBorder = ColorHex(0xDCD3C2);
    t.popupForeground = ColorHex(0x2B2418);
    t.popupMutedForeground = ColorHex(0x6B6152);
    t.popupSelectionBackground = ColorHex(0xF2E2C4);
    t.popupSelectionForeground = ColorHex(0x2B2418);
    t.popupShadow = ColorRGBA(0x24000000);
    t.bannerBackground = ColorHex(0xFFF8E6);
    t.bannerForeground = ColorHex(0x3A2E12);
    t.bannerAccent = ColorHex(0xB86E00);
    t.bannerButtonBackground = ColorHex(0xFFFFFF);
    t.bannerButtonForeground = ColorHex(0x8A5200);
    t.bannerInfoBackground = ColorHex(0xEAF3FF);
    t.bannerInfoForeground = ColorHex(0x1B2A3A);
    t.bannerInfoAccent = ColorHex(0x0067C0);
    t.accent = ColorHex(0x8A5200);
    t.accentHover = ColorHex(0x9E6208);
    t.accentPressed = ColorHex(0x744500);
    t.accentForeground = ColorHex(0xFFFDF8);
    t.controlBackground = ColorHex(0xFFFDF8);
    t.controlHoverBackground = ColorHex(0xF6EFE2);
    t.controlBorder = ColorHex(0xD8CFBD);
    t.badgeL1 = ColorHex(0x2F6B2F);
    t.badgeL2 = ColorHex(0x1F5D91);
    t.badgeL3 = ColorHex(0x9A5B00);
    t.statusBarBackground = ColorHex(0xF4EEE2);
    t.statusBarForeground = ColorHex(0x4A4234);
    t.statusBarHoverBackground = ColorHex(0xEDE5D6);
    t.statusBarPillBackground = ColorHex(0xECE4D4);
    t.breadcrumbBackground = ColorHex(0xFBF7EF);
    t.breadcrumbForeground = ColorHex(0x4A4234);
    t.breadcrumbHoverBackground = ColorHex(0xEDE5D6);
    t.breadcrumbSeparator = ColorHex(0x8A8070);
    t.breadcrumbSymbolForeground = ColorHex(0x8A5200);
    t.error = ColorHex(0xB22A1C);
    t.warning = ColorHex(0x8A5B00);
    t.info = ColorHex(0x1F5D91);
    t.hint = ColorHex(0x6B6152);
    t.squiggleError = ColorHex(0xC42B1C);
    t.squiggleWarning = ColorHex(0xA87000);
    t.scrollbarThumb = ColorHex(0xCFC5B2);
    t.scrollbarThumbHover = ColorHex(0xB5A992);
    t.scrollbarTrack = ColorHex(0xF6F1E7);
    CodeThemeTokens& code = t.code;
    code.editorBackground = ColorHex(0xFFFDF8);
    code.editorForeground = ColorHex(0x2B2418);
    code.gutterBackground = ColorHex(0xFFFDF8);
    code.gutterForeground = ColorHex(0x9A9080);
    code.gutterActiveForeground = ColorHex(0x2B2418);
    code.currentLineBackground = ColorHex(0xF8F1E4);
    code.selectionBackground = ColorHex(0xF2D9A8);
    code.selectionInactiveBackground = ColorHex(0xEEE6D6);
    code.caret = ColorHex(0x2B2418);
    code.indentGuide = ColorHex(0xEAE2D2);
    code.bracketMatchBackground = ColorHex(0xF6E7C8);
    code.findMatchBackground = ColorHex(0xFFE9A8);
    code.findCurrentMatchBackground = ColorHex(0xFFC400);
    code.imeUnderline = ColorHex(0x8A5200);
    // RAC-37 / UI-R6-01 / SR-13: the raw palette of this built-in theme is
    // normalised so every syntax token / code foreground is readable on
    // its own canvas (>= 4.5:1; High Contrast already exceeds 7:1 and is
    // left untouched by the "only raise" backstop). Keep the call here so
    // Make*Theme() is the single source of truth for JSON export and tests.
    ensureThemeContrast(&t);
    return t;
}

Theme ThemeManager::MakeHighContrastTheme() {
    Theme t = MakeNotepadLightTheme();
    t.name = "High Contrast";
    t.dark = true;
    t.builtIn = true;
    t.surfaceBase = ColorHex(0x000000);
    t.surfaceRaised = ColorHex(0x000000);
    t.surfaceElevated = ColorHex(0x000000);
    t.surfaceOverlay = ColorHex(0x000000);
    t.strokeInnerBorder = ColorHex(0xFFFFFF);
    t.focusRing = ColorHex(0xFFD700);
    t.windowBackground = ColorHex(0x000000);
    t.windowBorder = ColorHex(0xFFFFFF);
    t.titleBarTop = ColorHex(0x000000);
    t.titleBarBottom = ColorHex(0x000000);
    t.titleBarForeground = ColorHex(0xFFFFFF);
    t.captionButtonHover = ColorHex(0x1A1A1A);
    t.captionButtonPressed = ColorHex(0x333333);
    t.tabBarBackground = ColorHex(0x000000);
    t.tabActiveBackground = ColorHex(0x000000);
    t.tabHoverBackground = ColorHex(0x1A1A1A);
    t.tabActiveForeground = ColorHex(0xFFFFFF);
    t.tabInactiveForeground = ColorHex(0xD0D0D0);
    t.tabAccent = ColorHex(0xFFD700);
    t.tabDirtyDot = ColorHex(0xFFD700);
    t.tabBorder = ColorHex(0xFFFFFF);
    t.tabCloseHoverBackground = ColorHex(0x333333);
    t.menuBarBackground = ColorHex(0x000000);
    t.menuForeground = ColorHex(0xFFFFFF);
    t.menuHoverBackground = ColorHex(0x1A1A1A);
    t.menuSeparator = ColorHex(0xFFFFFF);
    t.panelBackground = ColorHex(0x000000);
    t.panelHeaderBackground = ColorHex(0x000000);
    t.panelBorder = ColorHex(0xFFFFFF);
    t.panelForeground = ColorHex(0xFFFFFF);
    t.panelMutedForeground = ColorHex(0xD0D0D0);
    t.panelHoverBackground = ColorHex(0x1A1A1A);
    t.panelSelectionBackground = ColorHex(0x003B6F);
    t.popupBackground = ColorHex(0x000000);
    t.popupBorder = ColorHex(0xFFFFFF);
    t.popupForeground = ColorHex(0xFFFFFF);
    t.popupMutedForeground = ColorHex(0xD0D0D0);
    t.popupSelectionBackground = ColorHex(0x003B6F);
    t.popupSelectionForeground = ColorHex(0xFFFFFF);
    t.popupShadow = ColorRGBA(0xF0000000);
    t.bannerBackground = ColorHex(0x2B2516);
    t.bannerForeground = ColorHex(0xFFFFFF);
    t.bannerAccent = ColorHex(0xFFD700);
    t.bannerButtonBackground = ColorHex(0x000000);
    t.bannerButtonForeground = ColorHex(0xFFD700);
    t.bannerInfoBackground = ColorHex(0x001B33);
    t.bannerInfoForeground = ColorHex(0xFFFFFF);
    t.bannerInfoAccent = ColorHex(0xFFD700);
    t.accent = ColorHex(0xFFD700);
    t.accentHover = ColorHex(0xFFE45C);
    t.accentPressed = ColorHex(0xE0BE00);
    t.accentForeground = ColorHex(0x000000);
    t.controlBackground = ColorHex(0x000000);
    t.controlHoverBackground = ColorHex(0x1A1A1A);
    t.controlBorder = ColorHex(0xFFFFFF);
    t.badgeL1 = ColorHex(0x00FF00);
    t.badgeL2 = ColorHex(0x00BFFF);
    t.badgeL3 = ColorHex(0xFFD700);
    t.statusBarBackground = ColorHex(0x000000);
    t.statusBarForeground = ColorHex(0xFFFFFF);
    t.statusBarHoverBackground = ColorHex(0x1A1A1A);
    t.statusBarPillBackground = ColorHex(0x1A1A1A);
    t.breadcrumbBackground = ColorHex(0x000000);
    t.breadcrumbForeground = ColorHex(0xFFFFFF);
    t.breadcrumbHoverBackground = ColorHex(0x1A1A1A);
    t.breadcrumbSeparator = ColorHex(0xFFFFFF);
    t.breadcrumbSymbolForeground = ColorHex(0xFFD700);
    t.error = ColorHex(0xFF6B6B);
    t.warning = ColorHex(0xFFD700);
    t.info = ColorHex(0x6BCBFF);
    t.hint = ColorHex(0xD0D0D0);
    t.squiggleError = ColorHex(0xFF6B6B);
    t.squiggleWarning = ColorHex(0xFFD700);
    t.scrollbarThumb = ColorHex(0xFFFFFF);
    t.scrollbarThumbHover = ColorHex(0xFFD700);
    t.scrollbarTrack = ColorHex(0x000000);
    CodeThemeTokens& code = t.code;
    code.editorBackground = ColorHex(0x000000);
    code.editorForeground = ColorHex(0xFFFFFF);
    code.gutterBackground = ColorHex(0x000000);
    code.gutterForeground = ColorHex(0xC8C8C8);
    code.gutterActiveForeground = ColorHex(0xFFD700);
    code.currentLineBackground = ColorHex(0x1A1A1A);
    code.selectionBackground = ColorHex(0x003B6F);
    code.selectionInactiveBackground = ColorHex(0x262626);
    code.caret = ColorHex(0xFFFFFF);
    code.indentGuide = ColorHex(0x4A4A4A);
    code.bracketMatchBackground = ColorHex(0x003B6F);
    code.findMatchBackground = ColorHex(0x6B5600);
    code.findCurrentMatchBackground = ColorHex(0xFFD700);
    code.imeUnderline = ColorHex(0xFFD700);
    // UI-R6-01 / SR-13: the light-scheme syntax palette inherited from
    // MakeNotepadLightTheme() is nearly invisible on the pure black canvas
    // (e.g. Operator #1B1B1B is 1.12:1). Every one of the 23 StyleId slots is
    // therefore restated here with a bright colour whose contrast ratio against
    // #000000 is >= 7.0:1 (WCAG AAA for large text); operators, punctuation and
    // plain text are pure white so brackets/semicolons never disappear.
    const D2D1_COLOR_F highContrastSyntax[kStyleCount] = {
        ColorHex(0xFFFFFF),  // Plain            21.00:1
        ColorHex(0xFFD700),  // Keyword          14.97:1
        ColorHex(0x66D9FF),  // Type             12.93:1
        ColorHex(0xFFC878),  // Function         13.78:1
        ColorHex(0x9CFF9C),  // String           17.20:1
        ColorHex(0xFFA07A),  // Number           10.56:1
        ColorHex(0xB9B9B9),  // Comment          10.70:1
        ColorHex(0xFFFFFF),  // Operator         21.00:1
        ColorHex(0xFFFFFF),  // Punctuation      21.00:1
        ColorHex(0xFF9ED2),  // Preprocessor     11.07:1
        ColorHex(0x7FE7FF),  // Constant         14.78:1
        ColorHex(0xFFE66E),  // Variable         16.80:1
        ColorHex(0xFFD1A3),  // Parameter        14.90:1
        ColorHex(0xC8A2FF),  // Property         10.07:1
        ColorHex(0xFFB3B3),  // Macro            12.35:1
        ColorHex(0x66FFE0),  // Namespace        16.95:1
        ColorHex(0xFF9F7F),  // Tag              10.52:1
        ColorHex(0xFFD700),  // Attribute        14.97:1
        ColorHex(0xFFFFFF),  // Heading          21.00:1
        ColorHex(0xFFFF99),  // Emphasis         20.02:1
        ColorHex(0x80D4FF),  // Link             12.78:1
        ColorHex(0xFF8080),  // Error             8.65:1
        ColorHex(0xFF8080),  // Invalid           8.65:1
    };
    for (std::size_t i = 0; i < kStyleCount; ++i) code.syntax[i] = highContrastSyntax[i];
    // RAC-37 / UI-R6-01 / SR-13: the raw palette of this built-in theme is
    // normalised so every syntax token / code foreground is readable on
    // its own canvas (>= 4.5:1; High Contrast already exceeds 7:1 and is
    // left untouched by the "only raise" backstop). Keep the call here so
    // Make*Theme() is the single source of truth for JSON export and tests.
    ensureThemeContrast(&t);
    return t;
}

Theme ThemeManager::MakeIdeDarkTheme() {
    Theme t;
    t.name = "IDE Dark";
    t.dark = true;
    t.builtIn = true;
    t.windowBackground = ColorHex(0x202020);
    t.windowBorder = ColorHex(0x1A1A1A);
    t.titleBarTop = ColorHex(0x272727);
    t.titleBarBottom = ColorHex(0x202020);
    t.titleBarForeground = ColorHex(0xEAEAEA);
    t.captionButtonHover = ColorHex(0x333333);
    t.captionButtonPressed = ColorHex(0x3D3D3D);
    t.closeButtonHover = ColorHex(0xC42B1C);
    t.closeButtonPressed = ColorHex(0xB22A1C);
    t.closeButtonForegroundHover = ColorHex(0xFFFFFF);
    t.tabBarBackground = ColorHex(0x202020);
    t.tabActiveBackground = ColorHex(0x2D2D2D);
    t.tabInactiveBackground = ColorHex(0x000000, 0.0f);
    t.tabHoverBackground = ColorHex(0x2A2A2A);
    t.tabActiveForeground = ColorHex(0xEAEAEA);
    t.tabInactiveForeground = ColorHex(0x9A9A9A);
    t.tabAccent = ColorHex(0x4CC2FF);
    t.tabDirtyDot = ColorHex(0x4CC2FF);
    t.tabBorder = ColorHex(0x1A1A1A);
    t.tabCloseHoverBackground = ColorHex(0x3D3D3D);
    t.menuBarBackground = ColorHex(0x202020);
    t.menuForeground = ColorHex(0xEAEAEA);
    t.menuHoverBackground = ColorHex(0x333333);
    t.menuSeparator = ColorHex(0x3A3A3A);
    t.panelBackground = ColorHex(0x1E1E1E);
    t.panelHeaderBackground = ColorHex(0x262626);
    t.panelBorder = ColorHex(0x333333);
    t.panelForeground = ColorHex(0xD4D4D4);
    t.panelMutedForeground = ColorHex(0x9A9A9A);
    t.panelSelectionBackground = ColorHex(0x094771);
    t.panelHoverBackground = ColorHex(0x2A2D2E);
    t.panelTabActiveForeground = ColorHex(0xEAEAEA);
    t.panelTabInactiveForeground = ColorHex(0x9A9A9A);
    t.badgeError = ColorHex(0xF48771);
    t.badgeWarning = ColorHex(0xCCA700);
    t.popupBackground = ColorHex(0x252526);
    t.popupBorder = ColorHex(0x454545);
    t.popupForeground = ColorHex(0xEAEAEA);
    t.popupMutedForeground = ColorHex(0x9A9A9A);
    t.popupSelectionBackground = ColorHex(0x04395E);
    t.popupSelectionForeground = ColorHex(0xFFFFFF);
    t.popupShadow = ColorRGBA(0x80000000);
    t.bannerBackground = ColorHex(0x33290A);
    t.bannerForeground = ColorHex(0xEAEAEA);
    t.bannerAccent = ColorHex(0x4CC2FF);
    t.bannerButtonBackground = ColorHex(0x3A3A3A);
    t.bannerButtonForeground = ColorHex(0xEAEAEA);
    t.accent = ColorHex(0x4CC2FF);
    t.accentHover = ColorHex(0x6FD0FF);
    t.accentPressed = ColorHex(0x2FA8E0);
    t.accentForeground = ColorHex(0x102A3A);
    t.controlBackground = ColorHex(0x2D2D2D);
    t.controlHoverBackground = ColorHex(0x3A3A3A);
    t.controlBorder = ColorHex(0x4A4A4A);
    t.statusBarBackground = ColorHex(0x181818);
    t.statusBarForeground = ColorHex(0xC8C8C8);
    t.statusBarHoverBackground = ColorHex(0x2A2A2A);
    t.statusBarPillBackground = ColorHex(0x2D2D2D);
    t.breadcrumbBackground = ColorHex(0x1E1E1E);
    t.breadcrumbForeground = ColorHex(0xB0B0B0);
    t.breadcrumbHoverBackground = ColorHex(0x2A2A2A);
    t.breadcrumbSeparator = ColorHex(0x6A6A6A);
    t.breadcrumbSymbolForeground = ColorHex(0x4CC2FF);
    t.error = ColorHex(0xF48771);
    t.warning = ColorHex(0xCCA700);
    t.info = ColorHex(0x4CC2FF);
    t.hint = ColorHex(0x9A9A9A);
    t.squiggleError = ColorHex(0xF48771);
    t.squiggleWarning = ColorHex(0xD7BA7D);
    t.scrollbarThumb = ColorHex(0x424242);
    t.scrollbarThumbHover = ColorHex(0x5A5A5A);
    t.scrollbarTrack = ColorHex(0x1E1E1E);
    // Theme v2 elevation + semantic tokens.
    t.surfaceBase = ColorHex(0x202020);
    t.surfaceRaised = ColorHex(0x262626);
    t.surfaceElevated = ColorHex(0x2D2D2D);
    t.surfaceOverlay = ColorHex(0x333333);
    t.strokeInnerBorder = ColorRGBA(0x14FFFFFF);
    t.focusRing = ColorHex(0x4CC2FF);
    t.badgeL1 = ColorHex(0x6FBF73);
    t.badgeL2 = ColorHex(0x4CC2FF);
    t.badgeL3 = ColorHex(0xE0A94A);
    t.bannerBackground = ColorHex(0x2B2516);
    t.bannerForeground = ColorHex(0xF2E6C8);
    t.bannerAccent = ColorHex(0xE0A94A);
    t.bannerButtonBackground = ColorHex(0x3A3220);
    t.bannerButtonForeground = ColorHex(0xF2D9A0);
    t.bannerInfoBackground = ColorHex(0x17242F);
    t.bannerInfoForeground = ColorHex(0xD8E6F2);
    t.bannerInfoAccent = ColorHex(0x4CC2FF);
    CodeThemeTokens& code = t.code;
    code.editorBackground = ColorHex(0x1E1E1E);
    code.editorForeground = ColorHex(0xD4D4D4);
    code.gutterBackground = ColorHex(0x1E1E1E);
    code.gutterForeground = ColorHex(0x6A6A6A);
    code.gutterActiveForeground = ColorHex(0xC8C8C8);
    code.currentLineBackground = ColorHex(0x262626);
    code.selectionBackground = ColorHex(0x264F78);
    code.selectionInactiveBackground = ColorHex(0x3A3D41);
    code.caret = ColorHex(0xAEAFAD);
    code.indentGuide = ColorHex(0x2D2D2D);
    code.bracketMatchBackground = ColorHex(0x3A3D41);
    code.findMatchBackground = ColorHex(0x623315);
    code.findCurrentMatchBackground = ColorHex(0x9E6A03);
    code.imeUnderline = ColorHex(0x4CC2FF);
    const D2D1_COLOR_F syntax[kStyleCount] = {
        ColorHex(0xD4D4D4),  // Plain
        ColorHex(0x569CD6),  // Keyword
        ColorHex(0x4EC9B0),  // Type
        ColorHex(0xDCDCAA),  // Function
        ColorHex(0xCE9178),  // String
        ColorHex(0xB5CEA8),  // Number
        ColorHex(0x6A9955),  // Comment
        ColorHex(0xD4D4D4),  // Operator
        ColorHex(0xD4D4D4),  // Punctuation
        ColorHex(0x9B9B9B),  // Preprocessor
        ColorHex(0x4FC1FF),  // Constant
        ColorHex(0x9CDCFE),  // Variable
        ColorHex(0x9CDCFE),  // Parameter
        ColorHex(0x9CDCFE),  // Property
        ColorHex(0xDCDCAA),  // Macro
        ColorHex(0x4EC9B0),  // Namespace
        ColorHex(0x569CD6),  // Tag
        ColorHex(0x4FC1FF),  // Attribute
        ColorHex(0x569CD6),  // Heading
        ColorHex(0xD4D4D4),  // Emphasis
        ColorHex(0x4CC2FF),  // Link
        ColorHex(0xF48771),  // Error
        ColorHex(0xF48771),  // Invalid
    };
    for (std::size_t i = 0; i < kStyleCount; ++i) code.syntax[i] = syntax[i];
    // RAC-37 / UI-R6-01 / SR-13: the raw palette of this built-in theme is
    // normalised so every syntax token / code foreground is readable on
    // its own canvas (>= 4.5:1; High Contrast already exceeds 7:1 and is
    // left untouched by the "only raise" backstop). Keep the call here so
    // Make*Theme() is the single source of truth for JSON export and tests.
    ensureThemeContrast(&t);
    return t;
}

bool ThemeManager::initialize(const std::filesystem::path& themesDirectory, std::string* error) {
    themeDirectory_ = themesDirectory;
    light_ = MakeNotepadLightTheme();
    dark_ = MakeIdeDarkTheme();
    softSlateDark_ = MakeSoftSlateDarkTheme();
    warmPaperLight_ = MakeWarmPaperLightTheme();
    highContrast_ = MakeHighContrastTheme();
    // RAC-37 / UI-R6-01 / SR-13: the >= 4.5:1 code-canvas readability backstop
    // applies to EVERY built-in theme, not only to externally loaded skins.
    // High Contrast already satisfies its stricter >= 7:1 palette here (the
    // backstop only raises colours that fall below 4.5:1), while the light/dark
    // palettes get their sub-threshold tokens (e.g. Notepad Light preprocessor
    // 3.95:1) brightened automatically.
    ensureThemeContrast(&light_);
    ensureThemeContrast(&dark_);
    ensureThemeContrast(&softSlateDark_);
    ensureThemeContrast(&warmPaperLight_);
    ensureThemeContrast(&highContrast_);
    namedTheme_.clear();
    external_.clear();
    std::string osDarkError;
    systemDark_ = systemUsesDarkTheme();
    (void)osDarkError;
    if (error) error->clear();
#if defined(NPIDE_STANDALONE_EMBED_ONLY)
    // Strict single-exe product (Q-05): themes are compiled in; no external
    // themes/ directory is consulted even if one is present next to the exe.
    (void)themesDirectory;
    embedOnly_ = true;
#else
    embedOnly_ = false;
    loadThemeDirectory(themesDirectory, error);
#endif
    rebuildActive();
    return true;
}

bool ThemeManager::loadThemeDirectory(const std::filesystem::path& directory, std::string* error) {
    std::error_code ec;
    if (!std::filesystem::is_directory(directory, ec)) return false;
    std::vector<std::filesystem::path> files;
    for (const auto& entry : std::filesystem::directory_iterator(directory, ec)) {
        std::error_code statusError;
        const auto status = entry.symlink_status(statusError);
        if (statusError || !std::filesystem::is_regular_file(status)) continue;
        if (entry.path().extension() != ".json") continue;
        files.push_back(entry.path());
        if (files.size() >= kMaxThemeFilesPerDirectory) break;  // SB-UI-T03
    }
    std::sort(files.begin(), files.end());
    for (const auto& file : files) {
        std::string localError;
        if (!loadThemeFile(file, &localError) && error != nullptr) {
            if (!error->empty()) *error += "; ";
            *error += localError;
        }
    }
    return true;
}

const Theme* ThemeManager::findTheme(std::string_view name) const {
    const std::string lower = LowerCopy(name);
    // Portable product: an external themes/*.json with the same name overrides
    // the embedded preset (BR-07 external theme hot-override requirement).
    if (!embedOnly_) {
        for (const auto& theme : external_) {
            if (LowerCopy(theme.name) == lower) return &theme;
        }
    }
    if (LowerCopy(light_.name) == lower) return &light_;
    if (LowerCopy(dark_.name) == lower) return &dark_;
    if (LowerCopy(softSlateDark_.name) == lower) return &softSlateDark_;
    if (LowerCopy(warmPaperLight_.name) == lower) return &warmPaperLight_;
    if (LowerCopy(highContrast_.name) == lower) return &highContrast_;
    if (embedOnly_) {
        for (const auto& theme : external_) {
            if (LowerCopy(theme.name) == lower) return &theme;
        }
    }
    return nullptr;
}

bool ThemeManager::loadThemeFile(const std::filesystem::path& file, std::string* error) {
    std::string bytes;
    std::string readError;
    if (!ReadThemeFileBytes(file, &bytes, &readError)) {
        if (error) *error = readError;
        return false;
    }
    // SB-UI-T03: no-throw parsing; a malformed external theme is skipped and
    // the built-in palettes keep working.
    const nlohmann::json doc = nlohmann::json::parse(bytes, nullptr, false);
    if (doc.is_discarded() || !doc.is_object()) {
        if (error) *error = "theme JSON rejected (malformed or non-object root)";
        return false;
    }
    std::string name = doc.value("name", std::string());
    if (name.empty()) name = npide::path::PathToUtf8(file.stem());
    const bool dark = doc.value("dark", false);
    Theme base = dark ? dark_ : light_;
    base.name = name;
    base.dark = dark;
    base.builtIn = false;
    const Theme* existing = findTheme(name);
    if (existing != nullptr) {
        base = *existing;
        base.name = name;
        base.builtIn = false;
        base.dark = doc.value("dark", existing->dark);
    }
    if (doc.contains("window")) ApplyWindowTokens(doc["window"], &base);
    if (doc.contains("code")) ApplyCodeTokens(doc["code"], &base.code);
    if (doc.contains("syntax")) ApplySyntaxTokens(doc["syntax"], &base.code);
    // SB-UI-T02 / USV-04: an untrusted theme may never hide UI elements or
    // degrade warning text below a readable contrast.
    clampThemeVisibility(&base);
    ensureThemeContrast(&base);
    if (LowerCopy(light_.name) == LowerCopy(name) && !dark) {
        light_ = base;
    } else if (LowerCopy(dark_.name) == LowerCopy(name)) {
        dark_ = base;
    } else {
        bool replaced = false;
        for (auto& theme : external_) {
            if (LowerCopy(theme.name) == LowerCopy(name)) {
                theme = base;
                replaced = true;
                break;
            }
        }
        if (!replaced) external_.push_back(base);
    }
    rebuildActive();
    return true;
}

void ThemeManager::rebuildActive() {
    const Theme* window = nullptr;
    if (!namedTheme_.empty()) {
        window = findTheme(namedTheme_);
        if (window != nullptr) {
            active_ = *window;
            const Theme* codeTheme = nullptr;
            if (!codeTheme_.empty() && codeTheme_ != "auto") codeTheme = findTheme(codeTheme_);
            if (codeTheme == nullptr) codeTheme = window;
            active_.code = codeTheme->code;
            activeThemeName_ = active_.name;
            ++generation_;
            return;
        }
        namedTheme_.clear();
    }
    switch (mode_) {
        case ThemeMode::Light:
            window = &light_;
            break;
        case ThemeMode::Dark:
            window = &dark_;
            break;
        case ThemeMode::System:
        default:
            window = systemDark_ ? &dark_ : &light_;
            break;
    }
    active_ = *window;
    const Theme* codeTheme = nullptr;
    if (!codeTheme_.empty() && codeTheme_ != "auto") codeTheme = findTheme(codeTheme_);
    if (codeTheme == nullptr) codeTheme = window;
    active_.code = codeTheme->code;
    activeThemeName_ = active_.name;
    ++generation_;
}

Theme ThemeManager::themeByName(std::string_view name) const {
    const Theme* theme = findTheme(name);
    return theme != nullptr ? *theme : active_;
}

bool ThemeManager::setThemeByName(std::string_view name) {
    const Theme* theme = findTheme(name);
    if (theme == nullptr) return false;
    namedTheme_ = std::string(name);
    switch (theme->dark) {
        case true:
            mode_ = ThemeMode::Dark;
            break;
        case false:
            mode_ = ThemeMode::Light;
            break;
    }
    rebuildActive();
    return true;
}

void ThemeManager::setMode(ThemeMode mode) {
    namedTheme_.clear();
    if (mode_ == mode) {
        rebuildActive();
        return;
    }
    mode_ = mode;
    systemDark_ = systemUsesDarkTheme();
    rebuildActive();
}

bool ThemeManager::refreshSystemTheme() {
    const bool wasDark = systemDark_;
    systemDark_ = systemUsesDarkTheme();
    const bool changed = (wasDark != systemDark_) && mode_ == ThemeMode::System;
    if (changed) rebuildActive();
    return changed;
}

void ThemeManager::setCodeTheme(std::string_view name) {
    std::string wanted(name);
    if (wanted.empty()) wanted = "auto";
    if (wanted == codeTheme_) {
        rebuildActive();
        return;
    }
    codeTheme_ = wanted;
    rebuildActive();
}

bool ThemeManager::systemUsesDarkTheme() {
    const auto value = registry::readDword(reinterpret_cast<void*>(HKEY_CURRENT_USER), kPersonalizeKey,
                                           L"AppsUseLightTheme");
    if (!value.has_value()) return false;
    return *value == 0;
}

namespace {
void AppendThemeName(std::vector<std::string>* names, const Theme& theme) {
    for (const std::string& existing : *names) {
        if (existing == theme.name) return;
    }
    names->push_back(theme.name);
}
}  // namespace

std::vector<std::string> ThemeManager::availableThemes() const {
    std::vector<std::string> names;
    names.push_back(light_.name);
    if (dark_.name != light_.name) names.push_back(dark_.name);
    AppendThemeName(&names, softSlateDark_);
    AppendThemeName(&names, warmPaperLight_);
    AppendThemeName(&names, highContrast_);
    for (const auto& theme : external_) {
        if (std::find(names.begin(), names.end(), theme.name) == names.end()) {
            names.push_back(theme.name);
        }
    }
    return names;
}

std::vector<std::string> ThemeManager::availableCodeThemes() const {
    std::vector<std::string> names;
    names.emplace_back("auto");
    for (const auto& name : availableThemes()) names.push_back(name);
    return names;
}

}  // namespace npide::ui
