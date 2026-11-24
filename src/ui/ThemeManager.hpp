// SPDX-License-Identifier: MIT
// Visual theme engine (FR-10 / UI-01 / UI-02): built-in "Notepad Light" and
// "IDE Dark" token sets, optional JSON overrides from resources/themes, system
// light/dark following (WM_SETTINGCHANGE + AppsUseLightTheme) and mixed
// window/editor-canvas combinations.
#pragma once

#include <windows.h>

#include <d2d1.h>

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

#include "core/Settings.hpp"
#include "intelligence/Types.hpp"
#include "ui/UiTypes.hpp"

namespace npide::ui {

// Tokens used by the code canvas (can be themed independently of the window).
struct CodeThemeTokens {
    D2D1_COLOR_F editorBackground = ColorHex(0xFFFFFF);
    D2D1_COLOR_F editorForeground = ColorHex(0x1B1B1B);
    D2D1_COLOR_F gutterBackground = ColorHex(0xFFFFFF);
    D2D1_COLOR_F gutterForeground = ColorHex(0x9A9A9A);
    D2D1_COLOR_F gutterActiveForeground = ColorHex(0x1B1B1B);
    D2D1_COLOR_F currentLineBackground = ColorHex(0xF5F7FA);
    D2D1_COLOR_F selectionBackground = ColorHex(0xADD6FF);
    D2D1_COLOR_F selectionInactiveBackground = ColorHex(0xE0E0E0);
    D2D1_COLOR_F caret = ColorHex(0x1B1B1B);
    D2D1_COLOR_F indentGuide = ColorHex(0xE8E8E8);
    D2D1_COLOR_F bracketMatchBackground = ColorHex(0xDCEBFF);
    D2D1_COLOR_F findMatchBackground = ColorHex(0xFFE9A8);
    D2D1_COLOR_F findCurrentMatchBackground = ColorHex(0xFFC400);
    D2D1_COLOR_F imeUnderline = ColorHex(0x005A9E);
    D2D1_COLOR_F syntax[static_cast<std::size_t>(StyleId::Count)]{};
};

struct Theme {
    std::string name = "Notepad Light";
    bool dark = false;
    bool builtIn = true;

    // ---- Theme v2 surface elevation (GUI-SYS-02) -----------------------
    // 4-step surface ladder: base (canvas/shell) -> raised (panels) ->
    // elevated (cards/menus) -> overlay (dialogs/tooltips). Parsed from the
    // "window" JSON object; v1 theme files that omit them keep these defaults.
    D2D1_COLOR_F surfaceBase = ColorHex(0xF3F3F3);
    D2D1_COLOR_F surfaceRaised = ColorHex(0xFAFAFA);
    D2D1_COLOR_F surfaceElevated = ColorHex(0xFFFFFF);
    D2D1_COLOR_F surfaceOverlay = ColorHex(0xFFFFFF);
    // Hairline highlight drawn inside raised surfaces (Fluent inner stroke).
    D2D1_COLOR_F strokeInnerBorder = ColorHex(0x000000, 0.08f);
    // Keyboard focus ring (2 DIP accent ring, GUI-UX-05).
    D2D1_COLOR_F focusRing = ColorHex(0x0067C0);
    // Trust badges L1 (verified) / L2 (known install) / L3 (manual high risk).
    D2D1_COLOR_F badgeL1 = ColorHex(0x0F7B0F);
    D2D1_COLOR_F badgeL2 = ColorHex(0x0067C0);
    D2D1_COLOR_F badgeL3 = ColorHex(0xB86E00);
    // External-file-change banner uses calm information blue (GUI-PNL-06).
    D2D1_COLOR_F bannerInfoBackground = ColorHex(0xEAF3FF);
    D2D1_COLOR_F bannerInfoForeground = ColorHex(0x1B1B1B);
    D2D1_COLOR_F bannerInfoAccent = ColorHex(0x0067C0);

    // Window chrome and shell.
    D2D1_COLOR_F windowBackground = ColorHex(0xF3F3F3);
    D2D1_COLOR_F windowBorder = ColorHex(0xE5E5E5);
    D2D1_COLOR_F titleBarTop = ColorHex(0xF7F7F7);
    D2D1_COLOR_F titleBarBottom = ColorHex(0xF0F0F0);
    D2D1_COLOR_F titleBarForeground = ColorHex(0x1B1B1B);
    D2D1_COLOR_F captionButtonHover = ColorHex(0xE8E8E8);
    D2D1_COLOR_F captionButtonPressed = ColorHex(0xDCDCDC);
    D2D1_COLOR_F closeButtonHover = ColorHex(0xC42B1C);
    D2D1_COLOR_F closeButtonPressed = ColorHex(0xB22A1C);
    D2D1_COLOR_F closeButtonForegroundHover = ColorHex(0xFFFFFF);

    // Tab strip.
    D2D1_COLOR_F tabBarBackground = ColorHex(0xF3F3F3);
    D2D1_COLOR_F tabActiveBackground = ColorHex(0xFFFFFF);
    D2D1_COLOR_F tabInactiveBackground = ColorHex(0x000000, 0.0f);
    D2D1_COLOR_F tabHoverBackground = ColorHex(0xE8E8E8);
    D2D1_COLOR_F tabActiveForeground = ColorHex(0x1B1B1B);
    D2D1_COLOR_F tabInactiveForeground = ColorHex(0x616161);
    D2D1_COLOR_F tabAccent = ColorHex(0x0067C0);
    D2D1_COLOR_F tabDirtyDot = ColorHex(0x0067C0);
    D2D1_COLOR_F tabBorder = ColorHex(0xE0E0E0);
    D2D1_COLOR_F tabCloseHoverBackground = ColorHex(0xD6D6D6);

    // Menu bar.
    D2D1_COLOR_F menuBarBackground = ColorHex(0xF3F3F3);
    D2D1_COLOR_F menuForeground = ColorHex(0x1B1B1B);
    D2D1_COLOR_F menuHoverBackground = ColorHex(0xE5E5E5);
    D2D1_COLOR_F menuSeparator = ColorHex(0xD6D6D6);

    // Panels (file tree / build output).
    D2D1_COLOR_F panelBackground = ColorHex(0xFAFAFA);
    D2D1_COLOR_F panelHeaderBackground = ColorHex(0xF0F0F0);
    D2D1_COLOR_F panelBorder = ColorHex(0xE0E0E0);
    D2D1_COLOR_F panelForeground = ColorHex(0x1B1B1B);
    D2D1_COLOR_F panelMutedForeground = ColorHex(0x666666);
    D2D1_COLOR_F panelSelectionBackground = ColorHex(0xE0EEFF);
    D2D1_COLOR_F panelHoverBackground = ColorHex(0xEDEDED);
    D2D1_COLOR_F panelTabActiveForeground = ColorHex(0x1B1B1B);
    D2D1_COLOR_F panelTabInactiveForeground = ColorHex(0x6B6B6B);
    D2D1_COLOR_F badgeError = ColorHex(0xC42B1C);
    D2D1_COLOR_F badgeWarning = ColorHex(0x9D5D00);

    // Popups / overlays.
    D2D1_COLOR_F popupBackground = ColorHex(0xFFFFFF);
    D2D1_COLOR_F popupBorder = ColorHex(0xD6D6D6);
    D2D1_COLOR_F popupForeground = ColorHex(0x1B1B1B);
    D2D1_COLOR_F popupMutedForeground = ColorHex(0x666666);
    D2D1_COLOR_F popupSelectionBackground = ColorHex(0xE0EEFF);
    D2D1_COLOR_F popupSelectionForeground = ColorHex(0x1B1B1B);
    D2D1_COLOR_F popupShadow = ColorRGBA(0x24000000);

    // Trust banner.
    D2D1_COLOR_F bannerBackground = ColorHex(0xEAF3FF);
    D2D1_COLOR_F bannerForeground = ColorHex(0x1B1B1B);
    D2D1_COLOR_F bannerAccent = ColorHex(0x0067C0);
    D2D1_COLOR_F bannerButtonBackground = ColorHex(0xFFFFFF);
    D2D1_COLOR_F bannerButtonForeground = ColorHex(0x005A9E);

    // Controls / accents.
    D2D1_COLOR_F accent = ColorHex(0x0067C0);
    D2D1_COLOR_F accentHover = ColorHex(0x1975C5);
    D2D1_COLOR_F accentPressed = ColorHex(0x005BA1);
    D2D1_COLOR_F accentForeground = ColorHex(0xFFFFFF);
    D2D1_COLOR_F controlBackground = ColorHex(0xFFFFFF);
    D2D1_COLOR_F controlHoverBackground = ColorHex(0xF5F5F5);
    D2D1_COLOR_F controlBorder = ColorHex(0xD6D6D6);

    // Status bar.
    D2D1_COLOR_F statusBarBackground = ColorHex(0xF3F3F3);
    D2D1_COLOR_F statusBarForeground = ColorHex(0x444444);
    D2D1_COLOR_F statusBarHoverBackground = ColorHex(0xE5E5E5);
    D2D1_COLOR_F statusBarPillBackground = ColorHex(0xE9E9E9);

    // Breadcrumb bar.
    D2D1_COLOR_F breadcrumbBackground = ColorHex(0xFAFAFA);
    D2D1_COLOR_F breadcrumbForeground = ColorHex(0x444444);
    D2D1_COLOR_F breadcrumbHoverBackground = ColorHex(0xE5E5E5);
    D2D1_COLOR_F breadcrumbSeparator = ColorHex(0x999999);
    D2D1_COLOR_F breadcrumbSymbolForeground = ColorHex(0x0067C0);

    // Diagnostics.
    D2D1_COLOR_F error = ColorHex(0xC42B1C);
    D2D1_COLOR_F warning = ColorHex(0x9D5D00);
    D2D1_COLOR_F info = ColorHex(0x0067C0);
    D2D1_COLOR_F hint = ColorHex(0x666666);
    D2D1_COLOR_F squiggleError = ColorHex(0xE13B2E);
    D2D1_COLOR_F squiggleWarning = ColorHex(0xC58B00);

    // Scrollbars.
    D2D1_COLOR_F scrollbarThumb = ColorHex(0xC8C8C8);
    D2D1_COLOR_F scrollbarThumbHover = ColorHex(0xA8A8A8);
    D2D1_COLOR_F scrollbarTrack = ColorHex(0xF3F3F3);

    CodeThemeTokens code;
};

class ThemeManager {
public:
    ThemeManager() = default;

    // Loads built-in tokens then external *.json overrides from `themesDirectory`.
    bool initialize(const std::filesystem::path& themesDirectory, std::string* error = nullptr);

    void setMode(ThemeMode mode);
    ThemeMode mode() const { return mode_; }
    bool effectiveDark() const { return active_.dark; }

    // Re-reads AppsUseLightTheme. Returns true when the effective theme changed.
    bool refreshSystemTheme();
    static bool systemUsesDarkTheme();

    // "auto" follows the window theme; otherwise a theme name from availableThemes().
    void setCodeTheme(std::string_view name);
    const std::string& codeTheme() const { return codeTheme_; }

    const Theme& theme() const { return active_; }
    const Theme& lightTheme() const { return light_; }
    const Theme& darkTheme() const { return dark_; }

    std::vector<std::string> availableThemes() const;
    std::vector<std::string> availableCodeThemes() const;
    // Theme v2 named built-ins (GUI-SYS-03): "Soft Slate Dark",
    // "Warm Paper Light", "High Contrast". Returns false for unknown names.
    bool setThemeByName(std::string_view name);
    // Copy of a named theme (for Settings theme preview cards).
    Theme themeByName(std::string_view name) const;
    const std::string& activeThemeName() const { return activeThemeName_; }
    static constexpr std::size_t kBuiltInThemeCount = 5;
    // Loads (or reloads) a single theme JSON file, merging over a built-in base.
    bool loadThemeFile(const std::filesystem::path& file, std::string* error);
    const std::filesystem::path& themeDirectory() const { return themeDirectory_; }

    // Bumped whenever the active token set changes (components may drop caches).
    std::uint64_t generation() const { return generation_; }

    // v1.3.0 BR-67 / UI-R8-02: applies the minimum-alpha visibility floor to an
    // external theme token set (surfaces, code canvas, gutter text, caret and
    // syntax colours). Public so the regression suite can verify the guard
    // without loading a JSON skin; loadThemeFile()/initialize() call it on every
    // merged external theme before it can become active.
    static void clampThemeVisibility(Theme* theme);

private:
    void rebuildActive();
    void applyCodeTokens(CodeThemeTokens* target, const CodeThemeTokens& source) const;
    const Theme* findTheme(std::string_view name) const;
    bool loadThemeDirectory(const std::filesystem::path& directory, std::string* error);
    static void ensureThemeContrast(Theme* theme);

    Theme light_ = MakeNotepadLightTheme();
    Theme dark_ = MakeIdeDarkTheme();
    Theme softSlateDark_ = MakeSoftSlateDarkTheme();
    Theme warmPaperLight_ = MakeWarmPaperLightTheme();
    Theme highContrast_ = MakeHighContrastTheme();
    std::string namedTheme_;       // non-empty when a named v2 theme is active
    std::string activeThemeName_ = "Notepad Light";
    std::vector<Theme> external_;
    bool embedOnly_ = false;  // NPIDE_STANDALONE_EMBED_ONLY product
    Theme active_;
    std::filesystem::path themeDirectory_;
    ThemeMode mode_ = ThemeMode::System;
    std::string codeTheme_ = "auto";
    bool systemDark_ = false;
    std::uint64_t generation_ = 1;

public:
    static Theme MakeNotepadLightTheme();
    static Theme MakeIdeDarkTheme();
    static Theme MakeSoftSlateDarkTheme();
    static Theme MakeWarmPaperLightTheme();
    static Theme MakeHighContrastTheme();
};

}  // namespace npide::ui
