// SPDX-License-Identifier: MIT
// Project root sniffer tests: depth boundary, sensitive-directory stop,
// marker detection and build-system recognition (FR-16 / SB-I02).
#include "catch_amalgamated.hpp"

#include <cstdlib>
#include <filesystem>
#include <random>
#include <string>
#include <vector>

#include "intelligence/ProjectRootSniffer.hpp"
#include "intel_test_util.hpp"

using namespace npide;

namespace {

namespace fs = std::filesystem;

// A temporary tree under the current working directory (not %TEMP%) so the
// sniffer's hard TEMP boundary does not interfere with depth tests.
class WorkDir {
public:
    explicit WorkDir(std::string_view tag) {
        static std::mt19937_64 generator{std::random_device{}()};
        path_ = fs::current_path() / (std::string(tag) + "_" + std::to_string(generator()));
        std::error_code error;
        fs::create_directories(path_, error);
    }
    ~WorkDir() {
        std::error_code error;
        if (!path_.empty()) fs::remove_all(path_, error);
    }
    WorkDir(const WorkDir&) = delete;
    WorkDir& operator=(const WorkDir&) = delete;
    const fs::path& path() const { return path_; }

private:
    fs::path path_;
};

}  // namespace

TEST_CASE("sniffer finds the project marker within five levels", "[intel][sniffer]") {
    WorkDir work("npide_sniff_five");
    const fs::path root = work.path() / "project";
    std::error_code error;
    fs::create_directories(root / ".git", error);
    REQUIRE_FALSE(error);
    npide::test::TempDir::writeFile(root / "CMakeLists.txt", "cmake_minimum_required(VERSION 3.24)\n");
    npide::test::TempDir::writeFile(root / "src" / "main.cpp", "int main() { return 0; }\n");

    // Five parents up from the file directory: still found.
    const fs::path deepFile = root / "a" / "b" / "c" / "d" / "main.cpp";
    fs::create_directories(deepFile.parent_path(), error);
    REQUIRE_FALSE(error);
    const ProjectInfo info = ProjectRootSniffer::sniff(deepFile, {});
    REQUIRE(info.found);
    CHECK(fs::equivalent(info.root, root));
    CHECK(info.hasGit);
    CHECK(info.buildSystem == BuildSystem::CMake);
    CHECK(std::string(ToString(info.buildSystem)) == "cmake");
    CHECK_FALSE(info.primaryBuildFile.empty());
    CHECK(info.primaryBuildFile.filename() == "CMakeLists.txt");
    CHECK(info.primaryLanguage == LanguageId::Cpp);
    CHECK_FALSE(info.markers.empty());
}

TEST_CASE("sniffer stops after five levels and reports max-depth", "[intel][sniffer]") {
    WorkDir work("npide_sniff_depth");
    const fs::path root = work.path() / "project";
    std::error_code error;
    fs::create_directories(root / ".git", error);
    REQUIRE_FALSE(error);
    const fs::path deepFile = root / "a1" / "a2" / "a3" / "a4" / "a5" / "a6" / "main.cpp";
    fs::create_directories(deepFile.parent_path(), error);
    REQUIRE_FALSE(error);
    const ProjectInfo info = ProjectRootSniffer::sniff(deepFile, {});
    CHECK_FALSE(info.found);
    CHECK(info.reason == "max-depth");
}

TEST_CASE("sniffer hard-stops at caller supplied boundary roots", "[intel][sniffer]") {
    WorkDir work("npide_sniff_boundary");
    const fs::path simulatedDesktop = work.path() / "Desktop";
    std::error_code error;
    fs::create_directories(simulatedDesktop / ".git", error);
    REQUIRE_FALSE(error);
    npide::test::TempDir::writeFile(simulatedDesktop / "proj" / "src" / "main.cpp",
                                    "int main() { return 0; }\n");
    const fs::path file = simulatedDesktop / "proj" / "src" / "main.cpp";

    const std::vector<fs::path> boundaries{simulatedDesktop};
    CHECK(ProjectRootSniffer::isBoundaryDirectory(simulatedDesktop, boundaries));
    const ProjectInfo info = ProjectRootSniffer::sniff(file, boundaries);
    CHECK_FALSE(info.found);
    CHECK(info.reason == "boundary");
}

TEST_CASE("sniffer refuses to index under the system temp boundary", "[intel][sniffer]") {
    std::error_code error;
    const std::string tempEnvironment = npide::test::environmentValue("TEMP");
    const fs::path tempRoot = tempEnvironment.empty() ? fs::temp_directory_path(error)
                                                      : fs::path(tempEnvironment);
    INFO("temp root: " << tempRoot);
    CHECK(ProjectRootSniffer::isBoundaryDirectory(tempRoot, {}));
    // A path below the temp boundary must stop at the boundary without any
    // filesystem write (the sandboxed test runner may not be able to write
    // under %TEMP%, so only static classification is exercised here).
    const fs::path probe =
        tempRoot / "npide_sniff_temp_probe" / "sub" / "main.cpp";
    const ProjectInfo info = ProjectRootSniffer::sniff(probe, {});
    INFO("found=" << info.found << " reason=" << info.reason << " root=" << info.root);
    CHECK_FALSE(info.found);
    CHECK(info.reason == "boundary");
    CHECK(ProjectRootSniffer::isBoundaryDirectory(fs::path("C:\\"), {}));
}

TEST_CASE("sniffer recognises build systems and project languages", "[intel][sniffer]") {
    npide::test::TempDir temp("npide_sniff_systems");
    const fs::path luaProject = temp.path() / "lua_project";
    npide::test::TempDir::writeFile(luaProject / ".luarc.json", "{\"runtime.version\": \"Lua 5.4\"}\n");
    npide::test::TempDir::writeFile(luaProject / "scripts" / "init.lua", "print('hi')\n");
    ProjectInfo luaInfo = ProjectRootSniffer::sniff(luaProject / "scripts" / "init.lua", {});
    REQUIRE(luaInfo.found);
    CHECK(luaInfo.buildSystem == BuildSystem::LuaRocks);
    CHECK(luaInfo.primaryLanguage == LanguageId::Lua);

    const fs::path rustProject = temp.path() / "rust_project";
    npide::test::TempDir::writeFile(rustProject / "Cargo.toml", "[package]\nname = \"demo\"\n");
    npide::test::TempDir::writeFile(rustProject / "src" / "main.rs", "fn main() {}\n");
    ProjectInfo rustInfo = ProjectRootSniffer::sniff(rustProject / "src" / "main.rs", {});
    REQUIRE(rustInfo.found);
    CHECK(rustInfo.buildSystem == BuildSystem::Cargo);
    CHECK(rustInfo.primaryLanguage == LanguageId::Rust);

    CHECK(std::string(ToString(BuildSystem::VisualStudio)) == "visual-studio");
    CHECK(std::string(ToString(BuildSystem::Unknown)) == "unknown");
}
