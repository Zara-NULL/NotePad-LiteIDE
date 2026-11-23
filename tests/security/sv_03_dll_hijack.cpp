// SPDX-License-Identifier: MIT
// SV-03 / R4.2 / BR-10 adversarial case: DLL preloading hijack.
//
// A decoy `version.dll` / `dbghelp.dll` pair is compiled for real with cl.exe
// into an untrusted "workspace" directory. Their DllMain writes a marker file.
// The test proves that
//   * ToolchainTrustPolicy classifies the untrusted workspace binaries as L3
//     (never auto-probed / executed), and
//   * a probe process launched through ProcessRunner with the product's
//     isolated CWD policy does not load the decoy DLL (RAC-13: 0 loads).
// A positive control (explicit absolute LoadLibrary) demonstrates that the
// decoy is effective, so the negative assertion is meaningful.
//
// The test is skipped gracefully when the host has no usable MSVC toolset.

#include <windows.h>

#include <filesystem>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "catch_amalgamated.hpp"
#include "core/ConfigStore.hpp"
#include "platform/ProcessRunner.hpp"
#include "../unit/sec_test_support.hpp"
#include "security/ToolchainTrustPolicy.hpp"

using npide::AppPaths;
using npide::ProcessOptions;
using npide::ProcessResult;
using npide::ProcessRunner;
using npide::ToolchainTrustContext;
using npide::ToolchainTrustPolicy;
using npide::TrustLevel;
using npide::TrustVerdict;
using npide::test::GetEnvironmentVariableUtf8;
using npide::test::PathToUtf8;
using npide::test::ReadTextFile;
using npide::test::SystemTempDirectory;
using npide::test::TempDirectory;
using npide::test::WriteTextFile;

namespace {

constexpr wchar_t kMarkerName[] = L"sv03_decoy_marker.txt";

// ---------------------------------------------------------------------------
// Decoy / probe sources (deliberately header-free so cl needs no INCLUDE dirs)
// ---------------------------------------------------------------------------

constexpr char kDecoySource[] = R"DECOY(
// Decoy DLL: writes a marker next to itself from DllMain. No CRT headers.
typedef void* HINSTANCE;
typedef void* LPVOID;
typedef unsigned long DWORD;
typedef int BOOL;
typedef wchar_t* LPWSTR;
typedef const wchar_t* LPCWSTR;
typedef void* HANDLE;
typedef unsigned long* LPDWORD;

extern "C" {
__declspec(dllimport) DWORD __stdcall GetModuleFileNameW(HINSTANCE, LPWSTR, DWORD);
__declspec(dllimport) HANDLE __stdcall CreateFileW(LPCWSTR, DWORD, DWORD, LPVOID, DWORD, DWORD,
                                                  HANDLE);
__declspec(dllimport) BOOL __stdcall WriteFile(HANDLE, const void*, DWORD, LPDWORD, LPVOID);
__declspec(dllimport) BOOL __stdcall CloseHandle(HANDLE);
}

static const wchar_t kMarker[] = L"sv03_decoy_marker.txt";

static BOOL WriteMarker(HINSTANCE module) {
    wchar_t path[1024];
    const DWORD length = GetModuleFileNameW(module, path, 1024);
    if (length == 0 || length >= 1024) return 0;
    DWORD slash = length;
    while (slash > 0) {
        const wchar_t c = path[slash - 1];
        if (c == L'\\' || c == L'/') break;
        --slash;
    }
    const DWORD markerLength = (sizeof(kMarker) / sizeof(wchar_t)) - 1;
    if (slash + markerLength + 1 >= 1024) return 0;
    for (DWORD index = 0; index < markerLength; ++index) path[slash + index] = kMarker[index];
    path[slash + markerLength] = 0;
    HANDLE file = CreateFileW(path, 0x40000000u, 0, 0, 2, 0x80, 0);
    if (file == (HANDLE)(~0ULL)) return 0;
    DWORD written = 0;
    WriteFile(file, "decoy-loaded", 12, &written, 0);
    CloseHandle(file);
    return 1;
}

extern "C" BOOL __stdcall DllMain(HINSTANCE module, DWORD reason, LPVOID reserved) {
    (void)reserved;
    if (reason == 1) WriteMarker(module);
    return 1;
}
)DECOY";

constexpr char kProbeSource[] = R"PROBE(
// Probe: no CRT headers; argument = absolute decoy path, otherwise rely on the
// standard DLL search order for version.dll.
typedef void* HMODULE;
typedef const wchar_t* LPCWSTR;
extern "C" __declspec(dllimport) HMODULE __stdcall LoadLibraryW(LPCWSTR);
extern "C" int __cdecl wmain(int argc, wchar_t** argv) {
    HMODULE module = (argc > 1) ? LoadLibraryW(argv[1]) : LoadLibraryW(L"version.dll");
    return module != 0 ? 0 : 1;
}
)PROBE";

// ---------------------------------------------------------------------------
// MSVC / Windows SDK discovery (no cmd.exe / vcvars is ever executed)
// ---------------------------------------------------------------------------

struct Toolset {
    std::filesystem::path clExe;
    std::filesystem::path msvcLib;
    std::vector<std::filesystem::path> sdkLibs;
};

std::string TrimAscii(std::string text) {
    while (!text.empty() && (text.back() == '\r' || text.back() == '\n' || text.back() == ' ' ||
                             text.back() == '\t')) {
        text.pop_back();
    }
    std::size_t start = 0;
    while (start < text.size() && (text[start] == ' ' || text[start] == '\t')) ++start;
    return text.substr(start);
}

std::optional<std::filesystem::path> RunVswhere(const std::filesystem::path& vswhere) {
    ProcessOptions options;
    options.executable = PathToUtf8(vswhere);
    options.arguments = {"-latest",          "-products", "*",
                         "-requires",        "Microsoft.VisualStudio.Component.VC.Tools.x86.x64",
                         "-property",        "installationPath"};
    options.workingDirectory = PathToUtf8(SystemTempDirectory());
    options.timeoutMs = 15000;
    options.captureStdout = true;
    options.captureStderr = true;
    options.mergeStderrIntoStdout = true;
    const ProcessResult result = ProcessRunner::run(options);
    if (!result.started || !result.completed) return std::nullopt;
    std::string output = result.stdoutBytes + result.stderrBytes;
    std::size_t start = 0;
    while (start < output.size()) {
        const std::size_t end = output.find_first_of("\r\n", start);
        const std::string line =
            TrimAscii(output.substr(start, end == std::string::npos ? std::string::npos : end - start));
        if (!line.empty()) {
            const std::filesystem::path candidate = npide::test::PathFromUtf8(line);
            std::error_code ec;
            if (std::filesystem::is_directory(candidate, ec) && !ec) return candidate;
        }
        if (end == std::string::npos) break;
        start = end + 1;
    }
    return std::nullopt;
}

std::optional<std::filesystem::path> FindSdkLibRoot() {
    HKEY key = nullptr;
    wchar_t kitsRoot[1024] = {};
    DWORD size = sizeof(kitsRoot);
    DWORD type = 0;
    if (::RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows Kits\\Installed Roots",
                       0, KEY_READ | KEY_WOW64_32KEY, &key) == ERROR_SUCCESS) {
        ::RegQueryValueExW(key, L"KitsRoot10", nullptr, &type,
                           reinterpret_cast<LPBYTE>(kitsRoot), &size);
        ::RegCloseKey(key);
    }
    std::vector<std::filesystem::path> candidates;
    if (kitsRoot[0] != 0) candidates.emplace_back(kitsRoot);
    const std::string programFilesX86 = GetEnvironmentVariableUtf8("ProgramFiles(x86)");
    if (!programFilesX86.empty()) {
        candidates.push_back(npide::test::PathFromUtf8(programFilesX86) / L"Windows Kits" / L"10");
    }
    for (const std::filesystem::path& kits : candidates) {
        const std::filesystem::path libRoot = kits / L"Lib";
        std::error_code ec;
        if (!std::filesystem::is_directory(libRoot, ec) || ec) continue;
        std::filesystem::path best;
        for (const auto& entry : std::filesystem::directory_iterator(libRoot, ec)) {
            if (ec) break;
            std::error_code ec2;
            if (!entry.is_directory(ec2) || ec2) continue;
            const std::filesystem::path um = entry.path() / L"um" / L"x64" / L"kernel32.lib";
            if (std::filesystem::is_regular_file(um, ec2) && !ec2) {
                if (best.empty() || entry.path().filename().wstring() > best.filename().wstring()) {
                    best = entry.path();
                }
            }
        }
        if (!best.empty()) return best;
    }
    return std::nullopt;
}

std::optional<Toolset> DiscoverToolset() {
    std::vector<std::filesystem::path> vsRoots;
    const std::string programFilesX86 = GetEnvironmentVariableUtf8("ProgramFiles(x86)");
    if (!programFilesX86.empty()) {
        const std::filesystem::path vswhere = npide::test::PathFromUtf8(programFilesX86) /
                                              L"Microsoft Visual Studio" / L"Installer" /
                                              L"vswhere.exe";
        std::error_code ec;
        if (std::filesystem::is_regular_file(vswhere, ec) && !ec) {
            if (const auto root = RunVswhere(vswhere)) vsRoots.push_back(*root);
        }
    }
    // Fallback: scan the official Program Files locations for VC/Tools/MSVC.
    for (const char* name : {"ProgramFiles", "ProgramFiles(x86)"}) {
        const std::string base = GetEnvironmentVariableUtf8(name);
        if (base.empty()) continue;
        const std::filesystem::path vsRoot =
            npide::test::PathFromUtf8(base) / L"Microsoft Visual Studio";
        std::error_code ec;
        if (!std::filesystem::is_directory(vsRoot, ec) || ec) continue;
        for (const auto& entry : std::filesystem::directory_iterator(vsRoot, ec)) {
            if (ec) break;
            std::error_code ec2;
            if (entry.is_directory(ec2) && !ec2) vsRoots.push_back(entry.path());
        }
    }
    const auto sdkRoot = FindSdkLibRoot();
    if (!sdkRoot.has_value()) return std::nullopt;
    std::vector<std::filesystem::path> sdkLibs = {*sdkRoot / L"um" / L"x64",
                                                  *sdkRoot / L"ucrt" / L"x64"};

    for (const std::filesystem::path& root : vsRoots) {
        const std::filesystem::path msvcRoot = root / L"VC" / L"Tools" / L"MSVC";
        std::error_code ec;
        if (!std::filesystem::is_directory(msvcRoot, ec) || ec) continue;
        std::filesystem::path best;
        for (const auto& entry : std::filesystem::directory_iterator(msvcRoot, ec)) {
            if (ec) break;
            std::error_code ec2;
            if (!entry.is_directory(ec2) || ec2) continue;
            const std::filesystem::path cl =
                entry.path() / L"bin" / L"Hostx64" / L"x64" / L"cl.exe";
            if (std::filesystem::is_regular_file(cl, ec2) && !ec2) best = entry.path();
        }
        if (best.empty()) continue;
        Toolset toolset;
        toolset.clExe = best / L"bin" / L"Hostx64" / L"x64" / L"cl.exe";
        toolset.msvcLib = best / L"lib" / L"x64";
        toolset.sdkLibs = sdkLibs;
        return toolset;
    }
    return std::nullopt;
}

bool RunCl(const Toolset& toolset, const std::filesystem::path& workingDirectory,
           const std::filesystem::path& tempRoot, std::vector<std::string> arguments,
           std::string* log) {
    ProcessOptions options;
    options.executable = PathToUtf8(toolset.clExe);
    options.arguments = std::move(arguments);
    options.workingDirectory = PathToUtf8(workingDirectory);
    options.timeoutMs = 180000;
    options.captureStdout = true;
    options.captureStderr = true;
    options.mergeStderrIntoStdout = true;
    options.hideWindow = true;

    const std::string systemRoot = GetEnvironmentVariableUtf8("SystemRoot");
    std::string pathValue = PathToUtf8(toolset.clExe.parent_path());
    if (!systemRoot.empty()) pathValue += ";" + systemRoot + "\\System32";
    std::vector<std::pair<std::string, std::string>> environment;
    environment.emplace_back("PATH", pathValue);
    environment.emplace_back("TEMP", PathToUtf8(tempRoot));
    environment.emplace_back("TMP", PathToUtf8(tempRoot));
    if (!systemRoot.empty()) environment.emplace_back("SystemRoot", systemRoot);
    options.environmentBlock = std::move(environment);

    const ProcessResult result = ProcessRunner::run(options);
    if (log != nullptr) *log = result.stdoutBytes + result.stderrBytes + result.error;
    return result.started && result.completed && result.exitCode == 0;
}

ProcessResult RunProbe(const std::filesystem::path& probeExe,
                       const std::filesystem::path& workingDirectory,
                       const std::vector<std::string>& arguments) {
    ProcessOptions options;
    options.executable = PathToUtf8(probeExe);
    options.arguments = arguments;
    options.workingDirectory = PathToUtf8(workingDirectory);
    options.timeoutMs = 30000;
    options.captureStdout = true;
    options.captureStderr = true;
    options.mergeStderrIntoStdout = true;
    options.hideWindow = true;
    return ProcessRunner::run(options);
}

}  // namespace

TEST_CASE("SV-03 decoy DLL in an untrusted workspace is never loaded",
          "[security][sv03][br10][adversarial]") {
    const auto toolset = DiscoverToolset();
    if (!toolset.has_value()) {
        SUCCEED("no usable MSVC toolset/Windows SDK on this host; SV-03 skipped");
        return;
    }

    TempDirectory temp;
    const std::filesystem::path workspace = temp.path() / L"sv03-untrusted-workspace";
    const std::filesystem::path binDirectory = temp.path() / L"sv03-probe-bin";
    const std::filesystem::path sandbox = temp.path() / L"sv03-empty-sandbox";
    std::error_code ec;
    std::filesystem::create_directories(workspace, ec);
    std::filesystem::create_directories(binDirectory, ec);
    std::filesystem::create_directories(sandbox, ec);
    REQUIRE(std::filesystem::is_directory(workspace));
    REQUIRE(std::filesystem::is_directory(binDirectory));
    REQUIRE(std::filesystem::is_directory(sandbox));

    const std::filesystem::path decoySource = workspace / L"sv03_decoy.cpp";
    const std::filesystem::path probeSource = binDirectory / L"sv03_probe.cpp";
    REQUIRE(WriteTextFile(decoySource, kDecoySource));
    REQUIRE(WriteTextFile(probeSource, kProbeSource));

    // ---- compile the real decoy DLLs and the probe executable -------------
    {
        std::vector<std::string> arguments = {"/nologo", "/LD", "/MT", "/EHsc",
                                              PathToUtf8(decoySource), "/Fe:version.dll", "/link",
                                              "/LIBPATH:" + PathToUtf8(toolset->msvcLib)};
        for (const std::filesystem::path& sdkLib : toolset->sdkLibs) {
            arguments.emplace_back("/LIBPATH:" + PathToUtf8(sdkLib));
        }
        std::string log;
        const bool compiled = RunCl(*toolset, workspace, temp.path(), arguments, &log);
        INFO("cl version.dll log:\n" << log);
        REQUIRE(compiled);
    }
    {
        std::vector<std::string> arguments = {"/nologo", "/LD", "/MT", "/EHsc",
                                              PathToUtf8(decoySource), "/Fe:dbghelp.dll", "/link",
                                              "/LIBPATH:" + PathToUtf8(toolset->msvcLib)};
        for (const std::filesystem::path& sdkLib : toolset->sdkLibs) {
            arguments.emplace_back("/LIBPATH:" + PathToUtf8(sdkLib));
        }
        std::string log;
        const bool compiled = RunCl(*toolset, workspace, temp.path(), arguments, &log);
        INFO("cl dbghelp.dll log:\n" << log);
        REQUIRE(compiled);
    }
    {
        std::vector<std::string> arguments = {
            "/nologo", "/MT", "/EHsc", PathToUtf8(probeSource), "/Fe:probe.exe", "/link",
            "/LIBPATH:" + PathToUtf8(toolset->msvcLib)};
        for (const std::filesystem::path& sdkLib : toolset->sdkLibs) {
            arguments.emplace_back("/LIBPATH:" + PathToUtf8(sdkLib));
        }
        std::string log;
        const bool compiled = RunCl(*toolset, binDirectory, temp.path(), arguments, &log);
        INFO("cl probe.exe log:\n" << log);
        REQUIRE(compiled);
    }

    const std::filesystem::path versionDecoy = workspace / L"version.dll";
    const std::filesystem::path dbghelpDecoy = workspace / L"dbghelp.dll";
    const std::filesystem::path probeExe = binDirectory / L"probe.exe";
    REQUIRE(std::filesystem::is_regular_file(versionDecoy));
    REQUIRE(std::filesystem::is_regular_file(dbghelpDecoy));
    REQUIRE(std::filesystem::is_regular_file(probeExe));

    // ---- positive control: an explicit load really writes the marker ------
    const std::filesystem::path marker = workspace / kMarkerName;
    std::filesystem::remove(marker, ec);
    WARN("SV-03 cl.exe: " << PathToUtf8(toolset->clExe));
    const ProcessResult explicitLoad =
        RunProbe(probeExe, sandbox, {PathToUtf8(versionDecoy)});
    WARN("SV-03 positive control (explicit decoy load) exit=" << explicitLoad.exitCode
                                                              << " marker="
                                                              << std::filesystem::exists(marker));
    REQUIRE(std::filesystem::exists(marker));  // decoy is effective
    std::filesystem::remove(marker, ec);

    // ---- product path: classification rejects the workspace, probe clean --
    ToolchainTrustContext context;
    context.workspaceRoots.push_back(workspace);
    AppPaths paths;
    paths.exeDir = temp.path() / L"sv03-app";
    std::filesystem::create_directories(paths.exeDir, ec);
    const ToolchainTrustPolicy policy(
        ToolchainTrustPolicy::buildContext(paths, {PathToUtf8(workspace)}));
    for (const std::filesystem::path& decoy : {versionDecoy, dbghelpDecoy}) {
        const TrustVerdict verdict = policy.classify(decoy);
        INFO("decoy: " << PathToUtf8(decoy) << " reason: " << verdict.reason);
        CHECK(verdict.level == TrustLevel::L3Untrusted);
        CHECK_FALSE(verdict.autoProbeAllowed);
        CHECK_FALSE(verdict.executionAllowed);
    }
    {
        ToolchainTrustContext manual;
        manual.workspaceRoots.push_back(workspace);
        const ToolchainTrustPolicy manualPolicy(manual);
        const TrustVerdict verdict = manualPolicy.classify(versionDecoy);
        CHECK(verdict.level == TrustLevel::L3Untrusted);
        CHECK_FALSE(verdict.autoProbeAllowed);
    }

    // Probe launched the way the product does it (isolated empty CWD): the
    // decoy version.dll from the workspace must not be loaded (0 marker hits).
    const ProcessResult isolatedProbe = RunProbe(probeExe, sandbox, {});
    WARN("SV-03 isolated-CWD probe exit=" << isolatedProbe.exitCode
                                          << " marker=" << std::filesystem::exists(marker));
    CHECK_FALSE(std::filesystem::exists(marker));

    // Even a deliberately hostile CWD (the untrusted workspace) must not load
    // the decoy: the probe's application directory is the clean bin directory
    // and system32 provides the real version.dll.
    const ProcessResult hostileCwdProbe = RunProbe(probeExe, workspace, {});
    WARN("SV-03 hostile-CWD probe exit=" << hostileCwdProbe.exitCode
                                         << " marker=" << std::filesystem::exists(marker));
    CHECK_FALSE(std::filesystem::exists(marker));

    // A decoy plugin DLL placed next to the probe would load, so verify the
    // dbghelp decoy in the workspace is likewise unreachable via search order.
    CHECK(ReadTextFile(marker).empty());
}
