// SPDX-License-Identifier: MIT
// Reset-safe hard limits. Everything that protects against DoS / massive IO
// (SB-D03, SB-I02, SB-I03, SB-C02) reads its threshold from here.
#pragma once

#include <cstddef>

namespace npide::limits {

// ---- text / editor -------------------------------------------------------
inline constexpr std::size_t kLargeFileBytes = 20ull * 1024 * 1024;      // > 20 MB
inline constexpr std::size_t kLargeFileLines = 500'000;                  // > 500k lines
inline constexpr std::size_t kLongLineBytes = 100ull * 1024;             // > 100 KB
inline constexpr std::size_t kMaxAstDepth = 256;                         // nested nodes
inline constexpr double kParseBudgetMs = 40.0;                           // per frame
inline constexpr std::size_t kMaxUndoGroups = 100'000;
inline constexpr std::size_t kMaxFileLoadBytes = 2ull * 1024 * 1024 * 1024;  // 2 GB hard cap

// ---- snapshots / search --------------------------------------------------
inline constexpr std::size_t kSnapshotCopyThreshold = 8ull * 1024 * 1024;  // copy-on-demand
inline constexpr std::size_t kSearchMaxResults = 20'000;
inline constexpr std::size_t kWorkspaceSearchMaxFileBytes = 8ull * 1024 * 1024;
inline constexpr std::size_t kWorkspaceSearchMaxFiles = 200'000;

// ---- project / workspace scanning ---------------------------------------
inline constexpr int kMaxProjectRootDepth = 5;                            // SB-I02
inline constexpr std::size_t kMaxIndexedFiles = 30'000;                   // SB-D03
inline constexpr std::size_t kSymbolIndexMaxFileBytes = 2ull * 1024 * 1024;
inline constexpr std::size_t kFileTreeMaxEntries = 100'000;

// ---- toolchain probing / build -----------------------------------------
inline constexpr std::uint32_t kProbeTimeoutMs = 3'000;                   // SB-C02
inline constexpr std::uint32_t kVersionProbeTimeoutMs = 3'000;
inline constexpr std::uint32_t kSnapshotCaptureTimeoutMs = 30'000;        // SB-C03
inline constexpr std::uint32_t kBuildTimeoutDefaultMs = 10 * 60 * 1000;
inline constexpr std::uint32_t kJobMemoryLimitMb = 4096;
inline constexpr std::size_t kMaxProbeOutputBytes = 256 * 1024;

// ---- LSP ----------------------------------------------------------------
inline constexpr std::uint32_t kLspReadyTimeoutMs = 15'000;
// T2.2 / SR-21 (LSP-R9-02): the old 1536 MB Job Object *hard commit* cap killed
// Roslyn (csharp-ls / OmniSharp) and V8 (pyright / typescript-language-server)
// servers with an OOM right after startup, which then tripped the crash circuit
// breaker. 4096 MB matches kJobMemoryLimitMb (the regular toolchain hard cap)
// and stays a bounded hard limit, so a runaway server is still terminated.
inline constexpr std::uint32_t kLspMemorySoftLimitMb = 4096;
inline constexpr int kLspCrashCircuitThreshold = 3;                       // RSK-05
inline constexpr std::uint32_t kLspCrashCircuitWindowMs = 60'000;
inline constexpr std::size_t kLspMaxMessageBytes = 64ull * 1024 * 1024;

// ---- UI / interaction ---------------------------------------------------
inline constexpr int kCaretBlinkMs = 530;
inline constexpr std::size_t kCompletionMaxItems = 64;
inline constexpr std::uint32_t kBreadcrumbDebounceMs = 20;               // FR-21
inline constexpr std::uint32_t kDraftDebounceMs = 1200;                  // WAL drafts
inline constexpr std::uint32_t kExternalChangePollMs = 400;

// ---- ACP (v1.4.0 SR-22 / ACP-R9-01) ---------------------------------------
// Agent Client Protocol runs over local NDJSON stdio only (RED-11: zero
// network). These bounds defend the client/server loops against a hostile or
// broken agent exactly like Limits.hpp defends the LSP transport.
inline constexpr std::size_t kAcpMaxLineBytes = 4ull * 1024 * 1024;   // one NDJSON frame
inline constexpr std::size_t kAcpMaxFileBytes = 8ull * 1024 * 1024;   // fs read/write payload
inline constexpr std::uint32_t kAcpMemoryLimitMb = 4096;              // agent Job Object cap
inline constexpr int kAcpMaxTerminals = 4;                            // live terminal/create
inline constexpr int kAcpCrashCircuitThreshold = 3;                   // restarts per window
inline constexpr std::uint32_t kAcpCrashCircuitWindowMs = 120'000;
inline constexpr std::uint32_t kAcpInitializeTimeoutMs = 20'000;
inline constexpr std::uint32_t kAcpRequestTimeoutMs = 30'000;
inline constexpr std::uint32_t kAcpPromptTimeoutMs = 10 * 60 * 1000;
inline constexpr std::size_t kAcpMaxSessionUpdates = 100'000;         // streamed chunks

}  // namespace npide::limits
