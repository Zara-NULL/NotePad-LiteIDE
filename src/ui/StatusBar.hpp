// SPDX-License-Identifier: MIT
// Status bar (NP-05 / UI-03): caret position, selection size, encoding, EOL,
// language, diagnostic counts, toolchain capsule and build / run buttons.
#pragma once

#include <windows.h>

#include <functional>
#include <string>
#include <vector>

#include "ui/UiTypes.hpp"

namespace npide::ui {

class D2DContext;
class FontManager;
class ThemeManager;
class ImageAssets;

struct StatusState {
    std::size_t line = 1;          // 1-based
    std::size_t column = 1;        // 1-based
    std::size_t selectionChars = 0;
    std::string encoding = "UTF-8";
    std::string lineEnding = "CRLF";
    std::string language = "Plain Text";
    std::string indent = "Spaces: 4";
    std::string toolchainLabel = "未检测工具链";
    // 0 = unknown, 1 = L1 official/system, 2 = L2 user-approved, 3 = L3 manual
    // (high risk). Drives the safety dot in front of the toolchain capsule.
    int toolchainTrust = 0;
    std::string lspLabel;
    int errorCount = 0;
    int warningCount = 0;
    bool building = false;
    bool canRun = false;
    bool readOnly = false;
    bool degraded = false;
    bool trusted = true;
};

class StatusBar {
public:
    enum Region : int {
        RegionNone = 0,
        RegionPosition = 1,
        RegionSelection = 2,
        RegionDiagnostics = 3,
        RegionEncoding = 4,
        RegionLineEnding = 5,
        RegionLanguage = 6,
        RegionIndent = 7,
        RegionToolchain = 8,
        RegionLsp = 9,
        RegionBuild = 10,
        RegionRun = 11,
        RegionTrust = 12,
        RegionMessage = 13,
    };

    struct Delegate {
        std::function<void(int region)> onRegionClick;
    };

    void initialize(FontManager* fonts, ThemeManager* theme, ImageAssets* icons);
    void setDelegate(Delegate delegate) { delegate_ = std::move(delegate); }
    void setBounds(const RectF& bounds) { bounds_ = bounds; }
    const RectF& bounds() const { return bounds_; }
    void setState(StatusState state) { state_ = std::move(state); }
    const StatusState& state() const { return state_; }
    void setTransientMessage(std::string message) { message_ = std::move(message); }
    const std::string& transientMessage() const { return message_; }

    void paint(D2DContext& context);
    // True while the smooth build pulse needs periodic repaints (the host
    // window may drive a low-frequency timer only while this is true).
    bool needsAnimation() const { return state_.building; }
    bool onMouseMove(PointF point);
    bool onMouseDown(PointF point);
    bool contains(PointF point) const { return bounds_.contains(point); }
    int regionAt(PointF point) const;
    // Client-DIP rectangle of a previously painted region (UI-R4-01). Returns
    // false when that region was not drawn in the last frame.
    bool regionRect(int region, RectF* out) const;

private:
    void addRegion(int id, const RectF& rect);
    FontManager* fonts_ = nullptr;
    ThemeManager* theme_ = nullptr;
    ImageAssets* icons_ = nullptr;
    Delegate delegate_;
    RectF bounds_;
    StatusState state_;
    std::string message_;
    std::vector<HitRegion> regions_;
    int hoverRegion_ = RegionNone;
};

}  // namespace npide::ui
