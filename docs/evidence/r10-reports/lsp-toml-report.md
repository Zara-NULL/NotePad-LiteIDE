# 十次审查整改 — lsp-toml 工作包报告（T0.1 / T0.2 / T0.3 / T3.3）

- **工作包**：lsp-toml（崩溃/UAF/SBOM/TOML 嗅探/LSP 熔断）
- **共享任务**：`task-48`（owner: lsp-toml，已 claim）
- **仓库**：`D:\DSh workspace\NotePad-LiteIDE`，git HEAD = `0d79423` = **v1.4.0**（未 commit / 未改版本号；工作树含其它工作包的在途改动）
- **依据**：`39-十次审查-漏洞报告单.md` §2.1/§2.2（TOML-R10-01、LSP-R10-01、TOML-R10-02、LSP-R10-02、SBOM-R10-01）、`40-十次审查-修改意见.md` §2.1/§2.2/§2.3.1、`41-十次审查-修改任务表.md` T0.1/T0.2/T0.3/T3.3、`42-十次审查-修改需求单.md` SR-23 / BR-81 / BR-89 / RAC-71 / RAC-79 / RAC-80 / RAC-81
- **报告时间**：2026-11-26（本地，Asia/Hong_Kong）

---

## 1. 缺陷核实结论（改前 HEAD=0d79423 源码实证，全部属实）

| 编号 | 报告描述 | HEAD 证据（已逐条阅读确认） | 结论 |
|---|---|---|---|
| TOML-R10-01 | `scanTomlTemporal()` 非法时间返回 `npos`(SIZE_MAX) → `emitSpan` 越界读 | `HighlightMapper.cpp#L658-L660` 本地时间分支 `return scanTime(start);`，`scanTime` 失败返回 `std::string_view::npos`（L633/635/637 等）；调用点 `#L1291-L1298` 仅 `if (temporalEnd > i)`；`emitSpan` `#L468-L491` 直接 `for (i=start; i<end; ++i) text[i]`，`end=SIZE_MAX` 必越界 | **属实** |
| TOML-R10-02 | 单行 `'...'` 跨行 + `PrefixLooksLikeToml` 劫持无后缀 Dockerfile/Make/Shell + Breadcrumb 边角 | `HighlightMapper.cpp#L410-L414` `text.find('\'', quote+1)`（跨行）；`DocumentAnalyzer.cpp#L332-L335` 同样 `text.find`；`LanguageId.cpp#L605` `... \|\| sawTomlValue;` 且 TOML 判定在 Dockerfile/Make 之前（旧 L703-L716）；`#L571-L573` `[[...]]` 不校验即 `return true`；`BreadcrumbTracker.cpp` `parseHeader` 不剥 `#` 注释、不校验括号/裸键、`#L1156-L1158` 只更新 `tables.back()`、Yaml 分支内 `#L1200-L1216` 的 Toml 分支不可达 | **属实** |
| LSP-R10-01 | `LspClient` `unique_ptr<Impl>` + 裸 `Impl*` 异步回调 → UAF | `LspClient.hpp#L115` `std::unique_ptr<Impl> impl_;`；`LspClient.cpp#L644-L645` `[impl = impl_.get()]`；`stop()` `#L741-L761` 只 `job.reset()`（join 读线程），不等待 `ProcessRunner` 投递到线程池的 `onExit`；析构函数 `#L588` 直接 `stop()` | **属实** |
| LSP-R10-01b | `terminateAfter()` 缺 `stdoutQueue->abort()` | `ProcessRunner.cpp#L1323-L1338` 只 `TerminateJobObject/TerminateProcess`，未像 `CancelProcess`（`#L1217-L1229`）那样先 abort 有界队列 | **属实** |
| SBOM-R10-01 | `gen_sbom.sh` `IFS=` 回归 → 21 行全空 / MISSING | `tools/gen_sbom.sh#L50` `while IFS= read -r name hashfield url`；改前 `docs/SBOM.md` 实测 **21 行 MISSING、版本列为空、SHA256 列为空**（`Select-String -Pattern MISSING` = 21） | **属实** |
| LSP-R10-02 | 熔断计数随 `LspClient` 重建归零 / `restartLanguage()` 无文档默认 trusted=true / 策略空 workspaceRoots / LspPanel 配色与 paint 内刷新 | `LspClient.cpp` `crashTimes` 在 Impl（`#L191-L193`）→ `LspManager::ensureClient` 销毁重建 client 即清零；`LspManager.cpp` 旧 `#L913` `trusted = documents.empty() ? true : ...`；Impl 构造 `policy(ToolchainTrustPolicy::buildContext(paths, {}))`（空 roots）；`LspPanel.cpp#L84-L114` `MakePalette()` 只看 `ThemeManager::systemUsesDarkTheme()`、`#L364-L365` paint 内 400ms `refresh()` + `refresh()` 末尾 `InvalidateRect` | **属实** |

---

## 2. 改动明细（按任务）

### T0.1 崩溃止血（P0）

**`src/intelligence/HighlightMapper.cpp`**
1. `scanTomlTemporal()`（现 L665-L678）：本地时间分支改为
   `if (start + 2 < end && asciiIsDigit(text[start]) && text[start+2] == ':') { const auto t = scanTime(start); return t == npos ? 0 : t; }`
   —— 非法时间（`12:xx` / `07:3` / `12:`）一律 `0`（不是时间 token），不再泄漏 `SIZE_MAX`。
2. 调用点（现 L1308-L1322）加三重守卫：
   `if (temporalEnd != std::string_view::npos && temporalEnd > i && temporalEnd <= lineEnd)`。
3. `emitSpan()`（现 L479-L492）加防御性边界钳制：`start >= text.size()` 直接返回、`end > text.size()` 用 `text.size()` 钳制、钳制后 `start >= end` 返回 —— 任何扫描器回归都不再可能越界读。
4. `scanTomlLiteralString()`（现 L410-L422）由 `text.find('\'')` 改逐字符扫描：遇 `'` 结束、遇 `\n`/`\r` 立即截止（不跨行）。
5. `scanTomlBasicString()` 增加 `\r` 截止（`\n` 原有）。

**`src/intelligence/DocumentAnalyzer.cpp`**
- `scanTomlLiteral()`（现 L333-L346）同样改逐字符、遇 `\n`/`\r` 截止；`scanTomlBasic()` 增加 `\r` 截止。

### T0.2 UAF 消除（P0）

**`src/intelligence/LspClient.hpp`**
- `impl_`：`std::unique_ptr<Impl>` → `std::shared_ptr<Impl>`（现 L120-L126，含缺陷编号注释）。

**`src/intelligence/LspClient.cpp`**
- `Impl` 增加 `std::atomic<std::uint64_t> generation{0}`（现 L190-L197），每次 `start()` 递增。
- `start()`（现 L647-L675）：回调不再捕获裸 `Impl*`，改为
  `[weakImpl, generation](...) { auto impl = weakImpl.lock(); if (!impl) return; if (impl->generation.load() != generation) return; ... }`；
  `onOutput`/`onExit` 都做代次校验 → 旧进程晚到的输出/退出既不会 UAF，也不会清空重启后新会话的文档集合/状态。
- 构造改为 `std::make_shared<Impl>(pool)`。

**`src/platform/ProcessRunner.cpp`**
- `AsyncJobImpl::terminateAfter()`（现 L1323-L1348）：延时终止前补
  `state->stdoutQueue->abort(); state->stderrQueue->abort();`（与 `CancelProcess()` 一致），避免有界队列上的 pipe reader 永久阻塞后再 join 死锁。

### T0.3 SBOM / TOML 嗅探 / 折叠边角（P1）

**`tools/gen_sbom.sh`**
- L48-L52：删除错误的 `IFS=`，恢复 `while read -r name hashfield url`（保留 `tr -d '\015'` 去 CR）。

**`docs/SBOM.md`**（重新生成）
- 21 行依赖全部为真实 `版本/许可证/16 位 SHA256`，`MISSING` = 0（见 §3）。`dist/SBOM.md` 按 lead 指示由打包阶段同步（`dist/**` 不在本工作包写作用域）。

**`src/core/LanguageId.cpp`**
- `PrefixLooksLikeToml()`（现 L552-L618）重写：
  - 删除 `[[...]]` 无条件 `return true`；`[[array]]` 必须通过 `LooksLikeTomlTableHeader()` 严格校验（引号/括号/裸键，`[[ -f x ]]` 被拒）；
  - 返回式改为 `sawSection && (sawTomlValue || sawKnownTable || sawArrayTable)`：**无任何节头时不再凭单个 `k = "v"` 判 TOML**；
  - `[[array]]` 的 inner 段解析修正（旧代码对 `[[a]]` 取到 `"[a"`）。
- `LanguageFromContent()`（现 L700-L730）判定顺序调整为 **Dockerfile → Makefile → TOML → INI → PlainText**（TOML 排在 Docker/Make 之后；Shell 由更前面的 shebang 精确判定）。

**`src/intelligence/BreadcrumbTracker.cpp`**
- 新增 `stripTomlLineComment()`（现 L185-L206，引号感知剥尾部 `#` 注释）与 `findTomlUnquotedEquals()`（现 L208-L227，引号感知 `=`）。
- `parseHeader()`（现 L1019-L1097）重写为括号+引号状态机：校验首尾 `]`/`]]` 匹配、裸键字符集、禁止尾随垃圾；`[table] # comment`、`[[a.b]]`、`["quoted]key"]` 都能解析。
- 行循环（现 L1150-L1240）：先剥注释再解析；遇到子表头时**把所有仍打开的外层父表 `lastContentRow` 刷新到该行**，内容行同时刷新整条祖先链 → `[a]` 折叠区间包含 `[a.b]`/`[a.b.c]`。
- 删除 Yaml 分支内不可达的 Toml 分支（旧 L1200-L1216）、永不成立 `language == Yaml` 守卫与永不触发的 dangling 死代码。

### T3.3 LSP 熔断 / 信任 / LspPanel 主题（P1）

**`src/intelligence/LspManager.hpp`**
- 新增 `void setWorkspaceRoots(const std::vector<std::filesystem::path>& roots);`。

**`src/intelligence/LspManager.cpp`**
- `Impl::LanguageRuntime`（现 L564-L607）：`crashTimes`（120s 滚动窗口，`kManagerCrashWindowMs = 120'000`）、`circuitOpen`、`workspaceTrusted`；`recordCrashLocked()` 达到 `limits::kLspCrashCircuitThreshold`(3) 即锁存；`circuitMessage()` 给出面板可读原因。
- `onClientStateChanged()`：`Failed`/`CircuitOpen` 先 `recordCrashLocked()`，熔断锁存后 launchError 固定为熔断文案 → **跨 LspClient 重建保留**。
- `ensureClient()`：入口先查 manager 熔断（锁存则拒绝拉起），并记录最新信任决定；分类使用的 `ToolchainTrustPolicy` 改为 `shared_ptr` 快照（配合 `setWorkspaceRoots()` 并发替换）。
- `restartLanguage()`：无文档时 `trusted = runtimes[language].workspaceTrusted`（**初值 false，不再盲目 true**）；`restart()` 不再清除 manager 熔断（仅 `resetCircuit()` 清除）。
- `resetCircuit()`：清 `crashTimes` + `circuitOpen` + client 熔断 + 重启节流 —— 唯一清零入口。
- `state()`/`statusSnapshot()`：manager 熔断为权威状态（`CircuitOpen` + `circuitOpen=true` + 可读 launchError）。
- 新增 `setWorkspaceRoots()`：按 roots 重建 `ToolchainTrustPolicy::buildContext(appPaths, roots)` 并清 2s 重启节流。

**`src/ui/MainWindowDocuments.cpp`**
- `openFolder()` 内新增 4 行：`services_->lsp->setWorkspaceRoots({workspaceRoot_});`（切换/打开文件夹时实时刷新策略根）。

**`src/ui/LspPanel.{hpp,cpp}`**
- 新增公开纯函数 `LspPanelPaletteForTheme(const Theme&)`（5 个内置主题全部由 Theme 令牌映射：`popupBackground/popupBorder/popupForeground/popupMutedForeground/accent/accentForeground/controlBackground/controlHoverBackground/controlBorder/error/warning/badgeL1` + 按 `theme.dark` 的 scrim 透明度）；未绑定 ThemeManager 时才退回旧系统信号兜底。
- `LspPanelPalette` 结构公开在头文件，供 `tests/ui` 无窗口验证。
- `paint()` 删除 400ms 节流 `refresh()` 与其中的 `InvalidateRect`（纯渲染）；实时刷新改由 `MainWindow` 的 `LspManager::setStatusChangedCallback`（已有，`MainWindow.cpp#L829-L833`，非本包改动）驱动 `refresh()`。
- `bindServices(UiServices*, ThemeManager* theme = nullptr)`；按钮边框/主按钮文字色改用主题令牌（High Contrast 黄底黑字可读）。

**`src/ui/MainWindowLspWiring.cpp`（经 lead 明确批准，最多 2 行，实改 1 行）**
- `lspPanel_->bindServices(services_);` → `lspPanel_->bindServices(services_, &theme_);`

---

## 3. 真实测试与验证输出

> 全部为真实运行；`build/lsp`（Debug，`-DNPIDE_BUILD_TESTS=ON -DNPIDE_GRAMMAR_P1=ON -DNPIDE_GRAMMAR_COMPRESS=ON`）。
> 说明：任务书中的 `npide_test_platform` 目标不存在（`ctest -N` 只有 core/security/editor/intel/tables/tables_concurrency/toolchain/ui/fuzz/bench/acp/mock*；`platform_*.cpp` 编入 `npide_test_core`），已按“不存在则跳过”处理。

### 3.1 目标回归（本次新增用例，按 tag 过滤）

```
npide_test_intel.exe "[intel][toml][r10]"
All tests passed (91 assertions in 3 test cases)

npide_test_intel.exe "[intel][lsp][r10]"
All tests passed (52 assertions in 3 test cases)
   # lifecycle 24 次 start/stop/destroy 循环（ASan 门禁可 NPIDE_LSP_LIFECYCLE_ITERS=1000）
   # 重启后旧代次 onExit 不得重置新会话（800ms 后仍 Ready）
   # LspManager 连续 3 次真崩溃跨 client 重建锁存 CircuitOpen；restart() 拒绝越过；resetCircuit() 后恢复 Ready

npide_test_ui.exe "[ui][lsp][panel]"
All tests passed (148 assertions in 4 test cases)   # 含 5 主题 palette 对比度/令牌映射新用例

npide_test_core.exe "[core][language]"
All tests passed (251 assertions in 11 test cases)
```

### 3.2 全量套件（真实 `ctest`，最终重建后）

```
$ ctest --test-dir build/lsp -C Debug -R "npide_test_intel|npide_test_core|npide_test_ui" --output-on-failure
Test project D:/DSh workspace/NotePad-LiteIDE/build/lsp
    Start 1: npide_test_core
1/3 Test #1: npide_test_core ..................   Passed   14.05 sec
    Start 4: npide_test_intel
2/3 Test #4: npide_test_intel .................   Passed   20.85 sec
    Start 8: npide_test_ui
3/3 Test #8: npide_test_ui ....................   Passed    5.78 sec

100% tests passed, 0 tests failed out of 3
Total Test time (real) =  40.71 sec
```

套件内计数（同次重跑前的直接运行输出，作为明细）：
```
npide_test_core.exe  : All tests passed (967658 assertions in 125 test cases)
npide_test_intel.exe : test cases: 165 | 164 passed | 1 skipped
                       assertions: 3716 | 3716 passed
                       # 唯一 skip: intel_lsp_real（本机未安装 lua-language-server.exe，
                       #   "lua-language-server.exe not found under _cache/test-tools or NPIDE_LUALS_DIR"）
                       #   → 真实 LSP 服务端本机未安装，LSP 端到端由脚本化 mock server 覆盖
npide_test_ui.exe    : 全部通过（含本包 4 个 LspPanel 用例）
```
（旁注：集成早期 `npide_test_ui` 曾出现 `ui_popup_statusbar_triggers_test` 2 例失败，系当时共享树 `MainWindow.cpp` 的 UI-R10-02 在途改动所致；最终重建后 ctest 全绿，与本包无关。）

### 3.3 SBOM（RAC-79 / BR-89）

```
$ bash tools/gen_sbom.sh
wrote docs/SBOM.md

docs/SBOM.md 表格行数：21
MISSING 行数：0
空版本/许可证/SHA256 单元格：0
（示例）| `tree-sitter` | `v0.25.10` | MIT | 允许（宽松协议） | `ad5040537537012b` |
```

### 3.4 ASan（RAC-71 越界/UAF，真实运行）

ASan 单独目录 `build/lsp-asan`（`-DNPIDE_ENABLE_ASAN=ON -DCMAKE_CONFIGURATION_TYPES=RelWithDebInfo`，未触碰其它 `build/*`）：
- 配置/构建：`NPIDE_ENABLE_ASAN:BOOL=ON`，产物旁自动拷贝 `clang_rt.asan_dynamic-x86_64.dll`（1,881,912 B）；日志 `_logs/r10/lsp_asan_cfg.log` / `lsp_asan_build.log` / `lsp_asan_build2.log` / `lsp_asan_core_build.log`。
- **TOML 越界（12:xx / 07:3 / 未闭合 `'...`）**：
  `npide_test_intel.exe "[intel][toml][r10]"`（ASan）→ `All tests passed (91 assertions in 3 test cases)`，0 ASan 报告。
- **LSP UAF / 迟到 onExit / 熔断**：
  `npide_test_intel.exe "[intel][lsp][r10]"`（ASan）→ `All tests passed (52 assertions in 3 test cases)`，0 ASan 报告。
- **1000 次启停 + 析构（RAC-71 量化项）**：
  `$env:NPIDE_LSP_LIFECYCLE_ITERS=1000; npide_test_intel.exe "[uaf]"`（ASan）→ `All tests passed (1001 assertions in 1 test case)`，0 UAF/0 崩溃。
- **ProcessRunner abort 补丁**：
  `npide_test_core.exe "[process]"`（ASan）→ `All tests passed (169 assertions in 19 test cases)`，日志 `_logs/r10/lsp_asan_core_run.log`。

---

## 4. 给 lead 的接线点 / 遗留（非本包写作用域）

1. **`dist/SBOM.md`**：按 lead 指示由打包阶段用 `bash tools/gen_sbom.sh` 同源重生成（本包只写 `docs/SBOM.md`）；RAC-79 要求两份一致、0 CRLF，打包脚本需 `tr -d '\015'`/校验。
2. **`closeWorkspace()` 不存在独立方法**：关闭文件夹走 `MainWindowCommands.cpp#L378-L380`（`Command::CloseFolder` → `workspaceRoot_.clear()`），该文件不在本包写作用域。建议 lead/命令工作在 CloseFolder 绑定里补一行
   `if (services_ && services_->lsp) services_->lsp->setWorkspaceRoots({});`
   否则关闭工作区后 LSP 信任策略仍保留旧 root（安全方向是“继续拒绝旧 root”，不会误放行，仅策略不够新）。
3. **`npide_test_platform` 目标不存在**：`platform_*.cpp` 已编入 `npide_test_core`；ProcessRunner 的 abort 补丁由 core 套件覆盖。
4. **LSP 真实服务端未安装**：`intel_lsp_real` 因本机无 `lua-language-server.exe` 跳过，端到端行为由 `tests/unit/intel_lsp_transport.cpp` 脚本化 mock server 覆盖（真实子进程 + 真实 stdin/stdout 管道）。
5. **熔断语义边界**：manager 把 `Failed`（含极少数 `ProcessRunner::start` 启动失败路径）都计入 120s 窗口；配置类错误理论上 3 次快速失败也会锁存（面板可手动“重置熔断”恢复）。如要求“仅进程异常退出计数”，需在 `LspClient` 增加 crash-only 信号（后续小改，建议评审决定）。
6. **集成早期 ui 瞬时失败已消除**：最终重建后 `ctest -R "npide_test_intel|npide_test_core|npide_test_ui"` 3/3 全绿（§3.2），早期 `ui_popup_statusbar_triggers_test` 失败随共享树其它工作包落盘而消失，与本包无关。

---

## 5. 变更文件清单（本包）

```
src/intelligence/HighlightMapper.cpp
src/intelligence/DocumentAnalyzer.cpp
src/intelligence/BreadcrumbTracker.cpp
src/intelligence/LspClient.hpp / LspClient.cpp
src/intelligence/LspManager.hpp / LspManager.cpp   (T3.3；不含 acp-core 已迁走的 BatchShimResolver)
src/core/LanguageId.cpp
src/platform/ProcessRunner.cpp
src/ui/LspPanel.hpp / LspPanel.cpp
src/ui/MainWindowDocuments.cpp
src/ui/MainWindowLspWiring.cpp                     (lead 批准，1 行)
tools/gen_sbom.sh
docs/SBOM.md
tests/unit/intel_toml_r9_test.cpp
tests/unit/intel_lsp_transport.cpp
tests/unit/core_language_r9_test.cpp
tests/ui/ui_lsp_panel_test.cpp
```

未 commit / 未 checkout / 未 reset / 未改版本号 / 未启动 GUI；仅使用 `build/lsp` 与新建的 `build/lsp-asan`。
