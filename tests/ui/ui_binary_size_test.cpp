// SPDX-License-Identifier: MIT
// v1.3.0 (SR-17 / RAC-51): regression gate for the shipped executable size.
//
// The eighth review measured a 21,030 KB executable (81% of it Tree-sitter parse
// tables in .rdata). The fix compresses those tables at build time and inflates
// them on first use, so the release product must stay at or below 6,500 KB. This
// test locates the product executable that lives next to the test binary and
// fails the suite when the gate is broken - a future change that accidentally
// re-embeds an un-compressed table can never slip through again.
#include "catch_amalgamated.hpp"

#include <windows.h>

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace {

#if defined(NDEBUG) && !defined(__SANITIZE_ADDRESS__)
// Optimised release build (Release / RelWithDebInfo without ASan): the gate is
// meaningful here. Debug and ASan images are intentionally larger.
constexpr bool kSizeGateEnforced = true;
#else
constexpr bool kSizeGateEnforced = false;
#endif

// 6,500 KB expressed in binary kilobytes, matching how the review measured the
// 21,030 KB baseline (bytes / 1024).
constexpr std::uintmax_t kSizeLimitBytes = 6500ull * 1024ull;

std::filesystem::path moduleDirectory() {
    std::wstring buffer(MAX_PATH, L'\0');
    for (;;) {
        const DWORD written = ::GetModuleFileNameW(nullptr, buffer.data(),
                                                  static_cast<DWORD>(buffer.size()));
        if (written == 0) return {};
        if (written < buffer.size()) {
            buffer.resize(written);
            break;
        }
        buffer.resize(buffer.size() * 2);
    }
    return std::filesystem::path(buffer).parent_path();
}

std::filesystem::path findProductExecutable() {
    std::filesystem::path directory = moduleDirectory();
    const std::vector<std::string> configs = {"Release", "RelWithDebInfo", "Debug"};
    for (int level = 0; level < 5 && !directory.empty(); ++level) {
        for (const std::string& config : configs) {
            const std::filesystem::path candidate =
                directory / config / "NotePadLiteIDE.exe";
            if (std::filesystem::exists(candidate)) return candidate;
        }
        const std::filesystem::path direct = directory / "NotePadLiteIDE.exe";
        if (std::filesystem::exists(direct)) return direct;
        directory = directory.parent_path();
    }
    return {};
}

}  // namespace

TEST_CASE("release product executable stays inside the 6,500 KB size gate",
          "[ui][size][sr17][rac51]") {
    if (!kSizeGateEnforced) {
        SKIP("size gate is enforced for optimised release builds only");
    }
    const std::filesystem::path product = findProductExecutable();
    if (product.empty()) {
        SKIP("product executable not built in this build tree; size gate runs in release builds");
    }
    const std::uintmax_t bytes = std::filesystem::file_size(product);
    INFO("product: " << product.string());
    WARN("RAC-51: NotePadLiteIDE.exe = " << (bytes / 1024.0) << " KB ("
                                         << bytes << " bytes), gate "
                                         << (kSizeLimitBytes / 1024) << " KB");
    CHECK(bytes > 0ull);
    CHECK(bytes <= kSizeLimitBytes);
    // A release image thinner than 1 MB would mean the grammars vanished
    // entirely; keep a sanity floor so an accidental empty build cannot pass.
    CHECK(bytes >= 1024ull * 1024ull);
}
