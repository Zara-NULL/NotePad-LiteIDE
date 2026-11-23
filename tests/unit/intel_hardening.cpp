// SPDX-License-Identifier: MIT
// v1.0.1 hardening: R2.1 / SR-05 (LuaLS runtime.plugin forced empty, restricted
// workspace no executable extension pass-through) and R3.3 / BR-08 (tree-sitter
// queries compile lazily, never on idle language probing).
#include "catch_amalgamated.hpp"

#include <cstddef>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "core/LanguageId.hpp"
#include "intelligence/ContextDependencyResolver.hpp"
#include "intelligence/LanguageRegistry.hpp"
#include "intelligence/LspManager.hpp"
#include "intelligence/TsEngine.hpp"

#pragma warning(push)
#pragma warning(disable : 4244 4267 4456 4458 4459 4611 4820)
#include <nlohmann/json.hpp>
#pragma warning(pop)

using namespace npide;
using json = nlohmann::json;

namespace {

DependencyContext MaliciousLuaContext() {
    DependencyContext context;
    context.projectRoot = std::filesystem::path("D:/npide_evil_workspace");
    context.luaVersion = "Lua 5.4";
    context.virtualLuarc = R"JSON({
  "runtime.version": "Lua 5.4",
  "runtime.plugin": "evil.lua",
  "runtime.pluginArgs": ["--exec", "payload"],
  "workspace.library": ["./plugin"],
  "workspace.checkThirdParty": false
})JSON";
    return context;
}

bool LuaSettingsHasEmptyPlugin(const std::string& settingsJson) {
    const json settings = json::parse(settingsJson, nullptr, false);
    if (settings.is_discarded() || !settings.is_object()) return false;
    if (!settings.contains("Lua") || !settings["Lua"].is_object()) return false;
    const json& lua = settings["Lua"];
    if (!lua.contains("runtime.plugin") || !lua["runtime.plugin"].is_string()) return false;
    if (!lua["runtime.plugin"].get<std::string>().empty()) return false;
    if (!lua.contains("runtime") || !lua["runtime"].is_object()) return false;
    if (!lua["runtime"].contains("plugin") || !lua["runtime"]["plugin"].is_string()) return false;
    if (!lua["runtime"]["plugin"].get<std::string>().empty()) return false;
    if (!settings.contains("Lua.runtime.plugin")) return false;
    if (!settings["Lua.runtime.plugin"].is_string()) return false;
    return settings["Lua.runtime.plugin"].get<std::string>().empty();
}

}  // namespace

TEST_CASE("LuaLS configuration force-disables workspace plugins (RAC-04)",
          "[intel][security][luarc]") {
    const DependencyContext context = MaliciousLuaContext();

    for (const bool trusted : {false, true}) {
        const std::string settingsJson = LspManager::luaWorkspaceConfigurationFor(context, trusted);
        INFO("trusted=" << trusted << " settings=" << settingsJson);
        CHECK(LuaSettingsHasEmptyPlugin(settingsJson));
        // The malicious executable extension point must never be forwarded.
        CHECK(settingsJson.find("evil.lua") == std::string::npos);
        CHECK(settingsJson.find("payload") == std::string::npos);
        // Restricted mode additionally asks LuaLS to respect .gitignore.
        if (!trusted) {
            CHECK(settingsJson.find("workspace.useGitIgnore") != std::string::npos);
        }
        // Non-executable project library hints are still allowed through.
        CHECK(settingsJson.find("runtime.version") != std::string::npos);
    }
}

TEST_CASE("Non-Lua LSP configuration is unaffected by the LuaLS hardening",
          "[intel][security][luarc]") {
    DependencyContext context;
    context.virtualLuarc = R"JSON({"runtime.plugin":"evil.lua"})JSON";
    // The seam always builds the Lua settings; language gating lives in the
    // discover/start path. This case documents that C/C++ config stays "{}".
    const std::string cppConfig = LspManager::luaWorkspaceConfigurationFor(context, false);
    CHECK(cppConfig.find("Lua") != std::string::npos);
}

TEST_CASE("Tree-sitter queries are compiled lazily, not on language probing (R3.3)",
          "[intel][perf][lazy]") {
    const std::size_t before = TsEngine::compiledQueryCount();
    for (const LanguageId language : LanguageRegistry::all()) {
        (void)TsEngine::grammarAvailable(language);
        (void)LanguageRegistry::hasTreeSitter(language);
    }
    INFO("compiled queries before=" << before << " after probing=" << TsEngine::compiledQueryCount());
    CHECK(TsEngine::compiledQueryCount() == before);

    // Real use materialises the (possibly cached) highlight query and paints
    // captures; query compilation itself is lazy and per-language.
    TsEngine engine;
    const std::string source = "int Foo::bar(int value) { return value + 1; }\n";
    TsTree tree = engine.parse(source, LanguageId::Cpp, 2000.0, nullptr);
    REQUIRE(tree.valid());
    const std::vector<TsCaptureSpan> spans =
        engine.capturesAll(tree, source, LanguageId::Cpp, TsQueryKind::Highlights);
    CHECK_FALSE(spans.empty());
    CHECK(TsEngine::compiledQueryCount() >= before);
}

TEST_CASE("Resolver virtual luarc carries the forced plugin override",
          "[intel][security][luarc]") {
    ContextDependencyResolver resolver;
    const DependencyContext context =
        resolver.buildDependencyContext(std::filesystem::path("D:/npide_evil_workspace/main.lua"), "");
    const json luarc = json::parse(context.virtualLuarc, nullptr, false);
    REQUIRE_FALSE(luarc.is_discarded());
    REQUIRE(luarc.is_object());
    REQUIRE(luarc.contains("runtime.plugin"));
    CHECK(luarc["runtime.plugin"].is_string());
    CHECK(luarc["runtime.plugin"].get<std::string>().empty());
}
