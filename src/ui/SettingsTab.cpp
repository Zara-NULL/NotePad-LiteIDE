// SPDX-License-Identifier: MIT
// Settings tab implementation: four D2D pages, filtering, keyboard focus.
#include "ui/SettingsTab.hpp"

#include <algorithm>
#include <cmath>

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
constexpr wchar_t const* kPageTitles[4] = {L"外观与主题", L"编辑器排版", L"智能感知与会话",
                                            L"工具链与构建"};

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
}

void SettingsTab::notifyChanged() {
    if (delegate_.onChanged) delegate_.onChanged(settings_, themeName_);
}

void SettingsTab::layoutChrome(const RectF& area) {
    area_ = area;
    filterRect_ = RectF::FromXYWH(area.right - kFilterWidth - kPadding, area.top + 10.0f,
                                  kFilterWidth, 30.0f);
    navRect_ = RectF::FromXYWH(area.left, area.top + kHeaderHeight, kNavWidth,
                               area.height() - kHeaderHeight);
    contentRect_ = RectF::FromXYWH(area.left + kNavWidth + kPadding,
                                   area.top + kHeaderHeight + kPadding,
                                   std::max(80.0f, area.width() - kNavWidth - kPadding * 3.0f),
                                   std::max(80.0f, area.height() - kHeaderHeight - kPadding * 2.0f));
}

bool SettingsTab::rowVisible(std::wstring_view label) const {
    if (filter_.empty()) return true;
    return label.find(filter_) != std::wstring_view::npos;
}

void SettingsTab::addHit(const RectF& rect, int action) {
    hits_.push_back(Hit{rect, action});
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
        settings_.editor.fontSize = std::clamp(settings_.editor.fontSize + delta * 0.5f, 8.0f, 28.0f);
        notifyChanged();
        return;
    }
    if (action == ActionTabStepper) {
        settings_.editor.tabSize = std::clamp(settings_.editor.tabSize + delta, 1, 16);
        notifyChanged();
    }
}

void SettingsTab::activate(int action) {
    if (action >= ActionNavBase + 0 && action < ActionNavBase + 4) {
        page_ = static_cast<Page>(action - ActionNavBase);
        scrollOffset_ = 0.0f;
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
    if (action >= ActionThemeBase && action < ActionThemeBase + 8) {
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
        settings_.editor.fontFamily =
            settings_.editor.fontFamily == "Cascadia Mono" ? "Consolas" : "Cascadia Mono";
        notifyChanged();
        return;
    }
    if (action == ActionOverlayScrollbars) {
        settings_.overlayScrollbars = !settings_.overlayScrollbars;
        notifyChanged();
        return;
    }
    if (action == ActionBuildDebug) {
        settings_.theme = settings_.theme;
        notifyChanged();
        return;
    }
    if (action == ActionBuildRelease) {
        notifyChanged();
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

void SettingsTab::rebuildHits(const RectF&) {
    hits_.clear();
    addHit(filterRect_, ActionFilter);
    addHit(RectF::FromXYWH(contentRect_.right - 180.0f, contentRect_.top - kHeaderHeight + 10.0f,
                           180.0f, 30.0f),
           ActionOpenConfigJson);
    for (int i = 0; i < 4; ++i) {
        addHit(RectF::FromXYWH(navRect_.left + 8.0f,
                               navRect_.top + 12.0f + static_cast<float>(i) * 40.0f,
                               navRect_.width() - 16.0f, 34.0f),
               ActionNavBase + i);
    }
    float y = contentRect_.top - scrollOffset_;
    if (page_ == Page::Appearance) {
        y += 34.0f;
        const int themeCount = theme_ != nullptr
                                   ? static_cast<int>(theme_->availableThemes().size())
                                   : 0;
        for (int i = 0; i < themeCount; ++i) {
            const int column = i % 2;
            const int row = i / 2;
            addHit(RectF::FromXYWH(contentRect_.left + static_cast<float>(column) *
                                                             (kThemeCardWidth + 14.0f),
                                   y + static_cast<float>(row) * (kThemeCardHeight + 12.0f),
                                   kThemeCardWidth, kThemeCardHeight),
                   ActionThemeBase + i);
        }
        y += static_cast<float>((themeCount + 1) / 2) * (kThemeCardHeight + 12.0f) + 16.0f;
        addHit(RectF::FromXYWH(contentRect_.left, y, contentRect_.width(), kRowHeight), ActionMica);
        y += kRowHeight;
        addHit(RectF::FromXYWH(contentRect_.left, y, contentRect_.width(), kRowHeight),
               ActionOverlayScrollbars);
    } else if (page_ == Page::Editor) {
        y += 34.0f;
        addHit(RectF::FromXYWH(contentRect_.left, y, contentRect_.width(), kRowHeight),
               ActionFontSlider);
        y += kRowHeight;
        addHit(RectF::FromXYWH(contentRect_.left, y, contentRect_.width() - 200.0f, kRowHeight),
               ActionFontDropdown);
        y += kRowHeight;
        addHit(RectF::FromXYWH(contentRect_.right - 180.0f, y - kRowHeight + 8.0f, 150.0f,
                               kRowHeight - 12.0f),
               ActionTabStepper);
        for (int field : {FieldWordWrap, FieldLineNumbers, FieldWhitespace, FieldIndentGuides,
                          FieldLigatures, FieldRainbowBrackets}) {
            addHit(RectF::FromXYWH(contentRect_.left, y, contentRect_.width(), kRowHeight),
                   ActionSwitchBase + field);
            y += kRowHeight;
        }
    } else if (page_ == Page::Intelligence) {
        y += 34.0f;
        for (int field : {FieldEnableLsp, FieldWorkspaceIndex, FieldRestoreSession,
                          FieldConfirmExit}) {
            addHit(RectF::FromXYWH(contentRect_.left, y, contentRect_.width(), kRowHeight),
                   ActionSwitchBase + field);
            y += kRowHeight;
        }
    } else {
        y += 34.0f;
        addHit(RectF::FromXYWH(contentRect_.left, y, 150.0f, 32.0f), ActionBuildDebug);
        addHit(RectF::FromXYWH(contentRect_.left + 162.0f, y, 150.0f, 32.0f), ActionBuildRelease);
    }
}

void SettingsTab::paint(D2DContext& context, const RectF& area) {
    if (fonts_ == nullptr || theme_ == nullptr) return;
    const Theme& theme = theme_->theme();
    layoutChrome(area);
    rebuildHits(area);
    context.fillRect(area, theme.surfaceBase);
    context.drawText(L"设置", fonts_->uiBold(),
                     RectF::FromXYWH(area.left + kPadding, area.top + 8.0f, 120.0f, 34.0f),
                     theme.panelForeground, DWRITE_TEXT_ALIGNMENT_LEADING,
                     DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true);
    kit_.drawFilterInput(context, filterRect_, filter_, L"搜索设置项…", filterFocused_);
    const RectF openConfigRect = RectF::FromXYWH(contentRect_.right - 180.0f,
                                                 contentRect_.top - kHeaderHeight + 10.0f, 180.0f,
                                                 30.0f);
    kit_.drawPillButton(context, openConfigRect,
                        L"打开 config.json", false,
                        openConfigRect.contains(hoverPoint_),
                        focusAction_ == ActionOpenConfigJson);
    // Left navigation.
    context.fillRect(navRect_, theme.surfaceRaised);
    context.drawLine({navRect_.right - 0.5f, navRect_.top}, {navRect_.right - 0.5f, navRect_.bottom},
                     theme.panelBorder, 1.0f);
    for (int i = 0; i < 4; ++i) {
        const RectF rect = RectF::FromXYWH(navRect_.left + 8.0f,
                                           navRect_.top + 12.0f + static_cast<float>(i) * 40.0f,
                                           navRect_.width() - 16.0f, 34.0f);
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
    }
    context.popClip();
}

void SettingsTab::drawAppearance(D2DContext& context, const RectF& content) {
    const Theme& theme = theme_->theme();
    float y = content.top - scrollOffset_;
    kit_.drawSectionHeader(context, RectF::FromXYWH(content.left, y, content.width(), 28.0f),
                           L"内置主题");
    y += 34.0f;
    const std::vector<std::string> names = theme_->availableThemes();
    for (std::size_t i = 0; i < names.size(); ++i) {
        const Theme preview = theme_->themeByName(names[i]);
        const bool selected = themeName_ == names[i];
        const int column = static_cast<int>(i) % 2;
        const int row = static_cast<int>(i) / 2;
        const RectF card = RectF::FromXYWH(
            content.left + static_cast<float>(column) * (kThemeCardWidth + 14.0f),
            y + static_cast<float>(row) * (kThemeCardHeight + 12.0f), kThemeCardWidth,
            kThemeCardHeight);
        kit_.drawThemeCard(context, card, preview, ToWide(names[i]), selected,
                           card.contains(hoverPoint_), focusAction_ == ActionThemeBase + i);
    }
    y += static_cast<float>((names.size() + 1) / 2) * (kThemeCardHeight + 12.0f) + 16.0f;
    kit_.drawSectionHeader(context, RectF::FromXYWH(content.left, y, content.width(), 24.0f),
                           L"渲染与表面");
    y += 30.0f;
    context.drawText(L"实验性 Mica 透明合成（重启后生效）", fonts_->uiSmall(),
                     RectF::FromXYWH(content.left, y, content.width() - 80.0f, kRowHeight),
                     theme.panelForeground, DWRITE_TEXT_ALIGNMENT_LEADING,
                     DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true);
    kit_.drawSwitch(context, UiWidgetKit::switchBox(
                                  RectF::FromXYWH(content.left, y, content.width(), kRowHeight)),
                    settings_.experimentalMica,
                    hoverAction_ == ActionMica, focusAction_ == ActionMica);
    y += kRowHeight;
    context.drawText(L"编辑器使用叠加细滚动条", fonts_->uiSmall(),
                     RectF::FromXYWH(content.left, y, content.width() - 80.0f, kRowHeight),
                     theme.panelForeground, DWRITE_TEXT_ALIGNMENT_LEADING,
                     DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true);
    kit_.drawSwitch(context,
                    UiWidgetKit::switchBox(
                        RectF::FromXYWH(content.left, y, content.width(), kRowHeight)),
                    settings_.overlayScrollbars, hoverAction_ == ActionOverlayScrollbars,
                    focusAction_ == ActionOverlayScrollbars);
}

void SettingsTab::drawEditor(D2DContext& context, const RectF& content) {
    const Theme& theme = theme_->theme();
    float y = content.top - scrollOffset_;
    kit_.drawSectionHeader(context, RectF::FromXYWH(content.left, y, content.width(), 28.0f),
                           L"字体与字号");
    y += 34.0f;
    context.drawText(L"字号", fonts_->uiSmall(),
                     RectF::FromXYWH(content.left, y, 120.0f, kRowHeight), theme.panelForeground,
                     DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false,
                     true);
    kit_.drawSlider(context,
                    RectF::FromXYWH(content.left + 120.0f, y, content.width() - 240.0f, kRowHeight),
                    settings_.editor.fontSize, 8.0f, 28.0f, hoverAction_ == ActionFontSlider,
                    focusAction_ == ActionFontSlider);
    y += kRowHeight;
    context.drawText(L"字体", fonts_->uiSmall(),
                     RectF::FromXYWH(content.left, y, 120.0f, kRowHeight), theme.panelForeground,
                     DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false,
                     true);
    kit_.drawDropdown(
        context, RectF::FromXYWH(content.left + 120.0f, y + 8.0f, 220.0f, kRowHeight - 12.0f),
        ToWide(settings_.editor.fontFamily), hoverAction_ == ActionFontDropdown,
        focusAction_ == ActionFontDropdown);
    kit_.drawStepper(context,
                     RectF::FromXYWH(content.right - 180.0f, y + 8.0f, 150.0f, kRowHeight - 12.0f),
                     std::to_wstring(settings_.editor.tabSize), false, false);
    y += kRowHeight;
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
    for (const auto& entry : switches) {
        if (!rowVisible(entry.label)) continue;
        const int action = ActionSwitchBase + entry.field;
        context.drawText(entry.label, fonts_->uiSmall(),
                         RectF::FromXYWH(content.left, y, content.width() - 80.0f, kRowHeight),
                         theme.panelForeground, DWRITE_TEXT_ALIGNMENT_LEADING,
                         DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true);
        kit_.drawSwitch(context,
                        UiWidgetKit::switchBox(
                            RectF::FromXYWH(content.left, y, content.width(), kRowHeight)),
                        entry.value, hoverAction_ == action, focusAction_ == action);
        y += kRowHeight;
    }
}

void SettingsTab::drawIntelligence(D2DContext& context, const RectF& content) {
    const Theme& theme = theme_->theme();
    float y = content.top - scrollOffset_;
    kit_.drawSectionHeader(context, RectF::FromXYWH(content.left, y, content.width(), 28.0f),
                           L"智能感知");
    y += 34.0f;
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
    for (const auto& row : rows) {
        if (!rowVisible(row.label)) continue;
        const int action = ActionSwitchBase + row.field;
        context.drawText(row.label, fonts_->uiSmall(),
                         RectF::FromXYWH(content.left, y, content.width() - 80.0f, kRowHeight),
                         theme.panelForeground, DWRITE_TEXT_ALIGNMENT_LEADING,
                         DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true);
        kit_.drawSwitch(context,
                        UiWidgetKit::switchBox(
                            RectF::FromXYWH(content.left, y, content.width(), kRowHeight)),
                        row.value, hoverAction_ == action, focusAction_ == action);
        y += kRowHeight;
    }
}

void SettingsTab::drawToolchain(D2DContext& context, const RectF& content) {
    const Theme& theme = theme_->theme();
    float y = content.top - scrollOffset_;
    kit_.drawSectionHeader(context, RectF::FromXYWH(content.left, y, content.width(), 28.0f),
                           L"构建预设");
    y += 34.0f;
    context.drawText(L"Debug / Release 默认预设将作用于 F7 单文件编译",
                     fonts_->uiSmall(),
                     RectF::FromXYWH(content.left, y, content.width(), 24.0f),
                     theme.panelMutedForeground, DWRITE_TEXT_ALIGNMENT_LEADING,
                     DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true);
    y += 30.0f;
    kit_.drawPillButton(context, RectF::FromXYWH(content.left, y, 150.0f, 32.0f),
                        L"Debug 预设", true, hoverAction_ == ActionBuildDebug,
                        focusAction_ == ActionBuildDebug);
    kit_.drawPillButton(context, RectF::FromXYWH(content.left + 162.0f, y, 150.0f, 32.0f),
                        L"Release 预设", false, hoverAction_ == ActionBuildRelease,
                        focusAction_ == ActionBuildRelease);
    y += 48.0f;
    kit_.drawSectionHeader(context, RectF::FromXYWH(content.left, y, content.width(), 24.0f),
                           L"活动工具链");
    y += 30.0f;
    context.drawText(L"工具链选择与自定义参数请使用“工具 → 工具链管理器”",
                     fonts_->uiSmall(),
                     RectF::FromXYWH(content.left, y, content.width(), kRowHeight),
                     theme.panelMutedForeground, DWRITE_TEXT_ALIGNMENT_LEADING,
                     DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true);
}

bool SettingsTab::onMouseMove(PointF point) {
    hoverPoint_ = point;
    int action = 0;
    hoverAction_ = hitAt(point, &action) ? action : 0;
    return hoverAction_ != 0;
}

bool SettingsTab::onMouseDown(PointF point) {
    int action = 0;
    pressedAction_ = hitAt(point, &action) ? action : 0;
    if (pressedAction_ != 0) {
        focusAction_ = pressedAction_;
        if (pressedAction_ >= ActionNavBase + 0 && pressedAction_ < ActionNavBase + 4) {
            filterFocused_ = false;
        }
        return true;
    }
    filterFocused_ = false;
    return false;
}

bool SettingsTab::onMouseUp(PointF point) {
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
    scrollOffset_ = std::max(0.0f, scrollOffset_ - delta * 40.0f);
    return true;
}

bool SettingsTab::onKeyDown(WPARAM key) {
    switch (key) {
        case VK_TAB:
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
                activate(focusAction_);
                return true;
            }
            return false;
        case VK_BACK:
            if (filterFocused_ && !filter_.empty()) {
                filter_.pop_back();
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
        return true;
    }
    return false;
}

}  // namespace npide::ui
