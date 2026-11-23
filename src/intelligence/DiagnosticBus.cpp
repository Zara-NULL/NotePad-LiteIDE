// SPDX-License-Identifier: MIT
// Diagnostic aggregation bus (FR-13).
#include "intelligence/DiagnosticBus.hpp"

#include <algorithm>
#include <cstddef>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "core/Types.hpp"

namespace npide {
namespace {

bool sameDiagnostic(const Diagnostic& a, const Diagnostic& b) {
    return a.range == b.range && a.severity == b.severity && a.message == b.message && a.source == b.source &&
           a.code == b.code;
}

bool lessDiagnostic(const Diagnostic& a, const Diagnostic& b) {
    if (a.range.start.line != b.range.start.line) return a.range.start.line < b.range.start.line;
    if (a.range.start.column != b.range.start.column) return a.range.start.column < b.range.start.column;
    if (a.range.end.line != b.range.end.line) return a.range.end.line < b.range.end.line;
    if (a.range.end.column != b.range.end.column) return a.range.end.column < b.range.end.column;
    if (a.severity != b.severity) return static_cast<int>(a.severity) < static_cast<int>(b.severity);
    return a.message < b.message;
}

}  // namespace

void DiagnosticBus::replace(std::string_view source, std::string_view file,
                            std::vector<Diagnostic> diagnostics) {
    std::lock_guard<std::mutex> lock(mutex_);
    Key key{std::string(file), std::string(source)};
    if (diagnostics.empty()) {
        entries_.erase(key);
        return;
    }
    for (Diagnostic& diagnostic : diagnostics) {
        diagnostic.file = std::string(file);
    }
    entries_[std::move(key)] = deduplicate(diagnostics);
}

void DiagnosticBus::clearSource(std::string_view source) {
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto it = entries_.begin(); it != entries_.end();) {
        if (it->first.source == source) {
            it = entries_.erase(it);
        } else {
            ++it;
        }
    }
}

void DiagnosticBus::clearFile(std::string_view file) {
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto it = entries_.begin(); it != entries_.end();) {
        if (it->first.file == file) {
            it = entries_.erase(it);
        } else {
            ++it;
        }
    }
}

void DiagnosticBus::clearAll() {
    std::lock_guard<std::mutex> lock(mutex_);
    entries_.clear();
}

std::vector<Diagnostic> DiagnosticBus::forFile(std::string_view file) const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<Diagnostic> result;
    const Key lower{std::string(file), std::string()};
    for (const auto& entry : entries_) {
        if (entry.first.file == lower.file) {
            result.insert(result.end(), entry.second.begin(), entry.second.end());
        }
    }
    std::sort(result.begin(), result.end(), lessDiagnostic);
    return result;
}

std::vector<Diagnostic> DiagnosticBus::all() const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<Diagnostic> result;
    for (const auto& entry : entries_) {
        result.insert(result.end(), entry.second.begin(), entry.second.end());
    }
    std::sort(result.begin(), result.end(), [](const Diagnostic& a, const Diagnostic& b) {
        if (a.file != b.file) return a.file < b.file;
        return lessDiagnostic(a, b);
    });
    return result;
}

int DiagnosticBus::errorCount(std::string_view file) const {
    const std::vector<Diagnostic> diagnostics = forFile(file);
    return static_cast<int>(std::count_if(diagnostics.begin(), diagnostics.end(), [](const Diagnostic& d) {
        return d.severity == Severity::Error;
    }));
}

int DiagnosticBus::warningCount(std::string_view file) const {
    const std::vector<Diagnostic> diagnostics = forFile(file);
    return static_cast<int>(std::count_if(diagnostics.begin(), diagnostics.end(), [](const Diagnostic& d) {
        return d.severity == Severity::Warning;
    }));
}

int DiagnosticBus::totalErrors() const {
    const std::vector<Diagnostic> diagnostics = all();
    return static_cast<int>(std::count_if(diagnostics.begin(), diagnostics.end(), [](const Diagnostic& d) {
        return d.severity == Severity::Error;
    }));
}

int DiagnosticBus::totalWarnings() const {
    const std::vector<Diagnostic> diagnostics = all();
    return static_cast<int>(std::count_if(diagnostics.begin(), diagnostics.end(), [](const Diagnostic& d) {
        return d.severity == Severity::Warning;
    }));
}

void DiagnosticBus::addListener(Listener listener) {
    std::lock_guard<std::mutex> lock(mutex_);
    listeners_.push_back(std::move(listener));
}

void DiagnosticBus::notify(std::string_view file) {
    std::vector<Listener> listeners;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        listeners = listeners_;
    }
    for (const Listener& listener : listeners) listener(file);
}

std::vector<Diagnostic> DiagnosticBus::deduplicate(const std::vector<Diagnostic>& input) {
    std::vector<Diagnostic> result;
    result.reserve(input.size());
    for (const Diagnostic& diagnostic : input) {
        bool duplicate = false;
        for (const Diagnostic& existing : result) {
            if (sameDiagnostic(existing, diagnostic)) {
                duplicate = true;
                break;
            }
        }
        if (!duplicate) result.push_back(diagnostic);
    }
    std::sort(result.begin(), result.end(), lessDiagnostic);
    return result;
}

}  // namespace npide
