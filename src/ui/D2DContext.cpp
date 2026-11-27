// SPDX-License-Identifier: MIT
// Direct2D / DirectWrite device context implementation: a single opaque
// ID2D1HwndRenderTarget back-end. v1.4.5 (UX-DROP-MICA-01 / BR-111) removed the
// experimental translucent composition swap chain, its GPU flip-model pipeline
// and the NPIDE_RENDERER back-end selector for good.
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

// A Direct2D hwnd render target is an opaque BGRA8 surface. The enum value is
// pinned numerically (B8G8R8A8_UNORM == 87 in the system pixel-format table)
// because d2d1.h names it through the swap-chain format header; spelling it out
// here keeps this renderer free of any Composition pipeline dependency while
// preserving the exact previous D2D1_ALPHA_MODE_IGNORE behaviour.
using D2DPixelFormatValue = decltype(D2D1_PIXEL_FORMAT{}.format);

constexpr D2D1_PIXEL_FORMAT OpaquePixelFormat() {
    D2D1_PIXEL_FORMAT pixelFormat{};
    pixelFormat.format = static_cast<D2DPixelFormatValue>(87);  // B8G8R8A8_UNORM
    pixelFormat.alphaMode = D2D1_ALPHA_MODE_IGNORE;
    return pixelFormat;
}

}  // namespace

D2DContext::~D2DContext() { shutdown(); }

bool D2DContext::initialize(HWND window, std::string* error) {
    window_ = window;
    if (!factory_) {
        D2D1_FACTORY_OPTIONS options{};
        const HRESULT hr = D2D1CreateFactory(
            D2D1_FACTORY_TYPE_SINGLE_THREADED, __uuidof(ID2D1Factory), &options,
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
    if (!createTarget(window)) {
        if (error) *error = "no usable Direct2D render target";
        return false;
    }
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
        targetType, OpaquePixelFormat(), static_cast<float>(dpi_), static_cast<float>(dpi_),
        D2D1_RENDER_TARGET_USAGE_NONE, D2D1_FEATURE_LEVEL_DEFAULT);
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
    target_->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    target_->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_CLEARTYPE);
    brushCache_.clear();
    gradientCache_.clear();
    return true;
}

void D2DContext::releaseTarget() {
    brushCache_.clear();
    ellipsisSignCache_.clear();
    gradientCache_.clear();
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
    if (hwndTarget_) hwndTarget_->Resize(D2D1::SizeU(widthPx_, heightPx_));
}

bool D2DContext::onDpiChanged(float dpi, UINT widthPx, UINT heightPx) {
    const UINT newDpi = static_cast<UINT>(std::lround(dpi));
    dpi_ = newDpi == 0 ? 96 : newDpi;
    widthPx_ = std::max<UINT>(1, widthPx);
    heightPx_ = std::max<UINT>(1, heightPx);
    if (!hwndTarget_) return createTarget(window_);
    hwndTarget_->SetDpi(static_cast<float>(dpi_), static_cast<float>(dpi_));
    hwndTarget_->Resize(D2D1::SizeU(widthPx_, heightPx_));
    return true;
}

void D2DContext::forceDpi(UINT dpi) {
    dpi_ = dpi == 0 ? 96 : dpi;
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

bool D2DContext::endDraw() {
    if (!target_ || !drawing_) return false;
    drawing_ = false;
    const HRESULT hr = target_->EndDraw();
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
