// SPDX-License-Identifier: MIT
// Read-only registry helpers for toolchain probing (no writes: SB-O03).
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace npide::registry {

// Roots: HKEY_LOCAL_MACHINE, HKEY_CURRENT_USER, HKEY_CLASSES_ROOT.
std::optional<std::string> readString(void* rootKey, std::wstring_view subKey,
                                      std::wstring_view valueName);
std::optional<std::uint32_t> readDword(void* rootKey, std::wstring_view subKey,
                                       std::wstring_view valueName);
std::optional<std::uint64_t> readQword(void* rootKey, std::wstring_view subKey,
                                       std::wstring_view valueName);
std::vector<std::wstring> enumSubKeys(void* rootKey, std::wstring_view subKey);
bool keyExists(void* rootKey, std::wstring_view subKey);

// Expands REG_EXPAND_SZ style environment strings (%ProgramFiles% ...).
std::string expandEnvironment(std::string_view utf8);

}  // namespace npide::registry
