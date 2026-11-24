// SPDX-License-Identifier: MIT
// Redacting logger (SB-P02 / SV-13).
//
// Every record is sanitized *before* it is stored: the in-memory ring buffer,
// the optional log file and exported crash reports therefore never contain a
// credential. `LogRecord::rawMessage` is intentionally left empty - keeping the
// pre-sanitization text in memory would defeat the purpose of SV-13 (an audit
// that greps all diagnostics for `Secret999` / `tok_abc123` must find 0 hits).

#include "security/SanitizedLogger.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <fstream>
#include <functional>
#include <regex>
#include <sstream>
#include <system_error>

#include "core/PathUtil.hpp"
#include "core/StringUtil.hpp"

namespace npide {
namespace {

constexpr std::size_t kDefaultRingCapacity = 4096;
constexpr std::uint64_t kMaxLogFileBytes = 4ull * 1024 * 1024;  // rotate at 4 MiB

std::string FormatTimeNow() {
    const auto now = std::chrono::system_clock::now();
    const std::time_t seconds = std::chrono::system_clock::to_time_t(now);
    const auto millis =
        std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count() %
        1000;
    std::tm local{};
    if (::localtime_s(&local, &seconds) != 0) {
        std::tm fallback{};
        local = fallback;
    }
    char buffer[16] = {};
    const int written = std::snprintf(buffer, sizeof(buffer), "%02d:%02d:%02d.%03d",
                                      local.tm_hour, local.tm_min, local.tm_sec,
                                      static_cast<int>(millis));
    if (written <= 0) return "00:00:00.000";
    return std::string(buffer, static_cast<std::size_t>(written));
}

// Case-insensitive ECMAScript regex; compiled once, thread-safe after init.
const std::regex& RexAuthValue() {
    static const std::regex re(
        R"((auth(?:orization)?|proxy[_-]?authorization)(\s*[=:]\s*)((?:(?:bearer|basic|digest|negotiate|ntlm|token)\s+)?)("[^"]*"|'[^']*'|[^\s,;&"']+))",
        std::regex::icase | std::regex::optimize);
    return re;
}

const std::regex& RexSecretKeyValue() {
    static const std::regex re(
        R"(([A-Za-z0-9_.$\-]*(?:password|passwd|pwd|token|secret|api[-_]?key|apikey|credential|proxy)[A-Za-z0-9_.$\-]*)(\s*[=:]\s*)("[^"]*"|'[^']*'|[^\s,;&"']+))",
        std::regex::icase | std::regex::optimize);
    return re;
}

// Long options such as `--password hunter2` or `--api-key sk-123`.
const std::regex& RexSecretOption() {
    static const std::regex re(
        R"((--?(?:password|passwd|pwd|token|secret|api[-_]?key|apikey|authorization|credential|proxy))(\s+)([^\s]+))",
        std::regex::icase | std::regex::optimize);
    return re;
}

// scheme://user:password@host -> scheme://***:***@host
const std::regex& RexUrlUserInfo() {
    static const std::regex re(R"(([A-Za-z][A-Za-z0-9+.\-]*://)([^/\s@:]+):([^/\s@]+)@)");
    return re;
}

// scheme://token@host -> scheme://***@host (GitHub/GitLab token URLs)
const std::regex& RexUrlTokenOnly() {
    static const std::regex re(R"(([A-Za-z][A-Za-z0-9+.\-]*://)([^/\s@:]+)@)");
    return re;
}

// Bare bearer tokens outside an Authorization header.
const std::regex& RexBearerToken() {
    static const std::regex re(R"(\b([Bb]earer|[Bb]asic)\s+([A-Za-z0-9._\-+/=]{8,}))",
                               std::regex::optimize);
    return re;
}

// PEM private key blocks.
const std::regex& RexPrivateKeyBlock() {
    static const std::regex re(
        R"(-----BEGIN [A-Z0-9 ]*PRIVATE KEY-----[\s\S]*?-----END [A-Z0-9 ]*PRIVATE KEY-----)",
        std::regex::optimize);
    return re;
}

std::string RegexReplace(const std::string& input, const std::regex& re,
                         const char* replacement) {
    return std::regex_replace(input, re, replacement);
}

}  // namespace

// ===========================================================================
// Implementation
// ===========================================================================

struct SanitizedLogger::Impl {
    mutable std::mutex mutex;
    std::vector<LogRecord> ring;
    Size ringCapacity = kDefaultRingCapacity;
    Size ringHead = 0;  // next write position once the ring is full
    bool ringWrapped = false;
    LogLevel minimumLevel = LogLevel::Info;
    std::filesystem::path logPath;
    bool fileEnabled = false;
    std::ofstream file;
    std::uint64_t fileBytes = 0;
    std::uint64_t sinceFlushBytes = 0;
    std::string version = NPIDE_VERSION_STRING;  // UI-R6-04 single source

    void pushRecord(LogRecord record) {
        if (ringCapacity == 0) return;
        if (!ringWrapped && ring.size() < ringCapacity) {
            ring.push_back(std::move(record));
            return;
        }
        ring[ringHead] = std::move(record);
        ringHead = (ringHead + 1) % ringCapacity;
        ringWrapped = true;
    }

    void iterateRecords(const std::function<void(const LogRecord&)>& sink) const {
        if (!ringWrapped) {
            for (const LogRecord& record : ring) sink(record);
            return;
        }
        for (Size i = 0; i < ring.size(); ++i) {
            sink(ring[(ringHead + i) % ring.size()]);
        }
    }
};

SanitizedLogger::SanitizedLogger(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}

SanitizedLogger::~SanitizedLogger() = default;

std::unique_ptr<SanitizedLogger> SanitizedLogger::create(
    const std::filesystem::path& logDirectory, Size ringCapacity) {
    auto impl = std::make_unique<Impl>();
    impl->ringCapacity = ringCapacity == 0 ? kDefaultRingCapacity : ringCapacity;

    if (!logDirectory.empty()) {
        // Accept either the application base directory ("<base>/logs/...") or
        // the logs directory itself.
        const std::string leaf = str::ToLowerAscii(path::PathToUtf8(logDirectory.filename()));
        std::filesystem::path logsDir = logDirectory;
        if (leaf != "logs") {
            logsDir = logDirectory / "logs";
        }
        std::error_code ec;
        std::filesystem::create_directories(logsDir, ec);
        impl->logPath = logsDir / "NotePadLiteIDE.log";
        impl->fileEnabled = !ec;
        if (impl->fileEnabled) {
            impl->file.open(impl->logPath, std::ios::out | std::ios::app | std::ios::binary);
            impl->fileEnabled = impl->file.is_open();
            if (impl->fileEnabled) {
                const std::uint64_t size = std::filesystem::file_size(impl->logPath, ec);
                impl->fileBytes = ec ? 0 : size;
            }
        }
    }
    return std::unique_ptr<SanitizedLogger>(new SanitizedLogger(std::move(impl)));
}

std::string SanitizedLogger::sanitize(std::string_view text) {
    if (text.empty()) return {};

    std::string working(text);

    // 1. URL credentials (scheme://user:password@host).
    working = RegexReplace(working, RexUrlUserInfo(), "$1***:***@");
    // 2. Scheme bearer tokens embedded in URLs.
    working = RegexReplace(working, RexUrlTokenOnly(), "$1***@");
    // 3. Private key material never reaches a diagnostics file.
    working = RegexReplace(working, RexPrivateKeyBlock(), "[REDACTED PRIVATE KEY]");
    // 4. Authorization header values (keep key + auth scheme readable).
    working = RegexReplace(working, RexAuthValue(), "$1$2$3***");
    // 5. Long options: --password value / --api-key value.
    working = RegexReplace(working, RexSecretOption(), "$1$2***");
    // 6. Generic key=value / key: value pairs (key names stay readable).
    working = RegexReplace(working, RexSecretKeyValue(), "$1$2***");
    // 7. Standalone bearer tokens.
    working = RegexReplace(working, RexBearerToken(), "$1 ***");

    return working;
}

void SanitizedLogger::write(LogLevel level, std::string_view module, std::string_view message) {
    if (level < impl_->minimumLevel || impl_->minimumLevel == LogLevel::Off) {
        return;
    }
    if (level == LogLevel::Off) return;

    LogRecord record;
    record.time = FormatTimeNow();
    record.level = level;
    record.module.assign(module);
    record.message = sanitize(message);
    // rawMessage deliberately empty: see file header (SB-P02).

    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->pushRecord(std::move(record));
    if (impl_->ring.empty()) return;  // zero-capacity ring: memory-only no-op
    const LogRecord& stored = impl_->ringWrapped
                                  ? impl_->ring[(impl_->ringHead + impl_->ring.size() - 1) %
                                                impl_->ring.size()]
                                  : impl_->ring.back();

    if (impl_->fileEnabled && impl_->file.is_open()) {
        // Rotate before crossing the soft size limit so a runaway session does
        // not fill the user's disk (single .1 backup, oldest data dropped).
        if (impl_->fileBytes >= kMaxLogFileBytes) {
            impl_->file.close();
            std::error_code ec;
            const std::filesystem::path backup = path::PathToUtf8(impl_->logPath) + ".1";
            std::filesystem::remove(backup, ec);
            std::filesystem::rename(impl_->logPath, backup, ec);
            impl_->fileBytes = 0;
            impl_->file.open(impl_->logPath, std::ios::out | std::ios::trunc | std::ios::binary);
            if (!impl_->file.is_open()) {
                impl_->fileEnabled = false;
            }
        }
        if (impl_->file.is_open()) {
            std::ostringstream line;
            line << stored.time << " [" << ToString(stored.level) << "] " << stored.module << ": "
                 << stored.message << '\n';
            const std::string formatted = line.str();
            impl_->file.write(formatted.data(), static_cast<std::streamsize>(formatted.size()));
            impl_->fileBytes += formatted.size();
            impl_->sinceFlushBytes += formatted.size();
            if (level >= LogLevel::Warn || impl_->sinceFlushBytes >= 64 * 1024) {
                impl_->file.flush();
                impl_->sinceFlushBytes = 0;
            }
        }
    }
}

void SanitizedLogger::flush() {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (impl_->file.is_open()) impl_->file.flush();
}

std::vector<LogRecord> SanitizedLogger::recentRecords(Size maxRecords) const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    std::vector<LogRecord> all;
    impl_->iterateRecords([&all](const LogRecord& record) { all.push_back(record); });
    if (maxRecords == 0 || all.size() <= maxRecords) return all;
    return std::vector<LogRecord>(all.end() - static_cast<std::ptrdiff_t>(maxRecords), all.end());
}

std::string SanitizedLogger::recentText(Size maxRecords) const {
    const std::vector<LogRecord> records = recentRecords(maxRecords);
    std::ostringstream out;
    for (const LogRecord& record : records) {
        out << record.time << " [" << ToString(record.level) << "] " << record.module << ": "
            << record.message << '\n';
    }
    return out.str();
}

void SanitizedLogger::setFileLogging(bool enabled) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (enabled == impl_->fileEnabled) return;
    if (!enabled) {
        if (impl_->file.is_open()) impl_->file.close();
        impl_->fileEnabled = false;
        return;
    }
    if (impl_->logPath.empty()) return;
    std::error_code ec;
    std::filesystem::create_directories(impl_->logPath.parent_path(), ec);
    impl_->file.open(impl_->logPath, std::ios::out | std::ios::app | std::ios::binary);
    impl_->fileEnabled = impl_->file.is_open();
    if (impl_->fileEnabled) {
        const std::uint64_t size = std::filesystem::file_size(impl_->logPath, ec);
        impl_->fileBytes = ec ? 0 : size;
    }
}

bool SanitizedLogger::fileLogging() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->fileEnabled;
}

void SanitizedLogger::setMinimumLevel(LogLevel level) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->minimumLevel = level;
}

const std::filesystem::path& SanitizedLogger::logFilePath() const { return impl_->logPath; }

bool SanitizedLogger::exportReport(const std::filesystem::path& target,
                                   std::string* error) const {
    if (error != nullptr) error->clear();
    if (target.empty()) {
        if (error != nullptr) *error = "report target path is empty";
        return false;
    }
    std::error_code ec;
    if (target.has_parent_path()) {
        std::filesystem::create_directories(target.parent_path(), ec);
    }
    std::vector<LogRecord> records = recentRecords(impl_->ringCapacity);

    std::ostringstream report;
    report << "NotePad-LiteIDE diagnostics report\n";
    report << "generated: " << FormatTimeNow() << "\n";
    report << "records: " << records.size() << "\n";
    report << "log file: " << path::PathToUtf8(impl_->logPath) << "\n";
    report << "----------------------------------------\n";
    for (const LogRecord& record : records) {
        report << record.time << " [" << ToString(record.level) << "] " << record.module << ": "
               << record.message << '\n';
    }
    const std::string content = report.str();

    std::ofstream out(target, std::ios::out | std::ios::trunc | std::ios::binary);
    if (!out.is_open()) {
        if (error != nullptr) *error = "cannot open report file: " + path::PathToUtf8(target);
        return false;
    }
    out.write(content.data(), static_cast<std::streamsize>(content.size()));
    out.flush();
    if (!out.good()) {
        if (error != nullptr) *error = "failed to write report file: " + path::PathToUtf8(target);
        return false;
    }
    return true;
}

SanitizedLogger* InstallSanitizedLogging(const std::filesystem::path& logDirectory) {
    std::unique_ptr<SanitizedLogger> logger =
        SanitizedLogger::create(logDirectory, kDefaultRingCapacity);
    if (!logger) return nullptr;
    SanitizedLogger* raw = logger.get();
    Log::setSink(std::unique_ptr<ILogSink>(std::move(logger)));
    return raw;
}

}  // namespace npide
