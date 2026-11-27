# Contributing to NotePad-LiteIDE

Thank you for your interest in contributing to **NotePad-LiteIDE** (`NoteIDE`)!

## Prerequisites (Windows)

- **OS**: Windows 10/11 (x64)
- **Compiler**: Visual Studio 2022 or newer with MSVC C++20 toolset & Windows SDK (10.0.22621+ / 10.0.26100+)
- **Build**: CMake 3.24+ & Ninja / MSBuild

## Building & Running Tests

```powershell
# Configure (Release with unit tests enabled)
cmake -S . -B build/release -G "Visual Studio 17 2022" -A x64 -DNPIDE_BUILD_TESTS=ON

# Build
cmake --build build/release --config Release --parallel

# Run full test suite
ctest --test-dir build/release -C Release --output-on-failure
```

To build Debug or AddressSanitizer checks:

```powershell
cmake -S . -B build/asan -G "Visual Studio 17 2022" -A x64 -DNPIDE_BUILD_TESTS=ON -DNPIDE_ENABLE_ASAN=ON
cmake --build build/asan --config RelWithDebInfo --parallel
ctest --test-dir build/asan -C RelWithDebInfo --output-on-failure
```

## Strict Engineering Rules

Before opening a Pull Request, please verify all project invariants:

1. **Size & Performance Pre-Check (`RULE-PERF-SIZE-01`)**:
   - Inspect binary footprint impact and allocation/copy paths **before** landing new features.
   - Release `standalone` and `portable` executables must stay **at or below `6,500 KB`** (static `/MT` CRT).
   - Keep cold startup `< 150 ms` and idle working set `< 30 MB` (`npide_bench`).
2. **Zero Network Libraries (`RED-11`)**: Never introduce Winsock, WinHTTP, WinINet, or HTTP client dependencies.
3. **No `cmd.exe` Spawning (`RED-05`)**: Use `ProcessRunner` / `CreateProcessW` directly without shell wrappers.
4. **No Personal Paths or Secrets**: Do not hardcode user directories (`C:\Users\...`, custom drive mounts) in source, scripts, or test fixtures.
5. **Clean Working Tree**: Keep build outputs under `build/` and packaging artifacts under `dist/` (never commit `_logs/`, `userdata/`, or `*.pdb`/`*.obj`).

## Pull Request Checklist

- [ ] Added or updated unit/UI/security regression tests (`tests/`)
- [ ] Debug / Release / ASan `ctest` pass cleanly
- [ ] Verified Release binary size `<= 6,500 KB` and zero network DLL imports
- [ ] Updated `docs/ACCEPTANCE.md` / `CHANGELOG.md` when user-visible behavior changes
