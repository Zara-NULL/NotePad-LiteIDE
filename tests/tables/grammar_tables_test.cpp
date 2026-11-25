// SPDX-License-Identifier: MIT
// v1.3.0 (SR-17 / SIZE-R8-01): regression tests for the compressed Tree-sitter
// parse-table pipeline (RAC-51).
//
// This file lives in its own test binary (tests/tables) so the first-use inflate
// latency is measured in a fresh process where no grammar has been loaded yet.
// It proves, for all 17 vendored grammars:
//   * the compressed payload inflates and the grammar parses real source;
//   * the reconstructed tables are the correct ones (valid, error-free ASTs and
//     stable root node types - a corrupted table cannot produce those);
//   * first-use inflation stays inside the 30 ms product budget;
//   * loading is idempotent (a second use never inflates again).
#include "catch_amalgamated.hpp"

#include <cstdint>
#include <string>
#include <vector>

#include "grammar_rt/GrammarTableRuntime.h"
#include "intelligence/TsEngine.hpp"

using namespace npide;

namespace {

struct GrammarCase {
    LanguageId language;
    const char* name;
    const char* sample;
    const char* rootType;
};

// Samples are deliberately small but exercise the lexer + parser tables hard
// enough that a wrong table produces syntax errors or a different root node.
const std::vector<GrammarCase>& grammarCases() {
    static const std::vector<GrammarCase> cases = {
        {LanguageId::Cpp, "cpp", "int main() { return 0; }\n", "translation_unit"},
        {LanguageId::C, "c", "int main(void) { return 0; }\n", "translation_unit"},
        {LanguageId::CSharp, "c-sharp", "class A { int M() { return 1; } }\n", "compilation_unit"},
        {LanguageId::Python, "python", "def f(x):\n    return x + 1\n", "module"},
        {LanguageId::Go, "go", "package main\n\nfunc main() {}\n", "source_file"},
        {LanguageId::Rust, "rust", "fn main() { let x = 1; }\n", "source_file"},
        {LanguageId::Shell, "bash", "echo \"hi\"\n", "program"},
        {LanguageId::JavaScript, "javascript", "const x = 1;\n", "program"},
        {LanguageId::TypeScript, "typescript", "const x: number = 1;\n", "program"},
        {LanguageId::Json, "json", "{\"a\": [1, 2]}\n", "document"},
        {LanguageId::Lua, "lua", "local x = 1\n", "chunk"},
        {LanguageId::Yaml, "yaml", "a: 1\nb:\n  - two\n", "stream"},
        {LanguageId::Toml, "toml", "a = 1\n", "document"},
        {LanguageId::CMake, "cmake", "set(A 1)\n", "source_file"},
        {LanguageId::Markdown, "markdown", "# heading\n\ntext\n", "document"},
        {LanguageId::PowerShell, "powershell", "Write-Host 'hi'\n", "program"},
        {LanguageId::Batch, "batch", "@echo off\n", "program"},
    };
    return cases;
}

#if defined(__SANITIZE_ADDRESS__)
constexpr bool kAddressSanitizerBuild = true;
#else
constexpr bool kAddressSanitizerBuild = false;
#endif

// RAC-51 product budget: first highlight of a grammar (inflate + parse) must stay
// within 30 ms. The AddressSanitizer configuration pays allocator interception on
// the inflate buffer, so it gets an explicit, documented relaxation.
constexpr double kFirstUseBudgetMs = kAddressSanitizerBuild ? 150.0 : 30.0;

double firstUseBudgetMs() { return kFirstUseBudgetMs; }

}  // namespace

TEST_CASE("every vendored grammar inflates its compressed tables and parses correctly",
          "[intel][tables][sr17][rac51]") {
    TsEngine engine;
    std::size_t loaded = 0;
    double worstMs = 0.0;
    std::string worstName;
    for (const GrammarCase& item : grammarCases()) {
        INFO("grammar: " << item.name);
        // Reset first: grammarAvailable() is what triggers the lazy inflate, so
        // the stats read below capture exactly this grammar's first-use cost.
        npide_grammar_tables_reset_stats();
        REQUIRE(TsEngine::grammarAvailable(item.language));

        NpideTableLoadStats stats = {};
        npide_grammar_tables_stats(&stats);
        CHECK(stats.failures == 0);
        INFO("inflate: " << stats.lastMicros / 1000.0 << " ms for "
                         << (stats.lastPayloadBytes / 1024.0) << " KiB from "
                         << (stats.lastBlobBytes / 1024.0) << " KiB");
#if defined(NPIDE_GRAMMAR_TABLES_COMPRESSED)
        CHECK(stats.lastMicros <= static_cast<unsigned long long>(firstUseBudgetMs() * 1000.0));
#endif
        if (stats.attempts > 0) {
            ++loaded;
            const double elapsedMs = static_cast<double>(stats.lastMicros) / 1000.0;
            if (elapsedMs > worstMs) {
                worstMs = elapsedMs;
                worstName = item.name;
            }
        }

        TsTree tree = engine.parse(item.sample, item.language, 30000.0, nullptr);
        REQUIRE(tree.valid());

        const TSNode root = tree.root();
        REQUIRE(!ts_node_is_null(root));
        CHECK(std::string(ts_node_type(root)) == item.rootType);
        // A corrupted parse table produces ERROR/MISSING nodes; valid code must
        // not. This is the strongest available "tables are byte-correct" proof.
        CHECK(ts_node_has_error(root) == false);
        CHECK(ts_node_child_count(root) > 0);
    }
#if defined(NPIDE_GRAMMAR_TABLES_COMPRESSED)
    // v1.4.0 (SR-19): the inflated block is 16-byte aligned, so the manifest table
    // offsets (all multiples of 16) produce naturally aligned table pointers.
    const auto block = reinterpret_cast<std::uintptr_t>(npide_grammar_tables_last_block());
    CHECK(block != 0);
    CHECK(block % 16 == 0);
#endif
    // In a fresh process every grammar above is loaded on its first use when the
    // compressed pipeline is active (a direct-embedded build skips this).
#if defined(NPIDE_GRAMMAR_TABLES_COMPRESSED)
    CHECK(loaded == grammarCases().size());
#else
    WARN("NPIDE_GRAMMAR_COMPRESS=OFF: grammar tables are embedded directly; "
         "lazy-inflate assertions are skipped");
    (void)loaded;
#endif
    WARN("RAC-51: worst first-use inflate " << worstMs << " ms (" << worstName
                                            << "), budget " << firstUseBudgetMs() << " ms");
}

TEST_CASE("inflating grammar tables is idempotent", "[intel][tables][sr17]") {
    TsEngine engine;
    // Second pass: every grammar is already loaded, so no further inflate happens.
    for (const GrammarCase& item : grammarCases()) {
        INFO("grammar: " << item.name);
        npide_grammar_tables_reset_stats();
        TsTree tree = engine.parse(item.sample, item.language, 30000.0, nullptr);
        REQUIRE(tree.valid());
        NpideTableLoadStats stats = {};
        npide_grammar_tables_stats(&stats);
        CHECK(stats.attempts == 0);
        CHECK(stats.failures == 0);
    }
}
