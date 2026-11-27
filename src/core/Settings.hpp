// SPDX-License-Identifier: MIT
// User-facing settings, persisted through ConfigStore.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include <nlohmann/json.hpp>

namespace npide {

class ConfigStore;

enum class ThemeMode : std::uint8_t { System = 0, Light = 1, Dark = 2 };
const char* ToString(ThemeMode mode);
ThemeMode ThemeModeFromName(std::string_view name);

// v1.4.0 (BUILD-R9-01 / BR-74 / RAC-67): structured, user-editable compile
// preset. The whole build command line is derived from this schema instead of
// being hard-coded per compiler family; every field round-trips through
// config.json ("build.presets" array) and can be cloned / edited in the UI.
//   * cStandard     - "c11" | "c17" | "c23"
//   * cppStandard   - "c++17" | "c++20" | "c++23"
//   * optimization  - "O0" | "Od" | "O1" | "O2" | "O3" | "Os" | "Oz"
//   * warningLevel  - "W0" | "W3" | "W4" | "Wall" | "Wextra"
//   * defines       - macro names without the -D//D prefix ("TEST=1")
//   * libraries     - "-l" names without the -l prefix ("winmm") or a
//                     literal ".lib"/".a" path
//   * extraCompileFlags / extraLinkFlags - raw user flags; the link ones are
//                     emitted AFTER the source / after /link (BUILD-R9-01).
//   * runEnvVars    - "KEY=VALUE" strings handed to the child process
//   * runWorkingDir - empty means "use the output executable directory"
//   * subsystem     - "Console" | "Windows"
struct BuildPreset {
    std::string id;
    std::string name;
    std::string toolchainId;  // empty -> follow the active toolchain
    std::string cStandard = "c17";
    std::string cppStandard = "c++20";
    std::string optimization = "O2";
    std::string warningLevel = "W4";
    bool debugSymbols = false;
    std::vector<std::string> defines;
    std::vector<std::string> includeDirs;
    std::vector<std::string> libraryDirs;
    std::vector<std::string> libraries;
    std::vector<std::string> extraCompileFlags;
    std::vector<std::string> extraLinkFlags;
    std::string outputDirectory;  // empty -> toolchain build-cache directory
    std::string outputName;       // empty -> source stem; ".exe" appended if absent
    std::vector<std::string> runArguments;
    std::vector<std::string> runEnvVars;
    std::string runWorkingDir;
    std::string subsystem = "Console";

    static BuildPreset MakeDefaultDebug();
    static BuildPreset MakeDefaultRelease();

    // Tolerant JSON mapping: a malformed / missing field falls back to the
    // struct default (or the matching Debug/Release default) instead of
    // throwing. Never throws; returns a fully populated preset.
    static BuildPreset FromJson(const nlohmann::json& document);
    nlohmann::json ToJson() const;

    // Normalises enum-like fields and list sizes so neither a hand-edited
    // config.json nor the UI can inject invalid compiler arguments (bounded
    // lists, canonical enum spellings, non-empty id/name). Never throws.
    void Normalize();
    // Canonical text of every build-affecting field. BuildManager hashes this
    // string (SHA-256) into the rebuild sidecar so A -> B -> A can never reuse a
    // stale artifact; the display name is excluded so renaming a preset does
    // not invalidate caches.
    std::string SpecificationText() const;

    // v1.4.0 (BR-74): human-readable legacy "-D/-I/-L/-l/..." mirror of the preset
    // for the v1.3.0 custom-flags widgets (display and migration only).
    std::string legacyFlagsText() const;
};

// Quote-aware user flag tokenizer / joiner shared by the settings migration and
// CompilerFlagPolicy::splitFlags(): `-I"C:\Program Files\..."` stays one token,
// single quotes are accepted too, and the serializer re-quotes tokens that
// contain spaces. This replaces the v1.3.0 whitespace split that tore
// `-I"C:\Program Files\..."` apart (BUILD-R9-01).
std::vector<std::string> SplitFlagText(std::string_view text);
std::string JoinFlagText(const std::vector<std::string>& flags);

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

// v1.4.1 (AGENT-R10-01 / BR-87): ACP agent profile persisted in config.json
// under the "acp" node. AgentPanel uses these as the quick-settings model.
struct AcpProfileSettings {
    std::string id;
    std::string name;
    std::string program;                 // absolute path (or bare discovered command)
    std::vector<std::string> arguments;  // forwarded CLI arguments
    std::string permissionMode = "ask";  // "ask" | "readOnly"
    // v1.4.2 (ACP-R11-01 / SR-27 / BR-94): controlled per-profile child-process
    // environment entries ("KEY=VALUE"). They are applied *over* the inherited
    // parent block by ProcessRunner (no shell), which is what Electron-as-Node
    // agents need (ELECTRON_RUN_AS_NODE=1) without a native launcher shim.
    // SanitizeEnv() is the only writer-safe path: it bounds the list/lengths and
    // refuses every security-critical override (PATH, SystemRoot, COMSPEC...).
    std::vector<std::string> env;

    // Bounded, conservative environment policy (pure / unit-tested).
    //   * at most kMaxAcpEnvEntries entries, key <= 64 ASCII bytes,
    //     value <= 1024 bytes, no NUL/newline, "KEY=VALUE" only
    //   * security-critical names (case-insensitive) are dropped:
    //     PATH, PATHEXT, SystemRoot, SystemDrive, windir, COMSPEC, OS,
    //     USERPROFILE, HOMEDRIVE, HOMEPATH, APPDATA, LOCALAPPDATA, TEMP, TMP,
    //     PROGRAMFILES*, COMMONPROGRAMFILES*, ALLUSERSPROFILE, NODE_OPTIONS,
    //     ELECTRON_RUN_AS_NODE is explicitly allowed (functional switch).
    static constexpr std::size_t kMaxAcpEnvEntries = 16;
    static bool IsForbiddenEnvKey(std::string_view key);
    static std::vector<std::string> SanitizeEnv(const std::vector<std::string>& entries);
};

struct AcpSettings {
    std::string activeProfileId;         // empty -> first discovered profile
    std::vector<AcpProfileSettings> savedProfiles;
    bool autoDiscover = true;
    bool confirmWrite = true;            // fs/write_text_file needs the permission card
    bool allowTerminal = true;           // terminal/create allowed with workspace scope
    std::string permissionMode = "ask";  // global default for new sessions
    int maxSessionUpdates = 0;           // 0 -> security/Limits kAcpMaxSessionUpdates
    // v1.4.3 (EXT-AGENT-01 / SR-32): opt-in live-agent Named Pipe interface.
    // Fail-closed default: no pipe, no discovery manifest, no listener.
    bool externalAgentApi = false;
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
    // "layout.panelHeight" (clamped 110..2000) and "editor.overlayScrollbars".
    // v1.4.5 (UX-DROP-MICA-01 / BR-111): the experimental translucent theme
    // setting was retired; a legacy config.json that still carries that old key
    // keeps loading silently (unknown keys are preserved by ConfigStore and
    // never validated by AppSettings::FromConfig).
    float sidebarWidth = 250.0f;
    float panelHeight = 220.0f;
    bool overlayScrollbars = true;

    // v1.3.0 (BR-59 / UX-R8-03): user keyboard-shortcut overrides persisted in
    // config.json as the "keybindings" object: stable command ID -> canonical
    // chord text (e.g. "editor.toggle_word_wrap": "Alt+Z", "editor.redo":
    // "Ctrl+Shift+Z"). An empty value is an explicit unbind. The core layer is
    // UI independent: it only stores strings, CommandController validates and
    // applies them (NFR-09).
    std::unordered_map<std::string, std::string> keybindings;

    // v1.4.0 (BUILD-R9-01 / BR-74): structured compile presets. `presets` is
    // never empty after FromConfig() (built-in Debug/Release are materialised
    // and are freely cloneable / deletable down to one). `activePresetId` is
    // persisted as "build.activePresetId" and resolved through
    // effectiveActivePresetId() so an unknown id can never crash the build path.
    // v1.4.1 (BR-87): ACP agent quick-settings / saved profiles.
    AcpSettings acp;

    std::vector<BuildPreset> presets;
    std::string activePresetId;

    static AppSettings FromConfig(const ConfigStore& config);
    void SaveTo(ConfigStore& config) const;

    // ---- v1.4.0 build-preset accessors -------------------------------------
    // Returns the preset with `id` or nullptr. The active preset falls back to
    // the first preset when activePresetId is empty/unknown.
    const BuildPreset* findPreset(std::string_view id) const;
    BuildPreset* findPreset(std::string_view id);
    const BuildPreset* activePreset() const;
    BuildPreset* activePreset();
    // Non-empty id that always addresses an existing preset.
    std::string effectiveActivePresetId() const;
    // Switches the active preset id only: saved preset details are preserved
    // verbatim (BUILD-R9-01: switching must never overwrite another preset).
    bool setActivePreset(std::string_view id);
    // Adds a deep copy of the active preset under a fresh unique id/name and
    // makes it active. Returns the new id (empty when no preset exists).
    std::string cloneActivePreset(std::string_view newName = {});
    // Removes a preset; the last remaining preset cannot be removed. When the
    // deleted preset was active the first remaining preset becomes active.
    bool removePreset(std::string_view id);
    bool renamePreset(std::string_view id, std::string_view newName);
    // Legacy compatibility (v1.3.0 "build.customFlags"): tokens are folded into
    // the active preset's compile/link fields without losing any flag.
    void applyLegacyCustomFlags(std::string_view flags);
    // The active preset serialized back to a v1.3.0 style customFlags string
    // (used by the legacy ToolchainDialog flags edit box / MainWindow field).
    std::string activePresetFlagsText() const;

    // Cold-start materialisation (FUNC-R4-01 / T0.1): when configFile is
    // missing, writes a full-schema default config.json; an existing file is
    // never overwritten. Returns false only when the write fails.
    static bool materializeConfig(ConfigStore& config, std::string* error);
};

}  // namespace npide
