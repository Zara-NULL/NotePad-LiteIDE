// SPDX-License-Identifier: MIT
// Command identifiers, keyboard shortcut table and handler dispatch shared by
// the menu bar, toolbar buttons and the window keyboard router.
#pragma once

#include <windows.h>

#include <cstdint>
#include <functional>
#include <string>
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

private:
    std::unordered_map<Command, std::function<void()>> handlers_;
    std::unordered_map<Command, std::function<bool()>> checked_;
    std::unordered_map<Command, std::function<bool()>> enabled_;
    std::vector<ShortcutEntry> shortcuts_;
};

}  // namespace npide::ui
