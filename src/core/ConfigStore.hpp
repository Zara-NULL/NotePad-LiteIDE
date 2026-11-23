// SPDX-License-Identifier: MIT
// Persistent application configuration (Q-04 / SB-O05).
// %APPDATA%\NotePad-LiteIDE\config.json by default; ./userdata/ when a
// portable.flag sits next to the executable.
#pragma once

#include <filesystem>
#include <mutex>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace npide {

struct AppPaths {
    std::filesystem::path exeDir;
    std::filesystem::path baseDir;      // config + trust list
    std::filesystem::path localDir;     // drafts, caches, build temp
    std::filesystem::path configFile;
    std::filesystem::path trustFile;
    std::filesystem::path sessionDir;
    std::filesystem::path draftDir;
    std::filesystem::path cacheDir;
    std::filesystem::path buildCacheDir;
    std::filesystem::path emptySandboxDir;  // SB-C04 probe CWD
    std::filesystem::path toolchainCacheFile;
    std::filesystem::path themesDir;
    bool portable = false;

    static AppPaths resolve(const std::filesystem::path& exeDir);
    // Like resolve(), but degrades gracefully when the standard locations are
    // not writable (e.g. the process was started inside a restricted sandbox):
    //   1) exe-dir portable directory, 2) %TEMP%\NotePad-LiteIDE-<pid>.
    // `usedFallbackReason` receives a short machine readable reason when a
    // fallback was used (empty when the primary layout works).
    // With `forcePortable` (CLI --portable) the exe-dir ./userdata layout is
    // tried first, regardless of portable.flag (BR-19); on failure the normal
    // %TEMP% degradation applies and the reason is prefixed
    // "cli-forced-portable".
    static AppPaths resolveWithFallback(const std::filesystem::path& exeDir,
                                        std::string* usedFallbackReason,
                                        bool forcePortable = false);
    bool ensureDirectories(std::string* error) const;
};

class ConfigStore {
public:
    explicit ConfigStore(AppPaths paths);

    const AppPaths& paths() const;

    bool load(std::string* error);
    bool save(std::string* error);
    bool saveIfDirty(std::string* error);

    // True when the config file currently exists on disk.
    bool configFileExists() const;
    // Atomically writes the current in-memory document only when the config
    // file is missing; an existing file is never overwritten. Returns true when
    // the file exists afterwards (errors only for failed writes).
    bool saveIfMissing(std::string* error);
    // Recently opened files from root_["recentFiles"]: only non-empty JSON
    // strings are accepted (numbers/null/objects are skipped), duplicates are
    // removed keeping the first occurrence and the result is bounded by
    // "app.recentFilesMax" (default 15). Order is preserved.
    std::vector<std::string> recentFiles() const;

    nlohmann::json& root() noexcept;
    const nlohmann::json& root() const noexcept;

    // Typed accessors with defaults; they mark the document dirty when changed.
    int getInt(std::string_view key, int fallback) const;
    bool getBool(std::string_view key, bool fallback) const;
    double getDouble(std::string_view key, double fallback) const;
    std::string getString(std::string_view key, std::string_view fallback) const;
    void setInt(std::string_view key, int value);
    void setBool(std::string_view key, bool value);
    void setDouble(std::string_view key, double value);
    void setString(std::string_view key, std::string_view value);

    bool dirty() const noexcept;
    void markDirty();

    // Corrupt config recovery (NFR-08): backs up to *.corrupt.bak.
    bool hadCorruption() const noexcept;
    std::filesystem::path corruptBackupPath() const;

private:
    AppPaths paths_;
    nlohmann::json root_ = nlohmann::json::object();
    mutable std::mutex mutex_;
    bool dirty_ = false;
    bool hadCorruption_ = false;
    std::filesystem::path corruptBackupPath_;
};

}  // namespace npide
