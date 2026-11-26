// SPDX-License-Identifier: MIT
// Toolchain manager dialog: Direct2D self-drawn themed window (v1.1.0 GUI-DLG-01).
#include "ui/ToolchainDialog.hpp"

#include <commdlg.h>
#include <dwmapi.h>
#include <imm.h>
#include <windowsx.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string_view>

#include "core/Encoding.hpp"
#include "core/PathUtil.hpp"
#include "core/Settings.hpp"
#include "core/StringUtil.hpp"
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
// v1.4.0 (BR-74 / T3.2): build-preset manager controls.
constexpr int kBtnPresetNew = 20;
constexpr int kBtnPresetClone = 21;
constexpr int kBtnPresetRename = 22;
constexpr int kBtnPresetDelete = 23;

constexpr float kPadding = 14.0f;
constexpr float kHeaderHeight = 52.0f;
constexpr float kCardHeight = 64.0f;
constexpr float kCardGap = 6.0f;
constexpr float kPresetBarHeight = 34.0f;
constexpr float kFormRowHeight = 24.0f;
constexpr float kFormLabelWidth = 96.0f;
constexpr float kActionHeight = 36.0f;
constexpr float kButtonHeight = 32.0f;
// v1.4.1 (PRESET-R10-01/02): popup row/visible-row count and form scrolling.
constexpr float kPresetMenuRowHeight = 24.0f;
constexpr std::size_t kPresetMenuVisibleRows = 8;
constexpr float kPresetMenuPadding = 3.0f;
constexpr float kFormScrollStep = 36.0f;
// v1.4.2 (TOOLCHAIN-R11-01 / BR-96): per-field dropdown geometry. Same row
// metrics as the preset dropdown; >8 options scroll instead of being dropped.
constexpr float kFieldMenuRowHeight = 22.0f;
constexpr std::size_t kFieldMenuVisibleRows = 8;
constexpr float kFieldMenuPadding = 3.0f;
constexpr float kFieldMenuMinWidth = 120.0f;

std::wstring Wide(std::string_view text) { return Utf8ToWide(text); }

// v1.4.2 (UI-R11-01 / T3.1): UTF-16 surrogate helpers. WM_CHAR delivers the two
// halves of a supplementary-plane character (emoji, CJK extension B) as two
// separate messages, so the high half must be buffered until the low half
// arrives - exactly like AgentPanel's AgentTextField::AppendUtf16Unit().
bool IsHighSurrogate(wchar_t unit) { return unit >= 0xD800 && unit <= 0xDBFF; }
bool IsLowSurrogate(wchar_t unit) { return unit >= 0xDC00 && unit <= 0xDFFF; }


// v1.4.1 (PRESET-R10-02): UTF-16 Win32 clipboard support for the inline preset
// editors (Ctrl+C / Ctrl+V / Ctrl+X). Failures are silent: the keyboard path
// simply keeps working with the local edit buffer.
std::wstring ReadClipboardText(HWND owner) {
    std::wstring text;
    if (::OpenClipboard(owner) == FALSE) return text;
    if (HANDLE handle = ::GetClipboardData(CF_UNICODETEXT); handle != nullptr) {
        if (const auto* data = static_cast<const wchar_t*>(::GlobalLock(handle)); data != nullptr) {
            text.assign(data);
            ::GlobalUnlock(handle);
        }
    }
    ::CloseClipboard();
    return text;
}

bool WriteClipboardText(HWND owner, std::wstring_view text) {
    if (::OpenClipboard(owner) == FALSE) return false;
    ::EmptyClipboard();
    bool ok = false;
    const std::size_t bytes = (text.size() + 1) * sizeof(wchar_t);
    if (HANDLE handle = ::GlobalAlloc(GMEM_MOVEABLE, bytes); handle != nullptr) {
        if (void* target = ::GlobalLock(handle); target != nullptr) {
            std::memcpy(target, text.data(), text.size() * sizeof(wchar_t));
            static_cast<wchar_t*>(target)[text.size()] = L'\0';
            ::GlobalUnlock(handle);
            if (::SetClipboardData(CF_UNICODETEXT, handle) != nullptr) ok = true;
        }
        if (!ok) ::GlobalFree(handle);
    }
    ::CloseClipboard();
    return ok;
}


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

// ---- v1.4.0 (BR-74 / T3.2) structured preset field metadata ----------------
const char* PresetFieldLabelImpl(int field) {
    switch (static_cast<ToolchainDialog::PresetField>(field)) {
        case ToolchainDialog::PresetField::CStandard: return "C 标准";
        case ToolchainDialog::PresetField::CppStandard: return "C++ 标准";
        case ToolchainDialog::PresetField::Optimization: return "优化等级";
        case ToolchainDialog::PresetField::WarningLevel: return "警告等级";
        case ToolchainDialog::PresetField::DebugSymbols: return "调试符号";
        case ToolchainDialog::PresetField::Defines: return "宏 (-D)";
        case ToolchainDialog::PresetField::IncludeDirs: return "头文件目录 (-I)";
        case ToolchainDialog::PresetField::LibraryDirs: return "库目录 (-L)";
        case ToolchainDialog::PresetField::Libraries: return "链接库 (-l)";
        case ToolchainDialog::PresetField::ExtraCompileFlags: return "额外编译参数";
        case ToolchainDialog::PresetField::ExtraLinkFlags: return "额外链接参数";
        case ToolchainDialog::PresetField::OutputDirectory: return "输出目录";
        case ToolchainDialog::PresetField::OutputName: return "输出文件名";
        case ToolchainDialog::PresetField::RunArguments: return "运行参数";
        case ToolchainDialog::PresetField::RunEnvVars: return "运行环境变量";
        case ToolchainDialog::PresetField::RunWorkingDir: return "运行工作目录";
        case ToolchainDialog::PresetField::Subsystem: return "子系统";
        case ToolchainDialog::PresetField::ToolchainId: return "工具链";
        default: return "";
    }
}

std::vector<std::string> PresetFieldChoicesImpl(int field) {
    switch (static_cast<ToolchainDialog::PresetField>(field)) {
        case ToolchainDialog::PresetField::CStandard: return {"c11", "c17", "c23"};
        case ToolchainDialog::PresetField::CppStandard: return {"c++17", "c++20", "c++23"};
        case ToolchainDialog::PresetField::Optimization:
            return {"O0", "Od", "O1", "O2", "O3", "Os", "Oz"};
        case ToolchainDialog::PresetField::WarningLevel:
            return {"W0", "W3", "W4", "Wall", "Wextra"};
        case ToolchainDialog::PresetField::DebugSymbols: return {"关", "开"};
        case ToolchainDialog::PresetField::Subsystem: return {"Console", "Windows"};
        default: return {};
    }
}

std::vector<std::string>* PresetFieldListFor(ToolchainDialog::PresetField field,
                                             npide::BuildPreset* preset) {
    if (preset == nullptr) return nullptr;
    switch (field) {
        case ToolchainDialog::PresetField::Defines: return &preset->defines;
        case ToolchainDialog::PresetField::IncludeDirs: return &preset->includeDirs;
        case ToolchainDialog::PresetField::LibraryDirs: return &preset->libraryDirs;
        case ToolchainDialog::PresetField::Libraries: return &preset->libraries;
        case ToolchainDialog::PresetField::ExtraCompileFlags: return &preset->extraCompileFlags;
        case ToolchainDialog::PresetField::ExtraLinkFlags: return &preset->extraLinkFlags;
        case ToolchainDialog::PresetField::RunArguments: return &preset->runArguments;
        case ToolchainDialog::PresetField::RunEnvVars: return &preset->runEnvVars;
        default: return nullptr;
    }
}

std::string* PresetFieldStringFor(ToolchainDialog::PresetField field, npide::BuildPreset* preset) {
    if (preset == nullptr) return nullptr;
    switch (field) {
        case ToolchainDialog::PresetField::CStandard: return &preset->cStandard;
        case ToolchainDialog::PresetField::CppStandard: return &preset->cppStandard;
        case ToolchainDialog::PresetField::Optimization: return &preset->optimization;
        case ToolchainDialog::PresetField::WarningLevel: return &preset->warningLevel;
        case ToolchainDialog::PresetField::OutputDirectory: return &preset->outputDirectory;
        case ToolchainDialog::PresetField::OutputName: return &preset->outputName;
        case ToolchainDialog::PresetField::RunWorkingDir: return &preset->runWorkingDir;
        case ToolchainDialog::PresetField::Subsystem: return &preset->subsystem;
        case ToolchainDialog::PresetField::ToolchainId: return &preset->toolchainId;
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
    // Display-only mirror of the legacy v1.3.0 flags box: the host may still
    // hand us the flat string before it calls setBuildPresets(). It never
    // rewrites stored preset details (BUILD-R9-01: switching/opening must not
    // lose another preset's configuration).
    // v1.4.1 (PRESET-R10-02): never hijack an in-progress edit buffer.
    if (flagsFocused_) return;
    customFlags_ = flags;
    flagsCaret_ = customFlags_.size();
    if (hwnd_ != nullptr) ::InvalidateRect(hwnd_, nullptr, FALSE);
}

void ToolchainDialog::setFlagsText(std::string flags, bool notify) {
    if (flagsFocused_) return;  // an in-progress edit owns the buffer
    customFlags_ = std::move(flags);
    flagsCaret_ = customFlags_.size();
    flagsSelectAll_ = false;
    if (notify) notifyFlagsChanged();
    if (hwnd_ != nullptr) ::InvalidateRect(hwnd_, nullptr, FALSE);
}

void ToolchainDialog::notifyFlagsChanged() {
    applyEditBufferToField();
    if (delegate_.onCustomFlagsChanged) delegate_.onCustomFlagsChanged(customFlags_);
}

// ---- v1.4.0 build-preset model (BR-74 / T3.2) -----------------------------
const char* ToolchainDialog::PresetFieldLabel(PresetField field) {
    return PresetFieldLabelImpl(static_cast<int>(field));
}

bool ToolchainDialog::IsEnumPresetField(PresetField field) {
    return !PresetFieldChoicesImpl(static_cast<int>(field)).empty();
}

std::vector<std::string> ToolchainDialog::PresetFieldChoices(PresetField field) {
    return PresetFieldChoicesImpl(static_cast<int>(field));
}

bool ToolchainDialog::IsListPresetField(PresetField field) {
    switch (field) {
        case PresetField::Defines:
        case PresetField::IncludeDirs:
        case PresetField::LibraryDirs:
        case PresetField::Libraries:
        case PresetField::ExtraCompileFlags:
        case PresetField::ExtraLinkFlags:
        case PresetField::RunArguments:
        case PresetField::RunEnvVars:
            return true;
        default:
            return false;
    }
}

// ---- v1.4.2 (TOOLCHAIN-R11-01 / BR-96) pure field-dropdown model -----------
bool ToolchainDialog::IsSelectPresetField(PresetField field) {
    return IsEnumPresetField(field) || field == PresetField::ToolchainId;
}

ToolchainDialog::FieldMenuModel ToolchainDialog::BuildEnumFieldMenuOptions(
    PresetField field, const std::string& currentValue) {
    FieldMenuModel model;
    for (const std::string& choice : PresetFieldChoices(field)) {
        model.options.push_back(FieldMenuOption{choice, choice});
    }
    for (std::size_t index = 0; index < model.options.size(); ++index) {
        if (str::EqualsI(model.options[index].value, currentValue)) {
            model.current = static_cast<int>(index);
            break;
        }
    }
    return model;
}

ToolchainDialog::FieldMenuModel ToolchainDialog::BuildToolchainFieldMenuOptions(
    const std::vector<std::string>& ids, const std::vector<std::string>& labels,
    const std::string& currentValue) {
    FieldMenuModel model;
    const std::size_t count = std::min(ids.size(), labels.size());
    model.options.reserve(count + 1);
    for (std::size_t index = 0; index < count; ++index) {
        model.options.push_back(FieldMenuOption{ids[index], labels[index]});
    }
    // A preset may reference a toolchain that is not in the current probe
    // snapshot (unplugged / removed): keep it selectable instead of hiding it.
    const bool known =
        std::any_of(model.options.begin(), model.options.end(),
                    [&currentValue](const FieldMenuOption& option) {
                        return option.value == currentValue;
                    });
    if (!known) model.options.push_back(FieldMenuOption{currentValue, currentValue});
    for (std::size_t index = 0; index < model.options.size(); ++index) {
        if (model.options[index].value == currentValue) {
            model.current = static_cast<int>(index);
            break;
        }
    }
    return model;
}

RectF ToolchainDialog::FieldMenuRect(const RectF& anchor, std::size_t optionCount,
                                     float clientWidth, float clientHeight) {
    const float width = std::max(anchor.width(), kFieldMenuMinWidth);
    const std::size_t visible = std::min(optionCount, kFieldMenuVisibleRows);
    const float height = static_cast<float>(visible) * kFieldMenuRowHeight + 6.0f;
    // Horizontal: align to the anchor cell, then clamp inside the client area.
    const float maxLeft = std::max(kPadding, clientWidth - kPadding - width);
    const float left = std::clamp(anchor.left, kPadding, maxLeft);
    // Vertical: below by default; flip above the anchor when the space below
    // cannot host the list (the form's last rows sit right above the action row).
    const float belowTop = anchor.bottom + 2.0f;
    float top = belowTop;
    if (belowTop + height + kPadding > clientHeight) {
        top = anchor.top - 2.0f - height;
    }
    const float maxTop = std::max(kPadding, clientHeight - kPadding - height);
    top = std::clamp(top, kPadding, maxTop);
    return RectF::FromXYWH(left, top, width, height);
}

std::vector<RectF> ToolchainDialog::FieldMenuRows(const RectF& menuRect, std::size_t optionCount,
                                                  float scroll) {
    std::vector<RectF> rows;
    rows.reserve(optionCount);
    for (std::size_t index = 0; index < optionCount; ++index) {
        rows.push_back(RectF::FromXYWH(
            menuRect.left + 3.0f,
            menuRect.top + kFieldMenuPadding +
                static_cast<float>(index) * kFieldMenuRowHeight - scroll,
            menuRect.width() - 6.0f, kFieldMenuRowHeight));
    }
    return rows;
}

float ToolchainDialog::FieldMenuMaxScroll(std::size_t optionCount) {
    const std::size_t visible = std::min(optionCount, kFieldMenuVisibleRows);
    const float viewport = static_cast<float>(visible) * kFieldMenuRowHeight;
    const float content = static_cast<float>(optionCount) * kFieldMenuRowHeight;
    return std::max(0.0f, content - viewport);
}

const BuildPreset* ToolchainDialog::activePreset() const {
    if (presets_.empty()) return nullptr;
    for (const BuildPreset& preset : presets_) {
        if (preset.id == activePresetId_) return &preset;
    }
    return &presets_.front();
}

BuildPreset* ToolchainDialog::mutableActivePreset() {
    if (presets_.empty()) return nullptr;
    for (BuildPreset& preset : presets_) {
        if (preset.id == activePresetId_) return &preset;
    }
    return &presets_.front();
}

std::string ToolchainDialog::activePresetId() const {
    const BuildPreset* active = activePreset();
    return active == nullptr ? std::string() : active->id;
}

void ToolchainDialog::setBuildPresets(std::vector<BuildPreset> presets,
                                      std::string activePresetId) {
    if (presets.empty()) {
        presets.push_back(BuildPreset::MakeDefaultDebug());
        presets.push_back(BuildPreset::MakeDefaultRelease());
    }
    for (BuildPreset& preset : presets) preset.Normalize();
    presets_ = std::move(presets);
    activePresetId_ = std::move(activePresetId);
    const bool found =
        std::any_of(presets_.begin(), presets_.end(),
                    [this](const BuildPreset& preset) { return preset.id == activePresetId_; });
    if (!found) activePresetId_ = presets_.front().id;
    // v1.4.1 (PRESET-R10-02): never clobber an in-progress text edit with the
    // host echo (`onBuildPresetsChanged` writes the same preset list back).
    if (!flagsFocused_) syncLegacyFlagsFromActivePreset();
    layoutControls();
    if (hwnd_ != nullptr) ::InvalidateRect(hwnd_, nullptr, FALSE);
}

bool ToolchainDialog::selectBuildPreset(const std::string& id) {
    const bool exists = std::any_of(presets_.begin(), presets_.end(),
                                    [&id](const BuildPreset& preset) { return preset.id == id; });
    if (!exists) return false;
    // v1.4.1 (PRESET-R10-02): switching presets is an explicit commit point for
    // the field/rename editor (the pending text belongs to the OLD preset).
    commitActiveEdit();
    const bool changed = id != activePresetId();
    activePresetId_ = id;  // ONLY the selection changes (BUILD-R9-01)
    presetMenuOpen_ = false;
    closeFieldMenu();
    flagsFocused_ = false;
    focusField_ = kFocusFieldNone;
    syncLegacyFlagsFromActivePreset();
    if (hwnd_ != nullptr) ::InvalidateRect(hwnd_, nullptr, FALSE);
    if (changed) notifyPresetsChanged();
    return changed;
}

std::string ToolchainDialog::cloneActiveBuildPreset() {
    commitActiveEdit();
    const BuildPreset* source = activePreset();
    if (source == nullptr) {
        presets_.push_back(BuildPreset::MakeDefaultRelease());
        activePresetId_ = presets_.back().id;
        notifyPresetsChanged();
        return activePresetId_;
    }
    BuildPreset copy = *source;
    static int cloneCounter = 0;
    for (;;) {
        ++cloneCounter;
        const std::string candidate =
            source->id + "-copy" + (cloneCounter > 1 ? std::to_string(cloneCounter) : "");
        const bool taken = std::any_of(
            presets_.begin(), presets_.end(),
            [&candidate](const BuildPreset& preset) { return preset.id == candidate; });
        if (taken) continue;
        copy.id = candidate;
        break;
    }
    copy.name = source->name + " 副本";
    copy.Normalize();
    presets_.push_back(std::move(copy));
    activePresetId_ = presets_.back().id;
    syncLegacyFlagsFromActivePreset();
    notifyPresetsChanged();
    return activePresetId_;
}

std::string ToolchainDialog::newBuildPreset() {
    commitActiveEdit();
    BuildPreset preset = BuildPreset::MakeDefaultRelease();
    static int newCounter = 0;
    for (;;) {
        ++newCounter;
        const std::string candidate = "preset-" + std::to_string(newCounter);
        const bool taken = std::any_of(
            presets_.begin(), presets_.end(),
            [&candidate](const BuildPreset& exists) { return exists.id == candidate; });
        if (taken) continue;
        preset.id = candidate;
        break;
    }
    preset.name = "自定义预设 " + std::to_string(newCounter);
    preset.Normalize();
    presets_.push_back(std::move(preset));
    activePresetId_ = presets_.back().id;
    syncLegacyFlagsFromActivePreset();
    notifyPresetsChanged();
    return activePresetId_;
}

bool ToolchainDialog::renameActiveBuildPreset(std::string_view name) {
    BuildPreset* active = mutableActivePreset();
    if (active == nullptr) return false;
    const std::string trimmed = str::TrimCopy(name);
    if (trimmed.empty() || trimmed == active->name) return false;
    active->name = trimmed;
    active->Normalize();
    notifyPresetsChanged();
    return true;
}

bool ToolchainDialog::deleteActiveBuildPreset() {
    if (presets_.size() <= 1) return false;  // always keep one usable preset
    commitActiveEdit();
    const auto it = std::find_if(presets_.begin(), presets_.end(),
                                 [this](const BuildPreset& preset) {
                                     return preset.id == activePresetId_;
                                 });
    if (it == presets_.end()) return false;
    presets_.erase(it);
    activePresetId_ = presets_.front().id;
    focusField_ = kFocusFieldNone;
    flagsFocused_ = false;
    syncLegacyFlagsFromActivePreset();
    notifyPresetsChanged();
    return true;
}

bool ToolchainDialog::setActivePresetField(PresetField field, std::string value) {
    BuildPreset* active = mutableActivePreset();
    if (active == nullptr) return false;
    if (std::vector<std::string>* list = PresetFieldListFor(field, active); list != nullptr) {
        *list = SplitFlagText(value);
    } else if (field == PresetField::DebugSymbols) {
        const std::string trimmed = str::TrimCopy(value);
        if (trimmed == "开" || trimmed == "1" || str::EqualsI(trimmed, "true") ||
            str::EqualsI(trimmed, "yes")) {
            active->debugSymbols = true;
        } else if (trimmed == "关" || trimmed == "0" || str::EqualsI(trimmed, "false") ||
                   str::EqualsI(trimmed, "no")) {
            active->debugSymbols = false;
        } else {
            return false;
        }
    } else if (std::string* stringField = PresetFieldStringFor(field, active);
               stringField != nullptr) {
        *stringField = value;
    } else {
        return false;
    }
    active->Normalize();
    // v1.4.1 (PRESET-R10-02): while a text field is being edited the shared
    // buffer/caret are owned by the editor. Re-syncing them from the canonical
    // preset here (the v1.4.0 behaviour) erased the 2nd keystroke of every
    // non-ExtraCompileFlags field and swallowed trailing spaces/quotes. The
    // buffer is committed explicitly on blur / field switch / Enter / preset
    // switch / dialog OK (commitActiveEdit()).
    if (!flagsFocused_) syncLegacyFlagsFromActivePreset();
    notifyPresetsChanged(flagsFocused_);
    return true;
}

bool ToolchainDialog::cycleActivePresetField(PresetField field, int delta) {
    if (field == PresetField::DebugSymbols) {
        const BuildPreset* active = activePreset();
        if (active == nullptr) return false;
        return setActivePresetField(field, active->debugSymbols ? "关" : "开");
    }
    const std::vector<std::string> choices = PresetFieldChoices(field);
    if (choices.empty()) return false;
    const std::string current = activePresetField(field);
    int index = 0;
    for (std::size_t i = 0; i < choices.size(); ++i) {
        if (str::EqualsI(choices[i], current)) index = static_cast<int>(i);
    }
    const int count = static_cast<int>(choices.size());
    index = ((index + (delta >= 0 ? 1 : -1)) % count + count) % count;
    const bool changed = setActivePresetField(field, choices[static_cast<std::size_t>(index)]);
    if (changed && focusField_ == static_cast<int>(field)) {
        customFlags_ = activePresetField(field);
        flagsCaret_ = customFlags_.size();
    }
    return changed;
}

std::string ToolchainDialog::activePresetField(PresetField field) const {
    const BuildPreset* active = activePreset();
    if (active == nullptr) return {};
    if (field == PresetField::DebugSymbols) return active->debugSymbols ? "开" : "关";
    // Read-only view over the list fields (const_cast is used exclusively for
    // the non-const helper lookup; nothing is mutated here).
    if (const std::vector<std::string>* list =
            PresetFieldListFor(field, const_cast<BuildPreset*>(active));
        list != nullptr) {
        return JoinFlagText(*list);
    }
    if (const std::string* text = PresetFieldStringFor(field, const_cast<BuildPreset*>(active));
        text != nullptr) {
        return *text;
    }
    return {};
}

void ToolchainDialog::syncLegacyFlagsFromActivePreset() {
    const BuildPreset* active = activePreset();
    if (active == nullptr) return;
    customFlags_ = JoinFlagText(active->extraCompileFlags);
    flagsCaret_ = customFlags_.size();
    presetDebug_ = active->debugSymbols;
}

void ToolchainDialog::notifyPresetsChanged(bool throttle) {
    layoutControls();
    if (hwnd_ != nullptr) ::InvalidateRect(hwnd_, nullptr, FALSE);
    if (delegate_.onBuildPresetsChanged) {
        // v1.4.1 (PRESET-R10-02): live typing must not serialise + save
        // config.json on every single WM_CHAR; coalesce to ~150 ms and always
        // flush immediately at an explicit commit point.
        const auto now = std::chrono::steady_clock::now();
        if (throttle && lastPresetNotify_.time_since_epoch().count() != 0 &&
            now - lastPresetNotify_ < std::chrono::milliseconds(150)) {
            return;
        }
        lastPresetNotify_ = now;
        delegate_.onBuildPresetsChanged(presets_, activePresetId());
    }
}

void ToolchainDialog::focusPresetField(int field) {
    if (field < 0 || field >= static_cast<int>(PresetField::Count)) {
        focusField_ = kFocusFieldNone;
        flagsFocused_ = false;
        closeFieldMenu();
        return;
    }
    if (flagsFocused_ && focusField_ == field) return;  // keep the caret
    // Switching fields is an edit commit point for the previous field.
    commitActiveEdit();
    pendingHighSurrogate_ = 0;
    closeFieldMenu();
    presetMenuOpen_ = false;
    focusField_ = field;
    const PresetField presetField = static_cast<PresetField>(field);
    const bool selectField = IsSelectPresetField(presetField);
    // v1.4.2 (BR-96): enum / ToolchainId rows participate in Tab traversal but
    // are NOT text editors: they only paint the focus ring and open their
    // dropdown on Space / Enter / Alt+Down.
    flagsFocused_ = !selectField;
    flagsSelectAll_ = false;
    if (!selectField) {
        customFlags_ = activePresetField(presetField);
        editOriginal_ = customFlags_;
        flagsCaret_ = customFlags_.size();
        lastPresetNotify_ = std::chrono::steady_clock::now();
    }
    if (field < static_cast<int>(fieldRects_.size())) {
        inputRect_ = fieldRects_[static_cast<std::size_t>(field)];
    }
    // Keep the focused field inside the clipped form viewport: the 17-field grid
    // overflows on a short dialog (PRESET-R10-02).
    if (formContentHeight_ > 0.0f && formRect_.height() > 0.0f) {
        const float rowTop = static_cast<float>(field / 2) * kFormRowHeight + 4.0f;
        const float viewport = formRect_.height();
        if (rowTop < formScroll_) formScroll_ = rowTop;
        if (rowTop + kFormRowHeight > formScroll_ + viewport) {
            formScroll_ = rowTop + kFormRowHeight - viewport;
        }
        formScroll_ = std::clamp(formScroll_, 0.0f,
                                 std::max(0.0f, formContentHeight_ - viewport));
        layoutControls();
    }
    if (hwnd_ != nullptr) ::InvalidateRect(hwnd_, nullptr, FALSE);
}

void ToolchainDialog::applyEditBufferToField() {
    if (!flagsFocused_) return;
    if (focusField_ == kFocusRename) return;  // committed on Tab/Enter/click-away
    if (focusField_ < 0 || focusField_ >= static_cast<int>(PresetField::Count)) return;
    setActivePresetField(static_cast<PresetField>(focusField_), customFlags_);
}

void ToolchainDialog::commitActiveEdit() {
    pendingHighSurrogate_ = 0;
    if (!flagsFocused_) {
        focusField_ = kFocusFieldNone;
        return;
    }
    const int field = focusField_;
    if (field == kFocusRename) {
        const BuildPreset* active = activePreset();
        if (str::TrimCopy(customFlags_).empty()) {
            if (active != nullptr) customFlags_ = active->name;
            statusMessage_ = "预设名称不能为空，已保留原名";
        } else {
            renameActiveBuildPreset(customFlags_);  // trims + notifies the host
        }
        flagsFocused_ = false;
        focusField_ = kFocusFieldNone;
        flagsSelectAll_ = false;
        syncLegacyFlagsFromActivePreset();
        if (hwnd_ != nullptr) ::InvalidateRect(hwnd_, nullptr, FALSE);
        return;
    }
    if (field >= 0 && field < static_cast<int>(PresetField::Count)) {
        applyEditBufferToField();  // final field value (no legacy overwrite yet)
    }
    flagsFocused_ = false;
    focusField_ = kFocusFieldNone;
    flagsSelectAll_ = false;
    // v1.4.1 (PRESET-R10-02): the explicit commit is where the canonical
    // JoinFlagText() view and the throttled host serialisation are flushed.
    syncLegacyFlagsFromActivePreset();
    lastPresetNotify_ = std::chrono::steady_clock::now();
    notifyPresetsChanged(false);
    if (hwnd_ != nullptr) ::InvalidateRect(hwnd_, nullptr, FALSE);
}

void ToolchainDialog::cancelActiveEdit() {
    pendingHighSurrogate_ = 0;
    if (!flagsFocused_) return;
    const int field = focusField_;
    flagsFocused_ = false;
    focusField_ = kFocusFieldNone;
    flagsSelectAll_ = false;
    if (field >= 0 && field < static_cast<int>(PresetField::Count)) {
        // Esc restores the value that was in the field when it gained focus.
        setActivePresetField(static_cast<PresetField>(field), editOriginal_);
    }
    syncLegacyFlagsFromActivePreset();
    if (hwnd_ != nullptr) ::InvalidateRect(hwnd_, nullptr, FALSE);
}

void ToolchainDialog::insertEditText(std::string_view utf8) {
    if (!flagsFocused_ || utf8.empty()) return;
    if (flagsSelectAll_) {
        customFlags_.clear();
        flagsCaret_ = 0;
        flagsSelectAll_ = false;
    }
    flagsCaret_ = std::min(flagsCaret_, customFlags_.size());
    customFlags_.insert(flagsCaret_, utf8);
    flagsCaret_ += utf8.size();
    notifyLiveEditChanged();
}

void ToolchainDialog::notifyLiveEditChanged() {
    if (!flagsFocused_) return;
    if (focusField_ == kFocusRename) {
        // The rename is committed atomically on Enter/Tab/click-away; the stored
        // preset name (and therefore the host settings) is untouched meanwhile.
        if (hwnd_ != nullptr) ::InvalidateRect(hwnd_, nullptr, FALSE);
        return;
    }
    if (focusField_ >= 0 && focusField_ < static_cast<int>(PresetField::Count)) {
        applyEditBufferToField();  // keeps the live form value in sync
        if (focusField_ == static_cast<int>(PresetField::ExtraCompileFlags) &&
            delegate_.onCustomFlagsChanged) {
            delegate_.onCustomFlagsChanged(customFlags_);
        }
        if (hwnd_ != nullptr) ::InvalidateRect(hwnd_, nullptr, FALSE);
    }
}

bool ToolchainDialog::handleClipboardShortcut(int key) {
    if (!flagsFocused_) return false;
    switch (key) {
        case 'C': {
            if (customFlags_.empty()) return true;
            // The inline editor only tracks "select all"; copy that selection.
            const std::wstring wide = Utf8ToWide(customFlags_);
            WriteClipboardText(hwnd_, wide);
            return true;
        }
        case 'X': {
            if (customFlags_.empty()) return true;
            const std::wstring wide = Utf8ToWide(customFlags_);
            if (WriteClipboardText(hwnd_, wide)) {
                customFlags_.clear();
                flagsCaret_ = 0;
                flagsSelectAll_ = false;
                notifyLiveEditChanged();
            }
            return true;
        }
        case 'V': {
            const std::wstring wide = ReadClipboardText(hwnd_);
            if (wide.empty()) return true;
            // Clipboard text never goes through WM_CHAR; strip control chars.
            std::wstring filtered;
            filtered.reserve(wide.size());
            for (const wchar_t ch : wide) {
                if (ch == L'\r' || ch == L'\n') filtered.push_back(L' ');
                else if (ch >= 0x20 && ch != 0x7F) filtered.push_back(ch);
            }
            if (!filtered.empty()) insertEditText(Utf16ToUtf8(filtered));
            return true;
        }
        default: return false;
    }
}

std::string ToolchainDialog::presetFieldDisplay(PresetField field) const {
    return activePresetField(field);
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
    // v1.4.0 (BR-74): prefer the structured built-in Debug/Release preset when
    // present. Switching touches only activePresetId - never stored details.
    const std::string wantedId = debugPreset ? "debug" : "release";
    for (const BuildPreset& preset : presets_) {
        if (preset.id == wantedId) {
            selectBuildPreset(preset.id);
            if (delegate_.onPresetApplied) delegate_.onPresetApplied(debugPreset, customFlags_);
            return;
        }
    }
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
    layoutControlsForSize(static_cast<float>(client.right - client.left) / scale_,
                          static_cast<float>(client.bottom - client.top) / scale_);
}

void ToolchainDialog::layoutForTest(float width, float height) {
    testLayoutWidth_ = width;
    testLayoutHeight_ = height;
    layoutControlsForSize(width, height);
}

void ToolchainDialog::refreshTestLayout() {
    if (testLayoutWidth_ > 0.0f && testLayoutHeight_ > 0.0f) {
        layoutControlsForSize(testLayoutWidth_, testLayoutHeight_);
    }
}

// v1.4.1 (PRESET-R10-01): the geometry is now a pure function of the client
// size so the popup placement/scroll rules are unit-testable without a window.
void ToolchainDialog::layoutControlsForSize(float width, float height) {
    headerRect_ = RectF::FromXYWH(kPadding, 10.0f, std::max(80.0f, width - kPadding * 2.0f),
                                  kHeaderHeight - 16.0f);
    actionRowRect_ = RectF::FromXYWH(kPadding, height - kPadding - kActionHeight,
                                     std::max(80.0f, width - kPadding * 2.0f), kActionHeight);
    // ---- v1.4.0 preset bar + structured field form (BR-74 / T3.2) ---------
    presetBarRect_ = RectF::FromXYWH(kPadding, actionRowRect_.top - 8.0f - kPresetBarHeight,
                                     std::max(80.0f, width - kPadding * 2.0f),
                                     kPresetBarHeight);
    const int fieldCount = static_cast<int>(PresetField::Count);
    const int formRows = (fieldCount + 1) / 2;
    formContentHeight_ = static_cast<float>(formRows) * kFormRowHeight + 8.0f;
    // Never let the form collide with the header on a very small window.
    const float minimumListHeight = 96.0f;
    const float available = presetBarRect_.top - 6.0f - (headerRect_.bottom + 4.0f) -
                            minimumListHeight - 8.0f;
    // v1.4.1 (PRESET-R10-02): the 17-field two-column grid can exceed the
    // available height; the form viewport then scrolls vertically instead of
    // rendering fields on top of the header / action row.
    const float formHeight = std::min(formContentHeight_, std::max(72.0f, available));
    formRect_ = RectF::FromXYWH(kPadding, presetBarRect_.top - 6.0f - formHeight,
                                std::max(80.0f, width - kPadding * 2.0f), formHeight);
    const float formViewport = std::max(1.0f, formRect_.height());
    formScroll_ = std::clamp(formScroll_, 0.0f,
                             std::max(0.0f, formContentHeight_ - formViewport));
    formTrack_ = RectF::FromXYWH(formRect_.right - 6.0f, formRect_.top + 4.0f, 4.0f,
                                 std::max(8.0f, formRect_.height() - 8.0f));
    const float listTop = headerRect_.bottom + 4.0f;
    const float listBottom = formRect_.top - 8.0f;
    listRect_ = RectF::FromXYWH(kPadding, listTop, std::max(80.0f, width - kPadding * 2.0f),
                                std::max(80.0f, listBottom - listTop));
    listTrack_ = RectF::FromXYWH(listRect_.right - 8.0f, listRect_.top + 2.0f, 4.0f,
                                 std::max(10.0f, listRect_.height() - 4.0f));
    // Preset selector + manager buttons.
    presetComboRect_ = RectF::FromXYWH(presetBarRect_.left, presetBarRect_.top + 2.0f, 220.0f,
                                       kPresetBarHeight - 4.0f);
    presetButtons_.clear();
    float presetButtonX = presetComboRect_.right + 10.0f;
    const auto addPresetButton = [&](int id, float buttonWidth) {
        presetButtons_.push_back(ButtonRect{
            RectF::FromXYWH(presetButtonX, presetBarRect_.top + 2.0f, buttonWidth,
                            kPresetBarHeight - 4.0f),
            id});
        presetButtonX += buttonWidth + 6.0f;
    };
    addPresetButton(kBtnPresetNew, 62.0f);
    addPresetButton(kBtnPresetClone, 62.0f);
    addPresetButton(kBtnPresetRename, 76.0f);
    addPresetButton(kBtnPresetDelete, 62.0f);
    // ---- v1.4.1 preset dropdown (PRESET-R10-01) ---------------------------
    // Auto flip: `top = max(padding, combo.top - 2 - menuHeight)` when the space
    // below the combo cannot host the popup (the v1.4.0 code always opened
    // downwards and was painted UNDER the action row). All preset rows are
    // materialised with the scroll offset applied so >8 presets stay selectable.
    presetMenuRows_.clear();
    presetMenuRect_ = RectF{};
    if (presetMenuOpen_ && !presets_.empty()) {
        const std::size_t total = presets_.size();
        const std::size_t visibleCount = std::min(total, kPresetMenuVisibleRows);
        const float menuHeight =
            static_cast<float>(visibleCount) * kPresetMenuRowHeight + 6.0f;
        const float belowTop = presetComboRect_.bottom + 2.0f;
        float top = belowTop;
        if (belowTop + menuHeight + kPadding > height) {
            top = std::max(kPadding, presetComboRect_.top - 2.0f - menuHeight);
        }
        const float contentHeight = static_cast<float>(total) * kPresetMenuRowHeight + 6.0f;
        const float maxScroll = std::max(0.0f, contentHeight - menuHeight);
        presetMenuScroll_ = std::clamp(presetMenuScroll_, 0.0f, maxScroll);
        presetMenuRect_ = RectF::FromXYWH(presetComboRect_.left, top, 240.0f, menuHeight);
        for (std::size_t index = 0; index < total; ++index) {
            presetMenuRows_.push_back(RectF::FromXYWH(
                presetMenuRect_.left + 3.0f,
                presetMenuRect_.top + kPresetMenuPadding +
                    static_cast<float>(index) * kPresetMenuRowHeight - presetMenuScroll_,
                presetMenuRect_.width() - 6.0f, kPresetMenuRowHeight));
        }
        if (presetMenuCursor_ >= static_cast<int>(total)) {
            presetMenuCursor_ = static_cast<int>(total) - 1;
        }
    } else {
        presetMenuScroll_ = 0.0f;
    }
    // Two-column field grid (scroll offset applied; drawPresetForm clips it).
    fieldRects_.assign(static_cast<std::size_t>(fieldCount), RectF{});
    const float columnGap = 14.0f;
    const float columnWidth = std::max(60.0f, (formRect_.width() - columnGap - 8.0f) * 0.5f);
    for (int index = 0; index < fieldCount; ++index) {
        const int row = index / 2;
        const int column = index % 2;
        fieldRects_[static_cast<std::size_t>(index)] = RectF::FromXYWH(
            formRect_.left + 4.0f + static_cast<float>(column) * (columnWidth + columnGap),
            formRect_.top + 4.0f - formScroll_ + static_cast<float>(row) * kFormRowHeight,
            columnWidth, kFormRowHeight - 2.0f);
    }
    if (focusField_ >= 0 && focusField_ < static_cast<int>(fieldRects_.size())) {
        inputRect_ = fieldRects_[static_cast<std::size_t>(focusField_)];
    }
    // v1.4.2 (BR-96): keep the anchored field dropdown glued to its value cell
    // after every relayout (form scroll, window resize, DPI change).
    layoutFieldMenu();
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

    // ---- region 2: build-preset manager (BR-74 / T3.2) ------------------
    drawPresetBar(ctx);
    drawPresetForm(ctx);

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

    // ---- v1.4.1 top layer: preset dropdown overlay (PRESET-R10-01) --------
    // MUST stay the last thing painted before endDraw(): Direct2D paints in
    // submission order, so this is what keeps the popup above the form and the
    // Region-3 action row (the reported screenshot bug).
    drawPresetMenuOverlay(ctx);
    // ---- v1.4.2 top layer: per-field dropdown overlay (TOOLCHAIN-R11-01) --
    // Painted after the preset dropdown as the very last layer; the form, the
    // scrollbar and the action row can never slice it.
    drawFieldMenuOverlay(ctx);

    if (!ctx.endDraw()) ::InvalidateRect(hwnd_, nullptr, FALSE);
}

std::string ToolchainDialog::presetComboDisplayText() const {
    const BuildPreset* active = activePreset();
    if (flagsFocused_ && focusField_ == kFocusRename) {
        return customFlags_;  // the inline rename editor owns the combo text
    }
    return active != nullptr ? "预设: " + active->name + "  ▼"
                             : std::string("预设: (无)  ▼");
}

void ToolchainDialog::drawPresetComboText(D2DContext& context) {
    const Theme& theme = theme_->theme();
    if (flagsFocused_ && focusField_ == kFocusRename) {
        // v1.4.1 (PRESET-R10-02): v1.4.0 kept drawing the STORED name while the
        // user typed blind. The combo now behaves like a real text box: live
        // string, select-all highlight, insertion caret and IME composition.
        const RectF textRect =
            RectF::FromXYWH(presetComboRect_.left + 10.0f, presetComboRect_.top,
                            std::max(20.0f, presetComboRect_.width() - 20.0f),
                            presetComboRect_.height());
        if (flagsSelectAll_ && !customFlags_.empty()) {
            const float textWidth =
                std::min(textRect.width() - 4.0f,
                         fonts_->measureWidth(Utf8ToWide(customFlags_), fonts_->uiSmall()) + 6.0f);
            context.fillRoundedRect(
                RectF::FromXYWH(textRect.left - 2.0f, textRect.top + 3.0f, textWidth,
                                textRect.height() - 6.0f),
                3.0f, WithAlpha(theme.accent, 0.35f));
        }
        context.drawTextEllipsis(customFlags_, fonts_->uiSmall(), textRect,
                                 theme.panelForeground, DWRITE_TEXT_ALIGNMENT_LEADING,
                                 DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        if (!flagsSelectAll_) {
            const std::wstring prefix = Utf8ToWide(
                customFlags_.substr(0, std::min(flagsCaret_, customFlags_.size())));
            const float caretX = textRect.left + fonts_->measureWidth(prefix, fonts_->uiSmall());
            context.drawLine({caretX, textRect.top + 5.0f}, {caretX, textRect.bottom - 5.0f},
                             theme.code.caret, 1.3f);
        }
        if (!composition_.empty()) {
            const float compositionX = textRect.left + 10.0f;
            context.drawText(
                composition_, fonts_->uiSmall(),
                RectF::FromXYWH(compositionX, textRect.top,
                                std::max(10.0f, textRect.right - compositionX - 4.0f),
                                textRect.height()),
                theme.panelForeground, DWRITE_TEXT_ALIGNMENT_LEADING,
                DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, false);
        }
        return;
    }
    context.drawTextEllipsis(presetComboDisplayText(), fonts_->uiSmall(),
                             RectF::FromXYWH(presetComboRect_.left + 10.0f, presetComboRect_.top,
                                             presetComboRect_.width() - 16.0f,
                                             presetComboRect_.height()),
                             theme.panelForeground, DWRITE_TEXT_ALIGNMENT_LEADING,
                             DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
}

void ToolchainDialog::drawPresetBar(D2DContext& context) {
    if (fonts_ == nullptr || theme_ == nullptr) return;
    const Theme& theme = theme_->theme();
    const bool renaming = flagsFocused_ && focusField_ == kFocusRename;
    context.fillRoundedRect(presetComboRect_, 5.0f, theme.controlBackground);
    context.strokeRoundedRect(presetComboRect_, 5.0f,
                              (hoverPresetCombo_ || presetMenuOpen_ || renaming) ? theme.focusRing
                                                                                : theme.controlBorder,
                              1.0f);
    drawPresetComboText(context);
    for (const ButtonRect& button : presetButtons_) {
        const bool hovered = hoverPresetButton_ == button.id;
        const bool disabled = button.id == kBtnPresetDelete && presets_.size() <= 1;
        const char* label = "";
        switch (button.id) {
            case kBtnPresetNew: label = "新建"; break;
            case kBtnPresetClone: label = "克隆"; break;
            case kBtnPresetRename: label = "重命名"; break;
            case kBtnPresetDelete: label = "删除"; break;
            default: break;
        }
        context.fillRoundedRect(button.rect, 5.0f,
                                hovered && !disabled ? theme.controlHoverBackground
                                                     : theme.controlBackground);
        context.strokeRoundedRect(button.rect, 5.0f, theme.controlBorder, 1.0f);
        const D2D1_COLOR_F textColor = disabled ? theme.panelMutedForeground : theme.panelForeground;
        context.drawText(label, fonts_->uiSmall(), button.rect, textColor,
                         DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false,
                         true);
    }
    // NOTE (PRESET-R10-01): the dropdown is NOT painted here. It is an overlay
    // painted as the very last step of paint() so it can never be covered by the
    // form or the Region-3 action buttons.
}

// v1.4.1 (PRESET-R10-01): top-layer popup painter, called at the end of paint().
void ToolchainDialog::drawPresetMenuOverlay(D2DContext& context) {
    if (!presetMenuOpen_ || presetMenuRows_.empty() || fonts_ == nullptr ||
        theme_ == nullptr) {
        return;
    }
    const Theme& theme = theme_->theme();
    // 4 DIP translucent drop shadow + focus border for real depth above the
    // dialog content (the reported screenshot showed the menu literally sliced
    // by the bottom action-row buttons).
    const RectF shadow =
        RectF::FromXYWH(presetMenuRect_.left + 4.0f, presetMenuRect_.top + 5.0f,
                        presetMenuRect_.width(), presetMenuRect_.height());
    context.fillRoundedRect(shadow, 8.0f, theme.popupShadow);
    context.fillRoundedRect(presetMenuRect_, 6.0f, theme.popupBackground);
    context.strokeRoundedRect(presetMenuRect_, 6.0f, theme.focusRing, 1.0f);
    context.pushClip(presetMenuRect_);
    const std::size_t count = std::min(presetMenuRows_.size(), presets_.size());
    for (std::size_t index = 0; index < count; ++index) {
        const RectF row = presetMenuRows_[index];
        if (row.bottom < presetMenuRect_.top || row.top > presetMenuRect_.bottom) continue;
        const bool hovered = hoverPresetMenu_ == static_cast<int>(index);
        const bool cursor = presetMenuCursor_ == static_cast<int>(index);
        if (hovered || cursor) context.fillRoundedRect(row, 4.0f, theme.menuHoverBackground);
        const bool isActive = presets_[index].id == activePresetId();
        context.drawTextEllipsis(presets_[index].name, fonts_->uiSmall(),
                                 RectF::FromXYWH(row.left + 8.0f, row.top, row.width() - 26.0f,
                                                 row.height()),
                                 theme.panelForeground, DWRITE_TEXT_ALIGNMENT_LEADING,
                                 DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        if (isActive) {
            context.drawText("✓", fonts_->uiSmall(),
                             RectF::FromXYWH(row.right - 22.0f, row.top, 18.0f, row.height()),
                             theme.accent, DWRITE_TEXT_ALIGNMENT_CENTER,
                             DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true);
        }
    }
    context.popClip();
    // Thin scrollbar for > 8 presets: v1.4.0 hard-truncated at 8 rows, so the
    // 9th+ preset could never be selected.
    if (presets_.size() > kPresetMenuVisibleRows) {
        const float contentHeight =
            static_cast<float>(presets_.size()) * kPresetMenuRowHeight + 6.0f;
        const float viewport = presetMenuRect_.height();
        const RectF track = RectF::FromXYWH(presetMenuRect_.right - 5.0f,
                                            presetMenuRect_.top + 3.0f, 3.0f,
                                            std::max(8.0f, viewport - 6.0f));
        context.fillRoundedRect(track, 1.5f, WithAlpha(theme.scrollbarTrack, 0.7f));
        const float thumbHeight = std::max(14.0f, track.height() * viewport / contentHeight);
        const float maxScroll = std::max(1.0f, contentHeight - viewport);
        const float thumbTop =
            track.top + (track.height() - thumbHeight) *
                            std::clamp(presetMenuScroll_ / maxScroll, 0.0f, 1.0f);
        context.fillRoundedRect(RectF::FromXYWH(track.left, thumbTop, track.width(), thumbHeight),
                                1.5f, theme.scrollbarThumb);
    }
}

std::string ToolchainDialog::toolchainDisplayName(const std::string& id) const {
    if (id.empty()) return "跟随活动工具链";
    if (snapshot_ != nullptr) {
        for (const ToolchainInfo& info : snapshot_->toolchains) {
            if (info.id == id) return info.name;
        }
    }
    return id;
}

std::vector<std::string> ToolchainDialog::toolchainChoiceIds() const {
    std::vector<std::string> ids;
    ids.emplace_back();  // empty -> follow the active toolchain
    if (snapshot_ != nullptr) {
        for (const ToolchainInfo& info : snapshot_->toolchains) ids.push_back(info.id);
    }
    return ids;
}

bool ToolchainDialog::cycleToolchainField(int delta) {
    const std::vector<std::string> choices = toolchainChoiceIds();
    if (choices.empty()) return false;
    const std::string current = activePresetField(PresetField::ToolchainId);
    int index = 0;
    for (std::size_t i = 0; i < choices.size(); ++i) {
        if (choices[i] == current) index = static_cast<int>(i);
    }
    const int count = static_cast<int>(choices.size());
    index = ((index + (delta >= 0 ? 1 : -1)) % count + count) % count;
    return setActivePresetField(PresetField::ToolchainId, choices[static_cast<std::size_t>(index)]);
}

// ---- v1.4.2 (TOOLCHAIN-R11-01 / BR-96) anchored field dropdown -------------
std::string ToolchainDialog::presetFieldShownText(PresetField field) const {
    if (field == PresetField::ToolchainId) {
        // v1.4.2 (TOOLCHAIN-R11-02 / BR-97): the friendly "follow the active
        // toolchain" hint must never be replaced by "（未设置）", and the ▼ arrow
        // always stays so the cell still reads as a dropdown.
        return toolchainDisplayName(activePresetField(field)) + "  ▼";
    }
    const bool select = IsSelectPresetField(field);
    const bool editing = flagsFocused_ && focusField_ == static_cast<int>(field);
    const std::string value = editing ? customFlags_ : activePresetField(field);
    if (value.empty()) return "（未设置）";
    return select ? value + "  ▼" : value;
}

ToolchainDialog::FieldMenuModel ToolchainDialog::buildFieldMenuModel(PresetField field) const {
    if (field == PresetField::ToolchainId) {
        const std::vector<std::string> ids = toolchainChoiceIds();
        std::vector<std::string> labels;
        labels.reserve(ids.size());
        for (const std::string& id : ids) labels.push_back(toolchainDisplayName(id));
        return BuildToolchainFieldMenuOptions(ids, labels, activePresetField(field));
    }
    return BuildEnumFieldMenuOptions(field, activePresetField(field));
}

void ToolchainDialog::layoutFieldMenu() {
    if (!fieldMenuOpen_ || fieldMenuField_ < 0 ||
        fieldMenuField_ >= static_cast<int>(PresetField::Count) || fieldMenuValues_.empty()) {
        fieldMenuRect_ = RectF{};
        fieldMenuRows_.clear();
        return;
    }
    float clientWidth = testLayoutWidth_;
    float clientHeight = testLayoutHeight_;
    if (hwnd_ != nullptr) {
        RECT client{};
        ::GetClientRect(hwnd_, &client);
        clientWidth = static_cast<float>(client.right - client.left) / scale_;
        clientHeight = static_cast<float>(client.bottom - client.top) / scale_;
    }
    if (clientWidth <= 0.0f || clientHeight <= 0.0f ||
        fieldMenuField_ >= static_cast<int>(fieldRects_.size())) {
        fieldMenuRect_ = RectF{};
        fieldMenuRows_.clear();
        return;
    }
    const RectF row = fieldRects_[static_cast<std::size_t>(fieldMenuField_)];
    const RectF valueRect = RectF::FromXYWH(
        row.left + kFormLabelWidth, row.top, std::max(40.0f, row.width() - kFormLabelWidth),
        row.height());
    fieldMenuScroll_ =
        std::clamp(fieldMenuScroll_, 0.0f, FieldMenuMaxScroll(fieldMenuValues_.size()));
    fieldMenuRect_ =
        FieldMenuRect(valueRect, fieldMenuValues_.size(), clientWidth, clientHeight);
    fieldMenuRows_ = FieldMenuRows(fieldMenuRect_, fieldMenuValues_.size(), fieldMenuScroll_);
}

void ToolchainDialog::clampFieldMenuScroll() {
    fieldMenuScroll_ =
        std::clamp(fieldMenuScroll_, 0.0f, FieldMenuMaxScroll(fieldMenuValues_.size()));
}

void ToolchainDialog::ensureFieldMenuCursorVisible() {
    if (fieldMenuValues_.empty()) {
        fieldMenuCursor_ = -1;
        return;
    }
    if (fieldMenuCursor_ < 0) fieldMenuCursor_ = 0;
    if (fieldMenuCursor_ >= static_cast<int>(fieldMenuValues_.size())) {
        fieldMenuCursor_ = static_cast<int>(fieldMenuValues_.size()) - 1;
    }
    const std::size_t visible = std::min(fieldMenuValues_.size(), kFieldMenuVisibleRows);
    const float viewport = static_cast<float>(visible) * kFieldMenuRowHeight;
    const float rowTop = static_cast<float>(fieldMenuCursor_) * kFieldMenuRowHeight;
    if (rowTop < fieldMenuScroll_) fieldMenuScroll_ = rowTop;
    if (rowTop + kFieldMenuRowHeight > fieldMenuScroll_ + viewport) {
        fieldMenuScroll_ = rowTop + kFieldMenuRowHeight - viewport;
    }
    clampFieldMenuScroll();
}

void ToolchainDialog::scrollFieldMenu(float deltaPixels) {
    if (!fieldMenuOpen_) return;
    fieldMenuScroll_ += deltaPixels;
    clampFieldMenuScroll();
    layoutFieldMenu();
    if (hwnd_ != nullptr) ::InvalidateRect(hwnd_, nullptr, FALSE);
}

bool ToolchainDialog::openFieldMenu(PresetField field) {
    if (!IsSelectPresetField(field)) return false;
    const FieldMenuModel model = buildFieldMenuModel(field);
    if (model.options.empty()) return false;
    commitActiveEdit();
    presetMenuOpen_ = false;
    fieldMenuOpen_ = true;
    fieldMenuField_ = static_cast<int>(field);
    fieldMenuValues_.clear();
    fieldMenuLabels_.clear();
    fieldMenuValues_.reserve(model.options.size());
    fieldMenuLabels_.reserve(model.options.size());
    for (const FieldMenuOption& option : model.options) {
        fieldMenuValues_.push_back(option.value);
        fieldMenuLabels_.push_back(option.label);
    }
    fieldMenuCurrent_ = model.current;
    fieldMenuCursor_ = model.current >= 0 ? model.current : 0;
    fieldMenuScroll_ = 0.0f;
    hoverFieldMenu_ = -1;
    focusField_ = static_cast<int>(field);
    flagsFocused_ = false;
    flagsSelectAll_ = false;
    layoutFieldMenu();
    ensureFieldMenuCursorVisible();
    layoutFieldMenu();
    if (hwnd_ != nullptr) ::InvalidateRect(hwnd_, nullptr, FALSE);
    return true;
}

void ToolchainDialog::closeFieldMenu() {
    fieldMenuOpen_ = false;
    fieldMenuField_ = kFocusFieldNone;
    fieldMenuRect_ = RectF{};
    fieldMenuRows_.clear();
    fieldMenuValues_.clear();
    fieldMenuLabels_.clear();
    fieldMenuCurrent_ = -1;
    fieldMenuCursor_ = -1;
    fieldMenuScroll_ = 0.0f;
    hoverFieldMenu_ = -1;
}

void ToolchainDialog::applyFieldMenuSelection(int index) {
    if (!fieldMenuOpen_ || index < 0 || index >= static_cast<int>(fieldMenuValues_.size())) {
        return;
    }
    const int fieldIndex = fieldMenuField_;
    const PresetField field = static_cast<PresetField>(fieldIndex);
    const std::string value = fieldMenuValues_[static_cast<std::size_t>(index)];
    const std::string label = fieldMenuLabels_[static_cast<std::size_t>(index)];
    closeFieldMenu();
    // Writes the preset field AND notifies the host through
    // onBuildPresetsChanged (setActivePresetField contract).
    setActivePresetField(field, value);
    focusField_ = fieldIndex;
    flagsFocused_ = false;
    statusMessage_ = std::string(PresetFieldLabel(field)) + ": " + label;
    if (hwnd_ != nullptr) ::InvalidateRect(hwnd_, nullptr, FALSE);
}

bool ToolchainDialog::handleFieldMenuKey(int key) {
    if (!fieldMenuOpen_) return false;
    switch (key) {
        case VK_UP:
            if (fieldMenuCursor_ > 0) --fieldMenuCursor_;
            ensureFieldMenuCursorVisible();
            layoutFieldMenu();
            if (hwnd_ != nullptr) ::InvalidateRect(hwnd_, nullptr, FALSE);
            return true;
        case VK_DOWN:
            if (fieldMenuCursor_ + 1 < static_cast<int>(fieldMenuValues_.size())) {
                ++fieldMenuCursor_;
            }
            ensureFieldMenuCursorVisible();
            layoutFieldMenu();
            if (hwnd_ != nullptr) ::InvalidateRect(hwnd_, nullptr, FALSE);
            return true;
        case VK_HOME:
            fieldMenuCursor_ = 0;
            ensureFieldMenuCursorVisible();
            layoutFieldMenu();
            return true;
        case VK_END:
            fieldMenuCursor_ = static_cast<int>(fieldMenuValues_.size()) - 1;
            ensureFieldMenuCursorVisible();
            layoutFieldMenu();
            return true;
        case VK_RETURN:
        case VK_SPACE:
            applyFieldMenuSelection(fieldMenuCursor_);
            return true;
        case VK_TAB: {
            const bool backward = (::GetKeyState(VK_SHIFT) & 0x8000) != 0;
            closeFieldMenu();
            moveFocusToPresetField(backward ? -1 : 1);
            return true;
        }
        default:
            return false;
    }
}

bool ToolchainDialog::clickFieldMenu(PointF point) {
    if (!fieldMenuOpen_) return false;
    if (fieldMenuRect_.contains(point)) {
        for (std::size_t index = 0; index < fieldMenuRows_.size(); ++index) {
            if (fieldMenuRows_[index].contains(point)) {
                applyFieldMenuSelection(static_cast<int>(index));
                return true;
            }
        }
        return true;  // popup chrome / scrollbar: consumed
    }
    // A click on the anchor cell again, or anywhere outside the popup, only
    // closes it and is consumed - it never reaches the control underneath.
    closeFieldMenu();
    layoutControls();
    if (hwnd_ != nullptr) ::InvalidateRect(hwnd_, nullptr, FALSE);
    return true;
}

void ToolchainDialog::drawFieldMenuOverlay(D2DContext& context) {
    if (!fieldMenuOpen_ || fieldMenuRows_.empty() || fonts_ == nullptr ||
        theme_ == nullptr) {
        return;
    }
    const Theme& theme = theme_->theme();
    const RectF shadow =
        RectF::FromXYWH(fieldMenuRect_.left + 4.0f, fieldMenuRect_.top + 5.0f,
                        fieldMenuRect_.width(), fieldMenuRect_.height());
    context.fillRoundedRect(shadow, 8.0f, theme.popupShadow);
    context.fillRoundedRect(fieldMenuRect_, 6.0f, theme.popupBackground);
    context.strokeRoundedRect(fieldMenuRect_, 6.0f, theme.focusRing, 1.0f);
    context.pushClip(fieldMenuRect_);
    for (std::size_t index = 0; index < fieldMenuRows_.size(); ++index) {
        const RectF row = fieldMenuRows_[index];
        if (row.bottom < fieldMenuRect_.top || row.top > fieldMenuRect_.bottom) continue;
        const bool hovered = hoverFieldMenu_ == static_cast<int>(index);
        const bool cursor = fieldMenuCursor_ == static_cast<int>(index);
        if (hovered || cursor) context.fillRoundedRect(row, 4.0f, theme.menuHoverBackground);
        if (index < fieldMenuLabels_.size()) {
            context.drawTextEllipsis(fieldMenuLabels_[index], fonts_->uiSmall(),
                                     RectF::FromXYWH(row.left + 8.0f, row.top,
                                                     row.width() - 26.0f, row.height()),
                                     theme.panelForeground, DWRITE_TEXT_ALIGNMENT_LEADING,
                                     DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        }
        if (fieldMenuCurrent_ == static_cast<int>(index)) {
            context.drawText("✓", fonts_->uiSmall(),
                             RectF::FromXYWH(row.right - 22.0f, row.top, 18.0f, row.height()),
                             theme.accent, DWRITE_TEXT_ALIGNMENT_CENTER,
                             DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true);
        }
    }
    context.popClip();
    // >8 options scroll instead of being dropped (same rule as the preset list).
    if (fieldMenuValues_.size() > kFieldMenuVisibleRows) {
        const float contentHeight =
            static_cast<float>(fieldMenuValues_.size()) * kFieldMenuRowHeight;
        const float viewport = fieldMenuRect_.height() - 6.0f;
        const RectF track = RectF::FromXYWH(fieldMenuRect_.right - 5.0f,
                                            fieldMenuRect_.top + 3.0f, 3.0f,
                                            std::max(8.0f, viewport));
        context.fillRoundedRect(track, 1.5f, WithAlpha(theme.scrollbarTrack, 0.7f));
        const float thumbHeight = std::max(14.0f, track.height() * viewport / contentHeight);
        const float maxScroll = std::max(1.0f, contentHeight - viewport);
        const float thumbTop =
            track.top + (track.height() - thumbHeight) *
                            std::clamp(fieldMenuScroll_ / maxScroll, 0.0f, 1.0f);
        context.fillRoundedRect(RectF::FromXYWH(track.left, thumbTop, track.width(), thumbHeight),
                                1.5f, theme.scrollbarThumb);
    }
}

void ToolchainDialog::handleMouseWheel(PointF point, int delta) {
    // v1.4.2 (TOOLCHAIN-R11-02 / BR-97): while a dropdown is open EVERY wheel
    // event is consumed; only the open menu itself scrolls, never the form,
    // cards or preset list underneath it.
    if (fieldMenuOpen_) {
        if (fieldMenuRect_.contains(point)) {
            scrollFieldMenu(-static_cast<float>(delta) / WHEEL_DELTA * kFieldMenuRowHeight);
        }
        return;
    }
    if (presetMenuOpen_) {
        if (presetMenuRect_.contains(point)) {
            scrollPresetMenu(-static_cast<float>(delta) / WHEEL_DELTA * kPresetMenuRowHeight);
        }
        return;
    }
    // v1.4.1 (PRESET-R10-02): scroll the clipped form when it overflows.
    if (formRect_.contains(point) && formContentHeight_ > formRect_.height() + 1.0f) {
        formScroll_ -= static_cast<float>(delta) / WHEEL_DELTA * kFormScrollStep;
        formScroll_ = std::clamp(formScroll_, 0.0f,
                                 std::max(0.0f, formContentHeight_ - formRect_.height()));
        layoutControls();
        if (hwnd_ != nullptr) ::InvalidateRect(hwnd_, nullptr, FALSE);
        return;
    }
    listScroll_ -= static_cast<float>(delta) / WHEEL_DELTA * 48.0f;
    layoutControls();
    if (hwnd_ != nullptr) ::InvalidateRect(hwnd_, nullptr, FALSE);
}

bool ToolchainDialog::handleEditCharacter(wchar_t character) {
    if (!flagsFocused_) return false;
    // v1.4.2 (UI-R11-01 / T3.1): buffer the high half of a surrogate pair; a
    // stray low half is dropped instead of being inserted as U+FFFD.
    if (IsHighSurrogate(character)) {
        pendingHighSurrogate_ = character;
        return true;
    }
    if (IsLowSurrogate(character)) {
        if (pendingHighSurrogate_ == 0) return false;
        const wchar_t pair[2] = {pendingHighSurrogate_, character};
        pendingHighSurrogate_ = 0;
        insertEditText(Utf16ToUtf8(std::wstring_view(pair, 2)));
        return true;
    }
    pendingHighSurrogate_ = 0;
    if (character < 0x20 || character == 0x7F) return false;
    std::string utf8;
    AppendUtf8(utf8, static_cast<char32_t>(character));
    insertEditText(utf8);
    return true;
}

bool ToolchainDialog::moveFocusToPresetField(int delta) {
    if (delta == 0) return false;
    const int count = static_cast<int>(PresetField::Count);
    if (count <= 0) return false;
    int next = -1;
    if (focusField_ < 0 || focusField_ >= count) {
        next = delta > 0 ? 0 : count - 1;
    } else {
        next = std::clamp(focusField_ + delta, 0, count - 1);
    }
    if (next == focusField_ && flagsFocused_ && delta != 0) {
        // Already editing the first/last text field: Tab is an explicit commit.
        commitActiveEdit();
        return true;
    }
    focusPresetField(next);
    return true;
}

bool ToolchainDialog::handleFormNavigationKey(int key) {
    // ---- Esc priority: field dropdown > preset dropdown > inline edit > cell.
    if (key == VK_ESCAPE) {
        if (fieldMenuOpen_) {
            closeFieldMenu();
            return true;
        }
        if (presetMenuOpen_) {
            presetMenuOpen_ = false;
            return true;
        }
        if (flagsFocused_) {
            cancelActiveEdit();  // discard the pending rename/field edit
            return true;
        }
        if (focusField_ >= 0 && focusField_ < static_cast<int>(PresetField::Count)) {
            // A keyboard-focused enum/ToolchainId cell is "selected" but not
            // being text-edited: Esc only leaves that cell, never the dialog.
            focusField_ = kFocusFieldNone;
            return true;
        }
        return false;  // nothing owns Esc: the caller closes the whole dialog
    }
    // ---- open dropdowns drive themselves and swallow every other key --------
    if (fieldMenuOpen_) {
        handleFieldMenuKey(key);
        return true;
    }
    if (presetMenuOpen_) {
        handlePresetMenuKey(key);
        return true;
    }
    // ---- text edit commit points (Tab / Enter) -------------------------------
    if (flagsFocused_) {
        if (key != VK_TAB && key != VK_RETURN) return false;
        // Tab/Enter are explicit commit points. v1.4.2 (BR-96): Tab now advances
        // to the NEXT field of the whole two-column grid - enum and ToolchainId
        // rows are no longer skipped, so all 7 `▼` cells are keyboard reachable.
        const bool renaming = focusField_ == kFocusRename;
        const int previousField = focusField_;
        const bool backward = (::GetKeyState(VK_SHIFT) & 0x8000) != 0;
        commitActiveEdit();  // resets focusField_, so advance from previousField
        if (!renaming && key == VK_TAB && previousField >= 0) {
            const int count = static_cast<int>(PresetField::Count);
            const int next = std::clamp(previousField + (backward ? -1 : 1), 0, count - 1);
            focusPresetField(next);
        }
        return true;
    }
    // ---- keyboard-focused `▼` cell: open / walk ------------------------------
    if (focusField_ >= 0 && focusField_ < static_cast<int>(PresetField::Count) &&
        IsSelectPresetField(static_cast<PresetField>(focusField_))) {
        const PresetField field = static_cast<PresetField>(focusField_);
        const bool alt = (::GetKeyState(VK_MENU) & 0x8000) != 0;
        const bool backward = (::GetKeyState(VK_SHIFT) & 0x8000) != 0;
        if (key == VK_SPACE || key == VK_RETURN || (alt && key == VK_DOWN)) {
            openFieldMenu(field);
            return true;
        }
        if (key == VK_UP || key == VK_DOWN) {
            moveFocusToPresetField(key == VK_UP ? -1 : 1);
            return true;
        }
        if (key == VK_TAB) {
            moveFocusToPresetField(backward ? -1 : 1);
            return true;
        }
    }
    if (key == VK_TAB) {
        // Tab enters the form at its FIRST cell (C 标准); the whole 17-field
        // grid, including the 7 dropdown cells, is reachable from there.
        focusPresetField(static_cast<int>(PresetField::CStandard));
        return true;
    }
    return false;
}

void ToolchainDialog::drawPresetForm(D2DContext& context) {
    if (fonts_ == nullptr || theme_ == nullptr) return;
    const Theme& theme = theme_->theme();
    context.fillRoundedRect(formRect_, 6.0f, theme.panelBackground);
    context.strokeRoundedRect(formRect_, 6.0f, theme.panelBorder, 1.0f);
    // v1.4.1 (PRESET-R10-02): clip the 17-field grid to the form viewport so a
    // short window never paints fields over the header or the action row.
    context.pushClip(formRect_);
    const int fieldCount = static_cast<int>(PresetField::Count);
    for (int index = 0; index < fieldCount; ++index) {
        if (static_cast<std::size_t>(index) >= fieldRects_.size()) break;
        const RectF row = fieldRects_[static_cast<std::size_t>(index)];
        if (row.bottom < formRect_.top || row.top > formRect_.bottom) continue;
        const PresetField field = static_cast<PresetField>(index);
        const bool isEnum =
            IsEnumPresetField(field) || field == PresetField::ToolchainId;
        context.drawText(PresetFieldLabel(field), fonts_->uiSmall(),
                         RectF::FromXYWH(row.left + 4.0f, row.top, kFormLabelWidth,
                                         row.height()),
                         theme.panelMutedForeground, DWRITE_TEXT_ALIGNMENT_LEADING,
                         DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true);
        const RectF valueRect = RectF::FromXYWH(row.left + kFormLabelWidth, row.top,
                                                std::max(40.0f, row.width() - kFormLabelWidth),
                                                row.height());
        const bool focused =
            focusField_ == index && (flagsFocused_ || isEnum);  // keyboard focus ring
        const bool hovered = hoverField_ == index;
        context.fillRoundedRect(valueRect, 4.0f,
                                isEnum ? theme.controlBackground
                                       : (focused ? theme.surfaceRaised
                                                  : theme.controlBackground));
        context.strokeRoundedRect(valueRect, 4.0f,
                                  focused ? theme.focusRing
                                          : (hovered ? theme.controlHoverBackground
                                                     : theme.controlBorder),
                                  1.0f);
        std::string value;
        bool placeholder = false;
        if (field == PresetField::ToolchainId) {
            const std::string stored = activePresetField(field);
            value = toolchainDisplayName(stored);
            placeholder = stored.empty();
        } else if (focused && !isEnum) {
            // Live edit buffer: shows spaces / quotes / intermediate tokens the
            // canonical JoinFlagText() view would hide mid-keystroke.
            value = customFlags_;
            placeholder = value.empty();
        } else {
            value = activePresetField(field);
            placeholder = value.empty();
        }
        if (focused && flagsSelectAll_ && !isEnum && !value.empty()) {
            context.fillRoundedRect(
                RectF::FromXYWH(valueRect.left + 4.0f, valueRect.top + 3.0f,
                                valueRect.width() - 10.0f, valueRect.height() - 6.0f),
                3.0f, WithAlpha(theme.accent, 0.35f));
        }
        const D2D1_COLOR_F textColor =
            placeholder ? theme.panelMutedForeground : theme.panelForeground;
        // v1.4.2 (TOOLCHAIN-R11-02 / BR-97): single source of truth for the
        // painted text; keeps "跟随活动工具链  ▼" for an empty ToolchainId.
        const std::string shown = presetFieldShownText(field);
        context.drawTextEllipsis(shown, fonts_->uiSmall(),
                                 RectF::FromXYWH(valueRect.left + 8.0f, valueRect.top,
                                                 valueRect.width() - 14.0f, valueRect.height()),
                                 textColor, DWRITE_TEXT_ALIGNMENT_LEADING,
                                 DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        if (focused && !isEnum && !flagsSelectAll_) {
            const std::wstring prefix = Utf8ToWide(
                customFlags_.substr(0, std::min(flagsCaret_, customFlags_.size())));
            const float caretX =
                valueRect.left + 8.0f + fonts_->measureWidth(prefix, fonts_->uiSmall());
            context.drawLine({caretX, valueRect.top + 4.0f},
                             {caretX, valueRect.bottom - 4.0f}, theme.code.caret, 1.3f);
            if (!composition_.empty()) {
                context.drawText(composition_, fonts_->uiSmall(),
                                 RectF::FromXYWH(caretX, valueRect.top,
                                                 std::max(10.0f, valueRect.right - caretX - 6.0f),
                                                 valueRect.height()),
                                 theme.panelForeground, DWRITE_TEXT_ALIGNMENT_LEADING,
                                 DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, false);
            }
        }
    }
    context.popClip();
    // Vertical scrollbar: the 17-field two-column grid can be taller than the
    // viewport on a short dialog (the reported "fields run under the header").
    if (formContentHeight_ > formRect_.height() + 1.0f) {
        context.fillRoundedRect(formTrack_, 2.0f, WithAlpha(theme.scrollbarTrack, 0.7f));
        const float thumbHeight = std::max(
            18.0f, formTrack_.height() * formRect_.height() / formContentHeight_);
        const float maxScroll = std::max(1.0f, formContentHeight_ - formRect_.height());
        const float thumbTop =
            formTrack_.top + (formTrack_.height() - thumbHeight) *
                                 std::clamp(formScroll_ / maxScroll, 0.0f, 1.0f);
        context.fillRoundedRect(
            RectF::FromXYWH(formTrack_.left, thumbTop, formTrack_.width(), thumbHeight), 2.0f,
            theme.scrollbarThumb);
    }
}


void ToolchainDialog::handleClick(PointF point) {
    // Popup-first hit arbitration. A field dropdown is the topmost overlay, then
    // the preset dropdown: while either is open EVERY click is consumed (select
    // item / close / swallow the outside click) so it can never leak into a
    // button or a text field underneath.
    if (clickFieldMenu(point)) return;
    if (clickPresetBar(point)) return;
    if (clickPresetForm(point)) return;
    // Anywhere else is a blur: commit the pending edit before the new action.
    commitActiveEdit();
    presetMenuOpen_ = false;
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
                commitActiveEdit();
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

void ToolchainDialog::beginPresetRename() {
    const BuildPreset* active = activePreset();
    if (active == nullptr) return;
    commitActiveEdit();
    presetMenuOpen_ = false;
    closeFieldMenu();
    focusField_ = kFocusRename;
    flagsFocused_ = true;
    flagsSelectAll_ = true;
    customFlags_ = active->name;
    editOriginal_ = customFlags_;
    flagsCaret_ = customFlags_.size();
    inputRect_ = presetComboRect_;
    statusMessage_ = "输入新的预设名称，回车确认";
    if (hwnd_ != nullptr) ::InvalidateRect(hwnd_, nullptr, FALSE);
}

bool ToolchainDialog::clickPresetBar(PointF point) {
    if (presetMenuOpen_) {
        // Option A: an item row inside the popup selects + closes it.
        if (presetMenuRect_.contains(point)) {
            const std::size_t count = std::min(presetMenuRows_.size(), presets_.size());
            for (std::size_t index = 0; index < count; ++index) {
                if (presetMenuRows_[index].contains(point)) {
                    selectBuildPreset(presets_[index].id);
                    return true;
                }
            }
            return true;  // click on the popup chrome/scrollbar: consumed
        }
        // Option B: a second click on the combo CLOSES it (v1.4.0 toggled it
        // back to true -> the dropdown could never be dismissed) and returns
        // true so it does not re-open / fall through.
        if (presetComboRect_.contains(point)) {
            presetMenuOpen_ = false;
            layoutControls();
            if (hwnd_ != nullptr) ::InvalidateRect(hwnd_, nullptr, FALSE);
            return true;
        }
        // Option C: any click outside the popup closes it AND is consumed
        // (popup-first) - it must not activate the button/field underneath.
        presetMenuOpen_ = false;
        layoutControls();
        if (hwnd_ != nullptr) ::InvalidateRect(hwnd_, nullptr, FALSE);
        return true;
    }
    if (presetComboRect_.contains(point)) {
        commitActiveEdit();
        presetMenuOpen_ = true;
        // Keyboard cursor starts on the active preset so Up/Down/Enter is useful
        // immediately; scroll it into view for >8 presets.
        presetMenuCursor_ = 0;
        for (std::size_t index = 0; index < presets_.size(); ++index) {
            if (presets_[index].id == activePresetId()) {
                presetMenuCursor_ = static_cast<int>(index);
                break;
            }
        }
        ensurePresetMenuCursorVisible();
        layoutControls();
        if (hwnd_ != nullptr) ::InvalidateRect(hwnd_, nullptr, FALSE);
        return true;
    }
    for (const ButtonRect& button : presetButtons_) {
        if (!button.rect.contains(point)) continue;
        switch (button.id) {
            case kBtnPresetNew:
                newBuildPreset();
                break;
            case kBtnPresetClone:
                cloneActiveBuildPreset();
                break;
            case kBtnPresetRename:
                beginPresetRename();
                break;
            case kBtnPresetDelete:
                if (!deleteActiveBuildPreset()) {
                    statusMessage_ = "至少保留一个预设，无法删除";
                }
                break;
            default:
                break;
        }
        layoutControls();
        if (hwnd_ != nullptr) ::InvalidateRect(hwnd_, nullptr, FALSE);
        return true;
    }
    return presetBarRect_.contains(point);
}

bool ToolchainDialog::clickPresetForm(PointF point) {
    if (!formRect_.contains(point)) return false;
    for (std::size_t index = 0; index < fieldRects_.size(); ++index) {
        if (!fieldRects_[index].contains(point)) continue;
        const PresetField field = static_cast<PresetField>(static_cast<int>(index));
        // v1.4.2 (TOOLCHAIN-R11-01 / BR-96): every `▼` cell (6 enum fields +
        // ToolchainId) opens a real anchored dropdown instead of blindly
        // cycling to the next value.
        if (IsSelectPresetField(field)) {
            focusPresetField(static_cast<int>(index));  // commits the previous field
            openFieldMenu(field);
            return true;
        }
        focusPresetField(static_cast<int>(index));  // commits the previous field
        // Place the caret nearest the click.
        const RectF valueRect = RectF::FromXYWH(
            fieldRects_[index].left + kFormLabelWidth, fieldRects_[index].top,
            std::max(40.0f, fieldRects_[index].width() - kFormLabelWidth),
            fieldRects_[index].height());
        const float textLeft = valueRect.left + 8.0f;
        std::size_t offset = 0;
        std::size_t best = 0;
        float bestDistance = 1.0e9f;
        while (true) {
            const std::wstring prefix = Utf8ToWide(customFlags_.substr(0, offset));
            const float distance =
                std::fabs(textLeft + (fonts_ != nullptr
                                          ? fonts_->measureWidth(prefix, fonts_->uiSmall())
                                          : 0.0f) -
                          point.x);
            if (distance < bestDistance) {
                bestDistance = distance;
                best = offset;
            }
            if (offset >= customFlags_.size()) break;
            offset = NextUtf8(customFlags_, offset);
        }
        flagsCaret_ = best;
        if (hwnd_ != nullptr) ::InvalidateRect(hwnd_, nullptr, FALSE);
        return true;
    }
    // Clicks inside the form panel but outside a value row still blur the edit.
    commitActiveEdit();
    return true;  // clicks inside the form panel never fall through
}

void ToolchainDialog::cyclePresetField(PresetField field, int delta) {
    cycleActivePresetField(field, delta);
}

// ---- v1.4.1 popup scroll / keyboard (PRESET-R10-01) ------------------------
void ToolchainDialog::clampPresetMenuScroll() {
    if (presets_.empty()) {
        presetMenuScroll_ = 0.0f;
        return;
    }
    const std::size_t visible = std::min(presets_.size(), kPresetMenuVisibleRows);
    const float menuHeight = static_cast<float>(visible) * kPresetMenuRowHeight + 6.0f;
    const float contentHeight =
        static_cast<float>(presets_.size()) * kPresetMenuRowHeight + 6.0f;
    presetMenuScroll_ =
        std::clamp(presetMenuScroll_, 0.0f, std::max(0.0f, contentHeight - menuHeight));
}

void ToolchainDialog::ensurePresetMenuCursorVisible() {
    if (presets_.empty()) return;
    if (presetMenuCursor_ < 0) presetMenuCursor_ = 0;
    if (presetMenuCursor_ >= static_cast<int>(presets_.size())) {
        presetMenuCursor_ = static_cast<int>(presets_.size()) - 1;
    }
    const std::size_t visible = std::min(presets_.size(), kPresetMenuVisibleRows);
    const float viewport = static_cast<float>(visible) * kPresetMenuRowHeight;
    const float rowTop = static_cast<float>(presetMenuCursor_) * kPresetMenuRowHeight;
    if (rowTop < presetMenuScroll_) presetMenuScroll_ = rowTop;
    if (rowTop + kPresetMenuRowHeight > presetMenuScroll_ + viewport) {
        presetMenuScroll_ = rowTop + kPresetMenuRowHeight - viewport;
    }
    clampPresetMenuScroll();
}

void ToolchainDialog::scrollPresetMenu(float deltaPixels) {
    presetMenuScroll_ += deltaPixels;
    clampPresetMenuScroll();
    layoutControls();
    if (hwnd_ != nullptr) ::InvalidateRect(hwnd_, nullptr, FALSE);
}

bool ToolchainDialog::handlePresetMenuKey(int key) {
    if (!presetMenuOpen_) return false;
    switch (key) {
        case VK_UP:
            if (presetMenuCursor_ > 0) --presetMenuCursor_;
            ensurePresetMenuCursorVisible();
            layoutControls();
            if (hwnd_ != nullptr) ::InvalidateRect(hwnd_, nullptr, FALSE);
            return true;
        case VK_DOWN:
            if (presetMenuCursor_ + 1 < static_cast<int>(presets_.size())) {
                ++presetMenuCursor_;
            }
            ensurePresetMenuCursorVisible();
            layoutControls();
            if (hwnd_ != nullptr) ::InvalidateRect(hwnd_, nullptr, FALSE);
            return true;
        case VK_RETURN:
            if (presetMenuCursor_ >= 0 &&
                presetMenuCursor_ < static_cast<int>(presets_.size())) {
                selectBuildPreset(presets_[static_cast<std::size_t>(presetMenuCursor_)].id);
            }
            presetMenuOpen_ = false;
            layoutControls();
            if (hwnd_ != nullptr) ::InvalidateRect(hwnd_, nullptr, FALSE);
            return true;
        default:
            return false;
    }
}

// ---- v1.4.1 headless test seams -------------------------------------------
void ToolchainDialog::setPresetMenuOpenForTest(bool open) {
    closeFieldMenu();  // the two overlays are mutually exclusive
    presetMenuOpen_ = open && !presets_.empty();
    if (!presetMenuOpen_) {
        presetMenuScroll_ = 0.0f;
        layoutControls();
        refreshTestLayout();
        return;
    }
    presetMenuScroll_ = 0.0f;
    presetMenuCursor_ = 0;
    for (std::size_t index = 0; index < presets_.size(); ++index) {
        if (presets_[index].id == activePresetId()) {
            presetMenuCursor_ = static_cast<int>(index);
            break;
        }
    }
    ensurePresetMenuCursorVisible();
    layoutControls();
    refreshTestLayout();
}

void ToolchainDialog::scrollPresetMenuForTest(float deltaPixels) {
    scrollPresetMenu(deltaPixels);
    refreshTestLayout();
}

bool ToolchainDialog::clickPresetBarForTest(PointF point) {
    const bool handled = clickPresetBar(point);
    refreshTestLayout();  // refresh geometry even when there is no window
    return handled;
}

void ToolchainDialog::focusPresetFieldForTest(int field) { focusPresetField(field); }

bool ToolchainDialog::typeEditCharacterForTest(wchar_t character) {
    // v1.4.2 (UI-R11-01 / T3.1): surrogate halves arrive as two WM_CHAR messages;
    // the seam follows the exact same buffering as the real message path.
    return handleEditCharacter(character);
}

// ---- v1.4.2 (BR-96 / BR-97) field dropdown + wheel headless seams ----------
void ToolchainDialog::setFieldMenuOpenForTest(PresetField field, bool open) {
    if (open) {
        openFieldMenu(field);
    } else {
        closeFieldMenu();
    }
    if (fieldMenuOpen_) {
        ensureFieldMenuCursorVisible();
        layoutFieldMenu();
    }
}

bool ToolchainDialog::clickPresetFormForTest(PointF point) {
    const bool handled = clickPresetForm(point);
    refreshTestLayout();
    return handled;
}

void ToolchainDialog::clickForTest(PointF point) {
    handleClick(point);
    refreshTestLayout();
}

bool ToolchainDialog::fieldMenuKeyForTest(int key) { return handleFieldMenuKey(key); }

bool ToolchainDialog::formNavigationKeyForTest(int key) {
    const bool handled = handleFormNavigationKey(key);
    refreshTestLayout();
    return handled;
}

void ToolchainDialog::mouseWheelForTest(PointF point, int delta) {
    handleMouseWheel(point, delta);
    refreshTestLayout();
}

std::string ToolchainDialog::presetFieldShownTextForTest(PresetField field) const {
    return presetFieldShownText(field);
}

RectF ToolchainDialog::presetFieldValueRectForTest(PresetField field) const {
    const int index = static_cast<int>(field);
    if (index < 0 || index >= static_cast<int>(fieldRects_.size())) return RectF{};
    const RectF row = fieldRects_[static_cast<std::size_t>(index)];
    return RectF::FromXYWH(row.left + kFormLabelWidth, row.top,
                           std::max(40.0f, row.width() - kFormLabelWidth), row.height());
}

bool ToolchainDialog::handleEditCharacterForTest(wchar_t character) {
    return handleEditCharacter(character);
}

void ToolchainDialog::commitEditForTest() { commitActiveEdit(); }

void ToolchainDialog::cancelEditForTest() { cancelActiveEdit(); }

void ToolchainDialog::beginPresetRenameForTest() { beginPresetRename(); }

std::string ToolchainDialog::presetComboTextForTest() const {
    return presetComboDisplayText();
}

void ToolchainDialog::openPresetMenuForCapture() {
    if (presets_.empty()) return;
    commitActiveEdit();
    closeFieldMenu();  // the two overlays are mutually exclusive
    presetMenuOpen_ = true;
    presetMenuScroll_ = 0.0f;
    presetMenuCursor_ = 0;
    for (std::size_t index = 0; index < presets_.size(); ++index) {
        if (presets_[index].id == activePresetId()) {
            presetMenuCursor_ = static_cast<int>(index);
            break;
        }
    }
    ensurePresetMenuCursorVisible();
    layoutControls();
    if (hwnd_ != nullptr) ::InvalidateRect(hwnd_, nullptr, FALSE);
}

// v1.4.2 (RAC-87) screenshot helper: open a real `▼` field dropdown after the
// host has shown the dialog so `--open-toolchain-field-menu` can capture the
// anchored top-layer list (no synthetic click). Defaults to "优化等级".
void ToolchainDialog::openFieldMenuForCapture() {
    openFieldMenuForCapture(static_cast<int>(PresetField::Optimization));
}

void ToolchainDialog::openFieldMenuForCapture(int fieldIndex) {
    if (fieldIndex < 0 || fieldIndex >= static_cast<int>(PresetField::Count)) return;
    const PresetField field = static_cast<PresetField>(fieldIndex);
    if (!IsSelectPresetField(field)) return;
    // `show()` already laid the dialog out in WM_CREATE; re-run it so the anchor
    // cell is current (DPI / resize) before the popup is anchored to it.
    if (hwnd_ != nullptr) layoutControls();
    if (!openFieldMenu(field)) return;  // cursor starts on the stored ✓ item
    ensureFieldMenuCursorVisible();
    layoutFieldMenu();
    if (hwnd_ != nullptr) ::InvalidateRect(hwnd_, nullptr, FALSE);
}

bool ToolchainDialog::clipboardActionForTest(int key) {
    return handleClipboardShortcut(key);
}

bool ToolchainDialog::presetMenuKeyForTest(int key) { return handlePresetMenuKey(key); }

void ToolchainDialog::updateHoverForTest(PointF point) { updateHoverState(point); }

// v1.4.1 (PRESET-R10-01): hover arbitration. While a dropdown is open it masks
// the whole dialog: every underlying hover (action buttons, form fields, preset
// buttons, toolchain cards, combo) is cleared so the menu and the control below
// it can never be highlighted at the same time. v1.4.2 (BR-96) extends the same
// rule to the anchored per-field dropdown.
void ToolchainDialog::updateHoverState(PointF point) {
    if (fieldMenuOpen_) {
        int menuRow = -1;
        if (fieldMenuRect_.contains(point)) {
            for (std::size_t index = 0; index < fieldMenuRows_.size(); ++index) {
                if (fieldMenuRows_[index].contains(point)) {
                    menuRow = static_cast<int>(index);
                    break;
                }
            }
        }
        const bool changed = hoverButton_ != -1 || hoverCard_ != -1 || hoverField_ != -1 ||
                             hoverPresetButton_ != -1 || hoverPresetCombo_ || hoverInput_ ||
                             hoverPresetMenu_ != -1 || hoverFieldMenu_ != menuRow;
        hoverButton_ = -1;
        hoverCard_ = -1;
        hoverField_ = -1;
        hoverPresetButton_ = -1;
        hoverPresetCombo_ = false;
        hoverInput_ = false;
        hoverPresetMenu_ = -1;
        hoverFieldMenu_ = menuRow;
        if (menuRow >= 0) fieldMenuCursor_ = menuRow;
        if (changed && hwnd_ != nullptr) ::InvalidateRect(hwnd_, nullptr, FALSE);
        return;
    }
    if (presetMenuOpen_) {
        int menuRow = -1;
        if (presetMenuRect_.contains(point)) {
            const std::size_t count = std::min(presetMenuRows_.size(), presets_.size());
            for (std::size_t index = 0; index < count; ++index) {
                if (presetMenuRows_[index].contains(point)) {
                    menuRow = static_cast<int>(index);
                    break;
                }
            }
        }
        const bool changed = hoverButton_ != -1 || hoverCard_ != -1 || hoverField_ != -1 ||
                             hoverPresetButton_ != -1 || hoverPresetCombo_ || hoverInput_ ||
                             hoverPresetMenu_ != menuRow || hoverFieldMenu_ != -1;
        hoverButton_ = -1;
        hoverCard_ = -1;
        hoverField_ = -1;
        hoverPresetButton_ = -1;
        hoverPresetCombo_ = false;
        hoverInput_ = false;
        hoverFieldMenu_ = -1;
        hoverPresetMenu_ = menuRow;
        if (menuRow >= 0) presetMenuCursor_ = menuRow;
        if (changed && hwnd_ != nullptr) ::InvalidateRect(hwnd_, nullptr, FALSE);
        return;
    }
    if (hoverFieldMenu_ != -1) {
        hoverFieldMenu_ = -1;
        if (hwnd_ != nullptr) ::InvalidateRect(hwnd_, nullptr, FALSE);
    }
    int hoverButton = -1;
    for (const auto& button : buttons_) {
        if (button.rect.contains(point)) hoverButton = button.id;
    }
    if (hoverButton == -1) {
        const RectF headerRefresh =
            RectF::FromXYWH(headerRect_.right - 92.0f, headerRect_.top + 8.0f, 92.0f, 24.0f);
        if (headerRefresh.contains(point)) hoverButton = kBtnRefresh;
    }
    int hoverPresetButton = -1;
    for (const ButtonRect& button : presetButtons_) {
        if (button.rect.contains(point)) hoverPresetButton = button.id;
    }
    const bool hoverPresetCombo = presetComboRect_.contains(point);
    int hoverField = -1;
    for (std::size_t index = 0; index < fieldRects_.size(); ++index) {
        if (fieldRects_[index].contains(point)) hoverField = static_cast<int>(index);
    }
    int hoverCard = -1;
    for (const auto& card : cards_) {
        if (card.rect.contains(point)) {
            hoverCard = static_cast<int>(card.index);
            break;
        }
    }
    const bool hoverInput = inputRect_.contains(point);
    if (hoverButton != hoverButton_ || hoverCard != hoverCard_ ||
        hoverInput != hoverInput_) {
        hoverButton_ = hoverButton;
        hoverCard_ = hoverCard;
        hoverInput_ = hoverInput;
        if (hwnd_ != nullptr) ::InvalidateRect(hwnd_, nullptr, FALSE);
    }
    if (hoverPresetButton != hoverPresetButton_ || hoverPresetCombo != hoverPresetCombo_ ||
        hoverField != hoverField_) {
        hoverPresetButton_ = hoverPresetButton;
        hoverPresetCombo_ = hoverPresetCombo;
        hoverField_ = hoverField;
        if (hwnd_ != nullptr) ::InvalidateRect(hwnd_, nullptr, FALSE);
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
            updateHoverState(point);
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
            POINT cursorPoint{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
            ::ScreenToClient(hwnd, &cursorPoint);
            const PointF wheelPoint{static_cast<float>(cursorPoint.x) / scale_,
                                    static_cast<float>(cursorPoint.y) / scale_};
            // v1.4.2 (TOOLCHAIN-R11-02 / BR-97): a single arbitration point.
            // Any open dropdown consumes the event so the form / cards / preset
            // list underneath can never scroll while a menu is up.
            handleMouseWheel(wheelPoint, delta);
            return 0;
        }
        case WM_KEYDOWN: {
            const int key = static_cast<int>(wParam);
            const bool ctrl = (::GetKeyState(VK_CONTROL) & 0x8000) != 0;
            // v1.4.2 (BR-96): Esc priority, open-dropdown driving, Tab traversal
            // and `▼`-cell keyboard activation are shared with the headless
            // seam (handleFormNavigationKey) so tests exercise the exact path.
            if (handleFormNavigationKey(key)) {
                ::InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }
            if (key == VK_ESCAPE) {
                // Nothing in the dialog owns Esc: close the window.
                commitActiveEdit();
                close();
                if (delegate_.onClosed) delegate_.onClosed();
                return 0;
            }
            if (flagsFocused_) {
                // v1.4.1 (PRESET-R10-02): Win32 UTF-16 clipboard hotkeys.
                if (ctrl && handleClipboardShortcut(key)) {
                    ::InvalidateRect(hwnd, nullptr, FALSE);
                    return 0;
                }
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
                        notifyLiveEditChanged();
                        ::InvalidateRect(hwnd, nullptr, FALSE);
                        return 0;
                    case VK_DELETE:
                        if (flagsSelectAll_) {
                            // Select-all + Delete clears the whole field.
                            customFlags_.clear();
                            flagsCaret_ = 0;
                            flagsSelectAll_ = false;
                        } else if (flagsCaret_ < customFlags_.size()) {
                            const std::size_t next = NextUtf8(customFlags_, flagsCaret_);
                            customFlags_.erase(flagsCaret_, next - flagsCaret_);
                        }
                        notifyLiveEditChanged();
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
            return 0;
        }
        case WM_CHAR: {
            // v1.4.2 (UI-R11-01 / T3.1): surrogate-safe insertion shared with
            // the headless seam. A high half is buffered until its low half, so
            // emoji / CJK extension-B characters are never split into U+FFFD.
            if (handleEditCharacter(static_cast<wchar_t>(wParam))) {
                ::InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        }
        case WM_IME_STARTCOMPOSITION: {
            composition_.clear();
            pendingHighSurrogate_ = 0;
            HIMC context = ::ImmGetContext(hwnd);
            if (context != nullptr) {
                COMPOSITIONFORM form{};
                form.dwStyle = CFS_POINT;
                const std::wstring prefix = Utf8ToWide(customFlags_.substr(
                    0, std::min(flagsCaret_, customFlags_.size())));
                // v1.4.1 (PRESET-R10-02): anchor the IME at the editable text
                // column (inputRect_.left + label width + 8) instead of the label
                // text; the inline rename editor uses its own 10 DIP inset.
                const float anchorX =
                    focusField_ == kFocusRename ? inputRect_.left + 10.0f
                                                : inputRect_.left + kFormLabelWidth + 8.0f;
                form.ptCurrentPos.x = static_cast<LONG>(
                    (anchorX + (fonts_ != nullptr
                                    ? fonts_->measureWidth(prefix, fonts_->uiSmall())
                                    : 0.0f)) *
                    scale_);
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
                    pendingHighSurrogate_ = 0;
                    const LONG bytes = ::ImmGetCompositionStringW(context, GCS_RESULTSTR, nullptr, 0);
                    if (bytes > 0) {
                        std::wstring wide(static_cast<std::size_t>(bytes) / sizeof(wchar_t), L'\0');
                        ::ImmGetCompositionStringW(context, GCS_RESULTSTR, wide.data(),
                                                   static_cast<DWORD>(bytes));
                        insertEditText(Utf16ToUtf8(wide));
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
            pendingHighSurrogate_ = 0;
            return 0;
        case WM_CLOSE:
            // v1.4.1 (PRESET-R10-02): closing the dialog is an explicit commit.
            commitActiveEdit();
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
