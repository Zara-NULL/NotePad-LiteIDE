// SPDX-License-Identifier: MIT
// NotePad-LiteIDE - read-only registry helpers for toolchain probing
// (SB-O03: no writes, ever).
#include "platform/RegistryQuery.hpp"

#include <windows.h>

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "core/Encoding.hpp"
#include "core/StringUtil.hpp"

namespace npide::registry {

namespace {

HKEY ToHandle(void* rootKey) noexcept {
    return reinterpret_cast<HKEY>(rootKey);
}

class ScopedKey {
public:
    ScopedKey() = default;
    ~ScopedKey() {
        if (key_ != nullptr) {
            ::RegCloseKey(key_);
        }
    }
    ScopedKey(const ScopedKey&) = delete;
    ScopedKey& operator=(const ScopedKey&) = delete;

    bool open(HKEY root, const std::wstring& subKey) {
        return ::RegOpenKeyExW(root, subKey.c_str(), 0, KEY_READ, &key_) == ERROR_SUCCESS;
    }
    HKEY get() const noexcept { return key_; }

private:
    HKEY key_ = nullptr;
};

std::optional<std::vector<unsigned char>> ReadRawValue(HKEY key, const std::wstring& valueName,
                                                       DWORD* typeOut) {
    DWORD type = 0;
    DWORD size = 0;
    if (::RegQueryValueExW(key, valueName.c_str(), nullptr, &type, nullptr, &size) !=
        ERROR_SUCCESS) {
        return std::nullopt;
    }
    if (size == 0) {
        if (typeOut != nullptr) {
            *typeOut = type;
        }
        return std::vector<unsigned char>{};
    }
    std::vector<unsigned char> data(static_cast<std::size_t>(size), 0);
    if (::RegQueryValueExW(key, valueName.c_str(), nullptr, &type, data.data(), &size) !=
        ERROR_SUCCESS) {
        return std::nullopt;
    }
    data.resize(static_cast<std::size_t>(size));
    if (typeOut != nullptr) {
        *typeOut = type;
    }
    return data;
}

std::string WideBytesToUtf8(const std::vector<unsigned char>& data) {
    if (data.empty()) {
        return {};
    }
    const auto* characters = reinterpret_cast<const wchar_t*>(data.data());
    const std::size_t count = data.size() / sizeof(wchar_t);
    std::wstring text(characters, count);
    while (!text.empty() && text.back() == L'\0') {
        text.pop_back();
    }
    return WideToUtf8(text);
}

}  // namespace

std::optional<std::string> readString(void* rootKey, std::wstring_view subKey,
                                      std::wstring_view valueName) {
    ScopedKey key;
    if (!key.open(ToHandle(rootKey), std::wstring(subKey))) {
        return std::nullopt;
    }
    DWORD type = 0;
    const std::optional<std::vector<unsigned char>> raw =
        ReadRawValue(key.get(), std::wstring(valueName), &type);
    if (!raw.has_value()) {
        return std::nullopt;
    }
    if (type == REG_SZ || type == REG_EXPAND_SZ) {
        std::string text = WideBytesToUtf8(*raw);
        if (type == REG_EXPAND_SZ) {
            text = expandEnvironment(text);
        }
        return text;
    }
    if (type == REG_MULTI_SZ) {
        // Join multi strings with ';' so probing callers can split them.
        std::wstring joined;
        const auto* characters = reinterpret_cast<const wchar_t*>(raw->data());
        const std::size_t count = raw->size() / sizeof(wchar_t);
        std::wstring current;
        for (std::size_t index = 0; index < count; ++index) {
            const wchar_t value = characters[index];
            if (value == L'\0') {
                if (!current.empty()) {
                    if (!joined.empty()) {
                        joined.push_back(L';');
                    }
                    joined.append(current);
                    current.clear();
                }
            } else {
                current.push_back(value);
            }
        }
        if (!current.empty()) {
            if (!joined.empty()) {
                joined.push_back(L';');
            }
            joined.append(current);
        }
        return WideToUtf8(joined);
    }
    return std::nullopt;
}

std::optional<std::uint32_t> readDword(void* rootKey, std::wstring_view subKey,
                                       std::wstring_view valueName) {
    ScopedKey key;
    if (!key.open(ToHandle(rootKey), std::wstring(subKey))) {
        return std::nullopt;
    }
    DWORD type = 0;
    const std::optional<std::vector<unsigned char>> raw =
        ReadRawValue(key.get(), std::wstring(valueName), &type);
    if (!raw.has_value() || type != REG_DWORD || raw->size() < sizeof(DWORD)) {
        return std::nullopt;
    }
    DWORD value = 0;
    for (std::size_t index = 0; index < sizeof(DWORD); ++index) {
        value |= static_cast<DWORD>((*raw)[index]) << (index * 8);
    }
    return static_cast<std::uint32_t>(value);
}

std::optional<std::uint64_t> readQword(void* rootKey, std::wstring_view subKey,
                                       std::wstring_view valueName) {
    ScopedKey key;
    if (!key.open(ToHandle(rootKey), std::wstring(subKey))) {
        return std::nullopt;
    }
    DWORD type = 0;
    const std::optional<std::vector<unsigned char>> raw =
        ReadRawValue(key.get(), std::wstring(valueName), &type);
    if (!raw.has_value() || type != REG_QWORD || raw->size() < sizeof(std::uint64_t)) {
        return std::nullopt;
    }
    std::uint64_t value = 0;
    for (std::size_t index = 0; index < sizeof(std::uint64_t); ++index) {
        value |= static_cast<std::uint64_t>((*raw)[index]) << (index * 8);
    }
    return value;
}

std::vector<std::wstring> enumSubKeys(void* rootKey, std::wstring_view subKey) {
    std::vector<std::wstring> names;
    ScopedKey key;
    if (!key.open(ToHandle(rootKey), std::wstring(subKey))) {
        return names;
    }
    std::wstring buffer(256, L'\0');
    for (DWORD index = 0;; ++index) {
        DWORD length = static_cast<DWORD>(buffer.size());
        const LONG result = ::RegEnumKeyExW(key.get(), index, buffer.data(), &length, nullptr,
                                            nullptr, nullptr, nullptr);
        if (result == ERROR_NO_MORE_ITEMS) {
            break;
        }
        if (result == ERROR_MORE_DATA) {
            buffer.resize(static_cast<std::size_t>(length) + 1);
            --index;  // retry the same index with a bigger buffer
            continue;
        }
        if (result != ERROR_SUCCESS) {
            break;
        }
        names.emplace_back(buffer.data(), static_cast<std::size_t>(length));
    }
    return names;
}

bool keyExists(void* rootKey, std::wstring_view subKey) {
    HKEY key = nullptr;
    const LONG result =
        ::RegOpenKeyExW(ToHandle(rootKey), std::wstring(subKey).c_str(), 0, KEY_READ, &key);
    if (result != ERROR_SUCCESS) {
        return false;
    }
    ::RegCloseKey(key);
    return true;
}

std::string expandEnvironment(std::string_view utf8) {
    if (utf8.empty()) {
        return {};
    }
    const std::wstring wide = Utf8ToWide(utf8);
    DWORD required = ::ExpandEnvironmentStringsW(wide.c_str(), nullptr, 0);
    if (required == 0) {
        return std::string(utf8);
    }
    std::wstring buffer(static_cast<std::size_t>(required), L'\0');
    const DWORD written = ::ExpandEnvironmentStringsW(wide.c_str(), buffer.data(), required);
    if (written == 0 || written > required) {
        return std::string(utf8);
    }
    buffer.resize(static_cast<std::size_t>(written > 0 ? written - 1 : 0));
    return WideToUtf8(buffer);
}

}  // namespace npide::registry
