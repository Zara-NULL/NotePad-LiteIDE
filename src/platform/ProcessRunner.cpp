// SPDX-License-Identifier: MIT
// NotePad-LiteIDE - CreateProcessW based execution with strict
// CommandLineToArgvW quoting (SB-C05) and Windows Job Objects (SB-C06).
// Never goes through cmd.exe / ShellExecute (RED-05).
#include "platform/ProcessRunner.hpp"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cwctype>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "core/Encoding.hpp"
#include "core/PathUtil.hpp"
#include "core/StringUtil.hpp"
#include "core/Log.hpp"
#include "core/TextCodec.hpp"
#include "platform/KnownFolders.hpp"

namespace npide {

namespace {

constexpr DWORD kPipeBufferBytes = 64 * 1024;
constexpr DWORD kReadChunkBytes = 16 * 1024;
constexpr std::uint32_t kTerminateGraceMs = 5'000;

void CloseHandleIfValid(HANDLE& handle) noexcept {
    if (handle != nullptr && handle != INVALID_HANDLE_VALUE) {
        ::CloseHandle(handle);
    }
    handle = nullptr;
}

std::wstring ToWide(const std::string& utf8) {
    return Utf8ToWide(utf8);
}

std::wstring UpperWide(std::wstring_view text) {
    std::wstring upper;
    upper.reserve(text.size());
    for (const wchar_t value : text) {
        upper.push_back(static_cast<wchar_t>(std::towupper(static_cast<wint_t>(value))));
    }
    return upper;
}

bool CreateInheritablePipe(HANDLE* readEnd, HANDLE* writeEnd, bool parentReads) {
    SECURITY_ATTRIBUTES attributes{};
    attributes.nLength = sizeof(attributes);
    attributes.bInheritHandle = TRUE;
    attributes.lpSecurityDescriptor = nullptr;
    if (!::CreatePipe(readEnd, writeEnd, &attributes, kPipeBufferBytes)) {
        return false;
    }
    // The parent side must not be inherited by the child. For stdout / stderr
    // pipes the parent reads, for the stdin pipe the parent writes.
    HANDLE* parentEnd = parentReads ? readEnd : writeEnd;
    if (!::SetHandleInformation(*parentEnd, HANDLE_FLAG_INHERIT, 0)) {
        ::CloseHandle(*readEnd);
        ::CloseHandle(*writeEnd);
        *readEnd = nullptr;
        *writeEnd = nullptr;
        return false;
    }
    return true;
}

HANDLE OpenInheritableNullDevice() {
    SECURITY_ATTRIBUTES attributes{};
    attributes.nLength = sizeof(attributes);
    attributes.bInheritHandle = TRUE;
    return ::CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &attributes,
                         OPEN_EXISTING, 0, nullptr);
}

bool WriteAllToHandle(HANDLE handle, std::string_view bytes) {
    std::size_t written = 0;
    while (written < bytes.size()) {
        const std::size_t remaining = bytes.size() - written;
        const DWORD chunk = static_cast<DWORD>(remaining > 0x00100000u ? 0x00100000u : remaining);
        DWORD actual = 0;
        if (!::WriteFile(handle, bytes.data() + written, chunk, &actual, nullptr)) {
            return false;
        }
        if (actual == 0) {
            return false;
        }
        written += actual;
    }
    return true;
}

// Applies overrides over a captured environment (keys compared case
// insensitively; last writer wins).
std::vector<std::pair<std::string, std::string>> MergeEnvironment(
    const std::vector<std::pair<std::string, std::string>>& base,
    const std::vector<std::pair<std::string, std::string>>& overrides) {
    std::vector<std::pair<std::string, std::string>> merged = base;
    for (const auto& overrideEntry : overrides) {
        bool replaced = false;
        for (auto& existing : merged) {
            if (str::EqualsI(existing.first, overrideEntry.first)) {
                existing.second = overrideEntry.second;
                replaced = true;
                break;
            }
        }
        if (!replaced) {
            merged.push_back(overrideEntry);
        }
    }
    return merged;
}

std::vector<std::pair<std::string, std::string>> MinimalSystemEnvironment(
    const std::vector<std::pair<std::string, std::string>>& parent) {
    static const char* const kKeep[] = {"SystemRoot", "windir", "SystemDrive", "TEMP", "TMP",
                                        "COMSPEC", "NUMBER_OF_PROCESSORS", "PROCESSOR_ARCHITECTURE",
                                        "OS", "PATHEXT", "USERPROFILE", "HOMEDRIVE", "HOMEPATH"};
    std::vector<std::pair<std::string, std::string>> minimal;
    for (const auto& entry : parent) {
        for (const char* keep : kKeep) {
            if (str::EqualsI(entry.first, keep)) {
                minimal.push_back(entry);
                break;
            }
        }
    }
    return minimal;
}

struct ProcessHandles {
    HANDLE process = nullptr;
    HANDLE job = nullptr;
    HANDLE stdoutRead = nullptr;
    HANDLE stderrRead = nullptr;
    HANDLE stdinWrite = nullptr;

    ProcessHandles() = default;
    ProcessHandles(const ProcessHandles&) = delete;
    ProcessHandles& operator=(const ProcessHandles&) = delete;
    ~ProcessHandles() {
        CloseHandleIfValid(process);
        CloseHandleIfValid(job);
        CloseHandleIfValid(stdoutRead);
        CloseHandleIfValid(stderrRead);
        CloseHandleIfValid(stdinWrite);
    }
};

HANDLE CreateKillOnCloseJob(std::uint32_t memoryLimitMb) {
    HANDLE job = ::CreateJobObjectW(nullptr, nullptr);
    if (job == nullptr) {
        return nullptr;
    }
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (memoryLimitMb != 0) {
        limits.ProcessMemoryLimit = static_cast<SIZE_T>(memoryLimitMb) * 1024u * 1024u;
        limits.BasicLimitInformation.LimitFlags |= JOB_OBJECT_LIMIT_PROCESS_MEMORY;
    }
    if (!::SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits,
                                   sizeof(limits))) {
        ::CloseHandle(job);
        return nullptr;
    }
    return job;
}

// RAII wrapper for the PROC_THREAD_ATTRIBUTE_HANDLE_LIST that restricts child
// handle inheritance to exactly the pipes this launch created (SR-06 / VULN-06):
// without it, concurrent CreateProcessW calls can leak another thread's pipe
// write end into an unrelated child, so ReadFile never sees EOF and the
// editor deadlocks.
class ProcThreadAttributeList {
public:
    ProcThreadAttributeList() = default;
    ~ProcThreadAttributeList() { reset(); }
    ProcThreadAttributeList(const ProcThreadAttributeList&) = delete;
    ProcThreadAttributeList& operator=(const ProcThreadAttributeList&) = delete;

    bool initialize() {
        reset();
        SIZE_T requiredSize = 0;
        ::InitializeProcThreadAttributeList(nullptr, 1, 0, &requiredSize);
        if (requiredSize == 0) {
            return false;
        }
        storage_.assign(requiredSize, 0);
        list_ = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(storage_.data());
        SIZE_T size = requiredSize;
        if (!::InitializeProcThreadAttributeList(list_, 1, 0, &size)) {
            list_ = nullptr;
            storage_.clear();
            return false;
        }
        initialized_ = true;
        return true;
    }

    bool setHandleList(const std::vector<HANDLE>& handles) {
        if (!initialized_ || handles.empty()) {
            return false;
        }
        return ::UpdateProcThreadAttribute(list_, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                           const_cast<HANDLE*>(handles.data()),
                                           handles.size() * sizeof(HANDLE), nullptr,
                                           nullptr) != FALSE;
    }

    LPPROC_THREAD_ATTRIBUTE_LIST get() const noexcept { return list_; }

private:
    void reset() noexcept {
        if (initialized_) {
            ::DeleteProcThreadAttributeList(list_);
            initialized_ = false;
        }
        list_ = nullptr;
        storage_.clear();
    }

    std::vector<unsigned char> storage_;
    LPPROC_THREAD_ATTRIBUTE_LIST list_ = nullptr;
    bool initialized_ = false;
};

struct LaunchAttempt {
    bool ok = false;
    // Set when AssignProcessToJobObject was denied: the caller retries the whole
    // launch with CREATE_BREAKAWAY_FROM_JOB before giving up.
    bool jobAssignmentDenied = false;
    std::string error;
};

// One full launch attempt (pipes -> suspended child -> job -> resume).
LaunchAttempt LaunchOnce(const ProcessOptions& options, DWORD extraCreationFlags,
                         ProcessHandles* handles) {
    LaunchAttempt attempt;
    if (handles == nullptr) {
        attempt.error = "null process handles";
        return attempt;
    }
    if (options.executable.empty()) {
        attempt.error = "empty executable path";
        return attempt;
    }
    if (!path::IsAbsolute(options.executable)) {
        attempt.error = "executable must be an absolute path: " + options.executable;
        return attempt;
    }
    const std::wstring executableWide = ToWide(options.executable);
    const DWORD fileAttributes = ::GetFileAttributesW(executableWide.c_str());
    if (fileAttributes == INVALID_FILE_ATTRIBUTES ||
        (fileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
        attempt.error = "executable not found: " + options.executable;
        return attempt;
    }

    std::vector<std::wstring> argumentsWide;
    argumentsWide.reserve(options.arguments.size());
    for (const std::string& argument : options.arguments) {
        argumentsWide.push_back(ToWide(argument));
    }
    std::wstring commandLine = buildCommandLine(executableWide, argumentsWide);

    std::wstring workingDirectory;
    if (!options.workingDirectory.empty()) {
        workingDirectory = ToWide(path::Absolute(options.workingDirectory));
        std::error_code directoryError;
        if (!std::filesystem::is_directory(workingDirectory, directoryError) || directoryError) {
            attempt.error = "working directory does not exist: " + options.workingDirectory;
            return attempt;
        }
    }

    std::vector<std::pair<std::string, std::string>> environment;
    if (!options.environmentBlock.empty()) {
        environment = options.environmentBlock;
    } else {
        std::vector<std::pair<std::string, std::string>> parent = captureCurrentEnvironment();
        if (!options.inheritParentEnvironment) {
            parent = MinimalSystemEnvironment(parent);
        }
        environment = MergeEnvironment(parent, options.environment);
    }
    std::vector<wchar_t> environmentBlock = buildEnvironmentBlock(environment);

    const bool needPipes = options.captureStdout || options.captureStderr ||
                           options.interactiveStdin || !options.stdinData.empty();
    HANDLE stdinRead = nullptr;
    HANDLE stdinWrite = nullptr;
    HANDLE stdoutRead = nullptr;
    HANDLE stdoutWrite = nullptr;
    HANDLE stderrRead = nullptr;
    HANDLE stderrWrite = nullptr;
    HANDLE nullDevice = nullptr;
    const auto closeChildEnds = [&]() {
        // stderr may alias the stdout handle, which may alias the NUL device;
        // never close the same kernel handle twice.
        if (stderrWrite != nullptr && stderrWrite != stdoutWrite && stderrWrite != nullDevice) {
            ::CloseHandle(stderrWrite);
        }
        stderrWrite = nullptr;
        if (stdoutWrite != nullptr && stdoutWrite != nullDevice) {
            ::CloseHandle(stdoutWrite);
        }
        stdoutWrite = nullptr;
        if (nullDevice != nullptr) {
            ::CloseHandle(nullDevice);
        }
        nullDevice = nullptr;
    };
    const auto cleanupPipes = [&]() {
        CloseHandleIfValid(stdinRead);
        CloseHandleIfValid(stdinWrite);
        CloseHandleIfValid(stdoutRead);
        CloseHandleIfValid(stderrRead);
        closeChildEnds();
    };

    if (needPipes) {
        if (!CreateInheritablePipe(&stdinRead, &stdinWrite, false)) {
            attempt.error = "cannot create stdin pipe: " + sys::formatWin32Error(::GetLastError());
            cleanupPipes();
            return attempt;
        }
        if (options.captureStdout) {
            if (!CreateInheritablePipe(&stdoutRead, &stdoutWrite, true)) {
                attempt.error =
                    "cannot create stdout pipe: " + sys::formatWin32Error(::GetLastError());
                cleanupPipes();
                return attempt;
            }
        } else {
            nullDevice = OpenInheritableNullDevice();
            stdoutWrite = nullDevice;
        }
        if (options.mergeStderrIntoStdout && options.captureStdout) {
            stderrWrite = stdoutWrite;
        } else if (options.captureStderr) {
            if (!CreateInheritablePipe(&stderrRead, &stderrWrite, true)) {
                attempt.error =
                    "cannot create stderr pipe: " + sys::formatWin32Error(::GetLastError());
                cleanupPipes();
                return attempt;
            }
        } else {
            if (nullDevice == nullptr) {
                nullDevice = OpenInheritableNullDevice();
            }
            stderrWrite = nullDevice;
        }
    }

    // Whitelist exactly the child-side handles of this attempt (de-duplicated:
    // stderr may alias stdout, which may alias the NUL device).
    std::vector<HANDLE> inheritedHandles;
    const auto addInheritedHandle = [&inheritedHandles](HANDLE handle) {
        if (handle == nullptr || handle == INVALID_HANDLE_VALUE) {
            return;
        }
        for (const HANDLE existing : inheritedHandles) {
            if (existing == handle) {
                return;
            }
        }
        inheritedHandles.push_back(handle);
    };

    STARTUPINFOEXW startupInfo{};
    ProcThreadAttributeList attributeList;
    if (needPipes) {
        startupInfo.StartupInfo.cb = sizeof(STARTUPINFOEXW);
        startupInfo.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
        startupInfo.StartupInfo.hStdInput = stdinRead;
        startupInfo.StartupInfo.hStdOutput = stdoutWrite;
        startupInfo.StartupInfo.hStdError = stderrWrite;
        addInheritedHandle(stdinRead);
        addInheritedHandle(stdoutWrite);
        addInheritedHandle(stderrWrite);
        if (!attributeList.initialize() || !attributeList.setHandleList(inheritedHandles)) {
            attempt.error = "cannot build inherited handle list: " +
                            sys::formatWin32Error(::GetLastError());
            cleanupPipes();
            return attempt;
        }
        startupInfo.lpAttributeList = attributeList.get();
    } else {
        startupInfo.StartupInfo.cb = sizeof(STARTUPINFOW);
    }

    DWORD creationFlags = CREATE_UNICODE_ENVIRONMENT | CREATE_SUSPENDED | extraCreationFlags;
    if (needPipes) {
        creationFlags |= EXTENDED_STARTUPINFO_PRESENT;
    }
    if (options.createNewConsole) {
        creationFlags |= CREATE_NEW_CONSOLE;
    } else if (options.hideWindow) {
        creationFlags |= CREATE_NO_WINDOW;
    }

    PROCESS_INFORMATION processInfo{};
    HANDLE job = nullptr;
    const auto abortCreatedProcess = [&]() {
        if (processInfo.hProcess != nullptr) {
            ::TerminateProcess(processInfo.hProcess, 1);
            ::WaitForSingleObject(processInfo.hProcess, kTerminateGraceMs);
        }
        if (processInfo.hThread != nullptr) {
            ::CloseHandle(processInfo.hThread);
            processInfo.hThread = nullptr;
        }
        if (processInfo.hProcess != nullptr) {
            ::CloseHandle(processInfo.hProcess);
            processInfo.hProcess = nullptr;
        }
        CloseHandleIfValid(job);
        CloseHandleIfValid(stdinWrite);
        CloseHandleIfValid(stdoutRead);
        CloseHandleIfValid(stderrRead);
    };

    LPSTARTUPINFOW startupPointer =
        needPipes ? reinterpret_cast<LPSTARTUPINFOW>(&startupInfo) : &startupInfo.StartupInfo;
    const BOOL created = ::CreateProcessW(
        executableWide.c_str(), commandLine.data(), nullptr, nullptr, needPipes ? TRUE : FALSE,
        creationFlags, environmentBlock.empty() ? nullptr : environmentBlock.data(),
        workingDirectory.empty() ? nullptr : workingDirectory.c_str(), startupPointer,
        &processInfo);
    if (!created) {
        attempt.error = "CreateProcessW failed: " + sys::formatWin32Error(::GetLastError());
        cleanupPipes();
        return attempt;
    }

    // The child ends of the pipes are now owned by the child.
    closeChildEnds();
    CloseHandleIfValid(stdinRead);

    job = CreateKillOnCloseJob(options.memoryLimitMb);
    if (job == nullptr) {
        if (options.requireJobObject) {
            attempt.error = "cannot create Job Object (requireJobObject=true): " +
                            sys::formatWin32Error(::GetLastError());
            abortCreatedProcess();
            return attempt;
        }
        Log::warn("process-runner",
                  "Job Object creation failed; child runs unbounded (requireJobObject=false)");
    } else if (!::AssignProcessToJobObject(job, processInfo.hProcess)) {
        const DWORD assignError = ::GetLastError();
        if (options.requireJobObject) {
            attempt.jobAssignmentDenied = (assignError == ERROR_ACCESS_DENIED);
            attempt.error = "AssignProcessToJobObject failed: " +
                            sys::formatWin32Error(assignError) +
                            " (requireJobObject=true refuses an unbounded child)";
            if (job != nullptr) {
                ::TerminateJobObject(job, 1);
            }
            abortCreatedProcess();
            return attempt;
        }
        Log::warn("process-runner",
                  "AssignProcessToJobObject failed; child runs unbounded (requireJobObject=false)");
        CloseHandleIfValid(job);
    }

    if (::ResumeThread(processInfo.hThread) == static_cast<DWORD>(-1)) {
        attempt.error = "ResumeThread failed: " + sys::formatWin32Error(::GetLastError());
        if (job != nullptr) {
            ::TerminateJobObject(job, 1);
        }
        abortCreatedProcess();
        return attempt;
    }
    ::CloseHandle(processInfo.hThread);

    handles->process = processInfo.hProcess;
    handles->job = job;
    handles->stdoutRead = stdoutRead;
    handles->stderrRead = stderrRead;
    handles->stdinWrite = stdinWrite;
    attempt.ok = true;
    return attempt;
}

// Launches the child suspended, attaches it to a Job Object and resumes it.
// When a nested outer job denies the assignment, the launch is retried once with
// CREATE_BREAKAWAY_FROM_JOB (SR-06). With requireJobObject=true a child that
// still cannot be contained is refused instead of being left uncancellable.
bool LaunchProcess(const ProcessOptions& options, ProcessHandles* handles, std::string* error) {
    if (handles == nullptr) {
        if (error != nullptr) {
            *error = "null process handles";
        }
        return false;
    }
    const LaunchAttempt first = LaunchOnce(options, 0, handles);
    if (first.ok) {
        return true;
    }
    if (first.jobAssignmentDenied) {
        const LaunchAttempt retry = LaunchOnce(options, CREATE_BREAKAWAY_FROM_JOB, handles);
        if (retry.ok) {
            Log::warn("process-runner",
                      "AssignProcessToJobObject denied by an outer job; relaunched with "
                      "CREATE_BREAKAWAY_FROM_JOB");
            return true;
        }
        if (error != nullptr) {
            *error = first.error +
                     "; CREATE_BREAKAWAY_FROM_JOB retry failed: " + retry.error;
        }
        return false;
    }
    if (error != nullptr) {
        *error = first.error;
    }
    return false;
}
// Reads a pipe to EOF, appending to `sink` (capped) and optionally streaming
// chunks through `onChunk`.
void PumpPipe(HANDLE pipe, std::string* sink, std::size_t cap,
              const std::function<void(std::string_view, bool)>& onChunk, bool isStderr) {
    std::vector<char> buffer(kReadChunkBytes);
    for (;;) {
        DWORD read = 0;
        const BOOL ok = ::ReadFile(pipe, buffer.data(), static_cast<DWORD>(buffer.size()), &read,
                                   nullptr);
        if (ok == FALSE || read == 0) {
            break;
        }
        if (sink != nullptr && sink->size() < cap) {
            const std::size_t room = cap - sink->size();
            sink->append(buffer.data(), std::min<std::size_t>(room, read));
        }
        if (onChunk) {
            onChunk(std::string_view(buffer.data(), read), isStderr);
        }
    }
}

std::string DecodeUtf16Console(std::string_view bytes, bool littleEndian) {
    std::string out;
    const std::size_t units = bytes.size() / 2;
    out.reserve(units);
    std::size_t index = 0;
    const auto readUnit = [&bytes, littleEndian](std::size_t position) -> std::uint32_t {
        const auto low = static_cast<unsigned char>(bytes[position * 2]);
        const auto high = static_cast<unsigned char>(bytes[position * 2 + 1]);
        if (littleEndian) {
            return static_cast<std::uint32_t>(low) | (static_cast<std::uint32_t>(high) << 8);
        }
        return static_cast<std::uint32_t>(high) | (static_cast<std::uint32_t>(low) << 8);
    };
    while (index < units) {
        std::uint32_t first = readUnit(index);
        char32_t cp = 0;
        if (first >= 0xD800u && first <= 0xDBFFu && index + 1 < units) {
            const std::uint32_t second = readUnit(index + 1);
            if (second >= 0xDC00u && second <= 0xDFFFu) {
                cp = 0x10000u + ((first - 0xD800u) << 10) + (second - 0xDC00u);
                index += 2;
            } else {
                cp = 0xFFFDu;
                ++index;
            }
        } else if (first >= 0xD800u && first <= 0xDFFFu) {
            cp = 0xFFFDu;
            ++index;
        } else {
            cp = static_cast<char32_t>(first);
            ++index;
        }
        AppendUtf8(out, cp);
    }
    return out;
}

std::string DecodeCodePage(std::string_view bytes, UINT codePage) {
    if (bytes.empty()) {
        return {};
    }
    const int length = static_cast<int>(std::min<std::size_t>(bytes.size(), 0x40000000u));
    const int wideLength = ::MultiByteToWideChar(codePage, 0, bytes.data(), length, nullptr, 0);
    if (wideLength <= 0) {
        return SanitizeUtf8(bytes);
    }
    std::wstring wide(static_cast<std::size_t>(wideLength), L'\0');
    ::MultiByteToWideChar(codePage, 0, bytes.data(), length, wide.data(), wideLength);
    return Utf16ToUtf8(wide);
}

std::size_t CountReplacementCharacters(std::string_view text) {
    std::size_t count = 0;
    const std::string_view replacement = "\xEF\xBF\xBD";
    std::size_t position = 0;
    while (true) {
        const std::size_t found = text.find(replacement, position);
        if (found == std::string_view::npos) {
            break;
        }
        ++count;
        position = found + replacement.size();
    }
    return count;
}

bool LooksLikeUtf16Console(std::string_view bytes, bool& littleEndian) {
    if (bytes.size() < 4) {
        return false;
    }
    const std::size_t limit =
        std::min<std::size_t>(bytes.size() & ~static_cast<std::size_t>(1), 8192);
    std::size_t pairs = 0;
    std::size_t evenZeros = 0;
    std::size_t oddZeros = 0;
    for (std::size_t index = 0; index + 1 < limit; index += 2) {
        ++pairs;
        if (bytes[index] == '\0') {
            ++evenZeros;
        }
        if (bytes[index + 1] == '\0') {
            ++oddZeros;
        }
    }
    if (pairs == 0) {
        return false;
    }
    if (oddZeros * 4 >= pairs * 3 && evenZeros * 8 <= pairs) {
        littleEndian = true;
        return true;
    }
    if (evenZeros * 4 >= pairs * 3 && oddZeros * 8 <= pairs) {
        littleEndian = false;
        return true;
    }
    return false;
}

}  // namespace

// ------------------------------------------------------ command line / env

std::wstring quoteWindowsArgument(std::wstring_view argument) {
    if (argument.empty()) {
        return L"\"\"";
    }
    const bool needsQuotes = std::any_of(argument.begin(), argument.end(), [](wchar_t value) {
        return value == L' ' || value == L'\t' || value == L'"' || value == L'\v';
    });
    if (!needsQuotes) {
        return std::wstring(argument);
    }
    std::wstring quoted;
    quoted.reserve(argument.size() + 8);
    quoted.push_back(L'"');
    std::size_t backslashes = 0;
    for (const wchar_t value : argument) {
        if (value == L'\\') {
            ++backslashes;
            continue;
        }
        if (value == L'"') {
            quoted.append(backslashes * 2 + 1, L'\\');
            quoted.push_back(L'"');
            backslashes = 0;
            continue;
        }
        quoted.append(backslashes, L'\\');
        backslashes = 0;
        quoted.push_back(value);
    }
    quoted.append(backslashes * 2, L'\\');
    quoted.push_back(L'"');
    return quoted;
}

std::wstring buildCommandLine(std::wstring_view executable,
                              const std::vector<std::wstring>& arguments) {
    std::wstring commandLine = quoteWindowsArgument(executable);
    for (const std::wstring& argument : arguments) {
        commandLine.push_back(L' ');
        commandLine.append(quoteWindowsArgument(argument));
    }
    return commandLine;
}

std::vector<wchar_t> buildEnvironmentBlock(
    const std::vector<std::pair<std::string, std::string>>& variables) {
    struct Entry {
        std::wstring key;
        std::wstring value;
        std::wstring sortKey;
    };
    std::vector<Entry> entries;
    entries.reserve(variables.size());
    for (const auto& variable : variables) {
        if (variable.first.empty()) {
            continue;
        }
        const std::wstring key = ToWide(variable.first);
        const std::wstring sortKey = UpperWide(key);
        bool replaced = false;
        for (Entry& existing : entries) {
            if (existing.sortKey == sortKey) {
                existing.value = ToWide(variable.second);
                replaced = true;
                break;
            }
        }
        if (!replaced) {
            Entry entry;
            entry.key = key;
            entry.value = ToWide(variable.second);
            entry.sortKey = sortKey;
            entries.push_back(std::move(entry));
        }
    }
    std::sort(entries.begin(), entries.end(), [](const Entry& left, const Entry& right) {
        return left.sortKey < right.sortKey;
    });
    std::vector<wchar_t> block;
    std::size_t total = 0;
    for (const Entry& entry : entries) {
        total += entry.key.size() + 1 + entry.value.size() + 1;
    }
    block.reserve(total + 2);
    for (const Entry& entry : entries) {
        block.insert(block.end(), entry.key.begin(), entry.key.end());
        block.push_back(L'=');
        block.insert(block.end(), entry.value.begin(), entry.value.end());
        block.push_back(L'\0');
    }
    block.push_back(L'\0');
    if (entries.empty()) {
        block.push_back(L'\0');
    }
    return block;
}

std::vector<std::pair<std::string, std::string>> captureCurrentEnvironment() {
    std::vector<std::pair<std::string, std::string>> environment;
    LPWCH block = ::GetEnvironmentStringsW();
    if (block == nullptr) {
        return environment;
    }
    const wchar_t* cursor = block;
    while (*cursor != L'\0') {
        std::wstring_view entry(cursor);
        cursor += entry.size() + 1;
        const std::size_t separator = entry.find(L'=');
        if (separator == std::wstring_view::npos) {
            continue;
        }
        if (separator == 0) {
            // Hidden drive variable "=C:=C:\...": the key is "=C:".
            const std::size_t second = entry.find(L'=', 1);
            if (second == std::wstring_view::npos) {
                continue;
            }
            environment.emplace_back(WideToUtf8(entry.substr(0, second)),
                                     WideToUtf8(entry.substr(second + 1)));
        } else {
            environment.emplace_back(WideToUtf8(entry.substr(0, separator)),
                                     WideToUtf8(entry.substr(separator + 1)));
        }
        if (environment.size() > 8192) {
            break;  // defensive: environment blocks are never this large
        }
    }
    ::FreeEnvironmentStringsW(block);
    return environment;
}

std::string ProcessRunner::decodeOutput(const std::string& bytes) {
    if (bytes.empty()) {
        return {};
    }
    const auto* raw = reinterpret_cast<const unsigned char*>(bytes.data());
    if (bytes.size() >= 2 && raw[0] == 0xFFu && raw[1] == 0xFEu) {
        return DecodeUtf16Console(std::string_view(bytes).substr(2), true);
    }
    if (bytes.size() >= 2 && raw[0] == 0xFEu && raw[1] == 0xFFu) {
        return DecodeUtf16Console(std::string_view(bytes).substr(2), false);
    }
    bool littleEndian = true;
    if (LooksLikeUtf16Console(bytes, littleEndian)) {
        return DecodeUtf16Console(bytes, littleEndian);
    }
    if (Utf8IsValid(bytes)) {
        return bytes;
    }
    // Legacy console code pages (RSK-07): prefer the active code page, but
    // fall back to the OEM code page when it decodes more cleanly.
    UINT activeCodePage = ::GetACP();
    std::string activeText = DecodeCodePage(bytes, activeCodePage);
    std::size_t activeReplacements = CountReplacementCharacters(activeText);
    const UINT oemCodePage = ::GetOEMCP();
    if (oemCodePage != activeCodePage) {
        std::string oemText = DecodeCodePage(bytes, oemCodePage);
        const std::size_t oemReplacements = CountReplacementCharacters(oemText);
        if (oemReplacements < activeReplacements) {
            return oemText;
        }
    }
    return activeText;
}

// -------------------------------------------------------------- run / start

ProcessResult ProcessRunner::run(const ProcessOptions& options) {
    ProcessResult result;
    const auto started = std::chrono::steady_clock::now();
    ProcessHandles handles;
    std::string launchError;
    if (!LaunchProcess(options, &handles, &launchError)) {
        result.error = std::move(launchError);
        return result;
    }
    result.started = true;

    std::string stderrText;
    const std::size_t cap = options.maxCapturedOutputBytes;
    std::thread stdoutThread;
    std::thread stderrThread;
    try {
        if (handles.stdoutRead != nullptr) {
            stdoutThread = std::thread([pipe = handles.stdoutRead, &result, cap]() {
                PumpPipe(pipe, &result.stdoutBytes, cap, {}, false);
            });
        }
        if (handles.stderrRead != nullptr) {
            stderrThread = std::thread([pipe = handles.stderrRead, &stderrText, cap]() {
                PumpPipe(pipe, &stderrText, cap, {}, true);
            });
        }
    } catch (const std::exception& exception) {
        result.error = std::string("cannot create output reader thread: ") + exception.what();
        if (handles.job != nullptr) {
            ::TerminateJobObject(handles.job, 1);
        } else {
            ::TerminateProcess(handles.process, 1);
        }
        ::WaitForSingleObject(handles.process, kTerminateGraceMs);
        if (stdoutThread.joinable()) {
            stdoutThread.join();
        }
        if (stderrThread.joinable()) {
            stderrThread.join();
        }
        return result;
    }

    if (handles.stdinWrite != nullptr) {
        if (!options.stdinData.empty()) {
            (void)WriteAllToHandle(handles.stdinWrite, options.stdinData);
        }
        CloseHandleIfValid(handles.stdinWrite);
    }

    const DWORD timeout = options.timeoutMs == 0 ? INFINITE : options.timeoutMs;
    const DWORD waitResult = ::WaitForSingleObject(handles.process, timeout);
    if (waitResult == WAIT_TIMEOUT) {
        result.timedOut = true;
        if (handles.job != nullptr) {
            ::TerminateJobObject(handles.job, 1);
        } else {
            ::TerminateProcess(handles.process, 1);
        }
        ::WaitForSingleObject(handles.process, kTerminateGraceMs);
    } else if (waitResult == WAIT_FAILED) {
        result.error = "WaitForSingleObject failed: " + sys::formatWin32Error(::GetLastError());
    }

    DWORD exitCode = 0;
    if (::GetExitCodeProcess(handles.process, &exitCode) != FALSE) {
        result.exitCode = static_cast<std::uint32_t>(exitCode);
    }
    if (stdoutThread.joinable()) {
        stdoutThread.join();
    }
    if (stderrThread.joinable()) {
        stderrThread.join();
    }
    if (options.mergeStderrIntoStdout) {
        result.stdoutBytes += stderrText;
    } else {
        result.stderrBytes = std::move(stderrText);
    }
    result.completed = !result.timedOut && result.error.empty();
    const auto finished = std::chrono::steady_clock::now();
    result.durationMs = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(finished - started).count());
    return result;
}

namespace {

// ---------------------------------------------------------------------------
// Ordered async chunk delivery (T2.1 / SR-20 / LSP-R9-01).
//
// The v1.3.0 async path posted every 16 KB `ReadFile` chunk to the shared
// ThreadPool. Two chunks of the same pipe were therefore handed to different
// worker threads and could overtake each other, which corrupted every
// Content-Length frame larger than one read chunk (>16 KB LSP responses timed
// out forever).
//
// Each pipe now owns a FIFO queue drained by exactly ONE consumer thread, so
// the onOutput callback observes the chunk byte stream strictly in read order.
//   * stdout: bounded by back-pressure (the read pump blocks once the consumer
//     falls behind) - never drops a byte, never grows without bound;
//   * stderr: bounded with drop-newest (best effort diagnostic stream) so a
//     noisy child can never block the pipe reader or grow memory without bound.
// ---------------------------------------------------------------------------
class SerializedChunkQueue {
public:
    SerializedChunkQueue(ProcessOutputCallback callback, bool isStderr, std::size_t maxQueuedBytes)
        : callback_(std::move(callback)), isStderr_(isStderr), maxQueuedBytes_(maxQueuedBytes) {}

    SerializedChunkQueue(const SerializedChunkQueue&) = delete;
    SerializedChunkQueue& operator=(const SerializedChunkQueue&) = delete;

    // Starts the single consumer thread. Throws std::system_error on failure;
    // the caller maps that onto the existing "cannot create reader thread" path.
    void start() {
        thread_ = std::thread([this]() { consume(); });
    }

    bool noConsumer() const { return !thread_.joinable(); }

    // Producer side (the pipe read pump). Preserves push order exactly.
    void push(std::string chunk) {
        if (chunk.empty()) return;
        std::unique_lock<std::mutex> lock(mutex_);
        if (closed_) return;
        if (isStderr_) {
            // Best-effort stream: once the bounded buffer is full, drop the
            // newest chunk instead of stalling the child's stderr pipe.
            if (queuedBytes_ + chunk.size() > maxQueuedBytes_) {
                droppedBytes_ += chunk.size();
                return;
            }
        } else {
            // Back-pressure: wait for room but always accept at least one chunk
            // so the consumer can make progress.
            space_.wait(lock, [this]() {
                return closed_ || queue_.empty() || queuedBytes_ < maxQueuedBytes_;
            });
            if (closed_) return;
        }
        queuedBytes_ += chunk.size();
        queue_.push_back(std::move(chunk));
        ready_.notify_one();
    }

    // Wakes a producer blocked in push() (back-pressure) and lets the consumer
    // drain what is already queued, then exit. Used on cancel/terminate so a
    // stopped job can never deadlock while joining its pipe readers.
    void abort() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            closed_ = true;
        }
        ready_.notify_all();
        space_.notify_all();
    }

    // Drains every already-queued chunk, stops the consumer and joins it. The
    // exit callback is only delivered after this returns, so callers can rely
    // on "all output chunks precede onExit".
    void closeAndJoin() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            closed_ = true;
        }
        ready_.notify_all();
        space_.notify_all();
        if (thread_.joinable()) thread_.join();
    }

private:
    void consume() {
        for (;;) {
            std::string chunk;
            {
                std::unique_lock<std::mutex> lock(mutex_);
                ready_.wait(lock, [this]() { return closed_ || !queue_.empty(); });
                if (queue_.empty()) {
                    if (closed_) return;
                    continue;
                }
                chunk = std::move(queue_.front());
                queue_.pop_front();
                queuedBytes_ -= chunk.size();
                space_.notify_one();
            }
            if (!callback_) continue;
            // A throwing consumer callback must never kill the delivery thread
            // (the previous ThreadPool delivery swallowed such exceptions).
            try {
                callback_(chunk, isStderr_);
            } catch (...) {
                Log::warn("platform", "async output callback threw; chunk dropped");
            }
        }
    }

    ProcessOutputCallback callback_;
    bool isStderr_ = false;
    std::size_t maxQueuedBytes_ = 0;
    std::mutex mutex_;
    std::condition_variable ready_;
    std::condition_variable space_;
    std::deque<std::string> queue_;
    std::size_t queuedBytes_ = 0;
    std::size_t droppedBytes_ = 0;
    bool closed_ = false;
    std::thread thread_;
};

// Bound for one stream's in-memory backlog. 8 MB is far above any realistic
// consumer lag while still bounding a runaway child.
constexpr std::size_t kAsyncStdoutQueueBytes = 8u * 1024u * 1024u;
constexpr std::size_t kAsyncStderrQueueBytes = 1u * 1024u * 1024u;

struct AsyncState {
    ProcessOutputCallback onOutput;
    ProcessExitCallback onExit;
    ThreadPool* pool = nullptr;
    HANDLE process = nullptr;
    HANDLE job = nullptr;
    HANDLE stdinWrite = nullptr;
    HANDLE stdoutRead = nullptr;
    HANDLE stderrRead = nullptr;
    std::mutex stdinMutex;
    std::string stdoutBytes;
    std::string stderrBytes;
    std::mutex resultMutex;
    ProcessResult result;
    std::size_t maxCapturedBytes = 16u * 1024u * 1024u;
    std::atomic<bool> running{false};
    std::atomic<bool> cancelled{false};
    std::atomic<bool> exitDelivered{false};
    std::thread stdoutThread;
    std::thread stderrThread;
    std::thread waitThread;
    // T2.1: one ordered single-consumer queue per pipe (created on demand).
    std::unique_ptr<SerializedChunkQueue> stdoutQueue;
    std::unique_ptr<SerializedChunkQueue> stderrQueue;

    ~AsyncState() {
        if (stdinWrite != nullptr) {
            ::CloseHandle(stdinWrite);
            stdinWrite = nullptr;
        }
        if (stdoutRead != nullptr) {
            ::CloseHandle(stdoutRead);
            stdoutRead = nullptr;
        }
        if (stderrRead != nullptr) {
            ::CloseHandle(stderrRead);
            stderrRead = nullptr;
        }
        if (job != nullptr) {
            ::CloseHandle(job);
            job = nullptr;
        }
        if (process != nullptr) {
            ::CloseHandle(process);
            process = nullptr;
        }
    }

    void DeliverExit(const ProcessResult& finishedResult) {
        bool expected = false;
        if (!exitDelivered.compare_exchange_strong(expected, true)) {
            return;
        }
        ProcessExitCallback callback = onExit;
        if (!callback) {
            return;
        }
        if (pool != nullptr && pool->running()) {
            pool->post([callback = std::move(callback), finishedResult]() {
                callback(finishedResult);
            });
        } else {
            callback(finishedResult);
        }
    }
};

using AsyncStatePtr = std::shared_ptr<AsyncState>;

void PumpPipeAsync(const AsyncStatePtr& state, HANDLE pipe, bool isStderr) {
    std::vector<char> buffer(kReadChunkBytes);
    std::string* sink = isStderr ? &state->stderrBytes : &state->stdoutBytes;
    SerializedChunkQueue* queue = isStderr ? state->stderrQueue.get() : state->stdoutQueue.get();
    for (;;) {
        DWORD read = 0;
        const BOOL ok = ::ReadFile(pipe, buffer.data(), static_cast<DWORD>(buffer.size()), &read,
                                   nullptr);
        if (ok == FALSE || read == 0) {
            break;
        }
        if (sink->size() < state->maxCapturedBytes) {
            const std::size_t room = state->maxCapturedBytes - sink->size();
            sink->append(buffer.data(), std::min<std::size_t>(room, read));
        }
        if (queue != nullptr) {
            // T2.1: hand the chunk to the per-pipe FIFO; the single consumer
            // thread delivers it in exactly this read order.
            queue->push(std::string(buffer.data(), read));
        }
    }
}

void WaitAsync(AsyncStatePtr state, std::uint32_t timeoutMs,
               const std::chrono::steady_clock::time_point& started) {
    const DWORD timeout = timeoutMs == 0 ? INFINITE : timeoutMs;
    const DWORD waitResult = ::WaitForSingleObject(state->process, timeout);
    bool timedOut = false;
    if (waitResult == WAIT_TIMEOUT) {
        timedOut = true;
        if (state->job != nullptr) {
            ::TerminateJobObject(state->job, 1);
        } else {
            ::TerminateProcess(state->process, 1);
        }
        ::WaitForSingleObject(state->process, kTerminateGraceMs);
        // Timeout kill: wake any pipe reader still blocked on back-pressure.
        if (state->stdoutQueue != nullptr) state->stdoutQueue->abort();
        if (state->stderrQueue != nullptr) state->stderrQueue->abort();
    }
    DWORD exitCode = 0;
    ::GetExitCodeProcess(state->process, &exitCode);
    if (state->stdoutThread.joinable()) {
        state->stdoutThread.join();
    }
    if (state->stderrThread.joinable()) {
        state->stderrThread.join();
    }
    // T2.1: the pipe readers have stopped, so the ordered delivery threads can
    // drain and join. Every output chunk is delivered strictly before the exit
    // callback below.
    if (state->stdoutQueue != nullptr) state->stdoutQueue->closeAndJoin();
    if (state->stderrQueue != nullptr) state->stderrQueue->closeAndJoin();
    const auto finished = std::chrono::steady_clock::now();
    ProcessResult finishedResult;
    finishedResult.started = true;
    finishedResult.timedOut = timedOut;
    finishedResult.cancelled = state->cancelled.load();
    finishedResult.completed = !timedOut && !finishedResult.cancelled;
    finishedResult.exitCode = static_cast<std::uint32_t>(exitCode);
    finishedResult.stdoutBytes = std::move(state->stdoutBytes);
    finishedResult.stderrBytes = std::move(state->stderrBytes);
    finishedResult.durationMs = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(finished - started).count());
    state->running.store(false);
    state->DeliverExit(finishedResult);
}

class AsyncJobImpl final : public ProcessRunner::AsyncJob {
public:
    ~AsyncJobImpl() override {
        if (state_ == nullptr) {
            return;
        }
        // A destroyed job handle must never leak a running child process tree.
        // abort() also releases any producer blocked in the ordered queue.
        if (state_->stdoutQueue != nullptr) state_->stdoutQueue->abort();
        if (state_->stderrQueue != nullptr) state_->stderrQueue->abort();
        if (state_->running.load()) {
            CancelProcess(state_);
        }
        if (state_->waitThread.joinable()) {
            state_->waitThread.join();
        }
        if (state_->stdoutThread.joinable()) {
            state_->stdoutThread.join();
        }
        if (state_->stderrThread.joinable()) {
            state_->stderrThread.join();
        }
        // Joining the wait thread above already drained and joined the ordered
        // delivery queues; these guards cover a job destroyed mid-startup.
        if (state_->stdoutQueue != nullptr && !state_->stdoutQueue->noConsumer()) {
            state_->stdoutQueue->closeAndJoin();
        }
        if (state_->stderrQueue != nullptr && !state_->stderrQueue->noConsumer()) {
            state_->stderrQueue->closeAndJoin();
        }
        {
            std::lock_guard<std::mutex> lock(state_->stdinMutex);
            if (state_->stdinWrite != nullptr) {
                ::CloseHandle(state_->stdinWrite);
                state_->stdinWrite = nullptr;
            }
        }
    }

    static void CancelProcess(const AsyncStatePtr& state) {
        state->cancelled.store(true);
        // Unblock a pipe reader stuck in the bounded queue BEFORE terminating so
        // joins below can never deadlock against a stalled consumer.
        if (state->stdoutQueue != nullptr) state->stdoutQueue->abort();
        if (state->stderrQueue != nullptr) state->stderrQueue->abort();
        if (state->job != nullptr) {
            ::TerminateJobObject(state->job, 1);
        }
        if (state->process != nullptr) {
            ::TerminateProcess(state->process, 1);
        }
    }

    bool Start(const ProcessOptions& options, ProcessOutputCallback onOutput,
               ProcessExitCallback onExit, ThreadPool& pool) {
        auto state = std::make_shared<AsyncState>();
        state->onOutput = std::move(onOutput);
        state->onExit = std::move(onExit);
        state->pool = &pool;
        state->maxCapturedBytes = options.maxCapturedOutputBytes;

        ProcessHandles handles;
        std::string launchError;
        if (!LaunchProcess(options, &handles, &launchError)) {
            return false;
        }
        state->process = handles.process;
        state->job = handles.job;
        state->stdinWrite = handles.stdinWrite;
        handles.process = nullptr;
        handles.job = nullptr;
        handles.stdinWrite = nullptr;
        const HANDLE stdoutRead = handles.stdoutRead;
        const HANDLE stderrRead = handles.stderrRead;
        handles.stdoutRead = nullptr;
        handles.stderrRead = nullptr;
        state->stdoutRead = stdoutRead;
        state->stderrRead = stderrRead;
        state->running.store(true);

        if (!options.stdinData.empty() && state->stdinWrite != nullptr) {
            (void)WriteAllToHandle(state->stdinWrite, options.stdinData);
        }
        if (!options.interactiveStdin) {
            std::lock_guard<std::mutex> lock(state->stdinMutex);
            CloseHandleIfValid(state->stdinWrite);
        }

        const auto started = std::chrono::steady_clock::now();
        try {
            // T2.1: ordered single-consumer delivery. The consumer threads are
            // started BEFORE the read pumps so no read can race a missing queue.
            if (stdoutRead != nullptr && state->onOutput) {
                state->stdoutQueue = std::make_unique<SerializedChunkQueue>(
                    state->onOutput, /*isStderr=*/false, kAsyncStdoutQueueBytes);
                state->stdoutQueue->start();
            }
            if (stderrRead != nullptr && state->onOutput) {
                state->stderrQueue = std::make_unique<SerializedChunkQueue>(
                    state->onOutput, /*isStderr=*/true, kAsyncStderrQueueBytes);
                state->stderrQueue->start();
            }
            if (stdoutRead != nullptr) {
                state->stdoutThread = std::thread(PumpPipeAsync, state, stdoutRead, false);
            }
            if (stderrRead != nullptr) {
                state->stderrThread = std::thread(PumpPipeAsync, state, stderrRead, true);
            }
            state->waitThread = std::thread(WaitAsync, state, options.timeoutMs, started);
        } catch (const std::exception&) {
            CancelProcess(state);
            if (state->waitThread.joinable()) {
                state->waitThread.join();
            }
            if (state->stdoutThread.joinable()) {
                state->stdoutThread.join();
            }
            if (state->stderrThread.joinable()) {
                state->stderrThread.join();
            }
            if (state->stdoutQueue != nullptr) state->stdoutQueue->closeAndJoin();
            if (state->stderrQueue != nullptr) state->stderrQueue->closeAndJoin();
            return false;
        }
        state_ = std::move(state);
        return true;
    }

    bool valid() const override { return state_ != nullptr && state_->process != nullptr; }

    bool running() const override { return state_ != nullptr && state_->running.load(); }

    std::uint32_t processId() const override {
        if (state_ == nullptr || state_->process == nullptr) {
            return 0;
        }
        return static_cast<std::uint32_t>(::GetProcessId(state_->process));
    }

    void cancel() override {
        if (state_ != nullptr) {
            CancelProcess(state_);
        }
    }

    void terminateAfter(std::uint32_t graceMs) override {
        if (state_ == nullptr) {
            return;
        }
        AsyncStatePtr state = state_;
        std::thread([state, graceMs]() {
            std::this_thread::sleep_for(std::chrono::milliseconds(graceMs));
            if (::WaitForSingleObject(state->process, 0) == WAIT_TIMEOUT) {
                state->cancelled.store(true);
                // LSP-R10-01 / T0.2: a timed-out stop must release a pipe reader
                // that is blocked on the bounded ordered queue before the job is
                // torn down, otherwise joining the reader threads can deadlock
                // (or the consumer crash looking at a destroyed callback). This
                // mirrors CancelProcess()'s pre-termination abort.
                if (state->stdoutQueue != nullptr) state->stdoutQueue->abort();
                if (state->stderrQueue != nullptr) state->stderrQueue->abort();
                if (state->job != nullptr) {
                    ::TerminateJobObject(state->job, 1);
                }
                ::TerminateProcess(state->process, 1);
            }
        }).detach();
    }

    bool writeStdin(std::string_view bytes) override {
        if (state_ == nullptr) {
            return false;
        }
        std::lock_guard<std::mutex> lock(state_->stdinMutex);
        if (state_->stdinWrite == nullptr) {
            return false;
        }
        return WriteAllToHandle(state_->stdinWrite, bytes);
    }

    void closeStdin() override {
        if (state_ == nullptr) {
            return;
        }
        std::lock_guard<std::mutex> lock(state_->stdinMutex);
        CloseHandleIfValid(state_->stdinWrite);
    }

private:
    AsyncStatePtr state_;
};

}  // namespace

std::unique_ptr<ProcessRunner::AsyncJob> ProcessRunner::start(const ProcessOptions& options,
                                                              ProcessOutputCallback onOutput,
                                                              ProcessExitCallback onExit,
                                                              ThreadPool& pool) {
    auto job = std::make_unique<AsyncJobImpl>();
    if (!job->Start(options, std::move(onOutput), std::move(onExit), pool)) {
        return nullptr;
    }
    return job;
}

bool ProcessRunner::launchDetached(const std::string& utf8Executable,
                                   const std::vector<std::string>& utf8Arguments,
                                   const std::string& utf8WorkingDirectory, std::string* error) {
    if (error != nullptr) {
        error->clear();
    }
    if (utf8Executable.empty()) {
        if (error != nullptr) {
            *error = "empty executable path";
        }
        return false;
    }
    if (!path::IsAbsolute(utf8Executable)) {
        if (error != nullptr) {
            *error = "executable must be an absolute path: " + utf8Executable;
        }
        return false;
    }
    // Long-path aware (\\?\ prefix) executable + argument command line.
    const std::wstring executableWide = Utf8ToWide(path::ToLongPath(utf8Executable));
    const DWORD attributes = ::GetFileAttributesW(executableWide.c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES ||
        (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
        if (error != nullptr) {
            *error = "executable not found: " + utf8Executable;
        }
        return false;
    }
    std::vector<std::wstring> argumentsWide;
    argumentsWide.reserve(utf8Arguments.size());
    for (const std::string& argument : utf8Arguments) {
        argumentsWide.push_back(Utf8ToWide(argument));
    }
    const std::wstring commandLine = buildCommandLine(executableWide, argumentsWide);

    std::wstring workingDirectory;
    if (!utf8WorkingDirectory.empty()) {
        workingDirectory = Utf8ToWide(path::ToLongPath(path::Absolute(utf8WorkingDirectory)));
        std::error_code directoryError;
        if (!std::filesystem::is_directory(workingDirectory, directoryError) ||
            directoryError) {
            if (error != nullptr) {
                *error = "working directory does not exist: " + utf8WorkingDirectory;
            }
            return false;
        }
    }

    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION processInfo{};
    // bInheritHandles=FALSE: the detached window never receives the editor's
    // pipe/file handles. No shell, lpApplicationName is the explicit absolute
    // path, and no CREATE_NO_WINDOW so a normal application window can appear.
    const BOOL created = ::CreateProcessW(
        executableWide.c_str(), const_cast<LPWSTR>(commandLine.c_str()), nullptr, nullptr, FALSE,
        CREATE_UNICODE_ENVIRONMENT, nullptr,
        workingDirectory.empty() ? nullptr : workingDirectory.c_str(), &startup, &processInfo);
    if (!created) {
        if (error != nullptr) {
            *error = "CreateProcessW failed: " + sys::formatWin32Error(::GetLastError());
        }
        return false;
    }
    // Detached: close our handles immediately, the child owns its own lifetime.
    ::CloseHandle(processInfo.hThread);
    ::CloseHandle(processInfo.hProcess);
    return true;
}

}  // namespace npide
