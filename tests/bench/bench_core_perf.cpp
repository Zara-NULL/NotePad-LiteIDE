// SPDX-License-Identifier: MIT
// Release performance benchmarks for the core layer (AC-01 / NFR-01 / NFR-03).
//
// Run (Release build):
//   build/core-rel/tests/Release/npide_bench.exe "[bench-core]"
//   build/core-rel/tests/Release/npide_bench.exe "[bench-core]" -s   (Catch2 INFO)
//
// The benchmarks print raw `[bench-core] ...` lines to stdout so numbers are
// visible without a Catch2 reporter. Scratch files are created below the
// current working directory (workspace) and removed afterwards: %TEMP% may be
// read-only when the process runs inside a restricted sandbox.
#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "catch_amalgamated.hpp"
#include "core/Encoding.hpp"
#include "core/MappedFileLoader.hpp"
#include "core/PieceTable.hpp"
#include "core/TextCodec.hpp"

using namespace npide;

namespace {

using Clock = std::chrono::steady_clock;
namespace fs = std::filesystem;

double MsSince(Clock::time_point start) {
    return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
}

fs::path ScratchRoot() {
    std::error_code error;
    const fs::path root = fs::current_path(error) / L"npide-bench-core";
    if (!error) {
        fs::create_directories(root, error);
    }
    return error ? fs::path{} : root;
}

// One 1 MiB block with a newline every 64 bytes (16,384 lines per block).
std::string MakeLineBlock() {
    constexpr std::size_t kBlock = 1024 * 1024;
    std::string block(kBlock, 'x');
    for (std::size_t index = 63; index < kBlock; index += 64) {
        block[index] = '\n';
    }
    return block;
}

bool WriteLargeFile(const fs::path& path, const std::string& block, int blockCount) {
    std::ofstream stream(path, std::ios::binary | std::ios::trunc);
    if (!stream.good()) {
        return false;
    }
    for (int index = 0; index < blockCount; ++index) {
        stream.write(block.data(), static_cast<std::streamsize>(block.size()));
    }
    return stream.good();
}

double Median(std::vector<double> samples) {
    if (samples.empty()) {
        return 0.0;
    }
    std::sort(samples.begin(), samples.end());
    return samples[samples.size() / 2];
}

void PrintSamples(const char* label, const std::vector<double>& samples) {
    std::printf("[bench-core] %s samples_ms=", label);
    for (const double sample : samples) {
        std::printf("%.3f,", sample);
    }
    std::printf(" median=%.3f min=%.3f\n", Median(samples),
                samples.empty() ? 0.0 : *std::min_element(samples.begin(), samples.end()));
}

}  // namespace

TEST_CASE("bench-core: 100MB mapped load + lazy line index", "[.][bench-core]") {
    const fs::path root = ScratchRoot();
    REQUIRE_FALSE(root.empty());
    const fs::path file = root / L"bench_100mb.log";
    const std::string block = MakeLineBlock();
    REQUIRE(WriteLargeFile(file, block, 100));
    REQUIRE(fs::file_size(file) == 100ull * 1024ull * 1024ull);

    std::vector<double> loadSamples;
    std::vector<double> indexSamples;
    std::size_t lines = 0;
    double viewportUs = 0.0;
    double positionUs = 0.0;
    {
        // Keep the mapping alive for the viewport / position probes below.
        LoadedFile loaded;
        std::unique_ptr<PieceTable> table;
        for (int run = 0; run < 3; ++run) {
            std::string error;
            const auto loadStart = Clock::now();
            loaded = LoadFileBytes(WideToUtf8(file.wstring()), 8u * 1024u * 1024u, &error);
            REQUIRE(loaded.ok);
            REQUIRE(loaded.mapped);
            table = std::make_unique<PieceTable>(loaded.mapping);
            loadSamples.push_back(MsSince(loadStart));

            const auto indexStart = Clock::now();
            lines = table->lineCount();
            indexSamples.push_back(MsSince(indexStart));

            table.reset();
            loaded = LoadedFile{};
        }
        std::string error;
        loaded = LoadFileBytes(WideToUtf8(file.wstring()), 8u * 1024u * 1024u, &error);
        REQUIRE(loaded.ok);
        table = std::make_unique<PieceTable>(loaded.mapping);
        REQUIRE(table->lineCount() == lines);

        // Simulated scrolling: 2,000 viewport reads of 4 KiB at random places.
        std::uint64_t seed = 0x2545F4914F6CDD1Dull;
        std::string scratch;
        const auto viewportStart = Clock::now();
        for (int probe = 0; probe < 2000; ++probe) {
            seed = seed * 6364136223846793005ull + 1442695040888963407ull;
            const std::size_t offset = static_cast<std::size_t>(seed % (table->length() - 4096));
            scratch = table->textRange(offset, 4096);
        }
        viewportUs = MsSince(viewportStart) * 1000.0 / 2000.0;

        const auto positionStart = Clock::now();
        for (int probe = 0; probe < 20000; ++probe) {
            seed = seed * 6364136223846793005ull + 1442695040888963407ull;
            const Position position = table->positionAt(static_cast<std::size_t>(seed % table->length()));
            const std::size_t offset = table->offsetAt(position);
            (void)offset;
        }
        positionUs = MsSince(positionStart) * 1000.0 / 20000.0;
        REQUIRE_FALSE(scratch.empty());
    }

    const double loadMedian = Median(loadSamples);
    const double indexMedian = Median(indexSamples);
    const double totalMedian = loadMedian + indexMedian;
    const double coldTotal = loadSamples.front() + indexMedian;
    PrintSamples("100MB-load+construct", loadSamples);
    PrintSamples("100MB-lazy-line-index", indexSamples);
    std::printf("[bench-core] 100MB cold-first-open(load)=%.3f ms warm-load=%.3f ms\n",
                loadSamples.front(), loadMedian);
    std::printf(
        "[bench-core] 100MB total(load+index) median=%.3f ms cold-total=%.3f ms lines=%zu "
        "linesPerMs=%.0f viewportRead=%.1f us positionAt+offsetAt=%.2f us\n",
        totalMedian, coldTotal, lines,
        indexMedian > 0.0 ? static_cast<double>(lines) / indexMedian : 0.0, viewportUs,
        positionUs);
    CHECK(lines > 1'600'000);
    CHECK(loadMedian < 50.0);
    CHECK(indexMedian < 250.0);
    CHECK(coldTotal < 300.0);  // AC-01: 100 MB file scrollable within 300 ms
    CHECK(totalMedian < 300.0);
    CHECK(viewportUs < 100.0);

    std::error_code removeError;
    fs::remove(file, removeError);
}

TEST_CASE("bench-core: 10MB mapped load + lazy line index", "[.][bench-core]") {
    const fs::path root = ScratchRoot();
    REQUIRE_FALSE(root.empty());
    const fs::path file = root / L"bench_10mb.log";
    const std::string block = MakeLineBlock();
    REQUIRE(WriteLargeFile(file, block, 10));

    std::vector<double> loadSamples;
    std::vector<double> indexSamples;
    std::size_t lines = 0;
    for (int run = 0; run < 3; ++run) {
        std::string error;
        const auto loadStart = Clock::now();
        LoadedFile loaded = LoadFileBytes(WideToUtf8(file.wstring()), 8u * 1024u * 1024u, &error);
        REQUIRE(loaded.ok);
        REQUIRE(loaded.mapped);
        PieceTable table(loaded.mapping);
        loadSamples.push_back(MsSince(loadStart));
        const auto indexStart = Clock::now();
        lines = table.lineCount();
        indexSamples.push_back(MsSince(indexStart));
    }
    const double total = Median(loadSamples) + Median(indexSamples);
    PrintSamples("10MB-load+construct", loadSamples);
    PrintSamples("10MB-lazy-line-index", indexSamples);
    std::printf(
        "[bench-core] 10MB total(load+index) median=%.3f ms cold-total=%.3f ms lines=%zu\n",
        total, loadSamples.front() + Median(indexSamples), lines);
    CHECK(lines > 160'000);
    CHECK(total < 100.0);
    CHECK(loadSamples.front() + Median(indexSamples) < 100.0);

    std::error_code removeError;
    fs::remove(file, removeError);
}

TEST_CASE("bench-core: 1MB single line (long line protection)", "[.][bench-core]") {
    const fs::path root = ScratchRoot();
    REQUIRE_FALSE(root.empty());
    const fs::path file = root / L"bench_single_line.js";
    {
        std::ofstream stream(file, std::ios::binary | std::ios::trunc);
        std::string block(1024 * 1024, 'a');
        for (std::size_t index = 0; index < block.size(); index += 97) {
            block[index] = ' ';
        }
        stream.write(block.data(), static_cast<std::streamsize>(block.size()));
        stream.put('\n');
    }
    // 1 MiB of payload on a single logical line (plus final newline).
    REQUIRE(fs::file_size(file) == 1024 * 1024 + 1);

    std::vector<double> loadSamples;
    std::vector<double> indexSamples;
    std::size_t lines = 0;
    double windowUs = 0.0;
    bool mapped = false;
    for (int run = 0; run < 3; ++run) {
        std::string error;
        const auto loadStart = Clock::now();
        LoadedFile loaded = LoadFileBytes(WideToUtf8(file.wstring()), 8u * 1024u * 1024u, &error);
        REQUIRE(loaded.ok);
        mapped = loaded.mapped;
        std::unique_ptr<PieceTable> table =
            mapped ? std::make_unique<PieceTable>(loaded.mapping)
                   : std::make_unique<PieceTable>(loaded.smallText);
        loadSamples.push_back(MsSince(loadStart));
        const auto indexStart = Clock::now();
        lines = table->lineCount();
        indexSamples.push_back(MsSince(indexStart));
        REQUIRE(lines == 2);  // the single 1 MiB line + trailing empty line
        if (run == 2) {
            const auto windowStart = Clock::now();
            std::string scratch;
            for (int probe = 0; probe < 500; ++probe) {
                const std::size_t offset = static_cast<std::size_t>(probe) * 1973u;
                scratch = table->textRange(offset, 4096);
            }
            windowUs = MsSince(windowStart) * 1000.0 / 500.0;
            REQUIRE(scratch.size() == 4096);
        }
    }
    PrintSamples("1MB-single-line-load", loadSamples);
    const std::vector<double> warmLoads{loadSamples[1], loadSamples[2]};
    std::printf(
        "[bench-core] 1MB-single-line cold-load=%.3f ms warm-load=%.3f ms index=%.3f ms "
        "mapped=%d lines=%zu windowRead=%.1f us\n",
        loadSamples.front(), Median(warmLoads), Median(indexSamples), mapped ? 1 : 0, lines,
        windowUs);
    // NFR-03: a 1 MiB single-line (minified JS) file must stay responsive. The
    // line index is trivial here; the long line itself is rendered as a window.
    CHECK(*std::min_element(warmLoads.begin(), warmLoads.end()) < 20.0);
    CHECK(Median(indexSamples) < 5.0);
    CHECK(windowUs < 50.0);

    std::error_code removeError;
    fs::remove(file, removeError);
}

TEST_CASE("bench-core: GB18030 detection and decoding (10MB)", "[.][bench-core]") {
    // ~10 MB of UTF-8 Chinese log lines.
    std::string utf8;
    utf8.reserve(10ull * 1024 * 1024 + 4096);
    std::string line = "2026-11-23 12:00:00 INFO 中文日志行 unicode 汉字 mixed ascii 0123456789\n";
    while (utf8.size() < 10ull * 1024 * 1024) {
        utf8 += line;
    }
    std::string gb;
    std::string error;
    const auto encodeStart = Clock::now();
    REQUIRE(EncodeFromUtf8(utf8, EncodingKind::Gb18030, &gb, &error));
    const double encodeMs = MsSince(encodeStart);

    std::vector<double> detectSamples;
    std::vector<double> decodeSamples;
    for (int run = 0; run < 3; ++run) {
        const auto detectStart = Clock::now();
        bool hasBom = false;
        const EncodingKind detected = DetectEncoding(gb, &hasBom);
        detectSamples.push_back(MsSince(detectStart));
        CHECK(detected == EncodingKind::Gb18030);
        CHECK_FALSE(hasBom);
        const auto decodeStart = Clock::now();
        const DecodeResult decoded = DecodeToUtf8(gb);
        decodeSamples.push_back(MsSince(decodeStart));
        REQUIRE(decoded.ok);
        CHECK(decoded.meta.encoding == EncodingKind::Gb18030);
        CHECK(decoded.utf8.size() == utf8.size());
    }
    PrintSamples("GB18030-detect", detectSamples);
    PrintSamples("GB18030-decode", decodeSamples);
    std::printf(
        "[bench-core] GB18030 utf8=%zu bytes gb18030=%zu bytes encode=%.2f ms detect=%.3f ms "
        "decode=%.1f ms\n",
        utf8.size(), gb.size(), encodeMs, Median(detectSamples), Median(decodeSamples));
    CHECK(Median(detectSamples) < 50.0);
    CHECK(Median(decodeSamples) < 300.0);
    CHECK(encodeMs < 300.0);
}

TEST_CASE("bench-core: random insert / erase latency", "[.][bench-core]") {
    std::string content;
    content.reserve(1024 * 1024);
    for (int line = 0; line < 20000; ++line) {
        content += "int value";
        content += std::to_string(line);
        content += " = 0; // 中文 latency test\n";
    }
    PieceTable table(content);
    table.lineCount();
    std::uint64_t seed = 42;
    constexpr int kOperations = 2000;
    double totalMs = 0.0;
    for (int step = 0; step < kOperations; ++step) {
        seed = seed * 6364136223846793005ull + 1442695040888963407ull;
        const std::size_t offset = static_cast<std::size_t>(seed % (table.length() + 1));
        const auto start = Clock::now();
        if (step % 2 == 0) {
            table.insert(offset, "x");
        } else {
            const std::size_t length = std::min<std::size_t>(4, table.length() - offset);
            table.erase(offset, length);
        }
        totalMs += MsSince(start);
    }
    const double averageMs = totalMs / static_cast<double>(kOperations);
    std::printf("[bench-core] random insert/erase avg=%.4f ms/op (ops=%d)\n", averageMs,
                kOperations);
    CHECK(averageMs < 2.0);
    CHECK(table.undoDepth() > 0);
}
