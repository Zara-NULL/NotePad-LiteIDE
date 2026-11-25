// SPDX-License-Identifier: MIT
// v1.4.1 (ACP-R10-01 / SR-24 / T2.2): shared Windows batch-shim resolver.
// Extracted from src/intelligence/LspManager.cpp (T2.6 follow-up / RAC-58) so
// the LSP runner and the ACP client share one audited RED-05-safe extraction.
#include "platform/BatchShimResolver.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <climits>
#include <cstddef>
#include <fstream>
#include <iterator>
#include <system_error>
#include <utility>
#include <array>

#include "core/Encoding.hpp"
#include "core/Log.hpp"
#include "core/PathUtil.hpp"

namespace npide {
namespace {

namespace fs = std::filesystem;

constexpr std::size_t kMaxBatchShimBytes = 64 * 1024;

std::string ReadPathEnvironment() {
    std::array<wchar_t, 32768> buffer{};
    const DWORD length =
        ::GetEnvironmentVariableW(L"PATH", buffer.data(), static_cast<DWORD>(buffer.size()));
    if (length == 0 || length >= buffer.size()) return {};
    return WideToUtf8(std::wstring_view(buffer.data(), length));
}

// Path-free (sanitized) diagnostics: shim/entry paths can contain user names.
void Reject(std::string* error, std::string_view reason) {
    if (error != nullptr) *error = std::string(reason);
    Log::warn("platform", "batch shim rejected (fail-closed): " + std::string(reason));
}

std::string LowerAsciiCopy(std::string_view value) {
    std::string lowered;
    lowered.reserve(value.size());
    for (const char c : value) {
        lowered.push_back((c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c);
    }
    return lowered;
}

bool IsNodeEntryExtension(std::string_view loweredExtension) {
    return loweredExtension == ".js" || loweredExtension == ".mjs" || loweredExtension == ".cjs";
}

// Best-effort shim decode: valid UTF-8 is used as-is, otherwise GBK (CP936) is
// tried, and raw bytes are the last resort (the npm shim structure is ASCII).
std::string DecodeShimText(std::string_view bytes) {
    if (Utf8IsValid(bytes)) return std::string(bytes);
    if (bytes.empty() || bytes.size() > static_cast<std::size_t>(INT_MAX)) {
        return std::string(bytes);
    }
    const int length = static_cast<int>(bytes.size());
    const int wideLength =
        ::MultiByteToWideChar(936, MB_ERR_INVALID_CHARS, bytes.data(), length, nullptr, 0);
    if (wideLength > 0) {
        std::wstring wide(static_cast<std::size_t>(wideLength), L'\0');
        if (::MultiByteToWideChar(936, 0, bytes.data(), length, wide.data(), wideLength) > 0) {
            return WideToUtf8(wide);
        }
    }
    return std::string(bytes);
}

bool LooksLikePeImage(const fs::path& candidate) {
    std::ifstream stream(candidate, std::ios::binary);
    if (!stream) return false;
    char signature[2] = {};
    stream.read(signature, sizeof(signature));
    return stream.gcount() == static_cast<std::streamsize>(sizeof(signature)) &&
           signature[0] == 'M' && signature[1] == 'Z';
}

// `directory/name` candidates in RED-05-safe order; extension-less files are
// only accepted when they are real PE images (npm also writes a shell shim
// without extension next to the `.cmd`, which CreateProcessW cannot execute).
fs::path ProbeInDirectory(const fs::path& directory, std::string_view name) {
    if (directory.empty() || name.empty()) return {};
    std::error_code error;
    const fs::path bare = directory / fs::path(std::string(name));
    if (fs::is_regular_file(bare, error) && !error && LooksLikePeImage(bare)) return bare;
    for (const char* suffix : {".exe", ".cmd", ".bat"}) {
        const fs::path candidate = directory / (std::string(name) + suffix);
        error.clear();
        if (fs::is_regular_file(candidate, error) && !error) return candidate;
    }
    return {};
}

// Extracts the single existing node entry referenced by the shim text. Handles
// `%dp0%\..\pkg\index.js`, `%~dp0\..\npm\node_modules\pkg\cli.js`, plain
// absolute paths and `%basedir%`-style Poetry/pip launchers (node itself is
// resolved separately). Quoted tokens only; `%*` and batch control flow are
// ignored, and an unresolvable variable fails closed.
std::vector<fs::path> ParseShimEntryCandidates(std::string_view text,
                                               const fs::path& shimDirectory) {
    std::vector<fs::path> candidates;
    std::size_t cursor = 0;
    while (cursor < text.size()) {
        const std::size_t open = text.find('"', cursor);
        if (open == std::string_view::npos) break;
        const std::size_t close = text.find('"', open + 1);
        if (close == std::string_view::npos) break;
        std::string_view quoted = text.substr(open + 1, close - open - 1);
        cursor = close + 1;
        while (!quoted.empty() && (quoted.front() == ' ' || quoted.front() == '\t')) {
            quoted.remove_prefix(1);
        }
        while (!quoted.empty() && (quoted.back() == ' ' || quoted.back() == '\t')) {
            quoted.remove_suffix(1);
        }
        if (quoted.empty()) continue;

        // Skip REM / :: comment lines: a commented-out example path must not be
        // mistaken for the real entry.
        std::size_t lineStart = open;
        while (lineStart > 0 && text[lineStart - 1] != '\n' && text[lineStart - 1] != '\r') {
            --lineStart;
        }
        std::string_view linePrefix = text.substr(lineStart, open - lineStart);
        while (!linePrefix.empty() && (linePrefix.front() == ' ' || linePrefix.front() == '\t')) {
            linePrefix.remove_prefix(1);
        }
        const std::string loweredPrefix = LowerAsciiCopy(linePrefix);
        if (loweredPrefix.rfind("rem", 0) == 0 || loweredPrefix.rfind("::", 0) == 0 ||
            loweredPrefix.rfind("@rem", 0) == 0) {
            continue;
        }

        const std::string loweredQuoted = LowerAsciiCopy(quoted);
        const std::size_t dot = loweredQuoted.find_last_of('.');
        if (dot == std::string::npos) continue;
        if (!IsNodeEntryExtension(std::string_view(loweredQuoted).substr(dot))) continue;

        std::string_view expression = quoted;
        // Known "directory of the running script" batch variables only.
        const bool dp0Relative = loweredQuoted.rfind("%dp0%", 0) == 0 ||
                                 loweredQuoted.rfind("%~dp0", 0) == 0;
        const bool baseDirRelative = loweredQuoted.rfind("%basedir%", 0) == 0;
        if (dp0Relative) {
            expression.remove_prefix(5);
        } else if (baseDirRelative) {
            expression.remove_prefix(9);  // "%basedir%"
        } else if (!expression.empty() &&
                   (expression.front() == '%' || expression.front() == '!')) {
            continue;  // another unresolved batch variable: not statically resolvable
        }
        while (!expression.empty() &&
               (expression.front() == '\\' || expression.front() == '/')) {
            expression.remove_prefix(1);
        }
        if (expression.empty()) continue;

        fs::path resolved;
        if (dp0Relative || baseDirRelative || !path::IsAbsolute(quoted)) {
            if (!dp0Relative && !baseDirRelative &&
                expression.find_first_of("\\/") == std::string_view::npos) {
                continue;  // a bare file name cannot be resolved safely
            }
            resolved = shimDirectory / path::PathFromUtf8(expression);
        } else {
            resolved = path::PathFromUtf8(expression);
        }
        resolved = path::AbsolutePath(resolved).lexically_normal();
        std::error_code error;
        if (!fs::is_regular_file(resolved, error) || error) continue;
        bool duplicate = false;
        for (const fs::path& existing : candidates) {
            if (path::EqualI(path::PathToUtf8(existing), path::PathToUtf8(resolved))) {
                duplicate = true;
                break;
            }
        }
        if (!duplicate) candidates.push_back(std::move(resolved));
    }
    return candidates;
}

// node.exe must itself be a native binary: a `node.cmd` shim would put us back
// on the cmd.exe path RED-05 forbids.
std::optional<fs::path> ResolveNodeExecutable(const fs::path& shimDirectory) {
    const auto acceptable = [](const fs::path& candidate) {
        if (candidate.empty() || BatchShimResolver::IsBatchFile(candidate)) return false;
        std::error_code error;
        return fs::is_regular_file(candidate, error) && !error;
    };
    if (!shimDirectory.empty()) {
        const fs::path local = ProbeInDirectory(shimDirectory, "node");
        if (acceptable(local)) return local;
    }
    for (const fs::path& directory : BatchShimResolver::PathDirectories()) {
        const fs::path candidate = ProbeInDirectory(directory, "node");
        if (acceptable(candidate)) return candidate;
    }
    return std::nullopt;
}

}  // namespace

bool BatchShimResolver::IsBatchFile(const std::filesystem::path& executable) {
    const std::string extension = LowerAsciiCopy(path::PathToUtf8(executable.extension()));
    return extension == ".cmd" || extension == ".bat";
}

std::vector<std::filesystem::path> BatchShimResolver::PathDirectories() {
    std::vector<fs::path> directories;
    const std::string pathValue = ReadPathEnvironment();
    if (pathValue.empty()) return directories;
    std::string_view value(pathValue);
    while (!value.empty()) {
        const std::size_t separator = value.find(';');
        const std::string_view entry =
            separator == std::string_view::npos ? value : value.substr(0, separator);
        if (!entry.empty()) directories.push_back(path::PathFromUtf8(entry));
        if (separator == std::string_view::npos) break;
        value.remove_prefix(separator + 1);
    }
    return directories;
}

std::filesystem::path BatchShimResolver::ProbeExecutableIn(
    const std::filesystem::path& directory, std::string_view name) {
    return ProbeInDirectory(directory, name);
}

std::optional<BatchShimLaunch> BatchShimResolver::ResolveBatchShim(
    const std::filesystem::path& shimPath, const std::vector<std::string>& arguments,
    std::string* error) {
    if (error != nullptr) error->clear();
    if (shimPath.empty() || !IsBatchFile(shimPath)) {
        Reject(error, "not a .cmd/.bat file");
        return std::nullopt;
    }
    std::error_code sizeError;
    const std::uintmax_t shimBytes = fs::file_size(shimPath, sizeError);
    if (sizeError || shimBytes == 0 || shimBytes > kMaxBatchShimBytes) {
        Reject(error, "unreadable or oversized shim");
        return std::nullopt;
    }
    std::ifstream stream(shimPath, std::ios::binary);
    if (!stream) {
        Reject(error, "unreadable shim");
        return std::nullopt;
    }
    const std::string rawBytes{std::istreambuf_iterator<char>(stream),
                               std::istreambuf_iterator<char>()};
    if (rawBytes.empty() || rawBytes.size() > kMaxBatchShimBytes) {
        Reject(error, "unreadable or oversized shim");
        return std::nullopt;
    }
    const std::string text = DecodeShimText(rawBytes);
    const std::vector<fs::path> entries = ParseShimEntryCandidates(text, shimPath.parent_path());
    if (entries.empty()) {
        Reject(error, "no existing node entry script");
        return std::nullopt;
    }
    if (entries.size() > 1) {
        // Ambiguous shims are never guessed at: fail closed instead of running
        // an arbitrary one of the referenced scripts.
        Reject(error, "ambiguous node entry script");
        return std::nullopt;
    }
    const std::optional<fs::path> node = ResolveNodeExecutable(shimPath.parent_path());
    if (!node.has_value() || IsBatchFile(*node)) {
        Reject(error, "node.exe not found");
        return std::nullopt;
    }
    BatchShimLaunch launch;
    launch.program = path::AbsolutePath(*node);
    if (IsBatchFile(launch.program)) {
        Reject(error, "resolved node program is a batch file");
        return std::nullopt;
    }
    launch.entryScript = entries.front();
    launch.arguments.reserve(1 + arguments.size());
    launch.arguments.push_back(path::PathToUtf8(launch.entryScript));
    launch.arguments.insert(launch.arguments.end(), arguments.begin(), arguments.end());
    launch.workingDirectory = shimPath.parent_path().empty()
                                  ? fs::path()
                                  : path::AbsolutePath(shimPath.parent_path());
    return launch;
}

std::optional<BatchShimLaunch> BatchShimResolver::ResolveLaunch(
    const std::filesystem::path& executable, const std::vector<std::string>& arguments,
    std::string* error) {
    if (error != nullptr) error->clear();
    if (executable.empty()) {
        Reject(error, "empty executable");
        return std::nullopt;
    }
    // RED-05: batch shims never fall back to cmd.exe; they must be statically
    // resolved into a direct node launch or the startup fails closed.
    if (IsBatchFile(executable)) return ResolveBatchShim(executable, arguments, error);
    BatchShimLaunch launch;
    launch.program = path::AbsolutePath(executable);
    if (IsBatchFile(launch.program)) {
        Reject(error, "resolved program is a batch file");
        return std::nullopt;
    }
    launch.arguments = arguments;
    launch.workingDirectory =
        executable.parent_path().empty() ? fs::path()
                                         : path::AbsolutePath(executable.parent_path());
    return launch;
}

bool BatchShimResolver::ResolveCommandOnPath(std::string_view command,
                                             std::filesystem::path* resolved,
                                             std::string* error) {
    if (error != nullptr) error->clear();
    if (resolved != nullptr) *resolved = fs::path();
    if (command.empty()) {
        if (error != nullptr) *error = "empty command name";
        return false;
    }
    // A bare command name only: PATH is the sole search space (never the
    // current directory / workspace / TEMP, which would be hijackable).
    if (command.find_first_of("\\/:") != std::string_view::npos ||
        command.rfind(".", 0) == 0) {
        if (error != nullptr) *error = "command must be a bare name reserved on PATH";
        return false;
    }
    for (const fs::path& directory : PathDirectories()) {
        const fs::path candidate = ProbeInDirectory(directory, command);
        if (!candidate.empty()) {
            if (resolved != nullptr) *resolved = candidate;
            return true;
        }
    }
    if (error != nullptr) *error = "command was not found on PATH";
    return false;
}

}  // namespace npide
