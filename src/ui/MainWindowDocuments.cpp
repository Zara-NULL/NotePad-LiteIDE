// SPDX-License-Identifier: MIT
// Document / tab lifecycle, session restore, draft WAL and external changes.
#include "ui/MainWindow.hpp"

#include <commdlg.h>
#include <shellapi.h>
#include <shlobj.h>
#include <windowsx.h>

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <iterator>
#include <string>

#include "ui/FileDialogs.hpp"

#include "core/Encoding.hpp"
#include "core/LanguageId.hpp"
#include "core/PathUtil.hpp"
#include "core/SessionManager.hpp"
#include "core/StringUtil.hpp"
#include "core/TextCodec.hpp"
#include "core/ThreadPool.hpp"
#include "editor/TextDocument.hpp"
#include "intelligence/AutoFixEngine.hpp"
#include "intelligence/DiagnosticBus.hpp"
#include "intelligence/DocumentAnalyzer.hpp"
#include "intelligence/LspManager.hpp"
#include "intelligence/ProjectRootSniffer.hpp"
#include "intelligence/WorkspaceSymbolIndex.hpp"
#include "platform/AtomicFileWriter.hpp"
#include "platform/FileWatcher.hpp"
#include "platform/KnownFolders.hpp"
#include "security/Limits.hpp"
#include "security/PathSanitizer.hpp"
#include "security/WorkspaceTrust.hpp"
#include "toolchain/BuildManager.hpp"

#pragma comment(lib, "comdlg32.lib")

namespace npide::ui {
namespace {

constexpr UINT_PTR kTimerDraft = 2;
const std::string kPathHintNewline(1, static_cast<char>(10));
constexpr UINT_PTR kTimerExternal = 3;

AutoFixSettings MakeAutoFixSettings(const EditorSettings& settings) {
    AutoFixSettings autoFix;
    autoFix.autoCloseBrackets = settings.autoCloseBrackets;
    autoFix.skipClosingChar = settings.autoCloseBrackets;
    autoFix.smartIndent = settings.smartIndent;
    autoFix.trimTrailingWhitespaceOnSave = settings.trimTrailingWhitespaceOnSave;
    autoFix.tabSize = settings.tabSize;
    autoFix.insertSpaces = settings.insertSpaces;
    autoFix.completeLuaBlocks = true;
    return autoFix;
}

AnalyzerOptions MakeAnalyzerOptions(bool largeFile) {
    AnalyzerOptions options;
    options.enableTreeSitter = !largeFile;
    options.enableBreadcrumbs = !largeFile;
    options.enableSyntaxDiagnostics = !largeFile;
    options.enableFolds = !largeFile;
    return options;
}

}  // namespace

// ---------------------------------------------------------------- tabs

void MainWindow::newDocument(const std::string& initialText) {
    int untitledIndex = 1;
    for (int i = 0; i < static_cast<int>(tabs_.size()); ++i) {
        const auto& document = tabs_[static_cast<std::size_t>(i)].document;
        if (document && document->isUntitled()) ++untitledIndex;
    }
    const std::string displayName = "未命名-" + std::to_string(untitledIndex);
    auto document = TextDocument::createUntitled(displayName, initialText);
    if (!document) return;
    TabState tab;
    tab.document = document;
    tab.autoFix = std::make_unique<AutoFixEngine>(MakeAutoFixSettings(services_->settings.editor));
    tab.analyzer = std::make_unique<DocumentAnalyzer>(services_->diagnostics,
                                                      MakeAnalyzerOptions(false));
    tab.analyzer->setDocument(document);
    tab.analyzer->setLanguage(document->language());
    tabs_.push_back(std::move(tab));
    activeTab_ = static_cast<int>(tabs_.size()) - 1;
    updateEditorForActiveTab();
    updateTabStrip();
    updateWindowTitle();
    updateStatusBar();
    relayoutAndPaint();
    if (initialText.empty()) ::SetFocus(hwnd_);
}

void MainWindow::openFile(const std::filesystem::path& path,
                          const std::optional<Position>& position) {
    const PathValidation validation = PathSanitizer::validateOpenPath(npide::path::PathToUtf8(path));
    if (!validation.valid) {
        std::string message = "无法打开路径: " + validation.reason;
        message += kPathHintNewline;
        message += "路径: " + npide::path::PathToUtf8(path);
        message += kPathHintNewline;
        message += "如果路径包含空格，请用双引号包裹整个路径。";
        ::MessageBoxW(hwnd_, Utf8ToWide(message).c_str(), L"NotePad-LiteIDE", MB_ICONWARNING);
        return;
    }
    const std::filesystem::path absolute = npide::path::AbsolutePath(std::filesystem::path(validation.normalized));
    const int existing = findTabForPath(absolute);
    if (existing >= 0) {
        activateTab(existing);
        if (position.has_value()) editor_.gotoPosition(*position, false);
        return;
    }
    std::string error;
    auto document = TextDocument::load(absolute, &error);
    if (!document) {
        std::string message = "打开文件失败: " + error;
        message += kPathHintNewline;
        message += "路径: " + npide::path::PathToUtf8(absolute);
        message += kPathHintNewline;
        message += "如果路径包含空格，请用双引号包裹整个路径。";
        ::MessageBoxW(hwnd_, Utf8ToWide(message).c_str(), L"NotePad-LiteIDE", MB_ICONERROR);
        return;
    }
    TabState tab;
    tab.document = document;
    tab.autoFix = std::make_unique<AutoFixEngine>(MakeAutoFixSettings(services_->settings.editor));
    const bool largeFile = document->length() > limits::kLargeFileBytes ||
                           document->lineCount() > limits::kLargeFileLines;
    tab.readOnlyLarge = largeFile;
    tab.analyzer =
        std::make_unique<DocumentAnalyzer>(services_->diagnostics, MakeAnalyzerOptions(largeFile));
    tab.analyzer->setDocument(document);
    tab.analyzer->setLanguage(document->language());
    tabs_.push_back(std::move(tab));
    activeTab_ = static_cast<int>(tabs_.size()) - 1;
    updateEditorForActiveTab();
    updateTabStrip();
    updateWindowTitle();
    updateRecentFiles(absolute);
    if (workspaceRoot_.empty()) scanProjectForFile(absolute);
    if (services_->fileWatcher != nullptr) {
        services_->fileWatcher->watchFile(absolute, [this](const FileWatcher::Event&) {
            queueUiTask([this]() { pollExternalChanges(); });
        });
    }
    if (services_->symbolIndex != nullptr && document->language() != LanguageId::PlainText) {
        const std::shared_ptr<const std::string> snapshot = document->snapshot();
        if (snapshot) {
            services_->symbolIndex->updateFile(absolute, *snapshot, document->language());
        }
    }
    if (position.has_value()) editor_.gotoPosition(*position, false);
    updateStatusBar();
    updateTrustBanner();
    relayoutAndPaint();
    ::SetFocus(hwnd_);
}

void MainWindow::openFolder(const std::filesystem::path& path) {
    const PathValidation validation = PathSanitizer::validateOpenPath(npide::path::PathToUtf8(path));
    if (!validation.valid) {
        ::MessageBoxW(hwnd_, Utf8ToWide("无法打开文件夹: " + validation.reason).c_str(),
                      L"NotePad-LiteIDE", MB_ICONWARNING);
        return;
    }
    workspaceRoot_ = std::filesystem::path(validation.normalized);
    projectScanned_ = true;
    ProjectInfo info = ProjectRootSniffer::sniff(workspaceRoot_, {});
    if (info.found) {
        workspaceRoot_ = info.root;
        projectBuildSystem_ = ToString(info.buildSystem);
    } else {
        projectBuildSystem_ = "Unknown";
    }
    sidebarVisible_ = true;
    const std::filesystem::path deferredRoot = workspaceRoot_;
    queueUiTask([this, deferredRoot]() {
        // R3.3 / BR-08: the workspace tree is materialised only when visible.
        if (!sidebarVisible_) return;
        fileTree_.setRoot(deferredRoot);
        fileTreeLoaded_ = true;
        relayoutAndPaint();
    });
    updateTrustBanner();
    const bool trusted = workspaceTrusted();
    if (services_->symbolIndex != nullptr && trusted) {
        services_->symbolIndex->start(workspaceRoot_, trusted, {}, {});
    }
    if (services_->lsp != nullptr && trusted && !options_.safeMode) {
        // LSP server discovery/launch is gated on workspace trust (SB-I01).
        services_->lsp->setEnabled(true);
    }
    updateStatusBar();
    relayoutAndPaint();
}

int MainWindow::findTabForPath(const std::filesystem::path& path) const {
    for (int i = 0; i < static_cast<int>(tabs_.size()); ++i) {
        const auto& document = tabs_[static_cast<std::size_t>(i)].document;
        if (!document || document->isUntitled()) continue;
        if (npide::path::EqualI(npide::path::PathToUtf8(document->path()),
                            npide::path::PathToUtf8(path))) {
            return i;
        }
    }
    return -1;
}

MainWindow::TabState* MainWindow::activeTab() {
    if (activeTab_ < 0 || activeTab_ >= static_cast<int>(tabs_.size())) return nullptr;
    return &tabs_[static_cast<std::size_t>(activeTab_)];
}

void MainWindow::activateTab(int index) {
    if (index < 0 || index >= static_cast<int>(tabs_.size())) return;
    storeActiveEditorState();
    const int previous = activeTab_;
    activeTab_ = index;
    if (previous != index && services_->lsp != nullptr) {
        TabState& tab = tabs_[static_cast<std::size_t>(index)];
        if (tab.document && !tab.document->isUntitled() && workspaceTrusted() &&
            !options_.safeMode) {
            if (services_->dependencyResolver != nullptr) {
                DependencyContext context;
                context.projectRoot = workspaceRoot_;
                context.buildSystem = projectBuildSystem_;
                services_->lsp->openDocument(tab.document, tab.document->language(), context,
                                             true);
            }
        }
    }
    updateEditorForActiveTab();
    updateTabStrip();
    updateWindowTitle();
    updateStatusBar();
    rebuildBreadcrumbs();
    relayoutAndPaint();
}

void MainWindow::storeActiveEditorState() {
    if (activeTab_ < 0 || activeTab_ >= static_cast<int>(tabs_.size())) return;
    TabState& tab = tabs_[static_cast<std::size_t>(activeTab_)];
    tab.caret = editor_.caret();
    tab.scrollY = editor_.scrollY();
}

void MainWindow::updateEditorForActiveTab() {
    suppressEditorCallbacks_ = true;
    if (activeTab_ < 0 || activeTab_ >= static_cast<int>(tabs_.size())) {
        editor_.setDocument(nullptr, nullptr);
        editor_.setReadOnly(true);
        suppressEditorCallbacks_ = false;
        return;
    }
    TabState& tab = tabs_[static_cast<std::size_t>(activeTab_)];
    EditorViewportContext context;
    context.d2d = &d2d_;
    context.fonts = &fonts_;
    context.theme = &theme_;
    context.icons = &icons_;
    context.ime = &imeBridge_;
    context.autoFix = tab.autoFix.get();
    context.diagnosticsProvider = [this]() { return activeDiagnostics(); };
    context.onCaretChanged = [this]() { onEditorCaretChanged(); };
    context.onSelectionChanged = [this]() { onEditorSelectionChanged(); };
    context.onDocumentEdited = [this]() { onEditorDocumentEdited(); };
    context.onScrollChanged = [this]() { onEditorScrollChanged(); };
    context.onZoomRequested = [this](int steps) { zoomBy(steps); };
    context.onCompletionRequested = [this](Size offset, bool explicitRequest) {
        onEditorCompletionRequested(offset, explicitRequest);
    };
    context.onCompositionChanged = [this]() { invalidateEditor(); };
    context.onContextMenuRequested = [this](PointF point, bool fromKeyboard) {
        onEditorContextMenu(point, fromKeyboard);
    };
    editor_.initialize(context);
    editor_.setSettings(services_->settings.editor);
    editor_.setDocument(tab.document, tab.analyzer.get());
    editor_.setReadOnly(tab.readOnlyLarge);
    editor_.setCaret(tab.caret);
    editor_.setScrollY(tab.scrollY);
    suppressEditorCallbacks_ = false;
    if (tab.analyzer) {
        tab.analyzer->setLanguage(tab.document ? tab.document->language() : LanguageId::PlainText);
    }
    notifyLspDocumentOpen(tab);
    breadcrumb_.clearSegments();
    rebuildBreadcrumbs();
}

void MainWindow::notifyLspDocumentOpen(TabState& tab) {
    if (services_ == nullptr || services_->lsp == nullptr || options_.safeMode) return;
    if (!tab.document || tab.document->isUntitled()) return;
    if (!workspaceTrusted()) return;
    const std::string file = npide::path::PathToUtf8(tab.document->path());
    if (file.empty() || lspOpenedFiles_.count(file) != 0) return;
    DependencyContext context;
    context.projectRoot = workspaceRoot_;
    context.buildSystem = projectBuildSystem_;
    if (toolchainSnapshot_ != nullptr) {
        const ToolchainInfo* info = nullptr;
        if (!activeToolchainId_.empty()) info = toolchainSnapshot_->findById(activeToolchainId_);
        if (info == nullptr && !toolchainSnapshot_->toolchains.empty()) {
            info = &toolchainSnapshot_->toolchains.front();
        }
        if (info != nullptr && info->trust != TrustLevel::L3Untrusted) {
            context.includeDirectories = info->includeDirectories;
            context.preprocessorDefines = info->preprocessorDefines;
            if (!info->standardVersion.empty()) context.cppStandard = info->standardVersion;
        }
    }
    services_->lsp->openDocument(tab.document, tab.document->language(), context, true);
    lspOpenedFiles_.insert(file);
}

void MainWindow::closeActiveTab() {
    if (activeTab_ >= 0) closeTab(activeTab_, false);
}

bool MainWindow::saveTab(int index) {
    if (index < 0 || index >= static_cast<int>(tabs_.size())) return false;
    TabState& tab = tabs_[static_cast<std::size_t>(index)];
    if (!tab.document) return false;
    // Optional opt-in "trim trailing whitespace on save" (SB-D01 L0, undoable).
    if (services_->settings.editor.trimTrailingWhitespaceOnSave && tab.autoFix &&
        !tab.document->readOnly()) {
        const std::string snapshot = tab.document->buffer().text();
        if (snapshot.size() <= 32u * 1024u * 1024u) {
            const std::vector<TextEdit> trimEdits = tab.autoFix->trailingWhitespaceEdits(snapshot);
            if (!trimEdits.empty()) tab.document->applyEdits(trimEdits, true);
        }
    }
    std::string error;
    bool ok = false;
    if (tab.document->isUntitled()) {
        std::filesystem::path target = tab.document->path();
        if (target.empty()) {
            if (!ShowSaveFileDialog(hwnd_, target, &target)) return false;
        }
        ok = tab.document->saveAs(target, &error);
        if (ok) updateRecentFiles(target);
    } else {
        ok = tab.document->save(&error);
    }
    if (!ok) {
        ::MessageBoxW(hwnd_, Utf8ToWide("保存失败: " + error).c_str(), L"NotePad-LiteIDE",
                      MB_ICONERROR);
        return false;
    }
    tab.document->markClean();
    tab.externalChange = false;
    tab.externalDeleted = false;
    if (services_->session != nullptr) services_->session->removeDraft(tab.document->draftId());
    updateTabStrip();
    updateWindowTitle();
    updateStatusBar();
    setTransientMessage("已保存");
    updateTrustBanner();
    relayoutAndPaint();
    return true;
}

void MainWindow::saveActive() {
    if (activeTab_ < 0) return;
    TabState& tab = tabs_[static_cast<std::size_t>(activeTab_)];
    if (tab.document && tab.document->readOnly()) {
        setTransientMessage("文件为只读，未保存");
        return;
    }
    saveTab(activeTab_);
}

void MainWindow::saveActiveAs() {
    if (activeTab_ < 0) return;
    TabState& tab = tabs_[static_cast<std::size_t>(activeTab_)];
    if (!tab.document) return;
    std::filesystem::path target = tab.document->path();
    if (!ShowSaveFileDialog(hwnd_, target, &target)) return;
    std::string error;
    if (!tab.document->saveAs(target, &error)) {
        ::MessageBoxW(hwnd_, Utf8ToWide("另存为失败: " + error).c_str(), L"NotePad-LiteIDE",
                      MB_ICONERROR);
        return;
    }
    tab.document->markClean();
    if (services_->session != nullptr) services_->session->removeDraft(tab.document->draftId());
    updateRecentFiles(target);
    updateTabStrip();
    updateWindowTitle();
    setTransientMessage("已另存为 " + npide::path::PathToUtf8(target.filename()));
    relayoutAndPaint();
}

bool MainWindow::closeTab(int index, bool force) {
    if (index < 0 || index >= static_cast<int>(tabs_.size())) return false;
    TabState& tab = tabs_[static_cast<std::size_t>(index)];
    // force=true is only used by an explicit "hand this tab over" action
    // (detach-to-new-window) where the content has already been transferred.
    if (tab.document && tab.document->modified() && !force) {
        const std::wstring message = Utf8ToWide("是否保存对 " + tab.document->displayName() +
                                                " 的更改？");
        const int answer = ::MessageBoxW(hwnd_, message.c_str(), L"NotePad-LiteIDE",
                                         MB_ICONQUESTION | MB_YESNOCANCEL);
        if (answer == IDCANCEL) return false;
        if (answer == IDYES) {
            const int previousActive = activeTab_;
            activeTab_ = index;
            const bool saved = saveTab(index);
            activeTab_ = previousActive;
            if (!saved) return false;
        }
    }
    if (tab.document) {
        if (services_->session != nullptr) services_->session->removeDraft(tab.document->draftId());
        if (services_->lsp != nullptr && !tab.document->isUntitled()) {
            services_->lsp->closeDocument(tab.document->path());
            lspOpenedFiles_.erase(npide::path::PathToUtf8(tab.document->path()));
        }
    }
    tabs_.erase(tabs_.begin() + index);
    if (tabs_.empty()) {
        activeTab_ = -1;
        newDocument();
        return true;
    }
    if (activeTab_ > index) {
        --activeTab_;
    } else if (activeTab_ == index) {
        activeTab_ = std::min(index, static_cast<int>(tabs_.size()) - 1);
    }
    updateEditorForActiveTab();
    updateTabStrip();
    updateWindowTitle();
    updateStatusBar();
    relayoutAndPaint();
    return true;
}

bool MainWindow::closeAllTabsForExit() {
    if (!services_->settings.confirmExitWithUnsaved) return true;
    for (int i = 0; i < static_cast<int>(tabs_.size()); ++i) {
        TabState& tab = tabs_[static_cast<std::size_t>(i)];
        if (!tab.document || !tab.document->modified()) continue;
        const std::wstring message =
            Utf8ToWide("是否保存对 " + tab.document->displayName() + " 的更改？");
        const int answer = ::MessageBoxW(hwnd_, message.c_str(), L"NotePad-LiteIDE",
                                         MB_ICONQUESTION | MB_YESNOCANCEL);
        if (answer == IDCANCEL) return false;
        if (answer == IDYES) {
            const int previousActive = activeTab_;
            activeTab_ = i;
            const bool saved = saveTab(i);
            activeTab_ = previousActive;
            if (!saved) return false;
        }
    }
    return true;
}

void MainWindow::updateTabStrip() {
    std::vector<TabVisualInfo> visuals;
    visuals.reserve(tabs_.size());
    for (int i = 0; i < static_cast<int>(tabs_.size()); ++i) {
        const TabState& tab = tabs_[static_cast<std::size_t>(i)];
        TabVisualInfo info;
        if (tab.document) {
            info.title = tab.document->displayName();
            info.tooltip = tab.document->isUntitled()
                               ? tab.document->displayName()
                               : npide::path::PathToUtf8(tab.document->path());
            info.modified = tab.document->modified();
            if (!tab.document->isUntitled() && services_->diagnostics) {
                info.errorCount = services_->diagnostics->errorCount(
                    npide::path::PathToUtf8(tab.document->path()));
                info.warningCount =
                    services_->diagnostics->warningCount(
                    npide::path::PathToUtf8(tab.document->path()));
            }
        }
        info.active = i == activeTab_;
        visuals.push_back(std::move(info));
    }
    tabBar_.setTabs(std::move(visuals));
}

// ---------------------------------------------------------------- session

void MainWindow::restoreSession() {
    if (services_ == nullptr || services_->session == nullptr) return;
    if (!services_->settings.restoreSession) return;
    std::string error;
    const auto state = SessionManager::loadSession(services_->paths, &error);
    if (!state.has_value() || !state->valid) return;
    if (!state->workspaceRoot.empty()) {
        const std::filesystem::path root(Utf8ToWide(state->workspaceRoot));
        std::error_code ec;
        if (std::filesystem::is_directory(root, ec)) {
            workspaceRoot_ = root;
            sidebarVisible_ = services_->settings.showFileTree;
            fileTreeLoaded_ = false;
            ProjectInfo info = ProjectRootSniffer::sniff(root, {});
            projectBuildSystem_ = info.found ? ToString(info.buildSystem) : "Unknown";
            projectScanned_ = true;
            const std::filesystem::path deferredRoot = workspaceRoot_;
            queueUiTask([this, deferredRoot]() {
                // R3.3 / BR-08: defer the directory scan until the sidebar is
                // actually visible (and skip it entirely when it is hidden).
                if (!sidebarVisible_) return;
                fileTree_.setRoot(deferredRoot);
                fileTreeLoaded_ = true;
                relayoutAndPaint();
            });
        }
    }
    for (const auto& sessionTab : state->tabs) {
        std::shared_ptr<TextDocument> document;
        if (!sessionTab.filePath.empty()) {
            const std::filesystem::path filePath(Utf8ToWide(sessionTab.filePath));
            std::error_code ec;
            if (!std::filesystem::exists(filePath, ec)) continue;
            std::string loadError;
            document = TextDocument::load(filePath, &loadError);
            if (!document) continue;
            const auto draft = services_->session->readDraft(sessionTab.draftId);
            if (draft.has_value() && (sessionTab.modified || document->modified())) {
                document->buffer().reset(*draft);
                document->markModified();
            }
        } else {
            std::string initial;
            const auto draft = services_->session->readDraft(sessionTab.draftId);
            if (draft.has_value()) initial = *draft;
            document = TextDocument::createUntitled(sessionTab.displayName, initial);
            if (!document) continue;
            if (sessionTab.modified) document->markModified();
        }
        TabState tab;
        tab.document = document;
        tab.caret = Caret{sessionTab.caret, sessionTab.anchor};
        tab.scrollY = static_cast<float>(sessionTab.scrollLine) *
                      std::max(12.0f, fonts_.editorLineHeight());
        tab.autoFix =
            std::make_unique<AutoFixEngine>(MakeAutoFixSettings(services_->settings.editor));
        tab.analyzer = std::make_unique<DocumentAnalyzer>(services_->diagnostics,
                                                          MakeAnalyzerOptions(false));
        tab.analyzer->setDocument(document);
        tab.analyzer->setLanguage(document->language());
        tabs_.push_back(std::move(tab));
    }
    if (!tabs_.empty()) {
        targetsRestoredFromSession_ = true;
        activeTab_ = std::clamp(state->activeTab, 0, static_cast<int>(tabs_.size()) - 1);
        updateEditorForActiveTab();
        updateTabStrip();
        // Drop drafts that are no longer referenced once everything is loaded.
        std::vector<std::string> keepIds;
        for (const auto& tab : tabs_) {
            if (tab.document) keepIds.push_back(tab.document->draftId());
        }
        services_->session->cleanOrphanDrafts(keepIds);
    }
}

void MainWindow::saveSessionState() {
    if (services_ == nullptr || services_->session == nullptr) return;
    storeActiveEditorState();
    SessionState state;
    state.workspaceRoot =
        workspaceRoot_.empty() ? std::string() : npide::path::PathToUtf8(workspaceRoot_);
    state.activeTab = activeTab_;
    state.valid = true;
    for (const auto& tab : tabs_) {
        if (!tab.document) continue;
        SessionTabState sessionTab;
        if (!tab.document->isUntitled()) {
            sessionTab.filePath = npide::path::PathToUtf8(tab.document->path());
        }
        sessionTab.draftId = tab.document->draftId();
        sessionTab.displayName = tab.document->displayName();
        sessionTab.caret = tab.caret.position;
        sessionTab.anchor = tab.caret.anchor;
        sessionTab.scrollLine = static_cast<std::uint64_t>(
            std::max(0.0f, tab.scrollY / std::max(12.0f, fonts_.editorLineHeight())));
        sessionTab.modified = tab.document->modified();
        sessionTab.encoding = EncodingToName(tab.document->encoding());
        sessionTab.lineEnding = ToString(tab.document->lineEnding());
        state.tabs.push_back(std::move(sessionTab));
    }
    services_->session->setState(std::move(state));
    std::string error;
    services_->session->saveSession(&error);
}

void MainWindow::scheduleDraftSave() {
    if (services_ == nullptr || services_->session == nullptr) return;
    draftPending_ = true;
    if (draftTimer_ == 0) {
        draftTimer_ = ::SetTimer(hwnd_, kTimerDraft, limits::kDraftDebounceMs, nullptr);
    }
}

void MainWindow::flushDrafts() {
    if (services_ == nullptr || services_->session == nullptr) return;
    draftPending_ = false;
    storeActiveEditorState();
    for (const auto& tab : tabs_) {
        if (!tab.document || !tab.document->modified()) continue;
        const std::shared_ptr<const std::string> text = tab.document->snapshot();
        if (!text) continue;
        std::string error;
        services_->session->writeDraft(tab.document->draftId(), *text, &error);
    }
    saveSessionState();
}

// ---------------------------------------------------------------- external

void MainWindow::scheduleExternalPoll() {
    if (externalTimer_ == 0 && hwnd_ != nullptr) {
        externalTimer_ = ::SetTimer(hwnd_, kTimerExternal, limits::kExternalChangePollMs, nullptr);
    }
}

void MainWindow::watchActiveDocument() {
    // Per-file watches are registered in openFile().
}

void MainWindow::pollExternalChanges() {
    if (services_ != nullptr && services_->takeForwardedPaths) {
        const std::vector<std::string> forwarded = services_->takeForwardedPaths();
        for (const auto& path : forwarded) {
            if (path.empty()) continue;
            std::error_code forwardedError;
            const std::filesystem::path fsPath(Utf8ToWide(path));
            if (std::filesystem::is_directory(fsPath, forwardedError)) {
                openFolder(fsPath);
            } else {
                openFile(fsPath, std::nullopt);
            }
        }
    }
    bool bannerChanged = false;
    for (int i = 0; i < static_cast<int>(tabs_.size()); ++i) {
        TabState& tab = tabs_[static_cast<std::size_t>(i)];
        if (!tab.document || tab.document->isUntitled()) continue;
        const TextDocument::ExternalState state = tab.document->pollExternalState();
        if (state == TextDocument::ExternalState::Unchanged) continue;
        if (state == TextDocument::ExternalState::Deleted) {
            tab.externalDeleted = true;
            tab.externalChange = true;
            bannerChanged = true;
            continue;
        }
        if (!tab.document->modified()) {
            std::string error;
            if (tab.document->reload(&error)) {
                if (tab.analyzer) tab.analyzer->notifyFullReload();
                if (i == activeTab_) {
                    editor_.invalidateLayout();
                    editor_.setDocument(tab.document, tab.analyzer.get());
                    setTransientMessage("检测到外部修改，已自动重新加载");
                }
            }
            continue;
        }
        if (!tab.externalChange) {
            tab.externalChange = true;
            bannerChanged = true;
        }
    }
    if (!bannerChanged && externalBannerVisible_) {
        // Recompute visibility (a reload may have cleared the flag).
        bannerChanged = true;
    }
    if (bannerChanged) {
        updateTrustBanner();
        relayoutAndPaint();
    }
}

void MainWindow::updateRecentFiles(const std::filesystem::path& file) {
    if (services_ == nullptr || services_->config == nullptr) return;
    ConfigStore& config = *services_->config;
    nlohmann::json list = nlohmann::json::array();
    const std::string value = npide::path::PathToUtf8(file);
    list.push_back(value);
    const nlohmann::json& existing = config.root();
    if (existing.contains("recentFiles") && existing["recentFiles"].is_array()) {
        for (const auto& entry : existing["recentFiles"]) {
            if (!entry.is_string()) continue;
            if (path::EqualI(entry.get<std::string>(), value)) continue;
            list.push_back(entry);
            if (static_cast<int>(list.size()) >= services_->settings.recentFilesMax) break;
        }
    }
    config.root()["recentFiles"] = std::move(list);
    config.markDirty();
    std::string error;
    config.saveIfDirty(&error);
}

void MainWindow::openRecentFile(int index) {
    if (services_ == nullptr || services_->config == nullptr) return;
    const nlohmann::json& root = services_->config->root();
    if (!root.contains("recentFiles") || !root["recentFiles"].is_array()) return;
    const auto& list = root["recentFiles"];
    if (index < 0 || index >= static_cast<int>(list.size())) return;
    const std::string path = list[static_cast<std::size_t>(index)].get<std::string>();
    std::error_code ec;
    if (!std::filesystem::exists(std::filesystem::path(Utf8ToWide(path)), ec)) {
        setTransientMessage("最近文件不存在: " + path);
        return;
    }
    openFile(std::filesystem::path(Utf8ToWide(path)), std::nullopt);
}

// ---------------------------------------------------------------- misc

std::string MainWindow::displayTitleForTab(int index) const {
    if (index < 0 || index >= static_cast<int>(tabs_.size())) return {};
    const TabState& tab = tabs_[static_cast<std::size_t>(index)];
    if (!tab.document) return {};
    std::string title = tab.document->displayName();
    if (tab.document->modified()) title += " *";
    return title;
}

void MainWindow::refreshFileTree() {
    if (workspaceRoot_.empty()) return;
    ensureFileTreeLoaded();
    fileTree_.refresh();
    relayoutAndPaint();
}

void MainWindow::trustWorkspace() {
    if (workspaceRoot_.empty() || services_ == nullptr || services_->trust == nullptr) return;
    services_->trust->trust(workspaceRoot_);
    std::string error;
    services_->trust->save(&error);
    updateTrustBanner();
    if (services_->symbolIndex != nullptr) {
        services_->symbolIndex->start(workspaceRoot_, true, {}, {});
    }
    if (TabState* tab = activeTab()) notifyLspDocumentOpen(*tab);
    setTransientMessage("已信任该工作区，完整 IDE 能力已启用");
    relayoutAndPaint();
}

bool MainWindow::workspaceTrusted() const {
    if (workspaceRoot_.empty()) return true;
    if (services_ == nullptr || services_->trust == nullptr) return true;
    return services_->trust->isTrusted(workspaceRoot_);
}

void MainWindow::updateTrustBanner() {
    trustBannerVisible_ = !workspaceRoot_.empty() && !workspaceTrusted();
    bool external = false;
    for (int i = 0; i < static_cast<int>(tabs_.size()); ++i) {
        const TabState& tab = tabs_[static_cast<std::size_t>(i)];
        if (tab.externalChange && tab.document) {
            external = true;
            if (i == activeTab_ || externalBannerFile_.empty()) {
                externalBannerFile_ = tab.document->displayName();
            }
        }
    }
    externalBannerVisible_ = external;
    if (!external) externalBannerFile_.clear();
}

void MainWindow::scanProjectForFile(const std::filesystem::path& file) {
    if (file.empty()) return;
    std::vector<std::filesystem::path> boundaries;
    const auto pushIfNotEmpty = [&boundaries](const std::string& value) {
        if (!value.empty()) boundaries.emplace_back(Utf8ToWide(value));
    };
    pushIfNotEmpty(sys::userProfileDirectory());
    pushIfNotEmpty(sys::systemRootDirectory());
    pushIfNotEmpty(sys::programFilesDirectory());
    pushIfNotEmpty(sys::programFilesX86Directory());
    pushIfNotEmpty(sys::roamingAppDataDirectory());
    pushIfNotEmpty(sys::localAppDataDirectory());
    pushIfNotEmpty(sys::tempDirectory());
    pushIfNotEmpty(sys::desktopDirectory());
    pushIfNotEmpty(sys::downloadsDirectory());
    const ProjectInfo info = ProjectRootSniffer::sniff(file, boundaries);
    if (!info.found) {
        projectScanned_ = true;
        return;
    }
    workspaceRoot_ = info.root;
    projectBuildSystem_ = ToString(info.buildSystem);
    projectScanned_ = true;
    if (services_->settings.showFileTree && !workspaceRoot_.empty()) {
        sidebarVisible_ = true;
        fileTree_.setRoot(workspaceRoot_);
    }
    updateTrustBanner();
    if (services_->symbolIndex != nullptr && workspaceTrusted()) {
        services_->symbolIndex->start(workspaceRoot_, true, {}, {});
    }
}

}  // namespace npide::ui
