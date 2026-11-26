# v1.4.4 十三次审查 — host-contract 工作包报告

| 项 | 内容 |
|---|---|
| 工作包 | host-contract（T0.1/T0.2/T0.3/T1.2/T2.1-host） |
| 仓库 | `D:\DSh workspace\NotePad-LiteIDE`（基线 HEAD=`44d7ea1` v1.4.3 + lead 的 v1.4.4 预置改动） |
| 任务 | 共享任务 `task-61`（已 claim → complete） |
| 依据 | 51 §0.1/§2.1、52 §1/§2.2/§2.3、53 T0.1/T0.2/T0.3/T1.2/T2.1(host)、54 BR-108/BR-109/BR-110/SR-34/RAC-100/101/103/104 |
| 日期 | 2026-11-27 |
| 结论 | 6 项漏洞（LIVE-R13-01/02/03/05/06/09-host）全部修复并经单测 + 真实 GUI E2E 验证；`npide_test_acp` 86 用例 1629 断言全绿（ctest Passed 11.85s） |

---

## 0. 漏洞实证（修复前，均取自 `git show HEAD:` 行号）

| 漏洞 | 修复前代码证据 | 核实结论 |
|---|---|---|
| `LIVE-R13-03` | `src/ui/MainWindowLiveWiring.cpp` L92-L101：`DecodeUtf8CodePoint(lineText,&cursor)` 后 `byte += cursor;`（cursor 已是新绝对偏移 → `byte = 2*byte + charLen`，列 ≥2 全部错位）；L103-L108 `LiveAgentPosition()` 无 `kLiveAgentEndOfDocument` 特判（`INT64_MAX` 被钳到末行第 0 列，全量覆盖后旧末行残留） | **属实** |
| `LIVE-R13-01` | 同文件 L155-L161 `openFile` 对不存在路径直接 `"file does not exist"`；L183-L187 `applyEdits` 未打开即 `"file is not open in the editor"`；L252-L257 `saveFile` 同；`src/editor/TextDocument.cpp` L862-L876 `saveAs` 只做原子写、**不创建父目录**（无 `create_directories`） | **属实** |
| `LIVE-R13-02` | 同文件 L285-L292 `openTabs` push 纯路径字符串；L293-L300 无活动带路径标签时**省略** `activeTab` 键；L272 脏关闭错误 `"document is dirty and force is not set"`（不以 `kDirtyBufferError` 开头 → 桥接错映 -32603） | **属实** |
| `LIVE-R13-05` | 同文件 L118-L340 全文件 **0 处** `workspaceTrusted()`；L125-L127 `trustPolicy()` 直接返回 `window_.acpTrustPolicy_`（未开 Agent 面板时为 `nullptr`，桥接跳过 removable/UNC 黑名单）；`services_->settings.acp.permissionMode`/`confirmWrite` 从未读取 | **属实** |
| `LIVE-R13-06` | 同文件 L160 `window_.openFile(...)`、L258 `window_.saveTab(index)`、L271 `window_.closeTab(index, force)` — 三个交互式方法内部 `MainWindowDocuments.cpp` L203/L217/L520/L609 均 `MessageBoxW`；`openFile` 无条件 `activateTab` + `::SetFocus(hwnd_)`（L260） | **属实** |
| `LIVE-R13-09`（host 部分） | 同文件 L138-L148：`std::ifstream` 整文读入后**才**比较 16 MiB；无 4 MiB 出站帧预检。另 `src/editor/TextDocument.cpp` L653（HEAD）`if (minOffset == bufferLength) return;` 使 EOF 纯追加漏发 `markModified/notifyChange` | **属实** |

---

## 1. 改动清单（严格写作用域内）

| 文件 | 变更 |
|---|---|
| `src/acp/LiveAgentHost.hpp` | +211 行：新增**纯函数/契约层**（inline，host 与单测共用同一实现）：`DecodeUtf8CodePoint`、`Utf16ColumnToByteColumn`、`LiveAgentPosition`（含 EOF 哨兵）、`OpenTabInfo`/`MakeOpenTabJson`/`BuildOpenTabsJson`/`BuildActiveTabJson`、`EvaluateLiveAgentWriteAccess`/`LiveAgentWriteAccessError`、`LiveAgentReadSizeExceedsPrecheck`/`ExceedesFrame`、常量 `kWritePermissionDeniedError`、`kPayloadTooLargeError`、`kLiveAgentMaxReadFileBytes`(16 MiB)、`kLiveAgentMaxInlineReadBytes`(4 MiB)。**未改动任何虚函数签名**（FakeHost/bridge 测试零适配） |
| `src/ui/MainWindowLiveWiring.cpp` | +617/-143 行：实现 `MainWindow::openFileQuietly/saveTabQuietly/closeTabQuietly`（无任何 `MessageBoxW`、`focusTab=false` 不 `activateTab`/不 `SetFocus`）；host 6 个入口全部重写：trust 强校验 + 写权限门禁 + 自动打开/新建 + `openTabs` 对象契约 + `activeTab:null` + `kDirtyBufferError` 前缀 + `readFile` 元数据预检；`trustPolicy()` 有效快照；`startLiveAgentBridge` 每次重建 `ToolchainTrustPolicy` 并缓存 workspace/policy 快照 |
| `src/ui/LiveAgentHostWiring.hpp` | +25 行：`cacheWorkspaceSnapshot()`（UI 线程快照，桥接 worker 只读）、`workspaceTrusted()/writeAccess()/ensureWriteAllowed()/ensureTrustedWorkspace()` |
| `src/editor/TextDocument.cpp` | +32 行：`saveAs()` 递归创建缺失父目录（幂等、失败仅返回错误、状态不变）；`applyEdits()` 用 `appliedAny` 取代 `minOffset == bufferLength` 误判（EOF 纯追加正常 `notifyChange`） |
| `tests/mock/mock_live_agent_client.cpp` | +677 行：v1.4.4 全功能 E2E 客户端；原 `--self-test/--manifest/--attach/--file` 用法保持向后兼容，新增 `--new-file/--fs-overwrite/--status-json/--dirty-close/--column-edit/--untrusted`；默认序列补 `openTabs` 5 键对象 + `activeTab` 键断言 |
| `tests/unit/acp_live_host_test.cpp` | 新增 467 行 / 11 个用例 / 158 断言（`unit/acp_*.cpp` glob 自动纳入 `npide_test_acp`） |

**未触碰**（按要求）：`src/acp/LiveAgentBridge.*`（bridge-harden）、`src/app/App.cpp`、`src/ui/MainWindow.hpp`（lead/lifecycle-queue）、`MainWindow.cpp`、`MainWindowDocuments.cpp`、`MainWindowCommands.cpp`、CMakeLists/cmake、版本号。**未** git commit/checkout/reset。

---

## 2. 修复设计要点

### 2.1 LIVE-R13-03 列偏移与文末哨兵（P0）
- `DecodeUtf8CodePoint` 语义确认：`*index` 前进到**下一个码点的绝对字节偏移**；因此 `byte = cursor`（原 `byte += cursor` 为翻倍错误）。
- 纯函数 `Utf16ColumnToByteColumn` 逐码点累计 UTF-16 单元：ASCII 1 单元/1 字节、CJK 1 单元/3 字节、Emoji 2 单元/4 字节；列超行尾钳到 `lineText.size()`；代理对中段按“跨过该码点”取整（列 2 = emoji 之后）。
- `LiveAgentPosition(buffer, line, column)`：`line == kLiveAgentEndOfDocument` → `buffer.positionAt(buffer.length())`；普通行钳位后按上述列映射。`fs/write_text_file` 的 `{0,0}..{EOF,0}` 整文替换因此覆盖旧末行（单行/多行/CRLF/空文件全覆盖，单测逐字节验证）。
- applyEdits 前的重叠/顺序校验保持原有语义。

### 2.2 LIVE-R13-01 自动打开/新建（P0）
- `MainWindow::openFileQuietly(path, focusTab, createIfMissing, error)`：`PathSanitizer::validateOpenPath` → `AbsolutePath`；已打开则复用；存在则 `TextDocument::load`；不存在且 `createIfMissing` 则 `TextDocument::fromText(path, "", …)` **绑定空文档、不落盘**（首个 save 才建文件）。
- host `openFile`：trust 门禁 → 不存在时必须先过 `acp::ResolveWorkspacePath`（junction/黑名单/预留设备名/工作区逃逸复核）+ 写权限门禁 → `openFileQuietly(..., createIfMissing=true)`。
- host `applyEdits`：`index<0` 时先走同一 `openFile` 自动打开/新建，再应用编辑；`fs/write_text_file`（整文替换）对未打开文件/全新文件均成立。
- host `saveFile`：未打开但磁盘存在 → 显式“加载→保存”；未打开且不存在 → 明确报错（不静默造空文件）；新建脏标签 → `saveTabQuietly`。
- `TextDocument::saveAs()`：目标父目录缺失时 `create_directories`（幂等），失败返回错误且不改变文档状态（SV-10 语义不变）；父目录只可能在已通过 PathSanitizer + 工作区 canonical 复核的路径下创建。

### 2.3 LIVE-R13-02 契约（P0）
- `openTabs` 每项对象：`{uri:"file:///…", path, revision, dirty, languageId}`（`LanguageId::ToString`）；untitled 标签按契约排除。
- `activeTab` 键**恒存在**：活动标签是 untitled/无活动 → `nullptr`（JSON null），否则路径字符串。
- `closeTabQuietly` 脏拒绝错误以 `kDirtyBufferError`（`"dirty buffer"`）开头 → 桥接 `HostFailure` 映射 -32000；tab 保持打开。
- 仓内 `mock_live_agent_client` 同步按对象解析并断言 5 键（含 `--status-json` 原始 JSON 输出供脚本 python 校验）。

### 2.4 LIVE-R13-05 信任与权限（P0）
- 所有入口 `ensureTrustedWorkspace()`：`workspaceRoot` 为空或 `window_.workspaceTrusted()==false` → 错误以 `kUntrustedWorkspaceError` 开头（桥接 -32000）。
- `trustPolicy()` 永不返回 nullptr：`startLiveAgentBridge()` 在 UI 线程按当前 workspace root 重建 `ToolchainTrustPolicy::buildContext(...)`（与 ACP 面板同模式，切换目录不残留旧策略），并 `cacheWorkspaceSnapshot()` 供桥接 worker 线程安全读取；另保留 `buildContextForDiscovery()` 兜底快照。
- `EvaluateLiveAgentWriteAccess(trusted, permissionMode, confirmWrite)`：
  - 未受信 → `UntrustedWorkspace`；
  - `permissionMode=="readOnly"` → `ReadOnlyMode`；
  - `"ask"` 且 `acp.confirmWrite==true`（默认）→ `NeedsConfirmation`：非交互活体通道无法弹权限卡 → 按只读结构化拒绝（不弹窗）；
  - `"ask"` 且 `acp.confirmWrite==false`（用户显式预授权）→ 允许。
  - 拒绝消息统一以 `kWritePermissionDeniedError`（`"workspace is not trusted for writing"`，本身以 `kUntrustedWorkspaceError` 开头）→ 桥接 -32000。
- `startLiveAgentBridge()`：未受信工作区**仍启动传输层**（让非受信场景得到结构化 -32000 而不是“无 manifest”），但所有文档操作被 host 拒绝；状态栏给出提示。这是有意的可观测设计（RAC-103 未受信负例因此可测）。

### 2.5 LIVE-R13-06 静默非模态（P0）
- 三个 quiet 原语全部在 `MainWindowLiveWiring.cpp` 实现为 `MainWindow` 成员（`MainWindow.hpp` 声明未改，lead 已预声明）：
  - `openFileQuietly`：无 MessageBoxW；`focusTab=true` 才 `activateTab`（activateTab 自身不 `SetFocus`）；`focusTab=false` 保持 `activeTab_` 不变，仅刷新标签条/标题/状态栏并重绘。
  - `saveTabQuietly`：无保存对话框；untitled 无路径报错；trim-on-save 与 `notifyLspDocumentOpen`/`didSave`/session 清理与交互式 save 对齐；config.json 自身保存仍触发热重载。
  - `closeTabQuietly`：脏 + `force=false` → `"dirty buffer: …"` 错误（不弹窗）；`force=true` 走 `closeTab(index,true)` 的**无对话框分支**（复用 watcher/LSP/session 清理）。
- `showStatusHint()` 与 applyEdits 提示改走 lifecycle-queue 已落地的 `MainWindow::setAgentStatusHint()`（8 s 独立槽，普通 updateStatusBar/save/close 不再覆盖 —— LIVE-R13-12 接线点已就绪并实际使用）。

### 2.6 LIVE-R13-09 host 部分（P1）
- `readFile()`：已打开标签先查 `document->length()`，未打开文件先 `std::filesystem::file_size()`；>16 MiB 直接错误（**0 字节读入**）；≤16 MiB 读取后若 >4 MiB 返回 `kPayloadTooLargeError` 前缀（bridge-harden 已在 `HostFailure` 增加前缀映射 → 原请求 `id` + -32002）。
- `TextDocument::applyEdits()` EOF 纯追加修复（见 1 节）。

---

## 3. 测试与证据（全部真实执行）

### 3.1 单元/契约测试（`tests/unit/acp_live_host_test.cpp`，11 用例 158 断言）
覆盖：
- UTF-16 列映射：ASCII、CJK（1 单元/3 字节）、Emoji 代理对（2 单元/4 字节）、混合行 `abc中文😀def` 列 5→byte9、列 7→byte13、列 10→byte16、全列单调性（回归 `byte += cursor` 翻倍）；
- `kLiveAgentEndOfDocument`：多行/单行/尾部 `\n`/CRLF/空缓冲 → `offsetAt == length`；整文替换后无旧行残留（含替换为空）；
- `openTabs` 对象数组 5 键/类型/`file:///`、空数组合法；`activeTab` null/路径；
- 错误前缀：`dirty buffer`、`workspace is not trusted`、写权限拒绝、`revision conflict`、`kPayloadTooLargeError`；
- 写权限决策 4 分支（受信/未受信/readOnly/ask±confirmWrite）；
- 16 MiB 预检 / 4 MiB 帧阈值（含真实 17 MiB 文件 metadata 预检）；
- `TextDocument::saveAs` 递归建多级新目录（含中文目录名、二次保存幂等、字节往返）；父目录创建失败时返回错误且 modified/buffer/path 不变；
- `applyEdits` EOF 追加触发 `notifyChange`（空文档首次写入/EOF 追加各 1 次），越界批不通知。

实测：
```
> npide_test_acp.exe "[live][host]"
All tests passed (158 assertions in 11 test cases)
```

### 3.2 `npide_test_acp` 全量 ctest（Debug，`build/host`，重建 GUI 后）
```
> ctest --test-dir build/host -C Debug -R "^npide_test_acp$" --output-on-failure
Test project D:/DSh workspace/NotePad-LiteIDE/build/host
    Start 11: npide_test_acp
1/1 Test #11: npide_test_acp ...................   Passed   11.85 sec

100% tests passed, 0 tests failed out of 1
Total Test time (real) =  11.85 sec

> build/host/tests/Debug/npide_test_acp.exe
All tests passed (1629 assertions in 86 test cases)
```
说明：该目标同时包含 bridge-harden 的 `acp_live_bridge_test.cpp`（含 `[attach][r13]` 50 轮 `--acp-attach` 压测）、`acp_client_test.cpp`（需先建 `npide_mock_acp_agent`）与本包的 11 个 host 契约用例。首次集成时出现过 1 例失败（`--acp-attach` 立即 EOF 挂住），根因是集成树 `NotePadLiteIDE.exe` 早于 `src/app/App.cpp` 的 LIVE-R13-10 修复（stale exe，非用例 flake，也非本包改动）；**重建 `NotePadLiteIDE` 目标后 100% 通过**（已与 bridge-harden 互相确认）。

### 3.3 `npide_test_editor`（我改动了 TextDocument.cpp，回归验证）
```
> npide_test_editor.exe
All tests passed (568 assertions in 40 test cases)
```

### 3.4 真实 GUI + 打包 EXE 的活体接口 E2E（RAC-100/101/103/104 证据）
驱动脚本：`_logs/r13/run_host_e2e.sh`；完整原始输出：`_logs/r13/host-e2e-run.out`、`_logs/r13/host-e2e/e2e.log`。
环境：`build/host/Debug/NotePadLiteIDE.exe` 拷贝为 portable `app/NotePadLiteIDE.exe`，`--portable --new-window`；`userdata/config.json` 含 `acp.externalAgentApi=true, acp.confirmWrite=false, acp.permissionMode="ask"`；`userdata/trust.json` 列出正向工作区；客户端为同构建的 `npide_mock_live_agent_client.exe`。

**Phase A（未受信工作区，trust.json 空）**
```
[step] untrusted -32000 OK
{"activeTab":null,"foreground":true,"minimized":false,"openTabs":[],"pid":…,"workspaceRoot":"…\\ws-untrusted"}
```
**Phase B（受信工作区）；连同 Phase A 共 17/17 检查 PASS**
```
[PASS] untrusted workspace -32000                    # Phase A
[PASS] untrusted ide/status still answers structurally
[PASS] active-tab-null                               # 仅开文件夹：activeTab 显式 null
[PASS] status-json empty workspace                   # openTabs:[]
[PASS] new-file create+edit+save                     # agent-probe/sub/new.md（新子目录）
[PASS] new file exists on disk
[PASS] fs-overwrite opened/unopened                  # 已打开/未打开各一次
[PASS] no old line residue                           # 旧 5 行 0 残留
[PASS] dirty-close -32000                            # 错误以 "dirty buffer" 开头，磁盘未变
[PASS] column-edit byte-exact                        # 3 段 applyEdits（第 5 列起）41 字节逐位一致
[PASS] default sequence                              # open→read→apply(rev+1)→-32010→save→close→越界-32001
[PASS] demo.cpp marker persisted
[PASS] status-json with bound tab                    # openTabs 对象 5 键（file:/// URI）
[PASS] attach default sequence                       # --acp-attach 子进程完成整序列并 exit 0
[PASS] attach new-file mode                          # attach 通道新建文件成功
[PASS] attach-created file exists
[PASS] read-over-limit fast rejection                # 17 MiB 元数据预检 15ms 拒绝
HOST-CONTRACT REAL-GUI E2E: ALL PASS
```
关键原始证据：
```
{"activeTab":null,"foreground":true,"minimized":false,"openTabs":[{"dirty":false,"languageId":"cpp","path":"D:\\…\\ws\\src\\demo.cpp","revision":2,"uri":"file:///D:/DSh%20workspace/…/ws/src/demo.cpp"}],"pid":…,"workspaceRoot":"D:\\…\\ws"}
[step] activeTab null OK
[step] column-edit OK (3 edits from column 5, 41 bytes verified)
[disk] 0123中A文中😀a😀bcdef
[step] new-file saved OK (agent-probe/sub/new.md, 44 bytes, parentDir=yes)
[disk] fs-overwrite replacement body / unopened-pass     （旧 5 行 0 残留）
[step] fs-overwrite OK opened/unopened
[step] dirty-close -32000 OK
[step] untrusted -32000 OK
[step] editor/open OK (revision=2) … [step] --acp-attach child exited cleanly (0)
[step] over-limit read rejected fast (15ms, code=-32603, message 前缀 "file exceeds the 16 MiB live-agent read limit")
```

---

## 4. 与其他工作包的接线点（已对齐）

| 对方 | 内容 | 状态 |
|---|---|---|
| bridge-harden（task-60） | 请求其在 `LiveAgentBridge::HostFailure()` 增加 `kPayloadTooLargeError → kLimitExceeded(-32002)` 映射（host 4 MiB 预检需要）。对方已回复落地（revision-conflict 之后、untrusted/dirty 之前），并新增 `[r13]` 用例断言 -32002 + 原 `id`。`kWritePermissionDeniedError` 以 `kUntrustedWorkspaceError` 开头，走既有 -32000 规则无需改 bridge | ✅ |
| lifecycle-queue（task-62） | 我调用其新增的 `MainWindow::setAgentStatusHint()`（`showStatusHint`/applyEdits 提示不再被 save/close 覆盖）；其 `restartLiveAgentBridgeForWorkspace()`（openFolder/CloseFolder/shutdown）调用我的 `start/stopLiveAgentBridge`，`start` 每次重建 trust 快照 + 缓存 workspace，切目录不会残留旧策略 | ✅ |
| lead | `MainWindow.hpp` 的 quiet 原语与 `restartLiveAgentBridgeForWorkspace` 声明未改动；我只实现 quiet 三件套（后者由 lifecycle-queue 实现） | ✅ |

---

## 5. 风险 / 限制 / 待裁决

1. **签发期 E2E 前提（重要）**：正向用例 config 需 `acp.confirmWrite=false`（默认 `true` 时非交互活体通道按 LIVE-R13-05 语义只读返回 -32000）；工作区必须已受信（`userdata/trust.json`，注意文件名是 `trust.json` 不是 `trusted_workspaces.json`）。已 send_message 给 lead。若希望“默认开启外部 Agent 即可写”，需由 core/UI 决策修改 `AcpSettings::confirmWrite` 默认或设置页暴露该开关（不在我写域）。
2. **fs/write_text_file 落盘语义**：v1.4.3 桥设计为“整文替换活体缓冲 + 单步 Undo”，落盘仍走 `editor/save`；`--fs-overwrite` 模式因此为 fs/write → editor/save 后校验磁盘。若要求 fs/write 直接落盘，属 bridge 语义变更（未在本包改）。
3. **未受信工作区**：传输层仍启动（否则非受信负例拿不到结构化 -32000），但 host 全部文档操作拒绝。这是有意取舍，已在 `startLiveAgentBridge` 注释与本文档说明。
4. **4 MiB 出站预检的映射**：依赖 bridge-harden 已落地的 `kPayloadTooLargeError` 前缀映射（其 `HostFailure` 在 revision-conflict 之后、untrusted/dirty 之前判定 → -32002 且保留原请求 id，并已有 `[r13]` 用例）；若该映射被后续改动移除，host 侧 >4 MiB 会退化为 -32603（仍是拒绝，桥接层自身仍有 -32002 兜底）。
5. **16 MiB 预检错误码**：`readFile` 对 >16 MiB 返回 `file exceeds the 16 MiB live-agent read limit`（-32603，非 -32002）；RAC-104 要求的是“毫秒级拒读 + 0 内存飙升”，实测 17 MiB 文件 15ms 拒绝（`--read-over-limit`）。4 MiB 出站帧限制的拒绝才是 -32002。
6. **`openTabs` 不含 untitled 标签**（契约同 v1.4.3 文档），活动标签为 untitled 时 `activeTab:null`（RAC-101 语义）。
7. **新建空文档不落盘**：`editor/open(create)` 对不存在路径只建内存缓冲；只有 `editor/save`/`fs/write+save` 才产生文件（防“被拒回合留下空文件”）。
8. `--new-window`：E2E 为规避与队友 GUI 的单实例互斥而使用；不影响活体接口（独立 Named Pipe）。

---

## 6. 产物路径

- 报告：`_logs/r13/host-contract-report.md`（本文件）
- E2E 驱动：`_logs/r13/run_host_e2e.sh`
- E2E 原始输出：`_logs/r13/host-e2e-run.out`、`_logs/r13/host-e2e/e2e.log`、`_logs/r13/host-e2e/app/userdata/run/live-agent.json`、E2E 现场工作区 `_logs/r13/host-e2e/ws/**`
- 单测：`tests/unit/acp_live_host_test.cpp`
- mock 客户端：`tests/mock/mock_live_agent_client.cpp`（target `npide_mock_live_agent_client`）

---

## 7. mock_live_agent_client 最终 CLI（供签发脚本使用）

原用法保持向后兼容：`--self-test`、`--manifest <live-agent.json> [--file <rel>] [--keep-open]`、`--manifest … --attach <exe> [--attach-portable] [--pid N]`。
v1.4.4 新增（都需要 `--manifest`；`--attach` 可与任一新模式组合走 stdio 子进程通道）：

| 参数 | 行为 | 成功输出 |
|---|---|---|
| `--new-file <rel> [--content <text>]` | 对不存在路径 `editor/open`(自动 create) → `editor/applyEdits` 写内容 → `editor/save`，校验活体缓冲与磁盘字节；父目录可全新 | `[step] new-file saved OK (…, parentDir=yes)` |
| `--fs-overwrite <rel> [--content <text> \| --content-file <file>]` | `fs/write_text_file` 整文覆盖：文件已打开 → 写+save+校验；再 close 后对未打开文件再来一次 → 校验磁盘无旧行 | `[step] fs-overwrite OK opened/unopened` |
| `--status-json` | `ide/status`，stdout 单行打印原始 JSON，并断言 `openTabs` 每项 5 键（uri/path/revision/dirty/languageId，uri 为 `file:///`）、`activeTab` 键恒存在且为 null 或 openTabs 内的路径 | `[step] status-json OK (N tabs, activeTab=…)` + 原始 JSON |
| `--dirty-close <rel>` | 打开→applyEdits 制造脏→`editor/close`(force=false)，断言 `-32000` 且 message 以 `dirty buffer` 开头、磁盘未被改写、tab 仍打开 | `[step] dirty-close -32000 OK` |
| `--column-edit <rel>` | 首行含 ASCII+中文+Emoji，从 UTF-16 第 5 列起 3 段连续 `applyEdits`（ASCII/CJK/Emoji），用**客户端独立 UTF-16 参考实现**回读断言字节精确，再 save 校验磁盘 | `[step] column-edit OK (3 edits from column 5, N bytes verified)` |
| `--read-over-limit <rel>` | 对 >16 MiB 文件执行 `editor/read`，断言 ≤2s 返回限制错误（`-32002` 或 message 含 `16 MiB`/`4 MiB`/`payload too large`），验证 metadata 预检不整盘读入 | `[step] over-limit read rejected fast (<ms>, code=…)` |
| `--active-tab-null` | 仅开文件夹、无文件参数启动 GUI：`ide/status` 的 `activeTab` 必须为 JSON null | `[step] activeTab null OK` |
| `--untrusted [--file <rel>]` | 未受信工作区：写/打开都必须返回 `-32000` 且 message 含 `not trusted` | `[step] untrusted -32000 OK` |

退出码：`0` 成功；`1` 协议/断言失败；`2` 用法或 manifest 发现失败。所有模式在成功后会正常关闭 `--acp-attach` 子进程（stdin EOF，等待退出码 0）。

