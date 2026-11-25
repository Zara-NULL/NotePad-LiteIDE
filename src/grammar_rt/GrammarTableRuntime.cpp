// SPDX-License-Identifier: MIT
// v1.3.0 (SR-17 / SIZE-R8-01): lazy inflation of the embedded Tree-sitter parse
// tables into a heap block.
// v1.4.0 (SR-19 / CORE-R9-02): the TSLanguage patch now runs inside this unit's
// single-owner critical section (prepare callback) and all diagnostics counters
// are accessed atomically.
//
// Compression is provided by the documented Windows Compression API
// (CreateDecompressor / Decompress / CloseDecompressor in Cabinet.dll; the table
// payload uses COMPRESS_ALGORITHM_LZMS, available since Windows 10 1809), so the
// product ships no third-party decompressor code and no extra DLL next to the
// executable.
#include "grammar_rt/GrammarTableRuntime.h"

#include <windows.h>
#include <compressapi.h>

#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <cstring>

namespace {

NpideTableLoadStats g_stats = {};
// v1.4.1 (CORE-R10-01 / BR-91): the diagnostic "last inflated block" is
// published atomically; concurrent first-use of two different grammars used
// to race on this plain pointer (data race, UB).
std::atomic<void *> g_lastBlock{nullptr};

unsigned long long nowMicros() {
    LARGE_INTEGER frequency = {};
    LARGE_INTEGER counter = {};
    ::QueryPerformanceFrequency(&frequency);
    ::QueryPerformanceCounter(&counter);
    if (frequency.QuadPart == 0) return 0;
    return static_cast<unsigned long long>(counter.QuadPart) * 1000000ULL /
           static_cast<unsigned long long>(frequency.QuadPart);
}

void addStat(unsigned long long *slot, unsigned long long delta) {
    ::InterlockedExchangeAdd64(reinterpret_cast<volatile LONG64 *>(slot),
                               static_cast<LONG64>(delta));
}

void setStat(unsigned long long *slot, unsigned long long value) {
    ::InterlockedExchange64(reinterpret_cast<volatile LONG64 *>(slot), static_cast<LONG64>(value));
}

// v1.4.0 (SR-19): atomic read (InterlockedCompareExchange64 with equal operands
// is a full-barrier load on x64).
unsigned long long readStat(unsigned long long *slot) {
    return static_cast<unsigned long long>(::InterlockedCompareExchange64(
        reinterpret_cast<volatile LONG64 *>(slot), 0, 0));
}

unsigned char *inflateBlock(const unsigned char *blob, size_t blobSize, size_t payloadBytes) {
    if (payloadBytes == 0) return nullptr;
    unsigned char *block = static_cast<unsigned char *>(::malloc(payloadBytes));
    if (block == nullptr) return nullptr;

    DECOMPRESSOR_HANDLE decompressor = nullptr;
    bool ok = false;
    if (::CreateDecompressor(COMPRESS_ALGORITHM_LZMS, nullptr, &decompressor) != FALSE) {
        SIZE_T written = 0;
        if (::Decompress(decompressor, blob, blobSize, block, payloadBytes, &written) != FALSE &&
            written == payloadBytes) {
            ok = true;
        }
        ::CloseDecompressor(decompressor);
    }
    if (!ok) {
        ::free(block);
        return nullptr;
    }
    return block;
}

}  // namespace

void *npide_grammar_load_tables(const unsigned char *blob, size_t blobSize,
                                size_t payloadBytes, void **blockSlot, volatile long *state,
                                NpidePrepareLanguageFn prepare, void *context) {
    if (state == nullptr || blob == nullptr || blockSlot == nullptr || payloadBytes == 0) {
        return nullptr;
    }
    for (;;) {
        const long current =
            ::InterlockedCompareExchange(state, NPIDE_TABLES_LOADING, NPIDE_TABLES_IDLE);
        if (current == NPIDE_TABLES_READY) return *blockSlot;
        if (current == NPIDE_TABLES_FAILED) return nullptr;
        if (current == NPIDE_TABLES_IDLE) break;  // this thread owns the load
        // Another thread is inflating/patching: wait for it to publish the block.
        // The interlocked read is a full barrier, so once READY is observed the
        // block pointer *and* the prepared language patch are visible.
        ::SwitchToThread();
        const long observed =
            ::InterlockedCompareExchange(state, NPIDE_TABLES_READY, NPIDE_TABLES_READY);
        if (observed == NPIDE_TABLES_READY) return *blockSlot;
        if (observed == NPIDE_TABLES_FAILED) return nullptr;
    }

    addStat(&g_stats.attempts, 1);
    const unsigned long long started = nowMicros();
    unsigned char *block = inflateBlock(blob, blobSize, payloadBytes);
    if (block == nullptr) {
        addStat(&g_stats.failures, 1);
        ::InterlockedExchange(state, NPIDE_TABLES_FAILED);
        return nullptr;
    }
    // v1.4.0 (SR-19): patch the language copy while we still own the critical
    // section. No other thread can observe READY (and therefore the tables) until
    // the patch is complete.
    if (prepare != nullptr) prepare(block, context);
    *blockSlot = block;
    g_lastBlock.store(block, std::memory_order_release);
    setStat(&g_stats.lastMicros, nowMicros() - started);
    setStat(&g_stats.lastBlobBytes, static_cast<unsigned long long>(blobSize));
    setStat(&g_stats.lastPayloadBytes, static_cast<unsigned long long>(payloadBytes));
    ::InterlockedExchange(state, NPIDE_TABLES_READY);  // release publication
    return block;
}

void *npide_grammar_tables_last_block(void) {
    return g_lastBlock.load(std::memory_order_acquire);
}

void npide_grammar_tables_stats(NpideTableLoadStats *out) {
    if (out == nullptr) return;
    out->attempts = readStat(&g_stats.attempts);
    out->failures = readStat(&g_stats.failures);
    out->lastMicros = readStat(&g_stats.lastMicros);
    out->lastBlobBytes = readStat(&g_stats.lastBlobBytes);
    out->lastPayloadBytes = readStat(&g_stats.lastPayloadBytes);
}

void npide_grammar_tables_reset_stats(void) {
    // CAS loops keep the reset atomic with respect to concurrent updates.
    setStat(&g_stats.attempts, 0);
    setStat(&g_stats.failures, 0);
    setStat(&g_stats.lastMicros, 0);
    setStat(&g_stats.lastBlobBytes, 0);
    setStat(&g_stats.lastPayloadBytes, 0);
}
