// SPDX-License-Identifier: MIT
// Breadcrumb / outline / JSON structure path tests (W3.3 / FR-20 / FR-21).
#include "catch_amalgamated.hpp"

#include <chrono>
#include <string>
#include <string_view>
#include <vector>

#include "intelligence/BreadcrumbTracker.hpp"
#include "intelligence/TsEngine.hpp"
#include "intel_test_util.hpp"

using namespace npide;

namespace {

constexpr const char* kCppSample = R"CPP(namespace demo {

class Widget {
public:
    int compute(int value) {
        int doubled = value * 2;
        return doubled + 1;
    }
};

int freeFunction(int value) {
    Widget widget;
    return widget.compute(value);
}

}  // namespace demo
)CPP";

constexpr const char* kLuaSample = R"LUA(local M = {}

function M:init(value)
    self.value = value
    return self.value
end

function M.compute(other)
    return self.value + other
end

return M
)LUA";

constexpr const char* kJsonSample = R"JSON({
  "compiler": {
    "msvc": [
      {
        "includePath": [
          "C:/Program Files/MSVC/include"
        ],
        "defines": ["_WIN32", "_DEBUG"]
      }
    ]
  },
  "version": 4
}
)JSON";

}  // namespace

TEST_CASE("C++ AST breadcrumbs expose namespace, class and function", "[intel][breadcrumb]") {
    TsEngine engine;
    const std::string text(kCppSample);
    const TsTree tree = engine.parse(text, LanguageId::Cpp, 1000.0, nullptr);
    REQUIRE(tree.valid());
    BreadcrumbTracker tracker;
    tracker.build(engine, tree, text, LanguageId::Cpp);
    REQUIRE(tracker.built());
    REQUIRE_FALSE(tracker.scopes().empty());

    const std::size_t bodyOffset = text.find("doubled + 1");
    REQUIRE(bodyOffset != std::string::npos);
    const std::vector<BreadcrumbNode> chain = tracker.breadcrumbsAt(bodyOffset, text);
    REQUIRE(chain.size() == 3);
    CHECK(chain[0].label == "demo");
    CHECK(chain[0].kind == "namespace");
    CHECK(chain[1].label == "Widget");
    CHECK(chain[1].kind == "class");
    CHECK(chain[2].label == "compute");
    CHECK(chain[2].kind == "method");

    const std::string path = tracker.scopePathAt(bodyOffset, text);
    CHECK(path == "demo::Widget::compute");

    const std::vector<OutlineNode> outline = tracker.outline();
    CHECK(outline.size() >= 4);
    bool sawFreeFunction = false;
    for (const OutlineNode& node : outline) {
        if (node.label == "freeFunction" && node.kind == "function") sawFreeFunction = true;
    }
    CHECK(sawFreeFunction);
    CHECK_FALSE(tracker.folds().empty());
}

TEST_CASE("Lua breadcrumbs link module table and method", "[intel][breadcrumb]") {
    TsEngine engine;
    const std::string text(kLuaSample);
    const TsTree tree = engine.parse(text, LanguageId::Lua, 1000.0, nullptr);
    REQUIRE(tree.valid());
    BreadcrumbTracker tracker;
    tracker.build(engine, tree, text, LanguageId::Lua);

    const std::size_t bodyOffset = text.find("self.value = value");
    REQUIRE(bodyOffset != std::string::npos);
    const std::vector<BreadcrumbNode> chain = tracker.breadcrumbsAt(bodyOffset, text);
    REQUIRE(chain.size() >= 2);
    CHECK(chain[0].label == "M");
    CHECK(chain[0].kind == "module");
    CHECK(chain.back().label.find("M:init") != std::string::npos);
    CHECK(chain.back().kind == "method");

    const std::string path = tracker.scopePathAt(bodyOffset, text);
    CHECK(path.find("M:init") != std::string::npos);
}

TEST_CASE("JSON structure paths tolerate comments and trailing commas", "[intel][breadcrumb]") {
    BreadcrumbTracker tracker;
    const std::string text(kJsonSample);
    tracker.buildJson(text, LanguageId::Json);
    REQUIRE(tracker.jsonMode());

    const std::size_t includePathValue = text.find('[', text.find("\"includePath\""));
    REQUIRE(includePathValue != std::string::npos);
    std::string scopeDump;
    for (const BreadcrumbTracker::Scope& scope : tracker.scopes()) {
        scopeDump += "<" + scope.label + "|" + scope.kind + "|start " + std::to_string(scope.startByte) +
                     "|end " + std::to_string(scope.endByte) + "|parent " + std::to_string(scope.parent) + "> ";
    }
    INFO("scopes: " << scopeDump);
    INFO("path: " << tracker.jsonPathAt(includePathValue));
    CHECK(tracker.jsonPathAt(includePathValue) == "root.compiler.msvc[0].includePath");

    const std::vector<BreadcrumbNode> chain = tracker.breadcrumbsAt(includePathValue, text);
    REQUIRE(chain.size() == 5);
    CHECK(chain.front().label == "root");
    CHECK(chain[2].label == "msvc");
    CHECK(chain[3].label == "[0]");
    CHECK(chain[3].kind == "json-object");  // array element object; the index is in the path
    CHECK(chain.back().label == "includePath");

    // JSONC: comments + trailing commas are legal and must not be reported.
    const std::string jsonc = R"JSONC({
  // compiler settings
  "include": [
    "a", // first
    "b",
  ],
}
)JSONC";
    BreadcrumbTracker jsoncTracker;
    jsoncTracker.buildJson(jsonc, LanguageId::Jsonc);
    CHECK(jsoncTracker.jsonDiagnostics().empty());
    CHECK_FALSE(jsoncTracker.scopes().empty());
}

TEST_CASE("JSON strict mode reports trailing comma and unclosed bracket precisely", "[intel][breadcrumb]") {
    const std::string text = "{\n  \"a\": 1,\n}\n";
    BreadcrumbTracker tracker;
    tracker.buildJson(text, LanguageId::Json);
    REQUIRE_FALSE(tracker.jsonDiagnostics().empty());
    const Diagnostic& diagnostic = tracker.jsonDiagnostics().front();
    CHECK(diagnostic.message.find("尾随逗号") != std::string::npos);
    CHECK(diagnostic.range.start.line == 2);
    CHECK(diagnostic.code == "trailing-comma");

    const std::string unclosed = "{\n  \"a\": [1, 2\n";
    BreadcrumbTracker unclosedTracker;
    unclosedTracker.buildJson(unclosed, LanguageId::Json);
    bool sawUnclosed = false;
    for (const Diagnostic& item : unclosedTracker.jsonDiagnostics()) {
        if (item.code == "unclosed-bracket") sawUnclosed = true;
    }
    CHECK(sawUnclosed);
}

TEST_CASE("breadcrumb lookup on a large file stays under 2 ms per query", "[intel][breadcrumb][perf]") {
    std::string text = "namespace big {\n";
    text.reserve(256 * 1024);
    for (int function = 0; function < 500; ++function) {
        text += "int function_" + std::to_string(function) + "(int value) {\n";
        for (int line = 0; line < 8; ++line) {
            text += "    int local_" + std::to_string(line) + " = value + " + std::to_string(line) + ";\n";
        }
        text += "    return local_0;\n}\n\n";
    }
    text += "}  // namespace big\n";

    TsEngine engine;
    const TsTree tree = engine.parse(text, LanguageId::Cpp, 2000.0, nullptr);
    REQUIRE(tree.valid());
    BreadcrumbTracker tracker;
    tracker.build(engine, tree, text, LanguageId::Cpp);
    REQUIRE(tracker.scopes().size() >= 500);

    const std::size_t probeOffset = text.find("local_3", text.find("function_250"));
    REQUIRE(probeOffset != std::string::npos);
    const auto start = std::chrono::steady_clock::now();
    constexpr int kIterations = 2000;
    std::size_t chainSize = 0;
    for (int i = 0; i < kIterations; ++i) {
        chainSize += tracker.breadcrumbsAt(probeOffset, text).size();
    }
    const double totalMs = npide::test::elapsedMs(start, std::chrono::steady_clock::now());
    const double perQuery = totalMs / kIterations;
    INFO("breadcrumb per query: " << perQuery << " ms");
    CHECK(perQuery < npide::test::kBreadcrumbDebugBudgetMs);
    CHECK(chainSize >= static_cast<std::size_t>(kIterations) * 2);
}
