// SPDX-License-Identifier: MIT
// v1.4.1 (ACP-R10-01 / SR-24 / BR-85 / RAC-74): ACP agent self-discovery.
//
// Every probe runs against a completely fabricated local environment: a scratch
// %APPDATA%/%LOCALAPPDATA%/%USERPROFILE% tree, a fake Zed registration, a fake
// `~/.acp/agents.json`, a fake IDE manifest, and a fake npm `.cmd` shim on a
// fake PATH. No network is touched (RED-11; the source scan below pins it).
#include <windows.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

#include "acp/AcpDiscovery.hpp"
#include "catch_amalgamated.hpp"
#include "core/Encoding.hpp"
#include "core/PathUtil.hpp"
#include "security/Limits.hpp"

namespace fs = std::filesystem;
using namespace npide::acp;

namespace {

std::string ExeDirectory() {
    wchar_t buffer[MAX_PATH * 2]{};
    ::GetModuleFileNameW(nullptr, buffer, static_cast<DWORD>(std::size(buffer)));
    return npide::path::PathToUtf8(fs::path(std::wstring(buffer)).parent_path());
}

std::string UniqueName(const char* prefix) {
    return std::string(prefix) + "-" + std::to_string(::GetTickCount64()) + "-" +
           std::to_string(::GetCurrentProcessId());
}

void WriteText(const fs::path& path, std::string_view content) {
    std::error_code ec;
    fs::create_directories(path.parent_path(), ec);
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    output.write(content.data(), static_cast<std::streamsize>(content.size()));
}

// Windows paths use a backslash, which is an escape character in JSON; use
// forward slashes so the fabricated manifests are valid JSON (Win32 accepts
// both separators).
std::string JsonPath(const fs::path& path) {
    std::string utf8 = npide::path::PathToUtf8(path);
    for (char& c : utf8) {
        if (c == '\\') c = '/';
    }
    return utf8;
}

// Saves/restores one process environment variable for the fixture lifetime.
class ScopedEnvironmentVariable {
public:
    explicit ScopedEnvironmentVariable(const wchar_t* name) : name_(name) {
        std::array<wchar_t, 32768> buffer{};
        const DWORD length = ::GetEnvironmentVariableW(
            name, buffer.data(), static_cast<DWORD>(buffer.size()));
        hadValue_ = length > 0 && length < buffer.size();
        if (hadValue_) previous_.assign(buffer.data(), length);
    }
    ~ScopedEnvironmentVariable() {
        ::SetEnvironmentVariableW(name_, hadValue_ ? previous_.c_str() : nullptr);
    }
    void Set(const std::string& utf8Value) {
        const std::wstring wide = npide::Utf8ToWide(utf8Value);
        ::SetEnvironmentVariableW(name_, wide.c_str());
    }

private:
    const wchar_t* name_;
    std::wstring previous_;
    bool hadValue_ = false;
};

struct DiscoveryFixture {
    fs::path base;
    fs::path appdata;
    fs::path localAppData;
    fs::path userProfile;
    fs::path workspace;
    fs::path bin;
    fs::path npm;
    fs::path zedExternal;
    ScopedEnvironmentVariable envAppData{L"APPDATA"};
    ScopedEnvironmentVariable envLocalAppData{L"LOCALAPPDATA"};
    ScopedEnvironmentVariable envUserProfile{L"USERPROFILE"};
    ScopedEnvironmentVariable envPath{L"PATH"};

    DiscoveryFixture() {
        base = fs::path(npide::path::PathFromUtf8(ExeDirectory())) / UniqueName("npide-acp-disc");
        appdata = base / "appdata";
        localAppData = base / "localappdata";
        userProfile = base / "userprofile";
        workspace = base / "workspace";
        bin = base / "bin";
        npm = base / "npm";
        zedExternal = localAppData / "Zed" / "external_agents";
        std::error_code ec;
        fs::create_directories(workspace / "src", ec);

        // --- IDE user manifest: %APPDATA%\NotePad-LiteIDE\acp-agents.json
        WriteText(bin / "user-agent.exe", "MZ user agent");
        WriteText(appdata / "NotePad-LiteIDE" / "acp-agents.json",
                  std::string("{\"version\":1,\"agents\":[") +
                      "{\"id\":\"user-agent\",\"name\":\"User Agent\"," +
                      "\"program\":\"" + JsonPath(bin / "user-agent.exe") +
                      "\",\"args\":[\"--user\"]}]}");
        // --- ~/.acp/agents.json
        WriteText(bin / "acp-user.exe", "MZ acp user");
        WriteText(userProfile / ".acp" / "agents.json",
                  std::string("{\"agents\":[{\"id\":\"acp-user\",\"name\":\"ACP User\",") +
                      "\"command\":\"" + JsonPath(bin / "acp-user.exe") +
                      "\",\"arguments\":[]}]}");
        // --- Zed settings.json agent_servers (+ a duplicate of user-agent to
        //     prove the merge dedupe keeps the higher priority entry).
        WriteText(bin / "zed-cli.exe", "MZ zed cli");
        WriteText(appdata / "Zed" / "settings.json",
                  std::string("{\"agent_servers\":{\"zed-custom\":{\"type\":\"custom\",") +
                      "\"command\":\"" + JsonPath(bin / "zed-cli.exe") +
                      "\",\"args\":[\"acp\"]}," +
                      "\"user-agent-dup\":{\"command\":\"" +
                      JsonPath(bin / "user-agent.exe") + "\"}}}");
        // --- Zed external_agents directory.
        WriteText(zedExternal / "zed-ext.exe", "MZ zed external");
        // --- A real npm-style `.cmd` shim install for the builtin template.
        WriteText(npm / "node.exe", "MZ fake node runtime");
        WriteText(npm / "node_modules" / "claude-code-acp" / "index.js", "// entry\n");
        WriteText(npm / "claude-code-acp.cmd",
                  "@echo off\r\n\"%~dp0\\node.exe\" "
                  "\"%~dp0\\node_modules\\claude-code-acp\\index.js\" %*\r\n");

        envAppData.Set(npide::path::PathToUtf8(appdata));
        envLocalAppData.Set(npide::path::PathToUtf8(localAppData));
        envUserProfile.Set(npide::path::PathToUtf8(userProfile));
        envPath.Set(npide::path::PathToUtf8(npm) + ";" + npide::path::PathToUtf8(zedExternal));
    }

    ~DiscoveryFixture() {
        std::error_code ec;
        fs::remove_all(base, ec);
    }

    npide::AcpSettings Settings() const {
        npide::AcpSettings settings;
        settings.autoDiscover = true;
        npide::AcpProfileSettings saved;
        saved.id = "saved-one";
        saved.name = "Saved Agent";
        saved.program = npide::path::PathToUtf8(bin / "saved-agent.exe");
        saved.arguments = {"--saved"};
        WriteText(bin / "saved-agent.exe", "MZ saved");
        settings.savedProfiles.push_back(saved);
        return settings;
    }

    std::string AppDataDir() const { return npide::path::PathToUtf8(appdata / "NotePad-LiteIDE"); }
    std::string Workspace() const { return npide::path::PathToUtf8(workspace); }
};

const AcpAgentProfile* FindById(const std::vector<AcpAgentProfile>& profiles,
                                std::string_view id) {
    for (const AcpAgentProfile& profile : profiles) {
        if (profile.id == id) return &profile;
    }
    return nullptr;
}

bool IsValidTrustLevel(const std::string& level) {
    return level == "L1" || level == "L2" || level == "L3";
}

}  // namespace

TEST_CASE("ACP discovery merges saved/user/Zed/builtin/env profiles in priority order",
          "[acp][discovery][v141]") {
    DiscoveryFixture fixture;
    const std::vector<AcpAgentProfile> profiles = DiscoverAcpAgents(
        fs::path(npide::path::PathFromUtf8(fixture.AppDataDir())),
        fs::path(npide::path::PathFromUtf8(fixture.Workspace())), fixture.Settings(),
        /*includeEnvironment=*/true);

    REQUIRE_FALSE(profiles.empty());
    // Deterministic order: priority desc, then id asc.
    for (std::size_t i = 1; i < profiles.size(); ++i) {
        CHECK(profiles[i - 1].priority >= profiles[i].priority);
        if (profiles[i - 1].priority == profiles[i].priority) {
            CHECK(profiles[i - 1].id <= profiles[i].id);
        }
    }
    // Saved profile (manual) wins.
    const AcpAgentProfile* saved = FindById(profiles, "saved-one");
    REQUIRE(saved != nullptr);
    CHECK(saved->origin == AcpProfileOrigin::SavedProfile);
    CHECK(saved->priority == 3);
    CHECK(saved->arguments == std::vector<std::string>{"--saved"});
    CHECK(profiles.front().id == "saved-one");

    // IDE user manifest.
    const AcpAgentProfile* user = FindById(profiles, "user-agent");
    REQUIRE(user != nullptr);
    CHECK(user->origin == AcpProfileOrigin::UserManifest);
    CHECK(user->priority == 2);
    CHECK(user->program.find("user-agent.exe") != std::string::npos);

    // ~/.acp manifest.
    const AcpAgentProfile* acpUser = FindById(profiles, "acp-user");
    REQUIRE(acpUser != nullptr);
    CHECK(acpUser->origin == AcpProfileOrigin::UserManifest);

    // Zed agent_servers + external_agents.
    const AcpAgentProfile* zed = FindById(profiles, "zed-custom");
    REQUIRE(zed != nullptr);
    CHECK(zed->origin == AcpProfileOrigin::ZedExternal);
    CHECK(zed->arguments == std::vector<std::string>{"acp"});
    CHECK(zed->priority == 1);
    const AcpAgentProfile* zedExternalProfile = FindById(profiles, "zed-ext");
    REQUIRE(zedExternalProfile != nullptr);
    CHECK(zedExternalProfile->origin == AcpProfileOrigin::ZedExternal);
    CHECK(zedExternalProfile->available);

    // Embedded builtin template resolved through the fake npm `.cmd` shim.
    const AcpAgentProfile* builtin = FindById(profiles, "claude-code-acp");
    REQUIRE(builtin != nullptr);
    CHECK(builtin->origin == AcpProfileOrigin::BuiltinTemplate);
    CHECK(builtin->available);
    CHECK(builtin->program.find("claude-code-acp.cmd") != std::string::npos);
    // The npm directory is on PATH -> L2 (never auto-launched L3).
    INFO("builtin trust level: " << builtin->trustLevel);
    CHECK(builtin->trustLevel == "L2");
    CHECK_FALSE(builtin->needsApproval);

    // Every entry carries a real L1/L2/L3 verdict consistent with needsApproval.
    for (const AcpAgentProfile& profile : profiles) {
        CHECK(IsValidTrustLevel(profile.trustLevel));
        CHECK(profile.needsApproval == (profile.trustLevel == "L3"));
    }

    // Dedupe: the same executable never appears twice (user-agent also came from
    // the Zed settings with lower priority).
    std::size_t userAgentCount = 0;
    for (const AcpAgentProfile& profile : profiles) {
        if (profile.program.find("user-agent.exe") != std::string::npos) ++userAgentCount;
    }
    CHECK(userAgentCount == 1);
}

TEST_CASE("ACP discovery can run manifests-only (quick setting 'off')",
          "[acp][discovery][v141]") {
    DiscoveryFixture fixture;
    const std::vector<AcpAgentProfile> profiles = DiscoverAcpAgents(
        fs::path(npide::path::PathFromUtf8(fixture.AppDataDir())),
        fs::path(npide::path::PathFromUtf8(fixture.Workspace())), fixture.Settings(),
        /*includeEnvironment=*/false);
    // Manifest sources are still read...
    CHECK(FindById(profiles, "saved-one") != nullptr);
    CHECK(FindById(profiles, "user-agent") != nullptr);
    CHECK(FindById(profiles, "zed-custom") != nullptr);
    // ...but environment probing is off: the builtin template stays unavailable
    // and no EnvironmentProbe entry is emitted at all.
    const AcpAgentProfile* builtin = FindById(profiles, "claude-code-acp");
    REQUIRE(builtin != nullptr);
    CHECK_FALSE(builtin->available);
    for (const AcpAgentProfile& profile : profiles) {
        CHECK(profile.origin != AcpProfileOrigin::EnvironmentProbe);
    }
}

TEST_CASE("ACP discovery never touches the network (RED-11 source scan)",
          "[acp][discovery][security][v141]") {
    // The embedded template manifest is real and compact.
    const std::string_view manifest = embeddedAgentsJson();
    REQUIRE(manifest.size() > 64);
    CHECK(manifest.find("\"claude-code-acp\"") != std::string_view::npos);
    CHECK(manifest.find("\"gemini\"") != std::string_view::npos);
    CHECK(manifest.find("\"codex-acp\"") != std::string_view::npos);

    // Static zero-network assertion: AcpDiscovery.cpp must contain no network
    // API / URL. (Comments are allowed to say "no network"; API names are not.)
    std::string testFile = __FILE__;
    for (char& c : testFile) {
        if (c == '/') c = '\\';
    }
    const std::string suffix = "\\tests\\unit\\acp_discovery_test.cpp";
    REQUIRE(testFile.size() > suffix.size());
    REQUIRE(testFile.compare(testFile.size() - suffix.size(), suffix.size(), suffix) == 0);
    const std::string sourcePath =
        testFile.substr(0, testFile.size() - suffix.size()) + "\\src\\acp\\AcpDiscovery.cpp";
    std::ifstream input(npide::path::PathFromUtf8(sourcePath), std::ios::binary);
    REQUIRE(input.is_open());
    std::string source((std::istreambuf_iterator<char>(input)),
                       std::istreambuf_iterator<char>());
    for (char& c : source) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    for (const char* forbidden : {"winhttpopen", "internetopen", "wsastartup", "http://",
                                  "https://", "curl_easy", "httplib", "websocket"}) {
        INFO("forbidden token: " << forbidden);
        CHECK(source.find(forbidden) == std::string::npos);
    }
}

TEST_CASE("ACP program availability and launch resolution are fail-closed",
          "[acp][discovery][security][v141]") {
    DiscoveryFixture fixture;
    CHECK(ProbeAcpProgramAvailable(npide::path::PathToUtf8(fixture.npm /
                                                           "claude-code-acp.cmd")));
    CHECK_FALSE(ProbeAcpProgramAvailable(
        npide::path::PathToUtf8(fixture.base / "does-not-exist.exe")));
    CHECK_FALSE(ProbeAcpProgramAvailable("relative/escaped.exe"));

    // A `.cmd` profile resolves to node.exe + the static entry script first.
    AcpAgentProfile shimProfile;
    shimProfile.program = npide::path::PathToUtf8(fixture.npm / "claude-code-acp.cmd");
    shimProfile.arguments = {"--verbose"};
    std::string program;
    std::vector<std::string> arguments;
    std::string error;
    REQUIRE(ResolveAcpLaunchProgram(shimProfile, &program, &arguments, &error));
    INFO("resolved: " << program << " / " << error);
    CHECK(program.find("node.exe") != std::string::npos);
    CHECK(program.find(".cmd") == std::string::npos);
    REQUIRE(arguments.size() >= 2);
    CHECK(arguments.front().find("index.js") != std::string::npos);
    CHECK(arguments.back() == "--verbose");

    // A shim whose node entry does not exist fails closed (never cmd.exe).
    WriteText(fixture.npm / "broken.cmd", "@echo off\r\n\"%~dp0\\missing.js\" %*\r\n");
    AcpAgentProfile broken;
    broken.program = npide::path::PathToUtf8(fixture.npm / "broken.cmd");
    program.clear();
    arguments.clear();
    CHECK_FALSE(ResolveAcpLaunchProgram(broken, &program, &arguments, &error));
    CHECK_FALSE(error.empty());
}
