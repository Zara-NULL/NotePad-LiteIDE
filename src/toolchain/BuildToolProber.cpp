// SPDX-License-Identifier: MIT
// Build tools, Lua toolchain and auxiliary runtime discovery
// (FR-23 / W5.3 / SB-C01 / SB-C02). Every probe uses a read-only argument
// whitelist: --version / -v / -dumpversion / -dumpmachine / -version.
// Nothing is ever executed through cmd.exe or powershell (RED-05).
#include <windows.h>

#include <algorithm>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "core/ConfigStore.hpp"
#include "core/PathUtil.hpp"
#include "platform/KnownFolders.hpp"
#include "security/Limits.hpp"
#include "toolchain/MsvcProber.hpp"
#include "toolchain/ProbeUtil.hpp"
#include "toolchain/ToolchainProber.hpp"

namespace npide {

namespace {

namespace fs = std::filesystem;

struct ToolCandidate {
    fs::path executable;
    ToolchainKind kind = ToolchainKind::Unknown;
    std::string installSource;
};

void addIfExists(std::vector<ToolCandidate>* candidates, const fs::path& directory,
                 std::string_view fileName, ToolchainKind kind, std::string_view source) {
    if (!probe::directoryExists(directory)) {
        return;
    }
    const std::optional<fs::path> file = probe::childFile(directory, fileName);
    if (!file.has_value()) {
        return;
    }
    candidates->push_back(ToolCandidate{*file, kind, std::string(source)});
}

std::vector<fs::path> programFilesRoots() {
    std::vector<fs::path> roots;
    for (const char* name : {"ProgramFiles", "ProgramFiles(x86)"}) {
        const std::optional<std::string> value = probe::environmentVariable(name);
        if (value.has_value() && !value->empty()) {
            roots.push_back(fs::path(probe::widen(*value)));
        }
    }
    const std::string fallback = sys::programFilesDirectory();
    if (!fallback.empty()) {
        roots.push_back(fs::path(probe::widen(fallback)));
    }
    return roots;
}

std::vector<fs::path> userRoots() {
    std::vector<fs::path> roots;
    for (const char* name : {"USERPROFILE", "LOCALAPPDATA", "APPDATA"}) {
        const std::optional<std::string> value = probe::environmentVariable(name);
        if (value.has_value() && !value->empty()) {
            roots.push_back(fs::path(probe::widen(*value)));
        }
    }
    return roots;
}

std::string systemRootString() {
    if (const std::optional<std::string> value = probe::environmentVariable("SystemRoot");
        value.has_value() && !value->empty()) {
        return *value;
    }
    return sys::systemRootDirectory();
}

void collectFromVsInstances(std::vector<ToolCandidate>* candidates,
                            const std::vector<VsInstance>& instances) {
    for (const VsInstance& instance : instances) {
        const fs::path cmakeBin = instance.installationPath / "Common7" / "IDE" /
                                  "CommonExtensions" / "Microsoft" / "CMake";
        addIfExists(candidates, cmakeBin / "CMake" / "bin", "cmake.exe", ToolchainKind::CMake,
                    "vswhere");
        addIfExists(candidates, cmakeBin / "Ninja", "ninja.exe", ToolchainKind::Ninja, "vswhere");
        addIfExists(candidates, instance.installationPath / "MSBuild" / "Current" / "Bin",
                    "MSBuild.exe", ToolchainKind::MSBuild, "vswhere");
        const fs::path llvmBin = instance.installationPath / "VC" / "Tools" / "Llvm" / "x64" / "bin";
        addIfExists(candidates, llvmBin, "lld-link.exe", ToolchainKind::LldLink, "vswhere");
        addIfExists(candidates, llvmBin, "clangd.exe", ToolchainKind::Clangd, "vswhere");
        // MSVC bin directory also ships lld-link in recent toolsets.
        const fs::path msvcRoot = instance.installationPath / "VC" / "Tools" / "MSVC";
        if (const fs::path toolsDirectory = probe::highestVersionSubdirectory(msvcRoot);
            !toolsDirectory.empty()) {
            addIfExists(candidates, toolsDirectory / "bin" / "Hostx64" / "x64", "lld-link.exe",
                        ToolchainKind::LldLink, "vswhere");
        }
    }
}

void collectWellKnownLocations(std::vector<ToolCandidate>* candidates) {
    for (const fs::path& programFiles : programFilesRoots()) {
        addIfExists(candidates, programFiles / "CMake" / "bin", "cmake.exe", ToolchainKind::CMake,
                    "programfiles");
        addIfExists(candidates, programFiles / "Ninja", "ninja.exe", ToolchainKind::Ninja,
                    "programfiles");
        addIfExists(candidates, programFiles / "nodejs", "node.exe", ToolchainKind::Node,
                    "programfiles");
        addIfExists(candidates, programFiles / "dotnet", "dotnet.exe", ToolchainKind::Dotnet,
                    "programfiles");
        addIfExists(candidates, programFiles / "Go" / "bin", "go.exe", ToolchainKind::Go,
                    "programfiles");
        addIfExists(candidates, programFiles / "Lua" / "bin", "lua.exe", ToolchainKind::Lua,
                    "programfiles");
        addIfExists(candidates, programFiles / "lua-language-server", "lua-language-server.exe",
                    ToolchainKind::LuaLanguageServer, "programfiles");
        // Java installations: <ProgramFiles>\Java\jdk-21\bin\javac.exe
        for (const fs::path& directory : probe::listSubdirectories(programFiles / "Java")) {
            addIfExists(candidates, directory / "bin", "javac.exe", ToolchainKind::Javac,
                        "programfiles");
        }
        for (const fs::path& vendor : {programFiles / "Eclipse Adoptium",
                                       programFiles / "Microsoft" / "jdk",
                                       programFiles / "Amazon Corretto"}) {
            for (const fs::path& directory : probe::listSubdirectories(vendor)) {
                addIfExists(candidates, directory / "bin", "javac.exe", ToolchainKind::Javac,
                            "programfiles");
            }
        }
        // Python installations under Program Files.
        for (const fs::path& directory : probe::listSubdirectories(programFiles)) {
            if (probe::containsAsciiI(path::PathToUtf8(directory.filename()), "python")) {
                addIfExists(candidates, directory, "python.exe", ToolchainKind::Python,
                            "programfiles");
            }
        }
    }
    const std::string systemRoot = systemRootString();
    if (!systemRoot.empty()) {
        const fs::path dotnetMsBuild = fs::path(probe::widen(systemRoot)) /
                                       "Microsoft.NET" / "Framework64" / "v4.0.30319";
        addIfExists(candidates, dotnetMsBuild, "MSBuild.exe", ToolchainKind::MSBuild, "system");
    }
    for (const fs::path& profile : userRoots()) {
        addIfExists(candidates, profile / ".cargo" / "bin", "rustc.exe", ToolchainKind::Rustc,
                    "path");
        addIfExists(candidates, profile / ".cargo" / "bin", "cargo.exe", ToolchainKind::Cargo,
                    "path");
        addIfExists(candidates, profile / "go" / "bin", "go.exe", ToolchainKind::Go, "path");
        addIfExists(candidates, profile / "scoop" / "apps" / "cmake" / "current" / "bin",
                    "cmake.exe", ToolchainKind::CMake, "path");
        addIfExists(candidates, profile / "scoop" / "apps" / "ninja" / "current", "ninja.exe",
                    ToolchainKind::Ninja, "path");
        for (const fs::path& directory : probe::listSubdirectories(profile / "Programs" / "Python")) {
            addIfExists(candidates, directory, "python.exe", ToolchainKind::Python, "path");
        }
        addIfExists(candidates, profile / "Programs" / "lua-language-server" / "bin",
                    "lua-language-server.exe", ToolchainKind::LuaLanguageServer, "path");
    }
}

void collectFromPath(std::vector<ToolCandidate>* candidates) {
    struct Mapping {
        const char* fileName;
        ToolchainKind kind;
    };
    constexpr Mapping kMappings[] = {
        {"cmake.exe", ToolchainKind::CMake},
        {"ninja.exe", ToolchainKind::Ninja},
        {"lua.exe", ToolchainKind::Lua},
        {"luajit.exe", ToolchainKind::LuaJit},
        {"luac.exe", ToolchainKind::Luac},
        {"luarocks.exe", ToolchainKind::LuaRocks},
        {"lua-language-server.exe", ToolchainKind::LuaLanguageServer},
        {"ccache.exe", ToolchainKind::Ccache},
        {"sccache.exe", ToolchainKind::Sccache},
        {"lld-link.exe", ToolchainKind::LldLink},
        {"rustc.exe", ToolchainKind::Rustc},
        {"cargo.exe", ToolchainKind::Cargo},
        {"go.exe", ToolchainKind::Go},
        {"dotnet.exe", ToolchainKind::Dotnet},
        {"node.exe", ToolchainKind::Node},
        {"javac.exe", ToolchainKind::Javac},
        {"python.exe", ToolchainKind::Python},
        {"python3.exe", ToolchainKind::Python},
    };
    for (const fs::path& directory : probe::pathDirectoriesFromEnvironment()) {
        for (const Mapping& mapping : kMappings) {
            addIfExists(candidates, directory, mapping.fileName, mapping.kind, "path");
        }
    }
}

std::string displayName(ToolchainKind kind) {
    switch (kind) {
        case ToolchainKind::CMake:
            return "CMake";
        case ToolchainKind::Ninja:
            return "Ninja";
        case ToolchainKind::MSBuild:
            return "MSBuild";
        case ToolchainKind::Lua:
            return "Lua";
        case ToolchainKind::LuaJit:
            return "LuaJIT";
        case ToolchainKind::Luac:
            return "luac";
        case ToolchainKind::LuaRocks:
            return "LuaRocks";
        case ToolchainKind::LuaLanguageServer:
            return "lua-language-server";
        case ToolchainKind::Clangd:
            return "clangd";
        case ToolchainKind::Ccache:
            return "ccache";
        case ToolchainKind::Sccache:
            return "sccache";
        case ToolchainKind::LldLink:
            return "lld-link";
        case ToolchainKind::Rustc:
            return "rustc";
        case ToolchainKind::Cargo:
            return "cargo";
        case ToolchainKind::Go:
            return "go";
        case ToolchainKind::Dotnet:
            return "dotnet";
        case ToolchainKind::Node:
            return "Node.js";
        case ToolchainKind::Javac:
            return "javac";
        case ToolchainKind::Python:
            return "Python";
        case ToolchainKind::Make:
            return "Make";
        default:
            return ToString(kind);
    }
}

std::vector<std::string> probeArguments(ToolchainKind kind) {
    switch (kind) {
        case ToolchainKind::CMake:
            return {"--version"};
        case ToolchainKind::Ninja:
            return {"--version"};
        case ToolchainKind::MSBuild:
            return {"-version", "-nologo"};
        case ToolchainKind::Lua:
        case ToolchainKind::LuaJit:
        case ToolchainKind::Luac:
            return {"-v"};
        case ToolchainKind::LuaRocks:
            return {"--version"};
        case ToolchainKind::LuaLanguageServer:
            return {"--version"};
        case ToolchainKind::Ccache:
        case ToolchainKind::Sccache:
        case ToolchainKind::LldLink:
            return {"--version"};
        case ToolchainKind::Rustc:
        case ToolchainKind::Cargo:
            return {"--version"};
        case ToolchainKind::Go:
            return {"version"};
        case ToolchainKind::Dotnet:
            return {"--version"};
        case ToolchainKind::Node:
            return {"--version"};
        case ToolchainKind::Javac:
            return {"-version"};
        case ToolchainKind::Python:
            return {"--version"};
        default:
            return {};
    }
}

std::string extractToolVersion(ToolchainKind kind, std::string_view output) {
    if (kind == ToolchainKind::MSBuild) {
        return probe::lastVersionInText(output);
    }
    if (kind == ToolchainKind::Go) {
        const std::size_t position = output.find("go version go");
        if (position != std::string_view::npos) {
            return probe::extractVersion(output.substr(position + 11));
        }
    }
    std::string_view text = output;
    // "v22.11.0" -> "22.11.0"
    if (text.size() >= 2 && (text[0] == 'v' || text[0] == 'V') &&
        text[1] >= '0' && text[1] <= '9') {
        text.remove_prefix(1);
    }
    std::string version = probe::extractVersion(text);
    if (version.empty()) {
        const std::string first = probe::firstLine(output);
        version = probe::extractVersion(first);
    }
    return version;
}

TargetArch targetArchFromPe(probe::PeArch arch) {
    switch (arch) {
        case probe::PeArch::X86:
            return TargetArch::X86;
        case probe::PeArch::X64:
            return TargetArch::X64;
        case probe::PeArch::Arm64:
            return TargetArch::Arm64;
        case probe::PeArch::Unknown:
            break;
    }
    return TargetArch::Unknown;
}

std::optional<ToolchainInfo> probeTool(const ToolCandidate& candidate,
                                       const ToolchainTrustPolicy& policy,
                                       const AppPaths& paths,
                                       const std::vector<fs::path>& officialRoots) {
    const TrustVerdict verdict =
        classifyOfficialCandidate(policy, candidate.executable, officialRoots);
    if (!verdict.autoProbeAllowed) {
        return std::nullopt;
    }
    const std::vector<std::string> arguments = probeArguments(candidate.kind);
    if (arguments.empty()) {
        return std::nullopt;
    }
    const probe::ProbeRunResult run =
        probe::runReadOnlyProbe(paths, candidate.executable, arguments, limits::kProbeTimeoutMs);
    if (!run.started) {
        return std::nullopt;
    }
    std::string version = extractToolVersion(candidate.kind, run.output);
    if (version.empty() && run.output.empty()) {
        // Some tools print the version to stderr only; re-run once only when the
        // first probe produced no text at all.
        const probe::ProbeRunResult retry = probe::runReadOnlyProbe(
            paths, candidate.executable, {"--version"}, limits::kProbeTimeoutMs);
        version = extractToolVersion(candidate.kind, retry.output);
    }
    if (version.empty()) {
        return std::nullopt;
    }
    const fs::path binDirectory = candidate.executable.parent_path();
    const fs::path root = binDirectory.parent_path();
    ToolchainInfo info;
    info.kind = candidate.kind;
    info.family = CompilerFamily::None;
    info.trust = verdict.level;
    info.trustReason = verdict.reason;
    info.version = version;
    info.arch = targetArchFromPe(probe::detectPeArch(candidate.executable));
    info.root = root;
    info.binDirectory = binDirectory;
    info.tools[candidate.kind] = candidate.executable;
    info.standardVersion = version;
    info.installSource = candidate.installSource;
    info.fingerprint = probe::computeFingerprint(candidate.executable);
    info.id = ToString(candidate.kind) + std::string("-") + version + "-" + ToString(info.arch) +
              "-" + probe::hex64(probe::fnv1a64(probe::absolutePathString(binDirectory)));
    info.name = displayName(candidate.kind) + " " + version;
    info.valid = true;
    switch (candidate.kind) {
        case ToolchainKind::Lua:
        case ToolchainKind::LuaJit:
        case ToolchainKind::LuaRocks:
        case ToolchainKind::LuaLanguageServer: {
            info.family = CompilerFamily::Lua;
            const std::vector<long long> components = probe::parseVersionComponents(version);
            if (components.size() >= 2) {
                info.standardVersion = std::to_string(components[0]) + "." +
                                       std::to_string(components[1]);
            }
            if (probe::directoryExists(root / "include")) {
                info.includeDirectories.push_back(root / "include");
            }
            if (probe::directoryExists(root / "lib")) {
                info.libraryDirectories.push_back(root / "lib");
            }
            break;
        }
        case ToolchainKind::Python:
        case ToolchainKind::Node:
        case ToolchainKind::Dotnet:
        case ToolchainKind::Javac:
        case ToolchainKind::Go: {
            const std::vector<long long> components = probe::parseVersionComponents(version);
            if (components.size() >= 2) {
                info.standardVersion = std::to_string(components[0]) + "." +
                                       std::to_string(components[1]);
            }
            break;
        }
        default:
            break;
    }
    return info;
}

}  // namespace

void ToolchainProber::probeBuildTools(std::vector<ToolchainInfo>* out,
                                      std::vector<std::string>* warnings,
                                      const ToolchainTrustPolicy& policy,
                                      const AppPaths& paths) {
    const std::vector<VsInstance> instances = discoverVsInstances(paths, &policy);
    const std::optional<WindowsSdkLayout> sdk = findWindowsSdk(paths);
    const std::vector<fs::path> officialRoots = officialInstallRoots(instances, sdk);
    std::vector<ToolCandidate> candidates;
    collectFromVsInstances(&candidates, instances);
    collectWellKnownLocations(&candidates);
    collectFromPath(&candidates);
    if (candidates.empty()) {
        if (warnings != nullptr) {
            warnings->push_back("未发现构建工具 / Lua / 其它运行时候选位置");
        }
        return;
    }
    std::vector<ToolCandidate> unique;
    unique.reserve(candidates.size());
    for (const ToolCandidate& candidate : candidates) {
        bool duplicate = false;
        for (const ToolCandidate& existing : unique) {
            if (existing.kind == candidate.kind &&
                probe::pathEqualsI(existing.executable, candidate.executable)) {
                duplicate = true;
                break;
            }
        }
        if (!duplicate) {
            unique.push_back(candidate);
        }
    }
    if (unique.size() > 48) {
        unique.resize(48);
    }
    const std::vector<std::optional<ToolchainInfo>> results =
        probe::parallelMap(unique, 8,
                           [&policy, &paths, &officialRoots](const ToolCandidate& candidate) {
                               return probeTool(candidate, policy, paths, officialRoots);
                           });
    bool found = false;
    for (const std::optional<ToolchainInfo>& result : results) {
        if (result.has_value()) {
            found = true;
            if (out != nullptr) {
                out->push_back(*result);
            }
        }
    }
    if (!found && warnings != nullptr) {
        warnings->push_back("构建工具候选探测无有效结果");
    }
}

}  // namespace npide
