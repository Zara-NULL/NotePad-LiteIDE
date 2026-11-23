// SPDX-License-Identifier: MIT
// Internal: language keyword tables shared by the registry, the lexical
// fallback highlighter and the local completion engine (W3.1 / W4.5).
#pragma once

#include <cstddef>
#include <string_view>

#include "core/LanguageId.hpp"

namespace npide::langdata {

// Static keyword table for `language`. Returns nullptr and count 0 when the
// language has no curated keyword list.
const char* const* keywordList(LanguageId language, std::size_t* count) noexcept;

// True when `word` is one of the language keywords (ASCII case-sensitive).
bool isKeyword(LanguageId language, std::string_view word) noexcept;

// Newline separated keyword list ("" when the language has none).
std::string_view keywordText(LanguageId language) noexcept;

// True for languages whose tokens are identifiers we want to suggest.
bool isIdentifierLanguage(LanguageId language) noexcept;

}  // namespace npide::langdata
