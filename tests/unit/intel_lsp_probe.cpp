// SPDX-License-Identifier: MIT
// T2.6 / SR-18 / RAC-58 regression tests for the LspManager discovery side:
//   * Windows executable probing order name -> name.exe -> name.cmd (the
//     v1.2.0 code only checked the extension-less name, so every npm/pip/dotnet
//     tool server on Windows was probed as "not installed");
//   * an explicit manifest `"args": []` must launch the server bare instead of
//     being overwritten with the language default (`-lsp` / `--stdio`);
//   * initializationOptionsFor(): only C/C++ receive clangd fallbackFlags,
//     every other language gets `{}`.
// No real LSP server is installed on the host: discovery is verified against
// fabricated files and the JSON contract only.
#include "catch_amalgamated.hpp"

#include <windows.h>

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include "core/ConfigStore.hpp"
#include "core/PathUtil.hpp"
#include "core/ThreadPool.hpp"
#include "intelligence/ContextDependencyResolver.hpp"
#include "intelligence/DiagnosticBus.hpp"
#include "intelligence/LspManager.hpp"
#include "intel_test_util.hpp"

#pragma warning(push)
#pragma warning(disable : 4244 4267 4456 4458 4459 4611 4820)
#include <nlohmann/json.hpp>
#pragma warning(pop)

using namespace npide;
using json = nlohmann::json;

namespace {

namespace fs = std::filesystem;

// The host test harness may export TMP=/tmp (a POSIX path the Windows process
// cannot create under the workspace sandbox), so scratch directories live next
// to the test binary inside the build tree instead of the system temp dir.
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

bool WriteFake(const fs::path& file, std::string_view content) {
    std::error_code error;
    if (!file.parent_path().empty()) fs::create_directories(file.parent_path(), error);
    std::ofstream stream(file, std::ios::binary | std::ios::trunc);
    if (!stream) return false;
    stream.write(content.data(), static_cast<std::streamsize>(content.size()));
    return stream.good();
}

// A plausible PE prologue; probeExecutableIn only inspects the MZ signature.
constexpr std::string_view kPePrologue = "MZ\x90\x00 fake pe image for probing";

// JSON-safe path text: Windows separators must be escaped inside a JSON string.
std::string JsonPath(const fs::path& value) {
    const std::string utf8 = path::PathToUtf8(value);
    std::string escaped;
    escaped.reserve(utf8.size() + 8);
    for (const char c : utf8) {
        if (c == '\\') {
            escaped += "\\\\";
        } else {
            escaped.push_back(c);
        }
    }
    return escaped;
}

}  // namespace

TEST_CASE("LSP executable probe tries name -> name.exe -> name.cmd", "[intel][lsp][probe]") {
    ScopedDir directory("npide_lsp_probe");
    REQUIRE_FALSE(directory.path().empty());

    // Nothing installed: the probe reports "not found".
    CHECK(LspManager::probeExecutableIn(directory.path(), "gopls").empty());

    // `go install` produces gopls.exe: the extension-less probe must fall back.
    REQUIRE(WriteFake(directory.join("gopls.exe"), kPePrologue));
    CHECK(LspManager::probeExecutableIn(directory.path(), "gopls") == directory.join("gopls.exe"));

    // npm produces pyright-langserver.cmd (no .exe): the .cmd fallback must win.
    REQUIRE(WriteFake(directory.join("pyright-langserver.cmd"), "@echo off\r\n"));
    CHECK(LspManager::probeExecutableIn(directory.path(), "pyright-langserver") ==
          directory.join("pyright-langserver.cmd"));

    // When both gopls.exe and gopls.cmd exist, .exe is preferred (order).
    REQUIRE(WriteFake(directory.join("gopls.cmd"), "@echo off\r\n"));
    CHECK(LspManager::probeExecutableIn(directory.path(), "gopls") == directory.join("gopls.exe"));

    // An extension-less real PE image is still accepted first (name before .exe).
    REQUIRE(WriteFake(directory.join("lua-language-server"), kPePrologue));
    REQUIRE(WriteFake(directory.join("lua-language-server.exe"), kPePrologue));
    CHECK(LspManager::probeExecutableIn(directory.path(), "lua-language-server") ==
          directory.join("lua-language-server"));

    // npm also drops an extension-less POSIX `sh` shim next to the .cmd. It is
    // NOT launchable by CreateProcessW, so it must never shadow the .cmd.
    {
        ScopedDir shim("npide_lsp_probe_shim");
        REQUIRE_FALSE(shim.path().empty());
        REQUIRE(WriteFake(shim.join("typescript-language-server"), "#!/bin/sh\nexec node \"$0\"\n"));
        REQUIRE(WriteFake(shim.join("typescript-language-server.cmd"), "@echo off\r\n"));
        CHECK(LspManager::probeExecutableIn(shim.path(), "typescript-language-server") ==
              shim.join("typescript-language-server.cmd"));
    }

    // A lone sh shim without the launchable sibling is rejected entirely.
    {
        ScopedDir orphan("npide_lsp_probe_orphan");
        REQUIRE_FALSE(orphan.path().empty());
        REQUIRE(WriteFake(orphan.join("bash-language-server"), "#!/bin/sh\n"));
        CHECK(LspManager::probeExecutableIn(orphan.path(), "bash-language-server").empty());
    }

    // Missing directory is not an error path.
    CHECK(LspManager::probeExecutableIn(directory.join("does-not-exist"), "gopls").empty());
}

TEST_CASE("initializationOptions only carry clangd flags for C/C++", "[intel][lsp][options]") {
    DependencyContext context;
    context.cppStandard = "c++20";
    context.cStandard = "c17";
    context.preprocessorDefines = {"WIN32", "_DEBUG"};
    context.includeDirectories = {fs::path("D:/sdk/include"), fs::path("D:/sdk/src")};

    const auto hasFlag = [](const json& options, std::string_view flag) {
        if (!options.contains("fallbackFlags") || !options["fallbackFlags"].is_array()) return false;
        for (const json& value : options["fallbackFlags"]) {
            if (value.is_string() && value.get<std::string>() == flag) return true;
        }
        return false;
    };

    const json cpp = json::parse(LspManager::initializationOptionsJsonFor(context, LanguageId::Cpp),
                                 nullptr, false);
    REQUIRE(cpp.is_object());
    CHECK(hasFlag(cpp, "-std=c++20"));
    CHECK(hasFlag(cpp, "-DWIN32"));
    CHECK(hasFlag(cpp, "-D_DEBUG"));
    CHECK(hasFlag(cpp, "-ID:/sdk/include"));
    CHECK(hasFlag(cpp, "-ID:/sdk/src"));
    CHECK_FALSE(hasFlag(cpp, "-std=c17"));

    const json c = json::parse(LspManager::initializationOptionsJsonFor(context, LanguageId::C), nullptr,
                               false);
    REQUIRE(c.is_object());
    CHECK(hasFlag(c, "-std=c17"));
    CHECK_FALSE(hasFlag(c, "-std=c++20"));

    // Every other server language gets a bare `{}` (XREF-R8-02): the v1.2.0
    // code force-fed C++ `-std` / `-I` flags to Python/Go/C#/JS/TS/Shell.
    const LanguageId nonClangd[] = {LanguageId::Lua,        LanguageId::Rust, LanguageId::Python,
                                    LanguageId::Go,         LanguageId::CSharp,
                                    LanguageId::JavaScript, LanguageId::TypeScript,
                                    LanguageId::Shell};
    for (const LanguageId language : nonClangd) {
        const std::string raw = LspManager::initializationOptionsJsonFor(context, language);
        INFO("language: " << ToString(language) << " initializationOptions=" << raw);
        const json options = json::parse(raw, nullptr, false);
        REQUIRE(options.is_object());
        CHECK(options.empty());
        CHECK_FALSE(options.contains("fallbackFlags"));
    }
}

TEST_CASE("servers.json explicit empty args survive discovery and implicit args get the default",
          "[intel][lsp][manifest]") {
    const fs::path systemRoot = fs::path("C:/Windows/System32");
    const fs::path cmd = systemRoot / "cmd.exe";
    const fs::path where = systemRoot / "where.exe";
    std::error_code error;
    if (!fs::is_regular_file(cmd, error) || !fs::is_regular_file(where, error)) {
        SKIP("Windows L1 cmd.exe / where.exe absent; manifest fidelity test skipped");
    }

    ScopedDir fixture("npide_lsp_manifest");
    REQUIRE_FALSE(fixture.path().empty());
    const std::string manifest =
        std::string("{\n  \"servers\": [\n") +
        "    { \"language\": \"python\", \"command\": \"" + JsonPath(cmd) +
        "\", \"args\": [], \"source\": \"manifest-explicit-empty\" },\n" +
        "    { \"language\": \"python\", \"command\": \"" + JsonPath(where) +
        "\", \"source\": \"manifest-implicit\" }\n" + "  ]\n}\n";
    REQUIRE(WriteFake(fixture.join("lsp").append("servers.json"), manifest));

    AppPaths paths;
    paths.exeDir = fixture.path();
    paths.baseDir = fixture.path();
    ThreadPool pool(2, "intel-lsp-manifest");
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

    bool sawExplicitEmpty = false;
    bool sawImplicit = false;
    INFO("discovered servers: " << discovered.size());
    for (const DiscoveredLspServer& server : discovered) {
        INFO("server language=" << ToString(server.language) << " source=" << server.source
                                << " args=" << server.arguments.size()
                                << " explicit=" << server.hasExplicitArgs);
        if (server.source.find("manifest-explicit-empty") != std::string::npos) {
            sawExplicitEmpty = true;
            CHECK(server.hasExplicitArgs);
            // `"args": []` must NOT be replaced by the Python `--stdio` default.
            CHECK(server.arguments.empty());
        }
        if (server.source.find("manifest-implicit") != std::string::npos) {
            sawImplicit = true;
            CHECK_FALSE(server.hasExplicitArgs);
            // Without an "args" key the per-language default still applies.
            REQUIRE(server.arguments.size() == 1);
            CHECK(server.arguments.front() == "--stdio");
        }
    }
    CHECK(sawExplicitEmpty);
    CHECK(sawImplicit);
    manager.shutdown();
}
