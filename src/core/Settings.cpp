// SPDX-License-Identifier: MIT
// NotePad-LiteIDE - user facing settings persisted through ConfigStore.
#include "core/Settings.hpp"

#include <cstdint>
#include <algorithm>
#include <cmath>
#include <limits>
#include <map>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>

#include "core/ConfigStore.hpp"
#include "core/StringUtil.hpp"
#include "core/Types.hpp"

namespace npide {

namespace {

// These helpers only touch the ConfigStore when the stored value actually
// differs from the desired one (SaveTo must not dirty an already-clean config).
void SetIntIfChanged(ConfigStore& config, std::string_view key, int value) {
    const int missingSentinel =
        value == std::numeric_limits<int>::max() ? value - 1 : value + 1;
    if (config.getInt(key, missingSentinel) != value) {
        config.setInt(key, value);
    }
}

void SetBoolIfChanged(ConfigStore& config, std::string_view key, bool value) {
    if (config.getBool(key, !value) != value) {
        config.setBool(key, value);
    }
}

void SetDoubleIfChanged(ConfigStore& config, std::string_view key, double value) {
    const double missingSentinel = std::numeric_limits<double>::quiet_NaN();
    if (!(config.getDouble(key, missingSentinel) == value)) {
        config.setDouble(key, value);
    }
}

// v1.1.0 layout size clamps (GUI-NFR-02): applied on read and on write so an
// out-of-range config never reaches the UI and is normalised on the next save.
constexpr double kSidebarWidthMin = 200.0;
constexpr double kSidebarWidthMax = 460.0;
constexpr double kPanelHeightMin = 110.0;
constexpr double kPanelHeightMax = 2000.0;

float ClampLayoutValue(double value, double fallback, double minimum, double maximum) {
    if (!std::isfinite(value)) {
        value = fallback;
    }
    return static_cast<float>(std::clamp(value, minimum, maximum));
}

float ClampSidebarWidth(double value) {
    return ClampLayoutValue(value, 250.0, kSidebarWidthMin, kSidebarWidthMax);
}

float ClampPanelHeight(double value) {
    return ClampLayoutValue(value, 220.0, kPanelHeightMin, kPanelHeightMax);
}

std::string ReadToolchainActiveId(const ConfigStore& config) {
    const nlohmann::json& root = config.root();
    if (!root.is_object()) {
        return {};
    }
    const auto toolchainIt = root.find("toolchain");
    if (toolchainIt == root.end() || !toolchainIt->is_object()) {
        return {};
    }
    const auto idIt = toolchainIt->find("activeId");
    if (idIt == toolchainIt->end() || !idIt->is_string()) {
        return {};  // malformed type (number/object/null): ignore instead of stringifying
    }
    return idIt->get<std::string>();
}
std::vector<std::string> ReadManualToolchainPaths(const ConfigStore& config) {
    std::vector<std::string> paths;
    const nlohmann::json& root = config.root();
    if (!root.is_object()) {
        return paths;
    }
    const auto toolchainIt = root.find("toolchain");
    if (toolchainIt == root.end() || !toolchainIt->is_object()) {
        return paths;
    }
    const auto listIt = toolchainIt->find("manualPaths");
    if (listIt == toolchainIt->end() || !listIt->is_array()) {
        return paths;
    }
    for (const nlohmann::json& entry : *listIt) {
        if (!entry.is_string()) {
            continue;  // malformed array element: skip instead of throwing
        }
        const std::string value = entry.get<std::string>();
        if (!value.empty()) {
            paths.push_back(value);
        }
    }
    return paths;
}

bool ToolchainManualPathsKeyExists(const ConfigStore& config) {
    const nlohmann::json& root = config.root();
    if (!root.is_object()) {
        return false;
    }
    const auto toolchainIt = root.find("toolchain");
    if (toolchainIt == root.end() || !toolchainIt->is_object()) {
        return false;
    }
    return toolchainIt->find("manualPaths") != toolchainIt->end();
}
void WriteManualToolchainPaths(ConfigStore& config,
                               const std::vector<std::string>& paths) {
    nlohmann::json& root = config.root();
    if (!root.is_object()) {
        root = nlohmann::json::object();
    }
    nlohmann::json& toolchain = root["toolchain"];
    if (!toolchain.is_object()) {
        toolchain = nlohmann::json::object();
    }
    nlohmann::json list = nlohmann::json::array();
    for (const std::string& path : paths) {
        if (!path.empty()) {
            list.push_back(path);
        }
    }
    toolchain["manualPaths"] = std::move(list);
    config.markDirty();
}
void SetStringIfChanged(ConfigStore& config, std::string_view key, std::string_view value) {
    static constexpr std::string_view kMissingSentinel = "\x01npide-missing\x01";
    const std::string_view missing =
        value == kMissingSentinel ? std::string_view{} : kMissingSentinel;
    if (config.getString(key, missing) != value) {
        config.setString(key, value);
    }
}

// ---- v1.3.0 (BR-59) keyboard shortcut persistence -------------------------
// Stored as root["keybindings"] = { "<stable command id>": "<chord>" }. The
// core layer deliberately does not know the command table: it round-trips the
// strings verbatim (including "" = explicitly unbound) and the UI layer
// validates them through CommandController::installOverrides().
constexpr std::size_t kMaxKeybindingEntries = 512;

std::unordered_map<std::string, std::string> ReadKeybindings(const ConfigStore& config) {
    std::unordered_map<std::string, std::string> bindings;
    const nlohmann::json& root = config.root();
    if (!root.is_object()) {
        return bindings;
    }
    const auto keybindingsIt = root.find("keybindings");
    if (keybindingsIt == root.end() || !keybindingsIt->is_object()) {
        return bindings;  // missing / malformed container: keep defaults
    }
    for (auto entry = keybindingsIt->begin(); entry != keybindingsIt->end(); ++entry) {
        if (bindings.size() >= kMaxKeybindingEntries) {
            break;  // pathological config: bound the in-memory map
        }
        // Only string values are accepted; numbers/null/objects are skipped
        // instead of being stringified.
        if (!entry.value().is_string()) {
            continue;
        }
        std::string id = str::TrimCopy(entry.key());
        if (id.empty()) {
            continue;
        }
        std::string chord = str::TrimCopy(entry.value().get<std::string>());
        bindings[std::move(id)] = std::move(chord);
    }
    return bindings;
}

void WriteKeybindings(ConfigStore& config,
                      const std::unordered_map<std::string, std::string>& bindings) {
    nlohmann::json object = nlohmann::json::object();
    // std::map keeps the on-disk key order deterministic.
    std::map<std::string, std::string> ordered(bindings.begin(), bindings.end());
    for (const auto& [id, chord] : ordered) {
        if (id.empty()) {
            continue;
        }
        object[id] = chord;
    }
    nlohmann::json& root = config.root();
    if (!root.is_object()) {
        root = nlohmann::json::object();
    }
    const auto keybindingsIt = root.find("keybindings");
    if (keybindingsIt == root.end()) {
        // First save after upgrading an older config: materialise the schema
        // field once (an already-written empty object is left untouched below).
        root["keybindings"] = std::move(object);
        config.markDirty();
        return;
    }
    if (*keybindingsIt != object) {
        *keybindingsIt = std::move(object);
        config.markDirty();
    }
}

}  // namespace

const char* ToString(ThemeMode mode) {
    switch (mode) {
        case ThemeMode::System:
            return "system";
        case ThemeMode::Light:
            return "light";
        case ThemeMode::Dark:
            return "dark";
    }
    return "system";
}

ThemeMode ThemeModeFromName(std::string_view name) {
    const std::string lowered = str::ToLowerAscii(str::Trim(name));
    if (lowered == "light") {
        return ThemeMode::Light;
    }
    if (lowered == "dark") {
        return ThemeMode::Dark;
    }
    return ThemeMode::System;
}

AppSettings AppSettings::FromConfig(const ConfigStore& config) {
    AppSettings settings;
    const EditorSettings& defaults = settings.editor;

    settings.theme = ThemeModeFromName(config.getString("appearance.theme", "system"));
    settings.codeTheme = config.getString("appearance.codeTheme", settings.codeTheme);
    settings.toolchainActiveId = ReadToolchainActiveId(config);
    settings.manualToolchainPaths = ReadManualToolchainPaths(config);
    settings.keybindings = ReadKeybindings(config);

    settings.editor.fontFamily = config.getString("editor.fontFamily", defaults.fontFamily);
    settings.editor.fallbackFontFamily =
        config.getString("editor.fallbackFontFamily", defaults.fallbackFontFamily);
    settings.editor.fontSize = static_cast<float>(
        config.getDouble("editor.fontSize", static_cast<double>(defaults.fontSize)));
    settings.editor.wordWrap = config.getBool("editor.wordWrap", defaults.wordWrap);
    settings.editor.tabSize =
        Clamp(config.getInt("editor.tabSize", defaults.tabSize), 1, 16);
    settings.editor.insertSpaces = config.getBool("editor.insertSpaces", defaults.insertSpaces);
    settings.editor.showLineNumbers =
        config.getBool("editor.showLineNumbers", defaults.showLineNumbers);
    settings.editor.showWhitespace =
        config.getBool("editor.showWhitespace", defaults.showWhitespace);
    settings.editor.showIndentGuides =
        config.getBool("editor.showIndentGuides", defaults.showIndentGuides);
    settings.editor.ligatures = config.getBool("editor.ligatures", defaults.ligatures);
    settings.editor.rainbowBrackets =
        config.getBool("editor.rainbowBrackets", defaults.rainbowBrackets);
    settings.editor.highlightCurrentLine =
        config.getBool("editor.highlightCurrentLine", defaults.highlightCurrentLine);
    settings.editor.autoCloseBrackets =
        config.getBool("editor.autoCloseBrackets", defaults.autoCloseBrackets);
    settings.editor.smartIndent = config.getBool("editor.smartIndent", defaults.smartIndent);
    settings.editor.trimTrailingWhitespaceOnSave =
        config.getBool("editor.trimTrailingWhitespaceOnSave",
                       defaults.trimTrailingWhitespaceOnSave);
    settings.editor.highlightMatchingBrackets =
        config.getBool("editor.highlightMatchingBrackets", defaults.highlightMatchingBrackets);
    settings.editor.smoothScrolling =
        config.getBool("editor.smoothScrolling", defaults.smoothScrolling);
    settings.editor.scrollSensitivity =
        config.getDouble("editor.scrollSensitivity", defaults.scrollSensitivity);

    settings.restoreSession = config.getBool("app.restoreSession", settings.restoreSession);
    settings.showBreadcrumb = config.getBool("app.showBreadcrumb", settings.showBreadcrumb);
    settings.showStatusBar = config.getBool("app.showStatusBar", settings.showStatusBar);
    settings.showFileTree = config.getBool("app.showFileTree", settings.showFileTree);
    settings.autoDetectProject =
        config.getBool("app.autoDetectProject", settings.autoDetectProject);
    settings.enableLsp = config.getBool("app.enableLsp", settings.enableLsp);
    settings.enableWorkspaceIndex =
        config.getBool("app.enableWorkspaceIndex", settings.enableWorkspaceIndex);
    settings.confirmExitWithUnsaved =
        config.getBool("app.confirmExitWithUnsaved", settings.confirmExitWithUnsaved);
    settings.uiScalePercent = Clamp(config.getInt("app.uiScalePercent", 100), 50, 400);
    settings.defaultEncoding = config.getString("app.defaultEncoding", settings.defaultEncoding);
    settings.defaultLineEnding =
        config.getString("app.defaultLineEnding", settings.defaultLineEnding);
    settings.recentFilesMax = Clamp(config.getInt("app.recentFilesMax", 15), 1, 1000);
    settings.sidebarWidth =
        ClampSidebarWidth(config.getDouble("layout.sidebarWidth", settings.sidebarWidth));
    settings.panelHeight =
        ClampPanelHeight(config.getDouble("layout.panelHeight", settings.panelHeight));
    settings.overlayScrollbars =
        config.getBool("editor.overlayScrollbars", settings.overlayScrollbars);
    settings.experimentalMica =
        config.getBool("appearance.experimentalMica", settings.experimentalMica);
    return settings;
}

void AppSettings::SaveTo(ConfigStore& config) const {
    SetStringIfChanged(config, "appearance.theme", ToString(theme));
    SetStringIfChanged(config, "appearance.codeTheme", codeTheme);

    SetStringIfChanged(config, "editor.fontFamily", editor.fontFamily);
    SetStringIfChanged(config, "editor.fallbackFontFamily", editor.fallbackFontFamily);
    SetDoubleIfChanged(config, "editor.fontSize", static_cast<double>(editor.fontSize));
    SetBoolIfChanged(config, "editor.wordWrap", editor.wordWrap);
    SetIntIfChanged(config, "editor.tabSize", editor.tabSize);
    SetBoolIfChanged(config, "editor.insertSpaces", editor.insertSpaces);
    SetBoolIfChanged(config, "editor.showLineNumbers", editor.showLineNumbers);
    SetBoolIfChanged(config, "editor.showWhitespace", editor.showWhitespace);
    SetBoolIfChanged(config, "editor.showIndentGuides", editor.showIndentGuides);
    SetBoolIfChanged(config, "editor.ligatures", editor.ligatures);
    SetBoolIfChanged(config, "editor.rainbowBrackets", editor.rainbowBrackets);
    SetBoolIfChanged(config, "editor.highlightCurrentLine", editor.highlightCurrentLine);
    SetBoolIfChanged(config, "editor.autoCloseBrackets", editor.autoCloseBrackets);
    SetBoolIfChanged(config, "editor.smartIndent", editor.smartIndent);
    SetBoolIfChanged(config, "editor.trimTrailingWhitespaceOnSave",
                     editor.trimTrailingWhitespaceOnSave);
    SetBoolIfChanged(config, "editor.highlightMatchingBrackets",
                     editor.highlightMatchingBrackets);
    SetBoolIfChanged(config, "editor.smoothScrolling", editor.smoothScrolling);
    SetDoubleIfChanged(config, "editor.scrollSensitivity", editor.scrollSensitivity);

    SetBoolIfChanged(config, "app.restoreSession", restoreSession);
    SetBoolIfChanged(config, "app.showBreadcrumb", showBreadcrumb);
    SetBoolIfChanged(config, "app.showStatusBar", showStatusBar);
    SetBoolIfChanged(config, "app.showFileTree", showFileTree);
    SetBoolIfChanged(config, "app.autoDetectProject", autoDetectProject);
    SetBoolIfChanged(config, "app.enableLsp", enableLsp);
    SetBoolIfChanged(config, "app.enableWorkspaceIndex", enableWorkspaceIndex);
    SetBoolIfChanged(config, "app.confirmExitWithUnsaved", confirmExitWithUnsaved);
    SetIntIfChanged(config, "app.uiScalePercent", uiScalePercent);
    SetStringIfChanged(config, "app.defaultEncoding", defaultEncoding);
    SetStringIfChanged(config, "app.defaultLineEnding", defaultLineEnding);
    SetIntIfChanged(config, "app.recentFilesMax", recentFilesMax);
    SetStringIfChanged(config, "toolchain.activeId", toolchainActiveId);
    if (!ToolchainManualPathsKeyExists(config) ||
        ReadManualToolchainPaths(config) != manualToolchainPaths) {
        WriteManualToolchainPaths(config, manualToolchainPaths);
    }
    WriteKeybindings(config, keybindings);
    SetDoubleIfChanged(config, "layout.sidebarWidth",
                       static_cast<double>(ClampSidebarWidth(sidebarWidth)));
    SetDoubleIfChanged(config, "layout.panelHeight",
                       static_cast<double>(ClampPanelHeight(panelHeight)));
    SetBoolIfChanged(config, "editor.overlayScrollbars", overlayScrollbars);
    SetBoolIfChanged(config, "appearance.experimentalMica", experimentalMica);
}

bool AppSettings::materializeConfig(ConfigStore& config, std::string* error) {
    if (error != nullptr) {
        error->clear();
    }
    if (config.configFileExists()) {
        return true;  // never overwrite an existing user config on cold start
    }
    const AppSettings defaults = AppSettings::FromConfig(config);
    defaults.SaveTo(config);
    nlohmann::json& root = config.root();
    if (root.is_object() && !root.contains("recentFiles")) {
        root["recentFiles"] = nlohmann::json::array();
        config.markDirty();
    }
    return config.save(error);
}
}  // namespace npide
