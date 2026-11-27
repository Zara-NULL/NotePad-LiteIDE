# Changelog

All notable releases and engineering milestones for **NotePad-LiteIDE** (`NoteIDE`) are summarized below. Detailed verification logs and historical regression matrices live under [`docs/ACCEPTANCE.md`](docs/ACCEPTANCE.md).

## [1.4.5] - 2026-11-27

- **Binary Size & Startup Optimization (`RULE-PERF-SIZE-01`)**: Added pre-edit size/perf audit (`docs/PERF-SIZE-AUDIT.md`) and lazy LZMS embedded resource decompression, cutting EXE sizes by `-63.0 / -64.0 KB` down to `6,354.5 KB` (standalone) / `6,369.5 KB` (portable) and cold-start median to `94.63 ms`.
- **Removed Experimental Translucent/Mica Backend (`UX-DROP-MICA-01`)**: Retired `experimentalMica` UI setting, `D3D11`/`DXGI`/`DirectComposition` swap-chain links (`17 -> 15` pure system DLL imports), keeping solid hardware/software `ID2D1HwndRenderTarget` plus dark title bar & rounded corners while ignoring legacy `config.json` keys cleanly.
- **Security & Concurrency Hardening (`LIVE-R14-*`)**: Canonical longest-existing-ancestor traversal against junction/symlink escapes on new-file/parent creation; prevented off-UI inline execution in `queueUiTask`; eliminated quiet last-tab focus stealing; bound single-file project scans to `LiveAgentBridge`; aligned `4-16 MiB` / `>16 MiB` prechecks to `-32002`; preserved `Ctrl+Z` agent hint; wiped tokens via `SecureZeroMemory`.

## [1.4.4] - 2026-11-27

- **Live Agent Bridge Protocol & Safety Fixes (`LIVE-R13-*`)**:
  - Added auto-open/load, new-file creation, and recursive parent creation for `editor/open`, `editor/applyEdits`, `fs/write_text_file`, and `editor/save`.
  - Fixed `ide/status` `openTabs` schema to emit `{uri, path, revision, dirty, languageId}` objects and explicit `activeTab: null`.
  - Fixed `Utf16ColumnToByteColumn` exponential offset bug (`byte = cursor`) and `kLiveAgentEndOfDocument` end-of-file replacement.
  - Replaced stack-reference captures in `RunHostTask` and `--acp-attach` with `std::shared_ptr` state + `abandoned` cancellation guards.
  - Enforced `WorkspaceTrust`, `permissionMode`, non-modal quiet document ops, `FILE_FLAG_FIRST_PIPE_INSTANCE`, protected `D:P(A;;GA;;;OW)` ACLs, folder-switch/close bridge lifecycle sync, and EOF `notifyChange` for LSP.

## [1.4.3] - 2026-11-26

- **External Live-Agent Interface (`EXT-AGENT-01`)**: Added opt-in (`externalAgentApi`) local Named Pipe server (`LiveAgentBridge`) + CLI `--acp-attach` stdio bridge for foreground/background agent-assisted editing with single-step `Ctrl+Z` undo transactions and `expectedRevision` optimistic concurrency.
- **12th Audit Fixes**: Cleared stale `selectedProfile` env inheritance on manual program edits; fixed MSVC linker flag ordering in `AppendLegacyFlag`; added quote-aware TOML table header detection; deduplicated ACP failure diagnostics and guarded QuickJump IME start/end composition.

## [1.4.2] - 2026-11-26

- Fixed DirectWrite `measureHeight`/`measureText` missing `SetWordWrapping` causing ACP chat bubble truncation; surfaced ACP `stderr` + exit code diagnostics; upgraded `trustPolicy` lifetime to `std::shared_ptr`; added controlled per-profile `env`.
- Implemented true top-layer dropdown overlays for all 7 `ToolchainDialog` enum/toolchain fields, LSP `ProcessGeneration` restart isolation, and `/LIBPATH:` migration.

## [1.4.1] - 2026-11-25

- Recovered ~245 KB binary budget (`6,240 KB`), added ACP auto-discovery + quick-settings bar, hardened `--acp-server` L1/L2/L3 trust enforcement, fixed TOML edge slicing and `QuickJumpPopup` column layout.

## [1.4.0] - 2026-11-25

- Added code folding scroll synchronization, full TOML 1.0 lexer/structural support, Windows LSP transport hardening, custom build presets, dual-mode ACP support, and adaptive benchmarks.
