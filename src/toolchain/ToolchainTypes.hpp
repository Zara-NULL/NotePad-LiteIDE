// SPDX-License-Identifier: MIT
// Toolchain model: kinds, trust, version/arch, executable map, fingerprints.
#pragma once

#include <cstdint>
#include <filesystem>
#include <map>
#include <string>
#include <vector>

#include "security/ToolchainTrustPolicy.hpp"

namespace npide {

enum class ToolchainKind : std::uint8_t {
    Unknown = 0,
    Msvc,
    Clang,
    ClangCl,
    Gcc,
    MinGw,
    Lua,
    LuaJit,
    Luac,
    LuaRocks,
    LuaLanguageServer,
    Clangd,
    CMake,
    Ninja,
    MSBuild,
    Make,
    Ccache,
    Sccache,
    LldLink,
    Rustc,
    Cargo,
    Go,
    Dotnet,
    Node,
    Javac,
    Python,
    RustAnalyzer,
};

const char* ToString(ToolchainKind kind);
ToolchainKind ToolchainKindFromToken(std::string_view token);

enum class TargetArch : std::uint8_t { Unknown = 0, X86, X64, Arm64 };
const char* ToString(TargetArch arch);

enum class CompilerFamily : std::uint8_t { None = 0, Msvc, Clang, Gcc, Lua };

struct ToolchainInfo {
    std::string id;                       // stable: "<kind>-<version>-<arch>-<hash>"
    std::string name;                     // "MSVC 19.51 x64 (VS 2026)"
    ToolchainKind kind = ToolchainKind::Unknown;
    CompilerFamily family = CompilerFamily::None;
    TrustLevel trust = TrustLevel::L3Untrusted;
    std::string trustReason;
    std::string version;                  // "19.51.36231"
    TargetArch arch = TargetArch::Unknown;
    std::filesystem::path root;           // VS install / LLVM root / MSYS2 root
    std::filesystem::path binDirectory;
    std::map<ToolchainKind, std::filesystem::path> tools;  // exe per kind
    std::vector<std::filesystem::path> includeDirectories; // system / SDK
    std::vector<std::filesystem::path> libraryDirectories;
    std::vector<std::filesystem::path> libPathDirectories;
    std::vector<std::string> preprocessorDefines;          // _WIN32, _MSC_VER...
    std::string standardVersion;          // "c++20" / "5.4"
    std::string installSource;            // vswhere/dotnet/path/registry/programfiles
    std::string fingerprint;              // cache invalidation fingerprint
    bool valid = true;
    bool environmentCached = false;       // MSVC env snapshot present
    std::string notes;
    // FR-28: user explicitly browsed to this toolchain in the toolchain panel
    // and confirmed the high-risk warning. Only such an L3 toolchain may be
    // executed; automatic discovery still never probes L3 locations (SB-C01).
    bool manuallyApproved = false;
};

struct ToolchainSnapshot {
    std::string createdAt;                // ISO-8601
    std::string hostArch = "x64";
    std::string osVersion;
    std::vector<ToolchainInfo> toolchains;
    std::string schemaVersion = "1";

    const ToolchainInfo* findById(const std::string& id) const;
    std::vector<const ToolchainInfo*> withKind(ToolchainKind kind) const;
    const ToolchainInfo* defaultForExtension(const std::string& extension) const;
};

// Computes the fingerprint of a toolchain executable (version + mtime + size).
std::string computeToolchainFingerprint(const std::filesystem::path& executable);

}  // namespace npide
