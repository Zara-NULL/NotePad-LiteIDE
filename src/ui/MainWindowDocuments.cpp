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
#include "intelligence/SyntaxRuleEngine.hpp"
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

bool IsLargeDocument(const TextDocument& document) {
    return document.length() > limits::kLargeFileBytes ||
           document.lineCount() > limits::kLargeFileLines;
}

// T2.3 / BR-73: Windows file paths are case-insensitive and the language mode
// can change at runtime, so the "didOpen already sent" bookkeeping is keyed by
// the lower-cased normal path plus the current language.
std::string LspPathKey(const std::string& file) {
    return npide::str::ToLowerAscii(npide::path::Normalize(file));
}

std::string LspOpenedKey(const std::string& file, LanguageId language) {
    return LspPathKey(file) + "|" + std::to_string(static_cast<int>(language));
}

// FUNC-R4-01: GUI callers must receive actionable Win32 advice, never the CLI
// "quote the path" hint. The CLI hint is only allowed for a command-line target
// that looks like it was split on spaces.
std::string DescribeOpenFailure(const std::filesystem::path& absolute,
                                const std::string& rawError,
                                MainWindow::FileOpenSource source) {
    std::error_code ec;
    std::string advice;
    const bool exists = std::filesystem::exists(absolute, ec);
    if (!exists) {
        advice = "文件不存在（Windows 错误 0x00000002）。请确认路径拼写与当前目录，"
                 "或使用“打开文件”对话框重新选择。";
    } else if (std::filesystem::is_directory(absolute, ec)) {
        advice = "该路径是目录而不是文件。若要打开文件夹，请使用“打开文件夹”命令。";
    } else {
        const DWORD attributes = ::GetFileAttributesW(absolute.c_str());
        if (attributes == INVALID_FILE_ATTRIBUTES) {
            char code[64]{};
            std::snprintf(code, sizeof(code), "0x%08lX",
                          static_cast<unsigned long>(::GetLastError()));
            advice = std::string("无法访问该文件（Windows 错误 ") + code +
                     "）。请检查读取权限、文件是否被其他程序占用。";
        } else {
            advice = "文件存在但无法读取：请检查读取权限、文件是否被占用，或内容是否损坏。";
        }
    }
    std::string message = "打开文件失败: " + rawError;
    message += kPathHintNewline;
    message += "路径: " + npide::path::PathToUtf8(absolute);
    message += kPathHintNewline;
    message += advice;
    if (source == MainWindow::FileOpenSource::CommandLine && !exists &&
        absolute.extension().empty()) {
        message += kPathHintNewline;
        message += "提示：该命令行参数可能被空格拆分了；如果路径包含空格，"
                   "请用双引号包裹整个路径。";
    }
    return message;
}

AnalyzerOptions MakeAnalyzerOptions(bool largeFile) {
    AnalyzerOptions options;
    options.enableTreeSitter = !largeFile;
    options.enableBreadcrumbs = !largeFile;
    options.enableSyntaxDiagnostics = !largeFile;
    options.enableFolds = !largeFile;
    return options;
}

// T2.2 (HL-R8-02 / BR-61): a document whose extension maps to PlainText is
// upgraded from its first 4 KB (shebang / XML / HTML / INI / Dockerfile / a real
// Makefile rule). Called on every load path so extension-less scripts such as
// `#!/usr/bin/env python3` or `#!/usr/bin/env pwsh` highlight immediately.
void RefineLanguageFromContent(const std::shared_ptr<TextDocument>& document) {
    if (!document || document->language() != LanguageId::PlainText) return;
    const std::shared_ptr<const std::string> snapshot = document->snapshot();
    if (!snapshot || snapshot->empty()) return;
    constexpr Size kSniffBytes = 4 * 1024;
    const std::string_view prefix(snapshot->data(), std::min<Size>(snapshot->size(), kSniffBytes));
    const LanguageId sniffed = LanguageFromContent(prefix);
    if (sniffed != LanguageId::PlainText) document->setLanguage(sniffed);
}

// Strict single-exe product (`NPIDE_STANDALONE_EMBED_ONLY`): the declarative
// syntax rules must come from the build-time embedded tables only. This
// translation unit is compiled with the product macro, so it is the natural
// place to propagate the product form into the intelligence layer.
void ConfigureSyntaxRuleProduct() {
#if defined(NPIDE_STANDALONE_EMBED_ONLY)
    SyntaxRuleEngine::instance().setExternalRulesEnabled(false);
#endif
}

// Wires the per-tab analyzer to the (possibly content-sniffed) document language.
// PlainText keeps the analyzer's own content sniffing alive (dynamic upgrade when
// the first line changes) instead of pinning it as an explicit language.
void SyncAnalyzerLanguage(const std::shared_ptr<TextDocument>& document, DocumentAnalyzer& analyzer) {
    if (!document) return;
    if (document->language() != LanguageId::PlainText) analyzer.setLanguage(document->language());
}

}  // namespace

// ---------------------------------------------------------------- tabs

// v1.4.5 (T2.1 / BR-112 / RAC-110-①): the single counted ::SetFocus(hwnd_) entry
// point for the document/tab creation paths. Keeping it in one place lets the UI
// regression assert that closing the last tab through the live-bridge (quiet)
// path never steals focus while the interactive GUI path still focuses.
void MainWindow::focusEditor() {
    ++focusCallCount_;
    ::SetFocus(hwnd_);
}

void MainWindow::newDocument(const std::string& initialText, bool focusWindow) {
    int untitledIndex = 1;
    for (int i = 0; i < static_cast<int>(tabs_.size()); ++i) {
        const auto& document = tabs_[static_cast<std::size_t>(i)].document;
        if (document && document->isUntitled()) ++untitledIndex;
    }
    const std::string displayName = "未命名-" + std::to_string(untitledIndex);
    auto document = TextDocument::createUntitled(displayName, initialText);
    if (!document) return;
    ConfigureSyntaxRuleProduct();
    RefineLanguageFromContent(document);
    TabState tab;
    tab.document = document;
    tab.autoFix = std::make_unique<AutoFixEngine>(MakeAutoFixSettings(services_->settings.editor));
    tab.analyzer = std::make_unique<DocumentAnalyzer>(services_->diagnostics,
                                                      MakeAnalyzerOptions(false));
    tab.analyzer->setDocument(document);
    SyncAnalyzerLanguage(document, *tab.analyzer);
    tabs_.push_back(std::move(tab));
    activeTab_ = static_cast<int>(tabs_.size()) - 1;
    updateEditorForActiveTab();
    updateTabStrip();
    updateWindowTitle();
    updateStatusBar();
    relayoutAndPaint();
    // v1.4.5 (T2.1 / BR-112): background callers (the live-agent close path) pass
    // focusWindow=false and must never call ::SetFocus(hwnd_).
    if (focusWindow) focusEditor();
}

void MainWindow::openFile(const std::filesystem::path& path,
                          const std::optional<Position>& position, FileOpenSource source) {
    const PathValidation validation = PathSanitizer::validateOpenPath(npide::path::PathToUtf8(path));
    if (!validation.valid) {
        std::string message = "无法打开路径: " + validation.reason;
        message += kPathHintNewline;
        message += "路径: " + npide::path::PathToUtf8(path);
        if (source == FileOpenSource::CommandLine) {
            message += kPathHintNewline;
            message += "命令行路径被拒绝：请检查是否包含非法字符，"
                       "并在需要时用双引号包裹整个路径。";
        }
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
        const std::string message = DescribeOpenFailure(absolute, error, source);
        ::MessageBoxW(hwnd_, Utf8ToWide(message).c_str(), L"NotePad-LiteIDE", MB_ICONERROR);
        return;
    }
    ConfigureSyntaxRuleProduct();
    RefineLanguageFromContent(document);
    TabState tab;
    tab.document = document;
    tab.autoFix = std::make_unique<AutoFixEngine>(MakeAutoFixSettings(services_->settings.editor));
    const bool largeFile = IsLargeDocument(*document);
    tab.readOnlyLarge = largeFile;
    tab.analyzer =
        std::make_unique<DocumentAnalyzer>(services_->diagnostics, MakeAnalyzerOptions(largeFile));
    tab.analyzer->setDocument(document);
    SyncAnalyzerLanguage(document, *tab.analyzer);
    tabs_.push_back(std::move(tab));
    activeTab_ = static_cast<int>(tabs_.size()) - 1;
    // T2.1 / SR-20: resolve the project root BEFORE the editor/tab activation
    // starts the language server. The v1.3.0 order ran updateEditorForActiveTab()
    // first, so the first didOpen/initialize was sent with an empty workspace
    // root (the illegal "file:///") and the client stayed pinned to it for the
    // whole session even after the project was scanned.
    if (workspaceRoot_.empty()) {
        scanProjectForFile(absolute);
    }
    updateEditorForActiveTab();
    updateTabStrip();
    updateWindowTitle();
    updateRecentFiles(absolute);
    if (services_->fileWatcher != nullptr) {
        services_->fileWatcher->watchFile(absolute, [this](const FileWatcher::Event&) {
            // v1.4.5 (LIVE-R14-02 / SR-36): an external-change notification is an
            // ordinary status refresh (pollExternalChanges() re-reads every watched
            // file), so it collapses through the coalescable channel instead of
            // queueing one critical task per filesystem event.
            queueUiTaskCoalescable([this]() { pollExternalChanges(); });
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
    // LSP-R10-02 / T3.3: keep the LSP manager's built-in ToolchainTrustPolicy in
    // sync with the live workspace root. The policy was built once with an empty
    // workspaceRoots list, which classified workspace-local servers as L3.
    if (services_ != nullptr && services_->lsp != nullptr) {
        services_->lsp->setWorkspaceRoots({workspaceRoot_});
    }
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
    if (services_->symbolIndex != nullptr && trusted &&
        services_->settings.enableWorkspaceIndex) {
        ensureWorkspaceIndexStarted();
    }
    if (services_->lsp != nullptr && trusted && !options_.safeMode &&
        services_->settings.enableLsp) {
        // LSP server discovery/launch is gated on workspace trust (SB-I01).
        services_->lsp->setEnabled(true);
        reopenLspDocuments();
    }
    applyPreferredDependencyFiles();
    // The workspace root may have changed the breadcrumb root segment.
    rebuildBreadcrumbs();
    updateStatusBar();
    relayoutAndPaint();
    // v1.4.4 (LIVE-R13-08 / SR-35): workspaceRoot_ and the LSP/trust policy now
    // point at the new folder, so rebind the live-agent bridge to it. The v1.4.3
    // direct startLiveAgentBridge() early-returned while the previous listener was
    // still running and kept serving the old root (old run/live-agent.json).
    restartLiveAgentBridgeForWorkspace();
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
    if (settingsVisible_ && index == static_cast<int>(tabs_.size())) { openSettingsTab(); return; }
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
    // v1.2.0 XREF-R7-01 (3): the Quick Fix button on the diagnostic hover card
    // must stay wired after every tab switch (previously it was dropped here).
    context.onQuickFixRequested = [this](const Diagnostic&) { showQuickFixMenu(); };
    // v1.2.0 T2.1/T2.2: editor reference-perception surface.
    context.onGoToDefinitionRequested = [this](Size) { goToDefinition(); };
    context.onSymbolHoverRequested = [this](std::string word, PointF anchor) {
        requestHoverCardFor(word, anchor);
    };
    context.onSymbolHoverCleared = [this]() { clearHoverCard(); };
    context.onSignatureHelpRequested = [this](Size offset) {
        onEditorSignatureHelpRequested(offset);
    };
    context.onCodeLensActivated = [this](Size offset) { onEditorCodeLensActivated(offset); };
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
    // v1.2.0 T2.1/T2.2/T0.4: prime the per-tab reference overlays.
    refreshSymbolHighlightNow();
    rebuildCodeLens();
    applyPreferredDependencyFiles();
    scheduleSemanticTokens();
}

void MainWindow::notifyLspDocumentOpen(TabState& tab) {
    if (services_ == nullptr || services_->lsp == nullptr || options_.safeMode) return;
    if (!tab.document || tab.document->isUntitled()) return;
    if (!workspaceTrusted()) return;
    const std::string file = npide::path::PathToUtf8(tab.document->path());
    if (file.empty()) return;
    const std::string openedKey = LspOpenedKey(file, tab.document->language());
    // T2.3 / BR-73: skip the expensive dependency-context rebuild only while the
    // server for this language is actually Ready; after a crash (Failed) or a
    // language switch the didOpen must be replayed/redone.
    if (lspOpenedFiles_.count(openedKey) != 0 &&
        services_->lsp->state(tab.document->language()) == LspServerState::Ready) {
        return;
    }
    // v1.2.0 T0.3 (4): the dependency resolver now builds the real project
    // context (#include / import / require include dirs + virtual compile DB).
    DependencyContext context;
    if (services_->dependencyResolver != nullptr && !workspaceRoot_.empty()) {
        const std::shared_ptr<const std::string> snapshot = tab.document->snapshot();
        context = services_->dependencyResolver->buildDependencyContext(
            tab.document->path(), snapshot ? *snapshot : std::string_view{});
    }
    if (context.projectRoot.empty()) context.projectRoot = workspaceRoot_;
    if (context.buildSystem.empty()) context.buildSystem = projectBuildSystem_;
    if (toolchainSnapshot_ != nullptr) {
        const ToolchainInfo* info = nullptr;
        if (!activeToolchainId_.empty()) info = toolchainSnapshot_->findById(activeToolchainId_);
        if (info == nullptr && !toolchainSnapshot_->toolchains.empty()) {
            info = &toolchainSnapshot_->toolchains.front();
        }
        if (info != nullptr && info->trust != TrustLevel::L3Untrusted) {
            for (const auto& directory : info->includeDirectories) {
                if (std::find(context.includeDirectories.begin(), context.includeDirectories.end(),
                              directory) == context.includeDirectories.end()) {
                    context.includeDirectories.push_back(directory);
                }
            }
            for (const auto& define : info->preprocessorDefines) {
                if (std::find(context.preprocessorDefines.begin(),
                              context.preprocessorDefines.end(),
                              define) == context.preprocessorDefines.end()) {
                    context.preprocessorDefines.push_back(define);
                }
            }
            if (!info->standardVersion.empty()) context.cppStandard = info->standardVersion;
        }
    }
    services_->lsp->openDocument(tab.document, tab.document->language(), context, true);
    // v1.2.0 T0.3 (3): only mark the file as opened once the server pool is
    // actually ready. During cold start the LSP manager silently drops the
    // request, so an early insert permanently poisoned the didOpen replay.
    if (services_->lsp->state(tab.document->language()) == LspServerState::Ready) {
        lspOpenedFiles_.insert(openedKey);
        // Legacy raw-path key: MainWindowCommands.cpp gates LSP completion on it.
        lspOpenedFiles_.insert(file);
    }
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
    // T2.3 / BR-73: tell the language server the buffer was saved so it can
    // re-publish diagnostics (Ctrl+S used to be invisible to the server). The
    // first save of an untitled document also registers the new uri.
    if (services_->lsp != nullptr && !options_.safeMode && services_->settings.enableLsp &&
        workspaceTrusted()) {
        notifyLspDocumentOpen(tab);
        if (!tab.document->isUntitled()) services_->lsp->saveDocument(tab.document->path());
    }
    if (services_->session != nullptr) services_->session->removeDraft(tab.document->draftId());
    updateTabStrip();
    updateWindowTitle();
    updateStatusBar();
    setTransientMessage("已保存");
    updateTrustBanner();
    if (!tab.document->isUntitled() &&
        npide::path::EqualI(npide::path::PathToUtf8(tab.document->path()),
                            npide::path::PathToUtf8(services_->paths.configFile))) {
        // FUNC-R4-02: the user edited and saved the settings file itself —
        // re-read it and apply every UI setting live.
        applyHotReloadedSettings();
        return true;
    }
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
    const std::filesystem::path previousPath = tab.document->path();
    std::filesystem::path target = tab.document->path();
    if (!ShowSaveFileDialog(hwnd_, target, &target)) return;
    std::string error;
    if (!tab.document->saveAs(target, &error)) {
        ::MessageBoxW(hwnd_, Utf8ToWide("另存为失败: " + error).c_str(), L"NotePad-LiteIDE",
                      MB_ICONERROR);
        return;
    }
    tab.document->markClean();
    // T2.3 / BR-73: Save As changes the document uri. Close the old server
    // document, register the new path and send textDocument/didSave.
    if (services_->lsp != nullptr && !options_.safeMode && services_->settings.enableLsp &&
        workspaceTrusted()) {
        if (!previousPath.empty() &&
            !npide::path::EqualI(npide::path::PathToUtf8(previousPath),
                                 npide::path::PathToUtf8(tab.document->path()))) {
            services_->lsp->closeDocument(previousPath);
            lspOpenedFiles_.erase(
                LspOpenedKey(npide::path::PathToUtf8(previousPath), tab.document->language()));
            lspOpenedFiles_.erase(npide::path::PathToUtf8(previousPath));
        }
        notifyLspDocumentOpen(tab);
        services_->lsp->saveDocument(tab.document->path());
    }
    if (services_->session != nullptr) services_->session->removeDraft(tab.document->draftId());
    updateRecentFiles(target);
    updateTabStrip();
    updateWindowTitle();
    setTransientMessage("已另存为 " + npide::path::PathToUtf8(target.filename()));
    relayoutAndPaint();
}

bool MainWindow::closeTab(int index, bool force, bool focusWindow) {
    if (settingsVisible_ && index == static_cast<int>(tabs_.size())) { closeSettingsTab(); return true; }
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
    if (tab.document && !tab.document->isUntitled() && services_->fileWatcher != nullptr) {
        bool otherTabUsesFile = false;
        for (int i = 0; i < static_cast<int>(tabs_.size()); ++i) {
            if (i == index) continue;
            const TabState& other = tabs_[static_cast<std::size_t>(i)];
            if (other.document && !other.document->isUntitled() &&
                path::EqualI(npide::path::PathToUtf8(other.document->path()),
                             npide::path::PathToUtf8(tab.document->path()))) {
                otherTabUsesFile = true;
                break;
            }
        }
        if (!otherTabUsesFile) services_->fileWatcher->unwatchFile(tab.document->path());
    }
    if (tab.document) {
        if (services_->session != nullptr) services_->session->removeDraft(tab.document->draftId());
        if (services_->lsp != nullptr && !tab.document->isUntitled()) {
            services_->lsp->closeDocument(tab.document->path());
            lspOpenedFiles_.erase(LspOpenedKey(npide::path::PathToUtf8(tab.document->path()),
                                               tab.document->language()));
            lspOpenedFiles_.erase(npide::path::PathToUtf8(tab.document->path()));
        }
    }
    tabs_.erase(tabs_.begin() + index);
    if (tabs_.empty()) {
        activeTab_ = -1;
        // v1.4.5 (T2.1 / BR-112 / RAC-110-①): rebuild the mandatory blank buffer
        // with the caller's focus policy. The live-bridge close path passes
        // focusWindow=false so closing the last tab from a background agent can
        // never steal the foreground focus; every GUI call site keeps the old
        // default (focusWindow=true).
        newDocument({}, focusWindow);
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
    if (settingsVisible_) {
        TabVisualInfo settingsVisual;
        settingsVisual.title = "设置";
        settingsVisual.tooltip = "NotePad-LiteIDE 图形设置";
        settingsVisual.active = true;
        visuals.push_back(std::move(settingsVisual));
    }
    tabBar_.setTabs(std::move(visuals));
}

// ---------------------------------------------------------------- session

void MainWindow::restoreSession() {
    if (services_ == nullptr || services_->session == nullptr) return;
    if (!services_->settings.restoreSession) return;
    ConfigureSyntaxRuleProduct();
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
        RefineLanguageFromContent(document);
        TabState tab;
        tab.document = document;
        tab.caret = Caret{sessionTab.caret, sessionTab.anchor};
        tab.scrollY = static_cast<float>(sessionTab.scrollLine) *
                      std::max(12.0f, fonts_.editorLineHeight());
        tab.autoFix =
            std::make_unique<AutoFixEngine>(MakeAutoFixSettings(services_->settings.editor));
        // SR-11: session restore must obey the same large-file safety boundary
        // as openFile() instead of forcing a full Tree-sitter analysis.
        const bool largeFile = IsLargeDocument(*document);
        tab.readOnlyLarge = largeFile;
        tab.analyzer = std::make_unique<DocumentAnalyzer>(services_->diagnostics,
                                                          MakeAnalyzerOptions(largeFile));
        tab.analyzer->setDocument(document);
        SyncAnalyzerLanguage(document, *tab.analyzer);
        tabs_.push_back(std::move(tab));
    }
    // v1.2.0 T0.3 (3): session restore must build the workspace index and wake
    // the LSP servers; previously restored workspaces stayed symbol-blind.
    applyPreferredDependencyFiles();
    if (!workspaceRoot_.empty() && workspaceTrusted()) {
        ensureWorkspaceIndexStarted();
        if (services_->lsp != nullptr && !options_.safeMode && services_->settings.enableLsp) {
            services_->lsp->setEnabled(true);
        }
    }
    if (!tabs_.empty()) {
        targetsRestoredFromSession_ = true;
        activeTab_ = std::clamp(state->activeTab, 0, static_cast<int>(tabs_.size()) - 1);
        updateEditorForActiveTab();
        updateTabStrip();
        rebuildBreadcrumbs();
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
                openFile(fsPath, std::nullopt, FileOpenSource::Forwarded);
            }
        }
    }
    // v1.2.0 T0.3 (3): while a language server is still warming up, retry the
    // didOpen of every unmarked tab from the existing poll timer (no extra
    // timer, no busy loop). Once the server reports Ready the file is marked.
    if (services_->lsp != nullptr && !options_.safeMode && workspaceTrusted()) {
        int replayed = 0;
        for (auto& tab : tabs_) {
            if (replayed >= 4) break;
            if (!tab.document || tab.document->isUntitled()) continue;
            const std::string path = npide::path::PathToUtf8(tab.document->path());
            if (path.empty()) continue;
            const LanguageId language = tab.document->language();
            if (lspOpenedFiles_.count(LspOpenedKey(path, language)) != 0 &&
                services_->lsp->state(language) == LspServerState::Ready) {
                continue;
            }
            // T2.3: a Failed/CircuitOpen/Stopped server is relaunched here (the
            // LSP manager throttles launch attempts), which is the crash-recovery
            // path that used to be dead because openDocuments was never cleared.
            notifyLspDocumentOpen(tab);
            ++replayed;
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
                RefineLanguageFromContent(tab.document);
                if (tab.analyzer) SyncAnalyzerLanguage(tab.document, *tab.analyzer);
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
    // Do not overwrite a config.json that currently fails to parse.
    if (configReloadFailed_) return;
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
    // SR-10: the ConfigStore parser already filters non-string/empty entries,
    // so a malformed config.json can never throw here.
    const std::vector<std::string> recent = services_->config->recentFiles();
    if (index < 0 || index >= static_cast<int>(recent.size())) return;
    const std::string& path = recent[static_cast<std::size_t>(index)];
    std::error_code ec;
    const std::filesystem::path fsPath(Utf8ToWide(path));
    if (!std::filesystem::exists(fsPath, ec)) {
        setTransientMessage("最近文件不存在: " + path);
        return;
    }
    openFile(fsPath, std::nullopt, FileOpenSource::Recent);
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
    ensureWorkspaceIndexStarted();
    // T2.3 / BR-73: trusting the workspace unlocks the L2 servers for EVERY
    // open tab, not just the active one (the v1.3.0 code notified only
    // activeTab()). Clearing the opened marks forces a full didOpen replay.
    if (services_->lsp != nullptr && !options_.safeMode && services_->settings.enableLsp) {
        services_->lsp->setEnabled(true);
        lspOpenedFiles_.clear();
        reopenLspDocuments();
    }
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
    // v1.4.5 (LIVE-R14-03 / BR-112 / RAC-110-②): a single-file launch only learns
    // its real project root here (after the startup target loop). Rebind the
    // opt-in live-agent pipe so the external agent interface works for single-file
    // projects too. restartLiveAgentBridgeForWorkspace() re-checks the opt-in
    // switch and the workspace trust itself; benchmark mode never starts listeners.
    if (!options_.benchmarkMode && services_ != nullptr &&
        services_->settings.acp.externalAgentApi && !workspaceRoot_.empty()) {
        restartLiveAgentBridgeForWorkspace();
    }
    if (services_->symbolIndex != nullptr && workspaceTrusted() &&
        services_->settings.enableWorkspaceIndex) {
        ensureWorkspaceIndexStarted();
    }
    if (services_->lsp != nullptr && workspaceTrusted() && !options_.safeMode &&
        services_->settings.enableLsp) {
        services_->lsp->setEnabled(true);
    }
    applyPreferredDependencyFiles();
    if (TabState* tab = activeTab()) notifyLspDocumentOpen(*tab);
}

// ---------------------------------------------------------------- v1.4.5 hooks
// T2.1 / RAC-110: HWND-free hooks that drive the production document/focus/bridge
// paths above (no re-implementation of the policy in the test).

bool MainWindow::NewDocumentForTest(const std::string& initialText) {
    const std::size_t before = tabs_.size();
    newDocument(initialText);
    return tabs_.size() == before + 1;
}

bool MainWindow::CloseLastTabForTest() {
    if (tabs_.empty()) return false;
    // Interactive GUI semantics: the default focusWindow=true must still focus.
    return closeTab(static_cast<int>(tabs_.size()) - 1, /*force=*/true);
}

bool MainWindow::CloseLastTabQuietlyForTest() {
    if (tabs_.empty()) return false;
    // Live-bridge semantics: closeTabQuietly() passes focusWindow=false.
    return closeTabQuietly(static_cast<int>(tabs_.size()) - 1, /*force=*/true, nullptr);
}

bool MainWindow::TabModifiedForTest(int index) const {
    if (index < 0 || index >= static_cast<int>(tabs_.size())) return false;
    const TabState& tab = tabs_[static_cast<std::size_t>(index)];
    return tab.document && tab.document->modified();
}

bool MainWindow::IsPathOpenForTest(const std::string& utf8Path) const {
    if (utf8Path.empty()) return false;
    const std::filesystem::path absolute =
        npide::path::AbsolutePath(std::filesystem::path(npide::path::PathFromUtf8(utf8Path)));
    return findTabForPath(absolute) >= 0;
}

void MainWindow::SetWorkspaceRootForTest(const std::string& utf8Root) {
    workspaceRoot_ = utf8Root.empty()
                         ? std::filesystem::path()
                         : npide::path::AbsolutePath(
                               std::filesystem::path(npide::path::PathFromUtf8(utf8Root)));
    projectScanned_ = true;
}

std::string MainWindow::WorkspaceRootForTest() const {
    if (workspaceRoot_.empty()) return {};
    return npide::path::PathToUtf8(workspaceRoot_);
}

void MainWindow::ScanProjectForFileForTest(const std::string& utf8File) {
    if (utf8File.empty()) return;
    const std::filesystem::path absolute =
        npide::path::AbsolutePath(std::filesystem::path(npide::path::PathFromUtf8(utf8File)));
    scanProjectForFile(absolute);
}

}  // namespace npide::ui
