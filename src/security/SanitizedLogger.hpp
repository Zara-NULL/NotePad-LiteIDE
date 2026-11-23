// SPDX-License-Identifier: MIT
// Redacting logger (SB-P02 / SV-13). Wraps the core Log sink, keeps an
// in-memory ring buffer for the diagnostics panel and writes an optional file.
#pragma once

#include <cstddef>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#include "core/Log.hpp"
#include "core/Types.hpp"  // npide::Size (added during implementation: header was not self-contained)

namespace npide {

struct LogRecord {
    std::string time;       // HH:MM:SS.mmm
    LogLevel level = LogLevel::Info;
    std::string module;
    std::string message;    // already sanitized
    std::string rawMessage; // pre-sanitization (never persisted without redaction)
};

class SanitizedLogger final : public ILogSink {
public:
    static std::unique_ptr<SanitizedLogger> create(const std::filesystem::path& logDirectory,
                                                   Size ringCapacity = 4096);

    // Declared during implementation: the destructor must live in the .cpp so
    // that Impl (pimpl) can stay incomplete for every consumer.
    ~SanitizedLogger() override;

    void write(LogLevel level, std::string_view module, std::string_view message) override;
    void flush() override;

    // Redaction used for every emitted record (never stores secrets).
    static std::string sanitize(std::string_view text);

    std::vector<LogRecord> recentRecords(Size maxRecords) const;
    std::string recentText(Size maxRecords) const;

    void setFileLogging(bool enabled);
    bool fileLogging() const;
    void setMinimumLevel(LogLevel level);
    const std::filesystem::path& logFilePath() const;
    // Crash / support report export using the ring buffer only.
    bool exportReport(const std::filesystem::path& target, std::string* error) const;

private:
    struct Impl;
    explicit SanitizedLogger(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};

// Installs a SanitizedLogger as the process sink.
SanitizedLogger* InstallSanitizedLogging(const std::filesystem::path& logDirectory);

}  // namespace npide
