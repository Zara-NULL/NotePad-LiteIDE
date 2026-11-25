// SPDX-License-Identifier: MIT
// T2.2 / SR-21 / RAC-65 regression tests for the Windows LSP admission path:
//   * ToolchainTrustPolicy must distinguish a真世界可写 DACL (Everyone / BUILTIN
//     Users may write) from the DEFAULT inherited "Authenticated Users: Modify"
//     ACL of Windows non-system drives. The old code rejected both, so every
//     server installed on D:\ / %APPDATA%\npm / .dotnet\tools was classified L3.
//   * probeExecutableIn must also find `.bat` servers (name -> .exe -> .cmd ->
//     .bat).
//   * npm/pip shim parsing must understand `%basedir%` and stay fail-closed for
//     non-Node batch files.
//   * resources/lsp/servers.json is embedded into the binary (standalone build)
//     and outranks automatic PATH discovery (用户手动 > servers.json > 自动探测).
#include "catch_amalgamated.hpp"

#include <windows.h>
#include <aclapi.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include "core/ConfigStore.hpp"
#include "core/PathUtil.hpp"
#include "core/ThreadPool.hpp"
#include "intelligence/DiagnosticBus.hpp"
#include "intelligence/LspManager.hpp"
#include "security/ToolchainTrustPolicy.hpp"
#include "intel_test_util.hpp"

#pragma warning(push)
#pragma warning(disable : 4244 4267 4456 4458 4459 4611 4820)
#include <nlohmann/json.hpp>
#pragma warning(pop)

using namespace npide;

namespace {

namespace fs = std::filesystem;
using json = nlohmann::json;

class ScopedDir {
public:
    explicit ScopedDir(std::string_view tag) {
        static std::uint64_t counter = 0;
        std::error_code error;
        const fs::path candidate = fs::current_path() /
                                   (std::string(tag) + "_" + std::to_string(::GetCurrentProcessId()) +
                                    "_" + std::to_string(counter++));
        fs::remove_all(candidate, error);
        error.clear();
        fs::create_directories(candidate, error);
        if (!error) path_ = candidate;
    }
    ~ScopedDir() {
        std::error_code error;
        if (!path_.empty()) fs::remove_all(path_, error);
    }
    ScopedDir(const ScopedDir&) = delete;
    ScopedDir& operator=(const ScopedDir&) = delete;
    const fs::path& path() const { return path_; }
    fs::path join(std::string_view name) const { return path_ / fs::path(std::string(name)); }

private:
    fs::path path_;
};

bool WriteFileBytes(const fs::path& file, std::string_view content) {
    std::error_code error;
    if (!file.parent_path().empty()) fs::create_directories(file.parent_path(), error);
    std::ofstream stream(file, std::ios::binary | std::ios::trunc);
    if (!stream) return false;
    stream.write(content.data(), static_cast<std::streamsize>(content.size()));
    return stream.good();
}

constexpr std::string_view kPePrologue = "MZ\x90\x00 fake pe image for probing";

bool MakeDirectoryAclSafe(const fs::path& directory) {
    HANDLE token = nullptr;
    if (::OpenProcessToken(::GetCurrentProcess(), TOKEN_QUERY, &token) == FALSE) return false;
    DWORD size = 0;
    ::GetTokenInformation(token, TokenUser, nullptr, 0, &size);
    std::vector<unsigned char> buffer(size);
    if (size == 0 ||
        ::GetTokenInformation(token, TokenUser, buffer.data(), size, &size) == FALSE) {
        ::CloseHandle(token);
        return false;
    }
    PSID userSid = reinterpret_cast<TOKEN_USER*>(buffer.data())->User.Sid;
    EXPLICIT_ACCESS_W access{};
    access.grfAccessPermissions = GENERIC_ALL;
    access.grfAccessMode = SET_ACCESS;
    access.grfInheritance = SUB_CONTAINERS_AND_OBJECTS_INHERIT;
    access.Trustee.TrusteeForm = TRUSTEE_IS_SID;
    access.Trustee.TrusteeType = TRUSTEE_IS_USER;
    access.Trustee.ptstrName = reinterpret_cast<LPWSTR>(userSid);
    PACL acl = nullptr;
    if (::SetEntriesInAclW(1, &access, nullptr, &acl) != ERROR_SUCCESS) {
        ::CloseHandle(token);
        return false;
    }
    std::wstring wide = directory.native();
    const DWORD result = ::SetNamedSecurityInfoW(
        wide.data(), SE_FILE_OBJECT,
        DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION, nullptr, nullptr, acl,
        nullptr);
    ::LocalFree(acl);
    ::CloseHandle(token);
    return result == ERROR_SUCCESS;
}

// Sets an explicit (protected, non-inherited) DACL with one write ACE for `sid`.
bool SetDirectoryWriteAce(const fs::path& directory, PSID sid) {
    EXPLICIT_ACCESS_W access{};
    access.grfAccessPermissions = FILE_GENERIC_WRITE | FILE_GENERIC_READ | FILE_GENERIC_EXECUTE;
    access.grfAccessMode = SET_ACCESS;
    access.grfInheritance = SUB_CONTAINERS_AND_OBJECTS_INHERIT;
    access.Trustee.TrusteeForm = TRUSTEE_IS_SID;
    access.Trustee.TrusteeType = TRUSTEE_IS_WELL_KNOWN_GROUP;
    access.Trustee.ptstrName = reinterpret_cast<LPWSTR>(sid);
    PACL acl = nullptr;
    if (::SetEntriesInAclW(1, &access, nullptr, &acl) != ERROR_SUCCESS) return false;
    std::wstring wide = directory.native();
    const DWORD result = ::SetNamedSecurityInfoW(
        wide.data(), SE_FILE_OBJECT,
        DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION, nullptr, nullptr, acl,
        nullptr);
    ::LocalFree(acl);
    return result == ERROR_SUCCESS;
}

class WellKnownSid {
public:
    WellKnownSid(WELL_KNOWN_SID_TYPE type) {
        std::vector<unsigned char> buffer(SECURITY_MAX_SID_SIZE);
        DWORD size = static_cast<DWORD>(buffer.size());
        if (::CreateWellKnownSid(type, nullptr, buffer.data(), &size) == FALSE) return;
        bytes_ = std::move(buffer);
    }
    PSID get() const { return bytes_.empty() ? nullptr : const_cast<unsigned char*>(bytes_.data()); }

private:
    std::vector<unsigned char> bytes_;
};

// Process-wide PATH guard so the embedded-manifest test cannot leak into others.
class ScopedPathEnv {
public:
    ScopedPathEnv() {
        wchar_t* old = nullptr;
        std::size_t length = 0;
        if (_wdupenv_s(&old, &length, L"PATH") == 0 && old != nullptr) {
            old_ = old;
        }
        std::free(old);
    }
    ~ScopedPathEnv() { _wputenv_s(L"PATH", old_.c_str()); }
    bool prepend(const fs::path& directory) {
        std::wstring combined = directory.native();
        if (!old_.empty()) {
            combined.push_back(L';');
            combined.append(old_);
        }
        return _wputenv_s(L"PATH", combined.c_str()) == 0;
    }

private:
    std::wstring old_;
};

}  // namespace

// ===========================================================================
// ACL semantics: 真世界可写 vs Windows 默认继承的 Authenticated Users:Modify
// ===========================================================================
TEST_CASE("ACL write scope distinguishes Everyone/Users from Authenticated Users",
          "[intel][lsp][security][acl]") {
    ScopedDir directory("npide_lsp_acl_scope");
    REQUIRE_FALSE(directory.path().empty());
    const fs::path candidate = directory.join("server.exe");
    REQUIRE(WriteFileBytes(candidate, kPePrologue));

    // 1) Everyone may write => 真世界可写; both the precise scope API and the
    //    L2 chain check must reject it.
    WellKnownSid everyone(WinWorldSid);
    REQUIRE(everyone.get() != nullptr);
    REQUIRE(SetDirectoryWriteAce(directory.path(), everyone.get()));
    CHECK(ToolchainTrustPolicy::aclWriteScope(directory.path()) ==
          ToolchainTrustPolicy::AclWriteScope::World);
    std::string reason;
    CHECK_FALSE(ToolchainTrustPolicy::aclSafeUpToRoot(candidate, {directory.path()}, {}, &reason,
                                                      /*rejectAuthenticatedUsersWrite=*/false));
    INFO("world reason: " << reason);

    // 2) Only Authenticated Users:Modify (the DEFAULT inherited ACE on a
    //    non-system drive root) => NOT world-writable. The L2 default accepts it,
    //    the strict variant still rejects it.
    WellKnownSid authenticatedUsers(WinAuthenticatedUserSid);
    REQUIRE(authenticatedUsers.get() != nullptr);
    REQUIRE(SetDirectoryWriteAce(directory.path(), authenticatedUsers.get()));
    CHECK(ToolchainTrustPolicy::aclWriteScope(directory.path()) ==
          ToolchainTrustPolicy::AclWriteScope::AuthenticatedUsers);
    CHECK(ToolchainTrustPolicy::aclSafeUpToRoot(candidate, {directory.path()}, {}, &reason,
                                                /*rejectAuthenticatedUsersWrite=*/false));
    CHECK_FALSE(ToolchainTrustPolicy::aclSafeUpToRoot(candidate, {directory.path()}, {}, &reason,
                                                      /*rejectAuthenticatedUsersWrite=*/true));

    // 3) Owner-only protected ACL => safe under both semantics.
    REQUIRE(MakeDirectoryAclSafe(directory.path()));
    CHECK(ToolchainTrustPolicy::aclWriteScope(directory.path()) ==
          ToolchainTrustPolicy::AclWriteScope::Safe);
    CHECK(ToolchainTrustPolicy::aclSafeUpToRoot(candidate, {directory.path()}, {}, &reason,
                                                /*rejectAuthenticatedUsersWrite=*/false));
    CHECK(ToolchainTrustPolicy::aclSafeUpToRoot(candidate, {directory.path()}, {}, &reason,
                                                /*rejectAuthenticatedUsersWrite=*/true));

    // classify(): an Authenticated-Users-writable user tool root is L2 (allowed),
    // while a everyone-writable one stays L3 (blocked).
    REQUIRE(SetDirectoryWriteAce(directory.path(), authenticatedUsers.get()));
    ToolchainTrustContext context;
    context.userToolRoots = {directory.path()};
    ToolchainTrustPolicy policy(context);
    const TrustVerdict accepted = policy.classify(candidate);
    INFO("AU-only classify: " << accepted.reason);
    CHECK(accepted.level == TrustLevel::L2User);
    CHECK(accepted.executionAllowed);

    REQUIRE(SetDirectoryWriteAce(directory.path(), everyone.get()));
    const TrustVerdict rejected = policy.classify(candidate);
    INFO("world classify: " << rejected.reason);
    CHECK(rejected.level == TrustLevel::L3Untrusted);
    CHECK_FALSE(rejected.executionAllowed);
}

// ===========================================================================
// .bat probing + %basedir% shim parsing
// ===========================================================================
TEST_CASE("probeExecutableIn finds .bat servers and prefers .exe/.cmd",
          "[intel][lsp][probe][bat]") {
    ScopedDir directory("npide_lsp_bat_probe");
    REQUIRE_FALSE(directory.path().empty());
    CHECK(LspManager::probeExecutableIn(directory.path(), "pylsp").empty());

    REQUIRE(WriteFileBytes(directory.join("pylsp.bat"), "@echo off\r\n"));
    CHECK(LspManager::probeExecutableIn(directory.path(), "pylsp") == directory.join("pylsp.bat"));

    // .cmd wins over .bat (probe order name -> .exe -> .cmd -> .bat).
    REQUIRE(WriteFileBytes(directory.join("pylsp.cmd"), "@echo off\r\n"));
    CHECK(LspManager::probeExecutableIn(directory.path(), "pylsp") == directory.join("pylsp.cmd"));
    // .exe wins over both batch suffixes.
    REQUIRE(WriteFileBytes(directory.join("pylsp.exe"), kPePrologue));
    CHECK(LspManager::probeExecutableIn(directory.path(), "pylsp") == directory.join("pylsp.exe"));
}

TEST_CASE("batch shim parser understands %basedir% and fails closed for non-Node shims",
          "[intel][lsp][shim][basedir]") {
    ScopedDir directory("npide_lsp_basedir_shim");
    REQUIRE_FALSE(directory.path().empty());
    REQUIRE(WriteFileBytes(directory.join("pkg").append("cli.js"), "console.log('cli');\n"));
    REQUIRE(WriteFileBytes(directory.join("node.exe"), kPePrologue));
    // %basedir% is the pip/poetry/cargo launcher spelling of the script dir.
    REQUIRE(WriteFileBytes(directory.join("pylsp.cmd"),
                           "@echo off\r\n\"%basedir%\\pkg\\cli.js\" %*\r\n"));
    const std::optional<LaunchSpec> resolved = LspManager::ResolveBatchShim(
        directory.join("pylsp.cmd"), {"--stdio"});
    REQUIRE(resolved.has_value());
    CHECK(path::EqualI(path::PathToUtf8(resolved->program),
                       path::PathToUtf8(LspManager::probeExecutableIn(directory.path(), "node"))));
    REQUIRE(resolved->arguments.size() == 2);
    CHECK(path::EqualI(path::PathToUtf8(resolved->arguments.front()),
                       path::PathToUtf8(directory.join("pkg").append("cli.js"))));
    CHECK(resolved->arguments.back() == "--stdio");

    // A non-Node batch file (no quoted .js entry) must fail closed: RED-05 forbids
    // a cmd.exe fallback.
    REQUIRE(WriteFileBytes(directory.join("toolexe.bat"),
                           "@echo off\r\n\"%basedir%\\pkg\\tool.exe\" %*\r\n"));
    CHECK_FALSE(LspManager::ResolveBatchShim(directory.join("toolexe.bat"), {}).has_value());
}

// ===========================================================================
// Embedded servers.json fallback + priority (manual > manifest > auto probe)
// ===========================================================================
TEST_CASE("embedded servers.json is available and outranks automatic discovery",
          "[intel][lsp][manifest][embedded]") {
    // 1) The embedded payload exists and is a valid manifest.
    const std::string_view embedded = LspManager::embeddedServersJson();
    REQUIRE_FALSE(embedded.empty());
    const json manifest = json::parse(std::string(embedded), nullptr, false);
    REQUIRE(manifest.is_object());
    REQUIRE(manifest.contains("servers"));
    REQUIRE(manifest["servers"].is_array());
    REQUIRE(manifest["servers"].size() >= 8);
    // The embedded python entry must keep its explicit "--stdio" args.
    bool pythonHasStdio = false;
    for (const json& entry : manifest["servers"]) {
        if (entry.value("language", std::string()) != "python") continue;
        if (!entry.contains("args") || !entry["args"].is_array()) continue;
        for (const json& arg : entry["args"]) {
            if (arg.is_string() && arg.get<std::string>() == "--stdio") pythonHasStdio = true;
        }
    }
    CHECK(pythonHasStdio);

    // 2) No external resources/lsp/servers.json in the fixture => discovery must
    //    fall back to the embedded manifest. A fake PATH server makes the entry
    //    resolvable; it still has to pass the L2 trust policy.
    ScopedDir l2("npide_lsp_embedded_l2");
    REQUIRE_FALSE(l2.path().empty());
    REQUIRE(MakeDirectoryAclSafe(l2.path()));
    const fs::path fakePython = l2.path() / L"pyright-langserver.exe";
    REQUIRE(WriteFileBytes(fakePython, kPePrologue));

    ScopedDir fixture("npide_lsp_embedded_fixture");
    REQUIRE_FALSE(fixture.path().empty());
    ScopedPathEnv pathGuard;
    REQUIRE(pathGuard.prepend(l2.path()));

    AppPaths paths;
    paths.exeDir = fixture.path();
    paths.baseDir = fixture.path();
    ThreadPool pool(2, "intel-lsp-embedded");
    auto bus = std::make_shared<DiagnosticBus>();
    LspManager manager(pool, paths, bus);
    std::atomic<bool> done{false};
    std::vector<DiscoveredLspServer> discovered;
    manager.discoverAsync([&discovered, &done](std::vector<DiscoveredLspServer> servers) {
        discovered = std::move(servers);
        done.store(true);
    });
    npide::test::waitForBackground(30000, [&done]() { return done.load(); });
    REQUIRE(done.load());

    std::size_t embeddedIndex = discovered.size();
    for (std::size_t index = 0; index < discovered.size(); ++index) {
        const DiscoveredLspServer& server = discovered[index];
        if (server.language != LanguageId::Python) continue;
        INFO("python candidate source=" << server.source << " priority=" << server.priority
                                        << " exe=" << path::PathToUtf8(server.executable));
        if (server.source.find("embedded-manifest") != std::string::npos) embeddedIndex = index;
    }
    REQUIRE(embeddedIndex < discovered.size());  // embedded manifest fallback worked
    // The PATH-discovered install keeps its automatic source label AND is marked
    // as manifest-provided (priority 1) so its explicit args survive.
    CHECK(discovered[embeddedIndex].priority == 1);
    CHECK(discovered[embeddedIndex].source.find("PATH") != std::string::npos);
    CHECK(discovered[embeddedIndex].hasExplicitArgs);
    CHECK(discovered[embeddedIndex].arguments.size() == 1);
    // 用户手动 > servers.json > 自动探测: selectPreferredServerIndex prefers the
    // manifest entry over a lower-priority automatic one.
    CHECK(LspManager::selectPreferredServerIndex(discovered, LanguageId::Python) ==
          embeddedIndex);
    std::vector<DiscoveredLspServer> synthetic;
    DiscoveredLspServer automatic;
    automatic.language = LanguageId::Python;
    automatic.available = true;
    automatic.priority = 0;
    DiscoveredLspServer manifestEntry = automatic;
    manifestEntry.priority = 1;
    synthetic.push_back(automatic);
    synthetic.push_back(manifestEntry);
    CHECK(LspManager::selectPreferredServerIndex(synthetic, LanguageId::Python) == 1);
    manifestEntry.available = false;
    synthetic[1] = manifestEntry;
    CHECK(LspManager::selectPreferredServerIndex(synthetic, LanguageId::Python) == 0);
    manager.shutdown();
}
