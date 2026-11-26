// SPDX-License-Identifier: MIT
// v1.4.2 (ACP-R11-01 / SR-27 / BR-94): controlled per-profile ACP environment.
//
// The profile `env` list is the only way to support Electron-as-Node agents
// (ELECTRON_RUN_AS_NODE=1) without a native launcher shim. It is deliberately
// allow-list shaped: security-critical variables (PATH / SystemRoot / COMSPEC /
// PATHEXT / OS / USERPROFILE ...) must never be persisted or forwarded, the list
// is bounded and a hand-edited config.json is sanitized on load as well.
#include <string>
#include <vector>

#include "catch_amalgamated.hpp"
#include "core/ConfigStore.hpp"
#include "core/Settings.hpp"

namespace {

bool Contains(const std::vector<std::string>& entries, std::string_view needle) {
    for (const std::string& entry : entries) {
        if (entry == needle) return true;
    }
    return false;
}

bool ContainsKey(const std::vector<std::string>& entries, std::string_view key) {
    for (const std::string& entry : entries) {
        const std::size_t equals = entry.find('=');
        if (equals != std::string::npos && entry.substr(0, equals) == key) return true;
    }
    return false;
}

}  // namespace

TEST_CASE("ACP profile env refuses security-critical variable names",
          "[core][settings][acp][env][v142]") {
    const std::vector<std::string> requested = {
        "PATH=C:\\evil",              "Path=C:\\evil",        "PATHEXT=.EVIL",
        "SystemRoot=C:\\evil",        "SYSTEMDRIVE=C:",       "windir=C:\\evil",
        "COMSPEC=C:\\evil\\cmd.exe",  "OS=evil",              "USERPROFILE=C:\\evil",
        "HOMEDRIVE=C:",               "HOMEPATH=\\evil",      "APPDATA=C:\\evil",
        "LOCALAPPDATA=C:\\evil",      "TEMP=C:\\evil",        "TMP=C:\\evil",
        "PROGRAMFILES=C:\\evil",      "PROGRAMFILES(X86)=C:", "NODE_OPTIONS=--evil",
        "NODE_PATH=C:\\evil",         "ELECTRON_RUN_AS_NODE=1",
        "MY_FEATURE_FLAG=on",
    };
    const std::vector<std::string> sanitized =
        npide::AcpProfileSettings::SanitizeEnv(requested);
    CHECK_FALSE(ContainsKey(sanitized, "PATH"));
    CHECK_FALSE(ContainsKey(sanitized, "Path"));
    CHECK_FALSE(ContainsKey(sanitized, "PATHEXT"));
    CHECK_FALSE(ContainsKey(sanitized, "SystemRoot"));
    CHECK_FALSE(ContainsKey(sanitized, "COMSPEC"));
    CHECK_FALSE(ContainsKey(sanitized, "OS"));
    CHECK_FALSE(ContainsKey(sanitized, "USERPROFILE"));
    CHECK_FALSE(ContainsKey(sanitized, "NODE_OPTIONS"));
    CHECK_FALSE(ContainsKey(sanitized, "TEMP"));
    // The functional Electron-as-Node switch and safe custom flags survive.
    CHECK(ContainsKey(sanitized, "ELECTRON_RUN_AS_NODE"));
    CHECK(Contains(sanitized, "ELECTRON_RUN_AS_NODE=1"));
    CHECK(Contains(sanitized, "MY_FEATURE_FLAG=on"));

    CHECK(npide::AcpProfileSettings::IsForbiddenEnvKey("PATH"));
    CHECK(npide::AcpProfileSettings::IsForbiddenEnvKey("systemroot"));
    CHECK_FALSE(npide::AcpProfileSettings::IsForbiddenEnvKey("ELECTRON_RUN_AS_NODE"));
    CHECK_FALSE(npide::AcpProfileSettings::IsForbiddenEnvKey("NPIDE_TRACE"));
}

TEST_CASE("ACP profile env rejects malformed, oversized and duplicate entries",
          "[core][settings][acp][env][v142]") {
    std::vector<std::string> requested = {
        "NO_EQUALS_SIGN",                    // malformed
        "=missing-key",                      // malformed
        "1BAD_START=x",                      // must start with letter/_ 
        "SPACE KEY=x",                       // invalid character
        std::string("NUL_VALUE=bad\0tail", 18),  // embedded NUL rejected
        "NEWLINE_VALUE=line1\nline2",        // newline rejected
        std::string("LONG_VALUE=") + std::string(2000, 'x'),  // > 1024 bytes
        std::string(80, 'K') + "=x",         // key > 64 bytes
        "DUP=first",
        "DUP=second",                        // last definition wins
        "OK_ONE=1",
    };
    const std::vector<std::string> sanitized =
        npide::AcpProfileSettings::SanitizeEnv(requested);
    CHECK_FALSE(ContainsKey(sanitized, "NO_EQUALS_SIGN"));
    CHECK_FALSE(ContainsKey(sanitized, "1BAD_START"));
    CHECK_FALSE(ContainsKey(sanitized, "SPACE KEY"));
    CHECK_FALSE(ContainsKey(sanitized, "NUL_VALUE"));
    CHECK_FALSE(ContainsKey(sanitized, "NEWLINE_VALUE"));
    CHECK_FALSE(ContainsKey(sanitized, "LONG_VALUE"));
    CHECK(Contains(sanitized, "DUP=second"));
    CHECK(Contains(sanitized, "OK_ONE=1"));
    // Bounded list: never more than kMaxAcpEnvEntries pairs.
    std::vector<std::string> many;
    for (int index = 0; index < 64; ++index) {
        many.push_back("FLAG_" + std::to_string(index) + "=1");
    }
    CHECK(npide::AcpProfileSettings::SanitizeEnv(many).size() ==
          npide::AcpProfileSettings::kMaxAcpEnvEntries);
}

TEST_CASE("ACP profile env round-trips through config.json without unsafe keys",
          "[core][settings][acp][env][v142]") {
    npide::AppPaths paths{};
    npide::ConfigStore store(paths);
    npide::AppSettings settings = npide::AppSettings::FromConfig(store);
    npide::AcpProfileSettings profile;
    profile.id = "saved-1";
    profile.name = "Electron agent";
    profile.program = "C:/agents/agent.exe";
    profile.env = {"ELECTRON_RUN_AS_NODE=1", "PATH=C:\\evil", "SYSTEMROOT=C:\\evil",
                   "NPIDE_TRACE=1"};
    settings.acp.savedProfiles.push_back(profile);
    settings.acp.maxSessionUpdates = 250;
    settings.SaveTo(store);

    npide::ConfigStore reloaded(paths);
    reloaded.root() = store.root();
    const npide::AppSettings loaded = npide::AppSettings::FromConfig(reloaded);
    REQUIRE(loaded.acp.savedProfiles.size() == 1);
    const npide::AcpProfileSettings& saved = loaded.acp.savedProfiles.front();
    CHECK(saved.program == profile.program);
    CHECK(Contains(saved.env, "ELECTRON_RUN_AS_NODE=1"));
    CHECK(Contains(saved.env, "NPIDE_TRACE=1"));
    CHECK_FALSE(ContainsKey(saved.env, "PATH"));
    CHECK_FALSE(ContainsKey(saved.env, "SYSTEMROOT"));
    CHECK(loaded.acp.maxSessionUpdates == 250);
}
