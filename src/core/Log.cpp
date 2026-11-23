// SPDX-License-Identifier: MIT
// NotePad-LiteIDE - process wide structured logging facade.
//
// The sink is owned here; redaction lives in security/SanitizedLogger (SB-P02).
// Only the facade is thread safe: the sink itself is expected to serialize its
// own writes, so we do not hold the facade lock while calling into it.
#include "core/Log.hpp"

#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <mutex>
#include <vector>

namespace npide {

namespace {

std::mutex g_sinkMutex;
std::unique_ptr<ILogSink> g_sink;
std::atomic<LogLevel> g_level{LogLevel::Info};

}  // namespace

const char* ToString(LogLevel level) {
    switch (level) {
        case LogLevel::Trace:
            return "trace";
        case LogLevel::Debug:
            return "debug";
        case LogLevel::Info:
            return "info";
        case LogLevel::Warn:
            return "warn";
        case LogLevel::Error:
            return "error";
        case LogLevel::Off:
            return "off";
    }
    return "info";
}

void Log::setSink(std::unique_ptr<ILogSink> sink) {
    ILogSink* previous = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_sinkMutex);
        previous = g_sink.release();
        g_sink = std::move(sink);
    }
    delete previous;
}

ILogSink* Log::sink() {
    std::lock_guard<std::mutex> lock(g_sinkMutex);
    return g_sink.get();
}

void Log::setLevel(LogLevel level) {
    g_level.store(level, std::memory_order_relaxed);
}

LogLevel Log::level() {
    return g_level.load(std::memory_order_relaxed);
}

bool Log::enabled(LogLevel level) {
    if (level == LogLevel::Off) {
        return false;
    }
    return static_cast<int>(level) >= static_cast<int>(g_level.load(std::memory_order_relaxed));
}

void Log::write(LogLevel logLevel, std::string_view module, std::string_view message) {
    if (!enabled(logLevel)) {
        return;
    }
    ILogSink* target = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_sinkMutex);
        target = g_sink.get();
    }
    if (target != nullptr) {
        target->write(logLevel, module, message);
    }
}

void Log::writeF(LogLevel logLevel, std::string_view module, const char* format, ...) {
    if (format == nullptr || !enabled(logLevel)) {
        return;
    }
    va_list args;
    va_start(args, format);
    va_list counter;
    va_copy(counter, args);
    const int needed = std::vsnprintf(nullptr, 0, format, counter);
    va_end(counter);
    if (needed < 0) {
        va_end(args);
        return;
    }
    std::vector<char> buffer(static_cast<std::size_t>(needed) + 1u, '\0');
    std::vsnprintf(buffer.data(), buffer.size(), format, args);
    va_end(args);
    write(logLevel, module, std::string_view(buffer.data(), static_cast<std::size_t>(needed)));
}

void Log::trace(std::string_view module, std::string_view message) {
    write(LogLevel::Trace, module, message);
}

void Log::debug(std::string_view module, std::string_view message) {
    write(LogLevel::Debug, module, message);
}

void Log::info(std::string_view module, std::string_view message) {
    write(LogLevel::Info, module, message);
}

void Log::warn(std::string_view module, std::string_view message) {
    write(LogLevel::Warn, module, message);
}

void Log::error(std::string_view module, std::string_view message) {
    write(LogLevel::Error, module, message);
}

void Log::flush() {
    ILogSink* target = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_sinkMutex);
        target = g_sink.get();
    }
    if (target != nullptr) {
        target->flush();
    }
}

}  // namespace npide
