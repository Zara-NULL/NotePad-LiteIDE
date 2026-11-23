// SPDX-License-Identifier: MIT
// NotePad-LiteIDE - piece table text buffer (FR-01 / NP-04 / NFR-05).
//
// Layout: an append-only original buffer (owned std::string or read-only memory
// mapping, zero copy) plus an append-only "add" buffer. Pieces reference either
// buffer. Line starts live in a sorted vector that is spliced incrementally on
// every edit (the header contract requires the vector representation).
//
// Undo model: grouped transactions storing the forward edits (removed bytes +
// inserted bytes) so they can be inverted byte-exactly (SV-10).
#include "core/PieceTable.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <deque>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "core/MappedFileLoader.hpp"
#include "core/StringUtil.hpp"
#include "security/Limits.hpp"

namespace npide {

struct PieceTable::Impl {
    struct Piece {
        Size start = 0;
        Size length = 0;
        bool fromAdd = false;
    };

    struct EditRecord {
        Size offset = 0;
        std::string removed;
        std::string inserted;
    };

    struct UndoGroup {
        std::vector<EditRecord> edits;
        std::optional<Caret> caretBefore;
        std::optional<Caret> caretAfter;
    };

    // Piece vector compaction: after this many pieces the buffer is
    // consolidated into a fresh original buffer (O(n) copy amortised over many
    // edits).
    static constexpr std::size_t kPieceCompactThreshold = 512;
    // Mapped originals are zero-copy by design; compacting them would copy the
    // whole (possibly 100 MB) file, so only do that when truly pathological.
    static constexpr std::size_t kMappedPieceCompactThreshold = 65536;

    std::shared_ptr<const std::string> originalText;
    std::shared_ptr<MappedFile> mapping;
    std::string addBuffer;
    std::vector<Piece> pieces;
    Size length = 0;

    // Lazily built line start vector; [0] == 0 once built. An empty buffer has
    // one (empty) line.
    std::vector<Size> lineStarts;
    bool lineIndexValid = false;

    std::deque<UndoGroup> undoStack;
    std::deque<UndoGroup> redoStack;
    std::optional<UndoGroup> openGroup;
    int groupDepth = 0;
    bool grouping = false;
    bool undoEnabled = true;
    std::optional<Caret> pendingCaret;
    std::optional<Caret> restoredCaret;

    const char* OriginalData() const noexcept {
        if (mapping != nullptr) {
            return mapping->data();
        }
        if (originalText != nullptr) {
            return originalText->data();
        }
        return nullptr;
    }

    Size OriginalSize() const noexcept {
        if (mapping != nullptr) {
            return mapping->size();
        }
        if (originalText != nullptr) {
            return originalText->size();
        }
        return 0;
    }

    bool isMapped() const noexcept { return mapping != nullptr; }

    static std::string_view PieceView(const Impl& self, const Piece& piece);
    static Size Locate(const Impl& self, Size offset, Size* pieceStart);
    static char CharAtRaw(const Impl& self, Size offset) noexcept;
    static void MergeWithPrevious(Impl& self, Size index);
    static void MergeWithNext(Impl& self, Size index);
    static void InsertPieces(Impl& self, Size offset, std::string_view text);
    static void ErasePieces(Impl& self, Size offset, Size length);
    static void RebuildLineStarts(Impl& self);
    static void EnsureLineIndex(Impl& self);
    static void SpliceLineStarts(Impl& self, Size offset, Size removedLength,
                                 std::string_view inserted, Size oldLength);
    static void MaybeCompact(Impl& self);
    static void ReplaceRaw(Impl& self, Size offset, Size removedLength, std::string_view inserted,
                           std::string* removedOut);
    static void ApplyForward(Impl& self, const EditRecord& record);
    static void ApplyReverse(Impl& self, const EditRecord& record);
    static void FinalizeOpenGroup(Impl& self);
};

// ---------------------------------------------------------------- helpers

std::string_view PieceTable::Impl::PieceView(const Impl& self, const Piece& piece) {
    if (piece.length == 0) {
        return {};
    }
    if (piece.fromAdd) {
        return std::string_view(self.addBuffer.data() + piece.start, piece.length);
    }
    const char* base = self.OriginalData();
    if (base == nullptr) {
        return {};
    }
    return std::string_view(base + piece.start, piece.length);
}

Size PieceTable::Impl::Locate(const Impl& self, Size offset, Size* pieceStart) {
    Size position = 0;
    for (Size index = 0; index < self.pieces.size(); ++index) {
        const Piece& piece = self.pieces[index];
        if (offset < position + piece.length) {
            if (pieceStart != nullptr) {
                *pieceStart = position;
            }
            return index;
        }
        position += piece.length;
    }
    if (pieceStart != nullptr) {
        *pieceStart = position;
    }
    return self.pieces.size();
}

char PieceTable::Impl::CharAtRaw(const Impl& self, Size offset) noexcept {
    if (offset >= self.length) {
        return '\0';
    }
    Size position = 0;
    for (const Piece& piece : self.pieces) {
        if (offset < position + piece.length) {
            const std::string_view view = PieceView(self, piece);
            return view[offset - position];
        }
        position += piece.length;
    }
    return '\0';
}

void PieceTable::Impl::MergeWithPrevious(Impl& self, Size index) {
    if (index == 0 || index >= self.pieces.size()) {
        return;
    }
    Piece& previous = self.pieces[index - 1];
    Piece& current = self.pieces[index];
    if (previous.fromAdd == current.fromAdd &&
        previous.start + previous.length == current.start) {
        previous.length += current.length;
        self.pieces.erase(self.pieces.begin() + static_cast<std::ptrdiff_t>(index));
    }
}

void PieceTable::Impl::MergeWithNext(Impl& self, Size index) {
    if (index + 1 >= self.pieces.size()) {
        return;
    }
    Piece& current = self.pieces[index];
    Piece& next = self.pieces[index + 1];
    if (current.fromAdd == next.fromAdd && current.start + current.length == next.start) {
        current.length += next.length;
        self.pieces.erase(self.pieces.begin() + static_cast<std::ptrdiff_t>(index + 1));
    }
}

void PieceTable::Impl::InsertPieces(Impl& self, Size offset, std::string_view text) {
    if (text.empty()) {
        return;
    }
    const Size addStart = self.addBuffer.size();
    self.addBuffer.append(text);

    Size pieceStart = 0;
    Size index = Locate(self, offset, &pieceStart);
    Size insertAt = index;
    if (index < self.pieces.size() && pieceStart < offset) {
        Piece& piece = self.pieces[index];
        const Size leftLength = offset - pieceStart;
        const Size rightLength = piece.length - leftLength;
        Piece right;
        right.start = piece.start + leftLength;
        right.length = rightLength;
        right.fromAdd = piece.fromAdd;
        piece.length = leftLength;
        self.pieces.insert(self.pieces.begin() + static_cast<std::ptrdiff_t>(index + 1), right);
        insertAt = index + 1;
    }
    Piece inserted;
    inserted.start = addStart;
    inserted.length = text.size();
    inserted.fromAdd = true;
    self.pieces.insert(self.pieces.begin() + static_cast<std::ptrdiff_t>(insertAt), inserted);
    self.length += text.size();

    // Normalise: adjacent pieces from the same source that are also contiguous
    // in that source must be merged.
    const std::size_t beforeMerge = self.pieces.size();
    MergeWithPrevious(self, insertAt);
    Size mergedIndex = insertAt;
    if (self.pieces.size() != beforeMerge) {
        mergedIndex = insertAt - 1;
    }
    MergeWithNext(self, mergedIndex);
}

void PieceTable::Impl::ErasePieces(Impl& self, Size offset, Size length) {
    if (length == 0) {
        return;
    }
    const Size eraseEnd = offset + length;
    Size position = 0;
    Size index = 0;
    while (index < self.pieces.size()) {
        const Piece piece = self.pieces[index];
        const Size start = position;
        const Size end = start + piece.length;
        if (end <= offset) {
            position = end;
            ++index;
            continue;
        }
        if (start >= eraseEnd) {
            break;
        }
        const Size overlapStart = std::max(start, offset);
        const Size overlapEnd = std::min(end, eraseEnd);
        const Size leftLength = overlapStart - start;
        const Size rightLength = end - overlapEnd;
        if (leftLength == 0 && rightLength == 0) {
            self.pieces.erase(self.pieces.begin() + static_cast<std::ptrdiff_t>(index));
            position = end;
            continue;  // the next piece now lives at `index`
        }
        if (leftLength > 0 && rightLength > 0) {
            Piece right;
            right.start = piece.start + (overlapEnd - start);
            right.length = rightLength;
            right.fromAdd = piece.fromAdd;
            self.pieces[index].length = leftLength;
            self.pieces.insert(self.pieces.begin() + static_cast<std::ptrdiff_t>(index + 1), right);
            break;  // erase range fully consumed
        }
        if (leftLength > 0) {
            self.pieces[index].length = leftLength;
            position = end;  // the next piece still starts at the old end
            ++index;
            continue;
        }
        // leftLength == 0, rightLength > 0: trim the front of this piece.
        self.pieces[index].start += (overlapEnd - start);
        self.pieces[index].length = rightLength;
        break;  // erase range fully consumed
    }
    self.length -= length;
}

void PieceTable::Impl::RebuildLineStarts(Impl& self) {
    self.lineStarts.clear();
    // AC-01: a 100 MB log is ~1.6M lines. Reserve up front (average line
    // length estimated at 64 bytes) to avoid repeated reallocations.
    self.lineStarts.reserve(
        std::max<std::size_t>(self.length / 64u + 16u, static_cast<std::size_t>(8)));
    self.lineStarts.push_back(0);
    Size position = 0;
    for (const Piece& piece : self.pieces) {
        const std::string_view view = PieceView(self, piece);
        const char* const data = view.data();
        const Size size = view.size();
        if (size == 0) {
            continue;
        }
        // The vast majority of files are LF or CRLF only. When a piece holds
        // no CR at all the scan is a pure memchr(0x0A) loop: one call per line
        // and no per-byte branch.
        const bool hasCarriageReturn = std::memchr(data, '\r', size) != nullptr;
        if (!hasCarriageReturn) {
            Size index = 0;
            while (index < size) {
                const void* const newlinePtr = std::memchr(data + index, '\n', size - index);
                if (newlinePtr == nullptr) {
                    break;
                }
                const Size newlineOffset =
                    static_cast<Size>(static_cast<const char*>(newlinePtr) - data);
                self.lineStarts.push_back(position + newlineOffset + 1);
                index = newlineOffset + 1;
            }
            position += size;
            continue;
        }
        // General path: CR / LF / CRLF. Lone CRs are scanned inside the current
        // line segment only, so the whole pass stays O(n) on huge files.
        Size index = 0;
        while (index < size) {
            const void* const newlinePtr = std::memchr(data + index, '\n', size - index);
            const Size segmentEnd = newlinePtr != nullptr
                                        ? static_cast<Size>(static_cast<const char*>(newlinePtr) -
                                                            data)
                                        : size;
            Size cursor = index;
            while (cursor < segmentEnd) {
                const void* const carriageReturnPtr =
                    std::memchr(data + cursor, '\r', segmentEnd - cursor);
                if (carriageReturnPtr == nullptr) {
                    break;
                }
                const Size carriageReturnOffset =
                    static_cast<Size>(static_cast<const char*>(carriageReturnPtr) - data);
                const Size globalPosition = position + carriageReturnOffset;
                // CRLF is reported as one break when the LF is visited next.
                bool nextIsLf = false;
                if (carriageReturnOffset + 1 < size) {
                    nextIsLf = data[carriageReturnOffset + 1] == '\n';
                } else if (globalPosition + 1 < self.length) {
                    nextIsLf = CharAtRaw(self, globalPosition + 1) == '\n';
                }
                if (!nextIsLf) {
                    self.lineStarts.push_back(globalPosition + 1);
                }
                cursor = carriageReturnOffset + 1;
            }
            if (newlinePtr == nullptr) {
                break;
            }
            const Size newlineOffset =
                static_cast<Size>(static_cast<const char*>(newlinePtr) - data);
            self.lineStarts.push_back(position + newlineOffset + 1);
            index = newlineOffset + 1;
        }
        position += size;
    }
    self.lineIndexValid = true;
}

void PieceTable::Impl::EnsureLineIndex(Impl& self) {
    if (!self.lineIndexValid) {
        RebuildLineStarts(self);
    }
}

void PieceTable::Impl::SpliceLineStarts(Impl& self, Size offset, Size removedLength,
                                        std::string_view inserted, Size oldLength) {
    std::vector<Size>& starts = self.lineStarts;
    const auto lower = std::lower_bound(starts.begin(), starts.end(), offset);
    const auto upper = std::upper_bound(starts.begin(), starts.end(), offset + removedLength);
    const std::size_t eraseFirst = static_cast<std::size_t>(lower - starts.begin());
    const std::size_t eraseLast = static_cast<std::size_t>(upper - starts.begin());

    std::vector<Size> replacement;
    replacement.reserve(inserted.size() / 24 + 2);

    const auto isLineBreakBefore = [](char previous, char next, bool hasNext) {
        if (previous == '\n') {
            return true;
        }
        if (previous == '\r') {
            return !(hasNext && next == '\n');
        }
        return false;
    };

    const bool hasPrevious = offset > 0;
    const char previousByte = hasPrevious ? CharAtRaw(self, offset - 1) : '\0';
    const bool hasNextAfterInsert = (offset + removedLength) < oldLength;
    const char nextAfterInsert = hasNextAfterInsert ? CharAtRaw(self, offset + removedLength) : '\0';
    const bool hasInsertionNext = !inserted.empty() || hasNextAfterInsert;
    const char insertionNextByte = !inserted.empty() ? inserted.front() : nextAfterInsert;
    if (!hasPrevious || isLineBreakBefore(previousByte, insertionNextByte, hasInsertionNext)) {
        replacement.push_back(offset);
    }
    for (std::size_t index = 0; index < inserted.size(); ++index) {
        const char previous = inserted[index];
        if (previous != '\r' && previous != '\n') {
            continue;
        }
        bool hasNext = true;
        char next = '\0';
        if (index + 1 < inserted.size()) {
            next = inserted[index + 1];
        } else if (hasNextAfterInsert) {
            next = nextAfterInsert;
        } else {
            hasNext = false;
        }
        if (isLineBreakBefore(previous, next, hasNext)) {
            replacement.push_back(offset + index + 1);
        }
    }

    starts.erase(starts.begin() + static_cast<std::ptrdiff_t>(eraseFirst),
                 starts.begin() + static_cast<std::ptrdiff_t>(eraseLast));
    starts.insert(starts.begin() + static_cast<std::ptrdiff_t>(eraseFirst), replacement.begin(),
                  replacement.end());

    const std::ptrdiff_t delta = static_cast<std::ptrdiff_t>(inserted.size()) -
                                 static_cast<std::ptrdiff_t>(removedLength);
    if (delta != 0) {
        const std::size_t shiftFrom = eraseFirst + replacement.size();
        for (std::size_t index = shiftFrom; index < starts.size(); ++index) {
            starts[index] = static_cast<Size>(static_cast<std::ptrdiff_t>(starts[index]) + delta);
        }
    }
}

void PieceTable::Impl::MaybeCompact(Impl& self) {
    const std::size_t threshold =
        self.isMapped() ? kMappedPieceCompactThreshold : kPieceCompactThreshold;
    if (self.pieces.size() <= threshold) {
        return;
    }
    std::string consolidated;
    consolidated.reserve(self.length);
    for (const Piece& piece : self.pieces) {
        const std::string_view view = PieceView(self, piece);
        consolidated.append(view.data(), view.size());
    }
    auto fresh = std::make_shared<const std::string>(std::move(consolidated));
    self.originalText = std::move(fresh);
    self.mapping.reset();
    std::string().swap(self.addBuffer);
    self.pieces.clear();
    if (self.length > 0) {
        Piece piece;
        piece.start = 0;
        piece.length = self.length;
        piece.fromAdd = false;
        self.pieces.push_back(piece);
    }
    // The logical text did not change, so the line index stays valid.
}

void PieceTable::Impl::ReplaceRaw(Impl& self, Size offset, Size removedLength,
                                  std::string_view inserted, std::string* removedOut) {
    const Size oldLength = self.length;
    if (offset > oldLength) {
        offset = oldLength;
    }
    if (removedLength > oldLength - offset) {
        removedLength = oldLength - offset;
    }
    if (removedLength == 0 && inserted.empty()) {
        return;
    }
    if (removedOut != nullptr) {
        removedOut->clear();
        if (removedLength != 0) {
            removedOut->reserve(removedLength);
            Size skip = offset;
            Size remaining = removedLength;
            for (const Piece& piece : self.pieces) {
                if (remaining == 0) {
                    break;
                }
                if (skip >= piece.length) {
                    skip -= piece.length;
                    continue;
                }
                const std::string_view view = PieceView(self, piece);
                const Size take = std::min(piece.length - skip, remaining);
                removedOut->append(view.data() + skip, take);
                remaining -= take;
                skip = 0;
            }
        }
    }
    if (self.lineIndexValid) {
        SpliceLineStarts(self, offset, removedLength, inserted, oldLength);
    }
    if (removedLength != 0) {
        ErasePieces(self, offset, removedLength);
    }
    if (!inserted.empty()) {
        InsertPieces(self, offset, inserted);
    }
    MaybeCompact(self);
}

void PieceTable::Impl::ApplyForward(Impl& self, const EditRecord& record) {
    ReplaceRaw(self, record.offset, record.removed.size(), record.inserted, nullptr);
}

void PieceTable::Impl::ApplyReverse(Impl& self, const EditRecord& record) {
    ReplaceRaw(self, record.offset, record.inserted.size(), record.removed, nullptr);
}

void PieceTable::Impl::FinalizeOpenGroup(Impl& self) {
    if (!self.openGroup.has_value()) {
        return;
    }
    UndoGroup group = std::move(*self.openGroup);
    self.openGroup.reset();
    if (group.edits.empty()) {
        return;
    }
    if (self.pendingCaret.has_value()) {
        group.caretAfter = std::move(self.pendingCaret);
        self.pendingCaret.reset();
    }
    if (!self.undoEnabled) {
        return;
    }
    self.undoStack.push_back(std::move(group));
    while (self.undoStack.size() > limits::kMaxUndoGroups) {
        self.undoStack.pop_front();
    }
    self.redoStack.clear();
}

// ---------------------------------------------------------------- public API

PieceTable::PieceTable() : impl_(std::make_unique<Impl>()) {}

PieceTable::PieceTable(std::string initialText) : impl_(std::make_unique<Impl>()) {
    impl_->length = initialText.size();
    impl_->originalText = std::make_shared<const std::string>(std::move(initialText));
    if (impl_->length > 0) {
        Impl::Piece piece;
        piece.length = impl_->length;
        impl_->pieces.push_back(piece);
    }
}

PieceTable::PieceTable(std::shared_ptr<const std::string> initialText)
    : impl_(std::make_unique<Impl>()) {
    impl_->originalText = std::move(initialText);
    impl_->length = impl_->originalText != nullptr ? impl_->originalText->size() : 0;
    if (impl_->length > 0) {
        Impl::Piece piece;
        piece.length = impl_->length;
        impl_->pieces.push_back(piece);
    }
}

PieceTable::PieceTable(std::shared_ptr<MappedFile> mapping) : impl_(std::make_unique<Impl>()) {
    impl_->mapping = std::move(mapping);
    impl_->length = impl_->mapping != nullptr ? impl_->mapping->size() : 0;
    if (impl_->length > 0) {
        Impl::Piece piece;
        piece.length = impl_->length;
        impl_->pieces.push_back(piece);
    }
}

PieceTable::~PieceTable() = default;

PieceTable::PieceTable(PieceTable&&) noexcept = default;

PieceTable& PieceTable::operator=(PieceTable&&) noexcept = default;

Size PieceTable::length() const noexcept {
    return impl_ != nullptr ? impl_->length : 0;
}

bool PieceTable::empty() const noexcept {
    return length() == 0;
}

Size PieceTable::memoryUsage() const noexcept {
    if (impl_ == nullptr) {
        return 0;
    }
    Size total = sizeof(Impl);
    total += impl_->pieces.capacity() * sizeof(Impl::Piece);
    total += impl_->addBuffer.capacity();
    if (impl_->originalText != nullptr) {
        total += impl_->originalText->capacity();
    }
    total += impl_->lineStarts.capacity() * sizeof(Size);
    const auto groupBytes = [](const std::deque<Impl::UndoGroup>& stack) {
        Size bytes = 0;
        for (const Impl::UndoGroup& group : stack) {
            bytes += sizeof(Impl::UndoGroup) + group.edits.capacity() * sizeof(Impl::EditRecord);
            for (const Impl::EditRecord& record : group.edits) {
                bytes += record.removed.capacity() + record.inserted.capacity();
            }
        }
        return bytes;
    };
    total += groupBytes(impl_->undoStack);
    total += groupBytes(impl_->redoStack);
    return total;
}

bool PieceTable::isMapped() const noexcept {
    return impl_ != nullptr && impl_->isMapped();
}

std::string PieceTable::text() const {
    if (impl_ == nullptr || impl_->length == 0) {
        return {};
    }
    std::string out;
    out.reserve(impl_->length);
    for (const Impl::Piece& piece : impl_->pieces) {
        const std::string_view view = Impl::PieceView(*impl_, piece);
        out.append(view.data(), view.size());
    }
    return out;
}

std::string PieceTable::textRange(Size offset, Size length) const {
    std::string out;
    if (impl_ == nullptr || impl_->length == 0 || length == 0) {
        return out;
    }
    if (offset > impl_->length) {
        offset = impl_->length;
    }
    if (length > impl_->length - offset) {
        length = impl_->length - offset;
    }
    out.reserve(length);
    Size skip = offset;
    Size remaining = length;
    for (const Impl::Piece& piece : impl_->pieces) {
        if (remaining == 0) {
            break;
        }
        if (skip >= piece.length) {
            skip -= piece.length;
            continue;
        }
        const std::string_view view = Impl::PieceView(*impl_, piece);
        const Size take = std::min(piece.length - skip, remaining);
        out.append(view.data() + skip, take);
        remaining -= take;
        skip = 0;
    }
    return out;
}

char PieceTable::charAt(Size offset) const noexcept {
    if (impl_ == nullptr) {
        return '\0';
    }
    return Impl::CharAtRaw(*impl_, offset);
}

std::string_view PieceTable::chunkAt(Size offset, Size* chunkStart) const {
    if (impl_ == nullptr) {
        if (chunkStart != nullptr) {
            *chunkStart = 0;
        }
        return {};
    }
    Size position = 0;
    for (const Impl::Piece& piece : impl_->pieces) {
        if (offset < position + piece.length) {
            if (chunkStart != nullptr) {
                *chunkStart = position;
            }
            const std::string_view view = Impl::PieceView(*impl_, piece);
            return view.substr(offset - position);
        }
        position += piece.length;
    }
    if (chunkStart != nullptr) {
        *chunkStart = position;
    }
    return {};
}

void PieceTable::forEachChunk(Size offset, Size length,
                              const std::function<void(std::string_view)>& sink) const {
    if (impl_ == nullptr || !sink || length == 0) {
        return;
    }
    if (offset > impl_->length) {
        offset = impl_->length;
    }
    if (length > impl_->length - offset) {
        length = impl_->length - offset;
    }
    Size skip = offset;
    Size remaining = length;
    for (const Impl::Piece& piece : impl_->pieces) {
        if (remaining == 0) {
            break;
        }
        if (skip >= piece.length) {
            skip -= piece.length;
            continue;
        }
        const std::string_view view = Impl::PieceView(*impl_, piece);
        const Size take = std::min(piece.length - skip, remaining);
        sink(view.substr(skip, take));
        remaining -= take;
        skip = 0;
    }
}

Size PieceTable::lineCount() const noexcept {
    if (impl_ == nullptr) {
        return 1;
    }
    Impl::EnsureLineIndex(*impl_);
    return impl_->lineStarts.size();
}

Size PieceTable::lineStart(Size line) const {
    if (impl_ == nullptr) {
        return 0;
    }
    Impl::EnsureLineIndex(*impl_);
    if (line >= impl_->lineStarts.size()) {
        line = impl_->lineStarts.size() - 1;
    }
    return impl_->lineStarts[line];
}

Size PieceTable::lineEnd(Size line) const {
    if (impl_ == nullptr) {
        return 0;
    }
    Impl::EnsureLineIndex(*impl_);
    if (line >= impl_->lineStarts.size()) {
        line = impl_->lineStarts.size() - 1;
    }
    const Size start = impl_->lineStarts[line];
    const Size rawEnd =
        (line + 1 < impl_->lineStarts.size()) ? impl_->lineStarts[line + 1] : impl_->length;
    Size end = rawEnd;
    if (end > start && Impl::CharAtRaw(*impl_, end - 1) == '\n') {
        end -= 1;
        if (end > start && Impl::CharAtRaw(*impl_, end - 1) == '\r') {
            end -= 1;
        }
    } else if (end > start && Impl::CharAtRaw(*impl_, end - 1) == '\r') {
        end -= 1;
    }
    return end;
}

Size PieceTable::lineRawEnd(Size line) const {
    if (impl_ == nullptr) {
        return 0;
    }
    Impl::EnsureLineIndex(*impl_);
    if (line >= impl_->lineStarts.size()) {
        line = impl_->lineStarts.size() - 1;
    }
    return (line + 1 < impl_->lineStarts.size()) ? impl_->lineStarts[line + 1] : impl_->length;
}

std::string PieceTable::lineText(Size line) const {
    const Size start = lineStart(line);
    const Size end = lineEnd(line);
    return textRange(start, end - start);
}

Size PieceTable::lineOfOffset(Size offset) const {
    if (impl_ == nullptr) {
        return 0;
    }
    Impl::EnsureLineIndex(*impl_);
    if (offset > impl_->length) {
        offset = impl_->length;
    }
    const std::vector<Size>& starts = impl_->lineStarts;
    const auto upper = std::upper_bound(starts.begin(), starts.end(), offset);
    if (upper == starts.begin()) {
        return 0;
    }
    return static_cast<Size>(upper - starts.begin()) - 1;
}

Position PieceTable::positionAt(Size offset) const {
    Position position;
    if (impl_ == nullptr) {
        return position;
    }
    if (offset > impl_->length) {
        offset = impl_->length;
    }
    position.line = lineOfOffset(offset);
    position.column = offset - lineStart(position.line);
    return position;
}

Size PieceTable::offsetAt(Position position) const {
    if (impl_ == nullptr) {
        return 0;
    }
    Impl::EnsureLineIndex(*impl_);
    if (position.line >= impl_->lineStarts.size()) {
        return impl_->length;
    }
    const Size start = impl_->lineStarts[position.line];
    const Size rawEnd =
        (position.line + 1 < impl_->lineStarts.size()) ? impl_->lineStarts[position.line + 1]
                                                       : impl_->length;
    Size contentEnd = rawEnd;
    if (contentEnd > start && Impl::CharAtRaw(*impl_, contentEnd - 1) == '\n') {
        contentEnd -= 1;
        if (contentEnd > start && Impl::CharAtRaw(*impl_, contentEnd - 1) == '\r') {
            contentEnd -= 1;
        }
    } else if (contentEnd > start && Impl::CharAtRaw(*impl_, contentEnd - 1) == '\r') {
        contentEnd -= 1;
    }
    const Size contentLength = contentEnd - start;
    return start + std::min(position.column, contentLength);
}

void PieceTable::insert(Size offset, std::string_view utf8) {
    if (impl_ == nullptr || utf8.empty()) {
        return;
    }
    Impl::EditRecord record;
    record.offset = std::min(offset, impl_->length);
    record.inserted.assign(utf8);
    const bool recordUndo = impl_->undoEnabled;
    Impl::ReplaceRaw(*impl_, record.offset, 0, record.inserted, nullptr);
    if (recordUndo) {
        if (impl_->grouping) {
            if (!impl_->openGroup.has_value()) {
                impl_->openGroup.emplace();
            }
            impl_->openGroup->edits.push_back(std::move(record));
        } else {
            Impl::UndoGroup group;
            group.caretBefore = std::move(impl_->pendingCaret);
            impl_->pendingCaret.reset();
            group.edits.push_back(std::move(record));
            impl_->undoStack.push_back(std::move(group));
            while (impl_->undoStack.size() > limits::kMaxUndoGroups) {
                impl_->undoStack.pop_front();
            }
            impl_->redoStack.clear();
        }
    }
    ++revision_;
}

void PieceTable::erase(Size offset, Size length) {
    if (impl_ == nullptr || length == 0 || impl_->length == 0) {
        return;
    }
    const Size clampedOffset = std::min(offset, impl_->length);
    const Size clampedLength = std::min(length, impl_->length - clampedOffset);
    if (clampedLength == 0) {
        return;
    }
    Impl::EditRecord record;
    record.offset = clampedOffset;
    const bool recordUndo = impl_->undoEnabled;
    std::string removed;
    Impl::ReplaceRaw(*impl_, clampedOffset, clampedLength, {}, recordUndo ? &removed : nullptr);
    if (recordUndo) {
        record.removed = std::move(removed);
        if (impl_->grouping) {
            if (!impl_->openGroup.has_value()) {
                impl_->openGroup.emplace();
            }
            impl_->openGroup->edits.push_back(std::move(record));
        } else {
            Impl::UndoGroup group;
            group.caretBefore = std::move(impl_->pendingCaret);
            impl_->pendingCaret.reset();
            group.edits.push_back(std::move(record));
            impl_->undoStack.push_back(std::move(group));
            while (impl_->undoStack.size() > limits::kMaxUndoGroups) {
                impl_->undoStack.pop_front();
            }
            impl_->redoStack.clear();
        }
    }
    ++revision_;
}

void PieceTable::replace(Size offset, Size length, std::string_view utf8) {
    if (impl_ == nullptr) {
        return;
    }
    const Size clampedOffset = std::min(offset, impl_->length);
    const Size clampedLength = std::min(length, impl_->length - clampedOffset);
    if (clampedLength == 0 && utf8.empty()) {
        return;
    }
    Impl::EditRecord record;
    record.offset = clampedOffset;
    const bool recordUndo = impl_->undoEnabled;
    std::string removed;
    Impl::ReplaceRaw(*impl_, clampedOffset, clampedLength, utf8,
                     recordUndo ? &removed : nullptr);
    if (recordUndo) {
        record.removed = std::move(removed);
        record.inserted.assign(utf8);
        if (impl_->grouping) {
            if (!impl_->openGroup.has_value()) {
                impl_->openGroup.emplace();
            }
            impl_->openGroup->edits.push_back(std::move(record));
        } else {
            Impl::UndoGroup group;
            group.caretBefore = std::move(impl_->pendingCaret);
            impl_->pendingCaret.reset();
            group.edits.push_back(std::move(record));
            impl_->undoStack.push_back(std::move(group));
            while (impl_->undoStack.size() > limits::kMaxUndoGroups) {
                impl_->undoStack.pop_front();
            }
            impl_->redoStack.clear();
        }
    }
    ++revision_;
}

void PieceTable::reset(std::string text) {
    if (impl_ == nullptr) {
        impl_ = std::make_unique<Impl>();
    }
    Impl& impl = *impl_;
    impl.length = text.size();
    impl.originalText = std::make_shared<const std::string>(std::move(text));
    impl.mapping.reset();
    std::string().swap(impl.addBuffer);
    impl.pieces.clear();
    if (impl.length > 0) {
        Impl::Piece piece;
        piece.length = impl.length;
        impl.pieces.push_back(piece);
    }
    impl.lineStarts.clear();
    impl.lineIndexValid = false;
    impl.undoStack.clear();
    impl.redoStack.clear();
    impl.openGroup.reset();
    impl.groupDepth = 0;
    impl.grouping = false;
    impl.pendingCaret.reset();
    ++revision_;
}

void PieceTable::beginGroup() {
    if (impl_ == nullptr) {
        return;
    }
    if (impl_->groupDepth == 0) {
        impl_->openGroup.emplace();
        impl_->openGroup->caretBefore = std::move(impl_->pendingCaret);
        impl_->pendingCaret.reset();
    }
    ++impl_->groupDepth;
    impl_->grouping = true;
}

void PieceTable::endGroup() {
    if (impl_ == nullptr || impl_->groupDepth == 0) {
        return;
    }
    --impl_->groupDepth;
    if (impl_->groupDepth > 0) {
        return;
    }
    impl_->grouping = false;
    Impl::FinalizeOpenGroup(*impl_);
}

bool PieceTable::grouping() const noexcept {
    return impl_ != nullptr && impl_->grouping;
}

void PieceTable::setUndoEnabled(bool enabled) {
    if (impl_ == nullptr) {
        return;
    }
    impl_->undoEnabled = enabled;
    if (!enabled) {
        impl_->undoStack.clear();
        impl_->redoStack.clear();
        impl_->openGroup.reset();
        impl_->pendingCaret.reset();
    }
}

bool PieceTable::undoEnabled() const noexcept {
    return impl_ == nullptr || impl_->undoEnabled;
}

bool PieceTable::canUndo() const noexcept {
    if (impl_ == nullptr || !impl_->undoEnabled) {
        return false;
    }
    if (!impl_->undoStack.empty()) {
        return true;
    }
    return impl_->openGroup.has_value() && !impl_->openGroup->edits.empty();
}

bool PieceTable::canRedo() const noexcept {
    if (impl_ == nullptr || !impl_->undoEnabled) {
        return false;
    }
    return !impl_->redoStack.empty();
}

bool PieceTable::undo() {
    if (impl_ == nullptr || !impl_->undoEnabled) {
        return false;
    }
    Impl& impl = *impl_;
    if (impl.openGroup.has_value()) {
        // Finalise a still open group first so the undo is a whole transaction.
        impl.groupDepth = 0;
        impl.grouping = false;
        Impl::FinalizeOpenGroup(impl);
    }
    if (impl.undoStack.empty()) {
        return false;
    }
    Impl::UndoGroup group = std::move(impl.undoStack.back());
    impl.undoStack.pop_back();
    for (auto it = group.edits.rbegin(); it != group.edits.rend(); ++it) {
        Impl::ApplyReverse(impl, *it);
    }
    impl.redoStack.push_back(std::move(group));
    const Impl::UndoGroup& stored = impl.redoStack.back();
    impl_->restoredCaret = stored.caretBefore.has_value() ? stored.caretBefore : stored.caretAfter;
    ++revision_;
    ++undoSerial_;
    return true;
}

bool PieceTable::redo() {
    if (impl_ == nullptr || !impl_->undoEnabled) {
        return false;
    }
    Impl& impl = *impl_;
    if (impl.openGroup.has_value()) {
        impl.groupDepth = 0;
        impl.grouping = false;
        Impl::FinalizeOpenGroup(impl);
    }
    if (impl.redoStack.empty()) {
        return false;
    }
    Impl::UndoGroup group = std::move(impl.redoStack.back());
    impl.redoStack.pop_back();
    for (const Impl::EditRecord& record : group.edits) {
        Impl::ApplyForward(impl, record);
    }
    impl.undoStack.push_back(std::move(group));
    const Impl::UndoGroup& stored = impl.undoStack.back();
    impl_->restoredCaret = stored.caretAfter.has_value() ? stored.caretAfter : stored.caretBefore;
    while (impl.undoStack.size() > limits::kMaxUndoGroups) {
        impl.undoStack.pop_front();
    }
    ++revision_;
    ++undoSerial_;
    return true;
}

void PieceTable::clearUndo() {
    if (impl_ == nullptr) {
        return;
    }
    impl_->undoStack.clear();
    impl_->redoStack.clear();
    impl_->openGroup.reset();
    impl_->pendingCaret.reset();
    impl_->restoredCaret.reset();
}

Size PieceTable::undoDepth() const noexcept {
    if (impl_ == nullptr) {
        return 0;
    }
    Size depth = impl_->undoStack.size();
    if (impl_->openGroup.has_value() && !impl_->openGroup->edits.empty()) {
        ++depth;
    }
    return depth;
}

Size PieceTable::redoDepth() const noexcept {
    return impl_ != nullptr ? impl_->redoStack.size() : 0;
}

void PieceTable::setPendingCaretSnapshot(const Caret& caret) {
    if (impl_ == nullptr) {
        return;
    }
    if (impl_->grouping && impl_->openGroup.has_value() && !impl_->openGroup->edits.empty()) {
        impl_->openGroup->caretAfter = caret;
        return;
    }
    impl_->pendingCaret = caret;
}

void PieceTable::setPendingSelectionSnapshot(const Caret& caret) {
    setPendingCaretSnapshot(caret);
}

std::optional<Caret> PieceTable::takeRestoredCaret() {
    if (impl_ == nullptr) {
        return std::nullopt;
    }
    std::optional<Caret> result = std::move(impl_->restoredCaret);
    impl_->restoredCaret.reset();
    return result;
}

std::string PieceTable::statistics() const {
    if (impl_ == nullptr) {
        return "pieces=0 lines=1 bytes=0";
    }
    const std::size_t lineCountValue = lineCount();
    return str::Format(
        "pieces=%zu lines=%zu bytes=%zu addBytes=%zu mapped=%d undo=%zu redo=%zu "
        "approxMemory=%zu",
        impl_->pieces.size(), lineCountValue, impl_->length, impl_->addBuffer.size(),
        impl_->isMapped() ? 1 : 0, impl_->undoStack.size(), impl_->redoStack.size(),
        memoryUsage());
}

}  // namespace npide
