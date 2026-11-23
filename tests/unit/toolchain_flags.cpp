// SPDX-License-Identifier: MIT
// CompilerFlagPolicy: MSVC/GCC flag sets, ccache/sccache/lld-link injection.
#include <algorithm>
#include <filesystem>
#include <string>
#include <vector>

#include "catch_amalgamated.hpp"
#include "toolchain/CompilerFlagPolicy.hpp"

#include "toolchain_test_support.hpp"

using npide::CompilePlan;
using npide::CompilerFlagPolicy;
using npide::ToolchainInfo;
using npide::ToolchainKind;
using npide::test::makePlaceholderFile;
using npide::test::narrow;
using npide::test::TempDirectory;

namespace {

namespace fs = std::filesystem;

bool hasArgument(const std::vector<std::string>& arguments, const std::string& expected) {
    return std::find(arguments.begin(), arguments.end(), expected) != arguments.end();
}

bool hasArgumentPrefix(const std::vector<std::string>& arguments, const std::string& prefix) {
    return std::any_of(arguments.begin(), arguments.end(), [&prefix](const std::string& argument) {
        return argument.rfind(prefix, 0) == 0;
    });
}

ToolchainInfo makeMsvcToolchain(const fs::path& clPath) {
    ToolchainInfo toolchain;
    toolchain.id = "msvc-19.51.36260-x64-flags";
    toolchain.name = "MSVC 19.51.36260 x64";
    toolchain.kind = ToolchainKind::Msvc;
    toolchain.family = npide::CompilerFamily::Msvc;
    toolchain.trust = npide::TrustLevel::L1System;
    toolchain.version = "19.51.36260";
    toolchain.arch = npide::TargetArch::X64;
    toolchain.binDirectory = clPath.parent_path();
    toolchain.root = clPath.parent_path().parent_path();
    toolchain.tools[ToolchainKind::Msvc] = clPath;
    toolchain.valid = true;
    return toolchain;
}

ToolchainInfo makeGccToolchain(const fs::path& gxxPath) {
    ToolchainInfo toolchain;
    toolchain.id = "mingw-13.2.0-x64-flags";
    toolchain.name = "MinGW-w64 GCC 13.2.0 x64";
    toolchain.kind = ToolchainKind::MinGw;
    toolchain.family = npide::CompilerFamily::Gcc;
    toolchain.trust = npide::TrustLevel::L2User;
    toolchain.version = "13.2.0";
    toolchain.arch = npide::TargetArch::X64;
    toolchain.binDirectory = gxxPath.parent_path();
    toolchain.root = gxxPath.parent_path().parent_path();
    toolchain.tools[ToolchainKind::MinGw] = gxxPath;
    toolchain.includeDirectories.push_back(toolchain.root / L"include");
    toolchain.libraryDirectories.push_back(toolchain.root / L"lib");
    toolchain.valid = true;
    return toolchain;
}

fs::path makeSource(const TempDirectory& temp) {
    return makePlaceholderFile(temp.child("src/hello.cpp"));
}

}  // namespace

TEST_CASE("CompilerFlagPolicy builds the MSVC single-file command", "[toolchain][flags]") {
    TempDirectory temp("flags_msvc");
    const fs::path clPath = makePlaceholderFile(temp.child("vs/bin/Hostx64/x64/cl.exe"));
    const ToolchainInfo toolchain = makeMsvcToolchain(clPath);
    const fs::path source = makeSource(temp);
    const fs::path outputDirectory = temp.ensureDirectory("build/msvc");

    const CompilePlan debug = CompilerFlagPolicy::singleFileCompile(
        toolchain, source, outputDirectory, true, {"extra-flag"}, 16);
    REQUIRE(debug.executable == clPath);
    CHECK(hasArgument(debug.arguments, "/nologo"));
    CHECK(hasArgument(debug.arguments, "/EHsc"));
    CHECK(hasArgument(debug.arguments, "/utf-8"));
    CHECK(hasArgument(debug.arguments, "/W4"));
    CHECK(hasArgument(debug.arguments, "/std:c++20"));
    CHECK(hasArgument(debug.arguments, "/MP"));
    CHECK(hasArgument(debug.arguments, "/Od"));
    CHECK(hasArgument(debug.arguments, "/Zi"));
    CHECK(hasArgument(debug.arguments, "extra-flag"));
    CHECK(hasArgument(debug.arguments, "/link"));
    CHECK(hasArgument(debug.arguments, "/SUBSYSTEM:CONSOLE"));
    CHECK(hasArgumentPrefix(debug.arguments, "/Fo:"));
    CHECK(hasArgumentPrefix(debug.arguments, "/Fe:"));
    CHECK(debug.arguments.back() == "/SUBSYSTEM:CONSOLE");
    CHECK(debug.objectFile.has_extension());
    CHECK(debug.objectFile.extension() == L".obj");
    CHECK(debug.objectFile.parent_path() == outputDirectory);
    CHECK(debug.outputFile.parent_path() == outputDirectory);
    CHECK(debug.outputFile.extension() == L".exe");

    const CompilePlan release = CompilerFlagPolicy::singleFileCompile(
        toolchain, source, outputDirectory, false, {}, 16);
    CHECK(hasArgument(release.arguments, "/O2"));
    CHECK(hasArgument(release.arguments, "/DNDEBUG"));
    CHECK_FALSE(hasArgument(release.arguments, "/Od"));
    CHECK_FALSE(hasArgument(release.arguments, "/Zi"));
    CHECK(release.objectFile != debug.objectFile);
}

TEST_CASE("CompilerFlagPolicy builds the GCC/Clang single-file command", "[toolchain][flags]") {
    TempDirectory temp("flags_gcc");
    const fs::path gxxPath = makePlaceholderFile(temp.child("mingw64/bin/g++.exe"));
    const ToolchainInfo toolchain = makeGccToolchain(gxxPath);
    const fs::path source = makeSource(temp);
    const fs::path outputDirectory = temp.ensureDirectory("build/mingw");

    const CompilePlan debug = CompilerFlagPolicy::singleFileCompile(
        toolchain, source, outputDirectory, true, {}, 8);
    REQUIRE(debug.executable == gxxPath);
    CHECK(hasArgument(debug.arguments, "-std=c++20"));
    CHECK(hasArgument(debug.arguments, "-Wall"));
    CHECK(hasArgument(debug.arguments, "-Wextra"));
    CHECK(hasArgument(debug.arguments, "-g"));
    CHECK(hasArgument(debug.arguments, "-O0"));
    CHECK(hasArgument(debug.arguments, "-o"));
    CHECK(hasArgument(debug.arguments, narrow(debug.outputFile.wstring())));
    CHECK(hasArgument(debug.arguments, narrow(source.wstring())));
    CHECK(hasArgumentPrefix(debug.arguments,
                            "-I" + narrow(toolchain.includeDirectories.front().wstring())));

    const CompilePlan release = CompilerFlagPolicy::singleFileCompile(
        toolchain, source, outputDirectory, false, {}, 8);
    CHECK(hasArgument(release.arguments, "-O2"));
    CHECK(hasArgument(release.arguments, "-DNDEBUG"));
    CHECK_FALSE(hasArgument(release.arguments, "-g"));
}

TEST_CASE("CompilerFlagPolicy injects ccache/sccache and lld-link when present",
          "[toolchain][flags][accel]") {
    TempDirectory temp("flags_accel");
    const fs::path clPath = makePlaceholderFile(temp.child("vs/bin/Hostx64/x64/cl.exe"));
    const fs::path source = makeSource(temp);
    const fs::path outputDirectory = temp.ensureDirectory("build/accel");

    ToolchainInfo msvc = makeMsvcToolchain(clPath);
    const fs::path sccachePath = makePlaceholderFile(temp.child("tools/sccache.exe"));
    msvc.tools[ToolchainKind::Sccache] = sccachePath;
    const CompilePlan cachedMsvc = CompilerFlagPolicy::singleFileCompile(
        msvc, source, outputDirectory, true, {}, 16);
    REQUIRE(cachedMsvc.executable == sccachePath);
    REQUIRE_FALSE(cachedMsvc.arguments.empty());
    CHECK(cachedMsvc.arguments.front() == narrow(clPath.wstring()));

    const fs::path gxxPath = makePlaceholderFile(temp.child("mingw64/bin/g++.exe"));
    ToolchainInfo gcc = makeGccToolchain(gxxPath);
    const fs::path ccachePath = makePlaceholderFile(temp.child("tools/ccache.exe"));
    gcc.tools[ToolchainKind::Ccache] = ccachePath;
    const CompilePlan cachedGcc = CompilerFlagPolicy::singleFileCompile(
        gcc, source, outputDirectory, false, {}, 8);
    REQUIRE(cachedGcc.executable == ccachePath);
    REQUIRE_FALSE(cachedGcc.arguments.empty());
    CHECK(cachedGcc.arguments.front() == narrow(gxxPath.wstring()));

    ToolchainInfo clang = makeGccToolchain(gxxPath);
    clang.kind = ToolchainKind::Clang;
    clang.family = npide::CompilerFamily::Clang;
    clang.tools.clear();
    clang.tools[ToolchainKind::Clang] = gxxPath;
    const fs::path lldPath = makePlaceholderFile(temp.child("tools/lld-link.exe"));
    clang.tools[ToolchainKind::LldLink] = lldPath;
    const CompilePlan lldPlan = CompilerFlagPolicy::singleFileCompile(
        clang, source, outputDirectory, false, {}, 8);
    CHECK(hasArgument(lldPlan.arguments, "-fuse-ld=lld"));
}

TEST_CASE("CompilerFlagPolicy exposes parallel / standard / preset helpers",
          "[toolchain][flags]") {
    TempDirectory temp("flags_helpers");
    const fs::path clPath = makePlaceholderFile(temp.child("vs/bin/Hostx64/x64/cl.exe"));
    const fs::path gxxPath = makePlaceholderFile(temp.child("mingw64/bin/g++.exe"));
    const ToolchainInfo msvc = makeMsvcToolchain(clPath);
    const ToolchainInfo gcc = makeGccToolchain(gxxPath);

    CHECK(CompilerFlagPolicy::parallelismFlags(msvc, 16) == std::vector<std::string>{"/MP"});
    CHECK(CompilerFlagPolicy::parallelismFlags(gcc, 16).empty());

    ToolchainInfo ninja;
    ninja.kind = ToolchainKind::Ninja;
    CHECK(CompilerFlagPolicy::parallelismFlags(ninja, 16) == std::vector<std::string>{"-j16"});
    ToolchainInfo msbuild;
    msbuild.kind = ToolchainKind::MSBuild;
    CHECK(CompilerFlagPolicy::parallelismFlags(msbuild, 16) == std::vector<std::string>{"/m"});

    CHECK(CompilerFlagPolicy::cppStandardFlag(msvc) == "/std:c++20");
    CHECK(CompilerFlagPolicy::cppStandardFlag(gcc) == "-std=c++20");
    CHECK(CompilerFlagPolicy::cStandardFlag(msvc) == "/std:c17");
    CHECK(CompilerFlagPolicy::cStandardFlag(gcc) == "-std=c17");

    const std::vector<std::string> debugPreset = CompilerFlagPolicy::debugPreset(msvc);
    CHECK(std::find(debugPreset.begin(), debugPreset.end(), "/Zi") != debugPreset.end());
    const std::vector<std::string> releasePreset = CompilerFlagPolicy::releasePreset(gcc);
    CHECK(std::find(releasePreset.begin(), releasePreset.end(), "-O2") != releasePreset.end());

    CHECK(CompilerFlagPolicy::systemIncludeFlags(gcc) == gcc.includeDirectories);
}

TEST_CASE("CompilerFlagPolicy links objects into executables", "[toolchain][flags]") {
    TempDirectory temp("flags_link");
    const fs::path gxxPath = makePlaceholderFile(temp.child("mingw64/bin/g++.exe"));
    const ToolchainInfo gcc = makeGccToolchain(gxxPath);
    const fs::path object = makePlaceholderFile(temp.child("build/x.o"));
    const fs::path executable = temp.child("build/x.exe");
    const CompilePlan linked =
        CompilerFlagPolicy::linkExecutable(gcc, object, executable, false);
    REQUIRE(linked.executable == gxxPath);
    CHECK(hasArgument(linked.arguments, narrow(object.wstring())));
    CHECK(hasArgument(linked.arguments, "-o"));
    CHECK(hasArgument(linked.arguments, narrow(executable.wstring())));

    const fs::path clPath = makePlaceholderFile(temp.child("vs/bin/Hostx64/x64/cl.exe"));
    const fs::path linkPath = makePlaceholderFile(temp.child("vs/bin/Hostx64/x64/link.exe"));
    const ToolchainInfo msvc = makeMsvcToolchain(clPath);
    const CompilePlan msvcLinked =
        CompilerFlagPolicy::linkExecutable(msvc, object, executable, true);
    REQUIRE(msvcLinked.executable == linkPath);
    CHECK(hasArgumentPrefix(msvcLinked.arguments, "/OUT:"));
    CHECK(hasArgument(msvcLinked.arguments, "/DEBUG"));
}

TEST_CASE("CompilerFlagPolicy keeps artifact names deterministic per flag set",
          "[toolchain][flags]") {
    TempDirectory temp("flags_hash");
    const fs::path gxxPath = makePlaceholderFile(temp.child("mingw64/bin/g++.exe"));
    const ToolchainInfo toolchain = makeGccToolchain(gxxPath);
    const fs::path source = makeSource(temp);
    const fs::path outputDirectory = temp.ensureDirectory("build/hash");

    const CompilePlan first = CompilerFlagPolicy::singleFileCompile(
        toolchain, source, outputDirectory, true, {}, 4);
    const CompilePlan second = CompilerFlagPolicy::singleFileCompile(
        toolchain, source, outputDirectory, true, {}, 4);
    CHECK(first.objectFile == second.objectFile);
    CHECK(first.outputFile == second.outputFile);

    const CompilePlan differentFlags = CompilerFlagPolicy::singleFileCompile(
        toolchain, source, outputDirectory, true, {"-DPROFILE"}, 4);
    CHECK(differentFlags.objectFile != first.objectFile);

    const fs::path cSource = makePlaceholderFile(temp.child("src/plain.c"));
    const CompilePlan cPlan = CompilerFlagPolicy::singleFileCompile(
        toolchain, cSource, outputDirectory, false, {}, 4);
    CHECK(hasArgument(cPlan.arguments, "-std=c17"));
}
