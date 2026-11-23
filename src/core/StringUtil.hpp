// SPDX-License-Identifier: MIT
// Small string helpers used across layers (ASCII fast paths only where safe).
#pragma once

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

namespace npide::str {

std::string_view TrimLeft(std::string_view text) noexcept;
std::string_view TrimRight(std::string_view text) noexcept;
std::string_view Trim(std::string_view text) noexcept;
std::string TrimCopy(std::string_view text);

bool StartsWith(std::string_view text, std::string_view prefix) noexcept;
bool EndsWith(std::string_view text, std::string_view suffix) noexcept;
bool StartsWithI(std::string_view text, std::string_view prefix) noexcept;
bool EndsWithI(std::string_view text, std::string_view suffix) noexcept;
bool EqualsI(std::string_view a, std::string_view b) noexcept;

// ASCII-only lower/upper; non-ASCII bytes are preserved untouched.
std::string ToLowerAscii(std::string_view text);
std::string ToUpperAscii(std::string_view text);
char ToLowerAscii(char c) noexcept;

std::vector<std::string_view> Split(std::string_view text, char delimiter);
std::vector<std::string> SplitCopy(std::string_view text, char delimiter);
std::string Join(const std::vector<std::string>& parts, std::string_view separator);
std::string ReplaceAll(std::string_view text, std::string_view from, std::string_view to);

bool ContainsI(std::string_view text, std::string_view needle) noexcept;

// printf-style formatting into std::string (UTF-8 safe for ASCII format text).
std::string Format(const char* format, ...);

std::string FormatSize(std::uint64_t bytes);
std::string FormatDurationMs(double ms);

// Parses decimal integer, returns false on error.
bool ParseInt(std::string_view text, long long& out) noexcept;

// Fuzzy subsequence match (used by completion / quick open / outline filter).
// Returns a score >= 0 when `needle` is a subsequence of `haystack`, -1 otherwise.
int FuzzyMatch(std::string_view haystack, std::string_view needle, bool caseSensitive);

// Replaces control characters with spaces (used for one-line UI labels).
std::string ToSingleLine(std::string_view text);

}  // namespace npide::str
