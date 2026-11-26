// SPDX-License-Identifier: MIT
// Document model: PieceTable + encoding metadata + undo grouping + dirty
// state + atomic save + external change detection (FR-01/02/03/05).
//
// Invariants:
//   * the buffer always holds UTF-8 with the file's original EOL bytes;
//   * revision() is the PieceTable revision, allocated snapshots are cached
//     against it and dropped on the next edit;
//   * a save never mutates observable document state until the atomic write
//     has succeeded (SV-10 / SB-D02).

#include "editor/TextDocument.hpp"

#include <windows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <map>
#include <mutex>
#include <utility>

#include "core/Encoding.hpp"
#include "core/MappedFileLoader.hpp"
#include "core/PathUtil.hpp"
#include "core/StringUtil.hpp"
#include "platform/AtomicFileWriter.hpp"
#include "security/Limits.hpp"
#include "security/PathSanitizer.hpp"

namespace npide {
namespace {

constexpr std::chrono::milliseconds kTypingCoalesceWindow{750};

std::string PathUtf8(const std::filesystem::path& path) {
    const std::wstring& native = path.native();
    return WideToUtf8(native);
}

std::filesystem::path PathFromUtf8(std::string_view text) {
    return std::filesystem::path(Utf8ToWide(text));
}

std::string MakeDraftId() {
    static std::atomic<std::uint64_t> counter{0};
    const std::uint64_t sequence = ++counter;
    const auto ticks = static_cast<std::uint64_t>(
        std::chrono::steady_clock::now().time_since_epoch().count());
    char buffer[64] = {};
    // SessionManager requires draft ids to match [A-Za-z0-9_-]{1,64}.
    const int written = std::snprintf(buffer, sizeof(buffer), "doc-%llx-%llx",
                                      static_cast<unsigned long long>(::GetCurrentProcessId()),
                                      static_cast<unsigned long long>(sequence ^ ticks));
    if (written <= 0) return "doc-0";
    return std::string(buffer, static_cast<std::size_t>(written));
}

std::uint64_t HashBytes(std::string_view bytes) noexcept {
    std::uint64_t hash = 1469598103934665603ull;  // FNV-1a 64
    for (const unsigned char byte : bytes) {
        hash ^= byte;
        hash *= 1099511628211ull;
    }
    return hash;
}

std::uint64_t HashFile(const std::filesystem::path& path, bool* ok) {
    if (ok != nullptr) *ok = false;
    std::ifstream input(path, std::ios::in | std::ios::binary);
    if (!input.is_open()) return 0;
    std::uint64_t hash = 1469598103934665603ull;
    std::array<char, 64 * 1024> buffer{};
    while (input) {
        input.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
        const std::streamsize read = input.gcount();
        if (read <= 0) break;
        for (std::streamsize i = 0; i < read; ++i) {
            hash ^= static_cast<unsigned char>(buffer[static_cast<std::size_t>(i)]);
            hash *= 1099511628211ull;
        }
    }
    if (ok != nullptr) *ok = true;
    return hash;
}

// Trailing-whitespace trims as an explicit edit list so a failed save leaves
// the document completely untouched and a successful save stays undoable in a
// single transaction (SB-D01 L0).
std::vector<TextEdit> BuildTrailingWhitespaceEdits(std::string_view text) {
    std::vector<TextEdit> edits;
    std::size_t lineStart = 0;
    while (lineStart <= text.size()) {
        std::size_t lineEnd = text.find_first_of("\r\n", lineStart);
        if (lineEnd == std::string_view::npos) lineEnd = text.size();
        std::size_t contentEnd = lineEnd;
        while (contentEnd > lineStart &&
               (text[contentEnd - 1] == ' ' || text[contentEnd - 1] == '\t')) {
            --contentEnd;
        }
        if (contentEnd < lineEnd) {
            TextEdit edit;
            edit.offset = contentEnd;
            edit.length = lineEnd - contentEnd;
            edits.push_back(std::move(edit));
        }
        if (lineEnd >= text.size()) break;
        // Skip CRLF/LF/CR as one EOL token.
        lineStart = lineEnd + 1;
        if (text[lineEnd] == '\r' && lineStart < text.size() && text[lineStart] == '\n') {
            ++lineStart;
        }
    }
    return edits;
}

// Applies edits to a plain string copy (descending order keeps offsets valid).
std::string ApplyEditsToText(std::string text, std::vector<TextEdit> edits) {
    std::sort(edits.begin(), edits.end(), [](const TextEdit& a, const TextEdit& b) {
        return a.offset > b.offset;
    });
    for (const TextEdit& edit : edits) {
        if (edit.offset > text.size()) continue;
        const std::size_t length = std::min(edit.length, text.size() - edit.offset);
        text.replace(edit.offset, length, edit.text);
    }
    return text;
}

// v1.4.1 T4.1 (UI-R10-01 / BR-90): undo()/redo() used to report an opaque
// {0,0,0} change, so the editor viewport compensated code folds as if every
// restore started on document line 0 and lost the collapsed regions. The
// PieceTable undo group is not exposed here, so the restored byte range is
// recovered as the minimal single replacement between the pre-restore and
// post-restore buffers (common prefix / suffix). Restores of oversized buffers
// keep the legacy opaque change instead of paying two full-buffer copies.
constexpr Size kMaxRestoreRangeBytes = 8u * 1024u * 1024u;

// Line breaks counted like the PieceTable line index: '\n' and lone '\r'.
Size CountLineBreaks(std::string_view text, Size start, Size end) {
    end = std::min(end, text.size());
    Size breaks = 0;
    for (Size i = std::min(start, end); i < end; ++i) {
        if (text[i] == '\n') {
            ++breaks;
        } else if (text[i] == '\r' && (i + 1 >= text.size() || text[i + 1] != '\n')) {
            ++breaks;
        }
    }
    return breaks;
}

// Fills offset/removedLength/insertedLength with the minimal restored range.
// Returns false when nothing changed or the buffers are above the diff cap.
bool ComputeRestoreRange(const std::string& before, const std::string& after,
                         DocumentChange* change) {
    if (before.size() > kMaxRestoreRangeBytes || after.size() > kMaxRestoreRangeBytes) {
        return false;
    }
    Size prefix = 0;
    const Size common = std::min(before.size(), after.size());
    while (prefix < common && before[prefix] == after[prefix]) ++prefix;
    Size suffix = 0;
    while (suffix < common - prefix &&
           before[before.size() - 1 - suffix] == after[after.size() - 1 - suffix]) {
        ++suffix;
    }
    const Size removed = before.size() - prefix - suffix;
    const Size inserted = after.size() - prefix - suffix;
    if (removed == 0 && inserted == 0) return false;
    change->offset = prefix;
    change->removedLength = removed;
    change->insertedLength = inserted;
    return true;
}

// Fills the pre-restore line span + net line delta for an undo/redo change. The
// first line is supplied by the caller (the unchanged prefix keeps the same line
// number in both buffers, so it can be resolved after the restore).
void FillRestoreLineRange(const std::string& before, Size beforeLineCount, Size afterLineCount,
                          Size firstRestoredLine, DocumentChange* change) {
    change->lineDelta =
        static_cast<long long>(afterLineCount) - static_cast<long long>(beforeLineCount);
    change->firstRestoredLine = firstRestoredLine;
    Size lastLine = firstRestoredLine;
    if (change->removedLength > 0) {
        // The last removed byte belongs to the last affected line; count the line
        // breaks that come strictly before it.
        lastLine += CountLineBreaks(before, change->offset,
                                    change->offset + change->removedLength - 1);
    }
    change->lastRestoredLine = lastLine;
    change->restoreRangeValid = true;
}

}  // namespace

// ===========================================================================
// TextDocument::Impl
// ===========================================================================

struct TextDocument::Impl {
    std::filesystem::path path;
    std::string displayName;
    std::string draftId;

    PieceTable buffer;
    TextMetadata metadata;
    LanguageId language = LanguageId::PlainText;

    bool readOnly = false;
    bool trimOnSave = false;

    struct DiskFingerprint {
        bool exists = false;
        std::uint64_t size = 0;
        std::uint64_t lastWriteTime = 0;
        std::uint64_t contentHash = 0;
    };
    DiskFingerprint disk;

    // Dirty tracking: the undo depth that corresponds to the saved state.
    Size cleanUndoDepth = 0;
    bool cleanValid = true;

    // Typing/erase coalescing.
    bool autoGroupOpen = false;
    enum class LastEditKind : std::uint8_t { None, Insert, Erase };
    LastEditKind lastEditKind = LastEditKind::None;
    Size lastEditOffset = 0;
    Size lastEditLength = 0;
    std::chrono::steady_clock::time_point lastEditTime{};

    // Explicit (caller owned) undo group.
    bool explicitGroupOpen = false;

    // Snapshot cache: safely shared with background threads.
    mutable std::mutex snapshotMutex;
    std::shared_ptr<const std::string> snapshot;
    std::uint64_t snapshotRevision = 0;

    mutable std::mutex listenerMutex;
    std::map<Size, ChangeCallback> changeListeners;
    std::map<Size, StateCallback> stateListeners;
    Size nextListenerToken = 1;

    void closeAutoGroup() {
        if (autoGroupOpen) {
            buffer.endGroup();
            autoGroupOpen = false;
        }
        lastEditKind = LastEditKind::None;
    }

    void dropSnapshot() {
        std::lock_guard<std::mutex> lock(snapshotMutex);
        snapshot.reset();
        snapshotRevision = 0;
    }

    // A mapped PieceTable keeps a file section open on the on-disk file, which
    // makes an atomic MoveFileExW replacement fail with ACCESS_DENIED. Large
    // files are loaded through the read-only mapping (fast first frame); the
    // first mutation (or the first save) promotes the pristine mapping to heap
    // storage. The promotion happens while the undo depth is still 0, so no
    // undo history can be lost.
    void promoteMapping() {
        if (!buffer.isMapped()) return;
        std::string text = buffer.text();
        buffer = PieceTable(std::make_shared<const std::string>(std::move(text)));
    }

    bool modified() const {
        if (!cleanValid) return true;
        if (autoGroupOpen) return true;
        return buffer.undoDepth() != cleanUndoDepth;
    }

    void markClean() {
        closeAutoGroup();
        cleanUndoDepth = buffer.undoDepth();
        cleanValid = true;
    }

    void markModified() {
        cleanValid = false;
    }
};

// ===========================================================================
// TextDocument construction
// ===========================================================================

TextDocument::TextDocument() : impl_(std::make_unique<Impl>()) {}

TextDocument::~TextDocument() = default;

std::shared_ptr<TextDocument> TextDocument::load(const std::filesystem::path& path,
                                                 std::string* error) {
    if (error != nullptr) error->clear();
    if (path.empty()) {
        if (error != nullptr) *error = "cannot load an empty path";
        return nullptr;
    }

    std::string loadError;
    LoadedFile loaded = LoadFileBytes(PathUtf8(path), limits::kLargeFileBytes, &loadError);
    if (!loaded.ok) {
        if (error != nullptr) {
            *error = loadError.empty() ? ("cannot open file: " + PathUtf8(path)) : loadError;
        }
        return nullptr;
    }
    if (loaded.size > limits::kMaxFileLoadBytes) {
        if (error != nullptr) *error = "file exceeds the hard load limit (2 GB)";
        return nullptr;
    }

    std::string_view bytes;
    if (loaded.mapped && loaded.mapping) {
        bytes = std::string_view(loaded.mapping->data(), loaded.mapping->size());
    } else if (loaded.smallText) {
        bytes = std::string_view(*loaded.smallText);
    }

    DecodeResult decoded = DecodeToUtf8(bytes);
    if (!decoded.ok) {
        if (error != nullptr) {
            *error = decoded.error.empty() ? std::string("cannot decode file as text")
                                           : decoded.error;
        }
        return nullptr;
    }

    auto document = std::shared_ptr<TextDocument>(new TextDocument());
    Impl& state = *document->impl_;
    state.path = path;
    state.displayName = WideToUtf8(path.filename().native());
    state.draftId = MakeDraftId();
    state.language = LanguageFromPath(PathUtf8(path));
    state.metadata = decoded.meta;
    state.metadata.byteSize = loaded.size;

    const bool pristine = decoded.utf8.size() == bytes.size() &&
                          std::equal(decoded.utf8.begin(), decoded.utf8.end(), bytes.begin());
    if (loaded.mapped && pristine) {
        // Zero-copy: raw file bytes are valid UTF-8 without BOM/EOL rewriting.
        state.buffer = PieceTable(loaded.mapping);
    } else if (decoded.utf8.size() >= limits::kLargeFileBytes) {
        state.buffer = PieceTable(std::make_shared<const std::string>(std::move(decoded.utf8)));
    } else {
        state.buffer = PieceTable(std::move(decoded.utf8));
    }

    state.disk.exists = true;
    state.disk.size = loaded.size;
    if (const auto info = queryFileInfo(path)) {
        state.disk.lastWriteTime = info->lastWriteTime;
    }
    state.disk.contentHash = HashBytes(bytes);
    state.markClean();
    return document;
}

std::shared_ptr<TextDocument> TextDocument::fromText(const std::filesystem::path& path,
                                                     std::string utf8Text,
                                                     TextMetadata metadata, std::string* error) {
    if (error != nullptr) error->clear();
    auto document = std::shared_ptr<TextDocument>(new TextDocument());
    Impl& state = *document->impl_;
    state.path = path;
    state.displayName = path.empty() ? std::string("Untitled")
                                     : WideToUtf8(path.filename().native());
    state.draftId = MakeDraftId();
    state.metadata = metadata;
    state.metadata.byteSize = utf8Text.size();
    state.metadata.lineEnding = DetectLineEnding(utf8Text);
    state.metadata.eol = AnalyzeLineEndings(utf8Text);
    state.metadata.hasBom =
        metadata.encoding == EncodingKind::Utf8Bom || metadata.encoding == EncodingKind::Utf16LE ||
        metadata.encoding == EncodingKind::Utf16BE;
    state.language = path.empty() ? LanguageId::PlainText : LanguageFromPath(PathUtf8(path));
    state.buffer = PieceTable(std::move(utf8Text));
    state.markClean();
    if (!path.empty()) document->refreshDiskFingerprint();
    return document;
}

std::shared_ptr<TextDocument> TextDocument::createUntitled(std::string displayName,
                                                           std::string initialText) {
    auto document = std::shared_ptr<TextDocument>(new TextDocument());
    Impl& state = *document->impl_;
    state.displayName = displayName.empty() ? std::string("Untitled") : std::move(displayName);
    state.draftId = MakeDraftId();
    state.metadata.encoding = EncodingKind::Utf8;
    state.metadata.lineEnding = DetectLineEnding(initialText);
    state.metadata.eol = AnalyzeLineEndings(initialText);
    state.metadata.byteSize = initialText.size();
    state.metadata.hasBom = false;
    state.language = LanguageId::PlainText;
    state.buffer = PieceTable(std::move(initialText));
    state.markClean();
    return document;
}

// ===========================================================================
// Identity
// ===========================================================================

const std::filesystem::path& TextDocument::path() const { return impl_->path; }

bool TextDocument::isUntitled() const { return impl_->path.empty(); }

std::string TextDocument::displayName() const { return impl_->displayName; }

std::string TextDocument::displayPath() const {
    if (impl_->path.empty()) return impl_->displayName;
    return PathUtf8(impl_->path);
}

const std::string& TextDocument::draftId() const { return impl_->draftId; }

// ===========================================================================
// Content
// ===========================================================================

PieceTable& TextDocument::buffer() { return impl_->buffer; }

const PieceTable& TextDocument::buffer() const { return impl_->buffer; }

Size TextDocument::length() const { return impl_->buffer.length(); }

Size TextDocument::lineCount() const { return impl_->buffer.lineCount(); }

std::string TextDocument::lineText(Size line) const { return impl_->buffer.lineText(line); }

const TextMetadata& TextDocument::metadata() const { return impl_->metadata; }

EncodingKind TextDocument::encoding() const { return impl_->metadata.encoding; }

LineEnding TextDocument::lineEnding() const { return impl_->metadata.lineEnding; }

void TextDocument::setEncoding(EncodingKind encoding) {
    if (impl_->metadata.encoding == encoding) return;
    impl_->metadata.encoding = encoding;
    impl_->metadata.hasBom = encoding == EncodingKind::Utf8Bom ||
                             encoding == EncodingKind::Utf16LE ||
                             encoding == EncodingKind::Utf16BE;
    impl_->markModified();
    notifyStateChanged();
}

void TextDocument::setLineEnding(LineEnding ending) {
    if (impl_->metadata.lineEnding == ending) return;
    Impl& state = *impl_;
    state.closeAutoGroup();
    if (ending != LineEnding::None && ending != LineEnding::Mixed) {
        const std::string current = state.buffer.text();
        const std::string converted = ConvertLineEndings(current, ending);
        if (converted != current) {
            std::vector<TextEdit> edits;
            edits.push_back(TextEdit{0, current.size(), converted});
            applyEdits(edits, true);
        }
        state.metadata.lineEnding = ending;
        state.metadata.eol = AnalyzeLineEndings(converted);
    } else {
        state.metadata.lineEnding = ending;
    }
    state.metadata.hadMixedEol = ending == LineEnding::Mixed;
    state.markModified();
    notifyStateChanged();
}

LanguageId TextDocument::language() const { return impl_->language; }

void TextDocument::setLanguage(LanguageId language) {
    if (impl_->language == language) return;
    impl_->language = language;
    notifyStateChanged();
}

// ===========================================================================
// Editing (undo grouped)
// ===========================================================================

void TextDocument::insertText(Size offset, std::string_view text, bool coalesceTyping) {
    Impl& state = *impl_;
    if (state.readOnly || text.empty()) return;
    state.promoteMapping();
    const Size clamped = std::min(offset, state.buffer.length());
    const std::uint64_t oldRevision = state.buffer.revision();
    const bool singleChar = Utf8CodePointCount(text) == 1;
    const auto now = std::chrono::steady_clock::now();
    const bool extend = coalesceTyping && singleChar && state.autoGroupOpen &&
                        state.lastEditKind == Impl::LastEditKind::Insert &&
                        clamped == state.lastEditOffset + state.lastEditLength &&
                        (now - state.lastEditTime) < kTypingCoalesceWindow;

    if (!state.explicitGroupOpen) {
        if (!extend) {
            state.closeAutoGroup();
            state.buffer.beginGroup();
            state.autoGroupOpen = true;
        }
    }
    state.buffer.insert(clamped, text);
    state.lastEditKind = Impl::LastEditKind::Insert;
    state.lastEditOffset = clamped;
    state.lastEditLength = text.size();
    state.lastEditTime = now;
    if (!state.explicitGroupOpen && (!coalesceTyping || !singleChar)) {
        state.closeAutoGroup();
    }

    state.dropSnapshot();
    state.markModified();
    notifyChange(DocumentChange{clamped, 0, text.size(), oldRevision, state.buffer.revision(),
                                false});
    notifyStateChanged();
}

void TextDocument::eraseRange(Size offset, Size length, bool coalesceTyping) {
    Impl& state = *impl_;
    if (state.readOnly || length == 0) return;
    state.promoteMapping();
    const Size bufferLength = state.buffer.length();
    const Size clampedOffset = std::min(offset, bufferLength);
    const Size clampedLength = std::min(length, bufferLength - clampedOffset);
    if (clampedLength == 0) return;

    const std::uint64_t oldRevision = state.buffer.revision();
    const auto now = std::chrono::steady_clock::now();
    const bool extend = coalesceTyping && state.autoGroupOpen &&
                        state.lastEditKind == Impl::LastEditKind::Erase &&
                        (clampedOffset + clampedLength == state.lastEditOffset ||
                         clampedOffset == state.lastEditOffset) &&
                        (now - state.lastEditTime) < kTypingCoalesceWindow;

    if (!state.explicitGroupOpen) {
        if (!extend) {
            state.closeAutoGroup();
            state.buffer.beginGroup();
            state.autoGroupOpen = true;
        }
    }
    state.buffer.erase(clampedOffset, clampedLength);
    state.lastEditKind = Impl::LastEditKind::Erase;
    state.lastEditOffset = clampedOffset;
    state.lastEditLength = clampedLength;
    state.lastEditTime = now;
    if (!state.explicitGroupOpen && !coalesceTyping) {
        state.closeAutoGroup();
    }

    state.dropSnapshot();
    state.markModified();
    notifyChange(DocumentChange{clampedOffset, clampedLength, 0, oldRevision,
                                state.buffer.revision(), false});
    notifyStateChanged();
}

void TextDocument::replaceRange(Size offset, Size length, std::string_view text) {
    Impl& state = *impl_;
    if (state.readOnly) return;
    state.promoteMapping();
    const Size bufferLength = state.buffer.length();
    const Size clampedOffset = std::min(offset, bufferLength);
    const Size clampedLength = std::min(length, bufferLength - clampedOffset);
    const std::uint64_t oldRevision = state.buffer.revision();

    if (!state.explicitGroupOpen) {
        state.closeAutoGroup();
        state.buffer.beginGroup();
        state.autoGroupOpen = true;
    }
    state.buffer.replace(clampedOffset, clampedLength, text);
    if (!state.explicitGroupOpen) state.closeAutoGroup();

    state.dropSnapshot();
    state.markModified();
    notifyChange(DocumentChange{clampedOffset, clampedLength, text.size(), oldRevision,
                                state.buffer.revision(), false});
    notifyStateChanged();
}

void TextDocument::applyEdits(const std::vector<TextEdit>& edits, bool recordUndo) {
    Impl& state = *impl_;
    if (state.readOnly || edits.empty()) return;
    state.promoteMapping();

    // Validate + sort descending so earlier offsets stay valid while applying.
    std::vector<TextEdit> pending;
    pending.reserve(edits.size());
    const Size bufferLength = state.buffer.length();
    for (const TextEdit& edit : edits) {
        if (edit.offset > bufferLength) continue;
        TextEdit normalized = edit;
        normalized.length = std::min(normalized.length, bufferLength - normalized.offset);
        pending.push_back(std::move(normalized));
    }
    if (pending.empty()) return;
    // Overlapping edits: keep the one listed first in offset order (earlier
    // text) and drop later overlapping ones instead of corrupting the buffer.
    std::sort(pending.begin(), pending.end(),
              [](const TextEdit& a, const TextEdit& b) { return a.offset < b.offset; });
    std::vector<TextEdit> accepted;
    accepted.reserve(pending.size());
    {
        Size lastEnd = 0;
        bool first = true;
        for (const TextEdit& edit : pending) {
            if (!first && edit.offset < lastEnd) continue;
            first = false;
            accepted.push_back(edit);
            lastEnd = edit.offset + edit.length;
        }
    }
    pending = std::move(accepted);
    std::sort(pending.begin(), pending.end(),
              [](const TextEdit& a, const TextEdit& b) { return a.offset > b.offset; });

    const std::uint64_t oldRevision = state.buffer.revision();
    const bool ownGroup = !state.explicitGroupOpen;
    const bool suppressUndo = ownGroup && !recordUndo;
    if (suppressUndo) state.buffer.setUndoEnabled(false);
    if (ownGroup) {
        state.closeAutoGroup();
        state.buffer.beginGroup();
        state.autoGroupOpen = true;
    }

    Size minOffset = bufferLength;
    Size maxEnd = 0;
    Size lastOffset = bufferLength;
    // v1.4.4 (LIVE-R13-09 / SR-35): `minOffset == bufferLength` is NOT proof that
    // every edit was dropped - a pure append at end-of-document (or the very first
    // write into an empty buffer) has offset == bufferLength too. The old early
    // return skipped markModified()/notifyChange(), so an EOF-only insert never
    // reached the UI/LSP listeners. Track whether anything was actually replaced.
    bool appliedAny = false;
    for (const TextEdit& edit : pending) {
        // Reject overlapping edits instead of corrupting the buffer.
        if (edit.offset + edit.length > lastOffset) continue;
        lastOffset = edit.offset;
        state.buffer.replace(edit.offset, edit.length, edit.text);
        minOffset = std::min(minOffset, edit.offset);
        maxEnd = std::max(maxEnd, edit.offset + edit.text.size());
        appliedAny = true;
    }

    if (ownGroup) {
        state.closeAutoGroup();
        if (suppressUndo) state.buffer.setUndoEnabled(true);
    }

    if (!appliedAny) return;  // every edit was dropped as invalid

    state.dropSnapshot();
    state.markModified();
    DocumentChange change;
    change.offset = minOffset;
    change.oldRevision = oldRevision;
    change.newRevision = state.buffer.revision();
    change.insertedLength = maxEnd > minOffset ? maxEnd - minOffset : 0;
    change.removedLength = 0;
    notifyChange(change);
    notifyStateChanged();
}

void TextDocument::beginUndoGroup() {
    Impl& state = *impl_;
    if (state.explicitGroupOpen) return;
    state.closeAutoGroup();
    state.buffer.beginGroup();
    state.explicitGroupOpen = true;
}

void TextDocument::endUndoGroup() {
    Impl& state = *impl_;
    if (!state.explicitGroupOpen) return;
    state.buffer.endGroup();
    state.explicitGroupOpen = false;
    state.markModified();
    state.dropSnapshot();
    notifyStateChanged();
}

bool TextDocument::undo() {
    Impl& state = *impl_;
    state.closeAutoGroup();
    if (state.readOnly || !state.buffer.canUndo()) return false;
    const std::uint64_t oldRevision = state.buffer.revision();
    // v1.4.1 T4.1 (UI-R10-01 / BR-90): capture the pre-restore buffer so the
    // change listener learns the exact restored range (see ComputeRestoreRange).
    const bool trackRestoreRange = state.buffer.length() <= kMaxRestoreRangeBytes;
    std::string beforeText;
    Size beforeLineCount = 0;
    if (trackRestoreRange) {
        beforeLineCount = state.buffer.lineCount();
        beforeText = state.buffer.text();
    }
    if (!state.buffer.undo()) return false;
    state.dropSnapshot();
    DocumentChange change{0, 0, 0, oldRevision, state.buffer.revision(), true};
    if (trackRestoreRange) {
        const std::string afterText = state.buffer.text();
        if (ComputeRestoreRange(beforeText, afterText, &change)) {
            const Size afterLineCount = state.buffer.lineCount();
            const Size firstLine =
                state.buffer.lineOfOffset(std::min<Size>(change.offset, state.buffer.length()));
            FillRestoreLineRange(beforeText, beforeLineCount, afterLineCount, firstLine, &change);
        }
    }
    notifyChange(change);
    notifyStateChanged();
    return true;
}

bool TextDocument::redo() {
    Impl& state = *impl_;
    state.closeAutoGroup();
    if (state.readOnly || !state.buffer.canRedo()) return false;
    const std::uint64_t oldRevision = state.buffer.revision();
    const bool trackRestoreRange = state.buffer.length() <= kMaxRestoreRangeBytes;
    std::string beforeText;
    Size beforeLineCount = 0;
    if (trackRestoreRange) {
        beforeLineCount = state.buffer.lineCount();
        beforeText = state.buffer.text();
    }
    if (!state.buffer.redo()) return false;
    state.dropSnapshot();
    DocumentChange change{0, 0, 0, oldRevision, state.buffer.revision(), true};
    if (trackRestoreRange) {
        const std::string afterText = state.buffer.text();
        if (ComputeRestoreRange(beforeText, afterText, &change)) {
            const Size afterLineCount = state.buffer.lineCount();
            const Size firstLine =
                state.buffer.lineOfOffset(std::min<Size>(change.offset, state.buffer.length()));
            FillRestoreLineRange(beforeText, beforeLineCount, afterLineCount, firstLine, &change);
        }
    }
    notifyChange(change);
    notifyStateChanged();
    return true;
}

bool TextDocument::canUndo() const {
    const Impl& state = *impl_;
    return state.buffer.canUndo() || state.autoGroupOpen;
}

bool TextDocument::canRedo() const { return impl_->buffer.canRedo(); }

void TextDocument::setCaretForUndo(const Caret& caret) {
    impl_->buffer.setPendingCaretSnapshot(caret);
}

std::optional<Caret> TextDocument::takeRestoredCaret() {
    return impl_->buffer.takeRestoredCaret();
}

// ===========================================================================
// Dirty / revision
// ===========================================================================

bool TextDocument::modified() const { return impl_->modified(); }

void TextDocument::markClean() {
    impl_->markClean();
    notifyStateChanged();
}

void TextDocument::markModified() {
    impl_->markModified();
    notifyStateChanged();
}

std::uint64_t TextDocument::revision() const { return impl_->buffer.revision(); }

std::shared_ptr<const std::string> TextDocument::snapshot() {
    Impl& state = *impl_;
    std::lock_guard<std::mutex> lock(state.snapshotMutex);
    const std::uint64_t currentRevision = state.buffer.revision();
    if (state.snapshot && state.snapshotRevision == currentRevision) return state.snapshot;
    auto text = std::make_shared<const std::string>(state.buffer.text());
    state.snapshot = text;
    state.snapshotRevision = currentRevision;
    return text;
}

// ===========================================================================
// Persistence
// ===========================================================================

bool TextDocument::save(std::string* error) {
    if (error != nullptr) error->clear();
    Impl& state = *impl_;
    if (state.path.empty()) {
        if (error != nullptr) *error = "untitled documents need saveAs() with a target path";
        return false;
    }
    if (state.readOnly) {
        if (error != nullptr) *error = "document is read-only";
        return false;
    }
    return saveAs(state.path, error);
}

bool TextDocument::saveAs(const std::filesystem::path& newPath, std::string* error) {
    if (error != nullptr) error->clear();
    Impl& state = *impl_;
    if (newPath.empty()) {
        if (error != nullptr) *error = "save target path is empty";
        return false;
    }
    if (state.readOnly) {
        if (error != nullptr) *error = "document is read-only";
        return false;
    }

    // ---- validate the destination before touching anything --------------
    const PathValidation validation = PathSanitizer::validateOpenPath(PathUtf8(newPath));
    if (!validation.valid) {
        if (error != nullptr) *error = "invalid save path: " + validation.reason;
        return false;
    }

    // ---- compute the exact bytes that would be written ------------------
    state.closeAutoGroup();
    // Release any read-only file mapping first: Windows cannot atomically
    // replace a file that still has a section open (even a pristine buffer
    // that was never edited). See Impl::promoteMapping().
    state.promoteMapping();
    std::string text = state.buffer.text();
    std::vector<TextEdit> trimEdits;
    if (state.trimOnSave) {
        trimEdits = BuildTrailingWhitespaceEdits(text);
        if (!trimEdits.empty()) text = ApplyEditsToText(text, trimEdits);
    }

    EncodingKind targetEncoding = state.metadata.encoding;
    if (targetEncoding == EncodingKind::Unknown || targetEncoding == EncodingKind::Ascii) {
        // ASCII cannot represent non-ASCII edits; fall back to UTF-8 instead of
        // losing bytes. Pure ASCII content still round-trips unchanged.
        bool asciiOnly = true;
        for (const unsigned char byte : text) {
            if (byte >= 0x80) {
                asciiOnly = false;
                break;
            }
        }
        if (!asciiOnly) targetEncoding = EncodingKind::Utf8;
    }

    std::string bytes;
    std::string encodeError;
    if (!EncodeFromUtf8(text, targetEncoding, &bytes, &encodeError)) {
        if (error != nullptr) {
            *error = encodeError.empty() ? std::string("cannot encode document for saving")
                                         : encodeError;
        }
        return false;
    }

    AtomicWriteOptions options;
    options.flushToDisk = true;
    options.preserveAttributes = true;
    options.preserveTimestamps = false;
    std::error_code existsError;
    const bool targetExisted = std::filesystem::exists(newPath, existsError) && !existsError;
    // v1.4.4 (LIVE-R13-01 / BR-108): the live-agent interface may save a brand-new
    // file into a brand-new sub-directory of the trusted workspace (e.g.
    // `agent-probe/sub/new.md`). Create the missing parents recursively and
    // idempotently BEFORE the atomic write; a failure is reported through `error`
    // and leaves the document state untouched, exactly like a failed write. The
    // destination path has already passed PathSanitizer above and the caller (the
    // GUI host) has already canonicalised it below the trusted workspace root, so
    // this cannot be used to escape the workspace.
    const std::filesystem::path parent = newPath.parent_path();
    if (!parent.empty()) {
        std::error_code parentError;
        const bool parentExists = std::filesystem::exists(parent, parentError) && !parentError;
        if (!parentExists) {
            std::error_code createError;
            std::filesystem::create_directories(parent, createError);
            if (createError) {
                if (error != nullptr) {
                    *error = "cannot create parent directory: " + createError.message();
                }
                return false;
            }
        }
    }
    std::string writeError;
    if (!atomicWriteFile(newPath, bytes, options, &writeError)) {
        // Failure must not change document state (SV-10).
        if (error != nullptr) {
            *error = writeError.empty() ? std::string("atomic write failed") : writeError;
        }
        return false;
    }

    // ---- write succeeded: commit the in-memory transaction ---------------
    if (!targetExisted) {
        // The atomic writer's staging file is hidden+temporary; a brand new
        // user file must not keep those flags (hidden files confuse shell
        // tooling and some endpoint-protection policies deny writes to them).
        ::SetFileAttributesW(newPath.c_str(), FILE_ATTRIBUTE_NORMAL);
    }
    const bool pathChanged = !path::EqualI(PathUtf8(newPath), PathUtf8(state.path));
    if (!trimEdits.empty()) {
        // One undo group: Ctrl+Z reverts the trim that the save performed.
        applyEdits(trimEdits, true);
    }
    state.path = newPath;
    if (pathChanged || state.displayName.empty()) {
        state.displayName = WideToUtf8(newPath.filename().native());
        state.language = LanguageFromPath(PathUtf8(newPath));
    }
    state.metadata.encoding = targetEncoding;
    state.metadata.byteSize = bytes.size();
    state.metadata.hasBom = targetEncoding == EncodingKind::Utf8Bom ||
                            targetEncoding == EncodingKind::Utf16LE ||
                            targetEncoding == EncodingKind::Utf16BE;
    state.metadata.lineEnding = DetectLineEnding(text);
    state.metadata.eol = AnalyzeLineEndings(text);
    state.metadata.hadMixedEol = state.metadata.lineEnding == LineEnding::Mixed;

    state.disk.exists = true;
    state.disk.size = bytes.size();
    state.disk.contentHash = HashBytes(bytes);
    if (const auto info = queryFileInfo(newPath)) {
        state.disk.lastWriteTime = info->lastWriteTime;
    }
    state.markClean();
    notifyStateChanged();
    return true;
}

bool TextDocument::reload(std::string* error) {
    if (error != nullptr) error->clear();
    Impl& state = *impl_;
    if (state.path.empty()) {
        if (error != nullptr) *error = "untitled document has no file to reload";
        return false;
    }
    std::string bytes;
    std::string readError;
    if (!readAllBytes(state.path, &bytes, &readError, limits::kMaxFileLoadBytes)) {
        if (error != nullptr) {
            *error = readError.empty() ? std::string("cannot read file") : readError;
        }
        return false;
    }
    DecodeResult decoded = DecodeToUtf8(bytes);
    if (!decoded.ok) {
        if (error != nullptr) {
            *error = decoded.error.empty() ? std::string("cannot decode file") : decoded.error;
        }
        return false;
    }

    state.closeAutoGroup();
    state.buffer.reset(std::move(decoded.utf8));
    state.metadata = decoded.meta;
    state.metadata.byteSize = bytes.size();
    state.buffer.clearUndo();
    state.disk.exists = true;
    state.disk.size = bytes.size();
    state.disk.contentHash = HashBytes(bytes);
    if (const auto info = queryFileInfo(state.path)) {
        state.disk.lastWriteTime = info->lastWriteTime;
    }
    state.markClean();
    state.dropSnapshot();
    notifyStateChanged();
    return true;
}

// ===========================================================================
// External change detection
// ===========================================================================

TextDocument::ExternalState TextDocument::pollExternalState() {
    Impl& state = *impl_;
    if (state.path.empty()) return ExternalState::Unchanged;

    const std::optional<FileInfo> info = queryFileInfo(state.path);
    if (!info.has_value()) return ExternalState::Deleted;

    if (state.disk.exists && info->size == state.disk.size &&
        info->lastWriteTime == state.disk.lastWriteTime) {
        return ExternalState::Unchanged;
    }

    // Size/timestamp differ: fall back to a byte-level comparison (hash) so a
    // touch without content change stays "Unchanged".
    std::string bytes;
    std::string readError;
    if (!readAllBytes(state.path, &bytes, &readError, limits::kMaxFileLoadBytes)) {
        return ExternalState::Unreadable;
    }
    const std::uint64_t hash = HashBytes(bytes);
    if (state.disk.exists && hash == state.disk.contentHash) {
        state.disk.size = info->size;
        state.disk.lastWriteTime = info->lastWriteTime;
        return ExternalState::Unchanged;
    }
    return ExternalState::Changed;
}

std::optional<std::string> TextDocument::readExternalBytes() const {
    const Impl& state = *impl_;
    if (state.path.empty()) return std::nullopt;
    std::string bytes;
    std::string readError;
    if (!readAllBytes(state.path, &bytes, &readError, limits::kMaxFileLoadBytes)) {
        return std::nullopt;
    }
    return bytes;
}

void TextDocument::refreshDiskFingerprint() {
    Impl& state = *impl_;
    if (state.path.empty()) {
        state.disk = Impl::DiskFingerprint{};
        return;
    }
    const std::optional<FileInfo> info = queryFileInfo(state.path);
    if (!info.has_value()) {
        state.disk = Impl::DiskFingerprint{};
        return;
    }
    bool ok = false;
    const std::uint64_t hash = HashFile(state.path, &ok);
    state.disk.exists = true;
    state.disk.size = info->size;
    state.disk.lastWriteTime = info->lastWriteTime;
    state.disk.contentHash = ok ? hash : 0;
}

// ===========================================================================
// Settings hints
// ===========================================================================

void TextDocument::setReadOnly(bool readOnly) {
    if (impl_->readOnly == readOnly) return;
    impl_->readOnly = readOnly;
    notifyStateChanged();
}

bool TextDocument::readOnly() const { return impl_->readOnly; }

void TextDocument::setTrimTrailingWhitespaceOnSave(bool trim) {
    impl_->trimOnSave = trim;
}

bool TextDocument::trimTrailingWhitespaceOnSave() const { return impl_->trimOnSave; }

// ===========================================================================
// Notifications
// ===========================================================================

Size TextDocument::addChangeListener(ChangeCallback callback) {
    if (!callback) return 0;
    Impl& state = *impl_;
    std::lock_guard<std::mutex> lock(state.listenerMutex);
    const Size token = state.nextListenerToken++;
    state.changeListeners.emplace(token, std::move(callback));
    return token;
}

void TextDocument::removeChangeListener(Size token) {
    Impl& state = *impl_;
    std::lock_guard<std::mutex> lock(state.listenerMutex);
    state.changeListeners.erase(token);
}

Size TextDocument::addStateListener(StateCallback callback) {
    if (!callback) return 0;
    Impl& state = *impl_;
    std::lock_guard<std::mutex> lock(state.listenerMutex);
    const Size token = state.nextListenerToken++;
    state.stateListeners.emplace(token, std::move(callback));
    return token;
}

void TextDocument::removeStateListener(Size token) {
    Impl& state = *impl_;
    std::lock_guard<std::mutex> lock(state.listenerMutex);
    state.stateListeners.erase(token);
}

void TextDocument::notifyStateChanged() {
    Impl& state = *impl_;
    std::vector<StateCallback> callbacks;
    {
        std::lock_guard<std::mutex> lock(state.listenerMutex);
        callbacks.reserve(state.stateListeners.size());
        for (const auto& [token, callback] : state.stateListeners) {
            (void)token;
            callbacks.push_back(callback);
        }
    }
    for (const StateCallback& callback : callbacks) callback();
}

Size TextDocument::estimatedMemory() const {
    const Impl& state = *impl_;
    Size total = state.buffer.memoryUsage();
    total += state.metadata.byteSize;
    std::lock_guard<std::mutex> lock(state.snapshotMutex);
    if (state.snapshot) total += state.snapshot->size();
    return total;
}

// Change listeners are notified from the member functions above; the helper is
// private to the translation unit because it is not part of the public header.
void TextDocument::notifyChange(const DocumentChange& change) {
    Impl& state = *impl_;
    std::vector<ChangeCallback> callbacks;
    {
        std::lock_guard<std::mutex> lock(state.listenerMutex);
        callbacks.reserve(state.changeListeners.size());
        for (const auto& [token, callback] : state.changeListeners) {
            (void)token;
            callbacks.push_back(callback);
        }
    }
    for (const ChangeCallback& callback : callbacks) callback(change);
}

}  // namespace npide
