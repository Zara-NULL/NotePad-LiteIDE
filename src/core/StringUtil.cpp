// SPDX-License-Identifier: MIT
// NotePad-LiteIDE - small string utilities.
#include "core/StringUtil.hpp"

#include <algorithm>
#include <charconv>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <vector>

namespace npide::str {

namespace {

bool IsSpaceByte(char value) noexcept {
    return value == ' ' || value == '\t' || value == '\r' || value == '\n' || value == '\v' ||
           value == '\f';
}

}  // namespace

std::string_view TrimLeft(std::string_view text) noexcept {
    std::size_t index = 0;
    while (index < text.size() && IsSpaceByte(text[index])) {
        ++index;
    }
    return text.substr(index);
}

std::string_view TrimRight(std::string_view text) noexcept {
    std::size_t size = text.size();
    while (size > 0 && IsSpaceByte(text[size - 1])) {
        --size;
    }
    return text.substr(0, size);
}

std::string_view Trim(std::string_view text) noexcept {
    return TrimRight(TrimLeft(text));
}

std::string TrimCopy(std::string_view text) {
    const std::string_view trimmed = Trim(text);
    return std::string(trimmed);
}

bool StartsWith(std::string_view text, std::string_view prefix) noexcept {
    return text.size() >= prefix.size() && text.compare(0, prefix.size(), prefix) == 0;
}

bool EndsWith(std::string_view text, std::string_view suffix) noexcept {
    return text.size() >= suffix.size() &&
           text.compare(text.size() - suffix.size(), suffix.size(), suffix) == 0;
}

bool EqualsI(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
    for (std::size_t index = 0; index < a.size(); ++index) {
        if (ToLowerAscii(a[index]) != ToLowerAscii(b[index])) {
            return false;
        }
    }
    return true;
}

bool StartsWithI(std::string_view text, std::string_view prefix) noexcept {
    return text.size() >= prefix.size() && EqualsI(text.substr(0, prefix.size()), prefix);
}

bool EndsWithI(std::string_view text, std::string_view suffix) noexcept {
    return text.size() >= suffix.size() &&
           EqualsI(text.substr(text.size() - suffix.size()), suffix);
}

char ToLowerAscii(char c) noexcept {
    if (c >= 'A' && c <= 'Z') {
        return static_cast<char>(c - 'A' + 'a');
    }
    return c;
}

std::string ToLowerAscii(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    for (char value : text) {
        out.push_back(ToLowerAscii(value));
    }
    return out;
}

std::string ToUpperAscii(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    for (char value : text) {
        if (value >= 'a' && value <= 'z') {
            out.push_back(static_cast<char>(value - 'a' + 'A'));
        } else {
            out.push_back(value);
        }
    }
    return out;
}

std::vector<std::string_view> Split(std::string_view text, char delimiter) {
    std::vector<std::string_view> parts;
    std::size_t start = 0;
    while (true) {
        const std::size_t position = text.find(delimiter, start);
        if (position == std::string_view::npos) {
            parts.push_back(text.substr(start));
            break;
        }
        parts.push_back(text.substr(start, position - start));
        start = position + 1;
    }
    return parts;
}

std::vector<std::string> SplitCopy(std::string_view text, char delimiter) {
    std::vector<std::string> parts;
    for (const std::string_view part : Split(text, delimiter)) {
        parts.emplace_back(part);
    }
    return parts;
}

std::string Join(const std::vector<std::string>& parts, std::string_view separator) {
    std::size_t total = 0;
    for (const std::string& part : parts) {
        total += part.size();
    }
    if (parts.size() > 1) {
        total += separator.size() * (parts.size() - 1);
    }
    std::string out;
    out.reserve(total);
    for (std::size_t index = 0; index < parts.size(); ++index) {
        if (index != 0) {
            out.append(separator);
        }
        out.append(parts[index]);
    }
    return out;
}

std::string ReplaceAll(std::string_view text, std::string_view from, std::string_view to) {
    if (from.empty() || text.empty()) {
        return std::string(text);
    }
    std::string out;
    out.reserve(text.size());
    std::size_t start = 0;
    while (start < text.size()) {
        const std::size_t position = text.find(from, start);
        if (position == std::string_view::npos) {
            out.append(text.substr(start));
            break;
        }
        out.append(text.substr(start, position - start));
        out.append(to);
        start = position + from.size();
    }
    return out;
}

bool ContainsI(std::string_view text, std::string_view needle) noexcept {
    if (needle.empty()) {
        return true;
    }
    if (needle.size() > text.size()) {
        return false;
    }
    for (std::size_t start = 0; start + needle.size() <= text.size(); ++start) {
        if (EqualsI(text.substr(start, needle.size()), needle)) {
            return true;
        }
    }
    return false;
}

std::string Format(const char* format, ...) {
    if (format == nullptr) {
        return {};
    }
    va_list args;
    va_start(args, format);
    va_list counter;
    va_copy(counter, args);
    const int needed = std::vsnprintf(nullptr, 0, format, counter);
    va_end(counter);
    if (needed < 0) {
        va_end(args);
        return {};
    }
    std::vector<char> buffer(static_cast<std::size_t>(needed) + 1u, '\0');
    std::vsnprintf(buffer.data(), buffer.size(), format, args);
    va_end(args);
    return std::string(buffer.data(), static_cast<std::size_t>(needed));
}

std::string FormatSize(std::uint64_t bytes) {
    constexpr const char* kUnits[] = {"B", "KB", "MB", "GB", "TB"};
    double value = static_cast<double>(bytes);
    std::size_t unit = 0;
    while (value >= 1024.0 && unit + 1 < (sizeof(kUnits) / sizeof(kUnits[0]))) {
        value /= 1024.0;
        ++unit;
    }
    if (unit == 0) {
        return Format("%llu B", static_cast<unsigned long long>(bytes));
    }
    if (value < 10.0) {
        return Format("%.2f %s", value, kUnits[unit]);
    }
    if (value < 100.0) {
        return Format("%.1f %s", value, kUnits[unit]);
    }
    return Format("%.0f %s", value, kUnits[unit]);
}

std::string FormatDurationMs(double ms) {
    if (ms < 0.0) {
        ms = 0.0;
    }
    if (ms < 1.0) {
        return Format("%.3f ms", ms);
    }
    if (ms < 10.0) {
        return Format("%.2f ms", ms);
    }
    if (ms < 1000.0) {
        return Format("%.1f ms", ms);
    }
    return Format("%.2f s", ms / 1000.0);
}

bool ParseInt(std::string_view text, long long& out) noexcept {
    const std::string_view trimmed = Trim(text);
    if (trimmed.empty()) {
        return false;
    }
    long long value = 0;
    const char* first = trimmed.data();
    const char* last = trimmed.data() + trimmed.size();
    const std::from_chars_result result = std::from_chars(first, last, value, 10);
    if (result.ec != std::errc() || result.ptr != last) {
        return false;
    }
    out = value;
    return true;
}

int FuzzyMatch(std::string_view haystack, std::string_view needle, bool caseSensitive) {
    if (needle.empty()) {
        return 0;
    }
    if (needle.size() > haystack.size()) {
        return -1;
    }
    int score = 0;
    std::size_t cursor = 0;
    std::size_t lastMatch = std::string_view::npos;
    const char* separators = "/\\._ -:";
    for (const char rawNeedle : needle) {
        const char wanted = caseSensitive ? rawNeedle : ToLowerAscii(rawNeedle);
        bool matched = false;
        while (cursor < haystack.size()) {
            const char hay = haystack[cursor];
            const char folded = caseSensitive ? hay : ToLowerAscii(hay);
            if (folded == wanted) {
                score += 4;
                if (lastMatch != std::string_view::npos && cursor == lastMatch + 1) {
                    score += 6;
                }
                if (cursor == 0) {
                    score += 8;
                } else if (std::strchr(separators, haystack[cursor - 1]) != nullptr) {
                    score += 8;
                } else {
                    score += 1;
                }
                lastMatch = cursor;
                ++cursor;
                matched = true;
                break;
            }
            ++cursor;
        }
        if (!matched) {
            return -1;
        }
    }
    const std::size_t spread = haystack.size() - needle.size();
    score -= static_cast<int>(std::min<std::size_t>(spread, 16));
    return score > 0 ? score : 0;
}

std::string ToSingleLine(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    for (const char value : text) {
        const unsigned char byte = static_cast<unsigned char>(value);
        if (byte < 0x20 || byte == 0x7F) {
            out.push_back(' ');
        } else {
            out.push_back(value);
        }
    }
    return out;
}

}  // namespace npide::str
