// SPDX-License-Identifier: MIT
// Implementation of the internal probing helpers (see ProbeUtil.hpp).
#include "core/ConfigStore.hpp"
#include "core/PathUtil.hpp"
#include "toolchain/ProbeUtil.hpp"

#include <windows.h>

#include <algorithm>
#include <cctype>
#include <cwctype>
#include <fstream>
#include <limits>

#include "platform/AtomicFileWriter.hpp"
#include "platform/ProcessRunner.hpp"
#include "security/Limits.hpp"
#include "toolchain/BuildEnvBuilder.hpp"
#include "toolchain/OutputParser.hpp"

// GetFileVersionInfoW / VerQueryValueW live in version.lib, which is not part
// of the fixed CMake link line for this module; the default-library directive
// keeps the dependency in the object file that needs it.
#pragma comment(lib, "version.lib")

namespace npide::probe {

namespace {

constexpr std::uint64_t kFnvOffsetBasis = 0xcbf29ce484222325ull;

bool isAsciiDigit(char c) noexcept {
    return c >= '0' && c <= '9';
}

}  // namespace

// ---------------------------------------------------------------------------
// Fingerprints
// ---------------------------------------------------------------------------
std::string makeFingerprint(std::uint64_t size, std::uint64_t lastWrite,
                            std::string_view version) {
    std::string text = "v1;sz=";
    text += std::to_string(size);
    text += ";mt=";
    text += hex64(lastWrite);
    text += ";ver=";
    text.append(version.data(), version.size());
    return text;
}

FingerprintParts parseFingerprint(std::string_view fingerprint) {
    FingerprintParts parts;
    if (fingerprint.size() < 8 || fingerprint.substr(0, 3) != "v1;") {
        return parts;
    }
    const std::size_t sizePos = fingerprint.find(";sz=");
    const std::size_t mtPos = fingerprint.find(";mt=");
    if (sizePos == std::string_view::npos || mtPos == std::string_view::npos ||
        mtPos < sizePos) {
        return parts;
    }
    const std::size_t sizeBegin = sizePos + 4;
    const std::size_t sizeEnd = fingerprint.find(';', sizeBegin);
    if (sizeEnd == std::string_view::npos || sizeEnd == sizeBegin) {
        return parts;
    }
    std::uint64_t size = 0;
    for (std::size_t i = sizeBegin; i < sizeEnd; ++i) {
        const char c = fingerprint[i];
        if (!isAsciiDigit(c)) {
            return parts;
        }
        size = size * 10 + static_cast<std::uint64_t>(c - '0');
    }
    const std::size_t mtBegin = mtPos + 4;
    const std::size_t mtEnd = fingerprint.find(';', mtBegin);
    if (mtEnd == std::string_view::npos || mtEnd == mtBegin) {
        return parts;
    }
    std::uint64_t lastWrite = 0;
    for (std::size_t i = mtBegin; i < mtEnd; ++i) {
        const char c = fingerprint[i];
        std::uint64_t nibble = 0;
        if (c >= '0' && c <= '9') {
            nibble = static_cast<std::uint64_t>(c - '0');
        } else if (c >= 'a' && c <= 'f') {
            nibble = static_cast<std::uint64_t>(c - 'a') + 10;
        } else if (c >= 'A' && c <= 'F') {
            nibble = static_cast<std::uint64_t>(c - 'A') + 10;
        } else {
            return parts;
        }
        lastWrite = (lastWrite << 4) | nibble;
    }
    parts.version.assign(fingerprint.substr(mtEnd + 1));
    const std::string_view prefix = "ver=";
    if (parts.version.size() >= prefix.size() &&
        parts.version.compare(0, prefix.size(), prefix) == 0) {
        parts.version.erase(0, prefix.size());
    } else {
        parts.version.clear();
    }
    parts.size = size;
    parts.lastWrite = lastWrite;
    parts.ok = true;
    return parts;
}

FingerprintParts fileFingerprintParts(const fs::path& file) {
    FingerprintParts parts;
    WIN32_FILE_ATTRIBUTE_DATA data{};
    if (file.empty() ||
        GetFileAttributesExW(file.c_str(), GetFileExInfoStandard, &data) == 0) {
        return parts;
    }
    if ((data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
        return parts;
    }
    ULARGE_INTEGER size{};
    size.LowPart = data.nFileSizeLow;
    size.HighPart = data.nFileSizeHigh;
    ULARGE_INTEGER writeTime{};
    writeTime.LowPart = data.ftLastWriteTime.dwLowDateTime;
    writeTime.HighPart = data.ftLastWriteTime.dwHighDateTime;
    parts.size = size.QuadPart;
    parts.lastWrite = writeTime.QuadPart;
    const FileVersion version = readFileVersion(file);
    parts.version = version.ok ? version.text : std::string();
    parts.ok = true;
    return parts;
}

std::string computeFingerprint(const fs::path& file) {
    const FingerprintParts parts = fileFingerprintParts(file);
    if (!parts.ok) {
        return std::string();
    }
    return makeFingerprint(parts.size, parts.lastWrite, parts.version);
}

// ---------------------------------------------------------------------------
// File version resource
// ---------------------------------------------------------------------------
FileVersion readFileVersion(const fs::path& executable) {
    FileVersion version;
    if (executable.empty() || !fileExists(executable)) {
        return version;
    }
    DWORD handle = 0;
    const DWORD infoSize = GetFileVersionInfoSizeW(executable.c_str(), &handle);
    if (infoSize == 0) {
        return version;
    }
    std::vector<unsigned char> buffer(static_cast<std::size_t>(infoSize));
    if (GetFileVersionInfoW(executable.c_str(), 0, infoSize, buffer.data()) == 0) {
        return version;
    }
    VS_FIXEDFILEINFO* info = nullptr;
    UINT length = 0;
    if (VerQueryValueW(buffer.data(), L"\\", reinterpret_cast<LPVOID*>(&info), &length) == 0 ||
        info == nullptr || length < sizeof(VS_FIXEDFILEINFO)) {
        return version;
    }
    if (info->dwSignature != 0xFEEF04BDu) {
        return version;
    }
    version.major = static_cast<std::uint16_t>(HIWORD(info->dwFileVersionMS));
    version.minor = static_cast<std::uint16_t>(LOWORD(info->dwFileVersionMS));
    version.patch = static_cast<std::uint16_t>(HIWORD(info->dwFileVersionLS));
    version.build = static_cast<std::uint16_t>(LOWORD(info->dwFileVersionLS));
    version.text = std::to_string(version.major) + "." + std::to_string(version.minor) + "." +
                   std::to_string(version.patch);
    if (version.build != 0) {
        version.text += "." + std::to_string(version.build);
    }
    version.ok = true;
    return version;
}

// ---------------------------------------------------------------------------
// Read-only filesystem helpers
// ---------------------------------------------------------------------------
namespace {

std::string lowerExtension(const fs::path& path) {
    std::wstring extension = path.extension().wstring();
    for (wchar_t& c : extension) {
        c = static_cast<wchar_t>(std::towlower(static_cast<wint_t>(c)));
    }
    return narrow(extension);
}

}  // namespace

bool fileExists(const fs::path& path) {
    if (path.empty()) {
        return false;
    }
    const DWORD attributes = GetFileAttributesW(path.c_str());
    return attributes != INVALID_FILE_ATTRIBUTES &&
           (attributes & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

bool directoryExists(const fs::path& path) {
    if (path.empty()) {
        return false;
    }
    const DWORD attributes = GetFileAttributesW(path.c_str());
    return attributes != INVALID_FILE_ATTRIBUTES &&
           (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
}

bool isRegularExecutable(const fs::path& path) {
    return fileExists(path) && lowerExtension(path) == ".exe";
}

std::vector<fs::path> listSubdirectories(const fs::path& parent) {
    std::vector<fs::path> entries;
    if (!directoryExists(parent)) {
        return entries;
    }
    std::error_code error;
    fs::directory_iterator iterator(parent, fs::directory_options::skip_permission_denied,
                                    error);
    if (error) {
        return entries;
    }
    const fs::directory_iterator end;
    while (iterator != end) {
        std::error_code entryError;
        const fs::directory_entry& entry = *iterator;
        if (entry.is_directory(entryError) && !entryError) {
            entries.push_back(entry.path());
        }
        iterator.increment(error);
        if (error) {
            break;
        }
    }
    std::sort(entries.begin(), entries.end(), [](const fs::path& a, const fs::path& b) {
        return compareVersions(npide::path::PathToUtf8(a.filename()),
                               npide::path::PathToUtf8(b.filename())) < 0;
    });
    return entries;
}

std::optional<fs::path> childFile(const fs::path& parent, std::string_view name) {
    if (parent.empty() || name.empty()) {
        return std::nullopt;
    }
    fs::path candidate = parent / std::filesystem::path(widen(name));
    if (isRegularExecutable(candidate)) {
        return candidate;
    }
    return std::nullopt;
}

fs::path highestVersionSubdirectory(const fs::path& parent) {
    std::vector<fs::path> entries = listSubdirectories(parent);
    if (entries.empty()) {
        return fs::path();
    }
    std::size_t best = 0;
    for (std::size_t i = 1; i < entries.size(); ++i) {
        if (compareVersions(npide::path::PathToUtf8(entries[best].filename()),
                            npide::path::PathToUtf8(entries[i].filename())) < 0) {
            best = i;
        }
    }
    return entries[best];
}

PeArch detectPeArch(const fs::path& binary) {
    if (!fileExists(binary)) {
        return PeArch::Unknown;
    }
    std::ifstream stream(binary, std::ios::binary);
    if (!stream) {
        return PeArch::Unknown;
    }
    unsigned char dosHeader[64]{};
    stream.read(reinterpret_cast<char*>(dosHeader), sizeof(dosHeader));
    if (stream.gcount() != static_cast<std::streamsize>(sizeof(dosHeader)) ||
        dosHeader[0] != 'M' || dosHeader[1] != 'Z') {
        return PeArch::Unknown;
    }
    const std::uint32_t peOffset = static_cast<std::uint32_t>(dosHeader[0x3C]) |
                                   (static_cast<std::uint32_t>(dosHeader[0x3D]) << 8) |
                                   (static_cast<std::uint32_t>(dosHeader[0x3E]) << 16) |
                                   (static_cast<std::uint32_t>(dosHeader[0x3F]) << 24);
    if (peOffset > (64u << 20)) {
        return PeArch::Unknown;
    }
    stream.seekg(static_cast<std::streamoff>(peOffset), std::ios::beg);
    unsigned char coff[6]{};
    stream.read(reinterpret_cast<char*>(coff), sizeof(coff));
    if (stream.gcount() != static_cast<std::streamsize>(sizeof(coff)) || coff[0] != 'P' ||
        coff[1] != 'E' || coff[2] != 0 || coff[3] != 0) {
        return PeArch::Unknown;
    }
    const std::uint16_t machine = static_cast<std::uint16_t>(coff[4]) |
                                  (static_cast<std::uint16_t>(coff[5]) << 8);
    switch (machine) {
        case 0x014Cu:
            return PeArch::X86;
        case 0x8664u:
            return PeArch::X64;
        case 0xAA64u:
            return PeArch::Arm64;
        default:
            return PeArch::Unknown;
    }
}

// ---------------------------------------------------------------------------
// Version / text helpers
// ---------------------------------------------------------------------------
std::vector<long long> parseVersionComponents(std::string_view text) {
    std::vector<long long> components;
    std::size_t index = 0;
    while (index < text.size()) {
        if (!isAsciiDigit(text[index])) {
            ++index;
            continue;
        }
        if (index > 0 && (std::isalnum(static_cast<unsigned char>(text[index - 1])) != 0)) {
            ++index;
            continue;
        }
        long long value = 0;
        std::size_t digits = 0;
        std::size_t cursor = index;
        while (cursor < text.size() && isAsciiDigit(text[cursor])) {
            if (value < 1000000000ll) {
                value = value * 10 + static_cast<long long>(text[cursor] - '0');
            }
            ++cursor;
            ++digits;
        }
        if (digits == 0) {
            ++index;
            continue;
        }
        components.push_back(value);
        while (cursor < text.size()) {
            if (text[cursor] != '.') {
                break;
            }
            const std::size_t dot = cursor;
            ++cursor;
            std::size_t partDigits = 0;
            long long partValue = 0;
            while (cursor < text.size() && isAsciiDigit(text[cursor])) {
                if (partValue < 1000000000ll) {
                    partValue = partValue * 10 + static_cast<long long>(text[cursor] - '0');
                }
                ++cursor;
                ++partDigits;
            }
            if (partDigits == 0) {
                cursor = dot;
                break;
            }
            components.push_back(partValue);
        }
        return components;
    }
    return components;
}

std::string extractVersion(std::string_view text) {
    std::size_t index = 0;
    while (index < text.size()) {
        if (!isAsciiDigit(text[index])) {
            ++index;
            continue;
        }
        if (index > 0 && std::isalnum(static_cast<unsigned char>(text[index - 1])) != 0) {
            ++index;
            continue;
        }
        const std::size_t begin = index;
        std::size_t cursor = index;
        std::size_t dots = 0;
        while (cursor < text.size() && (isAsciiDigit(text[cursor]) || text[cursor] == '.')) {
            if (text[cursor] == '.') {
                if (cursor + 1 >= text.size() || !isAsciiDigit(text[cursor + 1])) {
                    break;
                }
                ++dots;
            }
            ++cursor;
        }
        while (cursor > begin && text[cursor - 1] == '.') {
            --cursor;
        }
        if (dots >= 1 && cursor > begin) {
            return std::string(text.substr(begin, cursor - begin));
        }
        index = begin + 1;
    }
    return std::string();
}

std::string lastVersionInText(std::string_view text) {
    std::string last;
    std::size_t index = 0;
    while (index < text.size()) {
        if (!isAsciiDigit(text[index])) {
            ++index;
            continue;
        }
        if (index > 0 && std::isalnum(static_cast<unsigned char>(text[index - 1])) != 0) {
            ++index;
            continue;
        }
        const std::size_t begin = index;
        std::size_t cursor = index;
        std::size_t dots = 0;
        while (cursor < text.size() && (isAsciiDigit(text[cursor]) || text[cursor] == '.')) {
            if (text[cursor] == '.') {
                if (cursor + 1 >= text.size() || !isAsciiDigit(text[cursor + 1])) {
                    break;
                }
                ++dots;
            }
            ++cursor;
        }
        while (cursor > begin && text[cursor - 1] == '.') {
            --cursor;
        }
        if (dots >= 1 && cursor > begin) {
            last.assign(text.substr(begin, cursor - begin));
            index = cursor;
            continue;
        }
        index = begin + 1;
    }
    return last;
}

int compareVersions(std::string_view a, std::string_view b) {
    const std::vector<long long> left = parseVersionComponents(a);
    const std::vector<long long> right = parseVersionComponents(b);
    const std::size_t count = std::max(left.size(), right.size());
    for (std::size_t i = 0; i < count; ++i) {
        const long long l = i < left.size() ? left[i] : 0;
        const long long r = i < right.size() ? right[i] : 0;
        if (l != r) {
            return l < r ? -1 : 1;
        }
    }
    if (left.size() == right.size()) {
        return 0;
    }
    return left.size() < right.size() ? -1 : 1;
}

std::string firstLine(std::string_view text) {
    const std::size_t end = text.find('\n');
    std::string_view line = end == std::string_view::npos ? text : text.substr(0, end);
    if (!line.empty() && line.back() == '\r') {
        line.remove_suffix(1);
    }
    return std::string(line);
}

std::string trimCopy(std::string_view text) {
    std::size_t begin = 0;
    std::size_t end = text.size();
    while (begin < end && std::isspace(static_cast<unsigned char>(text[begin])) != 0) {
        ++begin;
    }
    while (end > begin && std::isspace(static_cast<unsigned char>(text[end - 1])) != 0) {
        --end;
    }
    return std::string(text.substr(begin, end - begin));
}

std::string lowerAscii(std::string_view text) {
    std::string result(text);
    for (char& c : result) {
        if (c >= 'A' && c <= 'Z') {
            c = static_cast<char>(c - 'A' + 'a');
        }
    }
    return result;
}

bool equalsAsciiI(std::string_view a, std::string_view b) {
    return lowerAscii(a) == lowerAscii(b);
}

bool containsAsciiI(std::string_view text, std::string_view needle) {
    return lowerAscii(text).find(lowerAscii(needle)) != std::string::npos;
}

// ---------------------------------------------------------------------------
// Hashing / encoding / paths
// ---------------------------------------------------------------------------
std::uint64_t fnv1a64(std::string_view data, std::uint64_t seed) {
    std::uint64_t hash = seed == 0 ? kFnvOffsetBasis : seed;
    for (const char c : data) {
        hash ^= static_cast<std::uint64_t>(static_cast<unsigned char>(c));
        hash *= 1099511628211ull;
    }
    return hash;
}

std::string hex64(std::uint64_t value) {
    static constexpr char kDigits[] = "0123456789abcdef";
    std::string text(16, '0');
    for (int index = 15; index >= 0; --index) {
        text[static_cast<std::size_t>(index)] = kDigits[value & 0xFull];
        value >>= 4;
    }
    std::size_t begin = 0;
    while (begin + 1 < text.size() && text[begin] == '0') {
        ++begin;
    }
    return text.substr(begin);
}

std::wstring widen(std::string_view text) {
    if (text.empty()) {
        return std::wstring();
    }
    const int length = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(),
                                           static_cast<int>(text.size()), nullptr, 0);
    if (length <= 0) {
        // Fall back to ANSI decoding for non-UTF-8 input.
        const int fallback = MultiByteToWideChar(CP_ACP, 0, text.data(),
                                                 static_cast<int>(text.size()), nullptr, 0);
        if (fallback <= 0) {
            return std::wstring();
        }
        std::wstring wide(static_cast<std::size_t>(fallback), L'\0');
        MultiByteToWideChar(CP_ACP, 0, text.data(), static_cast<int>(text.size()),
                            wide.data(), fallback);
        return wide;
    }
    std::wstring wide(static_cast<std::size_t>(length), L'\0');
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(),
                        static_cast<int>(text.size()), wide.data(), length);
    return wide;
}

std::string narrow(std::wstring_view text) {
    if (text.empty()) {
        return std::string();
    }
    const int length = WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()),
                                           nullptr, 0, nullptr, nullptr);
    if (length <= 0) {
        return std::string();
    }
    std::string bytes(static_cast<std::size_t>(length), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), bytes.data(),
                        length, nullptr, nullptr);
    return bytes;
}

std::string absolutePathString(const fs::path& path) {
    if (path.empty()) {
        return std::string();
    }
    const DWORD required = GetFullPathNameW(path.c_str(), 0, nullptr, nullptr);
    if (required == 0) {
        return narrow(path.wstring());
    }
    std::wstring buffer(static_cast<std::size_t>(required), L'\0');
    const DWORD written = GetFullPathNameW(path.c_str(), required, buffer.data(), nullptr);
    if (written == 0 || written >= required) {
        return narrow(path.wstring());
    }
    buffer.resize(static_cast<std::size_t>(written));
    return narrow(buffer);
}

bool pathEqualsI(const fs::path& a, const fs::path& b) {
    if (a.empty() || b.empty()) {
        return a.empty() && b.empty();
    }
    const std::wstring left = widen(absolutePathString(a));
    const std::wstring right = widen(absolutePathString(b));
    return _wcsicmp(left.c_str(), right.c_str()) == 0;
}

// ---------------------------------------------------------------------------
// Bounded read-only probe execution
// ---------------------------------------------------------------------------
namespace {

std::string decodeProbeOutput(const std::string& bytes) {
    if (bytes.empty()) {
        return std::string();
    }
    return OutputParser::decodeLine(bytes);
}

fs::path probeWorkingDirectory(const AppPaths& paths, const fs::path& executable) {
    if (!paths.emptySandboxDir.empty()) {
        std::string error;
        if (directoryExists(paths.emptySandboxDir) ||
            ensureDirectory(paths.emptySandboxDir, &error)) {
            return paths.emptySandboxDir;
        }
    }
    // SB-C04 permits the toolchain's own bin directory as a fallback.
    return executable.parent_path();
}

}  // namespace

ProbeRunResult runReadOnlyProbe(const AppPaths& paths, const fs::path& executable,
                                const std::vector<std::string>& arguments,
                                std::uint32_t timeoutMs) {
    ProbeRunResult probe;
    if (!isRegularExecutable(executable)) {
        probe.error = "probe executable missing or not a regular .exe: " +
                      narrow(executable.wstring());
        return probe;
    }
    // Defense in depth: never run script shims, only real PE images.
    if (detectPeArch(executable) == PeArch::Unknown) {
        probe.error = "probe executable is not a valid PE image: " +
                      narrow(executable.wstring());
        return probe;
    }
    ProcessOptions options;
    const fs::path sandbox = probeWorkingDirectory(paths, executable);
    options.executable = absolutePathString(executable);
    options.arguments = arguments;
    options.workingDirectory = narrow(sandbox.wstring());
    options.environment = BuildEnvBuilder::minimalBaseEnvironment();
    // Probe scratch files must stay inside the empty sandbox (SB-C04) instead of
    // inheriting a TEMP the probe process may not be allowed to write.
    if (!paths.emptySandboxDir.empty() && sandbox == paths.emptySandboxDir) {
        const std::string sandboxText = narrow(sandbox.wstring());
        options.environment.emplace_back("TEMP", sandboxText);
        options.environment.emplace_back("TMP", sandboxText);
    }
    options.inheritParentEnvironment = false;
    options.timeoutMs = timeoutMs;
    options.memoryLimitMb = 0;
    options.hideWindow = true;
    options.captureStdout = true;
    options.captureStderr = true;
    options.mergeStderrIntoStdout = true;
    options.maxCapturedOutputBytes = limits::kMaxProbeOutputBytes;
    const ProcessResult result = ProcessRunner::run(options);
    probe.started = result.started;
    probe.timedOut = result.timedOut;
    probe.exitCode = result.exitCode;
    probe.ok = result.started && !result.timedOut && !result.cancelled &&
               result.exitCode == 0;
    probe.error = result.error;
    if (!result.stdoutBytes.empty()) {
        probe.output = decodeProbeOutput(result.stdoutBytes);
    }
    if (probe.output.empty() && !result.stderrBytes.empty()) {
        probe.output = decodeProbeOutput(result.stderrBytes);
    }
    return probe;
}

std::optional<std::string> environmentVariable(std::string_view name) {
    const std::wstring wideName = widen(name);
    if (wideName.empty()) {
        return std::nullopt;
    }
    const DWORD required = GetEnvironmentVariableW(wideName.c_str(), nullptr, 0);
    if (required == 0) {
        return std::nullopt;
    }
    std::wstring buffer(static_cast<std::size_t>(required), L'\0');
    const DWORD written = GetEnvironmentVariableW(wideName.c_str(), buffer.data(), required);
    if (written == 0 || written >= required) {
        return std::nullopt;
    }
    buffer.resize(static_cast<std::size_t>(written));
    return narrow(buffer);
}

std::vector<fs::path> pathDirectoriesFromEnvironment() {
    std::vector<fs::path> directories;
    const std::optional<std::string> pathValue = environmentVariable("PATH");
    if (!pathValue.has_value()) {
        return directories;
    }
    std::string_view text(*pathValue);
    std::size_t begin = 0;
    while (begin <= text.size()) {
        std::size_t end = text.find(';', begin);
        if (end == std::string_view::npos) {
            end = text.size();
        }
        const std::string entry = trimCopy(text.substr(begin, end - begin));
        begin = end + 1;
        if (entry.empty() || entry == "." || entry == "..") {
            continue;
        }
        const fs::path path(widen(entry));
        if (!path.is_absolute()) {
            continue;
        }
        directories.push_back(path);
    }
    return directories;
}

}  // namespace npide::probe
