// SPDX-License-Identifier: MIT
// Command bindings, menus, build orchestration, breadcrumb/find/completion glue,
// status bar and dialog helpers for the main window.
#include "ui/MainWindow.hpp"

#include "ui/SettingsTab.hpp"
#include "ui/ShortcutMapDialog.hpp"

#include <commctrl.h>
#include <commdlg.h>
#include <windowsx.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <map>
#include <string>
#include <cctype>
#include <vector>

#include "ui/FileDialogs.hpp"

#include "core/Encoding.hpp"
#include "core/Log.hpp"
#include "core/LanguageId.hpp"
#include "core/PathUtil.hpp"
#include "core/SessionManager.hpp"
#include "core/StringUtil.hpp"
#include "core/ThreadPool.hpp"
#include "editor/SearchEngine.hpp"
#include "toolchain/BuildManager.hpp"
#include "toolchain/CompilerFlagPolicy.hpp"
#include "editor/TextDocument.hpp"
#include "editor/TextEditOperations.hpp"
#include "editor/ViewModel.hpp"
#include "intelligence/AutoFixEngine.hpp"
#include "intelligence/CompletionEngine.hpp"
#include "intelligence/ContextDependencyResolver.hpp"
#include "intelligence/DiagnosticBus.hpp"
#include "intelligence/DocumentAnalyzer.hpp"
#include "intelligence/LanguageRegistry.hpp"
#include "intelligence/LspManager.hpp"
#include "intelligence/ProjectRootSniffer.hpp"
#include "intelligence/WorkspaceSymbolIndex.hpp"
#include "platform/Dpi.hpp"
#include "platform/ProcessRunner.hpp"
#include "security/PathSanitizer.hpp"
#include "security/Limits.hpp"
#include "security/WorkspaceTrust.hpp"
#include "toolchain/BuildManager.hpp"
#include "toolchain/ToolchainCache.hpp"
#include "toolchain/ToolchainProber.hpp"
#include "ui/QuickJumpPopup.hpp"

namespace npide::ui {
namespace {

constexpr UINT kMessageBuildEvents = WM_APP + 2;
constexpr UINT_PTR kTimerBreadcrumb = 4;

std::string BracketWrap(const std::string& text) { return "[" + text + "]"; }

std::vector<std::string> splitFlags(const std::string& text) {
    // v1.4.0 (RAC-67): delegate to the quote-aware splitter so paths such as
    // -I"C:\Program Files\SDK\include" stay one argument.
    return npide::CompilerFlagPolicy::splitFlags(text);
}

[[maybe_unused]] std::vector<std::string> splitFlagsLegacy(const std::string& text) {
    std::vector<std::string> flags;
    std::string current;
    for (const char ch : text) {
        if (std::isspace(static_cast<unsigned char>(ch)) != 0) {
            if (!current.empty()) {
                flags.push_back(current);
                current.clear();
            }
        } else {
            current.push_back(ch);
        }
    }
    if (!current.empty()) flags.push_back(current);
    return flags;
}

std::wstring ToWide(std::string_view text) { return Utf8ToWide(text); }

std::filesystem::path PathFromUtf8(const std::string& text) {
    return std::filesystem::path(Utf8ToWide(text));
}

// v1.4.1 (PRESET-R10-03 / BR-84): run a built artifact with the ACTIVE preset's
// runArguments / runEnvVars / runWorkingDir / subsystem through
// BuildManager::runExecutableWithOptions(). This is the exact same passthrough
// BuildManager::runBuiltArtifact() uses for the automatic runAfterBuild path; a
// relative runWorkingDir is resolved against the executable directory.
bool RunExecutableWithActivePreset(BuildManager* manager, const AppSettings& settings,
                                   const std::filesystem::path& executable,
                                   BuildManager::RunExitListener onExit, std::string* error) {
    if (manager == nullptr) {
        if (error != nullptr) *error = "构建服务未初始化";
        return false;
    }
    std::vector<std::string> arguments;
    std::vector<std::string> environment;
    std::filesystem::path workingDirectory;
    std::string subsystem = "Console";
    if (const BuildPreset* preset = settings.activePreset(); preset != nullptr) {
        arguments = preset->runArguments;
        environment = preset->runEnvVars;
        subsystem = preset->subsystem;
        if (!preset->runWorkingDir.empty()) {
            std::filesystem::path configured = PathFromUtf8(preset->runWorkingDir);
            if (configured.is_relative() && executable.has_parent_path()) {
                configured = executable.parent_path() / configured;
            }
            workingDirectory = configured;
        }
    }
    return manager->runExecutableWithOptions(executable, arguments, environment,
                                             workingDirectory, subsystem, std::move(onExit),
                                             error);
}

// ---- v1.2.0 xref helpers (T2.1 / T2.2 / T2.3) ----------------------------

std::string ShortPathLabel(const std::string& file) {
    const std::filesystem::path path(Utf8ToWide(file));
    const std::string name = npide::path::PathToUtf8(path.filename());
    return name.empty() ? file : name;
}

std::string LineFromText(const std::string& text, int line) {
    if (line < 0) return {};
    int current = 0;
    std::size_t start = 0;
    for (std::size_t i = 0; i <= text.size(); ++i) {
        if (i == text.size() || text[i] == '\n') {
            if (current == line) {
                std::string value = text.substr(start, i - start);
                if (!value.empty() && value.back() == '\r') value.pop_back();
                return value;
            }
            ++current;
            start = i + 1;
        }
    }
    return {};
}

std::vector<std::string> TextLines(const std::string& text) {
    std::vector<std::string> lines;
    std::size_t start = 0;
    for (std::size_t i = 0; i <= text.size(); ++i) {
        if (i == text.size() || text[i] == '\n') {
            std::string value = text.substr(start, i - start);
            if (!value.empty() && value.back() == '\r') value.pop_back();
            lines.push_back(std::move(value));
            start = i + 1;
        }
    }
    return lines;
}

// Bounded file reader for hover prototypes / Alt+F12 peek (2 MB cap).
bool ReadPreviewLines(const std::filesystem::path& file, int line, int before, int after,
                      std::vector<std::string>* out, int* highlightIndex) {
    if (out == nullptr) return false;
    out->clear();
    std::error_code ec;
    const std::uintmax_t size = std::filesystem::file_size(file, ec);
    if (ec || size > 2u * 1024u * 1024u) return false;
    std::ifstream input(file, std::ios::in | std::ios::binary);
    if (!input.is_open()) return false;
    std::vector<std::string> lines;
    std::string current;
    while (std::getline(input, current)) {
        if (!current.empty() && current.back() == '\r') current.pop_back();
        lines.push_back(current);
    }
    if (lines.empty()) return false;
    const int index = std::clamp(line, 0, static_cast<int>(lines.size()) - 1);
    const int first = std::max(0, index - before);
    const int last = std::min(static_cast<int>(lines.size()) - 1, index + after);
    for (int i = first; i <= last; ++i) out->push_back(lines[static_cast<std::size_t>(i)]);
    if (highlightIndex != nullptr) *highlightIndex = index - first;
    return true;
}

// Extracts "name(params)" from one declaration line (bounded, single line).
std::string ExtractSignatureFromLine(const std::string& line) {
    const std::size_t open = line.find('(');
    if (open == std::string::npos) return {};
    std::size_t depth = 0;
    for (std::size_t i = open; i < line.size() && i < open + 400; ++i) {
        if (line[i] == '(') {
            ++depth;
        } else if (line[i] == ')') {
            if (--depth == 0) return line.substr(0, i + 1);
        }
    }
    return line.substr(0, std::min<std::size_t>(line.size(), open + 160));
}

std::vector<std::string> SplitParameters(const std::string& signature) {
    std::vector<std::string> parameters;
    const std::size_t open = signature.find('(');
    const std::size_t close = signature.rfind(')');
    if (open == std::string::npos || close == std::string::npos || close <= open + 1) {
        return parameters;
    }
    const std::string inner = signature.substr(open + 1, close - open - 1);
    std::size_t start = 0;
    int depth = 0;
    for (std::size_t i = 0; i <= inner.size(); ++i) {
        const bool end = i == inner.size();
        if (!end) {
            if (inner[i] == '(' || inner[i] == '[') {
                ++depth;
            } else if (inner[i] == ')' || inner[i] == ']') {
                --depth;
            }
        }
        if (end || (inner[i] == ',' && depth == 0)) {
            std::string parameter = inner.substr(start, i - start);
            const std::size_t firstNonSpace = parameter.find_first_not_of(" \t");
            if (firstNonSpace != std::string::npos) parameter = parameter.substr(firstNonSpace);
            if (!parameter.empty()) parameters.push_back(std::move(parameter));
            start = i + 1;
        }
    }
    return parameters;
}

StyleId StyleForLspTokenType(const std::string& type) {
    if (type == "namespace") return StyleId::Namespace;
    if (type == "type" || type == "class" || type == "enum" || type == "interface" ||
        type == "struct" || type == "typeParameter") {
        return StyleId::Type;
    }
    if (type == "parameter") return StyleId::Parameter;
    if (type == "variable") return StyleId::Variable;
    if (type == "property" || type == "enumMember" || type == "event") return StyleId::Property;
    if (type == "function" || type == "method") return StyleId::Function;
    if (type == "macro") return StyleId::Macro;
    if (type == "keyword" || type == "modifier") return StyleId::Keyword;
    if (type == "comment") return StyleId::Comment;
    if (type == "string" || type == "regexp") return StyleId::String;
    if (type == "number") return StyleId::Number;
    if (type == "operator") return StyleId::Operator;
    if (type == "decorator") return StyleId::Attribute;
    return StyleId::Plain;
}

// Flattens LSP markdown hover text into card-friendly plain text.
void SplitHoverMarkdown(const std::string& markdown, std::string* title, std::string* detail) {
    std::string flattened;
    flattened.reserve(markdown.size());
    bool inFence = false;
    for (std::size_t i = 0; i < markdown.size();) {
        if (markdown.compare(i, 3, "```") == 0) {
            inFence = !inFence;
            i += 3;
            continue;
        }
        if (markdown[i] == '\n') {
            flattened.push_back(inFence ? ' ' : '\n');
            ++i;
            continue;
        }
        if (markdown[i] != '`' && markdown[i] != '#') flattened.push_back(markdown[i]);
        ++i;
    }
    std::vector<std::string> lines;
    std::size_t start = 0;
    for (std::size_t i = 0; i <= flattened.size(); ++i) {
        if (i == flattened.size() || flattened[i] == '\n') {
            std::string value = flattened.substr(start, i - start);
            const std::size_t firstNonSpace = value.find_first_not_of(" \t");
            if (firstNonSpace != std::string::npos) {
                value = value.substr(firstNonSpace);
                while (!value.empty() && value.back() == ' ') value.pop_back();
                if (!value.empty()) lines.push_back(std::move(value));
            }
            start = i + 1;
        }
    }
    if (title != nullptr && !lines.empty()) *title = lines.front();
    if (detail != nullptr) {
        detail->clear();
        for (std::size_t i = 1; i < lines.size(); ++i) {
            if (!detail->empty()) detail->push_back(' ');
            *detail += lines[i];
            if (detail->size() > 240) break;
        }
    }
}

std::vector<QuickFixDiffLine> BuildQuickFixDiffLines(const std::string& snapshot,
                                                     const QuickFix& fix) {
    constexpr char kNewline = 10;
    constexpr char kCarriageReturn = 13;
    constexpr char kTab = 9;
    std::vector<QuickFixDiffLine> lines;
    lines.push_back(QuickFixDiffLine{"以下修改将作为一个可撤销步骤应用：", false, false});
    lines.push_back(QuickFixDiffLine{"", false, false});
    const auto cleanLine = [](std::string_view text) {
        std::string cleaned;
        for (const char ch : text) {
            if (ch == kCarriageReturn || ch == kNewline || ch == kTab) {
                cleaned.push_back(' ');
            } else {
                cleaned.push_back(ch);
            }
            if (cleaned.size() >= 64) break;
        }
        return cleaned;
    };
    std::size_t editCount = 0;
    for (const auto& edit : fix.edits) {
        if (editCount >= 6) {
            lines.push_back(QuickFixDiffLine{"…（其余修改已省略）", false, false});
            break;
        }
        std::size_t lineNumber = 1;
        const std::size_t offset = std::min(edit.offset, snapshot.size());
        for (std::size_t i = 0; i < offset; ++i) {
            if (snapshot[i] == kNewline) ++lineNumber;
        }
        const std::size_t length = std::min(edit.length, snapshot.size() - offset);
        const std::string oldText = cleanLine(std::string_view(snapshot).substr(offset, length));
        const std::string newText = cleanLine(edit.text);
        lines.push_back(QuickFixDiffLine{"第 " + std::to_string(lineNumber) + " 行:", false, false});
        if (!oldText.empty()) {
            lines.push_back(QuickFixDiffLine{"- " + oldText, true, false});
        } else {
            lines.push_back(QuickFixDiffLine{"(插入新内容)", false, false});
        }
        if (!newText.empty()) {
            lines.push_back(QuickFixDiffLine{"+ " + newText, false, true});
        } else {
            lines.push_back(QuickFixDiffLine{"(删除原内容)", false, false});
        }
        ++editCount;
    }
    lines.push_back(QuickFixDiffLine{"", false, false});
    lines.push_back(QuickFixDiffLine{"确认后可用一次 Ctrl+Z 完整撤销。", false, false});
    return lines;
}

}  // namespace

// ---------------------------------------------------------------- commands

void MainWindow::bindCommands() {
    CommandController& c = commands_;
    c.bind(Command::NewFile, [this]() { newDocument(); });
    c.bind(Command::NewWindow, [this]() {
        // R1.6 / UI-DEF-06: long-path safe executable resolution and canonical
        // argument escaping live in launchDetachedInstance (platform helper
        // based until ProcessRunner::launchDetached is available).
        std::string launchError;
        if (!launchDetachedInstance({"--new-window"}, &launchError)) {
            setTransientMessage("新建窗口失败: " + launchError);
        }
    });
    c.bind(Command::OpenFile, [this]() {
        std::filesystem::path path;
        if (ShowOpenFileDialog(hwnd_, &path)) {
            openFile(path, std::nullopt, FileOpenSource::FileDialog);
        }
    });
    c.bind(Command::OpenFolder, [this]() {
        std::filesystem::path path;
        if (ShowFolderPicker(hwnd_, &path)) openFolder(path);
    });
    c.bind(Command::CloseFolder, [this]() {
        workspaceRoot_.clear();
        // v1.4.4 (LIVE-R13-08 / SR-35): the live-agent listener and
        // run/live-agent.json manifest were bound to the folder that is now
        // closed. Stop it immediately so no background client can keep operating
        // on a stale workspace root (v1.4.3 left the bridge running).
        stopLiveAgentBridge();
        projectScanned_ = false;
        sidebarVisible_ = false;
        fileTree_.clear();
        fileTreeLoaded_ = false;
        // v1.4.1 (LSP-R10-02 / RAC-81): the LSP trust policy caches the workspace
        // roots; clearing them here keeps an untrusted restart from re-using the
        // previous folder's policy.
        if (services_ != nullptr && services_->lsp != nullptr) {
            services_->lsp->setWorkspaceRoots({});
        }
        updateTrustBanner();
        updateStatusBar();
        relayoutAndPaint();
    });
    c.bind(Command::Save, [this]() { saveActive(); });
    c.bind(Command::SaveAs, [this]() { saveActiveAs(); });
    c.bind(Command::SaveAll, [this]() {
        int saved = 0;
        int skippedReadOnly = 0;
        int skippedUntitled = 0;
        const int focus = activeTab_;
        for (int i = 0; i < static_cast<int>(tabs_.size()); ++i) {
            TabState& tab = tabs_[static_cast<std::size_t>(i)];
            if (!tab.document) continue;
            if (tab.document->readOnly()) {
                ++skippedReadOnly;
                continue;
            }
            if (tab.document->isUntitled()) {
                ++skippedUntitled;
                continue;
            }
            if (saveTab(i)) ++saved;
        }
        activeTab_ = focus;  // never move focus as a side effect of Save All
        std::string summary = "已保存 " + std::to_string(saved) + " 个文件";
        if (skippedReadOnly > 0) {
            summary += "，已跳过 " + std::to_string(skippedReadOnly) + " 个只读文件";
        }
        if (skippedUntitled > 0) {
            summary += "，" + std::to_string(skippedUntitled) + " 个未命名文件需先另存为";
        }
        setTransientMessage(summary);
        updateEditorForActiveTab();
        relayoutAndPaint();
    });
    c.bind(Command::CloseTab, [this]() { closeActiveTab(); });
    c.bind(Command::CloseWindow, [this]() { ::PostMessageW(hwnd_, WM_CLOSE, 0, 0); });
    c.bind(Command::ExitApp, [this]() { ::PostMessageW(hwnd_, WM_CLOSE, 0, 0); });
    c.bind(Command::ReloadFile, [this]() {
        TabState* tab = activeTab();
        if (tab == nullptr || !tab->document || tab->document->isUntitled()) return;
        std::string error;
        if (tab->document->reload(&error)) {
            if (tab->analyzer) tab->analyzer->notifyFullReload();
            editor_.setDocument(tab->document, tab->analyzer.get());
            setTransientMessage("已重新加载");
        } else {
            setTransientMessage("重新加载失败: " + error);
        }
        relayoutAndPaint();
    });
    c.bind(Command::KeepLocalFile, [this]() {
        TabState* tab = activeTab();
        if (tab != nullptr && tab->document) {
            tab->document->refreshDiskFingerprint();
            tab->externalChange = false;
            tab->externalDeleted = false;
            updateTrustBanner();
            relayoutAndPaint();
        }
    });
    c.bind(Command::Undo, [this]() {
        editor_.undo();
        invalidateEditor();
    });
    c.bind(Command::Redo, [this]() {
        editor_.redo();
        invalidateEditor();
    });
    c.bind(Command::Cut, [this]() {
        editor_.cutSelection();
        invalidateEditor();
    });
    c.bind(Command::Copy, [this]() { editor_.copySelection(); });
    c.bind(Command::Paste, [this]() {
        editor_.pasteClipboard();
        invalidateEditor();
    });
    c.bind(Command::SelectAll, [this]() {
        editor_.selectAll();
        invalidateEditor();
    });
    c.bind(Command::DuplicateLine, [this]() {
        editor_.duplicateLine();
        invalidateEditor();
    });
    c.bind(Command::DeleteLine, [this]() {
        editor_.deleteLine();
        invalidateEditor();
    });
    c.bind(Command::MoveLineUp, [this]() {
        editor_.moveLine(true);
        invalidateEditor();
    });
    c.bind(Command::MoveLineDown, [this]() {
        editor_.moveLine(false);
        invalidateEditor();
    });
    c.bind(Command::ToggleComment, [this]() {
        editor_.toggleComment();
        invalidateEditor();
    });
    c.bind(Command::IndentMore, [this]() {
        editor_.indentSelection(false);
        invalidateEditor();
    });
    c.bind(Command::IndentLess, [this]() {
        editor_.indentSelection(true);
        invalidateEditor();
    });
    c.bind(Command::TrimTrailingWhitespace, [this]() {
        editor_.trimTrailingWhitespace();
        invalidateEditor();
    });
    c.bind(Command::Find, [this]() { showFindBar(false); });
    c.bind(Command::Replace, [this]() { showFindBar(true); });
    c.bind(Command::FindNext, [this]() { performFind(true, false); });
    c.bind(Command::FindPrevious, [this]() { performFind(false, false); });
    c.bind(Command::GoToLine, [this]() { showGoToLinePrompt(); });
    c.bind(Command::QuickOpenFile, [this]() { showQuickOpenPopup(); });
    c.bind(Command::WorkspaceSearch, [this]() {
        if (findBar_.pattern().empty()) {
            showFindBar(false);
            setTransientMessage("输入关键词后再次按 Ctrl+Shift+F 开始全局搜索");
            return;
        }
        if (services_->workspaceSearcher == nullptr) {
            setTransientMessage("工作区搜索服务不可用");
            return;
        }
        const std::filesystem::path root =
            !workspaceRoot_.empty() ? workspaceRoot_
                                    : (activeTab() != nullptr && activeTab()->document &&
                                               !activeTab()->document->isUntitled()
                                           ? activeTab()->document->path().parent_path()
                                           : std::filesystem::path());
        if (root.empty()) return;
        buildPanel_.clearSearchResults();
        buildPanel_.setSearching(true);
        buildPanel_.setVisible(true);
        buildPanel_.setTab(BuildPanel::Tab::Search);
        buildPanelVisible_ = true;
        workspaceSearching_ = true;
        const std::string pattern = findBar_.pattern();
        buildPanel_.setSearchQuery(pattern, findBar_.options().caseSensitive);
        const SearchOptions& options = findBar_.options();
        services_->workspaceSearcher->start(
            root, pattern, options,
            [this](const WorkspaceSearchResult& result) {
                queueUiTask([this, result]() {
                    std::vector<SearchResultRow> rows;
                    SearchResultRow header;
                    header.file = result.filePath;
                    header.fileHeader = true;
                    rows.push_back(header);
                    for (const auto& match : result.matches) {
                        SearchResultRow row;
                        row.file = result.filePath;
                        row.line = static_cast<int>(match.position.line) + 1;
                        row.column = static_cast<int>(match.position.column) + 1;
                        row.preview = str::ToSingleLine(match.lineText);
                        rows.push_back(std::move(row));
                    }
                    std::vector<SearchResultRow> merged = buildPanel_.searchResults();
                    merged.insert(merged.end(), rows.begin(), rows.end());
                    buildPanel_.setSearchResults(std::move(merged));
                    updateStatusBar();
                    invalidateAll();
                });
            },
            [this](bool cancelled, std::size_t fileCount) {
                queueUiTask([this, cancelled, fileCount]() {
                    workspaceSearching_ = false;
                    buildPanel_.setSearching(false);
                    setTransientMessage((cancelled ? "搜索已取消" : "搜索完成") + std::string("，") +
                                        std::to_string(fileCount) + " 个文件");
                    invalidateAll();
                });
            });
        setTransientMessage("正在搜索工作区…");
        relayoutAndPaint();
    });
    c.bind(Command::NextTab, [this]() {
        if (tabs_.empty()) return;
        activateTab((activeTab_ + 1) % static_cast<int>(tabs_.size()));
    });
    c.bind(Command::PreviousTab, [this]() {
        if (tabs_.empty()) return;
        activateTab((activeTab_ - 1 + static_cast<int>(tabs_.size())) %
                    static_cast<int>(tabs_.size()));
    });
    c.bind(Command::GoToDefinition, [this]() { goToDefinition(); });
    c.bind(Command::FindReferences, [this]() { findReferences(); });
    c.bind(Command::Outline, [this]() { showOutlinePopup(); });
    c.bind(Command::WorkspaceSymbol, [this]() { showWorkspaceSymbolPopup(); });
    c.bind(Command::QuickFix, [this]() { showQuickFixMenu(true); });
    c.bind(Command::ToggleWordWrap, [this]() {
        services_->settings.editor.wordWrap = !services_->settings.editor.wordWrap;
        editor_.setSettings(services_->settings.editor);
        saveSettings();
        relayoutAndPaint();
    });
    c.bind(Command::ToggleWhitespace, [this]() {
        services_->settings.editor.showWhitespace = !services_->settings.editor.showWhitespace;
        editor_.setSettings(services_->settings.editor);
        saveSettings();
        invalidateEditor();
    });
    c.bind(Command::ToggleIndentGuides, [this]() {
        services_->settings.editor.showIndentGuides =
            !services_->settings.editor.showIndentGuides;
        editor_.setSettings(services_->settings.editor);
        saveSettings();
        invalidateEditor();
    });
    c.bind(Command::ToggleBreadcrumb, [this]() { toggleBreadcrumb(); });
    c.bind(Command::ToggleSidebar, [this]() { toggleSidebar(); });
    c.bind(Command::TogglePanel, [this]() { toggleBuildPanel(); });
    c.bind(Command::ToggleFocusMode, [this]() { toggleFocusMode(); });
    c.bind(Command::ZoomIn, [this]() { zoomBy(1); });
    c.bind(Command::ZoomOut, [this]() { zoomBy(-1); });
    c.bind(Command::ZoomReset, [this]() {
        services_->settings.editor.fontSize = 12.0f;
        fonts_.updateSettings(services_->settings.editor);
        editor_.setSettings(services_->settings.editor);
        saveSettings();
        relayoutAndPaint();
    });
    c.bind(Command::CycleTheme, [this]() { cycleTheme(); });
    c.bind(Command::ToggleThemeMode, [this]() {
        setThemeMode(services_->settings.theme == ThemeMode::Dark ? ThemeMode::Light
                                                                  : ThemeMode::Dark);
    });
    c.bind(Command::Build, [this]() { startBuild(false); });
    c.bind(Command::BuildAndRun, [this]() { startBuild(true); });
    c.bind(Command::RunLastBuild, [this]() {
        if (services_->buildManager == nullptr || lastBuiltExecutable_.empty()) {
            startBuild(true);
            return;
        }
        std::string error;
        // v1.4.1 (PRESET-R10-03 / BR-84): run through the active preset's run
        // options instead of the bare no-argument runExecutable().
        const bool started = RunExecutableWithActivePreset(
            services_->buildManager, services_->settings, lastBuiltExecutable_,
            [this](int exitCode, bool cancelled) {
                queueBuildEvent(BuildEvent{BuildEvent::Kind::RunFinished, {}, false, exitCode,
                                           cancelled, false, {}, 0, 0, 0, {}, {}, {}, 0, {}});
            },
            &error);
        if (!started) setTransientMessage("运行失败: " + error);
    });
    c.bind(Command::StopBuild, [this]() { stopBuild(); });
    c.bind(Command::BuildDebugPreset, [this]() {
        // v1.4.0 (BR-74): prefer the structured preset; fall back to the legacy
        // mirror only when the user renamed/removed the built-in presets.
        if (!services_->settings.setActivePreset("debug")) {
            buildDebugPreset_ = true;
            customBuildFlags_ = defaultBuildFlags(true);
        }
        if (const BuildPreset* active = services_->settings.activePreset()) {
            if (active->id == "debug") buildDebugPreset_ = true;
            customBuildFlags_ = active->legacyFlagsText();
            // v1.4.1 (PRESET-R10-03 / BR-84): a preset with an explicit
            // toolchainId is authoritative for the following F5/Ctrl+F5 run.
            if (!active->toolchainId.empty()) {
                activeToolchainId_ = active->toolchainId;
                services_->settings.toolchainActiveId = activeToolchainId_;
                if (services_->buildManager != nullptr) {
                    services_->buildManager->setActiveToolchainId(activeToolchainId_);
                }
            }
        }
        if (settingsTab_) settingsTab_->setBuildDebugPreset(buildDebugPreset_);
        if (toolchainDialog_.visible()) {
            toolchainDialog_.setBuildPresets(services_->settings.presets,
                                             services_->settings.effectiveActivePresetId());
            toolchainDialog_.setCustomFlags(customBuildFlags_);
        }
        setTransientMessage("已切换 Debug 预设: " + customBuildFlags_);
        saveSettings();
    });
    c.bind(Command::BuildReleasePreset, [this]() {
        if (!services_->settings.setActivePreset("release")) {
            buildDebugPreset_ = false;
            customBuildFlags_ = defaultBuildFlags(false);
        }
        if (const BuildPreset* active = services_->settings.activePreset()) {
            if (active->id == "release") buildDebugPreset_ = false;
            customBuildFlags_ = active->legacyFlagsText();
            // v1.4.1 (PRESET-R10-03 / BR-84): honour the preset's toolchainId.
            if (!active->toolchainId.empty()) {
                activeToolchainId_ = active->toolchainId;
                services_->settings.toolchainActiveId = activeToolchainId_;
                if (services_->buildManager != nullptr) {
                    services_->buildManager->setActiveToolchainId(activeToolchainId_);
                }
            }
        }
        if (settingsTab_) settingsTab_->setBuildDebugPreset(buildDebugPreset_);
        if (toolchainDialog_.visible()) {
            toolchainDialog_.setBuildPresets(services_->settings.presets,
                                             services_->settings.effectiveActivePresetId());
            toolchainDialog_.setCustomFlags(customBuildFlags_);
        }
        setTransientMessage("已切换 Release 预设: " + customBuildFlags_);
        saveSettings();
    });
    // v1.4.0 (SR-22 / BR-75): ACP agent dock toggle (Ctrl+Shift+A by default).
    c.bind(Command::ToggleAgentPanel, [this]() { toggleAgentPanel(); });
    c.bind(Command::ToolchainPanel, [this]() { openToolchainDialog(); });
    c.bind(Command::RefreshToolchain, [this]() { refreshToolchain(true); });
    c.bind(Command::TrustWorkspace, [this]() { trustWorkspace(); });
    c.bind(Command::OpenSettings, [this]() { openSettingsTab(); });
    c.bind(Command::About, [this]() { showAbout(); });
    c.bind(Command::KeyboardShortcuts, [this]() { openShortcutMapDialog(); });
    for (int i = 0; i < 6; ++i) {
        c.bind(static_cast<Command>(static_cast<int>(Command::RecentFile1) + i),
               [this, i]() { openRecentFile(i); });
    }
    // Checked state for toggle commands.
    c.bindChecked(Command::ToggleWordWrap,
                  [this]() { return services_->settings.editor.wordWrap; });
    c.bindChecked(Command::ToggleWhitespace,
                  [this]() { return services_->settings.editor.showWhitespace; });
    c.bindChecked(Command::ToggleIndentGuides,
                  [this]() { return services_->settings.editor.showIndentGuides; });
    c.bindChecked(Command::ToggleBreadcrumb, [this]() { return breadcrumbVisible_; });
    c.bindChecked(Command::ToggleSidebar, [this]() { return sidebarVisible_; });
    c.bindChecked(Command::TogglePanel, [this]() { return buildPanelVisible_; });
    c.bindChecked(Command::ToggleFocusMode, [this]() { return focusMode_; });
    c.bindEnabled(Command::Save, [this]() {
        TabState* tab = activeTab();
        return tab != nullptr && tab->document != nullptr;
    });
    c.bindEnabled(Command::Undo, [this]() {
        TabState* tab = activeTab();
        return tab != nullptr && tab->document != nullptr && tab->document->canUndo();
    });
    c.bindEnabled(Command::Redo, [this]() {
        TabState* tab = activeTab();
        return tab != nullptr && tab->document != nullptr && tab->document->canRedo();
    });
    c.bindEnabled(Command::Build, [this]() { return activeTab() != nullptr && !building_; });
    c.bindEnabled(Command::BuildAndRun, [this]() { return activeTab() != nullptr && !building_; });
    c.bindEnabled(Command::TrustWorkspace, [this]() { return !workspaceTrusted(); });
}

void MainWindow::buildMenus() {
    const auto item = [this](Command command) {
        MenuItemDef def;
        def.command = command;
        std::wstring label = CommandController::DisplayName(command);
        const std::wstring shortcut = commands_.shortcutText(command);
        if (!shortcut.empty()) label += L"\t" + shortcut;
        def.label = std::move(label);
        return def;
    };
    const auto separator = []() {
        MenuItemDef def;
        def.separator = true;
        return def;
    };
    const auto custom = [](Command command, std::wstring label) {
        MenuItemDef def;
        def.command = command;
        def.label = std::move(label);
        return def;
    };
    std::vector<MenuDefinition> menus;
    {
        MenuDefinition file;
        file.title = L"文件";
        file.items = {item(Command::NewFile), item(Command::NewWindow), separator(),
                      item(Command::OpenFile), item(Command::OpenFolder),
                      item(Command::CloseFolder), separator(), item(Command::Save),
                      item(Command::SaveAs), item(Command::SaveAll), separator(),
                      item(Command::CloseTab), item(Command::CloseWindow), separator()};
        // Recent files: ConfigStore::recentFiles() filters numbers/null/objects
        // and de-duplicates, so a malformed config can never throw here (SR-10).
        if (services_->config != nullptr) {
            const std::vector<std::string> recent = services_->config->recentFiles();
            const int count = std::min<int>(6, static_cast<int>(recent.size()));
            for (int i = 0; i < count; ++i) {
                const std::string& path = recent[static_cast<std::size_t>(i)];
                std::filesystem::path fsPath(Utf8ToWide(path));
                std::wstring label = fsPath.filename().wstring();
                if (label.empty()) label = ToWide(path);
                file.items.push_back(
                    custom(static_cast<Command>(static_cast<int>(Command::RecentFile1) + i),
                           L"最近: " + label));
            }
            if (count > 0) file.items.push_back(separator());
        }
        file.items.push_back(item(Command::ExitApp));
        menus.push_back(std::move(file));
    }
    {
        MenuDefinition edit;
        edit.title = L"编辑";
        edit.items = {item(Command::Undo), item(Command::Redo), separator(), item(Command::Cut),
                      item(Command::Copy), item(Command::Paste), item(Command::SelectAll),
                      separator(), item(Command::DuplicateLine), item(Command::DeleteLine),
                      // v1.3.0 T1.3 (BR-59): shortcut text comes from
                      // commands_.shortcutText() so user keybinding overrides are
                      // reflected in the menu (was a hard-coded "Alt+Up/Down").
                      item(Command::MoveLineUp), item(Command::MoveLineDown),
                      item(Command::ToggleComment), item(Command::IndentMore),
                      item(Command::IndentLess), separator(),
                      item(Command::TrimTrailingWhitespace)};
        menus.push_back(std::move(edit));
    }
    {
        MenuDefinition search;
        search.title = L"搜索";
        search.items = {item(Command::Find), item(Command::Replace), separator(),
                        item(Command::FindNext), item(Command::FindPrevious), separator(),
                        item(Command::GoToLine), item(Command::QuickOpenFile),
                        item(Command::WorkspaceSearch)};
        menus.push_back(std::move(search));
    }
    {
        MenuDefinition view;
        view.title = L"视图";
        view.items = {item(Command::ToggleSidebar), item(Command::TogglePanel),
                      item(Command::ToggleAgentPanel),
                      item(Command::ToggleBreadcrumb), item(Command::ToggleFocusMode),
                      separator(), item(Command::ToggleWordWrap), item(Command::ToggleWhitespace),
                      item(Command::ToggleIndentGuides), separator(), item(Command::ZoomIn),
                      item(Command::ZoomOut), item(Command::ZoomReset), separator(),
                      item(Command::CycleTheme), item(Command::ToggleThemeMode)};
        menus.push_back(std::move(view));
    }
    {
        MenuDefinition navigate;
        navigate.title = L"导航";
        navigate.items = {item(Command::GoToDefinition), item(Command::FindReferences),
                          separator(), item(Command::Outline), item(Command::WorkspaceSymbol),
                          item(Command::QuickFix), item(Command::NextTab),
                          item(Command::PreviousTab)};
        menus.push_back(std::move(navigate));
    }
    {
        MenuDefinition build;
        build.title = L"构建";
        build.items = {item(Command::Build), item(Command::BuildAndRun),
                       item(Command::RunLastBuild), item(Command::StopBuild), separator(),
                       item(Command::BuildDebugPreset), item(Command::BuildReleasePreset)};
        menus.push_back(std::move(build));
    }
    {
        MenuDefinition tools;
        tools.title = L"工具";
        tools.items = {item(Command::ToolchainPanel), item(Command::RefreshToolchain), separator(),
                       item(Command::TrustWorkspace), item(Command::OpenSettings)};
        menus.push_back(std::move(tools));
    }
    {
        MenuDefinition help;
        help.title = L"帮助";
        help.items = {item(Command::KeyboardShortcuts), item(Command::About)};
        menus.push_back(std::move(help));
    }
    menuBar_.setMenus(std::move(menus));
    updateCommandStates();
}

void MainWindow::openMenuBarMenu(int index, ThemedPopupMenu::OpenTrigger trigger) {
    if (index < 0) return;
    menuBar_.openMenu(hwnd_, index, trigger);
    menuBar_.setHoveredIndex(-1);
    invalidateAll();
}

void MainWindow::executeCommand(Command command) { commands_.execute(command); }

void MainWindow::updateCommandStates() { /* dynamic getters are evaluated on demand */ }

void MainWindow::showCommandPalette() { setTransientMessage("命令面板暂未启用，请使用菜单"); }

// ---------------------------------------------------------------- panels

void MainWindow::toggleSidebar() {
    sidebarVisible_ = !sidebarVisible_;
    if (sidebarVisible_) ensureFileTreeLoaded();
    services_->settings.showFileTree = sidebarVisible_;
    saveSettings();
    relayoutAndPaint();
}

void MainWindow::toggleBuildPanel() {
    buildPanelVisible_ = !buildPanelVisible_;
    // Closing the panel restores the normal 110..60% height for the next open.
    if (!buildPanelVisible_) buildPanelMaximized_ = false;
    relayoutAndPaint();
}

void MainWindow::toggleFocusMode() {
    focusMode_ = !focusMode_;
    relayoutAndPaint();
}

void MainWindow::toggleBreadcrumb() {
    services_->settings.showBreadcrumb = !services_->settings.showBreadcrumb;
    saveSettings();
    relayoutAndPaint();
}

void MainWindow::setThemeMode(ThemeMode mode) {
    services_->settings.theme = mode;
    theme_.setMode(mode);
    if (services_->config != nullptr) {
        services_->config->setString("appearance.themeName", "");
    }
    applyTheme();
    saveSettings();
    relayoutAndPaint();
}

void MainWindow::applyThemeName(const std::string& name) {
    if (services_->config == nullptr) return;
    if (!theme_.setThemeByName(name)) {
        setTransientMessage("未知主题: " + name);
        return;
    }
    services_->config->setString("appearance.themeName", name);
    services_->settings.theme = theme_.effectiveDark() ? ThemeMode::Dark : ThemeMode::Light;
    applyTheme();
    saveSettings();
    relayoutAndPaint();
    setTransientMessage("主题: " + theme_.activeThemeName());
}

void MainWindow::cycleTheme() {
    // GUI-SYS-03: cycle the five built-in themes (system/light/dark plus the
    // three v2 palettes); named selections are persisted in appearance.themeName.
    const std::vector<std::string> themes = theme_.availableThemes();
    if (themes.empty()) return;
    const std::string current = theme_.activeThemeName();
    std::size_t next = 0;
    for (std::size_t i = 0; i < themes.size(); ++i) {
        if (themes[i] == current) {
            next = (i + 1) % themes.size();
            break;
        }
    }
    applyThemeName(themes[next]);
}

void MainWindow::zoomBy(int steps) {
    float& size = services_->settings.editor.fontSize;
    const float next = std::clamp(size + static_cast<float>(steps) * 1.0f, 8.0f, 28.0f);
    if (std::fabs(next - size) < 0.01f) return;
    size = next;
    fonts_.updateSettings(services_->settings.editor);
    editor_.setSettings(services_->settings.editor);
    saveSettings();
    setTransientMessage("字号 " + str::Format("%.0f", static_cast<double>(size)) + " pt");
    relayoutAndPaint();
}

void MainWindow::updateStatusBar() {
    StatusState state;
    TabState* tab = activeTab();
    if (tab != nullptr && tab->document) {
        const Position position = editor_.caret().position;
        state.line = position.line + 1;
        const std::string line = tab->document->lineText(position.line);
        const std::size_t column = std::min(position.column, line.size());
        state.column = Utf8CodePointCount(std::string_view(line).substr(0, column)) + 1;
        state.selectionChars = editor_.selectionCharacterCount();
        state.encoding = EncodingToName(tab->document->encoding());
        state.lineEnding = ToString(tab->document->lineEnding());
        state.language = DisplayName(tab->document->language());
        state.readOnly = tab->document->readOnly();
        state.degraded = tab->readOnlyLarge;
        if (services_->diagnostics && !tab->document->isUntitled()) {
            state.errorCount = services_->diagnostics->errorCount(
                npide::path::PathToUtf8(tab->document->path()));
            state.warningCount = services_->diagnostics->warningCount(
                npide::path::PathToUtf8(tab->document->path()));
        }
        state.indent = services_->settings.editor.insertSpaces
                           ? "空格: " + std::to_string(services_->settings.editor.tabSize)
                           : "制表符";
    }
    state.toolchainLabel = buildToolchainStatusText();
    // GUI status-bar safety dot: pass the active toolchain's trust tier through
    // (1 = L1 official/system, 2 = L2 user-approved, 3 = L3 manual high risk).
    if (const ToolchainInfo* toolchain = activeToolchainInfo(); toolchain != nullptr) {
        switch (toolchain->trust) {
            case TrustLevel::L1System: state.toolchainTrust = 1; break;
            case TrustLevel::L2User: state.toolchainTrust = 2; break;
            case TrustLevel::L3Untrusted: state.toolchainTrust = 3; break;
        }
    }
    state.building = building_;
    state.canRun = !lastBuiltExecutable_.empty();
    state.trusted = workspaceTrusted();
    if (services_->lsp != nullptr && !options_.safeMode) {
        const std::string lspStatus = services_->lsp->statusText();
        if (!lspStatus.empty()) state.lspLabel = lspStatus;
    }
    statusBar_.setState(std::move(state));
    // v1.4.4 (LIVE-R13-12 / SR-35): a full status refresh (save/close/selection)
    // must not clear the live-agent edit hint while its 8 s window is open -
    // re-assert it after the state swap.
    if (!TransientMessageMayOverride(agentStatusHintExpiresTick_, ::GetTickCount64())) {
        statusBar_.setTransientMessage(agentStatusHint_);
    }
}

const ToolchainInfo* MainWindow::activeToolchainInfo() {
    if (toolchainSnapshot_ == nullptr) return nullptr;
    const ToolchainInfo* selected = nullptr;
    if (!activeToolchainId_.empty()) selected = toolchainSnapshot_->findById(activeToolchainId_);
    if (selected == nullptr && services_->buildManager != nullptr) {
        TabState* tab = activeTab();
        if (tab != nullptr && tab->document && !tab->document->isUntitled()) {
            selected = services_->buildManager->selectToolchain(tab->document->path());
        }
    }
    if (selected == nullptr) {
        for (const auto& info : toolchainSnapshot_->toolchains) {
            if (info.trust != TrustLevel::L3Untrusted) {
                selected = &info;
                break;
            }
        }
    }
    return selected;
}

std::string MainWindow::buildToolchainStatusText() {
    if (toolchainSnapshot_ == nullptr) return "工具链: 未检测";
    const ToolchainInfo* selected = activeToolchainInfo();
    if (selected == nullptr) {
        if (toolchainSnapshot_->toolchains.empty()) return "工具链: 无可用";
        return "工具链: 仅 L3";
    }
    std::string text = selected->name;
    if (selected->environmentCached) text += " (缓存就绪)";
    return text;
}

void MainWindow::refreshToolchainCapsule() {
    updateStatusBar();
    invalidateAll();
}

void MainWindow::onStatusRegionClick(int region) {
    switch (region) {
        case StatusBar::RegionDiagnostics:
            buildPanelVisible_ = true;
            buildPanel_.setTab(BuildPanel::Tab::Problems);
            relayoutAndPaint();
            break;
        case StatusBar::RegionBuild:
            startBuild(false);
            break;
        case StatusBar::RegionRun:
            startBuild(true);
            break;
        case StatusBar::RegionToolchain:
            openToolchainDialog();
            break;
        case StatusBar::RegionTrust:
            trustWorkspace();
            break;
        case StatusBar::RegionLsp:
            // v1.4.0 (BR-73 / LSP-R9-03): per-language LSP state, block reason and
            // manual server path configuration.
            openLspStatusPanel();
            break;
        case StatusBar::RegionEncoding: {
            TabState* tab = activeTab();
            if (tab == nullptr || !tab->document) return;
            const EncodingKind kinds[] = {EncodingKind::Utf8, EncodingKind::Utf8Bom,
                                          EncodingKind::Utf16LE, EncodingKind::Utf16BE,
                                          EncodingKind::Gb18030, EncodingKind::Ansi};
            std::vector<ThemedMenuItem> items;
            int index = 1;
            for (const auto kind : kinds) {
                items.push_back(ThemedMenuItem{
                    ToWide(std::string(ToString(kind)) + "（下次保存转换）"), L"",
                    static_cast<UINT>(index), false, tab->document->encoding() == kind, true});
                ++index;
            }
            POINT anchor = statusRegionAnchor(StatusBar::RegionEncoding);
            const int selected =
                static_cast<int>(showThemedMenu(std::move(items), anchor, true,
                                                   ThemedPopupMenu::OpenTrigger::LeftClick));
            if (selected > 0) {
                tab->document->setEncoding(kinds[selected - 1]);
                setTransientMessage("编码已设为 " +
                                    std::string(ToString(tab->document->encoding())));
                updateStatusBar();
                invalidateAll();
            }
            break;
        }
        case StatusBar::RegionLineEnding: {
            TabState* tab = activeTab();
            if (tab == nullptr || !tab->document) return;
            const LineEnding endings[] = {LineEnding::Crlf, LineEnding::Lf, LineEnding::Cr};
            std::vector<ThemedMenuItem> items;
            int index = 1;
            for (const auto ending : endings) {
                items.push_back(ThemedMenuItem{
                    ToWide(std::string(ToString(ending)) + "（下次保存转换）"), L"",
                    static_cast<UINT>(index), false, tab->document->lineEnding() == ending, true});
                ++index;
            }
            POINT anchor = statusRegionAnchor(StatusBar::RegionLineEnding);
            const int selected =
                static_cast<int>(showThemedMenu(std::move(items), anchor, true,
                                                   ThemedPopupMenu::OpenTrigger::LeftClick));
            if (selected > 0) {
                tab->document->setLineEnding(endings[selected - 1]);
                setTransientMessage("行尾已设为 " +
                                    std::string(ToString(tab->document->lineEnding())));
                updateStatusBar();
                invalidateAll();
            }
            break;
        }
        case StatusBar::RegionLanguage: {
            TabState* tab = activeTab();
            if (tab == nullptr || !tab->document) return;
            const auto languages = LanguageRegistry::all();
            std::vector<ThemedMenuItem> items;
            int index = 1;
            for (const auto language : languages) {
                items.push_back(ThemedMenuItem{ToWide(DisplayName(language)), L"",
                                               static_cast<UINT>(index), false,
                                               tab->document->language() == language, true});
                ++index;
            }
            POINT anchor = statusRegionAnchor(StatusBar::RegionLanguage);
            const int selected =
                static_cast<int>(showThemedMenu(std::move(items), anchor, true,
                                                   ThemedPopupMenu::OpenTrigger::LeftClick));
            if (selected > 0 && selected - 1 < static_cast<int>(languages.size())) {
                const LanguageId language = languages[static_cast<std::size_t>(selected - 1)];
                tab->document->setLanguage(language);
                if (tab->analyzer) tab->analyzer->setLanguage(language);
                // v1.4.0 (LSP-R9-03): the LSP server is language-bound; re-open the
                // document with the new language's client (drop the opened mark).
                if (!tab->document->isUntitled()) {
                    lspOpenedFiles_.erase(npide::path::PathToUtf8(tab->document->path()));
                }
                notifyLspDocumentOpen(*tab);
                updateStatusBar();
                rebuildBreadcrumbs();
                relayoutAndPaint();
            }
            break;
        }
        default:
            break;
    }
}

// ---------------------------------------------------------------- breadcrumb

void MainWindow::rebuildBreadcrumbs() {
    TabState* tab = activeTab();
    breadcrumbDirectories_.clear();
    if (tab == nullptr || !tab->document) {
        breadcrumb_.clearSegments();
        return;
    }
    std::vector<BreadcrumbSegment> pathSegments;
    int index = 0;
    const std::filesystem::path filePath = tab->document->path();
    std::error_code relativeError;
    std::filesystem::path workspaceRelative;
    bool insideWorkspace = false;
    if (!tab->document->isUntitled() && !workspaceRoot_.empty()) {
        workspaceRelative = std::filesystem::relative(filePath, workspaceRoot_, relativeError);
        insideWorkspace = !relativeError && !workspaceRelative.empty() &&
                          workspaceRelative.native().find(L"..") == std::wstring::npos;
    }
    if (insideWorkspace) {
        // Workspace mode: workspace folder name followed by the relative path.
        std::string rootName = npide::path::PathToUtf8(workspaceRoot_.filename());
        if (rootName.empty()) rootName = npide::path::PathToUtf8(workspaceRoot_);
        pathSegments.push_back(BreadcrumbSegment{rootName, "root", false, index++});
        breadcrumbDirectories_.push_back(workspaceRoot_);
        std::filesystem::path cumulative = workspaceRoot_;
        std::size_t partCount = 0;
        std::vector<std::filesystem::path> parts;
        for (const auto& part : workspaceRelative) {
            const std::string name = npide::path::PathToUtf8(part);
            if (name.empty()) continue;
            parts.push_back(part);
        }
        for (const auto& part : parts) {
            ++partCount;
            cumulative /= part;
            pathSegments.push_back(BreadcrumbSegment{npide::path::PathToUtf8(part), "file", false,
                                                     index++});
            breadcrumbDirectories_.push_back(partCount == parts.size() ? filePath.parent_path()
                                                                       : cumulative);
        }
    } else if (!tab->document->isUntitled()) {
        // Single-file mode: emit the drive/UNC root as ONE segment ("C:\\").
        const std::filesystem::path rootPath = filePath.root_path();
        std::string rootLabel = npide::path::PathToUtf8(rootPath);
        if (rootLabel.empty()) rootLabel = npide::path::PathToUtf8(filePath);
        pathSegments.push_back(BreadcrumbSegment{rootLabel, "root", false, index++});
        breadcrumbDirectories_.push_back(rootPath);
        std::filesystem::path relative = filePath.lexically_relative(rootPath);
        if (relative.empty()) relative = filePath.filename();
        std::vector<std::filesystem::path> parts;
        for (const auto& part : relative) {
            const std::string name = npide::path::PathToUtf8(part);
            if (name.empty() || name == ".") continue;
            parts.push_back(part);
        }
        std::filesystem::path cumulative = rootPath;
        std::size_t partCount = 0;
        for (const auto& part : parts) {
            ++partCount;
            cumulative /= part;
            pathSegments.push_back(BreadcrumbSegment{npide::path::PathToUtf8(part), "file", false,
                                                     index++});
            breadcrumbDirectories_.push_back(partCount == parts.size() ? filePath.parent_path()
                                                                       : cumulative);
        }
    } else {
        pathSegments.push_back(
            BreadcrumbSegment{tab->document->displayName(), "file", false, index++});
        breadcrumbDirectories_.push_back(std::filesystem::path());
    }
    std::vector<BreadcrumbSegment> symbolSegments;
    if (tab->analyzer != nullptr) {
        const Size offset = tab->document->buffer().offsetAt(editor_.caret().position);
        std::vector<BreadcrumbNode> nodes = tab->analyzer->breadcrumbsAt(offset);
        int symbolIndex = 0;
        for (const auto& node : nodes) {
            BreadcrumbSegment segment;
            segment.label = node.label;
            segment.kind = node.kind;
            segment.isSymbol = true;
            segment.index = symbolIndex++;
            symbolSegments.push_back(std::move(segment));
        }
    }
    breadcrumb_.setSegments(std::move(pathSegments), std::move(symbolSegments));
}

void MainWindow::onBreadcrumbPathClicked(int pathIndex) {
    if (pathIndex < 0 || pathIndex >= static_cast<int>(breadcrumbDirectories_.size())) return;
    std::vector<PopupItem> items = buildPathPopupItems(pathIndex);
    if (items.empty()) return;
    POINT anchor = breadcrumb_.pathAnchor(hwnd_, pathIndex);
    ::ScreenToClient(hwnd_, &anchor);
    const PointF dipAnchor{static_cast<float>(anchor.x) / scale(),
                           static_cast<float>(anchor.y) / scale()};
    quickJump_.show(QuickJumpPopup::Mode::PathJump, std::move(items), dipAnchor,
                    popupWorkAreaDip());
    invalidateAll();
}

void MainWindow::onBreadcrumbSymbolClicked(int symbolIndex) {
    std::vector<PopupItem> items = buildOutlineItems();
    if (items.empty()) return;
    POINT anchor = breadcrumb_.symbolAnchor(hwnd_, symbolIndex);
    ::ScreenToClient(hwnd_, &anchor);
    const PointF dipAnchor{static_cast<float>(anchor.x) / scale(),
                           static_cast<float>(anchor.y) / scale()};
    quickJump_.show(QuickJumpPopup::Mode::Outline, std::move(items), dipAnchor,
                    popupWorkAreaDip());
    invalidateAll();
}

std::vector<PopupItem> MainWindow::buildPathPopupItems(int pathIndex) {
    std::vector<PopupItem> items;
    if (pathIndex < 0 || pathIndex >= static_cast<int>(breadcrumbDirectories_.size())) {
        return items;
    }
    const std::filesystem::path directory = breadcrumbDirectories_[static_cast<std::size_t>(pathIndex)];
    std::error_code ec;
    if (directory.empty() || !std::filesystem::is_directory(directory, ec)) return items;
    std::vector<std::filesystem::directory_entry> entries;
    for (const auto& entry : std::filesystem::directory_iterator(directory, ec)) {
        entries.push_back(entry);
        if (entries.size() > 500) break;
    }
    std::sort(entries.begin(), entries.end(), [](const auto& a, const auto& b) {
        std::error_code ecA;
        std::error_code ecB;
        const bool dirA = a.is_directory(ecA);
        const bool dirB = b.is_directory(ecB);
        if (dirA != dirB) return dirA;
        return str::ToLowerAscii(npide::path::PathToUtf8(a.path().filename())) <
               str::ToLowerAscii(npide::path::PathToUtf8(b.path().filename()));
    });
    for (const auto& entry : entries) {
        PopupItem item;
        item.label = npide::path::PathToUtf8(entry.path().filename());
        item.file = entry.path();
        std::error_code dirError;
        item.isDirectory = entry.is_directory(dirError);
        item.kind = item.isDirectory ? "folder" : "file";
        item.position = Position{};
        items.push_back(std::move(item));
    }
    return items;
}

std::vector<PopupItem> MainWindow::buildOutlineItems() {
    std::vector<PopupItem> items;
    TabState* tab = activeTab();
    if (tab == nullptr) return items;
    std::filesystem::path file;
    if (tab->document && !tab->document->isUntitled()) file = tab->document->path();
    if (tab->analyzer != nullptr) {
        for (const auto& node : tab->analyzer->outline()) {
            PopupItem item;
            item.label = node.label;
            item.kind = node.kind;
            item.file = file;
            item.position = node.range.start;
            item.detail = "L" + std::to_string(node.range.start.line + 1);
            items.push_back(std::move(item));
        }
    }
    if (items.empty() && services_->symbolIndex != nullptr && !file.empty()) {
        for (const auto& symbol : services_->symbolIndex->outlineFor(npide::path::PathToUtf8(file))) {
            PopupItem item;
            item.label = symbol.name;
            item.kind = symbol.kind;
            item.file = PathFromUtf8(symbol.file);
            item.position = symbol.range.start;
            item.detail = "L" + std::to_string(symbol.range.start.line + 1);
            items.push_back(std::move(item));
        }
    }
    return items;
}

void MainWindow::showOutlinePopup() {
    std::vector<PopupItem> items = buildOutlineItems();
    if (items.empty()) {
        setTransientMessage("当前文件没有可用的符号大纲");
        return;
    }
    const PointF anchor{breadcrumbRect_.left + 20.0f,
                        breadcrumbRect_.empty() ? menuRect_.bottom : breadcrumbRect_.bottom};
    quickJump_.show(QuickJumpPopup::Mode::Outline, std::move(items), anchor,
                    popupWorkAreaDip());
    invalidateAll();
}

void MainWindow::showQuickOpenPopup() {
    std::vector<PopupItem> items;
    const std::filesystem::path root =
        !workspaceRoot_.empty()
            ? workspaceRoot_
            : (activeTab() != nullptr && activeTab()->document && !activeTab()->document->isUntitled()
                   ? activeTab()->document->path().parent_path()
                   : std::filesystem::path());
    if (root.empty()) return;
    std::error_code ec;
    std::size_t count = 0;
    // SB-I03: deduplicate directories by NTFS file identity so a junction /
    // symlink self-cycle cannot be enumerated until the entry cap.
    PathSanitizer::CycleGuard cycleGuard;
    cycleGuard.visit(root);
    for (std::filesystem::recursive_directory_iterator it(
             root, std::filesystem::directory_options::skip_permission_denied, ec),
         end;
         it != end && count < 4000; it.increment(ec)) {
        if (ec) {
            ec.clear();
            continue;
        }
        if (it.depth() > 16) {
            it.disable_recursion_pending();
            continue;
        }
        const std::string name = npide::path::PathToUtf8(it->path().filename());
        if (name.empty() || name[0] == '.') {
            std::error_code dirError;
            if (it->is_directory(dirError)) it.disable_recursion_pending();
            continue;
        }
        std::error_code linkError;
        if (it->is_symlink(linkError)) {
            it.disable_recursion_pending();
            continue;
        }
        std::error_code dirError;
        if (it->is_directory(dirError)) {
            if (PathSanitizer::isBlacklistedDirectory(name) || !cycleGuard.visit(it->path())) {
                it.disable_recursion_pending();
            }
            continue;
        }
        PopupItem item;
        item.label = name;
        item.file = it->path();
        item.kind = "file";
        std::error_code relError;
        item.detail = npide::path::PathToUtf8(
            std::filesystem::relative(it->path(), root, relError).parent_path());
        items.push_back(std::move(item));
        ++count;
    }
    if (items.empty()) {
        setTransientMessage("工作区没有可快速打开的文件");
        return;
    }
    const PointF anchor{clientWidthDip_ * 0.5f - 220.0f, menuRect_.bottom + 30.0f};
    quickJump_.show(QuickJumpPopup::Mode::QuickOpen, std::move(items), anchor,
                    popupWorkAreaDip());
    invalidateAll();
}

void MainWindow::showWorkspaceSymbolPopup() {
    if (services_->symbolIndex == nullptr) {
        setTransientMessage("工作区符号索引尚未就绪");
        return;
    }
    std::vector<PopupItem> items;
    for (const auto& symbol : services_->symbolIndex->search("", 300)) {
        PopupItem item;
        item.label = symbol.name;
        item.kind = symbol.kind;
        item.file = PathFromUtf8(symbol.file);
        item.position = symbol.range.start;
        item.detail = symbol.container;
        items.push_back(std::move(item));
    }
    if (items.empty()) {
        setTransientMessage("工作区符号索引为空");
        return;
    }
    const PointF anchor{clientWidthDip_ * 0.5f - 220.0f, menuRect_.bottom + 30.0f};
    quickJump_.show(QuickJumpPopup::Mode::WorkspaceSymbol, std::move(items), anchor,
                    popupWorkAreaDip());
    invalidateAll();
}

void MainWindow::showQuickFixMenu(bool fromKeyboard) {
    // v1.4.0 (BR-76 / UI-R9-01): the trigger source is explicit. It used to be
    // inferred from GetKeyState(VK_CONTROL), so any non-Ctrl binding of the
    // QuickFix command (e.g. F1 or Alt+Enter) still armed the LeftClick release
    // guard and swallowed the first click.
    (void)fromKeyboard;
    TabState* tab = activeTab();
    if (tab == nullptr || !tab->document || tab->autoFix == nullptr) return;
    const std::vector<Diagnostic> diagnostics = activeDiagnostics();
    if (diagnostics.empty()) {
        setTransientMessage("当前没有可用的快速修复");
        return;
    }
    const std::vector<QuickFix> fixes = tab->autoFix->quickFixesFor(
        tab->document->buffer().text(), tab->document->language(), diagnostics,
        tab->document->buffer().offsetAt(editor_.caret().position));
    if (fixes.empty()) {
        setTransientMessage("当前没有可用的快速修复");
        return;
    }
    std::vector<ThemedMenuItem> items;
    int index = 1;
    for (const auto& fix : fixes) {
        // SB-UI-S03: the "(需预览)" marker must survive the theme-popup switch.
        items.push_back(ThemedMenuItem{
            ToWide(fix.title) + (fix.requiresPreview ? L"  (需预览)" : L""), L"",
            static_cast<UINT>(index), false, false, true});
        ++index;
    }
    POINT anchor{static_cast<LONG>(editor_.caretRect().left * scale()),
                 static_cast<LONG>(editor_.caretRect().bottom * scale())};
    ::ClientToScreen(hwnd_, &anchor);
    const int selected = static_cast<int>(showThemedMenu(
        std::move(items), anchor, false,
        fromKeyboard ? ThemedPopupMenu::OpenTrigger::Keyboard
                     : ThemedPopupMenu::OpenTrigger::LeftClick));
    if (selected > 0 && selected - 1 < static_cast<int>(fixes.size())) {
        const QuickFix& fix = fixes[static_cast<std::size_t>(selected - 1)];
        // SB-D01 / RED-10: destructive multi-line rewrites require an explicit
        // difference preview before they touch the buffer. The self-drawn card
        // defaults its focus to cancel (SB-UI-S03 / USV-10); only its explicit
        // apply button returns true, then the edits land as ONE undo group.
        if (fix.requiresPreview) {
            const std::vector<QuickFixDiffLine> diff =
                BuildQuickFixDiffLines(tab->document->buffer().text(), fix);
            if (!ShowQuickFixPreviewCard(hwnd_, fix.title, diff)) return;
        }
        tab->document->beginUndoGroup();
        tab->document->applyEdits(fix.edits, true);
        tab->document->endUndoGroup();
        if (tab->document->takeRestoredCaret().has_value()) {
            // Fix edits carry no caret; keep current caret.
        }
        tab->document->notifyStateChanged();
        if (tab->analyzer) tab->analyzer->notifyFullReload();
        editor_.invalidateLayout();
        setTransientMessage("已应用修复: " + fix.title);
        relayoutAndPaint();
    }
}

void MainWindow::showGoToLinePrompt() {
    TabState* tab = activeTab();
    if (tab == nullptr || !tab->document) return;
    const int currentLine = static_cast<int>(editor_.caret().position.line) + 1;
    const int totalLines = static_cast<int>(tab->document->lineCount());
    const std::optional<Position> target =
        PromptLinePosition(hwnd_, currentLine, totalLines);
    if (!target.has_value()) return;
    const Size targetLine = static_cast<Size>(
        std::clamp(static_cast<int>(target->line), 0, std::max(0, totalLines - 1)));
    editor_.gotoPosition(Position{targetLine, target->column}, false);
    editor_.ensureCaretVisible();
    invalidateAll();
}

// ---------------------------------------------------------------- find

void MainWindow::showFindBar(bool replaceMode) {
    findVisible_ = true;
    findReplaceMode_ = replaceMode;
    findBar_.show(replaceMode);
    const std::string selected = editor_.selectedText();
    if (!selected.empty() && selected.size() < 512) {
        findBar_.setPattern(selected);
        onFindPatternChanged(findBar_.pattern(), findBar_.options());
    }
    services_->settings.showBreadcrumb = services_->settings.showBreadcrumb;
    findBar_.setBounds(findBar_.preferredBounds(editorRect_));
    ::SetFocus(hwnd_);
    invalidateAll();
}

void MainWindow::hideFindBar() {
    findVisible_ = false;
    findBar_.hide();
    {
        std::string clearError;
        findEngine_.setPattern({}, SearchOptions{}, &clearError);
    }
    findMatches_.clear();
    editor_.clearSearchHighlights();
    invalidateAll();
}

void MainWindow::onFindPatternChanged(std::string_view pattern, const SearchOptions& options) {
    findMatches_.clear();
    findCurrentMatch_ = 0;
    TabState* tab = activeTab();
    if (tab == nullptr || !tab->document || pattern.empty()) {
        editor_.clearSearchHighlights();
        findBar_.setStatus({});
        invalidateEditor();
        return;
    }
    if (tab->document->length() > limits::kWorkspaceSearchMaxFileBytes) {
        findBar_.setStatus("文件过大");
        return;
    }
    std::string error;
    if (!findEngine_.setPattern(pattern, options, &error)) {
        findBar_.setStatus("正则错误");
        editor_.clearSearchHighlights();
        return;
    }
    findMatches_ = findEngine_.findAll(tab->document->buffer().text(), limits::kSearchMaxResults);
    findBar_.setStatus(findMatches_.empty()
                           ? std::string("0/0")
                           : "1/" + std::to_string(findMatches_.size()));
    updateFindHighlights();
}

void MainWindow::updateFindHighlights() {
    if (findMatches_.empty()) {
        editor_.clearSearchHighlights();
        return;
    }
    if (findCurrentMatch_ >= findMatches_.size()) findCurrentMatch_ = 0;
    editor_.setSearchHighlights(findMatches_, findMatches_[findCurrentMatch_].offset);
    findBar_.setStatus(std::to_string(findCurrentMatch_ + 1) + "/" +
                       std::to_string(findMatches_.size()));
}

void MainWindow::performFind(bool forward, bool fromStart) {
    if (findMatches_.empty()) {
        onFindPatternChanged(findBar_.pattern(), findBar_.options());
        if (findMatches_.empty()) return;
    }
    if (fromStart) {
        findCurrentMatch_ = 0;
    } else if (forward) {
        findCurrentMatch_ = (findCurrentMatch_ + 1) % findMatches_.size();
    } else {
        findCurrentMatch_ = (findCurrentMatch_ + findMatches_.size() - 1) % findMatches_.size();
    }
    TabState* tab = activeTab();
    if (tab == nullptr || !tab->document) return;
    const SearchMatch& match = findMatches_[findCurrentMatch_];
    const Size start = tab->document->buffer().offsetAt(match.position);
    const Size end = start + match.length;
    const Caret selection{tab->document->buffer().positionAt(end),
                          tab->document->buffer().positionAt(start)};
    editor_.setCaret(selection);
    editor_.ensureCaretVisible();
    updateFindHighlights();
    invalidateEditor();
}

void MainWindow::replaceCurrentMatch() {
    TabState* tab = activeTab();
    if (tab == nullptr || !tab->document || findMatches_.empty()) return;
    const std::string& pattern = findBar_.pattern();
    if (pattern.empty()) return;
    std::string error;
    SearchEngine engine;
    if (!engine.setPattern(pattern, findBar_.options(), &error)) return;
    const SearchMatch& match = findMatches_[findCurrentMatch_ % findMatches_.size()];
    const std::string replacement = findBar_.replacement();
    tab->document->beginUndoGroup();
    tab->document->replaceRange(match.offset, match.length, replacement);
    tab->document->endUndoGroup();
    onFindPatternChanged(pattern, findBar_.options());
    if (tab->analyzer) tab->analyzer->notifyFullReload();
    editor_.invalidateLayout();
    relayoutAndPaint();
}

void MainWindow::replaceAllMatches() {
    TabState* tab = activeTab();
    if (tab == nullptr || !tab->document) return;
    const std::string pattern = findBar_.pattern();
    if (pattern.empty()) return;
    const std::string snapshot = tab->document->buffer().text();
    if (snapshot.size() > limits::kWorkspaceSearchMaxFileBytes) {
        setTransientMessage("文件过大，无法全部替换");
        return;
    }
    std::string error;
    SearchEngine engine;
    if (!engine.setPattern(pattern, findBar_.options(), &error)) {
        setTransientMessage("正则表达式无效: " + error);
        return;
    }
    const std::string replaced =
        engine.replaceAll(snapshot, findBar_.replacement(),
                          findBar_.options().preserveCase, &error);
    if (!error.empty()) {
        setTransientMessage("替换失败: " + error);
        return;
    }
    if (replaced == snapshot) {
        setTransientMessage("没有匹配项");
        return;
    }
    tab->document->beginUndoGroup();
    tab->document->replaceRange(0, snapshot.size(), replaced);
    tab->document->endUndoGroup();
    onFindPatternChanged(pattern, findBar_.options());
    if (tab->analyzer) tab->analyzer->notifyFullReload();
    editor_.invalidateLayout();
    setTransientMessage("已全部替换");
    relayoutAndPaint();
}

// ---------------------------------------------------------------- completion

void MainWindow::onEditorCompletionRequested(Size offset, bool explicitRequest) {
    triggerCompletion(offset, explicitRequest);
}

void MainWindow::triggerCompletion(Size offset, bool explicitRequest) {
    if (services_->completion == nullptr) return;
    TabState* tab = activeTab();
    if (tab == nullptr || !tab->document) return;
    const std::string snapshot = tab->document->buffer().text();
    if (snapshot.size() > limits::kWorkspaceSearchMaxFileBytes) return;
    const std::string_view prefix = CompletionEngine::prefixAt(snapshot, offset);
    // FUNC-R6-09: after ".", "->" or "::" an empty prefix must still open the
    // member completion list (prefix-less member scan).
    if (prefix.empty() && !explicitRequest && !isMemberAccessContext()) {
        hideCompletion();
        return;
    }
    std::vector<CompletionItem> localItems =
        services_->completion->complete(snapshot, tab->document->language(), offset,
                                        limits::kCompletionMaxItems);
    if (localItems.empty()) {
        hideCompletion();
        return;
    }
    const std::vector<CompletionItem> localCopy = localItems;
    // U3.4: highlight the already-typed identifier prefix and hide the detail
    // card for read-only large files (document preview would be costly/noisy).
    intelliSense_.setTypedPrefix(std::string(prefix));
    intelliSense_.setDetailCardEnabled(!tab->readOnlyLarge);
    if (intelliSense_.visible()) {
        intelliSense_.setItems(std::move(localItems));
    } else {
        intelliSense_.show(std::move(localItems), editor_.caretRect(),
                           popupWorkAreaDip());
    }
    // Semantic road: merge LSP candidates asynchronously into the open popup.
    if (services_->lsp != nullptr && !options_.safeMode && !tab->document->isUntitled() &&
        lspOpenedFiles_.count(npide::path::PathToUtf8(tab->document->path())) != 0) {
        services_->lsp->requestCompletion(
            tab->document->path(), offset,
            [this, offset, localCopy](std::vector<CompletionItem> lspItems) {
                if (lspItems.empty()) return;
                queueUiTask([this, offset, localCopy, lspItems]() {
                    if (!intelliSense_.visible()) return;
                    if (editor_.caretOffset() != offset) return;
                    std::vector<CompletionItem> merged = CompletionEngine::merge(
                        localCopy, lspItems, limits::kCompletionMaxItems);
                    if (!merged.empty()) intelliSense_.setItems(std::move(merged));
                    invalidateAll();
                });
            });
    }
    invalidateAll();
}

void MainWindow::hideCompletion() {
    if (!intelliSense_.visible()) return;
    intelliSense_.hide();
    invalidateAll();
}

void MainWindow::acceptCompletion(const CompletionItem& item) {
    editor_.insertCompletion(item.insertText.empty() ? item.label : item.insertText);
    hideCompletion();
    invalidateEditor();
}

// ---------------------------------------------------------------- diagnostics

std::vector<Diagnostic> MainWindow::activeDiagnostics() {
    if (!services_->diagnostics) return {};
    TabState* tab = activeTab();
    if (tab == nullptr || !tab->document || tab->document->isUntitled()) return {};
    return services_->diagnostics->forFile(npide::path::PathToUtf8(tab->document->path()));
}

void MainWindow::publishSyntaxDiagnostics() {
    TabState* tab = activeTab();
    if (tab == nullptr || tab->analyzer == nullptr) return;
    tab->analyzer->publishSyntaxDiagnostics();
    updateTabStrip();
    // Refresh the status-bar diagnostics counter immediately (UI-NEW-02).
    updateStatusBar();
}

void MainWindow::publishBuildDiagnostics(std::vector<ProblemRow> problems) {
    if (!services_->diagnostics) return;
    std::map<std::string, std::vector<Diagnostic>> byFile;
    for (const auto& problem : problems) {
        if (problem.file.empty()) continue;
        Diagnostic diagnostic;
        diagnostic.range.start.line = problem.line > 0 ? static_cast<Size>(problem.line - 1) : 0;
        diagnostic.range.start.column =
            problem.column > 0 ? static_cast<Size>(problem.column - 1) : 0;
        diagnostic.range.end = diagnostic.range.start;
        diagnostic.range.end.column += 1;
        diagnostic.severity = problem.severity;
        diagnostic.message = problem.message;
        diagnostic.source = "cl.exe";
        diagnostic.code = problem.code;
        diagnostic.file = problem.file;
        byFile[problem.file].push_back(std::move(diagnostic));
    }
    for (const auto& [file, list] : byFile) {
        std::string path = file;
        std::filesystem::path fsPath(Utf8ToWide(file));
        if (fsPath.is_relative() && !workspaceRoot_.empty()) {
            fsPath = workspaceRoot_ / fsPath;
        }
        path = npide::path::CanonicalExisting(npide::path::PathToUtf8(fsPath));
        services_->diagnostics->replace("cl.exe", path, list);
    }
    updateTabStrip();
}

// ---------------------------------------------------------------- build

void MainWindow::startBuild(bool runAfter) {
    if (building_) {
        setTransientMessage("已有编译任务正在运行");
        return;
    }
    if (services_->buildManager == nullptr) {
        setTransientMessage("构建服务未初始化");
        return;
    }
    TabState* tab = activeTab();
    if (tab == nullptr || !tab->document || tab->document->isUntitled()) {
        setTransientMessage("请先保存文件后再编译");
        return;
    }
    if (!workspaceRoot_.empty() && !workspaceTrusted()) {
        const int answer = ::MessageBoxW(
            hwnd_,
            L"当前工作区处于受限安全模式，禁止自动执行构建。\n\n是否信任此文件夹并继续编译？",
            L"工作区信任确认", MB_ICONWARNING | MB_YESNO | MB_DEFBUTTON2);
        if (answer != IDYES) return;
        trustWorkspace();
    }
    BuildTarget target;
    // v1.4.0 (BR-74 / RAC-67): structured preset drives standards/optimization,
    // link order (-l after source), output name and run arguments.
    const BuildPreset* activePreset = services_->settings.activePreset();
    if (activePreset != nullptr) {
        target = BuildManager::makePresetTarget(tab->document->path(), *activePreset, false);
        // v1.4.1 (PRESET-R10-03 / BR-84): makePresetTarget() already carries
        // preset.toolchainId. v1.4.0 overwrote it with activeToolchainId_ here,
        // so a non-empty per-preset toolchain was silently ignored by F5/F7.
        buildDebugPreset_ = activePreset->id == "debug";
        customBuildFlags_ = activePreset->legacyFlagsText();
    } else {
        target.sourceFile = tab->document->path();
        target.toolchainId = activeToolchainId_;
        target.debugBuild = buildDebugPreset_;
        target.extraFlags = splitFlags(customBuildFlags_);
    }
    target.runAfterBuild = false;
    buildRunAfter_ = runAfter;
    building_ = true;
    buildPanel_.clearProblems();
    buildPanel_.setTab(BuildPanel::Tab::Output);
    buildPanel_.setBuilding(true);
    buildPanel_.setBanner("正在准备构建环境…");
    buildPanelVisible_ = true;
    std::string error;
    const bool started = services_->buildManager->startBuild(
        target,
        [this](std::string_view line, bool isStderr) {
            queueBuildEvent(BuildEvent{BuildEvent::Kind::OutputLine, std::string(line), isStderr,
                                       0, false, false, {}, 0, 0, 0, {}, {}, {}, 0, {}});
        },
        [this](const BuildDiagnostic& diagnostic) {
            BuildEvent event;
            event.kind = BuildEvent::Kind::Diagnostic;
            event.file = diagnostic.file;
            event.line = diagnostic.line;
            event.column = diagnostic.column;
            event.severity = static_cast<int>(diagnostic.severity);
            event.code = diagnostic.code;
            event.message = diagnostic.message;
            queueBuildEvent(std::move(event));
        },
        [this](const BuildState& state) {
            BuildEvent event;
            event.kind = BuildEvent::Kind::Finished;
            event.exitCode = state.exitCode;
            event.cancelled = state.cancelled;
            event.timedOut = state.timedOut;
            event.durationMs = state.durationMs;
            event.banner = state.toolchainBanner;
            event.text = npide::path::PathToUtf8(state.outputExecutable);
            queueBuildEvent(std::move(event));
        },
        &error);
    if (!started) {
        building_ = false;
        buildPanel_.setBuilding(false);
        setTransientMessage("无法开始编译: " + error);
        relayoutAndPaint();
        return;
    }
    setTransientMessage("正在编译…");
    relayoutAndPaint();
}

void MainWindow::stopBuild() {
    if (services_->buildManager == nullptr || !building_) return;
    services_->buildManager->stopAfter(300);
    setTransientMessage("正在停止编译…");
}

void MainWindow::queueBuildEvent(BuildEvent event) {
    {
        std::lock_guard<std::mutex> lock(buildEventMutex_);
        if (buildEvents_.size() > 4096) buildEvents_.erase(buildEvents_.begin());
        buildEvents_.push_back(std::move(event));
    }
    if (hwnd_ != nullptr) ::PostMessageW(hwnd_, kMessageBuildEvents, 0, 0);
}

void MainWindow::onBuildEventQueueMessage() {
    std::vector<BuildEvent> events;
    {
        std::lock_guard<std::mutex> lock(buildEventMutex_);
        events.swap(buildEvents_);
    }
    bool layoutDirty = false;
    for (const auto& event : events) {
        switch (event.kind) {
            case BuildEvent::Kind::OutputLine:
                buildPanel_.appendOutput(event.text, event.isStderr);
                break;
            case BuildEvent::Kind::Diagnostic: {
                ProblemRow row;
                row.file = event.file;
                row.line = event.line;
                row.column = event.column;
                row.severity = static_cast<Severity>(event.severity);
                row.code = event.code;
                row.message = event.message;
                buildPanel_.addProblem(row);
                buildPanel_.appendOutput(
                    event.file + "(" + std::to_string(event.line) + "," +
                        std::to_string(event.column) + "): " + event.message,
                    false);
                if (!buildPanelVisible_) {
                    buildPanelVisible_ = true;
                    layoutDirty = true;
                }
                break;
            }
            case BuildEvent::Kind::Finished: {
                building_ = false;
                lastBuildOk_ = event.exitCode == 0 && !event.cancelled;
                if (!event.text.empty()) lastBuiltExecutable_ = PathFromUtf8(event.text);
                buildPanel_.setBuilding(false);
                if (!event.banner.empty()) buildPanel_.setBanner(event.banner);
                std::vector<ProblemRow> problems = buildPanel_.problems();
                publishBuildDiagnostics(std::move(problems));
                buildPanel_.setTab(lastBuildOk_ ? BuildPanel::Tab::Output
                                                : BuildPanel::Tab::Problems);
                if (event.cancelled) {
                    setTransientMessage("编译已停止");
                } else if (event.timedOut) {
                    setTransientMessage("编译超时");
                } else {
                    setTransientMessage("编译" + std::string(lastBuildOk_ ? "成功" : "失败") +
                                        "，用时 " + str::FormatDurationMs(
                                                        static_cast<double>(event.durationMs)));
                }
                if (lastBuildOk_ && buildRunAfter_ && services_->buildManager != nullptr) {
                    buildRunAfter_ = false;
                    if (!lastBuiltExecutable_.empty()) {
                        std::string runError;
                        // v1.4.1 (PRESET-R10-03 / BR-84): F5/Ctrl+F5 must apply
                        // the active preset's runArguments / runEnvVars /
                        // runWorkingDir / subsystem to the freshly built binary.
                        RunExecutableWithActivePreset(
                            services_->buildManager, services_->settings,
                            lastBuiltExecutable_,
                            [this](int exitCode, bool cancelled) {
                                if (hwnd_ == nullptr) return;
                                queueUiTask([this, exitCode, cancelled]() {
                                    setTransientMessage(
                                        cancelled ? "程序已终止"
                                                  : "程序退出，退出码 " + std::to_string(exitCode));
                                });
                            },
                            &runError);
                        if (!runError.empty()) setTransientMessage("运行失败: " + runError);
                    }
                }
                buildRunAfter_ = false;
                updateStatusBar();
                layoutDirty = true;
                break;
            }
            case BuildEvent::Kind::RunFinished:
                setTransientMessage(event.cancelled ? "程序已终止"
                                                    : "程序退出，退出码 " +
                                                          std::to_string(event.exitCode));
                break;
        }
    }
    if (layoutDirty) {
        relayoutAndPaint();
    } else {
        invalidateAll();
    }
}

void MainWindow::refreshToolchain(bool force) {
    if (services_->prober == nullptr) return;
    if (!force) {
        const std::shared_ptr<const ToolchainSnapshot> cached = services_->prober->loadCached();
        if (cached) {
            const auto merged = mergeManualToolchains(cached);
            toolchainSnapshot_ = merged;
            if (services_->buildManager != nullptr) {
                services_->buildManager->setSnapshot(merged);
                if (!services_->settings.toolchainActiveId.empty() &&
                    merged->findById(services_->settings.toolchainActiveId) != nullptr) {
                    activeToolchainId_ = services_->settings.toolchainActiveId;
                    services_->buildManager->setActiveToolchainId(activeToolchainId_);
                }
                if (activeToolchainId_.empty()) {
                    for (const auto& info : merged->toolchains) {
                        if (info.trust != TrustLevel::L3Untrusted) {
                            activeToolchainId_ = info.id;
                            services_->buildManager->setActiveToolchainId(info.id);
                            break;
                        }
                    }
                }
            }
            if (!profileApplied_ && !options_.profile.empty()) applyToolchainProfile();
            if (customBuildFlags_.empty()) customBuildFlags_ = defaultBuildFlags(buildDebugPreset_);
            refreshToolchainCapsule();
            updateStatusBar();
            return;
        }
    }
    toolchainRefreshing_ = true;
    updateStatusBar();
    services_->prober->probeAsync([this](const ProbeReport& report) {
        queueUiTask([this, report]() { onToolchainProbeFinished(report); });
    });
}

void MainWindow::onToolchainProbeFinished(const ProbeReport& report) {
    toolchainRefreshing_ = false;
    auto snapshot = mergeManualToolchains(std::make_shared<const ToolchainSnapshot>(report.snapshot));
    toolchainSnapshot_ = snapshot;
    if (services_->buildManager != nullptr) {
        services_->buildManager->setSnapshot(snapshot);
        if (activeToolchainId_.empty()) {
            for (const auto& info : snapshot->toolchains) {
                if (info.trust != TrustLevel::L3Untrusted) {
                    activeToolchainId_ = info.id;
                    services_->buildManager->setActiveToolchainId(info.id);
                    break;
                }
            }
        }
    }
    toolchainDialog_.updateSnapshot(snapshot);
    toolchainDialog_.setRefreshing(false);
    // Restore the toolchain selected in the previous session, then apply
    // --profile if it was requested on the command line.
    if (!profileApplied_ && !options_.profile.empty()) {
        applyToolchainProfile();
    } else if (activeToolchainId_.empty() && !services_->settings.toolchainActiveId.empty()) {
        if (snapshot->findById(services_->settings.toolchainActiveId) != nullptr) {
            activeToolchainId_ = services_->settings.toolchainActiveId;
            if (services_->buildManager != nullptr) {
                services_->buildManager->setActiveToolchainId(activeToolchainId_);
            }
            refreshToolchainCapsule();
        } else {
            setTransientMessage("上次选择的工具链已不存在，已回退到自动选择");
        }
    }
    std::string message = "工具链探测完成，用时 " + str::FormatDurationMs(
                                                      static_cast<double>(report.elapsedMs)) +
                          "，共 " + std::to_string(snapshot->toolchains.size()) + " 个";
    if (!report.warnings.empty()) message += "（" + std::to_string(report.warnings.size()) + " 条警告）";
    setTransientMessage(message);
    updateStatusBar();
    relayoutAndPaint();
}

void MainWindow::openToolchainDialog() {
    if (toolchainSnapshot_ == nullptr) refreshToolchain(true);
    if (customBuildFlags_.empty()) customBuildFlags_ = defaultBuildFlags(buildDebugPreset_);
    // v1.4.0 (BR-74): the dialog edits the structured preset list directly, so it
    // must open with the persisted presets and the active one selected.
    toolchainDialog_.setBuildPresets(services_->settings.presets,
                                     services_->settings.effectiveActivePresetId());
    toolchainDialog_.setCustomFlags(customBuildFlags_);
    toolchainDialog_.show(hwnd_, toolchainSnapshot_, activeToolchainId_);
    toolchainDialog_.setRefreshing(toolchainRefreshing_);
}

// ---------------------------------------------------------------- navigation

void MainWindow::goToDefinition() {
    TabState* tab = activeTab();
    if (tab == nullptr || !tab->document) return;
    const std::string word = editor_.wordAtCaret();
    if (word.empty()) {
        setTransientMessage("光标处没有可跳转的符号");
        return;
    }
    // v1.2.0 T2.3 (3): F12 disambiguation. Priority is LSP > dependency header
    // (WorkspaceSymbolIndex ranks its preferred #include/import files first via
    // setPreferredFiles) > plain project symbol. Multiple results ask the user
    // instead of blindly jumping to the first one.
    std::vector<PopupItem> localCandidates;
    const auto appendCandidate = [this, &localCandidates](const std::string& file, Position position,
                                                    const std::string& kind,
                                                    const std::string& container) {
        if (file.empty()) return;
        for (const auto& existing : localCandidates) {
            if (existing.position.line == position.line &&
                existing.position.column == position.column &&
                npide::path::EqualI(npide::path::PathToUtf8(existing.file), file)) {
                return;
            }
        }
        PopupItem item;
        // v1.4.1 T3.4 / BR-92: same-file definitions get ":line"; the detail
        // column shows the workspace-relative directory (container prefix
        // allowed) with a middle ellipsis instead of the absolute path.
        item.label = ShortPathLabel(file) + ":" +
                     std::to_string(static_cast<long long>(position.line) + 1);
        item.detail = QuickJumpPopup::CompactDetailPath(
            file, npide::path::PathToUtf8(workspaceRoot_), container);
        item.kind = kind;
        item.file = PathFromUtf8(file);
        item.position = position;
        localCandidates.push_back(std::move(item));
    };
    if (services_->symbolIndex != nullptr) {
        for (const auto& record : services_->symbolIndex->findDefinitions(word)) {
            appendCandidate(record.file, record.range.start, record.kind, record.container);
            if (localCandidates.size() >= 32) break;
        }
    }
    const auto disambiguate = [this](std::vector<PopupItem> items, const std::string& symbol) {
        if (items.empty()) {
            setTransientMessage("未找到符号定义: " + symbol);
            return;
        }
        if (items.size() == 1) {
            openLocation(npide::path::PathToUtf8(items.front().file),
                         static_cast<int>(items.front().position.line) + 1,
                         static_cast<int>(items.front().position.column) + 1);
            return;
        }
        pushNavigationHistory();
        quickJump_.show(QuickJumpPopup::Mode::WorkspaceSymbol, std::move(items),
                        PointF{clientWidthDip_ * 0.5f - 220.0f, menuRect_.bottom + 30.0f},
                        popupWorkAreaDip(), std::string());
        setTransientMessage("同名定义 " + std::to_string(items.size()) + " 处，请选择目标");
        invalidateAll();
    };
    const bool canAskLsp = services_->lsp != nullptr && !options_.safeMode &&
                           services_->settings.enableLsp &&
                           !tab->document->isUntitled();
    if (canAskLsp) {
        const std::filesystem::path file = tab->document->path();
        const Size offset = tab->document->buffer().offsetAt(editor_.caret().position);
        services_->lsp->requestDefinition(
            file, offset,
            [this, localCandidates, word, disambiguate](std::vector<LspLocation> locations) {
                queueUiTask([this, localCandidates, locations, word, disambiguate]() {
                    std::vector<PopupItem> merged;
                    for (const auto& location : locations) {
                        const std::string path = npide::path::UriToPath(location.uri);
                        if (path.empty()) continue;
                        PopupItem item;
                        // v1.4.1 T3.4 / BR-92: line suffix + relative directory
                        // (the v1.4.0 absolute path overflowed the detail column).
                        item.label = ShortPathLabel(path) + ":" +
                                     std::to_string(static_cast<long long>(
                                                        location.range.start.line) + 1);
                        item.kind = "lsp";
                        item.detail = QuickJumpPopup::CompactDetailPath(
                            path, npide::path::PathToUtf8(workspaceRoot_), std::string());
                        item.file = PathFromUtf8(path);
                        item.position = Position{
                            static_cast<Size>(location.range.start.line),
                            static_cast<Size>(location.range.start.character)};
                        merged.push_back(std::move(item));
                    }
                    // Dependency/header + project-symbol candidates follow.
                    merged.insert(merged.end(), localCandidates.begin(), localCandidates.end());
                    disambiguate(std::move(merged), word);
                });
            });
        return;
    }
    disambiguate(std::move(localCandidates), word);
}

void MainWindow::findReferences() {
    const std::string word = editor_.wordAtCaret();
    if (word.empty()) {
        setTransientMessage("光标处没有可查找的符号");
        return;
    }
    // v1.2.0 T2.3 (1): Shift+F12 no longer early-returns after a same-file hit.
    // Local text matches and cross-file WorkspaceSymbolIndex references are
    // merged (deduplicated) into the bottom SearchResults panel, so the answer
    // always covers the whole workspace.
    struct ReferenceHit {
        std::string file;
        Position position;
        std::string preview;
        bool write = false;
    };
    std::vector<ReferenceHit> hits;
    TabState* tab = activeTab();
    const std::string activeFile =
        (tab != nullptr && tab->document && !tab->document->isUntitled())
            ? npide::path::PathToUtf8(tab->document->path())
            : std::string();
    if (tab != nullptr && tab->document) {
        const std::string snapshot = tab->document->buffer().text();
        SearchEngine engine;
        SearchOptions options;
        options.caseSensitive = true;
        options.wholeWord = true;
        std::string error;
        if (engine.setPattern(word, options, &error)) {
            const auto matches = engine.findAll(snapshot, limits::kSearchMaxResults);
            for (const auto& match : matches) {
                ReferenceHit hit;
                hit.file = activeFile.empty() ? tab->document->displayName() : activeFile;
                hit.position = match.position;
                hit.preview = str::ToSingleLine(match.lineText);
                hits.push_back(std::move(hit));
            }
            findMatches_ = matches;
            findCurrentMatch_ = 0;
            if (!matches.empty()) {
                editor_.setSearchHighlights(findMatches_, findMatches_.front().offset);
            }
        }
    }
    if (services_->symbolIndex != nullptr) {
        for (const auto& record : services_->symbolIndex->findReferences(word)) {
            ReferenceHit hit;
            hit.file = record.file;
            hit.position = record.range.start;
            hit.write = record.writeAccess;
            hits.push_back(std::move(hit));
            if (hits.size() >= limits::kSearchMaxResults) break;
        }
    }
    std::vector<ReferenceHit> unique;
    for (auto& hit : hits) {
        bool duplicate = false;
        for (const auto& seen : unique) {
            if (seen.position.line == hit.position.line &&
                seen.position.column == hit.position.column &&
                npide::path::EqualI(seen.file, hit.file)) {
                duplicate = true;
                break;
            }
        }
        if (!duplicate) unique.push_back(std::move(hit));
    }
    if (unique.empty()) {
        setTransientMessage("未找到引用: " + word);
        return;
    }
    std::stable_sort(unique.begin(), unique.end(),
                     [](const ReferenceHit& a, const ReferenceHit& b) {
                         if (a.file != b.file) return a.file < b.file;
                         if (a.position.line != b.position.line) {
                             return a.position.line < b.position.line;
                         }
                         return a.position.column < b.position.column;
                     });
    std::vector<SearchResultRow> rows;
    std::string currentFile;
    std::size_t fileCount = 0;
    for (const auto& hit : unique) {
        if (hit.file != currentFile) {
            currentFile = hit.file;
            ++fileCount;
            SearchResultRow header;
            header.file = currentFile;
            header.fileHeader = true;
            rows.push_back(std::move(header));
        }
        SearchResultRow row;
        row.file = hit.file;
        row.line = static_cast<int>(hit.position.line) + 1;
        row.column = static_cast<int>(hit.position.column) + 1;
        row.preview = hit.write ? ("写引用 · " + hit.preview) : hit.preview;
        rows.push_back(std::move(row));
    }
    buildPanel_.clearSearchResults();
    buildPanel_.setSearching(false);
    buildPanel_.setSearchQuery(word, true);
    buildPanel_.setSearchResults(std::move(rows));
    buildPanel_.setVisible(true);
    buildPanel_.setTab(BuildPanel::Tab::Search);
    buildPanelVisible_ = true;
    workspaceSearching_ = false;
    setTransientMessage("已找到 " + std::to_string(unique.size()) + " 处引用（" +
                        std::to_string(fileCount) + " 个文件）");
    relayoutAndPaint();
    // v1.2.0 T2.3 (1): merge the LSP textDocument/references answer (cross
    // project / external headers) into the same panel once it arrives.
    if (services_->lsp != nullptr && !options_.safeMode && services_->settings.enableLsp &&
        tab != nullptr && tab->document && !tab->document->isUntitled()) {
        const std::filesystem::path lspFile = tab->document->path();
        const Size lspOffset = tab->document->buffer().offsetAt(editor_.caret().position);
        services_->lsp->requestReferences(
            lspFile, lspOffset, true,
            [this, word](std::vector<LspLocation> locations) {
                queueUiTask([this, word, locations]() { mergeLspReferences(word, locations); });
            });
    }
}

void MainWindow::mergeLspReferences(const std::string& word,
                                    std::vector<LspLocation> locations) {
    if (locations.empty()) return;
    if (!buildPanelVisible_ || buildPanel_.activeTab() != BuildPanel::Tab::Search) return;
    const std::vector<SearchResultRow> existing = buildPanel_.searchResults();
    if (existing.empty()) return;
    struct FlatHit {
        std::string file;
        int line = 0;
        int column = 0;
        std::string preview;
    };
    std::vector<FlatHit> flat;
    flat.reserve(existing.size() + locations.size());
    std::size_t headers = 0;
    for (const auto& row : existing) {
        if (row.fileHeader) {
            ++headers;
            continue;
        }
        flat.push_back(FlatHit{row.file, row.line, row.column, row.preview});
    }
    if (headers == 0) return;
    std::size_t added = 0;
    for (const auto& location : locations) {
        const std::string path = npide::path::UriToPath(location.uri);
        if (path.empty()) continue;
        const int line = static_cast<int>(location.range.start.line) + 1;
        const int column = static_cast<int>(location.range.start.character) + 1;
        bool duplicate = false;
        for (const auto& hit : flat) {
            if (hit.line == line && hit.column == column &&
                npide::path::EqualI(hit.file, path)) {
                duplicate = true;
                break;
            }
        }
        if (duplicate) continue;
        flat.push_back(FlatHit{path, line, column, "LSP 引用"});
        ++added;
    }
    if (added == 0) return;
    std::stable_sort(flat.begin(), flat.end(), [](const FlatHit& a, const FlatHit& b) {
        if (a.file != b.file) return a.file < b.file;
        if (a.line != b.line) return a.line < b.line;
        return a.column < b.column;
    });
    std::vector<SearchResultRow> rows;
    std::string currentFile;
    std::size_t fileCount = 0;
    for (const auto& hit : flat) {
        if (hit.file != currentFile) {
            currentFile = hit.file;
            ++fileCount;
            SearchResultRow header;
            header.file = currentFile;
            header.fileHeader = true;
            rows.push_back(std::move(header));
        }
        SearchResultRow row;
        row.file = hit.file;
        row.line = hit.line;
        row.column = hit.column;
        row.preview = hit.preview;
        rows.push_back(std::move(row));
    }
    buildPanel_.setSearchResults(std::move(rows));
    setTransientMessage("已找到 " + std::to_string(flat.size()) + " 处引用（" +
                        std::to_string(fileCount) + " 个文件，含 LSP 跨工程结果）");
    (void)word;
    invalidateAll();
}

void MainWindow::openDocumentAt(const std::filesystem::path& file, Position position) {
    // v1.2.0 T2.3 (3): every explicit jump enters the Alt+Left/Right history.
    // v1.3.0 T2.5 (XREF-R8-01 / BR-64): push the *source* point before the jump
    // and the *landed destination* after it. Back/forward only move the cursor
    // inside the recorded list, so the first Alt+Left reacts immediately and an
    // A -> B -> C round trip never skips B nor loses C.
    if (!navigating_) pushNavigationHistory();
    const int existing = findTabForPath(file);
    if (existing >= 0) {
        activateTab(existing);
    } else {
        openFile(file, position, FileOpenSource::Internal);
    }
    editor_.gotoPosition(position, false);
    editor_.ensureCaretVisible();
    invalidateEditor();
    if (!navigating_) pushNavigationHistory();
}

void MainWindow::openLocation(const std::string& file, int line, int column) {
    if (file.empty()) return;
    std::filesystem::path path(Utf8ToWide(file));
    std::error_code ec;
    if (path.is_relative() && !workspaceRoot_.empty()) path = workspaceRoot_ / path;
    if (!std::filesystem::exists(path, ec)) {
        setTransientMessage("找不到文件: " + file);
        return;
    }
    const Position position{static_cast<Size>(std::max(0, line - 1)),
                            static_cast<Size>(std::max(0, column - 1))};
    openDocumentAt(path, position);
}

void MainWindow::navigateBack() {
    // v1.3.0 T2.5 (XREF-R8-01 / BR-64): shared pure stack semantics. The old
    // `navigationIndex_ == 0` guard blocked the first Alt+Left after a jump; the
    // double-entry history now makes that press land on the recorded origin.
    const auto entry = NavigationHistoryBack(navigationHistory_, navigationIndex_);
    if (!entry.has_value()) return;
    navigating_ = true;
    openDocumentAt(PathFromUtf8(entry->first), entry->second);
    navigating_ = false;
}

void MainWindow::navigateForward() {
    const auto entry = NavigationHistoryForward(navigationHistory_, navigationIndex_);
    if (!entry.has_value()) return;
    navigating_ = true;
    openDocumentAt(PathFromUtf8(entry->first), entry->second);
    navigating_ = false;
}

// ---------------------------------------------------------------- editor callbacks

void MainWindow::onEditorDocumentEdited() {
    if (suppressEditorCallbacks_) return;
    updateTabStrip();
    updateWindowTitle();
    scheduleDraftSave();
    TabState* tab = activeTab();
    if (tab != nullptr && tab->document) {
        if (services_->lsp != nullptr && !tab->document->isUntitled()) {
            services_->lsp->notifyDocumentChanged(tab->document->path());
        }
        // v1.2.0 T0.3 (4): the whole-file index update is debounced by 180 ms
        // and runs on the ThreadPool, never synchronously on the UI thread.
        scheduleWorkspaceIndexUpdate();
        if (tab->analyzer != nullptr) {
            queueUiTask([this]() { publishSyntaxDiagnostics(); });
        }
    }
    // v1.2.0 T2.1/T0.4: refresh the same-symbol highlight and the semantic
    // token overlay after typing stops (both debounced internally).
    scheduleSymbolHighlight();
    scheduleSemanticTokens();
    if (breadcrumbTimer_ == 0 && hwnd_ != nullptr) {
        breadcrumbTimer_ = ::SetTimer(hwnd_, kTimerBreadcrumb, limits::kBreadcrumbDebounceMs, nullptr);
    }
}

bool MainWindow::isMemberAccessContext() const {
    const TabState* tab = nullptr;
    if (activeTab_ >= 0 && activeTab_ < static_cast<int>(tabs_.size())) {
        tab = &tabs_[static_cast<std::size_t>(activeTab_)];
    }
    if (tab == nullptr || !tab->document) return false;
    const std::string& text = tab->document->buffer().text();
    const Size offset = editor_.caretOffset();
    // v1.3.0 T2.5 (XREF-R8-01 / BR-64): shared helper also understands `->`.
    return IsMemberAccessContext(text, offset);
}

void MainWindow::onEditorCaretChanged() {
    if (suppressEditorCallbacks_) return;
    updateStatusBar();
    if (breadcrumbTimer_ == 0 && hwnd_ != nullptr) {
        breadcrumbTimer_ = ::SetTimer(hwnd_, kTimerBreadcrumb, limits::kBreadcrumbDebounceMs, nullptr);
        breadcrumbPending_ = true;
    }
    if (intelliSense_.visible() && !isMemberAccessContext()) hideCompletion();
    // v1.2.0 T2.1 (1): 120 ms debounced same-symbol read/write highlight.
    scheduleSymbolHighlight();
}

void MainWindow::onEditorSelectionChanged() { updateStatusBar(); }

void MainWindow::onEditorScrollChanged() { /* paint already covers status */ }

void MainWindow::onEditorContextMenu(PointF clientPoint, bool fromKeyboard) {
    // GUI-TAB-02: theme-drawn editor context menu (no native white popup).
    POINT anchor{static_cast<LONG>(std::lround(clientPoint.x * scale())),
                 static_cast<LONG>(std::lround(clientPoint.y * scale()))};
    ::ClientToScreen(hwnd_, &anchor);
    if (fromKeyboard) {
        // Keyboard-invoked menus appear at the caret instead of the mouse point.
        const POINT caret = editor_.compositionCaretPoint();
        anchor = caret;
        ::ClientToScreen(hwnd_, &anchor);
    }
    std::vector<ThemedMenuItem> items;
    items.push_back(ThemedMenuItem{L"撤销", L"Ctrl+Z", 1, false, false,
                                   commands_.canExecute(Command::Undo)});
    items.push_back(ThemedMenuItem{L"重做", L"Ctrl+Y", 2, false, false,
                                   commands_.canExecute(Command::Redo)});
    items.push_back(ThemedMenuItem{L"", L"", 0, true});
    items.push_back(ThemedMenuItem{L"剪切", L"Ctrl+X", 3});
    items.push_back(ThemedMenuItem{L"复制", L"Ctrl+C", 4});
    items.push_back(ThemedMenuItem{L"粘贴", L"Ctrl+V", 5});
    items.push_back(ThemedMenuItem{L"全选", L"Ctrl+A", 6});
    items.push_back(ThemedMenuItem{L"", L"", 0, true});
    items.push_back(ThemedMenuItem{L"快速修复…", L"Ctrl+.", 7});
    items.push_back(ThemedMenuItem{L"", L"", 0, true});
    items.push_back(ThemedMenuItem{L"转到定义", L"F12", 8});
    items.push_back(ThemedMenuItem{L"预览定义", L"Alt+F12", 10});
    items.push_back(ThemedMenuItem{L"查找所有引用", L"Shift+F12", 11});
    items.push_back(ThemedMenuItem{L"在文件夹中查找…", L"Ctrl+Shift+F", 9});
    const UINT selected = showThemedMenu(
        std::move(items), anchor, false,
        fromKeyboard ? ThemedPopupMenu::OpenTrigger::Keyboard
                     : ThemedPopupMenu::OpenTrigger::RightClick);
    switch (selected) {
        case 1: commands_.execute(Command::Undo); break;
        case 2: commands_.execute(Command::Redo); break;
        case 3: commands_.execute(Command::Cut); break;
        case 4: commands_.execute(Command::Copy); break;
        case 5: commands_.execute(Command::Paste); break;
        case 6: commands_.execute(Command::SelectAll); break;
        case 7: commands_.execute(Command::QuickFix); break;
        case 8: commands_.execute(Command::GoToDefinition); break;
        case 9: commands_.execute(Command::WorkspaceSearch); break;
        case 10: peekDefinition(); break;
        case 11: commands_.execute(Command::FindReferences); break;
        default: break;
    }
}

// ---------------------------------------------------------------- settings / layout

void MainWindow::applyHotReloadedSettings() {
    if (services_ == nullptr || services_->config == nullptr) return;
    std::string error;
    if (!services_->config->load(&error)) {
        // Keep the previous settings and never overwrite the broken file.
        configReloadFailed_ = true;
        setTransientMessage("配置 JSON 解析失败，已保留当前设置: " + error);
        return;
    }
    configReloadFailed_ = false;
    services_->settings = AppSettings::FromConfig(*services_->config);
    // v1.4.0 (UI-R9-01): a hot-reloaded config may change keybindings; re-apply
    // the overrides, refresh the open shortcut map and rebuild the menu labels.
    // v1.4.1 (UI-R10-01 / BR-90): a hot-reloaded config must be able to *remove*
    // a custom binding again. installOverrides() only adds/overwrites entries, so
    // restore the built-in defaults first; an explicit empty override (unbind)
    // still survives because installOverrides applies it afterwards.
    commands_.restoreDefaultShortcuts();
    commands_.installOverrides(services_->settings.keybindings);
    if (shortcutDialog_) shortcutDialog_->requestRefresh();
    buildMenus();
    // FUNC-R5-04: full live re-apply, including the named theme / code theme /
    // overlay scrollbars / persisted splitter sizes and the embedded settings tab.
    const std::string themeName = services_->config->getString("appearance.themeName", "");
    theme_.setCodeTheme(services_->settings.codeTheme);
    if (themeName.empty() || !theme_.setThemeByName(themeName)) {
        theme_.setMode(services_->settings.theme);
    }
    applyTheme();
    fonts_.updateSettings(services_->settings.editor);
    editor_.setSettings(services_->settings.editor);
    editor_.setOverlayScrollbars(services_->settings.overlayScrollbars);
    sidebarWidthDip_ = services_->settings.sidebarWidth;
    panelHeightDip_ = services_->settings.panelHeight;
    if (settingsTab_ != nullptr) settingsTab_->setSettings(services_->settings, themeName);
    breadcrumbVisible_ = services_->settings.showBreadcrumb;
    sidebarVisible_ = services_->settings.showFileTree;
    if (sidebarVisible_) ensureFileTreeLoaded();
    restoreWindowPlacement();
    updateStatusBar();
    refreshToolchainCapsule();
    // v1.2.0 T0.3 (4): app.enableLsp / app.enableWorkspaceIndex apply live.
    applyIntelligenceToggles();
    relayoutAndPaint();
    setTransientMessage("设置已热重载");
}

POINT MainWindow::statusRegionAnchor(int region) const {
    RectF segment;
    float leftDip = statusRect_.left + 8.0f;
    if (statusBar_.regionRect(region, &segment)) leftDip = segment.left;
    POINT anchor{static_cast<LONG>(std::lround(leftDip * scale())),
                 static_cast<LONG>(std::lround(statusRect_.top * scale()))};
    ::ClientToScreen(hwnd_, &anchor);
    // Keep the menu inside the monitor work area (UI-R4-01).
    const HMONITOR monitor = ::MonitorFromPoint(anchor, MONITOR_DEFAULTTONEAREST);
    MONITORINFO info{};
    info.cbSize = sizeof(info);
    if (monitor != nullptr && ::GetMonitorInfoW(monitor, &info) != FALSE) {
        const LONG minX = info.rcWork.left + 4;
        const LONG maxX = std::max<LONG>(minX, info.rcWork.right - 40);
        anchor.x = std::clamp(anchor.x, minX, maxX);
        anchor.y = std::clamp(anchor.y, info.rcWork.top + 24, info.rcWork.bottom - 2);
    }
    return anchor;
}

std::string MainWindow::defaultBuildFlags(bool debugPreset) const {
    CompilerFamily family = CompilerFamily::Msvc;
    if (toolchainSnapshot_ != nullptr) {
        const ToolchainInfo* active = nullptr;
        if (!activeToolchainId_.empty()) active = toolchainSnapshot_->findById(activeToolchainId_);
        if (active == nullptr && !toolchainSnapshot_->toolchains.empty()) {
            active = &toolchainSnapshot_->toolchains.front();
        }
        if (active != nullptr) family = active->family;
    }
    switch (family) {
        case CompilerFamily::Gcc:
        case CompilerFamily::Clang:
            return debugPreset ? "-g -O0" : "-O2 -DNDEBUG";
        case CompilerFamily::Msvc:
        case CompilerFamily::None:
        case CompilerFamily::Lua:
            break;
    }
    return debugPreset ? "/Od /Zi /utf-8" : "/O2 /utf-8 /DNDEBUG";
}

std::shared_ptr<ToolchainSnapshot> MainWindow::mergeManualToolchains(
    std::shared_ptr<const ToolchainSnapshot> base) const {
    auto merged = std::make_shared<ToolchainSnapshot>();
    if (base != nullptr) *merged = *base;
    if (services_ != nullptr && services_->buildManager != nullptr) {
        for (const ToolchainInfo& manual : services_->buildManager->manualToolchains()) {
            bool present = false;
            for (const ToolchainInfo& existing : merged->toolchains) {
                if (existing.id == manual.id) {
                    present = true;
                    break;
                }
            }
            if (!present) merged->toolchains.push_back(manual);
        }
    }
    return merged;
}

void MainWindow::applyToolchainProfile() {
    if (profileApplied_ || options_.profile.empty()) return;
    profileApplied_ = true;
    if (toolchainSnapshot_ == nullptr || toolchainSnapshot_->toolchains.empty()) {
        setTransientMessage("--profile 无法生效：尚未探测到任何工具链");
        return;
    }
    const std::string wanted = str::ToLowerAscii(options_.profile);
    const ToolchainInfo* match = nullptr;
    for (const auto& info : toolchainSnapshot_->toolchains) {
        if (str::EqualsI(info.id, options_.profile)) {
            match = &info;
            break;
        }
    }
    if (match == nullptr) {
        for (const auto& info : toolchainSnapshot_->toolchains) {
            if (str::ContainsI(str::ToLowerAscii(info.name), wanted) ||
                str::ContainsI(str::ToLowerAscii(ToString(info.kind)), wanted)) {
                match = &info;
                break;
            }
        }
    }
    if (match == nullptr) {
        std::string available;
        for (std::size_t i = 0; i < toolchainSnapshot_->toolchains.size() && i < 5; ++i) {
            if (!available.empty()) available += "、";
            available += toolchainSnapshot_->toolchains[i].name;
        }
        setTransientMessage("未找到 --profile 指定的工具链: " + options_.profile +
                            "；可用: " + available);
        return;
    }
    activeToolchainId_ = match->id;
    if (services_->buildManager != nullptr) {
        services_->buildManager->setActiveToolchainId(activeToolchainId_);
    }
    services_->settings.toolchainActiveId = activeToolchainId_;
    saveSettings();
    refreshToolchainCapsule();
    setTransientMessage("已按 --profile 切换到工具链: " + match->name);
}

// ---------------------------------------------------------------- dialogs

void MainWindow::showAbout() {
    // v1.1.0 U3.5: self-drawn about card instead of a native MessageBox.
    ShowAboutCard(hwnd_, NPIDE_VERSION_STRING);
}

void MainWindow::showShortcuts() {
    // v1.3.0 T1.3 (UX-R8-03 / BR-59): the old static "36-line" text card is gone;
    // the Help menu / F1 entry now opens the interactive ShortcutMapDialog
    // (implemented by the ui-keys work package in MainWindowShortcutWiring.cpp).
    openShortcutMapDialog();
}


// ---------------------------------------------------------------- v1.2.0 xref surface

void MainWindow::pushNavigationHistory() {
    if (navigating_) return;
    TabState* tab = activeTab();
    if (tab == nullptr || !tab->document || tab->document->isUntitled()) return;
    const std::string file = npide::path::PathToUtf8(tab->document->path());
    if (file.empty()) return;
    // v1.3.0 T2.5 (XREF-R8-01 / BR-64): shared, unit-tested stack semantics
    // (truncate forward branch, no duplicate of the current entry, 100 cap).
    NavigationHistoryPush(navigationHistory_, navigationIndex_, file, editor_.caret().position);
}

void MainWindow::scheduleSymbolHighlight() {
    if (hwnd_ == nullptr) return;
    if (symbolTimer_ == 0) {
        symbolTimer_ = ::SetTimer(hwnd_, kTimerSymbolHighlight, kSymbolHighlightDebounceMs, nullptr);
    }
}

void MainWindow::refreshSymbolHighlightNow() {
    symbolTimer_ = 0;
    TabState* tab = activeTab();
    if (tab == nullptr || !tab->document) {
        editor_.clearSymbolHighlights();
        return;
    }
    // Same-symbol highlighting is a local (no-LSP) affordance and stays active
    // even when the workspace index / LSP switches are off.
    editor_.refreshSymbolHighlights();
    invalidateEditor();
}

void MainWindow::requestHoverCardFor(const std::string& word, PointF anchor) {
    if (word.empty()) return;
    // Moving inside one identifier fires this on every WM_MOUSEMOVE; the card
    // and the LSP request are computed once per hovered word.
    if (word == hoverRequestedWord_ && editor_.symbolHoverCardVisible()) return;
    hoverRequestedWord_ = word;
    const std::uint64_t generation = ++hoverGeneration_;
    SymbolHoverCard card;
    card.visible = true;
    card.title = word;
    std::string definitionFile;
    int definitionLine = -1;
    TabState* tab = activeTab();
    const bool activeDocumentKnown =
        tab != nullptr && tab->document != nullptr && !tab->document->isUntitled();
    if (services_->symbolIndex != nullptr) {
        const auto definitions = services_->symbolIndex->findDefinitions(word);
        const auto references = services_->symbolIndex->findReferences(word);
        if (!definitions.empty()) {
            const SymbolRecord& definition = definitions.front();
            definitionFile = definition.file;
            definitionLine = static_cast<int>(definition.range.start.line);
            std::string prototype;
            if (activeDocumentKnown &&
                npide::path::EqualI(npide::path::PathToUtf8(tab->document->path()),
                                    definition.file)) {
                prototype = ExtractSignatureFromLine(
                    LineFromText(tab->document->buffer().text(), definitionLine));
            } else {
                std::vector<std::string> lines;
                int highlight = 0;
                if (ReadPreviewLines(PathFromUtf8(definition.file), definitionLine, 0, 0, &lines,
                                     &highlight) &&
                    !lines.empty()) {
                    prototype = ExtractSignatureFromLine(lines.front());
                }
            }
            if (!prototype.empty()) card.title = prototype;
            card.kind = word;
            if (!definition.kind.empty()) card.kind += " · " + definition.kind;
            if (!definition.container.empty()) card.kind += " · " + definition.container;
            card.detail = ShortPathLabel(definition.file) + ":" +
                          std::to_string(definitionLine + 1);
            if (definitions.size() > 1) {
                card.detail += "（另有 " + std::to_string(definitions.size() - 1) + " 处定义）";
            }
            card.footer = std::to_string(references.size()) +
                          " 处引用 · Ctrl+Click 跳转 · Alt+F12 预览";
        } else if (!references.empty()) {
            definitionFile = references.front().file;
            definitionLine = static_cast<int>(references.front().range.start.line);
            card.kind = word + " · " + references.front().kind;
            card.detail = "引用: " + ShortPathLabel(definitionFile) + ":" +
                          std::to_string(definitionLine + 1);
            card.footer = std::to_string(references.size()) + " 处引用 · Shift+F12 查看全部";
        }
    }
    if (card.kind.empty() && definitionFile.empty()) {
        card.kind = "符号";
        card.detail = "工程索引中未找到该符号（索引构建中、未信任工作区或纯文本文件）";
    }
    editor_.setSymbolHoverCard(card);
    invalidateEditor();
    // v1.2.0 T2.1 (2): an LSP hover response overrides the local card when a
    // server is available (dual-source: LSP first, then index/resolver).
    if (services_->lsp != nullptr && !options_.safeMode && services_->settings.enableLsp &&
        activeDocumentKnown) {
        const Size offset = std::min(editor_.offsetAt(anchor), tab->document->length());
        services_->lsp->requestHover(tab->document->path(), offset,
                                     [this, generation](LspHover hover) {
                                         queueUiTask([this, generation, hover]() {
                                             if (generation != hoverGeneration_) return;
                                             if (!hover.valid || hover.markdown.empty()) return;
                                             SymbolHoverCard lspCard;
                                             lspCard.visible = true;
                                             SplitHoverMarkdown(hover.markdown, &lspCard.title,
                                                                &lspCard.detail);
                                             lspCard.kind = "LSP 悬停";
                                             lspCard.footer =
                                                 "Ctrl+Click 跳转 · Alt+F12 预览";
                                             editor_.setSymbolHoverCard(lspCard);
                                             invalidateEditor();
                                         });
                                     });
    }
}

void MainWindow::clearHoverCard() {
    ++hoverGeneration_;
    hoverRequestedWord_.clear();
    editor_.clearSymbolHoverCard();
    invalidateEditor();
}

void MainWindow::onEditorSignatureHelpRequested(Size offset) {
    TabState* tab = activeTab();
    if (tab == nullptr || !tab->document) return;
    const std::string text = tab->document->buffer().text();
    if (offset == 0 || offset > text.size()) return;
    // v1.3.0 T2.5 (XREF-R8-01 / BR-64): find the innermost still-unclosed '(' by
    // scanning left across arguments and nested calls (string/comment aware) and
    // count the top-level ',' after it. The v1.2.0 code demanded that the byte
    // right before the caret was '(' and returned early on every other keystroke,
    // so typing ',' never moved activeParameter to the 2nd/3rd argument.
    const SignatureScan scan = ScanSignatureContext(text, offset);
    if (!scan.found) return;
    const std::string callee =
        text.substr(scan.calleeStart, scan.calleeEnd - scan.calleeStart);
    if (callee.empty()) return;
    // v1.2.0 T2.2 (1): local prototype signature card. The LSP
    // textDocument/signatureHelp path is requested through LspManager once the
    // intelligence layer exposes it; this local path never blocks typing.
    SignatureCard card;
    card.visible = true;
    card.header = callee + "(...)";
    card.source = "静态原型";
    if (services_->symbolIndex != nullptr) {
        for (const auto& definition : services_->symbolIndex->findDefinitions(callee)) {
            std::string prototype;
            std::vector<std::string> lines;
            int highlight = 0;
            if (tab->document &&
                npide::path::EqualI(npide::path::PathToUtf8(tab->document->path()),
                                    definition.file)) {
                prototype = ExtractSignatureFromLine(
                    LineFromText(text, static_cast<int>(definition.range.start.line)));
            } else if (ReadPreviewLines(PathFromUtf8(definition.file),
                                        static_cast<int>(definition.range.start.line), 0, 0,
                                        &lines, &highlight) &&
                       !lines.empty()) {
                prototype = ExtractSignatureFromLine(lines.front());
            }
            if (prototype.find('(') == std::string::npos) continue;
            card.header = prototype;
            card.parameters = SplitParameters(prototype);
            card.source = "静态原型 · " + ShortPathLabel(definition.file);
            break;
        }
    }
    card.activeParameter = scan.activeParameter;
    if (!card.parameters.empty() && card.activeParameter >= card.parameters.size()) {
        card.activeParameter = card.parameters.size() - 1;
    }
    editor_.showSignatureCard(std::move(card));
    invalidateEditor();
    // v1.2.0 T2.2 (1): an LSP textDocument/signatureHelp answer overrides the
    // static prototype card when a server is running (never blocks typing).
    if (services_->lsp != nullptr && !options_.safeMode && services_->settings.enableLsp &&
        !tab->document->isUntitled()) {
        const std::uint64_t generation = ++signatureGeneration_;
        const std::filesystem::path file = tab->document->path();
        services_->lsp->requestSignatureHelp(
            file, offset, [this, generation](SignatureHelp help) {
                queueUiTask([this, generation, help]() {
                    if (generation != signatureGeneration_ || !help.valid) return;
                    if (!editor_.signatureCardVisible()) return;  // user dismissed it
                    if (help.signatureLabels.empty()) return;
                    SignatureCard lspCard;
                    lspCard.visible = true;
                    const std::size_t index =
                        std::min(help.activeSignature, help.signatureLabels.size() - 1);
                    lspCard.header = help.signatureLabels[index];
                    lspCard.parameters = SplitParameters(lspCard.header);
                    lspCard.activeParameter = help.activeParameter;
                    if (!lspCard.parameters.empty() &&
                        lspCard.activeParameter >= lspCard.parameters.size()) {
                        lspCard.activeParameter = lspCard.parameters.size() - 1;
                    }
                    lspCard.source = "LSP";
                    editor_.showSignatureCard(std::move(lspCard));
                    invalidateEditor();
                });
            });
    }
}

void MainWindow::onEditorCodeLensActivated(Size offset) {
    TabState* tab = activeTab();
    if (tab == nullptr || !tab->document) return;
    editor_.setCaretOffset(std::min(offset, tab->document->length()), false);
    findReferences();
}

void MainWindow::rebuildCodeLens() {
    std::vector<CodeLensEntry> entries;
    TabState* tab = activeTab();
    if (tab != nullptr && tab->document && services_->symbolIndex != nullptr &&
        !tab->document->isUntitled() && services_->settings.enableWorkspaceIndex) {
        const std::string file = npide::path::PathToUtf8(tab->document->path());
        if (!file.empty()) {
            std::size_t examined = 0;
            for (const auto& symbol : services_->symbolIndex->outlineFor(file)) {
                if (entries.size() >= 80 || examined >= 240) break;
                ++examined;
                if (symbol.name.empty()) continue;
                if (symbol.kind != "function" && symbol.kind != "method" &&
                    symbol.kind != "class" && symbol.kind != "struct") {
                    continue;
                }
                const std::size_t referenceCount =
                    services_->symbolIndex->findReferences(symbol.name).size();
                if (referenceCount == 0) continue;
                CodeLensEntry entry;
                entry.line = symbol.range.start.line;
                entry.offset = tab->document->buffer().offsetAt(symbol.range.start);
                entry.text = std::to_string(referenceCount) + " refs";
                bool duplicateLine = false;
                for (const auto& existing : entries) {
                    if (existing.line == entry.line) {
                        duplicateLine = true;
                        break;
                    }
                }
                if (!duplicateLine) entries.push_back(std::move(entry));
            }
        }
    }
    editor_.setCodeLensEntries(std::move(entries));
    invalidateEditor();
}

void MainWindow::peekDefinition() {
    TabState* tab = activeTab();
    if (tab == nullptr || !tab->document) return;
    const std::string word = editor_.wordAtCaret();
    if (word.empty()) {
        setTransientMessage("光标处没有可预览的符号");
        return;
    }
    if (services_->symbolIndex != nullptr) {
        const auto definitions = services_->symbolIndex->findDefinitions(word);
        if (!definitions.empty()) {
            const SymbolRecord& definition = definitions.front();
            showPeekPreviewFor(definition.file, static_cast<int>(definition.range.start.line) + 1);
            return;
        }
    }
    if (services_->lsp != nullptr && !options_.safeMode && services_->settings.enableLsp &&
        !tab->document->isUntitled()) {
        const std::filesystem::path file = tab->document->path();
        const Size offset = tab->document->buffer().offsetAt(editor_.caret().position);
        services_->lsp->requestDefinition(
            file, offset, [this](std::vector<LspLocation> locations) {
                queueUiTask([this, locations]() {
                    if (locations.empty()) {
                        setTransientMessage("未找到可预览的定义");
                        return;
                    }
                    const std::string path = npide::path::UriToPath(locations.front().uri);
                    showPeekPreviewFor(path,
                                       static_cast<int>(locations.front().range.start.line) + 1);
                });
            });
        return;
    }
    setTransientMessage("未找到可预览的定义: " + word);
}

void MainWindow::showPeekPreviewFor(const std::string& file, int line) {
    if (file.empty() || line <= 0) return;
    PeekPreview preview;
    preview.title = ShortPathLabel(file) + ":" + std::to_string(line);
    TabState* tab = activeTab();
    const bool sameDocument =
        tab != nullptr && tab->document != nullptr && !tab->document->isUntitled() &&
        npide::path::EqualI(npide::path::PathToUtf8(tab->document->path()), file);
    const auto appendLine = [&preview](int lineNumber, const std::string& text) {
        std::string padded = std::to_string(lineNumber);
        while (padded.size() < 5) padded.insert(padded.begin(), ' ');
        preview.lines.push_back(padded + " | " + text);
    };
    if (sameDocument) {
        const std::vector<std::string> lines = TextLines(tab->document->buffer().text());
        if (lines.empty()) return;
        const int index = std::clamp(line - 1, 0, static_cast<int>(lines.size()) - 1);
        const int first = std::max(0, index - 10);
        const int last = std::min(static_cast<int>(lines.size()) - 1, index + 10);
        for (int i = first; i <= last; ++i) {
            appendLine(i + 1, lines[static_cast<std::size_t>(i)]);
        }
        preview.highlightLine = index - first;
    } else {
        std::vector<std::string> lines;
        int highlight = 0;
        if (!ReadPreviewLines(PathFromUtf8(file), line - 1, 10, 10, &lines, &highlight)) {
            setTransientMessage("无法读取文件预览: " + file);
            return;
        }
        const int first = line - highlight;
        for (std::size_t i = 0; i < lines.size(); ++i) {
            appendLine(first + static_cast<int>(i), lines[i]);
        }
        preview.highlightLine = highlight;
    }
    preview.visible = true;
    editor_.showPeekPreview(std::move(preview));
    invalidateEditor();
}

void MainWindow::scheduleWorkspaceIndexUpdate() {
    if (hwnd_ == nullptr) return;
    pendingIndexDirty_ = true;
    if (indexTimer_ == 0) {
        indexTimer_ = ::SetTimer(hwnd_, kTimerIndexUpdate, kIndexUpdateDebounceMs, nullptr);
    }
}

void MainWindow::flushWorkspaceIndexUpdate() {
    indexTimer_ = 0;
    pendingIndexDirty_ = false;
    TabState* tab = activeTab();
    if (tab == nullptr || !tab->document || tab->document->isUntitled()) return;
    if (services_->symbolIndex == nullptr || !services_->settings.enableWorkspaceIndex) return;
    const std::shared_ptr<const std::string> snapshot = tab->document->snapshot();
    if (!snapshot) return;
    const std::filesystem::path path = tab->document->path();
    const LanguageId language = tab->document->language();
    if (services_->pool != nullptr) {
        // Background update; the index serialises access with its own mutex.
        services_->pool->post(
            [this, path, language, snapshot]() {
                if (services_->symbolIndex == nullptr) return;
                services_->symbolIndex->updateFile(path, *snapshot, language);
                queueUiTask([this]() {
                    if (!pendingIndexDirty_) rebuildCodeLens();
                });
            },
            true);
    } else {
        services_->symbolIndex->updateFile(path, *snapshot, language);
        rebuildCodeLens();
    }
}

void MainWindow::scheduleSemanticTokens() {
    if (hwnd_ == nullptr) return;
    if (semanticTimer_ == 0) {
        semanticTimer_ =
            ::SetTimer(hwnd_, kTimerSemanticTokens, kSemanticTokenDebounceMs, nullptr);
    }
}

void MainWindow::requestSemanticTokensNow() {
    semanticTimer_ = 0;
    TabState* tab = activeTab();
    if (tab == nullptr || !tab->document || tab->document->isUntitled()) {
        editor_.clearSemanticOverlay();
        return;
    }
    if (services_->lsp == nullptr || options_.safeMode || !services_->settings.enableLsp) {
        editor_.clearSemanticOverlay();
        return;
    }
    const std::uint64_t generation = ++semanticGeneration_;
    services_->lsp->requestSemanticTokens(
        tab->document->path(),
        [this, generation](std::vector<LspSemanticToken> tokens) {
            queueUiTask([this, generation, tokens = std::move(tokens)]() {
                // Generation guard: a newer edit/request invalidates this reply.
                if (generation != semanticGeneration_) return;
                TabState* current = activeTab();
                if (current == nullptr || !current->document) return;
                const std::string text = current->document->buffer().text();
                std::vector<EditorViewport::SemanticOverlaySpan> spans;
                spans.reserve(tokens.size());
                Size line = 0;
                std::size_t lineStart = 0;
                for (const auto& token : tokens) {
                    const Size targetLine = static_cast<Size>(token.line);
                    // Walk to the requested line (tokens arrive in order).
                    while (line < targetLine) {
                        const std::size_t newline = text.find('\n', lineStart);
                        if (newline == std::string::npos) break;
                        lineStart = newline + 1;
                        ++line;
                    }
                    if (line != targetLine) continue;
                    const std::size_t lineEnd = text.find('\n', lineStart);
                    const std::string_view lineText(
                        text.data() + lineStart,
                        (lineEnd == std::string::npos ? text.size() : lineEnd) - lineStart);
                    EditorViewport::SemanticOverlaySpan span;
                    span.line = targetLine;
                    span.startColumn =
                        Utf16ColumnToUtf8Column(lineText, std::min(token.startChar, lineText.size()));
                    span.endColumn = Utf16ColumnToUtf8Column(
                        lineText, std::min(token.startChar + token.length, lineText.size()));
                    if (span.endColumn <= span.startColumn) continue;
                    span.style = static_cast<std::uint8_t>(StyleForLspTokenType(token.tokenType));
                    if (span.style == static_cast<std::uint8_t>(StyleId::Plain)) continue;
                    spans.push_back(span);
                }
                editor_.setSemanticOverlay(std::move(spans));
                invalidateEditor();
            });
        });
}

void MainWindow::applyPreferredDependencyFiles() {
    if (services_ == nullptr) return;
    if (services_->dependencyResolver != nullptr && !workspaceRoot_.empty() &&
        !npide::path::EqualI(npide::path::PathToUtf8(resolverConfiguredRoot_),
                             npide::path::PathToUtf8(workspaceRoot_))) {
        // Project-wide scan is one-shot per workspace root (it walks the
        // filesystem); tab switches only refresh the per-document includes.
        resolverConfiguredRoot_ = workspaceRoot_;
        const ProjectInfo info = ProjectRootSniffer::sniff(workspaceRoot_, {});
        services_->dependencyResolver->setProjectInfo(info);
        services_->dependencyResolver->scanProjectIncludeDirectories(workspaceRoot_);
        const ToolchainInfo* toolchain = activeToolchainInfo();
        if (toolchain != nullptr && toolchain->trust != TrustLevel::L3Untrusted) {
            services_->dependencyResolver->setToolchainContext(
                toolchain->includeDirectories, toolchain->preprocessorDefines,
                toolchain->standardVersion, toolchain->standardVersion, "");
        }
    }
    std::vector<std::string> preferred;
    TabState* tab = activeTab();
    if (services_->dependencyResolver != nullptr && tab != nullptr && tab->document &&
        !tab->document->isUntitled()) {
        const std::shared_ptr<const std::string> snapshot = tab->document->snapshot();
        if (snapshot) {
            for (const auto& include : services_->dependencyResolver->scanIncludes(*snapshot)) {
                const auto resolved =
                    services_->dependencyResolver->resolveInclude(include, tab->document->path());
                if (resolved.has_value()) {
                    preferred.push_back(npide::path::PathToUtf8(*resolved));
                }
            }
            for (const auto& module : services_->dependencyResolver->scanLuaModules(*snapshot)) {
                const auto resolved =
                    services_->dependencyResolver->resolveLuaModule(module.moduleName);
                if (resolved.has_value()) {
                    preferred.push_back(npide::path::PathToUtf8(*resolved));
                }
            }
        }
    }
    if (services_->symbolIndex != nullptr) {
        services_->symbolIndex->setPreferredFiles(std::move(preferred));
    }
}

void MainWindow::reopenLspDocuments() {
    if (services_ == nullptr || services_->lsp == nullptr || options_.safeMode) return;
    if (!services_->settings.enableLsp || !workspaceTrusted()) return;
    for (auto& tab : tabs_) {
        notifyLspDocumentOpen(tab);
    }
}

void MainWindow::ensureWorkspaceIndexStarted() {
    if (services_ == nullptr || services_->symbolIndex == nullptr || options_.safeMode) return;
    if (!services_->settings.enableWorkspaceIndex || !workspaceTrusted() ||
        workspaceRoot_.empty()) {
        return;
    }
    if (services_->symbolIndex->building()) return;
    if (npide::path::EqualI(npide::path::PathToUtf8(indexedWorkspaceRoot_),
                            npide::path::PathToUtf8(workspaceRoot_)) &&
        services_->symbolIndex->indexedFileCount() > 0) {
        return;
    }
    indexedWorkspaceRoot_ = workspaceRoot_;
    services_->symbolIndex->start(workspaceRoot_, true, {}, [this]() {
        queueUiTask([this]() { rebuildCodeLens(); });
    });
}

void MainWindow::applyIntelligenceToggles() {
    if (services_ == nullptr) return;
    const bool trusted = workspaceTrusted();
    if (services_->lsp != nullptr) {
        const bool enabled = services_->settings.enableLsp && trusted && !options_.safeMode;
        const bool wasEnabled = services_->lsp->enabled();
        services_->lsp->setEnabled(enabled);
        if (enabled && !wasEnabled) {
            lspOpenedFiles_.clear();
            reopenLspDocuments();
        }
    }
    if (services_->symbolIndex != nullptr) {
        const bool enabled = services_->settings.enableWorkspaceIndex && trusted &&
                             !workspaceRoot_.empty();
        if (enabled) {
            ensureWorkspaceIndexStarted();
        } else {
            services_->symbolIndex->stop();
            indexedWorkspaceRoot_.clear();
        }
    }
    rebuildCodeLens();
    refreshSymbolHighlightNow();
    invalidateAll();
}

}  // namespace npide::ui
