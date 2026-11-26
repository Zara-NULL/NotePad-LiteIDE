// SPDX-License-Identifier: MIT
// Toolchain manager dialog (FR-28 / W5.6 / v1.1.0 GUI-DLG-01): fully
// Direct2D/DirectWrite self-drawn themed window (no LISTBOX / DEFAULT_GUI_FONT
// / white background brush).
//
// v1.4.0 (BUILD-R9-01 / BR-74 / T3.2): the old "Debug / Release pills + one
// raw flags box" was replaced by a real multi-preset manager:
//   * preset selector (combo + popup list) with 新建 / 克隆 / 重命名 / 删除;
//   * a field form for standards / optimization / warning level / debug
//     symbols / macros / include dirs / library dirs / libraries / extra
//     compile+link flags / output dir+name / run args+env+workdir / subsystem;
//   * switching a preset changes ONLY activePresetId - saved preset details are
//     never overwritten (BUILD-R9-01);
//   * every mutation immediately notifies the host through the appended
//     Delegate::onBuildPresetsChanged so MainWindow can sync SettingsTab and
//     call saveSettings().
// The toolchain cards / probe / manual-L3 flow of v1.1.0 is unchanged.
#pragma once

#include <windows.h>

#include <chrono>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "core/Settings.hpp"
#include "toolchain/ToolchainTypes.hpp"
#include "ui/UiTypes.hpp"

namespace npide::ui {

class D2DContext;
class FontManager;
class ThemeManager;
class ImageAssets;

class ToolchainDialog {
public:
    struct Delegate {
        std::function<void(const std::string& toolchainId)> onSelectToolchain;
        std::function<void()> onRefreshRequested;
        std::function<void(const std::filesystem::path& executable)> onManualAddRequested;
        std::function<void(bool debugPreset, const std::string& flags)> onPresetApplied;
        // FUNC-R4-04: live write-back of the custom flags edit box.
        std::function<void(const std::string& flags)> onCustomFlagsChanged;
        std::function<void()> onClosed;
        // v1.4.0 (BR-74 / T3.2): fired after every preset mutation (switch /
        // create / clone / rename / delete / field edit). The host writes
        // `presets` + `activePresetId` back into AppSettings and persists them
        // with saveSettings(); it should also refresh SettingsTab.
        std::function<void(const std::vector<BuildPreset>& presets,
                           const std::string& activePresetId)>
            onBuildPresetsChanged;
    };

    // Editable structured fields, in paint order (two-column grid).
    enum class PresetField : int {
        CStandard = 0,
        CppStandard,
        Optimization,
        WarningLevel,
        DebugSymbols,
        Defines,
        IncludeDirs,
        LibraryDirs,
        Libraries,
        ExtraCompileFlags,
        ExtraLinkFlags,
        OutputDirectory,
        OutputName,
        RunArguments,
        RunEnvVars,
        RunWorkingDir,
        Subsystem,
        // v1.4.1 (PRESET-R10-03 / BR-84): per-preset toolchain selection row
        // (empty = follow the active toolchain), so F5 can honour it.
        ToolchainId,
        Count
    };

    ToolchainDialog() = default;
    ~ToolchainDialog();
    ToolchainDialog(const ToolchainDialog&) = delete;
    ToolchainDialog& operator=(const ToolchainDialog&) = delete;

    bool initialize(HINSTANCE instance);
    void setDelegate(Delegate delegate) { delegate_ = std::move(delegate); }
    void show(HWND parent, std::shared_ptr<const ToolchainSnapshot> snapshot,
              const std::string& activeToolchainId);
    void updateSnapshot(std::shared_ptr<const ToolchainSnapshot> snapshot);
    void setRefreshing(bool refreshing);
    void close();
    bool visible() const;

    const std::string& selectedToolchainId() const { return selectedId_; }
    std::string customFlags() const;
    // Echoes the current custom flags into the edit box (opening the dialog).
    void setCustomFlags(const std::string& flags);

    // ---- v1.4.0 build-preset management (BR-74 / T3.2) --------------------
    // Loads the preset list + active id shown by the dialog (opening the
    // dialog must echo the current preset, never replace its details).
    void setBuildPresets(std::vector<BuildPreset> presets, std::string activePresetId);
    const std::vector<BuildPreset>& buildPresets() const { return presets_; }
    std::string activePresetId() const;
    const BuildPreset* activePreset() const;
    // Switches the active preset ONLY: no stored detail is mutated.
    bool selectBuildPreset(const std::string& id);
    // Creates a copy of the active preset under a fresh id/name ("<name> 副本")
    // and activates it. Returns the new id (empty when there is no preset).
    std::string cloneActiveBuildPreset();
    // Creates a new preset seeded from the built-in defaults and activates it.
    std::string newBuildPreset();
    bool renameActiveBuildPreset(std::string_view name);
    bool deleteActiveBuildPreset();
    // Applies one field value (enum fields are canonicalised) to the active
    // preset and notifies the host. Returns false when nothing changed.
    bool setActivePresetField(PresetField field, std::string value);
    // Cycles an enum field (Left/Right, click) by `delta` steps.
    bool cycleActivePresetField(PresetField field, int delta);
    std::string activePresetField(PresetField field) const;

    static const char* PresetFieldLabel(PresetField field);
    static bool IsEnumPresetField(PresetField field);
    static std::vector<std::string> PresetFieldChoices(PresetField field);
    static bool IsListPresetField(PresetField field);

    // ---- v1.4.2 (TOOLCHAIN-R11-01 / BR-96 / RAC-87) field dropdown --------
    // The seven `▼` cells of the 17-field form (six enum fields + ToolchainId)
    // open a real anchored popup instead of silently cycling to the next value.
    // The option model and the popup geometry are pure helpers so tests/ui can
    // validate wide/narrow/tall/short placements without a live window.
    struct FieldMenuOption {
        std::string value;  // written into the preset field when selected
        std::string label;  // painted row text
    };
    struct FieldMenuModel {
        std::vector<FieldMenuOption> options;
        int current = -1;  // index of the stored value (✓), -1 when unset
    };
    // True for the six enum fields plus the ToolchainId selector row.
    static bool IsSelectPresetField(PresetField field);
    static FieldMenuModel BuildEnumFieldMenuOptions(PresetField field,
                                                    const std::string& currentValue);
    static FieldMenuModel BuildToolchainFieldMenuOptions(
        const std::vector<std::string>& ids, const std::vector<std::string>& labels,
        const std::string& currentValue);
    // Pure popup placement: `anchor` is the painted value cell. Opens below it
    // when the list fits, otherwise flips above; clamped to the client rectangle.
    static RectF FieldMenuRect(const RectF& anchor, std::size_t optionCount,
                               float clientWidth, float clientHeight);
    static std::vector<RectF> FieldMenuRows(const RectF& menuRect, std::size_t optionCount,
                                            float scroll);
    static float FieldMenuMaxScroll(std::size_t optionCount);

    // Optional: reuse the host window's font/theme/icon singletons. Without
    // this the dialog creates its own D2D/DWrite/theme stack (self-contained).
    void setVisuals(FontManager* fonts, ThemeManager* theme, ImageAssets* icons);

    // ---- v1.4.1 (PRESET-R10-01/02) headless test seams ---------------------
    // Popup-first hit arbitration and the non-destructive edit buffer are pure
    // geometry/model state. These seams let tests/ui verify them without a live
    // Direct2D window (the pixel pass is screenshot-gated separately).
    void layoutForTest(float width, float height);
    void setPresetMenuOpenForTest(bool open);
    bool presetMenuOpenForTest() const { return presetMenuOpen_; }
    const RectF& presetMenuRectForTest() const { return presetMenuRect_; }
    const std::vector<RectF>& presetMenuRowsForTest() const { return presetMenuRows_; }
    float presetMenuScrollForTest() const { return presetMenuScroll_; }
    void scrollPresetMenuForTest(float deltaPixels);
    bool clickPresetBarForTest(PointF point);
    void focusPresetFieldForTest(int field);
    bool typeEditCharacterForTest(wchar_t character);
    void commitEditForTest();
    void cancelEditForTest();
    void beginPresetRenameForTest();
    int focusFieldForTest() const { return focusField_; }
    bool editFocusedForTest() const { return flagsFocused_; }
    std::string editBufferForTest() const { return customFlags_; }
    std::string presetComboTextForTest() const;
    const RectF& presetComboRectForTest() const { return presetComboRect_; }
    const RectF& formRectForTest() const { return formRect_; }
    float formScrollForTest() const { return formScroll_; }
    // v1.4.1 hover-mask seam (PRESET-R10-01): the popup must clear every
    // underlying hover so menu + button can never be highlighted together.
    void updateHoverForTest(PointF point);
    int hoverButtonForTest() const { return hoverButton_; }
    int hoverFieldForTest() const { return hoverField_; }
    int hoverCardForTest() const { return hoverCard_; }
    int hoverPresetButtonForTest() const { return hoverPresetButton_; }
    int hoverPresetMenuForTest() const { return hoverPresetMenu_; }
    bool hoverPresetComboForTest() const { return hoverPresetCombo_; }
    bool clipboardActionForTest(int key);
    bool presetMenuKeyForTest(int key);
    // ---- v1.4.2 (BR-96 / BR-97 / RAC-87) field dropdown + wheel seams ------
    void setFieldMenuOpenForTest(PresetField field, bool open);
    bool fieldMenuOpenForTest() const { return fieldMenuOpen_; }
    int fieldMenuFieldForTest() const { return fieldMenuField_; }
    const RectF& fieldMenuRectForTest() const { return fieldMenuRect_; }
    const std::vector<RectF>& fieldMenuRowsForTest() const { return fieldMenuRows_; }
    const std::vector<std::string>& fieldMenuValuesForTest() const { return fieldMenuValues_; }
    const std::vector<std::string>& fieldMenuLabelsForTest() const { return fieldMenuLabels_; }
    int fieldMenuCurrentForTest() const { return fieldMenuCurrent_; }
    int fieldMenuCursorForTest() const { return fieldMenuCursor_; }
    float fieldMenuScrollForTest() const { return fieldMenuScroll_; }
    int hoverFieldMenuForTest() const { return hoverFieldMenu_; }
    bool clickPresetFormForTest(PointF point);
    // v1.4.2 (BR-96): drives the REAL popup-first click arbitration
    // (handleClick) so the seam covers the same order as WM_LBUTTONDOWN.
    void clickForTest(PointF point);
    bool fieldMenuKeyForTest(int key);
    bool formNavigationKeyForTest(int key);
    void mouseWheelForTest(PointF point, int delta);
    std::string presetFieldShownTextForTest(PresetField field) const;
    RectF presetFieldValueRectForTest(PresetField field) const;
    bool handleEditCharacterForTest(wchar_t character);
    // v1.4.1 screenshot helper (RAC-72): opens the preset dropdown after the
    // host has shown the dialog so `--open-toolchain-presets` can capture the
    // real top-layer overlay without synthesising a click.
    void openPresetMenuForCapture();
    // v1.4.2 screenshot helper (RAC-87): opens a `▼` field dropdown after the
    // host has shown the dialog, so `--open-toolchain-field-menu` can capture
    // the real anchored top-layer list without synthesising a click. The
    // no-argument form opens the "优化等级" (Optimization) field.
    void openFieldMenuForCapture();
    void openFieldMenuForCapture(int fieldIndex);

    static constexpr wchar_t kWindowClass[] = L"NoteIDE.ToolchainDialog";

private:
    struct ButtonRect {
        RectF rect;
        int id = 0;
    };
    struct CardRect {
        RectF rect;
        std::size_t index = 0;
    };

    static LRESULT CALLBACK StaticWndProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam);
    LRESULT handleMessage(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam);
    void initializeVisuals();
    void layoutControls();
    void layoutControlsForSize(float width, float height);
    void paint();
    void populateList();  // kept for call-site compatibility (recomputes layout)
    void applyPreset(bool debugPreset);
    CompilerFamily activeFamily() const;
    void browseManualToolchain();
    void confirmL3Add(const std::filesystem::path& executable);
    void setFlagsText(std::string flags, bool notify);
    void notifyFlagsChanged();
    void handleClick(PointF point);
    void updateHoverState(PointF point);
    void selectCard(int index, bool activate);
    void ensureSelectionVisible();
    void finish(int buttonId);
    const ToolchainInfo* selectedInfo() const;
    void drawToolchainCard(D2DContext& context, const RectF& rect, const ToolchainInfo& info,
                           bool selected, bool active, bool hovered);

    // ---- v1.4.0 preset helpers ---------------------------------------------
    BuildPreset* mutableActivePreset();
    // v1.4.1 (PRESET-R10-02): `throttle` coalesces the per-keystroke host
    // serialisation during live editing; explicit commit points pass false.
    void notifyPresetsChanged(bool throttle = false);
    void syncLegacyFlagsFromActivePreset();
    // Loads the focused field's stored value into the shared edit buffer.
    void focusPresetField(int field);
    // Writes the shared edit buffer back into the focused field (per keystroke).
    void applyEditBufferToField();
    void drawPresetBar(D2DContext& context);
    // v1.4.1 (PRESET-R10-01): the dropdown is a real top-layer overlay painted
    // AFTER the whole dialog (form + action row), never inside drawPresetBar().
    void drawPresetMenuOverlay(D2DContext& context);
    void drawPresetComboText(D2DContext& context);
    void drawPresetForm(D2DContext& context);
    bool clickPresetBar(PointF point);
    bool clickPresetForm(PointF point);
    void cyclePresetField(PresetField field, int delta);
    std::string presetFieldDisplay(PresetField field) const;
    // Headless test seam: recompute geometry with the last layoutForTest() size.
    void refreshTestLayout();
    // v1.4.1 (PRESET-R10-02): explicit edit lifecycle. The shared buffer is only
    // committed on blur / field switch / Enter / preset switch / dialog OK, and
    // never overwritten per keystroke by syncLegacyFlagsFromActivePreset().
    void commitActiveEdit();
    void cancelActiveEdit();
    void insertEditText(std::string_view utf8);
    bool handleClipboardShortcut(int key);
    void notifyLiveEditChanged();
    // v1.4.1 (PRESET-R10-01): popup scroll + keyboard cursor.
    void clampPresetMenuScroll();
    void ensurePresetMenuCursorVisible();
    void scrollPresetMenu(float deltaPixels);
    bool handlePresetMenuKey(int key);
    void beginPresetRename();
    // v1.4.1 (PRESET-R10-03): toolchainId selector row.
    std::vector<std::string> toolchainChoiceIds() const;
    std::string toolchainDisplayName(const std::string& id) const;
    bool cycleToolchainField(int delta);
    std::string presetComboDisplayText() const;

    // ---- v1.4.2 (TOOLCHAIN-R11-01 / BR-96) field dropdown helpers ----------
    // Exact text the form paints for a field ("value  ▼" / "（未设置）"); shared
    // by drawPresetForm() and the headless regression seam so the ToolchainId
    // "跟随活动工具链  ▼" fix can never silently regress.
    std::string presetFieldShownText(PresetField field) const;
    FieldMenuModel buildFieldMenuModel(PresetField field) const;
    bool openFieldMenu(PresetField field);
    void closeFieldMenu();
    void layoutFieldMenu();
    void clampFieldMenuScroll();
    void ensureFieldMenuCursorVisible();
    void scrollFieldMenu(float deltaPixels);
    void applyFieldMenuSelection(int index);
    bool handleFieldMenuKey(int key);
    bool clickFieldMenu(PointF point);
    void drawFieldMenuOverlay(D2DContext& context);
    // WM_MOUSEWHEEL arbitration (also used by the headless wheel seam): while a
    // dropdown is open every wheel event is consumed; only the open menu scrolls.
    void handleMouseWheel(PointF point, int delta);
    // UTF-16 surrogate-safe input shared by WM_CHAR and the headless seam
    // (UI-R11-01 / T3.1): a high surrogate is buffered until its low half.
    bool handleEditCharacter(wchar_t character);
    // v1.4.2 keyboard traversal: enum + ToolchainId rows are no longer skipped.
    bool moveFocusToPresetField(int delta);
    // v1.4.2 (BR-96) keyboard arbitration (Esc priority, open dropdown driving,
    // Tab traversal, Space/Enter/Alt+Down activation) shared verbatim by
    // WM_KEYDOWN and the headless regression seam. Returns true when consumed;
    // an unconsumed Esc means "close the dialog".
    bool handleFormNavigationKey(int key);

    static constexpr int kFocusFieldNone = -1;
    static constexpr int kFocusRename = -2;

    HINSTANCE instance_ = nullptr;
    HWND hwnd_ = nullptr;
    HWND parent_ = nullptr;
    std::shared_ptr<const ToolchainSnapshot> snapshot_;
    std::string activeId_;
    std::string selectedId_;
    bool refreshing_ = false;
    std::string customFlags_;
    std::string statusMessage_ = "就绪";
    bool presetDebug_ = true;
    bool flagsFocused_ = false;
    bool flagsSelectAll_ = false;
    std::size_t flagsCaret_ = 0;
    std::shared_ptr<D2DContext> d2d_;
    std::unique_ptr<FontManager> ownedFonts_;
    std::unique_ptr<ThemeManager> ownedTheme_;
    std::unique_ptr<ImageAssets> ownedIcons_;
    FontManager* fonts_ = nullptr;
    ThemeManager* theme_ = nullptr;
    ImageAssets* icons_ = nullptr;
    FontManager* injectedFonts_ = nullptr;
    ThemeManager* injectedTheme_ = nullptr;
    ImageAssets* injectedIcons_ = nullptr;
    UINT dpi_ = 96;
    float scale_ = 1.0f;
    RectF headerRect_{};
    RectF listRect_{};
    RectF presetBarRect_{};
    RectF presetComboRect_{};
    RectF presetMenuRect_{};
    RectF formRect_{};
    RectF actionRowRect_{};
    RectF inputRect_{};  // focused field edit rect (IME/caret anchor)
    std::vector<ButtonRect> buttons_;
    std::vector<CardRect> cards_;
    std::vector<ButtonRect> presetButtons_;
    std::vector<RectF> presetMenuRows_;
    std::vector<RectF> fieldRects_;
    std::vector<RectF> presetPills_;  // kept for internal layout compatibility
    RectF listTrack_{};
    float listScroll_ = 0.0f;
    float listContentHeight_ = 0.0f;
    int hoverButton_ = -1;
    int hoverCard_ = -1;
    int hoverPresetButton_ = -1;
    int hoverPresetMenu_ = -1;
    int hoverField_ = -1;
    bool hoverPresetCombo_ = false;
    bool hoverInput_ = false;
    bool draggingList_ = false;
    float dragOriginY_ = 0.0f;
    float dragStartScroll_ = 0.0f;
    std::wstring composition_;
    bool running_ = true;
    int result_ = 0;
    // v1.4.0 preset manager state.
    std::vector<BuildPreset> presets_;
    std::string activePresetId_;
    bool presetMenuOpen_ = false;
    int focusField_ = kFocusFieldNone;
    // v1.4.2 (TOOLCHAIN-R11-01 / BR-96): anchored per-field dropdown state.
    bool fieldMenuOpen_ = false;
    int fieldMenuField_ = kFocusFieldNone;
    RectF fieldMenuRect_{};
    std::vector<RectF> fieldMenuRows_;
    std::vector<std::string> fieldMenuValues_;
    std::vector<std::string> fieldMenuLabels_;
    int fieldMenuCurrent_ = -1;
    int fieldMenuCursor_ = -1;
    float fieldMenuScroll_ = 0.0f;
    int hoverFieldMenu_ = -1;
    // v1.4.2 (UI-R11-01 / T3.1): buffered UTF-16 high surrogate (emoji / CJK
    // extension-B must never be split into two replacement halves).
    wchar_t pendingHighSurrogate_ = 0;
    // v1.4.1 (PRESET-R10-01/02): popup scroll/cursor + form scrolling + the
    // protected in-progress edit buffer.
    float presetMenuScroll_ = 0.0f;
    int presetMenuCursor_ = -1;
    float formScroll_ = 0.0f;
    float formContentHeight_ = 0.0f;
    RectF formTrack_{};
    std::string editOriginal_;
    std::chrono::steady_clock::time_point lastPresetNotify_{};
    float testLayoutWidth_ = 0.0f;
    float testLayoutHeight_ = 0.0f;
    Delegate delegate_;
};

}  // namespace npide::ui
