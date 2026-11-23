// SPDX-License-Identifier: MIT
// Small modal file dialogs and numeric prompt helpers shared by the UI layer.
#pragma once

#include <windows.h>

#include <filesystem>
#include <optional>

namespace npide::ui {

bool ShowOpenFileDialog(HWND owner, std::filesystem::path* outPath);
bool ShowSaveFileDialog(HWND owner, const std::filesystem::path& initialPath,
                        std::filesystem::path* outPath);
bool ShowFolderPicker(HWND owner, std::filesystem::path* outPath);
// Modal "go to line" prompt; returns the 1-based line number when confirmed.
std::optional<int> PromptLineNumber(HWND owner, int currentLine);

}  // namespace npide::ui
