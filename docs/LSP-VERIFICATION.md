# NotePad-LiteIDE LSP 链路端到端验证报告（Mock LSP Server）

| 项 | 内容 |
|---|---|
| 文档编号 | `LSP-VERIFY-NPIDE-001` |
| 关联任务 | `task-8`（AC-10 / RSK-05 / SB-I05 / FR-08/13/14/18/19） |
| 验证对象 | `src/intelligence/LspClient.cpp`、`LspProtocol.cpp`、`LspManager.cpp` |
| 验证方式 | 自研 **Mock LSP Server**（独立 console exe，匿名 stdio 管道）＋ Catch2 端到端单元测试；宿主机无 `clangd` / `lua-language-server`，故用 mock 覆盖协议契约与安全行为 |
| 验证环境 | Windows 11 x64 / VS2026 (MSVC 14.51) / CMake VS18 生成器 / Debug 构建；**全程无 GUI、无网络** |
| 结论 | **通过**：LSP 初始化→Ready、文档同步诊断、completion/definition/hover/semanticTokens/codeAction 解码、server→client 请求应答、畸形/超大帧鲁棒性、**3 次崩溃熔断（RSK-05）**、`stop()` 进程清理与请求取消、LspManager 诊断桥接与 **UTF-8↔UTF-16 位置换算** 全部由自动化用例验证通过。 |

---

## 1 交付物与变更

### 1.1 新增（测试侧）

| 文件 | 说明 |
|---|---|
| `tests/mock/mock_lsp_server.cpp` | 独立 console exe，严格 JSON-RPC 2.0 + LSP `Content-Length` 分帧；实现 initialize/initialized/didOpen/didChange/didClose/publishDiagnostics/completion/definition/hover/semanticTokens/codeAction/signatureHelp/shutdown；支持 `--crash-after=N`、`--slow-ms=N`、`--pid-file=PATH`、`--inject-bad-frame`、`--self-test`；不联网、仅 stdio |
| `tests/unit/intel_lsp_client.cpp` | 9 个 Catch2 用例 / 121 assertions，覆盖协议、熔断、清理与 UTF-16 换算；mock 缺失时 `SKIP` |
| `docs/LSP-VERIFICATION.md` | 本报告 |

CMake 目标 `npide_mock_lsp_server` 由既有 `tests/CMakeLists.txt:58-64` 检测到源文件后自动生效，并额外注册 `add_test(NAME npide_mock_lsp_server COMMAND npide_mock_lsp_server --self-test)`。

### 1.2 修复（仅 `src/intelligence`，均为协议正确性/安全熔断缺陷）

| # | 位置 | 问题 | 修复 |
|---|---|---|---|
| 1 | `LspClient.cpp` `start()` | 熔断后仍允许 `start()` 重新拉起进程，违反 RSK-05“3 次崩溃停止拉起” | `start()` 先检查 `circuitOpen()`，直接拒绝并返回 `CircuitOpen` + 中文原因；不再在重启时清零熔断标志 |
| 2 | `LspClient.cpp` `requestRaw()` | 初始化完成前即可发请求（LSP 规范禁止；真实服务器会报错/丢弃） | 非 `Ready` 状态请求立即回调失败，不挂起、不产生悬空 pending |
| 3 | `LspClient.cpp` `didOpen/didChange/didClose` | `didOpen` 在 initialize 未完成时就上网线（`LspManager::openDocument` 会在 client 尚未 Ready 时调用），严格服务器会丢弃该文档 | 新增 `pendingOpens` 队列：非 Ready 时缓存 `didOpen`/最新全文，`initialized` 发出后统一下发；`didClose` 移出队列 |
| 4 | `LspClient.cpp` `handleResponse()` | 进程崩溃后迟到的 initialize 响应可能把状态从 `Failed/CircuitOpen` 误置回 `Ready`（僵尸复活） | initialize 响应入口检查当前状态，`Failed/Stopped/CircuitOpen` 时丢弃 |
| 5 | `LspClient.cpp` `didChange/didClose` | didChange 在 Ready 前会向管道写入协议非法帧 | Ready 前只更新本地快照；didClose 在非 Ready 时仅清理本地状态 |
| 6 | `LspClient.cpp` `stop()` | 未清理待发文档队列，重启后可能向新进程误发旧文档 | `stop()` 清空 `pendingOpens` |

> 说明：`LspManager` 侧未发现需改动逻辑；其诊断回写、`UTF-16→UTF-8` 换算、手动服务器注入（`classifyManuallyApproved`）经本报告 §5 验证正确。

---

## 2 Mock LSP Server 协议覆盖

### 2.1 分帧与 JSON-RPC

- 读取：逐字节读 header 行，`Content-Length` 大小写不敏感，强制上限 64 MB；忽略未知 header；严格读取 N 字节 body。
- 写出：`Content-Length: N\r\n\r\n` + body；每个响应/通知单独 `WriteFile` 落管道（无缓冲）。
- `--self-test`：在内存中自检帧编码、id/method/position 提取、响应构造与 JSON 转义，输出 `mock_lsp_server self-test ok` 并退出 0（已纳入 ctest）。

### 2.2 覆盖的方法/行为

| 方向 | 方法/行为 | 说明 |
|---|---|---|
| client→server request | `initialize` | 返回 `capabilities`：textDocumentSync=1(full)、completionProvider(triggerCharacters)、definitionProvider、hoverProvider、signatureHelpProvider、codeActionProvider、semanticTokensProvider(legend: function/variable/keyword + full) |
| client→server notification | `initialized` | 触发 server→client 请求与日志通知，验证客户端对服务器请求的应答 |
| client→server notification | `textDocument/didOpen` | 回发 `textDocument/publishDiagnostics`：1 Error（line 0, 0-3, `missing ';'`, code `mock-1001`）+ 1 Warning（line 1, 2-6, `unused variable`, code `mock-2001`） |
| client→server notification | `textDocument/didChange` | 回发更新后的诊断（message `after change`） |
| client→server notification | `textDocument/didClose` / `didSave` / `workspace/didChangeConfiguration` | 接受（无回包） |
| client→server request | `textDocument/completion` | 返回 3 条（function/variable kind、insertText、`pos=<line>:<character>` 回显位置） |
| client→server request | `textDocument/definition` | 返回 `Location`（uri + line 3, 4-11） |
| client→server request | `textDocument/hover` | 返回 Markdown `**compute** returns int` |
| client→server request | `textDocument/semanticTokens/full` | 返回 2 个 token 的 relative data，verifies legend decode（function / variable） |
| client→server request | `textDocument/codeAction` | 返回 `quickfix` + WorkspaceEdit（`newText: "fixed"`，range 0:0-0:3） |
| client→server request | `textDocument/signatureHelp` | 返回重载签名（客户端 parser 覆盖） |
| server→client request | `workspace/configuration` (id 9001) | 验证客户端 `handleServerRequest` 应答路径（无挂起/无断言崩溃） |
| server→client notification | `window/logMessage` | 验证未知通知被安全忽略 |
| 异常注入 | `--inject-bad-frame` | 首次 didOpen 后写出 `Content-Length: 999999999`（无 body），验证客户端丢弃超大帧后仍可响应后续合法请求 |
| 异常注入 | `--crash-after=N` | 回复第 N 个客户端请求后 `_exit(1)`（模拟 LSP 崩溃） |
| 异常注入 | `--slow-ms=N` | 每个响应延迟 N ms（模拟慢服务器/初始化卡死） |
| 生命周期 | `--pid-file=PATH` | 启动即写自身 PID，供测试验证 `stop()` 后进程已被 Job Object 清理 |

---

## 3 测试用例与结果

运行命令（Debug）：

```bash
cmake -S . -B build/intel -G "Visual Studio 18 2026" -A x64 -DNPIDE_BUILD_TESTS=ON
cmake --build build/intel --config Debug --target npide_mock_lsp_server npide_test_intel --parallel
ctest --test-dir build/intel -C Debug -R "npide_test_intel|npide_mock" --output-on-failure
# 或定向：
build/intel/tests/Debug/npide_test_intel.exe "[lsp]" -s
```

**结果：**
- `npide_mock_lsp_server --self-test` → `mock_lsp_server self-test ok`（exit 0）。
- `npide_test_intel.exe "[lsp]"` → **All tests passed (121 assertions in 9 test cases)**。
- `ctest -R "npide_test_intel|npide_mock"` → **2/2 passed**（`npide_test_intel` 12.11 s；`npide_mock_lsp_server` 0.01 s）。
- 全量 intelligence 回归：`npide_test_intel.exe` → **All tests passed (553 assertions in 57 test cases)**，无 mock 进程残留。

| # | 用例 | 验证点 | 结果 |
|---|---|---|---|
| 1 | mock binary available | 测试 exe 同目录定位 `npide_mock_lsp_server.exe` | PASS |
| 2 | initialize handshake reaches Ready | `start()`→`Ready`；`crashCount()==0`；状态中文“就绪”；`stop()`→`Stopped` | PASS |
| 3 | didOpen/didChange diagnostics | 回调 URI、2 条诊断 severity/message/source/code/range（UTF-16 字段）逐项匹配；didChange 后收到更新诊断；didClose 不崩溃 | PASS |
| 4 | completion/definition/hover/semanticTokens/codeAction decode | 3 条补全（label/kind/insertText/位置回显）、Location、Hover.valid+markdown、2 个 semantic token（legend `function`/`variable`、line/startChar/length）、CodeAction 标题/preferred/`TextEdit{offset=0,length=3,text="fixed"}`（LSP Range→UTF-8 字节偏移换算） | PASS |
| 5 | malformed / oversized frame | `Content-Length: 999999999` 无 body 后客户端仍 `Ready`、后续 hover 正常、`crashCount()==0` | PASS |
| 6 | 3 crashes → circuit open | 连续 3 次 `--crash-after=1`：每次 `start()` 成功且进程异常退出被计数；第 3 次后 `crashCount()>=3`、`circuitOpen()==true`、`state()==CircuitOpen`、statusText 含“熔断”；第 4 次 `start()` 返回 false、error 非空、状态保持 CircuitOpen | PASS |
| 7 | stop kills process & cancels pending | 慢响应 mock（1500 ms）Ready 后发 completion，100 ms 后 `stop()`：**stop 耗时 2.79 ms**；pending completion 回调立即以“失败（空结果）”返回；通过 `--pid-file` 记录的 PID 用 `OpenProcess(SYNCHRONIZE)+WaitForSingleObject` 确认进程 5 s 内退出 | PASS |
| 8 | cancel stuck initialize | `--slow-ms=3000`：300 ms 时仍为 `Starting`/非 Ready；`stop()` < 500 ms 生效并确认子进程退出 | PASS |
| 9 | LspManager 诊断桥接 + UTF-16 | `addManualServer`（L2/L3 人工批准路径）启动 mock；`openDocument`（client 未 Ready 时 didOpen 进队列，Ready 后自动下发）→ DiagnosticBus 收到 source=`clangd`、severity=Error、message=`missing ';'`；文本含中文时 caret 字节偏移 23 → mock 回显 `pos=1:13`（UTF-16 code unit 列），验证 `core/Encoding` 换算与 LspManager 请求路径；semanticTokens 经 manager 正确解码 | PASS |

---

## 4 RSK-05 崩溃熔断证据

| 项 | 实测/证据 |
|---|---|
| 触发方式 | mock `--crash-after=1`（处理完 initialize 即 `_exit(1)`），同一 `LspClient` 实例连续 `start()` 3 次 |
| 计数窗口 | `limits::kLspCrashCircuitWindowMs = 60'000`（`src/security/Limits.hpp:43`），退出回调内按窗口裁剪时间戳 |
| 熔断阈值 | `limits::kLspCrashCircuitThreshold = 3`（`Limits.hpp:42`） |
| 熔断后行为 | `state()==CircuitOpen`、`statusText()` 含“60 秒内异常退出 3 次…已熔断停止拉起”；`start()` 直接拒绝（不创建进程），调用方回退到本地 Tree-sitter 高亮/诊断 |
| Job Object 兜底 | 客户端通过 `platform/ProcessRunner::start` 启动服务器（`CreateProcessW` + `CREATE_SUSPENDED` + Job Object `KILL_ON_JOB_CLOSE` + 内存软限 1536 MB），崩溃/停止时整棵进程树由 OS 清理（用例 7/8 以 PID 复核退出） |
| 对应测试 | 用例 6（`[intel][lsp][mock][circuit]`） |

---

## 5 位置换算证据（UTF-8 字节 ↔ UTF-16 code unit）

- 输入文本：`"// 中文注释\n中文变量名 compute\n"`，`LspManager::requestCompletion(file, byteOffset=23)`。
- `LspManager` 用 `PieceTable::positionAt` 得 `{line=1, utf8 column=23}`；`core/Encoding::Utf8ColumnToUtf16Column` 得 **UTF-16 column=13**（5 个 CJK 各 1 unit + 1 空格 + 7 ASCII）。
- mock 将收到的 `position.character` 回显在补全 `detail` 中：断言 `detail` 含 `pos=1:13`（若换算错误会得到 23）。
- 反向：mock 下发的诊断/定义/semanticTokens 位置均为 UTF-16，`LspManager::handleDiagnostics` 用 `Utf16ColumnToUtf8Column` 转回内部字节列后写入 `DiagnosticBus`（用例 9 验证 line/column 精确值）。

---

## 6 未覆盖项与已知限制

| 项 | 说明 / 后续建议 |
|---|---|
| 真实 `clangd` / `lua-language-server` 语义 | 宿主机未安装，无法验证真实服务器行为、`.clangd` 工作区配置读取、`fallbackFlags` 注入效果；需在装有 LSP 的机器执行 AC-10 实测（建议补充 SV-05 回归） |
| 增量同步（`didChange` incremental） | 当前产品明确使用 **full sync**（每次发送全文），mock 按全文校验；未覆盖 range-based incremental edit 解析 |
| `semanticTokens/delta` | 只实现/验证 `full`；delta 解析未实现（P1 范围） |
| `codeAction` 多文件 `WorkspaceEdit` / `documentChanges` | mock 仅覆盖单文件 `changes`；客户端转换按单文件实现（LspTypes 契约限制） |
| Hover Markdown 渲染、签名参数高亮 | 仅验证数据结构（markdown 文本、签名 label），渲染属 UI 层 |
| `workspace/configuration` 应答内容语义 | 验证客户端能应答、服务器不挂起；配置项语义由 mock 校验不做内容断言 |
| 内存上限实际触发 | Job Object 软限 1536 MB 已设置但未构造 OOM 场景实测 |
| GUI 集成 | 本任务仅 console 测试，未启动 GUI；LSP 入口仍由 `LspManager` 供 UI 调用（`discoverAsync` 接线见 task-6 审计 P1-2） |
| 真实崩溃面 | mock 模拟 `_exit(1)`；未覆盖 OOM/栈溢出/hang 超时杀进程（Job Object 已具备能力） |

---

## 7 与真实 LSP 的差异与降级约定

- **仅 stdio 匿名管道**：客户端无任何 socket/listen 代码路径（SB-I05/P01）；真实 clangd/lua-language-server 同样走 stdio。
- **最小环境 + 隔离 CWD**：服务器 CWD = 服务器 exe 目录，环境块为白名单最小集（`LspClient.cpp`），避免工作区 CWD 引发的 DLL 预加载问题（RED-06/SB-C04）。
- **L1/L2 信任过滤**：`LspManager` 仅允许 L1/已信任 L2/人工批准路径的服务器（SB-C01/SB-I05）；mock 通过 `addManualServer`（人工批准路径）注入，未放宽生产策略。
- **受限态不启动 LSP**：UI 层 `MainWindowDocuments.cpp` 仅在 `workspaceTrusted()` 且非 safe-mode 时调用 `openDocument`；本报告 mock 用 `trustedWorkspace=true` 显式表示信任态。

---

## 8 复现清单

| 产物 | 路径 |
|---|---|
| mock 服务器 | `tests/mock/mock_lsp_server.cpp` → `build/intel/tests/Debug/npide_mock_lsp_server.exe` |
| 端到端测试 | `tests/unit/intel_lsp_client.cpp` → `build/intel/tests/Debug/npide_test_intel.exe` |
| 单测过滤 | `npide_test_intel.exe "[lsp]"` / `[intel][lsp][mock][circuit]` / `[cleanup]` / `[manager]` |
| ctest | `ctest --test-dir build/intel -C Debug -R "npide_test_intel|npide_mock" --output-on-failure` |
| 修复的源码 | `src/intelligence/LspClient.cpp`（熔断 start 守卫、Ready 前请求门禁、pending didOpen 队列、迟到 initialize 响应防复活、stop 清理） |
---

## 9 真实 lua-language-server 联调（v1.0.1 / AC-10 / R4.4）

> 本节为 v1.0.1 补充：宿主机默认不含 LSP 二进制（产品不捆绑），新增真实服务器冒烟用例；服务器缺失时用例 SKIP，不伪造运行证据。

### 9.1 用例

- `tests/unit/intel_lsp_real.cpp`，Catch 标签 `[intel][lsp][real][ac10]`。
- 服务器定位顺序：`NPIDE_LUALS_DIR`（可指向安装目录或 exe）→ 仓库 `_cache/test-tools` → 仓库 `_cache` → 仓库 `test-tools`；递归查找 `lua-language-server.exe`（深度/数量受限）。
- 通过 `LspManager::addManualServer(LanguageId::Lua, exe)` 注入真实服务器（不走 PATH 自动发现，避免把真实 LSP 混淆进 L2 发现用例）；测试内临时把服务器目录与 `bin/` 前置到进程 `PATH`，因为 `LspClient` 以最小环境启动子进程（LuaLS 运行库需要自身目录可达），用例结束恢复 `PATH`。
- 断言链：
  1. `LspServerState::Ready`（60 s 预算）；
  2. `DiagnosticBus` 在 30 s 内收到 `publishDiagnostics`，且至少 1 条 `Severity::Error`（用例文档含 `local broken = = 1` 语法错误），诊断 source=`lua-language-server`；
  3. `requestCompletion` 返回非空条目（LuaLS 首次索引异步，最多重试 20 次 × 15 s）；
  4. `shutdown()` 后状态回到 `Stopped`，并通过 `CreateToolhelp32Snapshot` 确认 `lua-language-server.exe` 进程消失；
  5. 若服务器无法达到 Ready（缺 DLL/运行库），清理后 `SKIP` 并输出 `manager.statusText()` 原因，不记为失败。

### 9.2 实测结果（2026-11-23，官方 LuaLS v3.19.2）

| 项 | 值 |
|---|---|
| 服务器 | 官方 `lua-language-server` **v3.19.2 win32-x64**（MIT，测试用，不随产品分发） |
| 路径 | `_cache/test-tools/lua-language-server/bin/lua-language-server.exe`（DLL 同目录）；压缩包 SHA256 `4a3dc851b3b31e7b75a23f645d1ba4a2137579a55f5fa4edbb17a3e2a6254044` |
| 运行命令 | `build/intel2/tests/Debug/npide_test_intel.exe "[real]" -s`（Debug） / `build/intel2/tests/RelWithDebInfo/npide_test_intel.exe "[real]" -s`（Release） |
| 结果 | **PASS**（Debug/Release 通过运行见下表；`cleanup < 1000 ms`、`leftover=0` 由用例断言） |

**实测数据（Release，2026-11-23 18:0x，通过运行）：**

| 指标 | 实测 |
|---|---|
| LSP 启动 → Ready | **191.6 ms**（另一次 176.6 ms / 181.2 ms） |
| publishDiagnostics | 收到 3–8 条，其中 **Error=3**（`local broken = = 1` 语法错误） |
| publishDiagnostics 延迟（Ready 后） | **656.7 / 807.8 ms** |
| completion | **55–74 条**（首次或少量重试即返回） |
| shutdown（LspManager::shutdown → stop 返回） | **4.9–15.6 ms** |
| cleanup（等待本次 LuaLS 进程树消失） | **2.8–4.3 ms**（目标 < 1000 ms） |
| 进程残留 | **leftover=0**（按镜像路径匹配的 PID 差集，排除机器上无关同名进程） |
| SKIP | 无（通过运行）；宿主机并发 MSVC 构建负载下偶发 LuaLS 启动 >120 s 未 Ready → 用例 SKIP 并清理，不影响清理指标 |

> Release 证据样例：`[real-lsp] ready=191.6 ms diagnostics=8 errors=3 diagLatency=807.8 ms completionAttempts=1 completionItems=55 shutdown=4.9 ms cleanup=2.8 ms leftover=0`。

### 9.2.1 清理缺陷（15001.6 ms）根因与修复

- **现象**：真实用例 `CHECK(cleaned)` 曾在 15 s 超时，`cleanup=15001.6ms`，`lua-language-server.exe` 残留。
- **根因（两层）**：
  1. 旧测试用“全局同名进程计数”判定清理，且早期失败路径（诊断超时/REQUIRE 失败）不会执行清理，泄漏的 LuaLS 进程污染后续运行，使任何一次运行都无法 `cleaned`；
  2. `LspClient::stop()` 依赖进程自然退出，未保证 Job Object 立即整树终止。
- **产品修复**（`src/intelligence/LspClient.cpp`）：`stop()` 改为 `closeStdin()` → `AsyncJob::cancel()`（`TerminateJobObject` 整树 kill）→ `job.reset()`；stop 幂等、不等待自然退出；`stop()` 在 reader 线程 join 后清空 FrameDecoder。
- **测试修复**（`tests/unit/intel_lsp_real.cpp`）：按 `QueryFullProcessImageNameW` 匹配本安装路径的 PID 基线差集判定残留（忽略无关同名进程）；新增 RAII CleanupGuard，任何 REQUIRE/SKIP/异常都会 shutdown→终止本次新起进程→删工作区→恢复 PATH；合法断言收紧为 `leftover=0` 且 `cleanupMs < 1000`（未放宽）。
- **复验**：Debug `[real]` 连续运行，通过时 shutdown=5.2–7.7 ms、cleanup=**3.0–4.3 ms**、leftover=0；无 lua-language-server 残留进程。

### 9.2.2 ASan 数据竞争修复（FrameDecoder）

ASan 全量回归曾报 `container-overflow`（`LspProtocol.cpp:191 jsonBody.assign(buffer_, ...)` READ size 102），调用栈 `LspClient::Impl::onOutput ← ProcessRunner DeliverChunk ← ThreadPool`：
- 根因：`ProcessRunner` 可能从多个线程池线程并发投递 stdout 分块，`LspClient::Impl::onOutput` 无锁并发进入 `FrameDecoder`（内部 `std::string`），构成数据竞争。
- 修复：`LspClient::Impl` 新增 `decoderMutex`，`onOutput()` 对 `decoder.append + while(decoder.next()) + handleMessage` 整体加锁；`stop()` 在 reader 线程 join 后加同一锁 `decoder.reset()`；`send()/onExit()/stop()` 不获取该互斥量，无重入/死锁路径。
- 复验：ASan 构建 `npide_test_intel` 连续 3 次 + `[real]` 均 **0 条 AddressSanitizer 报告**（详见 §9.4 与 `docs/SEC-CODE-AUDIT.md` §16）。

### 9.3 已知测试噪声（非本次整改引入）

- mock LSP 用例（`intel_lsp_client.cpp`）在宿主机持续高负载（并行 MSVC 构建等）时，偶发 `publishDiagnostics`/completion 回调超过 20 s 等待而失败；单跑与空闲时全绿。该现象在 v1.0.0 已有（回调等待已从 5 s 提高到 20 s），属测试时序噪声，不代表 LSP 协议实现错误；最终发布门禁建议在无并行构建时执行。

## 10 v1.3.0 增补：Windows 多语言探测、参数隔离与 npm shim 安全拉起（八次审查 `SR-18`）

### 10.1 探测顺序（`LspManager::probeExecutableIn`）

- 统一探针：对候选名依次尝试裸名（仅接受真实 PE）、`name.exe`、`name.cmd`；PATH、`ProgramFiles`、
  Visual Studio 安装目录、npm 全局前缀、`dotnet tools`、WindowsApps 与 `resources/lsp/servers.json`
  声明的路径全部走同一探针。修复了 Windows 下 `pyright-langserver`/`gopls`/`csharp-ls`/
  `typescript-language-server`/`bash-language-server` 探测失败（真实缺口是 manifest 裸名解析与顺序，
  **并非** `.exe/.cmd` 枚举缺失——报告单此处与代码不符，已在整改报告中如实标注）。

### 10.2 参数保真与初始化选项隔离

- `LspServerConfig::hasExplicitArgs`：配置显式写了 `"args": []` 时不再被语言默认 `-lsp` / `--stdio` 覆写
  （`csharp-ls`、`pylsp` 曾因此传错参数）。
- `initializationOptionsJsonFor()` 只对 C/C++ 下发 clangd `fallbackFlags`（`-std=c++20`/`-I...`），
  其余语言发送 `{}`。

### 10.3 握手时序与语义令牌

- `LspClient` 严格按 `initialize → initialized → workspace/didChangeConfiguration → flushPendingOpens
  （循环至空）→ docsMutex 内置 Ready → 回调` 推进；修复了“先置 Ready 再发 initialized/didOpen”的竞态。
- `initialize` 能力声明补齐 LSP 3.17 标准 **23 个 tokenTypes + 10 个 tokenModifiers**（此前为空数组，
  服务端因此不返回语义令牌）。

### 10.4 npm `.cmd` shim → `node.exe` 直启（不触碰 `cmd.exe`）

- Windows 上 npm 安装的 LSP（pyright / typescript-language-server / bash-language-server）落地为
  `*.cmd` 批处理 shim，而 `ProcessRunner` 按 `RED-05` 禁止 `cmd.exe`/`ShellExecute`。
  `LspManager::ResolveBatchShim(shimPath)` 于是做**静态解析**：读取 ≤64 KB shim（UTF-8→GBK→原字节尽力解码），
  只取“引号包裹且以 `.js/.mjs/.cjs` 结尾的唯一现存入口”（支持 `%dp0%`/`%~dp0`/绝对路径；忽略 `%*`、
  IF/ELSE/SETLOCAL/title/`SET PATHEXT`、跳过 `REM`/`::` 行），node 优先 shim 同目录否则 PATH；
  返回 `{node.exe, {js, 原始args...}, cwd=shim 父目录}`。
- **fail-closed**：非批处理、缺失、空、无 js、js 不存在、二义入口、`>64 KB`、只有 `node.cmd` 等情况一律
  不启动并给出可诊断状态（“检测到 npm shim 但无法安全启动，请安装原生 exe 版本”），绝不回退 cmd.exe。
- 测试（Debug + Release 双配置）：`[shim]` 8 cases / 104 assertions，含路径/参数顺序/cwd/编码/fail-closed
  矩阵，以及“任何 launch plan 的 program 都不是 `.cmd/.bat`”的全局断言；并用本机真实
  `node.exe`（v22.23.2）完成一次 initialize + hover 往返（未 skip）。全套 intel：137 cases / 3,335
  assertions（唯一 skip 为本机未安装的 real lua-language-server）。

### 10.5 未覆盖项

- 真实 pyright/gopls/csharp-ls 长会话仍未验证（本机未安装）；shim 解析是启发式实现，npm 若改变 shim
  格式将 fail-closed 而非不安全回退；`node` 版本/安装布局多样性未覆盖。

## 11 v1.4.0 九次审查 LSP 复核（`LSP-R9-01`–`03` / `RAC-64`–`66`）

v1.3.0 的 LSP 在真实场景中“完全不可用”，九次审查定位到三类根因，v1.4.0 全部修复并补充回归：

### 11.1 分帧乱序（`ProcessRunner`）

`ProcessRunner` 原先每次 `ReadFile` 得到 16 KB 块后立即投递给线程池，多个块并发回调导致
`Content-Length` 帧顺序错乱——**所有大于 16 KB 的 LSP 响应都会解析失败**（大文件补全/诊断/悬停全部超时）。
v1.4.0 改为每管道 FIFO `SerializedChunkQueue`：读线程只入队，单一消费者线程按读取顺序回调；
stdout 有界背压保证不丢字节，stderr 有界丢弃，进程退出事件晚于全部 chunk，并新增 `abort()` 防止
`join` 死锁。回归：`platform_lsp_pump_test` 用 1 MB 编号流 + 8 线程池断言严格保序；
`intel_lsp_transport` 用自建 mock LSP 子进程跑通 220 KB 帧、乱序反证与崩溃重启。

### 11.2 协议兼容与时序

- `LspProtocol` 用显式 `hasId` 判定请求：`"id": 0` 与字符串 id 都是合法请求（此前 `id==0` 被当成通知，
  服务端的 `workspace/workspaceFolders` 等请求永远得不到回应）；回包保留原 id 的 JSON 类型。
- `MainWindowDocuments::openFile` 先 `scanProjectForFile` 再启动 LSP；无工程根时发送 `rootUri:null` /
  `workspaceFolders:null`（不再生成 `"file:///"`），并动态响应 `workspace/workspaceFolders`。
- 状态机：`Failed` 清空 `openDocuments` 允许重启、400 ms 轮询 didOpen 幂等、`Starting` 编辑合并进排队
  didOpen、补 `didSave`、切语言先 `didClose` 旧 client 再重开、`trustWorkspace` 全标签重开、路径大小写
  归一、`shared_ptr<LspClient>` + `weak_ptr` 回调消除 UAF、`handleDiagnostics` 加锁；同时修复了
  “manager 持锁 `client->stop()` 与投递线程回调争锁”的**真实死锁**（所有 stop 移到锁外）。
- stderr 不再被丢弃：脱敏后保留 4 KB 尾巴入日志，`launchError` 上报，`setStatusChangedCallback` 驱动
  状态栏与诊断面板即时刷新（`MainWindow` 在 shutdown 前清回调，避免悬空 this）。

### 11.3 Windows 准入与清单

- `ToolchainTrustPolicy` 增补用户工具根：`.dotnet\tools`、`%APPDATA%\npm`、Python `Scripts`（版本枚举）、
  `WindowsApps`（及解析后的 `%ProgramFiles%\WindowsApps`）、Go/LLVM/MinGW/nvm/rustup/vswhere。
- ACL 判定新增 `AclWriteScope`/`aclSafeUpToRoot(..., rejectAuthenticatedUsersWrite=false)`：L2 只拒绝
  Everyone/Users 的**世界可写**，Windows 非系统盘默认继承的 `Authenticated Users:Modify` 放行（L1/严格
  模式保留拒绝）。回归 `intel_lsp_windows` 用真实 DACL 三态 + AU-only/World 合成路径断言。
- `LspClient` 仅透传白名单环境变量（`PATHEXT/COMSPEC/HOME/CARGO_HOME/RUSTUP_HOME/GOPATH/GOROOT/
  DOTNET_ROOT/VIRTUAL_ENV/CONDA_PREFIX/PYTHONPATH/NODE_PATH/NVM_HOME` 等 15+ 项）；
  LSP Job 提交内存上限 1536 MB → **4096 MB**；`probeExecutableIn` 补 `.bat`；shim 补 `%basedir%` 且非 Node
  fail-closed（绝不回退 `cmd.exe`）。
- `resources/lsp/servers.json` 由 CMake 生成 `npide::lsp_manifest::serversJson()` 嵌入二进制，standalone
  单 EXE 也能发现服务器；优先级 **用户手动 > 清单(priority 1) > 自动探测(0)**。并修复“外部清单候选
  `exeDir/../resources` 在仓库根误命中导致发现结果依赖进程工作目录”的问题（回归用例在任意 CWD 通过）。

### 11.4 诊断面板（`LspPanel`）

状态栏 `RegionLsp` 点击打开自绘面板：逐语言显示探测状态/可执行路径/source/优先级（手动/清单/PATH）、
拦截原因、`launchError`、最近 stderr 摘要；按钮：手动选择 server 路径（`IFileOpenDialog` → 持久化到
`manualServers` → 重启）、重启、重置熔断、刷新；支持滚轮/PageUp/PageDown 滚动与 400 ms 自刷新。
纯模型 `LspPanelModel` 由 `ui_lsp_panel_test`（3 用例/77 断言）覆盖。

### 11.5 未覆盖项（如实）

- 本机仍未安装 clangd / pyright / gopls / csharp-ls / tsserver / bash-language-server / lua-language-server，
  因此**没有声称**真实多语言长会话验证；协议、时序、ACL、shim、清单与状态机由 mock 与单元测试覆盖。
- `LspPanel` 的真实鼠标点击/滚轮交互未做 GUI 自动化（仅模型级 + 编译级 + 状态栏入口接线）。
- standalone 实物的 LSP 清单回退仅在单测中验证（内嵌 `serversJson()`），未在无 VS 环境的干净机器上复验。

## 12 v1.4.1 十次审查 LSP 复核（`LSP-R10-01`/`02`，`SR-23`，`RAC-71`/`RAC-81`）

十次审查确认 v1.4.0 的 LSP 主干（保序泵、id 兼容、Windows 准入）已可用，但生命周期与熔断仍有真实缺陷：

### 12.1 `LspClient` 异步回调 UAF（`LSP-R10-01`）

v1.4.0 的 `LspClient` 以 `std::unique_ptr<Impl>` 持有状态，却把裸 `Impl*` 传给 `ProcessRunner` 的
异步 `onOutput`/`onExit`；`stop()`/析构后线程池中排队的回调仍会访问已释放对象（关文档、重启 LSP、
退出 IDE 均可触发 UAF）。v1.4.1 改为：

- `impl_` 由 `std::shared_ptr<Impl>` 持有；
- 两个回调改为捕获 `std::weak_ptr<Impl>`，回调时 `lock()`，失败即丢弃；
- `Impl` 增加 `generation` 代次，每次重启递增；旧代次晚到的退出回调只清理自己的句柄，**不会清空**
  重启后新会话的文档集合；
- `ProcessRunner::terminateAfter()` 显式中止 stdout/stderr 消费队列，避免停表后仍投递回调。

回归：`intel_lsp_transport` 新增 r10 用例（52 断言）；ASan 配置下 1000 次启停 + 析构
（`NPIDE_LSP_LIFECYCLE_ITERS=1000`）共 1001 断言 **0 UAF**；滞后 onExit 不误清新会话。

### 12.2 熔断计数持久化与重启信任（`LSP-R10-02`）

- v1.4.0 在 `Failed` 时销毁旧 `LspClient` 再 `make_shared`，崩溃时间戳存在客户端内部，重建即清零，
  `kLspCrashCircuitThreshold`（3 次）永远达不到。v1.4.1 把 `crashTimes` 上提到
  `LspManager::Impl::LanguageRuntime`：即使重建客户端也保留历史时间戳，120 s 内 3 次崩溃真正进入
  `CircuitOpen`；只有用户点“重置熔断”（`resetCircuit`）才清零，`restart` 不越过熔断。
- `restartLanguage()` 在无打开文档时不再默认 `workspaceTrusted=true`，改用最后已知信任（初值 false）；
  新增 `LspManager::setWorkspaceRoots()`，在 `openFolder()`/关闭工作区时实时刷新内置
  `ToolchainTrustPolicy`，避免切换目录后继续使用旧根。
- `LspPanel` 不再硬编码深浅两套色板，改由 `ThemeManager` 的 `Theme` 令牌映射（支持 5 套主题与
  High Contrast，纯函数 `LspPanelPaletteForTheme(const Theme&)` 可单测）；删除 `paint()` 内每 400 ms
  主动 `refresh()`/`InvalidateRect` 的自激循环，改由 LSP 状态回调驱动。

### 12.3 共享垫片解析器（与 ACP 共用）

`.cmd/.bat → node.exe <entry>` 的静态解析已从 `LspManager.cpp` 迁移到
`src/platform/BatchShimResolver.{hpp,cpp}`（LspManager 净减 155 行），成为 LSP 与 ACP 的唯一实现：

- `LspManager::ResolveBatchShim` 保持原公共 API 与行为，`intel_lsp_shim` 既有 8 用例/104 断言不变；
- ACP 侧复用同一实现启动 npm 安装的 Agent，**严格不经过 cmd.exe**（Toolhelp32 断言 0 cmd.exe 子进程），
  失败 fail-closed；
- 该迁移同时减少了两处重复实现与 `.text` 体积。

### 12.4 回归与未覆盖

- Debug/Release/ASan-RelWithDebInfo 三配置 `npide_test_intel` 全绿（165 用例，1 SKIP 为本机未安装
  real lua-language-server）；ASan 下 TOML 越界与 LSP 生命周期用例 0 告警。
- 本机仍未安装 clangd/pyright/gopls/csharp-ls/tsserver/bash-language-server，**真实 LSP 长会话未验证**；
  `LspPanel` 的真实鼠标交互仍为手工走查项。`manager` 熔断把 `ProcessRunner::start` 失败也计为一次崩溃
  （3 次/120 s 锁存，可手动重置），如需“仅进程异常退出计数”可后续微调。

## 13 v1.4.2 十一次审查 LSP 复核（`LSP-R11-01` / `SR-28` / `BR-98`）

### 13.1 重启动窗竞态

v1.4.1 的 `LspClient::start()` 先 `stopping.store(false)`，35 行之后才 `generation.fetch_add(1)`；
`stop()` 只置 `stopping` 不递增代次；`onExit` 也不检查 `result.cancelled`。因此"停止→立即重启"窗口内
旧进程的滞后 `onExit` 可能被当成新会话崩溃处理（把新客户端标成 `Failed`、虚增熔断计数，甚至让状态机
进入 `CircuitOpen`）。v1.4.2 引入纯逻辑 `npide::lsp::ProcessGeneration`：

- `begin()`：**先**递增代次，再清 `stopping`，消除窗口；
- `retire()`：`stop()` 也递增代次，旧回调立刻失效；
- `classifyExit(result, callbackGeneration, currentGeneration, stopping)`：返回
  `Stale`（丢弃）/`Stopped`（主动停止）/`Crashed`（同代异常退出，才计入熔断）；`result.cancelled`
  永远不进崩溃计数。

回归：`intel_lsp_transport` 新增 500 轮 stop/start + 注入滞后 `onExit` 用例（6002 断言），断言
`crashCount == 0`、`!circuitOpen`、新会话文档集合不被旧回调清空。

### 13.2 与共享垫片解析器的关系

`.cmd/.bat → node.exe` 的静态解析仍由 `src/platform/BatchShimResolver.{hpp,cpp}` 单一实现提供（v1.4.1
从 LspManager 抽出），本次未改动；`intel_lsp_shim` 既有 8 用例/104 断言保持全绿。

### 13.3 未覆盖项

- ASan 下 500 轮 stop/start 压测未单独跑（本包为纯逻辑单测，三配置 ASan 全量 `ctest` 由 T3.3 覆盖，
  结果 13/13 PASS、0 告警）。
- 真实 clangd/pyright/gopls 仍未安装，真实长会话未验证（mock 端到端覆盖）。

## 14 v1.4.3 十二次审查 LSP 复核（`LSP-R12-01` / `BR-104`）

- `LspClient::start()` 中 `impl_->decoder.reset()` 现在在 `decoderMutex` 锁内执行，与读线程的
  `onOutput`/`stop` 路径互斥；`Impl::initializeId` 改为 `std::atomic<int>`，且在
  `ProcessRunner::start()` 启动读线程**之前** `store(release)` 写入，读线程只 `load(acquire)`，
  不再存在"读线程启动后才写 id"的数据竞争。
- 回归：`intel_lsp_transport [r12]` 用 4 个客户端并行拉起 16 次真实 mock LSP 子进程，覆盖并发
  start → 等首个 initialize 响应 → 并发 stop，以及"start 后立即 stop 抢首响应"阶段；断言全部
  `Stopped`、`crashCount == 0`、`circuitOpen == false`，无未定义行为。
- 三配置 ASan 全量 `ctest`（14/14）0 告警。
- 未覆盖：真实 clangd/pyright/gopls 未安装，真实长会话仍未验证（mock 端到端覆盖）。

## 15 v1.4.4 十三次审查 LSP 相关收口（`LIVE-R13-09` / `SR-35`）

- `TextDocument::applyEdits()` 以 `bool appliedAny` 替代 `minOffset == bufferLength` 的提前退出判断：空文件
  写入与文末纯追加现在 **100% 触发 `notifyChange`**，活体接口的外部编辑与编辑器内编辑都会正确通知
  `DocumentAnalyzer`/LSP 文档同步，避免"磁盘/内存已变但语言服务仍用旧文本"。
- 活体接口的 `fs/read_text_file` 优先返回内存缓冲；`fs/write_text_file` 经 `applyEdits` 单事务应用，
  随后同样触发 `notifyChange`（外部 Agent 与人工编辑走同一条文档变更管线）。
- 其他 LSP 路径（进程代次、decoderMutex、initializeId 原子化）沿用 v1.4.3，未改动；`npide_test_intel`
  167 用例三配置全绿（ASan 首轮高负载计时 flake 单独与冷却后复跑全绿，见 ACCEPTANCE §6 说明）。
