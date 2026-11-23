// SPDX-License-Identifier: MIT
// Direct2D / DirectWrite device context for the main window: factory lifetime,
// chrome render target, brush cache, text format/layout helpers and clipping.
// Coordinates are DIPs; the render target carries the per-monitor DPI so
// everything scales crisply on 100%-300% displays (UI-04).
//
// Two rendering back-ends are supported:
//  * Default (product): classic opaque ID2D1HwndRenderTarget. It wins the
//    NFR-01 P0 startup budget (~70 ms vs ~230 ms) and the RAC-11 memory gate,
//    so it is used whenever NPIDE_RENDERER is unset / hwnd / default.
//  * Opt-in: DirectComposition swap chain (D3D11 + DXGI flip model +
//    IDCompositionDevice) with premultiplied alpha for real DWM Mica
//    (R1.5 / UI-DEF-05), enabled explicitly with NPIDE_RENDERER=composition.
//    If the composition device cannot be created it falls back automatically.
//    Note: DPI-aware PrintWindow cannot capture a composition window, so the
//    screenshot tooling should run with the default (hwnd) renderer.
#pragma once

#include <windows.h>

#include <d2d1.h>
#include <d2d1_1.h>
#include <dcomp.h>
#include <d3d11.h>
#include <dwrite.h>
#include <dxgi1_2.h>
#include <wrl/client.h>

#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "ui/UiTypes.hpp"

namespace npide::ui {

struct TextMeasure {
    float width = 0.0f;
    float height = 0.0f;
    std::uint32_t lineCount = 0;
};

class D2DContext {
public:
    D2DContext() = default;
    ~D2DContext();

    D2DContext(const D2DContext&) = delete;
    D2DContext& operator=(const D2DContext&) = delete;

    // Creates the factories (once) and the render target. Tries the composition
    // back-end unless NPIDE_RENDERER=hwnd is set; falls back to HwndRenderTarget
    // on any failure.
    bool initialize(HWND window, std::string* error = nullptr);
    bool createTarget(HWND window);
    void shutdown();
    void releaseTarget();
    bool valid() const { return target_ != nullptr; }
    // True when the DirectComposition back-end is active (Mica transparency).
    bool composited() const { return composited_; }

    void onSize(UINT widthPx, UINT heightPx);
    // Re-applies the monitor DPI to the render target and resizes.
    bool onDpiChanged(float dpi, UINT widthPx, UINT heightPx);
    UINT dpi() const { return dpi_; }
    // Validation hook (NPIDE_DEBUG_DPI): force the render target/layout DPI
    // without moving the window, so DPI screenshots can be produced on any
    // monitor. Only used by the screenshot tooling.
    void forceDpi(UINT dpi);
    float scale() const { return static_cast<float>(dpi_) / 96.0f; }

    ID2D1Factory* factory() const { return factory_.Get(); }
    IDWriteFactory* dwriteFactory() const { return dwrite_.Get(); }
    ID2D1RenderTarget* target() const { return target_.Get(); }

    bool beginDraw();
    // Returns false when the target was lost and had to be recreated.
    bool endDraw();

    // ---- painting helpers ------------------------------------------------
    void clear(D2D1_COLOR_F color);
    void fillRect(const RectF& rect, D2D1_COLOR_F color);
    void fillRoundedRect(const RectF& rect, float radius, D2D1_COLOR_F color);
    void strokeRect(const RectF& rect, D2D1_COLOR_F color, float width = 1.0f);
    void strokeRoundedRect(const RectF& rect, float radius, D2D1_COLOR_F color,
                           float width = 1.0f);
    void drawLine(PointF a, PointF b, D2D1_COLOR_F color, float width = 1.0f);
    void fillCircle(PointF center, float radius, D2D1_COLOR_F color);
    void strokeCircle(PointF center, float radius, D2D1_COLOR_F color, float width = 1.0f);
    void fillVerticalGradient(const RectF& rect, D2D1_COLOR_F top, D2D1_COLOR_F bottom,
                              bool rounded = false, float radius = 0.0f);
    void fillEllipse(const RectF& rect, D2D1_COLOR_F color);

    // ---- text -------------------------------------------------------------
    void drawText(std::wstring_view text, IDWriteTextFormat* format, const RectF& rect,
                  D2D1_COLOR_F color, DWRITE_TEXT_ALIGNMENT align = DWRITE_TEXT_ALIGNMENT_LEADING,
                  DWRITE_PARAGRAPH_ALIGNMENT valign = DWRITE_PARAGRAPH_ALIGNMENT_NEAR,
                  bool wrap = false, bool clip = true);
    void drawText(std::string_view utf8, IDWriteTextFormat* format, const RectF& rect,
                  D2D1_COLOR_F color, DWRITE_TEXT_ALIGNMENT align = DWRITE_TEXT_ALIGNMENT_LEADING,
                  DWRITE_PARAGRAPH_ALIGNMENT valign = DWRITE_PARAGRAPH_ALIGNMENT_NEAR,
                  bool wrap = false, bool clip = true);
    void drawTextLayout(IDWriteTextLayout* layout, PointF origin, D2D1_COLOR_F color);
    // Draws a single line clipped with a trailing ellipsis (…) when the text is
    // wider than `rect`. Used for file-tree names and the status-bar toolchain
    // capsule (UI-NEW-02). The trimming sign is cached per text format.
    void drawTextEllipsis(
        std::wstring_view text, IDWriteTextFormat* format, const RectF& rect,
        D2D1_COLOR_F color, DWRITE_TEXT_ALIGNMENT align = DWRITE_TEXT_ALIGNMENT_LEADING,
        DWRITE_PARAGRAPH_ALIGNMENT valign = DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    void drawTextEllipsis(
        std::string_view utf8, IDWriteTextFormat* format, const RectF& rect,
        D2D1_COLOR_F color, DWRITE_TEXT_ALIGNMENT align = DWRITE_TEXT_ALIGNMENT_LEADING,
        DWRITE_PARAGRAPH_ALIGNMENT valign = DWRITE_PARAGRAPH_ALIGNMENT_CENTER);

    // Creates a layout with the given max width; caller owns the reference.
    HRESULT createTextLayout(std::wstring_view text, IDWriteTextFormat* format, float maxWidth,
                             IDWriteTextLayout** outLayout);
    TextMeasure measureText(std::wstring_view text, IDWriteTextFormat* format, float maxWidth,
                            bool wrap);
    TextMeasure measureText(std::string_view utf8, IDWriteTextFormat* format, float maxWidth,
                            bool wrap);

    // ---- clipping ----------------------------------------------------------
    void pushClip(const RectF& rect);
    void popClip();

    // ---- brush cache -------------------------------------------------------
    ID2D1SolidColorBrush* brush(D2D1_COLOR_F color);
    ID2D1SolidColorBrush* brush(std::uint32_t rgb) { return brush(ColorHex(rgb)); }
    IDWriteInlineObject* ellipsisSignFor(IDWriteTextFormat* format);

    static std::wstring Utf8ToWideText(std::string_view utf8);

private:
    void setTransformIdentity();
    void releaseCompositionResources();

    // Composition back-end (D3D11 + DXGI swap chain + DirectComposition).
    bool initializeComposition(HWND window);
    bool createSwapChainTargets(UINT widthPx, UINT heightPx);
    void presentCompositionFrame();

    ::Microsoft::WRL::ComPtr<ID2D1Factory1> factory_;
    ::Microsoft::WRL::ComPtr<IDWriteFactory> dwrite_;
    ::Microsoft::WRL::ComPtr<ID2D1RenderTarget> target_;          // active target
    ::Microsoft::WRL::ComPtr<ID2D1HwndRenderTarget> hwndTarget_;  // legacy path
    // Composition path.
    ::Microsoft::WRL::ComPtr<ID3D11Device> d3dDevice_;
    ::Microsoft::WRL::ComPtr<IDXGISwapChain1> swapChain_;
    ::Microsoft::WRL::ComPtr<ID2D1Device> d2dDevice_;
    ::Microsoft::WRL::ComPtr<ID2D1DeviceContext> deviceContext_;
    ::Microsoft::WRL::ComPtr<ID2D1Bitmap1> swapChainBitmap_;
    ::Microsoft::WRL::ComPtr<IDCompositionDevice> compositionDevice_;
    ::Microsoft::WRL::ComPtr<IDCompositionTarget> compositionTarget_;
    ::Microsoft::WRL::ComPtr<IDCompositionVisual> compositionVisual_;
    bool composited_ = false;
    HWND window_ = nullptr;
    UINT dpi_ = 96;
    UINT widthPx_ = 0;
    UINT heightPx_ = 0;
    bool drawing_ = false;
    std::unordered_map<std::uint32_t, ::Microsoft::WRL::ComPtr<ID2D1SolidColorBrush>>
        brushCache_;
    std::unordered_map<std::uint64_t, ::Microsoft::WRL::ComPtr<ID2D1LinearGradientBrush>>
        gradientCache_;
    std::unordered_map<IDWriteTextFormat*, ::Microsoft::WRL::ComPtr<IDWriteInlineObject>>
        ellipsisSignCache_;
};

}  // namespace npide::ui
