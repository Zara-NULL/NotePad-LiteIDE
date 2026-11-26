// SPDX-License-Identifier: MIT
// v1.4.0 九次审查 RAC-63 / BR-72 / BR-78: extension-less TOML (`[package]`)
// sniffing and a tightened Dockerfile detector. Core-only target
// (npide_test_core) - no intelligence/UI dependency.
#include <string_view>

#include "catch_amalgamated.hpp"
#include "core/LanguageId.hpp"

namespace {

using npide::LanguageFromContent;
using npide::LanguageId;
using npide::ToString;

struct ContentCase {
    std::string_view prefix;
    LanguageId expected;
};

void CheckCases(const ContentCase* cases, std::size_t count) {
    for (std::size_t i = 0; i < count; ++i) {
        const ContentCase& item = cases[i];
        const LanguageId actual = LanguageFromContent(item.prefix);
        INFO("prefix=[" << item.prefix << "] actual=" << ToString(actual)
                        << " expected=" << ToString(item.expected));
        CHECK(actual == item.expected);
    }
}

#define CHECK_CASES(array) CheckCases((array), sizeof(array) / sizeof((array)[0]))

}  // namespace

TEST_CASE("extension-less TOML fragments are detected as Toml (RAC-63)",
          "[core][language][content][toml][v140]") {
    const ContentCase tomlCases[] = {
        {"[package]\nname = \"demo\"\nversion = \"0.1.0\"\n", LanguageId::Toml},
        {"[package]\nname = 'demo'\n", LanguageId::Toml},
        {"[package]\n", LanguageId::Toml},
        {"[dependencies]\nserde = \"1.0\"\n", LanguageId::Toml},
        {"[[features]]\nname = \"highlighting\"\n", LanguageId::Toml},
        // A strictly validated array-of-tables header is uniquely TOML.
        {"[[features]]\n", LanguageId::Toml},
        {"[compiler.msvc]\npath = \"C:/VS\"\n", LanguageId::Toml},
        {"[tool.black]\nline-length = 100\n", LanguageId::Toml},
    };
    CHECK_CASES(tomlCases);

    // Cargo-style detection must not hijack the legacy INI classification:
    // a bare section + unquoted values stays INI.
    const ContentCase iniCases[] = {
        {"[core]\nname=demo\n", LanguageId::Ini},
        {"[server]\nport=8080\n", LanguageId::Ini},
        {"[.editorconfig]\nindent_style = space\n", LanguageId::Ini},
    };
    CHECK_CASES(iniCases);

    // JSON arrays / plain text must stay plain text.
    const ContentCase plainCases[] = {
        {"[1,2,3]\n", LanguageId::PlainText},
        {"[1, 2, 3]\n", LanguageId::PlainText},
        {"[\"a\",\"b\"]\n", LanguageId::PlainText},
        {"{\"values\":[1,2,3]}\n", LanguageId::PlainText},
    };
    CHECK_CASES(plainCases);
}

TEST_CASE("Dockerfile sniffing requires a real FROM plus an instruction (BR-78)",
          "[core][language][content][dockerfile][v140]") {
    const ContentCase dockerfileCases[] = {
        {"FROM alpine:3.20\nRUN echo hi\n", LanguageId::Dockerfile},
        {"FROM alpine:3.20\nCOPY . /app\n", LanguageId::Dockerfile},
        {"# note\nFROM alpine:3.20\nRUN echo hi\n", LanguageId::Dockerfile},
        {"ARG BASE=alpine\nFROM ${BASE}:3.20\nRUN echo hi\n", LanguageId::Dockerfile},
        {"FROM mcr.microsoft.com/dotnet/sdk:8.0 AS build\nRUN dotnet build\n", LanguageId::Dockerfile},
    };
    CHECK_CASES(dockerfileCases);

    // Prose that merely starts with an instruction keyword is not a Dockerfile.
    const ContentCase proseCases[] = {
        {"FROM the beginning of the story\n", LanguageId::PlainText},
        {"FROM the docs, ADD copies files.\n", LanguageId::PlainText},
        {"FROM alpine:3.20\nThis is just prose, not an instruction.\n", LanguageId::PlainText},
        {"ADD more text to the document.\n", LanguageId::PlainText},
        {"RUN the tests before shipping\n", LanguageId::PlainText},
        {"FROM alpine:3.20\n", LanguageId::PlainText},  // no instruction follows
        {"RUN echo hi\nFROM alpine\n", LanguageId::PlainText},  // FROM must be first
    };
    CHECK_CASES(proseCases);
}

// ---------------------------------------------------------------------------
// TOML-R10-02 / BR-81 / RAC-80: a lone `key = "value"` without a `[section]`
// must not hijack extension-less Dockerfile / Makefile / Shell content.
// ---------------------------------------------------------------------------
TEST_CASE("a section-less key = value line never hijacks Dockerfile/Make/Shell (BR-81)",
          "[core][language][content][toml][r10]") {
    // Conservative: no `[section]` => not TOML. `title = "demo"` used to be
    // classified as TOML by the old `|| sawTomlValue` fallback.
    const ContentCase plainCases[] = {
        {"title = \"demo\"\n", LanguageId::PlainText},
        {"ENV A=\"1\"\n", LanguageId::PlainText},           // Dockerfile ENV shape
        {"ENV A=\"1\"\nRUN echo hi\n", LanguageId::PlainText},  // still no FROM
        {"FLAGS = \"x\"\n", LanguageId::PlainText},          // Makefile variable shape
        {"FOO=\"bar\"\n", LanguageId::PlainText},            // Shell assignment shape
        {"[[ -f x ]]\n", LanguageId::PlainText},             // shell test, not a header
        {"if [ -f x ]; then\n  FOO=\"bar\"\nfi\n", LanguageId::PlainText},
        {"[1,2,3]\n", LanguageId::PlainText},
        {"[a, b]\n", LanguageId::PlainText},
    };
    CHECK_CASES(plainCases);

    // The same value line inside a real TOML section is still TOML.
    const ContentCase tomlCases[] = {
        {"title = \"demo\"\n[package]\nname = \"demo\"\n", LanguageId::Toml},
        {"[package]\ntitle = \"demo\"\n", LanguageId::Toml},
    };
    CHECK_CASES(tomlCases);

    // Real Dockerfile / Makefile content keeps its classification. Note that a
    // `FROM` may legally be preceded only by ARG/comments/parser directives, so
    // `ENV ...` before `FROM` is NOT a valid Dockerfile (it stays PlainText).
    const ContentCase dockerfileCases[] = {
        {"FROM alpine:3.20\nENV A=\"1\"\nRUN echo hi\n", LanguageId::Dockerfile},
        {"ARG BASE=alpine\nFROM ${BASE}:3.20\nENV A=\"1\"\nRUN echo hi\n",
         LanguageId::Dockerfile},
    };
    CHECK_CASES(dockerfileCases);
    const ContentCase makefileCases[] = {
        {"FLAGS = \"x\"\nall:\n\techo build\n", LanguageId::Makefile},
    };
    CHECK_CASES(makefileCases);
}

// ---------------------------------------------------------------------------
// TOML-R11-01 / BR-99 / RAC-89: an array-of-tables header needs the mirrored
// closing `]]`, and a JSON 2-D string array (`[["a", "b"]]`) is data, not TOML.
// v1.4.1 accepted both because it only stripped one trailing bracket.
// ---------------------------------------------------------------------------
TEST_CASE("array-of-table headers need symmetric ]] and JSON arrays are not TOML (BR-99)",
          "[core][language][content][toml][r11]") {
    // Legal array-of-tables headers keep classifying as TOML.
    const ContentCase tomlCases[] = {
        {"[[features]]\n", LanguageId::Toml},
        {"[[dependencies]]\nname = \"serde\"\n", LanguageId::Toml},
        {"[[tool.poetry]]\n", LanguageId::Toml},
        {"[[features]]\nname = \"highlighting\"\n", LanguageId::Toml},
        {"[package]\n[[dependencies]]\n", LanguageId::Toml},
    };
    CHECK_CASES(tomlCases);

    // Unbalanced `[[...]` must never be TOML. (The legacy INI heuristic still
    // reads it as an INI section, so only the TOML exclusion is asserted here.)
    CHECK(LanguageFromContent("[[abc]\n") != LanguageId::Toml);
    CHECK(LanguageFromContent("[[abc]") != LanguageId::Toml);
    CHECK(LanguageFromContent("[[abc]\nname = \"x\"\n") != LanguageId::Toml);

    // Quoted + comma separated lists are JSON 2-D arrays, not TOML headers.
    const ContentCase plainCases[] = {
        {"[[\"a\", \"b\"]]\n", LanguageId::PlainText},
        {"[[\"a\",\"b\"]]\n", LanguageId::PlainText},
        {"[[\"a\", \"b\"]]", LanguageId::PlainText},
    };
    CHECK_CASES(plainCases);
}

// ---------------------------------------------------------------------------
// TOML-R12-01 / BR-104 / RAC-95: the table-header validator is now quote-aware.
// A dot inside a quoted key must not split that key, an unquoted comma marks a
// JSON array (1-D or 2-D), and a bare single quote character (`["]` / `[']`) is
// not a complete quoted key. Extension-less content still needs a real section
// plus a TOML value (or an array-of-tables header) to classify as TOML, so a
// header that is itself also a legal JSON array (`["a.b"]` alone) stays
// conservative - the same policy that protects JSON files today.
// ---------------------------------------------------------------------------
TEST_CASE("quoted dotted table headers are TOML and JSON string arrays are not (RAC-95)",
          "[core][language][content][toml][r12]") {
    // Legal headers that the v1.4.2 dot-splitting logic rejected.
    const ContentCase tomlCases[] = {
        {"[[\"a.b\"]]\n", LanguageId::Toml},  // 2-D header, dotted quoted key
        {"[[\"a.b\"]]\nname = \"demo\"\n", LanguageId::Toml},
        {"[\"a.b\"]\ntitle = \"demo\"\n", LanguageId::Toml},  // 1-D dotted quoted key
        {"['c.d'.e]\ntitle = 'demo'\n", LanguageId::Toml},    // literal quoted + bare segment
        {"[\"a.b\".\"c.d\"]\ntitle = \"demo\"\n", LanguageId::Toml},
        {"[\"a\\\"b\"]\ntitle = \"demo\"\n", LanguageId::Toml},  // escaped quote inside key
        {"[a.b.c]\ntitle = \"demo\"\n", LanguageId::Toml},       // plain dotted key untouched
        {"[[table]]\n", LanguageId::Toml},
        {"[[tool.features]]\n", LanguageId::Toml},
    };
    CHECK_CASES(tomlCases);

    // JSON arrays, malformed / empty quoted keys and empty segments stay non-TOML.
    const ContentCase plainCases[] = {
        {"[\"a\", \"b\"]\n", LanguageId::PlainText},    // 1-D JSON string array
        {"[\"a\",\"b\"]\n", LanguageId::PlainText},
        {"[[\"a\", \"b\"]]\n", LanguageId::PlainText},  // 2-D JSON string array
        {"[\"]\n", LanguageId::PlainText},              // single-char quote body
        {"[']\n", LanguageId::PlainText},
        {"[\"a\"b]\n", LanguageId::PlainText},          // malformed quoted key
        {"[\"a.b\"]\n", LanguageId::PlainText},  // header-only is JSON-ambiguous
    };
    CHECK_CASES(plainCases);

    // `[a..b]` is not a TOML header (empty segment); the legacy INI heuristic
    // still claims the bare-section shape, which is fine as long as it is not
    // misreported as TOML.
    CHECK(LanguageFromContent("[a..b]\ntitle = \"demo\"\n") != LanguageId::Toml);
}
