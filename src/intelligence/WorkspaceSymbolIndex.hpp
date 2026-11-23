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

struct SymbolRecord {
    std::string name;
    std::string kind;      // function/class/struct/enum/macro/table-field/variable
    std::string file;
    Range range;
    std::string container; // enclosing scope label, may be empty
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
