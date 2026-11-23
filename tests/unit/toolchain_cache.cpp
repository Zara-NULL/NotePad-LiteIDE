// SPDX-License-Identifier: MIT
// ToolchainCache: snapshot/env round-trip, fingerprint invalidation, atomicity.
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>

#include "catch_amalgamated.hpp"
#include "core/ConfigStore.hpp"  // AppPaths completeness for toolchain headers
#include "toolchain/ToolchainCache.hpp"

#include "toolchain_test_support.hpp"

using npide::AppPaths;
using npide::CacheValidation;
using npide::ToolchainCache;
using npide::ToolchainInfo;
using npide::ToolchainKind;
using npide::ToolchainSnapshot;
using npide::test::makeAppPaths;
using npide::test::makePlaceholderFile;
using npide::test::TempDirectory;

namespace {

ToolchainInfo makeToolchain(const std::filesystem::path& executable) {
    ToolchainInfo info;
    info.id = "msvc-19.51.36260-x64-test";
    info.name = "MSVC 19.51.36260 x64 (VS 2026)";
    info.kind = ToolchainKind::Msvc;
    info.family = npide::CompilerFamily::Msvc;
    info.trust = npide::TrustLevel::L1System;
    info.trustReason = "unit test";
    info.version = "19.51.36260";
    info.arch = npide::TargetArch::X64;
    info.root = executable.parent_path().parent_path();
    info.binDirectory = executable.parent_path();
    info.tools[ToolchainKind::Msvc] = executable;
    info.includeDirectories.push_back(info.root / L"include");
    info.libraryDirectories.push_back(info.root / L"lib" / L"x64");
    info.preprocessorDefines = {"_WIN32", "_WIN64", "_MSC_VER=1951"};
    info.standardVersion = "c++20";
    info.installSource = "vswhere";
    info.fingerprint = npide::computeToolchainFingerprint(executable);
    info.valid = true;
    return info;
}

ToolchainSnapshot makeSnapshot(const ToolchainInfo& info) {
    ToolchainSnapshot snapshot;
    snapshot.createdAt = "2026-11-23T04:00:00Z";
    snapshot.hostArch = "x64";
    snapshot.osVersion = "10.0.26200";
    snapshot.schemaVersion = "1";
    snapshot.toolchains.push_back(info);
    return snapshot;
}

bool hasTempFileLeftover(const std::filesystem::path& directory) {
    std::error_code error;
    for (const auto& entry : std::filesystem::directory_iterator(directory, error)) {
        if (error) {
            return false;
        }
        const std::wstring name = entry.path().filename().wstring();
        if (name.size() > 4 && name.compare(name.size() - 4, 4, L".tmp") == 0) {
            return true;
        }
    }
    return false;
}

}  // namespace

TEST_CASE("ToolchainCache snapshot round trip keeps every field", "[toolchain][cache]") {
    TempDirectory temp("cache_roundtrip");
    temp.ensureDirectory("vs/bin");
    const std::filesystem::path fakeCl = makePlaceholderFile(temp.child("vs/bin/cl.exe"));
    const ToolchainInfo info = makeToolchain(fakeCl);
    REQUIRE_FALSE(info.fingerprint.empty());
    const ToolchainSnapshot snapshot = makeSnapshot(info);

    const AppPaths paths = makeAppPaths(temp.child("app"));
    ToolchainCache cache(paths);
    std::string error;
    REQUIRE(cache.save(snapshot, &error));
    CHECK(error.empty());
    CHECK(std::filesystem::exists(paths.toolchainCacheFile));
    CHECK_FALSE(hasTempFileLeftover(paths.toolchainCacheFile.parent_path()));

    ToolchainCache reader(paths);
    CacheValidation validation;
    std::string loadError;
    const std::optional<ToolchainSnapshot> loaded = reader.load(&loadError, &validation);
    REQUIRE(loaded.has_value());
    CHECK(validation.valid);
    CHECK(loadError.empty());
    REQUIRE(loaded->toolchains.size() == 1);
    const ToolchainInfo& restored = loaded->toolchains.front();
    CHECK(restored.id == info.id);
    CHECK(restored.name == info.name);
    CHECK(restored.kind == ToolchainKind::Msvc);
    CHECK(restored.family == npide::CompilerFamily::Msvc);
    CHECK(restored.trust == npide::TrustLevel::L1System);
    CHECK(restored.version == info.version);
    CHECK(restored.arch == npide::TargetArch::X64);
    CHECK(restored.fingerprint == info.fingerprint);
    REQUIRE(restored.tools.count(ToolchainKind::Msvc) == 1);
    CHECK(restored.tools.at(ToolchainKind::Msvc) == fakeCl);
    CHECK(restored.includeDirectories == info.includeDirectories);
    CHECK(restored.libraryDirectories == info.libraryDirectories);
    CHECK(restored.preprocessorDefines == info.preprocessorDefines);
    CHECK(loaded->createdAt == snapshot.createdAt);
    CHECK(loaded->hostArch == "x64");
    CHECK(loaded->osVersion == snapshot.osVersion);
    CHECK(reader.lastLoadMicroseconds() > 0);
    CHECK(reader.lastLoadMicroseconds() < 50'000);
}

TEST_CASE("ToolchainCache save creates the cache directory", "[toolchain][cache]") {
    TempDirectory temp("cache_mkdir");
    makePlaceholderFile(temp.child("vs/bin/cl.exe"));
    const AppPaths paths = makeAppPaths(temp.child("app"));
    std::error_code error;
    std::filesystem::remove_all(paths.cacheDir, error);
    REQUIRE_FALSE(std::filesystem::exists(paths.cacheDir));

    ToolchainCache cache(paths);
    std::string saveError;
    CHECK(cache.save(makeSnapshot(makeToolchain(temp.child("vs/bin/cl.exe"))), &saveError));
    CHECK(std::filesystem::exists(paths.toolchainCacheFile));
}

TEST_CASE("ToolchainCache rejects a changed or deleted executable fingerprint",
          "[toolchain][cache]") {
    TempDirectory temp("cache_fingerprint");
    const std::filesystem::path fakeCl = makePlaceholderFile(temp.child("vs/bin/cl.exe"));
    const ToolchainSnapshot snapshot = makeSnapshot(makeToolchain(fakeCl));
    const AppPaths paths = makeAppPaths(temp.child("app"));
    ToolchainCache cache(paths);
    std::string error;
    REQUIRE(cache.save(snapshot, &error));

    CacheValidation validation = ToolchainCache::validate(snapshot);
    CHECK(validation.valid);

    {
        std::ofstream stream(fakeCl, std::ios::binary | std::ios::app);
        stream << "tampered payload";
    }
    validation = ToolchainCache::validate(snapshot);
    CHECK_FALSE(validation.valid);
    CHECK_FALSE(validation.reason.empty());

    std::error_code removeError;
    std::filesystem::remove(fakeCl, removeError);
    REQUIRE_FALSE(std::filesystem::exists(fakeCl));
    validation = ToolchainCache::validate(snapshot);
    CHECK_FALSE(validation.valid);
    CHECK(validation.reason.find("缺失") != std::string::npos);
}

TEST_CASE("ToolchainCache tolerates legacy snapshots without fingerprints",
          "[toolchain][cache]") {
    TempDirectory temp("cache_legacy");
    const std::filesystem::path fakeCl = makePlaceholderFile(temp.child("vs/bin/cl.exe"));
    ToolchainInfo info = makeToolchain(fakeCl);
    info.fingerprint.clear();
    ToolchainSnapshot snapshot = makeSnapshot(info);
    CHECK(ToolchainCache::validate(snapshot).valid);

    std::error_code removeError;
    std::filesystem::remove(fakeCl, removeError);
    CHECK_FALSE(ToolchainCache::validate(snapshot).valid);
}

TEST_CASE("ToolchainCache reports corrupt cache files", "[toolchain][cache]") {
    TempDirectory temp("cache_corrupt");
    const AppPaths paths = makeAppPaths(temp.child("app"));
    std::filesystem::create_directories(paths.toolchainCacheFile.parent_path());
    {
        std::ofstream stream(paths.toolchainCacheFile, std::ios::binary | std::ios::trunc);
        stream << "{ this is not json";
    }
    ToolchainCache cache(paths);
    std::string error;
    CacheValidation validation;
    const std::optional<ToolchainSnapshot> loaded = cache.load(&error, &validation);
    CHECK_FALSE(loaded.has_value());
    CHECK_FALSE(validation.valid);
    CHECK_FALSE(error.empty());

    // A directory where the cache file is expected must fail cleanly too.
    std::error_code removeError;
    std::filesystem::remove(paths.toolchainCacheFile, removeError);
    std::filesystem::create_directories(paths.toolchainCacheFile, removeError);
    std::string saveError;
    CHECK_FALSE(cache.save(makeSnapshot(makeToolchain(temp.child("vs/bin/cl.exe"))), &saveError));
    CHECK_FALSE(saveError.empty());
}

TEST_CASE("ToolchainCache stores MSVC environment snapshots separately",
          "[toolchain][cache][env]") {
    TempDirectory temp("cache_env");
    const AppPaths paths = makeAppPaths(temp.child("app"));
    ToolchainCache cache(paths);
    REQUIRE(cache.snapshotPath() != cache.environmentPath());

    const std::map<std::string, std::string> environment = {
        {"PATH", "C:\\vs\\bin;C:\\Windows\\system32"},
        {"INCLUDE", "C:\\vs\\include;C:\\sdk\\ucrt"},
        {"LIB", "C:\\vs\\lib\\x64"},
        {"VCToolsInstallDir", "C:\\vs\\VC\\Tools\\MSVC\\14.51.36231\\"},
    };
    std::string error;
    REQUIRE(cache.saveEnvironmentSnapshot("msvc-test", environment, "fp-1", &error));
    CHECK(std::filesystem::exists(cache.environmentPath()));

    const std::optional<std::map<std::string, std::string>> restored =
        cache.loadEnvironmentSnapshot("msvc-test", "fp-1");
    REQUIRE(restored.has_value());
    CHECK(*restored == environment);
    CHECK_FALSE(cache.loadEnvironmentSnapshot("msvc-test", "fp-2").has_value());
    CHECK_FALSE(cache.loadEnvironmentSnapshot("other", "fp-1").has_value());

    // A second entry must merge without dropping the first one.
    REQUIRE(cache.saveEnvironmentSnapshot("msvc-test-2", environment, "fp-2", &error));
    CHECK(cache.loadEnvironmentSnapshot("msvc-test", "fp-1").has_value());
    CHECK(cache.loadEnvironmentSnapshot("msvc-test-2", "fp-2").has_value());
}

TEST_CASE("ToolchainCache invalidate removes the snapshot", "[toolchain][cache]") {
    TempDirectory temp("cache_invalidate");
    makePlaceholderFile(temp.child("vs/bin/cl.exe"));
    const AppPaths paths = makeAppPaths(temp.child("app"));
    ToolchainCache cache(paths);
    std::string error;
    REQUIRE(cache.save(makeSnapshot(makeToolchain(temp.child("vs/bin/cl.exe"))), &error));
    REQUIRE(std::filesystem::exists(paths.toolchainCacheFile));

    cache.invalidate();
    CHECK_FALSE(std::filesystem::exists(paths.toolchainCacheFile));
    CacheValidation validation;
    CHECK_FALSE(cache.load(&error, &validation).has_value());
}

TEST_CASE("ToolchainCache environment cache timing stays far below 10 ms",
          "[toolchain][cache][env]") {
    TempDirectory temp("cache_timing");
    const AppPaths paths = makeAppPaths(temp.child("app"));
    ToolchainCache cache(paths);
    std::map<std::string, std::string> environment;
    for (int index = 0; index < 40; ++index) {
        environment["VAR_" + std::to_string(index)] = std::string(120, 'x');
    }
    std::string error;
    REQUIRE(cache.saveEnvironmentSnapshot("msvc-timing", environment, "fp-timing", &error));

    // Warm path: repeat to avoid single-shot file-system / sandbox jitter.
    std::uint64_t bestMicros = UINT64_MAX;
    for (int attempt = 0; attempt < 5; ++attempt) {
        const auto began = std::chrono::steady_clock::now();
        const std::optional<std::map<std::string, std::string>> attemptSnapshot =
            cache.loadEnvironmentSnapshot("msvc-timing", "fp-timing");
        const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(
                                 std::chrono::steady_clock::now() - began)
                                 .count();
        REQUIRE(attemptSnapshot.has_value());
        bestMicros = std::min(bestMicros, static_cast<std::uint64_t>(elapsed));
    }
    INFO("best environment cache load: " << bestMicros << " us");
    CHECK(bestMicros < 10'000);
}
