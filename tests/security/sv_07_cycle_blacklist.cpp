// SPDX-License-Identifier: MIT
// SV-07 adversarial case: NTFS junction / symlink loops and sensitive
// blacklisted directories must terminate traversal immediately.

#include <windows.h>

#include <filesystem>
#include <string>

#include "catch_amalgamated.hpp"
#include "core/StringUtil.hpp"
#include "../unit/sec_test_support.hpp"
#include "security/PathSanitizer.hpp"

using npide::PathSanitizer;
using npide::test::PathToUtf8;
using npide::test::ReadTextFile;
using npide::test::TempDirectory;
using npide::test::WriteTextFile;

namespace {

// Creates a directory symbolic link/junction. Returns false when the host has
// no developer mode / privilege (the caller then skips the loop assertion).
bool TryCreateDirectoryLink(const std::filesystem::path& link,
                            const std::filesystem::path& target) {
    std::error_code ec;
    std::filesystem::create_directory_symlink(target, link, ec);
    if (!ec && std::filesystem::is_directory(link, ec) && !ec) return true;
    std::filesystem::remove(link, ec);
    // Fallback: Win32 unprivileged symlink flag.
    const DWORD flags = SYMBOLIC_LINK_FLAG_DIRECTORY | 0x2 /* ALLOW_UNPRIVILEGED_CREATE */;
    if (::CreateSymbolicLinkW(link.c_str(), target.c_str(), flags) != 0) {
        return std::filesystem::is_directory(link, ec) && !ec;
    }
    return false;
}

}  // namespace

TEST_CASE("SV-07 cycle guard breaks a self-referential directory link",
          "[security][sv07][adversarial]") {
    TempDirectory temp;
    const std::filesystem::path root = temp.path() / L"cycle-root";
    std::error_code ec;
    std::filesystem::create_directories(root / L"child", ec);
    REQUIRE(std::filesystem::is_directory(root / L"child"));

    PathSanitizer::CycleGuard guard;
    CHECK(guard.visit(root));
    CHECK(guard.visit(root / L"child"));
    CHECK_FALSE(guard.visit(root));  // already visited: loop must stop

    // Optional real junction/symlink loop: link -> its own grandparent.
    const std::filesystem::path loopLink = root / L"child" / L"loop";
    if (TryCreateDirectoryLink(loopLink, root)) {
        PathSanitizer::CycleGuard junctionGuard;
        CHECK(junctionGuard.visit(root));
        CHECK(junctionGuard.visit(root / L"child"));
        if (junctionGuard.visit(loopLink)) {
            // Second visit of the same physical directory must be rejected.
            CHECK_FALSE(junctionGuard.visit(root));
        }
        // Never hang: the number of distinct identities is bounded.
        CHECK(junctionGuard.visitedCount() <= 8);
    } else {
        SUCCEED("host cannot create directory symbolic links; cycle guard covered by file-id test");
    }
}

TEST_CASE("SV-07 sensitive blacklisted directories are never traversed",
          "[security][sv07][adversarial]") {
    TempDirectory temp;
    const std::filesystem::path workspace = temp.path() / L"project";
    std::error_code ec;
    for (const wchar_t* directory : {L"src", L".git", L"node_modules", L".ssh", L".gnupg",
                                     L"build", L"target", L"__pycache__", L".svn", L".cache"}) {
        std::filesystem::create_directories(workspace / directory, ec);
    }
    REQUIRE(std::filesystem::is_directory(workspace / L"src"));

    REQUIRE(WriteTextFile(workspace / L".ssh" / L"id_rsa", "PRIVATE KEY MATERIAL"));
    REQUIRE(WriteTextFile(workspace / L".git" / L"config", "[core]\n"));

    for (const wchar_t* name : {L".git", L"node_modules", L".ssh", L".gnupg", L"build", L"target",
                                L"__pycache__", L".svn", L".cache"}) {
        const std::string label = PathToUtf8(name);
        INFO("blacklist entry: " << label);
        CHECK(PathSanitizer::isBlacklistedDirectory(label));
    }
    CHECK_FALSE(PathSanitizer::isBlacklistedDirectory("src"));

    // The private key material stays inside its sensitive directory and the
    // sensitive-area detector recognises it (would be skipped by indexers).
    CHECK(PathSanitizer::isSensitiveDirectory(workspace / L".ssh"));
    CHECK(PathSanitizer::isSensitiveDirectory(workspace / L".gnupg"));
    CHECK(ReadTextFile(workspace / L".ssh" / L"id_rsa").find("PRIVATE KEY") !=
          std::string::npos);
}
