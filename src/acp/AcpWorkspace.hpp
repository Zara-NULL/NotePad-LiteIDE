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
//
// `resolved` receives the absolute UTF-8 path. On rejection `error` receives a
// short reason that is safe to send back to the agent (it never echoes secrets).
bool ResolveWorkspacePath(const std::filesystem::path& workspaceRoot,
                          std::string_view requested, std::filesystem::path* resolved,
                          std::string* error);

// True when `path` is inside the workspace root (lexical + canonical check, no
// component blacklist). Used for cwd validation of terminal/create.
bool IsInsideWorkspace(const std::filesystem::path& workspaceRoot,
                       const std::filesystem::path& path);

// Workspace-relative display form ("src/main.cpp"); falls back to the absolute
// UTF-8 path when the file is outside the root.
std::string WorkspaceRelativePath(const std::filesystem::path& workspaceRoot,
                                  const std::filesystem::path& path);

}  // namespace npide::acp
