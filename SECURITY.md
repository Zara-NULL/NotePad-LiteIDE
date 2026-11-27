# Security Policy

## Supported Versions

| Version | Supported | Notes |
| --- | --- | --- |
| `1.4.x` (latest) | Yes | Active security & bugfix baseline (`<= 6,500 KB` Zero-Network Win32/D2D build) |
| `< 1.4.0` | No | Please upgrade to the latest `1.4.x` release |

## Security Architecture & Invariants

NotePad-LiteIDE enforces strict local-first and defense-in-depth invariants:

1. **Zero Network Stack (`RED-11`)**: Both `standalone` and `portable` executables prohibit linking or importing Winsock/HTTP libraries (`WS2_32.dll`, `WSOCK32.dll`, `WININET.dll`, `WINHTTP.dll`, `URLMON.dll`).
2. **No Shell Injection (`RED-05`)**: Child processes (toolchains, LSP servers, ACP agents) are launched directly via `CreateProcessW` with explicit argument arrays (`cmd.exe /c` and `ShellExecute*` are forbidden).
3. **3-Tier Trust Model (`L1 / L2 / L3`)**: Official system paths (`L1`), user-curated tool paths with safe Windows DACLs (`L2`), and untrusted / world-writable locations (`L3`, requiring explicit human confirmation before execution).
4. **Local Live-Agent Bridge (`EXT-AGENT-01`)**: Disabled by default (`externalAgentApi: false`). Uses local overlapped Named Pipes with protected owner-only ACLs (`D:P(A;;GA;;;OW)`), 256-bit random per-instance session tokens (`BCryptGenRandom`), and workspace boundary confinement (`ResolveWorkspacePath` + `WorkspaceTrust`).
5. **PE Hardening**: Compiled with `/MT` static CRT, ASLR (`/DYNAMICBASE`), high-entropy VA (`/HIGHENTROPYVA`), DEP (`/NXCOMPAT`), `/GS`, and Control Flow Guard (`/GUARD:CF`).

## Reporting a Vulnerability

Please **do not** open a public GitHub issue for security vulnerabilities (such as workspace escapes, ACP/LSP injection, DACL bypasses, or UAF/memory safety bugs).

Instead, report privately via GitHub **Security Advisories** (*Security* tab -> *Report a vulnerability*) with:
- Affected version (`Help -> About` or `NotePadLiteIDE.exe --print-version`)
- Minimal reproduction steps or sanitized JSON-RPC / config snippet
- Observed impact and expected invariant

We aim to acknowledge reports within 72 hours and include verified fixes + regression tests in the next `1.4.x` release.
