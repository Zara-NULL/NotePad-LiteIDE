// SPDX-License-Identifier: MIT
// Piece table text buffer (FR-01 / NP-04).
//
// Layout: append-only "original" buffer (whole file, possibly a read-only
// memory mapping) + append-only "add" buffer. Pieces reference either one.
// A sorted vector of line start offsets provides O(log n) line lookup and is
// spliced incrementally on every edit.
//
// Undo model: grouped edit transactions. Each group stores the forward edits
// so it can be inverted byte-exactly (NFR-05 / SV-10).
//
// Threading: NOT thread-safe. The UI thread owns it; background consumers get
// immutable snapshots (see TextDocument::Snapshot()).
#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "core/Types.hpp"

namespace npide {

class MappedFile;

// Reads a file into either a small in-memory std::string or a read-only mapping.
// `mappingThreshold` is the size above which mapping is preferred.
struct LoadedFile {
    std::shared_ptr<const std::string> smallText;
    std::shared_ptr<MappedFile> mapping;
    std::uint64_t size = 0;
    bool mapped = false;
    bool ok = false;
};

LoadedFile LoadFileBytes(const std::string& path, Size mappingThreshold, std::string* error);

class PieceTable {
public:
    PieceTable();
    explicit PieceTable(std::string initialText);
    explicit PieceTable(std::shared_ptr<const std::string> initialText);
    explicit PieceTable(std::shared_ptr<MappedFile> mapping);
    ~PieceTable();

    PieceTable(const PieceTable&) = delete;
    PieceTable& operator=(const PieceTable&) = delete;
    PieceTable(PieceTable&&) noexcept;
    PieceTable& operator=(PieceTable&&) noexcept;

    // ---- content access -------------------------------------------------
    Size length() const noexcept;
    bool empty() const noexcept;
    Size memoryUsage() const noexcept;
    bool isMapped() const noexcept;

    std::string text() const;
    std::string textRange(Size offset, Size length) const;
    char charAt(Size offset) const noexcept;

    // Zero-copy read: fills `chunkStart` with the offset of the returned view.
    std::string_view chunkAt(Size offset, Size* chunkStart = nullptr) const;
    // Streams the given range as consecutive string_views (no allocation).
    void forEachChunk(Size offset, Size length,
                      const std::function<void(std::string_view)>& sink) const;

    // ---- line index -----------------------------------------------------
    Size lineCount() const noexcept;      // empty buffer -> 1 line
    Size lineStart(Size line) const;      // byte offset of line start
    Size lineEnd(Size line) const;        // byte offset before CR/LF
    Size lineRawEnd(Size line) const;     // byte offset after CR/LF
    std::string lineText(Size line) const;  // without EOL
    Size lineOfOffset(Size offset) const;

    Position positionAt(Size offset) const;
    Size offsetAt(Position position) const;

    // ---- mutation -------------------------------------------------------
    // All mutations coalesce into the currently open undo group (or a new
    // single-edit group when none is open).
    void insert(Size offset, std::string_view utf8);
    void erase(Size offset, Size length);
    void replace(Size offset, Size length, std::string_view utf8);
    // Replaces the whole buffer and clears undo history (used by reload).
    void reset(std::string text);

    // ---- undo / redo ----------------------------------------------------
    void beginGroup();
    void endGroup();
    bool grouping() const noexcept;
    void setUndoEnabled(bool enabled);
    bool undoEnabled() const noexcept;

    bool canUndo() const noexcept;
    bool canRedo() const noexcept;
    bool undo();
    bool redo();
    void clearUndo();
    Size undoDepth() const noexcept;
    Size redoDepth() const noexcept;

    // Caret state attached to the next undo group so the view can restore it.
    void setPendingCaretSnapshot(const Caret& caret);
    void setPendingSelectionSnapshot(const Caret& caret);
    // After a successful undo()/redo(), returns the caret to restore (if any).
    std::optional<Caret> takeRestoredCaret();

    std::uint64_t revision() const noexcept { return revision_; }
    // Incremented on every undo/redo so views can distinguish user edits.
    std::uint64_t undoSerial() const noexcept { return undoSerial_; }

    // Approximate number of allocated bytes (benchmark / status bar).
    std::string statistics() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
    std::uint64_t revision_ = 1;
    std::uint64_t undoSerial_ = 0;
};

}  // namespace npide
