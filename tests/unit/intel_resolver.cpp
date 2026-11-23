// SPDX-License-Identifier: MIT
// Context dependency resolver tests: #include/require scanning, CMake static
// include parsing, virtual compile_commands.json / .luarc.json (FR-17 / FR-19).
#include "catch_amalgamated.hpp"

#include <filesystem>
#include <string>
#include <vector>

#include "intelligence/ContextDependencyResolver.hpp"
#include "intelligence/ProjectRootSniffer.hpp"
#include "intel_test_util.hpp"

#pragma warning(push)
#pragma warning(disable : 4244 4267 4456 4458 4459 4611 4820)
#include <nlohmann/json.hpp>
#pragma warning(pop)

using namespace npide;

namespace {

namespace fs = std::filesystem;

struct ResolverFixture {
    npide::test::TempDir temp{"npide_resolver"};
    fs::path root;
    ContextDependencyResolver resolver;

    ResolverFixture() {
        root = temp.path() / "project";
        npide::test::TempDir::writeFile(
            root / "CMakeLists.txt",
            "cmake_minimum_required(VERSION 3.24)\n"
            "project(Demo CXX)\n"
            "include_directories(include third_party/include)\n"
            "target_include_directories(demo PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)\n");
        npide::test::TempDir::writeFile(root / "src" / "main.cpp", "#include \"local.hpp\"\n");
        npide::test::TempDir::writeFile(root / "src" / "local.hpp", "#pragma once\n");
        npide::test::TempDir::writeFile(root / "include" / "shared.hpp", "#pragma once\n");
        npide::test::TempDir::writeFile(root / "third_party" / "include" / "vendor.hpp", "#pragma once\n");
        npide::test::TempDir::writeFile(root / "utils.lua", "return {}\n");
        npide::test::TempDir::writeFile(root / "pkg" / "mod.lua", "return {}\n");
        npide::test::TempDir::writeFile(
            root / "compile_commands.json",
            "[{\"directory\": \"" + root.generic_string() +
                "\", \"file\": \"src/main.cpp\", \"command\": \"cl.exe /Ithird_party/include /DDEMO=1 /c src/main.cpp\"}]");

        ProjectInfo project;
        project.found = true;
        project.root = root;
        project.buildSystem = BuildSystem::CMake;
        project.primaryLanguage = LanguageId::Cpp;
        resolver.setProjectInfo(project);
        resolver.setToolchainContext({root / "sdk_include"}, {"DEMO=1"}, "c17", "c++20", "msvc");
        resolver.setLuaContext({fs::path("?.lua"), fs::path("?/init.lua")}, "Lua 5.4");
    }
};

}  // namespace

TEST_CASE("include scanning handles quoted and angle forms", "[intel][resolver]") {
    ResolverFixture fixture;
    const std::string text =
        "#include <vector>\n"
        "#include \"local.hpp\"\n"
        "  #include <Windows.h>\n"
        "int main() { return 0; }\n";
    const std::vector<IncludeReference> includes = fixture.resolver.scanIncludes(text);
    REQUIRE(includes.size() == 3);
    CHECK(includes[0].text == "vector");
    CHECK(includes[0].systemInclude);
    CHECK(includes[0].line == 0);
    CHECK(includes[1].text == "local.hpp");
    CHECK_FALSE(includes[1].systemInclude);
    CHECK(includes[1].line == 1);
    CHECK(includes[2].text == "Windows.h");
    CHECK(includes[2].line == 2);
}

TEST_CASE("include resolution walks file dir, CMake dirs and system dirs", "[intel][resolver]") {
    ResolverFixture fixture;
    const fs::path currentFile = fixture.root / "src" / "main.cpp";

    IncludeReference localReference;
    localReference.text = "local.hpp";
    const auto local = fixture.resolver.resolveInclude(localReference, currentFile);
    REQUIRE(local.has_value());
    CHECK(fs::equivalent(*local, fixture.root / "src" / "local.hpp"));

    IncludeReference sharedReference;
    sharedReference.text = "shared.hpp";
    const auto shared = fixture.resolver.resolveInclude(sharedReference, currentFile);
    REQUIRE(shared.has_value());
    CHECK(fs::equivalent(*shared, fixture.root / "include" / "shared.hpp"));

    IncludeReference vendorReference;
    vendorReference.text = "vendor.hpp";
    const auto vendor = fixture.resolver.resolveInclude(vendorReference, currentFile);
    REQUIRE(vendor.has_value());
    CHECK(fs::equivalent(*vendor, fixture.root / "third_party" / "include" / "vendor.hpp"));

    IncludeReference missingReference;
    missingReference.text = "does_not_exist_anywhere.hpp";
    CHECK_FALSE(fixture.resolver.resolveInclude(missingReference, currentFile).has_value());
}

TEST_CASE("compile_commands.json is statically parsed for include flags", "[intel][resolver]") {
    ResolverFixture fixture;
    ContextDependencyResolver resolver;
    resolver.scanCompileCommands(fixture.root / "compile_commands.json");
    // The command line /Ithird_party/include is relative to the entry directory.
    IncludeReference reference;
    reference.text = "vendor.hpp";
    const auto resolved = resolver.resolveInclude(reference, fixture.root / "somewhere" / "file.cpp");
    REQUIRE(resolved.has_value());
    CHECK(fs::equivalent(*resolved, fixture.root / "third_party" / "include" / "vendor.hpp"));
}

TEST_CASE("Lua module resolution supports ?.lua and ?/init.lua patterns", "[intel][resolver]") {
    ResolverFixture fixture;
    fixture.resolver.setLuaContext({fs::path("?.lua"), fs::path("?/init.lua")}, "Lua 5.4");
    const auto utils = fixture.resolver.resolveLuaModule("utils");
    REQUIRE(utils.has_value());
    CHECK(utils->filename() == "utils.lua");
    const auto packageModule = fixture.resolver.resolveLuaModule("pkg.mod");
    REQUIRE(packageModule.has_value());
    CHECK(fs::equivalent(*packageModule, fixture.root / "pkg" / "mod.lua"));
    CHECK_FALSE(fixture.resolver.resolveLuaModule("missing.module").has_value());

    const std::string luaText =
        "local utils = require(\"utils\")\n"
        "local config = require 'config.settings'\n"
        "dofile(\"scripts/init.lua\")\n";
    const std::vector<LuaModuleReference> modules = fixture.resolver.scanLuaModules(luaText);
    REQUIRE(modules.size() == 3);
    CHECK(modules[0].moduleName == "utils");
    CHECK(modules[1].moduleName == "config.settings");
    CHECK(modules[2].moduleName == "scripts/init.lua");
}

TEST_CASE("virtual compile_commands.json and .luarc.json are synthesised", "[intel][resolver]") {
    ResolverFixture fixture;
    const fs::path currentFile = fixture.root / "src" / "main.cpp";
    const DependencyContext context = fixture.resolver.buildDependencyContext(currentFile, "");
    CHECK(context.projectRoot == fixture.root);
    CHECK(context.cppStandard == "c++20");
    CHECK(context.cStandard == "c17");
    CHECK_FALSE(context.includeDirectories.empty());

    const nlohmann::json database = nlohmann::json::parse(context.virtualCompileCommands, nullptr, false);
    REQUIRE_FALSE(database.is_discarded());
    REQUIRE(database.is_array());
    REQUIRE(database.size() == 1);
    const nlohmann::json& entry = database[0];
    CHECK(entry["file"].get<std::string>() == currentFile.generic_string());
    CHECK(entry["directory"].get<std::string>() == fixture.root.generic_string());
    REQUIRE(entry["arguments"].is_array());
    bool hasIncludeFlag = false;
    bool hasDefineFlag = false;
    bool hasStandardFlag = false;
    for (const auto& argument : entry["arguments"]) {
        const std::string value = argument.get<std::string>();
        if (value.rfind("-I", 0) == 0) hasIncludeFlag = true;
        if (value == "-DDEMO=1") hasDefineFlag = true;
        if (value == "-std=c++20") hasStandardFlag = true;
    }
    CHECK(hasIncludeFlag);
    CHECK(hasDefineFlag);
    CHECK(hasStandardFlag);

    const nlohmann::json luarc = nlohmann::json::parse(context.virtualLuarc, nullptr, false);
    REQUIRE_FALSE(luarc.is_discarded());
    CHECK(luarc.contains("runtime.version"));
    CHECK(luarc.contains("workspace.library"));
    CHECK(luarc["workspace.checkThirdParty"] == false);
    CHECK(luarc["runtime.version"].get<std::string>() == "Lua 5.4");
}
