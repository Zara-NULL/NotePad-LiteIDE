// SPDX-License-Identifier: MIT
// v1.1.2 T3.1 regression (RAC-34/FUNC-R6-04), core-side source of truth:
// core/LanguageId.cpp is the single extension / special-file-name table. This
// test lives in npide_test_core (which deliberately does not link
// npide_intel); the core <-> intelligence consistency check lives in
// tests/ui/core_language_consistency_test.cpp.
#include <cstdint>
#include <string>
#include <vector>

#include "catch_amalgamated.hpp"
#include "core/LanguageId.hpp"

namespace {

using npide::LanguageFromExtension;
using npide::LanguageFromPath;
using npide::LanguageId;
using npide::ToString;

struct Expectation {
    const char* input;
    LanguageId expected;
};

const std::vector<Expectation>& PathExpectations() {
    static const std::vector<Expectation> expectations = {
        // Headers and C++ implementation suffixes are one language family.
        {"main.h", LanguageId::Cpp},
        {"legacy.hpp", LanguageId::Cpp},
        {"impl.ipp", LanguageId::Cpp},
        {"inline.inl", LanguageId::Cpp},
        {"module.ixx", LanguageId::Cpp},
        {"plain.c", LanguageId::C},
        // Markdown family.
        {"readme.md", LanguageId::Markdown},
        {"docs.markdown", LanguageId::Markdown},
        {"page.mdx", LanguageId::Markdown},
        // JavaScript / TypeScript variants.
        {"app.jsx", LanguageId::JavaScript},
        {"module.mjs", LanguageId::JavaScript},
        {"component.tsx", LanguageId::TypeScript},
        {"module.cts", LanguageId::TypeScript},
        {"module.mts", LanguageId::TypeScript},
        // Configuration / special file names.
        {".luarc.json", LanguageId::Jsonc},
        {"project/.luarc.json", LanguageId::Jsonc},
        {".luacheckrc", LanguageId::Jsonc},
        {"settings.jsonc", LanguageId::Jsonc},
        {"CMakeCache.txt", LanguageId::CMake},
        {"CMakeLists.txt", LanguageId::CMake},
        {"build/CMakeCache.TXT", LanguageId::CMake},
        {".clangd", LanguageId::Yaml},
        {".clang-tidy", LanguageId::Yaml},
        {".clang-format", LanguageId::Yaml},
        // New modern languages.
        {"Program.cs", LanguageId::CSharp},
        {"lib.rs", LanguageId::Rust},
        {"main.go", LanguageId::Go},
        {"tool.psm1", LanguageId::PowerShell},
        {"run.cmd", LanguageId::Batch},
        {"config.yml", LanguageId::Yaml},
        {"Cargo.toml", LanguageId::Toml},
        {"script.py", LanguageId::Python},
        {"mod.lua", LanguageId::Lua},
        // Unknown / no extension.
        {"README", LanguageId::PlainText},
        {"data.zzz", LanguageId::PlainText},
    };
    return expectations;
}

}  // namespace

TEST_CASE("core LanguageFromPath maps every reviewed name to a single language",
          "[core][language][v112]") {
    for (const Expectation& item : PathExpectations()) {
        const LanguageId actual = LanguageFromPath(item.input);
        INFO("path=" << item.input << " actual=" << ToString(actual) << " expected="
                     << ToString(item.expected));
        CHECK(actual == item.expected);
    }
}

TEST_CASE("core LanguageFromExtension is case-insensitive and dot-tolerant",
          "[core][language][v112]") {
    struct ExtensionCase {
        const char* extension;
        LanguageId expected;
    };
    const std::vector<ExtensionCase> cases = {
        {"h", LanguageId::Cpp},     {".H", LanguageId::Cpp},
        {"ipp", LanguageId::Cpp},   {".INL", LanguageId::Cpp},
        {"cs", LanguageId::CSharp}, {".RS", LanguageId::Rust},
        {"mdx", LanguageId::Markdown},
        {"jsx", LanguageId::JavaScript},
        {"cts", LanguageId::TypeScript},
        {"jsonc", LanguageId::Jsonc},
        {"cmake", LanguageId::CMake},
        {"yaml", LanguageId::Yaml},
        {"", LanguageId::PlainText},
    };
    for (const ExtensionCase& item : cases) {
        const LanguageId actual = LanguageFromExtension(item.extension);
        INFO("extension=" << item.extension << " actual=" << ToString(actual));
        CHECK(actual == item.expected);
    }
}

TEST_CASE("core LanguageId string tokens are stable", "[core][language][v112]") {
    CHECK(std::string(ToString(LanguageId::PlainText)) == "plaintext");
    CHECK(std::string(ToString(LanguageId::Cpp)) == "cpp");
    CHECK(std::string(ToString(LanguageId::CSharp)) == "csharp");
    CHECK(std::string(ToString(LanguageId::Jsonc)) == "jsonc");
    CHECK(std::string(ToString(LanguageId::Markdown)) == "markdown");
    CHECK(std::string(ToString(LanguageId::CMake)) == "cmake");
    CHECK(std::string(ToString(LanguageId::PowerShell)) == "powershell");
    CHECK(std::string(ToString(LanguageId::Batch)) == "batch");
    CHECK(std::string(ToString(LanguageId::Yaml)) == "yaml");
    CHECK(std::string(ToString(LanguageId::Toml)) == "toml");
    // Every enum value has a non-empty token.
    for (std::uint8_t index = 0; index < static_cast<std::uint8_t>(LanguageId::Count);
         ++index) {
        const auto id = static_cast<LanguageId>(index);
        INFO("index=" << static_cast<int>(index) << " token=" << ToString(id));
        CHECK(ToString(id) != nullptr);
        CHECK((std::string(ToString(id)) != "plaintext" || id == LanguageId::PlainText));
    }
}
