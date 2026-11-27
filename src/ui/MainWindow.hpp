// SPDX-License-Identifier: MIT
// Main application window: custom opaque chrome + tab strip + menu bar +
// breadcrumb + editor viewport + file tree + build panel + status bar, and the
// command/keyboard router that glues the UI to the editor / intelligence /
// toolchain services.
#pragma once

#include <windows.h>

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <vector>

#include "app/CommandLine.hpp"
#include "core/Settings.hpp"
#include "editor/SearchEngine.hpp"
#include "intelligence/LspTypes.hpp"
#include "intelligence/Types.hpp"
#include "platform/ImeBridge.hpp"
#include "toolchain/ToolchainTypes.hpp"
#include "ui/BreadcrumbBar.hpp"
#include "ui/BuildPanel.hpp"
#include "ui/CommandController.hpp"
#include "ui/AnimationClock.hpp"
#include "ui/ThemedPopupMenu.hpp"
#include "ui/D2DContext.hpp"
#include "ui/EditorViewport.hpp"
#include "ui/FileTreePanel.hpp"
#include "ui/FindReplaceBar.hpp"
#include "ui/FontManager.hpp"
#include "ui/ImageAssets.hpp"
#include "ui/IntelliSensePopup.hpp"
#include "ui/MenuBar.hpp"
#include "ui/QuickJumpPopup.hpp"
#include "ui/Services.hpp"
#include "ui/StatusBar.hpp"
#include "ui/TabBar.hpp"
#include "ui/ThemeManager.hpp"
#include "ui/ToolchainDialog.hpp"
#include "ui/TooltipPopup.hpp"
#include "ui/UiTypes.hpp"
#include "ui/WelcomeView.hpp"
#include "ui/WindowChrome.hpp"

namespace npide {
struct ProbeReport;
struct QuickFix;
class TextDocument;
class DocumentAnalyzer;
class AutoFixEngine;
class DiagnosticBus;
class ConfigStore;
class ToolchainTrustPolicy;
}  // namespace npide

namespace npide::acp {
class LiveAgentBridge;
}  // namespace npide::acp

namespace npide::ui {

// v1.4.3 (EXT-AGENT-01): UI-thread host adapter for the live-agent bridge;
// implemented in MainWindowLiveWiring.cpp and a friend of MainWindow.
class LiveAgentHostWiring;


class SettingsTab;
class ShortcutMapDialog;
// v1.4.0: feature panels. Their .cpp files are owned by the lsp / acp work
// packages; the declarations here are the stable MainWindow contract.
class LspPanel;
class AgentPanel;

class MainWindow {
public:
    MainWindow(HINSTANCE instance, const app::CommandLineOptions& options, UiServices* services);
    ~MainWindow();

    MainWindow(const MainWindow&) = delete;
    MainWindow& operator=(const MainWindow&) = delete;

    int run(int showCommand);
    HWND hwnd() const { return hwnd_; }

    // v1.2.0 T0.2 test-only hook (RAC-47): pure classification of a system key.
    // true  => OS shortcut, must go to DefWindowProcW (Alt+F4/Alt+Space/Alt+Tab)
    // false => route to the app command router (Alt+Up/Down/Z, F10, ...)
    static bool RouteSystemKeyForTest(UINT virtualKey, bool altDown);

    // v1.3.0 (BR-59/UX-R8-03): opens the interactive keyboard-shortcut map.
    // Public because the Help menu handler lives in MainWindowCommands.cpp; the
    // body is implemented in MainWindowShortcutWiring.cpp.
    void openShortcutMapDialog();

    // v1.4.0 (BR-73 / BR-75): LSP status/config panel and ACP agent dock.
    // Bodies live in MainWindowLspWiring.cpp / MainWindowAcpWiring.cpp.
    void openLspStatusPanel();
    void toggleAgentPanel();

    // ---- v1.3.0 BR-67 / UI-R8-02: build preset state + persistence --------
    // The Settings-tab preset callback (setDelegate in initializeSubsystems)
    // performs exactly the same state transition + persist step as the
    // Command::BuildDebugPreset / Command::BuildReleasePreset handlers.
    struct BuildPresetState {
        bool debug = true;
        std::string customFlags;
    };
    static BuildPresetState ResolveBuildPreset(bool debug, const std::string& defaultFlags);
    // Writes/reads "build.debugPreset" + "build.customFlags" through the shared
    // ConfigStore (see MainWindow::saveSettings / initialize); used by the
    // Settings-tab preset callback so the choice survives a restart.
    static void PersistBuildPreset(ConfigStore& config, const BuildPresetState& state);
    static BuildPresetState LoadBuildPreset(const ConfigStore& config);

    // ---- v1.4.4 (LIVE-R13-12 / SR-35): status-hint + UI-task-queue policy ----
    // Lifetime of the live-agent "外部 Agent 已编辑 …（可 Ctrl+Z 单步撤销）" hint.
    // The v1.4.3 code reused the 4 s ordinary transient, so the save/close status
    // update that follows applyEdits() replaced it almost immediately; the hint
    // now owns the status line for its full lifetime instead.
    static constexpr std::uint64_t kAgentStatusHintLifetimeMs = 8000;
    // True while the live-agent hint owns the transient status slot. Pure so the
    // npide_test_ui target can assert the lifetime boundary without an HWND.
    static bool AgentStatusHintActive(std::uint64_t expiresAtTick, std::uint64_t nowTick) {
        return expiresAtTick != 0 && nowTick < expiresAtTick;
    }
    // An ordinary transient message may only replace the status text when no
    // live-agent hint is active; updateStatusBar() re-asserts the hint otherwise.
    static bool TransientMessageMayOverride(std::uint64_t agentHintExpiresAtTick,
                                            std::uint64_t nowTick) {
        return !AgentStatusHintActive(agentHintExpiresAtTick, nowTick);
    }
    // ---- v1.4.5 (LIVE-R14-02 / SR-36 / RAC-109): UI task queue policy --------
    // The v1.4.4 policy ran the producer's callback INLINE on the calling worker
    // thread once the pending queue reached 4096 ("never evict"), which executed
    // tabs_/PieceTable/D2DContext/HWND code off the UI thread (data race / UB).
    // The v1.4.5 policy is strict:
    //   * a callback is executed on the calling thread ONLY when that thread is
    //     uiThreadId_ (recorded in the constructor = the UI thread);
    //   * every other submission is appended to the unbounded critical queue
    //     under taskMutex_ and posted to the window - NEVER dropped, NEVER evicted,
    //     NEVER run on the producer thread;
    //   * ordinary status-refresh traffic (e.g. LSP status changes, external-change
    //     polling) has a dedicated coalescable channel: once its soft limit is hit
    //     the newest submission replaces the older pending one, so noisy producers
    //     cannot grow memory without bound. Critical tasks (live-agent JSON-RPC
    //     host tasks, build results, ...) must never use the coalescable channel.
    static constexpr std::size_t kCoalescableQueueSoftLimit = 4096;
    // Test-only hooks: exercise the production paths above without an HWND. The
    // UI task queue must not silently lose tasks, and updateStatusBar() must not
    // clear the live-agent hint.
    std::size_t UiTaskQueueSelfTest(std::size_t count);
    bool AgentHintSurvivesStatusUpdateForTest(const std::string& message);
    // v1.4.5 (T1.2 / RAC-109): HWND-free queue hooks. Worker threads inject with
    // QueueUiTaskForTest()/QueueUiTaskCoalescableForTest(); the test's main thread
    // (the recorded uiThreadId_) drains with FlushUiTasksForTest().
    DWORD UiThreadIdForTest() const { return uiThreadId_; }
    void QueueUiTaskForTest(std::function<void()> task);
    void QueueUiTaskCoalescableForTest(std::function<void()> task);
    void FlushUiTasksForTest() { flushUiTasks(); }
    std::size_t PendingUiTaskCountForTest();
    // v1.4.5 (T2.1 / BR-112 / RAC-110): HWND-free document/focus/bridge hooks.
    // focusEditor() is the single counted ::SetFocus(hwnd_) entry point so a test
    // can prove that the quiet live-bridge path never steals focus.
    bool NewDocumentForTest(const std::string& initialText = {});
    bool CloseLastTabForTest();         // GUI default: focusWindow = true
    bool CloseLastTabQuietlyForTest();  // live-bridge path: focusWindow = false
    std::size_t TabCountForTest() const { return tabs_.size(); }
    int ActiveTabIndexForTest() const { return activeTab_; }
    bool TabModifiedForTest(int index) const;
    bool IsPathOpenForTest(const std::string& utf8Path) const;
    std::uint64_t FocusCallCountForTest() const { return focusCallCount_; }
    void ResetFocusCallCountForTest() { focusCallCount_ = 0; }
    void SetWorkspaceRootForTest(const std::string& utf8Root);
    std::string WorkspaceRootForTest() const;
    // RAC-110-②: drives the production scanProjectForFile() so the bridge-rebind
    // decision is observed without a real project window.
    void ScanProjectForFileForTest(const std::string& utf8File);
    // Suppresses the real Named Pipe/worker start while still exercising the
    // production decision + call path (used to observe the auto-rebind headless).
    void SetBridgeStartSuppressedForTest(bool suppressed) {
        bridgeStartSuppressedForTest_ = suppressed;
    }
    std::uint64_t BridgeRestartCountForTest() const { return bridgeRestartCount_; }
    void ResetBridgeRestartCountForTest() { bridgeRestartCount_ = 0; }

private:
    struct TabState {
        std::shared_ptr<TextDocument> document;
        std::unique_ptr<DocumentAnalyzer> analyzer;
        std::unique_ptr<AutoFixEngine> autoFix;
        Caret caret;
        float scrollY = 0.0f;
        bool externalChange = false;
        bool externalDeleted = false;
        bool readOnlyLarge = false;
    };

    struct BuildEvent {
        enum class Kind { OutputLine, Diagnostic, Finished, RunFinished } kind = Kind::OutputLine;
        std::string text;
        bool isStderr = false;
        int exitCode = 0;
        bool cancelled = false;
        bool timedOut = false;
        std::string file;
        int line = 0;
        int column = 0;
        int severity = 0;
        std::string code;
        std::string message;
        std::string banner;
        std::uint64_t durationMs = 0;
        std::vector<ProblemRow> problems;
    };

    // v1.2.0 xref debounce timer ids / delays shared with the command file.
    static constexpr UINT_PTR kTimerSymbolHighlight = 11;
    static constexpr UINT_PTR kTimerIndexUpdate = 12;
    static constexpr UINT_PTR kTimerSemanticTokens = 13;
    static constexpr UINT kSymbolHighlightDebounceMs = 120;
    static constexpr UINT kIndexUpdateDebounceMs = 180;
    static constexpr UINT kSemanticTokenDebounceMs = 260;

    // ---- window plumbing ------------------------------------------------
    static LRESULT CALLBACK StaticWndProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam);
    LRESULT wndProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam);
    bool registerWindowClass();
    bool createWindow();
    void initializeSubsystems();
    void shutdown();
    void createAnalyzers();

    // ---- layout / painting -----------------------------------------------
    void computeLayout();
    void paint();
    void invalidateAll();
    void invalidateEditor();
    void relayoutAndPaint();
    void updateWindowTitle();
    void applyTheme();
    void restoreWindowPlacement();
    void saveWindowPlacement();

    // ---- events ------------------------------------------------------------
    void onSize();
    void onDpiChanged(UINT dpi, const RECT* suggested);
    void onKeyDown(WPARAM virtualKey);
    void onChar(wchar_t character);
    // TRUE when the caret sits right after ./->/:: (member completion context).
    bool isMemberAccessContext() const;
    void onMouseDown(PointF point, MouseButton button, int clickCount);
    void onMouseMove(PointF point, bool dragging);
    void onMouseUp(PointF point, MouseButton button);
    void onMouseWheel(PointF point, float delta);
    void updateSplitterHover(PointF point);
    void persistLayoutSizes();
    void onTimer(UINT_PTR timerId);
    // v1.3.0 (BR-59/UX-R8-03): configurable keyboard bindings.
    // Defined in MainWindowShortcutWiring.cpp (owned by the shortcut-map task).
    void applyKeybindingOverrides();
    // 0 = window focused, 1 = still focused; 0.65 = unfocused (WM_ACTIVATE).
    float windowFocusDim() const { return animClock_.value(0); }
    void onSettingChange();
    void onImeStartComposition();
    void onImeComposition(WPARAM wParam, LPARAM lParam);
    void onImeEndComposition();
    void onQueuedTasks();
    void queueUiTask(std::function<void()> task);
    // v1.4.5 (T1.2 / SR-36): only ordinary status-refresh producers may use this
    // channel; it coalesces (newest wins) instead of growing the critical queue.
    void queueUiTaskCoalescable(std::function<void()> task);
    void flushUiTasks();

    // ---- document / tab management ---------------------------------------
    // v1.4.5 (T2.1 / BR-112): focusWindow=false lets background/live-bridge
    // callers rebuild the editor without stealing the foreground focus.
    void newDocument(const std::string& initialText = {}, bool focusWindow = true);
    // The only ::SetFocus(hwnd_) entry point for the document/tab paths; counted
    // so tests can prove the quiet close path never focuses the window.
    void focusEditor();
    // Origin of an open request: only command-line paths may show the CLI
    // quoting hint; GUI sources must receive Win32-actionable advice instead
    // (FUNC-R4-01 / BR-15).
public:
    enum class FileOpenSource {
        CommandLine,
        FileDialog,
        TreeView,
        Recent,
        Forwarded,
        Settings,
        Internal,
    };
private:
    void openFile(const std::filesystem::path& path, const std::optional<Position>& position,
                  FileOpenSource source = FileOpenSource::Internal);
    void openFolder(const std::filesystem::path& path);
    void activateTab(int index);
    // Returns true when the tab was actually closed (false when the user
    // cancelled a save prompt or saving failed).
    bool closeTab(int index, bool force, bool focusWindow = true);
    void closeActiveTab();
    void saveActive();
    void saveActiveAs();
    bool saveTab(int index);
    int findTabForPath(const std::filesystem::path& path) const;
    void updateTabStrip();
    void storeActiveEditorState();
    void loadActiveEditorState();
    bool closeAllTabsForExit();
    int activeTabIndex() const { return activeTab_; }
    TabState* activeTab();

    // ---- session / drafts ------------------------------------------------
    void restoreSession();
    // v1.4.4 (LIVE-R13-01/06 / BR-108/BR-110): non-interactive document
    // primitives used by the live-agent host. They never show a message box,
    // never steal focus, and report failures through `error` only.
    // `openFileQuietly` returns the tab index (or -1). `createIfMissing` binds a
    // brand-new empty document to a trusted in-workspace path (no disk write
    // until save). Implemented in MainWindowLiveWiring.cpp.
    int openFileQuietly(const std::filesystem::path& path, bool focusTab, bool createIfMissing,
                        std::string* error);
    bool saveTabQuietly(int index, std::string* error);
    bool closeTabQuietly(int index, bool force, std::string* error);
    // v1.4.4 (LIVE-R13-08 / SR-35): restart the live-agent bridge after the
    // workspace root changed (openFolder) or stop it (CloseFolder/shutdown).
    void restartLiveAgentBridgeForWorkspace();
    // v1.4.3 (EXT-AGENT-01): lifecycle of the opt-in live-agent interface.
    void startLiveAgentBridge();
    void stopLiveAgentBridge();
    bool liveAgentBridgeRunning() const;
    void saveSessionState();
    void scheduleDraftSave();
    void flushDrafts();

    // ---- external changes ------------------------------------------------
    void pollExternalChanges();
    void scheduleExternalPoll();
    void watchActiveDocument();

    // ---- commands / menus --------------------------------------------------
    void buildMenus();
    void bindCommands();
    // v1.3.0 BR-59: binds the commands that were hard-coded Alt+F12/Alt+Left/
    // Alt+Right branches in onKeyDown before the configurable shortcut table.
    // (bindCommands() itself lives in MainWindowCommands.cpp, owned elsewhere;
    // this companion is called immediately after it.)
    void bindNavigationCommands();
    void updateCommandStates();
    void executeCommand(Command command);
    void openMenuBarMenu(int index,
                         ThemedPopupMenu::OpenTrigger trigger =
                             ThemedPopupMenu::OpenTrigger::LeftClick);
    void showCommandPalette();

    // ---- panels / view ------------------------------------------------------
    void toggleSidebar();
    void toggleBuildPanel();
    void toggleFocusMode();
    void toggleBreadcrumb();
    void setThemeMode(ThemeMode mode);
    // GUI-SYS-03: activate one of the five named built-in themes and persist it
    // in appearance.themeName (unknown -> preserved by ConfigStore).
    void applyThemeName(const std::string& name);
    void cycleTheme();
    void zoomBy(int steps);
    void updateStatusBar();
    void onStatusRegionClick(int region);
    void setTransientMessage(std::string message);
    // v1.4.4 (LIVE-R13-12 / SR-35): dedicated 8 s live-agent edit hint that
    // ordinary save/close status updates and updateStatusBar() must not clear.
    void setAgentStatusHint(std::string message);
    void refreshFileTree();

    // ---- workspace trust -----------------------------------------------------
    void updateTrustBanner();
    void trustWorkspace();
    bool workspaceTrusted() const;
    void scanProjectForFile(const std::filesystem::path& file);

    // ---- breadcrumb -----------------------------------------------------------
    void rebuildBreadcrumbs();
    void onBreadcrumbPathClicked(int pathIndex);
    void onBreadcrumbSymbolClicked(int symbolIndex);
    void showOutlinePopup();
    void showQuickOpenPopup();
    // v1.1.0 U1.5: empty-workspace welcome page (own D2D painting + hit test).
    bool welcomeShouldShow() const;
    void refreshWelcomeRecentFiles();
    void showWorkspaceSymbolPopup();
    // v1.4.0 (BR-76): explicit trigger source - keyboard chords must not be
    // inferred from GetKeyState() (a non-Ctrl trigger used to swallow the
    // first click). Mouse entry points pass false.
    void showQuickFixMenu(bool fromKeyboard = false);
    void showGoToLinePrompt();
    std::vector<PopupItem> buildPathPopupItems(int pathIndex);
    std::vector<PopupItem> buildOutlineItems();

    // ---- find / replace -------------------------------------------------------
    void showFindBar(bool replaceMode);
    void hideFindBar();
    void onFindPatternChanged(std::string_view pattern, const SearchOptions& options);
    void performFind(bool forward, bool fromStart);
    void replaceCurrentMatch();
    void replaceAllMatches();
    void updateFindHighlights();

    // ---- completion -------------------------------------------------------------
    void triggerCompletion(Size offset, bool explicitRequest);
    void hideCompletion();
    void acceptCompletion(const CompletionItem& item);

    // ---- diagnostics -------------------------------------------------------------
    std::vector<Diagnostic> activeDiagnostics();
    void publishBuildDiagnostics(std::vector<ProblemRow> problems);
    void publishSyntaxDiagnostics();

    // ---- build -------------------------------------------------------------------
    void startBuild(bool runAfter);
    void stopBuild();
    void onBuildEventQueueMessage();
    void queueBuildEvent(BuildEvent event);
    void refreshToolchain(bool force);
    void openToolchainDialog();
    void onToolchainProbeFinished(const ProbeReport& report);
    // FUNC-R4-05: match --profile against the probe snapshot and activate it.
    void applyToolchainProfile();
    // Merge user-approved manual L3 entries into a probed snapshot.
    std::shared_ptr<ToolchainSnapshot> mergeManualToolchains(
        std::shared_ptr<const ToolchainSnapshot> base) const;

    // ---- navigation ---------------------------------------------------------------
    void goToDefinition();
    void findReferences();
    void openLocation(const std::string& file, int line, int column);
    void openDocumentAt(const std::filesystem::path& file, Position position);
    void navigateBack();
    void navigateForward();

    // ---- editor callbacks -----------------------------------------------------------
    void onEditorDocumentEdited();
    void onEditorCaretChanged();
    void onEditorSelectionChanged();
    void onEditorScrollChanged();
    void onEditorCompletionRequested(Size offset, bool explicitRequest);
    void onEditorContextMenu(PointF clientPoint, bool fromKeyboard);
    void updateEditorForActiveTab();
    void notifyLspDocumentOpen(TabState& tab);

    // ---- v1.2.0 xref surface (T2.1 / T2.2 / T2.3 / T0.3 / T0.4) -------------------
    // 120 ms debounced same-symbol read/write highlight of the caret word.
    void scheduleSymbolHighlight();
    void refreshSymbolHighlightNow();
    // Dual-source identifier hover card (LSP hover first, then index/resolver).
    void requestHoverCardFor(const std::string& word, PointF anchor);
    void clearHoverCard();
    void onEditorSignatureHelpRequested(Size offset);
    void onEditorCodeLensActivated(Size offset);
    void rebuildCodeLens();
    // Alt+F12 read-only peek of the definition (line +/- 10).
    void peekDefinition();
    void showPeekPreviewFor(const std::string& file, int line);
    // 180 ms debounced background workspace-index update (T0.3 ④).
    void scheduleWorkspaceIndexUpdate();
    void flushWorkspaceIndexUpdate();
    // T0.4 asynchronous semantic-token overlay with generation checks.
    void scheduleSemanticTokens();
    void requestSemanticTokensNow();
    // Feeds ContextDependencyResolver #include/import results to the LSP
    // manager and WorkspaceSymbolIndex ranking (T0.3 ④).
    void applyPreferredDependencyFiles();
    // Cold-start race fix (T0.3 ③): re-send didOpen for already opened tabs
    // once server discovery finished.
    void reopenLspDocuments();
    // Applies the enableLsp / enableWorkspaceIndex switches at runtime.
    void applyIntelligenceToggles();
    // Starts the workspace index only once per workspace root (start() always
    // rebuilds from scratch, so it must never run on every settings change).
    void ensureWorkspaceIndexStarted();
    // Pushes the current caret location onto the Alt+Left/Right history stack.
    void pushNavigationHistory();
    // v1.2.0 T2.3: merges LSP textDocument/references hits into the SearchResults
    // panel opened by findReferences() (LSP priority, dedup by file+line+col).
    void mergeLspReferences(const std::string& word, std::vector<LspLocation> locations);

    // ---- misc ------------------------------------------------------------------------
    void showAbout();
    void showShortcuts();
    // R1.2: exact width of the app icon + "NotePad-LiteIDE" brand label.
    float productLabelWidth();
    // R1.3: visible desktop work area expressed in client-space DIPs, used to
    // keep popups (quick jump / completion) inside the current monitor.
    RectF popupWorkAreaDip() const;
    // R1.4 / NP-01: hand a tab over to a brand new process window.
    void detachTabToNewWindow(int index, POINT screenPoint);
    // R1.6: safe detached process launch with dynamic path buffer and the
    // platform argument quoting helpers (placeholder until
    // ProcessRunner::launchDetached lands in src/platform).
    bool launchDetachedInstance(const std::vector<std::string>& utf8Arguments,
                                std::string* error);
    // IME automation hook: reports the composition window coordinate versus the
    // theoretical caret coordinate as one machine-readable JSON line.
    void runImeSelfTest();
    void beginSmoke();
    void finishBenchmark();
    // R3.3 / BR-08: drop resident pages once the UI is idle or minimized (no
    // state is lost; the operating system pages regions back in on demand).
    void trimWorkingSet();
    void scheduleIdleTrim();
    // Lazily materialise the workspace file tree only when the sidebar is shown.
    void ensureFileTreeLoaded();
    static void sampleProcessMemory(double* workingSetMb, double* privateMb);
    void saveSettings();
    // Re-reads config.json from disk and applies theme/font/word-wrap/
    // breadcrumb/file-tree/window-layout live (FUNC-R4-02).
    void applyHotReloadedSettings();
    // Screen-space anchor for a status-bar region (DIP -> physical px ->
    // ClientToScreen -> work-area clamp); used by the encoding/EOL/language
    // popup menus (UI-R4-01).
    POINT statusRegionAnchor(int region) const;
    // Shows the theme-drawn popup and returns the selected item id (0 = cancel).
    UINT showThemedMenu(std::vector<ThemedMenuItem> items, POINT screenAnchor, bool above,
                        ThemedPopupMenu::OpenTrigger trigger =
                            ThemedPopupMenu::OpenTrigger::Keyboard);
    // v1.3.0 BR-57: Settings-tab font dropdown -> real themed popup under the
    // control; selecting an entry hot-applies + persists the editor font.
    void showFontFamilyMenu(RectF anchor, const std::vector<std::string>& choices,
                            const std::string& current);
    // v1.3.0 BR-58: the tab strip "v" button -> full open-tab list popup.
    void showAllTabsMenu(RectF anchor);
    // v1.1.0 U4.3: hover tooltip target for the current mouse position (tab full
    // path, breadcrumb symbol/ellipsis, status-bar segment detail + toolchain).
    void updateTooltip(PointF point);
    std::wstring statusTooltipText(int region);
    void openSettingsTab();
    void closeSettingsTab();
    void applySettingsFromTab(const AppSettings& settings, const std::string& themeName);
    void openConfigJsonSource();
    bool configJsonDirtyInEditor() const;
    // Default compiler flags for the active toolchain family (FUNC-R4-04).
    std::string defaultBuildFlags(bool debugPreset) const;
    void updateRecentFiles(const std::filesystem::path& file);
    void openRecentFile(int index);
    std::string displayTitleForTab(int index) const;
    std::string buildToolchainStatusText();
    // Active toolchain for the status capsule; also drives the L1/L2/L3 safety
    // dot (StatusState::toolchainTrust) added by the status-bar work.
    const ToolchainInfo* activeToolchainInfo();
    void refreshToolchainCapsule();
    LRESULT hitTestNc(POINT screenPoint);
    void handleCaptionClick(PointF point);
    void drawCaptionButtons(D2DContext& context);
    void drawTrustBanner(D2DContext& context);
    void drawExternalChangeBanner(D2DContext& context);
    void handleTrustBannerClick(PointF point);
    void handleExternalBannerClick(PointF point);
    void handleCaptionButton(PointF point);
    static int MixDpi(int value, UINT dpi);
    float scale() const;

    // ---- members ---------------------------------------------------------------
    HINSTANCE instance_ = nullptr;
    UiServices* services_ = nullptr;
    app::CommandLineOptions options_;
    HWND hwnd_ = nullptr;
    bool quitting_ = false;
    // v1.4.0 (RAC-61): --fold-line screenshot aid target (1-based, 0 = off).
    int foldShotLine_ = 0;
    int foldShotAttempts_ = 0;
    UINT dpi_ = 96;
    int exitCode_ = 0;

    AnimationClock animClock_;
    ThemedPopupMenu themedPopup_;
    std::unique_ptr<SettingsTab> settingsTab_;
    // v1.3.0 (BR-59/UX-R8-03): lazily created interactive shortcut map window.
    std::unique_ptr<ShortcutMapDialog> shortcutDialog_;
    // v1.4.0: lazily created overlays (owned by their wiring files).
    std::unique_ptr<LspPanel> lspPanel_;
    std::unique_ptr<AgentPanel> agentPanel_;
    bool settingsVisible_ = false;
    WindowChrome chrome_;
    D2DContext d2d_;
    FontManager fonts_;
    ThemeManager theme_;
    ImageAssets icons_;
    CommandController commands_;

    TabBar tabBar_;
    MenuBar menuBar_;
    EditorViewport editor_;
    StatusBar statusBar_;
    BreadcrumbBar breadcrumb_;
    WelcomeView welcome_;
    bool welcomeVisible_ = false;
    TooltipPopup tooltip_;
    FileTreePanel fileTree_;
    BuildPanel buildPanel_;
    QuickJumpPopup quickJump_;
    IntelliSensePopup intelliSense_;
    FindReplaceBar findBar_;
    ToolchainDialog toolchainDialog_;

    std::vector<TabState> tabs_;
    int activeTab_ = -1;
    std::filesystem::path workspaceRoot_;
    // v1.4.1 (ACP-R10-02 / RAC-75): rebuilt from the current workspace root on
    // every ACP launch so switching folders can never reuse a stale trust policy.
    std::shared_ptr<npide::ToolchainTrustPolicy> acpTrustPolicy_;
    // v1.4.3 (EXT-AGENT-01 / SR-32 / RAC-99): opt-in live-agent Named Pipe bridge.
    // Started only when settings.acp.externalAgentApi is enabled (fail-closed);
    // the host adapter dispatches every document mutation onto the UI thread.
    friend class LiveAgentHostWiring;
    std::unique_ptr<LiveAgentHostWiring> liveAgentHost_;
    std::unique_ptr<npide::acp::LiveAgentBridge> liveAgentBridge_;
    std::string projectBuildSystem_;
    bool projectScanned_ = false;

    // Layout.
    RectF titleBarRect_;
    RectF menuRect_;
    RectF bannerRect_;
    RectF breadcrumbRect_;
    RectF sidebarRect_;
    RectF editorRect_;
    RectF buildPanelRect_;
    RectF statusRect_;
    RectF captionButtonsRect_;
    bool sidebarVisible_ = false;
    bool buildPanelVisible_ = false;
    // GUI-PNL-01 / U2.1: resizable side bar (200-460 DIP) and bottom panel
    // (110 DIP .. 60% of window height) with a 4 DIP drag hot zone.
    float sidebarWidthDip_ = 250.0f;
    float panelHeightDip_ = 240.0f;
    // U2.3: build-panel maximize toggle requested by the panel's own button.
    bool buildPanelMaximized_ = false;
    int resizeDragMode_ = 0;  // 0 none, 1 sidebar, 2 bottom panel
    PointF resizeDragOrigin_{};
    float resizeDragStartSize_ = 0.0f;
    bool hoverSidebarSplitter_ = false;
    bool hoverPanelSplitter_ = false;
    RectF sidebarSplitterRect_{};
    RectF panelSplitterRect_{};
    bool breadcrumbVisible_ = true;
    bool focusMode_ = false;
    bool trustBannerVisible_ = false;
    bool externalBannerVisible_ = false;
    std::string externalBannerFile_;
    bool hasExternalBanner_ = false;
    bool cursorText_ = false;

    // Find.
    SearchEngine findEngine_;
    std::vector<SearchMatch> findMatches_;
    Size findCurrentMatch_ = 0;
    bool findVisible_ = false;
    bool findReplaceMode_ = false;

    // Build.
    bool building_ = false;
    bool buildRunAfter_ = false;
    std::filesystem::path lastBuiltExecutable_;
    std::shared_ptr<const ToolchainSnapshot> toolchainSnapshot_;
    bool toolchainRefreshing_ = false;
    std::string activeToolchainId_;
    std::string customBuildFlags_;
    bool buildDebugPreset_ = true;
    // Set when the user saved an invalid config.json: keep the old settings and
    // never overwrite the broken file during shutdown (FUNC-R4-02).
    bool configReloadFailed_ = false;
    // Directory represented by each breadcrumb path segment (UI-R4-02).
    std::vector<std::filesystem::path> breadcrumbDirectories_;
    bool profileApplied_ = false;
    bool lastBuildOk_ = false;

    // Async UI task queue (build callbacks / probe / LSP callbacks land here).
    std::mutex taskMutex_;
    std::vector<std::function<void()>> pendingTasks_;
    // v1.4.5 (T1.2 / SR-36): single-slot low-priority coalescable channel; the
    // newest status-refresh callback replaces the still-pending one.
    std::function<void()> coalescableTask_;
    // Thread that owns every UI callback (recorded in the constructor).
    DWORD uiThreadId_ = 0;
    // v1.4.5 (T2.1 / RAC-110) observability for the HWND-free UI regression tests.
    std::uint64_t focusCallCount_ = 0;
    std::uint64_t bridgeRestartCount_ = 0;
    bool bridgeStartSuppressedForTest_ = false;
    std::mutex buildEventMutex_;
    std::vector<BuildEvent> buildEvents_;

    // Timers.
    UINT_PTR caretTimer_ = 0;
    UINT_PTR draftTimer_ = 0;
    UINT_PTR externalTimer_ = 0;
    UINT_PTR breadcrumbTimer_ = 0;
    UINT_PTR smokeTimer_ = 0;
    UINT_PTR messageTimer_ = 0;
    // v1.4.4 (LIVE-R13-12): dedicated agent-edit hint; expiry tick 0 => inactive.
    std::string agentStatusHint_;
    std::uint64_t agentStatusHintExpiresTick_ = 0;
    UINT_PTR agentHintTimer_ = 0;
    bool draftPending_ = false;
    bool breadcrumbPending_ = false;
    UINT_PTR idleTrimTimer_ = 0;
    UINT_PTR benchmarkTimer_ = 0;
    UINT_PTR statusPulseTimer_ = 0;
    // v1.2.0: xref / index / semantic-token debounce timers.
    UINT_PTR symbolTimer_ = 0;
    UINT_PTR indexTimer_ = 0;
    UINT_PTR semanticTimer_ = 0;
    std::uint64_t semanticGeneration_ = 0;
    std::uint64_t hoverGeneration_ = 0;
    std::uint64_t signatureGeneration_ = 0;
    std::string pendingIndexFile_;
    bool pendingIndexDirty_ = false;
    // De-duplication / one-shot guards for the xref services.
    std::string hoverRequestedWord_;
    std::filesystem::path indexedWorkspaceRoot_;
    std::filesystem::path resolverConfiguredRoot_;
    // Lifetime token for the DiagnosticBus listener (the bus outlives the window
    // and has no removeListener API).
    std::shared_ptr<std::atomic<HWND>> liveWindow_;
    ULONGLONG lastActivityTick_ = 0;
    bool idleTrimScheduled_ = false;
    double benchmarkWsInitialMb_ = 0.0;
    bool fileTreeLoaded_ = false;

    // IME.
    ImeBridge imeBridge_;

    // Workspace search results.
    bool workspaceSearching_ = false;
    // Documents already handed to the LSP server (avoid duplicate didOpen).
    std::set<std::string> lspOpenedFiles_;
    std::size_t lspServerCount_ = 0;

    // Navigation history.
    std::vector<std::pair<std::string, Position>> navigationHistory_;
    std::size_t navigationIndex_ = 0;
    bool navigating_ = false;

    // Smoke / benchmark.
    LONGLONG qpcFrequency_ = 0;
    LONGLONG qpcStart_ = 0;
    LONGLONG qpcFirstPaint_ = 0;
    ULONGLONG smokeDeadline_ = 0;
    int smokeFrameCount_ = 0;
    bool benchmarkReporting_ = false;
    bool firstPaintRecorded_ = false;
    bool targetsRestoredFromSession_ = false;
    bool trackingMouse_ = false;
    bool suppressEditorCallbacks_ = false;

    // RAC-07 debug hook: NPIDE_DEBUG_DPI forces the layout/font DPI so the
    // screenshot tool can validate 150%/200% layouts on any monitor.
    bool debugDpiOverride_ = false;
    UINT debugDpiValue_ = 96;

    // Client size in DIPs (pixels / dpi scale).
    float clientWidthDip_ = 0.0f;
    float clientHeightDip_ = 0.0f;

    // Hover / pressed state for custom caption buttons (0 = none, 1 = min,
    // 2 = max/restore, 3 = close) and banner buttons.
    int hoverCaptionButton_ = 0;
    RectF trustButtonRect_;
    RectF reloadButtonRect_;
    RectF keepButtonRect_;
    PointF hoverPoint_{};
};

}  // namespace npide::ui
