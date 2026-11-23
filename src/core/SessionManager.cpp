// SPDX-License-Identifier: MIT
// NotePad-LiteIDE - session snapshot and unsaved draft (WAL) persistence
// (FR-02 / NP-02 / NFR-08).
#include "core/SessionManager.hpp"

#include <algorithm>
#include <cstddef>
#include <filesystem>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "core/AtomicWriteInternal.hpp"
#include "core/MappedFileLoader.hpp"
#include "core/PathUtil.hpp"
#include "core/StringUtil.hpp"

namespace npide {

namespace {

constexpr std::size_t kMaxDraftIdLength = 64;

bool IsValidDraftId(std::string_view draftId) {
    if (draftId.empty() || draftId.size() > kMaxDraftIdLength) {
        return false;
    }
    for (const char value : draftId) {
        const bool allowed = (value >= 'a' && value <= 'z') || (value >= 'A' && value <= 'Z') ||
                             (value >= '0' && value <= '9') || value == '_' || value == '-';
        if (!allowed) {
            return false;
        }
    }
    return true;
}

std::string DraftFileName(const std::string& draftId) {
    return draftId + ".draft";
}

const nlohmann::json* Member(const nlohmann::json& object, const char* name) {
    if (!object.is_object()) {
        return nullptr;
    }
    const auto iterator = object.find(name);
    if (iterator == object.end()) {
        return nullptr;
    }
    return &(*iterator);
}

std::string JsonString(const nlohmann::json& object, const char* name, std::string fallback = {}) {
    const nlohmann::json* member = Member(object, name);
    if (member == nullptr || !member->is_string()) {
        return fallback;
    }
    return member->get<std::string>();
}

std::uint64_t JsonUint64(const nlohmann::json& object, const char* name, std::uint64_t fallback) {
    const nlohmann::json* member = Member(object, name);
    if (member == nullptr) {
        return fallback;
    }
    if (member->is_number_unsigned()) {
        return member->get<std::uint64_t>();
    }
    if (member->is_number_integer()) {
        const long long value = member->get<long long>();
        return value < 0 ? fallback : static_cast<std::uint64_t>(value);
    }
    return fallback;
}

bool JsonBool(const nlohmann::json& object, const char* name, bool fallback) {
    const nlohmann::json* member = Member(object, name);
    if (member == nullptr || !member->is_boolean()) {
        return fallback;
    }
    return member->get<bool>();
}

Position JsonPosition(const nlohmann::json& object, const char* name) {
    Position position;
    const nlohmann::json* member = Member(object, name);
    if (member == nullptr || !member->is_object()) {
        return position;
    }
    position.line = static_cast<Size>(JsonUint64(*member, "line", 0));
    position.column = static_cast<Size>(JsonUint64(*member, "column", 0));
    return position;
}

nlohmann::json PositionToJson(const Position& position) {
    nlohmann::json json = nlohmann::json::object();
    json["line"] = position.line;
    json["column"] = position.column;
    return json;
}

nlohmann::json SerializeSession(const SessionState& state) {
    nlohmann::json root = nlohmann::json::object();
    root["version"] = 1;
    root["workspaceRoot"] = state.workspaceRoot;
    root["activeTab"] = state.activeTab;
    root["lastOpenedFile"] = state.lastOpenedFile;
    nlohmann::json tabs = nlohmann::json::array();
    for (const SessionTabState& tab : state.tabs) {
        nlohmann::json entry = nlohmann::json::object();
        entry["filePath"] = tab.filePath;
        entry["draftId"] = tab.draftId;
        entry["displayName"] = tab.displayName;
        entry["caret"] = PositionToJson(tab.caret);
        entry["anchor"] = PositionToJson(tab.anchor);
        entry["scrollLine"] = tab.scrollLine;
        entry["modified"] = tab.modified;
        entry["encoding"] = tab.encoding;
        entry["lineEnding"] = tab.lineEnding;
        tabs.push_back(std::move(entry));
    }
    root["tabs"] = std::move(tabs);
    return root;
}

bool DeserializeSession(const nlohmann::json& root, SessionState* state) {
    if (!root.is_object() || state == nullptr) {
        return false;
    }
    state->workspaceRoot = JsonString(root, "workspaceRoot");
    const std::uint64_t active = JsonUint64(root, "activeTab", 0);
    state->activeTab = static_cast<int>(std::min<std::uint64_t>(active, 1000000));
    state->lastOpenedFile = JsonString(root, "lastOpenedFile");
    state->tabs.clear();
    const nlohmann::json* tabs = Member(root, "tabs");
    if (tabs != nullptr && tabs->is_array()) {
        for (const nlohmann::json& entry : *tabs) {
            if (!entry.is_object()) {
                continue;
            }
            SessionTabState tab;
            tab.filePath = JsonString(entry, "filePath");
            tab.draftId = JsonString(entry, "draftId");
            tab.displayName = JsonString(entry, "displayName");
            tab.caret = JsonPosition(entry, "caret");
            tab.anchor = JsonPosition(entry, "anchor");
            tab.scrollLine = JsonUint64(entry, "scrollLine", 0);
            tab.modified = JsonBool(entry, "modified", false);
            tab.encoding = JsonString(entry, "encoding");
            tab.lineEnding = JsonString(entry, "lineEnding");
            state->tabs.push_back(std::move(tab));
        }
    }
    if (state->activeTab < 0 ||
        (state->activeTab >= static_cast<int>(state->tabs.size()) && !state->tabs.empty())) {
        state->activeTab = 0;
    }
    state->valid = true;
    return true;
}

std::filesystem::path SessionFilePath(const AppPaths& paths) {
    return paths.sessionDir / L"session.json";
}

}  // namespace

SessionManager::SessionManager(AppPaths paths) : paths_(std::move(paths)) {}

const AppPaths& SessionManager::paths() const {
    return paths_;
}

void SessionManager::setState(SessionState state) {
    std::lock_guard<std::mutex> lock(mutex_);
    state_ = std::move(state);
}

SessionState SessionManager::state() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return state_;
}

bool SessionManager::saveSession(std::string* error) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!paths_.ensureDirectories(error)) {
        return false;
    }
    std::string text;
    try {
        text = SerializeSession(state_).dump(2);
    } catch (const std::exception& exception) {
        if (error != nullptr) {
            *error = std::string("cannot serialise session: ") + exception.what();
        }
        return false;
    }
    text.push_back('\n');
    return detail::AtomicWriteFileLocal(SessionFilePath(paths_), text, error);
}

std::optional<SessionState> SessionManager::loadSession(const AppPaths& paths,
                                                        std::string* error) {
    const std::filesystem::path filePath = SessionFilePath(paths);
    std::error_code existsError;
    if (!std::filesystem::exists(filePath, existsError) || existsError) {
        return std::nullopt;
    }
    std::string bytes;
    std::string readError;
    if (!ReadAllBytes(filePath, 64u * 1024u * 1024u, &bytes, &readError)) {
        if (error != nullptr) {
            *error = readError;
        }
        return std::nullopt;
    }
    const nlohmann::json parsed = nlohmann::json::parse(bytes, nullptr, /*allow_exceptions=*/false);
    SessionState state;
    if (parsed.is_discarded() || !DeserializeSession(parsed, &state)) {
        if (error != nullptr) {
            *error = "session.json is corrupt";
        }
        return std::nullopt;
    }
    return state;
}

void SessionManager::clearSession() {
    std::lock_guard<std::mutex> lock(mutex_);
    std::error_code removeError;
    std::filesystem::remove(SessionFilePath(paths_), removeError);
    state_ = SessionState{};
}

bool SessionManager::writeDraft(const std::string& draftId, std::string_view utf8,
                                std::string* error) {
    if (!IsValidDraftId(draftId)) {
        if (error != nullptr) {
            *error = "invalid draft id";
        }
        return false;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    std::error_code createError;
    std::filesystem::create_directories(paths_.draftDir, createError);
    if (createError) {
        if (error != nullptr) {
            *error = "cannot create draft directory: " + createError.message();
        }
        return false;
    }
    const std::filesystem::path filePath = paths_.draftDir / DraftFileName(draftId);
    return detail::AtomicWriteFileLocal(filePath, utf8, error);
}

std::optional<std::string> SessionManager::readDraft(const std::string& draftId) const {
    if (!IsValidDraftId(draftId)) {
        return std::nullopt;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    const std::filesystem::path filePath = paths_.draftDir / DraftFileName(draftId);
    std::error_code existsError;
    if (!std::filesystem::exists(filePath, existsError) || existsError) {
        return std::nullopt;
    }
    std::string bytes;
    std::string readError;
    if (!ReadAllBytes(filePath, 2ull * 1024u * 1024u * 1024u, &bytes, &readError)) {
        return std::nullopt;
    }
    return bytes;
}

void SessionManager::removeDraft(const std::string& draftId) {
    if (!IsValidDraftId(draftId)) {
        return;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    std::error_code removeError;
    std::filesystem::remove(paths_.draftDir / DraftFileName(draftId), removeError);
}

void SessionManager::cleanOrphanDrafts(const std::vector<std::string>& keepIds) {
    std::lock_guard<std::mutex> lock(mutex_);
    std::error_code iteratorError;
    std::filesystem::directory_iterator iterator(paths_.draftDir, iteratorError);
    if (iteratorError) {
        return;
    }
    std::vector<std::string> keep;
    keep.reserve(keepIds.size());
    for (const std::string& id : keepIds) {
        if (IsValidDraftId(id)) {
            keep.push_back(id + ".draft");
        }
    }
    const std::filesystem::directory_iterator end;
    for (; iterator != end; iterator.increment(iteratorError)) {
        if (iteratorError) {
            break;
        }
        std::error_code entryError;
        if (!iterator->is_regular_file(entryError) || entryError) {
            continue;
        }
        const std::string name = path::PathToUtf8(iterator->path().filename());
        if (str::EndsWith(name, ".draft")) {
            const bool referenced = std::find(keep.begin(), keep.end(), name) != keep.end();
            if (!referenced) {
                std::filesystem::remove(iterator->path(), entryError);
            }
        } else if (name.find(".npide-") != std::string::npos && str::EndsWith(name, ".tmp")) {
            // Stale atomic-write temp file left by an interrupted save.
            std::filesystem::remove(iterator->path(), entryError);
        }
    }
}

}  // namespace npide
