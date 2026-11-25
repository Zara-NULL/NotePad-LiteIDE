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
    syncLegacyFlagsFromActivePreset();
    if (focusField_ >= 0) focusPresetField(focusField_);
    layoutControls();
    if (hwnd_ != nullptr) ::InvalidateRect(hwnd_, nullptr, FALSE);
}

bool ToolchainDialog::selectBuildPreset(const std::string& id) {
    const bool exists = std::any_of(presets_.begin(), presets_.end(),
                                    [&id](const BuildPreset& preset) { return preset.id == id; });
    if (!exists) return false;
    const bool changed = id != activePresetId();
    activePresetId_ = id;  // ONLY the selection changes (BUILD-R9-01)
    presetMenuOpen_ = false;
    flagsFocused_ = false;
    focusField_ = kFocusFieldNone;
    syncLegacyFlagsFromActivePreset();
    if (hwnd_ != nullptr) ::InvalidateRect(hwnd_, nullptr, FALSE);
    if (changed) notifyPresetsChanged();
    return changed;
}

std::string ToolchainDialog::cloneActiveBuildPreset() {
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
    syncLegacyFlagsFromActivePreset();
    notifyPresetsChanged();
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

void ToolchainDialog::notifyPresetsChanged() {
    layoutControls();
    if (hwnd_ != nullptr) ::InvalidateRect(hwnd_, nullptr, FALSE);
    if (delegate_.onBuildPresetsChanged) {
        delegate_.onBuildPresetsChanged(presets_, activePresetId());
    }
}

void ToolchainDialog::focusPresetField(int field) {
    if (field < 0 || field >= static_cast<int>(PresetField::Count)) {
        focusField_ = kFocusFieldNone;
        flagsFocused_ = false;
        return;
    }
    focusField_ = field;
    flagsFocused_ = true;
    flagsSelectAll_ = false;
    customFlags_ = activePresetField(static_cast<PresetField>(field));
    flagsCaret_ = customFlags_.size();
    if (field < static_cast<int>(fieldRects_.size())) {
        inputRect_ = fieldRects_[static_cast<std::size_t>(field)];
    }
    if (hwnd_ != nullptr) ::InvalidateRect(hwnd_, nullptr, FALSE);
}

void ToolchainDialog::applyEditBufferToField() {
    if (!flagsFocused_) return;
    if (focusField_ == kFocusRename) return;  // committed on Tab/Enter/click-away
    if (focusField_ < 0 || focusField_ >= static_cast<int>(PresetField::Count)) return;
    setActivePresetField(static_cast<PresetField>(focusField_), customFlags_);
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
    const float width = static_cast<float>(client.right - client.left) / scale_;
    const float height = static_cast<float>(client.bottom - client.top) / scale_;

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
    float formHeight = static_cast<float>(formRows) * kFormRowHeight + 8.0f;
    RectF form = RectF::FromXYWH(kPadding, presetBarRect_.top - 6.0f - formHeight,
                                 std::max(80.0f, width - kPadding * 2.0f), formHeight);
    // Never let the form collide with the header on a very small window.
    const float minimumListHeight = 96.0f;
    const float available = presetBarRect_.top - 6.0f - (headerRect_.bottom + 4.0f) -
                            minimumListHeight - 8.0f;
    if (available < formHeight) {
        formHeight = std::max(72.0f, available);
        form = RectF::FromXYWH(kPadding, presetBarRect_.top - 6.0f - formHeight,
                               std::max(80.0f, width - kPadding * 2.0f), formHeight);
    }
    formRect_ = form;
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
    // Preset dropdown menu rows (only while open).
    presetMenuRows_.clear();
    presetMenuRect_ = RectF{};
    if (presetMenuOpen_ && !presets_.empty()) {
        const std::size_t visibleCount = std::min<std::size_t>(presets_.size(), 8);
        presetMenuRect_ = RectF::FromXYWH(
            presetComboRect_.left, presetComboRect_.bottom + 2.0f, 240.0f,
            static_cast<float>(visibleCount) * 24.0f + 6.0f);
        for (std::size_t index = 0; index < visibleCount; ++index) {
            presetMenuRows_.push_back(RectF::FromXYWH(
                presetMenuRect_.left + 3.0f, presetMenuRect_.top + 3.0f +
                                                 static_cast<float>(index) * 24.0f,
                presetMenuRect_.width() - 6.0f, 24.0f));
        }
    }
    // Two-column field grid: row = index / 2, column = index % 2.
    fieldRects_.assign(static_cast<std::size_t>(fieldCount), RectF{});
    const float columnGap = 14.0f;
    const float columnWidth = std::max(60.0f, (formRect_.width() - columnGap - 8.0f) * 0.5f);
    for (int index = 0; index < fieldCount; ++index) {
        const int row = index / 2;
        const int column = index % 2;
        fieldRects_[static_cast<std::size_t>(index)] = RectF::FromXYWH(
            formRect_.left + 4.0f + static_cast<float>(column) * (columnWidth + columnGap),
            formRect_.top + 4.0f + static_cast<float>(row) * kFormRowHeight,
            columnWidth, kFormRowHeight - 2.0f);
    }
    if (focusField_ >= 0 && focusField_ < static_cast<int>(fieldRects_.size())) {
        inputRect_ = fieldRects_[static_cast<std::size_t>(focusField_)];
    }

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

    if (!ctx.endDraw()) ::InvalidateRect(hwnd_, nullptr, FALSE);
}

void ToolchainDialog::drawPresetBar(D2DContext& context) {
    if (fonts_ == nullptr || theme_ == nullptr) return;
    const Theme& theme = theme_->theme();
    const BuildPreset* active = activePreset();
    const std::string comboText = active != nullptr ? "预设: " + active->name + "  ▼"
                                                    : std::string("预设: (无)  ▼");
    context.fillRoundedRect(presetComboRect_, 5.0f, theme.controlBackground);
    context.strokeRoundedRect(presetComboRect_, 5.0f,
                              (hoverPresetCombo_ || presetMenuOpen_) ? theme.focusRing
                                                                     : theme.controlBorder,
                              1.0f);
    context.drawTextEllipsis(comboText, fonts_->uiSmall(),
                             RectF::FromXYWH(presetComboRect_.left + 10.0f, presetComboRect_.top,
                                             presetComboRect_.width() - 16.0f,
                                             presetComboRect_.height()),
                             theme.panelForeground, DWRITE_TEXT_ALIGNMENT_LEADING,
                             DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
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
    if (presetMenuOpen_ && !presetMenuRows_.empty()) {
        context.fillRoundedRect(presetMenuRect_, 6.0f, theme.popupBackground);
        context.strokeRoundedRect(presetMenuRect_, 6.0f, theme.controlBorder, 1.0f);
        const std::size_t count = std::min(presetMenuRows_.size(), presets_.size());
        for (std::size_t index = 0; index < count; ++index) {
            const RectF row = presetMenuRows_[index];
            const bool hovered = hoverPresetMenu_ == static_cast<int>(index);
            if (hovered) context.fillRoundedRect(row, 4.0f, theme.menuHoverBackground);
            const bool isActive = presets_[index].id == activePresetId();
            context.drawText(presets_[index].name, fonts_->uiSmall(),
                             RectF::FromXYWH(row.left + 8.0f, row.top, row.width() - 26.0f,
                                             row.height()),
                             theme.panelForeground, DWRITE_TEXT_ALIGNMENT_LEADING,
                             DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true);
            if (isActive) {
                context.drawText("✓", fonts_->uiSmall(),
                                 RectF::FromXYWH(row.right - 22.0f, row.top, 18.0f,
                                                 row.height()),
                                 theme.accent, DWRITE_TEXT_ALIGNMENT_CENTER,
                                 DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true);
            }
        }
    }
}

void ToolchainDialog::drawPresetForm(D2DContext& context) {
    if (fonts_ == nullptr || theme_ == nullptr) return;
    const Theme& theme = theme_->theme();
    context.fillRoundedRect(formRect_, 6.0f, theme.panelBackground);
    context.strokeRoundedRect(formRect_, 6.0f, theme.panelBorder, 1.0f);
    const int fieldCount = static_cast<int>(PresetField::Count);
    for (int index = 0; index < fieldCount; ++index) {
        if (static_cast<std::size_t>(index) >= fieldRects_.size()) break;
        const RectF row = fieldRects_[static_cast<std::size_t>(index)];
        const PresetField field = static_cast<PresetField>(index);
        const bool isEnum = IsEnumPresetField(field);
        context.drawText(PresetFieldLabel(field), fonts_->uiSmall(),
                         RectF::FromXYWH(row.left + 4.0f, row.top, kFormLabelWidth,
                                         row.height()),
                         theme.panelMutedForeground, DWRITE_TEXT_ALIGNMENT_LEADING,
                         DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true);
        const RectF valueRect = RectF::FromXYWH(row.left + kFormLabelWidth, row.top,
                                                std::max(40.0f, row.width() - kFormLabelWidth),
                                                row.height());
        const bool focused = flagsFocused_ && focusField_ == index;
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
        const std::string value = activePresetField(field);
        const D2D1_COLOR_F textColor =
            value.empty() ? theme.panelMutedForeground : theme.panelForeground;
        context.drawTextEllipsis(value.empty() ? std::string("（未设置）") : value,
                                 fonts_->uiSmall(),
                                 RectF::FromXYWH(valueRect.left + 8.0f, valueRect.top,
                                                 valueRect.width() - 14.0f, valueRect.height()),
                                 textColor, DWRITE_TEXT_ALIGNMENT_LEADING,
                                 DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        if (focused && !isEnum && !flagsSelectAll_) {
            const std::wstring prefix = Utf8ToWide(customFlags_.substr(
                0, std::min(flagsCaret_, customFlags_.size())));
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
}


void ToolchainDialog::handleClick(PointF point) {
    // Commit an in-progress rename before anything else.
    if (flagsFocused_ && focusField_ == kFocusRename) {
        renameActiveBuildPreset(customFlags_);
        focusField_ = kFocusFieldNone;
        flagsFocused_ = false;
    }
    if (clickPresetBar(point)) return;
    if (clickPresetForm(point)) return;
    presetMenuOpen_ = false;
    flagsFocused_ = false;
    focusField_ = kFocusFieldNone;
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

bool ToolchainDialog::clickPresetBar(PointF point) {
    if (presetMenuOpen_) {
        const std::size_t count = std::min(presetMenuRows_.size(), presets_.size());
        for (std::size_t index = 0; index < count; ++index) {
            if (presetMenuRows_[index].contains(point)) {
                selectBuildPreset(presets_[index].id);
                return true;
            }
        }
        presetMenuOpen_ = false;
        ::InvalidateRect(hwnd_, nullptr, FALSE);
    }
    if (presetComboRect_.contains(point)) {
        presetMenuOpen_ = !presetMenuOpen_;
        layoutControls();
        ::InvalidateRect(hwnd_, nullptr, FALSE);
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
            case kBtnPresetRename: {
                const BuildPreset* active = activePreset();
                presetMenuOpen_ = false;
                focusField_ = kFocusRename;
                flagsFocused_ = true;
                flagsSelectAll_ = true;
                customFlags_ = active != nullptr ? active->name : std::string();
                flagsCaret_ = customFlags_.size();
                inputRect_ = presetComboRect_;
                statusMessage_ = "输入新的预设名称，回车确认";
                ::InvalidateRect(hwnd_, nullptr, FALSE);
                break;
            }
            case kBtnPresetDelete:
                if (!deleteActiveBuildPreset()) {
                    statusMessage_ = "至少保留一个预设，无法删除";
                }
                break;
            default:
                break;
        }
        layoutControls();
        ::InvalidateRect(hwnd_, nullptr, FALSE);
        return true;
    }
    return presetBarRect_.contains(point);
}

bool ToolchainDialog::clickPresetForm(PointF point) {
    if (!formRect_.contains(point)) return false;
    for (std::size_t index = 0; index < fieldRects_.size(); ++index) {
        if (!fieldRects_[index].contains(point)) continue;
        const PresetField field = static_cast<PresetField>(static_cast<int>(index));
        if (IsEnumPresetField(field)) {
            cyclePresetField(field, 1);
            return true;
        }
        focusPresetField(static_cast<int>(index));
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
        return true;
    }
    return true;  // clicks inside the form panel never fall through
}

void ToolchainDialog::cyclePresetField(PresetField field, int delta) {
    cycleActivePresetField(field, delta);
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
            if (hoverButton == -1) {
                const RectF headerRefresh = RectF::FromXYWH(headerRect_.right - 92.0f,
                                                            headerRect_.top + 8.0f, 92.0f, 24.0f);
                if (headerRefresh.contains(point)) hoverButton = kBtnRefresh;
            }
            int hoverPresetButton = -1;
            for (const ButtonRect& button : presetButtons_) {
                if (button.rect.contains(point)) hoverPresetButton = button.id;
            }
            const bool hoverPresetCombo = presetComboRect_.contains(point);
            int hoverPresetMenu = -1;
            if (presetMenuOpen_) {
                const std::size_t count = std::min(presetMenuRows_.size(), presets_.size());
                for (std::size_t index = 0; index < count; ++index) {
                    if (presetMenuRows_[index].contains(point)) {
                        hoverPresetMenu = static_cast<int>(index);
                    }
                }
            }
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
                ::InvalidateRect(hwnd_, nullptr, FALSE);
            }
            if (hoverPresetButton != hoverPresetButton_ ||
                hoverPresetCombo != hoverPresetCombo_ ||
                hoverPresetMenu != hoverPresetMenu_ || hoverField != hoverField_) {
                hoverPresetButton_ = hoverPresetButton;
                hoverPresetCombo_ = hoverPresetCombo;
                hoverPresetMenu_ = hoverPresetMenu;
                hoverField_ = hoverField;
                ::InvalidateRect(hwnd_, nullptr, FALSE);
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
                    // Commit a pending rename, then leave inline editing. Text
                    // field edits are applied per keystroke (notifyFlagsChanged),
                    // so no extra flush is required here.
                    if (focusField_ == kFocusRename) renameActiveBuildPreset(customFlags_);
                    focusField_ = kFocusFieldNone;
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
                // v1.4.0: Tab enters the first structured preset field again.
                focusPresetField(static_cast<int>(PresetField::Defines));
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
