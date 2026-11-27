// SPDX-License-Identifier: MIT
// v1.4.0 (SR-22 / ACP-R9-01): workspace path isolation (shared chokepoint).
#include "acp/AcpWorkspace.hpp"

#include <algorithm>
#include <cctype>
#include <string>
#include <vector>

#include "core/PathUtil.hpp"
#include "core/StringUtil.hpp"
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
    // v1.4.5 (T1.1 / SR-36): FAIL-CLOSED. A root that cannot be canonicalised is
    // unavailable - the old lexical Absolute() fallback let a broken/junction
    // root silently define a different sandbox boundary than the one that was
    // trusted. An empty result rejects every ResolveWorkspacePath() request.
    return path::CanonicalExisting(absolute);
}

// v1.4.1 (ACP-R10-03 / T2.4 / RAC-76): a build output directory *inside* the
// trusted workspace is legitimate for an agent (read artifacts, clean dist/) and
// must not be blocked like a sensitive store. The sensitive blacklist below is
// intersected with the editor-wide one, minus these four names.
bool IsBuildOutputComponent(std::string_view name) {
    const std::string lowered = str::ToLowerAscii(name);
    return lowered == "build" || lowered == "dist" || lowered == "out" ||
           lowered == "target";
}

bool ContainsBlacklistedComponent(std::string_view absolutePath,
                                  const std::string& rootUtf8) {
    std::string_view suffix = absolutePath;
    if (path::IsUnder(absolutePath, rootUtf8)) {
        const std::size_t rootSize = std::min(rootUtf8.size(), absolutePath.size());
        suffix = absolutePath.substr(rootSize);
    }
    for (const std::string& component : SplitComponents(suffix)) {
        if (IsBuildOutputComponent(component)) continue;
        const std::string lowered = str::ToLowerAscii(component);
        // v1.4.1: .aws credential directories and plain .env files are secrets
        // even though the general editor blacklist does not name them.
        if (lowered == ".aws" || lowered == ".env") return true;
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
    // v1.4.5 (LIVE-R14-01 / SR-36 / RAC-108): FAIL-CLOSED. The old code silently
    // accepted an empty canonical result and returned the *lexical* path, so a
    // junction inside the workspace (workspace\link_out\new\evil.txt) passed both
    // IsUnder() checks and the later create_directories()/atomic write escaped
    // the sandbox. An unresolvable target is now a rejection, and `resolved`
    // carries the real physical (canonical) path that callers must write to.
    const std::string canonical = path::CanonicalExisting(lexical);
    if (canonical.empty()) {
        if (error != nullptr) *error = "path cannot be resolved inside the workspace root";
        return false;
    }
    if (!path::IsUnder(canonical, rootCanonical)) {
        if (error != nullptr) *error = "path resolves outside the workspace root";
        return false;
    }
    if (ContainsBlacklistedComponent(canonical, rootCanonical)) {
        if (error != nullptr) *error = "path resolves into a sensitive directory";
        return false;
    }
    if (resolved != nullptr) {
        *resolved = std::filesystem::path(npide::path::PathFromUtf8(canonical));
    }
    return true;
}

bool IsInsideWorkspace(const std::filesystem::path& workspaceRoot,
                       const std::filesystem::path& pathValue) {
    const std::string rootCanonical = CanonicalRoot(workspaceRoot);
    if (rootCanonical.empty()) return false;
    const std::string absolute = path::Absolute(path::PathToUtf8(pathValue));
    if (!path::IsUnder(absolute, rootCanonical)) return false;
    // v1.4.5 (T1.1 / SR-36): an unresolvable path is never "inside".
    const std::string canonical = path::CanonicalExisting(absolute);
    if (canonical.empty() || !path::IsUnder(canonical, rootCanonical)) return false;
    return true;
}

bool CreateWorkspaceParentDirectories(const std::filesystem::path& workspaceRoot,
                                      const std::filesystem::path& targetPath,
                                      std::filesystem::path* resolvedTarget,
                                      std::string* error) {
    if (error != nullptr) error->clear();
    if (resolvedTarget != nullptr) *resolvedTarget = std::filesystem::path();
    const std::string rootCanonical = CanonicalRoot(workspaceRoot);
    if (rootCanonical.empty()) {
        if (error != nullptr) *error = "workspace root is not configured";
        return false;
    }
    const std::string targetUtf8 = path::Absolute(path::PathToUtf8(targetPath));
    if (targetUtf8.empty()) {
        if (error != nullptr) *error = "empty path";
        return false;
    }
    if (!path::IsUnder(targetUtf8, rootCanonical)) {
        if (error != nullptr) *error = "path escapes the workspace root";
        return false;
    }
    // Junction-aware resolve (also re-runs the sensitive-directory / device-name
    // rules) before anything is created on disk.
    std::filesystem::path resolved;
    std::string resolveError;
    if (!ResolveWorkspacePath(workspaceRoot, targetUtf8, &resolved, &resolveError)) {
        if (error != nullptr) {
            *error = resolveError.empty() ? "path escapes the workspace root"
                                          : std::move(resolveError);
        }
        return false;
    }
    const std::string resolvedUtf8 = path::PathToUtf8(resolved);
    if (!path::IsUnder(resolvedUtf8, rootCanonical)) {
        if (error != nullptr) *error = "path resolves outside the workspace root";
        return false;
    }
    const std::filesystem::path parent = resolved.parent_path();
    const std::string parentUtf8 = path::PathToUtf8(parent);
    if (parent.empty() || !path::IsUnder(parentUtf8, rootCanonical)) {
        if (error != nullptr) *error = "path escapes the workspace root";
        return false;
    }
    // Only the directories created by THIS call are rolled back on a rejection:
    // nothing outside the trusted root is ever created, and a failed attempt
    // leaves no stray empty tree behind.
    std::vector<std::string> created;
    const auto rollback = [&created]() {
        for (auto it = created.rbegin(); it != created.rend(); ++it) {
            std::error_code removeError;
            std::filesystem::remove(path::PathFromUtf8(*it), removeError);
        }
    };
    std::string_view relative = std::string_view(parentUtf8).substr(rootCanonical.size());
    std::string current = rootCanonical;
    for (const std::string& component : SplitComponents(relative)) {
        std::string next = current;
        if (!next.empty() && next.back() != '\\') next.push_back('\\');
        next.append(component);
        const std::filesystem::path nextPath = path::PathFromUtf8(next);
        std::error_code existsError;
        const bool isDirectory = std::filesystem::is_directory(nextPath, existsError) &&
                                 !existsError;
        if (!isDirectory) {
            std::error_code createError;
            std::filesystem::create_directory(nextPath, createError);
            if (createError) {
                // A concurrent creator is fine as long as the result is a
                // directory; anything else is a hard failure.
                std::error_code recheckError;
                if (!std::filesystem::is_directory(nextPath, recheckError) || recheckError) {
                    rollback();
                    if (error != nullptr) {
                        *error = "cannot create parent directory: " + createError.message();
                    }
                    return false;
                }
            } else {
                created.push_back(next);
            }
        }
        // Anti-TOCTOU: re-resolve EVERY level once it exists. A junction planted
        // between the initial ResolveWorkspacePath() and this write now resolves
        // to its real physical location and fails the boundary check.
        const std::string levelCanonical = path::CanonicalExisting(next);
        if (levelCanonical.empty()) {
            rollback();
            if (error != nullptr) *error = "path cannot be resolved inside the workspace root";
            return false;
        }
        if (!path::IsUnder(levelCanonical, rootCanonical)) {
            rollback();
            if (error != nullptr) *error = "path resolves outside the workspace root";
            return false;
        }
        current = levelCanonical;
    }
    const std::string fileName = path::PathToUtf8(resolved.filename());
    if (fileName.empty()) {
        rollback();
        if (error != nullptr) *error = "path escapes the workspace root";
        return false;
    }
    std::string finalTarget = current;
    if (!finalTarget.empty() && finalTarget.back() != '\\') finalTarget.push_back('\\');
    finalTarget.append(fileName);
    // Final whole-path re-check (the tail may already have been created by a
    // concurrent writer, including as a junction).
    const std::string finalCanonical = path::CanonicalExisting(finalTarget);
    if (finalCanonical.empty()) {
        rollback();
        if (error != nullptr) *error = "path cannot be resolved inside the workspace root";
        return false;
    }
    if (!path::IsUnder(finalCanonical, rootCanonical)) {
        rollback();
        if (error != nullptr) *error = "path resolves outside the workspace root";
        return false;
    }
    if (resolvedTarget != nullptr) {
        *resolvedTarget = std::filesystem::path(npide::path::PathFromUtf8(finalCanonical));
    }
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
