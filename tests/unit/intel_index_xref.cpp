// SPDX-License-Identifier: MIT
// v1.2.0 T1.4 / T1.5 / T2.4 / T0.3 / T0.4 regression (Agent I2):
//  - DocumentAnalyzer 64-bit lexical line-state cache: a viewport that starts
//    inside a 500-line block comment / triple string keeps its colour;
//  - BreadcrumbTracker: two-line `{...}` folds survive, single-line function
//    bodies stop swallowing the next breadcrumb, YAML keeps its indentation;
//  - WorkspaceSymbolIndex: variables / fields / parameters / enum members /
//    #define / typedef / using / header prototypes, exact line+column
//    references with no comment/string hits, read/write and qualifier metadata,
//    Lua `M:fn` resolution;
//  - ContextDependencyResolver::scanForDocument for #include / import / require;
//  - CompletionEngine full-text scan that skips comments/strings and drops the
//    half-typed word at the caret;
//  - LspManager multi-language coverage + resources/lsp/servers.json manifest.
#include "catch_amalgamated.hpp"

#include <atomic>
#include <cstddef>
#include <filesystem>
#include <memory>
#include <optional>
#include <random>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "core/ConfigStore.hpp"
#include "core/LanguageId.hpp"
#include "core/PathUtil.hpp"
#include "core/ThreadPool.hpp"
#include "core/Types.hpp"
#include "editor/TextDocument.hpp"
#include "intelligence/BreadcrumbTracker.hpp"
#include "intelligence/CompletionEngine.hpp"
#include "intelligence/ContextDependencyResolver.hpp"
#include "intelligence/DiagnosticBus.hpp"
#include "intelligence/DocumentAnalyzer.hpp"
#include "intelligence/LspManager.hpp"
#include "intelligence/ProjectRootSniffer.hpp"
#include "intelligence/Types.hpp"
#include "intelligence/WorkspaceSymbolIndex.hpp"
#include "intel_test_util.hpp"

using namespace npide;

namespace {

namespace fs = std::filesystem;

class FixtureDir {
public:
    explicit FixtureDir(std::string_view tag) {
        static std::mt19937_64 generator{std::random_device{}()};
        std::error_code error;
        for (int attempt = 0; attempt < 32; ++attempt) {
            const fs::path candidate = fs::current_path(error) /
                                       (std::string(tag) + "_" + std::to_string(generator()) + "_" +
                                        std::to_string(attempt));
            fs::remove_all(candidate, error);
            if (fs::create_directories(candidate, error) || fs::is_directory(candidate)) {
                path_ = candidate;
                break;
            }
        }
    }
    ~FixtureDir() {
        std::error_code error;
        if (!path_.empty()) fs::remove_all(path_, error);
    }
    FixtureDir(const FixtureDir&) = delete;
    FixtureDir& operator=(const FixtureDir&) = delete;
    const fs::path& path() const { return path_; }
    fs::path join(std::string_view relative) const { return path_ / fs::path(std::string(relative)); }

private:
    fs::path path_;
};

std::shared_ptr<TextDocument> MakeDocument(const fs::path& path, const std::string& text) {
    std::string error;
    auto document = TextDocument::fromText(path, text, TextMetadata{}, &error);
    REQUIRE(document != nullptr);
    return document;
}

std::pair<Size, Size> PositionOf(const std::string& text, std::string_view needle,
                                 std::size_t occurrence = 0) {
    std::size_t position = std::string::npos;
    std::size_t searchFrom = 0;
    for (std::size_t i = 0; i <= occurrence; ++i) {
        position = text.find(needle, searchFrom);
        REQUIRE(position != std::string::npos);
        searchFrom = position + 1;
    }
    Size line = 0;
    Size column = 0;
    for (std::size_t i = 0; i < position; ++i) {
        if (text[i] == '\n') {
            ++line;
            column = 0;
        } else {
            ++column;
        }
    }
    return {line, column};
}

struct AnalyzerFixture {
    std::shared_ptr<DiagnosticBus> bus = std::make_shared<DiagnosticBus>();
    DocumentAnalyzer analyzer{bus, AnalyzerOptions{}};
    std::shared_ptr<TextDocument> document;

    AnalyzerFixture(const fs::path& path, const std::string& text, LanguageId language,
                    Size firstLine, Size lastLine) {
        document = MakeDocument(path, text);
        analyzer.setDocument(document);
        analyzer.setLanguage(language);
        analyzer.setViewport(firstLine, lastLine);
        analyzer.analyze(true);
    }
};

bool HasStyleAt(const std::vector<StyledSpan>& spans, Size line, Size column, StyleId style) {
    for (const StyledSpan& span : spans) {
        if (span.line != line) continue;
        if (column >= span.startColumn && column < span.endColumn) return span.style == style;
    }
    return false;
}

bool LineHasStyle(const std::vector<StyledSpan>& spans, Size line, StyleId style) {
    for (const StyledSpan& span : spans) {
        if (span.line == line && span.style == style) return true;
    }
    return false;
}

std::string MakeBlockCommentSource(LanguageId language) {
    std::string text;
    switch (language) {
        case LanguageId::Python:
            text = "x = 1\ns = \"\"\"start\n";
            for (int i = 0; i < 498; ++i) text += "triple string line " + std::to_string(i) + "\n";
            text += "\"\"\"\ny = 2\n";
            break;
        case LanguageId::Lua:
            text = "local x = 1\n--[[\n";
            for (int i = 0; i < 498; ++i) text += "long comment line " + std::to_string(i) + "\n";
            text += "]]\nlocal y = 2\n";
            break;
        default:
            text = "int before = 0;\n/* multi-line comment\n";
            for (int i = 0; i < 498; ++i) text += " * comment line " + std::to_string(i) + "\n";
            text += " */\nint after = 1;\n";
            break;
    }
    return text;
}

}  // namespace

TEST_CASE("analyzer keeps multi-line lexical state when the viewport starts mid-block",
          "[intel][index][linestate]") {
    struct Case {
        LanguageId language;
        const char* path;
        Size insideLine;
        StyleId expected;
    };
    const Case cases[] = {{LanguageId::Cpp, "state.cpp", 252, StyleId::Comment},
                          {LanguageId::Python, "state.py", 252, StyleId::String},
                          {LanguageId::Lua, "state.lua", 252, StyleId::Comment}};
    for (const Case& item : cases) {
        INFO("language=" << ToString(item.language));
        const std::string text = MakeBlockCommentSource(item.language);
        AnalyzerFixture fixture(item.path, text, item.language, 250, 260);
        const std::vector<StyledSpan> spans = fixture.analyzer.lastResult().highlights;
        CHECK_FALSE(spans.empty());
        // Line 252 is well inside the 500-line construct; every span must still
        // be painted with the construct style (before T1.4 this line looked
        // like normal code because the opening line was off-screen).
        CHECK(LineHasStyle(spans, item.insideLine, item.expected));
        CHECK(HasStyleAt(spans, item.insideLine, 0, item.expected));

        // Scrolling below the closing delimiter returns to code colours.
        fixture.analyzer.setViewport(500, 502);
        fixture.analyzer.analyze(true);
        const std::vector<StyledSpan>& after = fixture.analyzer.lastResult().highlights;
        CHECK_FALSE(LineHasStyle(after, 501, item.expected));
        if (item.language == LanguageId::Cpp) {
            CHECK(HasStyleAt(after, 501, 0, StyleId::Keyword));
        }
    }
}

TEST_CASE("lexical folds keep two-line blocks and do not leak single-line bodies",
          "[intel][index][folds]") {
    BreadcrumbTracker tracker;
    const std::string pairText = "void Pair() {\n}\n";
    tracker.buildLexical(pairText, LanguageId::Cpp, true);
    bool foundPair = false;
    for (const FoldRegion& region : tracker.folds()) {
        if (region.startLine == 0 && region.endLine == 1) foundPair = true;
    }
    CHECK(foundPair);

    const std::string text =
        "class Demo\n"
        "{\n"
        "    void TwoLine()\n"
        "    {\n"
        "    }\n"
        "    void OneLine() { }\n"
        "    void After()\n"
        "    {\n"
        "        int value = 1;\n"
        "    }\n"
        "}\n";
    BreadcrumbTracker classTracker;
    classTracker.buildLexical(text, LanguageId::CSharp, true);
    bool twoLineFold = false;
    for (const FoldRegion& region : classTracker.folds()) {
        if (region.startLine == 2 && region.endLine == 4) twoLineFold = true;
    }
    CHECK(twoLineFold);

    const auto [caretLine, caretColumn] = PositionOf(text, "value = 1");
    (void)caretColumn;
    std::size_t offset = 0;
    for (Size line = 0; line < caretLine; ++line) offset = text.find('\n', offset) + 1;
    offset += text.find("value", offset) - offset;
    const std::vector<BreadcrumbNode> chain = classTracker.breadcrumbsAt(offset, text);
    bool hasAfter = false;
    bool hasOneLine = false;
    for (const BreadcrumbNode& node : chain) {
        if (node.label == "After") hasAfter = true;
        if (node.label == "OneLine") hasOneLine = true;
    }
    CHECK(hasAfter);
    CHECK_FALSE(hasOneLine);
}

TEST_CASE("YAML breadcrumbs keep the indentation hierarchy", "[intel][index][yaml]") {
    const std::string text =
        "server:\n"
        "  tls:\n"
        "    cert: cert.pem\n"
        "    key: key.pem\n"
        "  port: 443\n";
    BreadcrumbTracker tracker;
    tracker.buildLexical(text, LanguageId::Yaml, true);
    const auto [line, column] = PositionOf(text, "cert.pem");
    std::size_t offset = 0;
    for (Size i = 0; i < line; ++i) offset = text.find('\n', offset) + 1;
    offset += column;
    REQUIRE(offset < text.size());
    const std::vector<BreadcrumbNode> chain = tracker.breadcrumbsAt(offset, text);
    INFO("chain size: " << chain.size());
    REQUIRE(chain.size() >= 2);
    CHECK(chain[0].label == "server");
    CHECK(chain[1].label == "tls");
    CHECK_FALSE(tracker.folds().empty());
}

TEST_CASE("workspace index collects variables, fields, parameters, enums, macros and prototypes",
          "[intel][index][definitions]") {
    ThreadPool pool(2, "intel-index-defs");
    WorkspaceSymbolIndex index(pool);
    const std::string text =
        "#define MAX_SIZE 10\n"
        "using Count = int;\n"
        "typedef struct {\n"
        "    int x;\n"
        "} Point;\n"
        "enum Color { Red, Green };\n"
        "struct Widget {\n"
        "    int field;\n"
        "    void method(int param);\n"
        "};\n"
        "int global_count = 0;\n"
        "int add(int a, int b) {\n"
        "    int local_value = a + b;\n"
        "    return local_value;\n"
        "}\n";
    index.updateFile(fs::path("demo.cpp"), text, LanguageId::Cpp);

    const auto requireOne = [&index](std::string_view name) -> SymbolRecord {
        INFO("definition: " << name);
        const std::vector<SymbolRecord> records = index.findDefinitions(name);
        REQUIRE_FALSE(records.empty());
        return records.front();
    };
    const auto checkLine = [&text](const SymbolRecord& record, std::string_view name) {
        const auto [line, column] = PositionOf(text, name);
        CHECK(record.range.start.line == line);
        CHECK(record.range.start.column == column);
    };

    const SymbolRecord macro = requireOne("MAX_SIZE");
    CHECK(macro.kind == "macro");
    checkLine(macro, "MAX_SIZE");

    CHECK(requireOne("Count").kind == "type");
    CHECK(requireOne("Point").kind == "type");
    const SymbolRecord field = requireOne("x");
    CHECK(field.kind == "field");
    CHECK(field.container == "Point");
    const SymbolRecord enumDefinition = requireOne("Color");
    CHECK(enumDefinition.kind == "enum");
    const SymbolRecord red = requireOne("Red");
    CHECK(red.kind == "enum-member");
    CHECK(requireOne("Green").kind == "enum-member");

    CHECK(requireOne("Widget").kind == "struct");
    const SymbolRecord structField = requireOne("field");
    CHECK(structField.kind == "field");
    CHECK(structField.container == "Widget");
    checkLine(structField, "field");
    const SymbolRecord method = requireOne("method");
    CHECK(method.kind == "method");
    const SymbolRecord parameter = requireOne("param");
    CHECK(parameter.kind == "parameter");
    CHECK(parameter.container.find("method") != std::string::npos);

    const SymbolRecord global = requireOne("global_count");
    CHECK(global.kind == "variable");
    checkLine(global, "global_count");
    CHECK(requireOne("local_value").container == "add");
    CHECK(requireOne("local_value").kind == "variable");
    CHECK(requireOne("a").kind == "parameter");
    CHECK(requireOne("add").kind == "function");

    // .h/.hpp body-less prototype declarations are indexed too.
    index.updateFile(fs::path("widget.h"), "int compute(int first, int second);\n", LanguageId::Cpp);
    const SymbolRecord prototype = requireOne("compute");
    CHECK(prototype.kind == "function");
    CHECK_FALSE(index.findDefinitions("first").empty());
}

TEST_CASE("workspace references have exact positions, no comment/string hits and read/write kinds",
          "[intel][index][references]") {
    ThreadPool pool(2, "intel-index-refs");
    WorkspaceSymbolIndex index(pool);
    const std::string text =
        "int foo = 0;\n"
        "void run() {\n"
        "    foo = 1;\n"
        "    int copy = foo;\n"
        "    // foo in a comment\n"
        "    const char* label = \"foo in a string\";\n"
        "    bar(foo);\n"
        "}\n";
    index.updateFile(fs::path("refs.cpp"), text, LanguageId::Cpp);
    const std::vector<SymbolRecord> references = index.findReferences("foo");
    INFO("reference count: " << references.size());
    REQUIRE(references.size() == 4);
    const auto [writeLine, writeColumn] = PositionOf(text, "foo", 1);  // line 2 `foo = 1;`
    bool sawWrite = false;
    for (const SymbolRecord& record : references) {
        CHECK(record.kind == "reference");
        CHECK_FALSE(record.declaration);
        if (record.range.start.line == writeLine) {
            CHECK(record.range.start.column == writeColumn);
            CHECK(record.writeAccess);
            sawWrite = true;
        }
        // Comment (line 4) and string literal (line 5) never produce a hit.
        CHECK(record.range.start.line != 4);
        CHECK(record.range.start.line != 5);
        CHECK(record.range.end.column - record.range.start.column == std::string_view("foo").size());
    }
    CHECK(sawWrite);

    // Newline accounting: identifiers at the end of every line must not shift
    // the following lines (the historical `++i` after the ident loop skipped
    // '\n' and desynchronised every later reference).
    std::string drift;
    for (int i = 0; i < 50; ++i) drift += "int v" + std::to_string(i) + " = foo;\n";
    WorkspaceSymbolIndex driftIndex(pool);
    driftIndex.updateFile(fs::path("drift.cpp"), drift, LanguageId::Cpp);
    const std::vector<SymbolRecord> driftReferences = driftIndex.findReferences("foo");
    REQUIRE(driftReferences.size() == 50);
    for (std::size_t i = 0; i < driftReferences.size(); ++i) {
        const auto [expectedLine, expectedColumn] = PositionOf(drift, "foo", i);
        CHECK(driftReferences[i].range.start.line == expectedLine);
        CHECK(driftReferences[i].range.start.column == expectedColumn);
    }
}

TEST_CASE("Lua qualified methods resolve definitions and references", "[intel][index][lua]") {
    ThreadPool pool(2, "intel-index-lua");
    WorkspaceSymbolIndex index(pool);
    const std::string text =
        "local Game = {}\n"
        "function Game:start(level)\n"
        "    self.level = level\n"
        "    return self.level\n"
        "end\n"
        "\n"
        "Game:start(3)\n";
    index.updateFile(fs::path("game.lua"), text, LanguageId::Lua);
    const std::vector<SymbolRecord> method = index.findDefinitions("Game:start");
    REQUIRE_FALSE(method.empty());
    CHECK(method.front().name == "start");
    CHECK(method.front().container == "Game");
    CHECK_FALSE(index.findDefinitions("start").empty());

    const std::vector<SymbolRecord> startReferences = index.findReferences("start");
    bool sawQualifiedCall = false;
    for (const SymbolRecord& record : startReferences) {
        if (record.qualifier == "Game") sawQualifiedCall = true;
    }
    CHECK(sawQualifiedCall);

    const std::vector<SymbolRecord> levelReferences = index.findReferences("level");
    REQUIRE_FALSE(levelReferences.empty());
    bool sawFieldWrite = false;
    for (const SymbolRecord& record : levelReferences) {
        if (record.writeAccess && record.qualifier == "self") sawFieldWrite = true;
    }
    CHECK(sawFieldWrite);
}

TEST_CASE("dependency resolver scanForDocument resolves includes, imports and Lua modules",
          "[intel][index][deps]") {
    FixtureDir fixtureDir("npide_index_deps");
    REQUIRE_FALSE(fixtureDir.path().empty());
    REQUIRE(npide::test::TempDir::writeFile(fixtureDir.join("local.hpp"), "#pragma once\n"));
    REQUIRE(npide::test::TempDir::writeFile(fixtureDir.join("utils").append("helpers.py"), "value = 1\n"));
    REQUIRE(npide::test::TempDir::writeFile(fixtureDir.join("mod.lua"), "return {}\n"));

    ContextDependencyResolver resolver;
    ProjectInfo project;
    project.found = true;
    project.root = fixtureDir.path();
    project.startDirectory = fixtureDir.path();
    resolver.setProjectInfo(project);

    CHECK(fs::is_regular_file(fixtureDir.join("local.hpp")));
    IncludeReference localReference;
    localReference.text = "local.hpp";
    const std::optional<fs::path> directResolve =
        resolver.resolveInclude(localReference, fixtureDir.join("main.cpp"));
    INFO("direct resolve: " << (directResolve ? path::PathToUtf8(*directResolve) : std::string("<none>")));
    for (const fs::path& directory : resolver.includeDirectoriesFor(fixtureDir.join("main.cpp"))) {
        INFO("include dir: " << path::PathToUtf8(directory));
    }
    CHECK(directResolve.has_value());
    const auto scanCpp = resolver.scanForDocument(fixtureDir.join("main.cpp"), LanguageId::Cpp,
                                                  "#include \"local.hpp\"\n#include <vector>\n");
    CHECK(scanCpp.includes.size() == 2);
    CHECK(scanCpp.includes[0].text == "local.hpp");
    CHECK(scanCpp.includes[1].systemInclude);
    CHECK(scanCpp.context.projectRoot == fixtureDir.path());
    bool resolvedLocal = false;
    for (const DependencyEdge& edge : scanCpp.edges) {
        if (edge.text != "local.hpp") continue;
        CHECK_FALSE(edge.resolved.empty());
        if (!edge.resolved.empty()) CHECK(edge.resolved.filename() == "local.hpp");
        CHECK(edge.weight > 0.0);
        resolvedLocal = true;
    }
    CHECK(resolvedLocal);
    CHECK_FALSE(scanCpp.dependencyFiles.empty());
    CHECK_FALSE(resolver.preferredFilesFor(scanCpp).empty());

    const auto scanPython = resolver.scanForDocument(
        fixtureDir.join("app.py"), LanguageId::Python, "import os\nfrom utils.helpers import value\n");
    CHECK(scanPython.imports.size() == 2);
    bool resolvedHelper = false;
    for (const fs::path& file : scanPython.dependencyFiles) {
        if (file.filename() == "helpers.py") resolvedHelper = true;
    }
    CHECK(resolvedHelper);

    const auto scanLua =
        resolver.scanForDocument(fixtureDir.join("main.lua"), LanguageId::Lua, "local m = require(\"mod\")\n");
    REQUIRE(scanLua.modules.size() == 1);
    CHECK(scanLua.modules[0].moduleName == "mod");
    bool resolvedModule = false;
    for (const fs::path& file : scanLua.dependencyFiles) {
        if (file.filename() == "mod.lua") resolvedModule = true;
    }
    CHECK(resolvedModule);
}

TEST_CASE("completion scans the full document, skips comments/strings and drops the typed prefix",
          "[intel][index][completion]") {
    CompletionEngine engine;
    const std::string text =
        "int alpha = 1;\n"
        "// int alphaInComment = 2;\n"
        "const char* label = \"alphaInString\";\n"
        "int alp";
    const std::vector<CompletionItem> items = engine.complete(text, LanguageId::Cpp, text.size(), 64);
    REQUIRE_FALSE(items.empty());
    bool hasAlpha = false;
    bool hasCommentWord = false;
    bool hasStringWord = false;
    bool hasTypedPrefix = false;
    for (const CompletionItem& item : items) {
        if (item.label == "alpha") hasAlpha = true;
        if (item.label == "alphaInComment") hasCommentWord = true;
        if (item.label == "alphaInString") hasStringWord = true;
        if (item.label == "alp") hasTypedPrefix = true;
    }
    CHECK(hasAlpha);
    CHECK_FALSE(hasCommentWord);
    CHECK_FALSE(hasStringWord);
    CHECK_FALSE(hasTypedPrefix);

    // Identifiers written *below* the caret are candidates too (full scan).
    const std::string after = "int alp\nint alphaLater = 1;\n";
    const std::vector<CompletionItem> afterItems =
        engine.complete(after, LanguageId::Cpp, std::string_view(after).find("alp") + 3, 64);
    bool hasBelow = false;
    for (const CompletionItem& item : afterItems) {
        if (item.label == "alphaLater") hasBelow = true;
    }
    CHECK(hasBelow);
}

TEST_CASE("declarative-rule languages get engine highlights, outline and folds",
          "[intel][index][engine]") {
    const std::string java =
        "public class Demo {\n"
        "    public static void main(String[] args) {\n"
        "        int value = 1;\n"
        "    }\n"
        "}\n";
    AnalyzerFixture fixture("Demo.java", java, LanguageId::Java, 0, 10);
    const AnalysisResult& result = fixture.analyzer.lastResult();
    INFO("java highlight spans: " << result.highlights.size());
    CHECK_FALSE(result.highlights.empty());
    bool sawKeyword = false;
    for (const StyledSpan& span : result.highlights) {
        if (span.style == StyleId::Keyword) sawKeyword = true;
    }
    CHECK(sawKeyword);

    const std::vector<OutlineNode> outline = fixture.analyzer.outline();
    bool hasDemo = false;
    for (const OutlineNode& node : outline) {
        if (node.label == "Demo") hasDemo = true;
    }
    CHECK(hasDemo);
    CHECK_FALSE(fixture.analyzer.foldRegions().empty());
    const std::optional<FoldRegion> region = fixture.analyzer.foldRegionAt(0);
    REQUIRE(region.has_value());
    CHECK(region->endLine >= region->startLine);
}

TEST_CASE("LspManager covers Python/Go/C#/JS/TS/Shell and reads servers.json",
          "[intel][index][lsp]") {
    CHECK(LspManager::supportsLanguage(LanguageId::Cpp));
    CHECK(LspManager::supportsLanguage(LanguageId::Python));
    CHECK(LspManager::supportsLanguage(LanguageId::Go));
    CHECK(LspManager::supportsLanguage(LanguageId::CSharp));
    CHECK(LspManager::supportsLanguage(LanguageId::JavaScript));
    CHECK(LspManager::supportsLanguage(LanguageId::TypeScript));
    CHECK(LspManager::supportsLanguage(LanguageId::Shell));
    CHECK_FALSE(LspManager::supportsLanguage(LanguageId::PlainText));
    CHECK_FALSE(LspManager::installHintFor(LanguageId::Python).empty());
    CHECK_FALSE(LspManager::installHintFor(LanguageId::Go).empty());
    CHECK_FALSE(LspManager::installHintFor(LanguageId::CSharp).empty());
    CHECK_FALSE(LspManager::installHintFor(LanguageId::Shell).empty());
    CHECK(LspManager::installHintFor(LanguageId::PlainText).empty());

    // A user-provided manifest extends the probe list; the executable must still
    // pass the L1/L2 trust policy (the manifest never widens it).
    const fs::path systemCmd = fs::path("C:/Windows/System32/cmd.exe");
    std::error_code error;
    if (!fs::is_regular_file(systemCmd, error)) {
        SUCCEED("no cmd.exe on this host; manifest probe skipped");
        return;
    }
    FixtureDir lspFixture("npide_index_lsp");
    REQUIRE_FALSE(lspFixture.path().empty());
    const std::string manifest =
        "{\n"
        "  \"version\": 1,\n"
        "  \"servers\": [\n"
        "    { \"language\": \"python\", \"command\": \"" +
        path::PathToUtf8(systemCmd) +
        "\", \"args\": [\"--stdio\"], \"source\": \"manifest-test\" }\n"
        "  ]\n"
        "}\n";
    REQUIRE(npide::test::TempDir::writeFile(lspFixture.join("lsp").append("servers.json"), manifest));

    AppPaths paths;
    paths.exeDir = lspFixture.path();
    paths.baseDir = lspFixture.path();
    ThreadPool pool(2, "intel-index-lsp");
    auto bus = std::make_shared<DiagnosticBus>();
    LspManager manager(pool, paths, bus);
    std::atomic<bool> done{false};
    std::vector<DiscoveredLspServer> discovered;
    manager.discoverAsync([&discovered, &done](std::vector<DiscoveredLspServer> servers) {
        discovered = std::move(servers);
        done.store(true);
    });
    npide::test::waitForBackground(20000, [&done]() { return done.load(); });
    REQUIRE(done.load());
    bool sawManifest = false;
    for (const DiscoveredLspServer& server : discovered) {
        if (server.language != LanguageId::Python) continue;
        if (server.source.find("manifest-test") == std::string::npos) continue;
        sawManifest = true;
        CHECK(server.arguments.size() == 1);
        if (!server.arguments.empty()) CHECK(server.arguments.front() == "--stdio");
    }
    INFO("discovered LSP servers: " << discovered.size());
    CHECK(sawManifest);
}

TEST_CASE("Go raw strings keep their colour and Go/C# specials stay accurate",
          "[intel][index][specials]") {
    // Go raw string literal spanning ~300 lines: the viewport inside it must
    // still be painted as a string (the backtick line is off-screen).
    std::string go = "package main\nvar raw = `start\n";
    for (int i = 0; i < 298; ++i) go += "raw line " + std::to_string(i) + "\n";
    go += "end`\nfunc After() {}\n";
    {
        AnalyzerFixture fixture("raw.go", go, LanguageId::Go, 150, 160);
        const std::vector<StyledSpan> spans = fixture.analyzer.lastResult().highlights;
        CHECK_FALSE(spans.empty());
        CHECK(LineHasStyle(spans, 152, StyleId::String));
        fixture.analyzer.setViewport(300, 302);
        fixture.analyzer.analyze(true);
        CHECK(LineHasStyle(fixture.analyzer.lastResult().highlights, 301, StyleId::Keyword));
    }

    ThreadPool pool(2, "intel-index-go");
    WorkspaceSymbolIndex index(pool);
    const std::string goCode =
        "package main\n"
        "type Widget struct {\n"
        "    Name string\n"
        "}\n"
        "func add(a int, b int) int {\n"
        "    total := a + b\n"
        "    return total\n"
        "}\n"
        "var global = 1\n";
    index.updateFile(fs::path("go_demo.go"), goCode, LanguageId::Go);
    const std::vector<SymbolRecord> widget = index.findDefinitions("Widget");
    REQUIRE_FALSE(widget.empty());
    CHECK(widget.front().kind == "struct");
    const std::vector<SymbolRecord> field = index.findDefinitions("Name");
    REQUIRE_FALSE(field.empty());
    CHECK(field.front().kind == "field");
    const std::vector<SymbolRecord> add = index.findDefinitions("add");
    REQUIRE_FALSE(add.empty());
    CHECK(add.front().kind == "function");
    CHECK_FALSE(index.findDefinitions("a").empty());
    CHECK_FALSE(index.findDefinitions("total").empty());
    CHECK_FALSE(index.findDefinitions("global").empty());

    // C# verbatim/interpolated strings: `@$"..."` / `$@"..."` must skip their
    // parentheses instead of splitting the bracket scanner (HL-R7-03).
    const std::string csharp =
        "var a = @$\"x(y\";\n"
        "var b = $@\"p(q\";\n"
        "int value = (1 + 2);\n";
    AnalyzerFixture fixture("brackets.cs", csharp, LanguageId::CSharp, 0, 10);
    const std::size_t stringParen = csharp.find("(y");
    REQUIRE(stringParen != std::string::npos);
    CHECK_FALSE(fixture.analyzer.matchBracket(stringParen).has_value());
    const std::size_t codeParen = csharp.find("(1");
    REQUIRE(codeParen != std::string::npos);
    const std::optional<BracketMatch> match = fixture.analyzer.matchBracket(codeParen);
    REQUIRE(match.has_value());
    CHECK(match->openOffset == codeParen);
    CHECK(match->closeOffset == csharp.find(')'));
}
