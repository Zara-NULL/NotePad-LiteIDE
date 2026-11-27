// SPDX-License-Identifier: MIT
// Main window: lifecycle, custom opaque chrome, layout, painting and input route.
#include "ui/MainWindow.hpp"

#include "acp/LiveAgentBridge.hpp"
#include "ui/LiveAgentHostWiring.hpp"

#include "ui/AgentPanel.hpp"
#include "ui/LspPanel.hpp"
#include "ui/SettingsTab.hpp"
#include "ui/ShortcutMapDialog.hpp"
#include "ui/WelcomeView.hpp"

#include <dwmapi.h>
#include <imm.h>
#include <psapi.h>
#include <shellapi.h>
#include <windowsx.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <cstring>
#include <string>
#include <string_view>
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
constexpr UINT_PTR kTimerAnim = 9;
constexpr UINT_PTR kTimerStatusPulse = 10;
// v1.4.0 (RAC-61): one-shot screenshot aid that folds a line after analysis.
constexpr UINT_PTR kTimerFoldShot = 14;
// v1.4.4 (LIVE-R13-12 / SR-35): dedicated 8 s live-agent "Ctrl+Z" hint timer.
constexpr UINT_PTR kTimerAgentHint = 15;

constexpr float kTitleBarHeight = 40.0f;
constexpr float kMenuBarHeight = 28.0f;
constexpr float kBannerHeight = 36.0f;
constexpr float kBreadcrumbHeight = 28.0f;
constexpr float kStatusBarHeight = 28.0f;
constexpr float kSidebarWidth = 250.0f;
constexpr float kCaptionButtonWidth = 46.0f;
constexpr float kCaptionAreaWidth = kCaptionButtonWidth * 3.0f;


std::string PathToUtf8(const std::filesystem::path& path) {
    return npide::path::PathToUtf8(path);
}

// U2.6: compact pill button used by the top banners. Radius = height / 2 so it
// reads as a capsule; the label keeps >= 6 DIP horizontal inner padding (the
// >= 4 DIP minimum from the spec plus the outline inset).
void DrawBannerCapsule(D2DContext& context, FontManager& fonts, const RectF& rect,
                       std::wstring_view label, D2D1_COLOR_F background,
                       D2D1_COLOR_F foreground, D2D1_COLOR_F border) {
    const float radius = rect.height() * 0.5f;
    context.fillRoundedRect(rect, radius, background);
    context.strokeRoundedRect(rect, radius, border, 1.0f);
    context.drawText(label, fonts.uiSmall(), rect.inset(6.0f, 0.0f), foreground,
                     DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false,
                     true);
}

// Capsule width = measured label + 2 x 12 DIP padding, clamped to a readable
// minimum so a 200% DPI layout still has room for the Chinese label.
float BannerCapsuleWidth(FontManager& fonts, std::wstring_view label, float minimum) {
    return std::clamp(fonts.measureWidth(label, fonts.uiSmall()) + 24.0f, minimum, 260.0f);
}

// v1.3.0 BR-57/BR-58: themed popups anchored under a control must flip upwards
// when the estimated menu height would spill past the monitor work area.
// Mirrors ThemedPopupMenu's row metrics (26 DIP row, 9 DIP separator, 6 DIP
// vertical padding on each side).
bool ShouldOpenMenuAbove(HWND owner, POINT screenAnchor, std::size_t rows,
                         std::size_t separators) {
    MONITORINFO info{};
    info.cbSize = sizeof(info);
    const HMONITOR monitor = ::MonitorFromPoint(screenAnchor, MONITOR_DEFAULTTONEAREST);
    if (monitor == nullptr || ::GetMonitorInfoW(monitor, &info) == FALSE) return false;
    UINT dpi = owner != nullptr ? ::GetDpiForWindow(owner) : 96;
    if (dpi == 0) dpi = 96;
    const float heightDip = 12.0f + static_cast<float>(rows) * 26.0f +
                            static_cast<float>(separators) * 9.0f;
    const int heightPx = static_cast<int>(
        std::lround(heightDip * static_cast<float>(dpi) / 96.0f));
    return screenAnchor.y + heightPx > static_cast<int>(info.rcWork.bottom) - 4;
}

// U2.2: copy a short string (file path) to the clipboard (CF_UNICODETEXT).
void CopyTextToClipboard(std::wstring_view text) {
    if (text.empty() || ::OpenClipboard(nullptr) == FALSE) return;
    ::EmptyClipboard();
    const std::size_t bytes = (text.size() + 1) * sizeof(wchar_t);
    HGLOBAL memory = ::GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (memory != nullptr) {
        void* data = ::GlobalLock(memory);
        if (data != nullptr) {
            std::memcpy(data, text.data(), text.size() * sizeof(wchar_t));
            static_cast<wchar_t*>(data)[text.size()] = L'\0';
            ::GlobalUnlock(memory);
            if (::SetClipboardData(CF_UNICODETEXT, memory) == nullptr) ::GlobalFree(memory);
        } else {
            ::GlobalFree(memory);
        }
    }
    ::CloseClipboard();
}



}  // namespace



MainWindow::MainWindow(HINSTANCE instance, const app::CommandLineOptions& options,
                       UiServices* services)
    : instance_(instance), services_(services), options_(options) {
    ::QueryPerformanceFrequency(reinterpret_cast<LARGE_INTEGER*>(&qpcFrequency_));
    ::QueryPerformanceCounter(reinterpret_cast<LARGE_INTEGER*>(&qpcStart_));
    // v1.4.5 (LIVE-R14-02 / SR-36 / RAC-109): the UI thread is the thread that
    // constructs the window (App creates it on the process's main thread). Only
    // this thread may ever execute a queued UI callback.
    uiThreadId_ = ::GetCurrentThreadId();
    if (services_ == nullptr) {
        static UiServices fallback;
        services_ = &fallback;
    }
    dpi_ = 96;
}

MainWindow::~MainWindow() {
    // v1.4.3 (EXT-AGENT-01 / RAC-99): close the live-agent listener and delete the
    // manifest before the window (and the UI thread) goes away.
    stopLiveAgentBridge();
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
        ::KillTimer(hwnd_, kTimerAnim);
        ::KillTimer(hwnd_, kTimerStatusPulse);
        ::KillTimer(hwnd_, kTimerSymbolHighlight);
        ::KillTimer(hwnd_, kTimerIndexUpdate);
        ::KillTimer(hwnd_, kTimerSemanticTokens);
        ::KillTimer(hwnd_, kTimerFoldShot);
        ::KillTimer(hwnd_, kTimerAgentHint);
        caretTimer_ = 0;
        draftTimer_ = 0;
        externalTimer_ = 0;
        breadcrumbTimer_ = 0;
        smokeTimer_ = 0;
        messageTimer_ = 0;
        agentHintTimer_ = 0;
        idleTrimTimer_ = 0;
        benchmarkTimer_ = 0;
        symbolTimer_ = 0;
        indexTimer_ = 0;
        semanticTimer_ = 0;
        idleTrimScheduled_ = false;
    }
    animClock_.shutdown();
    if (liveWindow_) liveWindow_->store(nullptr);
    editor_.setDocument(nullptr, nullptr);
}

bool MainWindow::RouteSystemKeyForTest(UINT virtualKey, bool altDown) {
    if (!altDown) return false;  // F10 and non-Alt system keys belong to the app
    return virtualKey == VK_F4 || virtualKey == VK_SPACE || virtualKey == VK_TAB;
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
    // v1.4.5 (UX-DROP-MICA-01 / BR-111): the window is a plain opaque HWND; the
    // former composition back-end needed WS_EX_NOREDIRECTIONBITMAP, and the
    // NPIDE_RENDERER environment variable must not switch renderers any more.
    hwnd_ = ::CreateWindowExW(0, kWindowClass, L"NotePad-LiteIDE", WS_OVERLAPPEDWINDOW,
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
    if (services_->config != nullptr) {
        sidebarWidthDip_ = static_cast<float>(
            services_->config->getInt("layout.sidebarWidth", static_cast<int>(sidebarWidthDip_)));
        panelHeightDip_ = static_cast<float>(
            services_->config->getInt("layout.panelHeight", static_cast<int>(panelHeightDip_)));
        // v1.3.0 BR-67: restore the persisted build preset so the Settings-tab
        // Debug/Release choice survives a restart instead of silently reverting.
        const BuildPresetState presetState = LoadBuildPreset(*services_->config);
        buildDebugPreset_ = presetState.debug;
        if (!presetState.customFlags.empty()) customBuildFlags_ = presetState.customFlags;
    }
    theme_.initialize(services_->paths.themesDir);
    theme_.setCodeTheme(services_->settings.codeTheme);
    const std::string namedTheme =
        services_->config != nullptr ? services_->config->getString("appearance.themeName", "")
                                     : std::string();
    if (namedTheme.empty() || !theme_.setThemeByName(namedTheme)) {
        theme_.setMode(services_->settings.theme);
    }
    fonts_.initialize(d2d_.dwriteFactory(), services_->settings.editor, static_cast<float>(dpi_) / 96.0f);
    icons_.initialize(&d2d_);
    chrome_.attach(hwnd_);
    chrome_.applyBackdrop(theme_.effectiveDark());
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
    // GUI-SYS-05: event-driven animation clock (only a live timer while a
    // transition is travelling; idle windows schedule zero animation ticks).
    animClock_.initialize(hwnd_, kTimerAnim, [this]() { invalidateAll(); });
    animClock_.snap(0, 1.0f);
    themedPopup_.initialize(&fonts_, &theme_, &icons_);
    settingsTab_ = std::make_unique<SettingsTab>();
    settingsTab_->initialize(&fonts_, &theme_, &icons_);
    settingsTab_->setSettings(services_->settings,
        services_->config ? services_->config->getString("appearance.themeName", "") : std::string());
    settingsTab_->setDelegate(SettingsTab::Delegate{
        [this](const AppSettings& st, const std::string& tn) { applySettingsFromTab(st, tn); },
        [this]() { openConfigJsonSource(); },
        [this](bool debug) {
            // v1.3.0 BR-67 / UI-R8-02: exactly the same state transition and
            // persistence as the Command::BuildDebugPreset / BuildReleasePreset
            // handlers (customBuildFlags_, toolchain dialog, config.json).
            commands_.execute(debug ? Command::BuildDebugPreset : Command::BuildReleasePreset);
        },
        [this](RectF anchor, const std::vector<std::string>& choices,
               const std::string& current) { showFontFamilyMenu(anchor, choices, current); },
        // v1.4.0 (BR-74 / T3.2): the preset pill only moves activePresetId; the
        // legacy mirror and the persisted settings must follow.
        [this](const std::string& presetId) {
            services_->settings.setActivePreset(presetId);
            if (const BuildPreset* active = services_->settings.activePreset()) {
                buildDebugPreset_ = active->id == "debug";
                customBuildFlags_ = active->legacyFlagsText();
            }
            if (settingsTab_ != nullptr) settingsTab_->setBuildDebugPreset(buildDebugPreset_);
            saveSettings();
            relayoutAndPaint();
        },
        [this]() { openToolchainDialog(); },
        // v1.4.3 (EXT-AGENT-01 / SR-32): toggling the external-agent switch takes
        // effect immediately (onChanged already persisted settings.acp).
        [this](bool enabled) {
            if (enabled) {
                startLiveAgentBridge();
                if (!liveAgentBridgeRunning()) {
                    setTransientMessage("外部 Agent 接口未启动：请先打开文件夹或检查信任状态");
                }
            } else {
                stopLiveAgentBridge();
                setTransientMessage("外部 Agent 接口已关闭");
            }
        },
        // v1.4.3 (RAC-99): live connection info for the AI / ACP page.
        [this]() -> std::string {
            if (!liveAgentBridgeRunning()) {
                return "未开启";
            }
            return "管道 " + liveAgentBridge_->PipeName() + " · PID " +
                   std::to_string(::GetCurrentProcessId()) + " · 令牌 " +
                   liveAgentBridge_->SessionTokenPrefix(8) + "…";
        }});
    settingsTab_->setBuildDebugPreset(buildDebugPreset_);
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
            // GUI-TAB-02: theme-drawn tab context menu.
            POINT anchor{static_cast<LONG>(std::lround(screenPoint.x * scale())),
                         static_cast<LONG>(std::lround(screenPoint.y * scale()))};
            ::ClientToScreen(hwnd_, &anchor);
            std::vector<ThemedMenuItem> items;
            items.push_back(ThemedMenuItem{L"关闭", L"", 1, false, false, true});
            items.push_back(ThemedMenuItem{L"关闭其他标签页", L"", 2, false, false, true});
            items.push_back(ThemedMenuItem{L"复制完整路径", L"", 3, false, false, true});
            const UINT selected = showThemedMenu(std::move(items), anchor, false,
                                                 ThemedPopupMenu::OpenTrigger::RightClick);
            if (selected == 1) {
                closeTab(index, false);
            } else if (selected == 2) {
                // R1.4 / UI-DEF-04: never discard unsaved work in bulk.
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
        },
        // v1.3.0 BR-58: the "v" overflow button opens the full open-tab list.
        [this](RectF anchor) { showAllTabsMenu(anchor); }});
    menuBar_.initialize(&fonts_, &theme_);
    menuBar_.setIconAssets(&icons_);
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
    // U1.5: welcome page (empty-workspace state) uses the normal command paths.
    welcome_.initialize(&fonts_, &theme_, &icons_);
    welcome_.setVersionLabel(L"v" + Utf8ToWide(NPIDE_VERSION_STRING));  // UI-R6-04
    welcome_.setDelegate(WelcomeView::Delegate{
        [this]() { commands_.execute(Command::NewFile); },
        [this]() { commands_.execute(Command::OpenFile); },
        [this]() { commands_.execute(Command::OpenFolder); },
        [this]() { commands_.execute(Command::OpenSettings); },
        [this](const std::filesystem::path& path) {
            openFile(path, std::nullopt, FileOpenSource::Recent);
        }});
    tooltip_.initialize(&fonts_, &theme_);
    fileTree_.initialize(&fonts_, &theme_, &icons_);
    fileTree_.setDelegate(FileTreePanel::Delegate{
        [this](const std::filesystem::path& path) {
            openFile(path, std::nullopt, FileOpenSource::TreeView);
        },
        [this](const std::filesystem::path&) {}, [this]() { refreshFileTree(); }, [this]() {
            sidebarVisible_ = false;
            relayoutAndPaint();
        },
        // U2.2 / v1.1.0: right-click on a tree row -> self-drawn context menu.
        [this](const std::filesystem::path& path, PointF clientPoint) {
            POINT anchor{static_cast<LONG>(std::lround(clientPoint.x * scale())),
                         static_cast<LONG>(std::lround(clientPoint.y * scale()))};
            ::ClientToScreen(hwnd_, &anchor);
            std::vector<ThemedMenuItem> items;
            items.push_back(ThemedMenuItem{L"打开", L"", 1});
            items.push_back(ThemedMenuItem{L"复制完整路径", L"", 2});
            items.push_back(ThemedMenuItem{L"", L"", 0, true});
            items.push_back(ThemedMenuItem{L"刷新文件树", L"", 3});
            const UINT selected = showThemedMenu(std::move(items), anchor, false,
                                                 ThemedPopupMenu::OpenTrigger::RightClick);
            if (selected == 1) {
                std::error_code directoryError;
                if (std::filesystem::is_directory(path, directoryError)) {
                    openFolder(path);
                } else {
                    openFile(path, std::nullopt, FileOpenSource::TreeView);
                }
            } else if (selected == 2) {
                CopyTextToClipboard(path.wstring());
                setTransientMessage("已复制路径: " + npide::path::PathToUtf8(path));
            } else if (selected == 3) {
                refreshFileTree();
            }
        }});
    buildPanel_.initialize(&fonts_, &theme_, &icons_);
    buildPanel_.setDelegate(BuildPanel::Delegate{
        [this](const std::string& file, int line, int column) {
            openLocation(file, line, column);
        },
        [this]() { stopBuild(); }, [this]() { toggleBuildPanel(); },
        [this]() { buildPanel_.clearOutput(); buildPanel_.clearProblems(); },
        // U2.3: the panel's maximize button only asks the host to relayout.
        [this]() {
            buildPanelMaximized_ = !buildPanelMaximized_;
            relayoutAndPaint();
        }});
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
        [this]() { invalidateAll(); },
        // U3.3: clicking a mode pill re-opens the popup with that mode's data.
        [this](QuickJumpPopup::Mode mode) {
            switch (mode) {
                case QuickJumpPopup::Mode::QuickOpen:
                    showQuickOpenPopup();
                    break;
                case QuickJumpPopup::Mode::Outline:
                    showOutlinePopup();
                    break;
                case QuickJumpPopup::Mode::WorkspaceSymbol:
                    showWorkspaceSymbolPopup();
                    break;
                case QuickJumpPopup::Mode::PathJump:
                    if (!breadcrumbDirectories_.empty()) {
                        onBreadcrumbPathClicked(
                            static_cast<int>(breadcrumbDirectories_.size()) - 1);
                    }
                    break;
            }
        }});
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
    toolchainDialog_.setVisuals(&fonts_, &theme_, &icons_);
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
        [this]() { relayoutAndPaint(); },
        // v1.4.0 (BR-74): structured presets are the source of truth; keep the
        // legacy mirror in sync and persist atomically.
        [this](const std::vector<BuildPreset>& presets, const std::string& activePresetId) {
            services_->settings.presets = presets;
            services_->settings.setActivePreset(activePresetId);
            if (const BuildPreset* active = services_->settings.activePreset()) {
                buildDebugPreset_ = active->id == "debug";
                customBuildFlags_ = active->legacyFlagsText();
            }
            if (settingsTab_ != nullptr) {
                settingsTab_->setSettings(
                    services_->settings,
                    services_->config != nullptr
                        ? services_->config->getString("appearance.themeName", "")
                        : std::string());
                settingsTab_->setBuildDebugPreset(buildDebugPreset_);
            }
            saveSettings();
            relayoutAndPaint();
        }});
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
    editorContext.onQuickFixRequested = [this](const Diagnostic&) { showQuickFixMenu(); };
    editor_.initialize(editorContext);
    editor_.setSettings(services_->settings.editor);
    editor_.setOverlayScrollbars(services_->settings.overlayScrollbars);
    tabBar_.setTabs({});

    // ---- commands / menus ---------------------------------------------------
    commands_.installDefaultShortcuts();
    // v1.3.0 BR-59: persisted keybinding overrides (no-op when unset).
    applyKeybindingOverrides();
    bindCommands();
    // v1.3.0 BR-59: peek / navigation-history handlers for the shortcut-table
    // commands that used to be hard-coded in onKeyDown.
    bindNavigationCommands();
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
    // v1.4.3 (EXT-AGENT-01 / SR-32 / RAC-99): the opt-in live-agent interface starts
    // only after session + command-line targets resolved the real workspace root,
    // so the manifest advertises the folder the user actually opened. Disabled by
    // default (fail-closed).
    if (skippedTargets > 0) {
        setTransientMessage("已忽略 " + std::to_string(skippedTargets) +
                            " 个无法识别的命令行路径（含空格请用引号包裹）");
    }
    if (!targetsRestoredFromSession_ && !openedSomething) newDocument();
    if (workspaceRoot_.empty() && activeTab_ >= 0 && tabs_[static_cast<std::size_t>(activeTab_)].document) {
        scanProjectForFile(tabs_[static_cast<std::size_t>(activeTab_)].document->path());
    }
    // v1.4.5 (LIVE-R14-03 / BR-112 / RAC-110-②): start the live-agent interface
    // AFTER scanProjectForFile() resolved a single-file launch's project root. The
    // v1.4.4 order started the bridge first, so a single-file startup bound it to
    // the still-empty root (startLiveAgentBridge() early-returns) and the later
    // scan never rebound it. scanProjectForFile() also rebinds internally when the
    // root is discovered; this call is idempotent (early-return while running).
    if (!options_.benchmarkMode) startLiveAgentBridge();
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
                // T0.3 ③ cold-start race: documents opened before discovery
                // completed were rejected by the server pool; forget the
                // "already opened" marks and replay didOpen for every tab.
                lspOpenedFiles_.clear();
                reopenLspDocuments();
                if (!servers.empty()) {
                    setTransientMessage("已发现 " + std::to_string(servers.size()) +
                                        " 个本地语言服务器");
                }
                updateStatusBar();
            });
        });
        // v1.4.0 (BR-73 / LSP-R9-03): per-language state changes refresh the status
        // bar and an open diagnostics panel immediately. The callback can fire from
        // a worker thread, so hop back to the UI queue.
        // v1.4.5 (LIVE-R14-02 / SR-36): this is an ordinary status refresh, so it
        // uses the coalescable low-priority channel (a burst collapses to the
        // newest state) instead of the never-dropped critical queue.
        services_->lsp->setStatusChangedCallback([this]() {
            queueUiTaskCoalescable([this]() {
                updateStatusBar();
                if (lspPanel_ && lspPanel_->visible()) lspPanel_->refresh();
                invalidateAll();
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
    if (options_.openAgentPanel) {
        queueUiTask([this]() {
            toggleAgentPanel();
            // v1.4.2 (RAC-84/RAC-85): seed the conversation with a multi-line
            // launch path and an exit-code/stderr failure example.
            if (options_.agentDemoMessages && agentPanel_) agentPanel_->showCaptureDemoMessages();
        });
    }
    if (options_.openLspPanel) {
        queueUiTask([this]() { openLspStatusPanel(); });
    }
    if (options_.openShortcuts) {
        // v1.3.0 BR-59: scripted/screenshot mode for the interactive shortcut map.
        queueUiTask([this]() { openShortcutMapDialog(); });
    }
    if (options_.foldLine > 0) {
        // v1.4.0 (RAC-61): fold a document line for screenshot evidence.
        const int foldLine = options_.foldLine;
        queueUiTask([this, foldLine]() {
            foldShotLine_ = foldLine;
            ::SetTimer(hwnd_, kTimerFoldShot, 200, nullptr);
        });
    }
    if (options_.debugOpenMenu >= 0) {
        const int menuIndex = options_.debugOpenMenu;
        queueUiTask([this, menuIndex]() {
                openMenuBarMenu(menuIndex, ThemedPopupMenu::OpenTrigger::Keyboard);
            });
    }
    if (options_.menuCaptureIndex >= 0) {
        // --menu-capture: modeless self-drawn menu kept on screen for the
        // screenshot tool (no nested modal loop, no command dispatched).
        const int menuIndex = options_.menuCaptureIndex;
        queueUiTask([this, menuIndex]() { menuBar_.openMenuForCapture(hwnd_, menuIndex); });
    }
    if (!options_.openPanel.empty()) {
        const std::string panel = options_.openPanel;
        queueUiTask([this, panel]() {
            buildPanelVisible_ = true;
            BuildPanel::Tab tab = BuildPanel::Tab::Output;
            if (panel == "problems") tab = BuildPanel::Tab::Problems;
            if (panel == "search") tab = BuildPanel::Tab::Search;
            buildPanel_.setTab(tab);
            buildPanel_.populateDebugDemo(tab);
            relayoutAndPaint();
        });
    }
    if (options_.openToolchain) {
        queueUiTask([this]() {
            openToolchainDialog();
            // v1.4.1 (RAC-72): screenshot aid that expands the preset dropdown so
            // the overlay z-order (menu above the bottom action row) is captured.
            if (options_.openToolchainPresets) toolchainDialog_.openPresetMenuForCapture();
            // v1.4.2 (RAC-87): screenshot aid that expands one enum field menu,
            // proving the seven "▼" fields really open a top-level list.
            if (options_.openToolchainFieldMenu) {
                toolchainDialog_.openFieldMenuForCapture(static_cast<int>(2));  // Optimization
            }
        });
    }
    if (options_.openFind) {
        queueUiTask([this]() { showFindBar(true); });
    }
    if (options_.portable) {
        setTransientMessage("已启用 --portable 便携模式，数据目录: " +
                            npide::path::PathToUtf8(services_->paths.baseDir));
    }
    if (options_.smokeTest) beginSmoke();
    if (options_.benchmarkMode) ::ShowWindow(hwnd_, SW_SHOWNORMAL);
    if (options_.openQuickJump) {
        // v1.4.1 (RAC-83): screenshot aid that reproduces the long-absolute-path
        // multi-candidate quick-jump case (the v1.4.0 two-column overlap bug).
        queueUiTask([this]() {
            std::vector<PopupItem> items;
            const std::string root = "d:\\DSh workspace\\NotePad-LiteIDE\\third_party\\catch2";
            const char* files[] = {
                "third_party\\catch2\\src\\catch_amalgamated.hpp",
                "third_party\\catch2\\src\\catch_amalgamated.cpp",
                "third_party\\catch2\\tests\\RandomNumberGeneration.tests.cpp",
                "src\\editor\\TextDocument.cpp",
                "src\\ui\\QuickJumpPopup.cpp",
                "docs\\README.md",
                "samples\\hello.cpp",
            };
            for (int index = 0; index < 7; ++index) {
                PopupItem item;
                item.label = std::string("fillBitsFrom:") + std::to_string(120 + index * 37);
                item.detail = root + "\\" + files[index];
                item.kind = "function";
                item.file = npide::path::PathFromUtf8(item.detail);
                item.position = Position{static_cast<Size>(120 + index * 37), 0};
                items.push_back(std::move(item));
            }
            const PointF anchor{(clientWidthDip_ - 470.0f) * 0.5f, 180.0f};
            quickJump_.show(QuickJumpPopup::Mode::WorkspaceSymbol, std::move(items), anchor,
                            RectF::FromXYWH(0.0f, 0.0f, clientWidthDip_, clientHeightDip_));
            relayoutAndPaint();
        });
    }
}

void MainWindow::shutdown() {
    // v1.4.4 (LIVE-R13-08 / SR-35): stop the live-agent listener *before* the
    // tabs_/editor_ teardown below so no posted host task can touch documents
    // that are being destroyed. Idempotent; ~MainWindow() keeps the defensive
    // second call for early-exit paths that never reach shutdown().
    stopLiveAgentBridge();
    if (hwnd_ != nullptr) {
        ::KillTimer(hwnd_, kTimerCaret);
        ::KillTimer(hwnd_, kTimerDraft);
        ::KillTimer(hwnd_, kTimerExternal);
        ::KillTimer(hwnd_, kTimerBreadcrumb);
        ::KillTimer(hwnd_, kTimerSmoke);
        ::KillTimer(hwnd_, kTimerMessage);
        ::KillTimer(hwnd_, kTimerIdleTrim);
        ::KillTimer(hwnd_, kTimerBenchmark);
        ::KillTimer(hwnd_, kTimerAnim);
        ::KillTimer(hwnd_, kTimerStatusPulse);
        ::KillTimer(hwnd_, kTimerSymbolHighlight);
        ::KillTimer(hwnd_, kTimerIndexUpdate);
        ::KillTimer(hwnd_, kTimerSemanticTokens);
        ::KillTimer(hwnd_, kTimerFoldShot);
        ::KillTimer(hwnd_, kTimerAgentHint);
        symbolTimer_ = 0;
        indexTimer_ = 0;
        semanticTimer_ = 0;
    }
    // v1.4.0 (BR-73): drop the LSP status callback before the window dies - the
    // manager can outlive MainWindow during teardown.
    if (services_ != nullptr && services_->lsp != nullptr) {
        services_->lsp->setStatusChangedCallback(nullptr);
    }
    if (lspPanel_) lspPanel_->hide();
    if (agentPanel_) agentPanel_->hide();
    animClock_.shutdown();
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
        case WM_ACTIVATE: {
            const bool active = LOWORD(wParam) != WA_INACTIVE;
            // GUI-TAB-01: unfocused windows gently fade title/tab chrome to 65%.
            animClock_.animate(0, active ? 1.0f : 0.65f, 6.0f);
            return 0;
        }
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
            tooltip_.hide();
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
            // If any themed popup (menu bar / context / status) owns the mouse
            // capture, a button-up posted to the owner (e.g. synthetic click in
            // the screenshot harness) must not steal its capture.
            const HWND captureNow = ::GetCapture();
            if (captureNow != nullptr && captureNow != hwnd_) return 0;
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
            lastActivityTick_ = ::GetTickCount64();
            // GUI-PNL-04: the build panel owns Up/Down/Enter while its body has
            // the keyboard focus (cleared by clicking anywhere outside it).
            if (buildPanelVisible_ && buildPanel_.hasKeyboardFocus() &&
                buildPanel_.handleKeyDown(wParam)) {
                invalidateAll();
                return 0;
            }
            onKeyDown(wParam);
            return 0;
        case WM_SYSKEYDOWN: {
            lastActivityTick_ = ::GetTickCount64();
            const bool altDown = (::GetKeyState(VK_MENU) & 0x8000) != 0;
            // Only the true OS shortcuts stay with DefWindowProc; every other
            // Alt+Key (Alt+Up/Down/Z ...) and F10 must reach the command router.
            if (RouteSystemKeyForTest(static_cast<UINT>(wParam), altDown)) {
                return ::DefWindowProcW(hwnd, message, wParam, lParam);
            }
            onKeyDown(wParam);
            return 0;
        }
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
        case kTimerAnim:
            animClock_.tick(kTimerAnim);
            break;
        case kTimerFoldShot:
            // The initial analysis may not have produced fold ranges yet; retry
            // until toggleFold() actually collapses something (bounded).
            if (foldShotLine_ > 0 && foldShotAttempts_ < 25) {
                ++foldShotAttempts_;
                if (editor_.toggleFold(static_cast<Size>(foldShotLine_ - 1))) {
                    ::KillTimer(hwnd_, kTimerFoldShot);
                    relayoutAndPaint();
                } else if (foldShotAttempts_ >= 25) {
                    ::KillTimer(hwnd_, kTimerFoldShot);
                }
            }
            break;
        case kTimerStatusPulse:
            if (statusBar_.needsAnimation()) {
                invalidateAll();
            } else {
                ::KillTimer(hwnd_, kTimerStatusPulse);
                statusPulseTimer_ = 0;
            }
            break;
        case kTimerMessage:
            ::KillTimer(hwnd_, kTimerMessage);
            messageTimer_ = 0;
            // v1.4.4 (LIVE-R13-12 / SR-35): expiring an ordinary (4 s) transient
            // must not wipe the longer-lived live-agent edit hint.
            if (!AgentStatusHintActive(agentStatusHintExpiresTick_, ::GetTickCount64())) {
                statusBar_.setTransientMessage({});
            }
            invalidateAll();
            break;
        case kTimerAgentHint:
            // v1.4.4 (LIVE-R13-12 / SR-35): the 8 s window elapsed; release the
            // status line back to the ordinary transient messages.
            ::KillTimer(hwnd_, kTimerAgentHint);
            agentHintTimer_ = 0;
            agentStatusHintExpiresTick_ = 0;
            agentStatusHint_.clear();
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
        case kTimerSymbolHighlight:
            ::KillTimer(hwnd_, kTimerSymbolHighlight);
            symbolTimer_ = 0;
            refreshSymbolHighlightNow();
            break;
        case kTimerIndexUpdate:
            ::KillTimer(hwnd_, kTimerIndexUpdate);
            indexTimer_ = 0;
            flushWorkspaceIndexUpdate();
            break;
        case kTimerSemanticTokens:
            ::KillTimer(hwnd_, kTimerSemanticTokens);
            semanticTimer_ = 0;
            requestSemanticTokensNow();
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
    // v1.4.5 (LIVE-R14-02 / SR-36): draining is UI-thread-only. Production reaches
    // here from the window procedure (or the benchmark/self-test on the UI thread);
    // a defensive non-UI caller re-posts and leaves the queue intact rather than
    // executing UI callbacks off-thread.
    if (::GetCurrentThreadId() != uiThreadId_) {
        if (hwnd_ != nullptr) ::PostMessageW(hwnd_, kMessageQueuedTasks, 0, 0);
        return;
    }
    std::vector<std::function<void()>> tasks;
    std::function<void()> coalescable;
    {
        std::lock_guard<std::mutex> lock(taskMutex_);
        tasks.swap(pendingTasks_);
        coalescable = std::move(coalescableTask_);
        coalescableTask_ = nullptr;
    }
    for (auto& task : tasks) {
        if (quitting_) return;
        if (task) task();
    }
    // The coalescable refresh runs after the critical queue so it observes the
    // final state those callbacks produced.
    if (coalescable && !quitting_) coalescable();
    if ((!tasks.empty() || coalescable) && !quitting_ && hwnd_ != nullptr &&
        ::IsWindow(hwnd_) != 0) {
        relayoutAndPaint();
    }
}

void MainWindow::queueUiTask(std::function<void()> task) {
    if (!task) return;
    // v1.4.5 (LIVE-R14-02 / SR-36 / RAC-109): synchronous execution is allowed
    // ONLY on the UI thread. Every other caller - live-agent bridge, LSP, build,
    // file watcher - is enqueued under taskMutex_ and posted. The queue is never
    // capped/evicted and the callback is never run on the producer thread (the
    // v1.4.4 runInline fallback that raced tabs_/PieceTable/D2DContext is gone).
    if (::GetCurrentThreadId() == uiThreadId_) {
        if (!quitting_) task();
        return;
    }
    {
        std::lock_guard<std::mutex> lock(taskMutex_);
        pendingTasks_.push_back(std::move(task));
    }
    if (hwnd_ != nullptr) ::PostMessageW(hwnd_, kMessageQueuedTasks, 0, 0);
}

void MainWindow::queueUiTaskCoalescable(std::function<void()> task) {
    if (!task) return;
    if (::GetCurrentThreadId() == uiThreadId_) {
        if (!quitting_) task();
        return;
    }
    {
        std::lock_guard<std::mutex> lock(taskMutex_);
        if (coalescableTask_) {
            // Newest state wins; the replaced callback is only an ordinary refresh.
            coalescableTask_ = std::move(task);
        } else if (pendingTasks_.size() >= kCoalescableQueueSoftLimit) {
            // Saturated: absorb the refresh into the single slot instead of
            // growing the unbounded critical queue.
            coalescableTask_ = std::move(task);
        } else {
            pendingTasks_.push_back(std::move(task));
        }
    }
    if (hwnd_ != nullptr) ::PostMessageW(hwnd_, kMessageQueuedTasks, 0, 0);
}

void MainWindow::flushUiTasks() { onQueuedTasks(); }

// v1.4.4 (LIVE-R13-08 / SR-35): openFolder() must rebind the live-agent pipe and
// run/live-agent.json manifest to the *new* workspace root. Calling
// startLiveAgentBridge() alone early-returns while the old listener is still
// running, leaving the bridge bound to the previous folder, so force a
// stop->start cycle. The opt-in switch and the "no workspace => no listener"
// rule are both preserved; when the interface is disabled we only stop.
void MainWindow::restartLiveAgentBridgeForWorkspace() {
    // v1.4.5 (LIVE-R14-03 / BR-112 / RAC-110-②): observable rebind counter so the
    // HWND-free UI regression can prove scanProjectForFile() re-binds the bridge
    // to the discovered root. Only touched on the UI thread.
    ++bridgeRestartCount_;
    if (bridgeStartSuppressedForTest_) return;
    stopLiveAgentBridge();
    if (services_ == nullptr) return;
    if (!services_->settings.acp.externalAgentApi) return;
    if (workspaceRoot_.empty()) return;
    startLiveAgentBridge();
}

// ---------------------------------------------------------------- test hooks

// v1.4.4 (LIVE-R13-08 / LIVE-R13-12) HWND-free regression hooks used by
// tests/ui/ui_lifecycle_queue_test.cpp. They drive the production queue and
// status-hint paths instead of re-implementing the policy in the test.
std::size_t MainWindow::UiTaskQueueSelfTest(std::size_t count) {
    std::size_t ran = 0;
    for (std::size_t i = 0; i < count; ++i) {
        queueUiTask([&ran]() { ++ran; });
    }
    flushUiTasks();
    return ran;
}

// v1.4.5 (T1.2 / RAC-109): HWND-free queue hooks driving the production paths.
void MainWindow::QueueUiTaskForTest(std::function<void()> task) {
    queueUiTask(std::move(task));
}

void MainWindow::QueueUiTaskCoalescableForTest(std::function<void()> task) {
    queueUiTaskCoalescable(std::move(task));
}

std::size_t MainWindow::PendingUiTaskCountForTest() {
    std::lock_guard<std::mutex> lock(taskMutex_);
    return pendingTasks_.size() + (coalescableTask_ ? 1u : 0u);
}

bool MainWindow::AgentHintSurvivesStatusUpdateForTest(const std::string& message) {
    setAgentStatusHint(std::string(message));
    const bool hintShown = statusBar_.transientMessage() == message;
    // The save/close path re-renders the whole status state (LIVE-R13-12: the
    // hint used to vanish at this point).
    updateStatusBar();
    const bool survivedStatusUpdate = statusBar_.transientMessage() == message;
    // ... and then posts its own "已保存" transient message.
    setTransientMessage("已保存");
    const bool survivedTransient = statusBar_.transientMessage() == message;
    setAgentStatusHint({});
    return hintShown && survivedStatusUpdate && survivedTransient;
}

void MainWindow::onImeStartComposition() {
    // v1.4.1 (AGENT-R10-02 / SR-26): while the ACP agent dock owns the keyboard
    // focus the IME composition belongs to its prompt field, never to the editor.
    if (agentPanel_ && agentPanel_->visible() && agentPanel_->focused() &&
        agentPanel_->onImeStartComposition()) {
        // v1.4.1 (AGENT-R10-02 / SR-26): anchor the IME candidate window at the
        // panel's focused input caret instead of the top-left of the window.
        const RectF caret = agentPanel_->imeCaretRect();
        if (!caret.empty()) {
            if (const HIMC context = ::ImmGetContext(hwnd_); context != nullptr) {
                COMPOSITIONFORM form{};
                form.dwStyle = CFS_POINT;
                form.ptCurrentPos.x = static_cast<LONG>(std::lround(caret.left * scale()));
                form.ptCurrentPos.y = static_cast<LONG>(std::lround(caret.top * scale()));
                ::ImmSetCompositionWindow(context, &form);
                ::ImmReleaseContext(hwnd_, context);
            }
        }
        invalidateAll();
        return;
    }
    // v1.4.3 (UI-R12-01 / RAC-96): when the quick-jump popup owns the keyboard the
    // composition belongs to its filter field. Do NOT forward the composition to
    // the editor (that used to jump the candidate window back to the document);
    // anchor the IME window at the filter caret instead.
    if (quickJump_.visible()) {
        const RectF caret = quickJump_.filterCaretRect();
        if (!caret.empty()) {
            if (const HIMC context = ::ImmGetContext(hwnd_); context != nullptr) {
                COMPOSITIONFORM form{};
                form.dwStyle = CFS_POINT;
                form.ptCurrentPos.x = static_cast<LONG>(std::lround(caret.left * scale()));
                form.ptCurrentPos.y = static_cast<LONG>(std::lround(caret.top * scale()));
                ::ImmSetCompositionWindow(context, &form);
                ::ImmReleaseContext(hwnd_, context);
            }
        }
        invalidateAll();
        return;
    }
    imeBridge_.onStartComposition();
    editor_.beginImeComposition();
    invalidateEditor();
}

void MainWindow::onImeEndComposition() {
    if (agentPanel_ && agentPanel_->visible() && agentPanel_->focused() &&
        agentPanel_->onImeEndComposition()) {
        invalidateAll();
        return;
    }
    // v1.4.3 (UI-R12-01 / RAC-96): the popup consumed the composition start, so it
    // must also consume the end; the editor never entered a composition state.
    if (quickJump_.visible()) {
        invalidateAll();
        return;
    }
    imeBridge_.onEndComposition();
    editor_.endImeComposition();
    invalidateEditor();
}

void MainWindow::onImeComposition(WPARAM wParam, LPARAM lParam) {
    const bool panelFocus =
        agentPanel_ && agentPanel_->visible() && agentPanel_->focused();
    if (panelFocus) {
        const HIMC context = ::ImmGetContext(hwnd_);
        if (context == nullptr) return;
        if ((lParam & GCS_RESULTSTR) != 0) {
            const LONG bytes = ::ImmGetCompositionStringW(context, GCS_RESULTSTR, nullptr, 0);
            if (bytes > 0) {
                std::wstring text(static_cast<std::size_t>(bytes) / sizeof(wchar_t), L'\0');
                ::ImmGetCompositionStringW(context, GCS_RESULTSTR, text.data(), bytes);
                agentPanel_->onImeComposition(text, true);
            }
        }
        if ((lParam & GCS_COMPSTR) != 0 && (lParam & GCS_RESULTSTR) == 0) {
            const LONG bytes = ::ImmGetCompositionStringW(context, GCS_COMPSTR, nullptr, 0);
            std::wstring text;
            if (bytes > 0) {
                text.resize(static_cast<std::size_t>(bytes) / sizeof(wchar_t));
                ::ImmGetCompositionStringW(context, GCS_COMPSTR, text.data(), bytes);
            }
            agentPanel_->onImeComposition(text, false);
        }
        ::ImmReleaseContext(hwnd_, context);
        invalidateAll();
        return;
    }
    // v1.4.2 (T3.1 / UI-R11-01 / BR-100 / RAC-90): while the quick-jump popup is
    // visible it owns the keyboard, so an IME-composed CJK/emoji string must reach
    // its filter instead of the editor. GCS_RESULTSTR is the committed text; the
    // in-flight preedit (GCS_COMPSTR) is consumed without committing so pinyin
    // pages never leak into the document.
    if (quickJump_.visible()) {
        const HIMC context = ::ImmGetContext(hwnd_);
        if (context == nullptr) return;
        if ((lParam & GCS_RESULTSTR) != 0) {
            const LONG bytes = ::ImmGetCompositionStringW(context, GCS_RESULTSTR, nullptr, 0);
            if (bytes > 0) {
                std::wstring text(static_cast<std::size_t>(bytes) / sizeof(wchar_t), L'\0');
                ::ImmGetCompositionStringW(context, GCS_RESULTSTR, text.data(), bytes);
                quickJump_.handleImeText(text);
            }
        }
        ::ImmReleaseContext(hwnd_, context);
        invalidateAll();
        return;
    }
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
    const float contentHeight = std::max(80.0f, contentBottom - top);
    buildPanel_.setMaximized(buildPanelMaximized_);
    if (buildPanelVisible_) {
        // U2.1: user-resizable, clamped to [110 DIP, 60% of content height].
        // U2.3: the maximize button expands the panel up to the status bar.
        const float maxPanel = std::max(110.0f, contentHeight * 0.60f);
        panelHeight = buildPanelMaximized_ ? contentHeight
                                           : std::clamp(panelHeightDip_, 110.0f, maxPanel);
        buildPanelRect_ = RectF::FromXYWH(0.0f, contentBottom - panelHeight, width, panelHeight);
        // 4 DIP hot zone straddling the panel's top edge.
        panelSplitterRect_ =
            RectF::FromXYWH(0.0f, buildPanelRect_.top - 2.0f, width, 4.0f);
    } else {
        buildPanelRect_ = {};
        panelSplitterRect_ = {};
    }
    sidebarVisible_ = sidebarVisible_ && !focusMode_;
    float sidebarWidth = 0.0f;
    if (sidebarVisible_) {
        // U2.1: [200 DIP, min(460 DIP, 42% of width)].
        const float maxSidebar = std::max(200.0f, std::min(460.0f, width * 0.42f));
        sidebarWidth = std::clamp(sidebarWidthDip_, 200.0f, maxSidebar);
        sidebarSplitterRect_ =
            RectF::FromXYWH(sidebarWidth - 2.0f, top, 4.0f,
                            std::max(1.0f, contentBottom - panelHeight - top));
    } else {
        sidebarSplitterRect_ = {};
    }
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
    // U1.5: the welcome page owns the empty untitled editor canvas; refresh the
    // recent-file list on every hidden -> visible transition (cheap, cached).
    const bool showWelcome = welcomeShouldShow();
    if (showWelcome && !welcomeVisible_) refreshWelcomeRecentFiles();
    welcomeVisible_ = showWelcome;
    welcome_.setVisible(showWelcome);
    welcome_.setBounds(editorRect_);
}

bool MainWindow::welcomeShouldShow() const {
    if (focusMode_ || settingsVisible_) return false;
    if (activeTab_ < 0 || activeTab_ >= static_cast<int>(tabs_.size())) return true;
    const TabState& tab = tabs_[static_cast<std::size_t>(activeTab_)];
    if (!tab.document) return true;
    // A brand new, untouched, still-empty untitled buffer is the "no document"
    // state: it shows the welcome page and disappears on the first edit.
    if (!tab.document->isUntitled() || tab.document->modified()) return false;
    return tab.document->length() == 0;
}

void MainWindow::refreshWelcomeRecentFiles() {
    std::vector<std::filesystem::path> recent;
    if (services_ != nullptr && services_->config != nullptr) {
        const std::vector<std::string> entries = services_->config->recentFiles();
        recent.reserve(std::min<std::size_t>(8, entries.size()));
        for (const std::string& entry : entries) {
            if (recent.size() >= 8) break;
            if (entry.empty()) continue;
            recent.emplace_back(Utf8ToWide(entry));
        }
    }
    welcome_.setRecentFiles(std::move(recent));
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
    // v1.4.5 (UX-DROP-MICA-01 / BR-111): one opaque theme background only - the
    // translucent title-bar gradient existed solely for the removed
    // composition path.
    d2d_.clear(theme.windowBackground);
    d2d_.fillVerticalGradient(titleBarRect_, theme.titleBarTop, theme.titleBarBottom);
    tabBar_.setChromeOpacity(windowFocusDim());
    d2d_.drawLine({0.0f, kTitleBarHeight - 0.5f}, {clientWidthDip_, kTitleBarHeight - 0.5f},
                  WithAlpha(theme.windowBorder, windowFocusDim()), 1.0f);
    const RectF iconRect = RectF::FromXYWH(12.0f, (kTitleBarHeight - 18.0f) * 0.5f, 18.0f, 18.0f);
    icons_.draw(d2d_, IconId::App, iconRect, WithAlpha(theme.accent, windowFocusDim()));
    const float brandWidth = productLabelWidth();
    if (clientWidthDip_ > brandWidth + 520.0f) {
        d2d_.drawText("NotePad-LiteIDE", fonts_.uiBold(),
                      RectF::FromXYWH(36.0f, 0.0f, brandWidth - 52.0f, kTitleBarHeight),
                      WithAlpha(theme.titleBarForeground, windowFocusDim()),
                      DWRITE_TEXT_ALIGNMENT_LEADING,
                      DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true);
    }
    tabBar_.paint(d2d_);
    drawCaptionButtons(d2d_);
    menuBar_.paint(d2d_);
    if (trustBannerVisible_ || externalBannerVisible_) drawTrustBanner(d2d_);
    if (breadcrumbVisible_) breadcrumb_.paint(d2d_);
    if (sidebarVisible_) fileTree_.paint(d2d_);
    // GUI-PNL-01: 4 DIP splitter hot zones; highlight while hovered or dragged.
    if (sidebarVisible_ && (hoverSidebarSplitter_ || resizeDragMode_ == 1)) {
        d2d_.fillRect(RectF::FromXYWH(sidebarRect_.right - 1.0f, sidebarRect_.top, 2.0f,
                                      sidebarRect_.height()),
                      theme.accent);
    }
    if (buildPanelVisible_ && (hoverPanelSplitter_ || resizeDragMode_ == 2)) {
        d2d_.fillRect(RectF::FromXYWH(0.0f, buildPanelRect_.top - 1.0f, clientWidthDip_, 2.0f),
                      theme.accent);
    }
    editor_.paint(d2d_);
    if (welcomeVisible_) welcome_.paint(d2d_);
    if (settingsVisible_ && settingsTab_) settingsTab_->paint(d2d_, editorRect_);
    // v1.4.0: feature overlays (LSP status/config panel, ACP agent dock). Each panel
    // is a self-drawn card over the editor workspace while visible.
    if (lspPanel_ && lspPanel_->visible()) lspPanel_->paint(d2d_, editorRect_);
    if (agentPanel_ && agentPanel_->visible()) agentPanel_->paint(d2d_, editorRect_);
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
        const D2D1_COLOR_F baseColor = (hover && id == 3) ? theme.closeButtonForegroundHover
                                                          : theme.titleBarForeground;
        const D2D1_COLOR_F color = WithAlpha(baseColor, windowFocusDim());
        icons_.draw(context, icon,
                    RectF::FromXYWH(rect.center().x - 7.0f, rect.center().y - 7.0f, 14.0f, 14.0f),
                    color);
    }
}

void MainWindow::drawTrustBanner(D2DContext& context) {
    // U2.6: both banners share the compact capsule-button language; the external
    // change banner uses the calm information-blue token set (bannerInfo*).
    const Theme& theme = theme_.theme();
    constexpr float kCapsuleHeight = 22.0f;
    constexpr float kCapsuleGap = 8.0f;
    constexpr float kSideMargin = 12.0f;
    constexpr float kRailWidth = 3.0f;
    float top = menuRect_.bottom;
    if (trustBannerVisible_) {
        const RectF banner = RectF::FromXYWH(0.0f, top, clientWidthDip_, kBannerHeight);
        context.fillRect(banner, theme.bannerBackground);
        // Warning-strength accent rail: the alert is never toned down.
        context.fillRect(RectF::FromXYWH(banner.left, banner.top, kRailWidth, banner.height()),
                         theme.bannerAccent);
        const bool showIcon = clientWidthDip_ > 360.0f;
        if (showIcon) {
            icons_.draw(context, IconId::Shield,
                        RectF::FromXYWH(banner.left + 12.0f, banner.top + 10.0f, 16.0f, 16.0f),
                        theme.bannerAccent);
        }
        const float textLeft = banner.left + (showIcon ? 36.0f : 20.0f);
        // RAC-07: measure the button and pick a sentence that fits the remaining
        // width so 150%/200% layouts never overlap or clip. The alert copy is
        // shortened (never removed) before any action is considered.
        const std::wstring trustButtonText = L"信任此文件夹";
        const float trustButtonWidth =
            BannerCapsuleWidth(fonts_, trustButtonText, 96.0f);
        trustButtonRect_ = RectF::FromXYWH(banner.right - kSideMargin - trustButtonWidth,
                                           banner.top + (kBannerHeight - kCapsuleHeight) * 0.5f,
                                           trustButtonWidth, kCapsuleHeight);
        const float trustTextWidth = std::max(20.0f, trustButtonRect_.left - 8.0f - textLeft);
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
                         RectF::FromXYWH(textLeft, banner.top, trustTextWidth, kBannerHeight),
                         theme.bannerForeground, DWRITE_TEXT_ALIGNMENT_LEADING,
                         DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true);
        DrawBannerCapsule(context, fonts_, trustButtonRect_, trustButtonText, theme.bannerAccent,
                          theme.accentForeground, theme.bannerAccent);
        context.drawLine({0.0f, banner.bottom - 0.5f}, {clientWidthDip_, banner.bottom - 0.5f},
                         theme.panelBorder, 1.0f);
        top = banner.bottom;
    }
    if (externalBannerVisible_) {
        const RectF banner = RectF::FromXYWH(0.0f, top, clientWidthDip_, kBannerHeight);
        context.fillRect(banner, theme.bannerInfoBackground);
        context.fillRect(RectF::FromXYWH(banner.left, banner.top, kRailWidth, banner.height()),
                         theme.bannerInfoAccent);
        icons_.draw(context, IconId::Refresh,
                    RectF::FromXYWH(banner.left + 12.0f, banner.top + 10.0f, 16.0f, 16.0f),
                    theme.bannerInfoAccent);
        // Narrow windows: shorten the copy first ("外部修改"), then drop the
        // secondary action; the primary "重新加载" button always stays.
        const bool compact = clientWidthDip_ < 720.0f;
        const bool showSecondary = clientWidthDip_ >= 560.0f;
        const std::wstring reloadLabel = L"重新加载";
        const std::wstring keepLabel = L"保留本地";
        const float reloadWidth = BannerCapsuleWidth(fonts_, reloadLabel, 84.0f);
        const float keepWidth = BannerCapsuleWidth(fonts_, keepLabel, 92.0f);
        const float capsuleTop = banner.top + (kBannerHeight - kCapsuleHeight) * 0.5f;
        float rightEdge = banner.right - kSideMargin;
        keepButtonRect_ = {};
        if (showSecondary) {
            keepButtonRect_ =
                RectF::FromXYWH(rightEdge - keepWidth, capsuleTop, keepWidth, kCapsuleHeight);
            rightEdge = keepButtonRect_.left - kCapsuleGap;
        }
        reloadButtonRect_ =
            RectF::FromXYWH(rightEdge - reloadWidth, capsuleTop, reloadWidth, kCapsuleHeight);
        std::string text = compact ? "外部修改: " : "文件已在外部被修改: ";
        text += externalBannerFile_;
        const float textLeft = banner.left + 36.0f;
        const float textWidth = std::max(20.0f, reloadButtonRect_.left - 8.0f - textLeft);
        context.drawTextEllipsis(
            text, fonts_.uiSmall(),
            RectF::FromXYWH(textLeft, banner.top, textWidth, kBannerHeight),
            theme.bannerInfoForeground, DWRITE_TEXT_ALIGNMENT_LEADING,
            DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        DrawBannerCapsule(context, fonts_, reloadButtonRect_, reloadLabel,
                          theme.bannerInfoAccent, theme.accentForeground,
                          theme.bannerInfoAccent);
        if (showSecondary) {
            DrawBannerCapsule(context, fonts_, keepButtonRect_, keepLabel, theme.surfaceElevated,
                              theme.bannerInfoForeground,
                              WithAlpha(theme.bannerInfoAccent, 0.55f));
        }
        context.drawLine({0.0f, banner.bottom - 0.5f}, {clientWidthDip_, banner.bottom - 0.5f},
                         theme.panelBorder, 1.0f);
    }
}

// ---------------------------------------------------------------- input

void MainWindow::updateSplitterHover(PointF point) {
    const bool sidebarHover = sidebarVisible_ && sidebarSplitterRect_.contains(point);
    const bool panelHover = buildPanelVisible_ && panelSplitterRect_.contains(point);
    if (sidebarHover != hoverSidebarSplitter_ || panelHover != hoverPanelSplitter_) {
        hoverSidebarSplitter_ = sidebarHover;
        hoverPanelSplitter_ = panelHover;
        invalidateAll();
    }
    if (sidebarHover || panelHover) {
        ::SetCursor(::LoadCursorW(nullptr, sidebarHover ? IDC_SIZEWE : IDC_SIZENS));
    }
}

void MainWindow::persistLayoutSizes() {
    if (services_ == nullptr || services_->config == nullptr) return;
    services_->config->setInt("layout.sidebarWidth", static_cast<int>(std::lround(sidebarWidthDip_)));
    services_->config->setInt("layout.panelHeight", static_cast<int>(std::lround(panelHeightDip_)));
    std::string error;
    services_->config->saveIfDirty(&error);
}

void MainWindow::onMouseMove(PointF point, bool dragging) {
    // v1.4.0: overlays track hover first.
    if (lspPanel_ && lspPanel_->visible() && lspPanel_->onMouseMove(point)) {
        invalidateAll();
        return;
    }
    if (agentPanel_ && agentPanel_->visible() && agentPanel_->onMouseMove(point)) {
        invalidateAll();
        return;
    }
    if (!trackingMouse_) {
        TRACKMOUSEEVENT track{};
        track.cbSize = sizeof(track);
        track.dwFlags = TME_LEAVE;
        track.hwndTrack = hwnd_;
        ::TrackMouseEvent(&track);
        trackingMouse_ = true;
    }
    hoverPoint_ = point;
    if (resizeDragMode_ == 1) {
        tooltip_.hide();
        const float maxSidebar = std::max(200.0f, std::min(460.0f, clientWidthDip_ * 0.42f));
        sidebarWidthDip_ = std::clamp(resizeDragStartSize_ + (point.x - resizeDragOrigin_.x),
                                      200.0f, maxSidebar);
        relayoutAndPaint();
        return;
    }
    if (resizeDragMode_ == 2) {
        tooltip_.hide();
        const float contentTop = breadcrumbVisible_ ? breadcrumbRect_.bottom : menuRect_.bottom;
        const float statusTop = services_->settings.showStatusBar ? statusRect_.top : clientHeightDip_;
        const float maxPanel = std::max(110.0f, (statusTop - contentTop) * 0.60f);
        // Dragging the top edge up grows the panel.
        panelHeightDip_ = std::clamp(resizeDragStartSize_ - (point.y - resizeDragOrigin_.y),
                                     110.0f, maxPanel);
        relayoutAndPaint();
        return;
    }
    updateSplitterHover(point);
    if (settingsVisible_ && settingsTab_ &&
        (editorRect_.contains(point) || settingsTab_->sliderDraggingForTest())) {
        tooltip_.hide();
        settingsTab_->onMouseMove(point);
        ::SetCursor(::LoadCursorW(nullptr, IDC_ARROW));
        invalidateAll();
        return;
    }
    // v1.3.0 BR-66 / UI-R8-01: moving the mouse out of the Settings work area
    // must clear the residual row hover highlight (the v1.2.0 path left the
    // last hovered control lit while the pointer was elsewhere).
    if (settingsVisible_ && settingsTab_ && !dragging) {
        if (settingsTab_->onMouseMove(PointF{-1.0f, -1.0f})) invalidateAll();
    }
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
    // v1.4.0 (UI-R9-02): always forward. TabBar ignores points outside its
    // strip for hover, but the active drag must keep tracking (vertical detach)
    // and leaving the strip must clear residual overflow-button hover.
    changed = tabBar_.onMouseMove(point) || changed;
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
    if (welcomeVisible_) {
        changed = welcome_.onMouseMove(point) || changed;
        if (editorRect_.contains(point)) {
            // The welcome page is a click surface, never a text caret target.
            tooltip_.hide();
            cursorText_ = false;
            ::SetCursor(::LoadCursorW(nullptr, IDC_ARROW));
            if (changed) invalidateAll();
            return;
        }
    }
    changed = editor_.handleMouseHover(point) || changed;
    const CursorShape cursor = editor_.cursorAt(point);
    cursorText_ = cursor == CursorShape::Text;
    // v1.2.0 T2.2: Ctrl+Hover / CodeLens hover show the clickable hand cursor.
    ::SetCursor(::LoadCursorW(nullptr, cursor == CursorShape::Hand
                                          ? IDC_HAND
                                          : (cursorText_ ? IDC_IBEAM : IDC_ARROW)));
    // Hover tooltips are evaluated after the per-component hover state so the
    // first mousemove onto a target already carries the right text.
    updateTooltip(point);
    if (changed) invalidateAll();
    if (dragging) {
        if (editorRect_.contains(point)) {
            editor_.handleMouseMove(point, true);
            invalidateEditor();
        }
    }
}

UINT MainWindow::showThemedMenu(std::vector<ThemedMenuItem> items, POINT screenAnchor,
                                bool above, ThemedPopupMenu::OpenTrigger trigger) {
    // A hover tooltip must never float over the modal self-drawn menu.
    tooltip_.hide();
    return themedPopup_.show(hwnd_, std::move(items), screenAnchor, above, trigger);
}

void MainWindow::bindNavigationCommands() {
    // v1.3.0 BR-59 / UX-R8-03: the three commands that used to be hard-coded
    // Alt+F12 / Alt+Left / Alt+Right branches in onKeyDown now go through the
    // CommandController so the shortcut map can rebind them. The default chords
    // are installed by CommandController::installDefaultShortcuts().
    commands_.bind(Command::PeekDefinition, [this]() { peekDefinition(); });
    commands_.bind(Command::NavigateBack, [this]() { navigateBack(); });
    commands_.bind(Command::NavigateForward, [this]() { navigateForward(); });
}

MainWindow::BuildPresetState MainWindow::ResolveBuildPreset(bool debug,
                                                           const std::string& defaultFlags) {
    BuildPresetState state;
    state.debug = debug;
    state.customFlags = defaultFlags;
    return state;
}

void MainWindow::PersistBuildPreset(ConfigStore& config, const BuildPresetState& state) {
    config.setBool("build.debugPreset", state.debug);
    config.setString("build.customFlags", state.customFlags);
}

MainWindow::BuildPresetState MainWindow::LoadBuildPreset(const ConfigStore& config) {
    BuildPresetState state;
    state.debug = config.getBool("build.debugPreset", true);
    state.customFlags = config.getString("build.customFlags", "");
    return state;
}

void MainWindow::showFontFamilyMenu(RectF anchor, const std::vector<std::string>& choices,
                                    const std::string& current) {
    if (hwnd_ == nullptr || choices.empty()) return;
    std::vector<ThemedMenuItem> items;
    items.reserve(choices.size());
    std::vector<std::string> selectable;
    selectable.reserve(choices.size());
    std::size_t rows = 0;
    std::size_t separators = 0;
    UINT nextId = 0;
    for (const std::string& choice : choices) {
        ThemedMenuItem item;
        if (choice.empty()) {
            // Group separator between recommended and the rest (BR-57 model).
            item.separator = true;
            ++separators;
            items.push_back(std::move(item));
            continue;
        }
        item.id = ++nextId;
        item.label = Utf8ToWide(choice);
        item.checked = FontManager::FamilyNameEquals(choice, current);
        if (!fonts_.isMonospaceFamilyInstalled(choice)) {
            // A hand-written config.json family the DirectWrite enumeration did
            // not report: keep it selectable and mark it as custom.
            item.shortcut = L"自定义";
        }
        selectable.push_back(choice);
        ++rows;
        items.push_back(std::move(item));
    }
    if (rows == 0) return;
    POINT screenAnchor{static_cast<LONG>(std::lround(anchor.left * scale())),
                       static_cast<LONG>(std::lround(anchor.bottom * scale()))};
    ::ClientToScreen(hwnd_, &screenAnchor);
    const bool above = ShouldOpenMenuAbove(hwnd_, screenAnchor, rows, separators);
    // v1.4.0 (BR-77): opened upwards the menu grows from this anchor, so anchor at
    // the control's top edge; otherwise it covered the font input box.
    if (above) {
        POINT topAnchor{static_cast<LONG>(std::lround(anchor.left * scale())),
                        static_cast<LONG>(std::lround(anchor.top * scale()))};
        ::ClientToScreen(hwnd_, &topAnchor);
        screenAnchor.y = topAnchor.y;
    }
    const UINT selected = showThemedMenu(std::move(items), screenAnchor, above,
                                         ThemedPopupMenu::OpenTrigger::LeftClick);
    if (selected == 0 || selected > selectable.size()) return;
    if (settingsTab_ != nullptr) {
        // applySettingsFromTab (via notifyChanged) hot-switches fonts_ and
        // persists editor.fontFamily atomically.
        settingsTab_->setFontFamily(selectable[selected - 1]);
    }
}

void MainWindow::showAllTabsMenu(RectF anchor) {
    if (hwnd_ == nullptr || tabs_.empty()) return;
    std::vector<ThemedMenuItem> items;
    items.reserve(tabs_.size());
    std::vector<int> selectable;
    selectable.reserve(tabs_.size());
    UINT nextId = 0;
    for (int index = 0; index < static_cast<int>(tabs_.size()); ++index) {
        const TabState& tab = tabs_[static_cast<std::size_t>(index)];
        if (!tab.document) continue;
        ThemedMenuItem item;
        item.id = ++nextId;
        std::wstring label = Utf8ToWide(displayTitleForTab(index));
        if (tab.document->modified()) label = L"\u25CF " + label;  // unsaved dot
        item.label = std::move(label);
        item.checked = index == activeTab_;
        if (tab.document->isUntitled()) {
            item.shortcut = L"未命名";
        } else {
            std::error_code relativeError;
            const std::filesystem::path relativePath =
                workspaceRoot_.empty()
                    ? tab.document->path()
                    : std::filesystem::relative(tab.document->path(), workspaceRoot_,
                                                relativeError);
            item.shortcut = Utf8ToWide(PathToUtf8(
                relativeError ? tab.document->path() : relativePath));
        }
        selectable.push_back(index);
        items.push_back(std::move(item));
    }
    if (selectable.empty()) return;
    POINT screenAnchor{static_cast<LONG>(std::lround(anchor.left * scale())),
                       static_cast<LONG>(std::lround(anchor.bottom * scale()))};
    ::ClientToScreen(hwnd_, &screenAnchor);
    const bool above = ShouldOpenMenuAbove(hwnd_, screenAnchor, items.size(), 0);
    const UINT selected = showThemedMenu(std::move(items), screenAnchor, above,
                                         ThemedPopupMenu::OpenTrigger::LeftClick);
    if (selected == 0 || selected > selectable.size()) return;
    // v1.4.0 (UI-R9-02): picking a document tab from the overflow list leaves the
    // Settings page - the v1.3.0 menu switched the active tab behind a settings
    // page that stayed open.
    if (settingsVisible_) closeSettingsTab();
    // activateTab() ends in updateTabStrip() -> TabBar::setTabs(), which
    // re-clamps the scroll and reveals the newly active tab (BR-58).
    activateTab(selectable[selected - 1]);
}

void MainWindow::updateTooltip(PointF point) {
    std::wstring text;
    if (tabBar_.bounds().contains(point)) {
        text = tabBar_.tooltipForHovered();
    } else if (breadcrumbVisible_ && breadcrumbRect_.contains(point)) {
        text = breadcrumb_.tooltipTextForHovered();
    } else if (sidebarVisible_ && sidebarRect_.contains(point)) {
        text = fileTree_.tooltipForHovered();
    } else if (services_->settings.showStatusBar && statusRect_.contains(point)) {
        const int region = statusBar_.regionAt(point);
        if (region != StatusBar::RegionNone) text = statusTooltipText(region);
    }
    if (text.empty()) {
        tooltip_.hide();
        return;
    }
    POINT anchor{static_cast<LONG>(std::lround(point.x * scale())),
                 static_cast<LONG>(std::lround(point.y * scale()))};
    ::ClientToScreen(hwnd_, &anchor);
    tooltip_.updateTarget(hwnd_, anchor, std::move(text));
}

std::wstring MainWindow::statusTooltipText(int region) {
    const StatusState& state = statusBar_.state();
    switch (region) {
        case StatusBar::RegionPosition:
            return L"光标位置: 第 " + std::to_wstring(state.line) + L" 行, 第 " +
                   std::to_wstring(state.column) + L" 列";
        case StatusBar::RegionSelection:
            return L"已选择 " + std::to_wstring(state.selectionChars) + L" 个字符";
        case StatusBar::RegionDiagnostics:
            return L"问题: " + std::to_wstring(state.errorCount) + L" 个错误, " +
                   std::to_wstring(state.warningCount) + L" 个警告（点击打开问题面板）";
        case StatusBar::RegionEncoding:
            return L"文本编码: " + Utf8ToWide(state.encoding) + L"（点击更改, 下次保存时转换）";
        case StatusBar::RegionLineEnding:
            return L"行尾序列: " + Utf8ToWide(state.lineEnding) + L"（点击更改, 下次保存时转换）";
        case StatusBar::RegionLanguage:
            return L"语言模式: " + Utf8ToWide(state.language) + L"（点击切换语法解析）";
        case StatusBar::RegionIndent:
            return L"缩进: " + Utf8ToWide(state.indent);
        case StatusBar::RegionToolchain: {
            const ToolchainInfo* toolchain = activeToolchainInfo();
            if (toolchain == nullptr) return Utf8ToWide(state.toolchainLabel);
            std::wstring text = Utf8ToWide(toolchain->name);
            if (!toolchain->version.empty()) {
                text += L"\n版本: " + Utf8ToWide(toolchain->version);
            }
            switch (toolchain->trust) {
                case TrustLevel::L1System: text += L"\n信任: L1 官方/系统"; break;
                case TrustLevel::L2User: text += L"\n信任: L2 用户工具链"; break;
                case TrustLevel::L3Untrusted: text += L"\n信任: L3 手动高危"; break;
            }
            if (toolchain->environmentCached) text += L"\n环境缓存: 就绪";
            if (!toolchain->binDirectory.empty()) {
                text += L"\n目录: " + toolchain->binDirectory.wstring();
            }
            return text;
        }
        case StatusBar::RegionLsp:
            return state.lspLabel.empty() ? std::wstring(L"LSP: 未连接")
                                          : L"LSP: " + Utf8ToWide(state.lspLabel);
        case StatusBar::RegionBuild:
            return L"编译 (F7): 使用当前工具链构建活动文档";
        case StatusBar::RegionRun:
            return state.canRun ? std::wstring(L"运行上次构建结果 (F5)")
                                : std::wstring(L"运行: 尚未构建可执行文件");
        case StatusBar::RegionTrust:
            return state.trusted ? std::wstring(L"工作区已信任")
                                 : std::wstring(L"工作区受限: 点击信任以启用构建/外部 LSP");
        case StatusBar::RegionMessage: {
            const std::string& message = statusBar_.transientMessage();
            return message.empty() ? std::wstring() : Utf8ToWide(message);
        }
        default:
            return {};
    }
}

void MainWindow::onMouseDown(PointF point, MouseButton button, int clickCount) {
    tooltip_.hide();
    // v1.4.0: overlays get the first chance at the click.
    if (lspPanel_ && lspPanel_->visible() && lspPanel_->onMouseDown(point, button)) {
        invalidateAll();
        return;
    }
    if (agentPanel_ && agentPanel_->visible() && agentPanel_->onMouseDown(point, button)) {
        invalidateAll();
        return;
    }
    // v1.4.1 (AGENT-R10-02): a click outside the agent dock hands the keyboard /
    // IME focus back to the editor (the panel itself grabbed it on click).
    if (agentPanel_ && agentPanel_->visible() && agentPanel_->focused()) {
        agentPanel_->setFocused(false);
    }
    // GUI-PNL-04: any click outside the panel body releases its keyboard focus.
    if (buildPanel_.hasKeyboardFocus() &&
        !(buildPanelVisible_ && buildPanelRect_.contains(point))) {
        buildPanel_.setKeyboardFocus(false);
    }
    // U2.1: start resizing the side bar / bottom panel.
    if (button == MouseButton::Left && sidebarVisible_ && sidebarSplitterRect_.contains(point)) {
        resizeDragMode_ = 1;
        resizeDragOrigin_ = point;
        resizeDragStartSize_ = sidebarWidthDip_;
        return;
    }
    if (button == MouseButton::Left && buildPanelVisible_ && panelSplitterRect_.contains(point)) {
        resizeDragMode_ = 2;
        resizeDragOrigin_ = point;
        resizeDragStartSize_ = panelHeightDip_;
        return;
    }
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
        // BR-58: paging (< >) and the "v" dropdown own their own scroll/menu
        // behaviour; force-refreshing the strip here would snap the just-applied
        // page offset back to the active tab.
        const bool overflowControl = tabBar_.isOverflowControl(point);
        tabBar_.onMouseDown(point, button);
        if (!overflowControl) updateTabStrip();
        invalidateAll();
        return;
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
    if (sidebarVisible_ && sidebarRect_.contains(point)) {
        // U2.2: right-click rows open the self-drawn tree context menu; the
        // panel handles Left (open) and Right (delegate.onContextMenu) itself.
        fileTree_.onMouseDown(point, button);
        invalidateAll();
        return;
    }
    if (button == MouseButton::Left && buildPanelVisible_ && buildPanelRect_.contains(point)) {
        buildPanel_.setKeyboardFocus(true);
        buildPanel_.onMouseDown(point, button);
        invalidateAll();
        return;
    }
    if (button == MouseButton::Left && services_->settings.showStatusBar &&
        statusRect_.contains(point)) {
        statusBar_.onMouseDown(point);
        return;
    }
    // FUNC-R5-02: the embedded Settings tab owns the whole editor area; route
    // every button (including right-click) there so nothing falls through to the
    // hidden editor or its context menu.
    if (settingsVisible_ && settingsTab_ && editorRect_.contains(point)) {
        if (button == MouseButton::Left) settingsTab_->onMouseDown(point, button);
        // Right-click inside the settings page is swallowed (no editor menu).
        invalidateAll();
        return;
    }
    if (button == MouseButton::Left && welcomeVisible_ && editorRect_.contains(point) &&
        welcome_.onMouseDown(point)) {
        invalidateAll();
        return;
    }
    if (editorRect_.contains(point)) {
        const bool shift = (::GetKeyState(VK_SHIFT) & 0x8000) != 0;
        const bool ctrl = (::GetKeyState(VK_CONTROL) & 0x8000) != 0;
        if (button == MouseButton::Right) {
            // v1.2.0 T2.5 (3): the editor context menu acts on the clicked
            // symbol, so move the caret there before opening it.
            editor_.setCaretOffset(editor_.offsetAt(point), false);
            onEditorContextMenu(point, false);
            invalidateEditor();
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
    // v1.4.0: overlays consume their own releases first.
    if (lspPanel_ && lspPanel_->visible() && lspPanel_->onMouseUp(point, button)) {
        invalidateAll();
        return;
    }
    if (agentPanel_ && agentPanel_->visible() && agentPanel_->onMouseUp(point, button)) {
        invalidateAll();
        return;
    }
    // v1.3.0 BR-66 / UI-R8-01: releasing a splitter drag must always win, even
    // while the Settings page is open (the v1.2.0 early return left the splitter
    // "stuck" because resizeDragMode_ was never cleared).
    if (button == MouseButton::Left && resizeDragMode_ != 0) {
        resizeDragMode_ = 0;
        updateSplitterHover(point);
        persistLayoutSizes();
        relayoutAndPaint();
        return;
    }
    // Release an in-flight tab drag before any Settings-tab early return so a
    // tab dragged and released over the settings area never stays captured.
    const bool tabDragActive = button == MouseButton::Left && tabBar_.hasActiveDrag();
    if (button == MouseButton::Left) tabBar_.onMouseUp(point, button);
    // FUNC-R6-08 + BR-66: the Settings page only owns the release when it is
    // actually dragging (slider) or the release lands inside its content area.
    if (button == MouseButton::Left && settingsVisible_ && settingsTab_ &&
        (settingsTab_->isDragging() || editorRect_.contains(point))) {
        settingsTab_->onMouseUp(point);
        invalidateAll();
        return;
    }
    if (button == MouseButton::Left) {
        bool changed = fileTree_.onMouseMove(PointF{-1.0f, -1.0f});
        (void)changed;
        changed = buildPanel_.onMouseMove(PointF{-1.0f, -1.0f});
        (void)changed;
        // BR-58: only a finished tab drag needs a strip refresh; refreshing on
        // every unrelated release would yank the paged strip back to the active
        // tab (TabBar::setTabs now reveals the active page by design).
        if (tabDragActive) updateTabStrip();
    }
    editor_.handleMouseUp(point);
    invalidateAll();
}

void MainWindow::onMouseWheel(PointF point, float delta) {
    // v1.4.1 (UI-R10-02 / BR-92): the quick-jump popup consumes the wheel while
    // it is visible; v1.4.0 let the wheel scroll the editor behind it.
    if (quickJump_.visible() && quickJump_.handleMouseWheel(point, delta)) {
        invalidateAll();
        return;
    }
    // v1.4.0: overlay panels own the wheel while visible.
    if (lspPanel_ && lspPanel_->visible() && lspPanel_->onMouseWheel(point, delta)) {
        invalidateAll();
        return;
    }
    if (agentPanel_ && agentPanel_->visible() && agentPanel_->onMouseWheel(point, delta)) {
        invalidateAll();
        return;
    }
    if (settingsVisible_ && settingsTab_ && editorRect_.contains(point)) {
        settingsTab_->onMouseWheel(point, delta); invalidateAll(); return;
    }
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
    // v1.4.0: overlays get keys first (Esc closes them).
    if (lspPanel_ && lspPanel_->visible() && lspPanel_->onKeyDown(virtualKey)) {
        invalidateAll();
        return;
    }
    if (agentPanel_ && agentPanel_->visible() && agentPanel_->onKeyDown(virtualKey)) {
        invalidateAll();
        return;
    }
    if (settingsVisible_ && settingsTab_) {
        if (virtualKey == VK_ESCAPE) {
            closeSettingsTab();
            return;
        }
        settingsTab_->onKeyDown(virtualKey);
        // FUNC-R5-02: never leak keys into the hidden editor while settings is up.
        invalidateAll();
        return;
    }
    const bool ctrl = (::GetKeyState(VK_CONTROL) & 0x8000) != 0;
    const bool shift = (::GetKeyState(VK_SHIFT) & 0x8000) != 0;
    const bool alt = (::GetKeyState(VK_MENU) & 0x8000) != 0;
    // v1.3.0 BR-59: Alt+F12 (Peek definition) and Alt+Left/Alt+Right
    // (navigation history) are no longer hard-coded here; they are ordinary
    // CommandController shortcuts (default chords, user-rebindable) resolved by
    // lookupShortcut() below, with handlers bound in bindNavigationCommands().
    // Ctrl/Shift alone toggle the Ctrl+Hover underline affordance: repaint so
    // the underline and hand cursor appear before the next mouse move (T2.2).
    if (virtualKey == VK_CONTROL || virtualKey == VK_SHIFT) {
        invalidateEditor();
    }
    // FUNC-R6-06: F10 opens the menu bar from the keyboard (Keyboard trigger).
    if (virtualKey == VK_F10 && !ctrl && !shift && !alt) {
        openMenuBarMenu(0, ThemedPopupMenu::OpenTrigger::Keyboard);
        return;
    }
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
        // v1.2.0 T2.2/T2.5: Esc first closes Peek / signature / snippet UI.
        if (editor_.dismissTransientOverlays()) {
            invalidateEditor();
            return;
        }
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
    // v1.4.1 (AGENT-R10-02 / SR-26): only the *focused* agent dock owns typing.
    // The v1.4.0 code intercepted every character whenever the panel was merely
    // visible, so clicking back into the editor could not type any more.
    if (agentPanel_ && agentPanel_->visible() && agentPanel_->focused()) {
        // AgentPanel::onChar feeds the prompt/executable fields (void API).
        agentPanel_->onChar(character);
        invalidateAll();
        return;
    }
    if (lspPanel_ && lspPanel_->visible() && lspPanel_->onChar(character)) {
        invalidateAll();
        return;
    }
    if (settingsVisible_ && settingsTab_) {
        settingsTab_->onChar(character);
        invalidateAll();
        return;  // FUNC-R5-02: consume typing for the settings filter box.
    }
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
    // v1.3.0 BR-67: persist the build preset alongside the AppSettings schema
    // (Settings.* is a frozen shared module; the two keys ride in config.json).
    PersistBuildPreset(*services_->config, BuildPresetState{buildDebugPreset_, customBuildFlags_});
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
    // v1.4.4 (LIVE-R13-12 / SR-35): an active live-agent edit hint owns the
    // status line for its 8 s lifetime. The save/close path that follows
    // applyEdits() posts "已保存" here and used to erase the "Ctrl+Z" instruction
    // before the user could read it.
    if (!TransientMessageMayOverride(agentStatusHintExpiresTick_, ::GetTickCount64())) {
        return;
    }
    statusBar_.setTransientMessage(std::move(message));
    if (messageTimer_ != 0) ::KillTimer(hwnd_, kTimerMessage);
    messageTimer_ = ::SetTimer(hwnd_, kTimerMessage, 4000, nullptr);
    invalidateAll();
}

void MainWindow::setAgentStatusHint(std::string message) {
    // v1.4.4 (LIVE-R13-12 / SR-35): dedicated 8 s hint slot for "外部 Agent 已编辑
    // …（可 Ctrl+Z 单步撤销）". It is independent of the 4 s ordinary transient so
    // updateStatusBar()/save/close cannot clear it early, and it always picks the
    // most recent agent edit. An empty message clears the slot immediately.
    if (agentHintTimer_ != 0 && hwnd_ != nullptr) {
        ::KillTimer(hwnd_, kTimerAgentHint);
    }
    agentHintTimer_ = 0;
    agentStatusHint_ = std::move(message);
    if (agentStatusHint_.empty()) {
        agentStatusHintExpiresTick_ = 0;
        statusBar_.setTransientMessage({});
        invalidateAll();
        return;
    }
    agentStatusHintExpiresTick_ = ::GetTickCount64() + kAgentStatusHintLifetimeMs;
    statusBar_.setTransientMessage(agentStatusHint_);
    if (hwnd_ != nullptr) {
        agentHintTimer_ = ::SetTimer(hwnd_, kTimerAgentHint, kAgentStatusHintLifetimeMs, nullptr);
    }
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
                  "ws_mb_idle=%.2f private_mb_idle=%.2f renderer=hwnd\n",
                  startupMs, benchmarkWsInitialMb_, wsIdleMb, privateIdleMb);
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

void MainWindow::openSettingsTab() {
    if (!settingsTab_) return;
    settingsTab_->setSettings(services_->settings,
        services_->config ? services_->config->getString("appearance.themeName", "") : std::string());
    settingsVisible_ = true;
    updateTabStrip();
    if (!services_->startupFallbackReason.empty() || services_->paths.portable) {
        setTransientMessage("配置目录: " + npide::path::PathToUtf8(services_->paths.baseDir));
    }
    relayoutAndPaint();
}

void MainWindow::closeSettingsTab() {
    if (!settingsVisible_) return;
    settingsVisible_ = false;
    updateTabStrip();
    relayoutAndPaint();
    ::SetFocus(hwnd_);
}

bool MainWindow::configJsonDirtyInEditor() const {
    for (const TabState& tab : tabs_) {
        if (!tab.document || tab.document->isUntitled() || !tab.document->modified()) continue;
        if (npide::path::EqualI(npide::path::PathToUtf8(tab.document->path()),
                                npide::path::PathToUtf8(services_->paths.configFile))) {
            return true;
        }
    }
    return false;
}

void MainWindow::applySettingsFromTab(const AppSettings& settings,
                                      const std::string& themeName) {
    if (services_ == nullptr) return;
    services_->settings = settings;
    if (!themeName.empty() && theme_ .setThemeByName(themeName)) {
        services_->settings.theme = theme_.effectiveDark() ? ThemeMode::Dark : ThemeMode::Light;
    }
    if (services_->config != nullptr) {
        if (!configJsonDirtyInEditor()) {
            services_->settings.SaveTo(*services_->config);
            services_->config->setString("appearance.themeName", themeName);
            std::string error;
            services_->config->save(&error);
        } else {
            setTransientMessage("config.json 正在编辑且未保存，设置暂存内存未写盘");
        }
    }
    applyTheme();
    fonts_.updateSettings(services_->settings.editor);
    editor_.setSettings(services_->settings.editor);
    editor_.setOverlayScrollbars(services_->settings.overlayScrollbars);
    breadcrumbVisible_ = services_->settings.showBreadcrumb;
    sidebarVisible_ = services_->settings.showFileTree;
    if (sidebarVisible_) ensureFileTreeLoaded();
    updateStatusBar();
    // v1.2.0 T0.3 (4): the intelligence switches take effect immediately.
    applyIntelligenceToggles();
    // v1.4.3 (EXT-AGENT-01 / SR-32 / RAC-99): config.json edits or the settings
    // page switch take effect without a restart (fail-closed when disabled).
    if (services_->settings.acp.externalAgentApi) {
        if (!liveAgentBridgeRunning()) startLiveAgentBridge();
    } else if (liveAgentBridgeRunning()) {
        stopLiveAgentBridge();
    }
    relayoutAndPaint();
}

void MainWindow::openConfigJsonSource() {
    if (services_->config == nullptr) return;
    if (!services_->config->configFileExists()) {
        std::string error;
        if (!AppSettings::materializeConfig(*services_->config, &error)) {
            setTransientMessage("无法创建设置文件: " + error);
            return;
        }
    }
    settingsVisible_ = false;
    openFile(services_->paths.configFile, std::nullopt, FileOpenSource::Settings);
    updateTabStrip();
}

}  // namespace npide::ui
