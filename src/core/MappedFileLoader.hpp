// SPDX-License-Identifier: MIT
// Read-only file mapping (FR-01 / NP-04). Used for large files so that a
// 100 MB log is not copied into managed memory before the first frame.
#pragma once

#include <cstddef>
#include <filesystem>
#include <memory>
#include <string>

#include "core/Types.hpp"

namespace npide {

class MappedFile {
public:
    MappedFile();
    ~MappedFile();
    MappedFile(const MappedFile&) = delete;
    MappedFile& operator=(const MappedFile&) = delete;

    // Opens the file read-only and maps it. Returns nullptr and fills `error`
    // on failure. Empty files yield a valid mapping with size() == 0.
    static std::shared_ptr<MappedFile> open(const std::filesystem::path& path, std::string* error);

    const char* data() const noexcept;
    Size size() const noexcept;
    bool valid() const noexcept;
    const std::filesystem::path& path() const noexcept;

    struct Impl;

private:
    std::unique_ptr<Impl> impl_;
};

// Plain whole-file read with an explicit size cap (0 == unlimited).
bool ReadAllBytes(const std::filesystem::path& path, Size maxBytes, std::string* out, std::string* error);

// Writes bytes through the atomic writer; kept here for symmetry in tests.
bool WriteAllBytesAtomic(const std::filesystem::path& path, std::string_view bytes, std::string* error);

}  // namespace npide
