// SPDX-License-Identifier: MIT
// v1.1.2 T3.1 regression (RAC-34/FUNC-R6-04): the core language table and the
// intelligence LanguageRegistry must be a single source of truth. Every special
// file name / extension in the review (including the .luarc.json == Jsonc case)
// has to produce the exact same LanguageId in both layers.
//
// The core-side truth table itself lives in
// tests/unit/core_language_id_test.cpp (npide_test_core); this file is the
// cross-layer consistency check that needs npide_intel (linked by
// npide_test_ui).
#include <array>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "catch_amalgamated.hpp"
#include "core/LanguageId.hpp"
#include "intelligence/LanguageRegistry.hpp"

namespace {

using npide::LanguageId;
using npide::LanguageFromExtension;
using npide::LanguageFromPath;
using npide::LanguageRegistry;
using npide::ToString;

struct PathCase {
    const char* path;
    LanguageId expected;
};

const std::vector<PathCase>& PathCases() {
    static const std::vector<PathCase> cases = {
        {"main.h", LanguageId::Cpp},
        {"impl.ipp", LanguageId::Cpp},
        {"inline.inl", LanguageId::Cpp},
        {"page.mdx", LanguageId::Markdown},
        {"app.jsx", LanguageId::JavaScript},
        {"module.cts", LanguageId::TypeScript},
        {".luarc.json", LanguageId::Jsonc},
        {"CMakeCache.txt", LanguageId::CMake},
        {"CMakeLists.txt", LanguageId::CMake},
        {".clangd", LanguageId::Yaml},
        {".clang-tidy", LanguageId::Yaml},
        {"CMakeCache.TXT", LanguageId::CMake},
        {".LUARC.JSON", LanguageId::Jsonc},
        {"src\\nested\\file.cs", LanguageId::CSharp},
        {"script.rs", LanguageId::Rust},
        {"main.go", LanguageId::Go},
        {"app.tsx", LanguageId::TypeScript},
        {"s.psm1", LanguageId::PowerShell},
        {"data.yml", LanguageId::Yaml},
        {"Cargo.toml", LanguageId::Toml},  // by extension: .toml
        {"unknown.zzz", LanguageId::PlainText},
    };
    return cases;
}

const std::vector<const char*>& ExtensionCases() {
    static const std::vector<const char*> extensions = {
        "h",   "ipp", "inl",  "mdx", "jsx", "cts", "json", "jsonc", "cmake",
        "cs",  "rs",  "go",   "ts",  "tsx", "yml", "yaml", "toml",  "py",
        "lua", "md",  "ps1",  "bat", "c",   "cpp"};
    return extensions;
}

}  // namespace

TEST_CASE("core LanguageId and LanguageRegistry agree on every reviewed path",
          "[ui][language][consistency][v112]") {
    for (const PathCase& item : PathCases()) {
        const LanguageId core = LanguageFromPath(item.path);
        const LanguageId intel = LanguageRegistry::fromPath(item.path);
        INFO("path=" << item.path << " core=" << ToString(core)
                     << " intel=" << ToString(intel));
        CHECK(core == intel);
        CHECK(core == item.expected);
    }
}

TEST_CASE("core LanguageId and LanguageRegistry agree on every extension",
          "[ui][language][consistency][v112]") {
    for (const char* extension : ExtensionCases()) {
        const LanguageId core = LanguageFromExtension(extension);
        const LanguageId intel = LanguageRegistry::fromExtension(extension);
        INFO("extension=" << extension << " core=" << ToString(core)
                          << " intel=" << ToString(intel));
        CHECK(core == intel);
    }
}

TEST_CASE("luarc.json is JSONC in both language layers", "[ui][language][consistency][v112]") {
    CHECK(LanguageFromPath(".luarc.json") == LanguageId::Jsonc);
    CHECK(LanguageRegistry::fromPath(".luarc.json") == LanguageId::Jsonc);
    CHECK(LanguageFromPath("/tmp/project/.luarc.json") == LanguageId::Jsonc);
    CHECK(LanguageRegistry::fromPath("C:\\work\\.luarc.json") == LanguageId::Jsonc);
    // Plain .jsonc stays JSONC in both layers.
    CHECK(LanguageFromPath("settings.jsonc") == LanguageId::Jsonc);
    CHECK(LanguageRegistry::fromPath("settings.jsonc") == LanguageId::Jsonc);
}

TEST_CASE("LanguageRegistry definitions stay aligned with core LanguageId",
          "[ui][language][consistency][v112]") {
    const std::vector<LanguageId> all = LanguageRegistry::all();
    REQUIRE_FALSE(all.empty());
    for (const LanguageId id : all) {
        const npide::LanguageDefinition& definition = LanguageRegistry::get(id);
        INFO("id=" << ToString(id) << " name=" << definition.name
                   << " token=" << definition.token);
        CHECK(definition.id == id);
        CHECK(definition.name != nullptr);
        CHECK(definition.token != nullptr);
        // Plain Text's JSON/config token is "text" while core ToString is
        // "plaintext"; every other language token matches exactly.
        if (id == LanguageId::PlainText) {
            CHECK(std::string(definition.token) == "text");
        } else {
            CHECK(std::string(definition.token) == ToString(id));
        }
        // A synthetic path for this language must never crash the mapper.
        const LanguageId mapped = LanguageFromPath(std::string("sample.") +
                                                   std::string(ToString(id)));
        INFO("mapped=" << ToString(mapped));
        CHECK(mapped == LanguageFromPath(std::string("SAMPLE.") + std::string(ToString(id))));
    }
}
