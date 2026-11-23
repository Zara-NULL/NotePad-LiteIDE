// SPDX-License-Identifier: MIT
// PathSanitizer / SB-D04 / SB-I03 unittest: invalid names, blacklists,
// sensitive areas, file identity and junction cycle guard.

#include <windows.h>

#include <filesystem>
#include <string>

#include "catch_amalgamated.hpp"
#include "core/PathUtil.hpp"
#include "core/StringUtil.hpp"
#include "sec_test_support.hpp"
#include "security/PathSanitizer.hpp"

using npide::PathSanitizer;
using npide::PathValidation;
using npide::test::PathFromUtf8;
using npide::test::TempDirectory;
using npide::test::WriteTextFile;

TEST_CASE("PathSanitizer rejects malformed external paths", "[security][path]") {
    const auto invalid = [](std::string_view path, const char* label) {
        const PathValidation result = PathSanitizer::validateOpenPath(path);
        INFO("case: " << label << " reason: " << result.reason);
        CHECK_FALSE(result.valid);
        CHECK_FALSE(result.reason.empty());
        CHECK(result.normalized.empty());
    };

    invalid("", "empty");
    invalid("    ", "whitespace only");
    invalid("\t\n", "control whitespace only");
    invalid(std::string("C:\\a\0b.txt", 10), "embedded NUL");
    invalid("C:\\bad\nname.txt", "newline");
    invalid("C:\\bad\tname.txt", "tab");
    invalid("C:\\bad\x01name.txt", "SOH control byte");
    invalid("C:\\a<b.txt", "less-than");
    invalid("C:\\a>b.txt", "greater-than");
    invalid("C:\\a|b.txt", "pipe");
    invalid("C:\\a?b.txt", "question mark");
    invalid("C:\\a*b.txt", "asterisk");
    invalid("C:\\a\"b.txt", "double quote");
    invalid("C:\\work\\file.txt:secret", "alternate data stream");
    invalid("CON", "bare reserved device");
    invalid("C:\\CON", "reserved device");
    invalid("C:\\work\\con.txt", "reserved device with extension");
    invalid("C:\\work\\PRN", "PRN");
    invalid("C:\\work\\aux.log", "AUX");
    invalid("C:\\work\\NUL", "NUL");
    invalid("C:\\work\\COM1.txt", "COM1");
    invalid("C:\\work\\lpt9", "LPT9");
}

TEST_CASE("PathSanitizer accepts and normalizes legitimate paths", "[security][path]") {
    const PathValidation absolute = PathSanitizer::validateOpenPath("C:\\work\\main.cpp");
    REQUIRE(absolute.valid);
    CHECK(absolute.reason.empty());
    CHECK(std::filesystem::path(PathFromUtf8(absolute.normalized)).is_absolute());
    CHECK(absolute.normalized.find("main.cpp") != std::string::npos);

    const PathValidation relative = PathSanitizer::validateOpenPath("src\\main.cpp");
    REQUIRE(relative.valid);
    CHECK(std::filesystem::path(PathFromUtf8(relative.normalized)).is_absolute());

    const PathValidation spaces = PathSanitizer::validateOpenPath("C:\\Program Files\\x y\\a.txt");
    CHECK(spaces.valid);

    // Non-reserved names that merely start with a device-name prefix.
    CHECK(PathSanitizer::validateOpenPath("C:\\work\\console.txt").valid);
    CHECK(PathSanitizer::validateOpenPath("C:\\work\\COM10.txt").valid);
    CHECK(PathSanitizer::validateOpenPath("C:\\work\\nullptr.cpp").valid);
    CHECK(PathSanitizer::validateOpenPath("C:\\work\\auxiliary.log").valid);

    // Extended-length prefix is accepted and normalized.
    const PathValidation extended =
        PathSanitizer::validateOpenPath("\\\\?\\C:\\work\\sub\\main.cpp");
    CHECK(extended.valid);
    CHECK(extended.normalized.find("main.cpp") != std::string::npos);

    // Over-MAX_PATH path: normalized (long-path form may be added).
    std::string longPath = "C:\\long\\";
    for (int i = 0; i < 40; ++i) {
        longPath += "abcdef\\";
    }
    longPath += "file.txt";
    const PathValidation longValidation = PathSanitizer::validateOpenPath(longPath);
    REQUIRE(longValidation.valid);
    CHECK(longValidation.normalized.size() >= longPath.size());
    CHECK(longValidation.normalized.find("file.txt") != std::string::npos);
}

TEST_CASE("PathSanitizer directory blacklist covers SB-I03", "[security][path]") {
    for (const char* name :
         {".git", "node_modules", "target", "build", "dist", ".vs", "__pycache__", ".ssh",
          ".gnupg", ".svn", ".cache"}) {
        INFO("blacklisted: " << name);
        CHECK(PathSanitizer::isBlacklistedDirectory(name));
        CHECK(PathSanitizer::isBlacklistedDirectory(std::string(name) + "\\"));
    }
    CHECK(PathSanitizer::isBlacklistedDirectory("BUILD"));
    CHECK(PathSanitizer::isBlacklistedDirectory(".GIT"));
    CHECK_FALSE(PathSanitizer::isBlacklistedDirectory("src"));
    CHECK_FALSE(PathSanitizer::isBlacklistedDirectory("buildtools"));
    CHECK_FALSE(PathSanitizer::isBlacklistedDirectory(""));
}

TEST_CASE("PathSanitizer flags sensitive user areas", "[security][path]") {
    TempDirectory temp;
    // %TEMP% is a protected probe/index boundary (SB-I02/SB-I03). Any child
    // path of the real system temp directory must be flagged.
    const std::filesystem::path systemTemp = npide::test::SystemTempDirectory();
    if (!systemTemp.empty()) {
        CHECK(npide::IsSensitiveUserArea(systemTemp / L"npide-unrelated-area"));
    }
    CHECK_FALSE(temp.path().empty());

    const std::filesystem::path sshDir = temp.path() / L".ssh";
    std::error_code ec;
    std::filesystem::create_directories(sshDir, ec);
    CHECK(PathSanitizer::isSensitiveDirectory(sshDir));
    CHECK(PathSanitizer::isSensitiveDirectory(PathFromUtf8("C:\\nonexistent\\\\.gnupg")));

    // A path outside every sensitive root is not flagged.
    const std::filesystem::path neutral = PathFromUtf8("C:\\npide-not-a-real-work-area\\project");
    CHECK_FALSE(npide::IsSensitiveUserArea(neutral));
    CHECK_FALSE(PathSanitizer::isSensitiveDirectory(neutral));
}

TEST_CASE("PathSanitizer file identity and cycle guard", "[security][path]") {
    TempDirectory temp;
    const std::filesystem::path file = temp.path() / L"identity.txt";
    REQUIRE(WriteTextFile(file, "identity"));

    const auto first = PathSanitizer::fileIdentity(file);
    const auto second = PathSanitizer::fileIdentity(file);
    REQUIRE(first.has_value());
    REQUIRE(second.has_value());
    CHECK(*first == *second);
    CHECK(first->fileIndex != 0);

    CHECK_FALSE(PathSanitizer::fileIdentity(temp.path() / L"missing.txt").has_value());

    const std::filesystem::path directory = temp.path() / L"cycle";
    std::error_code ec;
    std::filesystem::create_directories(directory, ec);
    REQUIRE(std::filesystem::is_directory(directory));

    PathSanitizer::CycleGuard guard;
    CHECK(guard.visit(directory));
    CHECK_FALSE(guard.visit(directory));  // same file id => cycle detected
    guard.reset();
    CHECK(guard.visit(directory));
    CHECK(guard.visitedCount() == 1);
}

TEST_CASE("PathSanitizer normalizeForTrust is canonical and lower-cased", "[security][path]") {
    TempDirectory temp;
    const std::filesystem::path mixed = temp.path() / L"MiXeDCase";
    std::error_code ec;
    std::filesystem::create_directories(mixed, ec);
    REQUIRE(std::filesystem::is_directory(mixed));

    const std::string normalized = PathSanitizer::normalizeForTrust(mixed);
    REQUIRE_FALSE(normalized.empty());
    CHECK(normalized == npide::str::ToLowerAscii(normalized));
    CHECK(normalized.back() != '\\');
    CHECK(normalized.find("mixedcase") != std::string::npos);

    // Same directory reached through ".." normalizes identically.
    const std::string viaDotDot = PathSanitizer::normalizeForTrust(mixed / L"..");
    CHECK(viaDotDot == PathSanitizer::normalizeForTrust(temp.path()));

    const std::string empty = PathSanitizer::normalizeForTrust(std::filesystem::path());
    CHECK(empty.empty());
}

// v1.0.1 R2.2 / SR-07: Chinese / spaces / Unicode-extended names must survive
// validation, identity probing and trust normalization as UTF-8.
TEST_CASE("PathSanitizer handles Chinese and Unicode paths", "[security][path][utf8]") {
    TempDirectory temp;
    const std::filesystem::path chineseDirectory = temp.path() / L"中文目录 测试";
    std::error_code ec;
    std::filesystem::create_directories(chineseDirectory, ec);
    REQUIRE(std::filesystem::is_directory(chineseDirectory));
    const std::filesystem::path chineseFile = chineseDirectory / L"代码文件.cpp";
    REQUIRE(npide::test::WriteTextFile(chineseFile, "int main() {}"));

    const std::string utf8Path = npide::test::PathToUtf8(chineseFile);
    const PathValidation validation = PathSanitizer::validateOpenPath(utf8Path);
    REQUIRE(validation.valid);
    INFO("normalized: " << validation.normalized);
    CHECK(validation.normalized.find("中文目录") != std::string::npos);
    CHECK(validation.normalized.find("代码文件.cpp") != std::string::npos);
    CHECK(validation.normalized.find('?') == std::string::npos);

    CHECK(PathSanitizer::fileIdentity(chineseFile).has_value());
    const std::string normalizedTrust = PathSanitizer::normalizeForTrust(chineseDirectory);
    CHECK(normalizedTrust.find("中文目录") != std::string::npos);
    CHECK(normalizedTrust.find('?') == std::string::npos);

    // Pure lexical validation of a not-yet-existing Chinese path.
    CHECK(PathSanitizer::validateOpenPath("C:\\中文\\文件名.txt").valid);
    CHECK(PathSanitizer::validateOpenPath("C:\\中文目录\\子目录\\说明 文档.md").valid);
}
