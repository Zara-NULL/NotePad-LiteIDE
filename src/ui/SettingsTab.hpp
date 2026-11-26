// SPDX-License-Identifier: MIT
// Embedded graphical Settings tab (GUI-TAB-04 / U1.4 / v1.1.1 UI-R5-01):
// four pages rendered with the D2D widget kit, keyword filtering, atomic config
// persistence and live apply. It is a virtual tab owned by MainWindow (no
// TextDocument).
//
// v1.1.1 fixes: single source of truth for painting and hit-testing (hits are
// recorded while drawing, then clipped to the scroll viewport), a real top-bar
// layout with a 12 DIP gap between filter and "open config.json", functional
// Debug/Release preset buttons (delegate callback), mouse drag support for the
// font-size slider and clickable -/+ stepper regions, and a clamped scroll
// viewport with a thin scrollbar.
// v1.1.2 fixes (FUNC-R6-07/09): unique chrome hits (no duplicated Tab nodes),
// case-insensitive compact filtering with hidden empty sections, extensible
// font-family cycling that preserves custom fonts, and theme-card selection
// falling back to the active theme name.
#pragma once

#include <windows.h>

#include <functional>
#include <string>
#include <string_view>
#include <vector>

#include "core/Settings.hpp"
#include "ui/UiTypes.hpp"
#include "ui/UiWidgetKit.hpp"

namespace npide::ui {

class D2DContext;
class FontManager;
class ThemeManager;
class ImageAssets;

class SettingsTab {
public:
    enum class Page : int {
        Appearance = 0,
        Editor = 1,
        Intelligence = 2,
        Toolchain = 3,
        // v1.4.3 (EXT-AGENT-01 / SR-32): external-Agent live interface page.
        Acp = 4
    };

    struct Delegate {
        // Called for every control change: apply + atomically persist.
        std::function<void(const AppSettings&, const std::string& themeName)> onChanged;
        // "打开 config.json 源码" button.
        std::function<void()> onOpenConfigJson;
        // v1.1.1 (UI-R5-01): Debug/Release build preset really switches the
        // host window's build preset. Appended field keeps the existing
        // two-lambda aggregate initialiser in MainWindow compiling.
        std::function<void(bool debug)> onBuildPresetChanged;
        // v1.3.0 BR-57 / UX-R8-01: the host opens a real ThemedPopupMenu under
        // the font dropdown anchor. `choices` is the DirectWrite-enumerated
        // model (empty entry = separator, exactly like FontManager's builder).
        std::function<void(RectF anchor, const std::vector<std::string>& choices,
                           const std::string& current)>
            onRequestFontDropdown;
        // v1.4.0 (BR-74 / T3.2): the user switched the active build preset on
        // the Toolchain page. The host only has to keep its legacy
        // customBuildFlags_/buildDebugPreset_ mirror in sync and saveSettings();
        // the preset details themselves already live in settings()/onChanged.
        std::function<void(const std::string& presetId)> onActivePresetChanged;
        // v1.4.0 (BR-74): "管理构建预设…" asks the host to open ToolchainDialog.
        std::function<void()> onRequestToolchainDialog;
        // v1.4.3 (EXT-AGENT-01 / SR-32 / BR-107): the user toggled the
        // externalAgentApi switch. onChanged already persists the setting; the
        // host uses this callback to start/stop the LiveAgentBridge immediately.
        std::function<void(bool enabled)> onExternalAgentApiChanged;
        // Optional live connection-info provider (pipeName/PID/token prefix).
        // When empty the AI / ACP page reads LiveAgentBridge::CurrentStatus()
        // directly, so no extra MainWindow wiring is required.
        std::function<std::string()> acpConnectionInfoProvider;
    };

    void initialize(FontManager* fonts, ThemeManager* theme, ImageAssets* icons);
    void setDelegate(Delegate delegate) { delegate_ = std::move(delegate); }
    void setSettings(const AppSettings& settings, std::string themeName);
    const AppSettings& settings() const { return settings_; }
    // Mirrors the host window's current build preset so the highlighted pill
    // always reflects the real state.
    void setBuildDebugPreset(bool debug) { buildDebugPreset_ = debug; }
    bool buildDebugPreset() const { return buildDebugPreset_; }

    void paint(D2DContext& context, const RectF& area);
    bool onMouseMove(PointF point);
    // v1.1.2 (FUNC-R6-08/T2.3): `button` lets the host forward right/middle
    // presses; a non-left press must never start a slider drag or change a
    // value (it only reports whether a control was hit).
    bool onMouseDown(PointF point, MouseButton button = MouseButton::Left);
    bool onMouseUp(PointF point);
    bool onMouseWheel(PointF point, float delta);
    bool onKeyDown(WPARAM key);
    bool onChar(wchar_t character);

    // v1.3.0 BR-57: applies a font family chosen from the real dropdown menu
    // and notifies the host (apply + persist is the host's onChanged contract).
    void setFontFamily(const std::string& family);
    // v1.4.2 (TOOLCHAIN-R11-02 / BR-97 / RAC-87): pure builder for the read-only
    // "active preset summary" rows. It is the single source of truth for both
    // the painted rows and the UI regression test, and it always includes the
    // four fields v1.4.1 silently dropped: toolchainId, extraCompileFlags,
    // extraLinkFlags and runWorkingDir.
    static std::vector<std::string> BuildPresetSummaryLines(const BuildPreset& preset);
    // v1.3.0 BR-66: a slider drag is in flight and the host must not swallow
    // its release while the settings page is open.
    bool isDragging() const { return draggingSlider_; }

    // ---- test-only accessors (tests/ui; no effect on production behaviour) --
    int activePage() const { return static_cast<int>(page_); }
    RectF navItemRect(int index) const;
    const AppSettings& settingsForTest() const { return settings_; }
    void setFilterText(std::string_view text);
    float scrollOffsetForTest() const { return scrollOffset_; }
    float maxScrollForTest() const { return maxScroll_; }
    int focusActionForTest() const { return focusAction_; }
    bool sliderDraggingForTest() const { return draggingSlider_; }
    int visibleHitCountForTest() const { return static_cast<int>(hits_.size()); }
    // v1.3.0 BR-57: painted dropdown widget rectangle in DIP client space.
    // v1.4.0 (BR-77): recomputed (cleared then clipped to contentRect_) on every
    // paint pass so a scrolled-away row can never hand the host a stale anchor.
    RectF fontDropdownRectForTest() const { return fontDropdownRect_; }
    // v1.4.0 (BR-74): dynamic preset-pill action ids for the UI regression test.
    int presetPillActionForTest(int index) const;
    int managePresetsActionForTest() const;
    // v1.4.2 (RAC-87): newline-joined summary rows of the active preset (empty
    // when there is no preset). The Toolchain page paints exactly these rows.
    std::string presetSummaryTextForTest() const;
    // v1.1.2: action -> last painted hit rectangle (tests click the real rect
    // after a filtering repaint instead of assuming preserved layout slots).
    bool hitRectForTest(int action, RectF* out) const;
    // Applies the chrome layout (top bar + navigation) and records the chrome
    // hit rects without needing a Direct2D target. Content-control hits are only
    // produced by a real paint() pass (tests use a hidden window + D2DContext).
    void layoutForTest(const RectF& area);

private:
    struct Hit {
        RectF rect;
        int action = 0;
    };

    void layoutChrome(const RectF& area);
    void drawAppearance(D2DContext& context, const RectF& content);
    void drawEditor(D2DContext& context, const RectF& content);
    void drawIntelligence(D2DContext& context, const RectF& content);
    void drawToolchain(D2DContext& context, const RectF& content);
    // v1.4.3 (EXT-AGENT-01): "AI / ACP" page - externalAgentApi switch,
    // owner-only notice and "查看实时连接信息" details.
    void drawAcp(D2DContext& context, const RectF& content);
    std::vector<std::string> acpConnectionInfoLines() const;
    bool rowVisible(std::wstring_view label) const;
    // Chrome controls live outside the scroll viewport.
    void addChromeHit(const RectF& rect, int action);
    // Content controls: recorded for the scroll height, clipped to contentRect_
    // for hit-testing so scrolled-out rows can never steal a click.
    void addContentHit(const RectF& rect, int action);
    void recordContentRow(const RectF& rect);
    void notifyChanged();
    void activate(int action);
    void adjust(int action, int delta);
    void setSliderFromPoint(PointF point);
    bool hitAt(PointF point, int* action) const;
    void moveFocus(int delta);
    // v1.1.2 T2.3 / v1.3.0 BR-57: DirectWrite-enumerated monospace menu model
    // that preserves a custom configured family instead of overwriting it.
    std::vector<std::string> FontFamilyChoices(const std::string& current) const;
    // v1.4.0 (BR-77 / T4.6): true only for a monospace family DirectWrite
    // actually reports as installed. Replaces the v1.1.x hard-coded 8-name
    // kFontFamilies[] table that treated a system font (e.g. "Sarasa Mono SC")
    // as a custom user family and overwrote customFontFamily_.
    bool IsInstalledMonospaceFamily(const std::string& family) const;
    // v1.4.0 (BR-74): switches the active preset id only (never overwrites
    // stored preset details) and funnels the state change through onChanged +
    // onActivePresetChanged + onBuildPresetChanged.
    void switchActivePreset(const std::string& presetId);
    int activePresetIndex() const;
    // Keyboard fallback (Left/Right/Enter): walks the font menu model by one
    // entry without opening the popup (accessibility). Empty entries are
    // separators and are skipped.
    void stepFontFamily(int delta);
    void clampScroll();
    void drawScrollbar(D2DContext& context);
    float currentPageContentHeight() const;

    FontManager* fonts_ = nullptr;
    ThemeManager* theme_ = nullptr;
    ImageAssets* icons_ = nullptr;
    Delegate delegate_;
    AppSettings settings_;
    std::string themeName_;
    // Remembered custom family so cycling the dropdown never loses it.
    std::string customFontFamily_;
    std::wstring filter_;
    bool filterFocused_ = false;
    Page page_ = Page::Appearance;
    float scrollOffset_ = 0.0f;
    float maxScroll_ = 0.0f;
    float contentHeight_ = 0.0f;  // of the currently painted page
    float contentBottom_ = 0.0f;  // transient row accumulator during paint
    float pageHeights_[5] = {0.0f, 0.0f, 0.0f, 0.0f, 0.0f};
    PointF hoverPoint_{-1.0f, -1.0f};
    int hoverAction_ = 0;
    int pressedAction_ = 0;
    int focusAction_ = 0;
    bool draggingSlider_ = false;
    bool buildDebugPreset_ = true;
    // v1.4.3 (EXT-AGENT-01): "查看实时连接信息" details are expanded.
    bool acpInfoVisible_ = false;
    std::vector<Hit> hits_;
    UiWidgetKit kit_;
    RectF area_{};
    RectF navRect_{};
    RectF filterRect_{};
    RectF openConfigRect_{};
    RectF contentRect_{};
    RectF sliderRect_{};
    RectF stepperRect_{};
    // v1.3.0 BR-57: painted font dropdown rectangle (DIP) used as the popup
    // anchor requested from the host.
    RectF fontDropdownRect_{};
};

}  // namespace npide::ui
