// SPDX-License-Identifier: MIT
// T2.7 / BR-65 / RAC-58 regression tests: CompletionEngine shares the
// WorkspaceSymbolIndex lexical mask, so identifiers inside comments and string
// literals never become completion candidates. This covers the v1.2.0 bugs:
//   * Lua `--[foo` blanked the rest of the FILE (it looked for `]]`);
//   * Shell got the C-style `//` block/line treatment even though `//` is a
//     path fragment, while a mid-line `#` comment was not masked;
//   * SQL/HTML/XML/INI/Makefile/Dockerfile comments were not recognized;
//   * C# raw/interpolated strings leaked their body.
#include "catch_amalgamated.hpp"

#include <string>
#include <vector>

#include "intelligence/CompletionEngine.hpp"

using namespace npide;

namespace {

std::vector<CompletionItem> CompleteAll(const std::string& text, LanguageId language) {
    CompletionEngine engine;
    return engine.complete(text, language, text.size(), 400);
}

bool HasLabel(const std::vector<CompletionItem>& items, std::string_view label) {
    for (const CompletionItem& item : items) {
        if (item.label == label) return true;
    }
    return false;
}

}  // namespace

TEST_CASE("completion masks Lua --[ line comments without eating the rest of the file",
          "[intel][completion][masking][lua]") {
    const std::string text =
        "local visible_lua = 1\n"
        "--[hidden_lua is a plain line comment\n"
        "local after_comment = 2\n"
        "--[[ hidden_long_lua ]]\n";
    const std::vector<CompletionItem> items = CompleteAll(text, LanguageId::Lua);
    CHECK(HasLabel(items, "visible_lua"));
    // The v1.2.0 scanner looked for `]]` after `--[` and blanked everything to
    // EOF, so after_comment was lost and hidden_lua could still be hinted.
    CHECK_FALSE(HasLabel(items, "hidden_lua"));
    CHECK_FALSE(HasLabel(items, "hidden_long_lua"));
    CHECK(HasLabel(items, "after_comment"));
}

TEST_CASE("completion masks Shell '#' but keeps '//' as code", "[intel][completion][masking][shell]") {
    const std::string text =
        "alpha_value=1\n"
        "# hidden_shell\n"
        "echo //visible_url\n";
    const std::vector<CompletionItem> items = CompleteAll(text, LanguageId::Shell);
    CHECK(HasLabel(items, "alpha_value"));
    CHECK_FALSE(HasLabel(items, "hidden_shell"));
    // `//` is a normal path fragment in shell; the v1.2.0 sanitizer treated it
    // as a C/C++ comment and dropped the rest of the line.
    CHECK(HasLabel(items, "visible_url"));
}

TEST_CASE("completion masks SQL/HTML/XML/INI/Makefile/Dockerfile comments",
          "[intel][completion][masking][languages]") {
    struct Sample {
        LanguageId language;
        const char* text;
        const char* hidden;
        const char* visible;
    };
    const Sample samples[] = {
        {LanguageId::Sql, "visible_sql = 1\n-- hidden_sql\n/* hidden_block */\n", "hidden_sql",
         "visible_sql"},
        {LanguageId::Html, "<div>visible_html</div>\n<!-- hidden_html -->\n", "hidden_html",
         "visible_html"},
        {LanguageId::Xml, "<?xml version=\"1.0\"?>\n<r>visible_xml</r>\n<!-- hidden_xml -->\n",
         "hidden_xml", "visible_xml"},
        {LanguageId::Ini, "visible_ini=1\n; hidden_semicolon\n# hidden_hash\n", "hidden_semicolon",
         "visible_ini"},
        {LanguageId::Makefile, "visible_make=1\n# hidden_make\n", "hidden_make", "visible_make"},
        {LanguageId::Dockerfile, "# hidden_docker\nFROM alpine\nRUN visible_docker\n",
         "hidden_docker", "visible_docker"},
    };
    for (const Sample& sample : samples) {
        INFO("language=" << ToString(sample.language));
        const std::vector<CompletionItem> items = CompleteAll(sample.text, sample.language);
        CHECK_FALSE(HasLabel(items, sample.hidden));
        CHECK(HasLabel(items, sample.visible));
    }
    // INI has two comment leaders: verify the second one separately.
    const std::vector<CompletionItem> ini = CompleteAll("visible_ini=1\n# hidden_hash\n",
                                                        LanguageId::Ini);
    CHECK_FALSE(HasLabel(ini, "hidden_hash"));
}

TEST_CASE("completion masks C# raw/interpolated strings", "[intel][completion][masking][csharp]") {
    const std::string text =
        "var a = \"hidden_plain\";\n"
        "var b = @\"hidden_verbatim\";\n"
        "var c = $\"hidden_interp\";\n"
        "var d = $@\"hidden_dollar_at\";\n"
        "var e = $\"\"\"\n"
        "hidden_raw\n"
        "\"\"\";\n"
        "int visible_csharp = 1;\n";
    const std::vector<CompletionItem> items = CompleteAll(text, LanguageId::CSharp);
    CHECK_FALSE(HasLabel(items, "hidden_plain"));
    CHECK_FALSE(HasLabel(items, "hidden_verbatim"));
    CHECK_FALSE(HasLabel(items, "hidden_interp"));
    CHECK_FALSE(HasLabel(items, "hidden_dollar_at"));
    CHECK_FALSE(HasLabel(items, "hidden_raw"));
    CHECK(HasLabel(items, "visible_csharp"));
}
