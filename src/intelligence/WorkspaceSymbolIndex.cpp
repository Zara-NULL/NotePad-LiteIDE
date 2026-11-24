// SPDX-License-Identifier: MIT
// Background workspace symbol index (FR-18 / W4.3 / SB-I03 / SB-D03):
// F12 definitions, Shift+F12 references, Ctrl+T fuzzy search and per-file
// outlines built from tree-sitter scopes (no LSP required).
#include "intelligence/WorkspaceSymbolIndex.hpp"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "core/LanguageId.hpp"
#include "core/PathUtil.hpp"
#include "core/StringUtil.hpp"
#include "core/ThreadPool.hpp"
#include "core/Types.hpp"
#include "intelligence/BreadcrumbTracker.hpp"
#include "intelligence/LanguageData.hpp"
#include "intelligence/LanguageRegistry.hpp"
#include "intelligence/TsEngine.hpp"
#include "security/Limits.hpp"
#include "security/PathSanitizer.hpp"

namespace npide {
namespace {

namespace fs = std::filesystem;

constexpr std::size_t kMaxReferencesPerFile = 4000;
constexpr std::size_t kMaxTotalReferences = 400000;
constexpr std::size_t kBinaryProbeBytes = 4096;

bool looksBinary(std::string_view text) {
    const std::size_t limit = std::min(text.size(), kBinaryProbeBytes);
    for (std::size_t i = 0; i < limit; ++i) {
        if (text[i] == '\0') return true;
    }
    return false;
}

bool readTextFile(const fs::path& path, std::string* out) {
    std::error_code error;
    const auto size = fs::file_size(path, error);
    if (error || size > limits::kSymbolIndexMaxFileBytes) return false;
    std::ifstream stream(path, std::ios::binary);
    if (!stream) return false;
    out->assign(std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>());
    return true;
}

bool isIdentStart(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
}

bool isIdentChar(char c) { return isIdentStart(c) || (c >= '0' && c <= '9'); }

std::string mapScopeKind(std::string_view kind) {
    if (kind == "namespace") return "namespace";
    if (kind == "module") return "table-field";
    if (kind == "method") return "method";
    if (kind == "function") return "function";
    if (kind == "class") return "class";
    if (kind == "struct" || kind == "union") return "struct";
    if (kind == "enum") return "enum";
    if (kind == "macro") return "macro";
    if (kind == "type") return "type";
    if (kind == "heading") return "heading";
    return std::string(kind);
}

int kindPriority(std::string_view kind) {
    if (kind == "function") return 0;
    if (kind == "method") return 1;
    if (kind == "class") return 2;
    if (kind == "struct") return 3;
    if (kind == "enum") return 4;
    if (kind == "type") return 5;
    if (kind == "macro") return 6;
    return 7;
}

struct Extraction {
    std::vector<SymbolRecord> definitions;
    std::vector<SymbolRecord> outline;
    std::vector<std::pair<std::string, SymbolRecord>> references;
};

void extractSymbols(const std::string& file, const std::string& text, LanguageId language,
                    Extraction* extraction) {
    BreadcrumbTracker tracker;
    if (language == LanguageId::Json || language == LanguageId::Jsonc) {
        tracker.buildJson(text, language);
    } else {
        TsEngine engine;
        TsParseStats stats;
        TsTree tree = engine.parse(text, language, 40.0, &stats);
        if (tree.valid()) {
            tracker.build(engine, tree, text, language);
        } else {
            // T1.4: non-Tree-sitter languages still get lexical outline /
            // breadcrumbs / references instead of silently returning empty.
            tracker.buildLexical(text, language);
        }
    }
    const std::string fileKey = file;
    for (const BreadcrumbTracker::Scope& scope : tracker.scopes()) {
        SymbolRecord record;
        record.name = scope.label;
        record.kind = mapScopeKind(scope.kind);
        record.file = fileKey;
        record.range = Range{Position{scope.startRow, scope.startColumn},
                             Position{scope.endRow, scope.endColumn}};
        if (scope.parent >= 0 && static_cast<std::size_t>(scope.parent) < tracker.scopes().size()) {
            record.container = tracker.scopes()[static_cast<std::size_t>(scope.parent)].label;
        }
        if (record.name.empty()) continue;
        extraction->definitions.push_back(record);
        extraction->outline.push_back(std::move(record));
    }
    if (extraction->references.size() >= kMaxReferencesPerFile) return;
    // Lexical reference scan (Shift+F12 without a semantic engine).
    std::size_t line = 0;
    std::size_t lineStart = 0;
    for (std::size_t i = 0; i < text.size() && extraction->references.size() < kMaxReferencesPerFile; ++i) {
        const char c = text[i];
        if (c == '\n') {
            ++line;
            lineStart = i + 1;
            continue;
        }
        if (!isIdentStart(c)) continue;
        const std::size_t start = i;
        while (i < text.size() && isIdentChar(text[i])) ++i;
        const std::string_view word = std::string_view(text).substr(start, i - start);
        if (word.size() < 2) continue;
        if (langdata::isKeyword(language, word)) continue;
        SymbolRecord record;
        record.name = std::string(word);
        record.kind = "reference";
        record.file = fileKey;
        record.range = Range{Position{line, start - lineStart}, Position{line, i - lineStart}};
        extraction->references.emplace_back(record.name, std::move(record));
    }
}

}  // namespace

struct WorkspaceSymbolIndex::Impl {
    struct Core {
        explicit Core(ThreadPool& threadPool) : pool(threadPool) {}

        ThreadPool& pool;
        mutable std::mutex mutex;
        std::map<std::string, std::vector<SymbolRecord>> definitions;
        std::map<std::string, std::vector<SymbolRecord>> references;
        std::map<std::string, std::vector<SymbolRecord>> fileOutline;
        std::atomic<bool> building{false};
        std::atomic<bool> cancelled{false};
        std::atomic<int> indexedFiles{0};
        std::atomic<int> symbolCountValue{0};
        std::atomic<std::size_t> referenceCount{0};
        std::string lastError;

        void clearIndex() {
            std::lock_guard<std::mutex> lock(mutex);
            definitions.clear();
            references.clear();
            fileOutline.clear();
            indexedFiles.store(0);
            symbolCountValue.store(0);
            referenceCount.store(0);
        }

        void removeFile(const std::string& file) {
            std::lock_guard<std::mutex> lock(mutex);
            for (auto it = definitions.begin(); it != definitions.end();) {
                std::vector<SymbolRecord>& records = it->second;
                records.erase(std::remove_if(records.begin(), records.end(),
                                             [&file](const SymbolRecord& record) { return record.file == file; }),
                              records.end());
                if (records.empty()) {
                    it = definitions.erase(it);
                } else {
                    ++it;
                }
            }
            for (auto it = references.begin(); it != references.end();) {
                std::vector<SymbolRecord>& records = it->second;
                records.erase(std::remove_if(records.begin(), records.end(),
                                             [&file](const SymbolRecord& record) { return record.file == file; }),
                              records.end());
                if (records.empty()) {
                    it = references.erase(it);
                } else {
                    ++it;
                }
            }
            fileOutline.erase(file);
        }

        void commitFile(const std::string& file, Extraction extraction) {
            std::lock_guard<std::mutex> lock(mutex);
            const std::size_t newSymbols = extraction.definitions.size();
            for (SymbolRecord record : extraction.definitions) {
                definitions[record.name].push_back(std::move(record));
            }
            int added = 0;
            for (auto& entry : extraction.references) {
                if (referenceCount.load() >= kMaxTotalReferences) break;
                references[entry.first].push_back(std::move(entry.second));
                referenceCount.fetch_add(1);
                ++added;
            }
            (void)added;
            if (!extraction.outline.empty()) {
                fileOutline[file] = std::move(extraction.outline);
                indexedFiles.fetch_add(1);
                symbolCountValue.fetch_add(static_cast<int>(newSymbols));
            }
        }

        void setLastError(std::string message) {
            std::lock_guard<std::mutex> lock(mutex);
            lastError = std::move(message);
        }

        void refreshSymbolCount() {
            std::lock_guard<std::mutex> lock(mutex);
            symbolCountValue.store(static_cast<int>(definitions.size()));
        }

        void indexOneFile(const fs::path& path, bool collectReferences) {
            std::string text;
            if (!readTextFile(path, &text) || looksBinary(text)) return;
            const LanguageId language = LanguageRegistry::fromPath(path::PathToUtf8(path));
            if (language == LanguageId::PlainText) return;
            Extraction extraction;
            extractSymbols(path::PathToUtf8(path), text, language, &extraction);
            if (!collectReferences) extraction.references.clear();
            if (extraction.definitions.empty() && extraction.references.empty()) return;
            std::lock_guard<std::mutex> lock(mutex);
            for (SymbolRecord& record : extraction.definitions) definitions[record.name].push_back(std::move(record));
            for (auto& entry : extraction.references) {
                if (referenceCount.load() >= kMaxTotalReferences) break;
                references[entry.first].push_back(std::move(entry.second));
                referenceCount.fetch_add(1);
            }
            if (!extraction.outline.empty()) {
                fileOutline[path::PathToUtf8(path)] = std::move(extraction.outline);
                indexedFiles.fetch_add(1);
            }
            symbolCountValue.store(static_cast<int>(definitions.size()));
        }

        bool shouldCancel() const { return cancelled.load(); }
    };

    explicit Impl(ThreadPool& pool) : threadPool(pool), core(std::make_shared<Core>(pool)) {}

    ThreadPool& threadPool;
    std::shared_ptr<Core> core;
};

WorkspaceSymbolIndex::WorkspaceSymbolIndex(ThreadPool& pool) : impl_(std::make_unique<Impl>(pool)) {}

WorkspaceSymbolIndex::~WorkspaceSymbolIndex() {
    stop();
}

void WorkspaceSymbolIndex::start(const std::filesystem::path& root, bool trusted, ProgressCallback progress,
                                 DoneCallback done) {
    auto core = impl_->core;
    core->cancelled.store(false);
    core->building.store(true);
    core->clearIndex();
    if (!trusted) {
        // SB-I01 restricted mode: only the documents the UI explicitly pushes
        // via updateFile() are indexed; no directory walk happens.
        core->pool.post([core, done]() {
            core->setLastError(std::string());
            core->building.store(false);
            if (done) done();
        });
        return;
    }
    core->pool.post([core, root, progress, done]() {
        PathSanitizer::CycleGuard cycleGuard;
        std::string lastError;
        int processed = 0;
        int total = 0;
        std::vector<fs::path> files;
        bool truncated = false;
        std::error_code error;
        for (fs::recursive_directory_iterator it(root, fs::directory_options::skip_permission_denied, error), end;
             it != end && !error; it.increment(error)) {
            if (core->shouldCancel()) break;
            if (it->is_symlink(error)) {
                it.disable_recursion_pending();
                continue;
            }
            const std::string name = path::PathToUtf8(it->path().filename());
            if (it->is_directory(error)) {
                if (PathSanitizer::isBlacklistedDirectory(name)) {
                    it.disable_recursion_pending();
                    continue;
                }
                if (!cycleGuard.visit(it->path())) {
                    it.disable_recursion_pending();
                    continue;
                }
                continue;
            }
            if (!it->is_regular_file(error)) continue;
            if (LanguageRegistry::fromPath(path::PathToUtf8(it->path())) == LanguageId::PlainText) continue;
            files.push_back(it->path());
            if (files.size() >= limits::kMaxIndexedFiles) {
                truncated = true;
                break;
            }
        }
        total = static_cast<int>(files.size());
        if (progress) progress(0, total);
        for (const fs::path& file : files) {
            if (core->shouldCancel()) break;
            core->indexOneFile(file, true);
            ++processed;
            if (progress && (processed % 25 == 0 || processed == total)) progress(processed, total);
        }
        if (core->shouldCancel()) {
            core->setLastError("cancelled");
        } else if (truncated) {
            core->setLastError("文件数量超过 30,000，索引已截断");
        } else {
            core->setLastError(std::string());
        }
        core->refreshSymbolCount();
        core->building.store(false);
        if (done) done();
    });
}

void WorkspaceSymbolIndex::stop() {
    if (impl_) impl_->core->cancelled.store(true);
}

bool WorkspaceSymbolIndex::building() const { return impl_->core->building.load(); }

void WorkspaceSymbolIndex::clear() { impl_->core->clearIndex(); }

void WorkspaceSymbolIndex::updateFile(const std::filesystem::path& file, std::string_view text,
                                      LanguageId language) {
    if (file.empty()) return;
    std::string textCopy(text);
    if (looksBinary(textCopy)) return;
    if (language == LanguageId::PlainText) language = LanguageRegistry::fromPath(path::PathToUtf8(file));
    if (language == LanguageId::PlainText) return;
    const std::string fileKey = path::PathToUtf8(file);
    Extraction extraction;
    extractSymbols(fileKey, textCopy, language, &extraction);
    impl_->core->removeFile(fileKey);
    impl_->core->commitFile(fileKey, std::move(extraction));
}

std::vector<SymbolRecord> WorkspaceSymbolIndex::findDefinitions(std::string_view name) const {
    std::lock_guard<std::mutex> lock(impl_->core->mutex);
    std::vector<SymbolRecord> result;
    const auto found = impl_->core->definitions.find(std::string(name));
    if (found == impl_->core->definitions.end()) return result;
    result = found->second;
    std::sort(result.begin(), result.end(), [](const SymbolRecord& a, const SymbolRecord& b) {
        const int priorityA = kindPriority(a.kind);
        const int priorityB = kindPriority(b.kind);
        if (priorityA != priorityB) return priorityA < priorityB;
        if (a.file != b.file) return a.file < b.file;
        return a.range.start.line < b.range.start.line;
    });
    return result;
}

std::vector<SymbolRecord> WorkspaceSymbolIndex::findReferences(std::string_view name) const {
    std::lock_guard<std::mutex> lock(impl_->core->mutex);
    std::vector<SymbolRecord> result;
    const auto found = impl_->core->references.find(std::string(name));
    if (found == impl_->core->references.end()) return result;
    result = found->second;
    if (result.size() > 500) result.resize(500);
    std::sort(result.begin(), result.end(), [](const SymbolRecord& a, const SymbolRecord& b) {
        if (a.file != b.file) return a.file < b.file;
        return a.range.start.line < b.range.start.line;
    });
    return result;
}

std::vector<SymbolRecord> WorkspaceSymbolIndex::search(std::string_view query, std::size_t maxResults) const {
    struct Scored {
        SymbolRecord record;
        int score = 0;
    };
    std::vector<Scored> scored;
    {
        std::lock_guard<std::mutex> lock(impl_->core->mutex);
        scored.reserve(impl_->core->definitions.size());
        for (const auto& entry : impl_->core->definitions) {
            const std::string_view name = entry.first;
            int score = 0;
            if (query.empty()) {
                score = 100;
            } else {
                const int fuzzy = str::FuzzyMatch(name, query, false);
                if (fuzzy < 0) continue;
                score = fuzzy + 100;
                if (str::StartsWithI(name, query)) score += 300;
                if (name.size() == query.size()) score += 300;
            }
            for (const SymbolRecord& record : entry.second) {
                Scored item;
                item.record = record;
                item.score = score;
                scored.push_back(std::move(item));
                if (scored.size() > 20000) break;
            }
        }
    }
    std::sort(scored.begin(), scored.end(), [](const Scored& a, const Scored& b) {
        if (a.score != b.score) return a.score > b.score;
        if (a.record.name != b.record.name) return a.record.name < b.record.name;
        if (a.record.file != b.record.file) return a.record.file < b.record.file;
        return a.record.range.start.line < b.record.range.start.line;
    });
    std::vector<SymbolRecord> result;
    result.reserve(std::min(scored.size(), maxResults));
    for (const Scored& item : scored) {
        result.push_back(item.record);
        if (result.size() >= maxResults) break;
    }
    return result;
}

std::vector<SymbolRecord> WorkspaceSymbolIndex::outlineFor(std::string_view file) const {
    std::lock_guard<std::mutex> lock(impl_->core->mutex);
    const auto found = impl_->core->fileOutline.find(std::string(file));
    if (found == impl_->core->fileOutline.end()) return {};
    std::vector<SymbolRecord> result = found->second;
    std::sort(result.begin(), result.end(), [](const SymbolRecord& a, const SymbolRecord& b) {
        if (a.range.start.line != b.range.start.line) return a.range.start.line < b.range.start.line;
        return a.range.start.column < b.range.start.column;
    });
    return result;
}

std::size_t WorkspaceSymbolIndex::indexedFileCount() const {
    return static_cast<std::size_t>(impl_->core->indexedFiles.load());
}

std::size_t WorkspaceSymbolIndex::symbolCount() const {
    return static_cast<std::size_t>(impl_->core->symbolCountValue.load());
}

std::string WorkspaceSymbolIndex::lastError() const {
    std::lock_guard<std::mutex> lock(impl_->core->mutex);
    return impl_->core->lastError;
}

}  // namespace npide
