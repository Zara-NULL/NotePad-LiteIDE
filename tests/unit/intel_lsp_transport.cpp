// SPDX-License-Identifier: MIT
// T2.1 / T2.3 regression tests for the LSP transport + protocol + state machine
// (LSP-R9-01 / LSP-R9-03, SR-20, RAC-64/66):
//   * a >200 KB `initialize` response (many 16 KB read chunks) must be decoded
//     without any frame corruption - the T2.1 serialized-pump end-to-end proof;
//   * `"id": 0` and JSON string `id` server->client requests must be answered
//     with the same JSON id type (the v1.3.0 client dropped id:0 as a
//     notification and could not parse string ids at all);
//   * a repeated didOpen must not reach the wire twice (400 ms warm-up poll);
//   * edits made while Starting must be coalesced into one didOpen;
//   * Ctrl+S (didSave) must reach the server;
//   * a crashed server must be restarted and its suspended documents replayed.
//
// Child process = this test binary with a hidden Catch2 tag. Catch2 reporter
// output is redirected to NUL with `-o NUL`, so stdout carries only the JSON-RPC
// frames written with WriteFile(GetStdHandle(STD_OUTPUT_HANDLE)).
#include "catch_amalgamated.hpp"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "core/ConfigStore.hpp"
#include "core/PathUtil.hpp"
#include "core/ThreadPool.hpp"
#include "editor/TextDocument.hpp"
#include "intelligence/DiagnosticBus.hpp"
#include "intelligence/LspClient.hpp"
#include "intelligence/LspManager.hpp"
#include "intelligence/LspProtocol.hpp"
#include "intelligence/LspTypes.hpp"
#include "security/Limits.hpp"

#pragma warning(push)
#pragma warning(disable : 4244 4267 4456 4458 4459 4611 4820)
#include <nlohmann/json.hpp>
#pragma warning(pop)

using namespace npide;

namespace {

namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;

constexpr const char* kBigFrameMarker = "npide-big-frame-filler";
constexpr std::size_t kBigFrameFillerBytes = 220 * 1024;  // > 200 KB, > 13 chunks

fs::path TestExecutablePath() {
    wchar_t buffer[32768] = {};
    const DWORD written = ::GetModuleFileNameW(nullptr, buffer, static_cast<DWORD>(std::size(buffer)));
    if (written == 0 || written >= std::size(buffer)) return {};
    return fs::path(std::wstring(buffer, static_cast<std::size_t>(written)));
}

fs::path CrashMarkerPath() {
    return TestExecutablePath().parent_path() / L"npide_mock_lsp_crash_once.marker";
}

bool WaitUntil(const std::function<bool()>& predicate, int timeoutMs = 20000) {
    const auto deadline = Clock::now() + std::chrono::milliseconds(timeoutMs);
    while (Clock::now() < deadline) {
        if (predicate()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return predicate();
}

bool WaitForStderr(LspClient& client, std::string_view needle, int timeoutMs = 20000) {
    return WaitUntil(
        [&client, needle]() { return client.recentStderr().find(needle) != std::string::npos; },
        timeoutMs);
}

LspServerConfig MakeMockConfig(std::vector<std::string> arguments) {
    LspServerConfig config;
    config.languageToken = "cpp";
    config.executable = TestExecutablePath();
    config.arguments = std::move(arguments);
    config.rootUri = "file:///D:/npide_lsp_test/workspace";
    config.initializationOptionsJson = "{}";
    config.workspaceConfigurationJson = "{}";
    config.memoryLimitMb = 256;
    config.trustedWorkspace = true;
    return config;
}

std::vector<std::string> MockArguments(const char* tag) {
    return {"-o", "NUL", tag};
}

// --------------------------------------------------------------- raw pipe IO
bool WriteAllRaw(HANDLE handle, std::string_view bytes) {
    std::size_t written = 0;
    while (written < bytes.size()) {
        DWORD chunk = 0;
        const DWORD request =
            static_cast<DWORD>(std::min<std::size_t>(bytes.size() - written, 1u << 20));
        if (::WriteFile(handle, bytes.data() + written, request, &chunk, nullptr) == 0 || chunk == 0) {
            return false;
        }
        written += chunk;
    }
    return true;
}

std::string EncodeFrame(std::string_view json) {
    std::string frame = "Content-Length: ";
    frame += std::to_string(json.size());
    frame += "\r\n\r\n";
    frame.append(json);
    return frame;
}

bool ReadLineRaw(HANDLE handle, std::string& line) {
    line.clear();
    for (;;) {
        char c = '\0';
        DWORD read = 0;
        if (::ReadFile(handle, &c, 1, &read, nullptr) == 0 || read == 0) return false;
        if (c == '\n') {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            return true;
        }
        line.push_back(c);
        if (line.size() > 16 * 1024) return false;
    }
}

bool ReadFrameRaw(HANDLE handle, std::string& body) {
    std::size_t contentLength = 0;
    bool sawLength = false;
    for (;;) {
        std::string line;
        if (!ReadLineRaw(handle, line)) return false;
        if (line.empty()) {
            if (!sawLength) continue;
            break;
        }
        const std::size_t colon = line.find(':');
        if (colon == std::string::npos) continue;
        std::string name = line.substr(0, colon);
        for (char& c : name) {
            if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
        }
        if (name != "content-length") continue;
        contentLength = static_cast<std::size_t>(std::stoull(line.substr(colon + 1)));
        sawLength = true;
    }
    if (!sawLength || contentLength == 0 || contentLength > 64u * 1024u * 1024u) return false;
    body.assign(contentLength, '\0');
    std::size_t received = 0;
    while (received < contentLength) {
        DWORD chunk = 0;
        const DWORD request =
            static_cast<DWORD>(std::min<std::size_t>(contentLength - received, 1u << 20));
        if (::ReadFile(handle, body.data() + received, request, &chunk, nullptr) == 0 || chunk == 0) {
            return false;
        }
        received += chunk;
    }
    return true;
}

// ------------------------------------------------------------- mini JSON scan
bool FindKey(std::string_view json, std::string_view key, std::size_t* valueOffset) {
    const std::string needle = "\"" + std::string(key) + "\"";
    const std::size_t found = json.find(needle);
    if (found == std::string_view::npos) return false;
    const std::size_t colon = json.find(':', found + needle.size());
    if (colon == std::string_view::npos) return false;
    std::size_t cursor = colon + 1;
    while (cursor < json.size() && (json[cursor] == ' ' || json[cursor] == '\t')) ++cursor;
    if (cursor >= json.size()) return false;
    *valueOffset = cursor;
    return true;
}

std::string ExtractString(std::string_view json, std::string_view key) {
    std::size_t offset = 0;
    if (!FindKey(json, key, &offset)) return {};
    if (json[offset] != '"') return {};
    std::string value;
    for (std::size_t i = offset + 1; i < json.size(); ++i) {
        const char c = json[i];
        if (c == '"') break;
        if (c == '\\' && i + 1 < json.size()) {
            ++i;
            switch (json[i]) {
                case 'n': value.push_back('\n'); break;
                case 'r': value.push_back('\r'); break;
                case 't': value.push_back('\t'); break;
                case '"': value.push_back('"'); break;
                case '\\': value.push_back('\\'); break;
                default: value.push_back(json[i]); break;
            }
            continue;
        }
        value.push_back(c);
    }
    return value;
}

// Raw JSON text of the "id" member (integer, quoted string, or empty when the
// message has no id at all - the exact distinction LspProtocol::hasId handles).
std::string ExtractIdJson(std::string_view json) {
    std::size_t offset = 0;
    if (!FindKey(json, "id", &offset)) return {};
    if (json[offset] == '"') {
        std::size_t end = offset + 1;
        while (end < json.size() && json[end] != '"') {
            if (json[end] == '\\') ++end;
            ++end;
        }
        if (end >= json.size()) return {};
        return std::string(json.substr(offset, end - offset + 1));
    }
    std::size_t end = offset;
    while (end < json.size() && (json[end] == '-' || (json[end] >= '0' && json[end] <= '9'))) ++end;
    if (end == offset) return {};
    return std::string(json.substr(offset, end - offset));
}

std::string JsonEscape(std::string_view text) {
    std::string escaped;
    escaped.reserve(text.size() + 8);
    for (const char c : text) {
        switch (c) {
            case '"': escaped += "\\\""; break;
            case '\\': escaped += "\\\\"; break;
            case '\n': escaped += "\\n"; break;
            case '\r': escaped += "\\r"; break;
            case '\t': escaped += "\\t"; break;
            default: escaped.push_back(c); break;
        }
    }
    return escaped;
}

std::string ResultMessage(std::string_view idJson, std::string_view resultJson) {
    if (idJson.empty()) idJson = "null";
    return "{\"jsonrpc\":\"2.0\",\"id\":" + std::string(idJson) + ",\"result\":" +
           std::string(resultJson) + "}";
}

std::string RequestMessage(std::string_view idJson, std::string_view method,
                           std::string_view paramsJson) {
    return "{\"jsonrpc\":\"2.0\",\"id\":" + std::string(idJson) + ",\"method\":\"" +
           std::string(method) + "\",\"params\":" + std::string(paramsJson) + "}";
}

std::string NotificationMessage(std::string_view method, std::string_view paramsJson) {
    return "{\"jsonrpc\":\"2.0\",\"method\":\"" + std::string(method) + "\",\"params\":" +
           std::string(paramsJson) + "}";
}

std::string InitializeResultBig() {
    // Position-dependent filler: two 16 KB slices of the body are never equal,
    // so the "shuffled chunks must not decode" assertion below is meaningful.
    std::string filler(kBigFrameFillerBytes, 'x');
    for (std::size_t index = 0; index < filler.size(); ++index) {
        filler[index] = static_cast<char>('a' + (index * 7 + index / 13) % 26);
    }
    std::string result;
    result.reserve(kBigFrameFillerBytes + 512);
    result += "{\"capabilities\":{\"textDocumentSync\":1,\"hoverProvider\":true,";
    result += "\"semanticTokensProvider\":{\"legend\":{\"tokenTypes\":[\"function\"],";
    result += "\"tokenModifiers\":[\"declaration\"]},\"full\":true}},";
    result += "\"serverInfo\":{\"name\":\"npide-mock-lsp\",\"version\":\"1.0.0\"},";
    result += "\"";
    result += kBigFrameMarker;
    result += "\":\"";
    result += filler;
    result += "\"}";
    return result;
}

void WriteStderrMarker(const char* text) {
    std::fputs(text, stderr);
    std::fflush(stderr);
}

void WriteCrashMarkerFile() {
    const std::wstring path = CrashMarkerPath().wstring();
    HANDLE file = ::CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                                FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return;
    DWORD written = 0;
    ::WriteFile(file, "crashed", 7, &written, nullptr);
    ::CloseHandle(file);
}

// ------------------------------------------------------- scripted mock server
class MockLspServer {
public:
    MockLspServer(HANDLE input, HANDLE output, bool slow, bool crashOnce)
        : input_(input), output_(output), slow_(slow), crashOnce_(crashOnce) {}

    int Run() {
        std::string body;
        while (ReadFrameRaw(input_, body)) {
            const std::string method = ExtractString(body, "method");
            const std::string idJson = ExtractIdJson(body);
            if (method.empty()) {
                HandleResponse(body, idJson);
                continue;
            }
            if (idJson.empty()) {
                if (!HandleNotification(method, body)) break;
            } else if (!HandleRequest(method, idJson)) {
                break;
            }
        }
        WriteStderrMarker("MOCK_EOF=1\n");
        return 0;
    }

private:
    bool Send(std::string_view json) { return WriteAllRaw(output_, EncodeFrame(json)); }

    bool HandleRequest(std::string_view method, const std::string& idJson) {
        if (method == "initialize") {
            if (slow_) ::Sleep(250);
            return Send(ResultMessage(idJson, InitializeResultBig()));
        }
        if (method == "shutdown") return Send(ResultMessage(idJson, "null"));
        return Send(ResultMessage(idJson, R"({"echo":true})"));
    }

    bool HandleResponse(std::string_view body, const std::string& idJson) {
        const bool hasResult = body.find("\"result\"") != std::string_view::npos;
        if (idJson == "0" && hasResult) idZeroOk_ = true;
        if (idJson == "\"npide-str-1\"" && hasResult) stringIdOk_ = true;
        if (idZeroOk_ && stringIdOk_ && !reportedIds_) {
            reportedIds_ = true;
            WriteStderrMarker("MOCK_IDS id0=1 str=1\n");
        }
        return true;
    }

    bool HandleNotification(std::string_view method, std::string_view body) {
        if (method == "initialized") {
            if (crashOnce_) {
                WriteCrashMarkerFile();
                WriteStderrMarker("MOCK_CRASH=1\n");
                ::_exit(1);
            }
            // T2.1: a server request with id 0 and a request with a string id.
            // Both must be answered with the same JSON id type.
            if (!Send(RequestMessage("0", "workspace/configuration",
                                     R"({"items":[{"section":"mock"}]})"))) {
                return false;
            }
            if (!Send(RequestMessage("\"npide-str-1\"", "workspace/workspaceFolders", "{}"))) {
                return false;
            }
            WriteStderrMarker("MOCK_READY=1\n");
            return true;
        }
        if (method == "textDocument/didOpen") {
            ++didOpenCount_;
            char line[64] = {};
            std::snprintf(line, sizeof(line), "DIDOPEN_COUNT=%d\n", didOpenCount_);
            WriteStderrMarker(line);
            if (slow_) {
                const std::string text = ExtractString(body, "text");
                WriteStderrMarker(text.find("final") != std::string::npos ? "MOCK_COALESCE=1\n"
                                                                          : "MOCK_COALESCE=0\n");
            }
            return true;
        }
        if (method == "textDocument/didChange") {
            ++didChangeCount_;
            char line[64] = {};
            std::snprintf(line, sizeof(line), "DIDCHANGE_COUNT=%d\n", didChangeCount_);
            WriteStderrMarker(line);
            return true;
        }
        if (method == "textDocument/didSave") {
            WriteStderrMarker("DOSAVE=1\n");
            return true;
        }
        return true;
    }

    HANDLE input_ = nullptr;
    HANDLE output_ = nullptr;
    bool slow_ = false;
    bool crashOnce_ = false;
    bool idZeroOk_ = false;
    bool stringIdOk_ = false;
    bool reportedIds_ = false;
    int didOpenCount_ = 0;
    int didChangeCount_ = 0;
};

}  // namespace

// ===========================================================================
// Child helper test cases (hidden: only run when selected by the parent).
// ===========================================================================
TEST_CASE("scripted mock LSP server child", "[.][lsp-mock-child]") {
    MockLspServer server(::GetStdHandle(STD_INPUT_HANDLE), ::GetStdHandle(STD_OUTPUT_HANDLE),
                         /*slow=*/false, /*crashOnce=*/false);
    if (server.Run() != 0) std::_Exit(2);
}

TEST_CASE("scripted slow mock LSP server child", "[.][lsp-mock-child-slow]") {
    MockLspServer server(::GetStdHandle(STD_INPUT_HANDLE), ::GetStdHandle(STD_OUTPUT_HANDLE),
                         /*slow=*/true, /*crashOnce=*/false);
    if (server.Run() != 0) std::_Exit(2);
}

TEST_CASE("scripted crash-once mock LSP server child", "[.][lsp-mock-child-crash-once]") {
    const bool crashOnce = !fs::is_regular_file(CrashMarkerPath());
    MockLspServer server(::GetStdHandle(STD_INPUT_HANDLE), ::GetStdHandle(STD_OUTPUT_HANDLE),
                         /*slow=*/false, /*crashOnce=*/crashOnce);
    if (server.Run() != 0) std::_Exit(2);
}

// ===========================================================================
// Protocol-level regression: >200 KB frame split into 16 KB read chunks.
// ===========================================================================
TEST_CASE("FrameDecoder reassembles a 220 KB body split into 16 KB chunks",
          "[intel][lsp][transport]") {
    lsp::FrameDecoder decoder;
    std::string body = InitializeResultBig();
    REQUIRE(body.size() > 200 * 1024);
    const std::string frame = lsp::encodeFrame(body);
    // Feed it exactly like the pipe reader does: 16 KB blocks, in order.
    std::size_t offset = 0;
    std::size_t chunks = 0;
    while (offset < frame.size()) {
        const std::size_t count = std::min<std::size_t>(16 * 1024, frame.size() - offset);
        decoder.append(std::string_view(frame).substr(offset, count));
        offset += count;
        ++chunks;
        std::string decoded;
        if (decoder.next(decoded)) {
            CHECK(decoded == body);
            CHECK(offset == frame.size());
        }
    }
    INFO("chunks fed: " << chunks);
    CHECK(chunks > 13);
    CHECK(decoder.bufferedBytes() == 0);
    CHECK(decoder.lastError().empty());

    // The exact failure mode of the v1.3.0 out-of-order delivery: appending the
    // same chunks shuffled can never produce the original body again.
    lsp::FrameDecoder shuffled;
    std::vector<std::string> blocks;
    for (std::size_t start = 0; start < frame.size(); start += 16 * 1024) {
        blocks.emplace_back(frame.substr(start, 16 * 1024));
    }
    if (blocks.size() > 2) std::swap(blocks[1], blocks[2]);
    for (const std::string& block : blocks) shuffled.append(block);
    std::string decoded;
    const bool produced = shuffled.next(decoded);
    CHECK_FALSE((produced && decoded == body));
}

TEST_CASE("JSON-RPC id presence and id type drive request classification",
          "[intel][lsp][protocol]") {
    // A notification has no id member at all.
    const lsp::Message notification =
        lsp::parseMessage(R"({"jsonrpc":"2.0","method":"window/logMessage","params":{}})");
    CHECK(notification.kind == lsp::MessageKind::Notification);
    CHECK_FALSE(notification.hasId);

    // "id": 0 is a REQUEST (the v1.3.0 `id != 0` check dropped it).
    const lsp::Message idZero = lsp::parseMessage(
        R"({"jsonrpc":"2.0","id":0,"method":"workspace/configuration","params":{"items":[]}})");
    CHECK(idZero.kind == lsp::MessageKind::ServerRequest);
    CHECK(idZero.hasId);
    CHECK_FALSE(idZero.idIsString);
    CHECK(idZero.id == 0);
    CHECK(idZero.idJson() == "0");

    // String ids are valid JSON-RPC ids and must be echoed as strings.
    const lsp::Message stringId = lsp::parseMessage(
        R"({"jsonrpc":"2.0","id":"npide-str-1","method":"workspace/workspaceFolders"})");
    CHECK(stringId.kind == lsp::MessageKind::ServerRequest);
    CHECK(stringId.hasId);
    CHECK(stringId.idIsString);
    CHECK(stringId.stringId == "npide-str-1");
    CHECK(stringId.idJson() == "\"npide-str-1\"");

    // Ordinary integer request / response routing still works.
    const lsp::Message request = lsp::parseMessage(
        R"({"jsonrpc":"2.0","id":42,"method":"textDocument/hover","params":{}})");
    CHECK(request.kind == lsp::MessageKind::ServerRequest);
    CHECK(request.id == 42);
    const lsp::Message response =
        lsp::parseMessage(R"({"jsonrpc":"2.0","id":42,"result":{"contents":"x"}})");
    CHECK(response.kind == lsp::MessageKind::Response);
    CHECK(response.hasId);
    CHECK(response.id == 42);
    const lsp::Message error =
        lsp::parseMessage(R"({"jsonrpc":"2.0","id":42,"error":{"code":-32601,"message":"no"}})");
    CHECK(error.kind == lsp::MessageKind::ErrorResponse);
    CHECK(error.errorMessage == "no");

    // Response builders must preserve the exact id JSON type.
    nlohmann::json j0 = nlohmann::json::parse(lsp::makeResultForRequest(idZero, "null"));
    CHECK(j0["id"].is_number_integer());
    CHECK(j0["id"].get<int>() == 0);
    nlohmann::json js = nlohmann::json::parse(lsp::makeResultForRequest(stringId, "null"));
    CHECK(js["id"].is_string());
    CHECK(js["id"].get<std::string>() == "npide-str-1");
    nlohmann::json je = nlohmann::json::parse(lsp::makeErrorForRequest(stringId, -32601, "no"));
    CHECK(je["id"].is_string());
    CHECK(je["error"]["code"].get<int>() == -32601);
}

TEST_CASE("initialize params use a legal null rootUri without a workspace and a 4 GB LSP cap",
          "[intel][lsp][transport][rooturi]") {
    // T2.1 / SR-20: the v1.3.0 manager built "file:///" from an empty project
    // root; an empty root must become JSON null (rootUri + workspaceFolders),
    // not the illegal "file:///" single-file root.
    LspServerConfig noRoot;
    noRoot.languageToken = "cpp";
    noRoot.executable = fs::path("C:/fake/clangd.exe");
    noRoot.rootUri = std::string();  // no workspace
    noRoot.initializationOptionsJson = "{}";
    const nlohmann::json noRootParams =
        nlohmann::json::parse(LspClient::makeInitializeParamsJson(noRoot), nullptr, false);
    REQUIRE(noRootParams.is_object());
    CHECK(noRootParams["rootUri"].is_null());
    CHECK(noRootParams["workspaceFolders"].is_null());
    CHECK(noRootParams.dump().find("file:///") == std::string::npos);

    // A real workspace keeps the file URI + a one-element workspaceFolders array.
    LspServerConfig withRoot = noRoot;
    withRoot.rootUri = "file:///D:/npide_lsp_test/workspace";
    const nlohmann::json withRootParams =
        nlohmann::json::parse(LspClient::makeInitializeParamsJson(withRoot), nullptr, false);
    REQUIRE(withRootParams["rootUri"].is_string());
    REQUIRE(withRootParams["workspaceFolders"].is_array());
    CHECK(withRootParams["workspaceFolders"].size() == 1);
    CHECK(withRootParams["workspaceFolders"][0]["uri"] == "file:///D:/npide_lsp_test/workspace");

    // T2.2 / SR-21: Roslyn/V8 need more than the old 1536 MB hard commit cap.
    CHECK(limits::kLspMemorySoftLimitMb == 4096);
    CHECK(LspServerConfig{}.memoryLimitMb == 4096);
}

// ===========================================================================
// End-to-end: >200 KB initialize response + id:0/string id + didOpen/didSave.
// ===========================================================================
TEST_CASE("LspClient survives a >200 KB initialize frame and answers id 0 / string ids",
          "[intel][lsp][transport][mock]") {
    ThreadPool pool(2, "lsp-transport-test");
    LspClient client(pool);
    const std::string uri = "file:///D:/npide_lsp_test/transport.cpp";
    std::string error;
    REQUIRE(client.start(MakeMockConfig(MockArguments("[lsp-mock-child]")), &error));
    INFO("start error: " << error);
    // Ready is only reachable when the 220 KB initialize body was reassembled and
    // parsed correctly through the ProcessRunner pump.
    REQUIRE(WaitUntil([&client]() { return client.state() == LspServerState::Ready; }, 30000));
    // The mock reports when the client answered `"id": 0` and `"id": "npide-str-1"`.
    REQUIRE(WaitForStderr(client, "MOCK_IDS id0=1 str=1", 20000));

    // Request/response routing still works after the string-id server request.
    std::atomic<bool> responseReceived{false};
    client.request("textDocument/documentSymbol", "{}", [&](const std::string&, bool ok) {
        responseReceived.store(ok);
    });
    CHECK(WaitUntil([&]() { return responseReceived.load(); }, 10000));

    // T2.3: a repeated didOpen must not reach the wire twice (the 400 ms
    // warm-up poll calls openDocument again and again).
    client.didOpen(uri, "cpp", "int x;\n", 1);
    REQUIRE(WaitForStderr(client, "DIDOPEN_COUNT=1", 10000));
    client.didOpen(uri, "cpp", "int x;\n", 2);
    client.didOpen(uri, "cpp", "int x;\n", 3);
    std::this_thread::sleep_for(std::chrono::milliseconds(400));
    CHECK(client.recentStderr().find("DIDOPEN_COUNT=2") == std::string::npos);
    CHECK(client.recentStderr().find("DIDOPEN_COUNT=1") != std::string::npos);

    // T2.3: didSave reaches the server once the document is open.
    client.didSave(uri);
    CHECK(WaitForStderr(client, "DOSAVE=1", 10000));

    // stderr is sanitized into the ring buffer instead of being discarded.
    CHECK_FALSE(client.recentStderr().empty());
    client.stop();
    CHECK(client.state() == LspServerState::Stopped);
}

// ===========================================================================
// Starting-state edit coalescing.
// ===========================================================================
TEST_CASE("LspClient coalesces edits made while Starting into one didOpen",
          "[intel][lsp][mock][state]") {
    ThreadPool pool(2, "lsp-coalesce-test");
    LspClient client(pool);
    const std::string uri = "file:///D:/npide_lsp_test/coalesce.cpp";
    std::string error;
    REQUIRE(client.start(MakeMockConfig(MockArguments("[lsp-mock-child-slow]")), &error));
    REQUIRE(client.state() == LspServerState::Starting);
    client.didOpen(uri, "cpp", "first version\n", 1);
    client.didChange(uri, "second version\n", 2);
    client.didChange(uri, "final version\n", 3);
    REQUIRE(WaitUntil([&client]() { return client.state() == LspServerState::Ready; }, 30000));
    // Exactly one didOpen carrying the final text, no lost edit and no duplicate.
    CHECK(WaitForStderr(client, "MOCK_COALESCE=1", 15000));
    CHECK(client.recentStderr().find("DIDOPEN_COUNT=1") != std::string::npos);
    client.stop();
}

// ===========================================================================
// Crash -> Failed (documents cleared) -> restart -> replayed documents.
// ===========================================================================
TEST_CASE("LspManager restarts a crashed server and replays its suspended documents",
          "[intel][lsp][mock][manager][state]") {
    std::error_code removeError;
    fs::remove(CrashMarkerPath(), removeError);
    ThreadPool pool(2, "lsp-crash-restart-test");
    auto diagnosticsBus = std::make_shared<DiagnosticBus>();
    AppPaths paths = AppPaths::resolve(fs::current_path());
    LspManager manager(pool, paths, diagnosticsBus);
    manager.addManualServer(LanguageId::Cpp, TestExecutablePath(),
                            MockArguments("[lsp-mock-child-crash-once]"));

    const fs::path file = fs::current_path() / "npide_lsp_crash_recovery.cpp";
    std::string error;
    auto document = TextDocument::fromText(file, "int crash_recovery;\n", TextMetadata{}, &error);
    REQUIRE(document != nullptr);
    DependencyContext context;
    context.projectRoot = fs::current_path();
    manager.openDocument(document, LanguageId::Cpp, context, true);

    // First instance crashes right after `initialized`.
    REQUIRE(WaitUntil([&manager]() {
        return manager.state(LanguageId::Cpp) == LspServerState::Failed ||
               manager.state(LanguageId::Cpp) == LspServerState::CircuitOpen;
    }, 30000));
    CHECK(manager.state(LanguageId::Cpp) == LspServerState::Failed);

    // Recovery: restart clears the failure and replays the suspended document.
    REQUIRE(manager.restart(LanguageId::Cpp));
    REQUIRE(WaitUntil([&manager]() {
        return manager.state(LanguageId::Cpp) == LspServerState::Ready;
    }, 30000));
    CHECK(WaitUntil([&manager]() {
        for (const LspServerStatus& row : manager.statusSnapshot()) {
            if (row.language != LanguageId::Cpp) continue;
            return row.stderrSummary.find("DIDOPEN_COUNT=1") != std::string::npos &&
                   row.stderrSummary.find("MOCK_READY=1") != std::string::npos;
        }
        return false;
    }, 20000));
    // Ctrl+S path.
    manager.saveDocument(file);
    CHECK(WaitUntil([&manager]() {
        for (const LspServerStatus& row : manager.statusSnapshot()) {
            if (row.language == LanguageId::Cpp) {
                return row.stderrSummary.find("DOSAVE=1") != std::string::npos;
            }
        }
        return false;
    }, 15000));
    manager.closeDocument(file);
    manager.shutdown();
    fs::remove(file, removeError);
    fs::remove(CrashMarkerPath(), removeError);
}

// ===========================================================================
// T0.2 / LSP-R10-01 / RAC-71: destroying an LspClient while its ProcessRunner
// exit callback is still queued on the thread pool must not use-after-free.
// The old `impl_` was a unique_ptr and the callbacks captured a raw Impl*, so
// this loop was an ASan-detected heap-use-after-free. `NPIDE_LSP_LIFECYCLE_ITERS`
// lets the ASan gate run the full 1000 cycles.
// ===========================================================================
TEST_CASE("LspClient start/stop/destroy cycles are use-after-free free (LSP-R10-01)",
          "[intel][lsp][transport][lifecycle][r10][uaf]") {
    int iterations = 24;
    // Read with the Win32 API instead of getenv(): the ASan/RelWithDebInfo gate
    // builds with warnings-as-errors and CRT deprecates getenv (C4996).
    wchar_t iterationsText[32] = {};
    const DWORD iterationsLength =
        ::GetEnvironmentVariableW(L"NPIDE_LSP_LIFECYCLE_ITERS", iterationsText,
                                  static_cast<DWORD>(std::size(iterationsText)));
    if (iterationsLength > 0 && iterationsLength < std::size(iterationsText)) {
        const int parsed = _wtoi(iterationsText);
        if (parsed > 0) iterations = parsed;
    }
    ThreadPool pool(2, "lsp-lifecycle-test");
    const LspServerConfig config = MakeMockConfig(MockArguments("[lsp-mock-child]"));
    for (int i = 0; i < iterations; ++i) {
        auto client = std::make_unique<LspClient>(pool);
        std::string error;
        REQUIRE(client->start(config, &error));
        if ((i % 4) == 0) {
            // Every fourth cycle lets the child reach Ready so the queued exit
            // callback really runs against a fully initialised Impl.
            (void)WaitUntil([&client]() { return client->state() == LspServerState::Ready; },
                            20000);
        }
        client->stop();
        // Destructor runs while ProcessRunner's async exit callback may still be
        // in flight - the exact LSP-R10-01 Use-After-Free window.
        client.reset();
    }
    CHECK(iterations > 0);
}

// ===========================================================================
// T0.2 / LSP-R10-01: an exit delivered by a previous child generation after a
// restart must not reset (Failed/CircuitOpen) or clear the new session.
// ===========================================================================
TEST_CASE("a stale exit after restart cannot reset the new LSP generation (LSP-R10-01)",
          "[intel][lsp][mock][lifecycle][r10]") {
    ThreadPool pool(2, "lsp-generation-test");
    LspClient client(pool);
    const LspServerConfig config = MakeMockConfig(MockArguments("[lsp-mock-child-slow]"));
    std::string error;
    REQUIRE(client.start(config, &error));
    REQUIRE(WaitUntil([&client]() { return client.state() == LspServerState::Ready; }, 30000));
    // Restart repeatedly while the previous child's exit callback is still being
    // delivered by the pool: the old generation must be ignored.
    for (int i = 0; i < 3; ++i) {
        REQUIRE(client.start(config, &error));
        REQUIRE(WaitUntil([&client]() { return client.state() == LspServerState::Ready; },
                          30000));
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(800));
    CHECK(client.state() == LspServerState::Ready);
    // T2.1 / RAC-88: replacing a live child is a deliberate stop, so the
    // cancelled exits must not inflate the breaker (the v1.4.1 window counted a
    // late exit as a crash of the new session).
    CHECK(client.crashCount() == 0);
    CHECK_FALSE(client.circuitOpen());
    const std::string uri = "file:///D:/npide_lsp_test/generation.cpp";
    client.didOpen(uri, "cpp", "int generation_wins;\n", 1);
    CHECK(WaitForStderr(client, "DIDOPEN_COUNT=1", 15000));
    client.stop();
    CHECK(client.state() == LspServerState::Stopped);
}

// ===========================================================================
// T2.1 / LSP-R11-01 / SR-28 / RAC-88: the stop()/start() generation window.
// 500 stop+start cycles with the retired child's exit injected late: every stale
// exit must be classified Stale (0 mis-reported Failed, 0 breaker inflation),
// while an unexpected exit of the *current* child still classifies Crashed and a
// cancelled current child classifies Stopped. The production start()/stop() use
// this exact guard (lsp::ProcessGeneration), so the ordering regression is
// testable without spawning 1000 real child processes.
// ===========================================================================
TEST_CASE("500 LspClient stop/start cycles drop late child exits (LSP-R11-01)",
          "[intel][lsp][generation][r11]") {
    using Generation = npide::lsp::ProcessGeneration;
    using Disposition = Generation::ExitDisposition;
    Generation generations;
    std::uint64_t newestGeneration = 0;
    for (int cycle = 0; cycle < 500; ++cycle) {
        // start(): bump the generation BEFORE re-arming the session.
        const std::uint64_t childGeneration = generations.begin();
        REQUIRE(childGeneration > newestGeneration);
        newestGeneration = childGeneration;
        REQUIRE(generations.current() == childGeneration);
        REQUIRE_FALSE(generations.stopping());
        // A genuine crash of the current child is still detected...
        CHECK(generations.classifyExit(childGeneration, false) == Disposition::Crashed);
        // ...while a deliberately cancelled current child is a stop, not a crash.
        CHECK(generations.classifyExit(childGeneration, true) == Disposition::Stopped);
        // stop(): retire first, then kill/join the child.
        generations.retire();
        REQUIRE(generations.stopping());
        // The delayed onExit of the retired child must never count as a crash.
        CHECK(generations.classifyExit(childGeneration, false) == Disposition::Stale);
        // Restart immediately: the very same delayed callback is still stale, and
        // the freshly armed child is not poisoned by it.
        const std::uint64_t restartedGeneration = generations.begin();
        REQUIRE(restartedGeneration > childGeneration);
        newestGeneration = restartedGeneration;
        CHECK(generations.classifyExit(childGeneration, false) == Disposition::Stale);
        CHECK(generations.classifyExit(childGeneration, true) == Disposition::Stale);
        CHECK(generations.classifyExit(restartedGeneration, false) == Disposition::Crashed);
        // Leave the cycle in the stopped state for the next iteration.
        generations.retire();
        CHECK(generations.classifyExit(restartedGeneration, false) == Disposition::Stale);
    }
    // 500 cycles x 2 bumps per cycle (start + the closing stop) = 2000 bumps;
    // the last restart took generation 1999 and the final stop retired it to 2000.
    CHECK(newestGeneration == 1999);
    CHECK(generations.current() == 2000);
}

// ===========================================================================
// T3.3 / LSP-R10-02 / RAC-81: the crash window must be owned by LspManager so
// three real crashes inside 120 s reach CircuitOpen even though ensureClient()
// destroys and recreates the LspClient each time. Only resetCircuit() may clear
// it; restart() must NOT bypass the latched breaker.
// ===========================================================================
TEST_CASE("LspManager latches CircuitOpen across client rebuilds (LSP-R10-02)",
          "[intel][lsp][mock][manager][r10]") {
    std::error_code removeError;
    fs::remove(CrashMarkerPath(), removeError);
    ThreadPool pool(2, "lsp-manager-breaker-test");
    auto diagnosticsBus = std::make_shared<DiagnosticBus>();
    AppPaths paths = AppPaths::resolve(fs::current_path());
    LspManager manager(pool, paths, diagnosticsBus);
    manager.addManualServer(LanguageId::Cpp, TestExecutablePath(),
                            MockArguments("[lsp-mock-child-crash-once]"));

    const fs::path file = fs::current_path() / "npide_lsp_breaker.cpp";
    std::string error;
    auto document = TextDocument::fromText(file, "int breaker;\n", TextMetadata{}, &error);
    REQUIRE(document != nullptr);
    DependencyContext context;
    context.projectRoot = fs::current_path();
    manager.openDocument(document, LanguageId::Cpp, context, false);

    const auto crashed = [&manager]() {
        const LspServerState state = manager.state(LanguageId::Cpp);
        return state == LspServerState::Failed || state == LspServerState::CircuitOpen;
    };
    REQUIRE(WaitUntil(crashed, 30000));
    // Two more crashes on freshly created clients (each restart deletes the old
    // LspClient, which is exactly what used to reset the per-client window).
    for (int crashIndex = 1; crashIndex < limits::kLspCrashCircuitThreshold; ++crashIndex) {
        fs::remove(CrashMarkerPath(), removeError);
        INFO("restart #" << crashIndex);
        REQUIRE(manager.restart(LanguageId::Cpp));
        REQUIRE(WaitUntil(crashed, 30000));
    }
    REQUIRE(manager.state(LanguageId::Cpp) == LspServerState::CircuitOpen);

    // The panel snapshot exposes the latched breaker and a diagnosable reason.
    bool rowFound = false;
    for (const LspServerStatus& row : manager.statusSnapshot()) {
        if (row.language != LanguageId::Cpp) continue;
        rowFound = true;
        CHECK(row.circuitOpen);
        CHECK(row.state == LspServerState::CircuitOpen);
        CHECK_FALSE(row.launchError.empty());
    }
    CHECK(rowFound);

    // restart() (panel "重启") must not clear the manager breaker.
    CHECK_FALSE(manager.restart(LanguageId::Cpp));
    CHECK(manager.state(LanguageId::Cpp) == LspServerState::CircuitOpen);

    // Only the explicit reset clears it; afterwards a restart is allowed again.
    manager.resetCircuit(LanguageId::Cpp);
    CHECK(manager.state(LanguageId::Cpp) != LspServerState::CircuitOpen);
    // The crash-once marker now exists, so the next child exits cleanly.
    REQUIRE(manager.restart(LanguageId::Cpp));
    CHECK(WaitUntil(
        [&manager]() { return manager.state(LanguageId::Cpp) == LspServerState::Ready; }, 30000));
    manager.closeDocument(file);
    manager.shutdown();
    fs::remove(file, removeError);
    fs::remove(CrashMarkerPath(), removeError);
}

// ===========================================================================
// LSP-R12-01 / SR-30 / RAC-96: concurrent start / first-response / stop. Each
// client owns its own Impl and only shares the ThreadPool, so this runs real
// child processes whose `initialize` response may be decoded from pool threads
// while another client resets its decoder. The v1.4.2 code reset the decoder
// without decoderMutex and wrote a plain `initializeId` after ProcessRunner had
// already spawned the read thread; this case fails (crash / never Ready) under
// ASan/TSan for that ordering and passes with the atomic + mutex fix.
// ===========================================================================
TEST_CASE("concurrent LspClient start / first response / stop cycles are race free (LSP-R12-01)",
          "[intel][lsp][transport][concurrency][r12]") {
    constexpr int kClients = 4;
    constexpr int kCycles = 2;
    ThreadPool pool(8, "lsp-concurrent-start-test");
    const LspServerConfig config = MakeMockConfig(MockArguments("[lsp-mock-child]"));
    std::atomic<int> startFailures{0};
    std::atomic<int> readyCount{0};
    std::atomic<int> responseCount{0};

    for (int cycle = 0; cycle < kCycles; ++cycle) {
        std::vector<std::unique_ptr<LspClient>> clients;
        clients.reserve(kClients);
        for (int i = 0; i < kClients; ++i) clients.push_back(std::make_unique<LspClient>(pool));
        startFailures.store(0);
        readyCount.store(0);
        responseCount.store(0);

        // Phase A: all clients start on their own thread simultaneously; each
        // must decode its initialize response (first response) and answer one
        // request while the other handshakes are still racing.
        std::vector<std::thread> starters;
        starters.reserve(kClients);
        for (int i = 0; i < kClients; ++i) {
            LspClient* client = clients[static_cast<std::size_t>(i)].get();
            starters.emplace_back([&, client]() {
                std::string error;
                if (!client->start(config, &error)) {
                    startFailures.fetch_add(1);
                    return;
                }
                if (!WaitUntil([client]() { return client->state() == LspServerState::Ready; },
                               30000)) {
                    return;
                }
                readyCount.fetch_add(1);
                std::atomic<bool> got{false};
                client->request("textDocument/documentSymbol", "{}",
                                [&got](const std::string&, bool ok) { got.store(ok); });
                if (WaitUntil([&got]() { return got.load(); }, 10000)) {
                    responseCount.fetch_add(1);
                }
            });
        }
        for (std::thread& thread : starters) thread.join();
        INFO("cycle " << cycle << " startFailures=" << startFailures.load()
                      << " ready=" << readyCount.load()
                      << " firstResponse=" << responseCount.load());
        CHECK(startFailures.load() == 0);
        CHECK(readyCount.load() == kClients);
        CHECK(responseCount.load() == kClients);

        // Phase B: all clients stop concurrently. stop() retires the generation
        // and resets the decoder under decoderMutex while pool callbacks may
        // still deliver output - the LSP-R12-01 race window.
        std::vector<std::thread> stoppers;
        stoppers.reserve(kClients);
        for (const std::unique_ptr<LspClient>& client : clients) {
            stoppers.emplace_back([client = client.get()]() { client->stop(); });
        }
        for (std::thread& thread : stoppers) thread.join();
        for (const std::unique_ptr<LspClient>& client : clients) {
            CHECK(client->state() == LspServerState::Stopped);
            CHECK(client->crashCount() == 0);
        }

        // Phase C: start followed immediately by stop, without waiting for the
        // handshake, on every client in parallel: the initialize response can
        // still be in flight when the decoder is reset.
        std::vector<std::thread> quickStoppers;
        quickStoppers.reserve(kClients);
        for (const std::unique_ptr<LspClient>& client : clients) {
            quickStoppers.emplace_back([&, ptr = client.get()]() {
                std::string error;
                ptr->start(config, &error);
                ptr->stop();
            });
        }
        for (std::thread& thread : quickStoppers) thread.join();
        for (const std::unique_ptr<LspClient>& client : clients) {
            CHECK(client->state() == LspServerState::Stopped);
            CHECK(client->crashCount() == 0);
            CHECK_FALSE(client->circuitOpen());
        }
    }
}
