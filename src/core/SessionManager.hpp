// SPDX-License-Identifier: MIT
// Session draft (WAL) persistence and window/tab restoration (FR-02 / NP-02).
#pragma once

#include <cstdint>
#include <filesystem>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "core/ConfigStore.hpp"
#include "core/Types.hpp"

namespace npide {

struct SessionTabState {
    std::string filePath;        // empty for untitled documents
    std::string draftId;         // stable id, also the draft file stem
    std::string displayName;     // "Untitled-1" etc.
    Position caret;
    Position anchor;
    std::uint64_t scrollLine = 0;
    bool modified = false;
    std::string encoding;        // EncodingKind name
    std::string lineEnding;      // LineEnding name
};

struct SessionState {
    std::string workspaceRoot;
    std::vector<SessionTabState> tabs;
    int activeTab = 0;
    std::string lastOpenedFile;
    bool valid = false;
};

class SessionManager {
public:
    explicit SessionManager(AppPaths paths);

    const AppPaths& paths() const;

    // Whole-window session snapshot (written on close and periodically).
    void setState(SessionState state);
    SessionState state() const;
    bool saveSession(std::string* error);
    static std::optional<SessionState> loadSession(const AppPaths& paths, std::string* error);
    void clearSession();

    // Unsaved-draft WAL. Draft ids must match [A-Za-z0-9_-]{1,64}.
    bool writeDraft(const std::string& draftId, std::string_view utf8, std::string* error);
    std::optional<std::string> readDraft(const std::string& draftId) const;
    void removeDraft(const std::string& draftId);
    // Deletes draft files that are not referenced by `keepIds`.
    void cleanOrphanDrafts(const std::vector<std::string>& keepIds);

private:
    AppPaths paths_;
    mutable std::mutex mutex_;
    SessionState state_;
};

}  // namespace npide
