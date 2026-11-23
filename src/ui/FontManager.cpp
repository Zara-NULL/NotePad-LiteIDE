// SPDX-License-Identifier: MIT
// DirectWrite font management implementation.
#include "ui/FontManager.hpp"

#include <algorithm>
#include <cmath>
#include <string>

#include "core/Encoding.hpp"

namespace npide::ui {
namespace {

constexpr wchar_t kMonoFamilies[][32] = {L"Cascadia Mono", L"Consolas", L"Courier New"};
constexpr wchar_t kUiFamilies[][32] = {L"Microsoft YaHei UI", L"Segoe UI", L"Arial"};
constexpr wchar_t kIconFamilies[][32] = {L"Segoe Fluent Icons", L"Segoe MDL2 Assets",
                                         L"Segoe UI Symbol"};

std::uint64_t FormatKey(bool monospace, float dipSize, DWRITE_FONT_WEIGHT weight) {
    const auto sizeKey = static_cast<std::uint64_t>(std::lround(dipSize * 20.0f));
    return (sizeKey << 12) | (static_cast<std::uint64_t>(weight & 0xFFu) << 4) |
           (monospace ? 1ull : 0ull);
}

::Microsoft::WRL::ComPtr<IDWriteTextFormat> CreateFirstAvailable(
    IDWriteFactory* factory, const wchar_t* const* families, std::size_t count, float size,
    DWRITE_FONT_WEIGHT weight) {
    ::Microsoft::WRL::ComPtr<IDWriteTextFormat> format;
    for (std::size_t i = 0; i < count; ++i) {
        const HRESULT hr = factory->CreateTextFormat(
            families[i], nullptr, weight, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
            size, L"zh-CN", format.GetAddressOf());
        if (SUCCEEDED(hr)) return format;
        format.Reset();
    }
    return format;
}

}  // namespace

FontManager::~FontManager() = default;

bool FontManager::initialize(IDWriteFactory* factory, const EditorSettings& settings,
                             float dpiScale) {
    if (factory == nullptr) return false;
    factory_ = factory;
    settings_ = settings;
    dpiScale_ = dpiScale <= 0.0f ? 1.0f : dpiScale;
    rebuild();
    return true;
}

void FontManager::shutdown() {
    familiesResolved_ = false;
    metricsReady_ = false;
    cache_.clear();
    editorFormat_.Reset();
    uiFormat_.Reset();
    uiSmallFormat_.Reset();
    uiBoldFormat_.Reset();
    iconFormat_.Reset();
    factory_.Reset();
}

void FontManager::setDpiScale(float scale) {
    const float clamped = scale <= 0.0f ? 1.0f : scale;
    if (std::fabs(clamped - dpiScale_) < 0.001f) return;
    dpiScale_ = clamped;
    rebuild();
}

void FontManager::updateSettings(const EditorSettings& settings) {
    settings_ = settings;
    rebuild();
}

void FontManager::rebuild() {
    if (!factory_) return;
    // R3.3 / BR-08: defer every DWrite object (family probe, text formats and
    // metrics layouts) until the first accessor call. Startup only stores the
    // settings; the first paint materialises exactly the formats it needs.
    cache_.clear();
    editorFormat_.Reset();
    uiFormat_.Reset();
    uiSmallFormat_.Reset();
    uiBoldFormat_.Reset();
    iconFormat_.Reset();
    metricsReady_ = false;
}

void FontManager::ensureFamilies() {
    if (familiesResolved_ || !factory_) return;
    familiesResolved_ = true;
    monoFamily_ = L"Consolas";
    {
        ::Microsoft::WRL::ComPtr<IDWriteTextFormat> format;
        for (const auto& family : kMonoFamilies) {
            format.Reset();
            if (SUCCEEDED(factory_->CreateTextFormat(family, nullptr, DWRITE_FONT_WEIGHT_NORMAL,
                                                     DWRITE_FONT_STYLE_NORMAL,
                                                     DWRITE_FONT_STRETCH_NORMAL, 12.0f, L"zh-CN",
                                                     format.GetAddressOf()))) {
                monoFamily_ = family;
                break;
            }
        }
    }
    uiFamily_ = L"Microsoft YaHei UI";
    {
        ::Microsoft::WRL::ComPtr<IDWriteTextFormat> format;
        for (const auto& family : kUiFamilies) {
            format.Reset();
            if (SUCCEEDED(factory_->CreateTextFormat(family, nullptr, DWRITE_FONT_WEIGHT_NORMAL,
                                                     DWRITE_FONT_STYLE_NORMAL,
                                                     DWRITE_FONT_STRETCH_NORMAL, 12.0f, L"zh-CN",
                                                     format.GetAddressOf()))) {
                uiFamily_ = family;
                break;
            }
        }
    }
    iconFamily_ = L"Segoe Fluent Icons";
    {
        ::Microsoft::WRL::ComPtr<IDWriteTextFormat> format;
        for (const auto& family : kIconFamilies) {
            format.Reset();
            if (SUCCEEDED(factory_->CreateTextFormat(family, nullptr, DWRITE_FONT_WEIGHT_NORMAL,
                                                     DWRITE_FONT_STYLE_NORMAL,
                                                     DWRITE_FONT_STRETCH_NORMAL, 12.0f, L"en-US",
                                                     format.GetAddressOf()))) {
                iconFamily_ = family;
                break;
            }
        }
        if (iconFamily_.empty()) iconFamily_ = L"Segoe UI";
    }
}

void FontManager::ensureEditorMetrics() {
    if (metricsReady_ || !factory_) return;
    if (!editorFormat_) {
        ensureFamilies();
        editorFormat_ = font(PointsToDip(settings_.fontSize, dpiScale_), true);
    }
    refreshMetrics();
}

IDWriteTextFormat* FontManager::createFormat(bool monospace, float dipSize,
                                             DWRITE_FONT_WEIGHT weight) {
    if (!factory_) return nullptr;
    const float size = std::max(6.0f, dipSize);
    ::Microsoft::WRL::ComPtr<IDWriteTextFormat> format;
    if (monospace) {
        const wchar_t* families[3] = {kMonoFamilies[0], kMonoFamilies[1], kMonoFamilies[2]};
        format = CreateFirstAvailable(factory_.Get(), families, 3, size, weight);
    } else {
        const wchar_t* families[3] = {kUiFamilies[0], kUiFamilies[1], kUiFamilies[2]};
        format = CreateFirstAvailable(factory_.Get(), families, 3, size, weight);
    }
    if (!format) return nullptr;
    format->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    format->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
    format->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
    return format.Detach();
}

IDWriteTextFormat* FontManager::formatFor(bool monospace, float dipSize,
                                          DWRITE_FONT_WEIGHT weight) {
    if (!factory_) return nullptr;
    ensureFamilies();
    const std::uint64_t key = FormatKey(monospace, dipSize, weight);
    const auto found = cache_.find(key);
    if (found != cache_.end()) return found->second.Get();
    if (cache_.size() > 96) cache_.clear();
    ::Microsoft::WRL::ComPtr<IDWriteTextFormat> created;
    created.Attach(createFormat(monospace, dipSize, weight));
    if (!created) return nullptr;
    auto [inserted, ok] = cache_.emplace(key, created);
    (void)ok;
    return inserted->second.Get();
}

IDWriteTextFormat* FontManager::font(float dipSize, bool monospace, DWRITE_FONT_WEIGHT weight) {
    return formatFor(monospace, dipSize, weight);
}

IDWriteTextFormat* FontManager::mono(float dipSize, DWRITE_FONT_WEIGHT weight) {
    return formatFor(true, dipSize, weight);
}

IDWriteTextFormat* FontManager::ui() {
    if (!uiFormat_) uiFormat_ = font(PointsToDip(12.0f, dpiScale_), false);
    return uiFormat_.Get();
}

IDWriteTextFormat* FontManager::uiSmall() {
    if (!uiSmallFormat_) uiSmallFormat_ = font(PointsToDip(10.5f, dpiScale_), false);
    return uiSmallFormat_.Get();
}

IDWriteTextFormat* FontManager::uiBold() {
    if (!uiBoldFormat_) {
        uiBoldFormat_ =
            font(PointsToDip(12.0f, dpiScale_), false, DWRITE_FONT_WEIGHT_SEMI_BOLD);
    }
    return uiBoldFormat_.Get();
}

IDWriteTextFormat* FontManager::editor() {
    if (!editorFormat_) {
        ensureFamilies();
        editorFormat_ = font(PointsToDip(settings_.fontSize, dpiScale_), true);
    }
    return editorFormat_.Get();
}

IDWriteTextFormat* FontManager::icon() {
    if (!iconFormat_) iconFormat_ = font(PointsToDip(13.0f, dpiScale_), false);
    return iconFormat_.Get();
}

float FontManager::editorLineHeight() {
    ensureEditorMetrics();
    return editorLineHeight_;
}

float FontManager::editorAscent() {
    ensureEditorMetrics();
    return editorAscent_;
}

float FontManager::editorCharWidth() {
    ensureEditorMetrics();
    return editorCharWidth_;
}

float FontManager::uiLineHeight() {
    ensureEditorMetrics();
    if (!metricsReady_) return uiLineHeight_;
    return uiLineHeight_;
}

float FontManager::editorFontSizeDip() const {
    return PointsToDip(settings_.fontSize, dpiScale_);
}

void FontManager::refreshMetrics() {
    metricsReady_ = true;
    editorLineHeight_ = std::max(12.0f, PointsToDip(settings_.fontSize, dpiScale_) * 1.36f);
    editorAscent_ = editorLineHeight_ * 0.78f;
    editorCharWidth_ = std::max(4.0f, PointsToDip(settings_.fontSize, dpiScale_) * 0.6f);
    uiLineHeight_ = std::max(12.0f, PointsToDip(12.0f, dpiScale_) * 1.45f);
    if (!factory_ || !editorFormat_) return;
    ::Microsoft::WRL::ComPtr<IDWriteTextLayout> layout;
    if (SUCCEEDED(factory_->CreateTextLayout(L"Xg", 2, editorFormat_.Get(), 4096.0f, 4096.0f,
                                             layout.GetAddressOf()))) {
        DWRITE_TEXT_METRICS metrics{};
        if (SUCCEEDED(layout->GetMetrics(&metrics)) && metrics.height > 0.0f) {
            editorLineHeight_ = metrics.height;
        }
    }
    if (SUCCEEDED(factory_->CreateTextLayout(L"0000", 4, editorFormat_.Get(), 4096.0f, 4096.0f,
                                             layout.ReleaseAndGetAddressOf()))) {
        DWRITE_TEXT_METRICS metrics{};
        if (SUCCEEDED(layout->GetMetrics(&metrics)) && metrics.width > 0.0f) {
            editorCharWidth_ = metrics.width / 4.0f;
        }
    }
    if (SUCCEEDED(factory_->CreateTextLayout(L"Xg", 2, uiFormat_.Get(), 4096.0f, 4096.0f,
                                             layout.ReleaseAndGetAddressOf()))) {
        DWRITE_TEXT_METRICS metrics{};
        if (SUCCEEDED(layout->GetMetrics(&metrics)) && metrics.height > 0.0f) {
            uiLineHeight_ = metrics.height;
        }
    }
    DWRITE_LINE_METRICS lineMetrics{};
    UINT32 lineCount = 0;
    if (SUCCEEDED(factory_->CreateTextLayout(L"Xg", 2, editorFormat_.Get(), 4096.0f, 4096.0f,
                                             layout.ReleaseAndGetAddressOf()))) {
        if (SUCCEEDED(layout->GetLineMetrics(&lineMetrics, 1, &lineCount)) && lineCount > 0) {
            editorAscent_ = lineMetrics.baseline;
        }
    }
}

float FontManager::measureWidth(std::wstring_view text, IDWriteTextFormat* format) {
    if (!factory_ || !format || text.empty()) return 0.0f;
    ::Microsoft::WRL::ComPtr<IDWriteTextLayout> layout;
    const std::wstring owned(text);
    if (FAILED(factory_->CreateTextLayout(owned.c_str(), static_cast<UINT32>(owned.size()), format,
                                          1.0e6f, 1.0e6f, layout.GetAddressOf()))) {
        return 0.0f;
    }
    DWRITE_TEXT_METRICS metrics{};
    if (FAILED(layout->GetMetrics(&metrics))) return 0.0f;
    return metrics.widthIncludingTrailingWhitespace;
}

float FontManager::measureWidth(std::string_view utf8, IDWriteTextFormat* format) {
    return measureWidth(Utf8ToWide(utf8), format);
}

float FontManager::measureHeight(std::wstring_view text, IDWriteTextFormat* format,
                                 float maxWidth, bool wrap) {
    if (!factory_ || !format) return 0.0f;
    ::Microsoft::WRL::ComPtr<IDWriteTextLayout> layout;
    const std::wstring owned(text);
    if (FAILED(factory_->CreateTextLayout(owned.c_str(), static_cast<UINT32>(owned.size()), format,
                                          wrap ? std::max(1.0f, maxWidth) : 1.0e6f, 1.0e6f,
                                          layout.GetAddressOf()))) {
        return 0.0f;
    }
    DWRITE_TEXT_METRICS metrics{};
    if (FAILED(layout->GetMetrics(&metrics))) return 0.0f;
    return metrics.height;
}

}  // namespace npide::ui
