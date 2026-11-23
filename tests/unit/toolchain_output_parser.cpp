// SPDX-License-Identifier: MIT
// OutputParser: multi-compiler position extraction + encoding decoding.
#include <windows.h>

#include <string>
#include <string_view>
#include <vector>

#include "catch_amalgamated.hpp"
#include "toolchain/OutputParser.hpp"

using npide::BuildDiagnostic;
using npide::OutputParser;
using npide::Severity;
using npide::ToolchainKind;

namespace {

std::vector<BuildDiagnostic> parseOne(std::string_view line,
                                      ToolchainKind compiler = ToolchainKind::Unknown) {
    OutputParser parser(compiler);
    return parser.parseLine(line);
}

std::string encodeAnsi(std::wstring_view wide) {
    if (wide.empty()) {
        return std::string();
    }
    const int length = WideCharToMultiByte(CP_ACP, 0, wide.data(), static_cast<int>(wide.size()),
                                           nullptr, 0, nullptr, nullptr);
    std::string bytes(static_cast<std::size_t>(length > 0 ? length : 0), '\0');
    if (length > 0) {
        WideCharToMultiByte(CP_ACP, 0, wide.data(), static_cast<int>(wide.size()), bytes.data(),
                            length, nullptr, nullptr);
    }
    return bytes;
}

std::string toUtf8(std::wstring_view wide) {
    if (wide.empty()) {
        return std::string();
    }
    const int length = WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()),
                                           nullptr, 0, nullptr, nullptr);
    std::string bytes(static_cast<std::size_t>(length > 0 ? length : 0), '\0');
    if (length > 0) {
        WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), bytes.data(),
                            length, nullptr, nullptr);
    }
    return bytes;
}

std::wstring widen(std::string_view text) {
    if (text.empty()) {
        return std::wstring();
    }
    const int length = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()),
                                           nullptr, 0);
    std::wstring wide(static_cast<std::size_t>(length > 0 ? length : 0), L'\0');
    if (length > 0) {
        MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), wide.data(),
                            length);
    }
    return wide;
}

}  // namespace

TEST_CASE("OutputParser parses MSVC file(line,col) diagnostics", "[toolchain][parser]") {
    const std::string line =
        "C:\\work dir\\src\\main.cpp(12,5): error C2065: 'x': undeclared identifier";
    const std::vector<BuildDiagnostic> diagnostics = parseOne(line, ToolchainKind::Msvc);
    REQUIRE(diagnostics.size() == 1);
    const BuildDiagnostic& diagnostic = diagnostics.front();
    CHECK(diagnostic.file == "C:\\work dir\\src\\main.cpp");
    CHECK(diagnostic.line == 12);
    CHECK(diagnostic.column == 5);
    CHECK(diagnostic.severity == Severity::Error);
    CHECK(diagnostic.code == "C2065");
    CHECK(diagnostic.message == "'x': undeclared identifier");
    CHECK(diagnostic.compiler == ToolchainKind::Msvc);

    const std::vector<BuildDiagnostic> warningOnly =
        parseOne("x.cpp(7): warning C4996: 'strcpy': deprecated", ToolchainKind::Msvc);
    REQUIRE(warningOnly.size() == 1);
    CHECK(warningOnly.front().line == 7);
    CHECK(warningOnly.front().column == 0);
    CHECK(warningOnly.front().severity == Severity::Warning);
    CHECK(warningOnly.front().code == "C4996");

    const std::vector<BuildDiagnostic> fatal =
        parseOne("fatal error C1083: Cannot open include file: 'vector': No such file",
                 ToolchainKind::Msvc);
    REQUIRE(fatal.size() == 1);
    CHECK(fatal.front().severity == Severity::Error);
    CHECK(fatal.front().code == "C1083");
    CHECK(fatal.front().file.empty());
    CHECK(fatal.front().line == 0);

    const std::vector<BuildDiagnostic> linker =
        parseOne("LINK : fatal error LNK1104: cannot open file 'a.obj'", ToolchainKind::Msvc);
    REQUIRE(linker.size() == 1);
    CHECK(linker.front().file == "LINK");
    CHECK(linker.front().code == "LNK1104");
    CHECK(linker.front().severity == Severity::Error);
}

TEST_CASE("OutputParser parses GCC and Clang diagnostics with 1-based positions",
          "[toolchain][parser]") {
    const std::vector<BuildDiagnostic> gcc =
        parseOne("src/main.cpp:10:5: error: 'x' was not declared in this scope",
                 ToolchainKind::Gcc);
    REQUIRE(gcc.size() == 1);
    CHECK(gcc.front().file == "src/main.cpp");
    CHECK(gcc.front().line == 10);
    CHECK(gcc.front().column == 5);
    CHECK(gcc.front().severity == Severity::Error);

    const std::vector<BuildDiagnostic> gccNoColumn =
        parseOne("a.c:3: error: expected ';' before '}' token", ToolchainKind::Gcc);
    REQUIRE(gccNoColumn.size() == 1);
    CHECK(gccNoColumn.front().file == "a.c");
    CHECK(gccNoColumn.front().line == 3);
    CHECK(gccNoColumn.front().column == 0);

    const std::vector<BuildDiagnostic> clangWarning = parseOne(
        "t.cpp:1:2: warning: unused variable 'x' [-Wunused-variable]", ToolchainKind::Clang);
    REQUIRE(clangWarning.size() == 1);
    CHECK(clangWarning.front().severity == Severity::Warning);
    CHECK(clangWarning.front().code == "-Wunused-variable");
    CHECK(clangWarning.front().file == "t.cpp");

    const std::vector<BuildDiagnostic> note =
        parseOne("t.cpp:3:1: note: declared here", ToolchainKind::Clang);
    REQUIRE(note.size() == 1);
    CHECK(note.front().severity == Severity::Information);

    const std::vector<BuildDiagnostic> mingw =
        parseOne("C:\\proj\\x.cpp:4:9: error: no matching function", ToolchainKind::MinGw);
    REQUIRE(mingw.size() == 1);
    CHECK(mingw.front().file == "C:\\proj\\x.cpp");
    CHECK(mingw.front().compiler == ToolchainKind::MinGw);
}

TEST_CASE("OutputParser parses CMake diagnostics", "[toolchain][parser]") {
    const std::vector<BuildDiagnostic> error = parseOne(
        "CMake Error at CMakeLists.txt:12 (message):", ToolchainKind::CMake);
    REQUIRE(error.size() == 1);
    CHECK(error.front().file == "CMakeLists.txt");
    CHECK(error.front().line == 12);
    CHECK(error.front().severity == Severity::Error);
    CHECK(error.front().compiler == ToolchainKind::CMake);
    CHECK(error.front().message == "(message):");

    const std::vector<BuildDiagnostic> warning = parseOne(
        "CMake Warning at src/CMakeLists.txt:3 (target_link_libraries):", ToolchainKind::CMake);
    REQUIRE(warning.size() == 1);
    CHECK(warning.front().file == "src/CMakeLists.txt");
    CHECK(warning.front().line == 3);
    CHECK(warning.front().severity == Severity::Warning);
}

TEST_CASE("OutputParser keeps UTF-8 Chinese messages intact", "[toolchain][parser][encoding]") {
    const std::string line =
        "D:\\代码\\main.cpp(3,1): error C2143: 语法错误: 缺少“;”(在“}”的前面)";
    const std::vector<BuildDiagnostic> diagnostics = parseOne(line, ToolchainKind::Msvc);
    REQUIRE(diagnostics.size() == 1);
    CHECK(diagnostics.front().file == "D:\\代码\\main.cpp");
    CHECK(diagnostics.front().line == 3);
    CHECK(diagnostics.front().column == 1);
    CHECK(diagnostics.front().message.find("语法错误") != std::string::npos);
}

TEST_CASE("OutputParser decodes GBK/OEM compiler output without mojibake",
          "[toolchain][parser][encoding]") {
    if (GetACP() != 936) {
        WARN("system ANSI code page is not GBK/936; GBK mojibake regression check skipped");
        return;
    }
    const std::wstring wideMessage = L"未声明的标识符: 'x'";
    const std::string ansiBytes = encodeAnsi(wideMessage);
    REQUIRE_FALSE(ansiBytes.empty());
    const std::string decoded = OutputParser::decodeLine(ansiBytes);
    CHECK(decoded == toUtf8(wideMessage));

    const std::string rawLine = "main.cpp(8): error C2065: " + ansiBytes;
    const std::string decodedLine = OutputParser::decodeLine(rawLine);
    const std::vector<BuildDiagnostic> diagnostics = parseOne(decodedLine, ToolchainKind::Msvc);
    REQUIRE(diagnostics.size() == 1);
    CHECK(diagnostics.front().line == 8);
    CHECK(diagnostics.front().file == "main.cpp");
    CHECK(diagnostics.front().message == toUtf8(wideMessage));
}

TEST_CASE("OutputParser decodes BOM prefixed input", "[toolchain][parser][encoding]") {
    const std::wstring wideText = L"中文错误信息";
    const std::string utf16 = toUtf8(wideText);
    REQUIRE_FALSE(utf16.empty());

    std::string utf16leBytes;
    utf16leBytes.push_back(static_cast<char>(0xFF));
    utf16leBytes.push_back(static_cast<char>(0xFE));
    for (const wchar_t unit : widen(utf16)) {
        utf16leBytes.push_back(static_cast<char>(unit & 0xFF));
        utf16leBytes.push_back(static_cast<char>((unit >> 8) & 0xFF));
    }
    CHECK(OutputParser::decodeLine(utf16leBytes) == utf16);

    std::string utf8Bom = "\xEF\xBB\xBFhello";
    CHECK(OutputParser::decodeLine(utf8Bom) == "hello");
}

TEST_CASE("OutputParser ignores non-diagnostic lines", "[toolchain][parser]") {
    CHECK(parseOne("Build succeeded.", ToolchainKind::Msvc).empty());
    CHECK(parseOne("0 Error(s)", ToolchainKind::Msvc).empty());
    CHECK(parseOne("In file included from main.cpp:3:", ToolchainKind::Gcc).empty());
    CHECK(parseOne("    for (int i = 0; i < 10; ++i) {", ToolchainKind::Gcc).empty());
    CHECK(parseOne("-- The CXX compiler identification is MSVC 19.51.36260.0",
                   ToolchainKind::CMake)
              .empty());
}

TEST_CASE("OutputParser parses a whole output blob", "[toolchain][parser]") {
    const std::string blob =
        "Microsoft (R) C/C++ Optimizing Compiler Version 19.51.36260 for x64\r\n"
        "main.cpp\r\n"
        "main.cpp(3,5): error C2065: 'x': undeclared identifier\r\n"
        "main.cpp(9,1): warning C4996: deprecated\r\n"
        "fatal error LNK1104: cannot open file 'x.obj'\r\n";
    OutputParser parser(ToolchainKind::Msvc);
    const std::vector<BuildDiagnostic> diagnostics = parser.parseAll(blob);
    REQUIRE(diagnostics.size() == 3);
    CHECK(diagnostics[0].line == 3);
    CHECK(diagnostics[0].column == 5);
    CHECK(diagnostics[1].severity == Severity::Warning);
    CHECK(diagnostics[2].code == "LNK1104");
}

TEST_CASE("OutputParser recognizes version banners", "[toolchain][parser]") {
    using OutputParser = npide::OutputParser;
    CHECK(OutputParser::looksLikeVersionBanner(
        "Microsoft (R) C/C++ Optimizing Compiler Version 19.51.36260 for x64"));
    CHECK(OutputParser::looksLikeVersionBanner("cmake version 4.3.1-msvc1"));
    CHECK(OutputParser::looksLikeVersionBanner(
        "Lua 5.4.6  Copyright (C) 1994-2023 Lua.org, PUC-Rio"));
    CHECK(OutputParser::looksLikeVersionBanner("gcc version 13.2.0 (mingw-w64)"));
    CHECK_FALSE(OutputParser::looksLikeVersionBanner("main.cpp(3): error C2065: 'x'"));
    CHECK_FALSE(OutputParser::looksLikeVersionBanner("Build succeeded."));
}
