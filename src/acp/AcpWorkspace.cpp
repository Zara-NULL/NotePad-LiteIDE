// SPDX-License-Identifier: MIT
// v1.4.0 (SR-22 / ACP-R9-01): workspace path isolation (shared chokepoint).
#include "acp/AcpWorkspace.hpp"

#include <algorithm>
#include <cctype>
#include <string>
#include <vector>

#include "core/PathUtil.hpp"
#include "security/PathSanitizer.hpp"

namespace npide::acp {
namespace {

std::vector<std::string> SplitComponents(std::string_view path) {
    std::vector<std::string> components;
    std::string current;
    for (const char ch : path) {
        if (ch == '\\' || ch == '/') {
            if (!current.empty()) components.push_back(current);
            current.clear();
        } else {
            current.push_back(ch);
        }
    }
    if (!current.empty()) components.push_back(current);
    return components;
}

std::string CanonicalRoot(const std::filesystem::path& workspaceRoot) {
    const std::string rootUtf8 = path::PathToUtf8(workspaceRoot);
    if (rootUtf8.empty()) return {};
    const std::string absolute = path::Absolute(rootUtf8);
    const std::string canonical = path::CanonicalExisting(absolute);
    return canonical.empty() ? absolute : canonical;
}

bool ContainsBlacklistedComponent(std::string_view absolutePath,
                                  const std::string& rootUtf8) {
    std::string_view suffix = absolutePath;
    if (path::IsUnder(absolutePath, rootUtf8)) {
        const std::size_t rootSize = std::min(rootUtf8.size(), absolutePath.size());
        suffix = absolutePath.substr(rootSize);
    }
    for (const std::string& component : SplitComponents(suffix)) {
        if (PathSanitizer::isBlacklistedDirectory(component)) return true;
        if (path::IsReservedDeviceName(component)) return true;
    }
    return false;
}

}  // namespace

bool ResolveWorkspacePath(const std::filesystem::path& workspaceRoot,
                          std::string_view requested, std::filesystem::path* resolved,
                          std::string* error) {
    if (error != nullptr) error->clear();
    if (resolved != nullptr) *resolved = std::filesystem::path();
    if (requested.empty()) {
        if (error != nullptr) *error = "empty path";
        return false;
    }
    if (requested.size() > 32u * 1024u) {
        if (error != nullptr) *error = "path is too long";
        return false;
    }
    // Reject control characters / reserved device names / NUL before touching
    // the filesystem (SB-D04). validateOpenPath() also normalizes the path.
    const PathValidation validation = PathSanitizer::validateOpenPath(requested);
    if (!validation.valid) {
        if (error != nullptr) {
            *error = validation.reason.empty() ? "invalid path" : validation.reason;
        }
        return false;
    }
    const std::string rootCanonical = CanonicalRoot(workspaceRoot);
    if (rootCanonical.empty()) {
        if (error != nullptr) *error = "workspace root is not configured";
        return false;
    }
    // NOTE: validateOpenPath() resolves a relative path against the *process*
    // cwd, but an agent-relative path must resolve against the trusted
    // workspace root instead. For relative requests only the validation verdict
    // is used; the candidate is rebuilt below from the raw wire text so
    // "../secret" can never be silently rebased onto the process cwd.
    const bool requestedAbsolute = path::IsAbsolute(std::string_view(requested));
    std::string candidateUtf8;
    if (requestedAbsolute) {
        candidateUtf8 = validation.normalized;
    } else {
        candidateUtf8 = path::Join(rootCanonical, std::string(requested));
    }
    const std::string lexical = path::Absolute(candidateUtf8);
    if (!path::IsUnder(lexical, rootCanonical)) {
        if (error != nullptr) *error = "path escapes the workspace root";
        return false;
    }
    if (ContainsBlacklistedComponent(lexical, rootCanonical)) {
        if (error != nullptr) *error = "path points into a sensitive directory";
        return false;
    }
    // Junction/symlink escape: canonicalize the longest existing prefix so a
    // link inside the workspace cannot resolve outside of it.
    const std::string canonical = path::CanonicalExisting(lexical);
    if (!canonical.empty()) {
        if (!path::IsUnder(canonical, rootCanonical)) {
            if (error != nullptr) *error = "path resolves outside the workspace root";
            return false;
        }
        if (ContainsBlacklistedComponent(canonical, rootCanonical)) {
            if (error != nullptr) *error = "path resolves into a sensitive directory";
            return false;
        }
    }
    if (resolved != nullptr) {
        *resolved = std::filesystem::path(npide::path::PathFromUtf8(lexical));
    }
    return true;
}

bool IsInsideWorkspace(const std::filesystem::path& workspaceRoot,
                       const std::filesystem::path& pathValue) {
    const std::string rootCanonical = CanonicalRoot(workspaceRoot);
    if (rootCanonical.empty()) return false;
    const std::string absolute = path::Absolute(path::PathToUtf8(pathValue));
    if (!path::IsUnder(absolute, rootCanonical)) return false;
    const std::string canonical = path::CanonicalExisting(absolute);
    if (!canonical.empty() && !path::IsUnder(canonical, rootCanonical)) return false;
    return true;
}

std::string WorkspaceRelativePath(const std::filesystem::path& workspaceRoot,
                                  const std::filesystem::path& pathValue) {
    const std::string rootCanonical = CanonicalRoot(workspaceRoot);
    const std::string absolute = path::Absolute(path::PathToUtf8(pathValue));
    if (rootCanonical.empty() || !path::IsUnder(absolute, rootCanonical)) return absolute;
    std::string relative = absolute.substr(rootCanonical.size());
    while (!relative.empty() && (relative.front() == '\\' || relative.front() == '/')) {
        relative.erase(relative.begin());
    }
    return relative;
}

}  // namespace npide::acp
