// SPDX-License-Identifier: MIT
// v1.3.0 (SR-17 / SIZE-R8-01): lazy inflation of the embedded Tree-sitter parse
// tables into a heap block. See GrammarTableRuntime.h for the design contract.
//
// Compression is provided by the documented Windows Compression API
// (CreateDecompressor / Decompress / CloseDecompressor in Cabinet.dll, available
// since Windows 8), so the product ships no third-party decompressor code and no
// extra DLL next to the executable.
#include "grammar_rt/GrammarTableRuntime.h"

#include <windows.h>
#include <compressapi.h>

#include <cstdint>
#include <cstdlib>
#include <cstring>

namespace {

NpideTableLoadStats g_stats = {};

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

unsigned char *inflateBlock(const unsigned char *blob, size_t blobSize, size_t payloadBytes) {
    if (payloadBytes == 0) return nullptr;
    unsigned char *block = static_cast<unsigned char *>(::malloc(payloadBytes));
    if (block == nullptr) return nullptr;

    DECOMPRESSOR_HANDLE decompressor = nullptr;
    bool ok = false;
    if (::CreateDecompressor(COMPRESS_ALGORITHM_MSZIP, nullptr, &decompressor) != FALSE) {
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
                                size_t payloadBytes, void **blockSlot, volatile long *state) {
    if (state == nullptr || blob == nullptr || blockSlot == nullptr || payloadBytes == 0) {
        return nullptr;
    }
    for (;;) {
        const long current =
            ::InterlockedCompareExchange(state, NPIDE_TABLES_LOADING, NPIDE_TABLES_IDLE);
        if (current == NPIDE_TABLES_READY) return *blockSlot;
        if (current == NPIDE_TABLES_FAILED) return nullptr;
        if (current == NPIDE_TABLES_IDLE) break;  // this thread owns the load
        // Another thread is inflating: wait for it to publish the block. The
        // interlocked read is a full barrier, so the block pointer written before
        // the state change is visible once READY is observed.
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
    *blockSlot = block;
    setStat(&g_stats.lastMicros, nowMicros() - started);
    setStat(&g_stats.lastBlobBytes, static_cast<unsigned long long>(blobSize));
    setStat(&g_stats.lastPayloadBytes, static_cast<unsigned long long>(payloadBytes));
    ::InterlockedExchange(state, NPIDE_TABLES_READY);
    return block;
}

void npide_grammar_tables_stats(NpideTableLoadStats *out) {
    if (out == nullptr) return;
    out->attempts = g_stats.attempts;
    out->failures = g_stats.failures;
    out->lastMicros = g_stats.lastMicros;
    out->lastBlobBytes = g_stats.lastBlobBytes;
    out->lastPayloadBytes = g_stats.lastPayloadBytes;
}

void npide_grammar_tables_reset_stats(void) {
    g_stats.attempts = 0;
    g_stats.failures = 0;
    g_stats.lastMicros = 0;
    g_stats.lastBlobBytes = 0;
    g_stats.lastPayloadBytes = 0;
}
