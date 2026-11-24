// SPDX-License-Identifier: MIT
// Toolchain manager dialog (FR-28 / W5.6 / v1.1.0 GUI-DLG-01): fully
// Direct2D/DirectWrite self-drawn themed window (no LISTBOX / DEFAULT_GUI_FONT
// / white background brush). Three regions: toolchain cards (name/version/
// arch/L1-L2-L3 trust badge/cache-ready marker), Debug/Release preset pills +
// custom flags input, and the probe status / refresh / activate / browse-add-L3
// / close action row. The L3 manual-add high-risk confirmation is preserved
// with the safe default focus on "取消".
#pragma once

#include <windows.h>

#include <functional>
#include <memory>
#include <string>
#include <vector>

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
    RectF flagsRowRect_{};
    RectF inputRect_{};
    RectF actionRowRect_{};
    std::vector<ButtonRect> buttons_;
    std::vector<CardRect> cards_;
    std::vector<RectF> presetPills_;
    RectF listTrack_{};
    float listScroll_ = 0.0f;
    float listContentHeight_ = 0.0f;
    int hoverButton_ = -1;
    int hoverCard_ = -1;
    bool hoverInput_ = false;
    bool draggingList_ = false;
    float dragOriginY_ = 0.0f;
    float dragStartScroll_ = 0.0f;
    std::wstring composition_;
    bool running_ = true;
    int result_ = 0;
    Delegate delegate_;
};

}  // namespace npide::ui
