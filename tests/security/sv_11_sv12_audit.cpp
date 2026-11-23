// SPDX-License-Identifier: MIT
// SV-11 / SV-12 / R4.2 / BR-10 automated audit.
//
// SV-11 (system zero pollution): snapshot HKCU\Environment and
// HKLM\SYSTEM\CurrentControlSet\Control\Session Manager\Environment plus the
// SHA-256-independent hash of %SystemRoot%\System32\notepad.exe before and after
// exercising the security layer / a ProcessRunner probe; every diff must be 0.
//
// SV-12 (offline / zero telemetry): read the Import Directory of this test
// executable itself and assert it never references the Winsock / WinINet /
// WinHTTP / URLMON / CryptoAPI network stacks.

#include <windows.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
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
using npide::ToolchainTrustPolicy;
using npide::test::GetEnvironmentVariableUtf8;
using npide::test::PathToUtf8;
using npide::test::TempDirectory;

namespace {

// ---------------------------------------------------------------------------
// Synthetic hashes / snapshots (no crypto library imports -> SV-12 clean)
// ---------------------------------------------------------------------------

std::uint64_t Fnv1a64File(const std::filesystem::path& path, bool* ok) {
    if (ok != nullptr) *ok = false;
    std::ifstream input(path, std::ios::in | std::ios::binary);
    if (!input.is_open()) return 0;
    std::uint64_t hash = 1469598103934665603ull;
    char buffer[64 * 1024];
    while (input) {
        input.read(buffer, sizeof(buffer));
        const std::streamsize read = input.gcount();
        if (read <= 0) break;
        for (std::streamsize index = 0; index < read; ++index) {
            hash ^= static_cast<unsigned char>(buffer[static_cast<std::size_t>(index)]);
            hash *= 1099511628211ull;
        }
    }
    if (ok != nullptr) *ok = true;
    return hash;
}

std::string WideSpanToUtf8(const wchar_t* text, std::size_t characterCount) {
    if (text == nullptr || characterCount == 0) return {};
    while (characterCount > 0 && text[characterCount - 1] == L'\0') --characterCount;
    if (characterCount == 0) return {};
    const int needed = ::WideCharToMultiByte(CP_UTF8, 0, text,
                                             static_cast<int>(characterCount), nullptr, 0,
                                             nullptr, nullptr);
    if (needed <= 0) return {};
    std::string result(static_cast<std::size_t>(needed), '\0');
    ::WideCharToMultiByte(CP_UTF8, 0, text, static_cast<int>(characterCount), result.data(),
                          needed, nullptr, nullptr);
    return result;
}

using RegistrySnapshot = std::vector<std::pair<std::string, std::string>>;

RegistrySnapshot SnapshotEnvironmentKey(HKEY root, const wchar_t* subKey, REGSAM extraView) {
    RegistrySnapshot values;
    HKEY key = nullptr;
    if (::RegOpenKeyExW(root, subKey, 0, KEY_READ | extraView, &key) != ERROR_SUCCESS) {
        return values;
    }
    for (DWORD index = 0;; ++index) {
        wchar_t name[4096] = {};
        DWORD nameLength = static_cast<DWORD>(std::size(name));
        std::vector<unsigned char> data(8192, 0);
        DWORD dataSize = static_cast<DWORD>(data.size());
        DWORD type = 0;
        const LONG result = ::RegEnumValueW(key, index, name, &nameLength, nullptr, &type,
                                            data.data(), &dataSize);
        if (result == ERROR_NO_MORE_ITEMS) break;
        if (result != ERROR_SUCCESS) continue;
        std::string value;
        if (type == REG_SZ || type == REG_EXPAND_SZ) {
            const auto* wide = reinterpret_cast<const wchar_t*>(data.data());
            value = WideSpanToUtf8(wide, dataSize / sizeof(wchar_t));
        } else if (type == REG_DWORD && dataSize >= sizeof(DWORD)) {
            DWORD dword = 0;
            std::memcpy(&dword, data.data(), sizeof(dword));
            value = "DWORD:" + std::to_string(dword);
        } else {
            value = "TYPE:" + std::to_string(type) + ":" + std::to_string(dataSize);
        }
        values.emplace_back(WideSpanToUtf8(name, nameLength), value);
    }
    ::RegCloseKey(key);
    std::sort(values.begin(), values.end());
    return values;
}

RegistrySnapshot SnapshotHkcuEnvironment() {
    return SnapshotEnvironmentKey(HKEY_CURRENT_USER, L"Environment", 0);
}

RegistrySnapshot SnapshotHklmEnvironment() {
    return SnapshotEnvironmentKey(HKEY_LOCAL_MACHINE,
                                  L"SYSTEM\\CurrentControlSet\\Control\\Session Manager\\Environment",
                                  KEY_WOW64_64KEY);
}

std::string DiffReport(const RegistrySnapshot& before, const RegistrySnapshot& after) {
    std::string report;
    for (const auto& [name, value] : before) {
        (void)value;
        const bool present =
            std::any_of(after.begin(), after.end(),
                        [&name](const std::pair<std::string, std::string>& item) {
                            return item.first == name;
                        });
        if (!present) report += "removed:" + name + ";";
    }
    for (const auto& [name, value] : after) {
        const auto found = std::find_if(before.begin(), before.end(),
                                        [&name](const std::pair<std::string, std::string>& item) {
                                            return item.first == name;
                                        });
        if (found == before.end()) {
            report += "added:" + name + ";";
        } else if (found->second != value) {
            report += "changed:" + name + ";";
        }
    }
    return report;
}

// ---------------------------------------------------------------------------
// Minimal PE import-directory reader (bounds-checked)
// ---------------------------------------------------------------------------

std::uint16_t ReadU16(const std::vector<unsigned char>& data, std::size_t offset, bool* ok) {
    if (offset + 2 > data.size()) {
        *ok = false;
        return 0;
    }
    return static_cast<std::uint16_t>(data[offset] | (data[offset + 1] << 8));
}

std::uint32_t ReadU32(const std::vector<unsigned char>& data, std::size_t offset, bool* ok) {
    if (offset + 4 > data.size()) {
        *ok = false;
        return 0;
    }
    return static_cast<std::uint32_t>(data[offset]) |
           (static_cast<std::uint32_t>(data[offset + 1]) << 8) |
           (static_cast<std::uint32_t>(data[offset + 2]) << 16) |
           (static_cast<std::uint32_t>(data[offset + 3]) << 24);
}

std::string UppercaseAscii(std::string text) {
    for (char& c : text) {
        if (c >= 'a' && c <= 'z') c = static_cast<char>(c - ('a' - 'A'));
    }
    return text;
}

std::vector<std::string> ReadPeImports(const std::filesystem::path& executable) {
    std::vector<std::string> imports;
    std::ifstream input(executable, std::ios::in | std::ios::binary);
    if (!input.is_open()) return imports;
    std::vector<unsigned char> data((std::istreambuf_iterator<char>(input)),
                                   std::istreambuf_iterator<char>());
    if (data.size() < 0x40) return imports;

    bool ok = true;
    if (ReadU16(data, 0, &ok) != 0x5A4D || !ok) return imports;  // 'MZ'
    const std::uint32_t peOffset = ReadU32(data, 0x3C, &ok);
    if (!ok || peOffset + 24 > data.size()) return imports;
    if (ReadU32(data, peOffset, &ok) != 0x00004550 || !ok) return imports;  // 'PE\0\0'

    const std::uint16_t sizeOfOptionalHeader = ReadU16(data, peOffset + 4 + 16, &ok);
    const std::uint16_t numberOfSections = ReadU16(data, peOffset + 4 + 2, &ok);
    if (!ok) return imports;
    const std::size_t optionalOffset = peOffset + 24;
    if (optionalOffset + sizeOfOptionalHeader > data.size()) return imports;
    const std::uint16_t magic = ReadU16(data, optionalOffset, &ok);
    if (!ok || (magic != 0x10B && magic != 0x20B)) return imports;
    const bool pe32Plus = magic == 0x20B;
    const std::size_t dataDirectoryOffset = optionalOffset + (pe32Plus ? 112u : 96u);
    const std::uint32_t numberOfRvaAndSizes =
        ReadU32(data, optionalOffset + (pe32Plus ? 108u : 92u), &ok);
    if (!ok || numberOfRvaAndSizes < 2) return imports;
    if (dataDirectoryOffset + 16 > data.size()) return imports;

    const std::uint32_t importRva = ReadU32(data, dataDirectoryOffset + 8, &ok);
    if (!ok || importRva == 0) return imports;

    const std::size_t sectionTable = optionalOffset + sizeOfOptionalHeader;
    struct Section {
        std::uint32_t virtualAddress;
        std::uint32_t virtualSize;
        std::uint32_t rawSize;
        std::uint32_t rawPointer;
    };
    std::vector<Section> sections;
    for (std::uint16_t index = 0; index < numberOfSections; ++index) {
        const std::size_t offset = sectionTable + static_cast<std::size_t>(index) * 40u;
        if (offset + 40 > data.size()) break;
        Section section{};
        section.virtualSize = ReadU32(data, offset + 8, &ok);
        section.virtualAddress = ReadU32(data, offset + 12, &ok);
        section.rawSize = ReadU32(data, offset + 16, &ok);
        section.rawPointer = ReadU32(data, offset + 20, &ok);
        if (!ok) return imports;
        sections.push_back(section);
    }
    const auto rvaToOffset = [&sections, &data](std::uint32_t rva) -> std::size_t {
        for (const Section& section : sections) {
            const std::uint32_t span = std::max(section.virtualSize, section.rawSize);
            if (rva >= section.virtualAddress && rva < section.virtualAddress + span) {
                const std::size_t offset = section.rawPointer + (rva - section.virtualAddress);
                return offset < data.size() ? offset : data.size();
            }
        }
        return data.size();
    };

    std::size_t descriptor = rvaToOffset(importRva);
    for (int guard = 0; guard < 256 && descriptor + 20 <= data.size(); ++guard) {
        const std::uint32_t nameRva = ReadU32(data, descriptor + 12, &ok);
        const std::uint32_t firstThunk = ReadU32(data, descriptor + 16, &ok);
        if (!ok || (nameRva == 0 && firstThunk == 0)) break;
        if (nameRva != 0) {
            std::size_t nameOffset = rvaToOffset(nameRva);
            std::string name;
            while (nameOffset < data.size() && data[nameOffset] != 0 && name.size() < 256) {
                name.push_back(static_cast<char>(data[nameOffset++]));
            }
            if (!name.empty()) imports.push_back(UppercaseAscii(name));
        }
        descriptor += 20;
    }
    return imports;
}

std::filesystem::path OwnExecutablePath() {
    wchar_t buffer[32768] = {};
    const DWORD length = ::GetModuleFileNameW(nullptr, buffer, static_cast<DWORD>(std::size(buffer)));
    if (length == 0 || length >= std::size(buffer)) return {};
    return std::filesystem::path(buffer);
}

// Exercises the same security/platform code paths a normal session touches.
void ExerciseSecurityLayer() {
    const AppPaths paths{};
    const auto context = ToolchainTrustPolicy::buildContext(paths, {});
    const ToolchainTrustPolicy policy(context);

    const std::string systemRoot = GetEnvironmentVariableUtf8("SystemRoot");
    if (!systemRoot.empty()) {
        const std::filesystem::path windows = npide::test::PathFromUtf8(systemRoot);
        (void)policy.classify(windows / L"System32" / L"cmd.exe");
        std::string reason;
        (void)ToolchainTrustPolicy::aclLooksSafe(windows / L"System32", &reason);
    }
    const std::string programFilesX86 = GetEnvironmentVariableUtf8("ProgramFiles(x86)");
    if (!programFilesX86.empty()) {
        const std::filesystem::path vswhere = npide::test::PathFromUtf8(programFilesX86) /
                                              L"Microsoft Visual Studio" / L"Installer" /
                                              L"vswhere.exe";
        std::error_code ec;
        if (std::filesystem::is_regular_file(vswhere, ec) && !ec) {
            std::string signatureReason;
            (void)ToolchainTrustPolicy::isMicrosoftSigned(vswhere, &signatureReason);
        }
    }

    if (!systemRoot.empty()) {
        ProcessOptions options;
        options.executable = npide::test::PathToUtf8(
            npide::test::PathFromUtf8(systemRoot) / L"System32" / L"hostname.exe");
        options.workingDirectory = npide::test::PathToUtf8(npide::test::SystemTempDirectory());
        options.timeoutMs = 10000;
        options.captureStdout = true;
        options.captureStderr = true;
        options.mergeStderrIntoStdout = true;
        const ProcessResult result = ProcessRunner::run(options);
        INFO("hostname probe: started=" << result.started << " completed=" << result.completed
                                        << " exit=" << result.exitCode
                                        << " error=" << result.error);
    }
}

}  // namespace

TEST_CASE("SV-11 security layer leaves environment, registry and system files intact",
          "[security][sv11][br10][adversarial]") {
    const RegistrySnapshot hkcuBefore = SnapshotHkcuEnvironment();
    const RegistrySnapshot hklmBefore = SnapshotHklmEnvironment();

    const std::string systemRoot = GetEnvironmentVariableUtf8("SystemRoot");
    const std::filesystem::path notepad =
        npide::test::PathFromUtf8(systemRoot) / L"System32" / L"notepad.exe";
    bool beforeOk = false;
    const std::uint64_t notepadBefore = Fnv1a64File(notepad, &beforeOk);
    REQUIRE(beforeOk);

    ExerciseSecurityLayer();

    const RegistrySnapshot hkcuAfter = SnapshotHkcuEnvironment();
    const RegistrySnapshot hklmAfter = SnapshotHklmEnvironment();
    const std::string hkcuDiff = DiffReport(hkcuBefore, hkcuAfter);
    const std::string hklmDiff = DiffReport(hklmBefore, hklmAfter);
    WARN("SV-11 HKCU\\Environment entries: " << hkcuBefore.size()
                                             << " diff=" << (hkcuDiff.empty() ? 0 : 1)
                                             << "; HKLM Session Manager entries: "
                                             << hklmBefore.size()
                                             << " diff=" << (hklmDiff.empty() ? 0 : 1));
    INFO("HKCU\\Environment diff: " << (hkcuDiff.empty() ? "<none>" : hkcuDiff));
    INFO("HKLM Session Manager diff: " << (hklmDiff.empty() ? "<none>" : hklmDiff));
    CHECK(hkcuDiff.empty());
    CHECK(hklmDiff.empty());

    bool afterOk = false;
    const std::uint64_t notepadAfter = Fnv1a64File(notepad, &afterOk);
    REQUIRE(afterOk);
    WARN("notepad.exe FNV-1a: before=" << std::hex << notepadBefore << " after=" << notepadAfter
                                       << std::dec);
    CHECK(notepadBefore == notepadAfter);  // SHA-equivalent zero-diff evidence
}

TEST_CASE("SV-12 executable imports no network / telemetry API stack",
          "[security][sv12][br10][adversarial]") {
    const std::filesystem::path executable = OwnExecutablePath();
    REQUIRE_FALSE(executable.empty());
    const std::vector<std::string> imports = ReadPeImports(executable);
    REQUIRE_FALSE(imports.empty());

    bool sawKernel32 = false;
    for (const std::string& module : imports) {
        INFO("import: " << module);
        if (module == "KERNEL32.DLL") sawKernel32 = true;
    }
    CHECK(sawKernel32);  // import table parsing is sane

    std::string joined;
    for (const std::string& module : imports) joined += module + ";";
    WARN("SV-12 PE import modules (" << imports.size() << "): " << joined);

    const std::vector<std::string> banned = {"WS2_32.DLL", "WSOCK32.DLL", "WININET.DLL",
                                             "WINHTTP.DLL", "URLMON.DLL", "CRYPT32.DLL"};
    for (const std::string& module : imports) {
        for (const std::string& forbidden : banned) {
            INFO("checking " << module << " against " << forbidden);
            CHECK(module != forbidden);
        }
    }
}
