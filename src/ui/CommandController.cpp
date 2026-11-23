// SPDX-License-Identifier: MIT
// Command dispatch + default shortcut table.
#include "ui/CommandController.hpp"

#include <algorithm>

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
        case Command::Build: return L"编译 (F7)";
        case Command::BuildAndRun: return L"编译并运行 (F5)";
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

}  // namespace npide::ui
