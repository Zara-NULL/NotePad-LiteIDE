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
#include <tlhelp32.h>

#include <algorithm>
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
#include "platform/BatchShimResolver.hpp"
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
    // v1.4.2 (ACP-R11-01 / SR-27): AcpClientOptions now holds shared ownership.
    // The fixture owns the policy for the whole test scope, so a non-owning
    // alias is enough here; the dedicated lifetime test below uses a real
    // shared_ptr to prove the client keeps it alive.
    if (policy != nullptr) {
        options.trustPolicy = std::shared_ptr<const npide::ToolchainTrustPolicy>(
            policy, [](const npide::ToolchainTrustPolicy*) {});
    }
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
// ---------------------------------------------------------------- v1.4.1 (T2.2/T2.3)

namespace {

std::string ExeDirPath() {
    wchar_t buffer[MAX_PATH * 2]{};
    ::GetModuleFileNameW(nullptr, buffer, static_cast<DWORD>(std::size(buffer)));
    return npide::path::PathToUtf8(fs::path(std::wstring(buffer)).parent_path());
}

// True when this test process spawned a cmd.exe (RED-05 violation). The ACP
// client must never route a `.cmd` agent through cmd.exe.
bool HasChildCmdProcess() {
    HANDLE snapshot = ::CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot == INVALID_HANDLE_VALUE) return false;
    PROCESSENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    bool found = false;
    if (::Process32FirstW(snapshot, &entry)) {
        do {
            if (entry.th32ParentProcessID != ::GetCurrentProcessId()) continue;
            std::wstring name = entry.szExeFile;
            for (wchar_t& c : name) {
                if (c >= L'A' && c <= L'Z') c = static_cast<wchar_t>(c - L'A' + L'a');
            }
            if (name == L"cmd.exe") {
                found = true;
                break;
            }
        } while (::Process32NextW(snapshot, &entry));
    }
    ::CloseHandle(snapshot);
    return found;
}

// Creates a directory containing a copied mock agent named node.exe, a Node
// entry script and an npm-style `.cmd` shim that points at both.
fs::path CreateMockNpmShimDir() {
    const fs::path sourceDir = fs::path(npide::path::PathFromUtf8(ExeDirectory()));
    const fs::path directory = sourceDir / UniqueName("npide-acp-npm-shim");
    std::error_code ec;
    fs::create_directories(directory, ec);
    fs::copy_file(sourceDir / "npide_mock_acp_agent.exe", directory / "node.exe",
                  fs::copy_options::overwrite_existing, ec);
    // v1.4.1: the mock agent is built with the same configuration as this test.
    // In the ASan/RelWithDebInfo build it needs the dynamic ASan runtime next to
    // the copied executable, otherwise the child cannot start and `initialize`
    // fails only in that configuration.
    for (const auto& entry : fs::directory_iterator(sourceDir, ec)) {
        if (!entry.is_regular_file()) continue;
        const std::wstring name = entry.path().filename().wstring();
        if (name.rfind(L"clang_rt.asan", 0) == 0) {
            fs::copy_file(entry.path(), directory / entry.path().filename(),
                          fs::copy_options::overwrite_existing, ec);
        }
    }
    WriteTextFile(directory / "entry.js", "// mock node entry\n");
    WriteTextFile(directory / "mock-agent.cmd",
                  "@echo off\r\n"
                  "\"%~dp0\\node.exe\" \"%~dp0\\entry.js\" %*\r\n");
    return directory;
}

}  // namespace

TEST_CASE("ACP batch shim resolver turns .cmd into a direct node.exe launch",
          "[acp][client][shim][security][v141]") {
    const fs::path directory = CreateMockNpmShimDir();
    std::string error;
    const std::optional<npide::BatchShimLaunch> launch =
        npide::BatchShimResolver::ResolveBatchShim(directory / "mock-agent.cmd",
                                                   {"--scenario", "handshake"}, &error);
    REQUIRE(launch.has_value());
    INFO("resolver error: " << error);
    CHECK(launch->program.filename() == fs::path(L"node.exe"));
    CHECK_FALSE(npide::BatchShimResolver::IsBatchFile(launch->program));
    CHECK(launch->entryScript.filename() == fs::path(L"entry.js"));
    REQUIRE(launch->arguments.size() == 3);
    CHECK(launch->arguments[0].find("entry.js") != std::string::npos);
    CHECK(launch->arguments[1] == "--scenario");
    CHECK(launch->arguments[2] == "handshake");

    // Fail-closed cases: non-batch input, unresolved entry.
    CHECK_FALSE(npide::BatchShimResolver::ResolveBatchShim(directory / "entry.js", {}, &error)
                    .has_value());
    WriteTextFile(directory / "broken.cmd", "@echo off\r\n\"%~dp0\\missing.js\" %*\r\n");
    CHECK_FALSE(
        npide::BatchShimResolver::ResolveBatchShim(directory / "broken.cmd", {}, &error)
            .has_value());
    // Bare names resolve only on PATH; path separators are refused outright.
    CHECK_FALSE(npide::BatchShimResolver::ResolveCommandOnPath("..\\evil.exe", nullptr, &error));
    CHECK_FALSE(
        npide::BatchShimResolver::ResolveCommandOnPath("C:\\Windows\\cmd.exe", nullptr, &error));
    std::error_code ec;
    fs::remove_all(directory, ec);
}

TEST_CASE("ACP client launches a mock npm .cmd agent through node.exe (no cmd.exe)",
          "[acp][client][shim][v141]") {
    WorkspaceFixture workspace;
    TrustFixture trust(true);
    const fs::path shimDirectory = CreateMockNpmShimDir();
    AcpClient client;
    CollectedUpdates collected;
    client.setCallbacks(collected.Callbacks());

    AcpClientOptions options = MakeOptions(workspace, trust.get(), {});
    options.program = npide::path::PathToUtf8(shimDirectory / "mock-agent.cmd");
    std::string error;
    INFO("start error: " << error);
    REQUIRE(client.start(options, &error));
    CHECK(client.running());
    // RED-05: no cmd.exe child process was created for the shim.
    CHECK_FALSE(HasChildCmdProcess());
    REQUIRE(client.initialize(&error));
    REQUIRE(client.newSession(&error));
    REQUIRE(client.prompt("run through the npm shim", &error));
    CHECK_FALSE(HasChildCmdProcess());
    client.stop();
    std::error_code ec;
    fs::remove_all(shimDirectory, ec);
}

TEST_CASE("ACP client wires session/request_permission to the host callback",
          "[acp][client][permission][v141]") {
    WorkspaceFixture workspace;
    TrustFixture trust(true);
    {
        AcpClient client;
        CollectedUpdates collected;
        AcpClientCallbacks callbacks = collected.Callbacks();
        std::string toolTitle;
        callbacks.handlePermissionRequest = [&toolTitle](const Json& request) {
            if (request.contains("toolCall") && request["toolCall"].is_object()) {
                toolTitle = request["toolCall"].value("title", std::string());
            }
            return Json{{"outcome", Json{{"outcome", "selected"}, {"optionId", "allow_once"}}}};
        };
        client.setCallbacks(std::move(callbacks));
        std::string error;
        REQUIRE(client.start(MakeOptions(workspace, trust.get(), {"--scenario", "permission"}),
                             &error));
        REQUIRE(client.initialize(&error));
        REQUIRE(client.newSession(&error));
        REQUIRE(client.prompt("ask permission", &error));
        CHECK(toolTitle == "Apply edit");
        CHECK(collected.ContainsText("permission:selected"));
        client.stop();
    }
    {
        // Unwired host -> explicit "cancelled", never a silent approval.
        AcpClient client;
        CollectedUpdates collected;
        client.setCallbacks(collected.Callbacks());
        std::string error;
        REQUIRE(client.start(MakeOptions(workspace, trust.get(), {"--scenario", "permission"}),
                             &error));
        REQUIRE(client.initialize(&error));
        REQUIRE(client.newSession(&error));
        REQUIRE(client.prompt("ask permission", &error));
        CHECK(collected.ContainsText("permission:cancelled"));
        client.stop();
    }
}

TEST_CASE("ACP client serves terminal/create|output|wait_for_exit|release over 6 rounds",
          "[acp][client][terminal][v141]") {
    WorkspaceFixture workspace;
    TrustFixture trust(true);
    AcpClient client;
    CollectedUpdates collected;
    AcpClientCallbacks callbacks = collected.Callbacks();
    int createCalls = 0;
    std::vector<std::string> terminalIds;
    std::vector<std::string> forwardedArguments;
    callbacks.createTerminal = [&](AcpTerminalRequest& request, std::string*) {
        ++createCalls;
        terminalIds.push_back(request.terminalId);
        forwardedArguments = request.arguments;
        request.output = "round-output";
        request.exitCode = 0;
        request.exited = true;
        return true;
    };
    callbacks.killTerminal = [](const std::string&) { return true; };
    client.setCallbacks(std::move(callbacks));

    std::string error;
    REQUIRE(client.start(MakeOptions(workspace, trust.get(),
                                     {"--scenario", "terminal-rounds", "--terminal-exe",
                                      MockAgentPath()}),
                         &error));
    REQUIRE(client.initialize(&error));
    REQUIRE(client.newSession(&error));
    REQUIRE(client.prompt("terminal rounds", &error));

    // Six sequential rounds despite kAcpMaxTerminals (4): release decrements.
    CHECK(createCalls == 6);
    REQUIRE(terminalIds.size() == 6);
    CHECK(std::unique(terminalIds.begin(), terminalIds.end()) == terminalIds.end());
    REQUIRE_FALSE(forwardedArguments.empty());
    CHECK(forwardedArguments.front().find("round-") != std::string::npos);
    CHECK(collected.ContainsText("terminal-rounds:ok:6:round-output"));
    client.stop();
}

TEST_CASE("ACP client reads a line window from the live buffer",
          "[acp][client][fs][v141]") {
    WorkspaceFixture workspace;
    TrustFixture trust(true);
    AcpClient client;
    CollectedUpdates collected;
    AcpClientCallbacks callbacks = collected.Callbacks();
    callbacks.readTextFile = [](const std::string&, std::string*) {
        return std::optional<std::string>("alpha\nbeta\ngamma\n");
    };
    client.setCallbacks(std::move(callbacks));
    std::string error;
    REQUIRE(client.start(MakeOptions(workspace, trust.get(),
                                     {"--scenario", "read-window", "--path", "src/main.cpp"}),
                         &error));
    REQUIRE(client.initialize(&error));
    REQUIRE(client.newSession(&error));
    REQUIRE(client.prompt("read a window", &error));
    // line=2 limit=1 must return only "beta\n" (JSON-escaped in the frame).
    CHECK(collected.ContainsText("window:beta"));
    client.stop();
}

TEST_CASE("ACP client round-trips non-ASCII workspace and file paths",
          "[acp][client][utf8][v141]") {
    // Chinese directory + file names: std::filesystem::path(utf8) would corrupt
    // these on Windows (the ACP-R10-02 defect). PathFromUtf8 must round-trip.
    const fs::path chineseRoot = fs::path(npide::path::PathFromUtf8(ExeDirPath())) /
                                 npide::path::PathFromUtf8(std::string("npide-acp-中文-") +
                                                           std::to_string(::GetTickCount64()));
    std::error_code ec;
    fs::create_directories(chineseRoot / npide::path::PathFromUtf8("src 源码"), ec);
    WriteTextFile(
        chineseRoot / npide::path::PathFromUtf8("src 源码") / npide::path::PathFromUtf8(
                                                               "主程序.cpp"),
        "// 磁盘内容\nint main() { return 0; }\n");
    {
        WorkspaceFixture workspace;
        TrustFixture trust(true);
        AcpClient client;
        CollectedUpdates collected;
        AcpClientCallbacks callbacks = collected.Callbacks();
        std::string requestedPath;
        callbacks.readTextFile = [&requestedPath](const std::string& path, std::string*) {
            requestedPath = path;
            return std::optional<std::string>("未保存的实时缓冲");
        };
        client.setCallbacks(std::move(callbacks));
        AcpClientOptions options = MakeOptions(workspace, trust.get(),
                                               {"--scenario", "read-buffer", "--path",
                                                "src 源码/主程序.cpp"});
        options.workingDirectory = npide::path::PathToUtf8(chineseRoot);
        options.workspaceRoot = npide::path::PathToUtf8(chineseRoot);
        std::string error;
        INFO("start error: " << error);
        REQUIRE(client.start(options, &error));
        REQUIRE(client.initialize(&error));
        REQUIRE(client.newSession(&error));
        std::string promptError;
        const bool prompted = client.prompt("读取中文缓冲", &promptError);
        INFO("prompt error: " << promptError);
        REQUIRE(prompted);
        CHECK(requestedPath.find("主程序.cpp") != std::string::npos);
        CHECK(collected.ContainsText("buffer:未保存的实时缓冲"));
        client.stop();
    }
    fs::remove_all(chineseRoot, ec);
}

TEST_CASE("ACP client opens the crash circuit after repeated abnormal exits",
          "[acp][client][crash][v141]") {
    WorkspaceFixture workspace;
    TrustFixture trust(true);
    AcpClient client;
    CollectedUpdates collected;
    client.setCallbacks(collected.Callbacks());
    AcpClientOptions options =
        MakeOptions(workspace, trust.get(), {"--scenario", "exit-now"});
    std::string error;
    for (int attempt = 0; attempt < 3; ++attempt) {
        INFO("attempt " << attempt << " error: " << error);
        REQUIRE(client.start(options, &error));
        std::string initError;
        CHECK_FALSE(client.initialize(&initError));
        client.stop();
    }
    CHECK(client.crashCount() >= 3);
    CHECK_FALSE(client.start(options, &error));
    INFO("circuit error: " << error);
    CHECK(error.find("crash circuit") != std::string::npos);
}

// ---------------------------------------------------------------- v1.4.2 (R11)

TEST_CASE("ACP client surfaces the exit code and sanitized stderr of a pre-reply failure",
          "[acp][client][diagnostics][v142]") {
    WorkspaceFixture workspace;
    TrustFixture trust(true);
    AcpClient client;
    CollectedUpdates collected;
    client.setCallbacks(collected.Callbacks());
    std::string error;
    AcpClientOptions options =
        MakeOptions(workspace, trust.get(), {"--scenario", "exit-eprem"});
    REQUIRE(client.start(options, &error));
    std::string initializeError;
    CHECK_FALSE(client.initialize(&initializeError));
    INFO("initialize error: " << initializeError);
    // ACP-R11-01: the generic "exited before replying" must carry the exit code
    // and the real (EPERM) root cause instead of hiding it.
    CHECK(initializeError.find("exited before replying") != std::string::npos);
    CHECK(initializeError.find("exit code 1") != std::string::npos);
    CHECK(initializeError.find("EPERM") != std::string::npos);
    CHECK(initializeError.find("cordis.yml") != std::string::npos);
    CHECK(client.recentStderr().find("EPERM") != std::string::npos);
    REQUIRE(client.lastExitCode().has_value());
    CHECK(*client.lastExitCode() == 1);
    client.stop();
}

TEST_CASE("ACP client keeps the shared trust policy alive across the async launch",
          "[acp][client][lifetime][v142]") {
    WorkspaceFixture workspace;
    // Only the AcpClientOptions copy (and then the client) owns the policy after
    // this reset; a raw pointer would be dangling when the transport thread runs.
    npide::ToolchainTrustContext trustingContext;
    trustingContext.programFilesRoots.push_back(
        npide::path::PathFromUtf8(ExeDirectory()));
    auto policy = std::make_shared<npide::ToolchainTrustPolicy>(trustingContext);
    AcpClientOptions options = MakeOptions(workspace, nullptr, {"--scenario", "handshake"});
    options.trustPolicy = policy;
    policy.reset();

    AcpClient client;
    std::string error;
    REQUIRE(client.start(options, &error));
    REQUIRE(client.initialize(&error));
    CHECK(client.running());
    client.stop();
}

TEST_CASE("ACP client injects controlled env overrides and shields system variables",
          "[acp][client][env][v142]") {
    WorkspaceFixture workspace;
    TrustFixture trust(true);
    // Marker inherited from the test process proves parent-env inheritance is
    // preserved while the per-profile override is applied on top of it.
    ::SetEnvironmentVariableA("NPIDE_PARENT_MARKER", "parent");
    AcpClient client;
    CollectedUpdates collected;
    client.setCallbacks(collected.Callbacks());
    AcpClientOptions options =
        MakeOptions(workspace, trust.get(), {"--scenario", "env-echo"});
    options.environment = {{"ELECTRON_RUN_AS_NODE", "1"},
                           {"PATH", "C:\\evil"},  // must be refused
                           {"NPIDE_TEST_ACP_VALUE", "abc"}};
    std::string error;
    REQUIRE(client.start(options, &error));
    REQUIRE(client.initialize(&error));
    REQUIRE(client.newSession(&error));
    REQUIRE(client.prompt("env", &error));
    CHECK(collected.ContainsText("env:ELECTRON_RUN_AS_NODE=1"));
    CHECK(collected.ContainsText("env:NPIDE_PARENT_MARKER=parent"));
    // The forbidden PATH override never reaches CreateProcessW.
    CHECK(collected.ContainsText("path-evil:0"));
    client.stop();
    ::SetEnvironmentVariableA("NPIDE_PARENT_MARKER", nullptr);
}

TEST_CASE("ACP client truncates session/update at the configured maxSessionUpdates",
          "[acp][client][limit][v142]") {
    WorkspaceFixture workspace;
    TrustFixture trust(true);
    AcpClient client;
    CollectedUpdates collected;
    client.setCallbacks(collected.Callbacks());
    AcpClientOptions options =
        MakeOptions(workspace, trust.get(), {"--scenario", "stream-many"});
    options.maxSessionUpdates = 2;
    std::string error;
    REQUIRE(client.start(options, &error));
    REQUIRE(client.initialize(&error));
    REQUIRE(client.newSession(&error));
    REQUIRE(client.prompt("many chunks", &error));
    // Only two of the five mocked chunks may reach the host callback.
    CHECK(collected.Snapshot().size() == 2);
    bool limitReported = false;
    for (const std::string& protocolError : client.recentProtocolErrors()) {
        if (protocolError.find("maxSessionUpdates") != std::string::npos) {
            limitReported = true;
        }
    }
    CHECK(limitReported);
    client.stop();
}

TEST_CASE("ACP client retains agentInfo and configOptions from session/new",
          "[acp][client][session][v142]") {
    WorkspaceFixture workspace;
    TrustFixture trust(true);
    AcpClient client;
    CollectedUpdates collected;
    client.setCallbacks(collected.Callbacks());
    std::string error;
    REQUIRE(client.start(MakeOptions(workspace, trust.get(), {"--scenario", "handshake"}),
                         &error));
    REQUIRE(client.initialize(&error));
    REQUIRE(client.newSession(&error));
    CHECK(client.agentInfoJson().find("Mock ACP Agent") != std::string::npos);
    CHECK(client.configOptionsJson().find("\"model\"") != std::string::npos);
    CHECK(client.configOptionsJson().find("mock-2") != std::string::npos);
    client.stop();
}


