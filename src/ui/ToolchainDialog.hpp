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

    // Optional: reuse the host window's font/theme/icon singletons. Without
    // this the dialog creates its own D2D/DWrite/theme stack (self-contained).
    void setVisuals(FontManager* fonts, ThemeManager* theme, ImageAssets* icons);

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
    void paint();
    void populateList();  // kept for call-site compatibility (recomputes layout)
    void applyPreset(bool debugPreset);
    CompilerFamily activeFamily() const;
    void browseManualToolchain();
    void confirmL3Add(const std::filesystem::path& executable);
    void setFlagsText(std::string flags, bool notify);
    void notifyFlagsChanged();
    void handleClick(PointF point);
    void selectCard(int index, bool activate);
    void ensureSelectionVisible();
    void finish(int buttonId);
    const ToolchainInfo* selectedInfo() const;
    void drawToolchainCard(D2DContext& context, const RectF& rect, const ToolchainInfo& info,
                           bool selected, bool active, bool hovered);

    // ---- v1.4.0 preset helpers ---------------------------------------------
    BuildPreset* mutableActivePreset();
    void notifyPresetsChanged();
    void syncLegacyFlagsFromActivePreset();
    // Loads the focused field's stored value into the shared edit buffer.
    void focusPresetField(int field);
    // Writes the shared edit buffer back into the focused field (per keystroke).
    void applyEditBufferToField();
    void drawPresetBar(D2DContext& context);
    void drawPresetForm(D2DContext& context);
    bool clickPresetBar(PointF point);
    bool clickPresetForm(PointF point);
    void cyclePresetField(PresetField field, int delta);
    std::string presetFieldDisplay(PresetField field) const;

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
    Delegate delegate_;
};

}  // namespace npide::ui
