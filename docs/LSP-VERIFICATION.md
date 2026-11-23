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
