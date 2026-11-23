// SPDX-License-Identifier: MIT
// Internal UTF-8 / UTF-16 codec primitives shared by Encoding.cpp and
// TextCodec.cpp. Not part of the public contract.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace npide::detail {

// Decodes one well-formed UTF-8 scalar value. Returns the number of bytes
// consumed (1..4) or 0 when the sequence is malformed. `cp` is only written on
// success.
inline std::size_t Utf8DecodeOne(const char* data, std::size_t size, char32_t& cp) noexcept {
    if (size == 0) {
        return 0;
    }
    const auto lead = static_cast<unsigned char>(data[0]);
    if (lead < 0x80) {
        cp = lead;
        return 1;
    }
    std::size_t length = 0;
    char32_t value = 0;
    char32_t minimum = 0;
    if ((lead & 0xE0u) == 0xC0u) {
        length = 2;
        value = lead & 0x1Fu;
        minimum = 0x80;
    } else if ((lead & 0xF0u) == 0xE0u) {
        length = 3;
        value = lead & 0x0Fu;
        minimum = 0x800;
    } else if ((lead & 0xF8u) == 0xF0u) {
        length = 4;
        value = lead & 0x07u;
        minimum = 0x10000;
    } else {
        return 0;  // continuation byte or 5+ byte lead
    }
    if (size < length) {
        return 0;
    }
    for (std::size_t index = 1; index < length; ++index) {
        const auto byte = static_cast<unsigned char>(data[index]);
        if ((byte & 0xC0u) != 0x80u) {
            return 0;
        }
        value = (value << 6) | (byte & 0x3Fu);
    }
    if (value < minimum || value > 0x10FFFFu) {
        return 0;  // overlong or out of range
    }
    if (value >= 0xD800u && value <= 0xDFFFu) {
        return 0;  // surrogate half
    }
    cp = value;
    return length;
}

// Appends a scalar value; surrogate halves and > U+10FFFF become U+FFFD.
inline void AppendUtf8Scalar(std::string& out, char32_t cp) {
    if (cp > 0x10FFFFu || (cp >= 0xD800u && cp <= 0xDFFFu)) {
        cp = 0xFFFDu;
    }
    if (cp < 0x80u) {
        out.push_back(static_cast<char>(cp));
    } else if (cp < 0x800u) {
        out.push_back(static_cast<char>(0xC0u | (cp >> 6)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else if (cp < 0x10000u) {
        out.push_back(static_cast<char>(0xE0u | (cp >> 12)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else {
        out.push_back(static_cast<char>(0xF0u | (cp >> 18)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    }
}

// Decodes one UTF-16 code unit pair. `units` is the number of available code
// units. Returns units consumed (1 or 2) and sets `valid` to false for a lone
// surrogate (in which case the scalar is U+FFFD and units==1).
inline std::size_t Utf16DecodeOne(const unsigned char* data, std::size_t units, char32_t& cp,
                                  bool& valid) noexcept {
    valid = true;
    if (units == 0) {
        cp = 0;
        return 0;
    }
    const std::uint32_t first = static_cast<std::uint32_t>(data[0]) |
                                (static_cast<std::uint32_t>(data[1]) << 8);
    if (first >= 0xD800u && first <= 0xDBFFu) {
        if (units >= 2) {
            const std::uint32_t second = static_cast<std::uint32_t>(data[2]) |
                                         (static_cast<std::uint32_t>(data[3]) << 8);
            if (second >= 0xDC00u && second <= 0xDFFFu) {
                cp = 0x10000u + ((first - 0xD800u) << 10) + (second - 0xDC00u);
                return 2;
            }
        }
        valid = false;
        cp = 0xFFFDu;
        return 1;
    }
    if (first >= 0xDC00u && first <= 0xDFFFu) {
        valid = false;
        cp = 0xFFFDu;
        return 1;
    }
    cp = first;
    return 1;
}

inline void AppendUtf16Unit(std::wstring& out, std::uint32_t unit) {
    out.push_back(static_cast<wchar_t>(unit & 0xFFFFu));
}

inline void AppendUtf16Scalar(std::wstring& out, char32_t cp) {
    if (cp > 0x10FFFFu || (cp >= 0xD800u && cp <= 0xDFFFu)) {
        cp = 0xFFFDu;
    }
    if (cp < 0x10000u) {
        out.push_back(static_cast<wchar_t>(cp));
        return;
    }
    const std::uint32_t v = static_cast<std::uint32_t>(cp) - 0x10000u;
    out.push_back(static_cast<wchar_t>(0xD800u + (v >> 10)));
    out.push_back(static_cast<wchar_t>(0xDC00u + (v & 0x3FFu)));
}

}  // namespace npide::detail
