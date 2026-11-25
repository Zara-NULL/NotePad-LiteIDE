// SPDX-License-Identifier: MIT
// v1.4.0 (BUILD-R9-01 / BR-74 / RAC-67): build-preset driven compiler/linker
// command construction, rebuild fingerprint and run-option passthrough.
//
// The v1.3.0 defect (VULN-NPIDE-007 §4.8 / BUILD-R9-01):
//   * CompilerFlagPolicy emitted GCC `extraFlags` BEFORE `-o exe <source>`, so
//     every `-lwinmm` failed with "undefined reference" under MinGW/GCC;
//   * BuildManager::needsRebuild() compared only a `debug` boolean, so an
//     A -> B -> A preset switch could run the stale B executable;
//   * runExecutableAsync() had no way to pass arguments / environment /
//     working directory.
#include <windows.h>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <future>
#include <iterator>
#include <memory>
#include <string>
#include <system_error>
#include <vector>

#include <nlohmann/json.hpp>

#include "catch_amalgamated.hpp"
#include "core/ConfigStore.hpp"
#include "core/ThreadPool.hpp"
#include "toolchain/BuildEnvBuilder.hpp"
#include "toolchain/BuildManager.hpp"
#include "toolchain/CompilerFlagPolicy.hpp"
#include "toolchain/ProbeUtil.hpp"
#include "toolchain/ToolchainCache.hpp"
#include "toolchain/ToolchainTypes.hpp"

#include "toolchain_test_support.hpp"

namespace {

namespace fs = std::filesystem;
using namespace std::chrono_literals;

using npide::AppPaths;
using npide::BuildManager;
using npide::BuildPreset;
using npide::BuildTarget;
using npide::CompilePlan;
using npide::CompilerFlagPolicy;
using npide::ToolchainInfo;
using npide::ToolchainKind;
using npide::ToolchainSnapshot;
using npide::test::makePlaceholderFile;
using npide::test::narrow;
using npide::test::TempDirectory;

ToolchainInfo MakeGccToolchain(const fs::path& gxxPath) {
    ToolchainInfo toolchain;
    toolchain.id = "mingw-13.2.0-x64-preset";
    toolchain.name = "MinGW-w64 GCC 13.2.0 x64";
    toolchain.kind = ToolchainKind::MinGw;
    toolchain.family = npide::CompilerFamily::Gcc;
    toolchain.trust = npide::TrustLevel::L2User;
    toolchain.version = "13.2.0";
    toolchain.arch = npide::TargetArch::X64;
    toolchain.binDirectory = gxxPath.parent_path();
    toolchain.root = gxxPath.parent_path().parent_path();
    toolchain.tools[ToolchainKind::MinGw] = gxxPath;
    toolchain.valid = true;
    return toolchain;
}

ToolchainInfo MakeMsvcToolchain(const fs::path& clPath) {
    ToolchainInfo toolchain;
    toolchain.id = "msvc-19.51-preset";
    toolchain.name = "MSVC 19.51 x64";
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

int IndexOf(const std::vector<std::string>& arguments, const std::string& value) {
    const auto it = std::find(arguments.begin(), arguments.end(), value);
    return it == arguments.end() ? -1 : static_cast<int>(std::distance(arguments.begin(), it));
}

bool Contains(const std::vector<std::string>& arguments, const std::string& value) {
    return IndexOf(arguments, value) >= 0;
}

int ContentsCount(const std::vector<std::string>& arguments, const std::string& value) {
    return static_cast<int>(std::count(arguments.begin(), arguments.end(), value));
}

std::uint64_t FileTimeValue(const fs::path& path) {
    WIN32_FILE_ATTRIBUTE_DATA data{};
    if (::GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &data) == 0) {
        return 0;
    }
    ULARGE_INTEGER value{};
    value.LowPart = data.ftLastWriteTime.dwLowDateTime;
    value.HighPart = data.ftLastWriteTime.dwHighDateTime;
    return value.QuadPart;
}

std::uint64_t FileSizeValue(const fs::path& path) {
    std::error_code error;
    const std::uint64_t size = fs::file_size(path, error);
    return error ? 0 : size;
}

void WriteFileBytes(const fs::path& path, const std::string& bytes) {
    std::error_code error;
    fs::create_directories(path.parent_path(), error);
    std::ofstream stream(path, std::ios::binary | std::ios::trunc);
    stream.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
}

void WriteSidecar(const CompilePlan& plan, const fs::path& source, bool debug) {
    // Mirrors the documented BuildManager rebuild-sidecar contract.
    nlohmann::json document = nlohmann::json::object();
    document["source"] = narrow(source.wstring());
    document["size"] = FileSizeValue(source);
    document["mtime"] = FileTimeValue(source);
    document["object"] = narrow(plan.objectFile.wstring());
    document["executable"] = narrow(plan.outputFile.wstring());
    document["debug"] = debug;
    document["arguments"] = plan.arguments;
    document["presetFingerprint"] = plan.presetFingerprint;
    document["executableSize"] = FileSizeValue(plan.outputFile);
    document["executableMtime"] = FileTimeValue(plan.outputFile);
    fs::path sidecar = plan.objectFile;
    sidecar.replace_extension(".build.json");
    WriteFileBytes(sidecar, document.dump(2));
}

struct PresetFixture {
    TempDirectory temp{"preset"};
    npide::ThreadPool pool{2};
    fs::path gxxPath;
    fs::path clPath;
    ToolchainInfo gcc;
    ToolchainInfo msvc;
    AppPaths paths;
    std::shared_ptr<npide::ToolchainCache> cache;
    std::shared_ptr<npide::BuildEnvBuilder> envBuilder;
    std::shared_ptr<const ToolchainSnapshot> snapshot;

    PresetFixture() {
        gxxPath = makePlaceholderFile(temp.child("mingw64/bin/g++.exe"));
        clPath = makePlaceholderFile(temp.child("vs/bin/Hostx64/x64/cl.exe"));
        gcc = MakeGccToolchain(gxxPath);
        msvc = MakeMsvcToolchain(clPath);
        paths = npide::test::makeAppPaths(temp.child("app"));
        cache = std::make_shared<npide::ToolchainCache>(paths);
        envBuilder = std::make_shared<npide::BuildEnvBuilder>(paths, *cache);
        ToolchainSnapshot snap;
        snap.createdAt = "test";
        snap.hostArch = "x64";
        snap.toolchains = {gcc};
        snapshot = std::make_shared<const ToolchainSnapshot>(snap);
    }

    fs::path MakeSource() {
        return makePlaceholderFile(temp.child("src/hello.cpp"));
    }
};

}  // namespace

TEST_CASE("Preset-driven GCC command puts link libraries AFTER the source",
          "[toolchain][preset][flags][v140]") {
    PresetFixture fixture;
    const fs::path source = fixture.MakeSource();
    const fs::path outputDirectory = fixture.temp.ensureDirectory("build/gcc");

    BuildPreset preset = BuildPreset::MakeDefaultRelease();
    preset.libraries = {"winmm", "C:\\libs\\timer.lib"};
    preset.libraryDirs = {"C:\\Program Files\\SDK\\lib"};
    preset.extraLinkFlags = {"-Wl,--as-needed"};
    preset.extraCompileFlags = {"-mavx2"};
    preset.includeDirs = {"C:\\Program Files\\SDK\\include"};
    preset.defines = {"TEST=1", "NDEBUG"};
    preset.optimization = "O3";
    preset.warningLevel = "Wextra";
    preset.debugSymbols = true;

    const CompilePlan plan = CompilerFlagPolicy::singleFileCompilePreset(
        fixture.gcc, preset, source, outputDirectory, 8);
    REQUIRE(plan.executable == fixture.gxxPath);
    const int sourceIndex = IndexOf(plan.arguments, narrow(source.wstring()));
    REQUIRE(sourceIndex >= 0);
    // RAC-67: the exact regression - `-lwinmm` (and friends) must follow the
    // translation unit, otherwise MinGW/GCC reports undefined references.
    const int winmmIndex = IndexOf(plan.arguments, "-lwinmm");
    REQUIRE(winmmIndex >= 0);
    CHECK(winmmIndex > sourceIndex);
    const int timerIndex = IndexOf(plan.arguments, "C:\\libs\\timer.lib");
    REQUIRE(timerIndex >= 0);
    CHECK(timerIndex > sourceIndex);
    const int libDirIndex = IndexOf(plan.arguments, "-LC:\\Program Files\\SDK\\lib");
    REQUIRE(libDirIndex >= 0);
    CHECK(libDirIndex > sourceIndex);
    const int linkFlagIndex = IndexOf(plan.arguments, "-Wl,--as-needed");
    REQUIRE(linkFlagIndex >= 0);
    CHECK(linkFlagIndex > sourceIndex);
    // Compile-side options stay before the source.
    for (const std::string expected :
         {"-std=c++20", "-O3", "-g", "-DTEST=1", "-DNDEBUG", "-IC:\\Program Files\\SDK\\include",
          "-Wall", "-Wextra", "-mavx2"}) {
        const int index = IndexOf(plan.arguments, expected);
        REQUIRE(index >= 0);
        CHECK(index < sourceIndex);
    }
    CHECK(Contains(plan.arguments, "-o"));
}

TEST_CASE("Preset-driven MSVC command puts libraries AFTER /link",
          "[toolchain][preset][flags][v140]") {
    PresetFixture fixture;
    const fs::path source = fixture.MakeSource();
    const fs::path outputDirectory = fixture.temp.ensureDirectory("build/msvc");

    BuildPreset preset = BuildPreset::MakeDefaultDebug();
    preset.libraries = {"winmm", "user32.lib"};
    preset.libraryDirs = {"C:\\Program Files\\SDK\\lib"};
    preset.extraLinkFlags = {"-Wl,--as-needed"};
    preset.optimization = "Od";
    preset.cppStandard = "c++23";
    preset.defines = {"TEST=1"};

    const CompilePlan plan = CompilerFlagPolicy::singleFileCompilePreset(
        fixture.msvc, preset, source, outputDirectory, 16);
    REQUIRE(plan.executable == fixture.clPath);
    const int sourceIndex = IndexOf(plan.arguments, narrow(source.wstring()));
    const int linkIndex = IndexOf(plan.arguments, "/link");
    REQUIRE(sourceIndex >= 0);
    REQUIRE(linkIndex >= 0);
    CHECK(linkIndex > sourceIndex);
    CHECK(IndexOf(plan.arguments, "winmm.lib") > linkIndex);
    CHECK(IndexOf(plan.arguments, "user32.lib") > linkIndex);
    CHECK(IndexOf(plan.arguments, "/LIBPATH:C:\\Program Files\\SDK\\lib") > linkIndex);
    CHECK(IndexOf(plan.arguments, "-Wl,--as-needed") > linkIndex);
    CHECK(IndexOf(plan.arguments, "/SUBSYSTEM:CONSOLE") > linkIndex);
    // Compile-side windows.
    CHECK(IndexOf(plan.arguments, "/std:c++latest") < sourceIndex);
    CHECK(IndexOf(plan.arguments, "/Od") < sourceIndex);
    CHECK(IndexOf(plan.arguments, "/Zi") < sourceIndex);
    CHECK(IndexOf(plan.arguments, "/DTEST=1") < sourceIndex);
    CHECK(IndexOf(plan.arguments, "/W4") < sourceIndex);
}

TEST_CASE("Legacy extraFlags ordering is also fixed for GCC and MSVC",
          "[toolchain][preset][flags][legacy][v140]") {
    PresetFixture fixture;
    const fs::path source = fixture.MakeSource();
    const fs::path outputDirectory = fixture.temp.ensureDirectory("build/legacy");

    const CompilePlan gccPlan = CompilerFlagPolicy::singleFileCompile(
        fixture.gcc, source, outputDirectory, false, {"-DDEBUG", "-lwinmm", "foo.lib"}, 8);
    const int gccSource = IndexOf(gccPlan.arguments, narrow(source.wstring()));
    REQUIRE(gccSource >= 0);
    CHECK(IndexOf(gccPlan.arguments, "-DDEBUG") < gccSource);
    CHECK(IndexOf(gccPlan.arguments, "-lwinmm") > gccSource);
    CHECK(IndexOf(gccPlan.arguments, "foo.lib") > gccSource);

    const CompilePlan msvcPlan = CompilerFlagPolicy::singleFileCompile(
        fixture.msvc, source, outputDirectory, true, {"/DDEBUG", "winmm.lib"}, 16);
    const int msvcSource = IndexOf(msvcPlan.arguments, narrow(source.wstring()));
    const int linkIndex = IndexOf(msvcPlan.arguments, "/link");
    REQUIRE(msvcSource >= 0);
    REQUIRE(linkIndex >= 0);
    CHECK(IndexOf(msvcPlan.arguments, "/DDEBUG") < msvcSource);
    CHECK(IndexOf(msvcPlan.arguments, "winmm.lib") > linkIndex);
}

TEST_CASE("Preset fingerprint is deterministic and sensitive to every field",
          "[toolchain][preset][fingerprint][v140]") {
    PresetFixture fixture;
    const fs::path source = fixture.MakeSource();
    BuildPreset a = BuildPreset::MakeDefaultDebug();
    const std::string baseline = CompilerFlagPolicy::presetFingerprint(fixture.gcc, a, source);
    REQUIRE(baseline.size() == 64);  // SHA-256 hex
    CHECK(CompilerFlagPolicy::presetFingerprint(fixture.gcc, a, source) == baseline);

    BuildPreset b = a;
    b.optimization = "O2";
    const std::string bFingerprint = CompilerFlagPolicy::presetFingerprint(fixture.gcc, b, source);
    CHECK(bFingerprint != baseline);
    // A -> B -> A: the original fingerprint comes back verbatim (the rebuilt
    // sidecar must win over the stale one).
    CHECK(CompilerFlagPolicy::presetFingerprint(fixture.gcc, a, source) == baseline);

    const auto mutated = [&](auto mutator) {
        BuildPreset copy = a;
        mutator(&copy);
        return CompilerFlagPolicy::presetFingerprint(fixture.gcc, copy, source);
    };
    CHECK(mutated([](BuildPreset* p) { p->defines.push_back("X=1"); }) != baseline);
    CHECK(mutated([](BuildPreset* p) { p->includeDirs.push_back("inc"); }) != baseline);
    CHECK(mutated([](BuildPreset* p) { p->libraryDirs.push_back("lib"); }) != baseline);
    CHECK(mutated([](BuildPreset* p) { p->libraries.push_back("winmm"); }) != baseline);
    CHECK(mutated([](BuildPreset* p) { p->extraCompileFlags.push_back("-mavx2"); }) != baseline);
    CHECK(mutated([](BuildPreset* p) { p->extraLinkFlags.push_back("-Wl,-O1"); }) != baseline);
    CHECK(mutated([](BuildPreset* p) { p->outputDirectory = "out"; }) != baseline);
    CHECK(mutated([](BuildPreset* p) { p->outputName = "renamed.exe"; }) != baseline);
    CHECK(mutated([](BuildPreset* p) { p->cppStandard = "c++23"; }) != baseline);
    CHECK(mutated([](BuildPreset* p) { p->warningLevel = "W3"; }) != baseline);
    CHECK(mutated([](BuildPreset* p) { p->subsystem = "Windows"; }) != baseline);
    CHECK(mutated([](BuildPreset* p) { p->debugSymbols = false; }) != baseline);
    // Display name does not affect the compile command -> no cache invalidation.
    CHECK(mutated([](BuildPreset* p) { p->name = "Renamed"; }) == baseline);
    // Toolchain id is part of the signature.
    CHECK(CompilerFlagPolicy::presetFingerprint(fixture.msvc, a, source) != baseline);
}

TEST_CASE("Preset output naming keeps artifacts inside the build directory",
          "[toolchain][preset][output][v140]") {
    PresetFixture fixture;
    const fs::path source = fixture.MakeSource();
    const fs::path outputDirectory = fixture.temp.ensureDirectory("build/out");

    BuildPreset preset = BuildPreset::MakeDefaultRelease();
    CompilePlan plan = CompilerFlagPolicy::singleFileCompilePreset(
        fixture.gcc, preset, source, outputDirectory, 4);
    CHECK(plan.outputFile.parent_path() == outputDirectory);
    CHECK(plan.outputFile.filename().wstring() == L"hello-release.exe");

    preset.outputName = "..\\..\\evil.exe";
    plan = CompilerFlagPolicy::singleFileCompilePreset(fixture.gcc, preset, source,
                                                       outputDirectory, 4);
    CHECK(plan.outputFile.parent_path() == outputDirectory);
    CHECK(plan.outputFile.filename().wstring() == L"evil.exe");

    preset.outputName = "custom-run";
    preset.outputDirectory = "custom";
    plan = CompilerFlagPolicy::singleFileCompilePreset(fixture.gcc, preset, source,
                                                       outputDirectory, 4);
    CHECK(plan.outputFile == outputDirectory / "custom" / "custom-run.exe");

    const fs::path absolute = fixture.temp.ensureDirectory("absolute-out");
    preset.outputDirectory = narrow(absolute.wstring());
    plan = CompilerFlagPolicy::singleFileCompilePreset(fixture.gcc, preset, source,
                                                       outputDirectory, 4);
    CHECK(plan.outputFile.parent_path() == absolute);
}

TEST_CASE("Preset C standard / subsystem / debug symbol mapping",
          "[toolchain][preset][flags][v140]") {
    PresetFixture fixture;
    const fs::path cSource = makePlaceholderFile(fixture.temp.child("src/plain.c"));
    const fs::path outputDirectory = fixture.temp.ensureDirectory("build/c");

    BuildPreset preset = BuildPreset::MakeDefaultDebug();
    preset.cStandard = "c23";
    preset.subsystem = "Windows";
    preset.debugSymbols = false;
    CompilePlan gccPlan = CompilerFlagPolicy::singleFileCompilePreset(
        fixture.gcc, preset, cSource, outputDirectory, 4);
    CHECK(Contains(gccPlan.arguments, "-std=c2x"));
    CHECK(Contains(gccPlan.arguments, "-mwindows"));
    CHECK_FALSE(Contains(gccPlan.arguments, "-g"));

    preset.cStandard = "c11";
    preset.subsystem = "Console";
    gccPlan = CompilerFlagPolicy::singleFileCompilePreset(fixture.gcc, preset, cSource,
                                                          outputDirectory, 4);
    CHECK(Contains(gccPlan.arguments, "-std=c11"));
    CHECK_FALSE(Contains(gccPlan.arguments, "-mwindows"));

    preset.cStandard = "c23";
    const CompilePlan msvcPlan = CompilerFlagPolicy::singleFileCompilePreset(
        fixture.msvc, preset, cSource, outputDirectory, 4);
    CHECK(Contains(msvcPlan.arguments, "/std:clatest"));

    // Warning ladder mapping.
    BuildPreset warning = BuildPreset::MakeDefaultRelease();
    warning.warningLevel = "W0";
    CHECK(Contains(CompilerFlagPolicy::singleFileCompilePreset(fixture.gcc, warning, cSource,
                                                               outputDirectory, 4)
                       .arguments,
                   "-w"));
    warning.warningLevel = "Wall";
    CHECK(Contains(CompilerFlagPolicy::singleFileCompilePreset(fixture.gcc, warning, cSource,
                                                               outputDirectory, 4)
                       .arguments,
                   "-Wall"));
}

TEST_CASE("Linker flag classification drives the legacy ordering fix",
          "[toolchain][preset][flags][v140]") {
    CHECK(CompilerFlagPolicy::isLinkerFlag("-lwinmm"));
    CHECK(CompilerFlagPolicy::isLinkerFlag("-Llib"));
    CHECK(CompilerFlagPolicy::isLinkerFlag("-Wl,--as-needed"));
    CHECK(CompilerFlagPolicy::isLinkerFlag("foo.lib"));
    CHECK(CompilerFlagPolicy::isLinkerFlag("bar.a"));
    CHECK(CompilerFlagPolicy::isLinkerFlag("/LIBPATH:C:\\SDK"));
    CHECK(CompilerFlagPolicy::isLinkerFlag("/link"));
    CHECK(CompilerFlagPolicy::isLinkerFlag("/SUBSYSTEM:CONSOLE"));
    CHECK_FALSE(CompilerFlagPolicy::isLinkerFlag("-DDEBUG"));
    CHECK_FALSE(CompilerFlagPolicy::isLinkerFlag("/W4"));
    CHECK_FALSE(CompilerFlagPolicy::isLinkerFlag("-O2"));
    CHECK_FALSE(CompilerFlagPolicy::isLinkerFlag(""));

    // splitFlags is the shared quote-aware implementation.
    const std::vector<std::string> tokens =
        CompilerFlagPolicy::splitFlags("-I\"C:\\Program Files\\SDK\" -lwinmm");
    REQUIRE(tokens.size() == 2);
    CHECK(tokens[0] == "-IC:\\Program Files\\SDK");
    CHECK(tokens[1] == "-lwinmm");
    CHECK(CompilerFlagPolicy::splitFlags(CompilerFlagPolicy::joinFlags(tokens)) == tokens);
}

TEST_CASE("needsRebuild refuses the stale A artifact after an A -> B -> A switch",
          "[toolchain][preset][rebuild][v140]") {
    PresetFixture fixture;
    const fs::path source = makePlaceholderFile(fixture.temp.child("src/rebuild.cpp"));
    BuildManager manager(fixture.paths, fixture.cache, fixture.envBuilder, fixture.pool);
    manager.setSnapshot(fixture.snapshot);
    manager.setWorkspaceTrusted(true);

    // Both presets intentionally share outputName so B overwrites A's binary -
    // exactly the stale-artifact scenario the v1.3.0 cache check missed.
    BuildPreset presetA = BuildPreset::MakeDefaultDebug();
    presetA.id = "preset-a";
    presetA.name = "Preset A";
    presetA.outputName = "shared.exe";
    presetA.defines = {"PRESET_A=1"};
    BuildPreset presetB = BuildPreset::MakeDefaultRelease();
    presetB.id = "preset-b";
    presetB.name = "Preset B";
    presetB.outputName = "shared.exe";
    presetB.defines = {"PRESET_B=1"};
    presetB.optimization = "O3";

    const BuildTarget targetA = BuildManager::makePresetTarget(source, presetA);
    const BuildTarget targetB = BuildManager::makePresetTarget(source, presetB);
    CHECK(targetA.hasPreset);
    CHECK(targetA.debugBuild);
    CHECK_FALSE(targetB.debugBuild);

    const fs::path outputDirectory = fixture.paths.buildCacheDir / L"mingw-13.2.0-x64-preset";
    const CompilePlan planA = CompilerFlagPolicy::singleFileCompilePreset(
        fixture.gcc, presetA, source, outputDirectory, 4);
    const CompilePlan planB = CompilerFlagPolicy::singleFileCompilePreset(
        fixture.gcc, presetB, source, outputDirectory, 4);
    REQUIRE(planA.outputFile == planB.outputFile);  // shared output collision
    REQUIRE(planA.objectFile != planB.objectFile);

    // No artifact at all -> rebuild.
    CHECK(manager.needsRebuild(targetA));
    // Simulate a successful A build.
    WriteFileBytes(planA.outputFile, std::string(2048, 'A'));
    WriteFileBytes(planA.objectFile, "obj-a");
    WriteSidecar(planA, source, true);
    CHECK_FALSE(manager.needsRebuild(targetA));
    // B is unknown to the cache -> rebuild.
    CHECK(manager.needsRebuild(targetB));
    // Simulate a successful B build: it overwrites shared.exe.
    WriteFileBytes(planB.outputFile, std::string(4096, 'B'));
    WriteFileBytes(planB.objectFile, "obj-b");
    WriteSidecar(planB, source, false);
    CHECK_FALSE(manager.needsRebuild(targetB));
    // A -> B -> A: A's sidecar still matches flags/source, but the executable on
    // disk is B's. needsRebuild must return true (zero stale-artifact reuse).
    CHECK(manager.needsRebuild(targetA));
    // Rebuilding A restores the cache entry.
    WriteFileBytes(planA.outputFile, std::string(2048, 'A'));
    WriteSidecar(planA, source, true);
    CHECK_FALSE(manager.needsRebuild(targetA));

    // Editing a preset field invalidates the fingerprint.
    BuildPreset changed = presetA;
    changed.defines.push_back("EXTRA=1");
    CHECK(manager.needsRebuild(BuildManager::makePresetTarget(source, changed)));

    // Source edit invalidates the cache regardless of flags.
    WriteFileBytes(source, "int changed() { return 1; }");
    CHECK(manager.needsRebuild(targetA));
}

TEST_CASE("runExecutableWithOptions forwards arguments, env vars and working dir",
          "[toolchain][preset][run][v140]") {
    TempDirectory temp("preset_run");
    AppPaths paths = npide::test::makeAppPaths(temp.child("app"));
    npide::ThreadPool pool{2};
    auto cache = std::make_shared<npide::ToolchainCache>(paths);
    auto envBuilder = std::make_shared<npide::BuildEnvBuilder>(paths, *cache);
    BuildManager manager(paths, cache, envBuilder, pool);

    wchar_t buffer[32768]{};
    const DWORD length =
        ::GetEnvironmentVariableW(L"ComSpec", buffer, static_cast<DWORD>(std::size(buffer)));
    fs::path cmdExe = length != 0 ? fs::path(std::wstring(buffer, length))
                                  : fs::path(L"C:\\Windows\\System32\\cmd.exe");
    if (!npide::probe::isRegularExecutable(cmdExe)) {
        SKIP("cmd.exe is not available in this environment");
    }

    const fs::path workingDirectory = temp.ensureDirectory("run-cwd");
    std::promise<std::pair<int, bool>> exitPromise;
    std::future<std::pair<int, bool>> exitFuture = exitPromise.get_future();
    std::string error;
    // subsystem "Windows" keeps the test console window hidden.
    const bool started = manager.runExecutableWithOptions(
        cmdExe, {"/c", "echo %NPIDE_PRESET_MARK% > result.txt"},
        {"NPIDE_PRESET_MARK=hello-preset"}, workingDirectory, "Windows",
        [&exitPromise](int code, bool cancelled) { exitPromise.set_value({code, cancelled}); },
        &error);
    INFO("start error: " << error);
    REQUIRE(started);
    REQUIRE(exitFuture.wait_for(15s) == std::future_status::ready);
    const auto [exitCode, cancelled] = exitFuture.get();
    CHECK_FALSE(cancelled);
    CHECK(exitCode == 0);

    std::ifstream stream(workingDirectory / "result.txt", std::ios::binary);
    REQUIRE(stream.good());
    const std::string content((std::istreambuf_iterator<char>(stream)),
                              std::istreambuf_iterator<char>());
    // The environment variable (expanded by the child) and the /c argument
    // both prove the passthrough; the file proves the working directory.
    CHECK(content.find("hello-preset") != std::string::npos);
}

// ===========================================================================
// v1.4.1 (PRESET-R10-03 / BR-84 / RAC-73) — flag mapping and run passthrough
// ===========================================================================

TEST_CASE("Oz maps to MSVC /O1 and GCC -Oz (size over speed)",
          "[toolchain][preset][flags][optimization][v141]") {
    PresetFixture fixture;
    const fs::path source = fixture.MakeSource();
    const fs::path outputDirectory = fixture.temp.ensureDirectory("build/oz");

    BuildPreset preset = BuildPreset::MakeDefaultRelease();
    preset.optimization = "Oz";
    const CompilePlan gccPlan = CompilerFlagPolicy::singleFileCompilePreset(
        fixture.gcc, preset, source, outputDirectory, 8);
    CHECK(Contains(gccPlan.arguments, "-Oz"));
    CHECK_FALSE(Contains(gccPlan.arguments, "-O2"));

    const CompilePlan msvcPlan = CompilerFlagPolicy::singleFileCompilePreset(
        fixture.msvc, preset, source, outputDirectory, 16);
    // v1.4.0 mapped Oz to /O2 (maximize speed). /O1 is "minimize size".
    CHECK(Contains(msvcPlan.arguments, "/O1"));
    CHECK_FALSE(Contains(msvcPlan.arguments, "/O2"));
}

TEST_CASE("Preset library directories precede libraries, both after the source",
          "[toolchain][preset][flags][libdirs][v141]") {
    PresetFixture fixture;
    const fs::path source = fixture.MakeSource();
    const fs::path outputDirectory = fixture.temp.ensureDirectory("build/liborder");

    BuildPreset preset = BuildPreset::MakeDefaultRelease();
    preset.libraryDirs = {"C:\\Program Files\\SDK\\lib", "rel\\libs"};
    preset.libraries = {"winmm", "user32"};

    // GCC: -Ldir comes before -lname and both follow <source>.
    const CompilePlan gccPlan = CompilerFlagPolicy::singleFileCompilePreset(
        fixture.gcc, preset, source, outputDirectory, 8);
    const int gccSource = IndexOf(gccPlan.arguments, narrow(source.wstring()));
    const int gccLibDir = IndexOf(gccPlan.arguments, "-LC:\\Program Files\\SDK\\lib");
    const int gccRelDir = IndexOf(gccPlan.arguments, "-Lrel\\libs");
    const int gccWinmm = IndexOf(gccPlan.arguments, "-lwinmm");
    REQUIRE(gccSource >= 0);
    REQUIRE(gccLibDir >= 0);
    REQUIRE(gccRelDir >= 0);
    REQUIRE(gccWinmm >= 0);
    CHECK(gccLibDir > gccSource);
    CHECK(gccRelDir > gccSource);
    CHECK(gccWinmm > gccSource);
    CHECK(gccLibDir < gccWinmm);
    CHECK(gccRelDir < gccWinmm);

    // MSVC: /LIBPATH: directories precede the .lib entries, after /link.
    const CompilePlan msvcPlan = CompilerFlagPolicy::singleFileCompilePreset(
        fixture.msvc, preset, source, outputDirectory, 16);
    const int linkIndex = IndexOf(msvcPlan.arguments, "/link");
    const int libPath = IndexOf(msvcPlan.arguments, "/LIBPATH:C:\\Program Files\\SDK\\lib");
    const int winmm = IndexOf(msvcPlan.arguments, "winmm.lib");
    REQUIRE(linkIndex >= 0);
    REQUIRE(libPath >= 0);
    REQUIRE(winmm >= 0);
    CHECK(libPath > linkIndex);
    CHECK(winmm > linkIndex);
    CHECK(libPath < winmm);
}

TEST_CASE("Debug preset never injects _DEBUG and /link is emitted exactly once",
          "[toolchain][preset][flags][debugcrt][v141]") {
    PresetFixture fixture;
    const fs::path source = fixture.MakeSource();
    const fs::path outputDirectory = fixture.temp.ensureDirectory("build/crt");

    // v1.4.1 (BR-84): MakeDefaultDebug() used to define _DEBUG, which switches
    // the static /MT CRT to the debug declarations (LNK2001 _malloc_dbg).
    const BuildPreset debugPreset = BuildPreset::MakeDefaultDebug();
    CHECK_FALSE(Contains(debugPreset.defines, "_DEBUG"));
    CHECK(debugPreset.debugSymbols);

    const CompilePlan msvcPlan = CompilerFlagPolicy::singleFileCompilePreset(
        fixture.msvc, debugPreset, source, outputDirectory, 16);
    CHECK_FALSE(Contains(msvcPlan.arguments, "/D_DEBUG"));
    const CompilePlan gccPlan = CompilerFlagPolicy::singleFileCompilePreset(
        fixture.gcc, debugPreset, source, outputDirectory, 8);
    CHECK_FALSE(Contains(gccPlan.arguments, "-D_DEBUG"));
    // Debug info still comes from /Zi / -g.
    CHECK(Contains(msvcPlan.arguments, "/Zi"));
    CHECK(Contains(gccPlan.arguments, "-g"));

    // A hand-edited preset carrying the dropped "/link" literal must never make
    // the MSVC driver emit the separator twice (v1.4.0 migration bug).
    BuildPreset dirty = debugPreset;
    dirty.libraries = {"winmm"};
    dirty.extraLinkFlags = {"/link", "/DEBUG"};
    const CompilePlan dirtyPlan = CompilerFlagPolicy::singleFileCompilePreset(
        fixture.msvc, dirty, source, outputDirectory, 16);
    int linkCount = 0;
    for (const std::string& argument : dirtyPlan.arguments) {
        if (argument == "/link") ++linkCount;
    }
    CHECK(linkCount == 1);
    CHECK(ContentsCount(dirtyPlan.arguments, "/DEBUG") == 1);
}

TEST_CASE("makePresetTarget carries toolchainId and every run option to the build",
          "[toolchain][preset][run][passthrough][v141]") {
    PresetFixture fixture;
    const fs::path source = fixture.MakeSource();
    BuildPreset preset = BuildPreset::MakeDefaultRelease();
    // A non-empty per-preset toolchain must win over the active toolchain (the
    // v1.4.0 UI path overwrote target.toolchainId with activeToolchainId_).
    preset.toolchainId = fixture.msvc.id;
    preset.runArguments = {"--serve", "two words"};
    preset.runEnvVars = {"NPIDE_TEST=1", "PATH=C:\\extra"};
    preset.runWorkingDir = "work dir";
    preset.subsystem = "Windows";

    const BuildTarget target = BuildManager::makePresetTarget(source, preset, false);
    CHECK(target.hasPreset);
    CHECK(target.toolchainId == fixture.msvc.id);
    CHECK(target.preset.toolchainId == fixture.msvc.id);
    CHECK(target.preset.runArguments == preset.runArguments);
    CHECK(target.preset.runEnvVars == preset.runEnvVars);
    CHECK(target.preset.runWorkingDir == preset.runWorkingDir);
    CHECK(target.preset.subsystem == "Windows");
    // runAfterBuild is opt-in (F5 uses the explicit UI run path).
    CHECK_FALSE(target.runAfterBuild);
    const BuildTarget autoRun = BuildManager::makePresetTarget(source, preset, true);
    CHECK(autoRun.runAfterBuild);
}
