// SPDX-License-Identifier: MIT
// Direct2D / DirectWrite device context implementation. Default back-end is a
// DirectComposition swap chain (premultiplied alpha) so DWM Mica can show
// through the custom chrome; the legacy HwndRenderTarget stays available via
// NPIDE_RENDERER=hwnd or automatic fallback (R1.5 / UI-DEF-05).
#include "ui/D2DContext.hpp"

#include <algorithm>
#include <cmath>
#include <string>

#pragma comment(lib, "d2d1.lib")
#pragma comment(lib, "dwrite.lib")
#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "dcomp.lib")

namespace npide::ui {
namespace {

constexpr std::size_t kBrushCacheLimit = 256;

bool IsRecreateTarget(HRESULT hr) { return hr == D2DERR_RECREATE_TARGET; }

// NFR-01 P0 wins over UI-DEF-05 P1: the opaque HwndRenderTarget is the product
// default (fastest startup / lowest private memory). The DirectComposition Mica
// back-end is an explicit opt-in: NPIDE_RENDERER=composition.
bool CompositionRequestedByEnvironment() {
    wchar_t mode[32]{};
    const DWORD count = ::GetEnvironmentVariableW(L"NPIDE_RENDERER", mode, 32);
    if (count == 0) return false;
    return mode[0] == L'c' || mode[0] == L'C';
}

}  // namespace

D2DContext::~D2DContext() { shutdown(); }

bool D2DContext::initialize(HWND window, std::string* error) {
    window_ = window;
    if (!factory_) {
        D2D1_FACTORY_OPTIONS options{};
        const HRESULT hr = D2D1CreateFactory(
            D2D1_FACTORY_TYPE_SINGLE_THREADED, __uuidof(ID2D1Factory1), &options,
            reinterpret_cast<void**>(factory_.GetAddressOf()));
        if (FAILED(hr)) {
            if (error) *error = "D2D1CreateFactory failed";
            return false;
        }
    }
    if (!dwrite_) {
        const HRESULT hr = DWriteCreateFactory(
            DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
            reinterpret_cast<IUnknown**>(dwrite_.GetAddressOf()));
        if (FAILED(hr)) {
            if (error) *error = "DWriteCreateFactory failed";
            return false;
        }
    }
    if (CompositionRequestedByEnvironment()) {
        if (initializeComposition(window)) return true;
    }
    if (!createTarget(window)) {
        if (error) *error = "no usable Direct2D render target";
        return false;
    }
    return true;
}

bool D2DContext::initializeComposition(HWND window) {
    releaseTarget();
    if (!factory_ || !window) return false;
    RECT client{};
    ::GetClientRect(window, &client);
    widthPx_ = static_cast<UINT>(std::max<LONG>(1, client.right - client.left));
    heightPx_ = static_cast<UINT>(std::max<LONG>(1, client.bottom - client.top));
    dpi_ = ::GetDpiForWindow(window);
    if (dpi_ == 0) dpi_ = 96;

    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0,
                                        D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0};
    ::Microsoft::WRL::ComPtr<ID3D11DeviceContext> immediateContext;
    D3D_FEATURE_LEVEL featureLevel = D3D_FEATURE_LEVEL_10_0;
    const UINT deviceFlags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
    HRESULT hr = ::D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, deviceFlags,
                                     levels, static_cast<UINT>(std::size(levels)),
                                     D3D11_SDK_VERSION, d3dDevice_.GetAddressOf(), &featureLevel,
                                     immediateContext.GetAddressOf());
    if (FAILED(hr)) {
        // Software rasterizer fallback: enough for a text editor and available
        // on every Windows 10/11 machine (incl. remote sessions).
        hr = ::D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, deviceFlags, levels,
                                 static_cast<UINT>(std::size(levels)), D3D11_SDK_VERSION,
                                 d3dDevice_.GetAddressOf(), &featureLevel,
                                 immediateContext.GetAddressOf());
    }
    if (FAILED(hr) || !d3dDevice_) {
        releaseCompositionResources();
        return false;
    }
    ::Microsoft::WRL::ComPtr<IDXGIDevice> dxgiDevice;
    hr = d3dDevice_.As(&dxgiDevice);
    if (FAILED(hr) || !dxgiDevice) {
        releaseCompositionResources();
        return false;
    }
    ::Microsoft::WRL::ComPtr<ID2D1Device> d2dDevice;
    if (FAILED(factory_->CreateDevice(dxgiDevice.Get(), d2dDevice.GetAddressOf()))) {
        releaseCompositionResources();
        return false;
    }
    d2dDevice_ = d2dDevice;
    if (FAILED(d2dDevice_->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE,
                                               deviceContext_.GetAddressOf()))) {
        releaseCompositionResources();
        return false;
    }
    deviceContext_->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    // ClearType is only valid on opaque targets; a premultiplied composition
    // swap chain must use grayscale antialiasing for readable text.
    deviceContext_->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);

    ::Microsoft::WRL::ComPtr<IDXGIAdapter> adapter;
    if (FAILED(dxgiDevice->GetAdapter(adapter.GetAddressOf())) || !adapter) {
        releaseCompositionResources();
        return false;
    }
    ::Microsoft::WRL::ComPtr<IDXGIFactory2> dxgiFactory;
    if (FAILED(adapter->GetParent(IID_PPV_ARGS(dxgiFactory.GetAddressOf()))) || !dxgiFactory) {
        releaseCompositionResources();
        return false;
    }
    DXGI_SWAP_CHAIN_DESC1 description{};
    description.Width = widthPx_;
    description.Height = heightPx_;
    description.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    description.Stereo = FALSE;
    description.SampleDesc.Count = 1;
    description.SampleDesc.Quality = 0;
    description.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    description.BufferCount = 2;
    description.Scaling = DXGI_SCALING_STRETCH;
    description.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
    description.AlphaMode = DXGI_ALPHA_MODE_PREMULTIPLIED;
    description.Flags = 0;
    if (FAILED(dxgiFactory->CreateSwapChainForComposition(d3dDevice_.Get(), &description, nullptr,
                                                          swapChain_.GetAddressOf()))) {
        releaseCompositionResources();
        return false;
    }
    ::Microsoft::WRL::ComPtr<IDCompositionDevice> compositionDevice;
    if (FAILED(::DCompositionCreateDevice(dxgiDevice.Get(), __uuidof(IDCompositionDevice),
                                          reinterpret_cast<void**>(
                                              compositionDevice.GetAddressOf())))) {
        releaseCompositionResources();
        return false;
    }
    compositionDevice_ = compositionDevice;
    if (FAILED(compositionDevice_->CreateTargetForHwnd(window, TRUE,
                                                       compositionTarget_.GetAddressOf())) ||
        FAILED(compositionDevice_->CreateVisual(compositionVisual_.GetAddressOf()))) {
        releaseCompositionResources();
        return false;
    }
    if (FAILED(compositionVisual_->SetContent(swapChain_.Get())) ||
        FAILED(compositionTarget_->SetRoot(compositionVisual_.Get())) ||
        FAILED(compositionDevice_->Commit())) {
        releaseCompositionResources();
        return false;
    }
    composited_ = true;
    target_ = deviceContext_;
    if (!createSwapChainTargets(widthPx_, heightPx_)) {
        releaseTarget();
        return false;
    }
    brushCache_.clear();
    gradientCache_.clear();
    return true;
}

bool D2DContext::createSwapChainTargets(UINT widthPx, UINT heightPx) {
    if (!composited_ || !deviceContext_ || !swapChain_) return false;
    widthPx_ = std::max<UINT>(1, widthPx);
    heightPx_ = std::max<UINT>(1, heightPx);
    if (swapChainBitmap_) {
        deviceContext_->SetTarget(nullptr);
        swapChainBitmap_.Reset();
    }
    ::Microsoft::WRL::ComPtr<IDXGISurface> surface;
    if (FAILED(swapChain_->GetBuffer(0, IID_PPV_ARGS(surface.GetAddressOf()))) || !surface) {
        return false;
    }
    const D2D1_BITMAP_PROPERTIES1 properties = D2D1::BitmapProperties1(
        D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
        static_cast<float>(dpi_), static_cast<float>(dpi_));
    if (FAILED(deviceContext_->CreateBitmapFromDxgiSurface(surface.Get(), &properties,
                                                           swapChainBitmap_.GetAddressOf()))) {
        return false;
    }
    deviceContext_->SetTarget(swapChainBitmap_.Get());
    deviceContext_->SetDpi(static_cast<float>(dpi_), static_cast<float>(dpi_));
    deviceContext_->SetTransform(D2D1::Matrix3x2F::Identity());
    return true;
}

bool D2DContext::createTarget(HWND window) {
    releaseTarget();
    if (!factory_ || !window) return false;
    RECT client{};
    ::GetClientRect(window, &client);
    widthPx_ = static_cast<UINT>(std::max<LONG>(1, client.right - client.left));
    heightPx_ = static_cast<UINT>(std::max<LONG>(1, client.bottom - client.top));
    dpi_ = ::GetDpiForWindow(window);
    if (dpi_ == 0) dpi_ = 96;

    // A text editor does not need a discrete GPU; WARP starts faster and keeps
    // the empty working set small (NFR-01). Override with NPIDE_D2D_MODE=hw.
    D2D1_RENDER_TARGET_TYPE targetType = D2D1_RENDER_TARGET_TYPE_SOFTWARE;
    {
        wchar_t mode[16]{};
        const DWORD n = ::GetEnvironmentVariableW(L"NPIDE_D2D_MODE", mode, 16);
        if (n > 0 && mode[0] == L'h') targetType = D2D1_RENDER_TARGET_TYPE_HARDWARE;
        else if (n > 0 && mode[0] == L'd') targetType = D2D1_RENDER_TARGET_TYPE_DEFAULT;
    }
    const D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(
        targetType,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE),
        static_cast<float>(dpi_), static_cast<float>(dpi_), D2D1_RENDER_TARGET_USAGE_NONE,
        D2D1_FEATURE_LEVEL_DEFAULT);
    const D2D1_HWND_RENDER_TARGET_PROPERTIES hwndProps = D2D1::HwndRenderTargetProperties(
        window, D2D1::SizeU(widthPx_, heightPx_), D2D1_PRESENT_OPTIONS_IMMEDIATELY);
    ::Microsoft::WRL::ComPtr<ID2D1HwndRenderTarget> hwndTarget;
    if (FAILED(factory_->CreateHwndRenderTarget(props, hwndProps, hwndTarget.GetAddressOf()))) {
        hwndTarget_.Reset();
        target_.Reset();
        return false;
    }
    hwndTarget_ = hwndTarget;
    target_ = hwndTarget;
    composited_ = false;
    target_->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    target_->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_CLEARTYPE);
    brushCache_.clear();
    gradientCache_.clear();
    return true;
}

void D2DContext::releaseCompositionResources() {
    if (deviceContext_) {
        deviceContext_->SetTarget(nullptr);
    }
    swapChainBitmap_.Reset();
    compositionVisual_.Reset();
    compositionTarget_.Reset();
    compositionDevice_.Reset();
    swapChain_.Reset();
    deviceContext_.Reset();
    d2dDevice_.Reset();
    d3dDevice_.Reset();
    composited_ = false;
}

void D2DContext::releaseTarget() {
    brushCache_.clear();
    ellipsisSignCache_.clear();
    gradientCache_.clear();
    releaseCompositionResources();
    hwndTarget_.Reset();
    target_.Reset();
}

void D2DContext::shutdown() {
    releaseTarget();
    dwrite_.Reset();
    factory_.Reset();
    window_ = nullptr;
}

void D2DContext::onSize(UINT widthPx, UINT heightPx) {
    widthPx_ = std::max<UINT>(1, widthPx);
    heightPx_ = std::max<UINT>(1, heightPx);
    if (composited_ && swapChain_ && deviceContext_) {
        deviceContext_->SetTarget(nullptr);
        swapChainBitmap_.Reset();
        if (FAILED(swapChain_->ResizeBuffers(0, widthPx_, heightPx_, DXGI_FORMAT_UNKNOWN, 0))) {
            return;
        }
        createSwapChainTargets(widthPx_, heightPx_);
        return;
    }
    if (hwndTarget_) hwndTarget_->Resize(D2D1::SizeU(widthPx_, heightPx_));
}

bool D2DContext::onDpiChanged(float dpi, UINT widthPx, UINT heightPx) {
    const UINT newDpi = static_cast<UINT>(std::lround(dpi));
    dpi_ = newDpi == 0 ? 96 : newDpi;
    if (composited_) {
        if (widthPx != widthPx_ || heightPx != heightPx_) onSize(widthPx, heightPx);
        deviceContext_->SetDpi(static_cast<float>(dpi_), static_cast<float>(dpi_));
        createSwapChainTargets(widthPx_, heightPx_);
        return valid();
    }
    widthPx_ = std::max<UINT>(1, widthPx);
    heightPx_ = std::max<UINT>(1, heightPx);
    if (!hwndTarget_) return createTarget(window_);
    hwndTarget_->SetDpi(static_cast<float>(dpi_), static_cast<float>(dpi_));
    hwndTarget_->Resize(D2D1::SizeU(widthPx_, heightPx_));
    return true;
}

void D2DContext::forceDpi(UINT dpi) {
    dpi_ = dpi == 0 ? 96 : dpi;
    if (composited_ && deviceContext_) {
        if (swapChainBitmap_) {
            deviceContext_->SetTarget(nullptr);
            swapChainBitmap_.Reset();
        }
        deviceContext_->SetDpi(static_cast<float>(dpi_), static_cast<float>(dpi_));
        createSwapChainTargets(widthPx_, heightPx_);
        return;
    }
    if (hwndTarget_) {
        hwndTarget_->SetDpi(static_cast<float>(dpi_), static_cast<float>(dpi_));
    }
}

bool D2DContext::beginDraw() {
    if (!target_) return false;
    target_->BeginDraw();
    target_->SetTransform(D2D1::Matrix3x2F::Identity());
    drawing_ = true;
    return true;
}

void D2DContext::presentCompositionFrame() {
    if (!composited_ || !swapChain_) return;
    const HRESULT hr = swapChain_->Present(0, 0);
    if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET) {
        // Drop the composition path; the caller will fall back next frame.
        releaseCompositionResources();
        return;
    }
    if (compositionDevice_) compositionDevice_->Commit();
}

bool D2DContext::endDraw() {
    if (!target_ || !drawing_) return false;
    drawing_ = false;
    const HRESULT hr = target_->EndDraw();
    if (composited_) {
        if (FAILED(hr)) {
            if (hr == D2DERR_RECREATE_TARGET) return createSwapChainTargets(widthPx_, heightPx_);
            return false;
        }
        presentCompositionFrame();
        if (!composited_ && hwndTarget_ == nullptr) {
            // Composition device lost: rebuild the legacy target so rendering
            // continues instead of going permanently black.
            return createTarget(window_);
        }
        return true;
    }
    if (SUCCEEDED(hr)) return true;
    if (IsRecreateTarget(hr)) return createTarget(window_);
    return false;
}

void D2DContext::setTransformIdentity() {
    if (target_) target_->SetTransform(D2D1::Matrix3x2F::Identity());
}

void D2DContext::clear(D2D1_COLOR_F color) {
    if (target_) target_->Clear(color);
}

ID2D1SolidColorBrush* D2DContext::brush(D2D1_COLOR_F color) {
    if (!target_) return nullptr;
    const std::uint32_t key = ColorKey(color);
    auto it = brushCache_.find(key);
    if (it != brushCache_.end()) return it->second.Get();
    if (brushCache_.size() > kBrushCacheLimit) brushCache_.clear();
    ::Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> created;
    const D2D1_COLOR_F quantized = ColorRGBA(key);
    if (FAILED(target_->CreateSolidColorBrush(quantized, created.GetAddressOf()))) {
        return nullptr;
    }
    auto [inserted, _] = brushCache_.emplace(key, created);
    return inserted->second.Get();
}

void D2DContext::fillRect(const RectF& rect, D2D1_COLOR_F color) {
    if (!target_ || rect.empty()) return;
    target_->FillRectangle(ToD2D(rect), brush(color));
}

void D2DContext::fillRoundedRect(const RectF& rect, float radius, D2D1_COLOR_F color) {
    if (!target_ || rect.empty()) return;
    const float r = std::min({radius, rect.width() * 0.5f, rect.height() * 0.5f});
    target_->FillRoundedRectangle(D2D1::RoundedRect(ToD2D(rect), r, r), brush(color));
}

void D2DContext::strokeRect(const RectF& rect, D2D1_COLOR_F color, float width) {
    if (!target_ || rect.empty()) return;
    target_->DrawRectangle(ToD2D(rect), brush(color), width);
}

void D2DContext::strokeRoundedRect(const RectF& rect, float radius, D2D1_COLOR_F color,
                                   float width) {
    if (!target_ || rect.empty()) return;
    const float r = std::min({radius, rect.width() * 0.5f, rect.height() * 0.5f});
    target_->DrawRoundedRectangle(D2D1::RoundedRect(ToD2D(rect), r, r), brush(color), width);
}

void D2DContext::drawLine(PointF a, PointF b, D2D1_COLOR_F color, float width) {
    if (!target_) return;
    target_->DrawLine(ToD2D(a), ToD2D(b), brush(color), width);
}

void D2DContext::fillCircle(PointF center, float radius, D2D1_COLOR_F color) {
    if (!target_) return;
    target_->FillEllipse(D2D1::Ellipse(ToD2D(center), radius, radius), brush(color));
}

void D2DContext::strokeCircle(PointF center, float radius, D2D1_COLOR_F color, float width) {
    if (!target_) return;
    target_->DrawEllipse(D2D1::Ellipse(ToD2D(center), radius, radius), brush(color), width);
}

void D2DContext::fillEllipse(const RectF& rect, D2D1_COLOR_F color) {
    if (!target_ || rect.empty()) return;
    target_->FillEllipse(
        D2D1::Ellipse(D2D1::Point2F(rect.center().x, rect.center().y), rect.width() * 0.5f,
                      rect.height() * 0.5f),
        brush(color));
}

void D2DContext::fillVerticalGradient(const RectF& rect, D2D1_COLOR_F top, D2D1_COLOR_F bottom,
                                      bool rounded, float radius) {
    if (!target_ || rect.empty()) return;
    const std::uint64_t key = (static_cast<std::uint64_t>(ColorKey(top)) << 32) | ColorKey(bottom);
    ::Microsoft::WRL::ComPtr<ID2D1LinearGradientBrush> gradient;
    auto it = gradientCache_.find(key);
    if (it != gradientCache_.end()) {
        gradient = it->second;
    } else {
        if (gradientCache_.size() > 64) gradientCache_.clear();
        D2D1_GRADIENT_STOP stops[2]{};
        stops[0].position = 0.0f;
        stops[0].color = top;
        stops[1].position = 1.0f;
        stops[1].color = bottom;
        ::Microsoft::WRL::ComPtr<ID2D1GradientStopCollection> collection;
        if (FAILED(target_->CreateGradientStopCollection(stops, 2, collection.GetAddressOf()))) {
            fillRect(rect, top);
            return;
        }
        const D2D1_LINEAR_GRADIENT_BRUSH_PROPERTIES props = D2D1::LinearGradientBrushProperties(
            D2D1::Point2F(rect.left, rect.top), D2D1::Point2F(rect.left, rect.bottom));
        if (FAILED(target_->CreateLinearGradientBrush(props, collection.Get(),
                                                      gradient.GetAddressOf()))) {
            fillRect(rect, top);
            return;
        }
        gradientCache_.emplace(key, gradient);
    }
    gradient->SetStartPoint(D2D1::Point2F(rect.left, rect.top));
    gradient->SetEndPoint(D2D1::Point2F(rect.left, rect.bottom));
    if (rounded) {
        const float r = std::min({radius, rect.width() * 0.5f, rect.height() * 0.5f});
        target_->FillRoundedRectangle(D2D1::RoundedRect(ToD2D(rect), r, r), gradient.Get());
    } else {
        target_->FillRectangle(ToD2D(rect), gradient.Get());
    }
}

void D2DContext::drawTextLayout(IDWriteTextLayout* layout, PointF origin, D2D1_COLOR_F color) {
    if (!target_ || !layout) return;
    target_->DrawTextLayout(ToD2D(origin), layout, brush(color),
                            D2D1_DRAW_TEXT_OPTIONS_CLIP);
}

std::wstring D2DContext::Utf8ToWideText(std::string_view utf8) {
    if (utf8.empty()) return {};
    const int length = ::MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()),
                                             nullptr, 0);
    if (length <= 0) return {};
    std::wstring wide(static_cast<std::size_t>(length), L'\0');
    ::MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), wide.data(),
                          length);
    return wide;
}

HRESULT D2DContext::createTextLayout(std::wstring_view text, IDWriteTextFormat* format,
                                     float maxWidth, IDWriteTextLayout** outLayout) {
    if (!dwrite_ || !format || !outLayout) return E_POINTER;
    *outLayout = nullptr;
    const std::wstring owned(text);
    return dwrite_->CreateTextLayout(owned.c_str(), static_cast<UINT32>(owned.size()), format,
                                     std::max(1.0f, maxWidth), 1.0e6f, outLayout);
}

TextMeasure D2DContext::measureText(std::wstring_view text, IDWriteTextFormat* format,
                                    float maxWidth, bool wrap) {
    TextMeasure measure;
    if (!dwrite_ || !format) return measure;
    ::Microsoft::WRL::ComPtr<IDWriteTextLayout> layout;
    const std::wstring owned(text);
    const float layoutWidth = wrap ? std::max(1.0f, maxWidth) : 1.0e6f;
    if (FAILED(dwrite_->CreateTextLayout(owned.c_str(), static_cast<UINT32>(owned.size()), format,
                                         layoutWidth, 1.0e6f, layout.GetAddressOf()))) {
        return measure;
    }
    // v1.4.2 (AGENT-R11-01 / BR-93): formats are created NO_WRAP, so the layout
    // inherits single-line behaviour unless the wrapping mode is set explicitly.
    // Mirror drawText() exactly (WRAP for wrap=true) or every caller of
    // measureText() underestimates multi-line heights.
    layout->SetWordWrapping(wrap ? DWRITE_WORD_WRAPPING_WRAP : DWRITE_WORD_WRAPPING_NO_WRAP);
    DWRITE_TEXT_METRICS metrics{};
    if (SUCCEEDED(layout->GetMetrics(&metrics))) {
        measure.width = metrics.widthIncludingTrailingWhitespace;
        measure.height = metrics.height;
        measure.lineCount = metrics.lineCount;
    }
    return measure;
}

TextMeasure D2DContext::measureText(std::string_view utf8, IDWriteTextFormat* format,
                                    float maxWidth, bool wrap) {
    return measureText(Utf8ToWideText(utf8), format, maxWidth, wrap);
}

void D2DContext::drawText(std::wstring_view text, IDWriteTextFormat* format, const RectF& rect,
                          D2D1_COLOR_F color, DWRITE_TEXT_ALIGNMENT align,
                          DWRITE_PARAGRAPH_ALIGNMENT valign, bool wrap, bool clip) {
    if (!target_ || !format || text.empty() || rect.empty()) return;
    const std::wstring owned(text);
    const D2D1_DRAW_TEXT_OPTIONS options =
        clip ? D2D1_DRAW_TEXT_OPTIONS_CLIP : D2D1_DRAW_TEXT_OPTIONS_NONE;
    const DWRITE_TEXT_ALIGNMENT previousAlign = format->GetTextAlignment();
    const DWRITE_PARAGRAPH_ALIGNMENT previousValign = format->GetParagraphAlignment();
    const DWRITE_WORD_WRAPPING previousWrap = format->GetWordWrapping();
    format->SetTextAlignment(align);
    format->SetParagraphAlignment(valign);
    format->SetWordWrapping(wrap ? DWRITE_WORD_WRAPPING_WRAP : DWRITE_WORD_WRAPPING_NO_WRAP);
    target_->DrawTextW(owned.c_str(), static_cast<UINT32>(owned.size()), format, ToD2D(rect),
                       brush(color), options, DWRITE_MEASURING_MODE_NATURAL);
    format->SetTextAlignment(previousAlign);
    format->SetParagraphAlignment(previousValign);
    format->SetWordWrapping(previousWrap);
}

void D2DContext::drawText(std::string_view utf8, IDWriteTextFormat* format, const RectF& rect,
                          D2D1_COLOR_F color, DWRITE_TEXT_ALIGNMENT align,
                          DWRITE_PARAGRAPH_ALIGNMENT valign, bool wrap, bool clip) {
    drawText(Utf8ToWideText(utf8), format, rect, color, align, valign, wrap, clip);
}

IDWriteInlineObject* D2DContext::ellipsisSignFor(IDWriteTextFormat* format) {
    if (!dwrite_ || format == nullptr) return nullptr;
    const auto found = ellipsisSignCache_.find(format);
    if (found != ellipsisSignCache_.end()) return found->second.Get();
    if (ellipsisSignCache_.size() > 32) ellipsisSignCache_.clear();
    ::Microsoft::WRL::ComPtr<IDWriteInlineObject> sign;
    if (FAILED(dwrite_->CreateEllipsisTrimmingSign(format, sign.GetAddressOf()))) {
        return nullptr;
    }
    auto [inserted, ok] = ellipsisSignCache_.emplace(format, sign);
    (void)ok;
    return inserted->second.Get();
}

void D2DContext::drawTextEllipsis(std::wstring_view text, IDWriteTextFormat* format,
                                  const RectF& rect, D2D1_COLOR_F color,
                                  DWRITE_TEXT_ALIGNMENT align,
                                  DWRITE_PARAGRAPH_ALIGNMENT valign) {
    if (!target_ || !dwrite_ || format == nullptr || text.empty() || rect.empty()) return;
    IDWriteInlineObject* sign = ellipsisSignFor(format);
    const std::wstring owned(text);
    ::Microsoft::WRL::ComPtr<IDWriteTextLayout> layout;
    // The layout box must match the target rectangle: a 1e6-tall layout with
    // PARAGRAPH_ALIGNMENT_CENTER would centre the text far outside the clip box
    // (that is why the first ellipsis implementation rendered nothing).
    if (FAILED(dwrite_->CreateTextLayout(owned.c_str(), static_cast<UINT32>(owned.size()), format,
                                         std::max(1.0f, rect.width()),
                                         std::max(1.0f, rect.height()),
                                         layout.GetAddressOf()))) {
        drawText(text, format, rect, color, align, valign, false, true);
        return;
    }
    layout->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    layout->SetTextAlignment(align);
    layout->SetParagraphAlignment(valign);
    if (sign != nullptr) {
        const DWRITE_TRIMMING trimming{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
        if (FAILED(layout->SetTrimming(&trimming, sign))) {
            drawText(text, format, rect, color, align, valign, false, true);
            return;
        }
    }
    pushClip(rect);
    target_->DrawTextLayout(D2D1::Point2F(rect.left, rect.top), layout.Get(), brush(color),
                            D2D1_DRAW_TEXT_OPTIONS_NONE);
    popClip();
}

void D2DContext::drawTextEllipsis(std::string_view utf8, IDWriteTextFormat* format,
                                  const RectF& rect, D2D1_COLOR_F color,
                                  DWRITE_TEXT_ALIGNMENT align,
                                  DWRITE_PARAGRAPH_ALIGNMENT valign) {
    drawTextEllipsis(Utf8ToWideText(utf8), format, rect, color, align, valign);
}

void D2DContext::pushClip(const RectF& rect) {
    if (target_) target_->PushAxisAlignedClip(ToD2D(rect), D2D1_ANTIALIAS_MODE_ALIASED);
}

void D2DContext::popClip() {
    if (target_) target_->PopAxisAlignedClip();
}

D2D1_COLOR_F ParseColor(std::string_view text, D2D1_COLOR_F fallback) {
    std::string_view value = text;
    if (value.empty()) return fallback;
    if (value.front() == '#') value.remove_prefix(1);
    if (value.size() != 6 && value.size() != 8) return fallback;
    std::uint32_t packed = 0;
    for (const char ch : value) {
        packed <<= 4;
        if (ch >= '0' && ch <= '9') {
            packed |= static_cast<std::uint32_t>(ch - '0');
        } else if (ch >= 'a' && ch <= 'f') {
            packed |= static_cast<std::uint32_t>(ch - 'a' + 10);
        } else if (ch >= 'A' && ch <= 'F') {
            packed |= static_cast<std::uint32_t>(ch - 'A' + 10);
        } else {
            return fallback;
        }
    }
    if (value.size() == 6) {
        return ColorHex(packed, 1.0f);
    }
    return ColorRGBA(packed);
}

}  // namespace npide::ui
