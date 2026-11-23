// SPDX-License-Identifier: MIT
// Two-state Workspace Trust state machine (SB-I01 / UI-08 / FR-16).
//
// Persistence lives in <baseDir>/trusted_workspaces.json:
//   { "version": 1, "trustedRoots": ["c:\\work\\proj"] }
// Roots are stored in canonical lower-case form (junctions resolved) so that a
// directory reached through a different spelling or a junction is still
// recognised, while a junction that escapes the trusted tree is not.

#include "security/WorkspaceTrust.hpp"

#include <windows.h>

#include <algorithm>
#include <fstream>
#include <sstream>

#include <nlohmann/json.hpp>

#include "core/ConfigStore.hpp"
#include "core/Encoding.hpp"
#include "core/PathUtil.hpp"
#include "core/StringUtil.hpp"
#include "security/PathSanitizer.hpp"

namespace npide {
namespace {

constexpr int kTrustFileVersion = 1;
constexpr std::size_t kMaxTrustedRoots = 4096;

nlohmann::json LoadJsonDocument(const std::filesystem::path& file, bool* exists,
                                bool* corrupt) {
    if (exists != nullptr) *exists = false;
    if (corrupt != nullptr) *corrupt = false;
    std::error_code ec;
    if (!std::filesystem::exists(file, ec) || ec) return nlohmann::json::object();
    if (exists != nullptr) *exists = true;

    std::ifstream in(file, std::ios::in | std::ios::binary);
    if (!in.is_open()) {
        if (corrupt != nullptr) *corrupt = true;
        return nlohmann::json::object();
    }
    std::ostringstream buffer;
    buffer << in.rdbuf();
    nlohmann::json document = nlohmann::json::parse(buffer.str(), nullptr, false);
    if (document.is_discarded()) {
        if (corrupt != nullptr) *corrupt = true;
        return nlohmann::json::object();
    }
    return document;
}

// Atomic replacement of the trust file: temp file in the same directory then
// MoveFileExW(REPLACE_EXISTING) (SB-D02 semantics, kept local because the
// security layer must not depend on the platform layer).
bool WriteFileAtomic(const std::filesystem::path& target, std::string_view bytes,
                     std::string* error) {
    std::error_code ec;
    if (target.has_parent_path()) {
        std::filesystem::create_directories(target.parent_path(), ec);
    }
    const std::filesystem::path temp =
        path::PathToUtf8(target) + ".tmp-" + std::to_string(::GetCurrentProcessId());
    {
        std::ofstream out(temp, std::ios::out | std::ios::trunc | std::ios::binary);
        if (!out.is_open()) {
            if (error != nullptr) *error = "cannot open temporary trust file: " + path::PathToUtf8(temp);
            return false;
        }
        out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        out.flush();
        if (!out.good()) {
            out.close();
            std::filesystem::remove(temp, ec);
            if (error != nullptr) *error = "failed to write temporary trust file";
            return false;
        }
    }
    if (!::MoveFileExW(temp.c_str(), target.c_str(),
                       MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        const DWORD code = ::GetLastError();
        std::filesystem::remove(temp, ec);
        if (error != nullptr) {
            *error = "cannot replace trust file (win32 error " + std::to_string(code) + ")";
        }
        return false;
    }
    return true;
}

}  // namespace

// ===========================================================================
// WorkspaceTrust
// ===========================================================================

WorkspaceTrust::WorkspaceTrust(AppPaths paths) : paths_(std::move(paths)) {}

std::string WorkspaceTrust::normalizeRoot(const std::filesystem::path& root) {
    return PathSanitizer::normalizeForTrust(root);
}

bool WorkspaceTrust::load(std::string* error) {
    if (error != nullptr) error->clear();
    if (paths_.trustFile.empty()) {
        if (error != nullptr) *error = "trust file path is not configured";
        return false;
    }

    bool exists = false;
    bool corrupt = false;
    const nlohmann::json document = LoadJsonDocument(paths_.trustFile, &exists, &corrupt);
    if (!exists) {
        // First run: an empty trust list is a valid state, not an error.
        std::lock_guard<std::mutex> lock(mutex_);
        roots_.clear();
        return true;
    }
    if (corrupt || !document.is_object()) {
        if (error != nullptr) {
            *error = "trust file is corrupt: " + path::PathToUtf8(paths_.trustFile);
        }
        return false;
    }

    std::vector<std::string> loaded;
    const auto it = document.find("trustedRoots");
    if (it != document.end() && it->is_array()) {
        for (const nlohmann::json& entry : *it) {
            if (!entry.is_string()) continue;
            const std::string normalized =
                normalizeRoot(npide::path::PathFromUtf8(entry.get<std::string>()));
            if (normalized.empty()) continue;
            if (loaded.size() >= kMaxTrustedRoots) break;
            if (std::find(loaded.begin(), loaded.end(), normalized) == loaded.end()) {
                loaded.push_back(normalized);
            }
        }
    }

    std::lock_guard<std::mutex> lock(mutex_);
    roots_ = std::move(loaded);
    return true;
}

bool WorkspaceTrust::save(std::string* error) const {
    if (error != nullptr) error->clear();
    if (paths_.trustFile.empty()) {
        if (error != nullptr) *error = "trust file path is not configured";
        return false;
    }

    nlohmann::json document = nlohmann::json::object();
    {
        std::lock_guard<std::mutex> lock(mutex_);
        document["version"] = kTrustFileVersion;
        document["trustedRoots"] = nlohmann::json::array();
        for (const std::string& root : roots_) {
            document["trustedRoots"].push_back(root);
        }
    }
    const std::string text = document.dump(2) + "\n";
    return WriteFileAtomic(paths_.trustFile, text, error);
}

bool WorkspaceTrust::isTrusted(const std::filesystem::path& path) const {
    const std::string normalized = normalizeRoot(path);
    if (normalized.empty()) return false;

    std::lock_guard<std::mutex> lock(mutex_);
    for (const std::string& root : roots_) {
        if (path::EqualI(normalized, root) || path::IsUnder(normalized, root)) {
            return true;
        }
    }
    return false;
}

TrustCapabilities WorkspaceTrust::capabilities(
    const std::filesystem::path& workspaceRoot) const {
    TrustCapabilities caps;
    if (isTrusted(workspaceRoot)) {
        caps.trusted = true;
        caps.allowBuild = true;
        caps.allowWorkspaceConfig = true;
        caps.allowExternalLsp = true;
        caps.allowAutoRun = true;
        caps.reason = "workspace is trusted: workspace configuration, builds and LSP may run";
        return caps;
    }
    // Restricted mode (SB-I01): editing only. Every automatic execution path
    // stays disabled until the user explicitly trusts the directory.
    caps.trusted = false;
    caps.allowBuild = false;
    caps.allowWorkspaceConfig = false;
    caps.allowExternalLsp = false;
    caps.allowAutoRun = false;
    caps.reason =
        "restricted mode: workspace is not trusted, no build/config/LSP/execution is started";
    return caps;
}

void WorkspaceTrust::trust(const std::filesystem::path& root) {
    const std::string normalized = normalizeRoot(root);
    if (normalized.empty()) return;
    std::lock_guard<std::mutex> lock(mutex_);
    if (std::find(roots_.begin(), roots_.end(), normalized) == roots_.end() &&
        roots_.size() < kMaxTrustedRoots) {
        roots_.push_back(normalized);
    }
}

void WorkspaceTrust::untrust(const std::filesystem::path& root) {
    const std::string normalized = normalizeRoot(root);
    if (normalized.empty()) return;
    std::lock_guard<std::mutex> lock(mutex_);
    roots_.erase(std::remove(roots_.begin(), roots_.end(), normalized), roots_.end());
}

void WorkspaceTrust::clear() {
    std::lock_guard<std::mutex> lock(mutex_);
    roots_.clear();
}

std::vector<std::string> WorkspaceTrust::trustedRoots() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return roots_;
}

}  // namespace npide
