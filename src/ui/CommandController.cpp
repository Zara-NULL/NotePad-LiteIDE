// SPDX-License-Identifier: MIT
// Command dispatch + default shortcut table, stable command IDs, chord
// parse/format and the user override (rebinding) layer (v1.3.0 BR-59).
#include "ui/CommandController.hpp"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <map>
#include <set>
#include <string>
#include <utility>

#include "core/Encoding.hpp"
#include "core/StringUtil.hpp"

namespace npide::ui {
namespace {

constexpr bool kCtrl = true;

KeyChord Chord(UINT vk, bool ctrl, bool shift, bool alt = false) {
    KeyChord chord;
    chord.virtualKey = vk;
    chord.ctrl = ctrl;
    chord.shift = shift;
    chord.alt = alt;
    return chord;
}

// ---- stable command IDs (v1.3.0 BR-59) ------------------------------------
// The IDs are persisted in config.json ("keybindings"), so they are a public
// contract: never rename or reuse one, only append.
struct CommandIdEntry {
    Command command;
    const char* id;
};

constexpr CommandIdEntry kCommandIds[] = {
    {Command::None, ""},
    // File
    {Command::NewFile, "file.new"},
    {Command::NewWindow, "file.new_window"},
    {Command::OpenFile, "file.open"},
    {Command::OpenFolder, "file.open_folder"},
    {Command::CloseFolder, "file.close_folder"},
    {Command::Save, "file.save"},
    {Command::SaveAs, "file.save_as"},
    {Command::SaveAll, "file.save_all"},
    {Command::CloseTab, "file.close_tab"},
    {Command::CloseWindow, "file.close_window"},
    {Command::ExitApp, "file.exit"},
    {Command::ReloadFile, "file.reload"},
    {Command::KeepLocalFile, "file.keep_local"},
    // Edit
    {Command::Undo, "editor.undo"},
    {Command::Redo, "editor.redo"},
    {Command::Cut, "editor.cut"},
    {Command::Copy, "editor.copy"},
    {Command::Paste, "editor.paste"},
    {Command::SelectAll, "editor.select_all"},
    {Command::DuplicateLine, "editor.duplicate_line"},
    {Command::DeleteLine, "editor.delete_line"},
    {Command::MoveLineUp, "editor.move_line_up"},
    {Command::MoveLineDown, "editor.move_line_down"},
    {Command::ToggleComment, "editor.toggle_comment"},
    {Command::IndentMore, "editor.indent_more"},
    {Command::IndentLess, "editor.indent_less"},
    {Command::TrimTrailingWhitespace, "editor.trim_trailing_whitespace"},
    // Search / navigation
    {Command::Find, "search.find"},
    {Command::Replace, "search.replace"},
    {Command::FindNext, "search.find_next"},
    {Command::FindPrevious, "search.find_previous"},
    {Command::GoToLine, "search.go_to_line"},
    {Command::QuickOpenFile, "search.quick_open_file"},
    {Command::WorkspaceSearch, "search.workspace_search"},
    {Command::NextTab, "navigation.next_tab"},
    {Command::PreviousTab, "navigation.previous_tab"},
    {Command::GoToDefinition, "navigation.go_to_definition"},
    {Command::FindReferences, "navigation.find_references"},
    {Command::PeekDefinition, "navigation.peek_definition"},
    {Command::NavigateBack, "navigation.back"},
    {Command::NavigateForward, "navigation.forward"},
    {Command::Outline, "navigation.outline"},
    {Command::WorkspaceSymbol, "navigation.workspace_symbol"},
    {Command::QuickFix, "navigation.quick_fix"},
    // View / editor presentation
    {Command::ToggleWordWrap, "editor.toggle_word_wrap"},
    {Command::ToggleWhitespace, "editor.toggle_whitespace"},
    {Command::ToggleIndentGuides, "editor.toggle_indent_guides"},
    {Command::ToggleBreadcrumb, "view.toggle_breadcrumb"},
    {Command::ToggleSidebar, "view.toggle_sidebar"},
    {Command::TogglePanel, "view.toggle_panel"},
    {Command::ToggleFocusMode, "view.toggle_focus_mode"},
    {Command::ZoomIn, "editor.zoom_in"},
    {Command::ZoomOut, "editor.zoom_out"},
    {Command::ZoomReset, "editor.zoom_reset"},
    {Command::CycleTheme, "view.cycle_theme"},
    {Command::ToggleThemeMode, "view.toggle_theme_mode"},
    // v1.4.0 (SR-22 / ACP-R9-01): AgentPanel toggle (ACP mode A dock).
    {Command::ToggleAgentPanel, "view.toggle_agent_panel"},
    // Build / toolchain
    {Command::Build, "build.build"},
    {Command::BuildAndRun, "build.build_and_run"},
    {Command::RunLastBuild, "build.run_last"},
    {Command::StopBuild, "build.stop"},
    {Command::BuildDebugPreset, "build.debug_preset"},
    {Command::BuildReleasePreset, "build.release_preset"},
    {Command::ToolchainPanel, "build.toolchain_panel"},
    {Command::RefreshToolchain, "build.refresh_toolchain"},
    // Workspace / security
    {Command::TrustWorkspace, "workspace.trust"},
    {Command::OpenSettings, "workspace.open_settings"},
    {Command::RecentFile1, "recent.file_1"},
    {Command::RecentFile2, "recent.file_2"},
    {Command::RecentFile3, "recent.file_3"},
    {Command::RecentFile4, "recent.file_4"},
    {Command::RecentFile5, "recent.file_5"},
    {Command::RecentFile6, "recent.file_6"},
    // Help
    {Command::About, "help.about"},
    {Command::KeyboardShortcuts, "help.keyboard_shortcuts"},
};

// Names that were considered while the feature was designed; accepted as
// aliases so a hand-written config keeps working, never written back.
struct CommandIdAlias {
    const char* alias;
    Command command;
};

constexpr CommandIdAlias kCommandIdAliases[] = {
    {"view.toggle_word_wrap", Command::ToggleWordWrap},
    {"view.toggle_whitespace", Command::ToggleWhitespace},
    {"view.toggle_indent_guides", Command::ToggleIndentGuides},
    {"view.zoom_in", Command::ZoomIn},
    {"view.zoom_out", Command::ZoomOut},
    {"view.zoom_reset", Command::ZoomReset},
    {"edit.undo", Command::Undo},
    {"edit.redo", Command::Redo},
    {"navigation.peek", Command::PeekDefinition},
    {"navigation.navigate_back", Command::NavigateBack},
    {"navigation.navigate_forward", Command::NavigateForward},
    {"file.quit", Command::ExitApp},
    {"help.shortcuts", Command::KeyboardShortcuts},
};

// ---- key spellings ---------------------------------------------------------
struct KeyNameEntry {
    UINT virtualKey;
    const char* name;
};

// Canonical names used by FormatChord and accepted by ParseChord (plus the
// aliases handled in ParseChordKey).
constexpr KeyNameEntry kKeyNames[] = {
    {VK_ESCAPE, "Esc"},
    {VK_BACK, "Backspace"},
    {VK_TAB, "Tab"},
    {VK_RETURN, "Enter"},
    {VK_SPACE, "Space"},
    {VK_DELETE, "Delete"},
    {VK_INSERT, "Insert"},
    {VK_HOME, "Home"},
    {VK_END, "End"},
    {VK_PRIOR, "PageUp"},
    {VK_NEXT, "PageDown"},
    {VK_UP, "\xE2\x86\x91"},     // U+2191 UPWARDS ARROW
    {VK_DOWN, "\xE2\x86\x93"},   // U+2193 DOWNWARDS ARROW
    {VK_LEFT, "\xE2\x86\x90"},   // U+2190 LEFTWARDS ARROW
    {VK_RIGHT, "\xE2\x86\x92"},  // U+2192 RIGHTWARDS ARROW
    {VK_CAPITAL, "CapsLock"},
    {VK_NUMLOCK, "NumLock"},
    {VK_SCROLL, "ScrollLock"},
    {VK_SNAPSHOT, "PrintScreen"},
    {VK_PAUSE, "Pause"},
    {VK_APPS, "Menu"},
    {VK_LWIN, "LWin"},
    {VK_RWIN, "RWin"},
    {VK_OEM_PERIOD, "."},
    {VK_OEM_COMMA, ","},
    {VK_OEM_MINUS, "-"},
    {VK_OEM_PLUS, "="},
    {VK_OEM_1, ";"},
    {VK_OEM_2, "/"},
    {VK_OEM_3, "`"},
    {VK_OEM_4, "["},
    {VK_OEM_5, "\\"},
    {VK_OEM_6, "]"},
    {VK_OEM_7, "'"},
    {VK_OEM_8, "Oem8"},
    {VK_OEM_102, "Oem102"},
};

std::string FormatVirtualKey(UINT virtualKey) {
    if (virtualKey == 0) return {};
    if (virtualKey >= 'A' && virtualKey <= 'Z') {
        return std::string(1, static_cast<char>(virtualKey));
    }
    if (virtualKey >= '0' && virtualKey <= '9') {
        return std::string(1, static_cast<char>(virtualKey));
    }
    if (virtualKey >= VK_F1 && virtualKey <= VK_F24) {
        return "F" + std::to_string(static_cast<int>(virtualKey - VK_F1 + 1));
    }
    if (virtualKey >= VK_NUMPAD0 && virtualKey <= VK_NUMPAD9) {
        return "Num" + std::to_string(static_cast<int>(virtualKey - VK_NUMPAD0));
    }
    for (const KeyNameEntry& entry : kKeyNames) {
        if (entry.virtualKey == virtualKey) return entry.name;
    }
    // Unknown virtual key: deterministic, parseable "VK_0xNN" escape hatch.
    static constexpr char kHex[] = "0123456789ABCDEF";
    std::string out = "VK_0x";
    const unsigned value = static_cast<unsigned>(virtualKey);
    out.push_back(kHex[(value >> 8) & 0xF]);
    out.push_back(kHex[(value >> 4) & 0xF]);
    out.push_back(kHex[value & 0xF]);
    return out;
}

// Parses one key token (lower case). Returns 0 for an unknown token.
UINT ParseKeyToken(std::string_view token) {
    if (token.empty()) return 0;
    const std::string lower = str::ToLowerAscii(token);
    // Letters, digits and punctuation are single byte tokens.
    if (lower.size() == 1) {
        const char ch = lower[0];
        if (ch >= 'a' && ch <= 'z') return static_cast<UINT>(ch - 'a' + 'A');
        if (ch >= '0' && ch <= '9') return static_cast<UINT>(ch);
        switch (ch) {
            case '.': return VK_OEM_PERIOD;
            case ',': return VK_OEM_COMMA;
            case '-': return VK_OEM_MINUS;
            case '=': return VK_OEM_PLUS;
            case '+': return VK_OEM_PLUS;
            case ';': return VK_OEM_1;
            case '/': return VK_OEM_2;
            case '`': return VK_OEM_3;
            case '[': return VK_OEM_4;
            case '\\': return VK_OEM_5;
            case ']': return VK_OEM_6;
            case '\'': return VK_OEM_7;
            default: break;
        }
    }
    // Multi-byte arrow glyphs (canonical FormatChord output).
    if (token == "\xE2\x86\x91") return VK_UP;
    if (token == "\xE2\x86\x93") return VK_DOWN;
    if (token == "\xE2\x86\x90") return VK_LEFT;
    if (token == "\xE2\x86\x92") return VK_RIGHT;
    // F1..F24.
    if (lower.size() >= 2 && lower[0] == 'f') {
        const std::string digits = lower.substr(1);
        bool allDigits = true;
        for (char c : digits) {
            if (c < '0' || c > '9') allDigits = false;
        }
        if (allDigits && digits.size() <= 2) {
            const int number = std::atoi(digits.c_str());
            if (number >= 1 && number <= 24) {
                return static_cast<UINT>(VK_F1 + number - 1);
            }
        }
    }
    // Numpad digits.
    const std::string_view numpadPrefix = "numpad";
    std::string_view digitsPart;
    if (lower.rfind("num", 0) == 0) {
        digitsPart = std::string_view(lower).substr(3);
    } else if (lower.rfind(numpadPrefix, 0) == 0) {
        digitsPart = std::string_view(lower).substr(numpadPrefix.size());
    }
    if (!digitsPart.empty() && digitsPart.size() == 1 && digitsPart[0] >= '0' &&
        digitsPart[0] <= '9') {
        return static_cast<UINT>(VK_NUMPAD0 + (digitsPart[0] - '0'));
    }
    // VK_0xNN escape hatch.
    if (lower.rfind("vk_0x", 0) == 0 && lower.size() > 5) {
        char* end = nullptr;
        const unsigned long value = std::strtoul(lower.c_str() + 5, &end, 16);
        if (end != nullptr && *end == '\0' && value > 0 && value <= 0xFFu) {
            return static_cast<UINT>(value);
        }
    }
    // Named aliases (lower case).
    struct Alias {
        const char* name;
        UINT virtualKey;
    };
    static constexpr Alias kAliases[] = {
        {"escape", VK_ESCAPE},     {"esc", VK_ESCAPE},
        {"space", VK_SPACE},       {"spacebar", VK_SPACE},
        {"tab", VK_TAB},           {"enter", VK_RETURN},
        {"return", VK_RETURN},     {"backspace", VK_BACK},
        {"back", VK_BACK},         {"delete", VK_DELETE},
        {"del", VK_DELETE},        {"insert", VK_INSERT},
        {"ins", VK_INSERT},        {"home", VK_HOME},
        {"end", VK_END},           {"pageup", VK_PRIOR},
        {"pgup", VK_PRIOR},        {"prior", VK_PRIOR},
        {"pagedown", VK_NEXT},     {"pgdn", VK_NEXT},
        {"next", VK_NEXT},         {"up", VK_UP},
        {"arrowup", VK_UP},        {"down", VK_DOWN},
        {"arrowdown", VK_DOWN},    {"left", VK_LEFT},
        {"arrowleft", VK_LEFT},    {"right", VK_RIGHT},
        {"arrowright", VK_RIGHT},  {"capslock", VK_CAPITAL},
        {"caps", VK_CAPITAL},      {"numlock", VK_NUMLOCK},
        {"scrolllock", VK_SCROLL}, {"printscreen", VK_SNAPSHOT},
        {"print", VK_SNAPSHOT},    {"snapshot", VK_SNAPSHOT},
        {"pause", VK_PAUSE},       {"menu", VK_APPS},
        {"apps", VK_APPS},         {"lwin", VK_LWIN},
        {"winleft", VK_LWIN},      {"rwin", VK_RWIN},
        {"winright", VK_RWIN},     {"plus", VK_OEM_PLUS},
        {"minus", VK_OEM_MINUS},   {"period", VK_OEM_PERIOD},
        {"comma", VK_OEM_COMMA},   {"slash", VK_OEM_2},
        {"backslash", VK_OEM_5},   {"semicolon", VK_OEM_1},
        {"quote", VK_OEM_7},       {"backtick", VK_OEM_3},
        {"bracketleft", VK_OEM_4}, {"bracketright", VK_OEM_6},
        {"oem8", VK_OEM_8},        {"oem102", VK_OEM_102},
    };
    for (const Alias& alias : kAliases) {
        if (lower == alias.name) return alias.virtualKey;
    }
    return 0;
}

}  // namespace

void CommandController::bind(Command command, std::function<void()> handler) {
    handlers_[command] = std::move(handler);
}

void CommandController::bindChecked(Command command, std::function<bool()> isChecked) {
    checked_[command] = std::move(isChecked);
}

void CommandController::bindEnabled(Command command, std::function<bool()> isEnabled) {
    enabled_[command] = std::move(isEnabled);
}

void CommandController::execute(Command command) {
    const auto it = handlers_.find(command);
    if (it == handlers_.end() || !it->second) return;
    if (!canExecute(command)) return;
    it->second();
}

bool CommandController::canExecute(Command command) {
    const auto it = enabled_.find(command);
    if (it == enabled_.end() || !it->second) return true;
    return it->second();
}

bool CommandController::isChecked(Command command) {
    const auto it = checked_.find(command);
    if (it == checked_.end() || !it->second) return false;
    return it->second();
}

bool CommandController::isBound(Command command) const {
    return handlers_.find(command) != handlers_.end();
}

void CommandController::addShortcut(Command command, KeyChord chord, std::wstring display) {
    shortcuts_.push_back(ShortcutEntry{command, chord, std::move(display)});
}

Command CommandController::lookupShortcut(const KeyChord& chord) const {
    for (const auto& entry : shortcuts_) {
        if (entry.chord == chord) return entry.command;
    }
    return Command::None;
}

std::wstring CommandController::shortcutText(Command command) const {
    for (const auto& entry : shortcuts_) {
        if (entry.command == command) return entry.display;
    }
    return {};
}

void CommandController::clearShortcuts() { shortcuts_.clear(); }

void CommandController::installDefaultShortcuts() {
    shortcuts_.clear();
    // File
    addShortcut(Command::NewFile, Chord('N', kCtrl, false), L"Ctrl+N");
    addShortcut(Command::NewWindow, Chord('N', kCtrl, true), L"Ctrl+Shift+N");
    addShortcut(Command::OpenFile, Chord('O', kCtrl, false), L"Ctrl+O");
    addShortcut(Command::Save, Chord('S', kCtrl, false), L"Ctrl+S");
    addShortcut(Command::SaveAs, Chord('S', kCtrl, true), L"Ctrl+Shift+S");
    addShortcut(Command::CloseTab, Chord('W', kCtrl, false), L"Ctrl+W");
    addShortcut(Command::CloseWindow, Chord('W', kCtrl, true), L"Ctrl+Shift+W");
    // Edit
    addShortcut(Command::Undo, Chord('Z', kCtrl, false), L"Ctrl+Z");
    addShortcut(Command::Redo, Chord('Y', kCtrl, false), L"Ctrl+Y");
    addShortcut(Command::Redo, Chord('Z', kCtrl, true), L"Ctrl+Shift+Z");
    addShortcut(Command::Cut, Chord('X', kCtrl, false), L"Ctrl+X");
    addShortcut(Command::Copy, Chord('C', kCtrl, false), L"Ctrl+C");
    addShortcut(Command::Paste, Chord('V', kCtrl, false), L"Ctrl+V");
    addShortcut(Command::SelectAll, Chord('A', kCtrl, false), L"Ctrl+A");
    addShortcut(Command::DuplicateLine, Chord('D', kCtrl, false), L"Ctrl+D");
    addShortcut(Command::ToggleComment, Chord('K', kCtrl, false), L"Ctrl+K");
    addShortcut(Command::MoveLineUp, Chord(VK_UP, false, false, true), L"Alt+Up");
    addShortcut(Command::MoveLineDown, Chord(VK_DOWN, false, false, true), L"Alt+Down");
    // Search / navigation
    addShortcut(Command::Find, Chord('F', kCtrl, false), L"Ctrl+F");
    addShortcut(Command::Replace, Chord('H', kCtrl, false), L"Ctrl+H");
    addShortcut(Command::FindNext, Chord(VK_F3, false, false, false), L"F3");
    addShortcut(Command::FindPrevious, Chord(VK_F3, false, true), L"Shift+F3");
    addShortcut(Command::GoToLine, Chord('G', kCtrl, false), L"Ctrl+G");
    addShortcut(Command::QuickOpenFile, Chord('P', kCtrl, false), L"Ctrl+P");
    addShortcut(Command::WorkspaceSearch, Chord('F', kCtrl, true), L"Ctrl+Shift+F");
    addShortcut(Command::NextTab, Chord(VK_TAB, kCtrl, false), L"Ctrl+Tab");
    addShortcut(Command::PreviousTab, Chord(VK_TAB, kCtrl, true), L"Ctrl+Shift+Tab");
    addShortcut(Command::GoToDefinition, Chord(VK_F12, false, false, false), L"F12");
    addShortcut(Command::FindReferences, Chord(VK_F12, false, true), L"Shift+F12");
    // v1.3.0 BR-59: navigation-history / peek commands moved out of the hard-coded
    // onKeyDown branches so the shortcut map can rebind them.
    addShortcut(Command::PeekDefinition, Chord(VK_F12, false, false, true), L"Alt+F12");
    addShortcut(Command::NavigateBack, Chord(VK_LEFT, false, false, true), L"Alt+\u2190");
    addShortcut(Command::NavigateForward, Chord(VK_RIGHT, false, false, true), L"Alt+\u2192");
    addShortcut(Command::Outline, Chord('O', kCtrl, true), L"Ctrl+Shift+O");
    addShortcut(Command::WorkspaceSymbol, Chord('T', kCtrl, false), L"Ctrl+T");
    addShortcut(Command::QuickFix, Chord(VK_OEM_PERIOD, kCtrl, false), L"Ctrl+.");
    // View
    addShortcut(Command::ToggleWordWrap, Chord('Z', false, false, true), L"Alt+Z");
    addShortcut(Command::ToggleBreadcrumb, Chord('B', kCtrl, true), L"Ctrl+Shift+B");
    addShortcut(Command::ToggleSidebar, Chord('B', kCtrl, false), L"Ctrl+B");
    addShortcut(Command::TogglePanel, Chord('J', kCtrl, false), L"Ctrl+J");
    addShortcut(Command::ToggleFocusMode, Chord(VK_F11, false, false, false), L"F11");
    addShortcut(Command::ZoomIn, Chord(VK_OEM_PLUS, kCtrl, false), L"Ctrl++");
    addShortcut(Command::ZoomIn, Chord(VK_OEM_PLUS, kCtrl, true), L"Ctrl+Shift++");
    addShortcut(Command::ZoomOut, Chord(VK_OEM_MINUS, kCtrl, false), L"Ctrl+-");
    addShortcut(Command::ZoomOut, Chord(VK_OEM_MINUS, kCtrl, true), L"Ctrl+Shift+-");
    addShortcut(Command::ZoomReset, Chord('0', kCtrl, false), L"Ctrl+0");
    // v1.4.0 (SR-22 / ACP-R9-01): Ctrl+Shift+A is free in the built-in table
    // (Ctrl+Shift+N/S/W/Z/O/B/F/F5 are taken); the ACP dock is user-rebindable.
    addShortcut(Command::ToggleAgentPanel, Chord('A', kCtrl, true), L"Ctrl+Shift+A");
    // Build
    addShortcut(Command::Build, Chord(VK_F7, false, false, false), L"F7");
    addShortcut(Command::BuildAndRun, Chord(VK_F5, false, false, false), L"F5");
    addShortcut(Command::StopBuild, Chord(VK_F5, kCtrl, true), L"Ctrl+Shift+F5");
}

const wchar_t* CommandController::DisplayName(Command command) {
    switch (command) {
        case Command::NewFile: return L"新建文件";
        case Command::NewWindow: return L"新建窗口";
        case Command::OpenFile: return L"打开文件…";
        case Command::OpenFolder: return L"打开文件夹…";
        case Command::CloseFolder: return L"关闭文件夹";
        case Command::Save: return L"保存";
        case Command::SaveAs: return L"另存为…";
        case Command::SaveAll: return L"全部保存";
        case Command::CloseTab: return L"关闭标签页";
        case Command::CloseWindow: return L"关闭窗口";
        case Command::ExitApp: return L"退出";
        case Command::ReloadFile: return L"重新加载";
        case Command::KeepLocalFile: return L"保留本地内容";
        case Command::Undo: return L"撤销";
        case Command::Redo: return L"重做";
        case Command::Cut: return L"剪切";
        case Command::Copy: return L"复制";
        case Command::Paste: return L"粘贴";
        case Command::SelectAll: return L"全选";
        case Command::DuplicateLine: return L"复制当前行";
        case Command::DeleteLine: return L"删除当前行";
        case Command::MoveLineUp: return L"上移当前行";
        case Command::MoveLineDown: return L"下移当前行";
        case Command::ToggleComment: return L"切换注释";
        case Command::IndentMore: return L"增加缩进";
        case Command::IndentLess: return L"减少缩进";
        case Command::TrimTrailingWhitespace: return L"清理行尾空格";
        case Command::Find: return L"查找…";
        case Command::Replace: return L"替换…";
        case Command::FindNext: return L"查找下一个";
        case Command::FindPrevious: return L"查找上一个";
        case Command::GoToLine: return L"转到行…";
        case Command::QuickOpenFile: return L"快速打开文件…";
        case Command::WorkspaceSearch: return L"在文件夹中查找…";
        case Command::NextTab: return L"下一个标签页";
        case Command::PreviousTab: return L"上一个标签页";
        case Command::GoToDefinition: return L"转到定义";
        case Command::FindReferences: return L"查找所有引用";
        case Command::PeekDefinition: return L"预览定义";
        case Command::NavigateBack: return L"后退";
        case Command::NavigateForward: return L"前进";
        case Command::Outline: return L"文件大纲…";
        case Command::WorkspaceSymbol: return L"工作区符号…";
        case Command::QuickFix: return L"快速修复…";
        case Command::ToggleWordWrap: return L"自动换行";
        case Command::ToggleWhitespace: return L"显示空白字符";
        case Command::ToggleIndentGuides: return L"显示缩进参考线";
        case Command::ToggleBreadcrumb: return L"显示面包屑";
        case Command::ToggleSidebar: return L"显示文件树";
        case Command::TogglePanel: return L"显示输出面板";
        case Command::ToggleFocusMode: return L"专注模式";
        case Command::ZoomIn: return L"放大";
        case Command::ZoomOut: return L"缩小";
        case Command::ZoomReset: return L"重置缩放";
        case Command::CycleTheme: return L"切换配色主题";
        case Command::ToggleThemeMode: return L"切换浅色/深色";
        // v1.4.0 (SR-22): ACP dock. The accelerator is appended by the menu
        // builder from shortcutText(); never hard-code a chord here.
        case Command::ToggleAgentPanel: return L"Agent 助手面板";
        // v1.4.0 (UI-R9-01 / BR-75): DisplayName is reused outside the menu bar
        // (shortcut map rows, a11y names, tooltips). Hard-coding "(F7)"/"(F5)"
        // there went stale as soon as the user rebound Build/BuildAndRun, so the
        // shortcut text is now resolved dynamically through shortcutText().
        case Command::Build: return L"编译";
        case Command::BuildAndRun: return L"编译并运行";
        case Command::RunLastBuild: return L"运行上次编译结果";
        case Command::StopBuild: return L"停止编译";
        case Command::BuildDebugPreset: return L"Debug 预设";
        case Command::BuildReleasePreset: return L"Release 预设";
        case Command::ToolchainPanel: return L"工具链管理器…";
        case Command::RefreshToolchain: return L"刷新编译器嗅探";
        case Command::TrustWorkspace: return L"信任此文件夹";
        case Command::OpenSettings: return L"设置…";
        case Command::About: return L"关于 NotePad-LiteIDE";
        case Command::KeyboardShortcuts: return L"键盘快捷方式";
        default: return L"";
    }
}

// ---------------------------------------------------------------- v1.3.0 BR-59

std::string CommandController::CommandId(Command command) {
    for (const CommandIdEntry& entry : kCommandIds) {
        if (entry.command == command) return entry.id;
    }
    return {};
}

Command CommandController::CommandFromId(std::string_view id) {
    const std::string_view trimmed = str::Trim(id);
    if (trimmed.empty()) return Command::None;
    for (const CommandIdEntry& entry : kCommandIds) {
        if (trimmed == entry.id) return entry.command;
    }
    for (const CommandIdAlias& alias : kCommandIdAliases) {
        if (str::EqualsI(trimmed, alias.alias)) return alias.command;
    }
    return Command::None;
}

std::string CommandController::FormatChord(const KeyChord& chord) {
    if (chord.virtualKey == 0) return {};
    std::string out;
    if (chord.ctrl) out += "Ctrl+";
    if (chord.shift) out += "Shift+";
    if (chord.alt) out += "Alt+";
    out += FormatVirtualKey(chord.virtualKey);
    return out;
}

std::optional<KeyChord> CommandController::ParseChord(std::string_view text) {
    std::string trimmed = str::TrimCopy(text);
    if (trimmed.empty()) return std::nullopt;
    // "Ctrl++" (the traditional Zoom-in display) means Ctrl and the + key: the
    // trailing "++" would otherwise produce empty tokens.
    if (trimmed.size() >= 2 && trimmed.compare(trimmed.size() - 2, 2, "++") == 0) {
        trimmed.replace(trimmed.size() - 2, 2, "+Plus");
    }
    KeyChord chord;
    UINT virtualKey = 0;
    std::size_t begin = 0;
    while (begin <= trimmed.size()) {
        std::size_t end = trimmed.find('+', begin);
        if (end == std::string::npos) end = trimmed.size();
        const std::string_view token = str::Trim(
            std::string_view(trimmed).substr(begin, end - begin));
        if (!token.empty()) {
            if (str::EqualsI(token, "ctrl") || str::EqualsI(token, "control") ||
                str::EqualsI(token, "ctl")) {
                chord.ctrl = true;
            } else if (str::EqualsI(token, "shift")) {
                chord.shift = true;
            } else if (str::EqualsI(token, "alt")) {
                chord.alt = true;
            } else {
                // Any other token is the key; exactly one key is allowed.
                if (virtualKey != 0) return std::nullopt;
                virtualKey = ParseKeyToken(token);
                if (virtualKey == 0) return std::nullopt;
            }
        }
        if (end == trimmed.size()) break;
        begin = end + 1;
    }
    if (virtualKey == 0) return std::nullopt;
    chord.virtualKey = virtualKey;
    return chord;
}

bool CommandController::IsReservedChord(const KeyChord& chord) {
    if (chord.virtualKey == 0) return false;
    // The Windows keys never reach the application key table.
    if (chord.virtualKey == VK_LWIN || chord.virtualKey == VK_RWIN) return true;
    // Window manager / shell owned Alt combinations.
    if (chord.alt && !chord.ctrl && !chord.shift) {
        switch (chord.virtualKey) {
            case VK_F4:       // close window
            case VK_SPACE:    // system menu
            case VK_TAB:      // task switcher
            case VK_ESCAPE:   // switch window
            case VK_SNAPSHOT: // active window capture
                return true;
            default:
                break;
        }
    }
    // F10 is the menu-bar access key and belongs to the shell chrome.
    if (!chord.ctrl && !chord.shift && !chord.alt && chord.virtualKey == VK_F10) return true;
    // Secure attention / task manager.
    if (chord.ctrl && chord.alt && !chord.shift && chord.virtualKey == VK_DELETE) return true;
    if (chord.ctrl && chord.shift && !chord.alt && chord.virtualKey == VK_ESCAPE) return true;
    return false;
}

bool CommandController::setShortcut(Command command, KeyChord chord) {
    if (command == Command::None) return false;
    if (chord.virtualKey == 0) return false;
    if (IsReservedChord(chord)) return false;
    if (findConflict(chord, command) != Command::None) return false;
    removeShortcut(command);
    addShortcut(command, chord, Utf8ToWide(FormatChord(chord)));
    return true;
}

bool CommandController::removeShortcut(Command command) {
    const auto before = shortcuts_.size();
    shortcuts_.erase(
        std::remove_if(shortcuts_.begin(), shortcuts_.end(),
                       [command](const ShortcutEntry& entry) { return entry.command == command; }),
        shortcuts_.end());
    return shortcuts_.size() != before;
}

Command CommandController::findConflict(const KeyChord& chord, Command exclude) const {
    if (chord.virtualKey == 0) return Command::None;
    for (const ShortcutEntry& entry : shortcuts_) {
        if (entry.command == exclude) continue;
        if (entry.chord == chord) return entry.command;
    }
    return Command::None;
}

void CommandController::installOverrides(
    const std::unordered_map<std::string, std::string>& overrides) {
    if (overrides.empty()) return;
    // std::map keeps the application deterministic (config object order is not
    // preserved by unordered_map and two overrides may target the same chord).
    std::map<std::string, std::string> ordered(overrides.begin(), overrides.end());
    for (const auto& [id, text] : ordered) {
        const Command command = CommandFromId(id);
        if (command == Command::None) continue;
        const std::string trimmed = str::TrimCopy(text);
        if (trimmed.empty()) {
            removeShortcut(command);  // explicit unbind
            continue;
        }
        const std::optional<KeyChord> chord = ParseChord(trimmed);
        if (!chord.has_value() || IsReservedChord(*chord)) continue;  // keep default
        const Command owner = findConflict(*chord, command);
        if (owner != Command::None) removeShortcut(owner);
        removeShortcut(command);
        addShortcut(command, *chord, Utf8ToWide(FormatChord(*chord)));
    }
}

std::unordered_map<std::string, std::string> CommandController::exportOverrides() const {
    std::map<Command, std::vector<KeyChord>> current;
    for (const ShortcutEntry& entry : shortcuts_) {
        current[entry.command].push_back(entry.chord);
    }
    std::map<Command, std::vector<KeyChord>> defaults;
    for (const ShortcutEntry& entry : defaultShortcuts()) {
        defaults[entry.command].push_back(entry.chord);
    }
    std::unordered_map<std::string, std::string> overrides;
    for (const CommandIdEntry& idEntry : kCommandIds) {
        if (idEntry.command == Command::None) continue;
        const auto currentIt = current.find(idEntry.command);
        const auto defaultIt = defaults.find(idEntry.command);
        const std::vector<KeyChord> empty;
        const std::vector<KeyChord>& currentChords =
            currentIt == current.end() ? empty : currentIt->second;
        const std::vector<KeyChord>& defaultChords =
            defaultIt == defaults.end() ? empty : defaultIt->second;
        if (currentChords == defaultChords) continue;
        // Multi-chord defaults collapse to the first live chord; a command the
        // user unbound is persisted with an empty value.
        overrides[idEntry.id] = currentChords.empty() ? std::string()
                                                      : FormatChord(currentChords.front());
    }
    return overrides;
}

void CommandController::restoreDefaultShortcuts() { installDefaultShortcuts(); }

std::vector<ShortcutEntry> CommandController::allShortcuts() const {
    std::vector<ShortcutEntry> result = shortcuts_;
    std::stable_sort(result.begin(), result.end(),
                     [](const ShortcutEntry& a, const ShortcutEntry& b) {
                         return static_cast<std::uint16_t>(a.command) <
                                static_cast<std::uint16_t>(b.command);
                     });
    return result;
}

std::vector<ShortcutEntry> CommandController::defaultShortcuts() {
    CommandController defaults;
    defaults.installDefaultShortcuts();
    return defaults.shortcuts_;
}

}  // namespace npide::ui
