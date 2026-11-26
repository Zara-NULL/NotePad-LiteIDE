// SPDX-License-Identifier: MIT
// DirectWrite font management implementation.
#include "ui/FontManager.hpp"

#include <dwrite_1.h>

#include <algorithm>
#include <cmath>
#include <iterator>
#include <string>
#include <vector>

#include "core/Encoding.hpp"

namespace npide::ui {
namespace {

constexpr wchar_t kMonoFamilies[][32] = {L"Cascadia Mono", L"Consolas", L"Courier New"};
constexpr wchar_t kUiFamilies[][32] = {L"Microsoft YaHei UI", L"Segoe UI", L"Arial"};
constexpr wchar_t kIconFamilies[][32] = {L"Segoe Fluent Icons", L"Segoe MDL2 Assets",
                                         L"Segoe UI Symbol"};

// v1.3.0 BR-57: developer-font recommendations pinned to the top of the font
// dropdown (UTF-8, exact family names as registered with DirectWrite).
const std::vector<std::string>& RecommendedFamilies() {
    static const std::vector<std::string> families = {
        "Cascadia Mono",  "Consolas",     "JetBrains Mono", "Sarasa Mono SC",
        "Fira Code",      "Source Code Pro", "DejaVu Sans Mono", "Courier New"};
    return families;
}

std::string LowerAscii(std::string_view text) {
    std::string lower;
    lower.reserve(text.size());
    for (const char ch : text) {
        lower.push_back(ch >= 'A' && ch <= 'Z' ? static_cast<char>(ch - 'A' + 'a') : ch);
    }
    return lower;
}

// IDWriteFont1::IsMonospacedFont when the SDK/OS exposes it; otherwise compare
// the design glyph advances of a few representative characters so a down-level
// DirectWrite still classifies fonts correctly.
bool FaceIsMonospaced(IDWriteFontFace* face) {
    if (face == nullptr) return false;
    // GetGlyphIndices takes UTF-32 code points; the produced glyph ids are UINT16.
    const UINT32 codePoints[] = {'i', 'l', 'm', 'W', '0'};
    UINT16 glyphIndices[std::size(codePoints)]{};
    if (FAILED(face->GetGlyphIndices(codePoints, static_cast<UINT32>(std::size(codePoints)),
                                     glyphIndices))) {
        return false;
    }
    DWRITE_GLYPH_METRICS metrics[std::size(codePoints)]{};
    if (FAILED(face->GetDesignGlyphMetrics(glyphIndices, static_cast<UINT32>(std::size(codePoints)),
                                           metrics, FALSE))) {
        return false;
    }
    UINT32 referenceWidth = 0;
    bool haveReference = false;
    for (const DWRITE_GLYPH_METRICS& metric : metrics) {
        if (metric.advanceWidth == 0) continue;  // missing glyph (.notdef)
        if (!haveReference) {
            referenceWidth = metric.advanceWidth;
            haveReference = true;
            continue;
        }
        if (metric.advanceWidth != referenceWidth) return false;
    }
    return haveReference;
}

bool FontFamilyIsMonospaced(IDWriteFontFamily* family) {
    if (family == nullptr) return false;
    const UINT32 fontCount = family->GetFontCount();
    for (UINT32 index = 0; index < fontCount && index < 16; ++index) {
        ::Microsoft::WRL::ComPtr<IDWriteFont> font;
        if (FAILED(family->GetFont(index, font.GetAddressOf())) || !font) continue;
        ::Microsoft::WRL::ComPtr<IDWriteFont1> font1;
        if (SUCCEEDED(font.As(&font1)) && font1) {
            // DirectWrite >= 1.0: IDWriteFont1::IsMonospacedFont() returns BOOL
            // directly (no HRESULT / out-parameter).
            return font1->IsMonospacedFont() != FALSE;
        }
        ::Microsoft::WRL::ComPtr<IDWriteFontFace> face;
        if (SUCCEEDED(font->CreateFontFace(face.GetAddressOf())) && face) {
            return FaceIsMonospaced(face.Get());
        }
    }
    return false;
}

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
    // BR-57: forget the enumeration cache together with the factory; the next
    // UI session re-enumerates against its own DirectWrite factory.
    std::lock_guard<std::mutex> lock(enumerationMutex_);
    monospacesEnumerated_ = false;
    monospaceFamilies_.clear();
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
        editorFormat_ = font(PointsToDip(settings_.fontSize), true);
    }
    refreshMetrics();
}

IDWriteTextFormat* FontManager::createFormat(bool monospace, float dipSize,
                                             DWRITE_FONT_WEIGHT weight) {
    if (!factory_) return nullptr;
    const float size = std::max(6.0f, dipSize);
    ::Microsoft::WRL::ComPtr<IDWriteTextFormat> format;
    if (monospace) {
        // v1.3.0 BR-57: the configured editor family wins over the fallback
        // chain so a dropdown selection hot-switches the editor immediately.
        // CreateTextFormat substitutes the system default when the family is
        // missing, so an unknown custom family still yields a usable format.
        if (!settings_.fontFamily.empty()) {
            const std::wstring configured = Utf8ToWide(settings_.fontFamily);
            if (!configured.empty()) {
                ::Microsoft::WRL::ComPtr<IDWriteTextFormat> configuredFormat;
                if (SUCCEEDED(factory_->CreateTextFormat(
                        configured.c_str(), nullptr, weight, DWRITE_FONT_STYLE_NORMAL,
                        DWRITE_FONT_STRETCH_NORMAL, size, L"zh-CN",
                        configuredFormat.GetAddressOf()))) {
                    format = configuredFormat;
                }
            }
        }
        if (!format) {
            const wchar_t* families[3] = {kMonoFamilies[0], kMonoFamilies[1], kMonoFamilies[2]};
            format = CreateFirstAvailable(factory_.Get(), families, 3, size, weight);
        }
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
    if (!uiFormat_) uiFormat_ = font(13.5f, false);
    return uiFormat_.Get();
}

IDWriteTextFormat* FontManager::uiSmall() {
    if (!uiSmallFormat_) uiSmallFormat_ = font(12.0f, false);
    return uiSmallFormat_.Get();
}

IDWriteTextFormat* FontManager::uiBold() {
    if (!uiBoldFormat_) {
        uiBoldFormat_ =
            font(13.5f, false, DWRITE_FONT_WEIGHT_SEMI_BOLD);
    }
    return uiBoldFormat_.Get();
}

IDWriteTextFormat* FontManager::editor() {
    if (!editorFormat_) {
        ensureFamilies();
        editorFormat_ = font(PointsToDip(settings_.fontSize), true);
    }
    return editorFormat_.Get();
}

IDWriteTextFormat* FontManager::icon() {
    if (!iconFormat_) iconFormat_ = font(14.0f, false);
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
    return PointsToDip(settings_.fontSize);
}

void FontManager::refreshMetrics() {
    metricsReady_ = true;
    editorLineHeight_ = std::max(12.0f, PointsToDip(settings_.fontSize) * 1.36f);
    editorAscent_ = editorLineHeight_ * 0.78f;
    editorCharWidth_ = std::max(4.0f, PointsToDip(settings_.fontSize) * 0.6f);
    uiLineHeight_ = std::max(12.0f, 13.5f * 1.45f);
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
    // v1.4.2 (AGENT-R11-01 / BR-93): every cached IDWriteTextFormat is created
    // with DWRITE_WORD_WRAPPING_NO_WRAP (createFormat), so a layout built from it
    // inherits NO_WRAP regardless of `wrap`. The returned metrics.height used to
    // be a single line for every multi-line AgentPanel bubble (text was later
    // drawn with WRAP+CLIP and clipped/overlapped the next system message).
    // The layout's word wrapping must mirror D2DContext::drawText(): WRAP for
    // wrap=true (long no-space paths get DirectWrite's emergency break), NO_WRAP
    // otherwise.
    layout->SetWordWrapping(wrap ? DWRITE_WORD_WRAPPING_WRAP : DWRITE_WORD_WRAPPING_NO_WRAP);
    DWRITE_TEXT_METRICS metrics{};
    if (FAILED(layout->GetMetrics(&metrics))) return 0.0f;
    return metrics.height;
}

// ------------------------------------------------------------ font dropdown

const std::vector<std::string>& FontManager::RecommendedMonospaceFamilies() {
    return RecommendedFamilies();
}

bool FontManager::FamilyNameEquals(std::string_view first, std::string_view second) {
    return LowerAscii(first) == LowerAscii(second);
}

void FontManager::enumerateMonospaceFamilies() const {
    std::lock_guard<std::mutex> lock(enumerationMutex_);
    if (monospacesEnumerated_) return;
    monospacesEnumerated_ = true;
    monospaceFamilies_.clear();
    if (!factory_) return;
    ::Microsoft::WRL::ComPtr<IDWriteFontCollection> collection;
    if (FAILED(factory_->GetSystemFontCollection(collection.GetAddressOf(), FALSE)) ||
        !collection) {
        return;
    }
    const UINT32 familyCount = collection->GetFontFamilyCount();
    std::vector<std::string> families;
    families.reserve(64);
    for (UINT32 index = 0; index < familyCount; ++index) {
        ::Microsoft::WRL::ComPtr<IDWriteFontFamily> family;
        if (FAILED(collection->GetFontFamily(index, family.GetAddressOf())) || !family) continue;
        if (!FontFamilyIsMonospaced(family.Get())) continue;
        ::Microsoft::WRL::ComPtr<IDWriteLocalizedStrings> names;
        if (FAILED(family->GetFamilyNames(names.GetAddressOf())) || !names) continue;
        UINT32 nameIndex = 0;
        BOOL found = FALSE;
        if (FAILED(names->FindLocaleName(L"en-us", &nameIndex, &found)) || !found) {
            nameIndex = 0;
            found = FALSE;
            if (FAILED(names->FindLocaleName(L"en", &nameIndex, &found)) || !found) nameIndex = 0;
        }
        UINT32 length = 0;
        if (FAILED(names->GetStringLength(nameIndex, &length)) || length == 0) continue;
        std::wstring wide(length + 1, L'\0');
        if (FAILED(names->GetString(nameIndex, wide.data(), length + 1))) continue;
        wide.resize(length);
        const std::string utf8 = Utf16ToUtf8(wide);
        if (utf8.empty()) continue;
        const bool duplicate =
            std::any_of(families.begin(), families.end(), [&utf8](const std::string& existing) {
                return FamilyNameEquals(existing, utf8);
            });
        if (!duplicate) families.push_back(utf8);
    }
    std::sort(families.begin(), families.end(), [](const std::string& first,
                                                   const std::string& second) {
        return LowerAscii(first) < LowerAscii(second);
    });
    monospaceFamilies_ = std::move(families);
}

const std::vector<std::string>& FontManager::monospaceFamilies() const {
    enumerateMonospaceFamilies();
    return monospaceFamilies_;
}

bool FontManager::isMonospaceFamilyInstalled(std::string_view family) const {
    if (family.empty()) return false;
    const std::vector<std::string>& installed = monospaceFamilies();
    return std::any_of(installed.begin(), installed.end(), [family](const std::string& existing) {
        return FamilyNameEquals(existing, family);
    });
}

std::vector<std::string> FontManager::BuildFontMenuChoices(
    const std::vector<std::string>& installed, const std::string& current,
    std::string_view rememberedCustom) {
    // De-duplicate the raw enumeration (case-insensitive) and remember which
    // spelling to display for each family.
    std::vector<std::string> uniqueInstalled;
    uniqueInstalled.reserve(installed.size());
    for (const std::string& family : installed) {
        if (family.empty()) continue;
        const bool duplicate =
            std::any_of(uniqueInstalled.begin(), uniqueInstalled.end(),
                        [&family](const std::string& existing) {
                            return FamilyNameEquals(existing, family);
                        });
        if (!duplicate) uniqueInstalled.push_back(family);
    }
    const auto findInstalled = [&uniqueInstalled](std::string_view family)
        -> const std::string* {
        for (const std::string& existing : uniqueInstalled) {
            if (FamilyNameEquals(existing, family)) return &existing;
        }
        return nullptr;
    };

    // A configured family the enumeration did not report (custom, or installed
    // but not monospace) is pinned to the very top so it is never lost.
    std::vector<std::string> pinned;
    const auto pin = [&pinned, &findInstalled](const std::string& family) {
        if (family.empty()) return;
        if (findInstalled(family) != nullptr) return;
        const bool duplicate =
            std::any_of(pinned.begin(), pinned.end(), [&family](const std::string& existing) {
                return FamilyNameEquals(existing, family);
            });
        if (!duplicate) pinned.push_back(family);
    };
    pin(current);
    if (!rememberedCustom.empty()) pin(std::string(rememberedCustom));

    std::vector<std::string> recommended;
    for (const std::string& candidate : RecommendedMonospaceFamilies()) {
        const std::string* installedName = findInstalled(candidate);
        if (installedName != nullptr) recommended.push_back(candidate);
    }
    std::vector<std::string> others;
    for (const std::string& candidate : uniqueInstalled) {
        const bool isRecommended =
            std::any_of(recommended.begin(), recommended.end(),
                        [&candidate](const std::string& existing) {
                            return FamilyNameEquals(existing, candidate);
                        });
        if (!isRecommended) others.push_back(candidate);
    }
    std::sort(others.begin(), others.end(), [](const std::string& first,
                                               const std::string& second) {
        return LowerAscii(first) < LowerAscii(second);
    });

    std::vector<std::string> choices;
    choices.reserve(pinned.size() + recommended.size() + others.size() + 3);
    choices.insert(choices.end(), pinned.begin(), pinned.end());
    if (!recommended.empty()) {
        if (!choices.empty()) choices.emplace_back();  // separator
        choices.insert(choices.end(), recommended.begin(), recommended.end());
    }
    if (!others.empty()) {
        if (!choices.empty()) choices.emplace_back();  // separator
        choices.insert(choices.end(), others.begin(), others.end());
    }
    // Defensive: the configured family must always be selectable exactly once.
    if (!current.empty()) {
        const bool present =
            std::any_of(choices.begin(), choices.end(),
                        [&current](const std::string& existing) {
                            return FamilyNameEquals(existing, current);
                        });
        if (!present) choices.insert(choices.begin(), current);
    }
    return choices;
}

std::vector<std::string> FontManager::fontMenuChoices(
    const std::string& current, std::string_view rememberedCustom) const {
    std::vector<std::string> installed = monospaceFamilies();
    if (installed.empty()) {
        // No DirectWrite collection available (defensive/headless): keep the
        // recommended developer fonts selectable instead of an empty dropdown.
        installed = RecommendedMonospaceFamilies();
    }
    return BuildFontMenuChoices(installed, current, rememberedCustom);
}

}  // namespace npide::ui
