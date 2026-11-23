// SPDX-License-Identifier: MIT
// NotePad-LiteIDE - deterministic UTF-8 / UTF-16 / UTF-32 conversion (NFR-06).
//
// The Win32 boundary is always converted here; no CP_ACP narrow-char assumption
// exists anywhere in the editor core.
#include "core/Encoding.hpp"

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "core/EncodingDetail.hpp"

namespace npide {

namespace {

constexpr char32_t kReplacement = 0xFFFDu;

// Decodes one scalar value; malformed input consumes exactly one byte and
// yields U+FFFD. Returns bytes consumed (>= 1 when data is non-empty).
std::size_t DecodeLenient(const char* data, std::size_t size, char32_t& cp) noexcept {
    if (size == 0) {
        cp = 0;
        return 0;
    }
    const std::size_t consumed = detail::Utf8DecodeOne(data, size, cp);
    if (consumed != 0) {
        return consumed;
    }
    cp = kReplacement;
    return 1;
}

}  // namespace

bool Utf8Validate(std::string_view text, std::size_t* badOffset) noexcept {
    std::size_t offset = 0;
    const char* data = text.data();
    const std::size_t size = text.size();
    while (offset < size) {
        char32_t decoded = 0;
        const std::size_t consumed = detail::Utf8DecodeOne(data + offset, size - offset, decoded);
        if (consumed == 0) {
            if (badOffset != nullptr) {
                *badOffset = offset;
            }
            return false;
        }
        offset += consumed;
    }
    if (badOffset != nullptr) {
        *badOffset = size;
    }
    return true;
}

bool Utf8IsValid(std::string_view text) noexcept {
    return Utf8Validate(text, nullptr);
}

std::size_t Utf8CodePointCount(std::string_view text) noexcept {
    std::size_t count = 0;
    std::size_t offset = 0;
    while (offset < text.size()) {
        char32_t cp = 0;
        offset += DecodeLenient(text.data() + offset, text.size() - offset, cp);
        ++count;
    }
    return count;
}

std::size_t Utf16Length(std::string_view text) noexcept {
    std::size_t units = 0;
    std::size_t offset = 0;
    while (offset < text.size()) {
        char32_t cp = 0;
        offset += DecodeLenient(text.data() + offset, text.size() - offset, cp);
        units += (cp >= 0x10000u) ? 2u : 1u;
    }
    return units;
}

std::wstring Utf8ToUtf16(std::string_view text) {
    std::wstring out;
    out.reserve(text.size());
    std::size_t offset = 0;
    while (offset < text.size()) {
        const unsigned char lead = static_cast<unsigned char>(text[offset]);
        if (lead < 0x80u) {
            // ASCII fast path: consume the whole run at once.
            std::size_t run = offset;
            while (run < text.size() && static_cast<unsigned char>(text[run]) < 0x80u) {
                ++run;
            }
            out.append(text.begin() + static_cast<std::ptrdiff_t>(offset),
                       text.begin() + static_cast<std::ptrdiff_t>(run));
            offset = run;
            continue;
        }
        char32_t cp = 0;
        const std::size_t consumed = DecodeLenient(text.data() + offset, text.size() - offset, cp);
        detail::AppendUtf16Scalar(out, cp);
        offset += consumed;
    }
    return out;
}

std::string Utf16ToUtf8(std::wstring_view text) {
    static_assert(sizeof(wchar_t) == 2, "Windows UTF-16 wchar_t expected");
    const auto* bytes = reinterpret_cast<const unsigned char*>(text.data());
    const std::size_t units = text.size();
    std::string out;
    out.reserve(text.size());
    std::size_t index = 0;
    while (index < units) {
        char32_t cp = 0;
        bool valid = true;
        std::size_t consumed = 0;
        if (bytes[index * 2u] < 0x80u && bytes[index * 2u + 1u] == 0u) {
            // ASCII fast path.
            std::size_t run = index;
            while (run < units && bytes[run * 2u] < 0x80u && bytes[run * 2u + 1u] == 0u) {
                ++run;
            }
            for (std::size_t position = index; position < run; ++position) {
                out.push_back(static_cast<char>(bytes[position * 2u]));
            }
            index = run;
            continue;
        }
        consumed = detail::Utf16DecodeOne(bytes + index * 2u, units - index, cp, valid);
        detail::AppendUtf8Scalar(out, valid ? cp : kReplacement);
        index += consumed;
    }
    return out;
}

std::u32string Utf8ToUtf32(std::string_view text) {
    std::u32string out;
    out.reserve(text.size());
    std::size_t offset = 0;
    while (offset < text.size()) {
        char32_t cp = 0;
        offset += DecodeLenient(text.data() + offset, text.size() - offset, cp);
        out.push_back(cp);
    }
    return out;
}

std::string Utf32ToUtf8(std::u32string_view text) {
    std::string out;
    out.reserve(text.size());
    for (const char32_t cp : text) {
        detail::AppendUtf8Scalar(out, cp);
    }
    return out;
}

std::string WideToUtf8(std::wstring_view text) {
    return Utf16ToUtf8(text);
}

std::wstring Utf8ToWide(std::string_view text) {
    return Utf8ToUtf16(text);
}

std::string SanitizeUtf8(std::string_view text) {
    if (Utf8IsValid(text)) {
        return std::string(text);
    }
    std::string out;
    out.reserve(text.size() + 8);
    std::size_t offset = 0;
    while (offset < text.size()) {
        char32_t cp = 0;
        const std::size_t consumed = detail::Utf8DecodeOne(text.data() + offset,
                                                          text.size() - offset, cp);
        if (consumed != 0) {
            out.append(text.data() + offset, consumed);
            offset += consumed;
        } else {
            detail::AppendUtf8Scalar(out, kReplacement);
            ++offset;
        }
    }
    return out;
}

std::size_t Utf8NextCodePoint(std::string_view text, std::size_t offset) noexcept {
    if (offset >= text.size()) {
        return text.size();
    }
    char32_t cp = 0;
    const std::size_t consumed = detail::Utf8DecodeOne(text.data() + offset,
                                                      text.size() - offset, cp);
    return offset + (consumed != 0 ? consumed : 1);
}

std::size_t Utf8PrevCodePoint(std::string_view text, std::size_t offset) noexcept {
    if (offset == 0) {
        return 0;
    }
    if (offset > text.size()) {
        offset = text.size();
    }
    std::size_t start = offset - 1;
    // Walk back over up to three continuation bytes to the sequence start.
    std::size_t steps = 0;
    while (start > 0 && steps < 3) {
        const auto byte = static_cast<unsigned char>(text[start]);
        if ((byte & 0xC0u) != 0x80u) {
            break;
        }
        --start;
        ++steps;
    }
    char32_t cp = 0;
    const std::size_t consumed = detail::Utf8DecodeOne(text.data() + start,
                                                      text.size() - start, cp);
    if (consumed != 0 && start + consumed >= offset) {
        return start;
    }
    return offset - 1;
}

char32_t Utf8DecodeAt(std::string_view text, std::size_t offset, std::size_t* next) noexcept {
    if (offset >= text.size()) {
        if (next != nullptr) {
            *next = text.size();
        }
        return 0;
    }
    char32_t cp = 0;
    const std::size_t consumed = detail::Utf8DecodeOne(text.data() + offset,
                                                      text.size() - offset, cp);
    if (consumed != 0) {
        if (next != nullptr) {
            *next = offset + consumed;
        }
        return cp;
    }
    if (next != nullptr) {
        *next = offset + 1;
    }
    return kReplacement;
}

void AppendUtf8(std::string& out, char32_t codepoint) {
    detail::AppendUtf8Scalar(out, codepoint);
}

void AppendUtf16(std::wstring& out, char32_t codepoint) {
    detail::AppendUtf16Scalar(out, codepoint);
}

std::size_t Utf16ColumnToUtf8Column(std::string_view line, std::size_t utf16Column) {
    std::size_t byteOffset = 0;
    std::size_t units = 0;
    while (byteOffset < line.size()) {
        const std::size_t next = Utf8NextCodePoint(line, byteOffset);
        const char32_t cp = Utf8DecodeAt(line, byteOffset, nullptr);
        const std::size_t cpUnits = (cp >= 0x10000u) ? 2u : 1u;
        if (units + cpUnits > utf16Column) {
            // The requested column falls inside a surrogate pair: clamp to the
            // beginning of that scalar value.
            return byteOffset;
        }
        units += cpUnits;
        byteOffset = next;
        if (units == utf16Column) {
            return byteOffset;
        }
    }
    return line.size();
}

std::size_t Utf8ColumnToUtf16Column(std::string_view line, std::size_t utf8Column) {
    if (utf8Column > line.size()) {
        utf8Column = line.size();
    }
    std::size_t byteOffset = 0;
    std::size_t units = 0;
    while (byteOffset < utf8Column) {
        const std::size_t next = Utf8NextCodePoint(line, byteOffset);
        if (next > utf8Column) {
            // Column cuts through a multibyte scalar value: stop at the
            // last complete scalar boundary.
            break;
        }
        const char32_t cp = Utf8DecodeAt(line, byteOffset, nullptr);
        units += (cp >= 0x10000u) ? 2u : 1u;
        byteOffset = next;
    }
    return units;
}

}  // namespace npide
