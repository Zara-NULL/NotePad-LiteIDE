// SPDX-License-Identifier: MIT
// WorkspaceTrust / SB-I01 unittest: restricted-by-default, inheritance,
// persistence and capability gating.

#include <windows.h>

#include <filesystem>
#include <string>

#include "catch_amalgamated.hpp"
#include "core/ConfigStore.hpp"
#include "core/StringUtil.hpp"
#include "sec_test_support.hpp"
#include "security/WorkspaceTrust.hpp"

using npide::AppPaths;
using npide::TrustCapabilities;
using npide::WorkspaceTrust;
using npide::test::PathFromUtf8;
using npide::test::ReadTextFile;
using npide::test::TempDirectory;
using npide::test::WriteTextFile;

namespace {

AppPaths MakePaths(const std::filesystem::path& base) {
    AppPaths paths;
    paths.baseDir = base;
    paths.localDir = base / L"local";
    paths.trustFile = base / L"trusted_workspaces.json";
    paths.configFile = base / L"config.json";
    return paths;
}

bool CreateDirectoryChecked(const std::filesystem::path& path) {
    std::error_code ec;
    std::filesystem::create_directories(path, ec);
    return std::filesystem::is_directory(path);
}

}  // namespace

TEST_CASE("WorkspaceTrust starts in restricted mode", "[security][trust]") {
    TempDirectory temp;
    const AppPaths paths = MakePaths(temp.path());
    const std::filesystem::path workspace = temp.path() / L"project";
    REQUIRE(CreateDirectoryChecked(workspace));

    WorkspaceTrust trust(paths);
    std::string error;
    REQUIRE(trust.load(&error));
    CHECK(error.empty());
    CHECK_FALSE(trust.isTrusted(workspace));

    const TrustCapabilities capabilities = trust.capabilities(workspace);
    CHECK_FALSE(capabilities.trusted);
    CHECK_FALSE(capabilities.allowBuild);
    CHECK_FALSE(capabilities.allowWorkspaceConfig);
    CHECK_FALSE(capabilities.allowExternalLsp);
    CHECK_FALSE(capabilities.allowAutoRun);
    CHECK_FALSE(capabilities.reason.empty());

    // No file is required for the first run: the trust list starts empty.
    CHECK_FALSE(std::filesystem::exists(paths.trustFile));
}

TEST_CASE("WorkspaceTrust inherits to sub-directories only", "[security][trust]") {
    TempDirectory temp;
    const AppPaths paths = MakePaths(temp.path());
    const std::filesystem::path workspace = temp.path() / L"project";
    const std::filesystem::path nested = workspace / L"src" / L"deep";
    const std::filesystem::path sibling = temp.path() / L"other";
    REQUIRE(CreateDirectoryChecked(nested));
    REQUIRE(CreateDirectoryChecked(sibling));

    WorkspaceTrust trust(paths);
    std::string error;
    REQUIRE(trust.load(&error));

    trust.trust(workspace);
    CHECK(trust.isTrusted(workspace));
    CHECK(trust.isTrusted(nested));
    CHECK(trust.isTrusted(workspace / L"src" / L"missing-dir"));
    CHECK_FALSE(trust.isTrusted(sibling));
    CHECK_FALSE(trust.isTrusted(temp.path()));

    const TrustCapabilities trustedCaps = trust.capabilities(nested);
    CHECK(trustedCaps.trusted);
    CHECK(trustedCaps.allowBuild);
    CHECK(trustedCaps.allowWorkspaceConfig);
    CHECK(trustedCaps.allowExternalLsp);
    CHECK(trustedCaps.allowAutoRun);

    // Untrusting the root revokes the inherited capability everywhere.
    trust.untrust(workspace);
    CHECK_FALSE(trust.isTrusted(nested));
    CHECK_FALSE(trust.capabilities(nested).allowBuild);

    trust.trust(workspace);
    trust.trust(workspace);  // idempotent
    CHECK(trust.trustedRoots().size() == 1);
    trust.clear();
    CHECK(trust.trustedRoots().empty());
    CHECK_FALSE(trust.isTrusted(workspace));
}

TEST_CASE("WorkspaceTrust persists the normalized trust list", "[security][trust]") {
    TempDirectory temp;
    const AppPaths paths = MakePaths(temp.path());
    const std::filesystem::path workspace = temp.path() / L"PersistenceProject";
    REQUIRE(CreateDirectoryChecked(workspace));

    {
        WorkspaceTrust trust(paths);
        std::string error;
        REQUIRE(trust.load(&error));
        trust.trust(workspace);
        REQUIRE(trust.save(&error));
        CHECK(error.empty());
    }

    REQUIRE(std::filesystem::exists(paths.trustFile));
    const std::string json = ReadTextFile(paths.trustFile);
    CHECK(json.find("trustedRoots") != std::string::npos);
    CHECK(json.find("persistenceproject") != std::string::npos);  // lower-cased on disk
    CHECK(json.find("PersistenceProject") == std::string::npos);

    WorkspaceTrust reloaded(paths);
    std::string error;
    REQUIRE(reloaded.load(&error));
    CHECK(reloaded.isTrusted(workspace));
    CHECK(reloaded.isTrusted(workspace / L"sub"));
    CHECK_FALSE(reloaded.isTrusted(temp.path() / L"other"));
    REQUIRE(reloaded.trustedRoots().size() == 1);

    // Corrupt trust file: load reports the problem instead of trusting anything.
    REQUIRE(WriteTextFile(paths.trustFile, "{ this is not json"));
    WorkspaceTrust corrupted(paths);
    std::string corruptError;
    CHECK_FALSE(corrupted.load(&corruptError));
    CHECK_FALSE(corruptError.empty());
    CHECK_FALSE(corrupted.isTrusted(workspace));
}

TEST_CASE("WorkspaceTrust normalizeRoot uses canonical lower-case form", "[security][trust]") {
    TempDirectory temp;
    const std::filesystem::path mixed = temp.path() / L"CanonicalDir";
    REQUIRE(CreateDirectoryChecked(mixed));

    const std::string normalized = WorkspaceTrust::normalizeRoot(mixed);
    REQUIRE_FALSE(normalized.empty());
    CHECK(normalized == npide::str::ToLowerAscii(normalized));
    CHECK(normalized.find("canonicaldir") != std::string::npos);
    CHECK(WorkspaceTrust::normalizeRoot(mixed) == WorkspaceTrust::normalizeRoot(mixed / L"."));
    CHECK(WorkspaceTrust::normalizeRoot(std::filesystem::path()).empty());
}

// v1.0.1 R2.2 / SR-07: trust-list persistence must keep Chinese root names.
TEST_CASE("WorkspaceTrust persists Chinese workspace roots", "[security][trust][utf8]") {
    TempDirectory temp;
    const AppPaths paths = MakePaths(temp.path());
    const std::filesystem::path workspace = temp.path() / L"中文项目 根目录";
    REQUIRE(CreateDirectoryChecked(workspace));

    {
        WorkspaceTrust trust(paths);
        std::string error;
        REQUIRE(trust.load(&error));
        trust.trust(workspace);
        CHECK(trust.isTrusted(workspace));
        CHECK(trust.capabilities(workspace).trusted);
        REQUIRE(trust.save(&error));
        CHECK(error.empty());
    }
    const std::string json = ReadTextFile(paths.trustFile);
    CHECK(json.find("中文项目") != std::string::npos);
    CHECK(json.find('?') == std::string::npos);

    WorkspaceTrust reloaded(paths);
    std::string error;
    REQUIRE(reloaded.load(&error));
    CHECK(reloaded.isTrusted(workspace));
    CHECK(reloaded.isTrusted(workspace / L"子目录"));
}
