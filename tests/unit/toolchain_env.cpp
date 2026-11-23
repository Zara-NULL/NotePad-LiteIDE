// SPDX-License-Identifier: MIT
// BuildEnvBuilder: environment snapshot synthesis, double-NUL block, <10 ms
// cached load (FR-24 / NFR-04 / CON-06).
#include <windows.h>

#include <algorithm>
#include <filesystem>
#include <cwctype>
#include <map>
#include <string>
#include <vector>

#include "catch_amalgamated.hpp"
#include "core/ConfigStore.hpp"  // AppPaths completeness for toolchain headers
#include "toolchain/BuildEnvBuilder.hpp"
#include "toolchain/ToolchainCache.hpp"

#include "toolchain_test_support.hpp"

using npide::AppPaths;
using npide::BuildEnvBuilder;
using npide::BuildEnvironment;
using npide::ToolchainCache;
using npide::ToolchainInfo;
using npide::ToolchainKind;
using npide::test::makeAppPaths;
using npide::test::makePlaceholderFile;
using npide::test::TempDirectory;

namespace {

namespace fs = std::filesystem;

struct FakeMsvcLayout {
    fs::path vsRoot;
    fs::path binDirectory;
    fs::path clPath;
    std::vector<fs::path> includeDirectories;
    std::vector<fs::path> libraryDirectories;

    fs::path vcInclude() const {
        return vsRoot / L"VC" / L"Tools" / L"MSVC" / L"14.51.36231" / L"include";
    }
};

FakeMsvcLayout makeFakeMsvcLayout(const fs::path& root) {
    FakeMsvcLayout layout;
    layout.vsRoot = root;
    const fs::path tools = root / L"VC" / L"Tools" / L"MSVC" / L"14.51.36231";
    layout.binDirectory = tools / L"bin" / L"Hostx64" / L"x64";
    layout.clPath = makePlaceholderFile(layout.binDirectory / L"cl.exe");
    makePlaceholderFile(tools / L"include" / L"vector");
    std::error_code error;
    fs::create_directories(tools / L"lib" / L"x64", error);
    fs::create_directories(tools / L"bin" / L"Hostx64" / L"x64", error);
    makePlaceholderFile(root / L"MSBuild" / L"Current" / L"Bin" / L"MSBuild.exe");
    fs::create_directories(root / L"Common7" / L"IDE" / L"CommonExtensions" / L"Microsoft" /
                               L"CMake" / L"CMake" / L"bin",
                           error);
    fs::create_directories(root / L"Common7" / L"IDE" / L"CommonExtensions" / L"Microsoft" /
                               L"CMake" / L"Ninja",
                           error);

    const fs::path sdkRoot = root / L"SDK";
    const fs::path sdkInclude = sdkRoot / L"Include" / L"10.0.26100.0";
    for (const wchar_t* component : {L"ucrt", L"um", L"shared", L"winrt"}) {
        fs::create_directories(sdkInclude / component, error);
        layout.includeDirectories.push_back(sdkInclude / component);
    }
    const fs::path sdkLib = sdkRoot / L"Lib" / L"10.0.26100.0";
    for (const wchar_t* component : {L"ucrt", L"um"}) {
        fs::create_directories(sdkLib / component / L"x64", error);
        layout.libraryDirectories.push_back(sdkLib / component / L"x64");
    }
    fs::create_directories(sdkRoot / L"bin" / L"10.0.26100.0" / L"x64", error);
    return layout;
}

ToolchainInfo makeMsvcToolchain(const FakeMsvcLayout& layout, const std::string& fingerprint) {
    ToolchainInfo info;
    info.id = "msvc-19.51.36260-x64-fake";
    info.name = "MSVC 19.51.36260 x64 (VS 2026)";
    info.kind = ToolchainKind::Msvc;
    info.family = npide::CompilerFamily::Msvc;
    info.trust = npide::TrustLevel::L1System;
    info.version = "19.51.36260";
    info.arch = npide::TargetArch::X64;
    info.root = layout.vsRoot;
    info.binDirectory = layout.binDirectory;
    info.tools[ToolchainKind::Msvc] = layout.clPath;
    info.includeDirectories = layout.includeDirectories;
    info.libraryDirectories = layout.libraryDirectories;
    info.preprocessorDefines = {"_WIN32", "_WIN64", "_MSC_VER=1951"};
    info.standardVersion = "c++20";
    info.installSource = "unit-test";
    info.fingerprint = fingerprint;
    info.valid = true;
    return info;
}

std::vector<std::wstring> splitBlockEntries(const std::vector<wchar_t>& block) {
    std::vector<std::wstring> entries;
    std::wstring current;
    for (const wchar_t unit : block) {
        if (unit == L'\0') {
            if (!current.empty()) {
                entries.push_back(current);
                current.clear();
            }
        } else {
            current.push_back(unit);
        }
    }
    return entries;
}

std::string lowerAscii(std::string text) {
    for (char& c : text) {
        if (c >= 'A' && c <= 'Z') {
            c = static_cast<char>(c - 'A' + 'a');
        }
    }
    return text;
}

}  // namespace

TEST_CASE("BuildEnvBuilder synthesizes an MSVC environment block from the VS/SDK layout",
          "[toolchain][env]") {
    TempDirectory temp("env_msvc");
    const FakeMsvcLayout layout = makeFakeMsvcLayout(temp.child("vs"));
    const ToolchainInfo toolchain = makeMsvcToolchain(layout, "fp-env-1");
    const AppPaths paths = makeAppPaths(temp.child("app"));
    ToolchainCache cache(paths);
    BuildEnvBuilder builder(paths, cache);

    std::string error;
    const BuildEnvironment environment = builder.build(toolchain, true, &error);
    REQUIRE_FALSE(environment.variables.empty());
    CHECK(environment.toolchainId == toolchain.id);
    CHECK_FALSE(environment.fromCache);

    const std::optional<std::string> path = environment.get("PATH");
    REQUIRE(path.has_value());
    CHECK(lowerAscii(*path).rfind(lowerAscii(npide::test::narrow(layout.binDirectory.wstring())),
                                  0) == 0);

    const std::optional<std::string> include = environment.get("INCLUDE");
    REQUIRE(include.has_value());
    CHECK(include->find(npide::test::narrow(layout.vcInclude().wstring())) !=
          std::string::npos);
    CHECK(include->find("ucrt") != std::string::npos);
    CHECK(include->find("um") != std::string::npos);
    CHECK(include->find("shared") != std::string::npos);
    CHECK(include->find("winrt") != std::string::npos);

    const std::optional<std::string> lib = environment.get("LIB");
    REQUIRE(lib.has_value());
    CHECK(lib->find("x64") != std::string::npos);
    CHECK(lib->find("ucrt") != std::string::npos);

    CHECK(environment.get("VCToolsInstallDir").has_value());
    CHECK(environment.get("VSINSTALLDIR").has_value());
    CHECK(environment.get("WindowsSdkDir").has_value());
    CHECK(environment.get("WindowsSDKVersion").has_value());
    CHECK(environment.get("Platform") == std::optional<std::string>("x64"));
    CHECK(environment.get("VSCMD_ARG_TGT_ARCH") == std::optional<std::string>("x64"));
    CHECK_FALSE(environment.includeDirectories.empty());
}

TEST_CASE("BuildEnvironment emits a double-NUL UTF-16 block with sorted unique keys",
          "[toolchain][env]") {
    TempDirectory temp("env_block");
    const FakeMsvcLayout layout = makeFakeMsvcLayout(temp.child("vs"));
    const ToolchainInfo toolchain = makeMsvcToolchain(layout, "fp-env-block");
    const AppPaths paths = makeAppPaths(temp.child("app"));
    ToolchainCache cache(paths);
    BuildEnvBuilder builder(paths, cache);
    std::string error;
    const BuildEnvironment environment = builder.build(toolchain, true, &error);
    REQUIRE_FALSE(environment.variables.empty());

    const std::vector<wchar_t> block = environment.nativeBlock();
    REQUIRE(block.size() >= 2);
    CHECK(block[block.size() - 1] == L'\0');
    CHECK(block[block.size() - 2] == L'\0');

    const std::vector<std::wstring> entries = splitBlockEntries(block);
    REQUIRE_FALSE(entries.empty());
    std::wstring previousKey;
    for (const std::wstring& entry : entries) {
        const std::size_t separator = entry.find(L'=');
        CHECK(separator != std::wstring::npos);
        CHECK(separator > 0);
        if (separator == std::wstring::npos) {
            continue;
        }
        std::wstring key = entry.substr(0, separator);
        for (wchar_t& c : key) {
            c = static_cast<wchar_t>(std::towlower(static_cast<wint_t>(c)));
        }
        // Windows requires a case-insensitive sorted environment block.
        if (!previousKey.empty()) {
            CHECK(previousKey <= key);
        }
        previousKey = key;
    }
}

TEST_CASE("BuildEnvBuilder loads the cached environment in well under 10 ms",
          "[toolchain][env][cache]") {
    TempDirectory temp("env_cache");
    const FakeMsvcLayout layout = makeFakeMsvcLayout(temp.child("vs"));
    const ToolchainInfo toolchain = makeMsvcToolchain(layout, "fp-env-cache");
    const AppPaths paths = makeAppPaths(temp.child("app"));
    ToolchainCache cache(paths);
    BuildEnvBuilder builder(paths, cache);

    std::string error;
    const BuildEnvironment first = builder.build(toolchain, true, &error);
    REQUIRE_FALSE(first.variables.empty());
    REQUIRE_FALSE(first.fromCache);

    // Warm path: the cached snapshot must reload far below the 10 ms budget.
    std::uint64_t bestMicros = UINT64_MAX;
    for (int attempt = 0; attempt < 5; ++attempt) {
        const BuildEnvironment cachedBuild = builder.build(toolchain, true, &error);
        REQUIRE_FALSE(cachedBuild.variables.empty());
        REQUIRE(cachedBuild.fromCache);
        bestMicros = std::min(bestMicros, cachedBuild.loadMicroseconds);
    }
    INFO("best cached build-environment load: " << bestMicros << " us");
    CHECK(bestMicros < 10'000);

    const BuildEnvironment second = builder.build(toolchain, true, &error);
    REQUIRE_FALSE(second.variables.empty());
    CHECK(second.fromCache);
    CHECK(second.get("INCLUDE") == first.get("INCLUDE"));
    CHECK(second.get("LIB") == first.get("LIB"));

    // A different fingerprint must invalidate the cached snapshot.
    ToolchainInfo changed = toolchain;
    changed.fingerprint = "fp-env-cache-v2";
    const BuildEnvironment third = builder.build(changed, false, &error);
    CHECK_FALSE(third.fromCache);
}

TEST_CASE("BuildEnvBuilder rebuilds when a cached SDK directory disappeared",
          "[toolchain][env][cache]") {
    TempDirectory temp("env_stale");
    const FakeMsvcLayout layout = makeFakeMsvcLayout(temp.child("vs"));
    const ToolchainInfo toolchain = makeMsvcToolchain(layout, "fp-env-stale");
    const AppPaths paths = makeAppPaths(temp.child("app"));
    ToolchainCache cache(paths);
    BuildEnvBuilder builder(paths, cache);
    std::string error;
    REQUIRE_FALSE(builder.build(toolchain, true, &error).variables.empty());
    const BuildEnvironment cached = builder.build(toolchain, true, &error);
    REQUIRE(cached.fromCache);

    std::error_code removeError;
    fs::remove_all(layout.includeDirectories.back(), removeError);
    const BuildEnvironment refreshed = builder.build(toolchain, true, &error);
    CHECK_FALSE(refreshed.fromCache);
    CHECK_FALSE(refreshed.variables.empty());
}

TEST_CASE("BuildEnvBuilder sanitizes injected pollution", "[toolchain][env][security]") {
    std::map<std::string, std::string> polluted = {
        {"PATH", "C:\\bin"},
        {"__COMPAT_LAYER", "Elevate"},
        {"CL", "/DNOMINMAX"},
        {"LINK", "/DEBUG"},
        {"INCLUDE", "C:\\include"},
        {"UserVar", "keep-me"},
    };
    const std::map<std::string, std::string> sanitized =
        BuildEnvBuilder::sanitizeEnvironment(polluted);
    CHECK(sanitized.count("__COMPAT_LAYER") == 0);
    CHECK(sanitized.count("CL") == 0);
    CHECK(sanitized.count("LINK") == 0);
    CHECK(sanitized.count("INCLUDE") == 1);
    CHECK(sanitized.count("UserVar") == 1);
}

TEST_CASE("BuildEnvBuilder minimal base environment is small and portable",
          "[toolchain][env]") {
    const std::vector<std::pair<std::string, std::string>> base =
        BuildEnvBuilder::minimalBaseEnvironment();
    REQUIRE_FALSE(base.empty());
    bool hasSystemRoot = false;
    bool hasPath = false;
    CHECK(base.size() < 32);
    for (const auto& [key, value] : base) {
        CHECK_FALSE(key.empty());
        if (key == "SystemRoot") {
            hasSystemRoot = true;
            CHECK_FALSE(value.empty());
        }
        if (key == "PATH") {
            hasPath = true;
        }
    }
    CHECK(hasSystemRoot);
    CHECK(hasPath);
}

TEST_CASE("BuildEnvBuilder builds a generic compiler environment", "[toolchain][env]") {
    TempDirectory temp("env_generic");
    const fs::path binDirectory = temp.ensureDirectory("mingw64/bin");
    const fs::path gxx = makePlaceholderFile(binDirectory / L"g++.exe");
    const fs::path includeDirectory = temp.ensureDirectory("mingw64/include");
    ToolchainInfo toolchain;
    toolchain.id = "mingw-13.2.0-x64-fake";
    toolchain.name = "MinGW-w64 GCC 13.2.0 x64";
    toolchain.kind = ToolchainKind::MinGw;
    toolchain.family = npide::CompilerFamily::Gcc;
    toolchain.trust = npide::TrustLevel::L2User;
    toolchain.version = "13.2.0";
    toolchain.arch = npide::TargetArch::X64;
    toolchain.root = temp.child("mingw64");
    toolchain.binDirectory = binDirectory;
    toolchain.tools[ToolchainKind::MinGw] = gxx;
    toolchain.includeDirectories = {includeDirectory};
    toolchain.fingerprint = "fp-mingw";
    toolchain.valid = true;

    const AppPaths paths = makeAppPaths(temp.child("app"));
    ToolchainCache cache(paths);
    BuildEnvBuilder builder(paths, cache);
    std::string error;
    const BuildEnvironment environment = builder.build(toolchain, false, &error);
    REQUIRE_FALSE(environment.variables.empty());
    const std::optional<std::string> path = environment.get("PATH");
    REQUIRE(path.has_value());
    CHECK(lowerAscii(*path).rfind(lowerAscii(npide::test::narrow(binDirectory.wstring())), 0) == 0);
    const std::optional<std::string> include = environment.get("INCLUDE");
    REQUIRE(include.has_value());
    CHECK(*include == npide::test::narrow(includeDirectory.wstring()));
}
