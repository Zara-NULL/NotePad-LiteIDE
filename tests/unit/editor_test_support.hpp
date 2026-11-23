// SPDX-License-Identifier: MIT
// Editor test helpers: synthetic text, file-time manipulation and byte fixtures.
#pragma once

#include <windows.h>

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>

#include "sec_test_support.hpp"

namespace npide::test {

inline std::string RepeatLines(std::size_t count, std::string_view line = "line") {
    std::string out;
    out.reserve(count * (line.size() + 1));
    for (std::size_t i = 0; i < count; ++i) {
        out.append(line);
        out.push_back('\n');
    }
    return out;
}

// Shifts the file's last-write time by `seconds` (can be negative) so external
// change detection can be exercised deterministically.
inline bool ShiftFileTime(const std::filesystem::path& path, std::int64_t seconds) {
    HANDLE handle = ::CreateFileW(path.c_str(), FILE_WRITE_ATTRIBUTES,
                                  FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                  nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE) return false;
    FILETIME creation{};
    FILETIME access{};
    FILETIME write{};
    bool ok = ::GetFileTime(handle, &creation, &access, &write) != 0;
    if (ok) {
        ULARGE_INTEGER value{};
        value.LowPart = write.dwLowDateTime;
        value.HighPart = write.dwHighDateTime;
        const std::int64_t ticks =
            static_cast<std::int64_t>(value.QuadPart) + seconds * 10'000'000;
        ULARGE_INTEGER shifted{};
        shifted.QuadPart = static_cast<ULONGLONG>(ticks < 0 ? 0 : ticks);
        write.dwLowDateTime = shifted.LowPart;
        write.dwHighDateTime = shifted.HighPart;
        ok = ::SetFileTime(handle, &creation, &access, &write) != 0;
    }
    ::CloseHandle(handle);
    return ok;
}

inline std::string Utf8BomBytes(std::string_view text) {
    return std::string("\xEF\xBB\xBF", 3) + std::string(text);
}

inline std::string Utf16LeBytes(std::string_view asciiText) {
    std::string out("\xFF\xFE", 2);
    out.reserve(2 + asciiText.size() * 2);
    for (const char c : asciiText) {
        out.push_back(c);
        out.push_back('\0');
    }
    return out;
}

}  // namespace npide::test
