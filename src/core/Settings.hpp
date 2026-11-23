// SPDX-License-Identifier: MIT
// User-facing settings, persisted through ConfigStore.
#pragma once

#include <cstdint>
#include <string>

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

    static AppSettings FromConfig(const ConfigStore& config);
    void SaveTo(ConfigStore& config) const;
};

}  // namespace npide
