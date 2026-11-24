// SPDX-License-Identifier: MIT
// Small modal file dialogs and numeric prompt helpers shared by the UI layer.
// v1.1.0 (GUI-DLG-05): the folder picker uses IFileOpenDialog with
// FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_NOCHANGEDIR (process CWD never
// moves), and the go-to-line / about / shortcuts / Quick Fix preview cards are
// rendered by the self-drawn ModalCard instead of MessageBox / DLGTEMPLATE.
#pragma once

#include <windows.h>

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "core/Types.hpp"

namespace npide::ui {

bool ShowOpenFileDialog(HWND owner, std::filesystem::path* outPath);
bool ShowSaveFileDialog(HWND owner, const std::filesystem::path& initialPath,
                        std::filesystem::path* outPath);
// IFileOpenDialog folder picker; flags force filesystem items and keep the
// process working directory unchanged (SEC-NPIDE-UI-001 / SB-UI-S04).
bool ShowFolderPicker(HWND owner, std::filesystem::path* outPath);

// Modal "go to line" prompt; returns the 1-based line number when confirmed.
std::optional<int> PromptLineNumber(HWND owner, int currentLine);
// v1.1.0: accepts "行" or "行:列", shows the total line count and returns both
// components. `totalLines` <= 0 hides the counter.
std::optional<Position> PromptLinePosition(HWND owner, int currentLine, int totalLines);

// ---- self-drawn information cards (replace MessageBox call sites) ---------
struct QuickFixDiffLine {
    std::string text;
    bool removal = false;   // red "before" line
    bool addition = false;  // green "after" line
};

// About card with the product name, version and MIT licence notice.
void ShowAboutCard(HWND owner, std::string_view version);
// v1.3.0 (BR-59 / UX-R8-03): the static "keyboard shortcut" text card is gone;
// the Help menu opens the interactive ShortcutMapDialog (src/ui/ShortcutMapDialog)
// instead, so this module only keeps the about + Quick Fix preview cards.
// Red/green Quick Fix difference preview. Returns true only when the user
// explicitly confirms with the apply button; Enter / default focus stays on
// cancel so a stray key press can never rewrite source code.
bool ShowQuickFixPreviewCard(HWND owner, std::string_view fixTitle,
                             const std::vector<QuickFixDiffLine>& lines);

}  // namespace npide::ui
