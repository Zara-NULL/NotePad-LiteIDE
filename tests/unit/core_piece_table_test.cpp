// SPDX-License-Identifier: MIT
// Unit tests for core/PieceTable and core/MappedFileLoader.
//
// The centrepiece is a differential test against a std::string reference model:
// 100,000 randomised insert / erase / undo / redo operations must stay byte
// identical, including the line start index and caret snapshots.
#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <random>
#include <string>
#include <string_view>
#include <vector>

#include "catch_amalgamated.hpp"
#include "core/Encoding.hpp"
#include "core/MappedFileLoader.hpp"
#include "core/PieceTable.hpp"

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

// Mirrors the published line model: a line starts at 0 and after every '\n',
// or after a '\r' that is not part of a CRLF pair.
std::vector<std::size_t> ComputeLineStarts(const std::string& text) {
    std::vector<std::size_t> starts;
    starts.push_back(0);
    for (std::size_t index = 0; index < text.size(); ++index) {
        if (text[index] == '\n') {
            starts.push_back(index + 1);
        } else if (text[index] == '\r' &&
                   (index + 1 == text.size() || text[index + 1] != '\n')) {
            starts.push_back(index + 1);
        }
    }
    return starts;
}

void CheckAgainstText(const PieceTable& table, const std::string& expected) {
    REQUIRE(table.length() == expected.size());
    REQUIRE(table.text() == expected);
    const std::vector<std::size_t> starts = ComputeLineStarts(expected);
    REQUIRE(table.lineCount() == starts.size());
    const std::size_t lineLimit = std::min<std::size_t>(starts.size(), 400);
    for (std::size_t line = 0; line < lineLimit; ++line) {
        const std::size_t start = starts[line];
        const std::size_t rawEnd = (line + 1 < starts.size()) ? starts[line + 1] : expected.size();
        std::size_t end = rawEnd;
        if (end > start && expected[end - 1] == '\n') {
            --end;
            if (end > start && expected[end - 1] == '\r') {
                --end;
            }
        } else if (end > start && expected[end - 1] == '\r') {
            --end;
        }
        REQUIRE(table.lineStart(line) == start);
        REQUIRE(table.lineRawEnd(line) == rawEnd);
        REQUIRE(table.lineEnd(line) == end);
        REQUIRE(table.lineText(line) == expected.substr(start, end - start));
        REQUIRE(table.lineOfOffset(start) == line);
    }
}

std::string MakeInitialText() {
    std::string text;
    for (int line = 0; line < 40; ++line) {
        text += "line ";
        text += std::to_string(line);
        text += ": \xE4\xB8\xAD\xE6\x96\x87 test \xF0\x9F\x98\x80";
        if (line % 3 == 0) {
            text += "\r\n";
        } else if (line % 3 == 1) {
            text += "\n";
        } else {
            text += "\r";
        }
    }
    return text;
}

struct RefEdit {
    std::size_t offset = 0;
    std::string removed;
    std::string inserted;
};

// std::string reference model mirroring the documented undo group semantics.
class ReferenceModel {
public:
    std::string text;
    std::vector<std::vector<RefEdit>> undoGroups;
    std::vector<std::vector<RefEdit>> redoGroups;
    bool grouping = false;
    bool hasOpenGroup = false;
    std::size_t openGroupIndex = 0;

    void Insert(std::size_t offset, const std::string& bytes) {
        if (offset > text.size()) {
            offset = text.size();
        }
        RefEdit edit;
        edit.offset = offset;
        edit.inserted = bytes;
        text.insert(offset, bytes);
        Record(edit);
    }

    void Erase(std::size_t offset, std::size_t length) {
        if (offset > text.size()) {
            offset = text.size();
        }
        length = std::min(length, text.size() - offset);
        if (length == 0) {
            return;
        }
        RefEdit edit;
        edit.offset = offset;
        edit.removed = text.substr(offset, length);
        text.erase(offset, length);
        Record(edit);
    }

    void Replace(std::size_t offset, std::size_t length, const std::string& bytes) {
        if (offset > text.size()) {
            offset = text.size();
        }
        length = std::min(length, text.size() - offset);
        if (length == 0 && bytes.empty()) {
            return;
        }
        RefEdit edit;
        edit.offset = offset;
        edit.removed = text.substr(offset, length);
        edit.inserted = bytes;
        text.replace(offset, length, bytes);
        Record(edit);
    }

    void BeginGroup() {
        if (grouping) {
            return;
        }
        grouping = true;
        hasOpenGroup = true;
        undoGroups.emplace_back();
        openGroupIndex = undoGroups.size() - 1;
    }

    void EndGroup() {
        if (!grouping) {
            return;
        }
        grouping = false;
        hasOpenGroup = false;
        if (undoGroups.back().empty()) {
            undoGroups.pop_back();
        } else {
            redoGroups.clear();
        }
    }

    void DropEmptyOpenGroup() {
        if (grouping && undoGroups.back().empty()) {
            undoGroups.pop_back();
        }
        grouping = false;
        hasOpenGroup = false;
    }

    bool Undo() {
        if (grouping) {
            DropEmptyOpenGroup();
        }
        if (undoGroups.empty()) {
            return false;
        }
        std::vector<RefEdit> group = std::move(undoGroups.back());
        undoGroups.pop_back();
        for (auto it = group.rbegin(); it != group.rend(); ++it) {
            if (!it->inserted.empty()) {
                text.erase(it->offset, it->inserted.size());
            }
            if (!it->removed.empty()) {
                text.insert(it->offset, it->removed);
            }
        }
        redoGroups.push_back(std::move(group));
        return true;
    }

    bool Redo() {
        if (grouping) {
            DropEmptyOpenGroup();
        }
        if (redoGroups.empty()) {
            return false;
        }
        std::vector<RefEdit> group = std::move(redoGroups.back());
        redoGroups.pop_back();
        for (const RefEdit& edit : group) {
            if (!edit.removed.empty()) {
                text.erase(edit.offset, edit.removed.size());
            }
            if (!edit.inserted.empty()) {
                text.insert(edit.offset, edit.inserted);
            }
        }
        undoGroups.push_back(std::move(group));
        return true;
    }

    std::size_t UndoDepth() const {
        std::size_t depth = undoGroups.size();
        if (grouping && hasOpenGroup && !undoGroups.empty() && !undoGroups.back().empty()) {
            // already counted
        }
        return depth;
    }

    bool CanUndo() const { return !undoGroups.empty(); }
    bool CanRedo() const { return !redoGroups.empty(); }

private:
    void Record(RefEdit edit) {
        if (grouping) {
            undoGroups.back().push_back(std::move(edit));
            return;
        }
        redoGroups.clear();
        undoGroups.push_back({std::move(edit)});
    }
};

const char* const kInsertAtoms[] = {"a",  "Z",  "0",   " ",   "-",  "\n", "\r\n",
                                    "\r", "\xE4\xB8\xAD", "\xF0\x9F\x98\x80",
                                    "abc", "\n\n", "\r\n\r\n"};

}  // namespace

TEST_CASE("Empty piece table has one empty line", "[core][piece_table]") {
    PieceTable table;
    CHECK(table.length() == 0);
    CHECK(table.empty());
    CHECK(table.text().empty());
    CHECK(table.lineCount() == 1);
    CHECK(table.lineStart(0) == 0);
    CHECK(table.lineEnd(0) == 0);
    CHECK(table.lineRawEnd(0) == 0);
    CHECK(table.lineText(0).empty());
    CHECK(table.lineOfOffset(0) == 0);
    CHECK(table.positionAt(0) == Position{0, 0});
    CHECK(table.offsetAt(Position{0, 0}) == 0);
    CHECK(table.offsetAt(Position{9, 9}) == 0);
    CHECK(table.chunkAt(0).empty());
    CHECK(table.charAt(0) == '\0');
    CHECK_FALSE(table.canUndo());
    CHECK_FALSE(table.canRedo());
    CHECK(table.undoDepth() == 0);
    CHECK_FALSE(table.isMapped());
    CHECK(table.statistics().find("pieces=") != std::string::npos);
}

TEST_CASE("Piece table tracks mixed EOL line boundaries", "[core][piece_table]") {
    PieceTable table("a\r\nb\rc\nd");
    CHECK(table.lineCount() == 4);
    CHECK(table.lineText(0) == "a");
    CHECK(table.lineText(1) == "b");
    CHECK(table.lineText(2) == "c");
    CHECK(table.lineText(3) == "d");
    CHECK(table.lineStart(1) == 3);
    CHECK(table.lineEnd(0) == 1);
    CHECK(table.lineRawEnd(0) == 3);

    PieceTable trailingNewline("a\n");
    CHECK(trailingNewline.lineCount() == 2);
    CHECK(trailingNewline.lineText(0) == "a");
    CHECK(trailingNewline.lineText(1) == "");
    CHECK(trailingNewline.lineStart(1) == 2);

    PieceTable trailingCr("a\r");
    CHECK(trailingCr.lineCount() == 2);
    CHECK(trailingCr.lineText(0) == "a");
    CHECK(trailingCr.lineStart(1) == 2);

    PieceTable onlyNewlines("\n\n\n");
    CHECK(onlyNewlines.lineCount() == 4);
    for (std::size_t line = 0; line < 4; ++line) {
        CHECK(onlyNewlines.lineText(line).empty());
    }
}

TEST_CASE("Piece table position and offset mapping", "[core][piece_table]") {
    const std::string text = "ab\r\ncd\nef";
    PieceTable table(text);
    const std::vector<std::size_t> starts = ComputeLineStarts(text);
    for (std::size_t offset = 0; offset <= text.size(); ++offset) {
        const Position position = table.positionAt(offset);
        auto upper = std::upper_bound(starts.begin(), starts.end(), offset);
        const std::size_t line =
            static_cast<std::size_t>(upper - starts.begin()) - 1;
        CHECK(position.line == line);
        CHECK(position.column == offset - starts[line]);
        // Columns inside the EOL bytes are not addressable through Position;
        // they clamp to the end of the visible line content.
        const std::size_t contentLength = table.lineEnd(line) - starts[line];
        if (position.column <= contentLength) {
            CHECK(table.offsetAt(position) == offset);
        } else {
            CHECK(table.offsetAt(position) == table.lineEnd(line));
        }
    }
    CHECK(table.positionAt(999) == table.positionAt(text.size()));
    CHECK(table.offsetAt(Position{999, 0}) == text.size());
    // Columns beyond the line content clamp to the end of that line.
    CHECK(table.offsetAt(Position{0, 99}) == 2);
}

TEST_CASE("Piece table edit boundaries and clamping", "[core][piece_table]") {
    PieceTable table;
    table.insert(0, "abc");
    CHECK(table.text() == "abc");
    table.insert(3, "def");
    CHECK(table.text() == "abcdef");
    table.insert(999, "!");
    CHECK(table.text() == "abcdef!");
    table.insert(0, ">");
    CHECK(table.text() == ">abcdef!");

    table.erase(0, 1);
    CHECK(table.text() == "abcdef!");
    table.erase(999, 2);  // clamped to no-op
    CHECK(table.text() == "abcdef!");
    table.erase(5, 99);
    CHECK(table.text() == "abcde");
    table.erase(2, 0);  // no-op
    CHECK(table.text() == "abcde");

    table.replace(1, 2, "XY");
    CHECK(table.text() == "aXYde");
    table.replace(0, 0, "start");
    CHECK(table.text() == "startaXYde");
    table.replace(0, 999, "");
    CHECK(table.text().empty());
    CHECK(table.lineCount() == 1);
}

TEST_CASE("Piece table undo / redo and grouping", "[core][piece_table]") {
    PieceTable table("base");
    const std::uint64_t initialRevision = table.revision();
    table.insert(4, "X");
    CHECK(table.text() == "baseX");
    CHECK(table.revision() > initialRevision);
    CHECK(table.canUndo());
    const std::uint64_t editSerial = table.undoSerial();
    CHECK(table.undo());
    CHECK(table.text() == "base");
    CHECK(table.undoSerial() > editSerial);
    CHECK_FALSE(table.canUndo());
    CHECK(table.canRedo());
    CHECK(table.redo());
    CHECK(table.text() == "baseX");

    // A new edit after undo clears the redo stack.
    CHECK(table.undo());
    table.insert(0, "Y");
    CHECK_FALSE(table.canRedo());

    // One transactional group is undone in a single step.
    table.reset("group");
    table.beginGroup();
    CHECK(table.grouping());
    table.insert(5, "-one");
    table.insert(9, "-two");
    table.erase(0, 1);
    table.endGroup();
    CHECK_FALSE(table.grouping());
    CHECK(table.undoDepth() == 1);
    CHECK(table.text() == "roup-one-two");
    CHECK(table.undo());
    CHECK(table.text() == "group");
    CHECK(table.redo());
    CHECK(table.text() == "roup-one-two");

    // Undo while a group is still open finalises the transaction first.
    table.reset("");
    table.beginGroup();
    table.insert(0, "ab");
    table.insert(2, "cd");
    CHECK(table.undo());
    CHECK(table.text().empty());
    CHECK(table.redo());
    CHECK(table.text() == "abcd");

    table.beginGroup();
    table.insert(4, "ef");
    table.endGroup();
    table.beginGroup();  // empty group must not create an undo entry
    table.endGroup();
    CHECK(table.undoDepth() == 2);
    table.clearUndo();
    CHECK(table.undoDepth() == 0);
    CHECK_FALSE(table.canUndo());
    CHECK_FALSE(table.canRedo());
}

TEST_CASE("Piece table caret snapshots travel with undo groups", "[core][piece_table]") {
    PieceTable table("hello");
    const Caret before{Position{0, 2}, Position{0, 2}};
    const Caret after{Position{0, 5}, Position{0, 5}};
    table.setPendingCaretSnapshot(before);
    table.beginGroup();
    table.insert(2, "XY");
    table.setPendingSelectionSnapshot(after);
    table.endGroup();
    CHECK(table.takeRestoredCaret() == std::nullopt);

    REQUIRE(table.undo());
    const std::optional<Caret> restoredBefore = table.takeRestoredCaret();
    REQUIRE(restoredBefore.has_value());
    CHECK(restoredBefore->position == before.position);
    CHECK(table.takeRestoredCaret() == std::nullopt);

    REQUIRE(table.redo());
    const std::optional<Caret> restoredAfter = table.takeRestoredCaret();
    REQUIRE(restoredAfter.has_value());
    CHECK(restoredAfter->position == after.position);

    // Single edit snapshot.
    PieceTable other("abc");
    const Caret caret{Position{0, 1}, Position{0, 3}};
    other.setPendingCaretSnapshot(caret);
    other.insert(1, "Z");
    REQUIRE(other.undo());
    const std::optional<Caret> single = other.takeRestoredCaret();
    REQUIRE(single.has_value());
    CHECK(single->position == caret.position);
    CHECK(single->anchor == caret.anchor);
}

TEST_CASE("Piece table disabled undo and reset", "[core][piece_table]") {
    PieceTable table;
    table.setUndoEnabled(false);
    table.insert(0, "abc");
    CHECK(table.text() == "abc");
    CHECK_FALSE(table.canUndo());
    CHECK_FALSE(table.undo());
    table.setUndoEnabled(true);
    table.insert(3, "d");
    CHECK(table.canUndo());
    CHECK(table.undo());
    CHECK(table.text() == "abc");

    table.reset("fresh\ntext");
    CHECK(table.text() == "fresh\ntext");
    CHECK_FALSE(table.canUndo());
    CHECK(table.revision() > 1);
    table.reset("");
    CHECK(table.empty());
    CHECK(table.lineCount() == 1);
}

TEST_CASE("Piece table chunk iteration is zero copy and consistent", "[core][piece_table]") {
    PieceTable table("0123456789");
    table.insert(5, "ABCDE");
    table.erase(2, 3);
    const std::string expected = table.text();

    // Walk the buffer chunk by chunk using chunkAt.
    std::string rebuilt;
    std::size_t offset = 0;
    while (offset < table.length()) {
        std::size_t chunkStart = 0;
        const std::string_view chunk = table.chunkAt(offset, &chunkStart);
        REQUIRE_FALSE(chunk.empty());
        REQUIRE(chunkStart + chunk.size() > offset);
        rebuilt.append(chunk.data(), chunk.size());
        offset = chunkStart + chunk.size();
        CHECK(offset > 0);
    }
    CHECK(rebuilt == expected);

    // forEachChunk must produce exactly textRange.
    for (std::size_t start = 0; start < expected.size(); start += 3) {
        const std::size_t length = std::min<std::size_t>(7, expected.size() - start);
        std::string collected;
        std::size_t position = 0;
        table.forEachChunk(start, length, [&collected, &position](std::string_view chunk) {
            CHECK_FALSE(chunk.empty());
            collected.append(chunk.data(), chunk.size());
            ++position;
        });
        CHECK(position > 0);
        CHECK(collected == table.textRange(start, length));
        CHECK(collected == expected.substr(start, length));
    }
    CHECK(table.textRange(0, 0).empty());
    CHECK(table.textRange(999, 10).empty());
    CHECK(table.charAt(0) == expected[0]);
    CHECK(table.charAt(table.length()) == '\0');
}

TEST_CASE("Piece table line index survives targeted splices", "[core][piece_table]") {
    struct SpliceCase {
        const char* initial;
        std::size_t offset;
        std::size_t removed;
        const char* inserted;
    };
    const SpliceCase cases[] = {
        {"a\r\nb", 1, 0, "\n"},          // creates CR LF LF? "\n\r\nb"? no: a \n \r \n b
        {"a\r\nb", 2, 1, ""},            // remove LF -> CR only
        {"a\rb", 2, 0, "\n"},            // \r followed by inserted \n -> CRLF merge
        {"a\r", 2, 0, "\n"},             // CR at EOF then LF
        {"a\r\n", 3, 0, "\r"},           // trailing CR
        {"abc", 1, 0, "\r\n"},           // insert CRLF in the middle
        {"a\nb\nc", 2, 1, ""},           // remove LF
        {"a\nb\nc", 1, 1, "\r"},         // LF -> CR
        {"", 0, 0, "a\r\nb"},
        {"a\r\nb\r\nc", 0, 3, ""},
        {"a\r\nb\r\nc", 3, 3, ""},
        {"x\ry", 1, 1, "\n"},            // replace CR with LF
        {"x\r\ny", 1, 1, "\r"},          // CRLF -> CR
        {"x\n\ny", 1, 1, "\r\n"},        // LF -> CRLF
        {"a", 0, 1, "\r\n\r"},
    };
    for (const SpliceCase& splice : cases) {
        PieceTable table(splice.initial);
        std::string expected = splice.initial;
        table.replace(splice.offset, splice.removed, splice.inserted);
        expected.replace(splice.offset, splice.removed, splice.inserted);
        INFO("initial=" << splice.initial << " offset=" << splice.offset
                        << " removed=" << splice.removed << " inserted=" << splice.inserted);
        CheckAgainstText(table, expected);
    }

    // A longer, deterministic random walk over small buffers with newline soup.
    std::mt19937 rng(20261123);
    std::string text;
    PieceTable table;
    for (int step = 0; step < 500; ++step) {
        const std::size_t offset =
            text.empty() ? 0 : static_cast<std::size_t>(rng() % (text.size() + 1));
        const int action = static_cast<int>(rng() % 3);
        if (action == 0) {
            const std::string_view atom =
                kInsertAtoms[rng() % (sizeof(kInsertAtoms) / sizeof(kInsertAtoms[0]))];
            table.insert(offset, atom);
            text.insert(offset, atom);
        } else {
            const std::size_t length =
                text.size() - offset == 0 ? 0 : static_cast<std::size_t>(rng() % 4);
            table.erase(offset, length);
            text.erase(offset, std::min(length, text.size() - offset));
        }
        if (step % 7 == 0) {
            CheckAgainstText(table, text);
        }
    }
    CheckAgainstText(table, text);
}

TEST_CASE("Piece table matches std::string over 100k random operations", "[core][piece_table]") {
    const std::string initial = MakeInitialText();
    PieceTable table(initial);
    ReferenceModel model;
    model.text = initial;

    std::mt19937 rng(0x5EED1234u);
    const auto randomOffset = [&model, &rng]() -> std::size_t {
        if (model.text.empty()) {
            return 0;
        }
        return static_cast<std::size_t>(rng() % (model.text.size() + 1));
    };
    std::size_t appliedOperations = 0;
    for (int step = 0; step < 100000; ++step) {
        const int action = static_cast<int>(rng() % 100);
        const bool forceGrow = model.text.size() < 512;
        const bool forceShrink = model.text.size() > 8192;
        if (!model.grouping && action < 6 && appliedOperations > 10) {
            // Open a short transaction.
            const int edits = 1 + static_cast<int>(rng() % 4);
            model.BeginGroup();
            table.beginGroup();
            for (int edit = 0; edit < edits; ++edit) {
                const int inner = static_cast<int>(rng() % 3);
                if (inner == 0 && !forceShrink) {
                    const std::string_view atom =
                        kInsertAtoms[rng() % (sizeof(kInsertAtoms) / sizeof(kInsertAtoms[0]))];
                    const std::size_t offset = randomOffset();
                    table.insert(offset, atom);
                    model.Insert(offset, std::string(atom));
                } else {
                    const std::size_t offset = randomOffset();
                    const std::size_t length =
                        model.text.empty()
                            ? 0
                            : std::min<std::size_t>(6, model.text.size() - offset);
                    table.erase(offset, length);
                    model.Erase(offset, length);
                }
            }
            table.endGroup();
            model.EndGroup();
            ++appliedOperations;
        } else if ((action < 40 || forceGrow) && !forceShrink) {
            const std::string_view atom =
                kInsertAtoms[rng() % (sizeof(kInsertAtoms) / sizeof(kInsertAtoms[0]))];
            const std::size_t offset = randomOffset();
            table.insert(offset, atom);
            model.Insert(offset, std::string(atom));
            ++appliedOperations;
        } else if (action < 78) {
            const std::size_t offset = randomOffset();
            const std::size_t maxLength =
                model.text.empty() ? 0 : model.text.size() - offset;
            const std::size_t length =
                maxLength == 0 ? 0 : static_cast<std::size_t>(rng() % (maxLength + 1));
            table.erase(offset, length);
            model.Erase(offset, length);
            ++appliedOperations;
        } else if (action < 90) {
            const bool expectedUndo = model.CanUndo();
            REQUIRE(table.canUndo() == expectedUndo);
            const bool undone = table.undo();
            REQUIRE(undone == model.Undo());
            ++appliedOperations;
        } else if (action < 97) {
            const bool expectedRedo = model.CanRedo();
            REQUIRE(table.canRedo() == expectedRedo);
            const bool redone = table.redo();
            REQUIRE(redone == model.Redo());
            ++appliedOperations;
        } else {
            const std::size_t offset = randomOffset();
            const std::size_t length =
                model.text.size() - offset == 0
                    ? 0
                    : std::min<std::size_t>(4, model.text.size() - offset);
            const std::string_view atom = kInsertAtoms[rng() % (sizeof(kInsertAtoms) /
                                                               sizeof(kInsertAtoms[0]))];
            table.replace(offset, length, atom);
            model.Replace(offset, length, std::string(atom));
            ++appliedOperations;
        }

        if (step % 25 == 0) {
            REQUIRE(table.text() == model.text);
            REQUIRE(table.canUndo() == model.CanUndo());
            REQUIRE(table.canRedo() == model.CanRedo());
            const std::size_t probe = randomOffset();
            const Position position = table.positionAt(probe);
            const std::vector<std::size_t> starts = ComputeLineStarts(model.text);
            REQUIRE(position.line < starts.size());
            const std::size_t contentLength =
                table.lineEnd(position.line) - table.lineStart(position.line);
            if (position.column <= contentLength) {
                REQUIRE(table.offsetAt(position) == probe);
            } else {
                REQUIRE(table.offsetAt(position) == table.lineEnd(position.line));
            }
        }
        if (step % 250 == 0) {
            CheckAgainstText(table, model.text);
        }
    }
    CheckAgainstText(table, model.text);
    REQUIRE(table.text() == model.text);
    const std::string finalText = model.text;

    // Drain the entire undo history, checking byte equality at every step.
    std::size_t undoCount = 0;
    while (table.canUndo()) {
        REQUIRE(model.CanUndo());
        REQUIRE(table.undo());
        REQUIRE(model.Undo());
        REQUIRE(table.text() == model.text);
        ++undoCount;
        REQUIRE(undoCount <= 200000);
    }
    REQUIRE_FALSE(model.CanUndo());
    CHECK(table.text() == initial);
    CHECK(model.text == initial);

    // Replay everything again.
    std::size_t redoCount = 0;
    while (table.canRedo()) {
        REQUIRE(table.redo());
        ++redoCount;
        REQUIRE(redoCount <= 200000);
    }
    CHECK(table.text() == finalText);
    CHECK(redoCount == undoCount);
    CHECK(table.undoSerial() > 0);
    CHECK(appliedOperations == 100000);
}

TEST_CASE("Mapped file loader maps 100 MB quickly with zero copy", "[core][piece_table][mapped][perf]") {
    const std::filesystem::path temp = MakeTempDirectory("mapped");
    REQUIRE_FALSE(temp.empty());
    const std::filesystem::path file = temp / L"large.log";
    const std::size_t blockSize = 1024 * 1024;
    const int blockCount = 100;
    std::string block(blockSize, 'x');
    for (std::size_t index = 63; index < blockSize; index += 64) {
        block[index] = '\n';
    }
    const std::size_t expectedBreaks = (blockSize / 64) * static_cast<std::size_t>(blockCount);
    {
        std::ofstream stream(file, std::ios::binary | std::ios::trunc);
        REQUIRE(stream.good());
        for (int index = 0; index < blockCount; ++index) {
            stream.write(block.data(), static_cast<std::streamsize>(block.size()));
        }
    }

    const auto start = std::chrono::steady_clock::now();
    std::string error;
    LoadedFile loaded = LoadFileBytes(WideToUtf8(file.wstring()), 8u * 1024u * 1024u, &error);
    REQUIRE(loaded.ok);
    REQUIRE(loaded.mapped);
    REQUIRE(loaded.mapping != nullptr);
    std::unique_ptr<PieceTable> table = std::make_unique<PieceTable>(loaded.mapping);
    const auto finished = std::chrono::steady_clock::now();
    const double elapsedMs =
        std::chrono::duration<double, std::milli>(finished - start).count();
    INFO("100 MB mapped load+construct: " << elapsedMs << " ms");
    CHECK(elapsedMs < 300.0);
    CHECK(loaded.size == 100ull * 1024ull * 1024ull);
    CHECK(table->length() == loaded.size);
    CHECK(table->isMapped());
    CHECK(loaded.mapping->valid());

    // Zero copy: the first chunk comes straight from the mapping.
    std::size_t chunkStart = 0;
    const std::string_view firstChunk = table->chunkAt(0, &chunkStart);
    CHECK(chunkStart == 0);
    INFO("zero copy first chunk: size=" << firstChunk.size());
    CHECK(chunkStart == 0);
    CHECK(static_cast<const void*>(firstChunk.data()) ==
          static_cast<const void*>(loaded.mapping->data()));

    CHECK(table->textRange(0, 64) == block.substr(0, 64));
    CHECK(table->textRange(table->length() - 64, 64) == block.substr(blockSize - 64, 64));
    CHECK(table->charAt(63) == '\n');

    const auto lineStart = std::chrono::steady_clock::now();
    const std::size_t lines = table->lineCount();
    const double lineMs =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - lineStart)
            .count();
    INFO("100 MB lazy line index build: " << lineMs << " ms, lines=" << lines);
    INFO("100 MB load+construct+line index: " << (elapsedMs + lineMs) << " ms");
    CHECK(lines == expectedBreaks + 1);  // file ends with a newline -> trailing empty line
#ifdef NDEBUG
    // AC-01 (Release): the whole 100 MB open path including the line index
    // must finish below 300 ms so the first scrollable frame is not blocked.
    CHECK(elapsedMs + lineMs < 300.0);
    CHECK(lineMs < 250.0);
#endif
    CHECK(table->lineStart(lines - 1) == loaded.size);  // empty trailing line at EOF
    CHECK(table->lineText(0) == block.substr(0, 63));

    table.reset();
    loaded = LoadedFile{};
    std::error_code removeError;
    std::filesystem::remove_all(temp, removeError);
}

TEST_CASE("Piece table edits stay under the latency budget", "[core][piece_table][perf]") {
    std::string content;
    content.reserve(1024 * 1024);
    for (int line = 0; line < 20000; ++line) {
        content += "int value";
        content += std::to_string(line);
        content += " = 0; // 涓枃 latency test\n";
    }
    PieceTable table(content);
    table.lineCount();  // build the index up front
    std::mt19937 rng(42);
    constexpr int kOperations = 2000;
    double totalMs = 0.0;
    for (int step = 0; step < kOperations; ++step) {
        const std::size_t offset = static_cast<std::size_t>(rng() % (table.length() + 1));
        const auto start = std::chrono::steady_clock::now();
        if (step % 2 == 0) {
            table.insert(offset, "x");
        } else {
            const std::size_t length =
                std::min<std::size_t>(4, table.length() - offset);
            table.erase(offset, length);
        }
        totalMs += std::chrono::duration<double, std::milli>(
                       std::chrono::steady_clock::now() - start)
                       .count();
    }
    const double averageMs = totalMs / static_cast<double>(kOperations);
    INFO("average random insert/erase latency: " << averageMs << " ms");
    CHECK(averageMs < 2.0);
    CHECK(table.undoDepth() > 0);
}
