// SPDX-License-Identifier: MIT
// T2.7 / BR-65 / RAC-58 regression tests: the workspace symbol index must never
// collect a reference from a comment or a string literal, for all v1.3.0 code
// languages. This covers the v1.2.0 blind spots:
//   * C# `$"""..."""` raw strings were eaten by the `$"` branch (dead code), so
//     the raw-string body leaked into the index;
//   * Lua `--[foo` masked only `--[` and leaked the rest of the line;
//   * Shell/SQL/HTML/XML/INI/Makefile/Dockerfile had no comment traits at all
//     (Shell `#` was only a directive, never a comment; `//` was wrongly masked).
#include "catch_amalgamated.hpp"

#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

#include "core/ThreadPool.hpp"
#include "intelligence/WorkspaceSymbolIndex.hpp"

using namespace npide;

namespace {

namespace fs = std::filesystem;

bool HasReference(const WorkspaceSymbolIndex& index, std::string_view name) {
    return !index.findReferences(std::string(name)).empty();
}

bool HasDefinition(const WorkspaceSymbolIndex& index, std::string_view name) {
    return !index.findDefinitions(std::string(name)).empty();
}

}  // namespace

TEST_CASE("C# raw, interpolated and verbatim strings never leak into the index",
          "[intel][index][masking][csharp]") {
    ThreadPool pool(2, "intel-mask-csharp");
    WorkspaceSymbolIndex index(pool);
    const std::string code =
        "int foo = 0;\n"
        "var s1 = $\"foo\";\n"
        "var s2 = @\"foo\";\n"
        "var s3 = $@\"foo\";\n"
        "var s4 = @$\"foo\";\n"
        "var raw = $\"\"\"\n"
        "foo\n"
        "\"\"\";\n"
        "var raw2 = $$\"\"\"\n"
        "foo\n"
        "\"\"\";\n"
        "int bar = foo;\n";
    index.updateFile(fs::path("mask_strings.cs"), code, LanguageId::CSharp);

    const std::vector<SymbolRecord> references = index.findReferences("foo");
    INFO("foo references: " << references.size());
    for (const SymbolRecord& record : references) {
        INFO("foo hit line " << record.range.start.line);
    }
    // Only the declaration (line 0) and `int bar = foo;` (line 10) are code;
    // none of the five string literals or the two raw-string bodies may leak.
    REQUIRE(references.size() == 2);
    CHECK(references[0].range.start.line == 0);
    CHECK(references[1].range.start.line == 11);
    CHECK(HasDefinition(index, "bar"));
}

TEST_CASE("Lua --[foo is a line comment, --[[...]]/--[=[...]=] stay long comments",
          "[intel][index][masking][lua]") {
    ThreadPool pool(2, "intel-mask-lua");
    WorkspaceSymbolIndex index(pool);
    const std::string code =
        "local alpha = 1\n"
        "--[foo is a plain line comment here\n"
        "local beta = 2\n"
        "--[[ hidden_long_gamma ]]\n"
        "--[=[ hidden_level_delta ]=]\n"
        "print(alpha, beta)\n";
    index.updateFile(fs::path("mask_comments.lua"), code, LanguageId::Lua);

    CHECK(HasDefinition(index, "alpha"));
    CHECK(HasDefinition(index, "beta"));
    CHECK_FALSE(HasReference(index, "foo"));
    CHECK_FALSE(HasReference(index, "hidden_long_gamma"));
    CHECK_FALSE(HasReference(index, "hidden_level_delta"));
    CHECK(HasReference(index, "alpha"));
    CHECK(HasReference(index, "beta"));
}

TEST_CASE("Shell '#' comments are masked while '//' stays code", "[intel][index][masking][shell]") {
    ThreadPool pool(2, "intel-mask-shell");
    WorkspaceSymbolIndex index(pool);
    const std::string code =
        "#!/bin/bash\n"
        "alpha=1\n"
        "# hidden_beta=2\n"
        "echo # hidden_gamma\n"
        "echo //delta\n"
        "echo $alpha\n";
    index.updateFile(fs::path("mask_shell.sh"), code, LanguageId::Shell);

    CHECK(HasDefinition(index, "alpha"));
    CHECK_FALSE(HasReference(index, "hidden_beta"));
    // A mid-line '#' starts a shell comment too (v1.2.0 only treated a leading
    // '#' as a directive and indexed hidden_gamma).
    CHECK_FALSE(HasReference(index, "hidden_gamma"));
    // `//` is NOT a shell comment: delta must stay a real reference.
    CHECK(HasReference(index, "delta"));
    CHECK(HasReference(index, "alpha"));
}

TEST_CASE("SQL, HTML, XML, INI, Makefile and Dockerfile comments are masked",
          "[intel][index][masking][languages]") {
    ThreadPool pool(2, "intel-mask-langs");
    {
        WorkspaceSymbolIndex index(pool);
        const std::string sql =
            "visible_sql = 1\n"
            "-- hidden_forbidden = 2\n"
            "/* hidden_block */\n"
            "SELECT visible_sql;\n";
        index.updateFile(fs::path("mask.sql"), sql, LanguageId::Sql);
        CHECK_FALSE(HasReference(index, "hidden_forbidden"));
        CHECK_FALSE(HasReference(index, "hidden_block"));
        CHECK(HasReference(index, "visible_sql"));
    }
    {
        WorkspaceSymbolIndex index(pool);
        const std::string html = "<!-- hidden_html -->\n<div>visible_html</div>\n";
        index.updateFile(fs::path("mask.html"), html, LanguageId::Html);
        CHECK_FALSE(HasReference(index, "hidden_html"));
        CHECK(HasReference(index, "visible_html"));
    }
    {
        WorkspaceSymbolIndex index(pool);
        const std::string xml = "<?xml version=\"1.0\"?>\n<!-- hidden_xml -->\n<root>visible_xml</root>\n";
        index.updateFile(fs::path("mask.xml"), xml, LanguageId::Xml);
        CHECK_FALSE(HasReference(index, "hidden_xml"));
        CHECK(HasReference(index, "visible_xml"));
    }
    {
        WorkspaceSymbolIndex index(pool);
        const std::string ini =
            "visible_ini = 1\n"
            "; hidden_semicolon = 2\n"
            "# hidden_hash = 3\n";
        index.updateFile(fs::path("mask.ini"), ini, LanguageId::Ini);
        CHECK_FALSE(HasReference(index, "hidden_semicolon"));
        CHECK_FALSE(HasReference(index, "hidden_hash"));
        CHECK(HasReference(index, "visible_ini"));
    }
    {
        WorkspaceSymbolIndex index(pool);
        const std::string makefile =
            "visible_make = 1\n"
            "# hidden_make = 2\n";
        index.updateFile(fs::path("Makefile"), makefile, LanguageId::Makefile);
        CHECK_FALSE(HasReference(index, "hidden_make"));
        CHECK(HasReference(index, "visible_make"));
    }
    {
        WorkspaceSymbolIndex index(pool);
        const std::string dockerfile =
            "# hidden_docker = 1\n"
            "FROM alpine\n"
            "RUN echo visible_docker\n";
        index.updateFile(fs::path("Dockerfile"), dockerfile, LanguageId::Dockerfile);
        CHECK_FALSE(HasReference(index, "hidden_docker"));
        CHECK(HasReference(index, "visible_docker"));
    }
}
