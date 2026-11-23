// SPDX-License-Identifier: MIT
// UTF-8 <-> UTF-16/32 conversion. The Win32 boundary is always converted
// deterministically here; no CP_ACP narrow-char assumption is allowed (NFR-06).
#pragma once

#include <cstddef>
#include <string>
#include <string_view>

namespace npide {

// True when the byte sequence is well formed UTF-8 (rejects overlongs,
// surrogates and > U+10FFFF).
bool Utf8IsValid(std::string_view text) noexcept;
// Returns false and optionally the byte offset of the first invalid byte.
bool Utf8Validate(std::string_view text, std::size_t* badOffset = nullptr) noexcept;

// Number of Unicode scalar values.
std::size_t Utf8CodePointCount(std::string_view text) noexcept;
// Number of UTF-16 code units (what LSP / Win32 need).
std::size_t Utf16Length(std::string_view text) noexcept;

std::wstring Utf8ToUtf16(std::string_view text);
std::string Utf16ToUtf8(std::wstring_view text);
std::u32string Utf8ToUtf32(std::string_view text);
std::string Utf32ToUtf8(std::u32string_view text);

// Win32 / cold-model aliases (wide text is UTF-16LE on Windows).
std::string WideToUtf8(std::wstring_view text);
std::wstring Utf8ToWide(std::string_view text);

// Replaces malformed sequences with U+FFFD.
std::string SanitizeUtf8(std::string_view text);

// Codepoint-aware navigation. Offsets are clamped to [0, size].
std::size_t Utf8NextCodePoint(std::string_view text, std::size_t offset) noexcept;
std::size_t Utf8PrevCodePoint(std::string_view text, std::size_t offset) noexcept;
char32_t Utf8DecodeAt(std::string_view text, std::size_t offset, std::size_t* next = nullptr) noexcept;

void AppendUtf8(std::string& out, char32_t codepoint);
void AppendUtf16(std::wstring& out, char32_t codepoint);

// Converts UTF-16 code-unit column (LSP position) to UTF-8 byte column and back,
// for a single line of UTF-8 text.
std::size_t Utf16ColumnToUtf8Column(std::string_view line, std::size_t utf16Column);
std::size_t Utf8ColumnToUtf16Column(std::string_view line, std::size_t utf8Column);

}  // namespace npide
