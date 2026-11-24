// SPDX-License-Identifier: MIT
// Toolchain manager dialog: Direct2D self-drawn themed window (v1.1.0 GUI-DLG-01).
#include "ui/ToolchainDialog.hpp"

#include <commdlg.h>
#include <dwmapi.h>
#include <imm.h>
#include <windowsx.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string_view>

#include "core/Encoding.hpp"
#include "core/PathUtil.hpp"
#include "core/Settings.hpp"
#include "ui/D2DContext.hpp"
#include "ui/DpiGeometry.hpp"
#include "ui/FontManager.hpp"
#include "ui/ImageAssets.hpp"
#include "ui/ModalCard.hpp"
#include "ui/ThemeManager.hpp"

#pragma comment(lib, "comdlg32.lib")
#pragma comment(lib, "dwmapi.lib")
#pragma comment(lib, "imm32.lib")

namespace npide::ui {
namespace {

constexpr int kBtnRefresh = 1;
constexpr int kBtnActivate = 2;
constexpr int kBtnBrowse = 3;
constexpr int kBtnClose = 4;

constexpr float kPadding = 14.0f;
constexpr float kHeaderHeight = 52.0f;
constexpr float kCardHeight = 64.0f;
constexpr float kCardGap = 6.0f;
constexpr float kFlagsRowHeight = 40.0f;
constexpr float kActionHeight = 36.0f;
constexpr float kButtonHeight = 32.0f;

std::wstring Wide(std::string_view text) { return Utf8ToWide(text); }

std::size_t PrevUtf8(std::string_view text, std::size_t position) {
    if (position == 0) return 0;
    --position;
    while (position > 0 && (static_cast<unsigned char>(text[position]) & 0xC0) == 0x80) --position;
    return position;
}

std::size_t NextUtf8(std::string_view text, std::size_t position) {
    if (position >= text.size()) return text.size();
    ++position;
    while (position < text.size() && (static_cast<unsigned char>(text[position]) & 0xC0) == 0x80) {
        ++position;
    }
    return position;
}

D2D1_COLOR_F TrustColor(const Theme& theme, TrustLevel level) {
    switch (level) {
        case TrustLevel::L1System: return theme.badgeL1;
        case TrustLevel::L2User: return theme.badgeL2;
        case TrustLevel::L3Untrusted:
        default: return theme.badgeL3;
    }
}

const char* TrustLabel(TrustLevel level) {
    switch (level) {
        case TrustLevel::L1System: return "L1 官方/系统";
        case TrustLevel::L2User: return "L2 用户工具链";
        case TrustLevel::L3Untrusted:
        default: return "L3 手动/高风险";
    }
}

const char* ArchLabel(TargetArch arch) {
    switch (arch) {
        case TargetArch::X86: return "x86";
        case TargetArch::X64: return "x64";
        case TargetArch::Arm64: return "ARM64";
        default: return nullptr;
    }
}

}  // namespace

ToolchainDialog::~ToolchainDialog() { close(); }

bool ToolchainDialog::initialize(HINSTANCE instance) {
    instance_ = instance;
    WNDCLASSEXW windowClass{};
    windowClass.cbSize = sizeof(windowClass);
    windowClass.style = CS_HREDRAW | CS_VREDRAW;
    windowClass.lpfnWndProc = &ToolchainDialog::StaticWndProc;
    windowClass.hInstance = instance;
    windowClass.hCursor = ::LoadCursorW(nullptr, IDC_ARROW);
    // No background brush: the whole client area is Direct2D painted, so there
    // is neither a white flash nor a DEFAULT_GUI_FONT child control.
    windowClass.hbrBackground = nullptr;
    windowClass.lpszClassName = kWindowClass;
    if (::RegisterClassExW(&windowClass) == 0) {
        const DWORD error = ::GetLastError();
        if (error != ERROR_CLASS_ALREADY_EXISTS) return false;
    }
    return true;
}

void ToolchainDialog::setVisuals(FontManager* fonts, ThemeManager* theme, ImageAssets* icons) {
    injectedFonts_ = fonts;
    injectedTheme_ = theme;
    injectedIcons_ = icons;
    if (hwnd_ != nullptr) initializeVisuals();
}

bool ToolchainDialog::visible() const {
    return hwnd_ != nullptr && ::IsWindowVisible(hwnd_) != 0;
}

void ToolchainDialog::initializeVisuals() {
    if (hwnd_ == nullptr) return;
    // The dialog always owns a Direct2D context for its own HWND - a render
    // target cannot be shared across windows.
    if (!d2d_) d2d_ = std::make_shared<D2DContext>();
    if (!d2d_->valid()) {
        std::string error;
        d2d_->initialize(hwnd_, &error);
    }
    // T2.4 / UI-R6-02 / SR-14: this dialog ALWAYS owns its FontManager bound to
    // its own DPI. The host FontManager is shared by every MainWindow component
    // and must never be rescaled from a secondary-monitor dialog (that used to
    // corrupt the main window's text layout after a cross-screen drag).
    if (!ownedFonts_) ownedFonts_ = std::make_unique<FontManager>();
    if (fonts_ != ownedFonts_.get() || ownedFonts_->dpiScale() != scale_) {
        ownedFonts_->initialize(d2d_->dwriteFactory(), EditorSettings{}, scale_);
    }
    fonts_ = ownedFonts_.get();
    if (injectedTheme_ != nullptr) {
        theme_ = injectedTheme_;
    } else if (!theme_) {
        ownedTheme_ = std::make_unique<ThemeManager>();
        ownedTheme_->initialize({}, nullptr);
        ownedTheme_->setMode(ThemeMode::System);
        theme_ = ownedTheme_.get();
    }
    if (injectedIcons_ != nullptr) {
        icons_ = injectedIcons_;
    } else if (!icons_) {
        ownedIcons_ = std::make_unique<ImageAssets>();
        ownedIcons_->initialize(d2d_.get());
        icons_ = ownedIcons_.get();
    }
}

void ToolchainDialog::show(HWND parent, std::shared_ptr<const ToolchainSnapshot> snapshot,
                           const std::string& activeToolchainId) {
    snapshot_ = std::move(snapshot);
    activeId_ = activeToolchainId;
    parent_ = parent;
    if (hwnd_ != nullptr) {
        populateList();
        layoutControls();
        ::ShowWindow(hwnd_, SW_SHOWNORMAL);
        ::SetForegroundWindow(hwnd_);
        return;
    }
    const UINT dpi = parent != nullptr ? ::GetDpiForWindow(parent) : 96;
    dpi_ = dpi == 0 ? 96 : dpi;
    scale_ = static_cast<float>(dpi_) / 96.0f;
    const int width = static_cast<int>(std::lround(820.0f * scale_));
    const int height = static_cast<int>(std::lround(560.0f * scale_));
    RECT parentRect{};
    int left = 200;
    int top = 150;
    if (parent != nullptr && ::GetWindowRect(parent, &parentRect)) {
        left = parentRect.left + 60;
        top = parentRect.top + 60;
    }
    hwnd_ = ::CreateWindowExW(WS_EX_DLGMODALFRAME, kWindowClass, L"工具链管理器",
                              WS_OVERLAPPEDWINDOW & ~WS_MAXIMIZEBOX & ~WS_MINIMIZEBOX, left, top,
                              width, height, parent, nullptr, instance_, this);
    if (hwnd_ == nullptr) return;
    // Dark native caption for dark themes + rounded corners (public DWM APIs).
    if (theme_ != nullptr) {
        const BOOL dark = theme_->theme().dark ? TRUE : FALSE;
        ::DwmSetWindowAttribute(hwnd_, 20 /*DWMWA_USE_IMMERSIVE_DARK_MODE*/, &dark, sizeof(dark));
    }
    const int cornerPreference = 2;  // DWMWCP_ROUND
    ::DwmSetWindowAttribute(hwnd_, 33 /*DWMWA_WINDOW_CORNER_PREFERENCE*/, &cornerPreference,
                            sizeof(cornerPreference));
    ::ShowWindow(hwnd_, SW_SHOWNORMAL);
    ::SetForegroundWindow(hwnd_);
}

void ToolchainDialog::close() {
    if (hwnd_ != nullptr) {
        ::DestroyWindow(hwnd_);
        hwnd_ = nullptr;
    }
}

void ToolchainDialog::updateSnapshot(std::shared_ptr<const ToolchainSnapshot> snapshot) {
    snapshot_ = std::move(snapshot);
    populateList();
    if (hwnd_ != nullptr) ::InvalidateRect(hwnd_, nullptr, FALSE);
}

void ToolchainDialog::populateList() {
    if (hwnd_ == nullptr) return;
    // Keep the selection stable when the snapshot is refreshed.
    if (selectedId_.empty() && snapshot_ != nullptr) {
        selectedId_ = !activeId_.empty() ? activeId_ : std::string();
        if (selectedId_.empty() && !snapshot_->toolchains.empty()) {
            selectedId_ = snapshot_->toolchains.front().id;
        }
    }
    layoutControls();
}

void ToolchainDialog::setRefreshing(bool refreshing) {
    refreshing_ = refreshing;
    statusMessage_ = refreshing ? "正在后台扫描主机编译器，请稍候…" : "就绪";
    if (hwnd_ != nullptr) ::InvalidateRect(hwnd_, nullptr, FALSE);
}

std::string ToolchainDialog::customFlags() const { return customFlags_; }

void ToolchainDialog::setCustomFlags(const std::string& flags) {
    customFlags_ = flags;
    flagsCaret_ = customFlags_.size();
    if (hwnd_ != nullptr) ::InvalidateRect(hwnd_, nullptr, FALSE);
}

void ToolchainDialog::setFlagsText(std::string flags, bool notify) {
    customFlags_ = std::move(flags);
    flagsCaret_ = customFlags_.size();
    flagsSelectAll_ = false;
    if (notify) notifyFlagsChanged();
    if (hwnd_ != nullptr) ::InvalidateRect(hwnd_, nullptr, FALSE);
}

void ToolchainDialog::notifyFlagsChanged() {
    if (delegate_.onCustomFlagsChanged) delegate_.onCustomFlagsChanged(customFlags_);
}

CompilerFamily ToolchainDialog::activeFamily() const {
    if (snapshot_ == nullptr) return CompilerFamily::Msvc;
    const std::string id = !selectedId_.empty() ? selectedId_ : activeId_;
    if (!id.empty()) {
        for (const auto& info : snapshot_->toolchains) {
            if (info.id == id) return info.family;
        }
    }
    return CompilerFamily::Msvc;
}

const ToolchainInfo* ToolchainDialog::selectedInfo() const {
    if (snapshot_ == nullptr || selectedId_.empty()) return nullptr;
    for (const auto& info : snapshot_->toolchains) {
        if (info.id == selectedId_) return &info;
    }
    return nullptr;
}

void ToolchainDialog::applyPreset(bool debugPreset) {
    presetDebug_ = debugPreset;
    std::string flags;
    switch (activeFamily()) {
        case CompilerFamily::Gcc:
        case CompilerFamily::Clang: flags = debugPreset ? "-g -O0" : "-O2 -DNDEBUG"; break;
        case CompilerFamily::Msvc:
        case CompilerFamily::None:
        case CompilerFamily::Lua:
        default: flags = debugPreset ? "/Od /Zi /utf-8" : "/O2 /utf-8 /DNDEBUG"; break;
    }
    setFlagsText(flags, true);
    if (delegate_.onPresetApplied) delegate_.onPresetApplied(debugPreset, flags);
}

void ToolchainDialog::layoutControls() {
    if (hwnd_ == nullptr) return;
    RECT client{};
    ::GetClientRect(hwnd_, &client);
    const float width = static_cast<float>(client.right - client.left) / scale_;
    const float height = static_cast<float>(client.bottom - client.top) / scale_;

    headerRect_ = RectF::FromXYWH(kPadding, 10.0f, std::max(80.0f, width - kPadding * 2.0f),
                                  kHeaderHeight - 16.0f);
    actionRowRect_ = RectF::FromXYWH(kPadding, height - kPadding - kActionHeight,
                                     std::max(80.0f, width - kPadding * 2.0f), kActionHeight);
    flagsRowRect_ = RectF::FromXYWH(kPadding, actionRowRect_.top - 10.0f - kFlagsRowHeight,
                                    std::max(80.0f, width - kPadding * 2.0f), kFlagsRowHeight);
    const float listTop = headerRect_.bottom + 4.0f;
    const float listBottom = flagsRowRect_.top - 6.0f;
    listRect_ = RectF::FromXYWH(kPadding, listTop, std::max(80.0f, width - kPadding * 2.0f),
                                std::max(120.0f, listBottom - listTop));
    // Flush the action row to the bottom even when the window is very small.
    if (listRect_.bottom > flagsRowRect_.top - 4.0f) {
        listRect_.bottom = std::max(listRect_.top + 80.0f, flagsRowRect_.top - 4.0f);
    }
    listTrack_ = RectF::FromXYWH(listRect_.right - 8.0f, listRect_.top + 2.0f, 4.0f,
                                 std::max(10.0f, listRect_.height() - 4.0f));

    // Preset pills.
    presetPills_.clear();
    const float pillY = flagsRowRect_.top + (flagsRowRect_.height() - 30.0f) * 0.5f;
    const float debugWidth = 74.0f;
    const float releaseWidth = 84.0f;
    presetPills_.push_back(RectF::FromXYWH(flagsRowRect_.left, pillY, debugWidth, 30.0f));
    presetPills_.push_back(
        RectF::FromXYWH(flagsRowRect_.left + debugWidth + 6.0f, pillY, releaseWidth, 30.0f));
    const float inputLeft = presetPills_[1].right + 10.0f;
    inputRect_ = RectF::FromXYWH(inputLeft, pillY, std::max(60.0f, flagsRowRect_.right - inputLeft),
                                 30.0f);

    // Action buttons: left group (refresh/activate/browse) + right (close).
    buttons_.clear();
    const float buttonY = actionRowRect_.top + (actionRowRect_.height() - kButtonHeight) * 0.5f;
    const auto addButton = [&](int id, const char* label, float widthDip) {
        const float x = buttons_.empty() ? actionRowRect_.left
                                         : buttons_.back().rect.right + 8.0f;
        buttons_.push_back(ButtonRect{RectF::FromXYWH(x, buttonY, widthDip, kButtonHeight), id});
        (void)label;
    };
    addButton(kBtnRefresh, "刷新探测", 110.0f);
    addButton(kBtnActivate, "设为活动工具链", 150.0f);
    addButton(kBtnBrowse, "浏览添加自定义路径…", 190.0f);
    const float closeWidth = 96.0f;
    buttons_.push_back(ButtonRect{
        RectF::FromXYWH(actionRowRect_.right - closeWidth, buttonY, closeWidth, kButtonHeight),
        kBtnClose});

    // Card rects + content height.
    cards_.clear();
    if (snapshot_ != nullptr) {
        float y = listRect_.top - listScroll_;
        for (std::size_t i = 0; i < snapshot_->toolchains.size(); ++i) {
            cards_.push_back(
                CardRect{RectF::FromXYWH(listRect_.left + 2.0f, y, listRect_.width() - 14.0f,
                                         kCardHeight),
                         i});
            y += kCardHeight + kCardGap;
        }
        listContentHeight_ = static_cast<float>(snapshot_->toolchains.size()) *
                                 (kCardHeight + kCardGap) -
                             kCardGap;
    } else {
        listContentHeight_ = 0.0f;
    }
    listScroll_ = std::clamp(listScroll_, 0.0f,
                             std::max(0.0f, listContentHeight_ - listRect_.height()));
}

void ToolchainDialog::selectCard(int index, bool activate) {
    if (snapshot_ == nullptr || index < 0 ||
        index >= static_cast<int>(snapshot_->toolchains.size())) {
        return;
    }
    const ToolchainInfo& info = snapshot_->toolchains[static_cast<std::size_t>(index)];
    selectedId_ = info.id;
    statusMessage_ = activate ? "已切换活动工具链: " + info.name
                              : "已选择 " + info.name + "，点击“设为活动工具链”生效。";
    if (activate) {
        activeId_ = info.id;
        if (delegate_.onSelectToolchain) delegate_.onSelectToolchain(info.id);
    }
    layoutControls();
    ::InvalidateRect(hwnd_, nullptr, FALSE);
}

void ToolchainDialog::ensureSelectionVisible() {
    if (snapshot_ == nullptr || selectedId_.empty()) return;
    for (std::size_t i = 0; i < snapshot_->toolchains.size(); ++i) {
        if (snapshot_->toolchains[i].id != selectedId_) continue;
        const float top = static_cast<float>(i) * (kCardHeight + kCardGap);
        if (top < listScroll_) listScroll_ = top;
        if (top + kCardHeight > listScroll_ + listRect_.height()) {
            listScroll_ = top + kCardHeight - listRect_.height();
        }
        layoutControls();
        return;
    }
}

void ToolchainDialog::browseManualToolchain() {
    if (hwnd_ == nullptr) return;
    wchar_t fileBuffer[MAX_PATH * 2]{};
    OPENFILENAMEW dialog{};
    dialog.lStructSize = sizeof(dialog);
    dialog.hwndOwner = hwnd_;
    dialog.lpstrFilter = L"可执行文件 (*.exe)\0*.exe\0所有文件\0*.*\0";
    dialog.lpstrFile = fileBuffer;
    dialog.nMaxFile = static_cast<DWORD>(std::size(fileBuffer));
    dialog.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
    dialog.lpstrTitle = L"选择自定义编译器可执行文件（将按 L3 高风险路径处理）";
    if (::GetOpenFileNameW(&dialog) == FALSE) return;
    confirmL3Add(std::filesystem::path(std::wstring(fileBuffer)));
}

void ToolchainDialog::confirmL3Add(const std::filesystem::path& executable) {
    ModalCardSpec spec;
    spec.title = "高风险操作确认";
    spec.width = 600.0f;
    spec.footerHint = "Tab 切换焦点    默认焦点在“取消”    Esc 取消";
    const std::string pathUtf8 = npide::path::PathToUtf8(executable);
    spec.lines = {
        {"该路径不在系统或官方安装目录中，属于 L3 高风险来源。", ModalLineStyle::Error},
        {"可执行文件: " + pathUtf8, ModalLineStyle::Mono},
        {"恶意编译器可在编译时执行任意代码。仅在完全确认该文件安全时才继续。",
         ModalLineStyle::Normal},
        {"添加后仍需你在本对话框中手动“设为活动工具链”才会用于构建。", ModalLineStyle::Muted},
    };
    // Safe default focus: 取消 (never the destructive confirm button).
    spec.buttons = {{1, "继续添加", false, false, false}, {0, "取消", false, true, true}};
    if (ModalCard::show(hwnd_, spec) != 1) {
        statusMessage_ = "已取消添加手动工具链。";
        ::InvalidateRect(hwnd_, nullptr, FALSE);
        return;
    }
    if (delegate_.onManualAddRequested) delegate_.onManualAddRequested(executable);
    statusMessage_ = "已添加手动工具链（L3），请确认后使用。";
    ::InvalidateRect(hwnd_, nullptr, FALSE);
}

void ToolchainDialog::drawToolchainCard(D2DContext& context, const RectF& rect,
                                        const ToolchainInfo& info, bool selected, bool active,
                                        bool hovered) {
    const Theme& theme = theme_->theme();
    context.fillRoundedRect(rect, 7.0f,
                            selected ? theme.panelSelectionBackground
                                     : (hovered ? theme.panelHoverBackground : theme.surfaceRaised));
    if (selected) {
        context.strokeRoundedRect(rect, 7.0f, WithAlpha(theme.accent, 0.65f), 1.0f);
    } else {
        context.strokeRoundedRect(rect, 7.0f, theme.strokeInnerBorder, 1.0f);
    }
    if (active) {
        context.fillRoundedRect(RectF::FromXYWH(rect.left + 1.0f, rect.top + 6.0f, 3.0f,
                                                rect.height() - 12.0f),
                                1.5f, theme.accent);
    }
    const float left = rect.left + 14.0f;
    const D2D1_COLOR_F nameColor = theme.panelForeground;
    // Line 1: name + version + active pill.
    const std::string name = info.name;
    const float nameWidth = std::min(fonts_->measureWidth(name, fonts_->uiBold()),
                                     std::max(60.0f, rect.width() * 0.5f));
    context.drawTextEllipsis(name, fonts_->uiBold(),
                             RectF::FromXYWH(left, rect.top + 8.0f, nameWidth + 4.0f, 20.0f),
                             nameColor, DWRITE_TEXT_ALIGNMENT_LEADING,
                             DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    float cursor = left + nameWidth + 10.0f;
    if (!info.version.empty()) {
        const float versionWidth = fonts_->measureWidth(info.version, fonts_->uiSmall()) + 4.0f;
        context.drawTextEllipsis(info.version, fonts_->uiSmall(),
                                 RectF::FromXYWH(cursor, rect.top + 8.0f, versionWidth, 20.0f),
                                 theme.panelMutedForeground, DWRITE_TEXT_ALIGNMENT_LEADING,
                                 DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        cursor += versionWidth + 4.0f;
    }
    if (active) {
        const RectF pill = RectF::FromXYWH(cursor + 4.0f, rect.top + 9.0f, 40.0f, 18.0f);
        context.fillRoundedRect(pill, 9.0f, WithAlpha(theme.accent, 0.16f));
        context.drawText("活动", fonts_->uiSmall(), pill, theme.accent,
                         DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false,
                         true);
    }
    // Line 2: trust badge + arch + source + cache-ready marker.
    float x = left;
    const float y = rect.top + 36.0f;
    const D2D1_COLOR_F trust = TrustColor(theme, info.trust);
    const std::string trustText = TrustLabel(info.trust);
    const float trustWidth = fonts_->measureWidth(trustText, fonts_->uiSmall()) + 16.0f;
    const RectF trustPill = RectF::FromXYWH(x, y, trustWidth, 18.0f);
    context.fillRoundedRect(trustPill, 9.0f, WithAlpha(trust, 0.16f));
    context.fillCircle({trustPill.left + 8.0f, trustPill.center().y}, 2.5f, trust);
    context.drawText(trustText, fonts_->uiSmall(),
                     RectF::FromXYWH(trustPill.left + 12.0f, trustPill.top,
                                     trustPill.width() - 14.0f, trustPill.height()),
                     trust, DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER,
                     false, true);
    x = trustPill.right + 8.0f;
    if (const char* arch = ArchLabel(info.arch)) {
        const float archWidth = fonts_->measureWidth(arch, fonts_->uiSmall()) + 14.0f;
        const RectF archPill = RectF::FromXYWH(x, y, archWidth, 18.0f);
        context.fillRoundedRect(archPill, 4.0f, WithAlpha(theme.panelForeground, 0.08f));
        context.drawText(arch, fonts_->uiSmall(), archPill, theme.panelForeground,
                         DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false,
                         true);
        x = archPill.right + 8.0f;
    }
    if (!info.installSource.empty()) {
        const std::string source = "来源 " + info.installSource;
        const float sourceWidth = std::min(
            fonts_->measureWidth(source, fonts_->uiSmall()) + 4.0f, rect.right - x - 110.0f);
        if (sourceWidth > 24.0f) {
            context.drawTextEllipsis(source, fonts_->uiSmall(),
                                     RectF::FromXYWH(x, y, sourceWidth, 18.0f),
                                     theme.panelMutedForeground, DWRITE_TEXT_ALIGNMENT_LEADING,
                                     DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            x += sourceWidth + 8.0f;
        }
    }
    if (info.environmentCached) {
        const std::string cacheText = "环境缓存就绪";
        const float cacheWidth = fonts_->measureWidth(cacheText, fonts_->uiSmall()) + 18.0f;
        const RectF cachePill = RectF::FromXYWH(rect.right - cacheWidth - 12.0f, y, cacheWidth,
                                                18.0f);
        context.fillRoundedRect(cachePill, 9.0f, WithAlpha(theme.badgeL1, 0.14f));
        context.fillCircle({cachePill.left + 8.0f, cachePill.center().y}, 2.5f, theme.badgeL1);
        context.drawText(cacheText, fonts_->uiSmall(),
                         RectF::FromXYWH(cachePill.left + 12.0f, cachePill.top,
                                         cachePill.width() - 14.0f, cachePill.height()),
                         theme.badgeL1, DWRITE_TEXT_ALIGNMENT_LEADING,
                         DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true);
    }
}

void ToolchainDialog::paint() {
    if (!d2d_ || !d2d_->valid() || fonts_ == nullptr || theme_ == nullptr) return;
    const Theme& theme = theme_->theme();
    D2DContext& ctx = *d2d_;
    if (!ctx.beginDraw()) return;
    RECT client{};
    ::GetClientRect(hwnd_, &client);
    const float width = static_cast<float>(client.right - client.left) / scale_;
    const float height = static_cast<float>(client.bottom - client.top) / scale_;
    ctx.clear(theme.windowBackground);
    ctx.fillRect(RectF::FromXYWH(0.0f, 0.0f, width, height), theme.surfaceBase);

    // ---- header -----------------------------------------------------------
    ctx.drawText("工具链管理器", fonts_->uiBold(),
                 RectF::FromXYWH(headerRect_.left, headerRect_.top, 240.0f, 24.0f),
                 theme.panelForeground, DWRITE_TEXT_ALIGNMENT_LEADING,
                 DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true);
    ctx.drawText("已探测的主机工具链（L1/L2 自动嗅探，L3 需手动确认）", fonts_->uiSmall(),
                 RectF::FromXYWH(headerRect_.left, headerRect_.top + 22.0f, 520.0f, 18.0f),
                 theme.panelMutedForeground, DWRITE_TEXT_ALIGNMENT_LEADING,
                 DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true);
    // Probe status badge at the right of the header.
    const char* statusText = refreshing_ ? "正在扫描…" : "探测就绪";
    const float statusWidth = fonts_->measureWidth(statusText, fonts_->uiSmall()) + 20.0f;
    const RectF statusPill = RectF::FromXYWH(headerRect_.right - statusWidth - 100.0f,
                                             headerRect_.top + 8.0f, statusWidth, 22.0f);
    const D2D1_COLOR_F statusColor = refreshing_ ? theme.accent : theme.badgeL1;
    ctx.fillRoundedRect(statusPill, 11.0f, WithAlpha(statusColor, 0.14f));
    ctx.fillCircle({statusPill.left + 9.0f, statusPill.center().y}, 3.0f, statusColor);
    ctx.drawText(statusText, fonts_->uiSmall(),
                 RectF::FromXYWH(statusPill.left + 14.0f, statusPill.top,
                                 statusPill.width() - 16.0f, statusPill.height()),
                 statusColor, DWRITE_TEXT_ALIGNMENT_LEADING,
                 DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true);
    // Header refresh button.
    const RectF headerRefresh = RectF::FromXYWH(headerRect_.right - 92.0f,
                                                headerRect_.top + 8.0f, 92.0f, 24.0f);
    if (hoverButton_ == kBtnRefresh) {
        ctx.fillRoundedRect(headerRefresh, 5.0f, theme.panelHoverBackground);
    }
    ctx.drawText("刷新探测", fonts_->uiSmall(), headerRefresh,
                 refreshing_ ? theme.panelMutedForeground : theme.accent,
                 DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true);

    // ---- region 1: toolchain cards ---------------------------------------
    ctx.pushClip(listRect_);
    if (snapshot_ == nullptr || snapshot_->toolchains.empty()) {
        ctx.drawText(refreshing_ ? "正在扫描主机工具链…" : "（未检测到工具链，请点击“刷新探测”）",
                     fonts_->uiSmall(), listRect_, theme.panelMutedForeground,
                     DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false,
                     true);
    } else {
        for (const auto& card : cards_) {
            if (card.rect.bottom < listRect_.top || card.rect.top > listRect_.bottom) continue;
            if (card.index >= snapshot_->toolchains.size()) continue;
            const ToolchainInfo& info = snapshot_->toolchains[card.index];
            drawToolchainCard(ctx, card.rect, info, info.id == selectedId_, info.id == activeId_,
                              hoverCard_ == static_cast<int>(card.index));
        }
    }
    ctx.popClip();
    // Scrollbar.
    if (listContentHeight_ > listRect_.height() + 1.0f) {
        ctx.fillRoundedRect(listTrack_, 2.0f, WithAlpha(theme.scrollbarTrack, 0.7f));
        const float thumbHeight =
            std::max(18.0f, listTrack_.height() * listRect_.height() / listContentHeight_);
        const float maxScroll = std::max(1.0f, listContentHeight_ - listRect_.height());
        const float thumbTop =
            listTrack_.top + (listTrack_.height() - thumbHeight) *
                                 std::clamp(listScroll_ / maxScroll, 0.0f, 1.0f);
        ctx.fillRoundedRect(
            RectF::FromXYWH(listTrack_.left, thumbTop, listTrack_.width(), thumbHeight), 2.0f,
            theme.scrollbarThumb);
    }

    // ---- region 2: preset pills + custom flags input ---------------------
    for (int i = 0; i < 2; ++i) {
        const bool debug = i == 0;
        const bool active = presetDebug_ == debug;
        const char* label = debug ? "Debug" : "Release";
        const RectF pill = presetPills_[static_cast<std::size_t>(i)];
        ctx.fillRoundedRect(pill, pill.height() * 0.5f,
                            active ? theme.accent
                                   : (hoverButton_ == 10 + i ? theme.panelHoverBackground
                                                             : theme.controlBackground));
        if (!active) ctx.strokeRoundedRect(pill, pill.height() * 0.5f, theme.controlBorder, 1.0f);
        ctx.drawText(label, fonts_->uiSmall(), pill,
                     active ? theme.accentForeground : theme.panelForeground,
                     DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true);
    }
    if (flagsFocused_) {
        ctx.strokeRoundedRect(inputRect_.inset(-2.0f), 7.0f, WithAlpha(theme.focusRing, 0.4f),
                              2.0f);
    }
    ctx.fillRoundedRect(inputRect_, 5.0f, theme.controlBackground);
    ctx.strokeRoundedRect(inputRect_, 5.0f, flagsFocused_ ? theme.focusRing : theme.controlBorder,
                          1.0f);
    const float inputTextLeft = inputRect_.left + 10.0f;
    const float inputTextWidth = inputRect_.width() - 20.0f;
    if (customFlags_.empty()) {
        ctx.drawText("自定义编译参数（空格分隔，仅作用于单文件编译）", fonts_->uiSmall(),
                     RectF::FromXYWH(inputTextLeft, inputRect_.top, inputTextWidth,
                                     inputRect_.height()),
                     theme.panelMutedForeground, DWRITE_TEXT_ALIGNMENT_LEADING,
                     DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true);
    }
    if (flagsSelectAll_ && !customFlags_.empty()) {
        ctx.fillRect(RectF::FromXYWH(inputTextLeft, inputRect_.top + 5.0f,
                                     fonts_->measureWidth(customFlags_, fonts_->uiSmall()),
                                     inputRect_.height() - 10.0f),
                     WithAlpha(theme.accent, 0.22f));
    }
    ctx.drawText(customFlags_, fonts_->uiSmall(),
                 RectF::FromXYWH(inputTextLeft, inputRect_.top, inputTextWidth,
                                 inputRect_.height()),
                 theme.panelForeground, DWRITE_TEXT_ALIGNMENT_LEADING,
                 DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true);
    const std::wstring prefix = Utf8ToWide(
        std::string_view(customFlags_).substr(0, std::min(flagsCaret_, customFlags_.size())));
    const float caretX = inputTextLeft + fonts_->measureWidth(prefix, fonts_->uiSmall());
    if (!composition_.empty()) {
        ctx.drawText(composition_, fonts_->uiSmall(),
                     RectF::FromXYWH(caretX, inputRect_.top, std::max(10.0f, inputTextWidth),
                                     inputRect_.height()),
                     theme.panelForeground, DWRITE_TEXT_ALIGNMENT_LEADING,
                     DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, false);
        ctx.drawLine({caretX, inputRect_.bottom - 6.0f},
                     {caretX + fonts_->measureWidth(composition_, fonts_->uiSmall()),
                      inputRect_.bottom - 6.0f},
                     theme.code.imeUnderline, 1.0f);
    }
    if (flagsFocused_ && !flagsSelectAll_) {
        ctx.drawLine({caretX, inputRect_.top + 6.0f}, {caretX, inputRect_.bottom - 6.0f},
                     theme.code.caret, 1.3f);
    }

    // ---- region 3: action row --------------------------------------------
    // Status message squeezed between the browse button and 关闭.
    if (!statusMessage_.empty()) {
        const float left = buttons_.size() >= 4 ? buttons_[2].rect.right + 14.0f
                                                : actionRowRect_.left;
        const float right = buttons_.size() >= 4 ? buttons_[3].rect.left - 14.0f
                                                 : actionRowRect_.right;
        if (right - left > 60.0f) {
            ctx.drawTextEllipsis(statusMessage_, fonts_->uiSmall(),
                                 RectF::FromXYWH(left, actionRowRect_.top,
                                                 right - left, actionRowRect_.height()),
                                 theme.panelMutedForeground, DWRITE_TEXT_ALIGNMENT_LEADING,
                                 DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        }
    }
    for (const auto& button : buttons_) {
        const bool primary = button.id == kBtnActivate;
        const bool danger = button.id == kBtnBrowse;
        const bool hovered = hoverButton_ == button.id;
        if (button.id == kBtnRefresh) {
            ctx.fillRoundedRect(button.rect, 5.0f,
                                hovered ? theme.controlHoverBackground : theme.controlBackground);
            ctx.strokeRoundedRect(button.rect, 5.0f, theme.controlBorder, 1.0f);
            ctx.drawText("刷新探测", fonts_->uiSmall(), button.rect,
                         refreshing_ ? theme.panelMutedForeground : theme.accent,
                         DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false,
                         true);
        } else if (primary) {
            ctx.fillRoundedRect(button.rect, 5.0f, hovered ? theme.accentHover : theme.accent);
            ctx.drawText("设为活动工具链", fonts_->uiSmall(), button.rect, theme.accentForeground,
                         DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false,
                         true);
        } else if (danger) {
            ctx.fillRoundedRect(button.rect, 5.0f, WithAlpha(theme.badgeL3, 0.14f));
            ctx.strokeRoundedRect(button.rect, 5.0f, WithAlpha(theme.badgeL3, 0.6f), 1.0f);
            ctx.drawText("浏览添加自定义路径…", fonts_->uiSmall(), button.rect, theme.badgeL3,
                         DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false,
                         true);
        } else {
            ctx.fillRoundedRect(button.rect, 5.0f,
                                hovered ? theme.controlHoverBackground : theme.controlBackground);
            ctx.strokeRoundedRect(button.rect, 5.0f, theme.controlBorder, 1.0f);
            ctx.drawText("关闭", fonts_->uiSmall(), button.rect, theme.panelForeground,
                         DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false,
                         true);
        }
    }

    if (!ctx.endDraw()) ::InvalidateRect(hwnd_, nullptr, FALSE);
}

void ToolchainDialog::handleClick(PointF point) {
    // Preset pills.
    for (int i = 0; i < 2; ++i) {
        if (presetPills_[static_cast<std::size_t>(i)].contains(point)) {
            applyPreset(i == 0);
            return;
        }
    }
    if (inputRect_.contains(point)) {
        flagsFocused_ = true;
        flagsSelectAll_ = false;
        // Place the caret nearest the click.
        const float textLeft = inputRect_.left + 10.0f;
        std::size_t offset = 0;
        std::size_t best = 0;
        float bestDistance = 1.0e9f;
        while (true) {
            const std::wstring prefix = Utf8ToWide(customFlags_.substr(0, offset));
            const float distance =
                std::fabs(textLeft + fonts_->measureWidth(prefix, fonts_->uiSmall()) - point.x);
            if (distance < bestDistance) {
                bestDistance = distance;
                best = offset;
            }
            if (offset >= customFlags_.size()) break;
            offset = NextUtf8(customFlags_, offset);
        }
        flagsCaret_ = best;
        ::InvalidateRect(hwnd_, nullptr, FALSE);
        return;
    }
    flagsFocused_ = false;
    // Header refresh shortcut.
    const RectF headerRefresh = RectF::FromXYWH(headerRect_.right - 92.0f,
                                                headerRect_.top + 8.0f, 92.0f, 24.0f);
    if (headerRefresh.contains(point)) {
        if (delegate_.onRefreshRequested) delegate_.onRefreshRequested();
        return;
    }
    for (const auto& button : buttons_) {
        if (!button.rect.contains(point)) continue;
        switch (button.id) {
            case kBtnRefresh:
                if (delegate_.onRefreshRequested) delegate_.onRefreshRequested();
                break;
            case kBtnActivate: {
                const ToolchainInfo* info = selectedInfo();
                if (info != nullptr) {
                    activeId_ = info->id;
                    if (delegate_.onSelectToolchain) delegate_.onSelectToolchain(info->id);
                    statusMessage_ = "已切换活动工具链: " + info->name;
                } else {
                    statusMessage_ = "请先选择一个工具链。";
                }
                break;
            }
            case kBtnBrowse:
                browseManualToolchain();
                break;
            case kBtnClose:
                close();
                if (delegate_.onClosed) delegate_.onClosed();
                break;
            default:
                break;
        }
        layoutControls();
        ::InvalidateRect(hwnd_, nullptr, FALSE);
        return;
    }
    // Cards: select (and double-activate on Enter only; single click selects).
    for (const auto& card : cards_) {
        if (!card.rect.contains(point)) continue;
        selectCard(static_cast<int>(card.index), false);
        return;
    }
    // Scrollbar drag.
    if (listContentHeight_ > listRect_.height() + 1.0f && point.x >= listTrack_.left - 4.0f) {
        draggingList_ = true;
        dragOriginY_ = point.y;
        dragStartScroll_ = listScroll_;
        ::SetCapture(hwnd_);
    }
}

LRESULT CALLBACK ToolchainDialog::StaticWndProc(HWND hwnd, UINT message, WPARAM wParam,
                                                LPARAM lParam) {
    if (message == WM_NCCREATE) {
        const auto* create = reinterpret_cast<const CREATESTRUCTW*>(lParam);
        auto* self = static_cast<ToolchainDialog*>(create->lpCreateParams);
        if (self != nullptr) {
            self->hwnd_ = hwnd;
            ::SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
            return TRUE;
        }
    }
    auto* self = reinterpret_cast<ToolchainDialog*>(::GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (self != nullptr) return self->handleMessage(hwnd, message, wParam, lParam);
    return ::DefWindowProcW(hwnd, message, wParam, lParam);
}

LRESULT ToolchainDialog::handleMessage(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
    switch (message) {
        case WM_CREATE: {
            dpi_ = ::GetDpiForWindow(hwnd);
            if (dpi_ == 0) dpi_ = 96;
            scale_ = static_cast<float>(dpi_) / 96.0f;
            initializeVisuals();
            populateList();
            layoutControls();
            return 0;
        }
        case WM_SIZE:
            if (d2d_ && d2d_->valid()) {
                d2d_->onSize(static_cast<UINT>(LOWORD(lParam)), static_cast<UINT>(HIWORD(lParam)));
            }
            layoutControls();
            ::InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        case WM_DPICHANGED: {
            // VULN-R5-01: resolve DPI + real client pixels through the shared
            // helper (never scale-as-DPI, never RECT* pointer bits as size).
            const DpiChangedArgs dpiArgs = ResolveDpiChanged(hwnd, wParam, lParam);
            dpi_ = static_cast<UINT>(dpiArgs.dpi + 0.5f);
            scale_ = dpiArgs.dpi / 96.0f;
            // Only this dialog's own FontManager follows its monitor DPI; the
            // host-shared FontManager is never touched (T2.4 / SR-14).
            if (ownedFonts_) ownedFonts_->setDpiScale(scale_);
            if (d2d_ && d2d_->valid()) {
                d2d_->onDpiChanged(dpiArgs.dpi, dpiArgs.width, dpiArgs.height);
            }
            layoutControls();
            ::InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        case WM_ERASEBKGND:
            return 1;
        case WM_PAINT: {
            PAINTSTRUCT paintStruct{};
            ::BeginPaint(hwnd, &paintStruct);
            paint();
            ::EndPaint(hwnd, &paintStruct);
            return 0;
        }
        case WM_SETCURSOR: {
            POINT cursor{};
            ::GetCursorPos(&cursor);
            ::ScreenToClient(hwnd, &cursor);
            const PointF point{static_cast<float>(cursor.x) / scale_,
                               static_cast<float>(cursor.y) / scale_};
            const bool text = inputRect_.contains(point);
            ::SetCursor(::LoadCursorW(nullptr, text ? IDC_IBEAM : IDC_ARROW));
            return TRUE;
        }
        case WM_MOUSEMOVE: {
            const PointF point{static_cast<float>(GET_X_LPARAM(lParam)) / scale_,
                               static_cast<float>(GET_Y_LPARAM(lParam)) / scale_};
            if (draggingList_) {
                const float maxScroll = std::max(1.0f, listContentHeight_ - listRect_.height());
                const float trackHeight = std::max(1.0f, listTrack_.height() - 18.0f);
                listScroll_ = std::clamp(
                    dragStartScroll_ + (point.y - dragOriginY_) * maxScroll / trackHeight, 0.0f,
                    maxScroll);
                layoutControls();
                ::InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }
            int hoverButton = -1;
            for (const auto& button : buttons_) {
                if (button.rect.contains(point)) hoverButton = button.id;
            }
            for (int i = 0; i < 2; ++i) {
                if (presetPills_[static_cast<std::size_t>(i)].contains(point)) hoverButton = 10 + i;
            }
            if (hoverButton == -1) {
                const RectF headerRefresh = RectF::FromXYWH(headerRect_.right - 92.0f,
                                                            headerRect_.top + 8.0f, 92.0f, 24.0f);
                if (headerRefresh.contains(point)) hoverButton = kBtnRefresh;
            }
            int hoverCard = -1;
            for (const auto& card : cards_) {
                if (card.rect.contains(point)) {
                    hoverCard = static_cast<int>(card.index);
                    break;
                }
            }
            const bool hoverInput = inputRect_.contains(point);
            if (hoverButton != hoverButton_ || hoverCard != hoverCard_ || hoverInput != hoverInput_) {
                hoverButton_ = hoverButton;
                hoverCard_ = hoverCard;
                hoverInput_ = hoverInput;
                ::InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        }
        case WM_LBUTTONUP:
            if (draggingList_) {
                draggingList_ = false;
                ::ReleaseCapture();
            }
            return 0;
        case WM_LBUTTONDOWN: {
            ::SetFocus(hwnd);
            handleClick(PointF{static_cast<float>(GET_X_LPARAM(lParam)) / scale_,
                               static_cast<float>(GET_Y_LPARAM(lParam)) / scale_});
            return 0;
        }
        case WM_MOUSEWHEEL: {
            const int delta = GET_WHEEL_DELTA_WPARAM(wParam);
            listScroll_ -= static_cast<float>(delta) / WHEEL_DELTA * 48.0f;
            layoutControls();
            ::InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        case WM_KEYDOWN: {
            const int key = static_cast<int>(wParam);
            const bool ctrl = (::GetKeyState(VK_CONTROL) & 0x8000) != 0;
            if (key == VK_ESCAPE) {
                close();
                if (delegate_.onClosed) delegate_.onClosed();
                return 0;
            }
            if (flagsFocused_) {
                switch (key) {
                    case VK_BACK:
                        if (flagsSelectAll_) {
                            customFlags_.clear();
                            flagsCaret_ = 0;
                            flagsSelectAll_ = false;
                        } else if (flagsCaret_ > 0) {
                            const std::size_t previous = PrevUtf8(customFlags_, flagsCaret_);
                            customFlags_.erase(previous, flagsCaret_ - previous);
                            flagsCaret_ = previous;
                        }
                        notifyFlagsChanged();
                        ::InvalidateRect(hwnd, nullptr, FALSE);
                        return 0;
                    case VK_DELETE:
                        if (flagsCaret_ < customFlags_.size()) {
                            const std::size_t next = NextUtf8(customFlags_, flagsCaret_);
                            customFlags_.erase(flagsCaret_, next - flagsCaret_);
                            notifyFlagsChanged();
                        }
                        ::InvalidateRect(hwnd, nullptr, FALSE);
                        return 0;
                    case VK_LEFT:
                        flagsSelectAll_ = false;
                        flagsCaret_ = PrevUtf8(customFlags_, flagsCaret_);
                        ::InvalidateRect(hwnd, nullptr, FALSE);
                        return 0;
                    case VK_RIGHT:
                        flagsSelectAll_ = false;
                        flagsCaret_ = NextUtf8(customFlags_, flagsCaret_);
                        ::InvalidateRect(hwnd, nullptr, FALSE);
                        return 0;
                    case VK_HOME:
                        flagsSelectAll_ = false;
                        flagsCaret_ = 0;
                        ::InvalidateRect(hwnd, nullptr, FALSE);
                        return 0;
                    case VK_END:
                        flagsSelectAll_ = false;
                        flagsCaret_ = customFlags_.size();
                        ::InvalidateRect(hwnd, nullptr, FALSE);
                        return 0;
                    case 'A':
                        if (ctrl) {
                            flagsSelectAll_ = true;
                            ::InvalidateRect(hwnd, nullptr, FALSE);
                            return 0;
                        }
                        break;
                    default: break;
                }
                if (key == VK_TAB || key == VK_RETURN) {
                    flagsFocused_ = false;
                    ::InvalidateRect(hwnd, nullptr, FALSE);
                    return 0;
                }
                return 0;
            }
            // Card list keyboard navigation.
            if (snapshot_ != nullptr && !snapshot_->toolchains.empty()) {
                int index = -1;
                for (std::size_t i = 0; i < snapshot_->toolchains.size(); ++i) {
                    if (snapshot_->toolchains[i].id == selectedId_) {
                        index = static_cast<int>(i);
                        break;
                    }
                }
                if (key == VK_UP) {
                    selectCard(std::max(0, index - 1), false);
                    ensureSelectionVisible();
                    return 0;
                }
                if (key == VK_DOWN) {
                    const int last = static_cast<int>(snapshot_->toolchains.size()) - 1;
                    selectCard(std::min(last, index + 1), false);
                    ensureSelectionVisible();
                    return 0;
                }
                if (key == VK_RETURN && index >= 0) {
                    selectCard(index, true);
                    return 0;
                }
            }
            if (key == VK_TAB) {
                flagsFocused_ = true;
                ::InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }
            return 0;
        }
        case WM_CHAR: {
            const wchar_t character = static_cast<wchar_t>(wParam);
            if (!flagsFocused_ || character < 0x20 || character == 0x7F) return 0;
            if (flagsSelectAll_) {
                customFlags_.clear();
                flagsCaret_ = 0;
                flagsSelectAll_ = false;
            }
            std::string utf8;
            AppendUtf8(utf8, static_cast<char32_t>(character));
            flagsCaret_ = std::min(flagsCaret_, customFlags_.size());
            customFlags_.insert(flagsCaret_, utf8);
            flagsCaret_ += utf8.size();
            notifyFlagsChanged();
            ::InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        case WM_IME_STARTCOMPOSITION: {
            composition_.clear();
            HIMC context = ::ImmGetContext(hwnd);
            if (context != nullptr) {
                COMPOSITIONFORM form{};
                form.dwStyle = CFS_POINT;
                const std::wstring prefix = Utf8ToWide(customFlags_.substr(
                    0, std::min(flagsCaret_, customFlags_.size())));
                form.ptCurrentPos.x = static_cast<LONG>(
                    (inputRect_.left + 10.0f +
                     fonts_->measureWidth(prefix, fonts_->uiSmall())) * scale_);
                form.ptCurrentPos.y = static_cast<LONG>((inputRect_.bottom - 6.0f) * scale_);
                ::ImmSetCompositionWindow(context, &form);
                ::ImmReleaseContext(hwnd, context);
            }
            return 0;
        }
        case WM_IME_COMPOSITION: {
            HIMC context = ::ImmGetContext(hwnd);
            if (context != nullptr) {
                if ((lParam & GCS_RESULTSTR) != 0) {
                    const LONG bytes = ::ImmGetCompositionStringW(context, GCS_RESULTSTR, nullptr, 0);
                    if (bytes > 0) {
                        std::wstring wide(static_cast<std::size_t>(bytes) / sizeof(wchar_t), L'\0');
                        ::ImmGetCompositionStringW(context, GCS_RESULTSTR, wide.data(),
                                                   static_cast<DWORD>(bytes));
                        if (flagsSelectAll_) {
                            customFlags_.clear();
                            flagsCaret_ = 0;
                            flagsSelectAll_ = false;
                        }
                        const std::string utf8 = Utf16ToUtf8(wide);
                        flagsCaret_ = std::min(flagsCaret_, customFlags_.size());
                        customFlags_.insert(flagsCaret_, utf8);
                        flagsCaret_ += utf8.size();
                        notifyFlagsChanged();
                    }
                    composition_.clear();
                }
                if ((lParam & GCS_COMPSTR) != 0) {
                    const LONG bytes = ::ImmGetCompositionStringW(context, GCS_COMPSTR, nullptr, 0);
                    if (bytes > 0) {
                        std::wstring wide(static_cast<std::size_t>(bytes) / sizeof(wchar_t), L'\0');
                        ::ImmGetCompositionStringW(context, GCS_COMPSTR, wide.data(),
                                                   static_cast<DWORD>(bytes));
                        composition_ = wide;
                    } else {
                        composition_.clear();
                    }
                }
                ::ImmReleaseContext(hwnd, context);
            }
            ::InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        case WM_IME_ENDCOMPOSITION:
            composition_.clear();
            return 0;
        case WM_CLOSE:
            close();
            if (delegate_.onClosed) delegate_.onClosed();
            return 0;
        case WM_DESTROY:
            hwnd_ = nullptr;
            d2d_.reset();
            fonts_ = nullptr;
            icons_ = nullptr;
            theme_ = nullptr;
            ownedFonts_.reset();
            ownedIcons_.reset();
            ownedTheme_.reset();
            return 0;
        default:
            break;
    }
    return ::DefWindowProcW(hwnd, message, wParam, lParam);
}

}  // namespace npide::ui
