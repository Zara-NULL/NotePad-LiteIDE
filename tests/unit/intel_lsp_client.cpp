// SPDX-License-Identifier: MIT
// End-to-end LspClient / LspManager verification against the self-contained
// mock LSP server (tests/mock/mock_lsp_server.cpp). Covers the JSON-RPC
// framing, initialize handshake, document sync diagnostics, completion /
// definition / hover / semanticTokens / codeAction decoding, malformed input
// robustness, the 3-crash circuit breaker (RSK-05), stop/cancel process
// cleanup and UTF-16 position translation through LspManager (AC-10/SB-I05).
#include "catch_amalgamated.hpp"

#include <windows.h>
#include <aclapi.h>

#include <atomic>
#include <cstdlib>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include "core/ConfigStore.hpp"
#include "core/PathUtil.hpp"
#include "core/TextCodec.hpp"
#include "core/ThreadPool.hpp"
#include "editor/TextDocument.hpp"
#include "intelligence/DiagnosticBus.hpp"
#include "intelligence/LspClient.hpp"
#include "intelligence/LspManager.hpp"
#include "intelligence/ContextDependencyResolver.hpp"
#include "security/ToolchainTrustPolicy.hpp"

using namespace npide;

namespace {

namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;

fs::path ModuleDirectory() {
    wchar_t buffer[32768] = {};
    const DWORD written = ::GetModuleFileNameW(nullptr, buffer, static_cast<DWORD>(std::size(buffer)));
    if (written == 0 || written >= std::size(buffer)) return fs::current_path();
    return fs::path(std::wstring(buffer, static_cast<std::size_t>(written))).parent_path();
}

fs::path MockServerPath() { return ModuleDirectory() / L"npide_mock_lsp_server.exe"; }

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
        DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION, nullptr, nullptr, acl, nullptr);
    ::LocalFree(acl);
    ::CloseHandle(token);
    return result == ERROR_SUCCESS;
}

bool MockServerAvailable() {    std::error_code error;
    return fs::is_regular_file(MockServerPath(), error) && !error;
}

double ElapsedMs(Clock::time_point start) {
    return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
}

bool WaitUntil(const std::function<bool()>& predicate, int timeoutMs) {
    const auto start = Clock::now();
    while (!predicate()) {
        if (ElapsedMs(start) > static_cast<double>(timeoutMs)) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return true;
}

// One-shot / rearmable event used to bridge worker-thread callbacks back into
// the Catch2 thread without sleeping on a fixed delay.
class EventFlag {
public:
    void set() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            signalled_ = true;
        }
        condition_.notify_all();
    }
    void reset() {
        std::lock_guard<std::mutex> lock(mutex_);
        signalled_ = false;
    }
    bool wait(int timeoutMs) {
        std::unique_lock<std::mutex> lock(mutex_);
        return condition_.wait_for(lock, std::chrono::milliseconds(timeoutMs),
                                   [this]() { return signalled_; });
    }

private:
    std::mutex mutex_;
    std::condition_variable condition_;
    bool signalled_ = false;
};

LspServerConfig MakeConfig(std::vector<std::string> arguments) {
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

std::string UniqueTag(std::string_view name) {
    return std::string(name) + "_" + std::to_string(::GetCurrentProcessId());
}

fs::path PidFilePath(std::string_view tag) {
    return fs::current_path() / (UniqueTag(tag) + ".pid");
}

DWORD ReadPidFile(const fs::path& path) {
    std::ifstream stream(path);
    std::string text;
    if (!(stream >> text)) return 0;
    try {
        return static_cast<DWORD>(std::stoul(text));
    } catch (...) {
        return 0;
    }
}

bool WaitProcessExit(DWORD processId, int timeoutMs) {
    if (processId == 0) return false;
    HANDLE process = ::OpenProcess(SYNCHRONIZE, FALSE, processId);
    if (process == nullptr) return true;  // already gone
    const DWORD result = ::WaitForSingleObject(process, static_cast<DWORD>(timeoutMs));
    ::CloseHandle(process);
    return result == WAIT_OBJECT_0;
}

bool WaitReady(LspClient& client, int timeoutMs) {
    return WaitUntil([&client]() { return client.ready(); }, timeoutMs);
}

bool WaitCrashedOrCircuit(LspClient& client, int timeoutMs) {
    return WaitUntil(
        [&client]() {
            const LspServerState state = client.state();
            return state == LspServerState::Failed || state == LspServerState::CircuitOpen;
        },
        timeoutMs);
}

std::string SampleUri() { return "file:///D:/npide_lsp_test/sample.cpp"; }

}  // namespace

TEST_CASE("mock LSP server binary is available", "[intel][lsp][mock]") {
    if (!MockServerAvailable()) {
        SKIP("npide_mock_lsp_server.exe not built next to the test binary");
    }
    CHECK(fs::is_regular_file(MockServerPath()));
}

TEST_CASE("LspClient initialize handshake reaches Ready", "[intel][lsp][mock]") {
    if (!MockServerAvailable()) SKIP("npide_mock_lsp_server.exe not built");
    ThreadPool pool(2, "lsp-test");
    LspClient client(pool);
    std::string error;
    REQUIRE(client.start(MakeConfig({}), &error));
    INFO("start error: " << error << " / status: " << client.statusText());
    REQUIRE(WaitReady(client, 15000));
    CHECK(client.state() == LspServerState::Ready);
    CHECK(client.ready());
    CHECK_FALSE(client.circuitOpen());
    CHECK(client.crashCount() == 0);
    CHECK(client.statusText().find("就绪") != std::string::npos);
    client.stop();
    CHECK(client.state() == LspServerState::Stopped);
}

TEST_CASE("LspClient receives didOpen/didChange diagnostics", "[intel][lsp][mock]") {
    if (!MockServerAvailable()) SKIP("npide_mock_lsp_server.exe not built");
    ThreadPool pool(2, "lsp-test");
    LspClient client(pool);

    std::mutex mutex;
    std::string lastUri;
    std::vector<LspDiagnostic> lastDiagnostics;
    EventFlag diagnosticsEvent;
    client.setDiagnosticsCallback([&](const std::string& uri, std::vector<LspDiagnostic> diagnostics) {
       	std::lock_guard<std::mutex> lock(mutex);
        lastUri = uri;
        lastDiagnostics = std::move(diagnostics);
        diagnosticsEvent.set();
    });

    std::string error;
    REQUIRE(client.start(MakeConfig({}), &error));
    REQUIRE(WaitReady(client, 15000));

    const std::string uri = SampleUri();
    client.didOpen(uri, "cpp", "int compute;\nint value = 1;\n", 1);
    REQUIRE(diagnosticsEvent.wait(20000));
    {
        std::lock_guard<std::mutex> lock(mutex);
        CHECK(lastUri == uri);
        REQUIRE(lastDiagnostics.size() == 2);
        CHECK(lastDiagnostics[0].severity == 1);
        CHECK(lastDiagnostics[0].message == "missing ';'");
        CHECK(lastDiagnostics[0].source == "mock-lsp");
        CHECK(lastDiagnostics[0].code == "mock-1001");
        CHECK(lastDiagnostics[0].range.start.line == 0);
        CHECK(lastDiagnostics[0].range.start.character == 0);
        CHECK(lastDiagnostics[0].range.end.character == 3);
        CHECK(lastDiagnostics[1].severity == 2);
        CHECK(lastDiagnostics[1].message == "unused variable");
    }

    diagnosticsEvent.reset();
    client.didChange(uri, "int compute = 1;\nint value = 2;\n", 2);
    REQUIRE(diagnosticsEvent.wait(20000));
    {
        std::lock_guard<std::mutex> lock(mutex);
        REQUIRE_FALSE(lastDiagnostics.empty());
        CHECK(lastDiagnostics[0].message == "after change");
    }
    client.didClose(uri);
    client.stop();
}

TEST_CASE("LspClient decodes completion/definition/hover/semanticTokens/codeAction",
          "[intel][lsp][mock]") {
    if (!MockServerAvailable()) SKIP("npide_mock_lsp_server.exe not built");
    ThreadPool pool(2, "lsp-test");
    LspClient client(pool);
    std::string error;
    REQUIRE(client.start(MakeConfig({}), &error));
    REQUIRE(WaitReady(client, 15000));
    const std::string uri = SampleUri();
    const std::string documentText = "int compute(int value) {\n    return value;\n}\n";
    client.didOpen(uri, "cpp", documentText, 1);

    // ---- completion (array result + kind mapping) --------------------------
    {
        EventFlag done;
        std::vector<LspCompletionEntry> entries;
        client.requestCompletion(uri, 0, 7, [&](std::vector<LspCompletionEntry> result) {
            entries = std::move(result);
            done.set();
        });
        REQUIRE(done.wait(20000));
        REQUIRE(entries.size() == 3);
        CHECK(entries[0].label == "compute");
        CHECK(entries[0].kind == "function");
        CHECK(entries[0].insertText == "compute");
        CHECK(entries[1].label == "compute_pos");
        CHECK(entries[1].detail == "pos=0:7");
        CHECK(entries[1].kind == "variable");
    }

    // ---- definition ---------------------------------------------------------
    {
        EventFlag done;
        std::vector<LspLocation> locations;
        client.requestDefinition(uri, 1, 11, [&](std::vector<LspLocation> result) {
            locations = std::move(result);
            done.set();
        });
        REQUIRE(done.wait(20000));
        REQUIRE(locations.size() == 1);
        CHECK(locations[0].uri == uri);
        CHECK(locations[0].range.start.line == 3);
        CHECK(locations[0].range.start.character == 4);
    }

    // ---- hover ---------------------------------------------------------------
    {
        EventFlag done;
        LspHover hover;
        client.requestHover(uri, 0, 4, [&](LspHover result) {
            hover = std::move(result);
            done.set();
        });
        REQUIRE(done.wait(20000));
        CHECK(hover.valid);
        CHECK(hover.markdown.find("compute") != std::string::npos);
    }

    // ---- semanticTokens/full (legend decode) ---------------------------------
    {
        EventFlag done;
        std::vector<LspSemanticToken> tokens;
        client.requestSemanticTokens(uri, [&](std::vector<LspSemanticToken> result) {
            tokens = std::move(result);
            done.set();
        });
        REQUIRE(done.wait(20000));
        REQUIRE(tokens.size() == 2);
        CHECK(tokens[0].line == 0);
        CHECK(tokens[0].startChar == 0);
        CHECK(tokens[0].length == 3);
        CHECK(tokens[0].tokenType == "function");
        CHECK(tokens[1].line == 1);
        CHECK(tokens[1].startChar == 4);
        CHECK(tokens[1].length == 5);
        CHECK(tokens[1].tokenType == "variable");
    }

    // ---- codeAction (LSP range -> UTF-8 byte offsets) ------------------------
    {
        EventFlag done;
        std::vector<LspCodeAction> actions;
        LspRange range;
        range.start.line = 0;
        range.start.character = 0;
        range.end.line = 0;
        range.end.character = 3;
        client.requestCodeActions(uri, range, {}, [&](std::vector<LspCodeAction> result) {
            actions = std::move(result);
            done.set();
        });
        REQUIRE(done.wait(20000));
        REQUIRE(actions.size() == 1);
        CHECK(actions[0].title == "Fix it");
        CHECK(actions[0].kind == "quickfix");
        CHECK(actions[0].isPreferred);
        REQUIRE(actions[0].edits.size() == 1);
        CHECK(actions[0].edits[0].first == uri);
        REQUIRE(actions[0].edits[0].second.size() == 1);
        const TextEdit& edit = actions[0].edits[0].second[0];
        CHECK(edit.offset == 0);
        CHECK(edit.length == 3);
        CHECK(edit.text == "fixed");
    }

    client.stop();
}

TEST_CASE("LspClient stays alive after malformed / oversized frames", "[intel][lsp][mock]") {
    if (!MockServerAvailable()) SKIP("npide_mock_lsp_server.exe not built");
    ThreadPool pool(2, "lsp-test");
    LspClient client(pool);
    std::string error;
    REQUIRE(client.start(MakeConfig({"--inject-bad-frame"}), &error));
    REQUIRE(WaitReady(client, 15000));

    EventFlag diagnosticsEvent;
    client.setDiagnosticsCallback(
        [&](const std::string&, std::vector<LspDiagnostic>) { diagnosticsEvent.set(); });
    client.didOpen(SampleUri(), "cpp", "int compute;\n", 1);
    REQUIRE(diagnosticsEvent.wait(20000));
    CHECK(client.state() == LspServerState::Ready);

    // The oversized Content-Length header must have been discarded; the client
    // stays responsive for the next well-formed request.
    EventFlag done;
    LspHover hover;
    client.requestHover(SampleUri(), 0, 4, [&](LspHover result) {
        hover = std::move(result);
        done.set();
    });
    REQUIRE(done.wait(20000));
    CHECK(hover.valid);
    CHECK(client.state() == LspServerState::Ready);
    CHECK(client.crashCount() == 0);
    client.stop();
}

TEST_CASE("LspClient opens the circuit after three crashes in the window",
          "[intel][lsp][mock][circuit]") {
    if (!MockServerAvailable()) SKIP("npide_mock_lsp_server.exe not built");
    ThreadPool pool(2, "lsp-test");
    LspClient client(pool);
    for (int attempt = 1; attempt <= 3; ++attempt) {
        std::string error;
        const bool started = client.start(MakeConfig({"--crash-after=1"}), &error);
        INFO("attempt " << attempt << " started=" << started << " error=" << error);
        REQUIRE(started);
        REQUIRE(WaitCrashedOrCircuit(client, 15000));
        if (attempt < 3) {
            client.stop();
            CHECK_FALSE(client.circuitOpen());
        }
    }
    CHECK(client.crashCount() >= 3);
    CHECK(client.circuitOpen());
    CHECK(client.state() == LspServerState::CircuitOpen);
    CHECK(client.statusText().find("熔断") != std::string::npos);

    // Further starts are refused without creating a new process.
    std::string error;
    CHECK_FALSE(client.start(MakeConfig({}), &error));
    CHECK_FALSE(error.empty());
    CHECK(client.state() == LspServerState::CircuitOpen);
    client.stop();
}

TEST_CASE("LspClient stop kills the server process and cancels pending requests",
          "[intel][lsp][mock][cleanup]") {
    if (!MockServerAvailable()) SKIP("npide_mock_lsp_server.exe not built");
    ThreadPool pool(2, "lsp-test");
    LspClient client(pool);
    const fs::path pidFile = PidFilePath("npide_lsp_stop");
    std::error_code errorCode;
    fs::remove(pidFile, errorCode);

    std::string error;
    REQUIRE(client.start(MakeConfig({"--slow-ms=1500", "--pid-file=" + path::PathToUtf8(pidFile)}), &error));
    REQUIRE(WaitReady(client, 15000));
    REQUIRE(WaitUntil([&pidFile]() { return fs::is_regular_file(pidFile); }, 5000));
    const DWORD serverPid = ReadPidFile(pidFile);
    REQUIRE(serverPid != 0);

    EventFlag callbackEvent;
    std::atomic<bool> callbackOk{true};
    client.requestCompletion(SampleUri(), 0, 0, [&](std::vector<LspCompletionEntry>) {
        callbackOk.store(false);
        callbackEvent.set();
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(100));

    const auto stopStart = Clock::now();
    client.stop();
    const double stopMs = ElapsedMs(stopStart);
    INFO("stop took " << stopMs << " ms");
    CHECK(stopMs < 500.0);
    CHECK(callbackEvent.wait(2000));
    CHECK_FALSE(callbackOk.load());
    CHECK(client.state() == LspServerState::Stopped);
    CHECK(WaitProcessExit(serverPid, 5000));
    fs::remove(pidFile, errorCode);
}

TEST_CASE("LspClient can cancel a stuck initialize handshake", "[intel][lsp][mock][cleanup]") {
    if (!MockServerAvailable()) SKIP("npide_mock_lsp_server.exe not built");
    ThreadPool pool(2, "lsp-test");
    LspClient client(pool);
    const fs::path pidFile = PidFilePath("npide_lsp_stuck");
    std::error_code errorCode;
    fs::remove(pidFile, errorCode);

    std::string error;
    REQUIRE(client.start(MakeConfig({"--slow-ms=3000", "--pid-file=" + path::PathToUtf8(pidFile)}), &error));
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    CHECK(client.state() == LspServerState::Starting);
    CHECK_FALSE(client.ready());
    REQUIRE(WaitUntil([&pidFile]() { return fs::is_regular_file(pidFile); }, 5000));
    const DWORD serverPid = ReadPidFile(pidFile);
    REQUIRE(serverPid != 0);

    const auto stopStart = Clock::now();
    client.stop();
    CHECK(ElapsedMs(stopStart) < 500.0);
    CHECK(client.state() == LspServerState::Stopped);
    CHECK(WaitProcessExit(serverPid, 5000));
    fs::remove(pidFile, errorCode);
}

TEST_CASE("LspManager bridges diagnostics and UTF-16 positions to a mock server",
          "[intel][lsp][mock][manager]") {
    if (!MockServerAvailable()) SKIP("npide_mock_lsp_server.exe not built");
    ThreadPool pool(2, "lsp-manager-test");
    auto diagnosticsBus = std::make_shared<DiagnosticBus>();
    AppPaths paths = AppPaths::resolve(fs::current_path());
    LspManager manager(pool, paths, diagnosticsBus);
    manager.addManualServer(LanguageId::Cpp, MockServerPath());

    const fs::path file = fs::current_path() / "npide_lsp_manager_sample.cpp";
    const std::string text = "// 中文注释\n中文变量名 compute\n";
    std::string error;
    auto document = TextDocument::fromText(file, text, TextMetadata{}, &error);
    REQUIRE(document != nullptr);

    DependencyContext context;
    context.projectRoot = fs::current_path();
    manager.openDocument(document, LanguageId::Cpp, context, true);

    REQUIRE(WaitUntil([&manager]() { return manager.state(LanguageId::Cpp) == LspServerState::Ready; },
                      15000));
    const std::string displayFile = document->displayPath();
    REQUIRE(WaitUntil([&diagnosticsBus, &displayFile]() {
        return !diagnosticsBus->forFile(displayFile).empty();
    }, 5000));
    const std::vector<Diagnostic> bridged = diagnosticsBus->forFile(displayFile);
    REQUIRE_FALSE(bridged.empty());
    CHECK(bridged.front().source == "clangd");
    CHECK(bridged.front().severity == Severity::Error);
    CHECK(bridged.front().message == "missing ';'");
    // UTF-16 conversion: mock diagnostics are ASCII, so the exact UTF-8 column
    // is identical here; the completion detail below checks the byte->UTF-16
    // translation of a line containing Chinese characters.
    CHECK(bridged.front().range.start.line == 0);
    CHECK(bridged.front().range.start.column == 0);

    EventFlag completionEvent;
    std::vector<CompletionItem> completions;
    const std::size_t caret = text.find("compute") + std::string_view("compute").size();
    REQUIRE(caret != std::string::npos);
    manager.requestCompletion(file, caret, [&](std::vector<CompletionItem> items) {
        completions = std::move(items);
        completionEvent.set();
    });
    REQUIRE(completionEvent.wait(20000));
    REQUIRE_FALSE(completions.empty());
    bool sawPosition = false;
    for (const CompletionItem& item : completions) {
        // Line 1 is "中文变量名 compute": 5 CJK + 1 space + 7 ASCII = 13 UTF-16
        // code units, while the caret byte offset is 23. Only a correct
        // UTF-8->UTF-16 translation yields "pos=1:13" from the mock server.
        if (item.detail.find("pos=1:13") != std::string::npos) sawPosition = true;
    }
    CHECK(sawPosition);

    EventFlag tokenEvent;
    std::vector<LspSemanticToken> tokens;
    manager.requestSemanticTokens(file, [&](std::vector<LspSemanticToken> result) {
        tokens = std::move(result);
        tokenEvent.set();
    });
    REQUIRE(tokenEvent.wait(20000));
    REQUIRE(tokens.size() == 2);
    CHECK(tokens[0].tokenType == "function");
    manager.closeDocument(file);
    manager.shutdown();
    manager.shutdown();  // idempotent shutdown
    std::error_code removeError;
    fs::remove(file, removeError);
}

TEST_CASE("discoverAsync finds an ACL-safe L2 lua-language-server and tags it [L2]",
          "[intel][lsp][mock][l2][security]") {
    if (!MockServerAvailable()) SKIP("npide_mock_lsp_server.exe not built");
    // The test sandbox denies writes outside the workspace; use a user-owned
    // directory under the build tree (safe ACL: no Everyone/Users write) as the
    // simulated Scoop/PATH L2 install location.
    const fs::path l2Directory = fs::current_path() /
                                 (L"npide_l2_lsp_" + std::to_wstring(::GetCurrentProcessId()));
    std::error_code directoryError;
    fs::remove_all(l2Directory, directoryError);
    fs::create_directories(l2Directory, directoryError);
    REQUIRE_FALSE(directoryError);
    // Simulate a curated Scoop/Cargo L2 install: owner-only protected DACL.
    REQUIRE(MakeDirectoryAclSafe(l2Directory));
    const fs::path fakeServer = l2Directory / L"lua-language-server.exe";
    fs::copy_file(MockServerPath(), fakeServer, fs::copy_options::overwrite_existing, directoryError);
    REQUIRE_FALSE(directoryError);

    wchar_t* oldPath = nullptr;
    std::size_t oldPathLength = 0;
    REQUIRE(_wdupenv_s(&oldPath, &oldPathLength, L"PATH") == 0);
    const std::wstring oldPathValue = oldPath != nullptr ? std::wstring(oldPath) : std::wstring();
    std::wstring combined = l2Directory.native();
    if (!oldPathValue.empty()) {
        combined.push_back(L';');
        combined.append(oldPathValue);
    }
    std::free(oldPath);
    REQUIRE(_wputenv_s(L"PATH", combined.c_str()) == 0);

    ThreadPool pool(2, "lsp-l2-discovery-test");
    auto diagnosticsBus = std::make_shared<DiagnosticBus>();
    AppPaths paths = AppPaths::resolve(fs::current_path());
    LspManager manager(pool, paths, diagnosticsBus);
    std::string verdictLog = "unavailable";
    {
        ToolchainTrustPolicy policy(ToolchainTrustPolicy::buildContext(paths, {}));
        const TrustVerdict verdict = policy.classify(fakeServer);
        verdictLog = std::string("level=") + ToString(verdict.level) +
                     " autoProbe=" + (verdict.autoProbeAllowed ? "true" : "false") +
                     " reason=" + verdict.reason;
    }
    INFO("L2 verdict " << verdictLog);
    EventFlag discoveryDone;
    std::vector<DiscoveredLspServer> discovered;
    manager.discoverAsync([&](std::vector<DiscoveredLspServer> servers) {
        discovered = std::move(servers);
        discoveryDone.set();
    });
    REQUIRE(discoveryDone.wait(30000));
    CHECK(_wputenv_s(L"PATH", oldPathValue.c_str()) == 0);

    INFO("discovered servers=" << discovered.size());
    for (const DiscoveredLspServer& server : discovered) {
        INFO("server lang=" << static_cast<int>(server.language) << " source=" << server.source
                            << " exe=" << path::PathToUtf8(server.executable) << " available=" << server.available);
    }
    INFO("discovered servers=" << discovered.size() << ", searched=" << path::PathToUtf8(l2Directory)); 
    for (const DiscoveredLspServer& server : discovered) {
        INFO("server lang=" << static_cast<int>(server.language) << " source=" << server.source
                            << " exe=" << path::PathToUtf8(server.executable) << " available=" << server.available);
    }
    bool found = false;
    for (const DiscoveredLspServer& server : discovered) {
        if (server.language != LanguageId::Lua) continue;
        if (!path::EqualI(path::PathToUtf8(server.executable), path::PathToUtf8(fakeServer))) continue;
        found = true;
        CHECK(server.available);
        CHECK(server.source.find("[L2]") != std::string::npos);
        CHECK(server.source.find("PATH") != std::string::npos);
    }
    CHECK(found);

    manager.shutdown();
    std::error_code removeError;
    fs::remove(fakeServer, removeError);
    fs::remove_all(l2Directory, removeError);
}
