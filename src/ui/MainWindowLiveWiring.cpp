// SPDX-License-Identifier: MIT
// v1.4.3 (EXT-AGENT-01 / SR-32 / BR-107 / RAC-99): MainWindow side of the
// live-agent interface.
//
// This file is the only place that knows about both the GUI (tabs, documents,
// viewport) and the non-UI Named Pipe bridge (src/acp/LiveAgentBridge):
//   * the bridge owns transport/security (owner-only DACL, 256-bit token,
//     NDJSON JSON-RPC, initialize gate, manifest). It calls back into
//     LiveAgentHost for every document operation;
//   * every callback runs inside a task posted by the bridge through
//     postTask(), i.e. on the UI thread that owns tabs_/TextDocument, so the
//     live buffer is read/written without extra locks and the work still
//     completes while the main window is minimised or in the background;
//   * a whole external batch lands in ONE undo group, so a single Ctrl+Z
//     reverts the external Agent's turn (human-in-the-loop safety net);
//   * edits carry an expectedRevision: a stale Agent gets a revision-conflict
//     error instead of silently overwriting the user's newer typing.
//
// v1.4.4 (十三次审查 LIVE-R13-01/02/03/05/06/09):
//   * UTF-16 column -> byte column mapping and the kLiveAgentEndOfDocument
//     sentinel now live in acp/LiveAgentHost.hpp (pure, unit-tested);
//   * open/apply/save work on files that are not open yet, including brand-new
//     files in brand-new in-workspace sub-directories;
//   * every entry point is gated by WorkspaceTrust + the ACP permission mode;
//   * all GUI document operations go through the non-modal, non-focus-stealing
//     openFileQuietly/saveTabQuietly/closeTabQuietly primitives;
//   * ide/status emits the documented openTabs object array and activeTab:null;
//   * readFile pre-checks the file size from metadata (16 MiB) and refuses a
//     payload above the 4 MiB NDJSON frame limit before copying it.
#include "ui/MainWindow.hpp"

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "acp/AcpWorkspace.hpp"
#include "acp/LiveAgentBridge.hpp"
#include "acp/LiveAgentHost.hpp"
#include "core/LanguageId.hpp"
#include "core/PathUtil.hpp"
#include "core/SessionManager.hpp"
#include "core/Types.hpp"
#include "editor/TextDocument.hpp"
#include "intelligence/AutoFixEngine.hpp"
#include "intelligence/DocumentAnalyzer.hpp"
#include "intelligence/LspManager.hpp"
#include "intelligence/SyntaxRuleEngine.hpp"
#include "security/Limits.hpp"
#include "security/PathSanitizer.hpp"
#include "security/ToolchainTrustPolicy.hpp"
#include "ui/LiveAgentHostWiring.hpp"

namespace npide::ui {

namespace {

// ---------------------------------------------------------------------------
// File-local helpers for the quiet (non-modal) document primitives.
//
// The GUI paths use identical helpers in MainWindowDocuments.cpp's anonymous
// namespace; they are not reachable from here, so the quiet path carries its own
// copies. They are intentionally small and side-effect free.
// ---------------------------------------------------------------------------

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

AnalyzerOptions MakeAnalyzerOptions(bool largeFile) {
    AnalyzerOptions options;
    options.enableTreeSitter = !largeFile;
    options.enableBreadcrumbs = !largeFile;
    options.enableSyntaxDiagnostics = !largeFile;
    options.enableFolds = !largeFile;
    return options;
}

void ConfigureSyntaxRuleProduct() {
#if defined(NPIDE_STANDALONE_EMBED_ONLY)
    SyntaxRuleEngine::instance().setExternalRulesEnabled(false);
#endif
}

// Extension-less scripts (shebang / XML / INI / Dockerfile) get their language
// from the first 4 KB, exactly like the interactive open path.
void RefineLanguageFromContent(const std::shared_ptr<TextDocument>& document) {
    if (!document || document->language() != LanguageId::PlainText) return;
    const std::shared_ptr<const std::string> snapshot = document->snapshot();
    if (!snapshot || snapshot->empty()) return;
    constexpr Size kSniffBytes = 4 * 1024;
    const std::string_view prefix(snapshot->data(),
                                  std::min<Size>(snapshot->size(), kSniffBytes));
    const LanguageId sniffed = LanguageFromContent(prefix);
    if (sniffed != LanguageId::PlainText) document->setLanguage(sniffed);
}

void SyncAnalyzerLanguage(const std::shared_ptr<TextDocument>& document,
                          DocumentAnalyzer& analyzer) {
    if (!document) return;
    if (document->language() != LanguageId::PlainText) {
        analyzer.setLanguage(document->language());
    }
}

std::string UntrustedWorkspaceMessage() {
    return std::string(npide::acp::kUntrustedWorkspaceError) +
           ": trust the workspace folder first";
}

std::string ReadPrecheckMessage() {
    // v1.4.5 (LIVE-R14-04 / BR-113 / RAC-110-③): the >16 MiB refusal must carry
    // the kPayloadTooLargeError prefix so the bridge answers -32002 (limit
    // exceeded) instead of a generic -32603 internal error.
    return std::string(npide::acp::kPayloadTooLargeError) +
           ": file exceeds the 16 MiB live-agent read limit";
}

std::string InlineReadLimitMessage() {
    // v1.4.5: the whole 4-16 MiB band is refused BEFORE any copy/read, with the
    // same -32002 mapping (previously the file was fully copied and rejected
    // afterwards - a redundant multi-MiB allocation per request).
    return std::string(npide::acp::kPayloadTooLargeError) +
           ": file is larger than the 4 MiB in-frame read limit";
}

std::int64_t RevisionOf(const std::shared_ptr<TextDocument>& document) {
    return document ? static_cast<std::int64_t>(document->revision()) : 0;
}

}  // namespace

// ===========================================================================
// v1.4.4 (LIVE-R13-06 / BR-110): non-modal, non-focus-stealing document
// primitives. NONE of them may call MessageBoxW / SetForegroundWindow; failures
// are reported through `*error` only and the caller (the live-agent bridge) turns
// them into structured JSON-RPC errors.
// ===========================================================================

int MainWindow::openFileQuietly(const std::filesystem::path& path, bool focusTab,
                                bool createIfMissing, std::string* error) {
    if (error != nullptr) error->clear();
    if (services_ == nullptr) {
        if (error != nullptr) *error = "UI services are not initialised";
        return -1;
    }
    const PathValidation validation =
        PathSanitizer::validateOpenPath(npide::path::PathToUtf8(path));
    if (!validation.valid) {
        if (error != nullptr) *error = "invalid path: " + validation.reason;
        return -1;
    }
    const std::filesystem::path absolute =
        npide::path::AbsolutePath(std::filesystem::path(validation.normalized));
    const int existing = findTabForPath(absolute);
    if (existing >= 0) {
        // Reuse the tab; focus it only when the caller asked for it.
        if (focusTab) activateTab(existing);
        return existing;
    }

    std::error_code existsError;
    const bool exists = std::filesystem::exists(absolute, existsError) && !existsError;
    std::shared_ptr<TextDocument> document;
    if (exists) {
        std::string loadError;
        document = TextDocument::load(absolute, &loadError);
        if (!document) {
            if (error != nullptr) {
                *error = loadError.empty() ? std::string("cannot open the file") : loadError;
            }
            return -1;
        }
    } else if (createIfMissing) {
        // LIVE-R13-01 / BR-108: bind a brand-new EMPTY document to the trusted
        // in-workspace path. Nothing is written to disk here - the file only
        // appears after the first successful save, so a rejected/rolled-back
        // agent turn can never leave an empty stray file behind.
        std::string createError;
        document = TextDocument::fromText(absolute, std::string(), TextMetadata{}, &createError);
        if (!document) {
            if (error != nullptr) {
                *error = createError.empty() ? std::string("cannot create the file")
                                             : createError;
            }
            return -1;
        }
    } else {
        if (error != nullptr) *error = "file does not exist";
        return -1;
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
    const int index = static_cast<int>(tabs_.size()) - 1;

    if (focusTab) {
        // activateTab() never calls ::SetForegroundWindow / ::SetFocus; it only
        // makes the tab the in-window active document.
        activateTab(index);
        return index;
    }

    // Background open (LIVE-R13-06 / BR-110): keep activeTab_ exactly as it was,
    // never activateTab(), never ::SetFocus(hwnd_). The tab strip/status refresh
    // so the user can discover the agent-created tab without losing their caret.
    updateTabStrip();
    updateWindowTitle();
    updateStatusBar();
    updateTrustBanner();
    relayoutAndPaint();
    return index;
}

bool MainWindow::saveTabQuietly(int index, std::string* error) {
    if (error != nullptr) error->clear();
    if (services_ == nullptr) {
        if (error != nullptr) *error = "UI services are not initialised";
        return false;
    }
    if (index < 0 || index >= static_cast<int>(tabs_.size())) {
        if (error != nullptr) *error = "file is not open in the editor";
        return false;
    }
    TabState& tab = tabs_[static_cast<std::size_t>(index)];
    if (!tab.document) {
        if (error != nullptr) *error = "file is not open in the editor";
        return false;
    }
    if (tab.document->readOnly()) {
        if (error != nullptr) *error = "document is read-only";
        return false;
    }
    const std::filesystem::path target = tab.document->path();
    if (target.empty()) {
        if (error != nullptr) *error = "untitled document has no target path";
        return false;
    }
    // Same optional opt-in trim as the interactive save (undoable, one group).
    if (services_->settings.editor.trimTrailingWhitespaceOnSave && tab.autoFix &&
        !tab.document->readOnly()) {
        const std::string snapshot = tab.document->buffer().text();
        if (snapshot.size() <= 32u * 1024u * 1024u) {
            const std::vector<TextEdit> trimEdits =
                tab.autoFix->trailingWhitespaceEdits(snapshot);
            if (!trimEdits.empty()) tab.document->applyEdits(trimEdits, true);
        }
    }
    // v1.4.5 (T1.1 / SR-36 / RAC-108): the save must not trust a path that was
    // resolved earlier. Re-create the parent chain ONE level at a time and
    // re-canonicalize every level (and the final target) immediately before the
    // write, so a junction planted inside the workspace after
    // editor/open/applyEdits cannot redirect this save outside the trusted root.
    // A boundary violation is reported through `error` only - nothing is written.
    if (workspaceRoot_.empty()) {
        if (error != nullptr) *error = "no trusted workspace is open";
        return false;
    }
    const std::string targetUtf8 = npide::path::PathToUtf8(target);
    std::filesystem::path canonicalTarget;
    std::string chainError;
    if (!npide::acp::CreateWorkspaceParentDirectories(workspaceRoot_, target, &canonicalTarget,
                                                      &chainError)) {
        if (error != nullptr) {
            *error = chainError.empty() ? std::string("path escapes the workspace root")
                                        : std::move(chainError);
        }
        return false;
    }
    if (!npide::path::EqualI(npide::path::PathToUtf8(canonicalTarget), targetUtf8)) {
        // The physical target of the document changed under us (junction swapped
        // in after it was opened): fail closed instead of writing elsewhere.
        if (error != nullptr) *error = "path resolves outside the workspace root";
        return false;
    }
    std::string saveError;
    // TextDocument::save()/saveAs() create missing in-workspace parent
    // directories recursively (LIVE-R13-01), report failures through `error`
    // only and never touch observable state when the atomic write fails.
    const bool saved = tab.document->save(&saveError);
    if (!saved) {
        if (error != nullptr) {
            *error = saveError.empty() ? std::string("save failed") : std::move(saveError);
        }
        return false;
    }
    tab.document->markClean();
    tab.externalChange = false;
    tab.externalDeleted = false;
    if (services_->lsp != nullptr && !options_.safeMode && services_->settings.enableLsp &&
        workspaceTrusted()) {
        notifyLspDocumentOpen(tab);
        if (!tab.document->isUntitled()) services_->lsp->saveDocument(tab.document->path());
    }
    if (services_->session != nullptr) {
        services_->session->removeDraft(tab.document->draftId());
    }
    updateTabStrip();
    updateWindowTitle();
    updateStatusBar();
    updateTrustBanner();
    if (npide::path::EqualI(npide::path::PathToUtf8(tab.document->path()),
                            npide::path::PathToUtf8(services_->paths.configFile))) {
        // Parity with saveTab(): editing config.json itself hot-reloads settings.
        applyHotReloadedSettings();
        return true;
    }
    relayoutAndPaint();
    return true;
}

bool MainWindow::closeTabQuietly(int index, bool force, std::string* error) {
    if (error != nullptr) error->clear();
    if (index < 0 || index >= static_cast<int>(tabs_.size())) {
        if (error != nullptr) *error = "file is not open in the editor";
        return false;
    }
    const TabState& tab = tabs_[static_cast<std::size_t>(index)];
    if (tab.document && tab.document->modified() && !force) {
        // LIVE-R13-02 / BR-109: the bridge maps a kDirtyBufferError prefix to
        // -32000 (permission denied) and keeps the tab open.
        if (error != nullptr) {
            *error = std::string(npide::acp::kDirtyBufferError) + ": " +
                     tab.document->displayName() + " has unsaved changes";
        }
        return false;
    }
    // closeTab(index, /*force=*/true) is the dialog-free branch: it skips the
    // dirty prompt entirely and keeps the file-watcher/LSP/session cleanup in the
    // one existing implementation. The caller already decided force above.
    // v1.4.5 (T2.1 / BR-112 / RAC-110-①): this is the non-interactive live-bridge
    // path, so it must never steal the foreground focus when the closed tab was the
    // last one (closeTab() would otherwise focus the rebuilt blank buffer).
    if (!closeTab(index, true, /*focusWindow=*/false)) {
        if (error != nullptr) *error = "close failed";
        return false;
    }
    return true;
}

// ===========================================================================
// LiveAgentHostWiring
// ===========================================================================

LiveAgentHostWiring::LiveAgentHostWiring(MainWindow& window) : window_(window) {}

void LiveAgentHostWiring::cacheWorkspaceSnapshot(
    std::string workspaceRootUtf8,
    std::shared_ptr<const npide::ToolchainTrustPolicy> trustPolicy) {
    // Called on the UI thread before Start(): the bridge worker may call
    // workspaceRoot()/trustPolicy() from its own thread, so both values must be
    // immutable snapshots by then (LIVE-R13-08 / LIVE-R13-05).
    cachedWorkspaceRootUtf8_ = std::move(workspaceRootUtf8);
    cachedTrustPolicy_ = std::move(trustPolicy);
}

void LiveAgentHostWiring::postTask(std::function<void()> task) {
    window_.queueUiTask(std::move(task));
}

std::string LiveAgentHostWiring::workspaceRoot() const { return cachedWorkspaceRootUtf8_; }

std::shared_ptr<const npide::ToolchainTrustPolicy> LiveAgentHostWiring::trustPolicy() const {
    if (cachedTrustPolicy_ != nullptr) return cachedTrustPolicy_;
    // LIVE-R13-05: NEVER return nullptr from the production host (a nullptr used
    // to disable the blocked removable/UNC root filter). Build a read-only
    // fallback snapshot from the cached workspace root when Start() did not
    // provide one.
    if (cachedWorkspaceRootUtf8_.empty()) {
        return std::make_shared<const npide::ToolchainTrustPolicy>(
            npide::ToolchainTrustPolicy::buildContextForDiscovery({}));
    }
    return std::make_shared<const npide::ToolchainTrustPolicy>(
        npide::ToolchainTrustPolicy::buildContextForDiscovery({cachedWorkspaceRootUtf8_}));
}

bool LiveAgentHostWiring::workspaceTrusted() const {
    if (cachedWorkspaceRootUtf8_.empty()) return false;
    return window_.workspaceTrusted();
}

bool LiveAgentHostWiring::ensureTrustedWorkspace(std::string* error) const {
    if (workspaceTrusted()) return true;
    if (error != nullptr) *error = UntrustedWorkspaceMessage();
    return false;
}

npide::acp::LiveAgentWriteAccess LiveAgentHostWiring::writeAccess() const {
    if (window_.services_ == nullptr) {
        return npide::acp::LiveAgentWriteAccess::ReadOnlyMode;
    }
    const AppSettings& settings = window_.services_->settings;
    return npide::acp::EvaluateLiveAgentWriteAccess(
        workspaceTrusted(), settings.acp.permissionMode, settings.acp.confirmWrite);
}

bool LiveAgentHostWiring::ensureWriteAllowed(std::string* error) const {
    const npide::acp::LiveAgentWriteAccess access = writeAccess();
    if (access == npide::acp::LiveAgentWriteAccess::Allowed) return true;
    if (error != nullptr) *error = npide::acp::LiveAgentWriteAccessError(access);
    return false;
}

std::optional<std::pair<std::string, std::int64_t>> LiveAgentHostWiring::readFile(
    const std::string& path, std::string* error) {
    if (error != nullptr) error->clear();
    if (!ensureTrustedWorkspace(error)) return std::nullopt;
    const std::filesystem::path target = ToPath(path);
    if (const int index = window_.findTabForPath(target); index >= 0) {
        const MainWindow::TabState& tab = window_.tabs_[static_cast<std::size_t>(index)];
        if (tab.document) {
            // Size checks run against the live buffer length BEFORE copying it.
            // v1.4.5 (LIVE-R14-04 / BR-113 / RAC-110-③): BOTH oversized bands
            // (>16 MiB and the whole 4-16 MiB range) are refused from
            // document->length() alone - never after buffer().text() - and both
            // answer with the kPayloadTooLargeError prefix (bridge -> -32002).
            const std::uint64_t length =
                static_cast<std::uint64_t>(tab.document->length());
            if (npide::acp::LiveAgentReadSizeExceedsPrecheck(length)) {
                if (error != nullptr) *error = ReadPrecheckMessage();
                return std::nullopt;
            }
            if (npide::acp::LiveAgentReadSizeExceedsFrame(length)) {
                if (error != nullptr) *error = InlineReadLimitMessage();
                return std::nullopt;
            }
            std::string text = tab.document->buffer().text();
            if (npide::acp::LiveAgentReadSizeExceedsFrame(text.size())) {
                if (error != nullptr) *error = InlineReadLimitMessage();
                return std::nullopt;
            }
            return std::make_pair(std::move(text), RevisionOf(tab.document));
        }
    }
    // Disk fallback for files that are not open. LIVE-R13-09 / RAC-104: check the
    // metadata size first so a 200 MB file is rejected in microseconds instead of
    // being read into memory and only then compared against the limit.
    // v1.4.5 (RAC-110-③): the 4 MiB frame limit is enforced on the SAME metadata
    // value, so a 4-16 MiB file is never read into a throw-away buffer.
    std::error_code sizeError;
    const std::uintmax_t fileSize = std::filesystem::file_size(target, sizeError);
    if (sizeError) {
        if (error != nullptr) *error = "file cannot be read";
        return std::nullopt;
    }
    if (npide::acp::LiveAgentReadSizeExceedsPrecheck(static_cast<std::uint64_t>(fileSize))) {
        if (error != nullptr) *error = ReadPrecheckMessage();
        return std::nullopt;
    }
    if (npide::acp::LiveAgentReadSizeExceedsFrame(static_cast<std::uint64_t>(fileSize))) {
        if (error != nullptr) *error = InlineReadLimitMessage();
        return std::nullopt;
    }
    std::ifstream input(target, std::ios::binary);
    if (!input.is_open()) {
        if (error != nullptr) *error = "file cannot be read";
        return std::nullopt;
    }
    std::string bytes((std::istreambuf_iterator<char>(input)),
                      std::istreambuf_iterator<char>());
    if (npide::acp::LiveAgentReadSizeExceedsFrame(bytes.size())) {
        if (error != nullptr) *error = InlineReadLimitMessage();
        return std::nullopt;
    }
    return std::make_pair(std::move(bytes), std::int64_t{0});
}

bool LiveAgentHostWiring::openFile(const std::string& path, bool focusTab, bool activateWindow,
                                   std::int64_t* revision, std::string* error) {
    if (error != nullptr) error->clear();
    if (!ensureTrustedWorkspace(error)) return false;
    // The host never steals the foreground: activateWindow is consumed by the
    // bridge policy gate only; focusing a tab inside our own window is enough.
    (void)activateWindow;
    const std::filesystem::path target = ToPath(path);
    std::error_code existsError;
    const bool exists = std::filesystem::exists(target, existsError) && !existsError;
    if (!exists) {
        // LIVE-R13-01: creating a file is a write-scope operation. Prove the
        // target really resolves below the trusted workspace root (junction-safe)
        // before binding an empty document to it.
        std::filesystem::path resolved;
        std::string reason;
        if (!npide::acp::ResolveWorkspacePath(
                npide::path::PathFromUtf8(cachedWorkspaceRootUtf8_), path, &resolved, &reason)) {
            if (error != nullptr) {
                *error = reason.empty() ? std::string("path is outside the trusted workspace")
                                        : std::move(reason);
            }
            return false;
        }
        // Also honor the permission mode for creation (a read-only agent must not
        // be able to conjure new buffers).
        if (!ensureWriteAllowed(error)) return false;
    }
    std::string openError;
    const int index =
        window_.openFileQuietly(target, focusTab, /*createIfMissing=*/true, &openError);
    if (index < 0) {
        if (error != nullptr) {
            *error = openError.empty() ? std::string("file could not be opened")
                                       : std::move(openError);
        }
        return false;
    }
    if (revision != nullptr) {
        const MainWindow::TabState& tab =
            window_.tabs_[static_cast<std::size_t>(index)];
        *revision = RevisionOf(tab.document);
    }
    return true;
}

bool LiveAgentHostWiring::applyEdits(const std::string& path,
                                     const std::vector<npide::acp::LiveAgentEdit>& edits,
                                     std::int64_t expectedRevision,
                                     npide::acp::LiveAgentApplyResult* result,
                                     std::string* error) {
    if (error != nullptr) error->clear();
    if (!ensureTrustedWorkspace(error)) return false;
    if (!ensureWriteAllowed(error)) return false;
    int index = window_.findTabForPath(ToPath(path));
    bool autoOpenedTab = false;
    if (index < 0) {
        // LIVE-R13-01 / BR-108: fs/write_text_file (and a plain editor/applyEdits)
        // must work on files that are not visible in a tab yet. The auto-open also
        // creates brand-new in-workspace files, so external agents can create
        // new code/text files (including new sub-directories on save).
        autoOpenedTab = true;
        std::string openError;
        if (!openFile(path, false, false, nullptr, &openError)) {
            if (error != nullptr) *error = std::move(openError);
            return false;
        }
        index = window_.findTabForPath(ToPath(path));
        if (index < 0) {
            if (error != nullptr) *error = "file is not open in the editor";
            return false;
        }
    }
    MainWindow::TabState& tab = window_.tabs_[static_cast<std::size_t>(index)];
    if (!tab.document) {
        if (error != nullptr) *error = "file is not open in the editor";
        return false;
    }
    if (tab.document->readOnly() || tab.readOnlyLarge) {
        if (error != nullptr) *error = "document is read-only";
        return false;
    }
    const auto currentRevision = RevisionOf(tab.document);
    if (expectedRevision >= 0 && expectedRevision != currentRevision) {
        if (error != nullptr) {
            *error = "revision conflict: expected " + std::to_string(expectedRevision) +
                     ", current " + std::to_string(currentRevision);
        }
        // v1.4.5 (LIVE-R14-04 / BR-113 / RAC-110-④): a tab that was auto-opened
        // by THIS very request must not survive a revision conflict - otherwise a
        // stale agent turn leaves a stray empty tab behind. Only an unmodified
        // tab is rolled back (never a tab the user already typed into).
        if (autoOpenedTab && !tab.document->modified()) {
            window_.closeTabQuietly(index, /*force=*/true, nullptr);
        }
        return false;
    }
    std::vector<npide::TextEdit> converted;
    converted.reserve(edits.size());
    const npide::PieceTable& buffer = tab.document->buffer();
    for (const npide::acp::LiveAgentEdit& edit : edits) {
        // LIVE-R13-03: LiveAgentPosition() is the unit-tested UTF-16 -> byte
        // mapper; kLiveAgentEndOfDocument maps to buffer end (no old last line).
        const npide::Position start =
            npide::acp::LiveAgentPosition(buffer, edit.startLine, edit.startColumn);
        const npide::Position end =
            npide::acp::LiveAgentPosition(buffer, edit.endLine, edit.endColumn);
        const npide::Size startOffset = buffer.offsetAt(start);
        const npide::Size endOffset = buffer.offsetAt(end);
        if (endOffset < startOffset) {
            if (error != nullptr) *error = "edit end precedes edit start";
            return false;
        }
        npide::TextEdit convertedEdit;
        convertedEdit.offset = startOffset;
        convertedEdit.length = endOffset - startOffset;
        convertedEdit.text = edit.newText;
        converted.push_back(std::move(convertedEdit));
    }
    std::sort(converted.begin(), converted.end(),
              [](const npide::TextEdit& lhs, const npide::TextEdit& rhs) {
                  return lhs.offset < rhs.offset;
              });
    for (std::size_t i = 1; i < converted.size(); ++i) {
        if (converted[i].offset < converted[i - 1].offset + converted[i - 1].length) {
            if (error != nullptr) *error = "overlapping edits are not allowed";
            return false;
        }
    }
    tab.document->beginUndoGroup();
    tab.document->applyEdits(converted, true);
    tab.document->endUndoGroup();
    tab.document->notifyStateChanged();
    if (tab.analyzer) {
        tab.analyzer->notifyFullReload();
    }
    window_.editor_.invalidateLayout();
    if (result != nullptr) {
        result->newRevision = RevisionOf(tab.document);
        result->dirty = tab.document->modified();
    }
    const std::string fileName = npide::path::PathToUtf8(tab.document->path().filename());
    // LIVE-R13-12: the dedicated agent hint survives the save/close status update
    // that follows (an ordinary transient message would be overwritten at once).
    window_.setAgentStatusHint("外部 Agent 已编辑 " + fileName + "（可 Ctrl+Z 单步撤销）");
    window_.relayoutAndPaint();
    return true;
}

bool LiveAgentHostWiring::saveFile(const std::string& path, std::string* error) {
    if (error != nullptr) error->clear();
    if (!ensureTrustedWorkspace(error)) return false;
    if (!ensureWriteAllowed(error)) return false;
    const std::filesystem::path root =
        npide::path::PathFromUtf8(cachedWorkspaceRootUtf8_);
    // v1.4.5 (T1.1 / SR-36 / RAC-108): canonicalise the request before any
    // filesystem work. A junction inside the workspace now resolves to its real
    // physical location here, so writing below it is refused with the
    // workspace-boundary error instead of silently escaping the sandbox.
    std::filesystem::path resolved;
    std::string resolveReason;
    if (!npide::acp::ResolveWorkspacePath(root, path, &resolved, &resolveReason)) {
        if (error != nullptr) {
            *error = resolveReason.empty() ? std::string("path escapes the workspace root")
                                           : std::move(resolveReason);
        }
        return false;
    }
    const std::string savePath = npide::path::PathToUtf8(resolved);
    int index = window_.findTabForPath(ToPath(savePath));
    if (index < 0) {
        // LIVE-R13-01: explicit load->save behaviour for a file that exists on
        // disk but is not open in a tab. A path that does not exist and was never
        // created through applyEdits has nothing to save (never silently create an
        // empty file from a bare save miss).
        std::error_code existsError;
        if (!std::filesystem::exists(ToPath(savePath), existsError) || existsError) {
            if (error != nullptr) *error = "file is not open in the editor";
            return false;
        }
        std::string openError;
        if (!openFile(savePath, false, false, nullptr, &openError)) {
            if (error != nullptr) *error = std::move(openError);
            return false;
        }
        index = window_.findTabForPath(ToPath(savePath));
        if (index < 0) {
            if (error != nullptr) *error = "file is not open in the editor";
            return false;
        }
    }
    // saveTabQuietly() re-creates the parent chain level by level and re-checks
    // the canonical boundary immediately before the atomic write (TOCTOU guard).
    return window_.saveTabQuietly(index, error);
}

bool LiveAgentHostWiring::closeFile(const std::string& path, bool force, std::string* error) {
    if (error != nullptr) error->clear();
    if (!ensureTrustedWorkspace(error)) return false;
    const int index = window_.findTabForPath(ToPath(path));
    if (index < 0) {
        if (error != nullptr) *error = "file is not open in the editor";
        return false;
    }
    return window_.closeTabQuietly(index, force, error);
}

npide::acp::Json LiveAgentHostWiring::statusJson() {
    using Json = npide::acp::Json;
    Json status = Json::object();
    status["pid"] = static_cast<std::int64_t>(::GetCurrentProcessId());
    status["foreground"] = window_.hwnd_ != nullptr && ::GetForegroundWindow() == window_.hwnd_;
    status["minimized"] = window_.hwnd_ != nullptr && ::IsIconic(window_.hwnd_) != 0;
    status["workspaceRoot"] = workspaceRoot();

    // LIVE-R13-02 / BR-109: openTabs is an OBJECT array with the five documented
    // keys (v1.4.3 pushed bare path strings, which broke every conforming agent).
    std::vector<npide::acp::OpenTabInfo> openTabs;
    openTabs.reserve(window_.tabs_.size());
    for (const MainWindow::TabState& tab : window_.tabs_) {
        if (!tab.document || tab.document->isUntitled()) continue;
        npide::acp::OpenTabInfo info;
        info.uri = npide::path::PathToUri(tab.document->path());
        info.path = npide::path::PathToUtf8(tab.document->path());
        info.revision = RevisionOf(tab.document);
        info.dirty = tab.document->modified();
        info.languageId = std::string(npide::ToString(tab.document->language()));
        openTabs.push_back(std::move(info));
    }
    status["openTabs"] = npide::acp::BuildOpenTabsJson(openTabs);

    // LIVE-R13-02: activeTab must be explicit on the wire; it is null whenever the
    // active tab is an untitled document (or no tab is active).
    bool hasActivePathTab = false;
    std::string activePath;
    if (window_.activeTab_ >= 0 &&
        static_cast<std::size_t>(window_.activeTab_) < window_.tabs_.size()) {
        const MainWindow::TabState& active =
            window_.tabs_[static_cast<std::size_t>(window_.activeTab_)];
        if (active.document && !active.document->isUntitled()) {
            hasActivePathTab = true;
            activePath = npide::path::PathToUtf8(active.document->path());
        }
    }
    status["activeTab"] = npide::acp::BuildActiveTabJson(hasActivePathTab, activePath);
    return status;
}

void LiveAgentHostWiring::showStatusHint(const std::string& text) {
    // LIVE-R13-12: dedicated 8 s agent hint slot; never a modal, never focus.
    window_.setAgentStatusHint(text);
}

std::filesystem::path LiveAgentHostWiring::ToPath(const std::string& path) {
    return std::filesystem::path(npide::path::PathFromUtf8(path));
}

// ---------------------------------------------------------------------------
// Lifecycle.
// ---------------------------------------------------------------------------
void MainWindow::startLiveAgentBridge() {
    if (liveAgentBridge_ != nullptr && liveAgentBridge_->IsRunning()) {
        return;
    }
    if (services_ == nullptr || !services_->settings.acp.externalAgentApi) {
        return;  // fail-closed default: no listener, no manifest.
    }
    if (workspaceRoot_.empty()) {
        setTransientMessage("外部 Agent 接口未启动：请先打开文件夹");
        return;
    }
    // v1.4.4 (LIVE-R13-05 / SR-34): rebuild the shared ToolchainTrustPolicy
    // snapshot from the CURRENT workspace root on every start (same pattern as the
    // ACP panel). Previously acpTrustPolicy_ was only created when the Agent panel
    // was first opened, so the live bridge ran with nullptr and the removable/UNC
    // blocked-root filter was silently skipped.
    acpTrustPolicy_ = std::make_shared<npide::ToolchainTrustPolicy>(
        npide::ToolchainTrustPolicy::buildContext(
            services_->paths, {npide::path::PathToUtf8(workspaceRoot_)}));
    liveAgentHost_ = std::make_unique<LiveAgentHostWiring>(*this);
    // v1.4.4 (LIVE-R13-08): snapshot the root + policy on the UI thread; the
    // bridge worker only ever reads these immutable values.
    liveAgentHost_->cacheWorkspaceSnapshot(npide::path::PathToUtf8(workspaceRoot_),
                                           acpTrustPolicy_);
    npide::acp::LiveAgentBridgeOptions options;
    options.manifestDirectory = services_->paths.baseDir / "run";
    options.workspaceRoot = npide::path::PathToUtf8(workspaceRoot_);
    liveAgentBridge_ =
        std::make_unique<npide::acp::LiveAgentBridge>(*liveAgentHost_, std::move(options));
    std::string error;
    if (!liveAgentBridge_->Start(&error)) {
        liveAgentBridge_.reset();
        liveAgentHost_.reset();
        setTransientMessage("外部 Agent 接口启动失败：" + error);
        return;
    }
    // v1.4.4 (LIVE-R13-05): the transport may listen (so a non-conforming agent
    // gets a structured -32000 instead of a connection error) but EVERY document
    // operation is refused while the workspace is untrusted. This keeps the
    // untrusted-workspace gate observable in E2E tests.
    if (!workspaceTrusted()) {
        setAgentStatusHint("外部 Agent 接口已开启，但工作区未受信任：读写操作将返回 -32000");
        return;
    }
    setTransientMessage("外部 Agent 接口已开启（仅本机当前用户可连接）");
}

void MainWindow::stopLiveAgentBridge() {
    if (liveAgentBridge_ != nullptr) {
        liveAgentBridge_->Stop();
        liveAgentBridge_.reset();
    }
    liveAgentHost_.reset();
}

bool MainWindow::liveAgentBridgeRunning() const {
    return liveAgentBridge_ != nullptr && liveAgentBridge_->IsRunning();
}

}  // namespace npide::ui
