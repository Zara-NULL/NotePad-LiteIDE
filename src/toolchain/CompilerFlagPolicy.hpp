// SPDX-License-Identifier: MIT
// Per-toolchain compiler/linker command construction (FR-25/FR-26/FR-27).
// v1.4.0 (BUILD-R9-01 / BR-74): the user-facing BuildPreset drives every
// standard / optimization / warning / debug-symbol / -D / -I / -L / -l flag.
// Link libraries and link-only flags are emitted AFTER the <source> (GCC/Clang)
// and after /link (MSVC), fixing MinGW `-lwinmm` undefined references.
#pragma once

#include <cstddef>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

#include "core/Settings.hpp"
#include "toolchain/ToolchainTypes.hpp"

namespace npide {

struct CompilePlan {
    std::filesystem::path executable;
    std::vector<std::string> arguments;
    std::filesystem::path objectFile;
    std::filesystem::path outputFile;
    std::vector<std::filesystem::path> includeDirectories;
    // v1.4.0: stable SHA-256 (hex) of the complete preset specification plus
    // toolchain id and absolute source path. BuildManager stores this in the
    // rebuild sidecar and compares it verbatim (A -> B -> A always recompiles).
    std::string presetFingerprint;
};

class CompilerFlagPolicy {
public:
    // Builds a single-file compile+link command (F7/F5) with automatic
    // acceleration flags (/MP, -jN, ccache, lld-link) for the toolchain.
    // `extraFlags` keeps the v1.3.0 contract: compile flags are emitted before
    // the source, link flags (-l/-L/*.lib/...) after it (BUILD-R9-01 fix).
    static CompilePlan singleFileCompile(const ToolchainInfo& toolchain,
                                         const std::filesystem::path& sourceFile,
                                         const std::filesystem::path& outputDirectory,
                                         bool debugBuild,
                                         const std::vector<std::string>& extraFlags,
                                         int cpuCount);

    // v1.4.0 structured build command derived from a BuildPreset. The relative
    // `outputDirectory` is resolved against `defaultOutputDirectory` (the
    // toolchain build-cache root); an absolute path is used verbatim.
    static CompilePlan singleFileCompilePreset(const ToolchainInfo& toolchain,
                                               const BuildPreset& preset,
                                               const std::filesystem::path& sourceFile,
                                               const std::filesystem::path& defaultOutputDirectory,
                                               int cpuCount);

    // SHA-256 hex over toolchain id + absolute source path + the preset's full
    // specification text. Empty when the preset is unusable.
    static std::string presetFingerprint(const ToolchainInfo& toolchain,
                                         const BuildPreset& preset,
                                         const std::filesystem::path& sourceFile);

    // Candidate user-facing flags (Debug/Release presets) for the settings UI.
    static std::vector<std::string> debugPreset(const ToolchainInfo& toolchain);
    static std::vector<std::string> releasePreset(const ToolchainInfo& toolchain);

    // Parallelism flags for the toolchain family.
    static std::vector<std::string> parallelismFlags(const ToolchainInfo& toolchain,
                                                     int cpuCount);

    // Links an executable from an object file (MSVC link.exe or clang/gcc link).
    static CompilePlan linkExecutable(const ToolchainInfo& toolchain,
                                      const std::filesystem::path& objectFile,
                                      const std::filesystem::path& outputFile,
                                      bool debugBuild);

    static std::vector<std::filesystem::path> systemIncludeFlags(
        const ToolchainInfo& toolchain);

    // Language-specific standard version flag ("/std:c++20", "-std=c++20").
    static std::string cppStandardFlag(const ToolchainInfo& toolchain);
    static std::string cStandardFlag(const ToolchainInfo& toolchain);

    // ---- v1.4.0 flag text helpers (BUILD-R9-01) ---------------------------
    // Quote-aware tokenizer: `-I"C:\Program Files\..."` stays one token (the
    // v1.3.0 whitespace split produced `-I"C:\Program`, `Files\..."`).
    static std::vector<std::string> splitFlags(std::string_view text);
    // Inverse of splitFlags(): tokens containing spaces are re-quoted.
    static std::string joinFlags(const std::vector<std::string>& flags);
    // True for tokens that must be placed after <source> / after /link: -lfoo,
    // -L<dir>, -Wl,..., *.lib/*.a, /LIBPATH:, /link and MSVC link switches.
    static bool isLinkerFlag(std::string_view token);
};

}  // namespace npide
