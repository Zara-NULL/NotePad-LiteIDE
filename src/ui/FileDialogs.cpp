// SPDX-License-Identifier: MIT
// Common controls based file/folder dialogs + a runtime go-to-line dialog.
#include "ui/FileDialogs.hpp"

#include <commdlg.h>
#include <shlobj.h>

#include <algorithm>
#include <cstring>
#include <string>
#include <vector>

#include "core/Encoding.hpp"
#include "core/StringUtil.hpp"

#pragma comment(lib, "comdlg32.lib")
#pragma comment(lib, "ole32.lib")

namespace npide::ui {
namespace {

constexpr int kIdEdit = 1001;

struct GoToLineState {
    int result = 0;
};

INT_PTR CALLBACK GoToLineProc(HWND dialog, UINT message, WPARAM wParam, LPARAM lParam) {
    auto* state = reinterpret_cast<GoToLineState*>(::GetWindowLongPtrW(dialog, GWLP_USERDATA));
    switch (message) {
        case WM_INITDIALOG: {
            state = reinterpret_cast<GoToLineState*>(lParam);
            ::SetWindowLongPtrW(dialog, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(state));
            if (state != nullptr) {
                ::SetDlgItemInt(dialog, kIdEdit, static_cast<UINT>(std::max(1, state->result)),
                                FALSE);
                ::SendDlgItemMessageW(dialog, kIdEdit, EM_SETSEL, 0, -1);
                ::SetFocus(::GetDlgItem(dialog, kIdEdit));
            }
            return FALSE;
        }
        case WM_COMMAND: {
            const int id = LOWORD(wParam);
            if (id == IDOK) {
                BOOL translated = FALSE;
                const UINT value = ::GetDlgItemInt(dialog, kIdEdit, &translated, FALSE);
                if (state != nullptr) state->result = translated ? static_cast<int>(value) : 0;
                if (state != nullptr && state->result <= 0) {
                    ::MessageBoxW(dialog, L"请输入有效的行号（大于 0）。", L"转到行",
                                  MB_ICONWARNING);
                    return TRUE;
                }
                ::EndDialog(dialog, IDOK);
                return TRUE;
            }
            if (id == IDCANCEL) {
                if (state != nullptr) state->result = 0;
                ::EndDialog(dialog, IDCANCEL);
                return TRUE;
            }
            return FALSE;
        }
        default:
            return FALSE;
    }
}

// Builds a minimal DLGTEMPLATE in memory: one static label, one edit, two buttons.
std::vector<unsigned char> BuildGoToLineTemplate() {
    std::vector<unsigned char> buffer;
    const auto align = [&buffer]() {
        while ((buffer.size() % 4) != 0) buffer.push_back(0);
    };
    const auto appendWord = [&buffer](std::uint16_t value) {
        buffer.push_back(static_cast<unsigned char>(value & 0xFF));
        buffer.push_back(static_cast<unsigned char>((value >> 8) & 0xFF));
    };
    const auto appendDword = [&buffer](std::uint32_t value) {
        for (int i = 0; i < 4; ++i) {
            buffer.push_back(static_cast<unsigned char>((value >> (i * 8)) & 0xFF));
        }
    };
    const auto appendWideZ = [&buffer](const wchar_t* text) {
        const std::size_t length = std::wcslen(text);
        for (std::size_t i = 0; i <= length; ++i) {
            const std::uint16_t unit = static_cast<std::uint16_t>(text[i]);
            buffer.push_back(static_cast<unsigned char>(unit & 0xFF));
            buffer.push_back(static_cast<unsigned char>((unit >> 8) & 0xFF));
        }
    };
    const auto appendItem = [&](DWORD style, DWORD exStyle, short x, short y, short cx, short cy,
                                std::uint16_t id, const wchar_t* windowClass,
                                const wchar_t* title) {
        align();
        appendDword(style);
        appendDword(exStyle);
        appendWord(static_cast<std::uint16_t>(x));
        appendWord(static_cast<std::uint16_t>(y));
        appendWord(static_cast<std::uint16_t>(cx));
        appendWord(static_cast<std::uint16_t>(cy));
        appendWord(id);
        appendWord(0xFFFF);  // ordinal class
        appendWord(static_cast<std::uint16_t>(reinterpret_cast<std::uintptr_t>(windowClass)));
        appendWideZ(title);
        appendWord(0);  // no creation data
    };

    // DLGTEMPLATE header.
    appendDword(DS_MODALFRAME | WS_POPUP | WS_CAPTION | WS_SYSMENU);
    appendDword(WS_EX_DLGMODALFRAME);
    appendWord(4);   // item count
    appendWord(0);   // x
    appendWord(0);   // y
    appendWord(220); // cx
    appendWord(90);  // cy
    appendWord(0);   // no menu
    appendWord(0);   // default class
    appendWideZ(L"转到行");

    appendItem(SS_LEFT, 0, 10, 8, 200, 12, static_cast<std::uint16_t>(-1), L"\x0082",
               L"输入行号（1 起）：");
    appendItem(WS_BORDER | WS_TABSTOP | ES_NUMBER, 0, 10, 24, 200, 14,
               static_cast<std::uint16_t>(kIdEdit), L"\x0081", L"");
    appendItem(BS_DEFPUSHBUTTON | WS_TABSTOP, 0, 60, 52, 60, 20,
               static_cast<std::uint16_t>(IDOK), L"\x0080", L"确定");
    appendItem(BS_PUSHBUTTON | WS_TABSTOP, 0, 128, 52, 60, 20,
               static_cast<std::uint16_t>(IDCANCEL), L"\x0080", L"取消");
    return buffer;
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
    BROWSEINFOW browse{};
    browse.hwndOwner = owner;
    browse.lpszTitle = L"打开文件夹作为工作区";
    browse.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE;
    PIDLIST_ABSOLUTE item = ::SHBrowseForFolderW(&browse);
    if (item == nullptr) return false;
    wchar_t buffer[MAX_PATH * 2]{};
    const bool ok = ::SHGetPathFromIDListW(item, buffer) != FALSE;
    ::CoTaskMemFree(item);
    if (!ok) return false;
    *outPath = std::filesystem::path(std::wstring(buffer));
    return true;
}

std::optional<int> PromptLineNumber(HWND owner, int currentLine) {
    static bool dialogClassReady = false;
    (void)dialogClassReady;
    std::vector<unsigned char> dialogTemplate = BuildGoToLineTemplate();
    GoToLineState state;
    state.result = std::max(1, currentLine);
    const INT_PTR result = ::DialogBoxIndirectParamW(
        ::GetModuleHandleW(nullptr),
        reinterpret_cast<const DLGTEMPLATE*>(dialogTemplate.data()), owner, &GoToLineProc,
        reinterpret_cast<LPARAM>(&state));
    if (result == IDOK && state.result > 0) return state.result;
    return std::nullopt;
}

}  // namespace npide::ui
