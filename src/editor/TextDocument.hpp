// SPDX-License-Identifier: MIT
// Document model: PieceTable + encoding metadata + undo grouping + dirty
// state + atomic save + external change detection (FR-01/02/03/05).
#pragma once

#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "core/LanguageId.hpp"
#include "core/PieceTable.hpp"
#include "core/TextCodec.hpp"
#include "core/Types.hpp"

namespace npide {

class TextDocument : public std::enable_shared_from_this<TextDocument> {
public:
    enum class ExternalState : std::uint8_t {
        Unchanged = 0,
        Changed,      // bytes or timestamp differ from what we loaded/saved
        Deleted,
        Unreadable,
    };

    // ---- construction ---------------------------------------------------
    static std::shared_ptr<TextDocument> load(const std::filesystem::path& path,
                                              std::string* error);
    // Used by the session restore path (draft text with original metadata).
    static std::shared_ptr<TextDocument> fromText(const std::filesystem::path& path,
                                                  std::string utf8Text,
                                                  TextMetadata metadata,
                                                  std::string* error);
    static std::shared_ptr<TextDocument> createUntitled(std::string displayName,
                                                        std::string initialText = {});

    ~TextDocument();
    TextDocument(const TextDocument&) = delete;
    TextDocument& operator=(const TextDocument&) = delete;

    // ---- identity -------------------------------------------------------
    const std::filesystem::path& path() const;
    bool isUntitled() const;
    std::string displayName() const;
    std::string displayPath() const;      // full path or display name
    const std::string& draftId() const;   // stable per document instance

    // ---- content --------------------------------------------------------
    PieceTable& buffer();
    const PieceTable& buffer() const;
    Size length() const;
    Size lineCount() const;
    std::string lineText(Size line) const;

    const TextMetadata& metadata() const;
    EncodingKind encoding() const;
    LineEnding lineEnding() const;
    void setEncoding(EncodingKind encoding);
    void setLineEnding(LineEnding ending);

    LanguageId language() const;
    void setLanguage(LanguageId language);

    // ---- editing (undo grouped) ----------------------------------------
    void insertText(Size offset, std::string_view text, bool coalesceTyping = false);
    void eraseRange(Size offset, Size length, bool coalesceTyping = false);
    void replaceRange(Size offset, Size length, std::string_view text);
    // Applies a batch of edits as one undo group (Quick Fix, formatting).
    void applyEdits(const std::vector<TextEdit>& edits, bool recordUndo = true);
    void beginUndoGroup();
    void endUndoGroup();
    bool undo();
    bool redo();
    bool canUndo() const;
    bool canRedo() const;
    void setCaretForUndo(const Caret& caret);
    std::optional<Caret> takeRestoredCaret();

    // ---- dirty / revision ----------------------------------------------
    bool modified() const;
    void markClean();
    void markModified();
    std::uint64_t revision() const;
    // Immutable copy used by background threads (cached until next edit).
    std::shared_ptr<const std::string> snapshot();

    // ---- persistence ----------------------------------------------------
    bool save(std::string* error);                       // atomic + lossless EOL/BOM
    bool saveAs(const std::filesystem::path& newPath, std::string* error);
    // Re-reads from disk, resetting undo history. Fails if the file is gone.
    bool reload(std::string* error);

    // ---- external change detection --------------------------------------
    ExternalState pollExternalState();
    // Reads the bytes currently on disk (for diff / comparison prompts).
    std::optional<std::string> readExternalBytes() const;
    // Records the current on-disk fingerprint (after save / reload).
    void refreshDiskFingerprint();

    // ---- settings hints --------------------------------------------------
    void setReadOnly(bool readOnly);
    bool readOnly() const;
    void setTrimTrailingWhitespaceOnSave(bool trim);
    bool trimTrailingWhitespaceOnSave() const;

    // ---- notifications ---------------------------------------------------
    using ChangeCallback = std::function<void(const DocumentChange&)>;
    using StateCallback = std::function<void()>;
    Size addChangeListener(ChangeCallback callback);
    void removeChangeListener(Size token);
    Size addStateListener(StateCallback callback);
    void removeStateListener(Size token);

    // Called by the view after edits so listeners can update titles/status.
    void notifyStateChanged();

    Size estimatedMemory() const;

private:
    TextDocument();
    struct Impl;

    // Appended during implementation (internal helper, no public contract
    // change): fans a DocumentChange out to every registered listener.
    void notifyChange(const DocumentChange& change);

    std::unique_ptr<Impl> impl_;
};

}  // namespace npide
