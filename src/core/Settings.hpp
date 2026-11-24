// SPDX-License-Identifier: MIT
// User-facing settings, persisted through ConfigStore.
#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace npide {

class ConfigStore;

enum class ThemeMode : std::uint8_t { System = 0, Light = 1, Dark = 2 };
const char* ToString(ThemeMode mode);
ThemeMode ThemeModeFromName(std::string_view name);

struct EditorSettings {
    std::string fontFamily = "Cascadia Mono";
    std::string fallbackFontFamily = "Microsoft YaHei UI";
    float fontSize = 12.0f;
    bool wordWrap = false;
    int tabSize = 4;
    bool insertSpaces = true;
    bool showLineNumbers = true;
    bool showWhitespace = false;
    bool showIndentGuides = true;
    bool ligatures = false;
    bool rainbowBrackets = true;
    bool highlightCurrentLine = true;
    bool autoCloseBrackets = true;
    bool smartIndent = true;
    bool trimTrailingWhitespaceOnSave = false;
    bool highlightMatchingBrackets = true;
    bool smoothScrolling = true;
    double scrollSensitivity = 1.0;
};

struct AppSettings {
    ThemeMode theme = ThemeMode::System;
    std::string codeTheme = "auto";   // "auto" | "Notepad Light" | "IDE Dark"
    EditorSettings editor;
    bool restoreSession = true;
    bool showBreadcrumb = true;
    bool showStatusBar = true;
    bool showFileTree = false;
    bool autoDetectProject = true;
    bool enableLsp = true;
    bool enableWorkspaceIndex = true;
    bool confirmExitWithUnsaved = true;
    int uiScalePercent = 100;
    std::string defaultEncoding = "UTF-8";
    std::string defaultLineEnding = "auto";
    int recentFilesMax = 15;
    // Persisted toolchain selection (FUNC-R4-03): "toolchain.activeId" and
    // "toolchain.manualPaths" (array of user-approved L3 compiler paths).
    // Appended fields keep the pre-existing member layout/source usage intact.
    std::string toolchainActiveId;
    std::vector<std::string> manualToolchainPaths;
    // v1.1.0 GUI layout / theme switches (UQ-03 / GUI-NFR-02):
    // persisted as "layout.sidebarWidth" (clamped 200..460),
    // "layout.panelHeight" (clamped 110..2000), "editor.overlayScrollbars"
    // and "appearance.experimentalMica".
    float sidebarWidth = 250.0f;
    float panelHeight = 220.0f;
    bool overlayScrollbars = true;
    bool experimentalMica = false;

    // v1.3.0 (BR-59 / UX-R8-03): user keyboard-shortcut overrides persisted in
    // config.json as the "keybindings" object: stable command ID -> canonical
    // chord text (e.g. "editor.toggle_word_wrap": "Alt+Z", "editor.redo":
    // "Ctrl+Shift+Z"). An empty value is an explicit unbind. The core layer is
    // UI independent: it only stores strings, CommandController validates and
    // applies them (NFR-09).
    std::unordered_map<std::string, std::string> keybindings;

    static AppSettings FromConfig(const ConfigStore& config);
    void SaveTo(ConfigStore& config) const;

    // Cold-start materialisation (FUNC-R4-01 / T0.1): when configFile is
    // missing, writes a full-schema default config.json; an existing file is
    // never overwritten. Returns false only when the write fails.
    static bool materializeConfig(ConfigStore& config, std::string* error);
};

}  // namespace npide
