// SPDX-License-Identifier: MIT
// Process-wide structured logging. core only defines the sink interface so
// that the security layer (SanitizedLogger) can own redaction (SB-P02).
#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

namespace npide {

enum class LogLevel : std::uint8_t {
    Trace = 0,
    Debug = 1,
    Info = 2,
    Warn = 3,
    Error = 4,
    Off = 5,
};

const char* ToString(LogLevel level);

class ILogSink {
public:
    virtual ~ILogSink() = default;
    virtual void write(LogLevel level, std::string_view module, std::string_view message) = 0;
    virtual void flush() {}
};

class NullLogSink final : public ILogSink {
public:
    void write(LogLevel, std::string_view, std::string_view) override {}
};

class Log {
public:
    static void setSink(std::unique_ptr<ILogSink> sink);
    static ILogSink* sink();
    static void setLevel(LogLevel level);
    static LogLevel level();
    static bool enabled(LogLevel level);

    static void write(LogLevel level, std::string_view module, std::string_view message);
    static void writeF(LogLevel level, std::string_view module, const char* format, ...);

    static void trace(std::string_view module, std::string_view message);
    static void debug(std::string_view module, std::string_view message);
    static void info(std::string_view module, std::string_view message);
    static void warn(std::string_view module, std::string_view message);
    static void error(std::string_view module, std::string_view message);

    static void flush();

private:
    Log() = delete;
};

#define NPIDE_LOG_INFO(module, message) ::npide::Log::info(module, message)
#define NPIDE_LOG_WARN(module, message) ::npide::Log::warn(module, message)
#define NPIDE_LOG_ERROR(module, message) ::npide::Log::error(module, message)
#define NPIDE_LOG_DEBUG(module, message) ::npide::Log::debug(module, message)

}  // namespace npide
