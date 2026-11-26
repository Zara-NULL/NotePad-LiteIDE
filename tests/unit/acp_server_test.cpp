// SPDX-License-Identifier: MIT
// v1.4.0 (SR-22 / ACP-R9-01 / RAC-68): ACP server (mode B, `--acp-server`).
//
// The server exposes editor/workspace capabilities to an external agent. Every
// path is forced through ResolveWorkspacePath(), every mutation through the
// WorkspaceTrust gate, and the transport stays pure NDJSON on stdio.
#include <windows.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include "acp/AcpProtocol.hpp"
#include "acp/AcpServer.hpp"
#include "acp/AcpWorkspace.hpp"
#include "catch_amalgamated.hpp"
#include "core/PathUtil.hpp"
#include "security/Limits.hpp"

namespace fs = std::filesystem;
using namespace npide::acp;

namespace {

std::string UniqueName(const char* prefix) {
    return std::string(prefix) + "-" + std::to_string(::GetTickCount64()) + "-" +
           std::to_string(::GetCurrentProcessId());
}

// Scratch workspace next to the test binary (the build tree is writable; %TEMP%
// may be ACL-restricted for child processes in hardened/sandboxed runs).
fs::path ScratchRoot(const char* prefix) {
    wchar_t buffer[MAX_PATH * 2]{};
    ::GetModuleFileNameW(nullptr, buffer, static_cast<DWORD>(std::size(buffer)));
    const fs::path exeDir = fs::path(std::wstring(buffer)).parent_path();
    return exeDir / UniqueName(prefix);
}

void WriteTextFile(const fs::path& path, std::string_view content) {
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    output.write(content.data(), static_cast<std::streamsize>(content.size()));
}

std::string ReadTextFile(const fs::path& path) {
    std::ifstream input(path, std::ios::binary);
    std::ostringstream buffer;
    buffer << input.rdbuf();
    return buffer.str();
}

struct ServerFixture {
    fs::path base;
    fs::path root;

    ServerFixture() {
        base = ScratchRoot("npide-acp-server");
        root = base / "workspace";
        std::error_code ec;
        fs::create_directories(root / "src", ec);
        fs::create_directories(root / ".ssh", ec);
        fs::create_directories(root / "node_modules", ec);
        WriteTextFile(root / "src" / "main.cpp",
                      "int main() {\n    return 0;\n}\n");
        WriteTextFile(root / "notes.txt", "workspace note\n");
        WriteTextFile(root / ".ssh" / "id_rsa", "SECRET-KEY-MATERIAL\n");
        fs::create_directories(root / ".git", ec);
        fs::create_directories(root / "build", ec);
        fs::create_directories(root / "dist", ec);
        fs::create_directories(root / "out", ec);
        fs::create_directories(root / "target", ec);
        WriteTextFile(root / ".git" / "config", "[core]\n\tbare = false\n");
        WriteTextFile(root / "build" / "app.exe", "BUILT-ARTIFACT\n");
        WriteTextFile(root / "dist" / "package.zip", "DIST-ARTIFACT\n");
        WriteTextFile(root / "out" / "result.bin", "OUT-ARTIFACT\n");
        WriteTextFile(root / "target" / "debug.log", "TARGET-LOG\n");
        WriteTextFile(root / ".env", "SECRET=1\n");
        WriteTextFile(base / "outside.txt", "outside workspace\n");
    }

    ~ServerFixture() {
        std::error_code ec;
        fs::remove_all(base, ec);
    }

    AcpServerOptions Options(bool trusted) const {
        AcpServerOptions options;
        options.workspaceDirectory = npide::path::PathToUtf8(root);
        options.workspaceTrusted = trusted;
        options.allowBuild = trusted;
        options.allowTerminal = trusted;
        options.symbolIndexTimeoutMs = 30'000;
        return options;
    }
};

Json Call(AcpServer& server, std::string_view method, const Json& params = Json::object(),
          long long id = 1) {
    JsonRpcId requestId;
    requestId.hasValue = true;
    requestId.number = id;
    Json request = MakeRequest(requestId, method, params);
    Json response;
    std::string error;
    const bool ok = server.handleMessage(request, &response, &error);
    INFO("server error: " << error);
    REQUIRE(ok);
    return response;
}

int ErrorCode(const Json& response) {
    if (!response.is_object() || !response.contains("error")) return 0;
    return response["error"].value("code", 0);
}

}  // namespace

TEST_CASE("ACP server initialize advertises the protocol and capabilities",
          "[acp][server][v140]") {
    ServerFixture fixture;
    REQUIRE(fs::is_directory(fixture.root));
    REQUIRE(fs::is_regular_file(fixture.root / "src" / "main.cpp"));
    AcpServer server(fixture.Options(/*trusted=*/true));
    const Json response = Call(server, "initialize");
    REQUIRE(response.contains("result"));
    CHECK(response["result"]["protocolVersion"] == 1);
    REQUIRE(response["result"].contains("agentCapabilities"));
    CHECK(response["result"]["agentCapabilities"]["loadSession"] == false);
    CHECK(response["result"].contains("authMethods"));
}

TEST_CASE("ACP server session/new and session/prompt complete with end_turn",
          "[acp][server][v140]") {
    ServerFixture fixture;
    AcpServer server(fixture.Options(true));
    Call(server, "initialize");
    const Json session = Call(server, "session/new",
                              Json{{"cwd", "."}, {"mcpServers", Json::array()}}, 2);
    REQUIRE(session.contains("result"));
    const std::string sessionId = session["result"]["sessionId"].get<std::string>();
    CHECK_FALSE(sessionId.empty());
    CHECK(server.sessionCount() == 1);

    const Json prompt = Call(server, "session/prompt",
                             Json{{"sessionId", sessionId},
                                  {"prompt", Json::array({Json{{"type", "text"},
                                                               {"text", "hi"}}})}},
                             3);
    REQUIRE(prompt.contains("result"));
    CHECK(prompt["result"]["stopReason"] == "end_turn");

    // Unknown session is rejected.
    const Json bad = Call(server, "session/prompt", Json{{"sessionId", "nope"}}, 4);
    CHECK(bad.contains("error"));
}

TEST_CASE("ACP server workspace path isolation blocks traversal and sensitive dirs",
          "[acp][server][security][v140]") {
    ServerFixture fixture;
    AcpServer server(fixture.Options(true));
    Call(server, "initialize");

    // Inside the workspace: allowed.
    const Json inside = Call(server, "fs/read_text_file",
                             Json{{"path", "src/main.cpp"}}, 2);
    REQUIRE(inside.contains("result"));
    CHECK(inside["result"]["content"].get<std::string>().find("int main") !=
          std::string::npos);

    // Relative traversal, sensitive directories and absolute outside paths are
    // all rejected with a workspace-violation error (never a silent read).
    const std::vector<Json> escapes = {
        Json{{"path", "..\\outside.txt"}},
        Json{{"path", "../outside.txt"}},
        Json{{"path", "src/../../outside.txt"}},
        Json{{"path", ".ssh/id_rsa"}},
        Json{{"path", "node_modules/pkg/index.js"}},
        Json{{"path", npide::path::PathToUtf8(fixture.base / "outside.txt")}},
        Json{{"path", "C:\\Windows\\win.ini"}},
        Json{{"path", "CON"}},
        Json{{"path", "src/\x01main.cpp"}},
    };
    long long id = 10;
    for (const Json& params : escapes) {
        INFO("escape path: " << params.dump());
        const Json response = Call(server, "fs/read_text_file", params, id++);
        REQUIRE(response.contains("error"));
        CHECK(ErrorCode(response) == kWorkspaceViolation);
    }

    // A missing/empty path is a plain invalid-parameter error, not a traversal.
    const Json emptyPath = Call(server, "fs/read_text_file", Json{{"path", ""}}, 40);
    CHECK(ErrorCode(emptyPath) == kInvalidParams);

    // The same chokepoint rejects those writes before touching the filesystem.
    const Json escapeWrite = Call(server, "fs/write_text_file",
                                  Json{{"path", "..\\outside.txt"}, {"content", "pwn"}},
                                  30);
    CHECK(ErrorCode(escapeWrite) == kWorkspaceViolation);
    CHECK(ReadTextFile(fixture.base / "outside.txt") == "outside workspace\n");

    // ResolvePath() is the shared public helper used by AcpClient too.
    fs::path resolved;
    std::string error;
    CHECK(server.ResolvePath("src/main.cpp", &resolved, &error));
    CHECK(server.ResolvePath("..\\outside.txt", &resolved, &error) == false);
    CHECK(server.ResolvePath(".ssh/id_rsa", &resolved, &error) == false);
}

TEST_CASE("ACP server writes require a trusted workspace and stay inside the root",
          "[acp][server][security][v140]") {
    ServerFixture fixture;
    {
        AcpServer untrusted(fixture.Options(/*trusted=*/false));
        Call(untrusted, "initialize");
        const Json response = Call(untrusted, "fs/write_text_file",
                                   Json{{"path", "notes.txt"}, {"content", "changed"}}, 2);
        CHECK(ErrorCode(response) == kPermissionDenied);
        CHECK(ReadTextFile(fixture.root / "notes.txt") == "workspace note\n");
    }
    {
        AcpServer trusted(fixture.Options(true));
        Call(trusted, "initialize");
        const Json response = Call(trusted, "fs/write_text_file",
                                   Json{{"path", "src/new_file.cpp"},
                                        {"content", "int g = 1;\n"}},
                                   2);
        REQUIRE(response.contains("result"));
        CHECK(ReadTextFile(fixture.root / "src" / "new_file.cpp") == "int g = 1;\n");
        // Oversized writes are refused by the Limits.hpp bound.
        const std::string huge(npide::limits::kAcpMaxFileBytes + 1, 'x');
        const Json tooBig = Call(trusted, "fs/write_text_file",
                                 Json{{"path", "src/new_file.cpp"}, {"content", huge}}, 3);
        CHECK(tooBig.contains("error"));
        CHECK(ReadTextFile(fixture.root / "src" / "new_file.cpp") == "int g = 1;\n");
    }
}

TEST_CASE("ACP server diagnostics and symbols expose workspace intelligence",
          "[acp][server][v140]") {
    ServerFixture fixture;
    AcpServerOptions options = fixture.Options(true);
    options.symbolIndexTimeoutMs = 60'000;
    AcpServer server(options);
    Call(server, "initialize");

    const Json diagnostics =
        Call(server, "workspace/diagnostics", Json{{"path", "src/main.cpp"}}, 2);
    REQUIRE(diagnostics.contains("result"));
    CHECK(diagnostics["result"].contains("diagnostics"));
    CHECK(diagnostics["result"]["diagnostics"].is_array());
    CHECK(diagnostics["result"].contains("degraded"));

    const Json symbols =
        Call(server, "workspace/symbols", Json{{"query", ""}, {"maxResults", 50}}, 3);
    REQUIRE(symbols.contains("result"));
    CHECK(symbols["result"].contains("symbols"));
    CHECK(symbols["result"]["symbols"].is_array());

    // Diagnostics of an escaping path is rejected by the same guard.
    const Json escape =
        Call(server, "workspace/diagnostics", Json{{"path", "..\\outside.txt"}}, 4);
    CHECK(ErrorCode(escape) == kWorkspaceViolation);
}

TEST_CASE("ACP server trusted build and terminal gates are enforced",
          "[acp][server][security][v140]") {
    ServerFixture fixture;
    int buildCalls = 0;
    int terminalCalls = 0;
    AcpServerOptions trusted = fixture.Options(true);
    trusted.buildRunner = [&buildCalls](const Json& params, std::string*) {
        ++buildCalls;
        return Json{{"built", true}, {"source", params.value("source", "")}};
    };
    trusted.terminalRunner = [&terminalCalls](const Json& params, std::string*) {
        ++terminalCalls;
        return Json{{"terminalId", "mock-terminal"}, {"request", params.dump()}};
    };
    AcpServer server(trusted);
    Call(server, "initialize");
    const Json build = Call(server, "workspace/build", Json{{"source", "src/main.cpp"}}, 2);
    REQUIRE(build.contains("result"));
    CHECK(buildCalls == 1);
    const Json terminal =
        Call(server, "terminal/create",
             Json{{"command", Json::array({"cmd.exe", "/c", "echo hi"})}, {"cwd", "."}}, 3);
    REQUIRE(terminal.contains("result"));
    CHECK(terminalCalls == 1);

    // An untrusted or non-build-enabled workspace refuses before running code.
    AcpServerOptions untrusted = fixture.Options(false);
    untrusted.buildRunner = trusted.buildRunner;
    untrusted.terminalRunner = trusted.terminalRunner;
    AcpServer gated(untrusted);
    Call(gated, "initialize");
    CHECK(ErrorCode(Call(gated, "workspace/build", Json{{"source", "src/main.cpp"}}, 2)) ==
          kPermissionDenied);
    CHECK(ErrorCode(Call(gated, "terminal/create",
                         Json{{"command", Json::array({"cmd.exe"})}, {"cwd", "."}}, 3)) ==
          kPermissionDenied);
    CHECK(buildCalls == 1);
    CHECK(terminalCalls == 1);
}

TEST_CASE("ACP server rejects unknown methods and malformed frames",
          "[acp][server][v140]") {
    ServerFixture fixture;
    AcpServer server(fixture.Options(true));
    Call(server, "initialize");
    const Json unknown = Call(server, "workspace/delete_everything", Json::object(), 2);
    CHECK(ErrorCode(unknown) == kMethodNotFound);
    // A non-object / garbage line becomes a JSON-RPC parse error, not a crash.
    std::string error;
    const std::string malformed = server.handleLine("{not json", &error);
    REQUIRE_FALSE(malformed.empty());
    const auto parsed = parseLine(malformed, nullptr);
    REQUIRE(parsed.has_value());
    CHECK(parsed->kind == MessageKind::ErrorResponse);
    CHECK(parsed->errorCode == kParseError);
}

TEST_CASE("ACP server stdio loop answers a scripted session end-to-end",
          "[acp][server][v140]") {
    ServerFixture fixture;
    std::istringstream input(
        "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{}}\n"
        "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"fs/read_text_file\","
        "\"params\":{\"path\":\"src/main.cpp\"}}\n"
        "this is not json\n");
    std::ostringstream output;
    const int exitCode = runAcpServerLoop(fixture.Options(true), input, output);
    CHECK(exitCode == 0);
    // Exactly one reply line per request/garbage line: no log pollution.
    std::vector<std::string> lines;
    std::string line;
    std::istringstream reader(output.str());
    while (std::getline(reader, line)) {
        if (!line.empty()) lines.push_back(line);
    }
    REQUIRE(lines.size() == 3);
    for (const std::string& reply : lines) {
        const auto parsed = parseLine(reply, nullptr);
        INFO("reply: " << reply);
        REQUIRE(parsed.has_value());
        CHECK((parsed->kind == MessageKind::Response ||
               parsed->kind == MessageKind::ErrorResponse));
    }
    const auto readReply = parseLine(lines[1], nullptr);
    REQUIRE(readReply.has_value());
    CHECK(readReply->result["content"].get<std::string>().find("int main") !=
          std::string::npos);
}

// ---------------------------------------------------------------- v1.4.1 (T2.4)

TEST_CASE("ACP server allows workspace build output dirs but keeps secrets blocked",
          "[acp][server][security][v141]") {
    ServerFixture fixture;
    AcpServer server(fixture.Options(true));
    Call(server, "initialize");

    // v1.4.1 (ACP-R10-03): build/dist/out/target inside the workspace are
    // legitimate agent targets (read artifacts, clean dist).
    long long id = 10;
    for (const char* relative :
         {"build/app.exe", "dist/package.zip", "out/result.bin", "target/debug.log"}) {
        INFO("build output path: " << relative);
        const Json response = Call(server, "fs/read_text_file", Json{{"path", relative}}, id++);
        REQUIRE(response.contains("result"));
        CHECK_FALSE(response["result"]["content"].get<std::string>().empty());
    }
    // ...writable too.
    const Json buildWrite = Call(server, "fs/write_text_file",
                                 Json{{"path", "build/generated.cpp"},
                                      {"content", "// generated\n"}},
                                 20);
    REQUIRE(buildWrite.contains("result"));
    CHECK(ReadTextFile(fixture.root / "build" / "generated.cpp") == "// generated\n");

    // Secrets stay blocked: .git / .ssh / .env / .aws.
    for (const char* relative : {".git/config", ".ssh/id_rsa", ".env", ".aws/credentials"}) {
        INFO("sensitive path: " << relative);
        CHECK(ErrorCode(Call(server, "fs/read_text_file", Json{{"path", relative}}, id++)) ==
              kWorkspaceViolation);
        CHECK(ErrorCode(Call(server, "fs/write_text_file",
                             Json{{"path", relative}, {"content", "pwn"}}, id++)) ==
              kWorkspaceViolation);
    }
}

TEST_CASE("ACP server fs/write_text_file replaces the file atomically",
          "[acp][server][atomic][v141]") {
    ServerFixture fixture;
    AcpServer server(fixture.Options(true));
    Call(server, "initialize");
    const fs::path target = fixture.root / "notes.txt";
    const Json write = Call(server, "fs/write_text_file",
                            Json{{"path", "notes.txt"}, {"content", "atomic content\n"}}, 2);
    REQUIRE(write.contains("result"));
    CHECK(ReadTextFile(target) == "atomic content\n");
    // No sibling temp file may survive a successful replacement.
    std::size_t leftovers = 0;
    std::error_code ec;
    for (fs::directory_iterator it(fixture.root, ec), end; it != end && !ec; it.increment(ec)) {
        if (it->path().filename().string().find(".npide-acp-") != std::string::npos) {
            ++leftovers;
        }
    }
    CHECK(leftovers == 0);
}

TEST_CASE("ACP server keeps a JSON null id null and recovers from oversized lines",
          "[acp][server][protocol][v141]") {
    ServerFixture fixture;
    AcpServer server(fixture.Options(true));
    // A request with "id": null is answered with "id": null (never id 0).
    JsonRpcId nullId;
    nullId.hasValue = true;
    nullId.isNull = true;
    Json response;
    std::string error;
    REQUIRE(server.handleMessage(MakeRequest(nullId, "initialize", Json::object()), &response,
                                 &error));
    CHECK(response.contains("id"));
    CHECK(response["id"].is_null());
    CHECK(response.contains("result"));

    // runAcpServerLoop: an oversized NDJSON line is answered with a limit error
    // and the following valid requests are still served (no stuck transport).
    // v1.4.2 (SR-28 / BR-99): fs/read_text_file now requires a completed
    // initialize handshake, so the loop input negotiates one first.
    std::istringstream input(std::string(static_cast<std::size_t>(maxLineBytes()) + 16, 'x') +
                             "\n" +
                             "{\"jsonrpc\":\"2.0\",\"id\":6,\"method\":\"initialize\","
                             "\"params\":{}}\n" +
                             "{\"jsonrpc\":\"2.0\",\"id\":7,\"method\":\"fs/read_text_file\","
                             "\"params\":{\"path\":\"src/main.cpp\"}}\n");
    std::ostringstream output;
    CHECK(runAcpServerLoop(fixture.Options(true), input, output) == 0);
    std::vector<std::string> lines;
    std::istringstream reader(output.str());
    std::string line;
    while (std::getline(reader, line)) {
        if (!line.empty()) lines.push_back(line);
    }
    REQUIRE(lines.size() == 3);
    const auto first = parseLine(lines[0], nullptr);
    REQUIRE(first.has_value());
    CHECK(first->kind == MessageKind::ErrorResponse);
    CHECK(first->errorCode == kLimitExceeded);
    const auto initialized = parseLine(lines[1], nullptr);
    REQUIRE(initialized.has_value());
    CHECK(initialized->kind == MessageKind::Response);
    const auto second = parseLine(lines[2], nullptr);
    REQUIRE(second.has_value());
    CHECK(second->kind == MessageKind::Response);
    CHECK(second->result["content"].get<std::string>().find("int main") !=
          std::string::npos);
}

TEST_CASE("ACP server rejects capability requests before initialize",
          "[acp][server][protocol][v142]") {
    ServerFixture fixture;
    AcpServer server(fixture.Options(/*trusted=*/true));
    // SR-28 / BR-99: no workspace/reverse capability may be reached before the
    // JSON-RPC phase negotiation completed.
    const std::vector<std::pair<std::string, Json>> preflight = {
        {"session/new", Json{{"cwd", "."}}},
        {"session/prompt", Json{{"sessionId", "npide-session-1"}}},
        {"fs/read_text_file", Json{{"path", "notes.txt"}}},
        {"fs/write_text_file", Json{{"path", "notes.txt"}, {"content", "pwn"}}},
        {"workspace/diagnostics", Json{{"path", "."}}},
    };
    long long id = 1;
    for (const auto& [method, params] : preflight) {
        INFO("pre-initialize method: " << method);
        const Json response = Call(server, method, params, id++);
        REQUIRE(response.contains("error"));
        CHECK(ErrorCode(response) == kInvalidRequest);
        CHECK(response["error"]["message"].get<std::string>().find("initialize") !=
              std::string::npos);
    }
    // The write was refused before touching the filesystem.
    CHECK(ReadTextFile(fixture.root / "notes.txt") == "workspace note\n");
    CHECK(server.sessionCount() == 0);

    // After initialize the same requests are served again.
    const Json initialized = Call(server, "initialize", Json::object(), 20);
    REQUIRE(initialized.contains("result"));
    const Json session = Call(server, "session/new", Json{{"cwd", "."}}, 21);
    REQUIRE(session.contains("result"));
    CHECK(server.sessionCount() == 1);
    const Json read = Call(server, "fs/read_text_file", Json{{"path", "notes.txt"}}, 22);
    REQUIRE(read.contains("result"));
    CHECK(read["result"]["content"].get<std::string>() == "workspace note\n");
}
