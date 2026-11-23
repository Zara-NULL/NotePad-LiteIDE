// SPDX-License-Identifier: MIT
// NotePad-LiteIDE - multi encoding detection / decoding / encoding and EOL
// preservation (FR-03 / NP-03 / SB-D02).
#include "core/TextCodec.hpp"

#include <windows.h>
#include <winnls.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "core/Encoding.hpp"
#include "core/EncodingDetail.hpp"
#include "core/StringUtil.hpp"

// The Windows SDK does not ship a CP_GB18030 macro; 54936 is the documented
// code page identifier for GB18030 (superset of GBK / CP936).
#ifndef CP_GB18030
#define CP_GB18030 54936
#endif

namespace npide {

namespace {

constexpr char kUtf8Bom[] = "\xEF\xBB\xBF";
constexpr std::size_t kUtf8BomSize = 3;

bool AllAscii(std::string_view bytes) noexcept {
    for (const char value : bytes) {
        if (static_cast<unsigned char>(value) >= 0x80u) {
            return false;
        }
    }
    return true;
}

// Detects a UTF-16 byte pattern from the distribution of zero bytes.
bool LooksLikeUtf16(std::string_view bytes, bool& littleEndian) {
    if (bytes.size() < 4) {
        return false;
    }
    const std::size_t limit = std::min<std::size_t>(bytes.size() & ~static_cast<std::size_t>(1),
                                                    static_cast<std::size_t>(8192));
    if (limit < 4) {
        return false;
    }
    std::size_t pairs = 0;
    std::size_t evenZeros = 0;
    std::size_t oddZeros = 0;
    for (std::size_t index = 0; index + 1 < limit; index += 2) {
        ++pairs;
        if (bytes[index] == '\0') {
            ++evenZeros;
        }
        if (bytes[index + 1] == '\0') {
            ++oddZeros;
        }
    }
    if (pairs == 0) {
        return false;
    }
    if (oddZeros * 4 >= pairs * 3 && evenZeros * 8 <= pairs) {
        littleEndian = true;
        return true;
    }
    if (evenZeros * 4 >= pairs * 3 && oddZeros * 8 <= pairs) {
        littleEndian = false;
        return true;
    }
    return false;
}

bool IsValidGb18030(std::string_view bytes) {
    if (bytes.empty()) {
        return false;
    }
    const std::size_t limited = std::min<std::size_t>(bytes.size(), static_cast<std::size_t>(1) << 30);
    const int length = static_cast<int>(limited);
    return ::MultiByteToWideChar(CP_GB18030, MB_ERR_INVALID_CHARS, bytes.data(), length, nullptr,
                                 0) > 0;
}

std::string DecodeUtf16Bytes(std::string_view bytes, bool littleEndian) {
    std::string out;
    out.reserve(bytes.size() / 2 + 8);
    const std::size_t units = bytes.size() / 2;
    const auto readUnit = [&bytes, littleEndian](std::size_t index) -> std::uint32_t {
        const auto low = static_cast<unsigned char>(bytes[index * 2]);
        const auto high = static_cast<unsigned char>(bytes[index * 2 + 1]);
        if (littleEndian) {
            return static_cast<std::uint32_t>(low) | (static_cast<std::uint32_t>(high) << 8);
        }
        return static_cast<std::uint32_t>(high) | (static_cast<std::uint32_t>(low) << 8);
    };
    std::size_t index = 0;
    while (index < units) {
        const std::uint32_t first = readUnit(index);
        char32_t cp = 0;
        std::size_t consumed = 1;
        if (first >= 0xD800u && first <= 0xDBFFu) {
            if (index + 1 < units) {
                const std::uint32_t second = readUnit(index + 1);
                if (second >= 0xDC00u && second <= 0xDFFFu) {
                    cp = 0x10000u + ((first - 0xD800u) << 10) + (second - 0xDC00u);
                    consumed = 2;
                } else {
                    cp = 0xFFFDu;
                }
            } else {
                cp = 0xFFFDu;
            }
        } else if (first >= 0xDC00u && first <= 0xDFFFu) {
            cp = 0xFFFDu;
        } else {
            cp = static_cast<char32_t>(first);
        }
        detail::AppendUtf8Scalar(out, cp);
        index += consumed;
    }
    return out;
}

std::string EncodeUtf16Bytes(std::string_view utf8, bool littleEndian, bool withBom) {
    std::string out;
    out.reserve(utf8.size() * 2 + 4);
    const auto pushUnit = [&out, littleEndian](std::uint32_t unit) {
        const auto low = static_cast<unsigned char>(unit & 0xFFu);
        const auto high = static_cast<unsigned char>((unit >> 8) & 0xFFu);
        if (littleEndian) {
            out.push_back(static_cast<char>(low));
            out.push_back(static_cast<char>(high));
        } else {
            out.push_back(static_cast<char>(high));
            out.push_back(static_cast<char>(low));
        }
    };
    if (withBom) {
        if (littleEndian) {
            out.push_back(static_cast<char>(0xFF));
            out.push_back(static_cast<char>(0xFE));
        } else {
            out.push_back(static_cast<char>(0xFE));
            out.push_back(static_cast<char>(0xFF));
        }
    }
    std::size_t offset = 0;
    while (offset < utf8.size()) {
        char32_t cp = 0;
        const std::size_t consumed = detail::Utf8DecodeOne(utf8.data() + offset,
                                                           utf8.size() - offset, cp);
        if (consumed == 0) {
            cp = 0xFFFDu;
            offset += 1;
        } else {
            offset += consumed;
        }
        if (cp >= 0x10000u) {
            const std::uint32_t value = static_cast<std::uint32_t>(cp) - 0x10000u;
            pushUnit(0xD800u + (value >> 10));
            pushUnit(0xDC00u + (value & 0x3FFu));
        } else {
            pushUnit(cp);
        }
    }
    return out;
}

// Converts a legacy multibyte buffer to UTF-8. When `strict` is set only valid
// byte sequences are accepted; otherwise the conversion never fails (ANSI
// fallback).
std::string DecodeMultibyte(std::string_view bytes, UINT codePage, bool strict, bool* ok) {
    if (ok != nullptr) {
        *ok = true;
    }
    std::string out;
    out.reserve(bytes.size());
    std::size_t offset = 0;
    const DWORD flags = strict ? MB_ERR_INVALID_CHARS : 0u;
    while (offset < bytes.size()) {
        std::size_t chunk = std::min<std::size_t>(bytes.size() - offset,
                                                  static_cast<std::size_t>(1) << 20);
        bool converted = false;
        while (chunk > 0) {
            const int length = static_cast<int>(chunk);
            const int wideLength = ::MultiByteToWideChar(codePage, flags, bytes.data() + offset,
                                                         length, nullptr, 0);
            if (wideLength > 0) {
                std::wstring wide(static_cast<std::size_t>(wideLength), L'\0');
                const int written = ::MultiByteToWideChar(codePage, flags, bytes.data() + offset,
                                                          length, wide.data(), wideLength);
                if (written == wideLength) {
                    out += Utf16ToUtf8(wide);
                    offset += chunk;
                    converted = true;
                }
                break;
            }
            if (!strict) {
                // Never fail the ANSI fallback: decode byte by byte.
                break;
            }
            // A truncated multibyte sequence at the chunk boundary: retry one
            // byte shorter.
            --chunk;
        }
        if (!converted) {
            if (strict) {
                if (ok != nullptr) {
                    *ok = false;
                }
                return {};
            }
            // Decode the remaining bytes individually with a 1:1 mapping.
            for (; offset < bytes.size(); ++offset) {
                const int wideLength = ::MultiByteToWideChar(codePage, 0, bytes.data() + offset, 1,
                                                             nullptr, 0);
                if (wideLength == 1) {
                    wchar_t unit = 0;
                    ::MultiByteToWideChar(codePage, 0, bytes.data() + offset, 1, &unit, 1);
                    std::wstring one(1, unit);
                    out += Utf16ToUtf8(one);
                } else {
                    detail::AppendUtf8Scalar(out, 0xFFFDu);
                }
            }
            break;
        }
    }
    return out;
}

}  // namespace

const char* ToString(EncodingKind kind) {
    switch (kind) {
        case EncodingKind::Unknown:
            return "Unknown";
        case EncodingKind::Ascii:
            return "ASCII";
        case EncodingKind::Utf8:
            return "UTF-8";
        case EncodingKind::Utf8Bom:
            return "UTF-8 BOM";
        case EncodingKind::Utf16LE:
            return "UTF-16 LE";
        case EncodingKind::Utf16BE:
            return "UTF-16 BE";
        case EncodingKind::Gb18030:
            return "GB18030";
        case EncodingKind::Ansi:
            return "ANSI";
    }
    return "Unknown";
}

const char* ToString(LineEnding ending) {
    switch (ending) {
        case LineEnding::None:
            return "None";
        case LineEnding::Crlf:
            return "CRLF";
        case LineEnding::Lf:
            return "LF";
        case LineEnding::Cr:
            return "CR";
        case LineEnding::Mixed:
            return "Mixed";
    }
    return "None";
}

EncodingKind EncodingFromName(std::string_view name) {
    const std::string lowered = str::ToLowerAscii(str::Trim(name));
    if (lowered.empty() || lowered == "auto" || lowered == "unknown") {
        return EncodingKind::Unknown;
    }
    if (lowered == "ascii" || lowered == "us-ascii") {
        return EncodingKind::Ascii;
    }
    if (lowered == "utf-8" || lowered == "utf8") {
        return EncodingKind::Utf8;
    }
    if (lowered == "utf-8 bom" || lowered == "utf-8bom" || lowered == "utf8bom" ||
        lowered == "utf-8 with bom" || lowered == "utf8 bom") {
        return EncodingKind::Utf8Bom;
    }
    if (lowered == "utf-16 le" || lowered == "utf-16le" || lowered == "utf16le" ||
        lowered == "utf-16") {
        return EncodingKind::Utf16LE;
    }
    if (lowered == "utf-16 be" || lowered == "utf-16be" || lowered == "utf16be") {
        return EncodingKind::Utf16BE;
    }
    if (lowered == "gb18030" || lowered == "gbk" || lowered == "cp936" || lowered == "gb2312") {
        return EncodingKind::Gb18030;
    }
    if (lowered == "ansi" || lowered == "acp" || lowered == "system") {
        return EncodingKind::Ansi;
    }
    return EncodingKind::Unknown;
}

LineEnding LineEndingFromName(std::string_view name) {
    const std::string lowered = str::ToLowerAscii(str::Trim(name));
    if (lowered.empty() || lowered == "auto" || lowered == "none") {
        return LineEnding::None;
    }
    if (lowered == "crlf" || lowered == "windows") {
        return LineEnding::Crlf;
    }
    if (lowered == "lf" || lowered == "unix") {
        return LineEnding::Lf;
    }
    if (lowered == "cr" || lowered == "mac") {
        return LineEnding::Cr;
    }
    if (lowered == "mixed") {
        return LineEnding::Mixed;
    }
    return LineEnding::None;
}

std::string EncodingToName(EncodingKind kind) {
    return ToString(kind);
}

LineEnding EolStatistics::dominant() const noexcept {
    const Size totalCount = total();
    if (totalCount == 0) {
        return LineEnding::None;
    }
    if (crlf >= lf && crlf >= cr) {
        return LineEnding::Crlf;
    }
    if (lf >= cr) {
        return LineEnding::Lf;
    }
    return LineEnding::Cr;
}

// ---------------------------------------------------------------- detection

EncodingKind DetectEncoding(std::string_view bytes, bool* hasBom) {
    if (hasBom != nullptr) {
        *hasBom = false;
    }
    if (bytes.size() >= kUtf8BomSize && bytes.compare(0, kUtf8BomSize, kUtf8Bom) == 0) {
        if (hasBom != nullptr) {
            *hasBom = true;
        }
        return EncodingKind::Utf8Bom;
    }
    if (bytes.size() >= 2) {
        const auto first = static_cast<unsigned char>(bytes[0]);
        const auto second = static_cast<unsigned char>(bytes[1]);
        if (first == 0xFFu && second == 0xFEu) {
            if (hasBom != nullptr) {
                *hasBom = true;
            }
            return EncodingKind::Utf16LE;
        }
        if (first == 0xFEu && second == 0xFFu) {
            if (hasBom != nullptr) {
                *hasBom = true;
            }
            return EncodingKind::Utf16BE;
        }
    }
    bool littleEndian = true;
    const bool utf16Pattern = LooksLikeUtf16(bytes, littleEndian);
    if (Utf8IsValid(bytes) && !utf16Pattern) {
        return AllAscii(bytes) ? EncodingKind::Ascii : EncodingKind::Utf8;
    }
    if (utf16Pattern) {
        return littleEndian ? EncodingKind::Utf16LE : EncodingKind::Utf16BE;
    }
    if (IsValidGb18030(bytes)) {
        return EncodingKind::Gb18030;
    }
    return EncodingKind::Ansi;
}

DecodeResult DecodeToUtf8(std::string_view bytes) {
    DecodeResult result;
    result.meta.byteSize = bytes.size();
    bool bom = false;
    const EncodingKind encoding = DetectEncoding(bytes, &bom);
    result.meta.encoding = encoding;
    result.meta.hasBom = bom;
    switch (encoding) {
        case EncodingKind::Utf8Bom: {
            const std::string_view payload = bytes.substr(kUtf8BomSize);
            result.utf8 = Utf8IsValid(payload) ? std::string(payload) : SanitizeUtf8(payload);
            break;
        }
        case EncodingKind::Ascii:
        case EncodingKind::Utf8:
            result.utf8 = Utf8IsValid(bytes) ? std::string(bytes) : SanitizeUtf8(bytes);
            break;
        case EncodingKind::Utf16LE: {
            std::string_view payload = bytes;
            if (payload.size() >= 2 && static_cast<unsigned char>(payload[0]) == 0xFFu &&
                static_cast<unsigned char>(payload[1]) == 0xFEu) {
                payload.remove_prefix(2);
            }
            if (payload.size() % 2 != 0) {
                payload.remove_suffix(1);
                result.error = "odd UTF-16 LE byte count";
            }
            result.utf8 = DecodeUtf16Bytes(payload, true);
            break;
        }
        case EncodingKind::Utf16BE: {
            std::string_view payload = bytes;
            if (payload.size() >= 2 && static_cast<unsigned char>(payload[0]) == 0xFEu &&
                static_cast<unsigned char>(payload[1]) == 0xFFu) {
                payload.remove_prefix(2);
            }
            if (payload.size() % 2 != 0) {
                payload.remove_suffix(1);
                result.error = "odd UTF-16 BE byte count";
            }
            result.utf8 = DecodeUtf16Bytes(payload, false);
            break;
        }
        case EncodingKind::Gb18030: {
            bool ok = true;
            std::string decoded = DecodeMultibyte(bytes, CP_GB18030, true, &ok);
            if (!ok) {
                result.error = "invalid GB18030 byte sequence";
                result.utf8 = DecodeMultibyte(bytes, CP_ACP, false, nullptr);
                result.meta.encoding = EncodingKind::Ansi;
            } else {
                result.utf8 = std::move(decoded);
            }
            break;
        }
        case EncodingKind::Ansi:
        case EncodingKind::Unknown:
            result.utf8 = DecodeMultibyte(bytes, CP_ACP, false, nullptr);
            result.meta.encoding = EncodingKind::Ansi;
            break;
    }
    result.meta.eol = AnalyzeLineEndings(result.utf8);
    result.meta.lineEnding = result.meta.eol.dominant();
    result.meta.hadMixedEol = result.meta.eol.mixedLines > 0;
    result.ok = true;
    return result;
}

// ---------------------------------------------------------------- EOL logic

EolStatistics AnalyzeLineEndings(std::string_view utf8) {
    EolStatistics statistics;
    for (std::size_t index = 0; index < utf8.size(); ++index) {
        const char value = utf8[index];
        if (value == '\r') {
            if (index + 1 < utf8.size() && utf8[index + 1] == '\n') {
                ++statistics.crlf;
                ++index;
            } else {
                ++statistics.cr;
            }
        } else if (value == '\n') {
            ++statistics.lf;
        }
    }
    const Size totalCount = statistics.total();
    if (totalCount != 0) {
        const Size dominantCount = std::max(statistics.crlf, std::max(statistics.lf, statistics.cr));
        statistics.mixedLines = totalCount - dominantCount;
    }
    return statistics;
}

LineEnding DetectLineEnding(std::string_view utf8) {
    return AnalyzeLineEndings(utf8).dominant();
}

std::string ConvertLineEndings(std::string_view utf8, LineEnding target) {
    if (target != LineEnding::Crlf && target != LineEnding::Lf && target != LineEnding::Cr) {
        return std::string(utf8);
    }
    std::string_view replacement = "\n";
    if (target == LineEnding::Crlf) {
        replacement = "\r\n";
    } else if (target == LineEnding::Cr) {
        replacement = "\r";
    }
    std::string out;
    out.reserve(utf8.size() + utf8.size() / 16);
    for (std::size_t index = 0; index < utf8.size(); ++index) {
        const char value = utf8[index];
        if (value == '\r') {
            if (index + 1 < utf8.size() && utf8[index + 1] == '\n') {
                ++index;
            }
            out.append(replacement);
        } else if (value == '\n') {
            out.append(replacement);
        } else {
            out.push_back(value);
        }
    }
    return out;
}

std::string NormalizeToLf(std::string_view utf8) {
    return ConvertLineEndings(utf8, LineEnding::Lf);
}

// ---------------------------------------------------------------- encoding

bool EncodeFromUtf8(std::string_view utf8, EncodingKind target, std::string* out,
                    std::string* error) {
    if (out == nullptr) {
        if (error != nullptr) {
            *error = "null output buffer";
        }
        return false;
    }
    out->clear();
    if (!Utf8IsValid(utf8)) {
        if (error != nullptr) {
            *error = "input is not valid UTF-8";
        }
        return false;
    }
    if (target == EncodingKind::Unknown) {
        target = EncodingKind::Utf8;
    }
    switch (target) {
        case EncodingKind::Utf8:
        case EncodingKind::Ascii: {
            if (target == EncodingKind::Ascii && !AllAscii(utf8)) {
                if (error != nullptr) {
                    *error = "text contains characters that ASCII cannot represent";
                }
                return false;
            }
            *out = std::string(utf8);
            return true;
        }
        case EncodingKind::Utf8Bom: {
            out->reserve(utf8.size() + kUtf8BomSize);
            out->append(kUtf8Bom, kUtf8BomSize);
            out->append(utf8);
            return true;
        }
        case EncodingKind::Utf16LE:
            *out = EncodeUtf16Bytes(utf8, true, true);
            return true;
        case EncodingKind::Utf16BE:
            *out = EncodeUtf16Bytes(utf8, false, true);
            return true;
        case EncodingKind::Gb18030: {
            const std::wstring wide = Utf8ToUtf16(utf8);
            if (wide.empty()) {
                return true;
            }
            // GB18030 accepts WC_ERR_INVALID_CHARS but rejects combining it
            // with WC_NO_BEST_FIT_CHARS (ERROR_INVALID_FLAGS), and in that mode
            // the usedDefault out parameter must be NULL.
            const int required = ::WideCharToMultiByte(
                CP_GB18030, WC_ERR_INVALID_CHARS, wide.data(), static_cast<int>(wide.size()),
                nullptr, 0, nullptr, nullptr);
            if (required <= 0) {
                if (error != nullptr) {
                    *error = "text contains characters GB18030 cannot represent";
                }
                return false;
            }
            std::string encoded(static_cast<std::size_t>(required), '\0');
            const int written = ::WideCharToMultiByte(
                CP_GB18030, WC_ERR_INVALID_CHARS, wide.data(), static_cast<int>(wide.size()),
                encoded.data(), required, nullptr, nullptr);
            if (written != required) {
                if (error != nullptr) {
                    *error = "GB18030 encoding conversion failed";
                }
                return false;
            }
            *out = std::move(encoded);
            return true;
        }
        case EncodingKind::Ansi: {
            const std::wstring wide = Utf8ToUtf16(utf8);
            if (wide.empty()) {
                return true;
            }
            BOOL usedDefault = FALSE;
            const int required = ::WideCharToMultiByte(
                CP_ACP, WC_NO_BEST_FIT_CHARS, wide.data(), static_cast<int>(wide.size()),
                nullptr, 0, nullptr, &usedDefault);
            if (required <= 0 || usedDefault) {
                if (error != nullptr) {
                    *error =
                        "text contains characters the active ANSI code page cannot represent";
                }
                return false;
            }
            std::string encoded(static_cast<std::size_t>(required), '\0');
            usedDefault = FALSE;
            const int written = ::WideCharToMultiByte(
                CP_ACP, WC_NO_BEST_FIT_CHARS, wide.data(), static_cast<int>(wide.size()),
                encoded.data(), required, nullptr, &usedDefault);
            if (written != required || usedDefault) {
                if (error != nullptr) {
                    *error = "ANSI encoding conversion failed";
                }
                return false;
            }
            *out = std::move(encoded);
            return true;
        }
        case EncodingKind::Unknown:
            break;
    }
    if (error != nullptr) {
        *error = "unsupported target encoding";
    }
    return false;
}

bool LooksBinary(std::string_view bytes) {
    if (bytes.empty()) {
        return false;
    }
    const std::size_t limit = std::min<std::size_t>(bytes.size(), static_cast<std::size_t>(8192));
    std::size_t controls = 0;
    for (std::size_t index = 0; index < limit; ++index) {
        const auto value = static_cast<unsigned char>(bytes[index]);
        if (value == 0x00u) {
            return true;
        }
        const bool allowedWhitespace =
            value == 0x09u || value == 0x0Au || value == 0x0Cu || value == 0x0Du;
        if (!allowedWhitespace && (value < 0x20u || value == 0x7Fu)) {
            ++controls;
        }
    }
    return controls * 20 > limit;
}

}  // namespace npide
