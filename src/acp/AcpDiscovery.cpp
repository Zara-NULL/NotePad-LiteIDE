// SPDX-License-Identifier: MIT
// v1.4.1 (ACP-R10-01 / SR-24 / BR-85 / T2.1): local-only ACP agent discovery.
//
// Zero network (RED-11): this file only reads local files / enumerates local
// directories; there is no HTTP client, socket, WinHTTP or online registry
// anywhere. It runs from the UI quick-settings refresh and must never block on
// I/O beyond a handful of small JSON reads + directory probes.
//
// It never executes a discovered program: `.cmd`/`.bat` candidates are only
// resolved statically later by platform::BatchShimResolver (RED-05).
#include "acp/AcpDiscovery.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <fstream>
#include <iterator>
#include <optional>
#include <string>
#include <utility>

#include <nlohmann/json.hpp>

#include "core/Encoding.hpp"
#include "core/Log.hpp"
#include "core/PathUtil.hpp"
#include "npide_generated_acp_manifest.hpp"
#include "platform/BatchShimResolver.hpp"
#include "security/PathSanitizer.hpp"
#include "security/ToolchainTrustPolicy.hpp"

namespace npide::acp {
namespace {

namespace fs = std::filesystem;
using Json = nlohmann::json;

constexpr std::size_t kMaxManifestBytes = 512 * 1024;

std::string LowerAscii(std::string_view value) {
    std::string lowered(value);
    for (char& c : lowered) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return lowered;
}

std::string Env(const char* name) {
    std::array<wchar_t, 32768> buffer{};
    const DWORD length = ::GetEnvironmentVariableW(Utf8ToWide(name).c_str(), buffer.data(),
                                                   static_cast<DWORD>(buffer.size()));
    if (length == 0 || length >= buffer.size()) return {};
    return WideToUtf8(std::wstring_view(buffer.data(), length));
}

std::optional<Json> ReadJsonFile(const fs::path& path) {
    std::error_code sizeError;
    const std::uintmax_t size = fs::file_size(path, sizeError);
    if (sizeError || size == 0 || size > kMaxManifestBytes) return std::nullopt;
    std::ifstream input(path, std::ios::binary);
    if (!input.is_open()) return std::nullopt;
    const std::string text{std::istreambuf_iterator<char>(input),
                           std::istreambuf_iterator<char>()};
    if (text.empty()) return std::nullopt;
    Json parsed = Json::parse(text, nullptr, /*allow_exceptions=*/false);
    if (parsed.is_discarded() || !parsed.is_object()) return std::nullopt;
    return parsed;
}

std::vector<std::string> StringArray(const Json& object, const char* key) {
    std::vector<std::string> values;
    if (!object.is_object()) return values;
    const auto found = object.find(key);
    if (found == object.end() || !found->is_array()) return values;
    for (const Json& value : *found) {
        if (value.is_string() && !value.get<std::string>().empty()) {
            values.push_back(value.get<std::string>());
        }
    }
    return values;
}

std::vector<std::string> FirstStringArray(const Json& object,
                                          std::initializer_list<const char*> keys) {
    for (const char* key : keys) {
        std::vector<std::string> values = StringArray(object, key);
        if (!values.empty()) return values;
    }
    return {};
}

// The curated, local-only tool roots the requirements enumerate (plus PATH).
// Never the current directory / workspace / TEMP: those stay L3 and are only
// reachable through the explicit L3 manual approval path.
std::vector<fs::path> ToolDirectories() {
    std::vector<fs::path> directories;
    const std::string userProfile = Env("USERPROFILE");
    const std::string roaming = Env("APPDATA");
    const std::string local = Env("LOCALAPPDATA");
    const auto add = [&directories](const std::string& base, const char* suffix) {
        if (base.empty()) return;
        directories.push_back(path::PathFromUtf8(path::Join(base, suffix)));
    };
    add(userProfile, "\\.bun\\bin");
    add(userProfile, "\\.cargo\\bin");
    add(userProfile, "\\.local\\bin");
    add(userProfile, "\\scoop\\shims");
    add(userProfile, "\\.claude\\local");
    add(userProfile, "\\.opencode\\bin");
    add(userProfile, "\\.volta\\bin");
    add(roaming, "\\npm");
    add(roaming, "\\fnm");
    add(local, "\\pnpm");
    add(local, "\\Microsoft\\WinGet\\Links");
    add(local, "\\fnm");
    add(local, "\\Zed\\external_agents");
    for (const fs::path& directory : BatchShimResolver::PathDirectories()) {
        directories.push_back(directory);
    }
    return directories;
}

// The same executable is one profile regardless of argument variants; the
// first occurrence wins because Finish() walks sources in priority order.
std::string DedupeKey(const AcpAgentProfile& profile) {
    return profile.program.empty() ? "id:" + LowerAscii(profile.id)
                                   : LowerAscii(profile.program);
}

class Discovery {
public:
    Discovery(fs::path baseDir, fs::path workspaceRoot, const AcpSettings& settings,
              bool includeEnvironment)
        : baseDir_(std::move(baseDir)),
          workspaceRoot_(std::move(workspaceRoot)),
          settings_(settings),
          includeEnvironment_(includeEnvironment),
          policy_(ToolchainTrustPolicy::buildContextForDiscovery(
              workspaceRoot_.empty() ? std::vector<std::string>{}
                                     : std::vector<std::string>{
                                           path::PathToUtf8(workspaceRoot_)})) {}

    std::vector<AcpAgentProfile> Run() {
        AddSavedProfiles();
        AddUserManifests();
        AddZedProfiles();
        AddBuiltinTemplates();
        if (includeEnvironment_) AddEnvironmentProbes();
        return Finish();
    }

private:
    void Classify(AcpAgentProfile& profile) const {
        profile.needsApproval = false;
        profile.trustLevel = "L3";
        if (profile.program.empty()) return;
        std::string absolute;
        if (path::IsAbsolute(profile.program)) {
            absolute = profile.program;
        } else if (includeEnvironment_ &&
                   profile.program.find_first_of("\\/") == std::string::npos) {
            fs::path found;
            if (BatchShimResolver::ResolveCommandOnPath(profile.program, &found, nullptr)) {
                absolute = path::PathToUtf8(found);
                profile.program = absolute;  // normalize to the absolute probe result
            }
        }
        if (absolute.empty()) {
            profile.trustLevel = "L3";
            profile.needsApproval = true;
            return;
        }
        // A program inside the workspace is never auto-launched (L3 manual).
        if (!workspaceRoot_.empty() &&
            path::IsUnder(absolute, path::PathToUtf8(workspaceRoot_))) {
            profile.trustLevel = "L3";
            profile.needsApproval = true;
            return;
        }
        const TrustVerdict verdict = policy_.classify(path::PathFromUtf8(absolute));
        switch (verdict.level) {
            case TrustLevel::L1System:
                profile.trustLevel = "L1";
                break;
            case TrustLevel::L2User:
                profile.trustLevel = "L2";
                break;
            case TrustLevel::L3Untrusted:
            default:
                profile.trustLevel = "L3";
                profile.needsApproval = true;
                break;
        }
        if (!verdict.executionAllowed) profile.needsApproval = true;
        profile.available = ProbeAcpProgramAvailable(profile.program);
    }

    AcpAgentProfile MakeProfile(std::string id, std::string name, std::string program,
                                std::vector<std::string> arguments, std::string source,
                                AcpProfileOrigin origin, int priority) const {
        AcpAgentProfile profile;
        profile.id = std::move(id);
        profile.name = std::move(name);
        profile.program = std::move(program);
        profile.arguments = std::move(arguments);
        profile.source = std::move(source);
        profile.origin = origin;
        profile.priority = priority;
        return profile;
    }

    void TryAdd(std::vector<AcpAgentProfile>& out, AcpAgentProfile profile) const {
        Classify(profile);
        if (profile.origin == AcpProfileOrigin::EnvironmentProbe && !profile.available) {
            return;  // environment probes only emit really installed agents
        }
        out.push_back(std::move(profile));
    }

    static std::string Slug(std::string_view text) {
        std::string slug;
        for (const char c : LowerAscii(text)) {
            if (std::isalnum(static_cast<unsigned char>(c))) {
                slug.push_back(c);
            } else if (!slug.empty() && slug.back() != '-') {
                slug.push_back('-');
            }
        }
        while (!slug.empty() && slug.back() == '-') slug.pop_back();
        return slug.empty() ? std::string("agent") : slug;
    }

    void AddSavedProfiles() {
        for (const AcpProfileSettings& saved : settings_.savedProfiles) {
            if (saved.program.empty()) continue;
            AcpAgentProfile profile =
                MakeProfile(saved.id.empty() ? Slug(saved.name.empty() ? saved.program
                                                                      : saved.name)
                                             : saved.id,
                            saved.name.empty() ? saved.id : saved.name, saved.program,
                            saved.arguments, "已保存档案", AcpProfileOrigin::SavedProfile, 3);
            TryAdd(saved_, std::move(profile));
        }
    }

    void AddManifestFile(const fs::path& manifestPath, std::string_view label) {
        const std::optional<Json> document = ReadJsonFile(manifestPath);
        if (!document.has_value()) return;
        const Json* agents = nullptr;
        if (document->contains("agents") && (*document)["agents"].is_array()) {
            agents = &(*document)["agents"];
        } else if (document->contains("profiles") && (*document)["profiles"].is_array()) {
            agents = &(*document)["profiles"];
        }
        if (agents == nullptr) return;
        for (const Json& entry : *agents) {
            if (!entry.is_object()) continue;
            const std::string name = entry.value("name", std::string());
            std::string program = entry.value("program", std::string());
            if (program.empty()) program = entry.value("command", std::string());
            if (program.empty()) {
                const std::vector<std::string> commands =
                    FirstStringArray(entry, {"commands", "executables"});
                if (!commands.empty()) program = commands.front();
            }
            if (program.empty()) continue;
            std::string id = entry.value("id", std::string());
            if (id.empty()) id = Slug(name.empty() ? program : name);
            AcpAgentProfile profile = MakeProfile(
                id, name.empty() ? id : name, program,
                FirstStringArray(entry, {"arguments", "args"}),
                std::string(label), AcpProfileOrigin::UserManifest, 2);
            TryAdd(manifest_, std::move(profile));
        }
    }

    void AddUserManifests() {
        if (!baseDir_.empty()) AddManifestFile(baseDir_ / "acp-agents.json", "用户档案");
        const std::string userProfile = Env("USERPROFILE");
        if (!userProfile.empty()) {
            AddManifestFile(path::PathFromUtf8(path::Join(userProfile, "\\.acp\\agents.json")),
                            "~/.acp 档案");
        }
    }

    void AddZedProfiles() {
        const std::string roaming = Env("APPDATA");
        const std::string local = Env("LOCALAPPDATA");
        // %APPDATA%\Zed\settings.json -> "agent_servers" object.
        if (!roaming.empty()) {
            if (const std::optional<Json> settings =
                    ReadJsonFile(path::PathFromUtf8(path::Join(roaming, "\\Zed\\settings.json")));
                settings.has_value() && settings->contains("agent_servers") &&
                (*settings)["agent_servers"].is_object()) {
                for (auto it = (*settings)["agent_servers"].begin();
                     it != (*settings)["agent_servers"].end(); ++it) {
                    if (!it.value().is_object()) continue;
                    const Json& entry = it.value();
                    std::string program;
                    std::vector<std::string> arguments;
                    const auto command = entry.find("command");
                    if (command != entry.end()) {
                        if (command->is_string()) {
                            program = command->get<std::string>();
                        } else if (command->is_object()) {
                            program = command->value("path", std::string());
                            if (program.empty()) {
                                program = command->value("command", std::string());
                            }
                            arguments = FirstStringArray(*command, {"args", "arguments"});
                        }
                    }
                    if (arguments.empty()) {
                        arguments = FirstStringArray(entry, {"args", "arguments"});
                    }
                    if (program.empty()) continue;
                    TryAdd(zed_,
                                 MakeProfile(Slug(it.key()), it.key(), program,
                                             std::move(arguments), "Zed agent_servers",
                                             AcpProfileOrigin::ZedExternal, 1));
                }
            }
        }
        // %LOCALAPPDATA%\Zed\external_agents\*.exe|.cmd|.bat
        if (!local.empty()) {
            std::error_code error;
            const fs::path directory =
                path::PathFromUtf8(path::Join(local, "\\Zed\\external_agents"));
            if (fs::is_directory(directory, error) && !error) {
                for (fs::directory_iterator it(directory,
                                               fs::directory_options::skip_permission_denied,
                                               error),
                     end;
                     it != end && !error; it.increment(error)) {
                    if (!it->is_regular_file(error) || error) continue;
                    const fs::path& file = it->path();
                    const std::string extension = LowerAscii(path::PathToUtf8(file.extension()));
                    if (extension != ".exe" && extension != ".cmd" && extension != ".bat") {
                        continue;
                    }
                    const std::string stem = path::PathToUtf8(file.stem());
                    TryAdd(zed_,
                                 MakeProfile(Slug(stem), stem, path::PathToUtf8(file), {},
                                             "Zed external_agents", AcpProfileOrigin::ZedExternal,
                                             1));
                }
            }
        }
    }

    void AddBuiltinTemplates() {
        Json manifest = Json::parse(std::string(embeddedAgentsJson()), nullptr, false);
        if (manifest.is_discarded() || !manifest.is_object()) return;
        const auto agents = manifest.find("agents");
        if (agents == manifest.end() || !agents->is_array()) return;
        for (const Json& entry : *agents) {
            if (!entry.is_object()) continue;
            const std::string id = entry.value("id", std::string());
            if (id.empty()) continue;
            const std::string name = entry.value("name", id);
            const std::vector<std::string> commands = FirstStringArray(entry, {"commands"});
            if (commands.empty()) continue;
            const std::vector<std::string> arguments = FirstStringArray(entry, {"args"});
            std::string resolved;
            if (includeEnvironment_) {
                for (const std::string& command : commands) {
                    if (path::IsAbsolute(command)) {
                        if (ProbeAcpProgramAvailable(command)) {
                            resolved = command;
                            break;
                        }
                        continue;
                    }
                    for (const fs::path& directory : ToolDirectories()) {
                        const fs::path candidate =
                            BatchShimResolver::ProbeExecutableIn(directory, command);
                        if (!candidate.empty()) {
                            resolved = path::PathToUtf8(candidate);
                            break;
                        }
                    }
                    if (!resolved.empty()) break;
                }
            }
            if (resolved.empty()) resolved = commands.front();
            TryAdd(builtin_,
                         MakeProfile(id, name, resolved, arguments, "内置模板",
                                     AcpProfileOrigin::BuiltinTemplate, 0));
        }
    }

    // Extra installed agents in the curated tool roots that are not one of the
    // embedded templates; kept cheap (known agent name fragments only).
    void AddEnvironmentProbes() {
        static constexpr std::array<std::string_view, 7> kKnown = {
            "acp", "claude", "gemini", "codex", "goose", "opencode", "qwen"};
        const std::vector<fs::path> directories = ToolDirectories();
        for (const fs::path& directory : directories) {
            std::error_code error;
            if (!fs::is_directory(directory, error) || error) continue;
            for (fs::directory_iterator it(directory,
                                           fs::directory_options::skip_permission_denied, error),
                 end;
                 it != end && !error; it.increment(error)) {
                if (!it->is_regular_file(error) || error) continue;
                const std::string extension = LowerAscii(
                    path::PathToUtf8(it->path().extension()));
                if (extension != ".exe" && extension != ".cmd" && extension != ".bat") continue;
                const std::string stem = LowerAscii(path::PathToUtf8(it->path().stem()));
                bool known = false;
                for (std::string_view fragment : kKnown) {
                    if (stem.find(fragment) != std::string::npos) {
                        known = true;
                        break;
                    }
                }
                if (!known) continue;
                TryAdd(env_,
                             MakeProfile(Slug(stem), stem, path::PathToUtf8(it->path()), {},
                                         "环境探测", AcpProfileOrigin::EnvironmentProbe, 0));
            }
        }
    }

    std::vector<AcpAgentProfile> Finish() {
        std::vector<AcpAgentProfile> merged;
        merged.reserve(saved_.size() + manifest_.size() + zed_.size() + builtin_.size() +
                       env_.size());
        for (auto* group : {&saved_, &manifest_, &zed_, &builtin_, &env_}) {
            merged.insert(merged.end(), group->begin(), group->end());
        }
        std::vector<AcpAgentProfile> deduped;
        std::vector<std::string> seen;
        for (AcpAgentProfile& profile : merged) {
            const std::string key = DedupeKey(profile);
            if (std::find(seen.begin(), seen.end(), key) != seen.end()) continue;
            seen.push_back(key);
            deduped.push_back(std::move(profile));
        }
        std::stable_sort(deduped.begin(), deduped.end(),
                         [](const AcpAgentProfile& left, const AcpAgentProfile& right) {
                             if (left.priority != right.priority) {
                                 return left.priority > right.priority;
                             }
                             return left.id < right.id;
                         });
        return deduped;
    }

    fs::path baseDir_;
    fs::path workspaceRoot_;
    const AcpSettings& settings_;
    bool includeEnvironment_;
    ToolchainTrustPolicy policy_;
    std::vector<AcpAgentProfile> saved_;
    std::vector<AcpAgentProfile> manifest_;
    std::vector<AcpAgentProfile> zed_;
    std::vector<AcpAgentProfile> builtin_;
    std::vector<AcpAgentProfile> env_;
};

}  // namespace

std::string_view embeddedAgentsJson() { return acp_manifest::agentsJson(); }

std::vector<AcpAgentProfile> DiscoverAcpAgents(const std::filesystem::path& baseDir,
                                               const std::filesystem::path& workspaceRoot,
                                               const AcpSettings& settings,
                                               bool includeEnvironment) {
    Discovery discovery(baseDir, workspaceRoot, settings, includeEnvironment);
    return discovery.Run();
}

bool ProbeAcpProgramAvailable(const std::string& program) {
    if (program.empty()) return false;
    std::string absolute = program;
    if (!path::IsAbsolute(absolute)) {
        if (absolute.find_first_of("\\/") != std::string::npos) return false;
        fs::path found;
        if (!BatchShimResolver::ResolveCommandOnPath(absolute, &found, nullptr)) return false;
        absolute = path::PathToUtf8(found);
    }
    const PathValidation validation = PathSanitizer::validateOpenPath(absolute);
    if (!validation.valid) return false;
    const fs::path candidate = path::PathFromUtf8(validation.normalized);
    std::error_code error;
    if (!fs::is_regular_file(candidate, error) || error) return false;
    if (BatchShimResolver::IsBatchFile(candidate)) {
        std::string shimError;
        return BatchShimResolver::ResolveBatchShim(candidate, {}, &shimError).has_value();
    }
    return true;
}

bool ResolveAcpLaunchProgram(const AcpAgentProfile& profile, std::string* program,
                             std::vector<std::string>* arguments, std::string* error) {
    if (program != nullptr) program->clear();
    if (arguments != nullptr) arguments->clear();
    if (error != nullptr) error->clear();
    if (profile.program.empty()) {
        if (error != nullptr) *error = "profile has no program";
        return false;
    }
    std::string absolute = profile.program;
    if (!path::IsAbsolute(absolute)) {
        if (absolute.find_first_of("\\/") != std::string::npos) {
            if (error != nullptr) *error = "relative agent paths are refused";
            return false;
        }
        fs::path found;
        if (!BatchShimResolver::ResolveCommandOnPath(absolute, &found, nullptr)) {
            if (error != nullptr) *error = "agent executable was not found on the safe PATH";
            return false;
        }
        absolute = path::PathToUtf8(found);
    }
    const PathValidation validation = PathSanitizer::validateOpenPath(absolute);
    if (!validation.valid) {
        if (error != nullptr) *error = "invalid agent executable path: " + validation.reason;
        return false;
    }
    std::string shimError;
    const std::optional<BatchShimLaunch> launch =
        BatchShimResolver::ResolveLaunch(path::PathFromUtf8(validation.normalized),
                                         profile.arguments, &shimError);
    if (!launch.has_value()) {
        if (error != nullptr) *error = shimError.empty() ? "agent launch plan failed" : shimError;
        return false;
    }
    // RED-04: both the resolved host executable (node.exe for a shim) and the
    // entry script must pass PathSanitizer + the L1/L2 trust policy.
    const ToolchainTrustPolicy policy = ToolchainTrustPolicy(ToolchainTrustPolicy::
                                                                buildContextForDiscovery({}));
    const auto trusted = [&policy, error](const fs::path& candidate) {
        const PathValidation check =
            PathSanitizer::validateOpenPath(path::PathToUtf8(candidate));
        if (!check.valid) {
            if (error != nullptr) *error = "untrusted launch component: " + check.reason;
            return false;
        }
        const TrustVerdict verdict = policy.classify(candidate);
        if (!verdict.executionAllowed) {
            if (error != nullptr) {
                *error = std::string("launch component rejected by the trust policy (") +
                         ToString(verdict.level) + ")";
            }
            return false;
        }
        return true;
    };
    if (!trusted(launch->program)) return false;
    if (!launch->entryScript.empty() && !trusted(launch->entryScript)) return false;
    if (program != nullptr) *program = path::PathToUtf8(launch->program);
    if (arguments != nullptr) *arguments = launch->arguments;
    return true;
}

}  // namespace npide::acp
