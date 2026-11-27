// SPDX-License-Identifier: MIT
// v1.4.0 (SR-22 / ACP-R9-01): workspace path isolation shared by the ACP
// client (reverse fs/terminal callbacks) and the ACP server (`--acp-server`).
//
// Every path an agent sends over the wire is untrusted: it may be absolute,
// relative, contain "..", point at a junction that escapes the workspace or at
// a sensitive user directory (.ssh / .gnupg). ResolveWorkspacePath() is the one
// chokepoint that turns it into a safe absolute path below the trusted root.
// No UI dependency (NFR-09); no network (RED-11).
#pragma once

#include <filesystem>
#include <string>
#include <string_view>

namespace npide::acp {

// Resolves an agent-supplied workspace path against `workspaceRoot`.
//
// Acceptance rules:
//   * `requested` is non-empty, passes PathSanitizer::validateOpenPath()
//     (no control characters, no reserved device names, no NUL truncation);
//   * relative paths resolve below the root, absolute paths must already be
//     below it (lexically, case-insensitive);
//   * no component is a blacklisted/sensitive directory (`.ssh`, `.gnupg`,
//     `node_modules`, ...) or a Win32 reserved device name;
//   * the canonical (junction-resolved) target never escapes the canonical
//     root, so a symlink planted inside the workspace cannot reach outside it.
//     v1.4.5 (T1.1 / SR-36 / RAC-108) is FAIL-CLOSED: when the canonical form
//     cannot be resolved the request is rejected (never the lexical fallback).
//
// `resolved` receives the canonical absolute UTF-8 path (the real physical path
// that must be used for the actual read/write). On rejection `error` receives a
// short reason that is safe to send back to the agent (it never echoes secrets).
bool ResolveWorkspacePath(const std::filesystem::path& workspaceRoot,
                          std::string_view requested, std::filesystem::path* resolved,
                          std::string* error);

// True when `path` is inside the workspace root (lexical + canonical check, no
// component blacklist). v1.4.5: an unresolvable path is never inside.
bool IsInsideWorkspace(const std::filesystem::path& workspaceRoot,
                       const std::filesystem::path& path);

// v1.4.5 (T1.1 / SR-36 / RAC-108): TOCTOU-safe parent-directory creation for the
// save/whole-document write path. `targetPath` must resolve below the trusted
// workspace root; every missing directory is created ONE level at a time and the
// canonical form of each level is re-resolved and re-checked right after it
// exists, so a junction planted between the earlier ResolveWorkspacePath() and
// the actual write is detected before a byte is written. Only the directories
// created by this call are removed when a level is rejected. On success
// `resolvedTarget` receives the canonical target path to write to. Boundary
// failures start with "path escapes the workspace root" or "path resolves
// outside the workspace root".
bool CreateWorkspaceParentDirectories(const std::filesystem::path& workspaceRoot,
                                      const std::filesystem::path& targetPath,
                                      std::filesystem::path* resolvedTarget,
                                      std::string* error);

// Workspace-relative display form ("src/main.cpp"); falls back to the absolute
// UTF-8 path when the file is outside the root.
std::string WorkspaceRelativePath(const std::filesystem::path& workspaceRoot,
                                  const std::filesystem::path& path);

}  // namespace npide::acp
