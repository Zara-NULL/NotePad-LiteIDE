// SPDX-License-Identifier: MIT
// SanitizedLogger / SB-P02 / SV-13 unittest + adversarial credential audit.

#include <windows.h>

#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "catch_amalgamated.hpp"
#include "core/Log.hpp"
#include "sec_test_support.hpp"
#include "security/SanitizedLogger.hpp"

using npide::ILogSink;
using npide::Log;
using npide::NullLogSink;
using npide::SanitizedLogger;
using npide::test::CountOccurrences;
using npide::test::ReadTextFile;
using npide::test::SetEnvironmentVariableUtf8;
using npide::test::TempDirectory;

namespace {

struct RedactionCase {
    const char* input;
    const char* forbidden;
    const char* mustContain;
};

}  // namespace

TEST_CASE("SanitizedLogger redacts credential values but keeps key names", "[security][logger]") {
    const std::vector<RedactionCase> cases = {
        {"password=hunter2", "hunter2", "password="},
        {"passwd: s3cr3t!", "s3cr3t!", "passwd:"},
        {"PWD=C:\\Users\\alice\\private", "alice\\private", "PWD"},
        {"TEST_API_TOKEN=tok_abc123", "tok_abc123", "TEST_API_TOKEN="},
        {"api_key=sk_live_123456", "sk_live_123456", "api_key="},
        {"apiKey: superSecretValue", "superSecretValue", "apiKey:"},
        {"secret = \"quoted secret value\"", "quoted secret value", "secret"},
        {"credential=deadbeefcafe", "deadbeefcafe", "credential="},
        {"--password hunter2", "hunter2", "--password"},
        {"--api-key=sk_live_zzz", "sk_live_zzz", "--api-key"},
        {"Authorization: Bearer abcdef123456789", "abcdef123456789", "Authorization"},
        {"authorization=Basic QWxhZGRpbjpvcGVuIHNlc2FtZQ==", "QWxhZGRpbjpvcGVuIHNlc2FtZQ==",
         "authorization"},
        {"HTTP_PROXY=http://alice:Secret999@127.0.0.1:8888", "Secret999", "HTTP_PROXY"},
        {"git clone https://bob:Pa55w0rd@github.com/x/y.git", "Pa55w0rd", "github.com"},
        {"https://ghp_tokenabcd1234@github.com/x/y.git", "ghp_tokenabcd1234", "github.com"},
    };
    for (const RedactionCase& item : cases) {
        const std::string sanitized = SanitizedLogger::sanitize(item.input);
        INFO("input: " << item.input << " sanitized: " << sanitized);
        CHECK(CountOccurrences(sanitized, item.forbidden) == 0);
        CHECK(sanitized.find(item.mustContain) != std::string::npos);
        CHECK(sanitized.find("***") != std::string::npos);
    }
}

TEST_CASE("SanitizedLogger keeps ordinary prose intact", "[security][logger]") {
    CHECK(SanitizedLogger::sanitize("opened C:\\work\\main.cpp in 3 ms") ==
          "opened C:\\work\\main.cpp in 3 ms");
    CHECK(SanitizedLogger::sanitize("https://github.com/example/project") ==
          "https://github.com/example/project");
    CHECK(SanitizedLogger::sanitize("build finished: 42 warnings") ==
          "build finished: 42 warnings");
    CHECK(SanitizedLogger::sanitize("") == "");
}

TEST_CASE("SanitizedLogger ring buffer is bounded and ordered", "[security][logger]") {
    TempDirectory temp;
    auto logger = SanitizedLogger::create(temp.path(), 8);
    REQUIRE(logger != nullptr);
    logger->setFileLogging(false);

    for (int i = 0; i < 20; ++i) {
        logger->write(npide::LogLevel::Info, "ring", "msg-" + std::to_string(i));
    }
    const std::vector<npide::LogRecord> records = logger->recentRecords(100);
    REQUIRE(records.size() == 8);
    CHECK(records.back().message == "msg-19");
    CHECK(records.front().message == "msg-12");

    const std::vector<npide::LogRecord> lastThree = logger->recentRecords(3);
    REQUIRE(lastThree.size() == 3);
    CHECK(lastThree.front().message == "msg-17");
    CHECK(lastThree.back().message == "msg-19");

    const std::string text = logger->recentText(2);
    CHECK(text.find("msg-18") != std::string::npos);
    CHECK(text.find("msg-19") != std::string::npos);
    CHECK(text.find("msg-16") == std::string::npos);

    // Minimum level filtering.
    logger->write(npide::LogLevel::Debug, "ring", "debug-hidden");
    CHECK(logger->recentText(100).find("debug-hidden") == std::string::npos);
    logger->setMinimumLevel(npide::LogLevel::Trace);
    logger->write(npide::LogLevel::Debug, "ring", "debug-visible");
    CHECK(logger->recentText(100).find("debug-visible") != std::string::npos);
}

TEST_CASE("SanitizedLogger writes a redacted file log and export report", "[security][logger]") {
    TempDirectory temp;
    auto logger = SanitizedLogger::create(temp.path(), 256);
    REQUIRE(logger != nullptr);
    CHECK(logger->fileLogging());
    CHECK(logger->logFilePath().filename() == L"NotePadLiteIDE.log");
    CHECK(logger->logFilePath().parent_path().filename() == L"logs");

    logger->write(npide::LogLevel::Info, "auth", "user password=hunter2 token=tok_abc123");
    logger->write(npide::LogLevel::Warn, "proxy",
                  "HTTP_PROXY=http://alice:Secret999@127.0.0.1:8888");
    logger->flush();

    const std::string fileText = ReadTextFile(logger->logFilePath());
    REQUIRE_FALSE(fileText.empty());
    CHECK(CountOccurrences(fileText, "hunter2") == 0);
    CHECK(CountOccurrences(fileText, "tok_abc123") == 0);
    CHECK(CountOccurrences(fileText, "Secret999") == 0);
    CHECK(fileText.find("***") != std::string::npos);
    CHECK(fileText.find("warn") != std::string::npos);

    std::string error;
    const std::filesystem::path report = temp.path() / L"diagnostics.txt";
    REQUIRE(logger->exportReport(report, &error));
    CHECK(error.empty());
    const std::string reportText = ReadTextFile(report);
    REQUIRE_FALSE(reportText.empty());
    CHECK(CountOccurrences(reportText, "hunter2") == 0);
    CHECK(CountOccurrences(reportText, "tok_abc123") == 0);
    CHECK(CountOccurrences(reportText, "Secret999") == 0);
    CHECK(reportText.find("records: 2") != std::string::npos);

    logger->setFileLogging(false);
    CHECK_FALSE(logger->fileLogging());
}

// SV-13: inject HTTP_PROXY with a password and TEST_API_TOKEN, trigger the
// environment-construction log path, then grep every log surface for the raw
// secrets. The audit requires exactly 0 hits.
TEST_CASE("SV-13 diagnostics and export report contain zero raw credentials",
          "[security][sv13][adversarial]") {
    TempDirectory temp;
    SetEnvironmentVariableUtf8("HTTP_PROXY", "http://alice:Secret999@127.0.0.1:8888");
    SetEnvironmentVariableUtf8("TEST_API_TOKEN", "tok_abc123");

    const std::string proxy = npide::test::GetEnvironmentVariableUtf8("HTTP_PROXY");
    const std::string token = npide::test::GetEnvironmentVariableUtf8("TEST_API_TOKEN");
    REQUIRE(proxy.find("Secret999") != std::string::npos);
    REQUIRE(token == "tok_abc123");

    SanitizedLogger* logger = npide::InstallSanitizedLogging(temp.path());
    REQUIRE(logger != nullptr);

    // Simulated environment-block construction logging (SB-C03).
    Log::info("toolchain", "environment block: HTTP_PROXY=" + proxy);
    Log::info("toolchain", "environment block: TEST_API_TOKEN=" + token);
    Log::warn("toolchain", "proxy configuration " + proxy + " applied");
    Log::error("toolchain", "HTTP_PROXY=" + proxy + " TEST_API_TOKEN=" + token + " rejected");
    Log::flush();

    const std::string diagnostics = logger->recentText(1024);
    CHECK(CountOccurrences(diagnostics, "Secret999") == 0);
    CHECK(CountOccurrences(diagnostics, "tok_abc123") == 0);
    CHECK(diagnostics.find("***") != std::string::npos);

    const std::string fileLog = ReadTextFile(logger->logFilePath());
    CHECK(CountOccurrences(fileLog, "Secret999") == 0);
    CHECK(CountOccurrences(fileLog, "tok_abc123") == 0);

    std::string error;
    const std::filesystem::path report = temp.path() / L"crash-report.txt";
    REQUIRE(logger->exportReport(report, &error));
    const std::string reportText = ReadTextFile(report);
    CHECK(reportText.size() > 64);
    CHECK(CountOccurrences(reportText, "Secret999") == 0);
    CHECK(CountOccurrences(reportText, "tok_abc123") == 0);

    Log::setSink(std::make_unique<NullLogSink>());
    SetEnvironmentVariableUtf8("HTTP_PROXY", "");
    SetEnvironmentVariableUtf8("TEST_API_TOKEN", "");
}

TEST_CASE("SanitizedLogger is thread safe", "[security][logger][threads]") {
    TempDirectory temp;
    auto logger = SanitizedLogger::create(temp.path(), 512);
    REQUIRE(logger != nullptr);
    logger->setFileLogging(false);

    std::vector<std::thread> workers;
    for (int threadIndex = 0; threadIndex < 4; ++threadIndex) {
        workers.emplace_back([&logger, threadIndex] {
            for (int i = 0; i < 200; ++i) {
                logger->write(npide::LogLevel::Info, "thread",
                              "t" + std::to_string(threadIndex) + " password=secret-" +
                                  std::to_string(i));
            }
        });
    }
    for (std::thread& worker : workers) worker.join();

    const std::vector<npide::LogRecord> records = logger->recentRecords(1000);
    CHECK(records.size() == 512);
    const std::string text = logger->recentText(1000);
    CHECK(text.find("secret-0") == std::string::npos);
    CHECK(text.find("password=***") != std::string::npos);
}

TEST_CASE("SanitizedLogger rotates the file log at its size cap", "[security][logger]") {
    TempDirectory temp;
    // Pre-fill the log path beyond the 4 MiB rotation threshold so a single
    // write triggers the rollover without generating megabytes of records.
    const std::filesystem::path logsDir = temp.path() / L"logs";
    std::error_code ec;
    std::filesystem::create_directories(logsDir, ec);
    const char newline = static_cast<char>(10);
    std::string prefill(5u * 1024u * 1024u, static_cast<char>(120));
    prefill += newline;
    prefill += "password=hunter2";
    prefill += newline;
    REQUIRE(npide::test::WriteTextFile(logsDir / L"NotePadLiteIDE.log", prefill));

    auto logger = SanitizedLogger::create(temp.path(), 64);
    REQUIRE(logger != nullptr);
    REQUIRE(logger->fileLogging());
    logger->write(npide::LogLevel::Info, "rotate", "after rollover");
    logger->flush();

    const std::filesystem::path backup = std::filesystem::path(logger->logFilePath().string() + ".1");
    CHECK(std::filesystem::exists(backup));
    CHECK(std::filesystem::exists(logger->logFilePath()));
    CHECK(std::filesystem::file_size(logger->logFilePath()) < 1024u * 1024u);
    CHECK(CountOccurrences(ReadTextFile(logger->logFilePath()), "hunter2") == 0);
}

TEST_CASE("SanitizedLogger exportReport reports failures", "[security][logger]") {
    TempDirectory temp;
    auto logger = SanitizedLogger::create(temp.path(), 16);
    REQUIRE(logger != nullptr);
    logger->setFileLogging(false);
    std::string error;
    const std::filesystem::path directoryTarget = temp.path() / L"report-dir";
    std::error_code ec;
    std::filesystem::create_directories(directoryTarget, ec);
    CHECK_FALSE(logger->exportReport(directoryTarget, &error));
    CHECK_FALSE(error.empty());
    CHECK_FALSE(logger->exportReport(std::filesystem::path(), &error));
    CHECK_FALSE(error.empty());
}

// v1.0.1 R2.2 / SR-07: log/report paths with Chinese names stay intact.
TEST_CASE("SanitizedLogger writes Chinese log and report paths", "[security][logger][utf8]") {
    TempDirectory temp;
    const std::filesystem::path chineseDir = temp.path() / L"日志 目录";
    std::error_code ec;
    std::filesystem::create_directories(chineseDir, ec);
    REQUIRE(std::filesystem::is_directory(chineseDir));

    auto logger = SanitizedLogger::create(chineseDir, 64);
    REQUIRE(logger != nullptr);
    logger->write(npide::LogLevel::Info, "模块", "中文消息 token=tok_abc123");
    logger->flush();
    CHECK(npide::test::PathToUtf8(logger->logFilePath()).find("日志 目录") !=
          std::string::npos);
    const std::string logText = npide::test::ReadTextFile(logger->logFilePath());
    CHECK(logText.find("中文消息") != std::string::npos);
    CHECK(logText.find("tok_abc123") == std::string::npos);

    std::string error;
    const std::filesystem::path report = chineseDir / L"诊断 报告.txt";
    REQUIRE(logger->exportReport(report, &error));
    CHECK(error.empty());
    const std::string reportText = npide::test::ReadTextFile(report);
    CHECK(reportText.find("中文消息") != std::string::npos);
    CHECK(reportText.find("日志 目录") != std::string::npos);
}
