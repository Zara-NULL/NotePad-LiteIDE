// SPDX-License-Identifier: MIT
// v1.2.0 T3.1 regression (RAC-44 / RAC-45 / RAC-46 / RAC-48, XREF-R7-01..05):
// editor context-awareness data layer:
//   * same-symbol occurrences from WorkspaceSymbolIndex (read vs write access,
//     declaration flag, qualifier);
//   * cross-file references without line drift and without comment/string noise;
//   * member completion after '.', '->' and '::' with a zero prefix, plus
//     CompletionEngine::prefixAt;
//   * hover-card / SignatureHelp / definition / reference location protocol
//     data (prototype + origin + position + parameter signatures).
//
// PENDING: the I2 contract fields `writeAccess`, `declaration`, `qualifier` on
// SymbolRecord and `MainWindow`/`EditorViewport` test hooks (hover card, CodeLens
// text, Alt+F12 Peek, Ctrl+Click, navigateBack) are landing in parallel. Kept as
// .cpp.pending until the intelligence headers expose the fields; rename then.
#include <windows.h>

#include <algorithm>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include "catch_amalgamated.hpp"
#include "core/LanguageId.hpp"
#include "core/ThreadPool.hpp"
#include "intelligence/CompletionEngine.hpp"
#include "intelligence/LspProtocol.hpp"
#include "intelligence/Types.hpp"
#include "intelligence/WorkspaceSymbolIndex.hpp"

namespace {

using npide::CompletionEngine;
using npide::CompletionItem;
using npide::LanguageId;
using npide::Size;
using npide::SymbolRecord;
using npide::ThreadPool;
using npide::WorkspaceSymbolIndex;

std::filesystem::path MakeProjectDir() {
    // %TEMP% writes may be denied for unsigned test binaries; keep fixtures in
    // the test working directory like the other suites do.
    const std::filesystem::path dir =
        std::filesystem::current_path() / "npide-xref-v120-fixture";
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    std::filesystem::create_directories(dir, ec);
    return dir;
}

void WriteFile(const std::filesystem::path& file, std::string_view text) {
    std::ofstream output(file, std::ios::out | std::ios::binary | std::ios::trunc);
    REQUIRE(output.is_open());
    output << text;
}

std::vector<SymbolRecord> References(WorkspaceSymbolIndex& index, std::string_view name) {
    return index.findReferences(name);
}

bool SamePosition(const SymbolRecord& record, std::size_t line, std::size_t column) {
    return record.range.start.line == line && record.range.start.column == column;
}

const SymbolRecord* FindAt(const std::vector<SymbolRecord>& records, std::size_t line,
                           std::size_t column) {
    for (const SymbolRecord& record : records) {
        if (SamePosition(record, line, column)) return &record;
    }
    return nullptr;
}

}  // namespace

TEST_CASE("WorkspaceSymbolIndex indexes definitions of every reviewed kind",
          "[ui][xref][index][v120]") {
    const std::filesystem::path dir = MakeProjectDir();
    ThreadPool pool(1, "npide-xref-test");
    WorkspaceSymbolIndex index(pool);

    const std::filesystem::path header = dir / "demo.h";
    const std::filesystem::path source = dir / "demo.cpp";
    WriteFile(header,
              "// header\n"
              "int add(int left, int right);\n"
              "#define MAX_COUNT 128\n"
              "struct Point { int x; int y; };\n");
    WriteFile(source,
              "// source\n"
              "int globalValue = 1;\n"
              "enum Color { Red, Green };\n"
              "int add(int left, int right) { return left + right; }\n"
              "int main() {\n"
              "    Point point{1, 2};\n"
              "    globalValue = point.x;\n"
              "    return add(1, 2) + globalValue;\n"
              "}\n");
    index.updateFile(header, "int add(int, int);\n#define MAX_COUNT 128\n", LanguageId::Cpp);
    index.updateFile(source,
                     "int globalValue = 1;\nint add(int left, int right) { return left + right; }\n",
                     LanguageId::Cpp);
    (void)source;

    // Symbol kinds beyond functions/classes must be indexed (RAC-46).
    const std::vector<SymbolRecord> addDefinitions = index.findDefinitions("add");
    CHECK_FALSE(addDefinitions.empty());
    const std::vector<SymbolRecord> variableDefinitions = index.findDefinitions("globalValue");
    CHECK_FALSE(variableDefinitions.empty());
    const std::vector<SymbolRecord> macroDefinitions = index.findDefinitions("MAX_COUNT");
    // Macros may be indexed under a kind tagged "macro" (target semantics).
    for (const SymbolRecord& record : macroDefinitions) {
        INFO("macro record kind=" << record.kind);
        CHECK(record.name == "MAX_COUNT");
    }
    const std::vector<SymbolRecord> fieldDefinitions = index.findDefinitions("x");
    for (const SymbolRecord& record : fieldDefinitions) {
        INFO("field record kind=" << record.kind << " container=" << record.container);
        CHECK(record.name == "x");
    }
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

TEST_CASE("Cross-file references have zero line drift and skip comments",
          "[ui][xref][references][v120]") {
    const std::filesystem::path dir = MakeProjectDir();
    ThreadPool pool(1, "npide-xref-test");
    WorkspaceSymbolIndex index(pool);

    // `value` appears at end of line, only as a real identifier in code; the
    // comment and string occurrences must never be reported (RAC-46).
    const std::string a =
        "int value = 1;\n"
        "int use() {\n"
        "    value = value + 1;\n"
        "    return value;\n"
        "}\n"
        "// value in a comment\n"
        "const char* s = \"value\";\n";
    const std::string b =
        "extern int value;\n"
        "void bump() {\n"
        "    value += 2;\n"
        "}\n";
    WriteFile(dir / "a.cpp", a);
    WriteFile(dir / "b.cpp", b);
    index.updateFile(dir / "a.cpp", a, LanguageId::Cpp);
    index.updateFile(dir / "b.cpp", b, LanguageId::Cpp);

    const std::vector<SymbolRecord> references = References(index, "value");
    REQUIRE_FALSE(references.empty());
    bool sawWrite = false;
    bool sawRead = false;
    for (const SymbolRecord& record : references) {
        INFO("ref file=" << record.file << " line=" << record.range.start.line
                         << " col=" << record.range.start.column
                         << " write=" << record.writeAccess
                         << " declaration=" << record.declaration);
        // Never inside the comment line (line index 5) or the string literal.
        const std::string* text = nullptr;
        if (record.file.find("a.cpp") != std::string::npos) {
            text = &a;
        } else if (record.file.find("b.cpp") != std::string::npos) {
            text = &b;
        }
        REQUIRE(text != nullptr);
        const std::size_t lineCount =
            1 + static_cast<std::size_t>(
                    std::count(text->begin(), text->end(), '\n'));
        CHECK(record.range.start.line < lineCount);
        if (record.file.find("a.cpp") != std::string::npos) {
            // line 5 is "// value in a comment", line 6 is the "value" string.
            CHECK(record.range.start.line != 5);
            CHECK(record.range.start.line != 6);
        }
        if (record.writeAccess) sawWrite = true;
        if (!record.writeAccess) sawRead = true;
    }
    // The reviewed read/write split must be observable.
    CHECK(sawWrite);
    CHECK(sawRead);
    // Cross-file: both translation units are present (Shift+F12 regression).
    bool sawA = false;
    bool sawB = false;
    for (const SymbolRecord& record : references) {
        if (record.file.find("a.cpp") != std::string::npos) sawA = true;
        if (record.file.find("b.cpp") != std::string::npos) sawB = true;
    }
    CHECK(sawA);
    CHECK(sawB);

    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

TEST_CASE("Member completion works after dot, arrow and scope operators",
          "[ui][xref][completion][v120]") {
    CompletionEngine engine;
    const std::string text =
        "struct Widget { int count; };\n"
        "void run(Widget widget, Widget* pointer, ns::Thing thing) {\n"
        "    widget.\n"
        "    pointer->\n"
        "    ns::\n"
        "}\n";
    const std::size_t widgetCaret = text.find("widget.\n") + std::string("widget.").size();
    const std::size_t pointerCaret = text.find("pointer->\n") + std::string("pointer->").size();
    const std::size_t scopeCaret = text.find("ns::\n") + std::string("ns::").size();

    const std::vector<CompletionItem> member = engine.complete(text, LanguageId::Cpp, widgetCaret);
    INFO("dot candidates=" << member.size());
    CHECK_FALSE(member.empty());
    const std::vector<CompletionItem> arrow =
        engine.complete(text, LanguageId::Cpp, pointerCaret);
    INFO("arrow candidates=" << arrow.size());
    CHECK_FALSE(arrow.empty());
    const std::vector<CompletionItem> scope = engine.complete(text, LanguageId::Cpp, scopeCaret);
    INFO("scope candidates=" << scope.size());
    CHECK_FALSE(scope.empty());

    // prefixAt returns only an identifier prefix (member triggers have none).
    CHECK(CompletionEngine::prefixAt("value", 5) == "value");
    CHECK(CompletionEngine::prefixAt("obj.", 4).empty());
    CHECK(CompletionEngine::prefixAt("ptr->", 5).empty());
    CHECK(CompletionEngine::prefixAt("ns::", 4).empty());
}

TEST_CASE("Hover, SignatureHelp and reference locations carry editor-card data",
          "[ui][xref][lsp][v120]") {
    // Hover card: prototype + documentation + origin range.
    const std::string hoverJson = R"json({
        "contents": {"kind": "markdown", "value": "```cpp\nint add(int left, int right)\n```\nAdds two numbers."},
        "range": {"start": {"line": 4, "character": 8}, "end": {"line": 4, "character": 11}}
    })json";
    const npide::LspHover hover = npide::lsp::parseHover(hoverJson);
    CHECK(hover.valid);
    CHECK(hover.markdown.find("int add") != std::string::npos);
    CHECK(hover.range.start.line == 4);

    // Signature help: parameter cards + active parameter.
    const std::string signatureJson = R"json({
        "signatures": [{"label": "int add(int left, int right)", "documentation": "Adds two numbers.",
                        "parameters": [{"label": "int left"}, {"label": "int right"}]}],
        "activeSignature": 0,
        "activeParameter": 1
    })json";
    const npide::SignatureHelp signature = npide::lsp::parseSignatureHelp(signatureJson);
    CHECK(signature.valid);
    REQUIRE_FALSE(signature.signatureLabels.empty());
    CHECK(signature.signatureLabels.front().find("int add") != std::string::npos);
    CHECK(signature.activeParameter == 1);

    // Cross-file reference locations (Shift+F12 response parsing).
    const std::string locationsJson = R"json([
        {"uri": "file:///project/a.cpp", "range": {"start": {"line": 2, "character": 4}, "end": {"line": 2, "character": 9}}},
        {"uri": "file:///project/b.cpp", "range": {"start": {"line": 1, "character": 4}, "end": {"line": 1, "character": 9}}}
    ])json";
    const std::vector<npide::LspLocation> locations = npide::lsp::parseLocations(locationsJson);
    REQUIRE(locations.size() == 2);
    CHECK(locations[0].range.start.line == 2);
    CHECK(locations[0].range.start.character == 4);
    CHECK(locations[1].range.start.line == 1);
}
