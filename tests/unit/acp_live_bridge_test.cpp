// SPDX-License-Identifier: MIT
// v1.4.3 (EXT-AGENT-01 / SR-32 / BR-107 / RAC-99 / T3.1-T3.3): LiveAgentBridge
// regression suite.
//
// Coverage map (49-T3.1..T3.3 / 50-RAC-99):
//   * fail-closed default: constructing the bridge creates no pipe and no
//     manifest (externalAgentApi is only honoured by the host's Start call);
//   * CSPRNG 256-bit token + atomic manifest write/parse/dead-PID cleanup;
//   * overlapped Named Pipe server: initialize token gate (-32001 before
//     initialize / on a wrong token), NDJSON JSON-RPC dispatch, 4 MiB frame cap
//     (-32002, then the connection stays usable), 8 concurrent connections;
//   * live editing protocol: editor/open/read/applyEdits/save/close,
//     expectedRevision conflict (-32010, buffer untouched), single undo
//     transaction per batch, no foreground activation by default;
//   * workspace path guard: "../outside", ".ssh/id_rsa", ".env", "CON" and
//     absolute outside paths are rejected with -32001;
//   * real child-process E2E: `NotePadLiteIDE.exe --acp-attach --portable --pid N`
//     bridges stdio to this test's live bridge (skipped when the GUI exe has not
//     been built next to the test binary).
//
// The UI is not involved: FakeHost implements LiveAgentHost with an in-memory
// document map, so the whole transport + security gate is verifiable headlessly.
#include <windows.h>
#include <aclapi.h>
#include <sddl.h>

#ifdef _DEBUG
#include <crtdbg.h>
#endif

#include <cstdio>
#include <cstdlib>
#include <exception>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "acp/AcpProtocol.hpp"
#include "acp/LiveAgentBridge.hpp"
#include "acp/LiveAgentHost.hpp"
#include "catch_amalgamated.hpp"
#include "core/ConfigStore.hpp"
#include "core/Encoding.hpp"
#include "core/PathUtil.hpp"
#include "../security/junction_test_support.hpp"  // RAC-108 junctions
#include "security/Limits.hpp"

namespace fs = std::filesystem;
using namespace npide::acp;
using npide::path::PathToUtf8;

namespace {

// ---------------------------------------------------------------- test runtime
// v1.4.4 hardening: this test binary must never pop up a modal "Debug Error!
// abort() has been called" dialog on a CI/agent host (it blocks the process and
// swallows the real diagnostic). Route CRTs reports to stderr, disable the abort
// message box, and install a terminate handler that prints the escaping
// exception before aborting so the root cause is visible in ctest output.
// Only this test executable links this translation unit.
void ReportFatalTerminate() {
    std::fputs("[npide_test_acp] std::terminate called\n", stderr);
    try {
        const std::exception_ptr current = std::current_exception();
        if (current != nullptr) std::rethrow_exception(current);
    } catch (const std::exception& exception) {
        std::fprintf(stderr, "[npide_test_acp] escaping exception: %s\n", exception.what());
    } catch (...) {
        std::fputs("[npide_test_acp] escaping non-std exception\n", stderr);
    }
    std::fflush(stderr);
    std::abort();
}

struct TestRuntimeHardening {
    TestRuntimeHardening() {
        // Diagnostics must survive an abort even when stdout/stderr is a pipe
        // (ctest captures them): fully buffered streams would lose every message.
        std::setvbuf(stdout, nullptr, _IONBF, 0);
        std::setvbuf(stderr, nullptr, _IONBF, 0);
#ifdef _DEBUG
        _CrtSetReportMode(_CRT_ASSERT, _CRTDBG_MODE_FILE);
        _CrtSetReportFile(_CRT_ASSERT, _CRTDBG_FILE_STDERR);
        _CrtSetReportMode(_CRT_ERROR, _CRTDBG_MODE_FILE);
        _CrtSetReportFile(_CRT_ERROR, _CRTDBG_FILE_STDERR);
        _CrtSetReportMode(_CRT_WARN, _CRTDBG_MODE_FILE);
        _CrtSetReportFile(_CRT_WARN, _CRTDBG_FILE_STDERR);
#endif
        _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
        _set_error_mode(_OUT_TO_STDERR);
        std::set_terminate(&ReportFatalTerminate);
    }
};

TestRuntimeHardening g_testRuntimeHardening;

// ---------------------------------------------------------------- scratch dir

fs::path ExeDirectory() {
    wchar_t buffer[MAX_PATH * 2]{};
    const DWORD length = ::GetModuleFileNameW(nullptr, buffer, static_cast<DWORD>(std::size(buffer)));
    if (length == 0) return fs::current_path();
    return fs::path(std::wstring(buffer, length)).parent_path();
}

std::atomic<int> g_scratchCounter{0};

fs::path ScratchRoot(const char* prefix) {
    return ExeDirectory() / (std::string(prefix) + "-" + std::to_string(::GetTickCount64()) + "-" +
                             std::to_string(::GetCurrentProcessId()) + "-" +
                             std::to_string(++g_scratchCounter));
}

// The GUI executable and this test binary are built into different VS output
// directories (`<build>/Debug/NotePadLiteIDE.exe` vs
// `<build>/tests/Debug/npide_test_acp.exe`). Probe the known layouts so the
// real `--acp-attach` child E2E works from a normal CMake build tree.
fs::path FindGuiExecutable() {
    const fs::path exeDir = ExeDirectory();
    const fs::path candidates[] = {
        exeDir / L"NotePadLiteIDE.exe",
        exeDir.parent_path() / L"NotePadLiteIDE.exe",
        exeDir.parent_path().parent_path() / L"Debug" / L"NotePadLiteIDE.exe",
        exeDir.parent_path().parent_path() / L"Release" / L"NotePadLiteIDE.exe",
        exeDir.parent_path() / L"Debug" / L"NotePadLiteIDE.exe",
        exeDir.parent_path() / L"Release" / L"NotePadLiteIDE.exe",
    };
    for (const fs::path& candidate : candidates) {
        std::error_code ec;
        if (fs::is_regular_file(candidate, ec) && !ec) return candidate;
    }
    return {};
}

void WriteTextFile(const fs::path& path, std::string_view content) {
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    output.write(content.data(), static_cast<std::streamsize>(content.size()));
}

std::string ReadTextFile(const fs::path& path) {
    std::ifstream input(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
}

std::string UniquePipeStem() {
    return "NotePadLiteIDE-Agent-Test-" + std::to_string(::GetCurrentProcessId()) + "-" +
           std::to_string(::GetTickCount64()) + "-" + std::to_string(++g_scratchCounter);
}

// ---------------------------------------------------------------- FakeHost

// In-memory live-buffer host. Implements the LiveAgentHost contract the GUI
// wiring provides in production: a revision-guarded buffer, ONE undo transaction
// per applyEdits batch, disk fallback reads, dirty-close refusal and status JSON.
class FakeHost : public LiveAgentHost {
public:
    explicit FakeHost(fs::path workspace) : workspaceRoot_(PathToUtf8(workspace)) {}

    void postTask(std::function<void()> task) override {
        // v1.4.4 (LIVE-R13-04): the default is still "run inline" so every
        // pre-existing test stays deterministic. `setDeferTasks(true)` models a
        // frozen UI message loop: the bridge times out, returns and unwinds its
        // stack; the test then pumps the deferred task manually and asserts the
        // abandoned late task never touches the host or a dead stack slot.
        if (deferTasks_.load(std::memory_order_acquire)) {
            std::lock_guard<std::mutex> lock(deferredMutex_);
            deferredTasks_.push_back(std::move(task));
            return;
        }
        task();
    }

    void setDeferTasks(bool defer) { deferTasks_.store(defer, std::memory_order_release); }

    // Executes every task the "frozen" UI thread is still sitting on and returns
    // how many were pumped.
    std::size_t runDeferredTasks() {
        std::vector<std::function<void()>> tasks;
        {
            std::lock_guard<std::mutex> lock(deferredMutex_);
            tasks.swap(deferredTasks_);
        }
        for (std::function<void()>& task : tasks) task();
        return tasks.size();
    }

    std::size_t pendingDeferredTasks() {
        std::lock_guard<std::mutex> lock(deferredMutex_);
        return deferredTasks_.size();
    }

    std::string workspaceRoot() const override { return workspaceRoot_; }
    std::shared_ptr<const npide::ToolchainTrustPolicy> trustPolicy() const override {
        return nullptr;
    }

    std::optional<std::pair<std::string, std::int64_t>> readFile(const std::string& path,
                                                                 std::string* error) override {
        // v1.4.4 (LIVE-R13-09 host-contract coordination): simulate the host
        // refusing a >4 MiB payload before any byte reaches the wire.
        if (failReadPayloadTooLarge_.load(std::memory_order_acquire)) {
            if (error != nullptr) *error = std::string(kPayloadTooLargeError);
            return std::nullopt;
        }
        // v1.4.5 (RAC-110-③): simulate the >16 MiB metadata pre-check refusal -
        // it must map to -32002 exactly like the 4-16 MiB frame refusal.
        if (failReadPrecheck_.load(std::memory_order_acquire)) {
            if (error != nullptr) {
                *error = std::string(kPayloadTooLargeError) +
                         ": file exceeds the 16 MiB live-agent read limit";
            }
            return std::nullopt;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        const auto found = documents_.find(path);
        if (found != documents_.end()) {
            return std::make_pair(found->second.text, found->second.revision);
        }
        std::error_code ec;
        if (!fs::is_regular_file(npide::path::PathFromUtf8(path), ec) || ec) {
            if (error != nullptr) *error = "file does not exist";
            return std::nullopt;
        }
        std::string text;
        try {
            text = ReadTextFile(npide::path::PathFromUtf8(path));
        } catch (...) {
            if (error != nullptr) *error = "file read failed";
            return std::nullopt;
        }
        return std::make_pair(std::move(text), std::int64_t{0});
    }

    bool openFile(const std::string& path, bool focusTab, bool activateWindow,
                  std::int64_t* revision, std::string* error) override {
        std::lock_guard<std::mutex> lock(mutex_);
        lastFocusTab = focusTab;
        lastActivateWindow = activateWindow;
        ++openCalls;
        const auto found = documents_.find(path);
        if (found == documents_.end()) {
            std::string text;
            std::error_code ec;
            if (!fs::is_regular_file(npide::path::PathFromUtf8(path), ec) || ec) {
                if (error != nullptr) *error = "file does not exist";
                return false;
            }
            try {
                text = ReadTextFile(npide::path::PathFromUtf8(path));
            } catch (...) {
                if (error != nullptr) *error = "file read failed";
                return false;
            }
            documents_.emplace(path, FakeDocument{std::move(text), 0, false});
        }
        if (revision != nullptr) *revision = documents_[path].revision;
        return true;
    }

    bool applyEdits(const std::string& path, const std::vector<LiveAgentEdit>& edits,
                    std::int64_t expectedRevision, LiveAgentApplyResult* result,
                    std::string* error) override {
        std::lock_guard<std::mutex> lock(mutex_);
        auto found = documents_.find(path);
        if (found == documents_.end()) {
            std::error_code ec;
            if (!fs::is_regular_file(npide::path::PathFromUtf8(path), ec) || ec) {
                if (error != nullptr) *error = "file is not open";
                return false;
            }
            found = documents_
                        .emplace(path, FakeDocument{ReadTextFile(npide::path::PathFromUtf8(path)),
                                                    0, false})
                        .first;
        }
        FakeDocument& document = found->second;
        if (expectedRevision >= 0 && document.revision != expectedRevision) {
            if (error != nullptr) {
                *error = "revision conflict: expected " + std::to_string(expectedRevision) +
                         " but the buffer is at " + std::to_string(document.revision);
            }
            ++revisionConflicts;
            return false;
        }
        for (const LiveAgentEdit& edit : edits) {
            if (!ApplyEdit(&document.text, edit, error)) return false;
        }
        ++document.revision;
        document.dirty = true;
        ++undoTransactions;
        if (result != nullptr) {
            result->newRevision = document.revision;
            result->dirty = document.dirty;
        }
        return true;
    }

    bool saveFile(const std::string& path, std::string* error) override {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!forcedSaveError_.empty()) {  // v1.4.5: anti-TOCTOU host re-check simulation
            if (error != nullptr) *error = forcedSaveError_;
            return false;
        }
        auto found = documents_.find(path);
        if (found == documents_.end()) {
            if (error != nullptr) *error = "file is not open";
            return false;
        }
        try {
            WriteTextFile(npide::path::PathFromUtf8(path), found->second.text);
        } catch (...) {
            if (error != nullptr) *error = "file write failed";
            return false;
        }
        found->second.dirty = false;
        ++saveCalls;
        return true;
    }

    bool closeFile(const std::string& path, bool force, std::string* error) override {
        std::lock_guard<std::mutex> lock(mutex_);
        auto found = documents_.find(path);
        if (found == documents_.end()) {
            if (error != nullptr) *error = "file is not open";
            return false;
        }
        if (found->second.dirty && !force) {
            if (error != nullptr) *error = "dirty buffer must be closed with force";
            return false;
        }
        documents_.erase(found);
        ++closeCalls;
        return true;
    }

    Json statusJson() override {
        std::lock_guard<std::mutex> lock(mutex_);
        ++statusCalls;
        Json tabs = Json::array();
        for (const auto& entry : documents_) {
            Json tab = Json::object();
            tab["path"] = entry.first;
            tab["revision"] = entry.second.revision;
            tab["dirty"] = entry.second.dirty;
            tab["languageId"] = "cpp";
            tabs.push_back(std::move(tab));
        }
        Json status = Json::object();
        status["pid"] = static_cast<std::uint32_t>(::GetCurrentProcessId());
        status["foreground"] = false;
        status["minimized"] = true;
        status["workspaceRoot"] = workspaceRoot_;
        status["openTabs"] = std::move(tabs);
        status["activeTab"] = documents_.empty() ? Json(nullptr) : Json(documents_.begin()->first);
        return status;
    }

    void showStatusHint(const std::string& text) override {
        std::lock_guard<std::mutex> lock(mutex_);
        hints.push_back(text);
    }

    // ---- test accessors ---------------------------------------------------
    std::size_t undoTransactions = 0;
    std::size_t revisionConflicts = 0;
    std::size_t openCalls = 0;
    std::size_t saveCalls = 0;
    std::size_t closeCalls = 0;
    std::size_t statusCalls = 0;
    bool lastFocusTab = false;
    bool lastActivateWindow = true;
    std::vector<std::string> hints;
    std::atomic<bool> failReadPayloadTooLarge_{false};
    std::atomic<bool> failReadPrecheck_{false};

    void setForcedSaveError(std::string message) {
        std::lock_guard<std::mutex> lock(mutex_);
        forcedSaveError_ = std::move(message);
    }

private:
    struct FakeDocument {
        std::string text;
        std::int64_t revision = 0;
        bool dirty = false;
    };

    static std::size_t OffsetFor(const std::string& text, std::int64_t line,
                                 std::int64_t column) {
        if (line == kLiveAgentEndOfDocument) return text.size();
        std::size_t offset = 0;
        for (std::int64_t current = 0; current < line; ++current) {
            const std::size_t newline = text.find('\n', offset);
            if (newline == std::string::npos) return text.size();
            offset = newline + 1;
        }
        std::int64_t units = 0;
        while (offset < text.size() && text[offset] != '\n' && units < column) {
            ++offset;
            ++units;
        }
        return offset;
    }

    static bool ApplyEdit(std::string* text, const LiveAgentEdit& edit, std::string* error) {
        const std::size_t start = OffsetFor(*text, edit.startLine, edit.startColumn);
        const std::size_t end = OffsetFor(*text, edit.endLine, edit.endColumn);
        if (start > end || end > text->size()) {
            if (error != nullptr) *error = "edit range is outside the buffer";
            return false;
        }
        text->replace(start, end - start, edit.newText);
        return true;
    }

    mutable std::mutex mutex_;
    std::map<std::string, FakeDocument> documents_;
    std::string workspaceRoot_;
    std::string forcedSaveError_;
    std::atomic<bool> deferTasks_{false};
    std::mutex deferredMutex_;
    std::vector<std::function<void()>> deferredTasks_;
};

// ---------------------------------------------------------------- pipe client

class PipeClient {
public:
    explicit PipeClient(const std::wstring& pipeName) {
        for (int attempt = 0; attempt < 150; ++attempt) {
            pipe_ = ::CreateFileW(pipeName.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                                  OPEN_EXISTING, 0, nullptr);
            if (pipe_ != INVALID_HANDLE_VALUE && pipe_ != nullptr) break;
            ::Sleep(10);
        }
    }
    ~PipeClient() {
        if (pipe_ != INVALID_HANDLE_VALUE && pipe_ != nullptr) ::CloseHandle(pipe_);
    }

    bool valid() const { return pipe_ != INVALID_HANDLE_VALUE && pipe_ != nullptr; }

    bool sendRaw(std::string_view bytes) {
        std::size_t written = 0;
        while (written < bytes.size()) {
            const DWORD chunk = static_cast<DWORD>(
                std::min<std::size_t>(bytes.size() - written, 64u * 1024u));
            DWORD transferred = 0;
            if (::WriteFile(pipe_, bytes.data() + written, chunk, &transferred, nullptr) == FALSE ||
                transferred == 0) {
                return false;
            }
            written += transferred;
        }
        return true;
    }

    bool send(const Json& message) { return sendRaw(encodeFrame(message)); }
    bool sendLine(std::string_view line) {
        std::string frame(line);
        frame.push_back('\n');
        return sendRaw(frame);
    }

    std::optional<Json> readMessage(int timeoutMs = 8000) {
        const auto deadline =
            std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
        for (;;) {
            const std::size_t newline = buffer_.find('\n');
            if (newline != std::string::npos) {
                std::string line = buffer_.substr(0, newline);
                buffer_.erase(0, newline + 1);
                if (!line.empty() && line.back() == '\r') line.pop_back();
                if (line.empty()) continue;
                try {
                    return Json::parse(line);
                } catch (...) {
                    return std::nullopt;
                }
            }
            if (std::chrono::steady_clock::now() >= deadline) return std::nullopt;
            DWORD available = 0;
            if (::PeekNamedPipe(pipe_, nullptr, 0, nullptr, &available, nullptr) == FALSE) {
                return std::nullopt;
            }
            if (available == 0) {
                ::Sleep(3);
                continue;
            }
            char chunk[8192];
            DWORD read = 0;
            if (::ReadFile(pipe_, chunk, static_cast<DWORD>(sizeof(chunk)), &read, nullptr) ==
                    FALSE ||
                read == 0) {
                return std::nullopt;
            }
            buffer_.append(chunk, read);
        }
    }

    std::optional<Json> call(const Json& request, int timeoutMs = 8000) {
        if (!send(request)) return std::nullopt;
        return readMessage(timeoutMs);
    }

private:
    HANDLE pipe_ = INVALID_HANDLE_VALUE;
    std::string buffer_;
};

// ---------------------------------------------------------------- helpers

JsonRpcId MakeId(std::int64_t number) {
    JsonRpcId id;
    id.hasValue = true;
    id.number = number;
    return id;
}

Json Request(std::int64_t id, std::string_view method, Json params = Json::object()) {
    return MakeRequest(MakeId(id), method, params);
}

Json SendExpectResponse(PipeClient& client, const Json& request) {
    const std::optional<Json> response = client.call(request);
    INFO("request: " << request.dump().substr(0, 240));
    REQUIRE(response.has_value());
    return *response;
}

int ErrorCodeOf(const Json& response) {
    REQUIRE(response.contains("error"));
    REQUIRE(response["error"].is_object());
    REQUIRE(response["error"].contains("code"));
    return response["error"]["code"].get<int>();
}

Json ResultOf(const Json& response) {
    REQUIRE(response.contains("result"));
    return response["result"];
}

std::optional<Json> Initialize(PipeClient& client, const std::string& token) {
    const std::optional<Json> response =
        client.call(Request(100, "initialize", Json{{"token", token}}));
    if (!response.has_value() || !response->contains("result")) return std::nullopt;
    return (*response)["result"];
}

// v1.4.4 (LIVE-R13-07): true when `path` carries a protected DACL that contains
// no inherited ACE and no `Everyone` allow ACE (i.e. the SDDL `D:P(A;;GA;;;OW)`
// applied by the bridge). Used to prove the pre-existing weak run/ directory was
// repaired and that the manifest files are owner-only.
bool AclIsProtectedOwnerOnly(const fs::path& path, std::string* detail) {
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    PACL dacl = nullptr;
    const DWORD status =
        ::GetNamedSecurityInfoW(const_cast<LPWSTR>(path.c_str()), SE_FILE_OBJECT,
                                DACL_SECURITY_INFORMATION, nullptr, nullptr, &dacl, nullptr,
                                &descriptor);
    if (status != ERROR_SUCCESS || descriptor == nullptr) {
        if (detail != nullptr) *detail = "GetNamedSecurityInfoW failed (" + std::to_string(status) + ")";
        return false;
    }
    SECURITY_DESCRIPTOR_CONTROL control = 0;
    DWORD revision = 0;
    bool ok = ::GetSecurityDescriptorControl(descriptor, &control, &revision) != FALSE &&
              (control & SE_DACL_PROTECTED) != 0;
    ACL_SIZE_INFORMATION sizeInfo{};
    if (dacl == nullptr ||
        ::GetAclInformation(dacl, &sizeInfo, sizeof(sizeInfo), AclSizeInformation) == FALSE) {
        ::LocalFree(descriptor);
        if (detail != nullptr) *detail = "DACL missing or unreadable";
        return false;
    }
    BYTE everyone[SECURITY_MAX_SID_SIZE]{};
    DWORD everyoneSize = static_cast<DWORD>(sizeof(everyone));
    const bool haveEveryone =
        ::CreateWellKnownSid(WinWorldSid, nullptr, everyone, &everyoneSize) != FALSE;
    for (DWORD index = 0; ok && index < sizeInfo.AceCount; ++index) {
        void* rawAce = nullptr;
        if (::GetAce(dacl, index, &rawAce) == FALSE || rawAce == nullptr) {
            ok = false;
            break;
        }
        const auto* header = static_cast<const ACE_HEADER*>(rawAce);
        if ((header->AceFlags & INHERITED_ACE) != 0) {
            if (detail != nullptr) *detail = "inherited ACE present";
            ok = false;
            break;
        }
        if (haveEveryone && header->AceType == ACCESS_ALLOWED_ACE_TYPE) {
            const auto* allowed = static_cast<const ACCESS_ALLOWED_ACE*>(rawAce);
            const auto* sid = reinterpret_cast<const SID*>(&allowed->SidStart);
            if (::EqualSid(const_cast<SID*>(sid), everyone) != FALSE) {
                if (detail != nullptr) *detail = "Everyone ACE present";
                ok = false;
            }
        }
    }
    ::LocalFree(descriptor);
    return ok;
}

// Replaces the DACL of `directory` with an inheritable Everyone-full-control ACE
// (a realistic "weak / pre-created run dir" scenario).
bool MakeDirectoryWeakAcl(const fs::path& directory, std::string* error) {
    PSID everyone = nullptr;
    SID_IDENTIFIER_AUTHORITY world = SECURITY_WORLD_SID_AUTHORITY;
    if (::AllocateAndInitializeSid(&world, 1, SECURITY_WORLD_RID, 0, 0, 0, 0, 0, 0, 0,
                                   &everyone) == FALSE) {
        if (error != nullptr) *error = "AllocateAndInitializeSid failed";
        return false;
    }
    EXPLICIT_ACCESSW entry{};
    entry.grfAccessPermissions = GENERIC_ALL;
    entry.grfAccessMode = SET_ACCESS;
    entry.grfInheritance = SUB_CONTAINERS_AND_OBJECTS_INHERIT;
    entry.Trustee.TrusteeForm = TRUSTEE_IS_SID;
    entry.Trustee.TrusteeType = TRUSTEE_IS_WELL_KNOWN_GROUP;
    entry.Trustee.ptstrName = static_cast<LPWSTR>(everyone);
    PACL dacl = nullptr;
    const DWORD entriesStatus = ::SetEntriesInAclW(1, &entry, nullptr, &dacl);
    bool ok = false;
    if (entriesStatus == ERROR_SUCCESS) {
        const DWORD status = ::SetNamedSecurityInfoW(
            const_cast<LPWSTR>(directory.c_str()), SE_FILE_OBJECT,
            DACL_SECURITY_INFORMATION | UNPROTECTED_DACL_SECURITY_INFORMATION, nullptr, nullptr,
            dacl, nullptr);
        ok = status == ERROR_SUCCESS;
        if (!ok && error != nullptr) {
            *error = "SetNamedSecurityInfoW failed (" + std::to_string(status) + ")";
        }
    } else if (error != nullptr) {
        *error = "SetEntriesInAclW failed (" + std::to_string(entriesStatus) + ")";
    }
    if (dacl != nullptr) ::LocalFree(dacl);
    ::FreeSid(everyone);
    return ok;
}

// ---------------------------------------------------------------- fixture

class BridgeFixture {
public:
    BridgeFixture() {
        base_ = ScratchRoot("npide-live-bridge");
        workspace_ = base_ / "workspace";
        runDir_ = base_ / "run";
        std::error_code ec;
        fs::create_directories(workspace_ / "src", ec);
        fs::create_directories(workspace_ / ".ssh", ec);
        fs::create_directories(runDir_, ec);
        WriteTextFile(workspace_ / "src" / "main.cpp", "int main() {\n    return 0;\n}\n");
        WriteTextFile(workspace_ / ".ssh" / "id_rsa", "SECRET-KEY-MATERIAL\n");
        WriteTextFile(workspace_ / ".env", "SECRET=1\n");
        WriteTextFile(base_ / "outside.txt", "outside workspace\n");
        host_ = std::make_unique<FakeHost>(workspace_);
        options_.manifestDirectory = runDir_;
        options_.workspaceRoot = PathToUtf8(workspace_);
        options_.pipeName = UniquePipeStem();
        pipeFullName_ = L"\\\\.\\pipe\\" + npide::Utf8ToWide(options_.pipeName);
    }

    ~BridgeFixture() {
        if (bridge_ != nullptr) bridge_->Stop();
        std::error_code ec;
        fs::remove_all(base_, ec);
    }

    // The bridge is constructed on first use so a test can still inject options
    // (e.g. the short LIVE-R13-04 timeout) before Start(); changing them after
    // bridge() has been called has no effect.
    LiveAgentBridgeOptions& options() { return options_; }
    LiveAgentBridgeOptions& optionsMutable() { return options_; }

    bool start(std::string* error = nullptr) {
        std::string reason;
        const bool ok = bridge().Start(&reason);
        if (error != nullptr) *error = reason;
        if (!ok) WARN("bridge start failed: " << reason);
        return ok;
    }

    PipeClient connect() { return PipeClient(pipeFullName_); }

    FakeHost& host() { return *host_; }
    LiveAgentBridge& bridge() {
        if (bridge_ == nullptr) bridge_ = std::make_unique<LiveAgentBridge>(*host_, options_);
        return *bridge_;
    }
    const fs::path& workspace() const { return workspace_; }
    const fs::path& runDir() const { return runDir_; }
    const fs::path& base() const { return base_; }
    const std::wstring& pipeFullName() const { return pipeFullName_; }
    fs::path manifestPath() const { return runDir_ / ("live-agent-" + std::to_string(::GetCurrentProcessId()) + ".json"); }
    fs::path latestManifestPath() const { return runDir_ / "live-agent.json"; }

private:
    fs::path base_;
    fs::path workspace_;
    fs::path runDir_;
    std::wstring pipeFullName_;
    LiveAgentBridgeOptions options_;
    std::unique_ptr<FakeHost> host_;
    std::unique_ptr<LiveAgentBridge> bridge_;
};

// ---------------------------------------------------------------- child process

struct ChildProcess {
    HANDLE process = nullptr;
    HANDLE stdinWrite = nullptr;
    HANDLE stdoutRead = nullptr;
    HANDLE stderrRead = nullptr;

    ~ChildProcess() {
        if (stdinWrite != nullptr) ::CloseHandle(stdinWrite);
        if (stdoutRead != nullptr) ::CloseHandle(stdoutRead);
        if (stderrRead != nullptr) ::CloseHandle(stderrRead);
        if (process != nullptr) ::CloseHandle(process);
    }

    bool writeStdin(std::string_view bytes) {
        std::size_t written = 0;
        while (written < bytes.size()) {
            const DWORD chunk = static_cast<DWORD>(
                std::min<std::size_t>(bytes.size() - written, 64u * 1024u));
            DWORD transferred = 0;
            if (::WriteFile(stdinWrite, bytes.data() + written, chunk, &transferred, nullptr) ==
                    FALSE ||
                transferred == 0) {
                return false;
            }
            written += transferred;
        }
        return true;
    }

    std::optional<std::string> readStdoutLine(int timeoutMs) {
        const auto deadline =
            std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
        for (;;) {
            const std::size_t newline = output.find('\n');
            if (newline != std::string::npos) {
                std::string line = output.substr(0, newline);
                output.erase(0, newline + 1);
                if (!line.empty() && line.back() == '\r') line.pop_back();
                if (!line.empty()) return line;
                continue;
            }
            if (std::chrono::steady_clock::now() >= deadline) return std::nullopt;
            DWORD available = 0;
            if (::PeekNamedPipe(stdoutRead, nullptr, 0, nullptr, &available, nullptr) == FALSE) {
                return std::nullopt;
            }
            if (available == 0) {
                ::Sleep(3);
                continue;
            }
            char chunk[8192];
            DWORD read = 0;
            if (::ReadFile(stdoutRead, chunk, static_cast<DWORD>(sizeof(chunk)), &read,
                           nullptr) == FALSE ||
                read == 0) {
                return std::nullopt;
            }
            output.append(chunk, read);
        }
    }

    std::string readStderrAvailable() {
        std::string text;
        for (;;) {
            DWORD available = 0;
            if (::PeekNamedPipe(stderrRead, nullptr, 0, nullptr, &available, nullptr) == FALSE) {
                break;
            }
            if (available == 0) break;
            char chunk[4096];
            DWORD read = 0;
            if (::ReadFile(stderrRead, chunk, static_cast<DWORD>(sizeof(chunk)), &read,
                           nullptr) == FALSE ||
                read == 0) {
                break;
            }
            text.append(chunk, read);
            if (text.size() > 8192) break;
        }
        return text;
    }

    std::string output;
};

bool SpawnChild(const fs::path& executable, const std::wstring& arguments, ChildProcess* child,
                std::string* error) {
    SECURITY_ATTRIBUTES attributes{};
    attributes.nLength = sizeof(attributes);
    attributes.bInheritHandle = TRUE;
    HANDLE stdinRead = nullptr;
    HANDLE stdinWrite = nullptr;
    HANDLE stdoutRead = nullptr;
    HANDLE stdoutWrite = nullptr;
    HANDLE stderrRead = nullptr;
    HANDLE stderrWrite = nullptr;
    if (::CreatePipe(&stdinRead, &stdinWrite, &attributes, 0) == FALSE ||
        ::CreatePipe(&stdoutRead, &stdoutWrite, &attributes, 0) == FALSE ||
        ::CreatePipe(&stderrRead, &stderrWrite, &attributes, 0) == FALSE) {
        if (error != nullptr) *error = "CreatePipe failed";
        return false;
    }
    ::SetHandleInformation(stdinWrite, HANDLE_FLAG_INHERIT, 0);
    ::SetHandleInformation(stdoutRead, HANDLE_FLAG_INHERIT, 0);
    ::SetHandleInformation(stderrRead, HANDLE_FLAG_INHERIT, 0);
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    startup.dwFlags = STARTF_USESTDHANDLES;
    startup.hStdInput = stdinRead;
    startup.hStdOutput = stdoutWrite;
    startup.hStdError = stderrWrite;
    PROCESS_INFORMATION info{};
    std::wstring commandLine = L"\"" + executable.wstring() + L"\" " + arguments;
    const BOOL ok = ::CreateProcessW(executable.c_str(), commandLine.data(), nullptr, nullptr,
                                     TRUE, CREATE_NO_WINDOW, nullptr, nullptr, &startup, &info);
    ::CloseHandle(stdinRead);
    ::CloseHandle(stdoutWrite);
    ::CloseHandle(stderrWrite);
    if (ok == FALSE) {
        ::CloseHandle(stdinWrite);
        ::CloseHandle(stdoutRead);
        ::CloseHandle(stderrRead);
        if (error != nullptr) *error = "CreateProcessW failed";
        return false;
    }
    ::CloseHandle(info.hThread);
    child->process = info.hProcess;
    child->stdinWrite = stdinWrite;
    child->stdoutRead = stdoutRead;
    child->stderrRead = stderrRead;
    return true;
}

// v1.4.4 (LIVE-R13-10): waits for a spawned `--acp-attach` child. On timeout the
// child is terminated first, so a failing run can never leave a hung GUI process
// (nor a modal window) behind, and its stderr is surfaced for diagnosis.
bool WaitForAttachChildExit(ChildProcess& child, DWORD timeoutMs) {
    const DWORD wait = ::WaitForSingleObject(child.process, timeoutMs);
    if (wait == WAIT_OBJECT_0) return true;
    const std::string stderrText = child.readStderrAvailable();
    ::TerminateProcess(child.process, 1);
    ::WaitForSingleObject(child.process, 5000);
    INFO("--acp-attach child did not exit within " << timeoutMs
         << " ms (wait=" << wait << "); stderr: " << stderrText);
    return false;
}

// ---------------------------------------------------------------- pure helpers

TEST_CASE("live-agent token is 256-bit CSPRNG hex", "[acp][live][v143]") {
    std::string error;
    const std::string first = LiveAgentBridge::GenerateSessionToken(&error);
    REQUIRE(error.empty());
    REQUIRE(first.size() == kLiveAgentTokenHexChars);
    REQUIRE(first.size() == 64);
    for (const char ch : first) {
        CHECK(((ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f')));
    }
    const std::string second = LiveAgentBridge::GenerateSessionToken(&error);
    REQUIRE(second.size() == 64);
    CHECK(first != second);  // 256 random bits: collision is cryptographically negligible
}

TEST_CASE("live-agent manifest JSON round-trips and is written atomically", "[acp][live][v143]") {
    const fs::path base = ScratchRoot("npide-live-manifest");
    std::error_code ec;
    fs::create_directories(base, ec);
    LiveAgentManifest manifest;
    manifest.pid = static_cast<std::uint32_t>(::GetCurrentProcessId());
    manifest.pipeName = "\\\\.\\pipe\\NotePadLiteIDE-Agent-v1-" + std::to_string(manifest.pid);
    manifest.token = LiveAgentBridge::GenerateSessionToken();
    manifest.workspaceRoot = PathToUtf8(base);
    manifest.capabilities = {"liveEditorOps", "supportsBackgroundEdit", "expectedRevisionGuard"};
    manifest.startedAt = LiveAgentBridge::UtcNowIso8601();
    REQUIRE(manifest.startedAt.size() == 20);

    const Json encoded = LiveAgentBridge::ManifestToJson(manifest);
    CHECK(encoded["pid"].get<std::uint32_t>() == manifest.pid);
    CHECK(encoded["protocolVersion"].get<int>() == kLiveAgentProtocolVersion);
    std::string parseError;
    const std::optional<LiveAgentManifest> decoded =
        LiveAgentBridge::ManifestFromJson(encoded, &parseError);
    REQUIRE(decoded.has_value());
    CHECK(decoded->pid == manifest.pid);
    CHECK(decoded->pipeName == manifest.pipeName);
    CHECK(decoded->token == manifest.token);
    CHECK(decoded->workspaceRoot == manifest.workspaceRoot);
    CHECK(decoded->protocolVersion == kLiveAgentProtocolVersion);
    CHECK(decoded->capabilities == manifest.capabilities);

    const fs::path target = base / "live-agent-manifest.json";
    std::string writeError;
    REQUIRE(LiveAgentBridge::WriteManifestAtomically(target, encoded, &writeError));
    REQUIRE(fs::exists(target));
    const std::optional<LiveAgentManifest> fromDisk =
        LiveAgentBridge::ReadManifestFile(target, &parseError);
    REQUIRE(fromDisk.has_value());
    CHECK(fromDisk->token == manifest.token);

    // Second write must atomically replace (no stray temp files left behind).
    manifest.pipeName = "\\\\.\\pipe\\replaced";
    REQUIRE(LiveAgentBridge::WriteManifestAtomically(
        target, LiveAgentBridge::ManifestToJson(manifest), &writeError));
    const std::optional<LiveAgentManifest> replaced =
        LiveAgentBridge::ReadManifestFile(target, &parseError);
    REQUIRE(replaced.has_value());
    CHECK(replaced->pipeName == "\\\\.\\pipe\\replaced");
    std::size_t strayTemp = 0;
    for (const fs::directory_entry& entry : fs::directory_iterator(base)) {
        if (entry.path().extension() == ".tmp") ++strayTemp;
    }
    CHECK(strayTemp == 0);
    fs::remove_all(base, ec);
}

TEST_CASE("dead-PID live-agent manifests are cleaned up", "[acp][live][v143]") {
    const fs::path base = ScratchRoot("npide-live-cleanup");
    std::error_code ec;
    fs::create_directories(base, ec);
    LiveAgentManifest dead;
    dead.pid = 0xFFFFFFF0u;  // not a valid Win32 process id -> definitely dead
    dead.pipeName = "\\\\.\\pipe\\dead";
    dead.token = LiveAgentBridge::GenerateSessionToken();
    dead.workspaceRoot = PathToUtf8(base);
    LiveAgentManifest alive;
    alive.pid = static_cast<std::uint32_t>(::GetCurrentProcessId());
    alive.pipeName = "\\\\.\\pipe\\alive";
    alive.token = LiveAgentBridge::GenerateSessionToken();
    alive.workspaceRoot = PathToUtf8(base);
    std::string error;
    const fs::path deadPath = base / "live-agent-4294967280.json";
    const fs::path alivePath =
        base / ("live-agent-" + std::to_string(alive.pid) + ".json");
    const fs::path latestPath = base / "live-agent.json";
    REQUIRE(LiveAgentBridge::WriteManifestAtomically(
        deadPath, LiveAgentBridge::ManifestToJson(dead), &error));
    REQUIRE(LiveAgentBridge::WriteManifestAtomically(
        alivePath, LiveAgentBridge::ManifestToJson(alive), &error));
    REQUIRE(LiveAgentBridge::WriteManifestAtomically(
        latestPath, LiveAgentBridge::ManifestToJson(dead), &error));

    CHECK_FALSE(LiveAgentBridge::IsProcessAlive(dead.pid));
    CHECK(LiveAgentBridge::IsProcessAlive(alive.pid));
    CHECK(LiveAgentBridge::CleanupDeadManifests(base) == 2);  // dead pid file + stale latest
    CHECK_FALSE(fs::exists(deadPath));
    CHECK_FALSE(fs::exists(latestPath));
    CHECK(fs::exists(alivePath));
    fs::remove_all(base, ec);
}

TEST_CASE("live-agent line slices are 0-based inclusive", "[acp][live][v143]") {
    const std::string text = "one\ntwo\nthree\nfour";
    CHECK(LiveAgentBridge::SliceLines(text, 0, 0) == "one\n");
    CHECK(LiveAgentBridge::SliceLines(text, 1, 1) == "two\n");
    CHECK(LiveAgentBridge::SliceLines(text, 1, 2) == "two\nthree\n");
    CHECK(LiveAgentBridge::SliceLines(text, 3, 3) == "four");
    CHECK(LiveAgentBridge::SliceLines(text, 2, 10) == "three\nfour");
    CHECK(LiveAgentBridge::SliceLines(text, 5, 5).empty());
    CHECK(LiveAgentBridge::SliceLines("single", 0, 0) == "single");
    CHECK(LiveAgentBridge::SliceLines("", 0, 0).empty());
}

TEST_CASE("revision-conflict host errors map to -32010", "[acp][live][v143]") {
    CHECK(LiveAgentBridge::IsRevisionConflictError("revision conflict: expected 1 got 2"));
    CHECK(LiveAgentBridge::IsRevisionConflictError("REVISION CONFLICT"));
    CHECK_FALSE(LiveAgentBridge::IsRevisionConflictError("file does not exist"));
}

// ---------------------------------------------------------------- live bridge

TEST_CASE("live-agent bridge is fail-closed before Start", "[acp][live][v143]") {
    BridgeFixture fixture;
    CHECK_FALSE(fixture.bridge().IsRunning());
    CHECK(fixture.bridge().PipeName().empty());
    // No listener and no manifest exists until the host opts in.
    HANDLE pipe = ::CreateFileW(fixture.pipeFullName().c_str(), GENERIC_READ | GENERIC_WRITE, 0,
                                nullptr, OPEN_EXISTING, 0, nullptr);
    CHECK(pipe == INVALID_HANDLE_VALUE);
    if (pipe != INVALID_HANDLE_VALUE) ::CloseHandle(pipe);
    CHECK_FALSE(fs::exists(fixture.manifestPath()));
    CHECK_FALSE(fs::exists(fixture.latestManifestPath()));
    const std::optional<LiveAgentConnectionStatus> status = LiveAgentBridge::CurrentStatus();
    if (status.has_value()) CHECK(status->pipeName != fixture.options().pipeName);
}

TEST_CASE("live-agent bridge Start publishes manifests, Stop removes them",
          "[acp][live][v143]") {
    BridgeFixture fixture;
    std::string error;
    REQUIRE(fixture.start(&error));
    INFO("start error: " << error);
    REQUIRE(fixture.bridge().IsRunning());
    CHECK(fixture.bridge().PipeName().find("\\\\.\\pipe\\") == 0);
    CHECK(fixture.bridge().SessionToken().size() == kLiveAgentTokenHexChars);
    CHECK(fixture.bridge().SessionTokenPrefix(8) ==
          fixture.bridge().SessionToken().substr(0, 8));

    // Both manifests exist with the protocol fields RAC-99 requires.
    REQUIRE(fs::exists(fixture.manifestPath()));
    REQUIRE(fs::exists(fixture.latestManifestPath()));
    std::string parseError;
    const std::optional<LiveAgentManifest> manifest =
        LiveAgentBridge::ReadManifestFile(fixture.manifestPath(), &parseError);
    REQUIRE(manifest.has_value());
    CHECK(manifest->pid == static_cast<std::uint32_t>(::GetCurrentProcessId()));
    CHECK(manifest->protocolVersion == kLiveAgentProtocolVersion);
    CHECK(manifest->token.size() == kLiveAgentTokenHexChars);
    CHECK(manifest->token == fixture.bridge().SessionToken());
    CHECK(manifest->pipeName == fixture.bridge().PipeName());
    CHECK_FALSE(manifest->workspaceRoot.empty());
    CHECK(std::find(manifest->capabilities.begin(), manifest->capabilities.end(),
                    "liveEditorOps") != manifest->capabilities.end());
    CHECK(std::find(manifest->capabilities.begin(), manifest->capabilities.end(),
                    "expectedRevisionGuard") != manifest->capabilities.end());
    const std::optional<LiveAgentManifest> latest =
        LiveAgentBridge::ReadManifestFile(fixture.latestManifestPath(), &parseError);
    REQUIRE(latest.has_value());
    CHECK(latest->pid == manifest->pid);

    const std::optional<LiveAgentConnectionStatus> status = LiveAgentBridge::CurrentStatus();
    REQUIRE(status.has_value());
    CHECK(status->running);
    CHECK(status->pid == manifest->pid);
    CHECK(status->tokenPrefix == manifest->token.substr(0, 8));
    CHECK(status->tokenPrefix.size() == 8);

    fixture.bridge().Stop();
    CHECK_FALSE(fixture.bridge().IsRunning());
    CHECK_FALSE(fs::exists(fixture.manifestPath()));
    CHECK_FALSE(fs::exists(fixture.latestManifestPath()));
    const std::optional<LiveAgentConnectionStatus> afterStop = LiveAgentBridge::CurrentStatus();
    if (afterStop.has_value()) CHECK_FALSE(afterStop->tokenPrefix == status->tokenPrefix);
}

TEST_CASE("live-agent bridge cleans stale dead-PID manifests on Start", "[acp][live][v143]") {
    BridgeFixture fixture;
    LiveAgentManifest stale;
    stale.pid = 0xFFFFFFF0u;
    stale.pipeName = "\\\\.\\pipe\\stale";
    stale.token = LiveAgentBridge::GenerateSessionToken();
    stale.workspaceRoot = PathToUtf8(fixture.workspace());
    std::string error;
    const fs::path stalePath = fixture.runDir() / "live-agent-4294967280.json";
    REQUIRE(LiveAgentBridge::WriteManifestAtomically(
        stalePath, LiveAgentBridge::ManifestToJson(stale), &error));
    REQUIRE(fixture.start(&error));
    INFO("start error: " << error);
    CHECK_FALSE(fs::exists(stalePath));
    CHECK(fs::exists(fixture.manifestPath()));
}

TEST_CASE("live-agent token gate rejects wrong tokens and un-initialized sessions",
          "[acp][live][v143]") {
    BridgeFixture fixture;
    std::string error;
    REQUIRE(fixture.start(&error));
    PipeClient client = fixture.connect();
    REQUIRE(client.valid());

    // Un-initialized business method -> -32001.
    Json response = SendExpectResponse(client, Request(1, "ide/status"));
    CHECK(ErrorCodeOf(response) == kWorkspaceViolation);  // -32001

    // Wrong token -> -32001, session stays un-initialized.
    response = SendExpectResponse(client, Request(2, "initialize", Json{{"token", "deadbeef"}}));
    CHECK(ErrorCodeOf(response) == kWorkspaceViolation);
    response = SendExpectResponse(client, Request(3, "editor/open", Json{{"path", "src/main.cpp"}}));
    CHECK(ErrorCodeOf(response) == kWorkspaceViolation);

    // Missing token -> -32001 as well (fail closed, never -32602 leakage).
    response = SendExpectResponse(client, Request(4, "initialize"));
    CHECK(ErrorCodeOf(response) == kWorkspaceViolation);

    // Correct token -> capabilities.
    const std::optional<Json> initialized = Initialize(client, fixture.bridge().SessionToken());
    REQUIRE(initialized.has_value());
    CHECK((*initialized)["protocolVersion"].get<int>() == kLiveAgentProtocolVersion);
    REQUIRE((*initialized)["capabilities"].is_object());
    CHECK((*initialized)["capabilities"]["liveEditorOps"].get<bool>());
    CHECK((*initialized)["capabilities"]["supportsBackgroundEdit"].get<bool>());
    CHECK((*initialized)["capabilities"]["expectedRevisionGuard"].get<bool>());
    CHECK((*initialized)["pid"].get<std::uint32_t>() ==
          static_cast<std::uint32_t>(::GetCurrentProcessId()));

    response = SendExpectResponse(client, Request(5, "ide/status"));
    const Json status = ResultOf(response);
    CHECK(status["pid"].get<std::uint32_t>() == static_cast<std::uint32_t>(::GetCurrentProcessId()));
    CHECK(status["workspaceRoot"].is_string());

    // Repeated initialize with the correct token is idempotent.
    const std::optional<Json> again = Initialize(client, fixture.bridge().SessionToken());
    CHECK(again.has_value());
}

TEST_CASE("live-agent editing protocol applies a single-undo batch and guards revisions",
          "[acp][live][v143]") {
    BridgeFixture fixture;
    std::string error;
    REQUIRE(fixture.start(&error));
    PipeClient client = fixture.connect();
    REQUIRE(client.valid());
    REQUIRE(Initialize(client, fixture.bridge().SessionToken()).has_value());

    // editor/open defaults to no focus steal.
    Json response = SendExpectResponse(
        client, Request(10, "editor/open", Json{{"path", "src/main.cpp"}}));
    Json result = ResultOf(response);
    CHECK(result["revision"].get<std::int64_t>() == 0);
    CHECK_FALSE(fixture.host().lastFocusTab);
    CHECK_FALSE(fixture.host().lastActivateWindow);

    // editor/read (full + line window).
    response = SendExpectResponse(client, Request(11, "editor/read", Json{{"path", "src/main.cpp"}}));
    result = ResultOf(response);
    CHECK(result["revision"].get<std::int64_t>() == 0);
    CHECK(result["text"].get<std::string>() == "int main() {\n    return 0;\n}\n");
    response = SendExpectResponse(
        client, Request(12, "editor/read",
                        Json{{"path", "src/main.cpp"}, {"startLine", 0}, {"endLine", 0}}));
    result = ResultOf(response);
    CHECK(result["text"].get<std::string>() == "int main() {\n");

    // Two hunks in ONE request -> ONE undo transaction.
    Json edits = Json::array();
    edits.push_back(Json{{"startLine", 0},
                         {"startColumn", 0},
                         {"endLine", 0},
                         {"endColumn", 3},
                         {"newText", "void"}});
    edits.push_back(Json{{"startLine", 1},
                         {"startColumn", 11},
                         {"endLine", 1},
                         {"endColumn", 12},
                         {"newText", "42"}});
    response = SendExpectResponse(
        client, Request(13, "editor/applyEdits",
                        Json{{"path", "src/main.cpp"}, {"expectedRevision", 0}, {"edits", edits}}));
    result = ResultOf(response);
    CHECK(result["newRevision"].get<std::int64_t>() == 1);
    CHECK(result["dirty"].get<bool>());
    CHECK(fixture.host().undoTransactions == 1);
    // v1.4.5 (LIVE-R14-05 / BR-113 / RAC-110-⑤): the bridge no longer publishes
    // a second status hint that would overwrite the GUI host's own
    // "外部 Agent 已编辑 …（可 Ctrl+Z 单步撤销）" agent hint. The hint is owned by
    // the host applyEdits() path (asserted by tests/ui/ui_lifecycle_queue_test).
    CHECK(fixture.host().hints.empty());

    response = SendExpectResponse(client, Request(14, "editor/read", Json{{"path", "src/main.cpp"}}));
    result = ResultOf(response);
    CHECK(result["revision"].get<std::int64_t>() == 1);
    CHECK(result["text"].get<std::string>() == "void main() {\n    return 42;\n}\n");

    // Stale expectedRevision -> -32010 and the buffer is untouched.
    response = SendExpectResponse(
        client, Request(15, "editor/applyEdits",
                        Json{{"path", "src/main.cpp"},
                             {"expectedRevision", 0},
                             {"edits", edits}}));
    CHECK(ErrorCodeOf(response) == kLiveAgentRevisionConflict);  // -32010
    CHECK(fixture.host().undoTransactions == 1);
    CHECK(fixture.host().revisionConflicts == 1);
    response = SendExpectResponse(client, Request(16, "editor/read", Json{{"path", "src/main.cpp"}}));
    CHECK(ResultOf(response)["text"].get<std::string>() == "void main() {\n    return 42;\n}\n");

    // force:true overwrites without a revision check -> revision 2.
    response = SendExpectResponse(
        client, Request(17, "editor/applyEdits",
                        Json{{"path", "src/main.cpp"},
                             {"force", true},
                             {"edits", Json::array({Json{{"startLine", 0},
                                                        {"startColumn", 0},
                                                        {"endLine", 0},
                                                        {"endColumn", 4},
                                                        {"newText", "int"}}})}}));
    CHECK(ResultOf(response)["newRevision"].get<std::int64_t>() == 2);

    // editor/save -> dirty false; editor/close without force is refused on a
    // dirty buffer, with force succeeds.
    response = SendExpectResponse(client, Request(18, "editor/save", Json{{"path", "src/main.cpp"}}));
    result = ResultOf(response);
    CHECK(result["saved"].get<bool>());
    CHECK(result["dirty"].get<bool>() == false);
    CHECK(fixture.host().saveCalls == 1);
    CHECK(ReadTextFile(fixture.workspace() / "src" / "main.cpp").find("int main()") !=
          std::string::npos);

    response = SendExpectResponse(client, Request(19, "editor/close", Json{{"path", "src/main.cpp"}}));
    CHECK(ResultOf(response)["closed"].get<bool>());
    CHECK(fixture.host().closeCalls == 1);
}

TEST_CASE("live-agent dirty close requires force", "[acp][live][v143]") {
    BridgeFixture fixture;
    std::string error;
    REQUIRE(fixture.start(&error));
    PipeClient client = fixture.connect();
    REQUIRE(client.valid());
    REQUIRE(Initialize(client, fixture.bridge().SessionToken()).has_value());
    SendExpectResponse(client, Request(20, "editor/open", Json{{"path", "src/main.cpp"}}));
    SendExpectResponse(client, Request(21, "fs/write_text_file",
                                       Json{{"path", "src/main.cpp"}, {"content", "dirty\n"}}));
    // fs/write goes through the live buffer -> the tab is dirty.
    Json response =
        SendExpectResponse(client, Request(22, "editor/close", Json{{"path", "src/main.cpp"}}));
    CHECK(ErrorCodeOf(response) == kPermissionDenied);  // -32000 dirty refusal
    CHECK(fixture.host().closeCalls == 0);
    response = SendExpectResponse(
        client, Request(23, "editor/close", Json{{"path", "src/main.cpp"}, {"force", true}}));
    CHECK(ResultOf(response)["closed"].get<bool>());
    CHECK(fixture.host().closeCalls == 1);
}

TEST_CASE("live-agent fs methods prefer the live dirty buffer", "[acp][live][v143]") {
    BridgeFixture fixture;
    std::string error;
    REQUIRE(fixture.start(&error));
    PipeClient client = fixture.connect();
    REQUIRE(client.valid());
    REQUIRE(Initialize(client, fixture.bridge().SessionToken()).has_value());

    // fs/write_text_file is a whole-document single-undo replacement.
    Json response = SendExpectResponse(
        client, Request(30, "fs/write_text_file",
                        Json{{"path", "src/main.cpp"}, {"content", "int x = 1;\n"}}));
    const Json written = ResultOf(response);
    CHECK(written["dirty"].get<bool>());
    CHECK(written["revision"].get<std::int64_t>() == 1);
    CHECK(fixture.host().undoTransactions == 1);

    // fs/read_text_file returns the live buffer, not the old disk bytes.
    response = SendExpectResponse(client, Request(31, "fs/read_text_file",
                                                  Json{{"path", "src/main.cpp"}}));
    CHECK(ResultOf(response)["content"].get<std::string>() == "int x = 1;\n");
    CHECK(ResultOf(response)["revision"].get<std::int64_t>() == 1);

    // ACP 1-based line window still works on the live buffer.
    response = SendExpectResponse(
        client, Request(32, "fs/read_text_file", Json{{"path", "src/main.cpp"}, {"line", 1}}));
    CHECK(ResultOf(response)["content"].get<std::string>() == "int x = 1;\n");

    // Oversized fs/write payload -> -32002 without touching the buffer.
    response = SendExpectResponse(
        client, Request(33, "fs/write_text_file",
                        Json{{"path", "src/main.cpp"},
                             {"content", std::string(npide::limits::kAcpMaxFileBytes + 1, 'x')}}));
    CHECK(ErrorCodeOf(response) == kLimitExceeded);
}

TEST_CASE("live-agent rejects workspace escapes, sensitive paths and device names",
          "[acp][live][v143]") {
    BridgeFixture fixture;
    std::string error;
    REQUIRE(fixture.start(&error));
    PipeClient client = fixture.connect();
    REQUIRE(client.valid());
    REQUIRE(Initialize(client, fixture.bridge().SessionToken()).has_value());

    const std::vector<std::string> rejected = {
        "../outside.txt",
        "..\\outside.txt",
        ".ssh/id_rsa",
        ".gnupg/private.key",
        ".aws/credentials",
        ".env",
        "CON",
        "nul.txt",
        PathToUtf8(fixture.base() / "outside.txt"),
    };
    int id = 40;
    for (const std::string& path : rejected) {
        Json request = Request(id++, "editor/open", Json{{"path", path}});
        Json response = SendExpectResponse(client, request);
        INFO("path: " << path << " response: " << response.dump());
        CHECK(ErrorCodeOf(response) == kWorkspaceViolation);  // -32001
        request = Request(id++, "fs/read_text_file", Json{{"path", path}});
        response = SendExpectResponse(client, request);
        CHECK(ErrorCodeOf(response) == kWorkspaceViolation);
        request = Request(id++, "fs/write_text_file", Json{{"path", path}, {"content", "x"}});
        response = SendExpectResponse(client, request);
        CHECK(ErrorCodeOf(response) == kWorkspaceViolation);
        request = Request(id++, "editor/save", Json{{"path", path}});
        response = SendExpectResponse(client, request);
        CHECK(ErrorCodeOf(response) == kWorkspaceViolation);
        request = Request(id++, "editor/close", Json{{"path", path}});
        response = SendExpectResponse(client, request);
        CHECK(ErrorCodeOf(response) == kWorkspaceViolation);
    }
    CHECK(fixture.host().openCalls == 0);  // the host was never reached

    // A legitimate workspace file still works after all the rejections.
    const Json response = SendExpectResponse(
        client, Request(200, "editor/open", Json{{"path", "src/main.cpp"}}));
    CHECK(ResultOf(response)["revision"].get<std::int64_t>() == 0);
}

TEST_CASE("live-agent 4 MiB frame cap answers -32002 and keeps the connection usable",
          "[acp][live][v143]") {
    BridgeFixture fixture;
    std::string error;
    REQUIRE(fixture.start(&error));
    PipeClient client = fixture.connect();
    REQUIRE(client.valid());
    REQUIRE(Initialize(client, fixture.bridge().SessionToken()).has_value());

    // A complete NDJSON line above the 4 MiB protocol cap: answered once with
    // -32002, the rest of the line is discarded up to its newline.
    std::string oversized = "{\"jsonrpc\":\"2.0\",\"id\":999,\"method\":\"";
    oversized.append(npide::limits::kAcpMaxLineBytes + 4096, 'a');
    oversized += "\"}";
    REQUIRE(client.sendLine(oversized));
    const std::optional<Json> rejection = client.readMessage(30000);
    REQUIRE(rejection.has_value());
    CHECK(ErrorCodeOf(*rejection) == kLimitExceeded);  // -32002

    // The transport recovered: the very next valid frame is answered.
    const Json response = SendExpectResponse(client, Request(300, "ide/status"));
    CHECK(response.contains("result"));
}

TEST_CASE("live-agent serves eight overlapped connections concurrently", "[acp][live][v143]") {
    BridgeFixture fixture;
    std::string error;
    REQUIRE(fixture.start(&error));
    constexpr int kClients = 8;
    std::atomic<int> connected{0};
    std::atomic<int> succeeded{0};
    std::mutex errorMutex;
    std::string firstError;
    std::vector<std::thread> threads;
    threads.reserve(kClients);
    for (int index = 0; index < kClients; ++index) {
        threads.emplace_back([&, index]() {
            PipeClient client(fixture.pipeFullName());
            if (!client.valid()) {
                std::lock_guard<std::mutex> lock(errorMutex);
                if (firstError.empty()) firstError = "client " + std::to_string(index) + " connect failed";
                return;
            }
            ++connected;
            const std::optional<Json> initialized = Initialize(client, fixture.bridge().SessionToken());
            if (!initialized.has_value()) {
                std::lock_guard<std::mutex> lock(errorMutex);
                if (firstError.empty()) firstError = "client " + std::to_string(index) + " initialize failed";
                return;
            }
            const std::optional<Json> status =
                client.call(Request(400 + index, "ide/status"));
            if (!status.has_value() || !status->contains("result")) {
                std::lock_guard<std::mutex> lock(errorMutex);
                if (firstError.empty()) firstError = "client " + std::to_string(index) + " status failed";
                return;
            }
            ++succeeded;
        });
    }
    for (std::thread& thread : threads) thread.join();
    INFO("connected=" << connected.load() << " succeeded=" << succeeded.load()
                      << " firstError=" << firstError);
    CHECK(connected.load() == kClients);
    CHECK(succeeded.load() == kClients);
}

TEST_CASE("live-agent methods report method-not-found and keep the session", "[acp][live][v143]") {
    BridgeFixture fixture;
    std::string error;
    REQUIRE(fixture.start(&error));
    PipeClient client = fixture.connect();
    REQUIRE(client.valid());
    REQUIRE(Initialize(client, fixture.bridge().SessionToken()).has_value());
    Json response = SendExpectResponse(client, Request(500, "workspace/launchMissiles"));
    CHECK(ErrorCodeOf(response) == kMethodNotFound);
    response = SendExpectResponse(client, Request(501, "ide/status"));
    CHECK(response.contains("result"));
}

// ---------------------------------------------------------------- attach E2E

TEST_CASE("NotePadLiteIDE --acp-attach bridges stdio into the live pipe",
          "[acp][live][attach][v143]") {
    const fs::path guiExe = FindGuiExecutable();
    if (guiExe.empty()) {
        SKIP("NotePadLiteIDE.exe has not been built (no GUI exe found near npide_test_acp.exe)");
    }
    // The child resolves <exeDir>/userdata/run with --portable. Compute the exact
    // same directory the child will use so both processes agree on the manifest.
    std::string fallbackReason;
    const npide::AppPaths childPaths =
        npide::AppPaths::resolveWithFallback(guiExe.parent_path(), &fallbackReason, true);
    const fs::path runDir = childPaths.baseDir / L"run";
    std::error_code ec;
    fs::create_directories(runDir, ec);

    const fs::path base = ScratchRoot("npide-live-attach");
    fs::create_directories(base / "workspace" / "src", ec);
    WriteTextFile(base / "workspace" / "src" / "attach.cpp", "int attach() { return 0; }\n");
    FakeHost host(base / "workspace");
    LiveAgentBridgeOptions options;
    options.manifestDirectory = runDir;
    options.workspaceRoot = PathToUtf8(base / "workspace");
    options.pipeName = UniquePipeStem();
    LiveAgentBridge bridge(host, options);
    std::string error;
    REQUIRE(bridge.Start(&error));
    INFO("bridge start error: " << error);
    const std::uint32_t targetPid = static_cast<std::uint32_t>(::GetCurrentProcessId());

    ChildProcess child;
    const std::wstring arguments = L"--acp-attach --portable --pid " +
                                   std::to_wstring(targetPid);
    std::string spawnError;
    REQUIRE(SpawnChild(guiExe, arguments, &child, &spawnError));
    INFO("spawn error: " << spawnError);
    auto callChild = [&](const Json& request) -> std::optional<Json> {
        if (!child.writeStdin(encodeFrame(request))) return std::nullopt;
        const std::optional<std::string> line = child.readStdoutLine(15000);
        if (!line.has_value()) return std::nullopt;
        try {
            return Json::parse(*line);
        } catch (...) {
            return std::nullopt;
        }
    };
    const std::optional<Json> initialized =
        callChild(Request(600, "initialize", Json{{"token", bridge.SessionToken()}}));
    if (!initialized.has_value()) {
        INFO("child stderr: " << child.readStderrAvailable());
        FAIL("--acp-attach child did not answer initialize");
    }
    CHECK(initialized->contains("result"));
    CHECK((*initialized)["result"]["protocolVersion"].get<int>() == kLiveAgentProtocolVersion);

    // Live edit through the attach bridge: open -> read -> apply -> save.
    std::optional<Json> response =
        callChild(Request(601, "editor/open", Json{{"path", "src/attach.cpp"}}));
    REQUIRE(response.has_value());
    CHECK((*response)["result"]["revision"].get<std::int64_t>() == 0);
    response = callChild(Request(602, "editor/read", Json{{"path", "src/attach.cpp"}}));
    REQUIRE(response.has_value());
    CHECK((*response)["result"]["text"].get<std::string>() ==
          "int attach() { return 0; }\n");
    response = callChild(Request(603, "editor/applyEdits",
                                Json{{"path", "src/attach.cpp"},
                                     {"expectedRevision", 0},
                                     {"edits", Json::array({Json{{"startLine", 0},
                                                                {"startColumn", 22},
                                                                {"endLine", 0},
                                                                {"endColumn", 23},
                                                                {"newText", "7"}}})}}));
    REQUIRE(response.has_value());
    INFO("apply response: " << response->dump());
    CHECK((*response)["result"]["newRevision"].get<std::int64_t>() == 1);
    response = callChild(Request(604, "editor/read", Json{{"path", "src/attach.cpp"}}));
    REQUIRE(response.has_value());
    CHECK((*response)["result"]["text"].get<std::string>().find("return 7") !=
          std::string::npos);
    response = callChild(Request(605, "editor/save", Json{{"path", "src/attach.cpp"}}));
    REQUIRE(response.has_value());
    CHECK((*response)["result"]["saved"].get<bool>());
    response = callChild(Request(606, "editor/close",
                                Json{{"path", "src/attach.cpp"}, {"force", true}}));
    REQUIRE(response.has_value());
    CHECK((*response)["result"]["closed"].get<bool>());

    // Closing stdin ends the bridge cleanly (exit code 0) and removes nothing
    // owned by the live bridge (the GUI still runs).
    ::CloseHandle(child.stdinWrite);
    child.stdinWrite = nullptr;
    const DWORD wait = ::WaitForSingleObject(child.process, 20000);
    if (wait != WAIT_OBJECT_0) {
        INFO("child stderr: " << child.readStderrAvailable());
        FAIL("--acp-attach child did not exit after stdin EOF");
    }
    DWORD exitCode = 1;
    REQUIRE(::GetExitCodeProcess(child.process, &exitCode) != FALSE);
    INFO("child stderr: " << child.readStderrAvailable());
    CHECK(exitCode == 0);
    CHECK(bridge.IsRunning());
    bridge.Stop();
    CHECK_FALSE(fs::exists(runDir / ("live-agent-" + std::to_string(targetPid) + ".json")));
    fs::remove_all(base, ec);
}

// ---------------------------------------------------------------- v1.4.4 r13
// (十三次审查 LIVE-R13-04/07/09/10/11; SR-33/34/35; RAC-102/103/104)

TEST_CASE("live-agent r13 limits keep the 30 s production default", "[acp][live][r13]") {
    CHECK(LiveAgentBridgeOptions{}.requestTimeoutMs == npide::limits::kAcpRequestTimeoutMs);
    CHECK(LiveAgentBridgeOptions{}.requestTimeoutMs == 30'000u);
    // The request-frame cap and the response cap are independent constants.
    CHECK(kLiveAgentMaxRequestFrameBytes == npide::limits::kAcpMaxLineBytes);
    CHECK(kLiveAgentMaxResponseBytes == npide::limits::kAcpMaxLineBytes);
    CHECK(kLiveAgentMaxRequestFrameBytes == 4u * 1024u * 1024u);
}

TEST_CASE("live-agent timed-out GUI task is abandoned and the late task is dropped",
          "[acp][live][r13]") {
    BridgeFixture fixture;
    fixture.optionsMutable().requestTimeoutMs = 250;  // inject a short timeout
    std::string error;
    REQUIRE(fixture.start(&error));
    INFO("start error: " << error);
    PipeClient client = fixture.connect();
    REQUIRE(client.valid());
    REQUIRE(Initialize(client, fixture.bridge().SessionToken()).has_value());

    // Freeze the "UI thread": the bridge task is queued but never runs.
    fixture.host().setDeferTasks(true);
    const auto started = std::chrono::steady_clock::now();
    Json response =
        SendExpectResponse(client, Request(700, "editor/open", Json{{"path", "src/main.cpp"}}));
    const auto elapsed = std::chrono::steady_clock::now() - started;
    CHECK(ErrorCodeOf(response) == kInternalError);  // -32603 "GUI did not answer"
    CHECK(response["error"]["message"].get<std::string>().find("did not answer") !=
          std::string::npos);
    CHECK(elapsed < std::chrono::seconds(10));  // the injected 250 ms, not the 30 s default
    CHECK(fixture.host().openCalls == 0);
    CHECK(fixture.host().pendingDeferredTasks() == 1);

    // The worker stack frame is long gone; now the frozen UI finally pumps the
    // queued task. It must observe `abandoned` and drop the call - no crash, no
    // host call, no access to freed stack memory.
    CHECK(fixture.host().runDeferredTasks() == 1);
    CHECK(fixture.host().openCalls == 0);
    CHECK(fixture.host().hints.empty());

    // The connection survived the abandoned request.
    fixture.host().setDeferTasks(false);
    response = SendExpectResponse(client, Request(701, "ide/status"));
    CHECK(response.contains("result"));
}

TEST_CASE("live-agent timed-out status JSON task owns its result on the heap", "[acp][live][r13]") {
    BridgeFixture fixture;
    fixture.optionsMutable().requestTimeoutMs = 250;
    std::string error;
    REQUIRE(fixture.start(&error));
    PipeClient client = fixture.connect();
    REQUIRE(client.valid());
    REQUIRE(Initialize(client, fixture.bridge().SessionToken()).has_value());

    fixture.host().setDeferTasks(true);
    const Json response = SendExpectResponse(client, Request(702, "ide/status"));
    CHECK(ErrorCodeOf(response) == kInternalError);
    // RunHostJsonTask used to write the result through `[&produced]`; the late
    // task must now discard it via the shared abandoned flag.
    CHECK(fixture.host().runDeferredTasks() == 1);
    CHECK(fixture.host().statusCalls == 0);

    fixture.host().setDeferTasks(false);
    const Json after = SendExpectResponse(client, Request(703, "ide/status"));
    CHECK(after.contains("result"));
    CHECK(fixture.host().statusCalls == 1);
}

TEST_CASE("live-agent Stop abandons queued GUI tasks before the worker exits",
          "[acp][live][r13]") {
    BridgeFixture fixture;
    fixture.optionsMutable().requestTimeoutMs = 30'000;
    std::string error;
    REQUIRE(fixture.start(&error));
    PipeClient client = fixture.connect();
    REQUIRE(client.valid());
    REQUIRE(Initialize(client, fixture.bridge().SessionToken()).has_value());

    fixture.host().setDeferTasks(true);
    REQUIRE(client.send(Request(710, "editor/open", Json{{"path", "src/main.cpp"}})));
    // Give the connection worker time to post the GUI task and start waiting.
    ::Sleep(150);
    fixture.bridge().Stop();  // joins the worker; the queued task is abandoned
    CHECK_FALSE(fixture.bridge().IsRunning());
    CHECK(fixture.host().pendingDeferredTasks() == 1);
    CHECK(fixture.host().runDeferredTasks() == 1);
    CHECK(fixture.host().openCalls == 0);

    // Stop() is idempotent and never touches the host or a freed frame.
    fixture.bridge().Stop();
    CHECK_FALSE(fixture.bridge().IsRunning());
}

TEST_CASE("live-agent over-limit response keeps the originating request id", "[acp][live][r13]") {
    BridgeFixture fixture;
    std::string error;
    REQUIRE(fixture.start(&error));
    PipeClient client = fixture.connect();
    REQUIRE(client.valid());
    REQUIRE(Initialize(client, fixture.bridge().SessionToken()).has_value());

    // A valid (small) request whose *response* is bigger than the 4 MiB cap: the
    // 5 MiB live-buffer read still fits the 8 MiB payload limit.
    const std::string big(5u * 1024u * 1024u, 'a');
    WriteTextFile(fixture.workspace() / "big.txt", big);
    const Json response =
        SendExpectResponse(client, Request(720, "editor/read", Json{{"path", "big.txt"}}));
    CHECK(ErrorCodeOf(response) == kLimitExceeded);  // -32002
    REQUIRE(response.contains("id"));
    REQUIRE(response["id"].is_number_integer());
    CHECK(response["id"].get<std::int64_t>() == 720);  // never `id: null`

    // The same connection keeps answering the rest of the batch.
    const Json after = SendExpectResponse(client, Request(721, "ide/status"));
    CHECK(after.contains("result"));
}

TEST_CASE("live-agent host payload-too-large error maps to -32002 with the request id",
          "[acp][live][r13]") {
    BridgeFixture fixture;
    std::string error;
    REQUIRE(fixture.start(&error));
    PipeClient client = fixture.connect();
    REQUIRE(client.valid());
    REQUIRE(Initialize(client, fixture.bridge().SessionToken()).has_value());

    // host-contract's LiveAgentHostWiring now rejects a >4 MiB read itself and
    // returns kPayloadTooLargeError; the bridge must answer -32002 (not -32603).
    fixture.host().failReadPayloadTooLarge_.store(true);
    Json response =
        SendExpectResponse(client, Request(722, "editor/read", Json{{"path", "src/main.cpp"}}));
    CHECK(ErrorCodeOf(response) == kLimitExceeded);
    REQUIRE(response.contains("id"));
    CHECK(response["id"].get<std::int64_t>() == 722);
    CHECK(response["error"]["message"].get<std::string>().find("4 MiB") != std::string::npos);

    fixture.host().failReadPayloadTooLarge_.store(false);
    response = SendExpectResponse(client, Request(723, "editor/read", Json{{"path", "src/main.cpp"}}));
    CHECK(response.contains("result"));
}

TEST_CASE("live-agent token comparison covers the whole size_t length width",
          "[acp][live][r13]") {
    BridgeFixture fixture;
    std::string error;
    REQUIRE(fixture.start(&error));
    PipeClient client = fixture.connect();
    REQUIRE(client.valid());

    // 64 vs 320 bytes: the old 8-bit length XOR truncated to 0 and, with the
    // correct 64-byte token followed by 256 NULs, was accepted as equal.
    std::string padded = fixture.bridge().SessionToken();
    padded.append(256, '\0');
    REQUIRE(padded.size() == 320);
    Json response = SendExpectResponse(client, Request(730, "initialize", Json{{"token", padded}}));
    CHECK(ErrorCodeOf(response) == kWorkspaceViolation);  // rejected

    // A plain wrong 64-byte token is rejected too, and the real token still works.
    response = SendExpectResponse(
        client, Request(731, "initialize", Json{{"token", std::string(64, '0')}}));
    CHECK(ErrorCodeOf(response) == kWorkspaceViolation);
    CHECK(Initialize(client, fixture.bridge().SessionToken()).has_value());
}

TEST_CASE("live-agent first pipe instance cannot be squatted", "[acp][live][r13]") {
    BridgeFixture fixture;
    // An attacker (or a stale process) already owns the exact pipe name.
    HANDLE squatter = ::CreateNamedPipeW(
        fixture.pipeFullName().c_str(),
        PIPE_ACCESS_DUPLEX | FILE_FLAG_FIRST_PIPE_INSTANCE,
        PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT, 1, 4096, 4096, 0, nullptr);
    REQUIRE(squatter != INVALID_HANDLE_VALUE);
    REQUIRE(squatter != nullptr);
    std::string error;
    // FILE_FLAG_FIRST_PIPE_INSTANCE makes Start() fail closed instead of
    // attaching our token/manifest to the squatter's server.
    CHECK_FALSE(fixture.start(&error));
    CHECK_FALSE(fixture.bridge().IsRunning());
    CHECK_FALSE(fs::exists(fixture.manifestPath()));
    ::CloseHandle(squatter);

    // Once the squatter is gone the bridge starts normally.
    CHECK(fixture.start(&error));
    CHECK(fixture.bridge().IsRunning());
}

TEST_CASE("live-agent repairs a weak run directory and keeps manifests owner-only",
          "[acp][live][r13]") {
    BridgeFixture fixture;
    std::string aclError;
    REQUIRE(MakeDirectoryWeakAcl(fixture.runDir(), &aclError));
    INFO("weak ACL error: " << aclError);
    std::string detail;
    CHECK_FALSE(AclIsProtectedOwnerOnly(fixture.runDir(), &detail));

    std::string error;
    REQUIRE(fixture.start(&error));
    INFO("start error: " << error);
    // The pre-existing inheritable `Everyone` ACL was repaired in place.
    CHECK(AclIsProtectedOwnerOnly(fixture.runDir(), &detail));
    CHECK(AclIsProtectedOwnerOnly(fixture.manifestPath(), &detail));
    CHECK(AclIsProtectedOwnerOnly(fixture.latestManifestPath(), &detail));
}

TEST_CASE("live-agent Stop deletes only its own manifests and is idempotent",
          "[acp][live][r13]") {
    BridgeFixture fixture;
    std::string error;
    REQUIRE(fixture.start(&error));
    const std::optional<LiveAgentManifest> own =
        LiveAgentBridge::ReadManifestFile(fixture.manifestPath(), &error);
    REQUIRE(own.has_value());

    // Tamper with our own manifest (same pid, foreign token) and point the
    // latest pointer at a foreign pid: Stop() must not delete either file because
    // LIVE-R13-11 requires a pid + token identity check before removal.
    LiveAgentManifest tampered = *own;
    tampered.token = LiveAgentBridge::GenerateSessionToken();
    REQUIRE(LiveAgentBridge::WriteManifestAtomically(
        fixture.manifestPath(), LiveAgentBridge::ManifestToJson(tampered), &error));
    LiveAgentManifest foreign;
    foreign.pid = 0xFFFFFFF0u;
    foreign.pipeName = "\\\\.\\pipe\\foreign";
    foreign.token = LiveAgentBridge::GenerateSessionToken();
    foreign.workspaceRoot = PathToUtf8(fixture.workspace());
    REQUIRE(LiveAgentBridge::WriteManifestAtomically(
        fixture.latestManifestPath(), LiveAgentBridge::ManifestToJson(foreign), &error));

    fixture.bridge().Stop();
    CHECK(fs::exists(fixture.manifestPath()));
    CHECK(fs::exists(fixture.latestManifestPath()));
    fixture.bridge().Stop();  // idempotent: no crash, still no foreign deletion
    CHECK(fs::exists(fixture.manifestPath()));
    CHECK(fs::exists(fixture.latestManifestPath()));
}

// LIVE-R13-10 / RAC-102: real `--acp-attach` child exits. Every round spawns the
// GUI exe in headless attach mode against this process's live bridge and closes
// its stdin; the child must terminate cleanly (the detached writer race used to
// fire exactly on this exit path).
TEST_CASE("--acp-attach child exits cleanly across repeated rounds", "[acp][live][attach][r13]") {
    const fs::path guiExe = FindGuiExecutable();
    if (guiExe.empty()) {
        SKIP("NotePadLiteIDE.exe has not been built (no GUI exe found near npide_test_acp.exe)");
    }
    // The E2E exercises App.cpp's exit path: a stale NotePadLiteIDE.exe built
    // before the LIVE-R13-10 reader/writer cancellation change reproduces the old
    // EOF hang, so make the used binary obvious in the failure output.
    INFO("GUI exe: " << PathToUtf8(guiExe));
    std::string fallbackReason;
    const npide::AppPaths childPaths =
        npide::AppPaths::resolveWithFallback(guiExe.parent_path(), &fallbackReason, true);
    const fs::path runDir = childPaths.baseDir / L"run";
    std::error_code ec;
    fs::create_directories(runDir, ec);

    const fs::path base = ScratchRoot("npide-live-attach-loop");
    fs::create_directories(base / "workspace", ec);
    FakeHost host(base / "workspace");
    LiveAgentBridgeOptions options;
    options.manifestDirectory = runDir;
    options.workspaceRoot = PathToUtf8(base / "workspace");
    options.pipeName = UniquePipeStem();
    LiveAgentBridge bridge(host, options);
    std::string error;
    REQUIRE(bridge.Start(&error));
    INFO("bridge start error: " << error);
    const std::wstring arguments = L"--acp-attach --portable --pid " +
                                   std::to_wstring(static_cast<unsigned long>(
                                       ::GetCurrentProcessId()));

    // 50 rounds of spawn + immediate stdin EOF (the external agent is done).
    constexpr int kEofRounds = 50;
    for (int round = 0; round < kEofRounds; ++round) {
        ChildProcess child;
        std::string spawnError;
        INFO("EOF round " << round);
        REQUIRE(SpawnChild(guiExe, arguments, &child, &spawnError));
        INFO("spawn error: " << spawnError);
        ::CloseHandle(child.stdinWrite);
        child.stdinWrite = nullptr;
        REQUIRE(WaitForAttachChildExit(child, 20000));
        DWORD exitCode = 1;
        (void)::GetExitCodeProcess(child.process, &exitCode);
        INFO("round " << round << " exit=" << exitCode
                      << " stderr: " << child.readStderrAvailable());
        CHECK(exitCode == 0);
    }

    // 5 rounds of "the main window vanishes first" (reader EOF races the still
    // open stdin writer): the exit path must cancel the writer, not detach it
    // into a dead stack frame. The EOF phase is stopped first so every round is
    // an explicit Stop() -> Start() pair (never a double Start()).
    bridge.Stop();
    constexpr int kMainWindowGoneRounds = 5;
    for (int round = 0; round < kMainWindowGoneRounds; ++round) {
        REQUIRE(bridge.Start(&error));
        ChildProcess child;
        std::string spawnError;
        INFO("window-gone round " << round);
        REQUIRE(SpawnChild(guiExe, arguments, &child, &spawnError));
        ::Sleep(700);  // let the child connect to the pipe and block on stdin
        bridge.Stop();  // the live IDE disappears with the child's stdin still open
        REQUIRE(WaitForAttachChildExit(child, 20000));
        DWORD exitCode = 1;
        (void)::GetExitCodeProcess(child.process, &exitCode);
        CHECK(exitCode == 0);
    }

    CHECK_FALSE(bridge.IsRunning());
    fs::remove_all(base, ec);
}

}  // namespace

// ===========================================================================
// v1.4.5 十四次审查 (RTASK-NPIDE-013 T1.1 / T2.2; LIVE-R14-01/04/05;
// SR-36 / BR-113; RAC-108 / RAC-110-③④⑤)
// ===========================================================================

TEST_CASE("live-agent rejects junction escapes with zero outside creation (RAC-108)",
          "[acp][live][r14]") {
    BridgeFixture fixture;
    const fs::path outsideDir = fixture.base() / "outside-dir";
    std::error_code ec;
    fs::create_directories(outsideDir, ec);
    REQUIRE_FALSE(ec);
    WriteTextFile(outsideDir / "keep.txt", "outside workspace content\n");
    const auto snapshot = [](const fs::path& directory) {
        std::vector<std::string> names;
        std::error_code listError;
        for (fs::directory_iterator it(directory, listError), end;
             !listError && it != end; it.increment(listError)) {
            names.push_back(PathToUtf8(it->path().filename()));
        }
        std::sort(names.begin(), names.end());
        return names;
    };
    const std::vector<std::string> outsideBefore = snapshot(outsideDir);
    const fs::path link = fixture.workspace() / "link_out";
    if (!npide::test::TryCreateDirectoryEscapeLink(link, outsideDir)) {
        WARN("host cannot create directory links; junction escape case skipped");
        return;
    }

    std::string error;
    REQUIRE(fixture.start(&error));
    PipeClient client = fixture.connect();
    REQUIRE(client.valid());
    REQUIRE(Initialize(client, fixture.bridge().SessionToken()).has_value());
    const std::size_t openCallsBefore = fixture.host().openCalls;

    const std::vector<std::string> escaped = {
        "link_out/evil.txt",
        "link_out/new_sub/evil.txt",
        "link_out/new_a/new_b/new_c/evil.txt",
        PathToUtf8(link / "abs_evil.txt"),
    };
    Json edits = Json::array();
    edits.push_back(Json{{"startLine", 0},
                         {"startColumn", 0},
                         {"endLine", 0},
                         {"endColumn", 0},
                         {"newText", "pwned"}});
    int id = 700;
    for (const std::string& path : escaped) {
        Json response =
            SendExpectResponse(client, Request(id++, "editor/open", Json{{"path", path}}));
        INFO("editor/open path: " << path << " response: " << response.dump());
        CHECK(ErrorCodeOf(response) == kWorkspaceViolation);
        response = SendExpectResponse(
            client, Request(id++, "editor/applyEdits",
                            Json{{"path", path}, {"expectedRevision", 0}, {"edits", edits}}));
        CHECK(ErrorCodeOf(response) == kWorkspaceViolation);
        response = SendExpectResponse(
            client, Request(id++, "fs/write_text_file",
                            Json{{"path", path}, {"content", "pwned"}}));
        CHECK(ErrorCodeOf(response) == kWorkspaceViolation);
        response =
            SendExpectResponse(client, Request(id++, "editor/save", Json{{"path", path}}));
        CHECK(ErrorCodeOf(response) == kWorkspaceViolation);
        // Every rejection names the real physical boundary, never a lexical pass.
        CHECK(response["error"]["message"].get<std::string>().find("resolves outside") !=
              std::string::npos);
    }
    // The host was never reached and the outside directory is byte-for-byte
    // unchanged: no file and no sub-directory was created there.
    CHECK(fixture.host().openCalls == openCallsBefore);
    CHECK(snapshot(outsideDir) == outsideBefore);
    CHECK_FALSE(fs::exists(outsideDir / "evil.txt"));
    CHECK_FALSE(fs::exists(outsideDir / "new_sub"));
    CHECK_FALSE(fs::exists(outsideDir / "new_a"));

    const Json accepted = SendExpectResponse(
        client, Request(id++, "editor/open", Json{{"path", "src/main.cpp"}}));
    CHECK(ResultOf(accepted)["revision"].get<std::int64_t>() == 0);
}

TEST_CASE("live-agent maps both oversized read bands to -32002 (RAC-110-3)",
          "[acp][live][r14]") {
    BridgeFixture fixture;
    std::string error;
    REQUIRE(fixture.start(&error));
    PipeClient client = fixture.connect();
    REQUIRE(client.valid());
    REQUIRE(Initialize(client, fixture.bridge().SessionToken()).has_value());

    const auto expectPayloadTooLarge = [&client](int id, const char* method) {
        const Json response =
            SendExpectResponse(client, Request(id, method, Json{{"path", "src/main.cpp"}}));
        INFO(method << " response: " << response.dump());
        CHECK(ErrorCodeOf(response) == kLimitExceeded);  // -32002
        REQUIRE(response.contains("id"));
        CHECK(response["id"].get<std::int64_t>() == id);
        // Zero redundant transfer: the error frame is tiny, never a multi-MiB body.
        CHECK(response.dump().size() < 4096);
    };

    // >16 MiB band: refused from the host size pre-check (metadata only).
    fixture.host().failReadPrecheck_.store(true);
    expectPayloadTooLarge(740, "editor/read");
    expectPayloadTooLarge(741, "fs/read_text_file");

    // 4-16 MiB band: the 4 MiB frame-limit refusal maps to the same -32002.
    fixture.host().failReadPrecheck_.store(false);
    fixture.host().failReadPayloadTooLarge_.store(true);
    expectPayloadTooLarge(742, "editor/read");
    expectPayloadTooLarge(743, "fs/read_text_file");
    fixture.host().failReadPayloadTooLarge_.store(false);

    const Json after =
        SendExpectResponse(client, Request(744, "editor/read", Json{{"path", "src/main.cpp"}}));
    CHECK(after.contains("result"));
}

TEST_CASE("live-agent never overwrites the host Ctrl+Z agent hint (RAC-110-5)",
          "[acp][live][r14]") {
    BridgeFixture fixture;
    std::string error;
    REQUIRE(fixture.start(&error));
    PipeClient client = fixture.connect();
    REQUIRE(client.valid());
    REQUIRE(Initialize(client, fixture.bridge().SessionToken()).has_value());

    Json edits = Json::array();
    edits.push_back(Json{{"startLine", 0},
                         {"startColumn", 0},
                         {"endLine", 0},
                         {"endColumn", 0},
                         {"newText", "// agent\n"}});
    Json response = SendExpectResponse(
        client, Request(750, "editor/applyEdits",
                        Json{{"path", "src/main.cpp"},
                             {"expectedRevision", 0},
                             {"edits", edits}}));
    INFO("applyEdits response: " << response.dump());
    CHECK(response.contains("result"));
    // FakeHost: zero showStatusHint() calls means the bridge no longer overwrites
    // the host's own "外部 Agent 已编辑 <file>（可 Ctrl+Z 单步撤销）" hint.
    CHECK(fixture.host().hints.empty());

    response = SendExpectResponse(
        client, Request(751, "fs/write_text_file",
                        Json{{"path", "src/main.cpp"},
                             {"content", "int main() { return 0; }\n"}}));
    INFO("fs/write response: " << response.dump());
    CHECK(response.contains("result"));
    CHECK(fixture.host().hints.empty());
}

TEST_CASE("live-agent host workspace-boundary error maps to -32001 (RAC-108)",
          "[acp][live][r14]") {
    BridgeFixture fixture;
    std::string error;
    REQUIRE(fixture.start(&error));
    PipeClient client = fixture.connect();
    REQUIRE(client.valid());
    REQUIRE(Initialize(client, fixture.bridge().SessionToken()).has_value());

    // The GUI host re-checks the canonical boundary immediately before a write
    // (anti-TOCTOU). Such a late failure must be a workspace violation -32001,
    // never the generic -32603.
    fixture.host().setForcedSaveError("path resolves outside the workspace root: junction race");
    const Json response =
        SendExpectResponse(client, Request(760, "editor/save", Json{{"path", "src/main.cpp"}}));
    INFO("save response: " << response.dump());
    CHECK(ErrorCodeOf(response) == kWorkspaceViolation);
    CHECK(response["error"]["message"].get<std::string>().find("resolves outside") !=
          std::string::npos);
}


TEST_CASE("live-agent cleanup rejects overflowing and malformed manifest PIDs (RAC-110)",
          "[acp][live][r14]") {
    BridgeFixture fixture;
    std::string manifestError;
    // Manifests are created through the same owner-only atomic writer the bridge
    // uses (a raw file in the secured run directory inherits an empty DACL).
    // `2^32 + <live pid>` used to wrap onto the live PID with the hand-rolled
    // `pid = pid * 10 + digit` loop, so the stale manifest survived cleanup.
    const std::uint64_t wrapped =
        (1ull << 32) + static_cast<std::uint64_t>(::GetCurrentProcessId());
    const fs::path overflowPath =
        fixture.runDir() / ("live-agent-" + std::to_string(wrapped) + ".json");
    REQUIRE(LiveAgentBridge::WriteManifestAtomically(overflowPath, Json::object(),
                                                     &manifestError));
    const fs::path garbagePath = fixture.runDir() /
                                 ("live-agent-" + std::to_string(::GetCurrentProcessId()) +
                                  "abc.json");
    REQUIRE(LiveAgentBridge::WriteManifestAtomically(garbagePath, Json::object(),
                                                     &manifestError));
    const std::uint64_t tooLarge = 9999999999999999999ull;
    const fs::path tooLargePath =
        fixture.runDir() / ("live-agent-" + std::to_string(tooLarge) + ".json");
    REQUIRE(LiveAgentBridge::WriteManifestAtomically(tooLargePath, Json::object(),
                                                     &manifestError));
    // A manifest that names the live process must survive.
    LiveAgentManifest live;
    live.pid = static_cast<std::uint32_t>(::GetCurrentProcessId());
    live.pipeName = "\\\\.\\pipe\\r14-pid-test";
    live.token = LiveAgentBridge::GenerateSessionToken();
    live.workspaceRoot = PathToUtf8(fixture.workspace());
    const fs::path livePath =
        fixture.runDir() / ("live-agent-" + std::to_string(live.pid) + ".json");
    REQUIRE(LiveAgentBridge::WriteManifestAtomically(
        livePath, LiveAgentBridge::ManifestToJson(live), &manifestError));
    INFO("manifest error: " << manifestError);

    CHECK(LiveAgentBridge::CleanupDeadManifests(fixture.runDir()) >= 3);
    CHECK_FALSE(fs::exists(overflowPath));
    CHECK_FALSE(fs::exists(garbagePath));
    CHECK_FALSE(fs::exists(tooLargePath));
    CHECK(fs::exists(livePath));

    std::error_code ec;
    fs::remove(livePath, ec);
}

TEST_CASE("live-agent Stop wipes the session token from memory (RAC-110)",
          "[acp][live][r14]") {
    BridgeFixture fixture;
    std::string error;
    REQUIRE(fixture.start(&error));
    REQUIRE(fixture.bridge().SessionToken().size() == kLiveAgentTokenHexChars);
    fixture.bridge().Stop();
    CHECK(fixture.bridge().SessionToken().empty());
    CHECK(fixture.bridge().SessionTokenPrefix(8).empty());
}
