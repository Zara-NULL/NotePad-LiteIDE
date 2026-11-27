// SPDX-License-Identifier: MIT
// NotePad-LiteIDE - Windows path helpers (pure string logic + Win32 canonical
// resolution). No directory traversal happens here.
#include "core/PathUtil.hpp"

#include <windows.h>

#include <algorithm>
#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

#include "core/Encoding.hpp"

namespace npide::path {

namespace {

class ScopedHandle {
public:
    ScopedHandle() = default;
    explicit ScopedHandle(HANDLE handle) noexcept : handle_(handle) {}
    ~ScopedHandle() {
        if (handle_ != nullptr && handle_ != INVALID_HANDLE_VALUE) {
            ::CloseHandle(handle_);
        }
    }
    ScopedHandle(const ScopedHandle&) = delete;
    ScopedHandle& operator=(const ScopedHandle&) = delete;

    HANDLE get() const noexcept { return handle_; }
    bool valid() const noexcept { return handle_ != nullptr && handle_ != INVALID_HANDLE_VALUE; }

private:
    HANDLE handle_ = nullptr;
};

bool IsAsciiAlpha(char value) noexcept {
    return (value >= 'A' && value <= 'Z') || (value >= 'a' && value <= 'z');
}

char LowerAscii(char value) noexcept {
    if (value >= 'A' && value <= 'Z') {
        return static_cast<char>(value - 'A' + 'a');
    }
    return value;
}

bool EqualAsciiIgnoreCase(std::string_view left, std::string_view right) noexcept {
    if (left.size() != right.size()) {
        return false;
    }
    for (std::size_t index = 0; index < left.size(); ++index) {
        if (LowerAscii(left[index]) != LowerAscii(right[index])) {
            return false;
        }
    }
    return true;
}

// Native (wide) <-> UTF-8 helper for std::filesystem::path.
std::string NativePathToUtf8(const fs::path& value) {
    const std::wstring native = value.native();
    return WideToUtf8(native);
}

fs::path Utf8ToNativePath(std::string_view value) {
    return fs::path(Utf8ToWide(value));
}

std::vector<std::string> TokenizeComponents(std::string_view text) {
    std::vector<std::string> parts;
    std::size_t start = 0;
    while (start < text.size()) {
        const std::size_t position = text.find('\\', start);
        std::string_view token;
        if (position == std::string_view::npos) {
            token = text.substr(start);
            start = text.size();
        } else {
            token = text.substr(start, position - start);
            start = position + 1;
        }
        if (token.empty() || token == ".") {
            continue;
        }
        parts.emplace_back(token);
    }
    return parts;
}

std::string JoinComponents(const std::vector<std::string>& parts, std::size_t first,
                           std::string root) {
    bool firstPart = true;
    std::string out = std::move(root);
    for (std::size_t index = first; index < parts.size(); ++index) {
        if (!firstPart) {
            out.push_back('\\');
        }
        out.append(parts[index]);
        firstPart = false;
    }
    return out;
}

// One CreateFileW + GetFinalPathNameByHandleW round-trip on an existing entry
// (file, directory, junction or symlink): returns the real physical path with
// the "\\?\" device prefix stripped and all separators normalized. False when
// the path does not exist or the volume does not resolve it.
bool ResolveFinalPath(std::string_view path, std::string* out) {
    if (out == nullptr || path.empty()) {
        return false;
    }
    const std::wstring wide = Utf8ToWide(path);
    ScopedHandle handle(::CreateFileW(wide.c_str(), FILE_READ_ATTRIBUTES,
                                      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                      nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr));
    if (!handle.valid()) {
        return false;
    }
    const DWORD required =
        ::GetFinalPathNameByHandleW(handle.get(), nullptr, 0, FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    if (required == 0) {
        return false;
    }
    std::wstring buffer(static_cast<std::size_t>(required) + 1u, L'\0');
    const DWORD written = ::GetFinalPathNameByHandleW(
        handle.get(), buffer.data(), static_cast<DWORD>(buffer.size()),
        FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    if (written == 0 || written >= buffer.size()) {
        return false;
    }
    buffer.resize(static_cast<std::size_t>(written));
    std::string result = WideToUtf8(buffer);
    if (result.rfind("\\\\?\\UNC\\", 0) == 0) {
        result = "\\\\" + result.substr(8);
    } else if (result.rfind("\\\\?\\", 0) == 0) {
        result = result.substr(4);
    }
    *out = Normalize(result);
    return true;
}

}  // namespace

std::string PathToUtf8(const fs::path& path) {
    return WideToUtf8(path.native());
}

fs::path PathFromUtf8(std::string_view utf8) {
    return fs::path(Utf8ToWide(utf8));
}

std::string Normalize(std::string_view path) {
    if (path.empty()) {
        return {};
    }
    std::string replaced(path);
    for (char& value : replaced) {
        if (value == '/') {
            value = '\\';
        }
    }
    const std::vector<std::string> parts = TokenizeComponents(replaced);
    std::string root;
    std::size_t index = 0;
    if (replaced.rfind("\\\\?\\", 0) == 0 || replaced.rfind("\\\\.\\", 0) == 0) {
        // \\?\ device namespace: keep the prefix and the following drive / UNC.
        root = "\\\\";
        if (!parts.empty()) {
            root += parts[0];
            root.push_back('\\');
            index = 1;
        }
        if (index < parts.size() && parts[index].size() == 2 && parts[index][1] == ':') {
            root += parts[index];
            root.push_back('\\');
            ++index;
        } else if (index < parts.size() && EqualAsciiIgnoreCase(parts[index], "UNC")) {
            root += "UNC\\";
            ++index;
            if (index + 1 < parts.size()) {
                root += parts[index];
                root.push_back('\\');
                root += parts[index + 1];
                root.push_back('\\');
                index += 2;
            }
        }
        return JoinComponents(parts, index, std::move(root));
    }
    if (replaced.rfind("\\\\", 0) == 0) {
        // UNC \\server\share
        if (parts.size() >= 2) {
            root = "\\\\" + parts[0] + "\\" + parts[1];
            index = 2;
            if (index < parts.size()) {
                root.push_back('\\');
            }
        } else if (parts.size() == 1) {
            root = "\\\\" + parts[0];
            index = 1;
            root.push_back('\\');
        }
        return JoinComponents(parts, index, std::move(root));
    }
    if (!parts.empty() && parts[0].size() == 2 && parts[0][1] == ':') {
        root = parts[0];
        root.push_back('\\');
        index = 1;
        return JoinComponents(parts, index, std::move(root));
    }
    if (!replaced.empty() && replaced[0] == '\\') {
        root = "\\";
        return JoinComponents(parts, 0, std::move(root));
    }
    if (parts.empty()) {
        return ".";
    }
    return JoinComponents(parts, 0, std::move(root));
}

bool IsAbsolute(std::string_view path) noexcept {
    if (path.size() >= 3 && IsAsciiAlpha(path[0]) && path[1] == ':' &&
        (path[2] == '\\' || path[2] == '/')) {
        return true;
    }
    if (path.size() >= 2 && path[0] == '\\' && (path[1] == '\\' || path[1] == '/')) {
        return true;  // UNC or device path
    }
    return false;
}

std::string Absolute(std::string_view path) {
    if (path.empty()) {
        return {};
    }
    const std::wstring wide = Utf8ToWide(path);
    const DWORD required = ::GetFullPathNameW(wide.c_str(), 0, nullptr, nullptr);
    if (required == 0) {
        return Normalize(path);
    }
    std::wstring buffer(static_cast<std::size_t>(required), L'\0');
    const DWORD written =
        ::GetFullPathNameW(wide.c_str(), static_cast<DWORD>(buffer.size()), buffer.data(), nullptr);
    if (written == 0 || written >= buffer.size()) {
        return Normalize(path);
    }
    buffer.resize(static_cast<std::size_t>(written));
    return Normalize(WideToUtf8(buffer));
}

fs::path AbsolutePath(const fs::path& path) {
    return Utf8ToNativePath(Absolute(NativePathToUtf8(path)));
}

std::string CanonicalExisting(std::string_view path) {
    if (path.empty()) {
        return {};
    }
    // v1.4.5 (LIVE-R14-01 / SR-36 / RAC-108): fast path - the target itself
    // exists, so one handle round-trip resolves every junction/symlink on it.
    std::string resolved;
    if (ResolveFinalPath(path, &resolved)) {
        return resolved;
    }
    // The target does not exist yet (typical for editor/open + applyEdits +
    // fs/write_text_file creating a brand-new file or a brand-new in-workspace
    // sub-directory). Walk parent_path() upwards to the LONGEST existing
    // ancestor, resolve that physical prefix through the same handle API and
    // append the missing tail lexically. A junction planted inside the existing
    // prefix is therefore followed to its real location BEFORE the tail is
    // appended, which is exactly what lets ResolveWorkspacePath() reject an
    // escape to the outside. Typical cost: 1 GetFullPathNameW + 1-3 CreateFileW.
    //
    // Fail-Closed: when not even the volume root can be opened/resolved this
    // returns an empty string. The old implementation fell back to the lexical
    // Absolute(path), which silently re-opened the symlink escape.
    const std::string absolute = Absolute(path);
    if (absolute.empty()) {
        return {};
    }
    fs::path current = Utf8ToNativePath(absolute);
    std::vector<std::string> missing;  // deepest missing component first
    std::string resolvedAncestor;
    for (;;) {
        const fs::path parent = current.parent_path();
        if (parent.empty() || parent == current) {
            // current is the volume/drive/UNC root itself: resolve it directly.
            if (!ResolveFinalPath(PathToUtf8(current), &resolvedAncestor)) {
                return {};
            }
            break;
        }
        missing.push_back(PathToUtf8(current.filename()));
        current = parent;
        if (ResolveFinalPath(PathToUtf8(current), &resolvedAncestor)) {
            break;
        }
    }
    std::string result = std::move(resolvedAncestor);
    for (auto it = missing.rbegin(); it != missing.rend(); ++it) {
        if (!result.empty() && result.back() != '\\') {
            result.push_back('\\');
        }
        result.append(*it);
    }
    return Normalize(result);
}

fs::path CanonicalExistingPath(const fs::path& path) {
    return Utf8ToNativePath(CanonicalExisting(NativePathToUtf8(path)));
}

std::string FileName(std::string_view path) {
    const std::size_t slash = path.find_last_of("\\/");
    if (slash == std::string_view::npos) {
        return std::string(path);
    }
    return std::string(path.substr(slash + 1));
}

std::string Stem(std::string_view path) {
    const std::string name = FileName(path);
    const std::size_t dot = name.find_last_of('.');
    if (dot == std::string::npos || dot == 0) {
        return name;
    }
    return name.substr(0, dot);
}

std::string ExtensionLower(std::string_view path) {
    const std::string name = FileName(path);
    const std::size_t dot = name.find_last_of('.');
    if (dot == std::string::npos || dot == 0) {
        return {};
    }
    std::string extension = name.substr(dot);
    for (char& value : extension) {
        value = LowerAscii(value);
    }
    return extension;
}

std::string Parent(std::string_view path) {
    const std::string normalized = Normalize(path);
    if (normalized.empty()) {
        return {};
    }
    const std::size_t slash = normalized.find_last_of('\\');
    if (slash == std::string::npos) {
        return {};
    }
    if (slash == 0) {
        return "\\";
    }
    if (slash == 2 && normalized[1] == ':') {
        return normalized.substr(0, 3);  // "C:\"
    }
    return normalized.substr(0, slash);
}

std::string Join(std::string_view a, std::string_view b) {
    if (b.empty()) {
        return Normalize(a);
    }
    if (IsAbsolute(b)) {
        return Normalize(b);
    }
    const std::string left = Normalize(a);
    const std::string right = Normalize(b);
    if (left.empty()) {
        return right;
    }
    if (right.empty() || right == ".") {
        return left;
    }
    if (left.back() == '\\') {
        return left + right;
    }
    return left + "\\" + right;
}

bool EqualI(std::string_view a, std::string_view b) noexcept {
    const std::string left = Normalize(a);
    const std::string right = Normalize(b);
    return EqualAsciiIgnoreCase(left, right);
}

bool IsSamePath(std::string_view a, std::string_view b) {
    return EqualI(a, b);
}

bool IsUnder(std::string_view child, std::string_view parent) {
    std::string parentNormalized = Normalize(parent);
    const std::string childNormalized = Normalize(child);
    if (parentNormalized.empty() || childNormalized.empty()) {
        return false;
    }
    if (EqualAsciiIgnoreCase(childNormalized, parentNormalized)) {
        return true;
    }
    if (parentNormalized.back() != '\\') {
        parentNormalized.push_back('\\');
    }
    if (childNormalized.size() <= parentNormalized.size()) {
        return false;
    }
    return EqualAsciiIgnoreCase(std::string_view(childNormalized).substr(0, parentNormalized.size()),
                                parentNormalized);
}

std::string ToLongPath(std::string_view path) {
    const std::string normalized = Normalize(path);
    if (normalized.empty() || normalized.rfind("\\\\?\\", 0) == 0) {
        return normalized;
    }
    if (!IsAbsolute(normalized)) {
        return normalized;
    }
    if (normalized.size() < 248) {
        return normalized;
    }
    if (normalized.rfind("\\\\", 0) == 0) {
        return "\\\\?\\UNC\\" + normalized.substr(2);
    }
    return "\\\\?\\" + normalized;
}

std::string FromLongPath(std::string_view path) {
    std::string result(path);
    if (result.rfind("\\\\?\\UNC\\", 0) == 0) {
        return "\\\\" + result.substr(8);
    }
    if (result.rfind("\\\\?\\", 0) == 0) {
        return result.substr(4);
    }
    return result;
}

std::string PathToUri(const fs::path& path) {
    std::string normalized = NativePathToUtf8(path);
    for (char& value : normalized) {
        if (value == '\\') {
            value = '/';
        }
    }
    if (normalized.rfind("//", 0) == 0) {
        normalized = "file:" + normalized;
    } else {
        if (normalized.size() >= 2 && normalized[1] == ':') {
            normalized = "file:///" + normalized;
        } else if (!normalized.empty() && normalized[0] == '/') {
            normalized = "file://" + normalized;
        } else {
            normalized = "file:///" + normalized;
        }
    }
    std::string uri;
    uri.reserve(normalized.size() + 8);
    constexpr char kHex[] = "0123456789ABCDEF";
    for (const char raw : normalized) {
        const auto byte = static_cast<unsigned char>(raw);
        const bool unreserved = (byte >= 'A' && byte <= 'Z') || (byte >= 'a' && byte <= 'z') ||
                                (byte >= '0' && byte <= '9') || byte == '-' || byte == '.' ||
                                byte == '_' || byte == '~' || byte == '/' || byte == ':';
        if (unreserved) {
            uri.push_back(raw);
        } else {
            uri.push_back('%');
            uri.push_back(kHex[(byte >> 4) & 0x0Fu]);
            uri.push_back(kHex[byte & 0x0Fu]);
        }
    }
    return uri;
}

std::string UriToPath(std::string_view uri) {
    std::string_view rest = uri;
    if (rest.rfind("file:", 0) == 0) {
        rest.remove_prefix(5);
    }
    std::string decoded;
    decoded.reserve(rest.size());
    for (std::size_t index = 0; index < rest.size(); ++index) {
        if (rest[index] == '%' && index + 2 < rest.size()) {
            const auto hexValue = [](char value) -> int {
                if (value >= '0' && value <= '9') {
                    return value - '0';
                }
                if (value >= 'a' && value <= 'f') {
                    return value - 'a' + 10;
                }
                if (value >= 'A' && value <= 'F') {
                    return value - 'A' + 10;
                }
                return -1;
            };
            const int high = hexValue(rest[index + 1]);
            const int low = hexValue(rest[index + 2]);
            if (high >= 0 && low >= 0) {
                decoded.push_back(static_cast<char>((high << 4) | low));
                index += 2;
                continue;
            }
        }
        decoded.push_back(rest[index]);
    }
    const bool unc = decoded.size() > 2 && decoded.rfind("//", 0) == 0 && decoded[2] != '/';
    std::string pathPart;
    if (unc) {
        pathPart = decoded.substr(2);
    } else {
        std::size_t skip = 0;
        while (skip < decoded.size() && decoded[skip] == '/') {
            ++skip;
        }
        pathPart = decoded.substr(skip);
    }
    std::string result = unc ? "\\\\" + pathPart : pathPart;
    for (char& value : result) {
        if (value == '/') {
            value = '\\';
        }
    }
    return result;
}

bool IsReservedDeviceName(std::string_view component) {
    if (component.empty()) {
        return false;
    }
    std::string name(component);
    const std::size_t dot = name.find('.');
    if (dot != std::string::npos) {
        name.resize(dot);
    }
    while (!name.empty() && (name.back() == ' ' || name.back() == '.')) {
        name.pop_back();
    }
    for (char& value : name) {
        value = LowerAscii(value);
    }
    if (name == "con" || name == "prn" || name == "aux" || name == "nul" || name == "conin$" ||
        name == "conout$") {
        return true;
    }
    if (name.size() == 4) {
        const bool com = name.rfind("com", 0) == 0;
        const bool lpt = name.rfind("lpt", 0) == 0;
        if ((com || lpt) && name[3] >= '1' && name[3] <= '9') {
            return true;
        }
    }
    return false;
}

bool HasInvalidCharacters(std::string_view path, bool allowWildcards) {
    for (std::size_t index = 0; index < path.size(); ++index) {
        const char value = path[index];
        if (value == '\0') {
            return true;
        }
        const auto byte = static_cast<unsigned char>(value);
        if (byte < 0x20) {
            return true;
        }
        switch (value) {
            case '<':
            case '>':
            case '"':
            case '|':
                return true;
            case '?':
            case '*':
                if (!allowWildcards) {
                    return true;
                }
                break;
            case ':': {
                const bool driveColon = index == 1 && IsAsciiAlpha(path[0]);
                const bool deviceColon =
                    index == 5 && path.size() > 5 && path.rfind("\\\\?\\", 0) == 0 &&
                    IsAsciiAlpha(path[4]);
                if (!driveColon && !deviceColon) {
                    return true;
                }
                break;
            }
            default:
                break;
        }
    }
    return false;
}

}  // namespace npide::path
