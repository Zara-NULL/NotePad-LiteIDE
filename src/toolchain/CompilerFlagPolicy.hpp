// SPDX-License-Identifier: MIT
// Per-toolchain compiler/linker command construction (FR-25/26/27).
#pragma once

#include <filesystem>
#include <string>
#include <vector>

#include "toolchain/ToolchainTypes.hpp"

namespace npide {

struct CompilePlan {
    std::filesystem::path executable;
    std::vector<std::string> arguments;
    std::filesystem::path objectFile;
    std::filesystem::path outputFile;
    std::vector<std::filesystem::path> includeDirectories;
};

class CompilerFlagPolicy {
public:
    // Builds a single-file compile+link command (F7/F5) with automatic
    // acceleration flags (/MP, -jN, ccache, lld-link) for the toolchain.
    static CompilePlan singleFileCompile(const ToolchainInfo& toolchain,
                                         const std::filesystem::path& sourceFile,
                                         const std::filesystem::path& outputDirectory,
                                         bool debugBuild,
                                         const std::vector<std::string>& extraFlags,
                                         int cpuCount);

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
};

}  // namespace npide
