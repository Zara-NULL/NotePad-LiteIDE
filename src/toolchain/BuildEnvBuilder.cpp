// SPDX-License-Identifier: MIT
// In-memory build environment synthesis (FR-24 / NFR-04 / CON-06).
//
// SECURITY NOTE (SB-C05 has priority over the SB-C03 sketch): the environment
// is NEVER captured by spawning cmd.exe / powershell.exe on vcvars64.bat. The
// PATH / INCLUDE / LIB / LIBPATH set that vcvars would produce is synthesized
// directly from the already-probed VS + Windows SDK layout, which is read-only,
// cannot execute workspace scripts and is significantly faster. The resulting
// block is equivalent for cl.exe / link.exe / ninja / cmake invocations.
#include "core/ConfigStore.hpp"  // must precede BuildEnvBuilder.hpp (AppPaths is a member)
#include "toolchain/BuildEnvBuilder.hpp"

#include <windows.h>

#include <algorithm>
#include <chrono>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "core/ConfigStore.hpp"
#include "platform/AtomicFileWriter.hpp"
#include "platform/ProcessRunner.hpp"
#include "toolchain/MsvcProber.hpp"
#include "toolchain/ProbeUtil.hpp"

namespace npide {

namespace {

namespace fs = std::filesystem;

std::vector<std::pair<std::string, std::string>> toSortedVector(
    const std::map<std::string, std::string>& values) {
    std::vector<std::pair<std::string, std::string>> sorted;
    sorted.reserve(values.size());
    for (const auto& [key, value] : values) {
        sorted.emplace_back(key, value);
    }
    std::sort(sorted.begin(), sorted.end(),
              [](const auto& a, const auto& b) { return probe::lowerAscii(a.first) < probe::lowerAscii(b.first); });
    return sorted;
}

std::string joinDirectories(const std::vector<fs::path>& directories) {
    std::string joined;
    for (const fs::path& directory : directories) {
        if (directory.empty()) {
            continue;
        }
        if (!joined.empty()) {
            joined.push_back(';');
        }
        joined += probe::narrow(directory.wstring());
    }
    return joined;
}

std::string joinPathStrings(const std::vector<std::string>& directories) {
    std::string joined;
    for (const std::string& directory : directories) {
        if (directory.empty()) {
            continue;
        }
        if (!joined.empty()) {
            joined.push_back(';');
        }
        joined += directory;
    }
    return joined;
}

std::string withTrailingSeparator(const fs::path& directory) {
    std::string text = probe::narrow(directory.wstring());
    if (text.empty()) {
        return text;
    }
    if (text.back() != '\\' && text.back() != '/') {
        text.push_back('\\');
    }
    return text;
}

void put(std::map<std::string, std::string>* map, std::string key, std::string value) {
    if (!value.empty()) {
        (*map)[std::move(key)] = std::move(value);
    }
}

std::map<std::string, std::string> baseEnvironmentMap() {
    std::map<std::string, std::string> environment;
    for (const auto& [key, value] : BuildEnvBuilder::minimalBaseEnvironment()) {
        environment[key] = value;
    }
    return environment;
}

void prependPath(std::map<std::string, std::string>* environment,
                 const std::vector<fs::path>& directories) {
    std::vector<std::string> entries;
    for (const fs::path& directory : directories) {
        if (!directory.empty() && probe::directoryExists(directory)) {
            entries.push_back(probe::narrow(directory.wstring()));
        }
    }
    const auto existing = environment->find("PATH");
    if (existing != environment->end() && !existing->second.empty()) {
        entries.push_back(existing->second);
    }
    put(environment, "PATH", joinPathStrings(entries));
}

// Extracts <KitsRoot>\Include\<version> information from a probed include path.
struct SdkInfo {
    fs::path kitsRoot;
    std::string version;
    bool ok = false;
};

SdkInfo sdkInfoFromIncludeDirectories(const std::vector<fs::path>& includeDirectories) {
    SdkInfo info;
    for (const fs::path& directory : includeDirectories) {
        const std::string text = probe::narrow(directory.wstring());
        const std::string lowered = probe::lowerAscii(text);
        const std::size_t position = lowered.find("\\include\\");
        if (position == std::string::npos) {
            continue;
        }
        const std::string rootText = text.substr(0, position);
        const std::string remainder = text.substr(position + 9);
        const std::size_t separator = remainder.find_first_of("\\/");
        if (separator == std::string::npos || separator == 0) {
            continue;
        }
        const std::string versionText = remainder.substr(0, separator);
        if (versionText.rfind("10.", 0) != 0) {
            continue;
        }
        info.kitsRoot = fs::path(probe::widen(rootText));
        info.version = versionText;
        info.ok = true;
        return info;
    }
    return info;
}

std::string targetArchDirectory(TargetArch arch) {
    switch (arch) {
        case TargetArch::X86:
            return "x86";
        case TargetArch::X64:
            return "x64";
        case TargetArch::Arm64:
            return "arm64";
        case TargetArch::Unknown:
            break;
    }
    return "x64";
}

std::string hostArchDirectory(const fs::path& binDirectory) {
    const std::string lowered = probe::lowerAscii(probe::narrow(binDirectory.wstring()));
    if (lowered.find("\\hostarm64\\") != std::string::npos) {
        return "arm64";
    }
    if (lowered.find("\\hostx86\\") != std::string::npos) {
        return "x86";
    }
    return "x64";
}

std::map<std::string, std::string> synthesizeMsvcEnvironment(const ToolchainInfo& toolchain,
                                                             std::string* error) {
    std::map<std::string, std::string> environment = baseEnvironmentMap();
    const fs::path toolsDirectory = msvcToolsDirectoryFor(toolchain.binDirectory);
    if (toolsDirectory.empty()) {
        if (error != nullptr) {
            *error = "无法从 cl.exe 路径定位 MSVC 工具集目录";
        }
        return {};
    }
    const std::string targetDirectory = targetArchDirectory(toolchain.arch);
    const fs::path vcInstallDirectory = toolchain.root / "VC";
    const fs::path vcInclude = toolsDirectory / "include";
    const fs::path vcLib = toolsDirectory / "lib" / probe::widen(targetDirectory);
    std::vector<fs::path> includeDirectories;
    if (probe::directoryExists(vcInclude)) {
        includeDirectories.push_back(vcInclude);
    }
    std::vector<fs::path> libraryDirectories;
    if (probe::directoryExists(vcLib)) {
        libraryDirectories.push_back(vcLib);
    }
    const SdkInfo sdk = sdkInfoFromIncludeDirectories(toolchain.includeDirectories);
    if (sdk.ok) {
        const fs::path includeRoot = sdk.kitsRoot / "Include" / probe::widen(sdk.version);
        for (const char* component : {"ucrt", "um", "shared", "winrt"}) {
            const fs::path candidate = includeRoot / probe::widen(component);
            if (probe::directoryExists(candidate)) {
                includeDirectories.push_back(candidate);
            }
        }
        const fs::path libRoot = sdk.kitsRoot / "Lib" / probe::widen(sdk.version);
        for (const char* component : {"ucrt", "um"}) {
            const fs::path candidate =
                libRoot / probe::widen(component) / probe::widen(targetDirectory);
            if (probe::directoryExists(candidate)) {
                libraryDirectories.push_back(candidate);
            }
        }
    }
    std::vector<fs::path> pathDirectories;
    pathDirectories.push_back(toolchain.binDirectory);
    if (sdk.ok) {
        pathDirectories.push_back(sdk.kitsRoot / "bin" / probe::widen(sdk.version) /
                                  probe::widen(targetDirectory));
    }
    const fs::path vsCmakeExtension = toolchain.root / "Common7" / "IDE" / "CommonExtensions" /
                                      "Microsoft" / "CMake";
    pathDirectories.push_back(vsCmakeExtension / "CMake" / "bin");
    pathDirectories.push_back(vsCmakeExtension / "Ninja");
    pathDirectories.push_back(toolchain.root / "Common7" / "IDE");
    prependPath(&environment, pathDirectories);
    put(&environment, "INCLUDE", joinDirectories(includeDirectories));
    put(&environment, "LIB", joinDirectories(libraryDirectories));
    put(&environment, "LIBPATH", joinDirectories(libraryDirectories));
    put(&environment, "VCToolsInstallDir", withTrailingSeparator(toolsDirectory));
    put(&environment, "VCINSTALLDIR", withTrailingSeparator(vcInstallDirectory));
    put(&environment, "VSINSTALLDIR", withTrailingSeparator(toolchain.root));
    put(&environment, "Platform", targetDirectory);
    put(&environment, "VSCMD_ARG_TGT_ARCH", targetDirectory);
    put(&environment, "VSCMD_ARG_HOST_ARCH", hostArchDirectory(toolchain.binDirectory));
    if (sdk.ok) {
        put(&environment, "WindowsSdkDir", withTrailingSeparator(sdk.kitsRoot));
        put(&environment, "WindowsSDKVersion", sdk.version + "\\");
        put(&environment, "UniversalCRTSdkDir", withTrailingSeparator(sdk.kitsRoot));
        put(&environment, "UCRTVersion", sdk.version);
    }
    return environment;
}

std::map<std::string, std::string> synthesizeGenericEnvironment(const ToolchainInfo& toolchain) {
    std::map<std::string, std::string> environment = baseEnvironmentMap();
    std::vector<fs::path> pathDirectories;
    pathDirectories.push_back(toolchain.binDirectory);
    prependPath(&environment, pathDirectories);
    put(&environment, "INCLUDE", joinDirectories(toolchain.includeDirectories));
    put(&environment, "LIB", joinDirectories(toolchain.libraryDirectories));
    put(&environment, "LIBPATH", joinDirectories(toolchain.libPathDirectories));
    return environment;
}

std::vector<fs::path> splitDirectories(const std::optional<std::string>& value) {
    std::vector<fs::path> directories;
    if (!value.has_value()) {
        return directories;
    }
    std::string_view text(*value);
    std::size_t begin = 0;
    while (begin <= text.size()) {
        std::size_t end = text.find(';', begin);
        if (end == std::string_view::npos) {
            end = text.size();
        }
        const std::string entry = probe::trimCopy(text.substr(begin, end - begin));
        if (!entry.empty()) {
            directories.push_back(fs::path(probe::widen(entry)));
        }
        begin = end + 1;
    }
    return directories;
}

bool cachedIncludesStillExist(const std::map<std::string, std::string>& environment) {
    const auto it = environment.find("INCLUDE");
    if (it == environment.end() || it->second.empty()) {
        return true;
    }
    const std::vector<fs::path> directories = splitDirectories(std::optional<std::string>(it->second));
    for (const fs::path& directory : directories) {
        if (!probe::directoryExists(directory)) {
            return false;
        }
    }
    return true;
}

}  // namespace

BuildEnvBuilder::BuildEnvBuilder(AppPaths paths, ToolchainCache& cache)
    : paths_(std::move(paths)), cache_(cache) {}

std::vector<std::pair<std::string, std::string>> BuildEnvBuilder::minimalBaseEnvironment() {
    std::vector<std::pair<std::string, std::string>> variables;
    for (const char* name : {"SystemRoot", "SystemDrive", "TEMP", "TMP", "USERPROFILE", "APPDATA",
                             "LOCALAPPDATA", "USERNAME", "USERDOMAIN", "COMPUTERNAME",
                             "NUMBER_OF_PROCESSORS", "PROCESSOR_ARCHITECTURE", "PROCESSOR_ARCHITEW6432",
                             "PATHEXT", "ProgramData", "ProgramFiles", "ProgramFiles(x86)",
                             "HOMEDRIVE", "HOMEPATH"}) {
        const std::optional<std::string> value = probe::environmentVariable(name);
        if (value.has_value() && !value->empty()) {
            variables.emplace_back(name, *value);
        }
    }
    std::string systemRoot;
    if (const std::optional<std::string> value = probe::environmentVariable("SystemRoot");
        value.has_value()) {
        systemRoot = *value;
    }
    std::vector<std::string> pathEntries;
    if (!systemRoot.empty()) {
        pathEntries.push_back(systemRoot + "\\system32");
        pathEntries.push_back(systemRoot);
        pathEntries.push_back(systemRoot + "\\System32\\Wbem");
        pathEntries.push_back(systemRoot + "\\System32\\WindowsPowerShell\\v1.0");
    }
    variables.emplace_back("PATH", joinPathStrings(pathEntries));
    return variables;
}

std::map<std::string, std::string> BuildEnvBuilder::sanitizeEnvironment(
    std::map<std::string, std::string> environment) {
    const char* const kPollution[] = {"__COMPAT_LAYER", "CL", "_CL_", "LINK", "_LINK_",
                                      "PROMPT",        "__VSCMD_PREINIT_PATH", "VSCMD_VER",
                                      "VSCMD_ARG_app_plural"};
    for (const char* polluted : kPollution) {
        for (auto iterator = environment.begin(); iterator != environment.end();) {
            if (probe::equalsAsciiI(iterator->first, polluted)) {
                iterator = environment.erase(iterator);
            } else {
                ++iterator;
            }
        }
    }
    return environment;
}

std::optional<std::map<std::string, std::string>> BuildEnvBuilder::captureMsvcEnvironment(
    const ToolchainInfo& toolchain, std::string* error) {
    const std::map<std::string, std::string> environment =
        synthesizeMsvcEnvironment(toolchain, error);
    if (environment.empty()) {
        return std::nullopt;
    }
    return sanitizeEnvironment(environment);
}

bool BuildEnvBuilder::environmentCacheValid(const ToolchainInfo& toolchain) const {
    if (toolchain.fingerprint.empty() || toolchain.id.empty()) {
        return false;
    }
    const std::optional<std::map<std::string, std::string>> cached =
        cache_.loadEnvironmentSnapshot(toolchain.id, toolchain.fingerprint);
    return cached.has_value();
}

BuildEnvironment BuildEnvBuilder::build(const ToolchainInfo& toolchain, bool allowCapture,
                                       std::string* error) {
    const auto began = std::chrono::steady_clock::now();
    BuildEnvironment environment;
    environment.toolchainId = toolchain.id;
    const bool msvcFamily = toolchain.kind == ToolchainKind::Msvc ||
                            toolchain.family == CompilerFamily::Msvc;
    if (toolchain.id.empty() || (!msvcFamily && toolchain.binDirectory.empty())) {
        if (error != nullptr) {
            *error = "工具链信息不完整，无法构造构建环境";
        }
        return environment;
    }
    std::map<std::string, std::string> variables;
    if (msvcFamily) {
        bool loaded = false;
        if (const std::optional<std::map<std::string, std::string>> cached =
                cache_.loadEnvironmentSnapshot(toolchain.id, toolchain.fingerprint);
            cached.has_value() && cachedIncludesStillExist(*cached)) {
            variables = *cached;
            environment.fromCache = true;
            loaded = true;
        }
        if (!loaded) {
            std::string synthesisError;
            variables = synthesizeMsvcEnvironment(toolchain, &synthesisError);
            if (variables.empty()) {
                if (error != nullptr) {
                    *error = synthesisError.empty() ? "MSVC 环境合成失败" : synthesisError;
                }
                return environment;
            }
            if (allowCapture) {
                std::string saveError;
                if (!cache_.saveEnvironmentSnapshot(toolchain.id, variables, toolchain.fingerprint,
                                                   &saveError)) {
                    if (error != nullptr) {
                        *error = "环境快照写入失败: " + saveError;
                    }
                }
            }
        }
    } else {
        variables = synthesizeGenericEnvironment(toolchain);
    }
    variables = sanitizeEnvironment(std::move(variables));
    // Keep compiler scratch files inside the isolated build cache (FR-27) and
    // never inherit an unusable TEMP (sandbox / SYSTEM account / POSIX shell).
    const fs::path buildTemp = paths_.buildCacheDir.empty()
                                   ? paths_.cacheDir / L"tmp"
                                   : paths_.buildCacheDir / L"tmp";
    std::string directoryError;
    if (!buildTemp.empty() && ensureDirectory(buildTemp, &directoryError)) {
        put(&variables, "TEMP", probe::narrow(buildTemp.wstring()));
        put(&variables, "TMP", probe::narrow(buildTemp.wstring()));
    }
    environment.variables = toSortedVector(variables);
    const auto includeIt = variables.find("INCLUDE");
    if (includeIt != variables.end()) {
        environment.includeDirectories = splitDirectories(std::optional<std::string>(includeIt->second));
    } else {
        environment.includeDirectories = toolchain.includeDirectories;
    }
    environment.workingDirectory = probe::narrow(paths_.buildCacheDir.wstring());
    const auto finished = std::chrono::steady_clock::now();
    environment.loadMicroseconds = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(finished - began).count());
    return environment;
}

std::vector<wchar_t> BuildEnvironment::nativeBlock() const {
    std::vector<wchar_t> block = buildEnvironmentBlock(variables);
    // Defensive: CreateProcessW requires a double-NUL terminated block.
    if (block.size() < 2 || block[block.size() - 1] != L'\0' ||
        block[block.size() - 2] != L'\0') {
        if (!block.empty() && block.back() != L'\0') {
            block.push_back(L'\0');
        }
        block.push_back(L'\0');
    }
    return block;
}

std::optional<std::string> BuildEnvironment::get(std::string_view key) const {
    for (const auto& [name, value] : variables) {
        if (probe::equalsAsciiI(name, key)) {
            return value;
        }
    }
    return std::nullopt;
}

}  // namespace npide
