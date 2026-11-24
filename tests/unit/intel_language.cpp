// SPDX-License-Identifier: MIT
// Language registry + shared style/type helper tests (W3.1 / FR-07).
#include "catch_amalgamated.hpp"

#include <string>

#include "intelligence/LanguageData.hpp"
#include "intelligence/LanguageRegistry.hpp"
#include "intelligence/Types.hpp"

using namespace npide;

TEST_CASE("language registry maps extensions", "[intel][language]") {
    CHECK(LanguageRegistry::fromExtension(".cpp") == LanguageId::Cpp);
    CHECK(LanguageRegistry::fromExtension("cpp") == LanguageId::Cpp);
    CHECK(LanguageRegistry::fromExtension(".hpp") == LanguageId::Cpp);
    CHECK(LanguageRegistry::fromExtension(".c") == LanguageId::C);
    CHECK(LanguageRegistry::fromExtension(".lua") == LanguageId::Lua);
    CHECK(LanguageRegistry::fromExtension(".json") == LanguageId::Json);
    CHECK(LanguageRegistry::fromExtension(".jsonc") == LanguageId::Jsonc);
    CHECK(LanguageRegistry::fromExtension(".md") == LanguageId::Markdown);
    CHECK(LanguageRegistry::fromExtension(".cmake") == LanguageId::CMake);
    CHECK(LanguageRegistry::fromExtension(".ps1") == LanguageId::PowerShell);
    CHECK(LanguageRegistry::fromExtension(".bat") == LanguageId::Batch);
    CHECK(LanguageRegistry::fromExtension(".rs") == LanguageId::Rust);
    CHECK(LanguageRegistry::fromExtension(".unknownext") == LanguageId::PlainText);
    CHECK(LanguageRegistry::fromExtension("") == LanguageId::PlainText);

    CHECK(LanguageRegistry::fromPath("D:/proj/src/main.cpp") == LanguageId::Cpp);
    CHECK(LanguageRegistry::fromPath("D:/proj/CMakeLists.txt") == LanguageId::CMake);
    CHECK(LanguageRegistry::fromPath("D:/proj/scripts/init.lua") == LanguageId::Lua);
    CHECK(LanguageRegistry::fromPath("D:/proj/config.cmake") == LanguageId::CMake);
}

TEST_CASE("language registry grammar availability is token based", "[intel][language]") {
    // The 8 vendored grammars must all be linked into npide_intel.
    CHECK(LanguageRegistry::hasTreeSitter(LanguageId::C));
    CHECK(LanguageRegistry::hasTreeSitter(LanguageId::Cpp));
    CHECK(LanguageRegistry::hasTreeSitter(LanguageId::Lua));
    CHECK(LanguageRegistry::hasTreeSitter(LanguageId::Json));
    CHECK(LanguageRegistry::hasTreeSitter(LanguageId::Jsonc));  // JSON grammar + JSONC scanner
    CHECK(LanguageRegistry::hasTreeSitter(LanguageId::CMake));
    CHECK(LanguageRegistry::hasTreeSitter(LanguageId::Markdown));
    CHECK(LanguageRegistry::hasTreeSitter(LanguageId::PowerShell));
    // v1.2.0: P1 grammars are vendored and default ON.
#if defined(NPIDE_HAS_P1_GRAMMARS)
    CHECK(LanguageRegistry::hasTreeSitter(LanguageId::Rust));
    CHECK(LanguageRegistry::hasTreeSitter(LanguageId::Go));
    CHECK(LanguageRegistry::hasTreeSitter(LanguageId::Python));
    CHECK(LanguageRegistry::hasTreeSitter(LanguageId::CSharp));
    CHECK(LanguageRegistry::hasTreeSitter(LanguageId::JavaScript));
    CHECK(LanguageRegistry::hasTreeSitter(LanguageId::TypeScript));
    CHECK(LanguageRegistry::hasTreeSitter(LanguageId::Yaml));
    CHECK(LanguageRegistry::hasTreeSitter(LanguageId::Toml));
    CHECK(LanguageRegistry::hasTreeSitter(LanguageId::Shell));
    CHECK(LanguageRegistry::grammarToken(LanguageId::Rust) != nullptr);
    CHECK(std::string(LanguageRegistry::grammarToken(LanguageId::CSharp)) == "csharp");
    CHECK(std::string(LanguageRegistry::grammarToken(LanguageId::Shell)) == "bash");
#else
    // P1 grammars are not compiled: availability must not be faked.
    CHECK_FALSE(LanguageRegistry::hasTreeSitter(LanguageId::Rust));
    CHECK_FALSE(LanguageRegistry::hasTreeSitter(LanguageId::Go));
    CHECK(LanguageRegistry::grammarToken(LanguageId::Rust) == nullptr);
#endif
    CHECK_FALSE(LanguageRegistry::hasTreeSitter(LanguageId::PlainText));

    CHECK(LanguageRegistry::get(LanguageId::Cpp).id == LanguageId::Cpp);
    CHECK(std::string(LanguageRegistry::get(LanguageId::Cpp).name) == "C++");
    CHECK(std::string(LanguageRegistry::get(LanguageId::Cpp).token) == "cpp");
    CHECK(LanguageRegistry::get(LanguageId::Jsonc).jsonComments);
    CHECK_FALSE(LanguageRegistry::get(LanguageId::Json).jsonComments);
    CHECK(std::string(LanguageRegistry::grammarToken(LanguageId::Jsonc)) == "json");
#if !defined(NPIDE_HAS_P1_GRAMMARS)
    CHECK(LanguageRegistry::grammarToken(LanguageId::Rust) == nullptr);
#endif
}

TEST_CASE("language registry all() covers every language id", "[intel][language]") {
    const std::vector<LanguageId> languages = LanguageRegistry::all();
    CHECK(languages.size() == static_cast<std::size_t>(LanguageId::Count));
    CHECK(languages.front() == LanguageId::PlainText);
    for (const LanguageId language : languages) {
        CHECK_FALSE(std::string(LanguageRegistry::get(language).name).empty());
        CHECK_FALSE(std::string(LanguageRegistry::get(language).token).empty());
    }
}

TEST_CASE("language keywords are newline separated", "[intel][language]") {
    const std::string cpp = LanguageRegistry::keywordsFor(LanguageId::Cpp);
    CHECK(cpp.find("class") != std::string::npos);
    CHECK(cpp.find('\n') != std::string::npos);
    const std::string lua = LanguageRegistry::keywordsFor(LanguageId::Lua);
    CHECK(lua.find("function") != std::string::npos);
    CHECK(lua.find("end") != std::string::npos);
    CHECK(LanguageRegistry::keywordsFor(LanguageId::PlainText).empty());
    CHECK(langdata::isKeyword(LanguageId::Cpp, "class"));
    CHECK_FALSE(langdata::isKeyword(LanguageId::Lua, "class"));
}

TEST_CASE("style ids round trip through their names", "[intel][language]") {
    CHECK(StyleFromName("keyword") == StyleId::Keyword);
    CHECK(StyleFromName("@keyword") == StyleId::Keyword);
    CHECK(StyleFromName("type.builtin") == StyleId::Type);
    CHECK(StyleFromName("function.call") == StyleId::Function);
    CHECK(StyleFromName("string.escape") == StyleId::String);
    CHECK(StyleFromName("unknown.capture.name") == StyleId::Plain);
    CHECK(std::string(ToString(StyleId::Preprocessor)) == "preprocessor");
    CHECK(std::string(ToString(StyleId::Heading)) == "heading");
}
