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
        {"[compiler.msvc]\npath = \"C:/VS\"\n", LanguageId::Toml},
        {"title = \"demo\"\n", LanguageId::Toml},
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
