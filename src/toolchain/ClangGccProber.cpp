// SPDX-License-Identifier: MIT
// Clang / LLVM and MinGW-w64 / GCC discovery (FR-23 / W5.2 / SB-C01 / SB-C02).
// Only fixed trusted install roots, the read-only registry and the sanitized
// PATH are inspected; every candidate is classified by the trust policy before
// a single read-only probe (--version / -dumpversion / -dumpmachine) is run.
#include <windows.h>

#include <algorithm>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "core/ConfigStore.hpp"
#include "core/PathUtil.hpp"
#include "platform/KnownFolders.hpp"
#include "platform/RegistryQuery.hpp"
#include "security/Limits.hpp"
#include "toolchain/MsvcProber.hpp"
#include "toolchain/ProbeUtil.hpp"
#include "toolchain/ToolchainProber.hpp"

namespace npide {

namespace {

namespace fs = std::filesystem;

struct Candidate {
    fs::path executable;
    ToolchainKind kind = ToolchainKind::Clang;
    std::string installSource;
};

void appendIfExecutable(std::vector<Candidate>* candidates, const fs::path& directory,
                        std::string_view fileName, ToolchainKind kind,
                        std::string_view source) {
    if (!probe::directoryExists(directory)) {
        return;
    }
    const std::optional<fs::path> file = probe::childFile(directory, fileName);
    if (!file.has_value()) {
        return;
    }
    candidates->push_back(Candidate{*file, kind, std::string(source)});
}

void appendCompilerSet(std::vector<Candidate>* candidates, const fs::path& directory,
                       std::string_view source) {
    if (!probe::directoryExists(directory)) {
        return;
    }
    appendIfExecutable(candidates, directory, "clang++.exe", ToolchainKind::Clang, source);
    appendIfExecutable(candidates, directory, "clang.exe", ToolchainKind::Clang, source);
    appendIfExecutable(candidates, directory, "clang-cl.exe", ToolchainKind::ClangCl, source);
    const std::string directoryUtf8 = path::PathToUtf8(directory);
    const bool mingwLike = probe::containsAsciiI(directoryUtf8, "mingw") ||
                           probe::containsAsciiI(directoryUtf8, "msys") ||
                           probe::containsAsciiI(directoryUtf8, "tdm-gcc");
    appendIfExecutable(candidates, directory, "g++.exe",
                       mingwLike ? ToolchainKind::MinGw : ToolchainKind::Gcc, source);
    appendIfExecutable(candidates, directory, "gcc.exe",
                       mingwLike ? ToolchainKind::MinGw : ToolchainKind::Gcc, source);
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

std::vector<fs::path> userProfileRoots() {
    std::vector<fs::path> roots;
    if (const std::optional<std::string> profile = probe::environmentVariable("USERPROFILE");
        profile.has_value() && !profile->empty()) {
        roots.push_back(fs::path(probe::widen(*profile)));
    }
    if (const std::optional<std::string> localAppData = probe::environmentVariable("LOCALAPPDATA");
        localAppData.has_value() && !localAppData->empty()) {
        roots.push_back(fs::path(probe::widen(*localAppData)));
    }
    return roots;
}

void collectLlmvCandidates(std::vector<Candidate>* candidates) {
    for (const fs::path& programFiles : programFilesRoots()) {
        const fs::path llvmBin = programFiles / "LLVM" / "bin";
        appendCompilerSet(candidates, llvmBin, "programfiles");
        // Some distributions install under Program Files/LLVM/bin only; the
        // second pass covers <ProgramFiles>\LLVM-x.y\bin style layouts.
    }
    for (const fs::path& programFiles : programFilesRoots()) {
        for (const fs::path& directory : probe::listSubdirectories(programFiles)) {
            const std::string name = probe::lowerAscii(path::PathToUtf8(directory.filename()));
            if (name.rfind("llvm", 0) == 0) {
                appendCompilerSet(candidates, directory / "bin", "programfiles");
            }
        }
    }
}

void collectVsLlmvCandidates(std::vector<Candidate>* candidates,
                             const std::vector<VsInstance>& instances) {
    for (const VsInstance& instance : instances) {
        const fs::path llvmRoot = instance.installationPath / "VC" / "Tools" / "Llvm";
        appendCompilerSet(candidates, llvmRoot / "x64" / "bin", "vswhere");
        appendCompilerSet(candidates, llvmRoot / "ARM64" / "bin", "vswhere");
        appendCompilerSet(candidates, llvmRoot / "bin", "vswhere");
    }
}

void collectPathCandidates(std::vector<Candidate>* candidates) {
    for (const fs::path& directory : probe::pathDirectoriesFromEnvironment()) {
        appendCompilerSet(candidates, directory, "path");
    }
}

void collectMinGwCandidates(std::vector<Candidate>* candidates) {
    // Well-known fixed install layouts (never workspace / TEMP / Downloads).
    struct Layout {
        fs::path base;
        std::string_view source;
    };
    std::vector<Layout> layouts;
    for (const fs::path& programFiles : programFilesRoots()) {
        layouts.push_back({programFiles / "mingw-w64" / "mingw64" / "bin", "programfiles"});
        layouts.push_back({programFiles / "mingw-w64" / "x86_64-w64-mingw32" / "bin", "programfiles"});
        layouts.push_back({programFiles / "mingw64" / "bin", "programfiles"});
        layouts.push_back({programFiles / "mingw" / "bin", "programfiles"});
        layouts.push_back({programFiles / "MSYS2" / "mingw64" / "bin", "programfiles"});
        layouts.push_back({programFiles / "TDM-GCC-64" / "bin", "programfiles"});
    }
    for (const fs::path& profile : userProfileRoots()) {
        layouts.push_back({profile / "scoop" / "apps" / "mingw" / "current" / "bin", "path"});
        layouts.push_back({profile / "scoop" / "apps" / "gcc" / "current" / "bin", "path"});
        layouts.push_back({profile / "Programs" / "mingw64" / "bin", "path"});
        layouts.push_back({profile / "msys64" / "mingw64" / "bin", "path"});
    }
    layouts.push_back({fs::path(L"C:\\msys64\\mingw64\\bin"), "programfiles"});
    layouts.push_back({fs::path(L"C:\\msys64\\ucrt64\\bin"), "programfiles"});
    layouts.push_back({fs::path(L"C:\\msys64\\clang64\\bin"), "programfiles"});
    layouts.push_back({fs::path(L"C:\\msys64\\mingw32\\bin"), "programfiles"});
    layouts.push_back({fs::path(L"C:\\msys2\\mingw64\\bin"), "programfiles"});
    layouts.push_back({fs::path(L"C:\\mingw64\\bin"), "programfiles"});
    layouts.push_back({fs::path(L"C:\\mingw32\\bin"), "programfiles"});
    layouts.push_back({fs::path(L"C:\\TDM-GCC-64\\bin"), "programfiles"});
    layouts.push_back({fs::path(L"C:\\TDM-GCC-32\\bin"), "programfiles"});
    layouts.push_back({fs::path(L"C:\\w64devkit\\bin"), "programfiles"});
    for (const Layout& layout : layouts) {
        appendCompilerSet(candidates, layout.base, layout.source);
    }
    // Read-only registry scan of uninstall entries (MSYS2 / MinGW installers).
    for (void* rootKey : {reinterpret_cast<void*>(HKEY_LOCAL_MACHINE),
                          reinterpret_cast<void*>(HKEY_CURRENT_USER)}) {
        const std::wstring uninstallKey = L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Uninstall";
        for (const std::wstring& subKey : registry::enumSubKeys(rootKey, uninstallKey)) {
            const std::wstring fullKey = uninstallKey + L"\\" + subKey;
            const std::optional<std::string> displayName =
                registry::readString(rootKey, fullKey, L"DisplayName");
            if (!displayName.has_value()) {
                continue;
            }
            const std::string lowered = probe::lowerAscii(*displayName);
            const bool interesting = lowered.find("mingw") != std::string::npos ||
                                     lowered.find("msys2") != std::string::npos ||
                                     lowered.find("tdm-gcc") != std::string::npos ||
                                     lowered.find("gcc") != std::string::npos;
            if (!interesting) {
                continue;
            }
            const std::optional<std::string> installLocation =
                registry::readString(rootKey, fullKey, L"InstallLocation");
            if (!installLocation.has_value() || installLocation->empty()) {
                continue;
            }
            const fs::path base(probe::widen(*installLocation));
            for (const char* relative : {"mingw64\\bin", "ucrt64\\bin", "mingw32\\bin", "bin"}) {
                appendCompilerSet(candidates, base / probe::widen(relative), "registry");
            }
        }
    }
}

TargetArch archFromTriple(std::string_view triple) {
    const std::string lowered = probe::lowerAscii(triple);
    if (lowered.find("aarch64") != std::string::npos ||
        lowered.find("arm64") != std::string::npos) {
        return TargetArch::Arm64;
    }
    if (lowered.find("x86_64") != std::string::npos ||
        lowered.find("amd64") != std::string::npos) {
        return TargetArch::X64;
    }
    if (lowered.find("i386") != std::string::npos ||
        lowered.find("i586") != std::string::npos ||
        lowered.find("i686") != std::string::npos) {
        return TargetArch::X86;
    }
    return TargetArch::Unknown;
}

std::string extractClangVersion(std::string_view versionOutput) {
    auto position = versionOutput.find("clang version");
    if (position == std::string_view::npos) {
        position = versionOutput.find("LLVM version");
    }
    if (position != std::string_view::npos) {
        return probe::extractVersion(versionOutput.substr(position));
    }
    return probe::extractVersion(versionOutput);
}

std::string extractGccVersion(std::string_view versionOutput) {
    for (const char* marker : {"gcc (", "g++ (", "GCC) "}) {
        const auto position = versionOutput.find(marker);
        if (position != std::string_view::npos) {
            const std::string version = probe::extractVersion(versionOutput.substr(position));
            if (!version.empty()) {
                return version;
            }
        }
    }
    return probe::extractVersion(versionOutput);
}

void addExistingDirectory(std::vector<fs::path>* target, const fs::path& candidate) {
    if (target != nullptr && probe::directoryExists(candidate)) {
        target->push_back(candidate);
    }
}

std::optional<ToolchainInfo> probeCandidate(const Candidate& candidate,
                                            const ToolchainTrustPolicy& policy,
                                            const AppPaths& paths,
                                            const std::vector<fs::path>& officialRoots,
                                            std::string* warning) {
    const TrustVerdict verdict =
        classifyOfficialCandidate(policy, candidate.executable, officialRoots);
    if (!verdict.autoProbeAllowed) {
        if (warning != nullptr) {
            *warning = "编译器候选被信任策略拒绝: " +
                       probe::narrow(candidate.executable.wstring()) + " (" + verdict.reason + ")";
        }
        return std::nullopt;
    }
    const bool isClang = candidate.kind == ToolchainKind::Clang ||
                         candidate.kind == ToolchainKind::ClangCl;
    probe::ProbeRunResult versionRun;
    if (isClang) {
        versionRun = probe::runReadOnlyProbe(paths, candidate.executable, {"--version"},
                                             limits::kProbeTimeoutMs);
    } else {
        versionRun = probe::runReadOnlyProbe(paths, candidate.executable, {"-dumpversion"},
                                             limits::kProbeTimeoutMs);
        const std::string dumped = probe::trimCopy(versionRun.output);
        if (versionRun.ok && probe::parseVersionComponents(dumped).size() < 2) {
            const probe::ProbeRunResult verbose = probe::runReadOnlyProbe(
                paths, candidate.executable, {"--version"}, limits::kProbeTimeoutMs);
            if (verbose.ok) {
                versionRun = verbose;
            }
        }
    }
    if (!versionRun.ok && versionRun.output.empty()) {
        if (warning != nullptr) {
            *warning = "编译器版本探针失败: " +
                       probe::narrow(candidate.executable.wstring()) +
                       (versionRun.timedOut ? " (超时)" : "");
        }
        return std::nullopt;
    }
    std::string version = isClang ? extractClangVersion(versionRun.output)
                                  : extractGccVersion(versionRun.output);
    if (!isClang) {
        const std::string trimmed = probe::trimCopy(versionRun.output);
        if (probe::parseVersionComponents(trimmed).size() >= 2 && trimmed.size() <= 32) {
            version = trimmed;
        }
    }
    if (version.empty()) {
        if (!versionRun.output.empty()) {
            version = probe::extractVersion(versionRun.output);
        }
        if (version.empty()) {
            if (warning != nullptr) {
                *warning = "无法解析编译器版本: " +
                           probe::narrow(candidate.executable.wstring());
            }
            return std::nullopt;
        }
    }
    std::string triple;
    if (const probe::ProbeRunResult tripleRun = probe::runReadOnlyProbe(
            paths, candidate.executable, {"-dumpmachine"}, limits::kProbeTimeoutMs);
        tripleRun.ok) {
        triple = probe::trimCopy(tripleRun.output);
    }
    TargetArch arch = archFromTriple(triple);
    if (arch == TargetArch::Unknown) {
        arch = TargetArch::X64;  // Windows host default when the triple is absent.
    }
    const fs::path binDirectory = candidate.executable.parent_path();
    const fs::path root = binDirectory.parent_path();
    ToolchainInfo info;
    info.kind = candidate.kind;
    info.family = isClang ? CompilerFamily::Clang : CompilerFamily::Gcc;
    info.trust = verdict.level;
    info.trustReason = verdict.reason;
    info.version = version;
    info.arch = arch;
    info.root = root;
    info.binDirectory = binDirectory;
    info.tools[candidate.kind] = candidate.executable;
    if (const std::optional<fs::path> clangd = probe::childFile(binDirectory, "clangd.exe");
        clangd.has_value()) {
        info.tools[ToolchainKind::Clangd] = *clangd;
    }
    if (const std::optional<fs::path> lldLink = probe::childFile(binDirectory, "lld-link.exe");
        lldLink.has_value()) {
        info.tools[ToolchainKind::LldLink] = *lldLink;
    } else if (const std::optional<fs::path> lld = probe::childFile(binDirectory, "lld.exe");
               lld.has_value()) {
        info.tools[ToolchainKind::LldLink] = *lld;
    }
    if (isClang) {
        addExistingDirectory(&info.includeDirectories, root / "include");
        addExistingDirectory(&info.includeDirectories,
                             root / "lib" / "clang" / probe::widen(version) / "include");
        addExistingDirectory(&info.libraryDirectories, root / "lib");
    } else {
        addExistingDirectory(&info.includeDirectories, root / "include");
        addExistingDirectory(&info.libraryDirectories, root / "lib");
        if (!triple.empty()) {
            addExistingDirectory(&info.includeDirectories,
                                 root / probe::widen(triple) / "include");
            addExistingDirectory(&info.libraryDirectories,
                                 root / probe::widen(triple) / "lib");
            addExistingDirectory(&info.includeDirectories,
                                 root / "lib" / "gcc" / probe::widen(triple) /
                                     probe::widen(version) / "include");
        }
    }
    info.preprocessorDefines.push_back("_WIN32");
    if (arch != TargetArch::X86) {
        info.preprocessorDefines.push_back("_WIN64");
    }
    if (isClang) {
        info.preprocessorDefines.push_back("__clang__");
    }
    if (candidate.kind == ToolchainKind::MinGw) {
        info.preprocessorDefines.push_back(arch == TargetArch::X86 ? "__MINGW32__" : "__MINGW64__");
    }
    info.standardVersion = "c++20";
    info.installSource = candidate.installSource;
    info.fingerprint = probe::computeFingerprint(candidate.executable);
    info.id = ToString(candidate.kind) + std::string("-") + version + "-" + ToString(arch) + "-" +
              probe::hex64(probe::fnv1a64(probe::absolutePathString(binDirectory)));
    switch (candidate.kind) {
        case ToolchainKind::Clang:
            info.name = "Clang " + version + " " + ToString(arch);
            break;
        case ToolchainKind::ClangCl:
            info.name = "Clang-cl " + version + " " + ToString(arch);
            break;
        case ToolchainKind::MinGw:
            info.name = "MinGW-w64 GCC " + version + " " + ToString(arch);
            break;
        default:
            info.name = "GCC " + version + " " + ToString(arch);
            break;
    }
    if (!triple.empty()) {
        info.notes = "target: " + triple;
    }
    info.valid = true;
    return info;
}

}  // namespace

void ToolchainProber::probeClangAndGcc(std::vector<ToolchainInfo>* out,
                                       std::vector<std::string>* warnings,
                                       const ToolchainTrustPolicy& policy,
                                       const AppPaths& paths) {
    const std::vector<VsInstance> instances = discoverVsInstances(paths, &policy);
    const std::optional<WindowsSdkLayout> sdk = findWindowsSdk(paths);
    const std::vector<fs::path> officialRoots = officialInstallRoots(instances, sdk);
    std::vector<Candidate> candidates;
    collectLlmvCandidates(&candidates);
    collectVsLlmvCandidates(&candidates, instances);
    collectPathCandidates(&candidates);
    collectMinGwCandidates(&candidates);
    if (candidates.empty()) {
        if (warnings != nullptr) {
            warnings->push_back("未发现 Clang / GCC 候选安装位置");
        }
        return;
    }
    // De-duplicate by normalized executable path before probing.
    std::vector<Candidate> unique;
    unique.reserve(candidates.size());
    for (const Candidate& candidate : candidates) {
        bool duplicate = false;
        for (const Candidate& existing : unique) {
            if (probe::pathEqualsI(existing.executable, candidate.executable)) {
                duplicate = true;
                break;
            }
        }
        if (!duplicate) {
            unique.push_back(candidate);
        }
    }
    if (unique.size() > 24) {
        unique.resize(24);
    }
    const std::vector<std::optional<ToolchainInfo>> results =
        probe::parallelMap(unique, 6, [&policy, &paths, &officialRoots](const Candidate& candidate) {
            return probeCandidate(candidate, policy, paths, officialRoots, nullptr);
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
        warnings->push_back("已探测 Clang / GCC 候选，但无可用工具链");
    }
}

}  // namespace npide
