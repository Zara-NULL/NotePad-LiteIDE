// SPDX-License-Identifier: MIT
// Internal MSVC / Windows SDK discovery (FR-23 / W5.2). Not a public header:
// the toolchain layer owns this contract.
#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <vector>

#include "security/ToolchainTrustPolicy.hpp"
#include "toolchain/ToolchainTypes.hpp"

namespace npide {

struct AppPaths;

// One Visual Studio / Build Tools instance reported by vswhere.exe.
struct VsInstance {
    std::filesystem::path installationPath;
    std::string installationVersion;  // "18.10.12224.181"
    std::string displayVersion;       // "18.10.3"
    std::string displayName;          // "Visual Studio Community 2026"
    std::string productId;
};

// Runs the official vswhere.exe once per process (memoized) with the read-only
// argument set "-all -products * -format json -utf8". Returns an empty vector
// when Visual Studio is not installed (graceful skip, never a failure).
// When `policy` is given, the vswhere.exe location itself must pass the L1/L2
// trust filter before it is executed (SB-C01).
// SB-C01: the vswhere.exe Authenticode signature is verified with WinVerifyTrust
// before execution. On failure the binary is NOT executed; discovery degrades to
// the registry / Program Files static layout scan below and a warning is
// recorded (startup is never blocked).
std::vector<VsInstance> discoverVsInstances(const AppPaths& paths,
                                            const ToolchainTrustPolicy* policy = nullptr,
                                            std::vector<std::string>* warnings = nullptr);

// Verifies a Windows Authenticode signature read-only (WinVerifyTrust, generic
// verify V2, cache-only revocation: no network) and checks that the signer
// subject is Microsoft. `reason` receives the failure detail.
bool verifyMicrosoftSignature(const std::filesystem::path& executable,
                              std::string* reason = nullptr);

// Static, bounded fallback used when the vswhere.exe signature check fails:
// Program Files / VSINSTALLDIR layouts plus read-only uninstall registry keys.
std::vector<VsInstance> discoverVsInstancesFromStaticLayout(const AppPaths& paths);
void resetVsInstanceCacheForTesting();

// Windows 10/11 SDK layout resolved from the read-only registry key
// HKLM\SOFTWARE\Microsoft\Windows Kits\Installed Roots (KitsRoot10).
struct WindowsSdkLayout {
    std::filesystem::path root;  // e.g. D:\Windows Kits\10
    std::string version;         // e.g. "10.0.26100.0"
    std::vector<std::filesystem::path> includeDirectories;  // ucrt/um/shared/winrt
    std::vector<std::filesystem::path> libraryDirectories;  // ucrt/um/<arch>
    std::vector<std::filesystem::path> binDirectories;      // bin/<ver>/<arch>
    std::vector<std::filesystem::path> referenceDirectories;
};

std::optional<WindowsSdkLayout> findWindowsSdk(const AppPaths& paths,
                                               TargetArch arch = TargetArch::X64);

// Official install roots usable as the SB-C01 L1 "vswhere / registry discovered
// install location" source: Visual Studio installation paths plus the Windows
// Kits root. The toolchain trust context built by the security layer cannot run
// vswhere (the process layer sits above it), so the toolchain layer feeds the
// vswhere-derived roots into candidate classification here.
std::vector<std::filesystem::path> officialInstallRoots(
    const std::vector<VsInstance>& instances,
    const std::optional<WindowsSdkLayout>& sdk);

// SB-C01 L1 regression fix (v1.0.1): registers every official install root that
// was discovered through the Microsoft-signed vswhere.exe (or the ACL-protected
// static/registry fallback layout) with the trust policy BEFORE any candidate is
// classified. The policy canonicalizes each root, refuses roots writable by
// Everyone/Users and then grants L1 to binaries below the accepted roots.
// Call once after ToolchainTrustPolicy::buildContext() and before probing; the
// function is idempotent and thread-safe. The security layer deliberately no
// longer trusts VSINSTALLDIR/WindowsSdkDir/exeDir environment variables, so this
// registration is the only path that promotes a custom VS install (e.g.
// D:\VS2026\VS2026) back to L1.
void registerOfficialInstallRoots(ToolchainTrustPolicy& policy, const AppPaths& paths,
                                  std::vector<std::string>* warnings = nullptr);

// Classifies a candidate through ToolchainTrustPolicy and, when the static
// context does not know about an official install root, applies the documented
// SB-C01 L1 rule: a binary below a vswhere/registry-reported installation root
// whose own directory is administrator protected (no Everyone/Users write).
TrustVerdict classifyOfficialCandidate(const ToolchainTrustPolicy& policy,
                                       const std::filesystem::path& candidate,
                                       const std::vector<std::filesystem::path>& officialRoots);

class MsvcProber {
public:
    // Appends MSVC toolchains for every discovered VS instance / MSVC toolset /
    // host-target pair. L3 candidates are dropped (SB-C01 / RED-04).
    static void probe(std::vector<ToolchainInfo>* out, std::vector<std::string>* warnings,
                      const ToolchainTrustPolicy& policy, const AppPaths& paths);
};

// Walks up from a cl.exe bin directory to <VS>\VC\Tools\MSVC\<version>.
std::filesystem::path msvcToolsDirectoryFor(const std::filesystem::path& binDirectory);

}  // namespace npide
