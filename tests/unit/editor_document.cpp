// SPDX-License-Identifier: MIT
// TextDocument unittest: load/save byte preservation (BOM/EOL), atomic save
// failure semantics, undo grouping/coalescing, external change detection,
// snapshots and listeners (FR-01/02/03/05, SR-10, SV-10).

#include <windows.h>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <string>
#include <vector>

#include "catch_amalgamated.hpp"
#include "core/TextCodec.hpp"
#include "editor/TextDocument.hpp"
#include "editor_test_support.hpp"

using npide::Caret;
using npide::EncodingKind;
using npide::LineEnding;
using npide::Position;
using npide::TextDocument;
using npide::TextEdit;
using npide::test::PathFromUtf8;
using npide::test::ReadTextFile;
using npide::test::RepeatLines;
using npide::test::ShiftFileTime;
using npide::test::TempDirectory;
using npide::test::Utf16LeBytes;
using npide::test::Utf8BomBytes;
using npide::test::WriteTextFile;

namespace {

std::string RawBuffer(TextDocument& document) { return document.buffer().text(); }

bool AllDraftIdCharsValid(const std::string& id) {
    if (id.empty() || id.size() > 64) return false;
    for (const char c : id) {
        const bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                        (c >= '0' && c <= '9') || c == '_' || c == '-';
        if (!ok) return false;
    }
    return true;
}

}  // namespace

TEST_CASE("TextDocument load/save preserves BOM and CRLF byte-exactly", "[editor][document]") {
    TempDirectory temp;
    const std::filesystem::path path = temp.path() / L"crlf-bom.txt";
    const std::string original = Utf8BomBytes("line1\r\nline2\r\nline3\r\n");
    REQUIRE(WriteTextFile(path, original));

    std::string error;
    const std::shared_ptr<TextDocument> document = TextDocument::load(path, &error);
    REQUIRE(document != nullptr);
    CHECK(error.empty());
    CHECK(document->encoding() == EncodingKind::Utf8Bom);
    CHECK(document->lineEnding() == LineEnding::Crlf);
    CHECK(document->metadata().hasBom);
    CHECK(document->lineCount() == 4);  // trailing EOL yields an empty last line
    CHECK(RawBuffer(*document) == "line1\r\nline2\r\nline3\r\n");
    CHECK_FALSE(document->modified());

    // Save without edits must be byte-identical (BOM + EOL lossless).
    REQUIRE(document->save(&error));
    CHECK(ReadTextFile(path) == original);

    // Edit only the middle line; every other byte stays identical.
    const std::string text = RawBuffer(*document);
    const npide::Size offset = text.find("line2");
    REQUIRE(offset != std::string::npos);
    document->replaceRange(offset, 5, "LINE2");
    CHECK(document->modified());
    REQUIRE(document->save(&error));
    const std::string saved = ReadTextFile(path);
    CHECK(saved.size() == original.size());
    CHECK(saved.find("LINE2\r\n") != std::string::npos);
    CHECK(saved.find("line1\r\n") != std::string::npos);
    CHECK(saved.find("line3\r\n") != std::string::npos);
    CHECK(saved.rfind(std::string("\xEF\xBB\xBF", 3), 0) == 0);
    CHECK_FALSE(document->modified());
}

TEST_CASE("TextDocument preserves UTF-16LE encoding on save", "[editor][document]") {
    TempDirectory temp;
    const std::filesystem::path path = temp.path() / L"utf16.txt";
    const std::string original = Utf16LeBytes("hello\r\nworld\r\n");
    REQUIRE(WriteTextFile(path, original));

    std::string error;
    const std::shared_ptr<TextDocument> document = TextDocument::load(path, &error);
    REQUIRE(document != nullptr);
    CHECK(document->encoding() == EncodingKind::Utf16LE);
    CHECK(RawBuffer(*document) == "hello\r\nworld\r\n");

    REQUIRE(document->save(&error));
    CHECK(ReadTextFile(path) == original);  // lossless round-trip

    document->insertText(RawBuffer(*document).size(), "again\r\n");
    REQUIRE(document->save(&error));
    const std::string saved = ReadTextFile(path);
    CHECK(saved.rfind(std::string("\xFF\xFE", 2), 0) == 0);
    CHECK(saved == Utf16LeBytes("hello\r\nworld\r\nagain\r\n"));
}

TEST_CASE("TextDocument trims trailing whitespace on save in one undo group",
          "[editor][document]") {
    TempDirectory temp;
    const std::filesystem::path path = temp.path() / L"trim.txt";
    const std::string original = "alpha   \nbeta\t\ngamma";
    REQUIRE(WriteTextFile(path, original));

    std::string error;
    const std::shared_ptr<TextDocument> document = TextDocument::load(path, &error);
    REQUIRE(document != nullptr);
    document->setTrimTrailingWhitespaceOnSave(true);
    REQUIRE(document->trimTrailingWhitespaceOnSave());
    REQUIRE(document->save(&error));
    CHECK(ReadTextFile(path) == "alpha\nbeta\ngamma");
    CHECK(RawBuffer(*document) == "alpha\nbeta\ngamma");

    // The trim that the save performed is undoable in exactly one step.
    REQUIRE(document->undo());
    CHECK(RawBuffer(*document) == original);
    CHECK(document->modified());
}

TEST_CASE("TextDocument failed save leaves the document untouched", "[editor][document][sv10]") {
    TempDirectory temp;
    const std::filesystem::path path = temp.path() / L"atomic.txt";
    const std::string original = "int main() { return 0; }\n";
    REQUIRE(WriteTextFile(path, original));

    std::string error;
    const std::shared_ptr<TextDocument> document = TextDocument::load(path, &error);
    REQUIRE(document != nullptr);
    document->insertText(document->length(), "// edited\n");
    const std::string edited = RawBuffer(*document);
    const std::uint64_t revision = document->revision();
    REQUIRE(document->save(&error));
    CHECK(ReadTextFile(path) == edited);

    // Saving over a directory target must fail without destroying the save
    // state or corrupting the on-disk file.
    const std::filesystem::path directoryTarget = temp.path() / L"savedir";
    std::error_code ec;
    std::filesystem::create_directories(directoryTarget, ec);
    document->insertText(document->length(), "// more\n");
    const std::string beforeFailure = RawBuffer(*document);
    std::string saveError;
    CHECK_FALSE(document->saveAs(directoryTarget, &saveError));
    CHECK_FALSE(saveError.empty());
    CHECK(RawBuffer(*document) == beforeFailure);
    CHECK(document->path() == path);
    CHECK(document->modified());
    CHECK(document->revision() >= revision);
    CHECK(ReadTextFile(path) == edited);  // last good bytes untouched
}

TEST_CASE("TextDocument undo/redo groups and typing coalescing", "[editor][document][undo]") {
    const std::shared_ptr<TextDocument> document =
        TextDocument::createUntitled("Untitled-1", "");
    REQUIRE(document != nullptr);
    CHECK(document->isUntitled());
    CHECK(AllDraftIdCharsValid(document->draftId()));

    // Coalesced typing: two single characters at consecutive positions merge
    // into one undo group.
    document->insertText(0, "a", true);
    document->insertText(1, "b", true);
    REQUIRE(RawBuffer(*document) == "ab");
    REQUIRE(document->undo());
    CHECK(RawBuffer(*document) == "");

    // A non-consecutive insert starts a new group.
    document->insertText(0, "x", true);
    document->insertText(1, "y", true);
    document->insertText(0, "z", true);
    CHECK(RawBuffer(*document) == "zxy");
    REQUIRE(document->undo());
    CHECK(RawBuffer(*document) == "xy");

    // Redo restores it.
    REQUIRE(document->redo());
    CHECK(RawBuffer(*document) == "zxy");

    // Multi-edit batch = single undo transaction.
    const std::shared_ptr<TextDocument> batch =
        TextDocument::createUntitled("batch", "hello world");
    std::vector<TextEdit> edits;
    edits.push_back(TextEdit{0, 5, "HELLO"});
    edits.push_back(TextEdit{6, 5, "WORLD"});
    batch->applyEdits(edits, true);
    REQUIRE(RawBuffer(*batch) == "HELLO WORLD");
    REQUIRE(batch->undo());
    CHECK(RawBuffer(*batch) == "hello world");
    CHECK(batch->canRedo());

    // Caret snapshot support for undo restore.
    const std::shared_ptr<TextDocument> caretDoc =
        TextDocument::createUntitled("caret", "abc");
    caretDoc->setCaretForUndo(Caret{Position{0, 1}, Position{0, 1}});
    caretDoc->insertText(3, "d");
    REQUIRE(caretDoc->undo());
    const std::optional<Caret> restored = caretDoc->takeRestoredCaret();
    REQUIRE(restored.has_value());
    CHECK(restored->position == Position{0, 1});
}

TEST_CASE("TextDocument applyEdits rejects overlapping edits safely", "[editor][document]") {
    const std::shared_ptr<TextDocument> document =
        TextDocument::createUntitled("overlap", "abcdef");
    std::vector<TextEdit> edits;
    edits.push_back(TextEdit{0, 3, "XYZ"});
    edits.push_back(TextEdit{1, 3, "QQQ"});  // overlaps the first edit
    document->applyEdits(edits, true);
    CHECK(RawBuffer(*document) == "XYZdef");
    REQUIRE(document->undo());
    CHECK(RawBuffer(*document) == "abcdef");
}

TEST_CASE("TextDocument external change detection", "[editor][document][external]") {
    TempDirectory temp;
    const std::filesystem::path path = temp.path() / L"external.txt";
    REQUIRE(WriteTextFile(path, "one\ntwo\n"));
    std::string error;
    const std::shared_ptr<TextDocument> document = TextDocument::load(path, &error);
    REQUIRE(document != nullptr);
    CHECK(document->pollExternalState() == TextDocument::ExternalState::Unchanged);

    // Size change => Changed.
    REQUIRE(WriteTextFile(path, "one\ntwo\nthree\n"));
    CHECK(document->pollExternalState() == TextDocument::ExternalState::Changed);

    // Save from the editor refreshes the fingerprint.
    REQUIRE(document->reload(&error));
    CHECK(document->pollExternalState() == TextDocument::ExternalState::Unchanged);

    // Same bytes but different timestamp => still Unchanged (byte comparison).
    REQUIRE(WriteTextFile(path, "one\ntwo\nthree\n"));
    REQUIRE(ShiftFileTime(path, 5));
    CHECK(document->pollExternalState() == TextDocument::ExternalState::Unchanged);

    // Deletion.
    std::error_code ec;
    std::filesystem::remove(path, ec);
    CHECK(document->pollExternalState() == TextDocument::ExternalState::Deleted);
}

TEST_CASE("TextDocument readExternalBytes returns raw disk bytes", "[editor][document]") {
    TempDirectory temp;
    const std::filesystem::path path = temp.path() / L"raw.txt";
    REQUIRE(WriteTextFile(path, "abc"));
    std::string error;
    const std::shared_ptr<TextDocument> document = TextDocument::load(path, &error);
    REQUIRE(document != nullptr);
    const std::optional<std::string> external = document->readExternalBytes();
    REQUIRE(external.has_value());
    CHECK(*external == "abc");

    const std::shared_ptr<TextDocument> untitled = TextDocument::createUntitled("x", "y");
    CHECK_FALSE(untitled->readExternalBytes().has_value());
}

TEST_CASE("TextDocument snapshot cache invalidation", "[editor][document][snapshot]") {
    const std::shared_ptr<TextDocument> document =
        TextDocument::createUntitled("snap", "hello");
    const std::shared_ptr<const std::string> first = document->snapshot();
    const std::shared_ptr<const std::string> second = document->snapshot();
    CHECK(first == second);  // cached
    REQUIRE(first != nullptr);
    CHECK(*first == "hello");

    document->insertText(document->length(), "!");
    const std::shared_ptr<const std::string> third = document->snapshot();
    CHECK(third != first);
    CHECK(*third == "hello!");
    CHECK(*first == "hello");  // immutable copy keeps the old text
}

TEST_CASE("TextDocument saveAs, reload and read-only behaviour", "[editor][document]") {
    TempDirectory temp;
    const std::shared_ptr<TextDocument> document =
        TextDocument::createUntitled("Untitled-1", "draft text");
    REQUIRE(document != nullptr);
    const std::string draftId = document->draftId();

    const std::filesystem::path target = temp.path() / L"Untitled-1.cpp";
    std::string error;
    REQUIRE(document->saveAs(target, &error));
    CHECK_FALSE(document->isUntitled());
    CHECK(document->path() == target);
    CHECK(document->language() == npide::LanguageId::Cpp);
    CHECK(document->draftId() == draftId);  // draft identity survives saveAs
    CHECK_FALSE(document->modified());
    CHECK(ReadTextFile(target) == "draft text");

    // save() on an untitled document is an error, not a crash.
    const std::shared_ptr<TextDocument> untitled = TextDocument::createUntitled("Untitled-2");
    std::string untitledError;
    CHECK_FALSE(untitled->save(&untitledError));
    CHECK_FALSE(untitledError.empty());

    // Reload resets the buffer and the undo history.
    REQUIRE(WriteTextFile(target, "external content"));
    document->insertText(0, "local edit ");
    CHECK(document->canUndo());
    REQUIRE(document->reload(&error));
    CHECK(RawBuffer(*document) == "external content");
    CHECK_FALSE(document->canUndo());
    CHECK_FALSE(document->modified());

    // Read-only documents reject edits and saves.
    document->setReadOnly(true);
    CHECK(document->readOnly());
    document->insertText(0, "nope");
    CHECK(RawBuffer(*document) == "external content");
    std::string readOnlyError;
    CHECK_FALSE(document->save(&readOnlyError));
    CHECK_FALSE(readOnlyError.empty());
}

TEST_CASE("TextDocument fromText and listeners", "[editor][document][listeners]") {
    const std::shared_ptr<TextDocument> document = TextDocument::createUntitled("listeners", "body");
    REQUIRE(document != nullptr);
    std::size_t changeCount = 0;
    std::size_t stateCount = 0;
    const npide::Size changeToken =
        document->addChangeListener([&changeCount](const npide::DocumentChange& change) {
            ++changeCount;
            CHECK(change.newRevision >= change.oldRevision);
        });
    const npide::Size stateToken = document->addStateListener([&stateCount] { ++stateCount; });
    CHECK(changeToken != 0);
    CHECK(stateToken != 0);

    document->insertText(0, "X");
    CHECK(changeCount == 1);
    CHECK(stateCount >= 1);
    document->removeChangeListener(changeToken);
    document->removeStateListener(stateToken);
    const std::size_t changeAfterRemove = changeCount;
    document->insertText(0, "Y");
    CHECK(changeCount == changeAfterRemove);

    npide::TextMetadata metadata;
    metadata.encoding = EncodingKind::Utf8Bom;
    metadata.lineEnding = LineEnding::Crlf;
    const std::shared_ptr<TextDocument> restored =
        TextDocument::fromText(PathFromUtf8("C:\\work\\restored.cpp"), "restored\r\ntext\r\n",
                               metadata, nullptr);
    REQUIRE(restored != nullptr);
    CHECK(restored->encoding() == EncodingKind::Utf8Bom);
    CHECK(restored->lineEnding() == LineEnding::Crlf);
    CHECK(restored->language() == npide::LanguageId::Cpp);
    CHECK(RawBuffer(*restored) == "restored\r\ntext\r\n");
    CHECK_FALSE(restored->modified());
}

TEST_CASE("TextDocument maps large files and keeps them editable",
          "[editor][document][large]") {
    TempDirectory temp;
    const std::filesystem::path path = temp.path() / L"large.txt";
    // > limits::kLargeFileBytes (20 MB) so the mapped PieceTable path is used.
    std::string content;
    content.reserve(21u * 1024u * 1024u + 4096u);
    for (int line = 0; line < 1'000'000; ++line) {
        content += "0123456789abcdefghij";
        content += static_cast<char>(10);
    }
    REQUIRE(content.size() > 20u * 1024u * 1024u);
    const std::size_t originalSize = content.size();
    REQUIRE(WriteTextFile(path, content));
    content.clear();
    content.shrink_to_fit();

    std::string error;
    const std::shared_ptr<TextDocument> document = TextDocument::load(path, &error);
    REQUIRE(document != nullptr);
    CHECK(error.empty());
    CHECK(document->length() == originalSize);
    CHECK(document->lineCount() == 1'000'001);

    // Replace the first 10 bytes; the mapped buffer is promoted to heap
    // storage on the first mutation so the save can stay atomic.
    CHECK(document->buffer().isMapped());
    document->replaceRange(0, 10, "LARGE-FILE");
    CHECK(document->length() == originalSize);
    CHECK(document->buffer().text().rfind("LARGE-FILE", 0) == 0);
    CHECK_FALSE(document->buffer().isMapped());
    REQUIRE(document->save(&error));
    const std::string saved = ReadTextFile(path);
    REQUIRE(saved.size() == originalSize);
    CHECK(saved.rfind("LARGE-FILE", 0) == 0);
    CHECK_FALSE(document->modified());

    // Saving a pristine mapped document also succeeds (mapping released).
    const std::shared_ptr<TextDocument> pristine = TextDocument::load(path, &error);
    REQUIRE(pristine != nullptr);
    CHECK(pristine->buffer().isMapped());
    REQUIRE(pristine->save(&error));
}

TEST_CASE("SR-10 Quick Fix applies as one undo transaction before save",
          "[editor][document][sr10]") {
    TempDirectory temp;
    const std::filesystem::path path = temp.path() / L"quickfix.cpp";
    const std::string original = "int main() {\n    int value = 42\n}\n";
    REQUIRE(WriteTextFile(path, original));

    std::string error;
    const std::shared_ptr<TextDocument> document = TextDocument::load(path, &error);
    REQUIRE(document != nullptr);

    // Simulated "missing semicolon" quick fix: one transaction, one Ctrl+Z.
    const std::string text = RawBuffer(*document);
    const npide::Size lineEnd = text.find("42");
    REQUIRE(lineEnd != std::string::npos);
    std::vector<TextEdit> fixes;
    fixes.push_back(TextEdit{lineEnd + 2, 0, ";"});
    document->applyEdits(fixes, true);
    CHECK(RawBuffer(*document).find("42;") != std::string::npos);
    REQUIRE(document->undo());
    CHECK(RawBuffer(*document) == original);

    // Redo + save, then one more undo restores the pre-fix buffer.
    REQUIRE(document->redo());
    REQUIRE(document->save(&error));
    CHECK(ReadTextFile(path).find("42;") != std::string::npos);
    REQUIRE(document->undo());
    CHECK(RawBuffer(*document) == original);
}

// v1.0.1 R2.2 / SR-07: the whole persistence path must survive Chinese and
// Unicode-extended names byte-for-byte (no ACP '?' replacements).
TEST_CASE("TextDocument round-trips Chinese and Unicode paths", "[editor][document][utf8]") {
    TempDirectory temp;
    const std::filesystem::path directory = temp.path() / L"中文工程 目录";
    std::error_code ec;
    std::filesystem::create_directories(directory, ec);
    REQUIRE(std::filesystem::is_directory(directory));

    const std::filesystem::path file = directory / L"主程序 示例.cpp";
    REQUIRE(WriteTextFile(file, "int main() {\n    return 0;\n}\n"));

    std::string error;
    const std::shared_ptr<TextDocument> document = TextDocument::load(file, &error);
    REQUIRE(document != nullptr);
    CHECK(error.empty());
    CHECK(document->displayName() == npide::test::PathToUtf8(file.filename()));
    CHECK(document->displayName().find("主程序") != std::string::npos);
    CHECK(document->displayPath().find("中文工程 目录") != std::string::npos);
    CHECK(document->path() == file);

    document->insertText(document->length(), "// 中文注释\n");
    REQUIRE(document->save(&error));
    CHECK(document->path() == file);
    const std::string saved = ReadTextFile(file);
    CHECK(saved.find("// 中文注释") != std::string::npos);

    const std::shared_ptr<TextDocument> reloaded = TextDocument::load(file, &error);
    REQUIRE(reloaded != nullptr);
    CHECK(RawBuffer(*reloaded) == RawBuffer(*document));

    // saveAs to another Chinese name keeps the name intact as well.
    const std::filesystem::path renamed = directory / L"重命名 文件.cpp";
    REQUIRE(document->saveAs(renamed, &error));
    CHECK(std::filesystem::exists(renamed));
    CHECK(document->path() == renamed);
    CHECK(document->displayName() == npide::test::PathToUtf8(renamed.filename()));
}
