// SPDX-License-Identifier: MIT
// Original vector icon set drawn with Direct2D primitives (SB-L02: no assets
// are extracted from any system application; every glyph is drawn in code).
#pragma once

#include <windows.h>

#include <d2d1.h>
#include <wrl/client.h>

#include <unordered_map>

#include "ui/UiTypes.hpp"

namespace npide::ui {

class D2DContext;

enum class IconId : std::uint8_t {
    App = 0,
    File,
    FileCode,
    Folder,
    FolderOpen,
    ChevronDown,
    ChevronRight,
    Close,
    Minimize,
    Maximize,
    Restore,
    Error,
    Warning,
    Info,
    Lightbulb,
    Build,
    Run,
    Stop,
    Settings,
    Sun,
    Moon,
    Search,
    Shield,
    Check,
    Refresh,
    Plus,
    Toolchain,
    Terminal,
    Symbol,
    Menu,
    Save,
    NewFile,
};

class ImageAssets {
public:
    ImageAssets() = default;

    void initialize(D2DContext* context);
    // Draws a 16x16-design-unit icon into `box` (keeps aspect, centred).
    void draw(D2DContext& context, IconId id, const RectF& box, D2D1_COLOR_F color);
    // Small filled status dot used by the status bar / problems list.
    void drawStatusDot(D2DContext& context, const RectF& box, D2D1_COLOR_F color);

private:
    ID2D1PathGeometry* triangle();
    D2DContext* context_ = nullptr;
    ::Microsoft::WRL::ComPtr<ID2D1PathGeometry> triangle_;
};

}  // namespace npide::ui
