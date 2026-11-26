// SPDX-License-Identifier: MIT
// Settings tab implementation: four D2D pages, filtering, keyboard focus.
// v1.1.1 (UI-R5-01): drawing and hit-testing share one coordinate source (hits
// are recorded while drawing), the top bar has a guaranteed 12 DIP gap, the
// build preset buttons are functional, the font slider supports drag, the tab
// stepper has clickable -/+ regions and scrolling is clamped with a thin
// scrollbar.
#include "ui/SettingsTab.hpp"

#include <algorithm>
#include <cmath>
#include <cwctype>

#include "acp/LiveAgentBridge.hpp"
#include "ui/D2DContext.hpp"
#include "ui/FontManager.hpp"
#include "ui/ImageAssets.hpp"
#include "ui/ThemeManager.hpp"

namespace npide::ui {
namespace {

constexpr float kNavWidth = 188.0f;
constexpr float kHeaderHeight = 52.0f;
constexpr float kRowHeight = 44.0f;
constexpr float kThemeCardWidth = 206.0f;
constexpr float kThemeCardHeight = 128.0f;
constexpr float kPadding = 16.0f;
constexpr float kFilterWidth = 260.0f;
constexpr float kTopBarGap = 12.0f;  // UI-R5-01: hard gap between top-bar items
constexpr float kOpenConfigWidth = 168.0f;
constexpr float kFontSizeMin = 8.0f;
constexpr float kFontSizeMax = 28.0f;
constexpr wchar_t const* kPageTitles[5] = {L"外观与主题", L"编辑器排版", L"智能感知与会话",
                                            L"工具链与构建", L"AI / ACP"};

enum Action : int {
    ActionNone = 0,
    ActionFilter = 1,
    ActionOpenConfigJson = 2,
    ActionNavBase = 100,       // + page
    ActionThemeBase = 200,     // + theme index
    ActionSwitchBase = 300,    // + field id
    ActionFontSlider = 400,
    ActionTabStepper = 401,
    ActionFontDropdown = 402,
    ActionOverlayScrollbars = 403,
    ActionBuildDebug = 500,
    ActionBuildRelease = 501,
    ActionMica = 502,
    // v1.4.0 (BR-74 / T3.2): dynamic preset pills + "manage presets" button.
    ActionPresetBase = 600,  // + active-preset list index
    ActionManagePresets = 700,
    // v1.4.3 (EXT-AGENT-01 / SR-32): AI / ACP page controls.
    ActionExternalAgentApi = 800,
    ActionAcpConnectionInfo = 801,
};

enum SwitchField : int {
    FieldWordWrap = 0,
    FieldLineNumbers = 1,
    FieldWhitespace = 2,
    FieldIndentGuides = 3,
    FieldLigatures = 4,
    FieldRainbowBrackets = 5,
    FieldEnableLsp = 6,
    FieldWorkspaceIndex = 7,
    FieldRestoreSession = 8,
    FieldConfirmExit = 9,
};

std::wstring ToWide(std::string_view text) { return D2DContext::Utf8ToWideText(text); }

// A single row helper: keeps drawing, hit recording and the y cursor in lockstep
// so the 30 DIP paint/hit drift of v1.1.0 cannot come back.
struct RowCursor {
    float y = 0.0f;

    RectF row(const RectF& content, float height) const {
        return RectF::FromXYWH(content.left, y, content.width(), height);
    }
    void advance(float height) { y += height; }
};

}  // namespace

void SettingsTab::initialize(FontManager* fonts, ThemeManager* theme, ImageAssets* icons) {
    fonts_ = fonts;
    theme_ = theme;
    icons_ = icons;
    kit_.initialize(fonts, theme, icons);
}

void SettingsTab::setSettings(const AppSettings& settings, std::string themeName) {
    settings_ = settings;
    themeName_ = std::move(themeName);
    // v1.4.0 (BR-74): the legacy pill state mirrors the structured active
    // preset's debug-symbol switch (never the other way around).
    if (const BuildPreset* active = settings_.activePreset(); active != nullptr) {
        buildDebugPreset_ = active->debugSymbols;
    }
    // v1.1.2 T2.3 + v1.4.0 BR-77/T4.6: keep a custom (non-enumerated) family so
    // the dropdown can always cycle back to it. The decision uses DirectWrite's
    // installed-monospace enumeration instead of the removed hard-coded table,
    // so picking a system font like "Sarasa Mono SC" no longer overwrites the
    // hand-written custom memory.
    if (!settings_.editor.fontFamily.empty() &&
        !IsInstalledMonospaceFamily(settings_.editor.fontFamily)) {
        customFontFamily_ = settings_.editor.fontFamily;
    }
}

void SettingsTab::notifyChanged() {
    if (delegate_.onChanged) delegate_.onChanged(settings_, themeName_);
}

void SettingsTab::layoutChrome(const RectF& area) {
    area_ = area;
    // Right-to-left top bar: [filter]  12 DIP  [打开 config.json]
    const float openWidth = std::clamp(area.width() * 0.24f, 128.0f, kOpenConfigWidth);
    openConfigRect_ =
        RectF::FromXYWH(area.right - openWidth - kPadding, area.top + 10.0f, openWidth, 30.0f);
    const float filterRight = openConfigRect_.left - kTopBarGap;
    const float filterLeftBound = area.left + kPadding + 108.0f;
    float filterWidth = std::min(kFilterWidth, std::max(120.0f, filterRight - filterLeftBound));
    if (filterRight - filterWidth < filterLeftBound) {
        filterWidth = std::max(120.0f, filterRight - filterLeftBound);
    }
    filterRect_ = RectF::FromXYWH(filterRight - filterWidth, area.top + 10.0f, filterWidth, 30.0f);
    navRect_ = RectF::FromXYWH(area.left, area.top + kHeaderHeight, kNavWidth,
                               std::max(80.0f, area.height() - kHeaderHeight));
    contentRect_ = RectF::FromXYWH(area.left + kNavWidth + kPadding,
                                   area.top + kHeaderHeight + kPadding,
                                   std::max(80.0f, area.width() - kNavWidth - kPadding * 3.0f),
                                   std::max(80.0f, area.height() - kHeaderHeight - kPadding * 2.0f));
}

RectF SettingsTab::navItemRect(int index) const {
    if (index < 0 || index >= 5 || navRect_.width() <= 0.0f) return {};
    return RectF::FromXYWH(navRect_.left + 8.0f,
                           navRect_.top + 12.0f + static_cast<float>(index) * 40.0f,
                           navRect_.width() - 16.0f, 34.0f);
}

void SettingsTab::setFilterText(std::string_view text) {
    filter_ = D2DContext::Utf8ToWideText(text);
    scrollOffset_ = 0.0f;
    // Page content heights stay stable because filtered rows keep their layout
    // slot; only the drawn/hit items are filtered.
    maxScroll_ = 0.0f;
}

bool SettingsTab::rowVisible(std::wstring_view label) const {
    if (filter_.empty()) return true;
    // v1.1.2 FUNC-R6-09: case-insensitive substring match so user input like
    // "mica", "lsp", "debug", "dark" finds "Mica"/"LSP"/"Debug"/"Dark".
    const auto toLower = [](wchar_t ch) {
        return static_cast<wchar_t>(std::towlower(static_cast<wint_t>(ch)));
    };
    std::wstring lowerLabel;
    lowerLabel.reserve(label.size());
    for (const wchar_t ch : label) lowerLabel.push_back(toLower(ch));
    std::wstring lowerFilter;
    lowerFilter.reserve(filter_.size());
    for (const wchar_t ch : filter_) lowerFilter.push_back(toLower(ch));
    return lowerLabel.find(lowerFilter) != std::wstring::npos;
}

bool SettingsTab::IsInstalledMonospaceFamily(const std::string& family) const {
    // v1.4.0 (BR-77 / T4.6): DirectWrite is the single source of truth. Before
    // initialize()/without a FontManager nothing is known, so treat the name as
    // user-custom (it is only remembered, never applied to another field).
    return fonts_ != nullptr && fonts_->isMonospaceFamilyInstalled(family);
}

int SettingsTab::presetPillActionForTest(int index) const { return ActionPresetBase + index; }

int SettingsTab::managePresetsActionForTest() const { return ActionManagePresets; }

int SettingsTab::activePresetIndex() const {
    const std::string active = settings_.effectiveActivePresetId();
    for (std::size_t index = 0; index < settings_.presets.size(); ++index) {
        if (settings_.presets[index].id == active) return static_cast<int>(index);
    }
    return -1;
}

std::vector<std::string> SettingsTab::BuildPresetSummaryLines(const BuildPreset& preset) {
    // v1.4.2 (TOOLCHAIN-R11-02 / BR-97 / RAC-87): v1.4.1 omitted the toolchain,
    // extra compile flags, extra link flags and run working directory, so the
    // Settings page could not show the four fields the ToolchainDialog edits.
    const auto orPlaceholder = [](const std::string& value, const char* fallback) {
        return value.empty() ? std::string(fallback) : value;
    };
    std::vector<std::string> lines;
    lines.reserve(8);
    lines.push_back("C/C++ 标准: " + preset.cStandard + " / " + preset.cppStandard +
                    "    优化: " + preset.optimization + "    警告: " + preset.warningLevel +
                    "    调试符号: " + (preset.debugSymbols ? "有" : "无"));
    lines.push_back("宏: " + JoinFlagText(preset.defines) + "    头目录: " +
                    JoinFlagText(preset.includeDirs));
    lines.push_back("库目录: " + JoinFlagText(preset.libraryDirs) + "    链接库: " +
                    JoinFlagText(preset.libraries));
    lines.push_back("输出: " +
                    orPlaceholder(preset.outputDirectory, "构建缓存") + "/" +
                    orPlaceholder(preset.outputName, "自动命名"));
    lines.push_back("工具链: " + orPlaceholder(preset.toolchainId, "跟随活动工具链"));
    lines.push_back("额外编译参数: " + orPlaceholder(JoinFlagText(preset.extraCompileFlags),
                                                    "（无）") +
                    "    额外链接参数: " +
                    orPlaceholder(JoinFlagText(preset.extraLinkFlags), "（无）"));
    lines.push_back("运行工作目录: " +
                    orPlaceholder(preset.runWorkingDir, "可执行文件目录"));
    lines.push_back("运行参数: " + JoinFlagText(preset.runArguments) + "    环境: " +
                    JoinFlagText(preset.runEnvVars) + "    子系统: " + preset.subsystem);
    return lines;
}

std::string SettingsTab::presetSummaryTextForTest() const {
    const BuildPreset* active = settings_.activePreset();
    if (active == nullptr) return {};
    std::string text;
    for (const std::string& line : BuildPresetSummaryLines(*active)) {
        if (!text.empty()) text.push_back('\n');
        text += line;
    }
    return text;
}

void SettingsTab::switchActivePreset(const std::string& presetId) {
    const BuildPreset* preset = settings_.findPreset(presetId);
    if (preset == nullptr) return;
    // v1.4.0 (BUILD-R9-01): switching changes ONLY activePresetId; every stored
    // preset detail stays byte-identical.
    if (!settings_.setActivePreset(presetId)) return;
    buildDebugPreset_ = preset->debugSymbols;
    if (delegate_.onActivePresetChanged) delegate_.onActivePresetChanged(presetId);
    // v1.4.1 (PRESET-R10-02 / BR-83): the removed v1.4.0 call
    // `onBuildPresetChanged(buildDebugPreset_)` made MainWindow execute
    // BuildDebugPreset/BuildReleasePreset, which force-selected the built-in
    // Debug/Release preset and instantly overwrote the user's custom choice.
    // MainWindow::onActivePresetChanged already synchronises the legacy mirror,
    // SettingsTab and persistence, so a second callback here is pure rebound.
    notifyChanged();
}

std::vector<std::string> SettingsTab::FontFamilyChoices(const std::string& current) const {
    // v1.3.0 BR-57: the list is the DirectWrite-enumerated monospace collection
    // (recommended developer fonts first, then the remaining installed faces).
    // Empty entries are group separators. The configured custom family and the
    // remembered previous custom family are pinned so cycling/menu selection can
    // always return to them.
    if (fonts_ != nullptr) return fonts_->fontMenuChoices(current, customFontFamily_);
    return FontManager::BuildFontMenuChoices(FontManager::RecommendedMonospaceFamilies(),
                                             current, customFontFamily_);
}

bool SettingsTab::hitRectForTest(int action, RectF* out) const {
    for (const Hit& hit : hits_) {
        if (hit.action != action) continue;
        if (out != nullptr) *out = hit.rect;
        return true;
    }
    return false;
}

void SettingsTab::setFontFamily(const std::string& family) {
    if (family.empty() || family == settings_.editor.fontFamily) return;
    // v1.4.0 (BR-77): only a family DirectWrite does not enumerate as installed
    // monospace is remembered as the user's hand-written custom family.
    if (!IsInstalledMonospaceFamily(family)) customFontFamily_ = family;
    settings_.editor.fontFamily = family;
    notifyChanged();
}

void SettingsTab::stepFontFamily(int delta) {
    if (delta == 0) return;
    std::vector<std::string> families;
    for (const std::string& entry : FontFamilyChoices(settings_.editor.fontFamily)) {
        if (!entry.empty()) families.push_back(entry);
    }
    if (families.empty()) return;
    const auto it = std::find(families.begin(), families.end(), settings_.editor.fontFamily);
    int index = it == families.end() ? -1 : static_cast<int>(std::distance(families.begin(), it));
    const int count = static_cast<int>(families.size());
    index = ((index + (delta > 0 ? 1 : -1)) % count + count) % count;
    settings_.editor.fontFamily = families[static_cast<std::size_t>(index)];
    notifyChanged();
}

void SettingsTab::addChromeHit(const RectF& rect, int action) {
    if (rect.empty()) return;
    hits_.push_back(Hit{rect, action});
}

void SettingsTab::recordContentRow(const RectF& rect) {
    contentBottom_ = std::max(contentBottom_, rect.bottom + scrollOffset_ - contentRect_.top);
}

void SettingsTab::addContentHit(const RectF& rect, int action) {
    recordContentRow(rect);
    // UI-R5-01: never let a scrolled-out control steal a click.
    const RectF clipped = rect.intersect(contentRect_);
    if (!clipped.empty()) hits_.push_back(Hit{clipped, action});
}

bool SettingsTab::hitAt(PointF point, int* action) const {
    for (const Hit& hit : hits_) {
        if (hit.rect.contains(point)) {
            if (action != nullptr) *action = hit.action;
            return true;
        }
    }
    return false;
}

void SettingsTab::moveFocus(int delta) {
    if (hits_.empty()) return;
    int current = -1;
    for (std::size_t i = 0; i < hits_.size(); ++i) {
        if (hits_[i].action == focusAction_) {
            current = static_cast<int>(i);
            break;
        }
    }
    const int count = static_cast<int>(hits_.size());
    for (int step = 0; step < count; ++step) {
        current = (current + delta + count) % count;
        if (hits_[static_cast<std::size_t>(current)].action != ActionNone) {
            focusAction_ = hits_[static_cast<std::size_t>(current)].action;
            return;
        }
    }
}

void SettingsTab::adjust(int action, int delta) {
    if (action == ActionFontSlider) {
        const float next =
            std::clamp(settings_.editor.fontSize + static_cast<float>(delta) * 0.5f,
                       kFontSizeMin, kFontSizeMax);
        if (std::fabs(next - settings_.editor.fontSize) < 0.01f) return;
        settings_.editor.fontSize = next;
        notifyChanged();
        return;
    }
    if (action == ActionFontDropdown) {
        // v1.3.0 BR-57: Left/Right keep the accessible keyboard fallback that
        // walks the enumerated font list without opening the popup.
        stepFontFamily(delta);
        return;
    }
    if (action == ActionTabStepper) {
        const int next = std::clamp(settings_.editor.tabSize + delta, 1, 16);
        if (next == settings_.editor.tabSize) return;
        settings_.editor.tabSize = next;
        notifyChanged();
    }
}

void SettingsTab::setSliderFromPoint(PointF point) {
    if (sliderRect_.empty()) return;
    const float fraction = UiWidgetKit::sliderFraction(sliderRect_, point);
    float value = kFontSizeMin + fraction * (kFontSizeMax - kFontSizeMin);
    // Snap to 0.5 pt steps, matching the keyboard adjust() behaviour.
    value = std::round(value * 2.0f) / 2.0f;
    value = std::clamp(value, kFontSizeMin, kFontSizeMax);
    if (std::fabs(value - settings_.editor.fontSize) < 0.01f) return;
    settings_.editor.fontSize = value;
    notifyChanged();
}

void SettingsTab::activate(int action) {
    if (action >= ActionNavBase + 0 && action < ActionNavBase + 5) {
        page_ = static_cast<Page>(action - ActionNavBase);
        scrollOffset_ = 0.0f;
        filterFocused_ = false;
        return;
    }
    if (action == ActionFilter) {
        filterFocused_ = true;
        return;
    }
    if (action == ActionOpenConfigJson) {
        if (delegate_.onOpenConfigJson) delegate_.onOpenConfigJson();
        return;
    }
    // v1.2.0 UI-R7-03: no 8-theme cap - every rendered theme card (including
    // external/user skins beyond the built-in five) stays activatable.
    if (action >= ActionThemeBase && action < ActionSwitchBase) {
        const int index = action - ActionThemeBase;
        if (theme_ != nullptr) {
            const std::vector<std::string> names = theme_->availableThemes();
            if (index >= 0 && index < static_cast<int>(names.size())) {
                themeName_ = names[static_cast<std::size_t>(index)];
                notifyChanged();
            }
        }
        return;
    }
    if (action == ActionFontDropdown) {
        // Keyboard Enter/Space fallback: step to the next enumerated family.
        // The mouse path opens the real dropdown popup in onMouseDown().
        stepFontFamily(1);
        return;
    }
    if (action == ActionOverlayScrollbars) {
        settings_.overlayScrollbars = !settings_.overlayScrollbars;
        notifyChanged();
        return;
    }
    if (action >= ActionPresetBase && action < ActionPresetBase + 64) {
        // v1.4.0 (BR-74): switch the structured active preset; the stored
        // details of every preset are preserved verbatim.
        const int index = action - ActionPresetBase;
        if (index >= 0 && index < static_cast<int>(settings_.presets.size())) {
            switchActivePreset(settings_.presets[static_cast<std::size_t>(index)].id);
        }
        return;
    }
    if (action == ActionManagePresets) {
        if (delegate_.onRequestToolchainDialog) delegate_.onRequestToolchainDialog();
        return;
    }
    // v1.4.3 (EXT-AGENT-01 / SR-32 / BR-107): fail-closed opt-in switch.
    if (action == ActionExternalAgentApi) {
        settings_.acp.externalAgentApi = !settings_.acp.externalAgentApi;
        if (settings_.acp.externalAgentApi) acpInfoVisible_ = true;
        notifyChanged();
        if (delegate_.onExternalAgentApiChanged) {
            delegate_.onExternalAgentApiChanged(settings_.acp.externalAgentApi);
        }
        return;
    }
    if (action == ActionAcpConnectionInfo) {
        acpInfoVisible_ = !acpInfoVisible_;
        return;
    }
    if (action == ActionBuildDebug) {
        // UI-R5-01: real preset switch through the host window (no fake op).
        // v1.4.0 (BR-74): prefer the structured built-in "debug" preset.
        if (settings_.findPreset("debug") != nullptr) {
            switchActivePreset("debug");
            return;
        }
        buildDebugPreset_ = true;
        if (delegate_.onBuildPresetChanged) delegate_.onBuildPresetChanged(true);
        return;
    }
    if (action == ActionBuildRelease) {
        if (settings_.findPreset("release") != nullptr) {
            switchActivePreset("release");
            return;
        }
        buildDebugPreset_ = false;
        if (delegate_.onBuildPresetChanged) delegate_.onBuildPresetChanged(false);
        return;
    }
    if (action == ActionMica) {
        settings_.experimentalMica = !settings_.experimentalMica;
        notifyChanged();
        return;
    }
    if (action >= ActionSwitchBase) {
        switch (action - ActionSwitchBase) {
            case FieldWordWrap: settings_.editor.wordWrap = !settings_.editor.wordWrap; break;
            case FieldLineNumbers:
                settings_.editor.showLineNumbers = !settings_.editor.showLineNumbers;
                break;
            case FieldWhitespace:
                settings_.editor.showWhitespace = !settings_.editor.showWhitespace;
                break;
            case FieldIndentGuides:
                settings_.editor.showIndentGuides = !settings_.editor.showIndentGuides;
                break;
            case FieldLigatures: settings_.editor.ligatures = !settings_.editor.ligatures; break;
            case FieldRainbowBrackets:
                settings_.editor.rainbowBrackets = !settings_.editor.rainbowBrackets;
                break;
            case FieldEnableLsp: settings_.enableLsp = !settings_.enableLsp; break;
            case FieldWorkspaceIndex:
                settings_.enableWorkspaceIndex = !settings_.enableWorkspaceIndex;
                break;
            case FieldRestoreSession: settings_.restoreSession = !settings_.restoreSession; break;
            case FieldConfirmExit:
                settings_.confirmExitWithUnsaved = !settings_.confirmExitWithUnsaved;
                break;
            default: break;
        }
        notifyChanged();
    }
}

void SettingsTab::clampScroll() {
    const float pageHeight = pageHeights_[static_cast<std::size_t>(page_)];
    const float height = pageHeight > 0.0f ? pageHeight : contentHeight_;
    maxScroll_ = std::max(0.0f, height - contentRect_.height());
    scrollOffset_ = std::clamp(scrollOffset_, 0.0f, maxScroll_);
}

float SettingsTab::currentPageContentHeight() const {
    const float pageHeight = pageHeights_[static_cast<std::size_t>(page_)];
    return pageHeight > 0.0f ? pageHeight : contentHeight_;
}

void SettingsTab::layoutForTest(const RectF& area) {
    layoutChrome(area);
    hits_.clear();
    contentBottom_ = 0.0f;
    sliderRect_ = {};
    stepperRect_ = {};
    // v1.4.0 (BR-77 / T4.6): the font dropdown anchor is recomputed (and then
    // clipped to contentRect_) on every paint pass; a stale rectangle from the
    // previous frame must never survive scrolling or page switches.
    fontDropdownRect_ = {};
    addChromeHit(filterRect_, ActionFilter);
    addChromeHit(openConfigRect_, ActionOpenConfigJson);
    for (int i = 0; i < 5; ++i) addChromeHit(navItemRect(i), ActionNavBase + i);
}

void SettingsTab::paint(D2DContext& context, const RectF& area) {
    if (fonts_ == nullptr || theme_ == nullptr) return;
    const Theme& theme = theme_->theme();
    layoutForTest(area);
    clampScroll();
    context.fillRect(area, theme.surfaceBase);
    context.drawText(L"设置", fonts_->uiBold(),
                     RectF::FromXYWH(area.left + kPadding, area.top + 8.0f, 120.0f, 34.0f),
                     theme.panelForeground, DWRITE_TEXT_ALIGNMENT_LEADING,
                     DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true);
    // Top bar: filter input, then a >= 12 DIP gap, then the config.json button.
    kit_.drawFilterInput(context, filterRect_, filter_, L"搜索设置项…", filterFocused_);
    kit_.drawPillButton(context, openConfigRect_, L"打开 config.json", false,
                        openConfigRect_.contains(hoverPoint_),
                        focusAction_ == ActionOpenConfigJson);
    // Left navigation.
    context.fillRect(navRect_, theme.surfaceRaised);
    context.drawLine({navRect_.right - 0.5f, navRect_.top}, {navRect_.right - 0.5f, navRect_.bottom},
                     theme.panelBorder, 1.0f);
    for (int i = 0; i < 5; ++i) {
        const RectF rect = navItemRect(i);
        kit_.drawNavigationItem(context, rect, kPageTitles[i], static_cast<int>(page_) == i,
                                rect.contains(hoverPoint_));
    }
    // Content area (clipped scroll viewport).
    context.pushClip(contentRect_);
    switch (page_) {
        case Page::Appearance: drawAppearance(context, contentRect_); break;
        case Page::Editor: drawEditor(context, contentRect_); break;
        case Page::Intelligence: drawIntelligence(context, contentRect_); break;
        case Page::Toolchain: drawToolchain(context, contentRect_); break;
        case Page::Acp: drawAcp(context, contentRect_); break;
    }
    context.popClip();
    // Finalise scroll metrics for this page and clamp for the next frame.
    contentHeight_ = contentBottom_;
    pageHeights_[static_cast<std::size_t>(page_)] = contentHeight_;
    maxScroll_ = std::max(0.0f, contentHeight_ - contentRect_.height());
    scrollOffset_ = std::clamp(scrollOffset_, 0.0f, maxScroll_);
    drawScrollbar(context);
}

void SettingsTab::drawAppearance(D2DContext& context, const RectF& content) {
    const Theme& theme = theme_->theme();
    const bool filtering = !filter_.empty();
    // v1.1.2 T2.3: fall back to the active engine theme so the cards highlight
    // correctly on cold start / after switching via the View menu.
    const std::string activeName = !themeName_.empty()
                                       ? themeName_
                                       : (theme_ != nullptr ? theme_->activeThemeName()
                                                            : std::string());
    RowCursor cursor{content.top - scrollOffset_};
    const std::vector<std::string> names = theme_->availableThemes();
    std::vector<std::size_t> visibleThemes;
    visibleThemes.reserve(names.size());
    for (std::size_t i = 0; i < names.size(); ++i) {
        if (!filtering || rowVisible(ToWide(names[i]))) visibleThemes.push_back(i);
    }
    if (!visibleThemes.empty()) {
        const RectF section = cursor.row(content, 28.0f);
        kit_.drawSectionHeader(context, section, L"内置主题");
        recordContentRow(section);
        cursor.advance(34.0f);
        for (std::size_t slot = 0; slot < visibleThemes.size(); ++slot) {
            const std::size_t index = visibleThemes[slot];
            const int column = static_cast<int>(slot) % 2;
            const int row = static_cast<int>(slot) / 2;
            const RectF card = RectF::FromXYWH(
                content.left + static_cast<float>(column) * (kThemeCardWidth + 14.0f),
                cursor.y + static_cast<float>(row) * (kThemeCardHeight + 12.0f), kThemeCardWidth,
                kThemeCardHeight);
            const Theme preview = theme_->themeByName(names[index]);
            kit_.drawThemeCard(context, card, preview, ToWide(names[index]),
                               activeName == names[index], card.contains(hoverPoint_),
                               focusAction_ == ActionThemeBase + static_cast<int>(index));
            addContentHit(card, ActionThemeBase + static_cast<int>(index));
        }
        const int gridRows = static_cast<int>((visibleThemes.size() + 1) / 2);
        cursor.advance(static_cast<float>(gridRows) * (kThemeCardHeight + 12.0f) + 16.0f);
    }
    // "渲染与表面" section: hidden entirely when the filter excludes both rows.
    const wchar_t* micaLabel = L"实验性 Mica 透明合成（重启后生效）";
    const wchar_t* overlayLabel = L"编辑器使用叠加细滚动条";
    const bool micaVisible = rowVisible(micaLabel);
    const bool overlayVisible = rowVisible(overlayLabel);
    if (micaVisible || overlayVisible) {
        const RectF surfaceHeader = cursor.row(content, 24.0f);
        kit_.drawSectionHeader(context, surfaceHeader, L"渲染与表面");
        recordContentRow(surfaceHeader);
        cursor.advance(30.0f);
        if (micaVisible) {
            const RectF rowRect = cursor.row(content, kRowHeight);
            context.drawText(micaLabel, fonts_->uiSmall(),
                             RectF::FromXYWH(content.left, cursor.y, content.width() - 80.0f,
                                             kRowHeight),
                             theme.panelForeground, DWRITE_TEXT_ALIGNMENT_LEADING,
                             DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true);
            kit_.drawSwitch(context, UiWidgetKit::switchBox(rowRect), settings_.experimentalMica,
                            hoverAction_ == ActionMica, focusAction_ == ActionMica);
            addContentHit(rowRect, ActionMica);
            cursor.advance(kRowHeight);
        }
        if (overlayVisible) {
            const RectF rowRect = cursor.row(content, kRowHeight);
            context.drawText(overlayLabel, fonts_->uiSmall(),
                             RectF::FromXYWH(content.left, cursor.y, content.width() - 80.0f,
                                             kRowHeight),
                             theme.panelForeground, DWRITE_TEXT_ALIGNMENT_LEADING,
                             DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true);
            kit_.drawSwitch(context, UiWidgetKit::switchBox(rowRect),
                            settings_.overlayScrollbars, hoverAction_ == ActionOverlayScrollbars,
                            focusAction_ == ActionOverlayScrollbars);
            addContentHit(rowRect, ActionOverlayScrollbars);
            cursor.advance(kRowHeight);
        }
    }
}

void SettingsTab::drawEditor(D2DContext& context, const RectF& content) {
    const Theme& theme = theme_->theme();
    RowCursor cursor{content.top - scrollOffset_};
    const wchar_t* sliderLabel = L"字号";
    const wchar_t* fontLabel = L"字体";
    const wchar_t* stepperLabel = L"Tab 宽度";
    const struct {
        int field;
        const wchar_t* label;
        bool value;
    } switches[] = {
        {FieldWordWrap, L"自动换行", settings_.editor.wordWrap},
        {FieldLineNumbers, L"显示行号", settings_.editor.showLineNumbers},
        {FieldWhitespace, L"显示空白符", settings_.editor.showWhitespace},
        {FieldIndentGuides, L"显示缩进参考线", settings_.editor.showIndentGuides},
        {FieldLigatures, L"启用编程连字", settings_.editor.ligatures},
        {FieldRainbowBrackets, L"彩虹括号", settings_.editor.rainbowBrackets},
    };
    const bool sliderVisible = rowVisible(sliderLabel);
    const bool fontVisible = rowVisible(fontLabel);
    const bool stepperVisible = rowVisible(stepperLabel);
    bool anySwitchVisible = false;
    for (const auto& entry : switches) {
        if (rowVisible(entry.label)) {
            anySwitchVisible = true;
            break;
        }
    }
    if (sliderVisible || fontVisible || stepperVisible || anySwitchVisible) {
        const RectF section = cursor.row(content, 28.0f);
        kit_.drawSectionHeader(context, section, L"字体与字号");
        recordContentRow(section);
        cursor.advance(34.0f);
    }
    // Font size slider row (drag enabled).
    if (sliderVisible) {
        const RectF rowRect = cursor.row(content, kRowHeight);
        const RectF trackRow = RectF::FromXYWH(content.left + 120.0f, cursor.y,
                                               std::max(80.0f, content.width() - 240.0f),
                                               kRowHeight);
        sliderRect_ = trackRow;
        context.drawText(sliderLabel, fonts_->uiSmall(),
                         RectF::FromXYWH(content.left, cursor.y, 120.0f, kRowHeight),
                         theme.panelForeground, DWRITE_TEXT_ALIGNMENT_LEADING,
                         DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true);
        kit_.drawSlider(context, trackRow, settings_.editor.fontSize, kFontSizeMin, kFontSizeMax,
                        hoverAction_ == ActionFontSlider || draggingSlider_,
                        focusAction_ == ActionFontSlider);
        addContentHit(rowRect, ActionFontSlider);
        cursor.advance(kRowHeight);
    }
    // Font family dropdown row (real DirectWrite-populated dropdown menu).
    if (fontVisible) {
        const RectF rowRect = cursor.row(content, kRowHeight);
        const RectF dropdown =
            RectF::FromXYWH(content.left + 120.0f, cursor.y + 8.0f, 240.0f, kRowHeight - 12.0f);
        // v1.4.0 (BR-77 / T4.6): the host anchors its popup at this rectangle,
        // so clip it to the scroll viewport. A half/fully scrolled-out row can
        // never hand out an off-viewport anchor (and no stale rect survives a
        // frame where the row is filtered away).
        RectF clipped = dropdown;
        clipped.left = std::max(clipped.left, contentRect_.left);
        clipped.top = std::max(clipped.top, contentRect_.top);
        clipped.right = std::min(clipped.right, contentRect_.right);
        clipped.bottom = std::min(clipped.bottom, contentRect_.bottom);
        fontDropdownRect_ = clipped.empty() ? RectF{} : clipped;
        context.drawText(fontLabel, fonts_->uiSmall(),
                         RectF::FromXYWH(content.left, cursor.y, 120.0f, kRowHeight),
                         theme.panelForeground, DWRITE_TEXT_ALIGNMENT_LEADING,
                         DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true);
        kit_.drawDropdown(context, dropdown, ToWide(settings_.editor.fontFamily),
                          hoverAction_ == ActionFontDropdown, focusAction_ == ActionFontDropdown);
        addContentHit(rowRect, ActionFontDropdown);
        cursor.advance(kRowHeight);
    }
    // Tab-size stepper row (clickable -/+ halves).
    if (stepperVisible) {
        const RectF stepper =
            RectF::FromXYWH(content.right - 180.0f, cursor.y + 8.0f, 150.0f, kRowHeight - 12.0f);
        stepperRect_ = stepper;
        context.drawText(stepperLabel, fonts_->uiSmall(),
                         RectF::FromXYWH(content.left, cursor.y, 160.0f, kRowHeight),
                         theme.panelForeground, DWRITE_TEXT_ALIGNMENT_LEADING,
                         DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true);
        const bool stepperHovered = hoverAction_ == ActionTabStepper;
        kit_.drawStepper(context, stepper, std::to_wstring(settings_.editor.tabSize),
                         stepperHovered && UiWidgetKit::stepperLeft(stepper).contains(hoverPoint_),
                         stepperHovered && UiWidgetKit::stepperRight(stepper).contains(hoverPoint_));
        addContentHit(stepper, ActionTabStepper);
        cursor.advance(kRowHeight);
    }
    for (const auto& entry : switches) {
        if (!rowVisible(entry.label)) continue;
        const RectF rowRect = cursor.row(content, kRowHeight);
        const int action = ActionSwitchBase + entry.field;
        context.drawText(entry.label, fonts_->uiSmall(),
                         RectF::FromXYWH(content.left, cursor.y, content.width() - 80.0f,
                                         kRowHeight),
                         theme.panelForeground, DWRITE_TEXT_ALIGNMENT_LEADING,
                         DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true);
        kit_.drawSwitch(context, UiWidgetKit::switchBox(rowRect), entry.value,
                        hoverAction_ == action, focusAction_ == action);
        addContentHit(rowRect, action);
        cursor.advance(kRowHeight);
    }
}

void SettingsTab::drawIntelligence(D2DContext& context, const RectF& content) {
    const Theme& theme = theme_->theme();
    RowCursor cursor{content.top - scrollOffset_};
    struct SwitchRow {
        int field;
        const wchar_t* label;
        bool value;
    };
    const SwitchRow rows[] = {
        {FieldEnableLsp, L"启用外部 LSP（语言服务器）", settings_.enableLsp},
        {FieldWorkspaceIndex, L"启用工作区符号索引", settings_.enableWorkspaceIndex},
        {FieldRestoreSession, L"启动时恢复上次会话", settings_.restoreSession},
        {FieldConfirmExit, L"未保存文件退出前确认", settings_.confirmExitWithUnsaved},
    };
    bool anyVisible = false;
    for (const auto& row : rows) {
        if (rowVisible(row.label)) {
            anyVisible = true;
            break;
        }
    }
    if (anyVisible) {
        const RectF section = cursor.row(content, 28.0f);
        kit_.drawSectionHeader(context, section, L"智能感知");
        recordContentRow(section);
        cursor.advance(34.0f);
    }
    for (const auto& row : rows) {
        if (!rowVisible(row.label)) continue;
        const RectF rowRect = cursor.row(content, kRowHeight);
        const int action = ActionSwitchBase + row.field;
        context.drawText(row.label, fonts_->uiSmall(),
                         RectF::FromXYWH(content.left, cursor.y, content.width() - 80.0f,
                                         kRowHeight),
                         theme.panelForeground, DWRITE_TEXT_ALIGNMENT_LEADING,
                         DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true);
        kit_.drawSwitch(context, UiWidgetKit::switchBox(rowRect), row.value,
                        hoverAction_ == action, focusAction_ == action);
        addContentHit(rowRect, action);
        cursor.advance(kRowHeight);
    }
}

void SettingsTab::drawToolchain(D2DContext& context, const RectF& content) {
    const Theme& theme = theme_->theme();
    RowCursor cursor{content.top - scrollOffset_};
    // ---- v1.4.0 (BR-74 / T3.2): multi build-preset switcher ----------------
    if (!settings_.presets.empty()) {
        const bool presetVisible = filter_.empty() || rowVisible(L"构建预设");
        if (presetVisible) {
            const RectF section = cursor.row(content, 28.0f);
            kit_.drawSectionHeader(context, section, L"构建预设");
            recordContentRow(section);
            cursor.advance(34.0f);
            const RectF hintRow = cursor.row(content, 22.0f);
            context.drawTextEllipsis(
                "切换预设只改变当前选择；已保存的预设细节不会被覆写", fonts_->uiSmall(), hintRow,
                theme.panelMutedForeground, DWRITE_TEXT_ALIGNMENT_LEADING,
                DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            recordContentRow(hintRow);
            cursor.advance(26.0f);
            // Pills (v1.4.1 PRESET-R10-02 / BR-83): ALL presets are shown; the
            // v1.4.0 `maxPills = 4` cap silently hid the 5th+ custom preset.
            // They wrap onto extra rows and "管理预设…" follows the last row.
            const float pillsTop = cursor.y + 7.0f;
            const float pillHeight = 30.0f;
            const float pillRowStep = 38.0f;
            const int presetCount = static_cast<int>(settings_.presets.size());
            const std::string activeId = settings_.effectiveActivePresetId();
            float pillX = content.left;
            float pillY = pillsTop;
            const auto wrapPill = [&](float width) {
                if (pillX > content.left && pillX + width > content.right) {
                    pillX = content.left;
                    pillY += pillRowStep;
                }
            };
            for (int index = 0; index < presetCount; ++index) {
                const BuildPreset& preset = settings_.presets[static_cast<std::size_t>(index)];
                const std::wstring label = ToWide(preset.name);
                const float pillWidth = std::clamp(
                    fonts_->measureWidth(label, fonts_->uiSmall()) + 30.0f, 76.0f, 168.0f);
                wrapPill(pillWidth);
                const RectF pill = RectF::FromXYWH(pillX, pillY, pillWidth, pillHeight);
                const int action = ActionPresetBase + index;
                kit_.drawPillButton(context, pill, label, preset.id == activeId,
                                    hoverAction_ == action, focusAction_ == action);
                addContentHit(pill, action);
                pillX += pillWidth + 8.0f;
            }
            const float manageWidth = 96.0f;
            wrapPill(manageWidth);
            const RectF manage = RectF::FromXYWH(pillX, pillY, manageWidth, pillHeight);
            kit_.drawPillButton(context, manage, L"管理预设…", false,
                                hoverAction_ == ActionManagePresets,
                                focusAction_ == ActionManagePresets);
            addContentHit(manage, ActionManagePresets);
            recordContentRow(RectF::FromXYWH(content.left, pillsTop, content.width(),
                                             (pillY - pillsTop) + pillHeight));
            // Advance past every wrapped row (a single row keeps the v1.4.0 gap).
            cursor.advance((pillY + pillHeight + 11.0f) - cursor.y);
            // Read-only summary of the active preset (all 17 structured fields).
            if (const BuildPreset* active = settings_.activePreset(); active != nullptr) {
                const auto infoRow = [&](const std::string& text) {
                    const RectF row = cursor.row(content, 20.0f);
                    context.drawTextEllipsis(text, fonts_->uiSmall(), row,
                                             theme.panelMutedForeground,
                                             DWRITE_TEXT_ALIGNMENT_LEADING,
                                             DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                    recordContentRow(row);
                    cursor.advance(20.0f);
                };
                for (const std::string& line : BuildPresetSummaryLines(*active)) {
                    infoRow(line);
                }
                cursor.advance(6.0f);
            }
        }
    }
    const bool debugVisible = rowVisible(L"Debug 预设");
    const bool releaseVisible = rowVisible(L"Release 预设");
    if (debugVisible || releaseVisible) {
        const RectF section = cursor.row(content, 28.0f);
        kit_.drawSectionHeader(context, section, L"快捷切换（Debug / Release）");
        recordContentRow(section);
        cursor.advance(34.0f);
        const RectF hintRow = cursor.row(content, 24.0f);
        context.drawText(L"Debug / Release 默认预设将作用于 F7 单文件编译", fonts_->uiSmall(),
                         hintRow, theme.panelMutedForeground, DWRITE_TEXT_ALIGNMENT_LEADING,
                         DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true);
        recordContentRow(hintRow);
        cursor.advance(30.0f);
        if (debugVisible) {
            const RectF debugRect = RectF::FromXYWH(content.left, cursor.y, 150.0f, 32.0f);
            kit_.drawPillButton(context, debugRect, L"Debug 预设", buildDebugPreset_,
                                hoverAction_ == ActionBuildDebug,
                                focusAction_ == ActionBuildDebug);
            addContentHit(debugRect, ActionBuildDebug);
        }
        if (releaseVisible) {
            // v1.2.0 UI-R7-03: when filtering hides the Debug pill, the Release
            // pill moves to the first slot instead of leaving a 162 DIP hole.
            const float releaseX = content.left + (debugVisible ? 162.0f : 0.0f);
            const RectF releaseRect = RectF::FromXYWH(releaseX, cursor.y, 150.0f, 32.0f);
            kit_.drawPillButton(context, releaseRect, L"Release 预设", !buildDebugPreset_,
                                hoverAction_ == ActionBuildRelease,
                                focusAction_ == ActionBuildRelease);
            addContentHit(releaseRect, ActionBuildRelease);
        }
        cursor.advance(48.0f);
    }
    if (filter_.empty() || rowVisible(L"工具链管理器")) {
        const RectF toolchainHeader = cursor.row(content, 24.0f);
        kit_.drawSectionHeader(context, toolchainHeader, L"活动工具链");
        recordContentRow(toolchainHeader);
        cursor.advance(30.0f);
        const RectF noteRow = cursor.row(content, kRowHeight);
        context.drawText(L"工具链选择与自定义参数请使用“工具 → 工具链管理器”", fonts_->uiSmall(),
                         noteRow, theme.panelMutedForeground, DWRITE_TEXT_ALIGNMENT_LEADING,
                         DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true);
        recordContentRow(noteRow);
    }
}

void SettingsTab::drawAcp(D2DContext& context, const RectF& content) {
    // v1.4.3 (EXT-AGENT-01 / SR-32 / BR-107 / RAC-99): opt-in switch for the
    // external-Agent live interface. Fail-closed by default; the details panel
    // reads the bridge's live status (pipeName / PID / token prefix only).
    const Theme& theme = theme_->theme();
    RowCursor cursor{content.top - scrollOffset_};
    if (!filter_.empty() && !rowVisible(L"外部 Agent")) return;
    const RectF section = cursor.row(content, 28.0f);
    kit_.drawSectionHeader(context, section, L"外部 Agent 前后台活体接口");
    recordContentRow(section);
    cursor.advance(34.0f);

    const RectF toggleRow = cursor.row(content, kRowHeight);
    context.drawText(L"启用外部 Agent 活体接口（本机命名管道）", fonts_->uiSmall(),
                     RectF::FromXYWH(content.left, cursor.y, content.width() - 80.0f,
                                     kRowHeight),
                     theme.panelForeground, DWRITE_TEXT_ALIGNMENT_LEADING,
                     DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true);
    kit_.drawSwitch(context, UiWidgetKit::switchBox(toggleRow),
                    settings_.acp.externalAgentApi, hoverAction_ == ActionExternalAgentApi,
                    focusAction_ == ActionExternalAgentApi);
    addContentHit(toggleRow, ActionExternalAgentApi);
    cursor.advance(kRowHeight);

    const auto infoRow = [&](const std::string& text, bool strong) {
        const RectF row = cursor.row(content, 22.0f);
        context.drawTextEllipsis(text, fonts_->uiSmall(), row,
                                 strong ? theme.panelForeground : theme.panelMutedForeground,
                                 DWRITE_TEXT_ALIGNMENT_LEADING,
                                 DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        recordContentRow(row);
        cursor.advance(24.0f);
    };
    infoRow("提示：开启后仅本机当前用户可连接（Owner-only DACL / 256-bit 会话令牌），"
            "零网络端口、零网络 DLL；编辑以单步 Ctrl+Z 事务写入。",
            false);

    const RectF buttonRect = RectF::FromXYWH(content.left, cursor.y + 6.0f, 200.0f, 30.0f);
    kit_.drawPillButton(context, buttonRect, L"查看实时连接信息", acpInfoVisible_,
                        hoverAction_ == ActionAcpConnectionInfo,
                        focusAction_ == ActionAcpConnectionInfo);
    addContentHit(buttonRect, ActionAcpConnectionInfo);
    recordContentRow(RectF::FromXYWH(content.left, cursor.y, content.width(), 42.0f));
    cursor.advance(44.0f);
    if (acpInfoVisible_) {
        for (const std::string& line : acpConnectionInfoLines()) {
            infoRow(line, line.rfind("状态", 0) == 0);
        }
    } else {
        infoRow("点击“查看实时连接信息”显示管道名、PID 与会话令牌前 8 位。", false);
    }
}

std::vector<std::string> SettingsTab::acpConnectionInfoLines() const {
    std::vector<std::string> lines;
    if (delegate_.acpConnectionInfoProvider) {
        const std::string provided = delegate_.acpConnectionInfoProvider();
        std::size_t start = 0;
        while (start < provided.size()) {
            const std::size_t newline = provided.find('\n', start);
            const std::size_t end = newline == std::string::npos ? provided.size() : newline;
            if (end > start) lines.push_back(provided.substr(start, end - start));
            start = newline == std::string::npos ? provided.size() : newline + 1;
        }
        if (!lines.empty()) return lines;
    }
    const std::optional<npide::acp::LiveAgentConnectionStatus> status =
        npide::acp::LiveAgentBridge::CurrentStatus();
    if (!settings_.acp.externalAgentApi) {
        lines.push_back("未开启：外部 Agent 活体接口当前关闭（无命名管道、无发现清单）。");
        lines.push_back("开启后请重新打开本页查看实时连接信息。");
        return lines;
    }
    if (!status.has_value() || !status->running) {
        lines.push_back("已启用：等待主窗口创建活体命名管道…");
        return lines;
    }
    lines.push_back("状态：运行中（仅本机当前用户可连接）");
    lines.push_back("PID：" + std::to_string(status->pid));
    lines.push_back("管道名：" + status->pipeName);
    lines.push_back("会话令牌（前 8 位）：" + status->tokenPrefix +
                    "（完整令牌仅写入受 ACL 保护的发现清单）");
    if (!status->workspaceRoot.empty()) lines.push_back("工作区：" + status->workspaceRoot);
    if (!status->startedAt.empty()) lines.push_back("启动时间：" + status->startedAt);
    lines.push_back("外部程序可直连管道，或运行 NotePadLiteIDE.exe --acp-attach 以 stdio 桥接。");
    return lines;
}

void SettingsTab::drawScrollbar(D2DContext& context) {
    if (maxScroll_ <= 0.5f || contentRect_.height() <= 0.0f) return;
    const Theme& theme = theme_->theme();
    const float trackX = contentRect_.right - 6.0f;
    const float trackTop = contentRect_.top + 2.0f;
    const float trackHeight = std::max(10.0f, contentRect_.height() - 4.0f);
    const float thumbHeight = std::max(24.0f, trackHeight * contentRect_.height() /
                                                    std::max(contentRect_.height(),
                                                             contentRect_.height() + maxScroll_));
    const float thumbTop =
        trackTop + (trackHeight - thumbHeight) * std::clamp(scrollOffset_ / maxScroll_, 0.0f, 1.0f);
    context.fillRoundedRect(RectF::FromXYWH(trackX, thumbTop, 4.0f, thumbHeight), 2.0f,
                            WithAlpha(theme.scrollbarThumb, 0.55f));
}

bool SettingsTab::onMouseMove(PointF point) {
    hoverPoint_ = point;
    if (draggingSlider_) {
        setSliderFromPoint(point);
        return true;
    }
    int action = ActionNone;
    const bool hit = hitAt(point, &action);
    const int previous = hoverAction_;
    hoverAction_ = hit ? action : 0;
    return hoverAction_ != previous;
}

bool SettingsTab::onMouseDown(PointF point, MouseButton button) {
    hoverPoint_ = point;
    int action = ActionNone;
    const bool hit = hitAt(point, &action);
    if (button != MouseButton::Left) {
        // v1.1.2 FUNC-R6-08: a right/middle press only reports the hit; it must
        // never start the slider drag or change the tab size.
        return hit;
    }
    if (hit && action == ActionFontDropdown) {
        // v1.3.0 BR-57 / UX-R8-01: a real click opens the host-owned themed
        // dropdown (anchored to the painted widget). Opening on mouse-down is
        // deliberate: the opening LeftClick release is then the gesture the
        // popup must ignore (FUNC-R5-01), so selecting an entry works first try.
        pressedAction_ = 0;
        focusAction_ = ActionFontDropdown;
        filterFocused_ = false;
        // v1.4.1 (UI-R10-01 / T4.1): when the row is only a 1-7 DIP sliver at
        // the viewport edge the clipped anchor can be an EMPTY rectangle. Opening
        // the popup against it made the host show the menu at window (0,0).
        if (fontDropdownRect_.empty()) return true;
        if (delegate_.onRequestFontDropdown) {
            delegate_.onRequestFontDropdown(fontDropdownRect_,
                                            FontFamilyChoices(settings_.editor.fontFamily),
                                            settings_.editor.fontFamily);
        }
        return true;
    }
    if (hit && action == ActionFontSlider) {
        // UI-R5-01: pressing the slider starts a drag immediately.
        draggingSlider_ = true;
        pressedAction_ = 0;
        focusAction_ = ActionFontSlider;
        filterFocused_ = false;
        setSliderFromPoint(point);
        return true;
    }
    if (hit && action == ActionTabStepper) {
        // Left half decrements, right half increments (hit region == drawn -/+).
        pressedAction_ = 0;
        focusAction_ = ActionTabStepper;
        filterFocused_ = false;
        if (UiWidgetKit::stepperLeft(stepperRect_).contains(point)) {
            adjust(ActionTabStepper, -1);
        } else if (UiWidgetKit::stepperRight(stepperRect_).contains(point)) {
            adjust(ActionTabStepper, 1);
        }
        return true;
    }
    // v1.2.0 UI-R7-03: clicking any body/chrome control (not the filter itself)
    // leaves the search box, so the caret/focus ring must not stay stuck there.
    if (!(hit && action == ActionFilter)) filterFocused_ = false;
    pressedAction_ = hit ? action : 0;
    if (pressedAction_ != 0) {
        focusAction_ = pressedAction_;
        return true;
    }
    filterFocused_ = false;
    return false;
}

bool SettingsTab::onMouseUp(PointF point) {
    if (draggingSlider_) {
        draggingSlider_ = false;
        return true;
    }
    int action = 0;
    if (pressedAction_ != 0 && hitAt(point, &action) && action == pressedAction_) {
        activate(action);
        pressedAction_ = 0;
        return true;
    }
    pressedAction_ = 0;
    return false;
}

bool SettingsTab::onMouseWheel(PointF, float delta) {
    const float pageHeight = currentPageContentHeight();
    maxScroll_ = std::max(0.0f, pageHeight - contentRect_.height());
    scrollOffset_ = std::clamp(scrollOffset_ - delta * 40.0f, 0.0f, maxScroll_);
    return true;
}

bool SettingsTab::onKeyDown(WPARAM key) {
    switch (key) {
        case VK_TAB:
            // v1.2.0 UI-R7-03: tabbing out of the search box must release its
            // focused/caret state; otherwise the focus ring stays behind.
            filterFocused_ = false;
            moveFocus((::GetKeyState(VK_SHIFT) & 0x8000) != 0 ? -1 : 1);
            return true;
        case VK_DOWN:
            if (filterFocused_) return false;
            moveFocus(1);
            return true;
        case VK_UP:
            if (filterFocused_) return false;
            moveFocus(-1);
            return true;
        case VK_LEFT:
            adjust(focusAction_, -1);
            return true;
        case VK_RIGHT:
            adjust(focusAction_, 1);
            return true;
        case VK_RETURN:
        case VK_SPACE:
            if (focusAction_ != 0) {
                filterFocused_ = false;
                activate(focusAction_);
                return true;
            }
            return false;
        case VK_BACK:
            if (filterFocused_ && !filter_.empty()) {
                filter_.pop_back();
                // v1.2.0 UI-R7-03: re-filtering while scrolled down used to show
                // an empty page - always jump back to the top of the results.
                scrollOffset_ = 0.0f;
                return true;
            }
            return false;
        default:
            return false;
    }
}

bool SettingsTab::onChar(wchar_t character) {
    if (!filterFocused_) return false;
    if (character >= 32 && character != 127) {
        filter_.push_back(character);
        // v1.2.0 UI-R7-03: filtering always restarts from the top.
        scrollOffset_ = 0.0f;
        return true;
    }
    return false;
}

}  // namespace npide::ui
