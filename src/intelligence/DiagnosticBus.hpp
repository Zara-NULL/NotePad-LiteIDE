// SPDX-License-Identifier: MIT
// Diagnostic aggregation bus (FR-13): tree-sitter syntax, LSP and compiler
// diagnostics are merged, deduplicated and exposed to the UI.
#pragma once

#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#include "core/Types.hpp"

namespace npide {

class DiagnosticBus {
public:
    using Listener = std::function<void(std::string_view file)>;

    DiagnosticBus() = default;
    DiagnosticBus(const DiagnosticBus&) = delete;
    DiagnosticBus& operator=(const DiagnosticBus&) = delete;

    // Replaces all diagnostics of `source` for `file` (source = "tree-sitter",
    // "clangd", "cl.exe", ...).
    void replace(std::string_view source, std::string_view file,
                 std::vector<Diagnostic> diagnostics);
    void clearSource(std::string_view source);
    void clearFile(std::string_view file);
    void clearAll();

    std::vector<Diagnostic> forFile(std::string_view file) const;
    std::vector<Diagnostic> all() const;
    int errorCount(std::string_view file) const;
    int warningCount(std::string_view file) const;
    int totalErrors() const;
    int totalWarnings() const;

    void addListener(Listener listener);
    void notify(std::string_view file);

    static std::vector<Diagnostic> deduplicate(const std::vector<Diagnostic>& input);

private:
    struct Key {
        std::string file;
        std::string source;
        bool operator<(const Key& other) const {
            if (file != other.file) return file < other.file;
            return source < other.source;
        }
    };
    mutable std::mutex mutex_;
    std::map<Key, std::vector<Diagnostic>> entries_;
    std::vector<Listener> listeners_;
};

}  // namespace npide
