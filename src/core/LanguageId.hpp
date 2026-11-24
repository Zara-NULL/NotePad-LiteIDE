// SPDX-License-Identifier: MIT
// Language identity shared by editor / intelligence / UI.
#pragma once

#include <cstdint>
#include <string_view>

namespace npide {

enum class LanguageId : std::uint8_t {
    PlainText = 0,
    C,
    Cpp,
    Lua,
    Json,
    Jsonc,
    Markdown,
    CMake,
    PowerShell,
    Batch,
    Rust,
    Go,
    CSharp,
    JavaScript,
    TypeScript,
    Yaml,
    Toml,
    Python,
    Shell,
    Sql,
    Html,
    Xml,
    Css,
    Java,
    Ini,
    Makefile,
    Dockerfile,
    Count,
};

const char* ToString(LanguageId id);          // "cpp", "lua", "json", ...
const char* DisplayName(LanguageId id);       // "C++", "Lua", "JSON with Comments"

// Maps a file extension (with or without dot, case-insensitive) to a language.
LanguageId LanguageFromExtension(std::string_view extension);
LanguageId LanguageFromPath(std::string_view path);

// Best-effort detection from the first bytes of a document: '#!' shebang
// (bash/env python3/env node), XML declaration, HTML doctype and a few
// extension-less formats (INI sections / Dockerfile / Makefile). Used for
// files without a useful extension; never executes anything.
LanguageId LanguageFromContent(std::string_view prefix);

// Deterministic single-line comment token(s) used by toggle-comment.
std::string_view LineCommentToken(LanguageId id);

bool IsCodeLanguage(LanguageId id) noexcept;

}  // namespace npide
