// SPDX-License-Identifier: MIT
// v1.3.0 (SR-17 / SIZE-R8-01): runtime support for lazily inflated Tree-sitter
// parse tables.
//
// Every vendored grammar keeps its large constant tables (parse table, lex
// modes, parse actions, ...) out of the executable image. The build-time dumper
// serialises those tables in declaration order, compresses the payload with the
// Windows Compression API (MSZIP) and embeds the result; this unit inflates the
// payload once, on first request for that grammar, into a single heap block.
//
// Heap (instead of a static .bss array) matters for memory: uninitialised image
// data would be committed by the PE loader even if the language is never used,
// which added ~13 MB of private commit to a v1.2.0 startup. With a heap block the
// commit only happens when a language is actually opened, so a plain-text user
// pays nothing.
//
// The tables are reconstructed byte-for-byte, therefore the runtime behaviour of
// every grammar is unchanged (zero functional loss).
#pragma once

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

// Shared load-state values (stored in a `volatile long` next to the grammar).
#define NPIDE_TABLES_IDLE 0L
#define NPIDE_TABLES_LOADING 1L
#define NPIDE_TABLES_READY 2L
#define NPIDE_TABLES_FAILED (-1L)

// v1.4.0 (SR-19): the grammar's TSLanguage patch runs inside the loader's
// single-owner critical section, before the READY state is published. `block`
// points at the inflated payload; `context` is the caller-supplied pointer.
typedef void (*NpidePrepareLanguageFn)(void *block, void *context);

typedef struct NpideTableLoadStats {
    unsigned long long attempts;
    unsigned long long failures;
    unsigned long long lastMicros;       // wall time of the last successful load
    unsigned long long lastBlobBytes;    // compressed payload size
    unsigned long long lastPayloadBytes; // inflated table bytes
} NpideTableLoadStats;

// Inflates `blob` (MSZIP stream produced by the build-time dumper) into one heap
// block of exactly `payloadBytes` bytes on first use and returns it. The block is
// owned by this runtime (never freed; the grammar keeps using it for the process
// lifetime). `blockSlot` caches the block, `state` must be a zero-initialised long
// unique to the grammar. Thread-safe and idempotent: concurrent callers wait for
// the first inflate instead of racing it. `prepare` (optional) runs inside the
// single-owner critical section before READY is published, so every waiter sees a
// fully patched language. Returns NULL on failure (fail-closed).
void *npide_grammar_load_tables(const unsigned char *blob, size_t blobSize,
                                size_t payloadBytes, void **blockSlot,
                                volatile long *state, NpidePrepareLanguageFn prepare,
                                void *context);

// Test/diagnostic: returns the most recently inflated block (or NULL) so tests can
// assert 16-byte table alignment.
void *npide_grammar_tables_last_block(void);

// Diagnostics for tests / first-use latency reporting.
void npide_grammar_tables_stats(NpideTableLoadStats *out);
void npide_grammar_tables_reset_stats(void);

#ifdef __cplusplus
}
#endif
