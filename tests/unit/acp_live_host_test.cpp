// SPDX-License-Identifier: MIT
// v1.4.4 (十三次审查 T0.1/T0.2/T0.3/T1.2 / LIVE-R13-01/02/03/05/06/09 /
// BR-108/BR-109/BR-110 / RAC-100/101/103/104): live-agent host contract suite.
//
// The GUI host itself needs an HWND, so every pure/contract piece it relies on is
// exercised here through the SAME inline helpers the production wiring calls:
//   * UTF-16 column -> UTF-8 byte column (ASCII / CJK / emoji surrogate pairs /
//     columns >= 5 / line end / clamping) - LIVE-R13-03;
//   * kLiveAgentEndOfDocument -> buffer end so fs/write_text_file leaves no old
//     last line behind (single-line, multi-line, trailing-newline, empty) and a
//     whole-document replacement really replaces everything - LIVE-R13-03;
//   * openTabs object array with the five documented keys and activeTab:null -
//     LIVE-R13-02;
//   * structured error prefixes (dirty buffer -> -32000, untrusted workspace,
//     read-only/ask permission modes, revision conflict) - LIVE-R13-02/05;
//   * 16 MiB metadata pre-check / 4 MiB frame refusal helpers - LIVE-R13-09;
//   * TextDocument save support: recursive parent-directory creation (idempotent,
//     failure semantics unchanged) and EOF-only applyEdits notifying listeners
//     (LIVE-R13-01 / LIVE-R13-09).
#include <windows.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <string_view>
#include <vector>

#include "acp/AcpWorkspace.hpp"
#include "acp/LiveAgentHost.hpp"
#include "catch_amalgamated.hpp"
#include "core/PathUtil.hpp"
#include "core/PieceTable.hpp"
#include "editor/TextDocument.hpp"
#include "../security/junction_test_support.hpp"  // RAC-108 junctions

namespace fs = std::filesystem;
using npide::acp::BuildActiveTabJson;
using npide::acp::BuildOpenTabsJson;
using npide::acp::EvaluateLiveAgentWriteAccess;
using npide::acp::LiveAgentPosition;
using npide::acp::LiveAgentWriteAccess;
using npide::acp::LiveAgentWriteAccessError;
using npide::acp::OpenTabInfo;
using npide::acp::Utf16ColumnToByteColumn;

namespace {

// Unique per-run scratch directory next to the test executable. Deliberately not
// %TEMP%: the CI/agent sandbox only guarantees write access inside the build
// tree (the older acp_live_bridge_test uses the same convention).
fs::path ExeDirectory() {
    wchar_t buffer[MAX_PATH * 4] = {};
    const DWORD length =
        ::GetModuleFileNameW(nullptr, buffer, static_cast<DWORD>(sizeof(buffer)));
    if (length == 0) return fs::current_path();
    return fs::path(std::wstring(buffer, length)).parent_path();
}

fs::path MakeScratchDirectory(const wchar_t* tag) {
    static int counter = 0;
    const fs::path root =
        ExeDirectory() / (std::wstring(L"npide-live-host-") + tag + L"-" +
                          std::to_wstring(::GetCurrentProcessId()) + L"-" +
                          std::to_wstring(++counter));
    std::error_code ec;
    fs::remove_all(root, ec);
    fs::create_directories(root, ec);
    return root;
}

std::string ReadFileBytes(const fs::path& path) {
    std::ifstream input(path, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(input)),
                       std::istreambuf_iterator<char>());
}

}  // namespace

// ===========================================================================
// LIVE-R13-03: UTF-16 column -> byte column (the `byte += cursor` regression)
// ===========================================================================

TEST_CASE("live host utf16 column maps ASCII, CJK and emoji correctly",
          "[live][host][utf16]") {
    // ASCII: 1 UTF-16 unit == 1 byte.
    const std::string ascii = "abcdef";
    CHECK(Utf16ColumnToByteColumn(ascii, 0) == 0);
    CHECK(Utf16ColumnToByteColumn(ascii, 1) == 1);
    CHECK(Utf16ColumnToByteColumn(ascii, 5) == 5);
    CHECK(Utf16ColumnToByteColumn(ascii, 6) == 6);
    CHECK(Utf16ColumnToByteColumn(ascii, 99) == 6);  // clamped to the line end

    // BMP CJK: 1 UTF-16 unit == 3 bytes. "ab中文cd" -> bytes 0,1,[2..4],[5..7],8,9
    const std::string cjk = "ab\xE4\xB8\xAD\xE6\x96\x87" "cd";
    REQUIRE(cjk.size() == 10);
    CHECK(Utf16ColumnToByteColumn(cjk, 0) == 0);
    CHECK(Utf16ColumnToByteColumn(cjk, 2) == 2);
    CHECK(Utf16ColumnToByteColumn(cjk, 3) == 5);   // after 中 (3 bytes)
    CHECK(Utf16ColumnToByteColumn(cjk, 4) == 8);   // after 文 (6 bytes total)

    // Emoji: U+1F600 is 2 UTF-16 surrogate units == 4 UTF-8 bytes.
    // "a😀b" -> a@0, emoji@1..4, b@5
    const std::string emoji = "a\xF0\x9F\x98\x80" "b";
    REQUIRE(emoji.size() == 6);
    CHECK(Utf16ColumnToByteColumn(emoji, 1) == 1);   // emoji starts here
    CHECK(Utf16ColumnToByteColumn(emoji, 2) == 5);   // past both surrogate units
    CHECK(Utf16ColumnToByteColumn(emoji, 3) == 5);   // 'b' starts here (byte 5)
    CHECK(Utf16ColumnToByteColumn(emoji, 4) == 6);   // past 'b'

    // Mixed line from RAC-100: ASCII(3) + CJK(2) + emoji(1) + ASCII(3).
    // Bytes: a0 b1 c2 中3-5 文6-8 😀9-12 d13 e14 f15
    // Units: a1 b2 c3 中4 文5 😀6-7 d8 e9 f10
    const std::string mixed = "abc\xE4\xB8\xAD\xE6\x96\x87" "\xF0\x9F\x98\x80" "def";
    REQUIRE(mixed.size() == 16);
    // A column >= 5 must land on the CJK/emoji boundaries, never at 2*byte
    // (that was the LIVE-R13-03 `byte += cursor` corruption).
    CHECK(Utf16ColumnToByteColumn(mixed, 5) == 9);    // start of the emoji
    CHECK(Utf16ColumnToByteColumn(mixed, 7) == 13);   // after the emoji -> 'd'
    CHECK(Utf16ColumnToByteColumn(mixed, 8) == 14);   // after 'd'
    CHECK(Utf16ColumnToByteColumn(mixed, 10) == 16);  // line end

    // Byte offsets must be strictly monotonic for every column.
    npide::Size previous = 0;
    for (std::int64_t column = 0; column <= 12; ++column) {
        const npide::Size byte = Utf16ColumnToByteColumn(mixed, column);
        CHECK(byte >= previous);
        CHECK(byte <= mixed.size());
        previous = byte;
    }
}

TEST_CASE("live host position maps kLiveAgentEndOfDocument to the buffer end",
          "[live][host][utf16][eof]") {
    using npide::acp::kLiveAgentEndOfDocument;
    // Multi-line without trailing newline.
    npide::PieceTable buffer("line1\nline2");
    CHECK(buffer.offsetAt(LiveAgentPosition(buffer, kLiveAgentEndOfDocument, 0)) ==
          buffer.length());
    CHECK(buffer.offsetAt(LiveAgentPosition(buffer, kLiveAgentEndOfDocument, 12345)) ==
          buffer.length());

    // Single-line document (the v1.4.3 bug left the whole line behind).
    npide::PieceTable single("hello");
    CHECK(buffer.offsetAt(LiveAgentPosition(single, kLiveAgentEndOfDocument, 0)) == 5);

    // Trailing newline / CRLF.
    npide::PieceTable trailing("line1\nline2\n");
    CHECK(trailing.offsetAt(LiveAgentPosition(trailing, kLiveAgentEndOfDocument, 0)) ==
          trailing.length());
    npide::PieceTable crlf("line1\r\nline2\r\n");
    CHECK(crlf.offsetAt(LiveAgentPosition(crlf, kLiveAgentEndOfDocument, 0)) ==
          crlf.length());

    // Empty buffer.
    npide::PieceTable empty("");
    CHECK(empty.offsetAt(LiveAgentPosition(empty, kLiveAgentEndOfDocument, 0)) == 0);

    // Normal coordinates still map per line, and negative/over-large lines clamp.
    npide::PieceTable multi("abc\ndefgh");
    CHECK(multi.offsetAt(LiveAgentPosition(multi, 0, 2)) == 2);
    CHECK(multi.offsetAt(LiveAgentPosition(multi, -5, 1)) == 1);
    CHECK(multi.offsetAt(LiveAgentPosition(multi, 1, 3)) == 7);
    CHECK(multi.offsetAt(LiveAgentPosition(multi, 99, 3)) == 7);
    CHECK(multi.offsetAt(LiveAgentPosition(multi, 1, 999)) == 9);  // last line end
}

TEST_CASE("live host whole-document replacement leaves no old last line",
          "[live][host][utf16][eof]") {
    using npide::acp::kLiveAgentEndOfDocument;
    // Exactly what fs/write_text_file becomes in the bridge: one edit from the
    // document start to kLiveAgentEndOfDocument.
    const auto replaceWholeDocument = [](npide::PieceTable& buffer, std::string_view text) {
        const npide::Size start =
            buffer.offsetAt(LiveAgentPosition(buffer, 0, 0));
        const npide::Size end =
            buffer.offsetAt(LiveAgentPosition(buffer, kLiveAgentEndOfDocument, 0));
        if (end < start) return false;
        buffer.replace(start, end - start, text);
        return true;
    };

    npide::PieceTable multi("old line 1\nold line 2\nold line 3");
    REQUIRE(replaceWholeDocument(multi, "new"));
    CHECK(multi.text() == "new");

    npide::PieceTable single("old single line");
    REQUIRE(replaceWholeDocument(single, "new\nsecond"));
    CHECK(single.text() == "new\nsecond");

    npide::PieceTable trailing("old\n");
    REQUIRE(replaceWholeDocument(trailing, "brand new content"));
    CHECK(trailing.text() == "brand new content");

    // Empty -> content, then content -> empty (fs/write can also truncate).
    npide::PieceTable empty("");
    REQUIRE(replaceWholeDocument(empty, "first"));
    CHECK(empty.text() == "first");
    REQUIRE(replaceWholeDocument(empty, ""));
    CHECK(empty.text() == "");
}

// ===========================================================================
// LIVE-R13-02: openTabs object contract + activeTab:null
// ===========================================================================

TEST_CASE("live host openTabs is an object array with five documented keys",
          "[live][host][status]") {
    std::vector<OpenTabInfo> tabs;
    OpenTabInfo first;
    first.uri = "file:///C:/ws/src/main.cpp";
    first.path = "C:\\ws\\src\\main.cpp";
    first.revision = 7;
    first.dirty = true;
    first.languageId = "cpp";
    tabs.push_back(first);

    OpenTabInfo second;
    second.uri = "file:///C:/ws/notes/%E4%B8%AD%E6%96%87.md";
    second.path = "C:\\ws\\notes\\中文.md";
    second.revision = 3;
    second.dirty = false;
    second.languageId = "markdown";
    tabs.push_back(second);

    const npide::acp::Json array = BuildOpenTabsJson(tabs);
    REQUIRE(array.is_array());
    REQUIRE(array.size() == 2);
    for (const npide::acp::Json& entry : array) {
        REQUIRE(entry.is_object());
        CHECK(entry.contains("uri"));
        CHECK(entry.contains("path"));
        CHECK(entry.contains("revision"));
        CHECK(entry.contains("dirty"));
        CHECK(entry.contains("languageId"));
        CHECK(entry["uri"].is_string());
        CHECK(entry["path"].is_string());
        CHECK(entry["revision"].is_number_integer());
        CHECK(entry["dirty"].is_boolean());
        CHECK(entry["languageId"].is_string());
        // Exactly the five documented keys (no legacy bare-string entries).
        CHECK(entry.size() == 5);
    }
    CHECK(array[0]["uri"].get<std::string>() == first.uri);
    CHECK(array[0]["path"].get<std::string>() == first.path);
    CHECK(array[0]["revision"].get<std::int64_t>() == 7);
    CHECK(array[0]["dirty"].get<bool>());
    CHECK(array[0]["languageId"].get<std::string>() == "cpp");
    CHECK(array[1]["languageId"].get<std::string>() == "markdown");

    // Empty tab list is still an array, never a bare string array/null.
    const npide::acp::Json none = BuildOpenTabsJson({});
    REQUIRE(none.is_array());
    CHECK(none.empty());
}

TEST_CASE("live host activeTab is explicit null when no bound tab is active",
          "[live][host][status]") {
    const npide::acp::Json untitledActive = BuildActiveTabJson(false, "");
    REQUIRE(untitledActive.is_null());  // must be PRESENT on the wire as null

    const npide::acp::Json boundActive = BuildActiveTabJson(true, "C:\\ws\\src\\main.cpp");
    REQUIRE(boundActive.is_string());
    CHECK(boundActive.get<std::string>() == "C:\\ws\\src\\main.cpp");
}

// ===========================================================================
// LIVE-R13-02/05: structured error prefixes and the write-permission gate
// ===========================================================================

TEST_CASE("live host error prefixes map to the documented JSON-RPC codes",
          "[live][host][errors]") {
    using namespace npide::acp;
    // kDirtyBufferError must start the close error so the bridge answers -32000.
    CHECK(std::string(kDirtyBufferError) == "dirty buffer");
    CHECK(std::string(kUntrustedWorkspaceError) == "workspace is not trusted");
    // kWritePermissionDeniedError deliberately starts with kUntrustedWorkspaceError
    // so the bridge's existing prefix rule already returns -32000.
    CHECK(std::string(kWritePermissionDeniedError)
              .rfind(kUntrustedWorkspaceError, 0) == 0);
    CHECK(std::string(kRevisionConflictPrefix) == "revision conflict");
    // 4 MiB frame refusal wording matches the bridge's own frame-limit message.
    CHECK(std::string(kPayloadTooLargeError).find("4 MiB") != std::string::npos);
    CHECK(kLiveAgentMaxReadFileBytes == 16u * 1024u * 1024u);
    CHECK(kLiveAgentMaxInlineReadBytes == 4u * 1024u * 1024u);
}

TEST_CASE("live host write access follows trust, readOnly and ask semantics",
          "[live][host][errors][permission]") {
    // Untrusted workspace: refused even with confirmWrite=false.
    CHECK(EvaluateLiveAgentWriteAccess(false, "ask", false) ==
          LiveAgentWriteAccess::UntrustedWorkspace);
    const std::string untrustedError =
        LiveAgentWriteAccessError(LiveAgentWriteAccess::UntrustedWorkspace);
    CHECK(untrustedError.rfind(npide::acp::kUntrustedWorkspaceError, 0) == 0);

    // Trusted + readOnly: refused.
    CHECK(EvaluateLiveAgentWriteAccess(true, "readOnly", false) ==
          LiveAgentWriteAccess::ReadOnlyMode);
    const std::string readOnlyError =
        LiveAgentWriteAccessError(LiveAgentWriteAccess::ReadOnlyMode);
    CHECK(readOnlyError.rfind(npide::acp::kUntrustedWorkspaceError, 0) == 0);
    CHECK(readOnlyError.find("readOnly") != std::string::npos);

    // Trusted + default settings ("ask" + confirmWrite=true): the live channel is
    // non-interactive, so the permission card cannot be shown -> refused.
    CHECK(EvaluateLiveAgentWriteAccess(true, "ask", true) ==
          LiveAgentWriteAccess::NeedsConfirmation);
    const std::string needsConfirmationError =
        LiveAgentWriteAccessError(LiveAgentWriteAccess::NeedsConfirmation);
    CHECK(needsConfirmationError.rfind(npide::acp::kUntrustedWorkspaceError, 0) == 0);
    CHECK(needsConfirmationError.find("confirmWrite") != std::string::npos);

    // Trusted + "ask" + explicit confirmWrite=false (user pre-approved writes).
    CHECK(EvaluateLiveAgentWriteAccess(true, "ask", false) ==
          LiveAgentWriteAccess::Allowed);
    CHECK(LiveAgentWriteAccessError(LiveAgentWriteAccess::Allowed).empty());
}

TEST_CASE("live host read limits are enforced from metadata before copying",
          "[live][host][errors][readlimit]") {
    using npide::acp::LiveAgentReadSizeExceedsFrame;
    using npide::acp::LiveAgentReadSizeExceedsPrecheck;
    CHECK_FALSE(LiveAgentReadSizeExceedsPrecheck(0));
    CHECK_FALSE(LiveAgentReadSizeExceedsPrecheck(16u * 1024u * 1024u));
    CHECK(LiveAgentReadSizeExceedsPrecheck(16u * 1024u * 1024u + 1));
    CHECK(LiveAgentReadSizeExceedsPrecheck(200ull * 1024u * 1024u));

    CHECK_FALSE(LiveAgentReadSizeExceedsFrame(0));
    CHECK_FALSE(LiveAgentReadSizeExceedsFrame(4u * 1024u * 1024u));
    CHECK(LiveAgentReadSizeExceedsFrame(4u * 1024u * 1024u + 1));

    // A real 17 MiB file must be rejected by its file_size() metadata without
    // reading it: the pre-check runs on the metadata value the host queries first.
    const fs::path root = MakeScratchDirectory(L"readlimit");
    const fs::path big = root / L"big.bin";
    {
        std::ofstream out(big, std::ios::binary | std::ios::trunc);
        out.seekp(static_cast<std::streamoff>(17u * 1024u * 1024u) - 1);
        out.put('\0');
    }
    std::error_code sizeError;
    const std::uintmax_t size = fs::file_size(big, sizeError);
    REQUIRE_FALSE(sizeError);
    CHECK(LiveAgentReadSizeExceedsPrecheck(static_cast<std::uint64_t>(size)));
    std::error_code cleanupError;
    fs::remove_all(root, cleanupError);
}

// ===========================================================================
// LIVE-R13-01 / LIVE-R13-09: TextDocument save support used by the quiet path
// ===========================================================================

TEST_CASE("live host TextDocument save creates missing parent directories",
          "[live][host][document][save]") {
    const fs::path root = MakeScratchDirectory(L"parentdirs");
    // Brand-new deeply nested target inside a Chinese-named directory (UTF-8
    // path plumbing must survive the quiet save path).
    const fs::path nested =
        root / npide::path::PathFromUtf8("agent-probe/子目录/deeper/new.md");
    REQUIRE_FALSE(fs::exists(nested));

    std::string error;
    auto document = npide::TextDocument::fromText(nested, std::string(),
                                                  npide::TextMetadata{}, &error);
    REQUIRE(document != nullptr);
    CHECK_FALSE(document->isUntitled());
    CHECK(document->path() == nested);

    document->insertText(0, "# live agent\nline 2\n", false);
    REQUIRE(document->modified());
    REQUIRE(document->save(&error));
    INFO("save error: " << error);

    // Parent directories were created recursively, exactly once (idempotent),
    // and the bytes round-trip.
    REQUIRE(fs::is_directory(nested.parent_path()));
    REQUIRE(fs::exists(nested));
    CHECK(ReadFileBytes(nested) == "# live agent\nline 2\n");
    CHECK_FALSE(document->modified());

    // Saving again (parent already exists) stays a no-op directory-wise.
    document->insertText(0, "top\n", false);
    REQUIRE(document->save(&error));
    CHECK(ReadFileBytes(nested) == "top\n# live agent\nline 2\n");

    std::error_code cleanupError;
    fs::remove_all(root, cleanupError);
}

TEST_CASE("live host TextDocument save failure keeps state and reports an error",
          "[live][host][document][save]") {
    const fs::path root = MakeScratchDirectory(L"savefail");
    // Make `blocked` a FILE so creating `blocked/x.md`'s parent must fail.
    const fs::path blocked = root / L"blocked";
    {
        std::ofstream out(blocked, std::ios::binary | std::ios::trunc);
        out << "not a directory";
    }
    const fs::path target = blocked / L"new.md";
    std::string error;
    auto document = npide::TextDocument::fromText(target, std::string(),
                                                  npide::TextMetadata{}, &error);
    REQUIRE(document != nullptr);
    document->insertText(0, "payload", false);
    REQUIRE(document->modified());

    std::string saveError;
    CHECK_FALSE(document->save(&saveError));
    CHECK_FALSE(saveError.empty());
    // Failure semantics unchanged: the buffer/dirty flag is untouched (SV-10) and
    // the path still points at the requested target.
    CHECK(document->modified());
    CHECK(document->path() == target);
    CHECK(document->buffer().text() == "payload");
    CHECK_FALSE(fs::exists(target));

    std::error_code cleanupError;
    fs::remove_all(root, cleanupError);
}

TEST_CASE("live host applyEdits at end-of-document still notifies listeners",
          "[live][host][document][eof]") {
    // LIVE-R13-09: the old `minOffset == bufferLength` early return swallowed an
    // EOF-only insert (empty buffer / end-of-document append): markModified() and
    // notifyChange() never ran, so the live Agent's whole-document replacement of
    // an empty file or an append at EOF did not reach the UI/LSP listeners.
    std::string error;
    auto document = npide::TextDocument::createUntitled("probe.txt", "");
    REQUIRE(document != nullptr);
    REQUIRE_FALSE(document->modified());

    int changes = 0;
    document->addChangeListener([&changes](const npide::DocumentChange&) { ++changes; });

    std::vector<npide::TextEdit> edits;
    npide::TextEdit append;
    append.offset = document->length();  // == 0 for the empty buffer (EOF insert)
    append.length = 0;
    append.text = "first content";
    edits.push_back(append);
    document->applyEdits(edits, true);
    CHECK(document->buffer().text() == "first content");
    CHECK(document->modified());
    CHECK(changes == 1);

    // Appending again exactly at the new EOF must also notify.
    std::vector<npide::TextEdit> more;
    npide::TextEdit appendAgain;
    appendAgain.offset = document->length();
    appendAgain.length = 0;
    appendAgain.text = "\nsecond line";
    more.push_back(appendAgain);
    document->applyEdits(more, true);
    CHECK(document->buffer().text() == "first content\nsecond line");
    CHECK(changes == 2);

    // A batch where every edit is out of range still must NOT notify.
    std::vector<npide::TextEdit> invalid;
    npide::TextEdit beyond;
    beyond.offset = document->length() + 100;
    beyond.length = 1;
    beyond.text = "x";
    invalid.push_back(beyond);
    document->applyEdits(invalid, true);
    CHECK(changes == 2);
}

// ===========================================================================
// v1.4.5 十四次审查 T1.1 (LIVE-R14-01 / SR-36 / RAC-108):
// workspace canonical resolution is Fail-Closed and junction-aware
// ===========================================================================

TEST_CASE("workspace resolution is canonical and rejects junction escapes (RAC-108)",
          "[live][host][workspace][r14]") {
    const fs::path base = MakeScratchDirectory(L"wsresolve");
    const fs::path workspace = base / L"workspace";
    const fs::path outside = base / L"outside";
    std::error_code ec;
    fs::create_directories(workspace / L"src", ec);
    fs::create_directories(workspace / L".ssh", ec);
    fs::create_directories(outside, ec);
    REQUIRE_FALSE(ec);
    {
        std::ofstream mainSource(workspace / L"src" / L"main.cpp", std::ios::binary | std::ios::trunc);
        mainSource << "int main() {}\n";
    }
    std::string error;

    // An existing in-workspace file resolves to the REAL physical (canonical) path.
    std::filesystem::path resolved;
    REQUIRE(npide::acp::ResolveWorkspacePath(workspace, "src/main.cpp", &resolved, &error));
    const std::string expectedCanonical = npide::path::CanonicalExisting(
        npide::path::PathToUtf8(workspace / L"src" / L"main.cpp"));
    CHECK_FALSE(expectedCanonical.empty());
    CHECK(npide::path::PathToUtf8(resolved) == expectedCanonical);

    // A brand-new multi-level file is accepted, and NOTHING is created yet.
    REQUIRE(npide::acp::ResolveWorkspacePath(workspace, "agent-probe/新目录/deep/new.md",
                                             &resolved, &error));
    CHECK(npide::path::IsUnder(npide::path::PathToUtf8(resolved),
                               npide::path::PathToUtf8(workspace)));
    CHECK_FALSE(fs::exists(workspace / npide::path::PathFromUtf8("agent-probe")));

    // Lexical escapes, sensitive directories and reserved device names.
    CHECK_FALSE(npide::acp::ResolveWorkspacePath(workspace, "../outside/evil.txt", &resolved,
                                                 &error));
    CHECK_FALSE(npide::acp::ResolveWorkspacePath(
        workspace, npide::path::PathToUtf8(outside / L"evil.txt"), &resolved, &error));
    CHECK_FALSE(npide::acp::ResolveWorkspacePath(workspace, ".ssh/id_rsa", &resolved, &error));
    CHECK_FALSE(npide::acp::ResolveWorkspacePath(workspace, "CON", &resolved, &error));

    // A directory junction inside the workspace: + tail / absolute forms / the
    // junction itself are all rejected and the outside directory stays empty.
    const fs::path link = workspace / L"link_out";
    if (!npide::test::TryCreateDirectoryEscapeLink(link, outside)) {
        WARN("host cannot create directory links; junction escape case skipped");
        fs::remove_all(base, ec);
        return;
    }
    CHECK_FALSE(npide::acp::ResolveWorkspacePath(workspace, "link_out/evil.txt", &resolved,
                                                 &error));
    CHECK(error.find("resolves outside") != std::string::npos);
    CHECK_FALSE(npide::acp::ResolveWorkspacePath(workspace, "link_out/new_sub/deep/evil.txt",
                                                 &resolved, &error));
    CHECK(error.find("resolves outside") != std::string::npos);
    CHECK_FALSE(npide::acp::ResolveWorkspacePath(
        workspace, npide::path::PathToUtf8(link / L"abs_evil.txt"), &resolved, &error));
    CHECK_FALSE(npide::acp::IsInsideWorkspace(workspace, link));
    CHECK_FALSE(npide::acp::IsInsideWorkspace(workspace, link / L"new_sub"));
    std::error_code emptyError;
    CHECK(fs::is_empty(outside, emptyError));

    fs::remove_all(base, ec);
}

TEST_CASE("workspace parent creation re-checks the canonical boundary (RAC-108)",
          "[live][host][workspace][r14]") {
    const fs::path base = MakeScratchDirectory(L"wschain");
    const fs::path workspace = base / L"workspace";
    const fs::path outside = base / L"outside";
    std::error_code ec;
    fs::create_directories(workspace, ec);
    fs::create_directories(outside, ec);
    REQUIRE_FALSE(ec);
    {
        std::ofstream keep(outside / L"keep.txt", std::ios::binary | std::ios::trunc);
        keep << "keep\n";
    }
    const auto snapshot = [](const fs::path& directory) {
        std::vector<std::string> names;
        std::error_code listError;
        for (fs::directory_iterator it(directory, listError), end;
             !listError && it != end; it.increment(listError)) {
            names.push_back(npide::path::PathToUtf8(it->path().filename()));
        }
        std::sort(names.begin(), names.end());
        return names;
    };
    const std::vector<std::string> outsideBefore = snapshot(outside);

    // 1) Missing multi-level parents inside the workspace are created one level at
    //    a time and the canonical target stays below the trusted root.
    std::filesystem::path target;
    std::string error;
    REQUIRE(npide::acp::CreateWorkspaceParentDirectories(
        workspace,
        workspace / npide::path::PathFromUtf8("agent-probe/子目录/deeper/new.md"),
        &target, &error));
    INFO("error: " << error);
    CHECK(fs::is_directory(workspace / npide::path::PathFromUtf8("agent-probe/子目录/deeper")));
    CHECK(npide::path::IsUnder(npide::path::PathToUtf8(target),
                               npide::path::PathToUtf8(workspace)));
    CHECK_FALSE(fs::exists(target));  // directories only, never the file itself

    // 2) An absolute target outside the root is rejected before any creation.
    CHECK_FALSE(npide::acp::CreateWorkspaceParentDirectories(
        workspace, outside / L"evil.txt", &target, &error));
    CHECK(error.find("escapes the workspace root") != std::string::npos);
    CHECK(snapshot(outside) == outsideBefore);

    // 3) A junction planted inside the workspace is detected by the per-level
    //    canonical re-check: zero creation outside and no stray tree inside.
    const fs::path link = workspace / L"link_out";
    if (npide::test::TryCreateDirectoryEscapeLink(link, outside)) {
        CHECK_FALSE(npide::acp::CreateWorkspaceParentDirectories(
            workspace, link / npide::path::PathFromUtf8("new_sub/deep/evil.txt"), &target,
            &error));
        INFO("error: " << error);
        CHECK((error.find("resolves outside") != std::string::npos ||
               error.find("escapes the workspace root") != std::string::npos));
        CHECK(snapshot(outside) == outsideBefore);
        CHECK_FALSE(fs::exists(link / L"new_sub"));
        CHECK_FALSE(fs::exists(outside / L"new_sub"));
    } else {
        WARN("host cannot create directory links; junction chain case skipped");
    }

    // 4) Re-running the same creation is idempotent (existing levels are reused).
    REQUIRE(npide::acp::CreateWorkspaceParentDirectories(
        workspace,
        workspace / npide::path::PathFromUtf8("agent-probe/子目录/deeper/second.md"),
        &target, &error));
    CHECK(fs::is_directory(workspace / npide::path::PathFromUtf8("agent-probe/子目录/deeper")));
    CHECK(npide::path::IsUnder(npide::path::PathToUtf8(target),
                               npide::path::PathToUtf8(workspace)));

    fs::remove_all(base, ec);
}
