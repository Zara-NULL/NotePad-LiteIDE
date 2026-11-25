// SPDX-License-Identifier: MIT
// v1.4.1 (ACP-R10-01 / SR-24 / T2.2): shared Windows batch-shim resolver.
//
// RED-05 forbids cmd.exe / ShellExecute and CreateProcessW cannot execute a
// `.cmd`/`.bat` directly, yet npm installs every Node CLI on Windows as a batch
// shim. The shim text has a stable generated shape; this resolver statically
// extracts the single Node entry script and produces a direct
// `node.exe <entry.js> [args...]` launch. The shim itself is never executed and
// no command inside it is ever interpreted.
//
// Shared by the LSP runner (LspManager) and the ACP client so the extraction
// logic exists exactly once (T2.2 size-first mandate, NFR-09 layering: this
// header only depends on core, not on intelligence).
#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace npide {

// The statically resolved direct launch plan for a program.
struct BatchShimLaunch {
    std::filesystem::path program;           // never a .cmd/.bat after resolve
    std::filesystem::path entryScript;       // shim Node entry (empty for native)
    std::vector<std::string> arguments;      // entry script first, then caller args
    std::filesystem::path workingDirectory;  // shim/program directory (original cwd)
};

class BatchShimResolver {
public:
    // True for ".cmd"/".bat" (case-insensitive extension).
    static bool IsBatchFile(const std::filesystem::path& executable);

    // Entries of the process PATH, in order (no existence filtering).
    static std::vector<std::filesystem::path> PathDirectories();

    // `.cmd`/`.bat` -> `node.exe <entry.js>`. Fail-closed: error for non-batch
    // files, unreadable/oversized shims, zero or more than one existing entry,
    // or when no non-batch node.exe can be found. The shim is never run.
    static std::optional<BatchShimLaunch> ResolveBatchShim(
        const std::filesystem::path& shimPath,
        const std::vector<std::string>& arguments = {}, std::string* error = nullptr);

    // Native passthrough (never a batch file in `program`) or batch-shim
    // resolution. `error` receives a sanitized (path-free) reason on failure.
    static std::optional<BatchShimLaunch> ResolveLaunch(
        const std::filesystem::path& executable,
        const std::vector<std::string>& arguments = {}, std::string* error = nullptr);

    // Resolves a bare command name (no path separators) on PATH: bare name
    // (PE image only), name.exe, name.cmd, name.bat. Relative/dotted names and
    // names with separators are refused: PATH is the only search space, so the
    // current directory / workspace / TEMP are never probed implicitly.
    static bool ResolveCommandOnPath(std::string_view command,
                                     std::filesystem::path* resolved,
                                     std::string* error = nullptr);

    // directory/name candidates in RED-05-safe order: bare name only when it is
    // a PE image, then name.exe, name.cmd, name.bat.
    static std::filesystem::path ProbeExecutableIn(const std::filesystem::path& directory,
                                                   std::string_view name);
};

}  // namespace npide
