// SPDX-License-Identifier: MIT
// v1.3.0 八次审查 RAC-56 / BR-61 / HL-R8-02: LanguageFromContent() shebang,
// INI/JSON-array and Makefile sniffing boundaries. Core-only test target
// (npide_test_core) - no intelligence/UI dependency.
#include <string>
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

TEST_CASE("LanguageFromContent matches the shebang interpreter basename (RAC-56)",
          "[core][language][content][v130]") {
    const ContentCase shellCases[] = {
        {"#!/bin/bash\nset -e\n", LanguageId::Shell},
        {"#!/bin/sh\n", LanguageId::Shell},
        {"#!/usr/bin/zsh\n", LanguageId::Shell},
        {"#!/usr/bin/env bash\n", LanguageId::Shell},
        {"#!/usr/bin/env zsh\n", LanguageId::Shell},
        {"#!/usr/bin/env fish\n", LanguageId::Shell},
        {"#!/usr/bin/env -S bash -e\n", LanguageId::Shell},
        // `env -S` keeps the whole command line in one token.
        {"#!/usr/bin/env -S \"bash -e\"\n", LanguageId::Shell},
        {"#!/usr/bin/env VAR=1 bash\n", LanguageId::Shell},
        {"#!/bin/bash -e\n", LanguageId::Shell},
    };
    CHECK_CASES(shellCases);

    const ContentCase pythonCases[] = {
        {"#!/usr/bin/env python3\nprint(1)\n", LanguageId::Python},
        {"#!/usr/bin/python3\n", LanguageId::Python},
        {"#!/usr/local/bin/python3.11 -u\n", LanguageId::Python},
        {"#!/usr/bin/env python\n", LanguageId::Python},
        // The path contains "sh" but the interpreter basename is python3:
        // the old substring scan misclassified this as Shell (HL-R8-02).
        {"#!/usr/local/share/tools/python3\n", LanguageId::Python},
        {"#!/home/user/share/bin/python3\n", LanguageId::Python},
    };
    CHECK_CASES(pythonCases);

    const ContentCase otherCases[] = {
        {"#!/usr/bin/env pwsh\nWrite-Host 1\n", LanguageId::PowerShell},
        {"#!/usr/local/bin/pwsh -NoLogo\n", LanguageId::PowerShell},
        {"#!/usr/bin/env node\nconsole.log(1)\n", LanguageId::JavaScript},
        {"#!/usr/bin/env deno run\n", LanguageId::JavaScript},
        {"#!/usr/bin/env bun\n", LanguageId::JavaScript},
        // Not an exact interpreter name: must stay plain text, not Shell.
        {"#!/usr/bin/env python-sh\n", LanguageId::PlainText},
        {"#!/usr/bin/env nope\n", LanguageId::PlainText},
    };
    CHECK_CASES(otherCases);
}

TEST_CASE("LanguageFromContent does not mistake JSON arrays for INI sections (RAC-56)",
          "[core][language][content][v130]") {
    const ContentCase nonIniCases[] = {
        {"[1,2,3]\n", LanguageId::PlainText},
        {"[1, 2, 3]\n", LanguageId::PlainText},
        {"[\"a\",\"b\"]\n", LanguageId::PlainText},
        {"[true,false]\n", LanguageId::PlainText},
        {"[ ]\n", LanguageId::PlainText},
        {"[]\n", LanguageId::PlainText},
        {"{\"values\":[1,2,3]}\n", LanguageId::PlainText},
    };
    CHECK_CASES(nonIniCases);

    const ContentCase iniCases[] = {
        {"[core]\nname=demo\n", LanguageId::Ini},
        {"[server]\nport=8080\n", LanguageId::Ini},
        {"[.editorconfig]\nindent_style = space\n", LanguageId::Ini},
    };
    CHECK_CASES(iniCases);
}

TEST_CASE("LanguageFromContent requires a real Makefile rule, not key: value (RAC-56)",
          "[core][language][content][v130]") {
    const ContentCase makefileCases[] = {
        {"all: build\nclean:\n\trm -f out\n", LanguageId::Makefile},
        {"CC = gcc\nCFLAGS = -O2\n\nall: $(SRC)\n\t$(CC) -o app $(SRC)\n", LanguageId::Makefile},
        {"## build targets\ninstall:\n\tcp a b\n", LanguageId::Makefile},
        {".PHONY: all\nall:\n\techo build\n", LanguageId::Makefile},
        {"include common.mk\napp:\n\t$(CC) -o app main.c\n", LanguageId::Makefile},
    };
    CHECK_CASES(makefileCases);

    // Plain `key: value` text, HTTP headers and YAML mappings used to be
    // misclassified as Makefile by the old first-line colon heuristic.
    const ContentCase plainCases[] = {
        {"key: value\n", LanguageId::PlainText},
        {"name: demo\nversion: 1.0\n", LanguageId::PlainText},
        {"Content-Type: text/html\nAccept: */*\n", LanguageId::PlainText},
        {"Note: this is just prose, not a rule.\n", LanguageId::PlainText},
        {"title: Hello\n\nBody text follows.\n", LanguageId::PlainText},
        {"\tindented first line\n", LanguageId::PlainText},
        {"\t--no-recipe-without-target\n", LanguageId::PlainText},
        {"https://example.test/path\n", LanguageId::PlainText},
    };
    CHECK_CASES(plainCases);
}

TEST_CASE("LanguageFromContent keeps the legacy XML/HTML/BOM detection",
          "[core][language][content][v130]") {
    const ContentCase cases[] = {
        {"<?xml version=\"1.0\"?>\n<root/>\n", LanguageId::Xml},
        {"<!DOCTYPE html>\n<html></html>\n", LanguageId::Html},
        {"<html><body></body></html>\n", LanguageId::Html},
        {"FROM alpine:3.20\nRUN echo hi\n", LanguageId::Dockerfile},
        {"\xEF\xBB\xBF#!/usr/bin/env python3\nprint(1)\n", LanguageId::Python},
        {"", LanguageId::PlainText},
        {"   \n\t\n", LanguageId::PlainText},
    };
    CHECK_CASES(cases);
}
