// SPDX-License-Identifier: MIT
// Unit tests for platform/AtomicFileWriter (SB-D02) and MappedFileLoader helpers.
#include <windows.h>

#include <aclapi.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "catch_amalgamated.hpp"
#include "core/Encoding.hpp"
#include "core/MappedFileLoader.hpp"
#include "platform/AtomicFileWriter.hpp"

using namespace npide;

namespace {

std::filesystem::path MakeTempDirectory(const char* prefix) {
    const auto make = [&prefix](const std::filesystem::path& root) -> std::filesystem::path {
        std::error_code error;
        std::filesystem::path directory = root / (std::string("npide-test-") + prefix);
        std::filesystem::remove_all(directory, error);
        error.clear();
        std::filesystem::create_directories(directory, error);
        if (error) {
            return {};
        }
        // Prove writability: sandboxed test runs may restrict some roots.
        std::ofstream probe(directory / "probe.tmp", std::ios::binary | std::ios::trunc);
        if (!probe.good()) {
            std::filesystem::remove_all(directory, error);
            return {};
        }
        probe.close();
        std::filesystem::remove(directory / "probe.tmp", error);
        error.clear();
        return directory;
    };
    std::error_code error;
    const std::filesystem::path current = std::filesystem::current_path(error);
    if (!error) {
        const std::filesystem::path local = make(current);
        if (!local.empty()) {
            return local;
        }
    }
    const std::filesystem::path fallback = std::filesystem::temp_directory_path(error);
    if (error) {
        return {};
    }
    return make(fallback);
}

std::string ReadAll(const std::filesystem::path& path) {
    std::ifstream stream(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>());
}

void WriteAll(const std::filesystem::path& path, std::string_view bytes) {
    std::ofstream stream(path, std::ios::binary | std::ios::trunc);
    stream.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
}

std::size_t CountFiles(const std::filesystem::path& directory) {
    std::size_t count = 0;
    std::error_code error;
    for (std::filesystem::directory_iterator iterator(directory, error), end;
         !error && iterator != end; iterator.increment(error)) {
        ++count;
    }
    return count;
}

DWORD FileAttributes(const std::filesystem::path& path) {
    return ::GetFileAttributesW(path.c_str());
}

class ScopedHandle {
public:
    explicit ScopedHandle(HANDLE handle) noexcept : handle_(handle) {}
    ~ScopedHandle() {
        if (handle_ != nullptr && handle_ != INVALID_HANDLE_VALUE) {
            ::CloseHandle(handle_);
        }
    }
    ScopedHandle(const ScopedHandle&) = delete;
    ScopedHandle& operator=(const ScopedHandle&) = delete;
    bool valid() const noexcept { return handle_ != nullptr && handle_ != INVALID_HANDLE_VALUE; }

private:
    HANDLE handle_;
};

}  // namespace

TEST_CASE("atomicWriteFile creates and replaces files without debris", "[platform][atomic]") {
    const std::filesystem::path base = MakeTempDirectory("atomic");
    REQUIRE_FALSE(base.empty());
    const std::filesystem::path target = base / L"config.json";
    AtomicWriteOptions options;
    std::string error;

    REQUIRE(atomicWriteFile(target, "{\"a\":1}", options, &error));
    CHECK(error.empty());
    CHECK(ReadAll(target) == "{\"a\":1}");
    const std::optional<FileInfo> info = queryFileInfo(target);
    REQUIRE(info.has_value());
    CHECK(info->exists);
    CHECK(info->size == 7);
    CHECK(info->lastWriteTime != 0);
    CHECK(CountFiles(base) == 1);

    REQUIRE(atomicWriteFile(target, "second version with more bytes", options, &error));
    CHECK(ReadAll(target) == "second version with more bytes");
    CHECK(CountFiles(base) == 1);
    const std::optional<FileInfo> replacedInfo = queryFileInfo(target);
    REQUIRE(replacedInfo.has_value());
    CHECK(replacedInfo->size == 30);

    // Hidden/system/archive attributes survive the replacement.
    REQUIRE(::SetFileAttributesW(target.c_str(), FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_ARCHIVE) !=
            FALSE);
    REQUIRE(atomicWriteFile(target, "hidden content", options, &error));
    const DWORD attributes = FileAttributes(target);
    CHECK((attributes & FILE_ATTRIBUTE_HIDDEN) != 0);
    CHECK((attributes & FILE_ATTRIBUTE_ARCHIVE) != 0);

    // Empty payload is legal.
    REQUIRE(atomicWriteFile(target, "", options, &error));
    CHECK(ReadAll(target).empty());
    CHECK(CountFiles(base) == 1);

    std::error_code removeError;
    std::filesystem::remove_all(base, removeError);
}

TEST_CASE("atomicWriteFile refuses read-only targets without touching them",
          "[platform][atomic][readonly]") {
    const std::filesystem::path base = MakeTempDirectory("readonly");
    REQUIRE_FALSE(base.empty());
    const std::filesystem::path target = base / L"readonly.txt";
    WriteAll(target, "original read-only content");
    REQUIRE(::SetFileAttributesW(target.c_str(), FILE_ATTRIBUTE_READONLY) != FALSE);

    AtomicWriteOptions options;
    std::string error;
    CHECK_FALSE(atomicWriteFile(target, "new content", options, &error));
    CHECK_FALSE(error.empty());
    CHECK(ReadAll(target) == "original read-only content");
    CHECK((FileAttributes(target) & FILE_ATTRIBUTE_READONLY) != 0);
    CHECK(CountFiles(base) == 1);  // no temp file debris

    REQUIRE(::SetFileAttributesW(target.c_str(), FILE_ATTRIBUTE_NORMAL) != FALSE);
    std::error_code removeError;
    std::filesystem::remove_all(base, removeError);
}

TEST_CASE("atomicWriteFile failure injection keeps the original file intact",
          "[platform][atomic][failure]") {
    const std::filesystem::path base = MakeTempDirectory("atomicfail");
    REQUIRE_FALSE(base.empty());
    const std::filesystem::path target = base / L"locked.bin";
    WriteAll(target, "original bytes");
    REQUIRE(ReadAll(target) == "original bytes");

    // An exclusive handle makes MoveFileExW fail with a sharing violation.
    {
        ScopedHandle lock(::CreateFileW(target.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING,
                                        FILE_ATTRIBUTE_NORMAL, nullptr));
        REQUIRE(lock.valid());
        AtomicWriteOptions options;
        std::string error;
        CHECK_FALSE(atomicWriteFile(target, "replacement bytes", options, &error));
        CHECK_FALSE(error.empty());
        CHECK(CountFiles(base) == 1);  // temp was cleaned up
    }

    // The original bytes survived the failed replacement.
    CHECK(ReadAll(target) == "original bytes");
    // After releasing the lock the write succeeds again.
    AtomicWriteOptions options;
    std::string error;
    REQUIRE(atomicWriteFile(target, "replacement bytes", options, &error));
    CHECK(ReadAll(target) == "replacement bytes");
    std::error_code removeError;
    std::filesystem::remove_all(base, removeError);
}

TEST_CASE("atomicWriteFile can preserve timestamps", "[platform][atomic][timestamps]") {
    const std::filesystem::path base = MakeTempDirectory("timestamps");
    REQUIRE_FALSE(base.empty());
    const std::filesystem::path target = base / L"stamp.txt";
    WriteAll(target, "v1");
    AtomicWriteOptions options;
    options.preserveTimestamps = true;
    std::string error;
    REQUIRE(atomicWriteFile(target, "v2", options, &error));
    const std::optional<FileInfo> firstInfo = queryFileInfo(target);
    REQUIRE(firstInfo.has_value());
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    REQUIRE(atomicWriteFile(target, "v3", options, &error));
    const std::optional<FileInfo> secondInfo = queryFileInfo(target);
    REQUIRE(secondInfo.has_value());
    CHECK(ReadAll(target) == "v3");
    CHECK(secondInfo->lastWriteTime == firstInfo->lastWriteTime);

    std::error_code removeError;
    std::filesystem::remove_all(base, removeError);
}

TEST_CASE("Directory and empty-file helpers", "[platform][atomic]") {
    const std::filesystem::path base = MakeTempDirectory("dirs");
    REQUIRE_FALSE(base.empty());
    const std::filesystem::path nested = base / L"a" / L"b" / L"c";
    std::string error;
    REQUIRE(ensureDirectory(nested, &error));
    CHECK(std::filesystem::is_directory(nested));
    REQUIRE(ensureDirectory(nested, &error));
    const std::filesystem::path occupied = base / L"plain.txt";
    WriteAll(occupied, "x");
    CHECK_FALSE(ensureDirectory(occupied, &error));
    CHECK_FALSE(error.empty());
    CHECK_FALSE(ensureDirectory("", &error));

    const std::filesystem::path emptyFile = base / L"marker";
    REQUIRE(createEmptyFile(emptyFile, &error));
    CHECK(std::filesystem::exists(emptyFile));
    CHECK(queryFileInfo(emptyFile)->size == 0);
    CHECK_FALSE(createEmptyFile(emptyFile, &error));  // already exists
    CHECK_FALSE(createEmptyFile("", &error));

    std::error_code removeError;
    std::filesystem::remove_all(base, removeError);
}

TEST_CASE("readAllBytes honours limits and reports errors", "[platform][atomic][read]") {
    const std::filesystem::path base = MakeTempDirectory("readall");
    REQUIRE_FALSE(base.empty());
    const std::filesystem::path target = base / L"data.bin";
    const std::string payload = std::string(1024, 'q');
    WriteAll(target, payload);

    std::string bytes;
    std::string error;
    REQUIRE(readAllBytes(target, &bytes, &error, 2048));
    CHECK(bytes == payload);
    CHECK(error.empty());
    CHECK_FALSE(readAllBytes(target, &bytes, &error, 512));
    CHECK_FALSE(error.empty());
    REQUIRE(readAllBytes(target, &bytes, &error, 0));  // 0 == unlimited
    CHECK(bytes.size() == payload.size());
    CHECK_FALSE(readAllBytes(base / L"missing.bin", &bytes, &error, 0));
    CHECK_FALSE(error.empty());
    CHECK(queryFileInfo(base / L"missing.bin") == std::nullopt);

    std::error_code removeError;
    std::filesystem::remove_all(base, removeError);
}

TEST_CASE("WriteAllBytesAtomic works from the core layer", "[platform][atomic][core]") {
    const std::filesystem::path base = MakeTempDirectory("coreatomic");
    REQUIRE_FALSE(base.empty());
    const std::filesystem::path target = base / L"core.bin";
    std::string error;
    REQUIRE(WriteAllBytesAtomic(target, "core atomic payload", &error));
    CHECK(ReadAll(target) == "core atomic payload");
    REQUIRE(WriteAllBytesAtomic(target, "replaced", &error));
    CHECK(ReadAll(target) == "replaced");

    std::string readBack;
    REQUIRE(ReadAllBytes(target, 0, &readBack, &error));
    CHECK(readBack == "replaced");

    std::error_code removeError;
    std::filesystem::remove_all(base, removeError);
}

namespace {

struct DaclInfo {
    bool ok = false;
    bool protectedFlag = false;
    DWORD aceCount = 0;
};

DaclInfo QueryDaclInfo(const std::filesystem::path& path) {
    DaclInfo info;
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    PACL dacl = nullptr;
    PSID owner = nullptr;
    PSID group = nullptr;
    if (::GetNamedSecurityInfoW(const_cast<LPWSTR>(path.c_str()), SE_FILE_OBJECT,
                                DACL_SECURITY_INFORMATION, &owner, &group, &dacl, nullptr,
                                &descriptor) != ERROR_SUCCESS ||
        descriptor == nullptr) {
        if (descriptor != nullptr) {
            ::LocalFree(descriptor);
        }
        return info;
    }
    SECURITY_DESCRIPTOR_CONTROL control = 0;
    DWORD revision = 0;
    if (::GetSecurityDescriptorControl(descriptor, &control, &revision) != FALSE) {
        info.ok = true;
        info.protectedFlag = (control & SE_DACL_PROTECTED) != 0;
    }
    if (dacl != nullptr) {
        ACL_SIZE_INFORMATION aclInfo{};
        if (::GetAclInformation(dacl, &aclInfo, sizeof(aclInfo), AclSizeInformation) != FALSE) {
            info.aceCount = aclInfo.AceCount;
        }
    }
    ::LocalFree(descriptor);
    return info;
}

}  // namespace

TEST_CASE("atomicWriteFile preserves SE_DACL_PROTECTED", "[platform][atomic][dacl][sr-08]") {
    const std::filesystem::path base = MakeTempDirectory("daclprotect");
    REQUIRE_FALSE(base.empty());
    const std::filesystem::path target = base / L"protected.txt";
    WriteAll(target, "original protected content");

    const DaclInfo inherited = QueryDaclInfo(target);
    REQUIRE(inherited.ok);
    CHECK_FALSE(inherited.protectedFlag);  // fresh file inherits from its parent

    // Disable inheritance (SE_DACL_PROTECTED) while keeping the current DACL.
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    PACL dacl = nullptr;
    PSID owner = nullptr;
    PSID group = nullptr;
    REQUIRE(::GetNamedSecurityInfoW(const_cast<LPWSTR>(target.c_str()), SE_FILE_OBJECT,
                                    DACL_SECURITY_INFORMATION, &owner, &group, &dacl, nullptr,
                                    &descriptor) == ERROR_SUCCESS);
    const DWORD setResult = ::SetNamedSecurityInfoW(
        const_cast<LPWSTR>(target.c_str()), SE_FILE_OBJECT,
        DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION, nullptr, nullptr, dacl,
        nullptr);
    ::LocalFree(descriptor);
    REQUIRE(setResult == ERROR_SUCCESS);
    const DaclInfo protectedBefore = QueryDaclInfo(target);
    REQUIRE(protectedBefore.ok);
    REQUIRE(protectedBefore.protectedFlag);

    AtomicWriteOptions options;
    std::string error;
    REQUIRE(atomicWriteFile(target, "rewritten protected content", options, &error));
    CHECK(error.empty());
    CHECK(ReadAll(target) == "rewritten protected content");

    const DaclInfo after = QueryDaclInfo(target);
    REQUIRE(after.ok);
    // SR-08: the inheritance-protection bit and the explicit DACL survive the
    // temp-file + MoveFileExW replacement.
    CHECK(after.protectedFlag);
    CHECK(after.aceCount == protectedBefore.aceCount);

    std::error_code removeError;
    std::filesystem::remove_all(base, removeError);
}
