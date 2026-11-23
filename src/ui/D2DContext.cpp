// SPDX-License-Identifier: MIT
// Direct2D / DirectWrite device context implementation.
#include "ui/D2DContext.hpp"

#include <algorithm>
#include <cmath>
#include <string>

#pragma comment(lib, "d2d1.lib")
#pragma comment(lib, "dwrite.lib")

namespace npide::ui {
namespace {

constexpr std::size_t kBrushCacheLimit = 256;

bool IsRecreateTarget(HRESULT hr) { return hr == D2DERR_RECREATE_TARGET; }

}  // namespace

D2DContext::~D2DContext() { shutdown(); }

bool D2DContext::initialize(HWND window, std::string* error) {
    window_ = window;
    LARGE_INTEGER pf{}, ps{}; ::QueryPerformanceFrequency(&pf); ::QueryPerformanceCounter(&ps);
    const auto mark = [&](const char* stage) {
        if (::GetEnvironmentVariableW(L"NPIDE_D2D_PROFILE", nullptr, 0) == 0) return;
        LARGE_INTEGER now{}; ::QueryPerformanceCounter(&now);
        std::fprintf(stderr, "[d2d] %-22s %7.2f ms\n", stage,
                     (now.QuadPart - ps.QuadPart) * 1000.0 / pf.QuadPart);
        std::fflush(stderr);
    };
    if (!factory_) {
        const HRESULT hr = D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED,
                                             factory_.GetAddressOf());
        if (FAILED(hr)) {
            if (error) *error = "D2D1CreateFactory failed";
            return false;
        }
    }
    mark("D2D1CreateFactory");
    if (!dwrite_) {
        const HRESULT hr = DWriteCreateFactory(
            DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
            reinterpret_cast<IUnknown**>(dwrite_.GetAddressOf()));
        if (FAILED(hr)) {
            if (error) *error = "DWriteCreateFactory failed";
            return false;
        }
    }
    mark("DWriteCreateFactory");
    const bool targetOk = createTarget(window);
    mark("CreateHwndRenderTarget");
    return targetOk;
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

    // Startup / memory determinism (NFR-01): a text editor does not need a
    // discrete GPU. Hardware device creation on hybrid-GPU / virtual-display
    // laptops costs 150-200 ms and ~28 MB before the first frame; Direct2D on
    // WARP renders this viewport at well over 60 fps and starts in ~25 ms.
    // Override with NPIDE_D2D_MODE=hw (hardware) or =default (let D2D choose).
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
        static_cast<float>(dpi_), static_cast<float>(dpi_),
        D2D1_RENDER_TARGET_USAGE_NONE, D2D1_FEATURE_LEVEL_DEFAULT);
    const D2D1_HWND_RENDER_TARGET_PROPERTIES hwndProps =
        D2D1::HwndRenderTargetProperties(window, D2D1::SizeU(widthPx_, heightPx_),
                                         D2D1_PRESENT_OPTIONS_IMMEDIATELY);
    const HRESULT hr = factory_->CreateHwndRenderTarget(props, hwndProps, target_.GetAddressOf());
    if (FAILED(hr)) {
        releaseTarget();
        return false;
    }
    target_->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    target_->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_CLEARTYPE);
    brushCache_.clear();
    gradientCache_.clear();
    return true;
}

void D2DContext::releaseTarget() {
    brushCache_.clear();
    gradientCache_.clear();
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
    if (target_) target_->Resize(D2D1::SizeU(widthPx_, heightPx_));
}

bool D2DContext::onDpiChanged(float dpi, UINT widthPx, UINT heightPx) {
    const UINT newDpi = static_cast<UINT>(std::lround(dpi));
    dpi_ = newDpi == 0 ? 96 : newDpi;
    widthPx_ = std::max<UINT>(1, widthPx);
    heightPx_ = std::max<UINT>(1, heightPx);
    if (!target_) return createTarget(window_);
    target_->SetDpi(static_cast<float>(dpi_), static_cast<float>(dpi_));
    target_->Resize(D2D1::SizeU(widthPx_, heightPx_));
    return true;
}

bool D2DContext::beginDraw() {
    if (!target_) return false;
    target_->BeginDraw();
    target_->SetTransform(D2D1::Matrix3x2F::Identity());
    drawing_ = true;
    return true;
}

bool D2DContext::endDraw() {
    if (!target_ || !drawing_) return false;
    drawing_ = false;
    const HRESULT hr = target_->EndDraw();
    if (SUCCEEDED(hr)) return true;
    if (IsRecreateTarget(hr)) {
        // Recreate lazily on the next frame.
        return createTarget(window_);
    }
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
    if (!format) return measure;
    ::Microsoft::WRL::ComPtr<IDWriteTextLayout> layout;
    const std::wstring owned(text);
    const float layoutWidth = wrap ? std::max(1.0f, maxWidth) : 1.0e6f;
    if (FAILED(dwrite_->CreateTextLayout(owned.c_str(), static_cast<UINT32>(owned.size()), format,
                                         layoutWidth, 1.0e6f, layout.GetAddressOf()))) {
        return measure;
    }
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
