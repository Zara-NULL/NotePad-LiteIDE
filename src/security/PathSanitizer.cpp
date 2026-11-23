// SPDX-License-Identifier: MIT
// Path / file identity validation and traversal guards
// (SB-D04 invalid names, SB-I03 blacklists and NTFS junction cycles).
//
// This file is deliberately self-contained: the security layer sits below the
// platform layer, so known-folder resolution and file identity probing use
// plain Win32 here instead of platform/*.hpp helpers.

#include "security/PathSanitizer.hpp"

#include <windows.h>
#include <knownfolders.h>
#include <shlobj.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <mutex>
#include <string>
#include <vector>

#include "core/Encoding.hpp"
#include "core/PathUtil.hpp"
#include "core/StringUtil.hpp"

namespace npide {
namespace {

// ---------------------------------------------------------------------------
// Small RAII helpers (SB-D05: every OS handle is owned by an RAII wrapper).
// ---------------------------------------------------------------------------

class UniqueHandle {
public:
    UniqueHandle() = default;
    explicit UniqueHandle(HANDLE handle) noexcept : handle_(handle) {}
    ~UniqueHandle() {
        if (handle_ != nullptr && handle_ != INVALID_HANDLE_VALUE) {
            ::CloseHandle(handle_);
        }
    }
    UniqueHandle(const UniqueHandle&) = delete;
    UniqueHandle& operator=(const UniqueHandle&) = delete;
    UniqueHandle(UniqueHandle&& other) noexcept : handle_(other.handle_) { other.handle_ = nullptr; }
    UniqueHandle& operator=(UniqueHandle&& other) noexcept {
        if (this != &other) {
            if (handle_ != nullptr && handle_ != INVALID_HANDLE_VALUE) ::CloseHandle(handle_);
            handle_ = other.handle_;
            other.handle_ = nullptr;
        }
        return *this;
    }
    HANDLE get() const noexcept { return handle_; }
    bool valid() const noexcept { return handle_ != nullptr && handle_ != INVALID_HANDLE_VALUE; }

private:
    HANDLE handle_ = nullptr;
};

class CoTaskMemString {
public:
    CoTaskMemString() = default;
    ~CoTaskMemString() {
        if (value_ != nullptr) ::CoTaskMemFree(value_);
    }
    CoTaskMemString(const CoTaskMemString&) = delete;
    CoTaskMemString& operator=(const CoTaskMemString&) = delete;
    PWSTR* address() noexcept { return &value_; }
    const wchar_t* get() const noexcept { return value_; }

private:
    PWSTR value_ = nullptr;
};

std::string WideToUtf8Local(const wchar_t* text) {
    if (text == nullptr) return {};
    return WideToUtf8(std::wstring_view(text));
}

// Resolves a FOLDERID_* known folder to a UTF-8 absolute path ("" on failure).
std::string KnownFolder(REFKNOWNFOLDERID id) {
    CoTaskMemString buffer;
    const HRESULT hr = ::SHGetKnownFolderPath(id, KF_FLAG_DEFAULT, nullptr, buffer.address());
    if (FAILED(hr) || buffer.get() == nullptr) return {};
    return WideToUtf8Local(buffer.get());
}

// Normalized absolute path for comparisons: long-path prefix removed and
// lower-cased (Windows path comparison is case-insensitive).
std::string CompareKey(const std::filesystem::path& path) {
    std::string text = path::FromLongPath(path::PathToUtf8(path));
    text = path::Absolute(text);
    text = path::FromLongPath(text);
    return str::ToLowerAscii(text);
}

// ---------------------------------------------------------------------------
// Validation helpers
// ---------------------------------------------------------------------------

bool IsControlCharacter(unsigned char code) noexcept {
    // SB-D04: reject 0x00-0x1F (NUL truncation attacks, CR/LF log injection)
    // and DEL (0x7F), which is never legal in a Windows file name either.
    return code < 0x20 || code == 0x7F;
}

bool IsIllegalWin32Char(char c) noexcept {
    switch (c) {
        case '<':
        case '>':
        case '"':
        case '|':
        case '?':
        case '*':
            return true;
        default:
            return false;
    }
}

bool HasDriveLetterAtFront(std::string_view text) noexcept {
    return text.size() >= 2 && std::isalpha(static_cast<unsigned char>(text[0])) != 0 && text[1] == ':';
}

std::string_view StripLongPathPrefix(std::string_view text) noexcept {
    // \\?\C:\dir  ->  C:\dir
    // \\?\UNC\srv\share -> \\srv\share
    static constexpr std::string_view kPrefix = "\\\\?\\";
    static constexpr std::string_view kUnc = "UNC\\";
    if (text.size() > kPrefix.size() && text.substr(0, kPrefix.size()) == kPrefix) {
        std::string_view rest = text.substr(kPrefix.size());
        if (rest.size() >= kUnc.size() && str::StartsWithI(rest, kUnc)) {
            // The caller re-adds the UNC prefix; mark it by returning a
            // leading "\\\\" marker handled below.
            return rest;
        }
        return rest;
    }
    return text;
}

bool IsUncPath(std::string_view text) noexcept {
    if (text.size() >= 2) {
        const char a = text[0];
        const char b = text[1];
        const bool slashes = (a == '\\' || a == '/') && (b == '\\' || b == '/');
        if (slashes) {
            // \\?\ is a long-path prefix, not a UNC share.
            if (text.size() >= 4 && text[2] == '?' && (text[3] == '\\' || text[3] == '/')) {
                return false;
            }
            return true;
        }
    }
    return false;
}

bool IsReservedDeviceComponent(std::string_view component) {
    // Win32 ignores trailing dots/spaces when matching device names.
    while (!component.empty() && (component.back() == '.' || component.back() == ' ')) {
        component.remove_suffix(1);
    }
    if (component.empty()) return false;
    const std::size_t dot = component.find('.');
    const std::string_view base = component.substr(0, dot);
    if (base.empty()) return false;
    const std::string upper = str::ToUpperAscii(base);
    if (upper == "CON" || upper == "PRN" || upper == "AUX" || upper == "NUL") return true;
    if (upper.size() == 4) {
        const bool com = upper[0] == 'C' && upper[1] == 'O' && upper[2] == 'M';
        const bool lpt = upper[0] == 'L' && upper[1] == 'P' && upper[2] == 'T';
        if ((com || lpt) && upper[3] >= '1' && upper[3] <= '9') return true;
    }
    return false;
}

// Splits on both separators so that both `\` and `/` inputs are checked.
std::vector<std::string_view> SplitComponents(std::string_view text) {
    std::vector<std::string_view> parts;
    std::size_t start = 0;
    for (std::size_t i = 0; i <= text.size(); ++i) {
        const bool atEnd = i == text.size();
        if (atEnd || text[i] == '\\' || text[i] == '/') {
            if (i > start) parts.push_back(text.substr(start, i - start));
            start = i + 1;
        }
    }
    return parts;
}

std::string TrimTrailingSeparators(std::string text) {
    while (text.size() > 3 && (text.back() == '\\' || text.back() == '/')) {
        text.pop_back();
    }
    return text;
}

// Sensitive user areas from SB-I02 (probe/reject boundaries).
const std::vector<std::string>& SensitiveRoots() {
    static const std::vector<std::string> roots = [] {
        std::vector<std::string> out;
        const auto add = [&out](std::string value) {
            if (value.empty()) return;
            value = str::ToLowerAscii(TrimTrailingSeparators(path::FromLongPath(path::Absolute(value))));
            if (value.empty()) return;
            if (std::find(out.begin(), out.end(), value) == out.end()) {
                out.push_back(value);
            }
        };
        add(KnownFolder(FOLDERID_Profile));
        add(KnownFolder(FOLDERID_Desktop));
        add(KnownFolder(FOLDERID_Downloads));
        add(KnownFolder(FOLDERID_Documents));
        add(KnownFolder(FOLDERID_RoamingAppData));
        add(KnownFolder(FOLDERID_LocalAppData));
        wchar_t tempBuffer[MAX_PATH * 2] = {};
        const DWORD tempLen = ::GetTempPathW(static_cast<DWORD>(std::size(tempBuffer)), tempBuffer);
        if (tempLen > 0 && tempLen < std::size(tempBuffer)) {
            add(WideToUtf8Local(tempBuffer));
        }
        add(KnownFolder(FOLDERID_Windows));
        add(KnownFolder(FOLDERID_ProgramFiles));
        add(KnownFolder(FOLDERID_ProgramFilesX86));
        return out;
    }();
    return roots;
}

bool UnderOrEqualAnyRoot(const std::string& absolute, const std::vector<std::string>& roots) {
    for (const std::string& root : roots) {
        if (path::EqualI(absolute, root) || path::IsUnder(absolute, root)) return true;
    }
    return false;
}

std::uint64_t MixFileIdentity(std::uint32_t volumeSerial, std::uint64_t fileIndex) noexcept {
    // 64-bit fold of the (volume, index) pair used by the CycleGuard set.
    std::uint64_t key = fileIndex * 0x9E3779B97F4A7C15ull;
    key ^= (static_cast<std::uint64_t>(volumeSerial) + 0x165667B19E3779F9ull);
    key ^= key >> 29;
    return key;
}

}  // namespace

// ===========================================================================
// PathSanitizer
// ===========================================================================

PathValidation PathSanitizer::validateOpenPath(std::string_view userPath) {
    PathValidation result;

    // ---- 1. empty / whitespace -------------------------------------------
    const std::string_view trimmed = str::Trim(userPath);
    if (trimmed.empty()) {
        result.reason = "empty path";
        return result;
    }

    // ---- 2. long-path prefix normalization (+ UNC long paths) ------------
    std::string work;
    std::string_view candidate = userPath;
    const bool hadLongPrefix =
        candidate.size() >= 4 && candidate.substr(0, 4) == R"(\\?\)";
    if (hadLongPrefix) {
        candidate = StripLongPathPrefix(candidate);
        if (candidate.size() >= 4 && str::StartsWithI(candidate, "UNC\\")) {
            work = R"(\\)";
            work.append(candidate.substr(4));
        } else {
            work.assign(candidate);
        }
    } else {
        work.assign(candidate);
    }

    // ---- 3. control characters / NUL truncation --------------------------
    for (char raw : work) {
        const auto code = static_cast<unsigned char>(raw);
        if (code == 0) {
            result.reason = "path contains a NUL byte";
            return result;
        }
        if (IsControlCharacter(code)) {
            result.reason = "path contains a control character";
            return result;
        }
    }

    // ---- 4. Win32 illegal characters -------------------------------------
    for (std::size_t i = 0; i < work.size(); ++i) {
        const char c = work[i];
        if (IsIllegalWin32Char(c)) {
            result.reason = std::string("path contains the illegal character '") + c + "'";
            return result;
        }
        if (c == ':') {
            const bool driveColon = i == 1 && HasDriveLetterAtFront(work);
            if (!driveColon) {
                result.reason = "path contains an alternate-data-stream / illegal ':' character";
                return result;
            }
        }
    }

    // ---- 5. reserved device names (per component) ------------------------
    for (std::string_view component : SplitComponents(work)) {
        if (IsReservedDeviceComponent(component)) {
            result.reason = "path contains the reserved Windows device name '" +
                            std::string(component) + "'";
            return result;
        }
    }

    // ---- 6. relative -> absolute normalized form -------------------------
    std::string absolute = path::Absolute(work);
    if (absolute.empty()) {
        result.reason = "path cannot be resolved to an absolute path";
        return result;
    }
    absolute = TrimTrailingSeparators(absolute);
    if (absolute.empty()) {
        result.reason = "path is empty after normalization";
        return result;
    }

    // ---- 7. long path form when the absolute path exceeds MAX_PATH -------
    if (absolute.size() >= MAX_PATH - 12u) {
        absolute = path::ToLongPath(absolute);
    }

    result.valid = true;
    result.normalized = std::move(absolute);
    return result;
}

bool PathSanitizer::isBlacklistedDirectory(std::string_view name) {
    static constexpr std::array<std::string_view, 13> kBlacklist = {
        ".git",   "node_modules", "target", "build", "dist", ".vs",
        "__pycache__", ".ssh",   ".gnupg", ".svn",   ".cache", "out",
        ".idea",
    };
    // Accept a bare component (normal case) and tolerate trailing separators.
    std::string_view trimmed = str::Trim(name);
    while (!trimmed.empty() && (trimmed.front() == '\\' || trimmed.front() == '/')) {
        trimmed.remove_prefix(1);
    }
    while (!trimmed.empty() && (trimmed.back() == '\\' || trimmed.back() == '/')) {
        trimmed.remove_suffix(1);
    }
    const std::string lowered = str::ToLowerAscii(trimmed);
    if (lowered.empty()) return false;
    for (std::string_view entry : kBlacklist) {
        if (lowered == entry) return true;
    }
    return false;
}

bool PathSanitizer::isSensitiveDirectory(const std::filesystem::path& dir) {
    if (dir.empty()) return false;
    const std::string key = CompareKey(dir);
    if (key.empty()) return false;

    static constexpr std::array<std::string_view, 10> kSensitiveNames = {
        ".ssh", ".gnupg", ".aws", ".azure", ".kube", ".docker", ".password-store", ".netrc",
        "credentials", ".terraform",
    };
    const std::string name = str::ToLowerAscii(path::FileName(key));
    if (!name.empty()) {
        for (std::string_view sensitive : kSensitiveNames) {
            if (name == sensitive) return true;
        }
    }
    return IsSensitiveUserArea(dir);
}

std::string PathSanitizer::normalizeForTrust(const std::filesystem::path& path) {
    if (path.empty()) return {};
    // Canonical existing form (resolves junctions/symlinks, GetFinalPathNameByHandleW
    // semantics), falling back to the absolute form for not-yet-existing paths.
    std::string canonical = path::FromLongPath(path::CanonicalExisting(path::PathToUtf8(path)));
    if (canonical.empty()) return {};
    canonical = TrimTrailingSeparators(canonical);
    canonical = str::ToLowerAscii(canonical);
    return canonical;
}

std::optional<PathSanitizer::FileIdentity> PathSanitizer::fileIdentity(
    const std::filesystem::path& path) {
    if (path.empty()) return std::nullopt;

    UniqueHandle handle(::CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES | FILE_READ_DATA,
                                      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                      nullptr, OPEN_EXISTING,
                                      FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT,
                                      nullptr));
    if (!handle.valid()) {
        // Reparse-point-open can fail on plain files in some file systems;
        // retry without OPEN_REPARSE_POINT before giving up.
        handle = UniqueHandle(::CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES | FILE_READ_DATA,
                                            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                            nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS,
                                            nullptr));
    }
    if (!handle.valid()) return std::nullopt;

    BY_HANDLE_FILE_INFORMATION info{};
    if (::GetFileInformationByHandle(handle.get(), &info) == 0) return std::nullopt;

    FileIdentity identity;
    identity.volumeSerial = info.dwVolumeSerialNumber;
    identity.fileIndex = (static_cast<std::uint64_t>(info.nFileIndexHigh) << 32) |
                         static_cast<std::uint64_t>(info.nFileIndexLow);
    return identity;
}

bool PathSanitizer::CycleGuard::visit(const std::filesystem::path& path) {
    const std::optional<FileIdentity> identity = PathSanitizer::fileIdentity(path);
    if (!identity.has_value()) {
        // Without a stable identity (missing path, network share without file
        // IDs) we cannot prove a cycle; never block traversal on that.
        return true;
    }
    const std::uint64_t key = MixFileIdentity(identity->volumeSerial, identity->fileIndex);
    if (seen_.find(key) != seen_.end()) return false;
    seen_.insert(key);
    return true;
}

void PathSanitizer::CycleGuard::reset() { seen_.clear(); }

bool IsSensitiveUserArea(const std::filesystem::path& path) {
    if (path.empty()) return false;
    const std::string key = CompareKey(path);
    if (key.empty()) return false;
    return UnderOrEqualAnyRoot(key, SensitiveRoots());
}

}  // namespace npide
