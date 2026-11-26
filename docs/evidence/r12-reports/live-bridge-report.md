# R12 / EXT-AGENT-01 外部 Agent 前后台活体操作接口 — 交付报告（T3.1–T3.3）

| 项 | 内容 |
|---|---|
| 任务 | task-58 · EXT-AGENT-01（`SR-32` / `BR-107` / `RAC-99`），依据 47 §3 / 48 §4 / 49 T3.1–T3.3 / 50 §5–§6 |
| 负责人 | live-bridge |
| 仓库 | `D:\DSh workspace\NotePad-LiteIDE`（HEAD `b9ff9a3` v1.4.2 + 本轮工作区改动，未 commit） |
| 构建 | `build/live`（VS 2026 x64 Debug，`NPIDE_BUILD_TESTS=ON NPIDE_GRAMMAR_P1=ON NPIDE_GRAMMAR_COMPRESS=ON`） |
| 日期 | 2026-11-26 |

## 0. 结论

EXT-AGENT-01 的 T3.1–T3.3 全部落地，真实运行验证通过：

- 新建 Owner-only 重叠命名管道 `\\.\pipe\NotePadLiteIDE-Agent-v1-<pid>`（`FILE_FLAG_OVERLAPPED`、`D:(A;;GA;;;OW)`、`PIPE_REJECT_REMOTE_CLIENTS`、最多 8 并发），NDJSON JSON-RPC 2.0，4 MiB 帧上限（超限 `-32002` 且丢到换行后连接可继续用），256-bit CSPRNG 会话令牌（`BCryptGenRandom`），`initialize` 前/错令牌一律 `-32001`。
- 发现清单 `<userdata>/run/live-agent-<pid>.json` + `live-agent.json`：owner-only DACL、同目录 tmp + `MoveFileExW` 原子替换；退出清理、重启清理死 PID；默认关闭（`externalAgentApi=false` 时无管道、无清单）。
- 活体编辑协议：`initialize` / `ide/status` / `editor/open` / `editor/read` / `editor/applyEdits`（expectedRevision 冲突 `-32010`、单步 Undo 事务）/ `editor/save` / `editor/close`（dirty 默认拒绝）/ `fs/read_text_file` / `fs/write_text_file`（活体脏缓冲优先、整文单事务替换）。全部经 `LiveAgentHost::postTask` 投递 UI 线程，`promise/future` 30s 上限，默认不 `SetForegroundWindow`。
- `--acp-attach [--pid N]`：GUI 初始化前分流，校验清单 PID 存活 + 令牌长度/格式 + 管道命名空间，stdin/stdout 与命名管道双向泵，主窗退出/IDE 关闭时干净退出 0，全程不弹 MessageBox。
- 设置页新增第 5 页「AI / ACP」：`externalAgentApi` 开关（默认关 + “仅本机当前用户可连接”提示）与「查看实时连接信息」（pipeName/PID/令牌前 8 位，未开启时提示“未开启”）。
- 测试：`npide_test_acp` 全绿（4.61 s，64 case），新增 live 用例 17 case / 537 assertions 全 PASS；`npide_mock_live_agent_client` ctest PASS；真实 GUI（最小化）RAC-99 E2E 通过（直连 + `--acp-attach` 两条链路）；PE 导入表 0 网络 DLL（bcrypt 为系统 DLL）；清单 SDDL 实测 owner-only。

## 1. 现状核实（先证缺口，再实现）

HEAD `b9ff9a3` 下 `src/acp/` 只有 `AcpClient/AcpDiscovery/AcpProtocol/AcpServer/AcpWorkspace`，不存在任何活体 GUI 外部接口：

```
$ git rev-parse --short HEAD
b9ff9a3
$ ls src/acp/
AcpClient.cpp AcpClient.hpp AcpDiscovery.cpp AcpDiscovery.hpp AcpProtocol.cpp
AcpProtocol.hpp AcpServer.cpp AcpServer.hpp AcpWorkspace.cpp AcpWorkspace.hpp
$ grep -rn "LiveAgentBridge\|live-agent\|acp-attach" src/    # 仅命中本轮新增文件与 lead 预置字段
src/core/Settings.hpp:152:    bool externalAgentApi = false;   # lead 预置（默认关闭）
$ grep -rln "CreateNamedPipeW" src/
src/app/SingleInstance.cpp          # 仅单实例路径转发（单向 INBOUND 管道），无活体编辑协议
```

即 47 §3 / 48 §4 指出的缺口成立：无 `LiveAgentBridge`、无 `live-agent.json` 发现清单、无 `--acp-attach`、无 `externalAgentApi` 消费方（本轮补齐）。

## 2. 交付物

| 文件 | 作用 |
|---|---|
| `src/acp/LiveAgentHost.hpp`（新） | 宿主回调契约（UI 线程适配点），FakeHost/单测与 lead 的 `LiveAgentHostWiring` 共同实现 |
| `src/acp/LiveAgentBridge.hpp`（新） | 管道服务端公开 API + 纯函数（token/manifest/frame/slice） |
| `src/acp/LiveAgentBridge.cpp`（新） | 重叠命名管道、NDJSON 分发、鉴权门禁、manifest 原子写/清理、UI 派发与超时 |
| `src/app/CommandLine.hpp/.cpp` | `--acp-attach`、`--pid N` 解析与帮助文本 |
| `src/app/App.cpp` | GUI 初始化前分流 `RunAcpAttachMode`：清单发现/校验 + stdio↔pipe 双向泵 |
| `src/ui/SettingsTab.hpp/.cpp` | 新增「AI / ACP」第 5 页（开关 + 实时连接信息）；Delegate 尾部追加两个可选回调 |
| `tests/unit/acp_live_bridge_test.cpp`（新） | FakeHost 驱动的 17 个用例（被 `npide_test_acp` 的 `unit/acp_*.cpp` glob 自动纳入） |
| `tests/mock/mock_live_agent_client.cpp`（新） | 真实命名管道客户端 E2E（直连 + `--acp-attach` 子进程两种模式；lead 已在 `tests/CMakeLists.txt` 注册 `npide_mock_live_agent_client`） |

## 3. `LiveAgentHost` 契约（lead 已按此实现 `LiveAgentHostWiring`）

```cpp
namespace npide::acp {
using Json = nlohmann::json;
struct LiveAgentEdit { int64_t startLine, startColumn, endLine, endColumn; std::string newText; };
struct LiveAgentApplyResult { int64_t newRevision = 0; bool dirty = false; };
inline constexpr int64_t kLiveAgentEndOfDocument = INT64_MAX; // fs/write 整文替换哨兵
inline constexpr std::string_view kRevisionConflictPrefix = "revision conflict"; // -> -32010
inline constexpr std::string_view kDirtyBufferError      = "dirty buffer";      // -> -32000
inline constexpr std::string_view kUntrustedWorkspaceError = "workspace is not trusted";

class LiveAgentHost {
 public:
  virtual void postTask(std::function<void()> task) = 0;                       // PostMessageW 投递 UI 线程
  virtual std::string workspaceRoot() const = 0;                              // 规范化 UTF-8；空=无工作区→Start fail-closed
  virtual std::shared_ptr<const ToolchainTrustPolicy> trustPolicy() const = 0; // 可 nullptr
  virtual std::optional<std::pair<std::string,int64_t>> readFile(const std::string& path, std::string* error) = 0;
  virtual bool openFile(const std::string& path, bool focusTab, bool activateWindow, int64_t* revision, std::string* error) = 0;
  virtual bool applyEdits(const std::string& path, const std::vector<LiveAgentEdit>& edits,
                          int64_t expectedRevision, LiveAgentApplyResult* result, std::string* error) = 0; // <0 = force
  virtual bool saveFile(const std::string& path, std::string* error) = 0;
  virtual bool closeFile(const std::string& path, bool force, std::string* error) = 0;
  virtual Json statusJson() = 0;
  virtual void showStatusHint(const std::string& text) = 0;
};
}
```

线程约定：`workspaceRoot()/trustPolicy()` 只在 Start 快照（须线程安全）；其余 7 个操作仅在 `postTask` 投递的 UI 任务内被调用（UI 线程，可直接操作 TextDocument/tab）；postTask 掉任务时 bridge 30 s 超时回 `-32003`，绝不阻塞 UI 线程。

Bridge 构造/生命周期（lead 在 `MainWindow::startLiveAgentBridge()` 使用）：

```cpp
struct LiveAgentBridgeOptions {
    std::filesystem::path manifestDirectory; // <AppPaths.baseDir>/"run"
    std::string pipeName;                    // 空=默认 \\.\pipe\NotePadLiteIDE-Agent-v1-<pid>
    std::string workspaceRoot;               // 空=host->workspaceRoot()
    bool allowActivateWindow = false;        // wire activateWindow 仅在策略允许时生效
    std::size_t maxConnections = 8;
};
LiveAgentBridge(LiveAgentHost& host, LiveAgentBridgeOptions options);
bool Start(std::string* error); void Stop(); bool IsRunning() const;
std::string PipeName() const; std::string SessionToken() const; std::string SessionTokenPrefix(std::size_t chars = 8) const;
static std::optional<LiveAgentConnectionStatus> CurrentStatus(); // SettingsTab 直接读取
```

## 4. 传输与安全实现要点

- **零网络**：本 TU 只 `#pragma comment(lib, "bcrypt.lib")` + `advapi32.lib`；无 socket/HTTP/WinHTTP 代码。
- **管道**：`PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED`、`PIPE_TYPE_BYTE|PIPE_READMODE_BYTE|PIPE_WAIT|PIPE_REJECT_REMOTE_CLIENTS`、`maxInstances=8`；接受循环按 slots 上限 8 建实例，worker 线程逐连接处理，`Stop()` 置停止事件 + `CancelIoEx` 后 join，毫秒级退出。
- **DACL**：`ConvertStringSecurityDescriptorToSecurityDescriptorW(L"D:(A;;GA;;;OW)")`，仅对象属主（当前登录用户）可访问；manifest 文件与 `run/` 目录同样以该 SDDL 创建（实测见 §8.5）。
- **令牌**：`BCryptGenRandom(nullptr, 32 bytes, BCRYPT_USE_SYSTEM_PREFERRED_RNG)` → 64 位小写 hex（256-bit）；常数时间比较；`initialize` 前/错令牌/缺令牌全部 `-32001`；令牌不进任何日志，UI 只显示前 8 位。
- **帧上限**：`NdjsonFramer(limits::kAcpMaxLineBytes)`（4 MiB）；超限回 `-32002` 并丢弃到下一换行，后续帧仍可解析（单测覆盖）。
- **路径护栏**：所有 `path` 参数经 `npide::acp::ResolveWorkspacePath(workspaceRoot, ...)`：拒绝 `..` 父逃逸、junction 逃逸、`.ssh/.gnupg/.aws/.env`、Win32 保留设备名（CON/NUL…）、工作区外绝对路径；失败 `-32001`。bridge 另拒绝 UNC 工作区与 `ToolchainTrustPolicy` 的 blocked root。
- **manifest**：`tmp`（owner-only SDDL）+ `WriteFile/FlushFileBuffers` + `MoveFileExW(MOVEFILE_REPLACE_EXISTING|MOVEFILE_WRITE_THROUGH)`；两文件 `run/live-agent-<pid>.json` 与 `run/live-agent.json`；字段 `protocolVersion/pid/pipeName/token/workspaceRoot/capabilities/startedAt`；Start 先 `CleanupDeadManifests()`（死 PID 清单与失效 `live-agent.json` 删除），Stop 删除自有清单且只在 `live-agent.json` 仍指向本进程时删除它，不误删活体兄弟实例。
- **前后台/不抢焦点**：所有文档操作 `host.postTask`（lead 的 `queueUiTask` → `PostMessageW` 唤醒，最小化/隐藏/后台可用）；bridge 从不调用 `SetForegroundWindow`；`activateWindow` 默认 false 且需 `options.allowActivateWindow` 才可能传给 host。

## 5. 协议方法（NDJSON JSON-RPC 2.0）

| 方法 | 参数 | 返回 / 错误 |
|---|---|---|
| `initialize` | `token` | `protocolVersion:1`、`capabilities{liveEditorOps,supportsBackgroundEdit,expectedRevisionGuard,singleStepUndo}`、`pid`、`workspaceRoot`；错/缺令牌/未握手前业务方法 `-32001` |
| `ide/status` | — | host `statusJson()`（pid/foreground/minimized/workspaceRoot/openTabs/activeTab），bridge 补齐缺省键 |
| `editor/open` | `path`、`focusTab?`、`activateWindow?` | `{revision,path,activated}`；`activateWindow` 受 host 策略限制 |
| `editor/read` | `path`、`startLine?`、`endLine?`（0-based 闭区间） | `{path,revision,text}`；优先 host 活体缓冲，未打开回退读盘 |
| `editor/applyEdits` | `path`、`expectedRevision`（或 `force:true`）、`edits[]`（`startLine/startColumn/endLine/endColumn/newText`） | `{path,newRevision,dirty}`；revision 冲突 `-32010` 且不写缓冲；单批 = 单个 Undo 事务 |
| `editor/save` | `path` | `{path,saved:true,dirty:false}` |
| `editor/close` | `path`、`force?` | `{path,closed:true}`；dirty 且未 force → `-32000` 且不关闭 |
| `fs/read_text_file` | `path`、`line?`（ACP 1-based）、`limit?` | `{content,revision,path}`，活体缓冲优先 |
| `fs/write_text_file` | `path`、`content` | `{path,revision,dirty}`；转为整文替换的单个 Undo 事务；>8 MiB `-32002` |

错误码：`-32001`（鉴权/路径越界）、`-32000`（权限/未信任/dirty 拒绝）、`-32002`（帧/载荷超限）、`-32010`（revision 冲突）、`-32601`（未知方法）、`-32602`（参数非法）、`-32603`（host 内部错误/超时映射）。

## 6. `--acp-attach [--pid N]`

- `CommandLine`：`bool acpAttach`、`int acpAttachPid`；`--pid` 校验 1..INT32_MAX；帮助文本已补。
- `App::run()`：在 `acpServer` 分支之后、SingleInstance/UI/GUI 之前分流 `RunAcpAttachMode(exeDir, options)`（`build/live/Debug` 中 `NotePadLiteIDE.exe --acp-attach ...` 全程无窗口）。
- 发现：`AppPaths::resolveWithFallback(exeDir, &reason, options.portable).baseDir / "run"` +（`--pid` ? `live-agent-<pid>.json` : `live-agent.json`）；校验 JSON 结构、`pid` 存活（`OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION)`+`STILL_ACTIVE`）、`token` 长度 64 且全 hex、`pipeName` 以 `\\.\pipe\` 开头。
- 泵：`CreateFileW(..., FILE_FLAG_OVERLAPPED)`；writer 线程 stdin→pipe，reader 线程 pipe→stdout；stdin EOF（或 `ERROR_BROKEN_PIPE`）→ `CancelIoEx` 收尾退出 0；主窗退出 → 管道断开 → reader 结束 → 退出 0；stderr 诊断（不 MessageBox）。
- 负例实测：无清单 → 退出码 2 + 中文 stderr；`--pid abc` → 退出码 2（main.cpp 已按 lead 修改不弹 MessageBox，实测无弹窗）。

## 7. 设置页「AI / ACP」（`SettingsTab` 第 5 页）

- 开关 `settings_.acp.externalAgentApi`（默认 false）+ 提示“仅本机当前用户可连接（Owner-only DACL / 256-bit 会话令牌），零网络端口、零网络 DLL；编辑以单步 Ctrl+Z 事务写入”。
- 切换时 `notifyChanged()` 走 host 持久化（`AcpSettings::ToConfig` 已含该字段），并回调可选 `Delegate::onExternalAgentApiChanged(bool)`（lead 用于即时启停 bridge）。
- 「查看实时连接信息」：优先 `Delegate::acpConnectionInfoProvider`，否则直接读 `LiveAgentBridge::CurrentStatus()`；显示 pipeName / PID / 令牌前 8 位 / workspaceRoot / startedAt；未开启显示“未开启：…无命名管道、无发现清单”，已开启未就绪显示等待提示。`navItemRect(4)` 有效（lead 截图矩阵可用）。

## 8. 测试与实测证据（全部真实运行）

### 8.1 构建

```
$ cmake --build build/live --config Debug --parallel 4 --target npide_test_acp
  npide_acp_obj.vcxproj -> ...\npide_acp_obj.lib
  npide_acp.vcxproj -> ...\npide_acp.lib
  npide_test_acp.vcxproj -> ...\tests\Debug\npide_test_acp.exe          (EXIT=0)
$ cmake --build build/live --config Debug --parallel 4 --target NotePadLiteIDE
  NotePadLiteIDE.vcxproj -> ...\build\live\Debug\NotePadLiteIDE.exe      (EXIT=0)
$ cmake --build build/live --config Debug --parallel 4 --target npide_mock_live_agent_client
  npide_mock_live_agent_client.vcxproj -> ...\tests\Debug\npide_mock_live_agent_client.exe (EXIT=0)
```

### 8.2 ctest（真实摘要）

```
$ ctest --test-dir build/live -C Debug -R "npide_test_acp|npide_mock_live_agent_client" --output-on-failure
    Start 11: npide_test_acp
1/2 Test #11: npide_test_acp ...................   Passed    4.61 sec
    Start 14: npide_mock_live_agent_client
2/2 Test #14: npide_mock_live_agent_client .....   Passed    0.03 sec

100% tests passed, 0 tests failed out of 2
Total Test time (real) =   4.64 sec
```

live-agent 专项过滤（含真实 `--acp-attach` 子进程用例）：

```
$ ./build/live/tests/Debug/npide_test_acp.exe "[live]"
All tests passed (537 assertions in 17 test cases)
```

覆盖：默认关闭无管道/无清单；256-bit token；manifest 原子写/往返/死 PID 清理；错 token/未 initialize/缺 token → `-32001`；expectedRevision 冲突 `-32010` 且缓冲不变；多 hunk 单 Undo 事务；`editor/open` 默认不抢焦点；行区间读；fs 活体脏缓冲优先 + 整文单事务写；`../outside`、`.ssh`、`.gnupg`、`.aws`、`.env`、`CON`、`nul.txt`、工作区外绝对路径全部 `-32001`；4 MiB 超帧 `-32002` 后连接仍可用；8 连接并发全部成功；真实 `NotePadLiteIDE.exe --acp-attach --portable --pid N` 子进程走完 initialize→open→read→applyEdits→save→close 并以 0 退出。

### 8.3 真实 GUI RAC-99 E2E（最小化后台 + 无焦点劫持 + 两种接入）

`--portable` 启动真实 `NotePadLiteIDE.exe`（`acp.externalAgentApi=true`），PowerShell 用 `ShowWindowAsync(SW_MINIMIZE)` 最小化，`IsIconic=True`；随后 `npide_mock_live_agent_client` 直连命名管道、再经 `--acp-attach` 子进程各跑一遍完整序列：

```
[manifest] ...\userdata\run\live-agent-56120.json
[manifest] pid=56120 pipe=\\.\pipe\NotePadLiteIDE-Agent-v1-56120 tokenLen=64
[manifest] latest exists=True
[manifest] workspaceRoot=D:\DSh workspace\NotePad-LiteIDE\build\live relativeFile=e2e-workspace/src/demo.cpp
[gui] hwnd=5771780 minimised=True
[direct] [step] initialize OK (pid=56120)
[direct] [step] ide/status OK (foreground=0, minimized=1, tabs=1)
[direct] [step] editor/open OK (revision=1)
[direct] [step] editor/read OK (30 bytes)
[direct] [step] editor/applyEdits OK (newRevision=2, dirty=1)
[direct] [step] expectedRevision conflict rejected (-32010) OK
[direct] [step] editor/save OK
[direct] [step] editor/close OK
[direct] [step] workspace escape rejected (-32001) OK
[direct] mock_live_agent_client E2E OK
[attach] [info] using --acp-attach child bridge
[attach] [step] initialize OK (pid=56120)
[attach] [step] ide/status OK (foreground=0, minimized=1, tabs=0)
[attach] [step] editor/open OK (revision=1)
[attach] [step] editor/read OK (49 bytes)
[attach] [step] editor/applyEdits OK (newRevision=2, dirty=1)
[attach] [step] expectedRevision conflict rejected (-32010) OK
[attach] [step] editor/save OK
[attach] [step] editor/close OK
[attach] [step] workspace escape rejected (-32001) OK
[attach] [step] --acp-attach child exited cleanly (0)
[attach] mock_live_agent_client E2E OK
[focus] before=380243884 afterDirect=380243884 afterAttach=380243884 stable=True
[cleanup] guiExited=True manifestRemoved=True latestRemoved=True
[file] markerPresent=True bytes=68
RAC-99 REAL-GUI E2E OK
```

### 8.4 默认关闭 + attach 负例（真实进程）

```
=== attach negative: no manifest ===
exit=2
--acp-attach 无法读取活体连接清单: file does not exist
请在「设置 → AI / ACP」启用外部 Agent 接口后重试。
=== attach negative: bad --pid ===
exit=2
无效的 --pid 进程号
=== default-off GUI: externalAgentApi=false ===
gui_exit=0
run_dir_contents:
                  # run/ 下无任何 live-agent*.json（无管道、无发现文件）
```

### 8.5 清单 DACL / SDDL 实测（SR-32）

```
manifest=...\userdata\run\live-agent-21196.json
pid=21196 protocol=1 tokenLen=64 caps=liveEditorOps,supportsBackgroundEdit,expectedRevisionGuard,singleStepUndo
owner=SSIRA-ASUS-TX\31162
sddl=O:S-1-5-21-...-1001G:S-1-5-21-...-1001D:(A;;FA;;;OW)
aces:
  OWNER RIGHTS | FullControl | Allow | inherited=False
latestExists=True
runDirSddl=O:S-1-5-21-...-1001G:S-1-5-21-...-1001D:P(A;;FA;;;OW)
```

即文件/目录均只有 `OWNER RIGHTS` 一条 FullControl ACE，无 Everyone/Users/Authenticated Users。

### 8.6 PE 导入表 / 零网络（RED-11）

```
$ dumpbin -imports build/live/Debug/NotePadLiteIDE.exe
advapi32.dll bcrypt.dll cabinet.dll comdlg32.dll crypt32.dll d2d1.dll d3d11.dll dcomp.dll
dwmapi.dll dwrite.dll gdi32.dll imm32.dll kernel32.dll ole32.dll shell32.dll user32.dll
version.dll wintrust.dll
network DLL hits (ws2_32|winhttp|wininet|urlmon|httpapi|websocket|mswsock|dnsapi) = 0
bcrypt.dll: 1F BCryptGenRandom      # 系统 CSPRNG，非网络
```

## 9. 风险 / 交办（需 lead 决策或知悉）

1. **【P1，lead 写作用域，已单独消息报告】主窗接线顺序缺陷**：`MainWindow.cpp` 在 CLI targets 循环**之前**调用 `startLiveAgentBridge()`，而 `LiveAgentHostWiring::workspaceRoot()` 依赖 `workspaceRoot_`。实测首次 `NotePadLiteIDE.exe <folder> <file>` 启动不生成清单（日志无错误）；先把 targets 打开再 Start，并在 `openFolder()` 成功后补一次 `startLiveAgentBridge()`。本次 RAC-99 E2E 用“预启动一次保存 `session.json` workspaceRoot + 二次启动 restoreSession”绕过；该顺序问题修复前，用户从命令行直接打开文件夹时活体接口不会开启。
2. **EXE 体积**：本机 `build/live/Debug/NotePadLiteIDE.exe` 为 Debug 产物 19,631,616 B（Debug 不受 ≤6500 KB Release 门禁）；Release 门禁由 lead 打包实测。新增代码不引入第三方库/网络 DLL。
3. **`npide_test_ui` 全量在本机 ctest 900 s 超时**（超时点在 UI 全套，不是编译失败，`[settings]` 过滤 394 assertions / 16 cases 全 PASS）；SettingsTab 新增第 5 页使 chrome hit 数 6→7，已核对 `ui_settings_a11y_test.cpp` 的 `firstBody <= 8` 等断言仍满足。建议 agent-ux/lead 在各自 build 目录按既有节奏跑全量。
4. **SettingsTab::Delegate** 尾部新增两个 `std::function` 字段（默认空），lead 的 6 参数聚合初始化保持合法；`onExternalAgentApiChanged` 由 lead 选择性接入即可。
5. **attach 语义**：stdin EOF 视为外部 Agent 正常结束，已收到的响应写完即退出 0；若主窗先退出而 stdin 仍打开，会 detach 阻塞在控制台读的 writer 线程随进程退出（无法中断控制台同步读），reader 正常收尾。
6. **manifest 含完整 token**（协议发现所需，SR-32 明确允许），文件/目录为 owner-only ACL；UI 与日志只出现前 8 位；`SessionToken()` 仅进程内可读。

## 10. 变更文件（写作用域核对）

新增：`src/acp/LiveAgentHost.hpp`、`src/acp/LiveAgentBridge.hpp`、`src/acp/LiveAgentBridge.cpp`、`tests/unit/acp_live_bridge_test.cpp`、`tests/mock/mock_live_agent_client.cpp`。

修改：`src/app/CommandLine.hpp`、`src/app/CommandLine.cpp`、`src/app/App.cpp`、`src/ui/SettingsTab.hpp`、`src/ui/SettingsTab.cpp`。

未触碰：`src/ui/MainWindow.*`、`AgentPanel*`、`src/core/Settings.*`、`CMakeLists.txt`、`tests/CMakeLists.txt`（`npide_mock_live_agent_client` target 与 `main.cpp` attach 错误路径由 lead 完成）。未 commit/checkout/reset，未改版本号。

## 11. 复现命令

```bash
cd "/d/DSh workspace/NotePad-LiteIDE"
export PATH="/d/VS2026/VS2026/Common7/IDE/CommonExtensions/Microsoft/CMake/CMake/bin:$PATH"
cmake -S . -B build/live -G "Visual Studio 18 2026" -A x64 -DNPIDE_BUILD_TESTS=ON \
  -DNPIDE_GRAMMAR_P1=ON -DNPIDE_GRAMMAR_COMPRESS=ON -DCMAKE_CONFIGURATION_TYPES=Debug \
  -DNPIDE_PYTHON="$(python -c 'import sys;print(sys.executable)')"
cmake --build build/live --config Debug --parallel 4 --target npide_test_acp
cmake --build build/live --config Debug --parallel 4 --target NotePadLiteIDE
cmake --build build/live --config Debug --parallel 4 --target npide_mock_live_agent_client
ctest --test-dir build/live -C Debug -R "npide_test_acp|npide_mock_live_agent_client" --output-on-failure
./build/live/tests/Debug/npide_test_acp.exe "[live]"
# 真实 GUI RAC-99（PowerShell 最小化 + 双链路）：
powershell.exe -NoProfile -ExecutionPolicy Bypass -File build/live/run-live-e2e.ps1 \
  -GuiExe build/live/Debug/NotePadLiteIDE.exe \
  -MockClient build/live/tests/Debug/npide_mock_live_agent_client.exe \
  -WorkRoot build/live/e2e-workspace
```
