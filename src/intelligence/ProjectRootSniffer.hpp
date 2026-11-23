// SPDX-License-Identifier: MIT
// Bounded, symlink-safe project root discovery (FR-16 / SB-I02 / SB-I03).
#pragma once

#include <filesystem>
#include <string>
#include <vector>

#include "core/LanguageId.hpp"

namespace npide {

enum class BuildSystem : std::uint8_t {
    None = 0,
    CMake,
    Include,
    Make,
    Ninja,
    MSBuild,
    VisualStudio,
    LuaRocks,
    Cargo,
    GoModules,
    Npm,
    Rust,
    Python,
    Unknown,
};

const char* ToString(BuildSystem system);

struct ProjectInfo {
    bool found = false;
    std::filesystem::path root;
    std::filesystem::path startDirectory;
    BuildSystem buildSystem = BuildSystem::None;
    LanguageId primaryLanguage = LanguageId::PlainText;
    std::vector<std::string> markers;         // marker file names found
    bool hasGit = false;
    bool trusted = false;
    std::string reason;                       // why the search stopped
    std::filesystem::path primaryBuildFile;   // CMakeLists.txt, *.sln, ...
};

class ProjectRootSniffer {
public:
    // Walks upwards at most limits::kMaxProjectRootDepth levels. Stops on
    // drive root, user profile / system / desktop/downloads boundaries and on
    // NTFS junction cycles. Never executes anything (SB-I04).
    static ProjectInfo sniff(const std::filesystem::path& fileOrDirectory,
                             const std::vector<std::filesystem::path>& boundaryRoots);

    // Exposed for tests: returns true when `directory` is a hard stop.
    static bool isBoundaryDirectory(const std::filesystem::path& directory,
                                    const std::vector<std::filesystem::path>& boundaryRoots);

    // Detects the primary language of a project root based on marker files.
    static LanguageId detectPrimaryLanguage(const std::filesystem::path& root,
                                            const std::vector<std::string>& markers);
};

}  // namespace npide
