// SPDX-License-Identifier: MIT
// Local completion engine tests: latency, fuzzy ranking, keyword/snippet
// coverage and local+LSP merging (FR-14 / W4.5).
#include "catch_amalgamated.hpp"

#include <chrono>
#include <string>
#include <string_view>
#include <vector>

#include "intelligence/CompletionEngine.hpp"
#include "intel_test_util.hpp"

using namespace npide;

namespace {

std::string makeLargeSource(int targetBytes) {
    std::string text;
    int function = 0;
    while (text.size() < static_cast<std::size_t>(targetBytes)) {
        text += "int calculate_" + std::to_string(function) + "(int input_value) {\n";
        text += "    int intermediate_result = input_value * 3 + " + std::to_string(function) + ";\n";
        text += "    return intermediate_result;\n";
        text += "}\n\n";
        ++function;
    }
    text += "int caller() {\n    calcu";
    return text;
}

}  // namespace

TEST_CASE("prefixAt extracts the identifier before the caret", "[intel][completion]") {
    const std::string text = "int main() { ret }";
    CHECK(CompletionEngine::prefixAt(text, text.find("ret") + 3) == "ret");
    CHECK(CompletionEngine::prefixAt(text, text.find("main") + 4) == "main");
    CHECK(CompletionEngine::prefixAt(text, text.find(" {")).empty());
    CHECK(CompletionEngine::prefixAt(text, 0).empty());
}

TEST_CASE("local completion returns keywords, identifiers and snippets", "[intel][completion]") {
    CompletionEngine engine;
    // T2.4: `foo` is a real identifier earlier in the file; the trailing `fo`
    // is the half-typed word at the caret and must NOT become a candidate.
    const std::string text =
        "class Widget { public: int compute(int value) { return value; } };\nint foo = 1;\nint fo";
    const std::vector<CompletionItem> items =
        engine.complete(text, LanguageId::Cpp, text.size(), 64);
    REQUIRE_FALSE(items.empty());
    bool hasKeywordFor = false;
    bool hasIdentifierFoo = false;
    bool hasHalfTypedPrefix = false;
    bool hasSnippet = false;
    for (const CompletionItem& item : items) {
        if (item.label == "for") hasKeywordFor = true;
        if (item.label == "foo") hasIdentifierFoo = true;
        if (item.label == "fo") hasHalfTypedPrefix = true;
        if (item.isSnippet) hasSnippet = true;
    }
    CHECK(hasKeywordFor);
    CHECK(hasIdentifierFoo);
    CHECK_FALSE(hasHalfTypedPrefix);
    CHECK(hasSnippet);
    for (std::size_t i = 1; i < items.size(); ++i) {
        CHECK(items[i - 1].score >= items[i].score);
    }

    // Lua snippets exist without any LSP server.
    const std::string lua = "local M = {}\nfunction M:run()\n    funct";
    const std::vector<CompletionItem> luaItems = engine.complete(lua, LanguageId::Lua, lua.size(), 64);
    REQUIRE_FALSE(luaItems.empty());
    bool hasLuaSnippet = false;
    for (const CompletionItem& item : luaItems) {
        if (item.isSnippet && item.label == "function") hasLuaSnippet = true;
    }
    CHECK(hasLuaSnippet);
    CHECK(engine.snippets(LanguageId::Cpp).size() >= 3);
}

TEST_CASE("completion on a 200 KB file stays under 30 ms", "[intel][completion][perf]") {
    CompletionEngine engine;
    const std::string text = makeLargeSource(200 * 1024);
    REQUIRE(text.size() >= 200 * 1024);
    const std::size_t caret = text.size();
    // Warm-up run (parser/allocator caches) then measure.
    (void)engine.complete(text, LanguageId::Cpp, caret, 64);
    constexpr int kIterations = 20;
    const auto start = std::chrono::steady_clock::now();
    for (int i = 0; i < kIterations; ++i) {
        const std::vector<CompletionItem> items = engine.complete(text, LanguageId::Cpp, caret, 64);
        CHECK_FALSE(items.empty());
    }
    const double perCall = npide::test::elapsedMs(start, std::chrono::steady_clock::now()) / kIterations;
    INFO("completion per call: " << perCall << " ms");
    CHECK(perCall < npide::test::kCompletionBudgetMs);
}

TEST_CASE("merge de-duplicates local and LSP candidates", "[intel][completion]") {
    std::vector<CompletionItem> local;
    CompletionItem localItem;
    localItem.label = "compute";
    localItem.insertText = "compute";
    localItem.score = 600;
    localItem.source = "local";
    local.push_back(localItem);
    CompletionItem localOnly;
    localOnly.label = "localOnly";
    localOnly.score = 400;
    localOnly.source = "local";
    local.push_back(localOnly);

    std::vector<CompletionItem> lsp;
    CompletionItem lspItem;
    lspItem.label = "compute";
    lspItem.detail = "(int) compute";
    lspItem.kind = CompletionKind::Function;
    lspItem.score = 2000;
    lspItem.source = "lsp";
    lsp.push_back(lspItem);
    CompletionItem lspOnly;
    lspOnly.label = "lspOnly";
    lspOnly.score = 1800;
    lspOnly.source = "lsp";
    lsp.push_back(lspOnly);

    const std::vector<CompletionItem> merged = CompletionEngine::merge(local, lsp, 64);
    REQUIRE(merged.size() == 3);
    CHECK(merged.front().label == "compute");
    CHECK(merged.front().kind == CompletionKind::Function);
    CHECK(merged.front().detail == "(int) compute");
    CHECK(merged.front().score == 2000);
    bool sawLocalOnly = false;
    bool sawLspOnly = false;
    for (const CompletionItem& item : merged) {
        if (item.label == "localOnly") sawLocalOnly = true;
        if (item.label == "lspOnly") sawLspOnly = true;
    }
    CHECK(sawLocalOnly);
    CHECK(sawLspOnly);
}

TEST_CASE("registered snippets become completable", "[intel][completion]") {
    CompletionEngine engine;
    CompletionItem snippet;
    snippet.label = "logInfo";
    snippet.insertText = "log_info(${1:message});";
    snippet.isSnippet = true;
    engine.registerSnippets(LanguageId::Cpp, {snippet});
    const std::string text = "log";
    const std::vector<CompletionItem> items = engine.complete(text, LanguageId::Cpp, text.size(), 64);
    bool found = false;
    for (const CompletionItem& item : items) {
        if (item.label == "logInfo" && item.isSnippet) found = true;
    }
    CHECK(found);
    CHECK(std::string(ToString(CompletionKind::Snippet)) == "snippet");
    CHECK(std::string(ToString(CompletionKind::EnumMember)) == "enumMember");
}
