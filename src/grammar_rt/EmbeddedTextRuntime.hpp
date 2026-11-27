// SPDX-License-Identifier: MIT
// v1.4.5 (RAC-106 / SR-38): runtime support for lazily inflated embedded text.
//
// The build pipeline (cmake/GenerateQueries.cmake +
// src/grammar_rt/build_tools/npide_pack_generated.cpp) keeps the embedded
// generated data compressed in .rdata:
//   * the tree-sitter highlight/tags/folds query bundles
//     (npide_generated_queries.cpp), and
//   * the declarative *.syntax.json rule bundle (npide_generated_syntax_data.cpp).
// Each bundle is inflated exactly once, on first use, into a process-lifetime
// std::string; callers receive a std::string_view over that stable storage, i.e.
// the exact same value/lifetime semantics as the previous inline raw-string
// constants (zero functional loss, byte-for-byte identical payload).
//
// Lazy by design: a plain-text session never touches these bundles, so startup
// and idle memory are unchanged. Decompression uses the documented Windows
// Compression API (COMPRESS_ALGORITHM_LZMS from Cabinet.dll), which the product
// already imports for the v1.3.0 Tree-sitter parse-table pipeline (see
// GrammarTableRuntime.h), so no third-party decoder is shipped.
#pragma once

#include <windows.h>
#include <compressapi.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace npide::embedded {

// Diagnostics for tests / first-use latency reporting.
struct TextBundleStats {
    unsigned long long attempts = 0;
    unsigned long long failures = 0;
    unsigned long long lastMicros = 0;
    unsigned long long lastBlobBytes = 0;
    unsigned long long lastPayloadBytes = 0;
};

namespace detail {

inline std::atomic<unsigned long long> g_textAttempts{0};
inline std::atomic<unsigned long long> g_textFailures{0};
inline std::atomic<unsigned long long> g_textLastMicros{0};
inline std::atomic<unsigned long long> g_textLastBlobBytes{0};
inline std::atomic<unsigned long long> g_textLastPayloadBytes{0};

inline unsigned long long textNowMicros() {
    LARGE_INTEGER frequency = {};
    LARGE_INTEGER counter = {};
    ::QueryPerformanceFrequency(&frequency);
    ::QueryPerformanceCounter(&counter);
    if (frequency.QuadPart == 0) return 0;
    return static_cast<unsigned long long>(counter.QuadPart) * 1000000ULL /
           static_cast<unsigned long long>(frequency.QuadPart);
}

// Inflates one LZMS stream into `payload` (exactly payloadBytes). Never throws;
// returns false and leaves the payload empty on any failure (fail-closed).
inline bool inflateTextBundle(const unsigned char* blob, std::size_t blobSize,
                              std::size_t payloadBytes, std::string* payload) {
    if (blob == nullptr || blobSize == 0 || payloadBytes == 0 || payload == nullptr) {
        return false;
    }
    DECOMPRESSOR_HANDLE decompressor = nullptr;
    if (::CreateDecompressor(COMPRESS_ALGORITHM_LZMS, nullptr, &decompressor) == FALSE) {
        return false;
    }
    payload->resize(payloadBytes);
    SIZE_T written = 0;
    const BOOL ok =
        ::Decompress(decompressor, blob, blobSize, payload->data(), payloadBytes, &written);
    ::CloseDecompressor(decompressor);
    if (ok == FALSE || written != payloadBytes) {
        payload->clear();
        return false;
    }
    return true;
}

}  // namespace detail

inline void embeddedTextStats(TextBundleStats* out) {
    if (out == nullptr) return;
    out->attempts = detail::g_textAttempts.load(std::memory_order_relaxed);
    out->failures = detail::g_textFailures.load(std::memory_order_relaxed);
    out->lastMicros = detail::g_textLastMicros.load(std::memory_order_relaxed);
    out->lastBlobBytes = detail::g_textLastBlobBytes.load(std::memory_order_relaxed);
    out->lastPayloadBytes = detail::g_textLastPayloadBytes.load(std::memory_order_relaxed);
}

inline void resetEmbeddedTextStats() {
    detail::g_textAttempts.store(0, std::memory_order_relaxed);
    detail::g_textFailures.store(0, std::memory_order_relaxed);
    detail::g_textLastMicros.store(0, std::memory_order_relaxed);
    detail::g_textLastBlobBytes.store(0, std::memory_order_relaxed);
    detail::g_textLastPayloadBytes.store(0, std::memory_order_relaxed);
}

// One compressed bundle. Construct it in a function-local `static const` so the
// first caller triggers the inflation and every later caller reuses the same
// process-lifetime string. Thread-safe (single-owner inflate + waiters), and
// idempotent: concurrent first calls never inflate twice and never observe a
// partially written payload.
class LazyCompressedText {
public:
    LazyCompressedText(const unsigned char* blob, std::size_t blobSize,
                       std::size_t payloadBytes) noexcept
        : blob_(blob), blobSize_(blobSize), payloadBytes_(payloadBytes) {}

    LazyCompressedText(const LazyCompressedText&) = delete;
    LazyCompressedText& operator=(const LazyCompressedText&) = delete;

    // Empty view when inflation failed (fail-closed); otherwise stable for the
    // whole process lifetime.
    std::string_view view() const {
        const long state = state_.load(std::memory_order_acquire);
        if (state == kReady) return text_;
        if (state == kFailed) return {};
        return const_cast<LazyCompressedText*>(this)->loadOnce();
    }

    bool failed() const { return state_.load(std::memory_order_acquire) == kFailed; }

private:
    enum : long { kIdle = 0, kLoading = 1, kReady = 2, kFailed = -1 };

    std::string_view loadOnce() {
        long expected = kIdle;
        if (!state_.compare_exchange_strong(expected, kLoading, std::memory_order_acq_rel)) {
            // Another thread owns the inflate: wait for it to publish the result
            // (the acquire loads make the string contents visible afterwards).
            while (state_.load(std::memory_order_acquire) == kLoading) ::SwitchToThread();
            return state_.load(std::memory_order_acquire) == kReady ? std::string_view(text_)
                                                                    : std::string_view{};
        }
        detail::g_textAttempts.fetch_add(1, std::memory_order_relaxed);
        const unsigned long long started = detail::textNowMicros();
        if (!detail::inflateTextBundle(blob_, blobSize_, payloadBytes_, &text_)) {
            detail::g_textFailures.fetch_add(1, std::memory_order_relaxed);
            ::OutputDebugStringA(
                "npide: embedded text bundle inflation failed (LZMS/Cabinet)\n");
            state_.store(kFailed, std::memory_order_release);
            return {};
        }
        detail::g_textLastMicros.store(detail::textNowMicros() - started,
                                       std::memory_order_relaxed);
        detail::g_textLastBlobBytes.store(static_cast<unsigned long long>(blobSize_),
                                          std::memory_order_relaxed);
        detail::g_textLastPayloadBytes.store(static_cast<unsigned long long>(payloadBytes_),
                                             std::memory_order_relaxed);
        state_.store(kReady, std::memory_order_release);
        return text_;
    }

    const unsigned char* blob_ = nullptr;
    std::size_t blobSize_ = 0;
    std::size_t payloadBytes_ = 0;
    mutable std::atomic<long> state_{kIdle};
    mutable std::string text_;
};

}  // namespace npide::embedded
