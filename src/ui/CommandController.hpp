// SPDX-License-Identifier: MIT
// Command identifiers, keyboard shortcut table and handler dispatch shared by
// the menu bar, toolbar buttons and the window keyboard router.
#pragma once

#include <windows.h>

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace npide::ui {

enum class Command : std::uint16_t {
    None = 0,
    // File
    NewFile,
    NewWindow,
    OpenFile,
    OpenFolder,
    CloseFolder,
    Save,
    SaveAs,
    SaveAll,
    CloseTab,
    CloseWindow,
    ExitApp,
    ReloadFile,
    KeepLocalFile,
    // Edit
    Undo,
    Redo,
    Cut,
    Copy,
    Paste,
    SelectAll,
    DuplicateLine,
    DeleteLine,
    MoveLineUp,
    MoveLineDown,
    ToggleComment,
    IndentMore,
    IndentLess,
    TrimTrailingWhitespace,
    // Search / navigation
    Find,
    Replace,
    FindNext,
    FindPrevious,
    GoToLine,
    QuickOpenFile,
    WorkspaceSearch,
    NextTab,
    PreviousTab,
    GoToDefinition,
    FindReferences,
    // v1.3.0 BR-59: previously hard-coded in MainWindow::onKeyDown; now first
    // class, user-rebindable commands.
    PeekDefinition,
    NavigateBack,
    NavigateForward,
    Outline,
    WorkspaceSymbol,
    QuickFix,
    // View
    ToggleWordWrap,
    ToggleWhitespace,
    ToggleIndentGuides,
    ToggleBreadcrumb,
    ToggleSidebar,
    TogglePanel,
    ToggleFocusMode,
    ZoomIn,
    ZoomOut,
    ZoomReset,
    CycleTheme,
    ToggleThemeMode,
    // v1.4.0 (SR-22 / ACP-R9-01): ACP agent dock (mode A) visibility toggle.
    ToggleAgentPanel,
    // Build / toolchain
    Build,
    BuildAndRun,
    RunLastBuild,
    StopBuild,
    BuildDebugPreset,
    BuildReleasePreset,
    ToolchainPanel,
    RefreshToolchain,
    // Workspace / security
    TrustWorkspace,
    OpenSettings,
    RecentFile1,
    RecentFile2,
    RecentFile3,
    RecentFile4,
    RecentFile5,
    RecentFile6,
    // Help
    About,
    KeyboardShortcuts,
};

struct KeyChord {
    UINT virtualKey = 0;
    bool ctrl = false;
    bool shift = false;
    bool alt = false;

    bool operator==(const KeyChord& other) const = default;
};

struct ShortcutEntry {
    Command command = Command::None;
    KeyChord chord;
    std::wstring display;
};

class CommandController {
public:
    CommandController() = default;

    void bind(Command command, std::function<void()> handler);
    void bindChecked(Command command, std::function<bool()> isChecked);
    void bindEnabled(Command command, std::function<bool()> isEnabled);

    void execute(Command command);
    bool canExecute(Command command);
    bool isChecked(Command command);
    bool isBound(Command command) const;

    void addShortcut(Command command, KeyChord chord, std::wstring display);
    Command lookupShortcut(const KeyChord& chord) const;
    std::wstring shortcutText(Command command) const;
    const std::vector<ShortcutEntry>& shortcuts() const { return shortcuts_; }

    // Registers the default NotePad-LiteIDE shortcut set (UI-05).
    void installDefaultShortcuts();
    // Removes shortcuts so a menu definition does not duplicate them.
    void clearShortcuts();

    static const wchar_t* DisplayName(Command command);

    // ---- v1.3.0 (BR-59 / RAC-54) configurable shortcut system -------------
    // Stable persisted command IDs: Command::None -> "" (never persisted),
    // every other enumerator has a permanent, human readable ID such as
    // "editor.toggle_word_wrap" or "navigation.peek_definition". Unknown IDs
    // map back to Command::None.
    static std::string CommandId(Command command);
    static Command CommandFromId(std::string_view id);

    // Canonical chord text with normalised modifier order (Ctrl, Shift, Alt)
    // and a stable key spelling, e.g. "Ctrl+Shift+Alt+F12", "Ctrl+.",
    // "Alt+\u2190". FormatChord returns "" for an empty chord; ParseChord
    // accepts the same canonical form (case-insensitive, any modifier order,
    // optional spaces) plus common aliases ("Escape", "Left", "PageUp", ...).
    // ParseChord(\"\") and modifier-only text return std::nullopt.
    static std::string FormatChord(const KeyChord& chord);
    static std::optional<KeyChord> ParseChord(std::string_view text);
    // True for chords owned by Windows and therefore never rebindable:
    // Alt+F4 / Alt+Space / Alt+Tab / Alt+Esc / Alt+PrintScreen, the Win keys,
    // the F10 menu-bar key, Ctrl+Alt+Delete and Ctrl+Shift+Esc.
    static bool IsReservedChord(const KeyChord& chord);

    // Rebinds `command` to exactly one chord after removing its previous
    // entries. Returns false (and leaves the table untouched) for an empty or
    // OS reserved chord and for a chord that already belongs to another
    // command; use findConflict() first for the interactive replace flow.
    bool setShortcut(Command command, KeyChord chord);
    // Removes every binding of `command`; returns true when one existed.
    bool removeShortcut(Command command);
    // First OTHER command bound to `chord` (Command::None when free).
    Command findConflict(const KeyChord& chord, Command exclude = Command::None) const;
    // Applies persisted overrides on top of the current table. Entries:
    //   * known command ID + parsable chord -> rebind (a conflicting owner is
    //     unbound first so the persisted state always wins),
    //   * known command ID + empty value       -> remove the command binding,
    //   * malformed / unknown IDs and reserved chords are ignored.
    void installOverrides(const std::unordered_map<std::string, std::string>& overrides);
    // Inverse of installOverrides(): only the commands whose current chords
    // differ from the built-in defaults are emitted ("" = explicitly unbound),
    // so the persisted config stays a minimal diff.
    std::unordered_map<std::string, std::string> exportOverrides() const;
    // Drops every override / user binding and reinstalls the built-in table.
    void restoreDefaultShortcuts();
    // Snapshot of the live table, sorted by command id (menu / dialog model).
    std::vector<ShortcutEntry> allShortcuts() const;
    // The built-in table (independent of the live state).
    static std::vector<ShortcutEntry> defaultShortcuts();

private:
    std::unordered_map<Command, std::function<void()>> handlers_;
    std::unordered_map<Command, std::function<bool()>> checked_;
    std::unordered_map<Command, std::function<bool()>> enabled_;
    std::vector<ShortcutEntry> shortcuts_;
};

}  // namespace npide::ui
