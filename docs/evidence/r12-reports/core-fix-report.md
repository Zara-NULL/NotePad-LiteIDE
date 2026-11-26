# v1.4.3 十二次审查 — core-fix 工作包报告（T0.2 / T0.3 / T1.1）

| 项 | 内容 |
|---|---|
| 任务 | `task-57`（`T0.2` + `T0.3` + `T1.1`） |
| Owner | `core-fix` |
| 依据 | `47-十二次审查-漏洞报告单.md` §2.1/§2.2、`48-十二次审查-修改意见.md` §1.2/§1.3/§2.1、`49-十二次审查-修改任务表.md` T0.2/T0.3/T1.1、`50-十二次审查-修改需求单.md` `BR-103`/`BR-104`/`SR-30`/`RAC-94`/`RAC-95`/`RAC-96` |
| 仓库基线 | `b9ff9a3`（v1.4.2），工作树保留 lead 预置的 `Settings::externalAgentApi`、CMake 1.4.3、scripts 清理 |
| 结论 | **3/3 任务完成**：`BUILD-R12-01` / `LSP-R12-01` / `TOML-R12-01` 全部修复并有回归用例；`npide_test_core` + `npide_test_intel` 真实 ctest 2/2 PASS |

---

## 1. 缺陷核实（修复前 HEAD 代码实证）

三处缺陷均在修复前的 `HEAD` 源码中真实存在，与漏洞报告单描述一致：

### 1.1 BUILD-R12-01 — `Settings::AppendLegacyFlag()` 前缀规则吞并链接器参数（P1）

- `src/core/Settings.cpp`（HEAD L480-L489）通用前 2 字符 `/I`、`/D` 分支先于 `linkSwitch` 判定：
  - L480-L483：`token[0]=='/' && (token[1]=='I'||'i')` → `includeDirs.push_back(token.substr(2))`
  - L485-L489：`token[0]=='/' && token != "/DEBUG" && token != "/DEBUG:FULL" && token != "/DEBUG:FASTLINK" && (token[1]=='D'||'d')` → `defines.push_back(token.substr(2))`
- 而完整链接器识别 `linkSwitch` 在 HEAD L497-L514（`/IMPLIB:` L501、`/INCREMENTAL` L505、`/DEFAULTLIB:` L504、`/DYNAMICBASE` L506、`/DEBUG` L500），全部在通用分支之后，成为死代码。
- 实测拆分结果：`/IMPLIB:out.lib` → includeDirs `MPLIB:out.lib`；`/INCREMENTAL:NO` → `NCREMENTAL:NO`；`/DEFAULTLIB:user32.lib` → defines `EFAULTLIB:user32.lib`；`/DYNAMICBASE` → defines `YNAMICBASE`；小写 `/debug` → defines `debug`。缺陷成立。

### 1.2 LSP-R12-01 — `LspClient::start()` 无锁 reset + 非原子 initializeId（P2）

- `src/intelligence/LspClient.cpp`（HEAD L627）：`impl_->generations.begin();` 后直接 `impl_->decoder.reset();`，未持 `decoderMutex`；而 `onOutput()`（HEAD L537）在 `decoderMutex` 下 append/next，`stop()`（HEAD L793-L795）也在锁内 reset —— 仅 `start()` 例外。
- `Impl::initializeId`（HEAD L202）为裸 `int`；HEAD L690 在 `ProcessRunner::start()`（HEAD L662，已拉起读线程）之后才 `impl_->initializeId = ...`；`handleResponse()`（HEAD L395）在池线程裸读 `message.id == initializeId`。写后读时序竞态成立。

### 1.3 TOML-R12-01 — `LooksLikeTomlTableHeader()` 非引号感知（P2）

- `src/core/LanguageId.cpp`（HEAD L525-L555）：L533 仅对 `arrayTable` 检查逗号；L536 `body.find('.', segmentStart)` 不看引号直接按 `.` 劈分。
- 结果：合法 `["a.b"]` / `[["a.b"]]` 被撕成 `"a`、`b"` 判 false（误拒）；`["a", "b"]`（1D JSON 字符串数组）无逗号校验、整段以 `"` 起止而被放行为表头；`["]` / `[']` 因 `segment.size()==1` 时 `front()==back()==引号` 也通过。缺陷成立。

---

## 2. 修复内容

### 2.1 T0.2 `BUILD-R12-01` / `BR-103` / `RAC-94`（P1）

文件：`src/core/Settings.cpp`（仅 `AppendLegacyFlag()` 及其上方两个本地判定函数）

1. 新增 `MatchesMsvcLinkSwitch()`（`/LINK` 前缀之外的全部完整 MSVC 链接开关，全部 `StartsWithI` 大小写不敏感）：`/IMPLIB:`、`/INCREMENTAL`、`/DEFAULTLIB:`、`/NODEFAULTLIB:`、`/DYNAMICBASE`、`/NXCOMPAT`、`/DEBUG`（自动覆盖 `:FULL`/`:FASTLINK` 及 `/debug` 等任意大小写）、`/SUBSYSTEM:`、`/MACHINE:`、`/OUT:`、`/OPT:`、`/PDB:`、`/WHOLEARCHIVE`、`/ENTRY:`、`/LTCG`、`/LARGEADDRESSAWARE`、`/MANIFEST`、`/DELAYLOAD:`、`/DEF:`、`/DLL`、`/INCLUDE:`、`/IGNORE:`、`/IMPORT:`、`/EXPORT:`、`/MERGE:`、`/STACK:`、`/ALIGN:`、`/BASE:`、`/HEAP:`、`/ORDER:`、`/VERSION:`、`/SAFESEH`、`/RELEASE`、`/FIXED`、`/FORCE`、`/VERBOSE`、`/TLBID:`、`/ERRORREPORT:`、`/INFERASANLIBS`。
2. 新增 `MatchesGnuLinkFlag()`：`-Wl,`、`-Xlinker`、`--out`、`-static`、`-shared`、`-mwindows`、`-municode` 归链接。
3. 判定顺序重排为：`/link`/`-link` 精确丢弃（**提前到 `-l` 库规则之前**，否则 `-link` 会被拆成库 `ink`）→ `/LIBPATH:` 专用 `libraryDirs` 分支 → `/link` 前缀 + 完整 MSVC/GNU 链接开关统一进 `extraLinkFlags` 并 `return` → 通用的 `-l`/`-L`/`-I`/`-D`、`/I`、`/D` 单字母规则 → `*.lib/*.a/*.dll` → `extraCompileFlags`。
4. 删除原 `/DEBUG` 三个硬编码字面量守卫与末尾已成为死代码的 `linkSwitch` 大条件。

> 说明：`/LIBPATH:` 仍走 `libraryDirs`（BUILD-R11-01 的既有正确行为，`npide_test_core` 既有断言要求其不得进 `extraLinkFlags`），但已象 §1.2 要求“位于通用前 2 字符规则之前”；本次把 5 项 `BUILD-R12-01` 参数全部改判为 `extraLinkFlags`。

回归用例：`tests/unit/core_build_preset_test.cpp` 新增
`MSVC linker switches win over the generic /I and /D prefixes (BUILD-R12-01)`（tag `[r12]`）：
- 5 项 `"/IMPLIB:out.lib /INCREMENTAL:NO /DEFAULTLIB:user32.lib /DYNAMICBASE /debug"` 100% 落入 `extraLinkFlags`（且保留原始大小写），`includeDirs.empty()`、`defines.empty()`、`extraCompileFlags.empty()`；
- 追加大小写不敏感 + `:FULL`/`:FASTLINK` + `/NXCOMPAT`/`/DLL`；
- 反向验证 `/Iextra`、`/DEXTRA=1` 仍进 `includeDirs`/`defines`，`/LIBPATH:` 仍进 `libraryDirs` 且不进 `extraLinkFlags`。

### 2.2 T0.3 `LSP-R12-01` / `SR-30` / `RAC-96`（P2）

文件：`src/intelligence/LspClient.cpp`（`LspClient.hpp` 无需改动）

1. `start()` 中 `impl_->decoder.reset()` 包进 `std::lock_guard<std::mutex> lock(impl_->decoderMutex)`，与 `onOutput()` / `stop()` 的加锁不变量一致。
2. `Impl::initializeId` 由 `int` 改为 `std::atomic<int>{0}`；`start()` 在 `ProcessRunner::start()` **之前** `nextId.fetch_add(1)` 后 `store(initializeId, std::memory_order_release)`，之后 `send()` 使用局部 `initializeId`；`handleResponse()` 只做 `initializeId.load(std::memory_order_acquire)`，全文件已无裸读写（`grep initializeId` 仅 5 处：声明 1、load 1、fetch/store 2、send 1）。

回归用例：`tests/unit/intel_lsp_transport.cpp` 新增
`concurrent LspClient start / first response / stop cycles are race free (LSP-R12-01)`（tag `[r12]`）：
- 4 个独立 `LspClient` 同时（各自线程）真实拉起 mock LSP 子进程 → 等待首个 `initialize` 响应（Ready）→ 每个客户端再发一次真实请求并等待响应；
- 4 个客户端并发 `stop()`（decoder reset 与池回调竞争的窗口），断言全部 `Stopped`、`crashCount()==0`；
- 每轮再做“start 后立即并发 stop、不等握手”的阶段，专门覆盖 initialize 响应在 decoder reset 前仍在飞行中的时序；
- 2 轮循环，共 16 次真实子进程启停。

### 2.3 T1.1 `TOML-R12-01` / `BR-104` / `RAC-95`（P2）

文件：`src/core/LanguageId.cpp`（新增 `ValidTomlKeySegment()`，重写 `LooksLikeTomlTableHeader()`）

1. 引号感知线性状态机跟踪 `"..."`（含 `\"` 转义）与 `'...'`：
   - 引号内 `.` 不分段 → `["a.b"]`、`[["a.b"]]`、`['c.d'.e]` 完整保留；
   - 引号外遇 `,` 立即 false → 拒绝 `["a", "b"]`、`["a","b"]`、`[["a", "b"]]` 等 1D/2D JSON 字符串数组；
   - 引号未闭合 / 双引号尾随裸 `\` → false。
2. 每段键校验：裸键 `[A-Za-z0-9_-]+`；带引号键要求 `size()>=2` 且闭合，双引号内不得出现未转义 `"`，单引号内不得出现 `'` → 拒绝 `["]`、`[']`、`["a"b]`；允许 TOML 合法的空引号键 `[""]` 与转义引号键 `["a\"b"]`。
3. 外层 `[[...]]` 对称括号校验、`[[abc]` 拒绝等 TOML-R11-01 行为保持不变。

回归用例：`tests/unit/core_language_r9_test.cpp` 新增
`quoted dotted table headers are TOML and JSON string arrays are not (RAC-95)`（tag `[r12]`）：
- 正向：`[["a.b"]]`、`["a.b"]` + 值行、`['c.d'.e]` + 值行、`["a.b"."c.d"]`、`["a\"b"]`、`[a.b.c]`、`[[table]]`、`[[tool.features]]` → `LanguageId::Toml`；
- 反向：`["a", "b"]`、`["a","b"]`、`[["a", "b"]]`、`["]`、`[']`、`["a"b]` → 非 Toml（PlainText）；`[a..b]`（空段）→ 非 Toml。

> 说明：无后缀内容仍沿用既有保守策略（必须“真实表头 + TOML 值行”或 `[[array-of-table]]` 才判 Toml），因此 **单独的** `["a.b"]` 表头（同时是合法 JSON 1 元素字符串数组）不会被判 Toml，测试中如实固化该边界；`["a.b"]` 带值行/`[["a.b"]]` 均正确判 Toml，与 `RAC-95`“不误判 JSON 字符串数组”的同一门禁自洽。

---

## 3. 构建与测试（真实运行，未编造）

### 3.1 环境与配置

```bash
cd "/d/DSh workspace/NotePad-LiteIDE"
export PATH="/d/VS2026/VS2026/Common7/IDE/CommonExtensions/Microsoft/CMake/CMake/bin:$PATH"
export NPIDE_PYTHON="$(python -c 'import sys;print(sys.executable)')"   # C:/Users/31162/AppData/Local/hermes/hermes-agent/venv/Scripts/python.exe
cmake -S . -B build/corefix -G "Visual Studio 18 2026" -A x64 -DNPIDE_BUILD_TESTS=ON \
  -DNPIDE_GRAMMAR_P1=ON -DNPIDE_GRAMMAR_COMPRESS=ON -DCMAKE_CONFIGURATION_TYPES=Debug \
  -DNPIDE_PYTHON="$NPIDE_PYTHON"
# Configured: NotePad-LiteIDE 1.4.3 / generator Visual Studio 18 2026 / tests ON / ASan OFF
```

构建（一次一个 target，`--parallel 4`）：

```bash
cmake --build build/corefix --config Debug --parallel 4 --target npide_test_core   # 成功
cmake --build build/corefix --config Debug --parallel 4 --target npide_test_intel  # 成功
```

### 3.2 真实 ctest 摘要

```text
Test project D:/DSh workspace/NotePad-LiteIDE/build/corefix
    Start 1: npide_test_core
1/2 Test #1: npide_test_core ..................   Passed   21.30 sec
    Start 4: npide_test_intel
2/2 Test #4: npide_test_intel .................   Passed   21.77 sec

100% tests passed, 0 tests failed out of 2

Total Test time (real) =  43.10 sec
```

命令：

```bash
ctest --test-dir build/corefix -C Debug -R "npide_test_core|npide_test_intel" --output-on-failure
```

### 3.3 用例规模与定向用例

```text
npide_test_core : All tests passed (967734 assertions in 129 test cases)
npide_test_intel: test cases: 167 | 155 passed | 12 skipped
                  assertions: 9626 | 9626 passed | 0 skipped
```

定向 RAC 用例（直接运行二进制，真实通过）：

```text
build/corefix/tests/Debug/npide_test_core.exe "[r12]"  -> All tests passed (46 assertions in 2 test cases)
build/corefix/tests/Debug/npide_test_intel.exe "[r12]" -> All tests passed (46 assertions in 1 test case)
```

（`[r12]` = `BUILD-R12-01` 设置迁移用例 + `RAC-95` TOML 双向边界用例 + `LSP-R12-01` 并发启停/首响应用例。）

---

## 4. 约束与边界确认

- **未执行**任何 `git commit / checkout / reset`；未改版本号、未改 `CMakeLists.txt`/CMake 配置、未启动 GUI、未执行 `cargo`。
- 写作用域严格限定：`src/core/Settings.cpp`（仅 `AppendLegacyFlag` 区域及上方两个判定 helper）、`src/intelligence/LspClient.cpp`、`src/core/LanguageId.cpp`、`tests/unit/core_build_preset_test.cpp`、`tests/unit/core_language_r9_test.cpp`、`tests/unit/intel_lsp_transport.cpp`；`LspClient.hpp` 无改动。
- lead 预置的 `AcpSettings::externalAgentApi` 区域未触碰；工作树中其他 agent 的改动（AgentPanel/MainWindow/App/docs 等）未触碰。
- 本工作包只做了 Debug 构建；`RAC-96` 的 “ASan 0 竞态” 需在整体 ASan 门禁中复跑（并发用例已按 ASan 可检出的时序设计，Debug 下 2/2 目标全绿）。
- `/LIBPATH:` 归属与单独 `["a.b"]` 表头的保守判定见 §2.1 / §2.3 的专门说明（均为保持既有已闭环门禁不被回退）。

## 5. 变更文件清单

| 文件 | 变更 |
|---|---|
| `src/core/Settings.cpp` | `+MatchesMsvcLinkSwitch`、`+MatchesGnuLinkFlag`、重排 `AppendLegacyFlag` 优先级（T0.2） |
| `src/intelligence/LspClient.cpp` | `decoder.reset()` 入锁、`initializeId` 原子化并在 `ProcessRunner::start` 前写入（T0.3） |
| `src/core/LanguageId.cpp` | `+ValidTomlKeySegment`、`LooksLikeTomlTableHeader` 改引号感知状态机（T1.1） |
| `tests/unit/core_build_preset_test.cpp` | `+BUILD-R12-01` 链接参数迁移断言（RAC-94） |
| `tests/unit/core_language_r9_test.cpp` | `+RAC-95` TOML 引号表头双向边界用例 |
| `tests/unit/intel_lsp_transport.cpp` | `+LSP-R12-01` 并发启动/首响应/停止用例（RAC-96） |
