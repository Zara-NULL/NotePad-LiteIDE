// SPDX-License-Identifier: MIT
// NotePad-LiteIDE - read-only memory mapped file loading (FR-01 / NP-04).
#include "core/MappedFileLoader.hpp"

#include <windows.h>

#include <cstdint>
#include <memory>
#include <string>
#include <utility>

#include "core/AtomicWriteInternal.hpp"
#include "core/Encoding.hpp"
#include "core/PieceTable.hpp"
#include "core/StringUtil.hpp"

namespace npide {

namespace {

class ScopedHandle {
public:
    ScopedHandle() = default;
    explicit ScopedHandle(HANDLE handle) noexcept : handle_(handle) {}
    ~ScopedHandle() {
        if (handle_ != nullptr && handle_ != INVALID_HANDLE_VALUE) {
            ::CloseHandle(handle_);
        }
    }
    ScopedHandle(const ScopedHandle&) = delete;
    ScopedHandle& operator=(const ScopedHandle&) = delete;
    ScopedHandle(ScopedHandle&& other) noexcept : handle_(other.handle_) {
        other.handle_ = INVALID_HANDLE_VALUE;
    }
    ScopedHandle& operator=(ScopedHandle&& other) noexcept {
        if (this != &other) {
            if (handle_ != nullptr && handle_ != INVALID_HANDLE_VALUE) {
                ::CloseHandle(handle_);
            }
            handle_ = other.handle_;
            other.handle_ = INVALID_HANDLE_VALUE;
        }
        return *this;
    }

    HANDLE get() const noexcept { return handle_; }
    bool valid() const noexcept { return handle_ != nullptr && handle_ != INVALID_HANDLE_VALUE; }

private:
    HANDLE handle_ = INVALID_HANDLE_VALUE;
};

}  // namespace

struct MappedFile::Impl {
    HANDLE file = INVALID_HANDLE_VALUE;
    HANDLE mapping = nullptr;
    const char* data = nullptr;
    Size size = 0;
    std::filesystem::path path;
    bool valid = false;

    ~Impl() {
        if (data != nullptr) {
            ::UnmapViewOfFile(data);
            data = nullptr;
        }
        if (mapping != nullptr) {
            ::CloseHandle(mapping);
            mapping = nullptr;
        }
        if (file != INVALID_HANDLE_VALUE && file != nullptr) {
            ::CloseHandle(file);
            file = INVALID_HANDLE_VALUE;
        }
    }
};

MappedFile::MappedFile() = default;

MappedFile::~MappedFile() = default;

std::shared_ptr<MappedFile> MappedFile::open(const std::filesystem::path& path,
                                            std::string* error) {
    auto result = std::shared_ptr<MappedFile>(new MappedFile());
    result->impl_ = std::make_unique<Impl>();
    Impl& impl = *result->impl_;
    impl.path = path;

    const std::wstring widePath = path.wstring();
    impl.file = ::CreateFileW(widePath.c_str(), GENERIC_READ,
                              FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN,
                              nullptr);
    if (impl.file == INVALID_HANDLE_VALUE) {
        if (error != nullptr) {
            *error = "cannot open file: " + detail::Win32ErrorMessage(::GetLastError());
        }
        return nullptr;
    }
    LARGE_INTEGER fileSize{};
    if (!::GetFileSizeEx(impl.file, &fileSize) || fileSize.QuadPart < 0) {
        if (error != nullptr) {
            *error = "cannot query file size: " + detail::Win32ErrorMessage(::GetLastError());
        }
        return nullptr;
    }
    impl.size = static_cast<Size>(fileSize.QuadPart);
    if (impl.size == 0) {
        // A zero length file is a legal, valid (empty) mapping.
        impl.valid = true;
        return result;
    }
    impl.mapping = ::CreateFileMappingW(impl.file, nullptr, PAGE_READONLY, 0, 0, nullptr);
    if (impl.mapping == nullptr) {
        if (error != nullptr) {
            *error = "cannot create file mapping: " + detail::Win32ErrorMessage(::GetLastError());
        }
        return nullptr;
    }
    void* view = ::MapViewOfFile(impl.mapping, FILE_MAP_READ, 0, 0, 0);
    if (view == nullptr) {
        if (error != nullptr) {
            *error = "cannot map file view: " + detail::Win32ErrorMessage(::GetLastError());
        }
        return nullptr;
    }
    impl.data = static_cast<const char*>(view);
    impl.valid = true;
    return result;
}

const char* MappedFile::data() const noexcept {
    return impl_ != nullptr ? impl_->data : nullptr;
}

Size MappedFile::size() const noexcept {
    return impl_ != nullptr ? impl_->size : 0;
}

bool MappedFile::valid() const noexcept {
    return impl_ != nullptr && impl_->valid;
}

const std::filesystem::path& MappedFile::path() const noexcept {
    static const std::filesystem::path kEmpty;
    return impl_ != nullptr ? impl_->path : kEmpty;
}

bool ReadAllBytes(const std::filesystem::path& path, Size maxBytes, std::string* out,
                  std::string* error) {
    if (out == nullptr) {
        if (error != nullptr) {
            *error = "null output";
        }
        return false;
    }
    out->clear();
    ScopedHandle file(::CreateFileW(path.wstring().c_str(), GENERIC_READ,
                                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                    nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    if (!file.valid()) {
        if (error != nullptr) {
            *error = "cannot open file: " + detail::Win32ErrorMessage(::GetLastError());
        }
        return false;
    }
    LARGE_INTEGER fileSize{};
    if (!::GetFileSizeEx(file.get(), &fileSize) || fileSize.QuadPart < 0) {
        if (error != nullptr) {
            *error = "cannot query file size: " + detail::Win32ErrorMessage(::GetLastError());
        }
        return false;
    }
    const std::uint64_t size = static_cast<std::uint64_t>(fileSize.QuadPart);
    if (maxBytes != 0 && size > maxBytes) {
        if (error != nullptr) {
            *error = str::Format("file too large: %llu bytes (limit %llu)",
                                 static_cast<unsigned long long>(size),
                                 static_cast<unsigned long long>(maxBytes));
        }
        return false;
    }
    out->resize(static_cast<Size>(size));
    Size offset = 0;
    while (offset < out->size()) {
        const Size remaining = out->size() - offset;
        const DWORD chunk = static_cast<DWORD>(remaining > 0x10000000u ? 0x10000000u : remaining);
        DWORD read = 0;
        if (!::ReadFile(file.get(), out->data() + offset, chunk, &read, nullptr)) {
            if (error != nullptr) {
                *error = "read failed: " + detail::Win32ErrorMessage(::GetLastError());
            }
            out->clear();
            return false;
        }
        if (read == 0) {
            out->resize(offset);
            break;
        }
        offset += read;
    }
    return true;
}

bool WriteAllBytesAtomic(const std::filesystem::path& path, std::string_view bytes,
                         std::string* error) {
    return detail::AtomicWriteFileLocal(path, bytes, error);
}

LoadedFile LoadFileBytes(const std::string& path, Size mappingThreshold, std::string* error) {
    LoadedFile loaded;
    if (path.empty()) {
        loaded.smallText = std::make_shared<const std::string>();
        loaded.ok = !path.empty();
        if (error != nullptr) {
            *error = "empty path";
        }
        return loaded;
    }
    const std::filesystem::path nativePath = std::filesystem::path(Utf8ToWide(path));
    std::error_code sizeError;
    const std::uint64_t fileSize =
        std::filesystem::exists(nativePath, sizeError) && !sizeError
            ? static_cast<std::uint64_t>(std::filesystem::file_size(nativePath, sizeError))
            : 0u;
    if (sizeError) {
        if (error != nullptr) {
            *error = "cannot stat file: " + sizeError.message();
        }
        return loaded;
    }
    if (mappingThreshold != 0 && fileSize >= mappingThreshold) {
        std::string mapError;
        std::shared_ptr<MappedFile> mapping = MappedFile::open(nativePath, &mapError);
        if (mapping != nullptr) {
            loaded.mapping = std::move(mapping);
            loaded.size = loaded.mapping->size();
            loaded.mapped = true;
            loaded.ok = true;
            return loaded;
        }
    }
    auto text = std::make_shared<std::string>();
    std::string readError;
    if (!ReadAllBytes(nativePath, 0, text.get(), &readError)) {
        if (error != nullptr) {
            *error = readError;
        }
        return loaded;
    }
    loaded.smallText = std::move(text);
    loaded.size = loaded.smallText->size();
    loaded.mapped = false;
    loaded.ok = true;
    return loaded;
}

}  // namespace npide
