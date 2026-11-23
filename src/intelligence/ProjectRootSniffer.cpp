// SPDX-License-Identifier: MIT
// Bounded, symlink-safe project root discovery (FR-16 / SB-I02 / SB-I03).
// Only whitelisted static marker files are read/lstat'ed; nothing is executed
// (SB-I04 / RED-07).
#include "intelligence/ProjectRootSniffer.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdlib>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include "core/Encoding.hpp"
#include "core/LanguageId.hpp"
#include "core/PathUtil.hpp"
#include "security/Limits.hpp"
#include "security/PathSanitizer.hpp"

namespace npide {
namespace {

// _wdupenv_s keeps the /W4 /sdl build warning free (no C4996 getenv); the
// value is converted to UTF-8 immediately (SR-07).
std::optional<std::string> environmentValue(const char* name) {
    wchar_t* buffer = nullptr;
    std::size_t length = 0;
    const std::wstring wideName = Utf8ToWide(name);
    if (_wdupenv_s(&buffer, &length, wideName.c_str()) != 0 || buffer == nullptr) return std::nullopt;
    const std::wstring value(buffer);
    std::free(buffer);
    if (value.empty()) return std::nullopt;
    return WideToUtf8(value);
}

namespace fs = std::filesystem;

struct MarkerDefinition {
    const char* name;
    bool wildcard;
    BuildSystem buildSystem;
};

constexpr MarkerDefinition kMarkers[] = {
    {".git", false, BuildSystem::None},
    {"CMakeLists.txt", false, BuildSystem::CMake},
    {"compile_commands.json", false, BuildSystem::CMake},
    {".clangd", false, BuildSystem::CMake},
    {"*.sln", true, BuildSystem::VisualStudio},
    {"*.vcxproj", true, BuildSystem::MSBuild},
    {".luarc.json", false, BuildSystem::LuaRocks},
    {".luacheckrc", false, BuildSystem::LuaRocks},
    {"*.rockspec", true, BuildSystem::LuaRocks},
    {"Cargo.toml", false, BuildSystem::Cargo},
    {"go.mod", false, BuildSystem::GoModules},
    {"package.json", false, BuildSystem::Npm},
    {".editorconfig", false, BuildSystem::None},
};

constexpr int kBuildSystemPriority[] = {0, 7, 0, 0, 0, 6, 7, 5, 5, 5, 4, 0, 0, 0};

std::string lowerAscii(std::string_view text) {
    std::string result;
    result.reserve(text.size());
    for (char c : text) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
        result.push_back(c);
    }
    return result;
}

bool pathEquals(const fs::path& a, const fs::path& b) {
    return lowerAscii(path::PathToUtf8(a.lexically_normal())) ==
           lowerAscii(path::PathToUtf8(b.lexically_normal()));
}

const std::vector<fs::path>& builtinBoundaries() {
    static const std::vector<fs::path> boundaries = [] {
        std::vector<fs::path> result;
        const auto addEnvironment = [&result](const char* name) {
            if (const std::optional<std::string> value = environmentValue(name); value.has_value()) {
                std::error_code error;
                fs::path path = fs::absolute(fs::path(*value), error);
                if (!error) result.push_back(path.lexically_normal());
            }
        };
        for (const char* name : {"USERPROFILE", "SystemRoot", "windir", "ProgramFiles", "ProgramFiles(x86)",
                                 "ProgramW6432", "APPDATA", "LOCALAPPDATA", "TEMP", "TMP", "ProgramData"}) {
            addEnvironment(name);
        }
        if (const std::optional<std::string> profile = environmentValue("USERPROFILE"); profile.has_value()) {
            const fs::path userProfile(*profile);
            result.push_back((userProfile / "Desktop").lexically_normal());
            result.push_back((userProfile / "Downloads").lexically_normal());
        }
        return result;
    }();
    return boundaries;
}

bool isRootPath(const fs::path& path) {
    const fs::path root = path.root_path();
    return !root.empty() && pathEquals(path, root);
}

bool isWildcardMatch(std::string_view pattern, std::string_view name) {
    // Only the "*.ext" form is used by the marker table.
    if (pattern.size() < 2 || pattern.front() != '*') return pattern == name;
    const std::string_view suffix = pattern.substr(1);
    return name.size() >= suffix.size() && name.substr(name.size() - suffix.size()) == suffix;
}

LanguageId languageFromExtension(std::string_view extension) {
    if (extension == ".c") return LanguageId::C;
    if (extension == ".cc" || extension == ".cpp" || extension == ".cxx" || extension == ".h" ||
        extension == ".hpp" || extension == ".hxx" || extension == ".inl") {
        return LanguageId::Cpp;
    }
    if (extension == ".lua") return LanguageId::Lua;
    if (extension == ".json" || extension == ".jsonc") return LanguageId::Json;
    if (extension == ".cmake") return LanguageId::CMake;
    if (extension == ".ps1" || extension == ".psm1") return LanguageId::PowerShell;
    if (extension == ".rs") return LanguageId::Rust;
    if (extension == ".go") return LanguageId::Go;
    if (extension == ".cs") return LanguageId::CSharp;
    if (extension == ".js" || extension == ".mjs" || extension == ".ts") return LanguageId::JavaScript;
    if (extension == ".py") return LanguageId::Python;
    return LanguageId::PlainText;
}

BuildSystem buildSystemFromMarkers(const std::vector<std::string>& markers) {
    BuildSystem best = BuildSystem::None;
    int bestPriority = 0;
    const auto consider = [&best, &bestPriority](BuildSystem system) {
        const int priority = kBuildSystemPriority[static_cast<std::size_t>(system)];
        if (priority > bestPriority) {
            bestPriority = priority;
            best = system;
        }
    };
    for (const std::string& marker : markers) {
        if (marker == "CMakeLists.txt" || marker == "compile_commands.json" || marker == ".clangd") {
            consider(BuildSystem::CMake);
        } else if (marker == ".luarc.json" || marker == ".luacheckrc" || isWildcardMatch("*.rockspec", marker)) {
            consider(BuildSystem::LuaRocks);
        } else if (marker == "Cargo.toml") {
            consider(BuildSystem::Cargo);
        } else if (marker == "go.mod") {
            consider(BuildSystem::GoModules);
        } else if (marker == "package.json") {
            consider(BuildSystem::Npm);
        } else if (isWildcardMatch("*.sln", marker)) {
            consider(BuildSystem::VisualStudio);
        } else if (isWildcardMatch("*.vcxproj", marker)) {
            consider(BuildSystem::MSBuild);
        }
    }
    return best;
}

fs::path primaryBuildFileFor(const fs::path& root, const std::vector<std::string>& markers) {
    for (const std::string& marker : markers) {
        if (marker == "CMakeLists.txt" || marker == "compile_commands.json" || marker == "Cargo.toml" ||
            marker == "go.mod" || marker == "package.json" || marker == ".luarc.json" || marker == ".clangd") {
            const fs::path candidate = root / marker;
            std::error_code error;
            if (fs::exists(candidate, error)) return candidate.lexically_normal();
        }
    }
    for (const std::string& marker : markers) {
        if (isWildcardMatch("*.sln", marker) || isWildcardMatch("*.vcxproj", marker) ||
            isWildcardMatch("*.rockspec", marker)) {
            const fs::path candidate = root / marker;
            std::error_code error;
            if (fs::exists(candidate, error)) return candidate.lexically_normal();
        }
    }
    return {};
}

}  // namespace

const char* ToString(BuildSystem system) {
    switch (system) {
        case BuildSystem::None:
            return "none";
        case BuildSystem::CMake:
            return "cmake";
        case BuildSystem::Include:
            return "include";
        case BuildSystem::Make:
            return "make";
        case BuildSystem::Ninja:
            return "ninja";
        case BuildSystem::MSBuild:
            return "msbuild";
        case BuildSystem::VisualStudio:
            return "visual-studio";
        case BuildSystem::LuaRocks:
            return "luarocks";
        case BuildSystem::Cargo:
            return "cargo";
        case BuildSystem::GoModules:
            return "go-modules";
        case BuildSystem::Npm:
            return "npm";
        case BuildSystem::Rust:
            return "rust";
        case BuildSystem::Python:
            return "python";
        case BuildSystem::Unknown:
            return "unknown";
        default:
            return "unknown";
    }
}

ProjectInfo ProjectRootSniffer::sniff(const std::filesystem::path& fileOrDirectory,
                                      const std::vector<std::filesystem::path>& boundaryRoots) {
    ProjectInfo info;
    std::error_code error;
    fs::path start = fs::absolute(fileOrDirectory, error);
    if (error) {
        info.reason = "invalid-path";
        return info;
    }
    start = start.lexically_normal();
    if (!fs::is_directory(start, error)) {
        if (fs::is_regular_file(start, error) || !start.has_extension()) {
            if (fs::is_regular_file(start, error)) start = start.parent_path();
        } else {
            start = start.parent_path();
        }
    }
    if (start.empty()) {
        info.reason = "invalid-path";
        return info;
    }
    info.startDirectory = start;

    PathSanitizer::CycleGuard cycleGuard;
    cycleGuard.visit(start);
    fs::path current = start;
    for (int depth = 0; depth <= limits::kMaxProjectRootDepth; ++depth) {
        if (isBoundaryDirectory(current, boundaryRoots)) {
            info.reason = isRootPath(current) ? "drive-root" : "boundary";
            return info;
        }
        if (depth > 0 && !cycleGuard.visit(current)) {
            info.reason = "junction-cycle";
            return info;
        }
        std::vector<std::string> foundMarkers;
        std::vector<fs::path> wildcardFiles;
        std::error_code iterateError;
        for (fs::directory_iterator it(current, fs::directory_options::skip_permission_denied, iterateError), end;
             it != end && !iterateError; it.increment(iterateError)) {
            const std::string name = path::PathToUtf8(it->path().filename());
            for (const MarkerDefinition& marker : kMarkers) {
                if (marker.wildcard) {
                    if (isWildcardMatch(marker.name, name)) {
                        foundMarkers.push_back(name);
                        wildcardFiles.push_back(it->path());
                    }
                } else if (name == marker.name) {
                    foundMarkers.push_back(name);
                }
            }
        }
        (void)wildcardFiles;
        if (!foundMarkers.empty()) {
            std::sort(foundMarkers.begin(), foundMarkers.end());
            foundMarkers.erase(std::unique(foundMarkers.begin(), foundMarkers.end()), foundMarkers.end());
            info.found = true;
            info.root = current;
            info.markers = foundMarkers;
            info.hasGit = std::find(foundMarkers.begin(), foundMarkers.end(), ".git") != foundMarkers.end();
            info.buildSystem = buildSystemFromMarkers(foundMarkers);
            info.primaryBuildFile = primaryBuildFileFor(current, foundMarkers);
            info.primaryLanguage = detectPrimaryLanguage(current, foundMarkers);
            info.reason = "project-marker";
            info.trusted = false;  // Workspace Trust owns this flag (SB-I01).
            return info;
        }
        const fs::path parent = current.parent_path();
        if (parent.empty() || pathEquals(parent, current) || isRootPath(current)) {
            info.reason = "drive-root";
            return info;
        }
        current = parent;
    }
    info.reason = "max-depth";
    return info;
}

bool ProjectRootSniffer::isBoundaryDirectory(const std::filesystem::path& directory,
                                             const std::vector<std::filesystem::path>& boundaryRoots) {
    std::error_code error;
    const fs::path normalized = fs::absolute(directory, error).lexically_normal();
    if (error) return true;
    if (isRootPath(normalized)) return true;
    for (const fs::path& boundary : boundaryRoots) {
        if (boundary.empty()) continue;
        const fs::path normalizedBoundary = fs::absolute(boundary, error).lexically_normal();
        if (!error && pathEquals(normalized, normalizedBoundary)) return true;
    }
    for (const fs::path& boundary : builtinBoundaries()) {
        if (pathEquals(normalized, boundary)) return true;
    }
    // Also treat directories directly under a sensitive boundary as boundary
    // when they would otherwise be indexed wholesale (e.g. C:\Users\me\Desktop).
    for (const fs::path& boundary : builtinBoundaries()) {
        const fs::path parent = normalized.parent_path();
        if (!parent.empty() && pathEquals(parent, boundary)) return true;
    }
    return false;
}

LanguageId ProjectRootSniffer::detectPrimaryLanguage(const std::filesystem::path& root,
                                                     const std::vector<std::string>& markers) {
    const auto hasMarker = [&markers](std::string_view marker) {
        return std::find(markers.begin(), markers.end(), marker) != markers.end();
    };
    if (hasMarker("Cargo.toml")) return LanguageId::Rust;
    if (hasMarker("go.mod")) return LanguageId::Go;
    if (hasMarker(".luarc.json") || hasMarker(".luacheckrc")) return LanguageId::Lua;
    for (const std::string& marker : markers) {
        if (isWildcardMatch("*.rockspec", marker)) return LanguageId::Lua;
    }
    if (hasMarker("package.json")) return LanguageId::JavaScript;
    if (hasMarker("CMakeLists.txt") || hasMarker("compile_commands.json")) {
        // C/C++ unless the root is dominated by Lua sources.
    }
    std::map<LanguageId, std::size_t> counts;
    std::error_code error;
    for (fs::directory_iterator it(root, fs::directory_options::skip_permission_denied, error), end;
         it != end && !error; it.increment(error)) {
        std::error_code statusError;
        if (!it->is_regular_file(statusError)) continue;
        const LanguageId language = languageFromExtension(path::PathToUtf8(it->path().extension()));
        if (language == LanguageId::PlainText) continue;
        ++counts[language];
    }
    LanguageId best = LanguageId::PlainText;
    std::size_t bestCount = 0;
    for (const auto& entry : counts) {
        if (entry.second > bestCount) {
            bestCount = entry.second;
            best = entry.first;
        }
    }
    if (best != LanguageId::PlainText) return best;
    const bool hasGit = std::find(markers.begin(), markers.end(), ".git") != markers.end();
    if (hasMarker("CMakeLists.txt") || hasMarker("compile_commands.json") || hasGit) {
        return LanguageId::Cpp;
    }
    return LanguageId::PlainText;
}

}  // namespace npide
