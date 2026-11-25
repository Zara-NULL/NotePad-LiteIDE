// SPDX-License-Identifier: MIT
// v1.4.0 (SR-19 / CORE-R9-02 / RAC-61): concurrency and alignment regression tests
// for the lazily inflated Tree-sitter tables.
//
// This lives in its own test binary (tests/tables_concurrency) with exactly one
// test case, so the very first call for a grammar really happens concurrently:
// eight threads pass a barrier and then request the same (still unloaded) grammar.
// A torn TSLanguage patch, a missing memory barrier or a double-inflate race would
// show up as a mismatched pointer, a failed parse or a wrong inflate count.
#include "catch_amalgamated.hpp"

#include <atomic>
#include <cstdint>
#include <thread>
#include <vector>

#include "grammar_rt/GrammarTableRuntime.h"
#include "intelligence/TsEngine.hpp"

extern "C" {
const TSLanguage *tree_sitter_c_sharp(void);
const TSLanguage *tree_sitter_cpp(void);
const TSLanguage *tree_sitter_python(void);
const TSLanguage *tree_sitter_bash(void);
}

using namespace npide;

namespace {

struct ConcurrentCase {
    const char *name;
    LanguageId language;
    const TSLanguage *(*accessor)(void);
    const char *sample;
    const char *rootType;
};

const std::vector<ConcurrentCase> &cases() {
    static const std::vector<ConcurrentCase> value = {
        {"c-sharp", LanguageId::CSharp, &tree_sitter_c_sharp,
         "class A { int M() { return 1; } }\n", "compilation_unit"},
        {"cpp", LanguageId::Cpp, &tree_sitter_cpp, "int main() { return 0; }\n",
         "translation_unit"},
        {"python", LanguageId::Python, &tree_sitter_python, "def f(x):\n    return x\n",
         "module"},
        {"bash", LanguageId::Shell, &tree_sitter_bash, "echo \"hi\"\n", "program"},
    };
    return value;
}

}  // namespace

TEST_CASE("eight threads racing the first table load observe one consistent language",
          "[intel][tables][sr19][concurrency][rac61]") {
    constexpr int kThreads = 8;
    for (const ConcurrentCase &item : cases()) {
        INFO("grammar: " << item.name);
        npide_grammar_tables_reset_stats();

        std::atomic<int> ready{0};
        std::atomic<bool> go{false};
        std::atomic<int> failures{0};
        std::vector<const TSLanguage *> pointers(kThreads, nullptr);
        std::vector<std::thread> threads;
        threads.reserve(kThreads);
        for (int index = 0; index < kThreads; ++index) {
            threads.emplace_back([&, index]() {
                ++ready;
                while (!go.load(std::memory_order_acquire)) std::this_thread::yield();
                const TSLanguage *language = item.accessor();
                pointers[static_cast<std::size_t>(index)] = language;
                if (language == nullptr) {
                    ++failures;
                    return;
                }
                TsEngine engine;  // per-thread parser state
                TsTree tree = engine.parse(item.sample, item.language, 30000.0, nullptr);
                if (!tree.valid()) {
                    ++failures;
                    return;
                }
                const TSNode root = tree.root();
                if (ts_node_is_null(root) || ts_node_has_error(root) ||
                    std::string(ts_node_type(root)) != item.rootType) {
                    ++failures;
                }
            });
        }
        while (ready.load(std::memory_order_acquire) < kThreads) std::this_thread::yield();
        go.store(true, std::memory_order_release);
        for (std::thread &thread : threads) thread.join();

        CHECK(failures.load() == 0);
        REQUIRE(pointers.front() != nullptr);
        for (const TSLanguage *pointer : pointers) CHECK(pointer == pointers.front());

        // Exactly one thread may inflate; the others must observe READY.
        NpideTableLoadStats stats = {};
        npide_grammar_tables_stats(&stats);
        CHECK(stats.failures == 0);
        CHECK(stats.attempts == 1);

        // The heap block is 16-byte aligned, so every manifest table offset (a
        // multiple of 16) yields an aligned table pointer.
        const auto block = reinterpret_cast<std::uintptr_t>(npide_grammar_tables_last_block());
        CHECK(block != 0);
        CHECK(block % 16 == 0);
    }
}

TEST_CASE("already loaded tables stay consistent under a second concurrent burst",
          "[intel][tables][sr19][concurrency]") {
    constexpr int kThreads = 8;
    const ConcurrentCase &item = cases().front();
    std::atomic<int> ready{0};
    std::atomic<bool> go{false};
    std::atomic<int> failures{0};
    std::vector<std::thread> threads;
    for (int index = 0; index < kThreads; ++index) {
        threads.emplace_back([&]() {
            ++ready;
            while (!go.load(std::memory_order_acquire)) std::this_thread::yield();
            if (item.accessor() == nullptr) ++failures;
        });
    }
    while (ready.load(std::memory_order_acquire) < kThreads) std::this_thread::yield();
    npide_grammar_tables_reset_stats();
    go.store(true, std::memory_order_release);
    for (std::thread &thread : threads) thread.join();
    CHECK(failures.load() == 0);
    NpideTableLoadStats stats = {};
    npide_grammar_tables_stats(&stats);
    CHECK(stats.attempts == 0);  // no re-inflate for an already loaded grammar
    CHECK(stats.failures == 0);
}
