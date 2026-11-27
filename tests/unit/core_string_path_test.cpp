// SPDX-License-Identifier: MIT
// Unit tests for core/StringUtil, core/PathUtil and core/LanguageId.
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <vector>

#include "catch_amalgamated.hpp"
#include "core/Encoding.hpp"
#include "core/LanguageId.hpp"
#include "core/PathUtil.hpp"
#include "core/StringUtil.hpp"
#include "../security/junction_test_support.hpp"  // RAC-108 junctions
#include "sec_test_support.hpp"                 // npide::test::TryCreateDirectoryLink

using namespace npide;

namespace {

std::filesystem::path MakeTempDirectory(const char* prefix) {
    const auto make = [&prefix](const std::filesystem::path& root) -> std::filesystem::path {
        std::error_code error;
        std::filesystem::path directory = root / (std::string("npide-test-") + prefix);
        std::filesystem::remove_all(directory, error);
        error.clear();
        std::filesystem::create_directories(directory, error);
        if (error) {
            return {};
        }
        // Prove writability: sandboxed test runs may restrict some roots.
        std::ofstream probe(directory / "probe.tmp", std::ios::binary | std::ios::trunc);
        if (!probe.good()) {
            std::filesystem::remove_all(directory, error);
            return {};
        }
        probe.close();
        std::filesystem::remove(directory / "probe.tmp", error);
        error.clear();
        return directory;
    };
    std::error_code error;
    const std::filesystem::path current = std::filesystem::current_path(error);
    if (!error) {
        const std::filesystem::path local = make(current);
        if (!local.empty()) {
            return local;
        }
    }
    const std::filesystem::path fallback = std::filesystem::temp_directory_path(error);
    if (error) {
        return {};
    }
    return make(fallback);
}

}  // namespace

TEST_CASE("StringUtil trimming and comparisons", "[core][string]") {
    CHECK(str::TrimLeft("  \t abc ") == "abc ");
    CHECK(str::TrimRight(" abc \r\n") == " abc");
    CHECK(str::Trim(" \v\f abc \t\n") == "abc");
    CHECK(str::TrimCopy("  x ") == "x");
    CHECK(str::Trim("") == "");
    CHECK(str::Trim("   ") == "");

    CHECK(str::StartsWith("PieceTable.cpp", "Piece"));
    CHECK_FALSE(str::StartsWith("PieceTable.cpp", "table"));
    CHECK(str::EndsWith("PieceTable.cpp", ".cpp"));
    CHECK_FALSE(str::EndsWith("PieceTable.cpp", ".hpp"));
    CHECK(str::StartsWithI("PieceTable", "pIeCe"));
    CHECK(str::EndsWithI("Main.CPP", ".cpp"));
    CHECK(str::EqualsI("abc", "ABC"));
    CHECK_FALSE(str::EqualsI("abc", "abd"));
    CHECK_FALSE(str::EqualsI("abc", "abcd"));

    CHECK(str::ToLowerAscii("AbC-\xE4\xB8\xAD") == "abc-\xE4\xB8\xAD");
    CHECK(str::ToUpperAscii("aBc-\xE4\xB8\xAD") == "ABC-\xE4\xB8\xAD");
    CHECK(str::ToLowerAscii('Q') == 'q');
    CHECK(str::ToLowerAscii('q') == 'q');
}

TEST_CASE("StringUtil split, join and replace", "[core][string]") {
    const std::vector<std::string_view> parts = str::Split("a,b,,c", ',');
    REQUIRE(parts.size() == 4);
    CHECK(parts[0] == "a");
    CHECK(parts[1] == "b");
    CHECK(parts[2] == "");
    CHECK(parts[3] == "c");
    CHECK(str::Split("", ',').size() == 1);
    CHECK(str::Split("abc", ',').size() == 1);
    CHECK(str::Join({"a", "b", "c"}, ",") == "a,b,c");
    CHECK(str::Join({}, ",") == "");
    CHECK(str::SplitCopy("x;y", ';').size() == 2);
    CHECK(str::ReplaceAll("a-b-c", "-", "+") == "a+b+c");
    CHECK(str::ReplaceAll("aaa", "aa", "b") == "ba");
    CHECK(str::ReplaceAll("abc", "", "x") == "abc");
    CHECK(str::ContainsI("Hello World", "lo wo"));
    CHECK_FALSE(str::ContainsI("Hello", "xyz"));
    CHECK(str::ContainsI("abc", ""));
}

TEST_CASE("StringUtil formatting and parsing", "[core][string]") {
    CHECK(str::Format("%d-%s", 42, "x") == "42-x");
    CHECK(str::Format("%zu", static_cast<std::size_t>(7)) == "7");
    CHECK(str::FormatSize(0) == "0 B");
    CHECK(str::FormatSize(1023) == "1023 B");
    CHECK(str::FormatSize(1536).find("KB") != std::string::npos);
    CHECK(str::FormatSize(100ull * 1024 * 1024).find("MB") != std::string::npos);
    CHECK(str::FormatDurationMs(0.5).find("ms") != std::string::npos);
    CHECK(str::FormatDurationMs(1500).find("s") != std::string::npos);

    long long value = 0;
    CHECK(str::ParseInt(" -42 ", value));
    CHECK(value == -42);
    CHECK(str::ParseInt("0", value));
    CHECK(value == 0);
    CHECK_FALSE(str::ParseInt("12x", value));
    CHECK_FALSE(str::ParseInt("", value));
    CHECK_FALSE(str::ParseInt("x", value));

    CHECK(str::FuzzyMatch("PieceTable.cpp", "pt", false) >= 0);
    CHECK(str::FuzzyMatch("PieceTable.cpp", "PTC", false) >= 0);
    CHECK(str::FuzzyMatch("abc", "abd", false) == -1);
    CHECK(str::FuzzyMatch("abc", "", false) == 0);
    CHECK(str::ToSingleLine("a\nb\tc\rd") == "a b c d");
}

TEST_CASE("Path normalization and components", "[core][path]") {
    CHECK(path::Normalize("") == "");
    CHECK(path::Normalize("C:\\a\\.\\b\\") == "C:\\a\\b");
    CHECK(path::Normalize("C:/a/b") == "C:\\a\\b");
    CHECK(path::Normalize("C:\\\\a") == "C:\\a");
    CHECK(path::Normalize("C:\\") == "C:\\");
    CHECK(path::Normalize("a\\\\b//c") == "a\\b\\c");
    CHECK(path::Normalize(".") == ".");
    CHECK(path::Normalize("\\a\\b") == "\\a\\b");
    CHECK(path::Normalize("\\\\server\\share\\dir\\") == "\\\\server\\share\\dir");
    CHECK(path::Normalize("a\\..\\b") == "a\\..\\b");

    CHECK(path::IsAbsolute("C:\\x"));
    CHECK(path::IsAbsolute("c:/x"));
    CHECK(path::IsAbsolute("\\\\server\\share"));
    CHECK_FALSE(path::IsAbsolute("x\\y"));
    CHECK_FALSE(path::IsAbsolute("C:"));

    CHECK(path::FileName("C:\\a\\b.txt") == "b.txt");
    CHECK(path::FileName("C:\\a\\") == "");
    CHECK(path::FileName("b.txt") == "b.txt");
    CHECK(path::Stem("a.tar.gz") == "a.tar");
    CHECK(path::Stem(".gitignore") == ".gitignore");
    CHECK(path::Stem("C:\\x\\noext") == "noext");
    CHECK(path::ExtensionLower("A.CPP") == ".cpp");
    CHECK(path::ExtensionLower("a.tar.gz") == ".gz");
    CHECK(path::ExtensionLower(".gitignore") == "");
    CHECK(path::ExtensionLower("noext") == "");

    CHECK(path::Parent("C:\\a\\b") == "C:\\a");
    CHECK(path::Parent("C:\\a") == "C:\\");
    CHECK(path::Parent("C:\\") == "C:\\");
    CHECK(path::Parent("a\\b") == "a");
    CHECK(path::Parent("a") == "");
    CHECK(path::Parent("\\a") == "\\");

    CHECK(path::Join("C:\\a", "b") == "C:\\a\\b");
    CHECK(path::Join("C:\\a\\", "b") == "C:\\a\\b");
    CHECK(path::Join("", "b") == "b");
    CHECK(path::Join("a", "") == "a");
    CHECK(path::Join("C:\\a", "D:\\b") == "D:\\b");

    CHECK(path::IsUnder("C:\\a\\b\\c", "C:\\a"));
    CHECK_FALSE(path::IsUnder("C:\\ab", "C:\\a"));
    CHECK(path::IsUnder("C:\\a", "C:\\a"));
    CHECK_FALSE(path::IsUnder("C:\\a", "C:\\a\\b"));
    CHECK(path::IsSamePath("C:\\A\\B", "c:/a/b"));
    CHECK(path::EqualI("C:\\A", "c:/a"));
    CHECK_FALSE(path::EqualI("C:\\A", "C:\\B"));
}

TEST_CASE("Path long form, URI conversion and validation", "[core][path]") {
    const std::string longPath =
        "C:\\very\\" + std::string(300, 'x') + "\\file.txt";
    const std::string longForm = path::ToLongPath(longPath);
    CHECK(longForm.rfind("\\\\?\\", 0) == 0);
    CHECK(path::FromLongPath(longForm) == path::Normalize(longPath));
    CHECK(path::ToLongPath("C:\\short") == "C:\\short");

    const std::filesystem::path nativePath(Utf8ToWide("C:\\a b\\\xE4\xB8\xAD\xE6\x96\x87.cpp"));
    const std::string uri = path::PathToUri(nativePath);
    CHECK(uri == "file:///C:/a%20b/%E4%B8%AD%E6%96%87.cpp");
    CHECK(path::UriToPath(uri) == "C:\\a b\\\xE4\xB8\xAD\xE6\x96\x87.cpp");
    CHECK(path::PathToUri(std::filesystem::path(L"\\\\server\\share\\x.cpp")) ==
          "file://server/share/x.cpp");
    CHECK(path::UriToPath("file://server/share/x.cpp") == "\\\\server\\share\\x.cpp");
    CHECK(path::UriToPath("file:///C:/plain/y.cpp") == "C:\\plain\\y.cpp");

    CHECK(path::IsReservedDeviceName("CON"));
    CHECK(path::IsReservedDeviceName("con.txt"));
    CHECK(path::IsReservedDeviceName("COM1"));
    CHECK(path::IsReservedDeviceName("lpt9"));
    CHECK(path::IsReservedDeviceName("NUL"));
    CHECK_FALSE(path::IsReservedDeviceName("CONS"));
    CHECK_FALSE(path::IsReservedDeviceName("COM0"));
    CHECK_FALSE(path::IsReservedDeviceName(""));
    CHECK_FALSE(path::IsReservedDeviceName("console"));

    CHECK_FALSE(path::HasInvalidCharacters("C:\\a\\b.txt"));
    CHECK(path::HasInvalidCharacters("C:\\a<b"));
    CHECK(path::HasInvalidCharacters("a|b"));
    CHECK(path::HasInvalidCharacters("a?b"));
    CHECK_FALSE(path::HasInvalidCharacters("a?b", true));
    CHECK_FALSE(path::HasInvalidCharacters("a*b", true));
    CHECK(path::HasInvalidCharacters("C:\\a:b"));
    const std::string withNul("a\0b", 3);
    CHECK(path::HasInvalidCharacters(withNul));
    CHECK_FALSE(path::HasInvalidCharacters("C:\\dir\\file"));
}

TEST_CASE("Path absolute and canonical resolution", "[core][path]") {
    CHECK(path::IsAbsolute(path::Absolute("relative\\file.txt")));
    const std::string absolute = path::Absolute(".");
    CHECK_FALSE(absolute.empty());
    CHECK(path::Absolute("C:\\a\\..\\b") == "C:\\b");
    CHECK(path::AbsolutePath(std::filesystem::path(L"C:\\a\\..\\b")) ==
          std::filesystem::path(L"C:\\b"));

    const std::filesystem::path temp = MakeTempDirectory("path");
    REQUIRE_FALSE(temp.empty());
    const std::filesystem::path file = temp / Utf8ToWide("\xE4\xB8\xAD\xE6\x96\x87.txt");
    {
        std::ofstream stream(file, std::ios::binary);
        stream << "content";
    }
    const std::string canonical = path::CanonicalExisting(WideToUtf8(file.wstring()));
    CHECK(path::IsAbsolute(canonical));
    CHECK(str::EndsWithI(canonical, "\\\xE4\xB8\xAD\xE6\x96\x87.txt"));
    CHECK_FALSE(path::CanonicalExisting(WideToUtf8((temp / L"missing.txt").wstring())).empty());

    std::error_code error;
    std::filesystem::remove_all(temp, error);
}

// v1.4.5 (十四次审查 T1.1 / LIVE-R14-01 / SR-36 / RAC-108): the canonical form
// must backtrack to the LONGEST EXISTING ancestor (so the physical prefix is
// resolved through the handle API BEFORE a not-yet-existing tail is appended),
// and must Fail-Closed (empty) when even the volume root cannot be resolved. The
// old implementation returned the lexical Absolute() path for every missing
// target, which is exactly the junction-escape hole.
TEST_CASE("CanonicalExisting backtracks to the longest existing ancestor", "[core][path][canonical]") {
    const std::filesystem::path temp = MakeTempDirectory("canonical-ancestor");
    REQUIRE_FALSE(temp.empty());
    std::error_code error;
    const std::filesystem::path nested =
        temp / Utf8ToWide("nested/\xE5\xAD\x90\xE7\x9B\xAE\xE5\xBD\x95/deep");
    std::filesystem::create_directories(nested, error);
    REQUIRE_FALSE(error);

    // 1) Existing nested directory: the real physical path is returned.
    const std::string canonicalNested = path::CanonicalExisting(WideToUtf8(nested.wstring()));
    REQUIRE_FALSE(canonicalNested.empty());
    CHECK(path::IsSamePath(canonicalNested, WideToUtf8(nested.wstring())));

    // 2) Missing multi-level tail: appended to the REAL ancestor, never lexical.
    const std::filesystem::path missing = nested / Utf8ToWide("missing/sub/new.txt");
    const std::string canonicalMissing =
        path::CanonicalExisting(WideToUtf8(missing.wstring()));
    REQUIRE_FALSE(canonicalMissing.empty());
    CHECK(path::IsSamePath(canonicalMissing, WideToUtf8(missing.wstring())));
    CHECK(str::EndsWithI(canonicalMissing, "\\missing\\sub\\new.txt"));

    // 3) A directory junction inside the workspace is resolved BEFORE the
    //    missing tail is appended: the canonical form points outside. This is
    //    the assertion AcpWorkspace::ResolveWorkspacePath() relies on.
    const std::filesystem::path outside =
        temp.parent_path() / (temp.filename().wstring() + L"-outside");
    std::filesystem::create_directories(outside, error);
    REQUIRE_FALSE(error);
    const std::filesystem::path link = nested / L"link_out";
    if (npide::test::TryCreateDirectoryEscapeLink(link, outside)) {
        const std::string canonicalLink = path::CanonicalExisting(WideToUtf8(link.wstring()));
        REQUIRE_FALSE(canonicalLink.empty());
        CHECK(path::IsSamePath(canonicalLink, WideToUtf8(outside.wstring())));

        const std::filesystem::path escaped =
            link / Utf8ToWide("new_sub/\xE6\x81\xB6\xE6\x84\x8F.txt");
        const std::string canonicalEscaped =
            path::CanonicalExisting(WideToUtf8(escaped.wstring()));
        REQUIRE_FALSE(canonicalEscaped.empty());
        CHECK(path::IsSamePath(canonicalEscaped,
                               WideToUtf8((outside / Utf8ToWide("new_sub/\xE6\x81\xB6\xE6\x84\x8F.txt"))
                                              .wstring())));
        const std::string canonicalTemp = path::CanonicalExisting(WideToUtf8(temp.wstring()));
        CHECK_FALSE(path::IsUnder(canonicalEscaped, canonicalTemp));
    } else {
        WARN("host cannot create directory links; junction-ancestor case skipped");
    }

    // 4) Fail-Closed: a volume root that does not exist returns an empty string.
    char freeLetter = '\0';
    for (char candidate = 'A'; candidate <= 'Z'; ++candidate) {
        std::error_code existsError;
        const std::string rootPath = std::string(1, candidate) + ":\\";
        if (!std::filesystem::exists(std::filesystem::path(Utf8ToWide(rootPath)),
                                     existsError) ||
            existsError) {
            freeLetter = candidate;
            break;
        }
    }
    if (freeLetter != '\0') {
        const std::string bogus =
            std::string(1, freeLetter) + ":\\npide-r14-missing\\child\\file.txt";
        CHECK(path::CanonicalExisting(bogus).empty());
    } else {
        WARN("every drive letter is in use; Fail-Closed root case skipped");
    }

    std::filesystem::remove_all(outside, error);
    std::filesystem::remove_all(temp, error);
}

TEST_CASE("Language identity from extension and file name", "[core][language]") {
    CHECK(LanguageFromExtension("cpp") == LanguageId::Cpp);
    CHECK(LanguageFromExtension(".CPP") == LanguageId::Cpp);
    CHECK(LanguageFromExtension("C++") == LanguageId::Cpp);
    CHECK(LanguageFromExtension("hpp") == LanguageId::Cpp);
    // v1.1.2 T1.3: the single source of truth maps .h/.H to C++ (matches
    // LanguageRegistry and typical MSVC header usage).
    CHECK(LanguageFromExtension("h") == LanguageId::Cpp);
    CHECK(LanguageFromExtension("H") == LanguageId::Cpp);
    CHECK(LanguageFromExtension("c") == LanguageId::C);
    CHECK(LanguageFromExtension("lua") == LanguageId::Lua);
    CHECK(LanguageFromExtension("json") == LanguageId::Json);
    CHECK(LanguageFromExtension("jsonc") == LanguageId::Jsonc);
    CHECK(LanguageFromExtension("md") == LanguageId::Markdown);
    CHECK(LanguageFromExtension("cmake") == LanguageId::CMake);
    CHECK(LanguageFromExtension("ps1") == LanguageId::PowerShell);
    CHECK(LanguageFromExtension("bat") == LanguageId::Batch);
    CHECK(LanguageFromExtension("rs") == LanguageId::Rust);
    CHECK(LanguageFromExtension("go") == LanguageId::Go);
    CHECK(LanguageFromExtension("cs") == LanguageId::CSharp);
    CHECK(LanguageFromExtension("js") == LanguageId::JavaScript);
    CHECK(LanguageFromExtension("mjs") == LanguageId::JavaScript);
    CHECK(LanguageFromExtension("cjs") == LanguageId::JavaScript);
    CHECK(LanguageFromExtension("ts") == LanguageId::TypeScript);
    CHECK(LanguageFromExtension("tsx") == LanguageId::TypeScript);
    CHECK(LanguageFromExtension("yml") == LanguageId::Yaml);
    CHECK(LanguageFromExtension("toml") == LanguageId::Toml);
    CHECK(LanguageFromExtension("py") == LanguageId::Python);
    CHECK(LanguageFromExtension("unknown-ext") == LanguageId::PlainText);
    CHECK(LanguageFromExtension("") == LanguageId::PlainText);

    CHECK(LanguageFromPath("C:\\proj\\CMakeLists.txt") == LanguageId::CMake);
    CHECK(LanguageFromPath("C:/proj/cmakelists.TXT") == LanguageId::CMake);
    CHECK(LanguageFromPath("C:\\proj\\main.C") == LanguageId::C);
    CHECK(LanguageFromPath("notes.txt") == LanguageId::PlainText);
    CHECK(LanguageFromPath("noextension") == LanguageId::PlainText);
    CHECK(LanguageFromPath(".gitignore") == LanguageId::PlainText);

    CHECK(std::string(ToString(LanguageId::Cpp)) == "cpp");
    CHECK(std::string(ToString(LanguageId::JavaScript)) == "javascript");
    CHECK(std::string(DisplayName(LanguageId::Cpp)) == "C++");
    CHECK(std::string(DisplayName(LanguageId::Jsonc)).find("Comments") != std::string::npos);
    CHECK(LineCommentToken(LanguageId::Cpp) == "//");
    CHECK(LineCommentToken(LanguageId::Lua) == "--");
    CHECK(LineCommentToken(LanguageId::Python) == "#");
    CHECK(LineCommentToken(LanguageId::PlainText).empty());
    CHECK_FALSE(IsCodeLanguage(LanguageId::PlainText));
    CHECK_FALSE(IsCodeLanguage(LanguageId::Markdown));
    CHECK(IsCodeLanguage(LanguageId::Cpp));
    CHECK(IsCodeLanguage(LanguageId::Json));
}
