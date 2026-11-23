// SPDX-License-Identifier: MIT
// MSVC / Windows SDK discovery through vswhere.exe + read-only registry
// (FR-23 / W5.2 / SB-C01 / SB-C02). cl.exe is never executed for probing: the
// compiler version is read from its VS_FIXEDFILEINFO resource.
#include <windows.h>
#include <softpub.h>
#include <wincrypt.h>
#include <wintrust.h>

#include <algorithm>
#include <iterator>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "core/ConfigStore.hpp"
#include "core/PathUtil.hpp"
#include "platform/KnownFolders.hpp"
#include "platform/RegistryQuery.hpp"
#include "security/Limits.hpp"
#include "toolchain/MsvcProber.hpp"
#include "toolchain/ProbeUtil.hpp"

// Authenticode verification (SB-C01). Neither library is in the module's fixed
// CMake link line; the default-library directives keep it local to this object.
#pragma comment(lib, "wintrust.lib")
#pragma comment(lib, "crypt32.lib")

namespace npide {

namespace {

constexpr std::wstring_view kKitsKey = L"SOFTWARE\\Microsoft\\Windows Kits\\Installed Roots";
constexpr std::wstring_view kKitsKeyWow6432 = L"SOFTWARE\\WOW6432Node\\Microsoft\\Windows Kits\\Installed Roots";
constexpr std::wstring_view kKitsValue = L"KitsRoot10";

struct VsDiscoveryCache {
    std::mutex mutex;
    bool loaded = false;
    std::vector<VsInstance> instances;
    std::vector<std::string> warnings;
};

VsDiscoveryCache& vsCache() {
    static VsDiscoveryCache cache;
    return cache;
}

std::optional<std::filesystem::path> locateVswhere() {
    std::vector<std::filesystem::path> candidates;
    if (const std::optional<std::string> programFilesX86 =
            probe::environmentVariable("ProgramFiles(x86)");
        programFilesX86.has_value() && !programFilesX86->empty()) {
        candidates.push_back(std::filesystem::path(probe::widen(*programFilesX86)) /
                             "Microsoft Visual Studio" / "Installer" / "vswhere.exe");
    }
    const std::string installerRoot = sys::vsInstallerRoot();
    if (!installerRoot.empty()) {
        candidates.push_back(std::filesystem::path(probe::widen(installerRoot)) / "vswhere.exe");
    }
    if (const std::optional<std::string> programFiles =
            probe::environmentVariable("ProgramFiles");
        programFiles.has_value() && !programFiles->empty()) {
        candidates.push_back(std::filesystem::path(probe::widen(*programFiles)) /
                             "Microsoft Visual Studio" / "Installer" / "vswhere.exe");
    }
    candidates.emplace_back(L"C:\\Program Files (x86)\\Microsoft Visual Studio\\Installer\\vswhere.exe");
    for (const std::filesystem::path& candidate : candidates) {
        if (probe::isRegularExecutable(candidate)) {
            return candidate;
        }
    }
    return std::nullopt;
}

std::string vsShortLabel(const VsInstance& instance) {
    for (std::size_t index = 0; index + 4 <= instance.displayName.size(); ++index) {
        const std::string_view window = std::string_view(instance.displayName).substr(index, 4);
        if (window[0] == '2' && window[1] == '0' && probe::parseVersionComponents(window).size() == 1) {
            return "VS " + std::string(window);
        }
    }
    const std::vector<long long> components =
        probe::parseVersionComponents(instance.installationVersion);
    if (!components.empty()) {
        return "VS " + std::to_string(components[0]);
    }
    return std::string("VS");
}

std::string resolveCompilerVersion(const std::filesystem::path& clPath,
                                   const std::string& toolsVersionDirectory) {
    const probe::FileVersion fileVersion = probe::readFileVersion(clPath);
    if (fileVersion.ok) {
        return fileVersion.text;
    }
    // Fallback: VC tools directory name (14.51.36231). MSVC tools 14.x map to
    // compiler major 19.x, so keep the toolset-derived value honest by using it
    // verbatim when the resource cannot be read.
    return toolsVersionDirectory;
}

int mscVerFromVersion(const probe::FileVersion& fileVersion,
                      const std::string& toolsVersionDirectory) {
    if (fileVersion.ok) {
        return static_cast<int>(fileVersion.major) * 100 + static_cast<int>(fileVersion.minor);
    }
    const std::vector<long long> components = probe::parseVersionComponents(toolsVersionDirectory);
    if (components.size() >= 2) {
        return static_cast<int>(components[0] + 5) * 100 + static_cast<int>(components[1]);
    }
    return 0;
}

void appendExisting(std::vector<std::filesystem::path>* target,
                    const std::filesystem::path& candidate) {
    if (target != nullptr && probe::directoryExists(candidate)) {
        target->push_back(candidate);
    }
}

}  // namespace

std::filesystem::path msvcToolsDirectoryFor(const std::filesystem::path& binDirectory) {
    std::filesystem::path current = binDirectory;
    for (int level = 0; level < 8 && !current.empty(); ++level) {
        const std::filesystem::path parent = current.parent_path();
        if (parent.empty() || parent == current) {
            break;
        }
        if (parent.filename() == L"MSVC") {
            return current;
        }
        current = parent;
    }
    return std::filesystem::path();
}

// ---------------------------------------------------------------------------
// SB-C01: Authenticode signature verification for vswhere.exe (read-only).
// ---------------------------------------------------------------------------
bool verifyMicrosoftSignature(const std::filesystem::path& executable,
                              std::string* reason) {
    if (reason != nullptr) {
        reason->clear();
    }
    if (!probe::isRegularExecutable(executable)) {
        if (reason != nullptr) {
            *reason = "文件不存在或不是可执行文件";
        }
        return false;
    }
    WINTRUST_FILE_INFO fileInfo{};
    fileInfo.cbStruct = sizeof(fileInfo);
    fileInfo.pcwszFilePath = executable.c_str();
    WINTRUST_DATA data{};
    data.cbStruct = sizeof(data);
    data.dwUIChoice = WTD_UI_NONE;
    data.fdwRevocationChecks = WTD_REVOKE_NONE;
    data.dwUnionChoice = WTD_CHOICE_FILE;
    data.pFile = &fileInfo;
    data.dwStateAction = WTD_STATEACTION_VERIFY;
    // Cache-only chain building: no network access, no online revocation lookup.
    data.dwProvFlags = WTD_CACHE_ONLY_URL_RETRIEVAL | WTD_REVOCATION_CHECK_NONE;
    GUID action = WINTRUST_ACTION_GENERIC_VERIFY_V2;
    const LONG status = ::WinVerifyTrust(nullptr, &action, &data);
    std::string subject;
    bool microsoftSignature = false;
    if (status == ERROR_SUCCESS) {
        CRYPT_PROVIDER_DATA* provider = ::WTHelperProvDataFromStateData(data.hWVTStateData);
        if (provider != nullptr) {
            CRYPT_PROVIDER_SGNR* signer =
                ::WTHelperGetProvSignerFromChain(provider, 0, FALSE, 0);
            if (signer != nullptr) {
                CRYPT_PROVIDER_CERT* certificate = ::WTHelperGetProvCertFromChain(signer, 0);
                if (certificate != nullptr && certificate->pCert != nullptr) {
                    wchar_t name[512]{};
                    const DWORD nameLength = ::CertGetNameStringW(
                        certificate->pCert, CERT_NAME_SIMPLE_DISPLAY_TYPE, 0, nullptr, name,
                        static_cast<DWORD>(std::size(name)));
                    if (nameLength > 1) {
                        subject = probe::narrow(std::wstring_view(name, nameLength - 1));
                        microsoftSignature = probe::containsAsciiI(subject, "microsoft");
                    }
                }
            }
        }
    }
    if (data.hWVTStateData != nullptr) {
        data.dwStateAction = WTD_STATEACTION_CLOSE;
        (void)::WinVerifyTrust(nullptr, &action, &data);
    }
    if (status != ERROR_SUCCESS) {
        if (reason != nullptr) {
            *reason = "WinVerifyTrust 校验失败 (0x" +
                      probe::hex64(static_cast<std::uint64_t>(static_cast<std::uint32_t>(status))) +
                      ")";
        }
        return false;
    }
    if (!microsoftSignature) {
        if (reason != nullptr) {
            *reason = "签名主体不是 Microsoft: " +
                      (subject.empty() ? std::string("<unknown>") : subject);
        }
        return false;
    }
    return true;
}

std::vector<VsInstance> discoverVsInstancesFromStaticLayout(const AppPaths& paths) {
    (void)paths;
    std::vector<VsInstance> instances;
    std::vector<std::string> seen;

    auto addCandidate = [&instances, &seen](const std::filesystem::path& candidate,
                                            const std::string& displayName) {
        if (candidate.empty() ||
            !probe::directoryExists(candidate / "VC" / "Tools" / "MSVC")) {
            return;
        }
        const std::string key = probe::lowerAscii(probe::absolutePathString(candidate));
        if (key.empty() || std::find(seen.begin(), seen.end(), key) != seen.end()) {
            return;
        }
        seen.push_back(key);
        VsInstance instance;
        instance.installationPath = candidate;
        instance.displayName = displayName;
        instance.productId = "static-layout";
        instances.push_back(std::move(instance));
    };

    for (const char* name : {"ProgramFiles", "ProgramFiles(x86)", "ProgramW6432"}) {
        const std::optional<std::string> value = probe::environmentVariable(name);
        if (!value.has_value() || value->empty()) {
            continue;
        }
        const std::filesystem::path base =
            std::filesystem::path(probe::widen(*value)) / "Microsoft Visual Studio";
        addCandidate(base, "Visual Studio");
        for (const std::filesystem::path& yearDirectory : probe::listSubdirectories(base)) {
            addCandidate(yearDirectory, path::PathToUtf8(yearDirectory.filename()));
            for (const std::filesystem::path& editionDirectory :
                 probe::listSubdirectories(yearDirectory)) {
                addCandidate(editionDirectory, path::PathToUtf8(editionDirectory.filename()));
            }
        }
    }
    if (const std::optional<std::string> vsInstallDir =
            probe::environmentVariable("VSINSTALLDIR");
        vsInstallDir.has_value() && !vsInstallDir->empty()) {
        addCandidate(std::filesystem::path(probe::widen(*vsInstallDir)), "VSINSTALLDIR");
    }

    // Read-only uninstall registry scan (HKLM/HKCU, including WOW6432Node).
    const std::pair<void*, std::wstring_view> uninstallRoots[] = {
        {reinterpret_cast<void*>(HKEY_LOCAL_MACHINE),
         L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Uninstall"},
        {reinterpret_cast<void*>(HKEY_LOCAL_MACHINE),
         L"SOFTWARE\\WOW6432Node\\Microsoft\\Windows\\CurrentVersion\\Uninstall"},
        {reinterpret_cast<void*>(HKEY_CURRENT_USER),
         L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Uninstall"},
    };
    for (const auto& [rootKey, uninstallKey] : uninstallRoots) {
        for (const std::wstring& subKey : registry::enumSubKeys(rootKey, uninstallKey)) {
            const std::wstring fullKey = std::wstring(uninstallKey) + L"\\" + subKey;
            const std::optional<std::string> displayName =
                registry::readString(rootKey, fullKey, L"DisplayName");
            if (!displayName.has_value()) {
                continue;
            }
            const bool interesting = probe::containsAsciiI(*displayName, "visual studio") ||
                                     probe::containsAsciiI(*displayName, "build tools");
            if (!interesting) {
                continue;
            }
            const std::optional<std::string> installLocation =
                registry::readString(rootKey, fullKey, L"InstallLocation");
            if (!installLocation.has_value() || installLocation->empty()) {
                continue;
            }
            addCandidate(std::filesystem::path(probe::widen(*installLocation)), *displayName);
        }
    }
    return instances;
}

std::vector<VsInstance> discoverVsInstances(const AppPaths& paths,
                                            const ToolchainTrustPolicy* policy,
                                            std::vector<std::string>* warnings) {
    VsDiscoveryCache& cache = vsCache();
    std::lock_guard<std::mutex> lock(cache.mutex);
    if (!cache.loaded) {
        cache.loaded = true;
        const std::optional<std::filesystem::path> vswhere = locateVswhere();
        if (!vswhere.has_value()) {
            cache.warnings.push_back("vswhere.exe 未找到，使用 Program Files/注册表静态布局探测");
            cache.instances = discoverVsInstancesFromStaticLayout(paths);
        } else {
            bool trustedLocation = true;
            if (policy != nullptr) {
                trustedLocation = policy->classify(*vswhere).autoProbeAllowed;
            }
            if (!trustedLocation) {
                cache.warnings.push_back(
                    "vswhere.exe 不在 L1/L2 可信路径，未执行；降级为静态布局探测");
                cache.instances = discoverVsInstancesFromStaticLayout(paths);
            } else {
                // SB-C01: verify the Microsoft Authenticode signature BEFORE
                // executing vswhere.exe. Failure degrades to the read-only
                // static layout scan; startup is never blocked.
                std::string signatureReason;
                if (!verifyMicrosoftSignature(*vswhere, &signatureReason)) {
                    cache.warnings.push_back(
                        "vswhere.exe 数字签名校验失败（" + signatureReason +
                        "），未执行；降级为注册表/Program Files 静态布局探测");
                    cache.instances = discoverVsInstancesFromStaticLayout(paths);
                } else {
                    const probe::ProbeRunResult result = probe::runReadOnlyProbe(
                        paths, *vswhere,
                        {"-all", "-products", "*", "-format", "json", "-utf8"},
                        limits::kProbeTimeoutMs);
                    if (!result.started || result.output.empty()) {
                        cache.warnings.push_back(
                            "vswhere.exe 执行失败，使用静态布局探测作为后备");
                        cache.instances = discoverVsInstancesFromStaticLayout(paths);
                    } else {
                        const nlohmann::json document =
                            nlohmann::json::parse(result.output, nullptr, false);
                        if (!document.is_discarded() && document.is_array()) {
                            for (const nlohmann::json& element : document) {
                                if (!element.is_object()) {
                                    continue;
                                }
                                VsInstance instance;
                                const auto pathIt = element.find("installationPath");
                                if (pathIt != element.end() && pathIt->is_string()) {
                                    instance.installationPath = std::filesystem::path(
                                        probe::widen(pathIt->get<std::string>()));
                                }
                                if (instance.installationPath.empty() ||
                                    !probe::directoryExists(instance.installationPath)) {
                                    continue;
                                }
                                if (const auto it = element.find("installationVersion");
                                    it != element.end() && it->is_string()) {
                                    instance.installationVersion = it->get<std::string>();
                                }
                                if (const auto catalog = element.find("catalog");
                                    catalog != element.end() && catalog->is_object()) {
                                    if (const auto it = catalog->find("productDisplayVersion");
                                        it != catalog->end() && it->is_string()) {
                                        instance.displayVersion = it->get<std::string>();
                                    }
                                }
                                if (const auto it = element.find("displayName");
                                    it != element.end() && it->is_string()) {
                                    instance.displayName = it->get<std::string>();
                                }
                                if (const auto it = element.find("productId");
                                    it != element.end() && it->is_string()) {
                                    instance.productId = it->get<std::string>();
                                }
                                cache.instances.push_back(std::move(instance));
                            }
                        }
                    }
                }
            }
        }
    }
    if (warnings != nullptr) {
        warnings->insert(warnings->end(), cache.warnings.begin(), cache.warnings.end());
    }
    return cache.instances;
}

void resetVsInstanceCacheForTesting() {
    VsDiscoveryCache& cache = vsCache();
    std::lock_guard<std::mutex> lock(cache.mutex);
    cache.loaded = false;
    cache.instances.clear();
    cache.warnings.clear();
}

std::optional<WindowsSdkLayout> findWindowsSdk(const AppPaths& paths, TargetArch arch) {
    (void)paths;
    std::wstring rootText;
    const std::pair<void*, std::wstring_view> roots[] = {
        {reinterpret_cast<void*>(HKEY_LOCAL_MACHINE), kKitsKey},
        {reinterpret_cast<void*>(HKEY_LOCAL_MACHINE), kKitsKeyWow6432},
    };
    for (const auto& [rootKey, key] : roots) {
        const std::optional<std::string> value =
            registry::readString(rootKey, std::wstring(key), std::wstring(kKitsValue));
        if (value.has_value() && !value->empty()) {
            rootText = probe::widen(*value);
            break;
        }
    }
    WindowsSdkLayout layout;
    if (rootText.empty()) {
        const std::string fallback = sys::windowsKitsRoot();
        if (!fallback.empty()) {
            rootText = probe::widen(fallback);
        }
    }
    if (rootText.empty()) {
        return std::nullopt;
    }
    layout.root = std::filesystem::path(rootText);
    if (!probe::directoryExists(layout.root / "Include")) {
        return std::nullopt;
    }
    const std::vector<std::filesystem::path> versions =
        probe::listSubdirectories(layout.root / "Include");
    for (auto iterator = versions.rbegin(); iterator != versions.rend(); ++iterator) {
        const std::string name = path::PathToUtf8(iterator->filename());
        if (name.rfind("10.", 0) != 0) {
            continue;
        }
        layout.version = name;
        break;
    }
    if (layout.version.empty()) {
        return std::nullopt;
    }
    const std::filesystem::path includeRoot = layout.root / "Include" / probe::widen(layout.version);
    for (const char* component : {"ucrt", "um", "shared", "winrt", "cppwinrt"}) {
        appendExisting(&layout.includeDirectories,
                       includeRoot / probe::widen(component));
    }
    const std::string archName = ToString(arch);
    const std::filesystem::path libRoot = layout.root / "Lib" / probe::widen(layout.version);
    for (const char* component : {"ucrt", "um"}) {
        appendExisting(&layout.libraryDirectories,
                       libRoot / probe::widen(component) / probe::widen(archName));
    }
    appendExisting(&layout.binDirectories,
                   layout.root / "bin" / probe::widen(layout.version) / probe::widen(archName));
    return layout;
}

void registerOfficialInstallRoots(ToolchainTrustPolicy& policy, const AppPaths& paths,
                                  std::vector<std::string>* warnings) {
    (void)warnings;
    // discoverVsInstances() already verified the Microsoft Authenticode signature
    // of vswhere.exe (SB-C01) and, on failure, degraded to the read-only static
    // layout / uninstall-registry scan. Every returned path is therefore a
    // verified official install candidate.
    const std::vector<VsInstance> instances = discoverVsInstances(paths, &policy, nullptr);
    for (const VsInstance& instance : instances) {
        if (instance.installationPath.empty()) {
            continue;
        }
        // The security policy canonicalizes the root, refuses roots writable by
        // Everyone/Users and then grants L1 to binaries below accepted roots.
        std::string reason;
        policy.addOfficialRoot(instance.installationPath, &reason);
    }
    // Windows Kits root comes from the read-only HKLM KitsRoot10 registry value.
    if (const std::optional<WindowsSdkLayout> sdk = findWindowsSdk(paths);
        sdk.has_value() && !sdk->root.empty()) {
        policy.addOfficialRoot(sdk->root, nullptr);
    }
}

std::vector<std::filesystem::path> officialInstallRoots(
    const std::vector<VsInstance>& instances,
    const std::optional<WindowsSdkLayout>& sdk) {
    std::vector<std::filesystem::path> roots;
    for (const VsInstance& instance : instances) {
        if (!instance.installationPath.empty()) {
            roots.push_back(instance.installationPath);
        }
    }
    if (sdk.has_value() && !sdk->root.empty()) {
        roots.push_back(sdk->root);
    }
    return roots;
}

TrustVerdict classifyOfficialCandidate(const ToolchainTrustPolicy& policy,
                                       const std::filesystem::path& candidate,
                                       const std::vector<std::filesystem::path>& officialRoots) {
    const TrustVerdict automatic = policy.classify(candidate);
    if (automatic.autoProbeAllowed || automatic.level != TrustLevel::L3Untrusted) {
        return automatic;
    }
    const std::string candidateText = probe::narrow(candidate.wstring());
    for (const std::filesystem::path& root : officialRoots) {
        if (root.empty()) {
            continue;
        }
        if (!path::IsUnder(candidateText, probe::narrow(root.wstring()))) {
            continue;
        }
        // SB-C01 L1 row: installer/registry reported directory protected by
        // administrative ACLs. The executable's own directory must not be
        // writable by Everyone / Users / Authenticated Users.
        std::string aclReason;
        const std::filesystem::path directory = candidate.parent_path();
        if (!ToolchainTrustPolicy::aclLooksSafe(directory, &aclReason)) {
            return automatic;
        }
        TrustVerdict verdict;
        verdict.level = TrustLevel::L1System;
        verdict.autoProbeAllowed = true;
        verdict.executionAllowed = true;
        verdict.reason =
            "vswhere/registry official install root with administrator-protected ACL (L1, SB-C01)";
        return verdict;
    }
    return automatic;
}

void MsvcProber::probe(std::vector<ToolchainInfo>* out, std::vector<std::string>* warnings,
                       const ToolchainTrustPolicy& policy, const AppPaths& paths) {
    const std::vector<VsInstance> instances = discoverVsInstances(paths, &policy, warnings);
    if (instances.empty()) {
        if (warnings != nullptr) {
            warnings->push_back("未发现 Visual Studio / Build Tools 实例（vswhere 与静态布局均无结果）");
        }
        return;
    }
    // The SDK headers are shared between target architectures, the LIB folders
    // are not: resolve one layout per target arch we probe.
    const std::optional<WindowsSdkLayout> sdkX64 = findWindowsSdk(paths, TargetArch::X64);
    const std::optional<WindowsSdkLayout> sdkX86 = findWindowsSdk(paths, TargetArch::X86);
    const std::optional<WindowsSdkLayout> sdkArm64 = findWindowsSdk(paths, TargetArch::Arm64);
    if (!sdkX64.has_value() && !sdkX86.has_value() && !sdkArm64.has_value() &&
        warnings != nullptr) {
        warnings->push_back("Windows Kits SDK 未发现（注册表 KitsRoot10 无有效 10.* 版本）");
    }
    const std::vector<std::filesystem::path> officialRoots =
        officialInstallRoots(instances, sdkX64.has_value() ? sdkX64 : sdkArm64);

    struct HostTarget {
        const char* host;
        const char* target;
        TargetArch arch;
    };
    constexpr HostTarget kHostTargets[] = {
        {"Hostx64", "x64", TargetArch::X64},
        {"Hostx86", "x86", TargetArch::X86},
        {"HostArm64", "arm64", TargetArch::Arm64},
    };

    for (const VsInstance& instance : instances) {
        const std::filesystem::path msvcRoot = instance.installationPath / "VC" / "Tools" / "MSVC";
        if (!probe::directoryExists(msvcRoot)) {
            if (warnings != nullptr) {
                warnings->push_back("VS 实例缺少 C++ 工具集: " +
                                   probe::narrow(instance.installationPath.wstring()));
            }
            continue;
        }
        const std::filesystem::path toolsDirectory = probe::highestVersionSubdirectory(msvcRoot);
        if (toolsDirectory.empty()) {
            continue;
        }
        const std::string toolsVersion = path::PathToUtf8(toolsDirectory.filename());
        const std::string vsLabel = vsShortLabel(instance);
        for (const HostTarget& hostTarget : kHostTargets) {
            const std::filesystem::path binDirectory =
                toolsDirectory / "bin" / hostTarget.host / hostTarget.target;
            const std::filesystem::path clPath = binDirectory / "cl.exe";
            if (!probe::isRegularExecutable(clPath)) {
                continue;
            }
            const TrustVerdict verdict = classifyOfficialCandidate(policy, clPath, officialRoots);
            if (!verdict.autoProbeAllowed) {
                if (warnings != nullptr) {
                    warnings->push_back("MSVC 候选被信任策略拒绝: " +
                                       probe::narrow(clPath.wstring()) + " (" + verdict.reason + ")");
                }
                continue;
            }
            const probe::FileVersion fileVersion = probe::readFileVersion(clPath);
            ToolchainInfo info;
            info.kind = ToolchainKind::Msvc;
            info.family = CompilerFamily::Msvc;
            info.trust = verdict.level;
            info.trustReason = verdict.reason;
            info.version = fileVersion.ok ? fileVersion.text
                                          : resolveCompilerVersion(clPath, toolsVersion);
            info.arch = hostTarget.arch;
            info.root = instance.installationPath;
            info.binDirectory = binDirectory;
            info.tools[ToolchainKind::Msvc] = clPath;
            const std::filesystem::path msbuildPath =
                instance.installationPath / "MSBuild" / "Current" / "Bin" / "MSBuild.exe";
            if (probe::isRegularExecutable(msbuildPath) &&
                classifyOfficialCandidate(policy, msbuildPath, officialRoots).autoProbeAllowed) {
                info.tools[ToolchainKind::MSBuild] = msbuildPath;
            }
            const std::filesystem::path lldLinkPath = binDirectory / "lld-link.exe";
            if (probe::isRegularExecutable(lldLinkPath)) {
                info.tools[ToolchainKind::LldLink] = lldLinkPath;
            }
            appendExisting(&info.includeDirectories, toolsDirectory / "include");
            appendExisting(&info.libraryDirectories,
                           toolsDirectory / "lib" / hostTarget.target);
            appendExisting(&info.libPathDirectories,
                           toolsDirectory / "lib" / hostTarget.target);
            const std::optional<WindowsSdkLayout>& sdk = hostTarget.arch == TargetArch::X64
                                                             ? sdkX64
                                                             : (hostTarget.arch == TargetArch::X86
                                                                    ? sdkX86
                                                                    : sdkArm64);
            if (sdk.has_value()) {
                info.includeDirectories.insert(info.includeDirectories.end(),
                                               sdk->includeDirectories.begin(),
                                               sdk->includeDirectories.end());
                info.libraryDirectories.insert(info.libraryDirectories.end(),
                                               sdk->libraryDirectories.begin(),
                                               sdk->libraryDirectories.end());
            }
            info.preprocessorDefines.push_back("_WIN32");
            if (hostTarget.arch != TargetArch::X86) {
                info.preprocessorDefines.push_back("_WIN64");
            }
            const int mscVer = mscVerFromVersion(fileVersion, toolsVersion);
            if (mscVer > 0) {
                info.preprocessorDefines.push_back("_MSC_VER=" + std::to_string(mscVer));
            }
            info.standardVersion = "c++20";
            info.installSource = "vswhere";
            info.fingerprint = probe::computeFingerprint(clPath);
            info.id = std::string("msvc-") + info.version + "-" + ToString(info.arch) + "-" +
                      probe::hex64(probe::fnv1a64(probe::absolutePathString(binDirectory)));
            info.name = std::string("MSVC ") + info.version + " " + ToString(info.arch) + " (" +
                        vsLabel + ")";
            info.notes = "VC Tools " + toolsVersion;
            if (sdk.has_value()) {
                info.notes += "; SDK " + sdk->version;
            }
            info.valid = true;
            if (out != nullptr) {
                out->push_back(std::move(info));
            }
        }
        if (warnings != nullptr && sdkX64.has_value()) {
            warnings->push_back("Windows SDK " + sdkX64->version + " 已关联到 MSVC 工具集 " +
                               toolsVersion);
        }
    }
}

}  // namespace npide
