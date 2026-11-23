// SPDX-License-Identifier: MIT
// Workspace symbol index tests: background indexing, F12 definitions,
// references, fuzzy search and per-file outline (FR-18 / W4.3).
#include "catch_amalgamated.hpp"

#include <atomic>
#include <chrono>
#include <filesystem>
#include <random>
#include <string>
#include <vector>

#include "core/PathUtil.hpp"
#include "core/ThreadPool.hpp"
#include "intelligence/WorkspaceSymbolIndex.hpp"
#include "intel_test_util.hpp"

using namespace npide;

namespace {

namespace fs = std::filesystem;

class ProjectDir {
public:
    explicit ProjectDir(std::string_view tag) {
        static std::mt19937_64 generator{std::random_device{}()};
        path_ = fs::current_path() / (std::string(tag) + "_" + std::to_string(generator()));
        std::error_code error;
        fs::create_directories(path_, error);
        npide::test::TempDir::writeFile(path_ / "src" / "math_utils.cpp",
                                        "int add(int a, int b) {\n    return a + b;\n}\n\n"
                                        "int subtract(int a, int b) {\n    return a - b;\n}\n");
        npide::test::TempDir::writeFile(path_ / "src" / "math_utils.h",
                                        "int add(int a, int b);\nint subtract(int a, int b);\n");
        npide::test::TempDir::writeFile(path_ / "src" / "main.cpp",
                                        "#include \"math_utils.h\"\n\n"
                                        "class Calculator {\npublic:\n"
                                        "    int compute(int value) {\n"
                                        "        return add(value, 1) + subtract(value, 1);\n"
                                        "    }\n};\n\n"
                                        "int main() {\n    Calculator calculator;\n"
                                        "    return calculator.compute(41);\n}\n");
        npide::test::TempDir::writeFile(path_ / "scripts" / "game.lua",
                                        "local Game = {}\n\n"
                                        "function Game:start(level)\n"
                                        "    self.level = level\n"
                                        "    return self.level\n"
                                        "end\n\n"
                                        "return Game\n");
        npide::test::TempDir::writeFile(path_ / "README.md", "# demo\n");
    }
    ~ProjectDir() {
        std::error_code error;
        if (!path_.empty()) fs::remove_all(path_, error);
    }
    ProjectDir(const ProjectDir&) = delete;
    ProjectDir& operator=(const ProjectDir&) = delete;
    const fs::path& path() const { return path_; }

private:
    fs::path path_;
};

}  // namespace

TEST_CASE("workspace index finds definitions, references and outline", "[intel][symbols]") {
    ProjectDir project("npide_symbols");
    ThreadPool pool(2, "intel-test");
    WorkspaceSymbolIndex index(pool);
    index.start(project.path(), true, {}, {});
    npide::test::waitForBackground(15000, [&index]() { return !index.building(); });
    INFO("indexed files: " << index.indexedFileCount() << ", symbols: " << index.symbolCount()
                           << ", error: " << index.lastError());
    REQUIRE(index.indexedFileCount() >= 3);
    CHECK(index.symbolCount() >= 5);

    const std::vector<SymbolRecord> addDefinitions = index.findDefinitions("add");
    REQUIRE_FALSE(addDefinitions.empty());
    CHECK(addDefinitions.front().name == "add");
    CHECK(addDefinitions.front().file.find("math_utils.cpp") != std::string::npos);
    CHECK(addDefinitions.front().kind == "function");

    const std::vector<SymbolRecord> classDefinitions = index.findDefinitions("Calculator");
    REQUIRE_FALSE(classDefinitions.empty());
    CHECK(classDefinitions.front().kind == "class");

    const std::vector<SymbolRecord> luaDefinitions = index.findDefinitions("Game:start");
    CHECK_FALSE(luaDefinitions.empty());

    const std::vector<SymbolRecord> references = index.findReferences("add");
    CHECK_FALSE(references.empty());

    const std::vector<SymbolRecord> search = index.search("calc", 20);
    CHECK_FALSE(search.empty());

    const std::string mainFile = path::PathToUtf8(project.path() / "src" / "main.cpp");
    const std::vector<SymbolRecord> outline = index.outlineFor(mainFile);
    REQUIRE_FALSE(outline.empty());
    CHECK(outline.front().range.start.line <= outline.back().range.start.line);
}

TEST_CASE("untrusted workspace only indexes explicitly opened files", "[intel][symbols]") {
    ProjectDir project("npide_symbols_untrusted");
    ThreadPool pool(2, "intel-test");
    WorkspaceSymbolIndex index(pool);
    index.start(project.path(), false, {}, {});
    npide::test::waitForBackground(5000, [&index]() { return !index.building(); });
    CHECK(index.indexedFileCount() == 0);
    CHECK(index.findDefinitions("add").empty());

    const std::string text = "int untrustedOnly(int value) {\n    return value;\n}\n";
    const std::string file = path::PathToUtf8(project.path() / "src" / "untrusted.cpp");
    index.updateFile(fs::path(file), text, LanguageId::Cpp);
    const std::vector<SymbolRecord> definitions = index.findDefinitions("untrustedOnly");
    REQUIRE_FALSE(definitions.empty());
    CHECK(definitions.front().file == file);

    index.clear();
    CHECK(index.findDefinitions("untrustedOnly").empty());
    CHECK(index.symbolCount() == 0);
}

TEST_CASE("workspace index is cancellable", "[intel][symbols]") {
    ProjectDir project("npide_symbols_cancel");
    ThreadPool pool(2, "intel-test");
    WorkspaceSymbolIndex index(pool);
    index.start(project.path(), true, {}, {});
    index.stop();
    npide::test::waitForBackground(5000, [&index]() { return !index.building(); });
    CHECK_FALSE(index.building());
}

TEST_CASE("1000 file workspace index stays inside the budget", "[intel][symbols][perf]") {
    ProjectDir project("npide_symbols_1000");
    for (int fileIndex = 0; fileIndex < 1000; ++fileIndex) {
        const std::string name = "file_" + std::to_string(fileIndex);
        // One distinct function definition per file, a few symbols each.
        const std::string body = "struct " + name + "_t {\n    int field;\n};\n\n" + "int " + name +
                                 "_entry(int value) {\n    return value + " + std::to_string(fileIndex) +
                                 ";\n}\n";
        npide::test::TempDir::writeFile(project.path() / "src" / (name + ".cpp"), body);
    }
    ThreadPool pool(4, "intel-test");
    WorkspaceSymbolIndex index(pool);
    const auto start = std::chrono::steady_clock::now();
    index.start(project.path(), true, {}, {});
    npide::test::waitForBackground(120000, [&index]() { return !index.building(); });
    const double totalMs = npide::test::elapsedMs(start, std::chrono::steady_clock::now());
    INFO("1000 file index: " << totalMs << " ms, indexed=" << index.indexedFileCount()
                             << ", symbols=" << index.symbolCount() << ", error=" << index.lastError());
    REQUIRE(index.indexedFileCount() >= 1000);
    CHECK(index.symbolCount() >= 2000);
    CHECK(totalMs < npide::test::kIndexBudgetMs);
    CHECK(index.findDefinitions("file_999_entry").size() == 1);
}
