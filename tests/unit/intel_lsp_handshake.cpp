// SPDX-License-Identifier: MIT
// T2.6 / SR-18 / RAC-58 regression tests for the LspClient side:
//   * the `initialize` capabilities must advertise the full standard
//     semanticTokens tokenTypes / tokenModifiers legend (v1.2.0 sent empty
//     arrays, so compatible servers returned no semantic tokens);
//   * LspServerState::Ready must only be published after the `initialized`
//     notification, `workspace/didChangeConfiguration` and every queued
//     didOpen have been written to the server.
// The second case runs against the scripted mock LSP server: the client sends a
// hover request from inside the Ready state callback, and the mock answers in
// strict wire order, so the flushed didOpen diagnostics must arrive first.
#include "catch_amalgamated.hpp"

#include <windows.h>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <functional>
#include <iterator>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "core/ConfigStore.hpp"
#include "core/ThreadPool.hpp"
#include "intelligence/LspClient.hpp"
#include "intelligence/LspTypes.hpp"

#pragma warning(push)
#pragma warning(disable : 4244 4267 4456 4458 4459 4611 4820)
#include <nlohmann/json.hpp>
#pragma warning(pop)

using namespace npide;
using json = nlohmann::json;

namespace {

namespace fs = std::filesystem;

fs::path ModuleDirectory() {
    wchar_t buffer[32768] = {};
    const DWORD written = ::GetModuleFileNameW(nullptr, buffer, static_cast<DWORD>(std::size(buffer)));
    if (written == 0 || written >= std::size(buffer)) return fs::current_path();
    return fs::path(std::wstring(buffer, static_cast<std::size_t>(written))).parent_path();
}

fs::path MockServerPath() { return ModuleDirectory() / L"npide_mock_lsp_server.exe"; }

bool MockServerAvailable() {
    std::error_code error;
    return fs::is_regular_file(MockServerPath(), error) && !error;
}

bool WaitUntil(const std::function<bool()>& predicate, int timeoutMs) {
    const auto start = std::chrono::steady_clock::now();
    while (!predicate()) {
        const double elapsed =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
        if (elapsed > static_cast<double>(timeoutMs)) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return true;
}

LspServerConfig MakeMockConfig(std::vector<std::string> arguments) {
    LspServerConfig config;
    config.languageToken = "cpp";
    config.executable = MockServerPath();
    config.arguments = std::move(arguments);
    config.rootUri = "file:///D:/npide_lsp_test/workspace";
    config.initializationOptionsJson = "{}";
    config.workspaceConfigurationJson = "{}";
    config.memoryLimitMb = 64;
    config.trustedWorkspace = true;
    return config;
}

}  // namespace

TEST_CASE("initialize capabilities advertise the full semantic token legend",
          "[intel][lsp][capabilities]") {
    LspServerConfig config;
    config.languageToken = "cpp";
    config.executable = fs::path("C:/fake/clangd.exe");
    config.rootUri = "file:///D:/npide_lsp_test/workspace";
    config.initializationOptionsJson = R"({"fallbackFlags":["-std=c++20"]})";
    config.workspaceConfigurationJson = "{}";

    const json params = json::parse(LspClient::makeInitializeParamsJson(config), nullptr, false);
    REQUIRE(params.is_object());
    CHECK(params["processId"].is_null());
    CHECK(params["rootUri"] == "file:///D:/npide_lsp_test/workspace");
    CHECK(params["clientInfo"]["name"] == "NotePad-LiteIDE");
    CHECK(params["initializationOptions"]["fallbackFlags"][0] == "-std=c++20");
    CHECK(params["trace"] == "off");
    REQUIRE(params["workspaceFolders"].is_array());
    REQUIRE(params["workspaceFolders"].size() == 1);

    const json& semanticTokens = params["capabilities"]["textDocument"]["semanticTokens"];
    REQUIRE(semanticTokens.is_object());
    CHECK(semanticTokens["requests"]["full"] == true);
    CHECK(semanticTokens["formats"][0] == "relative");

    // LSP 3.17 standard token types: all 23 must be declared.
    const char* const expectedTypes[] = {
        "namespace", "type",     "class",        "enum",       "interface",  "struct",
        "typeParameter", "parameter", "variable",  "property",   "enumMember", "event",
        "function",  "method",   "macro",        "keyword",    "modifier",   "comment",
        "string",    "number",   "regexp",       "operator",   "decorator"};
    REQUIRE(semanticTokens["tokenTypes"].is_array());
    CHECK(semanticTokens["tokenTypes"].size() == std::size(expectedTypes));
    for (const char* expected : expectedTypes) {
        bool found = false;
        for (const json& advertised : semanticTokens["tokenTypes"]) {
            if (advertised.is_string() && advertised.get<std::string>() == expected) found = true;
        }
        INFO("missing semantic token type: " << expected);
        CHECK(found);
    }
    const char* const expectedModifiers[] = {"declaration", "definition", "readonly",   "static",
                                             "deprecated",  "abstract",   "async",      "modification",
                                             "documentation", "defaultLibrary"};
    REQUIRE(semanticTokens["tokenModifiers"].is_array());
    CHECK(semanticTokens["tokenModifiers"].size() == std::size(expectedModifiers));
    for (const char* expected : expectedModifiers) {
        bool found = false;
        for (const json& advertised : semanticTokens["tokenModifiers"]) {
            if (advertised.is_string() && advertised.get<std::string>() == expected) found = true;
        }
        INFO("missing semantic token modifier: " << expected);
        CHECK(found);
    }
}

TEST_CASE("Ready is only published after initialized and the queued didOpen flush",
          "[intel][lsp][mock][handshake]") {
    if (!MockServerAvailable()) SKIP("npide_mock_lsp_server.exe not built next to the test binary");
    ThreadPool pool(2, "lsp-handshake");
    LspClient client(pool);

    const std::string uri = "file:///D:/npide_lsp_test/handshake.cpp";
    std::atomic<int> sequence{0};
    std::atomic<int> diagnosticsSequence{-1};
    std::atomic<int> hoverSequence{-1};

    client.setDiagnosticsCallback([&](const std::string& callbackUri, std::vector<LspDiagnostic>) {
        if (callbackUri == uri) diagnosticsSequence.store(sequence.fetch_add(1) + 1);
    });
    client.setStateCallback([&](LspServerState state, const std::string&) {
        if (state != LspServerState::Ready) return;
        // This callback runs synchronously inside the Ready publication. Any
        // request issued here is written AFTER every handshake frame, so a
        // buggy "Ready first" order would put the hover request on the wire
        // before the queued didOpen.
        client.requestHover(uri, 0, 4, [&](LspHover) { hoverSequence.store(sequence.fetch_add(1) + 1); });
    });

    std::string error;
    REQUIRE(client.start(MakeMockConfig({"--slow-ms=200"}), &error));
    INFO("start error: " << error << " / status: " << client.statusText());
    // The mock delays the initialize response, so this didOpen is queued while
    // the client is still Starting.
    REQUIRE(client.state() == LspServerState::Starting);
    client.didOpen(uri, "cpp", "int compute;\n", 1);
    REQUIRE(WaitUntil([&]() { return hoverSequence.load() > 0; }, 30000));
    CHECK(diagnosticsSequence.load() > 0);
    CHECK(hoverSequence.load() > 0);
    // The mock answers strictly in wire order: the didOpen diagnostics (flushed
    // before Ready) must precede the hover response requested from the callback.
    CHECK(diagnosticsSequence.load() < hoverSequence.load());
    CHECK(client.state() == LspServerState::Ready);
    client.stop();
    CHECK(client.state() == LspServerState::Stopped);
}
