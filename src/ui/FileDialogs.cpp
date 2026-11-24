// SPDX-License-Identifier: MIT
// Common file/folder dialogs + self-drawn modal cards (v1.1.0 GUI-DLG-05).
#include "ui/FileDialogs.hpp"

#include <commdlg.h>
#include <shlobj.h>
#include <shobjidl.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "core/Encoding.hpp"
#include "core/StringUtil.hpp"
#include "ui/ModalCard.hpp"

#pragma comment(lib, "comdlg32.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "shell32.lib")

namespace npide::ui {
namespace {

std::wstring Wide(std::string_view text) { return Utf8ToWide(text); }

// Snapshot / restore guards: FOS_NOCHANGEDIR already prevents the shell dialog
// from moving the process CWD; the restore below is belt-and-braces so a future
// Windows regression can never leave the host process in a browsed directory.
struct WorkingDirectoryGuard {
    wchar_t original[MAX_PATH * 2]{};
    bool captured = false;

    WorkingDirectoryGuard() {
        captured = ::GetCurrentDirectoryW(static_cast<DWORD>(std::size(original)), original) != 0;
    }
    ~WorkingDirectoryGuard() {
        if (!captured) return;
        wchar_t current[MAX_PATH * 2]{};
        if (::GetCurrentDirectoryW(static_cast<DWORD>(std::size(current)), current) == 0) return;
        if (std::wcscmp(current, original) != 0) {
            ::SetCurrentDirectoryW(original);
        }
    }
};

struct ComInitializer {
    bool ownsApartment = false;
    ComInitializer() {
        const HRESULT result = ::CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        // S_FALSE still means we incremented the per-thread init count and must
        // pair it with CoUninitialize; RPC_E_CHANGED_MODE means another
        // apartment already owns the thread and must not be uninitialised here.
        ownsApartment = SUCCEEDED(result);
    }
    ~ComInitializer() {
        if (ownsApartment) ::CoUninitialize();
    }
};

// Exception-free positive integer parser for the "行[:列]" prompt.
bool ParsePositiveInt(std::string_view text, int* out) {
    if (text.empty() || out == nullptr) return false;
    int value = 0;
    for (const char ch : text) {
        if (ch < '0' || ch > '9') return false;
        value = value * 10 + (ch - '0');
        if (value > 100000000) return false;
    }
    *out = value;
    return true;
}

ModalCardSpec BaseSpec(std::string title) {
    ModalCardSpec spec;
    spec.title = std::move(title);
    spec.footerHint = "Tab 切换焦点    Enter 确认    Esc 取消";
    return spec;
}

}  // namespace

bool ShowOpenFileDialog(HWND owner, std::filesystem::path* outPath) {
    wchar_t buffer[MAX_PATH * 4]{};
    OPENFILENAMEW dialog{};
    dialog.lStructSize = sizeof(dialog);
    dialog.hwndOwner = owner;
    dialog.lpstrFilter =
        L"文本与源码 (*.txt;*.cpp;*.h;*.hpp;*.c;*.lua;*.json;*.jsonc;*.md;*.cmake;*.ps1)\0"
        L"*.txt;*.cpp;*.h;*.hpp;*.c;*.lua;*.json;*.jsonc;*.md;*.cmake;*.ps1\0所有文件 (*.*)\0*.*\0";
    dialog.lpstrFile = buffer;
    dialog.nMaxFile = static_cast<DWORD>(std::size(buffer));
    dialog.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR | OFN_ALLOWMULTISELECT |
                   OFN_EXPLORER;
    if (::GetOpenFileNameW(&dialog) == FALSE) return false;
    const std::wstring first(buffer);
    const std::size_t separator = first.find(L'\0');
    if (separator == std::wstring::npos) {
        *outPath = std::filesystem::path(first);
    } else {
        // Multi-select returns "directory\0file1\0file2\0".
        const std::wstring directory = first.substr(0, separator);
        *outPath = std::filesystem::path(directory);
    }
    return true;
}

bool ShowSaveFileDialog(HWND owner, const std::filesystem::path& initialPath,
                        std::filesystem::path* outPath) {
    wchar_t buffer[MAX_PATH * 4]{};
    if (!initialPath.empty()) {
        const std::wstring wide = initialPath.wstring();
        const std::size_t copy = std::min(wide.size(), std::size(buffer) - 1);
        std::copy_n(wide.begin(), copy, buffer);
    } else {
        const std::wstring fallback = L"untitled.txt";
        std::copy(fallback.begin(), fallback.end(), buffer);
    }
    OPENFILENAMEW dialog{};
    dialog.lStructSize = sizeof(dialog);
    dialog.hwndOwner = owner;
    dialog.lpstrFilter = L"所有文件 (*.*)\0*.*\0文本文件 (*.txt)\0*.txt\0";
    dialog.lpstrFile = buffer;
    dialog.nMaxFile = static_cast<DWORD>(std::size(buffer));
    dialog.Flags = OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
    dialog.lpstrDefExt = L"txt";
    if (::GetSaveFileNameW(&dialog) == FALSE) return false;
    *outPath = std::filesystem::path(std::wstring(buffer));
    return true;
}

bool ShowFolderPicker(HWND owner, std::filesystem::path* outPath) {
    if (outPath == nullptr) return false;
    WorkingDirectoryGuard cwdGuard;
    ComInitializer com;
    IFileOpenDialog* dialog = nullptr;
    if (FAILED(::CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER,
                                  IID_PPV_ARGS(&dialog))) ||
        dialog == nullptr) {
        return false;
    }
    DWORD options = 0;
    bool picked = false;
    if (SUCCEEDED(dialog->GetOptions(&options))) {
        options |= FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_NOCHANGEDIR | FOS_PATHMUSTEXIST;
        dialog->SetOptions(options);
    }
    dialog->SetTitle(L"打开文件夹作为工作区");
    if (SUCCEEDED(dialog->Show(owner))) {
        IShellItem* item = nullptr;
        if (SUCCEEDED(dialog->GetResult(&item)) && item != nullptr) {
            PWSTR filePath = nullptr;
            if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &filePath)) &&
                filePath != nullptr) {
                *outPath = std::filesystem::path(std::wstring(filePath));
                ::CoTaskMemFree(filePath);
                picked = true;
            }
            item->Release();
        }
    }
    dialog->Release();
    return picked;
}

std::optional<int> PromptLineNumber(HWND owner, int currentLine) {
    const std::optional<Position> position = PromptLinePosition(owner, currentLine, 0);
    if (!position.has_value()) return std::nullopt;
    return static_cast<int>(position->line) + 1;
}

std::optional<Position> PromptLinePosition(HWND owner, int currentLine, int totalLines) {
    ModalCardSpec spec = BaseSpec("转到行");
    if (totalLines > 0) {
        spec.lines.push_back({"当前文档共 " + std::to_string(totalLines) + " 行，输入行号或 行:列。",
                              ModalLineStyle::Muted});
    } else {
        spec.lines.push_back({"输入行号，或使用 行:列 精确定位。", ModalLineStyle::Muted});
    }
    spec.hasInput = true;
    spec.inputInitial = std::to_string(std::max(1, currentLine));
    spec.inputPlaceholder = "例如 42 或 42:8";
    spec.footerHint = "Enter 跳转    Esc 取消";
    spec.width = 420.0f;
    spec.buttons = {{1, "跳转", true, false, false}, {0, "取消", false, true, false}};
    const int result = ModalCard::show(owner, spec);
    if (result != 1) return std::nullopt;
    const std::string input = ModalCard::lastInput();
    // Parse "line" or "line:column".
    // Trim surrounding whitespace, then parse "line" / "line:column".
    const auto trimmed = [](std::string_view text) {
        std::size_t begin = 0;
        std::size_t end = text.size();
        while (begin < end && (text[begin] == ' ' || text[begin] == '	')) ++begin;
        while (end > begin && (text[end - 1] == ' ' || text[end - 1] == '	')) --end;
        return text.substr(begin, end - begin);
    };
    const std::string_view trimmedInput = trimmed(input);
    int line = 0;
    int column = 0;
    const std::size_t separator = trimmedInput.find(':');
    const std::string_view linePart = separator == std::string_view::npos
                                          ? trimmedInput
                                          : trimmedInput.substr(0, separator);
    const std::string_view columnPart = separator == std::string_view::npos
                                            ? std::string_view()
                                            : trimmedInput.substr(separator + 1);
    if (!ParsePositiveInt(linePart, &line) || line <= 0) return std::nullopt;
    if (!columnPart.empty() && !ParsePositiveInt(columnPart, &column)) return std::nullopt;
    if (totalLines > 0) line = std::min(line, totalLines);
    if (column < 0) column = 0;
    return Position{static_cast<Size>(line - 1), static_cast<Size>(column > 0 ? column - 1 : 0)};
}

void ShowAboutCard(HWND owner, std::string_view version) {
    ModalCardSpec spec = BaseSpec("关于 NotePad-LiteIDE");
    spec.width = 560.0f;
    spec.footerHint = "Esc 关闭";
    spec.lines = {
        {std::string("NotePad-LiteIDE ") + std::string(version), ModalLineStyle::Heading},
        {"轻量化集成开发环境 / Lightweight native IDE", ModalLineStyle::Normal},
        {"C++20 · Win32 · Direct2D/DirectWrite · DWM Mica", ModalLineStyle::Mono},
        {"独立洁净室实现，与 Microsoft 无关，MIT License。", ModalLineStyle::Normal},
        {"第三方组件：tree-sitter (MIT)、nlohmann/json (MIT)、PCRE2 (BSD-3)、Catch2 (BSL-1.0)",
         ModalLineStyle::Muted},
    };
    spec.buttons = {{0, "关闭", false, true, false}};
    ModalCard::show(owner, spec);
}

void ShowShortcutsCard(HWND owner,
                       const std::vector<std::pair<std::string, std::string>>& rows) {
    ModalCardSpec spec = BaseSpec("键盘快捷方式");
    spec.width = 560.0f;
    spec.maxLines = 200;
    spec.footerHint = "Esc 关闭";
    spec.lines.push_back({"常用快捷键", ModalLineStyle::Heading});
    char buffer[512]{};
    std::size_t added = 0;
    for (const auto& [shortcut, command] : rows) {
        if (shortcut.empty()) continue;
        std::snprintf(buffer, sizeof(buffer), "%-26s %s", shortcut.c_str(), command.c_str());
        spec.lines.push_back({buffer, ModalLineStyle::Mono});
        if (++added >= 36) {
            spec.lines.push_back({"…（其余快捷键省略）", ModalLineStyle::Muted});
            break;
        }
    }
    spec.lines.push_back({"Ctrl+滚轮 缩放编辑器，F11 专注模式，Ctrl+B 文件树，Ctrl+J 输出面板。",
                          ModalLineStyle::Muted});
    spec.buttons = {{0, "关闭", false, true, false}};
    ModalCard::show(owner, spec);
}

bool ShowQuickFixPreviewCard(HWND owner, std::string_view fixTitle,
                             const std::vector<QuickFixDiffLine>& lines) {
    ModalCardSpec spec = BaseSpec("差异预览 — 确认应用此修复？");
    spec.width = 640.0f;
    spec.maxLines = 120;
    // Deliberate safety focus: Enter and the initial focus stay on 取消 so a
    // stray key press can never rewrite source code (SB-UI-S03 / USV-10).
    spec.footerHint = "Tab 切换焦点    默认焦点在“取消”    Esc 取消";
    spec.lines.push_back({"修复: " + std::string(fixTitle), ModalLineStyle::Heading});
    spec.lines.push_back({"以下修改将作为一个可撤销步骤应用：", ModalLineStyle::Muted});
    if (lines.empty()) {
        spec.lines.push_back({"(无可预览的修改)", ModalLineStyle::Muted});
    }
    for (const auto& line : lines) {
        spec.lines.push_back({line.text, line.removal ? ModalLineStyle::Removal
                                                      : (line.addition ? ModalLineStyle::Addition
                                                                       : ModalLineStyle::Mono)});
    }
    spec.buttons = {{1, "应用修复", true, false, false}, {0, "取消", false, true, true}};
    return ModalCard::show(owner, spec) == 1;
}

}  // namespace npide::ui
