// SPDX-License-Identifier: MIT
// Multi-encoding detection / decoding / encoding (FR-03 / NP-03 / SB-D02).
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

#include "core/Types.hpp"

namespace npide {

enum class EncodingKind : std::uint8_t {
    Unknown = 0,
    Ascii,
    Utf8,
    Utf8Bom,
    Utf16LE,
    Utf16BE,
    Gb18030,  // superset of GBK/CP936
    Ansi,     // active code page fallback
};

enum class LineEnding : std::uint8_t {
    None = 0,  // no line breaks in the buffer
    Crlf,
    Lf,
    Cr,
    Mixed,
};

const char* ToString(EncodingKind kind);
const char* ToString(LineEnding ending);
EncodingKind EncodingFromName(std::string_view name);
LineEnding LineEndingFromName(std::string_view name);
std::string EncodingToName(EncodingKind kind);

struct EolStatistics {
    Size crlf = 0;
    Size lf = 0;
    Size cr = 0;
    Size mixedLines = 0;
    LineEnding dominant() const noexcept;
    Size total() const noexcept { return crlf + lf + cr; }
};

struct TextMetadata {
    EncodingKind encoding = EncodingKind::Utf8;
    LineEnding lineEnding = LineEnding::Lf;
    EolStatistics eol;
    bool hasBom = false;
    bool hadMixedEol = false;
    Size byteSize = 0;
};

struct DecodeResult {
    bool ok = false;
    std::string utf8;
    TextMetadata meta;
    std::string error;
};

// Detects and decodes. BOM wins; then strict UTF-8 validation; then UTF-16
// pattern heuristics; then GB18030 validation; then system ANSI.
DecodeResult DecodeToUtf8(std::string_view bytes);

// Detects encoding only (never allocates the decoded text).
EncodingKind DetectEncoding(std::string_view bytes, bool* hasBom = nullptr);

EolStatistics AnalyzeLineEndings(std::string_view utf8);
LineEnding DetectLineEnding(std::string_view utf8);

// Encodes UTF-8 text back into the requested on-disk encoding.
// For Utf8/Utf8Bom the bytes are returned as-is (plus BOM when requested).
bool EncodeFromUtf8(std::string_view utf8, EncodingKind target, std::string* out, std::string* error);

// Rewrites all line endings to `target` (lossless for the chosen style).
std::string ConvertLineEndings(std::string_view utf8, LineEnding target);

// Normalizes internally to LF for parsing convenience (optional helper).
std::string NormalizeToLf(std::string_view utf8);

// True when the buffer contains a NUL or is otherwise binary (workspace search).
bool LooksBinary(std::string_view bytes);

}  // namespace npide
