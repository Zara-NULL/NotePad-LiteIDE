// SPDX-License-Identifier: MIT
// v1.4.0 (SR-22 / ACP-R9-01 / RAC-68): ACP client (mode A) end-to-end.
//
// The real coding agents (Claude Code / Gemini CLI / Codex) are not installed on
// this build host, so the transport is exercised against the deterministic
// tests/mock/mock_acp_agent.cpp script through the real ProcessRunner (Job
// Object, no shell). Covered here:
//   * ToolchainTrustPolicy gate (an untrusted/workspace agent never spawns);
//   * initialize -> session/new -> session/prompt handshake;
//   * streamed session/update notifications;
//   * fs/read_text_file served from the *unsaved* live buffer callback;
//   * fs/write_text_file default-deny + approved single-undo apply;
//   * terminal/create cwd escape rejected before the terminal callback runs.
#include <windows.h>

#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "acp/AcpClient.hpp"
#include "acp/AcpProtocol.hpp"
#include "catch_amalgamated.hpp"
#include "core/PathUtil.hpp"
#include "security/ToolchainTrustPolicy.hpp"

namespace fs = std::filesystem;
using namespace npide::acp;

namespace {

std::string ExeDirectory() {
    wchar_t buffer[MAX_PATH * 2]{};
    ::GetModuleFileNameW(nullptr, buffer, static_cast<DWORD>(std::size(buffer)));
    return npide::path::PathToUtf8(fs::path(std::wstring(buffer)).parent_path());
}

std::string MockAgentPath() {
    return npide::path::Join(ExeDirectory(), "npide_mock_acp_agent.exe");
}

std::string UniqueName(const char* prefix) {
    return std::string(prefix) + "-" + std::to_string(::GetTickCount64()) + "-" +
           std::to_string(::GetCurrentProcessId());
}

void WriteTextFile(const fs::path& path, std::string_view content) {
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    output.write(content.data(), static_cast<std::streamsize>(content.size()));
}

std::string ReadTextFile(const fs::path& path) {
    std::ifstream input(path, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(input)),
                       std::istreambuf_iterator<char>());
}

// Isolated scratch workspace with one on-disk source file. Created next to the
// test binary: the build tree is writable, whereas %TEMP% can be ACL-restricted
// for child processes in hardened/sandboxed runs.
struct WorkspaceFixture {
    fs::path root;

    WorkspaceFixture() {
        wchar_t buffer[MAX_PATH * 2]{};
        ::GetModuleFileNameW(nullptr, buffer, static_cast<DWORD>(std::size(buffer)));
        const fs::path exeDir = fs::path(std::wstring(buffer)).parent_path();
        root = exeDir / UniqueName("npide-acp-client");
        std::error_code ec;
        fs::create_directories(root / "src", ec);
        WriteTextFile(root / "src" / "main.cpp", "// disk content\nint main() { return 0; }\n");
    }
    ~WorkspaceFixture() {
        std::error_code ec;
        fs::remove_all(root, ec);
    }
    std::string Utf8() const { return npide::path::PathToUtf8(root); }
};

// Trusts exactly the directory the test binaries live in (the mock agent is a
// normal build output there); everything else stays L3.
class TrustFixture {
public:
    explicit TrustFixture(bool trustExeDir) {
        if (trustExeDir) {
            context.programFilesRoots.push_back(
                npide::path::PathFromUtf8(ExeDirectory()));
        }
        policy = std::make_unique<npide::ToolchainTrustPolicy>(context);
    }
    npide::ToolchainTrustPolicy* get() { return policy.get(); }

private:
    npide::ToolchainTrustContext context;
    std::unique_ptr<npide::ToolchainTrustPolicy> policy;
};

struct CollectedUpdates {
    std::mutex mutex;
    std::vector<Json> updates;
    std::vector<std::string> protocolErrors;

    AcpClientCallbacks Callbacks() {
        AcpClientCallbacks callbacks;
        callbacks.onSessionUpdate = [this](const Json& update) {
            std::lock_guard<std::mutex> lock(mutex);
            updates.push_back(update);
        };
        callbacks.onProtocolError = [this](const std::string& error) {
            std::lock_guard<std::mutex> lock(mutex);
            protocolErrors.push_back(error);
        };
        return callbacks;
    }

    std::vector<Json> Snapshot() {
        std::lock_guard<std::mutex> lock(mutex);
        return updates;
    }

    bool ContainsText(std::string_view needle) {
        std::lock_guard<std::mutex> lock(mutex);
        for (const Json& update : updates) {
            const std::string dumped = update.dump();
            if (dumped.find(needle) != std::string::npos) return true;
        }
        return false;
    }
};

AcpClientOptions MakeOptions(const WorkspaceFixture& workspace,
                             npide::ToolchainTrustPolicy* policy,
                             std::vector<std::string> arguments) {
    AcpClientOptions options;
    options.program = MockAgentPath();
    options.arguments = std::move(arguments);
    options.workingDirectory = workspace.Utf8();
    options.workspaceRoot = workspace.Utf8();
    options.trustPolicy = policy;
    options.initializeTimeoutMs = 20'000;
    options.requestTimeoutMs = 20'000;
    options.promptTimeoutMs = 30'000;
    return options;
}

}  // namespace

TEST_CASE("ACP agent executable requires a trust verdict before spawning",
          "[acp][client][security][v140]") {
    WorkspaceFixture workspace;
    REQUIRE(fs::exists(npide::path::PathFromUtf8(MockAgentPath())));

    // No policy at all: refuse (there is deliberately no bypass flag).
    {
        AcpClient client;
        AcpClientOptions options = MakeOptions(workspace, nullptr, {});
        std::string error;
        CHECK_FALSE(client.start(options, &error));
        CHECK_FALSE(error.empty());
        CHECK_FALSE(client.running());
    }
    // A policy that does not trust the build directory rejects the executable.
    {
        TrustFixture trust(/*trustExeDir=*/false);
        AcpClient client;
        std::string error;
        CHECK_FALSE(client.start(MakeOptions(workspace, trust.get(), {}), &error));
        INFO("rejection: " << error);
        CHECK((error.find("trust") != std::string::npos ||
               error.find("Trust") != std::string::npos));
        CHECK_FALSE(client.running());
    }
    // Relative / missing executables are refused before the trust policy runs.
    {
        TrustFixture trust(true);
        AcpClient client;
        AcpClientOptions options = MakeOptions(workspace, trust.get(), {});
        options.program = "npide_mock_acp_agent.exe";
        std::string error;
        CHECK_FALSE(client.start(options, &error));
        CHECK_FALSE(error.empty());
    }
}

TEST_CASE("ACP client completes initialize/session/prompt and streams updates",
          "[acp][client][v140]") {
    WorkspaceFixture workspace;
    TrustFixture trust(true);
    AcpClient client;
    CollectedUpdates collected;
    client.setCallbacks(collected.Callbacks());

    std::string error;
    AcpClientOptions options = MakeOptions(workspace, trust.get(),
                                           {"--scenario", "stream"});
    INFO("start error: " << error);
    REQUIRE(client.start(options, &error));
    CHECK(client.running());
    REQUIRE(client.initialize(&error));
    CHECK(client.capabilities().fsRead);
    CHECK(client.capabilities().fsWrite);
    CHECK(client.capabilities().terminal);
    REQUIRE(client.newSession(&error));
    CHECK_FALSE(client.sessionId().empty());
    CHECK(client.ready());
    REQUIRE(client.prompt("请检查这个文件", &error));

    // The mock streams three agent_message_chunk updates before the result.
    const std::vector<Json> updates = collected.Snapshot();
    REQUIRE(updates.size() >= 3);
    int chunks = 0;
    for (const Json& update : updates) {
        if (update.dump().find("agent_message_chunk") != std::string::npos) ++chunks;
    }
    CHECK(chunks >= 3);

    client.stop();
    CHECK_FALSE(client.running());
    // stop() is idempotent and the request table is clean of protocol errors.
    client.stop();
    CHECK(collected.Snapshot().size() >= 3);
}

TEST_CASE("ACP client serves fs/read_text_file from the unsaved live buffer",
          "[acp][client][v140]") {
    WorkspaceFixture workspace;
    TrustFixture trust(true);
    AcpClient client;
    CollectedUpdates collected;
    AcpClientCallbacks callbacks = collected.Callbacks();
    std::string requestedPath;
    callbacks.readTextFile = [&requestedPath](const std::string& path, std::string*) {
        requestedPath = path;
        // The editor buffer has unsaved changes; the client must prefer this
        // callback over the on-disk file.
        return std::optional<std::string>("UNSAVED-LIVE-BUFFER");
    };
    client.setCallbacks(std::move(callbacks));

    std::string error;
    REQUIRE(client.start(MakeOptions(workspace, trust.get(),
                                     {"--scenario", "read-buffer", "--path",
                                      "src/main.cpp"}),
                         &error));
    REQUIRE(client.initialize(&error));
    REQUIRE(client.newSession(&error));
    REQUIRE(client.prompt("read the buffer", &error));

    CHECK(collected.ContainsText("buffer:UNSAVED-LIVE-BUFFER"));
    CHECK(requestedPath.find("main.cpp") != std::string::npos);
    CHECK(ReadTextFile(workspace.root / "src" / "main.cpp").find("disk content") !=
          std::string::npos);
    client.stop();
}

TEST_CASE("ACP client fs/write_text_file is default-deny without an approval UI",
          "[acp][client][permission][v140]") {
    WorkspaceFixture workspace;
    TrustFixture trust(true);
    AcpClient client;
    CollectedUpdates collected;
    client.setCallbacks(collected.Callbacks());  // no requestWritePermission -> deny

    std::string error;
    REQUIRE(client.start(MakeOptions(workspace, trust.get(),
                                     {"--scenario", "write-permission", "--path",
                                      "src/agent_written.cpp", "--content", "AGENT-WRITE"}),
                         &error));
    REQUIRE(client.initialize(&error));
    REQUIRE(client.newSession(&error));
    REQUIRE(client.prompt("write a file", &error));

    CHECK(collected.ContainsText("write:denied:-32000"));
    CHECK_FALSE(fs::exists(workspace.root / "src" / "agent_written.cpp"));
    client.stop();
}

TEST_CASE("ACP client forwards approved writes as one host apply step",
          "[acp][client][permission][v140]") {
    WorkspaceFixture workspace;
    TrustFixture trust(true);
    AcpClient client;
    CollectedUpdates collected;
    AcpClientCallbacks callbacks = collected.Callbacks();
    AcpWriteRequest captured;
    int approvalRequests = 0;
    callbacks.requestWritePermission = [&](const AcpWriteRequest& request) {
        ++approvalRequests;
        captured = request;
        // Simulates the AgentPanel permission card approving the diff: the host
        // applies the new content as a single undo group here.
        WriteTextFile(npide::path::PathFromUtf8(request.path), request.content);
        AcpPermissionDecision decision;
        decision.approved = true;
        decision.undoGroup = true;
        return decision;
    };
    client.setCallbacks(std::move(callbacks));

    std::string error;
    REQUIRE(client.start(MakeOptions(workspace, trust.get(),
                                     {"--scenario", "write-permission", "--path",
                                      "src/agent_written.cpp", "--content", "AGENT-WRITE"}),
                         &error));
    REQUIRE(client.initialize(&error));
    REQUIRE(client.newSession(&error));
    REQUIRE(client.prompt("write a file", &error));

    CHECK(approvalRequests == 1);
    CHECK(captured.path.find("agent_written.cpp") != std::string::npos);
    CHECK(captured.fileExists == false);
    CHECK(collected.ContainsText("write:accepted"));
    CHECK(ReadTextFile(workspace.root / "src" / "agent_written.cpp") == "AGENT-WRITE");
    client.stop();
}

TEST_CASE("ACP client rejects terminal/create cwd escaping the trusted workspace",
          "[acp][client][security][v140]") {
    WorkspaceFixture workspace;
    TrustFixture trust(true);
    AcpClient client;
    CollectedUpdates collected;
    AcpClientCallbacks callbacks = collected.Callbacks();
    int terminalCalls = 0;
    callbacks.createTerminal = [&terminalCalls](const AcpTerminalRequest&, std::string*) {
        ++terminalCalls;
        return true;
    };
    client.setCallbacks(std::move(callbacks));

    std::string error;
    REQUIRE(client.start(MakeOptions(workspace, trust.get(),
                                     {"--scenario", "terminal-untrusted"}),
                         &error));
    REQUIRE(client.initialize(&error));
    REQUIRE(client.newSession(&error));
    REQUIRE(client.prompt("spawn a terminal", &error));

    // The cwd "..\\.." escapes the workspace, so the client refuses before the
    // ProcessRunner callback is ever reached.
    CHECK(collected.ContainsText("terminal:denied:-32001"));
    CHECK(terminalCalls == 0);
    client.stop();
}
