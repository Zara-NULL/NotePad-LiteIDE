// SPDX-License-Identifier: MIT
// Background workspace symbol index (FR-18): F12 / Shift+F12 / Ctrl+T and the
// outline fallback, based on tree-sitter tags (no LSP required).
#pragma once

#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "core/LanguageId.hpp"
#include "core/ThreadPool.hpp"
#include "core/Types.hpp"

namespace npide {

// T2.7 / BR-65: blanks out comments and string literals (same byte length,
// line breaks preserved) using the shared language-aware lexer. The completion
// engine and the reference scan both consume this so a word inside a comment or
// a literal can never become a completion candidate / reference.
std::string BlankCommentsAndStrings(std::string_view text, LanguageId language);

// One indexed symbol. Definitions carry `declaration == true`; reference hits
// carry `kind == "reference"` together with the read/write kind and the
// receiver/namespace qualifier observed at the call site (v1.2.0 T2.4).
struct SymbolRecord {
    std::string name;
    std::string kind;      // function/class/struct/enum/macro/type/variable/
                           // field/parameter/method/enum-member/namespace/
                           // module/table-field/property/reference
    std::string file;
    Range range;
    std::string container;  // enclosing scope label, may be empty
    std::string qualifier;  // reference receiver/namespace: "M", "ns", "self", "obj"
    bool writeAccess = false;  // reference appears on the assignment LHS / ++ / --
    bool declaration = true;   // false for pure reference occurrences
};

class WorkspaceSymbolIndex {
public:
    explicit WorkspaceSymbolIndex(ThreadPool& pool);
    ~WorkspaceSymbolIndex();

    WorkspaceSymbolIndex(const WorkspaceSymbolIndex&) = delete;
    WorkspaceSymbolIndex& operator=(const WorkspaceSymbolIndex&) = delete;

    using ProgressCallback = std::function<void(int done, int total)>;
    using DoneCallback = std::function<void()>;

    // Async index build. Rebuilds from scratch when `force` is set.
    void start(const std::filesystem::path& root, bool trusted,
               ProgressCallback progress = {}, DoneCallback done = {});
    void stop();
    bool building() const;
    void clear();

    // Incremental update for one open document.
    void updateFile(const std::filesystem::path& file, std::string_view text,
                    LanguageId language);

    // T0.3 / T2.4: files the active document depends on (#include / import /
    // require). Records living in these files are ranked first so F12 /
    // Shift+F12 / completion prefer the project's own headers and modules.
    void setPreferredFiles(std::vector<std::string> files);
    std::size_t preferredFileCount() const;

    // Qualifier-aware lookup: "Game:start", "ns::fn" and "obj.field" are
    // resolved against the stored container when the plain name is ambiguous.
    std::vector<SymbolRecord> findDefinitions(std::string_view name) const;
    std::vector<SymbolRecord> findReferences(std::string_view name) const;
    std::vector<SymbolRecord> search(std::string_view query,
                                     std::size_t maxResults = 100) const;
    std::vector<SymbolRecord> outlineFor(std::string_view file) const;

    std::size_t indexedFileCount() const;
    std::size_t symbolCount() const;
    std::string lastError() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace npide
