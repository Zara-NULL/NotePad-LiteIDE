// SPDX-License-Identifier: MIT
// Empty-workspace welcome page (v1.1.0 U1.5): brand mark, four quick-action
// cards, the recent-file list and a keyboard hint strip. Pure Direct2D/-
// DirectWrite painting inside the editor rectangle; no new dependency, no
// child window, no focus ripple. Clicking an entry routes through the normal
// command / document-open paths so every safety gate stays in force.
#pragma once

#include <windows.h>

#include <cstddef>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

#include "ui/UiTypes.hpp"

namespace npide::ui {

class D2DContext;
class FontManager;
class ThemeManager;
class ImageAssets;
struct Theme;

class WelcomeView {
public:
    struct Delegate {
        std::function<void()> onNewFile;
        std::function<void()> onOpenFile;
        std::function<void()> onOpenFolder;
        std::function<void()> onOpenSettings;
        std::function<void(const std::filesystem::path&)> onOpenRecent;
    };

    void initialize(FontManager* fonts, ThemeManager* theme, ImageAssets* icons);
    bool initialized() const { return fonts_ != nullptr && theme_ != nullptr; }

    void setDelegate(Delegate delegate) { delegate_ = std::move(delegate); }
    void setBounds(const RectF& bounds) { bounds_ = bounds; }
    const RectF& bounds() const { return bounds_; }
    void setVisible(bool visible);
    bool visible() const { return visible_; }
    // At most 8 entries are displayed (U1.5).
    void setRecentFiles(std::vector<std::filesystem::path> recent);
    const std::vector<std::filesystem::path>& recentFiles() const { return recent_; }
    void setVersionLabel(std::wstring label) { version_ = std::move(label); }

    // Hit-target kinds; public so the card table in the translation unit can be
    // a plain constexpr array (no per-object static).
    enum class TargetKind { None, NewFile, OpenFile, OpenFolder, Settings, Recent };

    void paint(D2DContext& context);
    // Returns true when the hovered target changed (caller repaints).
    bool onMouseMove(PointF point);
    // Returns true when a target was activated (delegate already invoked).
    bool onMouseDown(PointF point);

private:
    struct Target {
        TargetKind kind = TargetKind::None;
        RectF rect;
        std::size_t index = 0;  // recent-file index
    };

    void layout();
    int hitTest(PointF point) const;
    void drawCard(D2DContext& context, const Theme& theme, const Target& target,
                  const wchar_t* label, const wchar_t* shortcut, bool hovered);
    void drawRecentRow(D2DContext& context, const Theme& theme, const Target& target,
                       bool hovered);
    void drawHints(D2DContext& context, const Theme& theme);

    FontManager* fonts_ = nullptr;
    ThemeManager* theme_ = nullptr;
    ImageAssets* icons_ = nullptr;
    Delegate delegate_;
    RectF bounds_;
    bool visible_ = false;
    std::vector<std::filesystem::path> recent_;
    std::vector<Target> targets_;
    // UI-R6-04: single version source (compiler definition from CMake).
    std::wstring version_ = L"v" NPIDE_VERSION_STRING;
    int hoverTarget_ = -1;
    // Layout cache key so a paint never recomputes geometry needlessly.
    float laidOutWidth_ = -1.0f;
    float laidOutHeight_ = -1.0f;
    std::size_t laidOutRecent_ = 0;
};

}  // namespace npide::ui
