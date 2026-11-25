// SPDX-License-Identifier: MIT
// T2.6 follow-up / RAC-58: npm .cmd/.bat shim -> direct node.exe launch.
//
// RED-05 forbids cmd.exe / ShellExecute and CreateProcessW cannot execute a
// batch file, but npm installs every Node-based LSP server on Windows as a
// `.cmd` shim. LspManager::ResolveBatchShim() statically parses the generated
// shim text and launches `node.exe <entry.js>` directly, so the LSP still starts
// without re-introducing a command interpreter. These tests cover the parser,
// the fail-closed paths, the "never launch a batch program" invariant and (when
// node is installed on the host) one real end-to-end launch through node.
#include "catch_amalgamated.hpp"

#include <windows.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include "core/ConfigStore.hpp"
#include "core/Encoding.hpp"
#include "core/PathUtil.hpp"
#include "core/ThreadPool.hpp"
#include "editor/TextDocument.hpp"
#include "intelligence/ContextDependencyResolver.hpp"
#include "intelligence/DiagnosticBus.hpp"
#include "intelligence/LspManager.hpp"
#include "intel_test_util.hpp"

using namespace npide;

namespace {

namespace fs = std::filesystem;

// Same harness-friendly scratch directory as the other intel tests: the test
// host may export TMP=/tmp (a POSIX path), so scratch dirs live in the build
// tree next to the test binary.
class ScopedDir {
public:
    explicit ScopedDir(std::string_view tag) {
        static std::uint64_t counter = 0;
        std::error_code error;
        const fs::path candidate = fs::current_path() /
                                   (std::string(tag) + "_" + std::to_string(::GetCurrentProcessId()) + "_" +
                                    std::to_string(counter++));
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

bool WriteFile(const fs::path& file, std::string_view content) {
    std::error_code error;
    if (!file.parent_path().empty()) fs::create_directories(file.parent_path(), error);
    std::ofstream stream(file, std::ios::binary | std::ios::trunc);
    if (!stream) return false;
    stream.write(content.data(), static_cast<std::streamsize>(content.size()));
    return stream.good();
}

std::string GbkEncode(std::wstring_view wide) {
    if (wide.empty()) return {};
    const int length = ::WideCharToMultiByte(936, 0, wide.data(), static_cast<int>(wide.size()), nullptr, 0,
                                             nullptr, nullptr);
    if (length <= 0) return {};
    std::string narrow(static_cast<std::size_t>(length), '\0');
    ::WideCharToMultiByte(936, 0, wide.data(), static_cast<int>(wide.size()), narrow.data(), length, nullptr,
                          nullptr);
    return narrow;
}

// The exact shape npm generates on Windows (`npm bin` / `node_modules\.bin`).
std::string NpmShim(std::string_view entryExpression) {
    std::string shim =
        "@ECHO off\r\n"
        "SETLOCAL\r\n"
        "CALL :find_dp0\r\n"
        "IF EXIST \"%dp0%\\node.exe\" (\r\n"
        "  SET \"_prog=%dp0%\\node.exe\"\r\n"
        ") ELSE (\r\n"
        "  SET \"_prog=node\"\r\n"
        "  SET PATHEXT=%PATHEXT:;.JS;=;%\r\n"
        ")\r\n"
        "endLocal & goto #_undefined_# 2>NUL || title %COMSPEC% & \"%_prog%\"  \"";
    shim += std::string(entryExpression);
    shim += "\" %*\r\n"
            ":find_dp0\r\n"
            "SET dp0=%~dp0\r\n"
            "EXIT /b\r\n";
    return shim;
}

fs::path FindNodeExecutable() {
    const std::string pathValue = npide::test::environmentValue("PATH");
    std::string_view value(pathValue);
    while (!value.empty()) {
        const std::size_t separator = value.find(';');
        const std::string_view entry = separator == std::string_view::npos ? value : value.substr(0, separator);
        if (!entry.empty()) {
            const fs::path candidate = LspManager::probeExecutableIn(path::PathFromUtf8(entry), "node");
            if (!candidate.empty()) {
                const std::string extension = path::ExtensionLower(path::PathToUtf8(candidate));
                if (extension != ".cmd" && extension != ".bat") return candidate;
            }
        }
        if (separator == std::string_view::npos) break;
        value.remove_prefix(separator + 1);
    }
    return {};
}

bool WaitUntil(const std::function<bool()>& predicate, int timeoutMs) {
    const auto start = std::chrono::steady_clock::now();
    while (!predicate()) {
        const double elapsed =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
        if (elapsed > static_cast<double>(timeoutMs)) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return true;
}

bool IsBatchPath(const fs::path& value) {
    const std::string extension = path::ExtensionLower(path::PathToUtf8(value));
    return extension == ".cmd" || extension == ".bat";
}

// Minimal Node LSP server: answers initialize/hover over Content-Length frames.
constexpr std::string_view kNodeMockLsp = R"JS(
'use strict';
let buffer = Buffer.alloc(0);
const send = (obj) => {
  const body = Buffer.from(JSON.stringify(obj), 'utf8');
  process.stdout.write('Content-Length: ' + body.length + '\r\n\r\n');
  process.stdout.write(body);
};
const handle = (body) => {
  let msg;
  try { msg = JSON.parse(body); } catch (e) { return; }
  if (!msg || typeof msg !== 'object' || typeof msg.method !== 'string') return;
  if (msg.method === 'initialize') {
    send({ jsonrpc: '2.0', id: msg.id, result: {
      capabilities: {
        textDocumentSync: 1,
        hoverProvider: true,
        semanticTokensProvider: {
          legend: { tokenTypes: ['function', 'variable'], tokenModifiers: ['declaration'] },
          full: true
        }
      },
      serverInfo: { name: 'npide-node-mock', version: '1.0.0' }
    }});
    return;
  }
  if (msg.method === 'textDocument/hover') {
    send({ jsonrpc: '2.0', id: msg.id, result: {
      contents: { kind: 'markdown', value: '**node js mock hover**' }
    }});
    return;
  }
  if (msg.method === 'shutdown') { send({ jsonrpc: '2.0', id: msg.id, result: null }); return; }
  if (msg.id !== undefined && msg.id !== null) {
    send({ jsonrpc: '2.0', id: msg.id, error: { code: -32601, message: 'not supported' } });
  }
};
process.stdin.on('data', (chunk) => {
  buffer = Buffer.concat([buffer, chunk]);
  for (;;) {
    const headerEnd = buffer.indexOf('\r\n\r\n');
    if (headerEnd < 0) return;
    const header = buffer.slice(0, headerEnd).toString('ascii');
    const match = /content-length:\s*(\d+)/i.exec(header);
    if (!match) { buffer = buffer.slice(headerEnd + 4); continue; }
    const length = parseInt(match[1], 10);
    const bodyStart = headerEnd + 4;
    if (buffer.length < bodyStart + length) return;
    const body = buffer.slice(bodyStart, bodyStart + length).toString('utf8');
    buffer = buffer.slice(bodyStart + length);
    handle(body);
  }
});
process.stdin.on('end', () => process.exit(0));
)JS";

}  // namespace

TEST_CASE("npm .cmd shim resolves to node.exe + entry script + original args",
          "[intel][lsp][shim]") {
    ScopedDir directory("npide_lsp_shim_basic");
    REQUIRE_FALSE(directory.path().empty());
    const fs::path shimDirectory = directory.join("shim");
    REQUIRE(WriteFile(shimDirectory / "node.exe", "MZ fake node for resolution"));
    REQUIRE(WriteFile(directory.join("pyright").append("index.js"), "console.log('langserver');\n"));
    const fs::path shimPath = shimDirectory / "pyright-langserver.cmd";
    REQUIRE(WriteFile(shimPath, NpmShim("%dp0%\\..\\pyright\\index.js")));

    const auto spec = LspManager::ResolveBatchShim(shimPath, {"--stdio"});
    REQUIRE(spec.has_value());
    REQUIRE_FALSE(IsBatchPath(spec->program));
    CHECK(path::EqualI(path::PathToUtf8(spec->program), path::PathToUtf8(shimDirectory / "node.exe")));
    // Entry script first, then the original server arguments untouched.
    REQUIRE(spec->arguments.size() == 2);
    CHECK(path::EqualI(spec->arguments[0],
                       path::PathToUtf8(path::AbsolutePath(directory.join("pyright").append("index.js")))));
    CHECK(spec->arguments[1] == "--stdio");
    CHECK(path::EqualI(path::PathToUtf8(spec->workingDirectory), path::PathToUtf8(shimDirectory)));

    // An explicit empty argument list stays empty (no `-lsp`/`--stdio` default).
    const auto bare = LspManager::ResolveBatchShim(shimPath, {});
    REQUIRE(bare.has_value());
    CHECK(bare->arguments.size() == 1);
}

TEST_CASE("shim parser supports %~dp0, absolute entries and .mjs/.cjs scripts",
          "[intel][lsp][shim]") {
    ScopedDir directory("npide_lsp_shim_variants");
    REQUIRE_FALSE(directory.path().empty());
    const fs::path shimDirectory = directory.join("bin");
    REQUIRE(WriteFile(shimDirectory / "node.exe", "MZ fake node"));
    REQUIRE(WriteFile(directory.join("typescript-language-server").append("lib").append("cli.mjs"),
                      "export {};\n"));
    const fs::path mjsShim = shimDirectory / "typescript-language-server.cmd";
    REQUIRE(WriteFile(mjsShim, NpmShim("%~dp0\\..\\typescript-language-server\\lib\\cli.mjs")));
    const auto mjs = LspManager::ResolveBatchShim(mjsShim);
    REQUIRE(mjs.has_value());
    CHECK(path::ExtensionLower(mjs->arguments.front()) == ".mjs");

    // Absolute entry path written without a %dp0% prefix.
    REQUIRE(WriteFile(directory.join("abs").append("index.cjs"), "module.exports = {};\n"));
    const fs::path absEntry = path::AbsolutePath(directory.join("abs").append("index.cjs"));
    const fs::path absShim = shimDirectory / "absolute-entry.cmd";
    REQUIRE(WriteFile(absShim, NpmShim(path::PathToUtf8(absEntry))));
    const auto absolute = LspManager::ResolveBatchShim(absShim);
    REQUIRE(absolute.has_value());
    CHECK(path::EqualI(path::PathToUtf8(absolute->arguments.front()), path::PathToUtf8(absEntry)));

    // `.bat` shims use the same parser; `.CMD` extension is case-insensitive.
    const fs::path batShim = shimDirectory / "Tsserver.BAT";
    REQUIRE(WriteFile(batShim, NpmShim("%dp0%\\..\\typescript-language-server\\lib\\cli.mjs")));
    CHECK(LspManager::ResolveBatchShim(batShim).has_value());
}

TEST_CASE("shim parser fails closed on malformed, ambiguous or unsafe shims",
          "[intel][lsp][shim][security]") {
    ScopedDir directory("npide_lsp_shim_negative");
    REQUIRE_FALSE(directory.path().empty());
    REQUIRE(WriteFile(directory.join("shim").append("node.exe"), "MZ fake node"));
    REQUIRE(WriteFile(directory.join("real").append("index.js"), "console.log(1);\n"));
    const fs::path shimDirectory = directory.join("shim");

    // Not a batch file at all.
    CHECK_FALSE(LspManager::ResolveBatchShim(directory.join("real").append("index.js")).has_value());
    // Native executables pass through PlanLaunch unchanged (no shim parsing).
    const auto nativePlan = LspManager::PlanLaunch(directory.join("real").append("index.js"), {"--stdio"});
    REQUIRE(nativePlan.has_value());
    CHECK_FALSE(IsBatchPath(nativePlan->program));
    CHECK(nativePlan->arguments.size() == 1);
    // Missing shim file.
    CHECK_FALSE(LspManager::ResolveBatchShim(directory.join("missing.cmd")).has_value());
    // Empty shim.
    const fs::path emptyShim = shimDirectory / "empty.cmd";
    REQUIRE(WriteFile(emptyShim, ""));
    CHECK_FALSE(LspManager::ResolveBatchShim(emptyShim).has_value());
    // No JS entry at all.
    const fs::path noEntry = shimDirectory / "no-entry.cmd";
    REQUIRE(WriteFile(noEntry, "@ECHO off\r\n\"%_prog%\" %*\r\n"));
    CHECK_FALSE(LspManager::ResolveBatchShim(noEntry).has_value());
    // Entry script referenced but absent on disk.
    const fs::path missingEntry = shimDirectory / "missing-entry.cmd";
    REQUIRE(WriteFile(missingEntry, NpmShim("%dp0%\\..\\nope\\index.js")));
    CHECK_FALSE(LspManager::ResolveBatchShim(missingEntry).has_value());
    // Ambiguous: two distinct existing entry scripts are never guessed at.
    REQUIRE(WriteFile(directory.join("other").append("second.js"), "console.log(2);\n"));
    const fs::path ambiguous = shimDirectory / "ambiguous.cmd";
    REQUIRE(WriteFile(ambiguous, NpmShim("%dp0%\\..\\real\\index.js") +
                                     "REM second candidate\r\n\"" +
                                     path::PathToUtf8(directory.join("other").append("second.js")) + "\" %*\r\n"));
    CHECK_FALSE(LspManager::ResolveBatchShim(ambiguous).has_value());
    // A REM-commented example path must not count as a candidate.
    REQUIRE(WriteFile(directory.join("other").append("commented.js"), "console.log(3);\n"));
    const fs::path commented = shimDirectory / "commented.cmd";
    REQUIRE(WriteFile(commented, "REM \"" + path::PathToUtf8(directory.join("other").append("commented.js")) +
                                     "\"\r\n" + NpmShim("%dp0%\\..\\real\\index.js")));
    const auto commentedSpec = LspManager::ResolveBatchShim(commented);
    REQUIRE(commentedSpec.has_value());
    CHECK(path::EqualI(path::PathToUtf8(commentedSpec->arguments.front()),
                       path::PathToUtf8(path::AbsolutePath(directory.join("real").append("index.js")))));
    // Oversized shim (> 64 KB) is rejected before parsing.
    std::string oversized = "REM ";
    oversized.append(70 * 1024, 'x');
    oversized += "\r\n";
    oversized += NpmShim("%dp0%\\..\\real\\index.js");
    const fs::path oversizedShim = shimDirectory / "oversized.cmd";
    REQUIRE(WriteFile(oversizedShim, oversized));
    CHECK_FALSE(LspManager::ResolveBatchShim(oversizedShim).has_value());
}

TEST_CASE("a node.cmd shim is rejected: no cmd.exe fallback is ever allowed",
          "[intel][lsp][shim][security]") {
    ScopedDir directory("npide_lsp_shim_nodecmd");
    REQUIRE_FALSE(directory.path().empty());
    REQUIRE(WriteFile(directory.join("real").append("index.js"), "console.log(1);\n"));
    // Only a batch node shim exists next to the LSP shim: resolving it would put
    // us back on the cmd.exe path, so it must fail closed even though PATH may
    // contain a real node.exe.
    REQUIRE(WriteFile(directory.join("node.cmd"), "@echo off\r\n"));
    const fs::path lspShim = directory.path() / "pyright-langserver.cmd";
    REQUIRE(WriteFile(lspShim, NpmShim("%dp0%\\..\\real\\index.js")));

    wchar_t* oldPath = nullptr;
    std::size_t oldPathLength = 0;
    REQUIRE(_wdupenv_s(&oldPath, &oldPathLength, L"PATH") == 0);
    const std::wstring oldPathValue = oldPath != nullptr ? std::wstring(oldPath) : std::wstring();
    std::free(oldPath);
    // A PATH with no node.exe at all: the only "node" is the batch shim.
    const fs::path emptyDirectory = directory.join("empty-path");
    REQUIRE(fs::create_directories(emptyDirectory));
    REQUIRE(_wputenv_s(L"PATH", emptyDirectory.wstring().c_str()) == 0);
    const auto rejected = LspManager::ResolveBatchShim(lspShim);
    const auto rejectedPlan = LspManager::PlanLaunch(lspShim);
    CHECK(_wputenv_s(L"PATH", oldPathValue.c_str()) == 0);

    CHECK_FALSE(rejected.has_value());
    CHECK_FALSE(rejectedPlan.has_value());
}

TEST_CASE("no launch plan ever targets a batch file", "[intel][lsp][shim][security]") {
    ScopedDir directory("npide_lsp_shim_invariant");
    REQUIRE_FALSE(directory.path().empty());
    REQUIRE(WriteFile(directory.join("shim").append("node.exe"), "MZ fake node"));
    REQUIRE(WriteFile(directory.join("real").append("index.js"), "console.log(1);\n"));
    REQUIRE(WriteFile(directory.join("native").append("clangd.exe"), "MZ fake clangd"));

    const fs::path shimDirectory = directory.join("shim");
    const fs::path validShim = shimDirectory / "pyright-langserver.cmd";
    REQUIRE(WriteFile(validShim, NpmShim("%dp0%\\..\\real\\index.js")));
    const fs::path batShim = shimDirectory / "bash-language-server.BAT";
    REQUIRE(WriteFile(batShim, NpmShim("%dp0%\\..\\real\\index.js")));
    const fs::path brokenShim = shimDirectory / "broken.cmd";
    REQUIRE(WriteFile(brokenShim, "@ECHO off\r\n"));

    const std::vector<fs::path> executables = {
        directory.join("native").append("clangd.exe"), shimDirectory / "node.exe", validShim, batShim,
        brokenShim};
    std::size_t planned = 0;
    for (const fs::path& executable : executables) {
        const auto plan = LspManager::PlanLaunch(executable, {"--stdio"});
        if (!plan.has_value()) {
            // A broken shim fails closed instead of launching cmd.exe.
            CHECK(IsBatchPath(executable));
            continue;
        }
        ++planned;
        INFO("planned program: " << path::PathToUtf8(plan->program));
        CHECK_FALSE(IsBatchPath(plan->program));
        // For a shim the entry script is prepended; for a native exe the args
        // are passed through untouched.
        if (IsBatchPath(executable)) {
            CHECK(plan->arguments.front() != "--stdio");
        } else {
            REQUIRE(plan->arguments.size() == 1);
            CHECK(plan->arguments.front() == "--stdio");
        }
    }
    CHECK(planned >= 3);  // native passthrough + two resolvable shims
}

TEST_CASE("GBK and UTF-8 encoded shim text is decoded best-effort", "[intel][lsp][shim][encoding]") {
    ScopedDir directory("npide_lsp_shim_encoding");
    REQUIRE_FALSE(directory.path().empty());
    REQUIRE(WriteFile(directory.join("shim").append("node.exe"), "MZ fake node"));
    REQUIRE(WriteFile(directory.join("real").append("index.js"), "console.log(1);\n"));
    const fs::path shimDirectory = directory.join("shim");

    const std::wstring chineseComment = L"REM \u4e2d\u6587\u6ce8\u91ca \u4e0d\u5f71\u54cd\u89e3\u6790\r\n";
    // GBK: invalid UTF-8 bytes must not break the ASCII shim structure.
    const std::string gbk = GbkEncode(chineseComment);
    REQUIRE_FALSE(gbk.empty());
    const std::string gbkShim = NpmShim("%dp0%\\..\\real\\index.js");
    const fs::path gbkPath = shimDirectory / "gbk.cmd";
    REQUIRE(WriteFile(gbkPath, std::string("@ECHO off\r\n") + gbk + gbkShim));
    const auto gbkSpec = LspManager::ResolveBatchShim(gbkPath);
    REQUIRE(gbkSpec.has_value());
    CHECK(path::ExtensionLower(gbkSpec->arguments.front()) == ".js");

    // UTF-8 shim with the same comment.
    const fs::path utf8Path = shimDirectory / "utf8.cmd";
    REQUIRE(WriteFile(utf8Path, std::string("@ECHO off\r\n") + WideToUtf8(chineseComment) + gbkShim));
    const auto utf8Spec = LspManager::ResolveBatchShim(utf8Path);
    REQUIRE(utf8Spec.has_value());
    CHECK(path::ExtensionLower(utf8Spec->arguments.front()) == ".js");
}

TEST_CASE("unresolvable npm shim fails closed with a diagnosable status",
          "[intel][lsp][shim]") {
    ScopedDir directory("npide_lsp_shim_status");
    REQUIRE_FALSE(directory.path().empty());
    const fs::path shimPath = directory.join("broken-langserver.cmd");
    REQUIRE(WriteFile(shimPath, "@ECHO off\r\nREM no node entry here\r\n"));

    ThreadPool pool(2, "lsp-shim-status");
    auto bus = std::make_shared<DiagnosticBus>();
    LspManager manager(pool, AppPaths::resolve(fs::current_path()), bus);
    manager.addManualServer(LanguageId::Cpp, shimPath);
    std::string documentError;
    const fs::path file = directory.join("sample.cpp");
    auto document = TextDocument::fromText(file, "int compute = 1;\n", TextMetadata{}, &documentError);
    REQUIRE(document != nullptr);
    DependencyContext context;
    context.projectRoot = directory.path();
    manager.openDocument(document, LanguageId::Cpp, context, true);
    CHECK(manager.state(LanguageId::Cpp) == LspServerState::Stopped);
    const std::string status = manager.statusText();
    INFO("status: " << status);
    // T2.2/T2.3 wording: the batch shim is rejected as non-Node and fail-closed.
    CHECK((status.find(".cmd/.bat shim") != std::string::npos));
    CHECK((status.find("已拒绝执行") != std::string::npos));
    manager.shutdown();
}

TEST_CASE("npm .cmd shim launches the LSP through node.exe end to end",
          "[intel][lsp][shim][node]") {
    const fs::path node = FindNodeExecutable();
    if (node.empty()) {
        SKIP("node.exe not found on PATH; real node launch test skipped");
    }
    ScopedDir directory("npide_lsp_shim_node");
    REQUIRE_FALSE(directory.path().empty());
    REQUIRE(WriteFile(directory.join("index.js"), kNodeMockLsp));
    // npm-style shim; node is intentionally NOT next to it -> resolved from PATH.
    const fs::path shimPath = directory.join("npide-langserver.cmd");
    REQUIRE(WriteFile(shimPath, NpmShim("%dp0%\\index.js")));

    ThreadPool pool(2, "lsp-shim-node");
    auto bus = std::make_shared<DiagnosticBus>();
    LspManager manager(pool, AppPaths::resolve(fs::current_path()), bus);
    manager.addManualServer(LanguageId::Cpp, shimPath);

    const fs::path file = directory.join("sample.cpp");
    std::string documentError;
    auto document = TextDocument::fromText(file, "int compute = 1;\n", TextMetadata{}, &documentError);
    REQUIRE(document != nullptr);
    DependencyContext context;
    context.projectRoot = directory.path();
    manager.openDocument(document, LanguageId::Cpp, context, true);
    const bool ready = WaitUntil([&manager]() {
        return manager.state(LanguageId::Cpp) == LspServerState::Ready;
    }, 30000);
    INFO("manager status: " << manager.statusText());
    REQUIRE(ready);
    CHECK(manager.statusText().find("无法安全启动") == std::string::npos);

    std::atomic<bool> hoverDone{false};
    LspHover hover;
    manager.requestHover(file, 4, [&](LspHover result) {
        hover = std::move(result);
        hoverDone.store(true);
    });
    REQUIRE(WaitUntil([&hoverDone]() { return hoverDone.load(); }, 20000));
    CHECK(hover.valid);
    CHECK(hover.markdown.find("node js mock hover") != std::string::npos);

    // The plan that produced this launch never pointed at a batch file.
    const auto plan = LspManager::PlanLaunch(shimPath);
    REQUIRE(plan.has_value());
    CHECK_FALSE(IsBatchPath(plan->program));
    CHECK(path::ExtensionLower(path::PathToUtf8(plan->program)) == ".exe");

    manager.closeDocument(file);
    manager.shutdown();
}
