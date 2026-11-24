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
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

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
    // GUI-SYS-01 / U0.1: fonts are authored in DIPs. DirectWrite text formats
    // already render through the target's DPI matrix, so converting points must
    // NOT multiply by dpiScale again (that double-scaled every UI label at
    // 150%/200%). 12 pt -> 16.0 DIP, 10.5 pt -> 14.0 DIP.
    static float PointsToDip(float points) { return points * (96.0f / 72.0f); }

    // ---- ready-to-use formats (Win11-like compact desktop density) ------
    IDWriteTextFormat* ui();        // 13.5 DIP primary UI label (~10 pt)
    IDWriteTextFormat* uiSmall();   // 12.0 DIP secondary label (~9 pt)
    IDWriteTextFormat* uiBold();    // 13.5 DIP semibold
    IDWriteTextFormat* editor();    // configured editor font (points -> DIP)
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

    // ---- v1.3.0 BR-57 / UX-R8-01: installed monospace font enumeration ----
    // Lazy, cached enumeration of the installed monospace families through the
    // DirectWrite system font collection (IDWriteFont1::IsMonospacedFont with
    // an IDWriteFontFace advance-width fallback). Names are UTF-8 and sorted
    // case-insensitively. Must be called from the UI thread because it uses the
    // shared IDWriteFactory; the result is cached (and mutex guarded) so the
    // dropdown never re-enumerates or races.
    const std::vector<std::string>& monospaceFamilies() const;
    bool isMonospaceFamilyInstalled(std::string_view family) const;
    // Dropdown model for the Settings tab popup. Empty strings are separators:
    //   [pinned custom family] [separator] [recommended installed...]
    //   [separator] [other installed monospace...]
    // `current` is pinned at the top when it is not an enumerated family so a
    // hand-written config.json family is never lost or silently replaced.
    std::vector<std::string> fontMenuChoices(
        const std::string& current, std::string_view rememberedCustom = {}) const;
    // Pure model builder (unit-testable without DirectWrite).
    static std::vector<std::string> BuildFontMenuChoices(
        const std::vector<std::string>& installed, const std::string& current,
        std::string_view rememberedCustom = {});
    static const std::vector<std::string>& RecommendedMonospaceFamilies();
    static bool FamilyNameEquals(std::string_view first, std::string_view second);

private:
    IDWriteTextFormat* createFormat(bool monospace, float dipSize, DWRITE_FONT_WEIGHT weight);
    IDWriteTextFormat* formatFor(bool monospace, float dipSize, DWRITE_FONT_WEIGHT weight);
    void rebuild();
    void ensureFamilies();
    void ensureEditorMetrics();
    void refreshMetrics();
    // BR-57: fills monospaceFamilies_ once (already mutex guarded by caller).
    void enumerateMonospaceFamilies() const;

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
    // BR-57 cache: enumerated installed monospace families (UTF-8).
    mutable std::mutex enumerationMutex_;
    mutable bool monospacesEnumerated_ = false;
    mutable std::vector<std::string> monospaceFamilies_;
};

}  // namespace npide::ui
