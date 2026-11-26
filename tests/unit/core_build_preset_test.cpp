// SPDX-License-Identifier: MIT
// v1.4.0 (BUILD-R9-01 / BR-74 / RAC-67): structured multi compile-preset model.
//
// Covers the core half of T3.1/T3.2:
//   * built-in Debug/Release presets materialise on a cold/old config.json and
//     the legacy flat keys (build.debugPreset / build.customFlags) migrate into
//     the structured preset without losing or reordering flags;
//   * config.json round trip of every BuildPreset field ("build.presets" +
//     "build.activePresetId");
//   * malformed JSON types / entries never throw and fall back to safe defaults;
//   * clone / rename / delete / switch semantics: switching changes ONLY
//     activePresetId and never overwrites another preset's stored details;
//   * the quote-aware flag tokenizer shared with CompilerFlagPolicy::splitFlags.
#include <windows.h>

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <string>
#include <system_error>
#include <vector>

#include "catch_amalgamated.hpp"
#include "core/ConfigStore.hpp"
#include "core/Settings.hpp"

namespace {

namespace fs = std::filesystem;

using npide::AppSettings;
using npide::AppPaths;
using npide::BuildPreset;
using npide::ConfigStore;

fs::path MakeTempDirectory(const std::string& name) {
    std::error_code error;
    const fs::path base = fs::current_path() / ("npide-core-preset-" + name);
    fs::remove_all(base, error);
    fs::create_directories(base, error);
    return base;
}

AppPaths PathsFor(const fs::path& directory) {
    AppPaths paths;
    paths.exeDir = directory;
    paths.baseDir = directory;
    paths.localDir = directory;
    paths.configFile = directory / "config.json";
    paths.trustFile = directory / "trust.json";
    paths.sessionDir = directory / "session";
    paths.draftDir = directory / "drafts";
    paths.cacheDir = directory / "cache";
    paths.buildCacheDir = directory / "build-cache";
    paths.emptySandboxDir = directory / "sandbox";
    paths.toolchainCacheFile = directory / "toolchain-cache.json";
    paths.themesDir = directory / "themes";
    return paths;
}

void WriteRawConfig(const AppPaths& paths, const std::string& json) {
    std::error_code error;
    fs::create_directories(paths.configFile.parent_path(), error);
    FILE* file = nullptr;
    REQUIRE(_wfopen_s(&file, paths.configFile.c_str(), L"wb") == 0);
    REQUIRE(file != nullptr);
    REQUIRE(std::fwrite(json.data(), 1, json.size(), file) == json.size());
    std::fclose(file);
}

bool Contains(const std::vector<std::string>& list, const std::string& value) {
    return std::find(list.begin(), list.end(), value) != list.end();
}

}  // namespace

TEST_CASE("Cold config materialises cloneable Debug/Release presets",
          "[core][settings][preset][v140]") {
    const fs::path directory = MakeTempDirectory("defaults");
    const AppPaths paths = PathsFor(directory);
    ConfigStore config(paths);

    const AppSettings settings = AppSettings::FromConfig(config);
    REQUIRE(settings.presets.size() == 2);
    CHECK(settings.presets[0].id == "debug");
    CHECK(settings.presets[0].name == "Debug");
    CHECK(settings.presets[0].debugSymbols);
    CHECK(settings.presets[1].id == "release");
    CHECK_FALSE(settings.presets[1].debugSymbols);
    CHECK(settings.effectiveActivePresetId() == "debug");
    REQUIRE(settings.activePreset() != nullptr);
    CHECK(settings.activePreset()->id == "debug");
    CHECK(settings.findPreset("release") != nullptr);
    CHECK(settings.findPreset("missing") == nullptr);
    // v1.4.1 (PRESET-R10-03 / BR-84): the default Debug preset must NOT inject
    // `_DEBUG` - the single-file build links the static /MT CRT and `_DEBUG`
    // switches the declarations to the debug CRT (LNK2001 _malloc_dbg).
    CHECK(settings.presets[0].defines.empty());
    for (const BuildPreset& preset : settings.presets) {
        CHECK_FALSE(Contains(preset.defines, "_DEBUG"));
        CHECK(preset.cStandard == "c17");
        CHECK(preset.cppStandard == "c++20");
        CHECK(preset.subsystem == "Console");
    }
}

TEST_CASE("Legacy flat build keys migrate into the structured preset",
          "[core][settings][preset][migration][v140]") {
    const fs::path directory = MakeTempDirectory("migration");
    const AppPaths paths = PathsFor(directory);
    WriteRawConfig(paths, R"({
  "toolchain": { "activeId": "msvc-test" },
  "build": {
    "debugPreset": false,
    "customFlags": "-O2 -DNDEBUG -lwinmm -I\"C:\\Program Files\\SDK\" foo.lib -DFOO=1"
  }
})");
    ConfigStore config(paths);
    std::string error;
    REQUIRE(config.load(&error));
    INFO("load error: " << error);

    const AppSettings settings = AppSettings::FromConfig(config);
    REQUIRE(settings.presets.size() == 2);
    // The v1.3.0 Release selection becomes the active structured preset.
    CHECK(settings.effectiveActivePresetId() == "release");
    const BuildPreset* active = settings.activePreset();
    REQUIRE(active != nullptr);
    CHECK_FALSE(active->debugSymbols);
    // The old flags are folded into the matching structured fields (and the
    // quote-wrapped include path is preserved as ONE token).
    CHECK(Contains(active->defines, "NDEBUG"));
    CHECK(Contains(active->defines, "FOO=1"));
    CHECK(Contains(active->libraries, "winmm"));
    CHECK(Contains(active->libraries, "foo.lib"));
    CHECK(Contains(active->includeDirs, "C:\\Program Files\\SDK"));
    CHECK(Contains(active->extraCompileFlags, "-O2"));
    // The active preset picked up the persisted toolchain selection.
    CHECK(active->toolchainId == "msvc-test");
    // The untouched Debug preset keeps its defaults (migration is targeted).
    CHECK(settings.presets[0].debugSymbols);
    CHECK(settings.presets[0].includeDirs.empty());
}

TEST_CASE("Every BuildPreset field survives a config.json round trip",
          "[core][settings][preset][roundtrip][v140]") {
    const fs::path directory = MakeTempDirectory("roundtrip");
    const AppPaths paths = PathsFor(directory);

    BuildPreset custom;
    custom.id = "avx2-winmm";
    custom.name = "AVX2-WinMM";
    custom.toolchainId = "mingw-13.2";
    custom.cStandard = "c11";
    custom.cppStandard = "c++23";
    custom.optimization = "O3";
    custom.warningLevel = "Wextra";
    custom.debugSymbols = true;
    custom.defines = {"TEST=1", "_CRT_SECURE_NO_WARNINGS"};
    custom.includeDirs = {"C:\\Program Files\\SDK\\include", "include/local"};
    custom.libraryDirs = {"C:\\Program Files\\SDK\\lib"};
    custom.libraries = {"winmm", "C:\\libs\\timer.lib"};
    custom.extraCompileFlags = {"-mavx2", "-DEXTRA=2"};
    custom.extraLinkFlags = {"-Wl,--as-needed", "/DEBUG:FULL"};
    custom.outputDirectory = "out/avx2";
    custom.outputName = "avx2-run.exe";
    custom.runArguments = {"--arg", "two words"};
    custom.runEnvVars = {"NPIDE_TEST=1", "PATH=C:\\extra"};
    custom.runWorkingDir = "work";
    custom.subsystem = "Windows";

    {
        ConfigStore config(paths);
        AppSettings settings;
        settings.presets = {BuildPreset::MakeDefaultDebug(), BuildPreset::MakeDefaultRelease(),
                            custom};
        settings.activePresetId = custom.id;
        settings.SaveTo(config);
        std::string error;
        REQUIRE(config.save(&error));
        INFO("save error: " << error);
        CHECK(config.root()["build"]["activePresetId"] == "avx2-winmm");
        CHECK(config.root()["build"]["presets"].is_array());
        CHECK(config.root()["build"]["presets"].size() == 3);
    }

    ConfigStore reloaded(paths);
    std::string error;
    REQUIRE(reloaded.load(&error));
    const AppSettings restored = AppSettings::FromConfig(reloaded);
    REQUIRE(restored.presets.size() == 3);
    CHECK(restored.effectiveActivePresetId() == "avx2-winmm");
    const BuildPreset* active = restored.activePreset();
    REQUIRE(active != nullptr);
    CHECK(active->toolchainId == "mingw-13.2");
    CHECK(active->cStandard == "c11");
    CHECK(active->cppStandard == "c++23");
    CHECK(active->optimization == "O3");
    CHECK(active->warningLevel == "Wextra");
    CHECK(active->debugSymbols);
    CHECK(active->defines == custom.defines);
    CHECK(active->includeDirs == custom.includeDirs);
    CHECK(active->libraryDirs == custom.libraryDirs);
    CHECK(active->libraries == custom.libraries);
    CHECK(active->extraCompileFlags == custom.extraCompileFlags);
    CHECK(active->extraLinkFlags == custom.extraLinkFlags);
    CHECK(active->outputDirectory == custom.outputDirectory);
    CHECK(active->outputName == custom.outputName);
    CHECK(active->runArguments == custom.runArguments);
    CHECK(active->runEnvVars == custom.runEnvVars);
    CHECK(active->runWorkingDir == custom.runWorkingDir);
    CHECK(active->subsystem == "Windows");
    CHECK(active->SpecificationText() == custom.SpecificationText());
}

TEST_CASE("Malformed preset JSON never throws and is normalised",
          "[core][settings][preset][malformed][v140]") {
    const fs::path directory = MakeTempDirectory("malformed");
    const AppPaths paths = PathsFor(directory);
    WriteRawConfig(paths, R"({
  "build": {
    "activePresetId": 12345,
    "presets": [
      { "id": "broken", "name": 5, "cStandard": 42, "cppStandard": null,
        "optimization": "hyper", "warningLevel": { "x": 1 },
        "debugSymbols": "yes", "defines": ["-DFOO", 7, "", "-D"],
        "includeDirs": "not-an-array", "libraryDirs": [3, "lib"],
        "libraries": [null, "winmm"],
        "extraCompileFlags": ["-O9"], "extraLinkFlags": 8,
        "outputDirectory": 42, "outputName": null,
        "runArguments": ["ok"], "runEnvVars": [false],
        "runWorkingDir": 7, "subsystem": "Robot" },
      "junk-entry",
      42,
      { "id": "broken" }
    ]
  }
})");
    ConfigStore config(paths);
    std::string error;
    REQUIRE(config.load(&error));
    // Malformed container entries are skipped, duplicate ids are re-keyed, and
    // every enum/list field is normalised to a usable value.
    AppSettings settings;
    REQUIRE_NOTHROW(settings = AppSettings::FromConfig(config));
    REQUIRE(settings.presets.size() >= 2);
    for (const BuildPreset& preset : settings.presets) {
        CHECK_FALSE(preset.id.empty());
        CHECK_FALSE(preset.name.empty());
        CHECK((preset.cStandard == "c11" || preset.cStandard == "c17" ||
               preset.cStandard == "c23"));
        CHECK((preset.optimization == "O0" || preset.optimization == "Od" ||
               preset.optimization == "O1" || preset.optimization == "O2" ||
               preset.optimization == "O3" || preset.optimization == "Os" ||
               preset.optimization == "Oz"));
        CHECK((preset.warningLevel == "W0" || preset.warningLevel == "W3" ||
               preset.warningLevel == "W4" || preset.warningLevel == "Wall" ||
               preset.warningLevel == "Wextra"));
        CHECK((preset.subsystem == "Console" || preset.subsystem == "Windows"));
        CHECK(preset.cStandard == "c17");       // "42" fell back
        CHECK(preset.cppStandard == "c++20");   // null fell back
        CHECK(preset.optimization == "O2");     // "hyper" fell back
        CHECK(preset.warningLevel == "W4");     // object fell back
        CHECK_FALSE(preset.debugSymbols);       // "yes" is not a bool
        CHECK(preset.subsystem == "Console");   // "Robot" fell back
    }
    // The first (fully specified, though malformed) entry keeps its valid bits:
    // a non-array includeDirs is dropped, [3, "lib"] keeps only the string.
    CHECK(settings.presets[0].includeDirs.empty());
    CHECK_FALSE(settings.presets[0].libraryDirs.empty());
    CHECK(settings.presets[0].libraryDirs[0] == "lib");
    // "-DFOO" was stripped to FOO, the empty/"-D" entries dropped, numbers skipped.
    bool sawFoo = false;
    for (const BuildPreset& preset : settings.presets) {
        for (const std::string& define : preset.defines) {
            if (define == "FOO") sawFoo = true;
            CHECK_FALSE(define.empty());
        }
    }
    CHECK(sawFoo);
}

TEST_CASE("Preset switching never overwrites stored details; clone/rename/delete work",
          "[core][settings][preset][management][v140]") {
    const fs::path directory = MakeTempDirectory("management");
    const AppPaths paths = PathsFor(directory);
    ConfigStore config(paths);
    AppSettings settings = AppSettings::FromConfig(config);
    REQUIRE(settings.presets.size() == 2);

    // Give Debug a distinctive detail set, then switch to Release and back.
    BuildPreset* debug = settings.findPreset("debug");
    REQUIRE(debug != nullptr);
    debug->optimization = "O0";
    debug->libraries = {"winmm"};
    debug->runArguments = {"--debug"};
    const BuildPreset debugBefore = *debug;

    REQUIRE(settings.setActivePreset("release"));
    CHECK(settings.effectiveActivePresetId() == "release");
    REQUIRE(settings.setActivePreset("debug"));
    CHECK(settings.effectiveActivePresetId() == "debug");
    REQUIRE(settings.findPreset("debug") != nullptr);
    CHECK(settings.findPreset("debug")->optimization == "O0");
    CHECK(settings.findPreset("debug")->libraries == debugBefore.libraries);
    CHECK(settings.findPreset("debug")->runArguments == debugBefore.runArguments);
    CHECK_FALSE(settings.setActivePreset("does-not-exist"));
    CHECK(settings.effectiveActivePresetId() == "debug");

    // Clone: deep copy under a fresh id, automatically active.
    const std::string cloneId = settings.cloneActivePreset("AVX2-WinMM");
    REQUIRE_FALSE(cloneId.empty());
    CHECK(cloneId != "debug");
    REQUIRE(settings.presets.size() == 3);
    CHECK(settings.effectiveActivePresetId() == cloneId);
    const BuildPreset* clone = settings.findPreset(cloneId);
    REQUIRE(clone != nullptr);
    CHECK(clone->name == "AVX2-WinMM");
    CHECK(clone->libraries == debugBefore.libraries);
    // Mutating the clone must not touch the source preset.
    BuildPreset* mutableClone = settings.findPreset(cloneId);
    mutableClone->libraries.push_back("timer");
    CHECK(settings.findPreset("debug")->libraries == debugBefore.libraries);

    // Rename.
    CHECK(settings.renamePreset(cloneId, "AVX2-WinMM-2"));
    CHECK(settings.findPreset(cloneId)->name == "AVX2-WinMM-2");
    CHECK_FALSE(settings.renamePreset(cloneId, "   "));  // empty name rejected

    // Delete the active clone -> first remaining preset becomes active.
    CHECK(settings.removePreset(cloneId));
    CHECK(settings.presets.size() == 2);
    CHECK_FALSE(settings.findPreset(cloneId) != nullptr);
    CHECK(settings.findPreset(settings.effectiveActivePresetId()) != nullptr);
    // The last remaining preset can never be deleted.
    REQUIRE(settings.removePreset(settings.presets.front().id));
    CHECK(settings.presets.size() == 1);
    CHECK_FALSE(settings.removePreset(settings.presets.front().id));
}

TEST_CASE("Legacy customFlags round-trip into and out of the active preset",
          "[core][settings][preset][legacy][v140]") {
    const fs::path directory = MakeTempDirectory("legacyflags");
    const AppPaths paths = PathsFor(directory);
    ConfigStore config(paths);
    AppSettings settings = AppSettings::FromConfig(config);

    const std::string legacy =
        "/GL -I\"C:\\Program Files\\SDK\" -lwinmm -DFOO=1 /link /DEBUG";
    settings.applyLegacyCustomFlags(legacy);
    const BuildPreset* active = settings.activePreset();
    REQUIRE(active != nullptr);
    CHECK(Contains(active->includeDirs, "C:\\Program Files\\SDK"));
    CHECK(Contains(active->libraries, "winmm"));
    CHECK(Contains(active->defines, "FOO=1"));
    CHECK(Contains(active->extraCompileFlags, "/GL"));
    // "/link" and "/DEBUG" are link switches: they must not become macros.
    CHECK_FALSE(Contains(active->defines, "EBUG"));
    // v1.4.1 (PRESET-R10-03 / BR-84): "/link" is a driver separator, never a
    // stored flag - keeping it in extraLinkFlags made the MSVC command line emit
    // `/link ... /link ...`. The actual linker switch stays link-only.
    CHECK_FALSE(Contains(active->extraLinkFlags, "/link"));
    CHECK_FALSE(Contains(active->extraCompileFlags, "/link"));
    CHECK(Contains(active->extraLinkFlags, "/DEBUG"));
    // The v1.3.0 flat view mirrors only the raw extra compile flags.
    CHECK(settings.activePresetFlagsText() == "/GL");
}

TEST_CASE("Legacy -L directories and -l libraries migrate to distinct fields",
          "[core][settings][preset][migration][libdirs][v141]") {
    const fs::path directory = MakeTempDirectory("libdirs");
    const AppPaths paths = PathsFor(directory);
    WriteRawConfig(paths, R"({
  "build": {
    "debugPreset": true,
    "customFlags": "-L\"C:\\Program Files\\SDK\\lib\" -LC:\\libs -Lrel -lwinmm -luser32 /LIBPATH:C:\\sdk\\lib /link /DEBUG:FULL"
  }
})");
    ConfigStore config(paths);
    std::string error;
    REQUIRE(config.load(&error));
    INFO("load error: " << error);
    const AppSettings settings = AppSettings::FromConfig(config);
    const BuildPreset* active = settings.activePreset();
    REQUIRE(active != nullptr);
    // v1.4.1 (BR-84): uppercase -L is a SEARCH DIRECTORY, lowercase -l is a
    // LIBRARY. v1.4.0 folded both into `libraries` (library dirs became dead
    // code) and the MSVC command then emitted -l<dir>.
    CHECK(Contains(active->libraryDirs, "C:\\Program Files\\SDK\\lib"));
    CHECK(Contains(active->libraryDirs, "C:\\libs"));
    CHECK(Contains(active->libraryDirs, "rel"));
    CHECK(Contains(active->libraries, "winmm"));
    CHECK(Contains(active->libraries, "user32"));
    CHECK_FALSE(Contains(active->libraries, "C:\\Program Files\\SDK\\lib"));
    CHECK_FALSE(Contains(active->libraries, "C:\\libs"));
    // T2.2 / BUILD-R11-01: MSVC's /LIBPATH is a SEARCH DIRECTORY, not a link
    // switch. The v1.4.1 code intercepted it before the libraryDirs branch, so
    // the branch was dead code and the raw /LIBPATH flag leaked into the link
    // command line.
    CHECK(Contains(active->libraryDirs, "C:\\sdk\\lib"));
    CHECK_FALSE(Contains(active->extraLinkFlags, "/LIBPATH:C:\\sdk\\lib"));
    // The linker separator itself is dropped, the real link switch stays link-only.
    CHECK_FALSE(Contains(active->extraLinkFlags, "/link"));
    CHECK(Contains(active->extraLinkFlags, "/DEBUG:FULL"));
    CHECK_FALSE(Contains(active->extraCompileFlags, "/DEBUG:FULL"));
}

TEST_CASE("Legacy /LIBPATH and mixed-case /link migrate once into libraryDirs",
          "[core][settings][preset][migration][libpath][r11]") {
    const fs::path directory = MakeTempDirectory("libpath-r11");
    const AppPaths paths = PathsFor(directory);
    ConfigStore config(paths);
    AppSettings settings = AppSettings::FromConfig(config);

    // T2.2 / BUILD-R11-01 / RAC-88: mixed-case `/lInK` must be ignored like
    // `/link`, and quoted / unquoted `/LIBPATH:` entries must reach the
    // structured search-directory list instead of the raw link flags.
    settings.applyLegacyCustomFlags(
        "/lInK /LIBPATH:\"C:\\lib\" /LIBPATH:\"D:\\a b\" /link /LINK /Link /DEBUG:FULL");
    const BuildPreset* active = settings.activePreset();
    REQUIRE(active != nullptr);
    CHECK(Contains(active->libraryDirs, "C:\\lib"));
    CHECK(Contains(active->libraryDirs, "D:\\a b"));
    CHECK_FALSE(Contains(active->libraryDirs, "C:\\lib\""));
    // No casing of `/link` survives anywhere and /LIBPATH is never duplicated as
    // a raw linker argument.
    for (const std::string& flags :
         {std::string("/link"), std::string("/LINK"), std::string("/Link"),
          std::string("/lInK")}) {
        CHECK_FALSE(Contains(active->extraLinkFlags, flags));
        CHECK_FALSE(Contains(active->extraCompileFlags, flags));
    }
    CHECK_FALSE(Contains(active->extraLinkFlags, "/LIBPATH:C:\\lib"));
    CHECK_FALSE(Contains(active->extraLinkFlags, "/LIBPATH:D:\\a b"));
    CHECK(Contains(active->extraLinkFlags, "/DEBUG:FULL"));
    CHECK_FALSE(Contains(active->extraCompileFlags, "/DEBUG:FULL"));

    // Re-applying the same legacy text must not duplicate the search dir.
    settings.applyLegacyCustomFlags("/lInK /LIBPATH:\"C:\\lib\" /link");
    active = settings.activePreset();
    REQUIRE(active != nullptr);
    CHECK(std::count(active->libraryDirs.begin(), active->libraryDirs.end(), "C:\\lib") == 1);
}

TEST_CASE("MSVC linker switches win over the generic /I and /D prefixes (BUILD-R12-01)",
          "[core][settings][preset][migration][linkflags][r12]") {
    const fs::path directory = MakeTempDirectory("linkflags-r12");
    const AppPaths paths = PathsFor(directory);
    ConfigStore config(paths);
    AppSettings settings = AppSettings::FromConfig(config);

    // RAC-94 / BR-103: the v1.4.2 generic `/I` and `/D` prefix rules tore these
    // five apart (includeDirs = MPLIB:out.lib / NCREMENTAL:NO, defines =
    // EFAULTLIB:... / YNAMICBASE / debug), so they never reached the linker and
    // Debug builds received bogus compiler inputs.
    settings.applyLegacyCustomFlags(
        "/IMPLIB:out.lib /INCREMENTAL:NO /DEFAULTLIB:user32.lib /DYNAMICBASE /debug");
    const BuildPreset* active = settings.activePreset();
    REQUIRE(active != nullptr);
    CHECK(Contains(active->extraLinkFlags, "/IMPLIB:out.lib"));
    CHECK(Contains(active->extraLinkFlags, "/INCREMENTAL:NO"));
    CHECK(Contains(active->extraLinkFlags, "/DEFAULTLIB:user32.lib"));
    CHECK(Contains(active->extraLinkFlags, "/DYNAMICBASE"));
    CHECK(Contains(active->extraLinkFlags, "/debug"));  // original casing preserved
    CHECK(active->extraLinkFlags.size() == 5);
    CHECK(active->includeDirs.empty());
    CHECK(active->defines.empty());
    CHECK(active->extraCompileFlags.empty());

    // Case-insensitive linker switches and the /DEBUG: variants, plus `/NXCOMPAT`
    // and `/DLL` which the generic prefixes would also have swallowed.
    settings.applyLegacyCustomFlags(
        "/implib:second.lib /Incremental:NO /DefaultLib:kernel32.lib /dynamicbase:NO "
        "/Debug /DEBUG:FULL /DEBUG:FASTLINK /NXCOMPAT /DLL");
    active = settings.activePreset();
    REQUIRE(active != nullptr);
    for (const char* flag : {"/implib:second.lib", "/Incremental:NO", "/DefaultLib:kernel32.lib",
                             "/dynamicbase:NO", "/Debug", "/DEBUG:FULL", "/DEBUG:FASTLINK",
                             "/NXCOMPAT", "/DLL"}) {
        CHECK(Contains(active->extraLinkFlags, flag));
    }
    CHECK(active->includeDirs.empty());
    CHECK(active->defines.empty());
    CHECK(active->extraCompileFlags.empty());

    // The generic single-letter rules still handle real compiler flags, and
    // /LIBPATH: keeps its dedicated libraryDirs branch (BUILD-R11-01).
    settings.applyLegacyCustomFlags("/Iextra /DEXTRA=1 /LIBPATH:C:\\sdk\\lib");
    active = settings.activePreset();
    REQUIRE(active != nullptr);
    CHECK(Contains(active->includeDirs, "extra"));
    CHECK(Contains(active->defines, "EXTRA=1"));
    CHECK(Contains(active->libraryDirs, "C:\\sdk\\lib"));
    CHECK_FALSE(Contains(active->extraLinkFlags, "/Iextra"));
    CHECK_FALSE(Contains(active->extraLinkFlags, "/DEXTRA=1"));
}

TEST_CASE("Quote-aware flag tokenizer keeps quoted paths intact",
          "[core][settings][preset][splitflags][v140]") {
    const std::vector<std::string> tokens =
        npide::SplitFlagText("-I\"C:\\Program Files\\SDK\" -DA=1 -I'C:\\a b' -o \"x y z.exe\"");
    REQUIRE(tokens.size() == 5);
    CHECK(tokens[0] == "-IC:\\Program Files\\SDK");
    CHECK(tokens[1] == "-DA=1");
    CHECK(tokens[2] == "-IC:\\a b");
    CHECK(tokens[3] == "-o");
    CHECK(tokens[4] == "x y z.exe");

    // Serializer re-quotes tokens containing spaces; the round trip is lossless.
    const std::string joined = npide::JoinFlagText(tokens);
    CHECK(npide::SplitFlagText(joined) == tokens);
    // The whole token is quoted ("-IC:\Program Files\SDK"), which Windows
    // CommandLineToArgvW yields as a single argument.
    CHECK(joined.find("\"-IC:\\Program Files\\SDK\"") != std::string::npos);

    // v1.4.1 (PRESET-R10-03 / BR-84): Windows path backslashes survive the
    // Join -> Split round trip (the v1.4.0 unescape swallowed `\P`/`\S`).
    const std::vector<std::string> windowsTokens = {
        "-IC:\\Program Files\\SDK\\include", "C:\\my libs\\x64", "-DNAME=\"a b\"",
        "D:\\a\\b\\c.lib"};
    const std::string windowsJoined = npide::JoinFlagText(windowsTokens);
    CHECK(npide::SplitFlagText(windowsJoined) == windowsTokens);
    // A literal backslash is preserved verbatim (no escape eating).
    CHECK(npide::SplitFlagText("\"C:\\Program Files\"")[0] == "C:\\Program Files");

    // Empty input -> no tokens; extra whitespace is ignored.
    CHECK(npide::SplitFlagText("").empty());
    CHECK(npide::SplitFlagText("   \t \r\n ").empty());
    CHECK(npide::SplitFlagText("a  b").size() == 2);
}
