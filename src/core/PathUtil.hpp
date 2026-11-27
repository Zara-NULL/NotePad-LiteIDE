// SPDX-License-Identifier: MIT
// Windows path helpers. All operations are pure string logic plus
// GetFullPathNameW; no filesystem traversal happens here.
#pragma once

#include <filesystem>
#include <string>
#include <string_view>

namespace npide::path {

namespace fs = std::filesystem;

// Deterministic, locale-independent UTF-8 conversions (NFR-06 / SR-07).
// Business code must use these instead of path::string()/generic_string(),
// which return the ANSI code page on Windows and corrupt non-ASCII paths.
std::string PathToUtf8(const fs::path& path);
fs::path PathFromUtf8(std::string_view utf8);

// Normalizes separators to '\\' and removes redundant "." / trailing slashes.
std::string Normalize(std::string_view path);

// Absolute normalized path (GetFullPathNameW). Falls back to Normalize().
std::string Absolute(std::string_view path);
fs::path AbsolutePath(const fs::path& path);

// Canonical form that follows symlinks/junctions (GetFinalPathNameByHandleW).
// v1.4.5 (LIVE-R14-01 / SR-36 / RAC-108): a path that does not exist yet is
// resolved from its LONGEST EXISTING ancestor - the real physical prefix is
// obtained with GetFinalPathNameByHandleW and the missing tail is appended
// lexically, so a junction inside the existing prefix is followed before the
// tail is added. FAIL-CLOSED: returns an empty string when not even the volume
// root can be resolved. Callers making a security decision must treat the empty
// result as "not resolvable" and must never fall back to the lexical form.
std::string CanonicalExisting(std::string_view path);
fs::path CanonicalExistingPath(const fs::path& path);

bool IsAbsolute(std::string_view path) noexcept;
std::string FileName(std::string_view path);
std::string Stem(std::string_view path);
// Lower-case extension including the dot (".cpp").
std::string ExtensionLower(std::string_view path);
std::string Parent(std::string_view path);
std::string Join(std::string_view a, std::string_view b);

// True when `child` is inside `parent` (or equal). Case-insensitive.
bool IsUnder(std::string_view child, std::string_view parent);
bool IsSamePath(std::string_view a, std::string_view b);

// Adds the \\?\ prefix when the path is long or contains spaces beyond limits.
std::string ToLongPath(std::string_view path);
// Display form: converts \\?\C:\... back to C:\...
std::string FromLongPath(std::string_view path);

// file:///C:/x/y.cpp URI helpers used by the LSP client.
std::string PathToUri(const fs::path& path);
std::string UriToPath(std::string_view uri);

// Win32 reserved device names (CON, PRN, AUX, NUL, COM1.., LPT1..) check on a
// single path component, for SB-D04 validation. Empty component -> false.
bool IsReservedDeviceName(std::string_view component);

// True when the path contains characters forbidden by Win32 or NUL bytes.
bool HasInvalidCharacters(std::string_view path, bool allowWildcards = false);

// Compares two paths for equality after normalization (case-insensitive).
bool EqualI(std::string_view a, std::string_view b) noexcept;

}  // namespace npide::path
