// SPDX-License-Identifier: MIT
// DirectWrite font management (UI-04): programming font fallback chain
// (Cascadia Mono -> Consolas -> Courier New), Chinese UI fallback
// (Microsoft YaHei UI -> Segoe UI), icon font, Per-Monitor V2 sizing and a
// text format cache keyed by (size, weight, family-class).
#pragma once

#include <windows.h>

#include <dwrite.h>
#include <wrl/client.h>

#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>

#include "core/Settings.hpp"

namespace npide::ui {

class FontManager {
public:
    FontManager() = default;
    ~FontManager();

    FontManager(const FontManager&) = delete;
    FontManager& operator=(const FontManager&) = delete;

    bool initialize(IDWriteFactory* factory, const EditorSettings& settings, float dpiScale);
    void setDpiScale(float scale);
    void updateSettings(const EditorSettings& settings);
    void shutdown();

    float dpiScale() const { return dpiScale_; }
    static float PointsToDip(float points, float dpiScale) {
        return points * (96.0f / 72.0f) * dpiScale;
    }

    // ---- ready-to-use formats -------------------------------------------
    IDWriteTextFormat* ui();        // 12 pt UI label
    IDWriteTextFormat* uiSmall();   // 10.5 pt secondary label
    IDWriteTextFormat* uiBold();    // 12 pt semibold
    IDWriteTextFormat* editor();    // configured editor font
    IDWriteTextFormat* icon();      // Segoe Fluent Icons fallback chain
    IDWriteTextFormat* mono(float dipSize, DWRITE_FONT_WEIGHT weight = DWRITE_FONT_WEIGHT_NORMAL);
    IDWriteTextFormat* font(float dipSize, bool monospace,
                            DWRITE_FONT_WEIGHT weight = DWRITE_FONT_WEIGHT_NORMAL);

    // ---- metrics ----------------------------------------------------------
    float editorFontSizeDip() const;
    // R3.3 / BR-08: metrics are materialised lazily on first use (the first
    // paint needs them anyway, but nothing is created during startup).
    float editorLineHeight();
    float editorAscent();
    float editorCharWidth();
    float uiLineHeight();
    const std::wstring& monoFamily() const { return monoFamily_; }
    const std::wstring& uiFamily() const { return uiFamily_; }
    bool ligaturesEnabled() const { return settings_.ligatures; }
    const EditorSettings& settings() const { return settings_; }

    // ---- measuring ---------------------------------------------------------
    float measureWidth(std::wstring_view text, IDWriteTextFormat* format);
    float measureWidth(std::string_view utf8, IDWriteTextFormat* format);
    float measureHeight(std::wstring_view text, IDWriteTextFormat* format, float maxWidth,
                        bool wrap);

private:
    IDWriteTextFormat* createFormat(bool monospace, float dipSize, DWRITE_FONT_WEIGHT weight);
    IDWriteTextFormat* formatFor(bool monospace, float dipSize, DWRITE_FONT_WEIGHT weight);
    void rebuild();
    void ensureFamilies();
    void ensureEditorMetrics();
    void refreshMetrics();

    ::Microsoft::WRL::ComPtr<IDWriteFactory> factory_;
    std::unordered_map<std::uint64_t, ::Microsoft::WRL::ComPtr<IDWriteTextFormat>> cache_;
    EditorSettings settings_;
    float dpiScale_ = 1.0f;
    std::wstring monoFamily_;
    std::wstring uiFamily_;
    std::wstring iconFamily_;
    float editorLineHeight_ = 20.0f;
    float editorAscent_ = 15.0f;
    float editorCharWidth_ = 9.0f;
    float uiLineHeight_ = 20.0f;
    bool familiesResolved_ = false;
    bool metricsReady_ = false;
    ::Microsoft::WRL::ComPtr<IDWriteTextFormat> editorFormat_;
    ::Microsoft::WRL::ComPtr<IDWriteTextFormat> uiFormat_;
    ::Microsoft::WRL::ComPtr<IDWriteTextFormat> uiSmallFormat_;
    ::Microsoft::WRL::ComPtr<IDWriteTextFormat> uiBoldFormat_;
    ::Microsoft::WRL::ComPtr<IDWriteTextFormat> iconFormat_;
};

}  // namespace npide::ui
