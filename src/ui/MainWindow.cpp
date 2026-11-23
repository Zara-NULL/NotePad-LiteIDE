// SPDX-License-Identifier: MIT
// Main window: lifecycle, custom Mica chrome, layout, painting and input route.
#include "ui/MainWindow.hpp"

#include <dwmapi.h>
#include <imm.h>
#include <psapi.h>
#include <shellapi.h>
#include <windowsx.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <cstring>
#include <string>
#include <utility>

#include "core/Encoding.hpp"
#include "core/LanguageId.hpp"
#include "core/PathUtil.hpp"
#include "core/SessionManager.hpp"
#include "core/StringUtil.hpp"
#include "core/ThreadPool.hpp"
#include "editor/TextDocument.hpp"
#include "intelligence/AutoFixEngine.hpp"
#include "intelligence/CompletionEngine.hpp"
#include "intelligence/DiagnosticBus.hpp"
#include "intelligence/DocumentAnalyzer.hpp"
#include "intelligence/LspManager.hpp"
#include "intelligence/ProjectRootSniffer.hpp"
#include "intelligence/WorkspaceSymbolIndex.hpp"
#include "platform/AtomicFileWriter.hpp"
#include "platform/Dpi.hpp"
#include "platform/FileWatcher.hpp"
#include "platform/ImeBridge.hpp"
#include "platform/KnownFolders.hpp"
#include "platform/ProcessRunner.hpp"
#include "security/Limits.hpp"
#include "security/WorkspaceTrust.hpp"
#include "toolchain/BuildManager.hpp"
#include "toolchain/ToolchainCache.hpp"
#include "toolchain/ToolchainProber.hpp"

#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "psapi.lib")

namespace npide::ui {
namespace {

constexpr wchar_t kWindowClass[] = L"NoteIDE.MainWindow";
constexpr UINT kMessageQueuedTasks = WM_APP + 1;
constexpr UINT kMessageBuildEvents = WM_APP + 2;
constexpr UINT kMessageDiagnosticsChanged = WM_APP + 3;

constexpr UINT_PTR kTimerCaret = 1;
constexpr UINT_PTR kTimerDraft = 2;
constexpr UINT_PTR kTimerExternal = 3;
constexpr UINT_PTR kTimerBreadcrumb = 4;
constexpr UINT_PTR kTimerSmoke = 5;
constexpr UINT_PTR kTimerMessage = 6;
constexpr UINT_PTR kTimerIdleTrim = 7;
constexpr UINT_PTR kTimerBenchmark = 8;

constexpr float kTitleBarHeight = 40.0f;
constexpr float kMenuBarHeight = 28.0f;
constexpr float kBannerHeight = 34.0f;
constexpr float kBreadcrumbHeight = 26.0f;
constexpr float kStatusBarHeight = 28.0f;
constexpr float kSidebarWidth = 250.0f;
constexpr float kCaptionButtonWidth = 46.0f;
constexpr float kCaptionAreaWidth = kCaptionButtonWidth * 3.0f;


std::string PathToUtf8(const std::filesystem::path& path) {
    return npide::path::PathToUtf8(path);
}



}  // namespace



MainWindow::MainWindow(HINSTANCE instance, const app::CommandLineOptions& options,
                       UiServices* services)
    : instance_(instance), services_(services), options_(options) {
    ::QueryPerformanceFrequency(reinterpret_cast<LARGE_INTEGER*>(&qpcFrequency_));
    ::QueryPerformanceCounter(reinterpret_cast<LARGE_INTEGER*>(&qpcStart_));
    if (services_ == nullptr) {
        static UiServices fallback;
        services_ = &fallback;
    }
    dpi_ = 96;
}

MainWindow::~MainWindow() {
    if (hwnd_ != nullptr) {
        // R1.6 / UI-DEF-06: always release every timer the window may own.
        ::KillTimer(hwnd_, kTimerCaret);
        ::KillTimer(hwnd_, kTimerDraft);
        ::KillTimer(hwnd_, kTimerExternal);
        ::KillTimer(hwnd_, kTimerBreadcrumb);
        ::KillTimer(hwnd_, kTimerSmoke);
        ::KillTimer(hwnd_, kTimerMessage);
        ::KillTimer(hwnd_, kTimerIdleTrim);
        ::KillTimer(hwnd_, kTimerBenchmark);
        caretTimer_ = 0;
        draftTimer_ = 0;
        externalTimer_ = 0;
        breadcrumbTimer_ = 0;
        smokeTimer_ = 0;
        messageTimer_ = 0;
        idleTrimTimer_ = 0;
        benchmarkTimer_ = 0;
        idleTrimScheduled_ = false;
    }
    if (liveWindow_) liveWindow_->store(nullptr);
    editor_.setDocument(nullptr, nullptr);
}

int MainWindow::run(int showCommand) {
    if (!registerWindowClass()) return 1;
    if (!createWindow()) return 1;
    if (!options_.benchmarkMode) {
        ::ShowWindow(hwnd_, showCommand == 0 ? SW_SHOWDEFAULT : showCommand);
        ::UpdateWindow(hwnd_);
    }
    MSG message{};
    while (::GetMessageW(&message, nullptr, 0, 0) > 0) {
        ::TranslateMessage(&message);
        ::DispatchMessageW(&message);
    }
    return exitCode_ != 0 ? exitCode_ : static_cast<int>(message.wParam);
}

bool MainWindow::registerWindowClass() {
    WNDCLASSEXW windowClass{};
    windowClass.cbSize = sizeof(windowClass);
    windowClass.style = CS_DBLCLKS;
    windowClass.lpfnWndProc = &MainWindow::StaticWndProc;
    windowClass.hInstance = instance_;
    windowClass.hIcon = ::LoadIconW(instance_, MAKEINTRESOURCEW(1));
    windowClass.hIconSm = windowClass.hIcon;
    windowClass.hCursor = ::LoadCursorW(nullptr, IDC_ARROW);
    windowClass.lpszClassName = kWindowClass;
    if (::RegisterClassExW(&windowClass) == 0) {
        return ::GetLastError() == ERROR_CLASS_ALREADY_EXISTS;
    }
    return true;
}

bool MainWindow::createWindow() {
    npide::dpi::enablePerMonitorV2();
    const int requestedWidthPx = ::MulDiv(1240, static_cast<int>(dpi_), 96);
    const int requestedHeightPx = ::MulDiv(820, static_cast<int>(dpi_), 96);
    // Clamp to the current monitor work area (HiDPI laptops / 125% scaling).
    RECT workArea{};
    ::SystemParametersInfoW(SPI_GETWORKAREA, 0, &workArea, 0);
    const int workWidth = std::max<LONG>(320, workArea.right - workArea.left - 24);
    const int workHeight = std::max<LONG>(240, workArea.bottom - workArea.top - 24);
    const int initialWidthPx = std::min(requestedWidthPx, static_cast<int>(workWidth));
    const int initialHeightPx = std::min(requestedHeightPx, static_cast<int>(workHeight));
    // Product default is the opaque HwndRenderTarget (NFR-01 P0). The
    // DirectComposition Mica path is opt-in only: NPIDE_RENDERER=composition.
    // Only the composition opt-in needs WS_EX_NOREDIRECTIONBITMAP.
    bool requestComposition = false;
    {
        wchar_t mode[32]{};
        const DWORD n = ::GetEnvironmentVariableW(L"NPIDE_RENDERER", mode, 32);
        requestComposition = n > 0 && (mode[0] == L'c' || mode[0] == L'C');
    }
    const DWORD windowExStyle = requestComposition ? WS_EX_NOREDIRECTIONBITMAP : 0;
    hwnd_ = ::CreateWindowExW(windowExStyle, kWindowClass, L"NotePad-LiteIDE", WS_OVERLAPPEDWINDOW,
                              CW_USEDEFAULT, CW_USEDEFAULT, initialWidthPx, initialHeightPx,
                              nullptr, nullptr, instance_, this);
    if (hwnd_ == nullptr) return false;
    // UI-NEW: async diagnostic producers (tree-sitter/LSP/build) must refresh
    // the status bar and tab badges. The bus can notify from a worker thread, so
    // only post a message; a token guards against posting to a dead window.
    liveWindow_ = std::make_shared<std::atomic<HWND>>(hwnd_);
    if (services_->diagnostics) {
        std::weak_ptr<std::atomic<HWND>> weakWindow = liveWindow_;
        services_->diagnostics->addListener([weakWindow](std::string_view) {
            const auto window = weakWindow.lock();
            if (!window) return;
            const HWND target = window->load();
            if (target != nullptr) ::PostMessageW(target, kMessageDiagnosticsChanged, 0, 0);
        });
    }
    dpi_ = ::GetDpiForWindow(hwnd_);
    bool debugDpiValid = false;
    {
        wchar_t value[16]{};
        const DWORD length = ::GetEnvironmentVariableW(L"NPIDE_DEBUG_DPI", value, 16);
        if (length > 0) {
            const int parsed = ::_wtoi(value);
            // Accept either an absolute DPI (96/120/144/192...) or a scaling
            // percentage (125/150/200), which is what the screenshot wrapper
            // passes: NPIDE_DEBUG_DPI=150 / 200.
            int resolvedDpi = 0;
            const int knownDpis[] = {96, 120, 144, 168, 192, 216, 240, 288, 336, 384};
            bool isKnownDpi = false;
            for (const int candidate : knownDpis) {
                if (parsed == candidate) {
                    isKnownDpi = true;
                    break;
                }
            }
            if (isKnownDpi) {
                resolvedDpi = parsed;
            } else if (parsed >= 50 && parsed <= 400) {
                resolvedDpi = static_cast<int>(std::lround(96.0 * parsed / 100.0));
            }
            if (resolvedDpi >= 72 && resolvedDpi <= 480) {
                dpi_ = static_cast<UINT>(resolvedDpi);
                debugDpiOverride_ = true;
                debugDpiValue_ = dpi_;
                debugDpiValid = true;
            }
        }
    }
    std::string error;
    if (!d2d_.initialize(hwnd_, &error)) {
        ::MessageBoxW(hwnd_, L"Direct2D 初始化失败", L"NotePad-LiteIDE", MB_ICONERROR);
        return false;
    }
    if (debugDpiValid) {
        // Keep layout, fonts, mouse mapping and the render target DPI in one
        // consistent simulated DPI (validation only; real monitors unaffected).
        d2d_.forceDpi(debugDpiValue_);
    }
    theme_.setMode(services_->settings.theme);
    theme_.initialize(services_->paths.themesDir);
    theme_.setCodeTheme(services_->settings.codeTheme);
    fonts_.initialize(d2d_.dwriteFactory(), services_->settings.editor, static_cast<float>(dpi_) / 96.0f);
    icons_.initialize(&d2d_);
    // If the composition renderer could not be created, drop the extended
    // window style again so the legacy HwndRenderTarget paints correctly.
    if (requestComposition && !d2d_.composited()) {
        const LONG_PTR style = ::GetWindowLongPtrW(hwnd_, GWL_EXSTYLE);
        ::SetWindowLongPtrW(hwnd_, GWL_EXSTYLE,
                            style & ~static_cast<LONG_PTR>(WS_EX_NOREDIRECTIONBITMAP));
    }
    chrome_.attach(hwnd_);
    chrome_.applyBackdrop(theme_.effectiveDark());
    chrome_.extendFrame(d2d_.composited());
    // R1.2 / UI-DEF-02: force a WM_NCCALCSIZE so the native non-client caption
    // is removed (otherwise the system title bar stacks above the custom one).
    ::SetWindowPos(hwnd_, nullptr, 0, 0, 0, 0,
                   SWP_FRAMECHANGED | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
    ::DragAcceptFiles(hwnd_, TRUE);
    imeBridge_.attach(hwnd_);
    initializeSubsystems();
    restoreWindowPlacement();
    return true;
}

void MainWindow::initializeSubsystems() {
    // ---- components --------------------------------------------------------
    tabBar_.initialize(&fonts_, &theme_, &icons_);
    tabBar_.setDelegate(TabBar::Delegate{
        [this](int index) { activateTab(index); },
        [this](int index) { closeTab(index, false); },
        [this]() { newDocument(); },
        [this](int from, int to) {
            if (from < 0 || to < 0 || from >= static_cast<int>(tabs_.size()) ||
                to >= static_cast<int>(tabs_.size())) {
                return;
            }
            TabState moved = std::move(tabs_[static_cast<std::size_t>(from)]);
            tabs_.erase(tabs_.begin() + from);
            tabs_.insert(tabs_.begin() + to, std::move(moved));
            activeTab_ = to;
            updateTabStrip();
            updateWindowTitle();
            invalidateAll();
        },
        [this](int index, PointF screenPoint) {
            HMENU menu = ::CreatePopupMenu();
            if (menu == nullptr) return;
            ::AppendMenuW(menu, MF_STRING, 1, L"关闭");
            ::AppendMenuW(menu, MF_STRING, 2, L"关闭其他标签页");
            ::AppendMenuW(menu, MF_STRING, 3, L"复制完整路径");
            // R1.3 / UI-DEF-03: the delegate hands over client DIPs; menus need
            // physical screen coordinates (multiply by dpi/96 *before* mapping).
            POINT menuAnchor{static_cast<LONG>(std::lround(screenPoint.x * scale())),
                             static_cast<LONG>(std::lround(screenPoint.y * scale()))};
            ::ClientToScreen(hwnd_, &menuAnchor);
            const int selected = static_cast<int>(::TrackPopupMenu(
                menu, TPM_RETURNCMD | TPM_LEFTALIGN | TPM_TOPALIGN, menuAnchor.x, menuAnchor.y, 0,
                hwnd_, nullptr));
            ::DestroyMenu(menu);
            if (selected == 1) {
                closeTab(index, false);
            } else if (selected == 2) {
                // R1.4 / UI-DEF-04: never discard unsaved work in bulk. Close
                // the other tabs one by one and stop as soon as the user
                // cancels a save prompt.
                for (int i = static_cast<int>(tabs_.size()) - 1; i >= 0; --i) {
                    if (i == index) continue;
                    if (!closeTab(i, false)) break;
                }
            } else if (selected == 3 && index >= 0 &&
                       index < static_cast<int>(tabs_.size())) {
                const auto& document = tabs_[static_cast<std::size_t>(index)].document;
                if (document && !document->isUntitled()) {
                    const std::wstring wide = Utf8ToWide(npide::path::PathToUtf8(document->path()));
                    if (::OpenClipboard(hwnd_)) {
                        ::EmptyClipboard();
                        const SIZE_T bytes = (wide.size() + 1) * sizeof(wchar_t);
                        if (HGLOBAL memory = ::GlobalAlloc(GMEM_MOVEABLE, bytes)) {
                            if (void* target = ::GlobalLock(memory)) {
                                std::memcpy(target, wide.c_str(), bytes);
                                ::GlobalUnlock(memory);
                                ::SetClipboardData(CF_UNICODETEXT, memory);
                            } else {
                                ::GlobalFree(memory);
                            }
                        }
                        ::CloseClipboard();
                    }
                }
            }
        },
        [this](int index, PointF screenPoint) {
            // R1.4 / NP-01: only detach when the pointer really left the window.
            RECT windowRect{};
            if (::GetWindowRect(hwnd_, &windowRect) == FALSE) return;
            const float x = screenPoint.x;
            const float y = screenPoint.y;
            const bool inside = x >= static_cast<float>(windowRect.left) &&
                                x < static_cast<float>(windowRect.right) &&
                                y >= static_cast<float>(windowRect.top) &&
                                y < static_cast<float>(windowRect.bottom);
            if (inside) return;
            detachTabToNewWindow(index, POINT{static_cast<LONG>(x), static_cast<LONG>(y)});
        }});
    menuBar_.initialize(&fonts_, &theme_);
    menuBar_.setTranslucent(d2d_.composited());
    menuBar_.setDelegate(MenuBar::Delegate{
        [this](Command command) { return commands_.isChecked(command); },
        [this](Command command) { return commands_.canExecute(command); },
        [this](Command command) { commands_.execute(command); }});
    statusBar_.initialize(&fonts_, &theme_, &icons_);
    statusBar_.setDelegate(StatusBar::Delegate{[this](int region) {
        onStatusRegionClick(region);
    }});
    breadcrumb_.initialize(&fonts_, &theme_, &icons_);
    breadcrumb_.setDelegate(BreadcrumbBar::Delegate{
        [this](int index) { onBreadcrumbPathClicked(index); },
        [this](int index) { onBreadcrumbSymbolClicked(index); }, [this]() { showQuickOpenPopup(); }});
    fileTree_.initialize(&fonts_, &theme_, &icons_);
    fileTree_.setDelegate(FileTreePanel::Delegate{
        [this](const std::filesystem::path& path) {
            openFile(path, std::nullopt, FileOpenSource::TreeView);
        },
        [this](const std::filesystem::path&) {}, [this]() { refreshFileTree(); }, [this]() {
            sidebarVisible_ = false;
            relayoutAndPaint();
        }});
    buildPanel_.initialize(&fonts_, &theme_, &icons_);
    buildPanel_.setDelegate(BuildPanel::Delegate{
        [this](const std::string& file, int line, int column) {
            openLocation(file, line, column);
        },
        [this]() { stopBuild(); }, [this]() { toggleBuildPanel(); },
        [this]() { buildPanel_.clearOutput(); buildPanel_.clearProblems(); }});
    quickJump_.initialize(&fonts_, &theme_, &icons_);
    quickJump_.setDelegate(QuickJumpPopup::Delegate{
        [this](const PopupItem& item) {
            if (!item.file.empty()) {
                std::error_code directoryError;
                const bool isDirectory =
                    item.isDirectory || std::filesystem::is_directory(item.file, directoryError);
                if (isDirectory) {
                    // UI-R4-02: never route directories through openFile().
                    openFolder(item.file);
                } else {
                    openFile(item.file, item.position, FileOpenSource::Internal);
                    editor_.revealOffset(editor_.document()
                                             ? editor_.document()->buffer().offsetAt(item.position)
                                             : 0,
                                         false);
                }
            }
            invalidateAll();
        },
        [this]() { invalidateAll(); }});
    intelliSense_.initialize(&fonts_, &theme_, &icons_);
    intelliSense_.setDelegate(IntelliSensePopup::Delegate{
        [this](const CompletionItem& item) { acceptCompletion(item); },
        [this]() { invalidateEditor(); }});
    findBar_.initialize(&fonts_, &theme_, &icons_);
    findBar_.setDelegate(FindReplaceBar::Delegate{
        [this]() { hideFindBar(); },
        [this](std::string_view pattern, const SearchOptions& options) {
            onFindPatternChanged(pattern, options);
        },
        [this](bool forward) { performFind(forward, false); },
        [this](std::string_view) { replaceCurrentMatch(); },
        [this](std::string_view) { replaceAllMatches(); }});
    toolchainDialog_.initialize(instance_);
    toolchainDialog_.setDelegate(ToolchainDialog::Delegate{
        [this](const std::string& id) {
            activeToolchainId_ = id;
            if (services_->buildManager != nullptr) services_->buildManager->setActiveToolchainId(id);
            services_->settings.toolchainActiveId = id;
            saveSettings();
            refreshToolchainCapsule();
            setTransientMessage("已切换活动工具链");
        },
        [this]() { refreshToolchain(true); },
        [this](const std::filesystem::path& executable) {
            if (services_->buildManager == nullptr) return;
            ToolchainInfo info;
            info.kind = ToolchainKind::Gcc;
            info.family = CompilerFamily::Gcc;
            const std::string name = npide::path::PathToUtf8(executable.filename());
            if (str::EqualsI(name, "cl.exe")) {
                info.kind = ToolchainKind::Msvc;
                info.family = CompilerFamily::Msvc;
            } else if (str::ContainsI(name, "clang")) {
                info.kind = ToolchainKind::Clang;
                info.family = CompilerFamily::Clang;
            } else if (str::StartsWithI(name, "cl")) {
                info.kind = ToolchainKind::Msvc;
                info.family = CompilerFamily::Msvc;
            }
            info.name = name + " (手动添加)";
            info.trust = TrustLevel::L3Untrusted;
            info.trustReason = "用户手动添加，已二次确认";
            info.binDirectory = executable.parent_path();
            info.root = executable.parent_path().parent_path();
            info.tools[info.kind] = executable;
            info.installSource = "manual";
            std::string error;
            if (!services_->buildManager->addManualToolchain(info, &error)) {
                setTransientMessage("手动工具链添加失败: " + error);
                return;
            }
            // Merge the newly approved manual entries into the visible snapshot
            // without losing the automatically detected toolchains.
            const std::shared_ptr<const ToolchainSnapshot> managerSnapshot =
                services_->buildManager->snapshot();
            ToolchainSnapshot merged;
            if (toolchainSnapshot_ != nullptr) merged = *toolchainSnapshot_;
            if (managerSnapshot != nullptr) {
                for (const auto& candidate : managerSnapshot->toolchains) {
                    if (!candidate.manuallyApproved) continue;
                    bool alreadyPresent = false;
                    for (const auto& existing : merged.toolchains) {
                        if (existing.id == candidate.id) {
                            alreadyPresent = true;
                            break;
                        }
                    }
                    if (!alreadyPresent) merged.toolchains.push_back(candidate);
                }
            }
            auto mergedSnapshot = std::make_shared<ToolchainSnapshot>(std::move(merged));
            toolchainSnapshot_ = mergedSnapshot;
            services_->buildManager->setSnapshot(mergedSnapshot);
            // Select the manual toolchain that was just added.
            const ToolchainInfo* added = nullptr;
            for (const auto& candidate : mergedSnapshot->toolchains) {
                if (!candidate.manuallyApproved) continue;
                for (const auto& [kind, toolPath] : candidate.tools) {
                    (void)kind;
                    if (path::EqualI(npide::path::PathToUtf8(toolPath),
                                     npide::path::PathToUtf8(executable))) {
                        added = &candidate;
                        break;
                    }
                }
                if (added != nullptr) break;
            }
            if (added != nullptr) {
                activeToolchainId_ = added->id;
                services_->buildManager->setActiveToolchainId(activeToolchainId_);
                services_->settings.toolchainActiveId = activeToolchainId_;
            }
            // Persist the approved manual path list for the next session.
            const std::string manualPath = npide::path::PathToUtf8(executable);
            bool persisted = false;
            for (const auto& entry : services_->settings.manualToolchainPaths) {
                if (path::EqualI(entry, manualPath)) {
                    persisted = true;
                    break;
                }
            }
            if (!persisted) services_->settings.manualToolchainPaths.push_back(manualPath);
            saveSettings();
            toolchainDialog_.updateSnapshot(mergedSnapshot);
            refreshToolchainCapsule();
            setTransientMessage("已添加手动工具链（L3），可直接 F7 编译");
            relayoutAndPaint();
        },
        [this](bool debugPreset, const std::string& flags) {
            buildDebugPreset_ = debugPreset;
            customBuildFlags_ = flags;
            if (toolchainDialog_.visible()) toolchainDialog_.setCustomFlags(flags);
        },
        [this](const std::string& flags) { customBuildFlags_ = flags; },
        [this]() { relayoutAndPaint(); }});
    // ---- editor viewport context ------------------------------------------
    EditorViewportContext editorContext;
    editorContext.d2d = &d2d_;
    editorContext.fonts = &fonts_;
    editorContext.theme = &theme_;
    editorContext.icons = &icons_;
    editorContext.ime = &imeBridge_;
    editorContext.diagnosticsProvider = [this]() { return activeDiagnostics(); };
    editorContext.onCaretChanged = [this]() { onEditorCaretChanged(); };
    editorContext.onSelectionChanged = [this]() { onEditorSelectionChanged(); };
    editorContext.onDocumentEdited = [this]() { onEditorDocumentEdited(); };
    editorContext.onScrollChanged = [this]() { onEditorScrollChanged(); };
    editorContext.onZoomRequested = [this](int steps) { zoomBy(steps); };
    editorContext.onCompletionRequested = [this](Size offset, bool explicitRequest) {
        onEditorCompletionRequested(offset, explicitRequest);
    };
    editorContext.onCompositionChanged = [this]() { invalidateEditor(); };
    editorContext.onContextMenuRequested = [this](PointF point, bool fromKeyboard) {
        onEditorContextMenu(point, fromKeyboard);
    };
    editor_.initialize(editorContext);
    editor_.setSettings(services_->settings.editor);
    tabBar_.setTabs({});

    // ---- commands / menus ---------------------------------------------------
    commands_.installDefaultShortcuts();
    bindCommands();
    buildMenus();

    // ---- workspace / session / CLI targets ----------------------------------
    updateTrustBanner();
    if (!options_.safeMode && !options_.benchmarkMode) refreshToolchain(false);
    if (!options_.benchmarkMode) restoreSession();
    bool openedSomething = false;
    std::size_t skippedTargets = 0;
    for (const auto& target : options_.targets) {
        std::error_code targetError;
        const bool exists = std::filesystem::exists(target.path, targetError);
        if (!exists) {
            // A stray/split command line argument must never abort the other
            // targets or pop a modal dialog (NP-09 robustness).
            ++skippedTargets;
            continue;
        }
        if (target.isDirectory) {
            openFolder(target.path);
            openedSomething = true;
        } else {
            openFile(target.path, target.position, FileOpenSource::CommandLine);
            openedSomething = true;
        }
    }
    if (skippedTargets > 0) {
        setTransientMessage("已忽略 " + std::to_string(skippedTargets) +
                            " 个无法识别的命令行路径（含空格请用引号包裹）");
    }
    if (!targetsRestoredFromSession_ && !openedSomething) newDocument();
    if (workspaceRoot_.empty() && activeTab_ >= 0 && tabs_[static_cast<std::size_t>(activeTab_)].document) {
        scanProjectForFile(tabs_[static_cast<std::size_t>(activeTab_)].document->path());
    }
    updateTabStrip();
    updateWindowTitle();
    updateStatusBar();
    updateTrustBanner();
    relayoutAndPaint();

    // ---- timers ---------------------------------------------------------------
    caretTimer_ = ::SetTimer(hwnd_, kTimerCaret, 530, nullptr);
    externalTimer_ = ::SetTimer(hwnd_, kTimerExternal, limits::kExternalChangePollMs, nullptr);
    if (services_->lsp != nullptr && !options_.safeMode) {
        services_->lsp->discoverAsync([this](std::vector<DiscoveredLspServer> servers) {
            queueUiTask([this, servers]() {
                lspServerCount_ = servers.size();
                if (!servers.empty()) {
                    setTransientMessage("已发现 " + std::to_string(servers.size()) +
                                        " 个本地语言服务器");
                }
                updateStatusBar();
            });
        });
    }
    if (!services_->startupFallbackReason.empty()) {
        setTransientMessage("配置目录已降级: " + services_->startupFallbackReason);
    }
    if (options_.imeSelfTest) {
        queueUiTask([this]() { runImeSelfTest(); });
    }
    if (options_.openSettings) {
        // Scripted/screenshot mode: open userdata/config.json once ready.
        queueUiTask([this]() { commands_.execute(Command::OpenSettings); });
    }
    if (options_.portable) {
        setTransientMessage("已启用 --portable 便携模式，数据目录: " +
                            npide::path::PathToUtf8(services_->paths.baseDir));
    }
    if (options_.smokeTest) beginSmoke();
    if (options_.benchmarkMode) ::ShowWindow(hwnd_, SW_SHOWNORMAL);
}

void MainWindow::shutdown() {
    if (hwnd_ != nullptr) {
        ::KillTimer(hwnd_, kTimerCaret);
        ::KillTimer(hwnd_, kTimerDraft);
        ::KillTimer(hwnd_, kTimerExternal);
        ::KillTimer(hwnd_, kTimerBreadcrumb);
        ::KillTimer(hwnd_, kTimerSmoke);
        ::KillTimer(hwnd_, kTimerMessage);
        ::KillTimer(hwnd_, kTimerIdleTrim);
        ::KillTimer(hwnd_, kTimerBenchmark);
    }
    flushDrafts();
    saveSessionState();
    saveSettings();
    saveWindowPlacement();
    editor_.setDocument(nullptr, nullptr);
    tabs_.clear();
    imeBridge_.detach();
    fonts_.shutdown();
    d2d_.shutdown();
}

// ---------------------------------------------------------------- messages

LRESULT CALLBACK MainWindow::StaticWndProc(HWND hwnd, UINT message, WPARAM wParam,
                                           LPARAM lParam) {
    MainWindow* self = reinterpret_cast<MainWindow*>(::GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (message == WM_NCCREATE) {
        const auto* create = reinterpret_cast<const CREATESTRUCTW*>(lParam);
        self = static_cast<MainWindow*>(create->lpCreateParams);
        if (self != nullptr) {
            self->hwnd_ = hwnd;
            ::SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        }
    }
    if (self == nullptr) return ::DefWindowProcW(hwnd, message, wParam, lParam);
    if (message == WM_NCCREATE) return TRUE;
    return self->wndProc(hwnd, message, wParam, lParam);
}

LRESULT MainWindow::wndProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
    switch (message) {
        case WM_NCCALCSIZE: {
            LRESULT result = 0;
            if (WindowChrome::handleNcCalcSize(hwnd, wParam, lParam, &result)) return result;
            break;
        }
        case WM_NCHITTEST: {
            const POINT screenPoint{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
            return hitTestNc(screenPoint);
        }
        case WM_GETMINMAXINFO:
            WindowChrome::handleGetMinMaxInfo(hwnd, reinterpret_cast<MINMAXINFO*>(lParam));
            return 0;
        case WM_ERASEBKGND:
            return TRUE;
        case WM_PAINT: {
            PAINTSTRUCT paintStruct{};
            ::BeginPaint(hwnd, &paintStruct);
            paint();
            ::EndPaint(hwnd, &paintStruct);
            return 0;
        }
        case WM_SIZE:
            onSize();
            if (wParam == SIZE_MINIMIZED) trimWorkingSet();
            return 0;
        case WM_SYSCOMMAND:
            if ((wParam & 0xFFF0u) == SC_MINIMIZE) trimWorkingSet();
            break;
        case WM_DPICHANGED:
            onDpiChanged(LOWORD(wParam), reinterpret_cast<const RECT*>(lParam));
            return 0;
        case WM_SETTINGCHANGE: {
            onSettingChange();
            return 0;
        }
        case WM_TIMER:
            onTimer(static_cast<UINT_PTR>(wParam));
            return 0;
        case WM_MOUSEMOVE: {
            lastActivityTick_ = ::GetTickCount64();
            const PointF dip{static_cast<float>(GET_X_LPARAM(lParam)) / scale(),
                             static_cast<float>(GET_Y_LPARAM(lParam)) / scale()};
            onMouseMove(dip, (wParam & MK_LBUTTON) != 0);
            return 0;
        }
        case WM_MOUSELEAVE: {
            hoverCaptionButton_ = 0;
            fileTree_.onMouseMove(PointF{-1.0f, -1.0f});
            statusBar_.onMouseMove(PointF{-1.0f, -1.0f});
            breadcrumb_.onMouseMove(PointF{-1.0f, -1.0f});
            tabBar_.onMouseMove(PointF{-1.0f, -1.0f});
            invalidateAll();
            return 0;
        }
        case WM_LBUTTONDOWN:
        case WM_LBUTTONDBLCLK: {
            lastActivityTick_ = ::GetTickCount64();
            const int clickCount = message == WM_LBUTTONDBLCLK ? 2 : 1;
            ::SetCapture(hwnd);
            const PointF dip{static_cast<float>(GET_X_LPARAM(lParam)) / scale(),
                             static_cast<float>(GET_Y_LPARAM(lParam)) / scale()};
            onMouseDown(dip, MouseButton::Left, clickCount);
            return 0;
        }
        case WM_MBUTTONDOWN: {
            const PointF dip{static_cast<float>(GET_X_LPARAM(lParam)) / scale(),
                             static_cast<float>(GET_Y_LPARAM(lParam)) / scale()};
            onMouseDown(dip, MouseButton::Middle, 1);
            return 0;
        }
        case WM_RBUTTONDOWN: {
            const PointF dip{static_cast<float>(GET_X_LPARAM(lParam)) / scale(),
                             static_cast<float>(GET_Y_LPARAM(lParam)) / scale()};
            onMouseDown(dip, MouseButton::Right, 1);
            return 0;
        }
        case WM_LBUTTONUP:
        case WM_MBUTTONUP: {
            ::ReleaseCapture();
            const PointF dip{static_cast<float>(GET_X_LPARAM(lParam)) / scale(),
                             static_cast<float>(GET_Y_LPARAM(lParam)) / scale()};
            onMouseUp(dip, message == WM_MBUTTONUP ? MouseButton::Middle : MouseButton::Left);
            return 0;
        }
        case WM_MOUSEWHEEL: {
            lastActivityTick_ = ::GetTickCount64();
            POINT screenPoint{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
            ::ScreenToClient(hwnd, &screenPoint);
            const PointF dip{static_cast<float>(screenPoint.x) / scale(),
                             static_cast<float>(screenPoint.y) / scale()};
            const float delta = static_cast<float>(GET_WHEEL_DELTA_WPARAM(wParam)) / 120.0f;
            onMouseWheel(dip, delta);
            return 0;
        }
        case WM_KEYDOWN:
        case WM_SYSKEYDOWN:
            lastActivityTick_ = ::GetTickCount64();
            onKeyDown(wParam);
            return 0;
        case WM_CHAR:
            lastActivityTick_ = ::GetTickCount64();
            onChar(static_cast<wchar_t>(wParam));
            return 0;
        case WM_SETFOCUS:
            editor_.setFocused(true);
            invalidateEditor();
            return 0;
        case WM_KILLFOCUS:
            editor_.setFocused(false);
            invalidateEditor();
            return 0;
        case WM_IME_STARTCOMPOSITION:
            onImeStartComposition();
            return 0;
        case WM_IME_COMPOSITION:
            lastActivityTick_ = ::GetTickCount64();
            onImeComposition(wParam, lParam);
            return 0;
        case WM_IME_ENDCOMPOSITION:
            onImeEndComposition();
            return 0;
        case WM_DROPFILES: {
            const HDROP drop = reinterpret_cast<HDROP>(wParam);
            const UINT count = ::DragQueryFileW(drop, 0xFFFFFFFF, nullptr, 0);
            std::vector<std::filesystem::path> files;
            for (UINT i = 0; i < count; ++i) {
                const UINT length = ::DragQueryFileW(drop, i, nullptr, 0);
                std::wstring buffer(static_cast<std::size_t>(length) + 1, L'\0');
                ::DragQueryFileW(drop, i, buffer.data(), length + 1);
                buffer.resize(length);
                files.emplace_back(buffer);
            }
            ::DragFinish(drop);
            for (const auto& file : files) {
                std::error_code ec;
                if (std::filesystem::is_directory(file, ec)) {
                    openFolder(file);
                } else {
                    openFile(file, std::nullopt, FileOpenSource::Forwarded);
                }
            }
            return 0;
        }
        case kMessageQueuedTasks:
            onQueuedTasks();
            return 0;
        case kMessageBuildEvents:
            onBuildEventQueueMessage();
            return 0;
        case WM_CLOSE:
            if (options_.smokeTest) {
                exitCode_ = 0;
                ::DestroyWindow(hwnd);
                return 0;
            }
            if (!closeAllTabsForExit()) return 0;
            ::DestroyWindow(hwnd);
            return 0;
        case kMessageDiagnosticsChanged:
            updateStatusBar();
            updateTabStrip();
            invalidateAll();
            return 0;
        case WM_DESTROY:
            quitting_ = true;
            if (liveWindow_) liveWindow_->store(nullptr);
            shutdown();
            ::PostQuitMessage(exitCode_);
            return 0;
        case WM_QUERYENDSESSION:
            return TRUE;
        default:
            break;
    }
    return ::DefWindowProcW(hwnd, message, wParam, lParam);
}

void MainWindow::onSize() {
    RECT client{};
    ::GetClientRect(hwnd_, &client);
    d2d_.onSize(static_cast<UINT>(client.right - client.left),
                static_cast<UINT>(client.bottom - client.top));
    invalidateAll();
}

void MainWindow::onDpiChanged(UINT dpi, const RECT* suggested) {
    if (debugDpiOverride_) {
        // Simulated DPI validation: keep the forced layout/font scale.
        (void)dpi;
        (void)suggested;
        return;
    }
    dpi_ = dpi == 0 ? 96 : dpi;
    RECT client{};
    ::GetClientRect(hwnd_, &client);
    d2d_.onDpiChanged(static_cast<float>(dpi_), static_cast<UINT>(std::max<LONG>(1, client.right)),
                      static_cast<UINT>(std::max<LONG>(1, client.bottom)));
    fonts_.setDpiScale(static_cast<float>(dpi_) / 96.0f);
    editor_.setSettings(services_->settings.editor);
    editor_.invalidateLayout();
    if (suggested != nullptr) {
        ::SetWindowPos(hwnd_, nullptr, suggested->left, suggested->top,
                       suggested->right - suggested->left, suggested->bottom - suggested->top,
                       SWP_NOZORDER | SWP_NOACTIVATE);
    }
    chrome_.applyBackdrop(theme_.effectiveDark());
    invalidateAll();
}

void MainWindow::onSettingChange() {
    if (theme_.refreshSystemTheme()) applyTheme();
    if (services_ != nullptr && services_->config != nullptr) {
        services_->settings = AppSettings::FromConfig(*services_->config);
    }
}

void MainWindow::onTimer(UINT_PTR timerId) {
    switch (timerId) {
        case kTimerCaret:
            editor_.onBlinkTimer();
            invalidateEditor();
            break;
        case kTimerDraft:
            ::KillTimer(hwnd_, kTimerDraft);
            draftTimer_ = 0;
            flushDrafts();
            break;
        case kTimerExternal:
            pollExternalChanges();
            break;
        case kTimerBreadcrumb:
            ::KillTimer(hwnd_, kTimerBreadcrumb);
            breadcrumbTimer_ = 0;
            breadcrumbPending_ = false;
            rebuildBreadcrumbs();
            invalidateAll();
            break;
        case kTimerMessage:
            ::KillTimer(hwnd_, kTimerMessage);
            messageTimer_ = 0;
            statusBar_.setTransientMessage({});
            invalidateAll();
            break;
        case kTimerIdleTrim:
            if (::GetTickCount64() - lastActivityTick_ < 1500) {
                // User is still interacting: postpone instead of trimming under
                // the cursor (avoids visible page-in stutter).
                ::SetTimer(hwnd_, kTimerIdleTrim, 1000, nullptr);
                break;
            }
            ::KillTimer(hwnd_, kTimerIdleTrim);
            idleTrimTimer_ = 0;
            idleTrimScheduled_ = false;
            trimWorkingSet();
            break;
        case kTimerBenchmark:
            ::KillTimer(hwnd_, kTimerBenchmark);
            benchmarkTimer_ = 0;
            finishBenchmark();
            break;
        case kTimerSmoke:
            invalidateAll();
            if (::GetTickCount64() >= smokeDeadline_) {
                ::KillTimer(hwnd_, kTimerSmoke);
                exitCode_ = 0;
                ::DestroyWindow(hwnd_);
            }
            break;
        default:
            break;
    }
}

void MainWindow::onQueuedTasks() {
    std::vector<std::function<void()>> tasks;
    {
        std::lock_guard<std::mutex> lock(taskMutex_);
        tasks.swap(pendingTasks_);
    }
    for (auto& task : tasks) {
        if (quitting_) break;
        if (task) task();
    }
    if (!tasks.empty() && !quitting_ && hwnd_ != nullptr && ::IsWindow(hwnd_) != 0) {
        relayoutAndPaint();
    }
}

void MainWindow::queueUiTask(std::function<void()> task) {
    if (!task) return;
    {
        std::lock_guard<std::mutex> lock(taskMutex_);
        if (pendingTasks_.size() > 512) pendingTasks_.erase(pendingTasks_.begin());
        pendingTasks_.push_back(std::move(task));
    }
    if (hwnd_ != nullptr) ::PostMessageW(hwnd_, kMessageQueuedTasks, 0, 0);
}

void MainWindow::flushUiTasks() { onQueuedTasks(); }

void MainWindow::onImeStartComposition() {
    imeBridge_.onStartComposition();
    editor_.beginImeComposition();
    invalidateEditor();
}

void MainWindow::onImeEndComposition() {
    imeBridge_.onEndComposition();
    editor_.endImeComposition();
    invalidateEditor();
}

void MainWindow::onImeComposition(WPARAM wParam, LPARAM lParam) {
    imeBridge_.onComposition(wParam, lParam);
    const HIMC context = ::ImmGetContext(hwnd_);
    if (context == nullptr) return;
    if ((lParam & GCS_RESULTSTR) != 0) {
        const LONG bytes = ::ImmGetCompositionStringW(context, GCS_RESULTSTR, nullptr, 0);
        if (bytes > 0) {
            std::wstring text(static_cast<std::size_t>(bytes) / sizeof(wchar_t), L'\0');
            ::ImmGetCompositionStringW(context, GCS_RESULTSTR, text.data(), bytes);
            editor_.endImeComposition();
            editor_.insertTextAtCaret(Utf16ToUtf8(text));
        }
    }
    if ((lParam & GCS_COMPSTR) != 0 && (lParam & GCS_RESULTSTR) == 0) {
        const LONG bytes = ::ImmGetCompositionStringW(context, GCS_COMPSTR, nullptr, 0);
        std::wstring text;
        if (bytes > 0) {
            text.resize(static_cast<std::size_t>(bytes) / sizeof(wchar_t));
            ::ImmGetCompositionStringW(context, GCS_COMPSTR, text.data(), bytes);
        }
        editor_.updateImeComposition(text);
    }
    ::ImmReleaseContext(hwnd_, context);
    invalidateEditor();
}

// ---------------------------------------------------------------- layout

void MainWindow::computeLayout() {
    const float width = clientWidthDip_;
    const float height = clientHeightDip_;
    titleBarRect_ = RectF::FromXYWH(0.0f, 0.0f, width, kTitleBarHeight);
    captionButtonsRect_ =
        RectF::FromXYWH(std::max(0.0f, width - kCaptionAreaWidth), 0.0f, width, kTitleBarHeight);
    menuRect_ = RectF::FromXYWH(0.0f, kTitleBarHeight, width, kMenuBarHeight);
    float top = menuRect_.bottom;
    int bannerCount = (trustBannerVisible_ ? 1 : 0) + (externalBannerVisible_ ? 1 : 0);
    if (bannerCount > 0) {
        bannerRect_ = RectF::FromXYWH(0.0f, top, width, kBannerHeight * bannerCount);
        top = bannerRect_.bottom;
    } else {
        bannerRect_ = {};
    }
    breadcrumbVisible_ = services_->settings.showBreadcrumb && !focusMode_ && activeTab_ >= 0 &&
                        activeTab_ < static_cast<int>(tabs_.size());
    if (breadcrumbVisible_) {
        const TabState& active = tabs_[static_cast<std::size_t>(activeTab_)];
        if (active.document && active.document->language() == LanguageId::PlainText) {
            breadcrumbVisible_ = false;
        }
    }
    if (breadcrumbVisible_) {
        breadcrumbRect_ = RectF::FromXYWH(0.0f, top, width, kBreadcrumbHeight);
        top = breadcrumbRect_.bottom;
    } else {
        breadcrumbRect_ = {};
    }
    statusRect_ = RectF::FromXYWH(0.0f, height - kStatusBarHeight, width, kStatusBarHeight);
    const float contentBottom =
        services_->settings.showStatusBar ? statusRect_.top : height;
    buildPanelVisible_ = buildPanelVisible_ && !focusMode_;
    float panelHeight = 0.0f;
    if (buildPanelVisible_) {
        panelHeight = std::min(240.0f, std::max(120.0f, (contentBottom - top) * 0.34f));
        buildPanelRect_ = RectF::FromXYWH(0.0f, contentBottom - panelHeight, width, panelHeight);
    } else {
        buildPanelRect_ = {};
    }
    sidebarVisible_ = sidebarVisible_ && !focusMode_;
    const float sidebarWidth = sidebarVisible_ ? std::min(kSidebarWidth, width * 0.36f) : 0.0f;
    if (sidebarVisible_) {
        sidebarRect_ = RectF::FromXYWH(0.0f, top, sidebarWidth,
                                      contentBottom - panelHeight - top);
    } else {
        sidebarRect_ = {};
    }
    editorRect_ = RectF::FromXYWH(sidebarWidth, top, std::max(1.0f, width - sidebarWidth),
                                 std::max(1.0f, contentBottom - panelHeight - top));
    fileTree_.setBounds(sidebarRect_);
    fileTree_.setVisible(sidebarVisible_);
    buildPanel_.setBounds(buildPanelRect_);
    buildPanel_.setVisible(buildPanelVisible_);
    // R1.2 / UI-DEF-02: derive the brand area from the actual text width so the
    // full "NotePad-LiteIDE" string is never clipped by the first tab.
    const float brandWidth = productLabelWidth();
    // Leave room for the caption buttons, the new-tab button and at least two
    // readable tabs before spending width on the brand label (200% DPI).
    const bool showBrand = width > brandWidth + 520.0f;
    const float titleLeft = showBrand ? brandWidth : 40.0f;
    tabBar_.setBounds(RectF::FromXYWH(
        titleLeft, 0.0f, std::max(120.0f, captionButtonsRect_.left - 4.0f - titleLeft),
        kTitleBarHeight));
    menuBar_.setBounds(menuRect_);
    breadcrumb_.setBounds(breadcrumbRect_);
    statusBar_.setBounds(statusRect_);
    editor_.setBounds(editorRect_);
    findBar_.setBounds(findBar_.preferredBounds(editorRect_));
}

void MainWindow::relayoutAndPaint() {
    RECT client{};
    ::GetClientRect(hwnd_, &client);
    clientWidthDip_ = static_cast<float>(std::max<LONG>(1, client.right)) / scale();
    clientHeightDip_ = static_cast<float>(std::max<LONG>(1, client.bottom)) / scale();
    computeLayout();
    invalidateAll();
}

void MainWindow::invalidateAll() {
    if (hwnd_ != nullptr) ::InvalidateRect(hwnd_, nullptr, FALSE);
}

void MainWindow::invalidateEditor() {
    if (hwnd_ != nullptr && !editorRect_.empty()) {
        RECT rect{};
        rect.left = static_cast<LONG>(editorRect_.left * scale());
        rect.top = static_cast<LONG>(editorRect_.top * scale());
        rect.right = static_cast<LONG>(editorRect_.right * scale()) + 1;
        rect.bottom = static_cast<LONG>(editorRect_.bottom * scale()) + 1;
        ::InvalidateRect(hwnd_, &rect, FALSE);
    }
}

float MainWindow::scale() const { return static_cast<float>(dpi_) / 96.0f; }

int MainWindow::MixDpi(int value, UINT dpi) {
    return ::MulDiv(value, static_cast<int>(dpi == 0 ? 96 : dpi), 96);
}

LRESULT MainWindow::hitTestNc(POINT screenPoint) {
    const LRESULT border = WindowChrome::hitTestBorder(hwnd_, screenPoint, ::IsZoomed(hwnd_) != 0);
    if (border != HTNOWHERE) return border;
    POINT client = screenPoint;
    ::ScreenToClient(hwnd_, &client);
    const PointF dip{static_cast<float>(client.x) / scale(),
                     static_cast<float>(client.y) / scale()};
    if (dip.y >= kTitleBarHeight) return HTCLIENT;
    if (captionButtonsRect_.contains(dip)) return HTCLIENT;
    if (tabBar_.isInteractive(dip)) return HTCLIENT;
    return HTCAPTION;
}

// ---------------------------------------------------------------- paint

void MainWindow::paint() {
    if (!d2d_.valid() || d2d_.beginDraw() == false) {
        if (!d2d_.createTarget(hwnd_)) return;
        if (!d2d_.beginDraw()) return;
    }
    RECT client{};
    ::GetClientRect(hwnd_, &client);
    clientWidthDip_ = static_cast<float>(std::max<LONG>(1, client.right)) / scale();
    clientHeightDip_ = static_cast<float>(std::max<LONG>(1, client.bottom)) / scale();
    computeLayout();
    const Theme& theme = theme_.theme();
    // Composition mode keeps the chrome translucent so the DWM Mica material is
    // visible; the legacy renderer paints an opaque themed background.
    if (d2d_.composited()) {
        d2d_.clear(D2D1::ColorF(0, 0.0f));
        d2d_.fillVerticalGradient(titleBarRect_, WithAlpha(theme.titleBarTop, 0.30f),
                                  WithAlpha(theme.titleBarBottom, 0.18f));
    } else {
        d2d_.clear(theme.windowBackground);
        d2d_.fillVerticalGradient(titleBarRect_, theme.titleBarTop, theme.titleBarBottom);
    }
    d2d_.drawLine({0.0f, kTitleBarHeight - 0.5f}, {clientWidthDip_, kTitleBarHeight - 0.5f},
                  theme.windowBorder, 1.0f);
    const RectF iconRect = RectF::FromXYWH(12.0f, (kTitleBarHeight - 18.0f) * 0.5f, 18.0f, 18.0f);
    icons_.draw(d2d_, IconId::App, iconRect, theme.accent);
    const float brandWidth = productLabelWidth();
    if (clientWidthDip_ > brandWidth + 520.0f) {
        d2d_.drawText("NotePad-LiteIDE", fonts_.uiBold(),
                      RectF::FromXYWH(36.0f, 0.0f, brandWidth - 52.0f, kTitleBarHeight),
                      theme.titleBarForeground, DWRITE_TEXT_ALIGNMENT_LEADING,
                      DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true);
    }
    tabBar_.paint(d2d_);
    drawCaptionButtons(d2d_);
    menuBar_.paint(d2d_);
    if (trustBannerVisible_ || externalBannerVisible_) drawTrustBanner(d2d_);
    if (breadcrumbVisible_) breadcrumb_.paint(d2d_);
    if (sidebarVisible_) fileTree_.paint(d2d_);
    editor_.paint(d2d_);
    if (buildPanelVisible_) buildPanel_.paint(d2d_);
    if (services_->settings.showStatusBar) {
        updateStatusBar();
        statusBar_.paint(d2d_);
    }
    if (findVisible_) findBar_.paint(d2d_);
    if (quickJump_.visible()) quickJump_.paint(d2d_);
    if (intelliSense_.visible()) intelliSense_.paint(d2d_);
    d2d_.endDraw();

    if (!firstPaintRecorded_) {
        firstPaintRecorded_ = true;
        ::QueryPerformanceCounter(reinterpret_cast<LARGE_INTEGER*>(&qpcFirstPaint_));
        sampleProcessMemory(&benchmarkWsInitialMb_, nullptr);
        lastActivityTick_ = ::GetTickCount64();
        scheduleIdleTrim();
        if (options_.benchmarkMode && !benchmarkReporting_) {
            benchmarkReporting_ = true;
            // Measure again after the idle trim has run (RAC-11 sampling).
            benchmarkTimer_ = ::SetTimer(hwnd_, kTimerBenchmark, 4500, nullptr);
        }
    }
    if (options_.smokeTest) ++smokeFrameCount_;
}

void MainWindow::drawCaptionButtons(D2DContext& context) {
    const Theme& theme = theme_.theme();
    const bool maximized = ::IsZoomed(hwnd_) != 0;
    for (int index = 0; index < 3; ++index) {
        const RectF rect =
            RectF::FromXYWH(captionButtonsRect_.left + static_cast<float>(index) * kCaptionButtonWidth,
                            0.0f, kCaptionButtonWidth, kTitleBarHeight);
        const int id = index + 1;
        const bool hover = hoverCaptionButton_ == id;
        if (hover) {
            const D2D1_COLOR_F color = id == 3 ? theme.closeButtonHover : theme.captionButtonHover;
            context.fillRect(rect, color);
        }
        IconId icon = IconId::Minimize;
        if (index == 1) icon = maximized ? IconId::Restore : IconId::Maximize;
        if (index == 2) icon = IconId::Close;
        const D2D1_COLOR_F color = (hover && id == 3) ? theme.closeButtonForegroundHover
                                                      : theme.titleBarForeground;
        icons_.draw(context, icon,
                    RectF::FromXYWH(rect.center().x - 7.0f, rect.center().y - 7.0f, 14.0f, 14.0f),
                    color);
    }
}

void MainWindow::drawTrustBanner(D2DContext& context) {
    const Theme& theme = theme_.theme();
    float top = menuRect_.bottom;
    if (trustBannerVisible_) {
        const RectF banner = RectF::FromXYWH(0.0f, top, clientWidthDip_, kBannerHeight);
        context.fillRect(banner, theme.bannerBackground);
        icons_.draw(context, IconId::Shield,
                    RectF::FromXYWH(banner.left + 12.0f, banner.top + 9.0f, 16.0f, 16.0f),
                    theme.bannerAccent);
        // RAC-07: measure the button text and pick a sentence that fits the
        // remaining width so 150%/200% layouts never overlap or clip.
        const std::wstring trustButtonText = L"信任此文件夹";
        const float trustButtonTextWidth =
            fonts_.measureWidth(trustButtonText, fonts_.uiSmall());
        const float trustButtonWidth =
            std::clamp(trustButtonTextWidth + 20.0f, 96.0f, 240.0f);
        trustButtonRect_ =
            RectF::FromXYWH(banner.right - trustButtonWidth - 12.0f,
                            banner.top + (kBannerHeight - 22.0f) * 0.5f, trustButtonWidth, 22.0f);
        const float trustTextLeft = banner.left + 36.0f;
        const float trustTextWidth =
            std::max(20.0f, trustButtonRect_.left - 8.0f - trustTextLeft);
        const wchar_t* trustBannerMessage =
            L"当前处于受限安全模式（未自动执行构建 / 外部 LSP）。点击“信任此文件夹”解锁完整 IDE 能力。";
        if (fonts_.measureWidth(trustBannerMessage, fonts_.uiSmall()) > trustTextWidth) {
            trustBannerMessage = L"受限安全模式：点击“信任此文件夹”以解锁构建与外部 LSP。";
        }
        if (fonts_.measureWidth(trustBannerMessage, fonts_.uiSmall()) > trustTextWidth) {
            trustBannerMessage = L"受限安全模式：点击右侧按钮信任文件夹。";
        }
        if (fonts_.measureWidth(trustBannerMessage, fonts_.uiSmall()) > trustTextWidth) {
            trustBannerMessage = L"受限模式：点击按钮信任。";
        }
        context.drawText(trustBannerMessage, fonts_.uiSmall(),
                         RectF::FromXYWH(trustTextLeft, banner.top, trustTextWidth,
                                         kBannerHeight),
                         theme.bannerForeground, DWRITE_TEXT_ALIGNMENT_LEADING,
                         DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true);
        context.fillRoundedRect(trustButtonRect_, 4.0f, theme.bannerButtonBackground);
        context.strokeRoundedRect(trustButtonRect_, 4.0f, theme.bannerAccent, 1.0f);
        context.drawText(trustButtonText, fonts_.uiSmall(),
                         trustButtonRect_.inset(4.0f, 0.0f), theme.bannerButtonForeground,
                         DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false,
                         true);
        context.drawLine({0.0f, banner.bottom - 0.5f}, {clientWidthDip_, banner.bottom - 0.5f},
                         theme.panelBorder, 1.0f);
        top = banner.bottom;
    }
    if (externalBannerVisible_) {
        const RectF banner = RectF::FromXYWH(0.0f, top, clientWidthDip_, kBannerHeight);
        context.fillRect(banner, theme.bannerBackground);
        icons_.draw(context, IconId::Refresh,
                    RectF::FromXYWH(banner.left + 12.0f, banner.top + 9.0f, 16.0f, 16.0f),
                    theme.bannerAccent);
        const std::string text = "文件已在外部被修改：" + externalBannerFile_;
        context.drawText(text, fonts_.uiSmall(),
                         RectF::FromXYWH(banner.left + 36.0f, banner.top,
                                         clientWidthDip_ - 300.0f, kBannerHeight),
                         theme.bannerForeground, DWRITE_TEXT_ALIGNMENT_LEADING,
                         DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true);
        reloadButtonRect_ = RectF::FromXYWH(banner.right - 220.0f, banner.top + 6.0f, 92.0f, 22.0f);
        keepButtonRect_ = RectF::FromXYWH(banner.right - 120.0f, banner.top + 6.0f, 106.0f, 22.0f);
        for (const auto& [rect, label] :
             {std::pair<RectF, const char*>{reloadButtonRect_, "重新加载"},
              std::pair<RectF, const char*>{keepButtonRect_, "保留本地"}}) {
            context.fillRoundedRect(rect, 4.0f, theme.bannerButtonBackground);
            context.strokeRoundedRect(rect, 4.0f, theme.bannerAccent, 1.0f);
            context.drawText(std::string_view(label), fonts_.uiSmall(), rect.inset(4.0f, 0.0f),
                             theme.bannerButtonForeground, DWRITE_TEXT_ALIGNMENT_CENTER,
                             DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true);
        }
        context.drawLine({0.0f, banner.bottom - 0.5f}, {clientWidthDip_, banner.bottom - 0.5f},
                         theme.panelBorder, 1.0f);
    }
}

// ---------------------------------------------------------------- input

void MainWindow::onMouseMove(PointF point, bool dragging) {
    if (!trackingMouse_) {
        TRACKMOUSEEVENT track{};
        track.cbSize = sizeof(track);
        track.dwFlags = TME_LEAVE;
        track.hwndTrack = hwnd_;
        ::TrackMouseEvent(&track);
        trackingMouse_ = true;
    }
    hoverPoint_ = point;
    bool changed = false;
    int captionButton = 0;
    if (captionButtonsRect_.contains(point) && point.y < kTitleBarHeight) {
        const int index = static_cast<int>((point.x - captionButtonsRect_.left) /
                                           kCaptionButtonWidth);
        captionButton = std::clamp(index, 0, 2) + 1;
    }
    if (captionButton != hoverCaptionButton_) {
        hoverCaptionButton_ = captionButton;
        changed = true;
    }
    if (tabBar_.bounds().contains(point)) {
        changed = tabBar_.onMouseMove(point) || changed;
    }
    if (menuBar_.contains(point)) changed = menuBar_.onMouseMove(point) || changed;
    if (breadcrumbVisible_ && breadcrumbRect_.contains(point)) {
        changed = breadcrumb_.onMouseMove(point) || changed;
    }
    if (sidebarVisible_) changed = fileTree_.onMouseMove(point) || changed;
    if (buildPanelVisible_) changed = buildPanel_.onMouseMove(point) || changed;
    if (services_->settings.showStatusBar) {
        changed = statusBar_.onMouseMove(point) || changed;
    }
    if (findVisible_) changed = findBar_.handleMouseMove(point) || changed;
    if (quickJump_.visible()) changed = quickJump_.handleMouseMove(point) || changed;
    if (intelliSense_.visible()) changed = intelliSense_.handleMouseMove(point) || changed;
    const CursorShape cursor = editor_.cursorAt(point);
    cursorText_ = cursor == CursorShape::Text;
    ::SetCursor(::LoadCursorW(nullptr, cursorText_ ? IDC_IBEAM : IDC_ARROW));
    if (changed) invalidateAll();
    if (dragging) {
        if (editorRect_.contains(point)) {
            editor_.handleMouseMove(point, true);
            invalidateEditor();
        }
    }
}

void MainWindow::onMouseDown(PointF point, MouseButton button, int clickCount) {
    // Caption buttons.
    if (button == MouseButton::Left && captionButtonsRect_.contains(point) &&
        point.y < kTitleBarHeight) {
        handleCaptionButton(point);
        return;
    }
    if (button == MouseButton::Left && trustBannerVisible_ && trustButtonRect_.contains(point)) {
        trustWorkspace();
        return;
    }
    if (button == MouseButton::Left && externalBannerVisible_) {
        if (reloadButtonRect_.contains(point)) {
            if (activeTab_ >= 0) {
                TabState& tab = tabs_[static_cast<std::size_t>(activeTab_)];
                if (tab.document) {
                    std::string error;
                    if (tab.document->reload(&error)) {
                        tab.externalChange = false;
                        tab.externalDeleted = false;
                        if (tab.analyzer) tab.analyzer->notifyFullReload();
                        editor_.invalidateLayout();
                        setTransientMessage("已从磁盘重新加载");
                    } else {
                        setTransientMessage("重新加载失败: " + error);
                    }
                }
            }
            updateTrustBanner();
            relayoutAndPaint();
            return;
        }
        if (keepButtonRect_.contains(point)) {
            if (activeTab_ >= 0) {
                TabState& tab = tabs_[static_cast<std::size_t>(activeTab_)];
                if (tab.document) tab.document->refreshDiskFingerprint();
                tab.externalChange = false;
                tab.externalDeleted = false;
            }
            updateTrustBanner();
            relayoutAndPaint();
            return;
        }
    }
    // Overlays first.
    if (intelliSense_.visible() && intelliSense_.handleMouseDown(point)) {
        invalidateAll();
        return;
    }
    if (quickJump_.visible() && quickJump_.handleMouseDown(point)) {
        invalidateAll();
        return;
    }
    if (findVisible_ && findBar_.contains(point)) {
        findBar_.handleMouseDown(point);
        invalidateAll();
        return;
    }
    if (tabBar_.bounds().contains(point) && button != MouseButton::Left) {
        tabBar_.onMouseDown(point, button);
        return;
    }
    if (button == MouseButton::Left && tabBar_.bounds().contains(point)) {
        const int tab = tabBar_.hitTest(point);
        tabBar_.onMouseDown(point, button);
        if (tab >= 0 || tabBar_.bounds().contains(point)) {
            updateTabStrip();
            invalidateAll();
            return;
        }
    }
    if (button == MouseButton::Left && menuBar_.contains(point)) {
        menuBar_.onMouseDown(point);
        openMenuBarMenu(menuBar_.menuIndexAt(point));
        return;
    }
    if (button == MouseButton::Left && breadcrumbVisible_ && breadcrumbRect_.contains(point)) {
        breadcrumb_.onMouseDown(point);
        return;
    }
    if (button == MouseButton::Left && sidebarVisible_ && sidebarRect_.contains(point)) {
        fileTree_.onMouseDown(point, button);
        invalidateAll();
        return;
    }
    if (button == MouseButton::Left && buildPanelVisible_ && buildPanelRect_.contains(point)) {
        buildPanel_.onMouseDown(point, button);
        invalidateAll();
        return;
    }
    if (button == MouseButton::Left && services_->settings.showStatusBar &&
        statusRect_.contains(point)) {
        statusBar_.onMouseDown(point);
        return;
    }
    if (editorRect_.contains(point)) {
        const bool shift = (::GetKeyState(VK_SHIFT) & 0x8000) != 0;
        const bool ctrl = (::GetKeyState(VK_CONTROL) & 0x8000) != 0;
        if (button == MouseButton::Right) {
            onEditorContextMenu(point, false);
            return;
        }
        editor_.handleMouseDown(point, clickCount, shift, ctrl);
        ::SetFocus(hwnd_);
        invalidateEditor();
        scheduleExternalPoll();
        return;
    }
    if (point.y < kTitleBarHeight) {
        // Fallback drag.
        ::ReleaseCapture();
        ::SendMessageW(hwnd_, WM_NCLBUTTONDOWN, HTCAPTION, 0);
    }
}

void MainWindow::onMouseUp(PointF point, MouseButton button) {
    if (button == MouseButton::Left) {
        tabBar_.onMouseUp(point, button);
        bool changed = fileTree_.onMouseMove(PointF{-1.0f, -1.0f});
        (void)changed;
        changed = buildPanel_.onMouseMove(PointF{-1.0f, -1.0f});
        (void)changed;
        updateTabStrip();
    }
    editor_.handleMouseUp(point);
    invalidateAll();
}

void MainWindow::onMouseWheel(PointF point, float delta) {
    if (editorRect_.contains(point) || (intelliSense_.visible() && intelliSense_.bounds().contains(point))) {
        const bool ctrl = (::GetKeyState(VK_CONTROL) & 0x8000) != 0;
        if (intelliSense_.visible()) intelliSense_.handleMouseWheel(point, delta);
        if (editorRect_.contains(point)) {
            editor_.handleMouseWheel(point, delta, ctrl);
            invalidateEditor();
        }
        return;
    }
    if (sidebarVisible_ && fileTree_.onMouseWheel(point, delta)) {
        invalidateAll();
        return;
    }
    if (buildPanelVisible_ && buildPanel_.onMouseWheel(point, delta)) {
        invalidateAll();
        return;
    }
    if (tabBar_.onMouseWheel(point, delta)) invalidateAll();
}

void MainWindow::handleCaptionButton(PointF point) {
    const int index = static_cast<int>((point.x - captionButtonsRect_.left) /
                                       kCaptionButtonWidth);
    switch (index) {
        case 0:
            ::ShowWindow(hwnd_, SW_MINIMIZE);
            break;
        case 1:
            ::ShowWindow(hwnd_, ::IsZoomed(hwnd_) ? SW_RESTORE : SW_MAXIMIZE);
            break;
        case 2:
            ::PostMessageW(hwnd_, WM_CLOSE, 0, 0);
            break;
        default:
            break;
    }
}

void MainWindow::onKeyDown(WPARAM virtualKey) {
    const bool ctrl = (::GetKeyState(VK_CONTROL) & 0x8000) != 0;
    const bool shift = (::GetKeyState(VK_SHIFT) & 0x8000) != 0;
    const bool alt = (::GetKeyState(VK_MENU) & 0x8000) != 0;
    if (quickJump_.visible()) {
        if (quickJump_.handleKeyDown(virtualKey)) {
            invalidateAll();
            return;
        }
    }
    if (intelliSense_.visible()) {
        if (intelliSense_.handleKeyDown(virtualKey)) {
            invalidateAll();
            return;
        }
    }
    if (findVisible_ && findBar_.handleKeyDown(virtualKey)) {
        invalidateAll();
        return;
    }
    if (virtualKey == VK_ESCAPE) {
        if (quickJump_.visible()) quickJump_.hide();
        if (intelliSense_.visible()) intelliSense_.hide();
        if (findVisible_) hideFindBar();
        if (focusMode_) {
            focusMode_ = false;
            relayoutAndPaint();
        }
        invalidateAll();
        return;
    }
    KeyChord chord;
    chord.virtualKey = static_cast<UINT>(virtualKey);
    chord.ctrl = ctrl;
    chord.shift = shift;
    chord.alt = alt;
    const Command command = commands_.lookupShortcut(chord);
    if (command != Command::None) {
        commands_.execute(command);
        return;
    }
    if (editor_.handleKeyDown(virtualKey, 0)) {
        invalidateEditor();
        return;
    }
    ::DefWindowProcW(hwnd_, WM_KEYDOWN, virtualKey, 0);
}

void MainWindow::onChar(wchar_t character) {
    if (quickJump_.visible()) {
        if (quickJump_.handleChar(character)) {
            invalidateAll();
            return;
        }
    }
    if (findVisible_) {
        if (findBar_.handleChar(character)) {
            invalidateAll();
            return;
        }
    }
    static_cast<void>(editor_.handleChar(character));
    invalidateEditor();
}

// ---------------------------------------------------------------- updates

void MainWindow::updateWindowTitle() {
    if (hwnd_ == nullptr) return;
    std::string title = "NotePad-LiteIDE";
    if (activeTab_ >= 0 && activeTab_ < static_cast<int>(tabs_.size())) {
        const TabState& tab = tabs_[static_cast<std::size_t>(activeTab_)];
        if (tab.document) {
            title = tab.document->displayName();
            if (tab.document->modified()) title += " *";
            title += " - NotePad-LiteIDE";
        }
    }
    ::SetWindowTextW(hwnd_, Utf8ToWide(title).c_str());
    if (!workspaceRoot_.empty()) {
        // Workspace name is rendered in the file tree header only.
    }
}

void MainWindow::applyTheme() {
    const bool dark = theme_.effectiveDark();
    chrome_.setDarkMode(dark);
    chrome_.applyBackdrop(dark);
    menuBar_.setTranslucent(d2d_.composited());
    editor_.notifyThemeChanged();
    invalidateAll();
}

float MainWindow::productLabelWidth() {
    // icon left margin + icon + gap + measured brand text + trailing padding.
    const float textWidth = fonts_.measureWidth("NotePad-LiteIDE", fonts_.uiBold());
    return 12.0f + 18.0f + 8.0f + textWidth + 16.0f;
}

RectF MainWindow::popupWorkAreaDip() const {
    RECT windowRect{};
    if (::GetWindowRect(hwnd_, &windowRect) == FALSE) {
        return RectF::FromXYWH(0.0f, 0.0f, clientWidthDip_, clientHeightDip_);
    }
    MONITORINFO monitorInfo{};
    monitorInfo.cbSize = sizeof(monitorInfo);
    const HMONITOR monitor = ::MonitorFromWindow(hwnd_, MONITOR_DEFAULTTONEAREST);
    if (monitor == nullptr || ::GetMonitorInfoW(monitor, &monitorInfo) == FALSE) {
        return RectF::FromXYWH(0.0f, 0.0f, clientWidthDip_, clientHeightDip_);
    }
    const float scaleValue = scale();
    RectF area;
    area.left = (static_cast<float>(monitorInfo.rcWork.left - windowRect.left)) / scaleValue;
    area.top = (static_cast<float>(monitorInfo.rcWork.top - windowRect.top)) / scaleValue;
    area.right = (static_cast<float>(monitorInfo.rcWork.right - windowRect.left)) / scaleValue;
    area.bottom = (static_cast<float>(monitorInfo.rcWork.bottom - windowRect.top)) / scaleValue;
    return area;
}

bool MainWindow::launchDetachedInstance(const std::vector<std::string>& utf8Arguments,
                                        std::string* error) {
    // R1.6 / UI-DEF-06: use the hardened platform launch path (long-path aware
    // absolute executable resolution, no shell, canonical argument quoting,
    // no inherited handles). The caller never owns the child process handles.
    wchar_t modulePath[32768]{};
    const DWORD length = ::GetModuleFileNameW(nullptr, modulePath,
                                              static_cast<DWORD>(std::size(modulePath)));
    if (length == 0 || length >= std::size(modulePath)) {
        if (error != nullptr) *error = "cannot resolve executable path";
        return false;
    }
    const std::string executable = WideToUtf8(std::wstring_view(modulePath, length));
    return ProcessRunner::launchDetached(executable, utf8Arguments, std::string(), error);
}

void MainWindow::detachTabToNewWindow(int index, POINT screenPoint) {
    (void)screenPoint;
    if (index < 0 || index >= static_cast<int>(tabs_.size()) || tabs_.size() <= 1) return;
    TabState& tab = tabs_[static_cast<std::size_t>(index)];
    if (!tab.document) return;
    std::vector<std::string> arguments;
    arguments.emplace_back("--new-window");
    bool handedOver = false;
    if (!tab.document->isUntitled() && !tab.document->modified()) {
        arguments.push_back(npide::path::PathToUtf8(tab.document->path()));
        handedOver = true;
    } else {
        // Unsaved content is handed over through a temporary snapshot file so
        // the new window can adopt it without touching the original file.
        const std::shared_ptr<const std::string> snapshot = tab.document->snapshot();
        if (snapshot) {
            std::error_code ec;
            std::filesystem::create_directories(services_->paths.draftDir, ec);
            const std::filesystem::path handoff =
                services_->paths.draftDir /
                (std::wstring(L"detach-") + Utf8ToWide(tab.document->draftId()) + L".txt");
            std::string writeError;
            if (atomicWriteFile(handoff, *snapshot, AtomicWriteOptions{}, &writeError)) {
                arguments.push_back(npide::path::PathToUtf8(handoff));
                handedOver = true;
            }
        }
    }
    std::string launchError;
    if (!launchDetachedInstance(arguments, &launchError)) {
        setTransientMessage("拆分窗口失败: " + launchError);
        return;
    }
    setTransientMessage(handedOver ? "已拆分为独立新窗口" : "已拆分新窗口");
    closeTab(index, true);
    relayoutAndPaint();
}

void MainWindow::runImeSelfTest() {
    std::string json =
        "{\"caret\":{\"x\":0,\"y\":0},\"composition\":{\"x\":0,\"y\":0},"
        "\"delta\":{\"dx\":0,\"dy\":0},\"ok\":false,\"reason\":\"no-window\"}";
    auto emit = [this](const std::string& payload) {
        ::AttachConsole(ATTACH_PARENT_PROCESS);
        HANDLE output = ::GetStdHandle(STD_OUTPUT_HANDLE);
        const char newline = 10;
        if (output != nullptr && output != INVALID_HANDLE_VALUE) {
            DWORD written = 0;
            ::WriteFile(output, payload.data(), static_cast<DWORD>(payload.size()), &written,
                        nullptr);
            ::WriteFile(output, &newline, 1, &written, nullptr);
        }
        std::string withNewline = payload;
        withNewline.push_back(newline);
        atomicWriteFile(services_->paths.exeDir / L"npide-ime-selftest.json", withNewline,
                        AtomicWriteOptions{}, nullptr);
    };
    if (hwnd_ == nullptr) {
        emit(json);
        exitCode_ = 0;
        ::DestroyWindow(hwnd_);
        return;
    }
    ::ShowWindow(hwnd_, SW_SHOWNOACTIVATE);
    ::SetForegroundWindow(hwnd_);
    ::SetFocus(hwnd_);
    if (tabs_.empty()) newDocument();
    if (activeTab_ < 0 || activeTab_ >= static_cast<int>(tabs_.size())) {
        emit(json);
        exitCode_ = 0;
        ::DestroyWindow(hwnd_);
        return;
    }
    TabState& tabState = tabs_[static_cast<std::size_t>(activeTab_)];
    if (tabState.document && tabState.document->length() == 0) {
        // Seed a deterministic 3-line document so "line 2, column 5" exists.
        tabState.document->insertText(0, "int main() {\n    return 0;\n}\n", false);
        if (tabState.analyzer) tabState.analyzer->notifyFullReload();
    }
    // Known caret position: line 2, column 5 (0-based line 1 / column 4).
    editor_.gotoPosition(Position{1, 4}, false);
    flushUiTasks();
    const RectF caretDip = editor_.caretRect();
    POINT caretClient{static_cast<LONG>(std::lround(caretDip.left * scale())),
                      static_cast<LONG>(std::lround(caretDip.top * scale()))};
    POINT caretScreen = caretClient;
    ::ClientToScreen(hwnd_, &caretScreen);
    editor_.beginImeComposition();
    editor_.updateImeComposition(L"中文测试");
    POINT compositionClient{0, 0};
    bool compositionRead = false;
    bool imeAvailable = false;
    const HIMC imeContext = ::ImmGetContext(hwnd_);
    if (imeContext != nullptr) {
        imeAvailable = true;
        COMPOSITIONFORM form{};
        form.dwStyle = CFS_POINT;
        if (::ImmGetCompositionWindow(imeContext, &form) != FALSE) {
            compositionClient = form.ptCurrentPos;
            compositionRead = (form.dwStyle & CFS_POINT) != 0;
        }
        ::ImmReleaseContext(hwnd_, imeContext);
    }
    editor_.endImeComposition();
    POINT compositionScreen = compositionClient;
    if (compositionRead) ::ClientToScreen(hwnd_, &compositionScreen);
    const long dx = compositionScreen.x - caretScreen.x;
    const long dy = compositionScreen.y - caretScreen.y;
    const bool ok = imeAvailable && compositionRead && std::labs(dx) <= 4 && std::labs(dy) <= 4;
    char buffer[512]{};
    std::snprintf(buffer, sizeof(buffer),
                  "{\"caret\":{\"x\":%ld,\"y\":%ld},\"composition\":{\"x\":%ld,"
                  "\"y\":%ld},\"delta\":{\"dx\":%ld,\"dy\":%ld},\"ok\":%s,"
                  "\"imeAvailable\":%s}",
                  static_cast<long>(caretScreen.x), static_cast<long>(caretScreen.y),
                  static_cast<long>(compositionScreen.x), static_cast<long>(compositionScreen.y),
                  dx, dy, ok ? "true" : "false", imeAvailable ? "true" : "false");
    emit(buffer);
    exitCode_ = 0;
    ::DestroyWindow(hwnd_);
}

void MainWindow::saveSettings() {
    if (services_ == nullptr || services_->config == nullptr) return;
    // FUNC-R4-02: the user saved a syntactically invalid config.json; keep the
    // old settings and do not clobber the user's in-editor attempt.
    if (configReloadFailed_) return;
    services_->settings.SaveTo(*services_->config);
    std::string error;
    services_->config->saveIfDirty(&error);
}

void MainWindow::saveWindowPlacement() {
    if (hwnd_ == nullptr || services_->config == nullptr) return;
    // Never write through a ConfigStore whose on-disk JSON failed to parse:
    // that would clobber the user's in-editor fix attempt (FUNC-R4-02).
    if (configReloadFailed_) return;
    WINDOWPLACEMENT placement{};
    placement.length = sizeof(placement);
    if (::GetWindowPlacement(hwnd_, &placement)) {
        ConfigStore& config = *services_->config;
        config.setInt("window.x", placement.rcNormalPosition.left);
        config.setInt("window.y", placement.rcNormalPosition.top);
        config.setInt("window.width", placement.rcNormalPosition.right - placement.rcNormalPosition.left);
        config.setInt("window.height",
                      placement.rcNormalPosition.bottom - placement.rcNormalPosition.top);
        config.setBool("window.maximized", placement.showCmd == SW_SHOWMAXIMIZED);
        std::string error;
        config.saveIfDirty(&error);
    }
}

void MainWindow::restoreWindowPlacement() {
    if (services_ == nullptr || services_->config == nullptr) return;
    ConfigStore& config = *services_->config;
    const int x = config.getInt("window.x", CW_USEDEFAULT);
    const int y = config.getInt("window.y", CW_USEDEFAULT);
    const int width = config.getInt("window.width", 0);
    const int height = config.getInt("window.height", 0);
    if (width > 400 && height > 300) {
        ::SetWindowPos(hwnd_, nullptr, x, y, width, height, SWP_NOZORDER | SWP_NOACTIVATE);
    }
    if (config.getBool("window.maximized", false)) {
        ::ShowWindow(hwnd_, SW_MAXIMIZE);
    }
}

void MainWindow::setTransientMessage(std::string message) {
    statusBar_.setTransientMessage(std::move(message));
    if (messageTimer_ != 0) ::KillTimer(hwnd_, kTimerMessage);
    messageTimer_ = ::SetTimer(hwnd_, kTimerMessage, 4000, nullptr);
    invalidateAll();
}

void MainWindow::beginSmoke() {
    smokeDeadline_ = ::GetTickCount64() +
                     static_cast<ULONGLONG>(std::max(100, options_.smokeMilliseconds));
    options_.smokeTest = true;
    ::ShowWindow(hwnd_, SW_SHOWNORMAL);
    smokeTimer_ = ::SetTimer(hwnd_, kTimerSmoke, 16, nullptr);
    invalidateAll();
}

void MainWindow::finishBenchmark() {
    if (hwnd_ == nullptr) return;
    const auto ticksToMs = [](LONGLONG ticks, LONGLONG frequency) -> double {
        if (frequency <= 0) return 0.0;
        return static_cast<double>(ticks) * 1000.0 / static_cast<double>(frequency);
    };
    const double startupMs = ticksToMs(qpcFirstPaint_ - qpcStart_, qpcFrequency_);
    // Make sure the idle trim has actually happened before sampling (the
    // benchmark timer fires after the idle timer; this is a defensive safety
    // net for slow machines).
    if (!idleTrimScheduled_) trimWorkingSet();
    // Validate that rendering still works after the idle trim and sample the
    // working set of a real idle frame instead of the artificially empty one.
    ::InvalidateRect(hwnd_, nullptr, FALSE);
    ::UpdateWindow(hwnd_);
    double wsIdleMb = 0.0;
    double privateIdleMb = 0.0;
    sampleProcessMemory(&wsIdleMb, &privateIdleMb);
    char buffer[512]{};
    std::snprintf(buffer, sizeof(buffer),
                  "NPIDE_BENCHMARK startup_first_frame_ms=%.2f ws_mb_initial=%.2f "
                  "ws_mb_idle=%.2f private_mb_idle=%.2f renderer=%s\n",
                  startupMs, benchmarkWsInitialMb_, wsIdleMb, privateIdleMb,
                  d2d_.composited() ? "composition" : "hwnd");
    OutputDebugStringA(buffer);
    if (::AttachConsole(ATTACH_PARENT_PROCESS) || ::AllocConsole()) {
        HANDLE output = ::GetStdHandle(STD_OUTPUT_HANDLE);
        if (output != nullptr && output != INVALID_HANDLE_VALUE) {
            DWORD written = 0;
            ::WriteFile(output, buffer, static_cast<DWORD>(std::strlen(buffer)), &written, nullptr);
        }
        if (::GetConsoleWindow() != nullptr) ::FreeConsole();
    }
    std::error_code ec;
    const std::filesystem::path report = services_->paths.localDir / "benchmark.txt";
    std::filesystem::create_directories(report.parent_path(), ec);
    std::string reportText(buffer);
    atomicWriteFile(report, reportText, AtomicWriteOptions{}, nullptr);
    exitCode_ = 0;
    ::DestroyWindow(hwnd_);
}

void MainWindow::sampleProcessMemory(double* workingSetMb, double* privateMb) {
    PROCESS_MEMORY_COUNTERS_EX counters{};
    counters.cb = sizeof(counters);
    if (::GetProcessMemoryInfo(::GetCurrentProcess(),
                               reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&counters),
                               sizeof(counters)) == FALSE) {
        return;
    }
    constexpr double kBytesPerMb = 1024.0 * 1024.0;
    if (workingSetMb != nullptr) {
        *workingSetMb = static_cast<double>(counters.WorkingSetSize) / kBytesPerMb;
    }
    if (privateMb != nullptr) {
        *privateMb = static_cast<double>(counters.PrivateUsage) / kBytesPerMb;
    }
}

void MainWindow::trimWorkingSet() {
    // Equivalent to EmptyWorkingSet(GetCurrentProcess()): trims resident pages
    // only; virtual memory, undo history, documents and GPU resources remain.
    ::SetProcessWorkingSetSize(::GetCurrentProcess(), static_cast<SIZE_T>(-1),
                               static_cast<SIZE_T>(-1));
}

void MainWindow::scheduleIdleTrim() {
    if (idleTrimScheduled_ || hwnd_ == nullptr) return;
    if (options_.benchmarkMode) {
        // The benchmark needs a deterministic idle trim before its sample.
        idleTrimScheduled_ = true;
        idleTrimTimer_ = ::SetTimer(hwnd_, kTimerIdleTrim, 3500, nullptr);
        return;
    }
    idleTrimScheduled_ = true;
    idleTrimTimer_ = ::SetTimer(hwnd_, kTimerIdleTrim, 3500, nullptr);
}

void MainWindow::ensureFileTreeLoaded() {
    if (fileTreeLoaded_ || workspaceRoot_.empty()) return;
    fileTree_.setRoot(workspaceRoot_);
    fileTreeLoaded_ = true;
}

}  // namespace npide::ui
