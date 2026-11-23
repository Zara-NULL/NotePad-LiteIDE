// SPDX-License-Identifier: MIT
// Theme engine implementation: built-in palettes + JSON overrides + system mode.
#include "ui/ThemeManager.hpp"

#include <algorithm>
#include <cctype>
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

bool ReadThemeFileBytes(const std::filesystem::path& file, std::string* out, std::string* error) {
    std::ifstream stream(file, std::ios::binary);
    if (!stream) {
        if (error) *error = "cannot open theme file: " + npide::path::PathToUtf8(file);
        return false;
    }
    std::ostringstream buffer;
    buffer << stream.rdbuf();
    *out = buffer.str();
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
    return t;
}

bool ThemeManager::initialize(const std::filesystem::path& themesDirectory, std::string* error) {
    themeDirectory_ = themesDirectory;
    light_ = MakeNotepadLightTheme();
    dark_ = MakeIdeDarkTheme();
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
        if (!entry.is_regular_file()) continue;
        if (entry.path().extension() != ".json") continue;
        files.push_back(entry.path());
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
    nlohmann::json doc;
    try {
        doc = nlohmann::json::parse(bytes, nullptr, true, true);
    } catch (const std::exception& ex) {
        if (error) *error = std::string("theme JSON parse failed: ") + ex.what();
        return false;
    }
    if (!doc.is_object()) {
        if (error) *error = "theme JSON root must be an object";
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
    ++generation_;
}

void ThemeManager::setMode(ThemeMode mode) {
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

std::vector<std::string> ThemeManager::availableThemes() const {
    std::vector<std::string> names;
    names.push_back(light_.name);
    if (dark_.name != light_.name) names.push_back(dark_.name);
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
